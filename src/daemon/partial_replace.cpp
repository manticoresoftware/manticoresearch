//
// Copyright (c) 2017-2026, Manticore Software LTD (https://manticoresearch.com)
// All rights reserved
//
// This program is free software; you can redistribute it and/or modify
// it under the terms of the GNU General Public License. You should have
// received a copy of the GPL license along with this program; if you
// did not, you can find it at http://www.gnu.org/
//

#include "partial_replace.h"

#include "attribute.h"
#include "client_session.h"
#include "coroutine.h"
#include "embeddingutils.h"
#include "search_handler.h"
#include "searchdha.h"
#include "sphinxfilter.h"
#include "sphinxjson.h"
#include "sphinxquery/xqparser.h"

static constexpr int DOC_LOCKS = 64;

// held from reading a document till writing it, so that concurrent partial replaces of it don't lose columns
static Threads::Coro::Mutex_c g_dDocLocks[DOC_LOCKS];

static bool GetTableSchema ( const CSphString & sIndex, CSphSchema & tSchema )
{
	auto pServed = GetServed ( sIndex );
	if ( pServed )
	{
		if ( pServed->m_eType!=IndexType_e::RT )
			return false;

		tSchema = RIdx_c ( pServed )->GetMatchSchema();
		return true;
	}

	auto pDistr = GetDistr ( sIndex );
	const ShardIndex_c * pShard = AsShard ( pDistr.Ptr() );
	if ( !pShard )
		return false;

	tSchema = pShard->m_tSchema;
	return true;
}

static bool CheckFieldsStored ( const CSphSchema & tSchema, CSphString & sError )
{
	for ( int i=0; i<tSchema.GetFieldsCount(); ++i )
	{
		const CSphColumnInfo & tField = tSchema.GetField(i);
		if ( !( tField.m_uFieldFlags & CSphColumnInfo::FIELD_STORED ) && !tSchema.GetAttr ( tField.m_sName.cstr() ) )
		{
			sError.SetSprintf ( "Field %s doesn't have stored property. Replace query can't be performed", tField.m_sName.cstr() );
			return false;
		}
	}

	return true;
}

// a vector computed from a column which the statement sets has to be computed again
static bool IsOutdatedEmbedding ( const CSphSchema & tSchema, const CSphColumnInfo & tColumn, const SqlStmt_t & tStmt )
{
	if ( tColumn.m_tKNNModel.m_sModelName.empty() )
		return false;

	CSphVector<std::pair<int,bool>> dFrom;
	CSphString sError; // the insert reports a bad list of sources
	ParseEmbeddingSources ( dFrom, tColumn.m_sKNNFrom, tSchema, sError );
	return dFrom.any_of ( [&] ( const std::pair<int,bool> & tFrom )
	{
		const char * szSource = tFrom.second ? tSchema.GetFieldName ( tFrom.first ) : tSchema.GetAttr ( tFrom.first ).m_sName.cstr();
		return tStmt.m_dInsertSchema.any_of ( [szSource] ( const CSphString & sSet ) { return sSet==szSource; } );
	} );
}

// columns to copy from the stored document
static StrVec_t GetColumns ( const CSphSchema & tSchema, const SqlStmt_t & tStmt )
{
	StrVec_t dColumns;
	const int iFirstFieldLen = tSchema.GetAttrId_FirstFieldLen();
	const int iAttrs = iFirstFieldLen<0 ? tSchema.GetAttrsCount() : iFirstFieldLen;
	for ( int i=0; i<iAttrs; ++i )
		if ( !sphIsInternalAttr ( tSchema.GetAttr(i) ) && !IsOutdatedEmbedding ( tSchema, tSchema.GetAttr(i), tStmt ) )
			dColumns.Add ( tSchema.GetAttr(i).m_sName );

	for ( int i=0; i<tSchema.GetFieldsCount(); ++i )
		if ( !tSchema.GetAttr ( tSchema.GetFieldName(i) ) )
			dColumns.Add ( tSchema.GetFieldName(i) );

	return dColumns;
}

