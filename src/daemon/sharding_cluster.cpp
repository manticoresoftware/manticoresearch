//
// Copyright (c) 2026, Manticore Software LTD (https://manticoresearch.com)
// All rights reserved
//
// This program is free software; you can redistribute it and/or modify
// it under the terms of the GNU General Public License. You should have
// received a copy of the GPL license along with this program; if you
// did not, you can find it at http://www.gnu.org/
//

#include "sharding_cluster.h"

#include "accumulator.h"
#include "coroutine.h"
#include "fileutils.h"
#include "memio.h"
#include "searchdconfig.h"
#include "searchdha.h"
#include "searchdreplication.h"
#include "searchdsql.h"
#include "searchd_shard.h"
#include "replication/api_command_cluster.h"
#include "replication/common.h"
#include "replication/configuration.h"
#include "replication/nodes.h"
#include "sharding_ddl.h"
#include "sharding_rebalance.h"
#include "sharding_recovery.h"
#include "sharding_takeover.h"
#include "sphinxutils.h"

// time to remove the shards of a table
static constexpr int64_t CLEANUP_TIMEOUT_SEC = 120;	// also the default of DROP TABLE
static constexpr int64_t STATUS_TIMEOUT_MS = 5000;
static constexpr int APPLY_CHECK_MS = 10;
// longer than a join takes. A state transfer runs inside a primary view, so it does not count
static constexpr int64_t SHARD_STUCK_MEMBER_MS = 30000;
// past the version which a change in progress has already stamped copies with
static constexpr int RESTART_VERSION_STEP = 2;
static_assert ( RESTART_VERSION_STEP % LAYOUT_VERSION_STEP==0 ); // an odd difference tells a copy which was given up
// bounds what a packet of another node can claim
static constexpr int MAX_LAYOUT_NODES = 256;
static constexpr int EXT_FILE_SETS = 5;	// of IndexSettingsContainer_c::Save

// Galera does not tell the sender that a node refused to prepare, so the node says it when it is asked to build
static CSphMutex g_tRefusalLock;
static SmallStringHash_T<std::pair<int64_t, CSphString>> g_hRefusals GUARDED_BY ( g_tRefusalLock );

// Serialises the work of this process on shard clusters, which several sharded tables share; the first node of a set
// is the only one which creates and deletes its cluster. It is held while waiting for other nodes, so no handler which
// a node may wait for while it holds its own mutex can take it: nothing inside CREATE, ADD, JOIN or DELETE CLUSTER, and
// no replicated command. Only the handler of a shard job takes it: the sender of a job holds none.
static Threads::Coro::Mutex_c g_tShardClusterLock;
// held while a command prepares a new table, until the table is in its cluster
static Threads::Coro::Mutex_c g_tPrepareLock;

// the changes which this process leads: the other nodes leave them alone
static CSphMutex g_tRunningLock;
static CSphVector<int64_t> g_dRunning GUARDED_BY ( g_tRunningLock );

// earlier definitions of tables, which writes may still be working with: a change waits until they are released
static CSphMutex g_tRetiredLock;
static CSphVector<std::pair<CSphString, cDistributedIndexRefPtr_t>> g_dRetired GUARDED_BY ( g_tRetiredLock );

// shard tables which move between clusters now, and how many writes work with each shard table
static CSphMutex g_tMoveLock;
static StrVec_t g_dMoving GUARDED_BY ( g_tMoveLock );
static SmallStringHash_T<int> g_hWriters GUARDED_BY ( g_tMoveLock );

ShardChangeLead_c::ShardChangeLead_c ( int64_t iChangeId )
	: m_iChangeId ( iChangeId )
{
	ScopedMutex_t tLock ( g_tRunningLock );
	g_dRunning.Add ( iChangeId );
}


ShardChangeLead_c::~ShardChangeLead_c()
{
	ScopedMutex_t tLock ( g_tRunningLock );
	g_dRunning.RemoveValue ( m_iChangeId );
}


bool IsShardMoving ( const CSphString & sShard )
{
	ScopedMutex_t tLock ( g_tMoveLock );
	return g_dMoving.Contains ( sShard );
}


ShardWrite_c::ShardWrite_c ( const CSphString & sShard )
	: m_sShard ( sShard )
{
	for ( ;; )
	{
		{
			ScopedMutex_t tLock ( g_tMoveLock );
			if ( !g_dMoving.Contains ( sShard ) )
			{
				if ( int * pWriters = g_hWriters ( sShard ) )
					++*pWriters;
				else
					g_hWriters.Add ( 1, sShard );
				return;
			}
		}
		Threads::Coro::SleepMsec ( APPLY_CHECK_MS );
	}
}


ShardWrite_c::~ShardWrite_c()
{
	ScopedMutex_t tLock ( g_tMoveLock );
	if ( !--g_hWriters[m_sShard] )
		g_hWriters.Delete ( m_sShard );
}


// while it lives, new writes to the shard wait; construction waits for those which run
class ShardMove_c : ISphNoncopyable
{
public:
	explicit ShardMove_c ( const CSphString & sShard )
		: m_sShard ( sShard )
	{
		{
			ScopedMutex_t tLock ( g_tMoveLock );
			g_dMoving.Add ( sShard );
		}
		while ( HasWriters() && !sphInterrupted() )
			Threads::Coro::SleepMsec ( APPLY_CHECK_MS );
	}

	~ShardMove_c()
	{
		ScopedMutex_t tLock ( g_tMoveLock );
		g_dMoving.RemoveValue ( m_sShard );
	}

private:
	bool HasWriters() const
	{
		ScopedMutex_t tLock ( g_tMoveLock );
		return g_hWriters.Exists ( m_sShard );
	}

	CSphString		m_sShard;
};

//////////////////////////////////////////////////////////////////////////
// shard clusters

// the replicas of some shards live on one set of nodes, and more than one node makes them a cluster
struct ShardSet_t
{
	StrVec_t		m_dNodes;	///< sorted, the first one of a new table creates the cluster
	CSphVector<int>	m_dShards;
	CSphString		m_sCluster;	///< empty when there is only one node
};


static CSphVector<ShardSet_t> GetShardSets ( const ShardLayout_t & dLayout )
{
	CSphVector<ShardSet_t> dSets;
	CSphVector<StrVec_t> dHolders = GetShardHolders ( dLayout );
	ARRAY_FOREACH ( iShard, dHolders )
	{
		const StrVec_t & dNodes = dHolders[iShard];
		CSphString sCluster = dNodes.GetLength()>1 ? ShardClusterName ( dNodes ) : CSphString();
		// shards with one replica have no cluster, so they are told apart by their node
		int iSet = dSets.GetFirst ( [&] ( const ShardSet_t & tSet ) { return tSet.m_sCluster==sCluster && tSet.m_dNodes[0]==dNodes[0]; } );
		if ( iSet<0 )
		{
			iSet = dSets.GetLength();
			ShardSet_t & tSet = dSets.Add();
			tSet.m_dNodes = dNodes;
			tSet.m_sCluster = sCluster;
		}
		dSets[iSet].m_dShards.Add ( iShard );
	}

	return dSets;
}


// the cluster of a shard table of this node, when there is such a cluster
static CSphString GetShardTableCluster ( const CSphString & sShard )
{
	cServedIndexRefPtr_c pServed = GetServed ( sShard );
	// another node may have deleted the cluster a moment ago, and there is nothing to leave then
	return pServed && !pServed->m_sCluster.IsEmpty() && CheckClusterExists ( pServed->m_sCluster ) ? pServed->m_sCluster : CSphString();
}


// the sharded table whose shard the table is, or nothing. iShard gets the number of the shard, pSharded the name
static cDistributedIndexRefPtr_t FindShardedTableOf ( const CSphString & sTable, int & iShard, CSphString * pSharded=nullptr )
{
	if ( !sTable.Begins ( "system." ) )
		return {};

	const char * szName = sTable.cstr() + strlen ( "system." );
	const char * szNumber = nullptr;
	for ( const char * szFound = szName; ( szFound = strstr ( szFound, "_s" ) )!=nullptr; ++szFound )
		szNumber = szFound;
	if ( !szNumber )
		return {};

	CSphString sSharded;
	sSharded.SetBinary ( szName, int ( szNumber-szName ) );
	iShard = atoi ( szNumber + strlen ( "_s" ) );
	if ( ShardName ( sSharded, iShard )!=sTable )
		return {};

	cDistributedIndexRefPtr_t pDist = GetDistr ( sSharded );
	const ShardIndex_c * pShard = AsShard ( pDist.Ptr() );
	if ( !pShard || iShard>=GetShardCount ( pShard->m_dLayout.IsEmpty() ? pShard->m_tTarget.m_dLayout : pShard->m_dLayout ) )
		return {};

	if ( pSharded )
		*pSharded = sSharded;
	return pDist;
}


CSphString GetShardedTableName ( const CSphString & sTable )
{
	int iShard = 0;
	CSphString sSharded;
	return FindShardedTableOf ( sTable, iShard, &sSharded ) ? sSharded : CSphString();
}


bool CheckShardCopyWritable ( const CSphString & sTable )
{
	cServedIndexRefPtr_c pServed = GetServed ( sTable );
	if ( !pServed || !pServed->m_sCluster.IsEmpty() )
		return true;

	int iShard = 0;
	cDistributedIndexRefPtr_t pDist = FindShardedTableOf ( sTable, iShard );
	const ShardIndex_c * pShard = AsShard ( pDist.Ptr() );
	// a table which left its cluster, or never had one, is this node's own
	if ( !pShard || pShard->m_sCluster.IsEmpty() )
		return true;

	// by the holders of this shard, as SHOW SHARDING STATUS tells which copy serves
	CSphVector<StrVec_t> dHolders = GetShardHolders ( pShard->m_dLayout.IsEmpty() ? pShard->m_tTarget.m_dLayout : pShard->m_dLayout );
	if ( iShard>=dHolders.GetLength() || dHolders[iShard].GetLength()<2 )
		return true;

	return TlsMsg::Err ( "table '%s' is a replica of a shard which is not in its shard cluster now, so it takes no writes; retry the statement", sTable.cstr() );
}


// a shard table can lack writes: out of its cluster, in one which is not synced here, or on a node which lacks rows of it
static bool IsStaleCopy ( const ServedIndex_c & tCopy )
{
	return tCopy.m_sCluster.IsEmpty() || !ClusterHasAllWrites ( tCopy.m_sCluster );
}


StrVec_t GetStaleShardCopies()
{
	StrVec_t dStale;
	ServedSnap_t hLocals = g_pLocalIndexes->GetHash();
	for ( const auto & tIt : *hLocals )
	{
		const ServedIndex_c & tTable = *tIt.second;
		if ( ( tTable.m_iShardLayoutVersion || IsShardClusterName ( tTable.m_sCluster ) ) && IsStaleCopy ( tTable ) )
			dStale.Add ( tIt.first );
	}

	return dStale;
}


std::optional<bool> CheckOwnShardCopy ( const CSphString & sUrl, const CSphString & sTable )
{
	if ( sUrl!=szIncomingProto() )
		return std::nullopt;

	cServedIndexRefPtr_c pServed = GetServed ( sTable );
	return !pServed || IsStaleCopy ( *pServed );
}


bool CheckUserClusterStatement ( const CSphString & sCluster, const StrVec_t & dTables, CSphString & sError )
{
	if ( IsShardClusterName ( sCluster ) )
	{
		sError.SetSprintf ( "cluster '%s' replicates shards of sharded tables, the server manages it", sCluster.cstr() );
		return false;
	}

	for ( const auto & sTable : dTables )
	{
		// those of a sharded table of this node alone, or of one which came into its cluster with them, are the user's
		int iShard = 0;
		cDistributedIndexRefPtr_t pDist = FindShardedTableOf ( sTable, iShard );
		const ShardIndex_c * pShard = AsShard ( pDist.Ptr() );
		if ( !pShard || pShard->m_sCluster.IsEmpty() || IsAddedWithShards ( *pShard ) )
			continue;

		sError.SetSprintf ( "table '%s' is a shard of a sharded table, the server manages its replication", sTable.cstr() );
		return false;
	}
	return true;
}


void StampShardCopies ( const StrVec_t & dTables, bool bAdd )
{
	for ( const auto & sTable : dTables )
	{
		int iShard = 0;
		cDistributedIndexRefPtr_t pDist = FindShardedTableOf ( sTable, iShard );
		const ShardIndex_c * pShard = AsShard ( pDist.Ptr() );
		if ( !pShard || iShard>=pShard->m_dShardVersions.GetLength() )
			continue;

		cServedIndexRefPtr_c pServed = GetServed ( sTable );
		if ( !pServed )
			continue;

		auto fnStamp = bAdd ? StampOfTakenBackCopy : StampOfGivenUpCopy;
		int64_t iStamp = fnStamp ( pServed->m_iShardLayoutVersion, pShard->m_dShardVersions[iShard] );
		CSphString sError;
		if ( iStamp!=pServed->m_iShardLayoutVersion && !StampShard ( sTable, iStamp, sError ) )
			sphWarning ( "%s", sError.cstr() );
	}
}


// a table of this node has shards which replicate in the cluster
static bool IsShardClusterUsedByTable ( const CSphString & sCluster )
{
	// which tables of Buddy use it is not known before they are taken over
	if ( !GetBuddyTables().IsEmpty() )
		return true;

	auto pDistributed = g_pDistIndexes->GetHash();
	for ( const auto & tIt : *pDistributed )
	{
		const ShardIndex_c * pShard = AsShard ( tIt.second.Ptr() );
		// a node which left the user cluster stays in the shard clusters, and the other nodes still write to them
		if ( pShard && ( !pShard->m_sCluster.IsEmpty() || pShard->m_bExited )
			&& GetUsedShardClusters ( { pShard->m_dLayout, pShard->m_tTarget } ).Contains ( sCluster ) )
			return true;
	}

	return false;
}


static bool HasKeptCopy ( const CSphString & sCluster )
{
	for ( const auto & sTable : GetMarkedTables() )
	{
		std::optional<ShardingMark_t> tMark = ReadShardingMark ( sTable );
		if ( !tMark || !tMark->IsKeptCopies() )
			continue;

		for ( int i=0; i<tMark->m_iShards; ++i )
			if ( GetShardTableCluster ( ShardName ( sTable, i ) )==sCluster )
				return true;
	}

	return false;
}


// the cluster must stay for the other nodes: a table here uses it, or a copy which a dropped table left here is in it
static bool IsShardClusterUsed ( const CSphString & sCluster )
{
	return IsShardClusterUsedByTable ( sCluster ) || HasKeptCopy ( sCluster );
}

//////////////////////////////////////////////////////////////////////////
// replicated commands

static void SaveLayout ( const ShardLayout_t & dLayout, MemoryWriter_c & tOut )
{
	tOut.PutDword ( dLayout.GetLength() );
	for ( const auto & tNode : dLayout )
	{
		tOut.PutString ( tNode.m_sNode );
		SaveArray ( tNode.m_dShards, tOut );
	}
}


// Packets and writesets come from other nodes, and MemoryReader_c only asserts its bounds, so they are read with
// InputBuffer_c. A length or a count cannot be larger than what is left
static int ReadCount ( InputBuffer_c & tIn )
{
	DWORD uCount = tIn.GetLSBDword();
	return tIn.GetError() || uCount>(DWORD)tIn.HasBytes() ? -1 : (int)uCount;
}


static bool ReadString ( InputBuffer_c & tIn, CSphString & sValue )
{
	int iLen = ReadCount ( tIn );
	if ( iLen<0 )
		return false;

	sValue = tIn.GetRawString ( iLen );
	return !tIn.GetError();
}


