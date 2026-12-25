//
// Copyright (c) 2026, Manticore Software LTD (https://manticoresearch.com)
// All rights reserved
//
// This program is free software; you can redistribute it and/or modify
// it under the terms of the GNU General Public License. You should have
// received a copy of the GPL license along with this program; if you
// did not, you can find it at http://www.gnu.org/
//

// What keeps the sharded tables of a cluster as their layout says, and gives them a new layout when nodes are lost or
// added. Each step compares what is wanted with what the nodes have, so it can be repeated after anything stops it.

#include "sharding_rebalance.h"

#include "coroutine.h"
#include "searchdaemon.h"
#include "searchdha.h"
#include "searchdreplication.h"
#include "replication/configuration.h"
#include "sharding_cluster.h"
#include "sharding_ddl.h"
#include "sharding_takeover.h"
#include "sphinxutils.h"

// how long a lost node is given to return before its shards get new replicas
static constexpr int SHARD_GRACE_MS = 5000;
// a run which needs more steps than this for one table is stuck
static constexpr int MAX_SHARD_STEPS = 64;
// the longest pause between two runs while a table is not as wanted and nothing happens
static constexpr int SHARD_RETRY_MAX_MS = 60000;
// each event restarts the wait, so that the view settles before a run. Events which do not stop must not put it off for ever
static constexpr int64_t SHARD_MAX_PUT_OFF_US = 3*SHARD_GRACE_MS*1000;

static CSphMutex g_tJobsLock;
// by cluster; a job which is there runs, and runs once more when the value is set
static SmallStringHash_T<bool> g_hJobs GUARDED_BY ( g_tJobsLock );
// by cluster, the node which led at the last run
static SmallStringHash_T<CSphString> g_hLeaders GUARDED_BY ( g_tJobsLock );
// shard clusters which were reported to be read-only
static SmallStringHash_T<CSphString> g_hReported GUARDED_BY ( g_tJobsLock ); // read-only shard cluster to the reason said last
// by table, the problem which was said last, so that a retry does not say it again
static SmallStringHash_T<CSphString> g_hProblems GUARDED_BY ( g_tJobsLock );


// false when the table has this problem already
static bool IsNewProblem ( const CSphString & sTable, const CSphString & sProblem )
{
	ScopedMutex_t tLock ( g_tJobsLock );
	const CSphString * pSaid = g_hProblems ( sTable );
	if ( pSaid && *pSaid==sProblem )
		return false;

	g_hProblems.Delete ( sTable );
	g_hProblems.Add ( sProblem, sTable );
	return true;
}


static void ForgetProblem ( const CSphString & sTable )
{
	ScopedMutex_t tLock ( g_tJobsLock );
	g_hProblems.Delete ( sTable );
}


// what the job reads of a table. It does not hold the table itself, which a change waits to be released
struct ShardTableState_t
{
	ShardLayouts_t			m_tLayouts;
	CSphVector<int64_t>		m_dVersions;
	int64_t					m_iVersion = 0;
};


static std::optional<ShardTableState_t> ReadShardTable ( const CSphString & sCluster, const CSphString & sTable )
{
	cDistributedIndexRefPtr_t pDist = GetDistr ( sTable );
	const ShardIndex_c * pShard = AsShard ( pDist.Ptr() );
	// a table of the cluster which has neither a layout nor a change which makes one is being taken over from Buddy
	if ( !pShard || pShard->m_sCluster!=sCluster || IsAddedWithShards ( *pShard ) || ( pShard->m_dLayout.IsEmpty() && !pShard->m_tTarget.m_iChangeId ) )
		return std::nullopt;

	ShardTableState_t tState;
	tState.m_tLayouts = { pShard->m_dLayout, pShard->m_tTarget };
	tState.m_dVersions = pShard->m_dShardVersions;
	tState.m_iVersion = pShard->m_iLayoutVersion;
	return tState;
}


// sharded tables of the cluster; dUsed gets the shard clusters of all but sSkip
static StrVec_t GetShardedTables ( const CSphString & sCluster, const CSphString & sSkip, StrVec_t * pUsed=nullptr )
{
	StrVec_t dTables;
	auto pDistributed = g_pDistIndexes->GetHash();
	for ( const auto & tIt : *pDistributed )
	{
		const ShardIndex_c * pShard = AsShard ( tIt.second.Ptr() );
		if ( !pShard || pShard->m_sCluster.IsEmpty() )
			continue;

		if ( pShard->m_sCluster==sCluster )
			dTables.Add ( tIt.first );
		if ( pUsed && tIt.first!=sSkip )
			pUsed->Append ( GetUsedShardClusters ( { pShard->m_dLayout, pShard->m_tTarget } ) );
	}

	return dTables;
}


