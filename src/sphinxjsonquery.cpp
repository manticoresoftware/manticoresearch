//
// Copyright (c) 2017-2026, Manticore Software LTD (https://manticoresearch.com)
// All rights reserved
//
// This program is free software; you can redistribute it and/or modify
// it under the terms of the GNU General Public License. You should have
// received a copy of the GPL license along with this program; if you
// did not, you can find it at http://www.gnu.org/
//

#include "sphinxquery/xqparser.h"
#include "sphinxquery/parse_helper.h"
#include "sphinxsearch.h"
#include "sphinxplugin.h"
#include "sphinxutils.h"
#include "searchdaemon.h"
#include "jsonqueryfilter.h"
#include "attribute.h"
#include "searchdsql.h"
#include "tdigest_aggr_utils.h"
#include "searchdha.h"
#include "knnmisc.h"
#include "hybridexecutor.h"
#include "sorterscroll.h"
#include "sphinxexcerpt.h"
#include "datetime.h"
#include "std/tdigest.h"
#include "std/tdigest_runtime.h"
#include "std/escaped_builder.h"
#include "facetutils.h"
#include "indexsettings.h"

#include <unordered_map>

static const char * g_szAll = "_all";
static const char * g_szHighlight = "_@highlight_";
static const char * g_szOrder = "_@order_";

class QueryTreeBuilder_c;
static bool ParseFacetFilterMode ( const JsonObj_c & tValue, FacetFilterMode_e & eMode, CSphString & sError, const char * sName );
struct ErrorPathGuard_t
{
	ErrorPathGuard_t ( QueryTreeBuilder_c & tBuilder, bool bEnabled, const JsonObj_c & tPath );
	~ErrorPathGuard_t ();

	QueryTreeBuilder_c & m_tBuilder;
	const bool m_bEnabled;
};

class QueryTreeBuilder_c : public XQParseHelper_c
{
public:
					QueryTreeBuilder_c ( const CSphQuery * pQuery, const QueryExecutionSettings_t & tExecutionSettings, TokenizerRefPtr_c pQueryTokenizerQL, const CSphIndexSettings & tSettings, ISphFieldFilter * pFieldFilter );

	void			CollectKeywords ( const char * szStr, XQNode_t * pNode, const XQLimitSpec_t & tLimitSpec, float fBoost );
	const char *	FilterText ( const char * szText, FieldFilterMode_e eMode );

	bool			HandleFieldBlockStart ( const char * & /*pPtr*/ ) override { return true; }
	bool			HandleSpecialFields ( const char * & pPtr, FieldMask_t & dFields ) override;
	bool			NeedTrailingSeparator() override { return false; }

	XQNode_t *		CreateNode ( XQLimitSpec_t & tLimitSpec );

	const TokenizerRefPtr_c &	GetQLTokenizer() { return m_pQueryTokenizerQL; }
	const CSphIndexSettings &	GetIndexSettings() { return m_tSettings; }
	const CSphQuery *			GetQuery() { return m_pQuery; }
	const QueryExecutionSettings_t & GetExecutionSettings() { return m_tExecutionSettings; }

	bool m_bHasFulltext = false;
	bool m_bHasFilter = false;
	void ResetNodesFlags() { m_bHasFulltext = m_bHasFilter = false; } 

	QueryTreeBuilder_c CreateCollectPath ( const CSphSchema * pSchema );
	void ErrorPrintPath ( QueryTreeBuilder_c & tOrig );
	ErrorPathGuard_t ErrorAddPath ( const JsonObj_c & tPath );

private:
	const CSphQuery *			m_pQuery {nullptr};
	const QueryExecutionSettings_t & m_tExecutionSettings;
	const TokenizerRefPtr_c		m_pQueryTokenizerQL;
	const CSphIndexSettings &	m_tSettings;
	ISphFieldFilter *			m_pFieldFilter;
	CSphVector<BYTE>			m_dFiltered;	// one buffer per query; each text value is consumed before the next one is filtered

	XQNode_t *		AddChildKeyword ( XQNode_t * pParent, const char * szKeyword, int iSkippedPosBeforeToken, const XQLimitSpec_t & tLimitSpec, float fBoost );

	friend ErrorPathGuard_t;
	CSphVector< std::pair<CSphString, const void *> > m_dErrorPath;
	bool m_bErrorCollectPath = false;
};


QueryTreeBuilder_c::QueryTreeBuilder_c ( const CSphQuery * pQuery, const QueryExecutionSettings_t & tExecutionSettings, TokenizerRefPtr_c pQueryTokenizerQL, const CSphIndexSettings & tSettings, ISphFieldFilter * pFieldFilter )
	: m_pQuery ( pQuery )
	, m_tExecutionSettings ( tExecutionSettings )
	, m_pQueryTokenizerQL ( std::move (pQueryTokenizerQL) )
	, m_tSettings ( tSettings )
	, m_pFieldFilter ( pFieldFilter )
{}


// the field filter (CJK segmentation, regexp_filter) sees only text values, never JSON keys with field names
const char * QueryTreeBuilder_c::FilterText ( const char * szText, FieldFilterMode_e eMode )
{
	if ( m_pFieldFilter && m_pFieldFilter->Apply ( szText, m_dFiltered, eMode ) )
		return (const char *)m_dFiltered.Begin();

	return szText;
}


// standalone stars [ * ] between two phrase words; each one stands for any one word, as in the SQL phrase
static int CountPhraseStars ( const char * pStart, const char * pEnd )
{
	int iStars = 0;
	int iSpace = 0;
	int iStar = 0;
	for ( const char * sCur = pStart; sCur<pEnd; sCur++ )
	{
		int iCur = int ( sCur - pStart );
		if ( *sCur=='*' )
			iStar = iCur;
		else if ( *sCur==' ' )
		{
			if ( iSpace+2==iCur && iStar+1==iCur )
				iStars++;
			iSpace = iCur;
		}
	}
	return iStars;
}


void QueryTreeBuilder_c::CollectKeywords ( const char * szStr, XQNode_t * pNode, const XQLimitSpec_t & tLimitSpec, float fBoost )
{
	szStr = FilterText ( szStr, FieldFilterMode_e::KEYWORDS ); // match values have no query syntax, '@' is not a field selector here
	m_pTokenizer->SetBuffer ( (const BYTE*)szStr, (int) strlen ( szStr ) );

	const char * pLastTokenEnd = nullptr;
	while (true)
	{
		int iSkippedPosBeforeToken = 0;
		if ( m_bWasBlended )
		{
			iSkippedPosBeforeToken = m_pTokenizer->SkipBlended();
			// just add all skipped blended parts except blended head (already added to atomPos)
			if ( iSkippedPosBeforeToken>1 )
				m_iAtomPos += iSkippedPosBeforeToken - 1;
		}

		// FIXME!!! only wildcard node need tokes with wildcard symbols
		const char * sToken = (const char *) m_pTokenizer->GetToken ();
		if ( !sToken )
		{
			AddChildKeyword ( pNode, nullptr, iSkippedPosBeforeToken, tLimitSpec, fBoost );
			break;
		}

		// now let's do some token post-processing
		m_bWasBlended = m_pTokenizer->TokenIsBlended();

		int iPrevDeltaPos = 0;
		if ( m_pPlugin && m_pPlugin->m_fnPushToken )
			sToken = m_pPlugin->m_fnPushToken ( m_pPluginData, const_cast<char*>(sToken), &iPrevDeltaPos, m_pTokenizer->GetTokenStart(), int ( m_pTokenizer->GetTokenEnd() - m_pTokenizer->GetTokenStart() ) );

		// overshort words before the token keep their positions, as in SQL
		m_iAtomPos += 1 + iPrevDeltaPos + m_pTokenizer->GetOvershortCount() * m_tSettings.m_iOvershortStep;
		if ( pNode->GetOp()==SPH_QUERY_PHRASE && pLastTokenEnd )
			m_iAtomPos += CountPhraseStars ( pLastTokenEnd, m_pTokenizer->GetTokenStart() );
		pLastTokenEnd = m_pTokenizer->GetTokenEnd();

		bool bMultiDestHead = false;
		bool bMultiDest = false;
		int iDestCount = 0;
		// do nothing inside phrase
		if ( pNode->GetOp()!=SPH_QUERY_PHRASE )
			bMultiDest = m_pTokenizer->WasTokenMultiformDestination ( bMultiDestHead, iDestCount );

		// check for stopword, and create that node
		// temp buffer is required, because GetWordID() might expand (!) the keyword in-place
		BYTE * sTmp = CopyQueryTokenToScratch ( sToken );

		int iStopWord = 0;
		if ( m_pPlugin && m_pPlugin->m_fnPreMorph )
			m_pPlugin->m_fnPreMorph ( m_pPluginData, (char*)sTmp, &iStopWord );

		SphWordID_t uWordId = iStopWord ? 0 : m_pDict->GetWordID ( sTmp );

		if ( uWordId && m_pPlugin && m_pPlugin->m_fnPostMorph )
		{
			int iRes = m_pPlugin->m_fnPostMorph ( m_pPluginData, (char*)sTmp, &iStopWord );
			if ( iStopWord )
				uWordId = 0;
			else if ( iRes )
				uWordId = m_pDict->GetWordIDNonStemmed ( sTmp );
		}

		if ( !uWordId )
		{
			sToken = nullptr;
			// stopwords with step=0 must not affect pos
			if ( m_bEmptyStopword )
				m_iAtomPos--;
		}

		XQNode_t * pChildNode = nullptr;
		if ( bMultiDest && !bMultiDestHead )
		{
			assert ( m_dMultiforms.GetLength() );
			m_dMultiforms.Last().m_iDestCount++;
			m_dDestForms.Add ( sToken );
		} else
			pChildNode = AddChildKeyword ( pNode, sToken, iSkippedPosBeforeToken, tLimitSpec, fBoost );

		if ( bMultiDestHead )
		{
			MultiformNode_t & tMulti = m_dMultiforms.Add();
			tMulti.m_pNode = pChildNode;
			tMulti.m_iDestStart = m_dDestForms.GetLength();
			tMulti.m_iDestCount = 0;
		}
	}
}


bool QueryTreeBuilder_c::HandleSpecialFields ( const char * & pPtr, FieldMask_t & dFields )
{
	if ( *pPtr=='_' )
	{
		auto iLen = (int) strlen(g_szAll);
		if ( !strncmp ( pPtr, g_szAll, iLen ) )
		{
			pPtr += iLen;
			dFields.SetAll();
			return true;
		}
	}

	return false;
}


XQNode_t * QueryTreeBuilder_c::CreateNode ( XQLimitSpec_t & tLimitSpec )
{
	auto * pNode = new XQNode_t(tLimitSpec);
	m_dSpawned.Add ( pNode );
	return pNode;
}


XQNode_t * QueryTreeBuilder_c::AddChildKeyword ( XQNode_t * pParent, const char * szKeyword, int iSkippedPosBeforeToken, const XQLimitSpec_t & tLimitSpec, float fBoost )
{
	XQKeyword_t tKeyword ( szKeyword, m_iAtomPos );
	tKeyword.m_iSkippedBefore = iSkippedPosBeforeToken;
	tKeyword.m_fBoost = fBoost;
	auto * pNode = new XQNode_t ( tLimitSpec );
	pNode->AddDirtyWord ( tKeyword );
	pParent->AddNewChild ( pNode );
	m_dSpawned.Add ( pNode );

	return pNode;
}

ErrorPathGuard_t QueryTreeBuilder_c::ErrorAddPath ( const JsonObj_c & tPath )
{
	return ErrorPathGuard_t ( *this, m_bErrorCollectPath, tPath );
}

void QueryTreeBuilder_c::ErrorPrintPath ( QueryTreeBuilder_c & tOrig )
{
	assert ( IsError() );

	StringBuilder_c tBuilder;
	tBuilder.Appendf ( "%s at '", tOrig.m_pParsed->m_sParseError.cstr() );

	const void * pLast = nullptr;
	for ( const auto & tEntry : m_dErrorPath )
	{
		// skip duplicates
		if ( !tEntry.second || pLast!=tEntry.second )
			tBuilder.Appendf ( "/%s", tEntry.first.scstr() );

		pLast = tEntry.second;
	}

	tBuilder << "'";

	tOrig.m_pParsed->m_sParseError = (CSphString)tBuilder;
}

QueryTreeBuilder_c QueryTreeBuilder_c::CreateCollectPath ( const CSphSchema * pSchema )
{
	QueryTreeBuilder_c tOther ( m_pQuery, m_tExecutionSettings, std::move ( m_pQueryTokenizerQL ), m_tSettings, m_pFieldFilter );
	tOther.Setup ( pSchema, m_pTokenizer->Clone ( SPH_CLONE ), std::move ( m_pDict ), m_pParsed, m_tSettings );

	tOther.m_bErrorCollectPath = true;
	tOther.m_dErrorPath.Add ( { "query", nullptr } );

	return tOther;
}


ErrorPathGuard_t::ErrorPathGuard_t ( QueryTreeBuilder_c & tBuilder, bool bEnabled, const JsonObj_c & tPath )
	: m_tBuilder ( tBuilder )
	, m_bEnabled ( bEnabled )
{
	// add path entry only in the collect pass and only prior to error point
	if ( m_bEnabled && !m_tBuilder.IsError() )
		m_tBuilder.m_dErrorPath.Add ( { tPath.Name(), tPath.GetRoot() } );
}

ErrorPathGuard_t::~ErrorPathGuard_t ()
{
	if ( m_bEnabled && !m_tBuilder.IsError() )
		m_tBuilder.m_dErrorPath.Pop();
}


//////////////////////////////////////////////////////////////////////////

class QueryParserJson_c : public QueryParser_i
{
public:
	bool	IsFullscan ( const CSphQuery & tQuery ) const final;
	bool	ParseQuery ( XQQuery_t & tParsed, const char * sQuery, const CSphQuery * pQuery, const QueryExecutionSettings_t & tExecutionSettings, TokenizerRefPtr_c pQueryTokenizer, TokenizerRefPtr_c pQueryTokenizerJson, const CSphSchema * pSchema, const DictRefPtr_c& pDict, const CSphIndexSettings & tSettings, const CSphBitvec * pMorphFields, ISphFieldFilter * pFieldFilter ) const final;
	QueryParser_i * Clone() const final { return new QueryParserJson_c; }

private:
	XQNode_t *		ConstructMatchNode ( const JsonObj_c & tJson, bool bPhrase, bool bTerms, bool bSingleTerm, QueryTreeBuilder_c & tBuilder ) const;
	XQNode_t *		ConstructBoolNode ( const JsonObj_c & tJson, QueryTreeBuilder_c & tBuilder ) const;
	XQNode_t *		ConstructQLNode ( const JsonObj_c & tJson, QueryTreeBuilder_c & tBuilder ) const;
	XQNode_t *		ConstructMatchAllNode ( QueryTreeBuilder_c & tBuilder ) const;

	bool			ConstructBoolNodeItems ( const JsonObj_c & tClause, CSphVector<XQNode_t *> & dItems, QueryTreeBuilder_c & tBuilder ) const;
	bool			ConstructNodeOrFilter ( const JsonObj_c & tItem, CSphVector<XQNode_t *> & dNodes, QueryTreeBuilder_c & tBuilder ) const;

	XQNode_t *		ConstructNode ( const JsonObj_c & tJson, QueryTreeBuilder_c & tBuilder ) const;
};


bool QueryParserJson_c::IsFullscan ( const CSphQuery & tQuery ) const
{
	return !HasFullTextNode ( tQuery.m_sQuery );
}


bool HasFullTextNode ( const CSphString & sQuery )
{
	const char * szQ = sQuery.cstr();
	if ( !szQ )									return false;
	if ( strstr ( szQ, R"("match")" ) )			return true;
	if ( strstr ( szQ, R"("terms")" ) )			return true;
	if ( strstr ( szQ, R"("match_phrase")" ) )	return true;
	if ( strstr ( szQ, R"("term")" ) )			return true;
	if ( strstr ( szQ, R"("query_string")" ) )	return true;
	if ( strstr ( szQ, R"("simple_query_string")" ) ) return true;

	return false;
}


static bool IsBoolNode ( const CSphString & sName );
static bool IsFtMatchAll ( const CSphString & sName );

bool CheckRootNode ( const JsonObj_c & tRoot, CSphString & sError )
{
	bool bFilter = false;
	bool bBool = false;
	bool bFullText = false;
	for ( const auto & tItem : tRoot )
	{
		const CSphString & sName = tItem.Name();
		if ( IsFilter ( tItem ) )
		{
			if ( bFilter )
			{
				sError = "\"query\" has multiple filter properties, use bool node";
				return false;
			}
			bFilter = true;
		}
		else if ( IsBoolNode ( sName ) )
		{
			if ( bBool )
			{
				sError = "\"query\" has multiple bool properties";
				return false;
			}
			bBool = true;
		}
		else if ( IsFullText ( sName ) )
		{
			if ( bFullText )
			{
				sError = "\"query\" has multiple full-text properties, use bool node";
				return false;
			}
			bFullText = true;
		}
	}

	return true;
}

static JsonObj_c FindFullTextQueryNode ( const JsonObj_c & tRoot )
{
	for ( JsonObj_c tChild : tRoot )
	{
		if ( IsFilter ( tChild ) )
			continue;

		// "match_all" can stand next to "bool" and excludes nothing
		if ( IsFtMatchAll ( tChild.Name() ) && tRoot.HasItem ( "bool" ) )
			return tRoot.GetItem ( "bool" );

		return tChild;
	}

	return tRoot[0];
}

static bool HasFulltext ( const XQNode_t * pRoot )
{
	if ( !pRoot )
		return false;

	CSphVector<const XQNode_t *> dNodes;
	dNodes.Add ( pRoot );

	ARRAY_FOREACH ( iNode, dNodes )
	{
		const XQNode_t * pNode = dNodes[iNode];

		if ( pNode->dWords().GetLength() )
			return true;

		dNodes.Append ( pNode->dChildren() );
	}

	return false;
}

bool QueryParserJson_c::ParseQuery ( XQQuery_t & tParsed, const char * szQuery, const CSphQuery * pQuery, const QueryExecutionSettings_t & tExecutionSettings, TokenizerRefPtr_c pQueryTokenizerQL, TokenizerRefPtr_c pQueryTokenizerJson, const CSphSchema * pSchema, const DictRefPtr_c & pDict, const CSphIndexSettings & tSettings, const CSphBitvec * pMorphFields, ISphFieldFilter * pFieldFilter ) const
{
	JsonObj_c tRoot ( szQuery );

	// take only the first item of the query; ignore the rest
	int iNumIndexes = ( tRoot.Empty() ? 0 : tRoot.Size() );
	if ( !iNumIndexes )
	{
		tParsed.m_sParseError = "\"query\" property is empty";
		return false;
	}
	if ( iNumIndexes!=1 && !CheckRootNode ( tRoot, tParsed.m_sParseError ) )
		return false;

	assert ( pQueryTokenizerJson->IsQueryTok() );
	DictRefPtr_c pMyDict = GetStatelessDict ( pDict );

	QueryTreeBuilder_c tBuilder ( pQuery, tExecutionSettings, std::move ( pQueryTokenizerQL ), tSettings, pFieldFilter );
	tBuilder.Setup ( pSchema, pQueryTokenizerJson->Clone ( SPH_CLONE ), pMyDict, &tParsed, tSettings );

	const JsonObj_c tFtNode = FindFullTextQueryNode ( tRoot );
	XQNode_t * pRoot = ConstructNode ( tFtNode, tBuilder );
	if ( tBuilder.IsError() )
	{
		tBuilder.Cleanup();

		QueryTreeBuilder_c tErrorBuilder { tBuilder.CreateCollectPath ( pSchema ) };
		ConstructNode ( tFtNode, tErrorBuilder );
		tErrorBuilder.Cleanup();
		tErrorBuilder.ErrorPrintPath ( tBuilder );

		return false;
	}

	tParsed.m_bWasFullText = HasFulltext ( pRoot );

	XQLimitSpec_t tLimitSpec;
	bool bNotOnlyAllowed = IsAllowOnlyNot() || ( pQuery && pQuery->m_bNotOnlyAllowed );
	pRoot = tBuilder.FixupTree ( pRoot, tLimitSpec, pMorphFields, bNotOnlyAllowed );
	if ( tBuilder.IsError() )
	{
		tBuilder.Cleanup();
		return false;
	}

	tParsed.m_bSingleWord = ( pRoot && pRoot->dChildren().IsEmpty() && pRoot->dWords().GetLength() == 1 );
	tParsed.m_pRoot = pRoot;
	return true;
}


static const char * g_szOperatorNames[]=
{
	"and",
	"or"
};


static XQOperator_e StrToNodeOp ( const char * szStr )
{
	if ( !szStr )
		return SPH_QUERY_TOTAL;

	int iOp=0;
	for ( auto i : g_szOperatorNames )
	{
		if ( !strcmp ( szStr, i ) )
			return XQOperator_e(iOp);

		iOp++;
	}

	return SPH_QUERY_TOTAL;
}


static bool IsBoolNode ( const JsonObj_c & tJson )
{
	if ( !tJson )
		return false;

	return CSphString ( tJson.Name() )=="bool";
}

bool IsBoolNode ( const CSphString & sName )
{
	return ( sName=="bool" );
}

static float GetBoost ( const JsonObj_c & tFields )
{
	const float fBoostDefault = 1.0f;
	if ( !tFields.IsObj() )
		return fBoostDefault;

 	JsonObj_c tBoost = tFields.GetItem ( "boost" );
	if ( !tBoost || !tBoost.IsNum() )
		return fBoostDefault;
	
	return tBoost.FltVal();
}

XQNode_t * QueryParserJson_c::ConstructMatchNode ( const JsonObj_c & tJson, bool bPhrase, bool bTerms, bool bSingleTerm, QueryTreeBuilder_c & tBuilder ) const
{
	ErrorPathGuard_t tGuard = tBuilder.ErrorAddPath ( tJson );
	if ( !tJson.IsObj() )
	{
		tBuilder.Error ( "\"match\" value should be an object" );
		return nullptr;
	}

	if ( tJson.Size()!=1 )
	{
		tBuilder.Error ( "ill-formed \"match\" property" );
		return nullptr;
	}

	JsonObj_c tFields = tJson[0];
	tBuilder.SetString ( tFields.Name() );

	XQLimitSpec_t tLimitSpec;
	const char * szQuery = nullptr;
	XQOperator_e eNodeOp = bPhrase ? SPH_QUERY_PHRASE : SPH_QUERY_OR;
	bool bIgnore = false;
	StringBuilder_c tTermsBuf ( " " );

	if ( !tBuilder.ParseFields ( tLimitSpec.m_dFieldMask, tLimitSpec.m_iFieldMaxPos, bIgnore ) )
		return nullptr;

	if ( bIgnore )
	{
		tBuilder.Warning ( R"(ignoring fields in "%s", using "_all")", tFields.Name() );
		tLimitSpec.Reset();
	}

	tLimitSpec.m_bFieldSpec = true;

	if ( bTerms )
	{
		if ( !tFields.IsArray() )
		{
			tBuilder.Warning ( "values of properties in \"terms\" should be an array" );
			return nullptr;
		}

		for ( const auto & tTerm : tFields )
		{
			if ( !tTerm.IsStr() )
			{
				tBuilder.Error ( "\"terms\" value should be a string" );
				return nullptr;
			}

			tTermsBuf += tTerm.SzVal();
		}

		szQuery = tTermsBuf.cstr();

	} else if ( tFields.IsObj() )
	{
		// matching with flags
		CSphString sError;
		JsonObj_c tQuery = ( bSingleTerm ? tFields.GetStrItem ( "value", sError ) : tFields.GetStrItem ( "query", sError ) );
		if ( !tQuery )
		{
			tBuilder.Error ( "%s", sError.cstr() );
			return nullptr;
		}

		szQuery = tQuery.SzVal();

		if ( !bPhrase )
		{
			JsonObj_c tOp = tFields.GetItem ( "operator" );
			if ( tOp ) // "and", "or"
			{
				eNodeOp = StrToNodeOp ( tOp.SzVal() );
				if ( eNodeOp==SPH_QUERY_TOTAL )
				{
					tBuilder.Error ( "unknown operator: \"%s\"", tOp.SzVal() );
					return nullptr;
				}
			}
		}
	} else
	{
		// simple list of keywords
		if ( !tFields.IsStr() )
		{
			tBuilder.Warning ( "values of properties in \"match\" should be strings or objects" );
			return nullptr;
		}

		szQuery = tFields.SzVal();
	}

	assert ( szQuery );

	XQNode_t * pNewNode = tBuilder.CreateNode ( tLimitSpec );
	pNewNode->SetOp ( eNodeOp );
	float fBoost = GetBoost ( tFields );
	tBuilder.CollectKeywords ( szQuery, pNewNode, tLimitSpec, fBoost );

	return pNewNode;
}


bool QueryParserJson_c::ConstructNodeOrFilter ( const JsonObj_c & tItem, CSphVector<XQNode_t *> & dNodes, QueryTreeBuilder_c & tBuilder ) const
{
	if ( !tItem )
		return true;

	// we created filters before, no need to process them again
	if ( IsFilter(tItem) )
	{
		tBuilder.m_bHasFilter = true;
		return true;
	}

	XQNode_t * pNode = ConstructNode ( tItem, tBuilder );
	if ( !pNode )
		return IsBoolNode ( tItem ); // need walk down the tree for compart mode

	dNodes.Add ( pNode );

	return true;
}


bool QueryParserJson_c::ConstructBoolNodeItems ( const JsonObj_c & tClause, CSphVector<XQNode_t *> & dItems, QueryTreeBuilder_c & tBuilder ) const
{
	ErrorPathGuard_t tGuard = tBuilder.ErrorAddPath ( tClause );
	if ( tClause.IsArray() )
	{
		for ( const auto & tObject : tClause )
		{
			if ( !tObject.IsObj() )
			{
				tBuilder.Error ( "\"%s\" array value should be an object", tClause.Name() );
				return false;
			}

			if ( !ConstructNodeOrFilter ( tObject[0], dItems, tBuilder ) )
				return false;
		}
	} else if ( tClause.IsObj() )
	{
		if ( !ConstructNodeOrFilter ( tClause[0], dItems, tBuilder ) )
			return false;
	} else
	{
		tBuilder.Error ( "\"%s\" value should be an object or an array", tClause.Name() );
		return false;
	}

	return true;
}


