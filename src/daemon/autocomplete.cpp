//
// Copyright (c) 2026, Manticore Software LTD (https://manticoresearch.com)
// All rights reserved
//
// This program is free software; you can redistribute it and/or modify
// it under the terms of the GNU General Public License. You should have
// received a copy of the GPL license along with this program; if you
// did not, you can find it at http://www.gnu.org
//

#include "autocomplete.h"
#include "fuzzy.h"
#include "suggest.h"
#include "coroutine.h"
#include "searchdaemon.h"

#include "sphinxint.h"
#include "sphinxjson.h"
#include "sphinxutils.h"

#include <algorithm>
#include <cmath>

static const int EXPANDED_KEYWORDS_LIMIT = 100;
static const int EXPANDED_SUGGESTIONS_LIMIT = 100;
static const int TOP_KEYWORDS = 10;
static const int TOP_SUGGESTIONS = 20;
static const double DOCS_THRESHOLD_SHARE = 0.5;


struct Candidate_t
{
	CSphString	m_sWord;
	int			m_iDocs = 0;
};


static CSphString SplitBigram ( CSphString sWord )
{
	for ( char * p = const_cast<char *> ( sWord.cstr() ); p && *p; ++p )
		if ( *p==MAGIC_WORD_BIGRAM )
			*p = ' ';
	return sWord;
}


static CSphVector<int> ToCodepoints ( const CSphString & sWord )
{
	CSphVector<int> dRes;
	const auto * p = (const BYTE *)sWord.cstr();
	const BYTE * pEnd = p + sWord.Length();
	while ( p<pEnd )
		dRes.Add ( sphUTF8Decode ( p ) );
	return dRes;
}


// with many candidates, only the most frequent ones are worth offering
static void ApplyDocsThreshold ( CSphVector<Candidate_t> & dCandidates, int iTop )
{
	int iMinDocs = 0;
	const bool bTrim = dCandidates.GetLength()>=iTop;
	if ( bTrim )
	{
		std::stable_sort ( dCandidates.begin(), dCandidates.end(), [] ( const Candidate_t & a, const Candidate_t & b ) { return a.m_iDocs>b.m_iDocs; } );
		int64_t iTotalDocs = 0;
		for ( const auto & tCandidate : dCandidates )
			iTotalDocs += tCandidate.m_iDocs;
		iMinDocs = (int)llround ( DOCS_THRESHOLD_SHARE * iTotalDocs / dCandidates.GetLength() );
	}

	CSphVector<Candidate_t> dRes;
	for ( const auto & tCandidate : dCandidates )
		if ( tCandidate.m_iDocs>iMinDocs && !( bTrim && dRes.GetLength()>=iTop ) )
			dRes.Add ( tCandidate );
	dCandidates = std::move ( dRes );
}


static bool FetchKeywords ( const CSphString & sText, const CSphString & sTable, const GetKeywordsSettings_t & tSettings, CSphVector<CSphKeywordInfo> & dKeywords, CSphString & sError )
{
	SearchFailuresLog_c tFailureLog;
	return DoGetKeywords ( sTable, sText, tSettings, dKeywords, sError, tFailureLog );
}


static int GetAllowedDistance ( const CSphString & sWord, const AutocompleteArgs_t & tArgs )
{
	const int iLen = sphUTF8Len ( sWord.cstr() );
	const int iLongWord = tArgs.m_tFuzzy.m_bForceBigrams ? 3 : 6;
	const int iByLen = iLen>iLongWord ? 2 : ( iLen>2 ? 1 : 0 );
	return Min ( tArgs.m_iFuzziness, iByLen );
}


static CSphString MakeWildcard ( const CSphString & sWord, const AutocompleteArgs_t & tArgs )
{
	StringBuilder_c sRes;
	sRes << ( tArgs.m_bPrepend ? "*" : "" ) << sWord.scstr() << ( tArgs.m_bAppend ? "*" : "" );
	return (CSphString)sRes;
}


