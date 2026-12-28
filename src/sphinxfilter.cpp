//
// Copyright (c) 2017-2026, Manticore Software LTD (https://manticoresearch.com)
// Copyright (c) 2001-2016, Andrew Aksyonoff
// Copyright (c) 2008-2016, Sphinx Technologies Inc
// All rights reserved
//
// This program is free software; you can redistribute it and/or modify
// it under the terms of the GNU General Public License. You should have
// received a copy of the GPL license along with this program; if you
// did not, you can find it at http://www.gnu.org/
//

#include "sphinxfilter.h"
#include "columnarfilter.h"
#include "sphinxint.h"
#include "sphinxjson.h"
#include "attribute.h"
#include "histogram.h"
#include "coroutine.h"
#include "stackmock.h"
#include "conversion.h"
#include "geodist.h"
#include "joinsorter.h"
#include "secondaryindex.h"
#include "jsonsi.h"
#include "knnmisc.h"
#include "indexsettings.h"

#include <boost/icl/interval.hpp>

#if _WIN32
#pragma warning(disable:4250) // inheritance via dominance is our intent
#endif

/// attribute-based
struct IFilter_Attr: virtual ISphFilter
{
	CSphAttrLocator m_tLocator;

	void SetLocator ( const CSphAttrLocator & tLocator ) override
	{
		m_tLocator = tLocator;
	}
};

/// values
struct IFilter_Values : virtual ISphFilter
{
	VecTraits_T<SphAttr_t> m_tValues;

	void SetValues ( const VecTraits_T<SphAttr_t>& tValues ) final
	{
		assert ( !tValues.IsEmpty() );
		#ifndef NDEBUG // values must be sorted
		for ( int i = 1; i < tValues.GetLength(); ++i )
			assert ( tValues[i - 1] <= tValues[i] );
		#endif

		m_tValues = tValues;
	}

	inline SphAttr_t GetValue ( int iIndex ) const
	{
		return m_tValues[iIndex];
	}

	inline bool EvalValues ( SphAttr_t uValue ) const;
	inline bool EvalBlockValues ( SphAttr_t uBlockMin, SphAttr_t uBlockMax ) const;
};


bool IFilter_Values::EvalValues ( SphAttr_t uValue ) const
{
	if ( m_tValues.IsEmpty() )
		return false;

	const SphAttr_t * pA = m_tValues.Begin();
	const SphAttr_t * pB = &m_tValues.Last();

	if ( uValue==*pA || uValue==*pB ) return true;
	if ( uValue<(*pA) || uValue>(*pB) ) return false;

	while ( pB-pA>1 )
	{
		const SphAttr_t * pM = pA + ((pB-pA)/2);
		if ( uValue==(*pM) )
			return true;
		if ( uValue<(*pM) )
			pB = pM;
		else
			pA = pM;
	}
	return false;
}


// OPTIMIZE: use binary search
bool IFilter_Values::EvalBlockValues ( SphAttr_t uBlockMin, SphAttr_t uBlockMax ) const
{
	return !!m_tValues.BinarySearch ( [uBlockMin, uBlockMax] ( auto i ) { return ( i < uBlockMin ) ? -1 : ( i > uBlockMax ) ? 1	: 0; }, 0 );
}


/// range
struct IFilter_Range: virtual ISphFilter
{
	SphAttr_t m_iMinValue;
	SphAttr_t m_iMaxValue;

	void SetRange ( SphAttr_t tMin, SphAttr_t tMax ) override
	{
		m_iMinValue = tMin;
		m_iMaxValue = tMax;
	}
};


/// filters

// attr

class Filter_Values : public IFilter_Attr, public IFilter_Values
{
public:
	bool Eval ( const CSphMatch & tMatch ) const final
	{
		return EvalValues ( tMatch.GetAttr ( m_tLocator ) );
	}

	bool EvalBlock ( const DWORD * pMinDocinfo, const DWORD * pMaxDocinfo ) const final
	{
		if ( m_tLocator.m_bDynamic )
			return true; // ignore computed attributes

		SphAttr_t uBlockMin = sphGetRowAttr ( pMinDocinfo, m_tLocator );
		SphAttr_t uBlockMax = sphGetRowAttr ( pMaxDocinfo, m_tLocator );

		return EvalBlockValues ( uBlockMin, uBlockMax );
	}
};


class Filter_SingleValue : public IFilter_Attr
{
public:
	void SetValues ( const VecTraits_T<SphAttr_t>& tValues ) final
	{
		assert ( tValues.GetLength()==1 );
		m_RefValue = tValues[0];
	}

	bool Eval ( const CSphMatch & tMatch ) const override
	{
		return tMatch.GetAttr ( m_tLocator )==m_RefValue;
	}

	bool EvalBlock ( const DWORD * pMinDocinfo, const DWORD * pMaxDocinfo ) const final
	{
		if ( m_tLocator.m_bDynamic )
			return true; // ignore computed attributes

		SphAttr_t uBlockMin = sphGetRowAttr ( pMinDocinfo, m_tLocator );
		SphAttr_t uBlockMax = sphGetRowAttr ( pMaxDocinfo, m_tLocator );
		return ( uBlockMin<=m_RefValue && m_RefValue<=uBlockMax );
	}

protected:
	SphAttr_t m_RefValue;
};


class Filter_SingleValueStatic32 : public Filter_SingleValue
{
public:
	Filter_SingleValueStatic32() = default;

	void SetLocator ( const CSphAttrLocator & tLoc ) final
	{
		assert ( tLoc.m_iBitCount==32 );
		assert ( ( tLoc.m_iBitOffset % 32 )==0 );
		assert ( !tLoc.m_bDynamic );
		m_tLocator = tLoc;
		m_iIndex = tLoc.m_iBitOffset / 32;
	}

	bool Eval ( const CSphMatch & tMatch ) const final
	{
		return tMatch.m_pStatic [ m_iIndex ]==m_RefValue;
	}

private:
	int m_iIndex;
};


template < bool HAS_EQUAL_MIN, bool HAS_EQUAL_MAX, bool OPEN_LEFT, bool OPEN_RIGHT >
struct Filter_Range : public IFilter_Attr, public IFilter_Range
{
	bool Eval ( const CSphMatch & tMatch ) const final
	{
		return EvalRange<HAS_EQUAL_MIN,HAS_EQUAL_MAX,OPEN_LEFT,OPEN_RIGHT> ( tMatch.GetAttr ( m_tLocator ), m_iMinValue, m_iMaxValue );
	}

	bool EvalBlock ( const DWORD * pMinDocinfo, const DWORD * pMaxDocinfo ) const final
	{
		if ( m_tLocator.m_bDynamic )
			return true; // ignore computed attributes

		auto uBlockMin = sphGetRowAttr ( pMinDocinfo, m_tLocator );
		auto uBlockMax = sphGetRowAttr ( pMaxDocinfo, m_tLocator );

		// not-reject
		return EvalBlockRangeAny<HAS_EQUAL_MIN,HAS_EQUAL_MAX,OPEN_LEFT,OPEN_RIGHT> ( uBlockMin, uBlockMax, m_iMinValue, m_iMaxValue );
	}
};

// float

template < bool HAS_EQUAL_MIN, bool HAS_EQUAL_MAX >
struct Filter_FloatRange : public IFilter_Attr
{
	float m_fMinValue;
	float m_fMaxValue;

	void SetRangeFloat ( float fMin, float fMax ) final
	{
		m_fMinValue = fMin;
		m_fMaxValue = fMax;
	}

	bool Eval ( const CSphMatch & tMatch ) const final
	{
		return EvalRange<HAS_EQUAL_MIN,HAS_EQUAL_MAX> ( tMatch.GetAttrFloat ( m_tLocator ), m_fMinValue, m_fMaxValue );
	}

	bool EvalBlock ( const DWORD * pMinDocinfo, const DWORD * pMaxDocinfo ) const final
	{
		if ( m_tLocator.m_bDynamic )
			return true; // ignore computed attributes

		float fBlockMin = sphDW2F ( (DWORD)sphGetRowAttr ( pMinDocinfo, m_tLocator ) );
		float fBlockMax = sphDW2F ( (DWORD)sphGetRowAttr ( pMaxDocinfo, m_tLocator ) );

		// not-reject
		return EvalBlockRangeAny<HAS_EQUAL_MIN,HAS_EQUAL_MAX> ( fBlockMin, fBlockMax, m_fMinValue, m_fMaxValue );
	}
};

struct Filter_WeightValues: public IFilter_Values
{
	bool Eval ( const CSphMatch & tMatch ) const final
	{
		return EvalValues ( tMatch.m_iWeight );
	}
};

template < bool HAS_EQUAL_MIN, bool HAS_EQUAL_MAX >
struct Filter_WeightRange: public IFilter_Range
{
	virtual bool IsEarly () { return false; }
	bool Eval ( const CSphMatch & tMatch ) const final
	{
		return EvalRange<HAS_EQUAL_MIN, HAS_EQUAL_MAX> ( (SphAttr_t)tMatch.m_iWeight, m_iMinValue, m_iMaxValue );
	}
};


RowIdBoundaries_t GetFilterRowIdBoundaries ( const CSphFilterSettings & tFilter, RowID_t tTotalDocs )
{
	assert ( tFilter.m_eType==SPH_FILTER_RANGE );
	assert ( tFilter.m_sAttrName=="@rowid" );

	RowID_t tMin = tFilter.m_iMinValue;
	RowID_t tMax = tFilter.m_iMaxValue;
	double fDelta = (double)tTotalDocs / tMax;
	RowID_t tMinRowID = RowID_t ( fDelta*tMin );
	RowID_t tMaxRowID;
	if ( tMin==tMax-1 )
		tMaxRowID = tTotalDocs-1;
	else
	{
		tMaxRowID = RowID_t ( fDelta*(tMin+1) );
		if ( tMaxRowID>tMinRowID )
			tMaxRowID--;
	}

	return { tMinRowID, tMaxRowID };
}

//////////////////////////////////////////////////////////////////////////
// MVA
//////////////////////////////////////////////////////////////////////////

class Filter_MVA_c: public virtual IFilter_Attr
{
public:
	void SetBlobStorage ( const BYTE * pBlobPool ) override
	{
		m_pBlobPool = pBlobPool;
	}

protected:
	const BYTE * m_pBlobPool {nullptr};
};


template < typename T >
class Filter_MVAValues_Any_c : public Filter_MVA_c, public IFilter_Values
{
public:
	bool Eval ( const CSphMatch & tMatch ) const final
	{
		auto dMva = tMatch.FetchAttrData ( m_tLocator, m_pBlobPool );
		return MvaEval_Any<T> ( dMva, m_tValues );
	}
};


template < typename T >
class Filter_MVAValues_All_c : public Filter_MVA_c, IFilter_Values
{
public:
	bool Eval ( const CSphMatch & tMatch ) const final
	{
		auto dMva = tMatch.FetchAttrData ( m_tLocator, m_pBlobPool );
		return MvaEval_All<T> ( dMva, m_tValues );
	}
};


template < typename T, bool HAS_EQUAL_MIN, bool HAS_EQUAL_MAX >
class Filter_MVARange_Any_c : public Filter_MVA_c, IFilter_Range
{
public:
	bool Eval ( const CSphMatch & tMatch ) const final
	{
		auto dMva = tMatch.FetchAttrData ( m_tLocator, m_pBlobPool );
		return MvaEval_RangeAny<T, HAS_EQUAL_MIN, HAS_EQUAL_MAX> ( (const T*)dMva.first, dMva.second/sizeof(T),
			m_iMinValue, m_iMaxValue );
	}
};


template < typename T, bool HAS_EQUAL_MIN, bool HAS_EQUAL_MAX >
class Filter_MVARange_All_c : public Filter_MVA_c, IFilter_Range
{
public:
	bool Eval ( const CSphMatch & tMatch ) const final
	{
		auto dMva = tMatch.FetchAttrData ( m_tLocator, m_pBlobPool );
		return MvaEval_RangeAll<T, HAS_EQUAL_MIN, HAS_EQUAL_MAX> ( (const T*)dMva.first, dMva.second/sizeof(T),
			m_iMinValue, m_iMaxValue );
	}
};


class IFilter_Str : public IFilter_Attr
{

protected:
	const BYTE * m_pBlobPool = nullptr;

public:
	void SetBlobStorage ( const BYTE * pBlobPool ) final
	{
		m_pBlobPool = pBlobPool;
	}
};


class FilterString_c : public IFilter_Str
{
public:
	FilterString_c ( ESphCollation eCollation, bool bExclude )
		: m_fnStrCmp { GetStringCmpFunc ( eCollation ) }
		, m_bExclude { bExclude }
	{}

	void SetRefString ( const CSphString * pRef, int iCount ) override
	{
		assert ( iCount<2 );
		const char * sVal = pRef ? pRef->cstr() : nullptr;
		int iLen = pRef ? pRef->Length() : 0;
		m_dVal.Reset ( iLen );
		memcpy ( m_dVal.Begin(), sVal, iLen );
	}

	bool Eval ( const CSphMatch & tMatch ) const override
	{
		auto dStr = tMatch.FetchAttrData ( m_tLocator, m_pBlobPool );
		bool bNeq = m_fnStrCmp ( dStr, m_dVal, false )!=0;
		return m_bExclude == bNeq;
	}

	bool CanExclude() const override { return true; }

protected:
	CSphFixedVector<BYTE> m_dVal { 0 };
	SphStringCmp_fn m_fnStrCmp;
	bool m_bExclude;
};

class FilterStringCmp_c : public FilterString_c
{
public:
	FilterStringCmp_c ( ESphCollation eCollation, bool bExclude, EStrCmpDir eStrCmpDir )
		: FilterString_c ( eCollation, bExclude )
		, m_eStrCmpDir ( eStrCmpDir )
	{}

	bool Eval ( const CSphMatch & tMatch ) const override
	{
		auto dStr = tMatch.FetchAttrData ( m_tLocator, m_pBlobPool );
		int iCmpResult = m_fnStrCmp ( dStr, m_dVal, false );

		switch ( m_eStrCmpDir )
		{
			case EStrCmpDir::LT: return m_bExclude ? iCmpResult>=0 : iCmpResult<0;
			case EStrCmpDir::GT: return m_bExclude ? iCmpResult<=0 : iCmpResult>0;
			case EStrCmpDir::EQ:
			default:
				assert (false && "unexpected: EStrCmpDir::EQ should not be here!");
				return false;
		}
	}

private:
	EStrCmpDir				m_eStrCmpDir;
};

static void CollectStrings ( const CSphString * pRef, int iCount, StrVec_t & dVals )
{
	dVals.Resize ( iCount );
	for ( int i=0; i<iCount; ++i )
		dVals[i] = *( pRef + i );
}

class Filter_StringValues_c : public IFilter_Str
{
public:
	Filter_StringValues_c ( ESphCollation eCollation )
		: m_fnStrCmp ( GetStringCmpFunc ( eCollation ) )
	{}

	void SetRefString ( const CSphString * pRef, int iCount ) final
	{
		assert ( pRef );
		assert ( iCount>0 );
		CollectStrings ( pRef, iCount, m_dValues );
	}

	bool Eval ( const CSphMatch & tMatch ) const final
	{
		ByteBlob_t sRef = tMatch.FetchAttrData ( m_tLocator, m_pBlobPool );
		return m_dValues.any_of( [this, &sRef] ( const CSphString & sVal )
		{
			return m_fnStrCmp ( sRef, ByteBlob_t ( sVal ), false )==0;
		});
	}

private:
	SphStringCmp_fn m_fnStrCmp;
	StrVec_t m_dValues;
};

void StringTags_c::SetTags ( const CSphString * pRef, int iCount )
{
	assert ( pRef );
	assert ( iCount>0 );

	m_dTags.Resize ( iCount );

	for ( int i = 0; i<iCount; ++i )
		m_dTags[i] = sphFNV64 ( pRef[i].cstr () );

	m_dTags.Uniq ();
}

bool StringTags_c::Match ( ByteBlob_t tStr, bool bAll ) const
{
	m_dMatchTags.Resize ( 0 );
	sphSplitNamesApply ( ( const char * ) tStr.first, tStr.second, [this] ( const char * pTag, int iLen ) {
		m_dMatchTags.Add ( sphFNV64 ( pTag, iLen, SPH_FNV64_SEED ) );
	} );
	m_dMatchTags.Uniq ();

	// both lists are sorted: walk them together until enough listed tags are found
	auto pFilter = m_dMatchTags.begin ();
	auto pQueryTags = m_dTags.begin ();
	auto pFilterEnd = m_dMatchTags.end ();
	auto pTagsEnd = m_dTags.end ();
	int iExpectedTags = bAll ? m_dTags.GetLength() : 1;

	while ( pFilter<pFilterEnd && pQueryTags<pTagsEnd && iExpectedTags>0 )
	{
		if ( *pQueryTags<*pFilter )
			++pQueryTags;
		else if ( *pFilter<*pQueryTags )
			++pFilter;
		else
		{
			--iExpectedTags;
			++pQueryTags;
			++pFilter;
		}
	}
	return !iExpectedTags;
}

template <bool ALL>
struct Filter_StringTags_T : IFilter_Str
{
public:
	void SetRefString ( const CSphString * pRef, int iCount ) final	{ m_tTags.SetTags ( pRef, iCount ); }
	bool Eval ( const CSphMatch & tMatch ) const final				{ return m_tTags.Match ( tMatch.FetchAttrData ( m_tLocator, m_pBlobPool ), ALL ); }

private:
	StringTags_c m_tTags;
};

using Filter_StringTagsAny_c = Filter_StringTags_T<false>;
using Filter_StringTagsAll_c = Filter_StringTags_T<true>;


