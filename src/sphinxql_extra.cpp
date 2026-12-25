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


#include "sphinxql_extra.h"

struct BlobLocator_t
{
	int m_iStart;
	int m_iLen;
};


class SqlExtraParser_c : public SqlParserTraits_c
{
public:
	SqlExtraParser_c ( CSphVector<SqlStmt_t>& dStmt, const char* szQuery, CSphString* pError)
		: SqlParserTraits_c ( dStmt, szQuery, pError )
	{
		if ( m_dStmt.IsEmpty() )
			PushQuery();
		else
			m_pStmt = &m_dStmt.Last();
		m_sErrorHeader = "P05:";
	}

	bool m_bGotToken = false;
	bool m_bGotComment = false;

	CSphString StrFromNode ( const SqlNode_t & tNode ) const
	{
		return GetString ( tNode );
	}

	void AddShowValue ( CSphString sValue )
	{
		m_dShowValues.Add ( std::move ( sValue ) );
	}

	void NextShowOr()
	{
		m_bShowOr = true;
	}

	void AddShowCondition ( const SqlNode_t & tColumn, ShowOp_e eOp )
	{
		ShowCondition_t & tCondition = m_pStmt->m_dShowWhere.Add();
		ToString ( tCondition.m_sColumn, tColumn ).Unquote();
		tCondition.m_eOp = eOp;
		tCondition.m_bOr = std::exchange ( m_bShowOr, false );
		tCondition.m_dValues.SwapData ( m_dShowValues );
		m_dShowValues.Reset();
	}

private:
	StrVec_t	m_dShowValues;
	bool		m_bShowOr = false;

public:
	CSphString StrFromBlob ( BlobLocator_t tStr ) const
	{
		CSphString sResult;
		sResult.SetBinary(m_pBuf+tStr.m_iStart, tStr.m_iLen);
		return sResult;
	}

	bool IsDb ( const SqlNode_t & tNode, const char * szDb ) const
	{
		return strcasecmp ( GetString ( tNode ).cstr(), szDb )==0;
	}

	void SetStatement ()
	{
		m_pStmt->m_eStmt = STMT_SET;
		m_pStmt->m_eSet = SET_EXTRA;
	}

	inline void SetGlobalScope()
	{
		m_pStmt->m_iIntParam = 0;
	}

	inline void SetSessionScope()
	{
		m_pStmt->m_iIntParam = 1;
	}

	void AddIntval ( CSphVector<SqlInsert_t>& dVec, const SqlNode_t& tNode )
	{
		SqlInsert_t& tIns = dVec.Add();
		tIns.CopyValueInt ( tNode );
		tIns.m_iType = m_pStmt->m_iIntParam; // 0 or 1 - global or session int
	}

	void AddStrval ( CSphVector<SqlInsert_t>& dVec, const SqlNode_t& tNode )
	{
		SqlInsert_t& tIns = dVec.Add();
		ToString ( tIns.m_sVal, tNode ).Unquote();
		tIns.m_iType = 2 + m_pStmt->m_iIntParam; // 2 or 3 - global or session string
	}

	void AddSetName ( StrVec_t& dVec, const SqlNode_t& tNode )
	{
		auto& sIns = dVec.Add();
		ToString ( sIns, tNode ).Unquote();
	}

	void LockStatement()
	{
		m_pStmt->m_eStmt = STMT_LOCK_TABLES;
	}

	void ShowShardingStatus ( const SqlNode_t & tTable )
	{
		m_pStmt->m_eStmt = STMT_SHOW_SHARDING_STATUS;
		CSphString sName;
		ToString ( sName, tTable );
		const char * szColon = strchr ( sName.cstr(), ':' );
		if ( szColon )
		{
			int iCluster = int ( szColon - sName.cstr() );
			m_pStmt->m_sCluster = sName.SubString ( 0, iCluster );
			m_pStmt->m_sIndex = sName.SubString ( iCluster+1, sName.Length()-iCluster-1 );
		} else
			m_pStmt->m_sIndex = sName;

		// table names are stored in lower case, cluster names as they are written
		m_pStmt->m_sIndex.ToLower();
	}

	void UnlockStatement()
	{
		m_pStmt->m_eStmt = STMT_UNLOCK_TABLES;
	}

	void LockType (bool bWrite)
	{
		m_pStmt->m_iIntParam = bWrite?100:0;
	}
};

using YYSTYPE = SqlNode_t;
static_assert ( IS_TRIVIALLY_COPYABLE ( SqlNode_t ), "YYSTYPE must be trivial for resizable parser stack" );
# define YYSTYPE_IS_TRIVIAL 1
# define YYSTYPE_IS_DECLARED 1

// unused parameter, simply to avoid type clash between all my yylex() functions
#define YY_DECL inline int flex_extraparser ( YYSTYPE* lvalp, void* yyscanner, SqlExtraParser_c* pParser )

#include "flexsphinxql_extra.c"

static void yyerror ( SqlParserTraits_c* pParser, const char* szMessage )
{
	// flex put a zero at last token boundary; make it undo that
	yy6lex_unhold ( pParser->m_pScanner );

	pParser->ProcessParsingError ( szMessage );
}

inline int yylex ( YYSTYPE * lvalp, SqlExtraParser_c * pParser )
{
	int res = flex_extraparser ( lvalp, pParser->m_pScanner, pParser );
	pParser->m_bGotToken |= res!=0;
	return res;
}

#include "bissphinxql_extra.c"

ParseResult_e ParseExtra ( Str_t sQuery, CSphVector<SqlStmt_t>& dStmt, CSphString& sError )
{
	assert ( IsFilled ( sQuery ) );
	SqlExtraParser_c tParser ( dStmt, sQuery.first, &sError );
	tParser.m_pBuf = sQuery.first;

	char * sEnd = const_cast<char *>( sQuery.first+sQuery.second );
	sEnd[0] = 0; // prepare for yy_scan_buffer
	sEnd[1] = 0; // this is ok because string allocates a small gap

	yy6lex_init ( &tParser.m_pScanner );
	YY_BUFFER_STATE tLexerBuffer = yy6_scan_buffer ( const_cast<char *>( sQuery.first ), sQuery.second+2, tParser.m_pScanner );
	if ( !tLexerBuffer )
	{
		sError = "internal error: yy6_scan_buffer() failed";
		return ParseResult_e::PARSE_ERROR;
	}

	int iRes = yyparse ( &tParser );

	yy6_delete_buffer ( tLexerBuffer, tParser.m_pScanner );
	yy6lex_destroy ( tParser.m_pScanner );

	// special case - processing single comment directive
	if ( tParser.m_bGotComment && !tParser.m_bGotToken )
	{
		tParser.DefaultOk();
		iRes = 0;
	}

	return ( iRes || dStmt.IsEmpty() ) ? ParseResult_e::PARSE_ERROR : ParseResult_e::PARSE_OK;
}
