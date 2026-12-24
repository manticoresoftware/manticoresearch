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
static constexpr long HTTP_TOO_MANY_REQUESTS = 429;
static constexpr long HTTP_FIRST_SERVER_ERROR = 500;
static constexpr int LLM_MAX_REPLY_BYTES = 16*1024*1024;
static constexpr int LLM_MAX_RETRIES = 3;
static constexpr int LLM_FIRST_RETRY_PAUSE_MS = 1000;	// doubled before every next retry
static constexpr int LLM_CANCEL_CHECK_MS = 100;
static constexpr const char * ANTHROPIC_VERSION = "2026-10-21";
static constexpr const char * MINIMAX_VERSION = "2023-06-01";	// its copy of the Messages API knows this one

// which of temperature and top_p a model takes
enum class Sampling_e { ALL, TEMPERATURE, NONE };

// the shape of requests and replies
struct LlmForm_t
{
	void ( *m_fnAddHeaders ) ( const CSphString & sKey, StrVec_t & dHeaders );
	CSphString ( *m_fnMakeBody ) ( const CSphString & sModel, const LlmRequest_t & tRequest, Sampling_e eSampling );
	bool ( *m_fnParseReply ) ( const JsonObj_c & tRoot, LlmReply_t & tReply );
};

// a key may be a token of several KB, which SetSprintf would cut
static void AddKeyHeader ( const char * szPrefix, const CSphString & sKey, StrVec_t & dHeaders )
{
	if ( sKey.IsEmpty() )
		return;

	StringBuilder_c sHeader;
	sHeader << szPrefix << sKey.cstr();
	sHeader.MoveTo ( dHeaders.Add() );
}

static void AddBearerHeader ( const CSphString & sKey, StrVec_t & dHeaders )
{
	AddKeyHeader ( "Authorization: Bearer ", sKey, dHeaders );
}

static void AddAnthropicHeaders ( const CSphString & sKey, StrVec_t & dHeaders )
{
	AddKeyHeader ( "x-api-key: ", sKey, dHeaders );
	dHeaders.Add().SetSprintf ( "anthropic-version: %s", ANTHROPIC_VERSION );
}

static void AddMinimaxHeaders ( const CSphString & sKey, StrVec_t & dHeaders )
{
	AddBearerHeader ( sKey, dHeaders );
	dHeaders.Add().SetSprintf ( "anthropic-version: %s", MINIMAX_VERSION );
}

static void AddPrompt ( JsonObj_c & tBody, const char * szName, const CSphString & sPrompt )
{
	JsonObj_c tMessage;
	tMessage.AddStr ( "role", "user" );
	tMessage.AddStr ( "content", sPrompt );
	JsonObj_c tMessages ( true );
	tMessages.AddItem ( tMessage );
	tBody.AddItem ( szName, tMessages );
}

static void AddSampling ( JsonObj_c & tBody, const LlmRequest_t & tRequest, Sampling_e eSampling )
{
	if ( eSampling==Sampling_e::NONE )
		return;

	tBody.AddFlt ( "temperature", tRequest.m_fTemperature );
	if ( tRequest.m_bSampling && eSampling==Sampling_e::ALL )
		tBody.AddInt ( "top_p", 1 );
}

static JsonObj_c MakeFunction ( const LlmTool_t & tTool, const char * szParameters )
{
	JsonObj_c tFunction;
	tFunction.AddStr ( "name", tTool.m_sName );
	tFunction.AddStr ( "description", tTool.m_sDescription );
	JsonObj_c tParameters ( tTool.m_sParameters.cstr() );
	tFunction.AddItem ( szParameters, tParameters );
	return tFunction;
}

static void AddTools ( JsonObj_c & tBody, JsonObj_c & tTool )
{
	JsonObj_c tTools ( true );
	tTools.AddItem ( tTool );
	tBody.AddItem ( "tools", tTools );
}

static CSphString MakeResponsesBody ( const CSphString & sModel, const LlmRequest_t & tRequest, Sampling_e eSampling )
{
	JsonObj_c tBody;
	tBody.AddStr ( "model", sModel );
	AddPrompt ( tBody, "input", tRequest.m_sPrompt );
	AddSampling ( tBody, tRequest, eSampling );
	tBody.AddInt ( "max_output_tokens", tRequest.m_iMaxTokens );
	if ( tRequest.m_pTool )
	{
		JsonObj_c tTool = MakeFunction ( *tRequest.m_pTool, "parameters" );
		tTool.AddStr ( "type", "function" );
		AddTools ( tBody, tTool );
	}
	return tBody.AsString();
}

