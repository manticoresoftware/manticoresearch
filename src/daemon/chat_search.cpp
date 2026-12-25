//
// Copyright (c) 2017-2026, Manticore Software LTD (https://manticoresearch.com)
// All rights reserved
//
// This program is free software; you can redistribute it and/or modify
// it under the terms of the GNU General Public License. You should have
// received a copy of the GPL license along with this program; if you
// did not, you can find it at http://www.gnu.org/
//

#include "chat_search.h"
#include "chat_model.h"
#include "attribute.h"
#include "embeddingutils.h"
#include "searchdha.h"
#include "sphinxjson.h"
#include "sphinxquery/xqparser.h"

static constexpr int CHAT_EXCLUSION_K = 15;
static constexpr float CHAT_EXCLUSION_DISTANCE = 0.70f;
static constexpr float CHAT_SEARCH_DISTANCE = 0.8f;
static constexpr int CHAT_EXCLUDED_K_MARGIN = 5;

static bool GetChatTableSchema ( const CSphString & sTable, CSphSchema & tSchema )
{
	auto pServed = GetServed ( sTable );
	if ( pServed )
	{
		if ( pServed->m_eType!=IndexType_e::RT && pServed->m_eType!=IndexType_e::PLAIN )
			return false;

		tSchema = RIdx_c ( pServed )->GetMatchSchema();
		return true;
	}

	auto pDistr = GetDistr ( sTable );
	const ShardIndex_c * pShard = AsShard ( pDistr.Ptr() );
	if ( !pShard )
		return false;

	tSchema = pShard->m_tSchema;
	return true;
}

bool GetVectorField ( const CSphString & sTable, const CSphString & sRequested, ChatVectorField_t & tField, CSphString & sError )
{
	if ( !sRequested.IsEmpty() && !IsChatIdentifier ( sRequested.cstr() ) )
	{
		sError.SetSprintf ( "Invalid vector field '%s'", sRequested.cstr() );
		return false;
	}

	CSphSchema tSchema;
	const CSphColumnInfo * pField = nullptr;
	if ( GetChatTableSchema ( sTable, tSchema ) )
		for ( int i=0; i<tSchema.GetAttrsCount(); ++i )
		{
			const CSphColumnInfo & tColumn = tSchema.GetAttr(i);
			if ( tColumn.m_eAttrType!=SPH_ATTR_FLOAT_VECTOR && tColumn.m_eAttrType!=SPH_ATTR_FLOAT_VECTOR_PTR )
				continue;

			tField.m_dVectors.Add ( tColumn.m_sName );
			if ( !pField && ( sRequested.IsEmpty() || tColumn.m_sName==sRequested ) )
				pField = &tColumn;
		}

	if ( tField.m_dVectors.IsEmpty() )
	{
		sError.SetSprintf ( "Table '%s' has no FLOAT_VECTOR field", sTable.cstr() );
		return false;
	}

	if ( !pField )
	{
		sError.SetSprintf ( "FLOAT_VECTOR field '%s' not found in table '%s'", sRequested.cstr(), sTable.cstr() );
		return false;
	}

	CSphVector<std::pair<int,bool>> dFrom;
	if ( !pField->m_sKNNFrom.IsEmpty() && !ParseEmbeddingSources ( dFrom, pField->m_sKNNFrom, tSchema, sError ) )
		return false;

	if ( dFrom.IsEmpty() )
	{
		sError.SetSprintf ( "FLOAT_VECTOR field '%s' has no auto-embedding source fields", pField->m_sName.cstr() );
		return false;
	}

	tField.m_sName = pField->m_sName;
	for ( const auto & [iColumn, bIsField] : dFrom )
		tField.m_dSources.Add ( bIsField ? CSphString ( tSchema.GetFieldName ( iColumn ) ) : tSchema.GetAttr ( iColumn ).m_sName );

	return true;
}

static void SetKnn ( CSphQuery & tQuery, const CSphString & sField, const CSphString & sText, int iK )
{
	KnnSearchSettings_t & tKnn = tQuery.m_dKnnSettings.Add();
	tKnn.m_sAttr = sField;
	tKnn.m_iK = iK;
	tKnn.m_sEmbStr = sText;
}

