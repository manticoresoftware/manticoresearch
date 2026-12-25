//
// Copyright (c) 2026, Manticore Software LTD (https://manticoresearch.com)
// All rights reserved
//
// This program is free software; you can redistribute it and/or modify
// it under the terms of the GNU General Public License. You should have
// received a copy of the GPL license along with this program; if you
// did not, you can find it at http://www.gnu.org/
//

#include "sphinxutils.h"

#include "searchdsql.h"
#include "indexsettings.h"
#include "searchdaemon.h"
#include "client_session.h"
#include "searchdssl.h"
#include "auth_common.h"
#include "auth_proto_mysql.h"
#include "auth_log.h"
#include "auth.h"
#include "daemon/information_schema.h"
#include "daemon/mysql_vars.h"
#include "daemon/chat.h"

static void Crypt ( BYTE * pBuf, const BYTE * pS1, const BYTE * pS2, int iLen )
{
	const BYTE * pEnd = pS1 + iLen;
	while ( pS1<pEnd )
	{
		*pBuf++= *pS1++ ^ *pS2++;
	}
}

/////////////////////////////////////////////////////////////////////////////
/// SphinxQL

MySQLAuth_t GetMySQLAuth()
{
	MySQLAuth_t tAuth;

	// Fill scramble auth data with printable ASCII bytes.
	// Connector/J treats mysql_native_password challenge data as a string internally;
	// arbitrary high-bit bytes make it compute a token that does not match the server.
	static constexpr char dChallengeAlphabet[] = "abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789";
	for ( int i = 0; i < tAuth.m_dScramble.GetLength() - 1; ++i )
		tAuth.m_dScramble[i] = dChallengeAlphabet [ sphRand() % ( sizeof(dChallengeAlphabet) - 1 ) ];
	tAuth.m_dScramble.Last()  = 0;

	return tAuth;
}

static bool CheckPwd ( const MySQLAuth_t & tSalt, const AuthUserCred_t & tEntry, const VecTraits_T<BYTE> & dClientHash )
{
	if ( dClientHash.GetLength()!=HASH20_SIZE )
		return false;

	const HASH20_t & tSha1 = tEntry.m_tPwdSha1;
	HASH20_t tSha2 = CalcBinarySHA1 ( tSha1.data(), tSha1.size() );

	SHA1_c tSaltSha2Calc;
	tSaltSha2Calc.Init();
	tSaltSha2Calc.Update ( (const BYTE *)tSalt.m_dScramble.Begin(), tSalt.m_dScramble.GetLength()-1 );
	tSaltSha2Calc.Update ( tSha2.data(), tSha2.size() );
	HASH20_t tSha3 = tSaltSha2Calc.FinalHash();

	CSphFixedVector<BYTE> dRes ( tSha1.size() );
	Crypt ( dRes.Begin(), tSha3.data(), tSha1.data(), dRes.GetLength() );

	return SecretEqual ( dRes, dClientHash );
}

bool CheckAuth ( const MySQLAuth_t & tAuth, const CSphString & sUser, const VecTraits_T<BYTE> & dClientHash, CSphString & sError )
{
	if ( !IsAuthEnabled() )
		return true;

	AuthUsersPtr_t pUsers = GetAuth();
	const AuthUserCred_t * pUser = pUsers->m_hUserToken ( sUser );
	if ( !pUser )
	{
		sError.SetSprintf ( "Access denied for user '%s' (using password: %s)", sUser.cstr(), ( dClientHash.IsEmpty() ? "NO" : "YES" ) );
		AuthLog().AuthFailure ( sUser, AccessMethod_e::SQL, session::szClientName(), "user does not exist" );
		return false;
	}

	if ( dClientHash.IsEmpty() )
	{
		sError.SetSprintf ( "Access denied for user '%s' (using password: NO)", sUser.cstr() );
		AuthLog().AuthFailure ( sUser, AccessMethod_e::SQL, session::szClientName(), "no password provided" );
		return false;
	}

	if ( dClientHash.GetLength()!=HASH20_SIZE || !CheckPwd ( tAuth, *pUser, dClientHash ) )
	{
		sError.SetSprintf ( "Access denied for user '%s' (using password: YES)", sUser.cstr() );
		AuthLog().AuthFailure ( sUser, AccessMethod_e::SQL, session::szClientName(), "invalid password" );
		return false;
	} else
	{
		AuthLog().AuthSuccess ( sUser, AccessMethod_e::SQL, session::szClientName() );
		return true;
	}
}

