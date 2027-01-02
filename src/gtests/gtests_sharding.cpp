//
// Copyright (c) 2026, Manticore Software LTD (https://manticoresearch.com)
// All rights reserved
//
// This program is free software; you can redistribute it and/or modify
// it under the terms of the GNU General Public License. You should have
// received a copy of the GPL license along with this program; if you
// did not, you can find it at http://www.gnu.org/
//

#include <gtest/gtest.h>

#include "daemon/sharding_placement.h"
#include "std/stringbuilder.h"

// "n1:0,3 n2:2"
static CSphString Describe ( const ShardLayout_t & dLayout )
{
	StringBuilder_c sResult ( " " );
	for ( const auto & tNode : dLayout )
	{
		StringBuilder_c sShards ( "," );
		for ( int iShard : tNode.m_dShards )
			sShards << iShard;

		sResult.Appendf ( "%s:%s", tNode.m_sNode.cstr(), sShards.cstr() );
	}
	return sResult.cstr();
}


static ShardLayout_t MakeLayout ( std::initializer_list<std::pair<const char *, std::initializer_list<int>>> dRows )
{
	ShardLayout_t dLayout;
	for ( const auto & tRow : dRows )
	{
		ShardNode_t & tNode = dLayout.Add();
		tNode.m_sNode = tRow.first;
		for ( int iShard : tRow.second )
			tNode.m_dShards.Add ( iShard );
	}
	return dLayout;
}


static StrVec_t Nodes ( std::initializer_list<const char *> dNames )
{
	StrVec_t dNodes;
	for ( const char * szName : dNames )
		dNodes.Add ( szName );
	return dNodes;
}


TEST ( sharding_placement, create )
{
	EXPECT_STREQ ( Describe ( CreateShardLayout ( Nodes ( { "n3", "n1", "n2" } ), 4, 1 ) ).cstr(), "n1:0,3 n2:2 n3:1" );
	EXPECT_STREQ ( Describe ( CreateShardLayout ( Nodes ( { "n1", "n2" } ), 2, 2 ) ).cstr(), "n1:0,1 n2:0,1" );
	EXPECT_STREQ ( Describe ( CreateShardLayout ( Nodes ( { "n1", "n2", "n3" } ), 3, 2 ) ).cstr(), "n1:0,1 n2:1,2 n3:0,2" );
}


TEST ( sharding_placement, failover )
{
	auto fnFailover = [] ( const ShardLayout_t & dLayout, const StrVec_t & dAlive ) { return Describe ( FailoverShardLayout ( dLayout, dAlive ) ); };

	// replicated shards of a lost node move to the nodes that do not hold them
	EXPECT_STREQ ( fnFailover ( MakeLayout ( { { "n1", {0,1} }, { "n2", {0,1} }, { "n3", {2,3} } } ), Nodes ( { "n1", "n3" } ) ).cstr(), "n1:0,1 n3:2,3,0,1" );
	EXPECT_STREQ ( fnFailover ( MakeLayout ( { { "n1", {0,1} }, { "n2", {0,1} }, { "n3", {2,3} }, { "n4", {2,3} } } ), Nodes ( { "n1", "n3" } ) ).cstr(), "n1:0,1,2,3 n3:2,3,0,1" );
	// a node without shards
	EXPECT_STREQ ( fnFailover ( MakeLayout ( { { "n1", {0,1} }, { "n2", {0,1} }, { "n3", {0,1} }, { "n4", {} } } ), Nodes ( { "n1", "n3", "n4" } ) ).cstr(), "n1:0,1 n3:0,1 n4:0,1" );
	// shards without replicas
	EXPECT_STREQ ( fnFailover ( MakeLayout ( { { "n1", {0,1} }, { "n2", {2,3} } } ), Nodes ( { "n1" } ) ).cstr(), "n1:0,1,2,3" );
	EXPECT_STREQ ( fnFailover ( MakeLayout ( { { "n1", {0,1} }, { "n2", {2} }, { "n3", {3} } } ), Nodes ( { "n1", "n3" } ) ).cstr(), "n1:0,1 n3:3,2" );
	EXPECT_STREQ ( fnFailover ( MakeLayout ( { { "n1", {0} }, { "n2", {1} }, { "n3", {2,3} } } ), Nodes ( { "n1" } ) ).cstr(), "n1:0,1,2,3" );
	// nothing is lost
	EXPECT_STREQ ( fnFailover ( MakeLayout ( { { "n1", {0,1} }, { "n2", {2,3} } } ), Nodes ( { "n1", "n2" } ) ).cstr(), "n1:0,1 n2:2,3" );
}


TEST ( sharding_placement, shard_versions )
{
	CSphVector<int64_t> dVersions;
	ShardLayout_t dFirst = MakeLayout ( { { "n1", {0,1} }, { "n2", {2} } } );
	UpdateShardVersions ( ShardLayout_t(), dFirst, 1, dVersions );

	// only shard 2 moves, so the others keep their version
	UpdateShardVersions ( dFirst, MakeLayout ( { { "n1", {0,1} }, { "n3", {2} } } ), 2, dVersions );

	ASSERT_EQ ( dVersions.GetLength(), 3 );
	EXPECT_EQ ( dVersions[0], 1 );
	EXPECT_EQ ( dVersions[1], 1 );
	EXPECT_EQ ( dVersions[2], 2 );
}


TEST ( sharding_placement, expand )
{
	auto fnExpand = [] ( const ShardLayout_t & dLayout, const StrVec_t & dNew ) { return Describe ( ExpandShardLayout ( dLayout, dNew ) ); };

	EXPECT_STREQ ( fnExpand ( MakeLayout ( { { "n1", {0,1} }, { "n2", {2,3} } } ), Nodes ( { "n3" } ) ).cstr(), "n1:1 n2:2,3 n3:0" );
	EXPECT_STREQ ( fnExpand ( MakeLayout ( { { "n1", {0,1} }, { "n2", {0,1} } } ), Nodes ( { "n3" } ) ).cstr(), "n1:0,1 n2:1 n3:0" );
	EXPECT_STREQ ( fnExpand ( MakeLayout ( { { "n1", {0} }, { "n2", {1} } } ), Nodes ( { "n3", "n4" } ) ).cstr(), "n1: n2: n3:0 n4:1" );
	// three replicas stay three
	EXPECT_STREQ ( fnExpand ( MakeLayout ( { { "n1", {0,1} }, { "n2", {0,1} }, { "n3", {0,1} } } ), Nodes ( { "n4" } ) ).cstr(), "n1:0 n2:0,1 n3:0,1 n4:1" );
	// nothing to do
	EXPECT_STREQ ( fnExpand ( MakeLayout ( { { "n1", {0,1} } } ), StrVec_t() ).cstr(), "n1:0,1" );
}