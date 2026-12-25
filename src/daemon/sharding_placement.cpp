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

#include <cmath>

static constexpr int MD5_HEX_LENGTH = 32;

void SortNodes ( StrVec_t & dNodes )
{
	dNodes.Sort ( Lesser ( [] ( const CSphString & a, const CSphString & b ) { return strcmp ( a.cstr(), b.cstr() )<0; } ) );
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


static DWORD RotateLeft ( DWORD uValue, int iBits )
{
	return ( uValue<<iBits ) | ( uValue>>( 32-iBits ) );
}


// RFC 1321; the names of shard clusters are MD5 of their nodes
static CSphString MD5Hex ( const CSphString & sText )
{
	static const int dShifts[16] = { 7, 12, 17, 22, 5, 9, 14, 20, 4, 11, 16, 23, 6, 10, 15, 21 };
	DWORD dState[4] = { 0x67452301, 0xefcdab89, 0x98badcfe, 0x10325476 };

	int iLen = sText.Length();
	CSphVector<BYTE> dData;
	dData.Append ( (const BYTE *)sText.cstr(), iLen );
	dData.Add ( 0x80 );
	while ( dData.GetLength()%64!=56 )
		dData.Add ( 0 );
	for ( int i=0; i<8; ++i )
		dData.Add ( (BYTE)( ( (uint64_t)iLen*8 )>>( i*8 ) ) );

	for ( int iBlock=0; iBlock<dData.GetLength(); iBlock+=64 )
	{
		DWORD a = dState[0], b = dState[1], c = dState[2], d = dState[3];
		for ( int i=0; i<64; ++i )
		{
			int iRound = i/16;
			DWORD uMix = iRound==0 ? ( b&c ) | ( ~b&d ) : iRound==1 ? ( d&b ) | ( ~d&c ) : iRound==2 ? b^c^d : c^( b|~d );
			int iWord = iRound==0 ? i : iRound==1 ? ( 5*i+1 )%16 : iRound==2 ? ( 3*i+5 )%16 : ( 7*i )%16;
			const BYTE * pWord = dData.Begin() + iBlock + iWord*4;
			DWORD uWord = pWord[0] | ( pWord[1]<<8 ) | ( pWord[2]<<16 ) | ( (DWORD)pWord[3]<<24 );
			DWORD uConst = (DWORD)( fabs ( sin ( i+1.0 ) ) * 4294967296.0 );
			DWORD uNext = b + RotateLeft ( a+uMix+uConst+uWord, dShifts[iRound*4 + i%4] );
			a = d;
			d = c;
			c = b;
			b = uNext;
		}
		dState[0] += a;
		dState[1] += b;
		dState[2] += c;
		dState[3] += d;
	}

	StringBuilder_c sHex;
	for ( DWORD uState : dState )
		for ( int i=0; i<4; ++i )
			sHex.Appendf ( "%02x", ( uState>>( i*8 ) ) & 0xff );

	return (CSphString)sHex;
}


// as Buddy names them: a name which starts with a digit is not a valid name of a cluster
CSphString ShardClusterName ( const StrVec_t & dSortedNodes )
{
	StringBuilder_c sNodes ( "," );
	for ( const auto & sNode : dSortedNodes )
		sNodes << sNode;

	CSphString sName = MD5Hex ( (CSphString)sNodes );
	char * szName = const_cast<char *> ( sName.cstr() );
	if ( szName[0]>='0' && szName[0]<='9' )
		szName[0] = char ( 'a' + ( szName[0]-'0' )%6 );

	return sName;
}


// Buddy moved a shard without replicas through a cluster of two nodes made for the move; an interrupted move leaves it behind
static bool IsBuddyMoveCluster ( const CSphString & sCluster )
{
	return sCluster.Begins ( "temp_move_" );
}


bool IsShardClusterName ( const CSphString & sCluster )
{
	if ( IsBuddyMoveCluster ( sCluster ) )
		return true;

	if ( sCluster.Length()!=MD5_HEX_LENGTH || sCluster.cstr()[0]<'a' || sCluster.cstr()[0]>'f' )
		return false;

	return VecTraits_T<const char> ( sCluster.cstr(), MD5_HEX_LENGTH ).all_of ( [] ( char c ) { return ( c>='0' && c<='9' ) || ( c>='a' && c<='f' ); } );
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


bool IsCopyOfTable ( int64_t iStamp, int64_t iFirstVersion, int64_t iVersion )
{
	// a copy may be stamped for a change which this node has not applied yet, but never this far ahead. The bound tells
	// apart a table which was made by a node with a clock behind that of the node which made the earlier one
	static constexpr int64_t VERSIONS_AHEAD = 100;
	return iStamp>=iFirstVersion && iStamp<=iVersion+VERSIONS_AHEAD;
}


static bool IsGivenUpStamp ( int64_t iStamp, int64_t iVersion )
{
	return iStamp>iVersion && ( iStamp-iVersion ) % LAYOUT_VERSION_STEP;
}


int64_t StampOfGivenUpCopy ( int64_t iStamp, int64_t iVersion )
{
	// a copy which may lack writes already must not pass for the latest one
	return iStamp<iVersion || IsGivenUpStamp ( iStamp, iVersion ) ? iStamp : iStamp+1;
}


int64_t StampOfTakenBackCopy ( int64_t iStamp, int64_t iVersion )
{
	return IsGivenUpStamp ( iStamp, iVersion ) ? iStamp-1 : iStamp;
}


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
	for ( const auto & tNode : dLayout )
		for ( int iShard : tNode.m_dShards )
			iReplicas = Max ( iReplicas, (int)dLayout.count_of ( [iShard] ( const ShardNode_t & tOther ) { return tOther.m_dShards.Contains ( iShard ); } ) );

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


void SetShardHolders ( ShardLayout_t & dLayout, int iShard, const StrVec_t & dNodes )
{
	for ( auto & tNode : dLayout )
		tNode.m_dShards.RemoveValue ( iShard );

	for ( const auto & sNode : dNodes )
	{
		int iNode = dLayout.GetFirst ( [&sNode] ( const ShardNode_t & tNode ) { return tNode.m_sNode==sNode; } );
		if ( iNode<0 )
		{
			iNode = dLayout.GetLength();
			dLayout.Add().m_sNode = sNode;
		}
		dLayout[iNode].m_dShards.Add ( iShard );
		dLayout[iNode].m_dShards.Sort();
	}
}


ShardPlan_e PlanShardLayout ( const ShardLayout_t & dLayout, const StrVec_t & dAlive, ShardLayout_t & dWanted )
{
	StrVec_t dNodes = GetLayoutNodes ( dLayout );
	bool bLost = dNodes.any_of ( [&dAlive] ( const CSphString & sNode ) { return !dAlive.Contains ( sNode ); } );
	StrVec_t dNew;
	for ( const auto & sNode : dAlive )
		if ( !dNodes.Contains ( sNode ) )
			dNew.Add ( sNode );

	int iReplicas = GetShardReplicaCount ( dLayout );
	if ( bLost )
	{
		if ( iReplicas==1 )
			return ShardPlan_e::RF1_LOST;
		if ( dAlive.GetLength()<iReplicas )
			return ShardPlan_e::TOO_FEW;

		dWanted = FailoverShardLayout ( dLayout, dAlive );
	} else if ( !dNew.IsEmpty() )
		dWanted = ExpandShardLayout ( dLayout, dNew );
	else
		return ShardPlan_e::SAME;

	CSphVector<StrVec_t> dBefore = GetShardHolders ( dLayout );
	ARRAY_FOREACH ( iShard, dBefore )
	{
		StrVec_t dLiving;
		for ( const auto & sNode : dBefore[iShard] )
			if ( dAlive.Contains ( sNode ) )
				dLiving.Add ( sNode );

		// a shard with no living copy has nothing to be copied from, so it stays where it is
		if ( dLiving.IsEmpty() )
		{
			SetShardHolders ( dWanted, iShard, dBefore[iShard] );
			continue;
		}

		StrVec_t dAfter;
		for ( const auto & tNode : dWanted )
			if ( tNode.m_dShards.Contains ( iShard ) && dAlive.Contains ( tNode.m_sNode ) )
				dAfter.Add ( tNode.m_sNode );

		// a failover adds one replica for a lost shard, however many it lost
		while ( bLost && dAfter.GetLength()<iReplicas )
		{
			int iNode = -1;
			ARRAY_FOREACH ( i, dWanted )
				if ( dAlive.Contains ( dWanted[i].m_sNode ) && !dAfter.Contains ( dWanted[i].m_sNode ) && ( iNode<0 || dWanted[i].m_dShards.GetLength()<dWanted[iNode].m_dShards.GetLength() ) )
					iNode = i;

			if ( iNode<0 )
				break;

			dAfter.Add ( dWanted[iNode].m_sNode );
		}

		SetShardHolders ( dWanted, iShard, dAfter );
	}

	CSphVector<StrVec_t> dAfterAll = GetShardHolders ( dWanted );
	bool bSame = SameNodes ( dNodes, GetLayoutNodes ( dWanted ) ) && dAfterAll.GetLength()==dBefore.GetLength();
	for ( int i=0; bSame && i<dBefore.GetLength(); ++i )
		bSame = SameNodes ( dBefore[i], dAfterAll[i] );

	return bSame ? ShardPlan_e::SAME : ShardPlan_e::CHANGE;
}


static const ShardNodeState_t * FindNodeState ( const CSphVector<ShardNodeState_t> & dNodes, const CSphString & sNode )
{
	for ( const auto & tNode : dNodes )
		if ( tNode.m_sNode==sNode )
			return &tNode;

	return nullptr;
}


static const ShardClusterState_t * FindClusterState ( const CSphVector<ShardNodeState_t> & dNodes, const CSphString & sNode, const CSphString & sCluster )
{
	const ShardNodeState_t * pNode = FindNodeState ( dNodes, sNode );
	if ( pNode )
		for ( const auto & tCluster : pNode->m_dClusters )
			if ( tCluster.m_sName==sCluster )
				return &tCluster;

	return nullptr;
}


static const ShardCopy_t * FindCopy ( const CSphVector<ShardNodeState_t> & dNodes, const CSphString & sNode, int iShard )
{
	const ShardNodeState_t * pNode = FindNodeState ( dNodes, sNode );
	if ( pNode )
		for ( const auto & tCopy : pNode->m_dCopies )
			if ( tCopy.m_iShard==iShard )
				return &tCopy;

	return nullptr;
}


static bool IsSyncedIn ( const CSphVector<ShardNodeState_t> & dNodes, const CSphString & sNode, const CSphString & sCluster )
{
	const ShardClusterState_t * pCluster = FindClusterState ( dNodes, sNode, sCluster );
	return pCluster && pCluster->m_bSynced;
}


CSphString FindLackingAhead ( const StrVec_t & dMembers, const CSphVector<ShardNodeState_t> & dNodes, const CSphString & sCluster )
{
	int64_t iComplete = -1;
	for ( const auto & sNode : dMembers )
	{
		const ShardClusterState_t * pCluster = FindClusterState ( dNodes, sNode, sCluster );
		if ( pCluster && !pCluster->m_bStale && !pCluster->m_bLacksRows )
			iComplete = Max ( iComplete, pCluster->m_iSeqNo );
	}

	for ( const auto & sNode : dMembers )
	{
		const ShardClusterState_t * pCluster = FindClusterState ( dNodes, sNode, sCluster );
		if ( pCluster && !pCluster->m_bStale && pCluster->m_bLacksRows && ( pCluster->m_iSeqNo<0 || pCluster->m_iSeqNo>iComplete ) )
			return sNode;
	}

	return CSphString();
}


// a state from which the cluster may be restarted
static bool IsBootstrapCandidate ( const ShardClusterState_t * pCluster )
{
	return pCluster && !pCluster->m_bStale && !pCluster->m_bNoState && !pCluster->m_bLacksRows;
}


CSphString PickShardClusterBootstrap ( const StrVec_t & dMembers, const CSphVector<ShardNodeState_t> & dNodes, const CSphString & sCluster )
{
	if ( !FindLackingAhead ( dMembers, dNodes, sCluster ).IsEmpty() )
		return CSphString();

	// the numbers of two histories say nothing about which has all writes, and neither does who left or vanished last
	Wsrep::UUID_t tHistory {};
	for ( const auto & sNode : dMembers )
	{
		const ShardClusterState_t * pCluster = FindClusterState ( dNodes, sNode, sCluster );
		if ( !IsBootstrapCandidate ( pCluster ) || pCluster->m_tUuid==Wsrep::UUID_t {} )
			continue;
		if ( tHistory!=Wsrep::UUID_t {} && tHistory!=pCluster->m_tUuid )
			return CSphString();
		tHistory = pCluster->m_tUuid;
	}

	// nobody can have written after the node which left last. When two claim it, one is wrong, and the writes are compared
	StrVec_t dLast;
	for ( const auto & sNode : dMembers )
	{
		const ShardClusterState_t * pCluster = FindClusterState ( dNodes, sNode, sCluster );
		if ( IsBootstrapCandidate ( pCluster ) && pCluster->m_bLastToLeave )
			dLast.Add ( sNode );
	}
	if ( dLast.GetLength()==1 )
		return dLast[0];

	// The members which vanished from the last primary view of this node could not form a majority without it, so they
	// cannot have written anything which it does not have
	for ( const auto & sNode : dMembers )
	{
		const ShardClusterState_t * pCluster = FindClusterState ( dNodes, sNode, sCluster );
		if ( !IsBootstrapCandidate ( pCluster ) || pCluster->m_dPrimaryView.IsEmpty() )
			continue;

		int iVanished = pCluster->m_dPrimaryView.count_of ( [pCluster] ( const CSphString & sMember ) { return !pCluster->m_dView.Contains ( sMember ); } );
		if ( 2*iVanished<=pCluster->m_dPrimaryView.GetLength() )
			return sNode;
	}

	// otherwise only the one with the most writes, once all of them are there to be compared
	CSphString sBest;
	int64_t iBest = -1;
	for ( const auto & sNode : dMembers )
	{
		if ( !FindNodeState ( dNodes, sNode ) )
			return CSphString();

		const ShardClusterState_t * pCluster = FindClusterState ( dNodes, sNode, sCluster );
		if ( !IsBootstrapCandidate ( pCluster ) )
			continue;
		if ( pCluster->m_iSeqNo<0 )
			return CSphString();

		if ( pCluster->m_iSeqNo>iBest )
		{
			iBest = pCluster->m_iSeqNo;
			sBest = sNode;
		}
	}

	return sBest;
}


// whether the node has the copy of a shard of this set of nodes where it belongs
static bool IsCopyPlaced ( const ShardWanted_t & tWanted, const CSphVector<ShardNodeState_t> & dNodes, int iShard, const CSphString & sNode )
{
	const ShardCopy_t * pCopy = FindCopy ( dNodes, sNode, iShard );
	if ( !pCopy )
		return false;
	if ( tWanted.m_dNodes.GetLength()==1 )
		return pCopy->m_sCluster.IsEmpty();

	CSphString sCluster = ShardClusterName ( tWanted.m_dNodes );
	return pCopy->m_sCluster==sCluster && IsSyncedIn ( dNodes, sNode, sCluster );
}


bool IsShardPlaced ( const ShardWanted_t & tWanted, const CSphVector<ShardNodeState_t> & dNodes, int iShard, const StrVec_t & dOn )
{
	return !dOn.IsEmpty() && dOn.all_of ( [&] ( const CSphString & sNode ) { return IsCopyPlaced ( tWanted, dNodes, iShard, sNode ); } );
}


// a node which gets all writes of a shard cluster which its copy is in
static CSphString FindSyncedCopy ( const StrVec_t & dMembers, const CSphVector<ShardNodeState_t> & dNodes, int iShard )
{
	for ( const auto & sNode : dMembers )
	{
		const ShardCopy_t * pCopy = FindCopy ( dNodes, sNode, iShard );
		if ( pCopy && !pCopy->m_sCluster.IsEmpty() && IsSyncedIn ( dNodes, sNode, pCopy->m_sCluster ) )
			return sNode;
	}

	return CSphString();
}


// the node whose copy has all rows, or empty when nobody can tell
static CSphString PickShardSource ( const ShardWanted_t & tWanted, const CSphVector<ShardNodeState_t> & dNodes, int iShard )
{
	if ( !tWanted.m_sSource.IsEmpty() )
		return FindCopy ( dNodes, tWanted.m_sSource, iShard ) ? tWanted.m_sSource : CSphString();

	CSphString sSynced = FindSyncedCopy ( tWanted.m_dNodes, dNodes, iShard );
	if ( !sSynced.IsEmpty() )
		return sSynced;

	// copies which are in no cluster: they are compared only when all of them are there
	CSphString sSource;
	int64_t iVersion = -1;
	for ( const auto & sNode : tWanted.m_dNodes )
	{
		if ( !FindNodeState ( dNodes, sNode ) )
			return CSphString();

		const ShardCopy_t * pCopy = FindCopy ( dNodes, sNode, iShard );
		if ( pCopy && pCopy->m_iVersion>iVersion )
		{
			sSource = sNode;
			iVersion = pCopy->m_iVersion;
		}
	}

	return sSource;
}


static void AddNodes ( StrVec_t & dNodes, const StrVec_t & dMore, const StrVec_t & dOnly, int iLimit )
{
	for ( const auto & sNode : dMore )
		if ( dNodes.GetLength()<iLimit && !dNodes.Contains ( sNode ) && dOnly.Contains ( sNode ) )
			dNodes.Add ( sNode );
}


void PlanTakeOver ( const CSphVector<StrVec_t> & dRouted, const CSphVector<StrVec_t> & dListed, const CSphVector<ShardNodeState_t> & dNodes, ShardLayout_t & dLayout, StrVec_t & dSources )
{
	// never fewer replicas than the rows of Buddy name: nothing is routed when it was cut between the DROP and the CREATE
	// of the table, and a table which was made from its queue routes to the complete copies only
	int iReplicas = 1;
	for ( const auto & dShard : dRouted )
		iReplicas = Max ( iReplicas, dShard.GetLength() );
	for ( const auto & dShard : dListed )
		iReplicas = Max ( iReplicas, dShard.GetLength() );

	StrVec_t dAll;
	for ( const auto & tNode : dNodes )
		dAll.Add ( tNode.m_sNode );

	dLayout.Reset();
	dSources.Reset();
	dSources.Resize ( dListed.GetLength() );
	ARRAY_FOREACH ( iShard, dListed )
	{
		StrVec_t dCopies, dSynced;
		for ( const auto & sNode : dAll )
		{
			const ShardCopy_t * pCopy = FindCopy ( dNodes, sNode, iShard );
			if ( !pCopy )
				continue;

			dCopies.Add ( sNode );
			if ( !pCopy->m_sCluster.IsEmpty() && IsSyncedIn ( dNodes, sNode, pCopy->m_sCluster ) )
				dSynced.Add ( sNode );
		}

		// the copy which statements go to has every write, unless it is behind its cluster or gone
		StrVec_t dCurrent;
		AddNodes ( dCurrent, dRouted[iShard], dSynced, dSynced.GetLength() );
		// Buddy keeps every replica of a shard in a cluster. A copy outside one may be left over: a node which joins a cluster
		// without the table keeps its old copy that way
		if ( dCurrent.IsEmpty() && dListed[iShard].GetLength()>1 )
			dCurrent = dSynced;
		if ( dCurrent.IsEmpty() )
			AddNodes ( dCurrent, dRouted[iShard], dCopies, dCopies.GetLength() );
		if ( dCurrent.IsEmpty() )
			dCurrent = dSynced;
		if ( dCurrent.IsEmpty() )
			AddNodes ( dCurrent, dListed[iShard], dCopies, dCopies.GetLength() );
		if ( dCurrent.IsEmpty() )
			dCurrent = dCopies;

		StrVec_t dHolders;
		AddNodes ( dHolders, dRouted[iShard], dCurrent, iReplicas );
		AddNodes ( dHolders, dCurrent, dCurrent, iReplicas );
		AddNodes ( dHolders, dRouted[iShard], dAll, iReplicas );
		AddNodes ( dHolders, dListed[iShard], dAll, iReplicas );
		if ( !dHolders.IsEmpty() && dCurrent.Contains ( dHolders[0] ) )
			dSources[iShard] = dHolders[0];

		SortNodes ( dHolders );
		SetShardHolders ( dLayout, iShard, dHolders );
		if ( !dSources[iShard].IsEmpty() && IsShardPlaced ( { dHolders }, dNodes, iShard, dHolders ) )
			dSources[iShard] = CSphString();
	}
}


CSphVector<ShardWanted_t> GetWantedShards ( const ShardLayouts_t & tLayouts, const CSphVector<int64_t> & dVersions, int64_t iLayoutVersion )
{
	const ShardTarget_t & tTarget = tLayouts.m_tTarget;
	bool bChange = tTarget.m_iChangeId!=0;
	CSphVector<StrVec_t> dHolders = GetShardHolders ( bChange ? tTarget.m_dLayout : tLayouts.m_dCurrent );

	CSphVector<ShardWanted_t> dWanted;
	dWanted.Resize ( dHolders.GetLength() );
	ARRAY_FOREACH ( iShard, dWanted )
	{
		ShardWanted_t & tWanted = dWanted[iShard];
		tWanted.m_dNodes = dHolders[iShard];
		tWanted.m_iVersion = bChange ? iLayoutVersion+LAYOUT_VERSION_STEP : ( iShard<dVersions.GetLength() ? dVersions[iShard] : iLayoutVersion );
		if ( bChange && iShard<tTarget.m_dSources.GetLength() && !tTarget.m_dSources[iShard].IsEmpty() )
		{
			tWanted.m_sSource = tTarget.m_dSources[iShard];
			if ( !tWanted.m_dNodes.Contains ( tWanted.m_sSource ) )
			{
				tWanted.m_dNodes.Add ( tWanted.m_sSource );
				SortNodes ( tWanted.m_dNodes );
			}
		}
	}

	return dWanted;
}


StrVec_t GetUsedShardClusters ( const ShardLayouts_t & tLayouts )
{
	CSphVector<StrVec_t> dSets = GetShardHolders ( tLayouts.m_dCurrent );
	for ( const auto & tWanted : GetWantedShards ( tLayouts, {}, 0 ) )
		dSets.Add ( tWanted.m_dNodes );

	StrVec_t dClusters;
	for ( const auto & dNodes : dSets )
		if ( dNodes.GetLength()>1 )
			dClusters.Add ( ShardClusterName ( dNodes ) );

	return dClusters;
}


bool PickShardSources ( const ShardLayouts_t & tLayouts, const CSphVector<ShardNodeState_t> & dNodes, ShardLayout_t & dTarget, StrVec_t & dSources )
{
	StrVec_t dAsked;
	for ( const auto & tNode : dNodes )
		dAsked.Add ( tNode.m_sNode );

	CSphVector<StrVec_t> dBefore = GetShardHolders ( tLayouts.m_dCurrent );
	CSphVector<StrVec_t> dAfter = GetShardHolders ( dTarget );
	dSources.Reset();
	dSources.Resize ( dBefore.GetLength() );
	ARRAY_FOREACH ( iShard, dBefore )
	{
		CSphString sOld = iShard<tLayouts.m_tTarget.m_dSources.GetLength() ? tLayouts.m_tTarget.m_dSources[iShard] : CSphString();
		if ( sOld.IsEmpty() && SameNodes ( dBefore[iShard], dAfter[iShard] ) )
			continue;

		CSphString sSource;
		if ( sOld.IsEmpty() )
		{
			// a replica which stays is the source which changes the target the least
			StrVec_t dStay;
			for ( const auto & sNode : dBefore[iShard] )
				if ( dAfter[iShard].Contains ( sNode ) )
					dStay.Add ( sNode );

			sSource = FindSyncedCopy ( dStay, dNodes, iShard );
			if ( sSource.IsEmpty() )
				sSource = PickShardSource ( { dBefore[iShard] }, dNodes, iShard );
		} else
			// the change in progress may have left copies behind which have not all rows
			sSource = FindCopy ( dNodes, sOld, iShard ) ? sOld : FindSyncedCopy ( dAsked, dNodes, iShard );

		if ( sSource.IsEmpty() )
			return false;

		dSources[iShard] = sSource;
		// the replicas are copied from one of them
		if ( dAfter[iShard].GetLength()>1 && !dAfter[iShard].Contains ( sSource ) )
		{
			// it takes the place of a replica which was there before, so that a new node still gets one
			int iReplaced = dAfter[iShard].GetFirst ( [&] ( const CSphString & sNode ) { return dBefore[iShard].Contains ( sNode ); } );
			dAfter[iShard][iReplaced<0 ? dAfter[iShard].GetLength()-1 : iReplaced] = sSource;
			SortNodes ( dAfter[iShard] );
			SetShardHolders ( dTarget, iShard, dAfter[iShard] );
		}
	}

	return true;
}


static void AddShardAction ( CSphVector<ShardAction_t> & dActions, ShardAction_e eKind, const CSphString & sNode, const CSphString & sCluster, int iShard=-1, const CSphString & sDonor=CSphString(), int64_t iVersion=0, bool bUnused=false )
{
	if ( dActions.any_of ( [&] ( const ShardAction_t & tAction ) { return tAction.m_eKind==eKind && tAction.m_sNode==sNode && tAction.m_sCluster==sCluster && tAction.m_iShard==iShard; } ) )
		return;

	ShardAction_t & tAction = dActions.Add();
	tAction.m_eKind = eKind;
	tAction.m_sNode = sNode;
	tAction.m_sCluster = sCluster;
	tAction.m_iShard = iShard;
	tAction.m_sDonor = sDonor;
	tAction.m_iVersion = iVersion;
	tAction.m_bUnused = bUnused;
}


// a cluster which runs on one member is joined by the others, one which runs nowhere is started from the member which
// has every write, when it is known which one that is
static void PlanClusterRestart ( const CSphString & sCluster, const StrVec_t & dMembers, const CSphVector<ShardNodeState_t> & dNodes, CSphVector<ShardAction_t> & dActions, StrVec_t & dBlocked )
{
	CSphString sSynced;
	bool bStarting = false;
	for ( const auto & sNode : dMembers )
	{
		const ShardClusterState_t * pCluster = FindClusterState ( dNodes, sNode, sCluster );
		if ( pCluster && pCluster->m_bSynced && sSynced.IsEmpty() )
			sSynced = sNode;
		bStarting |= pCluster && pCluster->m_bStarting && !pCluster->m_bStuck;
	}

	// the cluster runs: a member which did not start it again, or has left it, joins it. So does one which is stuck without
	// a primary view: Galera does not dial a node which it saw leave again, and a join asks the members where they listen
	if ( !sSynced.IsEmpty() )
	{
		for ( const auto & sNode : dMembers )
		{
			if ( !FindNodeState ( dNodes, sNode ) )
				continue;

			const ShardClusterState_t * pCluster = FindClusterState ( dNodes, sNode, sCluster );
			if ( !pCluster )
				AddShardAction ( dActions, ShardAction_e::JOIN, sNode, sCluster, -1, sSynced );
			// A member which is stuck joining gets LEAVE and then JOIN, and only that helps: the replication port of a node is
			// new at each start, and a join knows the ports which it got when it began. Members which restarted while none was in
			// a primary view hold old ports of each other, and dial them for as long as they run
			else if ( !pCluster->m_bSynced && ( !pCluster->m_bStarting || pCluster->m_bStuck ) )
				AddShardAction ( dActions, ShardAction_e::LEAVE, sNode, sCluster );
		}
		return;
	}

	CSphString sNode = PickShardClusterBootstrap ( dMembers, dNodes, sCluster );
	if ( !sNode.IsEmpty() )
		AddShardAction ( dActions, ShardAction_e::BOOTSTRAP, sNode, sCluster );
	else if ( !bStarting && !dBlocked.Contains ( sCluster ) )
		dBlocked.Add ( sCluster );
}


CSphVector<ShardAction_t> PlanClusterRestarts ( const ShardLayout_t & dLayout, const CSphVector<ShardNodeState_t> & dNodes, StrVec_t & dBlocked )
{
	CSphVector<ShardAction_t> dActions;
	CSphVector<StrVec_t> dHolders = GetShardHolders ( dLayout );
	ARRAY_FOREACH ( iShard, dHolders )
	{
		const StrVec_t & dMembers = dHolders[iShard];
		if ( dMembers.GetLength()<2 )
			continue;

		CSphString sCluster = ShardClusterName ( dMembers );
		bool bCarries = dMembers.any_of ( [&] ( const CSphString & sNode )
		{
			const ShardCopy_t * pCopy = FindCopy ( dNodes, sNode, iShard );
			return pCopy && pCopy->m_sCluster==sCluster;
		});
		if ( bCarries )
			PlanClusterRestart ( sCluster, dMembers, dNodes, dActions, dBlocked );
	}

	return dActions;
}


// shard by shard, one which a routing does not name differs
bool IsSameRouting ( const CSphVector<StrVec_t> & dFirst, const CSphVector<StrVec_t> & dSecond )
{
	const StrVec_t dNone;
	for ( int i=0; i<Max ( dFirst.GetLength(), dSecond.GetLength() ); ++i )
		if ( !SameNodes ( i<dFirst.GetLength() ? dFirst[i] : dNone, i<dSecond.GetLength() ? dSecond[i] : dNone ) )
			return false;

	return true;
}


// every node which the routing names has its copy, and none of them was still receiving it
static bool IsRoutingComplete ( const CSphVector<StrVec_t> & dRouting, const CSphVector<StrVec_t> & dListed, const CSphVector<ShardNodeState_t> & dNodes )
{
	ARRAY_FOREACH ( iShard, dRouting )
	{
		// Buddy moves a shard without replicas by making an empty table on the new node first, and drops the old one once
		// the rows are there
		if ( iShard<dListed.GetLength() && dListed[iShard].GetLength()==1 && !dRouting[iShard].Contains ( dListed[iShard][0] )
			&& FindCopy ( dNodes, dListed[iShard][0], iShard ) )
			return false;

		if ( !dRouting[iShard].all_of ( [&dNodes, iShard] ( const CSphString & sNode )
		{
			const ShardCopy_t * pCopy = FindCopy ( dNodes, sNode, iShard );
			if ( !pCopy )
				return false;

			const ShardClusterState_t * pCluster = pCopy->m_sCluster.IsEmpty() ? nullptr : FindClusterState ( dNodes, sNode, pCopy->m_sCluster );
			return !pCluster || ( !pCluster->m_bNoState && !pCluster->m_bLacksRows );
		}))
			return false;
	}

	return true;
}


bool PickCurrentRouting ( const CSphVector<ShardNodeState_t> & dNodes, const CSphVector<StrVec_t> & dListed, const CSphVector<StrVec_t> & dPending, CSphVector<StrVec_t> & dRouting )
{
	struct Candidate_t
	{
		const CSphVector<StrVec_t> *	m_pRouting;
		int								m_iNodes;
	};

	CSphVector<Candidate_t> dCandidates;
	for ( const auto & tNode : dNodes )
	{
		if ( tNode.m_dRouted.IsEmpty() )
			continue;

		int iSame = dCandidates.GetFirst ( [&tNode] ( const Candidate_t & tCandidate ) { return IsSameRouting ( *tCandidate.m_pRouting, tNode.m_dRouted ); } );
		if ( iSame<0 )
			dCandidates.Add ( { &tNode.m_dRouted, 1 } );
		else
			++dCandidates[iSame].m_iNodes;
	}

	dRouting.Reset();
	const Candidate_t * pPicked = nullptr;

	// A node without the table: Buddy was cut between the DROP and the CREATE of a rebalance, and the nodes which have it
	// may all be behind. The pending layout counts then, though no node routes to it
	if ( dNodes.any_of ( [] ( const ShardNodeState_t & tNode ) { return tNode.m_dRouted.IsEmpty(); } ) )
	{
		if ( !dPending.IsEmpty() && IsRoutingComplete ( dPending, dListed, dNodes ) )
		{
			dRouting = dPending;
			return true;
		}
		// the rows, then
		if ( dCandidates.IsEmpty() )
			return true;

		for ( const auto & tCandidate : dCandidates )
			if ( !pPicked && IsSameRouting ( *tCandidate.m_pRouting, dListed ) && IsRoutingComplete ( *tCandidate.m_pRouting, dListed, dNodes ) )
				pPicked = &tCandidate;

		if ( pPicked )
			dRouting = *pPicked->m_pRouting;
		return !!pPicked;
	}

	if ( dCandidates.GetLength()==1 )
		pPicked = &dCandidates[0];

	// Buddy makes the tables again first and writes its rows last: what agrees with the pending layout is the newer one,
	// as long as every copy which it names is there
	for ( const auto & tCandidate : dCandidates )
		if ( !pPicked && IsSameRouting ( *tCandidate.m_pRouting, dPending ) && IsRoutingComplete ( *tCandidate.m_pRouting, dListed, dNodes ) )
			pPicked = &tCandidate;

	for ( const auto & tCandidate : dCandidates )
		if ( !pPicked && IsSameRouting ( *tCandidate.m_pRouting, dListed ) )
			pPicked = &tCandidate;

	// neither: the complete one which more nodes have than any other
	if ( !pPicked )
	{
		int iMost = 0;
		for ( const auto & tCandidate : dCandidates )
		{
			if ( tCandidate.m_iNodes<iMost || !IsRoutingComplete ( *tCandidate.m_pRouting, dListed, dNodes ) )
				continue;

			pPicked = tCandidate.m_iNodes>iMost ? &tCandidate : nullptr;
			iMost = tCandidate.m_iNodes;
		}
	}

	if ( !pPicked )
		return false;

	dRouting = *pPicked->m_pRouting;
	return true;
}


// A copy whose table was taken out of its cluster while its node was away: the member from which the cluster would be
// started has the cluster, but no copy of the shard in it. The copy falls out of the cluster only once its node joins,
// and from then on nothing tells it from a current one
static bool IsTakenOut ( const CSphVector<ShardNodeState_t> & dNodes, const CSphString & sNode, const ShardCopy_t & tCopy )
{
	if ( tCopy.m_sCluster.IsEmpty() || IsSyncedIn ( dNodes, sNode, tCopy.m_sCluster ) )
		return false;

	StrVec_t dMembers;
	CSphString sFrom;
	for ( const auto & tNode : dNodes )
		if ( const ShardClusterState_t * pCluster = FindClusterState ( dNodes, tNode.m_sNode, tCopy.m_sCluster ) )
		{
			dMembers.Add ( tNode.m_sNode );
			if ( pCluster->m_bSynced )
				sFrom = tNode.m_sNode;
		}

	if ( sFrom.IsEmpty() )
	{
		// with a member unknown nothing is started
		SortNodes ( dMembers );
		if ( ShardClusterName ( dMembers )!=tCopy.m_sCluster )
			return false;
		sFrom = PickShardClusterBootstrap ( dMembers, dNodes, tCopy.m_sCluster );
	}

	if ( sFrom.IsEmpty() || sFrom==sNode )
		return false;

	const ShardCopy_t * pThere = FindCopy ( dNodes, sFrom, tCopy.m_iShard );
	return !pThere || pThere->m_sCluster!=tCopy.m_sCluster;
}


void AddPendingTables ( StrVec_t & dTables, const StrVec_t & dStateKeys, const StrVec_t & dElsewhere )
{
	for ( const auto & sKey : dStateKeys )
		if ( sKey.Begins ( BUDDY_PENDING_KEY ) )
		{
			const CSphString sTable ( sKey.cstr() + strlen ( BUDDY_PENDING_KEY ) );
			if ( !dTables.Contains ( sTable ) && !dElsewhere.Contains ( sTable ) )
				dTables.Add ( sTable );
		}
}


void ListByPending ( CSphVector<StrVec_t> & dListed, const CSphVector<StrVec_t> & dPending )
{
	if ( dListed.GetLength()<dPending.GetLength() )
		dListed.Resize ( dPending.GetLength() );

	ARRAY_FOREACH ( iShard, dPending )
		if ( dListed[iShard].IsEmpty() )
			dListed[iShard] = dPending[iShard];
}


CSphVector<ShardNodeState_t> DropTakenOutCopies ( const CSphVector<ShardNodeState_t> & dNodes )
{
	CSphVector<ShardNodeState_t> dLeft = dNodes;
	for ( auto & tNode : dLeft )
		ARRAY_FOREACH ( i, tNode.m_dCopies )
		{
			const ShardCopy_t & tCopy = tNode.m_dCopies[i];
			if ( !IsTakenOut ( dNodes, tNode.m_sNode, tCopy ) )
				continue;

			// the last copy of a shard is kept, however old
			if ( dNodes.any_of ( [&dNodes, &tNode, &tCopy] ( const ShardNodeState_t & tOther )
				{
					const ShardCopy_t * pOther = tOther.m_sNode==tNode.m_sNode ? nullptr : FindCopy ( dNodes, tOther.m_sNode, tCopy.m_iShard );
					return pOther && !IsTakenOut ( dNodes, tOther.m_sNode, *pOther );
				}))
				tNode.m_dCopies.Remove ( i-- );
		}

	return dLeft;
}


CSphVector<ShardNodeState_t> DropLeftoverCopies ( const CSphVector<ShardNodeState_t> & dNodes, const CSphVector<StrVec_t> & dRouting, const CSphVector<StrVec_t> & dListed )
{
	CSphVector<ShardNodeState_t> dLeft = dNodes;
	for ( auto & tNode : dLeft )
		ARRAY_FOREACH ( i, tNode.m_dCopies )
		{
			const int iShard = tNode.m_dCopies[i].m_iShard;
			const CSphVector<StrVec_t> & dBy = iShard<dRouting.GetLength() && !dRouting[iShard].IsEmpty() ? dRouting : dListed;
			if ( iShard>=dBy.GetLength() || dBy[iShard].Contains ( tNode.m_sNode ) )
				continue;

			if ( dBy[iShard].any_of ( [&dNodes, iShard] ( const CSphString & sNode ) { return !!FindCopy ( dNodes, sNode, iShard ); } ) )
				tNode.m_dCopies.Remove ( i-- );
		}

	return dLeft;
}


int PickQueuedCreate ( const CSphVector<QueuedChange_t> & dChanges, const CSphString & sNode )
{
	const QueuedChange_t * pNewest = nullptr;
	for ( const auto & tChange : dChanges )
		if ( !pNewest || tChange.m_iCreated>pNewest->m_iCreated || ( tChange.m_iCreated==pNewest->m_iCreated && tChange.m_iId>pNewest->m_iId ) )
			pNewest = &tChange;

	if ( !pNewest || !dChanges.any_of ( [pNewest] ( const QueuedChange_t & tChange ) { return !tChange.m_bCreate && tChange.m_sGroup==pNewest->m_sGroup; } ) )
		return -1;

	return dChanges.GetFirst ( [pNewest, &sNode] ( const QueuedChange_t & tChange )
		{ return tChange.m_bCreate && !tChange.m_bDone && tChange.m_sNode==sNode && tChange.m_sGroup==pNewest->m_sGroup; } );
}


CSphVector<WaitedCluster_t> GetWaitedClusters ( const ShardLayout_t & dLayout, const CSphVector<ShardNodeState_t> & dNodes )
{
	CSphVector<WaitedCluster_t> dWaited;
	for ( const auto & tNode : dNodes )
		for ( const auto & tCopy : tNode.m_dCopies )
		{
			// the source of an interrupted move is known by the routing, so that cluster is not waited for
			if ( tCopy.m_sCluster.IsEmpty() || IsBuddyMoveCluster ( tCopy.m_sCluster ) || IsSyncedIn ( dNodes, tNode.m_sNode, tCopy.m_sCluster ) )
				continue;

			if ( !dWaited.any_of ( [&tCopy] ( const WaitedCluster_t & tWaited ) { return tWaited.m_sName==tCopy.m_sCluster; } ) )
				dWaited.Add().m_sName = tCopy.m_sCluster;
		}

	CSphVector<StrVec_t> dHolders = GetShardHolders ( dLayout );
	for ( auto & tWaited : dWaited )
	{
		// a node may have the cluster with no copy in it
		for ( const auto & tNode : dNodes )
			if ( tNode.m_dCopies.any_of ( [&tWaited] ( const ShardCopy_t & tCopy ) { return tCopy.m_sCluster==tWaited.m_sName; } )
				|| tNode.m_dClusters.any_of ( [&tWaited] ( const ShardClusterState_t & tCluster ) { return tCluster.m_sName==tWaited.m_sName; } ) )
				tWaited.m_dMembers.Add ( tNode.m_sNode );

		// a member may be without its copy, or not answer
		for ( const auto & dHold : dHolders )
			if ( ShardClusterName ( dHold )==tWaited.m_sName )
				for ( const auto & sNode : dHold )
					if ( !tWaited.m_dMembers.Contains ( sNode ) )
						tWaited.m_dMembers.Add ( sNode );

		SortNodes ( tWaited.m_dMembers );
	}

	return dWaited;
}


CSphVector<ShardAction_t> PlanWaitedRestarts ( const CSphVector<WaitedCluster_t> & dWaited, const CSphVector<ShardNodeState_t> & dNodes, StrVec_t & dBlocked )
{
	CSphVector<ShardAction_t> dActions;
	for ( const auto & tWaited : dWaited )
		// the name is made of the members: with one unknown, nothing is started
		if ( ShardClusterName ( tWaited.m_dMembers )==tWaited.m_sName )
			PlanClusterRestart ( tWaited.m_sName, tWaited.m_dMembers, dNodes, dActions, dBlocked );
		else
			dBlocked.Add ( tWaited.m_sName );

	return dActions;
}


bool HasUnsyncedShardCluster ( const CSphVector<ShardNodeState_t> & dNodes )
{
	return dNodes.any_of ( [] ( const ShardNodeState_t & tNode ) { return tNode.m_dClusters.any_of ( [] ( const ShardClusterState_t & tCluster ) { return !tCluster.m_bSynced; } ); } );
}


const char * GetShardActionName ( ShardAction_e eKind )
{
	static const char * dNames[] = { "leave", "drop other copy", "bootstrap", "create cluster", "join", "move", "stamp", "drop copy", "delete cluster" };
	static_assert ( sizeof(dNames)/sizeof(dNames[0])==(size_t)ShardAction_e::TOTAL );
	return dNames[(int)eKind];
}


bool IsSameActions ( const CSphVector<ShardAction_t> & dFirst, const CSphVector<ShardAction_t> & dSecond )
{
	if ( dFirst.GetLength()!=dSecond.GetLength() )
		return false;

	ARRAY_FOREACH ( i, dFirst )
	{
		const ShardAction_t & tFirst = dFirst[i];
		const ShardAction_t & tSecond = dSecond[i];
		if ( tFirst.m_eKind!=tSecond.m_eKind || tFirst.m_sNode!=tSecond.m_sNode || tFirst.m_sCluster!=tSecond.m_sCluster
			|| tFirst.m_iShard!=tSecond.m_iShard || tFirst.m_iVersion!=tSecond.m_iVersion )
			return false;
	}

	return true;
}


// the actions which bring one shard cluster and its shards to where they are wanted
static void PlanShardSet ( const CSphVector<ShardWanted_t> & dWanted, const CSphVector<int> & dShards, const StrVec_t & dSources, const CSphVector<ShardNodeState_t> & dNodes, CSphVector<ShardAction_t> & dActions, StrVec_t & dBlocked )
{
	const StrVec_t & dMembers = dWanted[dShards[0]].m_dNodes;
	CSphString sCluster = ShardClusterName ( dMembers );

	StrVec_t dSynced, dPresent;
	CSphString sComplete; // a synced member which lacks nothing
	bool bCarries = false, bStarting = false;
	for ( const auto & sNode : dMembers )
	{
		const ShardClusterState_t * pCluster = FindClusterState ( dNodes, sNode, sCluster );
		if ( pCluster )
		{
			dPresent.Add ( sNode );
			bStarting |= pCluster->m_bStarting && !pCluster->m_bStuck;
			if ( pCluster->m_bSynced )
			{
				dSynced.Add ( sNode );
				if ( !pCluster->m_bLacksRows && sComplete.IsEmpty() )
					sComplete = sNode;
			}
		}

		for ( int iShard : dShards )
		{
			const ShardCopy_t * pCopy = FindCopy ( dNodes, sNode, iShard );
			bCarries |= pCopy && pCopy->m_sCluster==sCluster;
		}
	}

	if ( dSynced.IsEmpty() )
	{
		if ( bCarries )
		{
			CSphString sNode = PickShardClusterBootstrap ( dMembers, dNodes, sCluster );
			if ( !sNode.IsEmpty() )
				AddShardAction ( dActions, ShardAction_e::BOOTSTRAP, sNode, sCluster );
			else if ( !bStarting )
				dBlocked.Add ( sCluster );
		} else if ( !dPresent.IsEmpty() )
		{
			for ( const auto & sNode : dPresent )
				AddShardAction ( dActions, ShardAction_e::LEAVE, sNode, sCluster );
		} else
		{
			for ( int iShard : dShards )
				if ( !dSources[iShard].IsEmpty() && dMembers.Contains ( dSources[iShard] ) )
				{
					AddShardAction ( dActions, ShardAction_e::CREATE, dSources[iShard], sCluster );
					break;
				}
		}
		return;
	}

	for ( const auto & sNode : dMembers )
	{
		if ( !FindNodeState ( dNodes, sNode ) )
			continue;

		const ShardClusterState_t * pCluster = FindClusterState ( dNodes, sNode, sCluster );
		if ( !pCluster )
			AddShardAction ( dActions, ShardAction_e::JOIN, sNode, sCluster, -1, sComplete.IsEmpty() ? dSynced[0] : sComplete );
		// one which lacks rows gets them like one which is new, from a member which has all of them
		else if ( ( !pCluster->m_bSynced && ( !pCluster->m_bStarting || pCluster->m_bStuck ) ) || ( pCluster->m_bSynced && pCluster->m_bLacksRows && !sComplete.IsEmpty() ) )
			AddShardAction ( dActions, ShardAction_e::LEAVE, sNode, sCluster );

		if ( !dSynced.Contains ( sNode ) )
			continue;

		// a member lacks a shard which the cluster has: it gets it when it joins again
		for ( int iShard : dShards )
		{
			const CSphString & sSource = dSources[iShard];
			if ( sSource.IsEmpty() || sSource==sNode )
				continue;

			const ShardCopy_t * pSource = FindCopy ( dNodes, sSource, iShard );
			const ShardCopy_t * pCopy = FindCopy ( dNodes, sNode, iShard );
			if ( pSource && pSource->m_sCluster==sCluster && ( !pCopy || pCopy->m_sCluster!=sCluster ) )
				AddShardAction ( dActions, ShardAction_e::LEAVE, sNode, sCluster );
		}
	}

	for ( int iShard : dShards )
	{
		const CSphString & sSource = dSources[iShard];
		const ShardCopy_t * pSource = sSource.IsEmpty() ? nullptr : FindCopy ( dNodes, sSource, iShard );
		if ( !pSource )
			continue;

		for ( const auto & sNode : dMembers )
		{
			const ShardCopy_t * pCopy = sNode==sSource ? nullptr : FindCopy ( dNodes, sNode, iShard );
			// a copy in the cluster of the source gets every write and stays until the source moves
			if ( pCopy && pSource->m_sCluster!=sCluster && ( pCopy->m_sCluster.IsEmpty() || pCopy->m_sCluster!=pSource->m_sCluster ) )
				AddShardAction ( dActions, ShardAction_e::DROP_OTHER_COPY, sNode, pCopy->m_sCluster, iShard );
		}

		// the shard moves only when every member is there to get it, and out of a cluster only while that runs
		if ( pSource->m_sCluster!=sCluster && dSynced.GetLength()==dMembers.GetLength()
			&& ( pSource->m_sCluster.IsEmpty() || IsSyncedIn ( dNodes, sSource, pSource->m_sCluster ) ) )
			AddShardAction ( dActions, ShardAction_e::MOVE, sSource, sCluster, iShard );
	}
}


static bool IsDeleting ( ShardAction_e eKind )
{
	return eKind==ShardAction_e::LEAVE || eKind==ShardAction_e::DROP_OTHER_COPY || eKind==ShardAction_e::DROP_COPY || eKind==ShardAction_e::DELETE_CLUSTER;
}


CSphVector<ShardAction_t> PlanShardActions ( const CSphVector<ShardWanted_t> & dWanted, const CSphVector<ShardNodeState_t> & dNodes, const StrVec_t & dUsedClusters, bool bCleanup, StrVec_t & dBlocked, bool bKeepAll )
{
	StrVec_t dSources;
	dSources.Resize ( dWanted.GetLength() );
	ARRAY_FOREACH ( iShard, dWanted )
		dSources[iShard] = PickShardSource ( dWanted[iShard], dNodes, iShard );

	CSphVector<ShardAction_t> dActions;
	StrVec_t dUsed = dUsedClusters;
	ARRAY_FOREACH ( iShard, dWanted )
	{
		const StrVec_t & dMembers = dWanted[iShard].m_dNodes;
		if ( dMembers.GetLength()==1 )
		{
			const ShardCopy_t * pCopy = FindCopy ( dNodes, dMembers[0], iShard );
			if ( pCopy && !pCopy->m_sCluster.IsEmpty() && IsSyncedIn ( dNodes, dMembers[0], pCopy->m_sCluster ) )
				AddShardAction ( dActions, ShardAction_e::MOVE, dMembers[0], CSphString(), iShard );
			continue;
		}

		if ( dMembers.IsEmpty() )
			continue;

		CSphString sCluster = ShardClusterName ( dMembers );
		dUsed.Add ( sCluster );

		// shards with the same nodes share their cluster; the first of them plans it
		CSphVector<int> dShards;
		ARRAY_FOREACH ( i, dWanted )
			if ( dWanted[i].m_dNodes.GetLength()>1 && ShardClusterName ( dWanted[i].m_dNodes )==sCluster )
				dShards.Add ( i );

		if ( dShards[0]==iShard )
			PlanShardSet ( dWanted, dShards, dSources, dNodes, dActions, dBlocked );
	}

	ARRAY_FOREACH ( iShard, dWanted )
		for ( const auto & sNode : dWanted[iShard].m_dNodes )
		{
			const ShardCopy_t * pCopy = FindCopy ( dNodes, sNode, iShard );
			if ( pCopy && pCopy->m_iVersion!=dWanted[iShard].m_iVersion && IsCopyPlaced ( dWanted[iShard], dNodes, iShard, sNode ) )
				AddShardAction ( dActions, ShardAction_e::STAMP, sNode, CSphString(), iShard, CSphString(), dWanted[iShard].m_iVersion );
		}

	// an interrupted move of Buddy leaves a cluster which may never get a majority again, and its shard has to leave it
	for ( const auto & tNode : dNodes )
		for ( const auto & tCluster : tNode.m_dClusters )
			if ( IsBuddyMoveCluster ( tCluster.m_sName ) && !tCluster.m_bSynced && !tCluster.m_bStarting )
				AddShardAction ( dActions, ShardAction_e::LEAVE, tNode.m_sNode, tCluster.m_sName, -1, CSphString(), 0, true );

	if ( bCleanup && !bKeepAll )
		for ( const auto & tNode : dNodes )
		{
			for ( const auto & tCopy : tNode.m_dCopies )
				if ( tCopy.m_iShard<dWanted.GetLength() && !dWanted[tCopy.m_iShard].m_dNodes.Contains ( tNode.m_sNode ) && IsShardPlaced ( dWanted[tCopy.m_iShard], dNodes, tCopy.m_iShard, dWanted[tCopy.m_iShard].m_dNodes ) )
					AddShardAction ( dActions, ShardAction_e::DROP_COPY, tNode.m_sNode, tCopy.m_sCluster, tCopy.m_iShard );

			for ( const auto & tCluster : tNode.m_dClusters )
			{
				// a table of another user cluster may have shards in it
				bool bUsed = dNodes.any_of ( [&tCluster] ( const ShardNodeState_t & tOther )
				{
					return tOther.m_dClusters.any_of ( [&tCluster] ( const ShardClusterState_t & tSeen ) { return tSeen.m_bUsed && tSeen.m_sName==tCluster.m_sName; } );
				});
				if ( bUsed || dUsed.Contains ( tCluster.m_sName ) )
					continue;

				int iSynced = dNodes.GetFirst ( [&] ( const ShardNodeState_t & tOther ) { return IsSyncedIn ( dNodes, tOther.m_sNode, tCluster.m_sName ); } );
				if ( iSynced<0 )
					AddShardAction ( dActions, ShardAction_e::LEAVE, tNode.m_sNode, tCluster.m_sName, -1, CSphString(), 0, true );
				else
					AddShardAction ( dActions, ShardAction_e::DELETE_CLUSTER, dNodes[iSynced].m_sNode, tCluster.m_sName );
			}
		}

	if ( bKeepAll )
		ARRAY_FOREACH ( i, dActions )
			if ( IsDeleting ( dActions[i].m_eKind ) )
				dActions.Remove ( i-- );

	ShardAction_e eFirst = ShardAction_e::TOTAL;
	for ( const auto & tAction : dActions )
		eFirst = Min ( eFirst, tAction.m_eKind );

	CSphVector<ShardAction_t> dStep;
	for ( const auto & tAction : dActions )
		if ( tAction.m_eKind==eFirst )
			dStep.Add ( tAction );

	return dStep;
}
