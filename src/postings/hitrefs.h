// Copyright (c) 2026, Manticore Software LTD (https://manticoresearch.com)
// All rights reserved
//
// This program is free software; you can redistribute it and/or modify
// it under the terms of the GNU General Public License. You should have
// received a copy of the GPL license along with this program; if you
// did not, you can find it at http://www.gnu.org/

#pragma once

#include "shortlist.h"
#include "../std/bitmap/bitmap_count.h"

namespace postings
{

constexpr uint32_t PackSingleFieldHit ( uint32_t uHit )
{
	return ((uHit & 0x7fffffU)<<1) | ((uHit>>23)&1);
}

constexpr uint32_t UnpackInlineHit ( uint32_t uHit, uint32_t uField )
{
	return uField==MAX_FIELDS ? uHit : (uField<<24) | ((uHit&1)<<23) | (uHit>>1);
}

// Random access to the compact inline and external arrays of one leaf.
class HitRefView_c
{
public:
	HitRefView_c() = default;
	HitRefView_c ( const HitRefView_c & ) = delete;
	HitRefView_c & operator= ( const HitRefView_c & ) = delete;

	// Return the .spp offset or tagged inline hit for the posting at this index.
	uint64_t	Get ( unsigned int iIdx ) const;

private:
	friend class Reader_c;

	std::vector<uint8_t> &	GetReadBuffer()	{ return m_dBuffer; }

	void		UseDecodedRefs ( const uint64_t * pRefs );
	void		UseInlineBytes ( const uint8_t * pHits, uint32_t uField );
	uint64_t *	PrepareDecodedRefs();
	uint64_t *	PrepareMixedRefs ( const uint8_t * pBitmap, unsigned int uCount, unsigned int uNumExternal );

