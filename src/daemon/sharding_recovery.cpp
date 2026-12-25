//
// Copyright (c) 2026, Manticore Software LTD (https://manticoresearch.com)
// All rights reserved
//
// This program is free software; you can redistribute it and/or modify
// it under the terms of the GNU General Public License. You should have
// received a copy of the GPL license along with this program; if you
// did not, you can find it at http://www.gnu.org/
//

#include "sharding_recovery.h"

#include "searchdha.h"
#include "searchdconfig.h"
#include "replication/configuration.h"
#include "fileutils.h"
#include "sphinxjson.h"
#include "sharding_ddl.h"
#include "sharding_cluster.h"

static const char * SHARDING_MARK_EXT = ".shard_change";
static const char * SHARDING_MARK_DROP = "drop";
static const char * SHARDING_MARK_CREATE = "create";

// marks that are removed once the daemon config is saved
static StrVec_t g_dRecovered;


static CSphString MarkPath ( const CSphString & sTable )
{
	return SphSprintf ( "%s/%s%s", GetDataDirInt().cstr(), sTable.cstr(), SHARDING_MARK_EXT );
}


// the mark has to be on disk before anything that it covers
bool MarkShardingChange ( const CSphString & sTable, int iShards, bool bDrop, CSphString & sError, int64_t iChangeId, int64_t iFirstVersion )
{
	CSphString sMark = SphSprintf ( "%s %d " INT64_FMT " " INT64_FMT, bDrop ? SHARDING_MARK_DROP : SHARDING_MARK_CREATE, iShards, iChangeId, iFirstVersion );
	return WriteFileSynced ( MarkPath ( sTable ), sMark, sError );
}


void UnmarkShardingChange ( const CSphString & sTable )
{
	CSphString sPath = MarkPath ( sTable );
	if ( ::unlink ( sPath.cstr() ) )
		sphWarning ( "failed to delete '%s': %s", sPath.cstr(), strerrorm(errno) );
}


CSphString KeptCopiesError ( const CSphString & sTable )
{
	return SphSprintf ( "table '%s' was dropped on this node, but copies of its shards stay while another table of the node replicates between the same nodes", sTable.cstr() );
}


std::optional<ShardingMark_t> ReadShardingMark ( const CSphString & sTable )
{
	CSphString sPath = MarkPath ( sTable );
	if ( !sphIsReadable ( sPath ) )
		return std::nullopt;

	CSphString sContent, sError;
	CSphAutoreader tReader;
	if ( !tReader.Open ( sPath, sError ) )
		return std::nullopt;

	int iLen = (int)tReader.GetFilesize();
	CSphFixedVector<char> dContent { iLen+1 };
	tReader.GetBytes ( dContent.Begin(), iLen );
	dContent[iLen] = '\0';

	ShardingMark_t tMark;
	const char * szShards = strchr ( dContent.Begin(), ' ' );
	if ( szShards )
	{
		tMark.m_iShards = atoi ( szShards );
		const char * szChange = strchr ( szShards+1, ' ' );
		if ( szChange )
		{
			char * szFirst = nullptr;
			tMark.m_iChangeId = strtoll ( szChange, &szFirst, 10 );
			tMark.m_iFirstVersion = strtoll ( szFirst, nullptr, 10 );
		}
	}

	tMark.m_bDrop = !strncmp ( dContent.Begin(), SHARDING_MARK_DROP, strlen ( SHARDING_MARK_DROP ) );
	if ( tMark.m_iShards<1 || tMark.m_iShards>MAX_SHARDS || ( !tMark.m_bDrop && strncmp ( dContent.Begin(), SHARDING_MARK_CREATE, strlen ( SHARDING_MARK_CREATE ) ) ) )
		return std::nullopt;

	return tMark;
}


