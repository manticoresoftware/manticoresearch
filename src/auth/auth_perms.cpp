//
// Copyright (c) 2026, Manticore Software LTD (https://manticoresearch.com)
// All rights reserved
//
// This program is free software; you can redistribute it and/or modify
// it under the terms of the GNU General Public License. You should have
// received a copy of the GPL license along with this program; if you
// did not, you can find it at http://www.gnu.org/
//

#include "sphinxstd.h"

#include "searchdaemon.h"
#include "searchdha.h"
#include "auth_common.h"
#include "auth_log.h"
#include "auth.h"

#include "auth_perms.h"
#include "daemon/sharding_cluster.h"

static bool ProcessPerms ( const UserPerms_t * pPerms, AuthAction_e eAction, const CSphString & sTarget, bool bAllowEmpty )
{
	bool bGotEmptyTarget = sTarget.IsEmpty();
	bool bHasAllow = false;

	for ( const auto & tPerm : *pPerms )
	{
		if ( tPerm.m_eAction!=eAction )
			continue;

		if ( !tPerm.m_bTargetWildcard && tPerm.m_sTarget==sTarget )
			return tPerm.m_bAllow;

		if ( tPerm.m_bTargetWildcard && !bGotEmptyTarget && ( tPerm.m_bTargetWildcardAll || sphWildcardMatch ( sTarget.cstr(), tPerm.m_sTarget.cstr() ) ) )
			return tPerm.m_bAllow;

		// actions without target denny only in case no allow rules found
		// the resolution goes at the next consequent statements
		if ( bAllowEmpty && bGotEmptyTarget )
		{
			if ( tPerm.m_bTargetWildcardAll )
				return tPerm.m_bAllow;

			bHasAllow |= tPerm.m_bAllow;
		}
	}

	return ( bAllowEmpty && bHasAllow );
}

// every table is allowed, and no table is denied
static bool HasUnrestrictedPerms ( const UserPerms_t & dPerms, AuthAction_e eAction )
{
	bool bHasGlobalAllow = false;
	for ( const auto & tPerm : dPerms )
	{
		if ( tPerm.m_eAction!=eAction )
			continue;
		if ( !tPerm.m_bAllow )
			return false;
		bHasGlobalAllow |= tPerm.m_bTargetWildcardAll;
	}
	return bHasGlobalAllow;
}

bool IsChatModelTable ( const CSphString & sTable )
{
	CSphString sLower = sTable;
	return strstr ( sLower.ToLower().scstr(), CHAT_MODEL_TABLE_PREFIX )!=nullptr;
}

// Direct access to a table with the key of a provider takes the admin permission on top. So does making such a table,
// as a model made by hand could send the key of the server anywhere
static bool AllowsName ( const UserPerms_t * pPerms, AuthAction_e eAction, const CSphString & sName, bool bAllowEmpty, bool bDirect )
{
	const bool bOnTable = eAction==AuthAction_e::READ || eAction==AuthAction_e::WRITE || eAction==AuthAction_e::SCHEMA;
	if ( bDirect && bOnTable && IsChatModelTable ( sName )
		&& !ProcessPerms ( pPerms, AuthAction_e::ADMIN, "", true ) )
		return false;

	return ProcessPerms ( pPerms, eAction, sName, bAllowEmpty );
}

static bool HasPerms ( const CSphString & sUser, AuthAction_e eAction, const CSphString & sTarget, bool bAllowEmpty, bool bDirect=true )
{
	assert ( IsAuthEnabled() );

	AuthUsersPtr_t pUsers = GetAuth();
	const UserPerms_t * pPerms = pUsers->m_hUserPerms ( sUser );
	if ( !pPerms || pPerms->IsEmpty() )
		return false;

	// the client may name several tables, in any letter case. Take the names the same way as the statement does,
	// so that it can not reach a table which was not checked
	StrVec_t dTables;
	// @@system is read by its whole name. A list of tables reads it as the table 'system', so not when there is one
	const bool bSystemVars = eAction==AuthAction_e::READ && sTarget.EqN ( "@@system" ) && !GetServed ( "system" ) && !GetDistr ( "system" );
	if ( ( eAction==AuthAction_e::READ || eAction==AuthAction_e::WRITE ) && !bSystemVars )
	{
		// a search in all tables
		if ( sTarget=="*" )
			return HasUnrestrictedPerms ( *pPerms, eAction );

		ParseIndexList ( sTarget, dTables );
	}

	if ( dTables.IsEmpty() )
		return AllowsName ( pPerms, eAction, sTarget, bAllowEmpty, bDirect );

	for ( CSphString & sTable : dTables )
	{
		CanonicalizeIndexName ( sTable );
		// the shards of a sharded table go with the rights on the table: who reads or writes it reaches them by its nodes
		CSphString sSharded = GetShardedTableName ( sTable );
		if ( !sSharded.IsEmpty() )
			sTable = sSharded;
		// users and their password hashes are changed by statements like CREATE USER only, and are never shown
		if ( sTable.Begins ( GetPrefixAuth().cstr() ) || !AllowsName ( pPerms, eAction, sTable, bAllowEmpty, bDirect ) )
			return false;
	}
	return true;
}

