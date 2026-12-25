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
#include "sphinxint.h"
#include "indexing_sources/source_stats.h"
#include "sphinxsearch.h"
#include "sphinxfilter.h"
#include "tokenizer/tokenizer.h"
#include "dict/dict_base.h"
#include "searchnode.h"
#include "windowtraversal.h"
#include "querycontext.h"
#include "queuecreator.h"
#include "sphinxsort.h"
#include "client_task_info.h"
#include "killlist.h"
#include "secondaryindex.h"
#include "coroutine.h"
#include "mini_timer.h"
#include "std/env.h"
#include <algorithm>
#include <set>
#include <utility>
#include <vector>

namespace
{
using Docs_t = std::vector<QwordDoc_t>;

class WindowTestBlock_c final : public PostingBlock_i
{
public:
	WindowTestBlock_c ( const Docs_t & dDocs, DWORD uFields, int * pLiveQwords ) : m_dDocs(dDocs), m_uFields(uFields), m_pLiveQwords(pLiveQwords) {}


	~WindowTestBlock_c() final { EXPECT_GT ( *m_pLiveQwords, 0 ); }


	bool Prepare ( RowID_t tMin, PostingLeaf_t & tLeaf ) final
	{
		auto pRow = std::lower_bound ( m_dDocs.begin(), m_dDocs.end(), tMin, [] ( const QwordDoc_t & tDoc, RowID_t tRow ) { return tDoc.m_tRowID<tRow; } );
		if ( pRow==m_dDocs.end() )
			return false;

		m_iBegin = size_t(pRow-m_dDocs.begin())/256*256;
		m_iEnd = std::min ( m_iBegin+256, m_dDocs.size() );
		tLeaf = { pRow->m_tRowID, uint64_t(m_dDocs[m_iEnd-1].m_tRowID)+1, true };
		return true;
	}


	int ReadRows ( const MatchWindow_t & tWindow, RowID_t * pRows ) final
	{
		int iCount = 0;
		for ( size_t i=m_iBegin; i<m_iEnd; ++i )
		{
			const auto & tDoc = m_dDocs[i];
			if ( tDoc.m_tRowID>=tWindow.m_tMin && tDoc.m_tRowID<tWindow.m_uEnd && (tDoc.m_uFields & m_uFields) )
				pRows[iCount++] = tDoc.m_tRowID;
		}

		return iCount;
	}


	int Intersect ( const MatchWindow_t &, DWORD * ) final { ADD_FAILURE() << "expected term enumeration"; return 0; }


	int FilterRows ( RowID_t *, int ) final { ADD_FAILURE() << "expected term enumeration"; return 0; }


	bool ReadPayloads ( const RowID_t *, int, QwordDoc_t *, bool, bool, const uint16_t * ) final { ADD_FAILURE() << "membership must not read payloads"; return false; }

private:
	const Docs_t &	m_dDocs;
	DWORD			m_uFields;
	int *			m_pLiveQwords;
	size_t			m_iBegin = 0;
	size_t			m_iEnd = 0;
};


class WindowTestFilter_c final : public PostingCandidateFilter_c
{
public:
	RowID_t	AdvanceTo ( RowID_t tMin ) final { return std::max ( tMin, m_tMin ); }


	int SelectRows ( RowID_t * pRows, int iCount ) final
	{
		int iOut = 0;
		for ( int i=0; i<iCount; ++i )
			if ( pRows[i]>=m_tMin && !(pRows[i]%2) )
				pRows[iOut++] = pRows[i];

		return iOut;
	}

	RowID_t	m_tMin = 0;
};


class WindowTestQword_c final : public ISphQword
{
public:
	explicit WindowTestQword_c ( const Docs_t & dDocs, int * pLiveQwords=nullptr, bool bBlock=false )
		: m_dDocs(dDocs)
		, m_pLiveQwords(pLiveQwords)
		, m_bBlock(bBlock)
	{
		if ( m_pLiveQwords )
			++*m_pLiveQwords;
	}

	~WindowTestQword_c() override
	{
		if ( m_pLiveQwords )
			--*m_pLiveQwords;
	}
	const CSphMatch & GetNextDoc() override { ADD_FAILURE() << "expected batched decode"; return m_tMatch; }
	void SeekHitlist ( SphOffset_t ) override { ADD_FAILURE() << "count must not read hits"; }
	Hitpos_t GetNextHit() override { ADD_FAILURE() << "count must not read hits"; return 0; }
	int GetNextDocs ( QwordDoc_t * pDocs, int iMax ) override
	{
		++m_iBatchCalls;
		int iGot = 0;
		while ( iGot<iMax && m_iPos<m_dDocs.size() )
			pDocs[iGot++] = m_dDocs[m_iPos++];
		return iGot;
	}
	bool HintRowID ( RowID_t tRow ) override
	{
		++m_iHintCalls;
		while ( m_iPos<m_dDocs.size() && m_dDocs[m_iPos].m_tRowID<tRow )
			++m_iPos;
		return true;
	}
	std::unique_ptr<QwordWindow_i> CreatePostingWindow ( DWORD uFields, const PostingWindowContext_c & tContext ) override
	{
		++m_iWindowCalls;
		if ( m_bDecline )
			return nullptr;

		return ISphQword::CreatePostingWindow ( uFields, tContext );
	}

	std::unique_ptr<PostingBlock_i> CreatePostingBlock ( DWORD uFields, const PostingWindowContext_c & ) override
	{
		if ( !m_bBlock )
			return nullptr;

		return std::make_unique<WindowTestBlock_c> ( m_dDocs, uFields, m_pLiveQwords );
	}

	void Reset() override { ISphQword::Reset(); m_iPos = 0; }
	const Docs_t & m_dDocs;
	bool m_bDecline = false;
	int m_iWindowCalls = 0;
	int m_iBatchCalls = 0;
	int m_iHintCalls = 0;
private:
	size_t m_iPos = 0;
	CSphMatch m_tMatch;
	int * m_pLiveQwords;
	bool m_bBlock;
};

class WindowTestSetup_c final : public ISphQwordSetup
{
public:
	Docs_t m_dAlpha, m_dBeta, m_dGamma, m_dEmpty;
	mutable int m_iLiveQwords = 0;
	bool m_bBlock = false;
	ISphQword * QwordSpawn ( const XQKeyword_t & tWord ) const override
	{
		return new WindowTestQword_c ( tWord.m_sWord=="alpha" ? m_dAlpha : tWord.m_sWord=="beta" ? m_dBeta : tWord.m_sWord=="gamma" ? m_dGamma : m_dEmpty, &m_iLiveQwords, m_bBlock );
	}
	bool QwordSetup ( ISphQword * pWord ) const override
	{
		pWord->m_iDocs = int ( static_cast<WindowTestQword_c*>(pWord)->m_dDocs.size() );
		pWord->m_iHits = pWord->m_iDocs;
		return pWord->m_iDocs!=0;
	}
	ISphQword * ScanSpawn ( int ) const override { return nullptr; }
};

class WindowTestIterator_c final : public RowidIterator_i
{
public:
	std::vector<RowID_t> m_dRows;
	bool m_bOrdered = true;

	bool IsRowIdOrdered() const override { return m_bOrdered; }
	bool HintRowID ( RowID_t tRow ) override
	{
		while ( m_iPos<m_dRows.size() && m_dRows[m_iPos]<tRow ) ++m_iPos;
		return m_iPos<m_dRows.size();
	}
	bool GetNextRowIdBlock ( RowIdBlock_t & dRows ) override
	{
		if ( m_iPos==m_dRows.size() ) return false;
		const auto iCount = std::min ( size_t(47), m_dRows.size()-m_iPos );
		dRows = RowIdBlock_t ( m_dRows.data()+m_iPos, iCount );
		m_iPos += iCount;
		return true;
	}
	int64_t GetNumProcessed() const override { return m_iPos; }
	void SetCutoff ( int ) override {}
	bool WasCutoffHit() const override { return false; }
	void AddDesc ( CSphVector<IteratorDesc_t> & ) const override {}
private:
	size_t m_iPos = 0;
};

// A window producer independent of OR/posting cursors, used to verify adaptation.
class AdapterTestWindow_c final : public WindowNode_i
{
public:
	AdapterTestWindow_c ( bool & bContinue, int & iDestroyed )
		: m_bContinue(bContinue)
		, m_iDestroyed(iDestroyed)
	{
		for ( int i=0; i<256; ++i )
			m_dRows[i] = i;
	}

	~AdapterTestWindow_c() override { ++m_iDestroyed; }
	bool CheckContinue() override { return m_bContinue; }
	CountWindow_t * NextWindow() override
	{
		if ( !CheckContinue() || m_iWindow==2 )
			return nullptr;

		m_tWindow = {};
		if ( m_iWindow++==0 )
		{
			m_tWindow.m_pRows = m_dRows;
			m_tWindow.m_iRows = 256;
		}
		else
		{
			m_tWindow.m_tBase = 4096;
			for ( int i=0; i<8; ++i )
				m_tWindow.m_dBits[i] = ~DWORD(0);
		}

		return &m_tWindow;
	}

	void Reset ( const ISphQwordSetup & ) override { m_iWindow = 0; }
	void HintRowID ( RowID_t ) override {}
	void SetRowidBoundaries ( const RowIdBoundaries_t & ) override {}
	int GetQwords ( ExtQwordsHash_t & ) override { return 0; }
	void SetQwordsIDF ( const ExtQwordsHash_t & ) override {}
	void GetTerms ( const ExtQwordsHash_t &, CSphVector<TermPos_t> & ) const override {}
	bool GotHitless() override { return false; }
	uint64_t GetWordID() const override { return 0; }
	void SetAtomPos ( int iPos ) override { m_iAtomPos = iPos; }
	int GetAtomPos() const override { return m_iAtomPos; }
	NodeEstimate_t Estimate ( int64_t ) const override { return { 1.0f, 512, 1 }; }
	void DebugDump ( int ) override {}
	bool TimeExceeded() const override { return !m_bContinue; }
	int64_t GetMaxTimeout() const override { return 0; }

private:
	bool & m_bContinue;
	int & m_iDestroyed;
	int m_iWindow = 0;
	int m_iAtomPos = 0;
	CountWindow_t m_tWindow;
	RowID_t m_dRows[256];
};

// Reuse a single short batch so that an extra hint or refill invalidates the old rows.
class DocsTestNode_c : public ExtNode_i
{
public:
	explicit DocsTestNode_c ( const Docs_t & dDocs, int iBatch=MAX_BLOCK_DOCS-1 )
		: m_dDocs(dDocs), m_iBatch(iBatch) {}

	const ExtDoc_t * GetDocsChunk() override
	{
		++m_iReads;
		if ( m_iReads==m_iStopAt )
		{
			m_bStopped = true;
			return nullptr;
		}

		int i = 0;
		while ( i<m_iBatch && m_iPos<m_dDocs.size() && m_dDocs[m_iPos].m_tRowID<=m_tBounds.m_tMaxRowID )
		{
			RowID_t tRow = m_dDocs[m_iPos++].m_tRowID;
			if ( tRow>=m_tBounds.m_tMinRowID )
				m_dBatch[i++].m_tRowID = tRow;
		}

		m_dBatch[i].m_tRowID = INVALID_ROWID;
		return i ? m_dBatch : nullptr;
	}

	void HintRowID ( RowID_t tRow ) override
	{
		++m_iHints;
		m_dBatch[0].m_tRowID = INVALID_ROWID;
		if ( !m_bIgnoreHints )
			while ( m_iPos<m_dDocs.size() && m_dDocs[m_iPos].m_tRowID<tRow )
				++m_iPos;
	}

	void ResetNode ( const ISphQwordSetup & ) override
	{
		++m_iResets;
		m_iPos = m_iReads = m_iHints = 0;
		m_bStopped = false;
	}

	bool WasStopped() const override { return m_bStopped; }
	const ExtHit_t * GetHits ( const ExtDoc_t * ) override { ADD_FAILURE(); return nullptr; }
	void SetRowidBoundaries ( const RowIdBoundaries_t & tBounds ) override { m_tBounds = tBounds; }
	int GetQwords ( ExtQwordsHash_t & ) override { return 0; }
	void SetQwordsIDF ( const ExtQwordsHash_t & ) override {}
	void GetTerms ( const ExtQwordsHash_t &, CSphVector<TermPos_t> & ) const override {}
	bool GotHitless() override { return false; }
	uint64_t GetWordID() const override { return 0; }
	void SetAtomPos ( int ) override {}
	int GetAtomPos() const override { return 0; }
	NodeEstimate_t Estimate ( int64_t ) const override { return { 1.0f, int(m_dDocs.size()), 1 }; }
	void DebugDump ( int ) override {}
	bool TimeExceeded() const override { return false; }
	int64_t GetMaxTimeout() const override { return 0; }

	int m_iReads = 0;
	int m_iHints = 0;
	int m_iResets = 0;
	int m_iStopAt = 0;
	bool m_bIgnoreHints = false;

private:
	const Docs_t & m_dDocs;
	int m_iBatch;
	size_t m_iPos = 0;
	ExtDoc_t m_dBatch[MAX_BLOCK_DOCS];
	RowIdBoundaries_t m_tBounds;
	bool m_bStopped = false;
};


class NativeTestNode_c final : public DocsTestNode_c
{
public:
	explicit NativeTestNode_c ( const Docs_t & dDocs )
		: DocsTestNode_c(dDocs), m_tWord(dDocs)
	{
		m_tWord.m_iDocs = int(dDocs.size());
	}

	~NativeTestNode_c() override { ReleaseWindow(); }

	WindowTestQword_c m_tWord;

private:
	std::unique_ptr<MatchWindow_c> CreateMembershipCursor ( const PostingWindowContext_c & tContext ) override
	{
		return CreateBufferedPostingWindow ( m_tWord, 1, tContext );
	}
};


// Every term occurs once per row. Alternate exact, reversed, distant and other-field hits.
class PositionTestQword_c final : public ISphQword
{
public:
	static constexpr int ROWS = 192;
	const std::vector<RowID_t> * m_pPhraseRows = nullptr;
	bool m_bCancel = false;

	const CSphMatch & GetNextDoc() override
	{
		const auto iRows = m_pPhraseRows ? m_pPhraseRows->size() : ROWS;
		if ( m_tNext==iRows )
		{
			m_tMatch.m_tRowID = INVALID_ROWID;
			return m_tMatch;
		}

		// Explicit rows are exact phrase matches. Otherwise vary field and positions.
		const int iVariant = m_pPhraseRows ? 0 : m_tNext%4;
		int iField = iVariant==3 ? 1 : 0;
		int iPos = m_iAtomPos;
		if ( iVariant==1 )
			iPos = 5-iPos;
		else if ( iVariant==2 )
			iPos *= 10;

		m_dQwordFields.Assign32 ( 1U<<iField );
		m_uMatchHits = 1;
		m_iHitlistPos = HITMAN::Create ( iField, iPos );
		m_tMatch.m_tRowID = m_pPhraseRows ? (*m_pPhraseRows)[m_tNext] : m_tNext;
		++m_tNext;
		return m_tMatch;
	}

	void Reset() override
	{
		ISphQword::Reset();
		m_tNext = 0;
		m_uHit = EMPTY_HIT;
	}

	void SeekHitlist ( SphOffset_t iOffset ) override { m_uHit = Hitpos_t(iOffset); }
	Hitpos_t GetNextHit() override
	{
		if ( m_bCancel && !session::GetKilled() )
		{
			session::SetKilled(true);
			Threads::Coro::SetThrottlingPeriodMS(1);
			Threads::Coro::RestartRuntime();
			while ( !Threads::Coro::RuntimeExceeded() )
				sphSleepMsec(1);
		}

		return std::exchange ( m_uHit, EMPTY_HIT );
	}

private:
	CSphMatch m_tMatch;
	RowID_t m_tNext = 0;
	Hitpos_t m_uHit = EMPTY_HIT;
};


class PositionTestSetup_c final : public ISphQwordSetup
{
public:
	bool m_bCancel = false;
	bool m_bDecline = false;
	bool m_bExpandedCharge = false;
	Docs_t m_dCharge;
	std::vector<RowID_t> m_dPhraseRows;
	mutable WindowTestQword_c * m_pCharge = nullptr;

	ISphQword * QwordSpawn ( const XQKeyword_t & tWord ) const override
	{
		if ( tWord.m_sWord!="charge" )
		{
			auto * pWord = new PositionTestQword_c;
			pWord->m_bCancel = m_bCancel;
			if ( !m_dPhraseRows.empty() )
				pWord->m_pPhraseRows = &m_dPhraseRows;

			return pWord;
		}

		m_pCharge = new WindowTestQword_c(m_dCharge);
		m_pCharge->m_bDecline = m_bDecline;
		return m_pCharge;
	}

	bool QwordSetup ( ISphQword * pWord ) const override
	{
		if ( m_bExpandedCharge && pWord->m_sWord=="charge" )
			pWord->m_bExpanded = true;

		int iPhraseDocs = m_dPhraseRows.empty() ? PositionTestQword_c::ROWS : int(m_dPhraseRows.size());
		pWord->m_iHits = pWord->m_iDocs = pWord->m_sWord=="charge" ? int(m_dCharge.size()) : iPhraseDocs;
		return pWord->m_iDocs!=0;
	}
	ISphQword * ScanSpawn ( int ) const override { return nullptr; }
};


std::vector<RowID_t> ReadCountWindows ( CountWindowIterator_i & tWindows )
{
	std::vector<RowID_t> dResult;
	while ( auto * pWindow = tWindows.NextWindow() )
	{
		if ( pWindow->m_pRows )
			dResult.insert ( dResult.end(), pWindow->m_pRows, pWindow->m_pRows+pWindow->m_iRows );
		else
			for ( int i=0; i<CountWindow_t::ROWS; ++i )
				if ( pWindow->m_dBits[i>>5] & (DWORD(1)<<(i&31)) )
					dResult.push_back ( pWindow->m_tBase+i );
	}
	return dResult;
}


std::vector<RowID_t> ReadWindows ( QueryNode_i & tNode )
{
	return ReadCountWindows ( *tNode.GetCountWindows() );
}


std::vector<RowID_t> ReadChunks ( ExtNode_i & tNode )
{
	std::vector<RowID_t> dResult;
	while ( const auto * pDocs = tNode.GetDocsChunk() )
		for ( ; pDocs->m_tRowID!=INVALID_ROWID; ++pDocs )
			dResult.push_back ( pDocs->m_tRowID );
	return dResult;
}
}


TEST ( DocsWindow, RetainedBatchHintsAndReset )
{
	Docs_t dDocs;
	for ( RowID_t tRow : { 4094, 4095, 4096, 4100, 4101, 4200, 4300, 4400, 4600, 4800 } )
		dDocs.push_back ( { tRow, 1, 1, 0 } );

	WindowTestSetup_c tSetup;
	DocsTestNode_c tNode ( dDocs, 4 );
	ASSERT_TRUE ( tNode.BindWindow({}) );
	EXPECT_EQ ( tNode.m_iReads, 0 );

	DWORD dBits[MatchWindow_t::WORDS] = {};
	auto tFill = tNode.FillOr ( { 0, 0, 4096 }, dBits );
	EXPECT_EQ ( tFill.m_iRows, 2 );
	EXPECT_EQ ( tFill.m_tNext, 4096u );
	EXPECT_EQ ( dBits[MatchWindow_t::WORDS-1], 0xc0000000u );
	EXPECT_TRUE ( tNode.Probe(4096).m_bMatch );
	EXPECT_TRUE ( tNode.Probe(4096).m_bMatch );
	EXPECT_EQ ( tNode.AdvanceTo(0).m_tNext, 4096u );

	RowID_t dRows[MAX_BLOCK_DOCS];
	EXPECT_EQ ( tNode.ReadRows ( { 4096, 4096, 8192 }, dRows, 1 ).m_tNext, 4100u );
	EXPECT_EQ ( dRows[0], 4096u );
	EXPECT_EQ ( tNode.FillOr ( { 4096, 4097, 4100 }, dBits ).m_iRows, 0 );
	EXPECT_EQ ( tNode.AdvanceTo(4100).m_tNext, 4100u );
	EXPECT_EQ ( tNode.m_iReads, 1 );
	EXPECT_EQ ( tNode.m_iHints, 0 );

	tNode.m_bIgnoreHints = true;
	auto tMiss = tNode.Probe(4500);
	EXPECT_FALSE ( tMiss.m_bMatch );
	EXPECT_EQ ( tMiss.m_tState.m_tNext, 4600u );
	EXPECT_TRUE ( tNode.Probe(4600).m_bMatch );
	EXPECT_EQ ( tNode.m_iHints, 1 );
	EXPECT_EQ ( tNode.m_iReads, 3 );

	tNode.Reset(tSetup);
	tNode.SetRowidBoundaries ( { 4095, 4300 } );
	tNode.m_bIgnoreHints = false;
	ASSERT_TRUE ( tNode.BindWindow({}) );
	EXPECT_EQ ( tNode.AdvanceTo(0).m_tNext, 4095u );
	EXPECT_EQ ( tNode.AdvanceTo(4200).m_tNext, 4200u );
	EXPECT_EQ ( tNode.m_iHints, 1 );
	auto tRows = tNode.ReadRows ( { 4096, 4200, 8192 }, dRows, MAX_BLOCK_DOCS-1 );
	ASSERT_EQ ( tRows.m_iRows, 2 );
	EXPECT_EQ ( dRows[1], 4300u );
	EXPECT_EQ ( tRows.m_tNext, INVALID_ROWID );

	int iReads = tNode.m_iReads;
	EXPECT_EQ ( tNode.AdvanceTo(0).m_tNext, INVALID_ROWID );
	EXPECT_FALSE ( tNode.Probe(INVALID_ROWID).m_bMatch );
	EXPECT_EQ ( tNode.m_iReads, iReads );
	tNode.Reset(tSetup);
	ASSERT_TRUE ( tNode.BindWindow({}) );
	EXPECT_EQ ( tNode.AdvanceTo(0).m_tNext, 4095u );
	EXPECT_EQ ( tNode.m_iResets, 2 );
}


