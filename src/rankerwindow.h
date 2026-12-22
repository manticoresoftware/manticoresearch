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

#include "std/vectraits.h"

struct CSphQuery;
struct XQNode_t;
struct CreateFilterContext_t;
struct CSphMultiQueryArgs;
class ISphMatchSorter;

struct RankerWindowSettings_t
{
	bool	m_bWindows = false;
	bool	m_bMixedOr = false;
	bool	m_bMixedAnd = false;
};

/// Select the window strategies available to a disk query before constructing its ranker.
RankerWindowSettings_t PlanRankerWindows ( const CSphQuery & tQuery, const XQNode_t & tRoot, const VecTraits_T<ISphMatchSorter *> & dSorters, const CSphMultiQueryArgs & tArgs, const CreateFilterContext_t & tFilters, int iCutoff, bool bSortBound, bool bRanklessCount, DWORD uPostingsFormat );
