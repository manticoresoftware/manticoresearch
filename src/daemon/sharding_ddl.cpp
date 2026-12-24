//
// Copyright (c) 2026, Manticore Software LTD (https://manticoresearch.com)
// All rights reserved
//
// This program is free software; you can redistribute it and/or modify
// it under the terms of the GNU General Public License. You should have
// received a copy of the GPL license along with this program; if you
// did not, you can find it at http://www.gnu.org/
//

#include "sharding_ddl.h"

#include "searchdconfig.h"
#include "searchdha.h"
#include "replication/configuration.h"
#include "sharding_recovery.h"

static constexpr int DEFAULT_SHARDS = 2;
static constexpr int64_t FIRST_LAYOUT_VERSION = 1;

struct ShardingOptions_t
{
	std::optional<int64_t>	m_iShards;
	std::optional<int64_t>	m_iReplicas;
	std::optional<int64_t>	m_iTimeoutSec;
};


static bool IsShardingOption ( const CSphString & sName )
{
	return sName=="shards" || sName=="rf" || sName=="timeout";
}


bool IsShardedCreate ( const CreateTableSettings_t & tCreateTable )
{
	return tCreateTable.m_dOpts.any_of ( [] ( const NameValueStr_t & tOpt ) { return tOpt.m_sName=="shards" || tOpt.m_sName=="rf"; } );
}


static bool ParseShardingOptions ( const CSphVector<NameValueStr_t> & dOpts, ShardingOptions_t & tResult, CSphString & sError )
{
	for ( const auto & tOpt : dOpts )
	{
		if ( !IsShardingOption ( tOpt.m_sName ) )
			continue;

		std::optional<int64_t> & tValue = tOpt.m_sName=="shards" ? tResult.m_iShards : ( tOpt.m_sName=="rf" ? tResult.m_iReplicas : tResult.m_iTimeoutSec );
		if ( tValue )
			sError.SetSprintf ( "Duplicate parameter '%s' found", tOpt.m_sName.cstr() );
		else if ( tOpt.m_sValue.IsEmpty() )
			sError.SetSprintf ( "Parameter '%s' requires to have a value", tOpt.m_sName.cstr() );
		else if ( !VecTraits_T<const char> ( tOpt.m_sValue.cstr(), tOpt.m_sValue.Length() ).all_of ( [] ( char c ) { return c>='0' && c<='9'; } ) )
			sError.SetSprintf ( "Parameter '%s' requires to have a numeric value", tOpt.m_sName.cstr() );
		else
			tValue = CSphVariant ( tOpt.m_sValue.cstr() ).int64val();

		if ( !sError.IsEmpty() )
			return false;
	}

	if ( tResult.m_iShards.value_or ( DEFAULT_SHARDS )>MAX_SHARDS )
		sError.SetSprintf ( "Shard count cannot be greater than %d", MAX_SHARDS );
	else if ( !tResult.m_iReplicas )
		sError = "Sharded table requires `rf=n`";

	return sError.IsEmpty();
}


static bool CheckLocalSharding ( const ShardingOptions_t & tOptions, CSphString & sError )
{
	if ( *tOptions.m_iReplicas>1 )
		sError = "You cannot set rf greater than 1 when creating single node sharded table.";
	else if ( tOptions.m_iTimeoutSec && *tOptions.m_iTimeoutSec<1 )
		sError = "You cannot set timeout less than 1 second";
	else if ( *tOptions.m_iReplicas<1 || tOptions.m_iShards.value_or ( DEFAULT_SHARDS )<1 )
		sError = "Invalid shards or rf options are set";

	return sError.IsEmpty();
}


CSphString ShardName ( const CSphString & sTable, int iShard )
{
	return SphSprintf ( "system.%s_s%d", sTable.cstr(), iShard );
}


static CreateTableSettings_t WithoutShardingOptions ( const CreateTableSettings_t & tCreateTable )
{
	CreateTableSettings_t tSettings = tCreateTable;
	tSettings.m_dOpts.Reset();
	for ( const auto & tOpt : tCreateTable.m_dOpts )
		if ( !IsShardingOption ( tOpt.m_sName ) && tOpt.m_sName!="type" )
			tSettings.m_dOpts.Add ( tOpt );

	return tSettings;
}


