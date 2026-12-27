//
// Copyright (c) 2017-2026, Manticore Software LTD (https://manticoresearch.com)
// All rights reserved
//
// This program is free software; you can redistribute it and/or modify
// it under the terms of the GNU General Public License. You should have
// received a copy of the GPL license along with this program; if you
// did not, you can find it at http://www.gnu.org/
//

#include "chat_history.h"
#include "chat_tables.h"
#include "searchdha.h"
#include "chat.h"
#include "coroutine.h"
#include "sphinxfilter.h"
#include "sphinxjson.h"

static constexpr int CHAT_HISTORY_ROWS = 100;
static constexpr int CHAT_HISTORY_EXCHANGES = 10;
static constexpr int64_t CHAT_HISTORY_TTL_S = 30*24*60*60;

static CSphString ExcludedRole ( const CSphString & sTable )
{
	return SphSprintf ( "excluded_ids:%s", sTable.cstr() );
}

static void AddDocumentId ( const JsonObj_c & tId, StrVec_t & dIds )
{
	if ( tId.IsInt() )
		dIds.Add ( SphSprintf ( INT64_FMT, tId.IntVal() ) );
	else if ( tId.IsStr() )
	{
		const CSphString sId = tId.StrVal();
		const char * szId = sId.scstr();
		if ( *szId && !szId[strspn ( szId, "0123456789" )] )
			dIds.Add ( sId );
	}
}

bool LoadHistory ( const CSphString & sModel, const CSphString & sUuid, const CSphString & sTable, ChatHistory_t & tHistory, CSphString & sError )
{
	{
		Threads::ScopedCoroMutex_t tLock ( g_tChatTablesLock );
		// the model may be dropped by now, and a history without it would block the next CREATE
		if ( !GetServed ( ChatModelTable ( sModel ) ) )
		{
			sError.SetSprintf ( "chat model '%s' not found", sModel.cstr() );
			return false;
		}

		if ( !CreateHistoryTable ( sModel, sError ) )
		{
			sError.SetSprintf ( "Failed to create conversations table: %s", CSphString ( sError ).scstr() );
			return false;
		}
	}

	ChatSelect_c tSelect ( ChatHistoryTable ( sModel ) );
	tSelect.AddColumn ( "*", "*" );
	CSphQuery & tQuery = tSelect.Query();
	CSphFilterSettings & tFilter = tQuery.m_dFilters.Add();
	tFilter.m_sAttrName = "conversation_uuid";
	tFilter.m_eType = SPH_FILTER_STRING;
	tFilter.m_dStrings.Add ( sUuid );
	tQuery.m_sSortBy = "created_at desc, id desc";
	tQuery.m_iLimit = CHAT_HISTORY_ROWS;
	if ( !tSelect.Run ( sError ) )
	{
		sError.SetSprintf ( "Failed to retrieve conversation history: %s", CSphString ( sError ).scstr() );
		return false;
	}

	const CSphString sExcludedRole = ExcludedRole ( sTable );
	const auto dMatches = tSelect.Matches();
	for ( int i=dMatches.GetLength()-1; i>=0; --i )
	{
		ChatMessage_t tMessage { tSelect.GetString ( dMatches[i], "role" ), tSelect.GetString ( dMatches[i], "message" ) };
		if ( tMessage.m_sRole=="user" || tMessage.m_sRole=="assistant" )
			tHistory.m_dMessages.Add ( std::move ( tMessage ) );
		else if ( tMessage.m_sRole==sExcludedRole )
		{
			// every list is complete, so the newest one wins
			tHistory.m_dExcluded.Reset();
			// the row can be written by hand, so it may be deeply nested, and only document ids are taken from it
			Threads::Coro::Continue ( CJSON_STACK_SIZE, [&] {
				JsonObj_c tIds ( tMessage.m_sText.scstr() );
				if ( tIds && tIds.IsArray() )
					for ( const auto & tId : tIds )
						AddDocumentId ( tId, tHistory.m_dExcluded );
			} );
		}
	}
	return true;
}

// one question of the user and the answer to it
struct ChatTurn_t
{
	const CSphString * m_pUser = nullptr;
	const CSphString * m_pAssistant = nullptr;
};