StrVec_t GetMarkedTables()
{
	StrVec_t dTables;
	for ( const auto & sPath : FindFiles ( SphSprintf ( "%s/*%s", GetDataDirInt().cstr(), SHARDING_MARK_EXT ).cstr() ) )
	{
		CSphString sTable = sPath;
		StripPath ( sTable );
		dTables.Add ( sTable.SubString ( 0, sTable.Length() - (int)strlen ( SHARDING_MARK_EXT ) ) );
	}

	return dTables;
}


bool CheckTableDirFree ( const CSphString & sTable, CSphString & sError )
{
	CSphString sDir = sphGetConfiglessTablePath ( GetDataDirInt(), sTable );
	for ( const auto & sFile : FindFiles ( SphSprintf ( "%s/*", sDir.cstr() ).cstr() ) )
		// an RT table leaves its lock file behind when dropped
		if ( !sFile.Ends ( ".lock" ) )
		{
			sError.SetSprintf ( "directory '%s' is not empty", sDir.cstr() );
			return false;
		}

	return true;
}


static bool HasMeta ( const CSphString & sTable )
{
	return sphFileExists ( GetShardMetaPath ( sTable ).cstr() );
}


ShardLayout_t ReadStoredLayout ( const CSphString & sTable )
{
	CSphString sMeta = GetShardMetaPath ( sTable );

	CSphString sError;
	CSphVector<BYTE> dData;
	if ( !sphIsReadable ( sMeta ) || sphJsonParse ( dData, sMeta, sError )!=JsonFileParse_e::OK )
		return {};

	return LoadShardLayout ( bson::Bson_c ( dData ).ChildByName ( "layout" ) );
}


// a directory with a layout is a sharded table's with all that is in it: whatever else the daemon put
// there, such as copies of word lists, belongs to the table
bool IsUnservedWrapper ( const CSphString & sTable )
{
	CSphString sError;
	if ( !ReadStoredLayout ( sTable ).IsEmpty() || CheckTableDirFree ( sTable, sError ) )
		return true;

	// the meta cannot be read: only the config and a mark of our own change tell what this was
	return GetDaemonConfigType ( sTable )==IndexType_e::SHARD && ReadShardingMark ( sTable );
}


bool RemoveTables ( const StrVec_t & dTables, CSphString & sError )
{
	for ( const auto & sTable : dTables )
	{
		if ( !GetServed ( sTable ) && !GetDistr ( sTable ) )
			RemoveConfigIndex ( sTable ); // a table that failed to load is still listed
		else if ( !DropIndexInt ( sTable, true, true, sError, nullptr, false ) )
			return false;

		if ( !DeleteTableDirFiles ( sphGetConfiglessTablePath ( GetDataDirInt(), sTable ), sError ) )
			return false;
	}

	return true;
}


