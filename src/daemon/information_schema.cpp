//
// Copyright (c) 2017-2026, Manticore Software LTD (https://manticoresearch.com)
// All rights reserved
//
// This program is free software; you can redistribute it and/or modify
// it under the terms of the GNU General Public License. You should have
// received a copy of the GPL license along with this program; if you
// did not, you can find it at http://www.gnu.org
//

#include "information_schema.h"

#include "show_mysql.h"

struct SchemaColumn_t
{
	const char *		m_szName;
	MysqlColumnType_e	m_eType = MYSQL_COL_STRING;
};

using SchemaRows_fn = void (*) ( RowBuffer_i & tOut, const VecTraits_T<VisibleTable_t> & dTables );

struct SchemaTable_t
{
	const char *					m_szName;
	std::vector<SchemaColumn_t>		m_dColumns;
	SchemaRows_fn					m_fnRows = nullptr;	// nullptr: a probe-only table, Manticore has nothing to put in it
	std::vector<const char *>		m_dStar = {};		// columns of 'SELECT *', all columns if empty
};

static const int MAX_SCHEMA_ROWS = 100000;	// every column of every table is one row
static const char * DEFAULT_CHARSET = "utf8mb4";
static const char * DEFAULT_TABLE_COLLATION = "utf8mb4_general_ci";


// the engine which SHOW CREATE TABLE names; MySQL clients know MyISAM otherwise
static const char * TableEngine ( const CSphString & sTable )
{
	auto pServed = GetServed ( sTable );
	if ( !pServed )
		return "MyISAM";

	switch ( RIdx_c ( pServed )->GetSettings().m_eEngine )
	{
	case AttrEngine_e::COLUMNAR: return "COLUMNAR";
	case AttrEngine_e::ROWWISE: return "ROWWISE";
	default: return "MyISAM";
	}
}


static void TablesRows ( RowBuffer_i & tOut, const VecTraits_T<VisibleTable_t> & dTables )
{
	for ( const auto & tTable : dTables )
	{
		tOut.PutString ( "def" );
		tOut.PutString ( "Manticore" );
		tOut.PutString ( tTable.m_sShownName );
		tOut.PutString ( "BASE TABLE" );
		tOut.PutString ( TableEngine ( tTable.m_sName ) );
		tOut.PutNumAsString ( 10 );
		tOut.PutString ( "Dynamic" );
		// rows, lengths and auto increment are not tracked
		for ( int i = 0; i<7; ++i )
			tOut.PutNumAsString ( 0 );
		tOut.PutString ( "" ); // create_time
		tOut.PutString ( "" ); // update_time
		tOut.PutString ( "" ); // check_time
		tOut.PutString ( DEFAULT_TABLE_COLLATION );
		tOut.PutString ( "" ); // checksum
		tOut.PutString ( "" ); // create_options
		tOut.PutString ( "" ); // table_comment
		if ( !tOut.Commit() )
			break;
	}
}


// data_type and column_type hold names which MySQL clients know; DESCRIBE keeps the names of Manticore
static CSphString MysqlTypeName ( const CSphString & sType )
{
	if ( sType=="string" || sType=="uuid" )
		return "varchar";
	if ( sType=="mva" || sType=="mva64" || sType=="float_vector" || sType=="float_vector_array" )
		return "text";
	if ( sType.Begins ( "uint" ) ) // also the bit fields, 'uint:4'
		return "int unsigned";
	return sType;
}


static void ColumnsRows ( RowBuffer_i & tOut, const VecTraits_T<VisibleTable_t> & dTables )
{
	for ( const auto & tTable : dTables )
	{
		VectorLike dColumns ( 0 );
		if ( !DescribeTableColumns ( dColumns, tTable.m_sName ) )
			continue;

		const int iStride = dColumns.Header().GetLength();
		for ( int i = 0; i<dColumns.GetLength(); i+=iStride )
		{
			tOut.PutString ( "def" );
			tOut.PutString ( "Manticore" );
			tOut.PutString ( tTable.m_sShownName );
			tOut.PutString ( dColumns[i] );
			tOut.PutNumAsString ( i/iStride+1 );
			const CSphString sType = MysqlTypeName ( dColumns[i+1] );
			tOut.PutString ( "NULL" ); // column_default
			tOut.PutString ( "YES" );
			tOut.PutString ( sType ); // data_type
			tOut.PutString ( sType ); // column_type
			tOut.PutString ( "" ); // column_key
			tOut.PutString ( "" ); // extra
			tOut.PutString ( "" ); // generation_expression
			tOut.PutString ( DEFAULT_CHARSET );
			tOut.PutString ( DEFAULT_TABLE_COLLATION );
			tOut.PutString ( "" ); // column_comment
			// the standard columns about which Manticore has nothing to say, spelled as column_default is
			for ( int j = 0; j<7; ++j )
				tOut.PutString ( "NULL" );
			if ( !tOut.Commit() )
				return;
		}
	}
}


