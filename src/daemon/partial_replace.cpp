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
#include "sphinxutils.h"
#include "sphinxquery/xqparser.h"
#include <cmath>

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
			sphJsonFormat ( sJson, dBlob.first, true );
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

// a number as it was given: whole numbers are kept exactly, as a float or a double would round them
struct Number_t
{
	bool		m_bInteger = false;	///< a whole number which fits 64 bits
	bool		m_bNegative = false;
	uint64_t	m_uValue = 0;		///< without the sign
	double		m_fValue = 0.0;
};

static const uint64_t INT64_MIN_MAGNITUDE = (uint64_t)INT64_MAX + 1;
// no float or double holds a number with a larger exponent
static const int MAX_EXPONENT = 10000;

static Number_t NumberFromDouble ( double fValue )
{
	Number_t tNumber;
	tNumber.m_fValue = fValue;
	const double fAbs = std::fabs ( fValue );
	if ( fValue==std::trunc ( fValue ) && fAbs<18446744073709551616.0 ) // 2^64
	{
		tNumber.m_uValue = (uint64_t)fAbs;
		tNumber.m_bNegative = fValue<0 && tNumber.m_uValue;
		tNumber.m_bInteger = !tNumber.m_bNegative || tNumber.m_uValue<=INT64_MIN_MAGNITUDE;
	}
	return tNumber;
}

static bool AddDigit ( uint64_t & uValue, int iDigit )
{
	if ( uValue>( UINT64_MAX-iDigit )/10 )
		return false;

	uValue = uValue*10 + iDigit;
	return true;
}

// a decimal number, with spaces around it at most. No hex, "inf" or "nan"
static bool StringToNumber ( const char * szValue, Number_t & tNumber )
{
	const char * p = szValue;
	while ( isspace ( (BYTE)*p ) )
		++p;

	const char * szNumber = p;
	const bool bNegative = *p=='-';
	if ( *p=='-' || *p=='+' )
		++p;

	CSphVector<BYTE> dDigits;
	int iScale = 0; // digits after the dot
	bool bDot = false;
	for ( ; isdigit ( (BYTE)*p ) || ( *p=='.' && !bDot ); ++p )
		if ( *p=='.' )
			bDot = true;
		else
		{
			dDigits.Add ( *p-'0' );
			iScale += bDot;
		}

	if ( dDigits.IsEmpty() )
		return false;

	if ( *p=='e' || *p=='E' )
	{
		++p;
		const bool bNegativeExp = *p=='-';
		if ( *p=='-' || *p=='+' )
			++p;

		if ( !isdigit ( (BYTE)*p ) )
			return false;

		int iExp = 0;
		for ( ; isdigit ( (BYTE)*p ); ++p )
			iExp = Min ( iExp*10 + *p-'0', MAX_EXPONENT );
		iScale -= bNegativeExp ? -iExp : iExp;
	}

	const char * szEnd = p;
	while ( isspace ( (BYTE)*p ) )
		++p;
	if ( *p )
		return false;

	char * pEnd = nullptr;
	tNumber = Number_t();
	tNumber.m_fValue = strtod ( szNumber, &pEnd );
	if ( pEnd!=szEnd || !std::isfinite ( tNumber.m_fValue ) )
		return false;

	while ( iScale>0 && !dDigits.IsEmpty() && !dDigits.Last() )
	{
		dDigits.Pop();
		--iScale;
	}

	if ( iScale>0 && !dDigits.IsEmpty() )
		return true; // a fraction

	uint64_t uValue = 0;
	for ( BYTE uDigit : dDigits )
		if ( !AddDigit ( uValue, uDigit ) )
			return true;

	for ( ; uValue && iScale<0; ++iScale )
		if ( !AddDigit ( uValue, 0 ) )
			return true;

	tNumber.m_uValue = uValue;
	tNumber.m_bNegative = bNegative && uValue;
	tNumber.m_bInteger = !tNumber.m_bNegative || uValue<=INT64_MIN_MAGNITUDE;
	return true;
}

