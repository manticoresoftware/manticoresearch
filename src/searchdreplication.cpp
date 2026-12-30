//
// Copyright (c) 2017-2026, Manticore Software LTD (https://manticoresearch.com)
// All rights reserved
//
// This program is free software; you can redistribute it and/or modify
// it under the terms of the GNU General Public License. You should have
// received a copy of the GPL license along with this program; if you
// did not, you can find it at http://www.gnu.org/
//

#include "sphinxstd.h"
#include "sphinxutils.h"
#include "memio.h"
#include "sphinxpq.h"
#include "searchdreplication.h"
#include "replication/configuration.h"
#include "accumulator.h"
#include "fileutils.h"
#include "coroutine.h"
#include "std/spinlock.h"
#include "digest_sha1.h"
#include "tracer.h"
#include "auth/auth.h"

#include "replication/wsrep_cxx.h"
#include "replication/common.h"
#include "replication/portrange.h"
#include "replication/nodes.h"
#include "replication/commit_monitor.h"
#include "daemon/sharding_cluster.h"
#include "daemon/sharding_rebalance.h"
#include "replication/receiver_ctx.h"
#include "replication/serialize.h"
#include "replication/cluster_delete.h"
#include "replication/cluster_get_nodes.h"
#include "replication/cluster_update_nodes.h"
#include "replication/cluster_synced.h"
#include "replication/replicate_index.h"
#include "replication/grastate.h"
#include "replication/cluster_binlog.h"
#include "replication/cluster_sst_progress.h"
#include "replication/cluster_check_node.h"
#include "replication/cluster_bulk_chunk.h"
#include "replication/recv_state.h"
#include "indexer_rt_bulk.h"

#if !_WIN32
// MAC-specific header
#include <netinet/in.h>
#endif

// global application context for wsrep callbacks

// debug options passed into Galera for our logreplication command line key
static const char * const g_sDebugOptions = "debug=on;cert.log_conflicts=yes";
// prefix added for Galera nodes
static const char * const g_sGcommPrefix = "gcomm://";

// verbose logging of replcating transactions, ruled by this env variable
static const bool LOG_LEVEL_RPL_TNX = env_exists ( "MANTICORE_LOG_RPL_TNX" );
#define LOG_COMPONENT_RPL_TNX ""
#define RPL_TNX LOGMSG ( RPL_DEBUG, RPL_TNX, RPL_TNX )

inline static bool IsSyncedOrDonor ( ClusterState_e eState ) noexcept
{
	return ( eState == ClusterState_e::DONOR || eState == ClusterState_e::SYNCED );
}

enum class BOOTSTRAP_E : bool {NO,YES};
enum class PrepareMode_e : bool { STARTUP, RUNTIME };

struct ReplicationCluster_t;

static void StartClusterRejoin ( const CSphString & sCluster, bool bNewFault );
static void StartJoinWatch ( const CSphString & sCluster, uint64_t uObject, uint64_t uJoinId );

// numbers the objects of clusters; 0 is none
static std::atomic<uint64_t> g_uClusterObjects { 0 };

// cluster related data
struct ReplicationCluster_t final : public Wsrep::Cluster_i, ClusterBinlogData_c
{
public:
	// replicator
	Wsrep::Provider_i* m_pProvider = nullptr;

	// serializer for replicator - guards for only one replication Op a time
	Threads::Coro::Mutex_c m_tReplicationMutex;

	// Inside Galera a write waits until the earlier ones of all nodes are committed, and one of another node needs a worker
	// of the daemon for that. So a write waits on a thread of its cluster: when writes of several clusters take all
	// workers, none of them ever ends
	Threads::WorkerSharedPtr_t m_pWriteThread = Threads::MakeListedThreadPool ( 1, "repl_write" );

	// receiver thread
	Threads::Coro::Waitable_T<bool> m_bWorkerActive { false };

	// at shutdown two threads can end a provider at once: ReplicationServiceShutdown() and the one which made it
	CSphMutex m_tProviderLock;

	// Galera port got from global ports list on cluster created
	ScopedPort_c	m_tPort;
	// of m_tPort while Galera listens there or is about to, else 0, so no node is sent to a port where nobody listens
	std::atomic<int>	m_iListenPort { 0 };

	bool m_bUserRequest { false }; // indicates, if cluster is joining by user request (i.e. stmt 'join ...')
	std::atomic<bool>		m_bExiting { false };
	std::atomic<bool>		m_bRejoinNeeded { false }; // IST refused on a files seqno mismatch, or a transfer broke: rejoin by SST once the receiver ends
	std::atomic<uint64_t>	m_uJoinId { 0 }; // of the state transfer asked for last, see CheckJoinId(). 0 before the first
	std::atomic<int64_t>	m_tmStateAnswered { 0 }; // when the donor answered the transfer of the join, 0 before
	std::atomic<bool>		m_bJoinStalled { false }; // the watcher of the join ends it, as it can not end by itself
	std::atomic<bool>		m_bStatementWaits { false }; // JOIN CLUSTER waits for this join: it fails, no rejoin
	// tells this object from the later ones of the same cluster, which may get its address
	const uint64_t			m_uObject = ++g_uClusterObjects;
	// A rejoin is asked for and not begun (m_bRejoinDue), or begun and not synced yet (m_iRejoinAttempts). The node
	// reports the cluster as starting while either is so, else the leader of the shards makes it leave the cluster which
	// the rejoin is about to start
	std::atomic<bool>		m_bRejoinDue { false };
	std::atomic<int>		m_iRejoinAttempts { 0 }; // rejoin attempts after an IST refusal, reset once synced
	std::shared_ptr<Threads::Coro::Waitable_T<bool>> m_pOnDestroyed; // set by a rejoin that replaced this object
	std::atomic<bool>		m_bGaleraStateErased { false }; // Galera files erased by a forced SST and not synced since: Galera here can not ask for IST
	std::atomic<int64_t>	m_iSeqNoBeforeErase { -1 }; // of a node which lacks rows: how far it was when a forced SST erased that
	std::atomic<bool>		m_bAwaitsState { false }; // asked for a state and not synced since: m_tGtid is the position of the group then

	// state variables cached from Galera
	int64_t					m_iConfID = 0;
	Wsrep::ViewStatus_e		m_eStatus = Wsrep::ViewStatus_e::DISCONNECTED;
	std::atomic<int64_t>	m_tmOutOfPrimary { sphMicroTimer() };	// since when the node is in no primary view; 0 while it is
	int						m_iSize = 0;
	int						m_iPrimarySize = 0; // members of the last primary view
	int						m_iIdx = 0;

	// error that got reported to main thread
	CSphMutex				m_tErrorLock;
	StringBuilder_c			m_sError GUARDED_BY ( m_tErrorLock ) { ";" };

	CSphRefcountedPtr<SstProgress_i> m_pSstProgress;

private:
	~ReplicationCluster_t() final; // private since ref-counted

	void AbortSST();
public:
	explicit ReplicationCluster_t ( ClusterDesc_t&& tDesc )
	{
		m_sName = std::move ( tDesc.m_sName );
		m_sPath = std::move ( tDesc.m_sPath );
		m_sUser = std::move ( tDesc.m_sUser );
		m_dClusterNodes = std::move ( tDesc.m_dClusterNodes );
		m_tOptions = std::move ( tDesc.m_tOptions );
		m_iFilesSeqNo = tDesc.m_iFilesSeqNo;
		m_bSelfBootstrapOnStartup = tDesc.m_bSelfBootstrapOnStartup;
		m_bLacksRows = tDesc.m_bLacksRows;
		m_pSstProgress = CreateProgress();
	}

	// state of node
	void SetState ( ClusterState_e eNodeState );
	ClusterState_e GetState() const noexcept;
	const char* szState() const noexcept;
	ClusterState_e WaitReady();

	bool IsHealthy() const;
	bool IsExiting() const noexcept { return m_bExiting.load ( std::memory_order_acquire ); }
	void MarkExiting() noexcept { m_bExiting.store ( true, std::memory_order_release ); }

	bool Init();
	bool Connect ( BOOTSTRAP_E eBootStrap );
	void StartListen();
	void DisconnectAndDeleteProvider();
	void DisconnectAndForgetProvider();
	void ResetProviderAfterStartupFailure();

	void UpdateGroupView ( const Wsrep::ViewInfo_t* pView ) EXCLUDES ( m_tViewNodesLock );
	StrVec_t FilterViewNodesByProto ( Proto_e eProto = Proto_e::SPHINX, bool bResolve = true ) const EXCLUDES ( m_tViewNodesLock );
	StrVec_t GetViewNodes() const EXCLUDES ( m_tViewNodesLock );
	void SetViewNodes ( StrVec_t&& dNodes );
	void FillViews ( ClusterStatus_t & tStatus ) const EXCLUDES ( m_tViewNodesLock );
	uint64_t GetViewVersion() const noexcept { return m_tViewVersion.GetValue(); }
	bool WaitViewChangeUntil ( uint64_t uViewVersion, int64_t tmDeadlineUs ) const
	{
		return m_tViewVersion.WaitVoidUntil ( [this, uViewVersion] () { return m_tViewVersion.GetValue()!=uViewVersion; }, tmDeadlineUs );
	}

	StrVec_t GetIndexes() const noexcept EXCLUDES ( m_tIndexLock );
	const CSphString & GetNodeName () const { return m_sNodeName; }
	CSphString GetUserSnapshot () const EXCLUDES ( m_tUserLock )
	{
		sph::Spinlock_lock tUserLock { m_tUserLock };
		return m_sUser;
	}
	bool SetUserSnapshotIfChanged ( const CSphString & sNewUser, CSphString & sOldUser ) EXCLUDES ( m_tUserLock )
	{
		sph::Spinlock_lock tUserLock { m_tUserLock };
		if ( m_sUser==sNewUser )
			return false;

		sOldUser = m_sUser;
		m_sUser = sNewUser;
		return true;
	}
	void SetUserSnapshot ( const CSphString & sUser ) EXCLUDES ( m_tUserLock )
	{
		sph::Spinlock_lock tUserLock { m_tUserLock };
		m_sUser = sUser;
	}
	void RollbackUserSnapshot ( const CSphString & sExpectedCurrent, const CSphString & sRollbackUser ) EXCLUDES ( m_tUserLock )
	{
		sph::Spinlock_lock tUserLock { m_tUserLock };
		if ( m_sUser==sExpectedCurrent )
			m_sUser = sRollbackUser;
	}

	template<typename ACTION>
	void FilterViewNodes ( ACTION&& Verb ) const
	{
		Threads::SccRL_t tNodesRLock ( m_tViewNodesLock );
		m_dViewNodes.Apply ( std::forward<ACTION> ( Verb ) );
	}

	void ShowStatus ( VectorLike& dOut );

	void HeartBeat ()
	{
		m_tHeardBeat.NotifyAll();
	}

	template<typename PRED>
	bool WaitHeartBeatForMs ( PRED&& fnPred, int64_t iPeriodMs )
	{
		return m_tHeardBeat.WaitVoidForMs ( std::forward<PRED> ( fnPred ), iPeriodMs );
	}

	template<typename PRED>
	ClusterState_e			WaitAny (PRED&& fnPred)
	{
		return m_tNodeState.Wait ( std::forward<PRED> ( fnPred ) );
	}

	template<typename PRED>
	ClusterState_e			WaitAnyForMs (PRED&& fnPred, int64_t iPeriodMs )
	{
		return m_tNodeState.WaitForMs ( std::forward<PRED> ( fnPred ), iPeriodMs );
	}

	/// Cluster_i implementation
	///////////////////////////

	void ChangeView ( const Wsrep::ViewInfo_t* pView, const char* pState, uint64_t iStateLen, void** ppSstReq, uint64_t* pSstReqLen ) final;

	// callback for Galera synced_cb that cluster fully synced and could accept transactions
	void SetSynced() final;

	bool DonateSST ( CSphString sJoiner, uint64_t uJoinId, const Wsrep::GlobalTid_t* pStateID, bool bBypass ) final;

	void OnRecvStarted() final;

	void OnRecvFinished ( bool bSuccess ) final;

	void OnSeqnoCommited ( const ReplicatedCommand_t & tCmd, int64_t iSeqNo ) final;

	bool IsPrimary() const noexcept { return ( m_eStatus == Wsrep::ViewStatus_e::PRIMARY ); }

	template<typename VISITOR>
	auto WithRlockedIndexes ( VISITOR fnVisitor ) const noexcept EXCLUDES ( m_tIndexLock )
	{
		Threads::SccRL_t tIndexRLock ( m_tIndexLock );
		return fnVisitor ( m_hIndexes );
	}

	bool LacksRows() const EXCLUDES ( m_tIndexLock )
	{
		return WithRlockedIndexes ( [this] ( const auto & ) { return m_bLacksRows; } );
	}

	template<typename VISITOR>
	auto WithRlockedAllIndexes ( VISITOR fnVisitor ) const noexcept EXCLUDES ( m_tIndexLock )
	{
		Threads::SccRL_t tIndexRLock ( m_tIndexLock );
		return fnVisitor ( m_hIndexes, m_hIndexesLoaded );
	}

	template<typename VISITOR>
	auto WithWlockedIndexes ( VISITOR fnVisitor ) EXCLUDES ( m_tIndexLock )
	{
		Threads::SccWL_t tIndexWLock ( m_tIndexLock );
		return fnVisitor ( m_hIndexes, m_hIndexesLoaded );
	}

	template<typename VISITOR>
	auto WithRlockedOptions ( VISITOR fnVisitor ) const noexcept EXCLUDES ( m_tOptsLock )
	{
		Threads::SccRL_t tOptionsRLock ( m_tOptsLock );
		return fnVisitor ( m_tOptions );
	}

	template<typename VISITOR>
	auto WithWlockedOptions ( VISITOR fnVisitor ) EXCLUDES ( m_tOptsLock )
	{
		Threads::SccWL_t tOptionsWLock ( m_tOptsLock );
		return fnVisitor ( m_tOptions );
	}

private:
	Threads::Coro::Waitable_T<ClusterState_e> m_tNodeState { ClusterState_e::CLOSED };
	Threads::Coro::Waitable_T<bool> m_tHeardBeat { false };

	// nodes at cluster
	// raw nodes addresses (API and replication) from whole cluster
	Threads::Coro::Waitable_T<uint64_t> m_tViewVersion { 0 };
	mutable Threads::Coro::RWLock_c m_tViewNodesLock;
	StrVec_t m_dViewNodes GUARDED_BY ( m_tViewNodesLock );
	StrVec_t m_dLastView GUARDED_BY ( m_tViewNodesLock );		// members of the last view, primary or not
	StrVec_t m_dPrimaryView GUARDED_BY ( m_tViewNodesLock );	// members of the last primary view seen since the start of this process

	mutable Threads::Coro::RWLock_c m_tOptsLock;
	mutable Threads::Coro::RWLock_c m_tIndexLock;
	mutable sph::Spinlock_c m_tUserLock;
	sph::StringSet m_hIndexesLoaded;	// list of index name loaded into daemon but not yet in cluster used for donor to send indexes into joiner

#ifndef NDEBUG
	// it is impossible to attach 'GUARDED_BY to 'using ClusterDesc_t::m_tOptions', so use reference for it debug build
	ClusterOptions_t& m_tOptions GUARDED_BY ( m_tOptsLock ) { ClusterDesc_t::m_tOptions };
	sph::StringSet& m_hIndexes GUARDED_BY ( m_tIndexLock ) { ClusterDesc_t::m_hIndexes }; // to quickly validate query to cluster:index
#else
	using ClusterDesc_t::m_tOptions;
	using ClusterDesc_t::m_hIndexes;
#endif

	CSphString m_sNodeName;
};

using ReplicationClusterRefPtr_c = CSphRefcountedPtr<ReplicationCluster_t>;

// serializer for cluster management operations - only one cluster operation a time
static Threads::Coro::Mutex_c g_tClusterOpsLock;

// cluster list
static Threads::Coro::RWLock_c g_tClustersLock;
static SmallStringHash_T<ReplicationClusterRefPtr_c> g_hClusters GUARDED_BY ( g_tClustersLock );

ReplicationClusterRefPtr_c ClusterByName ( const CSphString& sCluster, const char* szErrTmpl = "unknown cluster '%s'" ) EXCLUDES ( g_tClustersLock )
{
	ReplicationClusterRefPtr_c pCluster;
	Threads::SccRL_t tLock ( g_tClustersLock );
	if ( !g_hClusters.Exists ( sCluster ) )
	{
		if ( szErrTmpl )
			TlsMsg::Err ( szErrTmpl, sCluster.cstr() );
	} else
		pCluster = g_hClusters[sCluster];
	return pCluster;
}

// how long a wait keeps the object of a cluster at once: a rejoin has to replace it
static constexpr int64_t CLUSTER_WAIT_SLICE_MS = 50;

// For a wait, which must not keep the object, and can not go on with a new one: that has the position of the group
// before it has the tables. Nothing, with TlsMsg, when the object of the cluster is not the one numbered uObject any more
static ReplicationClusterRefPtr_c SameCluster ( const CSphString & sCluster, uint64_t uObject ) EXCLUDES ( g_tClustersLock )
{
	auto pCluster = ClusterByName ( sCluster, nullptr );
	if ( !pCluster || pCluster->m_uObject!=uObject )
	{
		pCluster = nullptr;
		TlsMsg::Err ( "cluster '%s' was started anew meanwhile", sCluster.cstr() );
	}
	return pCluster;
}

static bool CheckClusterIndexes ( const VecTraits_T<CSphString> & dIndexes, ReplicationClusterRefPtr_c pCluster )
{
	auto fnCmdValidate =  [&]( const auto & hIndexes )
	{
		for ( const CSphString & sIndex : dIndexes )
		{
			if ( !hIndexes[sIndex] )
				return TlsMsg::Err ( "table '%s' doesn't belong to cluster '%s'", sIndex.cstr(), pCluster->m_sName.cstr() );
		}

		return true;
	};

	return pCluster->WithRlockedIndexes ( fnCmdValidate );
}

static bool CheckClusterIndex ( const CSphString & sIndex, ReplicationClusterRefPtr_c pCluster )
{
	return pCluster->WithRlockedIndexes ( [&]( const auto & hIndexes )
	{
		if ( !hIndexes[sIndex] )
			return TlsMsg::Err ( "table '%s' doesn't belong to cluster '%s'", sIndex.cstr(), pCluster->m_sName.cstr() );

		return true;
	});
}

/////////////////////////////////////////////////////////////////////////////
/// forward declarations
/////////////////////////////////////////////////////////////////////////////

/////////////////////////////////////////////////////////////////////////////
/// remote commands for cluster and index managements
/////////////////////////////////////////////////////////////////////////////

// send local indexes to remote nodes via API
static bool SendClusterIndexes ( ReplicationCluster_t * pCluster, const CSphString & sNode, uint64_t uJoinId, bool bBypass, const Wsrep::GlobalTid_t & tStateID, bool & bOutOfDate );

static bool ValidateUpdate ( const ReplicationCommand_t & tCmd );

static bool CanReplaceIndexes ( const CSphString & sCluster, const VecTraits_T<CSphString> & dIndexes ) EXCLUDES ( g_tClustersLock );

static bool DoClusterAlterUpdate ( const CSphString & sCluster, const CSphString & sUpdate, NODES_E eUpdate );
static bool IsSameVector ( StrVec_t & dSrc, StrVec_t & dDst );


static bool g_bReplicationEnabled = false;
static CSphString g_sReplicationStartError;
static bool g_bReplicationStarted = false;
static constexpr int64_t g_iClusterExitUpdateNodesWaitMs = 10 * 1000;

bool ReplicationEnabled()
{
	return g_bReplicationEnabled;
}

static constexpr const char * szNodeState ( ClusterState_e eState )
{
	switch ( eState )
	{
		case ClusterState_e::CLOSED: return "closed";
		case ClusterState_e::DESTROYED: return "destroyed";
		case ClusterState_e::JOINING: return "joining";
		case ClusterState_e::DONOR: return "donor";
		case ClusterState_e::SYNCED: return "synced";

		default: return "undefined";
	}
};

const char* ReplicationCluster_t::szState() const noexcept
{
	return ::szNodeState ( GetState() );
}

void ReplicationCluster_t::SetState ( ClusterState_e eNodeState )
{
	m_tNodeState.SetValue ( eNodeState );
	m_tNodeState.NotifyAll();
}
ClusterState_e ReplicationCluster_t::GetState() const noexcept
{
	return m_tNodeState.GetValue();
}

ClusterState_e ReplicationCluster_t::WaitReady()
{
	return WaitAny ( [] ( ClusterState_e i ) { return i == ClusterState_e::SYNCED || i == ClusterState_e::DESTROYED; } );
}

bool ReplicationCluster_t::IsHealthy() const
{
	if ( !IsPrimary() )
		return TlsMsg::Err ( "cluster '%s' is not ready, not primary state (%s)", m_sName.cstr(), szState() );

	auto eState = GetState();
	return eState == ClusterState_e::SYNCED
		|| eState == ClusterState_e::DONOR
		|| TlsMsg::Err ( "cluster '%s' is not ready, current state is %s", m_sName.cstr(), szState() );
}

// a state by IST of which no event came. Galera waits for the first one for ever when the donor went away before it
static bool IsIstWithoutEvents ( Wsrep::Provider_i & tProvider )
{
	// both stay 0 when no IST is going on
	int64_t iFirst = 0;
	int64_t iLast = 0;
	tProvider.EnumFindStatsVar ( [&iFirst,&iLast] ( const Wsrep::StatsVars_t & tVar ) -> bool {
		if ( 0==strcmp ( tVar.m_szName, "ist_receive_seqno_start" ) )
			iFirst = tVar.m_tValue.iVal64;
		else if ( 0==strcmp ( tVar.m_szName, "ist_receive_seqno_current" ) )
			iLast = tVar.m_tValue.iVal64;
		return false;
	} );
	return iFirst>0 && iLast<iFirst;
}

static int GetClusterMemLimitMB ( int iMemLimit, int iIndexes )
{
	const int CACHE_PER_INDEX = 16;
	const int MIN_CACHE_SIZE = 128;

	// change default cache size to 16Mb per added index or size of largest rt_mem_limit of RT index but at least 128Mb
	int iSize = iMemLimit / 1024 / 1024;
	iIndexes = Max ( 1, iIndexes );
	return Max ( Max ( iIndexes * CACHE_PER_INDEX, iSize ), MIN_CACHE_SIZE );
}

bool ReplicationCluster_t::Init()
{
	assert ( ReplicationEnabled() );
	CSphString sListenAddr, sIncoming, sFullClusterPath;
	m_sNodeName.SetSprintf ( "node_%s_%s_%d", szIncomingIP(), m_sName.cstr(), GetOsThreadId() );
	sListenAddr.SetSprintf ( "%s:%d", szListenReplicationIP(), int ( m_tPort ) );
	sIncoming.SetSprintf ( "%s,%s:%d:replication", szIncomingProto(), szIncomingIP(), int ( m_tPort ) );
	sFullClusterPath = GetDatadirPath ( m_sPath );

	sphLogDebugRpl ( "node incoming '%s', listen '%s', name '%s'", sIncoming.cstr(), sListenAddr.cstr(), m_sNodeName.cstr() );
	StringBuilder_c sOptions ( ";" );
	WithRlockedOptions ( [&sOptions] ( const auto& tOptions ) { sOptions << tOptions.AsStr(); } );

	// all replication options below have not stored into cluster config
	// set incoming address
	if ( HasIncoming() )
	{
		sOptions.Sprintf ( "ist.recv_addr=%s", szIncomingIP() );
		sOptions << "ist.recv_bind=0.0.0.0";
	}

	// change default cache size to 16Mb per added index but not more than default value
	bool bHaveGcache = false;
	WithRlockedOptions ( [&bHaveGcache] ( const auto& tOptions ) { bHaveGcache = tOptions.m_hOptions.Exists ( "gcache.size" ); } );
	if ( !bHaveGcache )
	{
		int iMaxMemLimit = 0;
		int iIndexes = 0;
		// Galera allocates the whole cache file when it starts. The shards of a table, which can be thousands, do not
		// count: their cluster keeps the size it was created with
		WithRlockedIndexes ( [&iMaxMemLimit, &iIndexes] ( const auto& hIndexes ) {
			for_each ( hIndexes, [&iMaxMemLimit, &iIndexes] ( const auto& hIndex ) {
				if ( !hIndex.first.Begins ( "system." ) )
					++iIndexes;
				cServedIndexRefPtr_c pServed = GetServed ( hIndex.first );
				if ( pServed && pServed->m_tSettings.m_iMemLimit > iMaxMemLimit )
					iMaxMemLimit = pServed->m_tSettings.m_iMemLimit;
			} );
		} );

		int iSizeMB = GetClusterMemLimitMB ( iMaxMemLimit, iIndexes );
		sOptions.Sprintf ( "gcache.size=%dM", iSizeMB );
	}

	// set debug log option
	if ( g_eLogLevel >= SPH_LOG_RPL_DEBUG )
		sOptions += g_sDebugOptions;

	m_pProvider = Wsrep::MakeProvider ( this, m_sNodeName, sListenAddr.cstr(), sIncoming.cstr(), sFullClusterPath.cstr(), sOptions.cstr(), m_tGtid );
	return bool ( m_pProvider );
}

bool ReplicationCluster_t::Connect ( BOOTSTRAP_E eBootStrap )
{
	// no DNS lookup here: Galera resolves the names itself and skips the ones it cannot resolve,
	// while a lookup here drops the whole list for one such name
	StrVec_t dNodes = FilterViewNodesByProto ( Proto_e::REPLICATION, false );

	// an empty list makes Galera start a new cluster
	if ( dNodes.IsEmpty() && eBootStrap!=BOOTSTRAP_E::YES && !GetViewNodes().IsEmpty() )
		return TlsMsg::Err ( "cluster '%s', no replication address in nodes '%s'", m_sName.cstr(), Vec2Str ( GetViewNodes() ).cstr() );

	StringBuilder_c sNodes;
	sNodes << g_sGcommPrefix;
	sNodes.StartBlock ( "," );
	dNodes.Apply ( [&sNodes] ( const CSphString& sNode ) { sNodes << sNode; } );

	sphLogDebugRpl ( "nodes '%s'", sNodes.cstr() );
	if ( g_eLogLevel >= SPH_LOG_RPL_DEBUG ) {
		StringBuilder_c sIndexes ( "," );
		WithRlockedIndexes ( [&sIndexes] ( const auto& hIndexes ) { for_each ( hIndexes, [&] ( const auto& tIndex ) { sIndexes << tIndex.first; } ); } );
		sphLogDebugRpl ( "cluster '%s', gtid %s, indexes '%s', nodes '%s'", m_sName.cstr(), Gtid2Str ( m_tGtid ).cstr(), sIndexes.cstr(), sNodes.cstr() );
	}

	// Connect to cluster
	return m_pProvider->Connect ( m_sName.cstr(), sNodes.cstr(), ( eBootStrap == BOOTSTRAP_E::YES ) );
}

void ReplicationCluster_t::StartListen()
{
	CSphRefcountedPtr<Wsrep::Receiver_i> pReceiver { MakeReceiverCtx ( m_sName, m_pProvider, [this]() { HeartBeat(); } ) };
	m_pProvider->StartListen ( pReceiver.Ptr() );
	sphLogDebugRpl ( "replicator is created for cluster '%s', gtid %s", m_sName.cstr(), Gtid2Str ( m_tGtid ).cstr() );
}

// update cluster state nodes from Galera callback on cluster view changes
void ReplicationCluster_t::UpdateGroupView ( const Wsrep::ViewInfo_t* pView )
{
	const auto* pBoxes = &pView->m_tMemInfo;
	StrVec_t dNodes;
	for ( int i = 0; i < pView->m_iNMembers; ++i )
		dNodes.Append ( ParseNodesFromString ( pBoxes[i].m_sIncoming ) );

	sphLogDebugRpl ( "cluster '%s', gtid %s, view nodes changed: %s > %s", m_sName.cstr(), Gtid2Str ( m_tGtid ).cstr(), Vec2Str ( GetViewNodes() ).cstr(), Vec2Str ( dNodes ).cstr() );
	SetViewNodes ( std::move ( dNodes ) );
}

CSphString WaitClusterReady ( const CSphString& sCluster, int64_t iTimeoutS )
{
	auto pCluster = ClusterByName ( sCluster );
	if ( !pCluster )
		return TlsMsg::MoveToString();

	ClusterState_e eState;
	if ( iTimeoutS<=0 )
		eState = pCluster->WaitAny ( [] ( ClusterState_e i ) { return i == ClusterState_e::SYNCED || i == ClusterState_e::DONOR; } );
	else
		eState = pCluster->WaitAnyForMs ( [] ( ClusterState_e i ) { return i == ClusterState_e::SYNCED || i == ClusterState_e::DONOR; }, iTimeoutS*1000 );
	return szNodeState ( eState );
}

// calls fnVisit for the status variable of this name, when the provider has one
static void VisitStatsVar ( Wsrep::Provider_i & tProvider, const char * szName, const Wsrep::StatsVarsVisitorFN & fnVisit )
{
	tProvider.EnumFindStatsVar ( [szName,&fnVisit] ( const Wsrep::StatsVars_t & tVar ) -> bool {
		if ( 0!=strcmp ( tVar.m_szName, szName ) )
			return false;
		fnVisit ( tVar );
		return true;
	} );
}

