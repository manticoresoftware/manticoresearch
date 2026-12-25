//
// Copyright (c) 2026, Manticore Software LTD (https://manticoresearch.com)
// All rights reserved
//
// This program is free software; you can redistribute it and/or modify
// it under the terms of the GNU General Public License. You should have
// received a copy of the GPL license along with this program; if you
// did not, you can find it at http://www.gnu.org/
//

// Buddy kept the placement of its sharded tables in tables of its own. The tables themselves are of type shard already, so
// taking them over gives them a layout. Buddy's tables are deleted once every node has the layouts.

#include "sharding_takeover.h"

#include "coroutine.h"
#include "kafka_source.h"
#include "replication/configuration.h"
#include "searchdaemon.h"
#include "searchdconfig.h"
#include "searchdha.h"
#include "searchdsql.h"
#include "client_task_info.h"
#include "searchdreplication.h"
#include "searchd_shard.h"
#include "sharding_cluster.h"
#include "sharding_ddl.h"
#include "sharding_recovery.h"
#include "sphinxutils.h"

static const char * BUDDY_PLACEMENT_TABLE = "system.sharding_table";
static const char * BUDDY_QUEUE_TABLE = "system.sharding_queue";
static const char * BUDDY_STATE_TABLE = "system.sharding_state";
// a row per table and node
static constexpr int MAX_BUDDY_ROWS = 1000000;

struct BuddyRow_t
{
	CSphString			m_sCluster;
	CSphString			m_sNode;
	CSphString			m_sTable;
	CSphVector<int>		m_dShards;
};


StrVec_t GetBuddyTables()
{
	StrVec_t dTables;
	for ( const char * szTable : { BUDDY_PLACEMENT_TABLE, "system.sharding_state", "system.sharding_queue" } )
		if ( GetServed ( szTable ) )
			dTables.Add ( szTable );

	return dTables;
}


static CSphString GetRowString ( const ISphSchema & tSchema, const CSphMatch & tMatch, const char * szName )
{
	CSphString sValue;
	if ( const CSphColumnInfo * pColumn = tSchema.GetAttr ( szName ) )
	{
		ByteBlob_t dValue = tMatch.FetchAttrData ( pColumn->m_tLocator, nullptr );
		sValue.SetBinary ( (const char *)dValue.first, dValue.second );
	}
	return sValue;
}


static CSphQuery AllRowsQuery ( const char * szTable )
{
	CSphQuery tQuery;
	tQuery.m_sIndexes = szTable;
	tQuery.m_sSelect = "*";
	tQuery.m_iLimit = MAX_BUDDY_ROWS;
	tQuery.m_iMaxMatches = MAX_BUDDY_ROWS;
	CSphQueryItem & tItem = tQuery.m_dItems.Add();
	tItem.m_sExpr = "*";
	tItem.m_sAlias = "*";
	return tQuery;
}


static bool ReadBuddyRows ( CSphVector<BuddyRow_t> & dRows, CSphString & sError )
{
	return SelectRows ( AllRowsQuery ( BUDDY_PLACEMENT_TABLE ), [&dRows] ( const AggrResult_t & tRes, const VecTraits_T<CSphMatch> & dMatches )
	{
		const CSphColumnInfo * pShards = tRes.m_tSchema.GetAttr ( "shards" );
		for ( const CSphMatch & tMatch : dMatches )
		{
			BuddyRow_t & tRow = dRows.Add();
			tRow.m_sCluster = GetRowString ( tRes.m_tSchema, tMatch, "cluster" );
			tRow.m_sNode = GetRowString ( tRes.m_tSchema, tMatch, "node" );
			tRow.m_sTable = GetRowString ( tRes.m_tSchema, tMatch, "table" );
			if ( !pShards )
				continue;

			ByteBlob_t dShards = sphUnpackPtrAttr ( (const BYTE *)tMatch.GetAttr ( pShards->m_tLocator ) );
			for ( DWORD uShard : VecTraits_T<DWORD> ( (DWORD *)dShards.first, dShards.second / sizeof(DWORD) ) )
				if ( uShard<(DWORD)MAX_SHARDS )
					tRow.m_dShards.Add ( (int)uShard );
		}
		return true;
	}, sError );
}


