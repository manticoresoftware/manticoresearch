//
// Copyright (c) 2017-2026, Manticore Software LTD (https://manticoresearch.com)
// All rights reserved
//
// This program is free software; you can redistribute it and/or modify
// it under the terms of the GNU General Public License. You should have
// received a copy of the GPL license along with this program; if you
// did not, you can find it at http://www.gnu.org/
//

#ifndef _sphinxjsonquery_
#define _sphinxjsonquery_

#include "sphinx.h"
#include "sphinxjson.h"
#include "aggrexpr.h"
#include "std/tdigest.h"

#include <optional>
#include <vector>

class QueryParser_i;
class StmtErrorReporter_i;
class QueryProfile_c;
struct cJSON;
struct XQNode_t;
struct SqlStmt_t;

struct AggrComposite_t
{
	CSphString m_sAlias;
	CSphString m_sColumn;
};

struct AggrOrder_t
{
	CSphString	m_sName;	///< a column, "_key" or the name of a nested metric
	bool		m_bAsc = true;
};

struct JsonAggr_t : public AggrSettings_t
{
	CSphString	m_sBucketName;
	CSphString	m_sCol;
	int			m_iSize = 0;
	int			m_iRequestedOffset = 0;
	int			m_iRequestedLimit = 0;
	CSphVector<AggrOrder_t> m_dOrder;
	FacetFilterTrait_t m_tFacetFilter;
	int				m_iResult = -1;
	int				m_iStrictResult = -1;
	int				m_iZeroesResult = -1;
	CSphVector<AggrComposite_t> m_dComposite;
	CSphVector<CSphFilterSettings> m_dCompositeAfterKey;
	struct MadDeviationEntry_t
	{
		double		m_fDeviation = 0.0;
		int64_t		m_iWeight = 0;
	};
	mutable CSphVector<TDigestCentroid_t> m_dMadCentroidScratch;
	mutable CSphVector<MadDeviationEntry_t> m_dMadDeviationScratch;

	CSphString GetAliasName () const;

	CSphString	m_sCondition;			///< the query which a "filter" bucket adds, as JSON
	bool		m_bFillEmpty = false;	///< nested "histogram" returns empty buckets too
	std::optional<std::pair<double,double>> m_tExtendedBounds;	///< the range which it returns at least
	std::vector<JsonAggr_t> m_dNested;	///< aggregations computed inside every bucket of this one
	int m_iAggrId = -1;					///< unique over all levels, names the expression of a bucket key
};

/// limit on the buckets of all parents which one nested aggregation may return
static const int MAX_NESTED_BUCKETS = 65536;
/// "size" of a terms aggregation which has nested ones, or is nested, and sets none
static const int DEFAULT_TERMS_SIZE = 10;

struct JsonDocField_t
{
	CSphString m_sName;
	bool m_bDateTime = false;
};

/// search query. Pure struct, no member functions
struct JsonQuery_c : public CSphQuery
{
	StrVec_t m_dSortFields;
	CSphVector<JsonDocField_t> m_dDocFields;
	CSphVector<JsonAggr_t> m_dAggs;
	bool m_bGroupEmulation = false;
};

struct ParsedJsonQuery_t
{
				ParsedJsonQuery_t();

	JsonQuery_c	m_tQuery;
	CSphQuery	m_tJoinQueryOptions;
	CSphString	m_sWarning;
	bool		m_bProfile = false;
	int			m_iPlan = 0; // 0 - no plan, 1 - description, 2 - object, 3 - both
};

std::unique_ptr<QueryParser_i> sphCreateJsonQueryParser();
bool			sphParseJsonQuery ( Str_t sQuery, ParsedJsonQuery_t & tPJQuery );
bool			sphParseJsonQuery ( const JsonObj_c & tRoot, ParsedJsonQuery_t & tPJQuery );
bool			sphParseJsonInsert ( Str_t sInsert, SqlStmt_t & tStmt, DocID_t & tDocId, bool bReplace, CSphString & sError );
bool			sphParseJsonUpdate ( Str_t sUpdate, SqlStmt_t & tStmt, DocID_t & tDocId, CSphString & sError );
bool			sphParseJsonDelete ( Str_t sDelete, SqlStmt_t & tStmt, DocID_t & tDocId, CSphString & sError );
// pBulkImportTable: the table of a bulk_import request, where a line may also be a bare document {"id":1,...}
bool			sphParseJsonStatement ( const char * szStmt, SqlStmt_t & tStmt, CSphString & sStmt, CSphString & sQuery, DocID_t & tDocId, CSphString & sError, const CSphString * pBulkImportTable=nullptr );

enum class ResultSetFormat_e : bool
{
	ES,
	MntSearch
};

/// min, max, sum or avg: the aggregations which can be nested and give a number
bool			IsMetricAggr ( Aggr_e eFunc );

/// parses the query which a "filter" aggregation holds as JSON
bool			ParseJsonFilterQuery ( const CSphString & sQuery, CSphQuery & tQuery, CSphString & sError );

CSphString		sphEncodeResultJson ( const VecTraits_T<AggrResult_t>& dRes, const JsonQuery_c & tQuery, QueryProfile_c * pProfile, ResultSetFormat_e eFormat );
JsonObj_c		sphEncodeInsertResultJson ( const char * szIndex, bool bReplace, DocID_t tDocId, const char * szDocId, ResultSetFormat_e eFormat );
JsonObj_c		sphEncodeUpdateResultJson ( const char * szIndex, DocID_t tDocId, int iAffected, ResultSetFormat_e eFormat, const char * szDocId=nullptr );
JsonObj_c 		sphEncodeDeleteResultJson ( const char * szIndex, DocID_t tDocId, int iAffected, ResultSetFormat_e eFormat, const char * szDocId=nullptr );
JsonObj_c		sphEncodeInsertErrorJson ( const char * szIndex, const char * szError, ResultSetFormat_e eFormat );
JsonObj_c		sphEncodeTxnResultJson ( const char* szIndex, DocID_t tDocId, const char * szDocId, int iInserts, int iDeletes, int iUpdates, ResultSetFormat_e eFormat );

/// append "szCol":value of one attribute of a match
void			JsonObjAddAttr ( JsonEscapedBuilder & tOut, ESphAttr eAttrType, const char * szCol, const CSphMatch & tMatch, const CSphAttrLocator & tLoc );

bool			sphGetResultStats ( const char * szResult, int & iAffected, int & iWarnings, bool bUpdate, CSphString & sError );

bool			NonEmptyQuery ( const JsonObj_c & tQuery );
bool			CheckRootNode ( const JsonObj_c & tRoot, CSphString & sError );
bool			IsFullText ( const CSphString & sName );				///< is it a type of a full-text query, "match" for example
bool			HasFullTextNode ( const CSphString & sQuery );			///< does the text of a query have a full-text part

CSphString JsonEncodeResultError ( const CSphString & sError, const char * sErrorType, int iStatus );
CSphString JsonEncodeResultError ( const CSphString & sError, const char * sErrorType, int iStatus, const char * sIndex );
CSphString JsonEncodeResultError ( const CSphString & sError, int iStatus );

bool ParseJsonInsertSource ( const JsonObj_c & tRoot, SqlStmt_t & tStmt, bool bReplace, CSphString & sError );
bool ParseJsonUpdate ( const JsonObj_c & tRoot, SqlStmt_t & tStmt, DocID_t & tDocId, CSphString & sError );

#endif
