//
// Copyright (c) 2017-2026, Manticore Software LTD (https://manticoresearch.com)
// All rights reserved
//
// This program is free software; you can redistribute it and/or modify
// it under the terms of the GNU General Public License. You should have
// received a copy of the GPL license along with this program; if you
// did not, you can find it at http://www.gnu.org
//

#include "autoschema.h"
#include "coroutine.h"
#include "sphinxutils.h"
#include "datetime.h"
#include "json/cJSON.h"
#include "searchdaemon.h"
#include "searchdconfig.h"
#include "searchd_shard.h"
#include "client_session.h"
#include "table_name_reservation.h"
#include "auth/auth.h"
#include "auth/auth_perms.h"

static const char * AutoTypeName ( AutoType_e eType )
{
	switch ( eType )
	{
	case AutoType_e::BOOL: return "bool";
	case AutoType_e::INTEGER: return "int";
	case AutoType_e::BIGINT: return "bigint";
	case AutoType_e::FLOAT: return "float";
	case AutoType_e::TEXT: return "text";
	case AutoType_e::STRING: return "string";
	case AutoType_e::INDEXED_STRING: return "string attribute indexed";
	case AutoType_e::TIMESTAMP: return "timestamp";
	case AutoType_e::MVA: return "multi";
	case AutoType_e::MVA64: return "multi64";
	case AutoType_e::JSON: return "json";
	case AutoType_e::INDEXED_JSON: return "json secondary_index='1'";
	default: return "null";
	}
}

/// two types fit one column if some group has both; the one listed first wins
static bool MergeAutoTypes ( AutoType_e & eColumn, AutoType_e eValue )
{
	if ( eValue==AutoType_e::NONE || eValue==eColumn )
		return true;

	if ( eColumn==AutoType_e::NONE )
	{
		eColumn = eValue;
		return true;
	}

	static const std::initializer_list<AutoType_e> dGroups[] =
	{
		{ AutoType_e::INDEXED_JSON, AutoType_e::JSON, AutoType_e::MVA64, AutoType_e::MVA },
		{ AutoType_e::FLOAT, AutoType_e::BIGINT, AutoType_e::INTEGER, AutoType_e::BOOL },
		{ AutoType_e::TEXT, AutoType_e::INDEXED_STRING, AutoType_e::STRING },
		{ AutoType_e::TEXT, AutoType_e::TIMESTAMP }
	};

	for ( const auto & dGroup : dGroups )
	{
		auto pColumn = std::find ( dGroup.begin(), dGroup.end(), eColumn );
		auto pValue = std::find ( dGroup.begin(), dGroup.end(), eValue );
		if ( pColumn==dGroup.end() || pValue==dGroup.end() )
			continue;

		eColumn = *std::min ( pColumn, pValue );
		return true;
	}

	return false;
}

// int and multi are unsigned, so they cannot keep a negative number
static AutoType_e DetectIntType ( bool bNegative, uint64_t uValue )
{
	if ( bNegative )
		return AutoType_e::BIGINT;

	// an SQL insert would store the largest bigint instead of a number above its range
	if ( uValue>INT64_MAX )
		return AutoType_e::FLOAT;

	return uValue>INT_MAX ? AutoType_e::BIGINT : AutoType_e::INTEGER;
}

static bool IsEmail ( const char * szValue )
{
	while ( sphIsSpace ( *szValue ) )
		++szValue;

	const char * szEnd = szValue + strlen ( szValue );
	while ( szEnd>szValue && sphIsSpace ( szEnd[-1] ) )
		--szEnd;

	auto IsAlnum = [] ( char c ) { return ( c>='a' && c<='z' ) || ( c>='A' && c<='Z' ) || ( c>='0' && c<='9' ); };

	const char * p = szValue;
	while ( p<szEnd && ( IsAlnum(*p) || strchr ( "!#$%&'*+/=?^_`{|}~-", *p ) || ( *p=='.' && p>szValue && p[-1]!='.' ) ) )
		++p;

	if ( p==szValue || p==szEnd || *p!='@' || p[-1]=='.' )
		return false;

	// the domain is two or more dot-separated labels
	int iDots = 0;
	const char * szLabel = ++p;
	for ( ; p<=szEnd; ++p )
	{
		if ( p<szEnd && ( IsAlnum(*p) || *p=='-' ) )
			continue;

		if ( p==szLabel || *szLabel=='-' || p[-1]=='-' || ( p<szEnd && *p!='.' ) )
			return false;

		if ( p<szEnd )
			++iDots;
		szLabel = p+1;
	}

	return iDots>0;
}