XQNode_t * QueryParserJson_c::ConstructBoolNode ( const JsonObj_c & tJson, QueryTreeBuilder_c & tBuilder ) const
{
	ErrorPathGuard_t tGuard = tBuilder.ErrorAddPath ( tJson );
	if ( !tJson.IsObj() )
	{
		tBuilder.Error ( "\"bool\" value should be an object" );
		return nullptr;
	}

	CSphVector<XQNode_t *> dMust, dShould, dMustNot;

	for ( const auto & tClause : tJson )
	{
		tBuilder.ResetNodesFlags();
		CSphString sName = tClause.Name();
		if ( sName=="must" )
		{
			if ( !ConstructBoolNodeItems ( tClause, dMust, tBuilder ) )
				return nullptr;
		} else if ( sName=="should" )
		{
			if ( !ConstructBoolNodeItems ( tClause, dShould, tBuilder ) )
				return nullptr;
			if ( tBuilder.m_bHasFilter && tBuilder.m_bHasFulltext )
			{
				tBuilder.Error ( "filter and full-text can be used together only inside \"must\" node" );
				return nullptr;
			}

		} else if ( sName=="must_not" )
		{
			if ( !ConstructBoolNodeItems ( tClause, dMustNot, tBuilder ) )
				return nullptr;
		} else if ( sName=="filter" )
		{
			if ( !ConstructBoolNodeItems ( tClause, dMust, tBuilder ) )
				return nullptr;
		} else if ( sName=="minimum_should_match" ) // FIXME!!! add to should as option
		{
			continue;
		} else
		{
			tBuilder.Error ( "unknown bool query type: \"%s\"", sName.cstr() );
			return nullptr;
		}
	}

	XQNode_t * pMustNode = nullptr;
	XQNode_t * pShouldNode = nullptr;
	XQNode_t * pMustNotNode = nullptr;

	XQLimitSpec_t tLimitSpec;

	if ( dMust.GetLength() )
	{
		// no need to construct AND node for a single child
		if ( dMust.GetLength()==1 )
			pMustNode = dMust[0];
		else
		{
			XQNode_t * pAndNode = tBuilder.CreateNode ( tLimitSpec );
			pAndNode->SetOp ( SPH_QUERY_AND );

			for ( auto & i : dMust )
				pAndNode->AddNewChild ( i);

			pMustNode = pAndNode;
		}
	}

	if ( dShould.GetLength() )
	{
		if ( dShould.GetLength()==1 )
			pShouldNode = dShould[0];
		else
		{
			XQNode_t * pOrNode = tBuilder.CreateNode ( tLimitSpec );
			pOrNode->SetOp ( SPH_QUERY_OR );

			for ( auto & i : dShould )
				pOrNode->AddNewChild (i);

			pShouldNode = pOrNode;
		}
	}

	// slightly different case - we need to construct the NOT node anyway
	if ( dMustNot.GetLength() )
	{
		XQNode_t * pNotNode = tBuilder.CreateNode ( tLimitSpec );
		pNotNode->SetOp ( SPH_QUERY_NOT );

		if ( dMustNot.GetLength()==1 )
		{
			pNotNode->AddNewChild ( dMustNot[0] );
		} else
		{
			XQNode_t * pOrNode = tBuilder.CreateNode ( tLimitSpec );
			pOrNode->SetOp ( SPH_QUERY_OR );

			for ( auto & i : dMustNot )
				pOrNode->AddNewChild ( i );

			pNotNode->AddNewChild (  pOrNode );
		}

		pMustNotNode = pNotNode;
	}

	int iTotalNodes = 0;
	iTotalNodes += pMustNode ? 1 : 0;
	iTotalNodes += pShouldNode ? 1 : 0;
	iTotalNodes += pMustNotNode ? 1 : 0;

	XQNode_t * pResultNode = nullptr;

	if ( !iTotalNodes )
		return nullptr;
	else if ( iTotalNodes==1 )
	{
		if ( pMustNode )
			pResultNode = pMustNode;
		else if ( pShouldNode )
			pResultNode = pShouldNode;
		else
			pResultNode = pMustNotNode;

		assert ( pResultNode );
	} else
	{
		pResultNode = pMustNode ? pMustNode : pMustNotNode;
		assert ( pResultNode );
		
		// combine 'must' and 'must_not' with AND
		if ( pMustNode && pMustNotNode )
		{
			XQNode_t * pAndNode = tBuilder.CreateNode(tLimitSpec);
			pAndNode->SetOp(SPH_QUERY_AND);
			pAndNode->AddNewChild ( pMustNode );
			pAndNode->AddNewChild ( pMustNotNode );

			pResultNode = pAndNode;
		}

		// combine 'result' node and 'should' node with MAYBE
		if ( pShouldNode )
		{
			XQNode_t * pMaybeNode = tBuilder.CreateNode ( tLimitSpec );
			pMaybeNode->SetOp ( SPH_QUERY_MAYBE );
			pMaybeNode->AddNewChild ( pResultNode );
			pMaybeNode->AddNewChild ( pShouldNode );

			pResultNode = pMaybeNode;
		}
	}

	return pResultNode;
}


XQNode_t * QueryParserJson_c::ConstructQLNode ( const JsonObj_c & tJson, QueryTreeBuilder_c & tBuilder ) const
{
	ErrorPathGuard_t tGuard = tBuilder.ErrorAddPath ( tJson );

	CSphString sQueryString;
	// query_string could be either {"query_string":{"query":"term"}} or {"query_string":"term"}
	if ( tJson.IsObj() )
	{
		CSphString sError;
		JsonObj_c tNestedQuery = tJson.GetStrItem ( "query", sError, false );
		if ( !tNestedQuery )
		{
			tBuilder.Error ( "\"query_string\" value should be an object with the \"query\" string" );
			return nullptr;
		}
		sQueryString = tNestedQuery.StrVal();
	}

	if ( sQueryString.IsEmpty() )
	{
		if ( tJson.IsStr() )
		{
			sQueryString = tJson.StrVal();
		} else
		{
			tBuilder.Error ( "\"query_string\" value should be an string" );
			return nullptr;
		}
	}

	XQQuery_t tParsed;
	tParsed.m_dZones = tBuilder.GetZone(); // should keep the same zone list for whole tree
	// no need to pass morph fields here as upper level does fixup
	if ( !sphParseExtendedQuery ( tParsed, tBuilder.FilterText ( sQueryString.cstr(), FieldFilterMode_e::QUERY ), tBuilder.GetQuery(), tBuilder.GetExecutionSettings(), tBuilder.GetQLTokenizer(), tBuilder.GetSchema(), tBuilder.GetDict(), tBuilder.GetIndexSettings(), nullptr ) )
	{
		tBuilder.Error ( "%s", tParsed.m_sParseError.cstr() );
		return nullptr;
	}

	if ( !tParsed.m_sParseWarning.IsEmpty() )
		tBuilder.Warning ( "%s", tParsed.m_sParseWarning.cstr() );

	XQNode_t * pRoot = tParsed.m_pRoot;
	tParsed.m_pRoot = nullptr;
	tBuilder.SetZone ( tParsed.m_dZones );
	return pRoot;
}


XQNode_t * QueryParserJson_c::ConstructMatchAllNode ( QueryTreeBuilder_c & tBuilder ) const
{
	XQLimitSpec_t tLimitSpec;
	XQNode_t * pNewNode = tBuilder.CreateNode ( tLimitSpec );
	pNewNode->SetOp ( SPH_QUERY_NULL );
	return pNewNode;
}

static bool IsFtMatch ( const CSphString & sName )
{
	return ( sName=="match" );
}

static bool IsFtTerms ( const CSphString & sName )
{
	return ( sName=="terms" );
}

static bool IsFtPhrase ( const CSphString & sName )
{
	return ( sName=="match_phrase" );
}

static bool IsFtTerm ( const CSphString & sName )
{
	return ( sName=="term" );
}

static bool IsFtMatchAll ( const CSphString & sName )
{
	return ( sName=="match_all" );
}

static bool IsFtQueryString ( const CSphString & sName )
{
	return ( sName=="query_string" );
}

static bool IsFtQueryStringSimple ( const CSphString & sName )
{
	return ( sName=="simple_query_string" );
}

bool IsFullText ( const CSphString & sName )
{
	return ( IsFtMatch ( sName ) || IsFtTerms ( sName ) || IsFtPhrase ( sName ) || IsFtTerm ( sName ) || IsFtMatchAll ( sName ) || IsFtQueryString ( sName ) || IsFtQueryStringSimple ( sName ));
}

XQNode_t * QueryParserJson_c::ConstructNode ( const JsonObj_c & tJson, QueryTreeBuilder_c & tBuilder ) const
{
	ErrorPathGuard_t tGuard = tBuilder.ErrorAddPath ( tJson );
	CSphString sName = tJson.Name();
	if ( !tJson || sName.IsEmpty() )
	{
		tBuilder.Error ( "empty json found" );
		return nullptr;
	}

	bool bMatch = IsFtMatch ( sName );
	bool bTerms = IsFtTerms ( sName );
	bool bPhrase = IsFtPhrase ( sName );
	bool bSingleTerm = IsFtTerm ( sName );
	if ( bMatch || bPhrase || bTerms || bSingleTerm )
	{
		tBuilder.m_bHasFulltext = true;
		return ConstructMatchNode ( tJson, bPhrase, bTerms, bSingleTerm, tBuilder );
	}

	if ( IsFtMatchAll ( sName ) )
	{
		tBuilder.m_bHasFulltext = true;
		return ConstructMatchAllNode ( tBuilder );
	}

	if ( IsBoolNode ( sName ) )
		return ConstructBoolNode ( tJson, tBuilder );

	if ( IsFtQueryString ( sName ) )
	{
		tBuilder.m_bHasFulltext = true;
		return ConstructQLNode ( tJson, tBuilder );
	}

	if ( IsFtQueryStringSimple ( sName ) && tJson.IsObj() )
	{
		tBuilder.m_bHasFulltext = true;
		return ConstructQLNode ( tJson.GetItem ( "query" ), tBuilder );
	}

	tBuilder.Error ( "unknown full-text node '%s'", sName.cstr() );
	return nullptr;
}

bool NonEmptyQuery ( const JsonObj_c & tQuery )
{
	return ( tQuery.HasItem("match")
	|| tQuery.HasItem("match_phrase")
	|| tQuery.HasItem("bool") )
	|| tQuery.HasItem("query_string");
}


//////////////////////////////////////////////////////////////////////////

static bool ParseSnippet ( const JsonObj_c & tSnip, CSphQuery & tQuery, CSphString & sError );
static bool ParseSort ( const JsonObj_c & tSort, JsonQuery_c & tQuery, bool & bGotWeight, CSphString & sError, CSphString & sWarning );
static bool ParseSelect ( const JsonObj_c & tSelect, CSphQuery & tQuery, CSphString & sError );
static bool ParseScriptFields ( const JsonObj_c & tExpr, CSphQuery & tQuery, CSphString & sError );
static bool ParseExpressions ( const JsonObj_c & tExpr, CSphQuery & tQuery, CSphString & sError );
static bool ParseDocFields ( const JsonObj_c & tDocFields, JsonQuery_c & tQuery, CSphString & sError );
static bool ParseAggregates ( const JsonObj_c & tAggs, JsonQuery_c & tQuery, CSphString & sError );
static bool HasFilterAggr ( const JsonAggr_t & tAggr );

static bool ParseIndex ( const JsonObj_c & tRoot, SqlStmt_t & tStmt, CSphString & sError )
{
	if ( !tRoot )
	{
		sError.SetSprintf ( "unable to parse: %s", tRoot.GetErrorPtr() );
		return false;
	}

	JsonObj_c tIndex = tRoot.GetStrItem ( "table", sError );
	if ( !tIndex )
	{
		tIndex = tRoot.GetStrItem ( "index", sError, true );
		if ( !tIndex )
			return false;

		sError = "";
	}

	tStmt.m_sIndex = tIndex.StrVal();
	tStmt.m_sIndex.ToLower();
	tStmt.m_tQuery.m_sIndexes = tStmt.m_sIndex;

	const char * sIndexStart = strchr ( tStmt.m_sIndex.cstr(), ':' );
	if ( sIndexStart!=nullptr )
	{
		const char * sIndex = tStmt.m_sIndex.cstr();
		sError.SetSprintf ( "wrong table at cluster syntax, use \"cluster\": \"%.*s\" and \"index\": \"%s\" properties, instead of '%s'",
			(int)(sIndexStart-sIndex), sIndex, sIndexStart+1, sIndex );
		return false;
	}

	return true;
}


static bool ParseDocId ( const JsonObj_c & tRoot, bool bArrayIds, DocID_t & tDocId, CSphString & sError )
{
	JsonObj_c tId = tRoot.GetItem ( "id" );
	if ( tId )
	{
		if ( !tId.IsInt() && !tId.IsUint() && !tId.IsStr() && !tId.IsArray() )
		{
			sError = "Document ids should be integer, string, or array of integers/strings";
			return false;
		}

		if ( !bArrayIds && tId.IsArray() )
		{
			sError = "Document ids should be integer or string";
			return false;
		}

		if ( !tId.IsArray() )
		{
			if ( tId.IsInt() && tId.IntVal()<0 )
			{
				sError = "Negative document ids are not allowed";
				return false;
			}
		} else
		{
			if ( !tId.Size() )
			{
				sError = "Document ids should not be an empty array";
				return false;
			}

			bool bGotString = false;
			bool bGotNumeric = false;
			for ( const auto & tItem : tId )
			{
				if ( !tItem.IsInt() && !tItem.IsUint() && !tItem.IsStr() )
				{
					sError = "Document ids should be integer or string";
					return false;
				}
				if ( tItem.IsInt() && tItem.IntVal()<0 )
				{
					sError = "Negative document ids are not allowed";
					return false;
				}

				bGotString |= tItem.IsStr();
				bGotNumeric |= tItem.IsInt() || tItem.IsUint();
			}

			if ( bGotString && bGotNumeric )
			{
				sError = "Document ids should be integer";
				return false;
			}
		}
	}

	if ( tId && !tId.IsArray() && !tId.IsStr() )
		tDocId = tId.IntVal();
	else
		tDocId = 0; 	// enable auto-id

	return true;
}

static bool ParseIndexId ( const JsonObj_c & tRoot, bool bArrayIds, SqlStmt_t & tStmt, DocID_t & tDocId, CSphString & sError )
{
	if ( !ParseIndex ( tRoot, tStmt, sError ) )
		return false;

	return ParseDocId ( tRoot, bArrayIds, tDocId, sError );
}

static bool ParseCluster ( const JsonObj_c & tRoot, SqlStmt_t & tStmt, CSphString & sError )
{
	if ( !tRoot )
	{
		sError.SetSprintf ( "unable to parse: %s", tRoot.GetErrorPtr() );
		return false;
	}

	// cluster is optional
	JsonObj_c tCluster = tRoot.GetStrItem ( "cluster", sError, true );
	if ( tCluster )
		tStmt.m_sCluster = tCluster.StrVal();

	return true;
}


std::unique_ptr<QueryParser_i> sphCreateJsonQueryParser()
{
	return std::make_unique<QueryParserJson_c>();
}


// the values are int64 in JSON, but int in CSphQuery; don't let them wrap around
static bool GetIntLimit ( const JsonObj_c & tItem, int & iValue, CSphString & sError )
{
	int64_t iVal = tItem.IntVal();
	if ( iVal<INT_MIN || iVal>INT_MAX )
	{
		sError.SetSprintf ( "%s out of bounds (%s=" INT64_FMT ")", tItem.Name(), tItem.Name(), iVal );
		return false;
	}

	iValue = (int)iVal;
	return true;
}


static bool ParseLimits ( const JsonObj_c & tRoot, CSphQuery & tQuery, CSphString & sError )
{
	JsonObj_c tLimit = tRoot.GetIntItem ( "limit", "size", sError );
	if ( !sError.IsEmpty() )
		return false;

	if ( tLimit && !GetIntLimit ( tLimit, tQuery.m_iLimit, sError ) )
		return false;

	JsonObj_c tOffset = tRoot.GetIntItem ( "offset", "from", sError );
	if ( !sError.IsEmpty() )
		return false;

	if ( tOffset && !GetIntLimit ( tOffset, tQuery.m_iOffset, sError ) )
		return false;

	JsonObj_c tCutoff = tRoot.GetIntItem ( "cutoff", sError, true );
	if ( !sError.IsEmpty() )
		return false;

	if ( tCutoff && !GetIntLimit ( tCutoff, tQuery.m_iCutoff, sError ) )
		return false;

	JsonObj_c tMaxMatches = tRoot.GetIntItem ( "max_matches", sError, true );
	if ( !sError.IsEmpty() )
		return false;

	if ( tMaxMatches )
	{
		if ( !GetIntLimit ( tMaxMatches, tQuery.m_iMaxMatches, sError ) )
			return false;

		tQuery.m_bExplicitMaxMatches = true;
	}

	return true;
}


static bool ParseOptions ( const JsonObj_c & tOptions, CSphQuery & tQuery, CSphString & sError )
{
	if ( !tOptions.IsObj() )
	{	
		sError = "\"options\" property value should be an object";
		return false;
	}

	for ( const auto & i : tOptions )
	{
		AddOption_e eAdd = AddFuzzyOption ( tQuery, i, sError );
		if ( eAdd==AddOption_e::FAILED )
			return false;
		if ( eAdd==AddOption_e::ADDED )
			continue;

		CSphString sOpt = i.Name();
		if ( i.IsInt() || i.IsBool() )
			eAdd = AddOption ( tQuery, sOpt, i.StrVal(), i.IntVal(), STMT_SELECT, sError );
		else if ( i.IsStr() )
		{
			CSphString sRanker = i.StrVal();
			CSphString sExpr;

			if ( sphSplitRankerCall ( i.StrVal(), sRanker, sExpr ) )
			{
				sExpr.Unquote();
				eAdd = ::AddOptionRanker ( tQuery, sOpt, sRanker, [sExpr]{ return sExpr; }, STMT_SELECT, sError );
			}

			if ( eAdd==AddOption_e::NOT_FOUND )
				eAdd = AddOption ( tQuery, sOpt, i.StrVal(), i.StrVal(), [&i]{ return i.StrVal(); }, STMT_SELECT, sError );
		}
		else if ( i.IsObj() )
		{
			CSphVector<CSphNamedVariant> dNamed;
			for ( const auto & tNamed : i )
			{
				if ( !tNamed.IsInt() && !tNamed.IsDbl() )
				{
					sError.SetSprintf ( "\"%s\" property of \"%s\"' option should be numeric", sOpt.cstr(), tNamed.Name() );
					return false;
				}

				auto& dNewNamed = dNamed.Add();
				dNewNamed.m_sKey = tNamed.Name();
				if ( tNamed.IsDbl() )
				{
					dNewNamed.m_fValue = (float)tNamed.DblVal();
					dNewNamed.m_iValue = (int64_t)tNamed.DblVal();
					dNewNamed.m_eType = VariantType_e::FLOAT;
				}
				else
				{
					dNewNamed.m_iValue = tNamed.IntVal();
					dNewNamed.m_fValue = (float)tNamed.IntVal();
					dNewNamed.m_eType = VariantType_e::BIGINT;
				}
			}

			eAdd = ::AddOption ( tQuery, sOpt, dNamed, STMT_SELECT, sError );
		}

		if ( eAdd==AddOption_e::NOT_FOUND )
		{
			sError.SetSprintf ( "unknown option '%s'", sOpt.cstr () );
			return false;
		}
		else if ( eAdd==AddOption_e::FAILED )
			return false;
	}

	return true;
}


static bool ParseOptions ( const JsonObj_c & tRoot, ParsedJsonQuery_t & tPJQuery, CSphString & sError )
{
	CSphQuery & tQuery = tPJQuery.m_tQuery;

	// different from SQL: in sql it is requested by default
	tQuery.m_tScrollSettings.m_bRequested = false;

	JsonObj_c tOptions = tRoot.GetItem("options");
	if ( !tOptions )
		return true;

	if ( tQuery.m_eJoinType!=JoinType_e::NONE )
		for ( const auto & i : tOptions )
		{
			if ( !i.IsObj() )
				continue;

			CSphString sTable = i.Name();
			sTable.ToLower();

			StrVec_t dQueryIndexes;
			ParseIndexList ( tQuery.m_sIndexes, dQueryIndexes );

			bool bLeftTable = false;
			for ( const auto & i : dQueryIndexes )
				if ( sTable==i )
				{
					bLeftTable = true;
					break;
				}

			if ( bLeftTable )
				return ParseOptions ( i, tQuery, sError );

			if ( sTable==tQuery.m_sJoinIdx )
				return ParseOptions ( i, tPJQuery.m_tJoinQueryOptions, sError );

			sError.SetSprintf ( "Unknown table '%s' in OPTIONS", sTable.cstr() );
			return false;
		}

	return ParseOptions ( tOptions, tQuery, sError );
}


static bool FillQueryVec ( KnnSearchSettings_t & tKNN, const JsonObj_c & tQueryVec, CSphString & sError )
{
	for ( const auto & tArrayItem : tQueryVec )
		{
			if ( !tArrayItem.IsInt() && !tArrayItem.IsDbl() )
			{
				sError = "\"query_vector\" items should be integer of float";
				return false;
			}

			tKNN.m_dVec.Add ( tArrayItem.FltVal() );
		}

	return true;
}


// some clients send 64-bit ids as strings, because their numbers would lose digits
static bool FetchIntOrDigits ( const JsonObj_c & tJson, const char * szName, int64_t & iValue, bool & bFound, CSphString & sError )
{
	JsonObj_c tItem = tJson.GetItem ( szName );
	if ( tItem && tItem.IsStr() && *tItem.SzVal() && strspn ( tItem.SzVal(), "0123456789" )==strlen ( tItem.SzVal() ) )
	{
		errno = 0;
		iValue = (int64_t)strtoull ( tItem.SzVal(), nullptr, 10 );
		bFound = !errno;
		if ( !bFound )
			sError.SetSprintf ( "%s out of bounds (%s=%s)", szName, szName, tItem.SzVal() );
		return bFound;
	}

	// document ids go up to the largest unsigned number
	if ( !tItem || !tItem.IsUint() )
		tItem = tJson.GetIntItem ( szName, sError, true );
	bFound = (bool)tItem;
	if ( bFound )
		iValue = tItem.IntVal();
	return sError.IsEmpty();
}


static bool ParseSingleKNN ( const JsonObj_c & tJson, KnnSearchSettings_t & tKNN, CSphQuery & tQuery, CSphString & sError )
{
	if ( !tJson.FetchStrItem ( tKNN.m_sAttr, "field", sError, true ) )	return false;

	int64_t iK = -1;
	bool bHasK = false;
	if ( !FetchIntOrDigits ( tJson, "k", iK, bHasK, sError ) )
		return false;

	if ( bHasK )
	{
		if ( iK<INT_MIN || iK>INT_MAX )
		{
			sError.SetSprintf ( "k out of bounds (k=" INT64_FMT ")", iK );
			return false;
		}

		tKNN.m_iK = (int)iK;
		if ( tKNN.m_iK <= 0 )
		{
			sError = "k parameter must be positive";
			return false;
		}
	}
	else
		tKNN.m_iK = -1;

	if ( !tJson.FetchIntItem ( tKNN.m_iEf, "ef", sError, true ) )	return false;
	if ( tKNN.m_iEf < 0 )
	{
		sError = "ef parameter must be non-negative";
		return false;
	}
	if ( !tJson.FetchBoolItem ( tKNN.m_bRescore, "rescore", sError, true ) )			return false;
	if ( !tJson.FetchBoolItem ( tKNN.m_bFullscan, "fullscan", sError, true ) )			return false;
	if ( !tJson.FetchBoolItem ( tKNN.m_bPrefilter, "prefilter", sError, true ) )		return false;

	JsonObj_c tEarlyTermination = tJson.GetBoolItem ( "early_termination", sError, true );
	if ( tEarlyTermination )
		tKNN.m_eTerminationPolicy = tEarlyTermination.BoolVal() ? knn::HNSWTerminationPolicy_e::QUANTILE : knn::HNSWTerminationPolicy_e::NONE;

	if ( !tJson.FetchFltItem ( tKNN.m_fOversampling, "oversampling", sError, true ) )	return false;
	if ( tKNN.m_fOversampling < 1.0f )
	{
		sError = "oversampling parameter must be >= 1.0";
		return false;
	}

	if ( !tJson.FetchStrItem ( tKNN.m_sAlias, "name", sError, true ) )	return false;

	int64_t iDocId = 0;
	bool bHasDocId = false;
	if ( !FetchIntOrDigits ( tJson, "doc_id", iDocId, bHasDocId, sError ) )
		return false;

	JsonObj_c tQueryVec = tJson.GetArrayItem ( "query_vector", sError, true );
	if ( bHasDocId )
	{
		if ( tQueryVec || tJson.GetItem("query") )
		{
			sError = R"("doc_id" cannot be used together with "query" or "query_vector")";
			return false;
		}

		if ( tKNN.m_sAttr.IsEmpty() )
		{
			sError = R"("doc_id" requires "field")";
			return false;
		}

		tKNN.m_tDocId = iDocId;
	}
	else if ( tQueryVec )
	{
		if ( !FillQueryVec ( tKNN, tQueryVec, sError ) )
			return false;
	}
	else
	{
		JsonObj_c tQueryItem = tJson.GetItem("query");
		if ( !tQueryItem )
			return false;

		if ( tQueryItem.IsArray() )
		{
			if ( !FillQueryVec ( tKNN, tQueryItem, sError ) )
				return false;
		}
		else if ( tQueryItem.IsStr() )
			tKNN.m_sEmbStr = tQueryItem.StrVal();
		else
		{
			sError = "\"query\" property value should be string or a vector";
			return false;
		}
	}

	return true;
}


static bool ParseHybridQuery ( const JsonObj_c & tHybridQuery, CSphQuery & tQuery, CSphString & sError )
{
	if ( !tHybridQuery.IsObj() )
	{
		sError = "\"hybrid\" property value should be an object";
		return false;
	}

	CSphString sHybridText;
	if ( !tHybridQuery.FetchStrItem ( sHybridText, "query", sError ) )
		return false;

	// set default select list (same as ParseJsonQueryFilters does)
	CSphQueryItem & tItem = tQuery.m_dItems.Add();
	tItem.m_sExpr = "*";
	tItem.m_sAlias = "*";
	tQuery.m_sSelect = "*";

	// set text search
	tQuery.m_sQuery = sHybridText;
	tQuery.m_sRawQuery = sHybridText;

	// set KNN with auto-embeddings
	auto & tKNN = tQuery.m_dKnnSettings.Add();
	tKNN.m_iK = -1;
	tKNN.m_sEmbStr = sHybridText;

	// optional field override
	CSphString sField;
	if ( !tHybridQuery.FetchStrItem ( sField, "field", sError, true ) )
		return false;
	if ( !sField.IsEmpty() )
		tKNN.m_sAttr = sField;

	tQuery.m_bHybridSearch = true;
	return true;
}


static bool ParseKNNQuery ( const JsonObj_c & tJson, CSphQuery & tQuery, CSphString & sError, CSphString & sWarning )
{
	if ( !tJson )
		return true;

	if ( tJson.IsArray() )
	{
		// array of KNN objects
		for ( const auto & tItem : tJson )
		{
			if ( !tItem.IsObj() )
			{
				sError = "\"knn\" array items should be objects";
				return false;
			}

			auto & tKNN = tQuery.m_dKnnSettings.Add();
			if ( !ParseSingleKNN ( tItem, tKNN, tQuery, sError ) )
				return false;
		}
		return true;
	}

	if ( !tJson.IsObj() )
	{
		sError = "\"knn\" property value should be an object or array";
		return false;
	}

	auto & tKNN = tQuery.m_dKnnSettings.Add();
	return ParseSingleKNN ( tJson, tKNN, tQuery, sError );
}


static bool ParseOnCond ( const JsonObj_c & tRoot, CSphString & sIdx, CSphString & sAttr, ESphAttr & eType, CSphString & sError )
{
	CSphString sType;
	if ( !tRoot.FetchStrItem ( sIdx, "table", sError ) ) return false;
	if ( !tRoot.FetchStrItem ( sAttr, "field", sError ) ) return false;
	if ( !tRoot.FetchStrItem ( sType, "type", sError, true ) ) return false;
	CanonicalizeIndexName ( sIdx );
	sphColumnToLowercase ( const_cast<char*>( sAttr.cstr() ) );

	if ( !sType.IsEmpty() )
	{
		if ( sType=="int" || sType=="integer" )
			eType = SPH_ATTR_INTEGER;
		else if ( sType=="float" )
			eType = SPH_ATTR_FLOAT;
		else if ( sType=="string" )
			eType = SPH_ATTR_STRING;
		else
		{
			sError.SetSprintf ( "unknown \"type\" value: \"%s\"", sType.cstr() );
			return false;
		}
	}

	return true;
}


static bool ParseOnFilter ( const JsonObj_c & tRoot, OnFilter_t & tOnFilter, CSphString & sError )
{
	if ( !tRoot.IsObj() )
	{
		sError = "\"on\" items should be objects";
		return false;
	}

	CSphString sOp;
	if ( !tRoot.FetchStrItem ( sOp, "operator", sError ) )
		return false;

	if ( sOp!="eq" )
	{
		sError = "Unknown \"operator\" value";
		return false;
	}

	JsonObj_c tLeft = tRoot.GetObjItem ( "left", sError );
	if ( !tLeft )
		return false;

	JsonObj_c tRight = tRoot.GetObjItem ( "right", sError );
	if ( !tRight )
		return false;

	if ( !ParseOnCond ( tLeft, tOnFilter.m_sIdx1, tOnFilter.m_sAttr1, tOnFilter.m_eTypeCast1, sError ) )
		return false;

	if ( !ParseOnCond ( tRight, tOnFilter.m_sIdx2, tOnFilter.m_sAttr2, tOnFilter.m_eTypeCast2, sError ) )
		return false;

	return true;
}


static bool ParseJoin ( const JsonObj_c & tRoot, CSphQuery & tQuery, CSphString & sError, CSphString & sWarning )
{
	JsonObj_c tJoin = tRoot.GetArrayItem ( "join", sError, true );
	if ( !tJoin )
		return true;

	int iNumJoins = 0;
	for ( const auto & tJoinItem : tJoin )
	{
		if ( iNumJoins>0 )
		{
			sError = "Only single table joins are currently supported";
			return false;
		}

		CSphString sJoinType;
		if ( !tJoinItem.FetchStrItem ( sJoinType, "type", sError ) )
			return false;

		if ( sJoinType=="inner" )
			tQuery.m_eJoinType = JoinType_e::INNER;
		else if ( sJoinType=="left" )
			tQuery.m_eJoinType = JoinType_e::LEFT;
		else
		{	
			sError.SetSprintf ( "unknown join type '%s'", sJoinType.cstr() );
			return false;
		}

		if ( !tJoinItem.FetchStrItem ( tQuery.m_sJoinIdx, "table", sError ) )
			return false;
		CanonicalizeIndexName ( tQuery.m_sJoinIdx );

		JsonObj_c tMatchQuery = tJoinItem.GetObjItem ( "query", sError, true );
		if ( tMatchQuery )
		{
			CSphQuery tStubQuery;
			CSphString sStubWarning;
			if ( !ParseJsonQueryFilters ( tMatchQuery, tStubQuery, sError, sStubWarning ) )
				return false;

			if ( tStubQuery.m_dFilters.GetLength() )
			{
				sError = "only fulltext is allowed in joined queries; place filters in the main query";
				return false;
			}
			
			tQuery.m_sJoinQuery = tMatchQuery.AsString();
		}
		
		JsonObj_c tOn = tJoinItem.GetArrayItem ( "on", sError );
		if ( !tOn )
			return false;

		for ( const auto & tCond : tOn )
		{
			OnFilter_t tOnFilter;
			if ( !ParseOnFilter ( tCond, tOnFilter, sError ) )
				return false;

			tQuery.m_dOnFilters.Add(tOnFilter);
		}

		iNumJoins++;
	}

	return true;
}