// shard clusters which nothing can restart: said once for each reason, until they are back
static void ReportReadOnly ( const CSphString & sTable, const CSphString & sTableCluster, const CSphVector<StrVec_t> & dSets, const CSphVector<ShardNodeState_t> & dStates, const StrVec_t & dBlocked, const StrVec_t & dView )
{
	ScopedMutex_t tLock ( g_tJobsLock );
	for ( const auto & dNodes : dSets )
	{
		if ( dNodes.GetLength()<2 )
			continue;

		CSphString sCluster = ShardClusterName ( dNodes );
		if ( !dBlocked.Contains ( sCluster ) )
		{
			g_hReported.Delete ( sCluster );
			continue;
		}

		CSphString sLacking = FindLackingAhead ( dNodes, dStates, sCluster );
		StringBuilder_c sMissing ( "," );
		StringBuilder_c sLeft ( "," );
		for ( const auto & sNode : dNodes )
		{
			if ( !dView.Contains ( sNode ) )
				sLeft << sNode;
			if ( !dView.Contains ( sNode ) || !dStates.any_of ( [&sNode] ( const ShardNodeState_t & tState ) { return tState.m_sNode==sNode; } ) )
				sMissing << sNode;
		}

		CSphString sReason;
		sReason.SetSprintf ( "%s/%s", sLacking.scstr(), sMissing.IsEmpty() ? "" : sMissing.cstr() );
		const CSphString * pSaid = g_hReported ( sCluster );
		if ( pSaid && *pSaid==sReason )
			continue;

		g_hReported.Delete ( sCluster );
		g_hReported.Add ( sReason, sCluster );
		if ( !sLacking.IsEmpty() )
		{
			sphWarning ( "sharded table '%s': shard cluster %s is not restarted: node %s has later writes than the others, but lacks rows of the cluster "
				"(a write failed there). Its shards are read-only. To restart it, run on the node whose data to keep: SET CLUSTER %s GLOBAL 'pc.bootstrap' = 1",
				sTable.cstr(), sCluster.cstr(), sLacking.cstr(), sCluster.cstr() );
			continue;
		}

		if ( !sMissing.IsEmpty() )
		{
			// such a node may be up: the administrator has to bring it back into the cluster of the table first
			CSphString sNotIn;
			if ( !sLeft.IsEmpty() )
				sNotIn.SetSprintf ( "Not in cluster '%s': %s. ", sTableCluster.cstr(), sLeft.cstr() );
			sphWarning ( "sharded table '%s': shard cluster %s has no majority and cannot tell whether it has all writes; missing nodes: %s. %s"
				"Its shards are read-only until they return. If they are gone for good, run on one of its nodes: SET CLUSTER %s GLOBAL 'pc.bootstrap' = 1. "
				"Writes which only the missing nodes have are dropped when they return",
				sTable.cstr(), sCluster.cstr(), sMissing.cstr(), sNotIn.scstr(), sCluster.cstr() );
			continue;
		}

		StringBuilder_c sCopies ( ", " );
		for ( const auto & tState : dStates )
			for ( const auto & tCopy : tState.m_dCopies )
				if ( tCopy.m_sCluster==sCluster )
					sCopies.Sprintf ( "%s on %s", ShardName ( sTable, tCopy.m_iShard ).cstr(), tState.m_sNode.cstr() );

		sphWarning ( "sharded table '%s': shard cluster %s is not restarted: all its nodes answer, but the positions of their copies are not known or "
			"are of different histories, so it cannot tell which has all writes. Its shards are read-only. Compare SELECT COUNT(*) of %s. "
			"Then run on the node whose data to keep: SET CLUSTER %s GLOBAL 'pc.bootstrap' = 1; writes which only other nodes have are dropped",
			sTable.cstr(), sCluster.cstr(), sCopies.cstr(), sCluster.cstr() );
	}
}