bool ReplicationResolveUser ( const SqlStmt_t & tStmt, const CSphString & sSessionUser, CSphString & sRplUser, CSphString & sError );

static CSphString GetCallPermTarget ( const SqlStmt_t & tStmt )
{
	CSphString sProc { tStmt.m_sCallProc };
	sProc.ToUpper();

	int iIndexArg = -1;
	if ( sProc=="PQ" )
		iIndexArg = 0;
	else if ( sProc=="SUGGEST" || sProc=="QSUGGEST" || sProc=="SNIPPETS" || sProc=="KEYWORDS" || sProc=="AUTOCOMPLETE" )
		iIndexArg = 1;

	if ( iIndexArg<0 || iIndexArg>=tStmt.m_dInsertValues.GetLength() )
		return "";

	const auto & tIndexArg = tStmt.m_dInsertValues[iIndexArg];
	if ( tIndexArg.m_iType!=SqlInsert_t::QUOTED_STRING )
		return "";

	CSphString sIndex { tIndexArg.m_sVal };
	SqlParser_SplitClusterIndex ( sIndex, nullptr );
	return sIndex;
}


// CALL CHAT reads the table and the model, and writes the history of the conversation
static bool CheckChatPerms ( const CSphString & sUser, const SqlStmt_t & tStmt, CSphString & sError )
{
	if ( tStmt.m_dInsertValues.GetLength()<3 )
		return true; // the statement fails without touching anything

	CSphString sTable = tStmt.m_dInsertValues[1].m_sVal; // as PrepareChatStmt() left it
	SqlParser_SplitClusterIndex ( sTable, nullptr );
	const CSphString & sModel = tStmt.m_dInsertValues[2].m_sVal;
	return CheckPerms ( sUser, AuthAction_e::READ, sTable, false, sError )
		&& CheckChatModelPerms ( sUser, AuthAction_e::READ, ChatModelTable ( sModel ), sError )
		&& CheckPerms ( sUser, AuthAction_e::WRITE, ChatHistoryTable ( sModel ), false, sError );
}


static bool IsMysqlCompatSelectColumn ( const CSphString & sExpr )
{
	// MySQL has these values fixed, nothing to protect in them
	const char * szSysvar = GetSysvarName ( sExpr.cstr() );
	if ( szSysvar && FindMysqlVariable ( szSysvar ) )
		return true;

	// Keep this list narrow. Unknown sysvars and expressions must still require read permission.
	const char * dSafeSysvars[] =
	{
		"@@version_comment",
		"@@character_set_client",
		"@@character_set_connection",
		"@@max_allowed_packet",
		"@@lower_case_table_names",
		"@@autocommit"
	};

	for ( const char * szSysvar : dSafeSysvars )
		if ( sExpr==szSysvar )
			return true;

	return false;
}


static bool IsMysqlCompatSelect ( const SqlStmt_t & tStmt )
{
	if ( !tStmt.m_sIndex.IsEmpty() || tStmt.m_tQuery.m_dItems.IsEmpty() )
		return false;

	for ( const CSphQueryItem & tItem : tStmt.m_tQuery.m_dItems )
		if ( tItem.m_eAggrFunc!=SPH_AGGR_NONE || !IsMysqlCompatSelectColumn ( tItem.m_sExpr ) )
			return false;

	return true;
}


static bool DenyInternalAuthStorageTarget ( const CSphString & sUser, const CSphString & sTarget, CSphString & sError )
{
	if ( !strstr ( sTarget.cstr(), GetPrefixAuth().cstr() ) )
		return false;

	sError.SetSprintf ( "Permission denied for user '%s'", sUser.cstr() );
	return true;
}


static bool IsSessionOnlySetExtra ( const SqlStmt_t & tStmt )
{
	if ( tStmt.m_eSet!=SET_EXTRA )
		return false;

	if ( !tStmt.m_dInsertValues.GetLength() || tStmt.m_dInsertValues.GetLength()!=tStmt.m_dInsertSchema.GetLength() )
		return false;

	for ( const SqlInsert_t & tValue : tStmt.m_dInsertValues )
		if ( !( tValue.m_iType & 1 ) )
			return false;

	return true;
}