struct Filter_And2 final : public ISphFilter
{
	std::unique_ptr<ISphFilter> m_pArg1;
	std::unique_ptr<ISphFilter> m_pArg2;

	explicit Filter_And2 ( std::unique_ptr<ISphFilter> pArg1, std::unique_ptr<ISphFilter> pArg2 )
		: m_pArg1 ( std::move ( pArg1 ) )
		, m_pArg2 ( std::move ( pArg2 ) )
	{}

	bool Eval ( const CSphMatch & tMatch ) const final
	{
		return m_pArg1->Eval ( tMatch ) && m_pArg2->Eval ( tMatch );
	}

	bool EvalBlock ( const DWORD * pMin, const DWORD * pMax ) const final
	{
		return m_pArg1->EvalBlock ( pMin, pMax ) && m_pArg2->EvalBlock ( pMin, pMax );
	}

	bool Test ( const columnar::MinMaxVec_t & dMinMax ) const final
	{
		return m_pArg1->Test(dMinMax) && m_pArg2->Test(dMinMax);
	}

	void SetColumnar ( const columnar::Columnar_i * pColumnar ) final
	{
		m_pArg1->SetColumnar(pColumnar);
		m_pArg2->SetColumnar(pColumnar);
	}

	std::unique_ptr<ISphFilter> Join ( std::unique_ptr<ISphFilter> pFilter ) final
	{
		m_pArg2 = std::make_unique<Filter_And2> ( std::move ( m_pArg2 ), std::move ( pFilter ) );
		return std::unique_ptr<ISphFilter>(this);
	}

	void SetBlobStorage ( const BYTE * pBlobPool ) final
	{
		m_pArg1->SetBlobStorage ( pBlobPool );
		m_pArg2->SetBlobStorage ( pBlobPool );
	}
};


struct Filter_And3 final : public ISphFilter
{
	std::unique_ptr<ISphFilter> m_pArg1;
	std::unique_ptr<ISphFilter> m_pArg2;
	std::unique_ptr<ISphFilter> m_pArg3;

	explicit Filter_And3 ( std::unique_ptr<ISphFilter> pArg1, std::unique_ptr<ISphFilter> pArg2, std::unique_ptr<ISphFilter> pArg3 )
		: m_pArg1 ( std::move ( pArg1 ) )
		, m_pArg2 ( std::move ( pArg2 ) )
		, m_pArg3 ( std::move ( pArg3 ) )
	{}

	bool Eval ( const CSphMatch & tMatch ) const final
	{
		return m_pArg1->Eval ( tMatch ) && m_pArg2->Eval ( tMatch ) && m_pArg3->Eval ( tMatch );
	}

	bool EvalBlock ( const DWORD * pMin, const DWORD * pMax ) const final
	{
		return m_pArg1->EvalBlock ( pMin, pMax ) && m_pArg2->EvalBlock ( pMin, pMax ) && m_pArg3->EvalBlock ( pMin, pMax );
	}

	bool Test ( const columnar::MinMaxVec_t & dMinMax ) const final
	{
		return m_pArg1->Test(dMinMax) && m_pArg2->Test(dMinMax) && m_pArg3->Test(dMinMax);
	}

	void SetColumnar ( const columnar::Columnar_i * pColumnar ) final
	{
		m_pArg1->SetColumnar(pColumnar);
		m_pArg2->SetColumnar(pColumnar);
		m_pArg3->SetColumnar(pColumnar);
	}

	std::unique_ptr<ISphFilter> Join ( std::unique_ptr<ISphFilter> pFilter ) final
	{
		m_pArg3 = std::make_unique<Filter_And2> ( std::move ( m_pArg3 ), std::move ( pFilter ) );
		return std::unique_ptr<ISphFilter>(this);
	}

	void SetBlobStorage ( const BYTE * pBlobPool ) final
	{
		m_pArg1->SetBlobStorage ( pBlobPool );
		m_pArg2->SetBlobStorage ( pBlobPool );
		m_pArg3->SetBlobStorage ( pBlobPool );
	}
};


struct Filter_And final : public ISphFilter
{
	CSphVector<std::unique_ptr<ISphFilter>> m_dFilters;

	void Add ( std::unique_ptr<ISphFilter> pFilter )
	{
		m_dFilters.Add ( std::move ( pFilter ) );
	}

	bool Eval ( const CSphMatch & tMatch ) const final
	{
		for ( auto& pFilter: m_dFilters )
			if ( !pFilter->Eval ( tMatch ) )
				return false;
		return true;
	}

	bool EvalBlock ( const DWORD * pMinDocinfo, const DWORD * pMaxDocinfo ) const final
	{
		for ( auto& pFilter : m_dFilters )
			if ( !pFilter->EvalBlock ( pMinDocinfo, pMaxDocinfo ) )
				return false;
		return true;
	}

	bool Test ( const columnar::MinMaxVec_t & dMinMax ) const final		{ return m_dFilters.all_of ( [&dMinMax]( auto& pFilter ){ return pFilter->Test(dMinMax); } ); }
	void SetColumnar ( const columnar::Columnar_i * pColumnar ) final	{ m_dFilters.for_each ( [pColumnar]( auto& pFilter ){ pFilter->SetColumnar(pColumnar); } ); }

	std::unique_ptr<ISphFilter> Join ( std::unique_ptr<ISphFilter> pFilter ) final
	{
		Add ( std::move (pFilter) );
		return std::unique_ptr<ISphFilter>(this);
	}

	void SetBlobStorage ( const BYTE * pBlobPool ) final
	{
		for ( auto &pFilter : m_dFilters )
			pFilter->SetBlobStorage ( pBlobPool );
	}

	std::unique_ptr<ISphFilter> Optimize() final
	{
		if ( m_dFilters.GetLength()==2 )
		{
			auto pOpt = std::make_unique<Filter_And2> ( std::move ( m_dFilters[0] ), std::move ( m_dFilters[1] ) );
			m_dFilters.Reset();
			delete this;
			return pOpt;
		}
		if ( m_dFilters.GetLength()==3 )
		{
			auto pOpt = std::make_unique<Filter_And3> ( std::move ( m_dFilters[0] ), std::move ( m_dFilters[1] ), std::move ( m_dFilters[2] ) );
			m_dFilters.Reset();
			delete this;
			return pOpt;
		}
		return std::unique_ptr<ISphFilter>(this);
	}
};


struct Filter_Or final : public ISphFilter
{
	std::unique_ptr<ISphFilter> m_pLeft;
	std::unique_ptr<ISphFilter> m_pRight;

	Filter_Or ( std::unique_ptr<ISphFilter> pLeft, std::unique_ptr<ISphFilter> pRight )
		: m_pLeft ( std::move ( pLeft ) )
		, m_pRight ( std::move ( pRight ) )
	{}

	bool Eval ( const CSphMatch & tMatch ) const final
	{
		return ( m_pLeft->Eval ( tMatch ) || m_pRight->Eval ( tMatch ) );
	}

	bool EvalBlock ( const DWORD * pMinDocinfo, const DWORD * pMaxDocinfo ) const final
	{
		return ( m_pLeft->EvalBlock ( pMinDocinfo, pMaxDocinfo ) || m_pRight->EvalBlock ( pMinDocinfo, pMaxDocinfo ) );
	}

	bool Test ( const columnar::MinMaxVec_t & dMinMax ) const final
	{
		return ( m_pLeft->Test(dMinMax) || m_pRight->Test(dMinMax) );
	}

	void SetColumnar ( const columnar::Columnar_i * pColumnar ) final
	{
		m_pLeft->SetColumnar(pColumnar);
		m_pRight->SetColumnar(pColumnar);
	}

	void SetBlobStorage ( const BYTE * pBlobPool ) final
	{
		m_pLeft->SetBlobStorage ( pBlobPool );
		m_pRight->SetBlobStorage ( pBlobPool );
	}

	std::unique_ptr<ISphFilter> Optimize() final
	{
		m_pLeft->Optimize();
		m_pRight->Optimize();
		return std::unique_ptr<ISphFilter>(this);
	}
};


// not

struct Filter_Not final : public ISphFilter
{
	std::unique_ptr<ISphFilter> m_pFilter;

	explicit Filter_Not ( std::unique_ptr<ISphFilter> pFilter )
		: m_pFilter ( std::move ( pFilter ) )
	{
		assert ( m_pFilter );
	}

	bool Eval ( const CSphMatch & tMatch ) const final
	{
		return !m_pFilter->Eval ( tMatch );
	}

	bool EvalBlock ( const DWORD *, const DWORD * ) const final
	{
		// if block passes through the filter we can't just negate the
		// result since it's imprecise at this point
		return true;
	}

	void SetBlobStorage ( const BYTE * pBlobPool ) final
	{
		m_pFilter->SetBlobStorage ( pBlobPool );
	}

	void SetColumnar ( const columnar::Columnar_i * pColumnar ) final
	{
		m_pFilter->SetColumnar(pColumnar);
	}
};

class Filter_ProxyHeavy final : public ISphFilter
{
	std::unique_ptr<ISphFilter> m_pFilter;
	int m_iDesiredStack;

public:
	NONCOPYMOVABLE( Filter_ProxyHeavy );

	Filter_ProxyHeavy ( std::unique_ptr<ISphFilter> pFilter, int iDesiredStack )
			: m_pFilter ( std::move ( pFilter ) )
			, m_iDesiredStack { iDesiredStack }
	{
		assert ( m_pFilter );
	}

	bool Eval ( const CSphMatch & tMatch ) const final
	{
		return m_pFilter->Eval ( tMatch );
	}

	bool EvalBlock ( const DWORD * uVal1, const DWORD * uVal2 ) const final
	{
		return m_pFilter->EvalBlock ( uVal1, uVal2 );
	}

	void SetBlobStorage ( const BYTE * pBlobPool ) final
	{
		m_pFilter->SetBlobStorage ( pBlobPool );
	}

	void SetColumnar ( const columnar::Columnar_i * pColumnar ) final
	{
		m_pFilter->SetColumnar ( pColumnar );
	}

	~Filter_ProxyHeavy() final
	{
		if ( !m_pFilter )
			return;
		if ( m_iDesiredStack<0 )
			return;
		auto iUsedStack = Threads::GetStackUsed ();
		auto iMyStack = Threads::MyStackSize ();
		if ( iUsedStack + m_iDesiredStack < iMyStack )
			return;

		Threads::Coro::Continue ( (int) m_iDesiredStack, [this] { m_pFilter.reset (); } );
	}
};

/// impl

std::unique_ptr<ISphFilter> ISphFilter::Join ( std::unique_ptr<ISphFilter> pFilter )
{
	auto pAnd = std::make_unique<Filter_And>();

	pAnd->Add ( std::unique_ptr<ISphFilter> ( this ) );
	pAnd->Add ( std::move ( pFilter ) );

	return pAnd;
}

/// helper functions

CSphString FilterType2Str ( ESphFilter eFilterType )
{
	CSphString sFilterName;
	switch ( eFilterType )
	{
	case SPH_FILTER_VALUES:			sFilterName = "intvalues"; break;
	case SPH_FILTER_RANGE:			sFilterName = "intrange"; break;
	case SPH_FILTER_FLOATRANGE:		sFilterName = "floatrange"; break;
	case SPH_FILTER_STRING:			sFilterName = "string"; break;
	case SPH_FILTER_STRING_LIST:	sFilterName = "stringlist"; break;
	case SPH_FILTER_NULL:			sFilterName = "null"; break;
	default:						sFilterName.SetSprintf ( "(filter-type-%d)", eFilterType ); break;
	}

	return sFilterName;
}


static inline std::unique_ptr<ISphFilter> ReportError ( CSphString & sError, const char * sMessage, ESphFilter eFilterType )
{
	sError.SetSprintf ( sMessage, FilterType2Str(eFilterType).cstr() );
	return nullptr;
}


#define CREATE_RANGE_FILTER(FILTER,SETTINGS) \
{ \
	if ( SETTINGS.m_bHasEqualMin ) \
	{ \
		if ( SETTINGS.m_bHasEqualMax ) \
			return std::make_unique<FILTER<true,true>>(); \
		else \
			return std::make_unique<FILTER<true,false>>(); \
	} else \
	{ \
		if ( SETTINGS.m_bHasEqualMax ) \
			return std::make_unique<FILTER<false,true>>(); \
		else \
			return std::make_unique<FILTER<false,false>>(); \
	} \
}


#define CREATE_RANGE_FILTER_WITH_OPEN(FILTER,SETTINGS) \
{ \
	if ( SETTINGS.m_bOpenLeft ) \
	{ \
		if ( SETTINGS.m_bHasEqualMax ) \
			return std::make_unique <FILTER<true,true,true,false>>(); \
		else \
			return std::make_unique <FILTER<true,false,true,false>>(); \
	} else if ( SETTINGS.m_bOpenRight ) \
	{ \
		if ( SETTINGS.m_bHasEqualMin ) \
			return std::make_unique <FILTER<true,true,false,true>>(); \
		else \
			return std::make_unique <FILTER<false,true,false,true>>(); \
	} \
	assert ( !SETTINGS.m_bOpenLeft && !SETTINGS.m_bOpenRight ); \
	if ( SETTINGS.m_bHasEqualMin ) \
	{ \
		if ( SETTINGS.m_bHasEqualMax ) \
			return std::make_unique <FILTER<true,true,false,false>>(); \
		else \
			return std::make_unique <FILTER<true,false,false,false>>(); \
	} else \
	{ \
		if ( SETTINGS.m_bHasEqualMax ) \
			return std::make_unique <FILTER<false,true,false,false>>(); \
		else \
			return std::make_unique <FILTER<false,false,false,false>>(); \
	} \
}


#define CREATE_MVA_RANGE_FILTER(FILTER,T,SETTINGS) \
{ \
	if ( SETTINGS.m_bHasEqualMin ) \
	{ \
		if ( SETTINGS.m_bHasEqualMax ) \
			return std::make_unique<FILTER<T,true,true>>(); \
		else \
			return std::make_unique<FILTER<T,true,false>>(); \
	} else \
	{ \
		if ( SETTINGS.m_bHasEqualMax ) \
			return std::make_unique<FILTER<T,false,true>>(); \
		else \
			return std::make_unique<FILTER<T,false,false>>(); \
	} \
}


#define CREATE_EXPR_RANGE_FILTER(FILTER,EXPR,bHasEqualMin,bHasEqualMax) \
{ \
	if ( bHasEqualMin ) \
	{ \
		if ( bHasEqualMax ) \
			return std::make_unique<FILTER<true,true>>(EXPR); \
		else \
			return std::make_unique<FILTER<true,false>>(EXPR); \
	} else \
	{ \
		if ( bHasEqualMax ) \
			return std::make_unique<FILTER<false,true>>(EXPR); \
		else \
			return std::make_unique<FILTER<false,false>>(EXPR); \
	} \
}


static std::unique_ptr<ISphFilter> CreateSpecialFilter ( const CSphString & sName, const CSphFilterSettings & tSettings, const CreateFilterContext_t & tCtx, CSphString & sError )
{
	if ( sName=="@weight" )
	{
		switch ( tSettings.m_eType )
		{
		case SPH_FILTER_VALUES:	return std::make_unique<Filter_WeightValues>();
		case SPH_FILTER_RANGE:	CREATE_RANGE_FILTER ( Filter_WeightRange, tSettings );
		default:
			return ReportError ( sError, "unsupported filter type '%s' on @weight", tSettings.m_eType );
		}
	}

	return nullptr;
}


static std::unique_ptr<ISphFilter> CreateFilter ( const CSphFilterSettings & tSettings, ESphFilter eFilterType,ESphAttr eAttrType, const CSphAttrLocator & tLoc, ESphCollation eCollation, CSphString & sError, CSphString & sWarning )
{
	if ( IsMvaAttr(eAttrType) )
	{
		if (!( eFilterType==SPH_FILTER_VALUES || eFilterType==SPH_FILTER_RANGE ))
			return ReportError ( sError, "unsupported filter type '%s' on MVA column", eFilterType );

		if ( tSettings.m_eMvaFunc==SPH_MVAFUNC_NONE )
			sWarning.SetSprintf ( "use an explicit ANY()/ALL() around a filter on MVA column" );

		bool bWide = eAttrType==SPH_ATTR_INT64SET || eAttrType==SPH_ATTR_INT64SET_PTR;
		bool bRange = ( eFilterType==SPH_FILTER_RANGE );
		bool bAll = ( tSettings.m_eMvaFunc==SPH_MVAFUNC_ALL );
		int iIndex = bWide*4 + bRange*2 + bAll;

		switch ( iIndex )
		{
			case 0:	return std::make_unique<Filter_MVAValues_Any_c<DWORD>>();
			case 1:	return std::make_unique<Filter_MVAValues_All_c<DWORD>>();

			case 2:	CREATE_MVA_RANGE_FILTER ( Filter_MVARange_Any_c, DWORD, tSettings );
			case 3:	CREATE_MVA_RANGE_FILTER ( Filter_MVARange_All_c, DWORD, tSettings );

			case 4:	return std::make_unique<Filter_MVAValues_Any_c<int64_t>>();
			case 5:	return std::make_unique<Filter_MVAValues_All_c<int64_t>>();

			case 6:	CREATE_MVA_RANGE_FILTER ( Filter_MVARange_Any_c, int64_t, tSettings );
			case 7:	CREATE_MVA_RANGE_FILTER ( Filter_MVARange_All_c, int64_t, tSettings );
			default:
				assert (false && "UB in CreateFilter");
		}
	}

	// float
	if ( eAttrType==SPH_ATTR_FLOAT )
	{
		if ( eFilterType==SPH_FILTER_FLOATRANGE || eFilterType==SPH_FILTER_RANGE )
			CREATE_RANGE_FILTER ( Filter_FloatRange, tSettings );

		return ReportError ( sError, "unsupported filter type '%s' on float column", eFilterType );
	}

	if ( eAttrType==SPH_ATTR_STRING || eAttrType==SPH_ATTR_STRINGPTR )
	{
		if ( eFilterType==SPH_FILTER_STRING_LIST )
		{
			if ( tSettings.m_eMvaFunc==SPH_MVAFUNC_NONE )
				return std::make_unique<Filter_StringValues_c> ( eCollation );
			else if ( tSettings.m_eMvaFunc==SPH_MVAFUNC_ANY )
				return std::make_unique<Filter_StringTagsAny_c>();
			else if ( tSettings.m_eMvaFunc==SPH_MVAFUNC_ALL )
				return std::make_unique<Filter_StringTagsAll_c>();
		}
		else if ( tSettings.m_eStrCmpDir==EStrCmpDir::EQ )
			return std::make_unique<FilterString_c> ( eCollation, tSettings.m_bExclude );
		else
			return std::make_unique<FilterStringCmp_c> ( eCollation, tSettings.m_bExclude, tSettings.m_eStrCmpDir );
	}

	// non-float, non-MVA
	switch ( eFilterType )
	{
		case SPH_FILTER_VALUES:
			if ( tSettings.GetNumValues()==1 && ( eAttrType==SPH_ATTR_INTEGER || eAttrType==SPH_ATTR_BIGINT || eAttrType==SPH_ATTR_TOKENCOUNT ) )
			{
				if ( ( eAttrType==SPH_ATTR_INTEGER || eAttrType==SPH_ATTR_TOKENCOUNT ) && !tLoc.m_bDynamic && tLoc.m_iBitCount==32 && ( tLoc.m_iBitOffset % 32 )==0 )
					return std::make_unique<Filter_SingleValueStatic32>();
				else
					return std::make_unique<Filter_SingleValue>();
			} else
				return std::make_unique<Filter_Values>();

		case SPH_FILTER_RANGE:	CREATE_RANGE_FILTER_WITH_OPEN ( Filter_Range, tSettings );
		default:				return ReportError ( sError, "unsupported filter type '%s' on int column", eFilterType );
	}
}

