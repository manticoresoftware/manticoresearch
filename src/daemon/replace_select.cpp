//
// Copyright (c) 2017-2026, Manticore Software LTD (https://manticoresearch.com)
// All rights reserved
//
// This program is free software; you can redistribute it and/or modify
// it under the terms of the GNU General Public License. You should have
// received a copy of the GPL license along with this program; if you
// did not, you can find it at http://www.gnu.org
//

#include "replace_select.h"

#include "partial_replace.h"

#include "search_handler.h"
#include "attribute.h"
#include "client_session.h"
#include "client_task_info.h"
#include "docidlookup.h"
#include "searchdha.h"
#include "searchdsql.h"
#include "sortsetup.h"
#include "sphinxint.h"
#include "sphinxjson.h"
#include "sorterscroll.h"
#include "sphinxquery/xqparser.h"
#include "table_rows.h"

// rows written by one REPLACE, and read by one SELECT when the source is read in pages
static const int REPLACE_SELECT_BATCH = 1000;

namespace {

struct Column_t
{
	CSphString	m_sName;
	ESphAttr	m_eType = SPH_ATTR_NONE;	///< SPH_ATTR_NONE means a full-text field
};

/// the columns to write, and which column of the result set feeds each of them
struct CopyPlan_t
{
	StrVec_t			m_dColumns;
	CSphVector<int>		m_dSource;
	CSphVector<ESphAttr>	m_dFrom;
	CSphVector<ESphAttr>	m_dTo;
};

}

// all columns an INSERT can name, in the order of DESCRIBE
static bool GetTargetColumns ( const CSphString & sTable, CSphVector<Column_t> & dColumns, CSphString & sError )
{
	auto pServed = GetServed ( sTable );
	cDistributedIndexRefPtr_t pDist = pServed ? cDistributedIndexRefPtr_t() : GetDistr ( sTable );
	const ShardIndex_c * pShard = AsShard ( pDist.Ptr() );
	if ( !pServed && !pShard )
	{
		if ( pDist )
			sError.SetSprintf ( "table '%s' does not support INSERT", sTable.cstr() );
		else
			sError.SetSprintf ( "Target table '%s' does not exist", sTable.cstr() );
		return false;
	}

	auto AddColumns = [&dColumns] ( const CSphSchema & tSchema )
	{
		bool bUuid = tSchema.GetAttr ( sphGetUuidDocidName() )!=nullptr;
		dColumns.Add ( { sphGetDocidName(), bUuid ? SPH_ATTR_STRING : SPH_ATTR_BIGINT } );
		for ( int i = 0; i<tSchema.GetFieldsCount(); ++i )
			dColumns.Add ( { tSchema.GetFieldName(i), SPH_ATTR_NONE } );

		// the first attribute is the document id
		for ( int i = 1; i<tSchema.GetAttrsCount(); ++i )
		{
			const CSphColumnInfo & tAttr = tSchema.GetAttr(i);
			if ( tAttr.m_sName!=sphGetUuidDocidName() && !sphIsInternalAttr ( tAttr ) && tAttr.m_eAttrType!=SPH_ATTR_TOKENCOUNT && !tSchema.GetField ( tAttr.m_sName.cstr() ) )
				dColumns.Add ( { tAttr.m_sName, tAttr.m_eAttrType } );
		}
	};

	if ( pShard )
		AddColumns ( pShard->m_tSchema );
	else
		AddColumns ( RIdx_c ( pServed )->GetMatchSchema() );

	return true;
}

static CSphString StripCluster ( const CSphString & sTable )
{
	CSphString sName = sTable;
	SqlParser_SplitClusterIndex ( sName, nullptr );
	sName.Trim();
	CanonicalizeIndexName ( sName );
	return sName;
}