// words of the dictionary which contain the typed one
static bool ExpandByKeywords ( const CSphString & sWord, const AutocompleteArgs_t & tArgs, StrVec_t & dRes, CSphString & sError )
{
	GetKeywordsSettings_t tSettings;
	tSettings.m_bSortByDocs = true;
	tSettings.m_iExpansionLimit = EXPANDED_KEYWORDS_LIMIT;

	CSphVector<CSphKeywordInfo> dKeywords;
	if ( !FetchKeywords ( MakeWildcard ( sWord, tArgs ), tArgs.m_sTable, tSettings, dKeywords, sError ) )
		return false;

	CSphVector<Candidate_t> dCandidates;
	for ( const auto & tKeyword : dKeywords )
		dCandidates.Add ( { tKeyword.m_sNormalized, tKeyword.m_iDocs } );
	ApplyDocsThreshold ( dCandidates, TOP_KEYWORDS );

	const int iWordLen = sphUTF8Len ( sWord.cstr() );
	for ( const auto & tCandidate : dCandidates )
	{
		const char * szWord = tCandidate.m_sWord.scstr();
		while ( *szWord=='=' )
			++szWord;
		CSphString sExpanded = SplitBigram ( szWord );
		if ( sphUTF8Len ( sExpanded.cstr() )-iWordLen<=tArgs.m_iExpansionLen )
			dRes.Add ( sExpanded );
	}
	return true;
}


// whether the suggested word starts or ends like the typed one, allowing for typos
static bool IsCompletionOf ( const CSphString & sSuggested, const CSphString & sWord, int iDistance, const AutocompleteArgs_t & tArgs )
{
	CSphVector<int> dSuggested = ToCodepoints ( sSuggested );
	CSphVector<int> dWord = ToCodepoints ( sWord );
	const int iLen = dSuggested.GetLength();
	const int iWordLen = dWord.GetLength();

	const int * pFound = std::search ( dSuggested.begin(), dSuggested.end(), dWord.begin(), dWord.end() );
	if ( pFound!=dSuggested.end() )
	{
		const int iPos = int ( pFound - dSuggested.begin() );
		if ( ( tArgs.m_bPrepend && iPos<=iDistance ) || ( tArgs.m_bAppend && iLen-iPos-iWordLen<=iDistance ) )
			return true;
	}

	const int iPartLen = Min ( iLen, iWordLen );
	CSphVector<int> dTmp;
	auto fnIsClose = [&] ( const int * pPart ) { return sphLevenshtein ( dWord.begin(), iWordLen, pPart, iPartLen, dTmp )<=iDistance; };
	return ( tArgs.m_bPrepend && fnIsClose ( dSuggested.begin() ) ) || ( tArgs.m_bAppend && fnIsClose ( dSuggested.end() - iPartLen ) );
}


static bool ExpandBySuggestions ( const CSphString & sWord, const AutocompleteArgs_t & tArgs, StrVec_t & dRes, CSphString & sError )
{
	const int iDistance = GetAllowedDistance ( sWord, tArgs );
	if ( iDistance<=0 )
		return true;

	SuggestArgs_t tSuggestArgs;
	tSuggestArgs.m_iMaxEdits = tArgs.m_iExpansionLen;
	tSuggestArgs.m_iLimit = EXPANDED_SUGGESTIONS_LIMIT;
	tSuggestArgs.m_bNonCharAllowed = true;
	tSuggestArgs.m_bOrderTiesByWord = true;

	SuggestResult_t tRes;
	if ( !DoSuggest ( tArgs.m_sTable, tSuggestArgs, MakeWildcard ( sWord, tArgs ).cstr(), tRes, sError ) )
		return false;

	CSphVector<Candidate_t> dCandidates;
	for ( const auto & tWord : tRes.m_dMatched )
		dCandidates.Add ( { (const char *)tRes.m_dBuf.Begin() + tWord.m_iNameOff, tWord.m_iDocs } );
	ApplyDocsThreshold ( dCandidates, TOP_SUGGESTIONS );

	for ( const auto & tCandidate : dCandidates )
	{
		CSphString sSuggested = SplitBigram ( tCandidate.m_sWord );
		if ( IsCompletionOf ( sSuggested, sWord, iDistance, tArgs ) )
			dRes.Add ( sSuggested );
	}
	return true;
}


