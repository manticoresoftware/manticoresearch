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
#include "client_task_info.h"
#include "searchdconfig.h"
#include "searchdha.h"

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

// statements on the system tables must not join the transaction or the bulk load of the client
class ChatSession_c : public ISphNoncopyable
{
public:
	ChatSession_c()
		: m_pClient ( session::GetClientSession() )
		, m_pOwn ( std::make_unique<ClientSession_c>() )
		, m_dCrashIndex ( GlobalCrashQueryGetRef().m_dIndex )
	{
		m_pOwn->m_sUser = m_pClient->m_sUser;
		ClientTaskInfo_t::Info().SetClientSession ( m_pOwn.get() );
	}

	~ChatSession_c()
	{
		ClientTaskInfo_t::Info().SetClientSession ( m_pClient );
		GlobalCrashQueryGetRef().m_dIndex = m_dCrashIndex;
	}

private:
	ClientSession_c * m_pClient;
	std::unique_ptr<ClientSession_c> m_pOwn;
	decltype ( CrashQuery_t::m_dIndex ) m_dCrashIndex;
};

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
	ChatSession_c tSession;
	ChatInsertResult_c tResult;
	sphHandleMysqlInsert ( tResult, tInsert );
	sError = tResult.m_sError;
	return sError.IsEmpty();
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

	StrVec_t dWarnings;
	return CreateNewIndexConfigless ( sTable, tSettings, dWarnings, sError );
}

bool CreateHistoryTable ( const CSphString & sModel, CSphString & sError )
{
	return CreateChatTable ( ChatHistoryTable ( sModel ), { { "conversation_uuid", SPH_ATTR_STRING }, { "model_name", SPH_ATTR_STRING },
		{ "created_at", SPH_ATTR_BIGINT }, { "role", SPH_ATTR_STRING }, { "message", SPH_ATTR_NONE }, { "ttl", SPH_ATTR_BIGINT } }, sError );
}
