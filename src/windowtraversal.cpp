//
// Copyright (c) 2026, Manticore Software LTD (https://manticoresearch.com)
// All rights reserved
//
// This program is free software; you can redistribute it and/or modify
// it under the terms of the GNU General Public License. You should have
// received a copy of the GPL license along with this program; if you
// did not, you can find it at http://www.gnu.org/
//

#include "windowtraversal.h"

#include "secondaryindex.h"
#include "sphinxint.h"
#include <algorithm>
#include "sphinxsearch.h"


namespace
{

// Expose the verified matches of a document node as a forward-only membership cursor.
class DocsToWindow_c : public MatchWindow_c
{
public:
	DocsToWindow_c ( ExtNode_i & tNode, const PostingWindowContext_c & tContext )
		: m_tNode(tNode), m_tContext(tContext) {}

	MatchWindowResult_t		AdvanceTo ( RowID_t tMin ) override;
	MatchProbeResult_t		Probe ( RowID_t tRow ) override;
	MatchWindowResult_t		ReadRows ( const MatchWindow_t & tWindow, RowID_t * pRows, int iCapacity ) override;
	MatchWindowResult_t		FillOr ( const MatchWindow_t & tWindow, DWORD * pBits ) override;

protected:
	ExtNode_i &				m_tNode;
	PostingWindowContext_c	m_tContext;
	const ExtDoc_t *		m_pDoc = nullptr;	// first unread document in the child's current batch
	bool					m_bEOF = false;
	bool					m_bStopped = false;

	bool					HasDoc() const { return m_pDoc && m_pDoc->m_tRowID!=INVALID_ROWID; }
	bool					SeekBuffered ( RowID_t tMin );
	MatchWindowResult_t		Result ( int iRows=0 ) const;

private:
	bool					Refill ( RowID_t tHint );
	bool					PositionAt ( RowID_t tMin );

	template<typename WRITE>
	MatchWindowResult_t		Consume ( const MatchWindow_t & tWindow, int iCapacity, WRITE fnWrite );
};


bool DocsToWindow_c::Refill ( RowID_t tHint )
{
	assert ( !HasDoc() );
	m_pDoc = nullptr;
	if ( m_bEOF || !m_tContext.CheckCursor(m_bStopped) )
		return false;

	// Both calls can invalidate the previous batch. Only hint after draining it.
	if ( tHint )
		m_tNode.HintRowID(tHint);

	m_pDoc = m_tNode.GetDocsChunk();
	m_bStopped = m_tNode.WasStopped();
	if ( !HasDoc() )
	{
		// A failed fetch can also mean cancellation during the child's work.
		m_bStopped |= m_tNode.TimeExceeded();
		m_tContext.CheckCursor(m_bStopped);
		m_bEOF = !m_bStopped;
		return false;
	}

	return !m_bStopped;
}


bool DocsToWindow_c::SeekBuffered ( RowID_t tMin )
{
	while ( HasDoc() && m_pDoc->m_tRowID<tMin )
		++m_pDoc;

	return HasDoc();
}


bool DocsToWindow_c::PositionAt ( RowID_t tMin )
{
	if ( !m_tContext.CanRead(m_bStopped) )
		return false;

	// A hint is advisory. Even after seeking, skip any rows below the target.
	RowID_t tHint = tMin;
	while ( true )
	{
		if ( SeekBuffered(tMin) )
			return true;

		if ( !Refill(tHint) )
			return false;

		tHint = 0;
	}
}


MatchWindowResult_t DocsToWindow_c::Result ( int iRows ) const
{
	return { HasDoc() ? m_pDoc->m_tRowID : INVALID_ROWID, iRows, m_bStopped };
}


MatchWindowResult_t DocsToWindow_c::AdvanceTo ( RowID_t tMin )
{
	PositionAt(tMin);
	return Result();
}


MatchProbeResult_t DocsToWindow_c::Probe ( RowID_t tRow )
{
	bool bMatch = PositionAt(tRow) && m_pDoc->m_tRowID==tRow;
	return { Result(), bMatch };
}


template<typename WRITE>
MatchWindowResult_t DocsToWindow_c::Consume ( const MatchWindow_t & tWindow, int iCapacity, WRITE fnWrite )
{
	assert ( iCapacity>0 && tWindow.m_tBase<=tWindow.m_tMin && tWindow.m_tMin<=tWindow.m_uEnd );
	assert ( tWindow.m_uEnd<=uint64_t(tWindow.m_tBase)+MatchWindow_t::ROWS );
	if ( !PositionAt(tWindow.m_tMin) )
		return Result();

	// Refill even when the last output row hit capacity at the end of a batch.
	// The next unread row provides lookahead for the caller.
	int iRows = 0;
	do
	{
		while ( HasDoc() )
		{
			RowID_t tRow = m_pDoc->m_tRowID;
			if ( tRow>=tWindow.m_uEnd || iRows==iCapacity )
				return Result(iRows);

			fnWrite ( tRow, iRows++ );
			++m_pDoc;
		}
	} while ( Refill(0) );

	return Result(iRows);
}


MatchWindowResult_t DocsToWindow_c::ReadRows ( const MatchWindow_t & tWindow, RowID_t * pRows, int iCapacity )
{
	return Consume ( tWindow, iCapacity, [pRows] ( RowID_t tRow, int i ) { pRows[i] = tRow; } );
}


MatchWindowResult_t DocsToWindow_c::FillOr ( const MatchWindow_t & tWindow, DWORD * pBits )
{
	return Consume ( tWindow, MatchWindow_t::ROWS, [=] ( RowID_t tRow, int ) {
		DWORD uOffset = tRow-tWindow.m_tBase;
		pBits[uOffset>>5] |= DWORD(1)<<(uOffset&31);
	} );
}


// Combines phrase probes, bitmap fills and document reads in one forward traversal.
class PhraseWindow_c final : public DocsToWindow_c
{
public:
	PhraseWindow_c ( ExtNode_i & tPhrase, const PostingWindowContext_c & tContext, ExtNode_i & tAnd, const PositionalMatcher_t & tMatcher )
		: DocsToWindow_c ( tPhrase, tContext ), m_tAnd(tAnd), m_tMatcher(tMatcher) {}