// add to the last word of the phrase everything it may be completed to
static bool ExpandLastWord ( Variation_t & tLast, int iDistance, const AutocompleteArgs_t & tArgs, CSphString & sError )
{
	StrVec_t dTyped = tLast.m_dWords;
	if ( dTyped.IsEmpty() && ( !iDistance || tArgs.m_tFuzzy.m_bPreserve ) )
		dTyped.Add ( tLast.m_sOriginal );

	CSphFixedVector<StrVec_t> dExpansions { dTyped.GetLength() };
	if ( !Threads::Coro::RunConcurrently ( dTyped.GetLength(), FUZZY_CONCURRENCY, [&] ( int iJob, CSphString & sJobError )
		{
			return ExpandByKeywords ( dTyped[iJob], tArgs, dExpansions[iJob], sJobError )
				&& ExpandBySuggestions ( dTyped[iJob], tArgs, dExpansions[iJob], sJobError );
		}, sError ) )
		return false;

	sph::StringSet hSeen;
	StrVec_t dWords;
	auto fnAdd = [&] ( const StrVec_t & dList ) {
		for ( const auto & sWord : dList )
			if ( hSeen.Add ( sWord ) )
				dWords.Add ( sWord );
	};
	fnAdd ( tLast.m_dWords );
	for ( const auto & dExpansion : dExpansions )
		fnAdd ( dExpansion );
	tLast.m_dWords = std::move ( dWords );
	return true;
}


struct Combination_t
{
	CSphString	m_sText;
	int			m_iScore = 0;
};


// the same word within two positions, as in "how do buy iphone buy"
static bool HasRepeatedWords ( const CSphString & sText )
{
	StrVec_t dWords;
	sphSplit ( dWords, sText.cstr(), " \t\r\n" );
	ARRAY_CONSTFOREACH ( i, dWords )
		for ( int j = i+1; j<Min ( i+3, dWords.GetLength() ); ++j )
			if ( dWords[i]==dWords[j] )
				return true;
	return false;
}


static void SortByScore ( CSphVector<Combination_t> & dCombinations )
{
	std::stable_sort ( dCombinations.begin(), dCombinations.end(), [] ( const Combination_t & a, const Combination_t & b ) { return a.m_iScore>b.m_iScore; } );
}


static void AddCombination ( CSphVector<Combination_t> & dCombinations, const Combination_t & tNew, int iMaxCount )
{
	if ( dCombinations.GetLength()>=iMaxCount && dCombinations.all_of ( [&tNew] ( const Combination_t & tOld ) { return tNew.m_iScore<=tOld.m_iScore; } ) )
		return;

	const int iSame = dCombinations.GetFirst ( [&tNew] ( const Combination_t & tOld ) { return tOld.m_sText==tNew.m_sText; } );
	if ( iSame<0 )
		dCombinations.Add ( tNew );
	else
		dCombinations[iSame].m_iScore = tNew.m_iScore;

	if ( dCombinations.GetLength()>iMaxCount )
	{
		SortByScore ( dCombinations );
		dCombinations.Resize ( iMaxCount );
	}
}


// phrases made of one word per position, preferring words which came from suggestions
static StrVec_t CombineWords ( const Variations_t & tVariations, int iMaxCount )
{
	CSphVector<Combination_t> dCombinations;
	dCombinations.Add ( { "", 0 } );
	for ( const auto & tVariation : tVariations.m_dWords )
	{
		if ( tVariation.m_dWords.IsEmpty() )
			continue;

		CSphVector<Combination_t> dNext;
		for ( const auto & tCombination : dCombinations )
			for ( const auto & sWord : tVariation.m_dWords )
			{
				StringBuilder_c sText ( " " );
				sText << tCombination.m_sText.scstr() << sWord.scstr();
				Combination_t tNew;
				sText.MoveTo ( tNew.m_sText );
				tNew.m_sText.Trim();
				if ( HasRepeatedWords ( tNew.m_sText ) )
					continue;

				tNew.m_iScore = tCombination.m_iScore + ( tVariations.m_hDistance.Exists ( sWord ) ? 1 : 0 );
				AddCombination ( dNext, tNew, iMaxCount );
			}
		dCombinations = std::move ( dNext );
	}
	SortByScore ( dCombinations );

	StrVec_t dRes;
	for ( const auto & tCombination : dCombinations )
		if ( !tCombination.m_sText.IsEmpty() && tCombination.m_sText!="0" && dRes.GetLength()<iMaxCount )
			dRes.Add ( tCombination.m_sText );
	return dRes;
}


