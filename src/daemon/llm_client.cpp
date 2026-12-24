//
// Copyright (c) 2017-2026, Manticore Software LTD (https://manticoresearch.com)
// All rights reserved
//
// This program is free software; you can redistribute it and/or modify
// it under the terms of the GNU General Public License. You should have
// received a copy of the GPL license along with this program; if you
// did not, you can find it at http://www.gnu.org/
//

#include "llm_client.h"

#include "client_task_info.h"
#include "coroutine.h"
#include "netfetch.h"
#include "searchdha.h"
#include "sphinxjson.h"

static constexpr int LLM_DEFAULT_TIMEOUT_S = 60;
static constexpr long HTTP_FIRST_NOT_SUCCESS = 300;	// redirects are not followed
static constexpr int LLM_MAX_REPLY_BYTES = 16*1024*1024;

// providers differ in the address, the key variable and the shape of requests and replies
struct LlmProvider_t
{
	const char * m_szName;
	const char * m_szUrl;
	const char * m_szKeyVariable;
	bool m_bResponsesApi;	// OpenAI Responses, otherwise Chat Completions
};

static const LlmProvider_t g_dLlmProviders[] =
{
	{ "openai", "https://api.openai.com/v1/responses", "OPENAI_API_KEY", true },
	{ "openrouter", "https://openrouter.ai/api/v1/chat/completions", "OPENROUTER_API_KEY", false }
};

static JsonObj_c MakeLlmTool ( const LlmTool_t & tTool, bool bResponsesApi )
{
	JsonObj_c tFunction;
	tFunction.AddStr ( "name", tTool.m_sName );
	tFunction.AddStr ( "description", tTool.m_sDescription );
	JsonObj_c tParameters ( tTool.m_sParameters.cstr() );
	tFunction.AddItem ( "parameters", tParameters );

	if ( bResponsesApi )
	{
		tFunction.AddStr ( "type", "function" );
		return tFunction;
	}

	JsonObj_c tWrapper;
	tWrapper.AddStr ( "type", "function" );
	tWrapper.AddItem ( "function", tFunction );
	return tWrapper;
}

static CSphString MakeLlmBody ( const CSphString & sModel, const LlmRequest_t & tRequest, bool bResponsesApi )
{
	JsonObj_c tMessage;
	tMessage.AddStr ( "role", "user" );
	tMessage.AddStr ( "content", tRequest.m_sPrompt );
	JsonObj_c tMessages ( true );
	tMessages.AddItem ( tMessage );

	JsonObj_c tBody;
	tBody.AddStr ( "model", sModel );
	tBody.AddItem ( bResponsesApi ? "input" : "messages", tMessages );
	tBody.AddFlt ( "temperature", tRequest.m_fTemperature );
	tBody.AddInt ( bResponsesApi ? "max_output_tokens" : "max_tokens", tRequest.m_iMaxTokens );
	if ( tRequest.m_bSampling )
	{
		tBody.AddInt ( "top_p", 1 );
		// the Responses API has no penalties
		if ( !bResponsesApi )
		{
			tBody.AddInt ( "frequency_penalty", 0 );
			tBody.AddInt ( "presence_penalty", 0 );
		}
	}

	if ( tRequest.m_pTool )
	{
		JsonObj_c tTool = MakeLlmTool ( *tRequest.m_pTool, bResponsesApi );
		JsonObj_c tTools ( true );
		tTools.AddItem ( tTool );
		tBody.AddItem ( "tools", tTools );
		tBody.AddStr ( "tool_choice", "required" );
	}

	return tBody.AsString();
}

static void AddToolArguments ( const JsonObj_c & tCall, LlmReply_t & tReply )
{
	JsonObj_c tArguments = tCall.GetItem ( "arguments" );
	if ( tArguments )
		tReply.m_dToolArguments.Add ( tArguments.IsStr() ? tArguments.StrVal() : tArguments.AsString() );
}