// shards are RT tables of this node: the statement cannot say otherwise
static bool CheckShardedOptions ( const CSphVector<NameValueStr_t> & dOpts, CSphString & sError )
{
	for ( const auto & tOpt : dOpts )
	{
		if ( tOpt.m_sName=="type" && tOpt.m_sValue!="rt" )
			sError = "Sharded table requires type='rt'";
		else if ( tOpt.m_sName=="local" || tOpt.m_sName=="agent" || tOpt.m_sName=="agent_persistent" || tOpt.m_sName=="agent_blackhole" )
			sError.SetSprintf ( "Parameter '%s' is not allowed for a sharded table", tOpt.m_sName.cstr() );

		if ( !sError.IsEmpty() )
			return false;
	}
	return true;
}


std::optional<CSphVector<int>> GetLocalShards ( const CSphString & sTable )
{
	auto pDist = GetDistr ( sTable );
	if ( !AsShard ( pDist.Ptr() ) || !pDist->m_dAgents.IsEmpty() || pDist->m_dLocal.IsEmpty() )
		return std::nullopt;

	CSphString sPrefix = SphSprintf ( "system.%s_s", sTable.cstr() );
	CSphVector<int> dShards;
	for ( const auto & sLocal : pDist->m_dLocal )
	{
		if ( !sLocal.Begins ( sPrefix.cstr() ) )
			return std::nullopt;

		dShards.Add ( atoi ( sLocal.cstr() + sPrefix.Length() ) );
	}

	return dShards;
}


CSphString GetBuddyShardingCluster()
{
	auto pServed = GetServed ( "system.sharding_table" );
	return pServed ? pServed->m_sCluster : CSphString();
}


// the version of the layout a shard table was made for
static bool StampShard ( const CSphString & sShard, CSphString & sError )
{
	auto pServed = GetServed ( sShard );
	if ( !pServed )
	{
		sError.SetSprintf ( "table '%s' was dropped", sShard.cstr() );
		return false;
	}

	ServedIndexRefPtr_c pStamped = MakeFullClone ( pServed );
	pStamped->m_iShardLayoutVersion = FIRST_LAYOUT_VERSION;
	g_pLocalIndexes->Replace ( pStamped, sShard );
	return true;
}


// nothing reaches the daemon config until the whole table exists, so writing it is what creates the table.
// dCreated gets what the statement has made so far, the wrapper first
static bool CreateLocalShards ( const CSphString & sTable, const CreateTableSettings_t & tCreateTable, const ShardLayout_t & dLayout, StrVec_t & dCreated, StrVec_t & dWarnings, CSphString & sError )
{
	CreateTableSettings_t tShard = WithoutShardingOptions ( tCreateTable );
	// an existing table must be an error, not a table that this statement takes for its own
	tShard.m_bIfNotExists = false;
	CreateTableSettings_t tWrapper = tShard;
	tWrapper.m_dOpts.Add ( { "type", "shard" } );
	for ( int iShard : dLayout[0].m_dShards )
	{
		CSphString sShard = ShardName ( sTable, iShard );
		if ( !CreateNewIndexConfigless ( sShard, tShard, dWarnings, sError, false ) )
			return false;

		dCreated.Add ( sShard );
		if ( !StampShard ( sShard, sError ) )
			return false;

		tWrapper.m_dOpts.Add ( { "local", sShard } );
	}

	if ( !CreateNewIndexConfigless ( sTable, tWrapper, dWarnings, sError, false, &dLayout ) )
		return false;

	dCreated.Insert ( 0, sTable );
	return SaveConfigInt ( sError );
}


// a table of that name would be taken for a shard and removed with the others
static bool CheckShardNamesFree ( const CSphString & sTable, const CSphVector<int> & dShards, CSphString & sError )
{
	for ( int iShard : dShards )
	{
		CSphString sShard = ShardName ( sTable, iShard );
		if ( GetServed ( sShard ) || GetDistr ( sShard ) )
		{
			sError.SetSprintf ( "table '%s' already exists", sShard.cstr() );
			return false;
		}
	}
	return true;
}


