//
// Copyright (c) 2019-2026, Manticore Software LTD (https://manticoresearch.com)
// All rights reserved
//
// This program is free software; you can redistribute it and/or modify
// it under the terms of the GNU General Public License. You should have
// received a copy of the GPL license along with this program; if you
// did not, you can find it at http://www.gnu.org/
//

#include "replicate_index.h"

#include "std/string.h"
#include "std/vector.h"
#include "fileio.h"

#include "common.h"
#include "api_command_cluster.h"
#include "configuration.h"
#include "cluster_file_reserve.h"
#include "cluster_file_send.h"
#include "cluster_index_add_local.h"
#include "cluster_recv_state_cleanup.h"
#include "cluster_sst_progress.h"
#include "recv_state.h"
#include "searchdreplication.h"
#include "daemon/backup.h"
#include "daemon/sharding_cluster.h"

// for send dist indexes
#include "nodes.h"

class IndexSaveGuard_c: public ISphNoncopyable
{
public:
	explicit IndexSaveGuard_c ( cServedIndexRefPtr_c pIndexDesc )
		: m_pServedIndex ( std::move ( pIndexDesc ) )
	{}

	void EnableSave()
	{
		if ( m_pServedIndex )
			RIdx_T<RtIndex_i*> ( m_pServedIndex )->EnableSave();

		m_pServedIndex = nullptr;
	}

	~IndexSaveGuard_c()
	{
		EnableSave();
	}

private:
	cServedIndexRefPtr_c m_pServedIndex;
};

// the joiner has asked for its state again while this donation was under way, so nothing of it is of use any more
template<typename COMMAND>
static bool CheckUpToDate ( const VecTraits_T<AgentConn_t*> & dNodes )
{
	for ( const AgentConn_t * pAgent : dNodes )
		if ( COMMAND::GetRes ( *pAgent ).m_bOutOfDate )
			return TlsMsg::Err ( "'%s:%d' refused the state transfer: it belongs to an earlier join", pAgent->m_tDesc.m_sAddr.cstr(), pAgent->m_tDesc.m_iPort );
	return true;
}

static bool ActivateIndexOnRemotes ( const CSphString& sCluster, const CSphString& sIndex, const CSphString & sUser, IndexType_e eType, int64_t iShardLayoutVersion, uint64_t uJoinId, bool bSendOk, const VecTraits_T<const AgentDesc_t*>& dActivateIndexes, SstProgress_i & tProgress )
{
	// send a command to activate transferred index
	ClusterIndexAddLocalRequest_t tAddLocal;
	tAddLocal.m_sCluster = sCluster;
	tAddLocal.m_sIndex = sIndex;
	tAddLocal.m_eIndex = eType;
	tAddLocal.m_bSendFilesSuccess = bSendOk;
	tAddLocal.m_iShardLayoutVersion = iShardLayoutVersion;
	tAddLocal.m_uJoinId = uJoinId;

	VecRefPtrs_t<AgentConn_t*> dNodes;
	dNodes.Resize ( dActivateIndexes.GetLength() );
	const int64_t iSstQueryTimeoutMs = ReplicationSstQueryTimeout ();
	ARRAY_FOREACH ( i, dActivateIndexes )
	{
		const AgentDesc_t& tDesc = *dActivateIndexes[i];
		dNodes[i] = ClusterIndexAddLocal_c::CreateAgent ( tDesc, sUser, iSstQueryTimeoutMs, tAddLocal );
	}

	sphLogDebugRpl ( "sent table '%s' %s to %d nodes with rolling lease %d.%03d sec", sIndex.cstr(), ( bSendOk ? "loading" : "rollback" ), dNodes.GetLength(), (int)( iSstQueryTimeoutMs / 1000 ), (int)( iSstQueryTimeoutMs % 1000 ) );
	
	tProgress.StageBegin ( SstStage_e::ACTIVATE_TABLE );
	auto fnOnSuccess = [&tProgress]( const AgentConn_t * ) { tProgress.AddComplete ( 1 ); };

	ClusterIndexAddLocal_c tReq;
	if ( !PerformRemoteTasksWrap ( dNodes, tReq, tReq, true, fnOnSuccess ) || !CheckUpToDate<ClusterIndexAddLocal_c> ( dNodes ) )
		return false;

	sphLogDebugRpl ( "remote table '%s' %s", sIndex.cstr(), ( bSendOk ? "added" : "rolled-back" ) );
	return true;
}