// Buddy's rebalance drops the sharded table and creates it again on each node, by statements which it queues. A cut in
// between leaves nodes without the table, and only the queue knows what it was. dCreates has the settings of each change
static bool ReadQueuedChanges ( const CSphString & sTable, CSphVector<QueuedChange_t> & dChanges, CSphVector<CreateTableSettings_t> & dCreates, CSphString & sError )
{
	if ( !GetServed ( BUDDY_QUEUE_TABLE ) )
		return true;

	return SelectRows ( AllRowsQuery ( BUDDY_QUEUE_TABLE ), [&] ( const AggrResult_t & tRes, const VecTraits_T<CSphMatch> & dMatches )
	{
		const CSphColumnInfo * pId = tRes.m_tSchema.GetAttr ( "id" );
		const CSphColumnInfo * pCreated = tRes.m_tSchema.GetAttr ( "created_at" );
		for ( const CSphMatch & tMatch : dMatches )
		{
			// the text is only parsed: nothing of the queue is run as it is
			const CSphString sQuery = GetRowString ( tRes.m_tSchema, tMatch, "query" );
			CSphVector<SqlStmt_t> dStmt;
			CSphString sParseError;
			if ( !pId || !pCreated || !sphParseSqlQuery ( FromStr ( sQuery ), dStmt, sParseError, GlobalCollation() ) || dStmt.GetLength()!=1
				|| dStmt[0].m_sIndex!=sTable || ( dStmt[0].m_eStmt!=STMT_CREATE_TABLE && dStmt[0].m_eStmt!=STMT_DROP_TABLE ) )
				continue;

			QueuedChange_t & tChange = dChanges.Add();
			tChange.m_iCreated = tMatch.GetAttr ( pCreated->m_tLocator );
			tChange.m_iId = tMatch.GetAttr ( pId->m_tLocator );
			tChange.m_sNode = GetRowString ( tRes.m_tSchema, tMatch, "node" );
			tChange.m_sGroup = GetRowString ( tRes.m_tSchema, tMatch, "operation_group" );
			tChange.m_bCreate = dStmt[0].m_eStmt==STMT_CREATE_TABLE;
			tChange.m_bDone = GetRowString ( tRes.m_tSchema, tMatch, "status" )=="processed";
			dCreates.Add ( dStmt[0].m_tCreateTable );
		}
		return true;
	}, sError );
}


// the CREATE TABLE of a sharded table which this node still has to run, or null
static const CreateTableSettings_t * GetQueuedCreate ( const CSphVector<QueuedChange_t> & dChanges, const CSphVector<CreateTableSettings_t> & dCreates )
{
	const int iCreate = PickQueuedCreate ( dChanges, szIncomingProto() );
	if ( iCreate<0 )
		return nullptr;

	const CreateTableSettings_t & tCreate = dCreates[iCreate];
	const bool bSharded = tCreate.m_sLike.IsEmpty() && !tCreate.m_bWithData && !IsShardedCreate ( tCreate )
		&& tCreate.m_dOpts.any_of ( [] ( const NameValueStr_t & tOpt ) { return tOpt.m_sName=="type" && tOpt.m_sValue=="shard"; } );
	return bSharded ? &tCreate : nullptr;
}


// a key of Buddy's state with its value as JSON
struct BuddyState_t
{
	CSphString	m_sKey;
	CSphString	m_sValue;
};


static bool ReadBuddyState ( CSphVector<BuddyState_t> & dState, CSphString & sError )
{
	if ( !GetServed ( BUDDY_STATE_TABLE ) )
		return true;

	return SelectRows ( AllRowsQuery ( BUDDY_STATE_TABLE ), [&dState] ( const AggrResult_t & tRes, const VecTraits_T<CSphMatch> & dMatches )
	{
		const CSphColumnInfo * pValue = tRes.m_tSchema.GetAttr ( "value" );
		for ( const CSphMatch & tMatch : dMatches )
		{
			BuddyState_t & tState = dState.Add();
			tState.m_sKey = GetRowString ( tRes.m_tSchema, tMatch, "key" );
			ByteBlob_t dValue = pValue ? tMatch.FetchAttrData ( pValue->m_tLocator, nullptr ) : ByteBlob_t { nullptr, 0 };
			if ( !dValue.second )
				continue;

			JsonEscapedBuilder sJson;
			sphJsonFormat ( sJson, dValue.first );
			tState.m_sValue = sJson.cstr();
		}
		return true;
	}, sError );
}


