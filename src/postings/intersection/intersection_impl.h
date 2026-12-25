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

#include "intersection.h"
#include "postingwindow.h"

namespace intersection
{

extern const Operations_t g_tGeneric;
#ifdef INTERSECTION_HAVE_SSE2
extern const Operations_t g_tSse2;
#endif

// Save each term's posting index in the same output slot. A rejected candidate
// leaves the slot available for the next row from the leading list.
template<RowID_t (*ADVANCE) ( const DecodedPostingRows_t &, int &, RowID_t )>
Result_t IntersectMany ( DecodedPostingRows_t * pTerms, int iTerms, const MatchWindow_t & tWindow, RowID_t * pRows, RowOrdinals_t * pOrdinals )
{
	assert ( iTerms>=3 && tWindow.m_uEnd<=INVALID_ROWID );

	Result_t tResult { 0, RowID_t(tWindow.m_uEnd) };
	const auto & tLead = pTerms[0];
	int iNext = tLead.m_iBegin;
	while ( iNext<tLead.m_iEnd )
	{
		const int i = iNext++;
		const RowID_t tRow = tLead.m_pRows[i];
		if ( tRow>=tWindow.m_uEnd )
		{
			tResult.m_tNext = tRow;
			break;
		}

		if ( tRow<tWindow.m_tMin || !tLead.PassesFieldCheck(i) )
			continue;

		int iTerm = 1;
		for ( ; iTerm<iTerms; ++iTerm )
		{
			auto & tTerm = pTerms[iTerm];
			int & j = tTerm.m_iBegin;
			const RowID_t tOther = ADVANCE ( tTerm, j, tRow );
			if ( tOther>tRow )
			{
				// This term has no rows in [tRow,tOther). Skip that gap in the lead.
				if ( tOther>=tWindow.m_uEnd )
				{
					tResult.m_tNext = tOther;
					return tResult;
				}

				iNext = tLead.AdvanceTo ( iNext, tOther );
				break;
			}

			if ( !tTerm.PassesFieldCheck(j) )
				break;

			pOrdinals[iTerm][tResult.m_iCount] = uint16_t(j++);
		}

		if ( iTerm==iTerms )
		{
			pOrdinals[0][tResult.m_iCount] = uint16_t(i);
			pRows[tResult.m_iCount++] = tRow;
		}
	}

	return tResult;
}

}
