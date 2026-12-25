// Copyright (c) 2026, Manticore Software LTD (https://manticoresearch.com)
// All rights reserved
//
// This program is free software; you can redistribute it and/or modify
// it under the terms of the GNU General Public License. You should have
// received a copy of the GPL license along with this program; if you
// did not, you can find it at http://www.gnu.org/

#pragma once

#include <cassert>
#include <cstdint>

namespace postings
{

constexpr uint64_t INLINE_HIT = uint64_t(1)<<63;
constexpr uint32_t MAX_DIRECT_HITS = 3;

// A posting's external hitlist offset or up to three inline hits in the same field.
class HitRef_c
{
public:
	HitRef_c() = default;
	explicit HitRef_c ( uint64_t uRef ) : m_uRef(uRef) {}

	bool		IsInline() const		{ return (m_uRef & INLINE_HIT)!=0; }
	bool		IsSingle() const		{ return (m_uRef>>32)==(INLINE_HIT>>32); }
	uint64_t	GetOffset() const		{ assert ( !IsInline() ); return m_uRef; }
	uint32_t	GetFirstHit() const		{ assert ( IsInline() ); return uint32_t(m_uRef); }

	// Consume the first hit and promote the next compact position to a full hit.
	uint32_t	PopHit();

private:
	uint64_t	m_uRef = 0;
};

inline uint32_t HitRef_c::PopHit()
{
	assert ( IsInline() );
	const uint32_t uHit = uint32_t(m_uRef);
	const uint32_t uNext = uint8_t(m_uRef>>32);
	m_uRef = uNext ? (m_uRef & (INLINE_HIT | 0xff000000U)) | ((uNext&1)<<23) | (uNext>>1) | (uint64_t(uint8_t(m_uRef>>40))<<32) : 0;
	return uHit;
}

}