bool sphParseJsonQuery ( Str_t sQuery, ParsedJsonQuery_t & tPJQuery )
{
	JsonObj_c tRoot ( sQuery );
	tPJQuery.m_tQuery.m_sRawQuery = sQuery;

	return sphParseJsonQuery ( tRoot, tPJQuery );
}


bool sphParseJsonQuery ( const JsonObj_c & tRoot, ParsedJsonQuery_t & tPJQuery )
{
	TlsMsg::ResetErr();
	if ( !tRoot )
		return TlsMsg::Err ( "unable to parse: %s", tRoot.GetErrorPtr() );

	TLS_MSG_STRING ( sError );
	JsonObj_c tIndex = tRoot.GetStrItem ( "table", sError );
	if ( !tIndex )
	{
		tIndex = tRoot.GetStrItem ( "index", sError, true );
		if ( !tIndex )
			return false;

		sError = "";
	}

	auto & tQuery = tPJQuery.m_tQuery;

	tQuery.m_sIndexes = tIndex.StrVal();
	if ( tQuery.m_sIndexes==g_szAll )
		tQuery.m_sIndexes = "*";

	if ( !ParseLimits ( tRoot, tQuery, sError ) )
		return false;

	JsonObj_c tJsonQuery = tRoot.GetItem("query");
	JsonObj_c tKNNQuery = tRoot.GetItem("knn");
	JsonObj_c tHybridQuery = tRoot.GetItem("hybrid");

	if ( tHybridQuery && tKNNQuery )
	{
		sError = "\"hybrid\" and \"knn\" cannot be used together";
		return false;
	}

	if ( tHybridQuery )
	{
		if ( !ParseHybridQuery ( tHybridQuery, tQuery, sError ) )
			return false;
	}
	else
	{
		// parse KNN settings first so HasKnn() is available for prefilter/postfilter decisions
		if ( !ParseKNNQuery ( tKNNQuery, tQuery, sError, tPJQuery.m_sWarning ) )
			return false;

		// common code used by search queries and update/delete by query
		if ( !ParseJsonQueryFilters ( tJsonQuery, tQuery, sError, tPJQuery.m_sWarning ) )
			return false;

		// legacy: parse "filter" nested inside the "knn" object (deprecated, pre-prefilter syntax)
		if ( tKNNQuery && tKNNQuery.HasItem("filter") )
		{
			if ( tQuery.m_bHybridSearch )
			{
				sError = "\"filter\" inside \"knn\" is not supported in hybrid search; move filters to the \"query\" object";
				return false;
			}

			if ( !ParseJsonQueryFilters ( tKNNQuery, tQuery, sError, tPJQuery.m_sWarning ) )
				return false;
		}

	}

	if ( !ParseJoin ( tRoot, tQuery, sError, tPJQuery.m_sWarning ) )
		return false;

	// parse options before checking hybrid mode (fusion_method may be set in options)
	if ( !ParseOptions ( tRoot, tPJQuery, sError ) )
		return false;

	// single KNN + no text query + fusion_method makes no sense (nothing to fuse);
	// but multiple KNN entries without text is valid KNN-only fusion
	if ( tQuery.m_bHybridSearch && tQuery.m_sQuery.IsEmpty() && !tJsonQuery && tQuery.m_dKnnSettings.GetLength() < 2 )
	{
		sError = "hybrid search requires both a \"query\" and a \"knn\" entry";
		return false;
	}

	if ( tQuery.HasMultipleKnn() && !tQuery.m_bHybridSearch )
	{
		sError = "multiple KNN clauses require hybrid fusion (set fusion_method='rrf')";
		return false;
	}

	if ( !tRoot.FetchBoolItem ( tPJQuery.m_bProfile, "profile", sError, true ) )
		return false;

	if ( !tRoot.FetchIntItem ( tPJQuery.m_iPlan, "plan", sError, true ) )
		return false;

	// expression columns go first to select list
	JsonObj_c tScriptFields = tRoot.GetItem ( "script_fields" );
	if ( tScriptFields && !ParseScriptFields ( tScriptFields, tQuery, sError ) )
		return false;

	// a synonym to "script_fields"
	JsonObj_c tExpressions = tRoot.GetItem ( "expressions" );
	if ( tExpressions && !ParseExpressions ( tExpressions, tQuery, sError ) )
		return false;

	JsonObj_c tSnip = tRoot.GetObjItem ( "highlight", sError, true );
	if ( tSnip )
	{
		if ( !ParseSnippet ( tSnip, tQuery, sError ) )
			return false;
	}
	else if ( !sError.IsEmpty() )
		return false;

	JsonObj_c tSort = tRoot.GetItem("sort");
	if ( tSort && !( tSort.IsArray() || tSort.IsObj() ) )
	{
		sError = "\"sort\" property value should be an array or an object";
		return false;
	}

	if ( tSort )
	{
		bool bGotWeight = false;
		if ( !ParseSort ( tSort, tQuery, bGotWeight, sError, tPJQuery.m_sWarning ) )
			return false;

		JsonObj_c tTrackScore = tRoot.GetBoolItem ( "track_scores", sError, true );
		if ( !sError.IsEmpty() )
			return false;

		bool bTrackScore = tTrackScore && tTrackScore.BoolVal();
		if ( !bGotWeight && !bTrackScore )
			tQuery.m_eRanker = SPH_RANK_NONE;
	}
	else
	{
		// set defaults
		tQuery.m_eSort = SPH_SORT_EXTENDED;
		tQuery.m_sSortBy = "@weight desc";
		tQuery.m_sOrderBy = "@weight desc";
	}

	// source \ select filter
	JsonObj_c tSelect = tRoot.GetItem("_source");
	bool bParsedSelect = ( !tSelect || ParseSelect ( tSelect, tQuery, sError ) );
	if ( !bParsedSelect )
		return false;

	// docvalue_fields
	JsonObj_c tDocFields = tRoot.GetItem ( "docvalue_fields" );
	if ( tDocFields && !ParseDocFields ( tDocFields, tQuery, sError ) )
		return false;

	// aggs
	JsonObj_c tFacetFilterMode = tRoot.GetItem ( "facet_filter_mode" );
	if ( tFacetFilterMode )
	{
		FacetFilterMode_e eMode = FacetFilterMode_e::Strict;
		if ( !ParseFacetFilterMode ( tFacetFilterMode, eMode, sError, "facet_filter_mode" ) )
			return false;
		tQuery.m_tFacetFilter.m_tMode = eMode;
	}
	JsonObj_c tAggs = tRoot.GetItem ( "aggs" );
	if ( tAggs && !ParseAggregates ( tAggs, tQuery, sError ) )
		return false;

	// these keep the text apart from the filters, so the condition of a bucket can not be added to the search
	if ( !tQuery.m_dKnnSettings.IsEmpty() && tQuery.m_dAggs.any_of ( HasFilterAggr ) )
	{
		sError = R"("filter" and "filters" aggregations are not supported with "knn" and "hybrid")";
		return false;
	}

	if ( !SetupScroll ( tQuery, sError ) )
		return false;

	SetupKNNLimit(tQuery);

	return true;
}


bool ParseJsonInsert ( const JsonObj_c & tRoot, SqlStmt_t & tStmt, DocID_t & tDocId, bool bReplace, CSphString & sError )
{
	if ( !ParseIndexId ( tRoot, false, tStmt, tDocId, sError ) )
		return false;

	if ( !ParseCluster ( tRoot, tStmt, sError ) )
		return false;

	JsonObj_c tJsonId = tRoot.GetItem ( "id" );
	if ( tJsonId )
	{
		tStmt.m_dInsertSchema.Add ( sphGetDocidName() );
		SqlInsert_t & tId = tStmt.m_dInsertValues.Add();
		if ( tJsonId.IsStr() )
		{
			tId.m_iType = SqlInsert_t::QUOTED_STRING;
			tId.m_sVal = tJsonId.StrVal();
		} else
		{
			tId.m_iType = SqlInsert_t::CONST_INT;
			tId.SetValueInt ( (uint64_t)tDocId, false );
		}
	}

	// "doc" is optional
	JsonObj_c tSource = tRoot.GetItem("doc");

	return ParseJsonInsertSource ( tSource, tStmt, bReplace, sError );
}

static bool ParseJsonInsertSource ( const JsonObj_c & tSource, StrVec_t & dInsertSchema, CSphVector<SqlInsert_t> & dInsertValues, CSphString & sError )
{
	if ( !tSource )
		return true;

	for ( const auto & tItem : tSource )
	{
		dInsertSchema.Add ( tItem.Name() );
		dInsertSchema.Last().ToLower();

		SqlInsert_t & tNewValue = dInsertValues.Add();
		if ( tItem.IsStr() || tItem.IsNull() )
		{
			tNewValue.m_iType = ( tItem.IsStr() ? SqlInsert_t::QUOTED_STRING : SqlInsert_t::TOK_NULL );
			tNewValue.m_sVal = tItem.StrVal();
		} else if ( tItem.IsDbl() )
		{
			tNewValue.m_iType = SqlInsert_t::CONST_FLOAT;
			tNewValue.m_fVal = tItem.FltVal();
		} else if ( tItem.IsInt() || tItem.IsBool() || tItem.IsUint() )
		{
			tNewValue.m_iType = SqlInsert_t::CONST_INT;
			tNewValue.SetValueInt ( tItem.IntVal() );
		} else if ( tItem.IsArray() || tItem.IsObj() )
		{
			// could be either object or array
			// all fit to JSON attribute
			// array of int fits MVA attribute
			tNewValue.m_sVal = tItem.AsString();

			bool bMVA = false;

			if ( tItem.IsArray() )
			{
				// nested array of arrays => float_vector_array literal, e.g. [[1,2],[3,4]].
				bool bNested = tItem.Size() && tItem.begin().IsArray();
				if ( bNested )
				{
					tNewValue.m_iType = SqlInsert_t::CONST_MVA;
					tNewValue.m_pVals = new RefcountedVector_c<AttrValue_t>;
					tNewValue.m_dGroupLens.Reset();

					bMVA = true;
					for ( const auto & tGroup : tItem )
					{
						if ( !tGroup.IsArray() )
						{
							sError.SetSprintf ( "field '%s': mixed nested and scalar elements in a vector array", tItem.Name() );
							return false;
						}

						int iLen = 0;
						for ( const auto & tArrayItem : tGroup )
						{
							if ( !tArrayItem.IsInt() && !tArrayItem.IsDbl() )
							{
								sError.SetSprintf ( "field '%s': vector elements should be numeric", tItem.Name() );
								return false;
							}

							tNewValue.m_pVals->Add ( { tArrayItem.IntVal(), (float)tArrayItem.FltVal(), tArrayItem.IsDbl() } );
							iLen++;
						}

						tNewValue.m_dGroupLens.Add(iLen);
					}
				}
				else
				{
					tNewValue.m_iType = SqlInsert_t::CONST_MVA;
					tNewValue.m_pVals = new RefcountedVector_c<AttrValue_t>;
					for ( const auto & tArrayItem : tItem )
					{
						if ( !tArrayItem.IsInt() && !tArrayItem.IsDbl() )
							break;

						tNewValue.m_pVals->Add ( { tArrayItem.IntVal(), tArrayItem.FltVal() } );
						bMVA = true;
					}
					if ( !bMVA && !tItem.Size() )
						bMVA = true;
				}
			}

			if ( !bMVA )
			{
				tNewValue.m_iType = SqlInsert_t::QUOTED_STRING;
				tNewValue.m_pVals = nullptr;
			}

		} else
		{
			sError.SetSprintf ( "unsupported value type '%s' in field '%s'", tItem.TypeName(), tItem.Name() );
			return false;
		}
	}

	return true;
}

bool ParseJsonInsertSource ( const JsonObj_c & tSource, SqlStmt_t & tStmt, bool bReplace, CSphString & sError )
{
	tStmt.m_eStmt = bReplace ? STMT_REPLACE : STMT_INSERT;

	if ( !ParseJsonInsertSource ( tSource, tStmt.m_dInsertSchema, tStmt.m_dInsertValues, sError ) )
		return false;

	if ( !tStmt.CheckInsertIntegrity() )
	{
		sError = "wrong number of values";
		return false;
	}

	return true;
}


bool sphParseJsonInsert ( Str_t sInsert, SqlStmt_t & tStmt, DocID_t & tDocId, bool bReplace, CSphString & sError )
{
	JsonObj_c tRoot ( sInsert );
	return ParseJsonInsert ( tRoot, tStmt, tDocId, bReplace, sError );
}


static bool ParseUpdateDeleteQueries ( const JsonObj_c & tRoot, bool bDelete, SqlStmt_t & tStmt, DocID_t & tDocId, CSphString & sError )
{	
	tStmt.m_tQuery.m_sSelect = "id";
	if ( !ParseIndex ( tRoot, tStmt, sError ) )
		return false;

	if ( !ParseCluster ( tRoot, tStmt, sError ) )
		return false;

	JsonObj_c tId = tRoot.GetItem ( "id" );
	if ( tId )
	{
		if ( !ParseIndexId ( tRoot, bDelete, tStmt, tDocId, sError ) )
			return false;

		CSphFilterSettings & tFilter = tStmt.m_tQuery.m_dFilters.Add();
		if ( bDelete && tId.IsArray() )
		{
			bool bStringIds = tId.Size() && tId[0].IsStr();
			tFilter.m_eType = bStringIds ? SPH_FILTER_STRING_LIST : SPH_FILTER_VALUES;
			for ( const auto & tItem : tId )
			{
				if ( bStringIds )
					tFilter.m_dStrings.Add ( tItem.StrVal() );
				else
					tFilter.m_dValues.Add ( tItem.IntVal() );
			}

			if ( !bStringIds )
			{
				tDocId = tFilter.m_dValues[0];
				tFilter.m_dValues.Sort();
			}

		} else if ( tId.IsStr() )
		{
			tFilter.m_eType = SPH_FILTER_STRING;
			tFilter.m_dStrings.Add ( tId.StrVal() );
		} else
		{
			tFilter.m_eType = SPH_FILTER_VALUES;
			tFilter.m_dValues.Add ( tId.IntVal() );
		}
		tFilter.m_sAttrName = "id";

		if ( !tId.IsArray() )
			tDocId = tFilter.m_dValues.GetLength() ? tFilter.m_dValues[0] : 0;
	}

	// "query" is optional
	JsonObj_c tQuery = tRoot.GetItem("query");
	if ( tQuery && tId )
	{
		sError = R"(both "id" and "query" specified)";
		return false;
	}

	CSphString sWarning; // fixme: add to results
	if ( !ParseJsonQueryFilters ( tQuery, tStmt.m_tQuery, sError, sWarning ) )
		return false;

	// JSON update/delete queries collect matching internal numeric docids independently
	// of the select list. Drop the default '*' projection added for regular JSON searches.
	tStmt.m_tQuery.m_dItems.Resize ( 0 );
	tStmt.m_tQuery.m_sSelect = "";

	return true;
}


bool ParseJsonUpdate ( const JsonObj_c & tRoot, SqlStmt_t & tStmt, DocID_t & tDocId, CSphString & sError )
{
	CSphAttrUpdate & tUpd = tStmt.AttrUpdate();

	tStmt.m_eStmt = STMT_UPDATE;

	if ( !ParseUpdateDeleteQueries ( tRoot, false, tStmt, tDocId, sError ) )
		return false;

	JsonObj_c tSource = tRoot.GetObjItem ( "doc", sError );
	if ( !tSource )
		return false;

	CSphVector<int64_t> dMVA;

	for ( const auto & tItem : tSource )
	{
		bool bFloat = tItem.IsNum();
		bool bInt = tItem.IsInt();
		bool bBool = tItem.IsBool();
		bool bString = tItem.IsStr();
		bool bArray = tItem.IsArray();
		bool bObject = tItem.IsObj();

		if ( !bFloat && !bInt && !bBool && !bString && !bArray && !bObject )
		{
			sError.SetSprintf ( "unsupported value type '%s' in field '%s'", tItem.TypeName(), tItem.Name() );
			return false;
		}

		CSphString sAttr = tItem.Name();
		TypedAttribute_t & tTypedAttr = tUpd.m_dAttributes.Add();
		tTypedAttr.m_sName = sAttr.ToLower();

		if ( bInt || bBool )
		{
			int64_t iValue = tItem.IntVal();

			tUpd.m_dPool.Add ( (DWORD)iValue );
			auto uHi = (DWORD)( iValue>>32 );

			if ( uHi )
			{
				tUpd.m_dPool.Add ( uHi );
				tTypedAttr.m_eType = SPH_ATTR_BIGINT;
			} else
				tTypedAttr.m_eType = SPH_ATTR_INTEGER;
		}
		else if ( bFloat )
		{
			auto fValue = tItem.FltVal();
			tUpd.m_dPool.Add ( sphF2DW ( fValue ) );
			tTypedAttr.m_eType = SPH_ATTR_FLOAT;
		}
		else if ( bString || bObject )
		{
			CSphString sEncoded;
			const char * szValue = tItem.SzVal();
			if ( bObject )
			{
				sEncoded = tItem.AsString();
				szValue = sEncoded.cstr();
			}

			auto iLength = (int) strlen ( szValue );
			tUpd.m_dPool.Add ( tUpd.m_dBlobs.GetLength() );
			tUpd.m_dPool.Add ( iLength );

			if ( iLength )
			{
				BYTE * pBlob = tUpd.m_dBlobs.AddN ( iLength+2 );	// a couple of extra \0 for json parser to be happy
				memcpy ( pBlob, szValue, iLength );
				pBlob[iLength] = 0;
				pBlob[iLength+1] = 0;
			}

			tTypedAttr.m_eType = SPH_ATTR_STRING;
		} else if ( bArray && tItem.Size() && tItem.begin().IsArray() )
		{
			// nested array of arrays => float_vector_array
			CSphVector<float> dFloats;
			CSphVector<int> dGroupLens;
			for ( const auto & tGroup : tItem )
			{
				if ( !tGroup.IsArray() )
				{
					sError = "mixed nested and scalar elements in a vector array";
					return false;
				}

				int iLen = 0;
				for ( const auto & tArrayItem : tGroup )
				{
					if ( !tArrayItem.IsInt() && !tArrayItem.IsDbl() )
					{
						sError = "vector elements should be numeric";
						return false;
					}

					dFloats.Add ( (float)tArrayItem.FltVal() );
					iLen++;
				}

				dGroupLens.Add(iLen);
			}

			const int iDims = ValidateFloatVecArrayGroups ( dGroupLens, sError );
			if ( !sError.IsEmpty() )
				return false;

			tTypedAttr.m_eType = SPH_ATTR_FLOAT_VECTOR_ARRAY;
			AppendFloatVecArrayToUpdatePool ( iDims, dFloats, tUpd.m_dPool );
		} else if ( bArray )
		{
			dMVA.Resize ( 0 );
			for ( const auto & tArrayItem : tItem )
			{
				if ( !tArrayItem.IsInt() )
				{
					sError = "MVA elements should be integers";
					return false;
				}

				dMVA.Add ( tArrayItem.IntVal() );
			}
			dMVA.Uniq();

			tUpd.m_dPool.Add ( dMVA.GetLength()*2 ); // as 64 bit stored into DWORD vector
			tTypedAttr.m_eType = SPH_ATTR_UINT32SET;

			for ( int64_t uVal : dMVA )
			{
				if ( uVal>UINT_MAX )
					tTypedAttr.m_eType = SPH_ATTR_INT64SET;
				*(( int64_t* ) tUpd.m_dPool.AddN ( 2 )) = uVal;
			}
		}
	}

	return true;
}


bool sphParseJsonUpdate ( Str_t sUpdate, SqlStmt_t & tStmt, DocID_t & tDocId, CSphString & sError )
{
	JsonObj_c tRoot ( sUpdate );
	return ParseJsonUpdate ( tRoot, tStmt, tDocId, sError );
}


static bool ParseJsonDelete ( const JsonObj_c & tRoot, SqlStmt_t & tStmt, DocID_t & tDocId, CSphString & sError )
{
	tStmt.m_eStmt = STMT_DELETE;
	return ParseUpdateDeleteQueries ( tRoot, true, tStmt, tDocId, sError );
}


bool sphParseJsonDelete ( Str_t sDelete, SqlStmt_t & tStmt, DocID_t & tDocId, CSphString & sError )
{
	JsonObj_c tRoot ( sDelete );
	return ParseJsonDelete ( tRoot, tStmt, tDocId, sError );
}


// a bulk_import line without an operation, {"id":1,"title":...}: an insert into sTable with every member as a column;
// the id follows the rules of an insert id, since the generic value would turn an id above INT64_MAX negative
static bool ParseJsonBulkImportDoc ( const JsonObj_c & tRoot, const CSphString & sTable, SqlStmt_t & tStmt, CSphString & sStmt, DocID_t & tDocId, CSphString & sError )
{
	tStmt.m_sIndex = sTable;
	tStmt.m_tQuery.m_sIndexes = sTable;
	tStmt.m_bBulkImportDoc = true;
	sStmt = "insert";
	if ( !ParseDocId ( tRoot, false, tDocId, sError ) )
		return false;

	if ( !ParseJsonInsertSource ( tRoot, tStmt, false, sError ) )
		return false;

	for ( int i=0; i<tStmt.m_dInsertSchema.GetLength(); ++i )
		if ( tStmt.m_dInsertSchema[i]==sphGetDocidName() && tStmt.m_dInsertValues[i].m_iType==SqlInsert_t::CONST_INT )
			tStmt.m_dInsertValues[i].SetValueInt ( (uint64_t)tDocId, false );
	return true;
}


static const Str_t g_sNameIns ( FROMS ( "insert" ) );
static const Str_t g_sNameCreate ( FROMS ( "create" ) );
static const Str_t g_sNameIndex ( FROMS ( "index" ) );
static const Str_t g_sNameReplace ( FROMS ( "replace" ) );
static const Str_t g_sNameUpdate ( FROMS ( "update" ) );
static const Str_t g_sNameDelete ( FROMS ( "delete" ) );

// bulk_import: a line is an operation when its only member is named as a /bulk operation and holds an object with
// the table, as every operation does; any other object is a document, which may lack an id
static bool IsBulkImportOperation ( const JsonObj_c & tRoot )
{
	JsonObj_c tOp = tRoot[0];
	if ( tRoot[1] || !tOp.IsObj() || !( tOp.HasItem ( "table" ) || tOp.HasItem ( "index" ) ) )
		return false;

	Str_t sName = FromSz ( tOp.Name() );
	return StrEq ( sName, g_sNameIns ) || StrEq ( sName, g_sNameCreate ) || StrEq ( sName, g_sNameIndex )
		|| StrEq ( sName, g_sNameReplace ) || StrEq ( sName, g_sNameUpdate ) || StrEq ( sName, g_sNameDelete );
}


bool sphParseJsonStatement ( const char * szStmt, SqlStmt_t & tStmt, CSphString & sStmt, CSphString & sQuery, DocID_t & tDocId, CSphString & sError, const CSphString * pBulkImportTable )
{
	JsonObj_c tRoot ( szStmt );
	if ( !tRoot )
	{
		sError.SetSprintf ( "unable to parse: %s", tRoot.GetErrorPtr() );
		return false;
	}

	JsonObj_c tJsonStmt = tRoot[0];
	if ( !tJsonStmt )
	{
		sError = "no statement found";
		return false;
	}

	if ( pBulkImportTable && tRoot.IsObj() && !IsBulkImportOperation ( tRoot ) )
		return ParseJsonBulkImportDoc ( tRoot, *pBulkImportTable, tStmt, sStmt, tDocId, sError );

	sStmt = tJsonStmt.Name();

	if ( !tJsonStmt.IsObj() )
	{
		sError.SetSprintf ( "statement %s should be an object", sStmt.cstr() );
		return false;
	}

	if ( sStmt=="index" || sStmt=="replace" )
	{
		if ( !ParseJsonInsert ( tJsonStmt, tStmt, tDocId, true, sError ) )
			return false;
	}  else if ( sStmt=="create" || sStmt=="insert" )
	{
		if ( !ParseJsonInsert ( tJsonStmt, tStmt, tDocId, false, sError ) )
			return false;
	} else if ( sStmt=="update" )
	{
		if ( !ParseJsonUpdate ( tJsonStmt, tStmt, tDocId, sError ) )
			return false;
	} else if ( sStmt=="delete" )
	{
		if ( !ParseJsonDelete ( tJsonStmt, tStmt, tDocId, sError ) )
			return false;
	} else
	{
		sError.SetSprintf ( "unknown bulk operation: %s", sStmt.cstr() );
		return false;
	}

	sQuery = tJsonStmt.AsString();

	return true;
}


//////////////////////////////////////////////////////////////////////////
static void PackedShortMVA2Json ( StringBuilder_c & tOut, const BYTE * pMVA )
{
	auto dMVA = sphUnpackPtrAttr ( pMVA );
	auto nValues = dMVA.second / sizeof ( DWORD );
	auto pValues = ( const DWORD * ) dMVA.first;
	for ( int i = 0; i<(int) nValues; ++i )
		tOut.NtoA(pValues[i]);
}


static void PackedWideMVA2Json ( StringBuilder_c & tOut, const BYTE * pMVA )
{
	auto dMVA = sphUnpackPtrAttr ( pMVA );
	auto nValues = dMVA.second / sizeof ( int64_t );
	auto pValues = ( const int64_t * ) dMVA.first;
	for ( int i = 0; i<(int) nValues; ++i )
		tOut.NtoA(pValues[i]);
}


static void PackedFloatVec2Json ( StringBuilder_c & tOut, const BYTE * pFV )
{
	auto tFV = sphUnpackPtrAttr(pFV);
	int iNumValues = tFV.second / sizeof(float);
	auto pValues = (const float *)tFV.first;
	for ( int i = 0; i<iNumValues; i++ )
		tOut.FtoA(pValues[i]);
}


// emits the inner arrays only; the caller has already opened the outer one
static void PackedFloatVecArray2Json ( JsonEscapedBuilder & tOut, const BYTE * pFV )
{
	FloatVecArray_t tArray = ParseFloatVecArray ( sphUnpackPtrAttr(pFV) );
	if ( !tArray.m_iDims )
		return;								// empty array: the enclosing [] is the whole value

	const int iVectors = tArray.m_dValues.GetLength() / tArray.m_iDims;
	for ( int i = 0; i<iVectors; i++ )
	{
		auto _ = tOut.Array();
		const float * pVec = tArray.m_dValues.Begin() + i*tArray.m_iDims;
		for ( int j = 0; j<tArray.m_iDims; j++ )
			tOut.FtoA ( pVec[j] );
	}
}


