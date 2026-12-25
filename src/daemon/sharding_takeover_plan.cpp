//
// Copyright (c) 2026, Manticore Software LTD (https://manticoresearch.com)
// All rights reserved
//
// This program is free software; you can redistribute it and/or modify
// it under the terms of the GNU General Public License. You should have
// received a copy of the GPL license along with this program; if you
// did not, you can find it at http://www.gnu.org/
//

#include "sharding_takeover_plan.h"

#include "std/ints.h"

static void AddNodes ( StrVec_t & dNodes, const StrVec_t & dMore, const StrVec_t & dOnly, int iLimit )
{
	for ( const auto & sNode : dMore )
		if ( dNodes.GetLength()<iLimit && !dNodes.Contains ( sNode ) && dOnly.Contains ( sNode ) )
			dNodes.Add ( sNode );
}


void PlanTakeOver ( const CSphVector<StrVec_t> & dRouted, const CSphVector<StrVec_t> & dListed, const CSphVector<ShardNodeState_t> & dNodes, ShardLayout_t & dLayout, StrVec_t & dSources )
{
	// never fewer replicas than the rows of Buddy name: nothing is routed when it was cut between the DROP and the CREATE
	// of the table, and a table which was made from its queue routes to the complete copies only
	int iReplicas = 1;
	for ( const auto & dShard : dRouted )
		iReplicas = Max ( iReplicas, dShard.GetLength() );
	for ( const auto & dShard : dListed )
		iReplicas = Max ( iReplicas, dShard.GetLength() );

	StrVec_t dAll;
	for ( const auto & tNode : dNodes )
		dAll.Add ( tNode.m_sNode );

	dLayout.Reset();
	dSources.Reset();
	dSources.Resize ( dListed.GetLength() );
	ARRAY_FOREACH ( iShard, dListed )
	{
		StrVec_t dCopies, dSynced;
		for ( const auto & sNode : dAll )
		{
			const ShardCopy_t * pCopy = FindCopy ( dNodes, sNode, iShard );
			if ( !pCopy )
				continue;

			dCopies.Add ( sNode );
			if ( !pCopy->m_sCluster.IsEmpty() && IsSyncedIn ( dNodes, sNode, pCopy->m_sCluster ) )
				dSynced.Add ( sNode );
		}

		// the copy which statements go to has every write, unless it is behind its cluster or gone
		StrVec_t dCurrent;
		AddNodes ( dCurrent, dRouted[iShard], dSynced, dSynced.GetLength() );
		// Buddy keeps every replica of a shard in a cluster. A copy outside one may be left over: a node which joins a cluster
		// without the table keeps its old copy that way
		if ( dCurrent.IsEmpty() && dListed[iShard].GetLength()>1 )
			dCurrent = dSynced;
		if ( dCurrent.IsEmpty() )
			AddNodes ( dCurrent, dRouted[iShard], dCopies, dCopies.GetLength() );
		if ( dCurrent.IsEmpty() )
			dCurrent = dSynced;
		if ( dCurrent.IsEmpty() )
			AddNodes ( dCurrent, dListed[iShard], dCopies, dCopies.GetLength() );
		if ( dCurrent.IsEmpty() )
			dCurrent = dCopies;

		StrVec_t dHolders;
		AddNodes ( dHolders, dRouted[iShard], dCurrent, iReplicas );
		AddNodes ( dHolders, dCurrent, dCurrent, iReplicas );
		AddNodes ( dHolders, dRouted[iShard], dAll, iReplicas );
		AddNodes ( dHolders, dListed[iShard], dAll, iReplicas );
		if ( !dHolders.IsEmpty() && dCurrent.Contains ( dHolders[0] ) )
			dSources[iShard] = dHolders[0];

		SortNodes ( dHolders );
		SetShardHolders ( dLayout, iShard, dHolders );
		if ( !dSources[iShard].IsEmpty() && IsShardPlaced ( { dHolders }, dNodes, iShard, dHolders ) )
			dSources[iShard] = CSphString();
	}
}


// shard by shard, one which a routing does not name differs
bool IsSameRouting ( const CSphVector<StrVec_t> & dFirst, const CSphVector<StrVec_t> & dSecond )
{
	const StrVec_t dNone;
	for ( int i=0; i<Max ( dFirst.GetLength(), dSecond.GetLength() ); ++i )
		if ( !SameNodes ( i<dFirst.GetLength() ? dFirst[i] : dNone, i<dSecond.GetLength() ? dSecond[i] : dNone ) )
			return false;

	return true;
}