//////////////////////////////////////////////////////////////////////////
// EXPRESSION STUFF
//////////////////////////////////////////////////////////////////////////

template<typename BASE>
class ExprFilter_c : public BASE
{
public:
	explicit ExprFilter_c ( ISphExpr * pExpr )
		: m_pExpr ( pExpr )
	{
		SafeAddRef ( pExpr );
	}

	void SetBlobStorage ( const BYTE * pBlobPool ) final
	{
		m_pBlobPool = pBlobPool;
		if ( m_pExpr )
			m_pExpr->Command ( SPH_EXPR_SET_BLOB_POOL, (void*)pBlobPool );
	}

	void SetColumnar ( const columnar::Columnar_i * pColumnar ) final
	{
		if ( !m_pExpr )
			return;

		m_pExpr->Command ( SPH_EXPR_SET_COLUMNAR, (void*)pColumnar );
	}

protected:
	const BYTE *				m_pBlobPool {nullptr};
	CSphRefcountedPtr<ISphExpr>	m_pExpr;
};


template < bool HAS_EQUAL_MIN, bool HAS_EQUAL_MAX >
class ExprFilterFloatRange_c : public ExprFilter_c<IFilter_Range>
{
public:
	explicit ExprFilterFloatRange_c ( ISphExpr * pExpr )
		: ExprFilter_c<IFilter_Range> ( pExpr )
	{}

	float m_fMinValue = 0.0f;
	float m_fMaxValue = 0.0f;

	void SetRangeFloat ( float fMin, float fMax ) override
	{
		m_fMinValue = fMin;
		m_fMaxValue = fMax;
	}

	bool Eval ( const CSphMatch & tMatch ) const final
	{
		return EvalRange<HAS_EQUAL_MIN, HAS_EQUAL_MAX,false,false,float> ( m_pExpr->Eval ( tMatch ), m_fMinValue, m_fMaxValue );
	}
};


// The engine-injected knn guard: a doc without a vector must not match a knn query (its distance would be FLT_MAX).
class Filter_KNNVecGuard_c final : public ExprFilter_c<ISphFilter>
{
public:
	explicit Filter_KNNVecGuard_c ( ISphExpr * pExpr )
		: ExprFilter_c<ISphFilter> ( pExpr )
	{}

	bool Eval ( const CSphMatch & tMatch ) const final
	{
		return m_pExpr->IntEval(tMatch)!=0;
	}
};


static void AddKNNVecGuard ( CreateFilterContext_t & tCtx )
{
	if ( !tCtx.m_bAddKNNDistFilter )
		return;

	assert ( tCtx.m_pMatchSchema );
	if ( !CanAddKNNDistFilter ( *tCtx.m_pMatchSchema ) )
		return;

	const CSphColumnInfo * pAttr = tCtx.m_pMatchSchema->GetAttr ( GetKnnDistAttrName() );
	CSphRefcountedPtr<ISphExpr> pHasVec { CreateExpr_KNNHasVec ( pAttr->m_pExpr ) };
	auto pGuard = std::make_unique<Filter_KNNVecGuard_c> ( pHasVec );
	pGuard->SetBlobStorage ( tCtx.m_pBlobPool );
	pGuard->SetColumnar ( tCtx.m_pColumnar );

	// last in the chain: the cheaper user filters get to reject the row first
	tCtx.m_pFilter = sphJoinFilters ( std::move ( tCtx.m_pFilter ), std::move ( pGuard ) );
}


template < bool HAS_EQUAL_MIN, bool HAS_EQUAL_MAX >
class ExprFilterRange_c : public ExprFilter_c<IFilter_Range>
{
public:
	explicit ExprFilterRange_c ( ISphExpr * pExpr )
		: ExprFilter_c<IFilter_Range> ( pExpr )
	{}

	bool Eval ( const CSphMatch & tMatch ) const final
	{
		return EvalRange<HAS_EQUAL_MIN, HAS_EQUAL_MAX> ( m_pExpr->Int64Eval(tMatch), m_iMinValue, m_iMaxValue );
	}
};


class ExprFilterValues_c : public ExprFilter_c<IFilter_Values>
{
public:
	explicit ExprFilterValues_c ( ISphExpr * pExpr )
		: ExprFilter_c<IFilter_Values> ( pExpr )
	{}

	bool Eval ( const CSphMatch & tMatch ) const final
	{
		assert ( this->m_pExpr );
		return EvalValues ( m_pExpr->Int64Eval ( tMatch ) );
	}
};


template <EStrCmpDir DIR>
class ExprFilterString_T : public ExprFilter_c<ISphFilter>
{
protected:
	CSphString				m_sVal;
	int						m_iValLength = 0;
	SphStringCmp_fn			m_fnStrCmp;
	bool					m_bEq;

public:
	explicit ExprFilterString_T ( ISphExpr * pExpr, ESphCollation eCollation, bool bEq )
		: ExprFilter_c<ISphFilter> ( pExpr )
		, m_fnStrCmp ( GetStringCmpFunc ( eCollation ) )
		, m_bEq ( bEq )
	{}

	void SetRefString ( const CSphString * pRef, int iCount )
	{
		assert ( iCount<2 );
		if ( pRef )
		{
			m_sVal = *pRef;
			m_iValLength = m_sVal.Length();
		}
	}

	bool Eval ( const CSphMatch & tMatch ) const
	{
		// attribute storages can fetch string length without reading the string itself
		// a different length only rules out equality
		if_const ( DIR==EStrCmpDir::EQ )
		{
			int iLen = m_pExpr->StringLenEval ( tMatch );
			// StringLenEval returns -1 if not supported by expression
			if ( iLen!=-1 && m_iValLength!=iLen )
				return false;
		}

		const BYTE * pVal = nullptr;
		int iLen = m_pExpr->StringEval ( tMatch, &pVal );
		int iCmp = m_fnStrCmp ( {pVal, iLen}, {(const BYTE *) m_sVal.cstr (), m_iValLength}, false );
		FreeDataPtr ( *m_pExpr, pVal );

		if_const ( DIR==EStrCmpDir::EQ )
			return m_bEq==( iCmp==0 );

		return DIR==EStrCmpDir::LT ? iCmp<0 : iCmp>0;
	}
};

class ExprFilterStringValues_c : public ExprFilterString_T<EStrCmpDir::EQ>
{
private:
	StrVec_t m_dValues;

public:
	ExprFilterStringValues_c ( ISphExpr * pExpr, ESphCollation eCollation, bool bEq )
		: ExprFilterString_T<EStrCmpDir::EQ> ( pExpr, eCollation, bEq )
	{}

	void SetRefString ( const CSphString * pRef, int iCount )
	{
		CollectStrings ( pRef, iCount, m_dValues );
	}

	bool Eval ( const CSphMatch & tMatch ) const
	{
		const BYTE * pVal = nullptr;
		int iLen = m_pExpr->StringEval ( tMatch, &pVal );
		ByteBlob_t sRef ( pVal, iLen );

		bool bMatch = m_dValues.any_of( [this, &sRef] ( const CSphString & sVal )
		{
			bool bEq = m_fnStrCmp ( sRef, ByteBlob_t ( sVal ), false )==0;
			return ( m_bEq==bEq );
		});

		FreeDataPtr ( *m_pExpr, pVal );
		return bMatch;
	}
};

class ExprFilterNull_c : public ExprFilter_c<ISphFilter>
{
public:
	ExprFilterNull_c ( ISphExpr * pExpr, bool bEquals, bool bCheckOnlyKey )
		: ExprFilter_c<ISphFilter> ( pExpr )
		, m_bEquals ( bEquals )
		, m_bCheckOnlyKey ( bCheckOnlyKey )
	{}

	void SetLocator ( const CSphAttrLocator & tLocator ) final
	{
		m_tLoc = tLocator;
	}

	ESphJsonType GetKey ( const CSphMatch & tMatch ) const
	{
		if ( !m_pExpr )
			return JSON_EOF;

		uint64_t uValue = m_pExpr->Int64Eval ( tMatch );
		if ( uValue==0 ) // either no data or invalid path
			return JSON_EOF;

		return sphJsonUnpackType ( uValue );
	}

	bool Eval ( const CSphMatch & tMatch ) const final
	{
		if ( !m_pExpr ) // regular attribute? return true if blob size is null
		{
			int iLen = sphGetBlobAttrLen ( tMatch, m_tLoc, m_pBlobPool );
			return m_bEquals ^ ( iLen!=0 );
		}

		// possibly json
		ESphJsonType eRes = GetKey ( tMatch );
		if ( m_bCheckOnlyKey )
			return ( eRes!=JSON_EOF );

		return m_bEquals ^ ( eRes!=JSON_EOF && eRes!=JSON_NULL );
	}

protected:
	CSphAttrLocator	m_tLoc;
	const bool		m_bEquals;
	const bool		m_bCheckOnlyKey;
};

// TODO: implement expression -> filter tree optimization to extract filters from general expression and got rid of all filters wo block-level optimizer
// wrapper for whole expression that evaluates to 0 and 1 on filtering
class ExprFilterProxy_c : public ExprFilter_c<ISphFilter>
{
protected:
	ESphAttr m_eAttrType = SPH_ATTR_NONE;

public:
	ExprFilterProxy_c ( ISphExpr * pExpr, ESphAttr eAttrType )
		: ExprFilter_c<ISphFilter> ( pExpr )
		, m_eAttrType ( eAttrType )
	{}

	bool Eval ( const CSphMatch & tMatch ) const final
	{
		switch ( m_eAttrType )
		{
			case SPH_ATTR_INTEGER:
				return ( m_pExpr->IntEval ( tMatch )>0 );

			case SPH_ATTR_BIGINT:
			case SPH_ATTR_JSON_FIELD:
				return ( m_pExpr->Int64Eval ( tMatch )>0 );

			case SPH_ATTR_INT64SET:
			case SPH_ATTR_UINT32SET:
				return ( m_pExpr->IntEval ( tMatch )>0 );

			default:
				return ( m_pExpr->Eval ( tMatch )>0.0f );
		}
	}
};


// numeric filter (=, IN, ranges) on a json field, plain or in any() / all(): a scalar is checked as before,
// an array matches when any element (for all(), every element of a non-empty array) matches as a scalar
// of the same type would, like MVA and json string arrays
class ExprFilterJsonValue_c : public IFilter_Values
{
public:
	ExprFilterJsonValue_c ( ISphExpr * pJson, const CSphFilterSettings & tSettings, const CommonFilterSettings_t & tFixedSettings )
		: m_pJson ( pJson )
		, m_tRange ( tFixedSettings )
		, m_bAll ( tSettings.m_eMvaFunc==SPH_MVAFUNC_ALL )
	{
		SafeAddRef ( pJson );
	}

	void SetBlobStorage ( const BYTE * pBlobPool ) final
	{
		m_pBlobPool = pBlobPool;
		m_pJson->Command ( SPH_EXPR_SET_BLOB_POOL, (void*)pBlobPool );
	}

	void SetColumnar ( const columnar::Columnar_i * pColumnar ) final	{ m_pJson->Command ( SPH_EXPR_SET_COLUMNAR, (void*)pColumnar ); }

	bool Eval ( const CSphMatch & tMatch ) const final
	{
		uint64_t uPacked = m_pJson->Int64Eval ( tMatch );
		bson::NodeHandle_t tNode { m_pBlobPool + sphJsonUnpackOffset ( uPacked ), sphJsonUnpackType ( uPacked ) };
		if ( !bson::IsArray ( tNode ) )
			return EvalValue ( tNode );

		// stop at the first match, or for all() at the first element that does not match; an empty array does not match
		bool bMatch = false;
		bson::ForSome ( tNode, [this, &bMatch] ( const bson::NodeHandle_t & tElem )
		{
			bMatch = EvalValue ( tElem );
			return bMatch==m_bAll;
		} );

		return bMatch;
	}

private:
	CSphRefcountedPtr<ISphExpr>	m_pJson;
	const BYTE *				m_pBlobPool = nullptr;
	CommonFilterSettings_t		m_tRange;	// json filters keep the settings as given (no attribute type fixup)
	bool						m_bAll;

	// a scalar or an array element, read as a number the way a json value converts everywhere (bson::Int / bson::Double)
	bool EvalValue ( const bson::NodeHandle_t & tNode ) const
	{
		if ( m_tRange.m_eType==SPH_FILTER_FLOATRANGE )
			return EvalRange ( (float)bson::Double ( tNode ), m_tRange );

		// an int filter compares a double value as a double: cut to int, 2.5 would be equal to 2
		double fValue;
		if ( GetDouble ( tNode, fValue ) )
		{
			if ( m_tRange.m_eType==SPH_FILTER_VALUES )
				return m_tValues.any_of ( [fValue] ( SphAttr_t tValue ) { return (double)tValue==fValue; } );

			return EvalRange ( fValue, m_tRange );
		}

		int64_t iValue = bson::Int ( tNode );
		return m_tRange.m_eType==SPH_FILTER_VALUES ? EvalValues ( iValue ) : EvalRange ( iValue, m_tRange );
	}

	// a json double, or a string that converts to one
	static bool GetDouble ( const bson::NodeHandle_t & tNode, double & fValue )
	{
		if ( bson::IsDouble ( tNode ) )
		{
			fValue = bson::Double ( tNode );
			return true;
		}

		if ( tNode.second!=JSON_STRING )
			return false;

		Str_t tStr = bson::RawBlob ( tNode );
		ESphJsonType eType;
		int64_t iValue;
		return sphJsonStringToNumber ( tStr.first, tStr.second, eType, iValue, fValue ) && eType==JSON_DOUBLE;
	}
};


static std::unique_ptr<ISphFilter> SetupJsonExpr ( CSphRefcountedPtr<ISphExpr> & pExpr, const CSphFilterSettings & tSettings, const CommonFilterSettings_t & tFixedSettings, ESphCollation eCollation )
{
	// auto-convert all JSON types except SPH_FILTER_NULL, it needs more info
	bool bAutoConvert = false;
	bool bJsonExpr = false;
	if ( pExpr && tFixedSettings.m_eType!=SPH_FILTER_NULL )
		bJsonExpr = pExpr->IsJson ( bAutoConvert );

	if ( !bJsonExpr )
		return nullptr;

	ISphExpr* pFoo = nullptr;
	AT_SCOPE_EXIT ( [&pFoo] { if (pFoo) pFoo->Release(); } );

	// ALL('a','b') matches when every listed value is present, as ALL() on string tags does
	if ( tFixedSettings.m_eType==SPH_FILTER_STRING_LIST && tSettings.m_eMvaFunc==SPH_MVAFUNC_ALL && tSettings.m_dStrings.GetLength()>1 )
	{
		auto pAll = std::make_unique<Filter_And>();
		for ( int i = 0; i<tSettings.m_dStrings.GetLength(); ++i )
		{
			CSphRefcountedPtr<ISphExpr> pIn { ExprJsonIn ( tSettings.m_dStrings.Slice ( i, 1 ), pExpr, eCollation ) };
			pAll->Add ( std::make_unique<ExprFilterProxy_c> ( pIn, SPH_ATTR_INTEGER ) );
		}
		return pAll;
	}

	// IN only checks equality; ordered string comparisons go to the converted field below
	if ( tFixedSettings.m_eType==SPH_FILTER_STRING_LIST || ( tFixedSettings.m_eType==SPH_FILTER_STRING && tFixedSettings.m_eStrCmpDir==EStrCmpDir::EQ ) )
		return std::make_unique<ExprFilterProxy_c> ( pFoo = ExprJsonIn ( tSettings.m_dStrings, pExpr, eCollation ), SPH_ATTR_INTEGER );

	// numeric filters, plain or in any() / all(), check each element of a json array
	if ( !bAutoConvert && ( tFixedSettings.m_eType==SPH_FILTER_VALUES || tFixedSettings.m_eType==SPH_FILTER_RANGE || tFixedSettings.m_eType==SPH_FILTER_FLOATRANGE ) )
		return std::make_unique<ExprFilterJsonValue_c> ( pExpr, tSettings, tFixedSettings );

	if ( !bAutoConvert )
		pExpr = sphJsonFieldConv(pExpr);

	return nullptr;
}


