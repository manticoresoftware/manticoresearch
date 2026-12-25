//
// Copyright (c) 2017-2026, Manticore Software LTD (https://manticoresearch.com)
// All rights reserved
//
// This program is free software; you can redistribute it and/or modify
// it under the terms of the GNU General Public License. You should have
// received a copy of the GPL license along with this program; if you
// did not, you can find it at http://www.gnu.org/
//

#include "distr_maintenance.h"

#include "auth/auth.h"
#include "searchd_shard.h"
#include "searchd_shard_bulk.h"
#include "searchdreplication.h"

// these statements have no heartbeats over SEARCHD_COMMAND_SPHINXQL and on a big table outlast agent_query_timeout
static constexpr int MAINTENANCE_QUERY_TIMEOUT_MS = 3600000;

void RunOnDistributedParts ( const CSphString & sDistr, const StrVec_t & dLocal, VecRefPtrsAgentConn_t & dAgents, RequestBuilder_i & tRequest, ReplyParser_i & tParser, const LocalTableAction_fn & fnLocal, SearchFailuresLog_c & dFailures )
{
	CSphRefcountedPtr<RemoteAgentsObserver_i> pAgentsDone { GetObserver() };
	const bool bHasAgents = !dAgents.IsEmpty();
	if ( bHasAgents )
	{
		SetSessionAuth ( dAgents );
		ScheduleDistrJobs ( dAgents, &tRequest, &tParser, pAgentsDone, 0 );
	}

	ARRAY_FOREACH ( i, dLocal )
	{
		CSphString sError;
		if ( !fnLocal ( i, sError ) )
			dFailures.Submit ( dLocal[i], sDistr.cstr(), sError.cstr() );
	}

	if ( bHasAgents )
		pAgentsDone->Finish();

	for ( const AgentConn_t * pAgent : dAgents )
		if ( !pAgent->m_bSuccess )
			dFailures.SubmitEx ( pAgent->m_tDesc.m_sIndexes, sDistr.cstr(), "agent %s: %s",
				pAgent->m_tDesc.GetMyUrl().cstr(), pAgent->m_sFailure.IsEmpty() ? "request failed" : pAgent->m_sFailure.cstr() );
}

void SendDistributedResult ( RowBuffer_i & tOut, SearchFailuresLog_c & dFailures, int iWarnings )
{
	if ( dFailures.IsEmpty() )
	{
		tOut.Ok ( 0, iWarnings );
		return;
	}

	StringBuilder_c sReport;
	dFailures.BuildReport ( sReport );
	tOut.Error ( sReport.cstr() );
}

// replicas of a shard are in a cluster, so replication applies the statement to the others
static void GetOneReplicaPerAgent ( const DistributedIndex_t & tDistr, VecRefPtrsAgentConn_t & dAgents )
{
	for ( const auto & pMultiAgent : tDistr.m_dAgents )
	{
		auto * pAgent = new AgentConn_t;
		pAgent->m_tDesc.CloneFrom ( pMultiAgent->ChooseAgent() );
		pAgent->m_iMyConnectTimeoutMs = tDistr.GetAgentConnectTimeoutMs();
		pAgent->m_iMyQueryTimeoutMs = tDistr.GetAgentQueryTimeoutMs();
		dAgents.Add ( pAgent );
	}
}

// these statements take one table, while an agent may list several
static void SplitByTables ( const VecRefPtrsAgentConn_t & dAgents, VecRefPtrsAgentConn_t & dPerTable )
{
	for ( const AgentConn_t * pAgent : dAgents )
	{
		StrVec_t dTables;
		ParseIndexList ( pAgent->m_tDesc.m_sIndexes, dTables );
		for ( const CSphString & sTable : dTables )
		{
			auto * pPerTable = new AgentConn_t;
			pPerTable->m_tDesc.CloneFrom ( pAgent->m_tDesc );
			pPerTable->m_tDesc.m_sIndexes = sTable;
			pPerTable->m_iMyConnectTimeoutMs = pAgent->m_iMyConnectTimeoutMs;
			pPerTable->m_iMyQueryTimeoutMs = Max ( pAgent->m_iMyQueryTimeoutMs, MAINTENANCE_QUERY_TIMEOUT_MS );
			dPerTable.Add ( pPerTable );
		}
	}
}

static void ForwardMaintenance ( const SqlStmt_t & tStmt, Str_t sQuery, const VecRefPtrsAgentConn_t & dAgents, bool bShardPhysical, const LocalTableAction_fn & fnLocal, const StrVec_t & dLocal, int & iWarnings, CSphString & sWarning, SearchFailuresLog_c & dFailures )
{
	VecRefPtrsAgentConn_t dPerTable;
	SplitByTables ( dAgents, dPerTable );

	int iUpdated = 0;
	auto pRequest = CreateRequestBuilder ( sQuery, tStmt, bShardPhysical );
	auto pParser = CreateReplyParser ( false, iUpdated, iWarnings, dFailures, &sWarning );
	RunOnDistributedParts ( tStmt.m_sIndex, dLocal, dPerTable, *pRequest, *pParser, fnLocal, dFailures );
}

void TruncateDistributed ( RowBuffer_i & tOut, const SqlStmt_t & tStmt, Str_t sQuery, const DistributedIndex_t & tDistr, const LocalTableAction_fn & fnLocal, StrVec_t & dWarnings )
{
	const bool bShard = AsShard ( &tDistr )!=nullptr;
	const bool bValidCluster = bShard ? ValidateShardCluster ( tStmt, *AsShard ( &tDistr ) )
		: ValidateClusterStatement ( tStmt.m_sIndex, tDistr.m_sCluster, tStmt.m_sCluster, IsHttpStmt ( tStmt ) );
	if ( !bValidCluster )
	{
		tOut.Error ( TlsMsg::szError() );
		return;
	}

	if ( bShard && HasActiveShardBulkLoad ( tStmt.m_sIndex ) )
	{
		tOut.ErrorEx ( "table '%s' is locked", tStmt.m_sIndex.cstr() );
		return;
	}

	VecRefPtrsAgentConn_t dAgents;
	if ( bShard )
		GetOneReplicaPerAgent ( tDistr, dAgents );
	else
		tDistr.GetAllHosts ( dAgents );

	SearchFailuresLog_c dFailures;
	CSphString sAgentWarning;
	int iAgentWarnings = 0;
	ForwardMaintenance ( tStmt, sQuery, dAgents, bShard, fnLocal, tDistr.m_dLocal, iAgentWarnings, sAgentWarning, dFailures );

	const int iWarnings = dWarnings.GetLength() + iAgentWarnings;
	if ( !sAgentWarning.IsEmpty() )
		dWarnings.Add ( sAgentWarning );

	SendDistributedResult ( tOut, dFailures, iWarnings );
}

void FlushRamchunkDistributed ( RowBuffer_i & tOut, const SqlStmt_t & tStmt, Str_t sQuery, const DistributedIndex_t & tDistr, const LocalTableAction_fn & fnLocal )
{
	// flush is not replicated, so every mirror has to do it
	VecRefPtrsAgentConn_t dAgents;
	tDistr.GetAllHosts ( dAgents );

	SearchFailuresLog_c dFailures;
	CSphString sWarning;
	int iWarnings = 0;
	ForwardMaintenance ( tStmt, sQuery, dAgents, false, fnLocal, tDistr.m_dLocal, iWarnings, sWarning, dFailures );
	SendDistributedResult ( tOut, dFailures );
}
