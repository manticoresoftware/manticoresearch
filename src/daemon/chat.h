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
#include "sphinxjson.h"

/// the system tables of a chat model, which keep its settings and the history of its conversations
CSphString ChatModelTable ( const CSphString & sModel );
CSphString ChatHistoryTable ( const CSphString & sModel );

/// bring the table of CALL CHAT into the form in which the search opens it, so that permissions are checked for that name
void PrepareChatStmt ( SqlStmt_t & tStmt );

/// the current request is a chat one and is not passed to Buddy when it fails
void SkipBuddyForChat();

/// CREATE, SHOW, DESCRIBE and DROP CHAT MODEL
void HandleChatModel ( RowBuffer_i & tOut, const SqlStmt_t & tStmt );

/// CALL CHAT ( query, table, model [, conversation_uuid [, vector_field [, search_strategy]]] )
void HandleCallChat ( RowBuffer_i & tOut, const SqlStmt_t & tStmt );

/// turn the "chat" object of a /search request into the equivalent CALL CHAT
bool ParseChatRequest ( const JsonObj_c & tChat, SqlStmt_t & tStmt, CSphString & sError );
