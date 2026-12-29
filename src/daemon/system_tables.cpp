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
// declared to be used in ParseSysVarsAndTables

#include "search_handler.h"
#include "sharding_show.h"
#include "dynamic_idx.h"
#include "searchdsql.h"
#include "debug_cmds.h"
#include "auth/auth.h"
#include "auth/auth_common.h"
#include "information_schema.h"
#include "show_mysql.h"

void HandleShowThreads ( RowBuffer_i & tOut, const SqlStmt_t * pStmt );
void HandleShowSessions ( RowBuffer_i & tOut, const SqlStmt_t * pStmt );
void HandleCmdDescribe ( RowBuffer_i & tOut, SqlStmt_t * pStmt );
void HandleSelectIndexStatus ( RowBuffer_i & tOut, const SqlStmt_t * pStmt );
void HandleSelectFiles ( RowBuffer_i & tOut, const CSphString & sIndex, const CSphString & sFilesFormat );

// process @@system.something
static bool ParseSystem ( TableFeeder_fn & fnFeed, const CSphString & sName, SqlStmt_t * pStmt )
{
	if ( StrEqN ( FROMS (".threads"), sName.cstr() ) ) // select .. from @@system.threads
	{
		fnFeed = [pStmt] ( RowBuffer_i * pBuf ) { HandleShowThreads ( *pBuf, pStmt ); };
		if ( pStmt->m_sThreadFormat.IsEmpty() ) // override format to show all columns by default
			pStmt->m_sThreadFormat = "all";
	} else if ( StrEqN ( FROMS (".tables"), sName.cstr() ) ) // select .. from @@system.tables
		// the feeder has no session, so the tables of the user are listed here
		fnFeed = [pStmt, dTables = GetVisibleTables ( pStmt->m_iIntParam==1 )] ( RowBuffer_i * pBuf ) { SendTables ( *pBuf, pStmt->m_sStringParam, dTables ); };
	else if ( StrEqN ( FROMS (".tasks"), sName.cstr() ) ) // select .. from @@system.tasks
		fnFeed = [] ( RowBuffer_i * pBuf ) { HandleTasks ( *pBuf ); };
	else if ( StrEqN ( FROMS (".sched"), sName.cstr() ) ) // select .. from @@system.sched
		fnFeed = [] ( RowBuffer_i * pBuf ) { HandleSched ( *pBuf ); };
	else if ( StrEqN ( FROMS (".sessions"), sName.cstr() ) ) // select .. from @@system.sched
		fnFeed = [pStmt] ( RowBuffer_i * pBuf ) { HandleShowSessions ( *pBuf, pStmt ); };
	else
		return false;
	return true;
}

// select .. idx.@something
static bool ParseSubkeys ( TableFeeder_fn & fnFeed, const CSphString & sName, SqlStmt_t * pStmt )
{
	if ( StrEqN ( FROMS (".@table"), sName.cstr() ) ) // select .. idx.table
		fnFeed = [pStmt] ( RowBuffer_i * pBuf ) { HandleCmdDescribe ( *pBuf, pStmt ); };
	else if ( StrEqN ( FROMS (".@status"), sName.cstr() ) ) // select .. idx.status
		fnFeed = [pStmt] ( RowBuffer_i * pBuf ) { HandleSelectIndexStatus ( *pBuf, pStmt ); };
	else if ( StrEqN ( FROMS (".@files"), sName.cstr() ) ) // select .. from idx.files
	{
		CSphString sIndex = pStmt->m_sIndex;
		CSphString sFilesFormat = pStmt->m_sThreadFormat;
		fnFeed = [sIndex = std::move ( sIndex ), sFilesFormat = std::move ( sFilesFormat )] ( RowBuffer_i * pBuf ) { HandleSelectFiles ( *pBuf, sIndex, sFilesFormat ); };
	}
	else
		return false;
	return true;
}


