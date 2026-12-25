//
// Copyright (c) 2017-2026, Manticore Software LTD (https://manticoresearch.com)
// All rights reserved
//
// This program is free software; you can redistribute it and/or modify
// it under the terms of the GNU General Public License. You should have
// received a copy of the GPL license along with this program; if you
// did not, you can find it at http://www.gnu.org
//

// SHOW statements that MySQL clients send

#pragma once

#include "searchdaemon.h"
#include "searchdsql.h"

struct VisibleTable_t
{
	CSphString	m_sName;
	CSphString	m_sShownName;	// with the cluster prefix, as SHOW TABLES prints it
	IndexType_e	m_eType;
};

/// tables (or system tables) that the session user can read, sorted by name
CSphVector<VisibleTable_t> GetVisibleTables ( bool bSystem );

/// names of the local tables which start with the prefix, without it, sorted
StrVec_t ListNamesByPrefix ( const char * szPrefix );

/// reply to SHOW TABLES with a list from GetVisibleTables(); does not use the session, so may feed a virtual table
void SendTables ( RowBuffer_i & tOut, const CSphString & sLike, const VecTraits_T<VisibleTable_t> & dTables );

/// rows of SHOW FIELDS for a table; false if it has no columns of its own
bool DescribeTableColumns ( VectorLike & dOut, const CSphString & sTable );

void HandleShowVersion ( RowBuffer_i & tOut );
void HandleShowEngines ( RowBuffer_i & tOut );
void HandleShowCharset ( RowBuffer_i & tOut, const SqlStmt_t & tStmt );
void HandleShowFullTables ( RowBuffer_i & tOut, const SqlStmt_t & tStmt );
void HandleShowOpenTables ( RowBuffer_i & tOut, const SqlStmt_t & tStmt );
void HandleShowTableStatus ( RowBuffer_i & tOut, const SqlStmt_t & tStmt );

/// send rows of SHOW FIELDS in the shape of SHOW FULL COLUMNS, those which pass the WHERE
bool SendFullColumns ( RowBuffer_i & tOut, const VectorLike & dFields, const SqlStmt_t & tStmt, CSphString & sError );

/// apply the WHERE of a SHOW statement to the rows of a reply; szShow names the statement in the error
bool FilterShowRows ( VectorLike & dRows, const SqlStmt_t & tStmt, const char * szShow, CSphString & sError );

/// WHERE of a SHOW statement: check the columns it names, then test each row (values in the order of the columns)
bool CheckShowWhere ( const SqlStmt_t & tStmt, const VecTraits_T<CSphString> & dColumns, const char * szShow, CSphString & sError );
bool MatchShowRow ( const SqlStmt_t & tStmt, const VecTraits_T<CSphString> & dColumns, const VecTraits_T<CSphString> & dRow );
StrVec_t ShowColumns ( std::initializer_list<const char *> dNames );

/// keep the tables which pass the WHERE of SHOW TABLES
bool FilterShowTables ( CSphVector<VisibleTable_t> & dTables, const SqlStmt_t & tStmt, CSphString & sError );

void HandleShowCharacterSet ( RowBuffer_i & tOut, const SqlStmt_t & tStmt );
void HandleShowCollation ( RowBuffer_i & tOut, const SqlStmt_t & tStmt );
