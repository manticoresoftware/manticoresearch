//
// Copyright (c) 2026, Manticore Software LTD (https://manticoresearch.com)
// All rights reserved
//
// This program is free software; you can redistribute it and/or modify
// it under the terms of the GNU General Public License. You should have
// received a copy of the GPL license along with this program; if you
// did not, you can find it at http://www.gnu.org/
//

#include "andproducer.h"
#include "../andproducerbase.h"

#include "postings/intersection/intersection.h"

#include <algorithm>
#include <array>

namespace
{

class BlockAndProducer_c final : public AndProducerBase_c
{
public:
	BlockAndProducer_c ( const AndProducerSetup_t & tSetup, std::vector<std::unique_ptr<PostingBlock_i>> dCursors, std::vector<std::unique_ptr<MatchWindow_c>> dExcluded );

	bool						HasTaggedHitRefs() const final { return true; }
	PostingCandidateBatch_t		NextCandidates ( int iCapacity ) final;
	std::optional<RowID_t>		ProbeCandidate ( RowID_t tRow ) final;
	const QwordDoc_t *			ReadPayloads ( int iTerm, const RowID_t * pRows, int iCount ) final;

private:
	PostingCandidateBatch_t		ReadRows ( RowID_t tMin, uint64_t uEnd, int iCapacity );
	bool						FillCandidates ( uint64_t uEnd );
	bool						IntersectCandidates ( const MatchWindow_t & tWindow, bool bDecoded );
	bool						IntersectBitmap ( const MatchWindow_t & tWindow );
	void						ExtractRows ( RowID_t tBase, const DWORD * pBits, int iWords );
	bool						SubtractRows();

	int							MergeBalancedRows ( const DecodedPostingRows_t & tLeft, const DecodedPostingRows_t & tRight, uint64_t uEnd );
	bool						IntersectRowsWithOrdinals ( const MatchWindow_t & tWindow );
	bool						IntersectTwoTerms ( const MatchWindow_t & tWindow );
	bool						IntersectManyTerms ( const MatchWindow_t & tWindow );

	using RowOrdinals_t = intersection::RowOrdinals_t;

	intersection::IntersectMany_fn		m_fnIntersectMany = intersection::GetOperations().m_fnIntersectMany;

	std::unique_ptr<RowOrdinals_t[]>	m_pOrdinals;
	bool							m_bHaveOrdinals = false;
	std::vector<std::unique_ptr<PostingBlock_i>>	m_dCursors;
	std::vector<std::unique_ptr<MatchWindow_c>>		m_dExcluded;
	std::array<RowID_t,MatchWindow_t::ROWS>			m_dRows;
	std::vector<QwordDoc_t>							m_dPayloads;
	PostingCandidateBatch_t							m_tRows;

