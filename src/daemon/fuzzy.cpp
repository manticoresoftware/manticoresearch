//
// Copyright (c) 2026, Manticore Software LTD (https://manticoresearch.com)
// All rights reserved
//
// This program is free software; you can redistribute it and/or modify
// it under the terms of the GNU General Public License. You should have
// received a copy of the GPL license along with this program; if you
// did not, you can find it at http://www.gnu.org
//

#include "fuzzy.h"
#include "suggest.h"

#include "coroutine.h"
#include "searchdaemon.h"
#include "searchdha.h"
#include "searchdsql.h"
#include "sphinxjson.h"
#include "sphinxutils.h"

#include <atomic>
#include <cmath>

#include "keyboard_layouts.inl"

static const int FUZZY_CONCURRENCY = 8;
static const int FUZZY_SUGGEST_LIMIT = 3;
static const int PRESERVED_WORD_DISTANCE = 999;
static const double MERGE_DISTANCE_PENALTY = 1.5;
static const double MAX_BOOST = 50.0;
static const double BOOST_DECREASE_FACTOR = 1.44;
static const char * FUZZY_ESCAPED_CHARS = "()[]<!|*/-~^$@";


bool CheckInfixEnabled ( const CSphString & sTable, const char * szFeature, CSphString & sError )
{
	auto pLocal = GetServed ( sTable );
	if ( !pLocal )
	{
		if ( GetDistr ( sTable ) )
			return true;

		sError.SetSprintf ( "no such table '%s'", sTable.cstr() );
		return false;
	}

	if ( RIdx_c ( pLocal )->GetSettings().m_iMinInfixLen>0 )
		return true;

	sError.SetSprintf ( "%s requires min_infix_len to be set", szFeature );
	return false;
}


bool RunConcurrently ( int iJobs, const std::function<bool ( int iJob, CSphString & sError )> & fnJob, CSphString & sError )
{
	if ( !iJobs )
		return true;

	CSphFixedVector<CSphString> dErrors { iJobs };
	std::atomic<int> iNextJob { 0 };
	std::atomic<bool> bFailed { false };
	Threads::Coro::ExecuteN ( Min ( iJobs, FUZZY_CONCURRENCY ), [&]
	{
		for ( int iJob = iNextJob++; iJob<iJobs && !bFailed; iJob = iNextJob++ )
			if ( !fnJob ( iJob, dErrors[iJob] ) )
				bFailed = true;
	} );

	if ( !bFailed )
		return true;

	for ( const auto & sJobError : dErrors )
		if ( !sJobError.IsEmpty() )
		{
			sError = sJobError;
			break;
		}
	return false;
}


StrVec_t BlendUnique ( const VecTraits_T<StrVec_t> & dLists )
{
	int iMaxLength = 0;
	for ( const auto & dList : dLists )
		iMaxLength = Max ( iMaxLength, dList.GetLength() );

	StrVec_t dRes;
	sph::StringSet hSeen;
	for ( int i = 0; i<iMaxLength; ++i )
		for ( const auto & dList : dLists )
			if ( i<dList.GetLength() && hSeen.Add ( dList[i] ) )
				dRes.Add ( dList[i] );
	return dRes;
}


static const KeyboardLayout_t * FindKeyboardLayout ( const CSphString & sCode )
{
	for ( const auto & tLayout : g_dKeyboardLayouts )
		if ( sCode==tLayout.m_szCode )
			return &tLayout;
	return nullptr;
}


// a key is found by its character; the digit zero is never converted
static const char * ConvertKey ( const CSphString & sChar, const KeyboardLayout_t & tFrom, const KeyboardLayout_t & tTo )
{
	if ( sChar!="0" )
		for ( int i = LAYOUT_KEYS-1; i>=0; --i )
			if ( tFrom.m_dKeys[i] && sChar==tFrom.m_dKeys[i] )
				return tTo.m_dKeys[i] ? tTo.m_dKeys[i] : sChar.cstr();

	return sChar.cstr();
}