static std::unique_ptr<ISphFilter> CreateExprFilterString ( ISphExpr * pExpr, ESphCollation eCollation, EStrCmpDir eStrCmpDir, bool bEq )
{
	switch ( eStrCmpDir )
	{
		case EStrCmpDir::LT:	return std::make_unique<ExprFilterString_T<EStrCmpDir::LT>> ( pExpr, eCollation, bEq );
		case EStrCmpDir::GT:	return std::make_unique<ExprFilterString_T<EStrCmpDir::GT>> ( pExpr, eCollation, bEq );
		default:				return std::make_unique<ExprFilterString_T<EStrCmpDir::EQ>> ( pExpr, eCollation, bEq );
	}
}


static std::unique_ptr<ISphFilter> CreateFilterExpr ( ISphExpr * _pExpr, const CSphFilterSettings & tSettings, const CommonFilterSettings_t & tFixedSettings, CSphString & sError, ESphCollation eCollation, ESphAttr eAttrType )
{
	CSphRefcountedPtr<ISphExpr> pExpr { _pExpr };
	SafeAddRef ( _pExpr );

	std::unique_ptr<ISphFilter> pRes = SetupJsonExpr ( pExpr, tSettings, tFixedSettings, eCollation );
	if ( pRes )
		return pRes;

	switch ( tFixedSettings.m_eType )
	{
		case SPH_FILTER_VALUES:			return std::make_unique<ExprFilterValues_c> ( pExpr );
		case SPH_FILTER_FLOATRANGE:		CREATE_EXPR_RANGE_FILTER ( ExprFilterFloatRange_c, pExpr, tSettings.m_bHasEqualMin, tSettings.m_bHasEqualMax );
		case SPH_FILTER_RANGE:			CREATE_EXPR_RANGE_FILTER ( ExprFilterRange_c, pExpr, tSettings.m_bHasEqualMin, tSettings.m_bHasEqualMax );
		case SPH_FILTER_STRING:			return CreateExprFilterString ( pExpr, eCollation, tFixedSettings.m_eStrCmpDir, tSettings.m_bHasEqualMin || tSettings.m_bHasEqualMax );
		case SPH_FILTER_STRING_LIST:	return std::make_unique<ExprFilterStringValues_c> ( pExpr, eCollation, tSettings.m_bHasEqualMin || tSettings.m_bHasEqualMax );
		case SPH_FILTER_NULL:			return std::make_unique<ExprFilterNull_c> ( pExpr, tSettings.m_bIsNull, false );
		case SPH_FILTER_EXPRESSION:
		{
			if ( eAttrType!=SPH_ATTR_INTEGER && eAttrType!=SPH_ATTR_BIGINT && eAttrType!=SPH_ATTR_JSON_FIELD && eAttrType!=SPH_ATTR_FLOAT
				&& eAttrType!=SPH_ATTR_INT64SET && eAttrType!=SPH_ATTR_UINT32SET )
			{
				sError = "filter expression must evaluate to integer or float";
				return nullptr;
			} else
			{
				return std::make_unique<ExprFilterProxy_c> ( pExpr, eAttrType );
			}
		}
		default:
			sError = "this filter type on expressions is not implemented yet";
			return nullptr;
	}
}


static std::unique_ptr<ISphFilter> TryToCreateExpressionFilter ( CSphRefcountedPtr<ISphExpr> & pExpr, const CSphString & sAttrName, const ISphSchema & tSchema, const CSphFilterSettings & tSettings, const CommonFilterSettings_t & tFixedSettings, ExprParseArgs_t & tExprArgs, CSphString & sError )
{
	pExpr = sphExprParse ( sAttrName.cstr(), tSchema, sError, tExprArgs );
	if ( pExpr && pExpr->UsesDocstore() )
	{
		sError.SetSprintf ( "unsupported filter on field '%s' (filters are supported only on attributes, not stored fields)", sAttrName.cstr() );
		pExpr = nullptr;
		return nullptr;
	}

	if ( pExpr )
		return CreateFilterExpr ( pExpr, tSettings, tFixedSettings, sError, tExprArgs.m_eCollation, *tExprArgs.m_pAttrType );

	if ( sError.IsEmpty() )
		sError.SetSprintf ( "no such filter attribute '%s'", sAttrName.cstr() );

	return nullptr;
}


static void SetFilterLocator ( const std::unique_ptr<ISphFilter>& pFilter, const CSphFilterSettings & tSettings, const CreateFilterContext_t & tCtx, const CSphString & sAttrName )
{
	if ( !pFilter )
		return;

	assert ( tCtx.m_pMatchSchema );
	const ISphSchema & tSchema = *tCtx.m_pMatchSchema;

	int iAttr = ( tSettings.m_eType!=SPH_FILTER_EXPRESSION ? tSchema.GetAttrIndex ( sAttrName.cstr() ) : -1 );
	if ( iAttr==-1 )
		return;

	const CSphColumnInfo & tAttr = tSchema.GetAttr(iAttr);

	pFilter->SetLocator ( tAttr.m_tLocator );
}


static void SetFilterSettings ( const std::unique_ptr<ISphFilter>& pFilter, const CSphFilterSettings & tSettings, const CommonFilterSettings_t & tFixedSettings, const CreateFilterContext_t & tCtx )
{
	if ( !pFilter )
		return;

	pFilter->SetBlobStorage ( tCtx.m_pBlobPool );
	pFilter->SetColumnar ( tCtx.m_pColumnar );
	pFilter->SetRange ( tSettings.m_iMinValue, tSettings.m_iMaxValue );
	if ( tFixedSettings.m_eType==SPH_FILTER_FLOATRANGE )
		pFilter->SetRangeFloat ( (float)tFixedSettings.m_fMinValue, (float)tFixedSettings.m_fMaxValue );

	pFilter->SetRefString ( tSettings.m_dStrings.Begin(), tSettings.m_dStrings.GetLength() );
	if ( tSettings.GetNumValues() > 0 )
	{
		pFilter->SetValues ( tSettings.GetValues() );
#ifndef NDEBUG
		// check that the values are actually sorted
		const auto& tValues = tSettings.GetValues();
		for ( int i = 1; i < tValues.GetLength(); ++i )
			assert ( tValues[i] >= tValues[i - 1] );
#endif
	}
}


static void TryToCreateExcludeFilter ( std::unique_ptr<ISphFilter>& pFilter, const CSphFilterSettings & tSettings )
{
	if ( !pFilter || pFilter->CanExclude() ) // some filters can handle exclude flag themselves
		return;

	if ( tSettings.m_bExclude )
		pFilter = std::make_unique<Filter_Not> ( std::move ( pFilter ) );
}


// LIKE is an expression over its column, and the column decides whether there is a value to compare
static ISphExpr * ParseLikeColumn ( const CSphFilterSettings & tSettings, const CreateFilterContext_t & tCtx, const CSphString & sAttrName, ESphAttr & eAttrType )
{
	const Str_t tColumn = tSettings.m_eType==SPH_FILTER_EXPRESSION ? GetLikeColumn ( sAttrName ) : Str_t { nullptr, 0 };
	if ( !tColumn.first )
		return nullptr;

	CSphString sError;
	ExprParseArgs_t tExprArgs;
	tExprArgs.m_pAttrType = &eAttrType;
	tExprArgs.m_eCollation = tCtx.m_eCollation;
	tExprArgs.m_pJoinIdx = tCtx.m_sJoinIdx.Length() ? &tCtx.m_sJoinIdx : nullptr;
	tExprArgs.m_pJoinIdxLeft = tCtx.m_sJoinIdxLeft.Length() ? &tCtx.m_sJoinIdxLeft : nullptr;
	return sphExprParse ( CSphString ( tColumn ).cstr(), *tCtx.m_pMatchSchema, sError, tExprArgs );
}


static void TryToCreateJsonNullFilter ( std::unique_ptr<ISphFilter>& pFilter, const CSphFilterSettings & tSettings, const CreateFilterContext_t & tCtx, ESphAttr eAttrType, ISphExpr * pExpr )
{
	if ( !pFilter || !pExpr )
		return;

	// filter for json || json.field needs to check that key exists
	if ( ( eAttrType==SPH_ATTR_JSON || eAttrType==SPH_ATTR_JSON_FIELD ) && tSettings.m_eType!=SPH_FILTER_NULL )
	{
		auto pNotNull = std::make_unique<ExprFilterNull_c> ( pExpr, false, true );
		pNotNull->SetBlobStorage ( tCtx.m_pBlobPool );
		pFilter = std::make_unique<Filter_And2> ( std::move ( pFilter ), std::move ( pNotNull ) );
	}
}


static bool TryToCreateSpecialFilter ( std::unique_ptr<ISphFilter> & pFilter, const CSphFilterSettings & tSettings, const CreateFilterContext_t & tCtx, bool bHaving, const CSphString & sAttrName, CSphString & sError )
{
	assert ( !pFilter );

	// try to create a filter on a special attribute
	if ( sAttrName.Begins("@") && !bHaving && ( sAttrName=="@groupby" || sAttrName=="@count" || sAttrName=="@distinct" ) )
	{
		sError.SetSprintf ( "unsupported filter column '%s'", sAttrName.cstr() );
		return false;
	}

	if ( sAttrName.Begins("@") )
	{
		pFilter = CreateSpecialFilter ( sAttrName, tSettings, tCtx, sError );
		if ( !pFilter && !sError.IsEmpty() )
			return false;
	}

	return true;
}


static bool IsColumnarAliasedAttr ( const ISphSchema & tLookupSchema, const CSphString & sAliasedCol )
{
	int iAliasedAttr = tLookupSchema.GetAttrIndex ( sAliasedCol.cstr() );
	if ( iAliasedAttr<0 )
		return false;

	const CSphColumnInfo & tAliasedAttr = tLookupSchema.GetAttr ( iAliasedAttr );
	return tAliasedAttr.IsColumnar() || tAliasedAttr.IsColumnarExpr();
}


static bool CanSpawnColumnarFilter ( int iAttr, const ISphSchema & tSchema, const ISphSchema * pIndexSchema )
{
	if ( iAttr<0 )
		return false;

	const CSphColumnInfo & tCol = tSchema.GetAttr(iAttr);
	if ( tCol.IsColumnar() )
		return true;

	// spawn special filter even if we have an expression in the column
	// because the filter is (usually) faster
	if ( tCol.IsColumnarExpr() && tCol.m_eStage>SPH_EVAL_PREFILTER )
	{
		// columnar expression for aggregate should be filtered by plain filter
		return ( tCol.m_eAggrFunc==SPH_AGGR_NONE );
	}

	// we had a columnar expression in the select list that we wanted to evaluate at the final stage
	// we replaced it with a stored expression
	// now we want to create a columnar filter based on the original columnar attribute
	if ( !tCol.IsStoredExpr() )
		return false;

	CSphString sAliasedCol;
	tCol.m_pExpr->Command ( SPH_EXPR_GET_COLUMNAR_COL, &sAliasedCol );
	if ( IsColumnarAliasedAttr ( tSchema, sAliasedCol ) )
		return true;

	// result-set schemas can contain extra attrs shadowing base attrs by name;
	// check index schema too to resolve original aliased columnar attribute.
	if ( pIndexSchema && pIndexSchema!=&tSchema && IsColumnarAliasedAttr ( *pIndexSchema, sAliasedCol ) )
		return true;

	return false;
}


static void TryToCreateJoinNullFilter ( std::unique_ptr<ISphFilter> & pFilter, const CSphFilterSettings & tSettings, const CreateFilterContext_t & tCtx, const CSphString & sAttrName, CommonFilterSettings_t & tFixedSettings )
{
	if ( pFilter )
		return;

	assert ( tCtx.m_pMatchSchema );
	const ISphSchema & tSchema = *tCtx.m_pMatchSchema;

	int iAttr = tSchema.GetAttrIndex ( sAttrName.cstr() );
	if ( iAttr<0 )
		return;

	const CSphColumnInfo * pAttrMask = tSchema.GetAttr ( GetNullMaskAttrName() );
	const CSphColumnInfo & tAttr = tSchema.GetAttr(iAttr);
	if ( ( tAttr.m_uAttrFlags & CSphColumnInfo::ATTR_JOINED ) && pAttrMask && tFixedSettings.m_eType==SPH_FILTER_NULL )
		pFilter = CreateJoinNullFilter ( tSettings, pAttrMask->m_tLocator );
}


static void TryToCreateExpressionFilter ( std::unique_ptr<ISphFilter> & pFilter, const CSphFilterSettings & tSettings, const CreateFilterContext_t & tCtx, const CSphString & sAttrName,	const CommonFilterSettings_t & tFixedSettings, ESphAttr & eAttrType, CSphRefcountedPtr<ISphExpr> & pExpr, const CSphString * pJoinIdx, const CSphString * pJoinIdxLeft, CSphString & sError, CSphString & sWarning )
{
	if ( pFilter )
		return;

	assert ( tCtx.m_pMatchSchema );
	const ISphSchema & tSchema = *tCtx.m_pMatchSchema;

	int iAttr = ( tFixedSettings.m_eType!=SPH_FILTER_EXPRESSION ? tSchema.GetAttrIndex ( sAttrName.cstr() ) : -1 );
	bool bColumnar = CanSpawnColumnarFilter ( iAttr, tSchema, tCtx.m_pIndexSchema );

	if ( iAttr>=0 && !bColumnar )
	{
		pFilter = nullptr;
		return;
	}

	pFilter = TryToCreateColumnarFilter ( iAttr, tSchema, tSettings, tFixedSettings, tCtx.m_eCollation, sError, sWarning );
	if ( pFilter )
		return;

	ExprParseArgs_t tExprArgs;
	tExprArgs.m_pAttrType = &eAttrType;
	tExprArgs.m_eCollation = tCtx.m_eCollation;
	if ( pJoinIdx )
		tExprArgs.m_pJoinIdx = pJoinIdx;
	if ( pJoinIdxLeft )
		tExprArgs.m_pJoinIdxLeft = pJoinIdxLeft;
	pFilter = TryToCreateExpressionFilter ( pExpr, sAttrName, tSchema, tSettings, tFixedSettings, tExprArgs, sError );
}


static void TryToCreatePlainAttrFilter ( std::unique_ptr<ISphFilter>& pFilter, const CSphFilterSettings & tSettings, const CreateFilterContext_t & tCtx, bool bHaving, const CSphString & sAttrName, CommonFilterSettings_t & tFixedSettings, ESphAttr & eAttrType, CSphRefcountedPtr<ISphExpr> & pExpr, CSphString & sError, CSphString & sWarning )
{
	if ( pFilter )
		return;

	assert ( tCtx.m_pMatchSchema );
	const ISphSchema & tSchema = *tCtx.m_pMatchSchema;

	int iAttr = ( tSettings.m_eType!=SPH_FILTER_EXPRESSION ? tSchema.GetAttrIndex ( sAttrName.cstr() ) : -1 );
	bool bColumnar = iAttr>=0 && tSchema.GetAttr(iAttr).IsColumnar();

	if ( iAttr<0 || bColumnar )
		return;

	const CSphColumnInfo & tAttr =  tSchema.GetAttr(iAttr);
	if ( !bHaving && tAttr.m_eAggrFunc!=SPH_AGGR_NONE )
	{
		sError.SetSprintf ( "unsupported filter '%s' on aggregate column", sAttrName.cstr() );
		return;
	}

	if ( IsNotRealAttribute(tAttr) )
	{
		sError.SetSprintf ( "unsupported column '%s' (stored field, NOT attribute)", sAttrName.cstr ());
		return;
	}

	if ( tAttr.m_eAttrType==SPH_ATTR_JSON || tAttr.m_eAttrType==SPH_ATTR_JSON_FIELD )
	{
		pExpr = tAttr.m_pExpr;
		eAttrType = tAttr.m_eAttrType;
		if ( tAttr.m_eAttrType==SPH_ATTR_JSON && !pExpr && tSettings.m_eType!=SPH_FILTER_NULL )
		{
			ExprParseArgs_t tExprArgs;
			tExprArgs.m_pAttrType = &eAttrType;
			tExprArgs.m_eCollation = tCtx.m_eCollation;
			pExpr = sphExprParse ( sAttrName.cstr(), tSchema, sError, tExprArgs );
		}
		pFilter = CreateFilterExpr ( pExpr, tSettings, tFixedSettings, sError, tCtx.m_eCollation, tAttr.m_eAttrType );
	} else
		pFilter = CreateFilter ( tSettings, tFixedSettings.m_eType, tAttr.m_eAttrType, tAttr.m_tLocator, tCtx.m_eCollation, sError, sWarning );
}


