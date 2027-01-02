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
#include "table_name_reservation.h"

/// CREATE TABLE of sharded tables, and DROP TABLE of those which live on one node

static constexpr int MAX_SHARDS = 3000;

CSphString ShardName ( const CSphString & sTable, int iShard );
StrVec_t ShardNames ( const CSphString & sTable, int iShards );

/// false when sName is not what ShardName() makes
bool ParseShardName ( const CSphString & sName, CSphString & sTable, int & iShard );

/// the numbers of the shards, when the table routes to its own shards on this node only
std::optional<CSphVector<int>> GetLocalShards ( const CSphString & sTable );

/// takes the name for DROP TABLE, waiting out a statement which is about to refuse the name of a sharded table
bool ReserveForDrop ( TableNameReservation_c & tName, const CSphString & sTable, CSphString & sError );

/// whether the statement asks for a sharded table
bool IsShardedCreate ( const CreateTableSettings_t & tCreateTable );

/// the version of the layout which a shard table was made for
bool StampShard ( const CSphString & sShard, int64_t iVersion, CSphString & sError );

/// the cluster whose sharded tables Buddy manages, or empty
CSphString GetBuddyShardingCluster();

void CreateShardedTable ( RowBuffer_i & tOut, const CSphString & sTable, const CreateTableSettings_t & tCreateTable, TableNameReservation_c & tName, CSphString & sWarning );

/// false, with tOut untouched, when the table has no layout or belongs to a cluster
bool DropShardedTable ( RowBuffer_i & tOut, const CSphString & sTable );