static void SchemataRows ( RowBuffer_i & tOut, const VecTraits_T<VisibleTable_t> & )
{
	for ( const char * szSchema : { "information_schema", "Manticore" } )
	{
		tOut.PutString ( "def" );
		tOut.PutString ( szSchema );
		tOut.PutString ( DEFAULT_CHARSET );
		tOut.PutString ( DEFAULT_TABLE_COLLATION );
		if ( !tOut.Commit() )
			break;
	}
}


static const std::vector<SchemaTable_t> & GetSchemaTables()
{
	const auto LL = MYSQL_COL_LONGLONG;
	static const std::vector<SchemaTable_t> dTables =
	{
		{ "column_statistics", { { "schema_name" }, { "table_name" }, { "column_name" }, { "histogram" } } },
		{ "columns", { { "table_catalog" }, { "table_schema" }, { "table_name" }, { "column_name" }, { "ordinal_position", LL }, { "column_default" }, { "is_nullable" },
			{ "data_type" }, { "column_type" }, { "column_key" }, { "extra" }, { "generation_expression" }, { "character_set_name" }, { "collation_name" }, { "column_comment" },
			{ "character_maximum_length" }, { "character_octet_length" }, { "numeric_precision" }, { "numeric_scale" }, { "datetime_precision" }, { "privileges" }, { "srs_id" } },
			ColumnsRows, { "column_name", "column_type", "data_type" } },
		{ "events", { { "event_catalog" }, { "event_schema" }, { "event_name" }, { "definer" }, { "event_type" }, { "status" } } },
		{ "files", { { "file_id", LL }, { "file_name" }, { "file_type" }, { "tablespace_name" }, { "logfile_group_name" }, { "engine" }, { "extra" } } },
		{ "key_column_usage", { { "constraint_schema" }, { "constraint_name" }, { "table_schema" }, { "table_name" }, { "column_name" }, { "ordinal_position", LL },
			{ "referenced_table_schema" }, { "referenced_table_name" }, { "referenced_column_name" } } },
		{ "partitions", { { "table_schema" }, { "table_name" }, { "partition_name" }, { "partition_method" }, { "partition_expression" } } },
		{ "plugins", { { "plugin_name" }, { "plugin_version" }, { "plugin_status" }, { "plugin_type" } } },
		{ "referential_constraints", { { "constraint_schema" }, { "constraint_name" }, { "table_name" }, { "referenced_table_name" }, { "update_rule" }, { "delete_rule" } } },
		{ "routines", { { "routine_schema" }, { "routine_name" }, { "routine_type" }, { "data_type" }, { "routine_definition" } } },
		{ "schemata", { { "catalog_name" }, { "schema_name" }, { "default_character_set_name" }, { "default_collation_name" } }, SchemataRows },
		{ "statistics", { { "table_schema" }, { "table_name" }, { "non_unique", LL }, { "index_name" }, { "seq_in_index", LL }, { "column_name" }, { "index_type" } } },
		{ "tables", { { "table_catalog" }, { "table_schema" }, { "table_name" }, { "table_type" }, { "engine" }, { "version", LL }, { "row_format" }, { "table_rows", LL },
			{ "avg_row_length", LL }, { "data_length", LL }, { "max_data_length", LL }, { "index_length", LL }, { "data_free", LL }, { "auto_increment", LL },
			{ "create_time" }, { "update_time" }, { "check_time" }, { "table_collation" }, { "checksum" }, { "create_options" }, { "table_comment" } },
			TablesRows, { "table_type", "table_name", "table_schema" } },
		{ "triggers", { { "trigger_schema" }, { "trigger_name" }, { "event_manipulation" }, { "event_object_table" }, { "action_statement" }, { "action_timing" } } },
		{ "views", { { "table_schema" }, { "table_name" }, { "view_definition" }, { "definer" } } }
	};
	return dTables;
}


static void FeedSchemaTable ( RowBuffer_i & tOut, const SchemaTable_t & tTable, const VecTraits_T<VisibleTable_t> & dTables )
{
	tOut.HeadBegin();
	for ( const auto & tColumn : tTable.m_dColumns )
		tOut.HeadColumn ( tColumn.m_szName, tColumn.m_eType );
	if ( !tOut.HeadEnd() )
		return;

	tTable.m_fnRows ( tOut, dTables );
	tOut.Eof();
}