bool FixupFilterSettings ( const CSphFilterSettings & tSettings, CommonFilterSettings_t & tFixedSettings, const CreateFilterContext_t & tCtx, const CSphString & sAttrName, CSphString & sError )
{
	assert ( tCtx.m_pMatchSchema );
	const ISphSchema & tSchema = *tCtx.m_pMatchSchema;

	int iAttr = ( tSettings.m_eType!=SPH_FILTER_EXPRESSION ? tSchema.GetAttrIndex ( sAttrName.cstr() ) : -1 );
	if ( iAttr<0 )
		return true;

	const CSphColumnInfo & tAttr = tSchema.GetAttr(iAttr);
	bool bIntFilter = tSettings.m_eType==SPH_FILTER_VALUES || tSettings.m_eType==SPH_FILTER_RANGE || tSettings.m_eType==SPH_FILTER_FLOATRANGE;
	if ( bIntFilter && ( tAttr.m_eAttrType==SPH_ATTR_STRING || tAttr.m_eAttrType==SPH_ATTR_STRINGPTR ) )
	{
		sError.SetSprintf ( "unsupported filter on a '%s' string column", tAttr.m_sName.cstr() );
		return false;
	}

	bool bStrFilter = tSettings.m_eType==SPH_FILTER_STRING || tSettings.m_eType==SPH_FILTER_STRING_LIST;
	if ( bStrFilter && ( tAttr.m_eAttrType!=SPH_ATTR_STRING && tAttr.m_eAttrType!=SPH_ATTR_STRINGPTR && tAttr.m_eAttrType!=SPH_ATTR_JSON && tAttr.m_eAttrType!=SPH_ATTR_JSON_FIELD && tAttr.m_eAttrType!=SPH_ATTR_JSON_FIELD_PTR ) )
	{
		sError.SetSprintf ( "unsupported filter type '%s' on attribute '%s'", FilterType2Str(tSettings.m_eType).cstr(), tAttr.m_sName.cstr() );
		return false;
	}

	FixupFilterSettings ( tSettings, tAttr.m_eAttrType, tFixedSettings );
	return true;
}

void FixupFilterSettings ( const CSphFilterSettings & tSettings, ESphAttr eAttrType, CommonFilterSettings_t & tFixedSettings )
{
	switch ( eAttrType )
	{
	case SPH_ATTR_INTEGER: 	// fixup negative values vs unsigned data
		if ( tSettings.m_eType==SPH_FILTER_RANGE )
		{
			if ( !tSettings.m_bOpenLeft && tFixedSettings.m_iMinValue < 0 )
			{
				tFixedSettings.m_bOpenLeft = true;
				tFixedSettings.m_bHasEqualMin = false;
				tFixedSettings.m_iMinValue = INT64_MIN;
			}

			if ( !tSettings.m_bOpenRight && tFixedSettings.m_iMaxValue < 0 )
			{
				tFixedSettings.m_bHasEqualMax = true;
				tFixedSettings.m_iMaxValue = 0;
			}
		}
		break;

	case SPH_ATTR_FLOAT:	// fixup "fltcol=intval" conditions
		if ( tSettings.m_eType==SPH_FILTER_VALUES && tSettings.GetNumValues()==1 )
		{
			tFixedSettings.m_eType = SPH_FILTER_FLOATRANGE;
			tFixedSettings.m_fMinValue = tFixedSettings.m_fMaxValue = (float)tSettings.GetValues()[0];
		}

		if ( tSettings.m_eType==SPH_FILTER_RANGE )
		{
			tFixedSettings.m_eType = SPH_FILTER_FLOATRANGE;
			tFixedSettings.m_fMinValue = (float)tSettings.m_iMinValue;
			tFixedSettings.m_fMaxValue = (float)tSettings.m_iMaxValue;
		}
		break;

	default:
		break;
	}
}


bool FilterCoversIndex ( const CSphFilterSettings & tFilter, const CreateFilterContext_t & tCtx, const DWORD * pMin, const DWORD * pMax )
{
	if ( tFilter.m_eType!=SPH_FILTER_RANGE || tFilter.m_bExclude || tFilter.m_eMvaFunc!=SPH_MVAFUNC_NONE
		|| tCtx.m_iTotalDocs<=0 || !tCtx.m_pIndexSchema || !tCtx.m_pMatchSchema )
		return false;

	const auto * pAttr = tCtx.m_pIndexSchema->GetAttr ( tFilter.m_sAttrName.cstr() );
	const auto * pMatch = tCtx.m_pMatchSchema->GetAttr ( tFilter.m_sAttrName.cstr() );
	if ( !pAttr || !pMatch || pAttr->m_eAttrType!=pMatch->m_eAttrType || pAttr->m_pExpr || pMatch->IsJoined() || pMatch->m_eAggrFunc!=SPH_AGGR_NONE )
		return false;

	switch ( pAttr->m_eAttrType )
	{
	case SPH_ATTR_INTEGER:
	case SPH_ATTR_TIMESTAMP:
	case SPH_ATTR_BOOL:
	case SPH_ATTR_BIGINT:
	case SPH_ATTR_TOKENCOUNT:
		break;

	default:
		return false;
	}

	if ( pAttr->IsColumnar() )
	{
		if ( pMatch->m_pExpr )
		{
			if ( !pMatch->IsColumnarExpr() )
				return false;

			CSphString sColumn;
			pMatch->m_pExpr->Command ( SPH_EXPR_GET_COLUMNAR_COL, &sColumn );
			if ( sColumn!=pAttr->m_sName )
				return false;
		} else if ( !pMatch->IsColumnar() )
			return false;
	} else if ( pMatch->m_pExpr || pMatch->IsColumnar() || pAttr->m_tLocator.m_bDynamic || !(pAttr->m_tLocator==pMatch->m_tLocator) )
		return false;

	CSphFilterSettings tFixed = tFilter;
	FixupFilterSettings ( tFilter, pAttr->m_eAttrType, tFixed );
	if ( !pAttr->IsColumnar() && pMin && pMax )
	{
		SphAttr_t tMin = sphGetRowAttr ( pMin, pAttr->m_tLocator );
		SphAttr_t tMax = sphGetRowAttr ( pMax, pAttr->m_tLocator );
		if ( tMin<=tMax && EvalRange ( tMin, tFixed ) && EvalRange ( tMax, tFixed ) )
			return true;
	}

	common::Filter_t tColumnarFilter;
	CSphString sWarning;
	if ( !ToColumnarFilter ( tColumnarFilter, tFixed, tCtx.m_eCollation, *tCtx.m_pIndexSchema, sWarning ) )
		return false;

	if ( pAttr->IsColumnar() && tCtx.m_pColumnar && tCtx.m_pColumnar->IsFilterDegenerate(tColumnarFilter) )
		return true;

	// Only pay for an exact SI count when the histogram predicts full coverage.
	// The estimate is a cost gate, never the proof. SI counts include killed rows.
	const auto * pHistogram = tCtx.m_pHistograms ? tCtx.m_pHistograms->Get(tFilter.m_sAttrName) : nullptr;
	HistogramRset_t tEstimate;
	if ( !tCtx.m_pSI || !tCtx.m_pSI->IsEnabled(tFilter.m_sAttrName) || !pHistogram || pHistogram->IsOutdated()
		|| !pHistogram->EstimateRsetSize ( tFixed, tEstimate ) || tEstimate.m_iTotal<tCtx.m_iTotalDocs )
		return false;

	uint32_t uCount = 0;
	CSphString sError;
	return tCtx.m_pSI->CalcCount ( uCount, tColumnarFilter, tCtx.m_iTotalDocs, sError ) && uCount==tCtx.m_iTotalDocs;
}


static bool CanAddGeodist ( const CSphColumnInfo & tAttr, const CreateFilterContext_t & tCtx )
{
	if ( !tCtx.m_pIndexSchema )
		return false;

	const CSphColumnInfo * pAttr = tCtx.m_pIndexSchema->GetAttr ( tAttr.m_sName.cstr() );
	if ( !pAttr )
		return false;

	return pAttr->IsColumnar() || ( tCtx.m_pSI && tCtx.m_pSI->IsEnabled ( pAttr->m_sName ) );
}


static void TryToAddGeodistFilters ( const CreateFilterContext_t & tCtx, const CSphFilterSettings & tFilter, CSphVector<CSphFilterSettings> & dModified )
{
	assert ( tCtx.m_pMatchSchema );
	const CSphColumnInfo * pFilterColumn = tCtx.m_pMatchSchema->GetAttr ( tFilter.m_sAttrName.cstr() );
	if ( !pFilterColumn || !pFilterColumn->m_pExpr.Ptr() )
		return;

	if ( tFilter.m_bOpenRight )
		return;

	std::pair<GeoDistSettings_t *, bool> tSettingsPair { nullptr, false };
	pFilterColumn->m_pExpr->Command ( SPH_EXPR_GET_GEODIST_SETTINGS, &tSettingsPair );
	if ( !tSettingsPair.second )
		return;

	assert ( tSettingsPair.first );
	const GeoDistSettings_t & tSettings = *tSettingsPair.first;
	// could be JSON field or expression these should be handled different
	if ( tSettings.m_sAttrLat.IsEmpty() || tSettings.m_sAttrLon.IsEmpty() )
		return;

	const CSphColumnInfo * pLat = tCtx.m_pMatchSchema->GetAttr ( tSettings.m_sAttrLat.cstr() );
	const CSphColumnInfo * pLon = tCtx.m_pMatchSchema->GetAttr ( tSettings.m_sAttrLon.cstr() );
	assert ( pLat && pLon );
	if ( pLat->m_eAttrType!=SPH_ATTR_FLOAT || pLon->m_eAttrType!=SPH_ATTR_FLOAT )
		return;

	CSphFilterSettings tFilterLat;
	tFilterLat.m_eType = SPH_FILTER_FLOATRANGE;
	tFilterLat.m_sAttrName = pLat->m_sName;
	tFilterLat.m_bHasEqualMin = tFilter.m_bHasEqualMax;
	tFilterLat.m_bHasEqualMax = tFilter.m_bHasEqualMax;
	tFilterLat.m_bOptional = true;

	CSphFilterSettings tFilterLon;
	tFilterLon.m_eType = SPH_FILTER_FLOATRANGE;
	tFilterLon.m_sAttrName = pLon->m_sName;
	tFilterLon.m_bHasEqualMin = tFilter.m_bHasEqualMax;
	tFilterLon.m_bHasEqualMax = tFilter.m_bHasEqualMax;
	tFilterLon.m_bOptional = true;

	float fDist = tFilter.m_fMaxValue / tSettings.m_fScale;

	if ( !GeodistGetSphereBBox ( tSettings.m_pFunc, tSettings.m_fAnchorLat, tSettings.m_fAnchorLon, fDist, tFilterLat.m_fMinValue, tFilterLat.m_fMaxValue, tFilterLon.m_fMinValue, tFilterLon.m_fMaxValue ) )
		return;

	if ( CanAddGeodist ( *pLat, tCtx ) )
		dModified.Add ( tFilterLat );

	if ( CanAddGeodist ( *pLon, tCtx ) )
		dModified.Add ( tFilterLon );
}


static void TryToAddPoly2dFilters ( const CreateFilterContext_t & tCtx, const CSphFilterSettings & tFilter, CSphVector<CSphFilterSettings> & dModified )
{
	assert ( tCtx.m_pMatchSchema );
	const CSphColumnInfo * pFilterColumn = tCtx.m_pMatchSchema->GetAttr ( tFilter.m_sAttrName.cstr() );
	if ( !pFilterColumn || !pFilterColumn->m_pExpr.Ptr() )
		return;

	bool bExclude = false;
	if ( !CanAliasedExprSetupAsFilter ( tFilter, bExclude ) )
		return;

	if ( bExclude )
		return;

	std::pair<Poly2dBBox_t *, bool> tSettingsPair { nullptr, false };
	pFilterColumn->m_pExpr->Command ( SPH_EXPR_GET_POLY2D_BBOX, &tSettingsPair );
	if ( !tSettingsPair.second )
		return;

	assert ( tSettingsPair.first );
	const Poly2dBBox_t & tBBox = *tSettingsPair.first;

	const CSphColumnInfo * pLat = tCtx.m_pMatchSchema->GetAttr ( tBBox.m_sAttrLat.cstr() );
	if ( pLat && ( pLat->m_eAttrType==SPH_ATTR_FLOAT || pLat->m_eAttrType==SPH_ATTR_INTEGER || pLat->m_eAttrType==SPH_ATTR_BIGINT ) )
	{
		bool bFloat = pLat->m_eAttrType==SPH_ATTR_FLOAT;

		CSphFilterSettings tFilterLat;
		tFilterLat.m_eType = bFloat ? SPH_FILTER_FLOATRANGE : SPH_FILTER_RANGE;
		tFilterLat.m_sAttrName = pLat->m_sName;
		tFilterLat.m_bHasEqualMin = true;
		tFilterLat.m_bHasEqualMax = true;
		tFilterLat.m_bOptional = true;
		if ( bFloat )
		{
			tFilterLat.m_fMinValue = tBBox.m_fMinX;
			tFilterLat.m_fMaxValue = tBBox.m_fMaxX;
		}
		else
		{
			tFilterLat.m_iMinValue = (SphAttr_t)tBBox.m_fMinX;
			tFilterLat.m_iMaxValue = (SphAttr_t)tBBox.m_fMaxX;
		}

		if ( CanAddGeodist ( *pLat, tCtx ) )
			dModified.Add ( tFilterLat );
	}

	const CSphColumnInfo * pLon = tCtx.m_pMatchSchema->GetAttr ( tBBox.m_sAttrLon.cstr() );
	if ( pLon && ( pLon->m_eAttrType==SPH_ATTR_FLOAT || pLon->m_eAttrType==SPH_ATTR_INTEGER || pLon->m_eAttrType==SPH_ATTR_BIGINT ) )
	{
		bool bFloat = pLon->m_eAttrType==SPH_ATTR_FLOAT;

		CSphFilterSettings tFilterLon;
		tFilterLon.m_eType = bFloat ? SPH_FILTER_FLOATRANGE : SPH_FILTER_RANGE;
		tFilterLon.m_sAttrName = pLon->m_sName;
		tFilterLon.m_bHasEqualMin = true;
		tFilterLon.m_bHasEqualMax = true;
		tFilterLon.m_bOptional = true;
		if ( bFloat )
		{
			tFilterLon.m_fMinValue = tBBox.m_fMinY;
			tFilterLon.m_fMaxValue = tBBox.m_fMaxY;
		}
		else
		{
			tFilterLon.m_iMinValue = (SphAttr_t)tBBox.m_fMinY;
			tFilterLon.m_iMaxValue = (SphAttr_t)tBBox.m_fMaxY;
		}

		if ( CanAddGeodist ( *pLon, tCtx ) )
			dModified.Add ( tFilterLon );
	}
}


bool CanAddKNNDistFilter ( const ISphSchema & tSchema )
{
	const CSphColumnInfo * pAttr = tSchema.GetAttr ( GetKnnDistAttrName() );

	// no expression means the hybrid-search placeholder column
	return pAttr && pAttr->m_pExpr;
}


bool HasKNNDistFilter ( const CSphQuery & tQuery )
{
	return tQuery.m_dFilters.any_of ( [] ( auto & tFilter ) { return IsKnnDist ( tFilter.m_sAttrName ); } )
		|| tQuery.m_dFilters.any_of ( [&tQuery] ( auto & tFilter ) { return tQuery.m_dItems.any_of ( [&tFilter] ( const CSphQueryItem & tItem ) { return tItem.m_sAlias==tFilter.m_sAttrName && IsKnnDist ( tItem.m_sExpr ); } ); } );
}


static void RemoveJoinFilters ( const CreateFilterContext_t & tCtx, CSphVector<CSphFilterSettings> & dModified, CSphVector<FilterTreeItem_t> & dModifiedTree )
{
	if ( tCtx.m_sJoinIdx.IsEmpty() )
		return;

	if ( NeedPostJoinFilterEvaluation ( dModified, tCtx.m_sJoinIdx, tCtx.m_pFilterTree && tCtx.m_pFilterTree->GetLength(), tCtx.m_eJoinType, *tCtx.m_pMatchSchema ) )
	{
		// mixed joined and non-joined filters; they will be handled in join sorter
		// remove all filters from the query (keep the @rowid/pseudo_sharding filter)
		bool bHaveRowIdFilter = false;
		CSphFilterSettings tRowIdFilter;
		for ( auto & i : dModified )
			if ( i.m_sAttrName=="@rowid" )
			{
				bHaveRowIdFilter = true;
				tRowIdFilter = i;
			}

		dModified.Resize(0);
		dModifiedTree.Resize(0);

		if ( bHaveRowIdFilter )
			dModified.Add(tRowIdFilter);

		return;
	}

	CSphString sPrefix;
	sPrefix.SetSprintf ( "%s.", tCtx.m_sJoinIdx.cstr() );
	for ( int i = dModified.GetLength()-1; i>=0; i-- )
	{
		const CSphColumnInfo * pAttr = tCtx.m_pMatchSchema->GetAttr ( dModified[i].m_sAttrName.cstr() );
		bool bRemove = pAttr ? pAttr->IsJoined() : ( dModified[i].m_sAttrName.Begins ( sPrefix.cstr() ) || ClassifyJoinExpressionFilter ( dModified[i], *tCtx.m_pMatchSchema, tCtx.m_sJoinIdx )==JoinExpressionFilter_e::RIGHT );
		if ( bRemove )
			dModified.Remove(i);		
	}
}


static void RecordJsonSIStage ( CSphVector<JsonSIFilterTransform_t::StageRestore_t> & dStages, const CSphColumnInfo & tAttr )
{
	if ( dStages.any_of ( [&tAttr] ( const auto & tStage ) { return tStage.m_sAttr==tAttr.m_sName; } ) )
		return;

	auto & tStage = dStages.Add();
	tStage.m_sAttr = tAttr.m_sName;
	tStage.m_eStage = tAttr.m_eStage;
}


static void RecordJsonSITransform ( CSphVector<JsonSIFilterTransform_t> * pJsonSITransforms, int iFilter, const CSphFilterSettings & tOriginal, const CSphVector<JsonSIFilterTransform_t::StageRestore_t> * pStages=nullptr )
{
	if ( !pJsonSITransforms )
		return;

	JsonSIFilterTransform_t & tTransform = pJsonSITransforms->Add();
	tTransform.m_iFilter = iFilter;
	tTransform.m_tOriginal = tOriginal;
	if ( pStages )
		tTransform.m_dStages = *pStages;
}


