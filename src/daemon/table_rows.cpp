//
// Copyright (c) 2026, Manticore Software LTD (https://manticoresearch.com)
// All rights reserved
//
// This program is free software; you can redistribute it and/or modify
// it under the terms of the GNU General Public License. You should have
// received a copy of the GPL license along with this program; if you
// did not, you can find it at http://www.gnu.org/
//

#include "table_rows.h"

#include "attribute.h"
#include "search_handler.h"
#include "searchdaemon.h"
#include "sphinxint.h"
#include "sphinxquery/xqparser.h"

SideSession_c::SideSession_c()
	: m_pClient ( session::GetClientSession() )
	, m_dCrashIndex ( GlobalCrashQueryGetRef().m_dIndex )
{
	m_pSession->m_sUser = m_pClient->m_sUser;
	ClientTaskInfo_t::Info().SetClientSession ( m_pSession.get() );
}


SideSession_c::~SideSession_c()
{
	ClientTaskInfo_t::Info().SetClientSession ( m_pClient );
	GlobalCrashQueryGetRef().m_dIndex = m_dCrashIndex;
}

//////////////////////////////////////////////////////////////////////////

CSphString TableRow_t::GetStr ( const char * szName ) const
{
	const CSphColumnInfo * pColumn = m_tSchema.GetAttr ( szName );
	if ( !pColumn || pColumn->m_eAttrType!=SPH_ATTR_STRINGPTR )
		return "";

	ByteBlob_t dValue = m_tMatch.FetchAttrData ( pColumn->m_tLocator, nullptr );
	CSphString sValue;
	sValue.SetBinary ( (const char *)dValue.first, dValue.second );
	return sValue;
}


int64_t TableRow_t::GetInt ( const char * szName ) const
{
	const CSphColumnInfo * pColumn = m_tSchema.GetAttr ( szName );
	return pColumn && !pColumn->IsDataPtr() ? m_tMatch.GetAttr ( pColumn->m_tLocator ) : 0;
}


CSphString TableRow_t::GetJsonText ( const char * szName ) const
{
	JsonEscapedBuilder sJson;
	const CSphColumnInfo * pColumn = m_tSchema.GetAttr ( szName );
	if ( pColumn && pColumn->m_eAttrType==SPH_ATTR_JSON_PTR )
	{
		ByteBlob_t dValue = m_tMatch.FetchAttrData ( pColumn->m_tLocator, nullptr );
		if ( dValue.second )
			sphJsonFormat ( sJson, dValue.first );
	}

	CSphString sResult;
	sJson.MoveTo ( sResult );
	return sResult;
}

//////////////////////////////////////////////////////////////////////////

CSphQuery AllRowsQuery ( const CSphString & sTable, int iLimit )
{
	CSphQuery tQuery;
	tQuery.m_sIndexes = sTable;
	tQuery.m_sSelect = "*";
	tQuery.m_iLimit = iLimit;
	tQuery.m_iMaxMatches = iLimit;
	CSphQueryItem & tItem = tQuery.m_dItems.Add();
	tItem.m_sExpr = "*";
	tItem.m_sAlias = "*";
	return tQuery;
}


bool RunUnloggedQuery ( const CSphQuery & tQuery, const std::function<bool ( const AggrResult_t & )> & fnRead, CSphString & sError )
{
	SearchHandler_c tHandler ( 1, sphCreatePlainQueryParser(), QUERY_SQL, true );
	tHandler.SetQuery ( 0, tQuery, nullptr );
	tHandler.m_dQueries[0].m_uDebugFlags |= QUERY_DEBUG_NO_LOG;
	tHandler.RunQueries();

	const AggrResult_t & tRes = tHandler.m_dAggrResults[0];
	if ( !tRes.m_iSuccesses )
	{
		sError = tRes.m_sError;
		return false;
	}

	return fnRead ( tRes );
}


bool SelectRows ( const CSphQuery & tQuery, const std::function<bool ( const AggrResult_t &, const VecTraits_T<CSphMatch> & )> & fnRead, CSphString & sError )
{
	DaemonSession_c tSession;
	return RunUnloggedQuery ( tQuery, [&fnRead] ( const AggrResult_t & tRes )
	{
		return tRes.IsEmpty() || fnRead ( tRes, tRes.m_dResults.First().m_dMatches.Slice ( tRes.m_iOffset, tRes.m_iCount ) );
	}, sError );
}


