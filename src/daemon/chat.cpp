//
// Copyright (c) 2017-2026, Manticore Software LTD (https://manticoresearch.com)
// All rights reserved
//
// This program is free software; you can redistribute it and/or modify
// it under the terms of the GNU General Public License. You should have
// received a copy of the GPL license along with this program; if you
// did not, you can find it at http://www.gnu.org/
//

#include "chat.h"
#include "chat_history.h"
#include "chat_model.h"
#include "chat_routing.h"
#include "chat_search.h"
#include "chat_tables.h"
#include "llm_client.h"
#include "auth/auth.h"
#include "auth/auth_perms.h"
#include "client_task_info.h"
#include "searchdha.h"
#include "searchdssl.h"

static constexpr int CHAT_SMALL_TALK_TOKENS = 128;

//////////////////////////////////////////////////////////////////////////
// CHAT MODEL statements

static void SendPair ( RowBuffer_i & tOut, const char * szProperty, const CSphString & sValue )
{
	tOut.PutString ( szProperty );
	tOut.PutString ( sValue );
	tOut.Commit();
}

static void DescribeModel ( RowBuffer_i & tOut, const ChatModel_t & tModel, const ChatOptions_t & dSettings )
{
	tOut.HeadOfStrings ( { "property", "value" } );
	SendPair ( tOut, "id", SphSprintf ( INT64_FMT, tModel.m_iId ) );
	SendPair ( tOut, "description", tModel.m_sDescription );
	SendPair ( tOut, "model", tModel.m_sModel );
	SendPair ( tOut, "name", tModel.m_sName );

	for ( const auto & [sName, sValue] : dSettings )
		SendPair ( tOut, SphSprintf ( "settings.%s", sName.cstr() ).cstr(), sName=="api_key" ? CSphString ( "HIDDEN" ) : sValue );

	SendPair ( tOut, "created_at", SphSprintf ( INT64_FMT, tModel.m_iCreatedAt ) );
	SendPair ( tOut, "updated_at", SphSprintf ( INT64_FMT, tModel.m_iUpdatedAt ) );
	tOut.Eof();
}

// models which the user may not read are left out
static void ShowModels ( RowBuffer_i & tOut )
{
	StrVec_t dNames;
	CSphVector<ChatModel_t> dModels;
	Threads::ScopedCoroMutex_t tLock ( g_tChatTablesLock ); // no model is removed while it is read
	ServedSnap_t hLocal = g_pLocalIndexes->GetHash();
	for ( const auto & tIt : *hLocal )
		if ( tIt.first.Begins ( CHAT_MODEL_TABLE_PREFIX ) )
			dNames.Add ( tIt.first.SubString ( (int)strlen ( CHAT_MODEL_TABLE_PREFIX ), tIt.first.Length() - (int)strlen ( CHAT_MODEL_TABLE_PREFIX ) ) );

	dNames.Sort();

	for ( const CSphString & sName : dNames )
	{
		CSphString sError;
		if ( IsAuthEnabled() && !CheckChatModelPerms ( session::GetUser(), AuthAction_e::READ, ChatModelTable ( sName ), sError ) )
			continue;

		// one broken model does not hide the others; DESCRIBE and CALL CHAT on it report the error
		ChatModel_t tModel;
		ChatOptions_t dSettings;
		if ( !LoadModel ( sName, tModel, sError ) || !ReadSettings ( tModel, dSettings, sError ) )
		{
			sphWarning ( "SHOW CHAT MODELS left out a model: %s", sError.cstr() );
			continue;
		}
		dModels.Add ( std::move ( tModel ) );
	}

	std::stable_sort ( dModels.begin(), dModels.end(), [] ( const ChatModel_t & a, const ChatModel_t & b ) { return a.m_iCreatedAt>b.m_iCreatedAt; } );

	tOut.HeadBegin();
	tOut.HeadColumn ( "name" );
	tOut.HeadColumn ( "model" );
	tOut.HeadColumn ( "created_at", MYSQL_COL_LONGLONG );
	tOut.HeadEnd();
	for ( const ChatModel_t & tModel : dModels )
	{
		tOut.PutString ( tModel.m_sName );
		tOut.PutString ( tModel.m_sModel );
		tOut.PutNumAsString ( tModel.m_iCreatedAt );
		tOut.Commit();
	}
	tOut.Eof();
}

// Buddy must not run a chat statement a second time: it would pay for the model again and repeat the writes
void SkipBuddyForChat()
{
	session::GetClientSession()->m_bSkipBuddy = true;
}

// the thread list may hold a copy of the query made before the key was taken out of it
static void HideKeyInThreadList ( const char * szQuery )
{
	// over MySQL the query is parsed where it is listed: replacing it there would free the text which is still used
	const Str_t sListed = myinfo::UnsafeDescription();
	if ( !sListed.first || szQuery<sListed.first || szQuery>sListed.first+sListed.second )
		myinfo::SetDescription ( szQuery, (int)strlen ( szQuery ) );
}

