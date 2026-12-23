//
// Copyright (c) 2026, Manticore Software LTD (https://manticoresearch.com)
// All rights reserved
//
// This program is free software; you can redistribute it and/or modify
// it under the terms of the GNU General Public License. You should have
// received a copy of the GPL license along with this program; if you
// did not, you can find it at http://www.gnu.org
//

#pragma once

#include "searchdsql.h"
#include "searchdaemon.h"

struct AutocompleteArgs_t
{
	CSphString		m_sQuery;
	CSphString		m_sTable;
	int				m_iFuzziness = 2;
	int				m_iExpansionLen = 10;
	bool			m_bPrepend = true;
	bool			m_bAppend = true;
	FuzzySettings_t	m_tFuzzy;	///< layouts, preserve and force_bigrams
};

/// parse the body of POST /autocomplete
bool ParseAutocompleteJson ( Str_t sBody, AutocompleteArgs_t & tArgs, CSphString & sError );

/// phrases of the table which complete the typed one, the most relevant first
bool Autocomplete ( const AutocompleteArgs_t & tArgs, StrVec_t & dRes, CSphString & sError );

void SendAutocompleteResult ( const StrVec_t & dRes, RowBuffer_i & tOut );
CSphString AutocompleteResultToJson ( const StrVec_t & dRes );

void HandleMysqlCallAutocomplete ( RowBuffer_i & tOut, const SqlStmt_t & tStmt );
