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

#include "sphinxjson.h"

struct ShardNode_t
{
	CSphString		m_sNode;
	CSphVector<int>	m_dShards;
};

// which node holds which shards of one sharded table
using ShardLayout_t = CSphVector<ShardNode_t>;

/// the version of the layout which a table is created with
static constexpr int64_t FIRST_LAYOUT_VERSION = 1;

/// the layout of a new table; iReplicas must not exceed the number of nodes
ShardLayout_t CreateShardLayout ( StrVec_t dNodes, int iShards, int iReplicas );

/// restore the replica count after nodes are lost; with replicas, a node without shards makes the whole layout recomputed
ShardLayout_t FailoverShardLayout ( const ShardLayout_t & dLayout, const StrVec_t & dAliveNodes );

/// spread the shards over the nodes of the layout plus the new ones
ShardLayout_t ExpandShardLayout ( const ShardLayout_t & dLayout, const StrVec_t & dNewNodes );

/// set iVersion for the shards whose set of nodes differs between the layouts; dShardVersions is indexed by shard number
void UpdateShardVersions ( const ShardLayout_t & dOld, const ShardLayout_t & dNew, int64_t iVersion, CSphVector<int64_t> & dShardVersions );

int GetShardCount ( const ShardLayout_t & dLayout );

/// in the order in which every node of a cluster sees them
void SortNodes ( StrVec_t & dNodes );

/// the nodes of each shard, sorted
CSphVector<StrVec_t> GetShardHolders ( const ShardLayout_t & dLayout );
void SaveShardLayout ( JsonEscapedBuilder & sOut, const ShardLayout_t & dLayout );
ShardLayout_t LoadShardLayout ( const bson::NodeHandle_t & tLayout );
