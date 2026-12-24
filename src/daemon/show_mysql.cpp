//
// Copyright (c) 2017-2026, Manticore Software LTD (https://manticoresearch.com)
// All rights reserved
//
// This program is free software; you can redistribute it and/or modify
// it under the terms of the GNU General Public License. You should have
// received a copy of the GPL license along with this program; if you
// did not, you can find it at http://www.gnu.org
//

#include "show_mysql.h"

#include "information_schema.h"

#include "columnarlib.h"
#include "knnlib.h"
#include "searchdbuddy.h"
#include "secondarylib.h"
#include "sphinx.h"

void HandleShowVersion ( RowBuffer_i & tOut )
{
	struct Component_t
	{
		const char * m_szTitle;
		const char * m_szName;
		const char * m_szVersion;
	};

	const Component_t dComponents[] =
	{
		{ "Columnar", "columnar", GetColumnarVersionStr() },
		{ "Secondary", "secondary", GetSecondaryVersionStr() },
		{ "Knn", "knn", GetKNNVersionStr() },
		{ "Embeddings", "embeddings", GetKNNEmbeddingsVersionStr() },
		{ "Buddy", "buddy", GetBuddyVersion() }
	};

	tOut.HeadTuplet ( "Component", "Version" );
	tOut.DataTuplet ( "Daemon", szMANTICORE_VERSION );
	for ( const auto & tComponent : dComponents )
		if ( tComponent.m_szVersion )
			tOut.DataTupletf ( tComponent.m_szTitle, "%s %s", tComponent.m_szName, tComponent.m_szVersion );
	tOut.Eof();
}


void HandleShowEngines ( RowBuffer_i & tOut )
{
	tOut.HeadOfStrings ( { "Engine", "Support", "Comment", "Transactions", "XA", "Savepoints" } );
	// clients know MySQL engines only
	for ( const char * szValue : { "MyISAM", "DEFAULT", "MyISAM storage engine", "NO", "NO", "NO" } )
		tOut.PutString ( szValue );
	tOut.Commit();
	tOut.Eof();
}


void HandleShowCharset ( RowBuffer_i & tOut )
{
	tOut.HeadBegin();
	tOut.HeadColumn ( "Charset" );
	tOut.HeadColumn ( "Description" );
	tOut.HeadColumn ( "Default collation" );
	tOut.HeadColumn ( "Maxlen", MYSQL_COL_LONGLONG );
	tOut.HeadEnd();

	tOut.PutString ( "utf8mb4" );
	tOut.PutString ( "UTF-8 Unicode" );
	tOut.PutString ( "utf8mb4_0900_ai_ci" );
	tOut.PutInt64 ( 4 );
	tOut.Commit();
	tOut.Eof();
}


// Manticore has one database, but clients may ask for any
static const char * GetShownDbName ( const SqlStmt_t & tStmt )
{
	return tStmt.m_sShowDb.IsEmpty() ? "Manticore" : tStmt.m_sShowDb.cstr();
}


void HandleShowFullTables ( RowBuffer_i & tOut, const SqlStmt_t & tStmt )
{
	CSphString sNameColumn;
	sNameColumn.SetSprintf ( "Tables_in_%s", GetShownDbName ( tStmt ) );
	if ( !tStmt.m_sShowWhereColumn.IsEmpty() && strcasecmp ( tStmt.m_sShowWhereColumn.cstr(), sNameColumn.cstr() )!=0 )
	{
		tOut.ErrorEx ( "unknown column '%s' in WHERE of SHOW FULL TABLES", tStmt.m_sShowWhereColumn.cstr() );
		return;
	}

	CheckLike tLike ( tStmt.m_sStringParam.cstr() );
	tOut.HeadTuplet ( sNameColumn.cstr(), "Table_type" );
	for ( const auto & tTable : GetVisibleTables ( false ) )
	{
		if ( !tLike.Match ( tTable.m_sShownName.cstr() ) )
			continue;

		if ( !tStmt.m_sShowWhereColumn.IsEmpty() && !tStmt.m_dCallStrings.Contains ( tTable.m_sShownName ) )
			continue;

		if ( !tOut.DataTuplet ( tTable.m_sShownName.cstr(), "BASE TABLE" ) )
			break;
	}
	tOut.Eof();
}


void HandleShowOpenTables ( RowBuffer_i & tOut, const SqlStmt_t & tStmt )
{
	tOut.HeadBegin();
	tOut.HeadColumn ( "Database" );
	tOut.HeadColumn ( "Table" );
	tOut.HeadColumn ( "In_use", MYSQL_COL_LONGLONG );
	tOut.HeadColumn ( "Name_locked", MYSQL_COL_LONGLONG );
	tOut.HeadEnd();

	CheckLike tLike ( tStmt.m_sStringParam.cstr() );
	for ( const auto & tTable : GetVisibleTables ( false ) )
	{
		if ( !tLike.Match ( tTable.m_sShownName.cstr() ) )
			continue;

		tOut.PutString ( "Manticore" );
		tOut.PutString ( tTable.m_sShownName );
		tOut.PutInt64 ( 0 );
		tOut.PutInt64 ( 0 );
		if ( !tOut.Commit() )
			break;
	}
	tOut.Eof();
}