	MatchProbeResult_t		Probe ( RowID_t tRow ) override;
	MatchWindowResult_t		FillOr ( const MatchWindow_t & tWindow, DWORD * pBits ) override;

private:
	ExtNode_i &			m_tAnd;
	PositionalMatcher_t	m_tMatcher;
	ExtDoc_t			m_dMatches[MAX_BLOCK_DOCS];	// verified rows beyond a fill or a retained probe match

	int					FillBufferedMatches ( const MatchWindow_t & tWindow, DWORD * pBits );
};


MatchProbeResult_t PhraseWindow_c::Probe ( RowID_t tRow )
{
	if ( !m_tContext.CanRead(m_bStopped) || m_bEOF )
		return { Result(), false };

	// A fill may have verified rows beyond its range. Never seek past them.
	if ( SeekBuffered(tRow) )
		return { Result(), m_pDoc->m_tRowID==tRow };

	if ( !m_tMatcher.m_fnProbe )
		return DocsToWindow_c::Probe(tRow);

	const auto tResult = m_tMatcher.m_fnProbe ( &m_tAnd, tRow );
	if ( !tResult )
		return DocsToWindow_c::Probe(tRow);

	const auto & tProbe = *tResult;
	m_bStopped = tProbe.m_tState.m_bStopped;
	m_bEOF = !m_bStopped && tProbe.m_tState.m_tNext==INVALID_ROWID;
	if ( tProbe.m_bMatch )
	{
		// The conjunction consumed the candidate. Retain the verified row
		// for a repeated probe or for the next document-based operation.
		m_dMatches[0].m_tRowID = tRow;
		m_dMatches[1].m_tRowID = INVALID_ROWID;
		m_pDoc = m_dMatches;
	}

	return tProbe;
}


// An earlier probe, fill or document read may have already verified part of this range.
int PhraseWindow_c::FillBufferedMatches ( const MatchWindow_t & tWindow, DWORD * pBits )
{
	if ( !SeekBuffered(tWindow.m_tMin) )
	{
		if ( tWindow.m_tMin )
			m_tAnd.HintRowID(tWindow.m_tMin);

		return 0;
	}

	int iRows = 0;
	while ( HasDoc() && m_pDoc->m_tRowID<tWindow.m_uEnd )
	{
		const DWORD uBit = m_pDoc->m_tRowID-tWindow.m_tBase;
		pBits[uBit>>5] |= DWORD(1)<<(uBit&31);
		++m_pDoc;
		++iRows;
	}

	return iRows;
}


MatchWindowResult_t PhraseWindow_c::FillOr ( const MatchWindow_t & tWindow, DWORD * pBits )
{
	if ( !m_tMatcher.m_fnFillOr )
		return DocsToWindow_c::FillOr ( tWindow, pBits );

	if ( !m_tContext.CanRead(m_bStopped) || m_bEOF )
		return Result();

	const int iRows = FillBufferedMatches ( tWindow, pBits );
	if ( HasDoc() )
		return Result(iRows);

	const auto tResult = m_tMatcher.m_fnFillOr ( &m_tAnd, tWindow, pBits, m_dMatches, m_tContext );
	m_pDoc = m_dMatches;
	m_bStopped = tResult.m_bStopped;
	m_bEOF = m_tContext.CanRead(m_bStopped) && tResult.m_tNext==INVALID_ROWID;
	return Result ( iRows+tResult.m_iRows );
}


// Reads a sorted stream of filter matches without converting row IDs to ExtDoc_t.
class IteratorWindow_c final : public MatchWindow_c
{
public:
							IteratorWindow_c ( RowidIterator_i & tIterator, const PostingWindowContext_c & tContext );