void HandleChatModel ( RowBuffer_i & tOut, const SqlStmt_t & tStmt )
{
	SkipBuddyForChat();
	CSphString sError;
	switch ( tStmt.m_eStmt )
	{
	case STMT_SHOW_CHAT_MODELS:
		ShowModels ( tOut );
		return;

	case STMT_DESCRIBE_CHAT_MODEL:
	{
		ChatModel_t tModel;
		ChatOptions_t dSettings;
		if ( LoadModel ( tStmt.m_sStringParam, tModel, sError ) && ReadSettings ( tModel, dSettings, sError ) )
			DescribeModel ( tOut, tModel, dSettings );
		else
			tOut.Error ( sError.cstr() );
		return;
	}

	case STMT_CREATE_CHAT_MODEL:
		if ( !sphCheckWeCanModify ( tOut ) )
			return;

		HideKeyInThreadList ( tStmt.m_sStmt );
		if ( !CreateModel ( tStmt, sError ) )
		{
			tOut.Error ( sError.cstr() );
			return;
		}

		tOut.HeadOfStrings ( { "name" } );
		tOut.PutString ( tStmt.m_sStringParam );
		tOut.Commit();
		tOut.Eof();
		return;

	default:
		assert ( tStmt.m_eStmt==STMT_DROP_CHAT_MODEL );
		if ( !sphCheckWeCanModify ( tOut ) )
			return;

		if ( DropModel ( tStmt, sError ) )
			tOut.Ok();
		else
			tOut.Error ( sError.cstr() );
	}
}

//////////////////////////////////////////////////////////////////////////
// CALL CHAT

struct ChatAnswer_t
{
	CSphString	m_sSearchQuery;
	CSphString	m_sResponse;
	CSphString	m_sSources { "[]" };
};

static bool ParseCallArguments ( const SqlStmt_t & tStmt, ChatRequest_t & tRequest, CSphString & sError )
{
	constexpr int MIN_ARGUMENTS = 3;
	constexpr int MAX_ARGUMENTS = 6;
	const int iArguments = tStmt.m_dInsertValues.GetLength();
	const bool bStrings = tStmt.m_dInsertValues.all_of ( [] ( const SqlInsert_t & tValue ) { return tValue.m_iType==SqlInsert_t::QUOTED_STRING; } );
	if ( iArguments<MIN_ARGUMENTS || iArguments>MAX_ARGUMENTS || !bStrings || !tStmt.m_dCallOptNames.IsEmpty() )
	{
		sError = "CHAT expects query, table, model, optional conversation_uuid, optional fields, optional search_strategy";
		return false;
	}

	CSphString * dTargets[] = { &tRequest.m_sQuery, &tRequest.m_sTable, &tRequest.m_sModel, &tRequest.m_sUuid, &tRequest.m_sVectorField };
	for ( int i=0; i<Min ( iArguments, MAX_ARGUMENTS-1 ); ++i )
		*dTargets[i] = tStmt.m_dInsertValues[i].m_sVal;

	if ( iArguments<MAX_ARGUMENTS )
		return true;

	const CSphString & sStrategy = tStmt.m_dInsertValues[MAX_ARGUMENTS-1].m_sVal;
	tRequest.m_bHybrid = sStrategy=="hybrid";
	if ( tRequest.m_bHybrid || sStrategy=="knn" )
		return true;

	sError = "search_strategy must be knn or hybrid";
	return false;
}

// accepts 'name' and 'database.name'
static bool CheckChatTable ( const CSphString & sTable, CSphString & sError )
{
	const char * szDot = strchr ( sTable.scstr(), '.' );
	const CSphString sDatabase = sTable.SubString ( 0, szDot ? int ( szDot-sTable.cstr() ) : 0 );
	const CSphString sLocal = szDot ? CSphString ( szDot+1 ) : sTable;
	if ( ( szDot && !IsChatIdentifier ( sDatabase.cstr() ) ) || !IsChatIdentifier ( sLocal.cstr() ) )
	{
		sError = "Invalid table identifier";
		return false;
	}

	if ( GetServed ( sTable ) || GetDistr ( sTable ) )
		return true;

	sError.SetSprintf ( "Table '%s' not found", sTable.cstr() );
	return false;
}