// the key from the environment belongs to the server, so only an admin may choose where else it is sent
static bool CheckChatKeyTarget ( const CSphString & sUser, const SqlStmt_t & tStmt, CSphString & sError )
{
	// a repeated option keeps the last value
	bool bOwnUrl = false;
	bool bOwnKey = false;
	ARRAY_FOREACH ( i, tStmt.m_dCallOptNames )
	{
		if ( tStmt.m_dCallOptNames[i]=="base_url" )
			bOwnUrl = !tStmt.m_dCallStrings[i].IsEmpty();
		else if ( tStmt.m_dCallOptNames[i]=="api_key" )
			bOwnKey = !tStmt.m_dCallStrings[i].IsEmpty();
	}

	if ( !bOwnUrl || bOwnKey || CheckPerms ( sUser, AuthAction_e::ADMIN, "", true, sError ) )
		return true;

	sError.SetSprintf ( "Permission denied for user '%s': a model with its own base_url needs its own api_key", sUser.cstr() );
	return false;
}


static bool CheckBackupPerms ( const CSphString & sUser, const CSphString & sTarget, bool bAllowEmpty, CSphString & sError )
{
	if ( !CheckPerms ( sUser, AuthAction_e::BACKUP, "*", false, sError ) )
		return false;

	if ( sTarget=="*" )
		return CheckUnrestrictedPerms ( sUser, AuthAction_e::READ, sError );

	return CheckPerms ( sUser, AuthAction_e::READ, sTarget, bAllowEmpty, sError );
}


static bool CheckBackupStmtPerms ( const CSphString & sUser, const SqlStmt_t & tStmt, CSphString & sError )
{
	if ( !tStmt.m_dCallStrings.GetLength() )
		return CheckBackupPerms ( sUser, "*", false, sError );

	for ( const CSphString & sTable : tStmt.m_dCallStrings )
	{
		if ( DenyInternalAuthStorageTarget ( sUser, sTable, sError ) )
			return false;

		if ( !CheckBackupPerms ( sUser, sTable, false, sError ) )
			return false;
	}

	return true;
}


// the kill-list removes documents from its targets
static bool CheckKillListTargetPerms ( const CSphString & sUser, const SqlStmt_t & tStmt, CSphString & sError )
{
	KillListTargets_c tTargets;
	CSphString sParseError;
	if ( !tTargets.Parse ( tStmt.m_sAlterOption, tStmt.m_sIndex.cstr(), sParseError ) )
		return true; // the statement fails without touching anything

	return tTargets.m_dTargets.all_of ( [&] ( const KillListTarget_t & tTarget ) { return CheckPerms ( sUser, AuthAction_e::WRITE, tTarget.m_sIndex, false, sError ); } );
}


// a table made of a chat model table, or renamed from it, gives its rows under another name, so this takes the right to read them
static bool CheckChatModelCopies ( const CSphString & sUser, const SqlStmt_t & tStmt, CSphString & sError )
{
	StrVec_t dSources;
	dSources.Add ( tStmt.m_tCreateTable.m_sLike );
	if ( tStmt.m_eStmt==STMT_RENAME_TABLE )
		dSources.Add ( tStmt.m_sIndex );
	for ( const NameValueStr_t & tOption : tStmt.m_tCreateTable.m_dOpts )
		if ( tOption.m_sName.EqN ( "local" ) )
			dSources.Add ( tOption.m_sValue );

	return dSources.all_of ( [&] ( const CSphString & sSource ) { return !IsChatModelTable ( sSource ) || CheckPerms ( sUser, AuthAction_e::READ, sSource, false, sError ); } );
}