/// match a prefix where 'd' stands for a digit, and skip it on success
static bool EatPattern ( const char * & szValue, const char * szPattern )
{
	const char * p = szValue;
	for ( ; *szPattern; ++szPattern, ++p )
		if ( *szPattern=='d' ? !( *p>='0' && *p<='9' ) : *p!=*szPattern )
			return false;

	szValue = p;
	return true;
}

/// the format of a date or time which a timestamp column stores as written, nullptr for any other string.
/// A space instead of 'T' would be stored as 0, and a time zone offset would be ignored
static const char * DateTimeFormat ( const char * szValue )
{
	if ( !EatPattern ( szValue, "dddd-dd-dd" ) )
		return nullptr;

	if ( !*szValue )
		return "%Y-%m-%d";

	if ( !EatPattern ( szValue, "Tdd" ) )
		return nullptr;

	if ( !*szValue )
		return "%Y-%m-%dT%H";

	if ( !EatPattern ( szValue, ":dd" ) )
		return nullptr;

	if ( !*szValue )
		return "%Y-%m-%dT%H:%M";

	if ( !EatPattern ( szValue, ":dd" ) )
		return nullptr;

	EatPattern ( szValue, ".ddd" );
	return *szValue ? nullptr : "%Y-%m-%dT%H:%M:%E*S";
}

static bool IsDateTime ( const char * szValue )
{
	const char * szFormat = DateTimeFormat ( szValue );
	time_t tTime;
	// the parse rejects dates which do not exist
	return szFormat && ParseAsLocalTime ( szFormat, szValue, tTime );
}

static bool IsJsonText ( const CSphString & sValue )
{
	int iLen = sValue.Length();
	if ( iLen<2 )
		return false;

	const char * szValue = sValue.cstr();
	bool bObject = szValue[0]=='{' && szValue[iLen-1]=='}';
	bool bArray = szValue[0]=='[' && szValue[iLen-1]==']';
	if ( !bObject && !bArray )
		return false;

	// the whole string has to be one document: '[1] see [2]' is a text
	return !JsonObj_c ( cJSON_ParseWithOpts ( szValue, nullptr, true, iLen+1 ) ).Empty();
}

static AutoType_e DetectSqlType ( const SqlInsert_t & tValue )
{
	switch ( tValue.m_iType )
	{
	case SqlInsert_t::CONST_INT: return DetectIntType ( tValue.IsNegativeInt(), tValue.IsNegativeInt() ? 0 : tValue.GetValueUint() );
	case SqlInsert_t::CONST_FLOAT: return AutoType_e::FLOAT;
	case SqlInsert_t::QUOTED_STRING:
		if ( IsJsonText ( tValue.m_sVal ) )
			return AutoType_e::JSON;
		return IsEmail ( tValue.m_sVal.scstr() ) ? AutoType_e::STRING : AutoType_e::TEXT;

	case SqlInsert_t::CONST_MVA:
	{
		AutoType_e eType = AutoType_e::MVA;
		if ( !tValue.m_pVals )
			return eType;

		for ( const auto & tItem : *tValue.m_pVals )
		{
			if ( tItem.m_bFloat )
				return AutoType_e::JSON;

			if ( tItem.m_iValue<0 || tItem.m_iValue>INT_MAX )
				eType = AutoType_e::MVA64;
		}
		return eType;
	}

	default: return AutoType_e::NONE;
	}
}

static AutoType_e DetectJsonArrayType ( const JsonObj_c & tArray )
{
	AutoType_e eType = AutoType_e::MVA;
	for ( const auto & tItem : tArray )
	{
		if ( !tItem.IsInt() && !tItem.IsUint() )
			return AutoType_e::JSON;

		if ( tItem.IsUint() || tItem.IntVal()<0 || tItem.IntVal()>INT_MAX )
			eType = AutoType_e::MVA64;
	}
	return eType;
}

// the order of checks is the order of ParseJsonInsertSource
static AutoType_e DetectJsonType ( const JsonObj_c & tValue )
{
	if ( tValue.IsNull() )
		return AutoType_e::NONE;

	if ( tValue.IsStr() )
	{
		if ( IsEmail ( tValue.SzVal() ) )
			return AutoType_e::STRING;

		return IsDateTime ( tValue.SzVal() ) ? AutoType_e::TIMESTAMP : AutoType_e::TEXT;
	}

	if ( tValue.IsDbl() )
		return AutoType_e::FLOAT;

	if ( tValue.IsInt() )
		return DetectIntType ( tValue.IntVal()<0, (uint64_t)tValue.IntVal() );

	if ( tValue.IsBool() )
		return AutoType_e::BOOL;

	// above the range of bigint. A JSON insert stores all bits of such a hash or id in a bigint, but in a float only a wrong number
	if ( tValue.IsUint() )
		return AutoType_e::BIGINT;

	if ( tValue.IsArray() )
		return DetectJsonArrayType ( tValue );

	return AutoType_e::JSON;
}