// every shard from 0 to the last one has a node, which the code that follows takes for granted
static bool IsValidLayout ( const ShardLayout_t & dLayout )
{
	if ( dLayout.GetLength()>MAX_LAYOUT_NODES )
		return false;

	CSphBitvec dHeld ( MAX_SHARDS );
	int iShards = 0;
	for ( const auto & tNode : dLayout )
		for ( int iShard : tNode.m_dShards )
		{
			if ( iShard<0 || iShard>=MAX_SHARDS )
				return false;

			dHeld.BitSet ( iShard );
			iShards = Max ( iShards, iShard+1 );
		}

	return (int)dHeld.BitCount()==iShards;
}


// the layouts of a table which another node sent are checked as those of a command are
static bool LoadSentTable ( const CSphString & sTable, const CSphString & sMeta, ShardIndex_c & tShard, CSphString & sError )
{
	if ( !LoadSentShardMeta ( sTable, sMeta, tShard, sError ) )
		return false;

	// of the sender's past: the table is taken from the cluster now
	tShard.m_sLeftCluster = "";
	tShard.m_bExited = false;

	if ( IsValidLayout ( tShard.m_dLayout ) && IsValidLayout ( tShard.m_tTarget.m_dLayout ) && tShard.m_tTarget.m_dSources.GetLength()<=MAX_SHARDS )
		return true;

	sError.SetSprintf ( "table '%s': broken shard layout", sTable.cstr() );
	return false;
}


static bool LoadLayout ( InputBuffer_c & tIn, ShardLayout_t & dLayout )
{
	int iNodes = ReadCount ( tIn );
	if ( iNodes<0 || iNodes>MAX_LAYOUT_NODES )
		return false;

	dLayout.Resize ( iNodes );
	for ( auto & tNode : dLayout )
	{
		if ( !ReadString ( tIn, tNode.m_sNode ) )
			return false;

		int iShards = ReadCount ( tIn );
		if ( iShards<0 || iShards>MAX_SHARDS )
			return false;

		tNode.m_dShards.Resize ( iShards );
		for ( int & iShard : tNode.m_dShards )
			iShard = (int)tIn.GetLSBDword();
	}

	return !tIn.GetError() && IsValidLayout ( dLayout );
}


static bool SkipStrings ( InputBuffer_c & tIn, int iCount )
{
	CSphString sSkipped;
	for ( int i=0; i<iCount; ++i )
		if ( !ReadString ( tIn, sSkipped ) )
			return false;

	return iCount>=0;
}


// whether IndexSettingsContainer_c::Load stays inside the bytes, which have to be what its Save writes
static bool IsSavedSettings ( const BYTE * pData, int iLen )
{
	InputBuffer_c tIn ( pData, iLen );
	bool bValid = SkipStrings ( tIn, ReadCount ( tIn ) );
	for ( int i=0; i<EXT_FILE_SETS && bValid; ++i )
	{
		bValid = SkipStrings ( tIn, ReadCount ( tIn ) );
		tIn.GetByte();
		tIn.GetByte();
		bValid = bValid && SkipStrings ( tIn, 1 );
	}

	return bValid && !tIn.GetError() && !tIn.HasBytes();
}


// the name becomes a path inside data_dir
static bool IsValidShardedName ( const CSphString & sTable )
{
	CSphString sError;
	return sphValidateTableName ( sTable.cstr(), IdentifierValidation_e::ALLOW_LEADING_DIGIT, sError );
}


static cDistributedIndexRefPtr_t GetPreparedTable ( const CSphString & sTable, int64_t iChangeId )
{
	cDistributedIndexRefPtr_t pDist = GetDistr ( sTable );
	const ShardIndex_c * pShard = AsShard ( pDist.Ptr() );
	if ( !pShard || pShard->m_tTarget.m_iChangeId!=iChangeId )
		return cDistributedIndexRefPtr_t();

	return pDist;
}


static bool SetTableCluster ( ReplCmd_e eCommand, const ReplicationCommand_t & tCmd )
{
	auto pCmd = MakeReplicationCommand ( eCommand, tCmd.m_sIndex, tCmd.m_sCluster );
	pCmd->m_bCheckIndex = false;
	pCmd->m_iOrderSeqNo = tCmd.m_iOrderSeqNo;
	return SetIndexesClusterTOI ( pCmd.get() );
}


// the mark says after a restart that the shard tables are not needed, until they are removed
static bool RemoveWrapper ( const ReplicationCommand_t & tCmd, const ShardLayout_t & dShards, int64_t iChangeId, int64_t iFirstVersion )
{
	CSphString sError;
	return ( MarkShardingChange ( tCmd.m_sIndex, GetShardCount ( dShards ), true, sError, iChangeId, iFirstVersion ) || TlsMsg::Err ( "%s", sError.cstr() ) )
		&& SetTableCluster ( ReplCmd_e::CLUSTER_ALTER_DROP, tCmd )
		// its parts are system tables, which only a forced drop accepts
		&& ( DropIndexInt ( tCmd.m_sIndex, false, true, sError ) || TlsMsg::Err ( "%s", sError.cstr() ) );
}


// a shard table of the name would be taken for one of the new table. One which carries the first version of this very
// table is its shard: a node which applies the command late can be sent it before, by a node which is ahead
static bool CheckNoShardsLeft ( const CSphString & sTable, const ShardLayout_t & dLayout, int64_t iFirstVersion )
{
	if ( std::optional<ShardingMark_t> tMark = ReadShardingMark ( sTable ) )
		return tMark->IsKeptCopies()
			? TlsMsg::Err ( "%s", KeptCopiesError ( sTable ).cstr() )
			: TlsMsg::Err ( "the shards of the dropped table '%s' are not removed yet", sTable.cstr() );

	for ( int i=0; i<GetShardCount ( dLayout ); ++i )
	{
		CSphString sShard = ShardName ( sTable, i );
		cServedIndexRefPtr_c pServed = GetServed ( sShard );
		if ( ( pServed && pServed->m_iShardLayoutVersion!=iFirstVersion ) || GetDistr ( sShard ) )
			return TlsMsg::Err ( "table '%s' already exists", sShard.cstr() );
	}
	return true;
}


// a shard table of the name which is of an earlier table of it is no copy of the shard
static bool HasShardCopy ( const CSphString & sShard, const ShardIndex_c & tShard )
{
	cServedIndexRefPtr_c pServed = GetServed ( sShard );
	return pServed && IsCopyOfTable ( pServed->m_iShardLayoutVersion, tShard.m_iFirstVersion, tShard.m_iLayoutVersion );
}


// the local= and agent= lines of this node: with replicas every shard is read from all of them, else from where it is.
// A shard which moves is read and written only where it comes from
static void AddShardParts ( const CSphString & sTable, const ShardIndex_c & tShard, CSphConfigSection & hIndex )
{
	const StrVec_t & dSources = tShard.m_tTarget.m_dSources;
	CSphVector<StrVec_t> dHolders = GetShardHolders ( tShard.m_dLayout );
	ARRAY_FOREACH ( iShard, dHolders )
	{
		CSphString sShard = ShardName ( sTable, iShard );
		StrVec_t dNodes = dHolders[iShard];
		if ( iShard<dSources.GetLength() && !dSources[iShard].IsEmpty() )
		{
			dNodes.Reset();
			dNodes.Add ( dSources[iShard] );
		}

		// a shard table which this node should have and lacks is addressed like a remote one: the table is still
		// served, and statements which need that shard say which table is missing
		if ( dNodes.GetLength()==1 && dNodes[0]==szIncomingProto() && HasShardCopy ( sShard, tShard ) )
		{
			hIndex.AddEntry ( "local", sShard.cstr() );
			continue;
		}

		StringBuilder_c sAgent ( "|" );
		for ( const auto & sNode : dNodes )
			sAgent << SphSprintf ( "%s:%s", sNode.cstr(), sShard.cstr() );

		CSphString sLine = (CSphString)sAgent;
		if ( dNodes.GetLength()>1 )
			sLine = SphSprintf ( "%s[retry_count=2,ha_strategy=noerrors]", sLine.cstr() );

		hIndex.AddEntry ( "agent", sLine.cstr() );
	}
}


static void ForgetReleasedTables() REQUIRES ( g_tRetiredLock )
{
	ARRAY_FOREACH ( i, g_dRetired )
		if ( g_dRetired[i].second->IsLast() )
			g_dRetired.Remove ( i-- );
}


// a definition which lives until the process ends is destroyed after what its agents need is gone
void ForgetRetiredTables()
{
	ScopedMutex_t tLock ( g_tRetiredLock );
	g_dRetired.Reset();
}


// the table goes on with the parts which its layout and change ask for
static bool ReplaceShardTable ( const CSphString & sTable, DistributedIndexRefPtr_t & pIdx )
{
	ShardIndex_c & tShard = *AsShard ( pIdx.Ptr() );
	CSphConfigSection hIndex;
	hIndex.AddEntry ( "type", "shard" );
	AddShardParts ( sTable, tShard, hIndex );

	CSphString sError;
	if ( !SetShardParts ( tShard, sTable.cstr(), hIndex, sError ) )
		return TlsMsg::Err ( "%s", sError.cstr() );

	if ( cDistributedIndexRefPtr_t pOld = GetDistr ( sTable ) )
	{
		ScopedMutex_t tLock ( g_tRetiredLock );
		ForgetReleasedTables();
		g_dRetired.Add ( { sTable, std::move ( pOld ) } );
	}

	g_pDistIndexes->AddOrReplace ( pIdx, sTable );
	// the meta goes last: it says that the command is applied, and until then a node which was stopped applies it again
	return ( SaveConfigInt ( sError ) && SaveShardMeta ( sTable.cstr(), tShard, sError ) ) || TlsMsg::Err ( "%s", sError.cstr() );
}


static bool WaitRetiredTables ( const CSphString & sTable, int64_t tmDeadline )
{
	for ( ;; )
	{
		{
			ScopedMutex_t tLock ( g_tRetiredLock );
			ForgetReleasedTables();
			if ( !g_dRetired.any_of ( [&sTable] ( const auto & tRetired ) { return tRetired.first==sTable; } ) )
				return true;
		}
		if ( sphMicroTimer()>tmDeadline || sphInterrupted() )
			return TlsMsg::Err ( "statements which started with an earlier definition of table '%s' are still running", sTable.cstr() );

		Threads::Coro::SleepMsec ( APPLY_CHECK_MS );
	}
}


// how many shards were planned for a wrapper prepared by a CREATE TABLE which ended without this node, else 0. Such a
// wrapper is in no cluster and has no layout, as is one which is being prepared this moment: hence the lock
static int GetUnfinishedShards ( const CSphString & sTable )
{
	Threads::ScopedCoroMutex_t tLock { g_tPrepareLock };
	cDistributedIndexRefPtr_t pDist = GetDistr ( sTable );
	const ShardIndex_c * pShard = AsShard ( pDist.Ptr() );
	if ( !pShard || !pShard->m_sCluster.IsEmpty() || !pShard->m_dLayout.IsEmpty() || !pShard->m_tTarget.m_iChangeId )
		return 0;

	return GetShardCount ( pShard->m_tTarget.m_dLayout );
}


// the table appears with the layout it is going to have, and without parts
static bool ApplyPrepare ( const ReplicationCommand_t & tCmd, int64_t iChangeId, int64_t iFirstVersion, const ShardLayout_t & dLayout, const BYTE * pSettingsData, int iSettingsLen )
{
	const CSphString & sTable = tCmd.m_sIndex;
	cDistributedIndexRefPtr_t pDist = GetDistr ( sTable );
	const ShardIndex_c * pShard = AsShard ( pDist.Ptr() );
	// a node which was stopped is given commands again which it has applied. The table with this first version comes from
	// this one, and so does the mark of its removal
	if ( pShard && pShard->m_iFirstVersion==iFirstVersion )
		return pShard->m_sCluster==tCmd.m_sCluster || SetTableCluster ( ReplCmd_e::CLUSTER_ALTER_ADD, tCmd );

	std::optional<ShardingMark_t> tMark = ReadShardingMark ( sTable );
	if ( !pDist && tMark && tMark->m_bDrop && tMark->m_iFirstVersion==iFirstVersion )
		return true;

	if ( GetServed ( sTable ) || pDist )
		return TlsMsg::Err ( "table '%s' already exists", sTable.cstr() );

	ShardLayouts_t tLayouts;
	tLayouts.m_tTarget.m_iChangeId = iChangeId;
	tLayouts.m_tTarget.m_dLayout = dLayout;
	tLayouts.m_iFirstVersion = iFirstVersion;
	if ( !CheckNoShardsLeft ( sTable, tLayouts.m_tTarget.m_dLayout, iFirstVersion ) )
		return false;

	std::unique_ptr<IndexSettingsContainer_i> pSettings { CreateIndexSettingsContainer() };
	MemoryReader_c tIn ( pSettingsData, iSettingsLen );
	pSettings->Load ( tIn );
	pSettings->RemoveKeys ( "type" );
	pSettings->Add ( "type", "shard" );

	StrVec_t dWarnings;
	CSphString sError;
	Threads::ScopedCoroMutex_t tLock { g_tPrepareLock };
	if ( !CreateIndexFromSettings ( sTable, *pSettings, dWarnings, sError, false, &tLayouts ) )
		return TlsMsg::Err ( "%s", sError.cstr() );

	for ( const auto & sWarning : dWarnings )
		sphWarning ( "table '%s': %s", sTable.cstr(), sWarning.cstr() );

	if ( !SetTableCluster ( ReplCmd_e::CLUSTER_ALTER_ADD, tCmd ) )
		return false;

	KeepTableDir ( sTable );
	return true;
}


// reads and writes use the target layout from now on
static bool ApplyActivate ( const CSphString & sTable, const DistributedIndex_t & tPrepared )
{
	DistributedIndexRefPtr_t pIdx ( tPrepared.Clone() );
	ShardIndex_c & tShard = *AsShard ( pIdx.Ptr() );
	bool bRebalance = !tShard.m_dLayout.IsEmpty();
	ShardLayout_t dLayout = tShard.m_tTarget.m_dLayout;
	SetShardLayout ( tShard, dLayout );
	tShard.m_tTarget = ShardTarget_t();
	if ( !ReplaceShardTable ( sTable, pIdx ) )
		return false;

	if ( bRebalance )
		sphInfo ( "Rebalancing completed for table %s", sTable.cstr() );
	return true;
}


// only a table which was never activated is cancelled
static bool ApplyCancel ( const ReplicationCommand_t & tCmd, int64_t iChangeId, const DistributedIndex_t & tPrepared )
{
	const ShardIndex_c & tTable = *AsShard ( &tPrepared );
	return !tTable.m_dLayout.IsEmpty() || RemoveWrapper ( tCmd, tTable.m_tTarget.m_dLayout, iChangeId, tTable.m_iFirstVersion );
}


// a table which is changing is dropped as well, and what runs the change finds it gone. One which is only prepared is
// left to its CREATE TABLE. iFirstVersion is that of the table which the command drops: a node which is given the command
// again after it was stopped may have a later table of the name
static bool ApplyDrop ( const ReplicationCommand_t & tCmd, int64_t iChangeId, int64_t iFirstVersion )
{
	cDistributedIndexRefPtr_t pDist = GetDistr ( tCmd.m_sIndex );
	const ShardIndex_c * pShard = AsShard ( pDist.Ptr() );
	if ( !pShard || pShard->m_sCluster!=tCmd.m_sCluster || pShard->m_dLayout.IsEmpty() || pShard->m_iFirstVersion!=iFirstVersion )
		return true;

	return RemoveWrapper ( tCmd, pShard->m_dLayout, iChangeId, iFirstVersion );
}


// in place of the version of a layout: the table has none yet, and the settings are the whole meta of the sender's table
static constexpr int64_t ADOPT_VERSION = -1;
// in place of the version of a layout: a shard cluster is to be restarted without a majority. The sources name, by shard
// number, the node whose copy stays current
static constexpr int64_t RESTART_VERSION = -2;