TEST ( DocsWindow, BitmapAndRowOracle )
{
	Docs_t dDocs;
	std::set<RowID_t> dExpected;
	for ( RowID_t i=0; i<9000; ++i )
		if ( i%3 || i%7==0 )
			dExpected.insert(i);

	dExpected.insert ( { 31, 32, 4095, 4096, INVALID_ROWID-32, INVALID_ROWID-1 } );
	for ( auto tRow : dExpected )
		dDocs.push_back ( { tRow, 1, 1, 0 } );

	DocsTestNode_c tDocs(dDocs);
	NativeTestNode_c tNative(dDocs);
	ExtNode_i * dNodes[] = { &tDocs, &tNative };
	for ( auto * pNode : dNodes )
	{
		ASSERT_TRUE ( pNode->BindWindow({}) );
		EXPECT_EQ ( pNode->AdvanceTo(0).m_tNext, 0u );

		RowID_t dRows[MAX_BLOCK_DOCS];
		auto tRows = pNode->ReadRows ( { 0, 0, 4096 }, dRows, MAX_BLOCK_DOCS-1 );
		ASSERT_EQ ( tRows.m_iRows, MAX_BLOCK_DOCS-1 );
		auto it = dExpected.begin();
		for ( int i=0; i<tRows.m_iRows; ++i )
			EXPECT_EQ ( dRows[i], *it++ );
		EXPECT_EQ ( tRows.m_tNext, *it );
		EXPECT_TRUE ( pNode->Probe(*it).m_bMatch );

		auto Check = [&] ( MatchWindow_t tWindow, auto fnFill ) {
			DWORD dBits[MatchWindow_t::WORDS+1];
			std::fill_n ( dBits, MatchWindow_t::WORDS+1, 0x55555555u );

			auto tResult = (pNode->*fnFill) ( tWindow, dBits );
			EXPECT_FALSE ( tResult.m_bStopped );

			int iWords = int((tWindow.m_uEnd-tWindow.m_tBase+31)/32);
			int iCount = 0;
			for ( int i=0; i<32*iWords; ++i )
			{
				uint64_t uRow = uint64_t(tWindow.m_tBase)+i;
				bool bInRange = uRow>=tWindow.m_tMin && uRow<tWindow.m_uEnd && uRow<INVALID_ROWID;
				bool bMatch = bInRange && dExpected.count(RowID_t(uRow));
				bool bSet = !(i&1);
				if ( fnFill==&MatchWindow_c::FillOr )
				{
					bSet |= bMatch;
					iCount += bMatch;
				}
				else
				{
					bSet &= bInRange && (fnFill==&MatchWindow_c::FillAnd ? bMatch : !bMatch);
					iCount += bSet;
				}

				EXPECT_EQ ( bool(dBits[i>>5] & (DWORD(1)<<(i&31))), bSet ) << uRow;
			}

			EXPECT_EQ ( dBits[iWords], 0x55555555u );
			EXPECT_EQ ( tResult.m_iRows, iCount );
			auto tNext = tWindow.m_uEnd>=INVALID_ROWID ? dExpected.end() : dExpected.lower_bound(RowID_t(tWindow.m_uEnd));
			EXPECT_EQ ( tResult.m_tNext, tNext==dExpected.end() ? INVALID_ROWID : *tNext );
		};
		Check ( { 31, *it, 4095 }, &MatchWindow_c::FillOr );
		Check ( { 4095, 4095, 4095 }, &MatchWindow_c::FillAnd );
		Check ( { 4095, 4095, 4096 }, &MatchWindow_c::FillAnd );
		Check ( { 4096, 4096, 8192 }, &MatchWindow_c::FillAndNot );
		Check ( { 8192, 8225, 9001 }, &MatchWindow_c::FillAnd );
		Check ( { INVALID_ROWID-63, INVALID_ROWID-32, uint64_t(INVALID_ROWID)+1 }, &MatchWindow_c::FillAndNot );
		Check ( { INVALID_ROWID-1, INVALID_ROWID, uint64_t(INVALID_ROWID)+1 }, &MatchWindow_c::FillAndNot );
	}
	EXPECT_EQ ( tNative.m_iReads, 0 );
	EXPECT_GT ( tNative.m_tWord.m_iBatchCalls, 0 );
}


TEST ( DocsWindow, ExclusiveBindingUntilReset )
{
	WindowTestSetup_c tSetup;
	Docs_t dDocs { { 1, 1, 1, 0 }, { 2, 1, 1, 0 } };
	NativeTestNode_c tNode(dDocs);
	ASSERT_TRUE ( tNode.BindWindow({}) );
	EXPECT_FALSE ( tNode.BindWindow({}) );
	EXPECT_EQ ( tNode.m_tWord.m_iBatchCalls, 0 );
	EXPECT_EQ ( tNode.m_iReads, 0 );

	tNode.Reset(tSetup);
	ASSERT_TRUE ( tNode.BindWindow({}) );
	EXPECT_TRUE ( tNode.Probe(1).m_bMatch );
	EXPECT_FALSE ( tNode.BindWindow({}) );
	EXPECT_TRUE ( tNode.Probe(2).m_bMatch );
}


TEST ( DocsWindow, Interruption )
{
	Docs_t dDocs;
	for ( RowID_t i=0; i<10; ++i )
		dDocs.push_back ( { i, 1, 1, 0 } );

	WindowTestSetup_c tSetup;
	DocsTestNode_c tNode ( dDocs, 3 );
	CSphQueryStats tStats;
	auto fnContinue = [] ( void * p ) { return static_cast<DocsTestNode_c*>(p)->m_iReads<2; };
	PostingWindowContext_c tContext { &tNode, fnContinue, &tStats };
	MatchWindow_t tWindow { 0, 0, 32 };
	for ( auto fnFill : { &MatchWindow_c::FillOr, &MatchWindow_c::FillAnd, &MatchWindow_c::FillAndNot } )
	{
		tNode.Reset(tSetup);
		ASSERT_TRUE ( tNode.BindWindow(tContext) );
		DWORD dBits[] = { fnFill==&MatchWindow_c::FillOr ? 0u : UINT32_MAX, 42 };
		auto tResult = (tNode.*fnFill) ( tWindow, dBits );
		EXPECT_TRUE ( tResult.m_bStopped );
		EXPECT_EQ ( tResult.m_iRows, fnFill==&MatchWindow_c::FillAndNot ? 0 : 6 );
		EXPECT_EQ ( dBits[0], fnFill==&MatchWindow_c::FillAndNot ? 0u : 63u );
		EXPECT_EQ ( dBits[1], 42u );
		EXPECT_TRUE ( tNode.AdvanceTo(0).m_bStopped );
		EXPECT_EQ ( tNode.m_iReads, 2 );
	}

	// Cancel on entry with unread rows. Resuming the callback cannot restart the cursor.
	tNode.Reset(tSetup);
	bool bContinue = true;
	ASSERT_TRUE ( tNode.BindWindow ( { &bContinue, [] ( void * p ) { return *static_cast<bool*>(p); } } ) );
	EXPECT_TRUE ( tNode.Probe(0).m_bMatch );
	bContinue = false;
	EXPECT_TRUE ( tNode.Probe(0).m_tState.m_bStopped );
	bContinue = true;
	EXPECT_FALSE ( tNode.Probe(0).m_bMatch );
	EXPECT_EQ ( tNode.m_iReads, 1 );

	// The second fetch reaches EOF just as the caller cancels.
	tNode.Reset(tSetup);
	tNode.SetRowidBoundaries ( { 0, 2 } );
	ASSERT_TRUE ( tNode.BindWindow(tContext) );
	RowID_t dRows[MAX_BLOCK_DOCS];
	auto tRows = tNode.ReadRows ( tWindow, dRows, MAX_BLOCK_DOCS-1 );
	EXPECT_TRUE ( tRows.m_bStopped );
	EXPECT_EQ ( tRows.m_iRows, 3 );
	EXPECT_EQ ( tStats.m_iFetchedDocs, 0 );
	EXPECT_EQ ( tStats.m_iSkips, 0 );

	// A child-local failure must propagate even with no parent callback.
	tNode.Reset(tSetup);
	tNode.m_iStopAt = 2;
	ASSERT_TRUE ( tNode.BindWindow({}) );
	tRows = tNode.ReadRows ( tWindow, dRows, MAX_BLOCK_DOCS-1 );
	EXPECT_TRUE ( tRows.m_bStopped );
	EXPECT_EQ ( tRows.m_iRows, 3 );
	EXPECT_TRUE ( tNode.AdvanceTo(0).m_bStopped );
	EXPECT_EQ ( tNode.m_iReads, 2 );
}


TEST ( DocsWindow, IndependentExecutions )
{
	Threads::CallCoroutine ( [] {
		WindowTestSetup_c tFirst, tSecond;
		CSphString sWarning;
		tFirst.m_pWarning = &sWarning;
		tFirst.m_iMaxTimer = sph::MicroTimer()-10000;

		PostingWindowContext_c tContext ( tFirst.m_tExecution, nullptr );
		EXPECT_FALSE ( tContext.CheckContinue() );
		tFirst.m_tExecution.Stop ( "another stop" );
		EXPECT_STREQ ( sWarning.cstr(), "query time exceeded max_query_time" );
		EXPECT_TRUE ( tSecond.m_tExecution.CheckContinue() );
		EXPECT_FALSE ( tSecond.m_tExecution.IsStopped() );
	} );
}


TEST ( DocsWindow, VerifiedDocumentNodes )
{
	Threads::CallCoroutine ( [] {
		PositionTestSetup_c tSetup;
		CSphString sError;
		CSphDictSettings tSettings;
		tSettings.SetDictFormat ( DictFormat_e::CRC );

		auto pTok = Tokenizer::Detail::CreateUTF8Tokenizer();
		auto pDict = sphCreateDictionaryCRC ( tSettings, nullptr, pTok, "docs-window", false, 32, nullptr, sError );
		ASSERT_TRUE(pDict) << sError.cstr();
		tSetup.SetDict(pDict);

		auto pIndex = sphCreateIndexPhrase ( "docs-window", "unused" );
		tSetup.m_pIndex = pIndex.get();
		tSetup.m_pWarning = &sError;

		auto Check = [&] ( XQOperator_e eOp, DWORD uFields, int iTerms, int iExpected ) {
			XQLimitSpec_t tSpec;
			tSpec.m_bFieldSpec = true;
			tSpec.m_dFieldMask.Assign32(uFields);

			XQNode_t tRoot(tSpec);
			tRoot.SetOp(eOp);
			tRoot.m_iOpArg = 3;
			const char * dWords[] = { "alpha", "beta", "gamma", "delta" };
			for ( int i=0; i<iTerms; ++i )
				tRoot.AddDirtyWord ( { dWords[i], i+1 } );

			std::unique_ptr<ExtNode_i> pReference ( ExtNode_i::Create ( &tRoot, tSetup, false, nullptr ) );
			ASSERT_TRUE(pReference);

			if ( eOp==SPH_QUERY_PROXIMITY )
				EXPECT_FALSE ( pReference->GetMatchCapabilities({}).m_bNativeProbe );

			auto dExpected = ReadChunks(*pReference);
			ASSERT_EQ ( int(dExpected.size()), iExpected );

			if ( eOp==SPH_QUERY_PHRASE && !dExpected.empty() )
			{
				std::unique_ptr<ExtNode_i> pScored ( ExtNode_i::Create ( &tRoot, tSetup, true, nullptr ) );
				ASSERT_TRUE(pScored);
				EXPECT_FALSE ( pScored->GetMatchCapabilities({}).m_bNativeProbe );
				EXPECT_EQ ( ReadChunks(*pScored), dExpected );

				pReference->Reset(tSetup);

				auto fnDecline = [] ( ExtNode_i *, RowID_t ) -> std::optional<MatchProbeResult_t> { return std::nullopt; };
				auto pWindow = CreatePhraseWindow ( *pReference, {}, *pReference, { nullptr, fnDecline } );
				EXPECT_TRUE ( pWindow->Probe(dExpected.front()).m_bMatch );
				EXPECT_TRUE ( pWindow->Probe(dExpected.back()).m_bMatch );
			}

			// Start with an expired child deadline, then rebind to the same node without a timeout.
			tSetup.m_iMaxTimer = sph::MicroTimer()-10000;
			std::unique_ptr<ExtNode_i> pChild ( ExtNode_i::Create ( &tRoot, tSetup, false, nullptr ) );
			ASSERT_TRUE(pChild);

			ASSERT_TRUE ( pChild->BindWindow({}) );
			EXPECT_TRUE ( pChild->AdvanceTo(0).m_bStopped );
			EXPECT_TRUE ( pChild->WasStopped() );
			EXPECT_STREQ ( sError.cstr(), "query time exceeded max_query_time" );

			// A sibling sees the same stop, even if the deadline has since been cleared.
			tSetup.m_iMaxTimer = 0;
			EXPECT_TRUE ( pReference->WasStopped() );
			pChild->Reset(tSetup);
			EXPECT_TRUE ( pChild->WasStopped() );
			EXPECT_FALSE ( pChild->GetDocsChunk() );

			tSetup.m_tExecution.Reset();
			sError = "";
			pChild->Reset(tSetup);
			EXPECT_FALSE ( pChild->WasStopped() );
			ASSERT_TRUE ( pChild->BindWindow({}) );
			EXPECT_EQ ( pChild->AdvanceTo(0).m_tNext, dExpected.empty() ? INVALID_ROWID : dExpected.front() );

			std::vector<RowID_t> dActual;
			for ( RowID_t i=0; i<PositionTestQword_c::ROWS; i+=32 )
			{
				EXPECT_EQ ( pChild->Probe(i).m_bMatch, std::binary_search ( dExpected.begin(), dExpected.end(), i ) );

				MatchWindow_t tWindow { i, i, i+32 };
				RowID_t tRow;
				auto tRows = pChild->ReadRows ( tWindow, &tRow, 1 );
				ASSERT_FALSE ( tRows.m_bStopped );
				if ( tRows.m_iRows )
					dActual.push_back(tRow);

				DWORD uBits = 0;
				ASSERT_FALSE ( pChild->FillOr ( tWindow, &uBits ).m_bStopped );
				for ( int j=0; j<32; ++j )
					if ( uBits & (1U<<j) )
						dActual.push_back(i+j);
			}

			EXPECT_EQ ( dActual, dExpected );
		};

		Check ( SPH_QUERY_AND, 1, 1, 144 );
		Check ( SPH_QUERY_PHRASE, 1, 4, 48 );
		Check ( SPH_QUERY_PROXIMITY, 1, 2, 96 );
		Check ( SPH_QUERY_PHRASE, 2, 4, 48 );
		Check ( SPH_QUERY_PHRASE, 4, 4, 0 );
	} );
}


