//
// Copyright (c) 2026, Manticore Software LTD (https://manticoresearch.com)
// All rights reserved
//
// This program is free software; you can redistribute it and/or modify
// it under the terms of the GNU General Public License. You should have
// received a copy of the GPL license along with this program; if you
// did not, you can find it at http://www.gnu.org/
//

#include "sharding_show.h"

#include "client_session.h"
#include "searchdha.h"
#include "searchdsql.h"
#include "auth/auth.h"
#include "auth/auth_perms.h"
#include "replication/configuration.h"
#include "sharding_ddl.h"

struct LocalShardedTable_t
{
	CSphString		m_sName;
	CSphVector<int>	m_dShards;
};


static CSphVector<LocalShardedTable_t> GetLocalShardedTables()
{
	CSphVector<LocalShardedTable_t> dTables;
	auto pDistributed = g_pDistIndexes->GetHash();
	for ( const auto & tIt : *pDistributed )
	{
		std::optional<CSphVector<int>> dShards = GetLocalShards ( tIt.first );
		if ( !dShards )
			continue;

		dShards->Sort();
		dTables.Add ( { tIt.first, *dShards } );
	}

	dTables.Sort ( Lesser ( [] ( const LocalShardedTable_t & a, const LocalShardedTable_t & b ) { return strcmp ( a.m_sName.cstr(), b.m_sName.cstr() )<0; } ) );
	return dTables;
}


// as SHOW TABLES, list what the user can read
static CSphVector<LocalShardedTable_t> GetVisibleShardedTables()
{
	CSphVector<LocalShardedTable_t> dTables = GetLocalShardedTables();
	if ( !IsAuthEnabled() )
		return dTables;

	CSphString sUser = session::GetUser();
	CSphVector<LocalShardedTable_t> dVisible;
	CSphString sError;
	for ( const auto & tTable : dTables )
		if ( CheckPerms ( sUser, AuthAction_e::READ, tTable.m_sName, false, sError ) )
			dVisible.Add ( tTable );

	return dVisible;
}


// sharded tables of a cluster are Buddy's, which answers when the daemon does not
static bool RefuseForBuddyCluster ( RowBuffer_i & tOut )
{
	CSphString sCluster = GetBuddyShardingCluster();
	if ( sCluster.IsEmpty() )
		return false;

	CSphString sError;
	sError.SetSprintf ( "sharded tables of cluster '%s' are managed by Buddy", sCluster.cstr() );
	tOut.Error ( sError.cstr() );
	return true;
}


void HandleShowShardingStatus ( RowBuffer_i & tOut, const SqlStmt_t & tStmt )
{
	if ( RefuseForBuddyCluster ( tOut ) )
		return;

	tOut.HeadBegin();
	tOut.HeadColumn ( "table" );
	tOut.HeadColumn ( "shard", MYSQL_COL_LONGLONG );
	tOut.HeadColumn ( "node" );
	tOut.HeadColumn ( "status" );
	tOut.HeadColumn ( "cluster" );
	tOut.HeadColumn ( "replication_cluster" );
	tOut.HeadColumn ( "rf", MYSQL_COL_LONGLONG );
	tOut.HeadColumn ( "rf_status" );
	if ( !tOut.HeadEnd() )
		return;

	for ( const auto & tTable : GetVisibleShardedTables() )
	{
		// a table of this node has no cluster, so a cluster prefix matches nothing
		if ( !tStmt.m_sCluster.IsEmpty() || ( !tStmt.m_sIndex.IsEmpty() && tStmt.m_sIndex!=tTable.m_sName ) )
			continue;

		for ( int iShard : tTable.m_dShards )
		{
			// a shard can be dropped on its own, or fail to load
			bool bServed = GetServed ( ShardName ( tTable.m_sName, iShard ) );
			tOut.PutString ( tTable.m_sName );
			tOut.PutNumAsString ( iShard );
			tOut.PutString ( szIncomingProto() );
			tOut.PutString ( bServed ? "active" : "inactive" );
			tOut.PutString ( "" );
			tOut.PutString ( "" );
			tOut.PutNumAsString ( 1 );
			tOut.PutString ( bServed ? "ok" : "broken" );
			if ( !tOut.Commit() )
				return;
		}
	}
	tOut.Eof();
}


void HandleShowShardingMaster ( RowBuffer_i & tOut )
{
	if ( RefuseForBuddyCluster ( tOut ) )
		return;

	tOut.HeadBegin();
	tOut.HeadColumn ( "node" );
	tOut.HeadColumn ( "status" );
	if ( !tOut.HeadEnd() )
		return;

	if ( !GetVisibleShardedTables().IsEmpty() )
	{
		tOut.PutString ( szIncomingProto() );
		tOut.PutString ( "active" );
		if ( !tOut.Commit() )
			return;
	}
	tOut.Eof();
}


static void FeedShardingTable ( RowBuffer_i & tOut )
{
	tOut.HeadBegin();
	tOut.HeadColumn ( "cluster" );
	tOut.HeadColumn ( "node" );
	tOut.HeadColumn ( "table" );
	tOut.HeadColumn ( "shards" );
	if ( !tOut.HeadEnd() )
		return;

	for ( const auto & tTable : GetVisibleShardedTables() )
	{
		StringBuilder_c sShards ( "," );
		for ( int iShard : tTable.m_dShards )
			sShards << iShard;

		tOut.PutString ( "" );
		tOut.PutString ( szIncomingProto() );
		tOut.PutString ( tTable.m_sName );
		tOut.PutString ( sShards.cstr() );
		if ( !tOut.Commit() )
			return;
	}
	tOut.Eof();
}


static void FeedShardingState ( RowBuffer_i & tOut )
{
	tOut.HeadBegin();
	tOut.HeadColumn ( "key" );
	tOut.HeadColumn ( "value" );
	tOut.HeadColumn ( "updated_at", MYSQL_COL_LONGLONG );
	if ( !tOut.HeadEnd() )
		return;

	if ( !GetVisibleShardedTables().IsEmpty() )
	{
		int64_t iNow = time ( nullptr );
		const std::pair<CSphString, CSphString> dRows[] = {
			{ "master", SphSprintf ( "[\"%s\"]", szIncomingProto() ) },
			{ SphSprintf ( "node:%s", szIncomingProto() ), SphSprintf ( "[{\"seen_at\":%l}]", iNow ) }
		};
		for ( const auto & tRow : dRows )
		{
			tOut.PutString ( tRow.first );
			tOut.PutString ( tRow.second );
			tOut.PutNumAsString ( iNow );
			if ( !tOut.Commit() )
				return;
		}
	}
	tOut.Eof();
}


TableFeeder_fn GetShardingViewFeeder ( const CSphString & sName )
{
	if ( sName=="system.sharding_table" )
		return [] ( RowBuffer_i * pBuf ) { FeedShardingTable ( *pBuf ); };

	if ( sName=="system.sharding_state" )
		return [] ( RowBuffer_i * pBuf ) { FeedShardingState ( *pBuf ); };

	return nullptr;
}
