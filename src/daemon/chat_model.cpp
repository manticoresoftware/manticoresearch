//
// Copyright (c) 2017-2026, Manticore Software LTD (https://manticoresearch.com)
// All rights reserved
//
// This program is free software; you can redistribute it and/or modify
// it under the terms of the GNU General Public License. You should have
// received a copy of the GPL license along with this program; if you
// did not, you can find it at http://www.gnu.org/
//

#include "chat_model.h"
#include "chat.h"
#include "chat_tables.h"
#include "searchdconfig.h"
#include "searchdha.h"
#include "sphinxjson.h"

static constexpr int CHAT_MIN_DOCUMENT_LENGTH = 100;
static constexpr int CHAT_MAX_DOCUMENT_LENGTH = 65536;
static constexpr int CHAT_MAX_TIMEOUT_S = 65536;
static constexpr int CHAT_MAX_RETRIEVAL_LIMIT = 50;
static constexpr int CHAT_MAX_PROMPT_BYTES = 32768;

bool IsChatIdentifier ( const char * szName )
{
	if ( !szName || !*szName || ( *szName>='0' && *szName<='9' ) )
		return false;

	for ( ; *szName; ++szName )
		if ( !sphIsAttr ( *szName ) )
			return false;

	return true;
}

static bool CheckModelName ( const CSphString & sName, CSphString & sError )
{
	if ( IsChatIdentifier ( sName.cstr() ) )
		return true;

	sError.SetSprintf ( "Invalid plugin resource name '%s'", sName.scstr() );
	return false;
}

bool LoadModel ( const CSphString & sName, ChatModel_t & tModel, CSphString & sError )
{
	if ( !CheckModelName ( sName, sError ) )
		return false;

	const CSphString sTable = ChatModelTable ( sName );
	if ( !GetServed ( sTable ) )
	{
		sError.SetSprintf ( "chat model '%s' not found", sName.cstr() );
		return false;
	}

	ChatSelect_c tSelect ( sTable );
	tSelect.AddColumn ( "*", "*" );
	tSelect.Query().m_iLimit = 1;
	if ( !tSelect.Run ( sError ) )
	{
		sError.SetSprintf ( "Failed to get model: %s", CSphString ( sError ).scstr() );
		return false;
	}

	const auto dMatches = tSelect.Matches();
	if ( dMatches.IsEmpty() )
	{
		sError.SetSprintf ( "chat model '%s' not found", sName.cstr() );
		return false;
	}

	const CSphMatch & tMatch = dMatches[0];
	const TableRow_t tRow { tSelect.Result().m_tSchema, tMatch };
	tModel.m_iId = tRow.GetInt ( "id" );
	tModel.m_iCreatedAt = tRow.GetInt ( "created_at" );
	tModel.m_iUpdatedAt = tRow.GetInt ( "updated_at" );
	tModel.m_sName = tSelect.GetString ( tMatch, "name" );
	tModel.m_sDescription = tSelect.GetString ( tMatch, "description" );
	tModel.m_sModel = tSelect.GetString ( tMatch, "model" );
	tModel.m_sSettings = tSelect.GetString ( tMatch, "settings" );
	return true;
}

static const CSphString * FindOption ( const ChatOptions_t & dOptions, const char * szName )
{
	for ( const auto & tOption : dOptions )
		if ( tOption.first==szName )
			return &tOption.second;

	return nullptr;
}

static bool ParseIntInRange ( const char * szValue, bool bAllowMinus, int iMin, int iMax, int & iResult )
{
	constexpr int MAX_DIGITS = 9; // fits into int
	const bool bNegative = bAllowMinus && *szValue=='-';
	const char * szDigits = szValue + ( bNegative ? 1 : 0 );
	int iDigits = 0;
	while ( szDigits[iDigits]>='0' && szDigits[iDigits]<='9' )
		++iDigits;

	if ( !iDigits || szDigits[iDigits] || iDigits>MAX_DIGITS )
		return false;

	iResult = atoi ( szValue );
	return iResult>=iMin && iResult<=iMax;
}

