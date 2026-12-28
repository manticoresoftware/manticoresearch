//
// Copyright (c) 2017-2026, Manticore Software LTD (https://manticoresearch.com)
// Copyright (c) 2001-2016, Andrew Aksyonoff
// Copyright (c) 2008-2016, Sphinx Technologies Inc
// All rights reserved
//
// This program is free software; you can redistribute it and/or modify
// it under the terms of the GNU General Public License. You should have
// received a copy of the GPL license along with this program; if you
// did not, you can find it at http://www.gnu.org/
//

#include "searchdsql.h"
#include "sphinxint.h"
#include "sphinxjson.h"
#include "attribute.h"
#include "sphinxplugin.h"
#include "searchdaemon.h"
#include "searchdddl.h"
#include "sphinxql_debug.h"
#include "sphinxql_second.h"
#include "sphinxql_extra.h"
#include "searchdha.h"
#include "jieba.h"
#include "sorterscroll.h"
#include "joinsorter.h"
#include "std/base64.h"
#include "facetutils.h"
#include "sphinxfilter.h"
#include "daemon/information_schema.h"

// uncomment to see everything came to parser.
//#define DUMP_INCOMING_QUERIES

extern int g_iAgentQueryTimeoutMs; // global (default). May be override by index-scope values, if one specified

void SqlNode_t::SetValueInt ( int64_t iValue ) noexcept
{
	m_uValue = abs(iValue);
	m_bNegative = iValue<0;
	m_fValue = (float)iValue;
	m_bFloat = false;
}


void SqlNode_t::SetValueInt ( uint64_t uValue, bool bNegative ) noexcept
{
	m_uValue = uValue;
	m_bNegative = bNegative;
	m_fValue = bNegative ? -float(uValue) : float(uValue);
	m_bFloat = false;
}


void SqlNode_t::SetValueFloat ( float fValue ) noexcept
{
	m_fValue = fValue;
	m_uValue = abs((int64_t)fValue);
	m_bNegative = fValue<0;
	m_bFloat = true;
}


int64_t SqlNode_t::GetValueInt() const noexcept
{
	if ( m_bNegative )
	{
		if ( m_uValue > (uint64_t)LLONG_MAX )
			return LLONG_MIN;

		return -int64_t(m_uValue);
	}
	else
	{
		if ( m_uValue > (uint64_t)LLONG_MAX )
			return LLONG_MAX;

		return int64_t(m_uValue);
	}
}


uint64_t SqlNode_t::GetValueUint() const noexcept
{
	assert ( !m_bNegative );
	return m_uValue;
}


void SqlNode_t::CopyValueInt ( const SqlNode_t & tRhs ) noexcept
{
	m_uValue = tRhs.m_uValue;
	m_bNegative = tRhs.m_bNegative;
}

/////////////////////////////////////////////////////////////////////

void SqlInsert_t::SetValueInt ( uint64_t uValue, bool bNegative )
{
	m_uValue = uValue;
	m_bNegative = bNegative;
}


void SqlInsert_t::SetValueInt ( int64_t iValue )
{
	m_uValue = abs(iValue);
	m_bNegative = iValue<0;
}


int64_t SqlInsert_t::GetValueInt() const
{
	if ( m_bNegative )
	{
		if ( m_uValue > (uint64_t)LLONG_MAX )
			return LLONG_MIN;

		return -int64_t(m_uValue);
	}
	else
	{
		if ( m_uValue > (uint64_t)LLONG_MAX )
			return LLONG_MAX;

		return int64_t(m_uValue);
	}
}


uint64_t SqlInsert_t::GetValueUint() const
{
	assert ( !m_bNegative );
	return m_uValue;
}


CSphString SqlInsert_t::IntText() const
{
	return m_bNegative ? SphSprintf ( INT64_FMT, GetValueInt() ) : SphSprintf ( UINT64_FMT, GetValueUint() );
}


void SqlInsert_t::CopyValueInt ( const SqlNode_t & tRhs )
{
	m_uValue = tRhs.m_uValue;
	m_bNegative = tRhs.m_bNegative;
}

/////////////////////////////////////////////////////////////////////

SqlStmt_t::SqlStmt_t()
{
	SetQueryDefaultsExt2 ( m_tQuery );
}

SqlStmt_t::~SqlStmt_t() = default;


bool SqlStmt_t::AddSchemaItem ( const char * psName )
{
	m_dInsertSchema.Add ( psName );
	CSphString & sAttr = m_dInsertSchema.Last();
	sAttr.ToLower();
	int iLen = sAttr.Length();
	if ( iLen>1 && sAttr.cstr()[0] == '`' && sAttr.cstr()[iLen-1]=='`' )
		sAttr = sAttr.SubString ( 1, iLen-2 );

	m_iSchemaSz = m_dInsertSchema.GetLength();
	return true; // stub; check if the given field actually exists in the schema
}

// check if the number of fields which would be inserted is in accordance to the given schema
bool SqlStmt_t::CheckInsertIntegrity()
{
	// cheat: if no schema assigned, assume the size of schema as the size of the first row.
	// (if it is wrong, it will be revealed later)
	if ( !m_iSchemaSz )
		m_iSchemaSz = m_dInsertValues.GetLength();

	m_iRowsAffected++;
	return m_dInsertValues.GetLength()==m_iRowsAffected*m_iSchemaSz;
}

//////////////////////////////////////////////////////////////////////////

SqlParserTraits_c::SqlParserTraits_c ( CSphVector<SqlStmt_t> & dStmt, const char* szQuery, CSphString* pError )
	: m_pBuf ( szQuery )
	, m_pParseError ( pError )
	, m_dStmt ( dStmt )
{}


void SqlParserTraits_c::PushQuery()
{
	assert ( m_dStmt.GetLength() || ( !m_pQuery && !m_pStmt ) );

	// add new
	m_dStmt.Add ();
	m_pStmt = &m_dStmt.Last();
}

Str_t SqlParserTraits_c::GetStrt ( const SqlNode_t& tNode ) const noexcept
{
	if ( tNode.m_iType >= 0 )
		return { m_pBuf + tNode.m_iStart, tNode.m_iEnd - tNode.m_iStart };
	switch ( tNode.m_iType )
	{
	case SPHINXQL_TOK_COUNT: return FROMS ( "@count" );
	case SPHINXQL_TOK_GROUPBY: return FROMS ( "@groupby" );
	case SPHINXQL_TOK_WEIGHT: return FROMS ( "@weight" );
	default: assert ( 0 && "internal error: unknown parser ident code" ); return FROMS ( "@unknown" );
	}
}

CSphString & SqlParserTraits_c::ToString ( CSphString & sRes, const SqlNode_t & tNode ) const noexcept
{
	sRes.SetBinary ( GetStrt ( tNode ) );
	return sRes;
}

CSphString SqlParserTraits_c::GetString ( const SqlNode_t& tNode ) const noexcept
{
	return GetStrt ( tNode );
}

CSphString SqlParserTraits_c::ToStringUnescape ( const SqlNode_t & tNode ) const
{
	assert ( tNode.m_iType>=0 );
	return SqlUnescape ( m_pBuf + tNode.m_iStart, tNode.m_iEnd - tNode.m_iStart );
}

static bool RouteToUser ( const char * szMessage, const char * pLastTokenStart );

static const char * SkipSpacesAndComments ( const char * s, const char * sEnd )
{
	while ( s<sEnd )
	{
		// sphIsSpace() lacks the vertical tab and the form feed
		if ( sphIsSpace ( (BYTE)*s ) || *s=='\v' || *s=='\f' )
			++s;
		else if ( sEnd-s>1 && s[0]=='/' && s[1]=='*' )
		{
			s += 2;
			while ( sEnd-s>1 && ( s[0]!='*' || s[1]!='/' ) )
				++s;
			s = Min ( s+2, sEnd );
		} else
			break;
	}
	return s;
}

// the next word of a statement, after spaces and comments
static Str_t NextWord ( const char *& sFrom, const char * sEnd )
{
	sFrom = SkipSpacesAndComments ( sFrom, sEnd );
	const char * sWord = sFrom;
	while ( sFrom<sEnd && ( sphIsAlphaOnly ( (BYTE)*sFrom ) || *sFrom=='_' ) )
		++sFrom;
	return { sWord, int ( sFrom-sWord ) };
}

// whether the text begins as CREATE, DROP, DESCRIBE, DESC or SHOW CHAT MODEL(S) or CALL CHAT, whether it parses or not
bool IsChatStatement ( Str_t sText )
{
	const char * sFrom = sText.first;
	const char * sEnd = sFrom + sText.second;
	auto fnIs = [] ( Str_t sWord, const char * szKeyword ) { return sWord.second==(int)strlen ( szKeyword ) && !strncasecmp ( sWord.first, szKeyword, sWord.second ); };

	const Str_t sVerb = NextWord ( sFrom, sEnd );
	const bool bCall = fnIs ( sVerb, "CALL" );
	if ( !bCall && !fnIs ( sVerb, "CREATE" ) && !fnIs ( sVerb, "DROP" ) && !fnIs ( sVerb, "DESCRIBE" ) && !fnIs ( sVerb, "DESC" ) && !fnIs ( sVerb, "SHOW" ) )
		return false;

	if ( !fnIs ( NextWord ( sFrom, sEnd ), "CHAT" ) )
		return false;

	if ( bCall )
		return true;

	const Str_t sObject = NextWord ( sFrom, sEnd );
	return fnIs ( sObject, "MODEL" ) || fnIs ( sObject, "MODELS" );
}

Str_t HideKeyedData ( Str_t sData )
{
	constexpr Str_t KEY { FROMS ( "api_key" ) };
	for ( int i=0; i+KEY.second<=sData.second; ++i )
		if ( !strncasecmp ( sData.first+i, KEY.first, KEY.second ) )
			return { FROMS ( "(hidden: names api_key)" ) };

	return sData;
}

Str_t HideApiKeys ( Str_t sText, CSphString & sBuffer )
{
	constexpr Str_t KEY { FROMS ( "api_key" ) };
	const char * szText = sText.first;
	const int iLen = sText.second;
	auto fnSkipSpaces = [szText, iLen] ( int i ) { return int ( SkipSpacesAndComments ( szText+i, szText+iLen ) - szText ); };

	const bool bChat = IsChatStatement ( sText );
	char * szCopy = nullptr;
	for ( int i=0; i+KEY.second<=iLen; ++i )
	{
		if ( strncasecmp ( szText+i, KEY.first, KEY.second ) )
			continue;

		auto fnIsSeparator = [&] ( int iAt ) { return iAt<iLen && ( szText[iAt]=='=' || szText[iAt]==':' ); };
		int iName = i+KEY.second;
		// the closing quote of a quoted name, as in "api_key": value
		if ( iName<iLen && strchr ( "'\"`", szText[iName] ) && fnIsSeparator ( fnSkipSpaces ( iName+1 ) ) )
			++iName;

		int iValue = fnSkipSpaces ( iName );
		if ( fnIsSeparator ( iValue ) )
			iValue = fnSkipSpaces ( iValue+1 );
		else if ( iValue==iName || iValue>=iLen || ( !bChat && szText[iValue]!='\'' && szText[iValue]!='"' ) )
			continue; // without a separator only a quoted value is one, outside of chat statements

		const char cQuote = ( iValue<iLen && ( szText[iValue]=='\'' || szText[iValue]=='"' ) ) ? szText[iValue++] : '\0';
		int iEnd = iValue;
		if ( cQuote )
			// a doubled quote does not end the value
			while ( iEnd<iLen && ( szText[iEnd]!=cQuote || ( iEnd+1<iLen && szText[iEnd+1]==cQuote ) ) )
				iEnd += ( szText[iEnd]=='\\' || szText[iEnd]==cQuote ) ? 2 : 1;
		else
			while ( iEnd<iLen && !strchr ( " \t\r\n,);", szText[iEnd] ) )
				++iEnd;
		iEnd = Min ( iEnd, iLen );

		if ( iEnd>iValue )
		{
			if ( !szCopy )
			{
				sBuffer.SetBinary ( szText, iLen );
				szCopy = const_cast<char *> ( sBuffer.cstr() );
			}
			memset ( szCopy+iValue, '*', iEnd-iValue );
		}
		i = iEnd;
	}

	return szCopy ? Str_t { szCopy, iLen } : sText;
}

void SqlParserTraits_c::ProcessParsingError ( const char* szMessage )
{
	// 'wrong parser' is quite empiric - we fire it when from very beginning parser sees syntax error
	// notice: szMessage here is NOT prefixed with "PXX:"
	const bool bSyntaxError = strncmp ( szMessage, "syntax error", 12 ) == 0;
	if ( bSyntaxError && ( m_pBuf == m_pLastTokenStart || RouteToUser ( szMessage, m_pLastTokenStart ) ) )
		m_bWrongParserSyntaxError = true;
	m_bRefused = !bSyntaxError;

	// the key may start before the place of the error, so the whole query is masked, not only its tail
	CSphString sBuffer;
	const char * szNear = m_pLastTokenStart;
	if ( szNear )
	{
		const Str_t sQuery = HideApiKeys ( FromSz ( m_pBuf ), sBuffer );
		szNear = ( szNear>=m_pBuf && szNear<=m_pBuf+sQuery.second ) ? sQuery.first + ( szNear-m_pBuf ) : HideApiKeys ( FromSz ( szNear ), sBuffer ).first;
	}

	StringBuilder_c sError;
	sError << m_sErrorHeader << ' ' << szMessage << " near '" << ( szNear ? szNear : "(null)" ) << '\'';
	*m_pParseError = sError.cstr();

	// fixup TOK_xxx thingies
	char* s = const_cast<char*> ( m_pParseError->cstr() );
	char* d = s;
	while ( *s )
	{
		if ( strncmp ( s, "TOK_", 4 ) == 0 )
			s += 4;
		else
			*d++ = *s++;
	}
	*d = '\0';
}

bool SqlParserTraits_c::IsWrongSyntaxError() const noexcept
{
	return m_bWrongParserSyntaxError;
}

ParseResult_e SqlParserTraits_c::GetParseResult ( int iRes ) const noexcept
{
	if ( !iRes && !m_dStmt.IsEmpty() )
		return ParseResult_e::PARSE_OK;

	return m_bRefused ? ParseResult_e::PARSE_REFUSED : ParseResult_e::PARSE_ERROR;
}

void SqlParserTraits_c::DefaultOk ( std::initializer_list<const char*> sList )
{
	for ( const char* sElem : sList )
		m_pStmt->m_dInsertSchema.Add ( sElem );
	m_pStmt->m_eStmt = STMT_DUMMY;
}

void SqlParserTraits_c::SetIndex ( const SqlNode_t& tNode ) const
{
	ToString ( m_pStmt->m_sIndex, tNode ).Unquote();
}

void SqlParserTraits_c::SetIndex ( const CSphString& sIndex ) const
{
	m_pStmt->m_sIndex = sIndex;
	m_pStmt->m_sIndex.Unquote();
}

// one more name of a comma-separated list
void SqlParserTraits_c::AddIndex ( const SqlNode_t& tNode ) const
{
	StringBuilder_c sIndexes ( "," );
	if ( !m_pStmt->m_sIndex.IsEmpty() )
		sIndexes << m_pStmt->m_sIndex;
	sIndexes << GetString ( tNode );
	sIndexes.MoveTo ( m_pStmt->m_sIndex );
}

// where the table list is in the query, to forward the statement to agents with their table names
void SqlParserTraits_c::SetListPosition ( const SqlNode_t& tNode ) const
{
	m_pStmt->m_iListStart = tNode.m_iStart;
	m_pStmt->m_iListEnd = tNode.m_iEnd;
}


int SqlParserTraits_c::AddMvaVec () noexcept
{
	m_dMultiValues.Add();
	return m_dMultiValues.GetLength()-1;
}


AttrValueVec_t & SqlParserTraits_c::GetMvaVec ( int iIdx ) const noexcept
{
	return m_dMultiValues[iIdx];
}


int SqlParserTraits_c::AddGroupLensVec () noexcept
{
	m_dGroupLens.Add();
	return m_dGroupLens.GetLength()-1;
}


CSphVector<int> & SqlParserTraits_c::GetGroupLensVec ( int iIdx ) const noexcept
{
	return m_dGroupLens[iIdx];
}


void SqlParserTraits_c::CopyGroupLens ( int iIdx, CSphVector<int> & dOut ) const noexcept
{
	dOut.Reset();
	if ( iIdx<0 )
		return;

	dOut = GetGroupLensVec(iIdx);
}


AttrValues_p SqlParserTraits_c::CloneMvaVecPtr ( int iIdx ) const noexcept
{
	if ( iIdx<0 )
		return nullptr;
	auto pValues = new RefcountedVector_c<AttrValue_t>;
	const auto & dValues = GetMvaVec ( iIdx );
	pValues->Resize ( dValues.GetLength () );
	ARRAY_FOREACH ( i, dValues )
		(*pValues)[i] = dValues[i];
	return AttrValues_p { pValues };
}


void SqlParserTraits_c::SetDefaultTableForOptions()
 {
	assert(m_pStmt);
	m_pQueryForOptions = &m_pStmt->m_tQuery;
}


bool SqlParserTraits_c::SetTableForOptions ( const SqlNode_t & tNode )
{
	assert ( m_pStmt && m_pQuery );
	CSphString sTable;
	ToString ( sTable, tNode );

	StrVec_t dQueryIndexes;
	bool bLeftTable = false;
	ParseIndexList ( m_pQuery->m_sIndexes, dQueryIndexes );
	for ( const auto & i : dQueryIndexes )
		if ( sTable==i )
		{
			bLeftTable = true;
			break;
		}

	if ( bLeftTable )
		m_pQueryForOptions = &m_pStmt->m_tQuery;
	else if ( sTable==m_pQuery->m_sJoinIdx )
		m_pQueryForOptions = &m_pStmt->m_tJoinQueryOptions;
	else
	{
		assert(m_pParseError);
		m_pParseError->SetSprintf ( "Unknown table in OPTION: '%s'", sTable.cstr() );
		return false;
	}

	return true;
}

bool SqlParserTraits_c::NumIsSaturated ( uint64_t uValue, bool bNegative )
{
	const auto uLimit = (uint64_t)LLONG_MAX + ( bNegative ? 1ULL : 0ULL );
	if ( uValue > uLimit )
	{
		assert ( m_pParseError );
		const char * szSign = bNegative ? "-" : "";
		m_pParseError->SetSprintf ( "number %s" UINT64_FMT " is out of range [-9223372036854775808..9223372036854775807]", szSign, uValue );
		return true;
	}
	return false;
}

//////////////////////////////////////////////////////////////////////////

enum class Option_e : BYTE;

class SqlParser_c : public SqlParserTraits_c
{
public:
	ESphCollation	m_eCollation;

	CSphVector<FilterTreeItem_t> m_dFilterTree;
	CSphVector<int>	m_dFiltersPerStmt;
	bool			m_bGotFilterOr = false;

public:
					SqlParser_c ( CSphVector<SqlStmt_t> & dStmt, ESphCollation eCollation, const char* szQuery, CSphString* pError );

	void			PushQuery ();
	void			BeginStatementText ( int iStart );
	int				EndStatementText ( const SqlNode_t & tSemicolon );

	void			AddIndexHint ( SecondaryIndexType_e eType, bool bForce, const SqlNode_t & tValue );
	void			AddItem ( SqlNode_t * pExpr, ESphAggrFunc eFunc=SPH_AGGR_NONE, SqlNode_t * pStart=NULL, SqlNode_t * pEnd=NULL );
	void			AddGroupConcatPlainItem ( SqlNode_t * pExpr, const SqlNode_t & tSeparator, SqlNode_t * pStart, SqlNode_t * pEnd );
	void			BeginGroupConcatOrder ();
	void			AddGroupConcatOrder ( const SqlNode_t & tExpr, bool bDesc );
	void			SetGroupConcatSeparator ( const SqlNode_t & tSeparator );
	bool			AddGroupConcatItem ( SqlNode_t * pExpr, const SqlNode_t & tLimit, SqlNode_t * pStart, SqlNode_t * pEnd );
	void			BeginOrderBy ();
	void			AddOrderByItem ( const SqlNode_t & tExpr );
	bool			AddExtendedAggrItem ( SqlNode_t * pExpr, ESphAggrFunc eFunc, SqlNode_t * pStart, SqlNode_t * pEnd, const CSphVector<CSphNamedVariant> * pOpts );
	bool			AddItem ( const char * pToken, SqlNode_t * pStart=NULL, SqlNode_t * pEnd=NULL );
	void			AddStringItem ( const SqlNode_t & tValue );
	void			SetTableAlias ( const SqlNode_t & tAlias );
	bool			AddCount ();
	void			AliasLastItem ( SqlNode_t * pAlias );
	void			AddInsval ( CSphVector<SqlInsert_t> & dVec, const SqlNode_t & tNode );

	/// called on transition from an outer select to inner select
	void			ResetSelect();

	/// called every time we capture a select list item
	/// (i think there should be a simpler way to track these though)
	void			SetSelect ( SqlNode_t * pStart, SqlNode_t * pEnd=NULL );
	bool			AddSchemaItem ( SqlNode_t * pNode );
	void			AddQuotedSchemaItem ( const SqlNode_t & tNode );
	bool			HasQuotedColumns() const { return m_bQuotedColumns; }
	bool			SetPartialReplace ( const SqlNode_t & tSet );
	void			RejectSet ( const SqlNode_t & tSet );
	bool			SetMatch ( const SqlNode_t & tValue );
	bool			HasMatchClause() const final { return m_bMatchClause || m_bJoinMatchClause; }
	bool			AddMatch ( const SqlNode_t & tValue, const SqlNode_t & tIndex );
	bool			SetKNN ( const SqlNode_t & tAttr, const SqlNode_t & tK, const SqlNode_t & tValues, const CSphVector<CSphNamedVariant> * pOpts, bool bAutoEmb );
	bool			SetKNN ( const SqlNode_t & tAttr, const SqlNode_t & tValues, const CSphVector<CSphNamedVariant> * pOpts, bool bAutoEmb );
	bool			SetKNNByDocId ( const SqlNode_t & tAttr, const SqlNode_t & tK, const SqlNode_t & tDocId, const CSphVector<CSphNamedVariant> * pOpts );
	bool			SetHybridMatch ( const SqlNode_t & tText, const SqlNode_t & tAttr, const CSphVector<CSphNamedVariant> * pOpts );
	bool			SetHybridMatch ( const SqlNode_t & tText, const CSphVector<CSphNamedVariant> * pOpts );
	void			AliasLastWhereItem ( const SqlNode_t & tAlias );
	void			AddConst ( int iList, const SqlNode_t& tValue );
	void			SetLocalStatement ( const SqlNode_t & tName );
	void			SetLocalStatement ( const SqlNode_t & tName, const SqlNode_t & tValue );
	bool			SaveSysvarToUservar ( const SqlNode_t & tName );
	bool			AddFloatRangeFilter ( const SqlNode_t & tAttr, float fMin, float fMax, bool bHasEqual, bool bExclude=false );
	bool			AddFloatFilterGreater ( const SqlNode_t & tAttr, float fVal, bool bHasEqual );
	bool			AddFloatFilterLesser ( const SqlNode_t & tAttr, float fVal, bool bHasEqual );
	bool			AddLikeFilter ( const SqlNode_t & tCol, const SqlNode_t & tPattern, bool bExclude );
	bool			AddStringRangeFilter ( const SqlNode_t & tCol, const SqlNode_t & tMin, const SqlNode_t & tMax, bool bExclude );
	bool			AddIntRangeFilter ( const SqlNode_t & tAttr, int64_t iMin, int64_t iMax, bool bExclude );
	bool			AddIntFilterGreater ( const SqlNode_t & tAttr, int64_t iVal, bool bHasEqual );
	bool			AddIntFilterLesser ( const SqlNode_t & tAttr, int64_t iVal, bool bHasEqual );
	bool			AddUservarFilter ( const SqlNode_t & tCol, const SqlNode_t & tVar, bool bExclude );
	void			AddGroupBy ( const SqlNode_t & tGroupBy );
	CSphFilterSettings * AddFilter ( const SqlNode_t & tCol, ESphFilter eType );
	CSphFilterSettings * AddFilter ( const SqlNode_t & tCol, ESphFilter eType, int iValuesIdx );
	bool			AddStringFilter ( const SqlNode_t & tCol, const SqlNode_t & tVal, bool bExclude );
	bool			AddCoalesceFilter ( const SqlNode_t & tName, const SqlNode_t & tCol, const SqlNode_t & tDefault, const SqlNode_t & tVal, bool bExclude );
	bool			SetContains ( const SqlNode_t & tName, const SqlNode_t & tCol, const SqlNode_t & tNear );
	void			SetSelectDistinct ( const SqlNode_t & tDistinct );
	void			RejectSelectDistinct ( int iStart );
	bool			AddStringCmpFilter ( const SqlNode_t & tCol, const SqlNode_t & tVal, bool bExclude, EStrCmpDir eStrCmpDir );
	CSphFilterSettings * AddValuesFilter ( const SqlNode_t & tCol ) { return AddFilter ( tCol, SPH_FILTER_VALUES ); }
	CSphFilterSettings * AddValuesFilter ( const SqlNode_t & tCol, int iValuesIdx );
	void			BeginDocidConstList ( const SqlNode_t & tCol );
	void			CheckDocidConstListItem ( uint64_t uValue, bool bNegative );
	bool			EndDocidConstList ();
	bool			AddStringListFilter ( const SqlNode_t & tCol, SqlNode_t & tVal, StrList_e eType, bool bInverse=false );
	bool			AddNullFilter ( const SqlNode_t & tCol, bool bEqualsNull );
	bool			AddHaving ();