CSphFilterSettings MakeDocIdFilter ( DocID_t tDocId, bool bExclude )
{
	CSphFilterSettings tFilter;
	tFilter.m_sAttrName = sphGetDocidName();
	tFilter.m_eType = SPH_FILTER_VALUES;
	tFilter.m_bExclude = bExclude;
	tFilter.m_dValues.Add ( tDocId );
	return tFilter;
}

//////////////////////////////////////////////////////////////////////////

Docid_e GetDocidKind ( const CSphQuery & tQuery )
{
	const bool bComputed = tQuery.m_dItems.any_of ( [] ( const CSphQueryItem & tItem ) { return tItem.m_sAlias==sphGetDocidName() && tItem.m_sExpr!=sphGetDocidName() && tItem.m_sExpr!="*"; } );
	return bComputed ? Docid_e::COMPUTED : Docid_e::STORED;
}


template<typename T>
static void SetMvaValue ( SqlInsert_t & tValue, ByteBlob_t dBlob )
{
	tValue.m_iType = SqlInsert_t::CONST_MVA;
	tValue.m_pVals = new RefcountedVector_c<AttrValue_t>;
	for ( int i = 0; i<dBlob.second/(int)sizeof(T); ++i )
	{
		const T tElem = sphUnalignedRead ( ( (const T*)dBlob.first )[i] );
		tValue.m_pVals->Add ( { (int64_t)tElem, (float)tElem, std::is_floating_point<T>::value } );
	}
}


bool SetStoredValue ( SqlInsert_t & tValue, const CSphMatch & tMatch, const CSphColumnInfo & tColumn, Docid_e eDocid, bool bExactDoubles )
{
	const SphAttr_t tAttr = tMatch.GetAttr ( tColumn.m_tLocator );
	auto fnBlob = [tAttr] { return sphUnpackPtrAttr ( (const BYTE *)tAttr ); };

	switch ( tColumn.m_eAttrType )
	{
	case SPH_ATTR_INTEGER:
	case SPH_ATTR_BOOL:
	case SPH_ATTR_BIGINT:
	case SPH_ATTR_TIMESTAMP:
		tValue.m_iType = SqlInsert_t::CONST_INT;
		// a document id is unsigned; a number computed as "id" keeps its sign, and a negative one is refused
		if ( tColumn.m_eAttrType==SPH_ATTR_BIGINT && eDocid==Docid_e::STORED && tColumn.m_sName==sphGetDocidName() )
			tValue.SetValueInt ( (uint64_t)tAttr, false );
		else
			tValue.SetValueInt ( (int64_t)tAttr );
		return true;

	case SPH_ATTR_FLOAT:
		tValue.m_iType = SqlInsert_t::CONST_FLOAT;
		tValue.m_fVal = tMatch.GetAttrFloat ( tColumn.m_tLocator );
		return true;

	case SPH_ATTR_STRINGPTR:
	{
		const ByteBlob_t dBlob = fnBlob();
		tValue.m_iType = SqlInsert_t::QUOTED_STRING;
		tValue.m_sVal.SetBinary ( (const char *)dBlob.first, dBlob.second );
		return true;
	}

	case SPH_ATTR_JSON_PTR:
	{
		const ByteBlob_t dBlob = fnBlob();
		tValue.m_iType = SqlInsert_t::QUOTED_STRING;
		JsonEscapedBuilder sJson;
		if ( dBlob.second )
			sphJsonFormat ( sJson, dBlob.first, bExactDoubles );
		// copy: the json parser needs the zeroes which CSphString keeps after the text
		tValue.m_sVal = sJson.cstr();
		return true;
	}

	case SPH_ATTR_UINT32SET_PTR:
		SetMvaValue<DWORD> ( tValue, fnBlob() );
		return true;

	case SPH_ATTR_INT64SET_PTR:
		SetMvaValue<int64_t> ( tValue, fnBlob() );
		return true;

	case SPH_ATTR_FLOAT_VECTOR_PTR:
		SetMvaValue<float> ( tValue, fnBlob() );
		return true;

	case SPH_ATTR_FLOAT_VECTOR_ARRAY_PTR:
	{
		const FloatVecArray_t tArray = ParseFloatVecArray ( fnBlob() );
		SetMvaValue<float> ( tValue, { (const BYTE *)tArray.m_dValues.Begin(), (int)tArray.m_dValues.GetLengthBytes() } );
		for ( int i=0; i<tArray.m_dValues.GetLength(); i+=tArray.m_iDims )
			tValue.m_dGroupLens.Add ( tArray.m_iDims );
		return true;
	}

	default:
		return false;
	}
}
