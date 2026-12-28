//
// Copyright (c) 2024-2026, Manticore Software LTD (https://manticoresearch.com)
// All rights reserved
//
// This program is free software; you can redistribute it and/or modify
// it under the terms of the GNU General Public License. You should have
// received a copy of the GPL license along with this program; if you
// did not, you can find it at http://www.gnu.org/
//

#include "sorterscroll.h"

#include "std/base64.h"
#include "sortcomp.h"
#include "sphinxjson.h"
#include "hybridexecutor.h"
#include "sphinxfilter.h"

#include <cfloat>

template <typename COMP>
class ScrollSorter_T : public ISphMatchSorter 
{
	using MYTYPE = ScrollSorter_T<COMP>;

public:
			ScrollSorter_T ( ISphMatchSorter * pSorter, const ScrollSettings_t & tScroll ) : m_pSorter ( pSorter ), m_tScroll ( tScroll ) {}
			~ScrollSorter_T() override { FreeDataPtrAttrs(); }

	bool	Push ( const CSphMatch & tEntry ) final							{ return PushMatch(tEntry); }
	void	Push ( const VecTraits_T<const CSphMatch> & dMatches ) override;

	bool	IsGroupby() const override										{ return m_pSorter->IsGroupby(); }
	bool	PushGrouped ( const CSphMatch & tEntry, bool bNewSet ) override	{ return m_pSorter->PushGrouped ( tEntry, bNewSet ); }
	int		GetLength () override											{ return m_pSorter->GetLength(); }
	void	Finalize ( MatchProcessor_i & tProcessor, bool bCallProcessInResultSetOrder, bool bFinalizeMatches ) override { m_pSorter->Finalize ( tProcessor, bCallProcessInResultSetOrder, bFinalizeMatches ); }
	int		Flatten ( CSphMatch * pTo ) override							{ return m_pSorter->Flatten(pTo); }
	void	MoveTo ( ISphMatchSorter * pRhs, bool bCopyMeta ) override		{ m_pSorter->MoveTo ( ((MYTYPE*)pRhs)->m_pSorter.get(), bCopyMeta ); }

	ISphMatchSorter * Clone() const override;
	void	CloneTo ( ISphMatchSorter * pTrg ) const override;

	void	SetState ( const CSphMatchComparatorState & tState ) override;
	const CSphMatchComparatorState & GetState() const override				{ return m_pSorter->GetState(); }

	void	SetSchema ( ISphSchema * pSchema, bool bRemapCmp ) override;
	const ISphSchema * GetSchema() const override							{ return m_pSorter->GetSchema(); }

	void	SetColumnar ( columnar::Columnar_i * pColumnar ) override		{ m_pSorter->SetColumnar(pColumnar); }
	int64_t	GetTotalCount() const override									{ return m_pSorter->GetTotalCount(); }

	void	SetFilteredAttrs ( const sph::StringSet & hAttrs, bool bAddDocid ) override { m_pSorter->SetFilteredAttrs ( hAttrs, bAddDocid ); }
	void	TransformPooled2StandalonePtrs ( GetBlobPoolFromMatch_fn fnBlobPoolFromMatch, GetColumnarFromMatch_fn fnGetColumnarFromMatch, bool bFinalizeSorters ) override;

	bool	IsRandom() const override 										{ return m_pSorter->IsRandom(); }
	void	SetRandom ( bool bRandom ) override								{ m_pSorter->SetRandom(bRandom); }

	int		GetMatchCapacity() const override								{ return m_pSorter->GetMatchCapacity(); }

	RowTagged_t					GetJustPushed() const override				{ return m_pSorter->GetJustPushed(); }
	VecTraits_T<RowTagged_t>	GetJustPopped() const override				{ return m_pSorter->GetJustPopped(); }

	void	SetMerge ( bool bMerge ) override								{ m_pSorter->SetMerge(bMerge); }

private:
	std::unique_ptr<ISphMatchSorter> m_pSorter;
	CSphMatch						m_tRefMatch;
	CSphVector<CSphRowitem>			m_dStatic;
	CSphMatchComparatorState		m_tState;
	ScrollSettings_t				m_tScroll;

	FORCE_INLINE bool PushMatch ( const CSphMatch & tEntry );
	void	SetupRefMatch();
	void	FreeDataPtrAttrs();
};