	bool			SetJoin ( const SqlNode_t & tIdx );
	void			SetJoinType ( JoinType_e eType );
	bool			AddOnFilter ( const SqlNode_t & tAttr1, const SqlNode_t & tAttr2, int iTypeCast );
	void			SetJoinOnCast ( ESphAttr eType )	{ m_eJoinTypeCast = eType; }
	void			SetJoinParse ( bool bJoin )			{ m_bJoinParseMode = bJoin; }

	bool			AddDistinct ( SqlNode_t * pNewExpr, SqlNode_t * pStart, SqlNode_t * pEnd );
	void			AddDistinct ( SqlNode_t * pNewExpr );
	bool			AddDistinctSort ( SqlNode_t * pNewExpr, SqlNode_t * pStart, SqlNode_t * pEnd, bool bSortAsc );
	bool			MaybeAddFacetDistinct();
	bool			SetupFacetStmt();
	void			AddFacetFilterAttr ( const SqlNode_t & tAttr );
	void			SetFacetFilterClause ( FacetFilterClause_e eClause );
	void			SetFacetZeroes ();
	bool			SetFacetFilterMode ( const SqlNode_t & tMode );

	void			FilterGroup ( SqlNode_t & tNode, SqlNode_t & tExpr );
	void			FilterOr ( SqlNode_t & tNode, const SqlNode_t & tLeft, const SqlNode_t & tRight );
	void			FilterAnd ( SqlNode_t & tNode, const SqlNode_t & tLeft, const SqlNode_t & tRight );
	void			FilterNot ( SqlNode_t & tNode, const SqlNode_t & tExpr );
	void			SetOp ( SqlNode_t & tNode );

	bool			SetOldSyntax();
	bool			SetNewSyntax();
	bool			IsGoodSyntax();
	bool			IsDeprecatedSyntax() const;

	int				AllocNamedVec ();
	CSphVector<CSphNamedVariant> & GetNamedVec ( int iIndex );
	void			FreeNamedVec ( int iIndex );
	void			GenericStatement ( SqlNode_t * pNode );
	void 			SwapSubkeys();

	void			AddUpdatedAttr ( const SqlNode_t & tName, ESphAttr eType ) const;
	void			UpdateMVAAttr ( const SqlNode_t & tName, const SqlNode_t& dValues );
	bool			UpdateVecArrayAttr ( const SqlNode_t & tName, const SqlNode_t & dValues );
	const char *	GetLastError() const { return m_pParseError ? m_pParseError->cstr() : "syntax error"; }
	void			UpdateStringAttr ( const SqlNode_t & tCol, const SqlNode_t & tStr );
	bool			SetGroupbyLimit ( int64_t iLimit );
	bool			SetLimit ( int64_t iOffset, int64_t iLimit );
	bool			SetOuterLimit ( int64_t iOffset, int64_t iLimit );

	int64_t			DotGetInt ( const SqlNode_t & tNode ) const;

	void 			AddStringSubkey ( const SqlNode_t & tNode ) const;
	void 			AddBacktickedStringSubkey ( const SqlNode_t & tNode ) const;
	void 			AddIntSubkey ( const SqlNode_t & tNode ) const;
	void			AddDotIntSubkey ( const SqlNode_t & tNode ) const;

	void			AddComment ( const SqlNode_t* tNode );

	bool			SetupScroll ( CSphString & sError );
	bool			StartReplaceSelect();
	void			FinishReplaceSelect();

private:
	enum class LastWhereItem_e : BYTE
	{
		NONE,
		MATCH,
		KNN
	};

	CSphString					m_sReplaceTarget;
	StrVec_t					m_dReplaceSubkeys;	///< the table of a target like system.t
	CSphString					m_sReplaceCluster;
	bool						m_bMatchClause = false;
	bool						m_bQuotedColumns = false;
	bool						m_bJoinMatchClause = false;
	int							m_iTextStmt = -1;	///< the statement whose text was begun last
	BYTE						m_uSyntaxFlags = 0;
	bool						m_bNamedVecBusy = false;
	CSphVector<CSphNamedVariant> m_dNamedVec;
	ESphAttr					m_eJoinTypeCast = SPH_ATTR_NONE;
	bool						m_bJoinParseMode = false;
	bool						m_bCheckDocidConstList = false;
	bool						m_bInvalidDocidConstList = false;
	LastWhereItem_e				m_eLastWhereItem = LastWhereItem_e::NONE;
	int							m_iLastWhereItemKnn = -1;
	GroupConcatSettings_t		m_tGroupConcat;
	bool						m_bCollectOrderBy = false;

	void			AutoAlias ( CSphQueryItem & tItem, SqlNode_t * pStart, SqlNode_t * pEnd );
	bool			CheckOption ( Option_e eOption ) const override;
	SqlStmt_e		GetSecondaryStmt () const;
	bool			SetKNN ( const SqlNode_t & tAttr, int iK, const SqlNode_t & tValues, const CSphVector<CSphNamedVariant> * pOpts, bool bAutoEmb );
	void			NegateFilterTree ( int iNode );
	void			FixupLastBacktick ( SqlNode_t * pExpr ) const noexcept;
};

using YYSTYPE = SqlNode_t;
static_assert ( IS_TRIVIALLY_COPYABLE ( SqlNode_t ), "YYSTYPE must be trivial for resizable parser stack" );
# define YYSTYPE_IS_TRIVIAL 1
# define YYSTYPE_IS_DECLARED 1

// unused parameter, simply to avoid type clash between all my yylex() functions
#define YY_DECL static int my_lex ( YYSTYPE * lvalp, void * yyscanner, SqlParser_c * pParser )

#if _WIN32
#define YY_NO_UNISTD_H 1
#endif

#include "flexsphinxql.c"

static void yyerror ( SqlParserTraits_c * pParser, const char * sMessage )
{
	// flex put a zero at last token boundary; make it undo that
	yylex_unhold ( pParser->m_pScanner );

	pParser->ProcessParsingError(sMessage);
}


#ifndef NDEBUG
// using a proxy to be possible to debug inside yylex
static int yylex ( YYSTYPE * lvalp, SqlParser_c * pParser )
{
	int res = my_lex ( lvalp, pParser->m_pScanner, pParser );
	return res;
}
#else
static int yylex ( YYSTYPE * lvalp, SqlParser_c * pParser )
{
	return my_lex ( lvalp, pParser->m_pScanner, pParser );
}
#endif

#include "bissphinxql.c"

//////////////////////////////////////////////////////////////////////////

SqlParser_c::SqlParser_c ( CSphVector<SqlStmt_t> & dStmt, ESphCollation eCollation, const char* szQuery, CSphString* pError )
	: SqlParserTraits_c ( dStmt, szQuery, pError )
	, m_eCollation ( eCollation )
{
	assert ( m_dStmt.IsEmpty() );
	PushQuery ();
	m_sErrorHeader = "P01:";
}

void SqlParser_c::PushQuery ()
{
	assert ( m_dStmt.GetLength() || ( !m_pQuery && !m_pStmt ) );

	// post set proper result-set order
	if ( m_dStmt.GetLength() && m_pQuery )
	{
		if ( m_pQuery->m_sGroupBy.IsEmpty() )
			m_pQuery->m_sSortBy = m_pQuery->m_sOrderBy;
		else
			m_pQuery->m_sGroupSortBy = m_pQuery->m_sOrderBy;

		m_dFiltersPerStmt.Add ( m_dFilterTree.GetLength() );
	}

	SqlParserTraits_c::PushQuery();

	m_pQuery = &m_pStmt->m_tQuery;
	m_pQuery->m_eCollation = m_eCollation;

	m_bMatchClause = false;
	m_bQuotedColumns = false;
	m_bCollectOrderBy = false;
}


// each of several statements keeps its own text; its length is known at the ';' which ends it
void SqlParser_c::BeginStatementText ( int iStart )
{
	m_pQuery->m_tFuzzy.m_sStatement = { m_pBuf+iStart, 0 };
	m_iTextStmt = m_dStmt.GetLength()-1;
}


int SqlParser_c::EndStatementText ( const SqlNode_t & tSemicolon )
{
	Str_t & sText = m_dStmt[m_iTextStmt].m_tQuery.m_tFuzzy.m_sStatement;
	sText.second = int ( m_pBuf+tSemicolon.m_iStart - sText.first );
	return tSemicolon.m_iEnd;
}


static bool CheckInteger ( const CSphString & sOpt, const CSphString & sVal, CSphString & sError )
{
	const char * p = sVal.cstr();
	while ( sphIsInteger ( *p++ ) )
		p++;

	if ( *p )
	{
		sError.SetSprintf ( "%s value should be a number: '%s'", sOpt.cstr(), sVal.cstr() );
		return false;
	}

	return true;
}


bool SqlParserTraits_c::CheckInteger ( const CSphString & sOpt, const CSphString & sVal ) const
{
	return ::CheckInteger ( sOpt, sVal, *m_pParseError );
}

int64_t SqlParser_c::DotGetInt ( const SqlNode_t & tNode ) const
{
	return (int64_t) strtoull ( m_pBuf+tNode.m_iStart+1, nullptr, 10 );
}

void SqlParser_c::AddStringSubkey ( const SqlNode_t & tNode ) const
{
	auto& sKey = m_pStmt->m_dStringSubkeys.Add();
	ToString ( sKey, tNode );
}

void SqlParser_c::AddBacktickedStringSubkey ( const SqlNode_t & tNode ) const
{
	auto sName = GetStrt ( tNode );
	assert ( sName.second && sName.first[sName.second-1]=='`' );
	m_pStmt->m_dStringSubkeys.Add().SetSprintf ( ".%.*s", sName.second-1, sName.first );
}

void SqlParser_c::AddIntSubkey ( const SqlNode_t & tNode ) const
{
	m_pStmt->m_dIntSubkeys.Add ( tNode.GetValueInt() );
}

void SqlParser_c::AddDotIntSubkey ( const SqlNode_t & tNode ) const
{
	m_pStmt->m_dIntSubkeys.Add ( DotGetInt ( tNode ) );
}


/// hashes for all options
enum class Option_e : BYTE
{
	AGENT_QUERY_TIMEOUT = 0,
	BOOLEAN_SIMPLIFY,
	COLUMNS,
	COMMENT,
	CUTOFF,
	DEBUG_NO_PAYLOAD, // fixme! document
	EXPAND_KEYWORDS,
	FIELD_WEIGHTS,
	FORMAT,
	GLOBAL_IDF,
	IDF,
	IGNORE_NONEXISTENT_COLUMNS,
	IGNORE_NONEXISTENT_INDEXES, // fixme! document!
	INDEX_WEIGHTS,
	LOCAL_DF,
	LOW_PRIORITY,
	MAX_MATCHES,
	MAX_PREDICTED_TIME,
	MAX_QUERY_TIME,
	MORPHOLOGY,
	BOOLEAN_MODE,
	RAND_SEED,
	RANKER,
	RETRY_COUNT,
	RETRY_DELAY,
	REVERSE_SCAN,
	SORT_METHOD,
	STRICT_, 		// dash added because of windows
	SYNC,
	THREADS,
	TOKEN_FILTER,
	TOKEN_FILTER_OPTIONS,
	NOT_ONLY_ALLOWED,
	STORE,
	ACCURATE_AGG,
	MAXMATCH_THRESH,
	DISTINCT_THRESH,
	THREADS_EX,
	SWITCHOVER,
	EXPANSION_LIMIT,
	JIEBA_MODE,
	SCROLL,
	JOIN_BATCH_SIZE,
	FORCE,
	FORMAT_OUTPUT_WORDS,
	EXPAND_BLENDED,
	FUSION_METHOD,
	RANK_CONSTANT,
	WINDOW_SIZE,
	FUSION_WEIGHTS,
	TOPOLOGY,
	FACET_FILTER_MODE,
	EMBEDDINGS_THREADS,
	CLEAR_SESSIONS,
	FUZZY,
	DISTANCE,
	PRESERVE,
	LAYOUTS,
	FORCE_BIGRAMS,
	QUORUM,

	INVALID_OPTION
};

static SmallStringHash_T<Option_e, (BYTE) Option_e::INVALID_OPTION * 2> g_hParseOption;

void InitParserOption()
{
	const char * dOptions[(BYTE) Option_e::INVALID_OPTION] = { "agent_query_timeout", "boolean_simplify",
		"columns", "comment", "cutoff", "debug_no_payload", "expand_keywords", "field_weights", "format", "global_idf",
		"idf", "ignore_nonexistent_columns", "ignore_nonexistent_indexes", "index_weights", "local_df", "low_priority",
		"max_matches", "max_predicted_time", "max_query_time", "morphology", "boolean_mode", "rand_seed", "ranker", "retry_count",
		"retry_delay", "reverse_scan", "sort_method", "strict", "sync", "threads", "token_filter", "token_filter_options",
		"not_terms_only_allowed", "store", "accurate_aggregation", "max_matches_increase_threshold", "distinct_precision_threshold",
		"threads_ex", "switchover", "expansion_limit", "jieba_mode", "scroll", "join_batch_size", "force", "output_words", "expand_blended",
		"fusion_method", "rank_constant", "window_size", "fusion_weights", "topology", "facet_filter_mode",
		"embeddings_threads", "clear_sessions", "fuzzy", "distance", "preserve", "layouts", "force_bigrams", "quorum" };

	for ( BYTE i = 0u; i<(BYTE) Option_e::INVALID_OPTION; ++i )
		g_hParseOption.Add ( (Option_e) i, dOptions[i] );
}

static Option_e ParseOption ( const CSphString& sOpt )
{
	auto * pCol = g_hParseOption ( sOpt );
	return ( pCol ? *pCol : Option_e::INVALID_OPTION );
}

static bool CheckOption ( SqlStmt_e eStmt, Option_e eOption )
{
	// trick! following vectors must be sorted, as BinarySearch used to determine presence of a value.
	static Option_e dDeleteOptions[] = { Option_e::STORE };

	static Option_e dUpdateOptions[] = { Option_e::AGENT_QUERY_TIMEOUT, Option_e::BOOLEAN_SIMPLIFY, Option_e::COMMENT,
			Option_e::CUTOFF, Option_e::DEBUG_NO_PAYLOAD, Option_e::EXPAND_KEYWORDS, Option_e::FIELD_WEIGHTS,
			Option_e::GLOBAL_IDF, Option_e::IDF, Option_e::IGNORE_NONEXISTENT_COLUMNS,
			Option_e::IGNORE_NONEXISTENT_INDEXES, Option_e::INDEX_WEIGHTS, Option_e::LOCAL_DF, Option_e::LOW_PRIORITY,
			Option_e::MAX_MATCHES, Option_e::MAX_PREDICTED_TIME, Option_e::MAX_QUERY_TIME, Option_e::MORPHOLOGY,
			Option_e::BOOLEAN_MODE, Option_e::RAND_SEED, Option_e::RANKER, Option_e::RETRY_COUNT, Option_e::RETRY_DELAY, Option_e::REVERSE_SCAN,
			Option_e::SORT_METHOD, Option_e::STRICT_, Option_e::THREADS, Option_e::TOKEN_FILTER,
			Option_e::NOT_ONLY_ALLOWED };

	static Option_e dSelectOptions[] = { Option_e::AGENT_QUERY_TIMEOUT, Option_e::BOOLEAN_SIMPLIFY, Option_e::COLUMNS, Option_e::COMMENT,
			Option_e::CUTOFF, Option_e::DEBUG_NO_PAYLOAD, Option_e::EXPAND_KEYWORDS, Option_e::FIELD_WEIGHTS, Option_e::FORMAT,
			Option_e::GLOBAL_IDF, Option_e::IDF, Option_e::IGNORE_NONEXISTENT_INDEXES, Option_e::INDEX_WEIGHTS,
			Option_e::LOCAL_DF, Option_e::LOW_PRIORITY, Option_e::MAX_MATCHES, Option_e::MAX_PREDICTED_TIME,
			Option_e::MAX_QUERY_TIME, Option_e::MORPHOLOGY, Option_e::BOOLEAN_MODE, Option_e::RAND_SEED, Option_e::RANKER,
			Option_e::RETRY_COUNT, Option_e::RETRY_DELAY, Option_e::REVERSE_SCAN, Option_e::SORT_METHOD,
			Option_e::THREADS, Option_e::TOKEN_FILTER, Option_e::NOT_ONLY_ALLOWED, Option_e::ACCURATE_AGG,
			Option_e::MAXMATCH_THRESH, Option_e::DISTINCT_THRESH, Option_e::THREADS_EX, Option_e::EXPANSION_LIMIT,
			Option_e::JIEBA_MODE, Option_e::SCROLL, Option_e::JOIN_BATCH_SIZE, Option_e::EXPAND_BLENDED,
			Option_e::FUSION_METHOD, Option_e::RANK_CONSTANT, Option_e::WINDOW_SIZE, Option_e::FUSION_WEIGHTS,
			Option_e::FACET_FILTER_MODE, Option_e::EMBEDDINGS_THREADS, Option_e::FUZZY, Option_e::DISTANCE, Option_e::PRESERVE,
			Option_e::LAYOUTS, Option_e::FORCE_BIGRAMS, Option_e::QUORUM };

	static Option_e dInsertOptions[] = { Option_e::TOKEN_FILTER_OPTIONS };

	static Option_e dOptimizeOptions[] = { Option_e::CUTOFF, Option_e::SYNC };

	static Option_e dShowOptions[] = { Option_e::COLUMNS, Option_e::FORMAT };

	static Option_e dReloadOptions[] = { Option_e::SWITCHOVER };

	static Option_e dSystemOptions[] = { Option_e::FORCE, Option_e::TOPOLOGY };
	static Option_e dCreateTableOptions[] = { Option_e::FORCE, Option_e::FORMAT_OUTPUT_WORDS };

#define CHKOPT( _set, _val ) VecTraits_T<Option_e> (_set, sizeof(_set)).BinarySearch (_val)!=nullptr

	switch ( eStmt )
	{
	case STMT_PURGE:
		return eOption==Option_e::CLEAR_SESSIONS;
	case STMT_DELETE:
		return CHKOPT( dDeleteOptions, eOption );
	case STMT_UPDATE:
		return CHKOPT( dUpdateOptions, eOption );
	case STMT_SELECT:
		return CHKOPT( dSelectOptions, eOption );
	case STMT_INSERT:
	case STMT_REPLACE:
		return CHKOPT( dInsertOptions, eOption );
	case STMT_OPTIMIZE_INDEX:
		return CHKOPT( dOptimizeOptions, eOption );
	case STMT_RELOAD_INDEX:
		return CHKOPT( dReloadOptions, eOption );
	case STMT_EXPLAIN:
	case STMT_SHOW_PLAN:
	case STMT_SHOW_THREADS:
		return CHKOPT( dShowOptions, eOption );

	case STMT_DROP_TABLE:
	case STMT_DROP_CACHE:
	case STMT_ALTER_INDEX_SETTINGS:
	case STMT_DESCRIBE:
		return CHKOPT( dSystemOptions, eOption );

	case STMT_SHOW_CREATE_TABLE:
		return CHKOPT( dCreateTableOptions, eOption );

	default:
		return false;
	}
#undef CHKOPT
}

// if query is special, like 'select .. from @@system.threads', it can adopt options for 'show threads' also,
// so, provide stmt for extended validation of the option in this case.
SqlStmt_e SqlParser_c::GetSecondaryStmt () const
{
	if ( m_pQuery->m_dStringSubkeys.any_of ([] (const CSphString& s) { return s==".threads"; }))
		return STMT_SHOW_THREADS;

	return STMT_PARSE_ERROR;
}

bool SqlParserTraits_c::CheckOption ( Option_e eOption ) const
{
	assert ( m_pStmt );
	return ::CheckOption ( m_pStmt->m_eStmt, eOption );
}

bool SqlParser_c::CheckOption ( Option_e eOption ) const
{
	assert ( m_pStmt );
	auto bRes = ::CheckOption ( m_pStmt->m_eStmt, eOption );

	if ( bRes )
		return true;

	if ( m_pStmt->m_eStmt != STMT_SELECT )
		return false;

	return ::CheckOption ( GetSecondaryStmt(), eOption );
}

static auto fnFailer ( CSphString& sError )
{
	return [&sError] ( const char* sTemplate, ... ) {
		va_list ap;
		va_start ( ap, sTemplate );
		sError.SetSprintfVa ( sTemplate, ap );
		va_end ( ap );
		return AddOption_e::FAILED;
	};
}

#ifdef FAILED
#undef FAILED
#endif