void PrepareChatStmt ( SqlStmt_t & tStmt )
{
	CSphString sProc = tStmt.m_sCallProc;
	if ( tStmt.m_eStmt!=STMT_CALL || sProc.ToUpper()!="CHAT" )
		return;

	// a number, such as a numeric conversation id, is taken as text. It is done before the permissions are checked
	for ( SqlInsert_t & tValue : tStmt.m_dInsertValues )
	{
		if ( tValue.m_iType==SqlInsert_t::CONST_INT )
		{
			if ( tValue.IsNegativeInt() )
				tValue.m_sVal.SetSprintf ( INT64_FMT, tValue.GetValueInt() );
			else
				tValue.m_sVal.SetSprintf ( UINT64_FMT, tValue.GetValueUint() );
		}
		else if ( tValue.m_iType==SqlInsert_t::CONST_FLOAT )
			tValue.m_sVal.SetSprintf ( "%g", tValue.m_fVal );
		else
			continue;

		tValue.m_iType = SqlInsert_t::QUOTED_STRING;
	}

	if ( tStmt.m_dInsertValues.GetLength()<2 )
		return;

	CSphString & sTable = tStmt.m_dInsertValues[1].m_sVal;
	constexpr Str_t DATABASE { FROMS ( "manticore." ) };
	if ( !strncasecmp ( sTable.scstr(), DATABASE.first, DATABASE.second ) )
		sTable = CSphString ( sTable.cstr() + DATABASE.second );
	CanonicalizeIndexName ( sTable );
}

static bool MakeUuid ( CSphString & sUuid, CSphString & sError )
{
	BYTE dBytes[16];
	VecTraits_T<BYTE> dRandom ( dBytes, sizeof(dBytes) );
	if ( !MakeRandBuf ( dRandom, sError ) )
		return false;

	dBytes[6] = ( dBytes[6] & 0x0F ) | 0x40; // version 4
	dBytes[8] = ( dBytes[8] & 0x3F ) | 0x80; // variant 10
	StringBuilder_c sHex;
	for ( int i=0; i<(int)sizeof(dBytes); ++i )
		sHex.Sprintf ( ( i==4 || i==6 || i==8 || i==10 ) ? "-%02x" : "%02x", dBytes[i] );
	sHex.MoveTo ( sUuid );
	return true;
}

// the request to the model is made without holding a table: every select releases it before
static bool Converse ( ChatRequest_t & tRequest, ChatAnswer_t & tAnswer, CSphString & sError )
{
	if ( tRequest.m_sUuid.IsEmpty() && !MakeUuid ( tRequest.m_sUuid, sError ) )
		return false;

	const CSphString & sTable = tRequest.m_sTable;
	ChatModel_t tModel;
	ChatOptions_t dSettings;
	if ( !CheckChatTable ( sTable, sError )
		|| !LoadModel ( tRequest.m_sModel, tModel, sError )
		|| !ReadSettings ( tModel, dSettings, sError ) )
		return false;

	LlmModel_t tLlm;
	tLlm.m_sId = tModel.m_sModel;
	tLlm.m_sApiKey = GetSetting ( dSettings, "api_key" );
	tLlm.m_sBaseUrl = GetSetting ( dSettings, "base_url" );
	tLlm.m_iTimeoutS = GetIntSetting ( dSettings, "timeout", 0 );

	ChatHistory_t tHistory;
	if ( !CheckLlmModel ( tLlm, sError ) || !LoadHistory ( tRequest.m_sModel, tRequest.m_sUuid, sTable, tHistory, sError ) )
		return false;

	ChatRoute_t tRoute;
	if ( !RouteConversation ( tLlm, tRequest.m_sQuery, tHistory, tRequest.m_bHybrid, tRoute, sError ) )
		return false;

	CSphString sContext;
	StrVec_t dExcluded = tHistory.m_dExcluded;
	if ( tRoute.m_bSearch )
	{
		tAnswer.m_sSearchQuery = tRoute.m_sQuestion;

		ChatVectorField_t tField;
		CSphString sMatch;
		if ( !GetVectorField ( sTable, tRequest.m_sVectorField, tField, sError )
			|| !ExcludeDocuments ( sTable, tField.m_sName, tRoute.m_sExclude, dExcluded, sError )
			|| ( tRequest.m_bHybrid && !MakeMatchQuery ( tRoute.m_dTerms, sMatch, sError ) ) )
			return false;

		ChatSelect_c tSelect ( sTable );
		SetSearch ( tSelect, tField, tRoute.m_sQuestion, sMatch, dExcluded, GetIntSetting ( dSettings, "retrieval_limit", CHAT_DEFAULT_RETRIEVAL_LIMIT ) );
		if ( !tSelect.Run ( sError ) )
		{
			sError.SetSprintf ( "Vector search failed: %s", CSphString ( sError ).scstr() );
			return false;
		}

		tAnswer.m_sSources = FormatSources ( tSelect, tField.m_dVectors );
		sContext = MakeContext ( tSelect, tField.m_dSources, GetIntSetting ( dSettings, "max_document_length", CHAT_DEFAULT_DOCUMENT_LENGTH ) );
	}

	LlmRequest_t tAsk;
	tAsk.m_sPrompt = MakeAnswerPrompt ( tRequest.m_sQuery, sContext, tHistory, GetSetting ( dSettings, "custom_prompt" ), !tRoute.m_bSearch );
	tAsk.m_fTemperature = CHAT_TEMPERATURE;
	tAsk.m_iMaxTokens = tRoute.m_bSearch ? CHAT_ANSWER_TOKENS : CHAT_SMALL_TALK_TOKENS;
	tAsk.m_bSampling = true;

	LlmReply_t tReply;
	if ( !AskLlm ( tLlm, tAsk, tReply, sError ) )
	{
		sError.SetSprintf ( "LLM response generation failed: LLM request failed: %s", CSphString ( sError ).scstr() );
		return false;
	}
	tAnswer.m_sResponse = tReply.m_sContent;

	// a killed statement leaves no trace, even if the answer arrived first
	if ( session::GetKilled() )
	{
		sError = "Interrupted by the caller";
		return false;
	}

	const bool bExcludedChanged = dExcluded.GetLength()!=tHistory.m_dExcluded.GetLength();
	return SaveTurn ( tRequest, tModel.m_sName, tAnswer.m_sResponse, sTable, bExcludedChanged ? &dExcluded : nullptr, sError );
}