static void JsonObjAddAttr ( JsonEscapedBuilder & tOut, ESphAttr eAttrType, const CSphMatch & tMatch, const CSphAttrLocator & tLoc, int iMulti=1 )
{
	switch ( eAttrType )
	{
	case SPH_ATTR_INTEGER:
	case SPH_ATTR_TIMESTAMP:
	case SPH_ATTR_TOKENCOUNT:
	case SPH_ATTR_BIGINT:
		tOut.NtoA ( tMatch.GetAttr(tLoc) * iMulti );
		break;

	case SPH_ATTR_UINT64:
		tOut.NtoA ( (uint64_t)tMatch.GetAttr(tLoc) * iMulti  );
		break;

	case SPH_ATTR_FLOAT:
		tOut.FtoA ( tMatch.GetAttrFloat(tLoc) * iMulti );
		break;

	case SPH_ATTR_DOUBLE:
		tOut.DtoA ( tMatch.GetAttrDouble(tLoc) * iMulti  );
		break;

	case SPH_ATTR_BOOL:
		tOut << ( tMatch.GetAttr ( tLoc ) ? "true" : "false" );
		break;

	case SPH_ATTR_UINT32SET_PTR:
	case SPH_ATTR_INT64SET_PTR:
	case SPH_ATTR_FLOAT_VECTOR_PTR:
	case SPH_ATTR_FLOAT_VECTOR_ARRAY_PTR:
	{
		auto _ = tOut.Array ();
		const auto * pMVA = ( const BYTE * ) tMatch.GetAttr ( tLoc );
		if ( eAttrType==SPH_ATTR_UINT32SET_PTR )
			PackedShortMVA2Json ( tOut, pMVA );
		else if ( eAttrType==SPH_ATTR_INT64SET_PTR )
			PackedWideMVA2Json ( tOut, pMVA );
		else if ( eAttrType==SPH_ATTR_FLOAT_VECTOR_ARRAY_PTR )
			PackedFloatVecArray2Json ( tOut, pMVA );	// nests one level deeper inside this array
		else
			PackedFloatVec2Json ( tOut, pMVA );
	}
	break;

	case SPH_ATTR_STRINGPTR:
	{
		const auto * pString = ( const BYTE * ) tMatch.GetAttr ( tLoc );
		auto dString = sphUnpackPtrAttr ( pString );

		// special process for legacy typed strings
		if ( dString.second>1 && dString.first[dString.second-2]=='\0')
		{
			auto uSubtype = dString.first[dString.second-1];
			dString.second -= 2;
			switch ( uSubtype)
			{
				case 1: // ql
				{
					ScopedComma_c sBrackets ( tOut, nullptr, R"({"ql":)", "}" );
					tOut.AppendEscapedWithComma (( const char* ) dString.first, dString.second);
					break;
				}
				case 0: // json
					tOut << ( const char* ) dString.first;
					break;

				default:
					tOut.Sprintf ("\"internal error! wrong subtype of stringptr %d\"", uSubtype );
			}
			break;
		}
		tOut.AppendEscapedWithComma ( ( const char * ) dString.first, dString.second );
	}
	break;

	case SPH_ATTR_JSON_PTR:
	{
		const auto * pJSON = ( const BYTE * ) tMatch.GetAttr ( tLoc );
		auto dJson = sphUnpackPtrAttr ( pJSON );

		// no object at all? return NULL
		if ( IsEmpty ( dJson ) )
			tOut << "null";
		else
			sphJsonFormat ( tOut, dJson.first );
	}
	break;

	case SPH_ATTR_FACTORS:
	case SPH_ATTR_FACTORS_JSON:
	{
		const auto * pFactors = ( const BYTE * ) tMatch.GetAttr ( tLoc );
		auto dFactors = sphUnpackPtrAttr ( pFactors );
		if ( IsEmpty ( dFactors ))
			tOut << "null";
		else
			sphFormatFactors ( tOut, (const unsigned int *) dFactors.first, true );
	}
	break;

	case SPH_ATTR_JSON_FIELD_PTR:
	{
		const auto * pField = ( const BYTE * ) tMatch.GetAttr ( tLoc );
		auto dField = sphUnpackPtrAttr ( pField );
		if ( IsEmpty ( dField ))
		{
			tOut << "null";
			break;
		}

		auto eJson = ESphJsonType ( *dField.first++ );
		if ( eJson==JSON_NULL )
			tOut << "null";
		else
			sphJsonFieldFormat ( tOut, dField.first, eJson, true );
	}
	break;

	default:
		assert ( 0 && "Unknown attribute" );
		break;
	}
}


void JsonObjAddAttr ( JsonEscapedBuilder & tOut, ESphAttr eAttrType, const char * szCol, const CSphMatch & tMatch, const CSphAttrLocator & tLoc )
{
	assert ( sphPlainAttrToPtrAttr ( eAttrType )==eAttrType );
	tOut.AppendName ( szCol );
	JsonObjAddAttr ( tOut, eAttrType, tMatch, tLoc );
}


static bool IsHighlightAttr ( const CSphString & sName )
{
	return sName.Begins ( g_szHighlight );
}


static CSphString GetJoinedWeightName ( const CSphQuery & tQuery )
{
	CSphString sWeight;
	sWeight.SetSprintf ( "%s.weight()", tQuery.m_sJoinIdx.cstr() );
	return sWeight;
}


static bool IsJoinedWeight ( const CSphString & sAttr, const CSphQuery & tQuery )
{
	if ( tQuery.m_sJoinIdx.IsEmpty() )
		return false;

	return sAttr==GetJoinedWeightName(tQuery);
}


static bool NeedToSkipAttr ( const CSphString & sName, const CSphQuery & tQuery )
{
	bool bUuidDocid = sName==sphGetUuidDocidName();
	const char * szName = bUuidDocid ? sphGetDocidName() : sName.cstr();

	if ( !bUuidDocid && szName[0]=='i' && szName[1]=='d' && szName[2]=='\0' ) return true;
	if ( sName.Begins ( g_szHighlight ) ) return true;
	if ( sName.Begins ( GetFilterAttrPrefix() ) ) return true;
	if ( sName.Begins ( g_szOrder ) ) return true;
	if ( sName.Begins ( GetKnnDistAttrName() ) ) return true;
	if ( IsKnnChunkSlotAttr(sName) ) return true;
	if ( sName.Begins ( GetHybridScoreAttrName() ) ) return true;
	if ( IsJoinedWeight ( sName, tQuery ) ) return true;

	if ( !tQuery.m_dIncludeItems.GetLength() && !tQuery.m_dExcludeItems.GetLength () )
		return false;

	// empty include - shows all select list items
	// exclude with only "*" - skip all select list items
	bool bInclude = ( tQuery.m_dIncludeItems.GetLength()==0 );
	for ( const auto &iItem: tQuery.m_dIncludeItems )
	{
		if ( sphWildcardMatch ( szName, iItem.cstr() ) )
		{
			bInclude = true;
			break;
		}
	}
	if ( bInclude && tQuery.m_dExcludeItems.GetLength() )
	{
		for ( const auto& iItem: tQuery.m_dExcludeItems )
		{
			if ( sphWildcardMatch ( szName, iItem.cstr() ) )
			{
				bInclude = false;
				break;
			}
		}
	}

	return !bInclude;
}

namespace { // static
void EncodeHighlight ( const CSphMatch & tMatch, int iAttr, const ISphSchema & tSchema, JsonEscapedBuilder & tOut )
{
	const CSphColumnInfo & tCol = tSchema.GetAttr(iAttr);

	ScopedComma_c tHighlightComma ( tOut, ",", R"("highlight":{)", "}", false );
	auto dSnippet = sphUnpackPtrAttr ((const BYTE *) tMatch.GetAttr ( tCol.m_tLocator ));

	SnippetResult_t tRes = UnpackSnippetData ( dSnippet );

	for ( const auto & tField : tRes.m_dFields )
	{
		tOut.AppendName ( tField.m_sName.cstr() );
		ScopedComma_c tHighlight ( tOut, ",", "[", "]", false );

		// we might want to add passage separators to field text here
		for ( const auto & tPassage : tField.m_dPassages )
			tOut.AppendEscapedWithComma ( (const char *)tPassage.m_dText.Begin(), tPassage.m_dText.GetLength() );
	}
}

static const char * GetName ( const CSphString & sName )
{
	return sName.cstr();
}

static const char * GetName ( const JsonDocField_t & tDF )
{
	return tDF.m_sName.cstr();
}


// JSON fields/docvalue_fields expose public UUID primary id as "id" or its
// legacy "@id" alias; the value is stored in the hidden string column.
static std::pair<const CSphColumnInfo *, bool> GetUuidIdFieldAttr ( const ISphSchema & tSchema, const char * szName )
{
	if ( !szName )
		return { nullptr, false };

	bool bDocid = strcmp ( szName, sphGetDocidName() )==0 || strcmp ( szName, "@id" )==0;
	if ( bDocid )
	{
		const CSphColumnInfo * pUuid = tSchema.GetAttr ( sphGetUuidDocidName() );
		assert ( !pUuid || pUuid->m_eAttrType==SPH_ATTR_STRING || pUuid->m_eAttrType==SPH_ATTR_STRINGPTR );
		if ( pUuid )
			return { pUuid, true };
	}

	const CSphColumnInfo * pAttr = tSchema.GetAttr ( szName );
	if ( !pAttr && bDocid )
		pAttr = tSchema.GetAttr ( sphGetDocidName() );

	return { pAttr, false };
}


template <typename T>
void EncodeFields ( const CSphVector<T> & dFields, const AggrResult_t & tRes, const CSphMatch & tMatch, const ISphSchema & tSchema,	bool bValArray, const char * sPrefix, const char * sEnd, JsonEscapedBuilder & tOut )
{
	JsonEscapedBuilder tDFVal;

	tOut.StartBlock ( ",", sPrefix, sEnd );
	for ( const T & tDF : dFields )
	{
		const char * szName = GetName ( tDF );
		auto [ pCol, bRawJsonValue ] = GetUuidIdFieldAttr ( tSchema, szName );
		if ( !pCol )
		{
			tOut += R"("Default")";
			continue;
		}

		// FIXME!!! add format support
		tDFVal.Clear();
		JsonObjAddAttr ( tDFVal, pCol->m_eAttrType, tMatch, pCol->m_tLocator );

		if ( bValArray )
			tOut.Sprintf ( "%s", tDFVal.cstr() );
		else if ( bRawJsonValue )
			tOut.Sprintf ( R"("%s":[%s])", szName, tDFVal.cstr() );
		else
			tOut.Sprintf ( R"("%s":["%s"])", szName, tDFVal.cstr() );
	}
	tOut.FinishBlock ( false ); // close obj
}

struct CompositeLocator_t
{
	ESphAttr m_eAttrType = SPH_ATTR_NONE;
	CSphAttrLocator m_tLocator;
	const char * m_sName = nullptr;
	CompositeLocator_t ( const CSphColumnInfo & tCol, const char * sName )
		: m_eAttrType ( tCol.m_eAttrType )
		, m_tLocator ( tCol.m_tLocator )
		, m_sName ( sName )
	{}
	CompositeLocator_t() = default;
};

struct AggrKeyTrait_t
{
	const CSphColumnInfo * m_pKey = nullptr;
	CSphVector<CompositeLocator_t> m_dCompositeKeys;
	const AggrDateHistSetting_t * m_pDateHist = nullptr;
	cctz::time_zone m_tDateHistTimeZone;
	bool m_bZoneKeys = false;	///< "key" in milliseconds and "key_as_string" with the offset of the time zone
	bool m_bKeyed = false;
	RangeNameHash_t m_tRangeNames;
};

static bool IsJsonFieldAttr ( ESphAttr eAttr )
{
	return eAttr==SPH_ATTR_JSON_FIELD || eAttr==SPH_ATTR_JSON_FIELD_PTR;
}


static const CSphColumnInfo * GetAggrAttr ( const CSphString & sCol, const CSphSchema & tSchema, const CSphSchema & tRawSchema )
{
	bool bDocid = sCol==sphGetDocidName() || sCol=="@id";
	if ( bDocid )
	{
		const CSphColumnInfo * pUuid = tSchema.GetAttr ( sphGetUuidDocidName() );
		if ( !pUuid )
			pUuid = tRawSchema.GetAttr ( sphGetUuidDocidName() );

		if ( pUuid )
			return pUuid;
	}

	const CSphColumnInfo * pAttr = tSchema.GetAttr ( sCol.cstr() );
	if ( !pAttr && bDocid )
		pAttr = tSchema.GetAttr ( sphGetDocidName() );

	return pAttr;
}


static const CSphColumnInfo * GetJsonInternalAggrKey ( const char * szCol, const CSphSchema & tSchema, const CSphSchema & tRawSchema )
{
	CSphString sJsonKey = SortJsonInternalSet ( szCol );
	const CSphColumnInfo * pJsonKey = tSchema.GetAttr ( sJsonKey.cstr() );
	if ( !pJsonKey )
		pJsonKey = tRawSchema.GetAttr ( sJsonKey.cstr() );

	return pJsonKey && IsJsonFieldAttr ( pJsonKey->m_eAttrType ) ? pJsonKey : nullptr;
}


static const CSphColumnInfo * GetPlainAggrKey ( const JsonAggr_t & tAggr, const CSphSchema & tSchema, const CSphSchema & tRawSchema )
{
	const CSphColumnInfo * pKey = GetAggrAttr ( tAggr.m_sCol, tSchema, tRawSchema );
	if ( pKey && pKey->m_eAttrType!=SPH_ATTR_JSON_PTR )
		return pKey;

	// GROUP BY emulation of a single terms aggregation may not expose a
	// dotted JSON path by name, but keeps its internal per-item group key.
	const CSphColumnInfo * pJsonKey = GetJsonInternalAggrKey ( tAggr.m_sCol.cstr(), tSchema, tRawSchema );
	return pJsonKey ? pJsonKey : pKey;
}


static bool GetAggrKey ( const JsonAggr_t & tAggr, const CSphSchema & tSchema, const CSphSchema & tRawSchema, int iAggrItem, int iNow, AggrKeyTrait_t & tRes )
{
	if ( tAggr.m_eAggrFunc==Aggr_e::NONE )
	{
		tRes.m_pKey = GetPlainAggrKey ( tAggr, tSchema, tRawSchema );
	} else if ( tAggr.m_eAggrFunc==Aggr_e::COMPOSITE )
	{
		for ( const auto & tItem : tAggr.m_dComposite )
		{
			const CSphColumnInfo * pCol = GetAggrAttr ( tItem.m_sColumn, tSchema, tRawSchema );

			CSphString sJsonCol;
			if ( !pCol && sphJsonNameSplit ( tItem.m_sColumn.cstr(), nullptr, &sJsonCol ) )
				pCol = tSchema.GetAttr ( sJsonCol.cstr() );

			if ( !pCol )
				return false;

			tRes.m_dCompositeKeys.Add ( CompositeLocator_t ( *pCol, tItem.m_sAlias.cstr() ) );
		}

	} else
	{
		tRes.m_pKey = tSchema.GetAttr ( GetAggrName ( iAggrItem, tAggr.m_sCol ).cstr() );
		switch ( tAggr.m_eAggrFunc )
		{
		case Aggr_e::RANGE:
			GetRangeKeyNames ( tAggr.m_tRange, tRes.m_tRangeNames );
			tRes.m_bKeyed = tAggr.m_tRange.m_bKeyed;
			break;

		case Aggr_e::DATE_RANGE:
			GetRangeKeyNames ( tAggr.m_tDateRange, iNow, tRes.m_tRangeNames );
			tRes.m_bKeyed = tAggr.m_tDateRange.m_bKeyed;
			break;

		case Aggr_e::HISTOGRAM:
			tRes.m_bKeyed = tAggr.m_tHist.m_bKeyed;
			break;

		case Aggr_e::DATE_HISTOGRAM:
			tRes.m_bKeyed = tAggr.m_tDateHist.m_bKeyed;
			tRes.m_pDateHist = &tAggr.m_tDateHist;
			if ( !tAggr.m_tDateHist.m_sTimeZone.IsEmpty() )
			{
				CSphString sError;
				Verify ( LoadAggrDateHistogramTimeZone ( tAggr.m_tDateHist.m_sTimeZone, tRes.m_tDateHistTimeZone, sError ) );
			}
			break;

		default:
			break;
		}
	}

	return ( tRes.m_pKey || tRes.m_dCompositeKeys.GetLength() );
}

static void FormatDateHistogramKey ( time_t tSrcTime, const AggrKeyTrait_t & tKey, StringBuilder_c & tOut )
{
	if ( tKey.m_bZoneKeys )
		tOut << cctz::format ( "%Y-%m-%dT%H:%M:%S.000%Ez", std::chrono::system_clock::from_time_t ( tSrcTime ), tKey.m_tDateHistTimeZone ).c_str();
	else if ( tKey.m_pDateHist && !tKey.m_pDateHist->m_sTimeZone.IsEmpty() )
		FormatDate ( tSrcTime, tKey.m_tDateHistTimeZone, tOut );
	else
		FormatDate ( tSrcTime, tOut );
}


static const char * GetBucketPrefix ( const AggrKeyTrait_t & tKey, Aggr_e eAggrFunc, const RangeKeyDesc_t * pRange, const CSphMatch & tMatch, JsonEscapedBuilder & tPrefixBucketBlock )
{
	const char * sPrefix = "{";
	if ( tKey.m_bKeyed )
	{
		switch ( eAggrFunc )
		{
		case Aggr_e::RANGE:
		case Aggr_e::DATE_RANGE:
		{
			tPrefixBucketBlock.Clear();
			tPrefixBucketBlock.Appendf ( "\"%s\":{", pRange->m_sKey.cstr() );
			sPrefix = tPrefixBucketBlock.cstr();
		}
		break;

		case Aggr_e::HISTOGRAM:
		{
			tPrefixBucketBlock.Clear();
			tPrefixBucketBlock.Appendf ( "\"%d\":{", (int)tMatch.GetAttr ( tKey.m_pKey->m_tLocator ) );
			sPrefix = tPrefixBucketBlock.cstr();
		}
		break;

		case Aggr_e::DATE_HISTOGRAM:
		{
			tPrefixBucketBlock.Clear();
			tPrefixBucketBlock.Appendf ( "\"");
			time_t tSrcTime = tMatch.GetAttr ( tKey.m_pKey->m_tLocator );
			FormatDateHistogramKey ( tSrcTime, tKey, tPrefixBucketBlock );
			tPrefixBucketBlock.Appendf ( "\":{" );
			sPrefix = tPrefixBucketBlock.cstr();
		}
		break;

		default: break;
		}
	}

	return sPrefix;
}

static void PrintKey ( const AggrKeyTrait_t & tKey, Aggr_e eAggrFunc, const RangeKeyDesc_t * pRange, const CSphMatch & tMatch, ResultSetFormat_e eFormat, const sph::StringSet & hDatetime, JsonEscapedBuilder & tBuf, JsonEscapedBuilder & tOut )
{
	if ( eAggrFunc==Aggr_e::DATE_RANGE )
	{
		if ( !tKey.m_bKeyed )
			tOut.Sprintf ( R"("key":"%s")", pRange->m_sKey.cstr() );
		if ( !pRange->m_sFrom.IsEmpty() )
			tOut.Sprintf ( R"("from":"%s")", pRange->m_sFrom.cstr() );
		if ( !pRange->m_sTo.IsEmpty() )
			tOut.Sprintf ( R"("to":"%s")", pRange->m_sTo.cstr() );

	} else if ( eAggrFunc==Aggr_e::RANGE )
	{
		if ( !tKey.m_bKeyed )
			tOut.Sprintf ( R"("key":"%s")", pRange->m_sKey.cstr() );
		if ( !pRange->m_sFrom.IsEmpty() )
			tOut.Sprintf ( R"("from":%s)", pRange->m_sFrom.cstr() );
		if ( !pRange->m_sTo.IsEmpty() )
			tOut.Sprintf ( R"("to":%s)", pRange->m_sTo.cstr() );

	} else if ( eAggrFunc==Aggr_e::DATE_HISTOGRAM )
	{
		tBuf.Clear();
		JsonObjAddAttr ( tBuf, tKey.m_pKey->m_eAttrType, tMatch, tKey.m_pKey->m_tLocator, tKey.m_bZoneKeys ? 1000 : 1 );
		tOut.Sprintf ( R"("key":%s)", tBuf.cstr() );

		tBuf.Clear();
		time_t tSrcTime = tMatch.GetAttr ( tKey.m_pKey->m_tLocator );
		FormatDateHistogramKey ( tSrcTime, tKey, tBuf );
		tOut.Sprintf ( R"("key_as_string":"%s")", tBuf.cstr() );

	} else if ( eAggrFunc==Aggr_e::HISTOGRAM )
	{
		// a signed number in an unsigned column
		const int iKey = (int)tMatch.GetAttr ( tKey.m_pKey->m_tLocator );
		tOut.Sprintf ( R"("key":%d)", iKey );
		if ( eFormat!=ResultSetFormat_e::MntSearch )
			tOut.Sprintf ( R"("key_as_string":"%d")", iKey );

	} else if ( eAggrFunc==Aggr_e::COMPOSITE )
	{
		ScopedComma_c sBlock ( tOut, ",", R"("key":{)", "}" );
		for ( const auto & tItem : tKey.m_dCompositeKeys )
			JsonObjAddAttr ( tOut, tItem.m_eAttrType, tItem.m_sName, tMatch, tItem.m_tLocator );

	} else if ( eFormat==ResultSetFormat_e::MntSearch )
	{
		JsonObjAddAttr ( tOut, tKey.m_pKey->m_eAttrType, "key", tMatch, tKey.m_pKey->m_tLocator );

	} else
	{
		// FIXME!!! remove after proper data type added but now need to multiple datatime values by 1000 for compat aggs result set
		int iMulti = 1;
		if ( eFormat==ResultSetFormat_e::ES && hDatetime [ tKey.m_pKey->m_sName ] )
			iMulti = 1000;

		tBuf.Clear();
		JsonObjAddAttr ( tBuf, tKey.m_pKey->m_eAttrType, tMatch, tKey.m_pKey->m_tLocator, iMulti );
		tOut.Sprintf ( R"("key":%s)", tBuf.cstr() );

		// a string, also one from a JSON field, is printed with its quotes already
		if ( tBuf.cstr()[0]=='"' )
			tOut.Sprintf ( R"("key_as_string":%s)", tBuf.cstr() );
		else
			tOut.Sprintf ( R"("key_as_string":"%s")", tBuf.cstr() );
	}
}

static VecTraits_T<CSphMatch> GetResultMatches ( const VecTraits_T<CSphMatch> & dMatches, const CSphSchema & tSchema, int iOff, int iCount, const JsonAggr_t & tAggr )
{
	bool bHasCompositeAfter = ( dMatches.GetLength() && tAggr.m_eAggrFunc==Aggr_e::COMPOSITE && tAggr.m_dCompositeAfterKey.GetLength() );
	if ( !bHasCompositeAfter )
		return dMatches.Slice ( iOff, iCount );

	CSphString sError;
	CreateFilterContext_t tCtx;
	tCtx.m_pFilters = &tAggr.m_dCompositeAfterKey;
	tCtx.m_pMatchSchema = &tSchema;
	tCtx.m_bScan = true;
	if ( !sphCreateFilters ( tCtx, sError, sError ) || !sError.IsEmpty() )
	{
		sphWarning ( "failed to create \"after\" filter: %s", sError.cstr() );
		return dMatches.Slice ( iOff, iCount );
	}

	int iFound = dMatches.GetFirst (  [&] ( const CSphMatch & tMatch ) { return tCtx.m_pFilter->Eval ( tMatch ); } );
	if ( iOff<0 )
		return dMatches.Slice ( iOff, iCount );
	else
		return dMatches.Slice ( iFound+1, iCount );
}

static bool IsSingleValue ( Aggr_e eAggr )
{
	return ( eAggr==Aggr_e::MIN || eAggr==Aggr_e::MAX || eAggr==Aggr_e::SUM || eAggr==Aggr_e::AVG || eAggr==Aggr_e::MAD
		|| eAggr==Aggr_e::PERCENTILES || eAggr==Aggr_e::PERCENTILE_RANKS );
}

static float GetTdigestCompression ( const CSphColumnInfo & tCol )
{
	return tdigest_aggr::GetCompression ( tCol );
}

static void LoadTdigestFromMatch ( const CSphMatch & tMatch, const CSphColumnInfo & tCol, TDigest_c & tDigest )
{
	tdigest_aggr::LoadFromMatch ( tMatch, tCol, tDigest );
}

static bool CalcMadFromDigest ( const TDigest_c & tDigest, double & fMad,
	CSphVector<TDigestCentroid_t> & dCentroids,
	CSphVector<JsonAggr_t::MadDeviationEntry_t> & dDeviations )
{
	return tdigest_aggr::CalcMad ( tDigest, fMad, dCentroids, dDeviations );
}

static CSphString FormatNumeric ( double fValue )
{
	return tdigest_aggr::FormatNumeric ( fValue );
}

static CSphString FormatKey ( double fValue )
{
	return tdigest_aggr::FormatKey ( fValue );
}

static void AppendValueStringFields ( JsonEscapedBuilder & tOut, const CSphString & sValue )
{
	tOut.AppendName ( "value" );
	tOut += sValue.cstr();
	tOut.AppendName ( "value_as_string" );
	tOut.Sprintf ( "\"%s\"", sValue.cstr() );
}

static void AppendNullValueFields ( JsonEscapedBuilder & tOut )
{
	tOut.AppendName ( "value" );
	tOut += "null";
	tOut.AppendName ( "value_as_string" );
	tOut += "null";
}

static void EncodePercentilesValues ( const JsonAggr_t & tAggr, const CSphMatch & tMatch, const CSphColumnInfo & tStore, JsonEscapedBuilder & tOut )
{
	TDigest_c tDigest ( GetTdigestCompression ( tStore ) );
	LoadTdigestFromMatch ( tMatch, tStore, tDigest );
	bool bHasSamples = ( tDigest.GetCount()>0 );
	const auto & dPercents = tAggr.m_tPercentiles.m_dPercents;

	if ( tAggr.m_tPercentiles.m_bKeyed )
	{
		tOut.StartBlock ( ",", "\"values\":{", "}" );
		for ( float fPercent : dPercents )
		{
			CSphString sKey = FormatKey ( fPercent );
			tOut.Sprintf ( "\"%s\":", sKey.cstr() );
			tOut.SkipNextComma ();

			if ( bHasSamples )
			{
				CSphString sValue = FormatNumeric ( tDigest.Percentile ( fPercent ) );
				tOut += sValue.cstr();
			} else
				tOut += "null";
		}
		tOut.FinishBlock ( false );
		return;
	}

	tOut.StartBlock ( ",", "\"values\":[", "]" );
	for ( float fPercent : dPercents )
	{
		ScopedComma_c sEntry ( tOut, ",", "{", "}" );
		CSphString sKey = FormatKey ( fPercent );
		tOut.Sprintf ( "\"key\":%s", sKey.cstr() );

		if ( bHasSamples )
		{
			CSphString sValue = FormatNumeric ( tDigest.Percentile ( fPercent ) );
			AppendValueStringFields ( tOut, sValue );
		} else
			AppendNullValueFields ( tOut );
	}
	tOut.FinishBlock ( false );
}

static void EncodePercentileRanksValues ( const JsonAggr_t & tAggr, const CSphMatch & tMatch, const CSphColumnInfo & tStore, JsonEscapedBuilder & tOut )
{
	TDigest_c tDigest ( GetTdigestCompression ( tStore ) );
	LoadTdigestFromMatch ( tMatch, tStore, tDigest );
	bool bHasSamples = ( tDigest.GetCount()>0 );
	const auto & dValues = tAggr.m_tPercentileRanks.m_dValues;

	if ( tAggr.m_tPercentileRanks.m_bKeyed )
	{
		tOut.StartBlock ( ",", "\"values\":{", "}" );
		for ( double fThreshold : dValues )
		{
			CSphString sKey = FormatKey ( fThreshold );
			tOut.Sprintf ( "\"%s\":", sKey.cstr() );
			tOut.SkipNextComma ();

			if ( bHasSamples )
			{
				double fRank = tDigest.Cdf ( fThreshold ) * 100.0;
				CSphString sValue = FormatNumeric ( fRank );
				tOut += sValue.cstr();
			} else
				tOut += "null";
		}
		tOut.FinishBlock ( false );
		return;
	}

	tOut.StartBlock ( ",", "\"values\":[", "]" );
	for ( double fThreshold : dValues )
	{
		ScopedComma_c sEntry ( tOut, ",", "{", "}" );
		CSphString sKey = FormatKey ( fThreshold );
		tOut.Sprintf ( "\"key\":%s", sKey.cstr() );

		if ( bHasSamples )
		{
			double fRank = tDigest.Cdf ( fThreshold ) * 100.0;
			CSphString sValue = FormatNumeric ( fRank );
			AppendValueStringFields ( tOut, sValue );
		} else
			AppendNullValueFields ( tOut );
	}
	tOut.FinishBlock ( false );
}

static const CSphColumnInfo * GetJsonFacetStatusAttr ( const JsonAggr_t & tAggr, int iAggrItem, int iNow, const AggrResult_t & tBucketRes, const AggrResult_t & tRes )
{
	if ( tBucketRes.m_dResults.IsEmpty() )
		return nullptr;

	AggrKeyTrait_t tKey;
	if ( !GetAggrKey ( tAggr, tBucketRes.m_tSchema, tBucketRes.m_dResults.First().m_tSchema, iAggrItem, iNow, tKey ) )
		return nullptr;

	if ( tKey.m_dCompositeKeys.GetLength() || !tKey.m_pKey )
		return nullptr;

	if ( !tRes.m_dResults.IsEmpty() && !tRes.m_tSchema.GetAttr ( tKey.m_pKey->m_sName.cstr() ) )
		return nullptr;

	return tKey.m_pKey;
}

// the bucket a nested aggregation is encoded for: the keys of this bucket and of the ones above it
struct AggrParentBucket_t
{
	StrVec_t	m_dKeyAttrs;
	std::string	m_sKey;
};

// nested results hold the buckets of all parents; each is grouped by parent once
struct NestedBuckets_t
{
	ESphCollation	m_eCollation = SPH_COLLATION_DEFAULT;