// where Buddy is about to move the shards of the table: it makes the tables of the nodes first, and writes its rows once
// all are made
static CSphVector<StrVec_t> GetPendingRouting ( const CSphVector<BuddyState_t> & dState, const CSphString & sTable )
{
	CSphVector<StrVec_t> dPending;
	const CSphString sKey = SphSprintf ( "%s%s", BUDDY_PENDING_KEY, sTable.cstr() );
	int iState = dState.GetFirst ( [&sKey] ( const BuddyState_t & tState ) { return tState.m_sKey==sKey; } );
	if ( iState<0 || dState[iState].m_sValue.IsEmpty() )
		return dPending;

	// Buddy keeps a value as the only item of an array
	JsonObj_c tValue ( dState[iState].m_sValue.cstr() );
	if ( !tValue || !tValue.Size() )
		return dPending;

	JsonObj_c tScheme = tValue[0];
	for ( int i=0; i<tScheme.Size(); ++i )
	{
		JsonObj_c tRow = tScheme[i];
		CSphString sRowError;
		JsonObj_c tNode = tRow.GetStrItem ( "node", sRowError );
		if ( !tNode )
			continue;

		const CSphString sNode = tNode.StrVal();
		JsonObj_c tShards = tRow.GetArrayItem ( "shards", sRowError );
		for ( int j=0; j<tShards.Size(); ++j )
		{
			const int64_t iShard = tShards[j].IntVal();
			if ( iShard<0 || iShard>=MAX_SHARDS )
				continue;
			if ( iShard>=dPending.GetLength() )
				dPending.Resize ( (int)iShard+1 );
			dPending[(int)iShard].Add ( sNode );
		}
	}

	return dPending;
}


// the settings of the table which the nodes get: those of the table of this node, or of one whose routing was picked
static CSphString PickTableMeta ( const CSphVector<ShardReport_t> & dReports, const CSphVector<ShardNodeState_t> & dStates, const CSphVector<StrVec_t> & dRouted )
{
	for ( const auto & tReport : dReports )
		if ( !tReport.m_sMeta.IsEmpty() && tReport.m_tState.m_sNode==szIncomingProto() )
			return tReport.m_sMeta;

	ARRAY_FOREACH ( i, dReports )
		if ( !dReports[i].m_sMeta.IsEmpty() && !dStates[i].m_dRouted.IsEmpty() && IsSameRouting ( dStates[i].m_dRouted, dRouted ) )
			return dReports[i].m_sMeta;

	return CSphString();
}


// an agent of a CREATE TABLE per shard, as for a table which Buddy made
static StrVec_t ShardAgents ( const CSphString & sTable, const CSphVector<StrVec_t> & dHolders )
{
	StrVec_t dAgents;
	ARRAY_FOREACH ( iShard, dHolders )
	{
		StringBuilder_c sMirrors ( "|" );
		for ( const auto & sNode : dHolders[iShard] )
			sMirrors << SphSprintf ( "%s:%s", sNode.cstr(), ShardName ( sTable, iShard ).cstr() );
		if ( !dHolders[iShard].IsEmpty() )
			dAgents.Add ( sMirrors.cstr() );
	}
	return dAgents;
}


// the agents of the queued statement name where Buddy was about to move the shards. The table gets the copies which are
// complete instead: should the daemon die before the adoption, its routing is what the next try reads
static bool CreateQueuedTable ( const CSphString & sTable, CreateTableSettings_t tCreate, const ShardLayout_t & dLayout, const StrVec_t & dSources, CSphString & sError )
{
	CSphVector<StrVec_t> dComplete = GetShardHolders ( dLayout );
	ARRAY_FOREACH ( iShard, dComplete )
		if ( !dSources[iShard].IsEmpty() )
		{
			dComplete[iShard].Reset();
			dComplete[iShard].Add ( dSources[iShard] );
		}

	ARRAY_FOREACH ( i, tCreate.m_dOpts )
		if ( tCreate.m_dOpts[i].m_sName=="agent" )
			tCreate.m_dOpts.Remove ( i-- );
	for ( const auto & sAgent : ShardAgents ( sTable, dComplete ) )
		tCreate.m_dOpts.Add ( { "agent", sAgent } );

	TableNameReservation_c tName;
	if ( !tName.Reserve ( sTable, NameUse_e::CREATE, sError ) )
		return false;

	StrVec_t dWarnings;
	if ( !CreateNewIndexConfigless ( sTable, tCreate, dWarnings, sError ) )
		return false;

	for ( const auto & sWarning : dWarnings )
		sphWarning ( "sharded table '%s': %s", sTable.cstr(), sWarning.cstr() );

	return true;
}


