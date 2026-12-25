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

#include "auth/auth.h"
#include "auth/auth_perms.h"
#include "columnarlib.h"
#include "knnlib.h"
#include "searchdconfig.h"
#include "searchdha.h"
#include "secondarylib.h"
#include "sphinx.h"

CSphVector<VisibleTable_t> GetVisibleTables ( bool bSystem )
{
	bool bWithClusters = ClusterFlavour();
	CSphString sUser;
	CSphString sPermsError;
	bool bAuthCheck = IsAuthEnabled();
	if ( bAuthCheck )
		sUser = session::GetUser();

	CSphVector<VisibleTable_t> dTables;
	for ( auto& dPair : GetAllServedIndexes() )
	{
		if ( bSystem!=dPair.m_sName.SubString ( 0, 7 ).EqN ("system.") )
			continue;

		if ( bAuthCheck && !CheckPerms ( sUser, AuthAction_e::READ, dPair.m_sName, false, sPermsError ) )
			continue;

		if ( bWithClusters && !dPair.m_sCluster.IsEmpty ())
			dTables.Add ( { dPair.m_sName, SphSprintf ("%s:%s", dPair.m_sCluster.cstr(), dPair.m_sName.cstr()), dPair.m_eType } );
		else
			dTables.Add ( { dPair.m_sName, dPair.m_sName, dPair.m_eType } );
	}
	return dTables;
}


void SendTables ( RowBuffer_i & tOut, const CSphString & sLike, const VecTraits_T<VisibleTable_t> & dTables )
{
	// output the results
	VectorLike dTable ( sLike, { "Table", "Type" } );
	for ( const auto & tTable : dTables )
		dTable.MatchTuplet ( tTable.m_sShownName.cstr(), szIndexType ( tTable.m_eType ) );
	tOut.DataTable ( dTable );
}


bool DescribeTableColumns ( VectorLike & dOut, const CSphString & sTable )
{
	if ( auto pServed = GetServed ( sTable ) )
	{
		DescribeLocalSchema ( dOut, RIdx_c(pServed)->GetMatchSchema(), true );
		return true;
	}

	auto pDistr = GetDistr ( sTable );
	if ( !pDistr )
		return false;

	if ( auto pShard = AsShard ( pDistr.Ptr() ) )
	{
		DescribeLocalSchema ( dOut, pShard->m_tSchema, true );
		return true;
	}

	// a distributed table has the columns of its parts; only a local one can tell them without a request
	auto pLocal = pDistr->m_dLocal.IsEmpty() ? cServedIndexRefPtr_c() : GetServed ( pDistr->m_dLocal.First() );
	if ( !pLocal )
		return false;

	DescribeLocalSchema ( dOut, RIdx_c(pLocal)->GetMatchSchema(), true );
	return true;
}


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


// a comparison of one column of a SHOW reply: text as written (LIKE as everywhere in the daemon), numbers by value
static bool MatchShowValue ( const CSphString & sValue, const ShowCondition_t & tCondition )
{
	if ( !sValue.cstr() )	// NULL: no comparison is true for it
		return false;

	const ShowOp_e eOp = tCondition.m_eOp;
	if ( eOp==ShowOp_e::EQ || eOp==ShowOp_e::NE )
	{
		const bool bFound = tCondition.m_dValues.any_of ( [&sValue] ( const CSphString & sOther ) { return !strcmp ( sValue.scstr(), sOther.scstr() ); } );
		return bFound==( eOp==ShowOp_e::EQ );
	}

	const CSphString & sOther = tCondition.m_dValues.First();
	if ( eOp==ShowOp_e::LIKE || eOp==ShowOp_e::NOT_LIKE )
		return CheckLike ( sOther.scstr() ).Match ( sValue.scstr() )==( eOp==ShowOp_e::LIKE );

	char * pValueEnd = nullptr, * pOtherEnd = nullptr;
	const double fValue = strtod ( sValue.scstr(), &pValueEnd );
	const double fOther = strtod ( sOther.scstr(), &pOtherEnd );
	const bool bNumbers = *sValue.scstr() && !*pValueEnd && *sOther.scstr() && !*pOtherEnd;
	const int iCmp = bNumbers ? int ( fValue>fOther ) - int ( fValue<fOther ) : strcmp ( sValue.scstr(), sOther.scstr() );
	switch ( eOp )
	{
	case ShowOp_e::LT: return iCmp<0;
	case ShowOp_e::GT: return iCmp>0;
	case ShowOp_e::LTE: return iCmp<=0;
	default: return iCmp>=0;
	}
}