// every node which the routing names has its copy, and none of them was still receiving it
static bool IsRoutingComplete ( const CSphVector<StrVec_t> & dRouting, const CSphVector<StrVec_t> & dListed, const CSphVector<ShardNodeState_t> & dNodes )
{
	ARRAY_FOREACH ( iShard, dRouting )
	{
		// Buddy moves a shard without replicas by making an empty table on the new node first, and drops the old one once
		// the rows are there
		if ( iShard<dListed.GetLength() && dListed[iShard].GetLength()==1 && !dRouting[iShard].Contains ( dListed[iShard][0] )
			&& FindCopy ( dNodes, dListed[iShard][0], iShard ) )
			return false;

		if ( !dRouting[iShard].all_of ( [&dNodes, iShard] ( const CSphString & sNode )
		{
			const ShardCopy_t * pCopy = FindCopy ( dNodes, sNode, iShard );
			if ( !pCopy )
				return false;

			const ShardClusterState_t * pCluster = pCopy->m_sCluster.IsEmpty() ? nullptr : FindClusterState ( dNodes, sNode, pCopy->m_sCluster );
			return !pCluster || ( !pCluster->m_bNoState && !pCluster->m_bLacksRows );
		}))
			return false;
	}

	return true;
}


bool PickCurrentRouting ( const CSphVector<ShardNodeState_t> & dNodes, const CSphVector<StrVec_t> & dListed, const CSphVector<StrVec_t> & dPending, CSphVector<StrVec_t> & dRouting )
{
	struct Candidate_t
	{
		const CSphVector<StrVec_t> *	m_pRouting;
		int								m_iNodes;
	};

	CSphVector<Candidate_t> dCandidates;
	for ( const auto & tNode : dNodes )
	{
		if ( tNode.m_dRouted.IsEmpty() )
			continue;

		int iSame = dCandidates.GetFirst ( [&tNode] ( const Candidate_t & tCandidate ) { return IsSameRouting ( *tCandidate.m_pRouting, tNode.m_dRouted ); } );
		if ( iSame<0 )
			dCandidates.Add ( { &tNode.m_dRouted, 1 } );
		else
			++dCandidates[iSame].m_iNodes;
	}

	dRouting.Reset();
	const Candidate_t * pPicked = nullptr;

	// A node without the table: Buddy was cut between the DROP and the CREATE of a rebalance, and the nodes which have it
	// may all be behind. The pending layout counts then, though no node routes to it
	if ( dNodes.any_of ( [] ( const ShardNodeState_t & tNode ) { return tNode.m_dRouted.IsEmpty(); } ) )
	{
		if ( !dPending.IsEmpty() && IsRoutingComplete ( dPending, dListed, dNodes ) )
		{
			dRouting = dPending;
			return true;
		}
		// the rows, then
		if ( dCandidates.IsEmpty() )
			return true;

		for ( const auto & tCandidate : dCandidates )
			if ( !pPicked && IsSameRouting ( *tCandidate.m_pRouting, dListed ) && IsRoutingComplete ( *tCandidate.m_pRouting, dListed, dNodes ) )
				pPicked = &tCandidate;

		if ( pPicked )
			dRouting = *pPicked->m_pRouting;
		return !!pPicked;
	}

	if ( dCandidates.GetLength()==1 )
		pPicked = &dCandidates[0];

	// Buddy makes the tables again first and writes its rows last: what agrees with the pending layout is the newer one,
	// as long as every copy which it names is there
	for ( const auto & tCandidate : dCandidates )
		if ( !pPicked && IsSameRouting ( *tCandidate.m_pRouting, dPending ) && IsRoutingComplete ( *tCandidate.m_pRouting, dListed, dNodes ) )
			pPicked = &tCandidate;

	for ( const auto & tCandidate : dCandidates )
		if ( !pPicked && IsSameRouting ( *tCandidate.m_pRouting, dListed ) )
			pPicked = &tCandidate;

	// neither: the complete one which more nodes have than any other
	if ( !pPicked )
	{
		int iMost = 0;
		for ( const auto & tCandidate : dCandidates )
		{
			if ( tCandidate.m_iNodes<iMost || !IsRoutingComplete ( *tCandidate.m_pRouting, dListed, dNodes ) )
				continue;

			pPicked = tCandidate.m_iNodes>iMost ? &tCandidate : nullptr;
			iMost = tCandidate.m_iNodes;
		}
	}

	if ( !pPicked )
		return false;

	dRouting = *pPicked->m_pRouting;
	return true;
}