struct ShardChange_t
{
	int64_t			m_iChangeId = 0;
	int64_t			m_iVersion = 0;		///< of the layout which gets a new target or of the new table; of SHARD_DROP the first one of the table
	// only of SHARD_PREPARE, as are all below
	int64_t			m_iReplaced = 0;	///< the change in progress which the new target replaces
	ShardLayout_t	m_dLayout;
	StrVec_t		m_dSources;
	const BYTE *	m_pSettings = nullptr;	///< of a new table, empty for a new target
	int				m_iSettingsLen = 0;
};


static void SaveStrings ( const StrVec_t & dStrings, MemoryWriter_c & tOut )
{
	tOut.PutDword ( dStrings.GetLength() );
	for ( const auto & sValue : dStrings )
		tOut.PutString ( sValue );
}


static bool LoadStrings ( InputBuffer_c & tIn, StrVec_t & dStrings )
{
	int iCount = ReadCount ( tIn );
	if ( iCount<0 || iCount>MAX_SHARDS )
		return false;

	dStrings.Resize ( iCount );
	for ( auto & sValue : dStrings )
		if ( !ReadString ( tIn, sValue ) )
			return false;

	return true;
}


static bool LoadChange ( const ReplicationCommand_t & tCmd, ShardChange_t & tChange )
{
	InputBuffer_c tIn ( tCmd.m_dShardChange );
	tChange.m_iChangeId = (int64_t)tIn.GetLSBUint64();
	if ( tIn.GetError() || !IsValidShardedName ( tCmd.m_sIndex ) )
		return false;

	if ( tCmd.m_eCommand==ReplCmd_e::SHARD_DROP )
	{
		tChange.m_iVersion = (int64_t)tIn.GetLSBUint64();
		return !tIn.GetError() && !tIn.HasBytes();
	}

	if ( tCmd.m_eCommand!=ReplCmd_e::SHARD_PREPARE )
		return !tIn.HasBytes();

	tChange.m_iVersion = (int64_t)tIn.GetLSBUint64();
	tChange.m_iReplaced = (int64_t)tIn.GetLSBUint64();
	if ( !LoadLayout ( tIn, tChange.m_dLayout ) || !LoadStrings ( tIn, tChange.m_dSources ) )
		return false;

	tChange.m_pSettings = tIn.GetBufferPtr();
	tChange.m_iSettingsLen = tIn.HasBytes();
	if ( tChange.m_iVersion==ADOPT_VERSION )
		return tChange.m_iSettingsLen && !tChange.m_dLayout.IsEmpty();
	if ( tChange.m_iVersion==RESTART_VERSION )
		return !tChange.m_iSettingsLen && tChange.m_dLayout.IsEmpty() && !tChange.m_dSources.IsEmpty();
	// a new table: the version is the first one of its layouts
	return !tChange.m_iSettingsLen || ( tChange.m_iVersion>0 && IsSavedSettings ( tChange.m_pSettings, tChange.m_iSettingsLen ) );
}


// a table which is there gets a target, in place of the one it may have
static bool ApplyTarget ( const ReplicationCommand_t & tCmd, const ShardChange_t & tChange )
{
	cDistributedIndexRefPtr_t pDist = GetDistr ( tCmd.m_sIndex );
	const ShardIndex_c * pShard = AsShard ( pDist.Ptr() );
	// made for another state of the table: its sender reads the state afterwards
	if ( !pShard || pShard->m_sCluster!=tCmd.m_sCluster || pShard->m_dLayout.IsEmpty()
		|| pShard->m_iLayoutVersion!=tChange.m_iVersion || pShard->m_tTarget.m_iChangeId!=tChange.m_iReplaced )
		return true;

	DistributedIndexRefPtr_t pIdx ( pShard->Clone() );
	ShardTarget_t & tTarget = AsShard ( pIdx.Ptr() )->m_tTarget;
	tTarget.m_iChangeId = tChange.m_iChangeId;
	tTarget.m_dLayout = tChange.m_dLayout;
	tTarget.m_dSources = tChange.m_dSources;
	return ReplaceShardTable ( tCmd.m_sIndex, pIdx );
}


// a table which Buddy made has no layout and is in no cluster; it gets those which the leading node worked out
static bool ApplyAdopt ( const ReplicationCommand_t & tCmd, const ShardChange_t & tChange )
{
	const CSphString & sTable = tCmd.m_sIndex;
	cDistributedIndexRefPtr_t pDist = GetDistr ( sTable );
	const ShardIndex_c * pShard = AsShard ( pDist.Ptr() );
	// a table which has a first version was made later than the one which is taken over
	if ( pShard && ( !pShard->m_dLayout.IsEmpty() || pShard->m_iFirstVersion ) )
		return true;
	if ( GetServed ( sTable ) || ( pDist && !pShard ) )
		return TlsMsg::Err ( "table '%s' already exists", sTable.cstr() );

	CSphString sMeta ( (const char *)tChange.m_pSettings, tChange.m_iSettingsLen );
	DistributedIndexRefPtr_t pIdx ( new ShardIndex_c );
	ShardIndex_c & tShard = *AsShard ( pIdx.Ptr() );
	CSphString sError;
	if ( !LoadSentTable ( sTable, sMeta, tShard, sError ) )
		return TlsMsg::Err ( "%s", sError.cstr() );

	// The table gets into the cluster before it gets its layout: a node which is stopped between the two has a table of the
	// cluster without a layout, and that is taken over again. A node which lacks the table gets it as the sender has it,
	// so that there is something to take into the cluster
	if ( !pShard )
	{
		DistributedIndexRefPtr_t pBare ( tShard.Clone() );
		g_pDistIndexes->AddOrReplace ( pBare, sTable );
	}
	if ( ( !pShard || pShard->m_sCluster!=tCmd.m_sCluster ) && !SetTableCluster ( ReplCmd_e::CLUSTER_ALTER_ADD, tCmd ) )
		return false;

	tShard.m_sCluster = tCmd.m_sCluster;
	SetShardLayout ( tShard, tChange.m_dLayout );
	// the copies which Buddy made carry no version, and none of them is older than another by that
	tShard.m_dShardVersions.Fill ( 0 );
	tShard.m_tTarget = ShardTarget_t();
	// shards which are not where the layout wants them make this a change, which the job finishes
	if ( tChange.m_dSources.any_of ( [] ( const CSphString & sSource ) { return !sSource.IsEmpty(); } ) )
		tShard.m_tTarget = { tChange.m_iChangeId, tChange.m_dLayout, tChange.m_dSources };

	return ReplaceShardTable ( sTable, pIdx );
}


// copies of the named shards which are not stamped with the new version may lack writes from here on, whenever their nodes
// return. Only the named node is stamped, and it may restart their cluster
static bool ApplyRestart ( const ReplicationCommand_t & tCmd, const ShardChange_t & tChange )
{
	const CSphString & sTable = tCmd.m_sIndex;
	cDistributedIndexRefPtr_t pDist = GetDistr ( sTable );
	const ShardIndex_c * pShard = AsShard ( pDist.Ptr() );
	if ( !pShard || pShard->m_sCluster!=tCmd.m_sCluster || pShard->m_dLayout.IsEmpty() || pShard->m_iLayoutVersion!=tChange.m_iReplaced )
		return true;

	DistributedIndexRefPtr_t pIdx ( pShard->Clone() );
	ShardIndex_c & tShard = *AsShard ( pIdx.Ptr() );
	tShard.m_iLayoutVersion += RESTART_VERSION_STEP;

	bool bStamped = false;
	CSphString sError;
	ARRAY_FOREACH ( iShard, tChange.m_dSources )
	{
		if ( tChange.m_dSources[iShard].IsEmpty() || iShard>=tShard.m_dShardVersions.GetLength() )
			continue;

		tShard.m_dShardVersions[iShard] = tShard.m_iLayoutVersion;
		if ( tChange.m_dSources[iShard]!=szIncomingProto() )
			continue;

		// before the table gets the version: a crash in between replays the command
		if ( !StampShard ( ShardName ( sTable, iShard ), tShard.m_iLayoutVersion, sError ) )
			return TlsMsg::Err ( "%s", sError.cstr() );
		bStamped = true;
	}

	if ( bStamped && !SaveConfigInt ( sError ) )
		return TlsMsg::Err ( "%s", sError.cstr() );

	return ReplaceShardTable ( sTable, pIdx );
}


static bool ApplyCommand ( const ReplicationCommand_t & tCmd, const ShardChange_t & tChange )
{
	int64_t iChangeId = tChange.m_iChangeId;
	if ( tCmd.m_eCommand==ReplCmd_e::SHARD_PREPARE && tChange.m_iVersion==ADOPT_VERSION )
		return ApplyAdopt ( tCmd, tChange );
	if ( tCmd.m_eCommand==ReplCmd_e::SHARD_PREPARE && tChange.m_iVersion==RESTART_VERSION )
		return ApplyRestart ( tCmd, tChange );
	if ( tCmd.m_eCommand==ReplCmd_e::SHARD_PREPARE )
		return tChange.m_iSettingsLen
			? ApplyPrepare ( tCmd, iChangeId, tChange.m_iVersion, tChange.m_dLayout, tChange.m_pSettings, tChange.m_iSettingsLen )
			: ApplyTarget ( tCmd, tChange );
	if ( tCmd.m_eCommand==ReplCmd_e::SHARD_DROP )
		return ApplyDrop ( tCmd, iChangeId, tChange.m_iVersion );

	cDistributedIndexRefPtr_t pPrepared = GetPreparedTable ( tCmd.m_sIndex, iChangeId );
	if ( !pPrepared )
		return true;

	if ( tCmd.m_eCommand==ReplCmd_e::SHARD_CANCEL )
		return ApplyCancel ( tCmd, iChangeId, *pPrepared );

	return ApplyActivate ( tCmd.m_sIndex, *pPrepared );
}


// a command which does not fit the state of the table does nothing: its sender reads the state afterwards.
// Never fails the writeset: Galera takes that for an inconsistent node and aborts the daemon
bool ApplyShardChange ( const ReplicationCommand_t & tCmd )
{
	ShardChange_t tChange;
	if ( !LoadChange ( tCmd, tChange ) )
	{
		// every node gets the same bytes, so none of them misses anything which the others have
		sphWarning ( "broken change of a sharded table, ignored" );
		return true;
	}

	if ( ApplyCommand ( tCmd, tChange ) )
		return true;

	// of a new table
	bool bCreate = tCmd.m_eCommand==ReplCmd_e::SHARD_PREPARE && tChange.m_iSettingsLen && tChange.m_iVersion!=ADOPT_VERSION;
	if ( bCreate )
	{
		ScopedMutex_t tLock ( g_tRefusalLock );
		g_hRefusals.Delete ( tCmd.m_sIndex );
		g_hRefusals.Add ( { tChange.m_iChangeId, TlsMsg::szError() }, tCmd.m_sIndex );
	}

	sphWarning ( "table '%s': %s", tCmd.m_sIndex.cstr(), TlsMsg::szError() );
	// a node which cannot prepare a new table is found out by the sender, which waits for it only if it is synced. A node
	// which is catching up, and after any other command every node, alone misses the change, and only a full state
	// transfer brings it back
	std::optional<ClusterStatus_t> tStatus = ClusterGetStatus ( tCmd.m_sCluster );
	if ( tStatus && ( !bCreate || !tStatus->m_bSynced ) )
	{
		MarkClusterLacksRows ( tCmd.m_sCluster, SphSprintf ( "a change of the sharded table '%s' was not applied here", tCmd.m_sIndex.cstr() ).cstr(), tCmd.m_iOrderSeqNo );
		// there is nobody to copy from for the only node of a cluster
		if ( tStatus->m_dPrimaryView.GetLength()>1 )
			RejoinClusterBySst ( tCmd.m_sCluster );
	}
	return true;
}

//////////////////////////////////////////////////////////////////////////
// the work of one node

enum class ShardJobStep_e : BYTE
{
	BUILD,		///< make what needs no other node, and the shard clusters which this node creates
	JOIN,		///< join the shard clusters which other nodes created
	WAIT,		///< only see that the command is applied
	DETACH,		///< take the shards of a removed table out of their clusters
	REMOVE,		///< delete the shard tables of a removed table
	STATUS,		///< tell what this node has of the table
	RECEIVE,	///< take the wrapper from the donor of a node which joins
	ACTION,		///< do one action of the job which keeps the tables whole
	DRAIN,		///< wait until the writes with earlier definitions of the table are finished
	CLEAN,		///< delete the shards of dropped tables which are left
	KICK,		///< look at the sharded tables of the cluster
	FORGET		///< take over what this node alone has from Buddy's tables, and delete them
};


struct ShardJob_t
{
	ShardJobStep_e		m_eStep = ShardJobStep_e::WAIT;
	CSphString			m_sTable;
	int64_t				m_iSeqNo = 0;		///< of the command which the node has to apply first
	int64_t				m_iChangeId = 0;
	int64_t				m_iTimeoutSec = 0;
	int					m_iShards = 0;		///< of a STATUS job
	int64_t				m_iFirstVersion = 0;	///< of the table which a DROP or a CANCEL removes, as is the next one
	int64_t				m_iVersion = 0;		///< its layout version, of a table never activated the first one; 0 of a job which removes none
	ShardAction_t		m_tAction;
	ShardLayout_t		m_dLayout;
	CSphVector<BYTE>	m_dDefinition;		///< of a shard table; RECEIVE: the meta of the wrapper
};


struct ShardJobRequest_t : public ClusterRequest_t
{
	CSphVector<BYTE>	m_dJob;
};


// of a STATUS job
// a node which refuses a job says why in its reply: only failures of the transport are tried again then
struct ShardJobReply_t : ShardReport_t
{
	CSphString	m_sError;
};


static void SendStrings ( ISphOutputBuffer & tOut, const StrVec_t & dStrings )
{
	tOut.SendInt ( dStrings.GetLength() );
	for ( const auto & sValue : dStrings )
		tOut.SendString ( sValue.cstr() );
}


// a count which another node claims; zero when it cannot be right
static int GetCount ( InputBuffer_c & tIn )
{
	int iCount = tIn.GetInt();
	return iCount<0 || iCount>tIn.HasBytes() ? 0 : iCount;
}


static void GetStrings ( InputBuffer_c & tIn, StrVec_t & dStrings )
{
	dStrings.Resize ( GetCount ( tIn ) );
	for ( auto & sValue : dStrings )
		sValue = tIn.GetString();
}


static void operator<< ( ISphOutputBuffer & tOut, const ShardJobReply_t & tReply )
{
	tOut.SendString ( tReply.m_sError.cstr() );
	tOut.SendByte ( tReply.m_bSynced );
	tOut.SendInt ( tReply.m_dRunning.GetLength() );
	for ( int64_t iChangeId : tReply.m_dRunning )
		tOut.SendUint64 ( iChangeId );

	tOut.SendInt ( tReply.m_tState.m_dClusters.GetLength() );
	for ( const auto & tCluster : tReply.m_tState.m_dClusters )
	{
		tOut.SendString ( tCluster.m_sName.cstr() );
		tOut.SendByte ( tCluster.m_bSynced );
		tOut.SendByte ( tCluster.m_bStarting );
		tOut.SendUint64 ( tCluster.m_iSeqNo );
		SendStrings ( tOut, tCluster.m_dView );
		SendStrings ( tOut, tCluster.m_dPrimaryView );
		tOut.SendByte ( tCluster.m_bUsed );
		tOut.SendByte ( tCluster.m_bStale );
		tOut.SendByte ( tCluster.m_bLastToLeave );
		tOut.SendByte ( tCluster.m_bLacksRows );
		tOut.SendByte ( tCluster.m_bStuck );
		tOut.SendBytes ( tCluster.m_tUuid.data(), (int)tCluster.m_tUuid.size() );
		tOut.SendByte ( tCluster.m_bNoState );
	}

	tOut.SendInt ( tReply.m_tState.m_dCopies.GetLength() );
	for ( const auto & tCopy : tReply.m_tState.m_dCopies )
	{
		tOut.SendInt ( tCopy.m_iShard );
		tOut.SendString ( tCopy.m_sCluster.cstr() );
		tOut.SendUint64 ( tCopy.m_iVersion );
	}

	tOut.SendInt ( tReply.m_tState.m_dRouted.GetLength() );
	for ( const auto & dNodes : tReply.m_tState.m_dRouted )
		SendStrings ( tOut, dNodes );
	tOut.SendString ( tReply.m_sMeta.cstr() );
}