static void AddMaxDistance ( CSphQuery & tQuery, float fDistance )
{
	CSphFilterSettings & tFilter = tQuery.m_dFilters.Add();
	tFilter.m_sAttrName = "knn_dist";
	tFilter.m_eType = SPH_FILTER_FLOATRANGE;
	tFilter.m_fMaxValue = fDistance;
	tFilter.m_bOpenLeft = true;
	tFilter.m_bHasEqualMax = false;
}

// add the ids of the documents close to what the user rejected
bool ExcludeDocuments ( const CSphString & sTable, const CSphString & sField, const CSphString & sExclude, StrVec_t & dExcluded, CSphString & sError )
{
	if ( sExclude.IsEmpty() || sExclude=="none" )
		return true;

	ChatSelect_c tSelect ( sTable );
	tSelect.AddColumn ( "id", "id" );
	tSelect.AddColumn ( "knn_dist()", "knn_dist" );
	SetKnn ( tSelect.Query(), sField, sExclude, CHAT_EXCLUSION_K );
	AddMaxDistance ( tSelect.Query(), CHAT_EXCLUSION_DISTANCE );
	if ( !tSelect.Run ( sError ) )
	{
		sError.SetSprintf ( "Exclusion query failed: %s", CSphString ( sError ).scstr() );
		return false;
	}

	const auto dMatches = tSelect.Matches();
	for ( const CSphMatch & tMatch : dMatches )
	{
		const CSphString sId = SphSprintf ( UINT64_FMT, (uint64_t)TableRow_t { tSelect.Result().m_tSchema, tMatch }.GetInt ( "id" ) );
		if ( !dExcluded.Contains ( sId ) )
			dExcluded.Add ( sId );
	}
	return true;
}

// MATCH() has its own operators, and wildcards can't be escaped reliably
static CSphString EscapeTerm ( const CSphString & sTerm )
{
	StringBuilder_c sEscaped;
	for ( const char * szChar = sTerm.cstr(); *szChar; ++szChar )
	{
		if ( strchr ( "*?%", *szChar ) )
			continue;

		if ( strchr ( "\\!\"$()-/<@^|~", *szChar ) )
			sEscaped.AppendRawChunk ( FROMS ( "\\" ) );
		sEscaped.AppendRawChunk ( { szChar, 1 } );
	}

	CSphString sResult;
	sEscaped.MoveTo ( sResult );
	return sResult.Trim();
}

// the first term is required, the others only raise the rank
bool MakeMatchQuery ( const StrVec_t & dTerms, CSphString & sMatch, CSphString & sError )
{
	StrVec_t dEscaped;
	for ( const CSphString & sTerm : dTerms )
	{
		CSphString sEscaped = EscapeTerm ( sTerm );
		if ( sEscaped.IsEmpty() )
		{
			sError = "Hybrid search requires non-empty lexical terms";
			return false;
		}

		if ( strchr ( sEscaped.cstr(), ' ' ) )
		{
			StringBuilder_c sPhrase;
			sPhrase << "\"" << sEscaped.cstr() << "\"";
			sPhrase.MoveTo ( sEscaped );
		}
		dEscaped.Add ( sEscaped );
	}

	StringBuilder_c sQuery;
	sQuery << dEscaped[0].cstr();
	if ( dEscaped.GetLength()>1 )
	{
		StringBuilder_c sRest ( " | " );
		for ( int i=1; i<dEscaped.GetLength(); ++i )
			sRest << dEscaped[i].cstr();
		sQuery.Sprintf ( dEscaped.GetLength()>2 ? " MAYBE (%s)" : " MAYBE %s", sRest.cstr() );
	}
	sQuery.MoveTo ( sMatch );
	return true;
}