AddOption_e AddOption ( CSphQuery & tQuery, const CSphString & sOpt, const CSphString & sValue, int64_t iValue, SqlStmt_e eStmt, CSphString & sError )
{
	auto FAILED = fnFailer (sError);

	auto eOpt = ParseOption ( sOpt );
	if ( !CheckOption ( eStmt, eOpt ) )
		return FAILED ( "unknown option '%s'", sOpt.cstr () );

	const Option_e dIntegerOptions[] =
	{	
		Option_e::MAX_MATCHES, Option_e::CUTOFF, Option_e::MAX_QUERY_TIME, Option_e::RETRY_COUNT,
		Option_e::RETRY_DELAY, Option_e::IGNORE_NONEXISTENT_COLUMNS, Option_e::AGENT_QUERY_TIMEOUT, Option_e::MAX_PREDICTED_TIME,
		Option_e::BOOLEAN_SIMPLIFY, Option_e::GLOBAL_IDF, Option_e::LOCAL_DF, Option_e::IGNORE_NONEXISTENT_INDEXES,
		Option_e::STRICT_, Option_e::COLUMNS, Option_e::RAND_SEED, Option_e::SYNC, Option_e::EXPAND_KEYWORDS,
		Option_e::THREADS, Option_e::NOT_ONLY_ALLOWED, Option_e::LOW_PRIORITY, Option_e::DEBUG_NO_PAYLOAD,
		Option_e::ACCURATE_AGG, Option_e::MAXMATCH_THRESH, Option_e::DISTINCT_THRESH, Option_e::SWITCHOVER,
		Option_e::EXPANSION_LIMIT, Option_e::SCROLL, Option_e::JOIN_BATCH_SIZE,
		Option_e::RANK_CONSTANT, Option_e::WINDOW_SIZE, Option_e::EMBEDDINGS_THREADS
	};

	bool bFound = ::any_of ( dIntegerOptions, [eOpt] ( auto i ) { return i == eOpt; } );

	if ( !bFound )
		return AddOption_e::NOT_FOUND;

	if ( sValue.cstr() && !CheckInteger ( sOpt, sValue, sError ) )
		return AddOption_e::FAILED;

	// these are int in CSphQuery, but come as int64; don't let them wrap around
	const Option_e dIntRangeOptions[] =
	{
		Option_e::MAX_MATCHES, Option_e::CUTOFF, Option_e::MAX_QUERY_TIME, Option_e::RETRY_COUNT, Option_e::RETRY_DELAY,
		Option_e::AGENT_QUERY_TIMEOUT, Option_e::THREADS, Option_e::MAXMATCH_THRESH, Option_e::DISTINCT_THRESH,
		Option_e::EXPANSION_LIMIT, Option_e::JOIN_BATCH_SIZE, Option_e::EMBEDDINGS_THREADS, Option_e::RANK_CONSTANT,
		Option_e::WINDOW_SIZE
	};

	if ( ( iValue<INT_MIN || iValue>INT_MAX ) && ::any_of ( dIntRangeOptions, [eOpt] ( auto i ) { return i==eOpt; } ) )
		return FAILED ( "%s out of bounds (%s=" INT64_FMT ")", sOpt.cstr(), sOpt.cstr(), iValue );

	switch ( eOpt )
	{
	case Option_e::MAX_MATCHES: // else if ( sOpt=="max_matches" )
		tQuery.m_iMaxMatches = (int)iValue;
		tQuery.m_bExplicitMaxMatches = true;
		break;

	case Option_e::DEBUG_NO_PAYLOAD:
		if ( iValue )
			tQuery.m_uDebugFlags |= QUERY_DEBUG_NO_PAYLOAD;
		else
			tQuery.m_uDebugFlags &= ~QUERY_DEBUG_NO_PAYLOAD;
		break;

	case Option_e::CUTOFF:						tQuery.m_iCutoff = (int)iValue;	break;
	case Option_e::MAX_QUERY_TIME: 				tQuery.m_uMaxQueryMsec = (int)iValue; break;
	case Option_e::RETRY_COUNT:					tQuery.m_iRetryCount = (int)iValue; break;
	case Option_e::RETRY_DELAY:					tQuery.m_iRetryDelay = (int)iValue; break;
	case Option_e::IGNORE_NONEXISTENT_COLUMNS:	tQuery.m_bIgnoreNonexistent = iValue!=0; break;
	case Option_e::AGENT_QUERY_TIMEOUT:			tQuery.m_iAgentQueryTimeoutMs = (int)iValue; break;
	case Option_e::MAX_PREDICTED_TIME:			break;
	case Option_e::BOOLEAN_SIMPLIFY:			tQuery.m_bSimplify = iValue!=0; break;
	case Option_e::GLOBAL_IDF:					tQuery.m_bGlobalIDF = iValue!=0; break;
	case Option_e::LOCAL_DF: 					tQuery.m_bLocalDF = iValue!=0; break;
	case Option_e::IGNORE_NONEXISTENT_INDEXES:	tQuery.m_bIgnoreNonexistentIndexes = iValue!=0; break;
	case Option_e::STRICT_:						tQuery.m_bStrict = iValue!=0; break;
	case Option_e::SYNC: 						tQuery.m_bSync = iValue!=0; break;
	case Option_e::EXPAND_KEYWORDS:				tQuery.m_eExpandKeywords = ( iValue!=0 ? QUERY_OPT_ENABLED : QUERY_OPT_DISABLED ); break;
	case Option_e::EXPAND_BLENDED:				tQuery.m_sExpandBlended = ( sValue ); break;
	case Option_e::THREADS:						tQuery.m_iConcurrency = (int)iValue; break;
	case Option_e::NOT_ONLY_ALLOWED:			tQuery.m_bNotOnlyAllowed = iValue!=0; break;
	case Option_e::RAND_SEED:					tQuery.m_iRandSeed = int64_t(DWORD(iValue)); break;
	case Option_e::LOW_PRIORITY:				tQuery.m_bLowPriority = iValue!=0; break;
	case Option_e::ACCURATE_AGG:				tQuery.m_bAccurateAggregation = iValue!=0; tQuery.m_bExplicitAccurateAggregation = true; break;
	case Option_e::MAXMATCH_THRESH:				tQuery.m_iMaxMatchThresh = iValue; break;
	case Option_e::DISTINCT_THRESH:				tQuery.m_iDistinctThresh = iValue; tQuery.m_bExplicitDistinctThresh = true; break;
	case Option_e::THREADS_EX:					tQuery.m_iConcurrency = (int)iValue; break;
	case Option_e::EXPANSION_LIMIT:				tQuery.m_iExpansionLimit = (int)iValue; break;
	case Option_e::SCROLL:						tQuery.m_tScrollSettings.m_bRequested = !!iValue; break;
	case Option_e::JOIN_BATCH_SIZE:				tQuery.m_iJoinBatchSize = (int)iValue; break;
	case Option_e::EMBEDDINGS_THREADS:			tQuery.m_iEmbeddingsThreads = Max ( 0, (int)iValue ); break;
	case Option_e::RANK_CONSTANT:
		if ( iValue < 0 )
			return FAILED ( "rank_constant must be non-negative" );
		tQuery.m_tHybridSettings.m_iRankConstant = (int)iValue;
		break;
	case Option_e::WINDOW_SIZE:
		if ( iValue < 0 )
			return FAILED ( "window_size must be non-negative" );
		tQuery.m_tHybridSettings.m_iWindowSize = (int)iValue;
		break;

	default:
		return AddOption_e::NOT_FOUND;
	}

	return AddOption_e::ADDED;
}


AddOption_e AddOption ( CSphQuery & tQuery, const CSphString & sOpt, const CSphString & sVal, const CSphString & sValOrig, const std::function<CSphString ()> & fnGetUnescaped, SqlStmt_e eStmt, CSphString & sError )
{
	auto FAILED = fnFailer ( sError );

	auto eOpt = ParseOption ( sOpt );
	if ( !::CheckOption ( eStmt, eOpt ) )
		return FAILED ( "unknown option '%s'", sOpt.cstr () );

	// OPTIMIZE? hash possible sOpt choices?
	switch ( eOpt )
	{
	case Option_e::RANKER:
	{
		tQuery.m_bExplicitRanker = true;
		ESphRankMode eRanker = SPH_RANK_TOTAL;
		if ( sphParseRankerName ( sVal, eRanker ) && eRanker!=SPH_RANK_EXPR && eRanker!=SPH_RANK_EXPORT )
			tQuery.m_eRanker = eRanker;
		else
			tQuery.m_eRanker = SPH_RANK_TOTAL;

		if ( tQuery.m_eRanker==SPH_RANK_TOTAL )
		{
			if ( eRanker==SPH_RANK_EXPR || eRanker==SPH_RANK_EXPORT )
				return FAILED ( "missing ranker expression (use OPTION ranker=expr('1+2') for example)" );
			else if ( sphPluginExists ( PLUGIN_RANKER, sVal.cstr() ) )
			{
				tQuery.m_eRanker = SPH_RANK_PLUGIN;
				tQuery.m_sUDRanker = sVal;
			}

			return FAILED ( "unknown ranker '%s'", sVal.cstr() );
		}
		break;
	}

	case Option_e::TOKEN_FILTER:    // tokfilter = hello.dll:hello:some_opts
	{
		StrVec_t dParams;
		if ( !sphPluginParseSpec ( sVal, dParams, sError ) )
			return AddOption_e::FAILED;

		if ( !dParams.GetLength() )
			return FAILED ( "missing token filter spec string" );

		tQuery.m_sQueryTokenFilterLib = dParams[0];
		tQuery.m_sQueryTokenFilterName = dParams[1];
		tQuery.m_sQueryTokenFilterOpts = dParams[2];
	}
	break;

	case Option_e::REVERSE_SCAN: //} else if ( sOpt=="reverse_scan" )
		return FAILED ( "reverse_scan is deprecated" );

	case Option_e::COMMENT: //} else if ( sOpt=="comment" )
		tQuery.m_sComment = fnGetUnescaped();
		break;

	case Option_e::SORT_METHOD: //} else if ( sOpt=="sort_method" )
		if ( sVal=="pq" )			tQuery.m_bSortKbuffer = false;
		else if ( sVal=="kbuffer" )	tQuery.m_bSortKbuffer = true;
		else
			return FAILED ( "unknown sort_method=%s (known values are pq, kbuffer)", sVal.cstr() );
		break;

	case Option_e::IDF: //} else if ( sOpt=="idf" )
	{
		StrVec_t dOpts;
		sphSplit ( dOpts, sVal.cstr() );

		ARRAY_FOREACH ( i, dOpts )
		{
			if ( dOpts[i]=="normalized" )
				tQuery.m_bPlainIDF = false;
			else if ( dOpts[i]=="plain" )
				tQuery.m_bPlainIDF = true;
			else if ( dOpts[i]=="tfidf_normalized" )
				tQuery.m_bNormalizedTFIDF = true;
			else if ( dOpts[i]=="tfidf_unnormalized" )
				tQuery.m_bNormalizedTFIDF = false;
			else
				return FAILED ( "unknown flag %s in idf=%s (known values are plain, normalized, tfidf_normalized, tfidf_unnormalized)", dOpts[i].cstr(), sVal.cstr() );
		}
	}
	break;


	case Option_e::MORPHOLOGY: //} else if ( sOpt=="morphology" )
		if ( sVal=="none" )
			tQuery.m_eExpandKeywords = QUERY_OPT_MORPH_NONE;
		else
			return FAILED ( "morphology could be only disabled with option none, got %s", sVal.cstr() );
		break;

	case Option_e::BOOLEAN_MODE:
		if ( sVal=="or" )
			tQuery.m_bDefaultBoolOr = true;
		else if ( sVal=="and" )
			tQuery.m_bDefaultBoolOr = false;
		else
			return FAILED ( "unknown boolean_mode='%s' (must be 'and' or 'or')", sVal.cstr() );
		tQuery.m_bExplicitBooleanMode = true;
		break;

	case Option_e::EXPAND_BLENDED:
		if ( sVal!="0" )
			tQuery.m_sExpandBlended = sVal;
		break;

	case Option_e::STORE: //} else if ( sOpt=="store" )
		tQuery.m_sStore = sVal;
		break;

	case Option_e::THREADS_EX:
		std::tie ( tQuery.m_tMainDispatcher, tQuery.m_tPseudoShardingDispatcher ) = Dispatcher::ParseTemplates ( sVal.cstr() );
		break;

	case Option_e::JIEBA_MODE:
		if ( !StrToJiebaMode ( tQuery.m_eJiebaMode, sVal, sError ) )
			return FAILED(sError.cstr());
		break;

	case Option_e::SCROLL:
		if ( !ParseScroll ( tQuery, sValOrig, sError ) )
			return FAILED(sError.cstr());
		break;

	case Option_e::FUSION_METHOD:
	{
		CSphString sLower = sVal;
		sLower.ToLower();
		if ( sLower!="rrf" )
			return FAILED ( "unknown fusion_method '%s', supported: rrf", sVal.cstr() );
		tQuery.m_bHybridSearch = true;
		break;
	}

	case Option_e::FACET_FILTER_MODE:
		if ( sVal=="strict" )
			tQuery.m_tFacetFilter.m_tMode = FacetFilterMode_e::Strict;
		else if ( sVal=="auto" )
			tQuery.m_tFacetFilter.m_tMode = FacetFilterMode_e::Auto;
		else if ( sVal=="max" )
			tQuery.m_tFacetFilter.m_tMode = FacetFilterMode_e::Max;
		else
			return FAILED ( "unknown facet_filter_mode '%s' (supported: strict, auto, max)", sVal.cstr() );
		break;

	default:
		return AddOption_e::NOT_FOUND;
	}

	return AddOption_e::ADDED;
}


AddOption_e AddOption ( CSphQuery & tQuery, const CSphString & sOpt, CSphVector<CSphNamedVariant> & dNamed, SqlStmt_e eStmt, CSphString & sError )
{
	auto FAILED = fnFailer ( sError );
	auto eOpt = ParseOption ( sOpt );
	if ( !::CheckOption ( eStmt, eOpt ) )
		return FAILED ( "unknown option '%s'", sOpt.cstr () );

	switch ( eOpt )
	{
	case Option_e::FIELD_WEIGHTS:
		for ( const auto & i : dNamed )
			tQuery.m_dFieldWeights.Add ( { i.m_sKey, i.m_iValue } );
		break;

	case Option_e::INDEX_WEIGHTS:
		for ( const auto & i : dNamed )
			tQuery.m_dIndexWeights.Add ( { i.m_sKey, i.m_iValue } );
		break;

	case Option_e::FUSION_WEIGHTS:
		for ( const auto & i : dNamed )
		{
			auto & tW = tQuery.m_tHybridSettings.m_dNamedWeights.Add();
			tW.m_sName = i.m_sKey;
			tW.m_fWeight = i.m_fValue;
		}
		break;

	default:
		return AddOption_e::NOT_FOUND;
	}

	return AddOption_e::ADDED;
}


AddOption_e AddOptionRanker ( CSphQuery & tQuery, const CSphString & sOpt, const CSphString & sVal, const std::function<CSphString ()> & fnGetUnescaped, SqlStmt_e eStmt, CSphString & sError )
{
	auto FAILED = fnFailer ( sError );
	auto eOpt = ParseOption ( sOpt );
	if ( !::CheckOption ( eStmt, eOpt ) )
		return FAILED ( "unknown option '%s'", sOpt.cstr () );

	if ( eOpt==Option_e::RANKER )
	{
		ESphRankMode eRanker = SPH_RANK_TOTAL;
		if ( sphParseRankerName ( sVal, eRanker ) && ( eRanker==SPH_RANK_EXPR || eRanker==SPH_RANK_EXPORT ) )
		{
			tQuery.m_bExplicitRanker = true;
			tQuery.m_eRanker = eRanker;
			tQuery.m_sRankerExpr = fnGetUnescaped();
			return AddOption_e::ADDED;
		} else if ( sphPluginExists ( PLUGIN_RANKER, sVal.cstr() ) )
		{
			tQuery.m_bExplicitRanker = true;
			tQuery.m_eRanker = SPH_RANK_PLUGIN;
			tQuery.m_sUDRanker = sVal;
			tQuery.m_sUDRankerOpts = fnGetUnescaped();
			return AddOption_e::ADDED;
		}
	}

	return AddOption_e::NOT_FOUND;
}


static bool IsFuzzyOption ( Option_e eOption )
{
	return eOption>=Option_e::FUZZY && eOption<=Option_e::QUORUM;
}


bool ParseKeyboardLayouts ( const CSphString & sValue, StrVec_t & dLayouts, CSphString & sError )
{
	dLayouts.Reset();
	if ( sValue.IsEmpty() )
		return true;

	sphSplit ( dLayouts, sValue.cstr(), "," );
	for ( auto & sLayout : dLayouts )
		sLayout.Trim();

	if ( dLayouts.GetLength()>=2 )
		return true;

	sError = "At least two languages are required in layouts";
	return false;
}


bool ParseKeyboardLayouts ( const JsonObj_c & tValue, StrVec_t & dLayouts, CSphString & sError )
{
	if ( tValue.IsStr() )
		return ParseKeyboardLayouts ( tValue.StrVal(), dLayouts, sError );

	dLayouts.Reset();
	if ( tValue.IsArray() )
	{
		for ( const auto & tLayout : tValue )
		{
			if ( !tLayout.IsStr() )
				break;
			dLayouts.Add ( tLayout.StrVal() );
		}
		if ( dLayouts.GetLength()==tValue.Size() )
			return true;
	}

	sError = "Invalid value for option 'layouts'";
	return false;
}


// sVal is the value as written, without quotes
static bool SetFuzzyOption ( FuzzySettings_t & tFuzzy, Option_e eOption, const CSphString & sOpt, const CSphString & sVal, bool bQuoted, CSphString & sError )
{
	const char * szVal = sVal.scstr();
	char * pEnd = nullptr;
	const float fValue = strtof ( szVal, &pEnd );
	const bool bNumber = !bQuoted && *szVal && !*pEnd && std::isfinite ( fValue ) && fValue>=0.0f;
	const bool bInteger = bNumber && strspn ( szVal, "0123456789" )==strlen ( szVal );

	bool bValid = eOption==Option_e::LAYOUTS ? bQuoted : ( eOption==Option_e::QUORUM ? bNumber : bInteger );
	if ( !bValid )
	{
		sError.SetSprintf ( "Invalid value for option '%s'", sOpt.cstr() );
		return false;
	}

	if ( eOption!=Option_e::FUZZY )
		tFuzzy.m_sDependentOption = sOpt;

	switch ( eOption )
	{
	case Option_e::FUZZY:
		tFuzzy.m_bRequested = true;
		tFuzzy.m_bEnabled = fValue!=0.0f;
		break;
	case Option_e::DISTANCE:		tFuzzy.m_iDistance = atoi ( szVal ); break;
	case Option_e::PRESERVE:		tFuzzy.m_bPreserve = fValue!=0.0f; break;
	case Option_e::FORCE_BIGRAMS:	tFuzzy.m_bForceBigrams = fValue!=0.0f; break;
	case Option_e::QUORUM:			tFuzzy.m_fQuorum = fValue; break;
	default:						return ParseKeyboardLayouts ( sVal, tFuzzy.m_dLayouts, sError );
	}
	return true;
}


AddOption_e AddFuzzyOption ( CSphQuery & tQuery, const JsonObj_c & tOption, CSphString & sError )
{
	const CSphString sOpt = tOption.Name();
	const Option_e eOption = ParseOption ( sOpt );
	if ( !IsFuzzyOption ( eOption ) )
		return AddOption_e::NOT_FOUND;

	// null stands for "not given"
	if ( tOption.IsNull() )
		return AddOption_e::ADDED;

	FuzzySettings_t & tFuzzy = tQuery.m_tFuzzy;
	if ( eOption==Option_e::QUORUM )
	{
		sError = "The 'quorum' option is not supported for JSON requests. Please use SQL syntax instead.";
		return AddOption_e::FAILED;
	}
	if ( eOption==Option_e::LAYOUTS )
		return ParseKeyboardLayouts ( tOption, tFuzzy.m_dLayouts, sError ) ? AddOption_e::ADDED : AddOption_e::FAILED;

	const CSphString sText = tOption.IsStr() ? tOption.StrVal() : "";
	const bool bDigits = !sText.IsEmpty() && strspn ( sText.cstr(), "0123456789" )==(size_t)sText.Length();
	const bool bFlag = eOption!=Option_e::DISTANCE && ( sText=="true" || sText=="false" );
	if ( !tOption.IsInt() && !tOption.IsBool() && !bDigits && !bFlag )
	{
		sError.SetSprintf ( "Invalid value for option '%s'", sOpt.cstr() );
		return AddOption_e::FAILED;
	}

	int iValue = 0;
	if ( tOption.IsStr() )
		iValue = bDigits ? atoi ( sText.cstr() ) : (int)( sText=="true" );
	else
		iValue = tOption.IsBool() ? (int)tOption.BoolVal() : (int)tOption.IntVal();

	if ( iValue<0 )
	{
		sError.SetSprintf ( "Invalid value for option '%s'", sOpt.cstr() );
		return AddOption_e::FAILED;
	}
	switch ( eOption )
	{
	case Option_e::FUZZY:
		tFuzzy.m_bRequested = true;
		tFuzzy.m_bEnabled = iValue!=0;
		break;
	case Option_e::DISTANCE:	tFuzzy.m_iDistance = iValue; break;
	case Option_e::PRESERVE:	tFuzzy.m_bPreserve = iValue!=0; break;
	default:					tFuzzy.m_bForceBigrams = iValue!=0; break;
	}
	return AddOption_e::ADDED;
}


bool SqlParserTraits_c::TakesFraction ( const SqlNode_t & tIdent ) const
{
	CSphString sOpt;
	ToString ( sOpt, tIdent ).ToLower();
	return ParseOption ( sOpt )==Option_e::QUORUM;
}


bool SqlParserTraits_c::AddOption ( const SqlNode_t & tIdent, const SqlNode_t & tValue )
{
	CSphString sOpt, sVal, sValOrig;
	ToString ( sOpt, tIdent ).ToLower();
	ToString ( sVal, tValue ).ToLower().Unquote();
	ToString ( sValOrig, tValue ).Unquote();

	auto eOpt = ParseOption ( sOpt );
	if ( !CheckOption ( eOpt ) )
	{
		m_pParseError->SetSprintf ( "unknown option '%s'", sOpt.cstr () );
		return false;
	}

	assert(m_pQueryForOptions);

	if ( IsFuzzyOption ( eOpt ) )
	{
		// these expand the only full-text query of the statement, so can not be set for one table of a join
		if ( m_pQueryForOptions!=m_pQuery )
		{
			m_pParseError->SetSprintf ( "unknown option '%s'", sOpt.cstr() );
			return false;
		}
		if ( eOpt==Option_e::FUZZY && !HasMatchClause() )
		{
			*m_pParseError = "The 'fuzzy' option requires a full-text query. Use: MATCH('search query') or MATCH('search query', table_name)";
			return false;
		}
		const bool bQuoted = m_pBuf[tValue.m_iStart]=='\'';
		return SetFuzzyOption ( m_pQueryForOptions->m_tFuzzy, eOpt, sOpt, sValOrig, bQuoted, *m_pParseError );
	}

	AddOption_e eAddRes;
	eAddRes = ::AddOption ( *m_pQueryForOptions, sOpt, sVal, sValOrig, [this,tValue]{ return ToStringUnescape(tValue); }, m_pStmt->m_eStmt, *m_pParseError );
	if ( eAddRes==AddOption_e::FAILED )
		return false;
	else if ( eAddRes==AddOption_e::ADDED )
		return true;
	
	eAddRes = ::AddOption ( *m_pQueryForOptions, sOpt, sVal, tValue.GetValueInt(), m_pStmt->m_eStmt, *m_pParseError );
	if ( eAddRes==AddOption_e::FAILED )
		return false;
	else if ( eAddRes==AddOption_e::ADDED )
		return true;

	// OPTIMIZE? hash possible sOpt choices?
	switch ( eOpt )
	{
	case Option_e::CLEAR_SESSIONS: // for PURGE BULK_IMPORT
		if ( sVal!="0" && sVal!="1" )
		{
			*m_pParseError = "clear_sessions must be 0 or 1";
			return false;
		}
		m_pStmt->m_iIntParam = sVal=="1";
		break;

	case Option_e::COLUMNS: //} else if ( sOpt=="columns" ) // for SHOW THREADS
		if ( !CheckInteger ( sOpt, sVal ) )
			return false;

		m_pStmt->m_iThreadsCols = Max ( (int)tValue.GetValueInt(), 0 );
		break;

	case Option_e::FORMAT: //} else if ( sOpt=="format" ) // for SHOW THREADS
		m_pStmt->m_sThreadFormat = sVal;
		break;

	case Option_e::TOKEN_FILTER_OPTIONS: //} else if ( sOpt=="token_filter_options" )
		m_pStmt->m_sStringParam = sVal;
		break;

	case Option_e::SWITCHOVER:
		m_pStmt->m_iIntParam = tValue.GetValueInt() ? 1 : 0;
		break;

	case Option_e::FORCE:
		m_pStmt->m_bForce = ( tValue.GetValueInt()==1 );
		break;

	case Option_e::TOPOLOGY:
		m_pStmt->m_bDescTopo = ( tValue.GetValueInt()!=0 );
		break;

	case Option_e::FORMAT_OUTPUT_WORDS:
		if ( sVal=="file" )
			m_pStmt->m_bFormatOutWordsFile = true;
		else if ( sVal=="list" )
			m_pStmt->m_bFormatOutWordsFile = false;
		else
		{
			m_pParseError->SetSprintf ( "bad argument '%s' for option '%s', allowed: 'file', 'list'", sVal.cstr(), sOpt.cstr() );
			return false;
		}
		break;

	default: //} else
		m_pParseError->SetSprintf ( "unknown option '%s' (or bad argument type)", sOpt.cstr() );
		return false;
	}

	return true;
}


bool SqlParserTraits_c::AddOption ( const SqlNode_t & tIdent, const SqlNode_t & tValue, const SqlNode_t & tArg )
{
	CSphString sOpt, sVal;
	ToString ( sOpt, tIdent ).ToLower();
	ToString ( sVal, tValue ).ToLower().Unquote();

	auto eOpt = ParseOption ( sOpt );
	if ( !CheckOption ( eOpt ) )
	{
		m_pParseError->SetSprintf ( "unknown option '%s'", sOpt.cstr () );
		return false;
	}

	assert(m_pQueryForOptions);
	AddOption_e eAdd = ::AddOptionRanker ( *m_pQueryForOptions, sOpt, sVal, [this,tArg]{ return ToStringUnescape(tArg); }, m_pStmt->m_eStmt, *m_pParseError );
	if ( eAdd==AddOption_e::NOT_FOUND )
		m_pParseError->SetSprintf ( "unknown option '%s' (or bad argument type)", sOpt.cstr() );

	return eAdd==AddOption_e::ADDED;
}


