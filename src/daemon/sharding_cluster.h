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

#include "searchdaemon.h"
#include "indexsettings.h"
#include "sharding_placement.h"

struct ReplicationCommand_t;
struct ShardIndex_c;
struct AgentDesc_t;
struct DistributedIndex_t;
struct SqlStmt_t;

/// sharded tables which belong to a replication cluster

/// what was said last about each key, so that a thing tried again and again is logged only when it changes
class LastSaid_c
{
public:
	/// false when sText was said about the key already
	bool IsNew ( const CSphString & sKey, const CSphString & sText );
	void Forget ( const CSphString & sKey );

private:
	CSphMutex						m_tLock;
	SmallStringHash_T<CSphString>	m_hSaid GUARDED_BY ( m_tLock );
};

struct ClusterShardedCreate_t
{
	CSphString				m_sTable;
	CSphString				m_sCluster;
	CreateTableSettings_t	m_tShardSettings;	///< of one shard, without the sharding options
	int						m_iShards = 0;
	int64_t					m_iReplicas = 0;	///< as the statement gives it, checked against the number of nodes
	int64_t					m_iTimeoutSec = 0;
};

bool CreateClusterShardedTable ( const ClusterShardedCreate_t & tCreate, CSphString & sError );

/// while it lives, this process leads the change, and no other node takes it over
class ShardChangeLead_c : ISphNoncopyable
{
public:
	explicit ShardChangeLead_c ( int64_t iChangeId );
	~ShardChangeLead_c();

private:
	int64_t		m_iChangeId;
};

/// what one node answers about a sharded table
struct ShardReport_t
{
	ShardNodeState_t		m_tState;
	bool					m_bSynced = false;	///< in the cluster of the table
	CSphVector<int64_t>		m_dRunning;			///< the changes which the node leads now
	CSphString				m_sMeta;			///< the definition of a table which has no layout yet, else empty
};

/// the nodes which the table reads a shard from on this node
StrVec_t GetRoutedNodes ( const DistributedIndex_t & tTable, const CSphString & sShard );

/// the reports of the nodes of dNodes which answered
CSphVector<ShardReport_t> AskShardNodes ( const CSphString & sCluster, const CSphString & sTable, int iShards, const StrVec_t & dNodes );

/// do one step of PlanShardActions on its nodes
bool RunShardActions ( const CSphString & sCluster, const CSphString & sTable, const CSphVector<ShardAction_t> & dActions, CSphString & sError );

/// give every node a new target instead of change iReplaced of the layout iVersion; the reads and writes of a moving
/// shard go to its source from then on
bool PrepareShardChange ( const CSphString & sCluster, const CSphString & sTable, int64_t iVersion, int64_t iReplaced, const ShardTarget_t & tTarget, CSphString & sError );

/// make the target the layout
bool ActivateShardChange ( const CSphString & sCluster, const CSphString & sTable, int64_t iChangeId, CSphString & sError );

/// each of dNodes deletes the copies of shards which earlier tables of the name left there; the reports do not name them
bool RemoveEarlierShardCopies ( const CSphString & sCluster, const CSphString & sTable, const StrVec_t & dNodes, CSphString & sError );

/// wait until the writes which the nodes started with an earlier definition of the table are finished
bool DrainShardTable ( const CSphString & sCluster, const CSphString & sTable, const StrVec_t & dNodes, CSphString & sError );

/// remove what a CREATE which nobody leads has made
void CancelShardCreate ( const CSphString & sCluster, const CSphString & sTable, int64_t iChangeId, const ShardLayout_t & dLayout, const StrVec_t & dNodes );

/// DROP TABLE of a table which this node kept when it left the cluster: the node leaves the shard clusters which no other
/// table here uses. Copies in a cluster which is still used stay, marked, until RemoveLeftShards finds them free
bool DropExitedShardedTable ( const CSphString & sTable, int iShards, CSphString & sError );

/// the layout of the table, or the target while the table is only prepared
const ShardLayout_t & GetPlacedLayout ( const ShardIndex_c & tShard );

/// a sharded table of one node which ALTER CLUSTER ADD took into the cluster, along with its shards
bool IsAddedWithShards ( const ShardIndex_c & tShard );

/// write down that the table, which is in no cluster, was one of sCluster: a JOIN CLUSTER to it may then replace the table
bool SetLeftCluster ( const CSphString & sTable, const ShardIndex_c & tTable, const CSphString & sCluster, bool bExited, CSphString & sError );