// the table and, for a distributed or sharded one, every table on this node which it consists of
static void CollectLocalTables ( const CSphString & sTable, StrVec_t & dTables )
{
	CSphString sName = StripCluster ( sTable );
	if ( dTables.Contains ( sName ) )
		return;

	dTables.Add ( sName );
	auto pDist = GetDistr ( sName );
	if ( pDist )
		for ( const CSphString & sLocal : pDist->m_dLocal )
			CollectLocalTables ( sLocal, dTables );
}

static bool CheckStatement ( const SqlStmt_t & tStmt, CSphString & sError )
{
	if ( !tStmt.m_tQuery.m_sGroupBy.IsEmpty() )
	{
		sError = "GROUP BY is not supported in REPLACE SELECT";
		return false;
	}

	// a page which ran out of time looks like the last one, so the copy would end without the other rows
	if ( tStmt.m_tQuery.m_uMaxQueryMsec )
	{
		sError = "max_query_time is not supported in REPLACE SELECT";
		return false;
	}

	// the copy scrolls through the source itself
	if ( !tStmt.m_tQuery.m_tScrollSettings.m_dAttrs.IsEmpty() )
	{
		sError = "scroll is not supported in REPLACE SELECT";
		return false;
	}

	StrVec_t dTarget;
	CollectLocalTables ( tStmt.m_sIndex, dTarget );
	for ( const CSphString & sSource : sphSplit ( tStmt.m_tQuery.m_sIndexes.cstr(), "," ) )
	{
		CSphString sName = StripCluster ( sSource );
		// reading its own new rows, the copy would not end
		StrVec_t dSource;
		CollectLocalTables ( sName, dSource );
		if ( dSource.any_of ( [&dTarget] ( const CSphString & sTable ) { return dTarget.Contains ( sTable ); } ) )
		{
			sError = "Source and target tables must be different";
			return false;
		}

		if ( !GetServed ( sName ) && !GetDistr ( sName ) )
		{
			sError.SetSprintf ( "Source table '%s' does not exist", sName.cstr() );
			return false;
		}
	}

	// with autocommit off, which some client libraries do for every session, a transaction starts with the first write
	ClientSession_c * pSession = session::GetClientSession();
	if ( pSession->m_bInTransaction || pSession->m_tAcc.GetIndex() || pSession->m_tShardTxn.HasPendingData() )
	{
		sError = "REPLACE SELECT is not supported inside a transaction";
		return false;
	}

	return true;
}

static bool SelectsAll ( const CSphQuery & tQuery )
{
	return tQuery.m_dItems.any_of ( [] ( const CSphQueryItem & tItem ) { return tItem.m_sExpr=="*"; } );
}

// positions in the result schema of the columns which a client would get
static CSphVector<int> GetResultColumns ( const ISphSchema & tSchema )
{
	CSphBitvec tAttrsToSend;
	sphGetAttrsToSend ( tSchema, false, true, tAttrsToSend );

	CSphVector<int> dColumns;
	for ( int i = 0; i<tSchema.GetAttrsCount(); ++i )
		if ( tAttrsToSend.BitGet(i) )
			dColumns.Add(i);

	return dColumns;
}

// the type of a result set column as a table declares it
static ESphAttr GetStorageType ( ESphAttr eType )
{
	switch ( eType )
	{
	case SPH_ATTR_STRINGPTR: return SPH_ATTR_STRING;
	case SPH_ATTR_JSON_PTR: return SPH_ATTR_JSON;
	case SPH_ATTR_UINT32SET_PTR: return SPH_ATTR_UINT32SET;
	case SPH_ATTR_INT64SET_PTR: return SPH_ATTR_INT64SET;
	case SPH_ATTR_FLOAT_VECTOR_PTR: return SPH_ATTR_FLOAT_VECTOR;
	case SPH_ATTR_FLOAT_VECTOR_ARRAY_PTR: return SPH_ATTR_FLOAT_VECTOR_ARRAY;
	case SPH_ATTR_UINT64: return SPH_ATTR_BIGINT;
	default: return eType;
	}
}

