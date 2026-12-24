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
#include "indexsettings.h"

/// CREATE TABLE and DROP TABLE of sharded tables that live on one node

static constexpr int MAX_SHARDS = 3000;

CSphString ShardName ( const CSphString & sTable, int iShard );

/// the numbers of the shards, when the table routes to its own shards on this node only
std::optional<CSphVector<int>> GetLocalShards ( const CSphString & sTable );

/// the replication cluster whose sharded tables Buddy manages, or empty
CSphString GetBuddyShardingCluster();

/// whether the statement asks for a sharded table
bool IsShardedCreate ( const CreateTableSettings_t & tCreateTable );

void CreateShardedTable ( RowBuffer_i & tOut, const CSphString & sTable, const CreateTableSettings_t & tCreateTable, TableNameReservation_c & tName, CSphString & sWarning );

/// false, with tOut untouched, when the table has no layout or belongs to a cluster
bool DropShardedTable ( RowBuffer_i & tOut, const CSphString & sTable );
