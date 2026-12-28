//
//
// Copyright (c) 2024-2026, Manticore Software LTD (https://manticoresearch.com)
// All rights reserved
//
// This program is free software; you can redistribute it and/or modify
// it under the terms of the GNU General Public License. You should have
// received a copy of the GPL license along with this program; if you
// did not, you can find it at http://www.gnu.org/
//

#include "joinsorter.h"
#include "sphinxexpr.h"

#include "std/hash.h"
#include "std/openhash.h"
#include "sphinxquery/sphinxquery.h"
#include "sphinxsort.h"
#include "sphinxjson.h"
#include "querycontext.h"
#include "docstore.h"
#include "indexsettings.h"
#include "uuid_docid.h"

static int64_t g_iJoinCacheSize = 20971520;
static int g_iJoinBatchSize = 1000;

void SetJoinCacheSize ( int64_t iSize )
{
	g_iJoinCacheSize = iSize;
}


int64_t GetJoinCacheSize()
{
	return g_iJoinCacheSize;
}


void SetJoinBatchSize ( int iSize )
{
	g_iJoinBatchSize = iSize;
}


int	GetJoinBatchSize()
{
	return g_iJoinBatchSize;
}


bool ExprHasLeftTableAttrs ( const CSphString & sAttr, const ISphSchema & tLeftSchema )
{
	const char * szAttr = sAttr.cstr();
	const int MAX_ATTR_NAME_LEN = 512;
	char dAttrName[MAX_ATTR_NAME_LEN+1];
	int iPos = 0;
	while ( *szAttr )
	{
		if ( *szAttr=='\'' || *szAttr=='"' )
		{
			szAttr = SkipQuotedString ( szAttr );
			iPos = 0;
			continue;
		}

		if ( sphIsAlphaOnly(*szAttr) || *szAttr=='.' || *szAttr=='_' )
		{
			if ( iPos==MAX_ATTR_NAME_LEN-1 )
				break;

            dAttrName[iPos++] = *szAttr;
        }
		else
		{
            if (iPos)
			{
                dAttrName[iPos] = '\0';
				if ( !strchr ( dAttrName, '.' ) && tLeftSchema.GetAttrIndex(dAttrName)!=-1 )
					return true;

                iPos = 0;
            }
        }

        szAttr++;
    }

    if (iPos)
	{
        dAttrName[iPos] = '\0';
		if ( !strchr ( dAttrName, '.' ) && tLeftSchema.GetAttrIndex(dAttrName)!=-1 )
			return true;
    }

	return false;
}


static bool GetJoinAttrName ( const CSphString & sAttr, const CSphString & sJoinedIndex, const ISphSchema & tLeftSchema, CSphString * pModified = nullptr, bool bCheckLeftAttrs = true )
{
	CSphString sPrefix;
	sPrefix.SetSprintf ( "%s.", sJoinedIndex.cstr() );
	int iPrefixLen = sPrefix.Length();

	if ( bCheckLeftAttrs && ExprHasLeftTableAttrs ( sAttr, tLeftSchema ) )
		return false;

	bool bRightTable = false;
	CSphString sMod = sAttr;
	int iSearchFrom = 0;

	while ( true )
	{
		const char * szFound = strstr ( sMod.cstr()+iSearchFrom, sPrefix.cstr() );
		const char * szQuote = strpbrk ( sMod.cstr()+iSearchFrom, "'\"" );
		if ( szQuote && ( !szFound || szQuote<szFound ) )
		{
			iSearchFrom = SkipQuotedString ( szQuote )-sMod.cstr();
			continue;
		}

		if ( !szFound )
			break;

		int iStart = szFound-sMod.cstr();
		if ( iStart>0 )
		{
			char c = *(szFound-1);
			if ( ( c>='0' && c<='9' ) || ( c>='a' && c<='z' ) || ( c>='A' && c<='Z' ) || c=='_' || c=='.' )
			{
				iSearchFrom = iStart+iPrefixLen;
				continue;
			}
		}

		bRightTable = true;
		CSphString sNewExprPre = iStart>0 ? sMod.SubString ( 0, iStart ) : "";
		int iPostLen = sMod.Length()-iStart-iPrefixLen;
		CSphString sNewExprPost = iPostLen>0 ? sMod.SubString ( iStart+iPrefixLen, iPostLen ) : "";
		// SetSprintf would cut a long expression, such as the pattern of LIKE
		StringBuilder_c sNewExpr;
		sNewExpr << sNewExprPre << sNewExprPost;
		sNewExpr.MoveTo ( sMod );
		iSearchFrom = iStart+1;
	}

	if ( bRightTable && pModified )
		*pModified = sMod;
	return bRightTable;
}


bool SplitJoinedAttrName ( const CSphString & sJoinedAttr, CSphString & sTable, CSphString & sAttr, CSphString * pError )
{
	StrVec_t dAttr = sphSplit ( sJoinedAttr.cstr(), "." );
	if ( dAttr.GetLength()<2 )
	{
		if ( pError )
			pError->SetSprintf ( "table not specified in JOIN ON clause: '%s'", sJoinedAttr.cstr() );

		return false;
	}

	sTable = dAttr[0];
	sAttr = Vec2Str ( dAttr.Slice ( 1, dAttr.GetLength()-1 ), "." );

	sTable.ToLower();

	if ( !sAttr.Length() )
	{
		if ( pError )
			pError->SetSprintf ( "table not specified in JOIN ON clause: '%s'", sJoinedAttr.cstr() );

		return false;
	}

	return true;
}


static StrVec_t ParseGroupBy ( const CSphString & sGroupBy )
{
	StrVec_t dRes;
	sphSplit ( dRes, sGroupBy.cstr(), ", \t\n" );
	return dRes;
}


static const char * GetBatchedItemPrefix()
{
	return "@batched_join_";
}


JoinExpressionFilter_e ClassifyJoinExpressionFilter ( const CSphFilterSettings & tFilter, const ISphSchema & tSchema, const CSphString & sJoinedIndex, StrVec_t * pDependencies )
{
	if ( tFilter.m_eType!=SPH_FILTER_EXPRESSION || tSchema.GetAttr ( tFilter.m_sAttrName.cstr() ) )
		return JoinExpressionFilter_e::NONE;

	ExprParseArgs_t tArgs;
	tArgs.m_pJoinIdx = &sJoinedIndex;
	CSphString sError;
	ISphExprRefPtr_c pExpr { sphExprParse ( tFilter.m_sAttrName.cstr(), tSchema, sError, tArgs ) };
	if ( !pExpr )
		return JoinExpressionFilter_e::NONE;

	StrVec_t dDeps;
	pExpr->Command ( SPH_EXPR_GET_DEPENDENT_COLS, &dDeps );
	FetchAttrDependencies ( dDeps, tSchema );

	bool bRight = false;
	bool bLeft = false;
	for ( const auto & sDep : dDeps )
	{
		const CSphColumnInfo * pAttr = tSchema.GetAttr ( sDep.cstr() );
		if ( pAttr && pAttr->IsJoined() )
			bRight = true;
		else
			bLeft = true;
	}

	if ( pDependencies )
		*pDependencies = dDeps;

	return !bRight ? JoinExpressionFilter_e::NONE : ( bLeft ? JoinExpressionFilter_e::MIXED : JoinExpressionFilter_e::RIGHT );
}


bool IsCalculatedByRightQuery ( const CSphFilterSettings & tFilter, const ISphSchema & tSchema, const CSphString & sJoinedIndex )
{
	StrVec_t dDeps;
	if ( ClassifyJoinExpressionFilter ( tFilter, tSchema, sJoinedIndex, &dDeps )!=JoinExpressionFilter_e::RIGHT )
		return false;

	return dDeps.any_of ( [&tSchema] ( const CSphString & sDep )
	{
		const CSphColumnInfo * pAttr = tSchema.GetAttr ( sDep.cstr() );
		return pAttr && pAttr->m_eAttrType==SPH_ATTR_JSON_PTR;
	} );
}


CSphString GetCalculatedFilterAttr ( const CSphFilterSettings & tFilter )
{
	// SetSprintf would cut a long pattern
	StringBuilder_c sAttr;
	sAttr << GetInternalAttrPrefix() << tFilter.m_sAttrName;
	return CSphString ( sAttr );
}


CSphVector<std::pair<int,bool>> FetchJoinRightTableFilters ( const CSphVector<CSphFilterSettings> & dFilters, const ISphSchema & tSchema, const char * szJoinedIndex )
{
	CSphString sPrefix;
	sPrefix.SetSprintf ( "%s.", szJoinedIndex );

	CSphVector<std::pair<int,bool>> dRightFilters;
	ARRAY_FOREACH ( i, dFilters )
	{
		const auto & tFilter = dFilters[i];
		bool bHasPrefix = tFilter.m_sAttrName.Begins ( sPrefix.cstr() ) || ClassifyJoinExpressionFilter ( tFilter, tSchema, szJoinedIndex )==JoinExpressionFilter_e::RIGHT;
		const CSphColumnInfo * pFilterAttr = tSchema.GetAttr ( tFilter.m_sAttrName.cstr() );
		if ( pFilterAttr )
		{
			if ( !pFilterAttr->IsJoined() )
				continue;
		}
		else
		{
			if ( !bHasPrefix )
				continue;
		}

		dRightFilters.Add ( {i,bHasPrefix} );
	}

	return dRightFilters;
}


// check if any filter depends on an expression over joined attrs
// e.g. SELECT t2.i al, (al * 0.1) pct ... WHERE pct > 0
// pct itself is not ATTR_JOINED, but its expression depends on joined al
static bool HasFiltersDependingOnJoinedAttrs ( const CSphVector<CSphFilterSettings> & dFilters, const ISphSchema & tSchema )
{
	for ( const auto & tFilter : dFilters )
	{
		const CSphColumnInfo * pFilterAttr = tSchema.GetAttr ( tFilter.m_sAttrName.cstr() );
		if ( !pFilterAttr || !pFilterAttr->m_pExpr || pFilterAttr->IsJoined() )
			continue;

		StrVec_t dDeps;
		dDeps.Add ( pFilterAttr->m_sName );
		FetchAttrDependencies ( dDeps, tSchema );

		for ( const auto & sDep : dDeps )
		{
			const CSphColumnInfo * pDep = tSchema.GetAttr ( sDep.cstr() );
			if ( pDep && pDep->IsJoined() )
				return true;
		}
	}

	return false;
}


bool NeedPostJoinFilterEvaluation ( const CSphQuery & tQuery, const ISphSchema & tSchema )
{
	return NeedPostJoinFilterEvaluation ( tQuery.m_dFilters, tQuery.m_sJoinIdx, tQuery.m_dFilterTree.GetLength()>0, tQuery.m_eJoinType, tSchema );
}


bool NeedPostJoinFilterEvaluation ( const CSphVector<CSphFilterSettings> & dFilters, const CSphString & sJoinIdx, bool bFilterTree, JoinType_e eJoinType, const ISphSchema & tSchema )
{
	if ( HasFiltersDependingOnJoinedAttrs ( dFilters, tSchema ) )
		return true;

	for ( const auto & tFilter : dFilters )
		if ( ClassifyJoinExpressionFilter ( tFilter, tSchema, sJoinIdx )==JoinExpressionFilter_e::MIXED )
			return true;

	CSphVector<std::pair<int,bool>> dRightFilters = FetchJoinRightTableFilters ( dFilters, tSchema, sJoinIdx.cstr() );
	if ( !dRightFilters.GetLength() )
		return false;

	// move all filters to the left query in case of LEFT JOIN
	// otherwise we can't distinguish between 'no match' and 'match with null part from right table'
	if ( eJoinType==JoinType_e::LEFT )
		return true;

	if ( dRightFilters.GetLength()!=dFilters.GetLength() )
		return bFilterTree;	// we don't (yet) support splitting the filter tree between left and right queries

	return false;
}

//////////////////////////////////////////////////////////////////////////////////////////////////////////////////

class MatchPtrIterator_c
{
public:
	MatchPtrIterator_c ( CSphMatch ** ppMatch ) : m_ppMatch ( ppMatch ) {}

	FORCE_INLINE CSphMatch & operator*() const { return **m_ppMatch; }
	FORCE_INLINE bool operator!= ( const MatchPtrIterator_c & tRhs ) const { return m_ppMatch != tRhs.m_ppMatch; }
    FORCE_INLINE MatchPtrIterator_c & operator++()
    {
        ++m_ppMatch;
        return *this;
    }

private:
	CSphMatch ** m_ppMatch = nullptr;
};


class MatchPtrVec_c
{
public:
	MatchPtrVec_c ( CSphVector<CSphMatch *>	& dMatchPtrs ) : m_dMatchPtrs ( dMatchPtrs ) {}

	FORCE_INLINE MatchPtrIterator_c begin() const	{ return MatchPtrIterator_c ( m_dMatchPtrs.begin() ); }
	FORCE_INLINE MatchPtrIterator_c end() const		{ return MatchPtrIterator_c ( m_dMatchPtrs.end() ); }

	int GetLength() const { return m_dMatchPtrs.GetLength(); }

private:
	CSphVector<CSphMatch *>	& m_dMatchPtrs;
};

//////////////////////////////////////////////////////////////////////////////////////////////////////////////////

// FIXME! maybe replace it with a LRU cache
class MatchCache_c
{
public:
						MatchCache_c ( uint64_t uCacheSize, int iBatchSize );
						~MatchCache_c();

	void				SetSchema ( const ISphSchema * pSchema );

	template <typename MATCHES>
	bool				Add ( uint64_t uHash, const MATCHES & dMatches );
	FORCE_INLINE bool	Fetch ( uint64_t uHash, CSphSwapVector<CSphMatch> & dMatches );
	FORCE_INLINE bool	IsFull() const { return m_uMaxSize && m_uCurSize>=m_uMaxSize; }

private:
	// a simplified match (incoming matches don't have a static part)
	struct StoredMatch_t
	{
		CSphRowitem *	m_pDynamic = nullptr;
	};

	static const int INITIAL_HASH_SIZE = 4096;

	using StoredMatches_t = CSphVector<StoredMatch_t>;
	OpenHashTable_T<uint64_t, StoredMatches_t> m_hCache;

	uint64_t			m_uMaxSize = 0;
	uint64_t			m_uCurSize = 0;
	uint64_t			m_uFetched = 0;
	int					m_iBatchSize = 0;

	std::unique_ptr<ISphSchema> m_pSchema;
	uint64_t			CalcMatchMem ( const CSphMatch & tMatch );
};


MatchCache_c::MatchCache_c ( uint64_t uCacheSize, int iBatchSize )
	: m_hCache ( INITIAL_HASH_SIZE )
	, m_uMaxSize ( uCacheSize )
	, m_iBatchSize ( iBatchSize )
{}


MatchCache_c::~MatchCache_c()
{
	int64_t iIterator = 0;
	std::pair<SphGroupKey_t, StoredMatches_t*> tRes;
	while ( ( tRes = m_hCache.Iterate ( iIterator ) ).second )
	{
		StoredMatches_t & dMatches = *tRes.second;
		for ( auto & i : dMatches )
		{
			CSphMatch tStub;
			tStub.m_pDynamic = i.m_pDynamic;
			m_pSchema->FreeDataPtrs(tStub);
			tStub.ResetDynamic();
		}
	}
}


void MatchCache_c::SetSchema ( const ISphSchema * pSchema )
{
	if ( m_pSchema )
		return;

	// keep a clone of the schema
	// we assume that the schema won't change during the lifetime of the cache
	m_pSchema = std::unique_ptr<ISphSchema> ( pSchema->CloneMe() );
}


uint64_t MatchCache_c::CalcMatchMem ( const CSphMatch & tMatch )
{
	uint64_t uMem = 0;
	for ( int i = 0; i < m_pSchema->GetAttrsCount(); i++ )
	{
		const auto & tAttr = m_pSchema->GetAttr(i);
		if ( !tAttr.IsDataPtr() )
			continue;

		const BYTE * pBlob = (const BYTE *)sphGetRowAttr ( tMatch.m_pDynamic, tAttr.m_tLocator );
		uMem += sphUnpackPtrAttr(pBlob).second;
	}

	uMem += m_pSchema->GetDynamicSize()*sizeof(CSphRowitem);
	uMem += sizeof(StoredMatch_t);
	return uMem;
}