static CSphString MakeCompletionsBody ( const CSphString & sModel, const LlmRequest_t & tRequest, Sampling_e eSampling )
{
	JsonObj_c tBody;
	tBody.AddStr ( "model", sModel );
	AddPrompt ( tBody, "messages", tRequest.m_sPrompt );
	AddSampling ( tBody, tRequest, eSampling );
	tBody.AddInt ( "max_tokens", tRequest.m_iMaxTokens );
	if ( tRequest.m_pTool )
	{
		JsonObj_c tFunction = MakeFunction ( *tRequest.m_pTool, "parameters" );
		JsonObj_c tTool;
		tTool.AddStr ( "type", "function" );
		tTool.AddItem ( "function", tFunction );
		AddTools ( tBody, tTool );
		tBody.AddStr ( "tool_choice", "auto" );
	}
	return tBody.AsString();
}

static CSphString MakeMessagesBody ( const CSphString & sModel, const LlmRequest_t & tRequest, Sampling_e eSampling )
{
	JsonObj_c tBody;
	tBody.AddStr ( "model", sModel );
	tBody.AddStr ( "system", "You are a helpful assistant." );
	AddPrompt ( tBody, "messages", tRequest.m_sPrompt );
	AddSampling ( tBody, tRequest, eSampling );
	tBody.AddInt ( "max_tokens", tRequest.m_iMaxTokens );
	if ( tRequest.m_pTool )
	{
		JsonObj_c tTool = MakeFunction ( *tRequest.m_pTool, "input_schema" );
		AddTools ( tBody, tTool );
		JsonObj_c tChoice;
		tChoice.AddStr ( "type", "auto" );
		tBody.AddItem ( "tool_choice", tChoice );
	}
	return tBody.AsString();
}

static void AddToolArguments ( const JsonObj_c & tArguments, LlmReply_t & tReply )
{
	if ( tArguments )
		tReply.m_dToolArguments.Add ( tArguments.IsStr() ? tArguments.StrVal() : tArguments.AsString() );
}

static void AppendContent ( const JsonObj_c & tText, StringBuilder_c & sContent )
{
	if ( tText && tText.IsStr() )
		sContent << tText.SzVal();
}

static bool IsItemType ( const JsonObj_c & tItem, const char * szType )
{
	JsonObj_c tType = tItem.GetItem ( "type" );
	return tType && tType.IsStr() && tType.StrVal()==szType;
}

static bool ParseResponsesReply ( const JsonObj_c & tRoot, LlmReply_t & tReply )
{
	JsonObj_c tOutput = tRoot.GetItem ( "output" );
	if ( !tOutput || !tOutput.IsArray() )
		return false;

	StringBuilder_c sContent;
	for ( const auto & tItem : tOutput )
	{
		if ( IsItemType ( tItem, "function_call" ) )
			AddToolArguments ( tItem.GetItem ( "arguments" ), tReply );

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
				AddToolArguments ( tFunction.GetItem ( "arguments" ), tReply );
		}
	return true;
}

static bool ParseMessagesReply ( const JsonObj_c & tRoot, LlmReply_t & tReply )
{
	JsonObj_c tBlocks = tRoot.GetItem ( "content" );
	if ( !tBlocks || !tBlocks.IsArray() )
		return false;

	StringBuilder_c sContent;
	for ( const auto & tBlock : tBlocks )
	{
		if ( IsItemType ( tBlock, "tool_use" ) )
			AddToolArguments ( tBlock.GetItem ( "input" ), tReply );
		else if ( IsItemType ( tBlock, "text" ) )
			AppendContent ( tBlock.GetItem ( "text" ), sContent );
	}
	sContent.MoveTo ( tReply.m_sContent );
	return true;
}

static const LlmForm_t g_tResponses = { AddBearerHeader, MakeResponsesBody, ParseResponsesReply };
static const LlmForm_t g_tCompletions = { AddBearerHeader, MakeCompletionsBody, ParseCompletionsReply };
static const LlmForm_t g_tMessages = { AddAnthropicHeaders, MakeMessagesBody, ParseMessagesReply };
static const LlmForm_t g_tMinimaxMessages = { AddMinimaxHeaders, MakeMessagesBody, ParseMessagesReply };

static bool StartsWith ( const char * szModel, const char * szPrefix )
{
	return strncmp ( szModel, szPrefix, strlen ( szPrefix ) )==0;
}

static Sampling_e SampleAll ( const char * ) { return Sampling_e::ALL; }
static Sampling_e SampleNone ( const char * ) { return Sampling_e::NONE; }
static Sampling_e SampleTemperature ( const char * ) { return Sampling_e::TEMPERATURE; }

