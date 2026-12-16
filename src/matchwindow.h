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

#include "sphinxdefs.h"

// A caller-selected interval with base <= min <= end <= base + ROWS.
struct MatchWindow_t
{
	static constexpr int ROWS = 4096;
	static constexpr int WORDS = ROWS/32;

	RowID_t		m_tBase;	// row represented by bit zero
	RowID_t		m_tMin;		// inclusive lower bound
	uint64_t	m_uEnd;		// exclusive, widened for arithmetic near INVALID_ROWID
};

struct MatchWindowResult_t
{
	RowID_t		m_tNext = INVALID_ROWID;	// lower bound on the next possible match, INVALID_ROWID at EOF unless stopped
	int			m_iRows = 0;				// rows consumed by FillOr/ReadRows or survivors of FillAnd/FillAndNot
	bool		m_bStopped = false;			// interrupted, output may be incomplete
};

struct MatchProbeResult_t
{
	MatchWindowResult_t	m_tState;
	bool				m_bMatch = false;
};

// Forward-only membership cursor. All operations share lookahead and may be
// interleaved. Completed fills consume the range and leave the cursor at or
// beyond end or at EOF. They access only ceil((end-base)/32) destination words.
class MatchWindow_i
{
public:
	virtual ~MatchWindow_i() = default;

	// Retain the first candidate at or above tMin. It may still fail an exact check.
	virtual MatchWindowResult_t	AdvanceTo ( RowID_t tMin ) = 0;

	// Set matching bits without clearing existing ones. Count unique matches even if already set.
	virtual MatchWindowResult_t	FillOr ( const MatchWindow_t & tWindow, DWORD * pBits ) = 0;

	// Keep matching bits in [min,end), clearing padding and any unprocessed suffix on interruption.
	virtual MatchWindowResult_t	FillAnd ( const MatchWindow_t & tWindow, DWORD * pBits ) = 0;

	// Remove matches and clear padding. EOF preserves the remaining candidates, interruption clears the output.
	virtual MatchWindowResult_t	FillAndNot ( const MatchWindow_t & tWindow, DWORD * pBits ) = 0;

	// Consume up to iCapacity sorted, unique matching rows. Capacity must be positive.
	virtual MatchWindowResult_t	ReadRows ( const MatchWindow_t & tWindow, RowID_t * pRows, int iCapacity ) = 0;

	// Test exact membership without consuming a match. On a miss m_tNext gives a safe skip target.
	virtual MatchProbeResult_t	Probe ( RowID_t tRow ) = 0;
};