template <typename COMP>
void ScrollSorter_T<COMP>::Push ( const VecTraits_T<const CSphMatch> & dMatches )
{
	for ( auto & i : dMatches )
		PushMatch(i);
}

template <typename COMP>
ISphMatchSorter * ScrollSorter_T<COMP>::Clone() const
{
	auto pClone = new ScrollSorter_T<COMP> ( m_pSorter->Clone(), m_tScroll );
	CloneTo(pClone);
	return pClone;
}

template <typename COMP>
void ScrollSorter_T<COMP>::SetState ( const CSphMatchComparatorState & tState )
{
	m_pSorter->SetState(tState);
	m_tState = tState;
}

template <typename COMP>
void ScrollSorter_T<COMP>::SetSchema ( ISphSchema * pSchema, bool bRemapCmp )
{
	m_pSorter->SetSchema ( pSchema, bRemapCmp );
	SetupRefMatch();
}

template <typename COMP>
void ScrollSorter_T<COMP>::CloneTo ( ISphMatchSorter * pTrg ) const
{
	pTrg->SetRandom ( IsRandom() );
	pTrg->SetState  ( GetState() );
	pTrg->SetSchema ( GetSchema()->CloneMe(), false );
}

template <typename COMP>
void ScrollSorter_T<COMP>::TransformPooled2StandalonePtrs ( GetBlobPoolFromMatch_fn fnBlobPoolFromMatch, GetColumnarFromMatch_fn fnGetColumnarFromMatch, bool bFinalizeSorters )
{
	FreeDataPtrAttrs();
	m_pSorter->TransformPooled2StandalonePtrs ( fnBlobPoolFromMatch, fnGetColumnarFromMatch, bFinalizeSorters );
	m_tState = m_pSorter->GetState();
	SetupRefMatch();
}

template <typename COMP>
bool ScrollSorter_T<COMP>::PushMatch ( const CSphMatch & tEntry )
{
	if ( !COMP::IsLess ( tEntry, m_tRefMatch, m_tState ) )
		return false;

	return m_pSorter->Push(tEntry);
}

// If the scroll token has a string type and the schema attribute is SPH_ATTR_STRING,
// check if there's a remapped STRINGPTR version, and return it, if so (used for sorting)
inline const CSphColumnInfo* GetSortAttr (const ISphSchema& tSchema, const ScrollAttr_t& tScrollAttr) noexcept
{
	auto pAttr = tSchema.GetAttr ( tScrollAttr.m_sSortAttr.cstr() );
	if ( pAttr && pAttr->m_eAttrType==SPH_ATTR_STRING && tScrollAttr.m_eType==SPH_ATTR_STRINGPTR )
	{
		const auto sRemappedName = SphSprintf ( "%s%s", GetInternalAttrPrefix(), tScrollAttr.m_sSortAttr.cstr() );
		auto pRemapped = tSchema.GetAttr ( sRemappedName.cstr() );
		if ( pRemapped && pRemapped->m_eAttrType==SPH_ATTR_STRINGPTR )
			pAttr = pRemapped;
	}
	return pAttr;
}

template <typename COMP>
void ScrollSorter_T<COMP>::SetupRefMatch()
{
	const ISphSchema * pSchema = m_pSorter->GetSchema();
	assert(pSchema);

	// Free old data pointer attributes before resetting
	FreeDataPtrAttrs();
	
	m_tRefMatch.Reset ( pSchema->GetDynamicSize() );
	m_dStatic.Resize ( pSchema->GetStaticSize() );
	m_tRefMatch.m_pStatic = m_dStatic.Begin();

	for ( const auto & i : m_tScroll.m_dAttrs )
	{
		bool bWeight = i.m_sSortAttr=="weight()";
		if ( bWeight )
		{
			m_tRefMatch.m_iWeight = i.m_tValue;
			continue;
		}

		auto pAttr = GetSortAttr ( *pSchema, i );
		if ( !pAttr )
			continue;

		auto pRowData = pAttr->m_tLocator.m_bDynamic ? m_tRefMatch.m_pDynamic : m_dStatic.Begin();
		switch ( i.m_eType )
		{
		case SPH_ATTR_STRINGPTR:
			{
				assert ( pAttr->m_eAttrType==SPH_ATTR_STRINGPTR );
				BYTE * pPacked = sphPackPtrAttr ( { (const BYTE*)i.m_sValue.cstr(), i.m_sValue.Length() } );
				sphSetRowAttr ( pRowData, pAttr->m_tLocator, (SphAttr_t)pPacked );
			}
			break;

		case SPH_ATTR_FLOAT:
			sphSetRowAttr ( pRowData, pAttr->m_tLocator, pAttr->m_eAttrType==SPH_ATTR_DOUBLE ? i.m_tValue : (SphAttr_t)sphF2DW(i.m_fValue) );
			break;

		default:
			sphSetRowAttr ( pRowData, pAttr->m_tLocator, i.m_tValue );
			break;
		}
	}
}

