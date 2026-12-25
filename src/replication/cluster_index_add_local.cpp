//
// Copyright (c) 2019-2026, Manticore Software LTD (https://manticoresearch.com)
// All rights reserved
//
// This program is free software; you can redistribute it and/or modify
// it under the terms of the GNU General Public License. You should have
// received a copy of the GPL license along with this program; if you
// did not, you can find it at http://www.gnu.org
//

#include "cluster_index_add_local.h"
#include "api_command_cluster.h"
#include "cluster_commands.h"
#include "searchdreplication.h"

#include "api_reply_stream.h"
#include "digest_sha1.h"
#include "recv_state.h"
#include "cluster_bulk_chunk.h"


void operator<< ( ISphOutputBuffer& tOut, const ClusterIndexAddLocalRequest_t& tReq )
{
	tOut << (const ClusterRequest_t&) tReq;
	tOut.SendString ( tReq.m_sIndex.cstr() );
	tOut.SendByte ( (BYTE)tReq.m_eIndex );
	tOut.SendByte ( tReq.m_bSendFilesSuccess );
	tOut.SendUint64 ( tReq.m_uBulkChunkId );
	// the join id comes after the layout version, which is then sent even as 0
	if ( tReq.m_iShardLayoutVersion || tReq.m_uJoinId )
		tOut.SendUint64 ( tReq.m_iShardLayoutVersion );
	if ( tReq.m_uJoinId )
		tOut.SendUint64 ( tReq.m_uJoinId );
}

StringBuilder_c& operator<< ( StringBuilder_c& tOut, const ClusterIndexAddLocalRequest_t& tReq )
{
	tOut << (const ClusterRequest_t&)tReq;
	tOut << "index:" << tReq.m_sIndex;
	tOut << "type:" << (BYTE)tReq.m_eIndex;
	tOut << "SendFilesSuccess:" << tReq.m_bSendFilesSuccess;
	tOut << "bulk_import chunk:" << tReq.m_uBulkChunkId;
	return tOut;
}

void operator>> ( MemInputBuffer_c& tIn, ClusterIndexAddLocalRequest_t& tReq )
{
	tIn >> (ClusterRequest_t&)tReq;
	tReq.m_sIndex = tIn.GetString();
	tReq.m_eIndex = (IndexType_e)tIn.GetByte();
	tReq.m_bSendFilesSuccess = !!tIn.GetByte();
	tReq.m_uBulkChunkId = tIn.GetUint64();
	if ( tIn.HasBytes()>0 )
		tReq.m_iShardLayoutVersion = (int64_t)tIn.GetUint64();
	if ( tIn.HasBytes()>0 )
		tReq.m_uJoinId = tIn.GetUint64();
}


void operator<< ( ISphOutputBuffer& tOut, const ClusterIndexAddLocalReply_t& tReply )
{
	tOut.SendByte ( tReply.m_bOutOfDate );
}

StringBuilder_c& operator<< ( StringBuilder_c& tOut, const ClusterIndexAddLocalReply_t& tReply )
{
	tOut << "outofdate:" << (BYTE)tReply.m_bOutOfDate;
	return tOut;
}

void operator>> ( InputBuffer_c& tIn, ClusterIndexAddLocalReply_t& tReply )
{
	tReply.m_bOutOfDate = !!tIn.GetByte();
}

struct ScopedState_t
{
	ScopedState_t ( uint64_t uState, RecvState::RefPtr_t pState )
		: m_uState ( uState )
		, m_pState ( std::move ( pState ) )
	{}
	~ScopedState_t()
	{
		RecvState::Free ( m_uState );
		// the transfer may have been dropped while its table was loaded, which has prohibited the saves once more since
		m_pState->Cancel();
	}
	uint64_t m_uState = 0;
	RecvState::RefPtr_t m_pState;
};

static void RemoveFiles ( const sph::StringSet& hActiveFiles, const VecTraits_T<CSphString>& dFiles )
{
	StrVec_t dRemove;
	for ( const auto& sFile : dFiles )
		if ( !hActiveFiles[sFile] )
			dRemove.Add ( sFile );
	RemoveFiles ( dRemove );
}

