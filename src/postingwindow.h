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

#include "matchwindow.h"
#include "queryexecution.h"
#include <memory>
#include <array>
#include <vector>
#include <limits>

class ISphQword;
struct CSphQueryStats;
struct QwordDoc_t;

// Supplies query statistics and continuation checks to posting producers and window cursors.
class PostingWindowContext_c
{
public:
	using Continue_fn = bool (*) ( void * );

	PostingWindowContext_c() = default;
	PostingWindowContext_c ( QueryExecution_c & tExecution, CSphQueryStats * pStats ) : m_pStats(pStats), m_pExecution(&tExecution) {}

	// Standalone cursors can be driven by a caller with its own continuation policy.
	PostingWindowContext_c ( void * pContext, Continue_fn fnContinue, CSphQueryStats * pStats=nullptr ) : m_pStats(pStats), m_pContext(pContext), m_fnContinue(fnContinue) {}

	CSphQueryStats *	GetStats() const { return m_pStats; }
	QueryExecution_c *	GetExecution() const { return m_pExecution; }
	bool				HasControl() const { return m_pExecution || m_fnContinue; }

	// The parent checks the deadline before requesting work. Buffered reads only
	// need the shared stop flag. Refills and long loops still poll the scheduler.
	bool CanRead ( bool & bStopped ) const
	{
		if ( !m_pExecution )
			return CheckCursor(bStopped);

		bStopped |= m_pExecution->IsStopped();
		return !bStopped;
	}

	// A cursor stays stopped until reset, even if a standalone caller later resumes.
	bool CheckCursor ( bool & bStopped ) const
	{
		if ( !bStopped && !CheckContinue() )
			bStopped = true;

		return !bStopped;
	}

	bool CheckContinue() const
	{
		if ( m_pExecution )
			return m_pExecution->CheckContinue();

		return !m_fnContinue || m_fnContinue(m_pContext);
	}

private:
	CSphQueryStats *	m_pStats = nullptr;
	QueryExecution_c *	m_pExecution = nullptr;
	void *				m_pContext = nullptr;
	Continue_fn			m_fnContinue = nullptr;
};

// A membership cursor over a single qword. The owner keeps the qword alive
// and gives the cursor exclusive access to its postings during traversal.
class QwordWindow_i : public MatchWindow_c
{
public:
	// Discard lookahead and restore cursor state after the owner has run QwordSetup.
	virtual void Reset ( bool bHasDocs, const PostingWindowContext_c & tContext ) = 0;
};

std::unique_ptr<QwordWindow_i> CreateBufferedPostingWindow ( ISphQword & tWord, DWORD uFields, const PostingWindowContext_c & tContext );
std::unique_ptr<QwordWindow_i> CreatePackedExpansionWindow ( ISphQword & tWord, DWORD uFields, const PostingWindowContext_c & tContext );

// The current leaf remains available until Prepare advances into another leaf.
struct PostingLeaf_t
{
	RowID_t		m_tFirst = INVALID_ROWID;
	uint64_t	m_uEnd = 0;
	bool		m_bDecoded = false;
};

// Row and field columns for a decoded leaf. Array indices are posting ordinals.
struct DecodedPostingRows_t
{
	const uint32_t *	m_pRows = nullptr;
	const uint32_t *	m_pFields = nullptr;
	DWORD				m_uMask = 0;
	int					m_iBegin = 0;
	int					m_iEnd = 0;

	bool PassesFieldCheck ( int i ) const { return !m_pFields || (m_pFields[i] & m_uMask); }

	// Find the first ordinal at or after i whose row ID reaches the target.
	// The caller restricts targets to the range covered by this leaf.
	int AdvanceTo ( int i, RowID_t tTarget ) const
	{
		assert ( i<m_iEnd && tTarget<=m_pRows[m_iEnd-1] );
		if ( m_pRows[i]>=tTarget )
			return i;

		// In a sorted group the number of smaller row IDs is the offset of
		// the first match or overshoot. The fixed-size loop allows vectorization.
		constexpr int STEP = 8;
		while ( i+STEP<=m_iEnd )
		{
			int iBelow = 0;
			for ( int j=0; j<STEP; ++j )
				iBelow += m_pRows[i+j]<tTarget;

			if ( iBelow<STEP )
				return i+iBelow;

			i += STEP;
		}

		while ( m_pRows[i]<tTarget )
			++i;

		return i;
	}
};

// Exclusive posting view for candidate intersection followed by lazy payload
// gathering. The qword must outlive it; only hit reads may use the qword directly.
class PostingBlock_i
{
public:
	virtual ~PostingBlock_i() = default;

	// Find a leaf containing a candidate at/after min. False means EOF, interruption
	// or I/O failure. Bounds may include rows rejected by the bound field mask.
	virtual bool	Prepare ( RowID_t tMin, PostingLeaf_t & tLeaf ) = 0;

	// Intersect within the prepared leaf without advancing to another leaf.
	// Its payloads remain available to ReadPayloads(). The window is at most
	// ROWS long; clear padding through the last accessed word.
	virtual int		Intersect ( const MatchWindow_t & tWindow, DWORD * pBits ) = 0;

	// Enumerate matching rows within the prepared leaf, retaining it for payload reads.
	// Handles decoded rows, bitmaps and ranges; output capacity must be at least ROWS.
	virtual int		ReadRows ( const MatchWindow_t & tWindow, RowID_t * pRows ) = 0;

	// Compact sorted candidates to exact field-aware matches in the prepared leaf.
	virtual int		FilterRows ( RowID_t * pRows, int iCount ) = 0;

	// Access the rows of a decoded leaf for intersection by posting ordinal.
	virtual DecodedPostingRows_t GetDecodedRows() const { return {}; }

	// Gather payloads for sorted surviving rows, including after Intersect/FilterRows.
	// Optional ordinals locate these rows in the prepared leaf.
	// Decode only requested columns; unrequested TF/hit references are zeroed.
	virtual bool	ReadPayloads ( const RowID_t * pRows, int iCount, QwordDoc_t * pDocs, bool bTF, bool bHits, const uint16_t * pOrdinals=nullptr ) = 0;
};

// A conservative prefilter. May retain false positives
class PostingCandidateFilter_c
{
public:
	virtual ~PostingCandidateFilter_c() = default;

	virtual RowID_t	AdvanceTo ( RowID_t tMin ) = 0;
	virtual int		SelectRows ( RowID_t * pRows, int iCount ) = 0;

	void		SetFilterComplexity ( float fComplexity ) { m_fFilterComplexity = fComplexity; }
	float		GetFilterComplexity() const	{ return m_fFilterComplexity; }

	// Create a fresh cursor sharing the threshold and pruning state.
	virtual std::unique_ptr<PostingCandidateFilter_c> CloneCursor() { return nullptr; }

private:
	float		m_fFilterComplexity = std::numeric_limits<float>::infinity();
};

// Counts distinct clause membership independently for every bit (up to 32 clauses).
class PostingQuorum_c
{
public:
	explicit PostingQuorum_c ( int iThreshold );

	void	Reset();
	void	Add ( const DWORD * pBits );
	bool	Finish ( DWORD * pBits ) const;

private:
	// Each bitmap stores one bit of the per-row match count. Counting from 0 to 32 inclusive requires 6 bits.
	static constexpr int COUNT_BITS = 6;

	DWORD	m_dCounts[COUNT_BITS][MatchWindow_t::WORDS];
	int		m_iThreshold;
	int		m_iTerms = 0;
};