// MySQL tools want this shape; Manticore keeps none of these figures
void HandleShowTableStatus ( RowBuffer_i & tOut, const SqlStmt_t & tStmt )
{
	const int64_t MYSQL_MAX_DATA_LENGTH = 2533274790395903LL;

	tOut.HeadBegin();
	tOut.HeadColumn ( "Name" );
	tOut.HeadColumn ( "Engine" );
	tOut.HeadColumn ( "Version", MYSQL_COL_LONGLONG );
	tOut.HeadColumn ( "Row_format" );
	for ( const char * szColumn : { "Rows", "Avg_row_length", "Data_length", "Max_data_length", "Index_length", "Data_free", "Auto_increment" } )
		tOut.HeadColumn ( szColumn, MYSQL_COL_LONGLONG );
	for ( const char * szColumn : { "Create_time", "Update_time", "Check_time", "Collation", "Checksum", "Create_options", "Comment" } )
		tOut.HeadColumn ( szColumn );
	tOut.HeadEnd();

	CheckLike tLike ( tStmt.m_sStringParam.cstr() );
	// FROM names the database for all of its tables, or one table
	const char * szFrom = tStmt.m_sShowDb.scstr();
	const bool bAll = strcasecmp ( szFrom, "manticore" )==0;
	for ( const auto & tTable : GetVisibleTables ( false ) )
	{
		if ( !bAll && ( IsInformationSchema ( tStmt.m_sShowDb ) || ( strcasecmp ( szFrom, tTable.m_sName.cstr() ) && strcasecmp ( szFrom, tTable.m_sShownName.cstr() ) ) ) )
			continue;

		if ( !tLike.Match ( tTable.m_sShownName.cstr() ) )
			continue;

		tOut.PutString ( tTable.m_sShownName );
		tOut.PutString ( "MyISAM" );
		tOut.PutInt64 ( 10 );
		tOut.PutString ( "Dynamic" );
		for ( int64_t iValue : { int64_t(0), int64_t(0), int64_t(0), MYSQL_MAX_DATA_LENGTH, int64_t(0), int64_t(0), int64_t(1) } )
			tOut.PutInt64 ( iValue );
		tOut.PutNULL(); // Create_time
		tOut.PutNULL(); // Update_time
		tOut.PutNULL(); // Check_time
		tOut.PutString ( "utf8mb4_0900_ai_ci" );
		tOut.PutNULL(); // Checksum
		tOut.PutString ( "" );
		tOut.PutString ( "" );
		if ( !tOut.Commit() )
			break;
	}
	tOut.Eof();
}


void SendFullColumns ( RowBuffer_i & tOut, const VectorLike & dFields )
{
	tOut.HeadOfStrings ( { "Field", "Type", "Collation", "Null", "Key", "Default", "Extra", "Privileges", "Comment" } );

	const int iStride = dFields.Header().GetLength();
	for ( int i = 0; i<dFields.GetLength(); i+=iStride )
	{
		tOut.PutString ( dFields[i] );
		tOut.PutString ( dFields[i+1] );
		tOut.PutString ( "" );
		tOut.PutString ( "NO" );
		tOut.PutString ( "" );
		tOut.PutNULL();
		tOut.PutString ( "" );
		tOut.PutString ( "" );
		tOut.PutString ( "" );
		if ( !tOut.Commit() )
			break;
	}
	tOut.Eof();
}


bool FilterShowVariables ( VectorLike & dVariables, const SqlStmt_t & tStmt, CSphString & sError )
{
	if ( tStmt.m_sShowWhereColumn.IsEmpty() )
		return true;

	const int STRIDE = 2; // Variable_name, Value
	int iColumn = 0;
	if ( strcasecmp ( tStmt.m_sShowWhereColumn.cstr(), "Value" )==0 )
		iColumn = 1;
	else if ( strcasecmp ( tStmt.m_sShowWhereColumn.cstr(), "Variable_name" )!=0 )
	{
		sError.SetSprintf ( "unknown column '%s' in WHERE of SHOW VARIABLES", tStmt.m_sShowWhereColumn.cstr() );
		return false;
	}

	int iKept = 0;
	for ( int i = 0; i<dVariables.GetLength(); i+=STRIDE )
		if ( tStmt.m_dCallStrings.Contains ( dVariables[i+iColumn] ) )
			for ( int j = 0; j<STRIDE; ++j )
				dVariables[iKept++] = dVariables[i+j];
	dVariables.Resize ( iKept );
	return true;
}