template <typename MATCHES>
bool MatchCache_c::Add ( uint64_t uHash, const MATCHES & dMatches )
{
	if ( !m_pSchema )
		return false;

	if ( IsFull() )
		return false;

	// if we're inserting but not fetching anything back, there's high probability that we are dealing with unique JOIN ON conditions
	// there's no point in caching those
	int64_t iThresh = Max ( int64_t(8)*m_iBatchSize, 32768 );
	if ( m_hCache.GetLength() >= iThresh )
	{
		float fRatio = float(m_uFetched)/iThresh;
		if ( fRatio<=0.0001f )
			return false;
	}

	uint64_t uEntrySize = 0;
	StoredMatches_t dStoredMatches;
	for ( const auto & i : dMatches )
	{
		dStoredMatches.Add ( { i.m_pDynamic } );
		uEntrySize += CalcMatchMem(i);
	}

	uEntrySize += m_hCache.GetEntrySize();

	if ( m_hCache.Add ( uHash, dStoredMatches ) )
	{
		m_uCurSize += uEntrySize;
		return true;
	}

	return false;
}


bool MatchCache_c::Fetch ( uint64_t uHash, CSphSwapVector<CSphMatch> & dMatches )
{
	StoredMatches_t * pMatches = m_hCache.Find(uHash);
	if ( !pMatches )
		return false;

	dMatches.Resize ( pMatches->GetLength() );
	for ( int i = 0; i < pMatches->GetLength(); i++ )
		dMatches[i].m_pDynamic = (*pMatches)[i].m_pDynamic;

	m_uFetched++;
	return true;
}

//////////////////////////////////////////////////////////////////////////////////////////////////////////////////

class MatchCalc_c : public MatchProcessor_i
{
public:
	MatchCalc_c ( ISphMatchSorter * pSorter ) : m_pSorter ( pSorter ) {}

	void Process ( CSphMatch * pMatch ) override	{ m_pSorter->Push ( *pMatch ); }
	bool ProcessInRowIdOrder() const override		{ return false; }
	void Process ( VecTraits_T<CSphMatch *> & dMatches ) override
	{
		for ( auto & i : dMatches )
			Process(i);
	}

protected:
	ISphMatchSorter * m_pSorter = nullptr;
};


class MatchCalcGrouped_c : public MatchCalc_c
{
public:
	MatchCalcGrouped_c ( ISphMatchSorter * pSorter ) : MatchCalc_c ( pSorter ) {}

	void Process ( CSphMatch * pMatch ) final
	{
		m_pSorter->PushGrouped ( *pMatch, m_bFirst );
		m_bFirst = false;
	}

private:
	bool m_bFirst = true;
};


class StoredFetch_c : public MatchProcessor_i
{
public:
			StoredFetch_c ( const ISphSchema & tSorterSchema, const CSphIndex & tRightIndex, const CSphString & sRightIndexName, uint64_t uNullMask );

	void	Process ( CSphMatch * pMatch ) override;
	bool	ProcessInRowIdOrder() const override	{ return false; }
	void	Process ( VecTraits_T<CSphMatch *> & dMatches ) override;

	bool	HasFieldToFetch() const					{ return !m_dFieldToFetch.IsEmpty(); }

private:
	const ISphSchema &					m_tSorterSchema;
	const CSphIndex &					m_tRightIndex;
	CSphString							m_sRightIndexName;
	const CSphColumnInfo *				m_pId = nullptr;
	bool								m_bUuidDocid = false;
	const CSphColumnInfo *				m_pNullMaskAttr = nullptr;
	std::unique_ptr<DocstoreSession_c>	m_pSession;
	int64_t								m_iSessionUID = 0;
	IntVec_t							m_dFieldToFetch;
	CSphVector<CSphAttrLocator>			m_dAttrRemap;
	uint64_t							m_uNullMask = 0;

	void	CreateDocstoreSession();
	DocID_t	GetDocID ( const CSphMatch & tMatch ) const;
	void	SetupAttrRemap();
};


StoredFetch_c::StoredFetch_c ( const ISphSchema & tSorterSchema, const CSphIndex & tRightIndex, const CSphString & sRightIndexName, uint64_t uNullMask )
	: m_tSorterSchema ( tSorterSchema )
	, m_tRightIndex ( tRightIndex )
	, m_sRightIndexName ( sRightIndexName )
	, m_uNullMask ( uNullMask )
{
	CreateDocstoreSession();
	SetupAttrRemap();
}


void StoredFetch_c::Process ( CSphMatch * pMatch )
{
	assert ( !m_dFieldToFetch.IsEmpty() );
	assert(m_pId);

	// compare against a preset null mask that the join sorter uses
	bool bNull = m_pNullMaskAttr && pMatch->GetAttr ( m_pNullMaskAttr->m_tLocator )==(SphAttr_t)m_uNullMask;
	DocID_t tDocId = bNull ? 0 : GetDocID ( *pMatch );

	DocstoreDoc_t tDoc;
	if ( tDocId && m_tRightIndex.GetDoc ( tDoc, tDocId, &m_dFieldToFetch, m_iSessionUID, true ) )
	{
		ARRAY_FOREACH ( i, tDoc.m_dFields )
		{
			const CSphAttrLocator & tLoc = m_dAttrRemap[i];
			auto pPrev = (BYTE*)pMatch->GetAttr(tLoc);
			SafeDeleteArray(pPrev);

			pMatch->SetAttr ( tLoc, (SphAttr_t)tDoc.m_dFields[i].LeakData() );
		}
	}
	else
	{
		ARRAY_FOREACH ( i, tDoc.m_dFields )
		{
			auto pPrev = (BYTE*)pMatch->GetAttr ( m_dAttrRemap[i] );
			SafeDeleteArray(pPrev);
		}
	}
}


DocID_t StoredFetch_c::GetDocID ( const CSphMatch & tMatch ) const
{
	if ( !m_bUuidDocid )
		return tMatch.GetAttr ( m_pId->m_tLocator );

	// a UUID right table puts its public UUID into the joined id, not the internal DocID
	ByteBlob_t tUuid = sphUnpackPtrAttr ( (const BYTE *)tMatch.GetAttr ( m_pId->m_tLocator ) );
	if ( !tUuid.second )
		return 0;

	return m_tRightIndex.FindAliveUuidDocid ( sphGetUuidDocidKey ( B2S ( tUuid ) ) );
}


void StoredFetch_c::Process ( VecTraits_T<CSphMatch *> & dMatches )
{
	for ( auto & i : dMatches )
		Process(i);
}


void StoredFetch_c::CreateDocstoreSession()
{
	m_pSession = std::make_unique<DocstoreSession_c>();
	m_iSessionUID = m_pSession->GetUID();

	// spawn buffered readers for the current session
	m_tRightIndex.CreateReader(m_iSessionUID);
}


void StoredFetch_c::SetupAttrRemap()
{
	CSphString sAttrName;
	sAttrName.SetSprintf ( "%s.%s", m_sRightIndexName.cstr(), sphGetDocidName() );
	m_pId = m_tSorterSchema.GetAttr ( sAttrName.cstr() );
	assert(m_pId);

	const ISphSchema & tRightSchema = m_tRightIndex.GetMatchSchema();
	const CSphColumnInfo * pRightId = tRightSchema.GetAttr ( sphGetDocidName() );
	m_bUuidDocid = pRightId && pRightId->IsUuidLinkedDocid();
	for ( int i = 0; i < tRightSchema.GetFieldsCount(); i++ )
	{
		const CSphColumnInfo & tField = tRightSchema.GetField(i);
		if ( !( tField.m_uFieldFlags & CSphColumnInfo::FIELD_STORED ) )
			continue;

		CSphString sAttrName;
		sAttrName.SetSprintf ( "%s.%s", m_sRightIndexName.cstr(), tField.m_sName.cstr() );

		int iDocStoreFieldId = m_tRightIndex.GetFieldId ( tField.m_sName, DOCSTORE_TEXT );
		int iAttrId = m_tSorterSchema.GetAttrIndex ( sAttrName.cstr() );
		assert ( iDocStoreFieldId!=-1 && iAttrId!=-1 );

		m_dFieldToFetch.Add(iDocStoreFieldId);
		m_dAttrRemap.Add ( m_tSorterSchema.GetAttr(iAttrId).m_tLocator );
	}

	m_pNullMaskAttr = m_tSorterSchema.GetAttr ( GetNullMaskAttrName() );
}

//////////////////////////////////////////////////////////////////////////////////////////////////////////////////

class FilterEval_c
{
public:
	void				SetFilter ( std::unique_ptr<ISphFilter> & pFilter )	{ m_pFilter = std::move ( pFilter ); }
	void				SetBlobPool ( const BYTE * pBlobPool )				{ if ( m_pFilter ) m_pFilter->SetBlobStorage(pBlobPool); }
	void				SetColumnar ( columnar::Columnar_i * pColumnar )	{ if ( m_pFilter ) m_pFilter->SetColumnar(pColumnar); }
	FORCE_INLINE bool	Eval ( const CSphMatch & tMatch ) const				{ return m_pFilter ? m_pFilter->Eval(tMatch) : true; }

private:
	std::unique_ptr<ISphFilter>	m_pFilter;
};

//////////////////////////////////////////////////////////////////////////////////////////////////////////////////

class HybridTransformJoinRefresh_i : public ISphMatchSorter
{
public:
	virtual			~HybridTransformJoinRefresh_i() = default;
	virtual bool	RefreshAfterHybridTransform ( CSphString & sError ) = 0;
};

//////////////////////////////////////////////////////////////////////////////////////////////////////////////////

class JoinSorter_c : public HybridTransformJoinRefresh_i
{
public:
				JoinSorter_c ( const CSphIndex * pIndex, const CSphIndex * pJoinedIndex, const CSphQuery & tQuery, const CSphQuery & tJoinQueryOptions, const CSphString & sRightIndexSchemaName, std::shared_ptr<ISphMatchSorter> pSorter, bool bJoinedGroupSort, int iBatchSize );
				JoinSorter_c ( const CSphIndex * pIndex, const CSphIndex * pJoinedIndex, const VecTraits_T<const CSphQuery> & dQueries, const VecTraits_T<const CSphQuery> & dJoinQueryOptions, const CSphString & sRightIndexSchemaName, std::shared_ptr<ISphMatchSorter> pSorter, bool bJoinedGroupSort, int iBatchSize );

	bool		IsGroupby() const override											{ return m_pSorter->IsGroupby(); }
	void		SetState ( const CSphMatchComparatorState & tState ) override		{ m_pSorter->SetState(tState); }
	const		CSphMatchComparatorState & GetState() const override				{ return m_pSorter->GetState(); }
	void		SetGroupState ( const CSphMatchComparatorState & tState ) override	{ m_pSorter->SetGroupState(tState); }
	void		SetBlobPool ( const BYTE * pBlobPool ) override						{ SetBlobPoolImpl(pBlobPool); }
	void		SetColumnar ( columnar::Columnar_i * pColumnar ) override			{ SetColumnarImpl(pColumnar); }
	void		SetSchema ( ISphSchema * pSchema, bool bRemapCmp ) override;
	const ISphSchema *	GetSchema() const override									{ return m_pSorter->GetSchema(); }
	bool		Push ( const CSphMatch & tEntry ) override							{ return Push_T ( tEntry, [this]( const CSphMatch & tMatch ){ return m_pSorter->Push(tMatch); }, false ); }
	void		Push ( const VecTraits_T<const CSphMatch> & dMatches ) override;
	bool		PushGrouped ( const CSphMatch & tEntry, bool bNewSet ) override		{ return Push_T ( tEntry, [this,bNewSet]( const CSphMatch & tMatch ){ return m_pSorter->PushGrouped ( tMatch, bNewSet ); }, true ); }
	int			GetLength() override												{ return m_pSorter->GetLength(); }
	int64_t		GetTotalCount() const override;
	void		Finalize ( MatchProcessor_i & tProcessor, bool bCallProcessInResultSetOrder, bool bFinalizeMatches ) override { m_pSorter->Finalize ( tProcessor, bCallProcessInResultSetOrder, bFinalizeMatches ); }
	int			Flatten ( CSphMatch * pTo ) override								{ return m_pSorter->Flatten(pTo); }
	const CSphMatch * GetWorst() const override										{ return m_pSorter->GetWorst(); }
	bool		CanBeCloned() const override										{ return m_pSorter->CanBeCloned(); }
	ISphMatchSorter * Clone() const override;
	void		MoveTo ( ISphMatchSorter * pRhs, bool bCopyMeta ) override			{ m_pSorter->MoveTo ( ((JoinSorter_c *)pRhs)->m_pSorter.get(), bCopyMeta ); }
	void		CloneTo ( ISphMatchSorter * pTrg ) const override					{ m_pSorter->CloneTo(pTrg); }
	void		SetFilteredAttrs ( const sph::StringSet & hAttrs, bool bAddDocid ) override	{ m_pSorter->SetFilteredAttrs(hAttrs, bAddDocid); }
	void		TransformPooled2StandalonePtrs ( GetBlobPoolFromMatch_fn fnBlobPoolFromMatch, GetColumnarFromMatch_fn fnGetColumnarFromMatch, bool bFinalizeSorters ) override { m_pSorter->TransformPooled2StandalonePtrs(fnBlobPoolFromMatch, fnGetColumnarFromMatch, bFinalizeSorters); }
	void		SetRandom ( bool bRandom ) override									{ m_pSorter->SetRandom(bRandom); }
	bool		IsRandom() const override											{ return m_pSorter->IsRandom(); }
	int			GetMatchCapacity() const override									{ return m_pSorter->GetMatchCapacity(); }
	RowTagged_t	GetJustPushed() const override										{ return m_pSorter->GetJustPushed(); }
	VecTraits_T<RowTagged_t> GetJustPopped() const override							{ return m_pSorter->GetJustPopped(); }
	bool		IsCutoffDisabled() const override									{ return m_pSorter->IsCutoffDisabled(); }
	void		SetMerge ( bool bMerge ) override									{ m_pSorter->SetMerge(bMerge); }
	bool		IsPrecalc() const override											{ return false; }
	bool		IsJoin() const override												{ return true; }
	bool		FinalizeJoin ( CSphString & sError, CSphString & sWarning ) override;

	bool		GetErrorFlag() const												{ return m_bErrorFlag; }
	const CSphString & GetErrorMessage() const										{ return m_sErrorMessage; }
	bool		RefreshAfterHybridTransform ( CSphString & sError ) override;

protected:
	bool							m_bCanBatch = true;
	template <typename PUSH> bool	RunBatch ( PUSH && fnPush );

	template <typename PUSH> FORCE_INLINE bool Push_T ( const CSphMatch & tMatch, PUSH && fnPush, bool bGrouped );
	template <typename PUSH, typename MATCHES> FORCE_INLINE bool PushJoinedMatches ( const CSphMatch & tEntry, const MATCHES & dMatches, PUSH && fnPush, const BYTE * pBlobPool, columnar::Columnar_i *	pColumnar );
	template <typename PUSH> FORCE_INLINE bool PushLeftMatch ( const CSphMatch & tEntry, PUSH && fnPush, const BYTE * pBlobPool, columnar::Columnar_i *	pColumnar );

	virtual	bool RunFinalBatch();

	FORCE_INLINE void SetBlobPoolImpl ( const BYTE * pBlobPool );
	FORCE_INLINE void SetColumnarImpl ( columnar::Columnar_i * pColumnar );

private:
	struct JoinAttrNameRemap_t
	{
		CSphString	m_sFrom;
		StrVec_t	m_dTo;
	};

	struct JoinAttrRemap_t
	{
		CSphAttrLocator		m_tLocSrc;
		CSphAttrLocator		m_tLocDst;
		bool				m_bJsonRepack = false;
	};

	struct FilterRemap_t
	{
		int				m_iFilterId = -1;
		CSphAttrLocator	m_tLocator;
		CSphAttrLocator	m_tRightStandaloneLocator;
		bool			m_bBlob = false;
	};