// -1 when the provider does not know it
static int64_t GetLastCommitted ( Wsrep::Provider_i & tProvider )
{
	int64_t iVal = -1;
	VisitStatsVar ( tProvider, "last_committed", [&iVal] ( const Wsrep::StatsVars_t & tVar ) { iVal = tVar.m_tValue.iVal64; } );
	return iVal;
}


std::pair<int64_t, CSphString> WaitClusterCommit ( const CSphString& sCluster, int64_t iTxn, int64_t iTimeoutS )
{
	auto pCluster = ClusterByName ( sCluster );
	if ( !pCluster )
		return { -1, TlsMsg::MoveToString() };

	// there is nothing to wait for: the caller asks where the cluster is, which a closed one can not tell
	if ( iTxn<=0 )
	{
		if ( pCluster->GetState()==ClusterState_e::CLOSED || !pCluster->m_pProvider )
			return { -1, SphSprintf ( "cluster '%s' is closed", sCluster.cstr() ) };
		return { GetLastCommitted ( *pCluster->m_pProvider ), "" };
	}

	const uint64_t uObject = pCluster->m_uObject;
	const int64_t tmDeadline = iTimeoutS>0 ? sphMicroTimer() + iTimeoutS*1000000 : INT64_MAX;
	int64_t iVal = -1;
	while ( true )
	{
		auto fnPred = [iTxn, &iVal, pObject=pCluster.Ptr()]()
		{
			// the provider of a cluster which failed to start is deleted while the object is still there
			if ( pObject->GetState()==ClusterState_e::CLOSED || !pObject->m_pProvider )
				return false;
			iVal = GetLastCommitted ( *pObject->m_pProvider );
			return iVal >= iTxn;
		};
		// Galera counts an isolated command only after the callback which wakes us, and a local write wakes nobody: look
		// again after this time
		if ( pCluster->WaitHeartBeatForMs ( fnPred, CLUSTER_WAIT_SLICE_MS ) )
			return { iVal, "" };
		if ( sphMicroTimer()>=tmDeadline )
			return { iVal, "timeout" };

		pCluster = SameCluster ( sCluster, uObject );
		if ( !pCluster )
			return { iVal, TlsMsg::MoveToString() };
	}
}

// callback for Galera that cluster view got changed, ie node either added or removed from cluster.
// It is guaranteed that no other callbacks are called concurrently with it.
void ReplicationCluster_t::ChangeView ( const Wsrep::ViewInfo_t* pView, const char* pState, uint64_t uStateLen, void** ppSstReq, uint64_t* pSstReqLen )
{
	const bool bWasPrimary = IsPrimary();
	const bool bFirstView = m_eStatus==Wsrep::ViewStatus_e::DISCONNECTED;
	m_tGtid = pView->m_tStateId;
	m_iConfID = pView->m_ViewSeqNo;
	m_iSize = pView->m_iNMembers;
	m_iIdx = pView->m_iIdx;
	m_eStatus = pView->m_eStatus;
	// the views of our own leave at shutdown are not primary and say nothing about the cluster
	if ( IsPrimary() || !sphInterrupted() )
		m_bSelfBootstrapOnStartup = ( IsPrimary() && pView->m_iNMembers==1 && pView->m_iIdx==0 );
	if ( IsPrimary() )
	{
		m_tmOutOfPrimary = 0;
		m_iPrimarySize = pView->m_iNMembers;
		UpdateGroupView ( pView );
	} else if ( !m_tmOutOfPrimary )
		m_tmOutOfPrimary = sphMicroTimer();
	{
		const auto * pBoxes = &pView->m_tMemInfo;
		StrVec_t dMembers;
		for ( int i=0; i<pView->m_iNMembers; ++i )
			dMembers.Append ( ParseNodesFromString ( pBoxes[i].m_sIncoming ) );
		dMembers = FilterNodesByProto ( dMembers, Proto_e::SPHINX, false );

		Threads::SccWL_t tNodesWLock ( m_tViewNodesLock );
		m_dLastView = dMembers;
		if ( IsPrimary() )
			m_dPrimaryView = std::move ( dMembers );
	}
	// after a state transfer SetSynced() does it. A provider which can not finish a view change delivers a view which is
	// not primary many times a second: only the first view and the loss of the primary view say something new
	if ( !pView->m_bGap && ( IsPrimary() || bWasPrimary || bFirstView ) )
		ScheduleShardingJobs();

	*ppSstReq = nullptr;
	*pSstReqLen = 0;

	if ( !pView->m_bGap )
		return;

	// a number of this join which no other join of this node has, not even one of an earlier run of the daemon.
	// Not UidShort(), which numbers documents
	const uint64_t dSeed[] = { m_uObject, (uint64_t)sphMicroTimer() };
	const uint64_t uJoinId = sphFNV64 ( dSeed, sizeof ( dSeed ) );
	m_uJoinId = uJoinId;
	m_bAwaitsState = true;

	// the address, a 0 byte and the id
	const char * szAddr = szIncomingProto();
	const size_t uAddrLen = strlen ( szAddr ) + 1;
	const size_t uRequestLen = uAddrLen + sizeof ( uJoinId );
	auto * pRequest = (BYTE*)malloc ( uRequestLen ); // mem will be freed by Galera
	memcpy ( pRequest, szAddr, uAddrLen );
	memcpy ( pRequest + uAddrLen, &uJoinId, sizeof ( uJoinId ) );

	sphLogDebugRpl ( "join %s to '%s', join " UINT64_FMT ", gtid %s", szAddr, m_sName.cstr(), uJoinId, Wsrep::Gtid2Str ( m_tGtid ).cstr() );
	*ppSstReq = pRequest;
	*pSstReqLen = uRequestLen;
	m_tmStateAnswered = 0;
	SetState ( ClusterState_e::JOINING );
	StartJoinWatch ( m_sName, m_uObject, uJoinId );
}

// callback for Galera synced_cb that cluster fully synced and could accept transactions
void ReplicationCluster_t::SetSynced()
{
	SetState ( ClusterState_e::SYNCED );
	// a rejoin which has been asked for and not begun stays due: what it was asked for happened after the node got its
	// data, or while it was applying what was written meanwhile
	m_iRejoinAttempts.store ( 0, std::memory_order_release );
	m_bGaleraStateErased.store ( false, std::memory_order_release );
	// the transfers it waited for are over, so what they hold of the tables is released. In a job of its own: the release
	// waits for a write which is still in flight, and Galera's callback must not be held by it
	if ( m_bAwaitsState.exchange ( false ) )
		Threads::StartJob ( [sCluster=m_sName] { RecvState::FreeJoinStates ( sCluster ); } );
	if ( IsPrimary() )
	{
		if ( !LacksRows() )
			RplBinlog()->OnClusterSynced ( *this );
		ScheduleShardingJobs();
	}

	sphLogDebugRpl ( "synced cluster '%s', gtid %s", m_sName.cstr(), Wsrep::Gtid2Str ( m_tGtid ).cstr() );
}

bool ReplicationCluster_t::DonateSST ( CSphString sJoiner, uint64_t uJoinId, const Wsrep::GlobalTid_t* pStateID, bool bBypass )
{
	Wsrep::GlobalTid_t tGtid = *pStateID;

	sphLogDebugRpl ( "donate %s to %s, join " UINT64_FMT ", state gtid %s, current gtid %s, current indexes '%s', bypass %d", m_sName.cstr(), sJoiner.cstr(), uJoinId, Wsrep::Gtid2Str ( tGtid ).cstr(), Wsrep::Gtid2Str ( m_tGtid ).cstr(), Vec2Str ( GetIndexes() ).cstr(), (int)bBypass );

	SetState ( ClusterState_e::DONOR );
	bool bOutOfDate = false;
	const bool bOk = SendClusterIndexes ( this, sJoiner, uJoinId, bBypass, tGtid, bOutOfDate );
	SetState ( ClusterState_e::SYNCED );

	if ( !bOk )
		sphWarning ( "%s", TlsMsg::szError() );

	// The joiner has asked for its state again, so another donation is on the way to it. Galera knows a donation by donor
	// and joiner only: a failure of this one would reach the join of now, and a joiner aborts on that. Reported as sent,
	// it takes the donor out of its state and does nothing to the joiner, which waits for the donation with its id
	const bool bReportSent = bOk || bOutOfDate;
	if ( !bReportSent )
		tGtid.m_iSeqNo = Wsrep::WRONG_SEQNO;

	// on shutdown a failed SST is not reported: Galera aborts the joiner on such a report; the donor just leaves the group
	if ( bReportSent || !sphInterrupted() )
		m_pProvider->SstSent ( tGtid, bReportSent );

	sphLogDebugRpl ( "donate cluster %s to %s, gtid %s, bypass %d, done %d, out of date %d", m_sName.cstr(), sJoiner.cstr(), Wsrep::Gtid2Str ( tGtid ).cstr(), (int)bBypass, (int)bOk, (int)bOutOfDate );
	return bOk;
}

void ReplicationCluster_t::OnRecvStarted()
{
	m_bWorkerActive.SetValue ( true );
	SetState ( ClusterState_e::JOINING );
}

void ReplicationCluster_t::OnRecvFinished ( bool bSuccess )
{
	// a transfer which the watcher of the join ended is a failure, however the receiver ends after it
	if ( m_bJoinStalled.exchange ( false ) )
		bSuccess = false;

	// IST refused on the files seqno, or a transfer broke: rejoin by a separate task, not from this callback
	bool bMarked = m_bRejoinNeeded.exchange ( false, std::memory_order_acq_rel );
	const bool bRejoin = !bSuccess && ( bMarked || m_iRejoinAttempts.load ( std::memory_order_acquire )>0 ) && !IsExiting() && !sphInterrupted();
	m_iListenPort = 0;
	// before the state: the node must not report a cluster which neither joins nor is about to
	if ( bRejoin )
		m_bRejoinDue = true;

	SetState ( bSuccess ? ClusterState_e::CLOSED : ClusterState_e::DESTROYED );
	m_bWorkerActive.SetValueAndNotifyAll ( false );

	if ( bRejoin )
		StartClusterRejoin ( m_sName, false );
}

void ReplicationCluster_t::AbortSST()
{
	if ( GetState() != ClusterState_e::JOINING )
		return;

	assert ( m_pProvider );
	sphLogDebugRpl ( "aborting SST" );
	Wsrep::GlobalTid_t tGtid {};
	m_pProvider->SstReceived ( tGtid, -ECANCELED );
}

// how long the cancel of a state transfer has to reach Galera before Disconnect() goes on
static constexpr int SST_CANCEL_START_MS = 1000;

// shutdown and delete cluster, also join cluster recv thread
void ReplicationCluster_t::DisconnectAndDeleteProvider()
{
	m_iListenPort = 0; // also where the start failed before there was a provider
	ScopedMutex_t tLock ( m_tProviderLock );
	if ( !m_pProvider )
		return;

	// The cancel waits for Galera's mutex of the state transfer, which a receiver of an IST holds until the IST ends. With
	// a donor which went away before the first event it never ends, only Disconnect() stops it: so both run at once.
	// Galera marks the transfer as canceled before it waits, and this has to happen before Disconnect() lets the receiver
	// go on, else it waits for events which never come. The mark can not be seen from here, so the cancel gets time
	CSphAutoEvent tCancelDone;
	SphThread_t tCancelThread;
	const bool bCancelThread = GetState()==ClusterState_e::JOINING
		&& Threads::Create ( &tCancelThread, [this,&tCancelDone] { AbortSST(); tCancelDone.SetEvent(); }, false, "sst_cancel" );
	if ( bCancelThread )
		tCancelDone.WaitEvent ( SST_CANCEL_START_MS );
	else
		AbortSST();

	sphLogDebugRpl ( "disconnecting from cluster %s, gtid %s", m_sName.cstr(), Wsrep::Gtid2Str ( m_tGtid ).cstr() );
	m_pProvider->Disconnect();
	sphLogDebugRpl ( "disconnected from cluster %s, gtid %s", m_sName.cstr(), Wsrep::Gtid2Str ( m_tGtid ).cstr() );

	if ( bCancelThread )
		Threads::Join ( &tCancelThread );
}

// Galera can not delete a provider which is connected and whose receiver never ran: the destructor waits for ever for
// the queue of the views to be read (fifo_flush() in gu_fifo.c). At a shutdown such a provider leaves the group and is
// left behind: its connection is closed by then, and it goes with the process
void ReplicationCluster_t::DisconnectAndForgetProvider()
{
	DisconnectAndDeleteProvider();
	ScopedMutex_t tLock ( m_tProviderLock );
	m_pProvider = nullptr;
}

void ReplicationCluster_t::ResetProviderAfterStartupFailure()
{
	DisconnectAndDeleteProvider();
	m_bWorkerActive.Wait ( [] ( bool bWorking ) { return !bWorking; } );
	ScopedMutex_t tLock ( m_tProviderLock );
	SafeDelete ( m_pProvider );
}

ReplicationCluster_t::~ReplicationCluster_t()
{
	sphLogDebugRpl ( "cluster '%s' wait to finish", m_sName.scstr() );
	// Listening thread are now running and receiving writesets. Wait for them
	// to join. Thread will join after signal handler closes wsrep connection
	m_bWorkerActive.Wait ( [] ( bool bWorking ) { return !bWorking; } );

	HeartBeat();

	sphLogDebugRpl ( "deleting provider of cluster %s", m_sName.cstr() );
	SafeDelete ( m_pProvider );
	sphLogDebugRpl ( "cluster '%s' finished, cluster deleted", m_sName.scstr() );
	if ( m_pOnDestroyed )
		m_pOnDestroyed->SetValueAndNotifyAll ( true );
}

// add 'RPL' flag - i.e., that we're working in replication
struct RPLRep_t: public MiniTaskInfo_t
{
	DECLARE_RENDER ( RPLRep_t );
};

DEFINE_RENDER ( RPLRep_t )
{
	auto& tInfo = *(RPLRep_t*)const_cast<void*> ( pSrc );
	dDst.m_sDescription.Sprintf ( "(RPL %.2T)", tInfo.m_tmStart );
	dDst.m_sChain << "RPL ";
}

struct KeysTraits_t
{
	int m_iOff;
	int m_iCount;
	bool m_bShared;
};

struct ReplicateKeys_t
{
	CSphVector<KeysTraits_t> m_dKeys;
	CSphVector<uint64_t> m_dHashes;

	VecTraits_T<uint64_t> AddKeys ( int iCount, bool bShared )
	{
		if ( !iCount )
			return VecTraits_T<uint64_t>();

		int iOff = m_dHashes.GetLength();

		auto & tItem = m_dKeys.Add();
		tItem.m_bShared = bShared;
		tItem.m_iOff = iOff;
		tItem.m_iCount = iCount;

		m_dHashes.AddN ( iCount );
		return m_dHashes.Slice ( iOff, iCount );
	}

	void AddKey ( uint64_t uKey, bool bShared )
	{
		AddKeys ( 1, bShared )[0] = uKey;
	}
};

static StringBuilder_c & operator << ( StringBuilder_c & tBuilder, const ReplicateKeys_t & tKeys )
{
	tBuilder.StartBlock ( "," );
	for ( const auto & tItem : tKeys.m_dKeys )
	{
		const auto & dKeys = tKeys.m_dHashes.Slice ( tItem.m_iOff, tItem.m_iCount );
		const char * sExclusive = ( tItem.m_bShared ? "" : "(e)" );
		for ( uint64_t uDocid : dKeys )
			tBuilder.Sprintf ( "0x%X%s", uDocid, sExclusive );
	}

	tBuilder.FinishBlock();
	return tBuilder;
}

// local writes from before their certification to the end of their commit; the shutdown waits for them
static Threads::Coro::Waitable_T<int> g_tCommittingWrites { 0 };

// repl version
// replicate serialized data into cluster and call commit monitor along
static bool Replicate ( ReplicationCluster_t & tCluster, const CSphString & sTable, const ReplicateKeys_t & tKeys, const VecTraits_T<BYTE>& dQueries, Wsrep::Writeset_i& tWriteSet, CommitMonitor_c&& tMonitor, const AttrUpdateSharedPtr_t & pUpdate, bool bUpdate, bool bSharedKeys )
{
	TRACE_CONN ( "conn", "Replicate" );

	// just displays 'RPL' flag.
	auto RPL = PublishTaskInfo ( new RPLRep_t );

	RPL_TNX << "replicating, data: " << dQueries.GetLength() << ", keys: " << tKeys.m_dKeys.GetLength() << " [" << tKeys << "]";

	for ( const auto & tItem : tKeys.m_dKeys )
	{
		const auto & dKeys = tKeys.m_dHashes.Slice ( tItem.m_iOff, tItem.m_iCount );
		if ( !tWriteSet.AppendKeys ( dKeys, tItem.m_bShared ) )
			return false;
	}

	if ( !tWriteSet.AppendData ( dQueries ) )
		return false;

	auto dFinalReport = AtScopeExit ( [&tWriteSet] {
		sphLogDebugRpl ( "%s seq " INT64_FMT, ( tWriteSet.LastOk() ? "committed" : "rolled-back" ), tWriteSet.LastSeqno() );
	} );

	TRACE_CONN ( "conn", "pProvider->replicate" );
	{
		Threads::ScopedScheduler_c tWaiting ( tCluster.m_pWriteThread );
		if ( !tWriteSet.Replicate() )
		{
			RPL_TNX << "replicating seq " << tWriteSet.LastSeqno() << ", commands " << tKeys.m_dKeys.GetLength();
			return false;
		}

		if ( !tWriteSet.PreCommit() )
			return false;
	}

	// the other nodes apply a certified write whatever happens here: DROP or ALTER of its own session must not end its wait
	session::IgnoreStopLockWait_c tIgnoreStop;

	bool bOk = false;
	// in case only commit failed
	// need to abort running transaction prior to rollback
	if ( !bUpdate )
		bOk = tMonitor.Commit ();
	else
		bOk = tMonitor.UpdateTOI ();

	// Galera has given this write its place and the other nodes apply it, so it is finished as committed even if the
	// commit failed here: otherwise its seqno stays in the commit monitor and nothing after it is ever committed
	const CSphString sError = bOk ? "" : TlsMsg::szError();
	// marked while this write still holds the commit order: once it is released, a later write saves its position,
	// and a node which dies before the mark is saved would ask only for what follows that one
	if ( !bOk )
	{
		// a wrong update fails on every node; one which the shutdown stopped fails here only
		if ( !bUpdate || ( pUpdate && pUpdate->m_bGivenUp ) )
		{
			CSphString sWhat;
			sWhat.SetSprintf ( "a write which the other nodes apply was not committed here (%s)", sError.cstr() );
			MarkClusterLacksRows ( tCluster.m_sName, sWhat.cstr(), tWriteSet.LastSeqno() );
		} else
			sphWarning ( "cluster '%s': update of table '%s' failed: %s", tCluster.m_sName.cstr(), sTable.cstr(), sError.cstr() );
	}
	tWriteSet.InterimCommit();
	tWriteSet.PostCommit();

	return bOk || TlsMsg::Err ( "%s", sError.cstr() );
}

// replicate serialized data into cluster in TotalOrderIsolation mode and call commit monitor along
static bool ReplicateTOI ( ReplicationCluster_t & tCluster, const ReplicateKeys_t & tKeys, const VecTraits_T<BYTE> & tQueries, Wsrep::Writeset_i & tWriteSet, CommitMonitor_c && tMonitor, ReplicationCommand_t & tCmd )
{
	bool bOk = false;
	{
		Threads::ScopedScheduler_c tWaiting ( tCluster.m_pWriteThread );
		bOk = tWriteSet.ToExecuteStart ( tKeys.m_dHashes, tQueries );
	}
	sphLogDebugRpl ( "replicating TOI %d, seq " INT64_FMT, (int)bOk, tWriteSet.LastSeqno() );
	if ( !bOk )
		return false;

	tCmd.m_iOrderSeqNo = tWriteSet.LastSeqno();

	// FIXME!!! can not fail TOI transaction
	tMonitor.CommitTOI();
	tWriteSet.ToExecuteEnd();

	sphLogDebugRpl ( "%s seq " INT64_FMT, tWriteSet.LastOk() ? "commited" : "rolled-back", tWriteSet.LastSeqno() );
	return tWriteSet.LastOk();
}

// get cluster status variables (our and Galera)
static void ShowClusterCoreStatusVars ( ReplicationCluster_t & tCluster, VectorLike& dOut, const char* sName )
{
	if ( dOut.MatchAddf ( "cluster_%s_nodes_set", sName ) )
		dOut.Add ( Vec2Str ( tCluster.m_dClusterNodes ).cstr() );

	if ( dOut.MatchAddf ( "cluster_%s_nodes_view", sName ) )
	{
		StringBuilder_c sNodes ( "," );
		tCluster.FilterViewNodes ( [&sNodes] ( const CSphString& sNode ) { sNodes << sNode; } );
		dOut.Add ( sNodes.cstr() );
	}

	if ( dOut.MatchAddf ( "cluster_%s_indexes_count", sName ) )
		tCluster.WithRlockedIndexes ( [&dOut] ( const auto& hIndexes ) { dOut.Addf ( "%d", hIndexes.GetLength() ); } );

	if ( dOut.MatchAddf ( "cluster_%s_indexes", sName ) )
	{
		StringBuilder_c tBuf ( "," );
		tCluster.WithRlockedIndexes ( [&tBuf] ( const auto& hIndexes ) { for_each ( hIndexes, [&] ( const auto& tIndex ) { tBuf << tIndex.first; } ); } );
		dOut.Add ( tBuf.cstr() );
	}

	if ( dOut.Matchf ( "cluster_%s_last_error", sName ) )
	{
		ScopedMutex_t tErrorLock ( tCluster.m_tErrorLock );
		if ( !tCluster.m_sError.IsEmpty() )
		{
			dOut.Addf ( "cluster_%s_last_error", sName );
			dOut.Add ( tCluster.m_sError.cstr() );
		}
	}
}

void ReplicationCluster_t::ShowStatus ( VectorLike& dOut )
{
	const char* sName = m_sName.cstr();

	// cluster vars
	if ( dOut.MatchAdd ( "cluster_name" ) )
		dOut.Add ( m_sName );

	if ( !m_pProvider )
	{
		if ( dOut.MatchAddf ( "cluster_%s_status", sName ) )
			dOut.Add ( "recovery-required" );
		if ( dOut.MatchAddf ( "cluster_%s_node_state", sName ) )
			dOut.Add ( szState() );
		ShowClusterCoreStatusVars ( *this, dOut, sName );
		return;
	}

	assert ( m_eStatus >= Wsrep::ViewStatus_e::PRIMARY && m_eStatus < Wsrep::ViewStatus_e::MAX );

	if ( dOut.MatchAddf ( "cluster_%s_state_uuid", sName ) )
		dOut.Add ( Wsrep::Uuid2Str ( m_tGtid.m_tUuid ) );
	if ( dOut.MatchAddf ( "cluster_%s_state_seqno", sName ) )
		dOut.Add().SetSprintf ( INT64_FMT, m_tGtid.m_iSeqNo );
	if ( dOut.MatchAddf ( "cluster_%s_conf_id", sName ) )
		dOut.Add().SetSprintf ( INT64_FMT, m_iConfID );
	if ( dOut.MatchAddf ( "cluster_%s_status", sName ) )
		dOut.Add() = Wsrep::GetViewStatus ( m_eStatus );
	if ( dOut.MatchAddf ( "cluster_%s_size", sName ) )
		dOut.Add().SetSprintf ( "%d", m_iSize );
	if ( dOut.MatchAddf ( "cluster_%s_local_index", sName ) )
		dOut.Add().SetSprintf ( "%d", m_iIdx );
	if ( dOut.MatchAddf ( "cluster_%s_node_state", sName ) )
		dOut.Add ( szState() );
	ShowClusterCoreStatusVars ( *this, dOut, sName );

	// SST progress
	ClusterState_e eState = GetState();
	bool bHasSst = ( eState==ClusterState_e::DONOR || eState==ClusterState_e::JOINING );
	SstProgressStatus_t tProgressStatus;
	if ( bHasSst )
		m_pSstProgress->GetStatus ( tProgressStatus );
	if ( dOut.MatchAddf ( "cluster_%s_sst_total", sName ) )
	{
		if ( bHasSst )
			dOut.Add().SetSprintf ( "%d", (int)( tProgressStatus.m_fTotal * 100 ) );
		else
			dOut.Add ( "-" );
	}
	if ( dOut.MatchAddf ( "cluster_%s_sst_stage", sName ) )
	{
		if ( bHasSst )
			dOut.Add( SstGetStageName ( tProgressStatus.m_eCurrentStage ) );
		else
			dOut.Add ( "-" );
	}
	if ( dOut.MatchAddf ( "cluster_%s_sst_stage_total", sName ) )
	{
		if ( bHasSst )
			dOut.Add().SetSprintf ( "%d", (int)( tProgressStatus.m_fCurrentStageTotal * 100 ) );
		else
			dOut.Add ( "-" );
	}
	if ( dOut.MatchAddf ( "cluster_%s_sst_table", sName ) )
	{
		if ( bHasSst )
			dOut.Add().SetSprintf( "%d (%s)", tProgressStatus.m_iTable, tProgressStatus.m_sTable.cstr() );
		else
			dOut.Add( "-" );
	}
	if ( dOut.MatchAddf ( "cluster_%s_sst_tables", sName ) )
	{
		if ( bHasSst )
			dOut.Add().SetSprintf( "%d", tProgressStatus.m_iTablesCount );
		else
			dOut.Add( "-" );
	}

	// cluster status
	m_pProvider->EnumStatsVars ( [&dOut,&sName] ( const Wsrep::StatsVars_t& tVar ) {
		if ( !dOut.MatchAddf ( "cluster_%s_%s", sName, tVar.m_szName ) )
			return;

		switch ( tVar.m_eType )
		{
		case Wsrep::StatsVars_t::STRING:
			dOut.Add ( tVar.m_tValue.szString );
			return;

		case Wsrep::StatsVars_t::DOUBLE:
			dOut.Addf ( "%f", tVar.m_tValue.fDouble );
			return;

		case Wsrep::StatsVars_t::INT64:
			dOut.Addf ( "%l", tVar.m_tValue.iVal64 );
			return;

		default:
			assert ( 0 && "Internal error" );
		}
	} );
}

// The node asked for the data of the cluster and has not synced since. A restart forgets that, so of a node which is not
// synced it is also told by the disk: a forced SST removes grastate.dat and the position in the binlog, and Galera writes
// a file with a zero uuid until the node has a state
static bool AwaitsState ( const ReplicationCluster_t & tCluster )
{
	if ( tCluster.m_bAwaitsState )
		return true;
	if ( IsSyncedOrDonor ( tCluster.GetState() ) || tCluster.m_tGtid.m_iSeqNo>=0 )
		return false;

	Wsrep::GlobalTid_t tSaved;
	bool bLastToLeave = false;
	ReadGrastate ( GetDatadirPath ( tCluster.m_sPath ), tSaved, bLastToLeave );
	return tSaved.m_tUuid==Wsrep::UUID_t {};
}


// set Galera option for cluster
bool ReplicateSetOption ( const CSphString& sCluster, const CSphString& sName, const CSphString& sVal )
{
	auto pCluster = ClusterByName ( sCluster, "unknown cluster '%s' in SET statement" );
	if ( !pCluster )
		return false;

	if ( !pCluster->m_pProvider )
	{
		// the one option which means something for a cluster which did not start: start it from this node
		if ( sName!="pc.bootstrap" || sVal!="1" )
			return TlsMsg::Err ( "cluster '%s' is not ready, recovery is required", sCluster.cstr() );

		pCluster = nullptr; // the start replaces the object, and waits for it to be freed
		if ( IsShardClusterName ( sCluster ) )
			return StartShardCluster ( sCluster );

		bool bNewHistory = false;
		return CheckClusterCanStartHere ( sCluster, bNewHistory ) && ClusterBootstrap ( sCluster, bNewHistory );
	}

	// without a primary view this one has to end with a primary view or with an error. A node which waits for a state may
	// still take itself for a member of one
	const bool bAwaitsState = AwaitsState ( *pCluster );
	if ( sName=="pc.bootstrap" && sVal=="1" && ( bAwaitsState || !pCluster->IsPrimary() ) )
	{
		pCluster = nullptr; // a restart replaces the object
		// such a node is refused before anything is done on it, with the member to start the cluster from
		bool bNewHistory = false;
		if ( bAwaitsState && !CheckClusterCanStartHere ( sCluster, bNewHistory ) )
			return false;
		return ClusterBootstrap ( sCluster, bNewHistory );
	}

	if ( !pCluster->m_pProvider->OptionsSet ( sName, sVal ) )
		return false;

	pCluster->WithWlockedOptions ( [&] ( ClusterOptions_t& hOptions ) { hOptions.m_hOptions.Add ( sVal, sName ); } );
	return true;
}