static void TransformForJsonSI ( const CreateFilterContext_t & tCtx, CSphVector<CSphFilterSettings> & dFilters, std::unique_ptr<ISphSchema> & pModifiedMatchSchema, const CSphVector<CSphQueryItem> & dItems, CSphVector<JsonSIFilterTransform_t> * pJsonSITransforms )
{
	if ( !tCtx.m_pSI )
		return;

	// check if we need to modify the schema
	bool bNeedToCloneSchema = false;
	for ( auto i : dFilters )
	{
		const CSphColumnInfo * pAttr = tCtx.m_pMatchSchema->GetAttr ( i.m_sAttrName.cstr() );
		if ( pAttr && pAttr->m_pExpr && pAttr->m_pExpr->SetupAsFilter ( i, *tCtx.m_pMatchSchema, *tCtx.m_pSI ) )
		{
			// we transformed an attribute from an expression filter into a plain filter
			// we may no longer need to calculate that expression at PREFILTER stage
			StrVec_t dAttrNames;
			dAttrNames.Add ( pAttr->m_sName );
			FetchAttrDependencies ( dAttrNames, *tCtx.m_pMatchSchema );
			for ( const auto & sAttr : dAttrNames )
			{
				const CSphColumnInfo * pDependentAttr = tCtx.m_pMatchSchema->GetAttr ( sAttr.cstr() );
				assert(pDependentAttr);
				if ( pDependentAttr->m_eStage!=SPH_EVAL_STATIC && pDependentAttr->m_eStage < SPH_EVAL_FINAL )
				{
					bNeedToCloneSchema = true;
					break;
				}
			}
		}
	}

	if ( bNeedToCloneSchema )
		pModifiedMatchSchema = std::unique_ptr<ISphSchema> ( tCtx.m_pMatchSchema->CloneMe() );

	const ISphSchema & tMatchSchema = pModifiedMatchSchema ? *pModifiedMatchSchema : *tCtx.m_pMatchSchema;

	ARRAY_FOREACH ( iFilter, dFilters )
	{
		CSphFilterSettings & tFilter = dFilters[iFilter];
		const CSphColumnInfo * pAttr = tMatchSchema.GetAttr ( tFilter.m_sAttrName.cstr() );
		if ( bNeedToCloneSchema && pAttr && pAttr->m_pExpr )
		{
			CSphFilterSettings tOriginal = tFilter;
			if ( pAttr->m_pExpr->SetupAsFilter ( tFilter, tMatchSchema, *tCtx.m_pSI ) )
			{
				// we transformed an attribute from an expression filter into a plain filter
				// we may no longer need to calculate that expression at PREFILTER stage
				CSphVector<JsonSIFilterTransform_t::StageRestore_t> dStages;
				StrVec_t dAttrNames;
				dAttrNames.Add ( pAttr->m_sName );
				FetchAttrDependencies ( dAttrNames, tMatchSchema );
				for ( const auto & sAttr : dAttrNames )
				{
					const CSphColumnInfo * pDependentAttr = tMatchSchema.GetAttr ( sAttr.cstr() );
					assert(pDependentAttr);
					if ( pDependentAttr->m_eStage!=SPH_EVAL_STATIC )
					{
						ESphEvalStage eNewStage = Max ( pDependentAttr->m_eStage, SPH_EVAL_FINAL );
						if ( eNewStage!=pDependentAttr->m_eStage )
							RecordJsonSIStage ( dStages, *pDependentAttr );

						(const_cast<CSphColumnInfo *>(pDependentAttr))->m_eStage = eNewStage;
					}
				}

				RecordJsonSITransform ( pJsonSITransforms, iFilter, tOriginal, &dStages );
				continue;
			}
		}

		// an excluding filter on a json key keeps only the documents that have the key, while the secondary
		// index excludes from all rows and would also return documents without it: leave it to the full scan
		if ( ( !pAttr || pAttr->m_tLocator.m_bDynamic ) && tFilter.m_bExclude && tFilter.m_eType!=SPH_FILTER_NULL )
			continue;

		if ( !pAttr || pAttr->m_tLocator.m_bDynamic )
		{
			CSphString sTransformed = UnifyJsonFieldName ( tFilter.m_sAttrName );
			for ( const auto & tItem : dItems )
			{
				if ( tItem.m_sAlias==tFilter.m_sAttrName && tItem.m_eAggrFunc==SPH_AGGR_NONE )
				{
					sTransformed = tItem.m_sExpr;
					if ( sphJsonNameSplit ( sTransformed.cstr() ) )
						sTransformed = UnifyJsonFieldName ( sTransformed );
					break;
				}
			}

			if ( tCtx.m_pSI->IsEnabled(sTransformed) )
			{
				CSphFilterSettings tOriginal = tFilter;
				tFilter.m_sAttrName = sTransformed;
				RecordJsonSITransform ( pJsonSITransforms, iFilter, tOriginal );
			}
		}
	}
}


static bool IsUuidDocidName ( const CSphString & sAttrName )
{
	return !sAttrName.IsEmpty() && strcmp ( sAttrName.cstr(), sphGetDocidName() )==0;
}


static bool FixupUuidDocidFilter ( CSphFilterSettings & tFilter, const CreateFilterContext_t & tCtx, CSphString & sError )
{
	assert ( tCtx.m_pIndexSchema );
	assert ( tCtx.m_pMatchSchema );
	const CSphColumnInfo * pDocid = tCtx.m_pIndexSchema->GetAttr ( sphGetDocidName() );
	if ( !pDocid || !pDocid->IsUuidLinkedDocid() )
		return true;

#ifndef NDEBUG
	const CSphColumnInfo * pUuidDocid = tCtx.m_pMatchSchema->GetAttr ( sphGetUuidDocidName() );
	assert ( pUuidDocid && ( pUuidDocid->m_eAttrType==SPH_ATTR_STRING || pUuidDocid->m_eAttrType==SPH_ATTR_STRINGPTR ) );
#endif

	if ( tFilter.m_sAttrName==sphGetUuidDocidName() )
	{
		sError.SetSprintf ( "attribute '%s' is internal", sphGetUuidDocidName() );
		return false;
	}

	if ( !IsUuidDocidName ( tFilter.m_sAttrName ) )
		return true;

	if ( tFilter.m_eType==SPH_FILTER_RANGE || tFilter.m_eType==SPH_FILTER_FLOATRANGE )
	{
		sError = "uuid id range filters are not supported";
		return false;
	}

	if ( tFilter.m_eType!=SPH_FILTER_STRING && tFilter.m_eType!=SPH_FILTER_STRING_LIST )
	{
		sError = "uuid id filter must be a string";
		return false;
	}

	if ( tFilter.m_eStrCmpDir!=EStrCmpDir::EQ )
	{
		sError = "uuid id range filters are not supported";
		return false;
	}

	for ( auto & sUuid : tFilter.m_dStrings )
	{
		if ( !sphPrepareUuidDocid ( sUuid.cstr(), sUuid, sError ) )
			return false;
	}

	tFilter.m_sAttrName = sphGetUuidDocidName();
	return true;
}


Str_t GetLikeColumn ( const CSphString & sFilterName )
{
	if ( !sFilterName.Begins ( LIKE_FILTER_PREFIX ) )
		return { nullptr, 0 };

	const char * szColumn = sFilterName.cstr() + strlen ( LIKE_FILTER_PREFIX );
	for ( const char * szStart : { LIKE_PATTERN_START, LIKE_PATTERN_START_CI } )
	{
		CSphString sPattern;
		sPattern.SetSprintf ( ",'%s", szStart );
		if ( const char * szPattern = strstr ( szColumn, sPattern.cstr() ) )
			return { szColumn, int ( szPattern - szColumn ) };
	}

	return { nullptr, 0 };
}


Str_t GetFilterColumn ( const CSphString & sFilterName )
{
	const Str_t tLikeColumn = GetLikeColumn ( sFilterName );
	if ( tLikeColumn.first || !sFilterName.Begins ( LIKE_FILTER_PREFIX ) )
		return tLikeColumn.first ? tLikeColumn : FromStr ( sFilterName );

	const char * szColumn = sFilterName.cstr() + strlen ( LIKE_FILTER_PREFIX );
	return { szColumn, (int)strcspn ( szColumn, "," ) };
}


void CutFilterColumn ( CSphString & sFilterName, int iLength )
{
	const Str_t tColumn = GetFilterColumn ( sFilterName );
	assert ( iLength<=tColumn.second );

	StringBuilder_c sName;
	sName.AppendRawChunk ( { sFilterName.cstr(), int ( tColumn.first - sFilterName.cstr() ) } );
	sName << tColumn.first + iLength;
	sName.MoveTo ( sFilterName );
}


bool ParseFilterNumber ( const char * szValue, FilterNumber_t & tNumber )
{
	// only decimal notation, so that strtod does not take 'nan', 'inf' or hex
	if ( !szValue || !*szValue || szValue[strspn ( szValue, "+-.0123456789eE" )] )
		return false;

	tNumber.m_bNegative = *szValue=='-';
	char * pEnd = nullptr;
	errno = 0;
	tNumber.m_iValue = *szValue=='-' ? strtoll ( szValue, &pEnd, 10 ) : (int64_t)strtoull ( szValue, &pEnd, 10 );
	tNumber.m_bInteger = pEnd!=szValue && !*pEnd;
	if ( tNumber.m_bInteger )
	{
		tNumber.m_fValue = (float)tNumber.m_iValue;
		return errno==0;
	}

	errno = 0;
	tNumber.m_fValue = strtof ( szValue, &pEnd );
	return pEnd!=szValue && !*pEnd && errno==0;
}


// whether comparing the column with the number is meaningful: a value which the column can not hold
// would be truncated or wrapped and match something else
static bool FitsNumericAttr ( const FilterNumber_t & tNumber, const CSphColumnInfo & tAttr, bool bEquality )
{
	// an unsigned value above INT64_MAX is stored as a negative one
	bool bAboveSigned = !tNumber.m_bNegative && tNumber.m_iValue<0;
	uint64_t uMax = UINT_MAX;

	switch ( tAttr.m_eAttrType )
	{
	case SPH_ATTR_FLOAT:
	case SPH_ATTR_DOUBLE:
		return !bAboveSigned;

	case SPH_ATTR_BIGINT:
		// document ids are unsigned, but ranges over them are compared as signed
		if ( tAttr.m_sName==sphGetDocidName() )
			return tNumber.m_bInteger && !tNumber.m_bNegative && ( bEquality || !bAboveSigned );
		return tNumber.m_bInteger && !bAboveSigned;

	case SPH_ATTR_UINT64:
		return tNumber.m_bInteger && !tNumber.m_bNegative && ( bEquality || !bAboveSigned );

	case SPH_ATTR_INTEGER:
		if ( tAttr.m_tLocator.m_iBitCount>0 && tAttr.m_tLocator.m_iBitCount<32 )
			uMax = ( 1ULL << tAttr.m_tLocator.m_iBitCount ) - 1;
		break;

	case SPH_ATTR_BOOL:
		uMax = 1;
		break;

	case SPH_ATTR_TIMESTAMP:
	case SPH_ATTR_TOKENCOUNT:
		break;

	default:
		return false;
	}

	return tNumber.m_bInteger && !tNumber.m_bNegative && (uint64_t)tNumber.m_iValue<=uMax;
}


// col='1', col IN ('1','2'), col>'1.5' on a numeric attribute; returns false if the filter is not of this kind,
// or if a value is not a number which the column can hold, so that the usual type check reports it
static bool MakeNumericFilter ( const CSphFilterSettings & tFilter, const ISphSchema & tSchema, const CSphString & sAttrName, CSphFilterSettings & tNumeric )
{
	if ( !tFilter.m_bNumberStrings || ( tFilter.m_eType!=SPH_FILTER_STRING && tFilter.m_eType!=SPH_FILTER_STRING_LIST ) )
		return false;

	int iAttr = tSchema.GetAttrIndex ( sAttrName.cstr() );
	if ( iAttr<0 || tFilter.m_eMvaFunc!=SPH_MVAFUNC_NONE )
		return false;

	bool bEquality = tFilter.m_eStrCmpDir==EStrCmpDir::EQ;
	CSphVector<FilterNumber_t> dNumbers;
	for ( const CSphString & sValue : tFilter.m_dStrings )
	{
		FilterNumber_t & tNumber = dNumbers.Add();
		if ( !ParseFilterNumber ( sValue.cstr(), tNumber ) || !FitsNumericAttr ( tNumber, tSchema.GetAttr(iAttr), bEquality ) )
			return false;
	}

	bool bAllIntegers = dNumbers.all_of ( [] ( const FilterNumber_t & tNumber ) { return tNumber.m_bInteger; } );
	bool bList = tFilter.m_eType==SPH_FILTER_STRING_LIST;
	if ( bList && !bAllIntegers )
		return false;

	tNumeric = tFilter;
	tNumeric.m_dStrings.Reset();
	tNumeric.m_eStrCmpDir = EStrCmpDir::EQ;

	if ( bAllIntegers && bEquality )
	{
		tNumeric.m_eType = SPH_FILTER_VALUES;
		for ( const auto & tNumber : dNumbers )
			tNumeric.m_dValues.Add ( tNumber.m_iValue );
		tNumeric.m_dValues.Uniq();
		return true;
	}

	const FilterNumber_t & tNumber = dNumbers[0];
	bool bGreater = tFilter.m_eStrCmpDir==EStrCmpDir::GT;
	bool bLesser = tFilter.m_eStrCmpDir==EStrCmpDir::LT;
	// '>=' and '<=' arrive as excluded '<' and '>', so the bound itself is never included here
	bool bHasEqual = !bGreater && !bLesser;

	if ( bAllIntegers )
	{
		tNumeric.m_eType = SPH_FILTER_RANGE;
		tNumeric.m_iMinValue = bLesser ? LLONG_MIN : tNumber.m_iValue;
		tNumeric.m_iMaxValue = bGreater ? LLONG_MAX : tNumber.m_iValue;
	} else
	{
		tNumeric.m_eType = SPH_FILTER_FLOATRANGE;
		tNumeric.m_fMinValue = bLesser ? -FLT_MAX : tNumber.m_fValue;
		tNumeric.m_fMaxValue = bGreater ? FLT_MAX : tNumber.m_fValue;
	}
	tNumeric.m_bOpenLeft = bLesser;
	tNumeric.m_bOpenRight = bGreater;
	tNumeric.m_bHasEqualMin = bHasEqual;
	tNumeric.m_bHasEqualMax = bHasEqual;
	return true;
}


bool TransformFilters ( const CreateFilterContext_t & tCtx, CSphVector<CSphFilterSettings> & dModified, CSphVector<FilterTreeItem_t> & dModifiedTree, std::unique_ptr<ISphSchema> & pModifiedMatchSchema, const CSphVector<CSphQueryItem> & dItems, CSphString & sError, CSphVector<JsonSIFilterTransform_t> * pJsonSITransforms )
{
	assert(tCtx.m_pFilters);
	assert(tCtx.m_pMatchSchema);
	const VecTraits_T<CSphFilterSettings> & dFilters = *tCtx.m_pFilters;
	if ( pJsonSITransforms )
		pJsonSITransforms->Resize(0);

	dModified.Resize ( dFilters.GetLength() );

	ARRAY_FOREACH ( i, dFilters )
	{
		dModified[i] = dFilters[i];
		if ( !FixupUuidDocidFilter ( dModified[i], tCtx, sError ) )
			return false;

		CSphFilterSettings tNumeric;
		if ( MakeNumericFilter ( dModified[i], *tCtx.m_pMatchSchema, dModified[i].m_sAttrName, tNumeric ) )
			dModified[i] = tNumeric;

		if ( !FixupFilterSettings ( dModified[i], dModified[i], tCtx, dModified[i].m_sAttrName, sError ) )
			return false;
	}

	if ( tCtx.m_pFilterTree )
	{
		dModifiedTree.Resize ( tCtx.m_pFilterTree->GetLength() );
		ARRAY_FOREACH ( i, (*tCtx.m_pFilterTree) )
			dModifiedTree[i] = (*tCtx.m_pFilterTree)[i];
	}

	RemoveJoinFilters ( tCtx, dModified, dModifiedTree );
	TransformForJsonSI ( tCtx, dModified, pModifiedMatchSchema, dItems, pJsonSITransforms );

	// FIXME: no further transformations if we have a filter tree
	if ( tCtx.m_pFilterTree && tCtx.m_pFilterTree->GetLength() )
		return true;

	int iNumModified = dModified.GetLength();
	for ( int i = 0; i < iNumModified; i++ )
	{
		TryToAddGeodistFilters ( tCtx, dModified[i], dModified );
		TryToAddPoly2dFilters ( tCtx, dModified[i], dModified );
	}

	return true;
}


static bool ValuesAreSame ( const CSphVector<SphAttr_t> & dLeft, const CSphVector<SphAttr_t> & dRight )
{
	if ( dLeft.GetLength()!=dRight.GetLength() )
		return false;

	return !memcmp ( dLeft.Begin(), dRight.Begin(), dLeft.GetLengthBytes() );
}


using namespace boost::icl;