// the change in progress can not be finished when a node which it needs is gone
static bool IsChangeLost ( const ShardTarget_t & tTarget, const StrVec_t & dView )
{
	return tTarget.m_dLayout.any_of ( [&dView] ( const ShardNode_t & tNode ) { return !tNode.m_dShards.IsEmpty() && !dView.Contains ( tNode.m_sNode ); } )
		|| tTarget.m_dSources.any_of ( [&dView] ( const CSphString & sSource ) { return !sSource.IsEmpty() && !dView.Contains ( sSource ); } );
}


static bool IsSameTarget ( const ShardTarget_t & tFirst, const ShardTarget_t & tSecond )
{
	CSphVector<StrVec_t> dFirst = GetShardHolders ( tFirst.m_dLayout );
	CSphVector<StrVec_t> dSecond = GetShardHolders ( tSecond.m_dLayout );
	if ( dFirst.GetLength()!=dSecond.GetLength() || tFirst.m_dSources.GetLength()!=tSecond.m_dSources.GetLength() )
		return false;

	ARRAY_FOREACH ( i, dFirst )
		if ( dFirst[i].GetLength()!=dSecond[i].GetLength() || !dFirst[i].all_of ( [&] ( const CSphString & sNode ) { return dSecond[i].Contains ( sNode ); } ) )
			return false;

	ARRAY_FOREACH ( i, tFirst.m_dSources )
		if ( tFirst.m_dSources[i]!=tSecond.m_dSources[i] )
			return false;

	return true;
}


// whether every node of the target has the shards which move to it
static bool IsChangeDone ( const ShardTarget_t & tTarget, const CSphVector<ShardWanted_t> & dWanted, const CSphVector<ShardNodeState_t> & dStates )
{
	CSphVector<StrVec_t> dHolders = GetShardHolders ( tTarget.m_dLayout );
	ARRAY_FOREACH ( i, tTarget.m_dSources )
		if ( !tTarget.m_dSources[i].IsEmpty() && !IsShardPlaced ( dWanted[i], dStates, i, dHolders[i] ) )
			return false;

	return true;
}


static void LogNewLayout ( const ShardLayout_t & dLayout, const StrVec_t & dView )
{
	StringBuilder_c sLost ( ", " );
	for ( const auto & tNode : dLayout )
		if ( !dView.Contains ( tNode.m_sNode ) )
			sLost << tNode.m_sNode;

	if ( sLost.IsEmpty() )
		sphInfo ( "Rebalancing due to cluster topology change (likely new nodes)" );
	else
		sphInfo ( "Rebalancing due to inactive nodes: %s", sLost.cstr() );
}


// the layout which a whole table should have; true when the table has it
static bool StartChange ( const CSphString & sCluster, const CSphString & sTable, const ShardTableState_t & tTable, const CSphVector<ShardNodeState_t> & dStates, const StrVec_t & dView )
{
	const ShardLayout_t & dLayout = tTable.m_tLayouts.m_dCurrent;
	ShardTarget_t tTarget;
	ShardPlan_e ePlan = PlanShardLayout ( dLayout, dView, tTarget.m_dLayout );
	if ( ePlan==ShardPlan_e::SAME )
		return true;

	if ( ePlan!=ShardPlan_e::CHANGE )
	{
		const char * szWhy = ePlan==ShardPlan_e::RF1_LOST ? "RF=1 and nodes are inactive" : "fewer living nodes than replicas";
		if ( IsNewProblem ( sTable, szWhy ) )
			sphInfo ( "Skipping rebalance for table %s: %s", sTable.cstr(), szWhy );
		return false;
	}

	// a shard which has no copy with all rows can not be copied
	if ( !PickShardSources ( tTable.m_tLayouts, dStates, tTarget.m_dLayout, tTarget.m_dSources ) )
	{
		if ( IsNewProblem ( sTable, "no source" ) )
			sphWarning ( "sharded table '%s': a shard has no copy with all rows on the living nodes, so nothing is moved", sTable.cstr() );
		return false;
	}

	tTarget.m_iChangeId = UidShort();
	ShardChangeLead_c tLead ( tTarget.m_iChangeId );
	CSphString sError;
	if ( PrepareShardChange ( sCluster, sTable, tTable.m_iVersion, 0, tTarget, sError ) )
		LogNewLayout ( dLayout, dView );
	else if ( IsNewProblem ( sTable, sError ) )
		sphWarning ( "sharded table '%s': %s", sTable.cstr(), sError.cstr() );

	return false;
}


