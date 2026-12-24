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
#include "dynamic_idx.h"

/// SHOW SHARDING STATUS [[cluster:]table] for the sharded tables of this node
void HandleShowShardingStatus ( RowBuffer_i & tOut, const SqlStmt_t & tStmt );

/// SHOW SHARDING MASTER
void HandleShowShardingMaster ( RowBuffer_i & tOut );

/// rows of the read-only system.sharding_table and system.sharding_state; empty for any other name
TableFeeder_fn GetShardingViewFeeder ( const CSphString & sName );