void HandleCallChat ( RowBuffer_i & tOut, const SqlStmt_t & tStmt )
{
	SkipBuddyForChat();
	if ( !sphCheckWeCanModify ( tOut ) )
		return;

	CSphString sError;
	ChatRequest_t tRequest;
	ChatAnswer_t tAnswer;
	if ( !ParseCallArguments ( tStmt, tRequest, sError ) || !Converse ( tRequest, tAnswer, sError ) )
	{
		tOut.Error ( sError.cstr() );
		return;
	}

	tOut.HeadOfStrings ( { "conversation_uuid", "user_query", "search_query", "response", "sources" } );
	tOut.PutString ( tRequest.m_sUuid );
	tOut.PutString ( tRequest.m_sQuery );
	tOut.PutString ( tAnswer.m_sSearchQuery );
	tOut.PutString ( tAnswer.m_sResponse );
	tOut.PutString ( tAnswer.m_sSources );
	tOut.Commit();
	tOut.Eof();
}

//////////////////////////////////////////////////////////////////////////
// HTTP

bool ParseChatRequest ( const JsonObj_c & tChat, SqlStmt_t & tStmt, CSphString & sError )
{
	// in the order of the arguments of CALL CHAT
	static const char * dNames[] = { "query", "table", "model_name", "conversation_uuid", "vector_field", "search_strategy" };
	constexpr int REQUIRED = 3;
	constexpr int VECTOR_FIELD = 4;
	constexpr int STRATEGY = 5;
	CSphString dValues[] = { "", "", "", "", "", "knn" };

	bool bVectorField = false;
	bool bFields = false;
	for ( const auto & tField : tChat )
	{
		const char * szName = tField.Name();
		const bool bAlias = !strcmp ( szName, "fields" );
		int iValue = bAlias ? VECTOR_FIELD : 0;
		while ( !bAlias && iValue<=STRATEGY && strcmp ( szName, dNames[iValue] ) )
			++iValue;

		if ( iValue>STRATEGY )
		{
			sError.SetSprintf ( "Unknown chat JSON field: %s", szName );
			return false;
		}

		if ( !tField.IsStr() )
		{
			sError.SetSprintf ( "%s must be a string", szName );
			return false;
		}

		dValues[iValue] = tField.StrVal();
		if ( iValue==STRATEGY && dValues[iValue]!="knn" && dValues[iValue]!="hybrid" )
		{
			sError = "search_strategy must be knn or hybrid";
			return false;
		}

		bFields |= bAlias;
		bVectorField |= !bAlias && iValue==VECTOR_FIELD;
	}

	if ( bVectorField && bFields )
	{
		sError = "Use either vector_field or fields, not both";
		return false;
	}

	for ( int i=0; i<REQUIRED; ++i )
	{
		CSphString sValue = dValues[i];
		if ( sValue.Trim().IsEmpty() )
		{
			sError.SetSprintf ( "%s must be a non-empty string", dNames[i] );
			return false;
		}
	}

	tStmt.m_eStmt = STMT_CALL;
	tStmt.m_sCallProc = "CHAT";
	for ( const CSphString & sValue : dValues )
	{
		SqlInsert_t & tValue = tStmt.m_dInsertValues.Add();
		tValue.m_iType = SqlInsert_t::QUOTED_STRING;
		tValue.m_sVal = sValue;
	}
	PrepareChatStmt ( tStmt );
	return true;
}
