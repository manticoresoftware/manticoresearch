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

#include "searchnode.h"
#include "sphinxfilter.h"

#include <iterator>


// Intersects the root's count windows with an ordered filter iterator.
std::unique_ptr<CountWindowIterator_i> CreateFilteredWindows ( QueryNode_i & tRoot, RowidIterator_i & tIterator );


// Exposes a filter iterator's ordered row ID blocks as a forward-only membership cursor.
std::unique_ptr<MatchWindow_c> CreateIteratorWindow ( RowidIterator_i & tIterator, const PostingWindowContext_t & tContext );


// Exposes verified document chunks as a forward-only membership cursor.
std::unique_ptr<MatchWindow_c> CreateDocsToWindowAdapter ( ExtNode_i & tNode, const PostingWindowContext_t & tContext );


// Combine single-row phrase checks with the phrase node's verified document batches.
std::unique_ptr<MatchWindow_c> CreatePhraseWindow ( ExtNode_i & tPhrase, const PostingWindowContext_t & tContext, ExtNode_i & tAnd, PositionalMatcher_t::Probe_fn fnProbe );


// Converts matching row IDs from window bitmaps or row batches into sorted, unranked document chunks.
class WindowToDocs_c
{
public:
	void		Reset();
	void		HintRowID ( RowID_t tRow );

	template<typename NEXT>
	int Read ( ExtDoc_t * pDocs, const RowIdBoundaries_t & tBounds, NEXT fnNext )
	{
		int iDocs = 0;
		while ( iDocs<MAX_BLOCK_DOCS-1 )
		{
			if ( !m_pWindow )
			{
				m_pWindow = fnNext();
				if ( !m_pWindow )
					break;

				m_iWord = 0;
				m_iRow = 0;
			}

			iDocs = m_pWindow->m_pRows ? ReadRows ( pDocs, iDocs, tBounds ) : ReadBitmap ( pDocs, iDocs, tBounds );
		}

		return iDocs;
	}

private:
	int			ReadRows ( ExtDoc_t * pDocs, int iDocs, const RowIdBoundaries_t & tBounds );
	int			ReadBitmap ( ExtDoc_t * pDocs, int iDocs, const RowIdBoundaries_t & tBounds );

	CountWindow_t *	m_pWindow = nullptr;
	int				m_iWord = 0;
	int				m_iRow = 0;
};


// Limits traversal to the requested row ID range and checks for interruption.
// For OR queries, combines child matches into a bitmap or returns rows directly from a single contributor.
class WindowTraversal_c
{
protected:
	CountWindow_t			m_tWindow;
	RowIdBoundaries_t		m_tBounds;
	RowIdBoundaries_t		m_tInitialBounds;
	CSphString *			m_pWarning = nullptr;
	CSphQueryStats *		m_pStats = nullptr;
	RowID_t					m_dSingleRows[128];
	int						m_iSingleChild = -1;
	uint64_t				m_uSingleEnd = 0;
	bool					m_bOrPositioned = false;
	bool					m_bStopped = false;
	int64_t					m_iMaxTimer = 0;
	const int64_t &			m_iCheckTimePoint;

							WindowTraversal_c();
	explicit				WindowTraversal_c ( const ISphQwordSetup & tSetup );

	void					ResetWindow ( const ISphQwordSetup & tSetup );
	bool					CheckInterrupted();
	PostingWindowContext_t	CursorContext();

	MatchWindow_t WindowRange() const
	{
		return { m_tWindow.m_tBase, Max ( m_tWindow.m_tBase, m_tBounds.m_tMinRowID ),
			Min ( uint64_t(m_tWindow.m_tBase)+CountWindow_t::ROWS, uint64_t(m_tBounds.m_tMaxRowID)+1 ) };
	}

