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


#include "sphinxql_second.h"
#include "sphinxint.h"

struct BlobLocator_t
{
	int m_iStart;
	int m_iLen;
};


// what the lexer reads as an unquoted value: nothing, or what follows '=' of an option, or '(' and ',' of CALL CHAT
enum class ChatValues_e { NONE, OPTIONS, ARGUMENTS };

class SqlSecondParser_c : public SqlParserTraits_c
{
public:
	SqlSecondParser_c ( CSphVector<SqlStmt_t>& dStmt, const char* szQuery, CSphString* pError)
		: SqlParserTraits_c ( dStmt, szQuery, pError )
	{
		if ( m_dStmt.IsEmpty() )
			PushQuery();
		else
			m_pStmt = &m_dStmt.Last();
		m_sErrorHeader = "P02:";
	}

	CSphString StrFromBlob ( BlobLocator_t tStr ) const
	{
		CSphString sResult;
		sResult.SetBinary(m_pBuf+tStr.m_iStart, tStr.m_iLen);
		return sResult;
	}

	void SetStatement ( const SqlNode_t & tName, SqlSet_e eSet );
	void SetStatement ( const SqlNode_t & tName, SqlSet_e eSet, int iValuesIdx );
	bool SetPurge ( const SqlNode_t & tTarget, const SqlNode_t & tTable, CSphString & sError );
	bool SetBackupOption ( const SqlNode_t & tName, const SqlNode_t & tValue, CSphString & sError );
	void AddChatOption ( const SqlNode_t & tName, const SqlNode_t * pValue );
	void AddChatArgument ( const SqlNode_t * pValue );
	void StartChatCall();
	void FinishChatCall();

	ChatValues_e m_eChatValues = ChatValues_e::NONE;

private:
	bool m_bEmptyChatArgument = false;

	bool IsQuoted ( const SqlNode_t & tValue ) const { return m_pBuf[tValue.m_iStart]=='\'' || m_pBuf[tValue.m_iStart]=='"'; }
	CSphString ToChatValue ( const SqlNode_t & tValue ) const;
};

CSphString SqlSecondParser_c::ToChatValue ( const SqlNode_t & tValue ) const
{
	CSphString sValue;
	ToString ( sValue, tValue );
	if ( !IsQuoted ( tValue ) )
		return sValue;

	// a doubled quote stands for one, the same as an escaped quote
	char * szValue = const_cast<char *> ( sValue.cstr() );
	const int iLen = tValue.m_iEnd - tValue.m_iStart;
	for ( int i=1; i<iLen-1; ++i )
	{
		if ( szValue[i]==szValue[0] )
			szValue[i] = '\\';
		if ( szValue[i]=='\\' )
			++i;
	}
	return SqlUnescape ( szValue, iLen );
}

void SqlSecondParser_c::AddChatOption ( const SqlNode_t & tName, const SqlNode_t * pValue )
{
	CSphString & sName = m_pStmt->m_dCallOptNames.Add();
	ToString ( sName, tName );
	sName.ToLower();
	m_pStmt->m_dCallStrings.Add() = pValue ? ToChatValue ( *pValue ) : CSphString ( "" );

	// the key is taken out of the query text, so that no log, thread list or crash dump gets it
	if ( pValue && sName=="api_key" )
	{
		const int iQuote = IsQuoted ( *pValue ) ? 1 : 0;
		memset ( const_cast<char *> ( m_pBuf ) + pValue->m_iStart + iQuote, '*', pValue->m_iEnd - pValue->m_iStart - 2*iQuote );
	}
}

void SqlSecondParser_c::AddChatArgument ( const SqlNode_t * pValue )
{
	SqlInsert_t & tValue = m_pStmt->m_dInsertValues.Add();
	tValue.m_iType = SqlInsert_t::QUOTED_STRING;
	tValue.m_sVal = pValue ? ToChatValue ( *pValue ) : CSphString ( "" );
	m_bEmptyChatArgument = !pValue;
}

// the main parser may have taken some arguments before it gave up, so they are read again from the first
void SqlSecondParser_c::StartChatCall()
{
	m_eChatValues = ChatValues_e::ARGUMENTS;
	m_pStmt->m_dInsertValues.Reset();
	m_pStmt->m_dCallOptNames.Reset();
	m_pStmt->m_dCallOptValues.Reset();
}

void SqlSecondParser_c::FinishChatCall()
{
	// nothing between the last comma and the bracket is not an argument
	if ( m_bEmptyChatArgument )
		m_pStmt->m_dInsertValues.Pop();

	m_pStmt->m_eStmt = STMT_CALL;
	m_pStmt->m_sCallProc = "CHAT";
}

void SqlSecondParser_c::SetStatement ( const SqlNode_t& tName, SqlSet_e eSet )
{
	m_pStmt->m_eStmt = STMT_SET;
	m_pStmt->m_eSet = eSet;
	ToString ( m_pStmt->m_sSetName, tName );
}