// a change which has nothing left to do with the nodes: finish it, or choose another target when a node of it is gone
static bool FinishChange ( const CSphString & sCluster, const CSphString & sTable, const ShardTableState_t & tTable, const CSphVector<ShardWanted_t> & dWanted,
	const CSphVector<ShardNodeState_t> & dStates, const StrVec_t & dView, bool & bDone, CSphString & sError )
{
	const ShardTarget_t & tOld = tTable.m_tLayouts.m_tTarget;
	if ( IsChangeDone ( tOld, dWanted, dStates ) )
		return ActivateShardChange ( sCluster, sTable, tOld.m_iChangeId, sError );

	bDone = true;
	if ( !IsChangeLost ( tOld, dView ) )
		return false;

	ShardTarget_t tTarget;
	ShardPlan_e ePlan = PlanShardLayout ( tTable.m_tLayouts.m_dCurrent, dView, tTarget.m_dLayout );
	if ( ePlan==ShardPlan_e::SAME )
		tTarget.m_dLayout = tTable.m_tLayouts.m_dCurrent;
	// without another target or a copy to move, the change waits for the lost node
	if ( ePlan==ShardPlan_e::RF1_LOST || ePlan==ShardPlan_e::TOO_FEW || !PickShardSources ( tTable.m_tLayouts, dStates, tTarget.m_dLayout, tTarget.m_dSources )
		|| IsSameTarget ( tOld, tTarget ) )
		return true;

	bDone = false;
	tTarget.m_iChangeId = UidShort();
	sphInfo ( "sharded table '%s': a node of the change in progress is gone, the target is changed", sTable.cstr() );
	ShardChangeLead_c tLead ( tTarget.m_iChangeId );
	return PrepareShardChange ( sCluster, sTable, tTable.m_iVersion, tOld.m_iChangeId, tTarget, sError );
}


static CSphString DescribeShardClusters ( const CSphVector<ShardNodeState_t> & dNodes )
{
	StringBuilder_c sResult ( ", " );
	for ( const auto & tNode : dNodes )
		for ( const auto & tCluster : tNode.m_dClusters )
			sResult.Appendf ( "%.6s at %s %s%s%s%s write " INT64_FMT, tCluster.m_sName.cstr(), tNode.m_sNode.cstr(),
				tCluster.m_bSynced ? "synced" : tCluster.m_bStuck ? "stuck" : tCluster.m_bStarting ? "joining" : "not synced",
				tCluster.m_bLacksRows ? " lacks-writes" : "", tCluster.m_bNoState ? " awaits-state" : tCluster.m_bStale ? " stale" : "", tCluster.m_bLastToLeave ? " left-last" : "", tCluster.m_iSeqNo );
	return sResult.cstr();
}


static CSphString DescribeShardActions ( const CSphVector<ShardAction_t> & dActions )
{
	if ( dActions.IsEmpty() )
		return "none";

	StringBuilder_c sResult ( ", " );
	for ( const auto & tAction : dActions )
		sResult.Appendf ( "%s at %s of %.6s", GetShardActionName ( tAction.m_eKind ), tAction.m_sNode.cstr(), tAction.m_sCluster.cstr() );
	return sResult.cstr();
}