// words typed exactly; the last one is left to be completed
static bool SplitPhrase ( const CSphString & sPhrase, const AutocompleteArgs_t & tArgs, Variations_t & tRes, CSphString & sError )
{
	GetKeywordsSettings_t tSettings;
	tSettings.m_bStats = false;

	CSphVector<CSphKeywordInfo> dKeywords;
	if ( !FetchKeywords ( sPhrase, tArgs.m_sTable, tSettings, dKeywords, sError ) )
		return false;

	ARRAY_CONSTFOREACH ( i, dKeywords )
	{
		Variation_t & tWord = tRes.m_dWords.Add();
		tWord.m_sOriginal = dKeywords[i].m_sTokenized;
		if ( i!=dKeywords.GetLength()-1 || tArgs.m_tFuzzy.m_bPreserve )
			tWord.m_dWords.Add ( tWord.m_sOriginal );
	}
	return true;
}


static bool CompletePhrase ( const CSphString & sPhrase, const AutocompleteArgs_t & tArgs, int iMaxCount, StrVec_t & dRes, CSphString & sError )
{
	Variations_t tVariations;
	const int iDistance = GetAllowedDistance ( sPhrase, tArgs );
	if ( iDistance>0 ) // CALL takes a negative fuzziness, which leaves the last word as it is
	{
		FuzzySettings_t tSettings = tArgs.m_tFuzzy;
		tSettings.m_iDistance = iDistance;
		if ( !FetchVariations ( sPhrase, tArgs.m_sTable, tSettings, tVariations, sError ) )
			return false;

		for ( auto & tVariation : tVariations.m_dWords )
			for ( auto & sWord : tVariation.m_dWords )
			{
				const bool bSuggested = tVariations.m_hDistance.Exists ( sWord );
				sWord = SplitBigram ( sWord );
				if ( bSuggested )
					tVariations.m_hDistance.AddUnique ( sWord );
			}
	} else if ( !SplitPhrase ( sPhrase, tArgs, tVariations, sError ) )
		return false;

	if ( tVariations.m_dWords.IsEmpty() )
	{
		Variation_t & tWord = tVariations.m_dWords.Add();
		tWord.m_sOriginal = sPhrase;
		if ( tArgs.m_tFuzzy.m_bPreserve )
			tWord.m_dWords.Add ( sPhrase );
	}

	if ( !ExpandLastWord ( tVariations.m_dWords.Last(), iDistance, tArgs, sError ) )
		return false;

	dRes = CombineWords ( tVariations, iMaxCount );

	// the phrase as typed goes first
	auto * pTyped = std::find ( dRes.begin(), dRes.end(), sPhrase );
	if ( pTyped!=dRes.end() )
		std::rotate ( dRes.begin(), pTyped, pTyped+1 );
	return true;
}