// The binlog, which has the position of a cluster after a crash, is removed at a clean stop, and only a cluster which ran
// writes it into grastate.dat. Without it nothing can choose the member to restart a shard cluster from
static void KeepShardPosition ( const ReplicationCluster_t & tCluster )
{
	// the position of the group, of which the node has only a part
	if ( tCluster.m_bAwaitsState )
		return;

	const CSphString sPath = GetDatadirPath ( tCluster.m_sPath );
	Wsrep::GlobalTid_t tSaved;
	bool bLastToLeave = false;
	ReadGrastate ( sPath, tSaved, bLastToLeave );
	if ( tSaved.m_iSeqNo<0 && tCluster.m_tGtid.m_iSeqNo>=0 && tSaved.m_tUuid==tCluster.m_tGtid.m_tUuid && !SaveGrastatePosition ( sPath, tCluster.m_tGtid ) )
		sphWarning ( "cluster '%s': %s", tCluster.m_sName.cstr(), TlsMsg::szError() );
}


// delete all clusters on daemon shutdown
void ReplicationServiceShutdown() EXCLUDES ( g_tClustersLock )
{
	Threads::CallCoroutine ( [] {
		// a commit which fails now has to find its cluster to save that, so no lock is held until all commits have ended
		CSphVector<ReplicationClusterRefPtr_c> dClusters;
		{
			Threads::SccRL_t rLock ( g_tClustersLock );
			for ( auto & tCluster : g_hClusters )
				dClusters.Add ( tCluster.second );
		}
		if ( dClusters.IsEmpty() )
			return;

		sphLogDebugRpl ( "clusters (%d) delete invoked", dClusters.GetLength() );
		for ( auto & pCluster : dClusters )
		{
			sphLogDebugRpl ( "cluster '%s' delete", pCluster->m_sName.cstr() );
			// a user cluster keeps what it had: --new-cluster-force depends on it
			if ( !pCluster->m_pProvider && IsShardClusterName ( pCluster->m_sName ) )
				KeepShardPosition ( *pCluster );
			pCluster->DisconnectAndDeleteProvider();
			// the receiver thread may still be committing
			pCluster->m_bWorkerActive.Wait ( [] ( bool bWorking ) { return !bWorking; } );
		}

		// after the disconnect, which releases a write that waits for the other nodes
		g_tCommittingWrites.Wait ( [] ( int iWrites ) { return !iWrites; } );

		sphLogDebugRpl ( "clusters delete done" );
		// a config saved from now on would not have the clusters
		SealConfig();
		Threads::SccWL_t wLock ( g_tClustersLock );
		g_hClusters.Reset();
	} );
}


// collect clusters and their indexes
CSphVector<ClusterDesc_t> ReplicationCollectClusters ()  EXCLUDES ( g_tClustersLock )
{
	CSphVector<ClusterDesc_t> dClusters;

	if ( !ReplicationEnabled() )
		return dClusters;

	struct ClusterSnapshot_t
	{
		ReplicationClusterRefPtr_c m_pCluster;
		CSphString m_sName;
		CSphString m_sPath;
		CSphString m_sUser;
		StrVec_t m_dClusterNodes;
		bool m_bSelfBootstrapOnStartup = false;
	};

	CSphVector<ClusterSnapshot_t> dSnapshot;
	{
		Threads::SccRL_t tLock ( g_tClustersLock );
		dSnapshot.Reserve ( g_hClusters.GetLength() );
		for ( const auto& tCluster : g_hClusters )
		{
			// should save all clusters on start
			// but skip cluster that just joining from user request
			if ( tCluster.second->GetState() == ClusterState_e::JOINING && tCluster.second->m_bUserRequest )
				continue;

			ClusterSnapshot_t & tSnapshot = dSnapshot.Add();
			tSnapshot.m_pCluster = tCluster.second;
			tSnapshot.m_sName = tCluster.second->m_sName;
			tSnapshot.m_sPath = tCluster.second->m_sPath;
			tSnapshot.m_sUser = tCluster.second->GetUserSnapshot();
			tSnapshot.m_dClusterNodes = tCluster.second->m_dClusterNodes;
			tSnapshot.m_bSelfBootstrapOnStartup = tCluster.second->m_bSelfBootstrapOnStartup && tCluster.second->m_dClusterNodes.GetLength()==1;
		}
	}

	dClusters.Reserve ( dSnapshot.GetLength() );
	for ( const auto& tSnapshot : dSnapshot )
	{
		const auto & pCluster = tSnapshot.m_pCluster;

		// Copy m_hIndexes and m_tOptions under the per-cluster locks that guard them, not via the bare
		// ClusterDesc_t copy ctor. That ctor re-hashes both string hashes while not holding the
		// corresponding per-cluster locks, racing a concurrent ALTER CLUSTER ADD/DROP that mutates them
		// under m_tIndexLock / m_tOptsLock; the race relocates a key mid-copy and crashes in
		// CSphStrHashFunc::Hash on a freed CSphString (observed as a SIGSEGV in
		// ReplicationCollectClusters during chaotic node rejoins).
		ClusterDesc_t & tDesc = dClusters.Add();
		tDesc.m_sName = tSnapshot.m_sName;
		tDesc.m_sPath = tSnapshot.m_sPath;
		tDesc.m_sUser = tSnapshot.m_sUser;
		tDesc.m_dClusterNodes = tSnapshot.m_dClusterNodes;
		tDesc.m_bSelfBootstrapOnStartup = tSnapshot.m_bSelfBootstrapOnStartup;
		pCluster->WithRlockedIndexes ( [&tDesc,pCluster] ( const auto & hIndexes )
		{
			tDesc.m_iFilesSeqNo = pCluster->m_iFilesSeqNo;
			tDesc.m_bLacksRows = pCluster->m_bLacksRows;
			for ( const auto & tIndex : hIndexes )
				tDesc.m_hIndexes.Add ( tIndex.first );
		} );
		pCluster->WithRlockedOptions ( [&tDesc] ( const auto & tOptions )
		{
			tDesc.m_tOptions = tOptions;
		} );
	}
	return dClusters;
}


// dump all clusters statuses
void ReplicateClustersStatus ( VectorLike & dStatus ) EXCLUDES ( g_tClustersLock )
{
	Threads::SccRL_t tLock ( g_tClustersLock );
	for_each ( g_hClusters, [&dStatus] (const auto& tCluster) { tCluster.second->ShowStatus ( dStatus ); });
}

// check whether index with given name exists and it is mutable (pq or rt) or distributed
static bool CheckIndexExists ( const CSphString & sIndex )
{
	cServedIndexRefPtr_c pServed = GetServed ( sIndex );
	bool bMutable = ServedDesc_t::IsMutable ( pServed );
	cDistributedIndexRefPtr_t pDist ( !bMutable ? GetDistr ( sIndex ) : nullptr );
	if ( !bMutable && !pDist )
		return TlsMsg::Err ( "unknown table '%s'", sIndex.cstr() );

	if ( ServedDesc_t::IsMutable ( pServed ) || pDist )
		return true;
	else
		return TlsMsg::Err ( "wrong type of table '%s'", sIndex.cstr() );
}

static StrVec_t SplitIndexes ( const CSphString & sIndexes )
{
	const char * sIndexesNameDel = ",` ";
	StrVec_t dRes;

	sphSplitApply ( sIndexes.cstr(), sIndexes.Length(), sIndexesNameDel, [&dRes] ( const char * sTok, int iLen )
	{
		if ( !iLen )
			return;
		dRes.Add().SetBinary ( sTok, iLen );
	});

	return dRes;
}

static bool CheckIndexesExists ( const CSphString & sIndex )
{
	StrVec_t dIndexes = SplitIndexes ( sIndex );
	for ( const CSphString & sIndex : dIndexes )
	{
		if ( !CheckIndexExists ( sIndex ) )
			return false;
	}

	return true;
}

// set cluster name into index desc for fast rejects
static bool AssignClusterToIndexUnl ( const CSphString & sIndex, const CSphString & sCluster )
{
	TlsMsg::ResetErr();
	cServedIndexRefPtr_c pServed = GetServed ( sIndex );
	bool bMutable = ServedDesc_t::IsMutable ( pServed );
	cDistributedIndexRefPtr_t pDist ( !bMutable ? GetDistr ( sIndex ) : nullptr );
	if ( !bMutable && !pDist )
		return TlsMsg::Err ( "unknown table, or wrong type of table '%s'", sIndex.cstr() );

	if ( bMutable )
	{
		if ( pServed->m_sCluster==sCluster )
			return true;

		ServedIndexRefPtr_c pClone = MakeFullClone ( pServed );
		pClone->m_sCluster = sCluster;
		// a clone of a table which was dropped or renamed meanwhile must not take its name back
		if ( !g_pLocalIndexes->Replace ( pClone, sIndex, pServed.Ptr() ) )
			return TlsMsg::Err ( "unknown table '%s'", sIndex.cstr() );
	} else
	{
		if ( pDist->m_sCluster==sCluster )
			return true;

		DistributedIndexRefPtr_t pNewDist ( pDist->Clone() );
		pNewDist->m_sCluster = sCluster;
		if ( !g_pDistIndexes->Replace ( pNewDist, sIndex, pDist.Ptr() ) )
			return TlsMsg::Err ( "unknown table '%s'", sIndex.cstr() );
	}

	return true;
}

bool AssignClusterToIndex ( const CSphString & sIndex, const CSphString & sCluster )
{
	// the coroutine may end on another thread, which has its own error message
	CSphString sError;
	bool bOk = Threads::CallCoroutineRes ( [&]
	{
		Threads::ScopedCoroMutex_t tLock ( g_tClusterAssignLock );
		bool bAssigned = AssignClusterToIndexUnl ( sIndex, sCluster );
		TlsMsg::MoveError ( sError );
		return bAssigned;
	});

	return bOk || TlsMsg::Err ( "%s", sError.scstr() );
}

bool AssignClusterToIndexes ( const VecTraits_T<CSphString> & dIndexes, const CSphString & sCluster )
{
	for ( const CSphString & sIndex : dIndexes )
	{
		if ( !AssignClusterToIndex ( sIndex, sCluster ) )
			return false;
	}

	return true;
}

// lock or unlock write operations to disk chunks of index
static bool EnableIndexWrite ( const CSphString & sIndex )
{
	cServedIndexRefPtr_c pServed = GetServed ( sIndex );
	bool bMutable = ServedDesc_t::IsMutable ( pServed );
	cDistributedIndexRefPtr_t pDist ( !bMutable ? GetDistr ( sIndex ) : nullptr );
	if ( !bMutable && !pDist )
		return TlsMsg::Err ( "unknown or wrong-typed table '%s'", sIndex.cstr() );

	if ( pDist )
		return true;

	RIdx_T<RtIndex_i*> ( pServed )->EnableSave();
	return true;
}

// handle replicated command (came from outside)
bool HandleCmdReplicated ( RtAccum_t & tAcc ) NO_THREAD_SAFETY_ANALYSIS
{
	TRACE_SCHED ( "conn", "HandleCmdReplicated" );
	TlsMsg::ResetErr();

	if ( tAcc.m_dCmd.IsEmpty() )
		return TlsMsg::Err ( "empty accumulator" );

	const ReplicationCommand_t & tCmd = *tAcc.m_dCmd[0];
	bool bCmdCluster = ( tAcc.m_dCmd.GetLength()==1
		&& ( tCmd.m_eCommand==ReplCmd_e::CLUSTER_ALTER_ADD || tCmd.m_eCommand==ReplCmd_e::CLUSTER_ALTER_DROP || tCmd.m_eCommand==ReplCmd_e::CLUSTER_ALTER_UPDATE_USER
			|| tCmd.m_eCommand==ReplCmd_e::BULK_IMPORT_ATTACH || tCmd.m_eCommand==ReplCmd_e::SHARD_PREPARE
			|| tCmd.m_eCommand==ReplCmd_e::SHARD_ACTIVATE || tCmd.m_eCommand==ReplCmd_e::SHARD_CANCEL || tCmd.m_eCommand==ReplCmd_e::SHARD_DROP ) );
	if ( bCmdCluster )
	{
		if ( tCmd.m_eCommand==ReplCmd_e::CLUSTER_ALTER_ADD && !CheckIndexesExists ( tCmd.m_sIndex ) )
			return TlsMsg::Err ( "replication error: %s, command %d, cluster %s", TlsMsg::szError(), (int)tCmd.m_eCommand, tCmd.m_sCluster.cstr() );

		CommitMonitor_c tCommit ( tAcc );
		return tCommit.CommitTOI();
	}

	if ( tCmd.m_eCommand==ReplCmd_e::AUTH_ADD || tCmd.m_eCommand==ReplCmd_e::AUTH_DELETE )
	{
		CommitMonitor_c tCommit ( tAcc );
		return tCommit.Commit();
	}

	if ( tAcc.m_dCmd.GetLength()==1 &&
		( tCmd.m_eCommand== ReplCmd_e::UPDATE_API
			 || tCmd.m_eCommand== ReplCmd_e::UPDATE_QL
			 || tCmd.m_eCommand== ReplCmd_e::UPDATE_JSON ) )
	{
		int iUpd = -1;
		CSphString sWarning;
		CommitMonitor_c tCommit ( tAcc, &sWarning, &iUpd );
		bool bOk = tCommit.UpdateTOI();
		if ( !sWarning.IsEmpty() )
			sphWarning ( "%s", sWarning.cstr() );
		return bOk;

		// FIXME!!! make update trx
	}

	cServedIndexRefPtr_c pServed = GetServed ( tCmd.m_sIndex );
	if ( !pServed )
		return TlsMsg::Err ( "unknown table '%s' for replication, command %d, cluster '%s'", tCmd.m_sIndex.cstr(), (int)tCmd.m_eCommand, tCmd.m_sCluster.cstr() );
	if ( !ServedDesc_t::IsMutable ( pServed ) )
		return TlsMsg::Err ( "wrong type of table '%s' for replication, command %d, cluster '%s'", tCmd.m_sIndex.cstr(), (int)tCmd.m_eCommand, tCmd.m_sCluster.cstr() );

	CSphString sError;
	// special path with wlocked index for truncate
	if ( tCmd.m_eCommand == ReplCmd_e::TRUNCATE )
	{
		RPL_TNX << "truncate-commit, table '" << tCmd.m_sIndex.cstr() << "'";
		WIdx_T<RtIndex_i*> pRt { pServed };
		if ( !IsStillServed ( tCmd.m_sIndex, pServed ) )
			return TlsMsg::Err ( "unknown table '%s' for replication, command %d, cluster '%s'", tCmd.m_sIndex.cstr(), (int)tCmd.m_eCommand, tCmd.m_sCluster.cstr() );
		return pRt->Truncate ( sError, RtIndex_i::TRUNCATE )
			|| TlsMsg::Err ( "%s", sError.cstr() );
	}

	assert ( tCmd.m_eCommand != ReplCmd_e::TRUNCATE );
	RPL_TNX << "commit, table '" << tCmd.m_sIndex.cstr() << "', uid " << ( tCmd.m_pStored ? tCmd.m_pStored->m_iQUID : int64_t(0) ) << ", queries " << tCmd.m_dDeleteQueries.GetLength() << ", tags " << tCmd.m_sDeleteTags.scstr();

	RIdx_T<RtIndex_i*> pIndex { pServed };
	if ( !tAcc.SetupDocstore ( *pIndex, sError ) )
	{
		sphWarning ( "%s, table '%s', command %d", sError.cstr(), tCmd.m_sIndex.cstr(), (int)tCmd.m_eCommand );
		return false;
	}

	// tAcc.m_dCmd and tCmd are invalidated after commit
	tAcc.m_tCmdReplicated = tCmd;

	bool bOk = pIndex->Commit ( nullptr, &tAcc );

	tAcc.m_tCmdReplicated.m_iTID = pIndex->m_iTID;

	return bOk;
}

static void AddSharedKeys ( const uint64_t uIndex, const VecTraits_T<DocID_t> & dDocids, ReplicateKeys_t & tKeys )
{
	assert ( dDocids.GetLength() );

	tKeys.AddKeys ( 1, true )[0] = uIndex;

	const auto & dKeys = tKeys.AddKeys ( dDocids.GetLength(), false );
	ARRAY_FOREACH ( i, dKeys )
	{
		DocID_t iDocid = dDocids[i];
		dKeys[i] = sphFNV64 ( iDocid, uIndex );
	}
}

static uint64_t GetUuidDocidKeyDomain ( uint64_t uIndex )
{
	static constexpr const char * UUID_KEY_NAMESPACE = "rt_uuid_public_id";
	static constexpr int UUID_KEY_NAMESPACE_LEN = sizeof ( "rt_uuid_public_id" ) - 1;
	return sphFNV64 ( UUID_KEY_NAMESPACE, UUID_KEY_NAMESPACE_LEN, uIndex );
}

static void AddUuidDocidKey ( uint64_t uUuidDomain, ByteBlob_t tUuid, ReplicateKeys_t & tKeys )
{
	tKeys.AddKey ( sphFNV64 ( tUuid.first, tUuid.second, uUuidDomain ), false );
}

static void AddUuidDocidKey ( uint64_t uUuidDomain, const CSphString & sUuid, ReplicateKeys_t & tKeys )
{
	tKeys.AddKey ( sphFNV64cont ( sUuid.cstr(), uUuidDomain ), false );
}

static void StoreCommandPqAdd ( const ReplicationCommand_t & tCmd, MemoryWriter_c & tWriter, const uint64_t uIndex, ReplicateKeys_t & tKeys )
{
	assert ( tCmd.m_pStored );
	SaveStoredQuery ( *tCmd.m_pStored, tWriter );

	// store index as shared key
	tKeys.AddKeys ( 1, true )[0] = uIndex;

	// store index and uid as exclusive key
	uint64_t uTableQuid = sphFNV64 ( &tCmd.m_pStored->m_iQUID, sizeof(tCmd.m_pStored->m_iQUID), uIndex );
	tKeys.AddKeys ( 1, false )[0] = uTableQuid;
}

static void StoreCommandPqDelete ( const ReplicationCommand_t & tCmd, MemoryWriter_c & tWriter, const uint64_t uIndex, ReplicateKeys_t & tKeys )
{
	assert ( tCmd.m_dDeleteQueries.GetLength() || !tCmd.m_sDeleteTags.IsEmpty() );
	SaveDeleteQuery ( tCmd.m_dDeleteQueries, tCmd.m_sDeleteTags.cstr(), tWriter );

	// if delete by only docids - table is the shared key and table with QUID is the exclusive key
	if ( tCmd.m_sDeleteTags.IsEmpty() && tCmd.m_dDeleteQueries.GetLength() )
	{
		AddSharedKeys ( uIndex, tCmd.m_dDeleteQueries, tKeys );

	} else
	{
		// otherwise the table is the exclusive key
		tKeys.AddKeys ( 1, false )[0] = uIndex;
	}
}

static void StoreCommandRtTnx ( const ReplicationCommand_t & tCmd, MemoryWriter_c & tWriter, const RtAccum_t & tAcc, const uint64_t uIndex, ReplicateKeys_t & tKeys )
{
	tAcc.SaveRtTrx ( tWriter );

	// table is the shared key and table with ID is the exclusive key
	if ( tAcc.m_dAccumKlist.GetLength() )
		AddSharedKeys ( uIndex, tAcc.m_dAccumKlist, tKeys );
	else
		tKeys.AddKey ( uIndex, true );

	if ( tCmd.m_eCommand!=ReplCmd_e::RT_TRX )
		return;

	assert ( !tAcc.m_uAccumDocs || tAcc.GetIndex() );
	const bool bAccumUuid = tAcc.m_uAccumDocs && sphHasUuidDocid ( tAcc.GetIndex()->GetInternalSchema() );

	if ( !bAccumUuid && tCmd.m_dUuidKeys.IsEmpty() )
		return;

	const uint64_t uUuidDomain = GetUuidDocidKeyDomain ( uIndex );
	if ( bAccumUuid )
		tAcc.ForEachUuidDocid ( [&tKeys, uUuidDomain] ( ByteBlob_t tUuid )
			{
				assert ( tUuid.first );
				assert ( tUuid.second>0 );
				assert ( sphIsNormalizedUuidDocid ( { (const char *)tUuid.first, tUuid.second } ) );
				AddUuidDocidKey ( uUuidDomain, tUuid, tKeys );
			} );

	for ( const CSphString & sUuid : tCmd.m_dUuidKeys )
		AddUuidDocidKey ( uUuidDomain, sUuid, tKeys );
}

static void StoreCommandUpdateApi ( const ReplicationCommand_t & tCmd, MemoryWriter_c & tWriter, const uint64_t uIndex, ReplicateKeys_t & tKeys )
{
	assert ( tCmd.m_pUpdateAPI );
	const CSphAttrUpdate * pUpd = tCmd.m_pUpdateAPI;

	SaveAttrUpdate ( *pUpd, tWriter );

	if ( pUpd->m_dDocids.IsEmpty() )
	{
		// the table is the exclusive key
		tKeys.AddKeys ( 1, false )[0] = uIndex;

	} else
	{
		// the table is the shared key and table with ID is the exclusive key
		AddSharedKeys ( uIndex, pUpd->m_dDocids, tKeys );
	}
}

static void StoreCommandUpdateCond ( const ReplicationCommand_t & tCmd, MemoryWriter_c & tWriter, const uint64_t uIndex, ReplicateKeys_t & tKeys )
{
	assert ( tCmd.m_pUpdateAPI );
	assert ( tCmd.m_pUpdateCond );
	const CSphAttrUpdate * pUpd = tCmd.m_pUpdateAPI;

	SaveAttrUpdate ( *pUpd, tWriter );
	SaveUpdate ( *tCmd.m_pUpdateCond, tWriter );

	const CSphQuery * pQuery = tCmd.m_pUpdateCond;
	const CSphFilterSettings * pFilter = nullptr;

	if ( pQuery && pQuery->m_sQuery.IsEmpty() && pQuery->m_dFilterTree.IsEmpty() && pQuery->m_dFilters.GetLength()==1 )
		pFilter = pQuery->m_dFilters.Begin();

	if ( pFilter && ( ( pFilter->m_bHasEqualMin || pFilter->m_bHasEqualMax ) && pFilter->m_eType==SPH_FILTER_VALUES && ( pFilter->m_sAttrName=="@id" || pFilter->m_sAttrName=="id" ) && !pFilter->m_bExclude ) )
	{
		// the table is the shared key and table with ID is the exclusive key
		const auto & dDocids = pFilter->GetValues();
		AddSharedKeys ( uIndex, dDocids, tKeys );

	} else if ( !pUpd->m_dDocids.IsEmpty() )
	{
		// the table is the shared key and table with ID is the exclusive key
		AddSharedKeys ( uIndex, pUpd->m_dDocids, tKeys );
	} else
	{
		// the table is the exclusive key
		tKeys.AddKeys ( 1, false )[0] = uIndex;
	}
}


// single point there all commands passed these might be replicated to cluster
static bool HandleRealCmdReplicate ( RtAccum_t & tAcc, CommitMonitor_c && tMonitor ) EXCLUDES ( g_tClustersLock )
{
	TRACE_CONN ( "conn", "HandleCmdReplicate" );

	// FIXME!!! for now only PQ add and PQ delete multiple commands supported
	const ReplicationCommand_t & tCmdCluster = *tAcc.m_dCmd[0];

	auto pCluster = ClusterByName ( tCmdCluster.m_sCluster, nullptr );
	if ( !pCluster )
	{
		if ( g_bReplicationStarted )
			return TlsMsg::Err ( "unknown cluster '%s'", tCmdCluster.m_sCluster.cstr() );

		return TlsMsg::Err ( "cluster '%s' can not replicate: %s", tCmdCluster.m_sCluster.cstr(), g_sReplicationStartError.cstr() );
	}

	if ( pCluster->IsExiting() )
		return TlsMsg::Err ( "cluster '%s' is exiting", tCmdCluster.m_sCluster.cstr() );

	if ( !pCluster->IsHealthy() )
		return false;

	if ( tCmdCluster.m_eCommand==ReplCmd_e::TRUNCATE && tCmdCluster.m_tReconfigure )
		return TlsMsg::Err ( "RECONFIGURE is not supported for a cluster table" );

	if ( tCmdCluster.m_bCheckIndex )
	{
		if ( tCmdCluster.m_eCommand==ReplCmd_e::CLUSTER_ALTER_ADD || tCmdCluster.m_eCommand==ReplCmd_e::CLUSTER_ALTER_DROP )
		{
			StrVec_t dIndexes = SplitIndexes ( tCmdCluster.m_sIndex );
			if ( !CheckClusterIndexes ( dIndexes, pCluster ) )
				return false;
		} else if ( !CheckClusterIndex ( tCmdCluster.m_sIndex, pCluster ) )
			return false;
	}

	bool bUpdate = ( tCmdCluster.m_eCommand==ReplCmd_e::UPDATE_API
		|| tCmdCluster.m_eCommand==ReplCmd_e::UPDATE_QL
		|| tCmdCluster.m_eCommand==ReplCmd_e::UPDATE_JSON );
	if ( bUpdate && !ValidateUpdate ( tCmdCluster ) )
		return false;

	assert ( pCluster->m_pProvider );
	bool bTOI = false;

	// replicator check CRC of data - no need to check that at our side
	CSphVector<BYTE> dBufQueries;
	ReplicateKeys_t tKeys;

	BEGIN_CONN ( "conn", "HandleCmdReplicate.serialize", "commands", tAcc.m_dCmd.GetLength() );
	for ( auto& pCmd : tAcc.m_dCmd )
	{
		const ReplicationCommand_t & tCmd = *pCmd;
		uint64_t uIndex = sphFNV64 ( tCmdCluster.m_sIndex.cstr() );

		MemoryWriter_c tWriter ( dBufQueries );
		SaveCmdHeader ( tCmd, tWriter );

		auto iLenPos = dBufQueries.GetLength();
		dBufQueries.AddN ( sizeof(DWORD) );
		int iLenOff = dBufQueries.GetLength();

		switch ( tCmd.m_eCommand )
		{
		case ReplCmd_e::PQUERY_ADD:
			StoreCommandPqAdd ( tCmd, tWriter, uIndex, tKeys );
			break;

		case ReplCmd_e::PQUERY_DELETE:
			StoreCommandPqDelete ( tCmd, tWriter, uIndex, tKeys );
			break;

		case ReplCmd_e::TRUNCATE:
			// FIXME!!! add reconfigure option here
			tKeys.AddKeys ( 1, false )[0] = uIndex;
			break;

		case ReplCmd_e::CLUSTER_ALTER_ADD:
		case ReplCmd_e::CLUSTER_ALTER_DROP:
			bTOI = true;
			tKeys.AddKeys ( 1, false )[0] = uIndex;
			break;

		case ReplCmd_e::CLUSTER_ALTER_UPDATE_USER:
			bTOI = true;
			tKeys.AddKeys ( 1, false )[0] = sphFNV64 ( tCmdCluster.m_sCluster.cstr() );
			break;

		case ReplCmd_e::SHARD_PREPARE:
		case ReplCmd_e::SHARD_ACTIVATE:
		case ReplCmd_e::SHARD_CANCEL:
		case ReplCmd_e::SHARD_DROP:
			bTOI = true;
			tKeys.AddKeys ( 1, false )[0] = uIndex;
			tWriter.PutBytes ( tCmd.m_dShardChange.Begin(), tCmd.m_dShardChange.GetLength() );
			break;

		case ReplCmd_e::BULK_IMPORT_ATTACH:
			bTOI = true;
			tKeys.AddKeys ( 1, false )[0] = uIndex;
			tWriter.PutUint64 ( tCmd.m_uBulkChunkId );
			break;

		case ReplCmd_e::RT_TRX:
		case ReplCmd_e::AUTH_ADD:
		case ReplCmd_e::AUTH_DELETE:
			StoreCommandRtTnx ( tCmd, tWriter, tAcc, uIndex, tKeys );
			break;

		case ReplCmd_e::UPDATE_API:
			StoreCommandUpdateApi ( tCmd, tWriter, uIndex, tKeys );
			break;

		case ReplCmd_e::UPDATE_QL:
		case ReplCmd_e::UPDATE_JSON:
			StoreCommandUpdateCond ( tCmd, tWriter, uIndex, tKeys );
			break;

		default:
			return TlsMsg::Err ( "unknown command '%d'", (int)tCmd.m_eCommand );
		}

		// store request length
		sphUnalignedWrite ( &dBufQueries[iLenPos], dBufQueries.GetLength() - iLenOff );
	}
	END_CONN ( "conn" );

	auto pWriteSet = pCluster->m_pProvider->MakeWriteSet();

	BEGIN_CONN ( "conn", "HandleCmdReplicate.cluster_lock" );
	Threads::ScopedCoroMutex_t tClusterLock { pCluster->m_tReplicationMutex };
	END_CONN ( "conn" );

	g_tCommittingWrites.ModifyValue ( [] ( int & iWrites ) { ++iWrites; } );
	AT_SCOPE_EXIT ( [] { g_tCommittingWrites.ModifyValueAndNotifyAll ( [] ( int & iWrites ) { --iWrites; } ); } );
	// nothing is sent yet, so the write can still be refused
	if ( sphInterrupted() )
		return TlsMsg::Err ( "cluster '%s': daemon is shutting down", pCluster->m_sName.cstr() );

	tAcc.CleanReplicated();
	bool bReplicated = false;
	if ( bTOI )
	{
		bReplicated = ReplicateTOI ( *pCluster, tKeys, dBufQueries, *pWriteSet, std::move ( tMonitor ), *tAcc.m_dCmd[0] );
	} else
	{
		const AttrUpdateSharedPtr_t pUpdate = tAcc.m_dCmd[0]->m_pUpdateAPI; // the commit drops the command
		const CSphString sTable = tAcc.m_dCmd[0]->m_sIndex;
		bReplicated = Replicate ( *pCluster, sTable, tKeys, dBufQueries, *pWriteSet, std::move ( tMonitor ), pUpdate, bUpdate, tAcc.IsReplace () );
	}
	if ( bReplicated )
		pCluster->OnSeqnoCommited ( tAcc.m_tCmdReplicated, pWriteSet->LastSeqno() );

	return bReplicated;
}