static void RemoveFiles ( const FilesTrait_t& tIndexFiles, const StrVec_t& dRenamedOld )
{
	sph::StringSet hActiveFiles;
	for ( const auto& sFile : tIndexFiles.m_dRef )
		hActiveFiles.Add ( sFile );

	RemoveFiles ( hActiveFiles, tIndexFiles.m_dOld );
	RemoveFiles ( hActiveFiles, dRenamedOld );
}

// load index from disk files for cluster use
static ServedIndexRefPtr_c LoadNewIndex ( const CSphString & sIndexPath, IndexType_e eIndexType, const char * szIndexName, FilesTrait_t & tIndexFiles )
{
	CSphConfigSection hIndex;
	hIndex.Add ( CSphVariant ( sIndexPath.cstr() ), "path" );
	hIndex.Add ( CSphVariant ( GetIndexTypeName ( eIndexType ) ), "type" );
	// dummy
	hIndex.Add ( CSphVariant ( "text" ), "rt_field" );
	hIndex.Add ( CSphVariant ( "gid" ), "rt_attr_uint" );

	TLS_MSG_STRING ( sError );
	ServedIndexRefPtr_c pResult;
	auto [eAdd, pNewServed] = AddIndex ( szIndexName, hIndex, false, true, true, nullptr, sError );

	assert ( eAdd == ADD_NEEDLOAD || eAdd == ADD_ERROR );
	if ( eAdd != ADD_NEEDLOAD )
		return pResult;

	assert ( pNewServed );

	StrVec_t dWarnings;
	bool bPrealloc = PreallocNewIndex ( *pNewServed, &hIndex, szIndexName, dWarnings, sError );
	if ( !bPrealloc )
		return pResult;

	UnlockedHazardIdxFromServed ( *pNewServed )->GetIndexFiles ( tIndexFiles.m_dRef, tIndexFiles.m_dRef );
	for ( const auto& i : dWarnings )
		sphWarning ( "table '%s': %s", szIndexName, i.cstr() );

	pResult = std::move ( pNewServed );
	return pResult;
}

// load index into daemon
static bool LoadAndReplaceIndex ( const CSphString& sIndexPath, IndexType_e eIndexType, const CSphString & sIndexName, int64_t iShardLayoutVersion, FilesTrait_t & tIndexFiles )
{
	auto pNewIndex = LoadNewIndex ( sIndexPath, eIndexType, sIndexName.cstr(), tIndexFiles );
	if ( !pNewIndex )
		return false;

	pNewIndex->m_iShardLayoutVersion = iShardLayoutVersion;

	// a table which was there stays in its cluster: a node which is started by hand before the join ends serves what it
	// has. Read right before the replacement, as LEAVE or DELETE CLUSTER may have cleared it while the files were loaded
	Threads::ScopedCoroMutex_t tNoClusterChange ( g_tClusterAssignLock );
	cServedIndexRefPtr_c pReplaced = GetServed ( sIndexName );
	if ( pReplaced )
		pNewIndex->m_sCluster = pReplaced->m_sCluster;
	g_pLocalIndexes->AddOrReplace ( pNewIndex, sIndexName );
	return true;
}

// load index into daemon
// in case index already exists prohibit it to save on index delete as disk files has fresh data received from remote node
static bool LoadIndex ( const CSphString & sIndexPath, IndexType_e eIndexType, const CSphString & sIndexName, int64_t iShardLayoutVersion, FilesTrait_t & tIndexFiles,
	const ClusterIndexAddLocalRequest_t & tAddCmd, RecvState_c & tState )
{
	cServedIndexRefPtr_c pOldIndex = GetServed ( sIndexName );
	if ( !ServedDesc_t::IsMutable ( pOldIndex ) )
		return LoadAndReplaceIndex ( sIndexPath, eIndexType, sIndexName.cstr(), iShardLayoutVersion, tIndexFiles );

	WIdx_T<RtIndex_i*> pIndex { pOldIndex };
	pIndex->ProhibitSave();
	tState.NoteProhibitSave ( tAddCmd.m_sCluster, tAddCmd.m_uJoinId, sIndexName, pOldIndex.Ptr() );
	pIndex->GetIndexFiles ( tIndexFiles.m_dOld, tIndexFiles.m_dOld );
	return LoadAndReplaceIndex ( sIndexPath, eIndexType, sIndexName.cstr(), iShardLayoutVersion, tIndexFiles );
}