// true when the table is as wanted or is not this node's to look after
static bool ReconcileTable ( const CSphString & sCluster, const CSphString & sTable, const StrVec_t & dView )
{
	CSphVector<ShardAction_t> dLast;
	for ( int iStep=0; iStep<MAX_SHARD_STEPS; ++iStep )
	{
		std::optional<ShardTableState_t> tTable = ReadShardTable ( sCluster, sTable );
		if ( !tTable )
			return true;

		const ShardTarget_t & tTarget = tTable->m_tLayouts.m_tTarget;
		bool bChange = tTarget.m_iChangeId!=0;
		int iShards = GetShardCount ( bChange ? tTarget.m_dLayout : tTable->m_tLayouts.m_dCurrent );
		CSphVector<ShardReport_t> dReports = AskShardNodes ( sCluster, sTable, iShards, dView );

		// another node may lead the change; so may one which does not answer
		if ( bChange && dReports.any_of ( [&tTarget] ( const ShardReport_t & tReport ) { return tReport.m_dRunning.Contains ( tTarget.m_iChangeId ); } ) )
		{
			sphLogDebug ( "sharded table '%s': another node runs the change in progress", sTable.cstr() );
			return false;
		}
		if ( dReports.GetLength()!=dView.GetLength() )
		{
			sphLogDebug ( "sharded table '%s': %d of %d nodes answered", sTable.cstr(), dReports.GetLength(), dView.GetLength() );
			return false;
		}
		// a node which joins asks for a new run once it is synced
		if ( !dReports.all_of ( [] ( const ShardReport_t & tReport ) { return tReport.m_bSynced; } ) )
		{
			sphLogDebug ( "sharded table '%s': a node is not synced in cluster '%s' yet", sTable.cstr(), sCluster.cstr() );
			return false;
		}

		if ( bChange && tTable->m_tLayouts.m_dCurrent.IsEmpty() )
		{
			sphInfo ( "sharded table '%s': cancelling a change which was not finished", sTable.cstr() );
			CancelShardCreate ( sCluster, sTable, tTarget.m_iChangeId, tTarget.m_dLayout, dView );
			return false;
		}

		CSphVector<ShardNodeState_t> dStates;
		for ( const auto & tReport : dReports )
			dStates.Add ( tReport.m_tState );

		CSphVector<ShardWanted_t> dWanted = GetWantedShards ( tTable->m_tLayouts, tTable->m_dVersions, tTable->m_iVersion );
		StrVec_t dUsed, dBlocked;
		GetShardedTables ( sCluster, sTable, &dUsed );
		CSphVector<ShardAction_t> dActions;
		// a change may need a cluster which only the current layout has as its source: a node of it is gone, or both members of
		// that cluster were restarted
		if ( bChange )
			dActions = PlanClusterRestarts ( tTable->m_tLayouts.m_dCurrent, dStates, dBlocked );
		// copies are deleted only between changes, and none while what Buddy made is not all taken over
		if ( dActions.IsEmpty() )
			dActions = PlanShardActions ( dWanted, dStates, dUsed, !bChange, dBlocked, !GetBuddyTables().IsEmpty() );
		// during a change the clusters it starts from may block it too
		CSphVector<StrVec_t> dSets = GetShardHolders ( tTable->m_tLayouts.m_dCurrent );
		for ( const auto & tWanted : dWanted )
			dSets.Add ( tWanted.m_dNodes );
		ReportReadOnly ( sTable, sCluster, dSets, dStates, dBlocked, dView );
		sphLogDebug ( "sharded table '%s'%s: %s; steps: %s; blocked: %d", sTable.cstr(), bChange ? " (change in progress)" : "",
			DescribeShardClusters ( dStates ).cstr(), DescribeShardActions ( dActions ).cstr(), dBlocked.GetLength() );
		if ( dActions.IsEmpty() && !bChange )
		{
			bool bAsWanted = dBlocked.IsEmpty() && StartChange ( sCluster, sTable, *tTable, dStates, dView );
			// a member which is joining may stay so for ever, and only the next look finds it stuck: the job has to go on
			return bAsWanted && !HasUnsyncedShardCluster ( dStates );
		}

		// the steps were run and changed nothing
		if ( !dActions.IsEmpty() && IsSameActions ( dActions, dLast ) )
		{
			sphLogDebug ( "sharded table '%s': the steps changed nothing", sTable.cstr() );
			return false;
		}

		std::optional<ShardChangeLead_c> tLead;
		if ( bChange )
			tLead.emplace ( tTarget.m_iChangeId );

		CSphString sError;
		bool bDone = false;
		bool bOk = DrainShardTable ( sCluster, sTable, dView, sError )
			&& ( dActions.IsEmpty() ? FinishChange ( sCluster, sTable, *tTable, dWanted, dStates, dView, bDone, sError ) : RunShardActions ( sCluster, sTable, dActions, sError ) );
		if ( bDone || !bOk )
		{
			if ( !bOk && IsNewProblem ( sTable, sError ) )
				sphWarning ( "sharded table '%s': %s", sTable.cstr(), sError.cstr() );
			return false;
		}
		dLast.SwapData ( dActions );
	}

	return false;
}