bool SqlParserTraits_c::AddOption ( const SqlNode_t & tIdent, CSphVector<CSphNamedVariant> & dNamed )
{
	CSphString sOpt;
	ToString ( sOpt, tIdent ).ToLower ();
	auto eOpt = ParseOption ( sOpt );
	if ( !CheckOption ( eOpt ) )
	{
		m_pParseError->SetSprintf ( "unknown option '%s'", sOpt.cstr () );
		return false;
	}

	assert(m_pQueryForOptions);
	AddOption_e eAdd = ::AddOption ( *m_pQueryForOptions, sOpt, dNamed, m_pStmt->m_eStmt, *m_pParseError );
	if ( eAdd==AddOption_e::NOT_FOUND )
		m_pParseError->SetSprintf ( "unknown option '%s' (or bad argument type)", sOpt.cstr() );

	return eAdd==AddOption_e::ADDED;
}


void SqlParser_c::AddIndexHint ( SecondaryIndexType_e eType, bool bForce, const SqlNode_t & tValue )
{
	CSphString sIndexes;
	ToString ( sIndexes, tValue );
	StrVec_t dIndexes;
	sphSplit ( dIndexes, sIndexes.cstr(), ", \t" );
	
	for ( const auto & i : dIndexes )
	{
		IndexHint_t & tHint = m_pQuery->m_dIndexHints.Add();
		tHint.m_sIndex = i;
		tHint.m_eType = eType;
		tHint.m_bForce = bForce;
	}
}


void SqlParser_c::AliasLastItem ( SqlNode_t * pAlias )
{
	if ( pAlias )
	{
		CSphQueryItem & tItem = m_pQuery->m_dItems.Last();
		tItem.m_sAlias.SetBinary ( m_pBuf + pAlias->m_iStart, pAlias->m_iEnd - pAlias->m_iStart );
		tItem.m_sTypedAlias = tItem.m_sAlias;
		tItem.m_sAlias.ToLower();
		SetSelect ( pAlias );
	}
}


// only REPLACE ... SET ... WHERE id=N is supported; anything else fails as if SET were not known
bool SqlParser_c::SetPartialReplace ( const SqlNode_t & tSet )
{
	const CSphQuery & tQuery = m_pStmt->m_tQuery;
	const bool bOneDocId = tQuery.m_dFilters.GetLength()==1
		&& tQuery.m_dFilterTree.GetLength()<=1
		&& tQuery.m_sQuery.IsEmpty()
		&& tQuery.m_dKnnSettings.IsEmpty()
		&& tQuery.m_dFilters[0].m_sAttrName==sphGetDocidName()
		&& tQuery.m_dFilters[0].m_eType==SPH_FILTER_VALUES
		&& !tQuery.m_dFilters[0].m_bExclude
		&& tQuery.m_dFilters[0].m_dValues.GetLength()==1;

	if ( m_pStmt->m_eStmt!=STMT_REPLACE || !bOneDocId )
	{
		RejectSet ( tSet );
		return false;
	}

	m_pStmt->m_eStmt = STMT_REPLACE_SET;
	return true;
}

void SqlParser_c::RejectSet ( const SqlNode_t & tSet )
{
	m_pLastTokenStart = m_pBuf + tSet.m_iStart;
	yyerror ( this, "syntax error, unexpected SET, expecting VALUES" );
}


void SqlParser_c::AddInsval ( CSphVector<SqlInsert_t> & dVec, const SqlNode_t & tNode )
{
	SqlInsert_t & tIns = dVec.Add();
	tIns.m_iType = tNode.m_iType;
	tIns.CopyValueInt(tNode);
	tIns.m_fVal = tNode.m_fValue;
	if ( tIns.m_iType==TOK_QUOTED_STRING )
		tIns.m_sVal = ToStringUnescape ( tNode );
	tIns.m_pVals = CloneMvaVecPtr ( tNode.m_iValues );
	CopyGroupLens ( tNode.m_iGroupLens, tIns.m_dGroupLens );
}


void SqlParser_c::ResetSelect()
{
	if ( m_pQuery )
		m_pQuery->m_iSQLSelectStart = m_pQuery->m_iSQLSelectEnd = -1;
}

void SqlParser_c::SetSelect ( SqlNode_t * pStart, SqlNode_t * pEnd )
{
	if ( m_pQuery )
	{
		if ( pStart && ( m_pQuery->m_iSQLSelectStart<0 || m_pQuery->m_iSQLSelectStart>pStart->m_iStart ) )
			m_pQuery->m_iSQLSelectStart = pStart->m_iStart;
		if ( !pEnd )
			pEnd = pStart;
		if ( pEnd && ( m_pQuery->m_iSQLSelectEnd<0 || m_pQuery->m_iSQLSelectEnd<pEnd->m_iEnd ) )
			m_pQuery->m_iSQLSelectEnd = pEnd->m_iEnd;
	}
}

void SqlParser_c::AutoAlias ( CSphQueryItem & tItem, SqlNode_t * pStart, SqlNode_t * pEnd )
{
	if ( pStart && pEnd )
	{
		tItem.m_sAlias.SetBinary ( m_pBuf + pStart->m_iStart, pEnd->m_iEnd - pStart->m_iStart );
		tItem.m_sTypedAlias = tItem.m_sAlias;
		// MySQL clients expect "@@SESSION.name" as typed, but "@@Name" in lower case
		if ( !tItem.m_sAlias.Begins ( "@@" ) || !strchr ( tItem.m_sAlias.cstr(), '.' ) )
			sphColumnToLowercase ( const_cast<char *>( tItem.m_sAlias.cstr() ) );
	} else
	{
		tItem.m_sAlias = tItem.m_sExpr;
	}
	SetSelect ( pStart, pEnd );
}

// fixup expressions like 1+`column` - which came from parser as 1+`column - without terminating `
void SqlParser_c::FixupLastBacktick ( SqlNode_t * pExpr ) const noexcept
{
	if ( !pExpr || !m_pLastTokenStart )
		return;

	if ( (m_pLastTokenStart - m_pBuf) <= pExpr->m_iEnd )
		return;

	if ( m_pBuf[pExpr->m_iEnd] != '`')
		return;

	// if we have odd number of backticks - extend expression to include last backtick also
	auto iBackticks = count_of ( VecTraits_T<const char> { m_pBuf + pExpr->m_iStart, pExpr->m_iEnd-pExpr->m_iStart }, [](const char c) { return c=='`';} );
	if ( iBackticks & 1 )
		++pExpr->m_iEnd;
}

static Aggr_e ToExtendedAggr ( ESphAggrFunc eAggrFunc )
{
	switch ( eAggrFunc )
	{
	case SPH_AGGR_MIN: return Aggr_e::MIN;
	case SPH_AGGR_MAX: return Aggr_e::MAX;
	case SPH_AGGR_SUM: return Aggr_e::SUM;
	case SPH_AGGR_AVG: return Aggr_e::AVG;
	case SPH_AGGR_PERCENTILES: return Aggr_e::PERCENTILES;
	case SPH_AGGR_PERCENTILE_RANKS: return Aggr_e::PERCENTILE_RANKS;
	case SPH_AGGR_MAD: return Aggr_e::MAD;
	default: return Aggr_e::NONE;
	}
}

static bool ParseCompressionOption ( const CSphNamedVariant & tOpt, float & fCompression, CSphString & sError )
{
	if ( tOpt.m_eType==VariantType_e::BIGINT )
		fCompression = (float)tOpt.m_iValue;
	else if ( tOpt.m_eType==VariantType_e::FLOAT )
		fCompression = tOpt.m_fValue;
	else
	{
		sError.SetSprintf ( "option '%s' should be numeric", tOpt.m_sKey.cstr() );
		return false;
	}

	if ( fCompression<=0.0f )
	{
		sError.SetSprintf ( "option '%s' should be positive", tOpt.m_sKey.cstr() );
		return false;
	}

	return true;
}

static bool ParseFloatCsvOption ( const CSphNamedVariant & tOpt, CSphVector<float> & dOut, bool bCheckRange, CSphString & sError )
{
	if ( tOpt.m_eType!=VariantType_e::STRING )
	{
		sError.SetSprintf ( "option '%s' should be a comma-separated string", tOpt.m_sKey.cstr() );
		return false;
	}

	StrVec_t dVals;
	sphSplit ( dVals, tOpt.m_sValue.cstr(), "," );
	dOut.Resize ( 0 );
	dOut.Reserve ( dVals.GetLength() );
	for ( auto & sVal : dVals )
	{
		sVal.Trim();
		if ( sVal.IsEmpty() )
			continue;

		char * pEnd = nullptr;
		double fVal = strtod ( sVal.cstr(), &pEnd );
		if ( pEnd==sVal.cstr() || ( pEnd && *pEnd ) )
		{
			sError.SetSprintf ( "option '%s' has invalid number '%s'", tOpt.m_sKey.cstr(), sVal.cstr() );
			return false;
		}

		if ( bCheckRange && ( fVal<0.0 || fVal>100.0 ) )
		{
			sError.SetSprintf ( "option '%s' values should be within [0,100]", tOpt.m_sKey.cstr() );
			return false;
		}

		dOut.Add ( (float)fVal );
	}

	if ( dOut.IsEmpty() )
	{
		sError.SetSprintf ( "option '%s' can not be empty", tOpt.m_sKey.cstr() );
		return false;
	}

	return true;
}

static bool ParseDoubleCsvOption ( const CSphNamedVariant & tOpt, CSphVector<double> & dOut, CSphString & sError )
{
	if ( tOpt.m_eType!=VariantType_e::STRING )
	{
		sError.SetSprintf ( "option '%s' should be a comma-separated string", tOpt.m_sKey.cstr() );
		return false;
	}

	StrVec_t dVals;
	sphSplit ( dVals, tOpt.m_sValue.cstr(), "," );
	dOut.Resize ( 0 );
	dOut.Reserve ( dVals.GetLength() );
	for ( auto & sVal : dVals )
	{
		sVal.Trim();
		if ( sVal.IsEmpty() )
			continue;

		char * pEnd = nullptr;
		double fVal = strtod ( sVal.cstr(), &pEnd );
		if ( pEnd==sVal.cstr() || ( pEnd && *pEnd ) )
		{
			sError.SetSprintf ( "option '%s' has invalid number '%s'", tOpt.m_sKey.cstr(), sVal.cstr() );
			return false;
		}

		dOut.Add ( fVal );
	}

	if ( dOut.IsEmpty() )
	{
		sError.SetSprintf ( "option '%s' can not be empty", tOpt.m_sKey.cstr() );
		return false;
	}

	return true;
}

static void ApplyDefaultPercentiles ( CSphVector<float> & dPercents )
{
	static const float dDefaults[] = { 1.f, 5.f, 25.f, 50.f, 75.f, 95.f, 99.f };
	dPercents.Resize ( 0 );
	dPercents.Reserve ( (int)( sizeof ( dDefaults ) / sizeof ( dDefaults[0] ) ) );
	for ( float fVal : dDefaults )
		dPercents.Add ( fVal );
}

void SqlParser_c::AddItem ( SqlNode_t * pExpr, ESphAggrFunc eAggrFunc, SqlNode_t * pStart, SqlNode_t * pEnd )
{
	CSphQueryItem & tItem = m_pQuery->m_dItems.Add();
	FixupLastBacktick ( pExpr );
	tItem.m_sExpr.SetBinary ( m_pBuf + pExpr->m_iStart, pExpr->m_iEnd - pExpr->m_iStart );
	sphColumnToLowercase ( const_cast<char *>( tItem.m_sExpr.cstr() ) );
	if ( tItem.m_sExpr=="schema()" )	// MySQL has both names; SCHEMA is not a function name, a column may have it
		tItem.m_sExpr = "database()";
	tItem.m_eAggrFunc = eAggrFunc;
	tItem.m_tAggrSettings.m_eAggrFunc = ToExtendedAggr ( eAggrFunc );
	AutoAlias ( tItem, pStart?pStart:pExpr, pEnd?pEnd:pExpr );
}

// a string constant as a column: its value and the column name keep the case which the client typed
void SqlParser_c::AddStringItem ( const SqlNode_t & tValue )
{
	CSphQueryItem & tItem = m_pQuery->m_dItems.Add();
	ToString ( tItem.m_sExpr, tValue );
	tItem.m_sAlias = tItem.m_sExpr;
	tItem.m_eAggrFunc = SPH_AGGR_NONE;
	SqlNode_t tBounds = tValue;
	SetSelect ( &tBounds );
}

void SqlParser_c::BeginGroupConcatOrder ()
{
	m_tGroupConcat = GroupConcatSettings_t();
}

void SqlParser_c::AddGroupConcatPlainItem ( SqlNode_t * pExpr, const SqlNode_t & tSeparator, SqlNode_t * pStart, SqlNode_t * pEnd )
{
	AddItem ( pExpr, SPH_AGGR_CAT, pStart, pEnd );
	m_pQuery->m_dItems.Last().m_tAggrSettings.m_tGroupConcat.m_sSeparator = ToStringUnescape ( tSeparator );
}

void SqlParser_c::BeginOrderBy ()
{
	m_pQuery->m_dOrderByItems.Reset();
	m_bCollectOrderBy = true;
}

void SqlParser_c::AddOrderByItem ( const SqlNode_t & tExpr )
{
	if ( !m_bCollectOrderBy )
		return;

	ToString ( m_pQuery->m_dOrderByItems.Add(), tExpr );
}

void SqlParser_c::AddGroupConcatOrder ( const SqlNode_t & tExpr, bool bDesc )
{
	GroupConcatOrderItem_t & tOrder = m_tGroupConcat.m_dOrder.Add();
	ToString ( tOrder.m_sExpr, tExpr );
	tOrder.m_bDesc = bDesc;

	StringBuilder_c sOrder;
	if ( !m_tGroupConcat.m_sOrderBy.IsEmpty() )
		sOrder << m_tGroupConcat.m_sOrderBy << ", ";
	sOrder << tOrder.m_sExpr << ( bDesc ? " desc" : " asc" );
	sOrder.MoveTo ( m_tGroupConcat.m_sOrderBy );
}

void SqlParser_c::SetGroupConcatSeparator ( const SqlNode_t & tSeparator )
{
	m_tGroupConcat.m_sSeparator = ToStringUnescape ( tSeparator );
}

bool SqlParser_c::AddGroupConcatItem ( SqlNode_t * pExpr, const SqlNode_t & tLimit, SqlNode_t * pStart, SqlNode_t * pEnd )
{
	const int64_t iLimit = tLimit.GetValueInt();
	if ( iLimit<0 || iLimit>INT_MAX )
	{
		yyerror ( this, "GROUP_CONCAT LIMIT is out of range [0..2147483647]" );
		return false;
	}

	if ( m_tGroupConcat.m_dOrder.IsEmpty() )
	{
		yyerror ( this, "GROUP_CONCAT ORDER BY list can not be empty" );
		return false;
	}

	AddItem ( pExpr, SPH_AGGR_CAT, pStart, pEnd );
	m_tGroupConcat.m_iLimit = (int)iLimit;
	m_pQuery->m_dItems.Last().m_tAggrSettings.m_tGroupConcat = std::move ( m_tGroupConcat );
	return true;
}

// the columns are resolved once the whole statement is parsed: a FROM alias is known before the clauses that use it
void SqlParser_c::SetTableAlias ( const SqlNode_t & tAlias )
{
	ToString ( m_pStmt->m_sTableAlias, tAlias );
	m_pStmt->m_sTableAlias.ToLower();
}

bool SqlParser_c::AddExtendedAggrItem ( SqlNode_t * pExpr, ESphAggrFunc eAggrFunc, SqlNode_t * pStart, SqlNode_t * pEnd, const CSphVector<CSphNamedVariant> * pOpts )
{
	AddItem ( pExpr, eAggrFunc, pStart, pEnd );
	CSphQueryItem & tItem = m_pQuery->m_dItems.Last();
	AggrSettings_t & tAggr = tItem.m_tAggrSettings;
	CSphString sError;

	if ( eAggrFunc==SPH_AGGR_PERCENTILES )
	{
		ApplyDefaultPercentiles ( tAggr.m_tPercentiles.m_dPercents );
		tAggr.m_tPercentiles.m_bKeyed = true;
		tItem.m_fTdigestCompression = tAggr.m_tPercentiles.m_fCompression;
	}
	else if ( eAggrFunc==SPH_AGGR_PERCENTILE_RANKS )
	{
		tAggr.m_tPercentileRanks.m_bKeyed = true;
		tItem.m_fTdigestCompression = tAggr.m_tPercentileRanks.m_fCompression;
	}
	else if ( eAggrFunc==SPH_AGGR_MAD )
	{
		tItem.m_fTdigestCompression = tAggr.m_tMad.m_fCompression;
	}

	if ( pOpts )
	{
		for ( const auto & tOpt : *pOpts )
		{
			if ( tOpt.m_sKey=="compression" )
			{
				float fCompression = tItem.m_fTdigestCompression;
				if ( !ParseCompressionOption ( tOpt, fCompression, sError ) )
					goto failed;

				tItem.m_fTdigestCompression = fCompression;
				switch ( eAggrFunc )
				{
				case SPH_AGGR_PERCENTILES: tAggr.m_tPercentiles.m_fCompression = fCompression; break;
				case SPH_AGGR_PERCENTILE_RANKS: tAggr.m_tPercentileRanks.m_fCompression = fCompression; break;
				case SPH_AGGR_MAD: tAggr.m_tMad.m_fCompression = fCompression; break;
				default: break;
				}
				continue;
			}

			if ( tOpt.m_sKey=="keyed" )
			{
				sError.SetSprintf ( "option '%s' is not supported in SphinxQL for this aggregate (output is always keyed)", tOpt.m_sKey.cstr() );
				goto failed;
			}

			if ( tOpt.m_sKey=="values" )
			{
				if ( eAggrFunc==SPH_AGGR_PERCENTILES )
				{
					if ( !ParseFloatCsvOption ( tOpt, tAggr.m_tPercentiles.m_dPercents, true, sError ) )
						goto failed;
				}
				else if ( eAggrFunc==SPH_AGGR_PERCENTILE_RANKS )
				{
					if ( !ParseDoubleCsvOption ( tOpt, tAggr.m_tPercentileRanks.m_dValues, sError ) )
						goto failed;
				}
				else
				{
					sError.SetSprintf ( "option '%s' is not supported by this aggregate", tOpt.m_sKey.cstr() );
					goto failed;
				}
				continue;
			}

			sError.SetSprintf ( "unknown aggregate option '%s'", tOpt.m_sKey.cstr() );
			goto failed;
		}
	}

	if ( eAggrFunc==SPH_AGGR_PERCENTILE_RANKS && tAggr.m_tPercentileRanks.m_dValues.IsEmpty() )
	{
		sError = "percentile_ranks requires option values='v1,v2,...'";
		goto failed;
	}

	return true;

failed:
	yyerror ( this, sError.cstr() );
	return false;
}

bool SqlParser_c::AddItem ( const char * pToken, SqlNode_t * pStart, SqlNode_t * pEnd )
{
	CSphQueryItem & tItem = m_pQuery->m_dItems.Add();
	tItem.m_sExpr = pToken;
	tItem.m_eAggrFunc = SPH_AGGR_NONE;
	sphColumnToLowercase ( const_cast<char *>( tItem.m_sExpr.cstr() ) );
	AutoAlias ( tItem, pStart, pEnd );
	return SetNewSyntax();
}

bool SqlParser_c::AddCount ()
{
	CSphQueryItem & tItem = m_pQuery->m_dItems.Add();
	tItem.m_sExpr = tItem.m_sAlias = "count(*)";
	tItem.m_eAggrFunc = SPH_AGGR_NONE;
	return SetNewSyntax();
}

void SqlParser_c::AddGroupBy ( const SqlNode_t & tGroupBy )
{
	if ( m_pQuery->m_sGroupBy.IsEmpty() )
	{
		m_pQuery->m_eGroupFunc = SPH_GROUPBY_ATTR;
		m_pQuery->m_sGroupBy.SetBinary ( m_pBuf + tGroupBy.m_iStart, tGroupBy.m_iEnd - tGroupBy.m_iStart );
		sphColumnToLowercase ( const_cast<char *>( m_pQuery->m_sGroupBy.cstr() ) );
	} else
	{
		m_pQuery->m_eGroupFunc = SPH_GROUPBY_MULTIPLE;
		CSphString sTmp;
		sTmp.SetBinary ( m_pBuf + tGroupBy.m_iStart, tGroupBy.m_iEnd - tGroupBy.m_iStart );
		sphColumnToLowercase ( const_cast<char *>( sTmp.cstr() ) );
		m_pQuery->m_sGroupBy.SetSprintf ( "%s, %s", m_pQuery->m_sGroupBy.cstr(), sTmp.cstr() );
	}
}


bool SqlParser_c::SetGroupbyLimit ( int64_t iLimit )
{
	if ( iLimit>INT_MAX )
	{
		CSphString sError;
		sError.SetSprintf ( "group by limit out of bounds (limit=" INT64_FMT ")", iLimit );
		yyerror ( this, sError.cstr() );
		return false;
	}

	m_pQuery->m_iGroupbyLimit = (int)iLimit;
	return true;
}

static void ResolveTableAlias ( CSphString & sExpr, const CSphString & sAlias, const CSphString & sTable );
static bool IsJoinedColumn ( const CSphQuery & tQuery, const CSphString & sColumn );

// for names of one column: in alias.`column` the lexer keeps the backticks, or some of them
static void RemoveBackticks ( CSphString & sName )
{
	if ( !sName.cstr() || !strchr ( sName.cstr(), '`' ) )
		return;

	StringBuilder_c sResult;
	for ( const char * p = sName.cstr(); *p; ++p )
		if ( *p!='`' )
			sResult.AppendRawChunk ( { p, 1 } );
	sName = sResult.cstr();
}


bool SqlParser_c::AddDistinct ( SqlNode_t * pNewExpr, SqlNode_t * pStart, SqlNode_t * pEnd )
{
	CSphString sDistinct;
	ToString ( sDistinct, *pNewExpr );
	RemoveBackticks ( sDistinct );

	// ORDER BY may name the column with the table alias and the select list without it, or the other way round
	CSphString sNew = sDistinct, sPrevious = m_pQuery->m_sGroupDistinct;
	if ( !m_pStmt->m_sTableAlias.IsEmpty() )
	{
		ResolveTableAlias ( sNew, m_pStmt->m_sTableAlias, CSphString() );
		ResolveTableAlias ( sPrevious, m_pStmt->m_sTableAlias, CSphString() );
	}
	if ( !sPrevious.IsEmpty() && sPrevious!=sNew )
	{
		yyerror ( this, "too many COUNT(DISTINCT) clauses" );
		return false;
	}

	m_pQuery->m_sGroupDistinct = sDistinct;
	return AddItem ( "@distinct", pStart, pEnd );
}

void SqlParser_c::AddDistinct ( SqlNode_t * pNewExpr )
{
	if ( !pNewExpr )
	{
		m_pQuery->m_sGroupDistinct = "id";
	}
	else
	{
		ToString ( m_pQuery->m_sGroupDistinct, *pNewExpr );
		sphColumnToLowercase ( const_cast<char *>( m_pQuery->m_sGroupDistinct.cstr() ) );
	}
}

bool SqlParser_c::AddDistinctSort ( SqlNode_t * pNewExpr, SqlNode_t * pStart, SqlNode_t * pEnd, bool bSortAsc )
{
	if ( !AddDistinct ( pNewExpr, pStart, pEnd ) )
		return false;

	m_pQuery->m_sOrderBy.SetSprintf ( "@distinct %s", ( bSortAsc ? "asc" : "desc" ) );
	m_pQuery->m_bExplicitOrderBy = true;
	m_pQuery->m_dOrderByItems.Reset();
	m_pQuery->m_dOrderByItems.Add ( "@distinct" );
	return true;
}