template <typename COMP>
void ScrollSorter_T<COMP>::FreeDataPtrAttrs()
{
	if ( !m_tRefMatch.m_pDynamic )
		return;

	const ISphSchema * pSchema = m_pSorter->GetSchema();
	assert(pSchema);

	for ( const auto & tScrollAttr : m_tScroll.m_dAttrs )
	{
		if ( tScrollAttr.m_sSortAttr=="weight()" )
			continue;

		const CSphColumnInfo * pAttr = GetSortAttr ( *pSchema, tScrollAttr );
		if ( !pAttr || !sphIsDataPtrAttr ( pAttr->m_eAttrType ) )
			continue;

		auto * pData = (BYTE *)m_tRefMatch.GetAttr ( pAttr->m_tLocator );
		if ( !pData )
			continue;

		if ( pAttr->m_eAttrType==SPH_ATTR_TDIGEST_PTR )
			sphDeallocatePackedTdigest ( pData );
		else
			sphDeallocatePacked ( pData );
	}

	m_tRefMatch.ResetDynamic();
}

/////////////////////////////////////////////////////////////////////

// the token comes from the client, and its values are written into the columns as their types say
bool CheckScroll ( bool bSharedQueue, const ISphSchema & tSchema, const ScrollSettings_t & tScroll, CSphString & sError )
{
	for ( const auto & i : tScroll.m_dAttrs )
	{
		if ( i.m_sSortAttr=="weight()" )
			continue;

		auto pAttr = GetSortAttr ( tSchema, i );
		if ( !pAttr )
			continue;

		bool bStringFits = ( i.m_eType==SPH_ATTR_STRINGPTR )==( pAttr->m_eAttrType==SPH_ATTR_STRINGPTR );
		// a token keeps a double (e.g. of AVG) either as a number or as a float
		bool bFloatFits = i.m_eType==SPH_ATTR_FLOAT
			? pAttr->m_eAttrType==SPH_ATTR_FLOAT || pAttr->m_eAttrType==SPH_ATTR_DOUBLE
			: pAttr->m_eAttrType!=SPH_ATTR_FLOAT;
		if ( !bStringFits || !bFloatFits )
		{
			sError = "scroll token does not match the sort order";
			return false;
		}
	}

	// queries which share a queue get no scroll sorter, and there is no filter to move past a string
	if ( bSharedQueue && tScroll.m_dAttrs.GetLength() && tScroll.m_dAttrs[0].m_eType==SPH_ATTR_STRINGPTR )
	{
		sError = "scroll by a string attribute does not work together with FACET or aggregations";
		return false;
	}

	return true;
}


static bool CanCreateScrollSorter ( bool bMulti, const ISphSchema & tSchema, const ScrollSettings_t & tScroll )
{
	if ( !tScroll.m_dAttrs.GetLength() )
		return false;

	// if we only have one sort attribute (id), we don't need scroll at all (a filter would be enough)
	// but there is no range filter for a string, which a UUID id is
	if ( tScroll.m_dAttrs.GetLength()==1 && tScroll.m_dAttrs[0].m_eType!=SPH_ATTR_STRINGPTR )
	{
		assert ( tScroll.m_dAttrs[0].m_sSortAttr=="id" );
		return false;
	}

	if ( bMulti )
		return false;

	ESphAttr dSupportedTypes[]=
	{
		SPH_ATTR_INTEGER,
		SPH_ATTR_TIMESTAMP,
		SPH_ATTR_BOOL,
		SPH_ATTR_FLOAT,
		SPH_ATTR_BIGINT,
		SPH_ATTR_TOKENCOUNT,
		SPH_ATTR_DOUBLE,
		SPH_ATTR_UINT64,
		SPH_ATTR_STRINGPTR,
		SPH_ATTR_TDIGEST_PTR
	};

	for ( const auto & i : tScroll.m_dAttrs )
	{
		if ( i.m_sSortAttr=="weight()" )
			continue;

		auto pAttr = GetSortAttr ( tSchema, i );
		if ( !pAttr )
			return false;

		const bool bSupported = any_of ( dSupportedTypes, [pAttr] (auto eCheck) { return eCheck==pAttr->m_eAttrType; } );
		if ( !bSupported )
			return false;
	}

	return true;
}


