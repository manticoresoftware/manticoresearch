//
// Copyright (c) 2017-2026, Manticore Software LTD (https://manticoresearch.com)
// All rights reserved
//
// This program is free software; you can redistribute it and/or modify
// it under the terms of the GNU General Public License. You should have
// received a copy of the GPL license along with this program; if you
// did not, you can find it at http://www.gnu.org/
//

#pragma once

#include "chat_history.h"
#include "llm_client.h"

/// the prompts: whether a message needs a search, and the question of the answer

static constexpr int CHAT_ANSWER_TOKENS = 4096;
static constexpr float CHAT_TEMPERATURE = 0.1f;

struct ChatRoute_t
{
	bool		m_bSearch = false;
	CSphString	m_sQuestion;
	CSphString	m_sExclude;
	StrVec_t	m_dTerms;	///< full-text terms of hybrid search
};

bool RouteConversation ( const LlmModel_t & tModel, const CSphString & sQuery, const ChatHistory_t & tHistory, bool bHybrid, ChatRoute_t & tRoute, CSphString & sError );
CSphString MakeAnswerPrompt ( const CSphString & sQuery, const CSphString & sContext, const ChatHistory_t & tHistory, CSphString sCustom, bool bSmallTalk );