// reasoning models answer 400 to sampling settings
static Sampling_e SampleOpenAI ( const char * szModel )
{
	for ( const char * szPrefix : { "o1", "o2", "o3", "o4", "gpt-5", "gpt-6", "gpt-daybreak" } )
		if ( StartsWith ( szModel, szPrefix ) )
			return Sampling_e::NONE;
	return Sampling_e::ALL;
}

static Sampling_e SampleMoonshot ( const char * szModel )
{
	CSphString sModel ( szModel );
	sModel.ToLower();
	for ( const char * szFixed : { "kimi-k2.6", "kimi-k2.7", "kimi-k3" } )
		if ( strstr ( sModel.scstr(), szFixed ) )
			return Sampling_e::NONE;
	return Sampling_e::TEMPERATURE;
}

static Sampling_e SampleGemini ( const char * szModel )
{
	CSphString sModel ( szModel );
	sModel.ToLower();
	for ( const char * szFixed : { "gemini-4", "gemini-3.6", "gemini-3.7", "gemini-3.8" } )
		if ( strstr ( sModel.scstr(), szFixed ) )
			return Sampling_e::NONE;
	return Sampling_e::ALL;
}

// a router: the rule is the one of the vendor of the model
static Sampling_e SampleOpenCode ( const char * szModel )
{
	CSphString sModel ( szModel );
	sModel.ToLower();
	const char * szLower = sModel.scstr();
	if ( StartsWith ( szLower, "claude" ) )
		return Sampling_e::NONE;
	if ( StartsWith ( szLower, "gpt" ) )
		return SampleOpenAI ( szLower );
	if ( StartsWith ( szLower, "kimi" ) )
		return SampleMoonshot ( szLower );
	return Sampling_e::ALL;
}

// names, addresses and variables are those of octolib, the library Buddy asked the providers with
struct LlmProvider_t
{
	const char * m_szName;
	const char * m_szUrl;
	const char * m_szUrlVariable;
	const char * m_szKeyVariable;
	const LlmForm_t * m_pForm;
	Sampling_e ( *m_fnSampling ) ( const char * szModel );
	bool m_bKeyOptional = false;
	const char * m_szOtherKeyVariable = nullptr;
};

