//
// Copyright (c) 2026, Manticore Software LTD (https://manticoresearch.com)
// All rights reserved
//
// This program is free software; you can redistribute it and/or modify
// it under the terms of the GNU General Public License. You should have
// received a copy of the GPL license along with this program; if you
// did not, you can find it at http://www.gnu.org
//

// Conversion of message and view values to the types of columns.
// A value is taken as text first and then read according to the column.

#include "kafka_source.h"

#include "searchdsql.h"
#include "sphinxjson.h"

static void SetIntValue ( SqlInsert_t & tValue, int64_t iValue )
{
	tValue.m_iType = SqlInsert_t::CONST_INT;
	tValue.SetValueInt ( iValue );
}

static bool IsNumber ( const CSphString & sText )
{
	const char * szText = sText.scstr();
	char * pEnd = nullptr;
	strtod ( szText, &pEnd );
	if ( pEnd==szText )
		return false;

	while ( sphIsSpace ( *pEnd ) )
		++pEnd;
	return !*pEnd;
}

// the number at the start of the text, or 0
static int64_t LeadingInt ( const CSphString & sText )
{
	char * pEnd = nullptr;
	int64_t iValue = strtoll ( sText.scstr(), &pEnd, 10 );
	if ( *pEnd=='.' || *pEnd=='e' || *pEnd=='E' )
		return (int64_t)strtod ( sText.scstr(), nullptr );
	return iValue;
}

// a list comes as "[1,2]" or "1,2"; a list with a bad element is empty
static void SetListValue ( SqlInsert_t & tValue, const CSphString & sText, bool bFloat )
{
	tValue.m_iType = SqlInsert_t::CONST_MVA;
	tValue.m_pVals = new RefcountedVector_c<AttrValue_t>;

	StrVec_t dElements;
	if ( sText.Begins ( "[" ) )
	{
		JsonObj_c tList ( sText.cstr() );
		if ( tList && tList.IsArray() )
			for ( const auto & tElement : tList )
				dElements.Add ( tElement.IsStr() ? tElement.StrVal() : tElement.AsString() );
	} else
		sphSplit ( dElements, sText.scstr(), "," );

	if ( !dElements.all_of ( IsNumber ) )
		return;

	for ( const CSphString & sElement : dElements )
	{
		float fValue = (float)strtod ( sElement.cstr(), nullptr );
		tValue.m_pVals->Add ( { bFloat ? (int64_t)fValue : LeadingInt ( sElement ), fValue, bFloat } );
	}
}

void SetKafkaText ( SqlInsert_t & tValue, const CSphString & sText, ESphAttr eType )
{
	switch ( eType )
	{
	case SPH_ATTR_INTEGER:
	case SPH_ATTR_BIGINT:
	case SPH_ATTR_TOKENCOUNT:
		SetIntValue ( tValue, LeadingInt ( sText ) );
		return;

	case SPH_ATTR_UINT64:
		SetIntValue ( tValue, LeadingInt ( sText ) );
		// strtoll() stops there. "1e19" may end there as well, and strtoull() would read 1
		if ( tValue.GetValueInt()==INT64_MAX && !strpbrk ( sText.scstr(), ".eE" ) )
			tValue.SetValueInt ( (uint64_t)strtoull ( sText.scstr(), nullptr, 10 ), false );
		return;

	case SPH_ATTR_BOOL:
		SetIntValue ( tValue, !sText.IsEmpty() && sText!="0" );
		return;

	case SPH_ATTR_TIMESTAMP:
		// a date is parsed by INSERT itself
		if ( sText.IsEmpty() || IsNumber ( sText ) )
		{
			SetIntValue ( tValue, LeadingInt ( sText ) );
			return;
		}
		break;

	case SPH_ATTR_FLOAT:
		tValue.m_iType = SqlInsert_t::CONST_FLOAT;
		tValue.m_fVal = (float)strtod ( sText.scstr(), nullptr );
		return;

	case SPH_ATTR_UINT32SET:
	case SPH_ATTR_INT64SET:
	case SPH_ATTR_FLOAT_VECTOR:
		SetListValue ( tValue, sText, eType==SPH_ATTR_FLOAT_VECTOR );
		return;

	default:
		break;
	}

	tValue.m_iType = SqlInsert_t::QUOTED_STRING;
	bool bBadJson = eType==SPH_ATTR_JSON && !sText.IsEmpty() && !JsonObj_c ( sText.cstr() );
	tValue.m_sVal = bBadJson ? "" : sText.scstr();
}

CSphString KafkaJsonText ( const JsonObj_c & tValue )
{
	if ( tValue.IsStr() )
		return tValue.StrVal();
	if ( tValue.IsBool() )
		return tValue.BoolVal() ? "1" : "";
	return tValue.AsString();
}

static bool IsStoredAs ( const SqlInsert_t & tValue, ESphAttr eType )
{
	switch ( eType )
	{
	case SPH_ATTR_INTEGER:
	case SPH_ATTR_BIGINT:
	case SPH_ATTR_TOKENCOUNT:
	case SPH_ATTR_TIMESTAMP:
	case SPH_ATTR_UINT64:
		return tValue.m_iType==SqlInsert_t::CONST_INT;

	case SPH_ATTR_FLOAT:
		return tValue.m_iType==SqlInsert_t::CONST_FLOAT;

	case SPH_ATTR_UINT32SET:
	case SPH_ATTR_INT64SET:
	case SPH_ATTR_FLOAT_VECTOR:
		return tValue.m_iType==SqlInsert_t::CONST_MVA;

	case SPH_ATTR_STRING:
		return tValue.m_iType==SqlInsert_t::QUOTED_STRING;

	default:
		return false;
	}
}

static CSphString InsertValueText ( const SqlInsert_t & tValue )
{
	CSphString sText;
	switch ( tValue.m_iType )
	{
	case SqlInsert_t::CONST_INT:
		if ( tValue.IsNegativeInt() )
			sText.SetSprintf ( INT64_FMT, tValue.GetValueInt() );
		else
			sText.SetSprintf ( UINT64_FMT, tValue.GetValueUint() );
		break;

	case SqlInsert_t::CONST_FLOAT:
		sText.SetSprintf ( "%.9g", tValue.m_fVal );
		break;

	case SqlInsert_t::CONST_MVA:
	{
		StringBuilder_c sList ( ",", "[", "]" );
		if ( tValue.m_pVals )
			for ( const AttrValue_t & tElement : *tValue.m_pVals )
				if ( tElement.m_bFloat )
					sList.Sprintf ( "%.9g", tElement.m_fValue );
				else
					sList.Sprintf ( "%l", tElement.m_iValue );
		sList.FinishBlocks();
		sText = sList.cstr();
		break;
	}

	case SqlInsert_t::TOK_NULL:
		break;

	default:
		return tValue.m_sVal;
	}
	return sText;
}

void ConvertKafkaValue ( SqlInsert_t & tValue, ESphAttr eType )
{
	if ( !IsStoredAs ( tValue, eType ) )
		SetKafkaText ( tValue, InsertValueText ( tValue ), eType );
}