	MatchWindowResult_t		AdvanceTo ( RowID_t tMin ) override;
	MatchWindowResult_t		FillOr ( const MatchWindow_t & tWindow, DWORD * pBits ) override;
	MatchWindowResult_t		ReadRows ( const MatchWindow_t & tWindow, RowID_t * pRows, int iCapacity ) override;
	MatchProbeResult_t		Probe ( RowID_t tRow ) override;

private:
	RowidIterator_i &		m_tIterator;
	PostingWindowContext_c	m_tContext;
	RowIdBlock_t			m_dRows;
	int						m_iPos = 0;
	bool					m_bEOF = false;
	bool					m_bStopped = false;

	bool					Refill ( RowID_t tMin );
	MatchWindowResult_t		Result ( int iRows=0 ) const;

	template<typename WRITE>
	MatchWindowResult_t		Consume ( const MatchWindow_t & tWindow, int iCapacity, WRITE fnWrite );
};


IteratorWindow_c::IteratorWindow_c ( RowidIterator_i & tIterator, const PostingWindowContext_c & tContext )
	: m_tIterator ( tIterator )
	, m_tContext ( tContext )
{}


bool IteratorWindow_c::Refill ( RowID_t tMin )
{
	assert ( m_iPos==m_dRows.GetLength() );

	while ( !m_bEOF && m_tContext.CheckCursor(m_bStopped) )
	{
		// The iterator can replace the borrowed block on either call.
		m_dRows = {};
		m_iPos = 0;
		if ( ( tMin && !m_tIterator.HintRowID(tMin) ) || !m_tIterator.GetNextRowIdBlock(m_dRows) )
		{
			m_bEOF = true;
			break;
		}

		if ( m_dRows.GetLength() )
			return true;
	}

	return false;
}


MatchWindowResult_t IteratorWindow_c::Result ( int iRows ) const
{
	return { m_iPos<m_dRows.GetLength() ? m_dRows[m_iPos] : INVALID_ROWID, iRows, m_bStopped };
}


MatchWindowResult_t IteratorWindow_c::AdvanceTo ( RowID_t tMin )
{
	if ( m_iPos<m_dRows.GetLength() && !m_tContext.CanRead(m_bStopped) )
		return { INVALID_ROWID, 0, true };

	// A hint can land before the requested row. Search only the unread suffix.
	do
	{
		if ( m_iPos<m_dRows.GetLength() && m_dRows[m_iPos]<tMin )
			m_iPos = int ( std::lower_bound ( m_dRows.Begin()+m_iPos, m_dRows.End(), tMin ) - m_dRows.Begin() );

		if ( m_iPos<m_dRows.GetLength() )
			break;
	} while ( Refill(tMin) );

	return Result();
}


MatchProbeResult_t IteratorWindow_c::Probe ( RowID_t tRow )
{
	auto tState = AdvanceTo(tRow);
	return { tState, tRow!=INVALID_ROWID && tState.m_tNext==tRow };
}


template<typename WRITE>
MatchWindowResult_t IteratorWindow_c::Consume ( const MatchWindow_t & tWindow, int iCapacity, WRITE fnWrite )
{
	assert ( iCapacity>0 );
	auto tState = AdvanceTo(tWindow.m_tMin);
	if ( tState.m_tNext==INVALID_ROWID )
		return tState;

	int iRows = 0;
	do
	{
		while ( m_iPos<m_dRows.GetLength() )
		{
			RowID_t tRow = m_dRows[m_iPos];
			if ( tRow>=tWindow.m_uEnd || iRows==iCapacity )
				return Result(iRows);

			fnWrite ( tRow, iRows++ );
			++m_iPos;
		}
	} while ( Refill(0) );

	return Result(iRows);
}


MatchWindowResult_t IteratorWindow_c::ReadRows ( const MatchWindow_t & tWindow, RowID_t * pRows, int iCapacity )
{
	return Consume ( tWindow, iCapacity, [pRows] ( RowID_t tRow, int i ) { pRows[i] = tRow; } );
}


MatchWindowResult_t IteratorWindow_c::FillOr ( const MatchWindow_t & tWindow, DWORD * pBits )
{
	return Consume ( tWindow, MatchWindow_t::ROWS, [=] ( RowID_t tRow, int ) {
		DWORD uOffset = tRow-tWindow.m_tBase;
		pBits[uOffset>>5] |= DWORD(1)<<(uOffset&31);
	} );
}


// Intersects completed query windows with the filter's sorted row IDs.
class FilteredWindows_c final : public CountWindowIterator_i
{
public:
							FilteredWindows_c ( QueryNode_i & tRoot, CountWindowIterator_i & tSource, std::unique_ptr<MatchWindow_c> pFilter );

