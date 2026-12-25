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
#include "table_rows.h"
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
	explicit ChatSelect_c ( const CSphString & sTable );

	CSphQuery & Query() { return m_tHandler.m_dQueries[0]; }
	const AggrResult_t & Result() const { return m_tHandler.m_dAggrResults[0]; }

	void AddColumn ( const char * szExpr, const char * szAlias );
	bool Run ( CSphString & sError );
	VecTraits_T<CSphMatch> Matches();
	CSphString GetString ( const CSphMatch & tMatch, const char * szColumn ) const;

private:
	SearchHandler_c m_tHandler;
};