static const char * GetTypeName ( ESphAttr eType )
{
	switch ( eType )
	{
	case SPH_ATTR_NONE: return "text";
	case SPH_ATTR_INTEGER: return "int";
	case SPH_ATTR_JSON_FIELD_PTR: return "json";
	default: return sphTypeName ( eType );
	}
}

static CSphString TypeMismatch ( const CSphString & sColumn, ESphAttr eFrom, ESphAttr eTo )
{
	// both types are called "json"
	if ( eFrom==SPH_ATTR_JSON_FIELD_PTR && eTo==SPH_ATTR_JSON )
		return SphSprintf ( "Column type mismatch: '%s' is a single JSON value but target expects a JSON object or array", sColumn.cstr() );

	return SphSprintf ( "Column type mismatch: '%s' is %s but target expects %s", sColumn.cstr(), GetTypeName ( eFrom ), GetTypeName ( eTo ) );
}

// whether the values of a listed column may be tried; each one still has to fit the target without loss
static bool CanConvert ( ESphAttr eFrom, ESphAttr eTo )
{
	switch ( eFrom )
	{
	case SPH_ATTR_INTEGER:
	case SPH_ATTR_BIGINT:
	case SPH_ATTR_FLOAT:
	case SPH_ATTR_BOOL:
	case SPH_ATTR_STRING:
	case SPH_ATTR_TIMESTAMP:
	case SPH_ATTR_JSON:
	case SPH_ATTR_JSON_FIELD_PTR:
	case SPH_ATTR_UINT32SET:
	case SPH_ATTR_INT64SET:
	case SPH_ATTR_FLOAT_VECTOR:
		return eTo!=SPH_ATTR_FLOAT_VECTOR_ARRAY;
	default:
		return eFrom==eTo;
	}
}

// for SELECT *, where the columns have to be of the same kind
static bool CanCopy ( ESphAttr eFrom, ESphAttr eTo )
{
	// numbers convert as an INSERT of them would
	if ( eFrom==SPH_ATTR_INTEGER )
		return eTo==SPH_ATTR_INTEGER || eTo==SPH_ATTR_BIGINT || eTo==SPH_ATTR_FLOAT;

	if ( eFrom==SPH_ATTR_BIGINT )
		return eTo==SPH_ATTR_BIGINT || eTo==SPH_ATTR_FLOAT;

	if ( eFrom==SPH_ATTR_BOOL )
		return eTo==SPH_ATTR_BOOL || eTo==SPH_ATTR_INTEGER || eTo==SPH_ATTR_BIGINT;

	if ( eFrom==SPH_ATTR_STRING )
		return eTo==SPH_ATTR_STRING || eTo==SPH_ATTR_NONE;

	return eFrom==eTo;
}