static bool PrepareAccForSave ( RtAccum_t & tAcc )
{
	if ( !tAcc.GetIndex() || !tAcc.IsRtTrxCommand() || !tAcc.m_uAccumDocs )
		return true;

	cServedIndexRefPtr_c pServed = GetServed ( tAcc.GetIndexName() );
	if ( !ServedDesc_t::IsMutable ( pServed ) )
	{
		TlsMsg::Err ( "can not finish transaction, table changed '%s'", tAcc.GetIndexName().cstr() );
		tAcc.Cleanup();
		return false;
	}

	RIdx_T<RtIndex_i*> pLockedIndex ( pServed );
	if ( !pLockedIndex || pLockedIndex->GetIndexId()!=tAcc.GetIndexId() )
	{
		TlsMsg::Err ( "can not finish transaction, table changed '%s'", tAcc.GetIndexName().cstr() );
		tAcc.Cleanup();
		return false;
	}

	CSphString sError;
	return ( pLockedIndex->PreCommit ( &tAcc, sError ) || TlsMsg::Err ( "%s", sError.cstr() ) );
}


// single point there all commands passed these might be replicated, even if no cluster
static bool HandleCmdReplicateImpl ( RtAccum_t & tAcc, int * pDeletedCount, CSphString * pWarning, int * pUpdated ) EXCLUDES ( g_tClustersLock )
{
	TRACE_CORO ( "sph", "HandleCmdReplicateImpl" );

	if ( !PrepareAccForSave ( tAcc ) )
		return false;

	CommitMonitor_c tMonitor ( tAcc, pDeletedCount, pWarning, pUpdated );

	// with cluster path
	if ( tAcc.IsClusterCommand () )
		return HandleRealCmdReplicate ( tAcc, std::move ( tMonitor ) );

	// every local write of a table passes here: inserts, deletes, updates, truncate, and the batches of the shards
	if ( !tAcc.m_dCmd.IsEmpty() && !CheckShardCopyWritable ( tAcc.m_dCmd[0]->m_sIndex ) )
	{
		if ( pUpdated )
			*pUpdated = -1; // some callers of an update look at the count only
		return false;
	}

	if ( tAcc.IsUpdateCommand () )
		return tMonitor.UpdateTOI ();
	return tMonitor.Commit ();
}

bool HandleCmdReplicate ( RtAccum_t & tAcc )
{
	return HandleCmdReplicateImpl ( tAcc, nullptr, nullptr, nullptr );
}

bool HandleCmdReplicateDelete ( RtAccum_t & tAcc, int & iDeletedCount )
{
	return HandleCmdReplicateImpl ( tAcc, &iDeletedCount, nullptr, nullptr );
}

bool HandleCmdReplicateUpdate ( RtAccum_t & tAcc, CSphString & sWarning, int & iUpdated )
{
	return HandleCmdReplicateImpl ( tAcc, nullptr, &sWarning, &iUpdated );
}

// an applied command whose replay needs table files: a node that missed it can not catch up by IST; the caller holds the
// write lock of the table list and saves the config
static void SetFilesSeqNo ( ReplicationCluster_t & tCluster, int64_t iSeqNo )
{
	assert ( iSeqNo>0 );
	// also on a node that lacks rows: other nodes compare their number with this one
	tCluster.m_iFilesSeqNo = iSeqNo;
}

// a node which lacks what the other nodes have: it joins by SST next time and donates to nobody until then.
// On the only node of a cluster nobody else has the failed write, but a node which comes back can still get it by IST:
// there the files seqno moves to the write, so that node copies the tables of this one
void MarkClusterLacksRows ( const CSphString & sCluster, const char * szWhat, int64_t iSeqNo )
{
	auto pCluster = ClusterByName ( sCluster );
	if ( !pCluster )
	{
		sphWarning ( "cluster '%s': %s", sCluster.cstr(), szWhat );
		return;
	}

	const bool bOnlyNode = pCluster->m_iPrimarySize==1;
	sphWarning ( "cluster '%s': %s; %s", sCluster.cstr(), szWhat,
		bOnlyNode ? "nodes which join later will copy the tables of this node" : "this node will copy the tables of the cluster at its next join" );

	pCluster->WithWlockedIndexes ( [&] ( auto &, auto & )
	{
		if ( bOnlyNode )
			SetFilesSeqNo ( *pCluster, iSeqNo );
		else
			pCluster->m_bLacksRows = true;
	});
	// not into TlsMsg, which holds the error of the failed command
	CSphString sError;
	if ( !SaveConfigInt ( sError ) )
		sphWarning ( "cluster '%s': failed to save that a write is missing: %s", sCluster.cstr(), sError.cstr() );
}

bool SetIndexesClusterTOI ( const ReplicationCommand_t * pCmd )
{
	assert ( pCmd );
	const ReplicationCommand_t& tCmd = *pCmd;
	assert ( tCmd.m_eCommand==ReplCmd_e::CLUSTER_ALTER_DROP || tCmd.m_eCommand==ReplCmd_e::CLUSTER_ALTER_ADD );
	auto pCluster = ClusterByName ( tCmd.m_sCluster );
	if ( !pCluster )
		return false;

	StrVec_t dIndexes = SplitIndexes ( tCmd.m_sIndex );

	sphLogDebugRpl ( "SetIndexesClusterTOI '%s' for cluster '%s': indexes '%s' > '%s'", ( tCmd.m_eCommand==ReplCmd_e::CLUSTER_ALTER_ADD ? "add" : "drop" ), pCluster->m_sName.cstr(), tCmd.m_sIndex.cstr(), Vec2Str ( pCluster->GetIndexes() ).cstr() );

	if ( tCmd.m_bCheckIndex && !CheckClusterIndexes ( dIndexes, pCluster ) )
		return false;

	if ( tCmd.m_eCommand==ReplCmd_e::CLUSTER_ALTER_ADD )
	{
		if ( !AssignClusterToIndexes ( dIndexes, tCmd.m_sCluster ) )
			return false;

		// the save of the config has both, or neither
		StampShardCopies ( dIndexes, true );
		pCluster->WithWlockedIndexes ( [&] ( auto & hIndexes, auto & hIndexesLoaded )
		{
			for ( const CSphString & sIndex : dIndexes )
			{
				hIndexes.Add ( sIndex );
				hIndexesLoaded.Delete ( sIndex );
			}
			SetFilesSeqNo ( *pCluster, tCmd.m_iOrderSeqNo );
		});

	} else
	{
		// before they leave the cluster: the save of the config has both, or neither
		StampShardCopies ( dIndexes, false );
		if ( !AssignClusterToIndexes ( dIndexes, "" ) )
			return false;

		pCluster->WithWlockedIndexes ( [&] ( auto & hIndexes, auto & hIndexesLoaded )
		{
			for ( const CSphString & sIndex : dIndexes )
				hIndexes.Delete ( sIndex );
			SetFilesSeqNo ( *pCluster, tCmd.m_iOrderSeqNo );
		});
	}

	TLS_MSG_STRING ( sError );
	bool bSaved = SaveConfigInt ( sError );
	// only once the config has the change: until then the mark lets a node which was stopped take the table again. A mark
	// which a kill left on a member goes with ALTER CLUSTER DROP too, after which the table would count as left
	if ( bSaved )
		MarkShardTablesLeft ( "", dIndexes, false );

	int64_t iFilesSeqNo = pCluster->WithRlockedIndexes ( [&pCluster] ( const auto & ) { return pCluster->m_iFilesSeqNo; } );
	sphLogDebugRpl ( "SetIndexesClusterTOI finished '%s' for cluster '%s': command seqno " INT64_FMT ", files seqno " INT64_FMT ", indexes '%s' > '%s', error: %s", ( tCmd.m_eCommand==ReplCmd_e::CLUSTER_ALTER_ADD ? "add" : "drop" ), pCluster->m_sName.cstr(), tCmd.m_iOrderSeqNo, iFilesSeqNo, tCmd.m_sIndex.cstr(), Vec2Str ( pCluster->GetIndexes() ).cstr(), sError.scstr() );

	return bSaved;
}

// The bulk_import attach command, the same on every node. A table out of the cluster is skipped everywhere; a local
// failure marks this node and leaves files seqno 0 on it, so it joins by SST next time. The only node of a cluster
// keeps the command's seqno instead: there the nodes which join later copy its tables.
bool AttachBulkChunkTOI ( const ReplicationCommand_t & tCmd )
{
	assert ( tCmd.m_eCommand==ReplCmd_e::BULK_IMPORT_ATTACH );
	BulkChunkAttach_t tLocal;
	BulkChunkAttach_t & tResult = tCmd.m_pBulkChunkAttach ? *tCmd.m_pBulkChunkAttach : tLocal;
	const int64_t tmStart = sphMicroTimer();

	auto pCluster = ClusterByName ( tCmd.m_sCluster );
	if ( !pCluster )
	{
		tResult.m_eResult = BulkChunkAttach_e::FAILED;
		tResult.m_sError = TlsMsg::szError();
		return false;
	}

	bool bInCluster = pCluster->WithRlockedIndexes ( [&tCmd] ( const auto & hIndexes ) { return hIndexes[tCmd.m_sIndex]; } );
	if ( !bInCluster )
	{
		DropBulkChunk ( tCmd.m_sCluster, tCmd.m_sIndex, tCmd.m_uBulkChunkId );
		tResult.m_eResult = BulkChunkAttach_e::SKIPPED;
		sphLogDebugRpl ( "bulk_import chunk " UINT64_FMT " of table '%s': skipped, the table is not in cluster '%s'", tCmd.m_uBulkChunkId, tCmd.m_sIndex.cstr(), tCmd.m_sCluster.cstr() );
		return true;
	}

	CSphString sError;
	if ( !AttachBulkChunk ( tCmd.m_sCluster, tCmd.m_sIndex, tCmd.m_uBulkChunkId, sError ) )
	{
		CSphString sWhat;
		sWhat.SetSprintf ( "bulk_import chunk " UINT64_FMT " of table '%s' was not attached on this node (%s)", tCmd.m_uBulkChunkId, tCmd.m_sIndex.cstr(), sError.cstr() );
		// older daemons know only the files seqno
		if ( auto pFailed = ClusterByName ( tCmd.m_sCluster ) )
			pFailed->WithWlockedIndexes ( [&pFailed] ( auto &, auto & ) { pFailed->m_iFilesSeqNo = 0; } );
		MarkClusterLacksRows ( tCmd.m_sCluster, sWhat.cstr(), tCmd.m_iOrderSeqNo );
		tResult.m_eResult = BulkChunkAttach_e::FAILED;
		tResult.m_sError = sError;
		return TlsMsg::Err ( "%s", sError.cstr() );
	}

	// a failed save keeps the previous value in the config, a restart then goes by SST as well
	pCluster->WithWlockedIndexes ( [&] ( auto &, auto & ) { SetFilesSeqNo ( *pCluster, tCmd.m_iOrderSeqNo ); } );
	if ( !SaveConfigInt ( sError ) )
		sphWarning ( "cluster '%s': failed to save files seqno " INT64_FMT ": %s", tCmd.m_sCluster.cstr(), tCmd.m_iOrderSeqNo, sError.cstr() );

	tResult.m_eResult = BulkChunkAttach_e::ATTACHED;
	int64_t iFilesSeqNo = pCluster->WithRlockedIndexes ( [&pCluster] ( const auto & ) { return pCluster->m_iFilesSeqNo; } );
	sphLogDebugRpl ( "bulk_import chunk " UINT64_FMT " of table '%s': attached in %.3f sec, command seqno " INT64_FMT ", files seqno " INT64_FMT, tCmd.m_uBulkChunkId, tCmd.m_sIndex.cstr(), ( sphMicroTimer()-tmStart ) / 1000000.0f, tCmd.m_iOrderSeqNo, iFilesSeqNo );
	return true;
}

bool SetClusterUserTOI ( const ReplicationCommand_t * pCmd )
{
	assert ( pCmd );
	assert ( pCmd->m_eCommand==ReplCmd_e::CLUSTER_ALTER_UPDATE_USER );

	auto pCluster = ClusterByName ( pCmd->m_sCluster );
	if ( !pCluster )
		return false;

	const CSphString & sNewUser = pCmd->m_sIndex;
	if ( sNewUser.IsEmpty() )
		return TlsMsg::Err ( "invalid cluster user in UPDATE statement" );

	if ( IsAuthEnabled() )
	{
		CSphString sPermError;
		if ( !CheckPerms ( sNewUser, AuthAction_e::REPLICATION, pCmd->m_sCluster, true, sPermError ) )
			return TlsMsg::Err ( "%s", sPermError.cstr() );
	}

	CSphString sOldUser;
	if ( !pCluster->SetUserSnapshotIfChanged ( sNewUser, sOldUser ) )
		return true;

	TLS_MSG_STRING ( sError );
	bool bSaved = SaveConfigInt ( sError );
	if ( !bSaved )
		pCluster->RollbackUserSnapshot ( sNewUser, sOldUser );

	return ( bSaved || TlsMsg::Err ( "%s", sError.cstr() ) );
}

static bool ValidateUpdate ( const ReplicationCommand_t & tCmd )
{
	cServedIndexRefPtr_c pServed = GetServed ( tCmd.m_sIndex );
	if ( !pServed )
		return TlsMsg::Err ( "requires an existing table, %s", tCmd.m_sIndex.cstr() );

	const ISphSchema& tSchema = RIdx_c ( pServed )->GetMatchSchema();

	assert ( tCmd.m_pUpdateAPI );
	CSphString sError;
	CSphString sWarning;
	if ( !Update_CheckAttributes ( *tCmd.m_pUpdateAPI, tSchema, sError, sWarning ) )
		return TlsMsg::Err ( sError );

	assert ( sWarning.IsEmpty() ); // FIXME!!! should be validated on donor
	return true;
}

// load indexes received from another node or existed already into daemon
static bool ReplicatedIndexes ( const VecTraits_T<CSphString> & dIndexes, const CSphString & sCluster, int64_t iFilesSeqNo ) EXCLUDES ( g_tClustersLock )
{
	assert ( ReplicationEnabled() );

	if ( !dIndexes.all_of ( [] ( const CSphString & sIndex ) { return CheckIndexExists ( sIndex ); } ) )
		return false;

	auto pCluster = ClusterByName( sCluster );
	if ( !pCluster )
		return false;

	sphLogDebugRpl ( "ReplicatedIndexes '%s': current files seqno " INT64_FMT ", current indexes '%s' -> received files seqno " INT64_FMT ", indexes '%s'", sCluster.cstr(), pCluster->m_iFilesSeqNo, Vec2Str ( pCluster->GetIndexes() ).cstr(), iFilesSeqNo, Vec2Str ( dIndexes ).cstr() );

	if ( !CanReplaceIndexes ( sCluster, dIndexes ) )
		return false;

	sph::StringSet hIndexes ( dIndexes );

	StrVec_t hCurrentIndexes ( pCluster->GetIndexes() );
	StrVec_t dStaleIndexes;
	for ( const auto & sIndex : hCurrentIndexes )
		if ( !hIndexes[sIndex] )
			dStaleIndexes.Add ( sIndex );

	MarkShardTablesLeft ( sCluster, dStaleIndexes, false );
	bool bOk = AssignClusterToIndexes ( dStaleIndexes, "" );
	bOk &= AssignClusterToIndexes ( dIndexes, sCluster );

	// need to enable back local index write
	for ( const CSphString & sIndex : dIndexes )
		bOk &= EnableIndexWrite ( sIndex );

	if ( !bOk )
		return false;

	pCluster->WithWlockedIndexes([&] ( auto & hIndexes, auto & hIndexesLoaded )
	{
		hIndexes.Reset();
		hIndexesLoaded.Reset();
		dIndexes.for_each ( [&hIndexes] ( const auto & sIndex )
		{
			hIndexes.Add ( sIndex );
		});

		pCluster->m_iFilesSeqNo = iFilesSeqNo;
		pCluster->m_bLacksRows = false;
	});

	TLS_MSG_STRING ( sError );
	if ( !SaveConfigInt ( sError ) )
		return false;

	// the tables which were received keep their mark until the config has them in the cluster
	MarkShardTablesLeft ( "", dIndexes, false );
	return true;
}

bool CanReplaceIndex ( const CSphString & sCluster, const CSphString & sIndex ) EXCLUDES ( g_tClustersLock )
{
	{
		cServedIndexRefPtr_c pServed = GetServed ( sIndex );
		if ( ServedDesc_t::IsMutable ( pServed ) && !pServed->m_sCluster.IsEmpty() && pServed->m_sCluster!=sCluster )
			return TlsMsg::Err ( "table '%s' is already a part of cluster '%s'", sIndex.cstr(), pServed->m_sCluster.cstr() );
	}

	{
		cDistributedIndexRefPtr_t pDist = GetDistr ( sIndex );
		if ( pDist && !pDist->m_sCluster.IsEmpty() && pDist->m_sCluster!=sCluster )
			return TlsMsg::Err ( "table '%s' is already a part of cluster '%s'", sIndex.cstr(), pDist->m_sCluster.cstr() );
	}

	StrVec_t dIndexes;
	dIndexes.Add ( sIndex );
	return CanReplaceIndexes ( sCluster, dIndexes );
}

bool CanReplaceIndexes ( const CSphString & sCluster, const VecTraits_T<CSphString> & dIndexes ) EXCLUDES ( g_tClustersLock )
{
	CSphVector<ReplicationClusterRefPtr_c> dOtherClusters;
	{
		Threads::SccRL_t rLock ( g_tClustersLock );
		if ( !g_hClusters.Exists ( sCluster ) )
			return TlsMsg::Err ( "unknown cluster '%s'", sCluster.cstr() );

		dOtherClusters.Reserve ( g_hClusters.GetLength() );
		for ( const auto & tCluster : g_hClusters )
		{
			if ( tCluster.first==sCluster )
				continue;

			dOtherClusters.Add ( tCluster.second );
		}
	}

	for ( const auto & pCluster : dOtherClusters )
	{
		const CSphString & sClusterName = pCluster->m_sName;
		bool bCanReplace = pCluster->WithRlockedAllIndexes ( [&dIndexes,&sClusterName] ( const auto & hOrigIndexes, const auto & hOrigIndexesLoaded )
		{
			for ( const auto & sIndex : dIndexes )
			{
				if ( hOrigIndexes[sIndex] || hOrigIndexesLoaded[sIndex] )
					return TlsMsg::Err ( "table '%s' is already a part of cluster '%s'", sIndex.cstr(), sClusterName.cstr() );
			}

			return true;
		});
		if ( !bCanReplace )
			return false;
	}

	return true;
}

// validate clusters paths
static bool ClusterCheckPath ( const CSphString& sPath, const char* szCluster, bool bNeedWrite = false ) EXCLUDES ( g_tClustersLock )
{
	if ( !ReplicationEnabled() )
		return TlsMsg::Err ( "data_dir option is missing in config or no replication listener is set, replication is disabled" );

	auto sFullPath = GetDatadirPath ( sPath );
	CSphString sError;
	if ( !CheckPath ( sFullPath, bNeedWrite, sError ) )
		return TlsMsg::Err ( "cluster '%s', %s", szCluster, sError.cstr() );

	Threads::SccRL_t tClusterRLock ( g_tClustersLock );
	for ( const auto& tCluster : g_hClusters )
	{
		if ( sPath == tCluster.second->m_sPath )
			return TlsMsg::Err ( "duplicate paths, cluster '%s' has the same path as '%s'", szCluster, tCluster.second->m_sName.cstr() );
	}
	return true;
}

static ReplicationCluster_t* MakeClusterOffline ( ClusterDesc_t tDesc )
{
	auto tPort = PortRange::AcquirePort();
	if ( !tPort.IsValid() )
	{
		TlsMsg::Err ( "cluster '%s', no replication ports available, add replication listener", tDesc.m_sName.cstr() );
		return nullptr;
	}

	CSphRefcountedPtr<ReplicationCluster_t> pCluster ( new ReplicationCluster_t ( std::move ( tDesc ) ) );
	pCluster->m_tPort = std::move ( tPort );
	pCluster->m_iListenPort = int ( pCluster->m_tPort );

	return pCluster.Leak();
}

static void ForceSst ( ReplicationCluster_t & tCluster );
static bool CheckForceSst ( const ReplicationCluster_t & tCluster, int64_t iRemoteFilesSeqNo );

// the last write which is saved for a cluster which does not run, seqno -1 when not known; and whether Galera saw this node
// leave it last
static Wsrep::GlobalTid_t ReadSavedPosition ( const ReplicationCluster_t & tCluster, bool & bLastToLeave )
{
	Wsrep::GlobalTid_t tPosition;
	ReadGrastate ( GetDatadirPath ( tCluster.m_sPath ), tPosition, bLastToLeave );
	// the binlog has the last write also after a crash, when grastate.dat does not. A node which waits for a state holds
	// the position of the group there, which is not its own
	return tCluster.m_tGtid.m_iSeqNo>=0 && !tCluster.m_bAwaitsState ? tCluster.m_tGtid : tPosition;
}


// of the node itself: the one of the last view is zero when that view is not primary
static Wsrep::UUID_t GetStateUuid ( Wsrep::Provider_i & tProvider )
{
	Wsrep::UUID_t tUuid {};
	VisitStatsVar ( tProvider, "local_state_uuid", [&tUuid] ( const Wsrep::StatsVars_t & tVar ) { tUuid = Wsrep::Str2Uuid ( tVar.m_tValue.szString ); } );
	return tUuid;
}


static Wsrep::GlobalTid_t GetClusterPosition ( const ReplicationCluster_t & tCluster )
{
	if ( tCluster.m_pProvider )
		return { GetStateUuid ( *tCluster.m_pProvider ), GetLastCommitted ( *tCluster.m_pProvider ) };

	bool bLastToLeave = false;
	return ReadSavedPosition ( tCluster, bLastToLeave );
}

static bool PrepareNodesAndInitCluster ( ReplicationCluster_t & tCluster, BOOTSTRAP_E eBootStrap, PrepareMode_e ePrepareMode, bool bKeepClusterNodes = false )
{
	sphLogDebugRpl ( "PrepareNodesAndInitCluster '%s', bootstrap %d, mode %d, nodes: %d", tCluster.m_sName.cstr(), (int)eBootStrap, (int)ePrepareMode, tCluster.m_dClusterNodes.GetLength() );

	if ( tCluster.m_dClusterNodes.IsEmpty() && eBootStrap!=BOOTSTRAP_E::YES )
	{
		sphWarning ( "no nodes found, created new cluster '%s'", tCluster.m_sName.cstr() );
		eBootStrap = BOOTSTRAP_E::YES;
	}

	StrVec_t dNodes;
	if ( eBootStrap == BOOTSTRAP_E::NO )
	{
		if ( ePrepareMode==PrepareMode_e::STARTUP )
		{
			CSphString sRemoteUser = tCluster.GetUserSnapshot(); // kept when no remote node is listed
			int64_t iRemoteFilesSeqNo = FILES_SEQNO_UNKNOWN; // stays when no other node is listed
			if ( !CheckRemotesVersions ( tCluster, sRemoteUser, &iRemoteFilesSeqNo ) )
				return false;
			tCluster.SetUserSnapshot ( sRemoteUser );

			bool bForceSst = CheckForceSst ( tCluster, iRemoteFilesSeqNo );
			sphLogDebugRpl ( "startup SST guard for '%s': local files seqno " INT64_FMT ", remote files seqno " INT64_FMT ", force sst %d", tCluster.m_sName.cstr(), tCluster.m_iFilesSeqNo, iRemoteFilesSeqNo, (int)bForceSst );

			if ( bForceSst )
				ForceSst ( tCluster );
		}

		dNodes = GetNodeListFromRemotes ( tCluster );
		if ( dNodes.IsEmpty() )
			return false;

		// the donor connects to this node for the state transfer; fail here, before Galera starts, if a node cannot
		if ( !CheckRemotesReachThisNode ( tCluster, dNodes ) )
			return false;
	}

	if ( !tCluster.Init () )
		return false;

	// the first node of a cluster: its data is the cluster's data from now on
	// in memory only: the caller may hold the lock which saving the config takes
	if ( eBootStrap==BOOTSTRAP_E::YES )
		tCluster.WithWlockedIndexes ( [&tCluster] ( auto &, auto & ) { tCluster.m_bLacksRows = false; } );

	tCluster.SetViewNodes ( std::move ( dNodes ) );
	if ( !bKeepClusterNodes )
		tCluster.m_dClusterNodes = tCluster.FilterViewNodesByProto ( Proto_e::SPHINX, false ); // no DNS: one name that does not resolve must not empty the list
	return true;
}

static ReplicationCluster_t* MakeCluster ( ClusterDesc_t tDesc, BOOTSTRAP_E eBootStrap, PrepareMode_e ePrepareMode )
{
	CSphRefcountedPtr<ReplicationCluster_t> pCluster ( MakeClusterOffline ( std::move ( tDesc ) ) );
	if ( !pCluster )
		return nullptr;

	if ( !PrepareNodesAndInitCluster ( *pCluster, eBootStrap, ePrepareMode ) )
		return nullptr;
	return pCluster.Leak();
}

// ReplicationServiceShutdown() ends the clusters which are in the list when it takes it, and nobody ends a receiver
// which starts later. The daemon is marked as stopping before that, so under the lock of the list one of the two is true:
// the daemon is not marked and the cluster will be in the list which is taken, or it is marked and no receiver starts
static bool StartReceiverUnlessShutdown ( ReplicationCluster_t & tCluster ) REQUIRES ( g_tClustersLock )
{
	if ( sphInterrupted() )
	{
		tCluster.DisconnectAndForgetProvider();
		return TlsMsg::Err ( "daemon shutdown" );
	}

	tCluster.StartListen();
	return true;
}

static bool AddAndStartCluster ( ReplicationClusterRefPtr_c pCluster )
{
	{
		Threads::SccWL_t tLock ( g_tClustersLock );
		if ( !sphInterrupted() )
			return g_hClusters.Add ( pCluster, pCluster->m_sName ) && StartReceiverUnlessShutdown ( *pCluster );
	}

	// it is in no list, so only this thread can end it
	pCluster->DisconnectAndForgetProvider();
	return TlsMsg::Err ( "daemon shutdown" );
}

static bool ClusterDescOk ( const ClusterDesc_t& tDesc, bool bForce ) noexcept
{
	if ( tDesc.m_dClusterNodes.IsEmpty() )
		sphWarning ( "no nodes found, create new cluster '%s'", tDesc.m_sName.cstr() );

	if ( IsAuthEnabled() )
	{
		if ( tDesc.m_sUser.IsEmpty() )
		{
			sphWarning ( "Cluster %s: missing effective replication user, skipped", tDesc.m_sName.cstr() );
			return false;
		}

		CSphString sPermError;
		if ( !CheckPerms ( tDesc.m_sUser, AuthAction_e::REPLICATION, tDesc.m_sName, true, sPermError ) )
		{
			sphWarning ( "Cluster %s: invalid effective replication user '%s', %s, skipped", tDesc.m_sName.cstr(), tDesc.m_sUser.cstr(), sPermError.cstr() );
			return false;
		}
	}

	// check cluster path is unique
	if ( !ClusterCheckPath ( tDesc.m_sPath, tDesc.m_sName.cstr() ) )
	{
		sphWarning ( "Cluster %s: %s, skipped", tDesc.m_sName.cstr(), TlsMsg::szError() );
		return false;
	}

	if ( !bForce )
		return true;

	auto sDataDirPath = GetDatadirPath ( tDesc.m_sPath );
	if ( !NewClusterForce ( sDataDirPath ) || !CheckClusterNew ( sDataDirPath ) )
	{
		sphWarning ( "Cluster %s: %s, skipped", tDesc.m_sName.cstr(), TlsMsg::szError() );
		return false;
	}

	return true;
}

static void PreserveFailedCluster ( std::pair<CSphString, CSphRefcountedPtr<ReplicationCluster_t>>& tCluster, int & iFailedClusters )
{
	CSphString sError = TlsMsg::szError();
	if ( sError.IsEmpty() )
		sError.SetSprintf ( "cluster '%s' failed to start", tCluster.first.cstr() );

	sphWarning ( "%s", sError.cstr() );
	auto & pCluster = tCluster.second;
	pCluster->ResetProviderAfterStartupFailure();
	pCluster->SetState ( ClusterState_e::CLOSED );
	{
		ScopedMutex_t tErrorLock ( pCluster->m_tErrorLock );
		if ( pCluster->m_sError.GetLength()>1024 )
			pCluster->m_sError.Rewind();
		pCluster->m_sError += sError.cstr();
	}
	++iFailedClusters;
}