static void operator>> ( InputBuffer_c & tIn, ShardJobReply_t & tReply )
{
	tReply.m_sError = tIn.GetString();
	tReply.m_bSynced = !!tIn.GetByte();
	tReply.m_dRunning.Resize ( GetCount ( tIn ) );
	for ( int64_t & iChangeId : tReply.m_dRunning )
		iChangeId = (int64_t)tIn.GetUint64();

	tReply.m_tState.m_dClusters.Resize ( GetCount ( tIn ) );
	for ( auto & tCluster : tReply.m_tState.m_dClusters )
	{
		tCluster.m_sName = tIn.GetString();
		tCluster.m_bSynced = !!tIn.GetByte();
		tCluster.m_bStarting = !!tIn.GetByte();
		tCluster.m_iSeqNo = (int64_t)tIn.GetUint64();
		GetStrings ( tIn, tCluster.m_dView );
		GetStrings ( tIn, tCluster.m_dPrimaryView );
		tCluster.m_bUsed = !!tIn.GetByte();
		tCluster.m_bStale = !!tIn.GetByte();
		tCluster.m_bLastToLeave = !!tIn.GetByte();
		tCluster.m_bLacksRows = !!tIn.GetByte();
		tCluster.m_bStuck = !!tIn.GetByte();
		tIn.GetBytes ( tCluster.m_tUuid.data(), (int)tCluster.m_tUuid.size() );
		tCluster.m_bNoState = !!tIn.GetByte();
	}

	tReply.m_tState.m_dCopies.Resize ( GetCount ( tIn ) );
	for ( auto & tCopy : tReply.m_tState.m_dCopies )
	{
		tCopy.m_iShard = tIn.GetInt();
		tCopy.m_sCluster = tIn.GetString();
		tCopy.m_iVersion = (int64_t)tIn.GetUint64();
	}

	tReply.m_tState.m_dRouted.Resize ( GetCount ( tIn ) );
	for ( auto & dNodes : tReply.m_tState.m_dRouted )
		GetStrings ( tIn, dNodes );
	tReply.m_sMeta = tIn.GetString();
}


static void operator<< ( ISphOutputBuffer & tOut, const ShardJobRequest_t & tReq )
{
	tOut.SendString ( tReq.m_sCluster.cstr() );
	tOut.SendArray ( tReq.m_dJob );
}


static void operator>> ( InputBuffer_c & tIn, ShardJobRequest_t & tReq )
{
	tReq.m_sCluster = tIn.GetString();
	int iLen = tIn.GetInt();
	if ( iLen<0 || iLen>tIn.HasBytes() )
		return;

	tReq.m_dJob.Resize ( iLen );
	tIn.GetBytes ( tReq.m_dJob.Begin(), iLen );
}


using ClusterShardJob_c = ClusterCommand_T<E_CLUSTER::SHARD_JOB, ShardJobRequest_t, ShardJobReply_t>;


// false when a node was not reached or refused the job
static bool PerformShardJob ( VectorAgentConn_t & dAgents, bool bRetry )
{
	ClusterShardJob_c tReq;
	bool bOk = PerformRemoteTasksWrap ( dAgents, tReq, tReq, bRetry );
	for ( const AgentConn_t * pAgent : dAgents )
	{
		if ( !pAgent->m_bSuccess || ClusterShardJob_c::GetRes ( *pAgent ).m_sError.IsEmpty() )
			continue;

		TlsMsg::Err().Appendf ( "'%s:%d': %s", pAgent->m_tDesc.m_sAddr.cstr(), pAgent->m_tDesc.m_iPort, ClusterShardJob_c::GetRes ( *pAgent ).m_sError.cstr() );
		bOk = false;
	}
	return bOk;
}


static void SaveJob ( const ShardJob_t & tJob, CSphVector<BYTE> & dOut )
{
	dOut.Reset();
	MemoryWriter_c tOut ( dOut );
	tOut.PutByte ( (BYTE)tJob.m_eStep );
	tOut.PutString ( tJob.m_sTable );
	tOut.PutOffset ( tJob.m_iSeqNo );
	tOut.PutOffset ( tJob.m_iChangeId );
	tOut.PutOffset ( tJob.m_iTimeoutSec );
	tOut.PutDword ( tJob.m_iShards );
	tOut.PutByte ( (BYTE)tJob.m_tAction.m_eKind );
	tOut.PutString ( tJob.m_tAction.m_sCluster );
	tOut.PutString ( tJob.m_tAction.m_sDonor );
	tOut.PutDword ( tJob.m_tAction.m_iShard );
	tOut.PutOffset ( tJob.m_tAction.m_iVersion );
	tOut.PutByte ( tJob.m_tAction.m_bUnused );
	tOut.PutOffset ( tJob.m_iFirstVersion );
	tOut.PutOffset ( tJob.m_iVersion );
	SaveLayout ( tJob.m_dLayout, tOut );
	SaveArray ( tJob.m_dDefinition, tOut );
}


// an action must not reach beyond the shards: a cluster of the user is never touched
static bool LoadAction ( InputBuffer_c & tIn, ShardAction_t & tAction )
{
	BYTE uKind = tIn.GetByte();
	tAction.m_eKind = (ShardAction_e)uKind;
	if ( uKind>(BYTE)ShardAction_e::TOTAL || !ReadString ( tIn, tAction.m_sCluster ) || !ReadString ( tIn, tAction.m_sDonor ) )
		return false;

	tAction.m_iShard = (int)tIn.GetLSBDword();
	tAction.m_iVersion = (int64_t)tIn.GetLSBUint64();
	tAction.m_bUnused = !!tIn.GetByte();
	return ( tAction.m_sCluster.IsEmpty() || IsShardClusterName ( tAction.m_sCluster ) ) && tAction.m_iShard>=-1 && tAction.m_iShard<MAX_SHARDS;
}


static bool LoadJob ( const VecTraits_T<BYTE> & dIn, ShardJob_t & tJob )
{
	InputBuffer_c tIn ( dIn );
	BYTE uStep = tIn.GetByte();
	tJob.m_eStep = (ShardJobStep_e)uStep;
	if ( uStep>(BYTE)ShardJobStep_e::FORGET || !ReadString ( tIn, tJob.m_sTable ) )
		return false;

	// the steps which are about the cluster name no table
	bool bNoTable = tJob.m_eStep==ShardJobStep_e::CLEAN || tJob.m_eStep==ShardJobStep_e::KICK || tJob.m_eStep==ShardJobStep_e::FORGET;
	if ( !bNoTable && !IsValidShardedName ( tJob.m_sTable ) )
		return false;

	tJob.m_iSeqNo = (int64_t)tIn.GetLSBUint64();
	tJob.m_iChangeId = (int64_t)tIn.GetLSBUint64();
	tJob.m_iTimeoutSec = (int64_t)tIn.GetLSBUint64();
	tJob.m_iShards = (int)tIn.GetLSBDword();
	if ( tJob.m_iShards<0 || tJob.m_iShards>MAX_SHARDS || !LoadAction ( tIn, tJob.m_tAction ) )
		return false;

	tJob.m_iFirstVersion = (int64_t)tIn.GetLSBUint64();
	tJob.m_iVersion = (int64_t)tIn.GetLSBUint64();
	if ( !LoadLayout ( tIn, tJob.m_dLayout ) )
		return false;

	int iDefinition = ReadCount ( tIn );
	if ( iDefinition<0 )
		return false;

	tJob.m_dDefinition.Resize ( iDefinition );
	if ( iDefinition && !tIn.GetBytes ( tJob.m_dDefinition.Begin(), iDefinition ) )
		return false;

	return !tIn.GetError() && !tIn.HasBytes()
		&& ( tJob.m_eStep!=ShardJobStep_e::BUILD || IsSavedSettings ( tJob.m_dDefinition.Begin(), iDefinition ) );
}


static bool CreateShardTable ( const CSphString & sShard, const VecTraits_T<BYTE> & dDefinition, int64_t iVersion )
{
	std::unique_ptr<IndexSettingsContainer_i> pSettings { CreateIndexSettingsContainer() };
	MemoryReader_c tIn ( dDefinition.Begin(), dDefinition.GetLength() );
	pSettings->Load ( tIn );

	StrVec_t dWarnings;
	CSphString sError;
	if ( !CreateIndexFromSettings ( sShard, *pSettings, dWarnings, sError, false ) || !StampShard ( sShard, iVersion, sError ) )
		return TlsMsg::Err ( "%s", sError.cstr() );

	return true;
}


// the shard tables of a set which are not there yet. A job can be repeated
static bool CreateSetTables ( const ShardJob_t & tJob, const ShardSet_t & tSet, StrVec_t & dTables )
{
	bool bCreated = false;
	for ( int iShard : tSet.m_dShards )
	{
		cDistributedIndexRefPtr_t pPrepared = GetPreparedTable ( tJob.m_sTable, tJob.m_iChangeId );
		if ( !pPrepared )
			return TlsMsg::Err ( "the change of table '%s' was cancelled", tJob.m_sTable.cstr() );

		CSphString sShard = ShardName ( tJob.m_sTable, iShard );
		dTables.Add ( sShard );
		if ( GetServed ( sShard ) )
			continue;

		if ( !CreateShardTable ( sShard, tJob.m_dDefinition, AsShard ( pPrepared.Ptr() )->m_iFirstVersion ) )
			return false;

		bCreated = true;
	}

	CSphString sError;
	return !bCreated || SaveConfigInt ( sError ) || TlsMsg::Err ( "%s", sError.cstr() );
}


static bool RunClusterStatement ( bool bJoin, const CSphString & sCluster, const CSphString & sAtNode )
{
	StrVec_t dNames;
	CSphVector<SqlInsert_t> dValues;
	dNames.Add ( "path" );
	dValues.Add().m_sVal = sCluster;
	// the directory of the cluster has to exist
	MkDir ( GetDatadirPath ( sCluster ).cstr() );
	if ( !bJoin )
		return ClusterCreate ( sCluster, dNames, dValues, false );

	dNames.Add ( "at_node" );
	dValues.Add().m_sVal = sAtNode;
	return ClusterJoin ( sCluster, dNames, dValues, true );
}


// another node may delete a shard cluster at any moment; after a failure to take something out of it, whether that is why
static bool IsClusterGone ( const CSphString & sCluster )
{
	if ( CheckClusterExists ( sCluster ) )
		return false;

	TlsMsg::ResetErr();
	return true;
}


static bool AlterShardCluster ( const CSphString & sCluster, StrVec_t & dTables, bool bAdd )
{
	if ( dTables.IsEmpty() )
		return true;

	CSphString sError;
	return ClusterAlter ( sCluster, dTables, bAdd, sError ) || ( !bAdd && IsClusterGone ( sCluster ) ) || TlsMsg::Err ( "%s", sError.cstr() );
}


// the tables among dTables which belong to the cluster, or to none when it is empty
static StrVec_t FilterByCluster ( const StrVec_t & dTables, const CSphString & sCluster )
{
	StrVec_t dResult;
	for ( const auto & sTable : dTables )
	{
		cServedIndexRefPtr_c pServed = GetServed ( sTable );
		if ( pServed && pServed->m_sCluster==sCluster )
			dResult.Add ( sTable );
	}
	return dResult;
}


// a new cluster gets its tables while this node is alone in it, so nothing is sent then. One which an earlier table made
// has its members already and sends them the new shard at once, also to one which has not applied the PREPARE yet
static bool BuildShards ( const ShardJob_t & tJob )
{
	for ( const auto & tSet : GetShardSets ( tJob.m_dLayout ) )
	{
		if ( tSet.m_dNodes[0]!=szIncomingProto() )
			continue;

		StrVec_t dTables;
		if ( !CreateSetTables ( tJob, tSet, dTables ) )
			return false;

		if ( tSet.m_sCluster.IsEmpty() )
			continue;

		if ( !CheckClusterExists ( tSet.m_sCluster ) && !RunClusterStatement ( false, tSet.m_sCluster, CSphString() ) )
			return false;

		StrVec_t dNew = FilterByCluster ( dTables, CSphString() );
		if ( !AlterShardCluster ( tSet.m_sCluster, dNew, true ) )
			return false;
	}
	return true;
}


static bool JoinShardClusters ( const ShardJob_t & tJob )
{
	CSphString sMe = szIncomingProto();
	for ( const auto & tSet : GetShardSets ( tJob.m_dLayout ) )
		if ( !tSet.m_sCluster.IsEmpty() && tSet.m_dNodes[0]!=sMe && tSet.m_dNodes.Contains ( sMe )
			&& !CheckClusterExists ( tSet.m_sCluster ) && !RunClusterStatement ( true, tSet.m_sCluster, tSet.m_dNodes[0] ) )
			return false;

	return true;
}


// whatever asks for it, the shards of a table which is still there are kept
static bool IsTableThere ( const CSphString & sTable )
{
	if ( !GetDistr ( sTable ) )
		return false;

	sphWarning ( "sharded table '%s' is there, its shards are kept", sTable.cstr() );
	return true;
}


// out of their clusters and off this node
static bool DeleteShards ( const StrVec_t & dShards )
{
	for ( const auto & sShard : dShards )
	{
		CSphString sCluster = GetShardTableCluster ( sShard );
		if ( sCluster.IsEmpty() )
			continue;

		StrVec_t dTable;
		dTable.Add ( sShard );
		CSphString sError;
		bool bOk = true;
		if ( IsShardClusterUsed ( sCluster ) )
			bOk = AlterShardCluster ( sCluster, dTable, false );
		else if ( CheckClusterIsHealthy ( sCluster ) )
			bOk = GloballyDeleteCluster ( sCluster, sError ) || IsClusterGone ( sCluster ) || TlsMsg::Err ( "%s", sError.cstr() );
		else
			ClusterDelete ( sCluster ); // false only when it is gone already

		if ( !bOk )
			return false;
	}

	ConfigChange_c tChange;
	CSphString sError;
	return ( tChange.IsAllowed ( sError ) && RemoveTables ( dShards, sError ) && SaveConfigInt ( sError ) ) || TlsMsg::Err ( "%s", sError.cstr() );
}


static bool RemoveDroppedShards ( const CSphString & sTable, int iShards )
{
	StrVec_t dShards;
	for ( int i=0; i<iShards; ++i )
		dShards.Add ( ShardName ( sTable, i ) );

	if ( !DeleteShards ( dShards ) )
		return false;

	UnmarkShardingChange ( sTable );
	return true;
}


// only what this change made on this node is deleted: a table which has the name of a shard proves nothing
static bool IsRemovedHere ( const ShardJob_t & tJob )
{
	std::optional<ShardingMark_t> tMark = ReadShardingMark ( tJob.m_sTable );
	return tMark && tMark->m_bDrop && tMark->m_iChangeId==tJob.m_iChangeId;
}