static CSphString ConvertLayout ( const CSphString & sPhrase, const KeyboardLayout_t & tFrom, const KeyboardLayout_t & tTo )
{
	StringBuilder_c sRes;
	const auto * pCur = (const BYTE *)sPhrase.cstr();
	const BYTE * pEnd = pCur + sPhrase.Length();
	while ( pCur<pEnd )
	{
		const BYTE * pChar = pCur;
		sphUTF8Decode ( pCur );
		CSphString sChar;
		sChar.SetBinary ( (const char *)pChar, int ( pCur-pChar ) );
		sRes << ( strchr ( " \n\r\t", *pChar ) ? sChar.cstr() : ConvertKey ( sChar, tFrom, tTo ) );
	}
	return (CSphString)sRes;
}


bool CombineLayouts ( const CSphString & sPhrase, const StrVec_t & dLayouts, StrVec_t & dPhrases, CSphString & sError )
{
	CSphVector<const KeyboardLayout_t *> dFound;
	for ( const auto & sCode : dLayouts )
	{
		const KeyboardLayout_t * pLayout = FindKeyboardLayout ( sCode );
		if ( !pLayout )
		{
			sError.SetSprintf ( "Unknown language code '%s'", sCode.cstr() );
			return false;
		}
		dFound.Add ( pLayout );
	}

	// conversions are grouped by the target layout, in the order the targets first appear in pairs
	CSphVector<const KeyboardLayout_t *> dTargets;
	for ( const auto * pFrom : dFound )
		for ( const auto * pTo : dFound )
			if ( pFrom!=pTo && !dTargets.Contains ( pTo ) )
				dTargets.Add ( pTo );

	sph::StringSet hSeen;
	hSeen.Add ( sPhrase );
	dPhrases.Add ( sPhrase );
	for ( const auto * pTo : dTargets )
		for ( const auto * pFrom : dFound )
		{
			if ( pFrom==pTo )
				continue;

			CSphString sConverted = ConvertLayout ( sPhrase, *pFrom, *pTo );
			if ( hSeen.Add ( sConverted ) )
				dPhrases.Add ( sConverted );
		}
	return true;
}


struct Suggestion_t
{
	CSphString	m_sWord;
	int			m_iDistance = 0;
};


static bool FetchSuggestions ( const CSphString & sTable, const CSphString & sWord, const FuzzySettings_t & tSettings, CSphVector<Suggestion_t> & dRes, CSphString & sError )
{
	SuggestArgs_t tArgs;
	tArgs.m_iLimit = FUZZY_SUGGEST_LIMIT;
	tArgs.m_iMaxEdits = tSettings.m_iDistance;
	tArgs.m_bNonCharAllowed = true;
	tArgs.m_bOrderTiesByWord = true;
	tArgs.m_bForceBigrams = tSettings.m_bForceBigrams;

	SuggestResult_t tRes;
	if ( !DoSuggest ( sTable, tArgs, sWord.cstr(), tRes, sError ) )
		return false;

	for ( const auto & tWord : tRes.m_dMatched )
		dRes.Add ( { (const char *)tRes.m_dBuf.Begin() + tWord.m_iNameOff, tWord.m_iDistance } );
	return true;
}


// two neighbouring words are tried as one (a typo may be an extra space) when at least one of them is short
static bool ShouldMergeWords ( const CSphString & sWord, const CSphString & sNext )
{
	const int iLen = sphUTF8Len ( sWord.cstr() );
	const int iNextLen = sphUTF8Len ( sNext.cstr() );
	if ( iLen+iNextLen>15 || ( iLen>6 && iNextLen>6 ) )
		return false;

	return iLen==1 || iNextLen==1 || iLen<=3 || ( iLen<=5 && iNextLen<=3 );
}


static bool IsSameWordSet ( const CSphVector<Suggestion_t> & dLeft, const CSphVector<Suggestion_t> & dRight )
{
	return dLeft.GetLength()==dRight.GetLength()
		&& dLeft.all_of ( [&dRight] ( const Suggestion_t & tLeft ) {
			return dRight.any_of ( [&tLeft] ( const Suggestion_t & tRight ) { return tLeft.m_sWord==tRight.m_sWord; } );
		} );
}