// for a table which no node has and which Buddy was not about to create: where its shards are, and how to make it
static CSphString DescribeOrphan ( const CSphString & sTable, const ShardLayout_t & dLayout )
{
	StringBuilder_c sAgents ( " " );
	for ( const auto & sAgent : ShardAgents ( sTable, GetShardHolders ( dLayout ) ) )
		sAgents << SphSprintf ( "agent='%s'", sAgent.cstr() );

	return SphSprintf ( "If the table is wanted, run CREATE TABLE %s (<the columns of %s>) type='shard' %s on this node. If not, drop its shard tables",
		sTable.cstr(), ShardName ( sTable, 0 ).cstr(), sAgents.cstr() );
}


// the shards which have a copy in the cluster: every node which has one, and those which the shard is current on
static CSphString DescribeShards ( const CSphString & sTable, const CSphString & sCluster, const CSphVector<ShardNodeState_t> & dStates, const CSphVector<StrVec_t> & dCurrent )
{
	StringBuilder_c sOut ( "; " );
	ARRAY_FOREACH ( iShard, dCurrent )
	{
		StrVec_t dHolders;
		bool bInCluster = false;
		for ( const auto & tState : dStates )
			for ( const auto & tCopy : tState.m_dCopies )
				if ( tCopy.m_iShard==iShard )
				{
					dHolders.Add ( tState.m_sNode );
					bInCluster |= tCopy.m_sCluster==sCluster;
				}

		if ( bInCluster )
			sOut << SphSprintf ( "%s is on %s, current on %s", ShardName ( sTable, iShard ).cstr(), Vec2Str ( dHolders ).cstr(), Vec2Str ( dCurrent[iShard] ).cstr() );
	}
	return sOut.cstr();
}


// what each node with the table reads each shard from
static CSphString DescribeRoutings ( const CSphString & sTable, const CSphVector<ShardNodeState_t> & dStates )
{
	StringBuilder_c sOut ( "; " );
	for ( const auto & tState : dStates )
	{
		StringBuilder_c sShards ( ", " );
		ARRAY_FOREACH ( iShard, tState.m_dRouted )
			sShards << SphSprintf ( "%s from %s", ShardName ( sTable, iShard ).cstr(), Vec2Str ( tState.m_dRouted[iShard] ).cstr() );
		if ( !tState.m_dRouted.IsEmpty() )
			sOut << SphSprintf ( "%s reads %s", tState.m_sNode.cstr(), sShards.cstr() );
	}
	return sOut.cstr();
}


// After every daemon was stopped, nobody else starts a shard cluster of Buddy's: --new-cluster is not for shard clusters,
// and the rebalancing looks after tables with a layout only
static void RestartBuddyClusters ( const CSphString & sCluster, const CSphString & sTable, const CSphVector<WaitedCluster_t> & dWaited,
	const CSphVector<ShardNodeState_t> & dStates, const CSphVector<StrVec_t> & dCurrent, bool bSayBlocked )
{
	// the same steps and the same choice of the node to start from as for the clusters of the daemon
	StrVec_t dBlocked;
	CSphVector<ShardAction_t> dActions = PlanWaitedRestarts ( dWaited, dStates, dBlocked );
	CSphString sError;
	if ( !RunShardActions ( sCluster, sTable, dActions, sError ) )
		sphWarning ( "sharded table '%s': %s", sTable.cstr(), sError.cstr() );

	if ( !bSayBlocked )
		return;

	for ( const auto & tWaited : dWaited )
		if ( dBlocked.Contains ( tWaited.m_sName ) )
			sphWarning ( "sharded table '%s': cluster '%s' of its shards does not start by itself, as it is not known which of the nodes %s has all writes. Run SET CLUSTER %s GLOBAL 'pc.bootstrap' = 1 on the one whose data to keep. Its shards: %s",
				sTable.cstr(), tWaited.m_sName.cstr(), Vec2Str ( tWaited.m_dMembers ).cstr(), tWaited.m_sName.cstr(), DescribeShards ( sTable, tWaited.m_sName, dStates, dCurrent ).cstr() );
}