// the shard tables of the dropped table which this node has to remove: all of them while it has the mark of the removal.
// A shard which arrived after the node had removed the others and the mark is told by its stamp
static StrVec_t GetRemovedShards ( const ShardJob_t & tJob )
{
	bool bMarked = IsRemovedHere ( tJob );
	StrVec_t dShards;
	for ( int i=0; i<GetShardCount ( tJob.m_dLayout ); ++i )
	{
		CSphString sShard = ShardName ( tJob.m_sTable, i );
		cServedIndexRefPtr_c pServed = GetServed ( sShard );
		if ( bMarked || ( tJob.m_iVersion && pServed && IsCopyOfTable ( pServed->m_iShardLayoutVersion, tJob.m_iFirstVersion, tJob.m_iVersion ) ) )
			dShards.Add ( sShard );
	}
	return dShards;
}


// the clusters are those which the node has, not those of a layout: a table which is dropped in the middle of a change
// has some of the target as well. The first node of a cluster acts for it
static bool DetachFromClusters ( const StrVec_t & dShards )
{
	for ( const auto & sCluster : ClusterGetNames() )
	{
		if ( !IsShardClusterName ( sCluster ) )
			continue;

		// a cluster without a majority cannot be changed: each node leaves it when it removes its shards
		StrVec_t dMembers = GetShardingNodes ( sCluster );
		if ( dMembers.IsEmpty() || dMembers[0]!=szIncomingProto() || !CheckClusterIsHealthy ( sCluster ) )
			continue;

		if ( !IsShardClusterUsed ( sCluster ) )
		{
			CSphString sError;
			if ( !GloballyDeleteCluster ( sCluster, sError ) && !IsClusterGone ( sCluster ) )
				return TlsMsg::Err ( "%s", sError.cstr() );
			continue;
		}

		StrVec_t dTables = FilterByCluster ( dShards, sCluster );
		if ( !AlterShardCluster ( sCluster, dTables, false ) )
			return false;
	}
	return true;
}


static bool DetachShards ( const ShardJob_t & tJob )
{
	return IsTableThere ( tJob.m_sTable ) || !IsRemovedHere ( tJob ) || DetachFromClusters ( GetRemovedShards ( tJob ) );
}


static bool RemoveShards ( const ShardJob_t & tJob )
{
	if ( IsTableThere ( tJob.m_sTable ) )
		return true;

	// every node has detached by now, so no move of the table is on its way any more. The first node of a cluster may have
	// done that before a shard arrived in it, so it detaches again as long as one of them is in a cluster
	int64_t tmDeadline = sphMicroTimer() + tJob.m_iTimeoutSec*1000000;
	StrVec_t dShards = GetRemovedShards ( tJob );
	while ( dShards.any_of ( [] ( const CSphString & sShard ) { return !GetShardTableCluster ( sShard ).IsEmpty(); } ) && sphMicroTimer()<tmDeadline && !sphInterrupted() )
	{
		// what fails now is tried again, and what is left at the end is taken out below
		if ( !DetachFromClusters ( dShards ) )
			TlsMsg::ResetErr();
		// the detach takes a while, and a daemon which stops does not try again
		if ( sphInterrupted() )
			break;
		Threads::Coro::SleepMsec ( APPLY_CHECK_MS );
		dShards = GetRemovedShards ( tJob );
	}

	if ( IsRemovedHere ( tJob ) )
		return RemoveDroppedShards ( tJob.m_sTable, GetShardCount ( tJob.m_dLayout ) );

	return dShards.IsEmpty() || DeleteShards ( dShards );
}


// a sharded table of one node which ALTER CLUSTER ADD took into the cluster, along with its shards
bool IsAddedWithShards ( const ShardIndex_c & tShard )
{
	return tShard.m_dLocal.any_of ( [&tShard] ( const CSphString & sLocal )
	{
		cServedIndexRefPtr_c pServed = GetServed ( sLocal );
		return pServed && pServed->m_sCluster==tShard.m_sCluster;
	});
}


// shard tables of the name which this node has from an earlier table of it: they are no copies of the shards of tShard
static StrVec_t FindEarlierCopies ( const CSphString & sTable, const ShardIndex_c & tShard )
{
	StrVec_t dEarlier;
	// an earlier table may have had more shards
	for ( int iShard=0; iShard<MAX_SHARDS; ++iShard )
	{
		CSphString sShard = ShardName ( sTable, iShard );
		cServedIndexRefPtr_c pServed = GetServed ( sShard );
		if ( pServed && !IsCopyOfTable ( pServed->m_iShardLayoutVersion, tShard.m_iFirstVersion, tShard.m_iLayoutVersion ) )
			dEarlier.Add ( sShard );
	}

	return dEarlier;
}


// this node alone leaves the clusters of the copies, as their other members may have the copies of the present table
// there, and removes them. The caller holds g_tShardClusterLock
static bool RemoveEarlierCopies ( const StrVec_t & dShards )
{
	if ( dShards.IsEmpty() )
		return true;

	for ( const auto & sShard : dShards )
	{
		CSphString sCluster;
		if ( cServedIndexRefPtr_c pServed = GetServed ( sShard ) )
			sCluster = pServed->m_sCluster;
		sphInfo ( "removing table '%s', which an earlier table of the name left", sShard.cstr() );
		if ( !sCluster.IsEmpty() && CheckClusterExists ( sCluster ) )
			ClusterDelete ( sCluster );
	}

	ConfigChange_c tChange;
	CSphString sError;
	return ( tChange.IsAllowed ( sError ) && RemoveTables ( dShards, sError ) && SaveConfigInt ( sError ) ) || TlsMsg::Err ( "%s", sError.cstr() );
}


static bool RemoveEarlierCopies ( const ShardJob_t & tJob )
{
	cDistributedIndexRefPtr_t pPrepared = GetPreparedTable ( tJob.m_sTable, tJob.m_iChangeId );
	return !pPrepared || RemoveEarlierCopies ( FindEarlierCopies ( tJob.m_sTable, *AsShard ( pPrepared.Ptr() ) ) );
}


// a node which joins takes the wrapper as the donor has it; which lines it gets follows from the layout. Nothing is
// removed here: the join holds the lock of the cluster operations until this is done
static bool ReceiveWrapper ( const CSphString & sCluster, const ShardJob_t & tJob )
{
	const CSphString & sTable = tJob.m_sTable;
	if ( GetServed ( sTable ) )
		return TlsMsg::Err ( "table '%s' already exists", sTable.cstr() );
	if ( !CanReplaceIndex ( sCluster, sTable ) )
		return false;

	{
		cDistributedIndexRefPtr_t pDist = GetDistr ( sTable );
		const ShardIndex_c * pOld = AsShard ( pDist.Ptr() );
		// a table of this node only, or of a cluster which it left, would lose its definition
		if ( pOld && pOld->m_sCluster.IsEmpty() && pOld->m_sLeftCluster!=sCluster && !GetUnfinishedShards ( sTable ) )
		{
			// plain DROP TABLE refuses a table which has no layout and reads system tables
			const CSphString sHow = pOld->m_dLayout.IsEmpty() ? SphSprintf ( " with DROP TABLE %s OPTION force=1", sTable.cstr() ) : CSphString();
			return TlsMsg::Err ( "sharded table '%s' of this node is not a part of cluster '%s', drop it%s before the join", sTable.cstr(), sCluster.cstr(), sHow.scstr() );
		}
	}

	CSphString sMeta ( (const char *)tJob.m_dDefinition.Begin(), tJob.m_dDefinition.GetLength() );
	DistributedIndexRefPtr_t pIdx ( new ShardIndex_c );
	ShardIndex_c & tShard = *AsShard ( pIdx.Ptr() );
	CSphString sError;
	if ( !LoadSentTable ( sTable, sMeta, tShard, sError ) )
		return TlsMsg::Err ( "%s", sError.cstr() );
	// the cluster is assigned only after the whole transfer. A join which breaks off before that, or a transfer which
	// starts over, leaves a table which the next one may replace
	tShard.m_sLeftCluster = sCluster;

	// a shard which only this node holds and does not have came back with an empty data directory: the table is taken
	// anyway, or the node could never join
	CSphVector<StrVec_t> dHolders = GetShardHolders ( tShard.m_dLayout );
	ARRAY_FOREACH ( iShard, dHolders )
		if ( dHolders[iShard].GetLength()==1 && dHolders[iShard][0]==szIncomingProto() && !HasShardCopy ( ShardName ( sTable, iShard ), tShard ) )
			sphWarning ( "sharded table '%s': shard %d is missing on this node, which held its only copy", sTable.cstr(), iShard );

	CSphConfigSection hIndex;
	hIndex.AddEntry ( "type", "shard" );
	AddShardParts ( sTable, tShard, hIndex );
	if ( !SetShardParts ( tShard, sTable.cstr(), hIndex, sError ) )
		return TlsMsg::Err ( "%s", sError.cstr() );

	g_pDistIndexes->AddOrReplace ( pIdx, sTable );
	// left by an earlier table of the name: the next start would take this one for it
	if ( ReadShardingMark ( sTable ) )
		UnmarkShardingChange ( sTable );

	return ( SaveShardMeta ( sTable.cstr(), tShard, sError ) && SaveConfigInt ( sError ) ) || TlsMsg::Err ( "%s", sError.cstr() );
}


bool SendShardedTable ( const CSphString & sCluster, const CSphString & sTable, const ShardIndex_c & tShard, const CSphString & sUser, const VecTraits_T<AgentDesc_t> & dNodes )
{
	// such a table cannot be sent: the joiner would route to this node instead of its own copies of the shards
	if ( IsAddedWithShards ( tShard ) )
		return TlsMsg::Err ( "unsupported distributed table type 'shard' for '%s:%s'", sCluster.cstr(), sTable.cstr() );

	CSphString sMeta, sError;
	if ( !ReadShardMetaFile ( tShard, sMeta, sError ) )
		return TlsMsg::Err ( "%s", sError.cstr() );

	ShardJob_t tJob;
	tJob.m_eStep = ShardJobStep_e::RECEIVE;
	tJob.m_sTable = sTable;
	tJob.m_dDefinition.Append ( sMeta.cstr(), sMeta.Length() );

	ShardJobRequest_t tRequest;
	tRequest.m_sCluster = sCluster;
	SaveJob ( tJob, tRequest.m_dJob );
	auto dAgents = ClusterShardJob_c::MakeAgents ( dNodes, sUser, ReplicationTimeoutQuery(), tRequest );
	return PerformShardJob ( dAgents, true );
}


// a node which refused to prepare must not take part, or CREATE would succeed without it
static bool CheckPrepared ( const ShardJob_t & tJob )
{
	{
		ScopedMutex_t tLock ( g_tRefusalLock );
		const auto * pRefusal = g_hRefusals ( tJob.m_sTable );
		if ( pRefusal && pRefusal->first==tJob.m_iChangeId )
			return TlsMsg::Err ( "%s", pRefusal->second.cstr() );
	}

	return GetPreparedTable ( tJob.m_sTable, tJob.m_iChangeId ) || TlsMsg::Err ( "the change of table '%s' was cancelled", tJob.m_sTable.cstr() );
}


// the one place which deletes the copy of a shard of a table which is there. It is safe as the table is not read from
// that copy: without a change the layout does not give the shard to this node, and during one the shard is moved from
// another node, so this copy gets no writes
static bool DropShardCopy ( const CSphString & sTable, int iShard )
{
	cDistributedIndexRefPtr_t pDist = GetDistr ( sTable );
	const ShardIndex_c * pShard = AsShard ( pDist.Ptr() );
	CSphString sShard = ShardName ( sTable, iShard );
	if ( !pShard || !GetServed ( sShard ) )
		return true;

	CSphString sMe = szIncomingProto();
	const ShardTarget_t & tTarget = pShard->m_tTarget;
	CSphVector<StrVec_t> dHolders = GetShardHolders ( tTarget.m_iChangeId ? tTarget.m_dLayout : pShard->m_dLayout );
	bool bMoves = iShard<tTarget.m_dSources.GetLength() && !tTarget.m_dSources[iShard].IsEmpty();
	if ( bMoves ? tTarget.m_dSources[iShard]==sMe : ( iShard<dHolders.GetLength() && dHolders[iShard].Contains ( sMe ) ) )
		return TlsMsg::Err ( "shard table '%s' is needed on this node and is kept", sShard.cstr() );

	StrVec_t dTable;
	dTable.Add ( sShard );
	CSphString sCluster;
	if ( cServedIndexRefPtr_c pServed = GetServed ( sShard ) )
		sCluster = pServed->m_sCluster;
	if ( !sCluster.IsEmpty() && CheckClusterExists ( sCluster ) && !AlterShardCluster ( sCluster, dTable, false ) )
		return false;

	ConfigChange_c tChange;
	CSphString sError;
	return ( tChange.IsAllowed ( sError ) && RemoveTables ( dTable, sError ) && SaveConfigInt ( sError ) ) || TlsMsg::Err ( "%s", sError.cstr() );
}


// writes to the shard wait while it moves: what is written while its files are sent would be lost
static bool MoveShard ( const CSphString & sShard, const CSphString & sCluster )
{
	CSphString sOld;
	{
		cServedIndexRefPtr_c pServed = GetServed ( sShard );
		if ( !pServed )
			return TlsMsg::Err ( "table '%s' absent", sShard.cstr() );
		sOld = pServed->m_sCluster;
	}
	if ( sOld==sCluster )
		return true;

	ShardMove_c tMove ( sShard );
	StrVec_t dTable;
	dTable.Add ( sShard );
	if ( !sOld.IsEmpty() && !AlterShardCluster ( sOld, dTable, false ) )
		return false;
	if ( sCluster.IsEmpty() || AlterShardCluster ( sCluster, dTable, true ) )
		return true;

	CSphString sError = TlsMsg::szError();
	// the replicas which it had get its writes again
	if ( !sOld.IsEmpty() && !AlterShardCluster ( sOld, dTable, true ) )
		sphWarning ( "table '%s' is in no cluster: %s", sShard.cstr(), TlsMsg::szError() );

	return TlsMsg::Err ( "%s", sError.cstr() );
}


static bool RestartShardCluster ( const CSphString & sCluster, bool bNewHistory );


static bool RunShardAction ( const ShardJob_t & tJob )
{
	const ShardAction_t & tAction = tJob.m_tAction;
	const CSphString & sCluster = tAction.m_sCluster;
	// what was asked for a table which is gone is not needed. But while the tables of Buddy are here, a node may be without
	// the table whose cluster has to come back, as a move which was cut leaves it so: the actions on a cluster still run
	if ( !GetDistr ( tJob.m_sTable ) && ( tAction.m_iShard>=0 || GetBuddyTables().IsEmpty() ) )
		return true;

	CSphString sShard = tAction.m_iShard<0 ? CSphString() : ShardName ( tJob.m_sTable, tAction.m_iShard );
	CSphString sError;
	switch ( tAction.m_eKind )
	{
	case ShardAction_e::LEAVE:
		// the leader saw the tables of its user cluster and what the nodes reported; a table may have come since
		if ( tAction.m_bUnused && IsShardClusterUsed ( sCluster ) )
			return true;
		if ( !CheckClusterExists ( sCluster ) )
			return true;
		ClusterDelete ( sCluster );
		return SaveConfigInt ( sError ) || TlsMsg::Err ( "%s", sError.cstr() );

	case ShardAction_e::DROP_OTHER_COPY:
	case ShardAction_e::DROP_COPY:
		return DropShardCopy ( tJob.m_sTable, tAction.m_iShard );

	case ShardAction_e::BOOTSTRAP:
		// the leader has one restarted only where no write can be lost: the history goes on
		return RestartShardCluster ( sCluster, false );

	case ShardAction_e::CREATE:
		return CheckClusterExists ( sCluster ) || RunClusterStatement ( false, sCluster, CSphString() );

	case ShardAction_e::JOIN:
		return CheckClusterExists ( sCluster ) || RunClusterStatement ( true, sCluster, tAction.m_sDonor );

	case ShardAction_e::MOVE:
		return MoveShard ( sShard, sCluster );

	case ShardAction_e::STAMP:
		return ( StampShard ( sShard, tAction.m_iVersion, sError ) && SaveConfigInt ( sError ) ) || TlsMsg::Err ( "%s", sError.cstr() );

	case ShardAction_e::DELETE_CLUSTER:
		return !CheckClusterExists ( sCluster ) || IsShardClusterUsed ( sCluster )
			|| GloballyDeleteCluster ( sCluster, sError ) || IsClusterGone ( sCluster ) || TlsMsg::Err ( "%s", sError.cstr() );

	default:
		return TlsMsg::Err ( "unknown action of a shard job" );
	}
}