	CSphQuery						m_tJoinQuerySettings;
	CSphQuery						m_tJoinQuery;
	std::unique_ptr<QueryParser_i>	m_pJoinQueryParser;
	const CSphIndex *				m_pIndex = nullptr;
	const CSphIndex *				m_pJoinedIndex = nullptr;
	const CSphQuery &				m_tQuery;
	VecTraits_T<const CSphQuery> 	m_dQueries;
	VecTraits_T<const CSphQuery> 	m_dJoinQueryOptions;
	CSphString						m_sRightIndexSchemaName;
	CSphVector<CSphFilterSettings>	m_dMixedFilters;
	FilterEval_c					m_tMixedFilter;
	CSphMatch						m_tMatch;
	std::shared_ptr<ISphMatchSorter> m_pSorter;
	std::shared_ptr<ISphMatchSorter> m_pOriginalSorter;
	std::unique_ptr<ISphMatchSorter> m_pRightSorter;
	std::unique_ptr<ISphSchema>		m_pRightSorterRsetSchema;
	const BYTE *					m_pBlobPool = nullptr;
	columnar::Columnar_i *			m_pColumnar = nullptr;
	const CSphColumnInfo *			m_pAttrNullBitmask = nullptr;
	CSphSwapVector<CSphMatch>		m_dMatches;
	CSphVector<JoinAttrNameRemap_t>	m_dAttrRemap;
	CSphVector<JoinAttrRemap_t>		m_dJoinRemap;
	bool							m_bNeedToSetupRemap = true;
	CSphVector<FilterRemap_t>		m_dFilterRemap;
	int								m_iDynamicSize = 0;
	bool							m_bFinalCalcOnly = false;
	const ISphSchema *				m_pSorterSchema = nullptr;
	CSphVector<ContextCalcItem_t>	m_dCalcPrefilter;
	CSphVector<ContextCalcItem_t>	m_dCalcPresort;
	CSphVector<ContextCalcItem_t>	m_dAggregates;
	IntVec_t						m_dCalcPrefilterPtrAttrs;
	IntVec_t						m_dCalcPresortPtrAttrs;
	bool							m_bSorterSchemaHasDataPtrs = false;

	MatchCache_c					m_tCache;

	std::unique_ptr<BYTE[]>			m_pNullMask;
	uint64_t						m_uNullMask = 0;

	bool							m_bErrorFlag = false;
	CSphString						m_sErrorMessage;
	CSphString						m_sWarning;

	int								m_iBatchSize = 0;
	int								m_iBatched = 0;
	CSphVector<SphAttr_t>			m_dJoinOnFilterValues;
	CSphVector<CSphString>			m_dJoinOnFilterStrings;
	CSphVector<SphAttr_t>			m_dBatchedFilterValues;
	CSphVector<CSphString>			m_dBatchedFilterStrings;
	CSphVector<CSphMatch *>			m_dMatchPtrs;
	IntVec_t						m_dRightMatchUseCount;
	OpenHashTableFastClear_T<uint64_t, IntVec_t> m_hRightMatches;

	IntVec_t						m_dIntFilters;
	IntVec_t						m_dStrFilters;

	struct BatchedMatches_t
	{
		CSphMatch				m_tMatch;
		uint64_t				m_uFilterHash = 0;
		const BYTE *			m_pBlobPool = nullptr; // each match potentially comes from a different chunk with different pools
		columnar::Columnar_i *	m_pColumnar = nullptr;
	};

	CSphFixedVector<BatchedMatches_t> m_dBatchedMatches;

	bool		SetupJoinQuery ( int iDynamicSize, CSphString & sError );
	bool		SetupJoinSorter ( CSphString & sError );
	void		SetupJoinAttrRemap();
	void		SetupDependentAttrCalc ( const IntVec_t & dJoinedAttrs );
	void		SetupSorterSchema();
	void		SetupNullMask();
	void		SetupAggregates();
	FORCE_INLINE uint64_t SetupJoinFilters ( const CSphMatch & tEntry );
	bool		SetupRightFilters ( CSphString & sError );
	bool		ValidateLeftTableNotPrefixedInFilters ( CSphString & sError );
	bool		SetupOnFilters ( CSphString & sError );
	bool		SetupOnValueFilters ( CSphString & sError );
	void		SetupRightStandaloneLocators();
	void		AddToAttrRemap ( const CSphString & sFrom, const CSphString & sTo );
	void		AddToJoinSelectList ( const CSphString & sExpr );
	void		AddToJoinSelectList ( const CSphString & sExpr, const CSphString & sAlias );
	void		AddToJoinSelectList ( const CSphString & sExpr, const CSphString & sAlias, const char * szRemapPrefix );
	void		AddToJoinSelectList ( const CSphString & sExpr, const CSphString & sAlias, int iSorterAttrId, bool bConvertJsonType=false );
	void		AddToJoinSelectListForced ( const CSphString & sJoinExpr, const CSphString & sJoinAlias );
	void		AddOnFilterToFilterTree ( int iFilterId );

	void		AddStarItemsToJoinSelectList();
	void		AddQueryItemsToJoinSelectList();
	void		AddGroupbyItemsToJoinSelectList();
	void		AddOrderbyItemsToJoinSelectList();
	void		AddRemappedStringItemsToJoinSelectList();
	void		AddExpressionItemsToJoinSelectList();
	void		AddDocidToJoinSelectList();
	void		AddWeightToJoinSelectList();
	void		AddBatchedFilterItemsToJoinSelectList();

	void		SetupJoinSelectList();
	void		IncreaseJoinedMaxMatches ( int iTotalCount );

	void		RepackJsonFieldAsStr ( const CSphMatch & tSrcMatch, const CSphAttrLocator & tLocSrc, const CSphAttrLocator & tLocDst );
	void		ProduceCacheSizeWarning ( CSphString & sWarning );
	void		PopulateStoredFields();

	CSphString	GetJoinedIndexName() const	{ return m_sRightIndexSchemaName.IsEmpty() ?  m_pJoinedIndex->GetName() : m_sRightIndexSchemaName; }

	FORCE_INLINE void AddToBatch ( const CSphMatch & tEntry, uint64_t uFilterHash );
	FORCE_INLINE bool IsBatchFull() const;
	void		SetupJoinFiltersBatch();
	void		ClearBatch();
	uint64_t	CalcRightFilterHash ( const CSphMatch & tEntry );
	int			DistributeRightMatches();
	void		CleanupUnusedRightMatches();

	template <typename MATCHES> void CleanupRightMatches ( MATCHES & dMatches );
	template <typename PUSH> void PushBatch ( PUSH && fnPush );
	bool		RunJoinedQuery ( int & iTotalCount );
	bool		RunJoinedQueryAndAdjustMaxMatches();

	template <typename PUSH, typename MATCHES>
	FORCE_INLINE bool AddToCacheAndPush ( const CSphMatch & tEntry, uint64_t uJoinOnFilterHash, PUSH && fnPush, MATCHES & dMatches, const BYTE * pBlobPool, columnar::Columnar_i *	pColumnar, bool bAddToCache );
};


JoinSorter_c::JoinSorter_c ( const CSphIndex * pIndex, const CSphIndex * pJoinedIndex, const CSphQuery & tQuery, const CSphQuery & tJoinQueryOptions, const CSphString & sRightIndexSchemaName, std::shared_ptr<ISphMatchSorter> pSorter, bool bJoinedGroupSort, int iBatchSize )
	: JoinSorter_c ( pIndex, pJoinedIndex, { &tQuery, 1 }, { &tJoinQueryOptions, 1 }, sRightIndexSchemaName, pSorter, bJoinedGroupSort, iBatchSize )
{}


JoinSorter_c::JoinSorter_c ( const CSphIndex * pIndex, const CSphIndex * pJoinedIndex, const VecTraits_T<const CSphQuery> & dQueries, const VecTraits_T<const CSphQuery> & dJoinQueryOptions, const CSphString & sRightIndexSchemaName, std::shared_ptr<ISphMatchSorter> pSorter, bool bJoinedGroupSort, int iBatchSize )
	: m_tJoinQuerySettings ( dJoinQueryOptions[0] )
	, m_pIndex ( pIndex )
	, m_pJoinedIndex ( pJoinedIndex )
	, m_tQuery ( dQueries.First() )
	, m_dQueries ( dQueries )
	, m_dJoinQueryOptions ( dJoinQueryOptions )
	, m_sRightIndexSchemaName ( sRightIndexSchemaName )
	, m_pSorter ( pSorter )
	, m_tCache ( GetJoinCacheSize(), iBatchSize )
	, m_iBatchSize ( iBatchSize )
	, m_hRightMatches ( iBatchSize )
	, m_dBatchedMatches ( iBatchSize )
{
	assert ( pIndex && pJoinedIndex && pSorter );

	const ISphSchema & tSorterSchema = *m_pSorter->GetSchema();
	bool bHaveAggregates = false;
	for ( int i = 0; i < tSorterSchema.GetAttrsCount(); i++ )
		bHaveAggregates |= tSorterSchema.GetAttr(i).m_eAggrFunc!=SPH_AGGR_NONE;

	CSphVector<std::pair<int,bool>> dRightFilters = FetchJoinRightTableFilters ( m_tQuery.m_dFilters, tSorterSchema, m_tQuery.m_sJoinIdx.cstr() );
	bool bDisableByImplicitGrouping = HasImplicitGrouping(m_tQuery) && m_tQuery.m_eJoinType!=JoinType_e::LEFT;
	m_bFinalCalcOnly = !pIndex->IsRT() && !bJoinedGroupSort && !bHaveAggregates && !dRightFilters.GetLength() && !NeedPostJoinFilterEvaluation ( m_tQuery, tSorterSchema ) && !pSorter->IsPrecalc() && !bDisableByImplicitGrouping;
	m_bErrorFlag = !SetupJoinQuery ( m_pSorter->GetSchema()->GetDynamicSize(), m_sErrorMessage );
	if ( m_bFinalCalcOnly || !m_iBatchSize )
		m_bCanBatch = false;
}


void JoinSorter_c::SetBlobPoolImpl ( const BYTE * pBlobPool )
{
	if ( m_pBlobPool==pBlobPool )
		return;

	m_pBlobPool = pBlobPool;
	m_pSorter->SetBlobPool(pBlobPool);
	m_tMixedFilter.SetBlobPool(pBlobPool);
}


void JoinSorter_c::SetColumnarImpl ( columnar::Columnar_i * pColumnar )
{
	if ( m_pColumnar==pColumnar )
		return;

	m_pColumnar = pColumnar;
	m_pSorter->SetColumnar(pColumnar);
	m_tMixedFilter.SetColumnar(pColumnar);
}


void JoinSorter_c::SetSchema ( ISphSchema * pSchema, bool bRemapCmp )
{
	m_pSorter->SetSchema ( pSchema, bRemapCmp );
	m_bErrorFlag = !SetupJoinQuery ( pSchema->GetDynamicSize(), m_sErrorMessage );
}


void JoinSorter_c::SetupSorterSchema()
{
	m_pSorterSchema = m_pSorter->GetSchema();
	assert ( m_pSorterSchema );
	m_pAttrNullBitmask = m_pSorterSchema->GetAttr ( GetNullMaskAttrName() );

	for ( int i = 0; i < m_pSorterSchema->GetAttrsCount(); i++ )
		m_bSorterSchemaHasDataPtrs |= m_pSorterSchema->GetAttr(i).IsDataPtr();
}


void JoinSorter_c::SetupNullMask()
{
	if ( !m_pAttrNullBitmask )
		return;

	if ( m_pAttrNullBitmask->m_eAttrType==SPH_ATTR_STRINGPTR )
	{
		int iNumJoinAttrs = 0;
		int iDynamic = 0;
		for ( int i = 0; i < m_pSorterSchema->GetAttrsCount(); i++ )
		{
			const auto & tAttr = m_pSorterSchema->GetAttr(i);
			if ( !tAttr.m_tLocator.m_bDynamic )
				continue;

			iDynamic++;
			if ( tAttr.IsJoined() )
				iNumJoinAttrs = Max ( iNumJoinAttrs, iDynamic );
		}

		BitVec_T<BYTE> tMask(iNumJoinAttrs);

		iDynamic = 0;
		for ( int i = 0; i < m_pSorterSchema->GetAttrsCount(); i++ )
		{
			const auto & tAttr = m_pSorterSchema->GetAttr(i);
			if ( !tAttr.m_tLocator.m_bDynamic )
				continue;

			if ( tAttr.IsJoined() )
				tMask.BitSet(iDynamic);

			iDynamic++;
		}

		m_pNullMask = std::unique_ptr<BYTE[]>( sphPackPtrAttr ( { tMask.Begin(), tMask.GetSizeBytes() } ) );
		m_uNullMask = (uint64_t)m_pNullMask.get();
		return;
	}

	// we keep null flags only for attributes with a dynamic locator
	// and these attributes need to be from the right table
	m_uNullMask = 0;
	int iDynamic = 0;
	for ( int i = 0; i < m_pSorterSchema->GetAttrsCount(); i++ )
	{
		const auto & tAttr = m_pSorterSchema->GetAttr(i);
		if ( !tAttr.m_tLocator.m_bDynamic )
			continue;

		if ( tAttr.IsJoined() )
			m_uNullMask |= 1ULL << iDynamic;

		iDynamic++;
	}
}


void JoinSorter_c::SetupAggregates()
{
	for ( int i = 0; i < m_pSorterSchema->GetAttrsCount(); i++ )
	{
		const auto & tAttr = m_pSorterSchema->GetAttr(i);
		if ( tAttr.m_eAggrFunc!=SPH_AGGR_NONE && tAttr.m_eStage==SPH_EVAL_SORTER && GetJoinAttrName ( tAttr.m_sName, GetJoinedIndexName(), *m_pSorterSchema ) )
			m_dAggregates.Add ( { tAttr.m_tLocator, tAttr.m_eAttrType, tAttr.m_pExpr } );
	}
}


bool JoinSorter_c::SetupJoinQuery ( int iDynamicSize, CSphString & sError )
{
	m_pAttrNullBitmask = nullptr;
	m_pNullMask.reset();
	m_uNullMask = 0;
	m_dFilterRemap.Reset();
	m_dIntFilters.Resize ( 0 );
	m_dStrFilters.Resize ( 0 );
	m_dJoinOnFilterValues.Resize ( 0 );
	m_dJoinOnFilterStrings.Resize ( 0 );
	m_dCalcPrefilter.Reset();
	m_dCalcPresort.Reset();
	m_dAggregates.Reset();
	m_dCalcPrefilterPtrAttrs.Resize ( 0 );
	m_dCalcPresortPtrAttrs.Resize ( 0 );
	m_tMixedFilter = FilterEval_c();
	m_bNeedToSetupRemap = true;
	m_bSorterSchemaHasDataPtrs = false;

	m_pJoinQueryParser = std::unique_ptr<QueryParser_i>( m_tQuery.m_pQueryParser->Clone() );

	m_tJoinQuery = m_tJoinQuerySettings;
	m_tJoinQuery.m_pQueryParser = m_pJoinQueryParser.get();
	m_tJoinQuery.m_eQueryType	= m_tQuery.m_eQueryType;
	m_tJoinQuery.m_iLimit		= m_tJoinQuery.m_iMaxMatches;
	m_tJoinQuery.m_iCutoff		= 0;
	m_tJoinQuery.m_sQuery = m_tJoinQuery.m_sRawQuery = m_tQuery.m_sJoinQuery;

	m_tMatch.ResetDynamic();
	m_tMatch.Reset ( iDynamicSize );

	SetupSorterSchema();
	SetupJoinSelectList();
	if ( !SetupRightFilters(sError) )	return false;
	if ( !SetupOnFilters(sError) )		return false;
	if ( !SetupOnValueFilters(sError) )	return false;

	AddBatchedFilterItemsToJoinSelectList();
	if ( !SetupJoinSorter(sError) )		return false;

	SetupNullMask();
	SetupAggregates();
	m_iDynamicSize = iDynamicSize;

	return true;
}


bool JoinSorter_c::RefreshAfterHybridTransform ( CSphString & sError )
{
	m_bErrorFlag = !SetupJoinQuery ( m_pSorter->GetSchema()->GetDynamicSize(), sError );
	if ( m_bErrorFlag )
		m_sErrorMessage = sError;

	return !m_bErrorFlag;
}