static CSphString DescribeMember ( const CSphVector<ShardNodeState_t> & dStates, const CSphString & sNode, const CSphString & sCluster )
{
	int iNode = dStates.GetFirst ( [&sNode] ( const ShardNodeState_t & tState ) { return tState.m_sNode==sNode; } );
	if ( iNode<0 )
		return SphSprintf ( "%s (did not answer)", sNode.cstr() );

	const auto & dClusters = dStates[iNode].m_dClusters;
	int iCluster = dClusters.GetFirst ( [&sCluster] ( const ShardClusterState_t & tCluster ) { return tCluster.m_sName==sCluster; } );
	if ( iCluster<0 )
		return SphSprintf ( "%s (not in it)", sNode.cstr() );

	const ShardClusterState_t & tCluster = dClusters[iCluster];
	const char * szState = tCluster.m_bSynced ? "synced" : ( tCluster.m_bStarting && !tCluster.m_bStuck ? "starting" : "not started" );
	if ( tCluster.m_iSeqNo<0 )
		return SphSprintf ( "%s (%s, position unknown)", sNode.cstr(), szState );

	return SphSprintf ( "%s (%s, at write " INT64_FMT ")", sNode.cstr(), szState, tCluster.m_iSeqNo );
}


// what the takeover of a table waits for, in words
static CSphString DescribeWaited ( const StrVec_t & dView, const CSphVector<ShardReport_t> & dReports, const CSphVector<ShardNodeState_t> & dStates,
	const CSphVector<WaitedCluster_t> & dWaited )
{
	StringBuilder_c sOut ( "; " );
	for ( const auto & sNode : dView )
		if ( !dStates.any_of ( [&sNode] ( const ShardNodeState_t & tState ) { return tState.m_sNode==sNode; } ) )
			sOut << SphSprintf ( "%s did not answer", sNode.cstr() );

	for ( const auto & tReport : dReports )
		if ( !tReport.m_bSynced )
			sOut << SphSprintf ( "%s is not synced in the cluster of the table", tReport.m_tState.m_sNode.cstr() );

	for ( const auto & tWaited : dWaited )
	{
		StringBuilder_c sMembers ( ", " );
		for ( const auto & sNode : tWaited.m_dMembers )
			sMembers << DescribeMember ( dStates, sNode, tWaited.m_sName );
		sOut << SphSprintf ( "cluster '%s' on %s", tWaited.m_sName.cstr(), sMembers.cstr() );
	}

	return sOut.cstr();
}


// the takeover is tried again and again: what it waits for is said when that changes
static bool IsNewReason ( const CSphString & sTable, const CSphString & sReason )
{
	static CSphMutex tLock;
	static SmallStringHash_T<CSphString> hSaid;
	ScopedMutex_t tGuard ( tLock );
	const CSphString * pSaid = hSaid ( sTable );
	if ( pSaid && *pSaid==sReason )
		return false;

	hSaid.Delete ( sTable );
	hSaid.Add ( sReason, sTable );
	return true;
}


static bool HasLayout ( const CSphString & sTable )
{
	cDistributedIndexRefPtr_t pDist = GetDistr ( sTable );
	const ShardIndex_c * pShard = AsShard ( pDist.Ptr() );
	return pShard && !pShard->m_dLayout.IsEmpty();
}


