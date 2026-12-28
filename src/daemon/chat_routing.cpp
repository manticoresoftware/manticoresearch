//
// Copyright (c) 2017-2026, Manticore Software LTD (https://manticoresearch.com)
// All rights reserved
//
// This program is free software; you can redistribute it and/or modify
// it under the terms of the GNU General Public License. You should have
// received a copy of the GPL license along with this program; if you
// did not, you can find it at http://www.gnu.org/
//

#include "chat_routing.h"
#include "coroutine.h"
#include "sphinxjson.h"

static constexpr int CHAT_ROUTING_ATTEMPTS = 3;
static constexpr int CHAT_ROUTING_TOKENS = 1024;
static constexpr int CHAT_MAX_LEXICAL_TERMS = 4;

enum class RouteError_e
{
	NONE,
	CHAT_FIELDS,
	TERMS,
	OTHER
};

static const char * g_szRoutePrompt =
	"You route a user message in a retrieval-augmented conversation.\n\n"
	"Routes:\n"
	"- SEARCH: The user asks for new information, corrects the previous "
	"query, clarifies meaning, adds constraints, changes topic, or questions applicability.\n"
	"- CHAT: The message does not request indexed information, "
	"such as a greeting, farewell, thanks, casual social question, or acknowledgement "
	"without a new request.\n\n"
	"Rules:\n"
	"- Corrections, clarifications, constraints, topic changes, and applicability challenges are SEARCH.\n"
	"- If the latest message names a subject to look up, choose SEARCH, even when it is "
	"a short reply to the assistant's clarifying question or invitation to pick another subject. "
	"Naming a new subject is a topic change, not CHAT. Do not infer a search request from "
	"a greeting, thanks, or acknowledgement that merely mentions an earlier subject.\n"
	"- If the conversation history only mentions an entity\n\t\t\tbut does not contain the requested detail, "
	"this is SEARCH.\n"
	"- Use CHAT only when no indexed information is requested, "
	"including \"Hello\", \"Bye\", \"thanks\", and \"How are you?\". A mixed message with a data request "
	"is SEARCH; shopping or purchase requests such as \"Buy\" are SEARCH, not CHAT. "
	"If unsure whether a factual question needs indexed data, choose SEARCH.\n"
	"- An acknowledgement such as \"I am satisfied for now\" is CHAT when it asks for no "
	"purchase, alternative, or new information, even if it mentions earlier results. "
	"Do not carry previous search fields into CHAT.\n"
	"- A message like \"I have heard enough; how can I buy?\" is SEARCH: the purchase "
	"question takes precedence over the conversational closing.\n"
	"- Positive or negative preferences and bare result rejections are SEARCH: "
	"search for similar alternatives using the relevant context; put named exclusions in exclude_query. "
	"Do not treat negative preferences and bare result rejections as CHAT.\n"
	"- For SEARCH, rewrite the user message as a standalone question "
	"using the latest message's subject and only earlier constraints that still apply. "
	"If the latest message changes the subject or category, do not cast the new subject as a subtype "
	"of the old one; do not append the old category unless the user explicitly connects them. "
	"Do not discard compatible qualifiers when the subject changes; keep them unless the latest "
	"message supersedes them. "
	"Resolve references to the same subject using the conversation history.\n"
	"- Put explicitly excluded subjects only in exclude_query.\n"
	"- Do not include excluded items in standalone_question.\n"
	"- For CHAT, standalone_question and exclude_query must be empty strings.\n";

static const char * g_szTermsRules =
	"- For SEARCH, set lexical_terms[0] to a short, distinctive anchor from the current "
	"message or relevant conversation history, and add at most three concrete terms that "
	"preserve the subject and its stated constraints across turns. Keep entity names and "
	"type terms separate unless the user gave an exact name. Do not invent attributes, "
	"names, or values, or fill the list with generic process or status phrases. "
	"Retain explicit constraints only while they apply to the current subject. "
	"Exclude explicitly rejected subjects. "
	"For SEARCH, always return at least one lexical term, including on short follow-ups; "
	"recover the subject from the applicable conversation history. "
	"Return plain terms, not MATCH syntax. "
	"For CHAT, lexical_terms must be empty.\n";

static LlmTool_t MakeRouteTool ( bool bHybrid, bool bSearchOnly )
{
	// a model fills the fields in the order of the schema, so the reason comes before the route: it explains first, then chooses
	StringBuilder_c sSchema;
	sSchema << R"({"type":"object","properties":{)"
		<< R"("exclude_query":{"type":"string","description":"Explicit item or topic to exclude from SEARCH results, empty otherwise."},)";
	if ( bHybrid )
		sSchema << R"("lexical_terms":{"type":"array","items":{"type":"string"},"maxItems":)" << CHAT_MAX_LEXICAL_TERMS << ","
			<< ( bSearchOnly ? R"("minItems":1,)" : "" )
			<< R"("description":"SEARCH requires 1 to 4 non-empty strings: primary anchor followed by up to 3 stated identity or constraint terms; CHAT requires []."},)";
	sSchema << R"("reason":{"type":"string","description":"Short routing explanation for logs."},)"
		<< R"("route":{"type":"string","enum":)" << ( bSearchOnly ? R"(["SEARCH"])" : R"(["SEARCH","CHAT"])" )
		<< R"(,"description":"SEARCH for indexed information; CHAT when no retrieval is requested."},)"
		<< R"("standalone_question":{"type":"string","description":"Standalone search question. Required for SEARCH, empty otherwise."})"
		<< R"(},"required":["route","standalone_question","exclude_query","reason")" << ( bHybrid ? R"(,"lexical_terms"]})" : "]}" );

	LlmTool_t tTool;
	tTool.m_sName = "route_conversation";
	tTool.m_sDescription = "Route a user message in a retrieval-augmented conversation.";
	sSchema.MoveTo ( tTool.m_sParameters );
	return tTool;
}

