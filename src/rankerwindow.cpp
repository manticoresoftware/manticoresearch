//
// Copyright (c) 2026, Manticore Software LTD (https://manticoresearch.com)
// All rights reserved
//
// This program is free software; you can redistribute it and/or modify
// it under the terms of the GNU General Public License. You should have
// received a copy of the GPL license along with this program; if you
// did not, you can find it at http://www.gnu.org/
//

#include "rankerwindow.h"

#include "sphinx.h"
#include "sphinxquery/sphinxquery.h"
#include "sphinxexpr.h"
#include "sphinxsort.h"
#include "secondaryindex.h"


static bool CanUseMixedDocs ( const CSphQuery & tQuery, const VecTraits_T<ISphMatchSorter *> & dSorters, const CSphMultiQueryArgs & tArgs, int iCutoff, bool bSortBound )
{
	// Filling a whole window can do unnecessary phrase work after a cutoff or bypass sort-bound pruning.
	if ( iCutoff!=-1 || bSortBound || !tQuery.m_bExplicitRanker || tQuery.m_eRanker!=SPH_RANK_NONE || dSorters.GetLength()!=1 )
		return false;

	if ( tQuery.m_bFacet || tQuery.m_bFacetHead || tQuery.m_bHybridSearch || tQuery.HasKnn() || tQuery.m_eJoinType!=JoinType_e::NONE || !tQuery.m_sJoinIdx.IsEmpty() )
		return false;

	if ( tQuery.m_bZSlist || tQuery.m_bHasOuter || tQuery.IsInternalQuery() || ( tArgs.m_uPackedFactorFlags & SPH_FACTOR_ENABLE ) )
		return false;

	const auto & tSorter = *dSorters[0];
	return !tSorter.IsGroupby() && !tSorter.IsPrecalc() && !tSorter.IsJoin() && !tSorter.IsCutoffDisabled();
}


static bool HasSparseIndexFilter ( const CSphQuery & tQuery, const CreateFilterContext_t & tFilters )
{
	if ( !tFilters.m_pFilters || !tFilters.m_pSI || tFilters.m_pFilterTree || !tFilters.m_pHistograms )
		return false;

	// The iterator is chosen after ranker construction. A sparse SI can skip
	// phrase work between hints that would be spent filling an entire bitmap.
	for ( const auto & tFilter : *tFilters.m_pFilters )
	{
		bool bForce = false;
		if ( !tQuery.m_tIndexHints.AllowsIterator ( tFilter.m_sAttrName, SecondaryIndexType_e::INDEX, bForce ) || !tFilters.m_pSI->IsEnabled(tFilter.m_sAttrName) )
			continue;

		// Range iterators can skip long runs of rows even at higher densities.
		constexpr int RANGE_DENSITY_DIVISOR = 4;
		constexpr int VALUE_DENSITY_DIVISOR = 32;
		const bool bRange = tFilter.m_eType==SPH_FILTER_RANGE || tFilter.m_eType==SPH_FILTER_FLOATRANGE;
		const int iDivisor = bRange ? RANGE_DENSITY_DIVISOR : VALUE_DENSITY_DIVISOR;
		if ( EstimateFilterSelectivity ( tFilter, tFilters )*iDivisor<tFilters.m_iTotalDocs )
			return true;
	}

	return false;
}


// Phrases already emit verified document batches. Without a native term
// cursor, a document query pays for converting those batches to bits and back.
static bool IsPhraseOnlyOr ( const XQNode_t & tRoot )
{
	return tRoot.GetOp()==SPH_QUERY_OR && !tRoot.dChildren().IsEmpty()
		&& tRoot.dChildren().all_of ( [] ( const XQNode_t * pChild ) { return pChild->GetOp()==SPH_QUERY_PHRASE; } );
}


RankerWindowSettings_t PlanRankerWindows ( const CSphQuery & tQuery, const XQNode_t & tRoot, const VecTraits_T<ISphMatchSorter *> & dSorters, const CSphMultiQueryArgs & tArgs, const CreateFilterContext_t & tFilters, int iCutoff, bool bSortBound, bool bRanklessCount, DWORD uPostingsFormat )
{
	const bool bMixedDocs = !bRanklessCount && uPostingsFormat && CanUseMixedDocs ( tQuery, dSorters, tArgs, iCutoff, bSortBound );

	RankerWindowSettings_t tWindows;
	tWindows.m_bWindows = true;
	tWindows.m_bMixedOr = bRanklessCount || ( bMixedDocs && !IsPhraseOnlyOr(tRoot) );
	tWindows.m_bMixedAnd = bRanklessCount || ( bMixedDocs && !HasSparseIndexFilter ( tQuery, tFilters ) );
	return tWindows;
}