	// by result set, then by the key of the parent; in sort order
	std::unordered_map<int, std::unordered_map<std::string, std::vector<const CSphMatch *>>> m_hResults;

	int64_t		m_iFilled = 0;	///< buckets of histograms which fill the empty ones
	CSphString	m_sError;
};

static void EncodeAggr ( const JsonAggr_t & tAggr, int iAggrItem, const VecTraits_T<AggrResult_t> & dRes, const AggrResult_t & tRes, ResultSetFormat_e eFormat, const sph::StringSet & hDatetime, int iNow, const CSphString & sDistinctName, facet::FacetStatusSources_t tStatus, const AggrParentBucket_t * pParent, NestedBuckets_t & tNestedBuckets, JsonEscapedBuilder & tOut );

// adds to the found buckets of a histogram, which are sorted by key, the empty ones between and around them
static bool FillEmptyBuckets ( const JsonAggr_t & tAggr, const CSphColumnInfo & tKey, std::vector<const CSphMatch *> & dBuckets, int64_t & iFirstKey, NestedBuckets_t & tNestedBuckets )
{
	const int64_t iStep = std::get<int64_t> ( tAggr.m_tHist.m_tInterval );
	const int64_t iOffset = std::get<int64_t> ( tAggr.m_tHist.m_tOffset );
	auto fnKey = [&tKey] ( const CSphMatch * pMatch ) { return (int64_t)(int)pMatch->GetAttr ( tKey.m_tLocator ); };

	// keys are signed, while the result is sorted by them as unsigned
	double fFirst = DBL_MAX;
	double fLast = -DBL_MAX;
	for ( const CSphMatch * pMatch : dBuckets )
	{
		fFirst = Min ( fFirst, (double)fnKey ( pMatch ) );
		fLast = Max ( fLast, (double)fnKey ( pMatch ) );
	}

	if ( tAggr.m_tExtendedBounds )
	{
		auto fnBucket = [iStep, iOffset] ( double fValue ) { return floor ( ( fValue-iOffset ) / iStep ) * iStep + iOffset; };
		fFirst = Min ( fFirst, fnBucket ( tAggr.m_tExtendedBounds->first ) );
		fLast = Max ( fLast, fnBucket ( tAggr.m_tExtendedBounds->second ) );
	}

	if ( fFirst>fLast )
		return true;

	const double fCount = ( fLast-fFirst ) / iStep + 1;
	tNestedBuckets.m_iFilled += (int64_t)Min ( fCount, 2.0*MAX_NESTED_BUCKETS );
	if ( tNestedBuckets.m_iFilled>MAX_NESTED_BUCKETS )
	{
		tNestedBuckets.m_sError.SetSprintf ( "too many buckets in aggregation '%s', the limit is %d", tAggr.m_sBucketName.cstr(), MAX_NESTED_BUCKETS );
		return false;
	}

	iFirstKey = (int64_t)fFirst;
	std::vector<const CSphMatch *> dFilled ( (size_t)fCount, nullptr );
	for ( const CSphMatch * pMatch : dBuckets )
	{
		const int64_t iPos = ( fnKey ( pMatch )-iFirstKey ) / iStep;
		if ( iPos>=0 && iPos<(int64_t)dFilled.size() )
			dFilled[iPos] = pMatch;
	}

	dBuckets.swap ( dFilled );
	return true;
}

static bool HasTermsBelow ( const JsonAggr_t & tAggr )
{
	return std::any_of ( tAggr.m_dNested.begin(), tAggr.m_dNested.end(), [] ( const JsonAggr_t & tNested ) { return tNested.m_eAggrFunc==Aggr_e::NONE || HasTermsBelow ( tNested ); } );
}

static void EncodeNested ( const JsonAggr_t & tAggr, const AggrParentBucket_t & tParent, const VecTraits_T<AggrResult_t> & dRes, ResultSetFormat_e eFormat, const sph::StringSet & hDatetime, int iNow, NestedBuckets_t & tNestedBuckets, JsonEscapedBuilder & tOut )
{
	for ( const JsonAggr_t & tNested : tAggr.m_dNested )
		EncodeAggr ( tNested, tNested.m_iAggrId, dRes, dRes[tNested.m_iResult], eFormat, hDatetime, iNow, CSphString(), {}, &tParent, tNestedBuckets, tOut );
}

// dKeyAttrs are the ones of a found bucket, as the buckets below are grouped by them whichever parent comes first
static void EncodeEmptyBucket ( const JsonAggr_t & tAggr, const StrVec_t & dKeyAttrs, int64_t iKey, const VecTraits_T<AggrResult_t> & dRes, ResultSetFormat_e eFormat, const sph::StringSet & hDatetime, int iNow, NestedBuckets_t & tNestedBuckets, JsonEscapedBuilder & tOut )
{
	CSphString sPrefix = "{";
	if ( tAggr.m_tHist.m_bKeyed )
		sPrefix.SetSprintf ( "\"" INT64_FMT "\":{", iKey );

	ScopedComma_c sBucketBlock ( tOut, ",", sPrefix.cstr(), "}" );
	tOut.Sprintf ( R"("key":%l)", iKey );
	if ( eFormat==ResultSetFormat_e::ES )
		tOut.Sprintf ( R"("key_as_string":"%l")", iKey );
	tOut.Sprintf ( R"("doc_count":0)" );

	// no bucket key looks like this, so the nested aggregations find nothing
	AggrParentBucket_t tNothing;
	tNothing.m_dKeyAttrs.Append ( dKeyAttrs );
	tNothing.m_sKey = "-";
	EncodeNested ( tAggr, tNothing, dRes, eFormat, hDatetime, iNow, tNestedBuckets, tOut );
}

// equal for buckets which the grouper puts together, so strings are compared by the collation
static std::string RenderBucketKey ( const StrVec_t & dKeyAttrs, const CSphSchema & tSchema, const CSphMatch & tMatch, ESphCollation eCollation )
{
	JsonEscapedBuilder tKey;
	for ( const CSphString & sAttr : dKeyAttrs )
	{
		const CSphColumnInfo * pAttr = tSchema.GetAttr ( sAttr.cstr() );
		assert ( pAttr );
		if ( pAttr->m_eAttrType!=SPH_ATTR_STRINGPTR )
		{
			JsonObjAddAttr ( tKey, pAttr->m_eAttrType, "k", tMatch, pAttr->m_tLocator );
			continue;
		}

		const ByteBlob_t dValue = sphUnpackPtrAttr ( (const BYTE *)tMatch.GetAttr ( pAttr->m_tLocator ) );
		const uint64_t uHash = dValue.second ? GetStringHashCalcFunc ( eCollation ) ( dValue.first, dValue.second, SPH_FNV64_SEED ) : 0;
		tKey.Appendf ( UINT64_FMT ",", uHash );
	}
	return tKey.cstr() ? tKey.cstr() : "";
}

// checks an aggregation with nested ones and everything below it
static bool CheckNestedResults ( const JsonAggr_t & tAggr, const VecTraits_T<AggrResult_t> & dRes, CSphString & sError )
{
	const AggrResult_t & tRes = dRes[tAggr.m_iResult];
	if ( !tRes.m_iSuccesses )
	{
		sError = tRes.m_sError;
		return false;
	}

	if ( tRes.m_iTotalMatches>MAX_NESTED_BUCKETS )
	{
		sError.SetSprintf ( "too many buckets in aggregation '%s', the limit is %d", tAggr.m_sBucketName.cstr(), MAX_NESTED_BUCKETS );
		return false;
	}

	for ( const JsonAggr_t & tNested : tAggr.m_dNested )
		if ( !CheckNestedResults ( tNested, dRes, sError ) )
			return false;

	return true;
}

static void EncodeAggr ( const JsonAggr_t & tAggr, int iAggrItem, const VecTraits_T<AggrResult_t> & dRes, const AggrResult_t & tRes, ResultSetFormat_e eFormat, const sph::StringSet & hDatetime, int iNow, const CSphString & sDistinctName, facet::FacetStatusSources_t tStatus, const AggrParentBucket_t * pParent, NestedBuckets_t & tNestedBuckets, JsonEscapedBuilder & tOut )
{
	if ( tAggr.m_eAggrFunc==Aggr_e::COUNT )
		return;

	// the aggregation's query failed (its error is in the result); there is nothing to encode
	if ( tRes.m_dResults.IsEmpty() )
		return;

	const CSphColumnInfo * pCount = tRes.m_tSchema.GetAttr ( "count(*)" );
	const CSphSchema & tRawSchema = tRes.m_dResults.First().m_tSchema;
	AggrKeyTrait_t tKey;
	bool bHasKey = GetAggrKey ( tAggr, tRes.m_tSchema, tRawSchema, iAggrItem, iNow, tKey );
	// Elasticsearch clients read this form; only nested aggregations and their parents get it
	tKey.m_bZoneKeys = eFormat==ResultSetFormat_e::ES && tAggr.m_eAggrFunc==Aggr_e::DATE_HISTOGRAM && !tAggr.m_tDateHist.m_sTimeZone.IsEmpty() && ( pParent || !tAggr.m_dNested.empty() );
	const CSphColumnInfo * pDistinct = nullptr;
	if ( !sDistinctName.IsEmpty() )
		pDistinct = tRes.m_tSchema.GetAttr ( sDistinctName.cstr() );

	// might be null for empty result set
	auto dMatches = GetResultMatches ( tRes.m_dResults.First().m_dMatches, tRes.m_tSchema, tRes.m_iOffset, tRes.m_iCount, tAggr );

	// the buckets to encode: all of them, or the ones of the parent bucket
	std::vector<const CSphMatch *> dAll;
	const std::vector<const CSphMatch *> * pBuckets = &dAll;
	if ( pParent )
	{
		auto [tIt, bNew] = tNestedBuckets.m_hResults.try_emplace ( tAggr.m_iResult );
		if ( bNew )
			for ( const CSphMatch & tMatch : dMatches )
				tIt->second[RenderBucketKey ( pParent->m_dKeyAttrs, tRes.m_tSchema, tMatch, tNestedBuckets.m_eCollation )].push_back ( &tMatch );
		pBuckets = &tIt->second[pParent->m_sKey];
	} else
		for ( const CSphMatch & tMatch : dMatches )
			dAll.push_back ( &tMatch );

	// "size" counts within one parent
	int iLeft = INT_MAX;
	if ( pParent && tAggr.m_eAggrFunc==Aggr_e::NONE )
		iLeft = tAggr.m_iSize ? tAggr.m_iSize : DEFAULT_TERMS_SIZE;

	CSphString sBucketName;
	sBucketName.SetSprintf ( R"("%s":{)", tAggr.m_sBucketName.cstr() );
	tOut.StartBlock ( ",", sBucketName.cstr(), "}" );

	if ( tAggr.m_eAggrFunc==Aggr_e::FILTER || tAggr.m_eAggrFunc==Aggr_e::FILTERS )
	{
		// their own key is one constant, so nested buckets are found by the keys of the buckets above
		const AggrParentBucket_t tSame = pParent ? *pParent : AggrParentBucket_t();
		const bool bNamed = tAggr.m_eAggrFunc==Aggr_e::FILTERS;
		if ( bNamed )
			tOut.StartBlock ( ",", R"("buckets":{)", "}" );
		else if ( bHasKey && pCount && !pBuckets->empty() )
			JsonObjAddAttr ( tOut, pCount->m_eAttrType, "doc_count", *pBuckets->front(), pCount->m_tLocator );
		else
			tOut.Sprintf ( R"("doc_count":0)" );

		EncodeNested ( tAggr, tSame, dRes, eFormat, hDatetime, iNow, tNestedBuckets, tOut );

		if ( bNamed )
			tOut.FinishBlock ( false ); // buckets
		tOut.FinishBlock ( false ); // named bucket obj
		return;
	}

	// aggr.significant
	switch ( tAggr.m_eAggrFunc )
	{
	case Aggr_e::SIGNIFICANT: // FIXME!!! add support
		tOut.Appendf ( "\"doc_count\":" INT64_FMT ",", tRes.m_iTotalMatches  );
		tOut.Appendf ( "\"bg_count\":" INT64_FMT ",", tRes.m_iTotalMatches  );
		break;
	default: break;
	}

	// after_key for aggr.composite
	if ( bHasKey && pCount && tAggr.m_eAggrFunc==Aggr_e::COMPOSITE && dMatches.GetLength() )
	{
		tOut.StartBlock ( ",", R"("after_key":{)", "}" );
		for ( const auto & tItem : tKey.m_dCompositeKeys )
			JsonObjAddAttr ( tOut, tItem.m_eAttrType, tItem.m_sName, dMatches.Last(), tItem.m_tLocator );
		tOut.FinishBlock ( false ); // named bucket obj
	}

	if ( !IsSingleValue ( tAggr.m_eAggrFunc ) )
	{
		// buckets might be named objects or array
		if ( tKey.m_bKeyed )
			tOut.StartBlock ( ",", R"("buckets":{)", "}" );
		else
			tOut.StartBlock ( ",", R"("buckets":[)", "]" );

		// might be null for empty result set
		if ( bHasKey && pCount )
		{
			JsonEscapedBuilder tPrefixBucketBlock;
			JsonEscapedBuilder tBufMatch;

			// empty buckets are added for nested requests only: not above a "terms" aggregation, and not in a plain
			// histogram. A custom order leaves no place for them
			std::vector<const CSphMatch *> dFilled;
			int64_t iFirstKey = 0;
			if ( tAggr.m_bFillEmpty && ( pParent || !tAggr.m_dNested.empty() ) && !HasTermsBelow ( tAggr ) && tAggr.m_dOrder.IsEmpty() && !tAggr.m_tHist.m_bFloat )
			{
				dFilled = *pBuckets;
				if ( FillEmptyBuckets ( tAggr, *tKey.m_pKey, dFilled, iFirstKey, tNestedBuckets ) )
					pBuckets = &dFilled;
			}

			// the columns which tell the buckets below this one apart
			StrVec_t dChildAttrs;
			if ( pParent )
				dChildAttrs.Append ( pParent->m_dKeyAttrs );
			if ( tKey.m_pKey )
				dChildAttrs.Add ( tKey.m_pKey->m_sName );

			int64_t iNext = 0;
			for ( const CSphMatch * pMatch : *pBuckets )
			{
				const int64_t iPos = iNext++;
				if ( iLeft--<=0 )
					break;

				if ( !pMatch )
				{
					EncodeEmptyBucket ( tAggr, dChildAttrs, iFirstKey + iPos*std::get<int64_t> ( tAggr.m_tHist.m_tInterval ), dRes, eFormat, hDatetime, iNow, tNestedBuckets, tOut );
					continue;
				}
				const CSphMatch & tMatch = *pMatch;

				RangeKeyDesc_t * pRange = nullptr;
				if ( tAggr.m_eAggrFunc==Aggr_e::RANGE || tAggr.m_eAggrFunc==Aggr_e::DATE_RANGE )
				{
					int iBucket = tMatch.GetAttr ( tKey.m_pKey->m_tLocator );
					pRange = tKey.m_tRangeNames ( iBucket );
					// lets skip bucket with out of ranges index, ie _all
					if ( !pRange )
						continue;
				}

				// bucket item is array item or dict item
				const char * sBucketPrefix = GetBucketPrefix ( tKey, tAggr.m_eAggrFunc, pRange, tMatch, tPrefixBucketBlock );
				ScopedComma_c sBucketBlock ( tOut, ",", sBucketPrefix, "}" );
				PrintKey ( tKey, tAggr.m_eAggrFunc, pRange, tMatch, eFormat, hDatetime, tBufMatch, tOut );

				JsonObjAddAttr ( tOut, pCount->m_eAttrType, "doc_count", tMatch, pCount->m_tLocator );
				if ( tStatus.HasStatus() )
					tOut.Sprintf ( R"("status":"%s")", facet::GetBucketStatus ( tMatch, tRes.m_tSchema, tStatus ) );
				// FIXME!!! add support
				if ( tAggr.m_eAggrFunc==Aggr_e::SIGNIFICANT )
				{
					tOut.Sprintf ( R"("score":0.001)" );
					JsonObjAddAttr ( tOut, pCount->m_eAttrType, "bg_count", tMatch, pCount->m_tLocator );
				}
				if ( pDistinct )
					JsonObjAddAttr ( tOut, pDistinct->m_eAttrType, pDistinct->m_sName.cstr(), tMatch, pDistinct->m_tLocator );

				if ( !tAggr.m_dNested.empty() && tKey.m_pKey )
				{
					AggrParentBucket_t tBucket;
					tBucket.m_dKeyAttrs.Append ( dChildAttrs );
					tBucket.m_sKey = RenderBucketKey ( tBucket.m_dKeyAttrs, tRes.m_tSchema, tMatch, tNestedBuckets.m_eCollation );
					EncodeNested ( tAggr, tBucket, dRes, eFormat, hDatetime, iNow, tNestedBuckets, tOut );
				}
			}
		}
	
		tOut.FinishBlock ( false ); // buckets array

	} else
	{
		const CSphMatch * pFirst = pBuckets->empty() ? nullptr : pBuckets->front();
		const bool bMinMaxAvg = tAggr.m_eAggrFunc==Aggr_e::MIN || tAggr.m_eAggrFunc==Aggr_e::MAX || tAggr.m_eAggrFunc==Aggr_e::AVG;

		// an empty bucket
		if ( pParent && !pFirst && ( bMinMaxAvg || tAggr.m_eAggrFunc==Aggr_e::SUM ) )
			tOut.Sprintf ( bMinMaxAvg ? R"("value":null)" : R"("value":0)" );
		else if ( bHasKey && pFirst && tKey.m_pKey )
		{
			const CSphMatch & tMatch = *pFirst;
			switch ( tAggr.m_eAggrFunc )
			{
			case Aggr_e::PERCENTILES:
				EncodePercentilesValues ( tAggr, tMatch, *tKey.m_pKey, tOut );
				break;
			case Aggr_e::PERCENTILE_RANKS:
				EncodePercentileRanksValues ( tAggr, tMatch, *tKey.m_pKey, tOut );
				break;
			case Aggr_e::MAD:
			{
				TDigest_c tDigest ( GetTdigestCompression ( *tKey.m_pKey ) );
				LoadTdigestFromMatch ( tMatch, *tKey.m_pKey, tDigest );

				double fMad = 0.0;
				if ( CalcMadFromDigest ( tDigest, fMad, tAggr.m_dMadCentroidScratch, tAggr.m_dMadDeviationScratch ) )
				{
					CSphString sValue = FormatNumeric ( fMad );
					AppendValueStringFields ( tOut, sValue );
				} else
					AppendNullValueFields ( tOut );
				break;
			}
			default:
				if ( pCount )
			JsonObjAddAttr ( tOut, tKey.m_pKey->m_eAttrType, "value", tMatch, tKey.m_pKey->m_tLocator );
				break;
			}
		}
	}

	tOut.FinishBlock ( false ); // named bucket obj
}

void JsonRenderAccessSpecs ( JsonEscapedBuilder & tRes, const bson::Bson_c & tBson, bool bWithZones )
{
	using namespace bson;
	{
		ScopedComma_c sFieldsArray ( tRes, ",", "\"fields\":[", "]" );
		Bson_c ( tBson.ChildByName ( SZ_FIELDS ) ).ForEach ( [&tRes] ( const NodeHandle_t & tNode ) {
			tRes.AppendEscapedWithComma ( String ( tNode ).cstr() );
		} );
	}
	int iPos = (int)Int ( tBson.ChildByName ( SZ_MAX_FIELD_POS ) );
	if ( iPos )
		tRes.Sprintf ( "\"max_field_pos\":%d", iPos );

	if ( !bWithZones )
		return;

	auto tZones = tBson.GetFirstOf ( { SZ_ZONES, SZ_ZONESPANS } );
	ScopedComma_c dZoneDelim ( tRes, ", ", ( tZones.first==1 ) ? "\"zonespans\":[" : "\"zones\":[", "]" );
	Bson_c ( tZones.second ).ForEach ( [&tRes] ( const NodeHandle_t & tNode ) {
		tRes << String ( tNode );
	} );
}

bool JsonRenderKeywordNode ( JsonEscapedBuilder & tRes, const bson::Bson_c& tBson )
{
	using namespace bson;
	auto tWord = tBson.ChildByName ( SZ_WORD );
	if ( IsNullNode ( tWord ) )
		return false;

	ScopedComma_c sRoot ( tRes.Object() );
	tRes << R"("type":"KEYWORD")";
	tRes << "\"word\":";
	tRes.AppendEscapedSkippingComma ( String ( tWord ).cstr () );
	tRes.Sprintf ( R"("querypos":%d)", Int ( tBson.ChildByName ( SZ_QUERYPOS ) ) );

	if ( Bool ( tBson.ChildByName ( SZ_EXCLUDED ) ) )
		tRes << R"("excluded":true)";
	if ( Bool ( tBson.ChildByName ( SZ_EXPANDED ) ) )
		tRes << R"("expanded":true)";
	if ( Bool ( tBson.ChildByName ( SZ_FIELD_START ) ) )
		tRes << R"("field_start":true)";
	if ( Bool ( tBson.ChildByName ( SZ_FIELD_END ) ) )
		tRes << R"("field_end":true)";
	if ( Bool ( tBson.ChildByName ( SZ_FIELD_END ) ) )
		tRes << R"("morphed":true)";
	auto tBoost = tBson.ChildByName ( SZ_BOOST );
	if ( !IsNullNode ( tBoost ) )
	{
		auto fBoost = Double ( tBoost );
		if ( fBoost!=1.0f ) // really comparing floats?
			tRes.Sprintf ( R"("boost":%f)", fBoost );
	}
	return true;
}

void FormatJsonPlanFromBson ( JsonEscapedBuilder& tOut, bson::NodeHandle_t dBson, PLAN_FLAVOUR ePlanFlavour )
{
	using namespace bson;
	if ( dBson==nullnode )
		return;

	if ( ePlanFlavour == PLAN_FLAVOUR::EDESCR )
	{
		auto dRootBlock = tOut.ObjectBlock();
		tOut << "\"description\":";
		tOut.AppendEscapedSkippingComma ( sph::RenderBsonPlanBrief ( dBson ).cstr() );
		tOut.FinishBlocks ( dRootBlock );
		return;
	}

	Bson_c tBson ( dBson );

	if ( JsonRenderKeywordNode ( tOut, tBson) )
		return;

	auto dRootBlock = tOut.ObjectBlock();

	tOut << "\"type\":";
	tOut.AppendEscapedSkippingComma ( String ( tBson.ChildByName ( SZ_TYPE ) ).cstr() );

	if ( ePlanFlavour==PLAN_FLAVOUR::EBOTH )
	{
		tOut << "\"description\":";
		tOut.AppendEscapedSkippingComma ( sph::RenderBsonPlanBrief ( dBson ).cstr () );
	}

	Bson_c ( tBson.ChildByName ( SZ_OPTIONS ) ).ForEach ( [&tOut] ( CSphString&& sName, const NodeHandle_t & tNode ) {
		tOut.Sprintf ( R"("options":"%s=%d")", sName.cstr (), (int) Int ( tNode ) );
	} );

	JsonRenderAccessSpecs ( tOut, dBson, true );

	tOut.StartBlock ( ",", "\"children\":[", "]" );
	Bson_c ( tBson.ChildByName ( SZ_CHILDREN ) ).ForEach ( [&] ( const NodeHandle_t & tNode ) {
		FormatJsonPlanFromBson ( tOut, tNode, ePlanFlavour );
	} );
	tOut.FinishBlocks ( dRootBlock );
}

} // static

CSphString JsonEncodeResultError ( const CSphString & sError, int iStatus )
{
	JsonEscapedBuilder tOut;
	CSphString sResult;

	tOut.StartBlock ( ",", "{ \"error\":", "}" );
	tOut.AppendEscaped ( sError.cstr(), EscBld::eEscape );

	tOut.AppendName ( "status" );
	tOut << iStatus;

	tOut.FinishBlock ( false );

	tOut.MoveTo ( sResult ); // since simple return tOut.cstr() will cause copy of string, then returning it.
	return sResult;
}

static CSphString JsonEncodeResultError ( const CSphString & sError, const char * sErrorType=nullptr, int * pStatus=nullptr, const char * sIndex=nullptr )
{
	JsonEscapedBuilder tOut;
	CSphString sResult;

	tOut.StartBlock ( ",", "{", "}" );

	tOut.StartBlock ( ",", R"("error":{)", "}" );

	tOut.AppendName ( "type" );
	tOut.AppendEscaped ( ( sErrorType ? sErrorType : "Error" ), EscBld::eEscape );

	tOut.AppendName ( "reason" );
	tOut.AppendEscaped ( sError.cstr(), EscBld::eEscape );

	if ( sIndex )
	{
		tOut.AppendName ( "table" );
		tOut.AppendEscaped ( sIndex, EscBld::eEscape );
	}

	tOut.FinishBlock ( false );

	if ( pStatus )
	{
		tOut.AppendName ( "status" );
		tOut << *pStatus;
	}

	tOut.FinishBlock ( false );

	tOut.MoveTo ( sResult ); // since simple return tOut.cstr() will cause copy of string, then returning it.
	return sResult;
}


CSphString JsonEncodeResultError ( const CSphString & sError, const char * sErrorType, int iStatus )
{
	return JsonEncodeResultError ( sError, sErrorType, &iStatus );
}


CSphString JsonEncodeResultError ( const CSphString & sError, const char * sErrorType, int iStatus, const char * sIndex )
{
	return JsonEncodeResultError ( sError, sErrorType, &iStatus, sIndex );
}

CSphString HandleShowProfile ( const QueryProfile_c& p )
{
#define SPH_QUERY_STATE( _name, _desc ) _desc,
	static const char* dStates[SPH_QSTATE_TOTAL] = { SPH_QUERY_STATES };
#undef SPH_QUERY_STATES

	JsonEscapedBuilder sProfile;
	int64_t tmTotal = 0;
	int iCount = 0;
	for ( int i = 0; i < SPH_QSTATE_TOTAL; ++i )
	{
		if ( p.m_dSwitches[i] <= 0 )
			continue;
		tmTotal += p.m_tmTotal[i];
		iCount += p.m_dSwitches[i];
	}

	{
		auto arrayw = sProfile.ArrayW();

		for ( int i = 0; i < SPH_QSTATE_TOTAL; ++i )
		{
			if ( p.m_dSwitches[i] <= 0 )
				continue;

			auto _ = sProfile.ObjectW();
			sProfile.NamedString ( "status", dStates[i] );
			sProfile.NamedVal ( "duration", FixedFrac_T<int64_t, 6> ( p.m_tmTotal[i] ) );
			sProfile.NamedVal ( "switches", p.m_dSwitches[i] );
			sProfile.NamedVal ( "percent", FixedFrac_T<int64_t, 2> ( PercentOf ( p.m_tmTotal[i], tmTotal, 2 ) ) );
		}
		{
			auto _ = sProfile.ObjectW();
			sProfile.NamedString ( "status", "total" );
			sProfile.NamedVal ( "duration", FixedFrac_T<int64_t, 6> ( tmTotal ) );
			sProfile.NamedVal ( "switches", iCount );
			sProfile.NamedVal ( "percent", FixedFrac_T<int64_t, 2> ( PercentOf ( tmTotal, tmTotal, 2 ) ) );
		}
	}
	return (CSphString)sProfile;
}


static void AddJoinedWeight ( JsonEscapedBuilder & tOut, const CSphQuery & tQuery, const CSphMatch & tMatch, const CSphColumnInfo * pJoinedWeightAttr )
{
	if ( !pJoinedWeightAttr )
		return;

	tOut.Sprintf ( R"("%s._score":%d)", tQuery.m_sJoinIdx.cstr(), (int)tMatch.GetAttr ( pJoinedWeightAttr->m_tLocator ) );
}


static const char * GetResultIndexName ( const AggrResult_t & tRes, const JsonQuery_c & tQuery, const CSphMatch & tMatch, bool bTag, int iTag )
{
	int iIndexTag = bTag ? tMatch.m_iTag : iTag;
	if ( iIndexTag>=0 && iIndexTag<tRes.m_dIndexNames.GetLength() )
		return tRes.m_dIndexNames[iIndexTag].scstr();

	if ( tRes.m_dIndexNames.GetLength()==1 )
		return tRes.m_dIndexNames[0].scstr();

	return tQuery.m_sIndexes.cstr();
}


