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
#include "searchdsql.h"
#include "auth/auth_perms.h"
#include "search_handler.h"
#include "client_session.h"
#include "coroutine.h"
#include "sphinxint.h"
#include "sphinxjsonquery.h"
#include "sphinxquery/xqparser.h"
#include <initializer_list>

/// the system tables of chat models: their names, and reading and writing them from inside the daemon

inline constexpr const char * CHAT_HISTORY_TABLE_PREFIX = "system.chat_history_";

// serializes creation, listing and removal of the system tables
extern Threads::Coro::Mutex_c g_tChatTablesLock;

void AddInsertRow ( SqlStmt_t & tInsert, std::initializer_list<CSphString> dValues );
void AddIntValue ( SqlStmt_t & tInsert, int iValue, int64_t iNumber );
/// a warning of the insert is an error, too
bool InsertRows ( const SqlStmt_t & tInsert, CSphString & sError );

struct ChatColumn_t
{
	const char * m_szName;
	ESphAttr m_eType;		///< SPH_ATTR_NONE is a stored text field
};

bool CreateChatTable ( const CSphString & sTable, std::initializer_list<ChatColumn_t> dColumns, CSphString & sError );
bool CreateHistoryTable ( const CSphString & sModel, CSphString & sError );

// one internal select over a local table
class ChatSelect_c : public ISphNoncopyable
{
public:
	explicit ChatSelect_c ( const CSphString & sTable )
		: m_tHandler ( 1, sphCreatePlainQueryParser(), QUERY_SQL, true )
	{
		CSphQuery & tQuery = Query();
		SetQueryDefaultsExt2 ( tQuery ); // as SQL does; without it ORDER BY is ignored
		tQuery.m_sIndexes = sTable;
		tQuery.m_eCollation = session::GetCollation();
		tQuery.m_uDebugFlags |= QUERY_DEBUG_NO_LOG;
	}

	CSphQuery & Query() { return m_tHandler.m_dQueries[0]; }

	void AddColumn ( const char * szExpr, const char * szAlias )
	{
		CSphQuery & tQuery = Query();
		CSphQueryItem & tItem = tQuery.m_dItems.Add();
		tItem.m_sExpr = szExpr;
		tItem.m_sAlias = szAlias;
		StringBuilder_c sSelect ( ", " );
		for ( const CSphQueryItem & tColumn : tQuery.m_dItems )
		{
			if ( tColumn.m_sExpr==tColumn.m_sAlias )
				sSelect << tColumn.m_sExpr.cstr();
			else
				sSelect << SphSprintf ( "%s as %s", tColumn.m_sExpr.cstr(), tColumn.m_sAlias.cstr() ).cstr();
		}
		sSelect.MoveTo ( tQuery.m_sSelect );
	}

	bool Run ( CSphString & sError )
	{
		m_tHandler.RunQueries();
		const AggrResult_t & tResult = Result();
		if ( tResult.m_iSuccesses )
			return true;

		sError = tResult.m_sError;
		return false;
	}

	const AggrResult_t & Result() const { return m_tHandler.m_dAggrResults[0]; }

	VecTraits_T<CSphMatch> Matches()
	{
		AggrResult_t & tResult = m_tHandler.m_dAggrResults[0];
		if ( tResult.IsEmpty() )
			return {};

		return tResult.m_dResults.First().m_dMatches.Slice ( tResult.m_iOffset, tResult.m_iCount );
	}

	int64_t GetInt ( const CSphMatch & tMatch, const char * szColumn ) const
	{
		const CSphColumnInfo * pColumn = Result().m_tSchema.GetAttr ( szColumn );
		return pColumn ? (int64_t)tMatch.GetAttr ( pColumn->m_tLocator ) : 0;
	}

	CSphString GetString ( const CSphMatch & tMatch, const char * szColumn ) const
	{
		CSphString sValue;
		const CSphColumnInfo * pColumn = Result().m_tSchema.GetAttr ( szColumn );
		if ( !pColumn || ( pColumn->m_eAttrType!=SPH_ATTR_STRINGPTR && pColumn->m_eAttrType!=SPH_ATTR_JSON_PTR ) )
			return sValue;

		const ByteBlob_t dBlob = sphUnpackPtrAttr ( (const BYTE *)tMatch.GetAttr ( pColumn->m_tLocator ) );
		if ( pColumn->m_eAttrType==SPH_ATTR_STRINGPTR )
			sValue.SetBinary ( (const char *)dBlob.first, dBlob.second );
		else if ( dBlob.second )
		{
			JsonEscapedBuilder sJson;
			sphJsonFormat ( sJson, dBlob.first );
			sJson.MoveTo ( sValue );
		}
		return sValue;
	}

private:
	SearchHandler_c m_tHandler;
};