static bool CreateMarkedShards ( const CSphString & sTable, const CreateTableSettings_t & tCreateTable, const ShardLayout_t & dLayout, TableNameReservation_c & tName, StrVec_t & dWarnings, CSphString & sError )
{
	const CSphVector<int> & dShards = dLayout[0].m_dShards;
	StrVec_t dShardNames;
	for ( int iShard : dShards )
		dShardNames.Add ( ShardName ( sTable, iShard ) );

	if ( !tName.Reserve ( dShardNames, NameUse_e::CREATE, sError ) || !CheckShardNamesFree ( sTable, dShards, sError ) || !CheckTableDirFree ( sTable, sError ) )
		return false;

	for ( int iShard : dShards )
		if ( !CheckTableDirFree ( ShardName ( sTable, iShard ), sError ) )
			return false;

	if ( !MarkShardingChange ( sTable, dShards.GetLength(), false, sError ) )
		return false;

	StrVec_t dCreated;
	if ( CreateLocalShards ( sTable, tCreateTable, dLayout, dCreated, dWarnings, sError ) )
	{
		UnmarkShardingChange ( sTable );
		return true;
	}

	// if this fails too, the mark stays and the next start tries again
	CSphString sRemoveError;
	if ( RemoveTables ( dCreated, sRemoveError ) && SaveConfigInt ( sRemoveError ) )
		UnmarkShardingChange ( sTable );
	else
		sphWarning ( "failed to remove the remains of sharded table '%s': %s", sTable.cstr(), sRemoveError.cstr() );

	return false;
}


void CreateShardedTable ( RowBuffer_i & tOut, const CSphString & sTable, const CreateTableSettings_t & tCreateTable, TableNameReservation_c & tName, CSphString & sWarning )
{
	CSphString sError;
	ShardingOptions_t tOptions;
	if ( !ParseShardingOptions ( tCreateTable.m_dOpts, tOptions, sError ) || !CheckLocalSharding ( tOptions, sError ) || !CheckShardedOptions ( tCreateTable.m_dOpts, sError ) )
	{
		tOut.Error ( sError.cstr() );
		return;
	}

	// only IF NOT EXISTS gets here with an existing table
	if ( GetServed ( sTable ) || GetDistr ( sTable ) )
	{
		tOut.Ok();
		return;
	}

	CSphString sCluster = GetBuddyShardingCluster();
	if ( !sCluster.IsEmpty() )
	{
		sError.SetSprintf ( "Local sharded tables cannot be created on a node that is part of a replication cluster ('%s'). Use CREATE TABLE %s:%s instead.",
			sCluster.cstr(), sCluster.cstr(), sTable.cstr() );
		tOut.Error ( sError.cstr() );
		return;
	}

	StrVec_t dNodes;
	dNodes.Add ( szIncomingProto() );
	ShardLayout_t dLayout = CreateShardLayout ( dNodes, (int)tOptions.m_iShards.value_or ( DEFAULT_SHARDS ), 1 );

	StrVec_t dWarnings;
	if ( !CreateMarkedShards ( sTable, tCreateTable, dLayout, tName, dWarnings, sError ) )
	{
		sError.SetSprintf ( "table '%s': CREATE TABLE failed: %s", sTable.cstr(), sError.cstr() );
		tOut.Error ( sError.cstr() );
		return;
	}

	sWarning = ConcatWarnings ( dWarnings );
	tOut.Ok ( 0, dWarnings.GetLength() );
}


// the shards of a table that DROP TABLE has to remove. A table that is not served may be the remains
// of a sharded table: a shard of it failed to load, or an earlier DROP did not finish
static CSphVector<int> GetShardsToDrop ( const CSphString & sTable )
{
	CSphVector<int> dShards;
	ShardLayout_t dLayout;
	auto pDist = GetDistr ( sTable );
	if ( pDist )
	{
		const ShardIndex_c * pShard = AsShard ( pDist.Ptr() );
		if ( pShard && pShard->m_sCluster.IsEmpty() )
			dLayout = pShard->m_dLayout;
	} else
	{
		if ( GetServed ( sTable ) || !IsUnservedWrapper ( sTable ) )
			return dShards;

		dLayout = ReadStoredLayout ( sTable );
		std::optional<ShardingMark_t> tMark = ReadShardingMark ( sTable );
		if ( dLayout.IsEmpty() && tMark )
			for ( int i=0; i<tMark->m_iShards; ++i )
				dShards.Add ( i );
	}

	for ( const auto & tNode : dLayout )
		dShards.Append ( tNode.m_dShards );

	return dShards;
}