	CountWindow_t *			NextWindow() override;
	bool					CheckContinue() override	{ return m_tSource.CheckContinue(); }
	const char *			GetName() const override	{ return m_tSource.GetName(); }

private:
	QueryNode_i &					m_tRoot;
	CountWindowIterator_i &			m_tSource;
	std::unique_ptr<MatchWindow_c>	m_pFilter;
	CSphVector<RowID_t>				m_dRows;
	RowID_t							m_tNext = 0;

	bool					IntersectRows ( CountWindow_t & tWindow );
	bool					IntersectBitmap ( CountWindow_t & tWindow );
};


FilteredWindows_c::FilteredWindows_c ( QueryNode_i & tRoot, CountWindowIterator_i & tSource, std::unique_ptr<MatchWindow_c> pFilter )
	: m_tRoot ( tRoot )
	, m_tSource ( tSource )
	, m_pFilter ( std::move(pFilter) )
{}


bool FilteredWindows_c::IntersectRows ( CountWindow_t & tWindow )
{
	if ( !tWindow.m_iRows )
		return false;

	// Several batches may share a base. Consume the filter only through
	// the last row in this batch so later batches can reuse its lookahead.
	const RowID_t * pRows = tWindow.m_pRows;
	const RowID_t tFirst = pRows[0];
	const uint64_t uEnd = uint64_t(pRows[tWindow.m_iRows-1])+1;
	assert ( uEnd<=uint64_t(tFirst)+CountWindow_t::ROWS );

	DWORD dBits[CountWindow_t::WORDS] = {};
	const auto tResult = m_pFilter->FillOr ( { tFirst, tFirst, uEnd }, dBits );
	m_tNext = tResult.m_bStopped ? INVALID_ROWID : tResult.m_tNext;
	if ( tResult.m_bStopped || !tResult.m_iRows )
		return false;

	// Compact into our own buffer because the source rows are borrowed.
	m_dRows.Resize(tWindow.m_iRows);

	int iMatches = 0;
	for ( int i=0; i<tWindow.m_iRows; ++i )
	{
		DWORD uOffset = pRows[i]-tFirst;
		m_dRows[iMatches] = pRows[i];
		iMatches += (dBits[uOffset>>5]>>(uOffset&31)) & 1;
	}

	tWindow.m_pRows = m_dRows.Begin();
	tWindow.m_iRows = iMatches;
	return iMatches!=0;
}


bool FilteredWindows_c::IntersectBitmap ( CountWindow_t & tWindow )
{
	const uint64_t uEnd = Min ( uint64_t(tWindow.m_tBase)+CountWindow_t::ROWS, uint64_t(INVALID_ROWID) );
	const auto tResult = m_pFilter->FillAnd ( { tWindow.m_tBase, tWindow.m_tBase, uEnd }, tWindow.m_dBits );
	m_tNext = tResult.m_bStopped ? INVALID_ROWID : tResult.m_tNext;
	return !tResult.m_bStopped && tResult.m_iRows;
}


CountWindow_t * FilteredWindows_c::NextWindow()
{
	if ( !m_tNext )
		m_tNext = m_pFilter->AdvanceTo(0).m_tNext;

	while ( m_tNext!=INVALID_ROWID )
	{
		// Skip ranges with no filter matches before asking the root to evaluate them.
		m_tRoot.HintRowID(m_tNext);

		auto * pWindow = m_tSource.NextWindow();
		if ( !pWindow )
			return nullptr;

		if ( pWindow->m_pRows ? IntersectRows(*pWindow) : IntersectBitmap(*pWindow) )
			return pWindow;
	}

	return nullptr;
}

} // namespace