	std::vector<uint8_t>					m_dBuffer;	// Encoded hit-reference column for file-backed reads.
	std::array<uint64_t,MAX_VALUES>			m_dValues;	// Decoded .spp offsets followed by tagged inline hits.
	std::array<uint8_t,MAX_VALUES>			m_dIndices;	// For mixed leaves, entry i is the slot in m_dValues for posting i.
	const uint64_t *	m_pRefs = nullptr;				// Points to m_dValues or the reader's decoded references in posting order.
	const uint8_t *		m_pIndices = nullptr;			// Points to m_dIndices when a mixed leaf needs ordinal lookup.
	uint32_t			m_uInlineField = MAX_FIELDS;	// Shared field for one-byte hits, or MAX_FIELDS for packed hits.
	const uint8_t *		m_pInlineBytes = nullptr;		// Points directly to encoded hits when every posting has a one-byte inline hit.
};

inline uint64_t HitRefView_c::Get ( unsigned int iIdx ) const
{
	if ( m_pIndices )
		return m_pRefs[m_pIndices[iIdx]];

	return m_pInlineBytes ? INLINE_HIT | UnpackInlineHit ( m_pInlineBytes[iIdx], m_uInlineField ) : m_pRefs[iIdx];
}

// Decode a packed 32-bit hit from up to five canonical LEB128 bytes.
template<bool CHECKED>
bool InlineHitValue ( Bytes_t & tData, uint32_t & uValue, std::string & sError )
{
	uValue = 0;
	for ( unsigned i=0; i<5; ++i )
	{
		if ( !ShortCheck<CHECKED> ( tData.m_iSize!=0, sError ) )
			return false;

		uint8_t uByte = *tData.m_pData++;
		--tData.m_iSize;
		if ( !ShortCheck<CHECKED> ( i!=4 || uByte<=15, sError ) )
			return false;

		uValue |= uint32_t(uByte&127)<<(7*i);
		if ( !(uByte&128) )
			return ShortCheck<CHECKED> ( !i || uByte!=0, sError );
	}

	return ShortCheck<CHECKED> ( false, sError );
}

// Split a mixed section into its selection bitmap, inline values and external references.
// Count the inline postings so each compact array can be decoded independently.
template<bool CHECKED>
bool ReadMixedHitRefsHeader ( Bytes_t & tData, uint32_t uCount, const uint8_t * & pBitmap, uint32_t & uInline, Bytes_t & tHits, std::string & sError )
{
	uint32_t uBytes = (uCount+7)/8;
	if ( !ShortCheck<CHECKED> ( tData.m_iSize>=uBytes+2, sError ) )
		return false;

	pBitmap = tData.m_pData;
	uint32_t uHitBytes = pBitmap[uBytes] | (uint32_t(pBitmap[uBytes+1])<<8);
	uInline = uint32_t(bitmap::CountBytes ( pBitmap, uBytes ));

	if ( !ShortCheck<CHECKED> ( uInline && uInline<uCount && (!(uCount%8) || !(pBitmap[uBytes-1]>>(uCount%8))) && uHitBytes<=tData.m_iSize-uBytes-2, sError ) )
		return false;

	tHits = { pBitmap+uBytes+2, uHitBytes };
	tData.m_pData += uBytes+2+uHitBytes;
	tData.m_iSize -= uBytes+2+uHitBytes;
	return true;
}

// Decode absolute .spp offsets from short-list varints or a base plus PFOR frames.
template<bool CHECKED, typename FRAME>
bool ReadExternalHitRefs ( Bytes_t & tData, unsigned uCount, bool bShort, uint64_t * pExternal, FRAME fnFrame, std::string & sError )
{
	std::fill_n ( pExternal, uCount, 0 );
	if ( !uCount )
		return true;

	if ( bShort )
	{
		if ( !ShortHitRefs<CHECKED> ( tData, uCount, pExternal, sError ) )
			return false;

		tData.m_iSize = 0;
		return true;
	}

	if ( !ShortCheck<CHECKED> ( tData.m_iSize>=9 && tData.m_pData[8]<=1, sError ) )
		return false;

	uint64_t uBase = 0;
	for ( unsigned i=0; i<8; ++i )
		uBase |= uint64_t(tData.m_pData[i])<<(8*i);

	unsigned uParts = 1+tData.m_pData[8];
	tData.m_pData += 9;
	tData.m_iSize -= 9;
	if ( !ShortCheck<CHECKED> ( uBase && uBase<=INT64_MAX, sError ) )
		return false;

	alignas(16) std::array<uint32_t,MAX_VALUES> dValues;
	for ( unsigned part=0; part<uParts; ++part )
	{
		if ( !fnFrame ( StreamDesc_t{Codec_e::PFOR}, tData, dValues.data(), uCount, sError ) )
			return false;

		for ( unsigned i=0; i<uCount; ++i )
			pExternal[i] |= uint64_t(dValues[i])<<(32*part);
	}

	for ( unsigned i=0; i<uCount; ++i )
	{
		if ( !ShortCheck<CHECKED> ( pExternal[i]<=uint64_t(INT64_MAX)-uBase, sError ) )
			return false;

		pExternal[i] += uBase;
	}

	return true;
}

// Restore posting order, tagging inline hits and interleaving decoded external offsets.
// All-inline sections fill every output entry directly from the inline values.
template<bool CHECKED>
bool MergeInlineHitRefs ( Bytes_t & tHits, HitRefMode_e eMode, const uint8_t * pBitmap, uint32_t uCount, const uint64_t * pExternal, uint64_t * pRefs, std::string & sError, uint32_t uField )
{
	uint32_t uNext = 0;
	for ( uint32_t i=0; i<uCount; ++i )
	{
		if ( eMode==HitRefMode_e::ALL_INLINE || (pBitmap && (pBitmap[i/8] & (1U<<(i%8)))) )
		{
			if ( !ShortCheck<CHECKED> ( tHits.m_iSize!=0, sError ) )
				return false;

			uint32_t uHit = *tHits.m_pData;
			if ( uHit<128 )
			{
				++tHits.m_pData;
				--tHits.m_iSize;
			} else if ( !InlineHitValue<CHECKED> ( tHits, uHit, sError ) )
				return false;

			if ( !ShortCheck<CHECKED> ( uField==MAX_FIELDS || uHit<=0xffffffU, sError ) )
				return false;

			uHit = UnpackInlineHit ( uHit, uField );
			if ( !ShortCheck<CHECKED> ( uHit!=0, sError ) )
				return false;

			pRefs[i] = INLINE_HIT | uHit;
		} else
			pRefs[i] = pExternal[uNext++];
	}

	return ShortCheck<CHECKED> ( !tHits.m_iSize, sError );
}

// Read inline positions and external bookmarks without reading the TF column.
template<bool CHECKED, typename FRAME>
bool ReadInlineHitRefs ( Bytes_t tData, uint32_t uCount, bool bShort, uint64_t * pRefs, FRAME fnFrame, std::string & sError, uint32_t uField )
{
	if ( !ShortCheck<CHECKED> ( tData.m_iSize && tData.m_pData[0]<=uint8_t(HitRefMode_e::MIXED), sError ) )
		return false;

	auto eMode = HitRefMode_e(*tData.m_pData++);
	--tData.m_iSize;

	const uint8_t * pBitmap = nullptr;
	uint32_t uInline = eMode==HitRefMode_e::ALL_INLINE ? uCount : 0;
	Bytes_t tHits;
	if ( eMode==HitRefMode_e::MIXED )
	{
		if ( !ReadMixedHitRefsHeader<CHECKED> ( tData, uCount, pBitmap, uInline, tHits, sError ) )
			return false;
	} else if ( eMode==HitRefMode_e::ALL_INLINE )
	{
		tHits = tData;
		tData.m_iSize = 0;
	}

	// External-only sections decode directly into the output; mixed sections
	// need a compact temporary array before restoring posting order.
	std::array<uint64_t,MAX_VALUES> dExternal;
	uint64_t * pExternal = eMode==HitRefMode_e::ALL_EXTERNAL ? pRefs : dExternal.data();
	if ( !ReadExternalHitRefs<CHECKED> ( tData, uCount-uInline, bShort, pExternal, fnFrame, sError ) )
		return false;

	if ( uInline && !MergeInlineHitRefs<CHECKED> ( tHits, eMode, pBitmap, uCount, pExternal, pRefs, sError, uField ) )
		return false;

	return ShortCheck<CHECKED> ( !tData.m_iSize, sError );
}

}