// rename to .old the files of the served table the donor did not send (e.g. its .ram),
// as the received table would load them just because they exist
static bool RotateLocalOnlyFiles ( const MergeState_t & tMerge, const CSphString & sIndex, FilesTrait_t & tFilesGuard, CSphString & sError )
{
	cServedIndexRefPtr_c pServed = GetServed ( sIndex );
	if ( !ServedDesc_t::IsMutable ( pServed ) )
		return true;

	StrVec_t dLocalFiles;
	RIdx_T<RtIndex_i*> ( pServed )->GetIndexFiles ( dLocalFiles, dLocalFiles );

	sph::StringSet hDonorFiles ( tMerge.m_dFilesRef );

	StrVec_t dFiles;
	StrVec_t dFilesOld;
	for ( const auto & sFile : dLocalFiles )
	{
		if ( hDonorFiles[sFile] || !sphFileExists ( sFile.cstr(), nullptr ) )
			continue;

		dFiles.Add ( sFile );
		dFilesOld.Add().SetSprintf ( "%s.old", sFile.cstr() );
	}

	if ( !RenameWithRollback ( dFiles, dFilesOld, sError ) )
		return false;

	tFilesGuard.m_dRef.Append ( dFiles );
	tFilesGuard.m_dOld.Append ( dFilesOld );
	return true;
}