TEST ( DocsWindow, ExactPhraseProbe )
{
	Threads::CallCoroutine ( [] {
		PositionTestSetup_c tSetup;
		CSphQueryStats tStats;
		tSetup.m_pStats = &tStats;
		CSphString sError;
		CSphDictSettings tSettings;
		tSettings.SetDictFormat(DictFormat_e::CRC);

		auto pTok = Tokenizer::Detail::CreateUTF8Tokenizer();
		auto pDict = sphCreateDictionaryCRC ( tSettings, nullptr, pTok, "probe", false, 32, nullptr, sError );
		ASSERT_TRUE(pDict) << sError.cstr();
		tSetup.SetDict(pDict);

		auto pIndex = sphCreateIndexPhrase ( "probe", "unused" );
		tSetup.m_pIndex = pIndex.get();
		tSetup.m_pWarning = &sError;

		XQLimitSpec_t tSpec;
		tSpec.m_bFieldSpec = true;
		tSpec.m_dFieldMask.Assign32(1);

		XQNode_t tRoot(tSpec);
		tRoot.SetOp(SPH_QUERY_PHRASE);
		tRoot.AddDirtyWord ( { "alpha", 1 } );
		tRoot.AddDirtyWord ( { "beta", 2 } );
		for ( int iTerms : { 2, 4 } )
		{
			if ( iTerms==4 )
			{
				tRoot.AddDirtyWord ( { "gamma", 3 } );
				tRoot.AddDirtyWord ( { "delta", 4 } );
			}

			std::unique_ptr<ExtNode_i> pNode ( ExtNode_i::Create ( &tRoot, tSetup, false, nullptr ) );
			ASSERT_TRUE(pNode);

			const auto tCaps = pNode->GetMatchCapabilities({});
			EXPECT_TRUE ( tCaps.m_bNativeProbe );
			EXPECT_TRUE ( tCaps.m_bNativeFill );
			EXPECT_FALSE ( tCaps.m_bNativeRows );

			// Compare partial, pre-populated ranges across batch boundaries with the document adapter.
			std::unique_ptr<ExtNode_i> pReference ( ExtNode_i::Create ( &tRoot, tSetup, false, nullptr ) );
			auto pDocs = CreateDocsToWindowAdapter ( *pReference, {} );
			ASSERT_TRUE ( pNode->BindWindow({}) );

			RowID_t tStart = 0;
			for ( RowID_t tEnd : { 0U, 31U, 32U, 33U, 129U, 191U, 192U } )
			{
				MatchWindow_t tWindow { 0, tStart, tEnd };
				DWORD dActual[7], dExpected[7];
				std::fill_n ( dActual, 7, 0x01010101U );
				std::fill_n ( dExpected, 7, 0x01010101U );

				const auto tActual = pNode->FillOr ( tWindow, dActual );
				const auto tExpected = pDocs->FillOr ( tWindow, dExpected );
				EXPECT_EQ ( tActual.m_iRows, tExpected.m_iRows );
				EXPECT_EQ ( tActual.m_tNext, tExpected.m_tNext );
				EXPECT_FALSE ( tActual.m_bStopped );
				EXPECT_TRUE ( std::equal ( std::begin(dActual), std::end(dActual), std::begin(dExpected) ) );
				tStart = tEnd;
			}

			pNode->Reset(tSetup);

			// Cancellation during a fill must stop subsequent probes and reads too.
			int iChecks = 0;
			PostingWindowContext_c tContext { &iChecks, [] ( void * p ) { return ++*static_cast<int *>(p)<3; } };
			ASSERT_TRUE ( pNode->BindWindow(tContext) );

			DWORD dPartial[6] = {};
			EXPECT_TRUE ( pNode->FillOr ( { 0, 0, 192 }, dPartial ).m_bStopped );
			EXPECT_TRUE ( pNode->Probe(180).m_tState.m_bStopped );
			EXPECT_TRUE ( pNode->AdvanceTo(180).m_bStopped );
			tSetup.m_tExecution.Reset();
			pNode->Reset(tSetup);

			// A reversed phrase fails at row 1. The adapter verifies later rows too.
			tStats = {};
			auto pAdapter = CreateDocsToWindowAdapter ( *pNode, {} );
			EXPECT_FALSE ( pAdapter->Probe(1).m_bMatch );
			EXPECT_GT ( tStats.m_iFetchedDocs, 1U );
			pAdapter.reset();
			pNode->Reset(tSetup);

			tStats = {};
			ASSERT_TRUE ( pNode->BindWindow({}) );
			EXPECT_EQ ( pNode->Probe(1).m_tState.m_tNext, 2U );
			EXPECT_EQ ( tStats.m_iFetchedDocs, 1U );
			EXPECT_FALSE ( pNode->Probe(1).m_bMatch );
			EXPECT_EQ ( tStats.m_iFetchedDocs, 1U );

			// Row 3 is in the wrong field. No positions should be read there.
			DWORD uHits = tStats.m_iFetchedHits;
			EXPECT_EQ ( pNode->Probe(3).m_tState.m_tNext, 4U );
			EXPECT_EQ ( tStats.m_iFetchedHits, uHits );
			EXPECT_TRUE ( pNode->Probe(4).m_bMatch );
			EXPECT_TRUE ( pNode->Probe(4).m_bMatch );
			EXPECT_EQ ( tStats.m_iFetchedHits, uHits+iTerms );
			EXPECT_EQ ( pNode->AdvanceTo(4).m_tNext, 4U );

			RowID_t tRow;
			ASSERT_EQ ( pNode->ReadRows ( { 4, 4, 12 }, &tRow, 1 ).m_iRows, 1 );
			EXPECT_EQ ( tRow, 4U );
			uHits = tStats.m_iFetchedHits;
			EXPECT_TRUE ( pNode->Probe(8).m_bMatch );
			EXPECT_EQ ( tStats.m_iFetchedHits, uHits );

			DWORD uBits = 0;
			EXPECT_EQ ( pNode->FillOr ( { 8, 8, 16 }, &uBits ).m_iRows, 2 );
			EXPECT_EQ ( uBits, 17U );
			EXPECT_TRUE ( pNode->Probe(128).m_bMatch );
			EXPECT_EQ ( pNode->Probe(192).m_tState.m_tNext, INVALID_ROWID );
			EXPECT_FALSE ( pNode->Probe(INVALID_ROWID).m_bMatch );

			pNode->Reset(tSetup);
			pNode->SetRowidBoundaries ( { 8, 12 } );
			ASSERT_TRUE ( pNode->BindWindow({}) );
			EXPECT_EQ ( pNode->Probe(0).m_tState.m_tNext, 8U );
			EXPECT_TRUE ( pNode->Probe(12).m_bMatch );
			EXPECT_EQ ( pNode->Probe(13).m_tState.m_tNext, INVALID_ROWID );

			tSetup.m_iMaxTimer = sph::MicroTimer()-10000;
			pNode->Reset(tSetup);
			ASSERT_TRUE ( pNode->BindWindow({}) );
			EXPECT_TRUE ( pNode->Probe(12).m_tState.m_bStopped );
			EXPECT_TRUE ( pNode->Probe(12).m_tState.m_bStopped );
			tSetup.m_iMaxTimer = 0;
			tSetup.m_tExecution.Reset();

			pNode->Reset(tSetup);
			pNode->SetCollectHits();
			EXPECT_FALSE ( pNode->GetMatchCapabilities({}).m_bNativeProbe );
			EXPECT_FALSE ( pNode->GetMatchCapabilities({}).m_bNativeFill );
		}

		// A gap can overshoot several probe targets. Resume batching at the
		// first possible match even if it is in the next window.
		tSetup.m_dPhraseRows = { 1, 4096, 4097, INVALID_ROWID-1 };
		std::unique_ptr<ExtNode_i> pSparse ( ExtNode_i::Create ( &tRoot, tSetup, false, nullptr ) );
		ASSERT_TRUE(pSparse);
		ASSERT_TRUE ( pSparse->BindWindow({}) );
		EXPECT_EQ ( pSparse->Probe(2).m_tState.m_tNext, 4096U );
		EXPECT_EQ ( pSparse->Probe(4095).m_tState.m_tNext, 4096U );

		DWORD uBits = 0;
		EXPECT_EQ ( pSparse->FillOr ( { 4096, 4096, 4098 }, &uBits ).m_iRows, 2 );
		EXPECT_EQ ( uBits, 3U );
		EXPECT_TRUE ( pSparse->Probe(INVALID_ROWID-1).m_bMatch );
		EXPECT_FALSE ( pSparse->Probe(INVALID_ROWID).m_bMatch );

		// A fill retains every verified row past the exclusive end, even after a repeated probe.
		pSparse->Reset(tSetup);
		ASSERT_TRUE ( pSparse->BindWindow({}) );

		DWORD dBits[] = { 2, 0xabcdef };
		auto tFill = pSparse->FillOr ( { 0, 1, 32 }, dBits );
		EXPECT_EQ ( tFill.m_iRows, 1 );
		EXPECT_EQ ( tFill.m_tNext, 4096U );
		EXPECT_EQ ( dBits[0], 2U );
		EXPECT_EQ ( dBits[1], 0xabcdefU );

		const auto uHits = tStats.m_iFetchedHits;
		EXPECT_TRUE ( pSparse->Probe(4096).m_bMatch );
		EXPECT_TRUE ( pSparse->Probe(4096).m_bMatch );

		RowID_t dRows[2];
		ASSERT_EQ ( pSparse->ReadRows ( { 4096, 4096, 4098 }, dRows, 2 ).m_iRows, 2 );
		EXPECT_EQ ( dRows[0], 4096U );
		EXPECT_EQ ( dRows[1], 4097U );
		EXPECT_EQ ( tStats.m_iFetchedHits, uHits );

		uBits = 0;
		tFill = pSparse->FillOr ( { INVALID_ROWID-2, INVALID_ROWID-1, uint64_t(INVALID_ROWID)+1 }, &uBits );
		EXPECT_EQ ( uBits, 2U );
		EXPECT_EQ ( tFill.m_iRows, 1 );
		EXPECT_EQ ( tFill.m_tNext, INVALID_ROWID );

		// Exercise repeated terms, a full candidate batch and several refills.
		tSetup.m_dPhraseRows.clear();
		for ( RowID_t i=0; i<128; ++i )
			tSetup.m_dPhraseRows.push_back(i);

		for ( int iTerms : { 3, 8 } )
		{
			XQNode_t tRepeated(tSpec);
			tRepeated.SetOp(SPH_QUERY_PHRASE);
			for ( int i=0; i<iTerms; ++i )
				tRepeated.AddDirtyWord ( { i%2 ? "alpha" : "beta", i+1 } );

			std::unique_ptr<ExtNode_i> pRepeated ( ExtNode_i::Create ( &tRepeated, tSetup, false, nullptr ) );
			ASSERT_TRUE(pRepeated);
			ASSERT_TRUE ( pRepeated->GetMatchCapabilities({}).m_bNativeFill );
			ASSERT_TRUE ( pRepeated->BindWindow({}) );

			DWORD dRange[4] = {};
			EXPECT_EQ ( pRepeated->FillOr ( { 0, 3, 125 }, dRange ).m_iRows, 122 );
			EXPECT_EQ ( dRange[0], 0xfffffff8U );
			EXPECT_EQ ( dRange[3], 0x1fffffffU );
			EXPECT_TRUE ( pRepeated->Probe(125).m_bMatch );
		}
	} );
}


TEST ( WindowCount, BufferedUnionHintsResetAndBounds )
{
	Threads::CallCoroutine ( [] {
		WindowTestSetup_c tSetup;
		CSphString sError;
		CSphDictSettings tDictSettings;
		tDictSettings.SetDictFormat ( DictFormat_e::CRC );
		auto pTok = Tokenizer::Detail::CreateUTF8Tokenizer();
		auto pDict = sphCreateDictionaryCRC ( tDictSettings, nullptr, pTok, "window-test", false, 32, nullptr, sError );
		ASSERT_TRUE ( pDict ) << sError.cstr();
		tSetup.SetDict ( pDict );
		auto pIndex = sphCreateIndexPhrase ( "window-test", "unused-window-index" );
		tSetup.m_pIndex = pIndex.get();

		std::set<RowID_t> dExpected;
		for ( RowID_t i=0; i<10000; ++i )
		{
			if ( i%3==0 ) tSetup.m_dAlpha.push_back ( { i, i%5 ? DWORD(1) : DWORD(2), 1, 0 } );
			if ( i%7==0 ) tSetup.m_dBeta.push_back ( { i, 1, 1, 0 } );
			if ( (i%3==0 && i%5!=0) || i%7==0 ) dExpected.insert(i);
		}
		for ( RowID_t i : { RowID_t(65536), INVALID_ROWID-2, INVALID_ROWID-1 } )
		{
			tSetup.m_dAlpha.push_back ( { i, 1, 1, 0 } );
			dExpected.insert(i);
		}
		XQLimitSpec_t tSpec;
		tSpec.m_bFieldSpec = true;
		tSpec.m_dFieldMask.UnsetAll();
		tSpec.m_dFieldMask.Set(0);
		XQNode_t tRoot ( tSpec );
		tRoot.SetOp ( SPH_QUERY_OR );
		tRoot.AddDirtyWord ( { "alpha", 1 } );
		tRoot.AddDirtyWord ( { "beta", 2 } );
		tRoot.AddDirtyWord ( { "alpha", 3 } );
		tRoot.AddDirtyWord ( { "absent", 4 } );
		std::unique_ptr<QueryNode_i> pNode ( CreateWindowOrCountNode ( &tRoot, tSetup, nullptr ) );
		ASSERT_TRUE ( pNode );
		ASSERT_TRUE ( pNode->GetCountWindows() );
		const std::vector<RowID_t> dAll ( dExpected.begin(), dExpected.end() );
		EXPECT_EQ ( ReadWindows ( *pNode ), dAll );

		// EOF must not destroy dictionary statistics, including repeated terms.
		ExtQwordsHash_t hWords;
		pNode->GetQwords ( hWords );
		ASSERT_TRUE ( hWords("alpha") );
		EXPECT_EQ ( hWords["alpha"].m_iDocs, tSetup.m_dAlpha.size() );
		EXPECT_EQ ( hWords["alpha"].m_iQueryPos, 1 );

		auto pAdapter = CreateWindowDocsAdapter ( std::move(pNode) );
		EXPECT_EQ ( pAdapter->GetCountWindows(), nullptr );
		pAdapter->Reset ( tSetup );
		EXPECT_EQ ( ReadChunks ( *pAdapter ), dAll );
		for ( RowID_t tHint : { RowID_t(31), RowID_t(127), RowID_t(4095), RowID_t(4096), RowID_t(8193), INVALID_ROWID-1, INVALID_ROWID } )
		{
			pAdapter->Reset ( tSetup );
			ASSERT_TRUE ( pAdapter->GetDocsChunk() ); // retained window and lookahead batches
			pAdapter->HintRowID ( tHint );
			const RowID_t tFloor = Max ( tHint, dAll[MAX_BLOCK_DOCS-2]+1 );
			EXPECT_EQ ( ReadChunks ( *pAdapter ), std::vector<RowID_t> ( dExpected.lower_bound(tFloor), dExpected.end() ) );
		}

		pNode = pAdapter->ReleaseSource();

		pNode->Reset ( tSetup );
		RowIdBoundaries_t tBounds { 127, 4096 };
		pNode->SetRowidBoundaries ( tBounds );
		const std::vector<RowID_t> dBounded ( dExpected.lower_bound(127), dExpected.upper_bound(4096) );
		EXPECT_EQ ( ReadWindows ( *pNode ), dBounded );
		pNode->Reset ( tSetup );
		EXPECT_EQ ( ReadWindows ( *pNode ), dBounded );

		// A real pseudo-FT wrapper must intersect through the chunk adapter,
		// not expose the unfiltered root's bitmap to CountDocs.
		WindowTestIterator_c tIterator;
		std::vector<RowID_t> dIntersection;
		for ( RowID_t i=0; i<10000; i+=13 )
		{
			tIterator.m_dRows.push_back(i);
			if ( dExpected.count(i) ) dIntersection.push_back(i);
		}
		std::unique_ptr<QueryNode_i> pWrappedNode ( CreateWindowOrCountNode ( &tRoot, tSetup, nullptr ) );
		auto pWrapper = CreatePseudoFTNode ( CreateWindowDocsAdapter ( std::move(pWrappedNode) ).release(), &tIterator );
		EXPECT_EQ ( pWrapper->GetCountWindows(), nullptr );
		EXPECT_EQ ( ReadChunks ( *pWrapper ), dIntersection );

		// Unsupported operators must fall back before creating/consuming readers.
		tRoot.SetOp ( SPH_QUERY_AND );
		EXPECT_EQ ( CreateWindowOrCountNode ( &tRoot, tSetup, nullptr ), nullptr );
		tRoot.SetOp ( SPH_QUERY_OR );
		tRoot.WithWord ( 0, [] ( XQKeyword_t & tWord ) { tWord.m_bFieldStart = true; } );
		EXPECT_EQ ( CreateWindowOrCountNode ( &tRoot, tSetup, nullptr ), nullptr );
		tRoot.ResetWords();
		for ( int i=0; i<32; ++i ) tRoot.AddDirtyWord ( { "absent", i+1 } );
		std::unique_ptr<QueryNode_i> pEmpty ( CreateWindowOrCountNode ( &tRoot, tSetup, nullptr ) );
		ASSERT_TRUE ( pEmpty );
		EXPECT_TRUE ( ReadWindows ( *pEmpty ).empty() );
		tRoot.AddDirtyWord ( { "absent", 33 } );
		EXPECT_EQ ( CreateWindowOrCountNode ( &tRoot, tSetup, nullptr ), nullptr );

		tRoot.ResetWords();
		tRoot.AddDirtyWord ( { "alpha", 1 } );
		tRoot.AddDirtyWord ( { "beta", 2 } );
		tSetup.m_pWarning = &sError;
		tSetup.m_iMaxTimer = sph::MicroTimer()-10000;
		std::unique_ptr<QueryNode_i> pExpired ( CreateWindowOrCountNode ( &tRoot, tSetup, nullptr ) );
		ASSERT_TRUE ( pExpired );
		EXPECT_TRUE ( ReadWindows ( *pExpired ).empty() );
		EXPECT_STREQ ( sError.cstr(), "query time exceeded max_query_time" );
	} );
}

TEST ( WindowCount, PackedExpansionUnionsUnorderedDoclists )
{
	Threads::CallCoroutine ( [] {
		WindowTestSetup_c tSetup;
		CSphString sError;
		CSphDictSettings tDictSettings;
		tDictSettings.SetDictFormat ( DictFormat_e::CRC );

		auto pTok = Tokenizer::Detail::CreateUTF8Tokenizer();
		auto pDict = sphCreateDictionaryCRC ( tDictSettings, nullptr, pTok, "packed-or", false, 32, nullptr, sError );
		ASSERT_TRUE(pDict) << sError.cstr();
		tSetup.SetDict(pDict);

		auto pIndex = sphCreateIndexPhrase ( "packed-or", "unused-window-index" );
		tSetup.m_pIndex = pIndex.get();
		tSetup.m_dAlpha = { { 1, 1 }, { 4096, 1 }, { 5000, 2 } };
		// Two doclists in one payload. Row 4095 passes the field check only in the second.
		tSetup.m_dBeta = { { 3, 1 }, { 4095, 2 }, { 4096, 1 }, { 9000, 1 },
			{ 2, 2 }, { 3, 1 }, { 4095, 1 }, { INVALID_ROWID-1, 1 } };

		ISphSubstringPayload tPayload;
		XQLimitSpec_t tSpec;
		tSpec.m_bFieldSpec = true;
		tSpec.m_dFieldMask.Assign32(1);

		XQNode_t tRoot(tSpec);
		tRoot.SetOp(SPH_QUERY_OR);
		for ( const char * sWord : { "alpha", "beta" } )
		{
			XQKeyword_t tWord ( sWord, 1 );
			tWord.m_bExpanded = true;
			if ( tWord.m_sWord=="beta" )
				tWord.m_pPayload = &tPayload;

			auto * pLeaf = new XQNode_t(tSpec);
			pLeaf->AddDirtyWord(tWord);
			tRoot.AddNewChild(pLeaf);
		}

		std::unique_ptr<QueryNode_i> pNode ( CreateWindowOrCountNode ( &tRoot, tSetup, nullptr ) );
		ASSERT_TRUE(pNode);
		const std::vector<RowID_t> dExpected { 1, 3, 4095, 4096, 9000, INVALID_ROWID-1 };
		EXPECT_EQ ( ReadWindows(*pNode), dExpected );

		ExtQwordsHash_t hWords;
		pNode->GetQwords(hWords);
		ASSERT_TRUE ( hWords("beta") );
		EXPECT_TRUE ( hWords["beta"].m_bExpanded );
		EXPECT_EQ ( hWords["beta"].m_iDocs, 5 );

		tSetup.m_dBeta = { { 4097, 1 }, { 5, 1 }, { 4096, 2 } };
		pNode->Reset(tSetup);
		pNode->SetRowidBoundaries ( { 5, 4097 } );
		EXPECT_EQ ( ReadWindows(*pNode), ( std::vector<RowID_t> { 5, 4096, 4097 } ) );

		tRoot.dChildren()[0]->WithWords ( [] ( auto & dWords ) { dWords[0].m_bExpanded = false; } );
		pNode.reset ( CreateWindowOrCountNode ( &tRoot, tSetup, nullptr ) );
		ASSERT_TRUE(pNode);
		EXPECT_EQ ( ReadWindows(*pNode), ( std::vector<RowID_t> { 1, 5, 4096, 4097 } ) );
	} );
}


TEST ( WindowCount, SingleClauseRowsMixedWithBitmaps )
{
	Threads::CallCoroutine ( [] {
		WindowTestSetup_c tSetup;
		CSphString sError;
		CSphDictSettings tDictSettings;
		tDictSettings.SetDictFormat ( DictFormat_e::CRC );
		auto pTok = Tokenizer::Detail::CreateUTF8Tokenizer();
		auto pDict = sphCreateDictionaryCRC ( tDictSettings, nullptr, pTok, "window-single-test", false, 32, nullptr, sError );
		ASSERT_TRUE(pDict) << sError.cstr();
		tSetup.SetDict(pDict);
		auto pIndex = sphCreateIndexPhrase ( "window-single-test", "unused-window-index" );
		tSetup.m_pIndex = pIndex.get();
		std::set<RowID_t> dExpected;
		auto Add = [&] ( Docs_t & dDocs, RowID_t tRow, DWORD uFields ) {
			dDocs.push_back ( { tRow, uFields, 1, 0 } );
			if ( uFields&1 ) dExpected.insert(tRow);
		};
		for ( RowID_t i=0; i<600; ++i )
		{
			Add ( tSetup.m_dAlpha, i, i%5 ? DWORD(1) : DWORD(2) );
			if ( i==127 ) Add ( tSetup.m_dAlpha, i, 1 ); // duplicate across a decode boundary
		}
		for ( RowID_t i=4096; i<4200; ++i )
		{
			Add ( tSetup.m_dAlpha, i, 1 );
			Add ( tSetup.m_dBeta, i+32, 1 );
		}
		for ( RowID_t i=8192; i<8400; ++i ) Add ( tSetup.m_dBeta, i, 1 );
		for ( RowID_t i=12288; i<12500; ++i ) Add ( tSetup.m_dAlpha, i, 2 ); // filtered-empty window
		for ( RowID_t i : { RowID_t(65536), INVALID_ROWID-2, INVALID_ROWID-1 } ) Add ( tSetup.m_dAlpha, i, 1 );

		XQLimitSpec_t tSpec;
		tSpec.m_bFieldSpec = true;
		tSpec.m_dFieldMask.UnsetAll();
		tSpec.m_dFieldMask.Set(0);
		XQNode_t tRoot(tSpec);
		tRoot.SetOp(SPH_QUERY_OR);
		tRoot.AddDirtyWord ( { "alpha", 1 } );
		tRoot.AddDirtyWord ( { "beta", 2 } );
		tRoot.AddDirtyWord ( { "absent", 3 } );
		std::unique_ptr<QueryNode_i> pNode ( CreateWindowOrCountNode ( &tRoot, tSetup, nullptr ) );
		ASSERT_TRUE(pNode);
		const std::vector<RowID_t> dAll ( dExpected.begin(), dExpected.end() );
		EXPECT_EQ ( ReadWindows(*pNode), dAll );
		pNode->Reset(tSetup);
		auto * pWindow = pNode->GetCountWindows()->NextWindow();
		ASSERT_TRUE(pWindow);
		ASSERT_NE ( pWindow->m_pRows, nullptr );
		EXPECT_EQ ( pWindow->m_iRows, 128 );
		std::fill ( std::begin(pWindow->m_dBits), std::end(pWindow->m_dBits), 0xa5a5a5a5 );
		pWindow = pNode->GetCountWindows()->NextWindow();
		ASSERT_TRUE(pWindow);
		ASSERT_NE ( pWindow->m_pRows, nullptr );
		for ( auto u : pWindow->m_dBits ) EXPECT_EQ ( u, 0xa5a5a5a5u ); // no bitmap work
		int iBitmaps = 0;
		while ( ( pWindow = pNode->GetCountWindows()->NextWindow() ) )
			if ( !pWindow->m_pRows )
			{
				++iBitmaps;
				EXPECT_EQ ( pWindow->m_tBase, 4096u );
			}
		EXPECT_EQ ( iBitmaps, 1 );

		auto pAdapter = CreateWindowDocsAdapter ( std::move(pNode) );
		pAdapter->Reset(tSetup);
		EXPECT_EQ ( ReadChunks(*pAdapter), dAll );
		for ( RowID_t tHint : { RowID_t(31), RowID_t(127), RowID_t(128), RowID_t(511), RowID_t(4096), RowID_t(8193), INVALID_ROWID-1, INVALID_ROWID } )
		{
			pAdapter->Reset(tSetup);
			ASSERT_TRUE ( pAdapter->GetDocsChunk() );
			pAdapter->HintRowID(tHint);
			const RowID_t tFloor = Max ( tHint, dAll[MAX_BLOCK_DOCS-2]+1 );
			EXPECT_EQ ( ReadChunks(*pAdapter), std::vector<RowID_t> ( dExpected.lower_bound(tFloor), dExpected.end() ) );
		}
		pNode = pAdapter->ReleaseSource();

		pNode->Reset(tSetup);
		pNode->SetRowidBoundaries ( { 127, 8300 } );
		const std::vector<RowID_t> dBounded ( dExpected.lower_bound(127), dExpected.upper_bound(8300) );
		EXPECT_EQ ( ReadWindows(*pNode), dBounded );
		pNode->Reset(tSetup);
		pAdapter = CreateWindowDocsAdapter ( std::move(pNode) );
		EXPECT_EQ ( ReadChunks(*pAdapter), dBounded );

		WindowTestIterator_c tIterator;
		std::vector<RowID_t> dIntersection;
		for ( RowID_t i=0; i<13000; i+=13 )
		{
			tIterator.m_dRows.push_back(i);
			if ( dExpected.count(i) ) dIntersection.push_back(i);
		}
		std::unique_ptr<QueryNode_i> pUnwrapped ( CreateWindowOrCountNode ( &tRoot, tSetup, nullptr ) );
		auto pWrapper = CreatePseudoFTNode ( CreateWindowDocsAdapter ( std::move(pUnwrapped) ).release(), &tIterator );
		EXPECT_EQ ( pWrapper->GetCountWindows(), nullptr );
		EXPECT_EQ ( ReadChunks(*pWrapper), dIntersection );
	} );
}