// A copy whose table was taken out of its cluster while its node was away: the member from which the cluster would be
// started has the cluster, but no copy of the shard in it. The copy falls out of the cluster only once its node joins,
// and from then on nothing tells it from a current one
static bool IsTakenOut ( const CSphVector<ShardNodeState_t> & dNodes, const CSphString & sNode, const ShardCopy_t & tCopy )
{
	if ( tCopy.m_sCluster.IsEmpty() || IsSyncedIn ( dNodes, sNode, tCopy.m_sCluster ) )
		return false;

	StrVec_t dMembers;
	CSphString sFrom;
	for ( const auto & tNode : dNodes )
		if ( const ShardClusterState_t * pCluster = FindClusterState ( dNodes, tNode.m_sNode, tCopy.m_sCluster ) )
		{
			dMembers.Add ( tNode.m_sNode );
			if ( pCluster->m_bSynced )
				sFrom = tNode.m_sNode;
		}

	if ( sFrom.IsEmpty() )
	{
		// with a member unknown nothing is started
		SortNodes ( dMembers );
		if ( ShardClusterName ( dMembers )!=tCopy.m_sCluster )
			return false;
		sFrom = PickShardClusterBootstrap ( dMembers, dNodes, tCopy.m_sCluster );
	}

	if ( sFrom.IsEmpty() || sFrom==sNode )
		return false;

	const ShardCopy_t * pThere = FindCopy ( dNodes, sFrom, tCopy.m_iShard );
	return !pThere || pThere->m_sCluster!=tCopy.m_sCluster;
}


void AddPendingTables ( StrVec_t & dTables, const StrVec_t & dStateKeys, const StrVec_t & dElsewhere )
{
	for ( const auto & sKey : dStateKeys )
		if ( sKey.Begins ( BUDDY_PENDING_KEY ) )
		{
			const CSphString sTable ( sKey.cstr() + strlen ( BUDDY_PENDING_KEY ) );
			if ( !dTables.Contains ( sTable ) && !dElsewhere.Contains ( sTable ) )
				dTables.Add ( sTable );
		}
}


void ListByPending ( CSphVector<StrVec_t> & dListed, const CSphVector<StrVec_t> & dPending )
{
	if ( dListed.GetLength()<dPending.GetLength() )
		dListed.Resize ( dPending.GetLength() );

	ARRAY_FOREACH ( iShard, dPending )
		if ( dListed[iShard].IsEmpty() )
			dListed[iShard] = dPending[iShard];
}


CSphVector<ShardNodeState_t> DropTakenOutCopies ( const CSphVector<ShardNodeState_t> & dNodes )
{
	CSphVector<ShardNodeState_t> dLeft = dNodes;
	for ( auto & tNode : dLeft )
		ARRAY_FOREACH ( i, tNode.m_dCopies )
		{
			const ShardCopy_t & tCopy = tNode.m_dCopies[i];
			if ( !IsTakenOut ( dNodes, tNode.m_sNode, tCopy ) )
				continue;

			// the last copy of a shard is kept, however old
			if ( dNodes.any_of ( [&dNodes, &tNode, &tCopy] ( const ShardNodeState_t & tOther )
				{
					const ShardCopy_t * pOther = tOther.m_sNode==tNode.m_sNode ? nullptr : FindCopy ( dNodes, tOther.m_sNode, tCopy.m_iShard );
					return pOther && !IsTakenOut ( dNodes, tOther.m_sNode, *pOther );
				}))
				tNode.m_dCopies.Remove ( i-- );
		}

	return dLeft;
}


