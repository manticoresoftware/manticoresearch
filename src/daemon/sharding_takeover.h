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

/// the sharded tables which Buddy made are read once from its tables into their own meta. These are the tables of a cluster,
/// taken over by the node which leads it; false when it has to be tried again
bool TakeOverClusterTables ( const CSphString & sCluster, const StrVec_t & dView );

/// the same on startup for a node whose tables of Buddy are in no cluster
void TakeOverLocalTables();

/// take over the tables of this node alone and delete the tables of Buddy here
bool RemoveBuddyTablesHere ( CSphString & sError );

/// the tables which Buddy kept its sharding in and which are still there
StrVec_t GetBuddyTables();