std::unique_ptr<CountWindowIterator_i> CreateFilteredWindows ( QueryNode_i & tRoot, RowidIterator_i & tIterator )
{
	auto * pSource = tRoot.GetCountWindows();
	if ( !pSource )
		return nullptr;

	PostingWindowContext_c tContext { pSource, [] ( void * p ) { return static_cast<CountWindowIterator_i *>(p)->CheckContinue(); } };
	auto pFilter = CreateIteratorWindow ( tIterator, tContext );
	if ( !pFilter )
		return nullptr;

	return std::make_unique<FilteredWindows_c> ( tRoot, *pSource, std::move(pFilter) );
}


std::unique_ptr<MatchWindow_c> CreateIteratorWindow ( RowidIterator_i & tIterator, const PostingWindowContext_c & tContext )
{
	if ( !tIterator.IsRowIdOrdered() )
		return nullptr;

	return std::make_unique<IteratorWindow_c> ( tIterator, tContext );
}


std::unique_ptr<MatchWindow_c> CreateDocsToWindowAdapter ( ExtNode_i & tNode, const PostingWindowContext_c & tContext )
{
	return std::make_unique<DocsToWindow_c> ( tNode, tContext );
}


std::unique_ptr<MatchWindow_c> CreatePhraseWindow ( ExtNode_i & tPhrase, const PostingWindowContext_c & tContext, ExtNode_i & tAnd, const PositionalMatcher_t & tMatcher )
{
	return std::make_unique<PhraseWindow_c> ( tPhrase, tContext, tAnd, tMatcher );
}


void WindowToDocs_c::Reset()
{
	m_pWindow = nullptr;
	m_iWord = m_iRow = 0;
}


void WindowToDocs_c::HintRowID ( RowID_t tRow )
{
	// Retain partially consumed windows that can still satisfy the hint.
	if ( m_pWindow && uint64_t(tRow)>=uint64_t(m_pWindow->m_tBase)+CountWindow_t::ROWS )
		m_pWindow = nullptr;
}


int WindowToDocs_c::ReadRows ( ExtDoc_t * pDocs, int iDocs, const RowIdBoundaries_t & tBounds )
{
	while ( m_iRow<m_pWindow->m_iRows && iDocs<MAX_BLOCK_DOCS-1 )
	{
		const RowID_t tRow = m_pWindow->m_pRows[m_iRow++];
		if ( tRow>=tBounds.m_tMinRowID && tRow<=tBounds.m_tMaxRowID )
			pDocs[iDocs++] = { tRow, 0, 0.0f };
	}

	if ( m_iRow==m_pWindow->m_iRows )
		m_pWindow = nullptr;

	return iDocs;
}


int WindowToDocs_c::ReadBitmap ( ExtDoc_t * pDocs, int iDocs, const RowIdBoundaries_t & tBounds )
{
	while ( m_iWord<CountWindow_t::WORDS && iDocs<MAX_BLOCK_DOCS-1 )
	{
		DWORD uBits = m_pWindow->m_dBits[m_iWord];
		const RowID_t tBase = m_pWindow->m_tBase+m_iWord*32;
		while ( uBits && iDocs<MAX_BLOCK_DOCS-1 )
		{
			const int iBit = sphLog2 ( uBits & ( DWORD(0)-uBits ) )-1;
			uBits &= uBits-1;
			const RowID_t tRow = tBase+iBit;
			if ( tRow>=tBounds.m_tMinRowID && tRow<=tBounds.m_tMaxRowID )
				pDocs[iDocs++] = { tRow, 0, 0.0f };
		}

		m_pWindow->m_dBits[m_iWord] = uBits;
		if ( !uBits )
			++m_iWord;
	}

	if ( m_iWord==CountWindow_t::WORDS )
		m_pWindow = nullptr;

	return iDocs;
}


WindowTraversal_c::WindowTraversal_c ( const ISphQwordSetup & tSetup )
{
	ResetWindow(tSetup);
}


void WindowTraversal_c::ResetWindow ( const ISphQwordSetup & tSetup )
{
	m_iMaxTimer = tSetup.m_iMaxTimer;
	m_pExecution = &tSetup.m_tExecution;
	m_pStats = tSetup.m_pStats;
	m_bStopped = false;
	m_iSingleChild = -1;
	m_bOrPositioned = false;
	m_tWindow.m_pRows = nullptr;
	m_tWindow.m_iRows = 0;
	m_tBounds = m_tInitialBounds;
}


bool WindowTraversal_c::CheckInterrupted()
{
	return !m_bStopped && m_pExecution->CheckContinue();
}


PostingWindowContext_c WindowTraversal_c::CursorContext()
{
	return { *m_pExecution, m_pStats };
}