// map the result set to the target columns: by name for a bare SELECT *, by position otherwise
static bool MakeCopyPlan ( const SqlStmt_t & tStmt, const ISphSchema & tResult, const CSphVector<Column_t> & dTarget, CopyPlan_t & tPlan, CSphString & sError )
{
	CSphVector<int> dResult = GetResultColumns ( tResult );
	bool bByName = tStmt.m_dInsertSchema.IsEmpty() && SelectsAll ( tStmt.m_tQuery );
	tPlan.m_dColumns = tStmt.m_dInsertSchema;
	if ( tPlan.m_dColumns.IsEmpty() )
		for ( const Column_t & tColumn : dTarget )
			tPlan.m_dColumns.Add ( tColumn.m_sName );

	if ( tPlan.m_dColumns.GetLength()!=dResult.GetLength() )
	{
		if ( bByName )
			sError.SetSprintf ( "Column count mismatch: SELECT returns %d columns but target table has %d", dResult.GetLength(), tPlan.m_dColumns.GetLength() );
		else
			sError.SetSprintf ( "Column count mismatch: SELECT returns %d fields but %s %d", dResult.GetLength(),
				tStmt.m_dInsertSchema.IsEmpty() ? "target expects" : "column list has", tPlan.m_dColumns.GetLength() );
		return false;
	}

	if ( !tPlan.m_dColumns.Contains ( sphGetDocidName() ) )
	{
		sError = "ID field is required for bulk operations";
		return false;
	}

	ARRAY_FOREACH ( i, tPlan.m_dColumns )
	{
		const CSphString & sName = tPlan.m_dColumns[i];
		int iTarget = dTarget.GetFirst ( [&sName] ( const Column_t & tColumn ) { return tColumn.m_sName==sName; } );
		if ( iTarget==-1 )
		{
			sError.SetSprintf ( "Column '%s' does not exist in target table", sName.cstr() );
			return false;
		}

		int iSource = bByName
			? dResult.GetFirst ( [&] ( int iAttr )
				{
					// a UUID id comes under its hidden name
					const CSphString & sAttr = tResult.GetAttr(iAttr).m_sName;
					return ( sAttr==sphGetUuidDocidName() ? CSphString ( sphGetDocidName() ) : sAttr )==sName;
				} )
			: i;
		if ( iSource==-1 )
		{
			sError.SetSprintf ( "Source table missing column '%s'", sName.cstr() );
			return false;
		}

		int iAttr = bByName ? dResult[iSource] : dResult[i];
		ESphAttr eFrom = GetStorageType ( tResult.GetAttr(iAttr).m_eAttrType );
		ESphAttr eTo = dTarget[iTarget].m_eType;
		if ( !( SelectsAll ( tStmt.m_tQuery ) ? CanCopy ( eFrom, eTo ) : CanConvert ( eFrom, eTo ) ) )
		{
			sError = TypeMismatch ( sName, eFrom, eTo );
			return false;
		}

		tPlan.m_dSource.Add ( iAttr );
		tPlan.m_dFrom.Add ( eFrom );
		tPlan.m_dTo.Add ( eTo );
	}

	return true;
}

// the value of a match as the SQL parser would pass it to the insert
static SqlInsert_t GetInsertValue ( const CSphMatch & tMatch, const CSphColumnInfo & tAttr, Docid_e eDocid )
{
	SqlInsert_t tValue;
	const CSphAttrLocator & tLoc = tAttr.m_tLocator;

	if ( tAttr.m_eAttrType==SPH_ATTR_JSON_FIELD_PTR )
	{
		// a key which the document doesn't have gives NULL
		const auto * pField = (const BYTE*)tMatch.GetAttr ( tLoc );
		auto dField = sphUnpackPtrAttr ( pField );
		const ESphJsonType eType = pField ? ESphJsonType ( *dField.first++ ) : JSON_NULL;
		if ( eType==JSON_NULL )
		{
			tValue.m_iType = SqlInsert_t::TOK_NULL;
			return tValue;
		}

		JsonEscapedBuilder sJson;
		sphJsonFieldFormat ( sJson, dField.first, eType, false, true );
		tValue.m_iType = SqlInsert_t::QUOTED_STRING;
		tValue.m_sVal = sJson.cstr();
		return tValue;
	}

	if ( !SetStoredValue ( tValue, tMatch, tAttr, eDocid, true ) )
	{
		// any other type is written as the number it is
		tValue.m_iType = SqlInsert_t::CONST_INT;
		tValue.SetValueInt ( (uint64_t)tMatch.GetAttr ( tLoc ), false );
	}
	return tValue;
}

