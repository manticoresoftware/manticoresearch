//
// Copyright (c) 2026, Manticore Software LTD (https://manticoresearch.com)
// All rights reserved
//
// This program is free software; you can redistribute it and/or modify
// it under the terms of the GNU General Public License. You should have
// received a copy of the GPL license along with this program; if you
// did not, you can find it at http://www.gnu.org/
//

/// @file backup.h
/// BACKUP statement: stores tables, config and state files in the layout `manticore-backup --restore` reads

#pragma once

#include "searchdaemon.h"
#include "searchdsql.h"

struct BackupJobInfo_t
{
	int			m_iId = 0;
	CSphString	m_sStatement;
	int64_t		m_tmStarted = 0;
};

void HandleMysqlBackup ( RowBuffer_i & tOut, const SqlStmt_t & tStmt, const CSphString & sConfigFile );

// true while a backup keeps the table frozen; it releases it by itself, unlike a user's FREEZE
bool IsTableInBackup ( const CSphString & sName );

// backups started with async=1 and not yet finished
CSphVector<BackupJobInfo_t> GetRunningBackups();

/// waits until backups, which stop at shutdown, have unfrozen their tables, so that the tables get saved
void ShutdownBackups();