// completions of any typed phrase first, then those keeping the query at the start, then at the end
static void SortByRelevance ( StrVec_t & dRes, const StrVec_t & dPhrases, const AutocompleteArgs_t & tArgs )
{
	auto fnRank = [&] ( const CSphString & sText ) {
		CSphString sLower = sText;
		sLower.ToLower();
		const bool bStartsWithPhrase = dPhrases.any_of ( [&sLower] ( CSphString sPhrase ) { return sLower.Begins ( sPhrase.ToLower().cstr() ); } );
		const bool bStartsWithQuery = tArgs.m_bAppend && sText.Begins ( tArgs.m_sQuery.cstr() );
		const bool bEndsWithQuery = tArgs.m_bPrepend && sText.Ends ( tArgs.m_sQuery.cstr() );
		return ( bStartsWithPhrase ? 4 : 0 ) + ( bStartsWithQuery ? 2 : 0 ) + ( bEndsWithQuery ? 1 : 0 );
	};
	std::stable_sort ( dRes.begin(), dRes.end(), [&fnRank] ( const CSphString & a, const CSphString & b ) { return fnRank ( a )>fnRank ( b ); } );
}


// keep the completions found in the table: with any of their words, or only with all of them
static bool DropUnmatched ( StrVec_t & dRes, const CSphString & sTable, bool bEveryWord, CSphString & sError )
{
	CSphFixedVector<bool> dFound { dRes.GetLength() };
	CSphFixedVector<bool> dUnanswered { dRes.GetLength() };
	auto fnCheck = [&] ( int iJob, CSphString & sJobError )
	{
		CSphVector<CSphKeywordInfo> dKeywords;
		SearchFailuresLog_c tFailureLog;
		if ( !DoGetKeywords ( sTable, dRes[iJob], GetKeywordsSettings_t(), dKeywords, sJobError, tFailureLog ) )
			return false;

		auto fnKnown = [] ( const CSphKeywordInfo & tKeyword ) { return tKeyword.m_iDocs>0; };
		dFound[iJob] = bEveryWord ? !dKeywords.IsEmpty() && dKeywords.all_of ( fnKnown ) : dKeywords.any_of ( fnKnown );
		dUnanswered[iJob] = !dFound[iJob] && !tFailureLog.IsEmpty();
		return true;
	};

	if ( !Threads::Coro::RunConcurrently ( dRes.GetLength(), FUZZY_CONCURRENCY, fnCheck, sError ) )
		return false;

	// an agent may refuse some of so many connections at once, so ask again one by one. If that fails too, it has another reason
	ARRAY_CONSTFOREACH ( i, dRes )
	{
		if ( !dUnanswered[i] )
			continue;

		CSphString sJobError;
		if ( !fnCheck ( i, sJobError ) )
		{
			sError = sJobError;
			return false;
		}
		if ( dUnanswered[i] )
			break;
	}

	StrVec_t dMatched;
	ARRAY_CONSTFOREACH ( i, dRes )
		if ( dFound[i] )
			dMatched.Add ( dRes[i] );
	dRes = std::move ( dMatched );
	return true;
}


// what the text completes to as typed goes before what its corrections complete to, so that fuzziness never loses a completion
static bool AddTypedCompletions ( const CSphString & sPhrase, const AutocompleteArgs_t & tArgs, int iMaxCount, StrVec_t & dRes, CSphString & sError )
{
	if ( GetAllowedDistance ( sPhrase, tArgs )<=0 )
		return true;

	AutocompleteArgs_t tExact = tArgs;
	tExact.m_iFuzziness = 0;
	StrVec_t dTyped;
	// a completion which keeps a misspelled word is not one the table knows
	if ( !CompletePhrase ( sPhrase, tExact, iMaxCount, dTyped, sError ) || !DropUnmatched ( dTyped, tArgs.m_sTable, true, sError ) )
		return false;

	sph::StringSet hTyped;
	for ( const auto & sText : dTyped )
		hTyped.Add ( sText );
	for ( const auto & sText : dRes )
		if ( !hTyped[sText] )
			dTyped.Add ( sText );
	dRes = std::move ( dTyped );
	return true;
}