bool JoinSorter_c::SetupJoinSorter ( CSphString & sError )
{
	SphQueueSettings_t tQueueSettings ( m_pJoinedIndex->GetMatchSchema() );
	tQueueSettings.m_bComputeItems = true;
	tQueueSettings.m_iMaxMatches = m_tJoinQuery.m_iMaxMatches;

	SphQueueRes_t tRes;
	m_pRightSorter = std::unique_ptr<ISphMatchSorter> ( sphCreateQueue ( tQueueSettings, m_tJoinQuery, sError, tRes ) );
	if ( !m_pRightSorter )
		return false;

	m_pRightSorterRsetSchema = std::unique_ptr<ISphSchema> ( m_pRightSorter->GetSchema()->CloneMe() );
	assert(m_pRightSorterRsetSchema);

	return true;
}


void JoinSorter_c::SetupDependentAttrCalc ( const IntVec_t & dJoinedAttrs )
{
	// find expressions that depend on joined attrs
	for ( int i = 0; i < m_pSorterSchema->GetAttrsCount(); i++ )
	{
		const CSphColumnInfo & tAttr = m_pSorterSchema->GetAttr(i);
		if ( !tAttr.m_pExpr )
			continue;

		StrVec_t dDeps;
		dDeps.Add ( tAttr.m_sName );
		FetchAttrDependencies ( dDeps, *m_pSorterSchema );

		bool bFound = false;
		for ( auto iJoinedAttr : dJoinedAttrs )
			for ( const auto & sDep : dDeps )
				bFound |= m_pSorterSchema->GetAttr(iJoinedAttr).m_sName==sDep;

		if ( !bFound )
			continue;

		switch ( m_pSorterSchema->GetAttr(i).m_eStage )
		{
		case SPH_EVAL_PREFILTER:
			m_dCalcPrefilter.Add ( { tAttr.m_tLocator, tAttr.m_eAttrType, tAttr.m_pExpr } );
			if ( sphIsDataPtrAttr ( tAttr.m_eAttrType ) )
				m_dCalcPrefilterPtrAttrs.Add ( m_dCalcPrefilter.GetLength()-1 );
			break;

		case SPH_EVAL_PRESORT:
			m_dCalcPresort.Add ( { tAttr.m_tLocator, tAttr.m_eAttrType, tAttr.m_pExpr } );
			if ( sphIsDataPtrAttr ( tAttr.m_eAttrType ) )
				m_dCalcPresortPtrAttrs.Add ( m_dCalcPresort.GetLength()-1 );
			break;

		default:
			break;
		}
	}
}


void JoinSorter_c::SetupRightStandaloneLocators()
{
	if ( !m_bCanBatch )
		return;

	const ISphSchema * pRightSchema = m_pRightSorter.get()->GetSchema();

	for ( auto & tRemap : m_dFilterRemap )
	{
		auto & tFilter = m_tJoinQuery.m_dFilters[tRemap.m_iFilterId];
		CSphString sBatchedAttrName;
		sBatchedAttrName.SetSprintf ( "%s%s", GetBatchedItemPrefix(), tFilter.m_sAttrName.cstr() );	
		const CSphColumnInfo * pRightJoinOnAttr = pRightSchema->GetAttr ( sBatchedAttrName.cstr() );
		assert ( pRightJoinOnAttr );
		tRemap.m_tRightStandaloneLocator = pRightJoinOnAttr->m_tLocator;
	}
}


void JoinSorter_c::SetupJoinAttrRemap()
{
	m_dJoinRemap.Resize(0);

	IntVec_t dJoinedAttrs;
	auto * pSorterSchema = m_pSorter->GetSchema();
	auto * pJoinSorterSchema = m_pRightSorter->GetSchema();
	for ( int i = 0; i < pJoinSorterSchema->GetAttrsCount(); i++ )
	{
		auto & tAttrSrc = pJoinSorterSchema->GetAttr(i);
		const JoinAttrNameRemap_t * pFound = nullptr;
		for ( const auto & tRemap : m_dAttrRemap )
			if ( tRemap.m_sFrom==tAttrSrc.m_sName )
			{
				pFound = &tRemap;
				break;
			}

		if ( !pFound )
			continue;

		for ( const auto & sDstAttr : pFound->m_dTo )
		{
			int iDstAttr = pSorterSchema->GetAttrIndex ( sDstAttr.cstr() );
			assert ( iDstAttr>=0 );
			dJoinedAttrs.Add(iDstAttr);
			const CSphColumnInfo & tAttrDst = pSorterSchema->GetAttr(iDstAttr);
			// a filter calculated by the right query has the prefix too, but its value is a number
			bool bJsonRepack = tAttrDst.IsDataPtr() && ( tAttrDst.m_sName.Begins ( GetInternalJsonPrefix() ) || tAttrDst.m_sName.Begins ( GetInternalAttrPrefix() ) );
			m_dJoinRemap.Add ( { tAttrSrc.m_tLocator, tAttrDst.m_tLocator, bJsonRepack } );
		}
	}

	SetupDependentAttrCalc(dJoinedAttrs);
	SetupRightStandaloneLocators();
	m_bNeedToSetupRemap = false;
}


FORCE_INLINE void SetExprBlobPool ( const CSphVector<ContextCalcItem_t> & dItems, const BYTE * pBlobPool )
{
	for ( const auto & i : dItems )
		i.m_pExpr->Command ( SPH_EXPR_SET_BLOB_POOL, (void*)pBlobPool );
}

template <typename PUSH, typename MATCHES>
bool JoinSorter_c::PushJoinedMatches ( const CSphMatch & tEntry, const MATCHES & dMatches, PUSH && fnPush, const BYTE * pBlobPool, columnar::Columnar_i * pColumnar )
{
	SetExprBlobPool ( m_dCalcPrefilter, pBlobPool );
	SetExprBlobPool ( m_dCalcPresort, pBlobPool );
	SetExprBlobPool ( m_dAggregates, pBlobPool );

	if ( m_bCanBatch )
	{
		SetBlobPool(pBlobPool);
		SetColumnar(pColumnar);
	}

	bool bAnythingPushed = false;
	for ( auto & tMatchFromRset : dMatches )
	{
		memcpy ( m_tMatch.m_pDynamic, tEntry.m_pDynamic, m_iDynamicSize*sizeof(CSphRowitem) );
		for ( auto & i : m_dJoinRemap )
		{
			if ( i.m_bJsonRepack )
				RepackJsonFieldAsStr ( tMatchFromRset, i.m_tLocSrc, i.m_tLocDst );
			else
				m_tMatch.SetAttr ( i.m_tLocDst, tMatchFromRset.GetAttr ( i.m_tLocSrc ) );
		}

		CalcContextItems ( m_tMatch, m_dCalcPrefilter );

		if ( !m_tMixedFilter.Eval(m_tMatch) )
		{
			FreeDataPtrAttrs ( m_tMatch, m_dCalcPrefilter, m_dCalcPrefilterPtrAttrs );
			continue;
		}

		CalcContextItems ( m_tMatch, m_dCalcPresort );
		CalcContextItems ( m_tMatch, m_dAggregates );
		bAnythingPushed |= fnPush(m_tMatch);

		FreeDataPtrAttrs ( m_tMatch, m_dCalcPrefilter, m_dCalcPrefilterPtrAttrs );
		FreeDataPtrAttrs ( m_tMatch, m_dCalcPresort, m_dCalcPresortPtrAttrs );

		// clear repacked json
		for ( auto & i : m_dJoinRemap )
			if ( i.m_bJsonRepack )
			{
				auto pValue = (BYTE *)m_tMatch.GetAttr(i.m_tLocDst);
				SafeDeleteArray(pValue);
			}
	}

	return bAnythingPushed;
}

template <typename PUSH>
bool JoinSorter_c::PushLeftMatch ( const CSphMatch & tEntry, PUSH && fnPush, const BYTE * pBlobPool, columnar::Columnar_i *	pColumnar )
{
	// no matches with null values from right table if we have a MATCH() for the right table
	if ( !m_tQuery.m_sJoinQuery.IsEmpty() )
		return false;

	memcpy ( m_tMatch.m_pDynamic, tEntry.m_pDynamic, m_iDynamicSize*sizeof(CSphRowitem) );

	// set NULL bitmask
	assert(m_pAttrNullBitmask);
	m_tMatch.SetAttr ( m_pAttrNullBitmask->m_tLocator, m_uNullMask );

	if ( m_bCanBatch )
	{
		m_tMixedFilter.SetBlobPool(pBlobPool);
		m_tMixedFilter.SetColumnar(pColumnar);
	}

	if ( !m_tMixedFilter.Eval(m_tMatch) )
		return false;

	CalcContextItems ( m_tMatch, m_dAggregates );

	return fnPush(m_tMatch);
}


void JoinSorter_c::RepackJsonFieldAsStr ( const CSphMatch & tSrcMatch, const CSphAttrLocator & tLocSrc, const CSphAttrLocator & tLocDst )
{
	auto pValue = (BYTE *)m_tMatch.GetAttr(tLocDst);
	SafeDeleteArray(pValue);

	SphAttr_t tJsonFieldPtr = tSrcMatch.GetAttr(tLocSrc);
	if ( !tJsonFieldPtr )
		return;

	const BYTE * pVal = (BYTE *)tJsonFieldPtr;
	auto tBlob = sphUnpackPtrAttr(pVal);
	pVal = tBlob.first;
	ESphJsonType eJson = (ESphJsonType)*pVal++;
	CSphString sResult = FormatJsonAsSortStr ( pVal, eJson );
	int iStrLen = sResult.Length();
	BYTE * pData = nullptr;
	SphAttr_t uValue = (SphAttr_t) sphPackPtrAttr ( iStrLen, &pData );
	memcpy ( pData, sResult.cstr(), iStrLen );

	m_tMatch.SetAttr ( tLocDst, uValue );
}


void JoinSorter_c::AddToBatch ( const CSphMatch & tEntry, uint64_t uFilterHash )
{
	if ( m_dJoinOnFilterValues.GetLength() )
	{
		SphAttr_t * pBatched = m_dBatchedFilterValues.AddN ( m_dJoinOnFilterValues.GetLength() );
		memcpy ( pBatched, m_dJoinOnFilterValues.Begin(), m_dJoinOnFilterValues.GetLengthBytes() );
	}

	if ( m_dJoinOnFilterStrings.GetLength() )
	{
		int iNumStrings = m_dJoinOnFilterStrings.GetLength();
		CSphString * pBatched = m_dBatchedFilterStrings.AddN(iNumStrings);
		for ( int i = 0; i < iNumStrings; i++ )
			pBatched[i] = m_dJoinOnFilterStrings[i];
	}

	auto & tBatch = m_dBatchedMatches[m_iBatched++];
	m_pSorterSchema->CloneMatch ( tBatch.m_tMatch, tEntry );
	tBatch.m_uFilterHash = uFilterHash;
	tBatch.m_pBlobPool = m_pBlobPool;
	tBatch.m_pColumnar = m_pColumnar;
}


bool JoinSorter_c::IsBatchFull() const
{
	return m_iBatched>=m_iBatchSize;
}


void JoinSorter_c::SetupJoinFiltersBatch()
{
	ARRAY_FOREACH ( i, m_dFilterRemap )
	{
		const auto & tRemap = m_dFilterRemap[i];
		if ( tRemap.m_bBlob )
		{
			auto & dStrings = m_tJoinQuery.m_dFilters[tRemap.m_iFilterId].m_dStrings;
			dStrings.Resize(0);
			dStrings.Reserve(m_iBatched);
		}
		else
		{
			auto & dValues = m_tJoinQuery.m_dFilters[tRemap.m_iFilterId].m_dValues;
			dValues.Resize(0);
			dValues.Reserve(m_iBatched);
		}
	}

	int iNumIntFilters = m_dIntFilters.GetLength();
	ARRAY_FOREACH ( i, m_dBatchedFilterValues )
	{
		int iFilter = i % iNumIntFilters;
		const auto & tRemap = m_dFilterRemap[m_dIntFilters[iFilter]];
		assert ( !tRemap.m_bBlob );
		m_tJoinQuery.m_dFilters[tRemap.m_iFilterId].m_dValues.Add ( m_dBatchedFilterValues[i] );
	}

	int iNumStrFilters = m_dStrFilters.GetLength();
	ARRAY_FOREACH ( i, m_dBatchedFilterStrings )
	{
		int iFilter = i % iNumStrFilters;
		const auto & tRemap = m_dFilterRemap[m_dStrFilters[iFilter]];
		assert ( tRemap.m_bBlob );
		m_tJoinQuery.m_dFilters[tRemap.m_iFilterId].m_dStrings.Add ( m_dBatchedFilterStrings[i] );
	}

	ARRAY_FOREACH ( i, m_dIntFilters )
	{
		int iIntFilterId = m_dIntFilters[i];
		m_tJoinQuery.m_dFilters[m_dFilterRemap[iIntFilterId].m_iFilterId].m_dValues.Uniq();
	}

	ARRAY_FOREACH ( i, m_dStrFilters )
	{
		int iStrFilterId = m_dStrFilters[i];
		m_tJoinQuery.m_dFilters[m_dFilterRemap[iStrFilterId].m_iFilterId].m_dStrings.Uniq();
	}
}


static int GetIndexWeight ( const CSphQuery & tQuery, const CSphString & sIdxName )
{
	for ( const auto & i : tQuery.m_dIndexWeights )
		if ( i.first==sIdxName )
			return i.second;

	return 1;
}


bool JoinSorter_c::RunJoinedQuery ( int & iTotalCount )
{
	CSphQueryResultMeta tMeta;
	CSphQueryResult tQueryResult;
	tQueryResult.m_pMeta = &tMeta;

	// restore non-standalone schema
	// FIXME!!!! make a SetSchema that does not take ownership of the schema
	m_pRightSorter->SetSchema ( m_pRightSorterRsetSchema->CloneMe(), true );

	CSphMultiQueryArgs tArgs ( GetIndexWeight ( m_tJoinQuery, m_tQuery.m_sJoinIdx ) );
	tArgs.m_bUseSICache = true;

	ISphMatchSorter * pSorter = m_pRightSorter.get();
	if ( !m_pJoinedIndex->MultiQuery ( tQueryResult, m_tJoinQuery, { &pSorter, 1 }, tArgs ) )
	{
		m_bErrorFlag = true;
		m_sErrorMessage.SetSprintf ( "joined table %s: %s", GetJoinedIndexName().cstr(), tMeta.m_sError.cstr() );
		return false;
	}

	if ( m_sWarning.IsEmpty() && !tMeta.m_sWarning.IsEmpty() )
		m_sWarning = tMeta.m_sWarning;

	m_dMatches.Resize(0);

	// setup join attr remap, but do it only once
	// we can't do that before because we need to remap from the standalone schema and we get it only after the first query
	if ( m_bNeedToSetupRemap )
		SetupJoinAttrRemap();

	iTotalCount = pSorter->GetTotalCount();

	if ( pSorter->GetLength() )
	{
		int iCopied = pSorter->Flatten ( m_dMatches.AddN ( pSorter->GetLength() ) );
		m_dMatches.Resize(iCopied);
	}

	return true;
}

template <typename MATCHES>
void JoinSorter_c::CleanupRightMatches ( MATCHES & dMatches )
{
	const ISphSchema * pTransformedRightSchema = m_pRightSorter->GetSchema();
	for ( auto & i : dMatches )
	{
		pTransformedRightSchema->FreeDataPtrs(i);
		i.ResetDynamic();
	}
}


bool JoinSorter_c::RunJoinedQueryAndAdjustMaxMatches()
{
	while ( true )
	{
		int iTotalCount = 0;
		if ( !RunJoinedQuery(iTotalCount) )
			return false;

		bool bNeedToIncrease = m_dMatches.GetLength()==m_tJoinQuery.m_iMaxMatches && iTotalCount>m_tJoinQuery.m_iMaxMatches;
		if ( !bNeedToIncrease )
			break;

		CleanupRightMatches(m_dMatches);
		IncreaseJoinedMaxMatches(iTotalCount);
		if ( !SetupJoinSorter(m_sErrorMessage) )
		{
			m_bErrorFlag = true;
			return false;
		}
	}

	return true;
}