bool SearchHandler_c::ParseSysVarsAndTables ()
{
	const CSphString & sName = m_dLocal.First().m_sName;
	const char* szVar = sName.cstr();
	const auto & dSubkeys = m_dNQueries.First().m_dStringSubkeys;
	bool bAuthTbl = ( sName.Begins ( GetPrefixAuth().cstr() ) );
	const char * szEssence = ( bAuthTbl ? "table" : "variable" );

	if ( bAuthTbl )
	{
		cServedIndexRefPtr_c pIndex { MakeDynamicAuthIndex ( sName, m_sError ) };
		if ( !pIndex )
			return false;

		m_dAcquired.AddIndex ( sName, std::move ( pIndex ) );
		return true;
	}

	if ( TableFeeder_fn fnView = GetShardingViewFeeder ( sName ) )
	{
		cServedIndexRefPtr_c pView { MakeDynamicIndex ( std::move ( fnView ) ) };
		m_dAcquired.AddIndex ( sName, std::move ( pView ) );
		return true;
	}

	bool bValid = false;
	AT_SCOPE_EXIT ([&,this] {
		if ( bValid )
			return;
		m_sError << "No such " << szEssence << " " << szVar;
		dSubkeys.for_each ( [this] ( const auto & s ) { m_sError << s; } );
	});

	if ( dSubkeys.IsEmpty() )
		return false;

	const char * szFirst = dSubkeys.First().cstr();
	const char * szLast = dSubkeys.Last().cstr();
	bool bSchema = StrEqN ( FROMS ( ".@table" ), szLast );
	TableFeeder_fn fnFeed;
	if ( StrEqN ( FROMS ("@@system"), szVar ) )
		bValid = ParseSystem ( fnFeed, szFirst, m_pStmt );

	if ( !bValid && IsMysqlUser ( sName, dSubkeys ) )
	{
		ParseMysqlUser ( fnFeed, m_dNQueries.First() );
		bValid = true;
	}

	if ( !bValid )
	{
		if ( !IsInformationSchema ( sName ) )
			return false;

		szEssence = "table";
		bValid = ParseInformationSchema ( fnFeed, dSubkeys.First(), m_dNQueries.First() );
	}

	if ( !bValid )
		return false;

	cServedIndexRefPtr_c pIndex;
	if ( bSchema )
	{
		m_dLocal.First().m_sName.SetSprintf ( "%s%s%s", szVar, szFirst, szLast );
		pIndex = MakeDynamicIndexSchema ( std::move ( fnFeed ) );
	} else
	{
		m_dLocal.First().m_sName.SetSprintf ( "%s%s", szVar, szFirst );
		pIndex = MakeDynamicIndex ( std::move ( fnFeed ) );
	}
	m_dAcquired.AddIndex ( m_dLocal.First().m_sName, std::move ( pIndex ) );
	return true;
}


bool SearchHandler_c::ParseIdxSubkeys ()
{
	// a table which has only remote parts, or a name without a letter
	if ( m_dLocal.IsEmpty() )
	{
		m_sError << "no enabled tables to search";
		return false;
	}

	// the answer is about the table as a whole, so its first part stands for all of them
	m_dLocal.Resize ( 1 );

	const char* szVar = m_dLocal.First().m_sName.cstr();
	const auto & dSubkeys = m_dNQueries.First().m_dStringSubkeys;

	assert ( !dSubkeys.IsEmpty () );
	const char * szFirst = dSubkeys.First().cstr();
	const char * szLast = dSubkeys.Last().cstr();

	bool bSchema = dSubkeys.GetLength() > 1 && StrEqN (FROMS ( ".@table" ), szLast);
	TableFeeder_fn fnFeed;
	if ( !ParseSubkeys ( fnFeed, dSubkeys.First(), m_pStmt ) )
	{
		m_sError << "No such table " << szVar;
		dSubkeys.for_each ( [this] ( const auto & s ) { m_sError << s; } );
		return false;
	}

	cServedIndexRefPtr_c pIndex;
	if ( bSchema )
	{
		m_dLocal.First().m_sName.SetSprintf ( "%s%s%s", szVar, szFirst, szLast );
		pIndex = MakeDynamicIndexSchema ( std::move ( fnFeed ) );
	} else
	{
		m_dLocal.First().m_sName.SetSprintf ( "%s%s", szVar, szFirst );
		pIndex = MakeDynamicIndex ( std::move ( fnFeed ) );
	}

	m_dAcquired.AddIndex ( m_dLocal.First().m_sName, std::move ( pIndex ) );
	return true;
}