ISphMatchSorter * CreateScrollSorter ( ISphMatchSorter * pSorter, const ISphSchema & tSchema, ESphSortFunc eSortFunc, const ScrollSettings_t & tScroll, bool bMulti )
{
	if ( !CanCreateScrollSorter ( bMulti, tSchema, tScroll ) )
		return pSorter;

	switch ( eSortFunc )
	{
	case FUNC_REL_DESC:		return new ScrollSorter_T<MatchRelevanceLt_fn>	( pSorter, tScroll );
	case FUNC_TIMESEGS:		return new ScrollSorter_T<MatchTimeSegments_fn>	( pSorter, tScroll );
	case FUNC_GENERIC1:		return new ScrollSorter_T<MatchGeneric1_fn>		( pSorter, tScroll );
	case FUNC_GENERIC2:		return new ScrollSorter_T<MatchGeneric2_fn>		( pSorter, tScroll );
	case FUNC_GENERIC3:		return new ScrollSorter_T<MatchGeneric3_fn>		( pSorter, tScroll );
	case FUNC_GENERIC4:		return new ScrollSorter_T<MatchGeneric4_fn>		( pSorter, tScroll );
	case FUNC_GENERIC5:		return new ScrollSorter_T<MatchGeneric5_fn>		( pSorter, tScroll );
	case FUNC_EXPR:			return new ScrollSorter_T<MatchExpr_fn>			( pSorter, tScroll );
	default:				return pSorter;
	}

	return pSorter;
}


CSphFilterSettings CreateScrollRangeFilter ( const ScrollAttr_t & tFirst, bool bOnlyId, const CSphString & sAttrName )
{
	// the same as a comparison in a statement: open at the other end. A secondary index skips rows
	// when that end is the largest number instead
	CSphFilterSettings tFilter;
	tFilter.m_sAttrName = sAttrName;
	tFilter.m_bOpenLeft = tFirst.m_bDesc;
	tFilter.m_bOpenRight = !tFirst.m_bDesc;

	// the next page may start with the same value, but not with the same id
	( tFirst.m_bDesc ? tFilter.m_bHasEqualMax : tFilter.m_bHasEqualMin ) = !bOnlyId;

	if ( tFirst.m_eType==SPH_ATTR_FLOAT )
	{
		tFilter.m_eType = SPH_FILTER_FLOATRANGE;
		tFilter.m_fMinValue = tFirst.m_bDesc ? -FLT_MAX : tFirst.m_fValue;
		tFilter.m_fMaxValue = tFirst.m_bDesc ? tFirst.m_fValue : FLT_MAX;
	}
	else
	{
		tFilter.m_eType = SPH_FILTER_RANGE;
		( tFirst.m_bDesc ? tFilter.m_iMaxValue : tFilter.m_iMinValue ) = tFirst.m_tValue;
	}

	return tFilter;
}


