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
#include "daemon/sharding_takeover_plan.h"
#include "searchdconfig.h"
#include "searchdha.h"
#include "sphinxjson.h"
#include "std/stringbuilder.h"
#include "replication/grastate.h"
#include <cstdio>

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


TEST ( sharding_placement, cluster_names )
{
	// MD5 of the nodes joined by commas. These names are on disk, so they must not change
	EXPECT_STREQ ( ShardClusterName ( Nodes ( { "127.0.0.1:1312", "127.0.0.1:2312" } ) ).cstr(), "e3d112439806feecd6da4d4cb4544210" );
	// a leading digit becomes a letter
	EXPECT_STREQ ( ShardClusterName ( Nodes ( { "n1", "n2" } ) ).cstr(), "a9d193b77163a7f1b0688c5b6ab293bc" );
	// more than one block of MD5
	EXPECT_STREQ ( ShardClusterName ( Nodes ( { "10.0.0.1:9312", "10.0.0.2:9312", "10.0.0.3:9312", "10.0.0.4:9312", "10.0.0.5:9312" } ) ).cstr(), "a3774b7ca74b6f0ee17f76cca08ce980" );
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


static ShardClusterState_t ClusterSeen ( const CSphString & sName, bool bSynced, int64_t iSeqNo, const StrVec_t & dView, const StrVec_t & dPrimaryView )
{
	return { sName, bSynced, false, iSeqNo, dView, dPrimaryView };
}


static ShardNodeState_t NodeState ( const char * szNode, std::initializer_list<ShardClusterState_t> dClusters, std::initializer_list<ShardCopy_t> dCopies )
{
	ShardNodeState_t tState;
	tState.m_sNode = szNode;
	for ( const auto & tCluster : dClusters )
		tState.m_dClusters.Add ( tCluster );
	for ( const auto & tCopy : dCopies )
		tState.m_dCopies.Add ( tCopy );
	return tState;
}


static CSphVector<ShardNodeState_t> States ( std::initializer_list<ShardNodeState_t> dNodes )
{
	CSphVector<ShardNodeState_t> dStates;
	for ( const auto & tNode : dNodes )
		dStates.Add ( tNode );
	return dStates;
}


static CSphVector<StrVec_t> Sets ( std::initializer_list<StrVec_t> dSets )
{
	CSphVector<StrVec_t> dResult;
	for ( const auto & dNodes : dSets )
		dResult.Add ( dNodes );
	return dResult;
}


TEST ( sharding_placement, bootstrap )
{
	const CSphString sCluster = "c";
	auto fnLeft = [&sCluster] ( int64_t iSeqNo, const StrVec_t & dView, const StrVec_t & dPrimaryView ) { return ClusterSeen ( sCluster, false, iSeqNo, dView, dPrimaryView ); };

	// half of the last primary view vanished: it could not form a majority without this node
	EXPECT_STREQ ( PickShardClusterBootstrap ( Nodes ( { "n1", "n2" } ), States ( { NodeState ( "n1", { fnLeft ( 5, Nodes ( { "n1" } ), Nodes ( { "n1", "n2" } ) ) }, {} ) } ), sCluster ).cstr(), "n1" );
	// first n1 is lost, then n2
	EXPECT_STREQ ( PickShardClusterBootstrap ( Nodes ( { "n1", "n2", "n3" } ), States ( { NodeState ( "n3", { fnLeft ( 9, Nodes ( { "n3" } ), Nodes ( { "n2", "n3" } ) ) }, {} ) } ), sCluster ).cstr(), "n3" );
	// two of three at once may be alive on the other side of a partition
	EXPECT_TRUE ( PickShardClusterBootstrap ( Nodes ( { "n1", "n2", "n3" } ), States ( { NodeState ( "n3", { fnLeft ( 9, Nodes ( { "n3" } ), Nodes ( { "n1", "n2", "n3" } ) ) }, {} ) } ), sCluster ).IsEmpty() );
	// after a restart only all members together tell which one has the most writes
	CSphVector<ShardNodeState_t> dRestarted = States ( { NodeState ( "n1", { fnLeft ( 5, {}, {} ) }, {} ), NodeState ( "n2", { fnLeft ( 7, {}, {} ) }, {} ) } );
	EXPECT_STREQ ( PickShardClusterBootstrap ( Nodes ( { "n1", "n2" } ), dRestarted, sCluster ).cstr(), "n2" );
	EXPECT_TRUE ( PickShardClusterBootstrap ( Nodes ( { "n1", "n2", "n3" } ), dRestarted, sCluster ).IsEmpty() );

	// a node whose copies missed a restart without a majority is picked by neither rule
	ShardClusterState_t tStale = fnLeft ( 5, Nodes ( { "n1" } ), Nodes ( { "n1", "n2" } ) );
	tStale.m_bStale = true;
	EXPECT_TRUE ( PickShardClusterBootstrap ( Nodes ( { "n1", "n2" } ), States ( { NodeState ( "n1", { tStale }, {} ) } ), sCluster ).IsEmpty() );
	ShardClusterState_t tAhead = fnLeft ( 7, {}, {} );
	tAhead.m_bStale = true;
	EXPECT_STREQ ( PickShardClusterBootstrap ( Nodes ( { "n1", "n2" } ), States ( { NodeState ( "n1", { fnLeft ( 5, {}, {} ) }, {} ), NodeState ( "n2", { tAhead }, {} ) } ), sCluster ).cstr(), "n1" );

	// a node which waits for the data of the cluster still shows the primary view it asked in, and no position: it is not
	// picked, and it is not waited for. An absent member still is
	ShardClusterState_t tWaiting = fnLeft ( -1, Nodes ( { "n1", "n2" } ), Nodes ( { "n1", "n2" } ) );
	tWaiting.m_bNoState = true;
	EXPECT_STREQ ( PickShardClusterBootstrap ( Nodes ( { "n1", "n2" } ), States ( { NodeState ( "n1", { tWaiting }, {} ), NodeState ( "n2", { fnLeft ( 5, {}, {} ) }, {} ) } ), sCluster ).cstr(), "n2" );
	EXPECT_TRUE ( PickShardClusterBootstrap ( Nodes ( { "n1", "n2" } ), States ( { NodeState ( "n1", { tWaiting }, {} ) } ), sCluster ).IsEmpty() );
	// one which lacks rows may have had later writes than the others, so it is waited for
	tWaiting.m_bNoState = false;
	tWaiting.m_bLacksRows = true;
	EXPECT_TRUE ( PickShardClusterBootstrap ( Nodes ( { "n1", "n2" } ), States ( { NodeState ( "n1", { tWaiting }, {} ), NodeState ( "n2", { fnLeft ( 5, {}, {} ) }, {} ) } ), sCluster ).IsEmpty() );

	// the node which left last may restart alone, however many are away and whatever it has committed
	ShardClusterState_t tLast = fnLeft ( 3, {}, {} );
	tLast.m_bLastToLeave = true;
	EXPECT_STREQ ( PickShardClusterBootstrap ( Nodes ( { "n1", "n2", "n3" } ), States ( { NodeState ( "n1", { tLast }, {} ) } ), sCluster ).cstr(), "n1" );
	EXPECT_STREQ ( PickShardClusterBootstrap ( Nodes ( { "n1", "n2" } ), States ( { NodeState ( "n1", { tLast }, {} ), NodeState ( "n2", { fnLeft ( 9, {}, {} ) }, {} ) } ), sCluster ).cstr(), "n1" );
	// not when its copies are out of date
	ShardClusterState_t tLastStale = tLast;
	tLastStale.m_bStale = true;
	EXPECT_TRUE ( PickShardClusterBootstrap ( Nodes ( { "n1", "n2" } ), States ( { NodeState ( "n1", { tLastStale }, {} ) } ), sCluster ).IsEmpty() );
	EXPECT_STREQ ( PickShardClusterBootstrap ( Nodes ( { "n1", "n2" } ), States ( { NodeState ( "n1", { tLastStale }, {} ), NodeState ( "n2", { fnLeft ( 2, {}, {} ) }, {} ) } ), sCluster ).cstr(), "n2" );
	// two cannot both be the last: the writes decide
	ShardClusterState_t tAlsoLast = fnLeft ( 4, {}, {} );
	tAlsoLast.m_bLastToLeave = true;
	EXPECT_STREQ ( PickShardClusterBootstrap ( Nodes ( { "n1", "n2" } ), States ( { NodeState ( "n1", { tLast }, {} ), NodeState ( "n2", { tAlsoLast }, {} ) } ), sCluster ).cstr(), "n2" );
	// a member whose last write is unknown leaves nothing to compare
	EXPECT_TRUE ( PickShardClusterBootstrap ( Nodes ( { "n1", "n2" } ), States ( { NodeState ( "n1", { fnLeft ( 5, {}, {} ) }, {} ), NodeState ( "n2", { fnLeft ( -1, {}, {} ) }, {} ) } ), sCluster ).IsEmpty() );
	// of equal writes, the first member: they come sorted
	EXPECT_STREQ ( PickShardClusterBootstrap ( Nodes ( { "n1", "n2" } ), States ( { NodeState ( "n2", { fnLeft ( 5, {}, {} ) }, {} ), NodeState ( "n1", { fnLeft ( 5, {}, {} ) }, {} ) } ), sCluster ).cstr(), "n1" );
}


TEST ( sharding_placement, bootstrap_of_two_histories )
{
	const CSphString sCluster = "c";
	const StrVec_t dMembers = Nodes ( { "n1", "n2" } );
	auto fnLeft = [&sCluster] ( int64_t iSeqNo, BYTE uHistory )
	{
		ShardClusterState_t tState = ClusterSeen ( sCluster, false, iSeqNo, {}, {} );
		tState.m_tUuid[0] = uHistory;
		return tState;
	};
	auto fnPick = [&] ( const ShardClusterState_t & tFirst, const ShardClusterState_t & tSecond )
	{
		return PickShardClusterBootstrap ( dMembers, States ( { NodeState ( "n1", { tFirst }, {} ), NodeState ( "n2", { tSecond }, {} ) } ), sCluster );
	};

	EXPECT_STREQ ( fnPick ( fnLeft ( 5, 1 ), fnLeft ( 9, 1 ) ).cstr(), "n2" );
	EXPECT_TRUE ( fnPick ( fnLeft ( 5, 1 ), fnLeft ( 9, 2 ) ).IsEmpty() );
	// not even the one which was seen leaving last: it did so in its own history
	ShardClusterState_t tLast = fnLeft ( 9, 2 );
	tLast.m_bLastToLeave = true;
	EXPECT_TRUE ( fnPick ( fnLeft ( 5, 1 ), tLast ).IsEmpty() );
}


// a new history is a new uuid with the number of the last write kept
TEST ( sharding_grastate, save_position )
{
	const char * szFile = "grastate.dat";
	FILE * pFile = fopen ( szFile, "w" );
	ASSERT_TRUE ( pFile );
	fputs ( "# GALERA saved state\nversion: 2.1\nuuid:    11111111-2222-3333-4444-555555555555\nseqno:   -1\nsafe_to_bootstrap: 0\n", pFile );
	fclose ( pFile );

	const Wsrep::GlobalTid_t tSaved { Wsrep::Str2Uuid ( "aaaaaaaa-bbbb-cccc-dddd-eeeeeeeeeeee" ), 42 };
	ASSERT_TRUE ( SaveGrastatePosition ( ".", tSaved ) );

	Wsrep::GlobalTid_t tRead;
	bool bSafeToBootstrap = true;
	ReadGrastate ( ".", tRead, bSafeToBootstrap );
	EXPECT_EQ ( tRead.m_tUuid, tSaved.m_tUuid );
	EXPECT_EQ ( tRead.m_iSeqNo, 42 );
	EXPECT_FALSE ( bSafeToBootstrap );
	remove ( szFile );
}


// a member which lacks rows is never picked, and nothing is picked while it may have writes which the others do not have
TEST ( sharding_placement, bootstrap_lacking )
{
	const CSphString sCluster = "c";
	const StrVec_t dMembers = Nodes ( { "n1", "n2" } );
	auto fnLeft = [&sCluster] ( int64_t iSeqNo, bool bLacks )
	{
		ShardClusterState_t tState = ClusterSeen ( sCluster, false, iSeqNo, {}, {} );
		tState.m_bLacksRows = bLacks;
		return tState;
	};
	auto fnPick = [&dMembers, &sCluster] ( const ShardClusterState_t & tFirst, const ShardClusterState_t & tSecond )
	{
		return PickShardClusterBootstrap ( dMembers, States ( { NodeState ( "n1", { tFirst }, {} ), NodeState ( "n2", { tSecond }, {} ) } ), sCluster );
	};

	EXPECT_TRUE ( fnPick ( fnLeft ( 5, false ), fnLeft ( 7, true ) ).IsEmpty() );
	EXPECT_STREQ ( fnPick ( fnLeft ( 7, false ), fnLeft ( 7, true ) ).cstr(), "n1" );
	EXPECT_STREQ ( fnPick ( fnLeft ( 7, false ), fnLeft ( 5, true ) ).cstr(), "n1" );
	EXPECT_TRUE ( fnPick ( fnLeft ( 5, false ), fnLeft ( -1, true ) ).IsEmpty() );
	EXPECT_TRUE ( fnPick ( fnLeft ( 5, true ), fnLeft ( 7, true ) ).IsEmpty() );
	EXPECT_STREQ ( FindLackingAhead ( dMembers, States ( { NodeState ( "n1", { fnLeft ( 5, false ) }, {} ), NodeState ( "n2", { fnLeft ( 7, true ) }, {} ) } ), sCluster ).cstr(), "n2" );

	// neither the claim to have left last nor the last primary view wins against later writes
	ShardClusterState_t tLast = fnLeft ( 5, false );
	tLast.m_bLastToLeave = true;
	EXPECT_TRUE ( fnPick ( tLast, fnLeft ( 7, true ) ).IsEmpty() );
	ShardClusterState_t tSurvivor = ClusterSeen ( sCluster, false, 5, Nodes ( { "n1" } ), dMembers );
	EXPECT_TRUE ( fnPick ( tSurvivor, fnLeft ( 7, true ) ).IsEmpty() );
	// nor do the claims of the node which lacks rows count
	ShardClusterState_t tLackingLast = fnLeft ( 3, true );
	tLackingLast.m_bLastToLeave = true;
	EXPECT_STREQ ( fnPick ( fnLeft ( 5, false ), tLackingLast ).cstr(), "n1" );
}


TEST ( sharding_placement, plan_layout )
{
	ShardLayout_t dReplicated = MakeLayout ( { { "n1", {0,1} }, { "n2", {0,1} } } );
	ShardLayout_t dWanted;
	EXPECT_EQ ( PlanShardLayout ( dReplicated, Nodes ( { "n1", "n2" } ), dWanted ), ShardPlan_e::SAME );
	EXPECT_EQ ( PlanShardLayout ( dReplicated, Nodes ( { "n1" } ), dWanted ), ShardPlan_e::TOO_FEW );
	EXPECT_EQ ( PlanShardLayout ( MakeLayout ( { { "n1", {0} }, { "n2", {1} } } ), Nodes ( { "n1", "n3" } ), dWanted ), ShardPlan_e::RF1_LOST );

	ASSERT_EQ ( PlanShardLayout ( dReplicated, Nodes ( { "n1", "n3" } ), dWanted ), ShardPlan_e::CHANGE );
	CSphVector<StrVec_t> dHolders = GetShardHolders ( dWanted );
	for ( const auto & dNodes : dHolders )
	{
		ASSERT_EQ ( dNodes.GetLength(), 2 );
		EXPECT_STREQ ( dNodes[0].cstr(), "n1" );
		EXPECT_STREQ ( dNodes[1].cstr(), "n3" );
	}
}


TEST ( sharding_placement, sources )
{
	const CSphString sOld = ShardClusterName ( Nodes ( { "n1", "n2" } ) );
	ShardLayouts_t tLayouts { MakeLayout ( { { "n1", {0} }, { "n2", {0} } } ), {} };
	CSphVector<ShardNodeState_t> dStates = States ( {
		NodeState ( "n1", { ClusterSeen ( sOld, true, 1, Nodes ( { "n1", "n2" } ), Nodes ( { "n1", "n2" } ) ) }, { { 0, sOld, 1 } } ),
		NodeState ( "n2", { ClusterSeen ( sOld, true, 1, Nodes ( { "n1", "n2" } ), Nodes ( { "n1", "n2" } ) ) }, { { 0, sOld, 1 } } ) } );

	// the source takes a place in a target which holds none of the copies
	ShardLayout_t dTarget = MakeLayout ( { { "n3", {0} }, { "n4", {0} } } );
	StrVec_t dSources;
	ASSERT_TRUE ( PickShardSources ( tLayouts, dStates, dTarget, dSources ) );
	ASSERT_EQ ( dSources.GetLength(), 1 );
	EXPECT_STREQ ( dSources[0].cstr(), "n1" );
	CSphVector<StrVec_t> dHolders = GetShardHolders ( dTarget );
	EXPECT_TRUE ( dHolders[0].Contains ( "n1" ) );
	EXPECT_EQ ( dHolders[0].GetLength(), 2 );

	// a replica which stays is the source, and the new node keeps its place
	dTarget = MakeLayout ( { { "n2", {0} }, { "n3", {0} } } );
	ASSERT_TRUE ( PickShardSources ( tLayouts, dStates, dTarget, dSources ) );
	EXPECT_STREQ ( dSources[0].cstr(), "n2" );
	dHolders = GetShardHolders ( dTarget );
	EXPECT_TRUE ( dHolders[0].Contains ( "n2" ) && dHolders[0].Contains ( "n3" ) );

	// without a copy with all rows nothing moves
	dTarget = MakeLayout ( { { "n3", {0} } } );
	EXPECT_FALSE ( PickShardSources ( tLayouts, States ( {} ), dTarget, dSources ) );
}


static CSphString DescribeActions ( const CSphVector<ShardAction_t> & dActions )
{
	static const char * dNames[] = { "leave", "drop_other", "bootstrap", "create", "join", "move", "stamp", "drop", "delete" };
	StringBuilder_c sResult ( " " );
	for ( const auto & tAction : dActions )
		sResult.Appendf ( "%s@%s", dNames[(int)tAction.m_eKind], tAction.m_sNode.cstr() );
	return sResult.cstr();
}


// a shard of n1 and n2 gets n3 instead of the lost n2
TEST ( sharding_placement, actions )
{
	const CSphString sOld = ShardClusterName ( Nodes ( { "n1", "n2" } ) );
	const CSphString sNew = ShardClusterName ( Nodes ( { "n1", "n3" } ) );
	const StrVec_t dBoth = Nodes ( { "n1", "n3" } );
	CSphVector<ShardWanted_t> dWanted;
	dWanted.Add ( { dBoth, "n1", 2 } );

	auto fnPlan = [&dWanted] ( const CSphVector<ShardNodeState_t> & dStates, bool bCleanup )
	{
		StrVec_t dBlocked;
		return DescribeActions ( PlanShardActions ( dWanted, dStates, {}, bCleanup, dBlocked ) );
	};
	ShardClusterState_t tOld = ClusterSeen ( sOld, true, 1, Nodes ( { "n1" } ), Nodes ( { "n1" } ) );
	ShardClusterState_t tNew = ClusterSeen ( sNew, true, 1, dBoth, dBoth );

	EXPECT_STREQ ( fnPlan ( States ( { NodeState ( "n1", { tOld }, { { 0, sOld, 1 } } ), NodeState ( "n3", {}, {} ) } ), false ).cstr(), "create@n1" );
	EXPECT_STREQ ( fnPlan ( States ( { NodeState ( "n1", { tOld, tNew }, { { 0, sOld, 1 } } ), NodeState ( "n3", {}, {} ) } ), false ).cstr(), "join@n3" );
	EXPECT_STREQ ( fnPlan ( States ( { NodeState ( "n1", { tOld, tNew }, { { 0, sOld, 1 } } ), NodeState ( "n3", { tNew }, {} ) } ), false ).cstr(), "move@n1" );
	// out of a cluster which does not run nothing moves
	ShardClusterState_t tClosed = ClusterSeen ( sOld, false, 1, {}, {} );
	EXPECT_STREQ ( fnPlan ( States ( { NodeState ( "n1", { tClosed, tNew }, { { 0, sOld, 1 } } ), NodeState ( "n3", { tNew }, {} ) } ), false ).cstr(), "" );
	EXPECT_STREQ ( fnPlan ( States ( { NodeState ( "n1", { tNew }, { { 0, sNew, 1 } } ), NodeState ( "n3", { tNew }, { { 0, sNew, 1 } } ) } ), false ).cstr(), "stamp@n1 stamp@n3" );
	EXPECT_STREQ ( fnPlan ( States ( { NodeState ( "n1", { tNew }, { { 0, sNew, 2 } } ), NodeState ( "n3", { tNew }, { { 0, sNew, 2 } } ) } ), false ).cstr(), "" );

	// a member which lacks rows leaves, to join again from one which has all of them
	ShardClusterState_t tLacking = tNew;
	tLacking.m_bLacksRows = true;
	const CSphVector<ShardNodeState_t> dLacking = States ( { NodeState ( "n1", { tLacking }, { { 0, sNew, 2 } } ), NodeState ( "n3", { tNew }, { { 0, sNew, 2 } } ) } );
	EXPECT_STREQ ( fnPlan ( dLacking, false ).cstr(), "leave@n1" );
	EXPECT_STREQ ( fnPlan ( States ( { NodeState ( "n1", { tLacking }, { { 0, sNew, 2 } } ), NodeState ( "n3", { tLacking }, { { 0, sNew, 2 } } ) } ), false ).cstr(), "" );

	// the node which returns keeps its old copy until both new ones are there
	CSphVector<ShardNodeState_t> dReturned = States ( { NodeState ( "n1", { tNew }, { { 0, sNew, 2 } } ), NodeState ( "n2", {}, { { 0, "", 1 } } ), NodeState ( "n3", { tNew }, { { 0, sNew, 2 } } ) } );
	dWanted[0].m_sSource = "";
	EXPECT_STREQ ( fnPlan ( dReturned, true ).cstr(), "drop@n2" );
	dReturned[2].m_dCopies.Reset();
	EXPECT_EQ ( strstr ( fnPlan ( dReturned, true ).cstr(), "drop@n2" ), nullptr );
}


// a shard of n1 and n2 was moving away from n1, which is lost: only the cluster it is moving from has a copy with all rows
TEST ( sharding_placement, restarts_of_the_current_layout )
{
	const CSphString sOld = ShardClusterName ( Nodes ( { "n1", "n2" } ) );
	ShardLayout_t dCurrent = MakeLayout ( { { "n1", {0} }, { "n2", {0} } } );
	auto fnPlan = [&dCurrent, &sOld] ( bool bSynced )
	{
		ShardClusterState_t tLeft = ClusterSeen ( sOld, bSynced, 5, Nodes ( { "n2" } ), Nodes ( { "n1", "n2" } ) );
		StrVec_t dBlocked;
		return DescribeActions ( PlanClusterRestarts ( dCurrent, States ( { NodeState ( "n2", { tLeft }, { { 0, sOld, 1 } } ) } ), dBlocked ) );
	};

	EXPECT_STREQ ( fnPlan ( false ).cstr(), "bootstrap@n2" );
	EXPECT_STREQ ( fnPlan ( true ).cstr(), "" );

	// while the other member has the cluster, one which did not start it again leaves it, and then joins it
	const StrVec_t dBoth = Nodes ( { "n1", "n2" } );
	auto fnRejoin = [&dCurrent, &sOld, &dBoth] ( std::initializer_list<ShardClusterState_t> dFirst )
	{
		ShardClusterState_t tSynced = ClusterSeen ( sOld, true, 5, Nodes ( { "n2" } ), Nodes ( { "n2" } ) );
		StrVec_t dBlocked;
		return DescribeActions ( PlanClusterRestarts ( dCurrent, States ( { NodeState ( "n1", dFirst, { { 0, sOld, 1 } } ), NodeState ( "n2", { tSynced }, { { 0, sOld, 1 } } ) } ), dBlocked ) );
	};
	EXPECT_STREQ ( fnRejoin ( { ClusterSeen ( sOld, false, 5, {}, dBoth ) } ).cstr(), "leave@n1" );
	EXPECT_STREQ ( fnRejoin ( {} ).cstr(), "join@n1" );
}


// a takeover waits for the clusters which the copies are in: after a move which was cut, the layout names others
TEST ( sharding_placement, waited_clusters_of_a_takeover )
{
	const StrVec_t dOld = Nodes ( { "n1", "n2" } );
	const CSphString sOld = ShardClusterName ( dOld );
	const ShardLayout_t dListed = MakeLayout ( { { "n1", {0} }, { "n3", {0} } } );
	ShardClusterState_t tLast = ClusterSeen ( sOld, false, 5, {}, {} );
	tLast.m_bLastToLeave = true;
	const ShardClusterState_t tOther = ClusterSeen ( sOld, false, 5, {}, {} );

	const CSphVector<ShardNodeState_t> dStates = States ( { NodeState ( "n1", { tLast }, { { 0, sOld, 1 } } ), NodeState ( "n2", { tOther }, { { 0, sOld, 1 } } ), NodeState ( "n3", {}, {} ) } );
	const CSphVector<WaitedCluster_t> dWaited = GetWaitedClusters ( dListed, dStates );
	ASSERT_EQ ( dWaited.GetLength(), 1 );
	EXPECT_STREQ ( dWaited[0].m_sName.cstr(), sOld.cstr() );
	EXPECT_EQ ( dWaited[0].m_dMembers.GetLength(), 2 );
	StrVec_t dBlocked;
	EXPECT_STREQ ( DescribeActions ( PlanWaitedRestarts ( dWaited, dStates, dBlocked ) ).cstr(), "bootstrap@n1" );
	EXPECT_TRUE ( dBlocked.IsEmpty() );
	// the plan of the layout does not see that cluster
	EXPECT_STREQ ( DescribeActions ( PlanClusterRestarts ( dListed, dStates, dBlocked ) ).cstr(), "" );

	// a member of which nothing is known: nothing is started by itself
	const CSphVector<ShardNodeState_t> dAlone = States ( { NodeState ( "n1", { tLast }, { { 0, sOld, 1 } } ), NodeState ( "n3", {}, {} ) } );
	EXPECT_STREQ ( DescribeActions ( PlanWaitedRestarts ( GetWaitedClusters ( dListed, dAlone ), dAlone, dBlocked ) ).cstr(), "" );
	ASSERT_EQ ( dBlocked.GetLength(), 1 );
	EXPECT_STREQ ( dBlocked[0].cstr(), sOld.cstr() );

	// synced, or left behind by a move: not waited for
	const ShardClusterState_t tSynced = ClusterSeen ( sOld, true, 5, dOld, dOld );
	EXPECT_TRUE ( GetWaitedClusters ( dListed, States ( { NodeState ( "n1", { tSynced }, { { 0, sOld, 1 } } ), NodeState ( "n2", { tSynced }, { { 0, "temp_move_1", 1 } } ) } ) ).IsEmpty() );
}


static ShardNodeState_t WithRouting ( ShardNodeState_t tState, const CSphVector<StrVec_t> & dRouted )
{
	tState.m_dRouted = dRouted;
	return tState;
}


// after a failover which was taken back, or a stop while Buddy moved shards, nodes route differently
TEST ( sharding_placement, current_routing_of_a_takeover )
{
	const CSphVector<StrVec_t> dTwo = Sets ( { Nodes ( { "n1", "n2" } ), Nodes ( { "n1", "n2" } ) } );
	const CSphVector<StrVec_t> dThree = Sets ( { Nodes ( { "n1", "n3" } ), Nodes ( { "n2", "n3" } ) } );
	const std::initializer_list<ShardCopy_t> dBoth = { { 0, "", 0 }, { 1, "", 0 } };
	auto fnNode = [&dBoth] ( const char * szNode, const CSphVector<StrVec_t> & dRouted ) { return WithRouting ( NodeState ( szNode, {}, dBoth ), dRouted ); };
	auto fnPick = [] ( const CSphVector<ShardNodeState_t> & dStates, const CSphVector<StrVec_t> & dListed, const CSphVector<StrVec_t> & dPending )
	{
		CSphVector<StrVec_t> dRouting;
		if ( !PickCurrentRouting ( dStates, dListed, dPending, dRouting ) )
			return CSphString ( "blocked" );

		ShardLayout_t dLayout;
		ARRAY_FOREACH ( iShard, dRouting )
			SetShardHolders ( dLayout, iShard, dRouting[iShard] );
		return CSphString ( Describe ( dLayout ).cstr() );
	};
	const CSphString sTwo ( "n1:0,1 n2:0,1" );

	// no node has the table
	EXPECT_STREQ ( fnPick ( States ( { NodeState ( "n1", {}, dBoth ) } ), dTwo, {} ).cstr(), "" );
	// a node which stopped first is behind, whether it leads or not: the rows name what the others have
	EXPECT_STREQ ( fnPick ( States ( { fnNode ( "n1", dTwo ), fnNode ( "n2", dTwo ), fnNode ( "n3", dThree ) } ), dTwo, {} ).cstr(), sTwo.cstr() );
	EXPECT_STREQ ( fnPick ( States ( { fnNode ( "n3", dThree ), fnNode ( "n1", dTwo ) } ), dTwo, {} ).cstr(), sTwo.cstr() );
	// Buddy writes its rows last: all nodes on the new layout with old rows, and one new with two old
	const CSphString sThree = fnPick ( States ( { fnNode ( "n1", dThree ), fnNode ( "n2", dThree ), fnNode ( "n3", dThree ) } ), dTwo, dThree );
	EXPECT_STRNE ( sThree.cstr(), sTwo.cstr() );
	EXPECT_STREQ ( fnPick ( States ( { fnNode ( "n1", dTwo ), fnNode ( "n2", dTwo ), fnNode ( "n3", dThree ) } ), dTwo, dThree ).cstr(), sThree.cstr() );
	// a copy which the pending layout names is not there
	EXPECT_STREQ ( fnPick ( States ( { fnNode ( "n1", dTwo ), fnNode ( "n2", dThree ), WithRouting ( NodeState ( "n3", {}, {} ), dThree ) } ), dTwo, dThree ).cstr(), sTwo.cstr() );
	// neither the rows nor the pending layout: the one which more nodes have, and none of two
	EXPECT_STREQ ( fnPick ( States ( { fnNode ( "n1", dThree ), fnNode ( "n2", dThree ), fnNode ( "n3", dTwo ) } ), {}, {} ).cstr(), sThree.cstr() );
	const CSphVector<StrVec_t> dOneWay = Sets ( { Nodes ( { "n1" } ), Nodes ( { "n2" } ) } );
	const CSphVector<StrVec_t> dOtherWay = Sets ( { Nodes ( { "n2" } ), Nodes ( { "n1" } ) } );
	EXPECT_STREQ ( fnPick ( States ( { fnNode ( "n1", dOneWay ), fnNode ( "n2", dOtherWay ) } ), {}, {} ).cstr(), "blocked" );
}


// Buddy was cut between the DROP and the CREATE: nodes have no table, and those which have one may be behind
TEST ( sharding_placement, current_routing_with_a_node_without_the_table )
{
	const CSphVector<StrVec_t> dOld = Sets ( { Nodes ( { "n1", "n2" } ) } );
	const CSphVector<StrVec_t> dNew = Sets ( { Nodes ( { "n2", "n3" } ) } );
	auto fnPick = [] ( const CSphVector<ShardNodeState_t> & dStates, const CSphVector<StrVec_t> & dListed, const CSphVector<StrVec_t> & dPending )
	{
		CSphVector<StrVec_t> dRouting;
		if ( !PickCurrentRouting ( dStates, dListed, dPending, dRouting ) )
			return CSphString ( "blocked" );

		ShardLayout_t dLayout;
		ARRAY_FOREACH ( iShard, dRouting )
			SetShardHolders ( dLayout, iShard, dRouting[iShard] );
		return CSphString ( Describe ( dLayout ).cstr() );
	};
	const std::initializer_list<ShardCopy_t> dHas = { { 0, "", 0 } };
	// n1 stopped first and is the only node with the table, which names the layout before
	const CSphVector<ShardNodeState_t> dStates = States ( { WithRouting ( NodeState ( "n1", {}, dHas ), dOld ), NodeState ( "n2", {}, dHas ), NodeState ( "n3", {}, dHas ) } );
	EXPECT_STREQ ( fnPick ( dStates, dOld, dNew ).cstr(), "n2:0 n3:0" );
	// the pending layout names a copy which is not there: the table of n1 agrees with the rows
	const CSphVector<ShardNodeState_t> dNotJoined = States ( { WithRouting ( NodeState ( "n1", {}, dHas ), dOld ), NodeState ( "n2", {}, dHas ), NodeState ( "n3", {}, {} ) } );
	EXPECT_STREQ ( fnPick ( dNotJoined, dOld, dNew ).cstr(), "n1:0 n2:0" );
	// no pending layout, and the only table does not agree with the rows
	EXPECT_STREQ ( fnPick ( dStates, dNew, {} ).cstr(), "blocked" );
	EXPECT_STREQ ( fnPick ( dStates, dOld, {} ).cstr(), "n1:0 n2:0" );
	// no table at all: the pending layout when it is complete, the rows otherwise
	EXPECT_STREQ ( fnPick ( States ( { NodeState ( "n2", {}, dHas ), NodeState ( "n3", {}, dHas ) } ), dOld, dNew ).cstr(), "n2:0 n3:0" );
	EXPECT_STREQ ( fnPick ( States ( { NodeState ( "n2", {}, dHas ), NodeState ( "n3", {}, {} ) } ), dOld, dNew ).cstr(), "" );

	// a shard without replicas moves from n1 to n2, which gets an empty table first: it has the rows once n1 dropped them
	const CSphVector<StrVec_t> dFrom = Sets ( { Nodes ( { "n1" } ) } );
	const CSphVector<StrVec_t> dTo = Sets ( { Nodes ( { "n2" } ) } );
	EXPECT_STREQ ( fnPick ( States ( { NodeState ( "n1", {}, dHas ), NodeState ( "n2", {}, dHas ) } ), dFrom, dTo ).cstr(), "" );
	EXPECT_STREQ ( fnPick ( States ( { NodeState ( "n1", {}, {} ), NodeState ( "n2", {}, dHas ) } ), dFrom, dTo ).cstr(), "n2:0" );
}


// the states after old node 3 stopped first and Buddy moved its shards back to the two others
TEST ( sharding_placement, leftover_copies_are_not_waited_for )
{
	const CSphString sPair = ShardClusterName ( Nodes ( { "n1", "n2" } ) );
	const CSphString sLeft = ShardClusterName ( Nodes ( { "n1", "n3" } ) );
	const CSphVector<StrVec_t> dTwo = Sets ( { Nodes ( { "n1", "n2" } ) } );
	ShardClusterState_t tSynced = ClusterSeen ( sPair, true, 5, Nodes ( { "n1", "n2" } ), Nodes ( { "n1", "n2" } ) );
	ShardClusterState_t tWaits = ClusterSeen ( sLeft, false, -1, {}, {} );
	tWaits.m_bNoState = true;
	const CSphVector<ShardNodeState_t> dStates = States ( { NodeState ( "n1", { tSynced }, { { 0, sPair, 0 } } ), NodeState ( "n2", { tSynced }, { { 0, sPair, 0 } } ),
		NodeState ( "n3", { tWaits }, { { 0, sLeft, 0 } } ) } );
	const ShardLayout_t dHeld = MakeLayout ( { { "n1", {0} }, { "n2", {0} } } );

	const CSphVector<ShardNodeState_t> dLive = DropLeftoverCopies ( dStates, dTwo, dTwo );
	EXPECT_TRUE ( dLive[2].m_dCopies.IsEmpty() );
	EXPECT_EQ ( dLive[0].m_dCopies.GetLength(), 1 );
	EXPECT_TRUE ( GetWaitedClusters ( dHeld, dLive ).IsEmpty() );
	// where no node which it is routed to has the shard, the copy elsewhere is all there is
	const CSphVector<ShardNodeState_t> dOnly = States ( { NodeState ( "n1", {}, {} ), NodeState ( "n3", { tWaits }, { { 0, sLeft, 0 } } ) } );
	EXPECT_EQ ( GetWaitedClusters ( dHeld, DropLeftoverCopies ( dOnly, dTwo, dTwo ) ).GetLength(), 1 );
}


// Buddy was cut between ALTER CLUSTER DROP and ADD: the copy of n2 is outside the cluster and has every row, the one
// of n1, which stopped first, is still in it
TEST ( sharding_placement, copy_taken_out_of_its_cluster )
{
	const CSphString sCluster = ShardClusterName ( Nodes ( { "n1", "n2" } ) );
	const CSphVector<StrVec_t> dBoth = Sets ( { Nodes ( { "n1", "n2" } ) } );
	ShardClusterState_t tLast = ClusterSeen ( sCluster, false, 7, {}, {} );
	tLast.m_bLastToLeave = true;
	const ShardNodeState_t tFirst = NodeState ( "n1", { ClusterSeen ( sCluster, false, 5, {}, {} ) }, { { 0, sCluster, 0 } } );
	const ShardNodeState_t tSecond = NodeState ( "n2", { tLast }, { { 0, "", 0 } } );

	for ( const auto & dStates : { States ( { tFirst, tSecond } ), States ( { tSecond, tFirst } ) } )
	{
		const CSphVector<ShardNodeState_t> dKept = DropTakenOutCopies ( dStates );
		const CSphVector<ShardNodeState_t> dLive = DropLeftoverCopies ( dKept, dBoth, dBoth );
		EXPECT_TRUE ( GetWaitedClusters ( MakeLayout ( { { "n1", {0} }, { "n2", {0} } } ), dLive ).IsEmpty() );
		ShardLayout_t dLayout;
		StrVec_t dSources;
		PlanTakeOver ( dBoth, dBoth, dLive, dLayout, dSources );
		EXPECT_STREQ ( Describe ( dLayout ).cstr(), "n1:0 n2:0" );
		EXPECT_STREQ ( dSources[0].cstr(), "n2" );
	}

	// started from the node of the copy itself: nothing takes it out
	tLast.m_bLastToLeave = false;
	ShardClusterState_t tAhead = ClusterSeen ( sCluster, false, 9, {}, {} );
	tAhead.m_bLastToLeave = true;
	const CSphVector<ShardNodeState_t> dAhead = DropTakenOutCopies ( States ( { NodeState ( "n1", { tAhead }, { { 0, sCluster, 0 } } ),
		NodeState ( "n2", { tLast }, { { 0, "", 0 } } ) } ) );
	EXPECT_EQ ( dAhead[0].m_dCopies.GetLength(), 1 );
	// the only copy of a shard is kept
	EXPECT_EQ ( DropTakenOutCopies ( States ( { tFirst, NodeState ( "n2", { tLast }, {} ) } ) )[0].m_dCopies.GetLength(), 1 );
}


// Buddy was cut while it wrote the rows of a new layout: after the DELETE, or between the INSERTs
TEST ( sharding_placement, tables_and_rows_of_a_cut_rebalance )
{
	StrVec_t dTables = Nodes ( { "a" } );
	AddPendingTables ( dTables, Nodes ( { "rebalance_pending_scheme:a", "rebalance_pending_scheme:b", "rebalance_pending_scheme:c", "other:d" } ),
		Nodes ( { "c" } ) );
	ASSERT_EQ ( dTables.GetLength(), 2 );
	EXPECT_STREQ ( dTables[1].cstr(), "b" );

	CSphVector<StrVec_t> dListed = Sets ( { Nodes ( { "n1" } ) } );
	ListByPending ( dListed, Sets ( { Nodes ( { "n2" } ), Nodes ( { "n3" } ) } ) );
	ASSERT_EQ ( dListed.GetLength(), 2 );
	EXPECT_STREQ ( dListed[0][0].cstr(), "n1" );
	EXPECT_STREQ ( dListed[1][0].cstr(), "n3" );
}


// a node which has the cluster with no copy in it is a member, so that the name is that of the members
TEST ( sharding_placement, members_which_report_the_cluster )
{
	const CSphString sCluster = ShardClusterName ( Nodes ( { "n2", "n3" } ) );
	const ShardClusterState_t tHas = ClusterSeen ( sCluster, false, 5, {}, {} );
	ShardClusterState_t tWaits = ClusterSeen ( sCluster, false, -1, {}, {} );
	tWaits.m_bNoState = true;
	const CSphVector<ShardNodeState_t> dStates = States ( { NodeState ( "n2", { tHas }, {} ), NodeState ( "n3", { tWaits }, { { 0, sCluster, 0 } } ) } );

	const CSphVector<WaitedCluster_t> dWaited = GetWaitedClusters ( MakeLayout ( { { "n1", {0} } } ), dStates );
	ASSERT_EQ ( dWaited.GetLength(), 1 );
	EXPECT_EQ ( dWaited[0].m_dMembers.GetLength(), 2 );
	StrVec_t dBlocked;
	EXPECT_STREQ ( DescribeActions ( PlanWaitedRestarts ( dWaited, dStates, dBlocked ) ).cstr(), "bootstrap@n2" );
}


// the queue of Buddy: the CREATE of a node counts only when nothing newer about the table is queued, for any node
TEST ( sharding_placement, queued_create )
{
	auto fnChange = [] ( int64_t iCreated, const char * szNode, const char * szGroup, bool bCreate, bool bDone )
	{
		QueuedChange_t tChange;
		tChange.m_iCreated = iCreated;
		tChange.m_iId = iCreated;
		tChange.m_sNode = szNode;
		tChange.m_sGroup = szGroup;
		tChange.m_bCreate = bCreate;
		tChange.m_bDone = bDone;
		return tChange;
	};
	CSphVector<QueuedChange_t> dQueue;
	// a CREATE alone, as of the statement which made the table
	dQueue.Add ( fnChange ( 1, "n1", "create", true, false ) );
	EXPECT_EQ ( PickQueuedCreate ( dQueue, "n1" ), -1 );

	dQueue.Add ( fnChange ( 2, "n1", "move1", false, true ) );
	dQueue.Add ( fnChange ( 3, "n1", "move1", true, false ) );
	dQueue.Add ( fnChange ( 4, "n2", "move1", true, false ) );
	EXPECT_EQ ( PickQueuedCreate ( dQueue, "n1" ), 2 );
	EXPECT_EQ ( PickQueuedCreate ( dQueue, "n2" ), 3 );

	// a later rebalance: what was left of the one before does not count
	dQueue.Add ( fnChange ( 5, "n2", "move2", false, true ) );
	dQueue.Add ( fnChange ( 6, "n2", "move2", true, false ) );
	EXPECT_EQ ( PickQueuedCreate ( dQueue, "n1" ), -1 );
	EXPECT_EQ ( PickQueuedCreate ( dQueue, "n2" ), 5 );

	// done already
	dQueue.Last().m_bDone = true;
	EXPECT_EQ ( PickQueuedCreate ( dQueue, "n2" ), -1 );
	dQueue.Last().m_bDone = false;

	// a user drops the table after the rebalance, on another node
	dQueue.Add ( fnChange ( 7, "n3", "", false, false ) );
	EXPECT_EQ ( PickQueuedCreate ( dQueue, "n2" ), -1 );
}


// the job of the leader goes on while this holds: nothing else looks at a member which sends no event
TEST ( sharding_placement, unsynced_shard_cluster )
{
	const CSphString sCluster = ShardClusterName ( Nodes ( { "n1", "n2" } ) );
	const ShardClusterState_t tSynced = ClusterSeen ( sCluster, true, 7, Nodes ( { "n1", "n2" } ), Nodes ( { "n1", "n2" } ) );
	ShardClusterState_t tJoining = ClusterSeen ( sCluster, false, 7, {}, {} );
	tJoining.m_bStarting = true;
	ShardClusterState_t tStuck = tJoining;
	tStuck.m_bStuck = true;

	EXPECT_FALSE ( HasUnsyncedShardCluster ( States ( { NodeState ( "n1", { tSynced }, {} ), NodeState ( "n2", { tSynced }, {} ) } ) ) );
	EXPECT_TRUE ( HasUnsyncedShardCluster ( States ( { NodeState ( "n1", { tSynced }, {} ), NodeState ( "n2", { tJoining }, {} ) } ) ) );
	EXPECT_TRUE ( HasUnsyncedShardCluster ( States ( { NodeState ( "n1", { tSynced }, {} ), NodeState ( "n2", { tStuck }, {} ) } ) ) );
	// a node which is gone did not answer: only what the others have counts
	EXPECT_FALSE ( HasUnsyncedShardCluster ( States ( { NodeState ( "n1", { tSynced }, {} ) } ) ) );
}


// members which restarted while none was in a primary view dial old ports of each other, and stay joining
TEST ( sharding_placement, members_stuck_joining )
{
	const StrVec_t dBoth = Nodes ( { "n1", "n2" } );
	const CSphString sCluster = ShardClusterName ( dBoth );
	ShardLayout_t dCurrent = MakeLayout ( { { "n1", {0} }, { "n2", {0} } } );
	auto fnJoining = [&sCluster] ( int64_t iSeqNo, bool bStuck )
	{
		ShardClusterState_t tState = ClusterSeen ( sCluster, false, iSeqNo, {}, {} );
		tState.m_bStarting = true;
		tState.m_bStuck = bStuck;
		return tState;
	};
	auto fnPlan = [&dCurrent, &sCluster] ( const ShardClusterState_t & tFirst, const ShardClusterState_t & tSecond )
	{
		StrVec_t dBlocked;
		return DescribeActions ( PlanClusterRestarts ( dCurrent, States ( { NodeState ( "n1", { tFirst }, { { 0, sCluster, 1 } } ), NodeState ( "n2", { tSecond }, { { 0, sCluster, 1 } } ) } ), dBlocked ) );
	};

	// none is primary: the one with the most writes restarts the cluster, whether they are stuck or not
	EXPECT_STREQ ( fnPlan ( fnJoining ( 5, false ), fnJoining ( 7, false ) ).cstr(), "bootstrap@n2" );
	EXPECT_STREQ ( fnPlan ( fnJoining ( 5, true ), fnJoining ( 7, true ) ).cstr(), "bootstrap@n2" );

	// a member which lacks rows has writes which the other lacks: nobody restarts the cluster. A member which still joins
	// is waited for, one which is stuck is not, and the shard is reported as read-only
	ShardClusterState_t tLacking = fnJoining ( 7, false );
	tLacking.m_bLacksRows = true;
	ShardClusterState_t tStuckLacking = tLacking;
	tStuckLacking.m_bStuck = true;
	auto fnBlocked = [&dCurrent, &sCluster] ( const ShardClusterState_t & tFirst, const ShardClusterState_t & tSecond )
	{
		StrVec_t dBlocked;
		PlanClusterRestarts ( dCurrent, States ( { NodeState ( "n1", { tFirst }, { { 0, sCluster, 1 } } ), NodeState ( "n2", { tSecond }, { { 0, sCluster, 1 } } ) } ), dBlocked );
		return dBlocked.GetLength();
	};
	EXPECT_EQ ( fnBlocked ( fnJoining ( 5, false ), tLacking ), 0 );
	EXPECT_EQ ( fnBlocked ( fnJoining ( 5, true ), tStuckLacking ), 1 );

	// beside a primary member one which just joins is waited for, and one which is stuck leaves, to join again
	const ShardClusterState_t tSynced = ClusterSeen ( sCluster, true, 7, Nodes ( { "n2" } ), Nodes ( { "n2" } ) );
	EXPECT_STREQ ( fnPlan ( fnJoining ( 5, false ), tSynced ).cstr(), "" );
	EXPECT_STREQ ( fnPlan ( fnJoining ( 5, true ), tSynced ).cstr(), "leave@n1" );
}


// a shard cluster which no table of this user cluster has shards in
TEST ( sharding_placement, clusters_in_use )
{
	const CSphString sOther = ShardClusterName ( Nodes ( { "n1", "n2" } ) );
	auto fnPlan = [&sOther] ( bool bUsed, bool bKeepAll )
	{
		ShardClusterState_t tSeen = ClusterSeen ( sOther, true, 1, Nodes ( { "n1", "n2" } ), Nodes ( { "n1", "n2" } ) );
		tSeen.m_bUsed = bUsed;
		StrVec_t dBlocked;
		return DescribeActions ( PlanShardActions ( CSphVector<ShardWanted_t>(), States ( { NodeState ( "n1", { tSeen }, {} ) } ), {}, true, dBlocked, bKeepAll ) );
	};

	EXPECT_STREQ ( fnPlan ( false, false ).cstr(), "delete@n1" );
	// a table of another user cluster has shards in it
	EXPECT_STREQ ( fnPlan ( true, false ).cstr(), "" );
	// while tables of Buddy are not all taken over
	EXPECT_STREQ ( fnPlan ( false, true ).cstr(), "" );
}


// a move which fails again and again takes a copy from its cluster and gives it back each time
TEST ( sharding_placement, stamps_of_copies_given_up_and_taken_back )
{
	constexpr int64_t VERSION = 10, CHANGE = VERSION+LAYOUT_VERSION_STEP;

	int64_t iStamp = VERSION;
	for ( int i = 0; i<10; ++i )
	{
		iStamp = StampOfGivenUpCopy ( iStamp, VERSION );
		EXPECT_EQ ( iStamp, VERSION+1 );
		// also when nothing took it back in between
		EXPECT_EQ ( StampOfGivenUpCopy ( iStamp, VERSION ), VERSION+1 );
		iStamp = StampOfTakenBackCopy ( iStamp, VERSION );
		EXPECT_EQ ( iStamp, VERSION );
	}

	// stamped for a change in progress
	EXPECT_EQ ( StampOfGivenUpCopy ( CHANGE, VERSION ), CHANGE+1 );
	EXPECT_EQ ( StampOfTakenBackCopy ( CHANGE+1, VERSION ), CHANGE );
	EXPECT_EQ ( StampOfTakenBackCopy ( CHANGE, VERSION ), CHANGE );

	// one which is behind its shard, or never got a stamp, stays as it is
	for ( int64_t iBehind : { int64_t(0), VERSION-1, VERSION-LAYOUT_VERSION_STEP } )
	{
		EXPECT_EQ ( StampOfGivenUpCopy ( iBehind, VERSION ), iBehind );
		EXPECT_EQ ( StampOfTakenBackCopy ( iBehind, VERSION ), iBehind );
	}
	EXPECT_EQ ( StampOfTakenBackCopy ( 0, 0 ), 0 );
}


// copies of a shard with replicas in no cluster: the one which was in the cluster until the cluster gave it up is
// stamped one above the version of the shard, and is the source
TEST ( sharding_placement, source_of_copies_in_no_cluster )
{
	const StrVec_t dBoth = Nodes ( { "n1", "n2" } );
	const CSphString sPair = ShardClusterName ( dBoth );
	const CSphString sOld = ShardClusterName ( Nodes ( { "n1", "n2", "n3" } ) );
	constexpr int64_t VERSION = 10, GIVEN_UP = VERSION+1;
	CSphVector<ShardWanted_t> dWanted;
	dWanted.Add ( { dBoth, "", VERSION } );
	ShardClusterState_t tPair = ClusterSeen ( sPair, true, 1, dBoth, dBoth );
	ShardClusterState_t tOld = ClusterSeen ( sOld, false, 1, {}, {} );
	auto fnPlan = [&dWanted, &tPair, &tOld, &sOld] ( const ShardCopy_t & tFirst, const ShardCopy_t & tSecond )
	{
		StrVec_t dBlocked;
		return DescribeActions ( PlanShardActions ( dWanted, States ( { NodeState ( "n1", { tOld, tPair }, { tFirst } ), NodeState ( "n2", { tOld, tPair }, { tSecond } ) } ), Nodes ( { sOld.cstr() } ), false, dBlocked ) );
	};

	// n1 left the cluster before it was taken from n2
	EXPECT_STREQ ( fnPlan ( { 0, "", VERSION }, { 0, "", GIVEN_UP } ).cstr(), "drop_other@n1" );
	// a move failed, and both were in the cluster until then: the copies have the same rows
	EXPECT_STREQ ( fnPlan ( { 0, "", GIVEN_UP }, { 0, "", GIVEN_UP } ).cstr(), "drop_other@n2" );
	// n1 was away, and its copy is still in the cluster which it had
	EXPECT_STREQ ( fnPlan ( { 0, sOld, VERSION }, { 0, "", GIVEN_UP } ).cstr(), "drop_other@n1" );
	// copies which are both still in one cluster are both kept until it runs again, whatever their stamps: a stamp and
	// the loss of the table are saved together, so neither was given up
	EXPECT_STREQ ( fnPlan ( { 0, sOld, VERSION }, { 0, sOld, GIVEN_UP } ).cstr(), "" );

	EXPECT_EQ ( StampOfGivenUpCopy ( VERSION, VERSION ), GIVEN_UP );
	// it was away when the shard got its version
	EXPECT_EQ ( StampOfGivenUpCopy ( VERSION-LAYOUT_VERSION_STEP, VERSION ), VERSION-LAYOUT_VERSION_STEP );
	// both copies were stamped for a change in progress, n1 was away when the cluster gave up the copy of n2
	const int64_t CHANGE = VERSION+LAYOUT_VERSION_STEP;
	EXPECT_STREQ ( fnPlan ( { 0, "", CHANGE }, { 0, "", StampOfGivenUpCopy ( CHANGE, VERSION ) } ).cstr(), "drop_other@n1" );
}


TEST ( sharding_placement, copies_of_an_earlier_table )
{
	const int64_t iFirst = 1000000;
	EXPECT_TRUE ( IsCopyOfTable ( iFirst, iFirst, iFirst ) );
	// stamped for a change which this node has not applied yet
	EXPECT_TRUE ( IsCopyOfTable ( iFirst+1, iFirst, iFirst ) );
	EXPECT_FALSE ( IsCopyOfTable ( iFirst-1, iFirst, iFirst+5 ) );
	EXPECT_FALSE ( IsCopyOfTable ( 0, iFirst, iFirst ) );
	// the earlier table was made by a node with a clock ahead
	EXPECT_FALSE ( IsCopyOfTable ( iFirst+10000, iFirst, iFirst ) );
	// a table which was taken over from Buddy: its copies carry no version
	EXPECT_TRUE ( IsCopyOfTable ( 0, 0, 1 ) );
}


// the takeover of a table which was made without a layout: nodes as the table routes to them and as its maker recorded them
TEST ( sharding_placement, take_over )
{
	ShardLayout_t dLayout;
	StrVec_t dSources;
	CSphString sSet = ShardClusterName ( Nodes ( { "n1", "n2" } ) );
	ShardClusterState_t tSynced = ClusterSeen ( sSet, true, 1, Nodes ( { "n1", "n2" } ), Nodes ( { "n1", "n2" } ) );

	// whole: every shard stays where it is
	PlanTakeOver ( Sets ( { Nodes ( { "n1", "n2" } ) } ), Sets ( { Nodes ( { "n1", "n2" } ) } ),
		States ( { NodeState ( "n1", { tSynced }, { { 0, sSet, 0 } } ), NodeState ( "n2", { tSynced }, { { 0, sSet, 0 } } ) } ), dLayout, dSources );
	EXPECT_STREQ ( Describe ( dLayout ).cstr(), "n1:0 n2:0" );
	EXPECT_TRUE ( dSources[0].IsEmpty() );

	// a move which was interrupted before the table was told: the shard is read where the table routes to
	PlanTakeOver ( Sets ( { Nodes ( { "n1" } ) } ), Sets ( { Nodes ( { "n1" } ) } ),
		States ( { NodeState ( "n1", {}, { { 0, "", 0 } } ), NodeState ( "n2", {}, { { 0, "", 0 } } ) } ), dLayout, dSources );
	EXPECT_STREQ ( Describe ( dLayout ).cstr(), "n1:0" );

	// the source is gone already: the copy which is left is the shard
	PlanTakeOver ( Sets ( { Nodes ( { "n1" } ) } ), Sets ( { Nodes ( { "n1" } ) } ),
		States ( { NodeState ( "n1", {}, {} ), NodeState ( "n2", {}, { { 0, "", 0 } } ) } ), dLayout, dSources );
	EXPECT_STREQ ( Describe ( dLayout ).cstr(), "n2:0" );
	EXPECT_TRUE ( dSources[0].IsEmpty() );

	// a replica which was not made yet: the shard is served by the one which has it until the other has joined
	PlanTakeOver ( Sets ( { Nodes ( { "n2", "n1" } ) } ), Sets ( { Nodes ( { "n1", "n2" } ) } ),
		States ( { NodeState ( "n1", { tSynced }, { { 0, sSet, 0 } } ), NodeState ( "n2", {}, {} ) } ), dLayout, dSources );
	EXPECT_STREQ ( Describe ( dLayout ).cstr(), "n1:0 n2:0" );
	EXPECT_STREQ ( dSources[0].cstr(), "n1" );

	// the node which stopped first joined a cluster without the table and kept its copy in no cluster: of a shard with
	// replicas the copy in a cluster is the current one, even where the table of no node routes to it yet
	PlanTakeOver ( Sets ( { Nodes ( { "n1" } ) } ), Sets ( { Nodes ( { "n1", "n2" } ) } ),
		States ( { NodeState ( "n1", {}, { { 0, "", 0 } } ), NodeState ( "n2", { tSynced }, { { 0, sSet, 0 } } ) } ), dLayout, dSources );
	EXPECT_STREQ ( dSources[0].cstr(), "n2" );

	// no node has the table any more, so nothing is routed: the rows say how many replicas the shard has
	PlanTakeOver ( Sets ( { Nodes ( {} ) } ), Sets ( { Nodes ( { "n2", "n1" } ) } ),
		States ( { NodeState ( "n1", { tSynced }, { { 0, sSet, 0 } } ), NodeState ( "n2", {}, {} ) } ), dLayout, dSources );
	EXPECT_STREQ ( Describe ( dLayout ).cstr(), "n1:0 n2:0" );
	EXPECT_STREQ ( dSources[0].cstr(), "n1" );
}


// writes the meta of the table, checks that it is JSON and reads it back
static void CheckMetaRoundTrip ( const ShardIndex_c & tSaved )
{
	CSphString sError, sMeta;
	ASSERT_TRUE ( SaveShardMeta ( "t", tSaved, sError ) ) << sError.cstr();
	ASSERT_TRUE ( ReadShardMetaFile ( tSaved, sMeta, sError ) ) << sError.cstr();
	EXPECT_TRUE ( bson::ValidateJson ( sMeta.cstr(), &sError ) ) << sError.cstr() << "\n" << sMeta.cstr();

	DistributedIndexRefPtr_t pLoaded { new ShardIndex_c };
	ShardIndex_c & tLoaded = *AsShard ( pLoaded.Ptr() );
	StrVec_t dWarnings;
	ASSERT_TRUE ( LoadShardMeta ( "t", tSaved.m_sIndexPath, tLoaded, dWarnings, sError ) ) << sError.cstr();
	EXPECT_STREQ ( Describe ( tLoaded.m_dLayout ).cstr(), Describe ( tSaved.m_dLayout ).cstr() );
	EXPECT_EQ ( tLoaded.m_tTarget.m_iChangeId, tSaved.m_tTarget.m_iChangeId );
	EXPECT_STREQ ( Describe ( tLoaded.m_tTarget.m_dLayout ).cstr(), Describe ( tSaved.m_tTarget.m_dLayout ).cstr() );
	EXPECT_EQ ( tLoaded.m_tTarget.m_dSources.GetLength(), tSaved.m_tTarget.m_dSources.GetLength() );
}


TEST ( sharding_meta, empty_lists )
{
	DistributedIndexRefPtr_t pShard { new ShardIndex_c };
	ShardIndex_c & tShard = *AsShard ( pShard.Ptr() );
	tShard.m_sIndexPath = "gtest_shard_meta";

	// no layout yet
	CheckMetaRoundTrip ( tShard );

	// 2 shards without replicas on 3 nodes: one node holds nothing, and no shard of the change has a source
	tShard.m_dLayout = MakeLayout ( { { "n1", { 0 } }, { "n2", { 1 } }, { "n3", {} } } );
	tShard.m_tTarget.m_iChangeId = 1;
	tShard.m_tTarget.m_dLayout = tShard.m_dLayout;
	CheckMetaRoundTrip ( tShard );

	// a change to an empty layout
	tShard.m_tTarget.m_dLayout.Reset();
	CheckMetaRoundTrip ( tShard );

	unlink ( "gtest_shard_meta.meta" );
}