	template<typename CHILDREN>
	CountWindow_t * FillSingleChild ( CHILDREN & dChildren )
	{
		const auto tRange = WindowRange();
		if ( tRange.m_tMin>=tRange.m_uEnd ) // a hint skipped the remaining range
		{
			m_iSingleChild = -1;
			return nullptr;
		}

		auto & tChild = dChildren[m_iSingleChild];
		const auto tResult = tChild.Matches().ReadRows ( tRange, m_dSingleRows, std::size(m_dSingleRows) );
		tChild.m_tNext = tResult.m_tNext;
		m_bStopped |= tResult.m_bStopped;
		m_tWindow.m_pRows = m_dSingleRows;
		m_tWindow.m_iRows = tResult.m_iRows;
		if ( tResult.m_tNext==INVALID_ROWID || uint64_t(tResult.m_tNext)>=m_uSingleEnd )
			m_iSingleChild = -1;

		return !m_bStopped && m_tWindow.m_iRows ? &m_tWindow : nullptr;
	}

	template<typename CHILDREN>
	RowID_t AdvanceOrChildren ( CHILDREN & dChildren )
	{
		RowID_t tFirst = INVALID_ROWID;
		for ( auto & tChild : dChildren )
		{
			// After the first window, each cursor already reports its next row or EOF.
			if ( !m_bOrPositioned || tChild.m_tNext<m_tBounds.m_tMinRowID )
			{
				const auto tResult = tChild.Matches().AdvanceTo(m_tBounds.m_tMinRowID);
				tChild.m_tNext = tResult.m_tNext;
				m_bStopped |= tResult.m_bStopped;
				if ( m_bStopped )
					return INVALID_ROWID;
			}

			tFirst = Min ( tFirst, tChild.m_tNext );
		}

		m_bOrPositioned = true;
		return tFirst;
	}

	template<typename CHILDREN>
	bool SelectSingleChild ( CHILDREN & dChildren, uint64_t uEnd )
	{
		int iContributors = 0;
		ARRAY_FOREACH ( i, dChildren )
		{
			const auto & tChild = dChildren[i];
			// Each cursor retains its first unread candidate. A clause
			// outside this window cannot contribute before uEnd. Field masks may
			// overestimate contributors, which only forgoes the shortcut.
			if ( tChild.m_tNext!=INVALID_ROWID && uint64_t(tChild.m_tNext)<uEnd )
			{
				m_iSingleChild = i;
				if ( ++iContributors==2 )
					break;
			}
		}

		if ( iContributors==1 )
		{
			m_uSingleEnd = uEnd;
			return true; // stream rows without clearing, setting or scanning a bitmap
		}

		m_iSingleChild = -1;
		return false;
	}

	template<typename CHILDREN>
	bool FillOrBitmap ( CHILDREN & dChildren, const MatchWindow_t & tRange )
	{
		m_tWindow.m_pRows = nullptr;
		m_tWindow.m_iRows = 0;
		memset ( m_tWindow.m_dBits, 0, sizeof(m_tWindow.m_dBits) );
		bool bAny = false;
		for ( auto & tChild : dChildren )
		{
			if ( tChild.m_tNext==INVALID_ROWID || uint64_t(tChild.m_tNext)>=tRange.m_uEnd )
				continue;

			const auto tResult = tChild.Matches().FillOr ( tRange, m_tWindow.m_dBits );
			tChild.m_tNext = tResult.m_tNext;
			m_bStopped |= tResult.m_bStopped;
			if ( m_bStopped )
				return false;

			bAny |= tResult.m_iRows!=0;
		}

		return bAny;
	}

	template<typename CHILDREN>
	CountWindow_t * FillOrWindow ( CHILDREN & dChildren )
	{
		while ( CheckInterrupted() )
		{
			if ( m_iSingleChild>=0 )
			{
				if ( auto * pRows = FillSingleChild(dChildren) )
					return pRows;

				if ( m_bStopped )
					return nullptr;
			}

			const RowID_t tFirst = AdvanceOrChildren(dChildren);
			if ( tFirst==INVALID_ROWID || tFirst>m_tBounds.m_tMaxRowID )
				return nullptr;

			m_tWindow.m_tBase = tFirst & ~(RowID_t(CountWindow_t::ROWS)-1);
			const auto tRange = WindowRange();
			if ( dChildren.GetLength()>1 && SelectSingleChild ( dChildren, tRange.m_uEnd ) )
				continue;

			const bool bAny = FillOrBitmap ( dChildren, tRange );
			if ( m_bStopped )
				return nullptr;

			if ( bAny )
				return &m_tWindow;
		}

		return nullptr;
	}
};