TEST ( PostingWindow, AdvanceWithinDecodedLeaf )
{
	// Exercise full groups, short tails and unsigned comparisons across the sign bit.
	for ( uint32_t uBase : { 0u, 0x7ffffff0u, 0xffffffc0u } )
	{
		uint32_t dRows[19];
		for ( int i=0; i<19; ++i )
			dRows[i] = uBase+3*i;

		DecodedPostingRows_t tRows;
		tRows.m_pRows = dRows;
		for ( int iEnd=1; iEnd<=19; ++iEnd )
		{
			tRows.m_iEnd = iEnd;
			for ( int i=0; i<iEnd; ++i )
				for ( RowID_t tTarget=uBase; tTarget<=dRows[iEnd-1]; ++tTarget )
				{
					const auto * pFound = std::lower_bound ( dRows+i, dRows+iEnd, tTarget );
					ASSERT_EQ ( tRows.AdvanceTo ( i, tTarget ), pFound-dRows );
				}
		}
	}
}


TEST ( PostingWindow, SharedCursorProbeRowsAndBitmap )
{
	Docs_t dDocs;
	for ( RowID_t i=0; i<300; ++i )
	{
		dDocs.push_back ( { i, i%5 ? DWORD(1) : DWORD(2), 1, 0 } );
		if ( i==127 ) dDocs.push_back ( { i, 1, 1, 0 } );
	}
	dDocs.push_back ( { 4096, 1, 1, 0 } );
	dDocs.push_back ( { 9000, 1, 1, 0 } );
	WindowTestQword_c tWord(dDocs);
	tWord.m_iDocs = int(dDocs.size());
	CSphQueryStats tStats;
	auto p = CreateBufferedPostingWindow ( tWord, 1, { nullptr, nullptr, &tStats } );
	EXPECT_EQ ( p->AdvanceTo(0).m_tNext, 0u ); // conservative candidate, wrong field
	auto tProbe = p->Probe(0);
	EXPECT_FALSE ( tProbe.m_bMatch );
	EXPECT_EQ ( tProbe.m_tState.m_tNext, 1u );
	EXPECT_TRUE ( p->Probe(1).m_bMatch );
	EXPECT_TRUE ( p->Probe(1).m_bMatch ); // successful probes retain their row
	EXPECT_EQ ( tWord.m_iBatchCalls, 1 );
	EXPECT_EQ ( tWord.m_iHintCalls, 0 );

	RowID_t dRows[17];
	auto tRows = p->ReadRows ( { 0, 1, 4096 }, dRows, 17 );
	ASSERT_EQ ( tRows.m_iRows, 17 );
	EXPECT_EQ ( dRows[0], 1u );
	EXPECT_EQ ( dRows[16], 21u );
	EXPECT_EQ ( tRows.m_tNext, 22u );
	EXPECT_TRUE ( p->Probe(22).m_bMatch );
	EXPECT_EQ ( p->AdvanceTo(127).m_tNext, 127u );
	EXPECT_EQ ( tWord.m_iHintCalls, 0 ); // retained batch; never seek underlying qword
	tRows = p->ReadRows ( { 0, 127, 4096 }, dRows, 1 );
	ASSERT_EQ ( tRows.m_iRows, 1 );
	EXPECT_EQ ( dRows[0], 127u );
	EXPECT_EQ ( tRows.m_tNext, 128u ); // duplicate straddles the refill boundary

	DWORD dBits[MatchWindow_t::WORDS] = {};
	dBits[0] = 1; // FillOr preserves existing bits
	auto tFill = p->FillOr ( { 0, 128, 4096 }, dBits );
	EXPECT_FALSE ( tFill.m_bStopped );
	EXPECT_EQ ( tFill.m_tNext, 4096u );
	int iExpected = 0;
	for ( int i=0; i<MatchWindow_t::ROWS; ++i )
	{
		const bool bExpected = i==0 || (i>=128 && i<300 && i%5!=0);
		EXPECT_EQ ( (dBits[i>>5] & (DWORD(1)<<(i&31)))!=0, bExpected ) << i;
		if ( i>=128 && bExpected ) ++iExpected;
	}
	EXPECT_EQ ( tFill.m_iRows, iExpected );
	EXPECT_TRUE ( p->Probe(4096).m_bMatch ); // FillOr did not consume the boundary
	tRows = p->ReadRows ( { 4096, 4096, 8192 }, dRows, 17 );
	EXPECT_EQ ( tRows.m_iRows, 1 );
	EXPECT_EQ ( dRows[0], 4096u );
	EXPECT_EQ ( tRows.m_tNext, 9000u );
	std::fill ( std::begin(dBits), std::end(dBits), 0 );
	tFill = p->FillOr ( { 8192, 8192, 12288 }, dBits );
	EXPECT_EQ ( tFill.m_iRows, 1 );
	EXPECT_EQ ( tFill.m_tNext, INVALID_ROWID );
	EXPECT_FALSE ( p->Probe(10000).m_bMatch );
	EXPECT_EQ ( tStats.m_iFetchedDocs, dDocs.size() );
	EXPECT_EQ ( tWord.m_iDocs, dDocs.size() ); // EOF does not overwrite metadata

	tWord.Reset();
	tWord.m_iDocs = int(dDocs.size());
	p->Reset ( true, {} );
	EXPECT_EQ ( p->AdvanceTo(200).m_tNext, 200u );
	EXPECT_EQ ( tWord.m_iHintCalls, 1 ); // new target beyond any retained postings
	EXPECT_FALSE ( p->Probe(200).m_bMatch );
	EXPECT_TRUE ( p->Probe(201).m_bMatch );
}

TEST ( PostingWindow, RowCapacityAtBatchBoundaryRetainsLookahead )
{
	for ( int iDocs : { 128, 129, 256, 300 } )
	{
		SCOPED_TRACE(iDocs);
		Docs_t dDocs;
		for ( RowID_t i=0; i<RowID_t(iDocs); ++i )
			dDocs.push_back ( { i, 1, 1, 0 } );
		WindowTestQword_c tWord(dDocs);
		tWord.m_iDocs = iDocs;
		auto p = CreateBufferedPostingWindow ( tWord, 1, {} );

		RowID_t dRows[128];
		int iConsumed = 0;
		while ( iConsumed<iDocs )
		{
			const auto tRows = p->ReadRows ( { 0, 0, 4096 }, dRows, 128 );
			const int iExpected = std::min ( 128, iDocs-iConsumed );
			ASSERT_EQ ( tRows.m_iRows, iExpected );
			EXPECT_FALSE ( tRows.m_bStopped );
			for ( int i=0; i<iExpected; ++i )
				EXPECT_EQ ( dRows[i], RowID_t(iConsumed+i) );
			iConsumed += iExpected;
			EXPECT_EQ ( tRows.m_tNext, iConsumed<iDocs ? RowID_t(iConsumed) : INVALID_ROWID );
		}
		EXPECT_EQ ( p->ReadRows ( { 0, 0, 4096 }, dRows, 128 ).m_iRows, 0 );
	}
}

TEST ( PostingWindow, BoundsEmptyAndInterruption )
{
	Docs_t dDocs;
	for ( RowID_t i=0; i<300; ++i ) dDocs.push_back ( { i, 1, 1, 0 } );
	dDocs.push_back ( { INVALID_ROWID-1, 1, 1, 0 } );
	WindowTestQword_c tWord(dDocs);
	tWord.m_iDocs = int(dDocs.size());
	int iChecks = 0;
	PostingWindowContext_c tContext { &iChecks, [] ( void * p ) { return ++*static_cast<int *>(p)<3; }, nullptr };
	auto p = CreateBufferedPostingWindow ( tWord, 1, tContext );
	DWORD dBits[MatchWindow_t::WORDS] = {};
	auto tFill = p->FillOr ( { 0, 0, 4096 }, dBits );
	EXPECT_TRUE ( tFill.m_bStopped ); // stop before the second decode batch
	EXPECT_EQ ( tFill.m_iRows, 128 );
	EXPECT_EQ ( tWord.m_iBatchCalls, 1 );
	EXPECT_TRUE ( p->AdvanceTo(4096).m_bStopped ); // sticky until reset
	EXPECT_TRUE ( p->Probe(4096).m_tState.m_bStopped );
	RowID_t tRow;
	EXPECT_TRUE ( p->ReadRows ( { 4096, 4096, 8192 }, &tRow, 1 ).m_bStopped );
	EXPECT_EQ ( tWord.m_iBatchCalls, 1 );

	tWord.Reset();
	tWord.m_iDocs = int(dDocs.size());
	p->Reset ( true, {} );
	std::fill ( std::begin(dBits), std::end(dBits), 0 );
	tFill = p->FillOr ( { 0, 127, 129 }, dBits );
	EXPECT_EQ ( tFill.m_iRows, 2 );
	EXPECT_EQ ( tFill.m_tNext, 129u );
	EXPECT_EQ ( dBits[3], 0x80000000u );
	EXPECT_EQ ( dBits[4], 1u );
	EXPECT_EQ ( p->ReadRows ( { 0, 129, 129 }, &tRow, 1 ).m_iRows, 0 );
	EXPECT_EQ ( p->AdvanceTo(INVALID_ROWID-1).m_tNext, INVALID_ROWID-1 );
	auto tRows = p->ReadRows ( { INVALID_ROWID-4095, INVALID_ROWID-1, uint64_t(INVALID_ROWID)+1 }, &tRow, 1 );
	EXPECT_EQ ( tRows.m_iRows, 1 );
	EXPECT_EQ ( tRow, INVALID_ROWID-1 );
	EXPECT_EQ ( tRows.m_tNext, INVALID_ROWID );
	EXPECT_FALSE ( tRows.m_bStopped );

	tWord.Reset();
	p->Reset ( false, {} );
	const int iCalls = tWord.m_iBatchCalls;
	EXPECT_EQ ( p->AdvanceTo(0).m_tNext, INVALID_ROWID );
	EXPECT_EQ ( p->FillOr ( { 0, 0, 4096 }, dBits ).m_iRows, 0 );
	EXPECT_FALSE ( p->Probe(0).m_bMatch );
	EXPECT_EQ ( tWord.m_iBatchCalls, iCalls );
}

TEST ( PostingWindow, FillAndMatchesMembership )
{
	const MatchWindow_t dWindows[] = {
		{ 0, 0, 4096 }, { 4096, 4101, 8190 }, { 17, 48, 1049 },
		{ INVALID_ROWID-4095, INVALID_ROWID-2049, uint64_t(INVALID_ROWID)+1 }, { 100, 100, 100 }
	};
	for ( const auto & tWindow : dWindows )
		for ( int iCase=0; iCase<8; ++iCase )
		{
			SCOPED_TRACE ( ::testing::Message() << tWindow.m_tBase << ":" << iCase );
			Docs_t dDocs;
			std::set<RowID_t> dMatching;
			DWORD uRandom = 17+iCase;
			for ( int i=0; i<MatchWindow_t::ROWS; ++i )
			{
				const uint64_t uRow = uint64_t(tWindow.m_tBase)+i;
				if ( uRow>=INVALID_ROWID )
					break;

				uRandom = uRandom*1664525u+1013904223u;
				if ( iCase==1 || (iCase>2 && (uRandom>>16)%8<DWORD(iCase-2)) )
					continue;

				const DWORD uFields = iCase==2 || i%5==0 ? 2 : 1;
				dDocs.push_back ( { RowID_t(uRow), uFields, 1, 0 } );
				if ( uFields==1 )
					dMatching.insert ( RowID_t(uRow) );

				if ( i%127==0 )
				{
					const DWORD uDuplicateFields = iCase==2 ? 2 : 1;
					dDocs.push_back ( { RowID_t(uRow), uDuplicateFields, 1, 0 } );
					if ( uDuplicateFields==1 )
						dMatching.insert ( RowID_t(uRow) );
				}
			}

			WindowTestQword_c tWord(dDocs);
			tWord.m_iDocs = int(dDocs.size());
			auto p = CreateBufferedPostingWindow ( tWord, 1, {} );
			const int iWords = int ( (tWindow.m_uEnd-tWindow.m_tBase+31)/32 );
			std::vector<DWORD> dBits ( iWords+2, 0 );
			dBits.front() = 0xdeadbeefu;
			dBits.back() = 0xa5a5a5a5u;
			for ( int i=0; i<iWords*32; ++i )
				if ( iCase!=3 && (i+iCase)%3!=0 )
					dBits[1+(i>>5)] |= DWORD(1)<<(i&31);

			const auto dBefore = dBits;
			const auto tFill = p->FillAnd ( tWindow, dBits.data()+1 );
			EXPECT_FALSE ( tFill.m_bStopped );
			int iExpected = 0;
			for ( int i=0; i<iWords*32; ++i )
			{
				const uint64_t uRow = uint64_t(tWindow.m_tBase)+i;
				const bool bExpected = (dBefore[1+(i>>5)] & (DWORD(1)<<(i&31))) && uRow>=tWindow.m_tMin
					&& uRow<tWindow.m_uEnd && uRow<INVALID_ROWID && dMatching.count ( RowID_t(uRow) );
				EXPECT_EQ ( (dBits[1+(i>>5)] & (DWORD(1)<<(i&31)))!=0, bExpected ) << i;
				iExpected += bExpected;
			}
			EXPECT_EQ ( tFill.m_iRows, iExpected );
			EXPECT_EQ ( dBits.front(), dBefore.front() );
			EXPECT_EQ ( dBits.back(), dBefore.back() );
			const auto tNext = std::lower_bound ( dDocs.begin(), dDocs.end(), tWindow.m_uEnd,
				[] ( const QwordDoc_t & tDoc, uint64_t uEnd ) { return tDoc.m_tRowID<uEnd; } );
			EXPECT_EQ ( tFill.m_tNext, tNext==dDocs.end() ? INVALID_ROWID : tNext->m_tRowID );
		}
}

TEST ( PostingWindow, FillAndRetainsSharedCursorState )
{
	const Docs_t dDocs { { 5, 1, 1, 0 }, { 31, 2, 1, 0 }, { 31, 1, 1, 0 }, { 31, 1, 1, 0 },
		{ 32, 1, 1, 0 }, { 128, 1, 1, 0 }, { 4096, 1, 1, 0 }, { 9000, 1, 1, 0 } };
	WindowTestQword_c tWord(dDocs);
	tWord.m_iDocs = int(dDocs.size());
	auto p = CreateBufferedPostingWindow ( tWord, 1, {} );
	EXPECT_EQ ( p->FillAnd ( { 0, 0, 0 }, nullptr ).m_tNext, 5u );
	EXPECT_TRUE ( p->Probe(5).m_bMatch );
	RowID_t tRow;
	EXPECT_EQ ( p->ReadRows ( { 0, 0, 4096 }, &tRow, 1 ).m_iRows, 1 );
	EXPECT_EQ ( tRow, 5u );
	DWORD dBits[MatchWindow_t::WORDS];
	std::fill ( std::begin(dBits), std::end(dBits), ~DWORD(0) );
	auto tFill = p->FillAnd ( { 0, 0, 4096 }, dBits );
	EXPECT_EQ ( tFill.m_iRows, 3 );
	EXPECT_EQ ( tFill.m_tNext, 4096u );
	EXPECT_EQ ( dBits[0], DWORD(1)<<31 );
	EXPECT_EQ ( dBits[1], 1u );
	EXPECT_EQ ( dBits[4], 1u );
	EXPECT_TRUE ( p->Probe(4096).m_bMatch );
	std::fill ( std::begin(dBits), std::end(dBits), ~DWORD(0) );
	tFill = p->FillAnd ( { 4096, 4096, 8192 }, dBits );
	EXPECT_EQ ( tFill.m_iRows, 1 );
	EXPECT_EQ ( tFill.m_tNext, 9000u );
	EXPECT_EQ ( p->ReadRows ( { 8192, 8192, 12288 }, &tRow, 1 ).m_tNext, INVALID_ROWID );
	EXPECT_EQ ( tRow, 9000u );
	tWord.Reset();
	p->Reset ( true, {} );
	std::fill ( std::begin(dBits), std::end(dBits), ~DWORD(0) );
	tFill = p->FillAnd ( { 0, 0, 32 }, dBits );
	EXPECT_EQ ( tFill.m_iRows, 2 );
	EXPECT_EQ ( tFill.m_tNext, 32u );
	EXPECT_EQ ( dBits[0], (DWORD(1)<<5) | (DWORD(1)<<31) );
	EXPECT_EQ ( dBits[1], ~DWORD(0) ); // no padding or whole-window storage required
}

TEST ( PostingWindow, FillAndInterruption )
{
	Docs_t dDocs;
	for ( RowID_t i=0; i<300; ++i )
		dDocs.push_back ( { i, 1, 1, 0 } );

	for ( int iStop : { 1, 3, 4 } )
	{
		WindowTestQword_c tWord(dDocs);
		tWord.m_iDocs = int(dDocs.size());
		struct Context_t { int m_iChecks; int m_iStop; } tContext { 0, iStop };
		auto p = CreateBufferedPostingWindow ( tWord, 1, { &tContext, [] ( void * pContext ) {
			auto & t = *static_cast<Context_t *>(pContext);
			return ++t.m_iChecks<t.m_iStop;
		}, nullptr } );
		DWORD dBits[MatchWindow_t::WORDS];
		std::fill ( std::begin(dBits), std::end(dBits), 0x55555555u );
		const auto tFill = p->FillAnd ( { 0, 0, 4096 }, dBits );
		const int iConsumed = iStop==1 ? 0 : (iStop-2)*128;
		EXPECT_TRUE ( tFill.m_bStopped );
		EXPECT_EQ ( tFill.m_iRows, iConsumed/2 );
		for ( int i=0; i<MatchWindow_t::ROWS; ++i )
			EXPECT_EQ ( (dBits[i>>5] & (DWORD(1)<<(i&31)))!=0, i<iConsumed && i%2==0 );

		EXPECT_EQ ( tWord.m_iBatchCalls, iConsumed/128 );
		EXPECT_TRUE ( p->Probe(299).m_tState.m_bStopped );
		EXPECT_EQ ( tWord.m_iBatchCalls, iConsumed/128 );
	}
}

TEST ( WindowCount, DeadMapPartialWindow )
{
	const CSphString sFile ( "test_window_deadmap.spm" );
	CSphString sError;
	ASSERT_TRUE ( WriteDeadRowMap ( sFile, 4099, sError ) ) << sError.cstr();
	{
		DeadRowMap_Disk_c tMap;
		ASSERT_TRUE ( tMap.Prealloc ( 4099, sFile, sError ) ) << sError.cstr();
		tMap.Preread ( "test", "dead rows", false );
		DWORD dBits[128];
		std::fill ( std::begin(dBits), std::end(dBits), ~DWORD(0) );
		tMap.MaskAlive ( 4096, dBits, 128 );
		EXPECT_EQ ( dBits[0], 7u );
		for ( int i=1; i<128; ++i ) EXPECT_EQ ( dBits[i], 0u );
		for ( RowID_t i=0; i<32; ++i ) tMap.Set(i);
		tMap.Set(4096);
		tMap.Set(4098);
		std::fill ( std::begin(dBits), std::end(dBits), ~DWORD(0) );
		tMap.MaskAlive ( 0, dBits, 128 );
		EXPECT_EQ ( dBits[0], 0u );
		EXPECT_EQ ( dBits[1], ~DWORD(0) );
		std::fill ( std::begin(dBits), std::end(dBits), ~DWORD(0) );
		tMap.MaskAlive ( 4096, dBits, 128 );
		EXPECT_EQ ( dBits[0], 2u );
		// SIMD tails, unaligned map offsets, and bounded reads at the map's end.
		for ( RowID_t tBase : { 0u, 32u, 4064u, 4096u, 4128u } )
			for ( int iWords : { 0, 1, 3, 7, 15, 17, 128 } )
			{
				DWORD dActual[129], dExpected[129];
				std::fill ( std::begin(dActual), std::end(dActual), 0xa5a5a5a5 );
				std::copy ( std::begin(dActual), std::end(dActual), dExpected );
				for ( int i=0; i<iWords*32; ++i )
					if ( tBase+i>=4099 || tMap.IsSet(tBase+i) )
						dExpected[i>>5] &= ~(DWORD(1)<<(i&31));
				tMap.MaskAlive ( tBase, dActual, iWords );
				EXPECT_TRUE ( std::equal ( std::begin(dActual), std::end(dActual), dExpected ) );
			}
		for ( RowID_t i=32; i<4096; ++i ) tMap.Set(i);
		std::fill ( std::begin(dBits), std::end(dBits), ~DWORD(0) );
		tMap.MaskAlive ( 0, dBits, 128 );
		for ( auto uBits : dBits ) EXPECT_EQ ( uBits, 0u );
		tMap.MaskAlive ( INVALID_ROWID-31, dBits, 128 );
		for ( auto uBits : dBits ) EXPECT_EQ ( uBits, 0u );
	}
	::unlink ( sFile.cstr() );
}