static bool WriteRows ( const SqlStmt_t & tStmt, const CopyPlan_t & tPlan, const ISphSchema & tSchema, const VecTraits_T<CSphMatch> & dMatches, CSphString & sError )
{
	SqlStmt_t tReplace;
	tReplace.m_eStmt = STMT_REPLACE;
	tReplace.m_sIndex = tStmt.m_sIndex;
	tReplace.m_sCluster = tStmt.m_sCluster;
	tReplace.m_dInsertSchema = tPlan.m_dColumns;
	tReplace.m_iSchemaSz = tPlan.m_dColumns.GetLength();
	tReplace.m_iRowsAffected = dMatches.GetLength();
	tReplace.m_dInsertValues.Reserve ( tReplace.m_iRowsAffected*tReplace.m_iSchemaSz );
	const Docid_e eDocid = GetDocidKind ( tStmt.m_tQuery );
	for ( const CSphMatch & tMatch : dMatches )
		ARRAY_FOREACH ( i, tPlan.m_dSource )
		{
			SqlInsert_t & tValue = tReplace.m_dInsertValues.Add();
			tValue = GetInsertValue ( tMatch, tSchema.GetAttr ( tPlan.m_dSource[i] ), eDocid );
			if ( tPlan.m_dFrom[i]!=tPlan.m_dTo[i] && !ConvertToColumnType ( tValue, tPlan.m_dTo[i], true ) )
			{
				sError = TypeMismatch ( tPlan.m_dColumns[i], tPlan.m_dFrom[i], tPlan.m_dTo[i] );
				return false;
			}
		}

	std::unique_ptr<StmtErrorReporter_i> pReporter ( CreateHttpErrorReporter() );
	sphHandleMysqlInsert ( *pReporter, tReplace );
	if ( !pReporter->IsError() )
		return true;

	sError.SetSprintf ( "Chunk insert failed: %s", pReporter->GetError() );
	return false;
}

// without LIMIT all rows are copied, so their order does not matter
static bool HasUserOrder ( const CSphQuery & tQuery )
{
	return tQuery.m_iLimit!=INT_MAX && tQuery.m_bExplicitOrderBy;
}

// what the order of the rows lacks to be the same on every page
static StrVec_t GetMissingIds ( const CSphQuery & tQuery )
{
	StrVec_t dIds;
	auto fnAdd = [&] ( const CSphString & sId )
	{
		if ( !HasUserOrder ( tQuery ) || !tQuery.m_dOrderByItems.Contains ( sId ) )
			dIds.Add ( sId );
	};

	fnAdd ( sphGetDocidName() );
	// a JOIN gives several rows with one id
	if ( !tQuery.m_sJoinIdx.IsEmpty() )
		fnAdd ( SphSprintf ( "%s.%s", tQuery.m_sJoinIdx.cstr(), sphGetDocidName() ) );

	return dIds;
}

// A KNN or a hybrid search sorts the rows which it kept by exact distances or by ranks. A page keeps other rows than the next one,
// so rows would be lost between them. The same goes for a random order. Pages also need room for the ids in ORDER BY
static bool IsReadAtOnce ( const CSphQuery & tQuery )
{
	if ( tQuery.HasKnn() || tQuery.m_bHybridSearch || ( HasUserOrder ( tQuery ) && tQuery.m_sOrderBy=="@random" ) )
		return true;

	return HasUserOrder ( tQuery ) && tQuery.m_dOrderByItems.GetLength() + GetMissingIds ( tQuery ).GetLength() > CSphMatchComparatorState::MAX_ATTRS;
}

// the query of the first page; scrolling requires the id at the end of its order
static CSphQuery MakePageQuery ( const CSphQuery & tSelect )
{
	CSphQuery tQuery = tSelect;
	StringBuilder_c sOrder ( ", " );
	if ( HasUserOrder ( tSelect ) )
		sOrder << tSelect.m_sOrderBy;
	for ( const CSphString & sId : GetMissingIds ( tSelect ) )
		sOrder.Sprintf ( "%s asc", sId.cstr() );

	sOrder.MoveTo ( tQuery.m_sOrderBy );
	tQuery.m_sSortBy = tQuery.m_sOrderBy;
	return tQuery;
}