static bool SqlCheckStmtPerms ( const CSphString & sUser, const SqlStmt_t & tStmt, CSphString & sError )
{
	if ( !CheckChatModelCopies ( sUser, tStmt, sError ) )
		return false;

	// handle SQL query
	switch ( tStmt.m_eStmt )
	{
	case STMT_PARSE_ERROR: return true;
	case STMT_DUMMY: return true; // harmless MySQL compatibility commands, e.g. SET NAMES

	case STMT_SELECT:
	case STMT_DESCRIBE:
	case STMT_SHOW_CREATE_TABLE:
	case STMT_SHOW_INDEX_STATUS:
	case STMT_SHOW_AGENT_STATUS:
	case STMT_SHOW_FEDERATED_INDEX_STATUS:
	case STMT_FACET:
	case STMT_SHOW_INDEX_SETTINGS:
	case STMT_EXPLAIN:
	case STMT_SHOW_TABLE_INDEXES:
	{
		const CSphString & sTarget = tStmt.m_sIndex.IsEmpty() ? tStmt.m_tQuery.m_sIndexes : tStmt.m_sIndex;
		if ( DenyInternalAuthStorageTarget ( sUser, sTarget, sError ) )
			return false;

		// Use the same name matching as ParseSysVarsAndTables and ParseSystem.
		const auto & dSubkeys = tStmt.m_tQuery.m_dStringSubkeys;
		if ( StrEqN ( FROMS ( "@@system" ), sTarget.cstr() ) && !dSubkeys.IsEmpty()
			&& ( StrEqN ( FROMS ( ".sessions" ), dSubkeys.First().cstr() )
				|| StrEqN ( FROMS ( ".threads" ), dSubkeys.First().cstr() ) ) )
			return CheckUnrestrictedPerms ( sUser, AuthAction_e::SCHEMA, sError );

		// information_schema lists only the tables which the user can read
		const CSphString & sJoined = tStmt.m_tQuery.m_sJoinIdx;
		return ( IsMysqlSchema ( sTarget, dSubkeys ) || CheckPerms ( sUser, AuthAction_e::READ, sTarget, false, sError ) )
			&& ( sJoined.IsEmpty() || CheckPerms ( sUser, AuthAction_e::READ, sJoined, false, sError ) );
	}

	case STMT_SHOW_CHAT_MODELS:
		return true; // only the models which the user may read are listed

	case STMT_DESCRIBE_CHAT_MODEL:
		return CheckChatModelPerms ( sUser, AuthAction_e::READ, ChatModelTable ( tStmt.m_sStringParam ), sError );

	case STMT_CREATE_CHAT_MODEL:
		return CheckChatKeyTarget ( sUser, tStmt, sError )
			&& CheckChatModelPerms ( sUser, AuthAction_e::SCHEMA, ChatModelTable ( tStmt.m_sStringParam ), sError )
			&& CheckChatModelPerms ( sUser, AuthAction_e::WRITE, ChatModelTable ( tStmt.m_sStringParam ), sError )
			&& CheckPerms ( sUser, AuthAction_e::SCHEMA, ChatHistoryTable ( tStmt.m_sStringParam ), false, sError );

	case STMT_DROP_CHAT_MODEL:
		return CheckChatModelPerms ( sUser, AuthAction_e::SCHEMA, ChatModelTable ( tStmt.m_sStringParam ), sError )
			&& CheckPerms ( sUser, AuthAction_e::SCHEMA, ChatHistoryTable ( tStmt.m_sStringParam ), false, sError );

	case STMT_CALL:
	{
		CSphString sProc = tStmt.m_sCallProc;
		if ( sProc.ToUpper()=="CHAT" )
			return CheckChatPerms ( sUser, tStmt, sError );

		auto sTarget = GetCallPermTarget ( tStmt );
		return CheckPerms ( sUser, AuthAction_e::READ, sTarget, false, sError );
	}

	// special read actions without index
	case STMT_SHOW_WARNINGS:
	case STMT_SHOW_META:
	case STMT_SHOW_PROFILE:
	case STMT_SHOW_PLAN:
	case STMT_SHOW_SCROLL:
		return CheckPerms ( sUser, AuthAction_e::READ, tStmt.m_sIndex, true, sError );

	case STMT_SHOW_TABLES:
	case STMT_SHOW_FULL_TABLES:
	case STMT_SHOW_OPEN_TABLES:
	case STMT_SHOW_TABLE_STATUS:
		return CheckPermsOrBackup ( sUser, AuthAction_e::READ, tStmt.m_sIndex, true, sError );

	case STMT_SELECT_COLUMNS:
		if ( IsMysqlCompatSelect ( tStmt ) )
			return true;
		return CheckPerms ( sUser, AuthAction_e::READ, tStmt.m_sIndex, true, sError );

	case STMT_REPLACE_SET:
		// the rest of the document is read to be written back
		if ( DenyInternalAuthStorageTarget ( sUser, tStmt.m_sIndex, sError ) )
			return false;

		return CheckPerms ( sUser, AuthAction_e::READ, tStmt.m_sIndex, false, sError )
			&& CheckPerms ( sUser, AuthAction_e::WRITE, tStmt.m_sIndex, false, sError );

	case STMT_REPLACE_SELECT:
		if ( DenyInternalAuthStorageTarget ( sUser, tStmt.m_sIndex, sError ) || DenyInternalAuthStorageTarget ( sUser, tStmt.m_tQuery.m_sIndexes, sError ) )
			return false;

		return CheckPerms ( sUser, AuthAction_e::WRITE, tStmt.m_sIndex, false, sError )
			&& CheckPerms ( sUser, AuthAction_e::READ, tStmt.m_tQuery.m_sIndexes, false, sError )
			&& ( tStmt.m_tQuery.m_sJoinIdx.IsEmpty() || CheckPerms ( sUser, AuthAction_e::READ, tStmt.m_tQuery.m_sJoinIdx, false, sError ) );

	case STMT_INSERT:
	case STMT_REPLACE:
	{
		if ( DenyInternalAuthStorageTarget ( sUser, tStmt.m_sIndex, sError ) || !CheckPerms ( sUser, AuthAction_e::WRITE, tStmt.m_sIndex, false, sError ) )
			return false;

		// an insert into a missing table creates it
		CSphString sTable = tStmt.m_sIndex;
		return !tStmt.m_sCluster.IsEmpty() || !NeedsAutoSchema ( sTable ) || CheckPerms ( sUser, AuthAction_e::SCHEMA, sTable, false, sError );
	}

	case STMT_DELETE:
	case STMT_UPDATE:
	case STMT_FLUSH_RTINDEX:
	case STMT_FLUSH_RAMCHUNK:
	case STMT_TRUNCATE_RTINDEX:
	case STMT_OPTIMIZE_INDEX:
		if ( DenyInternalAuthStorageTarget ( sUser, tStmt.m_sIndex, sError ) )
			return false;

		return CheckPerms ( sUser, AuthAction_e::WRITE, tStmt.m_sIndex, false, sError );

	case STMT_ATTACH_INDEX:
		return CheckPerms ( sUser, AuthAction_e::WRITE, tStmt.m_sIndex, false, sError )
			&& CheckPerms ( sUser, AuthAction_e::WRITE, tStmt.m_sStringParam, false, sError );

	case STMT_ALTER_KLIST_TARGET:
		return CheckPerms ( sUser, AuthAction_e::WRITE, tStmt.m_sIndex, false, sError )
			&& CheckKillListTargetPerms ( sUser, tStmt, sError );

	case STMT_RENAME_TABLE:
		for ( const CSphString & sTable : { tStmt.m_sIndex, tStmt.m_sStringParam } )
			if ( DenyInternalAuthStorageTarget ( sUser, sTable, sError ) || !CheckPerms ( sUser, AuthAction_e::SCHEMA, sTable, false, sError ) )
				return false;
		return true;

	case STMT_FLUSH_INDEX:
		return CheckPermsOrBackup ( sUser, AuthAction_e::WRITE, tStmt.m_sIndex, true, sError );

	case STMT_FREEZE:
	case STMT_UNFREEZE:
		if ( DenyInternalAuthStorageTarget ( sUser, tStmt.m_sIndex, sError ) )
			return false;

		return CheckPermsOrBackup ( sUser, AuthAction_e::WRITE, tStmt.m_sIndex, false, sError, AuthAction_e::READ );

	case STMT_BACKUP:
		return CheckBackupStmtPerms ( sUser, tStmt, sError );

	case STMT_SET:
		if ( tStmt.m_eSet==SET_LOCAL )
		{
			CSphString sSetName = tStmt.m_sSetName;
			sSetName.ToLower();
			if ( sSetName!="bulk_import" || tStmt.m_sIndex.IsEmpty() )
				return true;

			if ( DenyInternalAuthStorageTarget ( sUser, tStmt.m_sIndex, sError ) )
				return false;
			return CheckPerms ( sUser, AuthAction_e::WRITE, tStmt.m_sIndex, false, sError );
		}
		if ( IsSessionOnlySetExtra ( tStmt ) )
			return true;
		return CheckPerms ( sUser, AuthAction_e::WRITE, tStmt.m_sIndex, true, sError );

	// special write actions without index
	case STMT_BEGIN:
	case STMT_COMMIT:
	case STMT_ROLLBACK:
	case STMT_SYSFILTERS:
	case STMT_KILL:
	case STMT_FLUSH_HOSTNAMES:
	case STMT_FLUSH_LOGS:
		return CheckPerms ( sUser, AuthAction_e::WRITE, tStmt.m_sIndex, true, sError );

	case STMT_CREATE_TABLE_LIKE:
		// WITH DATA also reads the source table
		if ( tStmt.m_tCreateTable.m_bWithData )
		{
			const CSphString & sSource = tStmt.m_tCreateTable.m_sLike;
			if ( DenyInternalAuthStorageTarget ( sUser, sSource, sError ) || !CheckPerms ( sUser, AuthAction_e::READ, sSource, false, sError ) )
				return false;
		}
		return CheckPerms ( sUser, AuthAction_e::SCHEMA, tStmt.m_sIndex, false, sError );

	case STMT_CREATE_TABLE:
	case STMT_DROP_TABLE:
		// with a cluster prefix the refusal also names the permission
		if ( !tStmt.m_sCluster.IsEmpty() )
		{
			if ( CheckPerms ( sUser, AuthAction_e::SCHEMA, tStmt.m_sIndex, false, sError ) )
				return true;

			sError.SetSprintf ( "%s: requires schema permission on table '%s'", CSphString ( sError ).cstr(), tStmt.m_sIndex.cstr() );
			return false;
		}
		[[fallthrough]];

	case STMT_CREATE_FUNCTION:
	case STMT_DROP_FUNCTION:
	case STMT_ALTER_ADD:
	case STMT_ALTER_DROP:
	case STMT_ALTER_MODIFY:
	case STMT_CREATE_PLUGIN:
	case STMT_DROP_PLUGIN:
	case STMT_ALTER_RECONFIGURE:
	case STMT_RELOAD_PLUGINS:
	case STMT_RELOAD_INDEX:
	case STMT_RELOAD_INDEXES:
	case STMT_ALTER_INDEX_SETTINGS:
	case STMT_ALTER_REBUILD_SI:
	case STMT_PURGE:
	case STMT_CREATE_SOURCE:
	case STMT_DROP_SOURCE:
	case STMT_DROP_VIEW:
		return CheckPerms ( sUser, AuthAction_e::SCHEMA, tStmt.m_sIndex, false, sError );

	case STMT_IMPORT_TABLE:
		return CheckPerms ( sUser, AuthAction_e::SCHEMA, tStmt.m_sIndex, false, sError )
			&& GetTablesOfFiles ( tStmt.m_sStringParam ).all_of ( [&] ( const CSphString & sTable ) { return !DenyInternalAuthStorageTarget ( sUser, sTable, sError ) && CheckPerms ( sUser, AuthAction_e::READ, sTable, false, sError ); } );

	case STMT_CREATE_VIEW: // m_sStringParam is the destination table
		return CheckPerms ( sUser, AuthAction_e::SCHEMA, tStmt.m_sIndex, false, sError )
			&& CheckPerms ( sUser, AuthAction_e::WRITE, tStmt.m_sStringParam, false, sError );

	case STMT_SHOW_SOURCES:
	case STMT_SHOW_VIEWS:
		return CheckPerms ( sUser, AuthAction_e::READ, tStmt.m_sIndex, true, sError );

	case STMT_SHOW_SOURCE:
	case STMT_SHOW_VIEW:
		return CheckPerms ( sUser, AuthAction_e::READ, tStmt.m_sIndex, false, sError );

	case STMT_ALTER_VIEW:
		return CheckPerms ( sUser, AuthAction_e::WRITE, tStmt.m_sIndex, false, sError );

	case STMT_JOIN_CLUSTER:
	case STMT_CLUSTER_CREATE:
	case STMT_CLUSTER_DELETE:
	case STMT_CLUSTER_ALTER_ADD:
	case STMT_CLUSTER_ALTER_DROP:
	case STMT_CLUSTER_ALTER_UPDATE:
	{
		CSphString sAuthUser;
		if ( !ReplicationResolveUser ( tStmt, sUser, sAuthUser, sError ) )
			return false;
		return CheckPerms ( sAuthUser, AuthAction_e::REPLICATION, tStmt.m_sCluster, false, sError );
	}


	case STMT_SHOW_VARIABLES:
	case STMT_SHOW_COLLATION:
	case STMT_SHOW_CHARACTER_SET:
	case STMT_SHOW_SHARDING_STATUS: // lists only the tables that the user can read
	case STMT_SHOW_SHARDING_MASTER:
	case STMT_SHOW_VERSION:
	case STMT_SHOW_ENGINES:
	case STMT_SHOW_CHARSET:
		return true;

	case STMT_SHOW_STATUS:
	case STMT_SHOW_SETTINGS:
		return CheckPermsOrBackup ( sUser, AuthAction_e::SCHEMA, tStmt.m_sIndex, true, sError );

	case STMT_SHOW_DATABASES:
	case STMT_SHOW_PLUGINS:
	case STMT_SHOW_LOCKS:
		return CheckPerms ( sUser, AuthAction_e::SCHEMA, tStmt.m_sIndex, true, sError );

	case STMT_SHOW_THREADS:
	case STMT_SHOW_QUERIES:
		return CheckUnrestrictedPerms ( sUser, AuthAction_e::SCHEMA, sError );

	case STMT_RELOAD_AUTH:
	case STMT_DEBUG:
	case STMT_SHOW_USERS:
		 return CheckPerms ( sUser, AuthAction_e::ADMIN, tStmt.m_sIndex, true, sError );

	case STMT_SHOW_PERMISSIONS:
	case STMT_SHOW_USAGE:
	{
		if ( !tStmt.m_dCallStrings.GetLength() )
			return true;

		// SHOW PERMISSIONS/USAGE FOR '<user>' is an admin-only path.
		if ( !CheckPerms ( sUser, AuthAction_e::ADMIN, tStmt.m_sIndex, true, sError ) )
			return false;

		const CSphString & sTargetUser = tStmt.m_dCallStrings[0];
		AuthUsersPtr_t pUsers = GetAuth();
		if ( !pUsers->m_hUserToken ( sTargetUser ) )
		{
			sError.SetSprintf ( "user '%s' not found", sTargetUser.cstr() );
			return false;
		}

		return true;
	}

	case STMT_SHOW_TOKEN:
	case STMT_SET_PASSWORD:
	case STMT_TOKEN:
	{
		const CSphString sTargetUser = ( tStmt.m_dCallStrings.GetLength() ? tStmt.m_dCallStrings[0] : sUser );
		if ( sTargetUser==sUser )
			return true;
		return CheckPerms ( sUser, AuthAction_e::ADMIN, tStmt.m_sIndex, true, sError );
	}

	case STMT_GRANT:
	case STMT_REVOKE:
	case STMT_CREATE_USER:
	case STMT_DROP_USER:
		return CheckPerms ( sUser, AuthAction_e::ADMIN, tStmt.m_sIndex, true, sError );

	default:
		break;
	}

	// FIXME!!! skip buddy for that failed query
	sError.SetSprintf ( "Permission denied for user '%s'", sUser.cstr() );
	return false;
}