struct ClusterStartupMode_t
{
	BOOTSTRAP_E m_eBootStrap = BOOTSTRAP_E::NO;
	bool m_bKeepClusterNodes = false;
};

static bool PrepareClusterStartupMode ( ReplicationCluster_t & tCluster, RplBootstrap_e eBs, ClusterStartupMode_t & tMode )
{
	tMode.m_eBootStrap = ( eBs==RplBootstrap_e::OFF ? BOOTSTRAP_E::NO : BOOTSTRAP_E::YES );
	tMode.m_bKeepClusterNodes = false;

	if ( eBs==RplBootstrap_e::OFF && tCluster.m_bSelfBootstrapOnStartup && tCluster.m_dClusterNodes.GetLength()==1 )
	{
		auto sDataDirPath = GetDatadirPath ( tCluster.m_sPath );
		if ( !CheckClusterNew ( sDataDirPath ) )
		{
			CSphString sSafeBootstrapError = TlsMsg::szError();
			TlsMsg::Err ( "self-bootstrap startup rejected: %s", sSafeBootstrapError.cstr() );
			return false;
		}

		tMode.m_eBootStrap = BOOTSTRAP_E::YES;
		tMode.m_bKeepClusterNodes = true;
		sphLogDebugRpl ( "cluster '%s' has self-bootstrap startup flag set, bootstrapping local cluster on normal startup", tCluster.m_sName.cstr() );
		return true;
	}

	// A bootstrap node starts alone: no remote donor for version, user and auth checks.
	// It keeps the stored nodes: nodes that start after it get the node list from it.
	if ( eBs!=RplBootstrap_e::OFF )
	{
		tMode.m_bKeepClusterNodes = true;
		return true;
	}

	// keep the stored user when no remote node is listed
	CSphString sRemoteUser = tCluster.GetUserSnapshot();
	if ( !CheckRemotesVersions ( tCluster, sRemoteUser ) )
	{
		CSphString sRemoteError = TlsMsg::szError();
		TlsMsg::Err ( "remote version check failed: %s", sRemoteError.cstr() );
		return false;
	}

	tCluster.SetUserSnapshot ( sRemoteUser );

	if ( !GetRemotesAuth ( tCluster ) )
	{
		CSphString sAuthError = TlsMsg::szError();
		TlsMsg::Err ( "auth failed: %s", sAuthError.cstr() );
		return false;
	}

	return true;
}

static bool ConnectOfflineCluster ( ReplicationCluster_t & tCluster, RplBootstrap_e eBs )
{
	// before anything can fail: what the node has of a cluster which does not start is asked for
	RplBinlog()->OnClusterLoad ( tCluster );

	ClusterStartupMode_t tMode;
	if ( !PrepareClusterStartupMode ( tCluster, eBs, tMode ) )
		return false;

	if ( !PrepareNodesAndInitCluster ( tCluster, tMode.m_eBootStrap, PrepareMode_e::STARTUP, tMode.m_bKeepClusterNodes ) )
		return false;

	return tCluster.Connect ( tMode.m_eBootStrap );
}

static constexpr int g_iMaxRejoinAttempts = 2;

static void AppendClusterError ( ReplicationCluster_t & tCluster, Str_t sError )
{
	ScopedMutex_t tErrorLock ( tCluster.m_tErrorLock );
	if ( tCluster.m_sError.GetLength()>1024 )
		tCluster.m_sError.Rewind();
	tCluster.m_sError << sError;
}

static ClusterDesc_t CopyClusterDesc ( const ReplicationCluster_t & tCluster )
{
	ClusterDesc_t tDesc;
	tDesc.m_sName = tCluster.m_sName;
	tDesc.m_sPath = tCluster.m_sPath;
	tDesc.m_sUser = tCluster.GetUserSnapshot();
	tDesc.m_dClusterNodes = tCluster.m_dClusterNodes;
	tCluster.WithRlockedIndexes ( [&tDesc, &tCluster] ( const auto & hIndexes )
	{
		tDesc.m_iFilesSeqNo = tCluster.m_iFilesSeqNo;
		tDesc.m_bLacksRows = tCluster.m_bLacksRows;
		for ( const auto & tIndex : hIndexes )
			tDesc.m_hIndexes.Add ( tIndex.first );
	} );
	tCluster.WithRlockedOptions ( [&tDesc] ( const auto & tOptions ) { tDesc.m_tOptions = tOptions; } );
	return tDesc;
}

enum class Rejoin_e { DONE, FAILED, DROPPED };

// the object of a cluster whose provider is disconnected goes, and a new one built from tDesc takes its place. It has
// yet to be started. pOld must be the only reference of the caller
static Rejoin_e ReplaceClusterObject ( ReplicationClusterRefPtr_c pOld, ClusterDesc_t tDesc, int iRejoinAttempt, ReplicationClusterRefPtr_c & pNew ) EXCLUDES ( g_tClustersLock )
{
	const CSphString sCluster = tDesc.m_sName;
	sph::StringSet hIndexes = tDesc.m_hIndexes;
	pNew = new ReplicationCluster_t ( std::move ( tDesc ) );
	pNew->WithWlockedIndexes ( [&hIndexes] ( auto & hNewIndexes, auto & ) { for ( const auto & tIndex : hIndexes ) hNewIndexes.Add ( tIndex.first ); } );
	pNew->m_iRejoinAttempts.store ( iRejoinAttempt, std::memory_order_release );
	pNew->m_iSeqNoBeforeErase.store ( pOld->m_iSeqNoBeforeErase.load() );
	pNew->m_bAwaitsState.store ( pOld->m_bAwaitsState.load() );
	pNew->m_bRejoinDue.store ( pOld->m_bRejoinDue.load() );

	auto pDestroyed = std::make_shared<Threads::Coro::Waitable_T<bool>> ( false );
	pOld->m_pOnDestroyed = pDestroyed;
	{
		Threads::SccWL_t tLock ( g_tClustersLock );
		if ( sphInterrupted() || !g_hClusters.Exists ( sCluster ) || g_hClusters[sCluster]!=pOld )
			return Rejoin_e::DROPPED;

		g_hClusters.Delete ( sCluster );
		g_hClusters.Add ( pNew, sCluster );
	}
	pOld = nullptr;

	// the old provider writes into the same cluster directory; wait until it is freed
	if ( !pDestroyed->WaitVoidForMs ( [&pDestroyed] { return pDestroyed->GetValue(); }, ReplicationSstQueryTimeout() ) )
	{
		TlsMsg::Err ( "previous cluster object still in use" );
		pNew->SetState ( ClusterState_e::CLOSED );
		return Rejoin_e::FAILED;
	}

	if ( sphInterrupted() )
		return Rejoin_e::DROPPED;

	pNew->m_tPort = PortRange::AcquirePort();
	if ( !pNew->m_tPort.IsValid() )
	{
		TlsMsg::Err ( "no replication ports available" );
		pNew->SetState ( ClusterState_e::CLOSED );
		return Rejoin_e::FAILED;
	}
	pNew->m_iListenPort = int ( pNew->m_tPort );

	return Rejoin_e::DONE;
}

// one rejoin attempt: replace the cluster object by a new one built from its description and start it by full SST
static Rejoin_e RejoinClusterOnce ( const CSphString & sCluster, int iAttempt ) EXCLUDES ( g_tClustersLock )
{
	Threads::ScopedCoroMutex_t tClusterLock { g_tClusterOpsLock };
	TlsMsg::ResetErr();

	ReplicationClusterRefPtr_c pOld = ClusterByName ( sCluster, nullptr );
	if ( sphInterrupted() || !pOld || pOld->IsExiting() )
		return Rejoin_e::DROPPED;
	// a start of the cluster from this node, or a rejoin which has begun since this one was asked for, takes its place
	if ( !pOld->m_bRejoinDue )
	{
		sphWarning ( "cluster '%s': no rejoin by SST, the cluster has been started or a rejoin has begun since it was asked for", sCluster.cstr() );
		return Rejoin_e::DROPPED;
	}

	sphWarning ( "cluster '%s': rejoin by SST, attempt %d of %d", sCluster.cstr(), iAttempt, g_iMaxRejoinAttempts );

	// the old provider stays with the old object and dies with it
	pOld->DisconnectAndDeleteProvider();
	pOld->m_bWorkerActive.Wait ( [] ( bool bWorking ) { return !bWorking; } );

	// parameters of CREATE/JOIN CLUSTER and the tables; the files seqno comes from the donor, the port is taken after the old object dies
	ClusterDesc_t tDesc = CopyClusterDesc ( *pOld );
	tDesc.m_iFilesSeqNo = 0;
	if ( tDesc.m_dClusterNodes.IsEmpty() )
	{
		// an empty node list would bootstrap a new cluster
		TlsMsg::Err ( "no nodes to rejoin" );
		pOld->SetState ( ClusterState_e::CLOSED );
		return Rejoin_e::FAILED;
	}

	ReplicationClusterRefPtr_c pNew;
	Rejoin_e eReplaced = ReplaceClusterObject ( std::move ( pOld ), std::move ( tDesc ), iAttempt, pNew );
	if ( eReplaced!=Rejoin_e::DONE )
		return eReplaced;

	ForceSst ( *pNew );
	// what was asked for so far is what this start is about to bring; whatever is asked for from here on needs another one
	pNew->m_bRejoinDue = false;
	bool bStarted = ConnectOfflineCluster ( *pNew, RplBootstrap_e::OFF );
	if ( bStarted )
	{
		Threads::SccWL_t tLock ( g_tClustersLock );
		bStarted = StartReceiverUnlessShutdown ( *pNew );
	}
	if ( !bStarted )
	{
		// the provider stays with the object, the next attempt replaces the object
		pNew->DisconnectAndDeleteProvider();
		pNew->m_bWorkerActive.Wait ( [] ( bool bWorking ) { return !bWorking; } );
		pNew->m_bRejoinDue = true;
		pNew->SetState ( ClusterState_e::CLOSED );
		return Rejoin_e::FAILED;
	}

	sphLogDebugRpl ( "cluster '%s' rejoin started, attempt %d", sCluster.cstr(), iAttempt );
	return Rejoin_e::DONE;
}

// A new uuid is a new history: each other member takes a full copy when it returns. The number of the last write stays,
// so a start which fails, or a daemon which dies on the way, loses no position. tSaved gets the position from before
static bool StartNewHistory ( ReplicationCluster_t & tCluster, Wsrep::GlobalTid_t & tSaved )
{
	RplBinlog()->OnClusterLoad ( tCluster );
	bool bLastToLeave = false;
	tSaved = ReadSavedPosition ( tCluster, bLastToLeave );

	Wsrep::GlobalTid_t tNew { {}, tSaved.m_iSeqNo };
	const int64_t dSeed[] = { UidShort(), sphMicroTimer() };
	static_assert ( sizeof ( dSeed )==sizeof ( tNew.m_tUuid ) );
	memcpy ( tNew.m_tUuid.data(), dSeed, sizeof ( dSeed ) );

	// grastate.dat first: the binlog has the old position until it is there
	if ( !SaveGrastatePosition ( GetDatadirPath ( tCluster.m_sPath ), tNew ) )
		return false;

	RplBinlog()->InvalidateCluster ( tCluster.m_sName );
	tCluster.m_tGtid = tNew;
	return true;
}


// a cluster which did not start, as its other members were away, is started from this node as their new primary
static bool StartClusterAsPrimary ( const CSphString & sCluster, bool bNewHistory ) EXCLUDES ( g_tClustersLock )
{
	Threads::ScopedCoroMutex_t tClusterLock { g_tClusterOpsLock };
	TlsMsg::ResetErr();

	ReplicationClusterRefPtr_c pOld = ClusterByName ( sCluster );
	if ( !pOld )
		return false;
	if ( pOld->m_pProvider || pOld->GetState()!=ClusterState_e::CLOSED || pOld->IsExiting() )
		return TlsMsg::Err ( "cluster '%s' is not started", sCluster.cstr() );

	sphInfo ( "cluster '%s' did not start, starting it from this node", sCluster.cstr() );

	// the start takes the mark away: the data of the first node of a cluster is the data of the cluster from now on, and
	// a node which keeps the mark would give it to nobody
	bool bLacksRows = pOld->LacksRows();
	if ( bLacksRows )
		sphWarning ( "cluster '%s': this node lacks rows of the cluster; the other nodes will copy what it has", sCluster.cstr() );

	// Galera starts a new primary only where grastate.dat says that it is safe
	auto sPath = GetDatadirPath ( pOld->m_sPath );
	if ( !CheckClusterNew ( sPath ) )
	{
		TlsMsg::ResetErr();
		if ( !NewClusterForce ( sPath ) )
			return false;
	}

	ClusterDesc_t tDesc = CopyClusterDesc ( *pOld );
	ReplicationClusterRefPtr_c pNew;
	if ( ReplaceClusterObject ( std::move ( pOld ), std::move ( tDesc ), 0, pNew )!=Rejoin_e::DONE )
		return TlsMsg::HasErr() ? false : TlsMsg::Err ( "cluster '%s' was removed meanwhile", sCluster.cstr() );
	pNew->m_bRejoinDue = false;

	Wsrep::GlobalTid_t tSaved;
	bool bStarted = ( !bNewHistory || StartNewHistory ( *pNew, tSaved ) ) && ConnectOfflineCluster ( *pNew, RplBootstrap_e::ON );
	if ( bStarted )
	{
		Threads::SccWL_t tLock ( g_tClustersLock );
		bStarted = StartReceiverUnlessShutdown ( *pNew );
	}
	if ( !bStarted )
	{
		CSphString sError = TlsMsg::szError();
		TlsMsg::ResetErr(); // grastate.dat is not rewritten while an error is pending
		// back to the history it had: the statement can be repeated as before
		if ( bNewHistory && tSaved.m_iSeqNo>=0 && SaveGrastatePosition ( sPath, tSaved ) )
			pNew->m_tGtid = tSaved;
		pNew->ResetProviderAfterStartupFailure();
		pNew->SetState ( ClusterState_e::CLOSED );
		return TlsMsg::Err ( "%s", sError.cstr() );
	}

	// else the mark is back after a restart
	if ( bLacksRows )
	{
		CSphString sError;
		if ( !SaveConfigInt ( sError ) )
			sphWarning ( "cluster '%s': failed to save that this node has started it: %s", sCluster.cstr(), sError.cstr() );
	}

	// the start leaves the error of the search for other members, of which there is none
	TlsMsg::ResetErr();
	return true;
}

static void GiveUpClusterRejoin ( const CSphString & sCluster, const CSphString & sLastError ) EXCLUDES ( g_tClustersLock )
{
	Threads::ScopedCoroMutex_t tClusterLock { g_tClusterOpsLock };
	auto pCluster = ClusterByName ( sCluster, nullptr );
	// started from this node since the last attempt
	if ( !pCluster || !pCluster->m_bRejoinDue )
		return;

	CSphString sError;
	sError.SetSprintf ( "rejoin by SST failed %d times: %s", g_iMaxRejoinAttempts, sLastError.cstr() );
	sphWarning ( "cluster '%s': %s", sCluster.cstr(), sError.cstr() );
	pCluster->m_bRejoinDue = false;
	pCluster->m_iRejoinAttempts.store ( 0, std::memory_order_release );
	pCluster->SetState ( ClusterState_e::CLOSED );
	AppendClusterError ( *pCluster, FromStr ( sError ) );
}

// bNewFault: something else failed on the node, which gets its own attempts; else a transfer of a rejoin broke
static void CoRejoinCluster ( const CSphString & sCluster, bool bNewFault ) EXCLUDES ( g_tClustersLock )
{
	int iAttempt = 0;
	// a node which is of a rejoin already pauses first: a change which fails each time would copy the cluster without a break
	bool bAfterRejoin = false;
	CSphString sLastError;
	{
		auto pCluster = ClusterByName ( sCluster, nullptr );
		if ( !pCluster )
			return;
		const int iAttempts = pCluster->m_iRejoinAttempts.load ( std::memory_order_acquire );
		iAttempt = bNewFault ? 1 : iAttempts+1;
		bAfterRejoin = iAttempts>0;
		if ( iAttempt>1 )
		{
			// the previous attempt started and its state transfer broke
			ScopedMutex_t tErrorLock ( pCluster->m_tErrorLock );
			sLastError = pCluster->m_sError.cstr();
		}
	}

	while ( true )
	{
		if ( iAttempt>g_iMaxRejoinAttempts )
		{
			GiveUpClusterRejoin ( sCluster, sLastError.IsEmpty() ? CSphString ( "state transfer failed" ) : sLastError );
			return;
		}

		if ( iAttempt>1 || bAfterRejoin )
			Threads::Coro::SleepMsec ( ReplicationRetryDelay() );

		switch ( RejoinClusterOnce ( sCluster, iAttempt ) )
		{
		case Rejoin_e::DONE:
		case Rejoin_e::DROPPED:
			return;
		case Rejoin_e::FAILED:
			sLastError = TlsMsg::MoveToString();
			sphWarning ( "cluster '%s': rejoin attempt %d failed: %s", sCluster.cstr(), iAttempt, sLastError.cstr() );
			{
				auto pCluster = ClusterByName ( sCluster, nullptr );
				if ( pCluster )
					AppendClusterError ( *pCluster, FromStr ( sLastError ) );
			}
			++iAttempt;
			break;
		}
	}
}

static void StartClusterRejoin ( const CSphString & sCluster, bool bNewFault )
{
	Threads::StartJob ( [sCluster,bNewFault] () { CoRejoinCluster ( sCluster, bNewFault ); } );
}

// what a node counts with in a primary view by default
static constexpr int ONE_NODE_WEIGHT = 1;

// The weight of the members of the primary view this node is in now: 0 without a primary view, -1 when the provider does
// not tell. The thread which delivers the views waits for the state during a transfer, so only the group layer of Galera
// knows who is still there
static int GetGroupWeight ( Wsrep::Provider_i & tProvider )
{
	int iWeight = -1;
	VisitStatsVar ( tProvider, "cluster_weight", [&iWeight] ( const Wsrep::StatsVars_t & tVar ) { iWeight = atoi ( tVar.m_tValue.szString ); } );
	return iWeight;
}

struct JoinStall_t
{
	const char * m_szLog;
	const char * m_szError;
};

static constexpr JoinStall_t JOIN_STALL_DONOR_GONE { "no news of the state transfer and its donor is gone", "the donor went away during the state transfer" };
static constexpr JoinStall_t JOIN_STALL_NO_MAJORITY { "no news of the state transfer and no primary view", "the cluster lost its majority during the state transfer" };
static constexpr JoinStall_t JOIN_STALL_NOBODY { "no news of the state transfer and no member has the state to give", "no member of the cluster has the state to give" };
static constexpr JoinStall_t JOIN_STALL_NO_IST { "no event of the state by IST", "the donor went away during the state transfer" };
static constexpr JoinStall_t JOIN_STALL_BEFORE_TRANSFER { "no majority before the state transfer", "the cluster lost its majority before the state transfer" };

// why a state transfer which has brought no news for long can not end by itself, nullptr when it still can.
// bWasLost: the node was out of every primary view at some moment of this join
static const JoinStall_t * FindJoinStall ( const ReplicationCluster_t & tCluster, bool bWasLost )
{
	const int iWeight = GetGroupWeight ( *tCluster.m_pProvider );
	// the thread of the views waits for the state, so a node which has lost the majority may still take itself for a member of it
	if ( iWeight!=0 && !tCluster.IsPrimary() )
		return nullptr;

	const ClusterDesc_t tAsk = CopyClusterDesc ( tCluster ); // the list of the cluster may change while its members are asked
	const int64_t iOthers = tAsk.m_dClusterNodes.count_of ( [] ( const CSphString & sNode ) { return sNode!=szIncomingProto(); } );
	const auto dStates = GetStatesFromRemotes ( tAsk );
	if ( dStates.any_of ( [] ( const auto & tState ) { return tState.m_eState==ClusterState_e::DONOR; } ) )
		return nullptr;
	// every other member is here to ask, and none of them has the state to give: waiting changes nothing
	if ( dStates.GetLength()>=iOthers && ( iWeight==0 || !dStates.any_of ( [] ( const auto & tState ) { return tState.m_eState==ClusterState_e::SYNCED; } ) ) )
		return iWeight==0 ? &JOIN_STALL_NO_MAJORITY : &JOIN_STALL_NOBODY;
	// The donor may have been one half of the group. Its return makes the group again, so only a statement does not wait
	// for that: it holds the lock of all cluster operations
	if ( iWeight==0 )
		return tCluster.m_bStatementWaits ? &JOIN_STALL_NO_MAJORITY : nullptr;
	// Alone in the view: everyone else left. Otherwise a member must have left or come since the join began, as a donor
	// which still applies what came before is not in the donor state yet
	// A group which was lost and is there again cannot finish the old transfer, whatever its view numbers are now
	if ( iWeight==ONE_NODE_WEIGHT
		|| dStates.any_of ( [&tCluster,bWasLost] ( const auto & tState ) { return tState.m_eState==ClusterState_e::SYNCED && ( bWasLost || tState.m_iConfID>tCluster.m_iConfID ); } ) )
		return &JOIN_STALL_DONOR_GONE;
	return nullptr;
}

static constexpr int64_t JOIN_WATCH_MS = 1000;
static constexpr int64_t JOIN_STALL_US = 30000000;

// ends a join which can not end by itself: a statement which waits for it fails, any other join is asked for again
static void EndStalledJoin ( ReplicationCluster_t & tCluster, const JoinStall_t & tStall )
{
	sphWarning ( "cluster '%s': %s for " INT64_FMT " seconds, ending the join", tCluster.m_sName.cstr(), tStall.m_szLog, JOIN_STALL_US/1000000 );
	// the end of the receiver starts the rejoin
	if ( tCluster.m_bStatementWaits )
		AppendClusterError ( tCluster, FromSz ( tStall.m_szError ) );
	else
		tCluster.m_bRejoinNeeded = true;
	tCluster.m_bJoinStalled = true;
	// not under g_tClusterOpsLock: a statement which waits for this join holds it
	tCluster.DisconnectAndDeleteProvider();
}

// ends a state transfer which can not end by itself. Galera keeps waiting when the donor goes away before the files are
// sent, or before the first event of an IST
static void CoWatchJoin ( const CSphString & sCluster, uint64_t uObject, uint64_t uJoinId )
{
	SstProgressStatus_t tSeen; // what the donor said last about the files it sends
	int64_t tmSeen = sphMicroTimer();
	ReplicationClusterRefPtr_c pCluster;
	auto fnStillJoining = [&] ()
	{
		pCluster = ClusterByName ( sCluster, nullptr );
		return !sphInterrupted() && pCluster && pCluster->m_uObject==uObject && !pCluster->IsExiting() && pCluster->m_uJoinId==uJoinId
			&& pCluster->GetState()==ClusterState_e::JOINING;
	};
	const JoinStall_t * pStall = nullptr;
	bool bWasLost = false;
	while ( !pStall )
	{
		pCluster = nullptr; // a rejoin waits for the old object to die
		Threads::Coro::SleepMsec ( JOIN_WATCH_MS );
		if ( !fnStillJoining() )
			return;

		bWasLost |= GetGroupWeight ( *pCluster->m_pProvider )==0;

		const int64_t tmAnswered = pCluster->m_tmStateAnswered;
		if ( tmAnswered )
		{
			// an IST of which an event came ends by itself: a broken stream aborts the daemon. Or there is no IST at all
			if ( !IsIstWithoutEvents ( *pCluster->m_pProvider ) )
				return;
			// nothing is lost by a new join then, whatever the reason is
			if ( sphMicroTimer()-tmAnswered>=JOIN_STALL_US )
				pStall = &JOIN_STALL_NO_IST;
			continue;
		}

		// a donor of an earlier join which still pushes its progress only delays the end of this one
		SstProgressStatus_t tNow;
		pCluster->m_pSstProgress->GetStatus ( tNow );
		if ( tNow.m_fTotal!=tSeen.m_fTotal || tNow.m_eCurrentStage!=tSeen.m_eCurrentStage || tNow.m_iTable!=tSeen.m_iTable
			|| tNow.m_fCurrentStageTotal!=tSeen.m_fCurrentStageTotal )
		{
			tSeen = tNow;
			tmSeen = sphMicroTimer();
		}
		if ( sphMicroTimer()-tmSeen<JOIN_STALL_US )
			continue;
		const JoinStall_t * pFound = FindJoinStall ( *pCluster, bWasLost );
		tmSeen = sphMicroTimer(); // ask again later
		// the others were asked meanwhile, which takes time: the donor may have answered and the join may be over. No
		// other coroutine may run between this check and the disconnect below
		if ( !fnStillJoining() )
			return;
		if ( !pCluster->m_tmStateAnswered )
			pStall = pFound;
	}

	EndStalledJoin ( *pCluster, *pStall );
}

// the join of a statement until it asks for its state, CoWatchJoin takes over there. A node which is left without a
// majority before that waits for ever, and the statement holds the lock of all cluster operations meanwhile
static void CoWatchStatementJoin ( const CSphString & sCluster, uint64_t uObject )
{
	int64_t tmWithWeight = sphMicroTimer();
	ReplicationClusterRefPtr_c pCluster;
	while ( sphMicroTimer()-tmWithWeight<JOIN_STALL_US )
	{
		pCluster = nullptr;
		Threads::Coro::SleepMsec ( JOIN_WATCH_MS );
		pCluster = ClusterByName ( sCluster, nullptr );
		if ( sphInterrupted() || !pCluster || pCluster->m_uObject!=uObject || pCluster->IsExiting() || pCluster->GetState()==ClusterState_e::SYNCED
			|| pCluster->GetState()==ClusterState_e::DESTROYED )
			return;
		if ( GetGroupWeight ( *pCluster->m_pProvider )!=0 )
			tmWithWeight = sphMicroTimer();
		// nothing may yield between this check and the end of the join: a state asked for is watched by CoWatchJoin
		if ( pCluster->m_uJoinId )
			return;
	}

	EndStalledJoin ( *pCluster, JOIN_STALL_BEFORE_TRANSFER );
}

static void StartJoinWatch ( const CSphString & sCluster, uint64_t uObject, uint64_t uJoinId )
{
	Threads::StartJob ( [sCluster,uObject,uJoinId] () { CoWatchJoin ( sCluster, uObject, uJoinId ); } );
}

// the rejoin disconnects the live provider itself; its receiver then ends with success and starts nothing more
void RejoinClusterBySst ( const CSphString & sCluster )
{
	sphWarning ( "cluster '%s': a command failed on this node only, rejoining by SST", sCluster.cstr() );
	if ( auto pCluster = ClusterByName ( sCluster, nullptr ); pCluster )
		pCluster->m_bRejoinDue = true;
	StartClusterRejoin ( sCluster, true );
}

// called from ReplicationServiceStart - see below
static void CoReplicationServiceStart ( RplBootstrap_e eBs ) EXCLUDES ( g_tClustersLock )
{
	assert ( Threads::IsInsideCoroutine() );
	int iStartedClusters = 0;
	int iFailedClusters = 0;

	Threads::SccWL_t tLock ( g_tClustersLock );

	for ( auto & tCluster : g_hClusters )
	{
		TlsMsg::ResetErr();
		auto& sName = tCluster.first;
		auto& pCluster = tCluster.second;

		// --new-cluster and --new-cluster-force are about the clusters of the administrator. Shard clusters choose the
		// member to start from themselves: a forced one could start from an older copy of a shard
		if ( !ConnectOfflineCluster ( *pCluster, IsShardClusterName ( sName ) ? RplBootstrap_e::OFF : eBs ) || !StartReceiverUnlessShutdown ( *pCluster ) )
		{
			PreserveFailedCluster ( tCluster, iFailedClusters );
			continue;
		}

		++iStartedClusters;
		sphLogDebugRpl ( "'%s' cluster, gtid %s starting", sName.cstr(), Wsrep::Gtid2Str ( pCluster->m_tGtid ).cstr() );
	}
	if ( !g_hClusters.IsEmpty() && iStartedClusters==0 && iFailedClusters )
		sphWarning ( "no clusters to start" );

	g_bReplicationStarted = true;
}

// start clusters on daemon start
void ReplicationServiceStart ( RplBootstrap_e eBs ) EXCLUDES ( g_tClustersLock )
{
	// should be lined up with PrepareClustersOnStartup
	if ( !ReplicationEnabled() )
	{
		Threads::SccRL_t tLock ( g_tClustersLock );
		if ( !g_hClusters.IsEmpty() )
			sphWarning ( "loading %d cluster(s) but the replication disabled, %s", g_hClusters.GetLength(), g_sReplicationStartError.cstr() );
		return;
	}

	Threads::CallCoroutine ( [=]() EXCLUDES ( g_tClustersLock ) { CoReplicationServiceStart ( eBs ); } );
}