// copies which a node kept of a table dropped after EXIT CLUSTER go once they are in no shard cluster: while the node is a
// member of it, the other nodes may write to them. The node leaves the shard clusters which no table here uses
static bool RemoveKeptCopies ( const CSphString & sTable, int iShards )
{
	StrVec_t dFree;
	bool bKept = false;
	for ( int i=0; i<iShards; ++i )
	{
		CSphString sShard = ShardName ( sTable, i );
		CSphString sCluster = GetShardTableCluster ( sShard );
		if ( IsShardClusterName ( sCluster ) && !IsShardClusterUsedByTable ( sCluster ) )
		{
			ClusterDelete ( sCluster );
			sCluster = GetShardTableCluster ( sShard );
		}

		if ( sCluster.IsEmpty() )
			dFree.Add ( sShard );
		else
			bKept = true;
	}

	ConfigChange_c tChange;
	CSphString sError;
	if ( !tChange.IsAllowed ( sError ) || !RemoveTables ( dFree, sError ) || !SaveConfigInt ( sError ) )
		return TlsMsg::Err ( "%s", sError.cstr() );

	if ( !bKept )
		UnmarkShardingChange ( sTable );
	return true;
}


// the caller holds g_tShardClusterLock
static void RemoveMarkedShards()
{
	for ( const auto & sTable : GetMarkedTables() )
	{
		std::optional<ShardingMark_t> tMark = ReadShardingMark ( sTable );
		// only what a command of the cluster or a DROP after EXIT CLUSTER dropped: the statements and the start finish the rest
		if ( !tMark || !tMark->m_bDrop || !tMark->m_iChangeId || GetDistr ( sTable ) )
			continue;

		if ( !( tMark->IsKeptCopies() ? RemoveKeptCopies ( sTable, tMark->m_iShards ) : RemoveDroppedShards ( sTable, tMark->m_iShards ) ) )
			sphWarning ( "sharded table '%s': its shards are not removed yet: %s", sTable.cstr(), TlsMsg::szError() );
		TlsMsg::ResetErr();
	}
}


void RemoveLeftShards()
{
	Threads::ScopedCoroMutex_t tLock { g_tShardClusterLock };
	RemoveMarkedShards();
}


bool DropExitedShardedTable ( const CSphString & sTable, int iShards, CSphString & sError )
{
	// held until the wrapper is gone: two drops at once must not each take the other table for a user of their cluster
	Threads::ScopedCoroMutex_t tLock { g_tShardClusterLock };
	StrVec_t dClusters;
	{
		cDistributedIndexRefPtr_t pDist = GetDistr ( sTable );
		const ShardIndex_c * pShard = AsShard ( pDist.Ptr() );
		if ( !pShard || !pShard->m_bExited )
		{
			sError.SetSprintf ( "table '%s' is being changed, retry later", sTable.cstr() );
			return false;
		}
		dClusters = GetUsedShardClusters ( { pShard->m_dLayout, pShard->m_tTarget } );
	}

	if ( !MarkShardingChange ( sTable, iShards, true, sError, KEPT_COPIES_CHANGE_ID ) )
		return false;

	StrVec_t dWrapper;
	dWrapper.Add ( sTable );
	{
		ConfigChange_c tChange;
		if ( !tChange.IsAllowed ( sError ) || ( !RemoveTables ( dWrapper, sError ) && GetDistr ( sTable ) ) )
		{
			UnmarkShardingChange ( sTable );
			return false;
		}
		if ( !SaveConfigInt ( sError ) )
			return false;
	}

	// also a cluster of the table which has no copy here: the node would act for it later without knowing this table
	for ( const auto & sCluster : dClusters )
		if ( CheckClusterExists ( sCluster ) && !IsShardClusterUsedByTable ( sCluster ) )
			ClusterDelete ( sCluster );

	// the copies of this table, and those which earlier drops kept in the clusters which are free now
	RemoveMarkedShards();
	return SaveConfigInt ( sError );
}


bool SetLeftCluster ( const CSphString & sTable, const ShardIndex_c & tTable, const CSphString & sCluster, bool bExited, CSphString & sError )
{
	DistributedIndexRefPtr_t pIdx ( tTable.Clone() );
	ShardIndex_c & tShard = *AsShard ( pIdx.Ptr() );
	tShard.m_sLeftCluster = sCluster;
	tShard.m_bExited = bExited;
	if ( !SaveShardMeta ( sTable.cstr(), tShard, sError ) )
		return false;

	g_pDistIndexes->AddOrReplace ( pIdx, sTable );
	return true;
}


void MarkShardTablesLeft ( const CSphString & sCluster, const VecTraits_T<CSphString> & dTables, bool bExited )
{
	for ( const auto & sTable : dTables )
	{
		cDistributedIndexRefPtr_t pDist = GetDistr ( sTable );
		const ShardIndex_c * pShard = AsShard ( pDist.Ptr() );
		if ( !pShard || pShard->m_dLayout.IsEmpty() || ( pShard->m_sLeftCluster==sCluster && pShard->m_bExited==bExited ) )
			continue;

		CSphString sError;
		if ( !SetLeftCluster ( sTable, *pShard, sCluster, bExited, sError ) )
			sphWarning ( "sharded table '%s': %s", sTable.cstr(), sError.cstr() );
	}
}


// a table may also leave a cluster by ALTER CLUSTER DROP, and then its other nodes keep their shards. It was dropped when
// none of them has any
static bool IsDroppedElsewhere ( const CSphString & sCluster, const CSphString & sTable, const ShardLayout_t & dLayout, const StrVec_t & dView )
{
	StrVec_t dOthers;
	for ( const auto & tNode : dLayout )
		if ( tNode.m_sNode!=szIncomingProto() )
		{
			if ( !dView.Contains ( tNode.m_sNode ) )
				return false;
			dOthers.Add ( tNode.m_sNode );
		}

	if ( dOthers.IsEmpty() )
		return false;

	CSphVector<ShardReport_t> dReports = AskShardNodes ( sCluster, sTable, GetShardCount ( dLayout ), dOthers );
	return dReports.GetLength()==dOthers.GetLength()
		&& dReports.all_of ( [] ( const ShardReport_t & tReport ) { return tReport.m_bSynced && tReport.m_tState.m_dCopies.IsEmpty(); } );
}


// only tables which carry the mark of a layout are shards of a cluster's table, whatever their names say
static bool AreShardsStamped ( const CSphString & sTable, int iShards )
{
	for ( int i=0; i<iShards; ++i )
		if ( cServedIndexRefPtr_c pServed = GetServed ( ShardName ( sTable, i ) ); pServed && !pServed->m_iShardLayoutVersion )
			return false;

	return true;
}


// a table which this node still has and the cluster has not: its wrapper and shards go, later when they cannot go now.
// The caller holds g_tShardClusterLock
static bool DropLeftTable ( const CSphString & sTable, int iShards, CSphString & sError )
{
	// with the ID of a change the mark is one which the next round goes on with
	return MarkShardingChange ( sTable, iShards, true, sError, UidShort() ) && DropIndexInt ( sTable, false, true, sError ) && RemoveDroppedShards ( sTable, iShards );
}


static void RemoveUnfinishedTable ( const CSphString & sTable )
{
	Threads::ScopedCoroMutex_t tLock { g_tShardClusterLock };
	int iShards = GetUnfinishedShards ( sTable );
	if ( !iShards )
		return;

	sphInfo ( "sharded table '%s': removing what a CREATE TABLE which ended without this node left", sTable.cstr() );
	CSphString sError;
	if ( !DropLeftTable ( sTable, iShards, sError ) )
		sphWarning ( "sharded table '%s': it is not removed yet: %s", sTable.cstr(), sError.IsEmpty() ? TlsMsg::szError() : sError.cstr() );
	TlsMsg::ResetErr();
}


bool RemoveTablesDroppedWhileAway ( const CSphString & sCluster, const StrVec_t & dView )
{
	CSphVector<std::pair<CSphString, ShardLayout_t>> dLeft;
	{
		auto pDistributed = g_pDistIndexes->GetHash();
		for ( const auto & tIt : *pDistributed )
		{
			const ShardIndex_c * pShard = AsShard ( tIt.second.Ptr() );
			// after EXIT CLUSTER the table is the node's own, whatever the cluster has
			if ( pShard && pShard->m_sCluster.IsEmpty() && pShard->m_sLeftCluster==sCluster && !pShard->m_bExited )
				dLeft.Add ( { tIt.first, pShard->m_dLayout } );
		}
	}

	bool bRemoved = true;
	for ( const auto & [sTable, dLayout] : dLeft )
	{
		int iShards = GetShardCount ( dLayout );
		if ( !AreShardsStamped ( sTable, iShards ) || !IsDroppedElsewhere ( sCluster, sTable, dLayout, dView ) )
			continue;

		sphInfo ( "sharded table '%s' was dropped while this node was away, removing its shards", sTable.cstr() );
		Threads::ScopedCoroMutex_t tLock { g_tShardClusterLock };
		CSphString sError;
		if ( !DropLeftTable ( sTable, iShards, sError ) )
		{
			sphWarning ( "sharded table '%s': it is not removed yet: %s", sTable.cstr(), sError.IsEmpty() ? TlsMsg::szError() : sError.cstr() );
			bRemoved = false;
		}
		TlsMsg::ResetErr();
	}

	return bRemoved;
}


// which shard clusters tables of this node use, and in which of them a copy here may lack writes
static void ReportClusterUse ( CSphVector<ShardClusterState_t> & dClusters )
{
	for ( auto & tCluster : dClusters )
		tCluster.m_bUsed = IsShardClusterUsed ( tCluster.m_sName );

	StrVec_t dTables;
	{
		auto pDistributed = g_pDistIndexes->GetHash();
		for ( const auto & tIt : *pDistributed )
			if ( AsShard ( tIt.second.Ptr() ) )
				dTables.Add ( tIt.first );
	}

	for ( const auto & sTable : dTables )
	{
		cDistributedIndexRefPtr_t pDist = GetDistr ( sTable );
		const ShardIndex_c * pShard = AsShard ( pDist.Ptr() );
		if ( !pShard || pShard->m_sCluster.IsEmpty() )
			continue;

		// without its user cluster the node does not know whether the versions here are still the latest
		std::optional<ClusterStatus_t> tUser = ClusterGetStatus ( pShard->m_sCluster );
		bool bBehind = !tUser || !tUser->m_bSynced;
		ARRAY_FOREACH ( iShard, pShard->m_dShardVersions )
		{
			cServedIndexRefPtr_c pServed = GetServed ( ShardName ( sTable, iShard ) );
			if ( !pServed || !IsCopyOfTable ( pServed->m_iShardLayoutVersion, pShard->m_iFirstVersion, pShard->m_iLayoutVersion )
				|| ( !bBehind && pServed->m_iShardLayoutVersion>=pShard->m_dShardVersions[iShard] ) )
				continue;

			for ( auto & tCluster : dClusters )
				if ( tCluster.m_sName==pServed->m_sCluster )
					tCluster.m_bStale = true;
		}
	}
}


StrVec_t GetRoutedNodes ( const DistributedIndex_t & tTable, const CSphString & sShard )
{
	StrVec_t dNodes;
	if ( tTable.m_dLocal.Contains ( sShard ) )
		dNodes.Add ( szIncomingProto() );

	for ( const auto & pAgent : tTable.m_dAgents )
		for ( const AgentDesc_t & tDesc : *pAgent )
			if ( tDesc.m_sIndexes==sShard )
				dNodes.Add ( SphSprintf ( "%s:%d", tDesc.m_sAddr.cstr(), tDesc.m_iPort ) );

	return dNodes;
}


static void ReportShards ( const CSphString & sCluster, const ShardJob_t & tJob, ShardJobReply_t & tReply )
{
	std::optional<ClusterStatus_t> tStatus = ClusterGetStatus ( sCluster );
	tReply.m_bSynced = tStatus && tStatus->m_bSynced;
	{
		ScopedMutex_t tLock ( g_tRunningLock );
		tReply.m_dRunning.Append ( g_dRunning );
	}

	for ( const auto & sName : ClusterGetNames() )
		if ( IsShardClusterName ( sName ) )
			if ( std::optional<ClusterStatus_t> tShard = ClusterGetStatus ( sName ) )
				tReply.m_tState.m_dClusters.Add ( { sName, tShard->m_bSynced, tShard->m_bStarting, tShard->m_iSeqNo, tShard->m_dView, tShard->m_dPrimaryView,
					false, false, tShard->m_bLastToLeave, tShard->m_bLacksRows,
					tShard->m_iOutOfPrimaryUs>=SHARD_STUCK_MEMBER_MS*1000, tShard->m_tUuid, tShard->m_bNoState } );
	ReportClusterUse ( tReply.m_tState.m_dClusters );

	// before the table is there, as for a takeover, every copy is one of it
	cDistributedIndexRefPtr_t pDist = GetDistr ( tJob.m_sTable );
	const ShardIndex_c * pShard = AsShard ( pDist.Ptr() );
	// a node which is catching up may not know the present table yet
	if ( pShard && tReply.m_bSynced )
		if ( !FindEarlierCopies ( tJob.m_sTable, *pShard ).IsEmpty() )
		{
			// only now, as the lock is held while shards move, and the state is asked for then too
			Threads::ScopedCoroMutex_t tLock { g_tShardClusterLock };
			// looked for again: a shard which was being built has its version by now
			cDistributedIndexRefPtr_t pNow = GetDistr ( tJob.m_sTable );
			const ShardIndex_c * pNowShard = AsShard ( pNow.Ptr() );
			if ( pNowShard && !RemoveEarlierCopies ( FindEarlierCopies ( tJob.m_sTable, *pNowShard ) ) )
			{
				sphWarning ( "sharded table '%s': %s", tJob.m_sTable.cstr(), TlsMsg::szError() );
				TlsMsg::ResetErr();
			}
		}

	for ( int i=0; i<tJob.m_iShards; ++i )
		if ( cServedIndexRefPtr_c pServed = GetServed ( ShardName ( tJob.m_sTable, i ) ) )
			if ( !pShard || IsCopyOfTable ( pServed->m_iShardLayoutVersion, pShard->m_iFirstVersion, pShard->m_iLayoutVersion ) )
				tReply.m_tState.m_dCopies.Add ( { i, pServed->m_sCluster, pServed->m_iShardLayoutVersion } );

	// for a takeover, which has to know what each node routes to
	if ( !pShard )
		return;

	for ( int i=0; ; ++i )
	{
		StrVec_t dNodes = GetRoutedNodes ( *pDist, ShardName ( tJob.m_sTable, i ) );
		if ( i>=tJob.m_iShards && dNodes.IsEmpty() )
			break;
		tReply.m_tState.m_dRouted.Add ( dNodes );
	}

	CSphString sError;
	if ( pShard->m_dLayout.IsEmpty() && !ReadShardMetaFile ( *pShard, tReply.m_sMeta, sError ) )
		sphWarning ( "sharded table '%s': %s", tJob.m_sTable.cstr(), sError.cstr() );
}


