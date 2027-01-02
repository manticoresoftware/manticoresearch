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

#include "recv_state.h"
#include "cluster_recv_state_cleanup.h"
#include "searchdreplication.h"

void operator<< ( ISphOutputBuffer & tOut, const RecvStateCleanupRequest_t & tReq )
{
	tOut << (const ClusterRequest_t &) tReq;
	tOut.SendString ( tReq.m_sIndex.cstr() );
	if ( tReq.m_uJoinId )
		tOut.SendUint64 ( tReq.m_uJoinId );
}

void operator>> ( MemInputBuffer_c & tIn, RecvStateCleanupRequest_t & tReq )
{
	tIn >> (ClusterRequest_t &)tReq;
	tReq.m_sIndex = tIn.GetString();
	if ( tIn.HasBytes()>0 )
		tReq.m_uJoinId = tIn.GetUint64();
}

static bool CleanupRecvState ( const RecvStateCleanupRequest_t & tCmd )
{
	if ( !CheckJoinId ( tCmd.m_sCluster, tCmd.m_uJoinId ) )
		return false;

	RecvState::Free ( WriterKey ( tCmd.m_sCluster, tCmd.m_sIndex, tCmd.m_uJoinId ) );
	return true;
}

// command at remote to free RecvState
void ReceiveClusterRecvStateCleanup ( ISphOutputBuffer & tOut, InputBuffer_c & tBuf, CSphString & sCluster )
{
	RecvStateCleanupRequest_t tCmd;
	ClusterRecvStateCleanup_c::ParseRequest ( tBuf, tCmd );
	sCluster = tCmd.m_sCluster;
	if ( CleanupRecvState ( tCmd ) )
		ClusterRecvStateCleanup_c::BuildReply ( tOut );
}