static bool CheckModelOptions ( const ChatOptions_t & dOptions, int & iDocumentLength, CSphString & sError )
{
	static const char * dSupported[] = { "model", "description", "api_key", "base_url", "timeout", "retrieval_limit", "max_document_length", "custom_prompt" };
	for ( const auto & tOption : dOptions )
		if ( !VecTraits_T<const char *> ( dSupported, sizeof(dSupported)/sizeof(dSupported[0]) ).any_of ( [&tOption] ( const char * szName ) { return tOption.first==szName; } ) )
		{
			sError.SetSprintf ( "Unsupported field '%s'", tOption.first.scstr() );
			return false;
		}

	const CSphString * pModel = FindOption ( dOptions, "model" );
	if ( !pModel || pModel->IsEmpty() )
	{
		sError = "Required field 'model' is missing or empty";
		return false;
	}

	CSphString sModel = *pModel;
	sModel.Trim();
	const char * szColon = strchr ( sModel.scstr(), ':' );
	if ( !szColon || szColon==sModel.cstr() || !szColon[1] )
	{
		sError = "model must use 'provider:model' format";
		return false;
	}

	const CSphString * pUrl = FindOption ( dOptions, "base_url" );
	if ( pUrl && !pUrl->IsEmpty() && strncasecmp ( pUrl->cstr(), "http://", 7 ) && strncasecmp ( pUrl->cstr(), "https://", 8 ) )
	{
		sError = "base_url must be an http or https address";
		return false;
	}

	int iValue = 0;
	const CSphString * pTimeout = FindOption ( dOptions, "timeout" );
	if ( pTimeout && !ParseIntInRange ( pTimeout->scstr(), false, 1, CHAT_MAX_TIMEOUT_S, iValue ) )
	{
		sError.SetSprintf ( "timeout must be an integer between 1 and %d", CHAT_MAX_TIMEOUT_S );
		return false;
	}

	const CSphString * pLimit = FindOption ( dOptions, "retrieval_limit" );
	if ( pLimit && !ParseIntInRange ( pLimit->scstr(), false, 1, CHAT_MAX_RETRIEVAL_LIMIT, iValue ) )
	{
		sError.SetSprintf ( "retrieval_limit must be an integer between 1 and %d", CHAT_MAX_RETRIEVAL_LIMIT );
		return false;
	}

	iDocumentLength = CHAT_DEFAULT_DOCUMENT_LENGTH;
	const CSphString * pLength = FindOption ( dOptions, "max_document_length" );
	if ( pLength && ( !ParseIntInRange ( pLength->scstr(), true, 0, CHAT_MAX_DOCUMENT_LENGTH, iDocumentLength )
		|| ( iDocumentLength && iDocumentLength<CHAT_MIN_DOCUMENT_LENGTH ) ) )
	{
		sError.SetSprintf ( "max_document_length must be 0 or an integer between %d and %d", CHAT_MIN_DOCUMENT_LENGTH, CHAT_MAX_DOCUMENT_LENGTH );
		return false;
	}

	const CSphString * pPrompt = FindOption ( dOptions, "custom_prompt" );
	if ( !pPrompt )
		return true;

	CSphString sPrompt = *pPrompt;
	if ( sPrompt.Trim().IsEmpty() )
	{
		sError = "custom_prompt must be a non-empty string";
		return false;
	}

	if ( pPrompt->Length()>CHAT_MAX_PROMPT_BYTES )
	{
		sError.SetSprintf ( "custom_prompt must be at most %d bytes", CHAT_MAX_PROMPT_BYTES );
		return false;
	}

	return true;
}

bool ReadSettings ( const ChatModel_t & tModel, ChatOptions_t & dSettings, CSphString & sError )
{
	JsonObj_c tSettings ( tModel.m_sSettings.scstr() );
	if ( tSettings && tSettings.IsObj() )
	{
		for ( const auto & tSetting : tSettings )
			dSettings.Add ( { tSetting.Name(), tSetting.IsStr() ? tSetting.StrVal() : tSetting.AsString() } );

		// the stored settings pass the same checks as the options of CREATE CHAT MODEL
		ChatOptions_t dOptions = dSettings;
		dOptions.Add ( { "model", tModel.m_sModel } );
		int iDocumentLength = 0;
		if ( CheckModelOptions ( dOptions, iDocumentLength, sError ) )
			return true;
	}

	sError.SetSprintf ( "chat model '%s' has unreadable settings", tModel.m_sName.scstr() );
	return false;
}

CSphString GetSetting ( const ChatOptions_t & dSettings, const char * szName )
{
	const CSphString * pValue = FindOption ( dSettings, szName );
	return pValue ? *pValue : CSphString();
}

int GetIntSetting ( const ChatOptions_t & dSettings, const char * szName, int iDefault )
{
	const CSphString * pValue = FindOption ( dSettings, szName );
	return pValue ? atoi ( pValue->scstr() ) : iDefault;
}

static CSphString MakeSettings ( const ChatOptions_t & dOptions, int iDocumentLength )
{
	JsonEscapedBuilder sSettings;
	{
		auto tRoot = sSettings.Object();
		for ( const auto & [sName, sValue] : dOptions )
			if ( sName!="model" && sName!="description" && sName!="max_document_length" )
				sSettings.NamedString ( sName.cstr(), sValue.scstr() );

		sSettings.NamedVal ( "max_document_length", iDocumentLength );
	}
	// a copy: sphJsonParse() of the insert needs two zero bytes at the end, the buffer of the builder has one
	return CSphString ( sSettings.cstr() );
}

