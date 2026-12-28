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

#include "chat_tables.h"

/// retrieval of the documents which answer a question

struct ChatVectorField_t
{
	CSphString	m_sName;
	StrVec_t	m_dSources;	///< columns the vector is built from
	StrVec_t	m_dVectors;	///< all vector columns, which are not sent back
};

bool GetVectorField ( const CSphString & sTable, const CSphString & sRequested, ChatVectorField_t & tField, CSphString & sError );
bool ExcludeDocuments ( const CSphString & sTable, const CSphString & sField, const CSphString & sExclude, StrVec_t & dExcluded, CSphString & sError );
bool MakeMatchQuery ( const StrVec_t & dTerms, CSphString & sMatch, CSphString & sError );
void SetSearch ( ChatSelect_c & tSelect, const ChatVectorField_t & tField, const CSphString & sQuestion, const CSphString & sMatch, const StrVec_t & dExcluded, int iLimit );
CSphString FormatSources ( ChatSelect_c & tSelect, const StrVec_t & dVectors );
CSphString MakeContext ( ChatSelect_c & tSelect, const StrVec_t & dSources, int iMaxLength );
