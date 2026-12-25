//
// Copyright (c) 2017-2026, Manticore Software LTD (https://manticoresearch.com)
// All rights reserved
//
// This program is free software; you can redistribute it and/or modify
// it under the terms of the GNU General Public License. You should have
// received a copy of the GPL license along with this program; if you
// did not, you can find it at http://www.gnu.org/
//

#include "chat_tables.h"
#include "chat.h"
#include "searchdconfig.h"
#include "searchdha.h"
#include "table_ops.h"
#include "sphinxquery/xqparser.h"

Threads::Coro::Mutex_c g_tChatTablesLock;

CSphString ChatModelTable ( const CSphString & sModel )
{
	CSphString sTable = SphSprintf ( "%s%s", CHAT_MODEL_TABLE_PREFIX, sModel.scstr() );
	return sTable.ToLower();
}

CSphString ChatHistoryTable ( const CSphString & sModel )
{
	CSphString sTable = SphSprintf ( "%s%s", CHAT_HISTORY_TABLE_PREFIX, sModel.scstr() );
	return sTable.ToLower();
}

//////////////////////////////////////////////////////////////////////////

class ChatInsertResult_c final : public StmtErrorReporter_i
{
public:
	CSphString m_sError;

	// a warning means that a value was not stored as given
	void Ok ( int, const CSphString & sWarning, int64_t ) final { m_sError = sWarning; }
	void Ok ( int, int ) final {}
	void ErrorEx ( EMYSQL_ERR, const char * sError ) final { m_sError = sError; }
	RowBuffer_i * GetBuffer() final { return nullptr; }
};

// add one row of string values; the daemon converts them to the types of the columns
void AddInsertRow ( SqlStmt_t & tInsert, std::initializer_list<CSphString> dValues )
{
	for ( const CSphString & sValue : dValues )
	{
		SqlInsert_t & tValue = tInsert.m_dInsertValues.Add();
		tValue.m_iType = SqlInsert_t::QUOTED_STRING;
		tValue.m_sVal = sValue;
	}
	Verify ( tInsert.CheckInsertIntegrity() );
}

void AddIntValue ( SqlStmt_t & tInsert, int iValue, int64_t iNumber )
{
	SqlInsert_t & tValue = tInsert.m_dInsertValues[iValue];
	tValue.m_iType = SqlInsert_t::CONST_INT;
	tValue.SetValueInt ( iNumber );
}

bool InsertRows ( const SqlStmt_t & tInsert, CSphString & sError )
{
	SideSession_c tSession;
	ChatInsertResult_c tResult;
	sphHandleMysqlInsert ( tResult, tInsert );
	sError = tResult.m_sError;
	return sError.IsEmpty();
}

ChatSelect_c::ChatSelect_c ( const CSphString & sTable )
	: m_tHandler ( 1, sphCreatePlainQueryParser(), QUERY_SQL, true )
{
	CSphQuery & tQuery = Query();
	SetQueryDefaultsExt2 ( tQuery ); // as SQL does; without it ORDER BY is ignored
	tQuery.m_sIndexes = sTable;
	tQuery.m_eCollation = session::GetCollation();
	tQuery.m_uDebugFlags |= QUERY_DEBUG_NO_LOG;
}

void ChatSelect_c::AddColumn ( const char * szExpr, const char * szAlias )
{
	CSphQuery & tQuery = Query();
	CSphQueryItem & tItem = tQuery.m_dItems.Add();
	tItem.m_sExpr = szExpr;
	tItem.m_sAlias = szAlias;
	StringBuilder_c sSelect ( ", " );
	for ( const CSphQueryItem & tColumn : tQuery.m_dItems )
	{
		if ( tColumn.m_sExpr==tColumn.m_sAlias )
			sSelect << tColumn.m_sExpr.cstr();
		else
			sSelect << SphSprintf ( "%s as %s", tColumn.m_sExpr.cstr(), tColumn.m_sAlias.cstr() ).cstr();
	}
	sSelect.MoveTo ( tQuery.m_sSelect );
}

bool ChatSelect_c::Run ( CSphString & sError )
{
	m_tHandler.RunQueries();
	const AggrResult_t & tResult = Result();
	if ( tResult.m_iSuccesses )
		return true;

	sError = tResult.m_sError;
	return false;
}

VecTraits_T<CSphMatch> ChatSelect_c::Matches()
{
	AggrResult_t & tResult = m_tHandler.m_dAggrResults[0];
	if ( tResult.IsEmpty() )
		return {};

	return tResult.m_dResults.First().m_dMatches.Slice ( tResult.m_iOffset, tResult.m_iCount );
}

CSphString ChatSelect_c::GetString ( const CSphMatch & tMatch, const char * szColumn ) const
{
	const CSphColumnInfo * pColumn = Result().m_tSchema.GetAttr ( szColumn );
	if ( !pColumn || ( pColumn->m_eAttrType!=SPH_ATTR_STRINGPTR && pColumn->m_eAttrType!=SPH_ATTR_JSON_PTR ) )
		return {};

	const TableRow_t tRow { Result().m_tSchema, tMatch };
	return pColumn->m_eAttrType==SPH_ATTR_STRINGPTR ? tRow.GetStr ( szColumn ) : tRow.GetJsonText ( szColumn );
}

bool CreateChatTable ( const CSphString & sTable, std::initializer_list<ChatColumn_t> dColumns, CSphString & sError )
{
	if ( !IsConfigless() )
	{
		sError = "chat models require data_dir to be set in the config file";
		return false;
	}

	CreateTableSettings_t tSettings;
	tSettings.m_bIfNotExists = true;
	for ( const ChatColumn_t & tColumn : dColumns )
	{
		if ( tColumn.m_eType==SPH_ATTR_NONE )
		{
			CSphColumnInfo & tField = tSettings.m_dFields.Add();
			tField.m_sName = tColumn.m_szName;
			tField.m_uFieldFlags = CSphColumnInfo::FIELD_INDEXED | CSphColumnInfo::FIELD_STORED;
		} else
		{
			CSphColumnInfo & tAttr = tSettings.m_dAttrs.Add().m_tAttr;
			tAttr.m_sName = tColumn.m_szName;
			tAttr.m_eAttrType = tColumn.m_eType;
		}
	}

	return CreateLocalTable ( sTable, tSettings, sError );
}

bool CreateHistoryTable ( const CSphString & sModel, CSphString & sError )
{
	return CreateChatTable ( ChatHistoryTable ( sModel ), { { "conversation_uuid", SPH_ATTR_STRING }, { "model_name", SPH_ATTR_STRING },
		{ "created_at", SPH_ATTR_BIGINT }, { "role", SPH_ATTR_STRING }, { "message", SPH_ATTR_NONE }, { "ttl", SPH_ATTR_BIGINT } }, sError );
}