static std::vector<RowID_t> ReadRankerMatches ( ISphRanker & tRanker )
{
	std::vector<RowID_t> dRows;
	while ( int iMatches = tRanker.GetMatches() )
		for ( int i=0; i<iMatches; ++i )
		{
			const auto & tMatch = tRanker.GetMatchesBuffer()[i];
			EXPECT_EQ ( tMatch.m_iWeight, 1 );
			dRows.push_back(tMatch.m_tRowID);
		}

	return dRows;
}


TEST ( WindowCount, MixedPhraseOrTerm )
{
	Threads::CallCoroutine ( [] {
		PositionTestSetup_c tSetup;
		CSphString sWarning;
		CSphDictSettings tSettings;
		tSettings.SetDictFormat(DictFormat_e::CRC);

		auto pTok = Tokenizer::Detail::CreateUTF8Tokenizer();
		auto pDict = sphCreateDictionaryCRC ( tSettings, nullptr, pTok, "mixed-or", false, 32, nullptr, sWarning );
		ASSERT_TRUE(pDict) << sWarning.cstr();
		tSetup.SetDict(pDict);

		auto pIndex = sphCreateIndexPhrase ( "mixed-or", "unused" );
		pIndex->SetDictionary(pDict);
		tSetup.m_pIndex = pIndex.get();
		tSetup.m_pWarning = &sWarning;

		for ( RowID_t tRow : { 0u, 1u, 31u, 32u, 191u, 4095u } )
			tSetup.m_dCharge.push_back ( { tRow, 2, 1, 0 } );

		for ( RowID_t tRow=4096; tRow<4500; ++tRow )
			tSetup.m_dCharge.push_back ( { tRow, tRow%5 ? 2U : 1U, 1, 0 } );

		tSetup.m_dCharge.push_back ( { INVALID_ROWID-1, 2, 1, 0 } );

		XQLimitSpec_t tSpec;
		tSpec.m_bFieldSpec = true;
		tSpec.m_dFieldMask.Assign32(1);

		XQQuery_t tXQ;
		tXQ.m_pRoot = new XQNode_t(tSpec);
		auto * pPhrase = new XQNode_t(tSpec);
		pPhrase->SetOp(SPH_QUERY_PHRASE);
		pPhrase->AddDirtyWord ( { "failed", 1 } );
		pPhrase->AddDirtyWord ( { "to", 2 } );
		pPhrase->AddDirtyWord ( { "place", 3 } );
		pPhrase->AddDirtyWord ( { "order", 4 } );

		tSpec.m_dFieldMask.Assign32(2);
		auto * pTerm = new XQNode_t(tSpec);
		pTerm->AddDirtyWord ( { "charge", 5 } );

		tXQ.m_pRoot->SetOp ( SPH_QUERY_OR, pPhrase, pTerm );

		auto Create = [&] ( const RowIdBoundaries_t * pBounds=nullptr ) {
			return std::unique_ptr<ExtNode_i> ( CreateMixedOrNode ( tXQ.m_pRoot, tSetup, pBounds, true ) );
		};

		std::unique_ptr<ExtNode_i> pReference ( ExtNode_i::Create ( tXQ.m_pRoot, tSetup, false, nullptr ) );
		ASSERT_TRUE(pReference);

		// Planning uses the same continuation context as binding and must not consume postings.
		PostingWindowContext_c tWindowCtx { nullptr, [] ( void * ) { return true; } };
		EXPECT_TRUE ( pReference->GetMatchCapabilities({}).m_bNativeFill );
		const auto tCaps = pReference->GetMatchCapabilities(tWindowCtx);
		EXPECT_TRUE ( tCaps.m_bNativeFill );
		EXPECT_TRUE ( tCaps.m_bNativeProbe );
		EXPECT_FALSE ( tCaps.m_bNativeRows );
		EXPECT_EQ ( tSetup.m_pCharge->m_iWindowCalls, 0 );
		EXPECT_EQ ( tSetup.m_pCharge->m_iBatchCalls, 0 );

		auto dExpected = ReadChunks(*pReference);
		ASSERT_FALSE ( dExpected.empty() );
		ASSERT_EQ ( dExpected.back(), INVALID_ROWID-1 );
		EXPECT_FALSE ( std::binary_search ( dExpected.begin(), dExpected.end(), 5 ) ); // reversed phrase
		EXPECT_FALSE ( std::binary_search ( dExpected.begin(), dExpected.end(), 4100 ) ); // wrong field

		auto pNode = Create();
		ASSERT_TRUE(pNode);
		ASSERT_EQ ( tSetup.m_pCharge->m_iWindowCalls, 1 );
		ASSERT_EQ ( pNode->GetDocsNode(), pNode.get() );
		ASSERT_TRUE ( pNode->GetCountWindows() );
		EXPECT_FALSE ( pNode->BindWindow({}) );
		EXPECT_EQ ( ReadWindows(*pNode), dExpected );
		EXPECT_TRUE ( ReadWindows(*pNode).empty() );

		pNode->Reset(tSetup);
		ASSERT_EQ ( tSetup.m_pCharge->m_iWindowCalls, 2 );
		ASSERT_TRUE ( pNode->GetCountWindows()->NextWindow() );
		EXPECT_FALSE ( pNode->GetDocsChunk() );

		auto * pRows = pNode->GetCountWindows()->NextWindow();
		ASSERT_TRUE(pRows);
		ASSERT_TRUE ( pRows->m_pRows );
		pNode->HintRowID(4400);
		EXPECT_EQ ( ReadWindows(*pNode), std::vector<RowID_t> ( std::lower_bound ( dExpected.begin(), dExpected.end(), 4400 ), dExpected.end() ) );

		// A document chunk leaves part of the bitmap unread. A hint inside that
		// window must retain its remaining matches and skip earlier rows.
		pNode->Reset(tSetup);
		ASSERT_TRUE ( pNode->GetDocsChunk() );
		EXPECT_FALSE ( pNode->GetCountWindows()->NextWindow() );
		pNode->HintRowID(150);
		EXPECT_EQ ( ReadChunks(*pNode), std::vector<RowID_t> ( std::lower_bound ( dExpected.begin(), dExpected.end(), 150 ), dExpected.end() ) );

		// A failed rebind must not expose stale rows or fall back to a partial union.
		tSetup.m_pCharge->m_bDecline = true;
		pNode->Reset(tSetup);
		EXPECT_FALSE ( pNode->GetDocsChunk() );
		EXPECT_STREQ ( sWarning.cstr(), "failed to reset OR window cursors" );
		tSetup.m_pCharge->m_bDecline = false;
		sWarning = "";
		pNode->Reset(tSetup);
		EXPECT_EQ ( ReadWindows(*pNode), dExpected );

		RowIdBoundaries_t tBounds { 31, 4096 };
		auto pBounded = Create(&tBounds);
		ASSERT_TRUE(pBounded);

		std::vector<RowID_t> dBounded ( std::lower_bound ( dExpected.begin(), dExpected.end(), 31 ), std::upper_bound ( dExpected.begin(), dExpected.end(), 4096 ) );
		EXPECT_EQ ( ReadWindows(*pBounded), dBounded );
		pBounded->Reset(tSetup);
		EXPECT_EQ ( ReadChunks(*pBounded), dBounded );
		pBounded->Reset(tSetup);
		EXPECT_EQ ( ReadWindows(*pBounded), dBounded );

		tSetup.m_iMaxTimer = sph::MicroTimer()-10000;
		pNode->Reset(tSetup);
		EXPECT_TRUE ( ReadWindows(*pNode).empty() );
		EXPECT_STREQ ( sWarning.cstr(), "query time exceeded max_query_time" );
		tSetup.m_iMaxTimer = 0;
		tSetup.m_tExecution.Reset();
		sWarning = "";
		pNode->Reset(tSetup);
		EXPECT_EQ ( ReadWindows(*pNode), dExpected );

		CSphQuery tQuery;
		QueryExecutionSettings_t tExec;
		tExec.m_eRanker = SPH_RANK_NONE;
		CSphQueryContext tContext ( tQuery, tExec );
		tContext.m_bSkipQCache = true;
		tContext.m_iTotalDocs = tContext.m_iIndexTotalDocs = 5000;
		tSetup.m_pCtx = &tContext;

		CSphQueryResultMeta tMeta;
		auto CreateRanker = [&] ( const RankerWindowSettings_t & tWindows ) {
			return sphCreateRanker ( tXQ, tQuery, tExec, tMeta, tSetup, tContext, pIndex->GetMatchSchema(), tWindows );
		};

		// The same query tree can produce a term that needs the document adapter.
		// Document output should then reuse the existing streams, while counts still use windows.
		tSetup.m_bExpandedCharge = true;
		{
			auto pDocs = CreateRanker ( { true, true } );
			ASSERT_TRUE(pDocs);
			EXPECT_FALSE ( pDocs->UsedCountWindows() );
			EXPECT_EQ ( tSetup.m_pCharge->m_iWindowCalls, 0 );
			EXPECT_EQ ( ReadRankerMatches(*pDocs), dExpected );

			auto pCount = CreateRanker ( { true, true, false, true } );
			ASSERT_TRUE(pCount);
			EXPECT_EQ ( pCount->UsedCountWindows(), env_bool ( "MANTICORE_WINDOW_OR" ).value_or(true) );
			EXPECT_EQ ( pCount->CountDocs(nullptr), int(dExpected.size()) );
		}
		tSetup.m_bExpandedCharge = false;

		// Mixed OR requires both general window support and permission for this query shape.
		const RankerWindowSettings_t dDisabled[] = { {}, { true, false }, { false, true } };
		for ( const auto & tWindows : dDisabled )
		{
			auto pRanker = CreateRanker(tWindows);
			ASSERT_TRUE(pRanker);
			EXPECT_FALSE ( pRanker->UsedCountWindows() );
		}

		const bool bMixed = env_bool ( "MANTICORE_WINDOW_OR" ).value_or(true);
		for ( bool bDocs : { true, false } )
		{
			auto pRanker = CreateRanker ( { true, true, false, !bDocs } );
			ASSERT_TRUE(pRanker);
			EXPECT_EQ ( pRanker->UsedCountWindows(), bMixed );
			if ( bDocs )
			{
				// Reset with unread matches in the window, then attach an SI to the same ranker.
				ASSERT_GT ( pRanker->GetMatches(), 0 );
				pRanker->Reset(tSetup);
				EXPECT_EQ ( ReadRankerMatches(*pRanker), dExpected );
				pRanker->Reset(tSetup);
			}

			if ( !bMixed )
				continue;

			WindowTestIterator_c tIterator;
			tIterator.m_dRows = { 0, 5, 32, 4095, 4100 };
			RowidIterator_i * pIterator = &tIterator;
			ASSERT_TRUE ( pRanker->ExtraData ( EXTRA_SET_ITERATOR, (void**)&pIterator ) );
			EXPECT_EQ ( pRanker->UsedCountWindows(), !bDocs );
			if ( bDocs )
			{
				EXPECT_EQ ( ReadRankerMatches(*pRanker), ( std::vector<RowID_t> { 0, 32, 4095 } ) );
				pRanker->Reset(tSetup);
				ASSERT_TRUE ( pRanker->ExtraData ( EXTRA_SET_BOUNDARIES, (void**)&tBounds ) );
				EXPECT_EQ ( ReadRankerMatches(*pRanker), dBounded );
				continue;
			}

			EXPECT_EQ ( pRanker->CountDocs(nullptr), 3 );
			pRanker->Reset(tSetup);
			EXPECT_TRUE ( pRanker->UsedCountWindows() );
			ASSERT_TRUE ( pRanker->ExtraData ( EXTRA_SET_BOUNDARIES, (void**)&tBounds ) );
			EXPECT_EQ ( pRanker->CountDocs(nullptr), int(dBounded.size()) );
		}

		// Different fields select disjoint phrase rows. Repeating the same phrase
		// in either field must never duplicate a document in the union.
		auto MakePhrase = [&] ( int iField ) {
			auto * pNode = new XQNode_t(pPhrase->m_dSpec);
			pNode->m_dSpec.m_dFieldMask.Assign32 ( 1U<<iField );
			pNode->SetOp(SPH_QUERY_PHRASE);
			pNode->m_iAtomPos = 1;
			for ( const auto & tWord : pPhrase->dWords() )
				pNode->AddDirtyWord(tWord);

			return pNode;
		};

		XQQuery_t tOr;
		tOr.m_pRoot = new XQNode_t(tSpec);
		tOr.m_pRoot->SetOp ( SPH_QUERY_OR, MakePhrase(0), MakePhrase(1) );
		for ( int iChildren : { 2, 4, 8 } )
		{
			while ( tOr.m_pRoot->dChildren().GetLength()<iChildren )
			{
				tOr.m_pRoot->AddNewChild ( MakePhrase(0) );

				auto * pCharge = new XQNode_t(tSpec);
				pCharge->AddDirtyWord ( { "charge", 5 } );
				tOr.m_pRoot->AddNewChild(pCharge);
			}

			std::unique_ptr<ExtNode_i> pDocs ( ExtNode_i::Create ( tOr.m_pRoot, tSetup, false, nullptr ) );
			ASSERT_TRUE(pDocs);

			auto dUnion = ReadChunks(*pDocs);
			ASSERT_EQ ( dUnion.size(), iChildren==2 ? size_t(PositionTestQword_c::ROWS/2) : dExpected.size()+PositionTestQword_c::ROWS/4-2 );

			std::unique_ptr<ExtNode_i> pOutput ( CreateMixedOrNode ( tOr.m_pRoot, tSetup, nullptr, false ) );
			ASSERT_TRUE(pOutput);
			EXPECT_EQ ( pOutput->GetCountWindows()!=nullptr, iChildren>2 );
			EXPECT_EQ ( ReadChunks(*pOutput), dUnion );
			pOutput->Reset(tSetup);
			pOutput->SetRowidBoundaries(tBounds);
			EXPECT_EQ ( ReadChunks(*pOutput), std::vector<RowID_t> ( std::lower_bound ( dUnion.begin(), dUnion.end(), 31 ), std::upper_bound ( dUnion.begin(), dUnion.end(), 4096 ) ) );

			std::unique_ptr<ExtNode_i> pRoot ( CreateMixedOrNode ( tOr.m_pRoot, tSetup, nullptr, true ) );
			ASSERT_TRUE(pRoot);
			ASSERT_TRUE ( pRoot->GetCountWindows() );
			EXPECT_EQ ( ReadChunks(*pRoot), dUnion );

			pRoot->Reset(tSetup);
			EXPECT_EQ ( ReadWindows(*pRoot), dUnion );

			pRoot->Reset(tSetup);
			pRoot->HintRowID(31);
			pRoot->HintRowID(1);
			EXPECT_EQ ( ReadWindows(*pRoot), std::vector<RowID_t> ( std::lower_bound ( dUnion.begin(), dUnion.end(), 31 ), dUnion.end() ) );

			pRoot->Reset(tSetup);
			pRoot->SetRowidBoundaries(tBounds);
			pRoot->Reset(tSetup);
			EXPECT_EQ ( ReadWindows(*pRoot), std::vector<RowID_t> ( std::lower_bound ( dUnion.begin(), dUnion.end(), 31 ), std::upper_bound ( dUnion.begin(), dUnion.end(), 4096 ) ) );

			pDocs->Reset(tSetup);
			ASSERT_TRUE ( pDocs->BindWindow({}) );

			DWORD dBits[2] = { 3, 0 };
			const auto tFill = pDocs->FillOr ( { 0, 0, 33 }, dBits );
			EXPECT_EQ ( tFill.m_iRows, std::lower_bound ( dUnion.begin(), dUnion.end(), 33 )-dUnion.begin() );
			EXPECT_EQ ( dBits[0]&3, 3U );
			EXPECT_FALSE ( pDocs->Probe(33).m_bMatch );
			EXPECT_TRUE ( pDocs->Probe(35).m_bMatch );
			EXPECT_TRUE ( pDocs->Probe(35).m_bMatch );

			RowID_t dOut[2];
			const auto tRows = pDocs->ReadRows ( { 0, 35, 40 }, dOut, 2 );
			ASSERT_EQ ( tRows.m_iRows, 2 );
			EXPECT_EQ ( dOut[0], 35U );
			EXPECT_EQ ( dOut[1], 36U );
			EXPECT_EQ ( tRows.m_tNext, 39U );

			// A parent can intersect candidates directly with the OR and reuse it after reset.
			for ( bool bExclude : { false, true } )
			{
				pDocs->Reset(tSetup);
				ASSERT_TRUE ( pDocs->BindWindow({}) );

				MatchWindow_t tRange { 32, 35, 60 };
				DWORD uBits = 0x55555555;
				const auto tResult = bExclude ? pDocs->FillAndNot ( tRange, &uBits ) : pDocs->FillAnd ( tRange, &uBits );
				ASSERT_FALSE ( tResult.m_bStopped );

				int iExpected = 0;
				for ( RowID_t tRow=32; tRow<64; ++tRow )
				{
					const bool bMatch = std::binary_search ( dUnion.begin(), dUnion.end(), tRow );
					const bool bKeep = tRow>=35 && tRow<60 && !(tRow&1) && bMatch!=bExclude;
					EXPECT_EQ ( !!(uBits & (1U<<(tRow-32))), bKeep );
					iExpected += bKeep;
				}

				EXPECT_EQ ( tResult.m_iRows, iExpected );
			}

			pDocs->Reset(tSetup);
			EXPECT_EQ ( ReadChunks(*pDocs), dUnion );
		}

		tSetup.m_bDecline = true;
		EXPECT_FALSE ( CreateMixedOrNode ( tOr.m_pRoot, tSetup, nullptr, true ) );
		tSetup.m_bDecline = false;

		// Infix-enabled indexes split a phrase into one child per word.
		CSphVector<XQNode_t *> dWords;
		for ( const auto & tWord : pPhrase->dWords() )
		{
			auto * pWord = new XQNode_t(pPhrase->m_dSpec);
			pWord->AddDirtyWord(tWord);
			pWord->m_iAtomPos = tWord.m_iAtomPos;
			dWords.Add(pWord);
		}

		pPhrase->ResetWords();
		pPhrase->SetOp ( SPH_QUERY_PHRASE, dWords );
		pPhrase->m_bVirtuallyPlain = true;
		tXQ.m_pRoot->WithChildren ( [] ( CSphVector<XQNode_t *> & dNodes ) { std::swap ( dNodes[0], dNodes[1] ); } );
		pNode = Create();
		ASSERT_TRUE(pNode);
		EXPECT_EQ ( ReadWindows(*pNode), dExpected );

		// Interrupt while verifying positions, with the term already positioned.
		{
			ScopedInfo_T<ClientTaskInfo_t> tSession ( new ClientTaskInfo_t );
			tSetup.m_bCancel = true;
			auto pInterrupted = Create();
			ASSERT_TRUE(pInterrupted);
			EXPECT_TRUE ( ReadWindows(*pInterrupted).empty() );
			EXPECT_TRUE ( session::GetKilled() );
			EXPECT_STREQ ( sWarning.cstr(), "query was killed" );
			session::SetKilled(false);
			tSetup.m_tExecution.Reset();
			tSetup.m_bCancel = false;
			sWarning = "";
		}

		tSetup.m_bDecline = true;
		EXPECT_FALSE ( Create() );
		tSetup.m_bDecline = false;
		tSetup.m_dCharge.clear();
		pNode = Create();
		ASSERT_TRUE(pNode);
		EXPECT_EQ ( ReadWindows(*pNode).size(), PositionTestQword_c::ROWS/4 );

		pTerm->m_dSpec.m_iFieldMaxPos = 3;
		EXPECT_FALSE ( Create() );
		pTerm->m_dSpec.m_iFieldMaxPos = 0;
		pPhrase->SetOp(SPH_QUERY_PROXIMITY);
		EXPECT_FALSE ( Create() );
	} );
}