static bool GetNumber ( const SqlInsert_t & tValue, Number_t & tNumber )
{
	switch ( tValue.m_iType )
	{
	case SqlInsert_t::CONST_INT:
		tNumber.m_bInteger = true;
		tNumber.m_uValue = tValue.IsNegativeInt() ? 0-(uint64_t)tValue.GetValueInt() : tValue.GetValueUint();
		tNumber.m_bNegative = tValue.IsNegativeInt() && tNumber.m_uValue;
		tNumber.m_fValue = tNumber.m_bNegative ? -(double)tNumber.m_uValue : (double)tNumber.m_uValue;
		return true;

	case SqlInsert_t::CONST_FLOAT:
		// a double of a JSON document comes with its text, as the float has not all of its digits
		if ( !tValue.m_sVal.IsEmpty() )
			return StringToNumber ( tValue.m_sVal.cstr(), tNumber );

		tNumber = NumberFromDouble ( tValue.m_fVal );
		return std::isfinite ( tValue.m_fVal );

	case SqlInsert_t::QUOTED_STRING:
		return StringToNumber ( tValue.m_sVal.scstr(), tNumber );

	default:
		return false;
	}
}

static bool IsInRange ( const Number_t & tNumber, ESphAttr eType )
{
	switch ( eType )
	{
	case SPH_ATTR_BOOL: return !tNumber.m_bNegative && tNumber.m_uValue<=1;
	case SPH_ATTR_INTEGER:
	case SPH_ATTR_TIMESTAMP:
	case SPH_ATTR_UINT32SET: return !tNumber.m_bNegative && tNumber.m_uValue<=UINT_MAX;
	default: return tNumber.m_bNegative || tNumber.m_uValue<=(uint64_t)INT64_MAX;
	}
}

// the number as a column of whole numbers takes it; false when that is not the number which was given
static bool ToColumnInteger ( Number_t tNumber, ESphAttr eType, bool bExact, int64_t & iResult )
{
	// any number but zero is true
	if ( eType==SPH_ATTR_BOOL && !bExact )
	{
		iResult = tNumber.m_fValue!=0.0;
		return true;
	}

	if ( !tNumber.m_bInteger )
	{
		if ( bExact )
			return false;

		// INSERT cuts the fraction
		tNumber = NumberFromDouble ( std::trunc ( tNumber.m_fValue ) );
		if ( !tNumber.m_bInteger )
			return false;
	}

	iResult = tNumber.m_bNegative ? (int64_t)( 0-tNumber.m_uValue ) : (int64_t)tNumber.m_uValue;
	return IsInRange ( tNumber, eType );
}

// a float holds any number but one which becomes infinity, rounded as INSERT rounds it
static bool ToColumnFloat ( const Number_t & tNumber, float & fResult )
{
	fResult = (float)tNumber.m_fValue;
	return std::isfinite ( fResult );
}

static bool ConvertToInteger ( SqlInsert_t & tValue, ESphAttr eType, bool bExact )
{
	if ( tValue.m_iType==SqlInsert_t::QUOTED_STRING )
	{
		// INSERT turns these two words into a bool itself
		if ( eType==SPH_ATTR_BOOL && ( tValue.m_sVal=="true" || tValue.m_sVal=="false" ) )
			return true;

		Number_t tNumber;
		if ( !StringToNumber ( tValue.m_sVal.scstr(), tNumber ) )
		{
			if ( eType!=SPH_ATTR_TIMESTAMP )
				return false;

			// INSERT reads a date from a string, and stores zero for what it can't read
			const int64_t iTime = GetUTC ( tValue.m_sVal );
			if ( !iTime )
				return tValue.m_sVal.Begins ( "1970-01-01" );

			// a date before 1970 or after 2106 does not fit the column
			return !bExact || ( iTime>0 && iTime<=UINT_MAX );
		}
	}

	Number_t tNumber;
	int64_t iResult = 0;
	if ( !GetNumber ( tValue, tNumber ) || !ToColumnInteger ( tNumber, eType, bExact, iResult ) )
		return false;

	const bool bNegative = tNumber.m_bNegative && eType!=SPH_ATTR_BOOL;
	tValue.m_iType = SqlInsert_t::CONST_INT;
	tValue.SetValueInt ( (uint64_t)( bNegative ? 0-(uint64_t)iResult : (uint64_t)iResult ), bNegative );
	tValue.m_sVal = "";
	return true;
}

static bool ConvertToFloat ( SqlInsert_t & tValue )
{
	Number_t tNumber;
	float fValue = 0.0f;
	if ( !GetNumber ( tValue, tNumber ) || !ToColumnFloat ( tNumber, fValue ) )
		return false;

	tValue.m_iType = SqlInsert_t::CONST_FLOAT;
	tValue.m_fVal = fValue;
	tValue.m_sVal = "";
	return true;
}