template<typename T>
static void SetMvaValue ( SqlInsert_t & tValue, ByteBlob_t dBlob )
{
	tValue.m_iType = SqlInsert_t::CONST_MVA;
	tValue.m_pVals = new RefcountedVector_c<AttrValue_t>;
	for ( T tElem : VecTraits_T<T> ( (T*)dBlob.first, dBlob.second / sizeof(T) ) )
		tValue.m_pVals->Add ( { (int64_t)tElem, (float)tElem, std::is_floating_point<T>::value } );
}

// turn the value of a found document back into an insert value
static bool MakeInsertValue ( const CSphMatch & tMatch, const CSphColumnInfo & tColumn, SqlInsert_t & tValue, CSphString & sError )
{
	const SphAttr_t tAttr = tMatch.GetAttr ( tColumn.m_tLocator );
	switch ( tColumn.m_eAttrType )
	{
	case SPH_ATTR_INTEGER:
	case SPH_ATTR_BOOL:
	case SPH_ATTR_BIGINT:
	case SPH_ATTR_TIMESTAMP:
		tValue.m_iType = SqlInsert_t::CONST_INT;
		tValue.SetValueInt ( (int64_t)tAttr );
		return true;

	case SPH_ATTR_FLOAT:
		tValue.m_iType = SqlInsert_t::CONST_FLOAT;
		tValue.m_fVal = tMatch.GetAttrFloat ( tColumn.m_tLocator );
		return true;

	default:
		break;
	}

	const ByteBlob_t dBlob = sphUnpackPtrAttr ( (const BYTE *)tAttr );
	switch ( tColumn.m_eAttrType )
	{
	case SPH_ATTR_STRINGPTR:
		tValue.m_iType = SqlInsert_t::QUOTED_STRING;
		tValue.m_sVal.SetBinary ( (const char *)dBlob.first, dBlob.second );
		return true;

	case SPH_ATTR_JSON_PTR:
	{
		tValue.m_iType = SqlInsert_t::QUOTED_STRING;
		JsonEscapedBuilder sJson;
		if ( dBlob.second )
			sphJsonFormat ( sJson, dBlob.first );
		// copy: the json parser needs the zeroes which CSphString keeps after the text
		tValue.m_sVal = sJson.cstr();
		return true;
	}

	case SPH_ATTR_UINT32SET_PTR:
		SetMvaValue<DWORD> ( tValue, dBlob );
		return true;

	case SPH_ATTR_INT64SET_PTR:
		SetMvaValue<int64_t> ( tValue, dBlob );
		return true;

	case SPH_ATTR_FLOAT_VECTOR_PTR:
		SetMvaValue<float> ( tValue, dBlob );
		return true;

	case SPH_ATTR_FLOAT_VECTOR_ARRAY_PTR:
	{
		const FloatVecArray_t tArray = ParseFloatVecArray ( dBlob );
		SetMvaValue<float> ( tValue, { (const BYTE *)tArray.m_dValues.Begin(), (int)tArray.m_dValues.GetLengthBytes() } );
		for ( int i=0; i<tArray.m_dValues.GetLength(); i+=tArray.m_iDims )
			tValue.m_dGroupLens.Add ( tArray.m_iDims );
		return true;
	}

	default:
		sError.SetSprintf ( "partial replace does not support the type of column '%s'", tColumn.m_sName.cstr() );
		return false;
	}
}

// add the columns of the stored document which tReplace does not set yet
static bool AddStoredColumns ( SqlStmt_t & tReplace, const CSphString & sIndex, const CSphFilterSettings & tDocId, const StrVec_t & dColumns, CSphString & sError )
{
	SearchHandler_c tHandler ( 1, sphCreatePlainQueryParser(), QUERY_SQL, true );
	CSphQuery & tQuery = tHandler.m_dQueries[0];
	tQuery.m_sIndexes = sIndex;
	tQuery.m_sSelect = "*";
	CSphQueryItem & tItem = tQuery.m_dItems.Add();
	tItem.m_sExpr = "*";
	tItem.m_sAlias = "*";
	tQuery.m_dFilters.Add ( tDocId );
	tQuery.m_iLimit = 1;
	tQuery.m_iMaxMatches = 1;
	tQuery.m_uDebugFlags |= QUERY_DEBUG_NO_LOG;
	tHandler.RunQueries();

	const AggrResult_t & tRes = tHandler.m_dAggrResults[0];
	if ( !tRes.m_iSuccesses || !tRes.m_sWarning.IsEmpty() )
	{
		// a part of a shard table which did not answer may have the document
		sError = tRes.m_iSuccesses ? tRes.m_sWarning : tRes.m_sError;
		return false;
	}

	if ( tRes.IsEmpty() )
		return true;

	const CSphMatch & tMatch = tRes.m_dResults.First().m_dMatches.First();
	for ( const CSphString & sColumn : dColumns )
	{
		if ( tReplace.m_dInsertSchema.Contains ( sColumn ) )
			continue;

		const CSphColumnInfo * pColumn = tRes.m_tSchema.GetAttr ( sColumn.cstr() );
		assert ( pColumn );

		// an empty string, set or json is stored as no value, which is also the default of the column
		if ( sphIsDataPtrAttr ( pColumn->m_eAttrType ) && !tMatch.GetAttr ( pColumn->m_tLocator ) )
			continue;

		SqlInsert_t tValue;
		if ( !MakeInsertValue ( tMatch, *pColumn, tValue, sError ) )
			return false;

		tReplace.AddSchemaItem ( sColumn.cstr() );
		tReplace.m_dInsertValues.Add ( std::move ( tValue ) );
	}

	return true;
}

