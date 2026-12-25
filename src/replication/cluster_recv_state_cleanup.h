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

#pragma once

#include "api_command_cluster.h"

struct RecvStateCleanupRequest_t : ClusterRequest_t
{
	CSphString m_sIndex;
	uint64_t m_uJoinId = 0; // of the join of the receiving node which asked for the table, see CheckJoinId()
};

void operator<< ( ISphOutputBuffer & tOut, const RecvStateCleanupRequest_t & tReq );
void operator>> ( MemInputBuffer_c & tOut, RecvStateCleanupRequest_t & tReq );

using ClusterRecvStateCleanup_c = ClusterCommand_T<E_CLUSTER::RECV_STATE_CLEANUP, RecvStateCleanupRequest_t, EmptyReply_t>;

void ReceiveClusterRecvStateCleanup ( ISphOutputBuffer& tOut, InputBuffer_c& tBuf, CSphString& sCluster );