bool Autocomplete ( const AutocompleteArgs_t & tArgs, StrVec_t & dRes, CSphString & sError )
{
	if ( !CheckInfixEnabled ( tArgs.m_sTable, "Autocomplete", sError ) )
		return false;

	// a percolate table keeps queries, it has no words to complete with
	auto pLocal = GetServed ( tArgs.m_sTable );
	if ( pLocal && pLocal->m_eType==IndexType_e::PERCOLATE )
		return true;

	StrVec_t dPhrases;
	if ( !CombineLayouts ( tArgs.m_sQuery, tArgs.m_tFuzzy.m_dLayouts, dPhrases, sError ) )
		return false;

	const int iQueryLen = sphUTF8Len ( tArgs.m_sQuery.cstr() );
	const int iMaxCount = iQueryLen<2 ? 50 : ( iQueryLen<5 ? 25 : 10 );

	// the next layout is tried only while there are too few corrected completions
	CSphVector<StrVec_t> dSets;
	int iTotal = 0;
	for ( const auto & sPhrase : dPhrases )
	{
		StrVec_t & dSet = dSets.Add();
		if ( !CompletePhrase ( sPhrase, tArgs, iMaxCount, dSet, sError ) )
			return false;

		iTotal += dSet.GetLength();
		if ( !AddTypedCompletions ( sPhrase, tArgs, iMaxCount, dSet, sError ) )
			return false;

		if ( iTotal>=iMaxCount )
			break;
	}

	dRes = BlendUnique ( dSets );
	SortByRelevance ( dRes, dPhrases, tArgs );
	return DropUnmatched ( dRes, tArgs.m_sTable, false, sError );
}


// the keys go in the order /autocomplete has always answered in
CSphString AutocompleteResultToJson ( const StrVec_t & dRes )
{
	JsonObj_c tType;
	tType.AddStr ( "type", "string" );
	JsonObj_c tColumn;
	tColumn.AddItem ( "query", tType );
	JsonObj_c tColumns ( true );
	tColumns.AddItem ( tColumn );

	JsonObj_c tData ( true );
	for ( const auto & sText : dRes )
	{
		JsonObj_c tRow;
		tRow.AddStr ( "query", sText );
		tData.AddItem ( tRow );
	}

	JsonObj_c tSet;
	tSet.AddInt ( "total", dRes.GetLength() );
	tSet.AddStr ( "error", "" );
	tSet.AddStr ( "warning", "" );
	tSet.AddItem ( "columns", tColumns );
	tSet.AddItem ( "data", tData );

	JsonObj_c tRoot ( true );
	tRoot.AddItem ( tSet );
	return tRoot.AsString();
}


static void SendAutocompleteResult ( const StrVec_t & dRes, RowBuffer_i & tOut )
{
	tOut.HeadBegin();
	tOut.HeadColumn ( "query" );
	tOut.HeadEnd();

	for ( const auto & sText : dRes )
	{
		tOut.PutString ( sText );
		if ( !tOut.Commit() )
			return;
	}
	tOut.Eof();
}


// sets one of the options which hold a number or a flag; false for another name
static bool SetAutocompleteOption ( const CSphString & sName, int iValue, bool bValue, AutocompleteArgs_t & tArgs )
{
	if ( sName=="fuzziness" )
		tArgs.m_iFuzziness = iValue;
	else if ( sName=="expansion_len" )
		tArgs.m_iExpansionLen = iValue;
	else if ( sName=="prepend" )
		tArgs.m_bPrepend = bValue;
	else if ( sName=="append" )
		tArgs.m_bAppend = bValue;
	else if ( sName=="preserve" )
		tArgs.m_tFuzzy.m_bPreserve = bValue;
	else if ( sName=="force_bigrams" )
		tArgs.m_tFuzzy.m_bForceBigrams = bValue;
	else
		return false;
	return true;
}


