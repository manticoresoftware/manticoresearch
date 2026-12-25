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
#include "postings/codec.h"
#include <array>

struct DecodedPostingRows_t;

namespace intersection
{

using RowOrdinals_t = std::array<uint16_t,postings::MAX_VALUES>;

struct Result_t
{
	int		m_iCount;	// matching rows written
	RowID_t	m_tNext;	// first possible candidate for the next window
};

// Intersect decoded leaves covering the window, shortest list first. The term
// views are scratch cursors. Each output row has one posting ordinal per term.
using IntersectMany_fn = Result_t (*) ( DecodedPostingRows_t * pTerms, int iTerms, const MatchWindow_t & tWindow, RowID_t * pRows, RowOrdinals_t * pOrdinals );

struct Operations_t
{
	IntersectMany_fn	m_fnIntersectMany;
};

// Select the preferred implementation for this build.
const Operations_t &	GetOperations();

// Explicit selection for tests and benchmarks. Unavailable backends return nullptr.
const Operations_t *	GetOperations ( postings::Backend_e eBackend );

}