TEST ( WindowCount, MixedDocumentAdmission )
{
	CSphSchema tSchema;
	tSchema.AddAttr ( CSphColumnInfo ( "id", SPH_ATTR_BIGINT ), true );

	CSphQuery tQuery;
	tQuery.m_eRanker = SPH_RANK_NONE;
	tQuery.m_bExplicitRanker = true;
	tQuery.m_eSort = SPH_SORT_EXTENDED;
	tQuery.m_sSortBy = "id asc";

	SphQueueSettings_t tSettings(tSchema);
	tSettings.m_bComputeItems = true;
	tSettings.m_iMaxMatches = tQuery.m_iMaxMatches;

	SphQueueRes_t tRes;
	CSphString sError;
	std::unique_ptr<ISphMatchSorter> pSorter ( sphCreateQueue ( tSettings, tQuery, sError, tRes ) );
	ASSERT_TRUE(pSorter) << sError.cstr();

	CSphMultiQueryArgs tArgs(1);
	CSphVector<ISphMatchSorter *> dSorters;
	dSorters.Add ( pSorter.get() );

	CreateFilterContext_t tFilters;
	auto CanUseMixedDocs = [&] ( DWORD uFormat, int iCutoff=-1, bool bSortBound=false ) {
		auto tWindows = PlanRankerWindows ( tQuery, dSorters, tArgs, tFilters, iCutoff, bSortBound, false, uFormat );
		EXPECT_FALSE ( tWindows.m_bCountOnly );
		EXPECT_EQ ( tWindows.m_bMixedAnd, tWindows.m_bMixedOr );
		return tWindows.m_bMixedAnd;
	};

	EXPECT_TRUE ( CanUseMixedDocs(1) );
	EXPECT_FALSE ( CanUseMixedDocs(0) );
	EXPECT_FALSE ( CanUseMixedDocs ( 1, 10 ) );
	EXPECT_FALSE ( CanUseMixedDocs ( 1, -1, true ) );

	// Legacy postings also support mixed counts.
	auto tCount = PlanRankerWindows ( tQuery, dSorters, tArgs, tFilters, -1, false, true, 0 );
	EXPECT_TRUE ( tCount.m_bCountOnly );
	EXPECT_TRUE ( tCount.m_bMixedAnd );
	EXPECT_TRUE ( tCount.m_bMixedOr );

	tQuery.m_bExplicitRanker = false;
	EXPECT_FALSE ( CanUseMixedDocs(1) );

	tQuery.m_bExplicitRanker = true;
	tQuery.m_eRanker = SPH_RANK_BM25;
	EXPECT_FALSE ( CanUseMixedDocs(1) );
}


TEST ( WindowCount, MixedPhraseAndTerm )
{
	Threads::CallCoroutine ( [] {
		PositionTestSetup_c tSetup;
		CSphString sWarning;
		CSphDictSettings tSettings;
		tSettings.SetDictFormat(DictFormat_e::CRC);

		auto pTok = Tokenizer::Detail::CreateUTF8Tokenizer();
		auto pDict = sphCreateDictionaryCRC ( tSettings, nullptr, pTok, "mixed-and", false, 32, nullptr, sWarning );
		ASSERT_TRUE(pDict) << sWarning.cstr();
		tSetup.SetDict(pDict);

		auto pIndex = sphCreateIndexPhrase ( "mixed-and", "unused" );
		pIndex->SetDictionary(pDict);
		tSetup.m_pIndex = pIndex.get();
		tSetup.m_pWarning = &sWarning;

		// Three full ranges straddle the bitmap threshold. The long gap and
		// the last row exercise probe overshoots across window boundaries.
		for ( RowID_t i=0; i<3; ++i )
			for ( RowID_t j=0; j<127+i; ++j )
			{
				const RowID_t tRow = i*4096+j;
				tSetup.m_dPhraseRows.push_back(tRow);
				if ( j==0 || j%7==3 || j>=126 )
					tSetup.m_dCharge.push_back ( { tRow, j==10 ? 1U : 2U, 1, 0 } );
			}

		tSetup.m_dPhraseRows.insert ( tSetup.m_dPhraseRows.end(), { 12287u, 12288u, 12289u } );
		tSetup.m_dCharge.push_back ( { 12287, 2, 1, 0 } );

		// Both children contribute rows but their intersection is empty for several windows.
		for ( RowID_t tBase=16384; tBase<40960; tBase+=MatchWindow_t::ROWS )
		{
			tSetup.m_dPhraseRows.push_back(tBase);
			tSetup.m_dPhraseRows.push_back(tBase+2);
			tSetup.m_dCharge.push_back ( { tBase+1, 2, 1, 0 } );
		}

		for ( RowID_t tRow : { RowID_t(70000), INVALID_ROWID-1 } )
		{
			tSetup.m_dPhraseRows.push_back(tRow);
			tSetup.m_dCharge.push_back ( { tRow, 2, 1, 0 } );
		}

		XQLimitSpec_t tSpec;
		tSpec.m_bFieldSpec = true;
		tSpec.m_dFieldMask.Assign32(1);

		XQQuery_t tXQ;
		tXQ.m_pRoot = new XQNode_t(tSpec);
		auto * pPhrase = new XQNode_t(tSpec);
		pPhrase->SetOp(SPH_QUERY_PHRASE);
		pPhrase->AddDirtyWord ( { "failed", 1 } );
		pPhrase->AddDirtyWord ( { "to", 2 } );
		pPhrase->AddDirtyWord ( { "place", 3 } );
		pPhrase->AddDirtyWord ( { "order", 4 } );

		tSpec.m_dFieldMask.Assign32(2);
		auto * pTerm = new XQNode_t(tSpec);
		pTerm->AddDirtyWord ( { "charge", 5 } );

		tXQ.m_pRoot->SetOp ( SPH_QUERY_AND, pPhrase, pTerm );

		auto Create = [&] ( const RowIdBoundaries_t * pBounds=nullptr ) {
			return std::unique_ptr<WindowNode_i> ( CreateMixedAndNode ( tXQ.m_pRoot, tSetup, pBounds ) );
		};

		std::unique_ptr<ExtNode_i> pReference ( ExtNode_i::Create ( tXQ.m_pRoot, tSetup, false, nullptr ) );
		ASSERT_TRUE(pReference);

		auto dExpected = ReadChunks(*pReference);
		ASSERT_FALSE ( dExpected.empty() );
		ASSERT_EQ ( dExpected.back(), INVALID_ROWID-1 );
		EXPECT_FALSE ( std::binary_search ( dExpected.begin(), dExpected.end(), 10 ) );
		EXPECT_TRUE ( std::binary_search ( dExpected.begin(), dExpected.end(), 70000 ) );

		for ( int i=0; i<2; ++i )
		{
			auto pNode = Create();
			ASSERT_TRUE(pNode);
			EXPECT_STREQ ( pNode->GetName(), "WindowAndCount" );
			EXPECT_EQ ( ReadWindows(*pNode), dExpected );
			EXPECT_FALSE ( pNode->NextWindow() );

			pNode->Reset(tSetup);
			ASSERT_TRUE ( pNode->NextWindow() );
			pNode->HintRowID(70000);
			EXPECT_EQ ( ReadWindows(*pNode), ( std::vector<RowID_t> { 70000, INVALID_ROWID-1 } ) );

			RowIdBoundaries_t tBounds { 4099, 8195 };
			auto pBounded = Create(&tBounds);
			ASSERT_TRUE(pBounded);

			std::vector<RowID_t> dBounded ( std::lower_bound ( dExpected.begin(), dExpected.end(), 4099 ), std::upper_bound ( dExpected.begin(), dExpected.end(), 8195 ) );
			EXPECT_EQ ( ReadWindows(*pBounded), dBounded );
			pBounded->Reset(tSetup);
			EXPECT_EQ ( ReadWindows(*pBounded), dBounded );

			// A document batch can end partway through the second bitmap.
			// A forward hint must retain the target, and a later lower hint must not rewind.
			auto pAdapter = CreateWindowDocsAdapter ( Create() );
			ASSERT_TRUE ( pAdapter->GetDocsChunk() );
			ASSERT_GT ( dExpected.size(), size_t(MAX_BLOCK_DOCS) );

			const RowID_t tTarget = dExpected[MAX_BLOCK_DOCS];
			pAdapter->HintRowID(tTarget);
			pAdapter->HintRowID(0);
			EXPECT_EQ ( ReadChunks(*pAdapter), std::vector<RowID_t> ( dExpected.begin()+MAX_BLOCK_DOCS, dExpected.end() ) );

			pAdapter->Reset(tSetup);
			ASSERT_TRUE ( pAdapter->GetDocsChunk() );
			pAdapter->HintRowID(70000);
			EXPECT_EQ ( ReadChunks(*pAdapter), ( std::vector<RowID_t> { 70000, INVALID_ROWID-1 } ) );

			tXQ.m_pRoot->WithChildren ( [] ( CSphVector<XQNode_t *> & dNodes ) { std::swap ( dNodes[0], dNodes[1] ); } );
		}

		{
			ScopedInfo_T<ClientTaskInfo_t> tSession ( new ClientTaskInfo_t );
			tSetup.m_bCancel = true;
			auto pInterrupted = Create();
			ASSERT_TRUE(pInterrupted);
			EXPECT_TRUE ( ReadWindows(*pInterrupted).empty() );
			EXPECT_TRUE ( session::GetKilled() );
			EXPECT_STREQ ( sWarning.cstr(), "query was killed" );
			session::SetKilled(false);
			tSetup.m_tExecution.Reset();
			tSetup.m_bCancel = false;
			sWarning = "";
		}

		CSphQuery tQuery;
		QueryExecutionSettings_t tExec;
		tExec.m_eRanker = SPH_RANK_NONE;
		CSphQueryContext tContext ( tQuery, tExec );
		tContext.m_bSkipQCache = true;
		tContext.m_iTotalDocs = tContext.m_iIndexTotalDocs = 100000;
		tSetup.m_pCtx = &tContext;

		CSphQueryResultMeta tMeta;
		RankerWindowSettings_t tWindows;
		tWindows.m_bWindows = true;
		tWindows.m_bMixedOr = true;

		auto CreateRanker = [&] {
			return sphCreateRanker ( tXQ, tQuery, tExec, tMeta, tSetup, tContext, pIndex->GetMatchSchema(), tWindows );
		};

		// Permission to return mixed OR documents must not also enable mixed AND.
		{
			auto pDocs = CreateRanker();
			ASSERT_TRUE(pDocs);
			EXPECT_FALSE ( pDocs->UsedCountWindows() );
			EXPECT_EQ ( ReadRankerMatches(*pDocs), dExpected );
		}

		tWindows.m_bMixedAnd = true;
		{
			auto pDocs = CreateRanker();
			ASSERT_TRUE(pDocs);
			ASSERT_TRUE ( pDocs->UsedCountWindows() );
			ASSERT_GT ( pDocs->GetMatches(), 0 );
			pDocs->Reset(tSetup);
			EXPECT_EQ ( ReadRankerMatches(*pDocs), dExpected );

			// Interrupt document traversal, then reuse the adapter with a fresh deadline.
			tSetup.m_iMaxTimer = sph::MicroTimer()-10000;
			pDocs->Reset(tSetup);
			EXPECT_EQ ( pDocs->GetMatches(), 0 );
			EXPECT_STREQ ( sWarning.cstr(), "query time exceeded max_query_time" );
			tSetup.m_iMaxTimer = 0;
			tSetup.m_tExecution.Reset();
			sWarning = "";
			pDocs->Reset(tSetup);

			WindowTestIterator_c tIterator;
			tIterator.m_dRows = { 0, 3, 10, 4096, 12288, 70000 };
			RowidIterator_i * pIterator = &tIterator;
			ASSERT_TRUE ( pDocs->ExtraData ( EXTRA_SET_ITERATOR, (void**)&pIterator ) );
			EXPECT_EQ ( ReadRankerMatches(*pDocs), ( std::vector<RowID_t> { 0, 3, 4096, 70000 } ) );
			pDocs->Reset(tSetup);
			EXPECT_EQ ( ReadRankerMatches(*pDocs), dExpected );
		}

		{
			tWindows.m_bCountOnly = true;

			auto pRanker = CreateRanker();
			ASSERT_TRUE(pRanker);
			ASSERT_TRUE ( pRanker->UsedCountWindows() );
			EXPECT_STREQ ( pRanker->GetCountWindowName(), "WindowAndCount" );

			WindowTestIterator_c tIterator;
			tIterator.m_dRows = { 0, 3, 10, 4096, 12288, 70000 };
			RowidIterator_i * pIterator = &tIterator;
			ASSERT_TRUE ( pRanker->ExtraData ( EXTRA_SET_ITERATOR, (void**)&pIterator ) );
			EXPECT_TRUE ( pRanker->UsedCountWindows() );
			EXPECT_EQ ( pRanker->CountDocs(nullptr), 4 );
			pRanker->Reset(tSetup);
			EXPECT_TRUE ( pRanker->UsedCountWindows() );
			EXPECT_EQ ( pRanker->CountDocs(nullptr), int(dExpected.size()) );
		}

		tSetup.m_dCharge.resize(2);
		auto pShort = Create();
		ASSERT_TRUE(pShort);
		EXPECT_EQ ( ReadWindows(*pShort), ( std::vector<RowID_t> { 0, 3 } ) );
		tSetup.m_dCharge.clear();
		auto pEmpty = Create();
		ASSERT_TRUE(pEmpty);
		EXPECT_TRUE ( ReadWindows(*pEmpty).empty() );

		// A sparse term can still have multiple batches in one window.
		class SparseIndex_c final : public CSphIndexStub
		{
		public:
			SparseIndex_c() : CSphIndexStub ( "sparse", "unused" ) {}
			const CSphSourceStats & GetStats() const override { return m_tStats; }

			CSphSourceStats m_tStats { 100000, 0 };
		};

		SparseIndex_c tSparse;
		tSparse.SetDictionary(pDict);
		tSetup.m_pIndex = &tSparse;
		tSetup.m_dPhraseRows.clear();
		for ( RowID_t i=0; i<4096; ++i )
			tSetup.m_dPhraseRows.push_back(i);

		for ( RowID_t i=0; i<260; ++i )
			tSetup.m_dCharge.push_back ( { i, i==127 ? 1U : 2U, 1, 0 } );

		tSetup.m_dPhraseRows.insert ( tSetup.m_dPhraseRows.end(), { 4096, 70000, INVALID_ROWID-1 } );
		for ( RowID_t tRow : { RowID_t(4096), RowID_t(4097), RowID_t(5000), RowID_t(8192), RowID_t(69999), RowID_t(70000), INVALID_ROWID-1 } )
			tSetup.m_dCharge.push_back ( { tRow, 2, 1, 0 } );

		for ( int i=0; i<2; ++i )
		{
			std::unique_ptr<ExtNode_i> pOrdinary ( ExtNode_i::Create ( tXQ.m_pRoot, tSetup, false, nullptr ) );
			ASSERT_TRUE(pOrdinary);

			const auto dRows = ReadChunks(*pOrdinary);
			auto pSparse = Create();
			ASSERT_TRUE(pSparse);

			const auto * pBatch = pSparse->NextWindow();
			ASSERT_TRUE(pBatch);
			ASSERT_TRUE(pBatch->m_pRows);
			EXPECT_EQ ( pBatch->m_pRows[0], 0U );
			pSparse->Reset(tSetup);
			EXPECT_EQ ( ReadWindows(*pSparse), dRows );

			pSparse->Reset(tSetup);

			WindowTestIterator_c tIterator;
			tIterator.m_dRows = { 0, 126, 127, 128, 129, 256, 4097, 70000, INVALID_ROWID-1 };
			auto pFiltered = CreateFilteredWindows ( *pSparse, tIterator );
			ASSERT_TRUE(pFiltered);
			EXPECT_EQ ( ReadCountWindows(*pFiltered), ( std::vector<RowID_t> { 0, 126, 128, 129, 256, 70000, INVALID_ROWID-1 } ) );

			RowIdBoundaries_t tBounds { 127, 70000 };
			auto pBounded = Create(&tBounds);
			ASSERT_TRUE(pBounded);

			std::vector<RowID_t> dBounded ( std::lower_bound ( dRows.begin(), dRows.end(), 127 ), std::upper_bound ( dRows.begin(), dRows.end(), 70000 ) );
			EXPECT_EQ ( ReadWindows(*pBounded), dBounded );

			auto pAdapter = CreateWindowDocsAdapter ( Create() );
			ASSERT_TRUE ( pAdapter->GetDocsChunk() );
			pAdapter->HintRowID(129);
			EXPECT_EQ ( ReadChunks(*pAdapter), std::vector<RowID_t> ( std::lower_bound ( dRows.begin(), dRows.end(), 129 ), dRows.end() ) );

			tXQ.m_pRoot->WithChildren ( [] ( CSphVector<XQNode_t *> & dNodes ) { std::swap ( dNodes[0], dNodes[1] ); } );
		}

		{
			ScopedInfo_T<ClientTaskInfo_t> tSession ( new ClientTaskInfo_t );
			tSetup.m_bCancel = true;
			auto pInterrupted = Create();
			ASSERT_TRUE(pInterrupted);
			EXPECT_TRUE ( ReadWindows(*pInterrupted).empty() );
			EXPECT_TRUE ( session::GetKilled() );
			session::SetKilled(false);
			tSetup.m_tExecution.Reset();
			tSetup.m_bCancel = false;
		}

		// Even a sparse term should not drive probes into a rarer phrase.
		tSetup.m_dPhraseRows.resize(100);
		EXPECT_FALSE ( Create() );

		// A sparse phrase still supports probes. Its fills reuse verified document batches.
		std::unique_ptr<ExtNode_i> pSparsePhrase ( ExtNode_i::Create ( pPhrase, tSetup, false, nullptr ) );
		ASSERT_TRUE(pSparsePhrase);
		EXPECT_TRUE ( pSparsePhrase->GetMatchCapabilities({}).m_bNativeProbe );
		EXPECT_FALSE ( pSparsePhrase->GetMatchCapabilities({}).m_bNativeFill );
		ASSERT_TRUE ( pSparsePhrase->BindWindow({}) );
		EXPECT_TRUE ( pSparsePhrase->Probe(0).m_bMatch );

		DWORD uBits = 0;
		EXPECT_EQ ( pSparsePhrase->FillOr ( { 0, 0, 32 }, &uBits ).m_iRows, 32 );
		EXPECT_EQ ( uBits, UINT32_MAX );

		tSparse.m_tStats.m_iTotalDocuments = 1000;
		pSparsePhrase->Reset(tSetup);
		EXPECT_TRUE ( pSparsePhrase->GetMatchCapabilities({}).m_bNativeFill );
	} );
}