template <typename PUSH, typename MATCHES>
bool JoinSorter_c::AddToCacheAndPush ( const CSphMatch & tEntry, uint64_t uJoinOnFilterHash, PUSH && fnPush, MATCHES & dMatches, const BYTE * pBlobPool, columnar::Columnar_i *	pColumnar, bool bAddToCache )
{
	ISphMatchSorter * pSorter = m_pRightSorter.get();

	bool bInCache = !bAddToCache;
	if ( bAddToCache )
	{
		m_tCache.SetSchema ( pSorter->GetSchema() );
		bInCache = m_tCache.Add ( uJoinOnFilterHash, dMatches );
	}

	if constexpr ( !offsetof ( CSphMatch, m_pDynamic ) )
	{
		auto * pShiftedm_tMatch = reinterpret_cast<BYTE *> (&m_tMatch) + sizeof (CSphMatch::m_pDynamic);
		const auto * pShiftedtEntry = reinterpret_cast<const BYTE *> (&tEntry) + sizeof (CSphMatch::m_pDynamic);
		memcpy ( pShiftedm_tMatch, pShiftedtEntry, sizeof ( CSphMatch ) - sizeof (CSphMatch::m_pDynamic) );
	} else
	{
		CSphRowitem * pDynamic = m_tMatch.m_pDynamic;
		memcpy ( &m_tMatch, &tEntry, sizeof ( CSphMatch ) ); // warn about UB since CSphMatch is not trivially copyable
		m_tMatch.m_pDynamic = pDynamic;
	}

	bool bAnythingPushed = PushJoinedMatches ( tEntry, dMatches, fnPush, pBlobPool, pColumnar );

	if ( !dMatches.GetLength() && m_tQuery.m_eJoinType==JoinType_e::LEFT )
		bAnythingPushed = PushLeftMatch ( tEntry, fnPush, pBlobPool, pColumnar );

	if ( bInCache )
	{
		for ( auto & i : dMatches )
			i.m_pDynamic = nullptr;
	}
	else
		CleanupRightMatches(dMatches);

	return bAnythingPushed;
}


void JoinSorter_c::ClearBatch()
{
	if ( m_bSorterSchemaHasDataPtrs )
	{
		for ( int i = 0; i < m_iBatched; i++ )
			m_pSorterSchema->FreeDataPtrs ( m_dBatchedMatches[i].m_tMatch );
	}

	m_iBatched = 0;
	m_dBatchedFilterValues.Resize(0);
	m_dBatchedFilterStrings.Resize(0);
}


int JoinSorter_c::DistributeRightMatches()
{
	m_dRightMatchUseCount.Resize ( m_dMatches.GetLength() );
	m_dRightMatchUseCount.ZeroVec();
	m_hRightMatches.Clear();

	ARRAY_FOREACH ( iRightMatch, m_dMatches )
	{
		uint64_t uRightHash = CalcRightFilterHash ( m_dMatches[iRightMatch] );
		IntVec_t * pFound = m_hRightMatches.Find(uRightHash);
		if ( pFound )
			pFound->Add(iRightMatch);
		else
		{
			IntVec_t & tFound = m_hRightMatches.Acquire(uRightHash);
			tFound.Resize(0);
			tFound.Add(iRightMatch);
		}
	}

	int iMaxRightMatches = 0;
	for ( int iMatch = 0; iMatch < m_iBatched; iMatch++ )
	{
		auto & tLeftMatch = m_dBatchedMatches[iMatch];

		IntVec_t * pRightMatchVec = m_hRightMatches.Find(tLeftMatch.m_uFilterHash);
		if ( pRightMatchVec )
		{
			for ( auto iRightMatch : *pRightMatchVec )
				m_dRightMatchUseCount[iRightMatch]++;
		}

		iMaxRightMatches = Max ( iMaxRightMatches, pRightMatchVec ? pRightMatchVec->GetLength() : 0 );
	}

	return iMaxRightMatches;
}


void JoinSorter_c::CleanupUnusedRightMatches()
{
	const ISphSchema * pRightSchema = m_pRightSorter->GetSchema();
	ARRAY_FOREACH ( i, m_dMatches )
		if ( !m_dRightMatchUseCount[i] )
		{
			pRightSchema->FreeDataPtrs ( m_dMatches[i] );
			m_dMatches[i].ResetDynamic();
		}
}

template <typename PUSH>
void JoinSorter_c::PushBatch ( PUSH && fnPush )
{
	int iMaxRightMatches = DistributeRightMatches();
	CleanupUnusedRightMatches();

	const ISphSchema * pRightSchema = m_pRightSorter->GetSchema();
	CSphFixedVector<CSphMatch> dTmpMatchStorage {iMaxRightMatches};
	for ( int iMatch = 0; iMatch < m_iBatched; iMatch++ )
	{
		auto & tLeftMatch = m_dBatchedMatches[iMatch];

		int iTmpMatch = 0;
		m_dMatchPtrs.Resize(0);

		IntVec_t * pRightMatchIds = m_hRightMatches.Find ( tLeftMatch.m_uFilterHash );
		if ( pRightMatchIds )
			for ( auto iRightMatchId : (*pRightMatchIds) )
			{
				int & iUseCount = m_dRightMatchUseCount[iRightMatchId];
				assert ( iUseCount>0 );

				CSphMatch & tRightMatch = m_dMatches[iRightMatchId];
				if ( iUseCount>1 )
				{
					// need to clone match to place it into cache
					CSphMatch & tTmpMatch = dTmpMatchStorage[iTmpMatch++];
					pRightSchema->CloneMatch ( tTmpMatch, tRightMatch );
					m_dMatchPtrs.Add ( &tTmpMatch );
				}
				else
					m_dMatchPtrs.Add ( &tRightMatch ); // no need to clone, cache just takes ownership

				iUseCount--;
			}

		MatchPtrVec_c dMatchesToPush(m_dMatchPtrs);
		AddToCacheAndPush ( tLeftMatch.m_tMatch, tLeftMatch.m_uFilterHash, fnPush, dMatchesToPush, tLeftMatch.m_pBlobPool, tLeftMatch.m_pColumnar, true );
	}

#ifndef NDEBUG
	for ( auto & i : m_dMatches )
		assert ( !i.m_pDynamic );
#endif // !NDEBUG
}

template <typename PUSH>
bool JoinSorter_c::RunBatch ( PUSH && fnPush )
{
	if ( !m_iBatched )
		return true;

	SetupJoinFiltersBatch();
	if ( !RunJoinedQueryAndAdjustMaxMatches() )
		return false;

	PushBatch(fnPush);
	ClearBatch();

	return true;
}

template <typename PUSH>
bool JoinSorter_c::Push_T ( const CSphMatch & tEntry, PUSH && fnPush, bool bGrouped )
{
	if ( m_bFinalCalcOnly )
		return fnPush(tEntry);

	if ( m_bErrorFlag )
		return false;

	uint64_t uJoinOnFilterHash = SetupJoinFilters(tEntry);
	if ( m_tCache.Fetch ( uJoinOnFilterHash, m_dMatches ) )
		return AddToCacheAndPush ( tEntry, uJoinOnFilterHash, fnPush, m_dMatches, m_pBlobPool, m_pColumnar, false );

	if ( m_bCanBatch && !bGrouped )
	{
		AddToBatch ( tEntry, uJoinOnFilterHash );
		if ( IsBatchFull() )
			RunBatch(fnPush);

		return false; // always return false so that cutoff/implicit cutoff won't work
	}

	if ( !RunJoinedQueryAndAdjustMaxMatches() )
		return false;

	return AddToCacheAndPush ( tEntry, uJoinOnFilterHash, fnPush, m_dMatches, m_pBlobPool, m_pColumnar, true );
}


void JoinSorter_c::Push ( const VecTraits_T<const CSphMatch> & dMatches )
{
	for ( auto & i : dMatches )
		Push(i);
}


int64_t	JoinSorter_c::GetTotalCount() const
{
	assert ( !m_bCanBatch || !m_iBatched );
	return m_pSorter->GetTotalCount();
}


void JoinSorter_c::ProduceCacheSizeWarning ( CSphString & sWarning )
{
	if ( m_tCache.IsFull() )
		sWarning.SetSprintf ( "Join cache overflow detected; increase join_cache_size to improve performance" );
}


void JoinSorter_c::PopulateStoredFields()
{
	StoredFetch_c tCalc ( *m_pSorterSchema, *m_pJoinedIndex, m_sRightIndexSchemaName, m_uNullMask );
	if ( tCalc.HasFieldToFetch() )
		m_pSorter->Finalize ( tCalc, false, false );
}


ISphMatchSorter * JoinSorter_c::Clone() const
{
	ISphMatchSorter * pSourceSorter = m_pOriginalSorter ? m_pOriginalSorter.get() : m_pSorter.get();
	return new JoinSorter_c ( m_pIndex, m_pJoinedIndex, m_dQueries, m_dJoinQueryOptions, m_sRightIndexSchemaName, std::shared_ptr<ISphMatchSorter>( pSourceSorter->Clone() ), !m_bFinalCalcOnly, m_iBatchSize );
}


bool JoinSorter_c::RunFinalBatch()
{
	if ( !m_bCanBatch )
		return true;

	return RunBatch ( [this]( const CSphMatch & tMatch ) { return m_pSorter->Push(tMatch); } );
}


bool JoinSorter_c::FinalizeJoin ( CSphString & sError, CSphString & sWarning )
{
	sWarning = m_sWarning;

	if ( !RunFinalBatch() )
	{
		if ( m_bErrorFlag )
			sError = m_sErrorMessage;

		return false;
	}

	if ( !m_bFinalCalcOnly )
	{
		PopulateStoredFields();
		ProduceCacheSizeWarning(sWarning);
		if ( m_bErrorFlag )
		{
			sError = m_sErrorMessage;
			return false;
		}

		return true;
	}

	// keep the original underlying sorter in case other threads want to clone it
	assert ( !m_pOriginalSorter );
	m_pOriginalSorter = std::move(m_pSorter);

	// replace underlying sorter with a new one
	// and fill it with matches that we already have
	m_pSorter = std::unique_ptr<ISphMatchSorter> ( m_pOriginalSorter->Clone() );
	SetupSorterSchema();

	m_bFinalCalcOnly = false;
	if ( m_pOriginalSorter->IsGroupby() )
	{
		MatchCalcGrouped_c tCalc(this);
		m_pOriginalSorter->Finalize ( tCalc, false, false );
	}
	else
	{
		MatchCalc_c tCalc(this);
		m_pOriginalSorter->Finalize ( tCalc, false, false );
	}

	PopulateStoredFields();
	ProduceCacheSizeWarning(sWarning);

	if ( m_bErrorFlag )
	{
		sError = m_sErrorMessage;
		return false;
	}

	return true;
}


static void RemoveTableNamePrefix ( CSphString & sAttr, const CSphFilterSettings & tFilter, const CSphString & sPrefix )
{
	int iPrefixLen = sPrefix.Length();
	sAttr = tFilter.m_sAttrName.SubString ( iPrefixLen, tFilter.m_sAttrName.Length() - iPrefixLen );
}


bool JoinSorter_c::ValidateLeftTableNotPrefixedInFilters ( CSphString & sError )
{
	CSphString sLeftTableName = m_pIndex->GetName();
	CSphString sLeftPrefix;
	sLeftPrefix.SetSprintf ( "%s.", sLeftTableName.cstr() );
	ARRAY_FOREACH ( i, m_tQuery.m_dFilters )
	{
		auto & tFilter = m_tQuery.m_dFilters[i];
		const Str_t tColumn = GetFilterColumn ( tFilter.m_sAttrName );
		// Allow left table prefix: strip it so the rest of the pipeline sees bare attribute names
		if ( tColumn.second>sLeftPrefix.Length() && !strncmp ( tColumn.first, sLeftPrefix.cstr(), sLeftPrefix.Length() ) )
			CutFilterColumn ( tFilter.m_sAttrName, sLeftPrefix.Length() );
	}

	return true;
}


bool JoinSorter_c::SetupRightFilters ( CSphString & sError )
{
	m_tJoinQuery.m_dFilters.Resize(0);

	if ( !ValidateLeftTableNotPrefixedInFilters(sError) )
		return false;

	if ( NeedPostJoinFilterEvaluation ( m_tQuery, *m_pSorterSchema ) )
	{
		m_dMixedFilters = m_tQuery.m_dFilters;
		for ( auto & tFilter : m_dMixedFilters )
			if ( IsCalculatedByRightQuery ( tFilter, *m_pSorterSchema, GetJoinedIndexName() ) )
			{
				// true when the value is not 0
				tFilter.m_sAttrName = GetCalculatedFilterAttr ( tFilter );
				tFilter.m_eType = SPH_FILTER_VALUES;
				tFilter.m_dValues.Add ( 0 );
				tFilter.m_bExclude = !tFilter.m_bExclude;
			}

		// all filters stay in the left query; evaluated post-join
		CreateFilterContext_t tCtx;
		tCtx.m_pFilters		= &m_dMixedFilters;
		tCtx.m_pFilterTree	= &m_tQuery.m_dFilterTree;
		tCtx.m_pMatchSchema	= m_pSorterSchema;
		tCtx.m_pIndexSchema	= &m_pIndex->GetMatchSchema();
		tCtx.m_bScan		= m_tQuery.m_sQuery.IsEmpty();
		tCtx.m_sJoinIdx		= GetJoinedIndexName();
		tCtx.m_sJoinIdxLeft	= m_pIndex->GetName();
		tCtx.m_eJoinType	= m_tQuery.m_eJoinType;
		if ( !sphCreateFilters ( tCtx, sError, sError ) )
		{
			sError.SetSprintf ( "failed to create query filters: %s", sError.cstr() );
			return false;
		}

		// post-join, weight is already computed, so weight filters go here too
		std::unique_ptr<ISphFilter> pFilter = sphJoinFilters ( std::move ( tCtx.m_pFilter ), std::move ( tCtx.m_pWeightFilter ) );
		m_tMixedFilter.SetFilter ( pFilter );
		return true;
	}

	// we have 2 options if we have a filter tree: either it is completely in the left query or completely in the right query
	// otherwise NeedPostJoinFilterEvaluation() would return true
	CSphVector<std::pair<int,bool>> dRightFilters = FetchJoinRightTableFilters ( m_tQuery.m_dFilters, *m_pSorterSchema, GetJoinedIndexName().cstr() );
	if ( dRightFilters.GetLength() )
		m_tJoinQuery.m_dFilterTree = m_tQuery.m_dFilterTree;

	CSphString sPrefix;
	sPrefix.SetSprintf ( "%s.", GetJoinedIndexName().cstr() );

	ARRAY_FOREACH ( i, dRightFilters )
	{
		const auto & tFilter = m_tQuery.m_dFilters[dRightFilters[i].first];
		m_tJoinQuery.m_dFilters.Add(tFilter);
		if ( dRightFilters[i].second )
		{
			CSphString & sAttr = m_tJoinQuery.m_dFilters.Last().m_sAttrName;
			if ( tFilter.m_eType==SPH_FILTER_EXPRESSION )
				GetJoinAttrName ( tFilter.m_sAttrName, GetJoinedIndexName(), *m_pSorterSchema, &sAttr, false );
			else
				RemoveTableNamePrefix ( sAttr, tFilter, sPrefix );
		}
	}

	return true;
}


void JoinSorter_c::AddOnFilterToFilterTree ( int iFilterId )
{
	if ( !m_tJoinQuery.m_dFilterTree.GetLength() )
		return;

	int iRootNodeId = m_tJoinQuery.m_dFilterTree.GetLength()-1;
	FilterTreeItem_t & tFilter = m_tJoinQuery.m_dFilterTree.Add();
	tFilter.m_iFilterItem = iFilterId;

	int iFilterNodeId = m_tJoinQuery.m_dFilterTree.GetLength()-1;
	FilterTreeItem_t & tAnd = m_tJoinQuery.m_dFilterTree.Add();
	tAnd.m_iLeft = iRootNodeId;
	tAnd.m_iRight = iFilterNodeId;
}


