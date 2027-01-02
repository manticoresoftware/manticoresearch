//
// Copyright (c) 2026, Manticore Software LTD (https://manticoresearch.com)
// All rights reserved
//
// This program is free software; you can redistribute it and/or modify
// it under the terms of the GNU General Public License. You should have
// received a copy of the GPL license along with this program; if you
// did not, you can find it at http://www.gnu.org/
//

#include "sharding_placement.h"

#include "std/ints.h"

void SortNodes ( StrVec_t & dNodes )
{
	dNodes.Sort();
}


CSphVector<StrVec_t> GetShardHolders ( const ShardLayout_t & dLayout )
{
	CSphVector<StrVec_t> dHolders;
	for ( const auto & tNode : dLayout )
		for ( int iShard : tNode.m_dShards )
		{
			if ( iShard>=dHolders.GetLength() )
				dHolders.Resize ( iShard+1 );
			dHolders[iShard].Add ( tNode.m_sNode );
		}

	for ( auto & dNodes : dHolders )
		SortNodes ( dNodes );

	return dHolders;
}
static ShardLayout_t EmptyShardLayout ( const StrVec_t & dNodes )
{
	ShardLayout_t dLayout;
	for ( const auto & sNode : dNodes )
		dLayout.Add().m_sNode = sNode;

	return dLayout;
}


// the nodes with the fewest shards that do not hold this one yet; the choice among them depends on the shard and replica numbers only
static int PickReplicaNode ( const ShardLayout_t & dLayout, int iShard, int iReplica )
{
	int iMin = INT_MAX;
	for ( const auto & tNode : dLayout )
		iMin = Min ( iMin, tNode.m_dShards.GetLength() );

	CSphVector<int> dCandidates;
	ARRAY_FOREACH ( i, dLayout )
		if ( dLayout[i].m_dShards.GetLength()==iMin && !dLayout[i].m_dShards.Contains ( iShard ) )
			dCandidates.Add ( i );

	assert ( !dCandidates.IsEmpty() );
	return dCandidates [ ( iShard+iReplica ) % dCandidates.GetLength() ];
}


ShardLayout_t CreateShardLayout ( StrVec_t dNodes, int iShards, int iReplicas )
{
	dNodes.Uniq();
	assert ( iReplicas>0 && iReplicas<=dNodes.GetLength() );

	ShardLayout_t dLayout = EmptyShardLayout ( dNodes );
	for ( int iShard=0; iShard<iShards; ++iShard )
		for ( int iReplica=0; iReplica<iReplicas; ++iReplica )
			dLayout [ PickReplicaNode ( dLayout, iShard, iReplica ) ].m_dShards.Add ( iShard );

	return dLayout;
}


int GetShardCount ( const ShardLayout_t & dLayout )
{
	CSphVector<int> dShards;
	for ( const auto & tNode : dLayout )
		dShards.Append ( tNode.m_dShards );

	dShards.Uniq();
	return dShards.GetLength();
}


// the same set of nodes, in whatever order
static bool SameNodes ( const StrVec_t & dFirst, const StrVec_t & dSecond )
{
	return dFirst.GetLength()==dSecond.GetLength() && dFirst.all_of ( [&dSecond] ( const CSphString & sNode ) { return dSecond.Contains ( sNode ); } );
}



static StrVec_t GetLayoutNodes ( const ShardLayout_t & dLayout )
{
	StrVec_t dNodes;
	for ( const auto & tNode : dLayout )
		dNodes.Add ( tNode.m_sNode );

	return dNodes;
}


void UpdateShardVersions ( const ShardLayout_t & dOld, const ShardLayout_t & dNew, int64_t iVersion, CSphVector<int64_t> & dShardVersions )
{
	CSphVector<StrVec_t> dBefore = GetShardHolders ( dOld );
	CSphVector<StrVec_t> dAfter = GetShardHolders ( dNew );
	const StrVec_t dNone;
	dShardVersions.Resize ( dAfter.GetLength() );
	ARRAY_FOREACH ( iShard, dShardVersions )
		if ( !SameNodes ( iShard<dBefore.GetLength() ? dBefore[iShard] : dNone, dAfter[iShard] ) )
			dShardVersions[iShard] = iVersion;
}


static int GetShardReplicaCount ( const ShardLayout_t & dLayout )
{
	int iReplicas = 1;
	for ( const auto & dNodes : GetShardHolders ( dLayout ) )
		iReplicas = Max ( iReplicas, dNodes.GetLength() );

	return iReplicas;
}


static int FindLeastLoadedNodeWithout ( const ShardLayout_t & dLayout, int iShard )
{
	int iFound = -1;
	ARRAY_FOREACH ( i, dLayout )
		if ( !dLayout[i].m_dShards.Contains ( iShard ) && ( iFound<0 || dLayout[i].m_dShards.GetLength()<dLayout[iFound].m_dShards.GetLength() ) )
			iFound = i;

	return iFound;
}


