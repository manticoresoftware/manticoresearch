//
// Copyright (c) 2026, Manticore Software LTD (https://manticoresearch.com)
// All rights reserved
//
// This program is free software; you can redistribute it and/or modify
// it under the terms of the GNU General Public License. You should have
// received a copy of the GPL license along with this program; if you
// did not, you can find it at http://www.gnu.org/
//

#pragma once

#include "sphinxstd.h"

enum class AuthAction_e
{
	READ = 0,
	WRITE,
	SCHEMA,
	REPLICATION,
	ADMIN,
	BACKUP,

	UNKNOWN
};

struct UserPerm_t
{
	AuthAction_e m_eAction;
	CSphString m_sTarget;
	bool m_bAllow = false;
	CSphString m_sBudget;

	bool m_bTargetWildcard = false;
	bool m_bTargetWildcardAll = false;

	void SetTarget ( const CSphString & sTarget );
};

// FIME!!! add offset for each action inside perms vector
using UserPerms_t = CSphVector<UserPerm_t>;

/// the settings of a chat model hold the key of its provider, so only admins reach the table itself
inline constexpr const char * CHAT_MODEL_TABLE_PREFIX = "system.chat_model_";

/// true when the name, or a list of names, includes such a table
bool IsChatModelTable ( const CSphString & sTarget );

/// permission to use a chat model: granted on its table, without the admin rule of direct access
bool CheckChatModelPerms ( const CSphString & sUser, AuthAction_e eAction, const CSphString & sTable, CSphString & sError );

bool CheckPerms ( const CSphString & sUser, AuthAction_e eAction, const CSphString & sTarget, bool bAllowEmpty, CSphString & sError );
/// permission to set a user variable. Its name is checked as it is: it is not a list of tables, and '@' stays
bool CheckUserVarPerms ( const CSphString & sUser, const CSphString & sVar, CSphString & sError );
bool CheckPermsOrBackup ( const CSphString & sUser, AuthAction_e eAction, const CSphString & sTarget, bool bAllowEmpty, CSphString & sError, AuthAction_e eBackupAlsoRequires=AuthAction_e::UNKNOWN );

/// table lists skip tables which the user of the session can not read, as SHOW TABLES does
bool CanReadTable ( const CSphString & sTable );

bool CheckUnrestrictedPerms ( const CSphString & sUser, AuthAction_e eAction, CSphString & sError );
AuthAction_e ReadAction ( Str_t sAction );
const char * GetActionName (  AuthAction_e eAction );