static bool IsMergeBetter ( const CSphVector<Suggestion_t> & dWord, const CSphVector<Suggestion_t> & dMerged, const CSphVector<Suggestion_t> & dNext,
	const SmallStringHash_T<int> & hDistance )
{
	if ( !dNext.IsEmpty() && IsSameWordSet ( dMerged, dNext ) )
		return false;

	if ( dWord.IsEmpty() )
		return true;

	// merged suggestions are one edit further, as the space was removed
	double fMerged = 0.0;
	for ( const auto & tSuggestion : dMerged )
		fMerged += tSuggestion.m_iDistance+1;
	fMerged /= dMerged.GetLength();

	double fSeparate = 0.0;
	for ( const auto & tEntry : hDistance )
		fSeparate += tEntry.second;
	fSeparate = hDistance.IsEmpty() ? PRESERVED_WORD_DISTANCE : fSeparate / hDistance.GetLength();

	return fMerged<=fSeparate+MERGE_DISTANCE_PENALTY;
}


static bool FetchTokens ( const CSphString & sPhrase, const CSphString & sTable, StrVec_t & dTokens, CSphString & sError )
{
	GetKeywordsSettings_t tSettings;
	tSettings.m_bStats = false;

	CSphVector<CSphKeywordInfo> dKeywords;
	SearchFailuresLog_c tFailureLog;
	if ( !DoGetKeywords ( sTable, sPhrase, tSettings, dKeywords, sError, tFailureLog ) )
		return false;

	// an exact form (=word) repeats the word at the same position
	for ( const auto & tKeyword : dKeywords )
		if ( !tKeyword.m_sNormalized.Begins ( "=" ) )
			dTokens.Add ( tKeyword.m_sNormalized );
	return true;
}


bool FetchVariations ( const CSphString & sPhrase, const CSphString & sTable, const FuzzySettings_t & tSettings, Variations_t & tRes, CSphString & sError )
{
	StrVec_t dTokens;
	if ( !FetchTokens ( sPhrase, sTable, dTokens, sError ) )
		return false;

	for ( int i = 0; i<dTokens.GetLength(); ++i )
	{
		CSphString sOriginal = dTokens[i];
		CSphVector<Suggestion_t> dSuggestions;
		if ( !FetchSuggestions ( sTable, sOriginal, tSettings, dSuggestions, sError ) )
			return false;

		for ( const auto & tSuggestion : dSuggestions )
			tRes.m_hDistance.AddUnique ( tSuggestion.m_sWord ) = tSuggestion.m_iDistance;

		const bool bKnownWord = dSuggestions.any_of ( [] ( const Suggestion_t & tSuggestion ) { return !tSuggestion.m_iDistance; } );
		if ( !bKnownWord && i+1<dTokens.GetLength() && ShouldMergeWords ( sOriginal, dTokens[i+1] ) )
		{
			CSphString sMerged;
			sMerged.SetSprintf ( "%s%s", sOriginal.cstr(), dTokens[i+1].cstr() );
			CSphVector<Suggestion_t> dMerged, dNext;
			if ( !FetchSuggestions ( sTable, sMerged, tSettings, dMerged, sError ) )
				return false;

			if ( !dMerged.IsEmpty() )
			{
				if ( !FetchSuggestions ( sTable, dTokens[i+1], tSettings, dNext, sError ) )
					return false;

				if ( IsMergeBetter ( dSuggestions, dMerged, dNext, tRes.m_hDistance ) )
				{
					for ( const auto & tSuggestion : dMerged )
						tRes.m_hDistance.AddUnique ( tSuggestion.m_sWord ) = tSuggestion.m_iDistance+1;
					sOriginal = sMerged;
					dSuggestions = std::move ( dMerged );
					++i;
				}
			}
		}

		Variation_t & tVariation = tRes.m_dWords.Add();
		tVariation.m_sOriginal = sOriginal;
		for ( const auto & tSuggestion : dSuggestions )
			tVariation.m_dWords.Add ( tSuggestion.m_sWord );

		if ( tSettings.m_bPreserve && !tVariation.m_dWords.Contains ( sOriginal ) )
		{
			tVariation.m_dWords.Insert ( 0, sOriginal );
			tRes.m_hDistance.Add ( PRESERVED_WORD_DISTANCE, sOriginal );
		}
	}
	return true;
}


