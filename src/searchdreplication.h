//
// Copyright (c) 2017-2026, Manticore Software LTD (https://manticoresearch.com)
// All rights reserved
//
// This program is free software; you can redistribute it and/or modify
// it under the terms of the GNU General Public License. You should have
// received a copy of the GPL license along with this program; if you
// did not, you can find it at http://www.gnu.org/
//

/// @file _searchdreplication_.h
/// Declarations for the stuff specifically needed for replication


#ifndef _searchdreplication_
#define _searchdreplication_

#include "searchdsql.h"
#include "replication/wsrep_cxx.h"
#include <optional>

bool CanReplaceIndex ( const CSphString & sCluster, const CSphString & sIndex );

// false with a TlsMsg error for a request of a transfer which another join of this node asked for: of a process or a
// join before the present one, whose donor still sends. 0 comes with ALTER CLUSTER ADD and from an older donor
bool CheckJoinId ( const CSphString & sCluster, uint64_t uJoinId );
// the join whose state the cluster waits for now; 0 when it waits for none
uint64_t AwaitedJoinId ( const CSphString & sCluster );

class SstProgress_i;
CSphRefcountedPtr<SstProgress_i> GetClusterProgress ( const CSphString & sCluster );

// collect all available into an array
CSphVector<ClusterDesc_t> ReplicationCollectClusters ();

// set Galera option for cluster
bool ReplicateSetOption ( const CSphString & sCluster, const CSphString & sName, const CSphString & sVal );

// single point there all commands passed these might be replicated, even if no cluster
bool HandleCmdReplicate ( RtAccum_t & tAcc );
bool HandleCmdReplicateDelete ( RtAccum_t & tAcc, int & iDeletedCount );
bool HandleCmdReplicateUpdate ( RtAccum_t & tAcc, CSphString & sWarning, int & iUpdated );

// Commit replicated commands came from cluster
bool HandleCmdReplicated ( RtAccum_t& m_tAcc );

// delete all clusters on daemon shutdown
void ReplicationServiceShutdown();

enum class RplBootstrap_e { OFF, ON, FORCED };

// prepare saved clusters (but not yet touch wsrep or even update nodes from remotes; only offline actions)
// bForce will cause 'safe_to_bootstrap: 1' added to grastate.data
void PrepareClustersOnStartup ( const VecTraits_T<ListenerDesc_t> & dListeners, RplBootstrap_e eBs );

// start clusters on daemon start
void ReplicationServiceStart ( RplBootstrap_e eBs );

// cluster joins to existed nodes
bool ClusterJoin ( const CSphString & sCluster, const StrVec_t & dNames, const CSphVector<SqlInsert_t> & dValues, bool bUpdateNodes );

// cluster creates master node
bool ClusterCreate ( const CSphString & sCluster, const StrVec_t & dNames, const CSphVector<SqlInsert_t> & dValues, bool bIfNotExists );

// resolve effective replication user for a parsed cluster statement
bool ReplicationResolveUser ( const SqlStmt_t & tStmt, const CSphString & sSessionUser, CSphString & sRplUser, CSphString & sError );

// cluster deletes
bool GloballyDeleteCluster ( const CSphString & sCluster, CSphString & sError );
bool ClusterExit ( const CSphString & sCluster, CSphString & sError, CSphString & sWarning );

// Return actual nodes list at cluster
StrVec_t ClusterGetAllNodes ( const CSphString& sCluster );

bool CheckClusterExists ( const CSphString & sCluster );

// primary, synced and every configured member alive; else an error which says "refusing to <szRefused>"
bool CheckClusterAllAlive ( const CSphString & sCluster, const char * szRefused, CSphString & sError );

// API addresses of the nodes which are in the cluster now
StrVec_t ClusterGetViewApiNodes ( const CSphString & sCluster );

struct ClusterStatus_t
{
	bool		m_bSynced = false;		// primary, and synced or donor
	bool		m_bStarting = false;	// joining or receiving the state
	int64_t		m_iOutOfPrimaryUs = 0;	// how long the node has been in no primary view
	int64_t		m_iSeqNo = -1;			// of the last write; of a cluster which did not start, the saved one
	Wsrep::UUID_t	m_tUuid {};			// of the history that number counts in, zero when not known
	StrVec_t	m_dView;				// API addresses of the members of the last view, primary or not
	StrVec_t	m_dPrimaryView;			// of the last primary view seen since the start of this process
	bool		m_bLacksRows = false;	// the node knows that it lacks writes of the cluster
	bool		m_bNoState = false;		// waits for a state and lacks no rows: it cannot be the node to start the cluster from
	bool		m_bLastToLeave = false;	// of a cluster which did not start: Galera saw this node leave last
};