bool SqlParser_c::MaybeAddFacetDistinct()
{
	if ( m_pQuery->m_sGroupDistinct.IsEmpty() )
		return true;

	// distinct could be already added by order by
	if ( m_pQuery->m_dItems.Contains ( bind ( &CSphQueryItem::m_sExpr ), "@distinct" ) )
		return true;

	CSphQueryItem tItem;
	tItem.m_sExpr = "@distinct";
	tItem.m_eAggrFunc = SPH_AGGR_NONE;
	tItem.m_sAlias.SetSprintf ( "count(distinct %s)", m_pQuery->m_sGroupDistinct.cstr() );

	int iCountPos = m_pQuery->m_dItems.GetFirst ( [] ( const CSphQueryItem & tElem ) { return ( tElem.m_sExpr=="count(*)" ); });
	if ( iCountPos==-1 )
	{
		yyerror ( this, "can not find COUNT clause" );
		return false;
	}

	m_pQuery->m_dItems.Insert ( iCountPos, tItem );

	return SetNewSyntax();
}


bool SqlParser_c::SetupFacetStmt()
{
	m_pStmt->m_eStmt = STMT_FACET;
	if ( m_pQuery->m_sFacetBy.IsEmpty() )
	{
		m_pQuery->m_sFacetBy = m_pQuery->m_sGroupBy;
		AddCount();
	}

	return MaybeAddFacetDistinct();
}


void SqlParser_c::AddFacetFilterAttr ( const SqlNode_t & tAttr )
{
	ToString ( m_pQuery->m_tFacetFilter.m_dAttrs.Add(), tAttr );
}


void SqlParser_c::SetFacetFilterClause ( FacetFilterClause_e eClause )
{
	m_pQuery->m_tFacetFilter.m_eClause = eClause;
}


void SqlParser_c::SetFacetZeroes ()
{
	m_pQuery->m_tFacetFilter.m_bZeroes = true;
}


bool SqlParser_c::SetFacetFilterMode ( const SqlNode_t & tMode )
{
	CSphString sMode;
	ToString ( sMode, tMode );
	sMode.ToLower();

	if ( sMode=="strict" )
		m_pQuery->m_tFacetFilter.m_tMode = FacetFilterMode_e::Strict;
	else if ( sMode=="auto" )
		m_pQuery->m_tFacetFilter.m_tMode = FacetFilterMode_e::Auto;
	else if ( sMode=="max" )
		m_pQuery->m_tFacetFilter.m_tMode = FacetFilterMode_e::Max;
	else
	{
		m_pParseError->SetSprintf ( "unknown FACET mode '%s' (supported: strict, auto, max)", sMode.cstr() );
		return false;
	}

	return true;
}


bool SqlParser_c::AddSchemaItem ( YYSTYPE * pNode )
{
	assert ( m_pStmt );
	CSphString sItem;
	sItem.SetBinary ( m_pBuf + pNode->m_iStart, pNode->m_iEnd - pNode->m_iStart );
	return m_pStmt->AddSchemaItem ( sItem.cstr() );
}


void SqlParser_c::AddQuotedSchemaItem ( const SqlNode_t & tNode )
{
	m_bQuotedColumns = true;
	m_pStmt->AddSchemaItem ( ToStringUnescape ( tNode ).cstr() );
}


bool SqlParser_c::SetMatch ( const YYSTYPE & tValue )
{
	if ( m_bMatchClause )
	{
		yyerror ( this, "too many MATCH() clauses" );
		return false;
	}

	m_bMatchClause = true;
	m_pQuery->m_sQuery = ToStringUnescape ( tValue );
	m_pQuery->m_sRawQuery = m_pQuery->m_sQuery;
	m_eLastWhereItem = LastWhereItem_e::MATCH;
	m_iLastWhereItemKnn = -1;
	return true;
}


bool SqlParser_c::AddMatch ( const SqlNode_t & tValue, const SqlNode_t & tIndex )
{
	// so the index from tIndex is either in m_pQuery->m_sIndexes OR equal to m_pQuery->m_sJoinIdx
	// check it!
	StrVec_t dQueryIndexes;
	ParseIndexList ( m_pQuery->m_sIndexes, dQueryIndexes );
	CSphString sMatchIndex;
	ToString ( sMatchIndex, tIndex );
	if ( !m_pStmt->m_sTableAlias.IsEmpty() && !strcasecmp ( sMatchIndex.scstr(), m_pStmt->m_sTableAlias.cstr() ) )
		sMatchIndex = m_pQuery->m_sIndexes;

	CSphString sError;
	if ( dQueryIndexes.any_of ( [&sMatchIndex]( const CSphString & sIndex ){ return sIndex==sMatchIndex; } ) )
	{
		if ( m_bMatchClause )
		{
			sError.SetSprintf ( "Multiple MATCH() clauses for table '%s' found", sMatchIndex.cstr() );
			yyerror ( this, sError.cstr() );
			return false;
		}

		// it's a plain match() on othe left index
		m_pQuery->m_sQuery = ToStringUnescape(tValue);
		m_pQuery->m_sRawQuery = m_pQuery->m_sQuery;

		m_bMatchClause = true;
		m_eLastWhereItem = LastWhereItem_e::MATCH;
		m_iLastWhereItemKnn = -1;
	}
	else if ( m_pQuery->m_sJoinIdx.Length() && m_pQuery->m_sJoinIdx==sMatchIndex )
	{
		if ( m_bJoinMatchClause )
		{
			sError.SetSprintf ( "Multiple MATCH() clauses for table '%s' found", sMatchIndex.cstr() );
			yyerror ( this, sError.cstr() );
			return false;
		}

		m_pQuery->m_sJoinQuery = ToStringUnescape(tValue);

		m_bJoinMatchClause = true;
		m_eLastWhereItem = LastWhereItem_e::NONE;
		m_iLastWhereItemKnn = -1;
	}
	else
	{
		sError.SetSprintf ( "Unknown table '%s' found in MATCH() clause", sMatchIndex.cstr() );
		yyerror ( this, sError.cstr() );
		return false;
	}

	return true;
}


static bool ParseKNNOption ( const CSphNamedVariant & tOpt, KnnSearchSettings_t & tKNN )
{
	CSphString sName = tOpt.m_sKey;
	sName.ToLower();
	if ( sName=="ef" )
	{
		if ( tOpt.m_eType!=VariantType_e::BIGINT )
			return false;

		if ( tOpt.m_iValue < 0 || tOpt.m_iValue > INT_MAX )
			return false;

		tKNN.m_iEf = (int)tOpt.m_iValue;
		return true;
	}
	else if ( sName=="oversampling" )
	{
		if ( tOpt.m_eType!=VariantType_e::FLOAT )
			return false;

		if ( tOpt.m_fValue < 1.0f )
			return false;

		tKNN.m_fOversampling = tOpt.m_fValue;
		return true;
	}
	else if ( sName=="rescore" )
	{
		if ( tOpt.m_eType!=VariantType_e::BIGINT )
			return false;

		tKNN.m_bRescore = !!tOpt.m_iValue;
		return true;
	}
	else if ( sName=="prefilter" )
	{
		if ( tOpt.m_eType!=VariantType_e::BIGINT )
			return false;

		tKNN.m_bPrefilter = !!tOpt.m_iValue;
		return true;
	}
	else if ( sName=="fullscan" )
	{
		if ( tOpt.m_eType!=VariantType_e::BIGINT )
			return false;

		tKNN.m_bFullscan = !!tOpt.m_iValue;
		return true;
	}
	else if ( sName=="early_termination" )
	{
		if ( tOpt.m_eType!=VariantType_e::BIGINT )
			return false;

		tKNN.m_eTerminationPolicy = tOpt.m_iValue ? knn::HNSWTerminationPolicy_e::QUANTILE : knn::HNSWTerminationPolicy_e::NONE;
		return true;
	}
	else if ( sName=="k" )
	{
		if ( tOpt.m_eType!=VariantType_e::BIGINT || tOpt.m_iValue<INT_MIN || tOpt.m_iValue>INT_MAX )
			return false;

		tKNN.m_iK = (int)tOpt.m_iValue;
		return true;
	}

	return false;
}


bool SqlParser_c::SetKNN ( const SqlNode_t & tAttr, const SqlNode_t & tK, const SqlNode_t & tValues, const CSphVector<CSphNamedVariant> * pOpts, bool bAutoEmb )
{
	int64_t iK = tK.GetValueInt();
	if ( iK <= 0 )
	{
		yyerror ( this, "k parameter must be positive" );
		return false;
	}

	if ( iK > INT_MAX )
	{
		CSphString sError;
		sError.SetSprintf ( "k out of bounds (k=" INT64_FMT ")", iK );
		yyerror ( this, sError.cstr() );
		return false;
	}

	return SetKNN ( tAttr, (int)iK, tValues, pOpts, bAutoEmb );
}


bool SqlParser_c::SetKNN ( const SqlNode_t & tAttr, const SqlNode_t & tValues, const CSphVector<CSphNamedVariant> * pOpts, bool bAutoEmb )
{
	return SetKNN ( tAttr, -1, tValues, pOpts, bAutoEmb );
}


bool SqlParser_c::SetKNN ( const SqlNode_t & tAttr, int iK, const SqlNode_t & tValues, const CSphVector<CSphNamedVariant> * pOpts, bool bAutoEmb )
{
	auto & tKNN = m_pQuery->m_dKnnSettings.Add();

	tKNN.m_iK = iK;

	ToString ( tKNN.m_sAttr, tAttr );

	if ( pOpts )
		for ( auto & i : *pOpts )
			if ( !ParseKNNOption ( i, tKNN ) )
			{
				CSphString sError;
				sError.SetSprintf ( "Unable to parse KNN option '%s'", i.m_sKey.cstr() );
				yyerror ( this, sError.cstr() );
				return false;
			}

	if ( bAutoEmb )
	{
		CSphString sEmb;
		ToString ( sEmb, tValues ).Unquote();
		tKNN.m_sEmbStr = sEmb;
	}
	else
	{
		if ( tValues.m_iValues>=0 )
		{
			const auto & dValues = GetMvaVec ( tValues.m_iValues );
			tKNN.m_dVec.Reserve ( dValues.GetLength() );
			for ( const auto & i : dValues )
				tKNN.m_dVec.Add( i.m_fValue );
		}
	}

	m_eLastWhereItem = LastWhereItem_e::KNN;
	m_iLastWhereItemKnn = m_pQuery->m_dKnnSettings.GetLength() - 1;

	return true;
}


bool SqlParser_c::SetKNNByDocId ( const SqlNode_t & tAttr, const SqlNode_t & tK, const SqlNode_t & tDocId, const CSphVector<CSphNamedVariant> * pOpts )
{
	SqlNode_t tNoValues;
	tNoValues.m_iValues = -1;
	if ( !SetKNN ( tAttr, tK, tNoValues, pOpts, false ) )
		return false;

	m_pQuery->m_dKnnSettings.Last().m_tDocId = tDocId.m_bNegative ? tDocId.GetValueInt() : (DocID_t)tDocId.GetValueUint();
	return true;
}


bool SqlParser_c::SetHybridMatch ( const SqlNode_t & tText, const SqlNode_t & tAttr, const CSphVector<CSphNamedVariant> * pOpts )
{
	if ( !SetMatch ( tText ) )
		return false;

	if ( !SetKNN ( tAttr, tText, pOpts, true ) )
		return false;

	m_pQuery->m_bHybridSearch = true;
	return true;
}


bool SqlParser_c::SetHybridMatch ( const SqlNode_t & tText, const CSphVector<CSphNamedVariant> * pOpts )
{
	if ( !SetMatch ( tText ) )
		return false;

	// KNN attr will be resolved later from the index schema (first float_vector with auto-embeddings)
	auto & tKNN = m_pQuery->m_dKnnSettings.Add();
	tKNN.m_iK = -1;

	CSphString sEmb;
	ToString ( sEmb, tText ).Unquote();
	tKNN.m_sEmbStr = sEmb;

	if ( pOpts )
		for ( auto & i : *pOpts )
			if ( !ParseKNNOption ( i, tKNN ) )
			{
				CSphString sError;
				sError.SetSprintf ( "Unable to parse KNN option '%s'", i.m_sKey.cstr() );
				yyerror ( this, sError.cstr() );
				return false;
			}

	m_eLastWhereItem = LastWhereItem_e::KNN;
	m_iLastWhereItemKnn = m_pQuery->m_dKnnSettings.GetLength() - 1;
	m_pQuery->m_bHybridSearch = true;
	return true;
}


void SqlParser_c::AliasLastWhereItem ( const SqlNode_t & tAlias )
{
	CSphString sAlias;
	ToString ( sAlias, tAlias );
	sAlias.ToLower();

	if ( m_eLastWhereItem==LastWhereItem_e::KNN && m_iLastWhereItemKnn>=0 && m_iLastWhereItemKnn<m_pQuery->m_dKnnSettings.GetLength() )
		m_pQuery->m_dKnnSettings[m_iLastWhereItemKnn].m_sAlias = sAlias;
	else if ( m_eLastWhereItem==LastWhereItem_e::MATCH )
		m_pQuery->m_tHybridSettings.m_sMatchAlias = sAlias;

	m_eLastWhereItem = LastWhereItem_e::NONE;
	m_iLastWhereItemKnn = -1;
}


void SqlParser_c::AddConst ( int iList, const YYSTYPE& tValue )
{
	CSphVector<CSphNamedVariant> & dVec = GetNamedVec(iList);

	auto & tAdded = dVec.Add();
	ToString ( tAdded.m_sKey, tValue ).ToLower();

	if ( tValue.m_iType == (int)VariantType_e::STRING )
	{
		// string value positions stored in m_iValues/m_iParsedOp by the grammar
		SqlNode_t tStrNode;
		tStrNode.m_iStart = tValue.m_iValues;
		tStrNode.m_iEnd = tValue.m_iParsedOp;
		tAdded.m_sValue = ToStringUnescape ( tStrNode );
		tAdded.m_eType = VariantType_e::STRING;
	}
	else
	{
		tAdded.m_iValue = tValue.GetValueInt();
		tAdded.m_fValue = tValue.GetValueFloat();
		tAdded.m_eType = tValue.m_bFloat ? VariantType_e::FLOAT : VariantType_e::BIGINT;
	}
}


void SqlParser_c::SetLocalStatement ( const YYSTYPE & tName )
{
	m_pStmt->m_eStmt = STMT_SET;
	m_pStmt->m_eSet = SET_LOCAL;
	ToString ( m_pStmt->m_sSetName, tName );
}

void SqlParser_c::SetLocalStatement ( const YYSTYPE & tName, const YYSTYPE & tValue )
{
	SetLocalStatement ( tName );
	ToString ( m_pStmt->m_sSetValue, tValue );

	CSphString sSetName = m_pStmt->m_sSetName;
	sSetName.ToLower();
	if ( sSetName=="bulk_import" )
	{
		ToString ( m_pStmt->m_sIndex, tValue ).Unquote();
		m_pStmt->m_sIndex.ToLower();
	}
}

// MySQL dumps save a system variable to a user variable, change it and restore it later; nothing to do for us
bool SqlParser_c::SaveSysvarToUservar ( const YYSTYPE & tName )
{
	if ( !GetString ( tName ).Begins ( "@" ) )
		return false;

	m_pStmt->m_eStmt = STMT_DUMMY;
	return true;
}

void SqlParser_c::SwapSubkeys ()
{
	m_pQuery->m_dIntSubkeys.SwapData ( m_pStmt->m_dIntSubkeys );
	m_pQuery->m_dStringSubkeys.SwapData ( m_pStmt->m_dStringSubkeys );
}

void SqlParser_c::AddComment ( const SqlNode_t* tNode )
{
	CSphString sComment;
	ToString ( sComment, *tNode );
	StrVec_t sParts;
	sphSplit ( sParts, sComment.cstr(), " " );
	for ( auto& sPart : sParts )
	{
		sPart.Trim();
		sPart.ToUpper();
		if ( sPart == "SQL_NO_CACHE" )
		{
			sphLogDebug ( "Found SQL_NO_CACHE, set limit=-1" );
			SetLimit ( 0, -1 );
		}
	}
}


// the SELECT which follows stores its source in place of the table to write, so keep that one aside
bool SqlParser_c::StartReplaceSelect()
{
	if ( m_pStmt->m_eStmt!=STMT_REPLACE )
		return false;

	m_sReplaceTarget = std::move ( m_pStmt->m_sIndex );
	m_pStmt->m_sIndex = "";
	m_dReplaceSubkeys.SwapData ( m_pStmt->m_dStringSubkeys );
	// a `cluster:` prefix of the source must not become the one written to
	m_sReplaceCluster = std::move ( m_pStmt->m_sCluster );
	m_pStmt->m_sCluster = "";
	// the SELECT is parsed as one: its WHERE must not take the rules of a partial replace
	m_pStmt->m_eStmt = STMT_SELECT;
	// tells a SELECT without LIMIT apart
	m_pQuery->m_iLimit = INT_MAX;
	return true;
}

void SqlParser_c::FinishReplaceSelect()
{
	m_pStmt->m_eStmt = STMT_REPLACE_SELECT;
	m_pStmt->m_sIndex = std::move ( m_sReplaceTarget );
	m_pStmt->m_dStringSubkeys.SwapData ( m_dReplaceSubkeys );
	m_pStmt->m_sCluster = std::move ( m_sReplaceCluster );
}

bool SqlParser_c::SetupScroll ( CSphString & sError )
{
	for ( auto & i : m_dStmt )
	{
		if ( i.m_eStmt!=STMT_SELECT )
			continue;

		if ( !::SetupScroll ( i.m_tQuery, sError ) )
			return false;
	}

	return true;
}


void SqlParser_c::GenericStatement ( SqlNode_t * pNode )
{
	SwapSubkeys();
	m_pStmt->m_iListStart = pNode->m_iStart;
	m_pStmt->m_iListEnd = pNode->m_iEnd;
	SetIndex ( *pNode );
}

void SqlParser_c::AddUpdatedAttr ( const SqlNode_t & tName, ESphAttr eType ) const
{
	CSphAttrUpdate & tUpd = m_pStmt->AttrUpdate();
	CSphString sAttr;
	TypedAttribute_t & tNew = tUpd.m_dAttributes.Add();
	tNew.m_sName = ToString ( sAttr, tName ).ToLower();
	tNew.m_eType = eType;
}


void SqlParser_c::UpdateMVAAttr ( const SqlNode_t & tName, const SqlNode_t & dValues )
{
	CSphAttrUpdate & tUpd = m_pStmt->AttrUpdate();
	ESphAttr eType = SPH_ATTR_UINT32SET;

	if ( dValues.m_iValues>=0 && GetMvaVec ( dValues.m_iValues ).GetLength ()>0 )
	{
		bool bHaveInt64 = false;
		bool bHaveFloat = false;
		const auto& dData = GetMvaVec ( dValues.m_iValues );
		for ( const auto& tValue : dData )
		{
			bHaveInt64 |= tValue.m_iValue > UINT_MAX;
			bHaveFloat |= tValue.m_bFloat;
		}

		eType = bHaveFloat ? SPH_ATTR_FLOAT_VECTOR : ( bHaveInt64 ? SPH_ATTR_INT64SET : SPH_ATTR_UINT32SET );

		tUpd.m_dPool.Add ( dData.GetLength()*2 );
		for ( const auto& tValue : dData )
		{
			if ( eType==SPH_ATTR_FLOAT_VECTOR )
				*((int64_t*)tUpd.m_dPool.AddN(2)) = sphF2DW ( tValue.m_fValue );
			else
				*((int64_t*)tUpd.m_dPool.AddN(2)) = tValue.m_iValue;
		}
	}
	else
	{
		// no values, means we should delete the attribute
		// we signal that to the update code by putting a single zero
		// to the values pool (meaning a zero-length MVA values list)
		tUpd.m_dPool.Add ( 0 );
	}

	AddUpdatedAttr ( tName, eType );
}


bool SqlParser_c::UpdateVecArrayAttr ( const SqlNode_t & tName, const SqlNode_t & dValues )
{
	CSphAttrUpdate & tUpd = m_pStmt->AttrUpdate();

	// empty literal [] deletes the value, same convention as () for a plain mva
	if ( dValues.m_iValues<0 || dValues.m_iGroupLens<0 )
	{
		tUpd.m_dPool.Add ( 0 );
		AddUpdatedAttr ( tName, SPH_ATTR_FLOAT_VECTOR_ARRAY );
		return true;
	}

	const auto & dGroupLens = GetGroupLensVec ( dValues.m_iGroupLens );
	const auto & dData = GetMvaVec ( dValues.m_iValues );

	CSphString sError;
	const int iDims = ValidateFloatVecArrayGroups ( dGroupLens, sError );
	if ( !sError.IsEmpty() )
	{
		*m_pParseError = sError;
		return false;
	}

	CSphVector<float> dFloats;
	dFloats.Reserve ( dData.GetLength() );
	for ( const auto & tValue : dData )
		dFloats.Add ( tValue.m_fValue );

	AppendFloatVecArrayToUpdatePool ( iDims, dFloats, tUpd.m_dPool );
	AddUpdatedAttr ( tName, SPH_ATTR_FLOAT_VECTOR_ARRAY );
	return true;
}


void SqlParser_c::UpdateStringAttr ( const SqlNode_t & tCol, const SqlNode_t & tStr )
{
	CSphAttrUpdate & tUpd = m_pStmt->AttrUpdate();

	auto sStr = ToStringUnescape ( tStr );

	int iLength = sStr.Length();
	tUpd.m_dPool.Add ( tUpd.m_dBlobs.GetLength() );
	tUpd.m_dPool.Add ( iLength );

	if ( iLength )
	{
		BYTE * pBlob = tUpd.m_dBlobs.AddN ( iLength+2 );	// a couple of extra \0 for json parser to be happy
		memcpy ( pBlob, sStr.cstr(), iLength );
		pBlob[iLength] = 0;
		pBlob[iLength+1] = 0;
	}

	AddUpdatedAttr ( tCol, SPH_ATTR_STRING );
}


CSphFilterSettings * SqlParser_c::AddFilter ( const SqlNode_t & tCol, ESphFilter eType )
{
	CSphString sCol;
	ToString ( sCol, tCol ); // do NOT lowercase just yet, might have to retain case for JSON cols

	FilterTreeItem_t & tElem = m_dFilterTree.Add();
	tElem.m_iFilterItem = m_pQuery->m_dFilters.GetLength();

	CSphFilterSettings * pFilter = m_bJoinParseMode ? &m_pQuery->m_dOnValueFilters.Add() : &m_pQuery->m_dFilters.Add();
	pFilter->m_sAttrName = sCol;
	pFilter->m_eType = eType;
	sphColumnToLowercase ( const_cast<char *>( pFilter->m_sAttrName.cstr() ) );
	// the filters of ON are on the joined table too, and its name is not known yet
	pFilter->m_bNumberStrings = !m_bJoinParseMode && IsNumberStringsFilter ( *m_pQuery, pFilter->m_sAttrName );
	return pFilter;
}


static void CopyValuesToFilter ( CSphFilterSettings * pFilter, const VecTraits_T<AttrValue_t> dValues )
{
	if ( !pFilter )
		return;

	auto & dFV = pFilter->m_dValues;
	dFV.Resize ( dValues.GetLength() );
	ARRAY_FOREACH ( i, dValues )
		dFV[i] = dValues[i].m_iValue;

	dFV.Uniq();
}


CSphFilterSettings * SqlParser_c::AddFilter ( const SqlNode_t & tCol, ESphFilter eType, int iValuesIdx )
{
	auto pFilter = AddFilter ( tCol, eType );
	auto& dValues = GetMvaVec (iValuesIdx);
	CopyValuesToFilter ( pFilter, dValues );
	return pFilter;
}


bool SqlParser_c::AddFloatRangeFilter ( const SqlNode_t & sAttr, float fMin, float fMax, bool bHasEqual, bool bExclude )
{
	CSphFilterSettings * pFilter = AddFilter ( sAttr, SPH_FILTER_FLOATRANGE );
	if ( !pFilter )
		return false;
	pFilter->m_fMinValue = fMin;
	pFilter->m_fMaxValue = fMax;
	pFilter->m_bHasEqualMin = bHasEqual;
	pFilter->m_bHasEqualMax = bHasEqual;
	pFilter->m_bExclude = bExclude;
	return true;
}

bool SqlParser_c::AddFloatFilterGreater ( const SqlNode_t & tAttr, float fVal, bool bHasEqual )
{
	CSphFilterSettings * pFilter = AddFilter ( tAttr, SPH_FILTER_FLOATRANGE );
	if ( !pFilter )
		return false;

	pFilter->m_fMaxValue = FLT_MAX;
	pFilter->m_fMinValue = fVal;
	pFilter->m_bHasEqualMin = bHasEqual;
	pFilter->m_bOpenRight = true;

	return true;
}