CSphString sphEncodeResultJson ( const VecTraits_T<AggrResult_t>& dRes, const JsonQuery_c & tQuery, QueryProfile_c * pProfile, ResultSetFormat_e eFormat )
{
	assert ( dRes.GetLength()>=1 );
	const AggrResult_t & tRes = dRes[0];

	if ( !tRes.m_iSuccesses )
		return JsonEncodeResultError ( tRes.m_sError );

	CSphString sNestedError;
	for ( const JsonAggr_t & tAggr : tQuery.m_dAggs )
		if ( !tAggr.m_dNested.empty() && !CheckNestedResults ( tAggr, dRes, sNestedError ) )
			return JsonEncodeResultError ( sNestedError );

	JsonEscapedBuilder tOut;
	CSphString sResult;
	NestedBuckets_t tNestedBuckets { tQuery.m_eCollation };

	tOut.ObjectBlock();

	tOut.Sprintf (R"("took":%d,"timed_out":false)", tRes.GetQueryTimeMs() );
	if ( !tRes.m_sWarning.IsEmpty() )
	{
		tOut.StartBlock ( nullptr, R"("warning":{"reason":)", "}" );
		tOut.AppendEscapedWithComma ( tRes.m_sWarning.cstr () );
		tOut.FinishBlock ( false );
	}

	if ( eFormat==ResultSetFormat_e::ES )
		tOut += R"("_shards":{ "total": 1, "successful": 1, "skipped": 0, "failed": 0 })";

	auto sHitMeta = tOut.StartBlock ( ",", R"("hits":{)", "}" );

	tOut.Sprintf ( R"("total":%d)", tRes.m_iTotalMatches );
	tOut.Sprintf ( R"("total_relation":%s)", tRes.m_bTotalMatchesApprox ? R"("gte")" : R"("eq")" );
	if ( eFormat==ResultSetFormat_e::ES )
		tOut += R"("max_score": null)";

	const ISphSchema & tSchema = tRes.m_tSchema;
	CSphVector<BYTE> dTmp;

	CSphBitvec tAttrsToSend;
	sphGetAttrsToSend ( tSchema, false, true, tAttrsToSend );

	const CSphColumnInfo * pJoinedWeightAttr = tQuery.m_sJoinIdx.IsEmpty() ? nullptr : tSchema.GetAttr ( GetJoinedWeightName(tQuery).cstr() );

	int iHighlightAttr = -1;
	int nSchemaAttrs = tSchema.GetAttrsCount();
	CSphBitvec dSkipAttrs ( nSchemaAttrs );
	for ( int iAttr=0; iAttr<nSchemaAttrs; iAttr++ )
	{
		if ( !tAttrsToSend.BitGet(iAttr) )
			continue;

		const CSphColumnInfo & tCol = tSchema.GetAttr(iAttr);
		const CSphString & sName = tCol.m_sName;

		if ( IsHighlightAttr ( sName ) )
			iHighlightAttr = iAttr;

		if ( NeedToSkipAttr ( sName, tQuery ) )
			dSkipAttrs.BitSet ( iAttr );

		if ( eFormat==ResultSetFormat_e::ES && tCol.m_eAttrType==SPH_ATTR_TOKENCOUNT )
			dSkipAttrs.BitSet ( iAttr );
	}

	tOut.StartBlock ( ",", R"("hits":[)", "]" );

	if ( !tQuery.m_bGroupEmulation )
	{
		const CSphColumnInfo * pId = tSchema.GetAttr ( sphGetDocidName() );
		const CSphColumnInfo * pKNNDist = tSchema.GetAttr ( GetKnnDistAttrName() );
		const CSphColumnInfo * pHybridScore = tSchema.GetAttr ( GetHybridScoreAttrName() );

		bool bCompatId = false;
		bool bUuidId = false;
		const CSphColumnInfo * pCompatRaw = nullptr;
		const CSphColumnInfo * pCompatVer = nullptr;
		if ( eFormat==ResultSetFormat_e::ES )
		{
			const CSphColumnInfo * pCompatId = tSchema.GetAttr ( "_id" );
			if ( pCompatId )
			{
				bCompatId = true;
				pId = pCompatId;
			}

			pCompatRaw = tSchema.GetAttr ( "_raw" );
			pCompatVer = tSchema.GetAttr ( "_version" );
		}

		const CSphColumnInfo * pUuidId = tSchema.GetAttr ( sphGetUuidDocidName() );
		if ( pUuidId && !bCompatId )
		{
			pId = pUuidId;
			bUuidId = true;
		}

		bool bTag = tRes.m_bTagsAssigned;
		int iTag = ( bTag ? 0 : tRes.m_dResults.First().m_iTag );
		auto dMatches = tRes.m_dResults.First ().m_dMatches.Slice ( tRes.m_iOffset, tRes.m_iCount );

		for ( const auto & tMatch : dMatches )
		{
			ScopedComma_c sQueryComma ( tOut, ",", "{", "}" );

			// note, that originally there is string UID, so we just output number in quotes for docid here
			// number in quotes in compat mode or just number for _id
			if ( bUuidId )
			{
				JsonObjAddAttr ( tOut, pId->m_eAttrType, "_id", tMatch, pId->m_tLocator );
				tOut.Sprintf ( R"("_score":%d)", tMatch.m_iWeight );
			}
			else if ( bCompatId || ( eFormat==ResultSetFormat_e::ES ) )
			{
				DocID_t tDocID = tMatch.GetAttr ( pId->m_tLocator );
				tOut.Sprintf ( R"("_id":"%llu","_score":%d)", tDocID, tMatch.m_iWeight );
			}
			else if ( pId )
			{
				DocID_t tDocID = tMatch.GetAttr ( pId->m_tLocator );
				tOut.Sprintf ( R"("_id":%U,"_score":%d)", tDocID, tMatch.m_iWeight );
			}
			else
				tOut.Sprintf ( R"("_score":%d)", tMatch.m_iWeight );

			AddJoinedWeight ( tOut, tQuery, tMatch, pJoinedWeightAttr );

			if ( eFormat==ResultSetFormat_e::ES )
			{
				tOut.Sprintf ( R"("_index":"%s")", GetResultIndexName ( tRes, tQuery, tMatch, bTag, iTag ) );
				tOut += R"("_type": "doc")";
				if ( pCompatVer )
					JsonObjAddAttr ( tOut, pCompatVer->m_eAttrType, "_version", tMatch, pCompatVer->m_tLocator );
				else
					tOut += R"("_version": 1)";
			}

			if ( pKNNDist )
				tOut.Sprintf( R"("_knn_dist":%f)", tMatch.GetAttrFloat ( pKNNDist->m_tLocator ) );

			if ( pHybridScore )
				tOut.Sprintf( R"("_hybrid_score":%f)", tMatch.GetAttrFloat ( pHybridScore->m_tLocator ) );

			tOut.StartBlock ( ",", "\"_source\":{", "}");

			if ( pCompatRaw )
				JsonObjAddAttr ( tOut, pCompatRaw->m_eAttrType, "_raw", tMatch, pCompatRaw->m_tLocator );
			else
				for ( int iAttr=0; iAttr<nSchemaAttrs; iAttr++ )
				{
					if ( !tAttrsToSend.BitGet(iAttr) )
						continue;

					if ( dSkipAttrs.BitGet ( iAttr ) )
						continue;

					const CSphColumnInfo & tCol = tSchema.GetAttr(iAttr);
					const char * szAttrName = tCol.m_sName==sphGetUuidDocidName() ? sphGetDocidName() : tCol.m_sName.cstr();
					JsonObjAddAttr ( tOut, tCol.m_eAttrType, szAttrName, tMatch, tCol.m_tLocator );
				}

			tOut.FinishBlock ( false ); // _source obj

			if ( iHighlightAttr!=-1 )
				EncodeHighlight ( tMatch, iHighlightAttr, tSchema, tOut );

			if ( eFormat==ResultSetFormat_e::ES )
			{
				if ( tQuery.m_dDocFields.GetLength() )
					EncodeFields ( tQuery.m_dDocFields, tRes, tMatch, tSchema, false, R"("fields":{)", "}", tOut );
				if ( tQuery.m_dSortFields.GetLength() )
					EncodeFields ( tQuery.m_dSortFields, tRes, tMatch, tSchema, true, R"("sort":[)", "]", tOut );
			}
		}
	}

	tOut.FinishBlocks ( sHitMeta, false ); // hits array, hits meta

	if ( tQuery.m_bGroupEmulation || dRes.GetLength()>1 )
	{
		sph::StringSet hDatetime;
		if ( eFormat==ResultSetFormat_e::ES )
		{
			tQuery.m_dDocFields.for_each ( [&hDatetime]( const auto & tDocfield )
			{
					if ( tDocfield.m_bDateTime )
						hDatetime.Add ( tDocfield.m_sName );
			});
		}
		CSphString sDistinctName;
		tQuery.m_dItems.any_of ( [&]( const CSphQueryItem & tItem ) {
			if ( tItem.m_sExpr=="@distinct" )
			{
				sDistinctName = tItem.m_sAlias;
				return true;
			}
			return false;
		});

		if ( tQuery.m_bGroupEmulation )
		{
			tOut.StartBlock ( ",", R"("aggregations":{)", "}");
			CSphVector<CSphFilterSettings> dSelectedFilters;
			const bool bNeedStatus = facet::GetFilterMode ( tQuery, tQuery.m_dAggs[0].m_tFacetFilter )!=FacetFilterMode_e::Strict && facet::IsJsonFacetStatusBucket ( tQuery.m_dAggs[0].m_eAggrFunc );
			facet::FacetStatusSources_t tStatus;
			if ( bNeedStatus )
			{
				tStatus.m_bEmitStatus = true;
				tStatus.m_pSelectedFilters = facet::CollectSelectedFiltersForAttr ( tQuery.m_dFilters, tQuery.m_dAggs[0].m_sCol, dSelectedFilters );
			}
			EncodeAggr ( tQuery.m_dAggs[0], 1, dRes, dRes[0], eFormat, hDatetime, tQuery.m_iNow, sDistinctName, tStatus, nullptr, tNestedBuckets, tOut );
			tOut.FinishBlock ( false ); // aggregations obj

		} else
		{
			CSphVector<CSphFilterSettings> dSelectedFilters;
			facet::FacetBucketSet_t dAvailableBuckets;
			tOut.StartBlock ( ",", R"("aggregations":{)", "}");
			ARRAY_FOREACH ( i, tQuery.m_dAggs )
			{
				const JsonAggr_t & tAggr = tQuery.m_dAggs[i];
				int iResultSet = tAggr.m_iResult>=0 ? tAggr.m_iResult : i+1;
				if ( iResultSet<0 || iResultSet>=dRes.GetLength() )
					continue;

				dSelectedFilters.Resize ( 0 );
				dAvailableBuckets.Reset();

				FacetFilterMode_e eMode = facet::GetFilterMode ( tQuery, tAggr.m_tFacetFilter );
				const bool bNeedStatus = eMode!=FacetFilterMode_e::Strict && facet::IsJsonFacetStatusBucket ( tAggr.m_eAggrFunc );
				facet::FacetStatusSources_t tStatus;
				if ( bNeedStatus )
				{
					tStatus.m_bEmitStatus = true;
					tStatus.m_pSelectedFilters = facet::CollectSelectedFiltersForAttr ( tQuery.m_dFilters, tAggr.m_sCol, dSelectedFilters );
				}

				if ( bNeedStatus && eMode==FacetFilterMode_e::Max && tAggr.m_iStrictResult>=0 && tAggr.m_iStrictResult<dRes.GetLength() )
				{
					const auto & tRes = dRes[tAggr.m_iStrictResult];
					const CSphColumnInfo * pKey = nullptr;
					if ( tRes.m_iSuccesses )
						pKey = GetJsonFacetStatusAttr ( tAggr, i, tQuery.m_iNow, dRes[iResultSet], tRes );
					if ( pKey )
					{
						VecTraits_T<CSphMatch> dMatches;
						if ( !tRes.m_dResults.IsEmpty() )
						{
							if ( tAggr.m_iZeroesResult>=0 )
								dMatches = tRes.m_dResults.First().m_dMatches;
							else
								dMatches = GetResultMatches ( tRes.m_dResults.First().m_dMatches, tRes.m_tSchema, tRes.m_iOffset, tRes.m_iCount, tAggr );
						}
						tStatus.m_pAvailableBuckets = facet::CollectFacetAvailableFilters ( tRes, pKey->m_sName, dMatches, dAvailableBuckets );
					}
				}

				EncodeAggr ( tAggr, i, dRes, dRes[iResultSet], eFormat, hDatetime, tQuery.m_iNow, sDistinctName, tStatus, nullptr, tNestedBuckets, tOut );
			}
			tOut.FinishBlock ( false ); // aggregations obj
		}
	}

	CSphString sScroll;
	if ( dRes.GetLength() && FormatScrollSettings ( tRes, tQuery, sScroll ) )
		tOut.Sprintf ( R"("scroll":"%s")", sScroll.cstr() );

	if ( eFormat==ResultSetFormat_e::ES )
		tOut += R"("status": 200)";

	if ( pProfile && pProfile->m_bNeedProfile )
	{
		auto sProfile = HandleShowProfile ( *pProfile );
		tOut.Sprintf ( R"("profile":{"query":%s})", sProfile.cstr () );
	}

	if ( pProfile && pProfile->m_eNeedPlan != PLAN_FLAVOUR::ENONE )
	{
		JsonEscapedBuilder sPlan;
		FormatJsonPlanFromBson ( sPlan, bson::MakeHandle ( pProfile->m_dPlan ), pProfile->m_eNeedPlan );
		if ( sPlan.IsEmpty() )
			tOut << R"("plan":null)";
		else
			tOut.Sprintf ( R"("plan":{"query":%s})", sPlan.cstr() );
	}

	if ( !tNestedBuckets.m_sError.IsEmpty() )
		return JsonEncodeResultError ( tNestedBuckets.m_sError );

	tOut.FinishBlocks (); tOut.MoveTo ( sResult ); return sResult;
}


JsonObj_c sphEncodeInsertResultJson ( const char * szIndex, bool bReplace, DocID_t tDocId, const char * szDocId, ResultSetFormat_e eFormat )
{
	JsonObj_c tObj;

	tObj.AddStr ( ( eFormat==ResultSetFormat_e::ES ? "_index" : "table" ), szIndex );
	if ( szDocId )
		tObj.AddStr ( "id", szDocId );
	else
		tObj.AddUint ( "id", tDocId );
	tObj.AddBool ( "created", !bReplace );
	tObj.AddStr ( "result", bReplace ? "updated" : "created" );
	tObj.AddInt ( "status", bReplace ? 200 : 201 );

	return tObj;
}

JsonObj_c sphEncodeTxnResultJson ( const char* szIndex, DocID_t tDocId, const char * szDocId, int iInserts, int iDeletes, int iUpdates, ResultSetFormat_e eFormat )
{
	JsonObj_c tObj;

	tObj.AddStr ( ( eFormat==ResultSetFormat_e::ES ? "_index" : "table" ), szIndex );
	if ( szDocId )
		tObj.AddStr ( "_id", szDocId );
	else
		tObj.AddInt ( "_id", tDocId );
	tObj.AddInt ( "created", iInserts );
	tObj.AddInt ( "deleted", iDeletes );
	tObj.AddInt ( "updated", iUpdates );
	bool bReplaced = (iInserts!=0 && iDeletes!=0);
	tObj.AddStr ( "result", bReplaced ? "updated" : "created" );
	tObj.AddInt ( "status", bReplaced ? 200 : 201 );

	return tObj;
}


JsonObj_c sphEncodeUpdateResultJson ( const char * szIndex, DocID_t tDocId, int iAffected, ResultSetFormat_e eFormat, const char * szDocId )
{
	JsonObj_c tObj;

	tObj.AddStr ( ( eFormat==ResultSetFormat_e::ES ? "_index" : "table" ), szIndex );

	if ( szDocId )
	{
		tObj.AddStr ( "id", szDocId );
		tObj.AddStr ( "result", iAffected ? "updated" : "noop" );
	} else if ( !tDocId )
		tObj.AddInt ( "updated", iAffected );
	else
	{
		tObj.AddInt ( "id", tDocId );
		tObj.AddStr ( "result", iAffected ? "updated" : "noop" );
	}

	return tObj;
}


JsonObj_c sphEncodeDeleteResultJson ( const char * szIndex, DocID_t tDocId, int iAffected, ResultSetFormat_e eFormat, const char * szDocId )
{
	JsonObj_c tObj;

	tObj.AddStr ( ( eFormat==ResultSetFormat_e::ES ? "_index" : "table" ), szIndex );

	if ( szDocId )
	{
		tObj.AddStr ( "id", szDocId );
		tObj.AddBool ( "found", !!iAffected );
		tObj.AddStr ( "result", iAffected ? "deleted" : "not found" );
	} else if ( !tDocId )
		tObj.AddInt ( "deleted", iAffected );
	else
	{
		tObj.AddInt ( "id", tDocId );
		tObj.AddBool ( "found", !!iAffected );
		tObj.AddStr ( "result", iAffected ? "deleted" : "not found" );
	}

	return tObj;
}


JsonObj_c sphEncodeInsertErrorJson ( const char * szIndex, const char * szError, ResultSetFormat_e eFormat )
{
	JsonObj_c tObj, tErr;

	tErr.AddStr ( "type", szError );
	tErr.AddStr ( ( eFormat==ResultSetFormat_e::ES ? "_index" : "table" ), szIndex );

	tObj.AddItem ( "error", tErr );
	tObj.AddInt ( "status", HttpGetStatusCodes ( EHTTP_STATUS::_409 ) );

	return tObj;
}


bool sphGetResultStats ( const char * szResult, int & iAffected, int & iWarnings, bool bUpdate, CSphString & sError )
{
	JsonObj_c tJsonRoot ( szResult );
	if ( !tJsonRoot )
		return false;

	// no warnings in json results for now
	iWarnings = 0;

	CSphString sParseError;
	if ( tJsonRoot.HasItem("error") )
	{
		JsonObj_c tReplyError = tJsonRoot.GetItem ( "error" );
		if ( tReplyError.IsObj() )
		{
			JsonObj_c tReason = tReplyError.GetItem ( "reason" );
			if ( tReason && tReason.IsStr() )
				sError = tReason.StrVal();
		} else if ( tReplyError.IsStr() )
			sError = tReplyError.StrVal();
		else if ( sError.IsEmpty() )
			sError = tReplyError.AsString();

		iAffected = 0;
		return false;
	}

	// its either update or delete
	JsonObj_c tAffected = tJsonRoot.GetIntItem ( bUpdate ? "updated" : "deleted", sParseError );
	if ( tAffected )
	{
		iAffected = (int)tAffected.IntVal();
		return true;
	}

	JsonObj_c tResult = tJsonRoot.GetItem ( "result" );
	if ( tResult && tResult.IsStr() )
	{
		if ( bUpdate )
		{
			iAffected = ( tResult.StrVal()=="updated" ) ? 1 : 0;
			return true;
		}

		iAffected = ( tResult.StrVal()=="deleted" ) ? 1 : 0;
		return true;
	}

	// it was probably a query with an "id"
	JsonObj_c tId = tJsonRoot.GetIntItem ( "id", sParseError );
	if ( tId )
	{
		iAffected = 1;
		return true;
	}

	return false;
}


//////////////////////////////////////////////////////////////////////////
// Highlight

static void FormatSnippetOpts ( const CSphString & sQuery, const SnippetQuerySettings_t & tSnippetQuery, CSphQuery & tQuery )
{
	using SqlEscapedBuilder_c = EscapedStringBuilder_T<BaseQuotation_T<SqlQuotator_t>>;
	SqlEscapedBuilder_c sItem;
	sItem.StartBlock ( { FROMS(","), FROMS("HIGHLIGHT("), FROMS(")") } );
	sItem << tSnippetQuery.AsString();

	{
		ScopedComma_c tFieldComma { sItem, { FROMS(","), FROMS("'"), FROMS("'") }, false };
		for_each ( tSnippetQuery.m_hPerFieldLimits, [&sItem] ( const auto& tField ) { sItem << tField.first; } );
	}

	if ( !sQuery.IsEmpty() )
		sItem.AppendEscapedWithComma ( sQuery.cstr() );

	sItem.FinishBlock(false);

	CSphQueryItem & tItem = tQuery.m_dItems.Add();
	tItem.m_sExpr = sItem.cstr ();
	tItem.m_sAlias.SetSprintf ( "%s", g_szHighlight );
}


static bool ParseFieldsArray ( const JsonObj_c & tFields, SnippetQuerySettings_t & tSettings, CSphString & sError )
{
	for ( const auto & tField : tFields )
	{
		if ( !tField.IsStr() )
		{
			sError.SetSprintf ( "\"%s\" field should be an string", tField.Name() );
			return false;
		}

		SnippetLimits_t tDefault;
		tSettings.m_hPerFieldLimits.Add( tDefault, tField.StrVal() );
	}

	return true;
}


static bool ParseSnippetLimitsElastic ( const JsonObj_c & tSnip, SnippetLimits_t & tLimits, CSphString & sError )
{
	if ( !tSnip.FetchIntItem ( tLimits.m_iLimit, "fragment_size", sError, true ) )					return false;
	if ( !tSnip.FetchIntItem ( tLimits.m_iLimitPassages, "number_of_fragments", sError, true ) )	return false;

	return true;
}


static bool ParseSnippetLimitsSphinx ( const JsonObj_c & tSnip, SnippetLimits_t & tLimits, CSphString & sError )
{
	if ( !tSnip.FetchIntItem ( tLimits.m_iLimit, "limit", sError, true ) )					return false;

	if ( !tSnip.FetchIntItem ( tLimits.m_iLimitPassages, "limit_passages", sError, true ) )	return false;
	if ( !tSnip.FetchIntItem ( tLimits.m_iLimitPassages, "limit_snippets", sError, true ) )	return false;

	if ( !tSnip.FetchIntItem ( tLimits.m_iLimitWords, "limit_words", sError, true ) )		return false;

	return true;
}


static bool ParseFieldsObject ( const JsonObj_c & tFields, SnippetQuerySettings_t & tSettings, CSphString & sError )
{
	for ( const auto & tField : tFields )
	{
		if ( !tField.IsObj() )
		{
			sError.SetSprintf ( "\"%s\" field should be an object", tField.Name() );
			return false;
		}

		SnippetLimits_t & tLimits = tSettings.m_hPerFieldLimits.AddUnique ( tField.Name() );

		if ( !ParseSnippetLimitsElastic ( tField, tLimits, sError ) )
			return false;

		if ( !ParseSnippetLimitsSphinx ( tField, tLimits, sError ) )
			return false;
	}

	return true;
}



static bool ParseSnippetFields ( const JsonObj_c & tSnip, SnippetQuerySettings_t & tSettings, CSphString & sError )
{
	JsonObj_c tFields = tSnip.GetItem("fields");
	if ( !tFields )
		return true;

	if ( tFields.IsArray() )
		return ParseFieldsArray ( tFields, tSettings, sError );

	if ( tFields.IsObj() )
		return ParseFieldsObject ( tFields, tSettings, sError );

	sError = R"("fields" property value should be an array or an object)";
	return false;
}


static bool FetchTags ( const char * sName, const JsonObj_c & tSnip, CSphString & sVal, CSphString & sError )
{
	JsonObj_c tTag = tSnip.GetItem ( sName );
	if ( !tTag )
		return true;

	if ( tTag.IsStr() )
	{
		sVal = tTag.StrVal();
		return true;
	}

	if ( tTag.IsArray() )
	{
		if ( tTag.Size() )
			sVal = tTag[0].StrVal();
		return true;
	}

	sError.SetSprintf ( R"("%s" property value should be an array or sting)", sName );
	return false;
}


static bool ParseSnippetOptsElastic ( const JsonObj_c & tSnip, CSphString & sQuery, SnippetQuerySettings_t & tQuery, CSphString & sError )
{
	JsonObj_c tEncoder = tSnip.GetStrItem ( "encoder", sError, true );
	if ( tEncoder )
	{
		if ( tEncoder.StrVal()=="html" )
			tQuery.m_sStripMode = "retain";
	}
	else if ( !sError.IsEmpty() )
		return false;

	JsonObj_c tHlQuery = tSnip.GetObjItem ( "highlight_query", sError, true );
	if ( tHlQuery )
		sQuery = tHlQuery.AsString();
	else if ( !sError.IsEmpty() )
		return false;

	if ( !FetchTags ( "pre_tags", tSnip, tQuery.m_sBeforeMatch, sError ) )		return false;
	if ( !FetchTags ( "post_tags", tSnip, tQuery.m_sAfterMatch, sError ) )		return false;

	JsonObj_c tNoMatchSize = tSnip.GetItem ( "no_match_size" );
	if ( tNoMatchSize )
	{
		int iNoMatch = 0;
		if ( !tSnip.FetchIntItem ( iNoMatch, "no_match_size", sError, true ) )
			return false;

		tQuery.m_bAllowEmpty = iNoMatch<1;
	}

	JsonObj_c tOrder = tSnip.GetStrItem ( "order", sError, true );
	if ( tOrder )
		tQuery.m_bWeightOrder = tOrder.StrVal()=="score";
	else if ( !sError.IsEmpty() )
		return false;

	if ( !ParseSnippetLimitsElastic ( tSnip, tQuery, sError ) )
		return false;

	return true;
}


static bool ParseSnippetOptsSphinx ( const JsonObj_c & tSnip, SnippetQuerySettings_t & tOpt, CSphString & sError )
{
	if ( !ParseSnippetLimitsSphinx ( tSnip, tOpt, sError ) )
		return false;

	if ( !tSnip.FetchStrItem ( tOpt.m_sBeforeMatch, "before_match", sError, true ) )		return false;
	if ( !tSnip.FetchStrItem ( tOpt.m_sAfterMatch, "after_match", sError, true ) )			return false;
	if ( !tSnip.FetchIntItem ( tOpt.m_iAround, "around", sError, true ) )					return false;
	if ( !tSnip.FetchBoolItem ( tOpt.m_bUseBoundaries, "use_boundaries", sError, true ) )	return false;
	if ( !tSnip.FetchBoolItem ( tOpt.m_bWeightOrder, "weight_order", sError, true ) )		return false;
	if ( !tSnip.FetchBoolItem ( tOpt.m_bForceAllWords, "force_all_words", sError, true ) )	return false;
	if ( !tSnip.FetchStrItem ( tOpt.m_sStripMode, "html_strip_mode", sError, true ) )		return false;
	if ( !tSnip.FetchBoolItem ( tOpt.m_bAllowEmpty, "allow_empty", sError, true ) )			return false;
	if ( !tSnip.FetchBoolItem ( tOpt.m_bEmitZones, "emit_zones", sError, true ) )			return false;

	if ( !tSnip.FetchBoolItem ( tOpt.m_bForcePassages, "force_passages", sError, true ) )	return false;
	if ( !tSnip.FetchBoolItem ( tOpt.m_bForcePassages, "force_snippets", sError, true ) )	return false;

	if ( !tSnip.FetchBoolItem ( tOpt.m_bPackFields, "pack_fields", sError, true ) )			return false;
	if ( !tSnip.FetchBoolItem ( tOpt.m_bLimitsPerField, "limits_per_field", sError, true ) )return false;
	if ( !tSnip.FetchBoolItem ( tOpt.m_bKNNChunk, "knn_chunk", sError, true ) )			return false;

	JsonObj_c tBoundary = tSnip.GetStrItem ( "passage_boundary", "snippet_boundary", sError );
	if ( tBoundary )
		tOpt.m_ePassageSPZ = GetPassageBoundary ( tBoundary.StrVal() );
	else if ( !sError.IsEmpty() )
		return false;

	return true;
}


static bool ParseSnippet ( const JsonObj_c & tSnip, CSphQuery & tQuery, CSphString & sError )
{
	CSphString sQuery;
	SnippetQuerySettings_t tSettings;
	tSettings.m_bJsonQuery = true;
	tSettings.m_bPackFields = true;

	if ( !ParseSnippetFields ( tSnip, tSettings, sError ) )
		return false;

	// elastic-style options
	if ( !ParseSnippetOptsElastic ( tSnip, sQuery, tSettings, sError ) )
		return false;
	
	// sphinx-style options
	if ( !ParseSnippetOptsSphinx ( tSnip, tSettings, sError ) )
		return false;

	FormatSnippetOpts ( sQuery, tSettings, tQuery );
	return true;
}

//////////////////////////////////////////////////////////////////////////
// Sort
struct SortField_t : public GeoDistInfo_c
{
	CSphString m_sName;
	CSphString m_sMode;
	bool m_bAsc {true};
};


// the column the sorter gets for a field of the request
static CSphString GetSortColumn ( const SortField_t & tItem )
{
	if ( tItem.IsGeoDist() || !tItem.m_sMode.IsEmpty() )
	{
		CSphString sName;
		sName.SetSprintf ( "%s%s", g_szOrder, tItem.m_sName.cstr() );
		return sName;
	}

	if ( tItem.m_sName=="_score" )
		return "@weight";
	if ( tItem.m_sName=="_count" )
		return "count(*)";
	return tItem.m_sName;
}


