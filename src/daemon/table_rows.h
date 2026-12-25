//
// Copyright (c) 2026, Manticore Software LTD (https://manticoresearch.com)
// All rights reserved
//
// This program is free software; you can redistribute it and/or modify
// it under the terms of the GNU General Public License. You should have
// received a copy of the GPL license along with this program; if you
// did not, you can find it at http://www.gnu.org/
//

#pragma once

#include "client_session.h"
#include "client_task_info.h"
#include "searchdsql.h"
#include "sphinxjson.h"

#include <atomic>
#include <functional>

/// reading rows of local tables from inside the daemon, and turning their values back into insert values

// statement handlers work within a client session
class DaemonSession_c
{
public:
	explicit DaemonSession_c ( const std::atomic<bool> * pStop=nullptr )
	{
		m_tInfo->SetClientSession ( m_pSession.get() );
		m_tInfo->m_pStopLockWait = pStop;
	}
	~DaemonSession_c()	{ m_tInfo->SetClientSession ( nullptr ); }

private:
	std::unique_ptr<ClientSession_c>	m_pSession = std::make_unique<ClientSession_c>();
	ScopedInfo_T<ClientTaskInfo_t>		m_tInfo { new ClientTaskInfo_t };
};

/// a found row, read by the names of its columns; a column which is not there gives an empty value
struct TableRow_t
{
	const ISphSchema &	m_tSchema;
	const CSphMatch &	m_tMatch;

	CSphString	GetStr ( const char * szName ) const;
	int64_t		GetInt ( const char * szName ) const;
	CSphString	GetJsonText ( const char * szName ) const;
	JsonObj_c	GetJson ( const char * szName ) const { return JsonObj_c ( GetJsonText ( szName ).scstr() ); }
};

/// 'select *' of the first iLimit rows of the table
CSphQuery AllRowsQuery ( const CSphString & sTable, int iLimit );

/// calls fnRead with the found rows, if there are any
bool SelectRows ( const CSphQuery & tQuery, const std::function<bool ( const AggrResult_t &, const VecTraits_T<CSphMatch> & )> & fnRead, CSphString & sError );

CSphFilterSettings MakeDocIdFilter ( DocID_t tDocId, bool bExclude );

/// whether "id" in the result of a query is something the query computes, and not the document id
enum class Docid_e { STORED, COMPUTED };
Docid_e GetDocidKind ( const CSphQuery & tQuery );

/// the value of a match as the SQL parser would pass it to the insert, for the types which a table stores;
/// false, with tValue untouched, for any other type
bool SetStoredValue ( SqlInsert_t & tValue, const CSphMatch & tMatch, const CSphColumnInfo & tColumn, Docid_e eDocid, bool bExactDoubles );