struct WordGroup_t
{
	int			m_iPos = 0;
	StrVec_t	m_dWords;
};


// words of every position, collected over all keyboard layouts and tables
static bool FetchWordGroups ( const CSphString & sPhrase, const StrVec_t & dTables, const FuzzySettings_t & tSettings, CSphVector<WordGroup_t> & dGroups, CSphString & sError )
{
	StrVec_t dPhrases;
	if ( tSettings.m_dLayouts.IsEmpty() )
		dPhrases.Add ( sPhrase );
	else if ( !CombineLayouts ( sPhrase, tSettings.m_dLayouts, dPhrases, sError ) )
		return false;

	const int iTables = dTables.GetLength();
	CSphFixedVector<Variations_t> dVariations { dPhrases.GetLength()*iTables };
	if ( !RunConcurrently ( dVariations.GetLength(), [&] ( int iJob, CSphString & sJobError )
		{
			return FetchVariations ( dPhrases[iJob/iTables], dTables[iJob%iTables], tSettings, dVariations[iJob], sJobError );
		}, sError ) )
		return false;

	for ( const auto & tVariations : dVariations )
		ARRAY_CONSTFOREACH ( iPos, tVariations.m_dWords )
		{
			const StrVec_t & dWords = tVariations.m_dWords[iPos].m_dWords;
			if ( dWords.IsEmpty() )
				continue;

			int iGroup = dGroups.GetFirst ( [iPos] ( const WordGroup_t & tGroup ) { return tGroup.m_iPos==iPos; } );
			if ( iGroup<0 )
			{
				iGroup = dGroups.GetLength();
				dGroups.Add().m_iPos = iPos;
			}

			StrVec_t dLists[] = { dGroups[iGroup].m_dWords, dWords };
			dGroups[iGroup].m_dWords = BlendUnique ( { dLists, 2 } );
		}

	if ( dGroups.IsEmpty() )
		dGroups.Add().m_dWords.Add ( sPhrase );
	return true;
}


// backslash every operator character, keeping the ones which already have it
static void AppendEscapedWord ( StringBuilder_c & sOut, const CSphString & sWord )
{
	StringBuilder_c sEscaped;
	for ( const char * p = sWord.cstr(); p && *p; ++p )
	{
		if ( *p=='\\' && p[1] && strchr ( FUZZY_ESCAPED_CHARS, p[1] ) )
			++p;
		if ( strchr ( FUZZY_ESCAPED_CHARS, *p ) )
			sEscaped.AppendRawChunk ( { "\\", 1 } );
		sEscaped.AppendRawChunk ( { p, 1 } );
	}
	sOut << sEscaped.cstr();
}


// the earlier the position of a word, the more it weighs
static CSphString BuildGroups ( const CSphVector<WordGroup_t> & dGroups, bool bPhrase )
{
	StringBuilder_c sRes;
	ARRAY_CONSTFOREACH ( i, dGroups )
	{
		const double fBoost = Max ( MAX_BOOST / pow ( dGroups[i].m_iPos+1, BOOST_DECREASE_FACTOR ), 1.0 );

		if ( i )
			sRes << " ";
		sRes << ( bPhrase ? "\"(" : "(" );
		ARRAY_CONSTFOREACH ( j, dGroups[i].m_dWords )
		{
			if ( j )
				sRes << "|";
			AppendEscapedWord ( sRes, dGroups[i].m_dWords[j] );
			sRes.Appendf ( "^%.17g", fBoost );
		}
		sRes << ( bPhrase ? ")\"" : ")" );
	}
	return (CSphString)sRes;
}