static bool IsStopped ( CSphString & sError )
{
	if ( !session::GetKilled() && !sphInterrupted() )
		return false;

	sError = session::GetKilled() ? "query was killed" : "daemon shutdown";
	return true;
}

static bool CopyRows ( const SqlStmt_t & tStmt, const CSphVector<Column_t> & dTarget, int64_t & iTotal, int & iBatches, CSphString & sWarning, CSphString & sError )
{
	bool bAtOnce = IsReadAtOnce ( tStmt.m_tQuery );
	const bool bJoin = !tStmt.m_tQuery.m_sJoinIdx.IsEmpty();
	CSphQuery tFirst = bAtOnce ? tStmt.m_tQuery : MakePageQuery ( tStmt.m_tQuery );
	tFirst.m_uDebugFlags |= QUERY_DEBUG_NO_LOG;
	const int64_t iLimit = tFirst.m_iLimit;

	// the size of a table limits its places in the result; for the pairs of a JOIN the first run has to count them
	const bool bCountPairs = bAtOnce && bJoin && iLimit==INT_MAX;
	int64_t iPageLimit = bAtOnce && !bCountPairs ? iLimit : REPLACE_SELECT_BATCH;

	// each batch is committed by itself, or all copied rows would wait in memory for the COMMIT
	const bool bAutoCommit = session::IsAutoCommit();
	session::SetAutoCommit ( true );
	AT_SCOPE_EXIT ( [bAutoCommit] { session::SetAutoCommit ( bAutoCommit ); } );

	CSphQuery tPage = tFirst;
	CopyPlan_t tPlan;
	CSphString sPrevScroll;

	while ( true )
	{
		tPage.m_iLimit = (int)Min ( iLimit-iTotal, iPageLimit );
		tPage.m_iMaxMatches = (int)Min ( tPage.m_iOffset + iPageLimit, (int64_t)INT_MAX );
		tPage.m_bExplicitMaxMatches = true;
		if ( bAtOnce )
		{
			// a KNN search finds the rows of the same SELECT only with as many places, and keeps even more when their number is not given
			tPage.m_bExplicitMaxMatches = tFirst.m_bExplicitMaxMatches || ( bJoin && tPage.m_iMaxMatches>tFirst.m_iMaxMatches );
			tPage.m_iMaxMatches = Max ( tPage.m_iMaxMatches, tFirst.m_iMaxMatches );
		}

		SearchHandler_c tHandler ( 1, sphCreatePlainQueryParser(), QUERY_SQL, true );
		tHandler.SetQuery ( 0, tPage, nullptr );
		tHandler.SetJoinQueryOptions ( 0, tStmt.m_tJoinQueryOptions );
		tHandler.RunQueries();
		if ( IsStopped ( sError ) )
			return false;

		const AggrResult_t & tResult = tHandler.m_dAggrResults[0];
		if ( !tResult.m_iSuccesses || !tResult.m_sError.IsEmpty() )
		{
			sError = tResult.m_sError;
			return false;
		}

		// copying only a part of the rows is no success; the warning names the table or agent which failed
		if ( tResult.m_bPartial )
		{
			sError = tResult.m_sWarning;
			return false;
		}

		if ( bCountPairs && tResult.m_iTotalMatches>iPageLimit )
		{
			iPageLimit = tResult.m_iTotalMatches;
			continue;
		}

		if ( !tResult.m_sWarning.IsEmpty() )
			sWarning = tResult.m_sWarning;

		VecTraits_T<CSphMatch> dMatches;
		if ( !tResult.m_dResults.IsEmpty() )
			dMatches = tResult.m_dResults.First().m_dMatches.Slice ( tResult.m_iOffset, tResult.m_iCount );

		const bool bLast = bAtOnce || dMatches.GetLength()<tPage.m_iLimit || iTotal+dMatches.GetLength()>=iLimit;
		CSphString sScroll;
		if ( !bLast && !bJoin && !FormatScrollSettings ( tResult, tFirst, sScroll ) )
		{
			if ( iBatches )
			{
				sError.SetSprintf ( "REPLACE SELECT can not read past " INT64_FMT " rows with this ORDER BY", iTotal );
				return false;
			}

			// scrolling does not know every order, such as the one by a JSON key
			bAtOnce = true;
			iPageLimit = iLimit;
			continue;
		}

		// check the columns before the first write, even if there are no rows
		if ( !iBatches && !MakeCopyPlan ( tStmt, tResult.m_tSchema, dTarget, tPlan, sError ) )
			return false;

		for ( int iStart = 0; iStart<dMatches.GetLength(); iStart += REPLACE_SELECT_BATCH )
		{
			auto dBatch = dMatches.Slice ( iStart, REPLACE_SELECT_BATCH );
			if ( IsStopped ( sError ) || !WriteRows ( tStmt, tPlan, tResult.m_tSchema, dBatch, sError ) )
				return false;

			iTotal += dBatch.GetLength();
			++iBatches;
		}

		if ( bLast )
			return true;

		tPage = tFirst;
		// scrolling goes on after the last id, and a JOIN has more rows with that id
		if ( bJoin )
		{
			tPage.m_iOffset += (int)iTotal;
			continue;
		}

		tPage.m_iOffset = 0;

		// the same token again would read the same page again, without end
		if ( sScroll==sPrevScroll )
		{
			sError.SetSprintf ( "REPLACE SELECT can not read past " INT64_FMT " rows: the next page does not advance", iTotal );
			return false;
		}
		sPrevScroll = sScroll;

		if ( !ParseScroll ( tPage, sScroll, sError ) || !SetupScroll ( tPage, sError ) )
			return false;

		// ParseScroll replaces the settings, and the next page needs a token too
		tPage.m_tScrollSettings.m_bRequested = true;
	}
}