bool JoinSorter_c::SetupOnFilters ( CSphString & sError )
{
	for ( auto & tOnFilter : m_tQuery.m_dOnFilters )
	{
		CSphFilterSettings & tFilter = m_tJoinQuery.m_dFilters.Add();
		tFilter.m_dValues.Resize(0);
		tFilter.m_dStrings.Resize(0);

		CSphString sAttrIdx1 = tOnFilter.m_sAttr1;
		CSphString sAttrIdx2 = tOnFilter.m_sAttr2;
		CSphString sIdx1 = tOnFilter.m_sIdx1;
		CSphString sIdx2 = tOnFilter.m_sIdx2;

		if ( tOnFilter.m_sIdx1==m_pJoinedIndex->GetName() )
		{
			assert ( tOnFilter.m_sIdx2==m_pIndex->GetName() );
			Swap ( sAttrIdx1, sAttrIdx2 );
			Swap ( sIdx1, sIdx2 );
		}

		// FIXME! handle compound names for left table (e.g. 'table1.id')
		const ISphSchema & tLeftSchema = *m_pSorter->GetSchema();
		const CSphColumnInfo * pAttr1 = tLeftSchema.GetAttr ( sAttrIdx1.cstr() );
		if ( sAttrIdx1==sphGetDocidName() )
		{
			const CSphColumnInfo * pUuid = tLeftSchema.GetAttr ( sphGetUuidDocidName() );
			assert ( !pUuid || pUuid->m_eAttrType==SPH_ATTR_STRING || pUuid->m_eAttrType==SPH_ATTR_STRINGPTR );
			if ( pUuid )
				pAttr1 = pUuid;
		}
		assert(pAttr1);

		// maybe it is a stored field?
		if ( pAttr1->m_eAttrType==SPH_ATTR_STRINGPTR && pAttr1->m_eStage==SPH_EVAL_POSTLIMIT )
		{
			sError.SetSprintf ( "Unable to perform join on a stored field '%s.%s'", sIdx1.cstr(), pAttr1->m_sName.cstr() );
			return false;
		}

		const CSphSchema & tRightSchema = m_pJoinedIndex->GetMatchSchema();
		const CSphColumnInfo * pAttr2 = tRightSchema.GetAttr ( sAttrIdx2.cstr() );
		if ( pAttr2 && pAttr2->IsUuidLinkedDocid() )
		{
			pAttr2 = tRightSchema.GetAttr ( sphGetUuidDocidName() );
			assert ( pAttr2 && ( pAttr2->m_eAttrType==SPH_ATTR_STRING || pAttr2->m_eAttrType==SPH_ATTR_STRINGPTR ) );
		}
		if ( pAttr2 && pAttr2->m_eAttrType==SPH_ATTR_STRINGPTR && pAttr2->m_eStage==SPH_EVAL_POSTLIMIT )
		{
			sError.SetSprintf ( "Unable to perform join on a stored field '%s.%s'", sIdx2.cstr(), pAttr2->m_sName.cstr() );
			return false;
		}

		if ( !pAttr2 && !sphJsonNameSplit ( sAttrIdx2.cstr() ) )
		{
			sError.SetSprintf ( "joined table %s: unknown column: %s", sIdx2.cstr(), sAttrIdx2.cstr() );
			return false;
		}

		bool bStringFilter = pAttr1->m_eAttrType==SPH_ATTR_STRING || pAttr1->m_eAttrType==SPH_ATTR_STRINGPTR;

		tFilter.m_sAttrName = sAttrIdx2;
		tFilter.m_eType		= bStringFilter ? SPH_FILTER_STRING_LIST : SPH_FILTER_VALUES;

		int iFilterId = m_tJoinQuery.m_dFilters.GetLength()-1;
		m_dFilterRemap.Add ( { iFilterId, pAttr1->m_tLocator, {}, bStringFilter } );

		if ( bStringFilter )
		{
			tFilter.m_dStrings.Resize(1);
			m_dStrFilters.Add ( m_dFilterRemap.GetLength()-1 );
		}
		else
		{
			tFilter.m_dValues.Resize(1);
			m_dIntFilters.Add ( m_dFilterRemap.GetLength()-1 );
		}

		AddOnFilterToFilterTree(iFilterId);
	}

	m_dJoinOnFilterValues.Resize ( m_dIntFilters.GetLength() );
	m_dJoinOnFilterStrings.Resize ( m_dStrFilters.GetLength() );

	return true;
}


bool JoinSorter_c::SetupOnValueFilters ( CSphString & sError )
{
	for ( auto & tOnFilter : m_tQuery.m_dOnValueFilters )
	{
		CSphFilterSettings & tFilter = m_tJoinQuery.m_dFilters.Add();
		tFilter = tOnFilter;

		const Str_t tColumn = GetFilterColumn ( tFilter.m_sAttrName );
		CSphString sTable, sAttr;
		if ( !SplitJoinedAttrName ( CSphString ( tColumn ), sTable, sAttr, &sError ) )
			return false;

		if ( sTable.ToLower()!=m_tQuery.m_sJoinIdx )
		{
			sError = "Only right table attributes allowed in JOIN ON clause filters";
			return false;
		}

		CutFilterColumn ( tFilter.m_sAttrName, tColumn.second-sAttr.Length() );

		int iFilterId = m_tJoinQuery.m_dFilters.GetLength()-1;
		AddOnFilterToFilterTree(iFilterId);
	}

	return true;
}


uint64_t JoinSorter_c::CalcRightFilterHash ( const CSphMatch & tEntry )
{
	uint64_t uHash = 0;
	for ( auto & tRemap : m_dFilterRemap )
	{
		if ( tRemap.m_bBlob )
		{
			ByteBlob_t tBlob = tEntry.FetchAttrData ( tRemap.m_tRightStandaloneLocator, nullptr );
			uHash = HashWithSeed ( tBlob.first, tBlob.second, uHash );
		}
		else
		{
			SphAttr_t tValue = tEntry.GetAttr ( tRemap.m_tRightStandaloneLocator );
			uHash = HashWithSeed ( &tValue, sizeof(tValue), uHash );
		}
	}

	return uHash;
}


uint64_t JoinSorter_c::SetupJoinFilters ( const CSphMatch & tEntry )
{
	uint64_t uHash = 0;
	int iIntFilter = 0;
	int iStrFilter = 0;
	ARRAY_FOREACH ( i, m_dFilterRemap )
	{
		const auto & tRemap = m_dFilterRemap[i];
		auto & tFilter = m_tJoinQuery.m_dFilters[tRemap.m_iFilterId];
		if ( tRemap.m_bBlob )
		{
			ByteBlob_t tBlob = tEntry.FetchAttrData ( tRemap.m_tLocator, m_pBlobPool );
			tFilter.m_dStrings[0] = CSphString ( (const char*)tBlob.first, tBlob.second );
			if ( m_bCanBatch )
				m_dJoinOnFilterStrings[iStrFilter++] = tFilter.m_dStrings[0];

			uHash = HashWithSeed ( tBlob.first, tBlob.second, uHash );
		}
		else
		{
			SphAttr_t tValue = tEntry.GetAttr ( tRemap.m_tLocator );
			tFilter.m_dValues[0] = tValue;
			if ( m_bCanBatch )
				m_dJoinOnFilterValues[iIntFilter++] = tValue;

			uHash = HashWithSeed ( &tValue, sizeof(tValue), uHash );
		}
	}

	return uHash;
}


void JoinSorter_c::AddToAttrRemap ( const CSphString & sFrom, const CSphString & sTo )
{
	for ( auto & i : m_dAttrRemap )
		if ( i.m_sFrom==sFrom )
		{
			for ( const auto & j : i.m_dTo )
				if ( j==sTo )
					return;

			i.m_dTo.Add(sTo);
			return;
		}

	JoinAttrNameRemap_t & tNew = m_dAttrRemap.Add();
	tNew.m_sFrom = sFrom;
	tNew.m_dTo.Add(sTo);
}


static CSphString AddJsonTypeConversion ( const CSphString & sExpr, ESphAttr eAttr )
{
	CSphString sRes;
	switch ( eAttr )
	{
	case SPH_ATTR_STRING:
	case SPH_ATTR_STRINGPTR:
		sRes.SetSprintf ( "to_string(%s)", sExpr.cstr() );
		break;

	case SPH_ATTR_FLOAT:
		sRes.SetSprintf ( "double(%s)", sExpr.cstr() );
		break;

	default:
		sRes.SetSprintf ( "bigint(%s)", sExpr.cstr() );
		break;
	}

	return sRes;
}


void JoinSorter_c::AddToJoinSelectListForced ( const CSphString & sJoinExpr, const CSphString & sJoinAlias )
{
	// don't add duplicates to select list items
	for ( const auto & i : m_tJoinQuery.m_dItems )
		if ( i.m_sExpr==sJoinExpr && i.m_sAlias==sJoinAlias )
			return;

	auto & tItem = m_tJoinQuery.m_dItems.Add();
	tItem.m_sExpr = sJoinExpr;
	tItem.m_sAlias = sJoinAlias;
}


void JoinSorter_c::AddToJoinSelectList ( const CSphString & sExpr, const CSphString & sAlias, int iSorterAttrId, bool bConvertJsonType )
{
	if ( iSorterAttrId==-1 )
		return;

	if ( sExpr=="*" || sAlias=="*" )
		return;

	CSphString sJoinExpr;
	if ( !GetJoinAttrName ( sExpr, GetJoinedIndexName(), *m_pSorterSchema, &sJoinExpr ) )
		return;

	const CSphColumnInfo & tSorterAttr = m_pSorterSchema->GetAttr(iSorterAttrId);
	if ( bConvertJsonType )
		sJoinExpr = AddJsonTypeConversion ( sJoinExpr, tSorterAttr.m_eAttrType );

	CSphString sJoinAlias = sExpr==sAlias ? sJoinExpr : sAlias;
	// The right-hand queue keeps the numeric id under its physical name.
	// Map a public UUID projection from its UUID slot, never from that BIGINT.
	if ( sJoinExpr==sphGetDocidName() && sJoinAlias==sphGetDocidName()
		&& m_pJoinedIndex->GetMatchSchema().GetAttr ( sphGetUuidDocidName() ) )
		sJoinAlias = sphGetUuidDocidName();

	AddToAttrRemap ( sJoinAlias, tSorterAttr.m_sName );
	AddToJoinSelectListForced ( sJoinExpr, sJoinAlias );
}


void JoinSorter_c::AddToJoinSelectList ( const CSphString & sExpr, const CSphString & sAlias )
{
	int iSorterAttrId1 = m_pSorterSchema->GetAttrIndex ( sExpr.cstr() );
	if ( iSorterAttrId1!=-1 )
		AddToJoinSelectList ( sExpr, sAlias, iSorterAttrId1 );

	int iSorterAttrId2 = m_pSorterSchema->GetAttrIndex ( sAlias.cstr() );
	if ( iSorterAttrId2!=-1 && iSorterAttrId2!=iSorterAttrId1 )
			AddToJoinSelectList ( sExpr, sAlias, iSorterAttrId2 );
}


void JoinSorter_c::AddToJoinSelectList ( const CSphString & sExpr )
{
	AddToJoinSelectList ( sExpr, sExpr, m_pSorterSchema->GetAttrIndex ( sExpr.cstr() ), true );
}


void JoinSorter_c::AddToJoinSelectList ( const CSphString & sExpr, const CSphString & sAlias, const char * szRemapPrefix )
{
	// maybe it's a JSON attr?
	if ( !sphJsonNameSplit ( sExpr.cstr(), GetJoinedIndexName().cstr() ) )
		return;

	// try remapped groupby json attr
	CSphString sRemapped;
	sRemapped.SetSprintf ( "%s%s", szRemapPrefix, sExpr.cstr() );
	AddToJoinSelectList ( sExpr, sAlias, m_pSorterSchema->GetAttrIndex ( sRemapped.cstr() ) );
}


void JoinSorter_c::AddStarItemsToJoinSelectList()
{
	const CSphSchema & tJoinedSchema = m_pJoinedIndex->GetMatchSchema();
	bool bHaveStar = m_tQuery.m_dItems.any_of ( []( const CSphQueryItem & tItem ) { return tItem.m_sExpr=="*" || tItem.m_sAlias=="*"; } );
	if ( !bHaveStar )
		return;

	const CSphColumnInfo * pUuidDocid = tJoinedSchema.GetAttr ( sphGetUuidDocidName() );
	assert ( !pUuidDocid || pUuidDocid->m_eAttrType==SPH_ATTR_STRING || pUuidDocid->m_eAttrType==SPH_ATTR_STRINGPTR );
	for ( int i = 0; i < tJoinedSchema.GetAttrsCount(); i++ )
	{
		auto & tAttr = tJoinedSchema.GetAttr(i);
		if ( tAttr.IsUuidLinkedDocid() )
		{
			assert ( tAttr.m_sName==sphGetDocidName() );
			continue;
		}

		bool bUuidDocid = pUuidDocid==&tAttr;
		if ( sphIsInternalAttr(tAttr) && !bUuidDocid )
			continue;

		const char * szAttrName = bUuidDocid ? sphGetDocidName() : tAttr.m_sName.cstr();
		CSphString sAttrName;
		sAttrName.SetSprintf ( "%s.%s", GetJoinedIndexName().cstr(), szAttrName );
		AddToJoinSelectList ( sAttrName, sAttrName );
	}
}


void JoinSorter_c::AddQueryItemsToJoinSelectList()
{
	for ( const auto & i : m_tQuery.m_dItems )
		AddToJoinSelectList ( i.m_sExpr, i.m_sAlias );
}


void JoinSorter_c::AddGroupbyItemsToJoinSelectList()
{
	for ( const auto & tQuery : m_dQueries )
	{
		if ( !tQuery.m_sGroupBy.IsEmpty() )
		{
			StrVec_t dGroupby = ParseGroupBy ( tQuery.m_sGroupBy );
			for ( const auto & i : dGroupby )
			{
				AddToJoinSelectList ( i, i );
				AddToJoinSelectList ( i, i, GetInternalJsonPrefix() );	// try to add as json attr
			}
		}

		if ( !tQuery.m_sGroupDistinct.IsEmpty() )
			AddToJoinSelectList ( tQuery.m_sGroupDistinct, tQuery.m_sGroupDistinct );
	}
}


void JoinSorter_c::AddOrderbyItemsToJoinSelectList()
{
	for ( const auto & tQuery : m_dQueries )
	{
		if ( tQuery.m_sSortBy.IsEmpty() )
			continue;

		ESphSortFunc eFunc = FUNC_REL_DESC;
		CSphMatchComparatorState tState;
		CSphVector<ExtraSortExpr_t> dExtraExprs;
		CSphString sError;
		ESortClauseParseResult eRes = sphParseSortClause ( tQuery, tQuery.m_sSortBy.cstr(), *m_pSorterSchema, eFunc, tState, dExtraExprs, nullptr, sError );
		if ( eRes!=SORT_CLAUSE_OK )
			continue;

		for ( auto iAttr : tState.m_dAttrs )
			if ( iAttr!=-1 )
			{
				const auto & tAttr = m_pSorterSchema->GetAttr(iAttr);
				AddToJoinSelectList ( tAttr.m_sName, tAttr.m_sName );
			}
	}
}


void JoinSorter_c::AddRemappedStringItemsToJoinSelectList()
{
	auto * pSorterSchema = m_pSorter->GetSchema();
	assert(pSorterSchema);
	for ( int i = 0; i < pSorterSchema->GetAttrsCount(); i++ )
	{
		auto & tAttr = pSorterSchema->GetAttr(i);
		if ( sphIsInternalAttr(tAttr) )
			continue;

		CSphString sName = tAttr.m_sName;
		if ( IsSortStringInternal ( sName.cstr() ) )
		{
			int iPrefixLen = strlen ( GetInternalAttrPrefix() );
			CSphString sJoinedAttrName = sName.cstr()+iPrefixLen;
			AddToJoinSelectList ( sJoinedAttrName, sJoinedAttrName, GetInternalAttrPrefix() );
		}

		if ( IsSortJsonInternal ( sName.cstr() ) )
		{
			int iPrefixLen = strlen ( GetInternalJsonPrefix() );
			CSphString sJoinedAttrName = sName.cstr()+iPrefixLen;
			AddToJoinSelectList ( sJoinedAttrName, sJoinedAttrName, GetInternalJsonPrefix() );
		}
	}
}


