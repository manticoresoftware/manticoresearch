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

#include "std/string.h"
#include "searchdconfig.h"
#include "searchdha.h"
#include "api_command_cluster.h"

struct ClusterIndexAddLocalRequest_t : ClusterRequest_t
{
	CSphString m_sIndex; // local name of index
	IndexType_e m_eIndex = IndexType_e::ERROR_;
	bool m_bSendFilesSuccess = false;
	uint64_t m_uBulkChunkId = 0; // not 0: prepare (success) or abort a bulk_import chunk of table m_sIndex, not the table
	int64_t m_iShardLayoutVersion = 0; // of a shard of a sharded table, which the node that gets it keeps
	uint64_t m_uJoinId = 0; // of the join of the receiving node which asked for the table, see CheckJoinId()
};

void operator<< ( ISphOutputBuffer& tOut, const ClusterIndexAddLocalRequest_t& tReq );
void operator>> ( MemInputBuffer_c& tOut, ClusterIndexAddLocalRequest_t& tReq );

struct ClusterIndexAddLocalReply_t
{
	bool m_bOutOfDate = false; // the table is not taken: the node has asked for its state again, see CheckJoinId()
};

void operator<< ( ISphOutputBuffer& tOut, const ClusterIndexAddLocalReply_t& tReply );
void operator>> ( InputBuffer_c& tIn, ClusterIndexAddLocalReply_t& tReply );
StringBuilder_c& operator<< ( StringBuilder_c& tOut, const ClusterIndexAddLocalReply_t& tReply );

using ClusterIndexAddLocal_c = ClusterCommand_T<E_CLUSTER::INDEX_ADD_LOCAL, ClusterIndexAddLocalRequest_t, ClusterIndexAddLocalReply_t>;

bool AddLoadedIndexIntoCluster ( const CSphString & sCluster, const CSphString & sIndex );