void SqlSecondParser_c::SetStatement ( const SqlNode_t & tName, SqlSet_e eSet, int iValuesIdx )
{
	SetStatement ( tName, eSet );
	
	auto & dSV = m_pStmt->m_dSetValues;
	const auto& dValues = GetMvaVec ( iValuesIdx );
	dSV.Resize ( dValues.GetLength() );
	ARRAY_FOREACH ( i, dValues )
		dSV[i] = dValues[i].m_iValue;
}


bool SqlSecondParser_c::SetPurge ( const SqlNode_t & tTarget, const SqlNode_t & tTable, CSphString & sError )
{
	CSphString sTarget;
	ToString ( sTarget, tTarget );
	CSphString sNormalized = sTarget;
	sNormalized.ToLower();
	if ( sNormalized!="bulk_import" )
	{
		sError.SetSprintf ( "unsupported PURGE target '%s'", sTarget.cstr() );
		return false;
	}

	m_pStmt->m_eStmt = STMT_PURGE;
	m_pStmt->m_ePurgeTarget = PurgeTarget_e::INDEXER_RT_BULK;
	m_pStmt->m_iIntParam = 0;
	SetIndex ( tTable );
	SetDefaultTableForOptions();
	return true;
}

bool SqlSecondParser_c::SetBackupOption ( const SqlNode_t & tName, const SqlNode_t & tValue, CSphString & sError )
{
	CSphString sName, sValue;
	ToString ( sName, tName ).ToLower();
	ToString ( sValue, tValue ).ToLower();

	bool * pOption = nullptr;
	if ( sName=="async" )
		pOption = &m_pStmt->m_bBackupAsync;
	else if ( sName=="compress" )
		pOption = &m_pStmt->m_bBackupCompress;

	const bool bOn = sValue=="1" || sValue=="true" || sValue=="yes" || sValue=="on";
	const bool bOff = sValue=="0" || sValue=="false" || sValue=="no" || sValue=="off";
	if ( !pOption || ( !bOn && !bOff ) )
	{
		sError.SetSprintf ( "unsupported BACKUP option '%s=%s'", sName.cstr(), sValue.cstr() );
		return false;
	}

	*pOption = bOn;
	return true;
}

using YYSTYPE = SqlNode_t;
static_assert ( IS_TRIVIALLY_COPYABLE ( SqlNode_t ), "YYSTYPE must be trivial for resizable parser stack" );
# define YYSTYPE_IS_TRIVIAL 1
# define YYSTYPE_IS_DECLARED 1

// unused parameter, simply to avoid type clash between all my yylex() functions
#define YY_DECL inline int flex_secondparser ( YYSTYPE* lvalp, void* yyscanner, SqlSecondParser_c* pParser )

#include "flexsphinxql_second.c"

static void yyerror ( SqlParserTraits_c* pParser, const char* szMessage )
{
	// flex put a zero at last token boundary; make it undo that
	yy5lex_unhold ( pParser->m_pScanner );

	pParser->ProcessParsingError ( szMessage );
}

#ifndef NDEBUG
// using a proxy to be possible to debug inside yylex
inline int yylex ( YYSTYPE * lvalp, SqlSecondParser_c * pParser )
{
	int res = flex_secondparser ( lvalp, pParser->m_pScanner, pParser );
	return res;
}
#else
inline int yylex ( YYSTYPE * lvalp, SqlSecondParser_c * pParser )
{
	return flex_secondparser ( lvalp, pParser->m_pScanner, pParser );
}
#endif

#include "bissphinxql_second.c"

ParseResult_e ParseSecond ( Str_t sQuery, CSphVector<SqlStmt_t>& dStmt, CSphString& sError )
{
	assert ( IsFilled ( sQuery ) );
	SqlSecondParser_c tParser ( dStmt, sQuery.first, &sError );
	tParser.m_pBuf = sQuery.first;

	char * sEnd = const_cast<char *>( sQuery.first+sQuery.second );
	sEnd[0] = 0; // prepare for yy_scan_buffer
	sEnd[1] = 0; // this is ok because string allocates a small gap

	yy5lex_init ( &tParser.m_pScanner );
	YY_BUFFER_STATE tLexerBuffer = yy5_scan_buffer ( const_cast<char *>( sQuery.first ), sQuery.second+2, tParser.m_pScanner );
	if ( !tLexerBuffer )
	{
		sError = "internal error: yy5_scan_buffer() failed";
		return ParseResult_e::PARSE_ERROR;
	}

	int iRes = yyparse ( &tParser );

	yy5_delete_buffer ( tLexerBuffer, tParser.m_pScanner );
	yy5lex_destroy ( tParser.m_pScanner );

	return ( iRes || dStmt.IsEmpty() ) ? ParseResult_e::PARSE_ERROR : ParseResult_e::PARSE_OK;
}