static bool TakeOverTable ( const CSphString & sCluster, const CSphString & sTable, const CSphVector<BuddyRow_t> & dRows, const CSphVector<BuddyState_t> & dState, const StrVec_t & dView )
{
	CSphVector<StrVec_t> dListed;
	for ( const auto & tRow : dRows )
		if ( tRow.m_sCluster==sCluster && tRow.m_sTable==sTable )
			for ( int iShard : tRow.m_dShards )
			{
				if ( iShard>=dListed.GetLength() )
					dListed.Resize ( iShard+1 );
				dListed[iShard].Add ( tRow.m_sNode );
			}

	CSphString sError;
	const CSphVector<StrVec_t> dPending = GetPendingRouting ( dState, sTable );
	// with no row, or some only, Buddy was cut while it wrote the new ones
	ListByPending ( dListed, dPending );

	cDistributedIndexRefPtr_t pDist = GetDistr ( sTable );
	const bool bShard = AsShard ( pDist.Ptr() );
	// the rows may name fewer shards than the table of this node has
	int iShards = dListed.GetLength();
	while ( bShard && !GetRoutedNodes ( *pDist, ShardName ( sTable, iShards ) ).IsEmpty() )
		++iShards;

	CSphVector<ShardReport_t> dReports = AskShardNodes ( sCluster, sTable, iShards, dView );
	CSphVector<ShardNodeState_t> dStates;
	for ( const auto & tReport : dReports )
		dStates.Add ( tReport.m_tState );

	CSphVector<QueuedChange_t> dChanges;
	CSphVector<CreateTableSettings_t> dCreates;
	if ( !ReadQueuedChanges ( sTable, dChanges, dCreates, sError ) )
	{
		sphWarning ( "sharded table '%s': '%s' cannot be read: %s", sTable.cstr(), BUDDY_QUEUE_TABLE, sError.cstr() );
		return false;
	}

	// a table of a node whose CREATE is still queued was made by the takeover from that statement, or by Buddy just
	// before it was stopped: it does not say where the shards are
	for ( auto & tState : dStates )
		if ( PickQueuedCreate ( dChanges, tState.m_sNode )>=0 )
			tState.m_dRouted.Reset();

	dListed.Resize ( iShards );
	const bool bAllAnswered = dReports.GetLength()==dView.GetLength();
	// a copy which was taken out of its cluster counts for nothing below
	const CSphVector<ShardNodeState_t> dKept = DropTakenOutCopies ( dStates );
	CSphVector<StrVec_t> dRouted;
	if ( !PickCurrentRouting ( dKept, dListed, dPending, dRouted ) && bAllAnswered )
	{
		const CSphString sReason = DescribeRoutings ( sTable, dStates );
		if ( IsNewReason ( sTable, sReason ) )
			sphWarning ( "sharded table '%s': its nodes read its shards from different nodes, and it cannot be told which of them is right: %s. It is not taken over. Run DROP TABLE %s OPTION force=1 on each node which is wrong: its shard tables stay",
				sTable.cstr(), sReason.cstr(), sTable.cstr() );
		return false;
	}
	dRouted.Resize ( iShards );

	// a shard is current where statements go to, or where the rows name it when no node has the table
	CSphVector<StrVec_t> dCurrent;
	ShardLayout_t dHeld;
	ARRAY_FOREACH ( iShard, dListed )
	{
		dCurrent.Add ( dRouted[iShard].IsEmpty() ? dListed[iShard] : dRouted[iShard] );
		SetShardHolders ( dHeld, iShard, dCurrent[iShard] );
	}

	// a copy in a cluster which is not synced yet may be behind: its cluster has to be back first
	const CSphVector<ShardNodeState_t> dLive = DropLeftoverCopies ( dKept, dRouted, dListed );
	const CSphVector<WaitedCluster_t> dWaited = GetWaitedClusters ( dHeld, dLive );

	if ( !bAllAnswered || !dWaited.IsEmpty() || !dReports.all_of ( [] ( const ShardReport_t & tReport ) { return tReport.m_bSynced; } ) )
	{
		const CSphString sReason = DescribeWaited ( dView, dReports, dStates, dWaited );
		const bool bNewReason = IsNewReason ( sTable, sReason );
		if ( bNewReason )
			sphInfo ( "sharded table '%s': not taken over yet: %s", sTable.cstr(), sReason.cstr() );
		if ( bAllAnswered )
			RestartBuddyClusters ( sCluster, sTable, dWaited, dStates, dCurrent, bNewReason );
		return false;
	}

	// rows of a table which was dropped are left behind
	CSphString sMeta = PickTableMeta ( dReports, dStates, dRouted );
	if ( sMeta.IsEmpty() && dStates.all_of ( [] ( const ShardNodeState_t & tState ) { return tState.m_dCopies.IsEmpty(); } ) )
		return true;

	ShardLayout_t dLayout;
	StrVec_t dSources;
	PlanTakeOver ( dRouted, dListed, dLive, dLayout, dSources );

	if ( sMeta.IsEmpty() )
	{
		const CreateTableSettings_t * pCreate = GetQueuedCreate ( dChanges, dCreates );
		if ( !pCreate || !CreateQueuedTable ( sTable, *pCreate, dLayout, dSources, sError ) )
		{
			const CSphString sReason = sError.IsEmpty() ? DescribeOrphan ( sTable, dLayout ) : sError;
			if ( IsNewReason ( sTable, sReason ) )
				sphWarning ( "sharded table '%s' has shards, but no node to take the table from has it: it is not taken over. %s", sTable.cstr(), sReason.cstr() );
			return false;
		}
		sphInfo ( "sharded table '%s': created from the queue of Buddy, which was cut before it did", sTable.cstr() );
		cDistributedIndexRefPtr_t pCreated = GetDistr ( sTable );
		const ShardIndex_c * pShard = AsShard ( pCreated.Ptr() );
		// until the adoption is applied here the table would pass for one of the user, and a daemon which is stopped in
		// between could not join again. The meta which is sent has to be the saved one
		if ( !pShard || !SetLeftCluster ( sTable, *pShard, sCluster, false, sError ) || !ReadShardMetaFile ( *pShard, sMeta, sError ) )
		{
			sphWarning ( "sharded table '%s': %s", sTable.cstr(), sError.cstr() );
			return false;
		}
	}

	sphInfo ( "sharded table '%s': taking over from Buddy", sTable.cstr() );
	if ( AdoptShardTable ( sCluster, sTable, sMeta, dLayout, dSources, sError ) )
		return true;

	sphWarning ( "sharded table '%s': %s", sTable.cstr(), sError.cstr() );
	return false;
}