static void FormatSortBy ( const CSphVector<SortField_t> & dSort, JsonQuery_c & tQuery, bool & bGotWeight )
{
	StringBuilder_c sSortBuf;
	Comma_c sComma ({", ",2});

	for ( const SortField_t &tItem : dSort )
	{
		const char * sSort = ( tItem.m_bAsc ? " asc" : " desc" );
		if ( tItem.IsGeoDist() )
		{
			// ORDER BY statement
			sSortBuf << sComma << g_szOrder << tItem.m_sName << sSort;

			// query item
			CSphQueryItem & tQueryItem = tQuery.m_dItems.Add();
			tQueryItem.m_sExpr = tItem.BuildExprString();
			tQueryItem.m_sAlias.SetSprintf ( "%s%s", g_szOrder, tItem.m_sName.cstr() );

			// select list
			StringBuilder_c sTmp;
			sTmp << tQuery.m_sSelect << ", " << tQueryItem.m_sExpr << " as " << tQueryItem.m_sAlias;
			sTmp.MoveTo ( tQuery.m_sSelect );
		} else if ( tItem.m_sMode.IsEmpty() )
		{
			// sort by attribute or weight
			sSortBuf << sComma << GetSortColumn ( tItem ) << sSort;
			bGotWeight |= ( tItem.m_sName=="_score" );
		} else
		{
			// sort by MVA
			// ORDER BY statement
			sSortBuf << sComma << g_szOrder << tItem.m_sName << sSort;

			// query item
			StringBuilder_c sTmp;
			sTmp << ( tItem.m_sMode=="min" ? "least" : "greatest" ) << "(" << tItem.m_sName << ")";
			CSphQueryItem & tQueryItem = tQuery.m_dItems.Add();
			sTmp.MoveTo (tQueryItem.m_sExpr);
			tQueryItem.m_sAlias.SetSprintf ( "%s%s", g_szOrder, tItem.m_sName.cstr() );

			// select list
			sTmp << tQuery.m_sSelect << ", " << tQueryItem.m_sExpr << " as " << tQueryItem.m_sAlias;
			sTmp.MoveTo ( tQuery.m_sSelect );
		}

		tQuery.m_dSortFields.Add ( tItem.m_sName );
	}

	if ( !dSort.GetLength() )
	{
		sSortBuf += "@weight desc";
		bGotWeight = true;
	}

	tQuery.m_eSort = SPH_SORT_EXTENDED;
	sSortBuf.MoveTo ( tQuery.m_sSortBy );
}

static bool ParseSortObj ( const JsonObj_c & tSortItem, CSphVector<SortField_t> & dSort, CSphString & sError, CSphString & sWarning )
{
	bool bSortString = tSortItem.IsStr();
	bool bSortObj = tSortItem.IsObj();

	CSphString sSortName = tSortItem.Name();
	if ( ( !bSortString && !bSortObj ) || !tSortItem.Name() || ( bSortString && !tSortItem.SzVal() ) )
	{
		sError.SetSprintf ( R"("sort" property 0("%s") should be %s)", sSortName.scstr(), ( bSortObj ? "a string" : "an object" ) );
		return false;
	}

	// [ { "attr_name" : "sort_mode" } ]
	if ( bSortString )
	{
		CSphString sOrder = tSortItem.StrVal();
		if ( sOrder!="asc" && sOrder!="desc" )
		{
			sError.SetSprintf ( R"("sort" property "%s" order is invalid %s)", sSortName.scstr(), sOrder.cstr() );
			return false;
		}

		SortField_t & tAscItem = dSort.Add();
		tAscItem.m_sName = sSortName;
		tAscItem.m_bAsc = ( sOrder=="asc" );
		return true;
	}

	// [ { "attr_name" : { "order" : "sort_mode" } } ]
	SortField_t & tSortField = dSort.Add();
	tSortField.m_sName = sSortName;

	JsonObj_c tAttrItems = tSortItem.GetItem("order");
	if ( tAttrItems )
	{
		if ( !tAttrItems.IsStr() )
		{
			sError.SetSprintf ( R"("sort" property "%s" order is invalid)", tAttrItems.Name() );
			return false;
		}

		CSphString sOrder = tAttrItems.StrVal();
		tSortField.m_bAsc = ( sOrder=="asc" );
	}

	JsonObj_c tMode = tSortItem.GetItem("mode");
	if ( tMode )
	{
		if ( tAttrItems && !tMode.IsStr() )
		{
			sError.SetSprintf ( R"("mode" property "%s" order is invalid)", tAttrItems.Name() );
			return false;
		}

		CSphString sMode = tMode.StrVal();
		if ( sMode!="min" && sMode!="max" )
		{
			sError.SetSprintf ( R"("mode" supported are "min" and "max", got "%s", not supported)", sMode.cstr() );
			return false;
		}

		tSortField.m_sMode = sMode;
	}

	// geodist
	if ( tSortField.m_sName=="_geo_distance" )
	{
		if ( tMode )
		{
			sError = R"("mode" property not supported with "_geo_distance")";
			return false;
		}

		if ( tSortItem.HasItem("unit") )
		{
			sError = R"("unit" property not supported with "_geo_distance")";
			return false;
		}

		if ( !tSortField.Parse ( tSortItem, false, sError, sWarning ) )
			return false;
	}

	// FXIME!!! "unmapped_type" should be replaced with expression EXIST
	// unsupported options
	const char * dUnsupported[] = { "missing", "nested_path", "nested_filter"};
	for ( auto szOption : dUnsupported )
	{
		if ( tSortItem.HasItem(szOption) )
		{
			sError.SetSprintf ( R"("%s" property not supported)", szOption );
			return false;
		}
	}

	return true;
}


static bool ParseSortFields ( const JsonObj_c & tSort, CSphVector<SortField_t> & dSort, CSphString & sError, CSphString & sWarning )
{
	// unsupported options
	if ( tSort.HasItem("_script") )
	{
		sError = "\"_script\" property not supported";
		return false;
	}

	dSort.Reserve ( tSort.Size() );

	if ( tSort.IsObj() )
	{
		if ( !tSort.Size() )
		{
			sError = R"("sort" property value is an empty object)";
			return false;
		}

		if ( !ParseSortObj ( tSort[0], dSort, sError, sWarning ) )
			return false;
	} else
	{
		for ( const auto & tItem : tSort )
		{
			CSphString sName = tItem.Name();

			bool bString = tItem.IsStr();
			bool bObj = tItem.IsObj();
			if ( !bString && !bObj )
			{
				sError.SetSprintf ( R"("sort" property "%s" should be a string or an object)", sName.scstr() );
				return false;
			}

			if ( bObj && tItem.Size()!=1 )
			{
				sError.SetSprintf ( R"("sort" property "%s" should be an object)", sName.scstr() );
				return false;
			}

			// [ "attr_name" ]
			if ( bString )
			{
				SortField_t & tSortField = dSort.Add();
				tSortField.m_sName = tItem.StrVal();
				// order defaults to desc when sorting on the _score, and defaults to asc when sorting on anything else
				tSortField.m_bAsc = ( tSortField.m_sName!="_score" );
				// _random name should be on pair with _score \ _geo_distance
				if ( tSortField.m_sName=="_random" )
					tSortField.m_sName = "@random";
				continue;
			}

			JsonObj_c tSortItem = tItem[0];
			if ( !tSortItem )
			{
				sError = R"(invalid "sort" property item)";
				return false;
			}

			if ( !ParseSortObj ( tSortItem, dSort, sError, sWarning ) )
				return false;
		}
	}

	return true;
}


static bool ParseSort ( const JsonObj_c & tSort, JsonQuery_c & tQuery, bool & bGotWeight, CSphString & sError, CSphString & sWarning )
{
	bGotWeight = false;

	CSphVector<SortField_t> dSort;
	if ( !ParseSortFields ( tSort, dSort, sError, sWarning ) )
		return false;

	FormatSortBy ( dSort, tQuery, bGotWeight );

	return true;
}


//////////////////////////////////////////////////////////////////////////
// _source / select list

static bool ParseStringArray ( const JsonObj_c & tArray, const char * szProp, StrVec_t & dItems, CSphString & sError )
{
	for ( const auto & tItem : tArray )
	{
		if ( !tItem.IsStr() )
		{
			sError.SetSprintf ( R"("%s" property should be a string)", szProp );
			return false;
		}

		dItems.Add ( tItem.StrVal() );
	}

	return true;
}

static bool ParseSelect ( const JsonObj_c & tSelect, CSphQuery & tQuery, CSphString & sError )
{
	bool bString = tSelect.IsStr();
	bool bArray = tSelect.IsArray();
	bool bObj = tSelect.IsObj();

	if ( !bString && !bArray && !bObj )
	{
		sError = R"("_source" property should be a string or an array or an object)";
		return false;
	}

	if ( bString )
	{
		tQuery.m_dIncludeItems.Add ( tSelect.StrVal() );
		if ( tQuery.m_dIncludeItems[0]=="*" || tQuery.m_dIncludeItems[0].IsEmpty() )
			tQuery.m_dIncludeItems.Reset();

		return true;
	}

	if ( bArray )
		return ParseStringArray ( tSelect, R"("_source")", tQuery.m_dIncludeItems, sError );

	assert ( bObj );

	// includes part of _source object
	JsonObj_c tInclude = tSelect.GetArrayItem ( "includes", sError, true );
	if ( tInclude )
	{
		if ( !ParseStringArray ( tInclude, R"("_source" "includes")", tQuery.m_dIncludeItems, sError ) )
			return false;

		if ( tQuery.m_dIncludeItems.GetLength()==1 && tQuery.m_dIncludeItems[0]=="*" )
			tQuery.m_dIncludeItems.Reset();
	} else if ( !sError.IsEmpty() )
		return false;

	// excludes part of _source object
	JsonObj_c tExclude = tSelect.GetArrayItem ( "excludes", sError, true );
	if ( tExclude )
	{
		if ( !ParseStringArray ( tExclude, R"("_source" "excludes")", tQuery.m_dExcludeItems, sError ) )
			return false;
	} else if ( !sError.IsEmpty() )
		return false;

	return true;
}

//////////////////////////////////////////////////////////////////////////
// script_fields / expressions

static bool ParseScriptFields ( const JsonObj_c & tExpr, CSphQuery & tQuery, CSphString & sError )
{
	if ( !tExpr )
		return true;

	if ( !tExpr.IsObj() )
	{
		sError = R"("script_fields" property should be an object)";
		return false;
	}

	StringBuilder_c sSelect;
	sSelect << tQuery.m_sSelect;

	for ( const auto & tAlias : tExpr )
	{
		if ( !tAlias.IsObj() )
		{
			sError = R"("script_fields" properties should be objects)";
			return false;
		}

		if ( CSphString ( tAlias.Name() ).IsEmpty() )
		{
			sError = R"("script_fields" empty property name)";
			return false;
		}

		JsonObj_c tAliasScript = tAlias.GetItem("script");
		if ( !tAliasScript )
		{
			sError = R"("script_fields" property should have "script" object)";
			return false;
		}

		CSphString sExpr;
		if ( !tAliasScript.FetchStrItem ( sExpr, "inline", sError ) )
			return false;

		const char * dUnsupported[] = { "lang", "params", "stored", "file" };
		for ( auto szOption : dUnsupported )
			if ( tAliasScript.HasItem(szOption) )
			{
				sError.SetSprintf ( R"("%s" property not supported in "script_fields")", szOption );
				return false;
			}

		// add to query
		CSphQueryItem & tQueryItem = tQuery.m_dItems.Add();
		tQueryItem.m_sExpr = sExpr;
		tQueryItem.m_sAlias = tAlias.Name();

		// add to select list
		sSelect.Appendf ( ", %s as %s", tQueryItem.m_sExpr.cstr(), tQueryItem.m_sAlias.cstr() );
	}

	sSelect.MoveTo ( tQuery.m_sSelect );
	return true;
}


static bool ParseExpressions ( const JsonObj_c & tExpr, CSphQuery & tQuery, CSphString & sError )
{
	if ( !tExpr )
		return true;

	if ( !tExpr.IsObj() )
	{
		sError = R"("expressions" property should be an object)";
		return false;
	}

	StringBuilder_c sSelect;
	sSelect << tQuery.m_sSelect;

	for ( const auto & tAlias : tExpr )
	{
		if ( !tAlias.IsStr() )
		{
			sError = R"("expressions" properties should be strings)";
			return false;
		}

		if ( CSphString ( tAlias.Name() ).IsEmpty() )
		{
			sError = R"("expressions" empty property name)";
			return false;
		}

		// add to query
		CSphQueryItem & tQueryItem = tQuery.m_dItems.Add();
		tQueryItem.m_sExpr = tAlias.StrVal();
		tQueryItem.m_sAlias = tAlias.Name();

		// add to select list
		sSelect.Appendf ( ", %s as %s", tQueryItem.m_sExpr.cstr(), tQueryItem.m_sAlias.cstr() );
	}

	sSelect.MoveTo ( tQuery.m_sSelect );
	return true;
}

//////////////////////////////////////////////////////////////////////////
// docvalue_fields

bool ParseDocFields ( const JsonObj_c & tDocFields, JsonQuery_c & tQuery, CSphString & sError )
{
	if ( !tDocFields || !tDocFields.IsArray() )
	{
		sError = R"("docvalue_fields" property should be an array or an object")";
		return false;
	}

	for ( const auto & tItem : tDocFields )
	{
		if ( !tItem.IsObj() )
		{
			sError = R"("docvalue_fields" property item should be an object)";
			return false;
		}

		CSphString sFieldName;
		if ( !tItem.FetchStrItem ( sFieldName, "field", sError, false ) )
			return false;
		if ( sFieldName==sphGetUuidDocidName() )
		{
			sError.SetSprintf ( "attribute '%s' is internal", sphGetUuidDocidName() );
			return false;
		}

		if ( tQuery.m_dItems.GetFirst ( [&sFieldName] ( const CSphQueryItem & tVal ) { return ( tVal.m_sExpr=="*" || tVal.m_sExpr==sFieldName ); } )==-1 )
		{
			CSphQueryItem & tDFItem = tQuery.m_dItems.Add();
			tDFItem.m_sExpr = sFieldName;
			tDFItem.m_sAlias = sFieldName;
		}

		// FIXME!!! collect format type
		bool bDateTime = false;
		CSphString sFormat;
		if ( tItem.FetchStrItem ( sFormat, "format", sError, true ) )
			bDateTime = ( sFormat=="date_time" );

		tQuery.m_dDocFields.Add ( { sFieldName, bDateTime } );
	}

	return true;
}

static Aggr_e GetAggrFunc ( const JsonObj_c & tBucket, bool bCheckAggType )
{
	if ( StrEq ( tBucket.Name(), "significant_terms" ) )
		return Aggr_e::SIGNIFICANT;
	if ( StrEq ( tBucket.Name(), "histogram" ) )
		return Aggr_e::HISTOGRAM;
	if ( StrEq ( tBucket.Name(), "date_histogram" ) )
		return Aggr_e::DATE_HISTOGRAM;
	if ( StrEq ( tBucket.Name(), "range") )
		return Aggr_e::RANGE;
	if ( StrEq ( tBucket.Name(), "date_range") )
		return Aggr_e::DATE_RANGE;
	if ( StrEq ( tBucket.Name(), "composite") )
		return Aggr_e::COMPOSITE;
	if ( StrEq ( tBucket.Name(), "min") )
		return Aggr_e::MIN;
	if ( StrEq ( tBucket.Name(), "max") )
		return Aggr_e::MAX;
	if ( StrEq ( tBucket.Name(), "sum") )
		return Aggr_e::SUM;
	if ( StrEq ( tBucket.Name(), "avg") )
		return Aggr_e::AVG;
	if ( StrEq ( tBucket.Name(), "percentiles") )
		return Aggr_e::PERCENTILES;
	if ( StrEq ( tBucket.Name(), "percentile_ranks") )
		return Aggr_e::PERCENTILE_RANKS;
	if ( StrEq ( tBucket.Name(), "median_absolute_deviation") )
		return Aggr_e::MAD;

	if ( bCheckAggType )
		sphWarning ( "unsupported aggregate type '%s'", tBucket.Name() );

	return Aggr_e::NONE;
}

static void SetRangeFrom ( const JsonObj_c & tSrc, bool bForceFloat, RangeSetting_t & tItem )
{
	if ( tSrc.IsDbl() )
		tItem.m_fFrom = tSrc.DblVal();
	else if ( bForceFloat )
		tItem.m_fFrom = tSrc.IntVal();
	else
		tItem.m_iFrom = tSrc.IntVal();
}

static void SetRangeTo ( const JsonObj_c & tSrc, bool bForceFloat, RangeSetting_t & tItem )
{
	if ( tSrc.IsDbl() )
		tItem.m_fTo = tSrc.DblVal();
	else if ( bForceFloat )
		tItem.m_fTo = tSrc.IntVal();
	else
		tItem.m_iTo = tSrc.IntVal();
}

static bool GetKeyed ( const JsonObj_c & tBucket, bool & bKeyed, CSphString & sError )
{
	if ( !tBucket.HasItem ( "keyed" ) )
		return true;

	const auto tKeyed = tBucket.GetBoolItem ( "keyed", sError, false );
	if ( !tKeyed )
		return false;

	bKeyed = tKeyed.BoolVal();
	return true;
}

static bool ParseAggrRange ( const JsonObj_c & tRanges, const CSphString & sCol, AggrRangeSetting_t & dRanges, CSphString & sError );
static bool ParseAggrRange ( const JsonObj_c & tRanges, const CSphString & sCol, AggrDateRangeSetting_t & dRanges, CSphString & sError );
static bool ParseAggrPercentiles ( const JsonObj_c & tBucket, JsonAggr_t & tItem, CSphString & sError );
static bool ParseAggrPercentileRanks ( const JsonObj_c & tBucket, JsonAggr_t & tItem, CSphString & sError );
static bool ParseAggrMad ( const JsonObj_c & tBucket, JsonAggr_t & tItem, CSphString & sError );

static void ApplyDefaultPercentiles ( CSphVector<float> & dPercents )
{
	static const float dDefaults[] = { 1.f, 5.f, 25.f, 50.f, 75.f, 95.f, 99.f };
	dPercents.Resize ( 0 );
	dPercents.Reserve ( (int)( sizeof ( dDefaults ) / sizeof ( dDefaults[0] ) ) );
	for ( float fVal : dDefaults )
		dPercents.Add ( fVal );
}

static bool ParseAggrRange ( const JsonObj_c & tBucket, JsonAggr_t & tItem, bool bDate, CSphString & sError )
{
	JsonObj_c tRanges = tBucket.GetItem( "ranges" );
	if ( !tRanges || !tRanges.IsArray() )
	{
		if ( !tRanges )
			sError.SetSprintf ( "\"%s\" missed \"ranges\" property", tItem.m_sCol.cstr() );
		else
			sError.SetSprintf ( "\"%s\" \"ranges\" should be an array", tItem.m_sCol.cstr() );
		return false;
	}

	int iCount = tRanges.Size();
	if ( !iCount )
	{
		sError.SetSprintf ( "\"%s\" empty \"ranges\" property", tItem.m_sCol.cstr() );
		return false;
	}

	bool bKeyed = false;
	if ( !GetKeyed ( tBucket, bKeyed, sError ) )
		return false;

	if ( !bDate )
	{
		auto & dRanges = tItem.m_tRange;
		dRanges.Resize ( iCount );
		dRanges.m_bKeyed = bKeyed;
		return ParseAggrRange ( tRanges, tItem.m_sCol, dRanges, sError );
	} else
	{
		auto & dRanges = tItem.m_tDateRange;
		dRanges.Resize ( iCount );
		dRanges.m_bKeyed = bKeyed;
		return ParseAggrRange ( tRanges, tItem.m_sCol, dRanges, sError );
	}
}


bool ParseAggrRange ( const JsonObj_c & tRanges, const CSphString & sCol, AggrRangeSetting_t & dRanges, CSphString & sError )
{
	int iFloatStart = -1;
	for ( int i=0; i<dRanges.GetLength(); i++ )
	{
		const auto tRangeItem = tRanges[i];
		const auto tFrom = tRangeItem.GetItem ( "from" );
		const auto tTo = tRangeItem.GetItem ( "to" );
		const bool bHasFrom = tFrom;
		const bool bHasTo = tTo;

		if ( !bHasFrom && i!=0 )
		{
			sError.SetSprintf ( "\"%s\" ranges[%d] \"from\" empty", sCol.cstr(), i );
			return false;
		}
		if ( !bHasTo && i!=dRanges.GetLength()-1 )
		{
			sError.SetSprintf ( "\"%s\" ranges[%d] \"to\" empty", sCol.cstr(), i );
			return false;
		}

		if ( ( bHasFrom && tFrom.IsDbl() ) || ( bHasTo && tTo.IsDbl() ) )
		{
			dRanges.m_bFloat = true;
			if ( iFloatStart!=-1 )
				iFloatStart = i;
		}
		if ( bHasFrom )
			SetRangeFrom ( tFrom, ( iFloatStart!=-1 ), dRanges[i] );
		else
			dRanges.m_bOpenLeft = true;

		if ( bHasTo )
			SetRangeTo ( tTo, ( iFloatStart!=-1 ), dRanges[i] );
		else
			dRanges.m_bOpenRight = true;
	}

	// convert int to float values for head of array values
	if ( iFloatStart>0 )
	{
		for ( int i=iFloatStart; i<dRanges.GetLength(); i++ )
		{
			dRanges[i].m_fFrom = dRanges[i].m_iFrom;
			dRanges[i].m_fTo = dRanges[i].m_iTo;
		}
	}
	if ( dRanges.m_bOpenLeft )
	{
		if ( dRanges.m_bFloat )
			dRanges[0].m_fFrom = -FLT_MAX;
		else
			dRanges[0].m_iFrom = -LLONG_MAX;
	}
	if ( dRanges.m_bOpenRight )
	{
		if ( dRanges.m_bFloat )
			dRanges.Last().m_fTo = FLT_MAX;
		else
			dRanges.Last().m_iTo = LLONG_MAX;
	}

 	return true;
}

bool ParseAggrRange ( const JsonObj_c & tRanges, const CSphString & sCol, AggrDateRangeSetting_t & dRanges, CSphString & sError )
{
	for ( int i=0; i<dRanges.GetLength(); i++ )
	{
		const auto tRangeItem = tRanges[i];
		const auto tFrom = tRangeItem.GetItem ( "from" );
		const auto tTo = tRangeItem.GetItem ( "to" );
		const bool bHasFrom = tFrom;
		const bool bHasTo = tTo;

		if ( !bHasFrom && i!=0 )
		{
			sError.SetSprintf ( "\"%s\" ranges[%d] \"from\" empty", sCol.cstr(), i );
			return false;
		}
		if ( !bHasTo && i!=dRanges.GetLength()-1 )
		{
			sError.SetSprintf ( "\"%s\" ranges[%d] \"to\" empty", sCol.cstr(), i );
			return false;
		}

		if ( bHasFrom )
			dRanges[i].m_sFrom = tFrom.StrVal();

		if ( bHasTo )
			dRanges[i].m_sTo = tTo.StrVal();
	}

 	return true;
}

// bucket keys are 32-bit numbers
static bool IsBucketKeyRange ( double fValue )
{
	return fabs ( fValue )<=INT_MAX;
}

static bool ParseAggrHistogram ( const JsonObj_c & tBucket, JsonAggr_t & tItem, CSphString & sError )
{
	AggrHistSetting_t & tHist = tItem.m_tHist;

	JsonObj_c tInterval = tBucket.GetItem ( "interval" );
	if ( tInterval.Empty() )
	{
		sError.SetSprintf ( "\"%s\" interval missed", tItem.m_sCol.cstr() );
		return false;
	}
	if ( !tInterval.IsNum() )
	{
		sError.SetSprintf ( "\"%s\" interval should be numeric", tItem.m_sCol.cstr() );
		return false;
	}
	// a tiny number becomes 0 as a float
	const double fInterval = tInterval.DblVal();
	if ( !( (float)fInterval>0.0f ) )
	{
		sError.SetSprintf ( "\"%s\" interval should be above 0", tItem.m_sCol.cstr() );
		return false;
	}
	if ( tInterval.IsInt() )
		tHist.m_tInterval = tInterval.IntVal();
	else
		tHist.m_tInterval = tInterval.FltVal();

	JsonObj_c tOffset = tBucket.GetItem ( "offset" );
	if ( !tOffset.Empty() )
	{
		if ( !tOffset.IsNum() )
		{
			sError.SetSprintf ( "\"%s\" offset should be numeric", tItem.m_sCol.cstr() );
			return false;
		}
		if ( !IsBucketKeyRange ( tOffset.DblVal() ) )
		{
			sError.SetSprintf ( "\"%s\" offset is out of range", tItem.m_sCol.cstr() );
			return false;
		}
		if ( tOffset.IsInt() )
			tHist.m_tOffset = tOffset.IntVal();
		else
			tHist.m_tOffset = tOffset.FltVal();

	} else
	{
			tHist.m_tOffset = INT64_C ( 0 );
	}

	if ( !GetKeyed ( tBucket, tHist.m_bKeyed, sError ) )
		return false;

	JsonObj_c tMinCount = tBucket.GetItem ( "min_doc_count" );
	tItem.m_bFillEmpty = !tMinCount.Empty() && tMinCount.IsInt() && !tMinCount.IntVal();

	JsonObj_c tBounds = tBucket.GetItem ( "extended_bounds" );
	if ( !tBounds.Empty() )
	{
		JsonObj_c tMin = tBounds.IsObj() ? tBounds.GetItem ( "min" ) : JsonNull;
		JsonObj_c tMax = tBounds.IsObj() ? tBounds.GetItem ( "max" ) : JsonNull;
		if ( tMin.Empty() || !tMin.IsNum() || tMax.Empty() || !tMax.IsNum() || !IsBucketKeyRange ( tMin.DblVal() ) || !IsBucketKeyRange ( tMax.DblVal() ) )
		{
			sError.SetSprintf ( "\"%s\" extended_bounds should have numeric \"min\" and \"max\" below 2^31", tItem.m_sCol.cstr() );
			return false;
		}
		tItem.m_tExtendedBounds = { tMin.DblVal(), tMax.DblVal() };
	}

	FixFloat ( tHist );

 	return true;
}

static bool ParseAggrDateHistogram ( const JsonObj_c & tBucket, JsonAggr_t & tItem, CSphString & sError )
{
	AggrDateHistSetting_t & tHist = tItem.m_tDateHist;

	JsonObj_c tCalendar = tBucket.GetItem ( "calendar_interval" );
	JsonObj_c tFixed = tBucket.GetItem ( "fixed_interval" );

	if ( tCalendar.Empty() && tFixed.Empty() )
	{
		sError.SetSprintf ( "\"%s\" calendar_interval or fixed_interval missed", tItem.m_sCol.cstr() );
		return false;
	}
	if ( !tCalendar.Empty() && !tFixed.Empty() )
	{
		sError.SetSprintf ( "\"%s\" both calendar_interval and fixed_interval supplied", tItem.m_sCol.cstr() );
		return false;
	}

	tHist.m_bFixed = !tFixed.Empty();
	const JsonObj_c & tInterval = ( tHist.m_bFixed ? tFixed : tCalendar );

	if ( !tInterval.IsStr() )
	{
		sError.SetSprintf ( "\"%s\" calendar_interval should be string", tItem.m_sCol.cstr() );
		return false;
	}
	tHist.m_sInterval = tInterval.StrVal();

	// only a missing number of units is checked here, other faults are reported by the expression
	const auto [eUnit, iUnits] = ParseDateInterval ( tHist.m_sInterval, tHist.m_bFixed, sError );
	if ( !iUnits )
	{
		if ( eUnit!=DateUnit_e::total_units )
			sError.SetSprintf ( "\"%s\" interval should be above 0", tItem.m_sCol.cstr() );
		return false;
	}
	sError = "";

	JsonObj_c tTimeZone = tBucket.GetItem ( "time_zone" );
	// a fixed day, hour or minute is that calendar unit, which can follow a time zone
	if ( tHist.m_bFixed && !tTimeZone.Empty() && ( tHist.m_sInterval=="1d" || tHist.m_sInterval=="1h" || tHist.m_sInterval=="1m" ) )
		tHist.m_bFixed = false;

	JsonObj_c tOffset = tBucket.GetItem ( "offset" );
	if ( tHist.m_bFixed && ( !tTimeZone.Empty() || !tOffset.Empty() ) )
	{
		sError.SetSprintf ( "\"%s\" time_zone and offset are only supported with calendar_interval", tItem.m_sCol.cstr() );
		return false;
	}

	if ( !tTimeZone.Empty() )
	{
		if ( !tTimeZone.IsStr() )
		{
			sError.SetSprintf ( "\"%s\" time_zone should be string", tItem.m_sCol.cstr() );
			return false;
		}

		tHist.m_sTimeZone = tTimeZone.StrVal();
		cctz::time_zone tTZ;
		if ( !LoadAggrDateHistogramTimeZone ( tHist.m_sTimeZone, tTZ, sError ) )
			return false;
	}

	if ( !tOffset.Empty() )
	{
		if ( tOffset.IsInt() )
			tHist.m_sOffset.SetSprintf ( INT64_FMT "s", tOffset.IntVal() );
		else if ( tOffset.IsStr() )
			tHist.m_sOffset = tOffset.StrVal();
		else
		{
			sError.SetSprintf ( "\"%s\" offset should be string or integer", tItem.m_sCol.cstr() );
			return false;
		}

		if ( !ParseAggrDateHistogramOffset ( tHist.m_sOffset, tHist.m_iOffsetSeconds, sError ) )
			return false;
	}

	if ( !GetKeyed ( tBucket, tHist.m_bKeyed, sError ) )
		return false;

 	return true;
}