// called from ReplicationServiceStart - see below
static void CoPrepareClustersOnStartup ( RplBootstrap_e eBs ) EXCLUDES ( g_tClustersLock )
{
	SmallStringHash_T<ReplicationClusterRefPtr_c> hClusters;
	assert ( Threads::IsInsideCoroutine() );
	for ( const ClusterDesc_t& tDesc : GetClustersInt() )
	{
		if ( !ClusterDescOk ( tDesc, eBs==RplBootstrap_e::FORCED && !IsShardClusterName ( tDesc.m_sName ) ) )
			continue;

		CSphRefcountedPtr<ReplicationCluster_t> pNewCluster { MakeClusterOffline ( tDesc ) };
		if ( !pNewCluster ) {
			sphWarning ( "%s", TlsMsg::szError() );
			continue;
		}

		// check indexes valid
		for ( const auto & tIndex : tDesc.m_hIndexes )
		{
			const CSphString & sIndex = tIndex.first;
			if ( !AssignClusterToIndex ( sIndex, pNewCluster->m_sName ) )
			{
				sphWarning ( "%s, removed from cluster '%s'", TlsMsg::szError(), pNewCluster->m_sName.cstr() );
				continue;
			}
			pNewCluster->WithWlockedIndexes ( [&sIndex] ( auto & hIndexes, auto & hIndexesLoaded )
			{
				hIndexes.Add ( sIndex );
				hIndexesLoaded.Delete ( sIndex );
			});
		}

		if ( !hClusters.Add ( pNewCluster, pNewCluster->m_sName ) )
		{
			for ( const auto & tIndex : tDesc.m_hIndexes )
			{
				if ( !AssignClusterToIndex ( tIndex.first, "" ) )
					sphWarning ( "%s on removal table '%s' from a cluster", TlsMsg::szError(), tIndex.first.cstr() );
			}
			continue;
		}
	}

	// copy prepared clusters
	Threads::SccWL_t tLock ( g_tClustersLock );
	assert ( g_hClusters.IsEmpty() );
	for_each ( hClusters, [&] ( auto& hCluster ) REQUIRES ( g_tClustersLock ) { g_hClusters.Add ( hCluster.second, hCluster.first ); } );
}

void PrepareClustersOnStartup ( const VecTraits_T<ListenerDesc_t>& dListeners, RplBootstrap_e eBs ) EXCLUDES ( g_tClustersLock )
{
	if ( !SetReplicationListener ( dListeners, g_sReplicationStartError ) )
	{
		if ( !GetClustersInt().IsEmpty() )
			sphWarning ( "%s", g_sReplicationStartError.cstr() );
		else
			sphLogDebugRpl ( "%s", g_sReplicationStartError.cstr() );
		return;
	}
	g_bReplicationEnabled = true;

	Threads::CallCoroutine ( [=]() EXCLUDES ( g_tClustersLock ) { CoPrepareClustersOnStartup ( eBs ); } );
}

// validate cluster option at SphinxQL statement
static std::optional <CSphString> CheckClusterOption ( const SmallStringHash_T<SqlInsert_t *> & hValues, const char * szName )
{
	SqlInsert_t ** ppVal = hValues ( szName );
	if (!ppVal)
		return "";

	if (( *ppVal )->m_sVal.IsEmpty())
	{
		TlsMsg::Err ( "'%s' should have a string value", szName );
		return std::nullopt;
	}

	return ( *ppVal )->m_sVal;
}

// validate cluster SphinxQL statement
bool CheckClusterExists ( const CSphString & sCluster ) EXCLUDES ( g_tClustersLock )
{
	Threads::SccRL_t rLock ( g_tClustersLock );
	return g_hClusters.Exists ( sCluster );
}

// validate cluster SphinxQL statement
enum class MAKE_E : bool { CREATE, JOIN };
static std::optional<ClusterDesc_t> ClusterDescFromSphinxqlStatement ( const CSphString & sCluster, const StrVec_t & dNames, const CSphVector<SqlInsert_t> & dValues, MAKE_E eJoin ) EXCLUDES ( g_tClustersLock )
{
	std::optional<ClusterDesc_t> tDesc;
	if ( !ReplicationEnabled() )
	{
		TlsMsg::Err ( "data_dir option is missing or no replication provider configured" );
		return tDesc;
	}

	if ( CheckClusterExists ( sCluster ) )
	{
		TlsMsg::Err ( "cluster '%s' already exists", sCluster.cstr() );
		return tDesc;
	}

	SmallStringHash_T<SqlInsert_t*> hValues;
	assert ( dNames.GetLength() == dValues.GetLength() );
	ARRAY_FOREACH ( i, dNames )
		hValues.Add ( &dValues[i], dNames[i] );

	// optional items
	auto tNodes = CheckClusterOption ( hValues, "at_node" );
	if ( !tNodes )
		return tDesc;

	auto dClusterNodes = ParseNodesFromString ( tNodes.value() );
	if ( dClusterNodes.IsEmpty() )
	{
		tNodes = CheckClusterOption ( hValues, "nodes" );
		if ( !tNodes )
			return tDesc;
		dClusterNodes = ParseNodesFromString ( tNodes.value() );
	}

	if ( eJoin==MAKE_E::JOIN && dClusterNodes.IsEmpty() )
	{
		TlsMsg::Err ( "cannot join without either nodes list or AT node" );
		return tDesc;
	}

	auto tPath = CheckClusterOption ( hValues, "path" );
	if ( !tPath )
		return tDesc;

	auto tOptions = CheckClusterOption ( hValues, "options" );
	if ( !tOptions )
		return tDesc;

	// check cluster path is unique
	if ( !ClusterCheckPath ( tPath.value(), sCluster.cstr(), true ) )
		return tDesc;

	auto tUser = CheckClusterOption ( hValues, "user" );
	if ( !tUser )
		return tDesc;

	// all is ok, create cluster desc
	tDesc.emplace();
	tDesc->m_sName = sCluster;
	tDesc->m_sPath = tPath.value();
	tDesc->m_dClusterNodes = dClusterNodes;
	tDesc->m_tOptions.Parse ( tOptions.value() );
	tDesc->m_sUser = ( tUser.value().IsEmpty() ? session::GetUser() : tUser.value() );
	return tDesc;
}

static CSphString GetUserOption ( const SqlStmt_t & tStmt )
{
	CSphString sUser;

	ARRAY_FOREACH ( i, tStmt.m_dCallOptNames )
	{
		if ( !StrEqN ( FromStr ( tStmt.m_dCallOptNames[i] ), "user" ) )
			continue;

		sUser = tStmt.m_dCallOptValues[i].m_sVal;
		break;
	}

	return sUser;
}

static bool GetClusterEffectiveUser ( const CSphString & sCluster, CSphString & sUser, CSphString & sError )
{
	auto pCluster = ClusterByName ( sCluster, nullptr );
	if ( !pCluster )
	{
		sError.SetSprintf ( "unknown cluster '%s'", sCluster.cstr() );
		return false;
	}

	sUser = pCluster->m_sUser;
	if ( sUser.IsEmpty() )
	{
		sError.SetSprintf ( "cluster '%s' has no effective replication user", sCluster.cstr() );
		return false;
	}

	return true;
}

bool ReplicationResolveUser ( const SqlStmt_t & tStmt, const CSphString & sSessionUser, CSphString & sRplUser, CSphString & sError )
{
	sRplUser = "";

	switch ( tStmt.m_eStmt )
	{
	case STMT_CLUSTER_CREATE:
	case STMT_JOIN_CLUSTER:
	{
		CSphString sStmtUser = GetUserOption ( tStmt );
		if ( !sStmtUser.IsEmpty() )
			sRplUser = sStmtUser;
		else
			sRplUser = sSessionUser;
		return true;
	}

	case STMT_CLUSTER_DELETE:
	case STMT_CLUSTER_ALTER_ADD:
	case STMT_CLUSTER_ALTER_DROP:
	case STMT_CLUSTER_ALTER_UPDATE:
	{
		if ( tStmt.m_eStmt==STMT_CLUSTER_ALTER_UPDATE && tStmt.m_sSetName=="user" )
		{
			if ( tStmt.m_sStringParam.IsEmpty() )
			{
				sError.SetSprintf ( "invalid cluster user in UPDATE statement" );
				return false;
			}
			if ( !CheckClusterExists ( tStmt.m_sCluster ) )
			{
				sError.SetSprintf ( "unknown cluster '%s'", tStmt.m_sCluster.cstr() );
				return false;
			}
			sRplUser = tStmt.m_sStringParam;
			return true;
		}

		return GetClusterEffectiveUser ( tStmt.m_sCluster, sRplUser, sError );
	}

	default:
		return true;
	}
}

/////////////////////////////////////////////////////////////////////////////
// cluster joins to existed nodes
/////////////////////////////////////////////////////////////////////////////
bool ClusterJoin ( const CSphString & sCluster, const StrVec_t & dNames, const CSphVector<SqlInsert_t> & dValues, bool bUpdateNodes ) EXCLUDES ( g_tClustersLock )
{
	Threads::ScopedCoroMutex_t tClusterLock { g_tClusterOpsLock };
	TlsMsg::ResetErr();
	auto tDesc = ClusterDescFromSphinxqlStatement ( sCluster, dNames, dValues, MAKE_E::JOIN );
	if ( !tDesc )
		return false;

	CSphString sError;
	// cluster user (might be not the session user) should be able to perform replication actions
	if ( IsAuthEnabled() && !CheckPerms ( tDesc->m_sUser, AuthAction_e::REPLICATION, sCluster, true, sError ) )
		return false;

	sphLogDebugRpl ( "joining cluster '%s', nodes: %s", sCluster.cstr(), Vec2Str ( tDesc->m_dClusterNodes ).cstr() );

	// need to clean up Galera system files left from previous cluster
	CleanClusterFiles ( GetDatadirPath ( tDesc->m_sPath ) );

	CSphString sRemoteUser;
	if ( !CheckRemotesVersions ( tDesc.value(), sRemoteUser ) )
		return false;
	tDesc.value().m_sUser = sRemoteUser;

	if ( !GetRemotesAuth ( tDesc.value() ) )
		return false;

	ReplicationClusterRefPtr_c pCluster { MakeCluster ( tDesc.value(), BOOTSTRAP_E::NO, PrepareMode_e::RUNTIME ) };
	if ( !pCluster )
		return false;

	pCluster->m_bUserRequest = true;
	pCluster->m_bStatementWaits = true;

	pCluster->m_pSstProgress->Init ( SstProgress_i::Role_e::JOINER );

	if ( !pCluster->Connect ( BOOTSTRAP_E::NO ) )
		return false;

	if ( !AddAndStartCluster ( pCluster ) )
		return false;

	pCluster->m_bUserRequest = false;
	Threads::StartJob ( [sCluster,uObject=pCluster->m_uObject] () { CoWatchStatementJoin ( sCluster, uObject ); } );

	bool bOk = IsSyncedOrDonor ( pCluster->WaitReady() );
	pCluster->m_bStatementWaits = false;
	if ( bOk && bUpdateNodes )
		bOk &= DoClusterAlterUpdate ( sCluster, "nodes", NODES_E::BOTH );
	if ( bOk )
	{
		CSphString sSaveError;
		bOk = SaveConfigInt ( sSaveError );
		if ( !bOk )
			TlsMsg::Err ( "%s", sSaveError.cstr() );
	}

	if ( bOk )
	{
		sphLogDebugRpl ( "'%s' cluster, gtid %s, joined", sCluster.cstr(), Gtid2Str ( pCluster->m_tGtid ).cstr() );
		return true;
	}

	if ( sphInterrupted() )
		return TlsMsg::Err ( "%s", "daemon shutdown" );

	if ( !TlsMsg::HasErr() )
	{
		ScopedMutex_t tLock ( pCluster->m_tErrorLock );
		TlsMsg::Err ( pCluster->m_sError.cstr() );
	}

	sphWarning ( "'%s' cluster after join error: %s, nodes '%s'", sCluster.cstr(), TlsMsg::szError(), Vec2Str ( pCluster->m_dClusterNodes ).cstr() );
	// need to wait recv thread to complete in case of error after worker started
	pCluster->m_bWorkerActive.Wait ( [] ( bool bWorking ) { return !bWorking; } );
	Threads::SccWL_t wLock ( g_tClustersLock );
	sphLogDebugRpl ( "deleting cluster %s", sCluster.cstr() );
	g_hClusters.Delete ( sCluster );
	return false;
}

 /////////////////////////////////////////////////////////////////////////////
// cluster creates master node
/////////////////////////////////////////////////////////////////////////////
bool ClusterCreate ( const CSphString & sCluster, const StrVec_t & dNames, const CSphVector<SqlInsert_t> & dValues, bool bIfNotExists ) EXCLUDES ( g_tClustersLock )
{
	Threads::ScopedCoroMutex_t tClusterLock { g_tClusterOpsLock };
	TlsMsg::ResetErr();
	if ( !g_bReplicationStarted )
		return TlsMsg::Err ( "can not create cluster '%s': %s", sCluster.cstr(), g_sReplicationStartError.cstr() );

	if ( bIfNotExists && CheckClusterExists ( sCluster ) )
		return true;

	auto tDesc = ClusterDescFromSphinxqlStatement ( sCluster, dNames, dValues, MAKE_E::CREATE );
	if ( !tDesc )
		return TlsMsg::Err ( "failed to create desc: %s", TlsMsg::szError() );

	CSphString sPermError;
	// cluster user (might be not the session user) should be able to perform replication actions
	if ( IsAuthEnabled() && !CheckPerms ( tDesc->m_sUser, AuthAction_e::REPLICATION, sCluster, true, sPermError ) )
		return TlsMsg::Err ( sPermError );

	// need to clean up Galera system files left from previous cluster
	CleanClusterFiles ( GetDatadirPath ( tDesc->m_sPath ) );

	sphLogDebugRpl ( "creating cluster '%s', nodes: %s", sCluster.cstr(), Vec2Str ( dNames ).cstr() );

	ReplicationClusterRefPtr_c pCluster { MakeCluster ( tDesc.value(), BOOTSTRAP_E::YES, PrepareMode_e::RUNTIME ) };
	if ( !pCluster )
		return TlsMsg::Err ( "failed to make cluster: %s", TlsMsg::szError() );

	if ( !pCluster->Connect ( BOOTSTRAP_E::YES ) )
		return TlsMsg::Err ( "Failed to connect %s", TlsMsg::szError() );

	if ( !AddAndStartCluster ( pCluster ) )
		return TlsMsg::Err ( "Failed to start and add %s", TlsMsg::szError() );

	auto eState = pCluster->WaitReady();

	sphLogDebugRpl ( "created cluster '%s', gtid %s", sCluster.cstr(), Gtid2Str ( pCluster->m_tGtid ).cstr() );

	TLS_MSG_STRING ( sError );
	return SaveConfigInt ( sError ) && ( IsSyncedOrDonor ( eState ) || TlsMsg::Err ( "Wrong state %s", szNodeState( eState ) ) );
}

// utility function to filter nodes list provided at string by specific protocol
StrVec_t ReplicationCluster_t::FilterViewNodesByProto ( Proto_e eProto, bool bResolve ) const
{
	Threads::SccRL_t tNodesRLock ( m_tViewNodesLock );
	return FilterNodesByProto ( m_dViewNodes, eProto, bResolve );
}

StrVec_t ReplicationCluster_t::GetViewNodes() const
{
	Threads::SccRL_t tNodesRLock ( m_tViewNodesLock );
	return m_dViewNodes;
}

void ReplicationCluster_t::SetViewNodes ( StrVec_t&& dNodes )
{
	{
		Threads::SccWL_t tNodesWLock ( m_tViewNodesLock );
		m_dViewNodes = std::move ( dNodes );
	}
	m_tViewVersion.ModifyValueAndNotifyAll ( [] ( uint64_t & uViewVersion ) { ++uViewVersion; } );
}

void ReplicationCluster_t::FillViews ( ClusterStatus_t & tStatus ) const
{
	Threads::SccRL_t tNodesRLock ( m_tViewNodesLock );
	tStatus.m_dView = m_dLastView;
	tStatus.m_dPrimaryView = m_dPrimaryView;
}


StrVec_t ReplicationCluster_t::GetIndexes() const noexcept
{
	StrVec_t dIndexes;
	WithRlockedAllIndexes ( [&dIndexes] ( const auto & hIndexes, auto & hIndexesLoaded )
	{
		for ( const auto & tIndex : hIndexes )
			dIndexes.Add ( tIndex.first );
		for ( const auto & tIndex : hIndexesLoaded )
		{
			if ( !hIndexes[tIndex.first] )
				dIndexes.Add ( tIndex.first );
		}
	});
	return dIndexes;
}

bool CheckJoinId ( const CSphString & sCluster, uint64_t uJoinId )
{
	if ( !uJoinId )
		return true;

	auto pCluster = ClusterByName ( sCluster, nullptr );
	return !pCluster || pCluster->m_uJoinId==uJoinId || TlsMsg::Err ( "the state transfer belongs to an earlier join" );
}

uint64_t AwaitedJoinId ( const CSphString & sCluster )
{
	auto pCluster = ClusterByName ( sCluster, nullptr );
	return pCluster && pCluster->m_bAwaitsState ? pCluster->m_uJoinId.load() : 0;
}

void ReportClusterError ( const CSphString & sCluster, const CSphString & sError, const char * szClient, E_CLUSTER eCmd )
{
	if ( sError.IsEmpty() )
		return;

	sphWarning ( "'%s' cluster [%s], cmd: %s(%d), error: %s", sCluster.cstr(), szClient, szClusterCmd ( eCmd ), (int)eCmd, sError.cstr() );

	auto pCluster = ClusterByName ( sCluster, nullptr );
	if ( !pCluster )
		return;

	ScopedMutex_t tErrorLock ( pCluster->m_tErrorLock );
	if ( pCluster->m_sError.GetLength()>1024 ) // collect up to 1024 chars
		pCluster->m_sError.Rewind();

	pCluster->m_sError += sError.cstr();
}

// command at remote node for CLUSTER_DELETE to delete cluster
static void ClusterDetachLocal ( const ReplicationClusterRefPtr_c & pCluster ) EXCLUDES ( g_tClustersLock )
{
	assert ( pCluster );
	const CSphString & sCluster = pCluster->m_sName;
	pCluster->MarkExiting();
	sphLogDebugRpl ( "local detach cluster %s", sCluster.cstr() );

	pCluster->DisconnectAndDeleteProvider();
	pCluster->m_bWorkerActive.Wait ( [] ( bool bWorking ) { return !bWorking; } );

	{
		Threads::SccWL_t tLock ( g_tClustersLock );
		g_hClusters.Delete ( sCluster );
	}

	StrVec_t dClusterIndexes = pCluster->GetIndexes();
	pCluster->WithRlockedIndexes ( [] ( const auto& hIndexes ) { for_each ( hIndexes, [] ( const auto& tIndex ) { AssignClusterToIndex ( tIndex.first, "" ); } ); } );
	ForgetClusterBulkChunkSessions ( sCluster );
	RplBinlog()->OnClusterDelete ( sCluster, dClusterIndexes );
}

static bool ClusterDeleteUnlocked ( const CSphString & sCluster ) EXCLUDES ( g_tClustersLock )
{
	auto pCluster = ClusterByName ( sCluster );
	if ( !pCluster )
		return false;

	// a sharded table goes on as the own table of each node, as after EXIT CLUSTER
	MarkShardTablesLeft ( sCluster, pCluster->GetIndexes(), true );
	ClusterDetachLocal ( pCluster );
	return true;
}

bool ClusterDelete ( const CSphString & sCluster ) EXCLUDES ( g_tClustersLock )
{
	Threads::ScopedCoroMutex_t tClusterLock { g_tClusterOpsLock };
	return ClusterDeleteUnlocked ( sCluster );
}

/////////////////////////////////////////////////////////////////////////////
// cluster deletes
/////////////////////////////////////////////////////////////////////////////

static void AppendWarning ( CSphString & sWarning, const CSphString & sMore )
{
	if ( sMore.IsEmpty() )
		return;

	if ( sWarning.IsEmpty() )
		sWarning = sMore;
	else
		sWarning.SetSprintf ( "%s; %s", sWarning.cstr(), sMore.cstr() );
}

// cluster delete every node, than itself
bool GloballyDeleteCluster ( const CSphString & sCluster, CSphString & sError ) EXCLUDES (g_tClustersLock)
{
	Threads::ScopedCoroMutex_t tClusterLock { g_tClusterOpsLock };
	TlsMsg::Err();
	if ( !g_bReplicationStarted )
	{
		sError.SetSprintf ( "can not delete cluster '%s': %s", sCluster.cstr(), g_sReplicationStartError.cstr() );
		return false;
	}

	auto pCluster = ClusterByName ( sCluster );
	if ( !pCluster )
	{
		TlsMsg::MoveError ( sError );
		return false;
	}

	auto dNodes = pCluster->FilterViewNodesByProto ( Proto_e::SPHINX, false ); // no DNS: the send skips a name that does not resolve
	SendClusterDeleteToNodes ( dNodes, sCluster, pCluster->m_sUser );
	bool bOk = ClusterDeleteUnlocked ( sCluster );
	bOk &= SaveConfigInt ( sError );

	TlsMsg::MoveError ( sError );
	return bOk;
}

bool ClusterExit ( const CSphString & sCluster, CSphString & sError, CSphString & sWarning ) EXCLUDES ( g_tClustersLock )
{
	TlsMsg::ResetErr();

	auto pCluster = ClusterByName ( sCluster );
	if ( !pCluster )
	{
		TlsMsg::MoveError ( sError );
		return false;
	}

	if ( pCluster->IsExiting() )
	{
		sError.SetSprintf ( "can not exit cluster '%s': cluster is already exiting", sCluster.cstr() );
		return false;
	}

	const auto eInitialState = pCluster->GetState();
	if ( eInitialState==ClusterState_e::JOINING || eInitialState==ClusterState_e::DONOR )
	{
		sError.SetSprintf ( "can not exit cluster '%s': current state is %s", sCluster.cstr(), szNodeState ( eInitialState ) );
		return false;
	}

	Threads::ScopedCoroMutex_t tClusterLock { g_tClusterOpsLock };

	pCluster = ClusterByName ( sCluster );
	if ( !pCluster )
	{
		TlsMsg::MoveError ( sError );
		return false;
	}

	if ( pCluster->IsExiting() )
	{
		sError.SetSprintf ( "can not exit cluster '%s': cluster is already exiting", sCluster.cstr() );
		return false;
	}

	if ( !pCluster->IsPrimary() )
	{
		sError.SetSprintf ( "can not exit cluster '%s': cluster is not primary", sCluster.cstr() );
		return false;
	}

	const auto eState = pCluster->GetState();
	if ( eState!=ClusterState_e::SYNCED )
	{
		sError.SetSprintf ( "can not exit cluster '%s': current state is %s", sCluster.cstr(), szNodeState ( eState ) );
		return false;
	}

	pCluster->MarkExiting();

	StrVec_t dPeers = pCluster->FilterViewNodesByProto ( Proto_e::SPHINX, false );
	const CSphString sClusterUser = pCluster->m_sUser;
	const CSphString sLeavingNode = szIncomingProto();

	// while the tables are still those of the cluster: a JOIN may replace them, as it does plain tables
	MarkShardTablesLeft ( sCluster, pCluster->GetIndexes(), true );
	ClusterDetachLocal ( pCluster );

	TLS_MSG_STRING ( sSaveError );
	if ( !SaveConfigInt ( sSaveError ) )
		AppendWarning ( sWarning, SphSprintf ( "cluster '%s' exited locally but local config was not saved: %s", sCluster.cstr(), sSaveError.cstr() ) );

	if ( !SendClusterExitUpdateNodes ( sCluster, sClusterUser, sLeavingNode, g_iClusterExitUpdateNodesWaitMs, dPeers ) )
	{
		CSphString sCleanupError = TlsMsg::MoveToString();
		CSphString sCleanupWarning;
		if ( sCleanupError.IsEmpty() )
			sCleanupWarning.SetSprintf ( "cluster '%s' exited locally but remaining nodes may still need manual ALTER CLUSTER %s UPDATE nodes", sCluster.cstr(), sCluster.cstr() );
		else
			sCleanupWarning.SetSprintf ( "cluster '%s' exited locally but remaining nodes cleanup failed: %s; run ALTER CLUSTER %s UPDATE nodes on a surviving node if needed", sCluster.cstr(), sCleanupError.cstr(), sCluster.cstr() );
		AppendWarning ( sWarning, sCleanupWarning );
	}

	return true;
}

bool ClusterGetState ( const CSphString & sCluster, RemoteNodeClusterState_t & tState ) EXCLUDES ( g_tClustersLock )
{
	auto pCluster = ClusterByName ( sCluster );
	if ( !pCluster )
		return false;

	tState.m_eState = pCluster->GetState();
	// the state stays synced in no primary view. A node which starts a shard cluster anew asks only who runs it
	if ( IsShardClusterName ( sCluster ) && IsSyncedOrDonor ( tState.m_eState ) && !pCluster->IsPrimary() )
		tState.m_eState = ClusterState_e::CLOSED;
	tState.m_sNode = pCluster->GetNodeName();
	tState.m_tPosition = GetClusterPosition ( *pCluster );
	tState.m_bAwaitsState = AwaitsState ( *pCluster );
	if ( pCluster->IsPrimary() )
		tState.m_iConfID = pCluster->m_iConfID;
	return true;
}

bool ClusterGetDonorMeta ( const CSphString & sCluster, CSphString & sUser ) EXCLUDES ( g_tClustersLock )
{
	auto pCluster = ClusterByName ( sCluster );
	if ( !pCluster )
		return false;

	sUser = pCluster->GetUserSnapshot();
	return true;
}

int64_t ClusterGetRemoteFilesSeqNo ( const CSphString & sCluster ) EXCLUDES ( g_tClustersLock )
{
	auto pCluster = ClusterByName ( sCluster );
	if ( !pCluster || !pCluster->IsPrimary() || !IsSyncedOrDonor ( pCluster->GetState() ) )
		return FILES_SEQNO_UNKNOWN;

	return pCluster->m_iFilesSeqNo;
}

static bool HasNotReadyNodes ( ReplicationClusterRefPtr_c pCluster )
{
	ClusterState_e eState = pCluster->GetState();
	if ( eState==ClusterState_e::DONOR || eState==ClusterState_e::JOINING )
		return true;

	const auto dStates = GetStatesFromRemotes ( *pCluster );
	return dStates.any_of ( []( auto & tState ) { return ( tState.m_eState==ClusterState_e::DONOR || tState.m_eState==ClusterState_e::JOINING ); });
}

// cluster ALTER statement that removes index from cluster but keep it at daemon
static bool ClusterAlterDrop ( const CSphString & sCluster, const VecTraits_T<CSphString> & dIndexes )
{
	RtAccum_t tAcc;
	tAcc.AddCommand ( ReplCmd_e::CLUSTER_ALTER_DROP, Vec2Str ( dIndexes ), sCluster );
	return HandleCmdReplicate ( tAcc );
}

static bool HasNode ( const VecTraits_T<CSphString> & dNodes, const CSphString & sNode )
{
	return dNodes.any_of ( [&sNode] ( const CSphString & sItem ) { return sItem==sNode; } );
}

static bool CheckBulkChunkCancelled()
{
	CSphString sError;
	if ( !CheckIndexerRtBulkCancelled ( sError ) )
		return false;

	TlsMsg::Err ( sError );
	return true;
}