template <typename T, typename RET>
RET ConstructInterval ( const CSphFilterSettings & tFilter )
{
	assert ( !tFilter.m_bExclude );
	
	int64_t iMin = tFilter.m_iMinValue;
	int64_t iMax = tFilter.m_iMaxValue;
	bool bHasEqualMin = tFilter.m_bHasEqualMin;
	bool bHasEqualMax = tFilter.m_bHasEqualMax;
	float fMin = tFilter.m_fMinValue;
	float fMax = tFilter.m_fMaxValue;
	if ( std::is_floating_point<T>::value && tFilter.m_eType==SPH_FILTER_RANGE )
	{
		fMin = (float)iMin;
		fMax = (float)iMax;
	}

	if ( tFilter.m_bOpenLeft )
	{
		iMin = INT64_MIN;
		fMin = -FLT_MAX;
		bHasEqualMin = true;
	}

	if ( tFilter.m_bOpenRight )
	{
		iMax = INT64_MAX;
		fMax = FLT_MAX;
		bHasEqualMax = true;
	}

	if ( std::is_floating_point<T>::value )
	{
		if ( bHasEqualMin && bHasEqualMax )	return interval<T>::closed ( fMin, fMax );
		if ( bHasEqualMin )					return interval<T>::right_open ( fMin, fMax );
		if ( bHasEqualMax )					return interval<T>::left_open ( fMin, fMax );

		return interval<T>::open ( fMin, fMax );
	} else
	{
		if ( bHasEqualMin && bHasEqualMax )	return interval<T>::closed ( iMin, iMax );
		if ( bHasEqualMin )					return interval<T>::right_open ( iMin, iMax );
		if ( bHasEqualMax )					return interval<T>::left_open ( iMin, iMax );

		return interval<T>::open ( iMin, iMax );
	}
}

static void DeconstructInterval ( CSphFilterSettings & tFilter, const interval<int64_t>::type & tInterval )
{
	tFilter.m_iMinValue = tInterval.lower();
	tFilter.m_iMaxValue = tInterval.upper();
	tFilter.m_bHasEqualMin = tInterval.bounds() == interval_bounds::closed() || tInterval.bounds() == interval_bounds::right_open();
	tFilter.m_bHasEqualMax = tInterval.bounds() == interval_bounds::closed() || tInterval.bounds() == interval_bounds::left_open();
	tFilter.m_bOpenLeft = tInterval.lower()==INT64_MIN && tFilter.m_bHasEqualMin;
	tFilter.m_bOpenRight = tInterval.upper()==INT64_MAX && tFilter.m_bHasEqualMax;
}

static void DeconstructInterval ( CSphFilterSettings & tFilter, const interval<float>::type & tInterval )
{
	tFilter.m_fMinValue = tInterval.lower();
	tFilter.m_fMaxValue = tInterval.upper();
	tFilter.m_bHasEqualMin = tInterval.bounds() == interval_bounds::closed() || tInterval.bounds() == interval_bounds::right_open();
	tFilter.m_bHasEqualMax = tInterval.bounds() == interval_bounds::closed() || tInterval.bounds() == interval_bounds::left_open();
	tFilter.m_bOpenLeft = tInterval.lower()==-FLT_MAX && tFilter.m_bHasEqualMin;
	tFilter.m_bOpenRight = tInterval.upper()==FLT_MAX && tFilter.m_bHasEqualMax;
}

template <typename T>
bool CalcRangeMerge ( CSphFilterSettings & tLeft, const CSphFilterSettings & tRight )
{
	auto tInterval1 = ConstructInterval<T, typename interval<T>::type> ( tLeft );
	auto tInterval2 = ConstructInterval<T, typename interval<T>::type> ( tRight );

	auto tResult = tInterval1 & tInterval2;
	if ( boost::icl::is_empty(tResult) )
		return false;

	DeconstructInterval ( tLeft, tResult );

	if ( std::is_floating_point<T>::value && tLeft.m_eType!=tRight.m_eType )
		tLeft.m_eType = SPH_FILTER_FLOATRANGE;

	return true;
}

static bool CheckRangeMerge ( CSphFilterSettings & tLeft, const CSphFilterSettings & tRight )
{
	if ( tLeft.m_eType==SPH_FILTER_FLOATRANGE || tRight.m_eType==SPH_FILTER_FLOATRANGE )
		return CalcRangeMerge<float> ( tLeft, tRight );
	else
		return CalcRangeMerge<int64_t> ( tLeft, tRight );
}

static bool AllInRange ( const CSphVector<int64_t> & dValues, const CSphFilterSettings & tFilter )
{
	int iIndex = 0;
	iIndex += 2*( tFilter.m_bHasEqualMin ? 1 : 0 ) + ( tFilter.m_bHasEqualMax ? 1 : 0 );

	switch ( iIndex )
	{
	case 0:	return MvaEval_RangeAll<int64_t,false,false> ( dValues.Begin(), dValues.GetLength(), tFilter.m_iMinValue, tFilter.m_iMaxValue );
	case 1:	return MvaEval_RangeAll<int64_t,false,true>  ( dValues.Begin(), dValues.GetLength(), tFilter.m_iMinValue, tFilter.m_iMaxValue );
	case 2:	return MvaEval_RangeAll<int64_t,true,false>  ( dValues.Begin(), dValues.GetLength(), tFilter.m_iMinValue, tFilter.m_iMaxValue );
	case 3:	return MvaEval_RangeAll<int64_t,true,true>   ( dValues.Begin(), dValues.GetLength(), tFilter.m_iMinValue, tFilter.m_iMaxValue );
	default:
		assert(0);
		return false;
	}
}


static bool AllOutsideRange ( const CSphVector<int64_t> & dValues, const CSphFilterSettings & tFilter )
{
	int iIndex = 0;
	iIndex += 2*( tFilter.m_bHasEqualMin ? 1 : 0 ) + ( tFilter.m_bHasEqualMax ? 1 : 0 );

	switch ( iIndex )
	{
	case 0:	return !MvaEval_RangeAny<int64_t,false,false> ( dValues.Begin(), dValues.GetLength(), tFilter.m_iMinValue, tFilter.m_iMaxValue );
	case 1:	return !MvaEval_RangeAny<int64_t,false,true>  ( dValues.Begin(), dValues.GetLength(), tFilter.m_iMinValue, tFilter.m_iMaxValue );
	case 2:	return !MvaEval_RangeAny<int64_t,true,false>  ( dValues.Begin(), dValues.GetLength(), tFilter.m_iMinValue, tFilter.m_iMaxValue );
	case 3:	return !MvaEval_RangeAny<int64_t,true,true>   ( dValues.Begin(), dValues.GetLength(), tFilter.m_iMinValue, tFilter.m_iMaxValue );
	default:
		assert(0);
		return false;
	}
}

static bool IsRangeFilter ( const CSphFilterSettings & tFilter )
{
	return ( tFilter.m_eType==SPH_FILTER_RANGE || tFilter.m_eType==SPH_FILTER_FLOATRANGE );
}

static bool MergeFilters ( CSphFilterSettings & tLeft, const CSphFilterSettings & tRight, bool & bRemoveLeft, bool & bRejectIndex )
{
	bRemoveLeft = false;
	bRejectIndex = false;

	if ( tLeft.m_eType==SPH_FILTER_VALUES )
	{
		if ( tRight.m_eType==SPH_FILTER_VALUES )
		{
			if ( tLeft.m_bExclude!=tRight.m_bExclude )
			{
				// IN (a) and NOT IN (a) => null
				if ( ValuesAreSame ( tLeft.m_dValues, tRight.m_dValues ) )
				{
					bRejectIndex = true;
					return true;
				}
			}
			else if ( tLeft.m_bExclude )
			{
				// NOT IN (a) and NOT IN(b) => NOT IN(a,b)
				SphAttr_t * pValues = tLeft.m_dValues.AddN ( tRight.m_dValues.GetLength() );
				memcpy ( pValues, tRight.m_dValues.Begin(), tRight.m_dValues.GetLength()*sizeof ( tRight.m_dValues[0] ) );
				tLeft.m_dValues.Uniq();
				return true;
			}
		}

		if ( tRight.m_eType==SPH_FILTER_RANGE )
		{
			// we have "values", new filter is "range"
			if ( !tLeft.m_bExclude && !tRight.m_bExclude )
			{
				if ( AllOutsideRange ( tLeft.m_dValues, tRight ) )
				{
					bRejectIndex = true;
					return true;
				}

				if ( AllInRange ( tLeft.m_dValues, tRight ) )
					return true;
			}
		}
	}

	if ( IsRangeFilter ( tLeft ) )
	{
		if ( IsRangeFilter ( tRight ) )
		{
			if ( !tLeft.m_bExclude && !tRight.m_bExclude )
			{
				if ( !CheckRangeMerge ( tLeft, tRight ) )
					bRejectIndex = true;

				return true;
			}
		}

		if ( tLeft.m_eType==SPH_FILTER_RANGE && tRight.m_eType==SPH_FILTER_VALUES )
		{
			// we have "range", new filter is "values"
			if ( !tLeft.m_bExclude && !tRight.m_bExclude )
			{
				if ( AllOutsideRange ( tRight.m_dValues, tLeft ) )
				{
					bRejectIndex = true;
					return true;
				}

				if ( AllInRange ( tRight.m_dValues, tLeft ) )
				{
					bRemoveLeft = true;
					return true;
				}
			}
		}
	}

	return false;
}


void AddQueryFilter ( CSphQuery & tQuery, CSphFilterSettings tFilter )
{
	if ( tQuery.m_dFilterTree.GetLength() )
	{
		int iRootNodeId = tQuery.m_dFilterTree.GetLength()-1;
		FilterTreeItem_t & tFilterNode = tQuery.m_dFilterTree.Add();
		tFilterNode.m_iFilterItem = tQuery.m_dFilters.GetLength();

		int iFilterNodeId = tQuery.m_dFilterTree.GetLength()-1;
		FilterTreeItem_t & tAnd = tQuery.m_dFilterTree.Add();
		tAnd.m_iLeft = iRootNodeId;
		tAnd.m_iRight = iFilterNodeId;
	}

	tQuery.m_dFilters.Add ( std::move(tFilter) );
}


void OptimizeFilters ( CSphVector<CSphFilterSettings> & dFilters )
{
	bool bRejectIndex = false;

	SmallStringHash_T<int> hAttrNames;
	for ( auto & i : dFilters )
	{
		int * pFound = hAttrNames ( i.m_sAttrName );
		if ( pFound )
			(*pFound)++;
		else
			hAttrNames.Add ( 1, i.m_sAttrName );
	}

	for ( auto & i : hAttrNames )
	{
		if ( i.second<2 )
			continue;

		bool bOk = true;
		for ( const auto & tFilter : dFilters )
			if ( tFilter.m_sAttrName==i.first && ( tFilter.m_eType!=SPH_FILTER_VALUES && tFilter.m_eType!=SPH_FILTER_RANGE && tFilter.m_eType!=SPH_FILTER_FLOATRANGE ) )
			{
				bOk = false;
				break;
			}

		if ( !bOk )
			continue;

		int iLeft = -1;
		ARRAY_FOREACH ( iFilter, dFilters )
		{
			auto & tFilter = dFilters[iFilter];
			if ( tFilter.m_sAttrName!=i.first )
				continue;

			if ( iLeft==-1 )
			{
				iLeft = iFilter;
				continue;
			}

			bool bRemoveLeft = false;
			if ( MergeFilters ( dFilters[iLeft], tFilter, bRemoveLeft, bRejectIndex ) )
			{
				dFilters.RemoveFast ( bRemoveLeft ? iLeft : iFilter );
				iLeft = -1;
				iFilter = 0;
			}
		}
	}

	if ( bRejectIndex )
	{
		// create a fake filter that will fail index early reject
		CSphFilterSettings tFake;
		tFake.m_sAttrName = sphGetDocidName();
		tFake.m_eType = SPH_FILTER_VALUES;
		tFake.m_dValues.Add(-1);

		dFilters.Resize(0);
		dFilters.Add(tFake);
	}
}


static std::unique_ptr<ISphFilter> CreateFilter ( const CSphFilterSettings & tSettings, const CSphString & sAttrName, const CreateFilterContext_t & tCtx, bool bHaving, CSphString & sError, CSphString & sWarning )
{
	std::unique_ptr<ISphFilter> pFilter;

	CSphFilterSettings tNumeric;
	if ( tCtx.m_pMatchSchema && MakeNumericFilter ( tSettings, *tCtx.m_pMatchSchema, sAttrName, tNumeric ) )
		return CreateFilter ( tNumeric, sAttrName, tCtx, bHaving, sError, sWarning );

	if ( !TryToCreateSpecialFilter ( pFilter, tSettings, tCtx, bHaving, sAttrName, sError ) )
		return nullptr;

	CommonFilterSettings_t tFixedSettings = (CommonFilterSettings_t)tSettings;
	ESphAttr eAttrType = SPH_ATTR_NONE;
	CSphRefcountedPtr<ISphExpr> pExpr;

	if ( !FixupFilterSettings ( tSettings, tFixedSettings, tCtx, sAttrName, sError ) )
		return nullptr;

	TryToCreateJoinNullFilter ( pFilter, tSettings, tCtx, sAttrName, tFixedSettings );
	TryToCreateExpressionFilter ( pFilter, tSettings, tCtx, sAttrName, tFixedSettings, eAttrType, pExpr, tCtx.m_sJoinIdx.Length() ? &tCtx.m_sJoinIdx : nullptr, tCtx.m_sJoinIdxLeft.Length() ? &tCtx.m_sJoinIdxLeft : nullptr, sError, sWarning );
	TryToCreatePlainAttrFilter ( pFilter, tSettings, tCtx, bHaving, sAttrName, tFixedSettings, eAttrType, pExpr, sError, sWarning );

	SetFilterLocator ( pFilter, tSettings, tCtx, sAttrName );
	SetFilterSettings ( pFilter, tSettings, tFixedSettings, tCtx );

	TryToCreateExcludeFilter ( pFilter, tSettings );
	if ( ISphExpr * pLikeColumn = ParseLikeColumn ( tSettings, tCtx, sAttrName, eAttrType ) )
		pExpr = pLikeColumn;
	TryToCreateJsonNullFilter ( pFilter, tSettings, tCtx, eAttrType, pExpr );

	return pFilter;
}


std::unique_ptr<ISphFilter> sphCreateFilter ( const CSphFilterSettings & tSettings, const CreateFilterContext_t & tCtx, CSphString & sError, CSphString & sWarning )
{
	return CreateFilter ( tSettings, tSettings.m_sAttrName, tCtx, false, sError, sWarning );
}

std::unique_ptr<ISphFilter> sphCreateAggrFilter ( const CSphFilterSettings * pSettings, const CSphString & sAttrName, const ISphSchema & tSchema, CSphString & sError )
{
	assert ( pSettings );
	CSphString sWarning;
	CreateFilterContext_t tCtx;
	tCtx.m_pMatchSchema = &tSchema;
	tCtx.m_eCollation = SPH_COLLATION_DEFAULT;

	std::unique_ptr<ISphFilter> pRes = CreateFilter ( *pSettings, sAttrName, tCtx, true, sError, sWarning );
	assert ( sWarning.IsEmpty() );
	return pRes;
}


std::unique_ptr<ISphFilter> sphJoinFilters ( std::unique_ptr<ISphFilter> pA, std::unique_ptr<ISphFilter> pB )
{
	if ( !pA )
		return pB;

	if ( !pB )
		return pA;

	return pA.release()->Join ( std::move ( pB ) );
}

static bool IsWeightColumn ( const CSphString & sAttr, const ISphSchema & tSchema )
{
	if ( sAttr=="@weight" )
		return true;

	const CSphColumnInfo * pCol = tSchema.GetAttr ( sAttr.cstr() );
	return ( pCol && pCol->m_bWeight );
}

static std::unique_ptr<ISphFilter> CreateFilterNode ( CreateFilterContext_t & tCtx, int iNode, CSphString & sError, CSphString & sWarning, bool & bHasWeight )
{
	const FilterTreeItem_t * pCur = tCtx.m_pFilterTree->Begin() + iNode;
	if ( pCur->m_iFilterItem!=-1 )
	{
		const CSphFilterSettings * pFilterSettings = tCtx.m_pFilters->Begin() + pCur->m_iFilterItem;
		if ( pFilterSettings->m_sAttrName.IsEmpty() )
		{
			sError = "filter with empty name";
			return nullptr;
		}

		bHasWeight |= IsWeightColumn ( pFilterSettings->m_sAttrName, *tCtx.m_pMatchSchema );

		// bind user variable local to that daemon
		CSphFilterSettings tUservar;
		if ( pFilterSettings->m_eType==SPH_FILTER_USERVAR )
		{
			const CSphString * sVar = pFilterSettings->m_dStrings.GetLength()==1 ? pFilterSettings->m_dStrings.Begin() : nullptr;
			if ( !UservarsAvailable() || !sVar )
			{
				sError = "no global variables found";
				return nullptr;
			}

			const UservarIntSet_c pUservar = Uservars( *sVar );
			if ( !pUservar )
			{
				sError.SetSprintf ( "undefined global variable '%s'", sVar->cstr() );
				return nullptr;
			}

			// NON-obvious, legacy! Liveness of value in tCtx.m_pFilters depends from tCtx.m_dUserVals here.
			tCtx.m_dUserVals.Add ( pUservar );
			tUservar = *pFilterSettings;
			tUservar.m_eType = SPH_FILTER_VALUES;
			tUservar.SetExternalValues ( *pUservar );
			pFilterSettings = &tUservar;
		}

		return sphCreateFilter ( *pFilterSettings, tCtx, sError, sWarning );
	}

	assert ( pCur->m_iLeft!=-1 && pCur->m_iRight!=-1 );
	std::unique_ptr<ISphFilter> pLeft = CreateFilterNode ( tCtx, pCur->m_iLeft, sError, sWarning, bHasWeight );
	std::unique_ptr<ISphFilter> pRight = CreateFilterNode ( tCtx, pCur->m_iRight, sError, sWarning, bHasWeight );

	if ( !pLeft || !pRight )
		return nullptr;

	if ( pCur->m_bOr )
		return std::make_unique<Filter_Or> ( std::move ( pLeft ), std::move ( pRight ) );

	return std::make_unique<Filter_And2> ( std::move ( pLeft ), std::move ( pRight ) );
}


