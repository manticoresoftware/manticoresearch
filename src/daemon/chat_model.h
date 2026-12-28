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
#include "searchdsql.h"

/// a chat model: its options, and how it is created, read and removed

static constexpr int CHAT_DEFAULT_RETRIEVAL_LIMIT = 5;
static constexpr int CHAT_DEFAULT_DOCUMENT_LENGTH = 2000;

struct ChatModel_t
{
	int64_t		m_iId = 0;
	int64_t		m_iCreatedAt = 0;
	int64_t		m_iUpdatedAt = 0;
	CSphString	m_sName;
	CSphString	m_sDescription;
	CSphString	m_sModel;
	CSphString	m_sSettings;	///< JSON object
};

/// options of a model by name
using ChatOptions_t = CSphVector<std::pair<CSphString, CSphString>>;

/// letters, digits and underscores, not starting with a digit
bool IsChatIdentifier ( const char * szName );

bool LoadModel ( const CSphString & sName, ChatModel_t & tModel, CSphString & sError );
/// fails when the stored settings are damaged
bool ReadSettings ( const ChatModel_t & tModel, ChatOptions_t & dSettings, CSphString & sError );
CSphString GetSetting ( const ChatOptions_t & dSettings, const char * szName );
int GetIntSetting ( const ChatOptions_t & dSettings, const char * szName, int iDefault );

bool CreateModel ( const SqlStmt_t & tStmt, CSphString & sError );
bool DropModel ( const SqlStmt_t & tStmt, CSphString & sError );