bool ParseScroll ( CSphQuery & tQuery, const CSphString & sVal, CSphString & sError )
{
	CSphString sDecoded;
	if ( !DecodeBase64 ( sVal, sDecoded ) )
	{
		sError.SetSprintf ( "unable to decode BASE64: %s", sVal.cstr() );
		return false;
	}

	JsonObj_c tRoot ( sDecoded.cstr() );
	if ( !tRoot )
	{
		sError.SetSprintf ( "unable to parse: %s", tRoot.GetErrorPtr() );
		return false;
	}

	ScrollSettings_t tScrollSettings;
	if ( !tRoot.FetchStrItem ( tScrollSettings.m_sSortBy, "order_by_str", sError ) )	return false;

	JsonObj_c tOrderByVec = tRoot.GetArrayItem ( "order_by", sError );
	if ( !tOrderByVec )
		return false;

	for ( const auto & tItem : tOrderByVec )
	{
		ScrollAttr_t & tNew = tScrollSettings.m_dAttrs.Add();
		if ( !tItem.FetchStrItem ( tNew.m_sSortAttr, "attr", sError ) )	return false;
		if ( !tItem.FetchBoolItem ( tNew.m_bDesc, "desc", sError ) )	return false;

		CSphString sType;
		if ( !tItem.FetchStrItem ( sType, "type", sError ) )			return false;
		if ( sType=="string" )
		{
			// an empty string is a value too
			JsonObj_c tValue = tItem.GetStrItem ( "value", sError, true );
			if ( !tValue )
			{
				if ( sError.IsEmpty() )
					sError = "\"value\" property missing";
				return false;
			}
			tNew.m_sValue = tValue.StrVal();
			tNew.m_eType = SPH_ATTR_STRINGPTR;
		}
		else if ( sType=="float" )
		{
			JsonObj_c tValue = tItem.GetFltItem ( "value", sError );
			if ( !tValue )
				return false;

			tNew.m_fValue = tValue.FltVal();
			tNew.m_tValue = sphD2QW ( tValue.DblVal() );
			tNew.m_eType = SPH_ATTR_FLOAT;
		}
		else
		{
			if ( !tItem.FetchInt64Item ( tNew.m_tValue, "value", sError ) )	return false;
			tNew.m_eType = SPH_ATTR_BIGINT;
		}
	}

	tQuery.m_tScrollSettings = std::move(tScrollSettings);
	return true;
}


static void AddScrollFilter ( CSphQuery & tQuery )
{
	const ScrollAttr_t & tFirst = tQuery.m_tScrollSettings.m_dAttrs[0];

	// we don't have string range filters
	if ( tFirst.m_eType==SPH_ATTR_STRINGPTR )
		return;

	if ( tQuery.m_bHybridSearch && IsHybridPostFusionAttr ( tFirst.m_sSortAttr ) )
		return;

	bool bOnlyId = tQuery.m_tScrollSettings.m_dAttrs.GetLength()==1;
	CSphString sAttrName = tFirst.m_sSortAttr=="weight()" ? "@weight" : tFirst.m_sSortAttr;
	AddQueryFilter ( tQuery, CreateScrollRangeFilter ( tFirst, bOnlyId, sAttrName ) );
}


bool SetupScroll ( CSphQuery & tQuery, CSphString & sError )
{
	if ( !tQuery.m_tScrollSettings.m_dAttrs.GetLength() )
		return true;

	// replace order by with order_by_str here (if order by is default)
	const char * szDefaultSortBy = "@weight desc";
	if ( tQuery.m_sSortBy==szDefaultSortBy )
		tQuery.m_sOrderBy = tQuery.m_sSortBy = tQuery.m_tScrollSettings.m_sSortBy;
	else if ( tQuery.m_sSortBy!=tQuery.m_tScrollSettings.m_sSortBy )
	{
		sError.SetSprintf ( "order by '%s' different from scroll order by '%s'", tQuery.m_sSortBy.cstr(), tQuery.m_tScrollSettings.m_sSortBy.cstr() );
		return false;
	}

	if ( !tQuery.m_tScrollSettings.m_dAttrs.any_of ( []( auto & tAttr ){ return tAttr.m_sSortAttr=="id" || tAttr.m_sSortAttr==sphGetUuidDocidName(); } ) )
	{
		sError = "document id not present in scroll settings";
		return false;
	}

	// a filter by number can't be made on a UUID id, whose column is a string
	if ( tQuery.m_tScrollSettings.m_dAttrs.any_of ( []( auto & tAttr ){ return tAttr.m_sSortAttr==sphGetUuidDocidName() && tAttr.m_eType!=SPH_ATTR_STRINGPTR; } ) )
	{
		sError = "scroll token does not match the sort order";
		return false;
	}

	// add filter on 1st scroll attribute
	AddScrollFilter(tQuery);
	return true;
}
