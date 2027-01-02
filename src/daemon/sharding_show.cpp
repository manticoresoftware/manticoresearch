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

#include "searchdha.h"
#include "searchdsql.h"
#include "auth/auth_perms.h"
#include "replication/configuration.h"
#include "sharding_ddl.h"

struct LocalShardedTable_t
{
	CSphString		m_sName;
	CSphVector<int>	m_dShards;
};


// one row of SHOW SHARDING STATUS
struct ShardStatusRow_t
{
	CSphString		m_sTable;
	int				m_iShard = 0;
	CSphString		m_sNode;
	const char *	m_szStatus = "";
	CSphString		m_sCluster;
	CSphString		m_sReplicationCluster;
	int				m_iReplicas = 0;
	const char *	m_szReplicaStatus = "";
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
	CSphVector<LocalShardedTable_t> dVisible;
	for ( const auto & tTable : GetLocalShardedTables() )
		if ( CanReadTable ( tTable.m_sName ) )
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


// a table of this node only has no cluster, and a shard of it can be dropped on its own or fail to load
static void AddLocalShardRows ( const LocalShardedTable_t & tTable, CSphVector<ShardStatusRow_t> & dRows )
{
	for ( int iShard : tTable.m_dShards )
	{
		bool bServed = GetServed ( ShardName ( tTable.m_sName, iShard ) );
		ShardStatusRow_t & tRow = dRows.Add();
		tRow.m_sTable = tTable.m_sName;
		tRow.m_iShard = iShard;
		tRow.m_sNode = szIncomingProto();
		tRow.m_szStatus = bServed ? "active" : "inactive";
		tRow.m_iReplicas = 1;
		tRow.m_szReplicaStatus = bServed ? "ok" : "broken";
	}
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

	auto fnWanted = [&tStmt] ( const CSphString & sTable, const CSphString & sCluster )
	{
		return ( tStmt.m_sIndex.IsEmpty() || tStmt.m_sIndex==sTable ) && ( tStmt.m_sCluster.IsEmpty() || tStmt.m_sCluster==sCluster );
	};

	CSphVector<ShardStatusRow_t> dRows;
	for ( const auto & tTable : GetVisibleShardedTables() )
		if ( fnWanted ( tTable.m_sName, "" ) )
			AddLocalShardRows ( tTable, dRows );

	// a daemon with no listener to name it by has an empty node name
	dRows.Sort ( Lesser ( [] ( const ShardStatusRow_t & a, const ShardStatusRow_t & b )
	{
		int iTable = strcmp ( a.m_sTable.scstr(), b.m_sTable.scstr() );
		if ( iTable )
			return iTable<0;
		if ( a.m_iShard!=b.m_iShard )
			return a.m_iShard<b.m_iShard;
		return strcmp ( a.m_sNode.scstr(), b.m_sNode.scstr() )<0;
	}));

	for ( const auto & tRow : dRows )
	{
		tOut.PutString ( tRow.m_sTable );
		tOut.PutNumAsString ( tRow.m_iShard );
		tOut.PutString ( tRow.m_sNode );
		tOut.PutString ( tRow.m_szStatus );
		tOut.PutString ( tRow.m_sCluster );
		tOut.PutString ( tRow.m_sReplicationCluster );
		tOut.PutNumAsString ( tRow.m_iReplicas );
		tOut.PutString ( tRow.m_szReplicaStatus );
		if ( !tOut.Commit() )
			return;
	}
	tOut.Eof();
}


// the node which leads changes: this one. Empty when there is no sharded table
static CSphString GetShardingMaster ( StrVec_t & dNodes )
{
	if ( !GetVisibleShardedTables().IsEmpty() )
		dNodes.Add ( szIncomingProto() );

	return dNodes.IsEmpty() ? CSphString() : dNodes[0];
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

	StrVec_t dNodes;
	CSphString sMaster = GetShardingMaster ( dNodes );
	if ( !sMaster.IsEmpty() )
	{
		tOut.PutString ( sMaster );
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

	auto fnRow = [&tOut] ( const CSphString & sCluster, const CSphString & sNode, const CSphString & sTable, const CSphVector<int> & dShards )
	{
		StringBuilder_c sShards ( "," );
		for ( int iShard : dShards )
			sShards << iShard;

		tOut.PutString ( sCluster );
		tOut.PutString ( sNode );
		tOut.PutString ( sTable );
		tOut.PutString ( sShards.cstr() );
		return tOut.Commit();
	};

	for ( const auto & tTable : GetVisibleShardedTables() )
		if ( !fnRow ( "", szIncomingProto(), tTable.m_sName, tTable.m_dShards ) )
			return;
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

	StrVec_t dNodes;
	CSphString sMaster = GetShardingMaster ( dNodes );
	if ( !sMaster.IsEmpty() )
	{
		int64_t iNow = time ( nullptr );
		CSphVector<std::pair<CSphString, CSphString>> dRows;
		dRows.Add ( { "master", SphSprintf ( "[\"%s\"]", sMaster.cstr() ) } );
		for ( const auto & sNode : dNodes )
			dRows.Add ( { SphSprintf ( "node:%s", sNode.cstr() ), SphSprintf ( "[{\"seen_at\":" INT64_FMT "}]", iNow ) } );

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