static bool Deny ( const CSphString & sUser, AuthAction_e eAction, const CSphString & sTarget, CSphString & sError )
{
	sError.SetSprintf ( "Permission denied for user '%s'", sUser.cstr() );
	AuthLog().AuthDenied ( sUser, session::szClientName(), eAction, sTarget );
	return false;
}

bool CheckChatModelPerms ( const CSphString & sUser, AuthAction_e eAction, const CSphString & sTable, CSphString & sError )
{
	assert ( IsAuthEnabled() );
	return HasPerms ( sUser, eAction, sTable, false, false ) || Deny ( sUser, eAction, sTable, sError );
}


bool CheckPerms ( const CSphString & sUser, AuthAction_e eAction, const CSphString & sTarget, bool bAllowEmpty, CSphString & sError )
{
	assert ( IsAuthEnabled() );

	return HasPerms ( sUser, eAction, sTarget, bAllowEmpty ) || Deny ( sUser, eAction, sTarget, sError );
}


bool CheckUserVarPerms ( const CSphString & sUser, const CSphString & sVar, CSphString & sError )
{
	assert ( IsAuthEnabled() );

	AuthUsersPtr_t pUsers = GetAuth();
	const UserPerms_t * pPerms = pUsers->m_hUserPerms ( sUser );
	return ( pPerms && ProcessPerms ( pPerms, AuthAction_e::WRITE, sVar, false ) ) || Deny ( sUser, AuthAction_e::WRITE, sVar, sError );
}


bool CheckPermsOrBackup ( const CSphString & sUser, AuthAction_e eAction, const CSphString & sTarget, bool bAllowEmpty, CSphString & sError, AuthAction_e eBackupAlsoRequires )
{
	if ( HasPerms ( sUser, eAction, sTarget, bAllowEmpty ) )
		return true;

	if ( !HasPerms ( sUser, AuthAction_e::BACKUP, "*", false ) )
		return CheckPerms ( sUser, eAction, sTarget, bAllowEmpty, sError );

	if ( eBackupAlsoRequires==AuthAction_e::UNKNOWN )
		return true;

	return CheckPerms ( sUser, eBackupAlsoRequires, sTarget, bAllowEmpty, sError );
}


bool CanReadTable ( const CSphString & sTable )
{
	CSphString sError;
	return !IsAuthEnabled() || CheckPerms ( session::GetUser(), AuthAction_e::READ, sTable, false, sError );
}


bool CheckUnrestrictedPerms ( const CSphString & sUser, AuthAction_e eAction, CSphString & sError )
{
	assert ( IsAuthEnabled() );

	AuthUsersPtr_t pUsers = GetAuth();
	const UserPerms_t * pPerms = pUsers->m_hUserPerms ( sUser );
	if ( pPerms && HasUnrestrictedPerms ( *pPerms, eAction ) )
		return true;

	sError.SetSprintf ( "Permission denied for user '%s'", sUser.cstr() );
	AuthLog().AuthDenied ( sUser, session::szClientName(), eAction, "*" );
	return false;
}

void UserPerm_t::SetTarget ( const CSphString & sTarget )
{
	m_sTarget = sTarget;
	m_sTarget.Trim();
	m_bTargetWildcard = HasWildcard ( m_sTarget.cstr() );
	m_bTargetWildcardAll = ( m_sTarget=="*" );
}