TEST ( WindowCount, RankerRestoresWindowSourceAfterSI )
{
	if ( !env_bool ( "MANTICORE_WINDOW_OR" ).value_or(true) )
		GTEST_SKIP() << "Window counting explicitly disabled by MANTICORE_WINDOW_OR";

	Threads::CallCoroutine ( [] {
		WindowTestSetup_c tSetup;
		CSphString sError;
		CSphDictSettings tDictSettings;
		tDictSettings.SetDictFormat(DictFormat_e::CRC);
		auto pTok = Tokenizer::Detail::CreateUTF8Tokenizer();
		auto pDict = sphCreateDictionaryCRC ( tDictSettings, nullptr, pTok, "window-ranker-test", false, 32, nullptr, sError );
		ASSERT_TRUE ( pDict ) << sError.cstr();
		tSetup.SetDict(pDict);
		auto pIndex = sphCreateIndexPhrase ( "window-ranker-test", "unused-window-index" );
		pIndex->SetDictionary(pDict);
		tSetup.m_pIndex = pIndex.get();
		for ( RowID_t i=0; i<300; ++i )
		{
			tSetup.m_dAlpha.push_back ( { i, 1, 1, 0 } );
			if ( i<100 )
				tSetup.m_dBeta.push_back ( { i, 1, 1, 0 } );
		}
		for ( RowID_t i=4096; i<4396; ++i )
			tSetup.m_dBeta.push_back ( { i, 1, 1, 0 } );

		XQLimitSpec_t tSpec;
		XQQuery_t tXQ;
		tXQ.m_pRoot = new XQNode_t(tSpec);
		tXQ.m_pRoot->SetOp(SPH_QUERY_OR);
		tXQ.m_pRoot->AddDirtyWord ( { "alpha", 1 } );
		tXQ.m_pRoot->AddDirtyWord ( { "beta", 2 } );
		CSphQuery tQuery;
		QueryExecutionSettings_t tSettings;
		tSettings.m_eRanker = SPH_RANK_NONE;
		CSphQueryContext tContext ( tQuery, tSettings );
		tContext.m_bSkipQCache = true;
		tContext.m_iTotalDocs = tContext.m_iIndexTotalDocs = 4500;
		tSetup.m_pCtx = &tContext;
		CSphQueryResultMeta tMeta;
		auto pRanker = sphCreateRanker ( tXQ, tQuery, tSettings, tMeta, tSetup, tContext, pIndex->GetMatchSchema(), { true, true, false, true } );
		ASSERT_TRUE ( pRanker ) << tMeta.m_sError.cstr();
		ASSERT_TRUE ( pRanker->UsedCountWindows() );
		EXPECT_EQ ( pRanker->CountDocs(nullptr), 600 );

		// Each chunk borrows a different iterator. Reset restores unfiltered traversal.
		for ( int iPass=0; iPass<3; ++iPass )
		{
			pRanker->Reset(tSetup);
			WindowTestIterator_c tIterator;
			int iExpected = 0;
			for ( RowID_t i=0; i<4500; i+=7 )
			{
				tIterator.m_dRows.push_back(i);
				iExpected += i<300 || (i>=4096 && i<4396);
			}
			RowidIterator_i * pIterator = &tIterator;
			ASSERT_TRUE ( pRanker->ExtraData ( EXTRA_SET_ITERATOR, (void**)&pIterator ) );
			EXPECT_TRUE ( pRanker->UsedCountWindows() );
			EXPECT_EQ ( pRanker->CountDocs(nullptr), iExpected );
			pRanker->Reset(tSetup);
			EXPECT_TRUE ( pRanker->UsedCountWindows() );
			EXPECT_EQ ( pRanker->CountDocs(nullptr), 600 );
			EXPECT_EQ ( tSetup.m_iLiveQwords, 2 );
		}

		pRanker->Reset(tSetup);
		RowIdBoundaries_t tBounds { 100, 4200 };
		ASSERT_TRUE ( pRanker->ExtraData ( EXTRA_SET_BOUNDARIES, (void**)&tBounds ) );
		EXPECT_EQ ( pRanker->CountDocs(nullptr), 305 );
		pRanker->Reset(tSetup);
		EXPECT_EQ ( pRanker->CountDocs(nullptr), 305 );

		// Bounds may change after the filter has been attached.
		pRanker->Reset(tSetup);
		WindowTestIterator_c tIterator;
		tIterator.m_dRows = { 100, 4096, 4200 };
		RowidIterator_i * pIterator = &tIterator;
		ASSERT_TRUE ( pRanker->ExtraData ( EXTRA_SET_ITERATOR, (void**)&pIterator ) );
		tBounds = { 4096, 4199 };
		ASSERT_TRUE ( pRanker->ExtraData ( EXTRA_SET_BOUNDARIES, (void**)&tBounds ) );
		EXPECT_EQ ( pRanker->CountDocs(nullptr), 1 );
		pRanker->Reset(tSetup);
		EXPECT_TRUE ( pRanker->UsedCountWindows() );
		EXPECT_EQ ( pRanker->CountDocs(nullptr), 104 );

		pRanker->Reset(tSetup);
		WindowTestIterator_c tFinalIterator;
		tFinalIterator.m_dRows = { 4096 };
		pIterator = &tFinalIterator;
		ASSERT_TRUE ( pRanker->ExtraData ( EXTRA_SET_ITERATOR, (void**)&pIterator ) );
		EXPECT_EQ ( pRanker->CountDocs(nullptr), 1 );
		pRanker.reset();
		EXPECT_EQ ( tSetup.m_iLiveQwords, 0 );
	} );
}
TEST ( WindowCount, UnrankedDocumentsResetAndSI )
{
	if ( !env_bool ( "MANTICORE_WINDOW_OR" ).value_or(true) )
		GTEST_SKIP() << "Window OR explicitly disabled";

	Threads::CallCoroutine ( [] {
		WindowTestSetup_c tSetup;
		CSphString sError;
		CSphDictSettings tDictSettings;
		tDictSettings.SetDictFormat(DictFormat_e::CRC);
		auto pTok = Tokenizer::Detail::CreateUTF8Tokenizer();
		auto pDict = sphCreateDictionaryCRC ( tDictSettings, nullptr, pTok, "window-docs-test", false, 32, nullptr, sError );
		ASSERT_TRUE ( pDict ) << sError.cstr();
		tSetup.SetDict(pDict);
		auto pIndex = sphCreateIndexPhrase ( "window-docs-test", "unused-window-index" );
		pIndex->SetDictionary(pDict);
		tSetup.m_pIndex = pIndex.get();
		for ( RowID_t i=0; i<4500; ++i )
		{
			if ( i<300 )
				tSetup.m_dAlpha.push_back ( { i, 1, 1, 0 } );

			if ( i<100 || (i>=4096 && i<4396) )
				tSetup.m_dBeta.push_back ( { i, 1, 1, 0 } );
		}

		CSphQuery tQuery;
		QueryExecutionSettings_t tSettings;
		tSettings.m_eRanker = SPH_RANK_NONE;
		CSphQueryContext tContext ( tQuery, tSettings );
		tContext.m_bSkipQCache = true;
		tContext.m_iTotalDocs = tContext.m_iIndexTotalDocs = 4500;
		tSetup.m_pCtx = &tContext;
		for ( auto eOp : { SPH_QUERY_AND, SPH_QUERY_OR } )
		{
			SCOPED_TRACE(eOp);
			XQQuery_t tXQ;
			tXQ.m_pRoot = new XQNode_t ( XQLimitSpec_t() );
			tXQ.m_pRoot->SetOp(eOp);
			tXQ.m_pRoot->AddDirtyWord ( { "alpha", 1 } );
			tXQ.m_pRoot->AddDirtyWord ( { "beta", 2 } );
			CSphQueryResultMeta tMeta;
			auto pRanker = sphCreateRanker ( tXQ, tQuery, tSettings, tMeta, tSetup, tContext, pIndex->GetMatchSchema(), { true, false } );
			ASSERT_TRUE ( pRanker );
			ASSERT_TRUE ( pRanker->UsedCountWindows() );
			const bool bAnd = eOp==SPH_QUERY_AND;
			std::vector<RowID_t> dExpected;
			for ( RowID_t i=0; i<4500; ++i )
				if ( bAnd ? i<100 : i<300 || (i>=4096 && i<4396) )
					dExpected.push_back(i);

			// Exercise both temporary SI adaptation and the persistent document adapter.
			for ( int iPass=0; iPass<3; ++iPass )
			{
				pRanker->Reset(tSetup);
				WindowTestIterator_c tIterator;
				std::vector<RowID_t> dFiltered;
				for ( RowID_t i=0; i<4500; i+=7 )
				{
					tIterator.m_dRows.push_back(i);
					if ( std::binary_search ( dExpected.begin(), dExpected.end(), i ) )
						dFiltered.push_back(i);
				}

				RowidIterator_i * pIterator = &tIterator;
				ASSERT_TRUE ( pRanker->ExtraData ( EXTRA_SET_ITERATOR, (void**)&pIterator ) );
				EXPECT_EQ ( ReadRankerMatches(*pRanker), dFiltered );
				pRanker->Reset(tSetup);
				EXPECT_EQ ( ReadRankerMatches(*pRanker), dExpected );
				pRanker->Reset(tSetup);
				EXPECT_EQ ( ReadRankerMatches(*pRanker), dExpected );
				EXPECT_EQ ( tSetup.m_iLiveQwords, 2 );
			}
		}

		EXPECT_EQ ( tSetup.m_iLiveQwords, 0 );
	} );
}

TEST ( WindowCount, GenericAdapterRetainedRowsAndOwnership )
{
	WindowTestSetup_c tSetup;
	bool bContinue = true;
	int iDestroyed = 0;
	auto pSource = std::make_unique<AdapterTestWindow_c> ( bContinue, iDestroyed );
	auto * pIdentity = pSource.get();
	EXPECT_EQ ( pSource->GetDocsNode(), nullptr );
	auto pAdapter = CreateWindowDocsAdapter ( std::move(pSource) );
	EXPECT_EQ ( pAdapter->GetDocsNode(), pAdapter.get() );
	EXPECT_FALSE ( pAdapter->BindWindow({}) );
	EXPECT_EQ ( pAdapter->GetCountWindows(), nullptr );
	pAdapter->SetAtomPos(7);
	EXPECT_EQ ( pIdentity->GetAtomPos(), 7 );
	EXPECT_EQ ( pAdapter->Estimate(1000).m_iDocs, 512 );

	ASSERT_TRUE ( pAdapter->GetDocsChunk() );
	// Interruption must be checked even though most of the first window remains.
	bContinue = false;
	EXPECT_EQ ( pAdapter->GetDocsChunk(), nullptr );
	bContinue = true;
	pAdapter->Reset(tSetup);
	ASSERT_TRUE ( pAdapter->GetDocsChunk() );
	pAdapter->SetRowidBoundaries ( { 100, 4200 } );
	std::vector<RowID_t> dExpected;
	for ( RowID_t i=100; i<256; ++i )
		dExpected.push_back(i);
	for ( RowID_t i=4096; i<=4200; ++i )
		dExpected.push_back(i);
	EXPECT_EQ ( ReadChunks(*pAdapter), dExpected );
	pAdapter->Reset(tSetup);
	EXPECT_EQ ( ReadChunks(*pAdapter), dExpected );

	pAdapter->Reset(tSetup);
	ASSERT_TRUE ( pAdapter->GetDocsChunk() );
	pAdapter->HintRowID(4190);
	dExpected.clear();
	for ( RowID_t i=4190; i<=4200; ++i )
		dExpected.push_back(i);
	EXPECT_EQ ( ReadChunks(*pAdapter), dExpected );

	pAdapter->Reset(tSetup);
	auto pRestored = pAdapter->ReleaseSource();
	EXPECT_EQ ( pRestored.get(), pIdentity );
	EXPECT_NE ( pRestored->GetCountWindows(), nullptr );
	EXPECT_EQ ( pRestored->GetDocsNode(), nullptr );
	pAdapter.reset();
	EXPECT_EQ ( iDestroyed, 0 );
	pRestored.reset();
	EXPECT_EQ ( iDestroyed, 1 );

	pAdapter = CreateWindowDocsAdapter ( std::make_unique<AdapterTestWindow_c> ( bContinue, iDestroyed ) );
	pAdapter.reset();
	EXPECT_EQ ( iDestroyed, 2 );
}

TEST ( WindowCount, FilteredCountingCancellationPreservesPartialCount )
{
	if ( !env_bool ( "MANTICORE_WINDOW_OR" ).value_or(true) )
		GTEST_SKIP() << "Window counting explicitly disabled by MANTICORE_WINDOW_OR";

	class InterruptingFilter_c final : public ISphFilter
	{
	public:
		explicit InterruptingFilter_c ( CSphQueryStats & tStats )
			: m_tStats(tStats)
		{}

		bool Eval ( const CSphMatch & tMatch ) const override
		{
			if ( ++m_iEvaluated==m_iStopAt )
			{
				session::SetKilled(true);
				Threads::Coro::SetThrottlingPeriodMS(1);
				Threads::Coro::RestartRuntime();
				// Model a slow filter without yielding: the next producer check
				// must observe cancellation once the coroutine time slice expires.
				while ( !Threads::Coro::RuntimeExceeded() )
					sphSleepMsec(1);

				m_iFetchedAtStop = m_tStats.m_iFetchedDocs;
			}

			return !(tMatch.m_tRowID&1);
		}

		int m_iStopAt = 4096+5;
		mutable int m_iEvaluated = 0;
		mutable int64_t m_iFetchedAtStop = 0;

	private:
		CSphQueryStats & m_tStats;
	};

	Threads::CallCoroutine ( [] {
		// Avoid unrelated rescheduling outside the deliberately slow filter.
		Threads::Coro::SetThrottlingPeriodMS(60000);
		Threads::Coro::RestartRuntime();
		for ( int iMode : { 0, 1, 2, 3 } )
		{
			const bool bRows = iMode==1;
			const bool bIterator = iMode==3;
			SCOPED_TRACE(iMode);
			ScopedInfo_T<ClientTaskInfo_t> tSession ( new ClientTaskInfo_t );
			WindowTestSetup_c tSetup;
			CSphQueryStats tStats;
			tSetup.m_pStats = &tStats;
			CSphString sWarning;
			tSetup.m_pWarning = &sWarning;
			CSphDictSettings tDictSettings;
			tDictSettings.SetDictFormat(DictFormat_e::CRC);
			auto pTok = Tokenizer::Detail::CreateUTF8Tokenizer();
			auto pDict = sphCreateDictionaryCRC ( tDictSettings, nullptr, pTok, "window-cancel-test", false, 32, nullptr, sWarning );
			ASSERT_TRUE ( pDict ) << sWarning.cstr();
			tSetup.SetDict(pDict);
			auto pIndex = sphCreateIndexPhrase ( "window-cancel-test", "unused-window-index" );
			pIndex->SetDictionary(pDict);
			tSetup.m_pIndex = pIndex.get();
			for ( RowID_t i=0; i<8192; ++i )
			{
				tSetup.m_dAlpha.push_back ( { i, 1, 1, 0 } );
				if ( !bRows )
					tSetup.m_dBeta.push_back ( { i, 1, 1, 0 } );
			}

			XQQuery_t tXQ;
			tXQ.m_pRoot = new XQNode_t ( XQLimitSpec_t() );
			tXQ.m_pRoot->SetOp ( iMode>=2 ? SPH_QUERY_AND : SPH_QUERY_OR );
			tXQ.m_pRoot->AddDirtyWord ( { "alpha", 1 } );
			tXQ.m_pRoot->AddDirtyWord ( { "beta", 2 } );
			CSphQuery tQuery;
			QueryExecutionSettings_t tSettings;
			tSettings.m_eRanker = SPH_RANK_NONE;
			CSphQueryContext tContext ( tQuery, tSettings );
			tContext.m_bSkipQCache = true;
			tContext.m_iTotalDocs = tContext.m_iIndexTotalDocs = 8192;
			tContext.m_pFilter = std::make_unique<InterruptingFilter_c>(tStats);
			auto * pFilter = static_cast<InterruptingFilter_c*>(tContext.m_pFilter.get());
			tSetup.m_pCtx = &tContext;
			CSphQueryResultMeta tMeta;
			RankerWindowSettings_t tWindows;
			tWindows.m_bWindows = true;
			tWindows.m_bCountOnly = true;

			auto pRanker = sphCreateRanker ( tXQ, tQuery, tSettings, tMeta, tSetup, tContext, pIndex->GetMatchSchema(), tWindows );
			ASSERT_TRUE ( pRanker ) << tMeta.m_sError.cstr();

			WindowTestIterator_c tIterator;
			if ( bIterator )
			{
				for ( RowID_t i=0; i<8192; ++i )
					tIterator.m_dRows.push_back(i);

				RowidIterator_i * pIterator = &tIterator;
				ASSERT_TRUE ( pRanker->ExtraData ( EXTRA_SET_ITERATOR, (void**)&pIterator ) );
			}

			ASSERT_TRUE ( pRanker->UsedCountWindows() );

			// Preserve the first window and accepted rows of the interrupted window.
			EXPECT_EQ ( pRanker->CountDocs(nullptr), (4096+32)/2 );
			EXPECT_EQ ( pFilter->m_iEvaluated, 4096+32 );
			EXPECT_EQ ( tStats.m_iFetchedDocs, pFilter->m_iFetchedAtStop );
			EXPECT_STREQ ( sWarning.cstr(), "query was killed" );
			EXPECT_EQ ( pRanker->CountDocs(nullptr), 0 );
			EXPECT_EQ ( pFilter->m_iEvaluated, 4096+32 );

			session::SetKilled(false);

			// An RT segment change reuses the setup. It must not restart a cancelled search.
			pRanker->Reset(tSetup);
			EXPECT_EQ ( pRanker->CountDocs(nullptr), 0 );
			EXPECT_EQ ( pFilter->m_iEvaluated, 4096+32 );

			tSetup.m_tExecution.Reset();
			Threads::Coro::SetThrottlingPeriodMS(60000);
			Threads::Coro::RestartRuntime();
			pFilter->m_iStopAt = 0;
			pFilter->m_iEvaluated = 0;
			pRanker->Reset(tSetup);
			EXPECT_EQ ( pRanker->CountDocs(nullptr), 4096 );
			EXPECT_EQ ( pFilter->m_iEvaluated, 8192 );

			tContext.m_pFilter.reset();
			pRanker->Reset(tSetup);
			EXPECT_EQ ( pRanker->CountDocs(nullptr), 8192 );

			if ( bIterator )
			{
				for ( bool bOrdered : { true, false } )
				{
					pRanker->Reset(tSetup);

					WindowTestIterator_c tSparse;
					tSparse.m_dRows = { 0, 4095, 4096, 8191 };
					tSparse.m_bOrdered = bOrdered;
					RowidIterator_i * pIterator = &tSparse;
					ASSERT_TRUE ( pRanker->ExtraData ( EXTRA_SET_ITERATOR, (void**)&pIterator ) );
					EXPECT_EQ ( pRanker->UsedCountWindows(), bOrdered );
					EXPECT_EQ ( pRanker->CountDocs(nullptr), 4 );
					pRanker->Reset(tSetup);
				}
			}
		}
	} );
}


TEST ( WindowCount, FilteredOrAndQuorum )
{
	Threads::CallCoroutine ( [] {
		WindowTestSetup_c tSetup;
		CSphString sError;
		CSphDictSettings tSettings;
		tSettings.SetDictFormat(DictFormat_e::CRC);

		auto pTok = Tokenizer::Detail::CreateUTF8Tokenizer();
		auto pDict = sphCreateDictionaryCRC ( tSettings, nullptr, pTok, "filtered-windows", false, 32, nullptr, sError );
		ASSERT_TRUE(pDict);
		tSetup.SetDict(pDict);

		auto pIndex = sphCreateIndexPhrase ( "filtered-windows", "unused-window-index" );
		tSetup.m_pIndex = pIndex.get();

		// The first window has multiple row batches from alpha alone. The
		// second combines overlapping terms, and the final one ends at EOF.
		for ( RowID_t i=0; i<5000; ++i )
			tSetup.m_dAlpha.push_back ( { i, 1, 1, 0 } );

		tSetup.m_dBeta = { { 4097, 1, 1, 0 }, { 5001, 1, 1, 0 }, { INVALID_ROWID-1, 1, 1, 0 } };
		tSetup.m_dGamma = { { 4098, 1, 1, 0 }, { 5001, 1, 1, 0 }, { INVALID_ROWID-1, 1, 1, 0 } };

		XQNode_t tRoot { XQLimitSpec_t() };
		tRoot.AddDirtyWord ( { "alpha", 1 } );
		tRoot.AddDirtyWord ( { "beta", 2 } );
		tRoot.AddDirtyWord ( { "gamma", 3 } );

		for ( bool bQuorum : { false, true } )
		{
			tRoot.SetOp ( bQuorum ? SPH_QUERY_QUORUM : SPH_QUERY_OR );
			tRoot.m_iOpArg = bQuorum ? 2 : 0;

			std::unique_ptr<WindowNode_i> pNode ( bQuorum ? CreateWindowQuorumCountNode ( &tRoot, tSetup, nullptr ) : CreateWindowOrCountNode ( &tRoot, tSetup, nullptr ) );
			ASSERT_TRUE(pNode);

			WindowTestIterator_c tIterator;
			tIterator.m_dRows = { 0, 127, 128, 2000, 4095, 4097, 5000, 5001, INVALID_ROWID-1 };

			auto pFiltered = CreateFilteredWindows ( *pNode, tIterator );
			ASSERT_TRUE(pFiltered);

			std::vector<RowID_t> dExpected = { 4097, 5001, INVALID_ROWID-1 };
			if ( !bQuorum )
				dExpected.insert ( dExpected.begin(), { 0, 127, 128, 2000, 4095 } );

			EXPECT_EQ ( ReadCountWindows(*pFiltered), dExpected );
			EXPECT_FALSE ( pFiltered->NextWindow() );
		}
	} );
}


TEST ( WindowCount, IteratorCursor )
{
	WindowTestIterator_c tIterator;
	for ( RowID_t tRow=0; tRow<8300; tRow+=2 )
		tIterator.m_dRows.push_back(tRow);

	tIterator.m_dRows.push_back(INVALID_ROWID-1);
	tIterator.m_bOrdered = false;
	EXPECT_FALSE ( CreateIteratorWindow ( tIterator, {} ) );
	tIterator.m_bOrdered = true;

	auto pCursor = CreateIteratorWindow ( tIterator, {} );
	ASSERT_TRUE(pCursor);
	EXPECT_EQ ( pCursor->AdvanceTo(11).m_tNext, 12U );
	EXPECT_TRUE ( pCursor->Probe(12).m_bMatch );
	EXPECT_TRUE ( pCursor->Probe(12).m_bMatch );

	RowID_t dRows[41];
	auto tState = pCursor->ReadRows ( { 0, 12, 4096 }, dRows, 41 );
	EXPECT_EQ ( tState.m_iRows, 41 );
	EXPECT_EQ ( dRows[0], 12U );
	EXPECT_EQ ( dRows[40], 92U );
	EXPECT_EQ ( tState.m_tNext, 94U );
	EXPECT_FALSE ( pCursor->Probe(95).m_bMatch );

	DWORD dBits[MatchWindow_t::WORDS];
	std::fill_n ( dBits, MatchWindow_t::WORDS, UINT32_MAX );
	tState = pCursor->FillAnd ( { 0, 97, 4096 }, dBits );
	EXPECT_EQ ( tState.m_iRows, (4096-98)/2 );
	EXPECT_EQ ( tState.m_tNext, 4096U );
	EXPECT_EQ ( dBits[2], 0U );
	EXPECT_EQ ( dBits[3], 0x55555554U );
	EXPECT_EQ ( dBits[127], 0x55555555U );

	DWORD uBits = 2;
	tState = pCursor->FillOr ( { 4096, 4096, 4101 }, &uBits );
	EXPECT_EQ ( tState.m_iRows, 3 );
	EXPECT_EQ ( uBits, 23U );
	EXPECT_EQ ( tState.m_tNext, 4102U );
	EXPECT_TRUE ( pCursor->Probe(INVALID_ROWID-1).m_bMatch );
	EXPECT_EQ ( pCursor->AdvanceTo(INVALID_ROWID).m_tNext, INVALID_ROWID );
	EXPECT_FALSE ( pCursor->Probe(INVALID_ROWID).m_bMatch );
}