bool SqlCheckPerms ( const CSphString & sUser, const CSphVector<SqlStmt_t> & dStmt, CSphString & sError )
{
	if ( !IsAuthEnabled() )
		return true;

	for ( const SqlStmt_t & tStmt : dStmt )
		if ( !SqlCheckStmtPerms ( sUser, tStmt, sError ) )
			return false;

	return true;
}

bool SqlSkipBuddy()
{
	auto pSession = session::Info().GetClientSession();
	if ( !pSession )
		return false;

	if ( pSession->m_bSkipBuddy )
		return true;

	if ( pSession->m_bAuthErrorSkipBuddy )
		return true;

	switch ( pSession->m_eLastStmt )
	{
	case STMT_SHOW_USERS:
	case STMT_SHOW_USAGE:
	case STMT_SHOW_PERMISSIONS:
	case STMT_SHOW_TOKEN:
	case STMT_SET_PASSWORD:
	case STMT_TOKEN:
	case STMT_CREATE_USER:
	case STMT_DROP_USER:
	case STMT_GRANT:
	case STMT_REVOKE:
	case STMT_CREATE_CHAT_MODEL:
	case STMT_SHOW_CHAT_MODELS:
	case STMT_DESCRIBE_CHAT_MODEL:
	case STMT_DROP_CHAT_MODEL:
		return true;
	default:
		return false;
	}
}