static bool RunShardJob ( const CSphString & sCluster, const ShardJob_t & tJob, ShardJobReply_t & tReply )
{
	switch ( tJob.m_eStep )
	{
	// the node is not synced yet, so it cannot wait for a command
	case ShardJobStep_e::RECEIVE:
		return ReceiveWrapper ( sCluster, tJob );
	case ShardJobStep_e::STATUS:
		ReportShards ( sCluster, tJob, tReply );
		return true;
	case ShardJobStep_e::KICK:
		ScheduleShardingJob ( sCluster );
		return true;
	case ShardJobStep_e::CLEAN:
		RemoveLeftShards();
		RemoveUnfinishedTable ( tJob.m_sTable );
		return true;
	default:
		break;
	}

	auto tCommit = WaitClusterCommit ( sCluster, tJob.m_iSeqNo, tJob.m_iTimeoutSec );
	if ( !tCommit.second.IsEmpty() )
		return TlsMsg::Err ( "cluster '%s' did not apply the change: %s", sCluster.cstr(), tCommit.second.cstr() );

	if ( tJob.m_eStep==ShardJobStep_e::WAIT )
		return true;
	// without the lock: the statements which are waited for may wait for a shard to move
	if ( tJob.m_eStep==ShardJobStep_e::DRAIN )
		return WaitRetiredTables ( tJob.m_sTable, sphMicroTimer() + tJob.m_iTimeoutSec*1000000 );

	Threads::ScopedCoroMutex_t tLock { g_tShardClusterLock };
	switch ( tJob.m_eStep )
	{
	case ShardJobStep_e::BUILD:		return CheckPrepared ( tJob ) && RemoveEarlierCopies ( tJob ) && BuildShards ( tJob );
	case ShardJobStep_e::JOIN:		return CheckPrepared ( tJob ) && RemoveEarlierCopies ( tJob ) && JoinShardClusters ( tJob );
	case ShardJobStep_e::DETACH:	return DetachShards ( tJob );
	case ShardJobStep_e::REMOVE:	return RemoveShards ( tJob );
	case ShardJobStep_e::ACTION:	return RunShardAction ( tJob );
	case ShardJobStep_e::FORGET:
	{
		CSphString sError;
		return RemoveBuddyTablesHere ( sError ) || TlsMsg::Err ( "%s", sError.cstr() );
	}
	default:						return TlsMsg::Err ( "unknown step of a shard job" );
	}
}


void ReceiveShardJob ( ISphOutputBuffer & tOut, InputBuffer_c & tBuf, CSphString & sCluster )
{
	ShardJobRequest_t tRequest;
	ClusterShardJob_c::ParseRequest ( tBuf, tRequest );
	sCluster = tRequest.m_sCluster;
	ShardJob_t tJob;
	if ( tBuf.GetError() || !LoadJob ( tRequest.m_dJob, tJob ) )
	{
		TlsMsg::Err ( "broken shard job" );
		return;
	}

	ShardJobReply_t tReply;
	if ( !RunShardJob ( sCluster, tJob, tReply ) )
	{
		// a refusal without a reason must not pass for success
		tReply.m_sError = TlsMsg::HasErr() ? TlsMsg::szError() : "the step failed";
		sphWarning ( "cluster '%s': %s", sCluster.cstr(), tReply.m_sError.cstr() );
	}

	// the reply carries the refusal; a step which succeeded may have left the error of something which it did not need
	TlsMsg::ResetErr();
	ClusterShardJob_c::BuildReply ( tOut, tReply );
}

//////////////////////////////////////////////////////////////////////////
// SHOW SHARDING

StrVec_t GetShardingNodes ( const CSphString & sCluster )
{
	StrVec_t dNodes = ClusterGetViewApiNodes ( sCluster );
	SortNodes ( dNodes );
	return dNodes;
}


CSphVector<ShardReport_t> AskShardNodes ( const CSphString & sCluster, const CSphString & sTable, int iShards, const StrVec_t & dNodes )
{
	ShardJobRequest_t tRequest;
	tRequest.m_sCluster = sCluster;
	ShardJob_t tJob;
	tJob.m_eStep = ShardJobStep_e::STATUS;
	tJob.m_sTable = sTable;
	tJob.m_iShards = iShards;
	SaveJob ( tJob, tRequest.m_dJob );

	CSphString sUser;
	ClusterGetDonorMeta ( sCluster, sUser );
	TlsMsg::ResetErr();
	VecAgentDesc_t dDesc = GetDescAPINodes ( dNodes, Resolve_e::SLOW, false );
	auto dAgents = ClusterShardJob_c::MakeAgents ( dDesc, sUser, STATUS_TIMEOUT_MS, tRequest );
	ClusterShardJob_c tReq;
	PerformRemoteTasksWrap ( dAgents, tReq, tReq, false );
	TlsMsg::ResetErr();

	CSphVector<ShardReport_t> dReports;
	// an address which cannot be resolved makes no agent, and then agents and nodes do not match by index
	if ( dAgents.GetLength()!=dNodes.GetLength() )
		return dReports;

	ARRAY_FOREACH ( i, dAgents )
		if ( dAgents[i]->m_bSuccess && ClusterShardJob_c::GetRes ( *dAgents[i] ).m_sError.IsEmpty() )
		{
			ShardReport_t & tReport = dReports.Add();
			tReport = ClusterShardJob_c::GetRes ( *dAgents[i] );
			tReport.m_tState.m_sNode = dNodes[i];
		}

	return dReports;
}