bool SqlParser_c::AddFloatFilterLesser ( const SqlNode_t & tAttr, float fVal, bool bHasEqual )
{
	CSphFilterSettings * pFilter = AddFilter ( tAttr, SPH_FILTER_FLOATRANGE );
	if ( !pFilter )
		return false;

	pFilter->m_fMinValue = -FLT_MAX;
	pFilter->m_fMaxValue = fVal;
	pFilter->m_bHasEqualMax = bHasEqual;
	pFilter->m_bOpenLeft = true;

	return true;
}

// SQL string literal as MySQL reads a LIKE pattern: '\%' and '\_' keep the backslash, the other escapes are resolved
static CSphString UnescapeLikePattern ( Str_t sLiteral )
{
	StringBuilder_c sPattern;
	const char * s = sLiteral.first + 1;
	const char * sMax = sLiteral.first + sLiteral.second - 1;
	while ( s<sMax )
	{
		if ( *s=='\\' && s[1]!='%' && s[1]!='_' )
		{
			char sEscape[] = { '\'', s[0], s[1], '\'' };
			sPattern << SqlUnescape ( sEscape, sizeof ( sEscape ) );
			s += 2;
		} else
			sPattern.AppendRawChunk ( { s++, 1 } );
	}
	return CSphString ( sPattern );
}


static CSphString LikeToRegex ( const CSphString & sPattern, bool bCaseSensitive )
{
	StringBuilder_c sRegex;
	sRegex << ( bCaseSensitive ? LIKE_PATTERN_START : LIKE_PATTERN_START_CI );
	for ( const char * s = sPattern.scstr(); *s; ++s )
	{
		bool bEscaped = *s=='\\' && s[1];
		if ( bEscaped )
			++s;

		if ( *s=='%' && !bEscaped )
			sRegex << ".*";
		else if ( *s=='_' && !bEscaped )
			sRegex << ".";
		else if ( *s=='\n' )
			sRegex << "\\n";
		else if ( *s=='\r' )
			sRegex << "\\r";
		else if ( *s=='\t' )
			sRegex << "\\t";
		else
		{
			if ( strchr ( "\\.+*?()|[]{}^$", *s ) )
				sRegex << "\\";
			sRegex.AppendRawChunk ( { s, 1 } );
		}
	}
	sRegex << "$";
	return CSphString ( sRegex );
}


// col LIKE 'pattern' is the same filter as REGEX(col,'...'), so agents need nothing new to run it
bool SqlParser_c::AddLikeFilter ( const SqlNode_t & tCol, const SqlNode_t & tPattern, bool bExclude )
{
	CSphFilterSettings * pFilter = AddFilter ( tCol, SPH_FILTER_EXPRESSION );
	bool bCaseSensitive = m_eCollation==SPH_COLLATION_LIBC_CS || m_eCollation==SPH_COLLATION_BINARY;
	CSphString sRegex = LikeToRegex ( UnescapeLikePattern ( GetStrt ( tPattern ) ), bCaseSensitive );

	EscapedStringBuilder_T<BaseQuotation_T<SqlQuotator_t>> sExpr;
	sExpr << LIKE_FILTER_PREFIX << pFilter->m_sAttrName.cstr() << ",";
	sExpr.FixupSpacedAndAppendEscaped ( sRegex.cstr() );
	sExpr << ")";
	pFilter->m_sAttrName = sExpr.cstr();
	pFilter->m_bExclude = bExclude;
	return true;
}


bool SqlParser_c::AddStringRangeFilter ( const SqlNode_t & tCol, const SqlNode_t & tMin, const SqlNode_t & tMax, bool bExclude )
{
	FilterNumber_t tLower, tUpper;
	auto fnParse = [this] ( const SqlNode_t & tNode, FilterNumber_t & tNumber )
	{
		// integer ranges are signed
		return ParseFilterNumber ( ToStringUnescape ( tNode ).cstr(), tNumber ) && !( tNumber.m_bInteger && !tNumber.m_bNegative && tNumber.m_iValue<0 );
	};
	if ( !fnParse ( tMin, tLower ) || !fnParse ( tMax, tUpper ) )
	{
		ProcessParsingError ( "BETWEEN accepts numbers only" );
		return false;
	}

	if ( tLower.m_bInteger && tUpper.m_bInteger )
		return AddIntRangeFilter ( tCol, tLower.m_iValue, tUpper.m_iValue, bExclude );

	return AddFloatRangeFilter ( tCol, tLower.m_fValue, tUpper.m_fValue, true, bExclude );
}

bool SqlParser_c::AddIntRangeFilter ( const SqlNode_t & sAttr, int64_t iMin, int64_t iMax, bool bExclude )
{
	CSphFilterSettings * pFilter = AddFilter ( sAttr, SPH_FILTER_RANGE );
	if ( !pFilter )
		return false;
	pFilter->m_iMinValue = iMin;
	pFilter->m_iMaxValue = iMax;
	pFilter->m_bExclude = bExclude;
	return true;
}

bool SqlParser_c::AddIntFilterGreater ( const SqlNode_t & tAttr, int64_t iVal, bool bHasEqual )
{
	CSphFilterSettings * pFilter = AddFilter ( tAttr, SPH_FILTER_RANGE );
	if ( !pFilter )
		return false;

	pFilter->m_iMaxValue = LLONG_MAX;
	pFilter->m_iMinValue = iVal;
	pFilter->m_bHasEqualMin = bHasEqual;
	pFilter->m_bOpenRight = true;

	return true;
}

bool SqlParser_c::AddIntFilterLesser ( const SqlNode_t & tAttr, int64_t iVal, bool bHasEqual )
{
	CSphFilterSettings * pFilter = AddFilter ( tAttr, SPH_FILTER_RANGE );
	if ( !pFilter )
		return false;

	pFilter->m_iMinValue = LLONG_MIN;
	pFilter->m_iMaxValue = iVal;
	pFilter->m_bHasEqualMax = bHasEqual;
	pFilter->m_bOpenLeft = true;

	return true;
}

bool SqlParser_c::AddUservarFilter ( const SqlNode_t & tCol, const SqlNode_t & tVar, bool bExclude )
{
	CSphFilterSettings * pFilter = AddFilter ( tCol, SPH_FILTER_USERVAR );
	if ( !pFilter )
		return false;

	CSphString & sUserVar = pFilter->m_dStrings.Add();
	ToString ( sUserVar, tVar ).ToLower();
	pFilter->m_bExclude = bExclude;
	return true;
}


bool SqlParser_c::AddStringFilter ( const SqlNode_t & tCol, const SqlNode_t & tVal, bool bExclude )
{
	CSphFilterSettings * pFilter = AddFilter ( tCol, SPH_FILTER_STRING );
	if ( !pFilter )
		return false;
	CSphString & sFilterString = pFilter->m_dStrings.Add();
	sFilterString = ToStringUnescape ( tVal );
	pFilter->m_bExclude = bExclude;
	return true;
}


// documents have no NULL values, so COALESCE(attr,'') is the attribute itself
bool SqlParser_c::AddCoalesceFilter ( const SqlNode_t & tName, const SqlNode_t & tCol, const SqlNode_t & tDefault, const SqlNode_t & tVal, bool bExclude )
{
	CSphString sName;
	ToString ( sName, tName );
	if ( strcasecmp ( sName.cstr(), "coalesce" ) )
	{
		CSphString sError;
		sError.SetSprintf ( "unknown function %s() in WHERE", sName.cstr() );
		yyerror ( this, sError.cstr() );
		return false;
	}

	if ( m_bJoinParseMode )
	{
		yyerror ( this, "COALESCE() is not supported in ON" );
		return false;
	}

	if ( !ToStringUnescape ( tDefault ).IsEmpty() )
	{
		yyerror ( this, "COALESCE() in WHERE supports only the empty string as the default: COALESCE(attr, '')" );
		return false;
	}

	if ( !AddStringFilter ( tCol, tVal, bExclude ) )
		return false;

	// but a missing JSON key is NULL, which COALESCE() turns into ''. Columns of the joined table handle NULL themselves
	CSphString sColumn = m_pQuery->m_dFilters.Last().m_sAttrName;
	if ( IsJoinedColumn ( *m_pQuery, sColumn ) || ToStringUnescape ( tVal ).IsEmpty()==bExclude )
		return true;

	// what is left of the name without the table tells a JSON key from a plain column
	ResolveTableAlias ( sColumn, m_pStmt->m_sTableAlias, CSphString() );
	if ( !m_pQuery->m_sJoinIdx.IsEmpty() )
		ResolveTableAlias ( sColumn, m_pQuery->m_sIndexes, CSphString() );
	if ( !strpbrk ( sColumn.cstr(), ".[" ) )
		return true;

	SqlNode_t tValue, tNull, tEither;
	SetOp ( tValue );
	if ( !AddNullFilter ( tCol, true ) )
		return false;

	SetOp ( tNull );
	FilterOr ( tEither, tValue, tNull );
	return true;
}


// reads 'NEAR((word1, word2), distance)' into the words and the distance
static bool ParseNear ( const char * szNear, CSphString ( &dWords )[2], int & iDistance )
{
	auto fnSkip = [&szNear] ( const char * szToken )
	{
		while ( sphIsSpace ( *szNear ) )
			++szNear;
		const size_t iLen = strlen ( szToken );
		if ( strncasecmp ( szNear, szToken, iLen ) )
			return false;
		szNear += iLen;
		return true;
	};

	auto fnWord = [&szNear, &fnSkip] ( CSphString & sWord )
	{
		fnSkip ( "" );
		const char * szStart = szNear;
		while ( *szNear && !sphIsSpace ( *szNear ) && !strchr ( ",()", *szNear ) )
			++szNear;
		sWord.SetBinary ( szStart, int ( szNear-szStart ) );
		return szNear>szStart;
	};

	if ( !fnSkip ( "near" ) || !fnSkip ( "(" ) || !fnSkip ( "(" ) || !fnWord ( dWords[0] ) || !fnSkip ( "," ) || !fnWord ( dWords[1] ) || !fnSkip ( ")" ) || !fnSkip ( "," ) )
		return false;

	fnSkip ( "" );
	char * pEnd = nullptr;
	iDistance = (int)strtol ( szNear, &pEnd, 10 );
	if ( pEnd==szNear || iDistance<=0 )
		return false;

	szNear = pEnd;
	return fnSkip ( ")" ) && fnSkip ( "" ) && !*szNear;
}


// a word of the document, not a part of the query syntax: operators are escaped, and keywords are recognized in upper case only
static CSphString QueryWord ( CSphString sWord )
{
	sWord.ToLower();
	StringBuilder_c sEscaped;
	for ( const char * pChar = sWord.cstr(); *pChar; ++pChar )
	{
		if ( (BYTE)*pChar<0x80 && !sphIsAlphaOnly ( (BYTE)*pChar ) )
			sEscaped.AppendRawChunk ( { "\\", 1 } );
		sEscaped.AppendRawChunk ( { pChar, 1 } );
	}
	return CSphString ( sEscaped.cstr() );
}


bool SqlParser_c::SetContains ( const SqlNode_t & tName, const SqlNode_t & tCol, const SqlNode_t & tNear )
{
	CSphString sName, sColumn;
	ToString ( sName, tName );
	ToString ( sColumn, tCol );
	if ( strcasecmp ( sName.cstr(), "contains" ) )
	{
		CSphString sError;
		sError.SetSprintf ( "unknown function %s() in WHERE", sName.cstr() );
		yyerror ( this, sError.cstr() );
		return false;
	}

	CSphString dWords[2];
	int iDistance = 0;
	if ( !ParseNear ( ToStringUnescape ( tNear ).scstr(), dWords, iDistance ) )
	{
		yyerror ( this, "CONTAINS() supports only 'NEAR((word1, word2), distance)'" );
		return false;
	}

	if ( m_bMatchClause )
	{
		yyerror ( this, "too many MATCH() clauses" );
		return false;
	}

	m_bMatchClause = true;
	sColumn.ToLower();
	m_pQuery->m_sContainsField = sColumn;
	m_pQuery->m_sQuery.SetSprintf ( "@%s %s NEAR/%d %s", sColumn.cstr(), QueryWord ( dWords[0] ).cstr(), iDistance, QueryWord ( dWords[1] ).cstr() );
	m_pQuery->m_sRawQuery = m_pQuery->m_sQuery;
	m_eLastWhereItem = LastWhereItem_e::MATCH;
	m_iLastWhereItemKnn = -1;
	return true;
}


void SqlParser_c::SetSelectDistinct ( const SqlNode_t & tDistinct )
{
	if ( m_pStmt->m_iSelectDistinct<0 )
		m_pStmt->m_iSelectDistinct = tDistinct.m_iStart;
}


// the error is the one of a grammar without SELECT DISTINCT
void SqlParser_c::RejectSelectDistinct ( int iStart )
{
	m_pLastTokenStart = m_pBuf + iStart;
	ProcessParsingError ( "syntax error, unexpected DISTINCT" );
}


// MySQL clients use SELECT DISTINCT on information_schema, it is GROUP BY over the selected columns
static void ApplySelectDistinct ( CSphQuery & tQuery )
{
	StringBuilder_c sGroupBy ( ", " );
	int iColumns = 0;
	for ( const CSphQueryItem & tItem : tQuery.m_dItems )
		if ( tItem.m_sExpr!="count(*)" && tItem.m_eAggrFunc==SPH_AGGR_NONE )
		{
			sGroupBy << tItem.m_sExpr;
			++iColumns;
		}

	// clients already rely on this column header
	CSphQueryItem & tFirst = tQuery.m_dItems.First();
	if ( tFirst.m_sAlias==tFirst.m_sExpr )
	{
		CSphString sColumn = tFirst.m_sExpr;
		sColumn.ToUpper();
		tFirst.m_sAlias.SetSprintf ( "DISTINCT %s", sColumn.cstr() );
	}

	tQuery.m_sGroupBy = sGroupBy.cstr();
	tQuery.m_eGroupFunc = iColumns>1 ? SPH_GROUPBY_MULTIPLE : SPH_GROUPBY_ATTR;
	// as for GROUP BY, the order of the result is the order of the groups
	tQuery.m_sGroupSortBy = tQuery.m_sOrderBy;
}


bool SqlParser_c::AddStringCmpFilter ( const SqlNode_t & tCol, const SqlNode_t & tVal, bool bExclude, EStrCmpDir eStrCmpDir )
{
	CSphFilterSettings * pFilter = AddFilter ( tCol, SPH_FILTER_STRING );
	if ( !pFilter )
		return false;
	CSphString & sFilterString = pFilter->m_dStrings.Add();
	sFilterString = ToStringUnescape ( tVal );
	pFilter->m_eStrCmpDir = eStrCmpDir;
	pFilter->m_bExclude = bExclude;
	return true;
}


CSphFilterSettings * SqlParser_c::AddValuesFilter ( const SqlNode_t & tCol, int iValuesIdx )
{
	CSphFilterSettings * pFilter = AddFilter ( tCol, SPH_FILTER_VALUES );
	auto & dValues = GetMvaVec ( iValuesIdx );
	CopyValuesToFilter ( pFilter, dValues );
	return pFilter;
}


void SqlParser_c::BeginDocidConstList ( const SqlNode_t & tCol )
{
	const Str_t sCol = GetStrt ( tCol );
	m_bCheckDocidConstList = StrEqN ( sCol, FROMS ( "id" ) ) || StrEqN ( sCol, FROMS ( "@id" ) );
	m_bInvalidDocidConstList = false;
}


void SqlParser_c::CheckDocidConstListItem ( uint64_t uValue, bool bNegative )
{
	if ( !m_bCheckDocidConstList )
		return;

	m_pStmt->m_bNegativeDocId |= bNegative;
	if ( !m_bInvalidDocidConstList )
		m_bInvalidDocidConstList = NumIsSaturated ( uValue, bNegative );
}


bool SqlParser_c::EndDocidConstList ()
{
	const bool bValid = !m_bInvalidDocidConstList;
	m_bCheckDocidConstList = false;
	m_bInvalidDocidConstList = false;
	return bValid;
}


bool SqlParser_c::AddStringListFilter ( const SqlNode_t & tCol, SqlNode_t & tVal, StrList_e eType, bool bInverse )
{
	CSphFilterSettings * pFilter = AddFilter ( tCol, SPH_FILTER_STRING_LIST );
	if ( !pFilter || tVal.m_iValues<0 )
		return false;

	auto & dValues = GetMvaVec ( tVal.m_iValues );
	pFilter->m_dStrings.Resize ( dValues.GetLength() );
	ARRAY_FOREACH ( i, ( dValues ) )
	{
		uint64_t uVal = dValues[i].m_iValue;
		int iOff = ( uVal>>32 );
		int iLen = ( uVal & 0xffffffff );
		pFilter->m_dStrings[i] = SqlUnescape ( m_pBuf + iOff, iLen );
	}
	tVal.m_iValues = -1;
	pFilter->m_bExclude = bInverse;
	assert ( pFilter->m_eMvaFunc == SPH_MVAFUNC_NONE ); // that is default for IN filter
	if ( eType==StrList_e::STR_ANY )
		pFilter->m_eMvaFunc = SPH_MVAFUNC_ANY;
	else if ( eType==StrList_e::STR_ALL )
		pFilter->m_eMvaFunc = SPH_MVAFUNC_ALL;
	return true;
}


bool SqlParser_c::AddNullFilter ( const SqlNode_t & tCol, bool bEqualsNull )
{
	CSphFilterSettings * pFilter = AddFilter ( tCol, SPH_FILTER_NULL );
	if ( !pFilter )
		return false;
	pFilter->m_bIsNull = bEqualsNull;
	return true;
}

bool SqlParser_c::AddHaving ()
{
     assert ( m_pQuery->m_dFilters.GetLength() );

	// COALESCE() of a JSON key makes two filters, but HAVING takes one
	if ( m_dFilterTree.GetLength() && m_dFilterTree.Last().m_iFilterItem<0 )
	{
		yyerror ( this, "HAVING does not support COALESCE() of a JSON key" );
		return false;
	}

     // The filter we are about to move to HAVING has index (length-1).
     // After Pop(), GetLength() equals that index.
     const int iExpectHavingIdx = m_pQuery->m_dFilters.GetLength() - 1;
     m_pQuery->m_tHaving = m_pQuery->m_dFilters.Pop();

     // FIX(#887): The filter tree still contains a leaf for the just-moved HAVING filter.
     // That leaf must be the *last* tree item and must reference the same filter index.
     if ( m_dFilterTree.GetLength() > 0 )
     {
         const int iLastFilterItem = m_dFilterTree.Last().m_iFilterItem;
         // Assert the tree's last leaf matches the moved filter.
         assert ( iLastFilterItem == iExpectHavingIdx && "HAVING leaf must be the last filter-tree item" );

         // Remove that dangling leaf so WHERE's CreateFilterTree() won't see an empty-name filter.
         if ( iLastFilterItem == iExpectHavingIdx )
             m_dFilterTree.Pop();
     }
     return true;
}


bool SqlParser_c::SetJoin ( const SqlNode_t & tIdx )
{
	// set default join mode
	if ( m_pQuery->m_eJoinType==JoinType_e::NONE )
		m_pQuery->m_eJoinType = JoinType_e::INNER;

	ToString ( m_pQuery->m_sJoinIdx, tIdx );
	return true;
}


bool SqlParser_c::AddOnFilter ( const SqlNode_t & tAttr1, const SqlNode_t & tAttr2, int iTypeCast )
{
	// WHERE table_schema = DATABASE(), a common condition of MySQL clients: the right side is not a column
	if ( !m_bJoinParseMode && iTypeCast<0 )
	{
		CSphString sCall;
		ToString ( sCall, tAttr2 ).ToLower();
		if ( sCall=="database()" || sCall=="schema()" )
		{
			CSphFilterSettings * pFilter = AddFilter ( tAttr1, SPH_FILTER_STRING );
			if ( !pFilter )
				return false;

			pFilter->m_dStrings.Add ( "Manticore" );
			return true;
		}
	}

	if ( !m_bJoinParseMode )
	{
		*m_pParseError = "Unable to parse join filter outside of JOIN ON clause";
		return false;
	}

	CSphString sAttr1, sAttr2;
	auto & tOn = m_pQuery->m_dOnFilters.Add();
	ToString ( sAttr1, tAttr1 );
	ToString ( sAttr2, tAttr2 );

	RemoveBackticks ( sAttr1 );
	RemoveBackticks ( sAttr2 );

	if ( !SplitJoinedAttrName ( sAttr1, tOn.m_sIdx1, tOn.m_sAttr1, m_pParseError ) )
		return false;

	if ( !SplitJoinedAttrName ( sAttr2, tOn.m_sIdx2, tOn.m_sAttr2, m_pParseError ) )
		return false;

	sphColumnToLowercase ( const_cast<char*>( tOn.m_sAttr1.cstr() ) );
	sphColumnToLowercase ( const_cast<char*>( tOn.m_sAttr2.cstr() ) );

	if ( iTypeCast==0 )
		tOn.m_eTypeCast1 = m_eJoinTypeCast;

	if ( iTypeCast==1 )
		tOn.m_eTypeCast2 = m_eJoinTypeCast;

	m_eJoinTypeCast = SPH_ATTR_NONE;

	return true;
}


void SqlParser_c::SetJoinType ( JoinType_e eType )
{
	m_pQuery->m_eJoinType = eType;
}


bool SqlParser_c::IsGoodSyntax()
{
	if ( ( m_uSyntaxFlags & 3 )!=3 )
		return true;
	yyerror ( this, "Mixing the old-fashion internal vars (@id, @count, @weight) with new acronyms like count(*), weight() is prohibited" );
	return false;
}


int SqlParser_c::AllocNamedVec ()
{
	// we only allow one such vector at a time, right now
	assert ( !m_bNamedVecBusy );
	m_bNamedVecBusy = true;
	m_dNamedVec.Resize ( 0 );
	return 0;
}

// limit and offset are int in CSphQuery, but come from the parser as int64; don't let them wrap around.
// A row count above INT_MAX is capped, as in MySQL: clients send LIMIT 18446744073709551615 for "all rows"
static bool CheckLimit ( SqlParserTraits_c * pParser, int64_t iOffset, int64_t & iLimit )
{
	iLimit = Min ( iLimit, (int64_t)INT_MAX );

	CSphString sError;
	if ( iOffset<INT_MIN || iOffset>INT_MAX )
		sError.SetSprintf ( "offset out of bounds (offset=" INT64_FMT ")", iOffset );
	else if ( iLimit<INT_MIN )
		sError.SetSprintf ( "limit out of bounds (limit=" INT64_FMT ")", iLimit );
	else
		return true;

	yyerror ( pParser, sError.cstr() );
	return false;
}

bool SqlParser_c::SetLimit ( int64_t iOffset, int64_t iLimit )
{
	if ( !CheckLimit ( this, iOffset, iLimit ) )
		return false;

	m_pQuery->m_iOffset = (int)iOffset;
	m_pQuery->m_iLimit = (int)iLimit;
	m_pQuery->m_bExplicitLimit = true;
	return true;
}

bool SqlParser_c::SetOuterLimit ( int64_t iOffset, int64_t iLimit )
{
	if ( !CheckLimit ( this, iOffset, iLimit ) )
		return false;

	m_pQuery->m_iOuterOffset = (int)iOffset;
	m_pQuery->m_iOuterLimit = (int)iLimit;
	m_pQuery->m_bHasOuter = true;
	return true;
}

CSphVector<CSphNamedVariant> & SqlParser_c::GetNamedVec ( [[maybe_unused]] int iIndex )
{
	assert ( m_bNamedVecBusy && iIndex==0 );
	return m_dNamedVec;
}

void SqlParser_c::FreeNamedVec ( [[maybe_unused]] int iIndex )
{
	assert ( m_bNamedVecBusy && iIndex==0 );
	m_bNamedVecBusy = false;
	m_dNamedVec.Resize ( 0 );
}

void SqlParser_c::SetOp ( SqlNode_t & tNode )
{
	tNode.m_iParsedOp = m_dFilterTree.GetLength() - 1;
}


bool SqlParser_c::SetOldSyntax()
{
	m_uSyntaxFlags |= 1;
	return IsGoodSyntax ();
}


bool SqlParser_c::SetNewSyntax()
{
	m_uSyntaxFlags |= 2;
	return IsGoodSyntax();
}


