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

#include "sphinxjson.h"
#include "replication/wsrep_cxx.h"

struct ShardNode_t
{
	CSphString		m_sNode;
	CSphVector<int>	m_dShards;
};

// which node holds which shards of one sharded table
using ShardLayout_t = CSphVector<ShardNode_t>;

/// the layout which a sharded table is changing to
struct ShardTarget_t
{
	int64_t			m_iChangeId = 0;	///< 0 when no change is on the way
	ShardLayout_t	m_dLayout;
	StrVec_t		m_dSources;			///< by shard number: the only node which serves a moving shard until the change ends, or empty
};

/// what a new or changed sharded table is given before anyone can see it
struct ShardLayouts_t
{
	ShardLayout_t	m_dCurrent;		///< empty while the table is only prepared
	ShardTarget_t	m_tTarget;
	int64_t			m_iFirstVersion = 0;	///< of the layout of the table: larger for a later table of the same name
};

/// false for a copy of a shard which an earlier table of the name left: it is no copy of this one. iStamp is the layout
/// version the copy was stamped with, iVersion is what this node knows the table to be at
bool IsCopyOfTable ( int64_t iStamp, int64_t iFirstVersion, int64_t iVersion );

/// the stamp of a copy whose cluster gives it up, iVersion being that of its shard. A copy which was current goes one
/// above its stamp, so above every copy which left the cluster before, also one which was stamped for a change in
/// progress; it goes up once only, however often it is given up
int64_t StampOfGivenUpCopy ( int64_t iStamp, int64_t iVersion );

/// the stamp of a copy which a cluster takes back: it has every row of the cluster again. A node which was not there for
/// that keeps the higher stamp, which matters only if every cluster of the shard is lost after it too
int64_t StampOfTakenBackCopy ( int64_t iStamp, int64_t iVersion );

/// the layout of a new table; iReplicas must not exceed the number of nodes
ShardLayout_t CreateShardLayout ( StrVec_t dNodes, int iShards, int iReplicas );

// for the cluster half of sharding: nothing on a single node calls it
/// restore the replica count after nodes are lost; with replicas, a node without shards makes the whole layout recomputed
ShardLayout_t FailoverShardLayout ( const ShardLayout_t & dLayout, const StrVec_t & dAliveNodes );

// for the cluster half of sharding: nothing on a single node calls it
/// spread the shards over the nodes of the layout plus the new ones
ShardLayout_t ExpandShardLayout ( const ShardLayout_t & dLayout, const StrVec_t & dNewNodes );

/// a new layout takes the version this much further. So every version of a table, and every stamp of a copy which is in
/// use, differs from the first version of the table by a multiple of this: a stamp which is above the version of its
/// shard by another amount is that of a copy which a cluster gave up
inline constexpr int64_t LAYOUT_VERSION_STEP = 2;

/// set iVersion for the shards whose set of nodes differs between the layouts; dShardVersions is indexed by shard number
void UpdateShardVersions ( const ShardLayout_t & dOld, const ShardLayout_t & dNew, int64_t iVersion, CSphVector<int64_t> & dShardVersions );

int GetShardReplicaCount ( const ShardLayout_t & dLayout );
int GetShardCount ( const ShardLayout_t & dLayout );

/// in the order in which every node of a cluster sees them
void SortNodes ( StrVec_t & dNodes );

/// the nodes of each shard, sorted
CSphVector<StrVec_t> GetShardHolders ( const ShardLayout_t & dLayout );

/// the layout has exactly dNodes hold iShard from now on
void SetShardHolders ( ShardLayout_t & dLayout, int iShard, const StrVec_t & dNodes );

/// the shard cluster of a set of nodes
CSphString ShardClusterName ( const StrVec_t & dSortedNodes );
bool IsBuddyMoveCluster ( const CSphString & sCluster );

bool IsShardClusterName ( const CSphString & sCluster );

enum class ShardPlan_e
{
	SAME,		///< nothing to change
	CHANGE,
	RF1_LOST,	///< without replicas nothing moves while a node is lost
	TOO_FEW		///< fewer living nodes than replicas
};

/// the layout which a table with dLayout should get when dAlive are the nodes of the cluster.
/// A shard whose new set of 2 or more nodes holds none of its living ones keeps one of them for this step
ShardPlan_e PlanShardLayout ( const ShardLayout_t & dLayout, const StrVec_t & dAlive, ShardLayout_t & dWanted );

/// one shard cluster as one node sees it
struct ShardClusterState_t
{
	CSphString	m_sName;
	bool		m_bSynced = false;		///< in a primary view and synced or donor
	bool		m_bStarting = false;	///< joining or receiving the state
	int64_t		m_iSeqNo = -1;
	StrVec_t	m_dView;				///< members of the last view, primary or not
	StrVec_t	m_dPrimaryView;			///< members of the last primary view this process saw
	bool		m_bUsed = false;		///< a table of this node, of whatever user cluster, has shards in it
	bool		m_bStale = false;		///< never restarted from here: a copy of this node in it is older than the last restart
	bool		m_bLastToLeave = false;	///< of a cluster which did not start: Galera saw this node leave last
	bool		m_bLacksRows = false;	///< the node knows that it lacks writes of the cluster
	bool		m_bStuck = false;		///< in no primary view for longer than a join takes
	Wsrep::UUID_t	m_tUuid {};			///< of the history m_iSeqNo counts in, zero when not known
	bool		m_bNoState = false;		///< waits for the data of the cluster: not restarted from here, and not waited for
};

