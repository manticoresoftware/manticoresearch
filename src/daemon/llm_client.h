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

#include "searchdaemon.h"

/// which language model to ask. An empty key or URL means the provider's default
struct LlmModel_t
{
	CSphString	m_sId;			///< 'provider:model'
	CSphString	m_sApiKey;
	CSphString	m_sBaseUrl;
	int			m_iTimeoutS = 0;
};

/// cJSON recurses over up to 1000 nested levels, so JSON from the network is parsed on such a stack, as /search does
inline constexpr int LLM_JSON_STACK = 1024*1024;

/// a function which the model has to call instead of answering
struct LlmTool_t
{
	CSphString	m_sName;
	CSphString	m_sDescription;
	CSphString	m_sParameters;	///< JSON schema of the arguments
};

struct LlmRequest_t
{
	CSphString			m_sPrompt;
	float				m_fTemperature = 0.0f;
	int					m_iMaxTokens = 0;
	bool				m_bSampling = false;	///< send top_p, if the model takes it
	const LlmTool_t *	m_pTool = nullptr;
};

struct LlmReply_t
{
	CSphString	m_sContent;
	StrVec_t	m_dToolArguments;	///< arguments of every tool call, as JSON
};

/// the provider is supported, and a request to it has a key or goes to the model's own URL
bool CheckLlmModel ( const LlmModel_t & tModel, CSphString & sError );

/// send one request and wait for the answer. No table may be locked by the caller.
/// sError never contains the key
bool AskLlm ( const LlmModel_t & tModel, const LlmRequest_t & tRequest, LlmReply_t & tReply, CSphString & sError );

/// the client closed the connection, or the daemon is shutting down
bool IsLlmCallerGone();