static bool ParseCallArgs ( const SqlStmt_t & tStmt, AutocompleteArgs_t & tArgs, CSphString & sError )
{
	const auto & dArgs = tStmt.m_dInsertValues;
	if ( dArgs.GetLength()!=2 || dArgs[0].m_iType!=SqlInsert_t::QUOTED_STRING || dArgs[1].m_iType!=SqlInsert_t::QUOTED_STRING )
	{
		sError = "Failed to parse query";
		return false;
	}
	tArgs.m_sQuery = dArgs[0].m_sVal;
	tArgs.m_sTable = dArgs[1].m_sVal;

	ARRAY_CONSTFOREACH ( i, tStmt.m_dCallOptNames )
	{
		CSphString sOpt = tStmt.m_dCallOptNames[i];
		sOpt.ToLower();
		const SqlInsert_t & tValue = tStmt.m_dCallOptValues[i];
		const bool bString = tValue.m_iType==SqlInsert_t::QUOTED_STRING;
		if ( !bString && tValue.m_iType!=SqlInsert_t::CONST_INT )
		{
			sError = "Failed to parse query";
			return false;
		}

		const int iValue = bString ? atoi ( tValue.m_sVal.scstr() ) : (int)Min ( tValue.GetValueInt(), (int64_t)INT_MAX );
		const bool bValue = bString ? !tValue.m_sVal.IsEmpty() && tValue.m_sVal!="0" : iValue!=0;

		if ( SetAutocompleteOption ( sOpt, iValue, bValue, tArgs ) )
			continue;

		if ( sOpt!="layouts" )
		{
			sError.SetSprintf ( "Unknown option '%s'", sOpt.cstr() );
			return false;
		}

		CSphString sLayouts = tValue.m_sVal;
		if ( !bString )
			sLayouts.SetSprintf ( "%d", iValue );
		if ( !ParseKeyboardLayouts ( sLayouts, tArgs.m_tFuzzy.m_dLayouts, sError ) )
			return false;
	}
	return true;
}


void HandleMysqlCallAutocomplete ( RowBuffer_i & tOut, const SqlStmt_t & tStmt )
{
	AutocompleteArgs_t tArgs;
	StrVec_t dRes;
	CSphString sError;
	if ( !ParseCallArgs ( tStmt, tArgs, sError ) || !Autocomplete ( tArgs, dRes, sError ) )
	{
		tOut.Error ( sError.cstr() );
		return;
	}
	SendAutocompleteResult ( dRes, tOut );
}


static bool ParseJsonArgOption ( const JsonObj_c & tOption, AutocompleteArgs_t & tArgs, CSphString & sError )
{
	// null stands for "not given"
	if ( tOption.IsNull() )
		return true;

	const CSphString sName = tOption.Name();
	const int iValue = tOption.IsStr() ? atoi ( tOption.SzVal() ) : ( tOption.IsNum() ? (int)tOption.DblVal() : (int)tOption.BoolVal() );
	const bool bValue = tOption.IsStr() ? !tOption.StrVal().IsEmpty() && tOption.StrVal()!="0" : iValue!=0;

	if ( !SetAutocompleteOption ( sName, iValue, bValue, tArgs ) && sName=="layouts" )
		return ParseKeyboardLayouts ( tOption, tArgs.m_tFuzzy.m_dLayouts, sError );
	return true;
}


bool ParseAutocompleteJson ( Str_t sBody, AutocompleteArgs_t & tArgs, CSphString & sError )
{
	JsonObj_c tRoot ( sBody );
	auto fnGetString = [&] ( const char * szName, CSphString & sValue ) {
		JsonObj_c tItem = tRoot ? tRoot.GetItem ( szName ) : JsonNull;
		if ( tItem && tItem.IsStr() )
		{
			sValue = tItem.StrVal();
			return true;
		}
		sError.SetSprintf ( "Failed to parse query: make sure you have %s and it is a string", szName );
		return false;
	};
	if ( !fnGetString ( "query", tArgs.m_sQuery ) || !fnGetString ( "table", tArgs.m_sTable ) )
		return false;

	JsonObj_c tOptions = tRoot.GetItem ( "options" );
	if ( tOptions && tOptions.IsObj() )
		for ( const auto & tOption : tOptions )
			if ( !ParseJsonArgOption ( tOption, tArgs, sError ) )
				return false;

	if ( tArgs.m_iFuzziness<0 || tArgs.m_iFuzziness>2 )
		sError = "Fuzziness must be greater than 0 and lower than 3";
	else if ( tArgs.m_iExpansionLen<0 || tArgs.m_iExpansionLen>20 )
		sError = "Expansion limit must be greater than 0 and lower than 20";
	return sError.IsEmpty();
}
