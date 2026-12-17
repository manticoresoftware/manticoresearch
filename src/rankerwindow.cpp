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
#include "sphinxexpr.h"
#include "sphinxsort.h"


static bool CanUseMixedOrDocs ( const CSphQuery & tQuery, const VecTraits_T<ISphMatchSorter *> & dSorters, const CSphMultiQueryArgs & tArgs, int iCutoff, bool bSortBound )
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


RankerWindowSettings_t PlanRankerWindows ( const CSphQuery & tQuery, const VecTraits_T<ISphMatchSorter *> & dSorters, const CSphMultiQueryArgs & tArgs, int iCutoff, bool bSortBound, bool bRanklessCount, DWORD uPostingsFormat )
{
	RankerWindowSettings_t tWindows;
	tWindows.m_bWindows = true;
	tWindows.m_bMixedOr = bRanklessCount || ( uPostingsFormat && CanUseMixedOrDocs ( tQuery, dSorters, tArgs, iCutoff, bSortBound ) );
	tWindows.m_bMixedAnd = bRanklessCount;
	return tWindows;
}
