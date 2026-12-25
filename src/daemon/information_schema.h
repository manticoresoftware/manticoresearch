//
// Copyright (c) 2017-2026, Manticore Software LTD (https://manticoresearch.com)
// All rights reserved
//
// This program is free software; you can redistribute it and/or modify
// it under the terms of the GNU General Public License. You should have
// received a copy of the GPL license along with this program; if you
// did not, you can find it at http://www.gnu.org
//

// virtual tables of the information_schema database, as MySQL tools know them

#pragma once

#include "searchdsql.h"
#include "searchdaemon.h"
#include "dynamic_idx.h"

// the whole name: an ordinary table may start with it
inline bool IsInformationSchema ( const CSphString & sName )
{
	return strcasecmp ( sName.scstr(), "information_schema" )==0;
}

// MySQL clients read its accounts; the reply is empty, the users of the daemon are never shown
inline bool IsMysqlUser ( const CSphString & sName, const StrVec_t & dSubkeys )
{
	return strcasecmp ( sName.scstr(), "mysql" )==0 && dSubkeys.GetLength()==1 && strcasecmp ( dSubkeys.First().cstr(), ".user" )==0;
}

// whether "name.subkey" is a table which only MySQL has
inline bool IsMysqlSchema ( const CSphString & sName, const StrVec_t & dSubkeys )
{
	return ( IsInformationSchema ( sName ) && !dSubkeys.IsEmpty() ) || IsMysqlUser ( sName, dSubkeys );
}

void ParseMysqlUser ( TableFeeder_fn & fnFeed, CSphQuery & tQuery );

/// feeder of information_schema.<name> (name starts with '.'); prepares the query for it.
/// Returns false if there is no such table.
bool ParseInformationSchema ( TableFeeder_fn & fnFeed, const CSphString & sName, CSphQuery & tQuery );

/// SHOW TABLES FROM information_schema
void HandleShowSchemaTables ( RowBuffer_i & tOut, const SqlStmt_t & tStmt );
