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

#include "searchdaemon.h"
#include "sharding_placement.h"
#include "table_name_reservation.h"

/// a sharded table is several tables, so CREATE and DROP leave a mark on disk while they change them
bool MarkShardingChange ( const CSphString & sTable, int iShards, bool bDrop, CSphString & sError, int64_t iChangeId=0, int64_t iFirstVersion=0 );
void UnmarkShardingChange ( const CSphString & sTable );

/// in place of the ID of a cluster command: the table was dropped on a node which left its cluster, and copies of its
/// shards may still be needed there
static constexpr int64_t KEPT_COPIES_CHANGE_ID = -1;

struct ShardingMark_t
{
	bool	IsKeptCopies() const { return m_bDrop && m_iChangeId==KEPT_COPIES_CHANGE_ID; }

	int		m_iShards = 0;
	bool	m_bDrop = false;
	int64_t	m_iChangeId = 0;	///< of the cluster command which removes the table
	int64_t	m_iFirstVersion = 0;	///< of the table which a cluster command removes
};

/// why a name with kept copies can not be used
CSphString KeptCopiesError ( const CSphString & sTable );

/// nothing when there is no mark, or when it cannot be read
std::optional<ShardingMark_t> ReadShardingMark ( const CSphString & sTable );

/// the tables which have a mark
StrVec_t GetMarkedTables();

/// false when the directory of the table holds files, which a later clean-up would delete
bool CheckTableDirFree ( const CSphString & sTable, CSphString & sError );

/// the layout stored in the directory of a table; empty for any other kind of table
ShardLayout_t ReadStoredLayout ( const CSphString & sTable );

/// whether the directory of a table that is not served is what is left of a sharded table, or holds nothing
bool IsUnservedWrapper ( const CSphString & sTable );

/// finish the CREATE or DROP that left a mark for the table; true when there is nothing to do, also for a served table.
/// False, with the error, when what is left could not be removed: the next start would take a new table for a part of it
bool FinishShardingChange ( const CSphString & sTable, TableNameReservation_c & tName, CSphString & sError );

/// remove the tables, served or not, with their directories; the daemon config is not saved
bool RemoveTables ( const StrVec_t & dTables, CSphString & sError );

/// on startup: remove the remains of an interrupted CREATE, and finish an interrupted DROP
void RecoverShardedTables();

/// on startup, once the clusters are known: save the daemon config and drop the marks
void FinishShardingRecovery();