static void SendSummary ( RowBuffer_i & tOut, int64_t iTotal, int iBatches, int64_t tmElapsed )
{
	const float fSeconds = (float)tmElapsed / 1000000.0f;

	tOut.HeadBegin();
	tOut.HeadColumn ( "total", MYSQL_COL_LONGLONG );
	tOut.HeadColumn ( "batches", MYSQL_COL_LONGLONG );
	tOut.HeadColumn ( "batch_size", MYSQL_COL_LONGLONG );
	tOut.HeadColumn ( "duration_seconds" );
	tOut.HeadColumn ( "records_per_second" );
	tOut.HeadEnd();

	tOut.PutNumAsString ( iTotal );
	tOut.PutNumAsString ( iBatches );
	tOut.PutNumAsString ( REPLACE_SELECT_BATCH );
	tOut.PutFloatAsString ( fSeconds, "%.3f" );
	tOut.PutFloatAsString ( fSeconds>0.0f ? (float)iTotal/fSeconds : 0.0f, "%.2f" );
	if ( !tOut.Commit() )
		return;

	tOut.Eof();
}

void HandleMysqlReplaceSelect ( RowBuffer_i & tOut, const SqlStmt_t & tStmt, CSphString & sWarning )
{
	if ( !sphCheckWeCanModify ( tOut ) )
		return;

	int64_t tmStart = sphMicroTimer();
	int64_t iTotal = 0;
	int iBatches = 0;
	CSphString sError, sSelectWarning;
	CSphVector<Column_t> dTarget;
	if ( !CheckStatement ( tStmt, sError ) || !GetTargetColumns ( tStmt.m_sIndex, dTarget, sError )
		|| !CopyRows ( tStmt, dTarget, iTotal, iBatches, sSelectWarning, sError ) )
	{
		tOut.Error ( sError.cstr() );
		return;
	}

	// only now: every write resets the warning of the session
	sWarning = sSelectWarning;

	SendSummary ( tOut, iTotal, iBatches, sphMicroTimer()-tmStart );
}