void JoinSorter_c::AddExpressionItemsToJoinSelectList()
{
	// find JSON/columnar attrs present in filters and add them to select list (only when all filters are moved to the left query)
	if ( !NeedPostJoinFilterEvaluation ( m_tQuery, *m_pSorterSchema ) )
		return;

	const CSphSchema & tJoinedSchema = m_pJoinedIndex->GetMatchSchema();
	for ( const auto & i : m_tQuery.m_dFilters )
	{
		if ( IsCalculatedByRightQuery ( i, *m_pSorterSchema, GetJoinedIndexName() ) )
		{
			AddToJoinSelectList ( i.m_sAttrName, i.m_sAttrName, m_pSorterSchema->GetAttrIndex ( GetCalculatedFilterAttr(i).cstr() ) );
			continue;
		}

		StrVec_t dDeps;
		if ( ClassifyJoinExpressionFilter ( i, *m_pSorterSchema, GetJoinedIndexName(), &dDeps )!=JoinExpressionFilter_e::NONE )
		{
			for ( const auto & sDep : dDeps )
			{
				const CSphColumnInfo * pAttr = m_pSorterSchema->GetAttr ( sDep.cstr() );
				if ( pAttr && pAttr->IsJoined() )
					AddToJoinSelectList ( sDep, sDep );
			}
			continue;
		}

		bool bIndexPrefix = false;
		if ( sphJsonNameSplit ( i.m_sAttrName.cstr(), GetJoinedIndexName().cstr(), nullptr, &bIndexPrefix ) )
		{
			if ( bIndexPrefix )
				AddToJoinSelectList ( i.m_sAttrName );

			continue;
		}

		CSphString sJoinedAttr;
		if ( GetJoinAttrName ( i.m_sAttrName, GetJoinedIndexName(), *m_pSorterSchema, &sJoinedAttr ) )
		{
			const CSphColumnInfo * pAttr = tJoinedSchema.GetAttr ( sJoinedAttr.cstr() );
			if ( pAttr )
				AddToJoinSelectList ( i.m_sAttrName, i.m_sAttrName );
		}		
	}
}


void JoinSorter_c::AddDocidToJoinSelectList()
{
	// fetch docid; we need it for docstore queries
	CSphString sId;
	sId.SetSprintf ( "%s.%s", GetJoinedIndexName().cstr(), sphGetDocidName() );
	AddToJoinSelectList ( sId, sId );
}


void JoinSorter_c::AddWeightToJoinSelectList()
{
	if ( m_tJoinQuery.m_sQuery.IsEmpty() )
		return;

	CSphString sId;
	sId.SetSprintf ( "%s.weight()", GetJoinedIndexName().cstr());
	AddToJoinSelectList ( sId, sId );
}


void JoinSorter_c::AddBatchedFilterItemsToJoinSelectList()
{
	if ( !m_bCanBatch )
		return;

	for ( auto & i : m_tJoinQuery.m_dFilters )
	{
		// only ON filters read these items back, and they are never expressions
		if ( i.m_eType==SPH_FILTER_EXPRESSION )
			continue;

		CSphString sAttr;
		sAttr.SetSprintf ( "%s.%s", GetJoinedIndexName().cstr(), i.m_sAttrName.cstr() );

		CSphString sJoinExpr;
		if ( !GetJoinAttrName ( sAttr, GetJoinedIndexName(), *m_pSorterSchema, &sJoinExpr ) )
			continue;

		CSphString sJoinAlias;
		sJoinAlias.SetSprintf ( "%s%s", GetBatchedItemPrefix(), sJoinExpr.cstr() );
		if ( sphJsonNameSplit ( sJoinExpr.cstr() ) )
		{
			ESphAttr eAttr = ( i.m_eType==SPH_FILTER_STRING || i.m_eType==SPH_FILTER_STRING_LIST ) ? SPH_ATTR_STRINGPTR : SPH_ATTR_BIGINT;
			sJoinExpr = AddJsonTypeConversion ( sJoinExpr, eAttr );
		}

		AddToJoinSelectListForced ( sJoinExpr, sJoinAlias );
	}
}


void JoinSorter_c::SetupJoinSelectList()
{
	m_tJoinQuery.m_dItems.Resize(0);
	m_dAttrRemap.Reset();

	AddStarItemsToJoinSelectList();
	AddQueryItemsToJoinSelectList();
	AddGroupbyItemsToJoinSelectList();
	AddOrderbyItemsToJoinSelectList();
	AddRemappedStringItemsToJoinSelectList();
	AddExpressionItemsToJoinSelectList();
	AddDocidToJoinSelectList();
	AddWeightToJoinSelectList();
}


void JoinSorter_c::IncreaseJoinedMaxMatches ( int iTotalCount )
{
	int64_t iNewLimit = sph::DefaultRelimit::Relimit ( m_tJoinQuery.m_iMaxMatches, iTotalCount );
	if ( iNewLimit > INT_MAX )
		return;

	m_tJoinQuery.m_iMaxMatches = (int)iNewLimit;
	m_tJoinQuery.m_iLimit = m_tJoinQuery.m_iMaxMatches;
}

//////////////////////////////////////////////////////////////////////////////////////////////////////////////////

// Holds multiple join sorters, each works with its own right table. All push to the same sorter
class JoinSorterN_c : public HybridTransformJoinRefresh_i
{
public:
				JoinSorterN_c ( const CSphIndex * pIndex, VecTraits_T<const CSphIndex *> dJoinedIndexes, const CSphQuery & tQuery, const CSphQuery & tJoinQueryOptions, const char * szRightParent, ISphMatchSorter * pSorter, int iBatchSize );
				JoinSorterN_c ( const CSphIndex * pIndex, VecTraits_T<const CSphIndex *> dJoinedIndexes, const VecTraits_T<const CSphQuery> & dQueries, const VecTraits_T<const CSphQuery> & dJoinQueryOptions, const char * szRightParent, ISphMatchSorter * pSorter, int iBatchSize );

	bool		IsGroupby() const override											{ return m_dJoinSorters[0]->IsGroupby(); }
	void		SetState ( const CSphMatchComparatorState & tState ) override;
	const CSphMatchComparatorState & GetState() const override						{ return m_dJoinSorters[0]->GetState(); }
	void		SetGroupState ( const CSphMatchComparatorState & tState ) override;
	void		SetBlobPool ( const BYTE * pBlobPool ) override;
	void		SetColumnar ( columnar::Columnar_i * pColumnar ) override;
	void		SetSchema ( ISphSchema * pSchema, bool bRemapCmp ) override;
	const ISphSchema *	GetSchema() const override									{ return m_dJoinSorters[0]->GetSchema(); }
	bool		Push ( const CSphMatch & tEntry ) override;
	void		Push ( const VecTraits_T<const CSphMatch> & dMatches ) override;
	bool		PushGrouped ( const CSphMatch & tEntry, bool bNewSet ) override;
	int			GetLength() override												{ return m_dJoinSorters[0]->GetLength(); }
	int64_t		GetTotalCount() const override;
	void		Finalize ( MatchProcessor_i & tProcessor, bool bCallProcessInResultSetOrder, bool bFinalizeMatches ) override;
	int			Flatten ( CSphMatch * pTo ) override;
	const CSphMatch * GetWorst() const override										{ return m_dJoinSorters[0]->GetWorst();	}
	bool		CanBeCloned() const override										{ return m_dJoinSorters[0]->CanBeCloned(); }
	ISphMatchSorter * Clone() const override										{ return new JoinSorterN_c(m_dJoinSorters);	}
	void		MoveTo ( ISphMatchSorter * pRhs, bool bCopyMeta ) override;
	void		CloneTo ( ISphMatchSorter * pTrg ) const override					{ m_dJoinSorters[0]->CloneTo(pTrg); }
	void		SetFilteredAttrs ( const sph::StringSet & hAttrs, bool bAddDocid ) override;
	void		TransformPooled2StandalonePtrs ( GetBlobPoolFromMatch_fn fnBlobPoolFromMatch, GetColumnarFromMatch_fn fnGetColumnarFromMatch, bool bFinalizeSorters ) override;
	void		SetRandom ( bool bRandom ) override;
	bool		IsRandom() const override											{ return m_dJoinSorters[0]->IsRandom(); }
	int			GetMatchCapacity() const override									{ return m_dJoinSorters[0]->GetMatchCapacity(); }
	RowTagged_t	GetJustPushed() const override										{ return m_dJoinSorters[0]->GetJustPushed(); }
	VecTraits_T<RowTagged_t> GetJustPopped() const override							{ return m_dJoinSorters[0]->GetJustPopped(); }
	bool		IsCutoffDisabled() const override									{ return m_dJoinSorters[0]->IsCutoffDisabled(); }
	void		SetMerge ( bool bMerge ) override;
	bool		IsPrecalc() const override											{ return m_dJoinSorters[0]->IsPrecalc(); }
	bool		IsJoin() const override												{ return true; }
	bool		FinalizeJoin ( CSphString & sError, CSphString & sWarning ) override;

	bool		GetErrorFlag() const;
	const CSphString & GetErrorMessage() const;
	bool		RefreshAfterHybridTransform ( CSphString & sError ) override;

protected:
	CSphVector<std::unique_ptr<JoinSorter_c>>	m_dJoinSorters;
	CSphVector<CSphQuery>						m_dQueries;

				JoinSorterN_c ( const char * szRightParent ) : m_szRightParent ( szRightParent ) {}

	void		ReplaceParentTable ( CSphQuery & tQuery, const CSphString & sTable );

private:
	const char *								m_szRightParent = nullptr;

				JoinSorterN_c ( const CSphVector<std::unique_ptr<JoinSorter_c>> & dJoinSorters );
};


JoinSorterN_c::JoinSorterN_c ( const CSphIndex * pIndex, VecTraits_T<const CSphIndex *> dJoinedIndexes, const CSphQuery & tQuery, const CSphQuery & tJoinQueryOptions, const char * szRightParent, ISphMatchSorter * pSorter, int iBatchSize )
	: m_szRightParent ( szRightParent )
{
	auto pSharedSorter = std::shared_ptr<ISphMatchSorter>(pSorter);
	for ( auto i : dJoinedIndexes )
	{
		m_dQueries.Resize(0);
		m_dQueries.Add(tQuery);
		ReplaceParentTable ( m_dQueries.Last(), i->GetName() );

		m_dJoinSorters.Add ( std::make_unique<JoinSorter_c>( pIndex, i, m_dQueries[0], tJoinQueryOptions, szRightParent ? szRightParent : i->GetName(), pSharedSorter, true, iBatchSize ) );
	}
}


JoinSorterN_c::JoinSorterN_c ( const CSphIndex * pIndex, VecTraits_T<const CSphIndex *> dJoinedIndexes, const VecTraits_T<const CSphQuery> & dQueries, const VecTraits_T<const CSphQuery> & dJoinQueryOptions, const char * szRightParent, ISphMatchSorter * pSorter, int iBatchSize )
	: m_szRightParent ( szRightParent )
{
	auto pSharedSorter = std::shared_ptr<ISphMatchSorter>(pSorter);
	for ( auto i : dJoinedIndexes )
	{
		m_dQueries.Resize(0);
		for ( const auto & tQuery : dQueries )
		{
			m_dQueries.Add(tQuery);
			ReplaceParentTable ( m_dQueries.Last(), i->GetName() );
		}

		m_dJoinSorters.Add ( std::make_unique<JoinSorter_c>( pIndex, i, m_dQueries, dJoinQueryOptions, szRightParent ? szRightParent : i->GetName(), pSharedSorter, true, iBatchSize ) );
	}
}


void JoinSorterN_c::SetState ( const CSphMatchComparatorState & tState ) 
{
	for ( auto & i : m_dJoinSorters )
		i->SetState(tState);
}


void JoinSorterN_c::SetGroupState ( const CSphMatchComparatorState & tState )
{
	for ( auto & i : m_dJoinSorters )
		i->SetGroupState(tState);
}


void JoinSorterN_c::SetBlobPool ( const BYTE * pBlobPool )
{
	for ( auto & i : m_dJoinSorters )
		i->SetBlobPool(pBlobPool);
}


void JoinSorterN_c::SetColumnar ( columnar::Columnar_i * pColumnar )
{
	for ( auto & i : m_dJoinSorters )
		i->SetColumnar(pColumnar);
}


void JoinSorterN_c::SetSchema ( ISphSchema * pSchema, bool bRemapCmp )
{
	for ( auto & i : m_dJoinSorters )
		i->SetSchema ( pSchema, bRemapCmp );
}


bool JoinSorterN_c::Push ( const CSphMatch & tEntry )
{
	bool bPushed = false;
	for ( auto & i : m_dJoinSorters )
		bPushed |= i->Push(tEntry);

	return bPushed;
}


void JoinSorterN_c::Push ( const VecTraits_T<const CSphMatch> & dMatches )
{
	for ( auto & i : m_dJoinSorters )
		i->Push(dMatches);
}


bool JoinSorterN_c::PushGrouped ( const CSphMatch & tEntry, bool bNewSet )
{
	bool bPushed = false;
	for ( auto & i : m_dJoinSorters )
		bPushed |= i->PushGrouped ( tEntry, bNewSet );

	return bPushed;
}


int64_t	JoinSorterN_c::GetTotalCount() const
{
	int64_t iTotalCount = 0;
	for ( auto & i : m_dJoinSorters )
		iTotalCount += i->GetTotalCount();

	return iTotalCount;
}


void JoinSorterN_c::Finalize ( MatchProcessor_i & tProcessor, bool bCallProcessInResultSetOrder, bool bFinalizeMatches )
{
	for ( auto & i : m_dJoinSorters )
		i->Finalize ( tProcessor, bCallProcessInResultSetOrder, bFinalizeMatches );
}


int	JoinSorterN_c::Flatten ( CSphMatch * pTo )
{
	// join sorters share the same underlying sorter. so flattening the first one is enough
	return m_dJoinSorters[0]->Flatten(pTo);
}


void JoinSorterN_c::MoveTo ( ISphMatchSorter * pRhs, bool bCopyMeta )
{
	ARRAY_FOREACH ( i, m_dJoinSorters )
		m_dJoinSorters[i]->MoveTo ( ((JoinSorterN_c*)pRhs)->m_dJoinSorters[i].get(), bCopyMeta );
}


void JoinSorterN_c::SetFilteredAttrs ( const sph::StringSet & hAttrs, bool bAddDocid )
{
	for ( auto & i : m_dJoinSorters )
		i->SetFilteredAttrs(hAttrs, bAddDocid);
}


void JoinSorterN_c::TransformPooled2StandalonePtrs ( GetBlobPoolFromMatch_fn fnBlobPoolFromMatch, GetColumnarFromMatch_fn fnGetColumnarFromMatch, bool bFinalizeSorters )
{
	for ( auto & i : m_dJoinSorters )
		i->TransformPooled2StandalonePtrs(fnBlobPoolFromMatch, fnGetColumnarFromMatch, bFinalizeSorters);
}


bool JoinSorterN_c::RefreshAfterHybridTransform ( CSphString & sError )
{
	bool bOk = true;
	for ( auto & i : m_dJoinSorters )
		bOk &= i->RefreshAfterHybridTransform ( sError );

	return bOk;
}


void JoinSorterN_c::SetRandom ( bool bRandom )
{
	for ( auto & i : m_dJoinSorters )
		i->SetRandom(bRandom);
}


void JoinSorterN_c::SetMerge ( bool bMerge )
{
	for ( auto & i : m_dJoinSorters )
		i->SetMerge(bMerge);
}


bool JoinSorterN_c::FinalizeJoin ( CSphString & sError, CSphString & sWarning )
{
	bool bRes = false;
	for ( auto & i : m_dJoinSorters )
		bRes |= i->FinalizeJoin ( sError, sWarning );

	return bRes;
}


bool JoinSorterN_c::GetErrorFlag() const
{
	bool bErrorFlag = false;
	for ( auto & i : m_dJoinSorters )
		bErrorFlag |= i->GetErrorFlag();

	return bErrorFlag;
}


const CSphString & JoinSorterN_c::GetErrorMessage() const
{
	for ( auto & i : m_dJoinSorters )
		if ( i->GetErrorFlag() )
			return i->GetErrorMessage();

	return m_dJoinSorters[0]->GetErrorMessage();
}


bool RefreshJoinSorterAfterHybridTransform ( ISphMatchSorter * pSorter, CSphString & sError )
{
	if ( !pSorter || !pSorter->IsJoin() )
		return true;

	auto * pJoinSorter = static_cast<HybridTransformJoinRefresh_i *>( pSorter );
	return pJoinSorter->RefreshAfterHybridTransform(sError);
}


JoinSorterN_c::JoinSorterN_c ( const CSphVector<std::unique_ptr<JoinSorter_c>> & dJoinSorters )
{
	for ( auto & i : dJoinSorters )
		m_dJoinSorters.Add ( std::unique_ptr<JoinSorter_c>( (JoinSorter_c*)i->Clone() ) );
}