static void AddDefaultDirection ( CSphString & sClause )
{
	if ( sClause.IsEmpty() || sClause.Begins ( "@groupby" ) )
		return;

	StrVec_t dItems;
	sphSplit ( dItems, sClause.cstr(), "," );
	StringBuilder_c sResult ( ", " );
	for ( CSphString & sItem : dItems )
	{
		sItem.Trim();
		CSphString sLower = sItem;
		sLower.ToLower();
		if ( !sLower.Ends ( " asc" ) && !sLower.Ends ( " desc" ) )
			sItem.SetSprintf ( "%s asc", sItem.cstr() );
		sResult << sItem;
	}
	sClause = sResult.cstr();
}


// Virtual tables have an internal 'id' column which MySQL tables do not have, so '*' is expanded to the real columns.
// MySQL names these columns in upper case, so does the header for the columns and expressions without an alias
static void PrepareSchemaQuery ( CSphQuery & tQuery, const SchemaTable_t & tTable )
{
	CSphVector<CSphQueryItem> dItems;
	for ( CSphQueryItem & tItem : tQuery.m_dItems )
		if ( tItem.m_sExpr!="*" )
		{
			if ( tItem.m_sAlias==tItem.m_sExpr && !tItem.m_sExpr.Begins ( "'" ) )
				tItem.m_sAlias.ToUpper();
			dItems.Add ( tItem );
			continue;
		}

	auto fnAddColumn = [&dItems] ( const char * szColumn )
	{
		CSphQueryItem & tItem = dItems.Add();
		tItem.m_sExpr = szColumn;
		tItem.m_sAlias = szColumn;
	};

	if ( tQuery.m_dItems.any_of ( [] ( const CSphQueryItem & tItem ) { return tItem.m_sExpr=="*"; } ) )
	{
		if ( tTable.m_dStar.empty() )
			for ( const auto & tColumn : tTable.m_dColumns )
				fnAddColumn ( tColumn.m_szName );
		else
			for ( const char * szColumn : tTable.m_dStar )
				fnAddColumn ( szColumn );
	}

	tQuery.m_dItems.SwapData ( dItems );

	// MySQL returns all rows unless there is LIMIT
	if ( !tQuery.m_bExplicitLimit )
		tQuery.m_iLimit = MAX_SCHEMA_ROWS;
	if ( !tQuery.m_bExplicitMaxMatches )
		tQuery.m_iMaxMatches = MAX_SCHEMA_ROWS;

	// MySQL sorts ascending unless told otherwise, the daemon wants it said
	if ( tQuery.m_bExplicitOrderBy )
		for ( CSphString * pClause : { &tQuery.m_sSortBy, &tQuery.m_sGroupSortBy } )
			AddDefaultDirection ( *pClause );

	// COUNT(DISTINCT) without GROUP BY fails with the default order of groups
	if ( tQuery.m_sGroupBy.IsEmpty() && tQuery.m_dItems.any_of ( [] ( const CSphQueryItem & tItem ) { return tItem.m_sExpr=="@distinct"; } ) )
		tQuery.m_sGroupSortBy = tQuery.m_sOrderBy;

	// 'FROM information_schema.tables t WHERE t.table_schema=...': no column has a dot in its name
	for ( CSphFilterSettings & tFilter : tQuery.m_dFilters )
	{
		// LIKE is the expression regex(column,'pattern'): only the column can have an alias, the pattern has its own dots
		const char * szName = tFilter.m_sAttrName.scstr();
		const int iColumn = tFilter.m_sAttrName.Begins ( "regex(" ) ? 6 : 0;
		const int iEnd = iColumn ? int ( strchr ( szName, ',' ) - szName ) : tFilter.m_sAttrName.Length();
		int iDot = iEnd-1;
		while ( iDot>=iColumn && szName[iDot]!='.' )
			--iDot;

		if ( iDot>=iColumn )
		{
			CSphString sName;
			sName.SetSprintf ( "%.*s%s", iColumn, szName, szName+iDot+1 );
			tFilter.m_sAttrName = std::move ( sName );
		}
	}
}


// the column name as typed in the query; the parser has it in lower case
static CSphString TypedName ( const CSphString & sSelect, const CSphString & sName )
{
	CSphString sLowerSelect = sSelect;
	CSphString sLowerName = sName;
	const char * szFound = strstr ( sLowerSelect.ToLower().scstr(), sLowerName.ToLower().cstr() );
	if ( !szFound )
		return sName;

	CSphString sTyped;
	sTyped.SetBinary ( sSelect.cstr() + ( szFound - sLowerSelect.cstr() ), sName.Length() );
	return sTyped;
}