bool SqlParser_c::IsDeprecatedSyntax() const
{
	return m_uSyntaxFlags & 1;
}


void SqlParser_c::FilterGroup ( SqlNode_t & tNode, SqlNode_t & tExpr )
{
	tNode.m_iParsedOp = tExpr.m_iParsedOp;
}

void SqlParser_c::FilterAnd ( SqlNode_t & tNode, const SqlNode_t & tLeft, const SqlNode_t & tRight )
{
	tNode.m_iParsedOp = m_dFilterTree.GetLength();

	FilterTreeItem_t & tElem = m_dFilterTree.Add();
	tElem.m_iLeft = tLeft.m_iParsedOp;
	tElem.m_iRight = tRight.m_iParsedOp;
}

void SqlParser_c::FilterOr ( SqlNode_t & tNode, const SqlNode_t & tLeft, const SqlNode_t & tRight )
{
	tNode.m_iParsedOp = m_dFilterTree.GetLength();
	m_bGotFilterOr = true;

	FilterTreeItem_t & tElem = m_dFilterTree.Add();
	tElem.m_bOr = true;
	tElem.m_iLeft = tLeft.m_iParsedOp;
	tElem.m_iRight = tRight.m_iParsedOp;
}

void SqlParser_c::NegateFilterTree ( int iNode )
{
	if ( iNode<0 || iNode>=m_dFilterTree.GetLength() )
		return;

	FilterTreeItem_t & tItem = m_dFilterTree[iNode];
	if ( tItem.m_iFilterItem >= 0 )
	{
		// leaf - negate the filter
		if ( tItem.m_iFilterItem<m_pQuery->m_dFilters.GetLength() )
		{
			CSphFilterSettings & tFilter = m_pQuery->m_dFilters[tItem.m_iFilterItem];
			tFilter.m_bExclude = !tFilter.m_bExclude;
		}

	} else
	{
		// branch - apply de morgan
		// NOT (A OR B)  > (NOT A) AND (NOT B)
		// NOT (A AND B) > (NOT A) OR (NOT B)
		tItem.m_bOr = !tItem.m_bOr;
		if ( tItem.m_bOr )
			m_bGotFilterOr = true;

		NegateFilterTree ( tItem.m_iLeft );
		NegateFilterTree ( tItem.m_iRight );
	}
}

void SqlParser_c::FilterNot ( SqlNode_t & tNode, const SqlNode_t & tExpr )
{
	tNode.m_iParsedOp = tExpr.m_iParsedOp;
	NegateFilterTree ( tNode.m_iParsedOp );
}


struct QueryItemProxy_t
{
	DWORD m_uHash;
	int m_iIndex;
	CSphQueryItem * m_pItem;

	bool operator < ( const QueryItemProxy_t & tItem ) const
	{
		return ( ( m_uHash<tItem.m_uHash ) || ( m_uHash==tItem.m_uHash && m_iIndex<tItem.m_iIndex ) );
	}

	bool operator == ( const QueryItemProxy_t & tItem ) const
	{
		return ( m_uHash==tItem.m_uHash );
	}

	void QueryItemHash ()
	{
		assert ( m_pItem );
		m_uHash = sphCRC32 ( m_pItem->m_sAlias.cstr() );
		m_uHash = sphCRC32 ( m_pItem->m_sExpr.cstr(), m_pItem->m_sExpr.Length(), m_uHash );
		m_uHash = sphCRC32 ( (const void*)&m_pItem->m_eAggrFunc, sizeof(m_pItem->m_eAggrFunc), m_uHash );
		if ( m_pItem->m_eAggrFunc==SPH_AGGR_CAT )
		{
			const CSphString & sSeparator = m_pItem->m_tAggrSettings.m_tGroupConcat.m_sSeparator;
			m_uHash = sphCRC32 ( sSeparator.scstr(), sSeparator.Length(), m_uHash );
		}
	}
};

static void CreateFilterTree ( const CSphVector<FilterTreeItem_t> & dOps, int iStart, int iCount, CSphQuery & tQuery )
{
	bool bHasOr = false;
	int iTreeCount = iCount - iStart;
	CSphVector<FilterTreeItem_t> dTree ( iTreeCount );
	for ( int i = 0; i<iTreeCount; i++ )
	{
		FilterTreeItem_t tItem = dOps[iStart + i];
		tItem.m_iLeft = ( tItem.m_iLeft==-1 ? -1 : tItem.m_iLeft - iStart );
		tItem.m_iRight = ( tItem.m_iRight==-1 ? -1 : tItem.m_iRight - iStart );
		dTree[i] = tItem;
		bHasOr |= ( tItem.m_iFilterItem==-1 && tItem.m_bOr );
	}

	// query has only plain AND filters - no need for filter tree
	if ( !bHasOr )
		return;

	tQuery.m_dFilterTree.SwapData ( dTree );
}


struct HintComp_fn
{
	bool IsLess ( const IndexHint_t & tA, const IndexHint_t & tB ) const
	{
		return strcasecmp ( tA.m_sIndex.cstr(), tB.m_sIndex.cstr() ) < 0;
	}

	bool IsEq ( const IndexHint_t & tA, const IndexHint_t & tB ) const
	{
		return tA.m_sIndex==tB.m_sIndex && tA.m_eType==tB.m_eType && tA.m_bForce==tB.m_bForce;
	}
};


static bool CheckQueryHints ( CSphVector<IndexHint_t> & dHints, CSphString & sError )
{
	sphSort ( dHints.Begin(), dHints.GetLength(), HintComp_fn() );
	sphUniq ( dHints.Begin(), dHints.GetLength(), HintComp_fn() );

	for ( int i = 1; i < dHints.GetLength(); i++ )
		if ( dHints[i-1].m_sIndex==dHints[i].m_sIndex && dHints[i-1].m_eType==dHints[i].m_eType )
		{
			sError.SetSprintf ( "conflicting hints specified for table '%s'", dHints[i-1].m_sIndex.cstr() );
			return false;
		}

	return true;
}

static ParseResult_e ParseNext ( Str_t sQuery, CSphVector<SqlStmt_t>& dStmt, CSphString& sError, bool bKeepError )
{
	using ParserFN = ParseResult_e ( * ) ( Str_t sQuery, CSphVector<SqlStmt_t> & dStmt, CSphString & sError );
	ParserFN dParsers[] = { ParseDdlEx, ParseSecond, ParseDebugCmd, ParseExtra };

	CSphString sNewError;
	ParseResult_e eRes;
	for ( ParserFN pParser : dParsers )
	{
		if ( !dStmt.IsEmpty() )
			dStmt.Pop();
		eRes = pParser ( sQuery, dStmt, sNewError );
		if ( eRes != ParseResult_e::PARSE_OK )
			sphLogDebugv ( "%s", sNewError.cstr() );
		// a grammar which knows the statement but refuses a part of it says more than the syntax errors of the others
		if ( eRes == ParseResult_e::PARSE_REFUSED || ( eRes == ParseResult_e::PARSE_ERROR && !bKeepError ) )
		{
			sError = sNewError;
			bKeepError = true;
		}
		if ( eRes == ParseResult_e::PARSE_OK )
			break;
	}

	return eRes;
}


// replaces "alias." of column references in an expression by sTable, which is empty outside of a JOIN.
// String literals and keys of JSON paths are left as they are
static void ResolveTableAlias ( CSphString & sExpr, const CSphString & sAlias, const CSphString & sTable )
{
	const char * szExpr = sExpr.cstr();
	if ( !szExpr )
		return;

	auto fnIsName = [] ( char c ) { return sphIsAttr(c) || c=='@' || (BYTE)c>=0x80; };

	StringBuilder_c sResolved;
	const char * pCopied = szExpr;
	const char * p = szExpr;
	while ( *p )
	{
		if ( *p=='\'' || *p=='"' )
		{
			const char cQuote = *p++;
			while ( *p && *p!=cQuote )
				p += ( *p=='\\' && p[1] ) ? 2 : 1;
			if ( *p )
				++p;
			continue;
		}

		const char * pName = *p=='`' ? p+1 : p;
		const char * pNameEnd = pName;
		while ( fnIsName ( *pNameEnd ) )
			++pNameEnd;

		if ( pNameEnd==pName )
		{
			++p;
			continue;
		}

		// the closing backtick; the outer pair of a whole quoted reference is cut off by the lexer
		const char * pDot = *pNameEnd=='`' ? pNameEnd+1 : pNameEnd;
		if ( *pDot=='.' && ( p==szExpr || p[-1]!='.' ) && pNameEnd-pName==sAlias.Length() && !strncasecmp ( pName, sAlias.cstr(), sAlias.Length() ) )
		{
			sResolved.AppendRawChunk ( { pCopied, int ( p-pCopied ) } );
			// "alias.*" stays a plain star: a JOIN has no "table.*"
			if ( !sTable.IsEmpty() && pDot[1]!='*' )
			{
				sResolved.AppendRawChunk ( FromStr ( sTable ) );
				sResolved.AppendRawChunk ( FROMS ( "." ) );
			}
			p = pCopied = pDot+1;
			if ( *p!='`' )
				continue;

			// alias.`column` names the column the way a plain `column` does, whose backticks the lexer cuts
			const char * pColumnEnd = p+1;
			while ( fnIsName ( *pColumnEnd ) )
				++pColumnEnd;
			if ( *pColumnEnd=='`' || !*pColumnEnd )
			{
				sResolved.AppendRawChunk ( { p+1, int ( pColumnEnd-p-1 ) } );
				p = pCopied = *pColumnEnd ? pColumnEnd+1 : pColumnEnd;
			}
			continue;
		}

		p = pNameEnd;
	}

	if ( pCopied==szExpr )
		return;

	sResolved.AppendRawChunk ( { pCopied, int ( p-pCopied ) } );
	sResolved.MoveTo ( sExpr );
}


static void ResolveQueryAlias ( CSphQuery & tQuery, const CSphString & sAlias, const CSphString & sTable )
{
	auto fnResolve = [&sAlias, &sTable] ( CSphString & sExpr ) { ResolveTableAlias ( sExpr, sAlias, sTable ); };

	for ( CSphQueryItem & tItem : tQuery.m_dItems )
	{
		// a column without its own name is named without the table alias, in a JOIN too
		if ( tItem.m_sAlias==tItem.m_sExpr )
		{
			ResolveTableAlias ( tItem.m_sAlias, sAlias, CSphString() );
		}
		fnResolve ( tItem.m_sExpr );

		fnResolve ( tItem.m_tAggrSettings.m_tGroupConcat.m_sOrderBy );
		for ( auto & tOrder : tItem.m_tAggrSettings.m_tGroupConcat.m_dOrder )
			fnResolve ( tOrder.m_sExpr );
	}

	for ( CSphFilterSettings & tFilter : tQuery.m_dFilters )
		fnResolve ( tFilter.m_sAttrName );

	for ( CSphFilterSettings & tFilter : tQuery.m_dOnValueFilters )
		fnResolve ( tFilter.m_sAttrName );

	for ( auto & tOn : tQuery.m_dOnFilters )
	{
		if ( !strcasecmp ( tOn.m_sIdx1.scstr(), sAlias.cstr() ) )
			tOn.m_sIdx1 = sTable;
		if ( !strcasecmp ( tOn.m_sIdx2.scstr(), sAlias.cstr() ) )
			tOn.m_sIdx2 = sTable;
	}

	for ( auto & tKnn : tQuery.m_dKnnSettings )
		fnResolve ( tKnn.m_sAttr );

	for ( CSphString & sItem : tQuery.m_dOrderByItems )
		fnResolve ( sItem );

	fnResolve ( tQuery.m_tHaving.m_sAttrName );
	fnResolve ( tQuery.m_sGroupBy );
	fnResolve ( tQuery.m_sFacetBy );
	fnResolve ( tQuery.m_sGroupDistinct );
	fnResolve ( tQuery.m_sOrderBy );
	fnResolve ( tQuery.m_sSortBy );
	fnResolve ( tQuery.m_sGroupSortBy );
	// remote agents parse the select list again
	fnResolve ( tQuery.m_sSelect );
}


// FACET statements follow their SELECT and use the alias of its table
static void ResolveTableAliases ( CSphVector<SqlStmt_t> & dStmt )
{
	const SqlStmt_t * pHead = nullptr;
	for ( SqlStmt_t & tStmt : dStmt )
	{
		if ( tStmt.m_eStmt!=STMT_FACET )
			pHead = &tStmt;

		if ( !pHead || pHead->m_sTableAlias.IsEmpty() )
			continue;

		const CSphQuery & tHeadQuery = pHead->m_tQuery;
		// lower case as the search makes the list of tables
		CSphString sTable = tHeadQuery.m_sJoinIdx.IsEmpty() ? CSphString() : tHeadQuery.m_sIndexes;
		sTable.ToLower();
		ResolveQueryAlias ( tStmt.m_tQuery, pHead->m_sTableAlias, sTable );

		if ( tStmt.m_eStmt==STMT_UPDATE )
			for ( auto & tAttr : tStmt.AttrUpdate().m_dAttributes )
				ResolveTableAlias ( tAttr.m_sName, pHead->m_sTableAlias, sTable );
	}
}


static bool SetupFacets ( CSphVector<SqlStmt_t> & dStmt, CSphString & sError )
{
	bool bGotFacet = false;
	CSphVector<SqlStmt_t> dOut;
	for ( int i = 0; i < dStmt.GetLength(); ++i )
	{
		SqlStmt_t tHeadStmt = std::move ( dStmt[i] );
		if ( tHeadStmt.m_eStmt!=STMT_SELECT )
		{
			dOut.Add ( std::move ( tHeadStmt ) );
			continue;
		}

		const CSphQuery tHeadQuery = tHeadStmt.m_tQuery;
		const CSphString sHeadIndex = tHeadStmt.m_sIndex;
		int iFacetStart = i + 1;
		if ( iFacetStart<dStmt.GetLength() && dStmt[iFacetStart].m_eStmt==STMT_FACET )
		{
			bGotFacet = true;
			tHeadStmt.m_tQuery.m_bFacetHead = true;
		}
		dOut.Add ( std::move ( tHeadStmt ) );

		for ( ; iFacetStart<dStmt.GetLength() && dStmt[iFacetStart].m_eStmt==STMT_FACET; ++iFacetStart )
		{
			SqlStmt_t tStmt = std::move ( dStmt[iFacetStart] );
			tStmt.m_tQuery.m_bFacet = true;

			tStmt.m_eStmt = STMT_SELECT;
			// the whole name: a table like system.name has its second part in the subkeys
			tStmt.m_sIndex				= sHeadIndex;
			tStmt.m_tQuery.m_sIndexes	= tHeadQuery.m_sIndexes;
			tStmt.m_tQuery.m_dStringSubkeys = tHeadQuery.m_dStringSubkeys;
			tStmt.m_tQuery.m_sSelect	= tStmt.m_tQuery.m_sFacetBy;
			tStmt.m_tQuery.m_sQuery		= tHeadQuery.m_sQuery;
			tStmt.m_tQuery.m_tFuzzy		= tHeadQuery.m_tFuzzy;
			tStmt.m_tQuery.m_tFuzzy.m_sStatement = {};	// the text is logged once, for the head
			tStmt.m_tQuery.m_iMaxMatches = tHeadQuery.m_iMaxMatches;
			tStmt.m_tQuery.m_dKnnSettings= tHeadQuery.m_dKnnSettings;
			tStmt.m_tQuery.m_bHybridSearch = tHeadQuery.m_bHybridSearch;
			tStmt.m_tQuery.m_tHybridSettings = tHeadQuery.m_tHybridSettings;
			tStmt.m_tQuery.m_sJoinIdx	= tHeadQuery.m_sJoinIdx;
			tStmt.m_tQuery.m_eJoinType	= tHeadQuery.m_eJoinType;
			tStmt.m_tQuery.m_dOnFilters = tHeadQuery.m_dOnFilters;
			tStmt.m_tQuery.m_dFacetOwnFilterAttrs.Reset();
			if ( !tStmt.m_tQuery.m_sGroupBy.IsEmpty() )
				tStmt.m_tQuery.m_dFacetOwnFilterAttrs.Add ( tStmt.m_tQuery.m_sGroupBy );
			if ( !tStmt.m_tQuery.m_sFacetBy.IsEmpty() && !facet::AttrNameInList ( tStmt.m_tQuery.m_dFacetOwnFilterAttrs, tStmt.m_tQuery.m_sFacetBy ) )
				tStmt.m_tQuery.m_dFacetOwnFilterAttrs.Add ( tStmt.m_tQuery.m_sFacetBy );
			FacetFilterMode_e eMode = facet::GetFilterMode ( tHeadQuery, tStmt.m_tQuery );
			const bool bUseOwnExclusion = eMode!=FacetFilterMode_e::Max;
			if ( !facet::CopyFilters ( tHeadQuery, tStmt.m_tQuery, sError, bUseOwnExclusion ) )
				return false;

			SqlStmt_t tStrict;
			SqlStmt_t tZeroes;
			bool bNeedStrict = ( eMode==FacetFilterMode_e::Max );
			bool bNeedZeroes = bNeedStrict && tStmt.m_tQuery.m_tFacetFilter.m_bZeroes;
			if ( bNeedZeroes )
				facet::DeferFacetResultPaging ( tStmt.m_tQuery );
			if ( bNeedStrict )
			{
				tStrict.m_eStmt = STMT_SELECT;
				tStrict.m_tQuery = tStmt.m_tQuery;
				if ( !facet::SetupHelperQuery ( tHeadQuery, tStrict.m_tQuery, facet::FacetHelperQuery_e::Strict, sError ) )
					return false;
			}

			if ( bNeedZeroes )
			{
				tZeroes.m_eStmt = STMT_SELECT;
				tZeroes.m_tQuery = tStmt.m_tQuery;
				if ( !facet::SetupHelperQuery ( tHeadQuery, tZeroes.m_tQuery, facet::FacetHelperQuery_e::Zeroes, sError ) )
					return false;
			}

			dOut.Add ( std::move ( tStmt ) );
			if ( bNeedStrict )
				dOut.Add ( std::move ( tStrict ) );
			if ( bNeedZeroes )
				dOut.Add ( std::move ( tZeroes ) );
		}

		i = iFacetStart - 1;
	}

	dStmt.SwapData ( dOut );
	return bGotFacet;
}

static bool SetupFacetDistinctGroup ( CSphVector<SqlStmt_t> & dStmt, int iStart, int iEnd, CSphString & sError )
{
	CSphString sDistinct;

	// need to keep order of query items same as at select list however do not duplicate items
	// that is why raw Vector.Uniq does not work here
	CSphVector<QueryItemProxy_t> dSelectItems;
	for ( int i = iStart; i<iEnd; ++i )
	{
		CSphQuery & tQuery = dStmt[i].m_tQuery;
		ARRAY_FOREACH ( k, tQuery.m_dItems )
		{
			QueryItemProxy_t & tItem = dSelectItems.Add();
			tItem.m_pItem = tQuery.m_dItems.Begin() + k;
			tItem.m_iIndex = dSelectItems.GetLength() - 1;
			tItem.QueryItemHash();
		}

		if ( !tQuery.m_sGroupDistinct.IsEmpty() )
		{
			if ( !sDistinct.IsEmpty() && sDistinct!=tQuery.m_sGroupDistinct )
			{
				sError.SetSprintf ( "distinct field for all FACET queries should be the same '%s', query %d got '%s'", sDistinct.cstr(), i, tQuery.m_sGroupDistinct.cstr() );
				return false;
			}
			if ( sDistinct.IsEmpty() )
				sDistinct = tQuery.m_sGroupDistinct;
		}
	}
	// got rid of duplicates
	dSelectItems.Uniq();
	// sort back to select list appearance order
	dSelectItems.Sort ( bind ( &QueryItemProxy_t::m_iIndex ) );
	// get merged select list
	CSphVector<CSphQueryItem> dItems ( dSelectItems.GetLength() );
	ARRAY_FOREACH ( i, dSelectItems )
	{
		dItems[i] = *dSelectItems[i].m_pItem;
	}

	for ( int i = iStart; i<iEnd; ++i )
	{
		SqlStmt_t & tStmt = dStmt[i];
		// keep original items
		tStmt.m_tQuery.m_dItems.SwapData ( tStmt.m_tQuery.m_dRefItems );
		tStmt.m_tQuery.m_dItems = dItems;

		// for FACET strip off group by expression items
		// these come after count(*)
		if ( tStmt.m_tQuery.m_bFacet )
		{
			ARRAY_FOREACH ( j, tStmt.m_tQuery.m_dRefItems )
			{
				if ( tStmt.m_tQuery.m_dRefItems[j].m_sAlias=="count(*)" )
				{
					tStmt.m_tQuery.m_dRefItems.Resize ( j+1 );
					break;
				}
			}
		}

		tStmt.m_tQuery.m_sGroupDistinct = sDistinct;
	}

	return true;
}

static bool SetupFacetDistinct ( CSphVector<SqlStmt_t> & dStmt, CSphString & sError )
{
	for ( int i = 0; i<dStmt.GetLength(); ++i )
	{
		if ( dStmt[i].m_eStmt!=STMT_SELECT || !dStmt[i].m_tQuery.m_bFacetHead )
			continue;

		int iEnd = i + 1;
		while ( iEnd<dStmt.GetLength() && dStmt[iEnd].m_eStmt==STMT_SELECT && dStmt[iEnd].m_tQuery.m_bFacet )
			++iEnd;

		if ( !SetupFacetDistinctGroup ( dStmt, i, iEnd, sError ) )
			return false;

		i = iEnd - 1;
	}

	return true;
}

static bool IsLimitedGroupConcat ( const CSphQueryItem & tItem )
{
	return tItem.m_eAggrFunc==SPH_AGGR_CAT && tItem.m_tAggrSettings.m_tGroupConcat.IsLimited();
}

static bool HasLimitedGroupConcat ( const CSphQuery & tQuery )
{
	return tQuery.m_dItems.any_of ( [] ( const CSphQueryItem & tItem ) { return IsLimitedGroupConcat ( tItem ); } );
}

static bool SameAttrName ( const CSphString & sLeft, const CSphString & sRight )
{
	return !strcasecmp ( sLeft.cstr(), sRight.cstr() );
}

static bool IsLimitedGroupConcatAlias ( const CSphQuery & tQuery, const CSphString & sAlias )
{
	if ( sAlias.IsEmpty() )
		return false;

	for ( const CSphQueryItem & tItem : tQuery.m_dItems )
		if ( IsLimitedGroupConcat ( tItem ) && SameAttrName ( tItem.m_sAlias, sAlias ) )
			return true;

	return false;
}

static bool ValidateLimitedGroupConcat ( const SqlStmt_t & tStmt, CSphString & sError )
{
	const CSphQuery & tQuery = tStmt.m_tQuery;
	if ( tQuery.m_sGroupBy.IsEmpty() )
	{
		sError = "limited GROUP_CONCAT requires an explicit GROUP BY";
		return false;
	}

	if ( tQuery.m_bFacet || tQuery.m_bFacetHead || !tQuery.m_sFacetBy.IsEmpty() )
	{
		sError = "limited GROUP_CONCAT is not supported with FACET";
		return false;
	}

	if ( tQuery.m_eJoinType!=JoinType_e::NONE || !tQuery.m_sJoinIdx.IsEmpty() )
	{
		sError = "limited GROUP_CONCAT is not supported with JOIN";
		return false;
	}

	if ( !tStmt.m_sTableFunc.IsEmpty() || tStmt.m_pTableFunc )
	{
		sError = "limited GROUP_CONCAT is not supported with table functions";
		return false;
	}

	if ( tQuery.m_bHasOuter )
	{
		sError = "limited GROUP_CONCAT is not supported in outer SELECT queries";
		return false;
	}

	if ( tQuery.HasKnn() || tQuery.m_bHybridSearch )
	{
		sError = "limited GROUP_CONCAT is not supported with KNN or hybrid search";
		return false;
	}

	if ( !tQuery.m_tScrollSettings.m_dAttrs.IsEmpty() )
	{
		sError = "limited GROUP_CONCAT is not supported with scroll";
		return false;
	}

	if ( IsLimitedGroupConcatAlias ( tQuery, tQuery.m_tHaving.m_sAttrName ) )
	{
		sError.SetSprintf ( "limited GROUP_CONCAT alias '%s' is not supported in HAVING", tQuery.m_tHaving.m_sAttrName.cstr() );
		return false;
	}

	for ( const CSphString & sOrderItem : tQuery.m_dOrderByItems )
		if ( IsLimitedGroupConcatAlias ( tQuery, sOrderItem ) )
		{
			sError.SetSprintf ( "limited GROUP_CONCAT alias '%s' is not supported in result ORDER BY", sOrderItem.cstr() );
			return false;
		}

	return true;
}