/// a shard table of one node
struct ShardCopy_t
{
	int			m_iShard = 0;
	CSphString	m_sCluster;
	int64_t		m_iVersion = 0;			///< the layout version it was made for
};

/// what one node which answered has of a sharded table
struct ShardNodeState_t
{
	CSphString							m_sNode;
	CSphVector<ShardClusterState_t>		m_dClusters;	///< shard clusters only
	CSphVector<ShardCopy_t>				m_dCopies;
	CSphVector<StrVec_t>				m_dRouted;		///< the nodes which its table reads each shard from, empty without the table
};

/// a member which lacks rows and may have writes which the complete ones do not have, or empty: nobody restarts the
/// cluster then
CSphString FindLackingAhead ( const StrVec_t & dMembers, const CSphVector<ShardNodeState_t> & dNodes, const CSphString & sCluster );

/// the node which may restart a shard cluster without a majority without losing a write, or empty. dMembers is sorted;
/// dNodes has the members which answered. A stale node is never picked, and none which lacks rows
CSphString PickShardClusterBootstrap ( const StrVec_t & dMembers, const CSphVector<ShardNodeState_t> & dNodes, const CSphString & sCluster );

/// where one shard has to be
struct ShardWanted_t
{
	StrVec_t	m_dNodes;			///< sorted
	CSphString	m_sSource;			///< which copy is moved; empty: the one which is current
	int64_t		m_iVersion = 0;		///< the layout version of its set of nodes
};

/// for a table which was made without a layout: each shard stays with its current copy, on as many nodes as it is read from.
/// dRouted has by shard the nodes it is read from, dListed the nodes it was recorded for. dSources gets by shard the node it
/// is read from until it is where the layout wants it, or nothing when it is there
void PlanTakeOver ( const CSphVector<StrVec_t> & dRouted, const CSphVector<StrVec_t> & dListed, const CSphVector<ShardNodeState_t> & dNodes, ShardLayout_t & dLayout, StrVec_t & dSources );

/// where each shard of a table has to be: by its layout, or by the change in progress, which keeps its source until the end
CSphVector<ShardWanted_t> GetWantedShards ( const ShardLayouts_t & tLayouts, const CSphVector<int64_t> & dVersions, int64_t iLayoutVersion );

/// the shard clusters which a table has copies in or gets them into
StrVec_t GetUsedShardClusters ( const ShardLayouts_t & tLayouts );

/// the copies to move from for a change to dTarget, which may get the source as one of its replicas. A shard which the
/// change in progress already moves keeps its source. False when a shard which has to move has no copy with all rows
bool PickShardSources ( const ShardLayouts_t & tLayouts, const CSphVector<ShardNodeState_t> & dNodes, ShardLayout_t & dTarget, StrVec_t & dSources );

/// in the order in which they are done
enum class ShardAction_e : BYTE
{
	LEAVE,				///< detach a stale shard cluster from one node
	DROP_OTHER_COPY,	///< delete a copy which is in the way of the source's
	BOOTSTRAP,			///< restart a shard cluster without a majority
	CREATE,				///< create a shard cluster
	JOIN,				///< join a shard cluster at m_sDonor
	MOVE,				///< move a shard table into the cluster m_sCluster, or out of any when it is empty
	STAMP,				///< record the layout version a copy was made for
	DROP_COPY,			///< delete a copy which the layout does not have
	DELETE_CLUSTER,		///< delete a shard cluster which no table uses
	TOTAL
};

struct ShardAction_t
{
	ShardAction_e	m_eKind = ShardAction_e::TOTAL;
	CSphString		m_sNode;
	CSphString		m_sCluster;
	CSphString		m_sDonor;
	int				m_iShard = -1;
	int64_t			m_iVersion = 0;
	bool			m_bUnused = false;	///< a LEAVE of a cluster which no table needs: the node checks that again
};

/// the next step towards dWanted, which is indexed by shard number: the actions of the earliest kind which is needed.
/// Empty when there is nothing to do. bCleanup also deletes copies and clusters which dWanted and dUsedClusters do not
/// have. dBlocked gets the shard clusters which nothing can restart. bKeepAll: nothing is deleted or left
CSphVector<ShardAction_t> PlanShardActions ( const CSphVector<ShardWanted_t> & dWanted, const CSphVector<ShardNodeState_t> & dNodes, const StrVec_t & dUsedClusters, bool bCleanup, StrVec_t & dBlocked, bool bKeepAll=false );

/// restarts of the shard clusters of a layout which have no majority. A change which can not be finished needs the
/// clusters it started from, though nothing wants them any more
CSphVector<ShardAction_t> PlanClusterRestarts ( const ShardLayout_t & dLayout, const CSphVector<ShardNodeState_t> & dNodes, StrVec_t & dBlocked );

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

bool IsSameActions ( const CSphVector<ShardAction_t> & dFirst, const CSphVector<ShardAction_t> & dSecond );

/// what an action does, for errors and the log
const char * GetShardActionName ( ShardAction_e eKind );

/// whether a node which answered has a shard cluster which is not synced: that can still change, and may send no event
bool HasUnsyncedShardCluster ( const CSphVector<ShardNodeState_t> & dNodes );

/// whether every node of dOn answered and has its copy of the shard where tWanted needs it, in a synced cluster if it has one
bool IsShardPlaced ( const ShardWanted_t & tWanted, const CSphVector<ShardNodeState_t> & dNodes, int iShard, const StrVec_t & dOn );

void SaveShardLayout ( JsonEscapedBuilder & sOut, const ShardLayout_t & dLayout );
ShardLayout_t LoadShardLayout ( const bson::NodeHandle_t & tLayout );
