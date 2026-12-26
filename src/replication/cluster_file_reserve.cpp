//
// Copyright (c) 2017-2026, Manticore Software LTD (https://manticoresearch.com)
// Copyright (c) 2001-2016, Andrew Aksyonoff
// Copyright (c) 2008-2016, Sphinx Technologies Inc
// All rights reserved
//
// This program is free software; you can redistribute it and/or modify
// it under the terms of the GNU General Public License. You should have
// received a copy of the GPL license along with this program; if you
// did not, you can find it at http://www.gnu.org
//


#include "cluster_file_reserve.h"
#include "cluster_commands.h"

#include "api_command_cluster.h"
#include "searchdreplication.h"
#include "digest_sha1.h"
#include "send_files.h"
#include "recv_state.h"
#include "api_reply_stream.h"
#include "cluster_bulk_chunk.h"

void GetArray ( StrVec_t& dBuf, InputBuffer_c& tIn )
{
	int iCount = tIn.GetInt();
	if ( !iCount )
		return;

	// no list is longer than what is left of the packet. Asking for that many bytes is what marks the buffer as broken
	if ( iCount<0 || iCount>tIn.HasBytes() )
	{
		tIn.GetRawString ( iCount );
		return;
	}

	dBuf.Resize ( iCount );
	for ( CSphString& sVal : dBuf )
		sVal = tIn.GetString();
}

void GetArray ( FixedStrVec_t& dBuf, InputBuffer_c& tIn )
{
	int iCount = tIn.GetInt();
	if ( !iCount )
		return;

	dBuf.Reset ( iCount );
	for ( CSphString& sVal : dBuf )
		sVal = tIn.GetString();
}

template<typename T>
void GetArray ( CSphFixedVector<T>& dBuf, InputBuffer_c& tIn )
{
	int iCount = tIn.GetInt();
	if ( !iCount )
		return;

	dBuf.Reset ( iCount );
	tIn.GetBytes ( dBuf.Begin(), (int)dBuf.GetLengthBytes() );
}

template<typename T>
void GetArray ( CSphVector<T>& dBuf, InputBuffer_c& tIn )
{
	int iCount = tIn.GetInt();
	if ( !iCount )
		return;

	dBuf.Resize ( iCount );
	tIn.GetBytes ( dBuf.Begin(), (int)dBuf.GetLengthBytes() );
}


template<typename T>
void SendArray ( const VecTraits_T<T>& dBuf, ISphOutputBuffer& tOut )
{
	tOut.SendInt ( dBuf.GetLength() );
	if ( dBuf.GetLength() )
		tOut.SendBytes ( dBuf.Begin(), dBuf.GetLengthBytes() );
}

void SendArray ( const VecTraits_T<CSphString>& dBuf, ISphOutputBuffer& tOut )
{
	tOut.SendInt ( dBuf.GetLength() );
	for ( const CSphString& sVal : dBuf )
		tOut.SendString ( sVal.cstr() );
}

void SendSyncSrcLayout ( ISphOutputBuffer & tOut, const SyncSrc_t & tSrc )
{
	SendArray ( tSrc.m_dBaseNames, tOut );
	SendArray ( tSrc.m_dChunks, tOut );
	SendArray ( tSrc.m_dHashes, tOut );
}

void GetSyncSrcLayout ( InputBuffer_c & tIn, SyncSrc_t & tSrc )
{
	GetArray ( tSrc.m_dBaseNames, tIn );
	GetArray ( tSrc.m_dChunks, tIn );
	GetArray ( tSrc.m_dHashes, tIn );
}

void operator<< ( ISphOutputBuffer& tOut, const FileReserveRequest_t& tReq )
{
	tOut << (const ClusterRequest_t&) tReq;
	tOut.SendString ( tReq.m_sIndex.cstr() );
	tOut.SendString ( tReq.m_sIndexFileName.cstr() );

	assert ( tReq.m_pChunks );
	SendSyncSrcLayout ( tOut, *tReq.m_pChunks );

	tOut << tReq.m_tProgressCtx;
	tOut.SendUint64 ( tReq.m_uBulkChunkId );
	if ( tReq.m_uJoinId )
		tOut.SendUint64 ( tReq.m_uJoinId );
}

StringBuilder_c& operator<< ( StringBuilder_c& tOut, const FileReserveRequest_t& tReq )
{
	const SyncSrc_t* pSrc = tReq.m_pChunks;
	tOut << (const ClusterRequest_t&)tReq
		<< "index" << tReq.m_sIndex << "indexfilename" << tReq.m_sIndexFileName
		<< "basenames:" << pSrc->m_dBaseNames.GetLength()
		<< "chunks:" << pSrc->m_dChunks.GetLength()
		<< "hashes:" << pSrc->m_dHashes.GetLength()
		<< "bulk_import chunk:" << tReq.m_uBulkChunkId;
	return tOut;
}