static int FindShowColumn ( const VecTraits_T<CSphString> & dColumns, const CSphString & sColumn )
{
	return dColumns.GetFirst ( [&sColumn] ( const CSphString & sName ) { return !strcasecmp ( sName.cstr(), sColumn.scstr() ); } );
}


bool CheckShowWhere ( const SqlStmt_t & tStmt, const VecTraits_T<CSphString> & dColumns, const char * szShow, CSphString & sError )
{
	for ( const auto & tCondition : tStmt.m_dShowWhere )
		if ( FindShowColumn ( dColumns, tCondition.m_sColumn )<0 )
		{
			sError.SetSprintf ( "unknown column '%s' in WHERE of %s", tCondition.m_sColumn.scstr(), szShow );
			return false;
		}
	return true;
}


// the values of the row come in the order of the columns
bool MatchShowRow ( const SqlStmt_t & tStmt, const VecTraits_T<CSphString> & dColumns, const VecTraits_T<CSphString> & dRow )
{
	bool bAll = true;
	ARRAY_FOREACH ( i, tStmt.m_dShowWhere )
	{
		const ShowCondition_t & tCondition = tStmt.m_dShowWhere[i];
		if ( tCondition.m_bOr )
		{
			if ( bAll )
				return true;
			bAll = true;
		}
		bAll = bAll && MatchShowValue ( dRow[FindShowColumn ( dColumns, tCondition.m_sColumn )], tCondition );
	}
	return bAll;
}


StrVec_t ListNamesByPrefix ( const char * szPrefix )
{
	const int iPrefix = (int)strlen ( szPrefix );
	StrVec_t dNames;
	ServedSnap_t hLocal = g_pLocalIndexes->GetHash();
	for ( const auto & tTable : *hLocal )
		if ( tTable.first.Begins ( szPrefix ) )
			dNames.Add ( tTable.first.SubString ( iPrefix, tTable.first.Length()-iPrefix ) );
	dNames.Sort();
	return dNames;
}


StrVec_t ShowColumns ( std::initializer_list<const char *> dNames )
{
	StrVec_t dColumns;
	for ( const char * szName : dNames )
		dColumns.Add ( szName );
	return dColumns;
}


// one row about a character set or a collation, if it passes LIKE (on the first column) and WHERE
static void SendOneRow ( RowBuffer_i & tOut, const SqlStmt_t & tStmt, const StrVec_t & dColumns, const StrVec_t & dRow, const char * szShow, const char * szNumber )
{
	CSphString sError;
	if ( !CheckShowWhere ( tStmt, dColumns, szShow, sError ) )
	{
		tOut.Error ( sError.cstr() );
		return;
	}

	tOut.HeadBegin();
	for ( const auto & sColumn : dColumns )
		tOut.HeadColumn ( sColumn.cstr(), sColumn==szNumber ? MYSQL_COL_LONGLONG : MYSQL_COL_STRING );
	tOut.HeadEnd();

	if ( CheckLike ( tStmt.m_sStringParam.cstr() ).Match ( dRow.First().cstr() ) && MatchShowRow ( tStmt, dColumns, dRow ) )
	{
		ARRAY_FOREACH ( i, dRow )
			if ( dColumns[i]==szNumber )
				tOut.PutInt64 ( atoll ( dRow[i].cstr() ) );
			else
				tOut.PutString ( dRow[i] );
		tOut.Commit();
	}
	tOut.Eof();
}


void HandleShowCharset ( RowBuffer_i & tOut, const SqlStmt_t & tStmt )
{
	SendOneRow ( tOut, tStmt, ShowColumns ( { "Charset", "Description", "Default collation", "Maxlen" } ),
		ShowColumns ( { "utf8mb4", "UTF-8 Unicode", "utf8mb4_0900_ai_ci", "4" } ), "SHOW CHARSET", "Maxlen" );
}