// MySQL clients probe tables which Manticore has nothing to put in, and they must not fail there.
// So the rows are not there, and only the names of the requested columns matter: nothing else of the query
// is evaluated, as it may use functions which we do not have
static std::vector<CSphString> PrepareProbeQuery ( CSphQuery & tQuery, const SchemaTable_t & tTable )
{
	std::vector<CSphString> dColumns;
	CSphVector<CSphQueryItem> dItems;
	auto fnAddColumn = [&dColumns, &dItems] ( CSphString sName )
	{
		CSphString sColumn;
		sColumn.SetSprintf ( "c%d", (int)dColumns.size() );
		dColumns.push_back ( sColumn );

		CSphQueryItem & tItem = dItems.Add();
		tItem.m_sExpr = std::move ( sColumn );
		tItem.m_sAlias = std::move ( sName );
	};

	for ( const CSphQueryItem & tItem : tQuery.m_dItems )
		if ( tItem.m_sExpr=="*" )
			for ( const auto & tColumn : tTable.m_dColumns )
				fnAddColumn ( tColumn.m_szName );
		else if ( tItem.m_sExpr=="count(*)" || tItem.m_sExpr=="@distinct" )
		{
			dItems.Add ( tItem ); // the daemon counts the rows, which makes it 0
			dItems.Last().m_sExpr = "count(*)";
			dItems.Last().m_sAlias = TypedName ( tQuery.m_sSelect, tItem.m_sAlias );
		} else
			fnAddColumn ( TypedName ( tQuery.m_sSelect, tItem.m_sAlias ) );

	tQuery.m_dItems.SwapData ( dItems );
	tQuery.m_dFilters.Reset();
	tQuery.m_dFilterTree.Reset();
	tQuery.m_sGroupBy = "";
	tQuery.m_sGroupDistinct = "";
	tQuery.m_tHaving = CSphFilterSettings();
	tQuery.m_sOrderBy = tQuery.m_sSortBy = "@weight desc";
	return dColumns;
}


static void FeedProbeTable ( RowBuffer_i & tOut, const std::vector<CSphString> & dColumns )
{
	tOut.HeadBegin();
	for ( const auto & sColumn : dColumns )
		tOut.HeadColumn ( sColumn.cstr() );
	if ( tOut.HeadEnd() )
		tOut.Eof();
}


void ParseMysqlUser ( TableFeeder_fn & fnFeed, CSphQuery & tQuery )
{
	static const SchemaTable_t tUser { "user", { { "host" }, { "user" } } };
	fnFeed = [dColumns = PrepareProbeQuery ( tQuery, tUser )] ( RowBuffer_i * pBuf ) { FeedProbeTable ( *pBuf, dColumns ); };
}


bool ParseInformationSchema ( TableFeeder_fn & fnFeed, const CSphString & sName, CSphQuery & tQuery )
{
	for ( const auto & tTable : GetSchemaTables() )
	{
		if ( !StrEqN ( FromSz ( sName.cstr()+1 ), tTable.m_szName ) )
			continue;

		if ( !tTable.m_fnRows )
		{
			fnFeed = [dColumns = PrepareProbeQuery ( tQuery, tTable )] ( RowBuffer_i * pBuf ) { FeedProbeTable ( *pBuf, dColumns ); };
			return true;
		}

		PrepareSchemaQuery ( tQuery, tTable );
		// the tables of the user are listed once, before the feeder runs
		fnFeed = [&tTable, dTables = GetVisibleTables ( false )] ( RowBuffer_i * pBuf ) { FeedSchemaTable ( *pBuf, tTable, dTables ); };
		return true;
	}
	return false;
}


void HandleShowSchemaTables ( RowBuffer_i & tOut, const SqlStmt_t & tStmt )
{
	const StrVec_t dColumns = ShowColumns ( { "Tables_in_information_schema" } );
	CSphString sError;
	if ( !CheckShowWhere ( tStmt, dColumns, "SHOW TABLES", sError ) )
	{
		tOut.Error ( sError.cstr() );
		return;
	}

	CheckLike tLike ( tStmt.m_sStringParam.cstr() );
	tOut.HeadOfStrings ( { "Tables_in_information_schema" } );
	for ( const auto & tTable : GetSchemaTables() )
	{
		CSphString sName ( tTable.m_szName );
		sName.ToUpper();
		if ( !tLike.Match ( sName.cstr() ) || !MatchShowRow ( tStmt, dColumns, ShowColumns ( { sName.cstr() } ) ) )
			continue;

		tOut.PutString ( sName );
		if ( !tOut.Commit() )
			break;
	}
	tOut.Eof();
}