void operator>> ( InputBuffer_c& tIn, FileReserveRequest_t& tReq )
{
	tIn >> (ClusterRequest_t&)tReq;
	tReq.m_sIndex = tIn.GetString();
	tReq.m_sIndexFileName = tIn.GetString();

	assert ( tReq.m_pChunks );
	GetSyncSrcLayout ( tIn, *tReq.m_pChunks );

	tIn >> tReq.m_tProgressCtx;
	tReq.m_uBulkChunkId = tIn.GetUint64();
	if ( tIn.HasBytes()>0 )
		tReq.m_uJoinId = tIn.GetUint64();
}


void operator<< ( ISphOutputBuffer& tOut, const FileReserveReply_t& tReq )
{
	tOut.SendByte ( tReq.m_bIndexActive );
	tOut.SendByte ( tReq.m_bOutOfDate );
	SendArray ( tReq.m_dRemotePaths, tOut );
	tOut.SendInt ( tReq.m_dNodeChunksMask.GetSize() );
	tOut.SendBytes ( tReq.m_dNodeChunksMask.Begin(), tReq.m_dNodeChunksMask.GetSizeBytes() );
}

StringBuilder_c& operator<< ( StringBuilder_c& tOut, const FileReserveReply_t& tReq )
{
	tOut << "index active:" << (tReq.m_bIndexActive?"yes":"no")
		<< "remote paths:" << tReq.m_dRemotePaths
		<< "mask size:" << tReq.m_dNodeChunksMask.GetSize();
	return tOut;
}

void operator>> ( InputBuffer_c& tIn, FileReserveReply_t& tReq )
{
	tReq.m_bIndexActive = !!tIn.GetByte();
	tReq.m_bOutOfDate = !!tIn.GetByte();
	GetArray ( tReq.m_dRemotePaths, tIn );
	int iBits = tIn.GetInt();
	tReq.m_dNodeChunksMask.Init ( iBits );
	tIn.GetBytes ( tReq.m_dNodeChunksMask.Begin(), tReq.m_dNodeChunksMask.GetSizeBytes() );
}


bool IsReplicationFileName ( const CSphString & sName )
{
	if ( sName.IsEmpty() || sName=="." || sName==".." )
		return false;

	for ( const char * p = sName.cstr(); *p; ++p )
		if ( *p=='/' || *p=='\\' )
			return false;

	return true;
}