void HandlePartialReplace ( StmtErrorReporter_i & tOut, const SqlStmt_t & tStmt )
{
	if ( !sphCheckWeCanModify ( tOut ) )
		return;

	if ( session::GetClientSession()->m_tIndexerRtBulk.IsEnabled() )
	{
		tOut.Error ( "bulk_import supports INSERT only" );
		return;
	}

	CSphSchema tSchema;
	if ( !GetTableSchema ( tStmt.m_sIndex, tSchema ) )
	{
		auto pServed = GetServed ( tStmt.m_sIndex );
		if ( pServed && pServed->m_eType==IndexType_e::PERCOLATE )
			tOut.Error ( "table '%s': partial replace is not supported for percolate tables", tStmt.m_sIndex.cstr() );
		else
			sphHandleMysqlInsert ( tOut, tStmt ); // reports why the table can't take documents
		return;
	}

	CSphString sError;
	if ( !CheckFieldsStored ( tSchema, sError ) )
	{
		tOut.ErrorEx ( EMYSQL_ERR::PARSE_ERROR, sError.cstr() );
		return;
	}

	const CSphFilterSettings & tDocId = tStmt.m_tQuery.m_dFilters[0];

	SqlStmt_t tReplace;
	tReplace.m_eStmt = STMT_REPLACE;
	tReplace.m_sStmt = tStmt.m_sStmt;
	tReplace.m_sIndex = tStmt.m_sIndex;
	tReplace.m_sCluster = tStmt.m_sCluster;
	tReplace.m_sEndpoint = tStmt.m_sEndpoint;
	ARRAY_FOREACH ( i, tStmt.m_dInsertSchema )
		tReplace.AddSchemaItem ( tStmt.m_dInsertSchema[i].cstr() );
	tReplace.m_dInsertValues.Append ( tStmt.m_dInsertValues );

	// SET id=M writes the document as a copy under the new id
	if ( !tReplace.m_dInsertSchema.Contains ( sphGetDocidName() ) )
	{
		tReplace.AddSchemaItem ( sphGetDocidName() );
		SqlInsert_t & tValue = tReplace.m_dInsertValues.Add();
		tValue.m_iType = SqlInsert_t::CONST_INT;
		if ( tStmt.m_bNegativeDocId )
			tValue.SetValueInt ( (int64_t)tDocId.m_dValues[0] );
		else
			tValue.SetValueInt ( (uint64_t)tDocId.m_dValues[0], false );
	}

	const uint64_t uDocHash = sphFNV64 ( (uint64_t)tDocId.m_dValues[0], sphFNV64 ( tStmt.m_sIndex.cstr() ) );
	Threads::ScopedCoroMutex_t tLock { g_dDocLocks[uDocHash % DOC_LOCKS] };

	if ( !AddStoredColumns ( tReplace, tStmt.m_sIndex, tDocId, GetColumns ( tSchema, tStmt ), sError ) )
	{
		tOut.ErrorEx ( EMYSQL_ERR::PARSE_ERROR, sError.cstr() );
		return;
	}

	Verify ( tReplace.CheckInsertIntegrity() );
	sphHandleMysqlInsert ( tOut, tReplace );
}