// what is left of a DROP TABLE once nobody sees the table
struct ShardedDrop_t
{
	StrVec_t							m_dTables;	///< the table and its shards
	CSphVector<cServedIndexRefPtr_c>	m_dShards;	///< the shards that were served
	CSphString							m_sError;
};


// take the table and its shards out of sight and out of the daemon config; false when nothing was removed
static bool DetachShardedTable ( const CSphString & sTable, const CSphVector<int> & dShards, TableNameReservation_c & tName, ShardedDrop_t & tDrop )
{
	StrVec_t dTables;
	for ( int iShard : dShards )
	{
		CSphString sShard = ShardName ( sTable, iShard );
		auto pServed = GetServed ( sShard );
		// refused before anything is removed, so the table stays whole
		if ( pServed && !pServed->m_sCluster.IsEmpty() )
		{
			tDrop.m_sError.SetSprintf ( "DROP TABLE failed: unable to drop a cluster table '%s'", sShard.cstr() );
			return false;
		}
		dTables.Add ( sShard );
	}

	if ( !tName.Reserve ( dTables, NameUse_e::DROP, tDrop.m_sError ) || !MarkShardingChange ( sTable, dShards.GetLength(), true, tDrop.m_sError ) )
		return false;

	tDrop.m_dTables.Add ( sTable );
	tDrop.m_dTables.Append ( dTables );

	// the wrapper has no queries to wait for; while it is there, nothing is removed
	StrVec_t dWrapper;
	dWrapper.Add ( sTable );
	if ( !RemoveTables ( dWrapper, tDrop.m_sError ) && GetDistr ( sTable ) )
	{
		UnmarkShardingChange ( sTable );
		return false;
	}

	for ( int i=1; i<tDrop.m_dTables.GetLength() && tDrop.m_sError.IsEmpty(); ++i )
	{
		const CSphString & sShard = tDrop.m_dTables[i];
		if ( !GetServed ( sShard ) )
			RemoveConfigIndex ( sShard ); // a shard that failed to load is still listed
		else if ( auto pShard = DetachLocalTable ( sShard, tDrop.m_sError ) )
			tDrop.m_dShards.Add ( std::move ( pShard ) );
	}

	CSphString sSaveError;
	if ( !SaveConfigInt ( sSaveError ) && tDrop.m_sError.IsEmpty() )
		tDrop.m_sError = sSaveError;

	return true;
}


// waits for the queries that still run on the shards, then deletes their files
static bool EraseShardedTable ( ShardedDrop_t & tDrop )
{
	for ( auto & pShard : tDrop.m_dShards )
		if ( !EraseDetachedTable ( std::move ( pShard ), tDrop.m_sError ) )
			return false;

	// a shard that could not be detached is still served: its files stay
	if ( !tDrop.m_sError.IsEmpty() )
		return false;

	for ( int i=1; i<tDrop.m_dTables.GetLength(); ++i )
		if ( !DeleteTableDirFiles ( sphGetConfiglessTablePath ( GetDataDirInt(), tDrop.m_dTables[i] ), tDrop.m_sError ) )
			return false;

	return true;
}


bool DropShardedTable ( RowBuffer_i & tOut, const CSphString & sTable )
{
	// a name which is no table must not be reserved: a CREATE of it at this moment would find a table being dropped
	if ( GetShardsToDrop ( sTable ).IsEmpty() )
		return false;

	TableNameReservation_c tName;
	ShardedDrop_t tDrop;
	// a name that an import holds is not a table yet, which the ordinary DROP says
	if ( !tName.Reserve ( sTable, NameUse_e::DROP, tDrop.m_sError ) )
		return false;

	// another DROP may have ended during the wait
	CSphVector<int> dShards = GetShardsToDrop ( sTable );
	if ( dShards.IsEmpty() )
		return false;

	bool bDetached = DetachShardedTable ( sTable, dShards, tName, tDrop );
	if ( bDetached && EraseShardedTable ( tDrop ) )
	{
		UnmarkShardingChange ( sTable );
		tOut.Ok();
		return true;
	}

	if ( bDetached )
		tDrop.m_sError.SetSprintf ( "DROP TABLE failed: table '%s' is dropped in part (%s). Repeat DROP TABLE to remove the rest, or it is removed at the next start", sTable.cstr(), CSphString ( tDrop.m_sError ).cstr() );

	tOut.Error ( tDrop.m_sError.cstr() );
	return true;
}