/// the sharded table whose shard the table is, or nothing
CSphString GetShardedTableName ( const CSphString & sTable );

/// false with TlsMsg for a replica of a shard which is in no cluster: a write to it would reach no other replica
bool CheckShardCopyWritable ( const CSphString & sTable );

/// the shard tables of this node which may lack writes: reads prefer another copy
StrVec_t GetStaleShardCopies();

/// the same for one shard table when sUrl is the address of this node, else nothing
std::optional<bool> CheckOwnShardCopy ( const CSphString & sUrl, const CSphString & sTable );

/// false with sError for ALTER, DELETE or JOIN CLUSTER on what the server manages: a shard cluster or a shard table
bool CheckUserClusterStatement ( const CSphString & sCluster, const StrVec_t & dTables, CSphString & sError );

/// false with sError for a sharded table of the cluster: its shards replicate in clusters of their own, so it cannot go on
/// as a table of one node, as a plain table does after ALTER CLUSTER DROP
bool CheckTablesLeaveCluster ( const CSphString & sCluster, const StrVec_t & dTables, CSphString & sError );

/// on every node which applies the addition of tables to a cluster, or their removal from it: the copies of shard tables
/// which the cluster gives up are later than those of nodes which were not there, and one which it takes back is as
/// current as the others again
void StampShardCopies ( const StrVec_t & dTables, bool bAdd );

/// whether writes to the shard table wait because it moves to other nodes
bool IsShardMoving ( const CSphString & sShard );

/// while it lives, the shard table does not move to other nodes; construction waits while it moves
class ShardWrite_c : ISphNoncopyable
{
public:
	explicit ShardWrite_c ( const CSphString & sShard );
	~ShardWrite_c();

private:
	CSphString		m_sShard;
};

/// give every node the layout of a sharded table which was made without one; dSources as of PlanTakeOver. sMeta is the
/// definition of the table of one node, which a node without the table gets it from
bool AdoptShardTable ( const CSphString & sCluster, const CSphString & sTable, const CSphString & sMeta, const ShardLayout_t & dLayout, const StrVec_t & dSources, CSphString & sError );

/// each of dNodes takes over its own tables from what Buddy kept and deletes that
bool RemoveBuddyTablesOn ( const CSphString & sCluster, const StrVec_t & dNodes, CSphString & sError );

/// delete the shards of dropped tables which are left on this node and may go
void RemoveLeftShards();

/// release the earlier definitions of tables which are still held, before the daemon ends
void ForgetRetiredTables();

/// dTables are no longer in the state of the cluster which this node comes back to, by a state transfer; or, with
/// bExited, this node leaves the cluster by EXIT CLUSTER or DELETE CLUSTER and they stay as its own. An empty sCluster
/// takes the mark off the tables which ALTER CLUSTER or a state transfer put into a cluster or took out of it
void MarkShardTablesLeft ( const CSphString & sCluster, const VecTraits_T<CSphString> & dTables, bool bExited );


/// delete the sharded tables which were dropped while this node was away, with their shards here; false to try again
bool RemoveTablesDroppedWhileAway ( const CSphString & sCluster, const StrVec_t & dView );

/// make another node look at the sharded tables of the cluster
void KickShardingNode ( const CSphString & sCluster, const CSphString & sNode );

/// DROP TABLE of a sharded table of a cluster, or with a cluster prefix; false, with tOut untouched, otherwise
bool DropClusterShardedTable ( RowBuffer_i & tOut, const SqlStmt_t & tStmt );

/// SET CLUSTER ... GLOBAL 'pc.bootstrap' = 1 for a shard cluster which did not start: an administrator chose this node
bool StartShardCluster ( const CSphString & sCluster );

/// send the wrapper of a sharded table of a cluster to the nodes which join
bool SendShardedTable ( const CSphString & sCluster, const CSphString & sTable, const ShardIndex_c & tShard, const CSphString & sUser, const VecTraits_T<AgentDesc_t> & dNodes );

/// API addresses of the members of the cluster which are in its view, sorted; the first one leads changes
StrVec_t GetShardingNodes ( const CSphString & sCluster );

/// a replicated command which changes the layout of a sharded table; the same on every node
void ApplyShardChange ( const ReplicationCommand_t & tCmd );

/// a part of the work which the node that leads a change asks another node for
void ReceiveShardJob ( ISphOutputBuffer & tOut, InputBuffer_c & tBuf, CSphString & sCluster );
