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

/// the history of a conversation: the turns which the user had, and the documents which he rejected

struct ChatRequest_t
{
	CSphString	m_sQuery;
	CSphString	m_sTable;
	CSphString	m_sModel;
	CSphString	m_sUuid;
	CSphString	m_sVectorField;
	bool		m_bHybrid = false;
};

struct ChatMessage_t
{
	CSphString m_sRole;
	CSphString m_sText;
};

struct ChatHistory_t
{
	CSphVector<ChatMessage_t>	m_dMessages;	///< 'user' and 'assistant', oldest first
	StrVec_t					m_dExcluded;	///< ids of documents the user rejected
};

bool LoadHistory ( const CSphString & sModel, const CSphString & sUuid, const CSphString & sTable, ChatHistory_t & tHistory, CSphString & sError );
bool SaveTurn ( const ChatRequest_t & tRequest, const CSphString & sModel, const CSphString & sAnswer, const CSphString & sTable, const StrVec_t * pExcluded, CSphString & sError );

// the history as the answer and the routing prompts get it
CSphString FormatHistoryJson ( const ChatHistory_t & tHistory );
CSphString FormatHistoryLines ( const ChatHistory_t & tHistory );