static bool GetRouteString ( const JsonObj_c & tArguments, const char * szName, CSphString & sValue )
{
	JsonObj_c tValue = tArguments.GetItem ( szName );
	if ( !tValue || !tValue.IsStr() )
		return false;

	sValue = tValue.StrVal();
	return true;
}

static RouteError_e ParseTerms ( const JsonObj_c & tArguments, StrVec_t & dTerms, CSphString & sError )
{
	static const char * szMissing = "Hybrid conversation query requires lexical terms for retrieval";
	JsonObj_c tTerms = tArguments.GetItem ( "lexical_terms" );
	if ( !tTerms || tTerms.IsNull() || ( tTerms.IsArray() && !tTerms.Size() ) )
	{
		sError = szMissing;
		return RouteError_e::TERMS;
	}

	if ( !tTerms.IsArray() || tTerms.Size()>CHAT_MAX_LEXICAL_TERMS )
	{
		sError = "Conversation query generation returned invalid lexical terms";
		return RouteError_e::TERMS;
	}

	for ( const auto & tTerm : tTerms )
	{
		CSphString sTerm = tTerm.IsStr() ? tTerm.StrVal() : CSphString();
		if ( sTerm.Trim().IsEmpty() )
		{
			sError = "Conversation query generation returned invalid lexical term";
			return RouteError_e::TERMS;
		}
		dTerms.Add ( sTerm );
	}

	return RouteError_e::NONE;
}

static RouteError_e ParseRoute ( const LlmReply_t & tReply, bool bHybrid, ChatRoute_t & tRoute, CSphString & sError )
{
	if ( tReply.m_dToolArguments.GetLength()!=1 )
	{
		sError = "Conversation query generation requires one tool call";
		return RouteError_e::OTHER;
	}

	JsonObj_c tArguments ( tReply.m_dToolArguments[0].scstr() );
	if ( !tArguments || !tArguments.IsObj() )
	{
		sError = "Conversation query generation returned invalid tool arguments";
		return RouteError_e::OTHER;
	}

	CSphString sRoute, sReason;
	if ( !GetRouteString ( tArguments, "route", sRoute ) || ( sRoute!="SEARCH" && sRoute!="CHAT" ) )
		sError = "Conversation routing returned invalid route";
	else if ( !GetRouteString ( tArguments, "standalone_question", tRoute.m_sQuestion ) )
		sError = "Conversation query generation returned invalid standalone question";
	else if ( !GetRouteString ( tArguments, "exclude_query", tRoute.m_sExclude ) )
		sError = "Conversation query generation returned invalid exclude query";
	else if ( !GetRouteString ( tArguments, "reason", sReason ) )
		sError = "Conversation routing returned invalid reason";

	if ( !sError.IsEmpty() )
		return RouteError_e::OTHER;

	tRoute.m_bSearch = sRoute=="SEARCH";
	if ( !tRoute.m_bSearch )
	{
		if ( tRoute.m_sQuestion.IsEmpty() && tRoute.m_sExclude.IsEmpty() )
			return RouteError_e::NONE;

		sError = "Conversation query generation returned invalid chat fields";
		return RouteError_e::CHAT_FIELDS;
	}

	tRoute.m_sExclude.Trim();
	if ( tRoute.m_sQuestion.Trim().IsEmpty() )
	{
		sError = "Conversation query generation returned empty search question";
		return RouteError_e::OTHER;
	}

	return bHybrid ? ParseTerms ( tArguments, tRoute.m_dTerms, sError ) : RouteError_e::NONE;
}