static bool HasAdminPerm ( const CSphString & sUser )
{
	AuthUsersPtr_t pUsers = GetAuth();
	const UserPerms_t * pPerms = pUsers->m_hUserPerms ( sUser );
	if ( !pPerms || !pPerms->GetLength() )
		return false;

	for ( const auto & tPerm : *pPerms )
	{
		if ( tPerm.m_eAction==AuthAction_e::ADMIN )
			return tPerm.m_bAllow;
	}

	return false;
}

static bool DumpUserPerms ( const CSphString & sUser, const UserPerms_t & dPerms, RowBuffer_i & tOut )
{
	for ( const auto & tPerm : dPerms )
	{
		tOut.PutString ( sUser );
		tOut.PutString ( GetActionName ( tPerm.m_eAction ) );
		tOut.PutString ( tPerm.m_sTarget );
		tOut.PutString ( tPerm.m_bAllow ? "1" : "0" );
		tOut.PutString ( tPerm.m_sBudget );
		if ( !tOut.Commit () )
			return false;
	}

	return true;
}

static bool DumpUserUsage ( const CSphString & sUser, RowBuffer_i & tOut )
{
	tOut.PutString ( sUser );
	tOut.PutString ( "" );
	tOut.PutString ( "" );
	tOut.PutString ( "" );
	return tOut.Commit ();
}