bool SyncSrc_t::CalculateFilesSignatures ( SstProgress_i & tProgress )
{
	TLS_MSG_STRING ( sError );
	tProgress.StageBegin ( SstStage_e::CALC_SHA1 );

	auto iMaxChunkBytes = InitSyncSrc();
	if ( !iMaxChunkBytes.has_value() )
		return false;

	SHA1_c tHashFile;
	SHA1_c tHashChunk;
	const int iFiles = m_dIndexFiles.GetLength();

	CSphFixedVector<BYTE> dReadBuf { iMaxChunkBytes.value() };

	for ( int iFile = 0; iFile < iFiles; ++iFile )
	{
		const CSphString& sFile = m_dIndexFiles[iFile];
		const FileChunks_t& tChunk = m_dChunks[iFile];

		CSphAutofile tIndexFile;
		if ( tIndexFile.Open ( sFile, SPH_O_READ, sError ) < 0 )
			return false;

		tHashFile.Init();

		int iChunk = 0;
		int64_t iReadTotal = 0;
		while ( iReadTotal < tChunk.m_iFileSize )
		{
			int64_t iLeftTotal = tChunk.m_iFileSize - iReadTotal;
			int64_t iLeft = Min ( iLeftTotal, tChunk.m_iChunkBytes );
			iReadTotal += iLeft;

			if ( !tIndexFile.Read ( dReadBuf.Begin(), iLeft, sError ) )
				return false;

			// update whole file hash
			tHashFile.Update ( dReadBuf.Begin(), iLeft );

			// update and flush chunk hash
			tHashChunk.Init();
			tHashChunk.Update ( dReadBuf.Begin(), iLeft );
			tHashChunk.Final ( GetChunkHash ( iFile, iChunk ) );
			++iChunk;

			tProgress.AddComplete ( iLeft );
		}

		tIndexFile.Close();
		tHashFile.Final ( GetFileHash ( iFile ) );
	}

	return true;
}

// how often a transfer looks whether a backup has released the table
static constexpr int BACKUP_POLL_MS = 100;

// locks the table files for the transfer. The joiner never gets rows which they miss, so such a lock is refused
static bool LockAllRows ( const CSphString & sIndex, const cServedIndexRefPtr_c & pServedIndex, StrVec_t & dIndexFiles )
{
	// no table lock while waiting: the backup takes it to finish
	auto * pRt = static_cast<RtIndex_i *> ( UnlockedHazardIdxFromServed ( *pServedIndex ) );
	while ( true )
	{
		const bool bWasInBackup = IsTableInBackup ( sIndex );
		const FileLock_t tLock = pRt->LockFileState ( dIndexFiles );
		// nothing was locked: EnableSave() here would release the freeze of RENAME
		if ( !tLock.m_bLocked )
			return TlsMsg::Err ( "unknown table '%s'", sIndex.cstr() );
		if ( tLock.m_bFilesCurrent )
			return true;

		pRt->EnableSave();
		// the files of a table locked by a backup become current again; a lock of the user stays until UNFREEZE
		if ( !bWasInBackup && !IsTableInBackup ( sIndex ) )
			return TlsMsg::Err ( "table '%s' is frozen and was written to since, its files miss the latest rows: run UNFREEZE %s", sIndex.cstr(), sIndex.cstr() );

		if ( sphInterrupted() )
			return TlsMsg::Err ( "daemon shutdown" );

		dIndexFiles.Reset();
		Threads::Coro::SleepMsec ( BACKUP_POLL_MS );
	}
}