static CSphString MakeRetryPrompt ( const CSphString & sPrompt, RouteError_e eError, bool bHybrid, bool bSearchOnly )
{
	StringBuilder_c sRetry;
	if ( bSearchOnly )
		sRetry << "Repair the SEARCH route; provide non-empty lexical_terms.\n\n";

	sRetry << "Previous tool call failed validation. ";
	switch ( eError )
	{
	case RouteError_e::TERMS:
		sRetry << "SEARCH requires 1 to 4 non-empty lexical_terms: a JSON list of strings, "
			"not a missing field, empty list, scalar, or object. Choose a distinctive anchor "
			"from the current message or relevant history, plus up to three separate stated terms. "
			"Do not repeat the anchor. CHAT instead requires an empty list; do not choose CHAT "
			"just to avoid providing search terms.";
		break;

	case RouteError_e::CHAT_FIELDS:
		sRetry << "CHAT requires empty standalone_question and exclude_query" << ( bHybrid ? " and lexical_terms: []" : "" )
			<< ". Do not copy the previous search plan into an acknowledgement. If this message "
			"requests indexed information or a purchase, choose SEARCH and fill its search fields.";
		break;

	default:
		sRetry << "Call the tool again with a valid route and matching fields. "
			<< ( bHybrid ? "For hybrid SEARCH, lexical_terms must contain 1 to 4 non-empty strings "
				"with a distinctive anchor; for CHAT they must be empty."
				: "SEARCH requires a non-empty standalone_question; CHAT requires empty search fields." );
	}
	sRetry << "\n\n" << sPrompt.cstr();

	CSphString sResult;
	sRetry.MoveTo ( sResult );
	return sResult;
}

bool RouteConversation ( const LlmModel_t & tModel, const CSphString & sQuery, const ChatHistory_t & tHistory, bool bHybrid, ChatRoute_t & tRoute, CSphString & sError )
{
	StringBuilder_c sBuilder;
	sBuilder << g_szRoutePrompt << ( bHybrid ? g_szTermsRules : "" )
		<< "Do not answer the user. Only call the function.\n\n"
		<< "<Conversation history>\n" << FormatHistoryLines ( tHistory ).scstr() << "</Conversation history>\n"
		<< "<Question>\n  " << sQuery.scstr() << "</Question>";
	CSphString sPrompt;
	sBuilder.MoveTo ( sPrompt );

	LlmTool_t tTool = MakeRouteTool ( bHybrid, false );
	LlmRequest_t tRequest;
	tRequest.m_sPrompt = sPrompt;
	tRequest.m_fTemperature = CHAT_TEMPERATURE;
	tRequest.m_iMaxTokens = CHAT_ROUTING_TOKENS;
	tRequest.m_pTool = &tTool;

	bool bSearchOnly = false;
	for ( int iAttempt=1; ; ++iAttempt )
	{
		LlmReply_t tReply;
		if ( !AskLlm ( tModel, tRequest, tReply, sError ) )
		{
			StringBuilder_c sFull;
			sFull << "Conversation routing failed: LLM request failed: " << sError.cstr();
			sFull.MoveTo ( sError );
		} else
		{
			sError = "";
			tRoute = ChatRoute_t();
			RouteError_e eError = RouteError_e::OTHER;
			// the arguments are JSON written by the model, so they get the same stack as the reply
			Threads::Coro::ContinueBool ( CJSON_STACK_SIZE, [&] {
				eError = ParseRoute ( tReply, bHybrid, tRoute, sError );
				return true;
			} );
			if ( eError==RouteError_e::NONE && bSearchOnly && !tRoute.m_bSearch )
			{
				sError = "SEARCH-only routing repair returned CHAT";
				eError = RouteError_e::OTHER;
			}

			if ( eError==RouteError_e::NONE )
				return true;

			// the schema of both routes can't require terms for SEARCH only, so the last attempt drops CHAT
			bSearchOnly = bHybrid && iAttempt==CHAT_ROUTING_ATTEMPTS-1 && eError==RouteError_e::TERMS;
			tRequest.m_sPrompt = MakeRetryPrompt ( sPrompt, eError, bHybrid, bSearchOnly );
			tTool = MakeRouteTool ( bHybrid, bSearchOnly );
		}

		if ( iAttempt==CHAT_ROUTING_ATTEMPTS || IsLlmCallerGone() )
			return false;
	}
}

CSphString MakeAnswerPrompt ( const CSphString & sQuery, const CSphString & sContext, const ChatHistory_t & tHistory, CSphString sCustom, bool bSmallTalk )
{
	sCustom.Trim();
	const CSphString sHistory = FormatHistoryJson ( tHistory );
	StringBuilder_c sPrompt;
	if ( bSmallTalk )
	{
		if ( !sCustom.IsEmpty() )
			sPrompt << sCustom.cstr() << "\n";
		sPrompt << "Respond briefly and naturally in the same language to the conversational message "
			"unrelated to indexed data. "
			"Do not answer factual questions, recommend documents, or invent search results. "
			"<history>\n" << sHistory.cstr() << "\n</history>\n"
			"<message>" << sQuery.scstr() << "</message>";
	} else
	{
		if ( !sCustom.IsEmpty() )
			sPrompt << sCustom.cstr();
		else
			sPrompt.Sprintf ( "Respond conversationally. Response should be based ONLY on the provided history and context sections"
				"(IMPORTANT !!! You can't use your own knowledge to add anything that isn't mentioned there). "
				"Do not exceed the response token limit (%d), and end the answer cleanly before reaching it.", CHAT_ANSWER_TOKENS );

		sPrompt << " <main><history>\n```json\n" << sHistory.cstr() << "\n```\n</history>\n"
			"<context>" << sContext.scstr() << "</context>\n"
			"<query>" << sQuery.scstr() << "</query>\n"
			"</main>";
	}

	CSphString sResult;
	sPrompt.MoveTo ( sResult );
	return sResult;
}