static bool ParseAggrComposite ( const JsonObj_c & tBucket, JsonAggr_t & tAggr, CSphString & sError )
{
	JsonObj_c tComposite = tBucket.GetObjItem ( "composite", sError, false );
	if ( !tComposite )
		return false;
	JsonObj_c tSource = tComposite.GetArrayItem ( "sources", sError, false );
	if ( !tSource )
		return false;

	if ( !tSource.IsArray() )
	{
		sError = R"("sources" property item should be an array)";
		return false;
	}

	SmallStringHash_T<AggrComposite_t> hColumns;
	for ( const auto & tArrayItem : tSource )
	{
		if ( !tArrayItem.IsObj() )
		{
			sError = R"("sources" items should be an object)";
			return false;
		}
		JsonObj_c tItem = tArrayItem.begin();
		JsonObj_c tTerms = tItem.GetObjItem ( "terms", sError, false );
		if ( !tTerms )
			return false;

		AggrComposite_t tCol;
		if ( !tTerms.FetchStrItem ( tCol.m_sColumn, "field", sError, false ) )
			return false;

		// the columns are joined into one list
		if ( strchr ( tCol.m_sColumn.scstr(), ',' ) )
		{
			sError.SetSprintf ( R"("composite" source field "%s" is not a column name)", tCol.m_sColumn.cstr() );
			return false;
		}

		tCol.m_sAlias = tItem.Name();
		if ( !hColumns.Add ( tCol, tItem.Name() ) )
		{
			sError.SetSprintf ( R"("composite" has multiple "%s" aggregates)", tItem.Name() );
			return false;
		}
	}
	if ( hColumns.IsEmpty() )
	{
		sError = R"(empty "composite" aggregate)";
		return false;
	}

	JsonObj_c tAfter = tComposite.GetObjItem ( "after", sError, false );
	if ( tAfter && tAfter.Size() )
	{
		JsonObj_c tJsonQuery ( R"( {"query":{"bool":{"must":[] }}} )" );
		JsonObj_c tFilters = tJsonQuery.GetItem ( "query" ).GetItem ( "bool" ).GetItem ( "must" );

		for ( const auto & tItem : tAfter )
		{
			AggrComposite_t * pCol = hColumns ( tItem.Name() );
			if ( !pCol )
			{
				sError.SetSprintf ( R"("after" missed "%s" aggregate)", tItem.Name() );
				return false;
			}

			JsonObj_c tFilterVal = tItem.Clone();
			JsonObj_c tEqItem ( R"( {"equals":{} } )") ;
			tEqItem.begin().AddItem ( pCol->m_sColumn.cstr(), tFilterVal );
			tFilters.AddItem ( tEqItem );
		}

		CSphQuery tTmpQuery;
		if ( !ParseJsonQueryFilters ( tJsonQuery.GetItem( "query" ), tTmpQuery, sError, sError ) )
			return false;
		if ( !sError.IsEmpty() )
			return false;

		assert ( tTmpQuery.m_dFilterTree.IsEmpty() );
		tAggr.m_dCompositeAfterKey = std::move ( tTmpQuery.m_dFilters );
	}
	tAggr.m_iSize = DEFAULT_MAX_MATCHES;
	if ( !tComposite.FetchIntItem ( tAggr.m_iSize, "size", sError, true ) )
		return false;

	StringBuilder_c sColName ( "," );
	tAggr.m_dComposite.Reserve ( hColumns.GetLength() );
	for ( const auto & tCol : hColumns )
	{
		sColName += tCol.second.m_sColumn.cstr();
		tAggr.m_dComposite.Add ( tCol.second );
	}
	tAggr.m_sCol = sColName.cstr();

	return true;
}

static bool ParseTdigestCompression ( const JsonObj_c & tBucket, float & fCompression, CSphString & sError )
{
	JsonObj_c tTdigest = tBucket.GetItem ( "tdigest" );
	if ( !tTdigest )
		return true;

	if ( !tTdigest.IsObj() )
	{
		sError.SetSprintf ( "\"%s\" \"tdigest\" property should be an object", tBucket.Name() );
		return false;
	}

	JsonObj_c tCompression = tTdigest.GetItem ( "compression" );
	if ( !tCompression )
		return true;

	if ( !tCompression.IsNum() )
	{
		sError.SetSprintf ( "\"%s\" tdigest \"compression\" should be numeric", tBucket.Name() );
		return false;
	}

	double fValue = tCompression.DblVal();
	if ( fValue<=0.0 )
	{
		sError.SetSprintf ( "\"%s\" tdigest \"compression\" should be positive", tBucket.Name() );
		return false;
	}

	fCompression = (float)fValue;
	return true;
}

static bool ParseAggrPercentiles ( const JsonObj_c & tBucket, JsonAggr_t & tItem, CSphString & sError )
{
	JsonObj_c tValues = tBucket.GetItem ( "values" );
	auto & dPercents = tItem.m_tPercentiles.m_dPercents;
	if ( !tValues )
	{
		ApplyDefaultPercentiles ( dPercents );
	} else
	{
		if ( !tValues.IsArray() )
		{
			sError.SetSprintf ( "\"%s\" \"values\" should be an array", tItem.m_sBucketName.cstr() );
			return false;
		}

		int iCount = tValues.Size();
		if ( !iCount )
		{
			sError.SetSprintf ( "\"%s\" empty \"values\" property", tItem.m_sBucketName.cstr() );
			return false;
		}

		dPercents.Resize ( 0 );
		dPercents.Reserve ( iCount );

		for ( const auto & tVal : tValues )
		{
			if ( !tVal.IsNum() )
			{
				sError.SetSprintf ( "\"%s\" \"values\" entries should be numeric", tItem.m_sBucketName.cstr() );
				return false;
			}

			double fPercent = tVal.DblVal();
			if ( fPercent<0.0 || fPercent>100.0 )
			{
				sError.SetSprintf ( "\"%s\" percentile values should be within [0,100]", tItem.m_sBucketName.cstr() );
				return false;
			}

			dPercents.Add ( (float)fPercent );
		}
	}

	bool bKeyed = false;
	if ( !GetKeyed ( tBucket, bKeyed, sError ) )
		return false;
	tItem.m_tPercentiles.m_bKeyed = bKeyed;

	float fCompression = tItem.m_tPercentiles.m_fCompression;
	if ( !ParseTdigestCompression ( tBucket, fCompression, sError ) )
		return false;
	tItem.m_tPercentiles.m_fCompression = fCompression;
	tItem.m_iSize = Max ( tItem.m_iSize, 1 );

	return true;
}

static bool ParseAggrPercentileRanks ( const JsonObj_c & tBucket, JsonAggr_t & tItem, CSphString & sError )
{
	JsonObj_c tValues = tBucket.GetItem ( "values" );
	if ( !tValues || !tValues.IsArray() )
	{
		sError.SetSprintf ( "\"%s\" missed \"values\" property", tItem.m_sBucketName.cstr() );
		return false;
	}

	int iCount = tValues.Size();
	if ( !iCount )
	{
		sError.SetSprintf ( "\"%s\" empty \"values\" property", tItem.m_sBucketName.cstr() );
		return false;
	}

	auto & dValues = tItem.m_tPercentileRanks.m_dValues;
	dValues.Resize ( 0 );
	dValues.Reserve ( iCount );

	for ( const auto & tVal : tValues )
	{
		if ( !tVal.IsNum() )
		{
			sError.SetSprintf ( "\"%s\" \"values\" entries should be numeric", tItem.m_sBucketName.cstr() );
			return false;
		}

		dValues.Add ( tVal.DblVal() );
	}

	bool bKeyed = false;
	if ( !GetKeyed ( tBucket, bKeyed, sError ) )
		return false;
	tItem.m_tPercentileRanks.m_bKeyed = bKeyed;

	float fCompression = tItem.m_tPercentileRanks.m_fCompression;
	if ( !ParseTdigestCompression ( tBucket, fCompression, sError ) )
		return false;
	tItem.m_tPercentileRanks.m_fCompression = fCompression;
	tItem.m_iSize = Max ( tItem.m_iSize, 1 );

	return true;
}

static bool ParseAggrMad ( const JsonObj_c & tBucket, JsonAggr_t & tItem, CSphString & sError )
{
	if ( tBucket.HasItem ( "values" ) )
	{
		sError.SetSprintf ( "\"%s\" unexpected \"values\" property", tItem.m_sBucketName.cstr() );
		return false;
	}

	float fCompression = tItem.m_tMad.m_fCompression;
	if ( !ParseTdigestCompression ( tBucket, fCompression, sError ) )
		return false;
	tItem.m_tMad.m_fCompression = fCompression;
	tItem.m_iSize = Max ( tItem.m_iSize, 1 );

	return true;
}
static bool ParseAggsNode ( const JsonObj_c & tBucket, const JsonObj_c & tJsonItem, bool bRoot, JsonAggr_t & tItem, CSphString & sError )
{
	if ( !tBucket.IsObj() )
	{
		sError.SetSprintf ( R"("aggs" bucket '%s' should be an object)", tItem.m_sBucketName.cstr() );
		return false;
	}

	if ( !StrEq ( tBucket.Name(), "composite" ) && !tBucket.FetchStrItem ( tItem.m_sCol, "field", sError, false ) )
		return false;

	if ( !tBucket.FetchIntItem ( tItem.m_iSize, "size", sError, true ) )
		return false;

	int iShardSize = 0;
	if ( !tBucket.FetchIntItem ( iShardSize, "shard_size", sError, true ) )
		return false;
	tItem.m_iSize = Max ( tItem.m_iSize, iShardSize ); // FIXME!!! use (size * 1.5 + 10) for shard size
	tItem.m_eAggrFunc = GetAggrFunc ( tBucket, !bRoot );
	switch ( tItem.m_eAggrFunc )
	{
	case Aggr_e::DATE_HISTOGRAM:
		if ( !ParseAggrDateHistogram ( tBucket, tItem, sError ) )
			return false;
		tItem.m_iSize = Max ( tItem.m_iSize, 1000 ); // set max_matches to min\max / interval
	break;

	case Aggr_e::HISTOGRAM:
		if ( !ParseAggrHistogram ( tBucket, tItem, sError ) )
			return false;
		tItem.m_iSize = Max ( tItem.m_iSize, 1000 ); // set max_matches to min\max / interval
	break;

	case Aggr_e::RANGE:
		if ( !ParseAggrRange ( tBucket, tItem, false, sError ) )
			return false;
		tItem.m_iSize = Max ( tItem.m_iSize, tItem.m_tRange.GetLength() + 1 ); // set max_matches to buckets count + _all bucket
		break;

	case Aggr_e::DATE_RANGE:
		if ( !ParseAggrRange ( tBucket, tItem, true, sError ) )
			return false;
		tItem.m_iSize = Max ( tItem.m_iSize, tItem.m_tDateRange.GetLength() + 1 ); // set max_matches to buckets count + _all bucket
		break;
	case Aggr_e::COMPOSITE:
		if ( !ParseAggrComposite ( tJsonItem, tItem, sError ) )
			return false;
		break;
	case Aggr_e::MIN:
	case Aggr_e::MAX:
	case Aggr_e::SUM:
	case Aggr_e::AVG:
		tItem.m_iSize = 1;
		break;
	case Aggr_e::PERCENTILES:
		if ( !ParseAggrPercentiles ( tBucket, tItem, sError ) )
			return false;
		break;
	case Aggr_e::PERCENTILE_RANKS:
		if ( !ParseAggrPercentileRanks ( tBucket, tItem, sError ) )
			return false;
		break;
	case Aggr_e::MAD:
		if ( !ParseAggrMad ( tBucket, tItem, sError ) )
			return false;
		tItem.m_iSize = 1;
		break;
			
	default: break;
	}

	return true;
}

static bool ParseFacetFilterMode ( const JsonObj_c & tValue, FacetFilterMode_e & eMode, CSphString & sError, const char * sName )
{
	if ( !tValue.IsStr() )
	{
		sError.SetSprintf ( R"("%s" property should be a string)", sName );
		return false;
	}

	CSphString sMode = tValue.StrVal();
	sMode.ToLower();
	if ( sMode=="strict" )
		eMode = FacetFilterMode_e::Strict;
	else if ( sMode=="auto" )
		eMode = FacetFilterMode_e::Auto;
	else if ( sMode=="max" )
		eMode = FacetFilterMode_e::Max;
	else
	{
		sError.SetSprintf ( R"("%s" property should be "strict", "auto", or "max")", sName );
		return false;
	}

	return true;
}

static bool ParseFacetFilterAttrs ( const JsonObj_c & tValue, StrVec_t & dAttrs, CSphString & sError, const char * sName )
{
	if ( !tValue.IsArray() )
	{
		sError.SetSprintf ( R"("%s" property should be an array)", sName );
		return false;
	}

	for ( const auto & tAttr : tValue )
	{
		if ( !tAttr.IsStr() )
		{
			sError.SetSprintf ( R"("%s" items should be strings)", sName );
			return false;
		}
		dAttrs.Add ( tAttr.StrVal() );
	}

	return true;
}

static bool ParseAggsNodeSort ( const JsonObj_c & tJsonItem, bool bOrder, JsonAggr_t & tItem, CSphString & sError )
{
	if ( !( tJsonItem.IsArray() || tJsonItem.IsObj() ) )
	{
		sError.SetSprintf ( "\"%s\" property value should be an array or an object", ( bOrder ? "order" : "sort" ) );
		return false;
	}

	// FIXME!!! reports warnings for geodist sort
	CSphString sWarning;
	CSphVector<SortField_t> dSort;
	if ( !ParseSortFields ( tJsonItem, dSort, sError, sWarning ) )
		return false;

	tItem.m_dOrder.Reset();
	for ( const SortField_t & tField : dSort )
	{
		if ( tField.m_sName.IsEmpty() )
		{
			sError.SetSprintf ( "\"%s\" property has an empty name", ( bOrder ? "order" : "sort" ) );
			return false;
		}
		tItem.m_dOrder.Add ( { GetSortColumn ( tField ), tField.m_bAsc } );
	}

	// an empty list
	if ( tItem.m_dOrder.IsEmpty() )
		tItem.m_dOrder.Add ( { "@weight", false } );

	return true;
}

static bool IsBucketAggr ( Aggr_e eFunc )
{
	return eFunc==Aggr_e::NONE || eFunc==Aggr_e::FILTER || eFunc==Aggr_e::FILTERS || eFunc==Aggr_e::HISTOGRAM || eFunc==Aggr_e::DATE_HISTOGRAM || eFunc==Aggr_e::RANGE || eFunc==Aggr_e::DATE_RANGE;
}

bool IsMetricAggr ( Aggr_e eFunc )
{
	return eFunc==Aggr_e::MIN || eFunc==Aggr_e::MAX || eFunc==Aggr_e::SUM || eFunc==Aggr_e::AVG;
}

static bool CheckNestedAggr ( const JsonAggr_t & tParent, const JsonAggr_t & tNested, CSphString & sError )
{
	if ( !IsBucketAggr ( tParent.m_eAggrFunc ) )
	{
		sError.SetSprintf ( R"(aggregation '%s' cannot contain nested "aggs")", tParent.m_sBucketName.cstr() );
		return false;
	}

	const bool bMetric = IsMetricAggr ( tNested.m_eAggrFunc );
	if ( !bMetric && !IsBucketAggr ( tNested.m_eAggrFunc ) )
	{
		sError.SetSprintf ( R"(aggregation '%s' cannot be nested)", tNested.m_sBucketName.cstr() );
		return false;
	}

	if ( tNested.m_tFacetFilter.m_eClause!=FacetFilterClause_e::None || tNested.m_tFacetFilter.m_bZeroes || facet::HasLocalFilterMode ( tNested.m_tFacetFilter ) )
	{
		sError.SetSprintf ( R"(filter options are not supported in nested aggregation '%s')", tNested.m_sBucketName.cstr() );
		return false;
	}

	return true;
}

// a column name for the key of a "filter" bucket, which is the same for all its documents
static const char * const FILTER_BUCKET_COL = "_filter";

bool ParseJsonFilterQuery ( const CSphString & sQuery, CSphQuery & tQuery, CSphString & sError )
{
	// no fixed buffer, as a cut request would be read as an empty query, which matches all documents
	StringBuilder_c sRequest;
	sRequest << R"({"query":)" << sQuery.cstr() << "}";
	const JsonObj_c tRequest ( sRequest.cstr() );
	if ( !tRequest )
	{
		sError = "unable to parse the query of a \"filter\" aggregation";
		return false;
	}

	CSphString sWarning;
	return ParseJsonQueryFilters ( tRequest.GetItem ( "query" ), tQuery, sError, sWarning );
}

static bool ParseAggrFilter ( const JsonObj_c & tCondition, JsonAggr_t & tItem, CSphString & sError )
{
	if ( !tCondition.IsObj() )
	{
		sError.SetSprintf ( "filter '%s' should be an object", tItem.m_sBucketName.cstr() );
		return false;
	}

	tItem.m_eAggrFunc = Aggr_e::FILTER;
	tItem.m_sCol = FILTER_BUCKET_COL;
	tItem.m_sCondition = tCondition.AsString();

	// a wrong condition is a fault of the request, so it is found while the request is read
	CSphQuery tCheck;
	return ParseJsonFilterQuery ( tItem.m_sCondition, tCheck, sError );
}

static bool ParseAggrFilters ( const JsonObj_c & tFilters, JsonAggr_t & tItem, std::vector<JsonAggr_t> & dBuckets, CSphString & sError )
{
	JsonObj_c tNamed = tFilters.GetObjItem ( "filters", sError, false );
	if ( !tNamed )
		return false;

	for ( const auto & tCondition : tNamed )
	{
		JsonAggr_t tBucket;
		tBucket.m_sBucketName = tCondition.Name();
		if ( !ParseAggrFilter ( tCondition, tBucket, sError ) )
			return false;
		dBuckets.push_back ( tBucket );
	}

	tItem.m_eAggrFunc = Aggr_e::FILTERS;
	tItem.m_sCol = FILTER_BUCKET_COL;
	return true;
}

// every aggregation is at least one query, and "filters" repeats the ones below it for every bucket
static constexpr int MAX_AGGR_QUERIES = 1024;

static int64_t CountAggrs ( const std::vector<JsonAggr_t> & dAggrs )
{
	int64_t iCount = 0;
	for ( const JsonAggr_t & tAggr : dAggrs )
		iCount += 1 + CountAggrs ( tAggr.m_dNested );
	return iCount;
}

static bool HasFilterAggr ( const JsonAggr_t & tAggr )
{
	return tAggr.m_eAggrFunc==Aggr_e::FILTER || tAggr.m_eAggrFunc==Aggr_e::FILTERS || std::any_of ( tAggr.m_dNested.begin(), tAggr.m_dNested.end(), HasFilterAggr );
}

static bool AddSubAggregate ( const JsonObj_c & tAggs, bool bRoot, int iDepth, int & iAggrs, CSphVector<JsonAggr_t> & dParentItems, CSphString & sError )
{
	if ( bRoot && tAggs.begin().Empty() )
	{
		JsonAggr_t & tCount = dParentItems.Add();
		tCount.m_eAggrFunc = Aggr_e::COUNT;
		tCount.m_iSize = 1;
		return true;
	}

	for ( const auto & tJsonItem : tAggs )
	{
		if ( !tJsonItem.IsObj() )
		{
			sError = R"("aggs" property item should be an object)";
			return false;
		}

		JsonAggr_t tItem;
		tItem.m_sBucketName = tJsonItem.Name();
		bool bGotFilters = false;
		bool bGotExcludeFilters = false;
		std::vector<JsonAggr_t> dFilterBuckets;

		for ( const auto & tAggsItem : tJsonItem )
		{
			if ( strcmp ( tAggsItem.Name(), "sort" )==0 )
			{
				if ( !ParseAggsNodeSort ( tAggsItem, false, tItem, sError ) )
					return false;
				continue;
			}

			if ( strcmp ( tAggsItem.Name(), "filter_mode" )==0 || strcmp ( tAggsItem.Name(), "mode" )==0 )
			{
				FacetFilterMode_e eMode = FacetFilterMode_e::Strict;
				if ( !ParseFacetFilterMode ( tAggsItem, eMode, sError, tAggsItem.Name() ) )
					return false;
				tItem.m_tFacetFilter.m_tMode = eMode;
				continue;
			}

			if ( strcmp ( tAggsItem.Name(), "filter" )==0 )
			{
				if ( !ParseAggrFilter ( tAggsItem, tItem, sError ) )
					return false;
				continue;
			}

			// an array under "filters" is an option of facets, an object is the aggregation of this name
			if ( strcmp ( tAggsItem.Name(), "filters" )==0 && tAggsItem.IsObj() )
			{
				if ( !ParseAggrFilters ( tAggsItem, tItem, dFilterBuckets, sError ) )
					return false;
				continue;
			}

			if ( strcmp ( tAggsItem.Name(), "filters" )==0 )
			{
				if ( bGotExcludeFilters )
				{
					sError.SetSprintf ( R"(aggregation '%s' cannot contain both "filters" and "exclude_filters")", tItem.m_sBucketName.cstr() );
					return false;
				}
				if ( !ParseFacetFilterAttrs ( tAggsItem, tItem.m_tFacetFilter.m_dAttrs, sError, "filters" ) )
					return false;
				bGotFilters = true;
				tItem.m_tFacetFilter.m_eClause = FacetFilterClause_e::Include;
				continue;
			}

			if ( strcmp ( tAggsItem.Name(), "exclude_filters" )==0 )
			{
				if ( bGotFilters )
				{
					sError.SetSprintf ( R"(aggregation '%s' cannot contain both "filters" and "exclude_filters")", tItem.m_sBucketName.cstr() );
					return false;
				}
				if ( !ParseFacetFilterAttrs ( tAggsItem, tItem.m_tFacetFilter.m_dAttrs, sError, "exclude_filters" ) )
					return false;
				bGotExcludeFilters = true;
				tItem.m_tFacetFilter.m_eClause = FacetFilterClause_e::Exclude;
				continue;
			}

			if ( strcmp ( tAggsItem.Name(), "zeroes" )==0 )
			{
				if ( !tAggsItem.IsBool() )
				{
					sError.SetSprintf ( "\"%s\" property should be a boolean", tAggsItem.Name() );
					return false;
				}
				tItem.m_tFacetFilter.m_bZeroes = tAggsItem.IntVal()!=0;
				continue;
			}

			if ( StrEq ( tAggsItem.Name(), "aggs" ) )
			{
				const int MAX_AGGR_DEPTH = 5;
				if ( iDepth==MAX_AGGR_DEPTH )
				{
					sError.SetSprintf ( R"(nested "aggs" are limited to %d levels)", MAX_AGGR_DEPTH );
					return false;
				}
				if ( !tAggsItem.IsObj() )
				{
					sError = R"("aggs" property should be an object)";
					return false;
				}

				CSphVector<JsonAggr_t> dNested;
				if ( !tAggsItem.begin().Empty() && !AddSubAggregate ( tAggsItem, bRoot, iDepth+1, iAggrs, dNested, sError ) )
					return false;
				for ( const JsonAggr_t & tNested : dNested )
					tItem.m_dNested.push_back ( tNested );
				continue;
			}

			if ( tAggsItem.HasItem ( "aggs" ) )
			{
				sError = R"(nested "aggs" should be next to the aggregation of its bucket)";
				return false;
			}
			if ( tAggsItem==tAggsItem.end() )
			{
				sError.SetSprintf ( R"("aggs" bucket '%s' with only nested items)", tAggsItem.Name() );
				return false;
			}
			if ( !ParseAggsNode ( tAggsItem, tJsonItem, bRoot, tItem, sError ) )
				return false;

			// an unknown type is read as "terms", whose buckets are no answer to a metric
			if ( tItem.m_eAggrFunc==Aggr_e::NONE && !StrEq ( tAggsItem.Name(), "terms" ) && ( iDepth>1 || tJsonItem.HasItem ( "aggs" ) ) )
			{
				sError.SetSprintf ( R"(aggregation '%s' of type "%s" is not supported in nested "aggs")", tItem.m_sBucketName.cstr(), tAggsItem.Name() );
				return false;
			}

			if ( tAggsItem.HasItem ( "order" ) )
			{
				if ( !ParseAggsNodeSort ( tAggsItem.GetItem("order"), true, tItem, sError ) )
					return false;
			}
		}

		if ( tItem.m_eAggrFunc==Aggr_e::NONE && ( !bRoot || tItem.m_sCol.IsEmpty() ) )
		{
			sError.SetSprintf ( R"(bucket '%s' without aggregate items)", tItem.m_sBucketName.cstr() );
			return false;
		}

		if ( tItem.m_sCol==sphGetUuidDocidName() )
		{
			sError.SetSprintf ( "attribute '%s' is internal", sphGetUuidDocidName() );
			return false;
		}

		for ( const auto & tComposite : tItem.m_dComposite )
			if ( tComposite.m_sColumn==sphGetUuidDocidName() )
			{
				sError.SetSprintf ( "attribute '%s' is internal", sphGetUuidDocidName() );
				return false;
			}

		for ( const JsonAggr_t & tNested : tItem.m_dNested )
			if ( !CheckNestedAggr ( tItem, tNested, sError ) )
				return false;

		// the sorter gets the names in one string, so a column name can not hold its separators
		for ( const AggrOrder_t & tOrder : tItem.m_dOrder )
			if ( std::none_of ( tItem.m_dNested.begin(), tItem.m_dNested.end(), [&tOrder] ( const JsonAggr_t & tNested ) { return tNested.m_sBucketName==tOrder.m_sName; } )
				&& strpbrk ( tOrder.m_sName.cstr(), " ,\t\r\n" ) )
			{
				sError.SetSprintf ( "sort-by attribute '%s' not found", tOrder.m_sName.cstr() );
				return false;
			}

		// the ones below are counted already; checked before they are copied
		const int64_t iBuckets = (int64_t)dFilterBuckets.size();
		const int64_t iAdded = tItem.m_eAggrFunc==Aggr_e::FILTERS ? 1 + iBuckets + ( iBuckets-1 ) * CountAggrs ( tItem.m_dNested ) : 1;
		if ( iAggrs+iAdded>MAX_AGGR_QUERIES )
		{
			sError.SetSprintf ( R"("aggs" need more than %d queries)", MAX_AGGR_QUERIES );
			return false;
		}
		iAggrs += (int)iAdded;

		// every named filter is a bucket with its own copy of the nested aggregations
		if ( tItem.m_eAggrFunc==Aggr_e::FILTERS )
		{
			for ( JsonAggr_t & tBucket : dFilterBuckets )
				tBucket.m_dNested = tItem.m_dNested;
			tItem.m_dNested = std::move ( dFilterBuckets );
		}

		dParentItems.Add ( tItem );
	}

	return true;
}

bool ParseAggregates ( const JsonObj_c & tAggs, JsonQuery_c & tQuery, CSphString & sError )
{
	if ( !tAggs || !tAggs.IsObj() )
	{
		sError = R"("aggs" property should be an object")";
		return false;
	}

	int iAggrs = 0;
	if ( !AddSubAggregate ( tAggs, true, 1, iAggrs, tQuery.m_dAggs, sError ) )
		return false;

	// set query now for any date aggregate to make sure they will have the same now timestamp
	if ( tQuery.m_dAggs.any_of ( [] ( const JsonAggr_t & tAggr ) { return !tAggr.m_tDateRange.IsEmpty(); } ) )
		tQuery.m_iNow = time ( nullptr );

	return true;
}

CSphString JsonAggr_t::GetAliasName () const
{
	CSphString sName;
	sName.SetSprintf ( "%s_%s", m_sCol.cstr(), m_sBucketName.cstr() );

	return sName;
}

ParsedJsonQuery_t::ParsedJsonQuery_t()
{
	SetQueryDefaultsExt2 ( m_tQuery );
	SetQueryDefaultsExt2 ( m_tJoinQueryOptions );
}