// false when the remains are still there, so the next start has to try again
static bool RecoverShardedTable ( const CSphString & sTable, const ShardingMark_t & tMark, CSphString & sError )
{
	IndexType_e eListed = GetDaemonConfigType ( sTable );
	bool bLayout = !ReadStoredLayout ( sTable ).IsEmpty();
	// the wrapper is made together with its layout, so a listed one is whole, even when it fails to load
	if ( !tMark.m_bDrop && eListed==IndexType_e::SHARD && bLayout )
		return true;

	// a CREATE whose wrapper is there but says nothing: it may hold data, so nothing is removed
	if ( !tMark.m_bDrop && !bLayout && ( eListed==IndexType_e::SHARD || ( eListed==IndexType_e::ERROR_ && HasMeta ( sTable ) ) ) )
	{
		sError.SetSprintf ( "the layout in '%s' cannot be read, everything is kept", GetShardMetaPath ( sTable ).cstr() );
		return false;
	}

	StrVec_t dRemove;
	for ( int i=0; i<tMark.m_iShards; ++i )
		dRemove.Add ( ShardName ( sTable, i ) );

	auto pDist = GetDistr ( sTable );
	bool bWrapper = false;
	if ( pDist )
	{
		const ShardIndex_c * pShard = AsShard ( pDist.Ptr() );
		bWrapper = pShard && !pShard->m_dLayout.IsEmpty();

		// some other table that routes to these shards: not ours to break
		if ( !bWrapper && dRemove.any_of ( [&pDist] ( const CSphString & sShard ) { return pDist->m_dLocal.Contains ( sShard ); } ) )
			return true;
	} else if ( !GetServed ( sTable ) )
		// CREATE found the directory empty before it made anything, so an unlisted one is all its own
		bWrapper = tMark.m_bDrop ? IsUnservedWrapper ( sTable ) : eListed==IndexType_e::ERROR_;

	// what CREATE finds listed under the name, and does not know as its own, was made by someone else
	if ( bWrapper && ( tMark.m_bDrop || eListed==IndexType_e::ERROR_ ) )
		dRemove.Add ( sTable );

	if ( !RemoveTables ( dRemove, sError ) )
	{
		sError.SetSprintf ( "failed to remove the remains of an interrupted change: %s", CSphString ( sError ).cstr() );
		return false;
	}

	sphInfo ( "sharded table '%s': removed the remains of an interrupted change", sTable.cstr() );
	return true;
}


void RecoverShardedTables()
{
	for ( const auto & sTable : GetMarkedTables() )
	{
		std::optional<ShardingMark_t> tMark = ReadShardingMark ( sTable );
		if ( !tMark )
		{
			sphWarning ( "'%s' is damaged and is removed; check for shards of table '%s' in 'system'", MarkPath ( sTable ).cstr(), sTable.cstr() );
			UnmarkShardingChange ( sTable );
			continue;
		}

		// other nodes may still write to them: RemoveLeftShards looks once the clusters are up
		if ( tMark->IsKeptCopies() )
			continue;

		CSphString sError;
		if ( RecoverShardedTable ( sTable, *tMark, sError ) )
			g_dRecovered.Add ( sTable );
		else
			sphWarning ( "sharded table '%s': %s", sTable.cstr(), sError.cstr() );
	}
}


bool FinishShardingChange ( const CSphString & sTable, TableNameReservation_c & tName, CSphString & sError )
{
	std::optional<ShardingMark_t> tMark = ReadShardingMark ( sTable );
	if ( !tMark )
		return true;

	// what a command of the cluster or a DROP after EXIT CLUSTER dropped: its shards may still be in their clusters, which
	// they have to leave first
	if ( tMark->m_bDrop && tMark->m_iChangeId )
	{
		RemoveLeftShards();
		if ( !ReadShardingMark ( sTable ) )
			return true;

		if ( tMark->IsKeptCopies() )
			sError = KeptCopiesError ( sTable );
		else
			sError.SetSprintf ( "the shards of the dropped table '%s' are not removed from this node yet, retry later", sTable.cstr() );
		return false;
	}

	StrVec_t dShards;
	for ( int i=0; i<tMark->m_iShards; ++i )
		dShards.Add ( ShardName ( sTable, i ) );

	if ( !tName.Reserve ( dShards, NameUse_e::DROP, sError ) )
		return false;

	ConfigChange_c tChange;
	if ( !tChange.IsAllowed ( sError ) || !RecoverShardedTable ( sTable, *tMark, sError ) || !SaveConfigInt ( sError ) )
		return false;

	UnmarkShardingChange ( sTable );
	return true;
}


void FinishShardingRecovery()
{
	// without replication the config would be saved without its clusters
	if ( g_dRecovered.IsEmpty() || ( !ReplicationEnabled() && !GetClustersInt().IsEmpty() ) )
		return;

	CSphString sError;
	if ( !SaveConfigInt ( sError ) )
		return;

	for ( const auto & sTable : g_dRecovered )
		UnmarkShardingChange ( sTable );

	g_dRecovered.Reset();
}
