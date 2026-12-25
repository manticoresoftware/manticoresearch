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
#include "sharding_cluster.h"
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


// whether the rows of the table come from its cluster, though the parts of a node which holds all its shards look like
// those of a local one. A table which ALTER CLUSTER ADD took there with its shards is listed as one of its node
static bool IsListedByCluster ( const ShardIndex_c * pShard )
{
	return pShard && !pShard->m_sCluster.IsEmpty() && !IsAddedWithShards ( *pShard );
}


static CSphVector<LocalShardedTable_t> GetLocalShardedTables()
{
	CSphVector<LocalShardedTable_t> dTables;
	auto pDistributed = g_pDistIndexes->GetHash();
	for ( const auto & tIt : *pDistributed )
	{
		const ShardIndex_c * pShard = AsShard ( tIt.second.Ptr() );
		if ( IsListedByCluster ( pShard ) && !GetPlacedLayout ( *pShard ).IsEmpty() )
			continue;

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


// sharded tables of a cluster which the user can read, sorted by name
static CSphVector<std::pair<CSphString, cDistributedIndexRefPtr_t>> GetVisibleClusterTables()
{
	CSphVector<std::pair<CSphString, cDistributedIndexRefPtr_t>> dTables;
	auto pDistributed = g_pDistIndexes->GetHash();
	for ( const auto & tIt : *pDistributed )
	{
		const ShardIndex_c * pShard = AsShard ( tIt.second.Ptr() );
		if ( IsListedByCluster ( pShard ) && CanReadTable ( tIt.first ) )
			dTables.Add ( { tIt.first, tIt.second } );
	}

	dTables.Sort ( Lesser ( [] ( const auto & a, const auto & b ) { return strcmp ( a.first.cstr(), b.first.cstr() )<0; } ) );
	return dTables;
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


// rows of a sharded table of a cluster; asks the nodes which of its shards they serve
static void AddClusterShardRows ( const CSphString & sTable, const ShardIndex_c & tShard, CSphVector<ShardStatusRow_t> & dRows )
{
	// a table which is only prepared has no layout yet
	bool bPending = tShard.m_dLayout.IsEmpty();
	const ShardLayout_t & dLayout = GetPlacedLayout ( tShard );

	StrVec_t dView = GetShardingNodes ( tShard.m_sCluster );
	StrVec_t dAsked;
	for ( const auto & tNode : dLayout )
		if ( dView.Contains ( tNode.m_sNode ) )
			dAsked.Add ( tNode.m_sNode );

	CSphVector<ShardReport_t> dReports = AskShardNodes ( tShard.m_sCluster, sTable, GetShardCount ( dLayout ), dAsked );
	CSphVector<StrVec_t> dHolders = GetShardHolders ( dLayout );

	// a copy of a shard with replicas takes writes only through a cluster which is synced
	auto fnServes = [&dReports, &dHolders] ( const CSphString & sNode, int iShard )
	{
		return dReports.any_of ( [&] ( const ShardReport_t & tReport )
		{
			const ShardNodeState_t & tState = tReport.m_tState;
			return tState.m_sNode==sNode && tState.m_dCopies.any_of ( [&] ( const ShardCopy_t & tCopy )
			{
				return tCopy.m_iShard==iShard && ( ( tCopy.m_sCluster.IsEmpty() && dHolders[iShard].GetLength()==1 )
					|| tState.m_dClusters.any_of ( [&tCopy] ( const ShardClusterState_t & tCluster ) { return tCluster.m_sName==tCopy.m_sCluster && tCluster.m_bSynced; } ) );
			});
		});
	};

	// a node which answered and has no table of the shard
	auto fnLacks = [&dReports] ( const CSphString & sNode, int iShard )
	{
		return dReports.any_of ( [&] ( const ShardReport_t & tReport )
		{
			return tReport.m_tState.m_sNode==sNode && !tReport.m_tState.m_dCopies.any_of ( [iShard] ( const ShardCopy_t & tCopy ) { return tCopy.m_iShard==iShard; } );
		});
	};

	ARRAY_FOREACH ( iShard, dHolders )
	{
		const StrVec_t & dNodes = dHolders[iShard];
		int iServing = dNodes.count_of ( [&] ( const CSphString & sNode ) { return fnServes ( sNode, iShard ); } );
		CSphString sReplicationCluster = ShardClusterName ( dNodes );
		for ( const auto & sNode : dNodes )
		{
			ShardStatusRow_t & tRow = dRows.Add();
			tRow.m_sTable = sTable;
			tRow.m_iShard = iShard;
			tRow.m_sNode = sNode;
			tRow.m_szStatus = bPending ? "pending" : ( fnLacks ( sNode, iShard ) ? "missing" : ( fnServes ( sNode, iShard ) ? "active" : "inactive" ) );
			tRow.m_sCluster = tShard.m_sCluster;
			tRow.m_sReplicationCluster = sReplicationCluster;
			tRow.m_iReplicas = dNodes.GetLength();
			tRow.m_szReplicaStatus = iServing==dNodes.GetLength() ? "ok" : ( iServing ? "degraded" : "broken" );
		}
	}
}


void HandleShowShardingStatus ( RowBuffer_i & tOut, const SqlStmt_t & tStmt )
{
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

	for ( const auto & [sTable, pDist] : GetVisibleClusterTables() )
		if ( fnWanted ( sTable, pDist->m_sCluster ) )
			AddClusterShardRows ( sTable, *AsShard ( pDist.Ptr() ), dRows );

	// local and cluster tables together. A daemon with no listener to name it by has an empty node name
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


// the node which leads changes: of the cluster, or this one when there are only local sharded tables. Empty when there is no sharded table
static CSphString GetShardingMaster ( StrVec_t & dNodes )
{
	auto dClusterTables = GetVisibleClusterTables();
	if ( !dClusterTables.IsEmpty() )
		dNodes = GetShardingNodes ( dClusterTables[0].second->m_sCluster );
	else if ( !GetVisibleShardedTables().IsEmpty() )
		dNodes.Add ( szIncomingProto() );

	return dNodes.IsEmpty() ? CSphString() : dNodes[0];
}


void HandleShowShardingMaster ( RowBuffer_i & tOut )
{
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

	for ( const auto & [sTable, pDist] : GetVisibleClusterTables() )
		for ( const auto & tNode : AsShard ( pDist.Ptr() )->m_dLayout )
			if ( !fnRow ( pDist->m_sCluster, tNode.m_sNode, sTable, tNode.m_dShards ) )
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