// send local index to remote nodes via API
bool ReplicateIndexToNodes ( const CSphString& sCluster, const CSphString& sIndex, const CSphString & sUser, const VecTraits_T<AgentDesc_t>& dDesc, const cServedIndexRefPtr_c& pServedIndex, uint64_t uJoinId, SstProgress_i & tProgress )
{
	assert ( !dDesc.IsEmpty ());

	StrVec_t dIndexFiles;
	if ( !LockAllRows ( sIndex, pServedIndex, dIndexFiles ) )
		return false;

	IndexSaveGuard_c tIndexSaveGuard ( pServedIndex );
	RIdx_T<RtIndex_i*> pIndex { pServedIndex };

	CSphString sIndexPath = pServedIndex->m_sIndexPath;
	IndexType_e eType = pServedIndex->m_eType;

	assert ( !sIndexPath.IsEmpty ());
	assert ( !dIndexFiles.IsEmpty ());

	sphLogDebugRpl ( "calculate sha1 of table files chunks '%s'", sIndex.cstr() );

	SyncSrc_t tSigSrc { std::move ( dIndexFiles ) };
	if ( !tSigSrc.CalculateFilesSignatures ( tProgress ) )
		return false;

	sphLogDebugRpl ( "calculated sha1 of table '%s', files %d, hashes %d", sIndex.cstr(), tSigSrc.m_dIndexFiles.GetLength(), tSigSrc.m_dHashes.GetLength() );

	tProgress.StageBegin ( SstStage_e::RESERVE_FILES );
	const int64_t iSstQueryTimeoutMs = ReplicationSstQueryTimeout ();

	FileReserveRequest_t tRequest;
	tRequest.m_sCluster = sCluster;
	tRequest.m_sIndex = sIndex;
	tRequest.m_pChunks = &tSigSrc;
	tRequest.m_sIndexFileName = GetBaseName ( sIndexPath );
	tRequest.m_uJoinId = uJoinId;
	tProgress.SetDonor4Joiner ( tSigSrc.m_dIndexFiles.GetLength(), tRequest.m_tProgressCtx );

	// on shutdown a request to the agents never completes
	if ( sphInterrupted() )
		return TlsMsg::Err ( "daemon shutdown" );

	auto dNodes = ClusterFileReserve_c::MakeAgents ( dDesc, sUser, iSstQueryTimeoutMs, tRequest );
	assert ( dDesc.GetLength() == dNodes.GetLength() );
	auto bOk = SendClusterFileReserve ( dNodes );

	sphLogDebugRpl ( "reserved table '%s' - %s", sIndex.cstr(), ( bOk ? "ok" : "failed" ) );
	if ( !bOk || !CheckUpToDate<ClusterFileReserve_c> ( dNodes ) )
		return false;

	PrepareSendStage( tSigSrc, dNodes, tProgress );

	CSphVector<RemoteFileState_t> dSendStates;
	CSphVector<const AgentDesc_t*> dActivateIndexes;
	bool bNodesMatchedActive = true;

	// collect remote file states and make list nodes and files to send
	auto & sErr = TlsMsg::Err ();
	sErr.StartBlock ( "; " );
	ARRAY_FOREACH ( iNode, dNodes )
	{
		FileReserveReply_t & tRes = ClusterFileReserve_c::GetRes ( *dNodes[iNode] );
		const CSphBitvec & tFilesDstMask = tRes.m_dNodeChunksMask;
		if ( tSigSrc.m_dBaseNames.GetULength() != tRes.m_dRemotePaths.GetULength() && tSigSrc.m_dHashes.GetULength() != tFilesDstMask.GetSize() )
		{
			bNodesMatchedActive = false;
			sErr.Sprintf ( "'%s:%d' wrong stored files %d (expected %d), hashes %d (expected %d)",
					dNodes[iNode]->m_tDesc.m_sAddr.cstr (), dNodes[iNode]->m_tDesc.m_iPort,
					tRes.m_dRemotePaths.GetLength(), tSigSrc.m_dBaseNames.GetLength (),
					tRes.m_dNodeChunksMask.GetSize(), tSigSrc.m_dHashes.GetLength () );
			continue;
		}

		bool bFilesMatched = true;
		for ( int iFile = 0; bFilesMatched && iFile < tSigSrc.m_dBaseNames.GetLength(); ++iFile )
			bFilesMatched &= tFilesDstMask.BitGet ( iFile );

		// files do not match or index not active - send files/activate
		if ( !bFilesMatched || !tRes.m_bIndexActive )
			bNodesMatchedActive = false;

		RemoteFileState_t tRemoteState;
		tRemoteState.m_pAgentDesc = &dDesc[iNode];
		tRemoteState.m_pSyncSrc = &tSigSrc;
		tRemoteState.m_pSyncDst = &tRes;

		// no need to send index files to nodes there files matches exactly
		if ( !bFilesMatched )
			dSendStates.Add ( tRemoteState );

		// always add node to dActivateIndexes if FILE_RESERVE succeeded even if files match and index is active
		// required to send INDEX_ADD_LOCAL to free RecvState that was created by FILE_RESERVE

		// after file send need also to re-activate index with new files (or just free RecvState if files matched)
		dActivateIndexes.Add ( &dDesc[iNode] );
	}
	sErr.FinishBlock ();

	if ( dSendStates.IsEmpty() && dActivateIndexes.IsEmpty() )
		return true;

	sphLogDebugRpl ( "sending table '%s'", sIndex.cstr() );

	bool bSendOk = true;
	if ( !dSendStates.IsEmpty() )
		bSendOk = RemoteClusterFileSend ( tSigSrc, dSendStates, sCluster, sIndex, WriterKey ( sCluster, sIndex, uJoinId ), sUser, tProgress );

	// allow index local write operations passed without replicator
	tIndexSaveGuard.EnableSave ();

	// all nodes have files matched and index already active send cleanup command
	if ( bNodesMatchedActive && dSendStates.IsEmpty() )
	{
		RecvStateCleanupRequest_t tCleanup;
		tCleanup.m_sCluster = sCluster;
		tCleanup.m_sIndex = sIndex;
		tCleanup.m_uJoinId = uJoinId;

		VecAgentDesc_t dCleanupDesc;
		dCleanupDesc.Reserve ( dActivateIndexes.GetLength() );
		for ( const AgentDesc_t* pDesc : dActivateIndexes )
			dCleanupDesc.Add ( *pDesc );

		int64_t tmTimeout = ReplicationTimeoutQuery();
		auto dCleanupNodes = ClusterRecvStateCleanup_c::MakeAgents ( dCleanupDesc, sUser, tmTimeout, tCleanup );
		assert ( dCleanupDesc.GetLength() == dCleanupNodes.GetLength() );

		ClusterRecvStateCleanup_c tReq;
		bool bCleanupOk = PerformRemoteTasksWrap ( dCleanupNodes, tReq, tReq, true );
		return bCleanupOk;
	}

	bool bActivateOk = ActivateIndexOnRemotes ( sCluster, sIndex, sUser, eType, pServedIndex->m_iShardLayoutVersion, uJoinId, bSendOk, dActivateIndexes, tProgress ) && bSendOk;
	return bActivateOk && bSendOk;
}