// delete them once every node can do with what its tables have: first out of the cluster, then on each node
static bool RemoveBuddyTables ( const CSphString & sCluster, const StrVec_t & dView, CSphString & sError )
{
	StrVec_t dClustered;
	for ( const auto & sTable : GetBuddyTables() )
	{
		cServedIndexRefPtr_c pServed = GetServed ( sTable );
		if ( pServed && pServed->m_sCluster==sCluster )
			dClustered.Add ( sTable );
	}

	if ( !dClustered.IsEmpty() && !ClusterAlter ( sCluster, dClustered, false, sError ) )
		return false;

	// this node is the last one: as long as it has the tables, it tries again
	StrVec_t dOthers;
	for ( const auto & sNode : dView )
		if ( sNode!=szIncomingProto() )
			dOthers.Add ( sNode );

	return RemoveBuddyTablesOn ( sCluster, dOthers, sError ) && RemoveBuddyTablesHere ( sError );
}


bool TakeOverClusterTables ( const CSphString & sCluster, const StrVec_t & dView )
{
	bool bInCluster;
	{
		cServedIndexRefPtr_c pPlacement = GetServed ( BUDDY_PLACEMENT_TABLE );
		if ( !pPlacement || ( !pPlacement->m_sCluster.IsEmpty() && pPlacement->m_sCluster!=sCluster ) )
			return true;
		bInCluster = !pPlacement->m_sCluster.IsEmpty();
	}

	CSphString sError;
	CSphVector<BuddyRow_t> dRows;
	if ( !ReadBuddyRows ( dRows, sError ) )
	{
		sphWarning ( "cluster '%s': '%s' cannot be read: %s", sCluster.cstr(), BUDDY_PLACEMENT_TABLE, sError.cstr() );
		return false;
	}

	CSphVector<BuddyState_t> dState;
	if ( !ReadBuddyState ( dState, sError ) )
	{
		sphWarning ( "cluster '%s': '%s' cannot be read: %s", sCluster.cstr(), BUDDY_STATE_TABLE, sError.cstr() );
		return false;
	}

	StrVec_t dTables, dElsewhere, dKeys;
	for ( const auto & tRow : dRows )
	{
		StrVec_t & dInto = tRow.m_sCluster==sCluster ? dTables : dElsewhere;
		if ( !dInto.Contains ( tRow.m_sTable ) )
			dInto.Add ( tRow.m_sTable );
	}
	for ( const auto & tState : dState )
		dKeys.Add ( tState.m_sKey );
	AddPendingTables ( dTables, dKeys, dElsewhere );

	// out of the cluster already, and nothing here is about it
	if ( !bInCluster && dTables.IsEmpty() )
		return true;

	// a node which is away may have the only current copy of a shard
	if ( !CheckClusterAllAlive ( sCluster, sError ) )
	{
		sphInfo ( "cluster '%s': the sharded tables of Buddy are taken over once every node is back: %s", sCluster.cstr(), sError.cstr() );
		return true;
	}

	bool bAll = true;
	for ( const auto & sTable : dTables )
		if ( !HasLayout ( sTable ) )
			bAll &= TakeOverTable ( sCluster, sTable, dRows, dState, dView );

	if ( !bAll )
		return false;

	if ( RemoveBuddyTables ( sCluster, dView, sError ) )
		return true;

	sphWarning ( "cluster '%s': the tables of Buddy are not removed yet: %s", sCluster.cstr(), sError.cstr() );
	return false;
}


