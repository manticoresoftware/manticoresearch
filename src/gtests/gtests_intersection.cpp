//
// Copyright (c) 2026, Manticore Software LTD (https://manticoresearch.com)
// All rights reserved
//
// This program is free software; you can redistribute it and/or modify
// it under the terms of the GNU General Public License. You should have
// received a copy of the GPL license along with this program; if you
// did not, you can find it at http://www.gnu.org/
//

#include <gtest/gtest.h>
#include "postingwindow.h"
#include "postings/intersection/intersection.h"

#include <algorithm>
#include <random>

namespace
{

using namespace intersection;

TEST ( PostingIntersection, SelectBackend )
{
	const auto * pGeneric = GetOperations(postings::Backend_e::SCALAR);
	const auto * pSimd = GetOperations(postings::Backend_e::SIMD);
	ASSERT_NE ( pGeneric, nullptr );
	EXPECT_EQ ( &GetOperations(), pSimd ? pSimd : pGeneric );
	EXPECT_EQ ( &GetOperations(), GetOperations(postings::Backend_e::AUTO) );
}


TEST ( PostingIntersection, ResumeAfterGap )
{
	const uint32_t dLead[] = { 2, 4, 9, 15, 70 };
	const uint32_t dFollower[] = { 1, 2, 3, 4, 31, 32, 33, 34, 35, 36, 37, 38 };
	const uint32_t dFields[12] = { 0, 0, 0, 1 };
	for ( auto eBackend : { postings::Backend_e::SCALAR, postings::Backend_e::SIMD } )
	{
		const auto * pOps = GetOperations(eBackend);
		if ( !pOps )
			continue;

		DecodedPostingRows_t dTerms[] = {
			{ dLead, nullptr, 0, 0, 5 },
			{ dFollower, nullptr, 0, 1, 12 },
			{ dFollower, dFields, 1, 1, 12 }
		};
		RowID_t dRows[5];
		RowOrdinals_t dOrdinals[3];
		auto tResult = pOps->m_fnIntersectMany ( dTerms, 3, { 0, 2, 16 }, dRows, dOrdinals );
		ASSERT_EQ ( tResult.m_iCount, 1 );
		EXPECT_EQ ( tResult.m_tNext, 31u );
		EXPECT_EQ ( dRows[0], 4u );
		EXPECT_EQ ( dOrdinals[0][0], 1 );
		EXPECT_EQ ( dOrdinals[1][0], 3 );
		EXPECT_EQ ( dOrdinals[2][0], 3 );
	}
}


constexpr int MAX_TERMS = 8;
constexpr int ROWS = postings::MAX_VALUES;
using Terms_t = std::array<DecodedPostingRows_t,MAX_TERMS>;


void CheckIntersection ( const Terms_t & dTerms, int iTerms, const MatchWindow_t & tWindow, IntersectMany_fn fnIntersect )
{
	auto dCursors = dTerms;
	RowID_t dMatches[ROWS];
	RowOrdinals_t dOrdinals[MAX_TERMS];
	auto tResult = fnIntersect ( dCursors.data(), iTerms, tWindow, dMatches, dOrdinals );
	EXPECT_EQ ( tResult.m_tNext, tWindow.m_uEnd );

	// Check the returned ordinals against independent lookups in the original leaves.
	int iExpected = 0;
	for ( RowID_t tRow=tWindow.m_tMin; tRow<tWindow.m_uEnd; ++tRow )
	{
		int dExpected[MAX_TERMS];
		int i = 0;
		for ( ; i<iTerms; ++i )
		{
			const auto & tTerm = dTerms[i];
			const auto * pEnd = tTerm.m_pRows+tTerm.m_iEnd;
			const auto * p = std::lower_bound ( tTerm.m_pRows+tTerm.m_iBegin, pEnd, tRow );
			dExpected[i] = int(p-tTerm.m_pRows);
			if ( p==pEnd || *p!=tRow || !tTerm.PassesFieldCheck(dExpected[i]) )
				break;
		}

		if ( i!=iTerms )
			continue;

		ASSERT_LT ( iExpected, tResult.m_iCount );
		EXPECT_EQ ( dMatches[iExpected], tRow );
		for ( int j=0; j<iTerms; ++j )
			EXPECT_EQ ( dOrdinals[j][iExpected], dExpected[j] );

		++iExpected;
	}

	EXPECT_EQ ( tResult.m_iCount, iExpected );
}


TEST ( PostingIntersection, RowsAndOrdinals )
{
	std::mt19937 tRng(42);
	for ( int iCase=0; iCase<32; ++iCase )
		for ( RowID_t tBase : std::array<RowID_t,3> { 0, 0x7fffff80u, INVALID_ROWID-ROWS } )
		{
			// Start with a full leaf of matches, then vary gaps, offsets and field masks.
			uint32_t dRows[MAX_TERMS][ROWS];
			uint32_t dFields[MAX_TERMS][ROWS];
			Terms_t dTerms;
			for ( int i=0; i<MAX_TERMS; ++i )
			{
				int iCount = 0;
				for ( int j=0; j<ROWS; ++j )
				{
					if ( iCase && j!=ROWS-1 && tRng()%4==0 )
						continue;

					dRows[i][iCount] = tBase+j;
					dFields[i][iCount++] = tRng()%7 ? 1 : 2;
				}

				const bool bCheckFields = iCase && (iCase+i)%3==0;
				dTerms[i] = { dRows[i], bCheckFields ? dFields[i] : nullptr, 1, iCase ? int(tRng()%8) : 0, iCount };
			}

			MatchWindow_t tWindow { tBase, tBase+iCase, uint64_t(tBase)+ROWS };
			for ( int iTerms=3; iTerms<=MAX_TERMS; ++iTerms )
				for ( auto eBackend : { postings::Backend_e::SCALAR, postings::Backend_e::SIMD } )
					if ( const auto * pOps = GetOperations(eBackend) )
						CheckIntersection ( dTerms, iTerms, tWindow, pOps->m_fnIntersectMany );
		}
}

}