static CSphVector<ChatTurn_t> GetTurns ( const ChatHistory_t & tHistory )
{
	CSphVector<ChatTurn_t> dTurns;
	const int iMessages = tHistory.m_dMessages.GetLength();
	for ( int i=Max ( 0, iMessages - CHAT_HISTORY_EXCHANGES*2 ); i<iMessages; ++i )
	{
		const ChatMessage_t & tMessage = tHistory.m_dMessages[i];
		if ( tMessage.m_sRole=="user" )
			dTurns.Add().m_pUser = &tMessage.m_sText;
		else
		{
			if ( dTurns.IsEmpty() )
				dTurns.Add();
			dTurns.Last().m_pAssistant = &tMessage.m_sText;
		}
	}
	return dTurns;
}

// the history as the answer prompt gets it: turns under made-up timestamps, one second apart
CSphString FormatHistoryJson ( const ChatHistory_t & tHistory )
{
	const CSphVector<ChatTurn_t> dTurns = GetTurns ( tHistory );
	if ( dTurns.IsEmpty() )
		return "[]";

	JsonEscapedBuilder sJson;
	{
		auto tRoot = sJson.Object();
		ARRAY_FOREACH ( i, dTurns )
		{
			sJson.Named ( SphSprintf ( "1970-01-01T00:00:%02d.000000Z", i ).cstr() );
			auto tTurn = sJson.Object();
			if ( dTurns[i].m_pUser )
				sJson.NamedString ( "user", dTurns[i].m_pUser->scstr() );
			if ( dTurns[i].m_pAssistant )
				sJson.NamedString ( "assistant", dTurns[i].m_pAssistant->scstr() );
		}
	}
	CSphString sResult;
	sJson.MoveTo ( sResult );
	return sResult;
}

// the history as the routing prompt gets it: one object per message
CSphString FormatHistoryLines ( const ChatHistory_t & tHistory )
{
	StringBuilder_c sLines ( "\n" );
	auto fnAdd = [&sLines] ( const char * szRole, const CSphString * pText )
	{
		if ( !pText )
			return;

		JsonEscapedBuilder sLine;
		{
			auto tObject = sLine.Object();
			sLine.NamedString ( szRole, pText->scstr() );
		}
		// not SphSprintf, which cuts at 1023 bytes
		StringBuilder_c sIndented;
		sIndented << "    " << sLine.cstr();
		sLines << sIndented.cstr();
	};

	for ( const ChatTurn_t & tTurn : GetTurns ( tHistory ) )
	{
		fnAdd ( "user", tTurn.m_pUser );
		fnAdd ( "assistant", tTurn.m_pAssistant );
	}

	CSphString sResult;
	sLines.MoveTo ( sResult );
	return sResult;
}

bool SaveTurn ( const ChatRequest_t & tRequest, const CSphString & sModel, const CSphString & sAnswer, const CSphString & sTable, const StrVec_t * pExcluded, CSphString & sError )
{
	SqlStmt_t tInsert;
	tInsert.m_eStmt = STMT_INSERT;
	tInsert.m_sIndex = ChatHistoryTable ( tRequest.m_sModel );
	for ( const char * szColumn : { "conversation_uuid", "model_name", "created_at", "role", "message", "ttl" } )
		tInsert.AddSchemaItem ( szColumn );

	const int64_t iCreated = sphMicroTimer();
	const int64_t iExpires = time ( nullptr ) + CHAT_HISTORY_TTL_S;
	auto fnAdd = [&] ( const CSphString & sRole, const CSphString & sMessage )
	{
		const int iRow = tInsert.m_dInsertValues.GetLength();
		AddInsertRow ( tInsert, { tRequest.m_sUuid, sModel, "", sRole, sMessage, "" } );
		AddIntValue ( tInsert, iRow+2, iCreated );
		AddIntValue ( tInsert, iRow+5, iExpires );
	};

	fnAdd ( "user", tRequest.m_sQuery );
	fnAdd ( "assistant", sAnswer );
	if ( pExcluded )
	{
		JsonEscapedBuilder sIds;
		{
			auto tArray = sIds.Array ( true );
			for ( const CSphString & sId : *pExcluded )
				sIds.AppendEscapedWithComma ( sId.cstr(), sId.Length() );
		}
		fnAdd ( ExcludedRole ( sTable ), sIds.cstr() );
	}

	if ( InsertRows ( tInsert, sError ) )
		return true;

	sError.SetSprintf ( "Failed to insert into conversations table: %s", CSphString ( sError ).scstr() );
	return false;
}