void AutoSchema_c::AddValue ( const CSphString & sName, AutoType_e eType, StringBuilder_c & sIncompatible )
{
	// a timestamp column cannot take these, so the insert into the created table would fail
	if ( sName=="@timestamp" && ( eType==AutoType_e::MVA || eType==AutoType_e::MVA64 || eType==AutoType_e::JSON ) )
	{
		sIncompatible.Sprintf ( "'%s': '%s %s',", sName.cstr(), AutoTypeName ( eType ), AutoTypeName ( AutoType_e::TIMESTAMP ) );
		return;
	}

	// these columns get their type from the name, whatever the value
	if ( sName==sphGetDocidName() )
		eType = AutoType_e::BIGINT;
	else if ( sName=="@timestamp" )
		eType = AutoType_e::TIMESTAMP;
	else if ( m_eSource==AutoSchemaSource_e::ELASTIC && ( eType==AutoType_e::TEXT || eType==AutoType_e::STRING ) )
		eType = AutoType_e::INDEXED_STRING;
	else if ( m_eSource==AutoSchemaSource_e::ELASTIC && eType==AutoType_e::JSON )
		eType = AutoType_e::INDEXED_JSON;

	int iColumn = m_dColumns.GetFirst ( [&sName] ( const Column_t & tColumn ) { return tColumn.m_sName==sName; } );
	if ( iColumn==-1 )
	{
		m_dColumns.Add ( { sName, eType } );
		return;
	}

	AutoType_e & eColumn = m_dColumns[iColumn].m_eType;
	if ( !MergeAutoTypes ( eColumn, eType ) )
		sIncompatible.Sprintf ( "'%s': '%s %s',", sName.cstr(), AutoTypeName ( eType ), AutoTypeName ( eColumn ) );
}

// only float_vector_array takes these, and it needs settings. The insert would fail and leave the just created table empty
static bool RefuseNestedVectors ( const CSphString & sName, CSphString & sError )
{
	sError.SetSprintf ( "column '%s': nested vectors need a table with a float_vector_array attribute", sName.cstr() );
	return false;
}

bool AutoSchema_c::AddRows ( const SqlStmt_t & tStmt, CSphString & sError )
{
	const StrVec_t & dColumns = tStmt.m_dInsertSchema;
	if ( dColumns.IsEmpty() )
	{
		sError = "Cannot create table with column names missing";
		return false;
	}

	ARRAY_FOREACH ( i, dColumns )
		for ( int j = i+1; j<dColumns.GetLength(); ++j )
			if ( dColumns[i]==dColumns[j] )
			{
				sError.SetSprintf ( "duplicate attribute name '%s'", dColumns[i].cstr() );
				return false;
			}

	for ( int iRow = 0; iRow<tStmt.m_iRowsAffected; ++iRow )
	{
		StringBuilder_c sIncompatible ( "; ", "Incompatible types in " );
		ARRAY_FOREACH ( i, dColumns )
		{
			const SqlInsert_t & tValue = tStmt.m_dInsertValues[iRow*dColumns.GetLength() + i];
			if ( !tValue.m_dGroupLens.IsEmpty() )
				return RefuseNestedVectors ( dColumns[i], sError );

			AddValue ( dColumns[i], DetectSqlType ( tValue ), sIncompatible );
		}

		if ( !sIncompatible.IsEmpty() )
		{
			sError = sIncompatible.cstr();
			return false;
		}
	}

	return true;
}

bool AutoSchema_c::AddDocument ( const JsonObj_c & tDoc, CSphString & sError )
{
	if ( !tDoc )
		return true;

	StringBuilder_c sIncompatible ( "; ", "Incompatible types in " );
	StrVec_t dNames;
	for ( const auto & tItem : tDoc )
	{
		CSphString sName = tItem.Name();
		sName.ToLower();
		// column names have no case, and the insert would refuse the second one
		if ( dNames.Contains ( sName ) )
		{
			sError.SetSprintf ( "column '%s' specified twice", sName.cstr() );
			return false;
		}
		dNames.Add ( sName );
		if ( tItem.IsArray() && tItem.Size() && tItem.begin().IsArray() )
			return RefuseNestedVectors ( sName, sError );

		AddValue ( sName, DetectJsonType ( tItem ), sIncompatible );
	}

	if ( sIncompatible.IsEmpty() )
		return true;

	sError = sIncompatible.cstr();
	return false;
}