	RowID_t					m_tNext = 0;
	int						m_iCount = 0;
	int						m_iRead = 0;
	int						m_iEarlyFilterRetry = 0;
	bool					m_bDone = false;
};


BlockAndProducer_c::BlockAndProducer_c ( const AndProducerSetup_t & tSetup, std::vector<std::unique_ptr<PostingBlock_i>> dCursors, std::vector<std::unique_ptr<MatchWindow_c>> dExcluded )
	: AndProducerBase_c(tSetup)
	, m_dCursors(std::move(dCursors))
	, m_dExcluded(std::move(dExcluded))
	, m_dPayloads(tSetup.m_iCapacity)
{}


PostingCandidateBatch_t BlockAndProducer_c::NextCandidates ( int iCapacity )
{
	assert ( iCapacity>0 && iCapacity<=m_tSetup.m_iCapacity );
	m_tRows = ReadRows ( m_tHint, m_tSetup.m_uEnd, iCapacity );
	return m_tRows;
}


std::optional<RowID_t> BlockAndProducer_c::ProbeCandidate ( RowID_t tRow )
{
	if ( m_tSetup.m_pFilter || !m_tSetup.m_dExcluded.empty() )
		return std::nullopt;

	m_tRows = {};
	if ( m_bDone || tRow>=m_tSetup.m_uEnd || m_tHint>=m_tSetup.m_uEnd )
		return INVALID_ROWID;

	if ( tRow<m_tHint )
		return m_tHint;

	// An earlier batch may have intersected more rows than the caller took.
	// Keep the remaining rows and their posting ordinals ahead of m_tNext.
	m_iRead = int(std::lower_bound ( m_dRows.begin()+m_iRead, m_dRows.begin()+m_iCount, tRow )-m_dRows.begin());
	if ( m_iRead<m_iCount )
	{
		RowID_t tNext = m_dRows[m_iRead];
		if ( tNext==tRow )
		{
			m_tRows = { &m_dRows[m_iRead], nullptr, 1 };
			++m_iRead;
		}

		return tNext;
	}

	if ( tRow<m_tNext )
		return m_tNext<m_tSetup.m_uEnd ? m_tNext : INVALID_ROWID;

	m_tNext = tRow+1;
	for ( auto & pCursor : m_dCursors )
	{
		PostingLeaf_t tLeaf;
		if ( !pCursor->Prepare ( tRow, tLeaf ) )
		{
			m_bDone = true;
			return INVALID_ROWID;
		}

		if ( tLeaf.m_tFirst>tRow )
		{
			m_tNext = tLeaf.m_tFirst;
			return m_tNext<m_tSetup.m_uEnd ? m_tNext : INVALID_ROWID;
		}

		if ( !pCursor->FilterRows ( &tRow, 1 ) )
			return m_tNext<m_tSetup.m_uEnd ? m_tNext : INVALID_ROWID;
	}

	m_bHaveOrdinals = false;
	m_dRows[0] = tRow;
	m_tRows = { m_dRows.data(), nullptr, 1 };
	return tRow;
}


// Skewed lists usually advance the same cursor, making the branching merge cheaper.
static bool CanUseBranchlessMerge ( const DecodedPostingRows_t & tLeft, const DecodedPostingRows_t & tRight )
{
	constexpr int MAX_DENSITY_RATIO = 3;
	const int i = tLeft.m_iBegin;
	const int j = tRight.m_iBegin;
	const int iLeft = tLeft.m_iEnd-i;
	const int iRight = tRight.m_iEnd-j;
	if ( tLeft.m_pFields || tRight.m_pFields || iLeft<2 || iRight<2 )
		return false;

	// Compare the densities (remaining rows / row ID span) by cross multiplication.
	const int64_t iLeftSpan = int64_t(tLeft.m_pRows[tLeft.m_iEnd-1])-tLeft.m_pRows[i]+1;
	const int64_t iRightSpan = int64_t(tRight.m_pRows[tRight.m_iEnd-1])-tRight.m_pRows[j]+1;
	const int64_t iA = iLeft*iRightSpan;
	const int64_t iB = iRight*iLeftSpan;
	return std::max ( iA, iB )<=MAX_DENSITY_RATIO*std::min ( iA, iB );
}


int BlockAndProducer_c::MergeBalancedRows ( const DecodedPostingRows_t & tLeft, const DecodedPostingRows_t & tRight, uint64_t uEnd )
{
	auto & dOrdinals = m_pOrdinals;
	int iCount = 0;
	int i = tLeft.m_iBegin;
	int j = tRight.m_iBegin;

	// Overwrite the same output slot until the row IDs agree. Each match consumes
	// one row from both leaves, so an active pair always has a free slot.
	while ( i<tLeft.m_iEnd && j<tRight.m_iEnd )
	{
		const RowID_t tA = tLeft.m_pRows[i];
		const RowID_t tB = tRight.m_pRows[j];
		if ( tA>=uEnd || tB>=uEnd )
			break;

		dOrdinals[0][iCount] = uint16_t(i);
		dOrdinals[1][iCount] = uint16_t(j);
		m_dRows[iCount] = tA;
		iCount += ( tA==tB );
		i += ( tA<=tB );
		j += ( tB<=tA );
	}

	return iCount;
}


bool BlockAndProducer_c::IntersectManyTerms ( const MatchWindow_t & tWindow )
{
	constexpr int MAX_TERMS = 8;
	const int iTerms = int(m_dCursors.size());
	if ( iTerms<3 || iTerms>MAX_TERMS )
		return false;

	DecodedPostingRows_t dTerms[MAX_TERMS];
	for ( int i=0; i<iTerms; ++i )
	{
		dTerms[i] = m_dCursors[i]->GetDecodedRows();
		if ( !dTerms[i].m_pRows )
			return false;
	}

	if ( !m_pOrdinals )
		m_pOrdinals = std::make_unique<RowOrdinals_t[]>(iTerms);

	const auto tResult = m_fnIntersectMany ( dTerms, iTerms, tWindow, m_dRows.data(), m_pOrdinals.get() );
	m_iCount = tResult.m_iCount;
	m_tNext = tResult.m_tNext;
	return true;
}


bool BlockAndProducer_c::IntersectRowsWithOrdinals ( const MatchWindow_t & tWindow )
{
	const auto & tPayloads = m_tSetup.m_tPayloads;
	if ( !tPayloads.m_bHits || tPayloads.m_bTF || m_tSetup.m_pFilter || !m_dExcluded.empty() )
		return false;

	return m_dCursors.size()==2 ? IntersectTwoTerms(tWindow) : IntersectManyTerms(tWindow);
}


bool BlockAndProducer_c::IntersectTwoTerms ( const MatchWindow_t & tWindow )
{
	const auto tLeft = m_dCursors[0]->GetDecodedRows();
	const auto tRight = m_dCursors[1]->GetDecodedRows();
	if ( !tLeft.m_pRows || !tRight.m_pRows )
		return false;

	if ( !m_pOrdinals )
		m_pOrdinals = std::make_unique<RowOrdinals_t[]>(2);

	if ( CanUseBranchlessMerge ( tLeft, tRight ) )
	{
		m_iCount = MergeBalancedRows ( tLeft, tRight, tWindow.m_uEnd );
		return true;
	}

	m_iCount = 0;
	int i = tLeft.m_iBegin;
	int j = tRight.m_iBegin;
	while ( i<tLeft.m_iEnd && j<tRight.m_iEnd )
	{
		const RowID_t tA = tLeft.m_pRows[i];
		const RowID_t tB = tRight.m_pRows[j];
		if ( tA>=tWindow.m_uEnd || tB>=tWindow.m_uEnd )
			break;

		if ( tA<tB )
		{
			do { ++i; } while ( i<tLeft.m_iEnd && tLeft.m_pRows[i]<tB );
			continue;
		}

		if ( tB<tA )
		{
			do { ++j; } while ( j<tRight.m_iEnd && tRight.m_pRows[j]<tA );
			continue;
		}

		if ( tLeft.PassesFieldCheck(i) && tRight.PassesFieldCheck(j) )
		{
			assert ( tA>=tWindow.m_tMin );
			m_pOrdinals[0][m_iCount] = uint16_t(i);
			m_pOrdinals[1][m_iCount] = uint16_t(j);
			m_dRows[m_iCount++] = tA;
		}

		++i;
		++j;
	}

	return true;
}


const QwordDoc_t * BlockAndProducer_c::ReadPayloads ( int iTerm, const RowID_t * pRows, int iCount )
{
	assert ( iTerm>=0 && iTerm<int(m_tSetup.m_dTerms.size()) );
	const uint16_t * pOrdinals = nullptr;
	if ( !pRows )
	{
		pRows = m_tRows.m_pRows;
		iCount = m_tRows.m_iCount;
		// ReadRows can return just a slice of the intersection stored in m_dRows.
		if ( m_bHaveOrdinals && iCount )
			pOrdinals = m_pOrdinals[iTerm].data() + (pRows-m_dRows.data());
	}

	assert ( iCount>=0 && iCount<=m_tRows.m_iCount );

	const auto & tRequirements = m_tSetup.m_tPayloads;
	if ( !m_dCursors[iTerm]->ReadPayloads ( pRows, iCount, m_dPayloads.data(), tRequirements.m_bTF, tRequirements.m_bHits, pOrdinals ) )
		return nullptr;

	return m_dPayloads.data();
}


bool BlockAndProducer_c::SubtractRows()
{
	for ( auto & pCursor : m_dExcluded )
	{
		int iOut = 0;
		for ( int i=0; i<m_iCount; ++i )
		{
			auto tResult = pCursor->Probe(m_dRows[i]);
			if ( tResult.m_tState.m_bStopped )
				return false;

			if ( !tResult.m_bMatch )
				m_dRows[iOut++] = m_dRows[i];
		}

		m_iCount = iOut;
	}

	return true;
}


void BlockAndProducer_c::ExtractRows ( RowID_t tBase, const DWORD * pBits, int iWords )
{
	m_iCount = 0;
	for ( int i=0; i<iWords; ++i )
	{
		DWORD uBits = pBits[i];
		while ( uBits )
		{
			m_dRows[m_iCount++] = tBase+i*32+sphLog2(uBits & (DWORD(0)-uBits))-1;
			uBits &= uBits-1;
		}
	}
}


bool BlockAndProducer_c::FillCandidates ( uint64_t uEnd )
{
	while ( m_tNext<uEnd )
	{
		if ( m_tSetup.m_tContext.m_fnContinue && !m_tSetup.m_tContext.m_fnContinue(m_tSetup.m_tContext.m_pContext) )
			return false;

		RowID_t tFirst = m_tSetup.m_pFilter ? m_tSetup.m_pFilter->AdvanceTo(m_tNext) : m_tNext;
		if ( tFirst>=uEnd )
			return false;

		uint64_t uLimit = uEnd;
		bool bDecoded = false;
		for ( auto & pCursor : m_dCursors )
		{
			PostingLeaf_t tLeaf;
			if ( !pCursor->Prepare ( tFirst, tLeaf ) )
				return false;

			if ( pCursor==m_dCursors.front() )
				bDecoded = tLeaf.m_bDecoded;

			tFirst = std::max ( tFirst, tLeaf.m_tFirst );
			uLimit = std::min ( uLimit, tLeaf.m_uEnd );
		}

		m_tNext = tFirst;
		if ( tFirst>=uLimit )
			continue;

		uLimit = std::min ( uLimit, uint64_t(tFirst)+MatchWindow_t::ROWS );

		MatchWindow_t tWindow { tFirst, tFirst, uLimit };
		// A decoded term can move the next window past a gap in its postings.
		m_tNext = RowID_t(uLimit);
		m_bHaveOrdinals = bDecoded && IntersectRowsWithOrdinals(tWindow);
		if ( !m_bHaveOrdinals && !IntersectCandidates ( tWindow, bDecoded ) )
			return false;

		m_iRead = 0;
		if ( m_iCount )
			return true;
	}

	return false;
}


bool BlockAndProducer_c::IntersectCandidates ( const MatchWindow_t & tWindow, bool bDecoded )
{
	if ( (!bDecoded && m_dCursors.size()>1) || !m_dExcluded.empty() )
		return IntersectBitmap(tWindow);

	m_iCount = m_dCursors.front()->ReadRows ( tWindow, m_dRows.data() );
	if ( m_tSetup.m_pFilter && m_tSetup.m_pFilter->GetFilterComplexity()<=1.0f && m_iCount && m_dCursors.size()>1 )
	{
		if ( !m_iEarlyFilterRetry )
		{
			int iBefore = m_iCount;
			m_iCount = m_tSetup.m_pFilter->SelectRows ( m_dRows.data(), m_iCount );
			// Retry every 32 batches when the filter rejects less than half the candidates.
			m_iEarlyFilterRetry = m_iCount*2<=iBefore ? 0 : 31;
		} else
			--m_iEarlyFilterRetry;
	}

	for ( size_t i=1; i<m_dCursors.size() && m_iCount; ++i )
		m_iCount = m_dCursors[i]->FilterRows ( m_dRows.data(), m_iCount );

	return true;
}


bool BlockAndProducer_c::IntersectBitmap ( const MatchWindow_t & tWindow )
{
	int iWords = int((tWindow.m_uEnd-tWindow.m_tBase+31)/32);
	DWORD dBits[MatchWindow_t::WORDS];
	std::fill_n ( dBits, iWords, UINT32_MAX );

	int iCount = int(tWindow.m_uEnd-tWindow.m_tBase);
	int iThreshold = std::max ( 1, iCount/32 );
	size_t iTerm = 0;
	for ( ; iTerm<m_dCursors.size() && iCount>=iThreshold; ++iTerm )
		iCount = m_dCursors[iTerm]->Intersect ( tWindow, dBits );

	m_iCount = 0;
	if ( iCount>=iThreshold && iTerm==m_dCursors.size() )
	{
		for ( auto & pCursor : m_dExcluded )
		{
			auto tResult = pCursor->FillAndNot ( tWindow, dBits );
			if ( tResult.m_bStopped )
				return false;

			iCount = tResult.m_iRows;
			if ( !iCount )
				break;
		}

		if ( iCount )
			ExtractRows ( tWindow.m_tBase, dBits, iWords );
	} else if ( iCount )
	{
		ExtractRows ( tWindow.m_tBase, dBits, iWords );
		for ( ; iTerm<m_dCursors.size() && m_iCount; ++iTerm )
			m_iCount = m_dCursors[iTerm]->FilterRows ( m_dRows.data(), m_iCount );

		if ( !SubtractRows() )
			return false;
	}

	return true;
}


PostingCandidateBatch_t BlockAndProducer_c::ReadRows ( RowID_t tMin, uint64_t uEnd, int iCapacity )
{
	assert ( iCapacity>0 && !m_dCursors.empty() );
	uEnd = std::min ( uEnd, uint64_t(INVALID_ROWID) );
	m_tNext = std::max ( m_tNext, tMin );
	m_iRead = int(std::lower_bound ( m_dRows.begin()+m_iRead, m_dRows.begin()+m_iCount, tMin )-m_dRows.begin());
	while ( !m_bDone )
	{
		if ( m_iRead==m_iCount )
			m_bDone = !FillCandidates(uEnd);

		if ( m_bDone || m_iRead==m_iCount || m_dRows[m_iRead]>=uEnd )
			return {};

		int iCount = std::min ( iCapacity, m_iCount-m_iRead );
		while ( iCount && m_dRows[m_iRead+iCount-1]>=uEnd )
			--iCount;

		RowID_t * pRows = m_dRows.data()+m_iRead;
		m_iRead += iCount;
		if ( m_tSetup.m_pFilter )
			iCount = m_tSetup.m_pFilter->SelectRows ( pRows, iCount );

		if ( iCount )
			return { pRows, nullptr, iCount };
	}

	return {};
}

}


std::unique_ptr<PostingProducer_i> CreateBlockAndProducer ( const AndProducerSetup_t & tSetup )
{
	std::vector<std::unique_ptr<PostingBlock_i>> dCursors;
	std::vector<std::unique_ptr<MatchWindow_c>> dExcluded;
	for ( const auto & tTerm : tSetup.m_dTerms )
	{
		auto pCursor = tTerm.m_pQword->CreatePostingBlock ( tTerm.m_tFields.GetMask32(), tSetup.m_tContext );
		if ( !pCursor )
			return nullptr;

		dCursors.push_back(std::move(pCursor));
	}

	for ( const auto & tTerm : tSetup.m_dExcluded )
	{
		if ( !tTerm.m_pQword->m_iDocs )
			continue;

		auto pCursor = tTerm.m_pQword->CreatePostingWindow ( tTerm.m_tFields.GetMask32(), tSetup.m_tContext );
		if ( !pCursor )
			return nullptr;

		dExcluded.push_back(std::move(pCursor));
	}

	return std::make_unique<BlockAndProducer_c> ( tSetup, std::move(dCursors), std::move(dExcluded) );
}