// command at remote node for CLUSTER_INDEX_ADD_LOCAL to check sha1 of index file matched and load index into daemon
static bool AddReceivedIndex ( const ClusterIndexAddLocalRequest_t& tAddCmd, ClusterIndexAddLocalReply_t& tReply )
{
	// a refusal is a reply and not an error: the donor must not try again
	if ( !CheckJoinId ( tAddCmd.m_sCluster, tAddCmd.m_uJoinId ) )
	{
		sphLogDebugRpl ( "table '%s' refused: %s", tAddCmd.m_sIndex.cstr(), TlsMsg::MoveToString().cstr() );
		tReply.m_bOutOfDate = true;
		return true;
	}

	if ( tAddCmd.m_uBulkChunkId )
		return tAddCmd.m_bSendFilesSuccess ? PrepareBulkChunk ( tAddCmd ) : AbortBulkChunk ( tAddCmd );

	uint64_t uKey = WriterKey ( tAddCmd.m_sCluster, tAddCmd.m_sIndex, tAddCmd.m_uJoinId );
	auto pState = RecvState::FindState ( uKey );
	if ( !pState )
		return TlsMsg::Err ( "missed writer state at joiner node for cluster '%s' table '%s'", tAddCmd.m_sCluster.cstr(), tAddCmd.m_sIndex.cstr() );

	ScopedState_t tStateGuard ( uKey, pState );
	std::unique_ptr<MergeState_t> pMerge { pState->Flush () };
	// two of these commands can come for one table at once, and only the first gets the state
	if ( !pMerge )
		return TlsMsg::Err ( "missed writer state at joiner node for cluster '%s' table '%s'", tAddCmd.m_sCluster.cstr(), tAddCmd.m_sIndex.cstr() );
	// whatever is staged and not taken into use is removed
	AT_SCOPE_EXIT ( [&pMerge] { RemoveStagedFiles ( *pMerge ); } );

	// a donor of an earlier join, one which does not say which join it serves, may still write into the same files
	const int iUnverified = pState->FindUnverified();
	if ( tAddCmd.m_bSendFilesSuccess && iUnverified!=-1 )
		return TlsMsg::Err ( "file '%s' of table '%s' was written after its check, or did not come", pMerge->m_dFilesNew[iUnverified].cstr(), tAddCmd.m_sIndex.cstr() );

	if ( tAddCmd.m_eIndex!=IndexType_e::PERCOLATE && tAddCmd.m_eIndex!=IndexType_e::RT )
		return TlsMsg::Err ( "unsupported type '%s' in index '%s'", GetIndexTypeName ( tAddCmd.m_eIndex ), tAddCmd.m_sIndex.cstr() );

	if ( !CanReplaceIndex ( tAddCmd.m_sCluster, tAddCmd.m_sIndex ) )
		return false;

	// the table stays as it is when the donor could not send all of it
	if ( !tAddCmd.m_bSendFilesSuccess )
	{
		sphLogDebugRpl ( "rolling-back table '%s' of cluster '%s'", tAddCmd.m_sIndex.cstr(), tAddCmd.m_sCluster.cstr() );
		return true;
	}

	sphLogDebugRpl ( "rotating table '%s' content from %s", tAddCmd.m_sIndex.cstr(), pMerge->m_sIndexPath.cstr() );
	RollbackFilesGuard_t tFilesGuard;
	TLS_MSG_STRING ( sError );
	if ( !RotateFiles ( *pMerge, tFilesGuard.m_tFiles, sError ) )
		return false;

	// verify whole index only in case debug replication
#ifndef NDEBUG
	// if ( g_eLogLevel>=SPH_LOG_RPL_DEBUG )
	{
		sphLogDebugRpl ( "verify table '%s' from %s", tAddCmd.m_sIndex.cstr(), pMerge->m_sIndexPath.cstr() );

		// check that size matched and sha1 matched prior to loading index
		if ( !SyncSigVerify ( pMerge->m_dFilesRef, pMerge->m_dHashes ) )
			return false;
	}
#endif

	sphLogDebugRpl ( "loading table '%s' into cluster '%s' from %s", tAddCmd.m_sIndex.cstr(), tAddCmd.m_sCluster.cstr(), pMerge->m_sIndexPath.cstr() );

	if ( !RotateLocalOnlyFiles ( *pMerge, tAddCmd.m_sIndex, tFilesGuard.m_tFiles, sError ) )
		return false;

	FilesTrait_t tIndexFiles;

	if ( !LoadIndex ( pMerge->m_sIndexPath, tAddCmd.m_eIndex, tAddCmd.m_sIndex, tAddCmd.m_iShardLayoutVersion, tIndexFiles, tAddCmd, *pState.Ptr() ) )
		return TlsMsg::Err ( "failed to load index '%s'", tAddCmd.m_sIndex.cstr() );

	if ( !AddLoadedIndexIntoCluster ( tAddCmd.m_sCluster, tAddCmd.m_sIndex ) )
		return false;

	// keep: only files that donor has
	// remove:
	// - index files renamed to .old
	// - the old index files as the old index could have more files when the new index
	RemoveFiles ( tIndexFiles, tFilesGuard.m_tFiles.m_dOld );

	// clean rollback files lists
	tFilesGuard.m_tFiles.Reset();
	return true;
}

// command at remote node for CLUSTER_INDEX_ADD_LOCAL to check sha1 of index file matched and load index into daemon
bool ReceiveClusterIndexAddLocal ( GenericOutputBuffer_c& tOut, InputBuffer_c& tBuf, CSphString& sCluster, WORD uReplyVersion, DWORD uHeartbeatIntervalMs )
{
	ClusterIndexAddLocalRequest_t tAddCmd;
	ClusterIndexAddLocal_c::ParseRequest ( tBuf, tAddCmd );
	sCluster = tAddCmd.m_sCluster;

	ApiReplyStream_c tStream ( uHeartbeatIntervalMs, uReplyVersion, tOut );
	tStream.Start ();
	ClusterIndexAddLocalReply_t tReply;
	const bool bAnswered = AddReceivedIndex ( tAddCmd, tReply );
	if ( !tStream.StopAndHandoff () )
		return false;

	if ( bAnswered )
		ClusterIndexAddLocal_c::BuildReply ( tOut, tReply );
	return true;
}
