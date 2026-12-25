// Copyright (c) 2026, Manticore Software LTD (https://manticoresearch.com)
// All rights reserved
//
// This program is free software; you can redistribute it and/or modify
// it under the terms of the GNU General Public License. You should have
// received a copy of the GPL license along with this program; if you
// did not, you can find it at http://www.gnu.org/

#pragma once

#include "hitref.h"
#include "sphinxsearch.h"
#include "sphinxint.h"

namespace postings
{

// Read ordered positions from an inline reference or the corresponding external hitlist.
class HitCursor_c
{
public:
	HitCursor_c ( ISphQword & tWord, HitRef_c tRef );

	// Consume hits up to and including the first position at or beyond the target.
	template<typename CONTINUE>
	Hitpos_t	AdvanceTo ( Hitpos_t uTarget, DWORD & uReads, int64_t & iHits, CONTINUE fnContinue );

private:
	ISphQword *	m_pWord = nullptr;
	HitRef_c	m_tRef;
};

inline HitCursor_c::HitCursor_c ( ISphQword & tWord, HitRef_c tRef )
	: m_tRef(tRef)
{
	if ( !tRef.IsInline() )
	{
		m_pWord = &tWord;
		tWord.SeekHitlist ( tRef.GetOffset() );
	}
}

template<typename CONTINUE>
Hitpos_t HitCursor_c::AdvanceTo ( Hitpos_t uTarget, DWORD & uReads, int64_t & iHits, CONTINUE fnContinue )
{
	if ( !m_pWord )
	{
		while ( m_tRef.IsInline() )
		{
			++iHits;
			const Hitpos_t uPos = HITMAN::GetPosWithField ( m_tRef.PopHit() );
			if ( uPos>=uTarget )
				return uPos;
		}

		return EMPTY_HIT;
	}

	for ( ;; )
	{
		const Hitpos_t uHit = m_pWord->GetNextHit();
		if ( uHit==EMPTY_HIT || (!(++uReads & 4095) && !fnContinue()) )
			return EMPTY_HIT;

		++iHits;
		const Hitpos_t uPos = HITMAN::GetPosWithField(uHit);
		if ( uPos>=uTarget )
			return uPos;
	}
}

}