static void AppendContent ( const JsonObj_c & tText, StringBuilder_c & sContent )
{
	if ( tText && tText.IsStr() )
		sContent << tText.SzVal();
}

static bool ParseResponsesReply ( const JsonObj_c & tRoot, LlmReply_t & tReply )
{
	JsonObj_c tOutput = tRoot.GetItem ( "output" );
	if ( !tOutput || !tOutput.IsArray() )
		return false;

	StringBuilder_c sContent;
	for ( const auto & tItem : tOutput )
	{
		JsonObj_c tType = tItem.GetItem ( "type" );
		if ( tType && tType.IsStr() && tType.StrVal()=="function_call" )
			AddToolArguments ( tItem, tReply );

		JsonObj_c tParts = tItem.GetItem ( "content" );
		if ( tParts && tParts.IsArray() )
			for ( const auto & tPart : tParts )
				AppendContent ( tPart.GetItem ( "text" ), sContent );
	}
	sContent.MoveTo ( tReply.m_sContent );
	return true;
}

static bool ParseCompletionsReply ( const JsonObj_c & tRoot, LlmReply_t & tReply )
{
	JsonObj_c tChoices = tRoot.GetItem ( "choices" );
	if ( !tChoices || !tChoices.IsArray() || !tChoices.Size() )
		return false;

	JsonObj_c tMessage = tChoices[0].GetItem ( "message" );
	if ( !tMessage )
		return false;

	StringBuilder_c sContent;
	AppendContent ( tMessage.GetItem ( "content" ), sContent );
	sContent.MoveTo ( tReply.m_sContent );

	JsonObj_c tCalls = tMessage.GetItem ( "tool_calls" );
	if ( tCalls && tCalls.IsArray() )
		for ( const auto & tCall : tCalls )
		{
			JsonObj_c tFunction = tCall.GetItem ( "function" );
			if ( tFunction )
				AddToolArguments ( tFunction, tReply );
		}
	return true;
}

// providers may quote the key in their messages
static CSphString HideKey ( const CSphString & sMessage, const CSphString & sKey )
{
	if ( sKey.IsEmpty() || sMessage.IsEmpty() )
		return sMessage;

	StringBuilder_c sResult;
	const char * szFrom = sMessage.cstr();
	for ( const char * szKey = strstr ( szFrom, sKey.cstr() ); szKey; szKey = strstr ( szFrom, sKey.cstr() ) )
	{
		sResult.AppendRawChunk ( { szFrom, int ( szKey-szFrom ) } );
		sResult << "HIDDEN";
		szFrom = szKey + sKey.Length();
	}
	sResult << szFrom;
	return (CSphString)sResult;
}

static CSphString GetLlmError ( const JsonObj_c & tRoot )
{
	JsonObj_c tError = tRoot ? tRoot.GetItem ( "error" ) : JsonNull;
	if ( tError && tError.IsStr() )
		return tError.StrVal();

	JsonObj_c tMessage = tError && tError.IsObj() ? tError.GetItem ( "message" ) : JsonNull;
	return tMessage && tMessage.IsStr() ? tMessage.StrVal() : CSphString();
}

static std::function<bool()> MakeCallerGoneCheck()
{
	const int iSock = ClientTaskInfo_t::Info().GetSocket();
	// the check runs on the curl thread, so it takes what it needs of the session with it
	const ClientTaskInfo_t * pSession = &ClientTaskInfo_t::Info();
	return [iSock,pSession] { return sphInterrupted() || pSession->GetKilled() || ( iSock>=0 && sphNBSockEof ( iSock ) ); };
}

bool IsLlmCallerGone()
{
	return MakeCallerGoneCheck()();
}

// where and with which key the model is asked
struct LlmTarget_t
{
	const LlmProvider_t *	m_pProvider = nullptr;
	CSphString				m_sName;	///< the model as the provider knows it
	CSphString				m_sKey;
	CSphString				m_sUrl;
};