// command at remote node for CLUSTER_FILE_RESERVE to check
// - file could be allocated on disk at table path and reserve disk space for a file
// - or make sure that index has exact same index file, ie sha1 matched
bool ClusterFileReserve ( const FileReserveRequest_t & tCmd, FileReserveReply_t & tRes )
{
	sphLogDebugRpl ( "reserve table '%s'", tCmd.m_sIndex.cstr() );

	// a refusal is a reply and not an error: the donor must not try again
	if ( !CheckJoinId ( tCmd.m_sCluster, tCmd.m_uJoinId ) )
	{
		sphLogDebugRpl ( "reserve table '%s' refused: %s", tCmd.m_sIndex.cstr(), TlsMsg::MoveToString().cstr() );
		tRes.m_bOutOfDate = true;
		return true;
	}

	if ( tCmd.m_uBulkChunkId )
		return ReserveBulkChunk ( tCmd, tRes );

	if ( !CanReplaceIndex ( tCmd.m_sCluster, tCmd.m_sIndex ) )
		return false;

	if ( !IsReplicationFileName ( tCmd.m_sIndexFileName ) )
		return TlsMsg::Err ( "invalid replication table file name" );

	assert ( tCmd.m_pChunks );
	for ( const CSphString & sFile : tCmd.m_pChunks->m_dBaseNames )
		if ( !IsReplicationFileName ( sFile ) )
			return TlsMsg::Err ( "invalid replication file name" );

	// before the files are looked at: nothing writes into them after that
	const uint64_t uKey = WriterKey ( tCmd.m_sCluster, tCmd.m_sIndex, tCmd.m_uJoinId );
	RecvState::StartTransfer ( DoubleStringKey ( tCmd.m_sCluster, tCmd.m_sIndex ), uKey );
	// a reservation which fails ends the transfer of the table here
	bool bReserved = false;
	AT_SCOPE_EXIT ( [&bReserved, uKey] { if ( !bReserved ) RecvState::Free ( uKey ); } );

	CSphString sLocalIndexPath;

	auto pProgressSst = GetClusterProgress ( tCmd.m_sCluster );
	if ( pProgressSst )
		pProgressSst->StartLocalStage ( tCmd.m_tProgressCtx, SstStage_e::RESERVE_FILES );
	AT_SCOPE_EXIT ( [&pProgressSst] { if ( pProgressSst ) pProgressSst->FinishLocalStage(); } );

	// use index path first
	{
		cServedIndexRefPtr_c pServed = GetServed ( tCmd.m_sIndex );
		if ( ServedDesc_t::IsMutable ( pServed ) )
		{
			tRes.m_bIndexActive = true;
			sLocalIndexPath = pServed->m_sIndexPath;
			RIdx_T<RtIndex_i*> ( pServed )->ProhibitSave();
			RecvState::GetState ( uKey )->NoteProhibitSave ( tCmd.m_sCluster, tCmd.m_uJoinId, tCmd.m_sIndex, pServed.Ptr() );
		}
	}

	tRes.m_dRemotePaths.Resize ( tCmd.m_pChunks->m_dBaseNames.GetLength ());

	// use regular table path or existing index path
	if ( tRes.m_bIndexActive )
	{
		CSphString sPathOnly = GetPathOnly ( sLocalIndexPath );
		// set index files names into existing index files
		ARRAY_FOREACH ( iFile, tCmd.m_pChunks->m_dBaseNames )
		{
			const CSphString & sFile = tCmd.m_pChunks->m_dBaseNames[iFile];
			tRes.m_dRemotePaths[iFile].SetSprintf ( "%s%s", sPathOnly.cstr(), sFile.cstr() );
		}
	} else
	{
		// index in its own data_dir directory
		CSphString sIndexDir = GetDatadirPath ( tCmd.m_sIndexFileName );
		MkDir ( sIndexDir.cstr() );

		// set index files names into table folder
		ARRAY_FOREACH ( iFile, tCmd.m_pChunks->m_dBaseNames )
		{
			const CSphString & sFile = tCmd.m_pChunks->m_dBaseNames[iFile];
			tRes.m_dRemotePaths[iFile].SetSprintf ( "%s/%s", sIndexDir.cstr(), sFile.cstr() );
		}
		sLocalIndexPath.SetSprintf ( "%s/%s", sIndexDir.cstr(), tCmd.m_sIndexFileName.cstr() );
	}

	int iBits = tCmd.m_pChunks->m_dChunks.Last().m_iHashStartItem + tCmd.m_pChunks->m_dChunks.Last().GetChunksCount();
	tRes.m_dNodeChunksMask.Init ( iBits );

	CSphVector<BYTE> dReadBuf;

	// check file exists, same size and same hash
	ARRAY_FOREACH ( iFile, tRes.m_dRemotePaths )
	{
		TlsMsg::KeepError_c sError;
		const CSphString & sFile = tRes.m_dRemotePaths[iFile];
		const FileChunks_t & tFile = tCmd.m_pChunks->m_dChunks[iFile];

		if ( sphIsReadable ( sFile ) )
		{
			int64_t iLen = 0;
			{
				CSphAutofile tOut ( sFile, SPH_O_READ, sError, false );
				if ( tOut.GetFD()<0 )
					return false;

				iLen = tOut.GetSize();
			}

			// check only in case size matched
			if ( iLen==tFile.m_iFileSize )
			{
				if ( !VerifyFileHash ( iFile, sFile, *tCmd.m_pChunks, tRes.m_dNodeChunksMask, dReadBuf, sError ) )
					return false;
			}
		}

		if ( pProgressSst )
			pProgressSst->AddComplete ( tFile.m_iFileSize );
	}

	StrVec_t dLocalPaths;
	TLS_MSG_STRING ( sError );
	if ( !ReserveFiles ( tRes.m_dRemotePaths, tCmd.m_pChunks->m_dChunks, tRes.m_dNodeChunksMask, dLocalPaths, sError ) )
		return false;
	tRes.m_dRemotePaths.SwapData ( dLocalPaths );

	RecvState::GetState ( uKey )->SetMerge ( *tCmd.m_pChunks, tRes, sLocalIndexPath, dLocalPaths );
	bReserved = true;
	return true;
}

bool ReceiveClusterFileReserve ( GenericOutputBuffer_c & tOut, InputBuffer_c & tBuf, CSphString& sCluster, WORD uReplyVersion, DWORD uHeartbeatIntervalMs )
{
	SyncSrc_t tSrc;
	FileReserveRequest_t tCmd;
	tCmd.m_pChunks = &tSrc;
	ClusterFileReserve_c::ParseRequest ( tBuf, tCmd );
	sCluster = tCmd.m_sCluster;

	FileReserveReply_t tRes;
	ApiReplyStream_c tStream ( uHeartbeatIntervalMs, uReplyVersion, tOut );
	tStream.Start ();
	const bool bReserved = ClusterFileReserve ( tCmd, tRes );
	if ( !tStream.StopAndHandoff () )
		return false;

	if ( bReserved )
		ClusterFileReserve_c::BuildReply ( tOut, tRes );
	return true;
}


bool SendClusterFileReserve ( VecRefPtrs_t<AgentConn_t*>& dAgents )
{
	if ( dAgents.IsEmpty() )
		return false;

	ClusterFileReserve_c tReq;
	return PerformRemoteTasksWrap ( dAgents, tReq, tReq, true );
}