static const LlmProvider_t g_dLlmProviders[] =
{
	{ "openai", "https://api.openai.com/v1/responses", "OPENAI_API_URL", "OPENAI_API_KEY", &g_tResponses, SampleOpenAI },
	{ "openrouter", "https://openrouter.ai/api/v1/chat/completions", "OPENROUTER_API_URL", "OPENROUTER_API_KEY", &g_tCompletions, SampleAll },
	{ "anthropic", "https://api.anthropic.com/v1/messages", "ANTHROPIC_API_URL", "ANTHROPIC_API_KEY", &g_tMessages, SampleNone },
	{ "alibaba", "https://dashscope-intl.aliyuncs.com/compatible-mode/v1/chat/completions", "ALIBABA_API_URL", "ALIBABA_API_KEY", &g_tCompletions, SampleAll },
	{ "byteplus", "https://ark.ap-southeast.bytepluses.com/api/v3/chat/completions", "BYTEPLUS_API_URL", "BYTEPLUS_API_KEY", &g_tCompletions, SampleAll },
	{ "cerebras", "https://api.cerebras.ai/v1/chat/completions", "CEREBRAS_API_URL", "CEREBRAS_API_KEY", &g_tCompletions, SampleAll },
	{ "deepseek", "https://api.deepseek.com/chat/completions", "DEEPSEEK_API_URL", "DEEPSEEK_API_KEY", &g_tCompletions, SampleNone },
	{ "featherless", "https://api.featherless.ai/v1/chat/completions", "FEATHERLESS_API_URL", "FEATHERLESS_API_KEY", &g_tCompletions, SampleAll },
	{ "fireworks", "https://api.fireworks.ai/inference/v1/chat/completions", "FIREWORKS_API_URL", "FIREWORKS_API_KEY", &g_tCompletions, SampleAll },
	{ "google-studio", "https://generativelanguage.googleapis.com/v1beta/openai/chat/completions", "GOOGLE_STUDIO_API_URL", "GOOGLE_STUDIO_API_KEY", &g_tCompletions, SampleGemini },
	{ "groq", "https://api.groq.com/openai/v1/chat/completions", "GROQ_API_URL", "GROQ_API_KEY", &g_tCompletions, SampleAll },
	{ "hetzner", "https://inference.hetzner.com/api/v1/chat/completions", "HETZNER_API_URL", "HETZNER_API_KEY", &g_tCompletions, SampleAll },
	{ "inception", "https://api.inceptionlabs.ai/v1/chat/completions", "INCEPTION_API_URL", "INCEPTION_API_KEY", &g_tCompletions, SampleTemperature },
	{ "isoquant", "https://api.isoquant.ai/v1/chat/completions", "ISOQUANT_API_URL", "ISOQUANT_API_KEY", &g_tCompletions, SampleAll },
	{ "kimi", "https://api.moonshot.ai/v1/chat/completions", "MOONSHOT_API_URL", "MOONSHOT_API_KEY", &g_tCompletions, SampleMoonshot },
	{ "local", "http://localhost:11434/v1/chat/completions", "LOCAL_API_URL", "LOCAL_API_KEY", &g_tCompletions, SampleAll, true },
	{ "meta", "https://api.meta.ai/v1/chat/completions", "META_API_URL", "META_API_KEY", &g_tCompletions, SampleAll, false, "MODEL_API_KEY" },
	{ "minimax", "https://api.minimax.io/anthropic/v1/messages", "MINIMAX_API_URL", "MINIMAX_API_KEY", &g_tMinimaxMessages, SampleNone },
	{ "moonshot", "https://api.moonshot.ai/v1/chat/completions", "MOONSHOT_API_URL", "MOONSHOT_API_KEY", &g_tCompletions, SampleMoonshot },
	{ "nvidia", "https://integrate.api.nvidia.com/v1/chat/completions", "NVIDIA_API_URL", "NVIDIA_API_KEY", &g_tCompletions, SampleAll },
	{ "ollama", "https://ollama.com/v1/chat/completions", "OLLAMA_API_URL", "OLLAMA_API_KEY", &g_tCompletions, SampleAll, true },
	{ "opencode-go", "https://opencode.ai/zen/go/v1/chat/completions", "OPENCODE_GO_API_URL", "OPENCODE_API_KEY", &g_tCompletions, SampleOpenCode },
	{ "opencode-zen", "https://opencode.ai/zen/v1/chat/completions", "OPENCODE_ZEN_API_URL", "OPENCODE_API_KEY", &g_tCompletions, SampleOpenCode },
	{ "reflection", "https://api.reflection.ai/openai/v1/chat/completions", "REFLECTION_API_URL", "REFLECTION_API_KEY", &g_tCompletions, SampleAll },
	{ "tinker", "https://tinker.thinkingmachines.dev/services/tinker-prod/oai/api/v1/chat/completions", "TINKER_API_URL", "TINKER_API_KEY", &g_tCompletions, SampleAll },
	{ "together", "https://api.together.xyz/v1/chat/completions", "TOGETHER_API_URL", "TOGETHER_API_KEY", &g_tCompletions, SampleAll },
	{ "webwright", "https://webwright.ai/v1/chat/completions", "WEBWRIGHT_API_URL", "WEBWRIGHT_API_KEY", &g_tCompletions, SampleAll },
	{ "xai", "https://api.x.ai/v1/responses", "XAI_API_URL", "XAI_API_KEY", &g_tResponses, SampleNone },
	{ "xiaomi", "https://api.xiaomimimo.com/v1/chat/completions", "XIAOMI_API_URL", "XIAOMI_API_KEY", &g_tCompletions, SampleAll },
	{ "zai", "https://api.z.ai/api/paas/v4/chat/completions", "ZAI_API_URL", "ZAI_API_KEY", &g_tCompletions, SampleAll }
};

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

static const LlmProvider_t * FindProvider ( const CSphString & sName )
{
	for ( const auto & tProvider : g_dLlmProviders )
		if ( strcasecmp ( sName.scstr(), tProvider.m_szName )==0 )
			return &tProvider;
	return nullptr;
}

static CSphString GetEnvironment ( const char * szVariable )
{
	return CSphString ( szVariable ? getenv ( szVariable ) : nullptr );
}