void AutoSchema_c::RemoveNullColumns ( SqlStmt_t & tStmt ) const
{
	for ( const Column_t & tColumn : m_dColumns )
	{
		if ( tColumn.m_eType!=AutoType_e::NONE )
			continue;

		int iColumn = tStmt.m_dInsertSchema.GetFirst ( [&tColumn] ( const CSphString & sName ) { return sName==tColumn.m_sName; } );
		if ( iColumn==-1 )
			continue;

		tStmt.m_dInsertSchema.Remove ( iColumn );
		tStmt.m_dInsertValues.Remove ( iColumn );
		--tStmt.m_iSchemaSz;
	}
}

bool AutoSchema_c::MakeCreateTable ( CreateTableSettings_t & tCreateTable, CSphString & sError ) const
{
	// there would be nothing to insert into the new table
	if ( !m_dColumns.any_of ( [] ( const Column_t & tColumn ) { return tColumn.m_eType!=AutoType_e::NONE; } ) )
	{
		sError = "Cannot create table with column names missing";
		return false;
	}

	tCreateTable.m_bIfNotExists = true;
	tCreateTable.m_bNameQuoted = true;
	if ( m_eSource!=AutoSchemaSource_e::JSON )
		tCreateTable.m_dOpts.Add ( { "min_infix_len", "2" } );

	for ( const Column_t & tColumn : m_dColumns )
	{
		const CSphString & sName = tColumn.m_sName;
		// the document id is always there
		if ( sName==sphGetDocidName() || tColumn.m_eType==AutoType_e::NONE )
			continue;

		bool bCompatibilityName = sName=="@timestamp" || sName=="@version";
		auto eValidation = bCompatibilityName ? IdentifierValidation_e::ALLOW_LEADING_DIGIT_AND_PATH_PUNCTUATION : IdentifierValidation_e::ALLOW_LEADING_DIGIT;
		if ( !sphValidateIdentifier ( sName.cstr(), eValidation, 0, sError ) )
			return false;

		switch ( tColumn.m_eType )
		{
		case AutoType_e::BOOL: tCreateTable.AddAttr ( sName, SPH_ATTR_BOOL ); break;
		case AutoType_e::INTEGER: tCreateTable.AddAttr ( sName, SPH_ATTR_INTEGER ); break;
		case AutoType_e::BIGINT: tCreateTable.AddAttr ( sName, SPH_ATTR_BIGINT ); break;
		case AutoType_e::FLOAT: tCreateTable.AddAttr ( sName, SPH_ATTR_FLOAT ); break;
		case AutoType_e::TIMESTAMP: tCreateTable.AddAttr ( sName, SPH_ATTR_TIMESTAMP ); break;
		case AutoType_e::MVA: tCreateTable.AddAttr ( sName, SPH_ATTR_UINT32SET ); break;
		case AutoType_e::MVA64: tCreateTable.AddAttr ( sName, SPH_ATTR_INT64SET ); break;
		case AutoType_e::JSON: tCreateTable.AddAttr ( sName, SPH_ATTR_JSON ); break;
		case AutoType_e::INDEXED_JSON: tCreateTable.AddAttr ( sName, SPH_ATTR_JSON ).m_bIndexed = true; break;
		case AutoType_e::STRING: tCreateTable.AddAttr ( sName, SPH_ATTR_STRING ); break;
		case AutoType_e::INDEXED_STRING:
			tCreateTable.AddAttr ( sName, SPH_ATTR_STRING );
			tCreateTable.AddField ( sName, CSphColumnInfo::FIELD_INDEXED );
			break;
		case AutoType_e::TEXT: tCreateTable.AddField ( sName ); break;
		case AutoType_e::NONE: break;
		}
	}

	return true;
}

//////////////////////////////////////////////////////////////////////////

// whether an insert has to create its table first. An unknown name is lower-cased, as CREATE TABLE does,
// so that the next request finds the table which the first one created
bool NeedsAutoSchema ( CSphString & sIndex )
{
	// Buddy expects the daemon's own error
	if ( session::GetBuddy() || ( IsConfigless() && !IsAutoSchemaEnabled() ) || IndexIsServed ( sIndex ) )
		return false;

	sIndex.ToLower();
	// the daemon makes its own tables with the columns it reads, so an insert must not make one with other columns
	return !sIndex.Begins ( "system." ) && !IndexIsServed ( sIndex );
}