void HandleMysqlShowPerms ( RowBuffer_i & tOut, const CSphString * pTargetUser )
{
	tOut.HeadBegin ();
	tOut.HeadColumn ( "username" );
	tOut.HeadColumn ( "action" );
	tOut.HeadColumn ( "target" );
	tOut.HeadColumn ( "allow" );
	tOut.HeadColumn ( "budget" );
	if ( !tOut.HeadEnd () )
		return;

	if ( IsAuthEnabled() )
	{
		const CSphString & sSessionUser = session::GetUser();
		AuthUsersPtr_t pUsers = GetAuth();

		if ( pTargetUser )
		{
			assert ( HasAdminPerm ( sSessionUser ) );
			const UserPerms_t * pPerms = pUsers->m_hUserPerms ( *pTargetUser );
			if ( pPerms && !DumpUserPerms ( *pTargetUser, *pPerms, tOut ) )
				return;

		} else if ( !HasAdminPerm ( sSessionUser ) )
		{
			const UserPerms_t * pPerms = pUsers->m_hUserPerms ( sSessionUser );
			if ( pPerms && !DumpUserPerms ( sSessionUser, *pPerms, tOut ) )
				return;

		} else
		{
			for ( const auto & tUser : pUsers->m_hUserPerms )
			{
				if ( !DumpUserPerms ( tUser.first, tUser.second, tOut ) )
					return;
			}
		}
	}

	tOut.Eof ( false );
}