static bool BuildFuzzyQuery ( const CSphString & sText, const StrVec_t & dTables, const FuzzySettings_t & tSettings, CSphString & sRes, CSphString & sError )
{
	sRes = "";
	if ( sText.IsEmpty() )
		return true;

	const char * pStart = sText.cstr();
	const char * pEnd = pStart + sText.Length();
	const bool bPhrase = *pStart=='"';
	if ( bPhrase )
	{
		while ( pStart<pEnd && *pStart=='"' )
			++pStart;
		while ( pEnd>pStart && pEnd[-1]=='"' )
			--pEnd;
	}
	CSphString sPhrase;
	sPhrase.SetBinary ( pStart, int ( pEnd-pStart ) );

	CSphVector<WordGroup_t> dGroups;
	if ( !FetchWordGroups ( sPhrase, dTables, tSettings, dGroups, sError ) )
		return false;

	sRes = BuildGroups ( dGroups, bPhrase );
	if ( tSettings.m_fQuorum>0 )
	{
		StringBuilder_c sWithQuorum;
		sWithQuorum << sRes.cstr() << " | \"" << sPhrase.scstr() << "\"/";
		sWithQuorum.Appendf ( "%g", tSettings.m_fQuorum );
		sWithQuorum.MoveTo ( sRes );
	}
	return true;
}


// one match per similar word, any of which may be found
static JsonObj_c BuildShouldMatch ( const char * szField, const CSphVector<WordGroup_t> & dGroups )
{
	JsonObj_c tShould ( true );
	for ( const auto & tGroup : dGroups )
		for ( const auto & sWord : tGroup.m_dWords )
		{
			JsonObj_c tField, tMatch;
			tField.AddStr ( szField, sWord );
			tMatch.AddItem ( "match", tField );
			tShould.AddItem ( tMatch );
		}

	JsonObj_c tBool, tRes;
	tBool.AddItem ( "should", tShould );
	tRes.AddItem ( "bool", tBool );
	return tRes;
}


// the text of "field":"text" inside match and match_phrase, or of "field":{"query":"text"}
static bool GetMatchText ( const JsonObj_c & tField, CSphString & sText )
{
	JsonObj_c tText = tField.IsObj() ? tField.GetItem ( "query" ) : JsonObj_c ( tField.GetRoot(), false );
	if ( !tText || !tText.IsStr() )
		return false;

	sText = tText.StrVal();
	return true;
}


static bool FindMatch ( const JsonObj_c & tNode, CSphString & sField, CSphString & sText )
{
	if ( !tNode.IsObj() )
		return false;

	for ( const auto & tMatch : tNode )
	{
		const CSphString sName = tMatch.Name();
		if ( !tMatch.IsObj() || !( sName.Ends ( "match" ) || sName.Ends ( "match_phrase" ) ) )
			continue;

		for ( const auto & tField : tMatch )
			if ( GetMatchText ( tField, sText ) )
			{
				sField = tField.Name();
				return true;
			}
	}
	return false;
}


static bool ExpandJsonNode ( const JsonObj_c & tNode, const StrVec_t & dTables, const FuzzySettings_t & tSettings, JsonObj_c & tRes, CSphString & sError )
{
	if ( !tNode.IsObj() && !tNode.IsArray() )
	{
		tRes = tNode.Clone();
		return true;
	}

	CSphString sField, sText;
	if ( FindMatch ( tNode, sField, sText ) )
	{
		CSphVector<WordGroup_t> dGroups;
		if ( !FetchWordGroups ( sText, dTables, tSettings, dGroups, sError ) )
			return false;

		tRes = BuildShouldMatch ( sField.cstr(), dGroups );
		return true;
	}

	tRes = JsonObj_c ( tNode.IsArray() );
	for ( const auto & tChild : tNode )
	{
		JsonObj_c tNewChild;
		if ( tNode.IsObj() && StrEq ( tChild.Name(), "query_string" ) && GetMatchText ( tChild, sText ) )
		{
			CSphString sExpanded;
			if ( !BuildFuzzyQuery ( sText, dTables, tSettings, sExpanded, sError ) )
				return false;
			tNewChild = JsonObj_c::CreateStr ( sExpanded );
		} else if ( !ExpandJsonNode ( tChild, dTables, tSettings, tNewChild, sError ) )
			return false;

		if ( tNode.IsArray() )
			tRes.AddItem ( tNewChild );
		else
			tRes.AddItem ( tChild.Name(), tNewChild );
	}
	return true;
}