void AddClusterShardRows ( const CSphString & sTable, const ShardIndex_c & tShard, CSphVector<ShardStatusRow_t> & dRows )
{
	// a table which is only prepared has no layout yet
	bool bPending = tShard.m_dLayout.IsEmpty();
	const ShardLayout_t & dLayout = bPending ? tShard.m_tTarget.m_dLayout : tShard.m_dLayout;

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

//////////////////////////////////////////////////////////////////////////
// the node which leads a change

// one change of one table
struct ShardChangeRun_t
{
	CSphString			m_sCluster;
	CSphString			m_sUser;
	StrVec_t			m_dNodes;
	ShardJob_t			m_tJob;
	int64_t				m_tmDeadline = 0;
	bool				m_bActivated = false;	///< the command which finishes the change is sent out
};


static bool ReplicateShardChange ( ShardChangeRun_t & tRun, ReplCmd_e eCommand, const VecTraits_T<BYTE> & dPayload, CSphString & sError )
{
	RtAccum_t tAcc;
	ReplicationCommand_t * pCmd = tAcc.AddCommand ( eCommand, tRun.m_tJob.m_sTable, tRun.m_sCluster );
	pCmd->m_bCheckIndex = false;
	MemoryWriter_c tOut ( pCmd->m_dShardChange );
	tOut.PutOffset ( tRun.m_tJob.m_iChangeId );
	tOut.PutBytes ( dPayload.Begin(), dPayload.GetLength() );

	TlsMsg::ResetErr();
	if ( !HandleCmdReplicate ( tAcc ) )
	{
		sError = TlsMsg::szError();
		return false;
	}

	// what the node has committed by now includes this command
	tRun.m_tJob.m_iSeqNo = WaitClusterCommit ( tRun.m_sCluster, 0, 0 ).first;
	return true;
}


// restarts a shard cluster without a majority from this node. The copies of the other members may miss writes from now
// on, whenever their nodes return, so the tables record first that only the copies of this node are current
static bool RestartShardCluster ( const CSphString & sCluster, bool bNewHistory )
{
	StrVec_t dTables;
	{
		auto pDistributed = g_pDistIndexes->GetHash();
		for ( const auto & tIt : *pDistributed )
		{
			const ShardIndex_c * pShard = AsShard ( tIt.second.Ptr() );
			if ( pShard && !pShard->m_sCluster.IsEmpty() && !pShard->m_dLayout.IsEmpty() )
				dTables.Add ( tIt.first );
		}
	}

	for ( const auto & sTable : dTables )
	{
		cDistributedIndexRefPtr_t pDist = GetDistr ( sTable );
		const ShardIndex_c * pShard = AsShard ( pDist.Ptr() );
		if ( !pShard )
			continue;

		StrVec_t dKept;
		dKept.Resize ( pShard->m_dShardVersions.GetLength() );
		bool bAny = false;
		ARRAY_FOREACH ( iShard, dKept )
		{
			cServedIndexRefPtr_c pServed = GetServed ( ShardName ( sTable, iShard ) );
			if ( pServed && pServed->m_sCluster==sCluster && IsCopyOfTable ( pServed->m_iShardLayoutVersion, pShard->m_iFirstVersion, pShard->m_iLayoutVersion ) )
			{
				dKept[iShard] = szIncomingProto();
				bAny = true;
			}
		}
		if ( !bAny )
			continue;

		int64_t iReplaced = pShard->m_iLayoutVersion;
		CSphVector<BYTE> dPayload;
		{
			MemoryWriter_c tOut ( dPayload );
			tOut.PutOffset ( RESTART_VERSION );
			tOut.PutOffset ( iReplaced );
			SaveLayout ( ShardLayout_t(), tOut );
			SaveStrings ( dKept, tOut );
		}

		ShardChangeRun_t tRun;
		tRun.m_sCluster = pShard->m_sCluster;
		tRun.m_tJob.m_sTable = sTable;
		CSphString sError;
		if ( !ReplicateShardChange ( tRun, ReplCmd_e::SHARD_PREPARE, dPayload, sError ) )
			return TlsMsg::Err ( "%s", sError.cstr() );

		ARRAY_FOREACH ( iShard, dKept )
		{
			if ( dKept[iShard].IsEmpty() )
				continue;

			cServedIndexRefPtr_c pServed = GetServed ( ShardName ( sTable, iShard ) );
			if ( !pServed || pServed->m_iShardLayoutVersion!=iReplaced+RESTART_VERSION_STEP )
				return TlsMsg::Err ( "table '%s' is being changed, retry later", sTable.cstr() );
		}
	}

	return ClusterBootstrap ( sCluster, bNewHistory );
}


bool StartShardCluster ( const CSphString & sCluster )
{
	// the lock under which the leader has a cluster restarted here, and it may have done so while this statement waited
	Threads::ScopedCoroMutex_t tLock { g_tShardClusterLock };
	bool bNewHistory = false;
	return IsClusterStarted ( sCluster ) || ( CheckClusterCanStartHere ( sCluster, bNewHistory ) && RestartShardCluster ( sCluster, bNewHistory ) );
}


// every node is asked once and answers when it is done
static bool RunOnNodes ( ShardChangeRun_t & tRun, ShardJobStep_e eStep, CSphString & sError )
{
	// replies do not arrive any more once the daemon stops serving the network
	if ( sphInterrupted() )
	{
		sError = "server is shutting down";
		return false;
	}

	int64_t tmLeft = tRun.m_tmDeadline - sphMicroTimer();
	if ( tmLeft<=0 )
	{
		sError = "Waiting timeout exceeded.";
		return false;
	}

	// a job with no command to wait for would be done on a node which has not applied the change
	if ( tRun.m_tJob.m_iSeqNo<0 )
	{
		sError.SetSprintf ( "cluster '%s' is closed on this node", tRun.m_sCluster.cstr() );
		return false;
	}

	ShardJobRequest_t tRequest;
	tRequest.m_sCluster = tRun.m_sCluster;
	tRun.m_tJob.m_eStep = eStep;
	tRun.m_tJob.m_iTimeoutSec = Max ( tmLeft/1000000, 1 );
	SaveJob ( tRun.m_tJob, tRequest.m_dJob );

	TlsMsg::ResetErr();
	VecAgentDesc_t dDesc = GetDescAPINodes ( tRun.m_dNodes, Resolve_e::SLOW, false );
	auto dAgents = ClusterShardJob_c::MakeAgents ( dDesc, tRun.m_sUser, Max ( tmLeft/1000, 1 ), tRequest );
	if ( dAgents.GetLength()==tRun.m_dNodes.GetLength() && PerformShardJob ( dAgents, false ) )
		return true;

	if ( sphMicroTimer()>=tRun.m_tmDeadline )
		sError = "Waiting timeout exceeded.";
	else
		sError = TlsMsg::szError();
	TlsMsg::ResetErr();
	return false;
}


static bool SaveShardDefinition ( const CreateTableSettings_t & tSettings, CSphVector<BYTE> & dDefinition, CSphString & sError )
{
	std::unique_ptr<IndexSettingsContainer_i> pSettings { CreateIndexSettingsContainer() };
	if ( !pSettings->Populate ( tSettings, true ) )
	{
		sError = pSettings->GetError();
		return false;
	}

	MemoryWriter_c tOut ( dDefinition );
	pSettings->Save ( tOut );
	return true;
}


// the command removes the table on every node, then the shards which are left go
static bool RemoveShardedTable ( ShardChangeRun_t & tRun, ReplCmd_e eCommand, int64_t iTimeoutSec, CSphString & sError )
{
	tRun.m_tmDeadline = sphMicroTimer() + iTimeoutSec*1000000;
	CSphVector<BYTE> dPayload;
	// a drop says which table of the name it is for
	if ( eCommand==ReplCmd_e::SHARD_DROP )
	{
		cDistributedIndexRefPtr_t pDist = GetDistr ( tRun.m_tJob.m_sTable );
		const ShardIndex_c * pShard = AsShard ( pDist.Ptr() );
		MemoryWriter_c ( dPayload ).PutOffset ( pShard ? pShard->m_iFirstVersion : 0 );
	}

	if ( !ReplicateShardChange ( tRun, eCommand, dPayload, sError ) )
		return false;

	// a drop does nothing to a table which was made under the name in between, or is still being made
	if ( eCommand==ReplCmd_e::SHARD_DROP && GetDistr ( tRun.m_tJob.m_sTable ) )
	{
		sError.SetSprintf ( "table '%s' is being changed, retry later", tRun.m_tJob.m_sTable.cstr() );
		return false;
	}

	return RunOnNodes ( tRun, ShardJobStep_e::DETACH, sError )
		&& RunOnNodes ( tRun, ShardJobStep_e::REMOVE, sError );
}


// a failed CREATE leaves nothing
static void CancelCreate ( ShardChangeRun_t & tRun )
{
	CSphString sError;
	if ( !RemoveShardedTable ( tRun, ReplCmd_e::SHARD_CANCEL, CLEANUP_TIMEOUT_SEC, sError ) )
		sphWarning ( "sharded table '%s': the remains of a failed CREATE TABLE were not removed: %s", tRun.m_tJob.m_sTable.cstr(), sError.cstr() );
}


// a run of the job which keeps the tables whole. Each of its steps may take as long as a state transfer
static ShardChangeRun_t MakeJobRun ( const CSphString & sCluster, const CSphString & sTable, int64_t iChangeId, const StrVec_t & dNodes )
{
	ShardChangeRun_t tRun;
	tRun.m_sCluster = sCluster;
	tRun.m_tJob.m_sTable = sTable;
	tRun.m_tJob.m_iChangeId = iChangeId;
	tRun.m_dNodes = dNodes;
	ClusterGetDonorMeta ( sCluster, tRun.m_sUser );
	tRun.m_tJob.m_iSeqNo = WaitClusterCommit ( sCluster, 0, 0 ).first;
	tRun.m_tmDeadline = sphMicroTimer() + ReplicationSstQueryTimeout()*1000;
	return tRun;
}


bool RunShardActions ( const CSphString & sCluster, const CSphString & sTable, const CSphVector<ShardAction_t> & dActions, CSphString & sError )
{
	for ( const auto & tAction : dActions )
	{
		StrVec_t dNodes;
		dNodes.Add ( tAction.m_sNode );
		ShardChangeRun_t tRun = MakeJobRun ( sCluster, sTable, 0, dNodes );
		tRun.m_tJob.m_tAction = tAction;
		if ( !RunOnNodes ( tRun, ShardJobStep_e::ACTION, sError ) )
		{
			// some failures come without a text, so the action says at least where to look
			CSphString sReason = sError;
			CSphString sShard; // some steps are of a whole cluster
			if ( tAction.m_iShard>=0 )
				sShard.SetSprintf ( " of shard %d", tAction.m_iShard );
			sError.SetSprintf ( "%s%s, cluster '%s', on %s failed: %s", GetShardActionName ( tAction.m_eKind ), sShard.scstr(),
				tAction.m_sCluster.cstr(), tAction.m_sNode.cstr(), sReason.scstr() );
			return false;
		}
	}

	return true;
}


bool DrainShardTable ( const CSphString & sCluster, const CSphString & sTable, const StrVec_t & dNodes, CSphString & sError )
{
	ShardChangeRun_t tRun = MakeJobRun ( sCluster, sTable, 0, dNodes );
	return RunOnNodes ( tRun, ShardJobStep_e::DRAIN, sError );
}


bool PrepareShardChange ( const CSphString & sCluster, const CSphString & sTable, int64_t iVersion, int64_t iReplaced, const ShardTarget_t & tTarget, CSphString & sError )
{
	ShardChangeRun_t tRun = MakeJobRun ( sCluster, sTable, tTarget.m_iChangeId, {} );
	CSphVector<BYTE> dPayload;
	MemoryWriter_c tOut ( dPayload );
	tOut.PutOffset ( iVersion );
	tOut.PutOffset ( iReplaced );
	SaveLayout ( tTarget.m_dLayout, tOut );
	SaveStrings ( tTarget.m_dSources, tOut );
	if ( !ReplicateShardChange ( tRun, ReplCmd_e::SHARD_PREPARE, dPayload, sError ) )
		return false;
	if ( GetPreparedTable ( sTable, tTarget.m_iChangeId ) )
		return true;

	sError = "the new target was not prepared";
	return false;
}


bool ActivateShardChange ( const CSphString & sCluster, const CSphString & sTable, int64_t iChangeId, CSphString & sError )
{
	ShardChangeRun_t tRun = MakeJobRun ( sCluster, sTable, iChangeId, {} );
	if ( !ReplicateShardChange ( tRun, ReplCmd_e::SHARD_ACTIVATE, CSphVector<BYTE>(), sError ) )
		return false;
	if ( !GetPreparedTable ( sTable, iChangeId ) )
		return true;

	sError = "the new layout was not activated";
	return false;
}


bool AdoptShardTable ( const CSphString & sCluster, const CSphString & sTable, const CSphString & sMeta, const ShardLayout_t & dLayout, const StrVec_t & dSources, CSphString & sError )
{
	ShardChangeRun_t tRun = MakeJobRun ( sCluster, sTable, UidShort(), {} );
	CSphVector<BYTE> dPayload;
	MemoryWriter_c tOut ( dPayload );
	tOut.PutOffset ( ADOPT_VERSION );
	tOut.PutOffset ( 0 );
	SaveLayout ( dLayout, tOut );
	SaveStrings ( dSources, tOut );
	tOut.PutBytes ( sMeta.cstr(), sMeta.Length() );
	if ( !ReplicateShardChange ( tRun, ReplCmd_e::SHARD_PREPARE, dPayload, sError ) )
		return false;

	cDistributedIndexRefPtr_t pDist = GetDistr ( sTable );
	const ShardIndex_c * pShard = AsShard ( pDist.Ptr() );
	if ( pShard && !pShard->m_dLayout.IsEmpty() )
		return true;

	sError = "the table did not get its layout";
	return false;
}


bool RemoveBuddyTablesOn ( const CSphString & sCluster, const StrVec_t & dNodes, CSphString & sError )
{
	if ( dNodes.IsEmpty() )
		return true;

	ShardChangeRun_t tRun = MakeJobRun ( sCluster, "", 0, dNodes );
	return RunOnNodes ( tRun, ShardJobStep_e::FORGET, sError );
}


void CancelShardCreate ( const CSphString & sCluster, const CSphString & sTable, int64_t iChangeId, const ShardLayout_t & dLayout, const StrVec_t & dNodes )
{
	ShardChangeRun_t tRun = MakeJobRun ( sCluster, sTable, iChangeId, dNodes );
	tRun.m_tJob.m_dLayout = dLayout;
	// by its stamp a shard is removed also on a node which has no wrapper of the table to go by
	if ( cDistributedIndexRefPtr_t pPrepared = GetPreparedTable ( sTable, iChangeId ) )
		tRun.m_tJob.m_iFirstVersion = tRun.m_tJob.m_iVersion = AsShard ( pPrepared.Ptr() )->m_iFirstVersion;
	CancelCreate ( tRun );
}


void KickShardingNode ( const CSphString & sCluster, const CSphString & sNode )
{
	StrVec_t dNodes;
	dNodes.Add ( sNode );
	ShardChangeRun_t tRun = MakeJobRun ( sCluster, CSphString(), 0, dNodes );
	tRun.m_tmDeadline = sphMicroTimer() + STATUS_TIMEOUT_MS*1000;
	CSphString sError;
	if ( !RunOnNodes ( tRun, ShardJobStep_e::KICK, sError ) )
		sphLogDebug ( "cluster '%s': node %s was not told about the sharded tables: %s", sCluster.cstr(), sNode.cstr(), sError.cstr() );
}


static bool BuildAndActivate ( ShardChangeRun_t & tRun, CSphString & sError )
{
	if ( !RunOnNodes ( tRun, ShardJobStep_e::BUILD, sError ) || !RunOnNodes ( tRun, ShardJobStep_e::JOIN, sError ) )
		return false;

	if ( !ReplicateShardChange ( tRun, ReplCmd_e::SHARD_ACTIVATE, CSphVector<BYTE>(), sError ) )
		return false;

	tRun.m_bActivated = true;

	// another node may have cancelled the change meanwhile
	{
		cDistributedIndexRefPtr_t pDist = GetDistr ( tRun.m_tJob.m_sTable );
		const ShardIndex_c * pShard = AsShard ( pDist.Ptr() );
		if ( !pShard || pShard->m_dLayout.IsEmpty() || pShard->m_tTarget.m_iChangeId )
		{
			sError = "the new layout was not activated";
			return false;
		}
	}

	// the table exists from here on: a node which does not answer gets it from the replication
	CSphString sWaitError;
	if ( !RunOnNodes ( tRun, ShardJobStep_e::WAIT, sWaitError ) )
		sphWarning ( "sharded table '%s': %s", tRun.m_tJob.m_sTable.cstr(), sWaitError.cstr() );

	return true;
}


static bool CheckClusterNodes ( const ClusterShardedCreate_t & tCreate, const StrVec_t & dNodes, CSphString & sError )
{
	int iNodes = dNodes.GetLength();
	if ( iNodes<2 )
		sError.SetSprintf ( "The node count for cluster %s is too low: %d. You can create local sharded table.", tCreate.m_sCluster.cstr(), iNodes );
	else if ( iNodes<tCreate.m_iReplicas )
		sError.SetSprintf ( "The node count (%d) is lower than replication factor (" INT64_FMT ")", iNodes, tCreate.m_iReplicas );
	else
		return true;

	return false;
}


// DROP TABLE cluster:name of a table which is not sharded
static void ReportNotSharded ( RowBuffer_i & tOut, const SqlStmt_t & tStmt )
{
	const char * szTable = tStmt.m_sIndex.cstr();
	const char * szCluster = tStmt.m_sCluster.cstr();
	CSphString sError;
	cDistributedIndexRefPtr_t pDist = GetDistr ( tStmt.m_sIndex );
	const ShardIndex_c * pShard = AsShard ( pDist.Ptr() );
	if ( pShard && pShard->m_sCluster.IsEmpty() )
		sError.SetSprintf ( "table '%s' is not a part of cluster '%s': use DROP TABLE %s", szTable, szCluster, szTable );
	else if ( pDist || GetServed ( tStmt.m_sIndex ) )
		sError.SetSprintf ( "table '%s' is a regular table in cluster '%s': use ALTER CLUSTER %s DROP %s to remove it from the cluster, then DROP TABLE %s", szTable, szCluster, szCluster, szTable, szTable );
	else if ( tStmt.m_bIfExists )
	{
		tOut.Ok();
		return;
	} else
		sError.SetSprintf ( "table '%s' is missing: DROP TABLE failed: table '%s' must exist", szTable, szTable );

	tOut.Error ( sError.cstr() );
}


static bool DropTable ( const SqlStmt_t & tStmt, const ShardIndex_c & tShard, int64_t iTimeoutSec, CSphString & sError )
{
	ShardChangeRun_t tRun;
	tRun.m_sCluster = tShard.m_sCluster;
	tRun.m_tJob.m_sTable = tStmt.m_sIndex;
	tRun.m_tJob.m_iChangeId = UidShort();
	tRun.m_tJob.m_dLayout = tShard.m_dLayout;
	tRun.m_tJob.m_iFirstVersion = tShard.m_iFirstVersion;
	tRun.m_tJob.m_iVersion = tShard.m_iLayoutVersion;

	TableNameReservation_c tName;
	if ( !ReserveForDrop ( tName, tStmt.m_sIndex, sError ) || !CheckClusterAllAlive ( tRun.m_sCluster, sError ) )
		return false;

	ClusterGetDonorMeta ( tRun.m_sCluster, tRun.m_sUser );
	tRun.m_dNodes = ClusterGetViewApiNodes ( tRun.m_sCluster );

	int64_t iChanging = tShard.m_tTarget.m_iChangeId;
	if ( iChanging && tShard.m_dLayout.IsEmpty() )
	{
		// a CREATE TABLE which no node leads any more is cancelled by the DROP
		CSphVector<ShardReport_t> dReports = AskShardNodes ( tRun.m_sCluster, tStmt.m_sIndex, 0, tRun.m_dNodes );
		if ( dReports.GetLength()==tRun.m_dNodes.GetLength()
			&& !dReports.any_of ( [iChanging] ( const ShardReport_t & tReport ) { return tReport.m_dRunning.Contains ( iChanging ); } ) )
		{
			CancelShardCreate ( tRun.m_sCluster, tStmt.m_sIndex, iChanging, tShard.m_tTarget.m_dLayout, tRun.m_dNodes );
			if ( !GetDistr ( tStmt.m_sIndex ) )
				return true;
		}

		sError.SetSprintf ( "table '%s' is being changed, retry later", tStmt.m_sIndex.cstr() );
		return false;
	}

	// a change of the table which runs does not stop the DROP: it finds the table gone and ends
	if ( RemoveShardedTable ( tRun, ReplCmd_e::SHARD_DROP, iTimeoutSec, sError ) )
		return true;

	if ( !GetDistr ( tStmt.m_sIndex ) )
		sError.SetSprintf ( "DROP TABLE failed: table '%s' is dropped, its shards are not removed on every node: %s", tStmt.m_sIndex.cstr(), CSphString ( sError ).cstr() );
	return false;
}


bool DropClusterShardedTable ( RowBuffer_i & tOut, const SqlStmt_t & tStmt )
{
	cDistributedIndexRefPtr_t pDist = GetDistr ( tStmt.m_sIndex );
	const ShardIndex_c * pShard = AsShard ( pDist.Ptr() );
	std::optional<int64_t> iTimeoutSec;
	CSphString sError;
	const auto & dOpts = tStmt.m_tCreateTable.m_dOpts;
	// a table which is missing is reported below, with IF EXISTS as success
	if ( !dOpts.IsEmpty() && !pShard && ( pDist || GetServed ( tStmt.m_sIndex ) ) )
		sError = "DROP TABLE takes options only for a sharded table";
	if ( !sError.IsEmpty() || !ParseShardingDropOptions ( dOpts, iTimeoutSec, sError ) )
	{
		tOut.Error ( sError.cstr() );
		return true;
	}

	if ( !pShard || pShard->m_sCluster.IsEmpty() || IsAddedWithShards ( *pShard ) )
	{
		if ( tStmt.m_sCluster.IsEmpty() )
			return false;

		ReportNotSharded ( tOut, tStmt );
		return true;
	}

	if ( tStmt.m_sCluster!=pShard->m_sCluster )
		sError.SetSprintf ( "table '%s' belongs to cluster '%s': use DROP TABLE %s:%s", tStmt.m_sIndex.cstr(), pShard->m_sCluster.cstr(), pShard->m_sCluster.cstr(), tStmt.m_sIndex.cstr() );
	else if ( DropTable ( tStmt, *pShard, iTimeoutSec.value_or ( CLEANUP_TIMEOUT_SEC ), sError ) )
	{
		tOut.Ok();
		return true;
	}

	tOut.Error ( sError.cstr() );
	return true;
}


bool CreateClusterShardedTable ( const ClusterShardedCreate_t & tCreate, CSphString & sError )
{
	ShardChangeRun_t tRun;
	tRun.m_sCluster = tCreate.m_sCluster;
	if ( !CheckClusterExists ( tCreate.m_sCluster ) || !ClusterGetDonorMeta ( tCreate.m_sCluster, tRun.m_sUser ) )
	{
		sError.SetSprintf ( "Cluster '%s' does not exist", tCreate.m_sCluster.cstr() );
		return false;
	}

	tRun.m_dNodes = ClusterGetViewApiNodes ( tCreate.m_sCluster );
	if ( !CheckClusterNodes ( tCreate, tRun.m_dNodes, sError ) )
		return false;

	SortNodes ( tRun.m_dNodes );
	tRun.m_tJob.m_sTable = tCreate.m_sTable;
	tRun.m_tJob.m_iChangeId = UidShort();
	// no more than the nodes, as checked above
	tRun.m_tJob.m_dLayout = CreateShardLayout ( tRun.m_dNodes, tCreate.m_iShards, (int)tCreate.m_iReplicas );
	tRun.m_tmDeadline = sphMicroTimer() + tCreate.m_iTimeoutSec*1000000;
	ShardChangeLead_c tLead ( tRun.m_tJob.m_iChangeId );

	// shards which an earlier table of the name left behind are removed first
	if ( !SaveShardDefinition ( tCreate.m_tShardSettings, tRun.m_tJob.m_dDefinition, sError ) || !RunOnNodes ( tRun, ShardJobStep_e::CLEAN, sError ) )
		return false;

	CSphVector<BYTE> dPayload;
	MemoryWriter_c tOut ( dPayload );
	// the first version of the layouts of the table: the time, so that it is larger than that of every earlier table of the
	// name. A new table replaces no change and moves nothing
	const int64_t iFirstVersion = sphMicroTimer();
	// by its stamp a shard is removed also on a node which refused the PREPARE and was sent the shard all the same
	tRun.m_tJob.m_iFirstVersion = tRun.m_tJob.m_iVersion = iFirstVersion;
	tOut.PutOffset ( iFirstVersion );
	tOut.PutOffset ( 0 );
	SaveLayout ( tRun.m_tJob.m_dLayout, tOut );
	SaveStrings ( {}, tOut );
	tOut.PutBytes ( tRun.m_tJob.m_dDefinition.Begin(), tRun.m_tJob.m_dDefinition.GetLength() );

	if ( !ReplicateShardChange ( tRun, ReplCmd_e::SHARD_PREPARE, dPayload, sError ) )
		return false;

	// Galera does not tell the sender that a command was refused
	if ( !GetPreparedTable ( tCreate.m_sTable, tRun.m_tJob.m_iChangeId ) )
	{
		sError = TlsMsg::HasErr() ? TlsMsg::szError() : "the table was not prepared";
		TlsMsg::ResetErr();
		// the other nodes may have prepared it, and nobody else would finish that
		CancelCreate ( tRun );
		return false;
	}

	if ( BuildAndActivate ( tRun, sError ) )
	{
		// the node which leads this cluster may have had no sharded table yet, and then nothing told it that it leads
		ScheduleShardingJob ( tCreate.m_sCluster );
		return true;
	}

	// in doubt everything is kept
	if ( !tRun.m_bActivated )
		CancelCreate ( tRun );
	return false;
}