struct DistIndexSendRequest_t : public ClusterRequest_t
{
	DistIndexSendRequest_t() = default;
	DistIndexSendRequest_t ( const DistributedIndex_t & tDistIndex, const CSphString & sCluster, const CSphString & sIndex )
	{
		m_sCluster = sCluster;
		m_sIndex = sIndex;

		JsonEscapedBuilder sDesc;
		IndexDescDistr_t tDesc = GetDistributedDesc ( tDistIndex );
		tDesc.Save ( sDesc );

		sDesc.MoveTo ( m_sDesc );
	}

	CSphString m_sIndex;
	CSphString m_sDesc;
};

void operator<< ( ISphOutputBuffer & tOut, const DistIndexSendRequest_t & tReq )
{
	tOut.SendString ( tReq.m_sCluster.cstr() );
	tOut.SendString ( tReq.m_sIndex.cstr() );
	tOut.SendString ( tReq.m_sDesc.cstr() );
}

void operator>> ( InputBuffer_c & tIn, DistIndexSendRequest_t & tReq )
{
	tReq.m_sCluster = tIn.GetString();
	tReq.m_sIndex = tIn.GetString();
	tReq.m_sDesc = tIn.GetString();
}

using ClusterSendDistIndex_c = ClusterCommand_T<E_CLUSTER::INDEX_ADD_DIST, DistIndexSendRequest_t>;