void HandleMysqlShowUsage ( RowBuffer_i & tOut, const CSphString * pTargetUser )
{
	tOut.HeadBegin ();
	tOut.HeadColumn ( "username" );
	tOut.HeadColumn ( "queries_per_min" );
	tOut.HeadColumn ( "queries_per_day" );
	tOut.HeadColumn ( "last_login" );
	if ( !tOut.HeadEnd () )
		return;

	if ( IsAuthEnabled() )
	{
		const CSphString & sSessionUser = session::GetUser();
		AuthUsersPtr_t pUsers = GetAuth();

		if ( pTargetUser )
		{
			assert ( HasAdminPerm ( sSessionUser ) );
			if ( pUsers->m_hUserToken ( *pTargetUser ) && !DumpUserUsage ( *pTargetUser, tOut ) )
				return;
		} else if ( !HasAdminPerm ( sSessionUser ) )
		{
			if ( pUsers->m_hUserToken ( sSessionUser ) && !DumpUserUsage ( sSessionUser, tOut ) )
				return;
		} else
		{
			for ( const auto & tUser : pUsers->m_hUserToken )
			{
				if ( !DumpUserUsage ( tUser.first, tOut ) )
					return;
			}
		}
	}

	tOut.Eof ( false );
}

void HandleMysqlShowUsers ( RowBuffer_i & tOut )
{
	tOut.HeadBegin ();
	tOut.HeadColumn ( "username" );
	if ( !tOut.HeadEnd () )
		return;

	if ( IsAuthEnabled() )
	{
		AuthUsersPtr_t pUsers = GetAuth();
		for ( const auto & tUser : pUsers->m_hUserToken )
		{
			tOut.PutString ( tUser.first );
			if ( !tOut.Commit () )
				return;
		}
	}

	tOut.Eof ( false );
}

void HandleMysqlShowToken ( const CSphString & sUser, RowBuffer_i & tOut )
{
	tOut.HeadBegin ();
	tOut.HeadColumn ( "username" );
	tOut.HeadColumn ( "token" );
	if ( !tOut.HeadEnd () )
		return;

	if ( IsAuthEnabled() )
	{
		AuthUsersPtr_t pUsers = GetAuth();
		const AuthUserCred_t * pUser = pUsers->m_hUserToken ( sUser );

		if ( pUser )
		{
			tOut.PutString ( sUser );
			tOut.PutString ( BinToHex ( pUser->m_dBearerSha256 ) );

			if ( !tOut.Commit () )
				return;
		}
	}

	tOut.Eof ( false );

}