TEST ( WindowCount, IteratorCancellation )
{
	WindowTestIterator_c tIterator;
	for ( RowID_t tRow=0; tRow<100; ++tRow )
		tIterator.m_dRows.push_back(tRow);

	PostingWindowContext_c tContext { &tIterator, [] ( void * p ) { return !static_cast<WindowTestIterator_c *>(p)->GetNumProcessed(); } };
	auto pCursor = CreateIteratorWindow ( tIterator, tContext );
	DWORD dBits[4] = { UINT32_MAX, UINT32_MAX, UINT32_MAX, UINT32_MAX };
	auto tState = pCursor->FillAnd ( { 0, 0, 100 }, dBits );
	EXPECT_TRUE ( tState.m_bStopped );
	EXPECT_EQ ( tState.m_iRows, 47 );
	EXPECT_EQ ( dBits[1], 0x7fffU );
	EXPECT_EQ ( dBits[2], 0U );
	EXPECT_TRUE ( pCursor->AdvanceTo(50).m_bStopped );
}


TEST ( WindowCount, AdaptiveIntersection )
{
	Threads::CallCoroutine ( [] {
		WindowTestSetup_c tSetup;
		CSphString sError;
		CSphDictSettings tDictSettings;
		tDictSettings.SetDictFormat ( DictFormat_e::CRC );
		auto pTok = Tokenizer::Detail::CreateUTF8Tokenizer();
		auto pDict = sphCreateDictionaryCRC ( tDictSettings, nullptr, pTok, "window-and-test", false, 32, nullptr, sError );
		ASSERT_TRUE(pDict);
		tSetup.SetDict(pDict);
		auto pIndex = sphCreateIndexPhrase ( "window-and-test", "unused-window-index" );
		tSetup.m_pIndex = pIndex.get();

		// Dense intersection, dense-to-sparse switch, locally sparse lead,
		// empty intersection. Wrong-field candidates must never survive probes.
		std::vector<RowID_t> dExpected;
		for ( RowID_t i=0; i<16384; ++i )
		{
			bool bAlpha = i>=8192 && i<12288 ? i%128==0 : i%2==0;
			bool bBeta = i<4096 || (i>=8192 && i<12288) ? i%2==0 : i%2!=0 || (i<8192 && i%256==0);
			DWORD uGammaFields = i%17 ? 1 : 2;
			if ( bAlpha )
				tSetup.m_dAlpha.push_back ( { i, 1, 1, 0 } );

			if ( bBeta )
				tSetup.m_dBeta.push_back ( { i, 1, 1, 0 } );

			tSetup.m_dGamma.push_back ( { i, uGammaFields, 1, 0 } );
			if ( bAlpha && bBeta && (uGammaFields&1) )
				dExpected.push_back(i);
		}

		for ( RowID_t i : { RowID_t(65536), INVALID_ROWID-2, INVALID_ROWID-1 } )
		{
			tSetup.m_dAlpha.push_back ( { i, 1, 1, 0 } );
			tSetup.m_dBeta.push_back ( { i, 1, 1, 0 } );
			tSetup.m_dGamma.push_back ( { i, 1, 1, 0 } );
			dExpected.push_back(i);
		}

		XQLimitSpec_t tSpec;
		tSpec.m_bFieldSpec = true;
		tSpec.m_dFieldMask.UnsetAll();
		tSpec.m_dFieldMask.Set(0);
		XQNode_t tRoot(tSpec);
		tRoot.SetOp(SPH_QUERY_AND);
		// Deliberately unsorted, with a repeated term.
		tRoot.AddDirtyWord ( { "gamma", 1 } );
		tRoot.AddDirtyWord ( { "beta", 2 } );
		tRoot.AddDirtyWord ( { "alpha", 3 } );
		tRoot.AddDirtyWord ( { "alpha", 4 } );
		std::unique_ptr<QueryNode_i> pNode ( CreateWindowAndCountNode ( &tRoot, tSetup, nullptr ) );
		ASSERT_TRUE(pNode);
		EXPECT_STREQ ( pNode->GetCountWindows()->GetName(), "WindowAndCount" );
		EXPECT_EQ ( ReadWindows(*pNode), dExpected );
		EXPECT_TRUE ( ReadWindows(*pNode).empty() );

		WindowTestIterator_c tFilter;
		for ( RowID_t tRow=0; tRow<16384; tRow+=3 )
			tFilter.m_dRows.push_back(tRow);

		tFilter.m_dRows.push_back(INVALID_ROWID-1);
		std::vector<RowID_t> dFiltered;
		std::set_intersection ( dExpected.begin(), dExpected.end(), tFilter.m_dRows.begin(), tFilter.m_dRows.end(), std::back_inserter(dFiltered) );

		pNode->Reset(tSetup);
		auto pFiltered = CreateFilteredWindows ( *pNode, tFilter );
		ASSERT_TRUE(pFiltered);
		EXPECT_EQ ( ReadCountWindows(*pFiltered), dFiltered );
		pFiltered.reset();

		auto pAdapter = CreateWindowDocsAdapter ( std::move(pNode) );
		pAdapter->Reset(tSetup);
		EXPECT_EQ ( ReadChunks(*pAdapter), dExpected );
		for ( RowID_t tHint : { RowID_t(127), RowID_t(4095), RowID_t(4096), RowID_t(8193), INVALID_ROWID-1, INVALID_ROWID } )
		{
			pAdapter->Reset(tSetup);
			ASSERT_TRUE ( pAdapter->GetDocsChunk() );
			pAdapter->HintRowID(tHint);
			RowID_t tFloor = Max ( tHint, dExpected[MAX_BLOCK_DOCS-2]+1 );
			EXPECT_EQ ( ReadChunks(*pAdapter), std::vector<RowID_t> ( std::lower_bound ( dExpected.begin(), dExpected.end(), tFloor ), dExpected.end() ) );
		}

		pNode = pAdapter->ReleaseSource();
		pNode->Reset(tSetup);
		RowIdBoundaries_t tBounds { 4095, 8193 };
		pNode->SetRowidBoundaries(tBounds);
		std::vector<RowID_t> dBounded ( std::lower_bound ( dExpected.begin(), dExpected.end(), 4095 ), std::upper_bound ( dExpected.begin(), dExpected.end(), 8193 ) );
		EXPECT_EQ ( ReadWindows(*pNode), dBounded );
		pNode->Reset(tSetup);
		EXPECT_EQ ( ReadWindows(*pNode), dBounded );

		WindowTestIterator_c tIterator;
		tIterator.m_dRows = { 256, 4096, 8192, 12288, 65536 };
		std::vector<RowID_t> dIntersection;
		std::set_intersection ( dExpected.begin(), dExpected.end(), tIterator.m_dRows.begin(), tIterator.m_dRows.end(), std::back_inserter(dIntersection) );
		std::unique_ptr<QueryNode_i> pWrapped ( CreateWindowAndCountNode ( &tRoot, tSetup, nullptr ) );
		auto pWrapper = CreatePseudoFTNode ( CreateWindowDocsAdapter ( std::move(pWrapped) ).release(), &tIterator );
		EXPECT_EQ ( ReadChunks(*pWrapper), dIntersection );

		// Differential membership checks with independently varying densities,
		// wrong-field postings and duplicates across retained decode batches.
		tRoot.ResetWords();
		tRoot.AddDirtyWord ( { "alpha", 1 } );
		tRoot.AddDirtyWord ( { "beta", 2 } );
		tRoot.AddDirtyWord ( { "gamma", 3 } );
		for ( unsigned uSeed=1; uSeed<=24; ++uSeed )
		{
			SCOPED_TRACE(uSeed);
			tSetup.m_dAlpha.clear();
			tSetup.m_dBeta.clear();
			tSetup.m_dGamma.clear();
			std::vector<RowID_t> dMatches;
			unsigned uRandom = uSeed;
			for ( RowID_t i=0; i<12301; ++i )
			{
				bool bMatch = true;
				int iTerm = 0;
				for ( Docs_t * pDocs : { &tSetup.m_dAlpha, &tSetup.m_dBeta, &tSetup.m_dGamma } )
				{
					uRandom = uRandom*1664525u+1013904223u;
					bool bPresent = (uRandom>>16)%(2+(uSeed+iTerm++)%9)==0;
					DWORD uFields = uRandom%7 ? 1 : 2;
					if ( bPresent )
					{
						pDocs->push_back ( { i, uFields, 1, 0 } );
						if ( i%127==0 )
							pDocs->push_back ( { i, uFields, 1, 0 } );
					}

					bMatch &= bPresent && (uFields&1);
				}

				if ( bMatch )
					dMatches.push_back(i);
			}

			std::unique_ptr<QueryNode_i> pRandom ( CreateWindowAndCountNode ( &tRoot, tSetup, nullptr ) );
			ASSERT_TRUE(pRandom);
			EXPECT_EQ ( ReadWindows(*pRandom), dMatches );
		}

		tRoot.AddDirtyWord ( { "absent", 5 } );
		std::unique_ptr<QueryNode_i> pEmpty ( CreateWindowAndCountNode ( &tRoot, tSetup, nullptr ) );
		ASSERT_TRUE(pEmpty);
		EXPECT_TRUE ( ReadWindows(*pEmpty).empty() );
		tRoot.SetOp(SPH_QUERY_OR);
		EXPECT_EQ ( CreateWindowAndCountNode ( &tRoot, tSetup, nullptr ), nullptr );
		tRoot.SetOp(SPH_QUERY_PHRASE);
		EXPECT_EQ ( CreateWindowAndCountNode ( &tRoot, tSetup, nullptr ), nullptr );
		tRoot.SetOp(SPH_QUERY_AND);
		tRoot.WithWord ( 0, [] ( XQKeyword_t & tWord ) { tWord.m_bFieldEnd = true; } );
		EXPECT_EQ ( CreateWindowAndCountNode ( &tRoot, tSetup, nullptr ), nullptr );
		tRoot.WithWord ( 0, [] ( XQKeyword_t & tWord ) { tWord.m_bFieldEnd = false; } );

		tSetup.m_pWarning = &sError;
		tSetup.m_iMaxTimer = sph::MicroTimer()-10000;
		std::unique_ptr<QueryNode_i> pExpired ( CreateWindowAndCountNode ( &tRoot, tSetup, nullptr ) );
		ASSERT_TRUE(pExpired);
		EXPECT_TRUE ( ReadWindows(*pExpired).empty() );
		EXPECT_STREQ ( sError.cstr(), "query time exceeded max_query_time" );
	} );
}


TEST ( WindowCount, FilteredTermProducerBoundsHintsResetAndStats )
{
	Threads::CallCoroutine ( [] {
		WindowTestSetup_c tSetup;
		tSetup.m_bBlock = true;
		CSphString sError;
		CSphDictSettings tDictSettings;
		tDictSettings.SetDictFormat ( DictFormat_e::CRC );

		auto pTok = Tokenizer::Detail::CreateUTF8Tokenizer();
		auto pDict = sphCreateDictionaryCRC ( tDictSettings, nullptr, pTok, "window-filtered-term", false, 32, nullptr, sError );
		ASSERT_TRUE(pDict) << sError.cstr();
		tSetup.SetDict(pDict);

		auto pIndex = sphCreateIndexPhrase ( "window-filtered-term", "unused-window-index" );
		CSphIndexSettings tSettings;
		tSettings.m_uPostingsFormat = 1;
		pIndex->Setup(tSettings);
		tSetup.m_pIndex = pIndex.get();
		for ( RowID_t i=0; i<10000; ++i )
			tSetup.m_dAlpha.push_back ( { i, i%5 ? DWORD(1) : DWORD(2), 1, 0 } );

		tSetup.m_dAlpha.push_back ( { INVALID_ROWID-1, 1, 1, 0 } );

		XQLimitSpec_t tSpec;
		tSpec.m_bFieldSpec = true;
		tSpec.m_dFieldMask.Assign32(1);

		XQNode_t tRoot(tSpec);
		tRoot.AddDirtyWord ( { "alpha", 1 } );

		WindowTestFilter_c tFilter;
		std::unique_ptr<QueryNode_i> pNode ( CreateWindowTermCountNode ( &tRoot, tSetup, nullptr ) );
		ASSERT_TRUE(pNode);
		EXPECT_STREQ ( pNode->GetCountWindows()->GetName(), "WindowTermCount" );

		WindowTestIterator_c tIterator;
		tIterator.m_dRows = { 0, 1, 200, 4096, 4200, 4201, 9999, INVALID_ROWID-1 };
		auto pFiltered = CreateFilteredWindows ( *pNode, tIterator );
		ASSERT_TRUE(pFiltered);
		pNode->SetRowidBoundaries ( { 200, 9998 } );
		EXPECT_EQ ( ReadCountWindows(*pFiltered), ( std::vector<RowID_t> { 4096, 4201 } ) );
		pFiltered.reset();

		for ( RowID_t tEnd : { RowID_t(8300), INVALID_ROWID } )
		{
			pNode->Reset(tSetup);
			pNode->SetRowidBoundaries ( { 127, tEnd } );
			tFilter.m_tMin = 200;
			ASSERT_TRUE ( pNode->SetCandidateFilter(&tFilter) );

			auto * pWindow = pNode->GetCountWindows()->NextWindow();
			ASSERT_TRUE(pWindow);
			ASSERT_NE ( pWindow->m_pRows, nullptr );
			EXPECT_EQ ( pWindow->m_pRows[0], 202U );

			// A later threshold and a hint must also trim an already buffered leaf.
			tFilter.m_tMin = 4100;
			pNode->HintRowID(4201);
			std::vector<RowID_t> dExpected;
			for ( const auto & tDoc : tSetup.m_dAlpha )
				if ( tDoc.m_tRowID>=4201 && tDoc.m_tRowID<=tEnd && !(tDoc.m_tRowID%2) && (tDoc.m_uFields & 1) )
					dExpected.push_back(tDoc.m_tRowID);

			std::vector<RowID_t> dRows;
			while ( ( pWindow = pNode->GetCountWindows()->NextWindow() ) )
			{
				ASSERT_NE ( pWindow->m_pRows, nullptr );
				EXPECT_LE ( pWindow->m_iRows, MAX_BLOCK_DOCS-1 );
				for ( int i=0; i<pWindow->m_iRows; ++i )
					EXPECT_EQ ( pWindow->m_pRows[i]/CountWindow_t::ROWS, pWindow->m_tBase/CountWindow_t::ROWS );

				dRows.insert ( dRows.end(), pWindow->m_pRows, pWindow->m_pRows+pWindow->m_iRows );
			}
			EXPECT_EQ ( dRows, dExpected );
			EXPECT_EQ ( pNode->GetCountWindows()->NextWindow(), nullptr );

			ExtQwordsHash_t hWords;
			pNode->GetQwords(hWords);
			ASSERT_TRUE ( hWords("alpha") );
			EXPECT_EQ ( hWords["alpha"].m_iDocs, tSetup.m_dAlpha.size() );
		}

		pNode->Reset(tSetup);
		pNode->SetRowidBoundaries ( { 0, 100 } );
		ASSERT_TRUE ( pNode->SetCandidateFilter(&tFilter) );
		ASSERT_TRUE ( pNode->SetCandidateFilter(nullptr) );
		std::vector<RowID_t> dExpected;
		for ( RowID_t i=0; i<=100; ++i )
			if ( i%5 )
				dExpected.push_back(i);

		EXPECT_EQ ( ReadWindows(*pNode), dExpected );
		pNode->Reset(tSetup);
		tFilter.m_tMin = 0;
		ASSERT_TRUE ( pNode->SetCandidateFilter(&tFilter) );
		pNode.reset();
		EXPECT_EQ ( tSetup.m_iLiveQwords, 0 );
	} );
}


TEST ( ExtOr, FlatMergeMatchesBinaryAndResets )
{
	Threads::CallCoroutine ( [] {
		WindowTestSetup_c tSetup;
		CSphString sError;
		CSphDictSettings tDictSettings;
		tDictSettings.SetDictFormat ( DictFormat_e::CRC );

		auto pTok = Tokenizer::Detail::CreateUTF8Tokenizer();
		auto pDict = sphCreateDictionaryCRC ( tDictSettings, nullptr, pTok, "or-test", false, 32, nullptr, sError );
		ASSERT_TRUE(pDict) << sError.cstr();
		tSetup.SetDict(pDict);

		auto pIndex = sphCreateIndexPhrase ( "or-test", "unused-or-index" );
		tSetup.m_pIndex = pIndex.get();
		tSetup.m_pWarning = &sError;
		for ( RowID_t i=0; i<700; ++i )
		{
			if ( i<300 || i%3==0 )
				tSetup.m_dAlpha.push_back ( { i, 1, 1+i%7, 0 } );

			if ( i>=300 && i%5==0 )
				tSetup.m_dBeta.push_back ( { i, 3, 1+i%11, 0 } );

			if ( i>=500 && i%7==0 )
				tSetup.m_dGamma.push_back ( { i, 2, 1+i%13, 0 } );
		}
		// Equal TF makes opposite IDFs cancel before the small third contribution.
		tSetup.m_dAlpha.push_back ( { 1155, 1, 1, 0 } );
		tSetup.m_dBeta.push_back ( { 1155, 3, 1, 0 } );
		tSetup.m_dGamma.push_back ( { 1155, 2, 1, 0 } );
		tSetup.m_dBeta.push_back ( { INVALID_ROWID-1, 1, 1, 0 } );

		auto Read = [] ( ExtNode_i & tNode ) {
			std::vector<ExtDoc_t> dDocs;
			while ( const auto * pDocs = tNode.GetDocsChunk() )
				for ( ; pDocs->m_tRowID!=INVALID_ROWID; ++pDocs )
					dDocs.push_back(*pDocs);

			return dDocs;
		};
		auto Check = [] ( const std::vector<ExtDoc_t> & dActual, const std::vector<ExtDoc_t> & dExpected ) {
			ASSERT_EQ ( dActual.size(), dExpected.size() );
			for ( size_t i=0; i<dActual.size(); ++i )
			{
				EXPECT_EQ ( dActual[i].m_tRowID, dExpected[i].m_tRowID );
				EXPECT_EQ ( dActual[i].m_uDocFields, dExpected[i].m_uDocFields );
				EXPECT_EQ ( dActual[i].m_fTFIDF, dExpected[i].m_fTFIDF );
			}
		};

		for ( int iTerms : { 4, 5, 8, 32 } )
		{
			XQLimitSpec_t tSpec;
			tSpec.m_bFieldSpec = true;
			tSpec.m_dFieldMask.Assign32(3);

			XQNode_t tRoot(tSpec);
			CSphVector<XQNode_t *> dChildren;
			const char * dWords[] = { "alpha", "beta", "gamma", "absent" };
			for ( int i=0; i<iTerms; ++i )
			{
				auto * pChild = new XQNode_t(tSpec);
				pChild->AddDirtyWord ( { dWords[i%4], i+1 } );
				dChildren.Add(pChild);
			}
			tRoot.SetOp ( SPH_QUERY_OR, dChildren );

			std::unique_ptr<ExtNode_i> pFlat ( ExtNode_i::Create ( &tRoot, tSetup, true, nullptr ) );
			std::unique_ptr<ExtNode_i> pBinary ( ExtNode_i::Create ( &tRoot, tSetup, true, nullptr ) );
			ASSERT_TRUE(pFlat);
			ASSERT_TRUE(pBinary);
			pBinary->SetCollectHits();

			for ( auto * pNode : { pFlat.get(), pBinary.get() } )
			{
				ExtQwordsHash_t hWords;
				pNode->GetQwords(hWords);
				hWords["alpha"].m_fIDF = 1e8f;
				hWords["beta"].m_fIDF = -1e8f;
				hWords["gamma"].m_fIDF = 0.125f;
				pNode->SetQwordsIDF(hWords);
			}

			const auto dExpected = Read(*pBinary);
			ASSERT_FALSE ( dExpected.empty() );
			Check ( Read(*pFlat), dExpected );
			EXPECT_EQ ( pFlat->GetDocsChunk(), nullptr );
			pFlat->Reset(tSetup);
			ASSERT_TRUE ( pFlat->GetDocsChunk() );
			pFlat->Reset(tSetup);
			Check ( Read(*pFlat), dExpected );
			tSetup.m_iMaxTimer = sph::MicroTimer()-10000;
			pFlat->Reset(tSetup);
			EXPECT_EQ ( pFlat->GetDocsChunk(), nullptr );
			EXPECT_EQ ( pFlat->GetDocsChunk(), nullptr );
			EXPECT_STREQ ( sError.cstr(), "query time exceeded max_query_time" );
			tSetup.m_iMaxTimer = 0;
			tSetup.m_tExecution.Reset();
			pFlat->Reset(tSetup);
			Check ( Read(*pFlat), dExpected );
			pFlat->Reset(tSetup);
			pFlat->SetCollectHits();
			Check ( Read(*pFlat), dExpected );
		}
		EXPECT_EQ ( tSetup.m_iLiveQwords, 0 );
	} );
}