// MySQL Connector/J expects an answer to SHOW CHARACTER SET and SHOW COLLATION
void HandleShowCharacterSet ( RowBuffer_i & tOut, const SqlStmt_t & tStmt )
{
	SendOneRow ( tOut, tStmt, ShowColumns ( { "Charset", "Description", "Default collation", "Maxlen" } ),
		ShowColumns ( { "utf8", "UTF-8 Unicode", "utf8_general_ci", "3" } ), "SHOW CHARACTER SET", "" );
}


void HandleShowCollation ( RowBuffer_i & tOut, const SqlStmt_t & tStmt )
{
	SendOneRow ( tOut, tStmt, ShowColumns ( { "Collation", "Charset", "Id", "Default", "Compiled", "Sortlen" } ),
		ShowColumns ( { "utf8_general_ci", "utf8", "33", "Yes", "Yes", "1" } ), "SHOW COLLATION", "Id" );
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
	const StrVec_t dColumns = ShowColumns ( { sNameColumn.cstr(), "Table_type" } );
	CSphString sError;
	if ( !CheckShowWhere ( tStmt, dColumns, "SHOW FULL TABLES", sError ) )
	{
		tOut.Error ( sError.cstr() );
		return;
	}

	CheckLike tLike ( tStmt.m_sStringParam.cstr() );
	tOut.HeadTuplet ( sNameColumn.cstr(), "Table_type" );
	for ( const auto & tTable : GetVisibleTables ( false ) )
	{
		if ( !tLike.Match ( tTable.m_sShownName.cstr() ) || !MatchShowRow ( tStmt, dColumns, ShowColumns ( { tTable.m_sShownName.cstr(), "BASE TABLE" } ) ) )
			continue;

		if ( !tOut.DataTuplet ( tTable.m_sShownName.cstr(), "BASE TABLE" ) )
			break;
	}
	tOut.Eof();
}


void HandleShowOpenTables ( RowBuffer_i & tOut, const SqlStmt_t & tStmt )
{
	// clients also name the table column as SHOW TABLES of MySQL does
	CSphString sNameColumn;
	sNameColumn.SetSprintf ( "Tables_in_%s", GetShownDbName ( tStmt ) );
	const StrVec_t dColumns = ShowColumns ( { "Database", "Table", "In_use", "Name_locked", sNameColumn.cstr() } );
	CSphString sError;
	if ( !CheckShowWhere ( tStmt, dColumns, "SHOW OPEN TABLES", sError ) )
	{
		tOut.Error ( sError.cstr() );
		return;
	}

	tOut.HeadBegin();
	tOut.HeadColumn ( "Database" );
	tOut.HeadColumn ( "Table" );
	tOut.HeadColumn ( "In_use", MYSQL_COL_LONGLONG );
	tOut.HeadColumn ( "Name_locked", MYSQL_COL_LONGLONG );
	tOut.HeadEnd();

	CheckLike tLike ( tStmt.m_sStringParam.cstr() );
	for ( const auto & tTable : GetVisibleTables ( false ) )
	{
		const char * szName = tTable.m_sShownName.cstr();
		if ( !tLike.Match ( szName ) || !MatchShowRow ( tStmt, dColumns, ShowColumns ( { "Manticore", szName, "0", "0", szName } ) ) )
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

	const StrVec_t dColumns = ShowColumns ( { "Name", "Engine", "Version", "Row_format", "Rows", "Avg_row_length", "Data_length", "Max_data_length",
		"Index_length", "Data_free", "Auto_increment", "Create_time", "Update_time", "Check_time", "Collation", "Checksum", "Create_options", "Comment" } );
	CSphString sError;
	if ( !CheckShowWhere ( tStmt, dColumns, "SHOW TABLE STATUS", sError ) )
	{
		tOut.Error ( sError.cstr() );
		return;
	}

	CSphString sMaxDataLength;
	sMaxDataLength.SetSprintf ( INT64_FMT, MYSQL_MAX_DATA_LENGTH );

	// Version and the columns from Rows to Auto_increment
	auto fnNumber = [] ( int iColumn ) { return iColumn==2 || ( iColumn>=4 && iColumn<=10 ); };

	tOut.HeadBegin();
	ARRAY_FOREACH ( i, dColumns )
		tOut.HeadColumn ( dColumns[i].cstr(), fnNumber(i) ? MYSQL_COL_LONGLONG : MYSQL_COL_STRING );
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

		// WHERE sees the row as it is sent; a value without text is NULL
		const StrVec_t dRow = ShowColumns ( { tTable.m_sShownName.cstr(), "MyISAM", "10", "Dynamic", "0", "0", "0", sMaxDataLength.cstr(),
			"0", "0", "1", nullptr, nullptr, nullptr, "utf8mb4_0900_ai_ci", nullptr, "", "" } );
		if ( !MatchShowRow ( tStmt, dColumns, dRow ) )
			continue;

		ARRAY_FOREACH ( i, dRow )
			if ( !dRow[i].cstr() )
				tOut.PutNULL();
			else if ( fnNumber(i) )
				tOut.PutInt64 ( atoll ( dRow[i].cstr() ) );
			else
				tOut.PutString ( dRow[i] );

		if ( !tOut.Commit() )
			break;
	}
	tOut.Eof();
}


