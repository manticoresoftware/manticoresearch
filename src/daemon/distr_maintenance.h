//
// Copyright (c) 2017-2026, Manticore Software LTD (https://manticoresearch.com)
// All rights reserved
//
// This program is free software; you can redistribute it and/or modify
// it under the terms of the GNU General Public License. You should have
// received a copy of the GPL license along with this program; if you
// did not, you can find it at http://www.gnu.org/
//

#pragma once

#include "searchdaemon.h"
#include "searchdha.h"
#include "searchdsql.h"
#include "failures_log.h"

/// run a statement on the local table number iLocal of a distributed or shard table
using LocalTableAction_fn = std::function<bool ( int iLocal, CSphString & sError )>;

/// local tables which are flushed or optimized at the same time
static constexpr int MAINTENANCE_CONCURRENCY = 8;

/// run fnLocal for every local table of sDistr, up to iConcurrency at a time, while the agents execute the request.
/// Every failure goes to dFailures
void RunOnDistributedParts ( const CSphString & sDistr, const StrVec_t & dLocal, VecRefPtrsAgentConn_t & dAgents, RequestBuilder_i & tRequest, ReplyParser_i & tParser, const LocalTableAction_fn & fnLocal, int iConcurrency, SearchFailuresLog_c & dFailures );

/// answer OK, or report all the failures as one error
void SendDistributedResult ( RowBuffer_i & tOut, SearchFailuresLog_c & dFailures, int iWarnings=0 );

/// truncate every local table with fnLocal and forward the statement to the agents. Warnings of agents are added to dWarnings
void TruncateDistributed ( RowBuffer_i & tOut, const SqlStmt_t & tStmt, Str_t sQuery, const DistributedIndex_t & tDistr, const LocalTableAction_fn & fnLocal, StrVec_t & dWarnings );

/// for a statement which is not replicated: run fnLocal for every local table and forward the statement to every mirror of the agents
void ForwardToAllMirrors ( RowBuffer_i & tOut, const SqlStmt_t & tStmt, Str_t sQuery, const DistributedIndex_t & tDistr, const LocalTableAction_fn & fnLocal );