static bool ConvertToString ( SqlInsert_t & tValue )
{
	char sNumber[64];
	switch ( tValue.m_iType )
	{
	case SqlInsert_t::QUOTED_STRING:
		return true;

	case SqlInsert_t::CONST_INT:
		// a large number of a JSON document comes with its text
		if ( !tValue.m_sVal.IsEmpty() )
			break;

		if ( tValue.IsNegativeInt() )
			snprintf ( sNumber, sizeof(sNumber), INT64_FMT, tValue.GetValueInt() );
		else
			snprintf ( sNumber, sizeof(sNumber), UINT64_FMT, tValue.GetValueUint() );
		tValue.m_sVal = sNumber;
		break;

	case SqlInsert_t::CONST_FLOAT:
		if ( tValue.m_sVal.IsEmpty() )
		{
			sphPrintShortest ( sNumber, sizeof(sNumber), tValue.m_fVal, true );
			tValue.m_sVal = sNumber;
		}
		break;

	case SqlInsert_t::CONST_MVA:
		// an array of a JSON request keeps its text
		if ( tValue.m_sVal.IsEmpty() )
		{
			StringBuilder_c sList ( "," );
			for ( const AttrValue_t & tElem : *tValue.m_pVals )
			{
				if ( tElem.m_bFloat )
					sphPrintShortest ( sNumber, sizeof(sNumber), tElem.m_fValue, true );
				else
					snprintf ( sNumber, sizeof(sNumber), INT64_FMT, tElem.m_iValue );
				// as a pointer: an array would be appended with all of its bytes
				sList << (const char *)sNumber;
			}
			tValue.m_sVal = sList.cstr();
		}
		break;

	default:
		return false;
	}

	tValue.m_iType = SqlInsert_t::QUOTED_STRING;
	tValue.m_pVals = nullptr;
	return true;
}

// numbers may come as one of them or as a list in a string, like "1,2", "(1,2)" or "[1,2]"
static bool ConvertToList ( SqlInsert_t & tValue, ESphAttr eType, bool bExact )
{
	const bool bFloats = eType==SPH_ATTR_FLOAT_VECTOR;
	CSphVector<SqlInsert_t> dNumbers;
	switch ( tValue.m_iType )
	{
	case SqlInsert_t::CONST_INT:
	case SqlInsert_t::CONST_FLOAT:
		dNumbers.Add ( tValue );
		break;

	case SqlInsert_t::QUOTED_STRING:
	{
		CSphString sList = tValue.m_sVal;
		sList.Trim();
		const int iLen = sList.Length();
		if ( iLen>1 && ( ( sList.cstr()[0]=='(' && sList.cstr()[iLen-1]==')' ) || ( sList.cstr()[0]=='[' && sList.cstr()[iLen-1]==']' ) ) )
			sList = sList.SubString ( 1, iLen-2 );

		for ( const CSphString & sNumber : sphSplit ( sList.cstr(), "," ) )
		{
			SqlInsert_t & tElem = dNumbers.Add();
			tElem.m_iType = SqlInsert_t::QUOTED_STRING;
			tElem.m_sVal = sNumber;
		}
		break;
	}

	case SqlInsert_t::CONST_MVA:
		if ( bFloats && tValue.m_pVals )
			return tValue.m_pVals->all_of ( [] ( const AttrValue_t & tElem ) { return std::isfinite ( tElem.m_fValue ); } );

		// () has no values at all
		if ( !tValue.m_pVals )
			return true;

		return tValue.m_pVals->all_of ( [eType, bExact] ( const AttrValue_t & tElem )
		{
			Number_t tNumber = NumberFromDouble ( tElem.m_fValue );
			if ( !tElem.m_bFloat )
			{
				SqlInsert_t tInteger;
				tInteger.m_iType = SqlInsert_t::CONST_INT;
				tInteger.SetValueInt ( tElem.m_iValue );
				GetNumber ( tInteger, tNumber );
			}
			int64_t iResult = 0;
			return ToColumnInteger ( tNumber, eType, bExact, iResult );
		});

	default:
		return false;
	}

	AttrValues_p pValues { new RefcountedVector_c<AttrValue_t> };
	for ( SqlInsert_t & tElem : dNumbers )
	{
		if ( bFloats )
		{
			if ( !ConvertToFloat ( tElem ) )
				return false;

			pValues->Add ( { (int64_t)tElem.m_fVal, tElem.m_fVal, true } );
			continue;
		}

		if ( !ConvertToInteger ( tElem, eType, bExact ) )
			return false;

		pValues->Add ( { tElem.GetValueInt(), (float)tElem.GetValueInt(), false } );
	}

	tValue.m_iType = SqlInsert_t::CONST_MVA;
	tValue.m_pVals = pValues;
	tValue.m_sVal = "";
	return true;
}