// Deliver the chunk files of repl-<id>/ to the other nodes once none of them is a donor or joining, then attach the chunk
// on every node by one command. A retry delivers only to the nodes that came meanwhile; the nodes that left get
// the abort of the chunk. The cluster object is taken anew at every step, so a rejoin of this node does not wait for the delivery.
void ReplicateBulkImportChunk ( const CSphString & sCluster, const CSphString & sTable, uint64_t uId, const StrVec_t & dFiles, BulkChunkAttach_t & tResult ) EXCLUDES ( g_tClustersLock )
{
	TlsMsg::ResetErr();
	const int64_t tmStart = sphMicroTimer();
	const int iRetryCount = ReplicationRetryCount() * 2;
	const int iRetryDelay = ReplicationRetryDelay() * 2;

	CSphString sUser;
	StrVec_t dSent; // the nodes that keep the chunk prepared

	auto fnAbortSent = [&] ( const VecTraits_T<CSphString> & dNodes )
	{
		VecAgentDesc_t dDesc = GetDescAPINodes ( dNodes, Resolve_e::SLOW );
		AbortBulkChunkOnNodes ( sCluster, sUser, sTable, uId, dDesc );
	};

	auto fnFail = [&]
	{
		tResult.m_eResult = BulkChunkAttach_e::NOT_APPLIED;
		tResult.m_sError = TlsMsg::MoveToString();
		if ( !dSent.IsEmpty() )
			fnAbortSent ( dSent );
		TlsMsg::ResetErr();
	};

	int iAttempt = 0;
	while ( true )
	{
		if ( CheckBulkChunkCancelled() )
			return fnFail();

		StrVec_t dNodes;
		{
			auto pCluster = ClusterByName ( sCluster );
			if ( !pCluster || !pCluster->IsHealthy() )
				return fnFail();

			if ( HasNotReadyNodes ( pCluster ) )
			{
				if ( ++iAttempt>=iRetryCount )
				{
					TlsMsg::Err ( "cluster '%s' has some nodes not ready for %.3f seconds", sCluster.cstr(), ( sphMicroTimer()-tmStart ) / 1000000.0f );
					return fnFail();
				}
				sphLogDebugRpl ( "bulk_import chunk " UINT64_FMT " of table '%s': cluster '%s' has some nodes not ready, will wait for %d seconds before retry %d", uId, sTable.cstr(), sCluster.cstr(), iRetryDelay / 1000, iAttempt );
				Threads::Coro::SleepMsec ( iRetryDelay );
				continue;
			}
			dNodes = pCluster->FilterViewNodesByProto ( Proto_e::SPHINX, false );
			sUser = pCluster->GetUserSnapshot();
		}

		StrVec_t dLeft, dNew;
		for ( const CSphString & sNode : dSent )
			if ( !HasNode ( dNodes, sNode ) )
				dLeft.Add ( sNode );
		for ( const CSphString & sNode : dNodes )
			if ( !HasNode ( dSent, sNode ) )
				dNew.Add ( sNode );

		if ( !dLeft.IsEmpty() )
		{
			fnAbortSent ( dLeft );
			TlsMsg::ResetErr();
			for ( const CSphString & sNode : dLeft )
				dSent.RemoveValue ( sNode );
		}

		if ( !dNew.IsEmpty() )
		{
			VecAgentDesc_t dDesc = GetDescAPINodes ( dNew, Resolve_e::SLOW );
			if ( TlsMsg::HasErr() )
				return fnFail();

			// a failed delivery has already aborted the chunk at dNew
			if ( !dDesc.IsEmpty() && !ReplicateBulkChunkToNodes ( sCluster, sUser, sTable, uId, dFiles, dDesc ) )
				return fnFail();
			for ( const CSphString & sNode : dNew )
				dSent.Add ( sNode );
		}

		// the nodes might change during the delivery
		auto pCluster = ClusterByName ( sCluster );
		if ( !pCluster )
			return fnFail();
		auto dNewNodes = pCluster->FilterViewNodesByProto ( Proto_e::SPHINX, false );
		if ( !HasNotReadyNodes ( pCluster ) && dNewNodes.GetLength()==dNodes.GetLength() && dNewNodes.all_of ( [&dNodes] ( const CSphString & sNode ) { return HasNode ( dNodes, sNode ); } ) )
			break;

		sphLogDebugRpl ( "bulk_import chunk " UINT64_FMT " of table '%s': nodes of cluster '%s' changed during the delivery, retry in %d seconds", uId, sTable.cstr(), sCluster.cstr(), iRetryDelay / 1000 );
		pCluster = nullptr;
		Threads::Coro::SleepMsec ( iRetryDelay );
	}

	if ( CheckBulkChunkCancelled() )
		return fnFail();

	const int64_t tmCommand = sphMicroTimer();
	sphLogDebugRpl ( "bulk_import chunk " UINT64_FMT " of table '%s': delivered to %d nodes in %.3f sec, attach command", uId, sTable.cstr(), dSent.GetLength(), ( tmCommand-tmStart ) / 1000000.0f );

	RtAccum_t tAcc;
	ReplicationCommand_t * pCmd = tAcc.AddCommand ( ReplCmd_e::BULK_IMPORT_ATTACH, sTable, sCluster );
	pCmd->m_uBulkChunkId = uId;
	pCmd->m_pBulkChunkAttach = &tResult;
	HandleCmdReplicate ( tAcc );

	// not ordered: no node attached the chunk, every node drops it
	if ( tResult.m_eResult==BulkChunkAttach_e::NOT_APPLIED )
		return fnFail();

	sphLogDebugRpl ( "bulk_import chunk " UINT64_FMT " of table '%s': attach command finished in %.3f sec, result %d", uId, sTable.cstr(), ( sphMicroTimer()-tmCommand ) / 1000000.0f, (int)tResult.m_eResult );
	TlsMsg::ResetErr();
}

// FIXME!!! refactor to use same code as SendClusterIndexes
static bool SendIndex ( const CSphString & sIndex, ReplicationClusterRefPtr_c pCluster )
{
	cServedIndexRefPtr_c pServed = GetServed ( sIndex );
	bool bMutable = ServedDesc_t::IsMutable ( pServed );
	bool bDist = ( !bMutable && g_pDistIndexes->Contains ( sIndex ) );

	if ( !bMutable && !bDist )
		return TlsMsg::Err ( "unknown or wrong table '%s'", sIndex.cstr() );

	pCluster->m_pSstProgress->SetTable ( sIndex );

	int iAttempt = 0;
	// should wait a bit longer during join
	// FIXME!!! fetch progress delta time and continue to wait while there is a progress
	const int iRetryCount = ReplicationRetryCount() * 2;
	const int iRetryDelay = ReplicationRetryDelay() * 2;
	int64_t tmStart = sphMicroTimer();
	while ( true )
	{
		if ( sphInterrupted() )
			return TlsMsg::Err ("Abort SendIndex() due to daemon's shutdown");
		pCluster->m_pSstProgress->StageBegin ( SstStage_e::WAIT_NODES );
		if ( HasNotReadyNodes ( pCluster ) )
		{
			iAttempt++;
			if ( iAttempt>=iRetryCount )
			{
				int64_t tmEnd = sphMicroTimer();
				return TlsMsg::Err ( "alter '%s' has some nodes not ready for %.3f seconds", pCluster->m_sName.cstr(), (float)(tmEnd - tmStart)/1000000.0f );
			}

			// FIXME!!! send index only into new node in case of next try happens
			sphLogDebugRpl ( "alter '%s' has some nodes not ready, will wait for %d seconds before retry %d", pCluster->m_sName.cstr(), iRetryDelay / 1000, iAttempt );
			Threads::Coro::SleepMsec ( iRetryDelay );
			continue;
		}

		auto dNodes = pCluster->FilterViewNodesByProto ( Proto_e::SPHINX, false );
		sphLogDebugRpl ( "alter '%s' SST index '%s' to nodes %d: '%s'", pCluster->m_sName.cstr(), sIndex.cstr(), dNodes.GetLength(), Vec2Str ( dNodes ).cstr() );

		// ok for just created cluster (wo nodes) to add existed index
		if ( !dNodes.IsEmpty() )
		{
			VecAgentDesc_t dDesc = GetDescAPINodes ( dNodes, Resolve_e::SLOW );
			if ( TlsMsg::HasErr() )
				return false;

			sphLogDebugRpl ( "alter '%s' SST index '%s' to resolved nodes %d", pCluster->m_sName.cstr(), sIndex.cstr(), dDesc.GetLength() );

			if ( dDesc.GetLength() )
			{
				bool bReplicated = ( bMutable ? ReplicateIndexToNodes ( pCluster->m_sName, sIndex, pCluster->m_sUser, dDesc, pServed, 0, *pCluster->m_pSstProgress ) : ReplicateDistIndexToNodes ( pCluster->m_sName, sIndex, pCluster->m_sUser, dDesc ) );
				if ( !bReplicated )
				{
					if ( TlsMsg::HasErr() )
						sphWarning ( "%s", TlsMsg::szError() );
					return false;
				}
			}
		}

		// nodes list might change during alter at the other node
		auto dNewNodes = pCluster->FilterViewNodesByProto ( Proto_e::SPHINX, false );

		// passed fine no join during the alter and the cluster remains same
		if ( !HasNotReadyNodes ( pCluster ) && IsSameVector ( dNodes, dNewNodes ) )
			break;

		sphLogDebugRpl ( "nodes not ready during alter '%s', wait for %d sec before retry %d", pCluster->m_sName.cstr(), iRetryDelay / 1000, iAttempt );
		Threads::Coro::SleepMsec ( iRetryDelay );
		// no need to increase attempt count here as it will be checked on next try
	}

	return true;
}


struct LoadedIndexesClusterCleanup_t
{
	LoadedIndexesClusterCleanup_t ( bool & bAdded, const VecTraits_T<CSphString> & dIndexes, ReplicationClusterRefPtr_c pCluster )
		: m_bAdded ( bAdded )
		, m_dIndexes ( dIndexes )
		, m_pCluster ( pCluster )
	{}
	~LoadedIndexesClusterCleanup_t()
	{
		if ( !m_bAdded )
		{
			m_pCluster->WithWlockedIndexes ( [this] ( auto & hIndexes, auto & hIndexesLoaded )
			{
					for ( const CSphString & sIndex : m_dIndexes )
						hIndexesLoaded.Delete ( sIndex );
			});
		}
	}

	bool & m_bAdded;
	const VecTraits_T<CSphString> & m_dIndexes;
	ReplicationClusterRefPtr_c m_pCluster;
};

// takes the mark of the cluster from the tables which an unfinished ALTER CLUSTER ADD left out of it; keeps the error
static void UnassignNotAdded ( const VecTraits_T<CSphString> & dIndexes, const ReplicationClusterRefPtr_c & pCluster )
{
	CSphString sError;
	TlsMsg::MoveError ( sError );
	for ( const CSphString & sIndex : dIndexes )
		if ( !pCluster->WithRlockedIndexes ( [&sIndex] ( const auto & hIndexes ) { return hIndexes[sIndex]; } ) )
			AssignClusterToIndex ( sIndex, "" );

	TlsMsg::Err ( "%s", sError.scstr() );
}

// cluster ALTER statement that adds index
static bool ClusterAlterAdd ( const CSphString & sCluster, const VecTraits_T<CSphString> & dIndexes )
	EXCLUDES ( g_tClustersLock )
{
	auto pCluster = ClusterByName ( sCluster );
	if ( !pCluster )
		return false;

	if ( !pCluster->IsHealthy() )
		return false;

	// resolve nodes ONCE before indexes loop
	auto dNodes = pCluster->FilterViewNodesByProto ( Proto_e::SPHINX, false );
	VecAgentDesc_t dDesc = GetDescAPINodes ( dNodes, Resolve_e::SLOW );
	if ( TlsMsg::HasErr() )
		return false;

	AT_SCOPE_EXIT ([&pCluster] { pCluster->m_pSstProgress->Finish(); } );
	pCluster->m_pSstProgress->Init ( SstProgress_i::Role_e::DONOR );

	// collect stats for all tables to get correct overall weights
	pCluster->m_pSstProgress->CollectFilesStats ( dIndexes, 0, dDesc.GetLength() );

	// start pushing updates to the all other nodes
	SstProgress_i::StartPushUpdates ( pCluster->m_sName, pCluster->m_sUser, dDesc, pCluster->m_pSstProgress );

	for ( const CSphString & sIndex : dIndexes )
	{
		if ( !SendIndex ( sIndex, pCluster ) )
			return false;
	}

	bool bAdded = false;
	pCluster->WithWlockedIndexes ( [&dIndexes] ( auto & hIndexes, auto & hIndexesLoaded )
	{
		for ( const CSphString & sIndex : dIndexes )
			hIndexesLoaded.Add ( sIndex );
	});
	LoadedIndexesClusterCleanup_t tCleanup ( bAdded, dIndexes, pCluster );

	sphLogDebugRpl ( "alter '%s' adding index '%s'", pCluster->m_sName.cstr(), Vec2Str ( dIndexes ).cstr() );
	RtAccum_t tAcc;
	ReplicationCommand_t * pAddCmd = tAcc.AddCommand ( ReplCmd_e::CLUSTER_ALTER_ADD, Vec2Str ( dIndexes ), sCluster );
	pAddCmd->m_bCheckIndex = false;

	// the tables are marked before the command, as an error of the command itself is lost: RENAME and DROP refuse them from
	// here on, and a table which is gone by now is reported before any node has it in the cluster
	bAdded = AssignClusterToIndexes ( dIndexes, sCluster ) && HandleCmdReplicate ( tAcc );
	sphLogDebugRpl ( "alter '%s' %s index '%s'", pCluster->m_sName.cstr(), ( bAdded ? "added" : "failed to add" ), Vec2Str ( dIndexes ).cstr() );
	if ( !bAdded )
		UnassignNotAdded ( dIndexes, pCluster );

	return bAdded;
}

static bool ClusterAddCheckDistLocals ( const StrVec_t & dLocals, const CSphString & sCluster, const CSphString & sIndex, CSphString & sError )
{
	StringBuilder_c sMissed ( "," );
	StringBuilder_c sNonCluster ( "," );
	StringBuilder_c sWrongCluster ( "," );

	for ( const CSphString & sLocal : dLocals )
	{
		cServedIndexRefPtr_c pServed = GetServed ( sLocal );
		if ( !ServedDesc_t::IsMutable ( pServed ) )
			sMissed += sLocal.cstr();
		else if ( pServed->m_sCluster.IsEmpty() )
			sNonCluster += sLocal.cstr();
		else if ( pServed->m_sCluster!=sCluster )
			sWrongCluster += sLocal.cstr();
	}

	if ( sMissed.IsEmpty() && sNonCluster.IsEmpty() && sWrongCluster.IsEmpty() )
		return true;

	StringBuilder_c sMsg;
	sMsg.Appendf ( "can not add distributed table '%s' into cluster '%s';", sIndex.cstr(), sCluster.cstr() );
	sMsg.StartBlock ( "; " );
	if ( !sMissed.IsEmpty() )
		sMsg.Appendf ( "has unknown local tables: %s", sMissed.cstr() );
	if ( !sNonCluster.IsEmpty() )
		sMsg.Appendf ( "has tables not in the cluster: %s", sNonCluster.cstr() );
	if ( !sWrongCluster.IsEmpty() )
		sMsg.Appendf ( "has tables in the other cluster: %s", sNonCluster.cstr() );
	sMsg.FinishBlock();

	sError = sMsg.cstr();
	return false;
}

// cluster ALTER statement
bool ClusterAlter ( const CSphString & sCluster, StrVec_t& dIndexes, bool bAdd, CSphString & sError )
{
	dIndexes.Uniq();

	Threads::ScopedCoroMutex_t tClusterLock { g_tClusterOpsLock };
	{
		for ( const CSphString & sIndex : dIndexes )
		{
			cServedIndexRefPtr_c pServed = GetServed ( sIndex );
			bool bMutable = ServedDesc_t::IsMutable ( pServed );
			cDistributedIndexRefPtr_t pDist ( !bMutable ? GetDistr ( sIndex ) : nullptr );
			if ( !bMutable && !pDist )
			{
				sError.SetSprintf ( "unknown or wrong type of table '%s'", sIndex.cstr() );
				return false;
			}

			const CSphString & sIndexCluster = ( bMutable ? pServed->m_sCluster : pDist->m_sCluster );
			if ( bAdd )
			{
				if ( !sIndexCluster.IsEmpty() )
				{
					sError.SetSprintf ( "table '%s' is already part of cluster '%s'", sIndex.cstr(), sIndexCluster.cstr() );
					return false;
				}
				// all local indexes should be part of the cluster too
				if ( pDist && !ClusterAddCheckDistLocals ( pDist->m_dLocal, sCluster, sIndex, sError ) )
					return false;
			} else
			{
				if ( sIndexCluster.IsEmpty() )
				{
					sError.SetSprintf ( "table '%s' is not in cluster '%s'", sIndex.cstr(), sCluster.cstr() );
					return false;
				}
			}
		}
	}

	if ( !g_bReplicationStarted )
	{
		sError.SetSprintf ( "can not ALTER cluster '%s': %s", sCluster.cstr(), g_sReplicationStartError.cstr() );
		return false;
	}

	bool bOk = false;
	if ( bAdd )
		bOk = ClusterAlterAdd ( sCluster, dIndexes );
	else
		bOk = ClusterAlterDrop ( sCluster, dIndexes );

	TlsMsg::MoveError ( sError );
	bOk &= SaveConfigInt ( sError );

	return bOk;
}

/////////////////////////////////////////////////////////////////////////////
// SST
/////////////////////////////////////////////////////////////////////////////

bool IsSameVector ( StrVec_t & dSrc, StrVec_t & dDst )
{
	if ( dSrc.GetLength()!=dDst.GetLength() )
		return false;

	dSrc.Sort();
	dDst.Sort();

	ARRAY_FOREACH ( i, dSrc )
	{
		if ( dSrc[i]!=dDst[i] )
			return false;
	}

	return true;
}

bool AddLoadedIndexIntoCluster ( const CSphString & sCluster, const CSphString & sIndex )
{
	auto pCluster = ClusterByName ( sCluster );
	if ( !pCluster )
		return false;

	pCluster->WithWlockedIndexes ( [&sIndex] ( auto & hIndexes, auto & hIndexesLoaded ) { hIndexesLoaded.Add ( sIndex ); });
	return true;
}

// send local indexes to remote nodes via API
bool SendClusterIndexes ( ReplicationCluster_t * pCluster, const CSphString & sNode, uint64_t uJoinId, bool bBypass, const Wsrep::GlobalTid_t & tStateID, bool & bOutOfDate )
{
	auto dDesc = GetDescAPINodes ( ParseNodesFromString ( sNode ), Resolve_e::SLOW );
	if ( dDesc.IsEmpty() )
	{
		if ( TlsMsg::HasErr() )
			TlsMsg::Err ( "%s invalid node, error: %s", sNode.cstr(), TlsMsg::MoveToString().cstr() );
		else
			TlsMsg::Err ( "%s invalid node", sNode.cstr() );
		return false;
	}

	auto dIndexes = pCluster->GetIndexes();

	sphLogDebugRpl ( "SendClusterIndexes '%s' to '%s': state gtid %s, current gtid %s, indexes %d '%s'...'%s', bypass %d", pCluster->m_sName.cstr(), sNode.cstr(), Wsrep::Gtid2Str ( tStateID ).cstr(), Wsrep::Gtid2Str ( pCluster->m_tGtid ).cstr(), dIndexes.GetLength(), ( dIndexes.GetLength() ? dIndexes.First().cstr() : "" ), ( dIndexes.GetLength() ? dIndexes.Last().cstr() : "" ), (int)bBypass );

	ClusterSyncedRequest_t tSyncedRequest;
	tSyncedRequest.m_sCluster = pCluster->m_sName;
	tSyncedRequest.m_tGtid = tStateID;
	tSyncedRequest.m_iFilesSeqNo = pCluster->m_iFilesSeqNo;
	tSyncedRequest.m_dIndexes = dIndexes;
	tSyncedRequest.m_bIst = bBypass;
	tSyncedRequest.m_uJoinId = uJoinId;

	if ( bBypass )
		return SendClusterSynced ( dDesc, tSyncedRequest, pCluster->m_sUser, bOutOfDate );

	// a marked node waits for its own rejoin: its tables lack rows of the cluster, so it must not donate them
	if ( pCluster->LacksRows() )
	{
		tSyncedRequest.m_bSendFilesSuccess = false;
		tSyncedRequest.m_sMsg = "the donor lacks rows of the cluster, join again from another node";
		SendClusterSynced ( dDesc, tSyncedRequest, pCluster->GetUserSnapshot(), bOutOfDate );
		return TlsMsg::Err ( "refused to donate SST to '%s': %s", sNode.cstr(), tSyncedRequest.m_sMsg.cstr() );
	}

	AT_SCOPE_EXIT ([&pCluster] { pCluster->m_pSstProgress->Finish(); } );
	pCluster->m_pSstProgress->Init ( SstProgress_i::Role_e::DONOR );
	SstProgress_i::StartPushUpdates ( pCluster->m_sName, pCluster->m_sUser, dDesc, pCluster->m_pSstProgress );

	bool bSentOk = true;
	int iAttempt = 0;
	while ( true )
	{
		sphLogDebugRpl ( "sending cluster '%s' indexes %d '%s'...'%s'", pCluster->m_sName.cstr(), dIndexes.GetLength(), ( dIndexes.GetLength() ? dIndexes.First().cstr() : "" ), ( dIndexes.GetLength() ? dIndexes.Last().cstr() : "" ) );

		pCluster->m_pSstProgress->CollectFilesStats ( dIndexes, iAttempt, dDesc.GetLength() );

		for ( const CSphString & sIndex : dIndexes )
		{
			cServedIndexRefPtr_c pServed = GetServed ( sIndex );
			bool bMutable = ServedDesc_t::IsMutable ( pServed );
			cDistributedIndexRefPtr_t pDist ( !bMutable ? GetDistr ( sIndex ) : nullptr );
			if ( !bMutable && !pDist )
			{
				bSentOk = false;
				sphWarning ( "unknown or wrong table '%s'", sIndex.cstr() );
				continue;
			}

			pCluster->m_pSstProgress->SetTable ( sIndex );

			bool bReplicated = ( bMutable ? ReplicateIndexToNodes ( pCluster->m_sName, sIndex, pCluster->m_sUser, dDesc, pServed, uJoinId, *pCluster->m_pSstProgress ) : ReplicateDistIndexToNodes ( pCluster->m_sName, sIndex, pCluster->m_sUser, dDesc ) );
			if ( !bReplicated )
			{
				sphWarning ( "%s", TlsMsg::szError() );
				bSentOk = false;
				break;
			}

			if ( TlsMsg::HasErr() )
				sphWarning ( "%s", TlsMsg::szError() );
		}

		// index list could have changed due to alter at the other node
		auto dNewIndexes = pCluster->GetIndexes();
		if ( dNewIndexes.GetLength() )
			sphLogDebugRpl ( "sent cluster '%s' indexes %d '%s'...'%s'", pCluster->m_sName.cstr(), dNewIndexes.GetLength(), dNewIndexes.First().cstr(), dNewIndexes.Last().cstr() );

		if ( IsSameVector ( dIndexes, dNewIndexes ) )
			break;

		sphLogDebugRpl ( "index list changed during donate '%s' to '%s'", pCluster->m_sName.cstr(), sNode.cstr() );
		// FIXME!!! send only new indexes but loads all cluster indexes
		dIndexes = dNewIndexes;
		iAttempt++;
	}

	tSyncedRequest.m_dIndexes = dIndexes;
	tSyncedRequest.m_iFilesSeqNo = pCluster->m_iFilesSeqNo;
	tSyncedRequest.m_bSendFilesSuccess = bSentOk;
	tSyncedRequest.m_sMsg = TlsMsg::MoveToString();
	// on shutdown a request to the agents never completes
	if ( sphInterrupted() )
		return TlsMsg::Err ( "daemon shutdown" );
	bool bSyncOk = SendClusterSynced ( dDesc, tSyncedRequest, pCluster->m_sUser, bOutOfDate );
	return bSentOk && bSyncOk;
}

// the reason goes into the cluster error at once: JOIN CLUSTER and the next rejoin attempt read it when the receiver ends,
// so a branch that cancels the transfer refuses before the cancel
static void RefuseClusterSynced ( const ClusterSyncedRequest_t & tCmd, ClusterSyncedReply_t & tReply, Str_t sReason, const char * szClient )
{
	tReply.m_bAccepted = false;
	tReply.m_sReason = CSphString ( sReason );
	ReportClusterError ( tCmd.m_sCluster, tReply.m_sReason, szClient, E_CLUSTER::SYNCED );
}

// callback at remote node for CLUSTER_SYNCED to pick up received indexes then call Galera sst_received
bool ClusterSynced ( const ClusterSyncedRequest_t & tCmd, ClusterSyncedReply_t & tReply, const char * szClient ) EXCLUDES ( g_tClustersLock )
{
	sphLogDebugRpl ( "join sync '%s', gtid %s, files seqno " INT64_FMT ", sent %s, tables %d, ist %d, %s", tCmd.m_sCluster.cstr(), Wsrep::Gtid2Str ( tCmd.m_tGtid ).cstr(), tCmd.m_iFilesSeqNo, ( tCmd.m_bSendFilesSuccess ? "ok" : "failed" ), tCmd.m_dIndexes.GetLength(), (int)tCmd.m_bIst, tCmd.m_sMsg.scstr() );

	auto pCluster = ClusterByName ( tCmd.m_sCluster );
	if ( !pCluster )
		return false;

	// an answer to an earlier join must not end, mark or feed the present one
	if ( !CheckJoinId ( tCmd.m_sCluster, tCmd.m_uJoinId ) )
	{
		tReply.m_bOutOfDate = true;
		RefuseClusterSynced ( tCmd, tReply, FromStr ( TlsMsg::MoveToString() ), szClient );
		return true;
	}

	// a cluster object replaced by a rejoin has no provider until it starts
	if ( !pCluster->m_pProvider )
	{
		RefuseClusterSynced ( tCmd, tReply, FROMS ( "cluster is not started" ), szClient );
		return true;
	}

	if ( tCmd.m_bIst )
	{
		// Galera here lost its state to a forced SST and can not ask for IST: a late donor retry of an earlier join
		if ( pCluster->m_bGaleraStateErased.load ( std::memory_order_acquire ) )
		{
			RefuseClusterSynced ( tCmd, tReply, FROMS ( "stale IST request, the node state was erased for SST" ), szClient );
			return true;
		}

		// the node missed a command whose replay needs table files: IST can not bring it, rejoin by full SST
		int64_t iLocalFilesSeqNo = pCluster->m_iFilesSeqNo;
		if ( CheckForceSst ( *pCluster, tCmd.m_iFilesSeqNo ) )
		{
			CSphString sReason;
			if ( pCluster->m_bLacksRows )
				sReason = "this node lacks rows of the cluster, rejoining by SST";
			else
				sReason.SetSprintf ( "files seqno " INT64_FMT " differs from donor files seqno " INT64_FMT " on IST, rejoining by SST", iLocalFilesSeqNo, tCmd.m_iFilesSeqNo );

			// mark and refuse before the cancel: the receiver ends right after it and checks the mark
			pCluster->m_bRejoinNeeded.store ( true, std::memory_order_release );
			RefuseClusterSynced ( tCmd, tReply, FromStr ( sReason ), szClient );
			Wsrep::GlobalTid_t tCancelGtid = tCmd.m_tGtid;
			tCancelGtid.m_iSeqNo = Wsrep::WRONG_SEQNO;
			pCluster->m_pProvider->SstReceived ( tCancelGtid, -ECANCELED );
			pCluster->m_bWorkerActive.WaitForMs ( [] ( bool bActive ) { return !bActive; }, ReplicationSstQueryTimeout() );
			return true;
		}
	}

	if ( !tCmd.m_bSendFilesSuccess )
	{
		if ( tCmd.m_sMsg.IsEmpty() )
			TlsMsg::Err ( "donor failed to send files" );
		else
			TlsMsg::Err ( tCmd.m_sMsg );
	}

	Wsrep::GlobalTid_t tGtid {}; // by default is 'UNDEFINED'
	bool bValid = ( tCmd.m_bSendFilesSuccess && tCmd.m_tGtid != tGtid );

	if ( bValid )
		bValid &= ReplicatedIndexes ( tCmd.m_dIndexes, tCmd.m_sCluster, tCmd.m_iFilesSeqNo );

	tGtid = tCmd.m_tGtid;
	int iRes = 0;
	if ( !bValid )
	{
		tGtid.m_iSeqNo = Wsrep::WRONG_SEQNO;
		iRes = -ECANCELED;
		CSphString sReason = TlsMsg::HasErr() ? TlsMsg::szError() : "state transfer refused";
		// nobody else tries again after a broken transfer; a JOIN CLUSTER which waits reports it itself.
		// Marked before the cancel: the receiver ends right after it and checks the mark
		if ( pCluster->GetState()==ClusterState_e::JOINING && !pCluster->m_bStatementWaits )
			pCluster->m_bRejoinNeeded.store ( true, std::memory_order_release );
		RefuseClusterSynced ( tCmd, tReply, FromStr ( sReason ), szClient );
	}

	if ( !iRes )
		pCluster->m_tmStateAnswered = sphMicroTimer();
	pCluster->m_pProvider->SstReceived ( tGtid, iRes );
	if ( !bValid )
	{
		// reply after this node left the group: a failed transfer the donor reports while the joiner is still
		// in the group makes Galera here abort ("Will never receive state")
		pCluster->m_bWorkerActive.WaitForMs ( [] ( bool bActive ) { return !bActive; }, ReplicationSstQueryTimeout() );
	}
	return true;
}

// validate that SphinxQL statement could be run for this cluster:index
bool ValidateClusterStatement ( const CSphString & sIndexName, const CSphString & sIndexCluster, const CSphString & sStmtCluster, bool bHTTP )
{
	if ( sIndexCluster==sStmtCluster )
		return true;

	if ( sIndexCluster.IsEmpty() )
		return TlsMsg::Err ( "table '%s' is not in any cluster, use just '%s'", sIndexName.cstr(), sIndexName.cstr() );

	if ( !bHTTP )
		return TlsMsg::Err ( "table '%s' is a part of cluster '%s', use '%s:%s'", sIndexName.cstr(), sIndexCluster.cstr(), sIndexCluster.cstr(), sIndexName.cstr() );

	return TlsMsg::Err( R"(table '%s' is a part of cluster '%s', use "cluster":"%s" and "table":"%s" properties)", sIndexName.cstr(), sIndexCluster.cstr(), sIndexCluster.cstr(), sIndexName.cstr() );
}

bool ValidateClusterStatement ( const CSphString & sIndexName, const ServedDesc_t & tDesc, const CSphString & sStmtCluster, bool bHTTP )
{
	return ValidateClusterStatement ( sIndexName, tDesc.m_sCluster, sStmtCluster, bHTTP );
}

std::optional<CSphString> IsPartOfCluster ( const ServedDesc_t * pDesc )
{
	assert ( pDesc );
	if ( !pDesc->m_sCluster.IsEmpty() )
		return pDesc->m_sCluster;
	return {};
}