static bool IsGroupOrderKey ( const CSphQuery & tQuery, const CSphString & sOrderItem )
{
	if ( sOrderItem=="@groupby" || sOrderItem=="groupby()" || SameAttrName ( sOrderItem, tQuery.m_sGroupBy ) )
		return true;

	for ( const CSphQueryItem & tItem : tQuery.m_dItems )
		if ( SameAttrName ( tItem.m_sAlias, sOrderItem )
			&& ( SameAttrName ( tItem.m_sExpr, tQuery.m_sGroupBy ) || tItem.m_sExpr=="@groupby" || tItem.m_sExpr=="groupby()" ) )
			return true;

	return false;
}

static bool PrepareLimitedGroupOrder ( CSphQuery & tQuery, CSphString & sError )
{
	if ( !tQuery.m_bExplicitOrderBy )
	{
		tQuery.m_sGroupSortBy = "@groupby desc";
		return true;
	}

	if ( tQuery.m_dOrderByItems.any_of ( [&] ( const CSphString & sItem ) { return IsGroupOrderKey ( tQuery, sItem ); } ) )
		return true;

	if ( tQuery.m_dOrderByItems.GetLength()>=5 )
	{
		sError = "limited GROUP_CONCAT requires a group-key tie-breaker, but all 5 group-order slots are already used";
		return false;
	}

	tQuery.m_sGroupSortBy.SetSprintf ( "%s, @groupby asc", tQuery.m_sGroupSortBy.cstr() );
	return true;
}

static void EnsureGroupKeyItem ( CSphVector<CSphQueryItem> & dItems )
{
	if ( dItems.any_of ( [] ( const CSphQueryItem & tItem )
		{ return tItem.m_sExpr=="groupby()" || tItem.m_sExpr=="@groupby" || tItem.m_sAlias=="@groupby"; } ) )
		return;

	CSphQueryItem & tGroupKey = dItems.Add();
	tGroupKey.m_sExpr = "groupby()";
	tGroupKey.m_sAlias = "@groupby";
}

static bool SetupLimitedGroupConcat ( CSphVector<SqlStmt_t> & dStmt, CSphString & sError )
{
	CSphVector<SqlStmt_t> dExpanded;
	for ( SqlStmt_t & tInput : dStmt )
	{
		SqlStmt_t tStmt = std::move ( tInput );
		if ( tStmt.m_eStmt!=STMT_SELECT || !HasLimitedGroupConcat ( tStmt.m_tQuery ) )
		{
			dExpanded.Add ( std::move ( tStmt ) );
			continue;
		}

		if ( !ValidateLimitedGroupConcat ( tStmt, sError ) )
			return false;

		CSphQuery & tHead = tStmt.m_tQuery;
		if ( !PrepareLimitedGroupOrder ( tHead, sError ) )
			return false;

		tHead.m_dRefItems = tHead.m_dItems;
		CSphVector<int> dPositiveItems;
		int iOrdinal = 0;

		ARRAY_FOREACH ( iItem, tHead.m_dItems )
		{
			CSphQueryItem & tPhysical = tHead.m_dItems[iItem];
			if ( !IsLimitedGroupConcat ( tPhysical ) )
				continue;

			const GroupConcatSettings_t tSettings = tPhysical.m_tAggrSettings.m_tGroupConcat;
			const CSphString sSource = tPhysical.m_sExpr;
			const CSphString sInternal = GetGroupConcatValueAttrName ( iOrdinal++ );

			CSphQueryItem & tVisible = tHead.m_dRefItems[iItem];
			tVisible.m_sExpr = sInternal;
			tVisible.m_eAggrFunc = SPH_AGGR_NONE;

			tPhysical.m_sExpr.SetSprintf ( tSettings.m_iLimit ? "TO_STRING(%s)" : "TO_STRING('')", sSource.cstr() );
			tPhysical.m_sAlias = sInternal;
			tPhysical.m_eAggrFunc = SPH_AGGR_NONE;
			tPhysical.m_tAggrSettings = AggrSettings_t();

			if ( tSettings.m_iLimit>0 )
				dPositiveItems.Add ( iItem );
		}

		EnsureGroupKeyItem ( tHead.m_dItems );

		CSphVector<CSphQuery> dHelpers;
		for ( int iItem : dPositiveItems )
		{
			const CSphQueryItem & tVisible = tHead.m_dRefItems[iItem];
			const GroupConcatSettings_t & tSettings = tVisible.m_tAggrSettings.m_tGroupConcat;

			CSphQuery & tHelper = dHelpers.Add();
			tHelper = tHead;
			tHelper.m_eQueryRole = QueryRole_e::GROUP_CONCAT_HELPER;
			tHelper.m_tFuzzy.m_sStatement = {};	// the text is logged once, for the head
			tHelper.m_iGroupbyLimit = tSettings.m_iLimit;
			tHelper.m_sSortBy = tSettings.m_sOrderBy;
			tHelper.m_tHaving = CSphFilterSettings();
			tHelper.m_dRefItems.Reset();
			tHelper.m_dRefItems.Add ( tHelper.m_dItems[iItem] );
		}

		const char * sStatement = tStmt.m_sStmt;
		dExpanded.Add ( std::move ( tStmt ) );
		for ( CSphQuery & tHelper : dHelpers )
		{
			SqlStmt_t & tHelperStmt = dExpanded.Add();
			tHelperStmt.m_eStmt = STMT_SELECT;
			tHelperStmt.m_sStmt = sStatement;
			tHelperStmt.m_tQuery = std::move ( tHelper );
		}
	}

	dStmt.SwapData ( dExpanded );
	return true;
}


bool sphParseSqlQuery ( Str_t sQuery, CSphVector<SqlStmt_t> & dStmt, CSphString & sError, ESphCollation eCollation )
{
	if ( !IsFilled ( sQuery ) )
	{
		sError = "query was empty";
		return false;
	}

	SqlParser_c tParser ( dStmt, eCollation, sQuery.first, &sError );

	char* sEnd = const_cast<char*> ( end ( sQuery ) );
	sEnd[0] = 0; // prepare for yy_scan_buffer
	sEnd[1] = 0; // this is ok because string allocates a small gap

	yylex_init ( &tParser.m_pScanner );
	YY_BUFFER_STATE tLexerBuffer = yy_scan_buffer ( const_cast<char *>( sQuery.first ), sQuery.second+2, tParser.m_pScanner );
	if ( !tLexerBuffer )
	{
		sError = "internal error: yy_scan_buffer() failed";
		return false;
	}

#ifdef DUMP_INCOMING_QUERIES
	sphWarning ( "Query: %s", sQuery.first );
#endif

	int iRes = yyparse ( &tParser );

	yy_delete_buffer ( tLexerBuffer, tParser.m_pScanner );
	yylex_destroy ( tParser.m_pScanner );

	if ( iRes && dStmt.Last().m_iSelectDistinct>=0 )
		tParser.RejectSelectDistinct ( dStmt.Last().m_iSelectDistinct );

	dStmt.Pop(); // last query is always dummy

	// cascade parsing
	if ( iRes || dStmt.IsEmpty() )
	{
		auto eNext = ParseNext ( sQuery, dStmt, sError, !tParser.IsWrongSyntaxError() );
		if ( eNext == ParseResult_e::PARSE_OK )
			sError = "";
		else
			sphLogDebug ( "%s", sError.cstr () );
		return eNext == ParseResult_e::PARSE_OK;
	}

	int iFilterStart = 0;
	int iFilterCount = 0;
	ARRAY_FOREACH ( iStmt, dStmt )
	{
		// select expressions will be reparsed again, by an expression parser,
		// when we have an index to actually bind variables, and create a tree
		//
		// so at SQL parse stage, we only do quick validation, and at this point,
		// we just store the select list for later use by the expression parser
		CSphQuery & tQuery = dStmt[iStmt].m_tQuery;
		if ( tQuery.m_iSQLSelectStart>=0 )
		{
			if ( tQuery.m_iSQLSelectStart-1>=0 && tParser.m_pBuf[tQuery.m_iSQLSelectStart-1]=='`' )
				tQuery.m_iSQLSelectStart--;
			if ( tQuery.m_iSQLSelectEnd<sQuery.second && tParser.m_pBuf[tQuery.m_iSQLSelectEnd]=='`' )
				tQuery.m_iSQLSelectEnd++;

			tQuery.m_sSelect.SetBinary ( tParser.m_pBuf + tQuery.m_iSQLSelectStart,
				tQuery.m_iSQLSelectEnd - tQuery.m_iSQLSelectStart );
		}

		SetupKNNLimit(tQuery);

		Str_t & sText = tQuery.m_tFuzzy.m_sStatement;
		if ( sText.first )
		{
			// the last statement may end without ';'
			if ( !sText.second )
				sText.second = sQuery.second - int ( sText.first - sQuery.first );
			for ( ; sText.second && sphIsSpace ( *sText.first ); --sText.second )
				++sText.first;
			while ( sText.second && sphIsSpace ( sText.first[sText.second-1] ) )
				--sText.second;
		}

		if ( int iDistinct = dStmt[iStmt].m_iSelectDistinct; iDistinct>=0 )
		{
			// DISTINCT stands before the first column, so before the text of the select list
			if ( iDistinct>tQuery.m_iSQLSelectStart || !IsInformationSchema ( tQuery.m_sIndexes ) || tQuery.m_dStringSubkeys.IsEmpty() || !tQuery.m_sGroupBy.IsEmpty() )
			{
				tParser.RejectSelectDistinct ( iDistinct );
				return false;
			}
			ApplySelectDistinct ( tQuery );
		}

		// validate tablefuncs
		// tablefuncs are searchd-level builtins rather than common expression-level functions
		// so validation happens here, expression parser does not know tablefuncs (ignorance is bliss)
		if ( dStmt[iStmt].m_eStmt==STMT_SELECT && !dStmt[iStmt].m_sTableFunc.IsEmpty() )
		{
			CSphString & sFunc = dStmt[iStmt].m_sTableFunc;
			sFunc.ToUpper();

			std::unique_ptr<ISphTableFunc> pFunc;
			if ( sFunc=="REMOVE_REPEATS" )
				pFunc = CreateRemoveRepeats();

			if ( !pFunc )
			{
				sError.SetSprintf ( "unknown table function %s()", sFunc.cstr() );
				return false;
			}
			if ( !pFunc->ValidateArgs ( dStmt[iStmt].m_dTableFuncArgs, tQuery, sError ) )
				return false;

			dStmt[iStmt].m_pTableFunc = std::move ( pFunc );
		}

		// validate filters
		for ( const auto& tFilter : tQuery.m_dFilters )
		{
			const CSphString & sCol = tFilter.m_sAttrName;
			if ( !strcasecmp ( sCol.cstr(), "@count" ) || !strcasecmp ( sCol.cstr(), "count(*)" ) )
			{
				sError.SetSprintf ( "sphinxql: aggregates in 'where' clause prohibited, use 'HAVING'" );
				return false;
			}
		}

		iFilterCount = tParser.m_dFiltersPerStmt[iStmt];

		// all queries have only plain AND filters - no need for filter tree
		if ( iFilterCount && tParser.m_bGotFilterOr )
			CreateFilterTree ( tParser.m_dFilterTree, iFilterStart, iFilterCount, tQuery );
		else
			OptimizeFilters ( tQuery.m_dFilters );


		iFilterStart = iFilterCount;

		// fixup hints
		if ( !CheckQueryHints ( tQuery.m_dIndexHints, sError ) )
			return false;
	}

	if ( iRes!=0 || !dStmt.GetLength() )
		return false;

	if ( tParser.IsDeprecatedSyntax() )
	{
		sError = "Using the old-fashion @variables (@count, @weight, etc.) is deprecated";
		return false;
	}

	if ( !tParser.SetupScroll(sError) )
		return false;

	// only now is the text of the select list stored
	ResolveTableAliases ( dStmt );

	bool bGotFacet = SetupFacets ( dStmt, sError );
	if ( !sError.IsEmpty() )
		return false;

	if ( !SetupLimitedGroupConcat ( dStmt, sError ) )
		return false;

	if ( bGotFacet )
	{
		if ( !SetupFacetDistinct ( dStmt, sError ) )
			return false;
	}

	return true;
}


static bool IsJoinedColumn ( const CSphQuery & tQuery, const CSphString & sColumn )
{
	const int iTable = tQuery.m_sJoinIdx.Length();
	return iTable && sColumn.Length()>iTable && sColumn.cstr()[iTable]=='.' && !strncasecmp ( sColumn.cstr(), tQuery.m_sJoinIdx.cstr(), iTable );
}


bool IsNumberStringsFilter ( const CSphQuery & tQuery, const CSphString & sAttrName )
{
	// attributes of a joined table keep the type check: a string compared with a number there stays an error (test_278)
	return tQuery.m_eQueryType!=QUERY_JSON && !IsJoinedColumn ( tQuery, sAttrName );
}


void SqlParser_SplitClusterIndex ( CSphString & sIndex, CSphString * pCluster )
{
	if ( sIndex.IsEmpty() )
		return;

	const char * sDelimiter = strchr ( sIndex.cstr(), ':' );
	if ( sDelimiter )
	{
		CSphString sTmp = sIndex; // m_sIndex.SetBinary can not accept this(m_sIndex) pointer

		int iPos = int ( sDelimiter - sIndex.cstr() );
		int iLen = sIndex.Length();
		sIndex.SetBinary ( sTmp.cstr() + iPos + 1, iLen - iPos - 1 );
		if ( pCluster )
			pCluster->SetBinary ( sTmp.cstr(), iPos );
	}
}


//////////////////////////////////////////////////////////////////////////

bool PercolateParseFilters ( const char * sFilters, ESphCollation eCollation, const CSphSchema & tSchema, CSphVector<CSphFilterSettings> & dFilters, CSphVector<FilterTreeItem_t> & dFilterTree, CSphString & sError )
{
	if ( !sFilters || !*sFilters )
		return true;

	StringBuilder_c sBuf;
	sBuf << "sysfilters " << sFilters;
	int iLen = sBuf.GetLength();

	CSphVector<SqlStmt_t> dStmt;
	SqlParser_c tParser ( dStmt, eCollation, sBuf.cstr(), &sError );
	tParser.m_sErrorHeader = "P06:";

	char * sEnd = const_cast<char *>( sBuf.cstr() ) + iLen;
	sEnd[0] = 0; // prepare for yy_scan_buffer
	sEnd[1] = 0; // this is ok because string allocates a small gap

	yylex_init ( &tParser.m_pScanner );
	YY_BUFFER_STATE tLexerBuffer = yy_scan_buffer ( const_cast<char *>( sBuf.cstr() ), iLen+2, tParser.m_pScanner );
	if ( !tLexerBuffer )
	{
		sError = "internal error: yy_scan_buffer() failed";
		return false;
	}

	int iRes = yyparse ( &tParser );
	yy_delete_buffer ( tLexerBuffer, tParser.m_pScanner );
	yylex_destroy ( tParser.m_pScanner );

	dStmt.Pop(); // last query is always dummy

	if ( dStmt.GetLength()>1 )
	{
		sError.SetSprintf ( "internal error: too many filter statements, got %d", dStmt.GetLength() );
		return false;
	}

	if ( dStmt.GetLength() && dStmt[0].m_eStmt!=STMT_SYSFILTERS )
	{
		sError.SetSprintf ( "internal error: not filter statement parsed, got %d", dStmt[0].m_eStmt );
		return false;
	}

	if ( dStmt.GetLength() )
	{
		CSphQuery & tQuery = dStmt[0].m_tQuery;

		int iFilterCount = tParser.m_dFiltersPerStmt[0];
		CreateFilterTree ( tParser.m_dFilterTree, 0, iFilterCount, tQuery );

		dFilters.SwapData ( tQuery.m_dFilters );
		dFilterTree.SwapData ( tQuery.m_dFilterTree );
	}

	// maybe its better to create real filter instead of just checking column name
	if ( iRes==0 && dFilters.GetLength() )
	{
		ARRAY_FOREACH ( i, dFilters )
		{
			const CSphFilterSettings & tFilter = dFilters[i];
			if ( tFilter.m_sAttrName.IsEmpty() )
			{
				sError.SetSprintf ( "bad filter %d name", i );
				return false;
			}

			if ( tFilter.m_sAttrName.Begins ( "@" ) )
			{
				sError.SetSprintf ( "unsupported filter column '%s'", tFilter.m_sAttrName.cstr() );
				return false;
			}

			const CSphString sColumn ( GetFilterColumn ( tFilter.m_sAttrName ) );
			const char * sAttrName = sColumn.cstr();

			// might be a JSON.field
			CSphString sJsonField;
			const char * sJsonDot = strchr ( sAttrName, '.' );
			if ( sJsonDot )
			{
				assert ( sJsonDot>sAttrName );
				sJsonField.SetBinary ( sAttrName, int ( sJsonDot - sAttrName ) );
				sAttrName = sJsonField.cstr();
			}

			int iCol = tSchema.GetAttrIndex ( sAttrName );
			if ( iCol==-1 )
			{
				sError.SetSprintf ( "no such filter attribute '%s'", sAttrName );
				return false;
			}
		}
	}

	// TODO: change way of filter -> expression create: produce single error, share parser code
	// try expression
	if ( iRes!=0 && !dFilters.GetLength() && sError.Begins ( "P06: syntax error" ) )
	{
		ESphAttr eAttrType = SPH_ATTR_NONE;
		ExprParseArgs_t tExprArgs;
		tExprArgs.m_pAttrType = &eAttrType;
		tExprArgs.m_eCollation = eCollation;
		ISphExprRefPtr_c pExpr { sphExprParse ( sFilters, tSchema, sError, tExprArgs ) };
		if ( pExpr )
		{
			sError = "";
			iRes = 0;
			CSphFilterSettings & tExpr = dFilters.Add();
			tExpr.m_eType = SPH_FILTER_EXPRESSION;
			tExpr.m_sAttrName = sFilters;
		} else
		{
			return false;
		}
	}

	return ( iRes==0 );
}

//////////////////////////////////////////////////////////////////////////

bool FormatScrollSettings ( const AggrResult_t & tAggrRes, const CSphQuery & tQuery, CSphString & sSettings )
{
	if ( !tQuery.m_tScrollSettings.m_bRequested )
		return false;

	if ( tAggrRes.m_dResults.IsEmpty() )
		return false;

	const auto & tRes = tAggrRes.m_dResults.First();
	if ( tRes.m_dMatches.IsEmpty() )
		return false;

	// scroll can't do groupby
	if ( !tQuery.m_sGroupBy.IsEmpty() )
		return false;

	ESphSortFunc eFunc = FUNC_REL_DESC;
	CSphMatchComparatorState tState;
	CSphVector<ExtraSortExpr_t> dExtraExprs;
	CSphString sError;
	ESortClauseParseResult eRes = sphParseSortClause ( tQuery, tQuery.m_sSortBy.cstr(), tRes.m_tSchema, eFunc, tState, dExtraExprs, nullptr, sError );
	if ( eRes!=SORT_CLAUSE_OK )
		return false;

	int iNumArgs = 0;
	switch ( eFunc )
	{
	case FUNC_GENERIC1: iNumArgs = 1; break;
	case FUNC_GENERIC2: iNumArgs = 2; break;
	case FUNC_GENERIC3: iNumArgs = 3; break;
	case FUNC_GENERIC4: iNumArgs = 4; break;
	case FUNC_GENERIC5: iNumArgs = 5; break;
	default: return false;
	}

	JsonObj_c tJson;
	tJson.AddStr ( "order_by_str", tQuery.m_sSortBy );

	JsonObj_c tOrderBy(true);

	auto dMatches = tRes.m_dMatches.Slice ( tAggrRes.m_iOffset, tAggrRes.m_iCount );
	if ( !dMatches.GetLength() )
		return false;

	bool bHaveId = false;
	bool bStringFirst = false;
	const CSphMatch & tMatch = dMatches.Last();
	for ( int i = 0; i < iNumArgs; i++ )
	{
		bool bWeight = tState.m_eKeypart[i]==SPH_KEYPART_WEIGHT;
		if ( !bWeight && tState.m_dAttrs[i]==-1 )
			return false;

		JsonObj_c tAttrWithOrder;

		const CSphColumnInfo * pAttr = nullptr;
		if ( !bWeight )
		{
			pAttr = &tRes.m_tSchema.GetAttr ( tState.m_dAttrs[i] );
			// a UUID id is sorted by its hidden string attribute
			bHaveId |= pAttr->m_sName=="id" || pAttr->m_sName==sphGetUuidDocidName();
		}
		bStringFirst |= !i && !bWeight && pAttr->m_eAttrType==SPH_ATTR_STRINGPTR;

		tAttrWithOrder.AddStr ( "attr", bWeight ? "weight()" : pAttr->m_sName );
		tAttrWithOrder.AddBool ( "desc", tState.m_uAttrDesc & ( 1<<i ) );

		if ( bWeight )
		{
			tAttrWithOrder.AddUint ( "value", tMatch.m_iWeight );
			tAttrWithOrder.AddStr ( "type", "int" );
		}
		else
		{
			switch ( pAttr->m_eAttrType )
			{
			case SPH_ATTR_STRINGPTR:
				tAttrWithOrder.AddStr ( "value", B2S ( sphUnpackPtrAttr ( (const BYTE*)tMatch.GetAttr ( pAttr->m_tLocator ) ) ) );
				tAttrWithOrder.AddStr ( "type", "string" );
				break;

			case SPH_ATTR_FLOAT:
				tAttrWithOrder.AddFlt ( "value", tMatch.GetAttrFloat ( pAttr->m_tLocator ) );
				tAttrWithOrder.AddStr ( "type", "float" );
				break;

			case SPH_ATTR_DOUBLE:
				tAttrWithOrder.AddFlt ( "value", tMatch.GetAttrDouble ( pAttr->m_tLocator ) );
				tAttrWithOrder.AddStr ( "type", "float" );
				break;

			default:
				// the attribute holds only a pointer to the value, as for a JSON key
				if ( sphIsDataPtrAttr ( pAttr->m_eAttrType ) )
					return false;

				tAttrWithOrder.AddUint ( "value", tMatch.GetAttr ( pAttr->m_tLocator ) );
				tAttrWithOrder.AddStr ( "type", "int" );
				break;
			}
		}

		tOrderBy.AddItem(tAttrWithOrder);
	}

	// no token where the next page can not be selected: it would be the same page again
	if ( !bHaveId || ( tAggrRes.m_bSharedQueue && bStringFirst ) )
		return false;
	
	tJson.AddItem ( "order_by", tOrderBy );
	sSettings = EncodeBase64 ( tJson.AsString() );
	return true;
}

static bool AtTokenStart ( const char * pTokenStart, const char * sKeyword )
{
	if ( !pTokenStart || !sKeyword )
		return false;

	const int iLen = (int)strlen ( sKeyword );
	if ( strncasecmp ( pTokenStart, sKeyword, iLen )!=0 )
		return false;

	const char cNext = pTokenStart[iLen];
	return cNext==0 || sphIsSpace(cNext) || cNext=='`' || cNext==';';
}

bool RouteToUser ( const char * szMessage, const char * pLastTokenStart )
{
	if ( !pLastTokenStart )
		return false;

	// auth grammar adds CREATE/DROP USER to the main parser.
	// CREATE/DROP TABLE then fails at TABLE with "expecting USER"
	// (or "expecting TOK_USER"), and should be routed to DDL parser
	// for canonical P03 diagnostics \ inportant for Buddy
	const bool bExpectsUser = strstr ( szMessage, "expecting USER" ) || strstr ( szMessage, "expecting TOK_USER" );
	if ( !bExpectsUser )
		return false;

	// auth grammar adds CREATE/DROP USER to the main parser.
	// unrelated CREATE/DROP TABLE/CLUSTER should be routed to DDL parser
	// for canonical diagnostics and Buddy fallback
	return AtTokenStart ( pLastTokenStart, "table" ) || AtTokenStart ( pLastTokenStart, "cluster" );
}