// a table of this node only: its shards are all here, so its layout has this node for each of them
static bool TakeOverLocalTable ( const CSphString & sTable, const CSphVector<int> & dShards, CSphString & sError )
{
	cDistributedIndexRefPtr_t pDist = GetDistr ( sTable );
	const ShardIndex_c * pShard = AsShard ( pDist.Ptr() );
	if ( !pShard || !pShard->m_dLayout.IsEmpty() || !pShard->m_sCluster.IsEmpty() )
		return true;

	ShardLayout_t dLayout;
	dLayout.Add().m_sNode = szIncomingProto();
	dLayout[0].m_dShards = dShards;
	dLayout[0].m_dShards.Sort();

	DistributedIndexRefPtr_t pIdx ( pShard->Clone() );
	ShardIndex_c & tShard = *AsShard ( pIdx.Ptr() );
	SetShardLayout ( tShard, dLayout );
	if ( !SaveShardMeta ( sTable.cstr(), tShard, sError ) )
		return false;

	g_pDistIndexes->AddOrReplace ( pIdx, sTable );
	return true;
}


bool RemoveBuddyTablesHere ( CSphString & sError )
{
	StrVec_t dBuddy = GetBuddyTables();
	if ( dBuddy.IsEmpty() )
		return true;

	// a table of no cluster has a row on the node which has it
	CSphVector<BuddyRow_t> dRows;
	if ( GetServed ( BUDDY_PLACEMENT_TABLE ) && !ReadBuddyRows ( dRows, sError ) )
		return false;

	for ( const auto & tRow : dRows )
		if ( tRow.m_sCluster.IsEmpty() )
			if ( std::optional<CSphVector<int>> dShards = GetLocalShards ( tRow.m_sTable ) )
				if ( !TakeOverLocalTable ( tRow.m_sTable, *dShards, sError ) )
					return false;

	ConfigChange_c tChange;
	return tChange.IsAllowed ( sError ) && RemoveTables ( dBuddy, sError ) && SaveConfigInt ( sError );
}


void TakeOverLocalTables()
{
	{
		cServedIndexRefPtr_c pPlacement = GetServed ( BUDDY_PLACEMENT_TABLE );
		if ( !pPlacement || !pPlacement->m_sCluster.IsEmpty() )
			return;
	}

	// without replication the config would be saved without its clusters
	if ( !ReplicationEnabled() && !GetClustersInt().IsEmpty() )
		return;

	CSphString sError;
	CSphVector<BuddyRow_t> dRows;
	// rows of a cluster are for its leading node
	if ( ReadBuddyRows ( dRows, sError ) && dRows.any_of ( [] ( const BuddyRow_t & tRow ) { return !tRow.m_sCluster.IsEmpty(); } ) )
		return;

	if ( !sError.IsEmpty() || !RemoveBuddyTablesHere ( sError ) )
		sphWarning ( "the sharded tables of Buddy are not taken over: %s", sError.cstr() );
}