ShardLayout_t FailoverShardLayout ( const ShardLayout_t & dLayout, const StrVec_t & dAliveNodes )
{
	ShardLayout_t dNew;
	CSphVector<int> dLostShards;
	StrVec_t dNewNodes = dAliveNodes;
	for ( const auto & tNode : dLayout )
	{
		if ( dAliveNodes.Contains ( tNode.m_sNode ) )
		{
			dNew.Add ( tNode );
			dNewNodes.RemoveValue ( tNode.m_sNode );
		} else
		{
			for ( int iShard : tNode.m_dShards )
				if ( !dLostShards.Contains ( iShard ) )
					dLostShards.Add ( iShard );
		}
	}

	for ( const auto & sNode : dNewNodes )
		dNew.Add().m_sNode = sNode;

	if ( dNew.any_of ( [] ( const ShardNode_t & tNode ) { return tNode.m_dShards.IsEmpty(); } ) )
	{
		// without replicas the data of a shard cannot be copied, so nothing moves
		int iReplicas = GetShardReplicaCount ( dLayout );
		if ( iReplicas==1 )
			return dNew;

		int iShards = GetShardCount ( dLayout );
		if ( iShards )
			return CreateShardLayout ( dAliveNodes, iShards, iReplicas );
	}

	for ( int iShard : dLostShards )
	{
		int iNode = FindLeastLoadedNodeWithout ( dNew, iShard );
		if ( iNode>=0 )
			dNew[iNode].m_dShards.Add ( iShard );
	}

	return dNew;
}


// without replicas the new nodes take over shards one by one from the most loaded nodes
static ShardLayout_t MoveShardsToNewNodes ( const ShardLayout_t & dLayout, const StrVec_t & dNewNodes )
{
	ShardLayout_t dNew = dLayout;
	int iMovesPerNode = Max ( 1, GetShardCount ( dLayout ) / ( dLayout.GetLength() + dNewNodes.GetLength() ) );
	for ( const auto & sNode : dNewNodes )
	{
		ShardNode_t tNewNode;
		tNewNode.m_sNode = sNode;
		for ( int i=0; i<iMovesPerNode; ++i )
		{
			int iSource = -1;
			int iMaxShards = 0;
			ARRAY_FOREACH ( j, dNew )
				if ( dNew[j].m_dShards.GetLength()>iMaxShards )
				{
					iSource = j;
					iMaxShards = dNew[j].m_dShards.GetLength();
				}

			if ( iSource<0 )
				break;

			tNewNode.m_dShards.Add ( dNew[iSource].m_dShards[0] );
			dNew[iSource].m_dShards.Remove ( 0 );
		}
		dNew.Add ( tNewNode );
	}

	return dNew;
}


void SaveShardLayout ( JsonEscapedBuilder & sOut, const ShardLayout_t & dLayout )
{
	auto _ = sOut.ArrayW();
	for ( const auto & tNode : dLayout )
	{
		auto tRow = sOut.ObjectW();
		sOut.NamedString ( "node", tNode.m_sNode );
		sOut.Named ( "shards" );
		auto tShards = sOut.ArrayW();
		for ( int iShard : tNode.m_dShards )
			sOut << iShard;
	}
}


ShardLayout_t LoadShardLayout ( const bson::NodeHandle_t & tLayout )
{
	ShardLayout_t dLayout;
	bson::Bson_c ( tLayout ).ForEach ( [&dLayout] ( const bson::NodeHandle_t & tRow )
	{
		ShardNode_t & tNode = dLayout.Add();
		bson::Bson_c tFields ( tRow );
		tNode.m_sNode = bson::String ( tFields.ChildByName ( "node" ) );
		bson::Bson_c ( tFields.ChildByName ( "shards" ) ).ForEach ( [&tNode] ( const bson::NodeHandle_t & tShard ) { tNode.m_dShards.Add ( (int)bson::Int ( tShard ) ); } );
	});

	return dLayout;
}

ShardLayout_t ExpandShardLayout ( const ShardLayout_t & dLayout, const StrVec_t & dNewNodes )
{
	if ( dNewNodes.IsEmpty() )
		return dLayout;

	int iReplicas = GetShardReplicaCount ( dLayout );
	if ( iReplicas==1 )
		return MoveShardsToNewNodes ( dLayout, dNewNodes );

	StrVec_t dNodes = GetLayoutNodes ( dLayout );
	dNodes.Append ( dNewNodes );
	return CreateShardLayout ( dNodes, GetShardCount ( dLayout ), iReplicas );
}
