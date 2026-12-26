//
// Copyright (c) 2026, Manticore Software LTD (https://manticoresearch.com)
// All rights reserved
//
// This program is free software; you can redistribute it and/or modify
// it under the terms of the GNU General Public License. You should have
// received a copy of the GPL license along with this program; if you
// did not, you can find it at http://www.gnu.org/
//

#pragma once

#include "sharding_placement.h"

// The planning which only the takeover of the tables of Buddy needs

/// for a table which was made without a layout: each shard stays with its current copy, on as many nodes as it is read from.
/// dRouted has by shard the nodes it is read from, dListed the nodes it was recorded for. dSources gets by shard the node it
/// is read from until it is where the layout wants it, or nothing when it is there
void PlanTakeOver ( const CSphVector<StrVec_t> & dRouted, const CSphVector<StrVec_t> & dListed, const CSphVector<ShardNodeState_t> & dNodes, ShardLayout_t & dLayout, StrVec_t & dSources );

/// a shard cluster which copies of a sharded table are in, and which is not synced on the node of one of them
struct WaitedCluster_t
{
	CSphString	m_sName;
	StrVec_t	m_dMembers;		///< the nodes which have it or a copy in it, and of the layout when it names the same cluster
};

/// what a takeover of a table of Buddy waits for. The clusters are named by the copies, as after a move which was cut
/// the layout names others
CSphVector<WaitedCluster_t> GetWaitedClusters ( const ShardLayout_t & dLayout, const CSphVector<ShardNodeState_t> & dNodes );
/// PlanClusterRestarts() for those clusters
CSphVector<ShardAction_t> PlanWaitedRestarts ( const CSphVector<WaitedCluster_t> & dWaited, const CSphVector<ShardNodeState_t> & dNodes, StrVec_t & dBlocked );

/// the key of Buddy's state which has the layout a table is on the way to
static constexpr const char * BUDDY_PENDING_KEY = "rebalance_pending_scheme:";

/// The tables of Buddy are those of its rows and those of its pending layouts: it deletes the rows of a table before it
/// writes the new ones, and the pending layout after them. dElsewhere are the tables which rows give to another cluster
void AddPendingTables ( StrVec_t & dTables, const StrVec_t & dStateKeys, const StrVec_t & dElsewhere );
/// a shard which the rows do not name is listed by the pending layout
void ListByPending ( CSphVector<StrVec_t> & dListed, const CSphVector<StrVec_t> & dPending );

/// shard by shard
bool IsSameRouting ( const CSphVector<StrVec_t> & dFirst, const CSphVector<StrVec_t> & dSecond );

/// Which of the routings of the nodes names where the shards are. A table of a node may be behind, as Buddy makes it
/// again by its queue. dListed are the rows of Buddy, dPending is where it was about to move the shards. Empty dRouting
/// when no node has the table. False when the nodes differ and nothing tells which of them to believe
bool PickCurrentRouting ( const CSphVector<ShardNodeState_t> & dNodes, const CSphVector<StrVec_t> & dListed, const CSphVector<StrVec_t> & dPending, CSphVector<StrVec_t> & dRouting );

/// dNodes without the copies which were taken out of their cluster while their node was away, where the shard has
/// another copy. They are not waited for, and no cluster is started for them
CSphVector<ShardNodeState_t> DropTakenOutCopies ( const CSphVector<ShardNodeState_t> & dNodes );

/// dNodes without the copies which were left behind: those on a node which the shard is not routed to (dListed where
/// nothing is routed) while one which it is routed to has the shard
CSphVector<ShardNodeState_t> DropLeftoverCopies ( const CSphVector<ShardNodeState_t> & dNodes, const CSphVector<StrVec_t> & dRouting, const CSphVector<StrVec_t> & dListed );

/// a CREATE TABLE or DROP TABLE of a table in the queue of Buddy
struct QueuedChange_t
{
	int64_t		m_iCreated = 0;		///< milliseconds
	int64_t		m_iId = 0;
	CSphString	m_sNode;			///< which is to run it
	CSphString	m_sGroup;			///< of one rebalance
	bool		m_bCreate = false;
	bool		m_bDone = false;
};

/// the CREATE which sNode still has to run, when the newest rebalance of the table dropped it and has not created it on
/// that node yet; -1 otherwise, so after a DROP TABLE of a user, on whatever node it is queued
int PickQueuedCreate ( const CSphVector<QueuedChange_t> & dChanges, const CSphString & sNode );
