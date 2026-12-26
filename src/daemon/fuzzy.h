//
// Copyright (c) 2026, Manticore Software LTD (https://manticoresearch.com)
// All rights reserved
//
// This program is free software; you can redistribute it and/or modify
// it under the terms of the GNU General Public License. You should have
// received a copy of the GPL license along with this program; if you
// did not, you can find it at http://www.gnu.org
//

#pragma once

#include "sphinx.h"

/// suggestion and keyword requests which one statement runs at once
static constexpr int FUZZY_CONCURRENCY = 8;

/// words which may stand at one position of a phrase
struct Variation_t
{
	CSphString	m_sOriginal;
	StrVec_t	m_dWords;
};

struct Variations_t
{
	CSphVector<Variation_t>		m_dWords;
	SmallStringHash_T<int>		m_hDistance;	///< every word offered by the dictionary or preserved, with its edit distance
};

/// fails when the table is absent or has no infixes, which suggestions need
bool CheckInfixEnabled ( const CSphString & sTable, const char * szFeature, CSphString & sError );

/// the phrase as given, followed by what the same keys type in every pair of the keyboard layouts
bool CombineLayouts ( const CSphString & sPhrase, const StrVec_t & dLayouts, StrVec_t & dPhrases, CSphString & sError );

/// split the phrase into the table's words and find similar ones for each
bool FetchVariations ( const CSphString & sPhrase, const CSphString & sTable, const FuzzySettings_t & tSettings, Variations_t & tRes, CSphString & sError );

/// take the first item of every list, then the second ones and so on, skipping repeats
StrVec_t BlendUnique ( const VecTraits_T<StrVec_t> & dLists );

/// replace the full-text query of every query with OPTION fuzzy by one that also matches similar words
bool ExpandFuzzyQueries ( VecTraits_T<CSphQuery> & dQueries, CSphString & sError );