// a change which every member has to see is refused unless the cluster is whole
bool CheckClusterAllAlive ( const CSphString & sCluster, const char * szRefused, CSphString & sError )
{
	auto pCluster = ClusterByName ( sCluster, nullptr );
	if ( !pCluster || !pCluster->m_pProvider )
		sError.SetSprintf ( "cluster '%s' is not started", sCluster.cstr() );
	else if ( !pCluster->IsPrimary() )
		sError.SetSprintf ( "cluster '%s' is not in primary view (status='%s'): refusing to %s — retry when the cluster is fully synced", sCluster.cstr(), Wsrep::GetViewStatus ( pCluster->m_eStatus ), szRefused );
	else if ( pCluster->GetState()!=ClusterState_e::SYNCED )
		sError.SetSprintf ( "cluster '%s' local node is not synced (node_state='%s'): refusing to %s — retry when the cluster is fully synced", sCluster.cstr(), pCluster->szState(), szRefused );
	else if ( pCluster->m_iSize<pCluster->m_dClusterNodes.GetLength() )
		sError.SetSprintf ( "cluster '%s' has unreachable members (%d of %d alive): refusing to %s — retry when the cluster is fully synced", sCluster.cstr(), pCluster->m_iSize, pCluster->m_dClusterNodes.GetLength(), szRefused );
	else
		return true;

	return false;
}

std::optional<ClusterStatus_t> ClusterGetStatus ( const CSphString & sCluster )
{
	auto pCluster = ClusterByName ( sCluster, nullptr );
	if ( !pCluster )
		return std::nullopt;

	ClusterStatus_t tStatus;
	ClusterState_e eState = pCluster->GetState();
	tStatus.m_bSynced = pCluster->IsPrimary() && IsSyncedOrDonor ( eState );
	tStatus.m_bStarting = eState==ClusterState_e::JOINING || pCluster->m_bRejoinDue || pCluster->m_iRejoinAttempts>0;
	int64_t tmOut = pCluster->m_tmOutOfPrimary;
	tStatus.m_iOutOfPrimaryUs = tmOut ? sphMicroTimer()-tmOut : 0;
	tStatus.m_bLacksRows = pCluster->LacksRows();
	const Wsrep::GlobalTid_t tPosition = pCluster->m_pProvider ? GetClusterPosition ( *pCluster ) : ReadSavedPosition ( *pCluster, tStatus.m_bLastToLeave );
	tStatus.m_iSeqNo = tPosition.m_iSeqNo;
	tStatus.m_tUuid = tPosition.m_tUuid;
	// it has nothing which its donor lacks, so it need not be waited for; unless it has rows of its own to lose
	tStatus.m_bNoState = AwaitsState ( *pCluster ) && !tStatus.m_bLacksRows;
	// a node which lacks rows and waits for a SST has erased its position
	if ( tStatus.m_bLacksRows && !tStatus.m_bSynced && pCluster->m_iSeqNoBeforeErase>=0 )
		tStatus.m_iSeqNo = pCluster->m_iSeqNoBeforeErase;
	pCluster->FillViews ( tStatus );
	return tStatus;
}


bool ClusterHasAllWrites ( const CSphString & sCluster )
{
	auto pCluster = ClusterByName ( sCluster, nullptr );
	return pCluster && pCluster->IsPrimary() && IsSyncedOrDonor ( pCluster->GetState() )
		&& !pCluster->LacksRows();
}


bool CheckClusterIsHealthy ( const CSphString & sCluster )
{
	auto pCluster = ClusterByName ( sCluster );
	return pCluster && pCluster->IsHealthy();
}


StrVec_t ClusterGetNames() EXCLUDES ( g_tClustersLock )
{
	StrVec_t dNames;
	Threads::SccRL_t tLock ( g_tClustersLock );
	for ( const auto & tCluster : g_hClusters )
		dNames.Add ( tCluster.first );

	return dNames;
}


bool IsClusterStarted ( const CSphString & sCluster )
{
	auto pCluster = ClusterByName ( sCluster );
	return pCluster && pCluster->m_pProvider;
}


// A second primary of a cluster which another node runs or starts would split it. A node which has later writes of the
// cluster is stopped by Galera when it joins one started here, again after each restart, so the cluster has to be started
// there. A node which does not answer can not be asked
bool CheckClusterCanStartHere ( const CSphString & sCluster, bool & bNewHistory, bool bJoiningAllowed )
{
	bNewHistory = false;
	auto pCluster = ClusterByName ( sCluster );
	if ( !pCluster )
		return false;

	const bool bAwaitsState = AwaitsState ( *pCluster );
	const Wsrep::GlobalTid_t tHere = GetClusterPosition ( *pCluster );
	StrVec_t dSilent, dUnknown, dOtherHistory;
	CSphString sAhead;
	bool bCompared = false;
	int64_t iAhead = tHere.m_iSeqNo;

	// one node at a time, as a reply names the node and not the address which was asked
	ClusterDesc_t tAsk = CopyClusterDesc ( *pCluster );
	const StrVec_t dNodes = tAsk.m_dClusterNodes; // the list of the cluster may change while a node is asked
	for ( const CSphString & sNode : dNodes )
	{
		if ( sNode==szIncomingProto() )
			continue;

		tAsk.m_dClusterNodes.Resize ( 0 );
		tAsk.m_dClusterNodes.Add ( sNode );
		ClusterNodesStatesVec_t dStates = GetStatesFromRemotes ( tAsk );
		TlsMsg::ResetErr();

		if ( dStates.IsEmpty() )
		{
			dSilent.Add ( sNode );
			continue;
		}

		const RemoteNodeClusterState_t & tState = dStates[0];
		// it waits for the data as well, or for this node: it neither runs the cluster nor has anything to compare
		if ( tState.m_bAwaitsState )
			continue;
		// else it has the data, whether or not it knows its position; a node without the cluster has no name in it
		if ( bAwaitsState && !tState.m_sNode.IsEmpty() )
			return TlsMsg::Err ( "cluster '%s': this node waits for the data of the cluster, which node %s has: run the statement there", sCluster.cstr(), sNode.cstr() );
		if ( IsSyncedOrDonor ( tState.m_eState ) || ( !bJoiningAllowed && tState.m_eState==ClusterState_e::JOINING ) )
			return TlsMsg::Err ( "cluster '%s' is running or starting on node %s: run the statement there, or join it from this node", sCluster.cstr(), sNode.cstr() );

		// a node which does not have the cluster has no name in it, and no writes of it either
		if ( tState.m_sNode.IsEmpty() )
			continue;

		bCompared = true;
		if ( tState.m_tPosition.m_iSeqNo<0 )
			dUnknown.Add ( sNode );
		else if ( tHere.m_iSeqNo>=0 && tState.m_tPosition.m_tUuid!=tHere.m_tUuid )
			dOtherHistory.Add ( sNode );
		else if ( tState.m_tPosition.m_iSeqNo>iAhead )
		{
			sAhead = sNode;
			iAhead = tState.m_tPosition.m_iSeqNo;
		}
	}

	if ( !sAhead.IsEmpty() && tHere.m_iSeqNo<0 )
		return TlsMsg::Err ( "cluster '%s': the position of this node is not known, and node %s has one (" INT64_FMT "): start the cluster there", sCluster.cstr(), sAhead.cstr(), iAhead );
	if ( !sAhead.IsEmpty() )
		return TlsMsg::Err ( "cluster '%s': node %s has later writes (" INT64_FMT ") than this node (" INT64_FMT "): start the cluster there", sCluster.cstr(), sAhead.cstr(), iAhead, tHere.m_iSeqNo );

	// The copies of a shard cluster are the daemon's, and no option starts just one of them: it is started from the node
	// the administrator chose, unless that node has less by all which can be compared
	if ( !IsShardClusterName ( sCluster ) )
	{
		// with nobody to compare with, the position of this node does not matter
		if ( tHere.m_iSeqNo<0 && bCompared )
			dUnknown.Add ( szIncomingProto() );
		if ( !dUnknown.IsEmpty() )
			return TlsMsg::Err ( "cluster '%s': can not tell which node has the latest writes, as the position of %s is not known. Start the node which was stopped last with --new-cluster-force", sCluster.cstr(), Vec2Str ( dUnknown ).cstr() );

		if ( !dOtherHistory.IsEmpty() )
			return TlsMsg::Err ( "cluster '%s': %s has another history of the cluster, whose writes can not be compared with those of this node and would be lost here. Start the node whose data is wanted with --new-cluster-force", sCluster.cstr(), Vec2Str ( dOtherHistory ).cstr() );
	}

	for ( const auto & sNode : dUnknown )
		dSilent.Add ( sNode );
	for ( const auto & sNode : dOtherHistory )
		dSilent.Add ( sNode );

	// Nothing else could start the cluster from what is left of it when nobody who answers has the data
	if ( bAwaitsState && dNodes.GetLength()>1 )
		sphWarning ( "cluster '%s': this node was still waiting for the data of the cluster: its copy may lack writes, and may be incomplete", sCluster.cstr() );

	bNewHistory = !dSilent.IsEmpty();
	if ( bNewHistory )
		sphWarning ( "cluster '%s' is started from this node with a new history, as it can not be compared with %s: the writes which only such a node has are dropped when it takes the data of the cluster. To keep them, start the cluster from that node instead", sCluster.cstr(), Vec2Str ( dSilent ).cstr() );

	return true;
}


// A second primary of a cluster would split it. So none is started while another member has the cluster primary, and a
// member which does not answer must be one which could not form a primary without this node
static bool CheckNoOtherPrimary ( const ReplicationCluster_t & tCluster, const ClusterStatus_t & tBefore )
{
	// the members which vanished from the last primary view of this node have no majority when they are half or less
	StrVec_t dVanished;
	for ( const CSphString & sMember : tBefore.m_dPrimaryView )
		if ( !tBefore.m_dView.Contains ( sMember ) )
			dVanished.Add ( sMember );
	bool bMinority = !tBefore.m_dPrimaryView.IsEmpty() && 2*dVanished.GetLength()<=tBefore.m_dPrimaryView.GetLength();

	// one member at a time, as a reply names the node and not the address which was asked
	ClusterDesc_t tAsk = CopyClusterDesc ( tCluster );
	const StrVec_t dMembers = tAsk.m_dClusterNodes; // the list of the cluster may change while a member is asked
	for ( const CSphString & sNode : dMembers )
	{
		if ( sNode==szIncomingProto() )
			continue;

		tAsk.m_dClusterNodes.Resize ( 0 );
		tAsk.m_dClusterNodes.Add ( sNode );
		ClusterNodesStatesVec_t dStates = GetStatesFromRemotes ( tAsk );
		TlsMsg::ResetErr();

		if ( dStates.IsEmpty() )
		{
			if ( !bMinority || !dVanished.Contains ( sNode ) )
				return TlsMsg::Err ( "cluster '%s' is closed and not started: node %s does not answer and may run it", tCluster.m_sName.cstr(), sNode.cstr() );
		} else if ( IsSyncedOrDonor ( dStates[0].m_eState ) )
			return TlsMsg::Err ( "cluster '%s' is closed and not started: node %s runs it", tCluster.m_sName.cstr(), sNode.cstr() );
	}
	return true;
}


// The provider refuses pc.bootstrap, or accepts it to no effect, while it is held in a change of the view which never
// ends. Closes the cluster on this node and starts it anew from here, as one which did not start. The saved position must
// not be older than the one the running provider had, else the cluster stays closed: a start from it would lose writes
static bool RestartClusterProvider ( const CSphString & sCluster, bool bAskedNewHistory ) EXCLUDES ( g_tClustersLock )
{
	bool bNewHistory = false;
	{
		Threads::ScopedCoroMutex_t tClusterLock { g_tClusterOpsLock };
		TlsMsg::ResetErr();

		ReplicationClusterRefPtr_c pOld = ClusterByName ( sCluster );
		if ( !pOld || !pOld->m_pProvider || pOld->IsExiting() )
			return TlsMsg::Err ( "cluster '%s' was changed meanwhile, retry later", sCluster.cstr() );

		// the view change which refused pc.bootstrap may have ended meanwhile
		if ( pOld->IsPrimary() && IsSyncedOrDonor ( pOld->GetState() ) )
			return true;

		// before the provider is closed: a refusal changes nothing
		if ( !CheckClusterCanStartHere ( sCluster, bNewHistory, true ) )
			return false;

		// a node which waited for the data has no position to compare: the statement allows it only when nobody has the data
		const bool bAwaitedState = AwaitsState ( *pOld );
		ClusterStatus_t tBefore;
		pOld->FillViews ( tBefore );
		int64_t iSeqNo = GetLastCommitted ( *pOld->m_pProvider );
		const Wsrep::UUID_t tUuid = GetStateUuid ( *pOld->m_pProvider );
		pOld->DisconnectAndDeleteProvider();
		pOld->m_bWorkerActive.Wait ( [] ( bool bWorking ) { return !bWorking; } );

		// the new object has no provider: a closed cluster, which is what a crash from here on leaves too
		ClusterDesc_t tDesc = CopyClusterDesc ( *pOld );
		ReplicationClusterRefPtr_c pNew;
		if ( ReplaceClusterObject ( std::move ( pOld ), std::move ( tDesc ), 0, pNew )!=Rejoin_e::DONE )
			return TlsMsg::HasErr() ? false : TlsMsg::Err ( "cluster '%s' was removed meanwhile", sCluster.cstr() );
		pNew->SetState ( ClusterState_e::CLOSED );
		// the end of the receiver which was just closed may have asked for a rejoin, which would undo the start
		pNew->m_bRejoinDue = false;
		// the position of the object, which a clean stop keeps
		RplBinlog()->OnClusterLoad ( *pNew );

		// what the start is going to use. A provider which never got a state from the others may have no position of its own
		bool bLastToLeave = false;
		const Wsrep::GlobalTid_t tSaved = ReadSavedPosition ( *pNew, bLastToLeave );
		if ( !bAwaitedState && ( tSaved.m_iSeqNo<0 || tSaved.m_iSeqNo<iSeqNo ) )
			return TlsMsg::Err ( "cluster '%s' is closed and not started: its provider was at write " INT64_FMT ", the saved position is " INT64_FMT, sCluster.cstr(), iSeqNo, tSaved.m_iSeqNo );
		if ( !bAwaitedState && tUuid!=Wsrep::UUID_t {} && tUuid!=tSaved.m_tUuid )
			return TlsMsg::Err ( "cluster '%s' is closed and not started: the saved position is of another history than the one of its provider", sCluster.cstr() );
		sphInfo ( "cluster '%s': starting it anew from write " INT64_FMT ", its provider was at " INT64_FMT, sCluster.cstr(), tSaved.m_iSeqNo, iSeqNo );

		// a new history was asked for as members did not answer: they are taken to be gone, as for a cluster which did not
		// start. A member which answers and runs the cluster was refused above
		if ( !bAskedNewHistory && !CheckNoOtherPrimary ( *pNew, tBefore ) )
			return false;
	}
	// by its own finding a shard cluster keeps its history: who may restart it, and whose copies stay current, is
	// recorded by its tables. A new one asked for by the statement is for a node which may lack writes of it
	if ( !StartClusterAsPrimary ( sCluster, bAskedNewHistory || ( bNewHistory && !IsShardClusterName ( sCluster ) ) ) )
		return false;

	// Galera may still count the other members to the primary component of the provider which was closed here, and such a
	// member joins no other. The leader makes a member of a shard cluster which stays out join again
	if ( !IsShardClusterName ( sCluster ) )
		sphWarning ( "cluster '%s': restart a node which stays non-primary, it may not join by itself", sCluster.cstr() );
	return true;
}


// how long a primary view is waited for after the provider was told to make one from this node
static constexpr int64_t BOOTSTRAP_WAIT_MS = 10000;
static constexpr int BOOTSTRAP_CHECK_MS = 100;

static bool WaitBootstrapped ( const CSphString & sCluster )
{
	const int64_t tmEnd = sphMicroTimer() + BOOTSTRAP_WAIT_MS*1000;
	while ( true )
	{
		{
			auto pCluster = ClusterByName ( sCluster, nullptr );
			if ( !pCluster )
				return false;
			if ( pCluster->IsPrimary() && IsSyncedOrDonor ( pCluster->GetState() ) )
				return true;
		}
		if ( sphInterrupted() || sphMicroTimer()>tmEnd )
			return false;
		Threads::Coro::SleepMsec ( BOOTSTRAP_CHECK_MS );
	}
}


bool ClusterBootstrap ( const CSphString & sCluster, bool bNewHistory )
{
	bool bStarted = false;
	bool bAccepted = false;
	{
		auto pCluster = ClusterByName ( sCluster );
		if ( !pCluster )
			return false;
		bStarted = pCluster->m_pProvider!=nullptr;
		if ( bStarted )
			sphInfo ( "cluster '%s' has no majority, restarting it from this node", sCluster.cstr() );
		// pc.bootstrap keeps the history: for a new one the provider has to be started anew
		if ( bStarted && !bNewHistory )
		{
			// only for now: an option which is saved would make each start of the daemon bootstrap the cluster
			bAccepted = pCluster->m_pProvider->OptionsSet ( "pc.bootstrap", "1" );
			// the data of this node is the data of the cluster from now on: a rejoin which was due would replace it
			if ( bAccepted )
				pCluster->m_bRejoinDue = false;
			else
				sphWarning ( "cluster '%s': pc.bootstrap refused (%s), closing the cluster and starting it anew from this node", sCluster.cstr(), TlsMsg::szError() );
		}
	}
	if ( !bStarted )
		return StartClusterAsPrimary ( sCluster, bNewHistory );

	// accepted is not done: with a member whose state is not complete, the change of the view ends with no primary view
	if ( bAccepted )
	{
		if ( WaitBootstrapped ( sCluster ) )
			return true;
		if ( sphInterrupted() )
			return TlsMsg::Err ( "daemon shutdown" );
		sphWarning ( "cluster '%s': no primary view after pc.bootstrap, closing the cluster and starting it anew from this node", sCluster.cstr() );
	}
	return RestartClusterProvider ( sCluster, bNewHistory );
}


// API addresses of the nodes which are in the cluster now
StrVec_t ClusterGetViewApiNodes ( const CSphString & sCluster )
{
	auto pCluster = ClusterByName ( sCluster, nullptr );
	return pCluster ? pCluster->FilterViewNodesByProto ( Proto_e::SPHINX, false ) : StrVec_t();
}

// return set of nodes for given cluster (both, clusternodes and viewnodes)
StrVec_t ClusterGetAllNodes ( const CSphString & sCluster ) EXCLUDES ( g_tClustersLock )
{
	TlsMsg::Err();
	auto pCluster = ClusterByName ( sCluster );
	if ( !pCluster )
		return {};

	// send back view nodes of cluster - as list of actual nodes
	sph::StringSet hNodes;
	for_each ( pCluster->GetViewNodes(), [&hNodes] ( const auto& sNode ) { hNodes.Add ( sNode ); } );
	for_each ( pCluster->m_dClusterNodes, [&hNodes] ( const auto& sNode ) { hNodes.Add ( sNode ); } );
	// a start may take another port, and a node which had no view since then knows old ones only, never its own of now:
	// without it the node which asks may not find this one. By the port: two nodes which start at once ask each other
	// before either has a provider, and Galera keeps trying an address
	const int iPort = pCluster->m_iListenPort;
	if ( iPort>0 )
		hNodes.Add ( SphSprintf ( "%s:%d:replication", szIncomingIP(), iPort ) );
	StrVec_t dNodes;
	for_each ( hNodes, [&dNodes] ( const auto& tNode ) { dNodes.Add ( tNode.first ); } );
	return dNodes;
//	return FilterNodesByProto ( dNodes, Proto_e::REPLICATION );
}

// cluster ALTER statement that updates nodes option from view nodes at all nodes at cluster
bool ClusterAlterUpdate ( const CSphString & sCluster, const CSphString & sUpdate, const CSphString & sValue, CSphString & sError )
{
	Threads::ScopedCoroMutex_t tClusterLock { g_tClusterOpsLock };
	TlsMsg::ResetErr();

	bool bOk = false;
	if ( sUpdate=="nodes" )
	{
		bOk = DoClusterAlterUpdate ( sCluster, sUpdate, NODES_E::VIEW );
	} else if ( sUpdate=="user" )
	{
		if ( sValue.IsEmpty() )
			bOk = TlsMsg::Err ( "invalid cluster user in UPDATE statement" );
		else
		{
			RtAccum_t tAcc;
			ReplicationCommand_t * pCmd = tAcc.AddCommand ( ReplCmd_e::CLUSTER_ALTER_UPDATE_USER, sValue, sCluster );
			pCmd->m_bCheckIndex = false;
			bOk = HandleCmdReplicate ( tAcc );
		}
	} else
		bOk = TlsMsg::Err ( "unhandled statement, only UPDATE nodes or UPDATE user are supported, got '%s'", sUpdate.cstr() );

	TlsMsg::MoveError ( sError );
	return bOk;
}

bool DoClusterAlterUpdate ( const CSphString & sCluster, const CSphString & sUpdate, NODES_E eNodes ) EXCLUDES ( g_tClustersLock )
{
	TlsMsg::ResetErr();
	if ( sUpdate!="nodes" )
		return TlsMsg::Err ( "unhandled statement, only UPDATE nodes are supported, got '%s'", sUpdate.cstr() );

	auto pCluster = ClusterByName ( sCluster );
	if ( !pCluster || !pCluster->IsHealthy() )
		return false;

	// need to update all VIEW nodes - not cluster set nodes
	StrVec_t dNodes;

	// local nodes update
	bool bOk = ClusterUpdateNodes ( sCluster, eNodes );
	dNodes = pCluster->m_dClusterNodes;

	if ( dNodes.IsEmpty() )
		return false;

	// remote nodes update after locals updated
	if ( !SendClusterUpdateNodes ( sCluster, pCluster->m_sUser, eNodes, dNodes ) )
	{
		sphWarning ( "cluster %s nodes update error %s", sCluster.cstr(), TlsMsg::szError() );
		TlsMsg::ResetErr();
	}

	return bOk;
}

static uint64_t CalcNodesHash ( const StrVec_t & dNodes )
{
	uint64_t uRes = SPH_FNV64_SEED;
	dNodes.for_each ( [&uRes] ( const auto & sNode ) { uRes = sphFNV64cont ( sNode.cstr(), uRes ); } );
	return uRes;
}

static bool ApplyClusterNodesSnapshot ( ReplicationCluster_t * pCluster, StrVec_t dNodes, bool bSaveAlways )
{
	assert ( pCluster );

	TlsMsg::ResetErr();

	uint64_t uWasNodes = CalcNodesHash ( pCluster->m_dClusterNodes );
	StrVec_t dClusterNodes = FilterNodesByProto ( dNodes, Proto_e::SPHINX, false ); // no DNS: one name that does not resolve must not empty the list
	if ( TlsMsg::HasErr() )
		return TlsMsg::Err ( "cluster '%s', invalid nodes, error: %s", pCluster->m_sName.cstr(), TlsMsg::szError() );
	pCluster->m_dClusterNodes = std::move ( dClusterNodes );

	bool bSaveConf = ( bSaveAlways || ( uWasNodes!=CalcNodesHash ( pCluster->m_dClusterNodes ) ) );
	if ( !bSaveConf )
		return true;

	TLS_MSG_STRING ( sError );
	if ( SaveConfigInt ( sError ) )
		return true;

	return TlsMsg::Err ( "cluster '%s', failed to save config: %s", pCluster->m_sName.cstr(), sError.cstr() );
}

static bool HasViewNode ( ReplicationCluster_t * pCluster, const CSphString & sNode )
{
	assert ( pCluster );

	StrVec_t dViewNodes = pCluster->FilterViewNodesByProto ( Proto_e::SPHINX, false );
	return dViewNodes.any_of ( [&sNode] ( const auto & sViewNode ) { return sViewNode==sNode; } );
}

// false with TlsMsg
static bool WaitUntilNodeLeavesView ( const CSphString & sCluster, uint64_t uObject, const CSphString & sNode, int64_t iWaitTimeoutMs ) EXCLUDES ( g_tClustersLock )
{
	assert ( iWaitTimeoutMs>0 );

	const int64_t tmDeadline = sphMicroTimer() + iWaitTimeoutMs * 1000;
	while ( true )
	{
		auto pCluster = SameCluster ( sCluster, uObject );
		if ( !pCluster )
			return false;

		const uint64_t uViewVersion = pCluster->GetViewVersion();
		if ( !HasViewNode ( pCluster.Ptr(), sNode ) )
			return true;

		if ( sphMicroTimer()>=tmDeadline )
			return TlsMsg::Err ( "cluster '%s', timeout waiting for node '%s' to leave local view", sCluster.cstr(), sNode.cstr() );

		pCluster->WaitViewChangeUntil ( uViewVersion, Min ( tmDeadline, sphMicroTimer() + CLUSTER_WAIT_SLICE_MS*1000 ) );
	}
}

// callback at remote node for CLUSTER_UPDATE_NODES to update nodes list at cluster from actual nodes list
bool ClusterUpdateNodes ( const CSphString & sCluster, NODES_E eNodes ) EXCLUDES ( g_tClustersLock )
{
	auto pCluster = ClusterByName ( sCluster );
	if ( !pCluster || !pCluster->IsHealthy() )
	{
		// node in the joining state should skip the command
		if ( pCluster && pCluster->GetState()==ClusterState_e::JOINING )
		{
			TlsMsg::ResetErr();
			return true;
		}
		return false;
	}

	StrVec_t dNodes = pCluster->GetViewNodes();
	if ( eNodes==NODES_E::BOTH )
		dNodes.Append ( pCluster->m_dClusterNodes );

	return ApplyClusterNodesSnapshot ( pCluster.Ptr(), std::move ( dNodes ), false );
}

bool ClusterExitUpdateNodes ( const CSphString & sCluster, const CSphString & sLeavingNode, int64_t iWaitTimeoutMs ) EXCLUDES ( g_tClustersLock )
{
	TlsMsg::ResetErr();

	auto pCluster = ClusterByName ( sCluster );
	if ( !pCluster || !pCluster->IsHealthy() )
		return false;

	const uint64_t uObject = pCluster->m_uObject;
	pCluster = nullptr;
	if ( !WaitUntilNodeLeavesView ( sCluster, uObject, sLeavingNode, iWaitTimeoutMs ) )
		return false;

	Threads::ScopedCoroMutex_t tClusterLock { g_tClusterOpsLock };

	pCluster = ClusterByName ( sCluster );
	if ( !pCluster || !pCluster->IsHealthy() )
		return false;

	// Revalidate the exact view snapshot we are about to persist after the unlocked wait above.
	StrVec_t dViewNodes = pCluster->FilterViewNodesByProto ( Proto_e::SPHINX, false );
	if ( dViewNodes.any_of ( [&sLeavingNode] ( const auto & sViewNode ) { return sViewNode==sLeavingNode; } ) )
		return TlsMsg::Err ( "cluster '%s', node '%s' is still present in local view", sCluster.cstr(), sLeavingNode.cstr() );

	return ApplyClusterNodesSnapshot ( pCluster.Ptr(), std::move ( dViewNodes ), true );
}

void ReplicationCluster_t::OnSeqnoCommited ( const ReplicatedCommand_t & tCmd, int64_t iSeqNo )
{
	m_tGtid.m_iSeqNo = iSeqNo;
	// the saved position stays before the missing write, also when the mark itself could not be saved
	if ( !LacksRows() )
		RplBinlog()->ClusterTnx ( *this );
}

CSphRefcountedPtr<SstProgress_i> GetClusterProgress ( const CSphString & sCluster )
{
	auto pCluster = ClusterByName ( sCluster );
	if ( pCluster )
	{
		CSphRefcountedPtr<SstProgress_i> pProgress { pCluster->m_pSstProgress };
		return pProgress;
	}

	return nullptr;
}

CSphString GetFirstClusterName()
{
	CSphString sCluster;
	{
		Threads::SccRL_t tLock ( g_tClustersLock );
		if ( g_hClusters.GetLength()==1 )
			sCluster = g_hClusters.begin()->second->m_sName;
	}

	return sCluster;
}

void ForceSst ( ReplicationCluster_t & tCluster )
{
	// a node which lacks rows still reports how far it was, and the erase loses that
	if ( tCluster.m_bLacksRows )
	{
		RplBinlog()->OnClusterLoad ( tCluster );
		bool bLastToLeave = false;
		tCluster.m_iSeqNoBeforeErase = Max ( tCluster.m_iSeqNoBeforeErase.load(), ReadSavedPosition ( tCluster, bLastToLeave ).m_iSeqNo );
	}

	auto sClusterPath = GetDatadirPath ( tCluster.m_sPath );
	CleanClusterFiles ( sClusterPath );
	RplBinlog()->InvalidateCluster ( tCluster.m_sName );
	tCluster.m_tGtid = {};
	tCluster.m_bGaleraStateErased.store ( true, std::memory_order_release );
}

bool CheckForceSst ( const ReplicationCluster_t & tCluster, int64_t iRemoteFilesSeqNo )
{
	// with nobody who knows, the node keeps its state: erased, it could not restart the cluster nor tell how far it was.
	// One which lacks rows is erased anyway: when its position equals the one of the others, Galera asks for no state
	// transfer, and no later check sees what it lacks
	return tCluster.m_bLacksRows || ( iRemoteFilesSeqNo!=FILES_SEQNO_UNKNOWN && iRemoteFilesSeqNo!=tCluster.m_iFilesSeqNo );
}