void SetSearch ( ChatSelect_c & tSelect, const ChatVectorField_t & tField, const CSphString & sQuestion, const CSphString & sMatch, const StrVec_t & dExcluded, int iLimit )
{
	const bool bHybrid = !sMatch.IsEmpty();
	tSelect.AddColumn ( "*", "*" );
	if ( bHybrid )
		tSelect.AddColumn ( "hybrid_score()", "hybrid_score" );
	else
		tSelect.AddColumn ( "knn_dist()", "knn_dist" );

	CSphQuery & tQuery = tSelect.Query();
	tQuery.m_iLimit = iLimit;
	SetKnn ( tQuery, tField.m_sName, sQuestion, iLimit + ( dExcluded.IsEmpty() ? 0 : dExcluded.GetLength() + CHAT_EXCLUDED_K_MARGIN ) );
	if ( bHybrid )
	{
		tQuery.m_sQuery = sMatch;
		tQuery.m_sRawQuery = sMatch;
		tQuery.m_bHybridSearch = true;
	} else
		AddMaxDistance ( tQuery, CHAT_SEARCH_DISTANCE );

	if ( dExcluded.IsEmpty() )
		return;

	CSphFilterSettings & tFilter = tQuery.m_dFilters.Add();
	tFilter.m_sAttrName = sphGetDocidName();
	tFilter.m_eType = SPH_FILTER_VALUES;
	tFilter.m_bExclude = true;
	for ( const CSphString & sId : dExcluded )
		tFilter.m_dValues.Add ( (SphAttr_t)strtoull ( sId.cstr(), nullptr, 10 ) );
	tFilter.m_dValues.Uniq();
}

// values have the type which the reply of /sql?mode=raw gives them: clients parse this JSON
static void AddSourceValue ( JsonEscapedBuilder & sJson, const CSphColumnInfo & tColumn, const CSphMatch & tMatch )
{
	const char * szName = tColumn.m_sName.cstr();
	switch ( tColumn.m_eAttrType )
	{
	case SPH_ATTR_BOOL:
		sJson.NamedVal ( szName, (int)tMatch.GetAttr ( tColumn.m_tLocator ) );
		break;

	case SPH_ATTR_UINT32SET_PTR:
	case SPH_ATTR_INT64SET_PTR:
	{
		StringBuilder_c sValues;
		sphPackedMVA2Str ( (const BYTE *)tMatch.GetAttr ( tColumn.m_tLocator ), tColumn.m_eAttrType==SPH_ATTR_INT64SET_PTR, sValues );
		sJson.NamedString ( szName, sValues.cstr() );
		break;
	}

	case SPH_ATTR_JSON_PTR:
	{
		JsonEscapedBuilder sValue;
		const auto * pJson = (const BYTE *)tMatch.GetAttr ( tColumn.m_tLocator );
		if ( pJson )
			sphJsonFormat ( sValue, sphUnpackPtrAttr ( pJson ).first );
		sJson.NamedString ( szName, sValue.cstr() );
		break;
	}

	case SPH_ATTR_BIGINT:
		// a document id is unsigned, as SELECT shows it
		if ( tColumn.m_sName==sphGetDocidName() )
		{
			sJson.NamedVal ( szName, (uint64_t)tMatch.GetAttr ( tColumn.m_tLocator ) );
			break;
		}
		[[fallthrough]];

	default:
		JsonObjAddAttr ( sJson, tColumn.m_eAttrType, szName, tMatch, tColumn.m_tLocator );
	}
}

// found documents as the reply returns them
CSphString FormatSources ( ChatSelect_c & tSelect, const StrVec_t & dVectors )
{
	const CSphSchema & tSchema = tSelect.Result().m_tSchema;
	JsonEscapedBuilder sJson;
	{
		auto tRows = sJson.Array(); // prints '[]' when nothing was found
		const auto dMatches = tSelect.Matches();
		for ( const CSphMatch & tMatch : dMatches )
		{
			auto tRow = sJson.Object ( true );
			for ( int i=0; i<tSchema.GetAttrsCount(); ++i )
			{
				const CSphColumnInfo & tColumn = tSchema.GetAttr(i);
				// '@' marks the daemon's own names, such as '@knn_dist' next to the column which the query asks for
				if ( !sphIsInternalAttr ( tColumn ) && !tColumn.m_sName.Begins ( "@" ) && !dVectors.Contains ( tColumn.m_sName ) )
					AddSourceValue ( sJson, tColumn, tMatch );
			}
		}
	}
	CSphString sResult;
	sJson.MoveTo ( sResult );
	return sResult;
}