void JoinSorterN_c::ReplaceParentTable ( CSphQuery & tQuery, const CSphString & sTable )
{
	if ( !m_szRightParent )
		return;

	for ( auto & i : m_dQueries )
	{
		for ( auto & tOnFilter : i.m_dOnFilters )
		{
			if ( tOnFilter.m_sIdx1==m_szRightParent )
				tOnFilter.m_sIdx1 = sTable;

			if ( tOnFilter.m_sIdx2==m_szRightParent )
				tOnFilter.m_sIdx2 = sTable;
		}
	}
}

//////////////////////////////////////////////////////////////////////////////////////////////////////////////////

class JoinMultiSorter_c : public JoinSorter_c
{
public:
			JoinMultiSorter_c ( const CSphIndex * pIndex, const CSphIndex * pJoinedIndex, const VecTraits_T<CSphQuery> & dQueries, const VecTraits_T<CSphQuery> & dJoinQueryOptions, const CSphString & sRightIndexSchemaName, VecTraits_T<std::shared_ptr<ISphMatchSorter>> dSorters, int iBatchSize );

	bool	Push ( const CSphMatch & tEntry ) override;
	bool	PushGrouped ( const CSphMatch & tEntry, bool bNewSet ) override;

	// cloning multi-sorter is hard with the current architecture
	// as it holds pointers to sorters that also exist in dSorters array in matching/fullscan
	// for cloning to work we would need to clone the sorters that we hold and also somehow sync them with dSorters
	bool	CanBeCloned() const override { return false; }

	void	SetBlobPool ( const BYTE * pBlobPool ) override;
	void	SetColumnar ( columnar::Columnar_i * pColumnar ) override;

protected:
	bool	RunFinalBatch() override;

private:
	CSphVector<std::shared_ptr<ISphMatchSorter>> m_dSorters;
};


JoinMultiSorter_c::JoinMultiSorter_c ( const CSphIndex * pIndex, const CSphIndex * pJoinedIndex, const VecTraits_T<CSphQuery> & dQueries, const VecTraits_T<CSphQuery> & dJoinQueryOptions, const CSphString & sRightIndexSchemaName, VecTraits_T<std::shared_ptr<ISphMatchSorter>> dSorters, int iBatchSize )
	: JoinSorter_c ( pIndex, pJoinedIndex, dQueries, dJoinQueryOptions, sRightIndexSchemaName, dSorters[0], true, iBatchSize )
{
	m_dSorters.Resize ( dSorters.GetLength() );
	ARRAY_FOREACH ( i, m_dSorters )
		m_dSorters[i] = dSorters[i];
}


bool JoinMultiSorter_c::Push ( const CSphMatch & tEntry )
{
	return Push_T ( tEntry, [this]( const CSphMatch & tMatch )
		{
			bool bNew = false;
			for ( auto & i : m_dSorters )
				bNew |= i->Push(tMatch);

			return bNew;
		},
		false
	);
}


bool JoinMultiSorter_c::PushGrouped ( const CSphMatch & tEntry, bool bNewSet )
{
	return Push_T ( tEntry, [this,bNewSet]( const CSphMatch & tMatch )
		{
			bool bNew = false;
			for ( auto & i : m_dSorters )
				bNew |= i->PushGrouped ( tMatch, bNewSet );

			return bNew;
		},
		true
	);
}


void JoinMultiSorter_c::SetBlobPool ( const BYTE * pBlobPool )
{
	JoinSorter_c::SetBlobPoolImpl(pBlobPool);
	for ( auto & i : m_dSorters )
		i->SetBlobPool(pBlobPool);
}


void JoinMultiSorter_c::SetColumnar ( columnar::Columnar_i * pColumnar )
{
	JoinSorter_c::SetColumnarImpl(pColumnar);
	for ( auto & i : m_dSorters )
		i->SetColumnar(pColumnar);
}


bool JoinMultiSorter_c::RunFinalBatch()
{
	if ( !m_bCanBatch )
		return true;

	return RunBatch ( [this]( const CSphMatch & tMatch )
		{
			bool bNew = false;
			for ( auto & i : m_dSorters )
				bNew |= i->Push ( tMatch );

			return bNew;
		} );
}

//////////////////////////////////////////////////////////////////////////////////////////////////////////////////

class JoinMultiSorterN_c : public JoinSorterN_c
{
public:
			JoinMultiSorterN_c ( const CSphIndex * pIndex, VecTraits_T<const CSphIndex *> dJoinedIndexes, const VecTraits_T<const CSphQuery> & dQueries, const VecTraits_T<const CSphQuery> & dJoinQueryOptions, const char * szRightParent, VecTraits_T<std::shared_ptr<ISphMatchSorter>> dSorters, int iBatchSize );

	bool	CanBeCloned() const override { return false; }
};


JoinMultiSorterN_c::JoinMultiSorterN_c ( const CSphIndex * pIndex, VecTraits_T<const CSphIndex *> dJoinedIndexes, const VecTraits_T<const CSphQuery> & dQueries, const VecTraits_T<const CSphQuery> & dJoinQueryOptions, const char * szRightParent, VecTraits_T<std::shared_ptr<ISphMatchSorter>> dSorters, int iBatchSize )
	: JoinSorterN_c ( szRightParent )
{
	for ( auto i : dJoinedIndexes )
	{
		m_dQueries.Resize(0);
		for ( const auto & tQuery : dQueries )
		{
			m_dQueries.Add(tQuery);
			ReplaceParentTable ( m_dQueries.Last(), i->GetName() );
		}

		m_dJoinSorters.Add ( std::make_unique<JoinMultiSorter_c>( pIndex, i, m_dQueries, dJoinQueryOptions, szRightParent ? szRightParent : i->GetName(), dSorters, iBatchSize ) );
	}
}

//////////////////////////////////////////////////////////////////////////////////////////////////////////////////

class SorterWrapperNoPush_c : public ISphMatchSorter
{
public:
				SorterWrapperNoPush_c ( ISphMatchSorter * pSorter ) : m_pSorter ( pSorter ) {}

	bool		IsGroupby() const override											{ return m_pSorter->IsGroupby(); }
	void		SetState ( const CSphMatchComparatorState & tState ) override		{ m_pSorter->SetState(tState); }
	const		CSphMatchComparatorState & GetState() const override				{ return m_pSorter->GetState(); }
	void		SetGroupState ( const CSphMatchComparatorState & tState ) override	{ m_pSorter->SetGroupState(tState); }
	void		SetBlobPool ( const BYTE * pBlobPool ) override						{ m_pSorter->SetBlobPool(pBlobPool); }
	void		SetColumnar ( columnar::Columnar_i * pColumnar ) override			{ m_pSorter->SetColumnar(pColumnar); }
	void		SetSchema ( ISphSchema * pSchema, bool bRemapCmp ) override			{ m_pSorter->SetSchema(pSchema, bRemapCmp); }
	const ISphSchema *	GetSchema() const override									{ return m_pSorter->GetSchema(); }
	bool		Push ( const CSphMatch & tEntry ) override							{ return false; }
	void		Push ( const VecTraits_T<const CSphMatch> & dMatches ) override		{}
	bool		PushGrouped ( const CSphMatch & tEntry, bool bNewSet ) override		{ return false; }
	int			GetLength() override												{ return m_pSorter->GetLength(); }
	int64_t		GetTotalCount() const override										{ return m_pSorter->GetTotalCount(); }
	void		Finalize ( MatchProcessor_i & tProcessor, bool bCallProcessInResultSetOrder, bool bFinalizeMatches ) override { m_pSorter->Finalize ( tProcessor, bCallProcessInResultSetOrder, bFinalizeMatches ); }
	int			Flatten ( CSphMatch * pTo ) override								{ return m_pSorter->Flatten(pTo); }
	const CSphMatch * GetWorst() const override										{ return m_pSorter->GetWorst(); }
	bool		CanBeCloned() const override										{ return m_pSorter->CanBeCloned(); }
	ISphMatchSorter * Clone() const override										{ return new SorterWrapperNoPush_c ( m_pSorter->Clone() ); }
	void		MoveTo ( ISphMatchSorter * pRhs, bool bCopyMeta ) override			{ m_pSorter->MoveTo ( ((SorterWrapperNoPush_c *)pRhs)->m_pSorter, bCopyMeta ); }
	void		CloneTo ( ISphMatchSorter * pTrg ) const override					{ m_pSorter->CloneTo(pTrg); }
	void		SetFilteredAttrs ( const sph::StringSet & hAttrs, bool bAddDocid ) override	{ m_pSorter->SetFilteredAttrs(hAttrs, bAddDocid); }
	void		TransformPooled2StandalonePtrs ( GetBlobPoolFromMatch_fn fnBlobPoolFromMatch, GetColumnarFromMatch_fn fnGetColumnarFromMatch, bool bFinalizeSorters ) override { m_pSorter->TransformPooled2StandalonePtrs(fnBlobPoolFromMatch, fnGetColumnarFromMatch, bFinalizeSorters); }
	void		SetRandom ( bool bRandom ) override									{ m_pSorter->SetRandom(bRandom); }
	bool		IsRandom() const override											{ return m_pSorter->IsRandom(); }
	int			GetMatchCapacity() const override									{ return m_pSorter->GetMatchCapacity(); }
	RowTagged_t	GetJustPushed() const override										{ return m_pSorter->GetJustPushed(); }
	VecTraits_T<RowTagged_t> GetJustPopped() const override							{ return m_pSorter->GetJustPopped(); }
	bool		IsCutoffDisabled() const override									{ return m_pSorter->IsCutoffDisabled(); }
	void		SetMerge ( bool bMerge ) override									{ m_pSorter->SetMerge(bMerge); }
	bool		IsPrecalc() const override											{ return m_pSorter->IsPrecalc(); }

private:
	ISphMatchSorter *	m_pSorter = nullptr;		// we don't own the underlying sorter; join multi sorter does
};

//////////////////////////////////////////////////////////////////////////////////////////////////////////////////

static bool CheckJoinOnFilters ( const CSphIndex * pIndex, const CSphIndex * pJoinedIndex, const CSphQuery & tQuery, const char * szParentLeft, const char * szParentRight, CSphString & sError )
{
	if ( !tQuery.m_dOnFilters.GetLength() )
	{
		sError.SetSprintf ( "JOIN ON condition is empty" );
		return false;
	}

	for ( const auto & i : tQuery.m_dOnFilters )
	{
		CSphString sJoinedIndexName = szParentRight ? szParentRight : pJoinedIndex->GetName();

		if ( i.m_sIdx1!=pIndex->GetName() && i.m_sIdx1!=sJoinedIndexName && ( !szParentLeft || i.m_sIdx1!=szParentLeft ) )
		{
			sError.SetSprintf ( "JOIN ON table '%s' not found", i.m_sIdx1.cstr() );
			return false;
		}

		if ( i.m_sIdx2!=pIndex->GetName() && i.m_sIdx2!=sJoinedIndexName && ( !szParentLeft || i.m_sIdx2!=szParentLeft ) )
		{
			sError.SetSprintf ( "JOIN ON table '%s' not found", i.m_sIdx2.cstr() );
			return false;
		}
	}

	return true;
}

//////////////////////////////////////////////////////////////////////////////////////////////////////////////////

class JoinNullFilter_c : public ISphFilter
{
public:
			JoinNullFilter_c ( bool bIsNull, const CSphAttrLocator & tNullMapLocator );

	bool	Eval ( const CSphMatch & tMatch ) const override { return (!!tMatch.GetAttr(m_tNullMapLocator)) ^ (!m_bIsNull); }

private:
	bool			m_bIsNull = false;
	CSphAttrLocator	m_tNullMapLocator;
};


JoinNullFilter_c::JoinNullFilter_c ( bool bIsNull, const CSphAttrLocator & tNullMapLocator )
	: m_bIsNull ( bIsNull )
	, m_tNullMapLocator ( tNullMapLocator )
{}



std::unique_ptr<ISphFilter> CreateJoinNullFilter ( const CSphFilterSettings & tSettings, const CSphAttrLocator & tNullMapLocator )
{
	return std::make_unique<JoinNullFilter_c> ( tSettings.m_bIsNull, tNullMapLocator );
}

//////////////////////////////////////////////////////////////////////////////////////////////////////////////////

ISphMatchSorter * CreateJoinSorter ( const CSphIndex * pIndex, const VecTraits_T<const CSphIndex *> & dJoinedIndexes, const SphQueueSettings_t & tSettings, const CSphQuery & tQuery, ISphMatchSorter * pSorter, const CSphQuery & tJoinQueryOptions, bool bJoinedGroupSort, int iBatchSize, const char * szParentLeft, const char * szParentRight, CSphString & sError )
{
	if ( !tSettings.m_pJoinArgs )
		return pSorter;

	if ( !CheckJoinOnFilters ( pIndex, dJoinedIndexes[0], tQuery, szParentLeft, szParentRight, sError ) )
	{
		SafeDelete(pSorter);
		return nullptr;
	}

	if ( dJoinedIndexes.GetLength()==1 )
	{
		auto pJoinSorter = std::make_unique<JoinSorter_c> ( pIndex, dJoinedIndexes[0], tQuery, tJoinQueryOptions, dJoinedIndexes[0]->GetName(), std::shared_ptr<ISphMatchSorter>(pSorter), bJoinedGroupSort, iBatchSize );
		if ( pJoinSorter->GetErrorFlag() )
		{
			sError = pJoinSorter->GetErrorMessage();
			pJoinSorter.reset();
		}

		return pJoinSorter.release();
	}
	else
	{
		auto pJoinSorter = std::make_unique<JoinSorterN_c> ( pIndex, dJoinedIndexes, tQuery, tJoinQueryOptions, szParentRight, pSorter, iBatchSize );
		if ( pJoinSorter->GetErrorFlag() )
		{
			sError = pJoinSorter->GetErrorMessage();
			pJoinSorter.reset();
		}

		return pJoinSorter.release();
	}
}


bool CreateJoinMultiSorter ( const CSphIndex * pIndex, const VecTraits_T<const CSphIndex *> & dJoinedIndexes, const SphQueueSettings_t & tSettings, const VecTraits_T<CSphQuery> & dQueries, const VecTraits_T<CSphQuery> & dJoinQueryOptions, VecTraits_T<ISphMatchSorter *> & dSorters, int iBatchSize, const char * szParentLeft, const char * szParentRight, CSphString & sError )
{
	if ( !tSettings.m_pJoinArgs )
		return true;

	if ( !CheckJoinOnFilters ( pIndex, dJoinedIndexes[0], dQueries.First(), szParentLeft, szParentRight, sError ) )
		return false;

	// the idea is that 1st sorter does the join AND it also pushes joined matches to all other sorters
	// to avoid double push to 1..N sorters they are wrapped in a class that prevents pushing matches
	CSphVector<std::shared_ptr<ISphMatchSorter>> dSharedSorters;
	// Transfer ownership to dSharedSorters and clear raw aliases used by failure cleanup below.
	for ( auto & pSorter : dSorters )
		dSharedSorters.Add ( std::shared_ptr<ISphMatchSorter>( std::exchange ( pSorter, nullptr ) ) );

	if ( dJoinedIndexes.GetLength()==1 )
	{
		auto pJoinSorter = std::make_unique<JoinMultiSorter_c> ( pIndex, dJoinedIndexes[0], dQueries, dJoinQueryOptions, dJoinedIndexes[0]->GetName(), dSharedSorters, iBatchSize );
		if ( pJoinSorter->GetErrorFlag() )
		{
			sError = pJoinSorter->GetErrorMessage();
			pJoinSorter.reset();
			return false;
		}

		dSorters[0] = pJoinSorter.release();
	}
	else
	{
		auto pJoinSorter = std::make_unique<JoinMultiSorterN_c> ( pIndex, dJoinedIndexes, dQueries, dJoinQueryOptions, szParentRight, dSharedSorters, iBatchSize );
		if ( pJoinSorter->GetErrorFlag() )
		{
			sError = pJoinSorter->GetErrorMessage();
			pJoinSorter.reset();
			return false;
		}

		dSorters[0] = pJoinSorter.release();
	}
	
	for ( int i = 1; i < dSorters.GetLength(); i++ )
	{
		if ( !dSharedSorters[i] )
			continue;

		dSorters[i] = new SorterWrapperNoPush_c ( dSharedSorters[i].get() );
	}

	return true;
}