// the reply keeps the error which made the table useless, so a failure here only goes to the log
static void DropNewTable ( const CSphString & sTable )
{
	CSphString sError;
	if ( GetServed ( sTable ) && !DropIndexInt ( sTable, true, false, sError ) )
		sphWarning ( "failed to drop table '%s' of a chat model which was not created: %s", sTable.cstr(), sError.cstr() );
}

bool CreateModel ( const SqlStmt_t & tStmt, CSphString & sError )
{
	// a repeated option of CREATE CHAT MODEL keeps the last value
	ChatOptions_t dOptions;
	ARRAY_FOREACH ( i, tStmt.m_dCallOptNames )
	{
		auto * pOption = dOptions.begin();
		while ( pOption!=dOptions.end() && pOption->first!=tStmt.m_dCallOptNames[i] )
			++pOption;

		if ( pOption==dOptions.end() )
			dOptions.Add ( { tStmt.m_dCallOptNames[i], tStmt.m_dCallStrings[i] } );
		else
			pOption->second = tStmt.m_dCallStrings[i];
	}

	int iDocumentLength = 0;
	const CSphString & sName = tStmt.m_sStringParam;
	if ( !CheckModelOptions ( dOptions, iDocumentLength, sError ) || !CheckModelName ( sName, sError ) )
		return false;

	const CSphString sTable = ChatModelTable ( sName );
	Threads::ScopedCoroMutex_t tLock ( g_tChatTablesLock );
	if ( GetServed ( sTable ) || GetDistr ( sTable ) )
	{
		sError.SetSprintf ( "chat model '%s' already exists", sName.cstr() );
		return false;
	}

	// a table which this statement did not create is not taken over, and not dropped if a later step fails
	const CSphString sHistory = ChatHistoryTable ( sName );
	if ( GetServed ( sHistory ) || GetDistr ( sHistory ) )
	{
		sError.SetSprintf ( "Failed to create model: table '%s' already exists; DROP CHAT MODEL %s removes it", sHistory.cstr(), sName.cstr() );
		return false;
	}

	if ( !CreateChatTable ( sTable, { { "name", SPH_ATTR_STRING }, { "description", SPH_ATTR_NONE }, { "model", SPH_ATTR_NONE },
		{ "settings", SPH_ATTR_JSON }, { "created_at", SPH_ATTR_BIGINT }, { "updated_at", SPH_ATTR_BIGINT } }, sError ) )
	{
		sError.SetSprintf ( "Failed to create model table: %s", CSphString ( sError ).scstr() );
		return false;
	}

	SqlStmt_t tInsert;
	tInsert.m_eStmt = STMT_INSERT;
	tInsert.m_sIndex = sTable;
	for ( const char * szColumn : { "name", "description", "model", "settings", "created_at", "updated_at" } )
		tInsert.AddSchemaItem ( szColumn );

	const CSphString * pDescription = FindOption ( dOptions, "description" );
	CSphString sModel = *FindOption ( dOptions, "model" );
	sModel.Trim();
	AddInsertRow ( tInsert, { sName, pDescription ? *pDescription : CSphString(), sModel, MakeSettings ( dOptions, iDocumentLength ), "", "" } );
	const int64_t iNow = time ( nullptr );
	AddIntValue ( tInsert, 4, iNow );
	AddIntValue ( tInsert, 5, iNow );

	if ( !InsertRows ( tInsert, sError ) )
		sError.SetSprintf ( "Failed to create model: %s", CSphString ( sError ).scstr() );
	else if ( CreateHistoryTable ( sName, sError ) )
		return true;

	// half a model is not left behind, so the statement can be repeated
	DropNewTable ( sHistory );
	DropNewTable ( sTable );
	return false;
}

bool DropModel ( const SqlStmt_t & tStmt, CSphString & sError )
{
	const CSphString & sName = tStmt.m_sStringParam;
	if ( !CheckModelName ( sName, sError ) )
		return false;

	const CSphString sTable = ChatModelTable ( sName );
	Threads::ScopedCoroMutex_t tLock ( g_tChatTablesLock );
	// one table without the other is left if the daemon stops between two steps, so whatever is there is removed
	const CSphString sHistory = ChatHistoryTable ( sName );
	const bool bModel = !!GetServed ( sTable );
	const bool bHistory = !!GetServed ( sHistory );
	if ( !bModel && !bHistory )
	{
		if ( tStmt.m_bIfExists )
			return true;

		sError.SetSprintf ( "chat model '%s' not found", sName.cstr() );
		return false;
	}

	return ( !bModel || DropIndexInt ( sTable, true, false, sError ) ) && ( !bHistory || DropIndexInt ( sHistory, true, false, sError ) );
}