// nothing when this node does not have the cluster
std::optional<ClusterStatus_t> ClusterGetStatus ( const CSphString & sCluster );

StrVec_t ClusterGetNames();

// whether the cluster takes writes on this node; says why not in TlsMsg
bool CheckClusterIsHealthy ( const CSphString & sCluster );

// whether this node is synced in the cluster and lacks none of its rows; cheap, as each read of a shard asks it
bool ClusterHasAllWrites ( const CSphString & sCluster );

// restart a cluster without a majority from this node; the caller has to be sure that no write is lost. bNewHistory
// starts a closed one with a new history: writes which only other members have are dropped when they return
bool ClusterBootstrap ( const CSphString & sCluster, bool bNewHistory );

// whether the cluster has its replication provider on this node, primary or not
bool IsClusterStarted ( const CSphString & sCluster );

// false with an error when another member which answers has the cluster running or starting, or has later writes of it.
// bNewHistory is set when some member can not be compared with this node: its writes may be dropped.
// Also false on a node which waits for the data of the cluster, while another member which answers has it.
// bJoiningAllowed: of a cluster which runs here with no primary view, a member which is joining does not run it either
bool CheckClusterCanStartHere ( const CSphString & sCluster, bool & bNewHistory, bool bJoiningAllowed=false );

// cluster ALTER statement
bool ClusterAlter ( const CSphString & sCluster, StrVec_t& dIndexes, bool bAdd, CSphString & sError );

// cluster ALTER statement that updates nodes option from view nodes at all nodes at cluster
bool ClusterAlterUpdate ( const CSphString & sCluster, const CSphString & sUpdate, const CSphString & sValue, CSphString & sError );

// dump all clusters statuses
void ReplicateClustersStatus ( VectorLike & dStatus );

// validate that SphinxQL statement could be run for this cluster:index
bool ValidateClusterStatement ( const CSphString & sIndexName, const CSphString & sIndexCluster, const CSphString & sStmtCluster, bool bHTTP );
bool ValidateClusterStatement ( const CSphString & sIndexName, const ServedDesc_t & tDesc, const CSphString & sStmtCluster, bool bHTTP );

std::optional<CSphString> IsPartOfCluster ( const ServedDesc_t* pDesc );

// set cluster name into index(es) desc for fast rejects
bool AssignClusterToIndex ( const CSphString & sIndex, const CSphString & sCluster );
bool AssignClusterToIndexes ( const VecTraits_T<CSphString> & dIndexes, const CSphString & sCluster );

bool SetIndexesClusterTOI ( const ReplicationCommand_t * pCmd );
void MarkClusterLacksRows ( const CSphString & sCluster, const char * szWhat, int64_t iSeqNo );
bool SetClusterUserTOI ( const ReplicationCommand_t * pCmd );
bool AttachBulkChunkTOI ( const ReplicationCommand_t & tCmd );
struct BulkChunkAttach_t;
void RejoinClusterBySst ( const CSphString & sCluster ); // after a command that failed only on this node; the caller holds no cluster object
void ReplicateBulkImportChunk ( const CSphString & sCluster, const CSphString & sTable, uint64_t uId, const StrVec_t & dFiles, BulkChunkAttach_t & tResult );
bool ClusterGetDonorMeta ( const CSphString & sCluster, CSphString & sUser );
int64_t ClusterGetRemoteFilesSeqNo ( const CSphString & sCluster );

CSphString WaitClusterReady ( const CSphString& sCluster, int64_t iTimeoutS );
std::pair<int64_t,CSphString> WaitClusterCommit ( const CSphString& sCluster, int64_t iTxn, int64_t iTimeoutS );

void ReplicationBinlogStart ( const CSphString & sDataDir, bool bDisabled );
void ReplicationBinlogStop();

class ReplicationData_i : private ISphNonCopyMovable
{
public:
	virtual ~ReplicationData_i () = default;
	virtual void Commit() = 0;
	virtual void SaveData ( CSphVector<uint64_t> & dKeys, CSphVector<BYTE> & dQueries ) = 0;
};

CSphString GetFirstClusterName();

#endif // _searchdreplication_