CSphVector<ShardNodeState_t> DropLeftoverCopies ( const CSphVector<ShardNodeState_t> & dNodes, const CSphVector<StrVec_t> & dRouting, const CSphVector<StrVec_t> & dListed )
{
	CSphVector<ShardNodeState_t> dLeft = dNodes;
	for ( auto & tNode : dLeft )
		ARRAY_FOREACH ( i, tNode.m_dCopies )
		{
			const int iShard = tNode.m_dCopies[i].m_iShard;
			const CSphVector<StrVec_t> & dBy = iShard<dRouting.GetLength() && !dRouting[iShard].IsEmpty() ? dRouting : dListed;
			if ( iShard>=dBy.GetLength() || dBy[iShard].Contains ( tNode.m_sNode ) )
				continue;

			if ( dBy[iShard].any_of ( [&dNodes, iShard] ( const CSphString & sNode ) { return !!FindCopy ( dNodes, sNode, iShard ); } ) )
				tNode.m_dCopies.Remove ( i-- );
		}

	return dLeft;
}


int PickQueuedCreate ( const CSphVector<QueuedChange_t> & dChanges, const CSphString & sNode )
{
	const QueuedChange_t * pNewest = nullptr;
	for ( const auto & tChange : dChanges )
		if ( !pNewest || tChange.m_iCreated>pNewest->m_iCreated || ( tChange.m_iCreated==pNewest->m_iCreated && tChange.m_iId>pNewest->m_iId ) )
			pNewest = &tChange;

	if ( !pNewest || !dChanges.any_of ( [pNewest] ( const QueuedChange_t & tChange ) { return !tChange.m_bCreate && tChange.m_sGroup==pNewest->m_sGroup; } ) )
		return -1;

	return dChanges.GetFirst ( [pNewest, &sNode] ( const QueuedChange_t & tChange )
		{ return tChange.m_bCreate && !tChange.m_bDone && tChange.m_sNode==sNode && tChange.m_sGroup==pNewest->m_sGroup; } );
}


CSphVector<WaitedCluster_t> GetWaitedClusters ( const ShardLayout_t & dLayout, const CSphVector<ShardNodeState_t> & dNodes )
{
	CSphVector<WaitedCluster_t> dWaited;
	for ( const auto & tNode : dNodes )
		for ( const auto & tCopy : tNode.m_dCopies )
		{
			// the source of an interrupted move is known by the routing, so that cluster is not waited for
			if ( tCopy.m_sCluster.IsEmpty() || IsBuddyMoveCluster ( tCopy.m_sCluster ) || IsSyncedIn ( dNodes, tNode.m_sNode, tCopy.m_sCluster ) )
				continue;

			if ( !dWaited.any_of ( [&tCopy] ( const WaitedCluster_t & tWaited ) { return tWaited.m_sName==tCopy.m_sCluster; } ) )
				dWaited.Add().m_sName = tCopy.m_sCluster;
		}

	CSphVector<StrVec_t> dHolders = GetShardHolders ( dLayout );
	for ( auto & tWaited : dWaited )
	{
		// a node may have the cluster with no copy in it
		for ( const auto & tNode : dNodes )
			if ( tNode.m_dCopies.any_of ( [&tWaited] ( const ShardCopy_t & tCopy ) { return tCopy.m_sCluster==tWaited.m_sName; } )
				|| tNode.m_dClusters.any_of ( [&tWaited] ( const ShardClusterState_t & tCluster ) { return tCluster.m_sName==tWaited.m_sName; } ) )
				tWaited.m_dMembers.Add ( tNode.m_sNode );

		// a member may be without its copy, or not answer
		for ( const auto & dHold : dHolders )
			if ( ShardClusterName ( dHold )==tWaited.m_sName )
				for ( const auto & sNode : dHold )
					if ( !tWaited.m_dMembers.Contains ( sNode ) )
						tWaited.m_dMembers.Add ( sNode );

		SortNodes ( tWaited.m_dMembers );
	}

	return dWaited;
}


CSphVector<ShardAction_t> PlanWaitedRestarts ( const CSphVector<WaitedCluster_t> & dWaited, const CSphVector<ShardNodeState_t> & dNodes, StrVec_t & dBlocked )
{
	CSphVector<ShardAction_t> dActions;
	for ( const auto & tWaited : dWaited )
		// the name is made of the members: with one unknown, nothing is started
		if ( ShardClusterName ( tWaited.m_dMembers )==tWaited.m_sName )
			PlanClusterRestart ( tWaited.m_sName, tWaited.m_dMembers, dNodes, dActions, dBlocked );
		else
			dBlocked.Add ( tWaited.m_sName );

	return dActions;
}
