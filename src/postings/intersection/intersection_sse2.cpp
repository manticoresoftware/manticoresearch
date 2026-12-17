//
// Copyright (c) 2026, Manticore Software LTD (https://manticoresearch.com)
// All rights reserved
//
// This program is free software; you can redistribute it and/or modify
// it under the terms of the GNU General Public License. You should have
// received a copy of the GPL license along with this program; if you
// did not, you can find it at http://www.gnu.org/
//

#include "intersection_impl.h"

#include <emmintrin.h>

namespace intersection
{

// Probe eight row IDs for an exact match. On a miss, the lead needs the
// first larger ID so it can skip the gap in this follower.
static RowID_t AdvanceFollower ( const DecodedPostingRows_t & tTerm, int & i, RowID_t tTarget )
{
	const auto * pRows = tTerm.m_pRows;
	const int iEnd = tTerm.m_iEnd;
	assert ( i<iEnd && tTarget<=pRows[iEnd-1] );
	if ( pRows[i]>=tTarget )
		return pRows[i];

	constexpr int STEP = 8;
	const auto tNeed = _mm_set1_epi32(int(tTarget));
	while ( i+STEP<=iEnd )
	{
		const auto tA = _mm_loadu_si128 ( (const __m128i *)(pRows+i) );
		const auto tB = _mm_loadu_si128 ( (const __m128i *)(pRows+i+4) );
		const auto tLo = _mm_cmpeq_epi32 ( tNeed, tA );
		const auto tHi = _mm_cmpeq_epi32 ( tNeed, tB );
		const uint32_t uMask = _mm_movemask_epi8 ( _mm_packs_epi32 ( tLo, tHi ) );
		if ( uMask )
		{
			// Row IDs are unique. The two set bits identify one packed 16-bit lane.
			i += (sphLog2(uMask)-1)>>1;
			return tTarget;
		}

		if ( pRows[i+STEP-1]>tTarget )
			break;

		i += STEP;
	}

	while ( pRows[i]<tTarget )
		++i;

	return pRows[i];
}


const Operations_t g_tSse2 { IntersectMany<AdvanceFollower> };

}