static bool CreateFilterTree ( CreateFilterContext_t & tCtx, CSphString & sError, CSphString & sWarning )
{
	bool bWeight = false;
	std::unique_ptr<ISphFilter> pFilter = CreateFilterNode ( tCtx, tCtx.m_pFilterTree->GetLength() - 1, sError, sWarning, bWeight );
	if ( !pFilter )
		return false;

	// weight is known only after ranking, and the tree can't be evaluated in parts, so it goes to the weight filter phase as a whole
	if ( bWeight )
		tCtx.m_pWeightFilter = std::move ( pFilter );
	else
		tCtx.m_pFilter = std::move ( pFilter );

	return true;
}


struct FilterInfo_t
{
	ISphFilter *	m_pFilter {nullptr};
	int64_t			m_iSelectivity {INT64_MAX};
	int				m_iOrder {0};
};

inline bool operator<( const FilterInfo_t& tA, const FilterInfo_t& tB )
{
	if ( tA.m_iSelectivity == tB.m_iSelectivity )
		return tA.m_iOrder < tB.m_iOrder;

	return tA.m_iSelectivity < tB.m_iSelectivity;
}

static std::unique_ptr<ISphFilter> ReorderAndCombine ( CSphVector<FilterInfo_t>&& dFilters )
{
	if ( dFilters.GetLength()==1 )
		return std::unique_ptr<ISphFilter> { dFilters.Begin()->m_pFilter };

	std::unique_ptr<ISphFilter> pCombinedFilter = nullptr;

	dFilters.Sort ();
	for ( const auto & i : dFilters )
		pCombinedFilter = sphJoinFilters ( std::move ( pCombinedFilter ), std::unique_ptr<ISphFilter> { i.m_pFilter } );

	return pCombinedFilter;
}


static int g_iStartFilterStackSize = 6*1024;
static int g_iFilterStackSize = 200;

void SetFilterStackItemSize ( std::pair<int,int> tSize )
{
	if ( tSize.first>g_iStartFilterStackSize )
		g_iStartFilterStackSize = tSize.first;
	if ( tSize.second >g_iFilterStackSize )
		g_iFilterStackSize = tSize.second;
}

int GetFilterStackItemSize()
{
	return g_iFilterStackSize;
}

int GetStartFilterStackItemSize()
{
	return g_iStartFilterStackSize;
}

static bool CreateFiltersFromSettings ( CreateFilterContext_t & tCtx, CSphString & sError, CSphString & sWarning )
{
	if ( !tCtx.m_pFilters || !tCtx.m_pFilters->GetLength() )
		return true;

	if ( tCtx.m_pFilterTree && tCtx.m_pFilterTree->GetLength() )
	{
		int iStackNeeded = -1;
		const int TREE_SIZE_THRESH = 50;
		if ( tCtx.m_pFilterTree->GetLength ()>TREE_SIZE_THRESH && !Threads::IsIMocked() )
		{
			StackSizeParams_t tParams;
			tParams.iMaxDepth = EvalMaxTreeHeight ( *tCtx.m_pFilterTree, tCtx.m_pFilterTree->GetLength ()-1 );
			tParams.tNodeStackSize = { g_iStartFilterStackSize, g_iFilterStackSize }; // fixme! tune eval calc
			tParams.szName = "filters";
			std::tie ( iStackNeeded, sError ) = EvalStackForExpr ( tParams );
			if ( !sError.IsEmpty () )
				return false;
		}

		bool bResult = Threads::Coro::ContinueBool ( iStackNeeded, [&] { return CreateFilterTree ( tCtx, sError, sWarning ); } );
		if ( iStackNeeded<0 )
			return bResult;

		// weight filter phase only on match path
		if ( tCtx.m_pWeightFilter )
			tCtx.m_pWeightFilter = std::make_unique<Filter_ProxyHeavy> ( std::move ( tCtx.m_pWeightFilter ), iStackNeeded );
		else
			tCtx.m_pFilter = std::make_unique<Filter_ProxyHeavy> ( std::move ( tCtx.m_pFilter ), iStackNeeded );
	}

	assert ( tCtx.m_pMatchSchema );
	CSphVector<FilterInfo_t> dFilters, dWeightFilters;
	bool bFiltersOk = false;
	AT_SCOPE_EXIT ([&bFiltersOk, &dFilters, dWeightFilters ] {
		if ( bFiltersOk )
			return;
		dFilters.for_each ( [] (auto& i) { SafeDelete ( i.m_pFilter); } );
		dWeightFilters.for_each ( [] (auto& i) { SafeDelete ( i.m_pFilter); } );
	});

	bool bSingleFilter = tCtx.m_pFilters->GetLength()==1;

	ARRAY_FOREACH ( i, (*tCtx.m_pFilters) )
	{
		const CSphFilterSettings * pFilterSettings = tCtx.m_pFilters->Begin() + i;
		if ( pFilterSettings->m_sAttrName.IsEmpty() )
			continue;

		if ( pFilterSettings->m_sAttrName=="@rowid" && pFilterSettings->m_eType==SPH_FILTER_RANGE )
			continue;

		bool bWeight = IsWeightColumn ( pFilterSettings->m_sAttrName, *tCtx.m_pMatchSchema );
		if ( tCtx.m_bScan && bWeight )
			continue; // @weight is not available in fullscan mode

		// bind user variable local to that daemon
		CSphFilterSettings tUservar;
		if ( pFilterSettings->m_eType==SPH_FILTER_USERVAR )
		{
			const CSphString * sVar = pFilterSettings->m_dStrings.GetLength()==1 ? pFilterSettings->m_dStrings.Begin() : nullptr;
			if ( !UservarsAvailable() || !sVar )
			{
				sError = "no global variables found";
				return false;
			}

			const UservarIntSet_c pUservar = Uservars ( *sVar );
			if ( !pUservar )
			{
				sError.SetSprintf ( "undefined global variable '%s'", sVar->cstr() );
				return false;
			}

			tCtx.m_dUserVals.Add ( pUservar );
			tUservar = *pFilterSettings;
			tUservar.m_eType = SPH_FILTER_VALUES;
			tUservar.SetExternalValues ( *pUservar );
			pFilterSettings = &tUservar;
		}

		auto pFilter = sphCreateFilter ( *pFilterSettings, tCtx, sError, sWarning );
		if ( !pFilter )
			return false;

		FilterInfo_t * pFilterInfo;
		if ( bWeight )
			pFilterInfo = &dWeightFilters.Add();
		else
			pFilterInfo = &dFilters.Add();

		pFilterInfo->m_pFilter = pFilter.release();
		pFilterInfo->m_iOrder = i;

		// no need to calculate if we only have one filter
		if ( !bSingleFilter )
			pFilterInfo->m_iSelectivity = EstimateFilterSelectivity ( *pFilterSettings, tCtx );
	}

	// sort by selectivity, preserve order if equal
	tCtx.m_pFilter = ReorderAndCombine ( std::move ( dFilters ) );
	tCtx.m_pWeightFilter = ReorderAndCombine ( std::move ( dWeightFilters ) );

	bFiltersOk = true;
	return true;
}


bool sphCreateFilters ( CreateFilterContext_t & tCtx, CSphString & sError, CSphString & sWarning )
{
	if ( !CreateFiltersFromSettings ( tCtx, sError, sWarning ) )
		return false;

	AddKNNVecGuard(tCtx);
	return true;
}


void FormatFilterQL ( const CSphFilterSettings & f, StringBuilder_c & tBuf, int iCompactIN )
{
	ScopedComma_c sEmpty (tBuf,nullptr); // disable outer scope separator
	switch ( f.m_eType )
	{
		case SPH_FILTER_VALUES:
			//tBuf << " " << f.m_sAttrName;
			// MVA + bExclude needs function inversion as does on parsing at sphinxql.y > mva_aggr TOK_NE const_int
			switch (f.m_eMvaFunc)
			{
				case SPH_MVAFUNC_ALL:
					if ( f.m_bExclude )
						tBuf << "ANY(" << f.m_sAttrName << ")";
					else
						tBuf << "ALL(" << f.m_sAttrName << ")";
				break;
				case SPH_MVAFUNC_ANY:
					if ( f.m_bExclude )
						tBuf << "ALL(" << f.m_sAttrName << ")";
					else
						tBuf << "ANY(" << f.m_sAttrName << ")";
				break;
				case SPH_MVAFUNC_NONE: default: tBuf << f.m_sAttrName;
			}

			if ( f.m_dValues.GetLength()==1 )
				tBuf.Sprintf ( ( f.m_bExclude ? "!=%l" : "=%l" ), (int64_t)f.m_dValues[0] );
			else
			{
				ScopedComma_c tInComma ( tBuf, ",", ( f.m_bExclude ? " NOT IN (" : " IN (" ),")");
				if ( iCompactIN>0 && ( iCompactIN+1<f.m_dValues.GetLength() ) )
				{
					// for really long IN-lists optionally format them as N,N,N,N,...N,N,N, with ellipsis inside.
					int iLimit = Max ( iCompactIN-3, 3 );
					for ( int j=0; j<iLimit; ++j )
						tBuf.Sprintf ( "%l", (int64_t)f.m_dValues[j] );
					iLimit = f.m_dValues.GetLength();
					ScopedComma_c tElipsis ( tBuf, ",","...");
					for ( int j=iLimit-3; j<iLimit; ++j )
						tBuf.Sprintf ( "%l", (int64_t)f.m_dValues[j] );
				} else
					for ( int64_t iValue : f.m_dValues )
						tBuf.Sprintf ( "%l", iValue );
			}
			break;

		case SPH_FILTER_RANGE:
			if ( f.m_iMinValue==int64_t(INT64_MIN) || ( f.m_iMinValue==0 && f.m_sAttrName=="@id" ) )
			{
				// no min, thus (attr<maxval)
				const char * sOps[2][2] = { { "<", "<=" }, { ">=", ">" } };
				tBuf.Sprintf ( "%s%s%l", f.m_sAttrName.cstr(), sOps [ f.m_bExclude ][ f.m_bHasEqualMax ], f.m_iMaxValue );
			} else if ( f.m_iMaxValue==INT64_MAX || ( f.m_iMaxValue==-1 && f.m_sAttrName=="@id" ) )
			{
				// mo max, thus (attr>minval)
				const char * sOps[2][2] = { { ">", ">=" }, { "<", "<=" } };
				tBuf.Sprintf ( "%s%s%l", f.m_sAttrName.cstr(), sOps [ f.m_bExclude ][ f.m_bHasEqualMin ], f.m_iMinValue );
			} else
			{
				if ( f.m_bHasEqualMin!=f.m_bHasEqualMax)
				{
					const char * sOps[2]= { "<", "<=" };
					const char * sFmt = f.m_bExclude ? "NOT %l%s%s%s%l" : "%l%s%s%s%l";
					tBuf.Sprintf ( sFmt, f.m_iMinValue, sOps[f.m_bHasEqualMin], f.m_sAttrName.cstr(), sOps[f.m_bHasEqualMax], f.m_iMaxValue );
				} else
				{
					const char * sFmt = f.m_bExclude ? "%s NOT BETWEEN %l AND %l" : "%s BETWEEN %l AND %l";
					tBuf.Sprintf ( sFmt, f.m_sAttrName.cstr(), f.m_iMinValue + !f.m_bHasEqualMin, f.m_iMaxValue - !f.m_bHasEqualMax );
				}
			}
			break;

		case SPH_FILTER_FLOATRANGE:
			if ( f.m_fMinValue==-FLT_MAX )
			{
				// no min, thus (attr<maxval)
				const char * sOps[2][2] = { { "<", "<=" }, { ">=", ">" } };
				tBuf.Sprintf ( "%s%s%f", f.m_sAttrName.cstr(),
					sOps [ f.m_bExclude ][ f.m_bHasEqualMax ], f.m_fMaxValue );
			} else if ( f.m_fMaxValue==FLT_MAX )
			{
				// mo max, thus (attr>minval)
				const char * sOps[2][2] = { { ">", ">=" }, { "<", "<=" } };
				tBuf.Sprintf ( "%s%s%f", f.m_sAttrName.cstr(),
					sOps [ f.m_bExclude ][ f.m_bHasEqualMin ], f.m_fMinValue );
			} else
			{
				if ( f.m_bHasEqualMin!=f.m_bHasEqualMax)
				{
					const char * sOps[2]= { "<", "<=" };
					tBuf.Sprintf ( "%s%f%s%s%s%f", f.m_bExclude ? "NOT ": "", f.m_fMinValue, sOps[f.m_bHasEqualMin], f.m_sAttrName.cstr(), sOps[f.m_bHasEqualMax], f.m_fMaxValue );
				} else // FIXME? need we handle m_bHasEqual here?					
					tBuf.Sprintf ( "%s%s BETWEEN %f AND %f", f.m_sAttrName.cstr(), f.m_bExclude ? " NOT" : "",	f.m_fMinValue, f.m_fMaxValue );
			}
			break;

		case SPH_FILTER_USERVAR:
		case SPH_FILTER_STRING:
		{
			const char * sOp = ([&]() {
				switch ( f.m_eStrCmpDir )
				{
					case EStrCmpDir::EQ: return f.m_bExclude ? "!=" : "=";
					case EStrCmpDir::LT: return f.m_bExclude ? ">=" : "<";
					case EStrCmpDir::GT: return f.m_bExclude ? "<=" : ">";
					default: assert(0); return f.m_bExclude ? "!?=" : "?=";
				}
			})();

			tBuf.Sprintf ( "%s%s'%s'", f.m_sAttrName.cstr(), sOp, ( f.m_dStrings.GetLength()==1 ? f.m_dStrings[0].scstr() : "" ) );
			break;
		}

		case SPH_FILTER_NULL:
			tBuf << f.m_sAttrName << ( f.m_bIsNull ? " IS NULL" : " IS NOT NULL" );
			break;

		case SPH_FILTER_STRING_LIST:
			tBuf << f.m_sAttrName;// << " IN (";
			if ( f.m_bExclude )
				tBuf << " NOT";
			if ( f.m_eMvaFunc==SPH_MVAFUNC_ANY )
				tBuf.StartBlock ( "', '", " ANY ('", "')" );
			else if ( f.m_eMvaFunc==SPH_MVAFUNC_ALL )
				tBuf.StartBlock ( "', '", " ALL ('", "')" );
			else
				tBuf.StartBlock ( "', '", " IN ('", "')" );
			for ( const auto &sString : f.m_dStrings )
				tBuf << sString;

			tBuf.FinishBlock ();
			break;

		case SPH_FILTER_EXPRESSION:
			tBuf << f.m_sAttrName;
			break;

		default:
			tBuf += "1 /""* oops, unknown filter type *""/";
			break;
	}
}


static void FormatTreeItem ( StringBuilder_c & tBuf, const FilterTreeItem_t & tItem, const VecTraits_T<CSphFilterSettings> & dFilters, int iCompactIN )
{
	if ( tItem.m_iFilterItem!=-1 )
		FormatFilterQL ( dFilters[tItem.m_iFilterItem], tBuf, iCompactIN );
	else
		tBuf << ( tItem.m_bOr ? " OR " : " AND " );
}


static CSphString LogFilterTree ( int iStartItem, const VecTraits_T<FilterTreeItem_t> & dTree, const VecTraits_T<CSphFilterSettings> & dFilters, int iCompactIN )
{
	struct LogTreeNode_t
	{
		int m_iNode;
		int m_iLeftCount;
		int m_iRightCount;
	};

	CSphVector<LogTreeNode_t> dNodes;
	StringBuilder_c tBuf;
	dNodes.Reserve ( dTree.GetLength() );
	LogTreeNode_t tCurNode = { iStartItem, 0, 0 };
	while ( tCurNode.m_iNode!=-1 || dNodes.GetLength() )
	{
		if ( tCurNode.m_iNode!=-1 )
		{
			dNodes.Add(tCurNode);

			bool bTop = tCurNode.m_iNode==iStartItem;
			tCurNode.m_iNode = dTree[tCurNode.m_iNode].m_iLeft;
			if ( !bTop )
				tCurNode.m_iLeftCount++;
			tCurNode.m_iRightCount = 0;
		}
		else
		{
			tCurNode = dNodes.Pop();
			const FilterTreeItem_t & tItem = dTree[tCurNode.m_iNode];

			if ( tItem.m_iLeft==-1 )
			{
				for ( int i = 0; i < tCurNode.m_iLeftCount; i++ )
					tBuf << "(";
			}

			FormatTreeItem ( tBuf, tItem, dFilters, iCompactIN );

			if ( tItem.m_iRight==-1 )
			{
				for ( int i = 0; i < tCurNode.m_iRightCount; i++ )
					tBuf << ")";
			}

			bool bTop = tCurNode.m_iNode==iStartItem;
			tCurNode.m_iNode = tItem.m_iRight;
			tCurNode.m_iLeftCount = 0;
			if ( !bTop )
				tCurNode.m_iRightCount++;
		}
	}

	return tBuf.cstr();
}


void FormatFiltersQL ( const VecTraits_T<CSphFilterSettings> & dFilters, const VecTraits_T<FilterTreeItem_t> & dFilterTree, StringBuilder_c & tBuf, int iCompactIN )
{
	if ( dFilterTree.IsEmpty() )
	{
		ScopedComma_c sAND ( tBuf, " AND " );
		for ( const auto& dFilter : dFilters )
			FormatFilterQL ( dFilter, tBuf, iCompactIN );
	}
	else
		tBuf << LogFilterTree ( dFilterTree.GetLength() - 1, dFilterTree, dFilters, iCompactIN );
}