static bool ReconcileCluster ( const CSphString & sCluster )
{
	std::optional<ClusterStatus_t> tStatus = ClusterGetStatus ( sCluster );
	// a node without a primary view changes nothing; one which is not synced yet is scheduled again once it is
	if ( !tStatus || !tStatus->m_bSynced )
	{
		sphLogDebug ( "cluster '%s': this node is not synced in it, it decides nothing", sCluster.cstr() );
		return true;
	}

	RemoveLeftShards();

	StrVec_t dView = GetShardingNodes ( sCluster );
	bool bRemoved = RemoveTablesDroppedWhileAway ( sCluster, dView );

	// the first node of the view leads
	if ( dView.IsEmpty() || ( GetShardedTables ( sCluster, "" ).IsEmpty() && GetBuddyTables().IsEmpty() ) )
	{
		sphLogDebug ( "cluster '%s': there are no sharded tables to look after", sCluster.cstr() );
		return bRemoved;
	}

	CSphString sBefore;
	{
		ScopedMutex_t tLock ( g_tJobsLock );
		if ( const CSphString * pLeader = g_hLeaders ( sCluster ) )
			sBefore = *pLeader;
		g_hLeaders.Delete ( sCluster );
		g_hLeaders.Add ( dView[0], sCluster );
	}

	if ( dView[0]!=szIncomingProto() )
	{
		// the leader sees no new view when a node which was joining gets synced
		sphLogDebug ( "cluster '%s': node %s leads", sCluster.cstr(), dView[0].cstr() );
		KickShardingNode ( sCluster, dView[0] );
		return bRemoved;
	}

	// also when the node led nothing before, as after its start
	if ( sBefore!=dView[0] )
		sphInfo ( "cluster '%s': this node is becoming master", sCluster.cstr() );

	bool bDone = TakeOverClusterTables ( sCluster, dView ) && bRemoved;
	for ( const auto & sTable : GetShardedTables ( sCluster, "" ) )
	{
		if ( ReconcileTable ( sCluster, sTable, dView ) )
			ForgetProblem ( sTable );
		else
			bDone = false;
	}

	return bDone;
}


static void RunShardingJob ( const CSphString & sCluster )
{
	int iPauseMs = SHARD_GRACE_MS;
	int iWaitedMs = 0;
	int64_t tmPutOff = 0; // when the first event since the last run restarted the wait
	while ( !sphInterrupted() )
	{
		// a long pause is slept in parts, so that an event or a shutdown does not wait for it
		Threads::Coro::SleepMsec ( SHARD_GRACE_MS );
		// a node which stops does not take the lead
		if ( sphInterrupted() )
			break;
		iWaitedMs += SHARD_GRACE_MS;
		{
			ScopedMutex_t tLock ( g_tJobsLock );
			bool & bAgain = g_hJobs[sCluster];
			// the view changed during the wait, so wait again
			if ( bAgain )
			{
				bAgain = false;
				iPauseMs = SHARD_GRACE_MS;
				if ( !tmPutOff )
					tmPutOff = sphMicroTimer();
				if ( sphMicroTimer()-tmPutOff<SHARD_MAX_PUT_OFF_US )
				{
					iWaitedMs = 0;
					continue;
				}
			}
		}
		if ( iWaitedMs<iPauseMs )
			continue;

		iWaitedMs = 0;
		tmPutOff = 0;
		bool bDone = ReconcileCluster ( sCluster );

		ScopedMutex_t tLock ( g_tJobsLock );
		if ( g_hJobs[sCluster] )
		{
			g_hJobs[sCluster] = false;
			iPauseMs = SHARD_GRACE_MS;
		} else if ( bDone )
		{
			g_hJobs.Delete ( sCluster );
			sphLogDebug ( "cluster '%s': the sharding job ends, nothing is left to do here", sCluster.cstr() );
			return;
		} else
		{
			iPauseMs = Min ( iPauseMs*2, SHARD_RETRY_MAX_MS );
			sphLogDebug ( "cluster '%s': the sharding job looks again in %d ms", sCluster.cstr(), iPauseMs );
		}
	}
	sphLogDebug ( "cluster '%s': the sharding job ends at shutdown", sCluster.cstr() );
}


void ScheduleShardingJob ( const CSphString & sCluster )
{
	{
		ScopedMutex_t tLock ( g_tJobsLock );
		if ( bool * pAgain = g_hJobs ( sCluster ) )
		{
			*pAgain = true;
			return;
		}
		g_hJobs.Add ( false, sCluster );
	}

	sphLogDebug ( "cluster '%s': the sharding job starts", sCluster.cstr() );
	Threads::StartJob ( [sCluster] () { RunShardingJob ( sCluster ); } );
}


void ScheduleShardingJobs()
{
	// the caller is a callback of Galera, which must not wait for the list of clusters
	Threads::StartJob ( [] ()
	{
		for ( const auto & sCluster : ClusterGetNames() )
			if ( !IsShardClusterName ( sCluster ) )
				ScheduleShardingJob ( sCluster );
	});
}
