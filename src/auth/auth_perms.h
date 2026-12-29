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

// bTableList=false is for a target that is one name with special chars, not a list of tables: @@system, @uservar
bool CheckPerms ( const CSphString & sUser, AuthAction_e eAction, const CSphString & sTarget, bool bAllowEmpty, CSphString & sError, bool bTableList=true );
bool CheckPermsOrBackup ( const CSphString & sUser, AuthAction_e eAction, const CSphString & sTarget, bool bAllowEmpty, CSphString & sError, AuthAction_e eBackupAlsoRequires=AuthAction_e::UNKNOWN );
bool CheckUnrestrictedPerms ( const CSphString & sUser, AuthAction_e eAction, CSphString & sError );
AuthAction_e ReadAction ( Str_t sAction );
const char * GetActionName (  AuthAction_e eAction );