bool SendFullColumns ( RowBuffer_i & tOut, const VectorLike & dFields, const SqlStmt_t & tStmt, CSphString & sError )
{
	const StrVec_t dColumns = ShowColumns ( { "Field", "Type", "Collation", "Null", "Key", "Default", "Extra", "Privileges", "Comment" } );
	if ( !CheckShowWhere ( tStmt, dColumns, "SHOW COLUMNS", sError ) )
		return false;

	tOut.HeadOfStrings ( { "Field", "Type", "Collation", "Null", "Key", "Default", "Extra", "Privileges", "Comment" } );

	const int iStride = dFields.Header().GetLength();
	for ( int i = 0; i<dFields.GetLength(); i+=iStride )
	{
		// WHERE sees the row as it is sent; a value without text is NULL
		const StrVec_t dRow = ShowColumns ( { dFields[i].cstr(), dFields[i+1].cstr(), "", "NO", "", nullptr, "", "", "" } );
		if ( !MatchShowRow ( tStmt, dColumns, dRow ) )
			continue;

		for ( const auto & sValue : dRow )
			if ( sValue.cstr() )
				tOut.PutString ( sValue );
			else
				tOut.PutNULL();

		if ( !tOut.Commit() )
			break;
	}
	tOut.Eof();
	return true;
}


bool FilterShowTables ( CSphVector<VisibleTable_t> & dTables, const SqlStmt_t & tStmt, CSphString & sError )
{
	if ( tStmt.m_dShowWhere.IsEmpty() )
		return true;

	// MySQL names the column of names after the database
	CSphString sNameColumn;
	sNameColumn.SetSprintf ( "Tables_in_%s", GetShownDbName ( tStmt ) );
	const StrVec_t dColumns = ShowColumns ( { "Table", "Type", sNameColumn.cstr() } );
	if ( !CheckShowWhere ( tStmt, dColumns, "SHOW TABLES", sError ) )
		return false;

	CSphVector<VisibleTable_t> dMatched;
	for ( VisibleTable_t & tTable : dTables )
	{
		const char * szName = tTable.m_sShownName.cstr();
		if ( MatchShowRow ( tStmt, dColumns, ShowColumns ( { szName, szIndexType ( tTable.m_eType ), szName } ) ) )
			dMatched.Add ( std::move ( tTable ) );
	}
	dTables.SwapData ( dMatched );
	return true;
}


bool FilterShowRows ( VectorLike & dRows, const SqlStmt_t & tStmt, const char * szShow, CSphString & sError )
{
	if ( tStmt.m_dShowWhere.IsEmpty() )
		return true;

	const VecTraits_T<CSphString> & dColumns = dRows.Header();
	if ( !CheckShowWhere ( tStmt, dColumns, szShow, sError ) )
		return false;

	const int iStride = dColumns.GetLength();
	int iKept = 0;
	for ( int i = 0; i<dRows.GetLength(); i+=iStride )
		if ( MatchShowRow ( tStmt, dColumns, dRows.Slice ( i, iStride ) ) )
			for ( int j = 0; j<iStride; ++j )
				dRows[iKept++] = dRows[i+j];
	dRows.Resize ( iKept );
	return true;
}