using ChatDocument_t = CSphVector<std::pair<CSphString, CSphString>>;

static CSphString FormatDocument ( const ChatDocument_t & dDocument )
{
	JsonEscapedBuilder sJson;
	{
		auto tObject = sJson.Object ( true );
		for ( const auto & [sName, sValue] : dDocument )
			sJson.NamedString ( sName.cstr(), sValue.scstr() );
	}
	CSphString sResult;
	sJson.MoveTo ( sResult );
	return sResult;
}

// shorten the longest values until the document fits into iMaxLength bytes; the first column is the id
static CSphString CropDocument ( ChatDocument_t & dDocument, int iMaxLength )
{
	constexpr int ELLIPSIS_LENGTH = 3;
	CSphString sJson = FormatDocument ( dDocument );
	while ( iMaxLength && sJson.Length()>iMaxLength )
	{
		int iLongest = -1;
		int iLength = 0;
		int iNext = 0;
		for ( int i=1; i<dDocument.GetLength(); ++i )
		{
			const int iValue = dDocument[i].second.Length();
			if ( iValue>iLength )
			{
				iNext = iLength;
				iLength = iValue;
				iLongest = i;
			} else
				iNext = Max ( iNext, iValue );
		}

		if ( iLongest<0 )
			break;

		CSphString & sValue = dDocument[iLongest].second;
		const int iTarget = iLength - Min ( sJson.Length() - iMaxLength, Max ( 1, iLength - iNext ) );
		int iKeep = Max ( 0, iTarget - ELLIPSIS_LENGTH );
		while ( iKeep>0 && ( (BYTE)sValue.cstr()[iKeep] & 0xC0 )==0x80 ) // don't cut a UTF-8 character in half
			--iKeep;

		// not SphSprintf, which cuts at 1023 bytes
		StringBuilder_c sCut;
		if ( iTarget>ELLIPSIS_LENGTH )
		{
			sCut.AppendRawChunk ( { sValue.cstr(), iKeep } );
			sCut << "...";
		}
		sCut.MoveTo ( sValue );
		CSphString sShorter = FormatDocument ( dDocument );
		const bool bStuck = sShorter.Length()>=sJson.Length();
		sJson = std::move ( sShorter );
		if ( bStuck )
			break;
	}
	return sJson;
}

// the context of the answer: the id and the source columns of every found document
CSphString MakeContext ( ChatSelect_c & tSelect, const StrVec_t & dSources, int iMaxLength )
{
	StringBuilder_c sContext ( ",", "[", "]" );
	const auto dMatches = tSelect.Matches();
	if ( dMatches.IsEmpty() )
		return "";

	for ( const CSphMatch & tMatch : dMatches )
	{
		ChatDocument_t dDocument;
		dDocument.Add ( { "id", SphSprintf ( UINT64_FMT, (uint64_t)TableRow_t { tSelect.Result().m_tSchema, tMatch }.GetInt ( "id" ) ) } );
		for ( const CSphString & sColumn : dSources )
		{
			// only text goes into the context
			const CSphColumnInfo * pColumn = tSelect.Result().m_tSchema.GetAttr ( sColumn.cstr() );
			if ( !pColumn || pColumn->m_eAttrType!=SPH_ATTR_STRINGPTR )
				continue;

			const CSphString sValue = tSelect.GetString ( tMatch, sColumn.cstr() );
			if ( !CSphString ( sValue ).Trim().IsEmpty() )
				dDocument.Add ( { sColumn, sValue } );
		}
		sContext << CropDocument ( dDocument, iMaxLength ).cstr();
	}

	CSphString sResult;
	sContext.FinishBlocks();
	sContext.MoveTo ( sResult );
	return sResult;
}