bool ConvertToColumnType ( SqlInsert_t & tValue, ESphAttr eType, bool bExact )
{
	if ( tValue.m_iType==SqlInsert_t::TOK_NULL )
		return true;

	const bool bEmptyString = tValue.m_iType==SqlInsert_t::QUOTED_STRING && tValue.m_sVal.IsEmpty();
	switch ( eType )
	{
	case SPH_ATTR_INTEGER:
	case SPH_ATTR_BIGINT:
	case SPH_ATTR_BOOL:
	case SPH_ATTR_TIMESTAMP:
	case SPH_ATTR_FLOAT:
		// imported data has empty strings where a number is not known
		if ( bEmptyString )
		{
			tValue.m_iType = SqlInsert_t::CONST_INT;
			tValue.SetValueInt ( 0 );
			return true;
		}

		if ( eType!=SPH_ATTR_FLOAT )
			return ConvertToInteger ( tValue, eType, bExact );

		return ConvertToFloat ( tValue );

	case SPH_ATTR_NONE:
	case SPH_ATTR_STRING:
	case SPH_ATTR_STRINGPTR:
		return ConvertToString ( tValue );

	case SPH_ATTR_JSON:
	case SPH_ATTR_JSON_PTR:
	{
		// the text of an array of numbers is a JSON value too
		if ( tValue.m_iType==SqlInsert_t::CONST_MVA )
			return !tValue.m_sVal.IsEmpty();

		if ( tValue.m_iType!=SqlInsert_t::QUOTED_STRING )
			return false;

		if ( bEmptyString )
			return true;

		// the parser writes into its input
		CSphString sJson = tValue.m_sVal;
		CSphVector<BYTE> dParsed;
		CSphString sError;
		return sphJsonParse ( dParsed, const_cast<char *> ( sJson.cstr() ), false, false, true, sError );
	}

	case SPH_ATTR_UINT32SET:
	case SPH_ATTR_UINT32SET_PTR:
		return ConvertToList ( tValue, SPH_ATTR_UINT32SET, bExact );

	case SPH_ATTR_INT64SET:
	case SPH_ATTR_INT64SET_PTR:
		return ConvertToList ( tValue, SPH_ATTR_INT64SET, bExact );

	case SPH_ATTR_FLOAT_VECTOR:
	case SPH_ATTR_FLOAT_VECTOR_PTR:
		return ConvertToList ( tValue, SPH_ATTR_FLOAT_VECTOR, bExact );

	default:
		// the insert checks the rest
		return true;
	}
}

// the values of the SET list, each as the type of its column
static bool ConvertSetValues ( const CSphSchema & tSchema, SqlStmt_t & tReplace, CSphString & sError )
{
	ARRAY_FOREACH ( i, tReplace.m_dInsertSchema )
	{
		const char * szColumn = tReplace.m_dInsertSchema[i].cstr();
		const CSphColumnInfo * pAttr = tSchema.GetAttr ( szColumn );
		if ( tReplace.m_dInsertSchema[i]==sphGetDocidName() || ( !pAttr && tSchema.GetFieldIndex ( szColumn )<0 ) )
			continue;

		SqlInsert_t & tValue = tReplace.m_dInsertValues[i];
		// the insert reports a list written in SQL for a column which takes none
		const ESphAttr eType = pAttr ? pAttr->m_eAttrType : SPH_ATTR_NONE;
		const bool bList = eType==SPH_ATTR_UINT32SET || eType==SPH_ATTR_INT64SET || eType==SPH_ATTR_FLOAT_VECTOR;
		if ( tValue.m_iType==SqlInsert_t::CONST_MVA && tValue.m_sVal.IsEmpty() && !bList )
			continue;

		if ( !ConvertToColumnType ( tValue, eType, false ) )
		{
			sError.SetSprintf ( "value of column '%s' can't be converted to the type of the column", szColumn );
			return false;
		}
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
	if ( !ConvertSetValues ( tSchema, tReplace, sError ) )
	{
		tOut.ErrorEx ( EMYSQL_ERR::PARSE_ERROR, sError.cstr() );
		return;
	}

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
