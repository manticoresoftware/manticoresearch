// Copyright (c) 2026, Manticore Software LTD (https://manticoresearch.com)
// All rights reserved
//
// This program is free software; you can redistribute it and/or modify
// it under the terms of the GNU General Public License. You should have
// received a copy of the GPL license along with this program; if you
// did not, you can find it at http://www.gnu.org/

#include "codec.h"
#include "packing.h"

#include <algorithm>
#include <cassert>
#include <array>
#include <cstring>
#include <limits>

namespace postings
{
namespace
{

constexpr uint8_t PACKED_CONSTANT = 33;
constexpr uint8_t PACKED_VARINT = 34;


bool Fail ( std::string & sError, const char * sMessage )
{
	sError = sMessage;
	return false;
}

uint32_t ReadLE ( const uint8_t * pData, unsigned uBytes )
{
	uint32_t uValue = 0;
	for ( unsigned i=0; i<uBytes; ++i )
		uValue |= uint32_t(pData[i])<<(i*8);

	return uValue;
}

void WriteLE ( uint8_t * pData, uint32_t uValue, unsigned uBytes )
{
	for ( unsigned i=0; i<uBytes; ++i )
		pData[i] = uint8_t(uValue>>(i*8));
}

bool IsKnownCodec ( Codec_e eCodec )
{
	return eCodec==Codec_e::FOR || eCodec==Codec_e::PFOR || eCodec==Codec_e::VARINT || eCodec==Codec_e::CONSTANT || eCodec==Codec_e::BASE_DELTA || eCodec==Codec_e::INLINE_HITS;
}

unsigned Width ( uint32_t uValue )
{
	unsigned uWidth = 0;
	while ( uValue )
	{
		++uWidth;
		uValue >>= 1;
	}

	return uWidth;
}

size_t PackedBytes ( size_t iCount, unsigned uWidth )
{
	assert ( iCount%128==0 );
	return (iCount/128)*16*uWidth;
}

void Pack ( const uint32_t * pValues, size_t iCount, unsigned uWidth, uint8_t * pOutput, const Packing_t & tPacking )
{
	alignas(16) uint32_t dValues[128];
	alignas(16) uint32_t dPacked[128];
	for ( size_t i=0; i<iCount; i+=128 )
	{
		std::copy_n ( pValues+i, 128, dValues );
		tPacking.m_fnPack ( dValues, dPacked, uWidth );
		for ( unsigned j=0; j<4*uWidth; ++j )
			WriteLE ( pOutput+j*4, dPacked[j], 4 );

		pOutput += 16*uWidth;
	}
}


void Unpack ( const uint8_t * pInput, size_t iCount, unsigned uWidth, uint32_t * pValues, const Packing_t & tPacking )
{
	alignas(16) uint32_t dPacked[128];
	alignas(16) uint32_t dValues[128];
	for ( size_t i=0; i<iCount; i+=128 )
	{
		for ( unsigned j=0; j<4*uWidth; ++j )
			dPacked[j] = ReadLE ( pInput+j*4, 4 );

		if ( !(uintptr_t(pValues+i)&15) )
			tPacking.m_fnUnpack ( dPacked, pValues+i, uWidth );
		else
		{
			tPacking.m_fnUnpack ( dPacked, dValues, uWidth );
			std::copy_n ( dValues, 128, pValues+i );
		}

		pInput += 16*uWidth;
	}
}


bool ReadVarints ( VecTraits_T<const BYTE> tInput, size_t iCount, uint32_t * pOutput )
{
	size_t iPos = 0;
	for ( size_t i=0; i<iCount; ++i )
	{
		uint32_t uValue = 0;
		unsigned j = 0;
		for ( ; j<5; ++j )
		{
			if ( iPos==tInput.GetLengthBytes() )
				return false;

			const uint8_t uByte = tInput[iPos++];
			if ( j==4 && uByte>15 )
				return false;

			uValue |= uint32_t(uByte & 127)<<(7*j);
			if ( !(uByte & 128) )
			{
				if ( j && !uByte )
					return false; // reject noncanonical overlong encodings

				break;
			}
		}

		if ( j==5 )
			return false;

		if ( pOutput )
			pOutput[i] = uValue;
	}

	return iPos==tInput.GetLengthBytes();
}

struct Choice_t
{
	unsigned m_uWidth;
	unsigned m_uExceptions;
	size_t m_iBytes;
};

Choice_t ChoosePacked ( const uint32_t * pValues, size_t iCount, bool bExceptions )
{
	uint32_t uUnion = 0;
	for ( size_t i=0; i<iCount; ++i )
		uUnion |= pValues[i];

	const unsigned uMaxWidth = Width(uUnion);
	Choice_t tBest { uMaxWidth, 0, PackedBytes ( iCount, uMaxWidth ) };
	if ( !bExceptions )
		return tBest;

	for ( unsigned b=0; b<uMaxWidth; ++b )
	{
		unsigned uExceptions = 0;
		bool bFits = true;
		for ( size_t i=0; i<iCount; ++i )
		{
			const uint32_t uHigh = pValues[i]>>b;
			if ( uHigh && (++uExceptions>7 || uHigh>255) )
			{
				bFits = false;
				break;
			}
		}

		const size_t iBytes = PackedBytes ( iCount, b )+uExceptions*2;
		if ( bFits && iBytes<tBest.m_iBytes )
			tBest = { b, uExceptions, iBytes };
	}

	return tBest;
}


void AppendVarint ( std::vector<uint8_t> & dOutput, uint32_t uValue )
{
	while ( uValue>=128 )
	{
		dOutput.push_back ( uint8_t(uValue & 127) | 128 );
		uValue >>= 7;
	}

	dOutput.push_back ( uint8_t(uValue) );
}


void DecodeVarints ( VecTraits_T<const BYTE> tInput, size_t iCount, uint32_t * pOutput )
{
	const uint8_t * p = tInput.Begin();
	for ( unsigned i=0; i<iCount; ++i )
	{
		uint32_t uValue = 0;
		unsigned uShift = 0;
		uint8_t uByte;
		do
		{
			assert ( p<tInput.End() && uShift<35 );
			uByte = *p++;
			uValue |= uint32_t(uByte&127)<<uShift;
			uShift += 7;
		} while ( uByte&128 );
		pOutput[i] = uValue;
	}
}


void DecodePayload ( StreamDesc_t tStream, const IntegerDesc_t & tDesc, uint32_t * pOutput, const Packing_t & tPacking )
{
	const auto & tPayload = tDesc.m_tPayload;
	bool bPacked = tStream.m_eCodec==Codec_e::FOR || tStream.m_eCodec==Codec_e::PFOR;
	if ( bPacked && tDesc.m_uWidth==PACKED_CONSTANT )
	{
		uint32_t uValue;
		DecodeVarints ( tPayload, 1, &uValue );
		std::fill_n ( pOutput, tDesc.m_uCount, uValue );
	} else if ( tStream.m_eCodec==Codec_e::CONSTANT )
		std::fill_n ( pOutput, tDesc.m_uCount, ReadLE ( tPayload.Begin(), 4 ) );
	else if ( tStream.m_eCodec==Codec_e::VARINT || (bPacked && tDesc.m_uWidth==PACKED_VARINT) )
		DecodeVarints ( tPayload, tDesc.m_uCount, pOutput );
	else
	{
		const size_t iPackedCount = tDesc.m_uCount/128*128;
		if ( tPayload.IsEmpty() )
		{
			std::fill_n ( pOutput, iPackedCount, 0 );
			return;
		}

		Unpack ( tPayload.Begin(), iPackedCount, tDesc.m_uWidth, pOutput, tPacking );

		const size_t iPacked = PackedBytes ( iPackedCount, tDesc.m_uWidth );
		const uint8_t * pExceptions = tPayload.Begin()+iPacked;
		for ( unsigned i=0; i<tDesc.m_uExceptions; ++i )
			pOutput[pExceptions[2*i]] |= uint32_t(pExceptions[2*i+1])<<tDesc.m_uWidth;

		const size_t iTail = iPacked+tDesc.m_uExceptions*2;
		DecodeVarints ( tPayload.Slice(iTail), tDesc.m_uCount-iPackedCount, pOutput+iPackedCount );
	}
}

}


bool WriteStreamDescriptor ( StreamDesc_t tStream, std::vector<uint8_t> & dOutput, std::string & sError )
{
	sError.clear();
	if ( !IsKnownCodec(tStream.m_eCodec) )
		return Fail ( sError, "Unknown stream codec" );

	std::vector<uint8_t> dEncoded(STREAM_DESCRIPTOR_SIZE);
	WriteLE ( dEncoded.data(), uint16_t(tStream.m_eCodec), STREAM_DESCRIPTOR_SIZE );
	dOutput.swap(dEncoded);
	return true;
}


bool ReadStreamDescriptor ( VecTraits_T<const BYTE> tInput, StreamDesc_t & tStream, std::string & sError )
{
	sError.clear();
	assert ( tInput.Begin() && tInput.GetLengthBytes()==STREAM_DESCRIPTOR_SIZE );

	const Codec_e eCodec = Codec_e(ReadLE ( tInput.Begin(), STREAM_DESCRIPTOR_SIZE ));
	if ( !IsKnownCodec(eCodec) )
		return Fail ( sError, "Unknown stream codec" );

	tStream.m_eCodec = eCodec;
	return true;
}


bool EncodeIntegers ( StreamDesc_t tStream, const uint32_t * pValues, size_t iCount, std::vector<uint8_t> & dOutput, std::string & sError, Backend_e eBackend )
{
	sError.clear();
	const auto * pPacking = GetPacking(eBackend);
	assert ( pValues && iCount && iCount<=MAX_VALUES );
	if ( !pPacking )
		return Fail ( sError, "Unavailable packing backend" );

	const Codec_e eCodec = tStream.m_eCodec;
	if ( !IsKnownCodec(eCodec) || eCodec==Codec_e::BASE_DELTA || eCodec==Codec_e::INLINE_HITS )
		return Fail ( sError, "Unknown stream codec" );

	bool bPacked = eCodec==Codec_e::FOR || eCodec==Codec_e::PFOR;
	bool bConstant = (bPacked || eCodec==Codec_e::CONSTANT) && std::all_of ( pValues+1, pValues+iCount, [pValues] ( uint32_t uValue ) { return uValue==pValues[0]; } );
	std::vector<uint8_t> dEncoded ( INTEGER_HEADER_SIZE, 0 );
	if ( eCodec==Codec_e::CONSTANT )
	{
		if ( !bConstant )
			return Fail ( sError, "Nonconstant block in constant stream" );

		dEncoded.resize(INTEGER_HEADER_SIZE+4);
		WriteLE ( dEncoded.data()+INTEGER_HEADER_SIZE, pValues[0], 4 );
	} else if ( bPacked && bConstant )
	{
		dEncoded[0] = PACKED_CONSTANT;
		AppendVarint ( dEncoded, pValues[0] );
	} else
	{
		size_t iPackedCount = bPacked ? iCount/128*128 : 0;
		if ( iPackedCount )
		{
			auto tChoice = ChoosePacked ( pValues, iPackedCount, eCodec==Codec_e::PFOR );
			dEncoded[0] = uint8_t(tChoice.m_uWidth);
			dEncoded[1] = uint8_t(tChoice.m_uExceptions);
			dEncoded.resize(INTEGER_HEADER_SIZE+tChoice.m_iBytes);

			uint8_t * pOut = dEncoded.data()+INTEGER_HEADER_SIZE;
			Pack ( pValues, iPackedCount, tChoice.m_uWidth, pOut, *pPacking );
			pOut += PackedBytes ( iPackedCount, tChoice.m_uWidth );
			if ( tChoice.m_uExceptions )
				for ( size_t i=0; i<iPackedCount; ++i )
				{
					const uint32_t uHigh = pValues[i]>>tChoice.m_uWidth;
					if ( uHigh )
					{
						*pOut++ = uint8_t(i);
						*pOut++ = uint8_t(uHigh);
					}
				}
		} else if ( bPacked )
			dEncoded[0] = PACKED_VARINT;

		for ( size_t i=iPackedCount; i<iCount; ++i )
			AppendVarint ( dEncoded, pValues[i] );
	}

	WriteLE ( dEncoded.data()+2, uint32_t(iCount), 2 );
	WriteLE ( dEncoded.data()+4, uint32_t(dEncoded.size()-INTEGER_HEADER_SIZE), 2 );

	dOutput.swap(dEncoded);
	return true;
}


bool InspectIntegers ( StreamDesc_t tStream, VecTraits_T<const BYTE> tInput, IntegerDesc_t & tDesc, std::string & sError )
{
	sError.clear();
	if ( !tInput.Begin() || tInput.GetLengthBytes()<INTEGER_HEADER_SIZE )
		return Fail ( sError, "Truncated integer header" );

	const auto * p = tInput.Begin();
	IntegerDesc_t tParsed { p[0], p[1], uint16_t(ReadLE ( p+2, 2 )), { p+6, ReadLE ( p+4, 2 ) } };
	if ( !IsKnownCodec(tStream.m_eCodec) || tStream.m_eCodec==Codec_e::BASE_DELTA || tStream.m_eCodec==Codec_e::INLINE_HITS )
		return Fail ( sError, "Unknown stream codec" );

	if ( !tParsed.m_uCount || tParsed.m_uCount>MAX_VALUES || tParsed.m_tPayload.GetLengthBytes()!=tInput.GetLengthBytes()-INTEGER_HEADER_SIZE )
		return Fail ( sError, "Invalid integer count or payload length" );

	bool bPacked = tStream.m_eCodec==Codec_e::FOR || tStream.m_eCodec==Codec_e::PFOR;
	if ( bPacked && tParsed.m_uWidth>=PACKED_CONSTANT )
	{
		if ( tParsed.m_uExceptions || (tParsed.m_uWidth!=PACKED_CONSTANT && tParsed.m_uWidth!=PACKED_VARINT) || (tParsed.m_uWidth==PACKED_VARINT && tParsed.m_uCount>=128) || !ReadVarints ( tParsed.m_tPayload, tParsed.m_uWidth==PACKED_CONSTANT ? 1 : tParsed.m_uCount, nullptr ) )
			return Fail ( sError, "Invalid constant or short array" );

		tDesc = tParsed;
		return true;
	}

	if ( bPacked )
	{
		if ( tParsed.m_uWidth>32 || tParsed.m_uExceptions>7 ||
			(tStream.m_eCodec==Codec_e::FOR && tParsed.m_uExceptions) || (tParsed.m_uWidth==32 && tParsed.m_uExceptions) )
			return Fail ( sError, "Invalid packing width or exception count" );

		const size_t iPackedCount = tParsed.m_uCount/128*128;
		const size_t iPacked = PackedBytes ( iPackedCount, tParsed.m_uWidth );
		const size_t iPrefix = iPacked+tParsed.m_uExceptions*2;
		if ( !iPackedCount || iPrefix>tParsed.m_tPayload.GetLengthBytes() )
			return Fail ( sError, "Invalid packed payload length" );

		const uint8_t * pExceptions = p+INTEGER_HEADER_SIZE+iPacked;
		int iPrevious = -1;
		for ( unsigned i=0; i<tParsed.m_uExceptions; ++i )
		{
			const unsigned uOrdinal = pExceptions[2*i], uHigh = pExceptions[2*i+1];
			if ( int(uOrdinal)<=iPrevious || uOrdinal>=iPackedCount || !uHigh || uHigh>(UINT32_MAX>>tParsed.m_uWidth) )
				return Fail ( sError, "Invalid exception ordinal or high bits" );

			iPrevious = int(uOrdinal);
		}

		if ( !ReadVarints ( tInput.Slice ( INTEGER_HEADER_SIZE+iPrefix ), tParsed.m_uCount-iPackedCount, nullptr ) )
			return Fail ( sError, "Invalid varint tail" );
	} else
	{
		if ( tParsed.m_uWidth || tParsed.m_uExceptions )
			return Fail ( sError, "Invalid unpacked metadata" );

		if ( tStream.m_eCodec==Codec_e::CONSTANT )
		{
			if ( tParsed.m_tPayload.GetLengthBytes()!=4 )
				return Fail ( sError, "Invalid constant length" );
		} else if ( tStream.m_eCodec==Codec_e::VARINT )
		{
			if ( !ReadVarints ( tParsed.m_tPayload, tParsed.m_uCount, nullptr ) )
				return Fail ( sError, "Invalid varint stream" );
		} else
			return Fail ( sError, "Unknown integer codec" );
	}

	tDesc = tParsed;
	return true;
}


bool DecodeIntegersInto ( StreamDesc_t tStream, VecTraits_T<const BYTE> tInput, uint32_t * pOutput, size_t iCapacity, std::string & sError, Backend_e eBackend )
{
#ifndef NDEBUG
	IntegerDesc_t tChecked;
	assert ( InspectIntegers ( tStream, tInput, tChecked, sError ) );
#endif
	const auto * p = tInput.Begin();
	IntegerDesc_t tDesc { p[0], p[1], uint16_t(ReadLE(p+2,2)), { p+INTEGER_HEADER_SIZE, ReadLE(p+4,2) } };
	const auto * pPacking = GetPacking(eBackend);
	assert ( pOutput && pPacking && iCapacity>=tDesc.m_uCount );
	(void)iCapacity;
	(void)sError;
	assert ( uintptr_t(pOutput)>=uintptr_t(p) ? uintptr_t(pOutput)-uintptr_t(p)>=tInput.GetLengthBytes() : uintptr_t(p)-uintptr_t(pOutput)>=size_t(tDesc.m_uCount)*sizeof(uint32_t) );
	DecodePayload ( tStream, tDesc, pOutput, *pPacking );
	return true;
}


bool DecodeIntegers ( StreamDesc_t tStream, VecTraits_T<const BYTE> tInput, uint32_t * pOutput, size_t iCapacity, std::string & sError, Backend_e eBackend )
{
	alignas(16) uint32_t dValues[MAX_VALUES];
	DecodeIntegersInto ( tStream, tInput, dValues, MAX_VALUES, sError, eBackend );
	unsigned uCount = ReadLE(tInput.Begin()+2,2);
	assert ( pOutput && iCapacity>=uCount );
	(void)iCapacity;
	std::copy_n ( dValues, uCount, pOutput );
	return true;
}


bool EncodeRows ( StreamDesc_t tStream, const uint32_t * pRows, size_t iCount, std::vector<uint8_t> & dOutput, std::string & sError, Rows_e eKind, Backend_e eBackend )
{
	sError.clear();
	assert ( pRows && iCount && iCount<=MAX_VALUES );
	if ( !GetPacking(eBackend) )
		return Fail ( sError, "Unavailable packing backend" );

	uint32_t dDeltas[MAX_VALUES] {};
	for ( size_t i=0; i<iCount; ++i )
	{
		assert ( pRows[i]!=UINT32_MAX && (!i || pRows[i]>pRows[i-1]) );

		if ( i )
			dDeltas[i] = pRows[i]-pRows[i-1];
	}

	const uint64_t uSpan = uint64_t(pRows[iCount-1])-pRows[0]+1;
	std::vector<uint8_t> dPayload;
	if ( !EncodeIntegers ( tStream, dDeltas, iCount, dPayload, sError, eBackend ) )
		return false;

	if ( eKind==Rows_e::AUTO )
	{
		eKind = Rows_e::DELTA;
		if ( uSpan==iCount )
			eKind = Rows_e::RANGE;
		else if ( uSpan<=iCount*32 && (uSpan+7)/8<dPayload.size() )
			eKind = Rows_e::BITMAP;
	}

	if ( eKind==Rows_e::RANGE )
	{
		if ( uSpan!=iCount )
			return Fail ( sError, "Nonconsecutive range" );

		dPayload.clear();
	} else if ( eKind==Rows_e::BITMAP )
	{
		if ( uSpan>MAX_BITMAP_BITS || uSpan>iCount*32 )
			return Fail ( sError, "Bitmap span exceeds block bound" );

		dPayload.assign ( size_t((uSpan+7)/8), 0 );
		for ( size_t i=0; i<iCount; ++i )
		{
			const uint32_t uBit = pRows[i]-pRows[0];
			dPayload[uBit/8] |= uint8_t(1u<<(uBit%8));
		}
	} else if ( eKind!=Rows_e::DELTA )
		return Fail ( sError, "Unknown row representation" );

	std::vector<uint8_t> dEncoded ( ROW_HEADER_SIZE+dPayload.size(), 0 );
	std::memcpy ( dEncoded.data(), "PST1", 4 );
	dEncoded[4] = 1;
	dEncoded[5] = uint8_t(eKind);
	WriteLE ( dEncoded.data()+6, uint32_t(iCount), 2 );
	WriteLE ( dEncoded.data()+8, pRows[0], 4 );
	WriteLE ( dEncoded.data()+12, pRows[iCount-1], 4 );
	WriteLE ( dEncoded.data()+16, uint32_t(dPayload.size()), 4 );
	std::copy ( dPayload.begin(), dPayload.end(), dEncoded.begin()+ROW_HEADER_SIZE );
	dOutput.swap(dEncoded);
	return true;
}


static bool ParseRows ( StreamDesc_t tStream, VecTraits_T<const BYTE> tInput, RowBlock_t & tBlock, uint32_t * pRows, std::string & sError, const Packing_t & tPacking )
{
	sError.clear();
	if ( !tInput.Begin() || tInput.GetLengthBytes()<ROW_HEADER_SIZE || std::memcmp ( tInput.Begin(), "PST1", 4 ) || tInput[4]!=1 )
		return Fail ( sError, "Invalid row block magic/version or truncated header" );

	if ( !IsKnownCodec(tStream.m_eCodec) || tStream.m_eCodec==Codec_e::BASE_DELTA || tStream.m_eCodec==Codec_e::INLINE_HITS )
		return Fail ( sError, "Unknown stream codec" );

	const auto * p = tInput.Begin();
	RowBlock_t tParsed { Rows_e(p[5]), uint16_t(ReadLE ( p+6, 2 )), ReadLE ( p+8, 4 ), ReadLE ( p+12, 4 ), { p+20, ReadLE ( p+16, 4 ) } };
	if ( !tParsed.m_uCount || tParsed.m_uCount>MAX_VALUES || tParsed.m_uFirst>tParsed.m_uLast ||
		tParsed.m_uLast==UINT32_MAX || tParsed.m_tPayload.GetLengthBytes()!=tInput.GetLengthBytes()-20 )
		return Fail ( sError, "Invalid row bounds, count or length" );

	const uint64_t uSpan = uint64_t(tParsed.m_uLast)-tParsed.m_uFirst+1;
	if ( tParsed.m_eKind==Rows_e::DELTA )
	{
		IntegerDesc_t tDesc;
		if ( !InspectIntegers ( tStream, tParsed.m_tPayload, tDesc, sError ) )
			return false;

		if ( tDesc.m_uCount!=tParsed.m_uCount )
			return Fail ( sError, "Row/delta count mismatch" );

		uint32_t dDeltas[MAX_VALUES];
		DecodePayload ( tStream, tDesc, dDeltas, tPacking );
		if ( dDeltas[0] )
			return Fail ( sError, "First delta must be zero" );

		uint64_t uRow = tParsed.m_uFirst;
		for ( unsigned i=0; i<tParsed.m_uCount; ++i )
		{
			if ( i && !dDeltas[i] )
				return Fail ( sError, "Nonincreasing row delta" );

			uRow += dDeltas[i];
			if ( uRow>tParsed.m_uLast )
				return Fail ( sError, "Row delta overflows endpoint" );

			if ( pRows )
				pRows[i] = uint32_t(uRow);
		}

		if ( uRow!=tParsed.m_uLast )
			return Fail ( sError, "Row endpoint mismatch" );
	} else if ( tParsed.m_eKind==Rows_e::RANGE )
	{
		if ( uSpan!=tParsed.m_uCount || !tParsed.m_tPayload.IsEmpty() )
			return Fail ( sError, "Invalid range" );

		if ( pRows )
			for ( unsigned i=0; i<tParsed.m_uCount; ++i )
				pRows[i] = tParsed.m_uFirst+i;
	} else if ( tParsed.m_eKind==Rows_e::BITMAP )
	{
		const auto & tPayload = tParsed.m_tPayload;
		if ( uSpan>MAX_BITMAP_BITS || uSpan>tParsed.m_uCount*32u || tPayload.GetLengthBytes()!=(uSpan+7)/8 ||
			!(tPayload[0] & 1) || !(tPayload[(uSpan-1)/8] & (1u<<((uSpan-1)%8))) )
			return Fail ( sError, "Invalid bitmap span, size or endpoints" );

		unsigned uCount = 0;
		for ( size_t i=0; i<tPayload.GetLengthBytes()*8; ++i )
			if ( tPayload[i/8] & (1u<<(i%8)) )
			{
				if ( i>=uSpan || uCount==tParsed.m_uCount )
					return Fail ( sError, "Invalid bitmap padding or cardinality" );

				if ( pRows )
					pRows[uCount] = tParsed.m_uFirst+uint32_t(i);
				++uCount;
			}

		if ( uCount!=tParsed.m_uCount )
			return Fail ( sError, "Bitmap cardinality mismatch" );
	} else
		return Fail ( sError, "Unknown row representation" );

	tBlock = tParsed;
	return true;
}

bool InspectRows ( StreamDesc_t tStream, VecTraits_T<const BYTE> tInput, RowBlock_t & tBlock, std::string & sError )
{
	return ParseRows ( tStream, tInput, tBlock, nullptr, sError, *GetPacking(Backend_e::AUTO) );
}


bool DecodeRowsInto ( StreamDesc_t tStream, VecTraits_T<const BYTE> tInput, uint32_t * pOutput, size_t iCapacity, std::string & sError, Backend_e eBackend )
{
#ifndef NDEBUG
	RowBlock_t tChecked;
	assert ( InspectRows ( tStream, tInput, tChecked, sError ) );
#endif
	const uint8_t * p = tInput.Begin();
	unsigned uCount = ReadLE(p+6,2);
	uint32_t uFirst = ReadLE(p+8,4);
	const auto * pPacking = GetPacking(eBackend);
	assert ( pOutput && pPacking && iCapacity>=uCount );
	(void)iCapacity;
	(void)sError;
	assert ( uintptr_t(pOutput)>=uintptr_t(p) ? uintptr_t(pOutput)-uintptr_t(p)>=tInput.GetLengthBytes() : uintptr_t(p)-uintptr_t(pOutput)>=size_t(uCount)*sizeof(uint32_t) );
	if ( Rows_e(p[5])==Rows_e::DELTA )
	{
		const uint8_t * q = p+ROW_HEADER_SIZE;
		IntegerDesc_t tDesc { q[0], q[1], uint16_t(ReadLE(q+2,2)), { q+INTEGER_HEADER_SIZE, ReadLE(q+4,2) } };
		DecodePayload ( tStream, tDesc, pOutput, *pPacking );
		uint32_t uRow = uFirst;
		for ( unsigned i=0; i<uCount; ++i )
		{
			uRow += pOutput[i];
			pOutput[i] = uRow;
		}
	} else if ( Rows_e(p[5])==Rows_e::RANGE )
	{
		for ( unsigned i=0; i<uCount; ++i )
			pOutput[i] = uFirst+i;
	} else
	{
		assert ( Rows_e(p[5])==Rows_e::BITMAP );
		unsigned iRow = 0;
		size_t n = ReadLE(p+16,4);
		for ( size_t i=0; i<n*8; ++i )
			if ( p[ROW_HEADER_SIZE+i/8] & (1U<<(i%8)) )
			{
				assert ( iRow<uCount );
				pOutput[iRow++] = uFirst+uint32_t(i);
			}

		assert ( iRow==uCount );
	}

	return true;
}


bool DecodeRows ( StreamDesc_t tStream, VecTraits_T<const BYTE> tInput, uint32_t * pOutput, size_t iCapacity, std::string & sError, Backend_e eBackend )
{
	alignas(16) uint32_t dRows[MAX_VALUES];
	DecodeRowsInto ( tStream, tInput, dRows, MAX_VALUES, sError, eBackend );
	unsigned uCount = ReadLE(tInput.Begin()+6,2);
	assert ( pOutput && iCapacity>=uCount );
	(void)iCapacity;
	std::copy_n ( dRows, uCount, pOutput );
	return true;
}


}