// without a key nothing is sent to the provider; a URL given by the user may need none
static bool ResolveLlm ( const LlmModel_t & tModel, LlmTarget_t & tTarget, CSphString & sError )
{
	const char * szId = tModel.m_sId.cstr();
	const char * szColon = szId ? strchr ( szId, ':' ) : nullptr;
	CSphString sProvider = tModel.m_sId.SubString ( 0, szColon ? int ( szColon-szId ) : 0 );
	sProvider.Trim();

	const LlmProvider_t * pProvider = szColon ? FindProvider ( sProvider ) : nullptr;
	if ( !pProvider )
	{
		StringBuilder_c sSupported ( ", " );
		for ( const auto & tProvider : g_dLlmProviders )
			sSupported << tProvider.m_szName;
		sError.SetSprintf ( "unsupported provider '%s', supported: %s", sProvider.scstr(), sSupported.cstr() );
		return false;
	}

	tTarget.m_pProvider = pProvider;
	tTarget.m_sName = szColon+1;
	tTarget.m_sName.Trim();

	tTarget.m_sKey = tModel.m_sApiKey;
	if ( tTarget.m_sKey.IsEmpty() )
		tTarget.m_sKey = GetEnvironment ( pProvider->m_szKeyVariable );
	if ( tTarget.m_sKey.IsEmpty() )
		tTarget.m_sKey = GetEnvironment ( pProvider->m_szOtherKeyVariable );

	// base_url of the model, else the server's own setting, else the public address
	tTarget.m_sUrl = tModel.m_sBaseUrl;
	if ( tTarget.m_sUrl.IsEmpty() )
		tTarget.m_sUrl = GetEnvironment ( pProvider->m_szUrlVariable );
	if ( tTarget.m_sUrl.IsEmpty() )
		tTarget.m_sUrl = pProvider->m_szUrl;

	if ( tTarget.m_sKey.IsEmpty() && tModel.m_sBaseUrl.IsEmpty() && !pProvider->m_bKeyOptional )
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

// wait between retries, in steps to notice a cancelled query
static bool PauseUnlessGone ( int iPauseMs, const std::function<bool()> & fnGone )
{
	for ( int iWaited = 0; iWaited<iPauseMs; iWaited+=LLM_CANCEL_CHECK_MS )
	{
		if ( fnGone() )
			return false;
		Threads::Coro::SleepMsec ( LLM_CANCEL_CHECK_MS );
	}
	return !fnGone();
}

// a busy or failing provider is asked again, all of it within the timeout of the model
static std::pair<bool,CSphString> PostWithRetries ( const CSphString & sUrl, const CSphString & sBody, const StrVec_t & dHeaders, int iTimeoutS, long & iStatus )
{
	const int64_t tmDeadline = sphMicroTimer() + int64_t ( iTimeoutS )*1000000;
	const std::function<bool()> fnGone = MakeCallerGoneCheck();
	int iLeftS = iTimeoutS;
	for ( int iRetry = 0; ; ++iRetry )
	{
		auto tResult = PostUrlAbortable ( sUrl, FromStr ( sBody ), dHeaders, iLeftS, fnGone, LLM_MAX_REPLY_BYTES, iStatus );
		const bool bRetryable = tResult.first && ( iStatus==HTTP_TOO_MANY_REQUESTS || iStatus>=HTTP_FIRST_SERVER_ERROR );
		if ( !bRetryable || iRetry==LLM_MAX_RETRIES )
			return tResult;

		const int iPauseMs = LLM_FIRST_RETRY_PAUSE_MS << iRetry;
		const int64_t tmLeft = tmDeadline - sphMicroTimer() - int64_t ( iPauseMs )*1000;
		if ( tmLeft<=0 || !PauseUnlessGone ( iPauseMs, fnGone ) )
			return tResult;
		iLeftS = int ( ( tmLeft+999999 )/1000000 );
	}
}

bool AskLlm ( const LlmModel_t & tModel, const LlmRequest_t & tRequest, LlmReply_t & tReply, CSphString & sError )
{
	LlmTarget_t tTarget;
	if ( !ResolveLlm ( tModel, tTarget, sError ) )
		return false;

	const LlmProvider_t * pProvider = tTarget.m_pProvider;
	const LlmForm_t & tForm = *pProvider->m_pForm;
	const CSphString & sKey = tTarget.m_sKey;
	const char * szProvider = pProvider->m_szName;

	StrVec_t dHeaders;
	dHeaders.Add ( "Content-Type: application/json" );
	tForm.m_fnAddHeaders ( sKey, dHeaders );

	const CSphString sBody = tForm.m_fnMakeBody ( tTarget.m_sName, tRequest, pProvider->m_fnSampling ( tTarget.m_sName.scstr() ) );
	long iStatus = 0;
	auto [bSent, sReply] = PostWithRetries ( tTarget.m_sUrl, sBody, dHeaders, tModel.m_iTimeoutS ? tModel.m_iTimeoutS : LLM_DEFAULT_TIMEOUT_S, iStatus );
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

		const bool bParsed = tRoot && tForm.m_fnParseReply ( tRoot, tReply );
		if ( !bParsed )
			sError.SetSprintf ( "invalid reply of %s API", szProvider );
		return bParsed;
	} );
}
