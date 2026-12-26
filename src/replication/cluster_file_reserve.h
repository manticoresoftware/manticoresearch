//
// Copyright (c) 2019-2026, Manticore Software LTD (https://manticoresearch.com)
// All rights reserved
//
// This program is free software; you can redistribute it and/or modify
// it under the terms of the GNU General Public License. You should have
// received a copy of the GPL license along with this program; if you
// did not, you can find it at http://www.gnu.org
//

#pragma once

#include "searchdha.h"
#include "api_command_cluster.h"
#include "cluster_sst_progress.h"

struct SyncSrc_t;
struct FileReserveRequest_t: ClusterRequest_t
{
	CSphString m_sIndex;
	CSphString m_sIndexFileName;
	SyncSrc_t* m_pChunks = nullptr;

	// donor - joiner progress related
	SstProgressContext_t m_tProgressCtx;

	uint64_t m_uBulkChunkId = 0; // not 0: the files are a bulk_import chunk of table m_sIndex, not the table
	uint64_t m_uJoinId = 0; // of the join of the receiving node which asked for these files, see CheckJoinId()
};

void operator<< ( ISphOutputBuffer& tOut, const FileReserveRequest_t& tReq );
void operator>> ( InputBuffer_c& tIn, FileReserveRequest_t& tReq );
StringBuilder_c& operator<< ( StringBuilder_c& tOut, const FileReserveRequest_t& tReq );

struct SyncDst_t
{
	CSphBitvec m_dNodeChunksMask;
	StrVec_t m_dRemotePaths;
};

struct FileReserveReply_t: SyncDst_t
{
	bool m_bIndexActive = false;
	bool m_bOutOfDate = false; // nothing is reserved: the node has asked for its state again, see CheckJoinId()
};

void operator<< ( ISphOutputBuffer& tOut, const FileReserveReply_t& tReq );
void operator>> ( InputBuffer_c& tIn, FileReserveReply_t& tReq );
StringBuilder_c& operator<< ( StringBuilder_c& tOut, const FileReserveReply_t& tReq );

// API command to remote node prior to file send
using ClusterFileReserve_c = ClusterCommand_T<E_CLUSTER::FILE_RESERVE, FileReserveRequest_t, FileReserveReply_t>;

bool IsReplicationFileName ( const CSphString & sName );

// the count, then each string
void SendArray ( const VecTraits_T<CSphString>& dBuf, ISphOutputBuffer& tOut );
// a count which cannot be right leaves tIn with an error
void GetArray ( StrVec_t& dBuf, InputBuffer_c& tIn );

void SendSyncSrcLayout ( ISphOutputBuffer & tOut, const SyncSrc_t & tSrc );
void GetSyncSrcLayout ( InputBuffer_c & tIn, SyncSrc_t & tSrc );
bool SendClusterFileReserve ( VecRefPtrs_t<AgentConn_t*>& dAgents );