static bool ExpandText ( const CSphString & sText, const CSphString & sTableList, const CSphQuery & tQuery, CSphString & sRes, CSphString & sError )
{
	StrVec_t dTables;
	ParseIndexList ( sTableList, dTables );
	for ( const auto & sTable : dTables )
		if ( !CheckInfixEnabled ( sTable, "Fuzzy search", sError ) )
			return false;

	if ( tQuery.m_eQueryType!=QUERY_JSON )
		return BuildFuzzyQuery ( sText, dTables, tQuery.m_tFuzzy, sRes, sError );

	JsonObj_c tExpanded;
	if ( !ExpandJsonNode ( JsonObj_c ( sText.cstr() ), dTables, tQuery.m_tFuzzy, tExpanded, sError ) )
		return false;
	sRes = tExpanded.AsString();
	return true;
}


static void ReplaceQueryText ( CSphQuery & tQuery, const CSphString & sExpanded )
{
	// an SQL query gives agents the raw text and the log the client's one
	// a JSON query gives agents m_sQuery, its raw text is the request as received, which the log prints
	if ( tQuery.m_eQueryType!=QUERY_JSON )
	{
		tQuery.m_tFuzzy.m_sClientQuery = tQuery.m_sQuery;
		if ( !tQuery.m_sRawQuery.IsEmpty() )
			tQuery.m_sRawQuery = sExpanded;
	}
	tQuery.m_sQuery = sExpanded;
}


static void ReplaceJoinQueryText ( CSphQuery & tQuery, const CSphString & sExpanded )
{
	tQuery.m_tFuzzy.m_sClientJoinQuery = tQuery.m_sJoinQuery;
	tQuery.m_sJoinQuery = sExpanded;
}


// the full-text query of every table is expanded with the words of that table
static bool ExpandFuzzyQuery ( CSphQuery & tQuery, CSphString & sError )
{
	CSphString sExpanded;
	if ( !tQuery.m_sQuery.IsEmpty() )
	{
		if ( !ExpandText ( tQuery.m_sQuery, tQuery.m_sIndexes, tQuery, sExpanded, sError ) )
			return false;
		ReplaceQueryText ( tQuery, sExpanded );
	}

	if ( !tQuery.m_sJoinQuery.IsEmpty() )
	{
		if ( !ExpandText ( tQuery.m_sJoinQuery, tQuery.m_sJoinIdx, tQuery, sExpanded, sError ) )
			return false;
		ReplaceJoinQueryText ( tQuery, sExpanded );
	}
	return true;
}


bool ExpandFuzzyQueries ( VecTraits_T<CSphQuery> & dQueries, CSphString & sError )
{
	const CSphQuery * pHead = nullptr;
	for ( auto & tQuery : dQueries )
	{
		const FuzzySettings_t & tSettings = tQuery.m_tFuzzy;
		if ( !tSettings.m_bRequested && !tSettings.m_sDependentOption.IsEmpty() )
		{
			sError.SetSprintf ( "unknown option '%s'", tSettings.m_sDependentOption.cstr() );
			return false;
		}

		// facets and GROUP_CONCAT helpers repeat the full-text queries and the options of their head
		if ( ( tQuery.m_bFacet || tQuery.IsGroupConcatHelper() ) && pHead )
		{
			if ( !tQuery.m_sQuery.IsEmpty() )
				ReplaceQueryText ( tQuery, pHead->m_sQuery );
			if ( !tQuery.m_sJoinQuery.IsEmpty() )
				ReplaceJoinQueryText ( tQuery, pHead->m_sJoinQuery );
			continue;
		}

		pHead = nullptr;
		if ( !tSettings.m_bEnabled )
			continue;
		if ( !ExpandFuzzyQuery ( tQuery, sError ) )
			return false;
		pHead = &tQuery;
	}
	return true;
}