// without a key nothing is sent to the provider; only a URL given by the user may need none
static bool ResolveLlm ( const LlmModel_t & tModel, LlmTarget_t & tTarget, CSphString & sError )
{
	const char * szId = tModel.m_sId.cstr();
	const char * szColon = szId ? strchr ( szId, ':' ) : nullptr;
	const CSphString sProvider = tModel.m_sId.SubString ( 0, szColon ? int ( szColon-szId ) : 0 );

	const LlmProvider_t * pProvider = nullptr;
	for ( const auto & tProvider : g_dLlmProviders )
		if ( szColon && sProvider==tProvider.m_szName )
			pProvider = &tProvider;

	if ( !pProvider )
	{
		sError.SetSprintf ( "unsupported provider '%s', supported: openai, openrouter", sProvider.scstr() );
		return false;
	}

	tTarget.m_pProvider = pProvider;
	tTarget.m_sName = szColon+1;
	tTarget.m_sKey = tModel.m_sApiKey.IsEmpty() ? CSphString ( getenv ( pProvider->m_szKeyVariable ) ) : tModel.m_sApiKey;
	tTarget.m_sUrl = tModel.m_sBaseUrl.IsEmpty() ? CSphString ( pProvider->m_szUrl ) : tModel.m_sBaseUrl;
	if ( tTarget.m_sKey.IsEmpty() && tModel.m_sBaseUrl.IsEmpty() )
	{
		sError.SetSprintf ( "%s API key is not set: use api_key or the environment variable %s", pProvider->m_szName, pProvider->m_szKeyVariable );
		return false;
	}
	return true;
}

bool CheckLlmModel ( const LlmModel_t & tModel, CSphString & sError )
{
	LlmTarget_t tTarget;
	return ResolveLlm ( tModel, tTarget, sError );
}

bool AskLlm ( const LlmModel_t & tModel, const LlmRequest_t & tRequest, LlmReply_t & tReply, CSphString & sError )
{
	LlmTarget_t tTarget;
	if ( !ResolveLlm ( tModel, tTarget, sError ) )
		return false;

	const LlmProvider_t * pProvider = tTarget.m_pProvider;
	const CSphString & sKey = tTarget.m_sKey;
	const char * szProvider = pProvider->m_szName;

	StrVec_t dHeaders;
	dHeaders.Add ( "Content-Type: application/json" );
	if ( !sKey.IsEmpty() )
		dHeaders.Add().SetSprintf ( "Authorization: Bearer %s", sKey.cstr() );

	const CSphString sBody = MakeLlmBody ( tTarget.m_sName, tRequest, pProvider->m_bResponsesApi );
	long iStatus = 0;
	auto [bSent, sReply] = PostUrlAbortable ( tTarget.m_sUrl, FromStr ( sBody ), dHeaders, tModel.m_iTimeoutS ? tModel.m_iTimeoutS : LLM_DEFAULT_TIMEOUT_S, MakeCallerGoneCheck(), LLM_MAX_REPLY_BYTES, iStatus );
	if ( !bSent )
	{
		sError = HideKey ( sReply, sKey );
		return false;
	}

	// the reply is untrusted and may be deeply nested
	return Threads::Coro::ContinueBool ( LLM_JSON_STACK, [&] {
		JsonObj_c tRoot ( sReply.scstr() );
		const CSphString sApiError = GetLlmError ( tRoot );
		if ( iStatus>=HTTP_FIRST_NOT_SUCCESS || !sApiError.IsEmpty() )
		{
			sError.SetSprintf ( "%s API error %d", szProvider, (int)iStatus );
			if ( !sApiError.IsEmpty() )
				sError.SetSprintf ( "%s: %s", CSphString ( sError ).cstr(), HideKey ( sApiError, sKey ).cstr() );
			return false;
		}

		const bool bParsed = tRoot && ( pProvider->m_bResponsesApi ? ParseResponsesReply ( tRoot, tReply ) : ParseCompletionsReply ( tRoot, tReply ) );
		if ( !bParsed )
			sError.SetSprintf ( "invalid reply of %s API", szProvider );
		return bParsed;
	} );
}