// send distributed index to remote nodes via API
bool ReplicateDistIndexToNodes ( const CSphString & sCluster, const CSphString & sIndex, const CSphString & sUser, const VecTraits_T<AgentDesc_t> & dDesc )
{
	cDistributedIndexRefPtr_t pDist ( GetDistr ( sIndex ) );
	if ( !pDist )
	{
		TlsMsg::Err() << "unknown or wrong type of table '" << sIndex << "'";
		return false;
	}

	if ( const ShardIndex_c * pShard = AsShard ( pDist.Ptr() ) )
		return SendShardedTable ( sCluster, sIndex, *pShard, sUser, dDesc );

	ClusterSendDistIndex_c tReq;
	DistIndexSendRequest_t tSend ( *pDist, sCluster, sIndex );

	int64_t tmTimeout = ReplicationTimeoutQuery();
	auto dNodes = ClusterSendDistIndex_c::MakeAgents ( dDesc, sUser, tmTimeout, tSend );

	sphLogDebugRpl ( "sending table '%s' to %d nodes with timeout %d.%03d sec", sIndex.cstr(), dNodes.GetLength(), (int)( tmTimeout / 1000 ), (int)( tmTimeout % 1000 ) );

	return PerformRemoteTasksWrap ( dNodes, tReq, tReq, true );
}

static bool AddDistIndex ( const DistIndexSendRequest_t & tCmd )
{
	TLS_MSG_STRING ( sError );

	if ( !CanReplaceIndex ( tCmd.m_sCluster, tCmd.m_sIndex ) )
		return false;

	CSphVector<BYTE> dBsonParsed;
	if ( !sphJsonParse ( dBsonParsed, (char *)tCmd.m_sDesc.cstr(), false, false, false, sError ) )
		return false;

	using namespace bson;
	Bson_c tBson ( dBsonParsed );
	if ( tBson.IsEmpty() || !tBson.IsAssoc() )
		return TlsMsg::Err ( "bad json for distributed table '%s:%s': %s", tCmd.m_sCluster.cstr(), tCmd.m_sIndex.cstr(), tCmd.m_sDesc.cstr() );

	CSphString sWarning;
	IndexDesc_t tIndexDesc;
	if ( !tIndexDesc.Parse ( tBson, tCmd.m_sIndex, sWarning ) )
		return false;

	if ( !sWarning.IsEmpty() )
		sphWarning ( "table '%s' create warning: %s", tCmd.m_sIndex.cstr(), sWarning.cstr() );

	if ( tIndexDesc.m_eType != IndexType_e::DISTR )
		return TlsMsg::Err ( "unsupported distributed table type '%s' for '%s:%s'", GetIndexTypeName ( tIndexDesc.m_eType ), tCmd.m_sCluster.cstr(), tCmd.m_sIndex.cstr() );

	CSphConfigSection hConf;
	tIndexDesc.Save ( hConf );

	StrVec_t dWarnings;
	DistributedIndexRefPtr_t pIdx ( new DistributedIndex_t );
	bool bOk = ConfigureDistributedIndex ( []( const auto & sIdx ){ return true; }, *pIdx, tCmd.m_sIndex.cstr(), hConf, sError, &dWarnings );
	for ( const CSphString & sMsg : dWarnings )
		sphWarning ( "distributed table '%s:%s': %s", tCmd.m_sCluster.cstr(), tCmd.m_sIndex.cstr(), sMsg.cstr() );
	if ( !bOk || pIdx->IsEmpty() )
	{
		TlsMsg::Err ( "failed to create distributed table '%s:%s': %s", tCmd.m_sCluster.cstr(), tCmd.m_sIndex.cstr(), sError.cstr() );
		sError = "";
		return false;
	}

	// finally, check and add a new or replace an existed distributed index to global table
	if ( !CanReplaceIndex ( tCmd.m_sCluster, tCmd.m_sIndex ) )
		return false;

	g_pDistIndexes->AddOrReplace ( pIdx, tCmd.m_sIndex );

	return true;
}

void ReceiveDistIndex ( ISphOutputBuffer & tOut, InputBuffer_c & tBuf, CSphString & sCluster )
{
	ClusterSendDistIndex_c tReq;
	DistIndexSendRequest_t tDistCmd;

	ClusterSendDistIndex_c::ParseRequest ( tBuf, tDistCmd );
	sCluster = tDistCmd.m_sCluster;
	if ( AddDistIndex ( tDistCmd ) )
		ClusterSendDistIndex_c::BuildReply ( tOut );
}