bool CreateAutoSchemaTable ( const CSphString & sIndex, const AutoSchema_c & tSchema, CSphString & sError )
{
	if ( !IsConfigless() )
	{
		sError = "Cannot create the table automatically in Plain mode. Make sure the table exists before inserting into it";
		return false;
	}

	if ( !sphCheckWeCanModify ( sError ) )
		return false;

	if ( IsAuthEnabled() && !CheckPerms ( session::GetUser(), AuthAction_e::SCHEMA, sIndex, false, sError ) )
		return false;

	CreateTableSettings_t tCreateTable;
	if ( !tSchema.MakeCreateTable ( tCreateTable, sError ) )
		return false;

	TableNameReservation_c tName;
	if ( !tName.Reserve ( sIndex, NameUse_e::CREATE, sError ) )
		return false;

	StrVec_t dWarnings;
	if ( !CheckCreateTable ( sIndex, tCreateTable, sError ) || !CreateNewIndexConfigless ( sIndex, tCreateTable, dWarnings, sError ) )
		return false;

	for ( const CSphString & sWarning : dWarnings )
		sphWarning ( "table '%s': %s", sIndex.cstr(), sWarning.cstr() );

	return true;
}

// a bad document id would fail the insert and leave the just created table empty
bool CheckAutoSchemaDocid ( const SqlStmt_t & tStmt, CSphString & sError )
{
	int iDocid = tStmt.m_dInsertSchema.GetFirst ( [] ( const CSphString & sName ) { return sName==sphGetDocidName(); } );
	if ( iDocid==-1 )
		return true;

	for ( int iRow = 0; iRow<tStmt.m_iRowsAffected; ++iRow )
	{
		uint64_t uDocid = 0;
		if ( !ConvertInsertDocId ( tStmt.m_dInsertValues[iRow*tStmt.m_iSchemaSz + iDocid], iRow, iDocid, uDocid, sError ) )
			return false;
	}

	return true;
}

bool AutoCreateTableForDocument ( SqlStmt_t & tStmt, Str_t sRequest, bool bElasticLike, CSphString & sError )
{
	// cluster writes never create tables
	if ( !tStmt.m_sCluster.IsEmpty() || !NeedsAutoSchema ( tStmt.m_sIndex ) )
		return true;

	JsonObj_c tRequest ( sRequest );
	AutoSchema_c tSchema ( bElasticLike ? AutoSchemaSource_e::ELASTIC : AutoSchemaSource_e::JSON );
	if ( !tSchema.AddDocument ( tRequest.GetItem ( "doc" ), sError ) || !CheckAutoSchemaDocid ( tStmt, sError ) || !CreateAutoSchemaTable ( tStmt.m_sIndex, tSchema, sError ) )
		return false;

	tSchema.RemoveNullColumns ( tStmt );
	return true;
}

// false means the missing table could not be created, and the error is already reported
bool AutoCreateTableForSql ( SqlStmt_t & tStmt, StmtErrorReporter_i & tOut )
{
	if ( session::GetClientSession()->m_tIndexerRtBulk.IsEnabled() || !NeedsAutoSchema ( tStmt.m_sIndex ) )
		return true;

	// 'db.first' and 'db.second' would both create the table 'db' and mix their rows in it
	if ( !tStmt.m_dStringSubkeys.IsEmpty() || !tStmt.m_tQuery.m_dStringSubkeys.IsEmpty() )
		return true;

	AutoSchema_c tSchema ( AutoSchemaSource_e::SQL );
	CSphString sError;
	// strings which look like JSON are parsed
	if ( Threads::Coro::ContinueBool ( CJSON_STACK_SIZE, [&] { return tSchema.AddRows ( tStmt, sError ); } ) )
	{
		// cluster writes never create tables
		if ( !tStmt.m_sCluster.IsEmpty() )
			return true;

		// the insert would fail in a transaction which already writes another table, leaving the new one empty
		auto * pSession = session::GetClientSession();
		if ( auto * pTxnIndex = pSession->m_tAcc.GetIndex() )
			sError.SetSprintf ( "current txn is working with another table ('%s')", pTxnIndex->GetName() );
		else if ( EnsureNoPendingShardTxn ( *pSession, sError ) && CheckAutoSchemaDocid ( tStmt, sError ) && CreateAutoSchemaTable ( tStmt.m_sIndex, tSchema, sError ) )
			return true;
	}

	tOut.Error ( "%s", sError.cstr() );
	return false;
}
