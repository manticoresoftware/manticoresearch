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

#include "searchnode.h"
#include "windowtraversal.h"
#include "postings/hitcursor.h"
#include "postingsproducers/termproducer.h"
#include "postingsproducers/andproducer.h"
#include "sphinxquery/sphinxquery.h"
#include "sphinxint.h"
#include "sphinxqcache.h"
#include "mini_timer.h"
#include "coroutine.h"
#include "secondaryindex.h"
#include "client_task_info.h"
#include "std/bitmap/bitmap.h"
#include "indexing_sources/source_stats.h"
#include <algorithm>

//////////////////////////////////////////////////////////////////////////

#if QDEBUG
#define QDEBUGARG(_arg) _arg
#else
#define QDEBUGARG(_arg)
#endif

//////////////////////////////////////////////////////////////////////////

/// costs for max_predicted_time estimations, in nanoseconds
/// YMMV, defaults were estimated in a very specific environment, and then rounded off
int g_iPredictorCostDoc		= 64;
int g_iPredictorCostHit		= 48;
int g_iPredictorCostSkip	= 2048;
int g_iPredictorCostMatch	= 64;

//////////////////////////////////////////////////////////////////////////
// EXTENDED MATCHING V2
//////////////////////////////////////////////////////////////////////////

#define SPH_BM25_K1				1.2f

static const float COST_SCALE = 1.0f/1000000.0f;

static volatile bool g_bInterruptNow = false;


void QueryExecution_c::Stop ( const char * szWarning )
{
	if ( !m_bStopped && szWarning && m_tSetup.m_pWarning )
		*m_tSetup.m_pWarning = szWarning;

	m_bStopped = true;
}


bool QueryExecution_c::CheckContinue()
{
	if ( m_bStopped )
		return false;

	if ( m_tSetup.m_iMaxTimer>0 && sph::TimeExceeded(m_tSetup.m_iMaxTimer) )
		Stop ( "query time exceeded max_query_time" );
	else if ( Threads::Coro::RuntimeExceeded() )
	{
		if ( sphInterrupted() )
			Stop ( "Server shutdown in progress" );
		else if ( session::GetKilled() )
			Stop ( "query was killed" );
		else
			Threads::Coro::RescheduleAndKeepCrashQuery();
	}

	return !m_bStopped;
}


static void PrintDocsChunk ( int QDEBUGARG(iCount), int QDEBUGARG(iAtomPos), const ExtDoc_t * QDEBUGARG(pDocs), const char * QDEBUGARG(sNode), void * QDEBUGARG(pNode), const char * sTerm=nullptr )
{
#if QDEBUG
	StringBuilder_c tRes;
	tRes.Appendf ( "node %s 0x%x:%p getdocs (%d)(%s) = ", sNode ? sNode : "???", iAtomPos, pNode, iCount, ( sTerm ? sTerm : "" ) );
	tRes.StartBlock (", ","[","]\n");
	for ( int i=0; i<iCount; ++i )
		tRes.Appendf ( "0x%x", DWORD ( pDocs[i].m_tRowID ) );
	tRes.FinishBlock ( false );
	printf ( "%s", tRes.cstr() );
#endif

}

static void PrintHitsChunk ( int QDEBUGARG(iCount), int QDEBUGARG(iAtomPos), const ExtHit_t * QDEBUGARG(pHits), void * QDEBUGARG(pNode) )
{
#if QDEBUG
	StringBuilder_c tRes;
	tRes.Appendf ( "node 0x%x:%p gethits (%d) = ", iAtomPos, pNode, iCount );
	tRes.StartBlock ( ", ", "[", "]\n" );
	for ( int i=0; i<iCount; ++i )
		tRes.Appendf ( "0x%x:0x%x", DWORD ( pHits[i].m_tRowID ), DWORD ( pHits[i].m_uHitpos ) );
	tRes.FinishBlock ( false );
	printf ( "%s\n", tRes.cstr() );
#endif

}


static void DebugIndent ( int iLevel )
{
	while ( iLevel-- )
		printf ( "    " );
}


static FORCE_INLINE bool HasDocs ( const ExtDoc_t * pDoc )
{
	return pDoc && pDoc->m_tRowID!=INVALID_ROWID;
}


static FORCE_INLINE bool HasHits ( const ExtHit_t * pHit )
{
	assert ( pHit );
	return pHit->m_tRowID!=INVALID_ROWID;
}


static FORCE_INLINE bool WarmupDocs ( const ExtDoc_t * & pDoc, ExtNode_i * pNode )
{
	assert(pNode);

	if ( HasDocs(pDoc) )
		return true;

	pDoc = pNode->GetDocsChunk();
	return HasDocs(pDoc);
}


static FORCE_INLINE bool WarmupDocs ( const ExtDoc_t * & pDoc, const ExtHit_t * & pHit, ExtNode_i * pNode )
{
	assert(pNode);

	if ( HasDocs(pDoc) )
		return true;

	pDoc = pNode->GetDocsChunk();
	if ( !HasDocs(pDoc) )
		return false;

	pHit = pNode->GetHits(pDoc);
	return true;
}


static FORCE_INLINE bool WarmupDocs ( const ExtDoc_t * & pDocL, const ExtDoc_t * pDocR, ExtNode_i * pLeft )
{
	assert(pLeft);

	if ( HasDocs(pDocL) )
		return true;

	if ( HasDocs(pDocR)  )
		pLeft->HintRowID ( pDocR->m_tRowID );

	pDocL = pLeft->GetDocsChunk();
	return HasDocs(pDocL);
}

//////////////////////////////////////////////////////////////////////////

class ExtNode_c : public ExtNode_i
{
public:
	static const int		MAX_HITS = 512;

							ExtNode_c ( int64_t tmTimeout=0 );

	const ExtHit_t *		GetHits ( const ExtDoc_t * pDocs ) override;
	void					DebugDump ( int iLevel ) override;
	void 					SetAtomPos ( int iPos ) override;
	int						GetAtomPos() const override;
	void					SetQPosReverse();
	void					SetMaxTimeout ( int64_t iTimer );
	bool					TimeExceeded() const override;
	int64_t 				GetMaxTimeout() const override;

protected:
	ExtDoc_t				m_dDocs[MAX_BLOCK_DOCS];
	CSphVector<ExtHit_t>	m_dHits;
	bool					m_bQPosReverse {false};
	int						m_iAtomPos {0};		///< we now need it on this level for tricks like expanded keywords within phrases
	int64_t					m_iMaxTimer; ///< work until this timestamp

	virtual void			CollectHits ( const ExtDoc_t * pDocs ) = 0;

	inline const ExtDoc_t *	ReturnDocsChunk ( int iCount, const char * sNode, const char * sTerm=nullptr );
	inline const ExtHit_t *	ReturnHitsChunk ( int iCount, const char * sNode, bool bReverse );
	inline const ExtHit_t *	ReturnHits ( bool bReverse );
};

//////////////////////////////////////////////////////////////////////////

// outputs docids returned by rowid iterators
class ExtIterator_c : public ExtNode_c
{
public:
						ExtIterator_c ( RowidIterator_i * pIterator ) : m_pIterator ( pIterator ) { assert ( pIterator ); }

	int					GetQwords ( ExtQwordsHash_t & hQwords )	override { return -1; }
	void				SetQwordsIDF ( const ExtQwordsHash_t & hQwords ) override {}
	void				GetTerms ( const ExtQwordsHash_t & hQwords, CSphVector<TermPos_t> & dTermDupes ) const override {}
	uint64_t			GetWordID () const override { return 0; }
	const ExtDoc_t *	GetDocsChunk() override;
	const ExtHit_t *	GetHits ( const ExtDoc_t * pDocs ) final { return nullptr; }
	void				ResetNode ( const ISphQwordSetup & tSetup ) override {}
	void				HintRowID ( RowID_t tRowID ) override { m_pIterator->HintRowID(tRowID); }
	bool				GotHitless() override { return false; }
	NodeEstimate_t		Estimate ( int64_t iTotalDocs ) const override { return { 0.0f, 0, 0 }; }
	void				SetRowidBoundaries ( const RowIdBoundaries_t & tBoundaries ) override {}	// no need for filtering as iterators should output already filtered rowids

protected:
	RowidIterator_i *	m_pIterator = nullptr;	// not owned by the node
	bool				m_bWarmup = true;
	RowIdBlock_t		m_dIteratorRowIDs;
	int					m_iDocOffset = 0;

	void				CollectHits ( const ExtDoc_t * pDocs ) final	{ assert ( 0 && "ExtRowIdRange_c doesn't collect hits" ); }
};


const ExtDoc_t * ExtIterator_c::GetDocsChunk()
{
	if ( m_bWarmup )
	{
		if ( !m_pIterator->GetNextRowIdBlock(m_dIteratorRowIDs) )
			return nullptr;

		m_iDocOffset = 0;
		m_bWarmup = false;
	}

	RowID_t * pStart = m_dIteratorRowIDs.Begin()+m_iDocOffset;
	RowID_t * pEnd = pStart + Min ( MAX_BLOCK_DOCS-1, m_dIteratorRowIDs.GetLength()-m_iDocOffset );
	ExtDoc_t * pDocStart = m_dDocs;
	while ( pStart < pEnd )
		*pDocStart++ = { *pStart++, 0, 0.0f };

	if ( pEnd==m_dIteratorRowIDs.End() )
		m_bWarmup = true;
	else
		m_iDocOffset = pEnd-m_dIteratorRowIDs.Begin();

	return ReturnDocsChunk ( pDocStart-m_dDocs, "filter" );
}

//////////////////////////////////////////////////////////////////////////

/// single keyword streamer
template<bool USE_BM25, bool STATS>
class ExtTerm_T : public ExtNode_c, ISphNoncopyable
{
public:
						ExtTerm_T ( ISphQword * pQword, const FieldMask_t & dFields, const ISphQwordSetup & tSetup, bool bNotWeighted ) { Init ( pQword, dFields, tSetup, bNotWeighted ); }
						ExtTerm_T ( ISphQword * pQword, const ISphQwordSetup & tSetup );
						ExtTerm_T() { m_dQueriedFields.UnsetAll(); }

	// The native window borrows m_pQword, which is destroyed before the base class.
						~ExtTerm_T() override { ReleaseWindow(); }

	MatchCapabilities_t	GetMatchCapabilities ( const PostingWindowContext_c & tContext ) const override;
	bool				WasStopped() const override { return m_pExecution->IsStopped(); }
	void				Init ( ISphQword * pQword, const FieldMask_t & dFields, const ISphQwordSetup & tSetup, bool bNotWeighted );
	void				ResetNode ( const ISphQwordSetup & tSetup ) override;
	const ExtDoc_t *	GetDocsChunk() override;
	void				CollectHits ( const ExtDoc_t * pMatched ) override;

	int					GetQwords ( ExtQwordsHash_t & hQwords ) override;
	void				SetQwordsIDF ( const ExtQwordsHash_t & hQwords ) override;
	void				GetTerms ( const ExtQwordsHash_t & hQwords, CSphVector<TermPos_t> & dTermDupes ) const override;
	bool				GotHitless () override { return false; }
	int					GetDocsCount() const override { return m_pQword->m_iDocs; }
	int					GetHitsCount() const override { return m_pQword->m_iHits; }
	uint64_t			GetWordID () const override;
	void				HintRowID ( RowID_t tRowID ) override;
	void				SetCollectHits() override;
	bool				SetCandidateFilter ( PostingCandidateFilter_c * pFilter ) override;
	NodeEstimate_t		Estimate ( int64_t iTotalDocs ) const override { return { float(m_pQword->m_iDocs)*COST_SCALE*60.0f, m_pQword->m_iDocs, 1 }; }
	void				SetRowidBoundaries ( const RowIdBoundaries_t & tBoundaries ) override;

	void				DebugDump ( int iLevel ) override;

protected:
	std::unique_ptr<MatchWindow_c> CreateMembershipCursor ( const PostingWindowContext_c & tContext ) override;

	struct StoredHit_t
	{
		SphOffset_t	m_tHitlistOffset;
		RowID_t		m_tRowID;
		DWORD		m_uHits;	///< hit count of the document, sizes the hitlist prefetch
	};

	std::unique_ptr<PostingProducer_i> CreateProducer ( PostingCandidateFilter_c * pFilter );
	void				PrefetchMatchedHits ( const ExtDoc_t * pMatched, const StoredHit_t * pStoredHit ) const;

	std::unique_ptr<ISphQword> m_pQword;
	FieldMask_t			m_dQueriedFields;	///< accepted fields mask
	bool				m_bHasWideFields = false;	///< whether fields mask for this term refer to fields 32+
	float				m_fIDF = 0.0f;		///< IDF for this term (might be 0.0f for non-1st occurences in query)
	QueryExecution_c *	m_pExecution = nullptr;
	bool				m_bNotWeighted = true;
	CSphQueryStats *	m_pStats = nullptr;
	bool				m_bCollectHits = false;
	RowIdBoundaries_t	m_tBoundaries;

	std::unique_ptr<PostingProducer_i> m_pProducer;
	RowID_t				m_tProducerHint = 0;

	CSphVector<StoredHit_t> m_dStoredHits;
};


/// single keyword streamer with artificial hitlist
template<bool USE_BM25, bool STATS>
class ExtTermHitless_T : public ExtTerm_T<USE_BM25,STATS>
{
	using BASE = ExtTerm_T<USE_BM25,STATS>;

public:
						ExtTermHitless_T ( ISphQword * pQword, const FieldMask_t & dFields, const ISphQwordSetup & tSetup, bool bNotWeighted );

	void				CollectHits ( const ExtDoc_t * pMatched ) final;
	bool				GotHitless () final { return true; }
};

//////////////////////////////////////////////////////////////////////////

/// position filter policy
template < TermPosFilter_e T >
class TermAcceptor_T
{
public:
								TermAcceptor_T ( ISphQword *, const XQNode_t *, const ISphQwordSetup & ) {}
protected:
	inline bool					IsAcceptableHit ( const ExtHit_t * ) const { return true; }
	inline void					Reset() {}
};

template<>
class TermAcceptor_T<TERM_POS_FIELD_LIMIT> : public ISphNoncopyable
{
public:
								TermAcceptor_T ( ISphQword *, const XQNode_t * pNode, const ISphQwordSetup & );

protected:
	inline bool					IsAcceptableHit ( const ExtHit_t * ) const;
	inline void					Reset() {}

private:
	const int					m_iMaxFieldPos;
};

template<>
class TermAcceptor_T<TERM_POS_ZONES> : public ISphNoncopyable
{
public:
								TermAcceptor_T ( ISphQword *, const XQNode_t * pNode, const ISphQwordSetup & tSetup );

protected:
	inline bool					IsAcceptableHit ( const ExtHit_t * pHit ) const;
	inline void					Reset();

	ISphZoneCheck *				m_pZoneChecker;				///< zone-limited searches query ranker about zones
	mutable CSphVector<int>		m_dZones;					///< zone ids for this particular term
	mutable RowID_t				m_tLastZoneRowID {INVALID_ROWID};
	mutable int					m_iCheckFrom {0};
};

//////////////////////////////////////////////////////////////////////////

class BufferedNode_c
{
protected:
	const ExtDoc_t *	m_pRawDocs = nullptr;				///< chunk start as returned by raw GetDocsChunk() (need to store it for raw CollectHits() calls)
	const ExtDoc_t *	m_pRawDoc = nullptr;				///< current position in raw docs chunk
	const ExtHit_t *	m_pRawHit = nullptr;				///< current position in raw hits chunk
	ExtDoc_t			m_dMyDocs[MAX_BLOCK_DOCS];			///< all documents within the required pos range
	CSphVector<ExtHit_t> m_dMyHits;							///< all hits within the required pos range


						BufferedNode_c();

	void				Reset();
	void				CopyMatchingHits ( CSphVector<ExtHit_t> & dHits, const ExtDoc_t * pDocs );
};


/// single keyword streamer, with term position filtering
template < TermPosFilter_e T, class NODE >
class ExtConditional_T : public ExtNode_c, public BufferedNode_c, protected TermAcceptor_T<T>
{
	using Acceptor_c = TermAcceptor_T<T>;

public:
	void				ResetNode ( const ISphQwordSetup & tSetup ) final;
	const ExtDoc_t *	GetDocsChunk() final;
	void				CollectHits ( const ExtDoc_t * pDocs ) final;
	void				HintRowID ( RowID_t tRowID ) override;
	bool				GotHitless () final { return false; }
	int					GetQwords ( ExtQwordsHash_t & hQwords ) override;
	void				SetQwordsIDF ( const ExtQwordsHash_t & hQwords ) override;
	void				GetTerms ( const ExtQwordsHash_t & hQwords, CSphVector<TermPos_t> & dTermDupes ) const override;
	uint64_t			GetWordID() const override;
	void 				SetAtomPos ( int iPos ) override;
	int					GetAtomPos() const override;
	NodeEstimate_t		Estimate ( int64_t iTotalDocs ) const override { return m_tNode.Estimate(iTotalDocs); }
	void				SetRowidBoundaries ( const RowIdBoundaries_t & tBoundaries ) override { m_tNode.SetRowidBoundaries(tBoundaries); }

protected:
	NODE				m_tNode;

						ExtConditional_T ( ISphQword * pQword, const XQNode_t * pNode, const ISphQwordSetup & tSetup );
};

/// single keyword streamer, with term position filtering
template <TermPosFilter_e T, bool USE_BM25, bool STATS>
class ExtTermPos_T : public ExtConditional_T<T,ExtTerm_T<USE_BM25,STATS>>
{
public:
	ExtTermPos_T( ISphQword * pQword, const XQNode_t * pNode, const ISphQwordSetup & tSetup )
		: ExtConditional_T<T,ExtTerm_T<USE_BM25,STATS>> ( pQword, pNode, tSetup )
	{
		this->m_tNode.Init ( pQword, pNode->m_dSpec.m_dFieldMask, tSetup, pNode->m_bNotWeighted );
	}
};


/// multi-node binary-operation streamer traits
class ExtTwofer_c : public ExtNode_c
{
public:
						ExtTwofer_c ( ExtNode_i * pFirst, ExtNode_i * pSecond );
						ExtTwofer_c () {} ///< to be used in pair with Init();

	void				Init ( ExtNode_i * pLeft, ExtNode_i * pRight );
	void				ResetNode ( const ISphQwordSetup & tSetup ) override;
	int					GetQwords ( ExtQwordsHash_t & hQwords ) override;
	void				SetQwordsIDF ( const ExtQwordsHash_t & hQwords ) override;
	void				GetTerms ( const ExtQwordsHash_t & hQwords, CSphVector<TermPos_t> & dTermDupes ) const override;
	bool				GotHitless () override;
	void				HintRowID ( RowID_t tRowID ) override;
	uint64_t			GetWordID() const override;
	void				SetCollectHits() override;
	NodeEstimate_t		Estimate ( int64_t iTotalDocs ) const override;
	void				SetRowidBoundaries ( const RowIdBoundaries_t & tBoundaries ) override;

	void				SetNodePos ( WORD uPosLeft, WORD uPosRight );

protected:
	std::unique_ptr<ExtNode_i> m_pLeft;
	std::unique_ptr<ExtNode_i> m_pRight;
	const ExtDoc_t *	m_pDocL = nullptr;
	const ExtDoc_t *	m_pDocR = nullptr;
	WORD				m_uNodePosL = 0;
	WORD				m_uNodePosR = 0;

	void				DebugDumpT ( const char * sName, int iLevel );
};

/// A-and-B streamer
class ExtAnd_c : public ExtTwofer_c
{
public:
						ExtAnd_c ( ExtNode_i * pLeft, ExtNode_i * pRight );
						ExtAnd_c() {} ///< to be used with Init()

	const ExtDoc_t *	GetDocsChunk() override;
	void				CollectHits ( const ExtDoc_t * pDocs ) override;
	NodeEstimate_t		Estimate ( int64_t iTotalDocs ) const override;
	int					GetDocsCount() const override { return m_bEmpty ? 0 : ExtTwofer_c::GetDocsCount(); }
	void				DebugDump ( int iLevel ) override;

private:
	bool				m_bEmpty = false;
};

// AND that returns hits from right node only
class ExtAndRightHits_c : public ExtAnd_c
{
public:
						ExtAndRightHits_c ( ExtNode_i * pLeft, ExtNode_i * pRight ) : ExtAnd_c ( pLeft, pRight ) {}

	int					GetQwords ( ExtQwordsHash_t & hQwords ) override	{ assert(m_pRight); return m_pRight->GetQwords(hQwords); }
	const ExtHit_t *	GetHits ( const ExtDoc_t * pDocs ) override			{ assert(m_pRight); return m_pRight->GetHits(pDocs); }
	void				ResetNode ( const ISphQwordSetup & tSetup ) override;
	void				DebugDump ( int iLevel ) override					{ DebugDumpT ( "ExtAndRightHits", iLevel ); }
};


void ExtAndRightHits_c::ResetNode ( const ISphQwordSetup & tSetup )
{
	assert(m_pRight);
	m_pRight->Reset(tSetup);
	m_pRight.release();
}


struct MultiAndTerm_t
{
	ISphQword *		m_pQword;
	const XQNode_t *	m_pNode;
};


// Collect verified matches for the document consumer.
struct PositionalDocCollector_t
{
	ExtDoc_t *	m_pDocs;
	int			m_iDocs = 0;

	bool NeedsBatch() const { return !m_iDocs; }

	void Add ( RowID_t tRow, DWORD uFields, float fTFIDF )
	{
		m_pDocs[m_iDocs++] = { tRow, uFields, fTFIDF };
	}
};


// Set bits in the requested range and buffer the verified suffix of the last batch.
struct PhraseBitmapCollector_t : PositionalDocCollector_t
{
	const MatchWindow_t &			m_tWindow;
	DWORD *							m_pBits;
	int								m_iRows = 0;

	void Add ( RowID_t tRow, DWORD uFields, float fTFIDF )
	{
		if ( tRow<m_tWindow.m_tMin )
			return;

		if ( tRow>=m_tWindow.m_uEnd )
			return PositionalDocCollector_t::Add ( tRow, uFields, fTFIDF );

		const DWORD uBit = tRow-m_tWindow.m_tBase;
		m_pBits[uBit>>5] |= DWORD(1)<<(uBit&31);
		++m_iRows;
	}
};


template <bool USE_BM25, bool TEST_FIELDS>
class ExtMultiAnd_T : public ExtNode_c
{
public:
						ExtMultiAnd_T ( const VecTraits_T<MultiAndTerm_t> & dTerms, const ISphQwordSetup & tSetup, bool bPositional, const VecTraits_T<MultiAndTerm_t> & dExcluded );
						~ExtMultiAnd_T() override;

	const ExtDoc_t *	GetDocsChunk() override;
	bool				WasStopped() const override { return m_pExecution->IsStopped(); }
	void				CollectHits ( const ExtDoc_t * pDocs ) override;
	void				ResetNode ( const ISphQwordSetup & tSetup ) override;
	int					GetQwords ( ExtQwordsHash_t & hQwords ) override;
	void				SetQwordsIDF ( const ExtQwordsHash_t & hQwords ) override;
	void				GetTerms ( const ExtQwordsHash_t & hQwords, CSphVector<TermPos_t> & dTermDupes ) const override;
	uint64_t			GetWordID () const override;
	bool				GotHitless () override { return false; }
	int					GetDocsCount() const override;
	void				HintRowID ( RowID_t tRowID ) override;
	void				SetCollectHits() override;
	void				DebugDump ( int iLevel ) override;
	NodeEstimate_t		Estimate ( int64_t iTotalDocs ) const override;
	void				SetRowidBoundaries ( const RowIdBoundaries_t & tBoundaries ) override { assert(!m_pProducer); m_tBoundaries = tBoundaries; }

	bool				SetCandidateFilter ( PostingCandidateFilter_c * pFilter ) override;

	PositionalMatcher_t	GetPositionalMatcher ( bool bProximity ) const override;

private:
	static constexpr int MAX_LAZY_PHRASE_TERMS = 8;

	struct NodeInfo_t
	{
		ISphQword *		m_pQword {nullptr};
		bool			m_bHitsOver {false};

		float			m_fIDF {0.0f};
		WORD			m_uNodepos {0};
		int				m_iAtomPos {0};
		FieldMask_t		m_dQueriedFields;
		bool			m_bHasWideFields {false};
		bool			m_bNotWeighted {true};

		void			UpdateWideFieldFlag ( const ISphQwordSetup & tSetup );
	};

	struct StoredMultiHit_t
	{
		CSphFixedVector<SphOffset_t>	m_dHitlistOffsets;
		RowID_t							m_tRowID;

		// don't change to default ctr, centos6 will fail to compile!
		StoredMultiHit_t () : m_dHitlistOffsets ( 0 ) {}
	};

	template<bool PROXIMITY>
	static int			MatchPositionalBatch ( ExtNode_i * pNode, ExtDoc_t * pMatches, int iMaxGap );
	static MatchWindowResult_t FillPhraseOr ( ExtNode_i * pNode, const MatchWindow_t & tWindow, DWORD * pBits, ExtDoc_t * pNext, const PostingWindowContext_c & tContext );
	static std::optional<MatchProbeResult_t> ProbePhraseRow ( ExtNode_i * pNode, RowID_t tRow );

	std::optional<MatchProbeResult_t> ProbePhrase ( RowID_t tRow );

	// Fetch candidates until a batch yields a match or the producer is exhausted.
	template<bool PROXIMITY>
	int					NextPositionalMatches ( ExtDoc_t * pMatches, int iMaxGap );

	// Verify two-term candidates directly from the producer's hit references.
	template<bool PROXIMITY, typename OUTPUT>
	void				MatchPairs ( OUTPUT & tOutput, int iMaxGap, const PostingWindowContext_c * pContext=nullptr );

	template<bool PROXIMITY>
	int					MatchDocs ( const ExtDoc_t * pDocs, ExtDoc_t * pMatches, int iMaxGap );

	// Verify exact phrases from candidate rows and their per-term hit references.
	void				MatchPhraseCandidates ( PhraseBitmapCollector_t & tOutput, const PostingWindowContext_c & tContext );

	// Check a two-term phrase or proximity constraint against a pair of tagged hit references.
	template<bool PROXIMITY>
	DWORD				MatchPairPositions ( SphOffset_t iLeft, SphOffset_t iRight, int iMaxGap, DWORD & uReads, int64_t & iHits );

	// Verify a phrase or proximity match in one document. Return the first matching field's bit, or zero on a miss.
	template<bool PROXIMITY>
	DWORD				MatchDocPositions ( const SphOffset_t * pRefs, bool bCheckInlineHits, int iMaxGap, DWORD & uReads, int64_t & iHits );

	// Walk the terms' hitlists to find the first set of positions satisfying the phrase or proximity constraint in one field.
	template<bool PROXIMITY>
	DWORD				MatchHitlistPositions ( const SphOffset_t * pRefs, int iMaxGap, DWORD & uReads, int64_t & iHits );

	// Match two sorted inline hitlists in a common field, advancing only the earlier position.
	template<bool PROXIMITY>
	DWORD				MatchInlinePair ( postings::HitRef_c tLeft, postings::HitRef_c tRight, int iMaxGap, int64_t & iHits ) const;

	// Search an external hitlist within iMaxGap of a single inline position.
	DWORD				MatchAnchoredProximity ( int iAnchor, Hitpos_t uAnchor, postings::HitRef_c tOtherRef, int iMaxGap, DWORD & uReads, int64_t & iHits );

	// Use a single inline hit to determine the required position of every other term in an exact phrase.
	std::optional<DWORD>	MatchAnchoredPhrase ( const SphOffset_t * pRefs, DWORD & uReads, int64_t & iHits );

	struct HitInfo_t
	{
		ISphQword * m_pQword;
		WORD		m_uNodePos;
		WORD		m_uQueryPos;
		Hitpos_t	m_uHitpos;
		int			m_iNode;
	};

	struct SelectivitySorter_t
	{
		bool IsLess ( const NodeInfo_t & tA, const NodeInfo_t & tB ) const { return tA.m_pQword->m_iDocs < tB.m_pQword->m_iDocs; }
	};

	struct HitWithQpos_t
	{
		int			m_iNode;
		Hitpos_t	m_uHit;
		WORD		m_uQueryPos;

					HitWithQpos_t() = default;
					HitWithQpos_t ( int iNode, Hitpos_t uHit, WORD uQueryPos );

		static bool	IsLess ( const HitWithQpos_t & a, const HitWithQpos_t & b ) { return ( a.m_uHit<b.m_uHit ) || ( a.m_uHit==b.m_uHit && a.m_uQueryPos<=b.m_uQueryPos ); }
	};


	std::unique_ptr<PostingProducer_i> m_pProducer;
	RowID_t							m_tProducerHint = 0;

	std::unique_ptr<PostingProducer_i> CreateProducer ( PostingCandidateFilter_c * pFilter );
	bool				CheckContinue ( const PostingWindowContext_c * pContext=nullptr );
	bool				GatherDocs ( PostingCandidateBatch_t tRows, int iStart );

	bool							m_bCollectHits {false};
	CSphVector<NodeInfo_t>			m_dNodes;
	CSphVector<NodeInfo_t>			m_dExcluded;
	CSphVector<StoredMultiHit_t>	m_dStoredHits;
	int								m_iNodesSet {0};
	int64_t							m_iTotalDocs = 0;
	DWORD							m_uPhraseFields = UINT32_MAX;	// Fields accepted by every term in the phrase.
	RowIdBoundaries_t				m_tBoundaries;

	QueryExecution_c *				m_pExecution = nullptr;
	CSphQueryStats *				m_pStats {nullptr};

	CSphFixedVector<uint64_t>		m_dWordIds;
	CSphQueue<HitWithQpos_t, HitWithQpos_t > m_tQueue;

	int					GetQword ( NodeInfo_t & tNode, ExtQwordsHash_t & hQwords );
	FORCE_INLINE void	PushNextHit ( int iNode );
	FORCE_INLINE void	CopySingleHits ( const StoredMultiHit_t & tStoredHit );
	FORCE_INLINE void	MergeHitsN ( const StoredMultiHit_t & tStoredHit );
	FORCE_INLINE void	MergeHits2 ( const StoredMultiHit_t & tStoredHit );
	FORCE_INLINE void	MergeHits3 ( const StoredMultiHit_t & tStoredHit );
	void				MergeHits4 ( const StoredMultiHit_t & tStoredHit );

	void				InitHitMerge ( HitInfo_t & tHitInfo, int iNode, const StoredMultiHit_t & tStoredHit );
	void				PrefetchMatchedHits ( const ExtDoc_t * pMatched, const StoredMultiHit_t * pStoredHit ) const;
	void				DoHitMerge ( RowID_t tRowID, HitInfo_t & tLeft, HitInfo_t & tRight );
	void				DoHitMerge ( RowID_t tRowID, HitInfo_t & tHit1, HitInfo_t & tHit2, HitInfo_t & tHit3 );
	void				CopyHits ( RowID_t tRowID, HitInfo_t & tHitInfo, int iNode );
	FORCE_INLINE void	AddHit ( RowID_t tRowID, HitInfo_t & tHit );

	static bool			IsHitLess ( const HitInfo_t & tLeft, const HitInfo_t & tRight ) { return tLeft.m_uHitpos<tRight.m_uHitpos || ( tLeft.m_uHitpos==tRight.m_uHitpos && tLeft.m_uQueryPos<=tRight.m_uQueryPos ); }
};


class ExtAndZonespanned_c : public ExtAnd_c
{
	friend class ExtAndZonespan_c;

public:
	void				CollectHits ( const ExtDoc_t * pDocs ) override;
	void				DebugDump ( int iLevel ) override;

protected:
	bool				IsSameZonespan ( const ExtHit_t * pHit1, const ExtHit_t * pHit2 ) const;

	ISphZoneCheck *		m_pZoneChecker = nullptr;
	CSphVector<int>		m_dZones;
};


class ExtAndZonespan_c : public ExtConditional_T < TERM_POS_NONE, ExtAndZonespanned_c >
{
public:
	ExtAndZonespan_c ( ExtNode_i * pFirst, ExtNode_i * pSecond, const ISphQwordSetup & tSetup, const XQNode_t * pNode )
		: ExtConditional_T<TERM_POS_NONE,ExtAndZonespanned_c> ( NULL, pNode, tSetup )
	{
		m_tNode.Init ( pFirst, pSecond );
		m_tNode.m_pZoneChecker = tSetup.m_pZoneChecker;
		m_tNode.m_dZones = pNode->m_dSpec.m_dZones;
	}
};


/// A-or-B streamer
class ExtOr_c : public ExtTwofer_c
{
public:
						ExtOr_c ( ExtNode_i * pLeft, ExtNode_i * pRight );
	void				SetFlatTerms ( const std::vector<ExtNode_i *> & dTerms );
	MatchCapabilities_t	GetMatchCapabilities ( const PostingWindowContext_c & tContext ) const override;
	CountWindowIterator_i * GetCountWindows() override;
	static ExtOr_c *	CreateMixed ( const XQNode_t & tRoot, const ISphQwordSetup & tSetup, const RowIdBoundaries_t * pBounds, bool bCountOnly );
	void				SetRowidBoundaries ( const RowIdBoundaries_t & tBounds ) override;
	void				HintRowID ( RowID_t tRow ) override;
	void				SetCollectHits() override;

	void				ResetNode ( const ISphQwordSetup & tSetup ) override;
	bool				SetCandidateFilter ( PostingCandidateFilter_c * pFilter ) override;
	const ExtDoc_t *	GetDocsChunk() override;
	void				CollectHits ( const ExtDoc_t * pDocs ) override;
	void				DebugDump ( int iLevel ) override;
	NodeEstimate_t		Estimate ( int64_t iTotalDocs ) const override;

private:
	struct Term_t
	{
		ExtNode_i *		m_pNode;
		const ExtDoc_t *	m_pDoc = nullptr;
		bool			m_bEOF = false;
	};

	std::unique_ptr<MatchWindow_c> CreateMembershipCursor ( const PostingWindowContext_c & tContext ) override;

	class Matcher_c;
	std::unique_ptr<Matcher_c>	m_pMatcher;

	std::unique_ptr<PostingCandidateFilter_c> m_pRightFilter;
	std::vector<Term_t>	m_dTerms;
	bool				m_bStopped = false;

	bool	RefillTerm ( Term_t & tTerm );
	int		MergeFlatDocs();
	template<int TERMS>
	int		MergeFlatDocs();
};


/// A-maybe-B streamer
class ExtMaybe_c : public ExtOr_c
{
public:
						ExtMaybe_c ( ExtNode_i * pLeft, ExtNode_i * pRight );

	bool				SetCandidateFilter ( PostingCandidateFilter_c * ) override { return false; }
	const ExtDoc_t *	GetDocsChunk() override;
	void				DebugDump ( int iLevel ) override;

private:
	// MAYBE only emits rows from the left operand.
	MatchCapabilities_t	GetMatchCapabilities ( const PostingWindowContext_c & ) const override { return {}; }
	std::unique_ptr<MatchWindow_c> CreateMembershipCursor ( const PostingWindowContext_c & tContext ) override { return CreateDocsToWindowAdapter ( *this, tContext ); }
};


/// A-and-not-B streamer
class ExtAndNot_c : public ExtTwofer_c
{
public:
						ExtAndNot_c ( ExtNode_i * pLeft, ExtNode_i * pRight );

	const ExtDoc_t *	GetDocsChunk() override;
	void				CollectHits ( const ExtDoc_t * pDocs ) override;
	void				ResetNode ( const ISphQwordSetup & tSetup ) override;
	void				SetCollectHits() override;
	void				DebugDump ( int iLevel ) override;

protected:
	bool				m_bPassthrough {false};
};


/// generic operator over N nodes
class ExtNWay_c : public ExtNode_c, public BufferedNode_c
{
public:
						ExtNWay_c ( int iAtomPos, const ISphQwordSetup & tSetup );
						~ExtNWay_c() override;

	bool				WasStopped() const override { return m_pNode && m_pNode->WasStopped(); }
	void				ResetNode ( const ISphQwordSetup & tSetup ) override;
	int					GetQwords ( ExtQwordsHash_t & hQwords ) override;
	void				SetQwordsIDF ( const ExtQwordsHash_t & hQwords ) override;
	void				GetTerms ( const ExtQwordsHash_t & hQwords, CSphVector<TermPos_t> & dTermDupes ) const override;
	bool				GotHitless () override { return false; }
	void				HintRowID ( RowID_t tRowID ) override;
	uint64_t			GetWordID() const override;
	NodeEstimate_t		Estimate ( int64_t iTotalDocs ) const override { assert(m_pNode); return m_pNode->Estimate(iTotalDocs); }
	void				SetRowidBoundaries ( const RowIdBoundaries_t & tBoundaries ) override { assert(m_pNode); m_pNode->SetRowidBoundaries(tBoundaries); }
	bool				SetCandidateFilter ( PostingCandidateFilter_c * pFilter ) override { return m_pNode && m_pNode->SetCandidateFilter(pFilter); }

protected:
	ExtNode_i *			m_pNode	{nullptr};					///< my and-node for all the terms
	const ExtDoc_t *	m_pDocs	{nullptr};					///< current docs chunk from and-node
	const ExtHit_t *	m_pHits	{nullptr};					///< current hits chunk from and-node

	inline void			ConstructNode ( const CSphVector<ExtNode_i *> & dNodes, const CSphVector<WORD> & dPositions, const ISphQwordSetup & tSetup );
};


struct ExtNodeTF_fn
{
	bool IsLess ( ExtNode_i * pA, ExtNode_i * pB ) const
	{
		return pA->GetDocsCount() < pB->GetDocsCount();
	}
};


struct ExtNodeTFExt_fn
{
	const CSphVector<ExtNode_i *> & m_dNodes;

	explicit ExtNodeTFExt_fn ( const CSphVector<ExtNode_i *> & dNodes )
		: m_dNodes ( dNodes )
	{}

	ExtNodeTFExt_fn ( const ExtNodeTFExt_fn & rhs )
		: m_dNodes ( rhs.m_dNodes )
	{}

	bool IsLess ( WORD uA, WORD uB ) const
	{
		return m_dNodes[uA]->GetDocsCount() < m_dNodes[uB]->GetDocsCount();
	}

private:
	const ExtNodeTFExt_fn & operator = ( const ExtNodeTFExt_fn & )
	{
		return *this;
	}
};

/// FSM is Finite State Machine
template < class FSM >
class ExtNWay_T : public ExtNWay_c, private FSM
{
public:
						ExtNWay_T ( const CSphVector<ExtNode_i *> & dNodes, const XQNode_t & tNode, const ISphQwordSetup & tSetup );
						ExtNWay_T ( ExtNode_i * pAnd, const VecTraits_T<int> & dAtomPos, const XQNode_t & tNode, const ISphQwordSetup & tSetup );

	const ExtDoc_t *	GetDocsChunk() override;
	void				SetCollectHits() override;
	void				CollectHits ( const ExtDoc_t * pDocs ) override;
	void				DebugDump ( int iLevel ) override;
	MatchCapabilities_t	GetMatchCapabilities ( const PostingWindowContext_c & tContext ) const override;

private:
	PositionalMatcher_t	SelectPositionalMatcher() const;
	std::unique_ptr<MatchWindow_c> CreateMembershipCursor ( const PostingWindowContext_c & tContext ) override;

	template<bool COLLECT_HITS>
	const ExtDoc_t *	GetDocsChunkImpl();
};


class FSMphrase_c
{
	template<bool,bool>
	friend class ExtMultiAnd_T;

protected:
	struct State_t
	{
		int m_iTagQword;
		DWORD m_uExpHitposWithField;
	};

	CSphVector<int>			m_dQposDelta;			///< next expected qpos delta for each existing qpos (for skipped stopwords case)
	CSphVector<int>			m_dAtomPos;				///< lets use it as finite automata states and keep references on it
	CSphVector<State_t>		m_dStates;				///< pointers to states of finite automata
	DWORD					m_uQposMask {0};
	bool					m_bCollectHits = false;


							FSMphrase_c ( const VecTraits_T<int> & dAtomPos, const XQNode_t & tNode, const ISphQwordSetup & tSetup );

	inline bool				HitFSM ( const ExtHit_t* pHit, CSphVector<ExtHit_t> & dHits );
	inline void				ResetFSM();

	static const char *		GetName() { return "ExtPhrase"; }
};

/// exact phrase streamer
using ExtPhrase_c = ExtNWay_T<FSMphrase_c>;

/// proximity streamer
class FSMproximity_c
{
protected:
	bool						m_bCollectHits = false;
	int						m_iMaxDistance;
	DWORD					m_uWordsExpected;
	DWORD					m_uMinQpos;
	DWORD					m_uQLen;
	DWORD					m_uExpPos = 0;
	CSphVector<DWORD>		m_dProx; // proximity hit position for i-th word
	CSphVector<int> 		m_dDeltas; // used for weight calculation
	DWORD					m_uWords = 0;
	int						m_iMinQindex = 65535;
	DWORD					m_uQposMask = 0;


							FSMproximity_c ( const VecTraits_T<int> & dAtomPos, const XQNode_t & tNode, const ISphQwordSetup & tSetup );

	inline bool				HitFSM ( const ExtHit_t * pHit, CSphVector<ExtHit_t> & dHits );
	inline void				ResetFSM();

	static const char *		GetName() { return "ExtProximity"; }
};

/// exact phrase streamer
using ExtProximity_c = ExtNWay_T<FSMproximity_c>;

/// proximity streamer
class FSMmultinear_c
{
protected:
	int						m_iNear;			///< the NEAR distance
	DWORD					m_uPrelastP = 0;
	DWORD					m_uPrelastML = 0;
	DWORD					m_uPrelastSL = 0;
	DWORD					m_uPrelastW = 0;
	DWORD					m_uLastP = 0;		///< position of the last hit
	DWORD					m_uLastML = 0;		///< the length of the previous hit
	DWORD					m_uLastSL = 0;		///< the length of the previous hit in Query
	DWORD					m_uLastW = 0;		///< last weight
	DWORD					m_uWordsExpected;	///< now many hits we're expect
	DWORD					m_uWeight = 0;		///< weight accum
	DWORD					m_uFirstHit = 0;	///< hitpos of the beginning of the match chain
	WORD					m_uFirstNpos = 0;	///< N-position of the head of the chain
	WORD					m_uFirstQpos = 65535;		///< Q-position of the head of the chain (for twofers)
	CSphVector<WORD>		m_dNpos;			///< query positions for multinear
	CSphVector<ExtHit_t>	m_dRing;			///< ring buffer for multihit data
	int						m_iRing = 0;		///< the head of the ring
	bool					m_bTwofer;			///< if we have 2- or N-way NEAR
	bool					m_bQposMask;


							FSMmultinear_c ( const VecTraits_T<int> & dAtomPos, const XQNode_t & tNode, const ISphQwordSetup & tSetup );

	inline bool				HitFSM ( const ExtHit_t * pHit, CSphVector<ExtHit_t> & dHits );
	inline void				ResetFSM();

	static const char *		GetName() { return "ExtMultinear"; }

private:
	inline int				RingTail() const;
	inline void				Add2Ring ( const ExtHit_t * pHit );
	inline void				ShiftRing();
};

/// exact phrase streamer
using ExtMultinear_c = ExtNWay_T<FSMmultinear_c>;

/// quorum streamer
class ExtQuorum_c : public ExtNode_c, public BufferedNode_c
{
	friend struct QuorumNodeAtomPos_fn;

public:
						ExtQuorum_c ( CSphVector<ExtNode_i*> & dQwords, const XQNode_t & tNode, const ISphQwordSetup & tSetup );
						~ExtQuorum_c() override;

	void				ResetNode ( const ISphQwordSetup & tSetup ) override;
	const ExtDoc_t *	GetDocsChunk() override;
	void				SetCollectHits() override;
	void				CollectHits ( const ExtDoc_t * pDocs ) override;
	int					GetQwords ( ExtQwordsHash_t & hQwords ) override;
	void				SetQwordsIDF ( const ExtQwordsHash_t & hQwords ) override;
	void				GetTerms ( const ExtQwordsHash_t & hQwords, CSphVector<TermPos_t> & dTermDupes ) const override;
	uint64_t			GetWordID () const override;
	bool				GotHitless () override { return false; }
	void				HintRowID ( RowID_t tRowID ) override;
	NodeEstimate_t		Estimate ( int64_t iTotalDocs ) const override;
	void				SetRowidBoundaries ( const RowIdBoundaries_t & tBoundaries ) override;

	static int			GetThreshold ( const XQNode_t & tNode, int iQwords );

private:
	struct TermTuple_t
	{
		ExtNode_i *			m_pTerm;		///< my children nodes (simply ExtTerm_c for now, not true anymore)
		const ExtDoc_t *	m_pCurDoc = nullptr;	///< current positions into children doclists
		const ExtHit_t *	m_pCurHit = nullptr;	///< current positions into children hitlists
		int					m_iCount;		///< terms count in case of dupes
	};

	CSphVector<TermTuple_t>	m_dInitialChildren;			///< my children nodes (simply ExtTerm_c for now)
	CSphVector<TermTuple_t>	m_dChildren;
	int						m_iThresh;					///< keyword count threshold
	bool					m_bHasDupes = false;
	bool					m_bCollectHits = false;

	bool				FetchChildDocs ( TermTuple_t & tChild );
	bool				CollectMatchingHits ( RowID_t tRowID, int iQuorum );
	int					CountQuorum ( bool bFixDupes );
};


/// A-B-C-in-this-order streamer
class ExtOrder_c : public ExtNode_c, public BufferedNode_c
{
public:
								ExtOrder_c ( const CSphVector<ExtNode_i *> & dChildren, const ISphQwordSetup & tSetup );
								~ExtOrder_c() override;

	void						ResetNode ( const ISphQwordSetup & tSetup ) override;
	const ExtDoc_t *			GetDocsChunk() override;
	void						CollectHits ( const ExtDoc_t * pDocs ) override;
	int							GetQwords ( ExtQwordsHash_t & hQwords ) override;
	void						SetQwordsIDF ( const ExtQwordsHash_t & hQwords ) override;
	void						GetTerms ( const ExtQwordsHash_t & hQwords, CSphVector<TermPos_t> & dTermDupes ) const override;
	bool						GotHitless () override { return false; }
	uint64_t					GetWordID () const override;
	void						HintRowID ( RowID_t tRowID ) override;
	NodeEstimate_t				Estimate ( int64_t iTotalDocs ) const override;
	void						SetRowidBoundaries ( const RowIdBoundaries_t & tBoundaries ) override;

protected:
	CSphVector<ExtNode_i *>		m_dChildren;
	CSphVector<const ExtDoc_t*>	m_dChildDocsChunk;	///< last document chunk (for hit fetching)
	CSphVector<const ExtDoc_t*>	m_dChildDoc;		///< current position in document chunk
	CSphVector<const ExtHit_t*>	m_dChildHit;		///< current position in hits chunk
	bool						m_bDone;

	int							GetChildIdWithNextHit ( RowID_t tRowID );	///< get next hit within given document, and return its child-id
	bool						GetMatchingHits ( RowID_t tRowID );			///< process candidate hits and stores actual matches while we can
};


/// same-text-unit streamer
/// (aka, A and B within same sentence, or same paragraph)
template <bool ROWID_LIMITS>
class ExtUnit_T : public ExtNode_c, public BufferedNode_c
{
public:
						ExtUnit_T ( ExtNode_i * pFirst, ExtNode_i * pSecond, const FieldMask_t& dFields, const ISphQwordSetup & tSetup, const char * sUnit );
						~ExtUnit_T() override;

	const ExtDoc_t *	GetDocsChunk() override;
	void				CollectHits ( const ExtDoc_t * pDocs ) override;
	void				ResetNode ( const ISphQwordSetup & tSetup ) override;
	int					GetQwords ( ExtQwordsHash_t & hQwords ) override;
	void				SetQwordsIDF ( const ExtQwordsHash_t & hQwords ) override;
	void				GetTerms ( const ExtQwordsHash_t & hQwords, CSphVector<TermPos_t> & dTermDupes ) const override;
	uint64_t			GetWordID () const override;
	bool				GotHitless () override { return false; }
	void				HintRowID ( RowID_t tRowID ) override;
	void				DebugDump ( int iLevel ) override;
	NodeEstimate_t		Estimate ( int64_t iTotalDocs ) const override;
	void				SetRowidBoundaries ( const RowIdBoundaries_t & tBoundaries ) override;

protected:
	void				FilterHits ( const ExtDoc_t * pDoc1, const ExtDoc_t * pDoc2, const ExtHit_t * & pHit1, const ExtHit_t * & pHit2, const ExtHit_t * & pDotHit, DWORD uSentenceEnd, RowID_t tRowID, int & iDoc );

private:
	ExtNode_i *			m_pArg1 {nullptr};		///< left arg
	ExtNode_i *			m_pArg2 {nullptr};		///< right arg
	ExtNode_i *			m_pDot {nullptr};		///< dot positions

	const ExtDoc_t *	m_pDocs1 {nullptr};		///< last chunk start
	const ExtDoc_t *	m_pDocs2 {nullptr};		///< last chunk start
	const ExtDoc_t *	m_pDotDocs {nullptr};	///< last chunk start
	const ExtDoc_t *	m_pDoc1 {nullptr};		///< current in-chunk ptr
	const ExtDoc_t *	m_pDoc2 {nullptr};		///< current in-chunk ptr
	const ExtDoc_t *	m_pDotDoc {nullptr};	///< current in-chunk ptr
	const ExtHit_t *	m_pHit1 {nullptr};		///< current in-chunk ptr
	const ExtHit_t *	m_pHit2 {nullptr};		///< current in-chunk ptr
	const ExtHit_t *	m_pDotHit {nullptr};	///< current in-chunk ptr

	// need to keep this between GetDocsChunk
	// as one call of GetDocsChunk might fetch m_pDotDocs
	// but fetch m_pDotHit many calls later
	bool m_bNeedDotHits = false;
};


class ExtNotNear_c : public ExtTwofer_c, public BufferedNode_c
{
public:
						ExtNotNear_c ( ExtNode_i * pMust, ExtNode_i * pNot, int iDist );

	const ExtDoc_t *	GetDocsChunk() override;
	void				CollectHits ( const ExtDoc_t * pDocs ) override;
	void				ResetNode ( const ISphQwordSetup & tSetup ) override;
	void				DebugDump ( int iLevel ) override;

private:
	const int			m_iDist = 1;
	CSphString			m_sNodeName;
	const ExtHit_t *	m_pHitL = nullptr;
	const ExtHit_t *	m_pHitR = nullptr;

	bool				FilterHits ( RowID_t tRowID, const ExtHit_t * & pMust, const ExtHit_t * & pNot ); // returns true if doc has matched hits
};


//////////////////////////////////////////////////////////////////////////


static ISphQword * CreateQueryWord ( const XQKeyword_t & tWord, const ISphQwordSetup & tSetup, DictRefPtr_c pZonesDict = nullptr )
{
	if ( !pZonesDict )
		pZonesDict = tSetup.Dict();

	assert ( tSetup.m_tKeywordBuf.GetLength()>=GetKeywordBufSize ( pZonesDict->GetSettings().GetDictFormat() ) );
	BYTE * pWordBuf = tSetup.m_tKeywordBuf.Begin();
	const int iWordBufLen = tSetup.m_tKeywordBuf.GetLength();

	ISphQword * pWord = tSetup.QwordSpawn ( tWord );
	pWord->m_sWord = tWord.m_sWord;

	int iWordBytes = Min ( tWord.m_sWord.Length(), iWordBufLen-1 );
	memcpy ( pWordBuf, tWord.m_sWord.cstr(), iWordBytes );
	pWordBuf[iWordBytes] = '\0';

	pWord->m_uWordID = tWord.m_bMorphed
		? pZonesDict->GetWordIDNonStemmed ( pWordBuf )
		: pZonesDict->GetWordID ( pWordBuf );
	pWord->m_sDictWord.SetBinary ( (const char*)pWordBuf, (int)strlen ( (const char*)pWordBuf ) );

	pWord->m_bExpanded = tWord.m_bExpanded;
	pWord->m_sQwordKey = tWord.m_sQwordKey;
	tSetup.QwordSetup ( pWord );

	if ( tWord.m_bFieldStart && tWord.m_bFieldEnd )	pWord->m_iTermPos = TERM_POS_FIELD_STARTEND;
	else if ( tWord.m_bFieldStart )					pWord->m_iTermPos = TERM_POS_FIELD_START;
	else if ( tWord.m_bFieldEnd )					pWord->m_iTermPos = TERM_POS_FIELD_END;
	else											pWord->m_iTermPos = TERM_POS_NONE;

	pWord->m_fBoost = tWord.m_fBoost;
	pWord->m_iAtomPos = tWord.m_iAtomPos;
	return pWord;
}


void ExtNode_i::Reset ( const ISphQwordSetup & tSetup )
{
	ReleaseWindow();
	ResetNode(tSetup);
}


bool ExtNode_i::BindWindow ( const PostingWindowContext_c & tContext )
{
	if ( m_pMembership )
		return false;

	m_pMembership = CreateMembershipCursor(tContext);
	return bool(m_pMembership);
}


std::unique_ptr<MatchWindow_c> ExtNode_i::CreateMembershipCursor ( const PostingWindowContext_c & tContext )
{
	return CreateDocsToWindowAdapter ( *this, tContext );
}


// Adapts any membership-window producer to sorted, unranked document chunks.
// The source is exclusively owned and its window capability is not forwarded.
class WindowDocsAdapter_c final : public WindowDocsAdapter_i
{
public:
	explicit WindowDocsAdapter_c ( std::unique_ptr<QueryNode_i> pSource )
		: m_pSource ( std::move(pSource) )
		, m_pWindows ( m_pSource->GetCountWindows() )
	{
		assert ( m_pWindows && !m_pSource->GetDocsNode() );
	}

	const ExtDoc_t * GetDocsChunk() override
	{
		if ( !m_pWindows->CheckContinue() )
			return nullptr;

		const int iDocs = m_tDocs.Read ( m_dDocs, m_tBounds, [this] { return m_pWindows->NextWindow(); } );
		m_dDocs[iDocs].m_tRowID = INVALID_ROWID;

#if QDEBUG
		PrintDocsChunk ( iDocs, GetAtomPos(), m_dDocs, "window-adapter", this );
#endif
		return iDocs ? m_dDocs : nullptr;
	}

	void ResetNode ( const ISphQwordSetup & tSetup ) override
	{
		m_tDocs.Reset();
		m_tBounds = m_tInitialBounds;
		m_pSource->Reset(tSetup);
	}

	void HintRowID ( RowID_t tRow ) override
	{
		m_tBounds.m_tMinRowID = Max ( m_tBounds.m_tMinRowID, tRow );
		m_tDocs.HintRowID(tRow);
		m_pSource->HintRowID(tRow);
	}

	void SetRowidBoundaries ( const RowIdBoundaries_t & tBounds ) override
	{
		m_tInitialBounds = m_tBounds = tBounds;
		HintRowID(tBounds.m_tMinRowID);
		m_pSource->SetRowidBoundaries(tBounds);
	}

	std::unique_ptr<QueryNode_i> ReleaseSource() override
	{
		m_tDocs.Reset();
		m_pWindows = nullptr;
		return std::move(m_pSource);
	}

	bool	SetCandidateFilter ( PostingCandidateFilter_c * pFilter ) override { return m_pSource->SetCandidateFilter(pFilter); }
	int		GetQwords ( ExtQwordsHash_t & hWords ) override { return m_pSource->GetQwords(hWords); }
	void	SetQwordsIDF ( const ExtQwordsHash_t & hWords ) override { m_pSource->SetQwordsIDF(hWords); }
	void	GetTerms ( const ExtQwordsHash_t & hWords, CSphVector<TermPos_t> & dTerms ) const override { m_pSource->GetTerms ( hWords, dTerms ); }
	bool	GotHitless() override { return m_pSource->GotHitless(); }
	int		GetDocsCount() const override { return m_pSource->GetDocsCount(); }
	int		GetHitsCount() const override { return 0; }
	uint64_t GetWordID() const override { return m_pSource->GetWordID(); }
	void	SetAtomPos ( int iPos ) override { m_pSource->SetAtomPos(iPos); }
	int		GetAtomPos() const override { return m_pSource->GetAtomPos(); }
	NodeEstimate_t Estimate ( int64_t iTotalDocs ) const override { return m_pSource->Estimate(iTotalDocs); }
	bool	TimeExceeded() const override { return m_pSource->TimeExceeded(); }
	int64_t	GetMaxTimeout() const override { return m_pSource->GetMaxTimeout(); }

	const ExtHit_t * GetHits ( const ExtDoc_t * ) override { assert ( false && "membership-only adapter" ); return nullptr; }
	void	SetCollectHits() override { assert ( false && "membership-only adapter" ); }

	void DebugDump ( int iLevel ) override
	{
		DebugIndent(iLevel);
		printf ( "WindowDocsAdapter\n" );
		m_pSource->DebugDump(iLevel+1);
	}

private:
	std::unique_ptr<QueryNode_i> m_pSource;
	CountWindowIterator_i *	m_pWindows;
	WindowToDocs_c			m_tDocs;
	RowIdBoundaries_t		m_tBounds;
	RowIdBoundaries_t		m_tInitialBounds;
	ExtDoc_t				m_dDocs[MAX_BLOCK_DOCS];
};


std::unique_ptr<WindowDocsAdapter_i> CreateWindowDocsAdapter ( std::unique_ptr<QueryNode_i> pSource )
{
	return std::make_unique<WindowDocsAdapter_c> ( std::move(pSource) );
}


class ExtWindowRoot_c : public WindowNode_i, protected WindowTraversal_c
{
public:
	bool				CheckContinue() override				{ return CheckInterrupted(); }
	void				SetAtomPos ( int iPos ) override		{ m_iAtomPos = iPos; }
	int					GetAtomPos() const override				{ return m_iAtomPos; }
	bool				TimeExceeded() const override			{ return sph::TimeExceeded(m_iMaxTimer); }
	int64_t				GetMaxTimeout() const override			{ return m_iMaxTimer; }

protected:
	explicit ExtWindowRoot_c ( const ISphQwordSetup & tSetup ) : WindowTraversal_c(tSetup) {}

	int					m_iAtomPos = 0;
};


static bool IsSparseWindowTerm ( int64_t iDocs, const ISphQwordSetup & tSetup )
{
	return iDocs && iDocs*32<tSetup.m_pIndex->GetStats().m_iTotalDocuments;
}


// Membership-only boolean windows over disk qwords. Document consumers use WindowDocsAdapter_c.
template<bool IS_AND, bool IS_QUORUM=false>
class ExtWindowBool_T final : public ExtWindowRoot_c
{
	struct Term_t
	{
		std::unique_ptr<ISphQword>			m_pWord;
		std::unique_ptr<QwordWindow_i>		m_pCursor;
		std::unique_ptr<XQKeyword_t>		m_pPackedWord;
		RowID_t								m_tNext = INVALID_ROWID;
		DWORD								m_uFields = 0;

		QwordWindow_i & Matches() const { return *m_pCursor; }
	};

public:
	struct Leaf_t
	{
		const XQKeyword_t * m_pWord;
		DWORD m_uFields;
	};

	ExtWindowBool_T ( const VecTraits_T<Leaf_t> & dLeaves, const ISphQwordSetup & tSetup, const RowIdBoundaries_t * pBounds, int iThreshold=1 )
		: ExtWindowRoot_c(tSetup)
		, m_dTerms ( dLeaves.GetLength() )
		, m_iThreshold(iThreshold)
	{
		ARRAY_FOREACH ( i, m_dTerms )
		{
			auto & tTerm = m_dTerms[i];
			tTerm.m_uFields = dLeaves[i].m_uFields;
			if ( dLeaves[i].m_pWord->m_pPayload )
			{
				tTerm.m_pPackedWord = std::make_unique<XQKeyword_t>(*dLeaves[i].m_pWord);
				SetupPackedTerm ( tTerm, tSetup );
				continue;
			}

			tTerm.m_pWord.reset ( CreateQueryWord ( *dLeaves[i].m_pWord, tSetup ) );
			if ( IS_AND || dLeaves.GetLength()==1 )
				if ( IsSparseWindowTerm ( tTerm.m_pWord->m_iDocs, tSetup ) )
				{
					// Reject at the first sparse clause, before allocating the other
					// cursors/readers. The legacy factory will set up its own qwords.
					m_bDense = false;
					return;
				}

			if constexpr ( IS_QUORUM )
				for ( int j=0; j<i; ++j )
					if ( tTerm.m_pWord->m_sDictWord==m_dTerms[j].m_pWord->m_sDictWord )
					{
						m_bDistinct = false;
						return; // repeated terms require hit-count semantics
					}

			tTerm.m_pCursor = tTerm.m_pWord->CreatePostingWindow ( tTerm.m_uFields, CursorContext() );
		}

		if constexpr ( IS_AND )
			std::sort ( m_dTerms.Begin(), m_dTerms.Begin()+m_dTerms.GetLength(), [] ( const Term_t & a, const Term_t & b ) { return a.m_pWord->m_iDocs<b.m_pWord->m_iDocs; } );

		if ( pBounds )
			SetRowidBoundaries ( *pBounds );
	}

	bool IsDense() const { return m_bDense; }
	bool HasDistinctTerms() const { return m_bDistinct; }
	const char * GetName() const override { return m_dTerms.GetLength()==1 ? "WindowTermCount" : IS_QUORUM ? "WindowQuorumCount" : IS_AND ? "WindowAndCount" : "WindowOrCount"; }

	bool SetCandidateFilter ( PostingCandidateFilter_c * pFilter ) override
	{
		if ( !pFilter )
		{
			m_pProducer.reset();
			m_pOrFilter = nullptr;
			return true;
		}

		if ( m_dTerms.GetLength()!=1 )
		{
			if constexpr ( IS_AND || IS_QUORUM )
				return false;

			m_dFilteredRows.Reset(CountWindow_t::ROWS);
			m_pOrFilter = pFilter;
			return true;
		}

		auto & tTerm = m_dTerms[0];
		TermProducerSetup_t tSetup;
		tSetup.m_tFields.Assign32(tTerm.m_uFields);
		tSetup.m_tContext = CursorContext();
		tSetup.m_pFilter = pFilter;
		tSetup.m_tMin = m_tBounds.m_tMinRowID;
		tSetup.m_uEnd = m_tBounds.m_tMaxRowID==INVALID_ROWID ? INVALID_ROWID : m_tBounds.m_tMaxRowID+1;
		tSetup.m_iCapacity = MAX_BLOCK_DOCS-1;
		m_pProducer = CreateTermProducer ( *tTerm.m_pWord, tSetup );
		return bool(m_pProducer);
	}

	CountWindow_t * NextWindow() override
	{
		if ( m_pOrFilter )
			return FillFilteredOrWindow();

		if ( m_pProducer )
		{
			auto tRows = m_pProducer->NextCandidates(MAX_BLOCK_DOCS-1);
			if ( !tRows.m_iCount )
				return nullptr;

			m_tWindow.m_tBase = tRows.m_pRows[0] & ~(RowID_t(CountWindow_t::ROWS)-1);
			m_tWindow.m_pRows = tRows.m_pRows;
			m_tWindow.m_iRows = tRows.m_iCount;
			return &m_tWindow;
		}

		if constexpr ( IS_QUORUM )
			return FillQuorumWindow();
		else if constexpr ( IS_AND )
			return FillAndWindow();
		else
			return FillOrWindow(m_dTerms);
	}

	void HintRowID ( RowID_t tRow ) override
	{
		m_tBounds.m_tMinRowID = Max ( m_tBounds.m_tMinRowID, tRow );
		m_tFilteredHint = Max ( m_tFilteredHint, tRow );
		if ( m_pProducer )
			m_pProducer->HintRowID(tRow);
	}

	void SetRowidBoundaries ( const RowIdBoundaries_t & tBounds ) override
	{
		assert(!m_pProducer);
		m_tInitialBounds = m_tBounds = tBounds;
		HintRowID ( tBounds.m_tMinRowID );
	}

	void Reset ( const ISphQwordSetup & tSetup ) override
	{
		ResetWindow(tSetup);
		m_pProducer.reset();
		m_pOrFilter = nullptr;
		m_iFilteredRead = m_iFilteredCount = 0;
		m_tFilteredNext = 0;
		m_tFilteredHint = m_tInitialBounds.m_tMinRowID;

		for ( auto & tTerm : m_dTerms )
		{
			if ( tTerm.m_pPackedWord )
			{
				SetupPackedTerm ( tTerm, tSetup );
				tTerm.m_tNext = INVALID_ROWID;
				continue;
			}

			tTerm.m_pWord->Reset();
			const bool bHasDocs = tSetup.QwordSetup ( tTerm.m_pWord.get() );
			tTerm.m_pCursor->Reset ( bHasDocs, CursorContext() );
			tTerm.m_tNext = INVALID_ROWID;
		}
	}

	int GetQwords ( ExtQwordsHash_t & hWords ) override
	{
		int iMax = -1;
		for ( const auto & tTerm : m_dTerms )
		{
			const auto & tWord = *tTerm.m_pWord;
			iMax = Max ( iMax, tWord.m_iAtomPos );
			auto * pExisting = hWords ( tWord.m_sWord );
			if ( pExisting )
			{
				pExisting->m_iQueryPos = Min ( pExisting->m_iQueryPos, tWord.m_iAtomPos );
				continue;
			}

			ExtQword_t tInfo;
			tInfo.m_sWord = tWord.m_sWord;
			tInfo.m_sDictWord = tWord.m_sDictWord;
			tInfo.m_iDocs = tWord.m_iDocs;
			tInfo.m_iHits = tWord.m_iHits;
			tInfo.m_iQueryPos = tWord.m_iAtomPos;
			tInfo.m_fIDF = -1.0f;
			tInfo.m_fBoost = tWord.m_fBoost;
			tInfo.m_bExpanded = tWord.m_bExpanded;
			tInfo.m_bExcluded = false;
			hWords.Add ( tInfo, tWord.m_sWord );
		}

		return iMax;
	}

	void SetQwordsIDF ( const ExtQwordsHash_t & ) override {}
	void GetTerms ( const ExtQwordsHash_t & hWords, CSphVector<TermPos_t> & dTerms ) const override
	{
		for ( const auto & tTerm : m_dTerms )
		{
			const auto & tWord = *tTerm.m_pWord;
			dTerms.Add ( { (WORD)hWords[tWord.m_sWord].m_iQueryPos, (WORD)tWord.m_iAtomPos } );
		}
	}

	bool GotHitless() override { return false; }
	uint64_t GetWordID() const override { return 0; } // root-only, never used as a quorum child
	void DebugDump ( int iLevel ) override
	{
		DebugIndent ( iLevel );
		printf ( "%s (count only, %d terms)\n", GetName(), m_dTerms.GetLength() );
	}

	NodeEstimate_t Estimate ( int64_t iTotalDocs ) const override
	{
		if constexpr ( IS_AND )
		{
			if ( iTotalDocs<=0 )
				return { 0.0f, 0, m_dTerms.GetLength() };

			NodeEstimate_t tResult { 0.0f, 0, 0 };
			for ( const auto & tTerm : m_dTerms )
			{
				NodeEstimate_t tRight { float(tTerm.m_pWord->m_iDocs)*COST_SCALE*55.0f, tTerm.m_pWord->m_iDocs, 1 };
				if ( !tResult.m_iTerms )
					tResult = tRight;
				else
				{
					tResult.m_fCost = CalcFTIntersectCost ( tResult, tRight, iTotalDocs, MAX_BLOCK_DOCS, MAX_BLOCK_DOCS );
					tResult.m_iDocs = iTotalDocs>0 ? Min ( Min ( tResult.m_iDocs, tRight.m_iDocs ), int64_t ( double(tResult.m_iDocs)*tRight.m_iDocs/iTotalDocs ) ) : 0;
					++tResult.m_iTerms;
				}
			}

			return tResult;
		}

		if constexpr ( IS_QUORUM )
		{
			NodeEstimate_t tResult { 0.0f, 0, 0 };
			for ( const auto & tTerm : m_dTerms )
				tResult += NodeEstimate_t { float(tTerm.m_pWord->m_iDocs)*COST_SCALE*60.0f, tTerm.m_pWord->m_iDocs, 1 };

			return tResult;
		}

		if ( m_dTerms.GetLength()==1 )
			return { float(m_dTerms[0].m_pWord->m_iDocs)*COST_SCALE*60.0f, m_dTerms[0].m_pWord->m_iDocs, 1 };

		// Preserve the legacy OR estimate until a measured window cost model is available.
		NodeEstimate_t tResult { 0.0f, 0, 0 };
		for ( const auto & tTerm : m_dTerms )
		{
			const int64_t iDocs = tTerm.m_pWord->m_iDocs;
			const int64_t iIntersection = iTotalDocs ? int64_t ( float(tResult.m_iDocs)/iTotalDocs*float(iDocs) ) : 0;
			tResult.m_fCost += float(iDocs)*COST_SCALE*55.0f;
			if ( tResult.m_iTerms )
				tResult.m_fCost += float(tResult.m_iDocs+iDocs)*COST_SCALE*10.0f;
			tResult.m_iDocs += iDocs-iIntersection;
			++tResult.m_iTerms;
		}
		return tResult;
	}

private:
	PostingCandidateFilter_c * m_pOrFilter = nullptr;
	CSphFixedVector<RowID_t> m_dFilteredRows { 0 };
	int						m_iFilteredRead = 0;
	int						m_iFilteredCount = 0;
	RowID_t					m_tFilteredNext = 0;
	RowID_t					m_tFilteredHint = 0;
	CSphFixedVector<Term_t> m_dTerms;
	std::unique_ptr<PostingProducer_i> m_pProducer;
	int						m_iThreshold = 1;
	bool					m_bDistinct = true;
	bool					m_bDense = true;

	void SetupPackedTerm ( Term_t & tTerm, const ISphQwordSetup & tSetup )
	{
		// Packed qwords advance across several doclists. Reopen the first one on reset.
		tTerm.m_pCursor.reset();
		tTerm.m_pWord.reset ( CreateQueryWord ( *tTerm.m_pPackedWord, tSetup ) );
		tTerm.m_pCursor = CreatePackedExpansionWindow ( *tTerm.m_pWord, tTerm.m_uFields, CursorContext() );
	}


	// Only candidates surviving the materialized clauses are probed. A cursor
	// that jumps ahead lets us discard all candidates before its next posting.
	bool ProbeCandidates ( int iFirstTerm )
	{
		RowID_t tSkipTo = 0;
		for ( int iWord=0; iWord<CountWindow_t::WORDS; ++iWord )
		{
			DWORD uBits = m_tWindow.m_dBits[iWord];
			while ( uBits )
			{
				const DWORD uBit = uBits & (DWORD(0)-uBits);
				uBits &= uBits-1;
				const RowID_t tRow = m_tWindow.m_tBase+iWord*32+sphLog2(uBit)-1;
				bool bMatch = tRow>=tSkipTo;
				for ( int i=iFirstTerm; bMatch && i<m_dTerms.GetLength(); ++i )
				{
					const auto tResult = m_dTerms[i].m_pCursor->Probe(tRow);
					m_bStopped |= tResult.m_tState.m_bStopped;
					if ( m_bStopped )
						return false;

					bMatch = tResult.m_bMatch;
					if ( !bMatch )
						tSkipTo = tResult.m_tState.m_tNext;
				}

				if ( !bMatch )
					m_tWindow.m_dBits[iWord] &= ~uBit;
			}
		}

		return true;
	}

	bool AdvanceAndTerms ( RowID_t & tFirst )
	{
		for ( auto & tTerm : m_dTerms )
		{
			const auto tResult = tTerm.m_pCursor->AdvanceTo(tFirst);
			m_bStopped |= tResult.m_bStopped;
			if ( m_bStopped || tResult.m_tNext==INVALID_ROWID || tResult.m_tNext>m_tBounds.m_tMaxRowID )
				return false;

			tFirst = Max ( tFirst, tResult.m_tNext );
		}

		return true;
	}

	bool FillAndBitmap ( const MatchWindow_t & tRange )
	{
		m_tWindow.m_pRows = nullptr;
		memset ( m_tWindow.m_dBits, 0, sizeof(m_tWindow.m_dBits) );
		const auto tLead = m_dTerms[0].m_pCursor->FillOr ( tRange, m_tWindow.m_dBits );
		m_bStopped |= tLead.m_bStopped;
		if ( m_bStopped )
			return false;

		int iRows = tLead.m_iRows;
		const int iThreshold = Max ( 1, int(tRange.m_uEnd-tRange.m_tMin)/32 );
		int iTerm = 1;
		for ( ; iTerm<m_dTerms.GetLength() && iRows>=iThreshold; ++iTerm )
		{
			const auto tResult = m_dTerms[iTerm].m_pCursor->FillAnd ( tRange, m_tWindow.m_dBits );
			m_bStopped |= tResult.m_bStopped;
			if ( m_bStopped )
				return false;

			iRows = tResult.m_iRows;
		}

		if ( iRows && iTerm<m_dTerms.GetLength() && !ProbeCandidates(iTerm) )
			return false;

		return iRows && bitmap::Count ( m_tWindow.m_dBits, CountWindow_t::WORDS );
	}

	CountWindow_t * FillAndWindow()
	{
		while ( CheckInterrupted() )
		{
			RowID_t tFirst = m_tBounds.m_tMinRowID;
			if ( !AdvanceAndTerms(tFirst) )
				return nullptr;

			m_tWindow.m_tBase = tFirst & ~(RowID_t(CountWindow_t::ROWS)-1);
			auto tRange = WindowRange();
			tRange.m_tMin = tFirst;
			const bool bAny = FillAndBitmap(tRange);
			if ( m_bStopped )
				return nullptr;

			// Lead rows are consumed even when followers were only probed. Never
			// revisit this window, including an empty intersection or the last rowid.
			m_tBounds.m_tMinRowID = RowID_t ( Min ( tRange.m_uEnd, uint64_t(INVALID_ROWID) ) );
			if ( bAny )
				return &m_tWindow;
		}

		return nullptr;
	}

	CountWindow_t * FillQuorumWindow()
	{
		PostingQuorum_c tQuorum(m_iThreshold);
		while ( CheckInterrupted() )
		{
			if ( AdvanceOrChildren(m_dTerms)==INVALID_ROWID )
				return nullptr;

			RowID_t dStarts[32];
			ARRAY_FOREACH ( i, m_dTerms )
				dStarts[i] = m_dTerms[i].m_tNext;

			std::nth_element ( dStarts, dStarts+m_iThreshold-1, dStarts+m_dTerms.GetLength() );

			const RowID_t tFirst = dStarts[m_iThreshold-1];
			if ( tFirst==INVALID_ROWID || tFirst>m_tBounds.m_tMaxRowID )
				return nullptr;

			m_tWindow.m_tBase = tFirst & ~(RowID_t(CountWindow_t::ROWS)-1);
			const auto tRange = WindowRange();
			tQuorum.Reset();
			for ( auto & tTerm : m_dTerms )
			{
				if ( tTerm.m_tNext==INVALID_ROWID || uint64_t(tTerm.m_tNext)>=tRange.m_uEnd )
					continue;

				DWORD dBits[CountWindow_t::WORDS] {};
				const auto tResult = tTerm.m_pCursor->FillOr ( tRange, dBits );
				tTerm.m_tNext = tResult.m_tNext;
				m_bStopped |= tResult.m_bStopped;
				if ( m_bStopped )
					return nullptr;

				tQuorum.Add(dBits);
			}

			m_tBounds.m_tMinRowID = RowID_t ( Min ( tRange.m_uEnd, uint64_t(INVALID_ROWID) ) );
			if ( tQuorum.Finish(m_tWindow.m_dBits) )
				return &m_tWindow;
		}

		return nullptr;
	}


	bool ReadFilteredOrRows ( RowID_t tMin )
	{
		m_tBounds.m_tMinRowID = Max ( m_tBounds.m_tMinRowID, tMin );
		auto * pWindow = FillOrWindow(m_dTerms);
		if ( !pWindow )
			return false;

		m_iFilteredRead = m_iFilteredCount = 0;
		if ( pWindow->m_pRows )
		{
			m_iFilteredCount = pWindow->m_iRows;
			std::copy_n ( pWindow->m_pRows, m_iFilteredCount, m_dFilteredRows.Begin() );
		} else
			for ( int i=0; i<CountWindow_t::WORDS; ++i )
			{
				DWORD uBits = pWindow->m_dBits[i];
				while ( uBits )
				{
					m_dFilteredRows[m_iFilteredCount++] = pWindow->m_tBase+i*32+sphLog2(uBits & (DWORD(0)-uBits))-1;
					uBits &= uBits-1;
				}
			}

		assert(m_iFilteredCount);
		m_tFilteredNext = m_dFilteredRows[m_iFilteredCount-1]+1;
		return true;
	}


	CountWindow_t * FillFilteredOrWindow()
	{
		while ( CheckInterrupted() )
		{
			RowID_t tFirst = m_iFilteredRead<m_iFilteredCount ? m_dFilteredRows[m_iFilteredRead] : m_tFilteredNext;
			tFirst = m_pOrFilter->AdvanceTo ( Max ( tFirst, m_tFilteredHint ) );
			if ( tFirst==INVALID_ROWID || tFirst>m_tBounds.m_tMaxRowID )
				return nullptr;

			m_iFilteredRead = int(std::lower_bound ( m_dFilteredRows.Begin()+m_iFilteredRead, m_dFilteredRows.Begin()+m_iFilteredCount, tFirst )-m_dFilteredRows.Begin());
			if ( m_iFilteredRead==m_iFilteredCount && !ReadFilteredOrRows(tFirst) )
				return nullptr;

			int iCount = Min ( MAX_BLOCK_DOCS-1, m_iFilteredCount-m_iFilteredRead );
			RowID_t * pRows = m_dFilteredRows.Begin()+m_iFilteredRead;
			m_iFilteredRead += iCount;
			iCount = m_pOrFilter->SelectRows ( pRows, iCount );
			if ( !iCount )
				continue;

			m_tWindow.m_tBase = pRows[0] & ~(RowID_t(CountWindow_t::ROWS)-1);
			m_tWindow.m_pRows = pRows;
			m_tWindow.m_iRows = iCount;
			return &m_tWindow;
		}

		return nullptr;
	}

};

using ExtWindowOr_c = ExtWindowBool_T<false>;
using ExtWindowAnd_c = ExtWindowBool_T<true>;
using ExtWindowQuorum_c = ExtWindowBool_T<false,true>;

// Check the whole transformed tree before creating any readers. Field specs on
// boolean parents have already been propagated by the parser; like Create(),
// use each leaf's effective mask (a nested explicit spec can override it).
template<bool IS_AND>
static bool CollectWindowLeaves ( const XQNode_t * pNode, CSphVector<typename ExtWindowBool_T<IS_AND>::Leaf_t> & dLeaves, bool bAllowExpanded=false, int iDepth=0 )
{
	if ( !pNode || iDepth>64 || pNode->m_bVirtuallyPlain || pNode->m_bNotWeighted || pNode->m_iAtomPos!=-1
		|| pNode->m_dSpec.m_iFieldMaxPos || pNode->m_dSpec.m_bZoneSpan || !pNode->m_dSpec.m_dZones.IsEmpty() )
		return false;

	if ( !pNode->dChildren().IsEmpty() )
	{
		if ( pNode->GetOp()!=(IS_AND ? SPH_QUERY_AND : SPH_QUERY_OR) || !pNode->dWords().IsEmpty() )
			return false;

		for ( const auto * pChild : pNode->dChildren() )
			if ( !CollectWindowLeaves<IS_AND> ( pChild, dLeaves, bAllowExpanded, iDepth+1 ) )
				return false;

		return true;
	}
	if ( pNode->GetOp()!=(IS_AND ? SPH_QUERY_AND : SPH_QUERY_OR) && !(pNode->GetOp()==SPH_QUERY_AND && pNode->dWords().GetLength()==1) )
		return false;

	for ( const auto & tWord : pNode->dWords() )
	{
		if ( dLeaves.GetLength()==32 || tWord.m_bFieldStart || tWord.m_bFieldEnd || ( !bAllowExpanded && ( tWord.m_bExpanded || tWord.m_pPayload ) )
			|| tWord.m_bExcluded || tWord.m_bRegex || tWord.m_iBlendedGroup!=-1 || tWord.m_sWord.IsEmpty() )
			return false;

		dLeaves.Add ( { &tWord, pNode->m_dSpec.m_dFieldMask.GetMask32() } );
	}

	return !pNode->dWords().IsEmpty();
}


WindowNode_i * CreateWindowTermCountNode ( const XQNode_t * pNode, const ISphQwordSetup & tSetup, const RowIdBoundaries_t * pBounds )
{
	if ( !tSetup.m_pIndex || !tSetup.m_pIndex->GetSettings().m_uPostingsFormat
		|| tSetup.m_pIndex->GetMatchSchema().GetFieldsCount()>32
		|| tSetup.m_pIndex->GetSettings().m_eHitless!=SPH_HITLESS_NONE )
		return nullptr;

	CSphVector<ExtWindowOr_c::Leaf_t> dLeaves;
	if ( !CollectWindowLeaves<false> ( pNode, dLeaves ) || dLeaves.GetLength()!=1 )
		return nullptr;

	auto pTerm = std::make_unique<ExtWindowOr_c> ( dLeaves, tSetup, pBounds );
	if ( !pTerm->IsDense() )
		return nullptr;

	return pTerm.release();
}


WindowNode_i * CreateWindowOrCountNode ( const XQNode_t * pNode, const ISphQwordSetup & tSetup, const RowIdBoundaries_t * pBounds )
{
	if ( !tSetup.m_pIndex || tSetup.m_pIndex->GetMatchSchema().GetFieldsCount()>32
		|| tSetup.m_pIndex->GetSettings().m_eHitless!=SPH_HITLESS_NONE )
		return nullptr;

	CSphVector<ExtWindowOr_c::Leaf_t> dLeaves;
	if ( !CollectWindowLeaves<false> ( pNode, dLeaves, true ) || dLeaves.GetLength()<2 )
		return nullptr;

	return new ExtWindowOr_c ( dLeaves, tSetup, pBounds );
}


WindowNode_i * CreateWindowAndCountNode ( const XQNode_t * pNode, const ISphQwordSetup & tSetup, const RowIdBoundaries_t * pBounds )
{
	if ( !tSetup.m_pIndex || tSetup.m_pIndex->GetMatchSchema().GetFieldsCount()>32
		|| tSetup.m_pIndex->GetSettings().m_eHitless!=SPH_HITLESS_NONE )
		return nullptr;

	CSphVector<ExtWindowAnd_c::Leaf_t> dLeaves;
	if ( !CollectWindowLeaves<true> ( pNode, dLeaves ) || dLeaves.GetLength()<2 )
		return nullptr;

	auto pNodeAnd = std::make_unique<ExtWindowAnd_c> ( dLeaves, tSetup, pBounds );
	if ( !pNodeAnd->IsDense() )
		return nullptr;

	return pNodeAnd.release();
}


static bool CollectWindowQuorumWords ( const XQNode_t & tNode, CSphVector<ExtWindowQuorum_c::Leaf_t> & dLeaves )
{
	if ( tNode.GetCount() || tNode.m_bVirtuallyPlain || tNode.m_bNotWeighted || !tNode.dChildren().IsEmpty()
		|| tNode.m_dSpec.m_iFieldMaxPos || tNode.m_dSpec.m_bZoneSpan || !tNode.m_dSpec.m_dZones.IsEmpty() )
		return false;

	for ( const auto & tWord : tNode.dWords() )
	{
		if ( tWord.m_bFieldStart || tWord.m_bFieldEnd || tWord.m_pPayload || tWord.m_bExpanded || tWord.m_bExcluded
			|| tWord.m_bRegex || tWord.m_iBlendedGroup!=-1 || tWord.m_sWord.IsEmpty() )
			return false;

		dLeaves.Add ( { &tWord, tNode.m_dSpec.m_dFieldMask.GetMask32() } );
	}

	return true;
}


WindowNode_i * CreateWindowQuorumCountNode ( const XQNode_t * pNode, const ISphQwordSetup & tSetup, const RowIdBoundaries_t * pBounds )
{
	if ( pNode->GetOp()!=SPH_QUERY_QUORUM || pNode->GetCount() || pNode->m_bNotWeighted
		|| pNode->m_dSpec.m_iFieldMaxPos || pNode->m_dSpec.m_bZoneSpan || !pNode->m_dSpec.m_dZones.IsEmpty()
		|| !tSetup.m_pIndex || tSetup.m_pIndex->GetMatchSchema().GetFieldsCount()>32 || tSetup.m_pIndex->GetSettings().m_eHitless!=SPH_HITLESS_NONE )
		return nullptr;

	int iTerms = pNode->dChildren().IsEmpty() ? pNode->dWords().GetLength() : pNode->dChildren().GetLength();
	int iThreshold = ExtQuorum_c::GetThreshold ( *pNode, iTerms );
	if ( iTerms>32 || iThreshold<2 || iThreshold>=iTerms )
		return nullptr;

	CSphVector<ExtWindowQuorum_c::Leaf_t> dLeaves;
	if ( pNode->dChildren().IsEmpty() )
	{
		if ( !CollectWindowQuorumWords ( *pNode, dLeaves ) )
			return nullptr;
	} else
	{
		if ( !pNode->dWords().IsEmpty() )
			return nullptr;

		// Expansion can wrap ordinary words in child nodes without expanding them.
		for ( const XQNode_t * pChild : pNode->dChildren() )
			if ( pChild->GetOp()!=SPH_QUERY_AND || pChild->dWords().GetLength()!=1 || !CollectWindowQuorumWords ( *pChild, dLeaves ) )
				return nullptr;
	}

	auto pQuorum = std::make_unique<ExtWindowQuorum_c> ( dLeaves, tSetup, pBounds, iThreshold );
	return pQuorum->HasDistinctTerms() ? pQuorum.release() : nullptr;
}


struct AtomPosQWord_fn
{
	bool operator () ( ISphQword * ) const { return true; }
};

struct AtomPosExtNode_fn
{
	bool operator () ( ExtNode_i * pNode ) const { return !pNode->GotHitless(); }
};

template <typename T, typename NODE_CHECK>
int CountAtomPos ( const CSphVector<T *> & dNodes, const NODE_CHECK & fnCheck )
{
	if ( dNodes.GetLength()<2 )
		return dNodes.GetLength();

	int iMinPos = INT_MAX;
	int iMaxPos = 0;
	ARRAY_FOREACH ( i, dNodes )
	{
		T * pNode = dNodes[i];
		if ( fnCheck ( pNode ) )
		{
			iMinPos = Min ( pNode->GetAtomPos(), iMinPos );
			iMaxPos = Max ( pNode->GetAtomPos(), iMaxPos );
		}
	}
	if ( iMinPos==INT_MAX )
		return 0;

	CSphBitvec dAtomPos ( iMaxPos - iMinPos + 1 );
	ARRAY_FOREACH ( i, dNodes )
	{
		if ( fnCheck ( dNodes[i] ) )
			dAtomPos.BitSet ( dNodes[i]->GetAtomPos() - iMinPos );
	}

	return dAtomPos.BitCount();
}


static ExtNode_i * CreateMultiAndTerms ( const VecTraits_T<MultiAndTerm_t> & dTerms, const ISphQwordSetup & tSetup, bool bUseBM25, bool bPositional, const VecTraits_T<MultiAndTerm_t> & dExcluded = {} )
{
	bool bNeedFieldSpec = false;
	for ( const auto & tTerm : dTerms )
		bNeedFieldSpec |= !tTerm.m_pNode->m_dSpec.m_dFieldMask.TestAll(true);

	int iSwitch = 2*(bUseBM25?1:0) + (bNeedFieldSpec?1:0);
	switch ( iSwitch )
	{
	case 0:	return new ExtMultiAnd_T<false, false> ( dTerms, tSetup, bPositional, dExcluded );
	case 1:	return new ExtMultiAnd_T<false, true>  ( dTerms, tSetup, bPositional, dExcluded );
	case 2:	return new ExtMultiAnd_T<true,  false> ( dTerms, tSetup, bPositional, dExcluded );
	case 3:	return new ExtMultiAnd_T<true,  true>  ( dTerms, tSetup, bPositional, dExcluded );
	default:
		assert ( 0 && "Internal error" );
		return nullptr;
	}
}


// Only ordinary terms can bypass their query nodes. Restrictions that need
// per-term positional checks and compound operands retain the binary tree.
static bool CanUsePositionalMultiAnd ( const XQNode_t & tNode )
{
	if ( tNode.m_dSpec.m_iFieldMaxPos || tNode.m_dSpec.m_dZones.GetLength() || tNode.m_dSpec.m_bZoneSpan || tNode.GetCount() )
		return false;

	for ( const XQKeyword_t & tWord : tNode.dWords() )
		if ( tWord.m_bFieldStart || tWord.m_bFieldEnd || tWord.m_pPayload || tWord.m_bExpanded || tWord.m_bExcluded || tWord.m_bRegex || tWord.m_iBlendedGroup!=-1 )
			return false;

	return true;
}


static bool CollectBlockAndNotTerms ( const XQNode_t & tNode, bool bExcluded, CSphVector<const XQNode_t *> & dTerms, bool bWrapped = false )
{
	if ( tNode.GetCount() || tNode.m_dSpec.m_iFieldMaxPos || tNode.m_dSpec.m_dZones.GetLength() || tNode.m_dSpec.m_bZoneSpan )
		return false;

	if ( bExcluded && tNode.GetOp()==SPH_QUERY_NOT && tNode.dChildren().GetLength()==1 && !bWrapped )
		return CollectBlockAndNotTerms ( *tNode.dChildren()[0], true, dTerms, true );

	if ( tNode.dChildren().GetLength() )
	{
		if ( tNode.GetOp()!=(bExcluded ? SPH_QUERY_OR : SPH_QUERY_AND) )
			return false;

		for ( const XQNode_t * pChild : tNode.dChildren() )
		{
			// Preserve score accumulation order for compound positive operands.
			if ( !bExcluded && pChild->dChildren().GetLength() )
				return false;

			if ( !CollectBlockAndNotTerms ( *pChild, bExcluded, dTerms, bWrapped ) )
				return false;
		}

		return true;
	}

	if ( tNode.GetOp()!=SPH_QUERY_AND || tNode.dWords().GetLength()!=1 )
		return false;

	const auto & tWord = tNode.dWord(0);
	if ( tWord.m_bFieldStart || tWord.m_bFieldEnd || tWord.m_pPayload || tWord.m_bExpanded || tWord.m_bRegex || tWord.m_iBlendedGroup!=-1 )
		return false;

	dTerms.Add(&tNode);
	return true;
}


static ExtNode_i * CreateBlockAndNotNode ( const XQNode_t & tNode, const ISphQwordSetup & tSetup, bool bUseBM25 )
{
	if ( tNode.GetOp()!=SPH_QUERY_ANDNOT || tNode.dChildren().GetLength()!=2 || tNode.GetCount() || tSetup.m_bHasWideFields || !tSetup.m_pIndex
		|| !tSetup.m_pIndex->GetSettings().m_uPostingsFormat || tSetup.m_pIndex->GetSettings().m_eHitless!=SPH_HITLESS_NONE )
		return nullptr;

	// OR and other optional operands can request hits for rows rejected here.
	// Keep their existing hit forwarding; block subtraction retains only survivors.
	for ( const XQNode_t * pChild=&tNode, * pParent=tNode.m_pParent; pParent; pChild=pParent, pParent=pParent->m_pParent )
		if ( pParent->GetOp()!=SPH_QUERY_AND && !(pParent->GetOp()==SPH_QUERY_ANDNOT && pParent->dChildren()[0]==pChild) )
			return nullptr;

	CSphVector<const XQNode_t *> dPositiveNodes, dExcludedNodes;
	if ( !CollectBlockAndNotTerms ( *tNode.dChildren()[0], false, dPositiveNodes ) || !CollectBlockAndNotTerms ( *tNode.dChildren()[1], true, dExcludedNodes ) )
		return nullptr;

	CSphVector<MultiAndTerm_t> dTerms, dExcluded;
	bool bBlocks = true;
	auto Create = [&] ( const VecTraits_T<const XQNode_t *> & dNodes, CSphVector<MultiAndTerm_t> & dWords )
	{
		for ( const XQNode_t * pNode : dNodes )
		{
			ISphQword * pWord = CreateQueryWord ( pNode->dWord(0), tSetup );
			dWords.Add ( { pWord, pNode } );
			bBlocks &= bool(pWord->CreatePostingBlock ( pNode->m_dSpec.m_dFieldMask.GetMask32(), {} ));
		}
	};
	Create ( dPositiveNodes, dTerms );
	Create ( dExcludedNodes, dExcluded );

	// No subtraction is needed when every excluded term is absent.
	bBlocks &= dExcluded.any_of ( [] ( const MultiAndTerm_t & tTerm ) { return tTerm.m_pQword->m_iDocs!=0; } );
	if ( !bBlocks )
	{
		for ( auto & tTerm : dTerms )
			SafeDelete(tTerm.m_pQword);

		for ( auto & tTerm : dExcluded )
			SafeDelete(tTerm.m_pQword);

		return nullptr;
	}

	ExtNode_i * pResult = CreateMultiAndTerms ( dTerms, tSetup, bUseBM25, false, dExcluded );
	pResult->SetAtomPos(dTerms[0].m_pQword->m_iAtomPos);
	return pResult;
}


template <typename T>
static ExtNode_i * CreatePositionalMultiAnd ( const XQNode_t & tNode, const ISphQwordSetup & tSetup, bool bUseBM25, int * pMinTermDocFreq=nullptr )
{
	if ( !CanUsePositionalMultiAnd(tNode) )
		return nullptr;

	CSphVector<const XQNode_t *> dNodes;
	CSphVector<const XQKeyword_t *> dWords;
	if ( tNode.dChildren().GetLength() )
	{
		for ( const XQNode_t * pChild : tNode.dChildren() )
		{
			if ( pChild->dChildren().GetLength() || pChild->dWords().GetLength()!=1 || pChild->GetOp()!=SPH_QUERY_AND || !CanUsePositionalMultiAnd(*pChild) )
				return nullptr;

			dNodes.Add(pChild);
			dWords.Add ( &pChild->dWord(0) );
		}
	} else
	{
		for ( const XQKeyword_t & tWord : tNode.dWords() )
		{
			dNodes.Add ( &tNode );
			dWords.Add ( &tWord );
		}
	}

	if ( dWords.GetLength()<2 )
		return nullptr;

	CSphVector<int> dAtomPos;
	ARRAY_FOREACH ( i, dWords )
	{
		if ( dWords[i]->m_iAtomPos<0 || ( i && dWords[i]->m_iAtomPos<=dWords[i-1]->m_iAtomPos ) )
			return nullptr;

		dAtomPos.Add ( dWords[i]->m_iAtomPos );
	}

	CSphVector<MultiAndTerm_t> dTerms;
	bool bHasHits = true;
	ARRAY_FOREACH ( i, dWords )
	{
		ISphQword * pWord = CreateQueryWord ( *dWords[i], tSetup );
		dTerms.Add ( { pWord, dNodes[i] } );
		bHasHits &= pWord->m_bHasHitlist;
	}

	if ( !bHasHits )
	{
		for ( auto & tTerm : dTerms )
			SafeDelete ( tTerm.m_pQword );

		return nullptr;
	}

	if ( pMinTermDocFreq )
	{
		*pMinTermDocFreq = INT_MAX;
		for ( const auto & tTerm : dTerms )
			*pMinTermDocFreq = Min ( *pMinTermDocFreq, tTerm.m_pQword->m_iDocs );
	}

	ExtNode_i * pAnd = CreateMultiAndTerms ( dTerms, tSetup, bUseBM25, true );
	return new T ( pAnd, dAtomPos, tNode, tSetup );
}


// Merge child matches over a parent-selected range or produce complete windows for the ranker.
class ExtOr_c::Matcher_c final : public MatchWindow_c, public CountWindowIterator_i, private WindowTraversal_c
{
public:
						Matcher_c() = default;
	explicit			Matcher_c ( const ISphQwordSetup & tSetup ) : WindowTraversal_c(tSetup) {}

	void				Add ( ExtNode_i & tNode, bool bPhrase = false );
	bool				Bind ( const PostingWindowContext_c & tContext );
	using WindowTraversal_c::CursorContext;

	MatchWindowResult_t		AdvanceTo ( RowID_t tMin ) override;
	MatchProbeResult_t		Probe ( RowID_t tRow ) override;
	MatchWindowResult_t		FillOr ( const MatchWindow_t & tWindow, DWORD * pBits ) override;
	MatchWindowResult_t		ReadRows ( const MatchWindow_t & tWindow, RowID_t * pRows, int iCapacity ) override;

	void				Reset ( const ISphQwordSetup & tSetup );
	void				SetRowidBoundaries ( const RowIdBoundaries_t & tBounds );
	void				HintRowID ( RowID_t tRow );

	bool				CheckContinue() override		{ return CheckInterrupted(); }
	CountWindow_t *		NextWindow() override;
	int					ReadDocs ( ExtDoc_t * pDocs );

private:
	struct Child_t
	{
		ExtNode_i *		m_pNode = nullptr;
		RowID_t			m_tNext = INVALID_ROWID;
		bool			m_bPhrase = false;

		ExtNode_i & Matches() const { return *m_pNode; }
	};

	enum class Output_e { NONE, WINDOWS, DOCS };

	CSphVector<Child_t>			m_dChildren;
	WindowToDocs_c				m_tDocs;
	Output_e					m_eOutput = Output_e::NONE;
};


void ExtOr_c::Matcher_c::Add ( ExtNode_i & tNode, bool bPhrase )
{
	auto & tChild = m_dChildren.Add();
	tChild.m_pNode = &tNode;
	tChild.m_bPhrase = bPhrase;
}


bool ExtOr_c::Matcher_c::Bind ( const PostingWindowContext_c & tContext )
{
	for ( auto & tChild : m_dChildren )
	{
		tChild.m_tNext = INVALID_ROWID;
		if ( !tChild.m_pNode->BindWindow(tContext) )
			return false;
	}

	return true;
}


MatchCapabilities_t ExtOr_c::GetMatchCapabilities ( const PostingWindowContext_c & tContext ) const
{
	if ( m_pMatcher )
		return {};

	const auto tLeft = m_pLeft->GetMatchCapabilities(tContext);
	const auto tRight = m_pRight->GetMatchCapabilities(tContext);

	// Any direct fill avoids materializing that branch. A probe must check both
	// branches, and ReadRows still enumerates the union one match at a time.
	return { tLeft.m_bNativeFill || tRight.m_bNativeFill, tLeft.m_bNativeProbe && tRight.m_bNativeProbe, false };
}


std::unique_ptr<MatchWindow_c> ExtOr_c::CreateMembershipCursor ( const PostingWindowContext_c & tContext )
{
	if ( m_pMatcher )
		return nullptr;

	auto pMatcher = std::make_unique<Matcher_c>();
	if ( m_dTerms.empty() )
	{
		pMatcher->Add(*m_pLeft);
		pMatcher->Add(*m_pRight);
	} else
	{
		for ( const auto & tTerm : m_dTerms )
			pMatcher->Add(*tTerm.m_pNode);
	}

	if ( !pMatcher->Bind(tContext) )
		return nullptr;

	return pMatcher;
}


MatchWindowResult_t ExtOr_c::Matcher_c::AdvanceTo ( RowID_t tMin )
{
	RowID_t tFirst = INVALID_ROWID;
	for ( const auto & tChild : m_dChildren )
	{
		if ( m_bStopped )
			break;

		const auto tResult = tChild.m_pNode->AdvanceTo(tMin);
		m_bStopped = tResult.m_bStopped;
		tFirst = Min ( tFirst, tResult.m_tNext );
	}

	return { tFirst, 0, m_bStopped };
}


MatchProbeResult_t ExtOr_c::Matcher_c::Probe ( RowID_t tRow )
{
	RowID_t tFirst = INVALID_ROWID;
	bool bMatch = false;
	for ( const auto & tChild : m_dChildren )
	{
		if ( m_bStopped )
			break;

		const auto tProbe = tChild.m_pNode->Probe(tRow);
		m_bStopped = tProbe.m_tState.m_bStopped;
		bMatch |= tProbe.m_bMatch;

		tFirst = Min ( tFirst, tProbe.m_tState.m_tNext );
	}

	return { { tFirst, 0, m_bStopped }, bMatch && !m_bStopped };
}


MatchWindowResult_t ExtOr_c::Matcher_c::FillOr ( const MatchWindow_t & tWindow, DWORD * pBits )
{
	// Count the union once, including rows already present in the caller's bitmap.
	const int iWords = int ( (tWindow.m_uEnd-tWindow.m_tBase+31)>>5 );
	DWORD dUnion[MatchWindow_t::WORDS];
	std::fill_n ( dUnion, iWords, 0 );

	RowID_t tFirst = INVALID_ROWID;
	for ( const auto & tChild : m_dChildren )
	{
		if ( m_bStopped )
			break;

		const auto tResult = tChild.m_pNode->FillOr ( tWindow, dUnion );
		m_bStopped = tResult.m_bStopped;
		tFirst = Min ( tFirst, tResult.m_tNext );
	}

	bitmap::Or ( pBits, pBits, dUnion, iWords );
	return { tFirst, int ( bitmap::Count ( dUnion, iWords ) ), m_bStopped };
}


MatchWindowResult_t ExtOr_c::Matcher_c::ReadRows ( const MatchWindow_t & tWindow, RowID_t * pRows, int iCapacity )
{
	// Consume every copy of a row before returning a batch at the capacity limit.
	auto tResult = AdvanceTo(tWindow.m_tMin);
	int iRows = 0;
	while ( !tResult.m_bStopped && tResult.m_tNext!=INVALID_ROWID && tResult.m_tNext<tWindow.m_uEnd && iRows<iCapacity )
	{
		const RowID_t tRow = tResult.m_tNext;
		const auto tProbe = Probe(tRow);
		if ( tProbe.m_bMatch )
			pRows[iRows++] = tRow;

		tResult = tProbe.m_bMatch ? AdvanceTo(tRow+1) : tProbe.m_tState;
	}

	tResult.m_iRows = iRows;
	return tResult;
}


void ExtOr_c::Matcher_c::Reset ( const ISphQwordSetup & tSetup )
{
	ResetWindow(tSetup);
	m_tDocs.Reset();
	m_eOutput = Output_e::NONE;
	SetRowidBoundaries(m_tInitialBounds);
	if ( !Bind ( CursorContext() ) )
	{
		m_bStopped = true;
		if ( tSetup.m_pWarning && !m_pExecution->IsStopped() )
			*tSetup.m_pWarning = "failed to reset OR window cursors";
	}
}


void ExtOr_c::Matcher_c::SetRowidBoundaries ( const RowIdBoundaries_t & tBounds )
{
	m_tInitialBounds = m_tBounds = tBounds;
	m_tDocs.HintRowID(tBounds.m_tMinRowID);

	// The window clips native term reads. Limit phrase verification before it produces a batch.
	for ( const auto & tChild : m_dChildren )
		if ( tChild.m_bPhrase )
			tChild.m_pNode->SetRowidBoundaries(tBounds);
}


void ExtOr_c::Matcher_c::HintRowID ( RowID_t tRow )
{
	m_tBounds.m_tMinRowID = Max ( m_tBounds.m_tMinRowID, tRow );
	m_tDocs.HintRowID(tRow);
}


CountWindow_t * ExtOr_c::Matcher_c::NextWindow()
{
	if ( m_eOutput==Output_e::DOCS )
		return nullptr;

	m_eOutput = Output_e::WINDOWS;
	return FillOrWindow(m_dChildren);
}


int ExtOr_c::Matcher_c::ReadDocs ( ExtDoc_t * pDocs )
{
	if ( m_eOutput==Output_e::WINDOWS || !CheckInterrupted() )
		return 0;

	m_eOutput = Output_e::DOCS;
	return m_tDocs.Read ( pDocs, m_tBounds, [this] { return FillOrWindow(m_dChildren); } );
}


// Intersect a phrase and a term, using the selective operand to drive the search.
class ExtMixedAnd_c final : public ExtWindowRoot_c
{
public:
	explicit ExtMixedAnd_c ( const ISphQwordSetup & tSetup ) : ExtWindowRoot_c(tSetup) {}

	const char *		GetName() const override { return "WindowAndCount"; }
	CountWindow_t *		NextWindow() override;
	NodeEstimate_t		Estimate ( int64_t iTotalDocs ) const override;

	bool				Bind ( std::unique_ptr<ExtNode_i> pPhrase, std::unique_ptr<ExtNode_i> pTerm, int iPhrase, bool bTermLead, const RowIdBoundaries_t * pBounds );
	void				Reset ( const ISphQwordSetup & tSetup ) override;
	void				SetRowidBoundaries ( const RowIdBoundaries_t & tBounds ) override;
	void				HintRowID ( RowID_t tRow ) override { m_tBounds.m_tMinRowID = Max ( m_tBounds.m_tMinRowID, tRow ); }

	int					GetQwords ( ExtQwordsHash_t & hWords ) override;
	void				SetQwordsIDF ( const ExtQwordsHash_t & hWords ) override;
	void				GetTerms ( const ExtQwordsHash_t & hWords, CSphVector<TermPos_t> & dDupes ) const override;
	bool				GotHitless() override { return false; }
	uint64_t			GetWordID() const override { return 0; }
	void				DebugDump ( int iLevel ) override;

private:
	std::unique_ptr<ExtNode_i>	m_dChildren[2];
	int							m_iPhrase = 0;
	bool						m_bTermLead = false;

	bool				BindChildren();
	CountWindow_t *		NextPhraseWindow ( ExtNode_i & tPhrase, ExtNode_i & tTerm );
	CountWindow_t *		NextTermWindow ( ExtNode_i & tTerm, ExtNode_i & tPhrase );
};


bool ExtMixedAnd_c::BindChildren()
{
	for ( auto & pChild : m_dChildren )
		if ( !pChild->BindWindow ( CursorContext() ) )
			return false;

	return true;
}


bool ExtMixedAnd_c::Bind ( std::unique_ptr<ExtNode_i> pPhrase, std::unique_ptr<ExtNode_i> pTerm, int iPhrase, bool bTermLead, const RowIdBoundaries_t * pBounds )
{
	const auto tContext = CursorContext();
	if ( bTermLead && ( !pPhrase->GetMatchCapabilities(tContext).m_bNativeProbe || !pTerm->GetMatchCapabilities(tContext).m_bNativeRows ) )
		return false;

	m_bTermLead = bTermLead;
	m_iPhrase = iPhrase;
	m_dChildren[iPhrase] = std::move(pPhrase);
	m_dChildren[1-iPhrase] = std::move(pTerm);
	m_iAtomPos = m_dChildren[0]->GetAtomPos();
	const int iRight = m_dChildren[1]->GetAtomPos();
	if ( iRight && iRight<m_iAtomPos && m_iAtomPos )
		m_iAtomPos = iRight;

	if ( pBounds )
		SetRowidBoundaries(*pBounds);

	return BindChildren();
}


void ExtMixedAnd_c::SetRowidBoundaries ( const RowIdBoundaries_t & tBounds )
{
	m_tInitialBounds = m_tBounds = tBounds;

	// The root clips native term reads. Limit phrase verification before it produces a batch.
	m_dChildren[m_iPhrase]->SetRowidBoundaries(tBounds);
}


void ExtMixedAnd_c::Reset ( const ISphQwordSetup & tSetup )
{
	ResetWindow(tSetup);
	for ( auto & pChild : m_dChildren )
		pChild->Reset(tSetup);

	SetRowidBoundaries(m_tInitialBounds);
	if ( !BindChildren() )
	{
		m_bStopped = true;
		if ( tSetup.m_pWarning && !m_pExecution->IsStopped() )
			*tSetup.m_pWarning = "failed to reset mixed window cursors";
	}
}


int ExtMixedAnd_c::GetQwords ( ExtQwordsHash_t & hWords )
{
	int iMax = -1;
	for ( auto & pChild : m_dChildren )
		iMax = Max ( iMax, pChild->GetQwords(hWords) );

	return iMax;
}


void ExtMixedAnd_c::SetQwordsIDF ( const ExtQwordsHash_t & hWords )
{
	for ( auto & pChild : m_dChildren )
		pChild->SetQwordsIDF(hWords);
}


void ExtMixedAnd_c::GetTerms ( const ExtQwordsHash_t & hWords, CSphVector<TermPos_t> & dDupes ) const
{
	for ( const auto & pChild : m_dChildren )
		pChild->GetTerms ( hWords, dDupes );
}


void ExtMixedAnd_c::DebugDump ( int iLevel )
{
	DebugIndent(iLevel);
	printf ( "%s (mixed phrase/term)\n", GetName() );
	for ( auto & pChild : m_dChildren )
		pChild->DebugDump(iLevel+1);
}


CountWindow_t * ExtMixedAnd_c::NextWindow()
{
	auto & tPhrase = *m_dChildren[m_iPhrase];
	auto & tTerm = *m_dChildren[1-m_iPhrase];
	return m_bTermLead ? NextTermWindow ( tTerm, tPhrase ) : NextPhraseWindow ( tPhrase, tTerm );
}


CountWindow_t * ExtMixedAnd_c::NextTermWindow ( ExtNode_i & tTerm, ExtNode_i & tPhrase )
{
	while ( m_tBounds.m_tMinRowID!=INVALID_ROWID && m_tBounds.m_tMinRowID<=m_tBounds.m_tMaxRowID && CheckInterrupted() )
	{
		const auto tLead = tTerm.AdvanceTo(m_tBounds.m_tMinRowID);
		m_bStopped |= tLead.m_bStopped;
		if ( m_bStopped || tLead.m_tNext==INVALID_ROWID || tLead.m_tNext>m_tBounds.m_tMaxRowID )
			return nullptr;

		m_tWindow.m_tBase = tLead.m_tNext & ~(RowID_t(CountWindow_t::ROWS)-1);
		const auto tBatch = tTerm.ReadRows ( WindowRange(), m_dSingleRows, std::size(m_dSingleRows) );
		m_bStopped |= tBatch.m_bStopped;
		if ( m_bStopped )
			return nullptr;

		// A phrase term can overshoot several candidates or even the entire batch.
		RowID_t tSkipTo = 0;
		int iMatches = 0;
		for ( int i=0; i<tBatch.m_iRows; ++i )
		{
			RowID_t tRow = m_dSingleRows[i];
			if ( tRow<tSkipTo )
				continue;

			const auto tProbe = tPhrase.Probe(tRow);
			m_bStopped |= tProbe.m_tState.m_bStopped;
			if ( m_bStopped )
				return nullptr;

			if ( tProbe.m_bMatch )
				m_dSingleRows[iMatches++] = tRow;
			else
				tSkipTo = tProbe.m_tState.m_tNext;
		}

		m_tBounds.m_tMinRowID = Max ( tBatch.m_tNext, tSkipTo );
		if ( iMatches )
		{
			m_tWindow.m_pRows = m_dSingleRows;
			m_tWindow.m_iRows = iMatches;
			return &m_tWindow;
		}
	}

	return nullptr;
}


CountWindow_t * ExtMixedAnd_c::NextPhraseWindow ( ExtNode_i & tPhrase, ExtNode_i & tTerm )
{
	while ( m_tBounds.m_tMinRowID!=INVALID_ROWID && m_tBounds.m_tMinRowID<=m_tBounds.m_tMaxRowID && CheckInterrupted() )
	{
		// The phrase supplies verified rows. The term may skip ahead to a later window.
		const auto tLead = tPhrase.AdvanceTo(m_tBounds.m_tMinRowID);
		m_bStopped |= tLead.m_bStopped;
		if ( m_bStopped || tLead.m_tNext==INVALID_ROWID || tLead.m_tNext>m_tBounds.m_tMaxRowID )
			return nullptr;

		const auto tFollower = tTerm.AdvanceTo(tLead.m_tNext);
		m_bStopped |= tFollower.m_bStopped;
		if ( m_bStopped || tFollower.m_tNext==INVALID_ROWID || tFollower.m_tNext>m_tBounds.m_tMaxRowID )
			return nullptr;

		m_tBounds.m_tMinRowID = tFollower.m_tNext;
		m_tWindow.m_tBase = tFollower.m_tNext & ~(RowID_t(CountWindow_t::ROWS)-1);

		const auto tRange = WindowRange();
		memset ( m_tWindow.m_dBits, 0, sizeof(m_tWindow.m_dBits) );

		const auto tBatch = tPhrase.FillOr ( tRange, m_tWindow.m_dBits );
		m_bStopped |= tBatch.m_bStopped;
		if ( m_bStopped )
			return nullptr;

		m_tBounds.m_tMinRowID = tBatch.m_tNext;
		if ( !tBatch.m_iRows )
			continue;

		// Fill the dense term once into scratch space and intersect whole words.
		// This avoids repeated seeks and per-leaf masking in the native AND path.
		const auto tResult = tTerm.MatchWindow_c::FillAnd ( tRange, m_tWindow.m_dBits );
		m_bStopped |= tResult.m_bStopped;
		if ( m_bStopped )
			return nullptr;

		m_tBounds.m_tMinRowID = Max ( m_tBounds.m_tMinRowID, tResult.m_tNext );
		if ( tResult.m_iRows )
			return &m_tWindow;
	}

	return nullptr;
}


static bool IsSimpleWindowOperand ( const XQNode_t & tNode )
{
	return !tNode.m_bNotWeighted && tNode.m_iAtomPos==-1 && CanUsePositionalMultiAnd(tNode);
}


static bool CanUseMixedRoot ( const XQNode_t * pNode, XQOperator_e eOp, const ISphQwordSetup & tSetup )
{
	return pNode && pNode->GetOp()==eOp && pNode->dChildren().GetLength()>=2 && pNode->dWords().IsEmpty()
		&& !pNode->m_bVirtuallyPlain && IsSimpleWindowOperand(*pNode) && tSetup.m_pIndex && tSetup.m_pIndex->GetMatchSchema().GetFieldsCount()<=32
		&& tSetup.m_pIndex->GetSettings().m_eHitless==SPH_HITLESS_NONE;
}


static bool IsMixedOperand ( const XQNode_t & tNode )
{
	if ( tNode.GetOp()!=SPH_QUERY_PHRASE )
		return IsSimpleWindowOperand(tNode) && !tNode.m_bVirtuallyPlain && ( tNode.GetOp()==SPH_QUERY_AND || tNode.GetOp()==SPH_QUERY_OR )
			&& tNode.dChildren().IsEmpty() && tNode.dWords().GetLength()==1 && !tNode.dWord(0).m_sWord.IsEmpty();

	if ( tNode.m_bNotWeighted || !CanUsePositionalMultiAnd(tNode) )
		return false;

	// TransformCommonPhrase records the first word's position even for unchanged phrases.
	// Infix-enabled indexes can then split the words into separate child nodes.
	for ( const auto * pChild : tNode.dChildren() )
		if ( pChild->m_bNotWeighted || pChild->m_bVirtuallyPlain )
			return false;

	const auto & tFirst = tNode.dChildren().IsEmpty() ? tNode : *tNode.dChild(0);
	return !tFirst.dWords().IsEmpty() && ( tNode.m_iAtomPos==-1 || tNode.m_iAtomPos==tFirst.dWord(0).m_iAtomPos );
}


// The document tree owns the operands and supplies query metadata. The window
// matcher binds the leaves directly, avoiding intermediate document merges.
static std::unique_ptr<ExtOr_c> BuildWindowOrTree ( std::unique_ptr<ExtNode_i> * pNodes, int iCount )
{
	assert ( iCount>=2 );
	const int iLeft = iCount/2;
	const int iRight = iCount-iLeft;

	std::unique_ptr<ExtNode_i> pLeft = iLeft==1 ? std::move(pNodes[0]) : BuildWindowOrTree ( pNodes, iLeft );
	std::unique_ptr<ExtNode_i> pRight = iRight==1 ? std::move(pNodes[iLeft]) : BuildWindowOrTree ( pNodes+iLeft, iRight );
	return std::make_unique<ExtOr_c> ( pLeft.release(), pRight.release() );
}


ExtNode_i * CreateMixedOrNode ( const XQNode_t * pNode, const ISphQwordSetup & tSetup, const RowIdBoundaries_t * pBounds, bool bCountOnly )
{
	if ( !CanUseMixedRoot ( pNode, SPH_QUERY_OR, tSetup ) )
		return nullptr;

	bool bPhrase = false;
	for ( const auto * pChild : pNode->dChildren() )
	{
		if ( !IsMixedOperand(*pChild) )
			return nullptr;

		bPhrase |= pChild->GetOp()==SPH_QUERY_PHRASE;
	}

	return bPhrase ? ExtOr_c::CreateMixed ( *pNode, tSetup, pBounds, bCountOnly ) : nullptr;
}


ExtOr_c * ExtOr_c::CreateMixed ( const XQNode_t & tRoot, const ISphQwordSetup & tSetup, const RowIdBoundaries_t * pBounds, bool bCountOnly )
{
	const auto & dChildren = tRoot.dChildren();
	CSphFixedVector<std::unique_ptr<ExtNode_i>> dNodes ( dChildren.GetLength() );
	auto pMatcher = std::make_unique<Matcher_c> ( tSetup );
	const auto tContext = pMatcher->CursorContext();
	bool bNativeTerm = false;

	ARRAY_FOREACH ( i, dChildren )
	{
		const auto & tChild = *dChildren[i];
		const bool bPhrase = tChild.GetOp()==SPH_QUERY_PHRASE;
		dNodes[i].reset ( bPhrase
			? CreatePositionalMultiAnd<ExtPhrase_c> ( tChild, tSetup, false )
			: ExtNode_i::Create ( tChild.dWord(0), &tChild, tSetup, false ) );
		if ( !dNodes[i] || dNodes[i]->GotHitless() )
			return nullptr;

		if ( !bCountOnly && !bPhrase && !bNativeTerm )
			bNativeTerm = dNodes[i]->GetMatchCapabilities(tContext).m_bNativeFill;

		pMatcher->Add ( *dNodes[i], bPhrase );
	}

	auto pOr = BuildWindowOrTree ( dNodes.Begin(), dNodes.GetLength() );

	// Merge document streams directly when no term can populate the bitmap natively.
	if ( !bCountOnly && !bNativeTerm )
	{
		if ( pBounds )
			pOr->SetRowidBoundaries(*pBounds);

		return pOr.release();
	}

	if ( pBounds )
		pMatcher->SetRowidBoundaries(*pBounds);

	if ( !pMatcher->Bind(tContext) )
		return nullptr;

	pOr->m_pMatcher = std::move(pMatcher);
	return pOr.release();
}


WindowNode_i * CreateMixedAndNode ( const XQNode_t * pNode, const ISphQwordSetup & tSetup, const RowIdBoundaries_t * pBounds )
{
	if ( !CanUseMixedRoot ( pNode, SPH_QUERY_AND, tSetup ) || pNode->dChildren().GetLength()!=2 )
		return nullptr;

	const int iPhrase = pNode->dChildren()[0]->GetOp()==SPH_QUERY_PHRASE ? 0 : 1;
	const auto & tPhrase = *pNode->dChildren()[iPhrase];
	const auto & tTerm = *pNode->dChildren()[1-iPhrase];
	if ( tPhrase.GetOp()!=SPH_QUERY_PHRASE || tPhrase.m_iAtomPos!=-1 || tTerm.GetOp()==SPH_QUERY_PHRASE || !IsMixedOperand(tPhrase) || !IsMixedOperand(tTerm) )
		return nullptr;

	int iMinPhraseTermDocFreq = 0;
	std::unique_ptr<ExtNode_i> pPhrase ( CreatePositionalMultiAnd<ExtPhrase_c> ( tPhrase, tSetup, false, &iMinPhraseTermDocFreq ) );
	if ( !pPhrase )
		return nullptr;

	std::unique_ptr<ExtNode_i> pTerm ( ExtNode_i::Create ( tTerm.dWord(0), &tTerm, tSetup, false ) );
	if ( !pTerm || pTerm->GotHitless() )
		return nullptr;

	const int64_t iTermDocs = pTerm->GetDocsCount();
	const bool bTermLead = IsSparseWindowTerm ( iTermDocs, tSetup );
	if ( bTermLead )
	{
		// Compare against the rarest phrase word. Two-term phrases have a cheaper
		// batch matcher, so require a larger selectivity advantage before probing.
		const int iWords = tPhrase.dWords().GetLength() + tPhrase.dChildren().GetLength();
		if ( iTermDocs*3>int64_t(iMinPhraseTermDocFreq)*( iWords==2 ? 1 : 2 ) )
			return nullptr;
	}

	auto pRoot = std::make_unique<ExtMixedAnd_c>(tSetup);
	if ( !pRoot->Bind ( std::move(pPhrase), std::move(pTerm), iPhrase, bTermLead, pBounds ) )
		return nullptr;

	return pRoot.release();
}


template < typename T >
static ExtNode_i * CreateMultiNode ( const XQNode_t * pQueryNode, const ISphQwordSetup & tSetup, bool bNeedsHitlist, bool bUseBM25, const RowIdBoundaries_t * pBoundaries )
{
	if constexpr ( std::is_same_v<T,ExtPhrase_c> || std::is_same_v<T,ExtProximity_c> || std::is_same_v<T,ExtMultinear_c> )
	{
		ExtNode_i * pResult = CreatePositionalMultiAnd<T> ( *pQueryNode, tSetup, bUseBM25 );
		if ( pResult )
			return pResult;
	}

	///////////////////////////////////
	// virtually plain (expanded) node
	///////////////////////////////////
	assert ( pQueryNode );
	if ( pQueryNode->dChildren().GetLength() )
	{
		CSphVector<ExtNode_i *> dNodes;
		CSphVector<ExtNode_i *> dTerms;
		ARRAY_FOREACH ( i, pQueryNode->dChildren() )
		{
			ExtNode_i * pTerm = ExtNode_i::Create ( pQueryNode->dChildren()[i], tSetup, bUseBM25, pBoundaries );
			assert ( !pTerm || pTerm->GetAtomPos()>=0 );
			if ( pTerm )
			{
				if ( !pTerm->GotHitless() )
					dNodes.Add ( pTerm );
				else
					dTerms.Add ( pTerm );
			}
		}

		int iAtoms = CountAtomPos ( dNodes, AtomPosExtNode_fn() );
		if ( iAtoms<2 )
		{
			ARRAY_FOREACH ( i, dNodes )
				SafeDelete ( dNodes[i] );
			ARRAY_FOREACH ( i, dTerms )
				SafeDelete ( dTerms[i] );
			if ( tSetup.m_pWarning )
				tSetup.m_pWarning->SetSprintf ( "can't create phrase node, hitlists unavailable (hitlists=%d, nodes=%d)", iAtoms, pQueryNode->dChildren().GetLength() );
			return NULL;
		}

		// FIXME! tricky combo again
		// quorum+expand used KeywordsEqual() path to drill down until actual nodes
		ExtNode_i * pResult = new T ( dNodes, *pQueryNode, tSetup );

		// AND result with the words that had no hitlist
		if ( dTerms.GetLength () )
		{
			pResult = new ExtAnd_c ( pResult, dTerms[0] );
			for ( int i=1; i<dTerms.GetLength (); i++ )
				pResult = new ExtAnd_c ( pResult, dTerms[i] );
		}

		if ( pQueryNode->GetCount() )
			return tSetup.m_pNodeCache->CreateProxy ( pResult, pQueryNode, tSetup );

		return pResult;
	}

	//////////////////////
	// regular plain node
	//////////////////////

	ExtNode_i * pResult = NULL;
	CSphVector<ISphQword *> dQwordsHit;	// have hits
	CSphVector<ISphQword *> dQwords;	// don't have hits

	// partition phrase words
	const CSphVector<XQKeyword_t> & dWords = pQueryNode->dWords();
	ARRAY_FOREACH ( i, dWords )
	{
		ISphQword * pWord = CreateQueryWord ( dWords[i], tSetup );
		if ( pWord->m_bHasHitlist || !bNeedsHitlist )
			dQwordsHit.Add ( pWord );
		else
			dQwords.Add ( pWord );
	}

	// see if we can create the node
	int iAtoms = CountAtomPos ( dQwordsHit, AtomPosQWord_fn() );
	if ( iAtoms<2 )
	{
		ARRAY_FOREACH ( i, dQwords )
			SafeDelete ( dQwords[i] );
		ARRAY_FOREACH ( i, dQwordsHit )
			SafeDelete ( dQwordsHit[i] );
		if ( tSetup.m_pWarning )
			tSetup.m_pWarning->SetSprintf ( "can't create phrase node, hitlists unavailable (hitlists=%d, nodes=%d)",
				iAtoms, dWords.GetLength() );
		return NULL;

	} else
	{
		// at least two words have hitlists, creating phrase node
		assert ( pQueryNode->dWords().GetLength() );
		assert ( pQueryNode->GetOp()==SPH_QUERY_PHRASE || pQueryNode->GetOp()==SPH_QUERY_PROXIMITY || pQueryNode->GetOp()==SPH_QUERY_QUORUM );

		// create nodes
		CSphVector<ExtNode_i *> dNodes;
		ARRAY_FOREACH ( i, dQwordsHit )
		{
			dNodes.Add ( ExtNode_i::Create ( dQwordsHit[i], pQueryNode, tSetup, bUseBM25 ) );
			dNodes.Last()->SetAtomPos ( dQwordsHit[i]->m_iAtomPos );
		}

		pResult = new T ( dNodes, *pQueryNode, tSetup );
	}

	// AND result with the words that had no hitlist
	if ( dQwords.GetLength() )
	{
		ExtNode_i * pNode = ExtNode_i::Create ( dQwords[0], pQueryNode, tSetup, bUseBM25 );
		for ( int i=1; i<dQwords.GetLength(); i++ )
			pNode = new ExtAnd_c ( pNode, ExtNode_i::Create ( dQwords[i], pQueryNode, tSetup, bUseBM25 ) );

		pResult = new ExtAnd_c ( pResult, pNode );
	}

	if ( pQueryNode->GetCount() )
		return tSetup.m_pNodeCache->CreateProxy ( pResult, pQueryNode, tSetup );

	return pResult;
}

static ExtNode_i * CreateOrderNode ( const XQNode_t * pNode, const ISphQwordSetup & tSetup, bool bUseBM25, const RowIdBoundaries_t * pBoundaries )
{
	if ( pNode->dChildren().GetLength()<2 )
	{
		if ( tSetup.m_pWarning )
			tSetup.m_pWarning->SetSprintf ( "order node requires at least two children" );
		return NULL;
	}

	CSphVector<ExtNode_i *> dChildren;
	ARRAY_FOREACH ( i, pNode->dChildren() )
	{
		ExtNode_i * pChild = ExtNode_i::Create ( pNode->dChildren()[i], tSetup, bUseBM25, pBoundaries );
		if ( !pChild || pChild->GotHitless() )
		{
			if ( tSetup.m_pWarning )
				tSetup.m_pWarning->SetSprintf ( "failed to create order node, hitlist unavailable" );
			ARRAY_FOREACH ( j, dChildren )
				SafeDelete ( dChildren[j] );
			return NULL;
		}
		dChildren.Add ( pChild );
	}
	ExtNode_i * pResult = new ExtOrder_c ( dChildren, tSetup );

	if ( pNode->GetCount() )
		return tSetup.m_pNodeCache->CreateProxy ( pResult, pNode, tSetup );

	return pResult;
}

ExtNode_i * ExtNode_i::Create ( const XQKeyword_t & tWord, const XQNode_t * pNode, const ISphQwordSetup & tSetup, bool bUseBM25 )
{
	return Create ( CreateQueryWord ( tWord, tSetup ), pNode, tSetup, bUseBM25 );
}


template <TermPosFilter_e TERMPOS>
static ExtNode_i * CreateTermposNode ( ISphQword * pQword, const XQNode_t * pNode, const ISphQwordSetup & tSetup, bool bUseBM25 )
{
	int iSwitch = 2*(bUseBM25?1:0) + (tSetup.m_pStats?1:0);
	switch ( iSwitch )
	{
	case 0:	return new ExtTermPos_T<TERMPOS, false, false>	( pQword, pNode, tSetup );
	case 1:	return new ExtTermPos_T<TERMPOS, false, true>	( pQword, pNode, tSetup );
	case 2:	return new ExtTermPos_T<TERMPOS, true, false>	( pQword, pNode, tSetup );
	case 3:	return new ExtTermPos_T<TERMPOS, true, true>	( pQword, pNode, tSetup );
	default:
		assert ( 0 && "Internal error" );
		return nullptr;
	}
}


static ExtNode_i * CreateHitlessNode ( ISphQword * pQword, const FieldMask_t & tFieldMask, const ISphQwordSetup & tSetup, bool bNotWeighted, bool bUseBM25 )
{
	int iSwitch = 2*(bUseBM25?1:0) + (tSetup.m_pStats?1:0);
	switch ( iSwitch )
	{
	case 0:	return new ExtTermHitless_T<false, false>	( pQword, tFieldMask, tSetup, bNotWeighted );
	case 1:	return new ExtTermHitless_T<false, true>	( pQword, tFieldMask, tSetup, bNotWeighted );
	case 2:	return new ExtTermHitless_T<true, false>	( pQword, tFieldMask, tSetup, bNotWeighted );
	case 3:	return new ExtTermHitless_T<true, true>	( pQword, tFieldMask, tSetup, bNotWeighted );
	default:
		assert ( 0 && "Internal error" );
		return nullptr;
	}
}


static ExtNode_i * CreateTermNode ( ISphQword * pQword, const FieldMask_t & tFieldMask, const ISphQwordSetup & tSetup, bool bNotWeighted, bool bUseBM25 )
{
	int iSwitch = 2*(bUseBM25?1:0) + (tSetup.m_pStats?1:0);
	switch ( iSwitch )
	{
	case 0:	return new ExtTerm_T<false, false>	( pQword, tFieldMask, tSetup, bNotWeighted );
	case 1:	return new ExtTerm_T<false, true>	( pQword, tFieldMask, tSetup, bNotWeighted );
	case 2:	return new ExtTerm_T<true, false>	( pQword, tFieldMask, tSetup, bNotWeighted );
	case 3:	return new ExtTerm_T<true, true>	( pQword, tFieldMask, tSetup, bNotWeighted );
	default:
		assert ( 0 && "Internal error" );
		return nullptr;
	}
}


static ExtNode_i * CreateTermNode ( ISphQword * pQword, const ISphQwordSetup & tSetup, bool bUseBM25 )
{
	int iSwitch = 2*(bUseBM25?1:0) + (tSetup.m_pStats?1:0);
	switch ( iSwitch )
	{
	case 0:	return new ExtTerm_T<false, false>	( pQword, tSetup );
	case 1:	return new ExtTerm_T<false, true>	( pQword, tSetup );
	case 2:	return new ExtTerm_T<true, false>	( pQword, tSetup );
	case 3:	return new ExtTerm_T<true, true>	( pQword, tSetup );
	default:
		assert ( 0 && "Internal error" );
		return nullptr;
	}
}


static ExtNode_i * CreateMultiAndNode ( const VecTraits_T<XQNode_t*> & dXQNodes, const ISphQwordSetup & tSetup, bool bUseBM25 )
{
	CSphVector<MultiAndTerm_t> dTerms;
	for ( const XQNode_t * pNode : dXQNodes )
		dTerms.Add ( { CreateQueryWord ( pNode->dWord(0), tSetup ), pNode } );

	return CreateMultiAndTerms ( dTerms, tSetup, bUseBM25, false );
}


ExtNode_i * ExtNode_i::Create ( ISphQword * pQword, const XQNode_t * pNode, const ISphQwordSetup & tSetup, bool bUseBM25 )
{
	assert ( pQword );

	if ( pNode->m_dSpec.m_iFieldMaxPos )
		pQword->m_iTermPos = TERM_POS_FIELD_LIMIT;

	if ( pNode->m_dSpec.m_dZones.GetLength() )
		pQword->m_iTermPos = TERM_POS_ZONES;

	if ( !pQword->m_bHasHitlist )
	{
		if ( tSetup.m_pWarning && pQword->m_iTermPos!=TERM_POS_NONE )
			tSetup.m_pWarning->SetSprintf ( "hitlist unavailable, position limit ignored" );

		return CreateHitlessNode ( pQword, pNode->m_dSpec.m_dFieldMask, tSetup, pNode->m_bNotWeighted, bUseBM25 );
	}

	switch ( pQword->m_iTermPos )
	{
		case TERM_POS_FIELD_STARTEND:	return CreateTermposNode<TERM_POS_FIELD_STARTEND> ( pQword, pNode, tSetup, bUseBM25 );
		case TERM_POS_FIELD_START:		return CreateTermposNode<TERM_POS_FIELD_START> ( pQword, pNode, tSetup, bUseBM25 );
		case TERM_POS_FIELD_END:		return CreateTermposNode<TERM_POS_FIELD_END> ( pQword, pNode, tSetup, bUseBM25 );
		case TERM_POS_FIELD_LIMIT:		return CreateTermposNode<TERM_POS_FIELD_LIMIT> ( pQword, pNode, tSetup, bUseBM25 );
		case TERM_POS_ZONES:			return CreateTermposNode<TERM_POS_ZONES> ( pQword, pNode, tSetup, bUseBM25 );
		default:						return CreateTermNode ( pQword, pNode->m_dSpec.m_dFieldMask, tSetup, pNode->m_bNotWeighted, bUseBM25 );
	}
}

ExtNode_i * ExtNode_i::Create ( const XQKeyword_t & tWord, const ISphQwordSetup & tSetup, DictRefPtr_c pZonesDict, bool bUseBM25 )
{
	return CreateTermNode ( CreateQueryWord ( tWord, tSetup, std::move (pZonesDict) ), tSetup, bUseBM25 );
}

//////////////////////////////////////////////////////////////////////////

ExtNode_c::ExtNode_c ( int64_t tmTimeout )
	: m_iMaxTimer { tmTimeout }
{
	m_dDocs[0].m_tRowID = INVALID_ROWID;
	m_dHits.Reserve ( MAX_BLOCK_DOCS );
}


void ExtNode_c::DebugDump ( int iLevel )
{
	DebugIndent ( iLevel );
	printf ( "ExtNode\n" );
}


void ExtNode_c::SetAtomPos ( int iPos )
{
	m_iAtomPos = iPos;
}


int ExtNode_c::GetAtomPos() const
{
	return m_iAtomPos;
}


void ExtNode_c::SetQPosReverse ()
{
	m_bQPosReverse = true;
}

void ExtNode_c::SetMaxTimeout ( int64_t iTimer )
{
	m_iMaxTimer = iTimer;
}

bool ExtNode_c::TimeExceeded() const
{
	return sph::TimeExceeded ( m_iMaxTimer );
}

int64_t ExtNode_c::GetMaxTimeout() const
{
	return m_iMaxTimer;
}


const ExtHit_t * ExtNode_c::GetHits ( const ExtDoc_t * pDocs )
{
	m_dHits.Resize(0);
	CollectHits ( pDocs );

	return ReturnHits ( m_bQPosReverse );
}


inline const ExtDoc_t * ExtNode_c::ReturnDocsChunk ( int iCount, const char * sNode, const char * sTerm )
{
	assert ( iCount>=0 && iCount<MAX_BLOCK_DOCS );
	m_dDocs[iCount].m_tRowID = INVALID_ROWID;

	PrintDocsChunk ( iCount, m_iAtomPos, m_dDocs, sNode, this, sTerm );
	return iCount ? m_dDocs : nullptr;
}


inline const ExtHit_t * ExtNode_c::ReturnHits ( bool bReverse )
{
	int iCount = m_dHits.GetLength();
	m_dHits.Add().m_tRowID = INVALID_ROWID;

#ifndef NDEBUG
	for ( int i=1; i<iCount; i++ )
	{
		bool bQPosPassed = ( ( bReverse && m_dHits[i-1].m_uQuerypos>=m_dHits[i].m_uQuerypos ) || ( !bReverse && m_dHits[i-1].m_uQuerypos<=m_dHits[i].m_uQuerypos ) );
		assert ( m_dHits[i-1].m_tRowID!=m_dHits[i].m_tRowID ||
			( m_dHits[i-1].m_uHitpos<m_dHits[i].m_uHitpos || ( m_dHits[i-1].m_uHitpos==m_dHits[i].m_uHitpos && bQPosPassed ) ) );

		assert ( m_dHits[i-1].m_tRowID <= m_dHits[i].m_tRowID );
	}
#endif

	PrintHitsChunk ( iCount, m_iAtomPos, iCount ? m_dHits.Begin() : nullptr, this );
	return m_dHits.Begin();
}


inline const ExtHit_t * ExtNode_c::ReturnHitsChunk ( int iCount, const char * sNode, bool bReverse )
{
	assert ( iCount>=0 && iCount<MAX_HITS );
	m_dHits[iCount].m_tRowID = INVALID_ROWID;

#ifndef NDEBUG
	for ( int i=1; i<iCount; i++ )
	{
		bool bQPosPassed = ( ( bReverse && m_dHits[i-1].m_uQuerypos>=m_dHits[i].m_uQuerypos ) || ( !bReverse && m_dHits[i-1].m_uQuerypos<=m_dHits[i].m_uQuerypos ) );
		assert ( m_dHits[i-1].m_tRowID!=m_dHits[i].m_tRowID ||
			( m_dHits[i-1].m_uHitpos<m_dHits[i].m_uHitpos || ( m_dHits[i-1].m_uHitpos==m_dHits[i].m_uHitpos && bQPosPassed ) ) );
	}
#endif

	const ExtHit_t * pHits = iCount ? m_dHits.Begin() : nullptr;
	PrintHitsChunk ( iCount, m_iAtomPos, pHits, this );
	return pHits;
}


//////////////////////////////////////////////////////////////////////////

struct ExtPayloadEntry_t
{
	RowID_t		m_tRowID;
	Hitpos_t	m_uHitpos;

	bool operator < ( const ExtPayloadEntry_t & rhs ) const
	{
		if ( m_tRowID!=rhs.m_tRowID )
			return ( m_tRowID<rhs.m_tRowID );
		return ( m_uHitpos<rhs.m_uHitpos );
	}
};

struct ExtPayloadKeyword_t : public XQKeyword_t
{
	CSphString	m_sDictWord;
	SphWordID_t	m_uWordID;
	float		m_fIDF;
	int			m_iDocs;
	int			m_iHits;
};

/// simple in-memory multi-term cache
template <bool ROWID_LIMITS>
class ExtPayloadBase_T : public ExtNode_c
{
public:
						ExtPayloadBase_T ( const XQNode_t * pNode, const ISphQwordSetup & tSetup, const RowIdBoundaries_t * pBoundaries );

	void				ResetNode ( const ISphQwordSetup & tSetup ) override;
	void				HintRowID ( RowID_t ) override {} // FIXME!!! implement with tree
	void				CollectHits ( const ExtDoc_t * pDocs ) override;
	int					GetQwords ( ExtQwordsHash_t & hQwords ) override;
	void				SetQwordsIDF ( const ExtQwordsHash_t & hQwords ) override;
	void				GetTerms ( const ExtQwordsHash_t &, CSphVector<TermPos_t> & ) const override;
	bool				GotHitless () override { return false; }
	int					GetDocsCount() const override { return m_tWord.m_iDocs; }
	uint64_t			GetWordID () const override { return m_tWord.m_uWordID; }
	void				SetRowidBoundaries ( const RowIdBoundaries_t & tBoundaries ) override {}

protected:
	CSphVector<ExtPayloadEntry_t> m_dCache;
	ExtPayloadKeyword_t	m_tWord;

	int					m_iCurDocsEnd;		///< end of the last docs chunk returned, exclusive, ie [begin,end)
	int					m_iCurHit;			///< end of the last hits chunk (within the last docs chunk) returned, exclusive

	QueryExecution_c *	m_pExecution = nullptr;

private:
	FieldMask_t			m_dFieldMask;
	RowIdBoundaries_t	m_tBoundaries;

	void				PopulateCache ( const ISphQwordSetup & tSetup, bool bFillStat );
	void				FetchHits ( ISphQword * pQword, bool bFillStat );
	void				FilterHits();
};

template<bool USE_BM25, bool ROWID_LIMITS>
class ExtPayload_T : public ExtPayloadBase_T<ROWID_LIMITS>
{
	using BASE = ExtPayloadBase_T<ROWID_LIMITS>;

public:
						ExtPayload_T ( const XQNode_t * pNode, const ISphQwordSetup & tSetup, const RowIdBoundaries_t * pBoundaries ) : BASE ( pNode, tSetup, pBoundaries ) {}

	const ExtDoc_t *	GetDocsChunk() final;
	NodeEstimate_t		Estimate ( int64_t iTotalDocs ) const final { return { 0.0f, 0, 0 }; }
};

template<bool ROWID_LIMITS>
ExtPayloadBase_T<ROWID_LIMITS>::ExtPayloadBase_T ( const XQNode_t * pNode, const ISphQwordSetup & tSetup, const RowIdBoundaries_t * pBoundaries )
	: ExtNode_c { tSetup.m_iMaxTimer }
{
	// sanity checks
	// this node must be only created for a huge OR of tiny expansions
	assert ( pNode->dWords().GetLength()==1 );
	assert ( pNode->dWord(0).m_pPayload );
	assert ( pNode->m_dSpec.m_dZones.GetLength()==0 && !pNode->m_dSpec.m_bZoneSpan );

	(XQKeyword_t &)m_tWord = pNode->dWord(0);
	m_dFieldMask = pNode->m_dSpec.m_dFieldMask;
	m_iAtomPos = m_tWord.m_iAtomPos;

	BYTE sTmpWord [ 3*SPH_MAX_WORD_LEN + 4 ];
	// our little stemming buffer (morphology aware dictionary might need to change the keyword)
	strncpy ( (char*)sTmpWord, m_tWord.m_sWord.cstr(), sizeof(sTmpWord) );
	sTmpWord[sizeof(sTmpWord)-1] = '\0';

	// setup keyword disk reader
	m_tWord.m_uWordID = tSetup.m_pDict->GetWordID ( sTmpWord );
	m_tWord.m_sDictWord = (const char *)sTmpWord;
	m_tWord.m_fIDF = -1.0f;
	m_tWord.m_iDocs = 0;
	m_tWord.m_iHits = 0;

	m_pExecution = &tSetup.m_tExecution;
	SetMaxTimeout ( tSetup.m_iMaxTimer );

	if ( pBoundaries )
		m_tBoundaries = *pBoundaries;

	PopulateCache ( tSetup, true );
}

template<bool ROWID_LIMITS>
void ExtPayloadBase_T<ROWID_LIMITS>::FetchHits ( ISphQword * pQword, bool bFillStat )
{
	m_dCache.Reserve ( Max ( pQword->m_iHits, pQword->m_iDocs ) );

	while (true)
	{
		const CSphMatch & tMatch = pQword->GetNextDoc();
		if ( tMatch.m_tRowID==INVALID_ROWID )
			break;

		pQword->SeekHitlist ( pQword->m_iHitlistPos );
		for ( Hitpos_t uHit = pQword->GetNextHit(); uHit!=EMPTY_HIT; uHit = pQword->GetNextHit() )
		{
			// apply field limits
			if ( !m_dFieldMask.Test ( HITMAN::GetField(uHit) ) )
				continue;

			if constexpr ( ROWID_LIMITS )
			{
				if ( !bFillStat && ( tMatch.m_tRowID < m_tBoundaries.m_tMinRowID || tMatch.m_tRowID > m_tBoundaries.m_tMaxRowID ) )
					continue;
			}

			// FIXME!!! apply zone limits too

			// apply field-start/field-end modifiers
			if ( m_tWord.m_bFieldStart && HITMAN::GetPos(uHit)!=1 )
				continue;
			if ( m_tWord.m_bFieldEnd && !HITMAN::IsEnd(uHit) )
				continue;

			// ok, this hit works, copy it
			ExtPayloadEntry_t & tEntry = m_dCache.Add();
			tEntry.m_tRowID = tMatch.m_tRowID;
			tEntry.m_uHitpos = uHit;
		}
	}

	m_dCache.Sort();
}

template<bool ROWID_LIMITS>
void ExtPayloadBase_T<ROWID_LIMITS>::FilterHits()
{
	auto * pFront = m_dCache.Begin();
	auto * pBack = (m_dCache.End()-1);

	if ( pBack->m_tRowID < m_tBoundaries.m_tMinRowID || pFront->m_tRowID > m_tBoundaries.m_tMaxRowID )
		m_dCache.Resize(0);
	else
	{
		bool bCutFront = pFront->m_tRowID < m_tBoundaries.m_tMinRowID;
		bool bCutBack =  pBack->m_tRowID > m_tBoundaries.m_tMaxRowID;
		if ( bCutFront || bCutBack )
		{
			auto * pPtr = pFront;
			auto * pEnd = pBack+1;
			int iCutFront = 0;

			if ( bCutFront )
			{
				pPtr = std::lower_bound ( pPtr, pEnd, m_tBoundaries.m_tMinRowID, []( auto & tEntry, RowID_t tValue ){ return tEntry.m_tRowID < tValue; } );
				iCutFront = pPtr-pFront;
			}

			if ( bCutBack )
			{
				pEnd = std::upper_bound ( pPtr, pEnd, m_tBoundaries.m_tMaxRowID, []( RowID_t tValue, auto & tEntry ){ return tValue < tEntry.m_tRowID; } );
				m_dCache.Resize ( pEnd-pFront );
			}

			m_dCache.Remove ( 0, iCutFront );
		}
	}
}

template<bool ROWID_LIMITS>
void ExtPayloadBase_T<ROWID_LIMITS>::PopulateCache ( const ISphQwordSetup & tSetup, bool bFillStat )
{
	std::unique_ptr<ISphQword> pQword = std::unique_ptr<ISphQword>(tSetup.QwordSpawn(m_tWord));
	pQword->m_sWord = m_tWord.m_sWord;
	pQword->m_uWordID = m_tWord.m_uWordID;
	pQword->m_sDictWord = m_tWord.m_sDictWord;
	pQword->m_bExpanded = true;

	bool bOk = tSetup.QwordSetup ( pQword.get() );

	// setup keyword idf and stats
	if ( bFillStat )
	{
		m_tWord.m_iDocs = pQword->m_iDocs;
		m_tWord.m_iHits = pQword->m_iHits;
	}

	// read and cache all docs and hits
	if ( bOk )
		FetchHits ( pQword.get(), bFillStat );
	
	if ( bFillStat && m_dCache.GetLength() )
	{
		// there might be duplicate documents, but not hits, lets recalculate docs count
		// FIXME!!! that not work for RT index - get rid of ExtPayloadBase_T and move PopulateCache code to index specific QWord
		// FIXME! if we have pseudo_sharding=1, we read all hits just to calculate the correct number of docs (instead of early filtering by rowid)
		//		  because of this we also can't hint individual qwords to the start of rowid boundaries
		RowID_t tLastRowID = m_dCache.Begin()->m_tRowID;
		const ExtPayloadEntry_t * pCur = m_dCache.Begin() + 1;
		const ExtPayloadEntry_t * pEnd = m_dCache.Begin() + m_dCache.GetLength();
		int iDocsTotal = 1;
		while ( pCur!=pEnd )
		{
			iDocsTotal += ( tLastRowID!=pCur->m_tRowID );
			tLastRowID = pCur->m_tRowID;
			pCur++;
		}
		m_tWord.m_iDocs = iDocsTotal;

		// remove hits that don't belong to our pseudo shard
		// we could do this earlier, but we need to collect hits to calculate the correct number of docs (affects weight calc)
		if constexpr ( ROWID_LIMITS )
			FilterHits();
	}

	m_iCurDocsEnd = 0;
	m_iCurHit = 0;
}

template<bool ROWID_LIMITS>
void ExtPayloadBase_T<ROWID_LIMITS>::ResetNode ( const ISphQwordSetup & tSetup )
{
	m_pExecution = &tSetup.m_tExecution;
	SetMaxTimeout ( tSetup.m_iMaxTimer );
	m_dCache.Resize ( 0 );
	PopulateCache ( tSetup, false );
}

template<bool ROWID_LIMITS>
void ExtPayloadBase_T<ROWID_LIMITS>::CollectHits ( const ExtDoc_t * pDocs )
{
	int iCurHit = m_iCurHit;
	const int iCurDocsEnd = m_iCurDocsEnd;

	while ( HasDocs(pDocs) && iCurHit<iCurDocsEnd )
	{
		// skip rejected documents
		while ( iCurHit<iCurDocsEnd && m_dCache[iCurHit].m_tRowID<pDocs->m_tRowID )
			iCurHit++;
		if ( iCurHit>=iCurDocsEnd )
			break;

		// skip non-matching documents
		RowID_t tRowID = m_dCache[iCurHit].m_tRowID;
		if ( pDocs->m_tRowID<tRowID )
		{
			while ( pDocs->m_tRowID<tRowID )
				pDocs++;
			if ( pDocs->m_tRowID!=tRowID )
				continue;
		}

		// copy accepted documents
		while ( iCurHit<iCurDocsEnd && m_dCache[iCurHit].m_tRowID==pDocs->m_tRowID )
		{
			ExtHit_t & tHit = m_dHits.Add();
			tHit.m_tRowID = m_dCache[iCurHit].m_tRowID;
			tHit.m_uHitpos = m_dCache[iCurHit].m_uHitpos;
			tHit.m_uQuerypos = (WORD) m_tWord.m_iAtomPos;
			tHit.m_uWeight = tHit.m_uMatchlen = tHit.m_uSpanlen = 1;
			iCurHit++;
		}
	}

	m_iCurHit = iCurHit;
}

template<bool ROWID_LIMITS>
int ExtPayloadBase_T<ROWID_LIMITS>::GetQwords ( ExtQwordsHash_t & hQwords )
{
	int iMax = -1;
	ExtQword_t tQword;
	tQword.m_sWord = m_tWord.m_sWord;
	tQword.m_sDictWord = m_tWord.m_sDictWord;
	tQword.m_iDocs = m_tWord.m_iDocs;
	tQword.m_iHits = m_tWord.m_iHits;
	tQword.m_fIDF = -1.0f;
	tQword.m_fBoost = m_tWord.m_fBoost;
	tQword.m_iQueryPos = m_tWord.m_iAtomPos;
	tQword.m_bExpanded = true;
	tQword.m_bExcluded = m_tWord.m_bExcluded;

	hQwords.Add ( tQword, m_tWord.m_sWord );
	if ( !m_tWord.m_bExcluded )
		iMax = Max ( iMax, m_tWord.m_iAtomPos );

	return iMax;
}

template<bool ROWID_LIMITS>
void ExtPayloadBase_T<ROWID_LIMITS>::SetQwordsIDF ( const ExtQwordsHash_t & hQwords )
{
	// pull idfs
	if ( m_tWord.m_fIDF<0.0f )
	{
		assert ( hQwords ( m_tWord.m_sWord ) );
		m_tWord.m_fIDF = hQwords ( m_tWord.m_sWord )->m_fIDF;
	}
}

template<bool ROWID_LIMITS>
void ExtPayloadBase_T<ROWID_LIMITS>::GetTerms ( const ExtQwordsHash_t & hQwords, CSphVector<TermPos_t> & dTermDupes ) const
{
	if ( m_tWord.m_bExcluded )
		return;

	ExtQword_t & tQword = hQwords[ m_tWord.m_sWord ];

	TermPos_t & tPos = dTermDupes.Add();
	tPos.m_uAtomPos = (WORD)m_tWord.m_iAtomPos;
	tPos.m_uQueryPos = (WORD)tQword.m_iQueryPos;
}

//////////////////////////////////////////////////////////////////////////

template <bool USE_BM25, bool ROWID_LIMITS>
const ExtDoc_t * ExtPayload_T<USE_BM25,ROWID_LIMITS>::GetDocsChunk()
{
	if ( !BASE::m_pExecution->CheckContinue() )
		return nullptr;

	int iDoc = 0;
	int iEnd = BASE::m_iCurDocsEnd;
	while ( iDoc<MAX_BLOCK_DOCS-1 && iEnd<BASE::m_dCache.GetLength() )
	{
		RowID_t tRowID = BASE::m_dCache[iEnd].m_tRowID;

		ExtDoc_t & tDoc = BASE::m_dDocs[iDoc++];
		tDoc.m_tRowID = tRowID;
		tDoc.m_uDocFields = 0;

		int iHitStart = iEnd;
		while ( iEnd<BASE::m_dCache.GetLength() && BASE::m_dCache[iEnd].m_tRowID==tRowID )
		{
			tDoc.m_uDocFields |= 1<< ( HITMAN::GetField ( BASE::m_dCache[iEnd].m_uHitpos ) );
			iEnd++;
		}

		if constexpr ( USE_BM25 )
		{
			int iHits = iEnd - iHitStart;
			tDoc.m_fTFIDF = float(iHits) / float(SPH_BM25_K1+iHits) * BASE::m_tWord.m_fIDF;
		}
	}

	BASE::m_iCurDocsEnd = iEnd;

	return BASE::ReturnDocsChunk ( iDoc, "payload", BASE::m_tWord.m_sDictWord.cstr() );
}

//////////////////////////////////////////////////////////////////////////

static ExtNode_i * CreatePayloadNode ( const XQNode_t * pNode, const ISphQwordSetup & tSetup, bool bUseBM25, const RowIdBoundaries_t * pBoundaries )
{
	int iSwitch = 2*(bUseBM25?1:0) + (pBoundaries?1:0);
	switch ( iSwitch )
	{
	case 0:	return new ExtPayload_T<false, false> ( pNode, tSetup, pBoundaries );
	case 1:	return new ExtPayload_T<false, true>  ( pNode, tSetup, pBoundaries );
	case 2: return new ExtPayload_T<true,  false> ( pNode, tSetup, pBoundaries );
	case 3: return new ExtPayload_T<true,  true>  ( pNode, tSetup, pBoundaries );
	default:
		assert ( 0 && "Internal error" );
		return nullptr;
	}
}


// Select flat merging for ordinary scored term ORs with at least four operands.
static bool CanUseFlatOr ( const XQNode_t & tNode, bool bUseBM25 )
{
	const int iTerms = tNode.dChildren().GetLength();
	if ( tNode.GetOp()!=SPH_QUERY_OR || !bUseBM25 || tNode.GetCount() || iTerms<4 || iTerms>32 )
		return false;

	for ( const auto * pChild : tNode.dChildren() )
	{
		if ( !pChild->dChildren().IsEmpty() || pChild->dWords().GetLength()!=1 || pChild->GetCount()
			|| pChild->m_bVirtuallyPlain || pChild->m_iAtomPos!=-1 || pChild->m_dSpec.m_iFieldMaxPos
			|| pChild->m_dSpec.m_bZoneSpan || !pChild->m_dSpec.m_dZones.IsEmpty() )
			return false;

		const auto & tWord = pChild->dWords()[0];
		if ( tWord.m_pPayload || tWord.m_bExpanded || tWord.m_bExcluded || tWord.m_bRegex
			|| tWord.m_bFieldStart || tWord.m_bFieldEnd || tWord.m_iBlendedGroup!=-1 )
			return false;
	}

	return true;
}


ExtNode_i * ExtNode_i::Create ( const XQNode_t * pNode, const ISphQwordSetup & tSetup, bool bUseBM25, const RowIdBoundaries_t * pBoundaries )
{
	// empty node?
	if ( pNode->IsEmpty() && pNode->GetOp()!=SPH_QUERY_SCAN )
		return nullptr;

	bool bRowidLimits = !!pBoundaries;

	if ( pNode->GetOp()==SPH_QUERY_SCAN )
		return CreateHitlessNode ( tSetup.ScanSpawn ( pNode->m_iAtomPos ), pNode->m_dSpec.m_dFieldMask, tSetup, true, bUseBM25 );

	if ( pNode->dWords().GetLength() || pNode->m_bVirtuallyPlain )
	{
		const int iWords = pNode->m_bVirtuallyPlain
			? pNode->dChildren().GetLength()
			: pNode->dWords().GetLength();

		if ( iWords==1 )
		{
			if ( pNode->dWord(0).m_bExpanded && pNode->dWord(0).m_pPayload )
				return CreatePayloadNode ( pNode, tSetup, bUseBM25, pBoundaries );

			if ( pNode->m_bVirtuallyPlain )
				return Create ( pNode->dChildren()[0], tSetup, bUseBM25, pBoundaries );
			return Create ( pNode->dWord(0), pNode, tSetup, bUseBM25 );
		}

		switch ( pNode->GetOp() )
		{
			case SPH_QUERY_PHRASE:
				return CreateMultiNode<ExtPhrase_c> ( pNode, tSetup, true, bUseBM25, pBoundaries );

			case SPH_QUERY_PROXIMITY:
				return CreateMultiNode<ExtProximity_c> ( pNode, tSetup, true, bUseBM25, pBoundaries );

			case SPH_QUERY_NEAR:
				return CreateMultiNode<ExtMultinear_c> ( pNode, tSetup, true, bUseBM25, pBoundaries );

			case SPH_QUERY_QUORUM:
			{
				assert ( pNode->dWords().IsEmpty() || pNode->dChildren().IsEmpty() );
				int iQuorumCount = pNode->dWords().GetLength()+pNode->dChildren().GetLength();
				int iThr = ExtQuorum_c::GetThreshold ( *pNode, iQuorumCount );
				bool bOrOperator = false;
				if ( iThr>=iQuorumCount )
				{
					// threshold is too high
					if ( tSetup.m_pWarning && !pNode->m_bPercentOp )
						tSetup.m_pWarning->SetSprintf ( "quorum threshold too high (words=%d, thresh=%d); replacing quorum operator with AND operator",
							iQuorumCount, pNode->m_iOpArg );

				} else if ( iQuorumCount>256 )
				{
					// right now quorum can only handle 256 words
					if ( tSetup.m_pWarning )
						tSetup.m_pWarning->SetSprintf ( "too many words (%d) for quorum; replacing with an AND", iQuorumCount );
				} else if ( iThr==1 )
				{
					bOrOperator = true;
				} else // everything is ok; create quorum node
				{
					return CreateMultiNode<ExtQuorum_c> ( pNode, tSetup, false, bUseBM25, pBoundaries );
				}

				// couldn't create quorum, make an AND node instead
				CSphVector<ExtNode_i*> dTerms;
				dTerms.Reserve ( iQuorumCount );

				for ( const XQKeyword_t& tWord: pNode->dWords() )
					dTerms.Add ( Create ( tWord, pNode, tSetup, bUseBM25 ) );

				for ( const XQNode_t* tNode: pNode->dChildren() )
					dTerms.Add ( Create ( tNode, tSetup, bUseBM25, pBoundaries ) );

				// make not simple, but optimized AND node.
				dTerms.Sort ( ExtNodeTF_fn() );

				ExtNode_i * pCur = dTerms[0];
				for ( int i=1; i<dTerms.GetLength(); i++ )
				{
					if ( !bOrOperator )
						pCur = new ExtAnd_c ( pCur, dTerms[i] );
					else
						pCur = new ExtOr_c ( pCur, dTerms[i] );
				}

				if ( pNode->GetCount() )
					return tSetup.m_pNodeCache->CreateProxy ( pCur, pNode, tSetup );
				return pCur;
			}
			default:
				assert ( 0 && "unexpected plain node type" );
				return NULL;
		}

	} else
	{
		int iChildren = pNode->dChildren().GetLength ();
		assert ( iChildren>0 );

		// special case, operator BEFORE
		if ( pNode->GetOp ()==SPH_QUERY_BEFORE )
		{
			// before operator can not handle ZONESPAN
			if ( tSetup.m_pWarning
				&& pNode->dChildren().any_of ( [] ( XQNode_t * pChild ) { return pChild->m_dSpec.m_bZoneSpan; } ) )
				tSetup.m_pWarning->SetSprintf ( "BEFORE operator is incompatible with ZONESPAN, ZONESPAN ignored" );
			return CreateOrderNode ( pNode, tSetup, bUseBM25, pBoundaries );
		}

		// special case, AND over terms (internally reordered for speed)
		bool bAndTerms = ( pNode->GetOp()==SPH_QUERY_AND );
		for ( int i=0; i<iChildren && bAndTerms; ++i )
		{
			const XQNode_t * pChildren = pNode->dChildren()[i];
			bAndTerms = ( pChildren->dWords().GetLength()==1 );
		}

		bool bZonespan = bAndTerms;
		for ( int i=0; i<iChildren && bZonespan; i++ )
			bZonespan &= pNode->dChildren()[i]->m_dSpec.m_bZoneSpan;

		if ( bAndTerms )
		{
			// check if we can create multi-and node
			bool bMultiAnd = !bZonespan && pNode->dChildren().GetLength()>1;
			for ( int i=0; i<iChildren && bMultiAnd; i++ )
			{
				const XQNode_t * pChild = pNode->dChildren()[i];
				const XQKeyword_t & tWord = pChild->dWord(0);
				if ( tWord.m_bFieldStart || tWord.m_bFieldEnd || tWord.m_pPayload || pChild->m_dSpec.m_iFieldMaxPos || pChild->m_dSpec.m_dZones.GetLength() )
				{
					bMultiAnd = false;
					break;
				}
			}

			ESphHitless eMode = tSetup.m_pIndex ? tSetup.m_pIndex->GetSettings().m_eHitless : SPH_HITLESS_NONE;
			if ( eMode==SPH_HITLESS_SOME || eMode==SPH_HITLESS_ALL )
				bMultiAnd = false;

			if ( !bMultiAnd )
			{
				// create eval-tree terms from query-tree nodes
				CSphVector<ExtNode_i*> dTerms;
				for ( int i=0; i<iChildren; i++ )
				{
					const XQNode_t * pChild = pNode->dChildren()[i];
					ExtNode_i * pTerm = ExtNode_i::Create ( pChild, tSetup, bUseBM25, pBoundaries );
					if ( pTerm )
						dTerms.Add ( pTerm );
				}

				// sort them by frequency, to speed up AND matching
				dTerms.Sort ( ExtNodeTF_fn() );

				// create the right eval-tree node
				ExtNode_i * pCur = dTerms[0];
				for ( int i=1; i<dTerms.GetLength(); i++ )
					if ( bZonespan )
						pCur = new ExtAndZonespan_c ( pCur, dTerms[i], tSetup, pNode->dChildren()[0] );
					else
						pCur = new ExtAnd_c ( pCur, dTerms[i] );

				// zonespan has Extra data which is not (yet?) covered by common-node optimizations,
				// so we need to avoid those for zonespan
				if ( !bZonespan && pNode->GetCount() )
					return tSetup.m_pNodeCache->CreateProxy ( pCur, pNode, tSetup );

				return pCur;
			}

			return CreateMultiAndNode ( pNode->dChildren(), tSetup, bUseBM25 );
		}

		// Multinear and phrase could be also non-plain, so here is the second entry for it.
		if ( pNode->GetOp()==SPH_QUERY_NEAR )
			return CreateMultiNode<ExtMultinear_c> ( pNode, tSetup, true, bUseBM25, pBoundaries );
		if ( pNode->GetOp()==SPH_QUERY_PHRASE )
			return CreateMultiNode<ExtPhrase_c> ( pNode, tSetup, true, bUseBM25, pBoundaries );

		if ( ExtNode_i * pBlockAndNot = CreateBlockAndNotNode ( *pNode, tSetup, bUseBM25 ) )
			return pBlockAndNot;

		const bool bFlatOr = CanUseFlatOr ( *pNode, bUseBM25 );

		std::vector<ExtNode_i *> dOrTerms;
		// generic create
		ExtNode_i * pCur = NULL;
		for ( int i=0; i<iChildren; i++ )
		{
			ExtNode_i * pNext = Create ( pNode->dChildren()[i], tSetup, bUseBM25, pBoundaries );
			if ( !pNext ) continue;
			if ( bFlatOr )
				dOrTerms.push_back(pNext);

			if ( !pCur )
			{
				pCur = pNext;
				continue;
			}
			switch ( pNode->GetOp() )
			{
				case SPH_QUERY_OR:			pCur = new ExtOr_c ( pCur, pNext ); break;
				case SPH_QUERY_MAYBE:		pCur = new ExtMaybe_c ( pCur, pNext ); break;
				case SPH_QUERY_AND:			pCur = new ExtAnd_c ( pCur, pNext ); break;
				case SPH_QUERY_ANDNOT:		pCur = new ExtAndNot_c ( pCur, pNext ); break;
				case SPH_QUERY_SENTENCE:
				case SPH_QUERY_PARAGRAPH:
					{
						const char * szUnit = pNode->GetOp()==SPH_QUERY_SENTENCE ? MAGIC_WORD_SENTENCE : MAGIC_WORD_PARAGRAPH;
						if ( bRowidLimits )
							pCur = new ExtUnit_T<true> ( pCur, pNext, pNode->m_dSpec.m_dFieldMask, tSetup, szUnit );
						else
							pCur = new ExtUnit_T<false> ( pCur, pNext, pNode->m_dSpec.m_dFieldMask, tSetup, szUnit );
					}
					break;
				case SPH_QUERY_NOTNEAR:		pCur = new ExtNotNear_c ( pCur, pNext, pNode->m_iOpArg ); break;
				default:					assert ( 0 && "internal error: unhandled op in ExtNode_i::Create()" ); break;
			}
		}
		if ( bFlatOr && dOrTerms.size()>=4 )
			static_cast<ExtOr_c *>(pCur)->SetFlatTerms(dOrTerms);

		if ( pCur && pNode->GetCount() )
			return tSetup.m_pNodeCache->CreateProxy ( pCur, pNode, tSetup );
		return pCur;
	}
}

//////////////////////////////////////////////////////////////////////////

template<bool USE_BM25, bool STATS>
inline void ExtTerm_T<USE_BM25,STATS>::Init ( ISphQword * pQword, const FieldMask_t & tFields, const ISphQwordSetup & tSetup, bool bNotWeighted )
{
	m_pProducer.reset();
	m_pQword.reset(pQword);
	m_pExecution = &tSetup.m_tExecution;
	m_pQword->SetPayloadRequirements ( USE_BM25, m_bCollectHits );
	m_bNotWeighted = bNotWeighted;
	m_iAtomPos = pQword->m_iAtomPos;
	m_dQueriedFields = tFields;
	m_bHasWideFields = false;
	if ( tSetup.m_bHasWideFields )
		for ( int i=1; i<FieldMask_t::SIZE && !m_bHasWideFields; i++ )
			if ( m_dQueriedFields[i] )
				m_bHasWideFields = true;
	SetMaxTimeout ( tSetup.m_iMaxTimer );

	if constexpr(STATS)
	{
		m_pStats = tSetup.m_pStats;
	}
}


template<bool USE_BM25, bool STATS>
ExtTerm_T<USE_BM25,STATS>::ExtTerm_T ( ISphQword * pQword, const ISphQwordSetup & tSetup )
	: m_pQword ( pQword )
	, m_pExecution ( &tSetup.m_tExecution )
{
	m_pQword->SetPayloadRequirements ( USE_BM25, m_bCollectHits );

	m_iAtomPos = pQword->m_iAtomPos;
	m_dQueriedFields.SetAll();
	m_bHasWideFields = tSetup.m_bHasWideFields;
	SetMaxTimeout( tSetup.m_iMaxTimer );

	if constexpr ( STATS )
	{
		m_pStats = tSetup.m_pStats;
	}
}


template<bool USE_BM25, bool STATS>
void ExtTerm_T<USE_BM25,STATS>::SetCollectHits()
{
	m_bCollectHits = true;
	if ( m_pProducer )
		m_pProducer->SetPayloadRequirements ( { USE_BM25, true } );
	else if ( m_pQword )
		m_pQword->SetPayloadRequirements ( USE_BM25, true );
}


template<bool USE_BM25, bool STATS>
void ExtTerm_T<USE_BM25,STATS>::ResetNode ( const ISphQwordSetup & tSetup )
{
	m_pProducer.reset();
	m_pExecution = &tSetup.m_tExecution;
	m_tProducerHint = 0;
	SetMaxTimeout ( tSetup.m_iMaxTimer );
	m_pQword->Reset ();
	tSetup.QwordSetup ( m_pQword.get() );
	m_dStoredHits.Resize(0);
}


template<bool USE_BM25, bool STATS>
MatchCapabilities_t ExtTerm_T<USE_BM25,STATS>::GetMatchCapabilities ( const PostingWindowContext_c & tContext ) const
{
	// Without a parent continuation check, keep the term node in charge of cancellation.
	if ( !m_pQword || WasStopped() || m_pProducer || !tContext.HasControl() || USE_BM25 || m_bCollectHits || m_bHasWideFields
		|| m_pQword->m_bExpanded || !m_pQword->m_bHasHitlist || m_pQword->m_iTermPos!=TERM_POS_NONE || m_tProducerHint || m_tBoundaries.m_tMaxRowID!=INVALID_ROWID )
		return {};

	return { true, true, true };
}


template<bool USE_BM25, bool STATS>
std::unique_ptr<MatchWindow_c> ExtTerm_T<USE_BM25,STATS>::CreateMembershipCursor ( const PostingWindowContext_c & tContext )
{
	if ( !m_pQword || WasStopped() || m_pProducer )
		return nullptr;

	if ( !GetMatchCapabilities(tContext).m_bNativeFill )
		return CreateDocsToWindowAdapter ( *this, tContext );

	return m_pQword->CreatePostingWindow ( m_dQueriedFields.GetMask32(), tContext );
}


template<bool USE_BM25, bool STATS>
std::unique_ptr<PostingProducer_i> ExtTerm_T<USE_BM25,STATS>::CreateProducer ( PostingCandidateFilter_c * pFilter )
{
	TermProducerSetup_t tSetup;
	tSetup.m_tFields = m_dQueriedFields;
	tSetup.m_bWideFields = m_bHasWideFields;
	tSetup.m_tMin = m_tBoundaries.m_tMinRowID;
	tSetup.m_uEnd = m_tBoundaries.m_tMaxRowID==INVALID_ROWID ? INVALID_ROWID : m_tBoundaries.m_tMaxRowID+1;
	tSetup.m_iCapacity = MAX_BLOCK_DOCS-1;
	tSetup.m_tPayloads = { USE_BM25, m_bCollectHits };
	tSetup.m_pFilter = pFilter;
	tSetup.m_tContext = { *m_pExecution, m_pStats };
	auto pProducer = CreateTermProducer ( *m_pQword, tSetup );
	if ( pProducer && m_tProducerHint )
		pProducer->HintRowID(m_tProducerHint);

	return pProducer;
}


template<bool USE_BM25, bool STATS>
bool ExtTerm_T<USE_BM25,STATS>::SetCandidateFilter ( PostingCandidateFilter_c * pFilter )
{
	if ( !pFilter )
	{
		m_pProducer.reset();
		return true;
	}

	auto pProducer = CreateProducer(pFilter);
	if ( !pProducer )
		return false;

	m_pProducer = std::move(pProducer);
	return true;
}


template<bool USE_BM25, bool STATS>
const ExtDoc_t * ExtTerm_T<USE_BM25,STATS>::GetDocsChunk()
{
	if ( !m_pQword->m_iDocs )
		return NULL;

	if ( !m_pProducer )
		m_pProducer = CreateProducer(nullptr);

	const auto tBatch = m_pProducer->NextCandidates(MAX_BLOCK_DOCS-1);
	if ( !tBatch.m_iCount )
		return nullptr;

	const QwordDoc_t * pDocs = tBatch.m_pDocs ? tBatch.m_pDocs : m_pProducer->ReadPayloads();
	if ( !pDocs )
	{
		m_pExecution->Stop();
		return nullptr;
	}

	StoredHit_t * pStoredHit = nullptr;
	StoredHit_t * pFirstHit = nullptr;
	if ( m_bCollectHits )
	{
		int iLength = m_dStoredHits.GetLength();
		m_dStoredHits.Reserve ( iLength+MAX_BLOCK_DOCS );
		pStoredHit = m_dStoredHits.End();
		pFirstHit = pStoredHit-iLength;	// hack to get to m_pData
	}

	int iDoc = tBatch.m_iCount;
	for ( int i=0; i<iDoc; ++i )
	{
		const auto & tSrc = pDocs[i];
		auto & tDoc = m_dDocs[i];
		tDoc.m_tRowID = tSrc.m_tRowID;
		tDoc.m_uDocFields = tSrc.m_uFields & m_dQueriedFields.GetMask32();
		if constexpr ( USE_BM25 )
			tDoc.m_fTFIDF = float(tSrc.m_uMatchHits) / float(tSrc.m_uMatchHits+SPH_BM25_K1) * m_fIDF;

		if ( m_bCollectHits )
			*pStoredHit++ = { tSrc.m_iHitlistPos, tSrc.m_tRowID, tSrc.m_uMatchHits };
	}

	if ( m_bCollectHits )
		m_dStoredHits.Resize ( pStoredHit-pFirstHit );

	if constexpr ( STATS )
	{
		assert(m_pStats);
		m_pStats->m_iFetchedDocs += iDoc;
	}

	return ReturnDocsChunk ( iDoc, "term", m_pQword->m_sDictWord.cstr() );
}

// let the OS fetch the hitlists of the matched documents in one go before CollectHits walks them one by one;
// pStoredHit is the first stored hit of the current chunk, the matched docs and the stored hits are both in rowid order
template<bool USE_BM25, bool STATS>
void ExtTerm_T<USE_BM25,STATS>::PrefetchMatchedHits ( const ExtDoc_t * pMatched, const StoredHit_t * pStoredHit ) const
{
	if ( !m_pQword->WantHitPrefetch() )
		return;

	SphOffset_t dOffsets[MAX_BLOCK_DOCS];
	DWORD dHits[MAX_BLOCK_DOCS];
	int iToPrefetch = 0;
	for ( const ExtDoc_t * pDoc = pMatched; HasDocs(pDoc) && iToPrefetch<MAX_BLOCK_DOCS; pDoc++ )
	{
		while ( pStoredHit->m_tRowID < pDoc->m_tRowID )
			pStoredHit++;

		if ( pStoredHit->m_tRowID!=pDoc->m_tRowID )
			continue;

		dOffsets[iToPrefetch] = pStoredHit->m_tHitlistOffset;
		dHits[iToPrefetch++] = pStoredHit->m_uHits;
	}

	m_pQword->PrefetchHits ( dOffsets, dHits, iToPrefetch );
}


template<bool USE_BM25, bool STATS>
void ExtTerm_T<USE_BM25,STATS>::CollectHits ( const ExtDoc_t * pMatched )
{
	if ( !pMatched )
		return;

	m_dStoredHits.Add().m_tRowID = INVALID_ROWID;
	StoredHit_t * pStoredHit = m_dStoredHits.Begin();

	PrefetchMatchedHits ( pMatched, pStoredHit );

	for ( ; HasDocs(pMatched); pMatched++ )
	{
		while ( pStoredHit->m_tRowID < pMatched->m_tRowID )
			pStoredHit++;

		if ( pStoredHit->m_tRowID!=pMatched->m_tRowID )
			continue;

		// setup hitlist reader
		m_pQword->SeekHitlist ( pStoredHit->m_tHitlistOffset );

		while (true)
		{
			// get next hit
			Hitpos_t uHit = m_pQword->GetNextHit();
			if ( uHit==EMPTY_HIT )
			{
				// no more hits; get next acceptable document
				pStoredHit++;
				break;
			}

			if ( !( m_dQueriedFields.Test ( HITMAN::GetField(uHit) ) ) )
				continue;

			ExtHit_t & tHit = m_dHits.Add();
			tHit.m_tRowID = pStoredHit->m_tRowID;
			tHit.m_uHitpos = uHit;
			tHit.m_uQuerypos = (WORD) m_iAtomPos; // assume less that 64K words per query
			tHit.m_uWeight = tHit.m_uMatchlen = tHit.m_uSpanlen = 1;
		}
	}

	if constexpr ( STATS )
	{
		int nHits = m_dHits.GetLength();
		assert(m_pStats);
		m_pStats->m_iFetchedHits += nHits;
	}

	// we assume that GetHits doesn't get called multiple times for the same docids in pMatched
	// so let's drop the stored hits that we already used
	// so that we won't need to loop through them the next time GetHits gets called for the same docs chunk
	// however, remove only the hits that we've processed. others will be processed in the next GetDocsChunk() call
	int nProcessed = int ( pStoredHit-m_dStoredHits.Begin() );
	m_dStoredHits.Pop();	// end marker
	m_dStoredHits.Remove ( 0, nProcessed );
}


template<bool USE_BM25, bool STATS>
int ExtTerm_T<USE_BM25,STATS>::GetQwords ( ExtQwordsHash_t & hQwords )
{
	m_fIDF = 0.0f;

	ExtQword_t * pQword = hQwords ( m_pQword->QwordKey() );
	if ( !m_bNotWeighted && pQword && !pQword->m_bExcluded )
		pQword->m_iQueryPos = Min ( pQword->m_iQueryPos, m_pQword->m_iAtomPos );

	if ( m_bNotWeighted || pQword )
		return m_pQword->m_bExcluded ? -1 : m_pQword->m_iAtomPos;

	m_fIDF = -1.0f;
	ExtQword_t tInfo;
	tInfo.m_sWord = m_pQword->m_sWord;
	tInfo.m_sDictWord = m_pQword->m_sDictWord;
	tInfo.m_iDocs = m_pQword->m_iDocs;
	tInfo.m_iHits = m_pQword->m_iHits;
	tInfo.m_iQueryPos = m_pQword->m_iAtomPos;
	tInfo.m_fIDF = -1.0f; // suppress gcc 4.2.3 warning
	tInfo.m_fBoost = m_pQword->m_fBoost;
	tInfo.m_bExpanded = m_pQword->m_bExpanded;
	tInfo.m_bExcluded = m_pQword->m_bExcluded;
	hQwords.Add ( tInfo, m_pQword->QwordKey() );
	return m_pQword->m_bExcluded ? -1 : m_pQword->m_iAtomPos;
}


template<bool USE_BM25, bool STATS>
void ExtTerm_T<USE_BM25,STATS>::SetQwordsIDF ( const ExtQwordsHash_t & hQwords )
{
	if ( m_fIDF<0.0f )
	{
		assert ( hQwords ( m_pQword->QwordKey() ) );
		m_fIDF = hQwords ( m_pQword->QwordKey() )->m_fIDF;
	}
}


template<bool USE_BM25, bool STATS>
void ExtTerm_T<USE_BM25,STATS>::GetTerms ( const ExtQwordsHash_t & hQwords, CSphVector<TermPos_t> & dTermDupes ) const
{
	if ( m_bNotWeighted || m_pQword->m_bExcluded )
		return;

	ExtQword_t & tQword = hQwords[ m_pQword->QwordKey() ];

	TermPos_t & tPos = dTermDupes.Add ();
	tPos.m_uAtomPos = (WORD)m_pQword->m_iAtomPos;
	tPos.m_uQueryPos = (WORD)tQword.m_iQueryPos;
}


template<bool USE_BM25, bool STATS>
uint64_t ExtTerm_T<USE_BM25,STATS>::GetWordID () const
{
	if ( m_pQword->m_uWordID )
		return m_pQword->m_uWordID;

	return sphFNV64 ( m_pQword->m_sDictWord.cstr() );
}


template<bool USE_BM25, bool STATS>
void ExtTerm_T<USE_BM25,STATS>::HintRowID ( RowID_t tRowID )
{
	m_tProducerHint = Max ( m_tProducerHint, tRowID );
	if ( m_pProducer )
		m_pProducer->HintRowID(tRowID);
	else
		m_pQword->HintRowID(tRowID);

	if constexpr ( STATS )
	{
		assert(m_pStats);
		m_pStats->m_iSkips++;
	}
}


template<bool USE_BM25, bool STATS>
void ExtTerm_T<USE_BM25,STATS>::SetRowidBoundaries ( const RowIdBoundaries_t & tBoundaries )
{
	assert ( !m_pProducer );
	m_tBoundaries = tBoundaries;

	HintRowID ( tBoundaries.m_tMinRowID );
}


template<bool USE_BM25, bool STATS>
void ExtTerm_T<USE_BM25,STATS>::DebugDump ( int iLevel )
{
	DebugIndent ( iLevel );
	printf ( "ExtTerm: %s at: %d ", m_pQword->m_sWord.cstr(), m_pQword->m_iAtomPos );

	if ( m_dQueriedFields.TestAll(true) )
		printf ( "(all)\n" );
	else
	{
		bool bFirst = true;
		printf ( "in: " );
		for ( int iField=0; iField<SPH_MAX_FIELDS; iField++ )
		{
			if ( m_dQueriedFields.Test ( iField ) )
			{
				if ( !bFirst )
					printf ( ", " );
				printf ( "%d", iField );
				bFirst = false;
			}
		}
		printf ( "\n" );
	}
}


//////////////////////////////////////////////////////////////////////////

template<bool USE_BM25, bool STATS>
ExtTermHitless_T<USE_BM25,STATS>::ExtTermHitless_T ( ISphQword * pQword, const FieldMask_t & dFields, const ISphQwordSetup & tSetup, bool bNotWeighted )
	: BASE ( pQword, dFields, tSetup, bNotWeighted )
{}


template<bool USE_BM25, bool STATS>
void ExtTermHitless_T<USE_BM25,STATS>::CollectHits ( const ExtDoc_t * pMatched )
{
	if ( !pMatched )
		return;

	this->m_dStoredHits.Add().m_tRowID = INVALID_ROWID;
	typename BASE::StoredHit_t * pStoredHit = this->m_dStoredHits.Begin();

	for ( ; HasDocs(pMatched); pMatched++ )
	{
		while ( pStoredHit->m_tRowID < pMatched->m_tRowID )
			pStoredHit++;

		if ( pStoredHit->m_tRowID!=pMatched->m_tRowID )
			continue;

		DWORD uMaxFields = SPH_MAX_FIELDS;
		if ( !this->m_bHasWideFields )
		{
			uMaxFields = 0;
			DWORD uFields = pMatched->m_uDocFields;
			while ( uFields ) // count up to highest bit, max value is 32
			{
				uFields >>= 1;
				uMaxFields++;
			}
		}

		for ( DWORD uFieldPos=0; uFieldPos<uMaxFields; uFieldPos++ )
		{
			if ( ( pMatched->m_uDocFields & ( 1 << uFieldPos ) ) && this->m_dQueriedFields.Test ( uFieldPos ) )
			{
				// emit hit
				ExtHit_t & tHit = this->m_dHits.Add();
				tHit.m_tRowID = pMatched->m_tRowID;
				tHit.m_uHitpos = HITMAN::Create ( uFieldPos, -1 );
				tHit.m_uQuerypos = (WORD) (this->m_iAtomPos);
				tHit.m_uWeight = tHit.m_uMatchlen = tHit.m_uSpanlen = 1;
			}
		}
	}

	if constexpr ( STATS )
	{
		int nHits = this->m_dHits.GetLength();
		assert ( this->m_pStats );
		this->m_pStats->m_iFetchedHits += nHits;
	}

	// same logic as in ExtTerm_T::CollectHits
	int nProcessed = int ( pStoredHit-this->m_dStoredHits.Begin() );
	this->m_dStoredHits.Pop();	// end marker
	this->m_dStoredHits.Remove ( 0, nProcessed );
}

//////////////////////////////////////////////////////////////////////////

BufferedNode_c::BufferedNode_c()
{
	Reset();
}


void BufferedNode_c::Reset()
{
	m_pRawDocs = nullptr;
	m_pRawDoc = nullptr;
	m_pRawHit = nullptr;
	m_dMyDocs[0].m_tRowID = INVALID_ROWID;
	m_dMyHits.Resize(0);
}


void BufferedNode_c::CopyMatchingHits ( CSphVector<ExtHit_t> & dHits, const ExtDoc_t * pDocs )
{
	m_dMyHits.Add().m_tRowID = INVALID_ROWID;

	dHits.Resize(0);
	const ExtHit_t * pMyHit = m_dMyHits.Begin();

	while ( HasDocs(pDocs) )
	{
		while ( pMyHit->m_tRowID < pDocs->m_tRowID )
			pMyHit++;

		while ( pMyHit->m_tRowID==pDocs->m_tRowID )
			dHits.Add ( *pMyHit++ );

		pDocs++;
	}

	// remove only the hits that we've processed. others will be processed in the next GetDocsChunk() call
	int nProcessed = int ( pMyHit-m_dMyHits.Begin() );
	m_dMyHits.Pop();	// end marker
	m_dMyHits.Remove ( 0, nProcessed );
}

//////////////////////////////////////////////////////////////////////////

template < TermPosFilter_e T, class NODE >
ExtConditional_T<T,NODE>::ExtConditional_T ( ISphQword * pQword, const XQNode_t * pNode, const ISphQwordSetup & tSetup )
	: ExtNode_c { tSetup.m_iMaxTimer }
	, BufferedNode_c ()
	, Acceptor_c ( pQword, pNode, tSetup )
{
	// we still need those hits even if the ranker hints us that we can ignore them
	m_tNode.SetCollectHits();
}


template < TermPosFilter_e T, class NODE >
void ExtConditional_T<T,NODE>::ResetNode ( const ISphQwordSetup & tSetup )
{
	BufferedNode_c::Reset();
	TermAcceptor_T<T>::Reset();
	m_tNode.Reset(tSetup);
}

//////////////////////////////////////////////////////////////////////////

TermAcceptor_T<TERM_POS_FIELD_LIMIT>::TermAcceptor_T ( ISphQword *, const XQNode_t * pNode, const ISphQwordSetup & )
	: m_iMaxFieldPos ( pNode->m_dSpec.m_iFieldMaxPos )
{}


inline bool TermAcceptor_T<TERM_POS_FIELD_LIMIT>::IsAcceptableHit ( const ExtHit_t * pHit ) const
{
	return HITMAN::GetPos ( pHit->m_uHitpos )<=m_iMaxFieldPos;
}

template<>
inline bool TermAcceptor_T<TERM_POS_FIELD_START>::IsAcceptableHit ( const ExtHit_t * pHit ) const
{
	return HITMAN::GetPos ( pHit->m_uHitpos )==1;
}

template<>
inline bool TermAcceptor_T<TERM_POS_FIELD_END>::IsAcceptableHit ( const ExtHit_t * pHit ) const
{
	return HITMAN::IsEnd ( pHit->m_uHitpos );
}

template<>
inline bool TermAcceptor_T<TERM_POS_FIELD_STARTEND>::IsAcceptableHit ( const ExtHit_t * pHit ) const
{
	return HITMAN::GetPos ( pHit->m_uHitpos )==1 && HITMAN::IsEnd ( pHit->m_uHitpos );
}


TermAcceptor_T<TERM_POS_ZONES>::TermAcceptor_T ( ISphQword *, const XQNode_t * pNode, const ISphQwordSetup & tSetup )
	: m_pZoneChecker ( tSetup.m_pZoneChecker )
	, m_dZones ( pNode->m_dSpec.m_dZones )
{}


inline bool TermAcceptor_T<TERM_POS_ZONES>::IsAcceptableHit ( const ExtHit_t * pHit ) const
{
	assert ( m_pZoneChecker );

	if ( m_tLastZoneRowID!=pHit->m_tRowID )
		m_iCheckFrom = 0;

	m_tLastZoneRowID = pHit->m_tRowID;

	// only check zones that actually match this document
	for ( int i=m_iCheckFrom; i<m_dZones.GetLength(); i++ )
	{
		SphZoneHit_e eState = m_pZoneChecker->IsInZone ( m_dZones[i], pHit, NULL );
		switch ( eState )
		{
			case SPH_ZONE_FOUND:
				return true;
			case SPH_ZONE_NO_DOCUMENT:
				Swap ( m_dZones[i], m_dZones[m_iCheckFrom] );
				m_iCheckFrom++;
				break;
			default:
				break;
		}
	}
	return false;
}


inline void TermAcceptor_T<TERM_POS_ZONES>::Reset()
{
	m_tLastZoneRowID = INVALID_ROWID;
	m_iCheckFrom = 0;
}

//////////////////////////////////////////////////////////////////////////

template < TermPosFilter_e T, class NODE >
const ExtDoc_t * ExtConditional_T<T,NODE>::GetDocsChunk()
{
	// fetch more docs if needed
	if ( !HasDocs(m_pRawDocs) )
	{
		m_pRawDocs = m_tNode.GetDocsChunk();
		if ( !HasDocs(m_pRawDocs) )
			return nullptr;

		m_pRawDoc = m_pRawDocs;
		m_pRawHit = m_tNode.GetHits(m_pRawDoc);
	}

	// filter the hits, and build the documents list
	int iMyDoc = 0;

	const ExtDoc_t * pDoc = m_pRawDoc;
	const ExtHit_t * pHit = m_pRawHit;

	while (true)
	{
		if ( iMyDoc==MAX_BLOCK_DOCS-1 )
			break;

		// did we touch all the hits we had? if so, we're fully done with
		// current raw docs block, and should start a new one
		if ( !HasHits(pHit) )
		{
			m_pRawDocs = m_tNode.GetDocsChunk();
			if ( !HasDocs(m_pRawDocs) )
				break;

			pDoc = m_pRawDocs;
			pHit = m_tNode.GetHits(pDoc);
			continue;
		}

		// scan until next acceptable hit
		while ( pHit->m_tRowID < pDoc->m_tRowID ) // skip leftovers
			pHit++;

		while ( HasHits(pHit) && !Acceptor_c::IsAcceptableHit(pHit) ) // skip unneeded hits
			pHit++;

		if ( !HasHits(pHit) ) // check for eof
			continue;

		// find and emit new document
		while ( pDoc->m_tRowID<pHit->m_tRowID )
			pDoc++; // FIXME? unsafe in broken cases

		assert ( pDoc->m_tRowID==pHit->m_tRowID );
		assert ( iMyDoc<MAX_BLOCK_DOCS-1 );

		m_dMyDocs[iMyDoc++] = *pDoc;
		m_dMyHits.Add ( *(pHit++) );

		// copy acceptable hits for this document
		for ( ; pHit->m_tRowID==pDoc->m_tRowID; pHit++ )
		{
			if ( Acceptor_c::IsAcceptableHit ( pHit ) )
				m_dMyHits.Add ( *pHit );
		}
	}

	m_pRawDoc = pDoc;
	m_pRawHit = pHit;

	assert ( iMyDoc>=0 && iMyDoc<MAX_BLOCK_DOCS );
	m_dMyDocs[iMyDoc].m_tRowID = INVALID_ROWID;

	PrintDocsChunk ( iMyDoc, m_tNode.GetAtomPos(), m_dMyDocs, "cond", this );

	return iMyDoc ? m_dMyDocs : nullptr;
}


template < TermPosFilter_e T, class NODE >
void ExtConditional_T<T, NODE>::CollectHits ( const ExtDoc_t * pDocs )
{
	CopyMatchingHits ( m_dHits, pDocs );
	PrintHitsChunk ( m_dHits.GetLength(), m_tNode.GetAtomPos(), m_dHits.Begin(), this );
}


template < TermPosFilter_e T, class NODE >
void ExtConditional_T<T, NODE>::HintRowID ( RowID_t tRowID )
{
	m_tNode.HintRowID ( tRowID );
}


template < TermPosFilter_e T, class NODE >
int ExtConditional_T<T, NODE>::GetQwords ( ExtQwordsHash_t & hQwords )
{
	return m_tNode.GetQwords ( hQwords );
}


template < TermPosFilter_e T, class NODE >
void ExtConditional_T<T, NODE>::SetQwordsIDF ( const ExtQwordsHash_t & hQwords )
{
	return m_tNode.SetQwordsIDF ( hQwords );
}


template < TermPosFilter_e T, class NODE >
void ExtConditional_T<T, NODE>::GetTerms ( const ExtQwordsHash_t & hQwords, CSphVector<TermPos_t> & dTermDupes ) const
{
	return m_tNode.GetTerms ( hQwords, dTermDupes );
}


template < TermPosFilter_e T, class NODE >
uint64_t ExtConditional_T<T, NODE>::GetWordID() const
{
	return m_tNode.GetWordID();
}


template < TermPosFilter_e T, class NODE >
void ExtConditional_T<T, NODE>::SetAtomPos ( int iPos )
{
	m_tNode.SetAtomPos(iPos);
}


template < TermPosFilter_e T, class NODE >
int ExtConditional_T<T, NODE>::GetAtomPos() const
{
	return m_tNode.GetAtomPos();
}


//////////////////////////////////////////////////////////////////////////

ExtTwofer_c::ExtTwofer_c ( ExtNode_i * pFirst, ExtNode_i * pSecond )
{
	Init ( pFirst, pSecond );
}

inline void	ExtTwofer_c::Init ( ExtNode_i * pLeft, ExtNode_i * pRight )
{
	m_pLeft = std::unique_ptr<ExtNode_i>(pLeft);
	m_pRight = std::unique_ptr<ExtNode_i>(pRight);
	m_pDocL = nullptr;
	m_pDocR = nullptr;
	m_uNodePosL = 0;
	m_uNodePosR = 0;
	m_iAtomPos = ( pLeft && pLeft->GetAtomPos() ) ? pLeft->GetAtomPos() : 0;
	if ( pRight && pRight->GetAtomPos() && pRight->GetAtomPos()<m_iAtomPos && m_iAtomPos!=0 )
		m_iAtomPos = pRight->GetAtomPos();
	int64_t tmTimeout = 0;
	if ( pLeft )
		tmTimeout = pLeft->GetMaxTimeout();
	if ( !tmTimeout && pRight )
		tmTimeout = pRight->GetMaxTimeout();
	SetMaxTimeout ( tmTimeout );
}

void ExtTwofer_c::ResetNode ( const ISphQwordSetup & tSetup )
{
	m_pLeft->Reset ( tSetup );
	m_pRight->Reset ( tSetup );
	m_pDocL = nullptr;
	m_pDocR = nullptr;
}

int ExtTwofer_c::GetQwords ( ExtQwordsHash_t & hQwords )
{
	int iMax1 = m_pLeft->GetQwords ( hQwords );
	int iMax2 = m_pRight->GetQwords ( hQwords );
	return Max ( iMax1, iMax2 );
}

void ExtTwofer_c::SetQwordsIDF ( const ExtQwordsHash_t & hQwords )
{
	m_pLeft->SetQwordsIDF ( hQwords );
	m_pRight->SetQwordsIDF ( hQwords );
}


void ExtTwofer_c::GetTerms ( const ExtQwordsHash_t & hQwords, CSphVector<TermPos_t> & dTermDupes ) const
{
	m_pLeft->GetTerms ( hQwords, dTermDupes );
	m_pRight->GetTerms ( hQwords, dTermDupes );
}


bool ExtTwofer_c::GotHitless ()
{
	return m_pLeft->GotHitless() || m_pRight->GotHitless();
}


void ExtTwofer_c::DebugDumpT ( const char * sName, int iLevel )
{
	DebugIndent ( iLevel );
	printf ( "%s:\n", sName );
	m_pLeft->DebugDump ( iLevel+1 );
	m_pRight->DebugDump ( iLevel+1 );
}


void ExtTwofer_c::SetNodePos ( WORD uPosLeft, WORD uPosRight )
{
	m_uNodePosL = uPosLeft;
	m_uNodePosR = uPosRight;
}


void ExtTwofer_c::HintRowID ( RowID_t tRowID )
{
	m_pLeft->HintRowID ( tRowID );
	m_pRight->HintRowID ( tRowID );
}


uint64_t ExtTwofer_c::GetWordID () const
{
	uint64_t dHash[2];
	dHash[0] = m_pLeft->GetWordID();
	dHash[1] = m_pRight->GetWordID();
	return sphFNV64 ( dHash, sizeof(dHash) );
}


void ExtTwofer_c::SetCollectHits()
{
	if ( m_pLeft )
		m_pLeft->SetCollectHits();

	if ( m_pRight )
		m_pRight->SetCollectHits();
}


NodeEstimate_t ExtTwofer_c::Estimate ( int64_t iTotalDocs ) const
{
	NodeEstimate_t tLeft = { 0.0f, 0, 0 };
	if ( m_pLeft )
		tLeft = m_pLeft->Estimate(iTotalDocs);

	NodeEstimate_t tRight = { 0.0f, 0, 0 };
	if ( m_pRight )
		tRight = m_pRight->Estimate(iTotalDocs);

	tLeft += tRight;
	return tLeft;
}


void ExtTwofer_c::SetRowidBoundaries ( const RowIdBoundaries_t & tBoundaries )
{
	if ( m_pLeft ) m_pLeft->SetRowidBoundaries(tBoundaries);
	if ( m_pRight ) m_pRight->SetRowidBoundaries(tBoundaries);
}

//////////////////////////////////////////////////////////////////////////
ExtAnd_c::ExtAnd_c ( ExtNode_i * pLeft, ExtNode_i * pRight )
	: ExtTwofer_c ( pLeft, pRight )
{
	m_bEmpty = ( !m_pLeft || !m_pLeft->GetDocsCount() ) || ( !m_pRight || !m_pRight->GetDocsCount() );
	if ( m_pLeft && m_pLeft->GetDocsCount() && ( !m_pRight || !m_pRight->GetDocsCount() ) )
		std::swap ( m_pLeft, m_pRight );
}


const ExtDoc_t * ExtAnd_c::GetDocsChunk()
{
	const ExtDoc_t * pDocL = m_pDocL;
	const ExtDoc_t * pDocR = m_pDocR;

	int iDoc = 0;
	while ( iDoc<MAX_BLOCK_DOCS-1 )
	{
		if ( !WarmupDocs ( pDocL, pDocR, m_pLeft.get() ) )
			break;

		if ( !WarmupDocs ( pDocR, pDocL, m_pRight.get() ) )
			break;

		assert ( pDocL && pDocR );
		
		if ( pDocL->m_tRowID==pDocR->m_tRowID )
		{
			// emit it
			ExtDoc_t & tDoc = m_dDocs[iDoc++];
			tDoc.m_tRowID = pDocL->m_tRowID;
			tDoc.m_uDocFields = pDocL->m_uDocFields | pDocR->m_uDocFields; // not necessary
			tDoc.m_fTFIDF = pDocL->m_fTFIDF + pDocR->m_fTFIDF;

			// skip it
			pDocL++;
			pDocR++;
		}
		else if ( pDocL->m_tRowID<pDocR->m_tRowID )
			pDocL++;
		else
			pDocR++;
	}

	m_pDocL = pDocL;
	m_pDocR = pDocR;

	return ReturnDocsChunk ( iDoc, "and" );
}


static inline bool IsHitLess ( const ExtHit_t * pHit1, const ExtHit_t * pHit2 )
{
	assert ( pHit1 && pHit2 );
	return ( pHit1->m_uHitpos<pHit2->m_uHitpos ) || ( pHit1->m_uHitpos==pHit2->m_uHitpos && pHit1->m_uQuerypos<=pHit2->m_uQuerypos );
}


struct CmpAndHitReverse_fn
{
	inline bool IsLess ( const ExtHit_t & a, const ExtHit_t & b ) const
	{
		return ( a.m_tRowID<b.m_tRowID || ( a.m_tRowID==b.m_tRowID && a.m_uHitpos<b.m_uHitpos ) || ( a.m_tRowID==b.m_tRowID && a.m_uHitpos==b.m_uHitpos && a.m_uQuerypos>b.m_uQuerypos ) );
	}
};


void ExtAnd_c::CollectHits ( const ExtDoc_t * pDocs )
{
	if ( !pDocs )
		return;

	const ExtHit_t * pCurL = m_pLeft->GetHits(pDocs);
	const ExtHit_t * pCurR = m_pRight->GetHits(pDocs);
	const WORD uNodePosL = m_uNodePosL;
	const WORD uNodePosR = m_uNodePosR;

	RowID_t tMatchedRowID = INVALID_ROWID;

	while ( HasHits(pCurL) && HasHits(pCurR) )
	{
		bool bLeft = false;

		if ( pCurL->m_tRowID < pCurR->m_tRowID )
		{
			if ( pCurL->m_tRowID==tMatchedRowID )
				m_dHits.Add ( *pCurL++ );
			else
			{
				pCurL++;
				continue;
			}

			bLeft = true;
		}
		else if ( pCurL->m_tRowID > pCurR->m_tRowID )
		{
			if ( pCurR->m_tRowID==tMatchedRowID )
				m_dHits.Add ( *pCurR++ );
			else
			{
				pCurR++;
				continue;
			}
		}
		else
		{
			tMatchedRowID = pCurL->m_tRowID;

			if ( IsHitLess ( pCurL, pCurR ) )
			{
				m_dHits.Add ( *pCurL++ );
				bLeft = true;
			}
			else
				m_dHits.Add ( *pCurR++ );
		}

		if ( bLeft )
		{
			if ( uNodePosL!=0 )
				m_dHits.Last().m_uNodepos = uNodePosL;
		}
		else
		{
			if ( uNodePosR!=0 )
				m_dHits.Last().m_uNodepos = uNodePosR;
		}
	}

	while ( HasHits(pCurL) && pCurL->m_tRowID==tMatchedRowID )
	{
		m_dHits.Add ( *pCurL++ );
		if ( uNodePosL!=0 )
			m_dHits.Last().m_uNodepos = uNodePosL;
	}

	while ( HasHits(pCurR) && pCurR->m_tRowID==tMatchedRowID )
	{
		m_dHits.Add ( *pCurR++ );
		if ( uNodePosR!=0 )
			m_dHits.Last().m_uNodepos = uNodePosR;
	}

	if ( m_bQPosReverse )
		m_dHits.Sort ( CmpAndHitReverse_fn() );
}


static NodeEstimate_t EstimateAnd ( const ExtNode_i & tLeft, const ExtNode_i & tRight, int64_t iTotalDocs )
{
	auto tLeftEstimate = tLeft.Estimate(iTotalDocs);
	auto tRightEstimate = tRight.Estimate(iTotalDocs);

	if ( !tLeftEstimate.m_iDocs || !tRightEstimate.m_iDocs || iTotalDocs<=0 )
		return { 0.0f, 0, tLeftEstimate.m_iTerms+tRightEstimate.m_iTerms };

	float fIntersection = float(tLeftEstimate.m_iDocs)/iTotalDocs*float(tRightEstimate.m_iDocs)/iTotalDocs;
	int64_t iDocs = int64_t(fIntersection*iTotalDocs);
	iDocs = Min ( iDocs, Min ( tLeftEstimate.m_iDocs, tRightEstimate.m_iDocs ) );

	float fCost = CalcFTIntersectCost ( tLeftEstimate, tRightEstimate, iTotalDocs, MAX_BLOCK_DOCS, MAX_BLOCK_DOCS );
	return { fCost, iDocs, tLeftEstimate.m_iTerms+tRightEstimate.m_iTerms };
}


NodeEstimate_t ExtAnd_c::Estimate ( int64_t iTotalDocs ) const
{
	assert ( m_pLeft && m_pRight );
	return EstimateAnd ( *m_pLeft, *m_pRight, iTotalDocs );
}


NodeEstimate_t ExtMixedAnd_c::Estimate ( int64_t iTotalDocs ) const
{
	return EstimateAnd ( *m_dChildren[0], *m_dChildren[1], iTotalDocs );
}


void ExtAnd_c::DebugDump ( int iLevel )
{
	DebugDumpT ( "ExtAnd", iLevel );
}

//////////////////////////////////////////////////////////////////////////

template <bool USE_BM25,bool TEST_FIELDS>
void ExtMultiAnd_T<USE_BM25,TEST_FIELDS>::NodeInfo_t::UpdateWideFieldFlag ( const ISphQwordSetup & tSetup )
{
	m_bHasWideFields = false;
	if ( tSetup.m_bHasWideFields )
		for ( int i=1; i<FieldMask_t::SIZE && !m_bHasWideFields; i++ )
			if ( m_dQueriedFields[i] )
				m_bHasWideFields = true;
}


template <bool USE_BM25,bool TEST_FIELDS>
ExtMultiAnd_T<USE_BM25,TEST_FIELDS>::HitWithQpos_t::HitWithQpos_t ( int iNode, Hitpos_t uHit, WORD uQueryPos )
	: m_iNode ( iNode )
	, m_uHit ( uHit )
	, m_uQueryPos ( uQueryPos )
{}


template <bool USE_BM25,bool TEST_FIELDS>
ExtMultiAnd_T<USE_BM25,TEST_FIELDS>::ExtMultiAnd_T ( const VecTraits_T<MultiAndTerm_t> & dTerms, const ISphQwordSetup & tSetup, bool bPositional, const VecTraits_T<MultiAndTerm_t> & dExcluded )
	: ExtNode_c { tSetup.m_iMaxTimer }
	, m_dWordIds ( dTerms.GetLength()+(dExcluded.GetLength() ? dExcluded.GetLength()+1 : 0) )
	, m_tQueue ( dTerms.GetLength() )
{
	m_dNodes.Resize ( dTerms.GetLength() );
	ARRAY_FOREACH ( i, m_dNodes )
	{
		NodeInfo_t & tNode = m_dNodes[i];
		const XQNode_t & tXQNode = *dTerms[i].m_pNode;

		tNode.m_pQword = dTerms[i].m_pQword;
		assert ( tNode.m_pQword );
		tNode.m_iAtomPos = tNode.m_pQword->m_iAtomPos;
		m_iAtomPos = i ? Min ( m_iAtomPos, tNode.m_iAtomPos ) : tNode.m_iAtomPos; // the node starts at its first word, as other nodes do
		tNode.m_uNodepos = WORD(i+(bPositional?1:0));
		tNode.m_bNotWeighted = tXQNode.m_bNotWeighted;
		tNode.m_dQueriedFields = tXQNode.m_dSpec.m_dFieldMask;
		tNode.UpdateWideFieldFlag(tSetup);
		if constexpr ( TEST_FIELDS )
			m_uPhraseFields &= tNode.m_dQueriedFields.GetMask32();
	}

	m_dExcluded.Resize(dExcluded.GetLength());
	ARRAY_FOREACH ( i, m_dExcluded )
	{
		auto & tTerm = m_dExcluded[i];
		tTerm.m_pQword = dExcluded[i].m_pQword;
		tTerm.m_iAtomPos = tTerm.m_pQword->m_iAtomPos;
		tTerm.m_dQueriedFields = dExcluded[i].m_pNode->m_dSpec.m_dFieldMask;
		tTerm.m_bNotWeighted = dExcluded[i].m_pNode->m_bNotWeighted;
		tTerm.UpdateWideFieldFlag(tSetup);
	}

	m_dNodes.Sort ( SelectivitySorter_t() );
	m_iNodesSet = m_dNodes.GetLength();
	m_iTotalDocs = tSetup.m_pIndex ? tSetup.m_pIndex->GetStats().m_iTotalDocuments : 0;

	m_pExecution = &tSetup.m_tExecution;
	m_pStats = tSetup.m_pStats;
	if ( bPositional )
		SetQPosReverse();
}


template <bool USE_BM25,bool TEST_FIELDS>
ExtMultiAnd_T<USE_BM25,TEST_FIELDS>::~ExtMultiAnd_T()
{
	m_pProducer.reset();
	for ( auto & i : m_dNodes )
		SafeDelete ( i.m_pQword );

	for ( auto & i : m_dExcluded )
		SafeDelete ( i.m_pQword );
}


template <bool USE_BM25,bool TEST_FIELDS>
std::unique_ptr<PostingProducer_i> ExtMultiAnd_T<USE_BM25,TEST_FIELDS>::CreateProducer ( PostingCandidateFilter_c * pFilter )
{
	if ( m_iNodesSet!=m_dNodes.GetLength() )
		return nullptr;

	AndProducerSetup_t tSetup;
	for ( const auto & tNode : m_dNodes )
		tSetup.m_dTerms.push_back ( { tNode.m_pQword, tNode.m_dQueriedFields, tNode.m_bHasWideFields } );

	for ( const auto & tNode : m_dExcluded )
		tSetup.m_dExcluded.push_back ( { tNode.m_pQword, tNode.m_dQueriedFields, tNode.m_bHasWideFields } );

	tSetup.m_tMin = m_tBoundaries.m_tMinRowID;
	tSetup.m_uEnd = m_tBoundaries.m_tMaxRowID==INVALID_ROWID ? INVALID_ROWID : m_tBoundaries.m_tMaxRowID+1;
	tSetup.m_iCapacity = MAX_BLOCK_DOCS-1;
	tSetup.m_tPayloads = { USE_BM25, m_bCollectHits };
	tSetup.m_pFilter = pFilter;
	tSetup.m_tContext = { *m_pExecution, m_pStats };

	auto pProducer = CreateAndProducer(tSetup);
	if ( pProducer && m_tProducerHint )
		pProducer->HintRowID(m_tProducerHint);

	return pProducer;
}


template <bool USE_BM25,bool TEST_FIELDS>
bool ExtMultiAnd_T<USE_BM25,TEST_FIELDS>::SetCandidateFilter ( PostingCandidateFilter_c * pFilter )
{
	if ( !pFilter )
	{
		m_pProducer.reset();
		return true;
	}

	auto pProducer = CreateProducer(pFilter);
	if ( !pProducer )
		return false;

	m_pProducer = std::move(pProducer);
	return true;
}


template <bool USE_BM25,bool TEST_FIELDS>
void ExtMultiAnd_T<USE_BM25,TEST_FIELDS>::SetCollectHits()
{
	m_bCollectHits = true;
	if ( m_pProducer )
		m_pProducer->SetPayloadRequirements ( { USE_BM25, true } );
}


template <bool USE_BM25,bool TEST_FIELDS>
bool ExtMultiAnd_T<USE_BM25,TEST_FIELDS>::CheckContinue ( const PostingWindowContext_c * pContext )
{
	// A standalone phrase cursor may have its own continuation policy.
	if ( pContext && pContext->GetExecution()!=m_pExecution && !pContext->CheckContinue() )
		m_pExecution->Stop();

	return m_pExecution->CheckContinue();
}


template <bool USE_BM25,bool TEST_FIELDS>
bool ExtMultiAnd_T<USE_BM25,TEST_FIELDS>::GatherDocs ( PostingCandidateBatch_t tRows, int iStart )
{
	int iStored = m_dStoredHits.GetLength();
	if ( m_bCollectHits )
	{
		m_dStoredHits.Resize(iStored+tRows.m_iCount);
		for ( int i=0; i<tRows.m_iCount; ++i )
		{
			auto & tHit = m_dStoredHits[iStored+i];
			tHit.m_tRowID = tRows.GetRowID(i);
			tHit.m_dHitlistOffsets.Reset(m_dNodes.GetLength());
		}
	}

	for ( int i=0; i<tRows.m_iCount; ++i )
	{
		auto & tDoc = m_dDocs[iStart+i];
		tDoc.m_tRowID = tRows.GetRowID(i);
		tDoc.m_uDocFields = 0;
		tDoc.m_fTFIDF = 0.0f;
	}

	ARRAY_FOREACH ( iTerm, m_dNodes )
	{
		const QwordDoc_t * pPayloads = m_pProducer->ReadPayloads(iTerm);
		if ( !pPayloads )
		{
			m_pExecution->Stop();
			return false;
		}

		const auto & tNode = m_dNodes[iTerm];
		for ( int i=0; i<tRows.m_iCount; ++i )
		{
			auto & tDoc = m_dDocs[iStart+i];
			tDoc.m_uDocFields |= pPayloads[i].m_uFields & tNode.m_dQueriedFields.GetMask32();
			if constexpr ( USE_BM25 )
				tDoc.m_fTFIDF += float(pPayloads[i].m_uMatchHits) / float(pPayloads[i].m_uMatchHits+SPH_BM25_K1) * tNode.m_fIDF;

			if ( m_bCollectHits )
				m_dStoredHits[iStored+i].m_dHitlistOffsets[iTerm] = pPayloads[i].m_iHitlistPos;
		}
	}

	return true;
}


template <bool USE_BM25,bool TEST_FIELDS>
const ExtDoc_t * ExtMultiAnd_T<USE_BM25,TEST_FIELDS>::GetDocsChunk()
{
	if ( !CheckContinue() )
		return nullptr;

	if ( !m_pProducer )
		m_pProducer = CreateProducer(nullptr);

	if ( !m_pProducer )
		return nullptr;

	int iDocs = 0;
	while ( iDocs<MAX_BLOCK_DOCS-1 )
	{
		auto tRows = m_pProducer->NextCandidates(MAX_BLOCK_DOCS-1-iDocs);
		if ( !tRows.m_iCount )
			break;

		if ( !GatherDocs ( tRows, iDocs ) )
			return nullptr;

		iDocs += tRows.m_iCount;
	}

	return ReturnDocsChunk ( iDocs, "multiand" );
}


static inline bool IsHitLess ( Hitpos_t uHitposL, WORD uQueryPosL, Hitpos_t uHitposR, WORD uQueryPosR )
{
	return uHitposL<uHitposR || ( uHitposL==uHitposR && uQueryPosL<=uQueryPosR );
}


struct HitWithQpos_t
{
	int			m_iNode;
	Hitpos_t	m_uHit;
	WORD		m_uQueryPos;

	HitWithQpos_t ( int iNode, Hitpos_t uHit, WORD uQueryPos )
		: m_iNode ( iNode )
		, m_uHit ( uHit )
		, m_uQueryPos ( uQueryPos )
	{}

	
	bool operator < ( const HitWithQpos_t & rhs ) const
	{
		return IsHitLess ( rhs.m_uHit, rhs.m_uQueryPos, m_uHit, m_uQueryPos );
	}
};

template <bool USE_BM25,bool TEST_FIELDS>
void ExtMultiAnd_T<USE_BM25,TEST_FIELDS>::InitHitMerge ( HitInfo_t & tHitInfo, int iNode, const StoredMultiHit_t & tStoredHit )
{
	const NodeInfo_t & tNode = m_dNodes[iNode];

	tHitInfo.m_iNode = iNode;
	tHitInfo.m_pQword = tNode.m_pQword;
	assert ( tHitInfo.m_pQword );
	tHitInfo.m_uNodePos = tNode.m_uNodepos;
	tHitInfo.m_uQueryPos = (WORD)tNode.m_iAtomPos;
	tHitInfo.m_pQword->SeekHitlist ( tStoredHit.m_dHitlistOffsets[iNode] );
	tHitInfo.m_uHitpos = tHitInfo.m_pQword->GetNextHit();
}


template <bool USE_BM25,bool TEST_FIELDS>
void ExtMultiAnd_T<USE_BM25,TEST_FIELDS>::AddHit ( RowID_t tRowID, HitInfo_t & tHit )
{
	if constexpr(TEST_FIELDS)
	{
		if ( m_dNodes[tHit.m_iNode].m_dQueriedFields.Test ( HITMAN::GetField ( tHit.m_uHitpos ) ) )
			m_dHits.Add ( ExtHit_t { tRowID, tHit.m_uHitpos, tHit.m_uQueryPos, tHit.m_uNodePos, 1, 1, 1, 0 } );
	}
	else
		m_dHits.Add ( ExtHit_t { tRowID, tHit.m_uHitpos, tHit.m_uQueryPos, tHit.m_uNodePos, 1, 1, 1, 0 } );

	tHit.m_uHitpos = tHit.m_pQword->GetNextHit();
}


template <bool USE_BM25,bool TEST_FIELDS>
void ExtMultiAnd_T<USE_BM25,TEST_FIELDS>::DoHitMerge ( RowID_t tRowID, HitInfo_t & tLeft, HitInfo_t & tRight )
{
	while ( tLeft.m_uHitpos!=EMPTY_HIT && tRight.m_uHitpos!=EMPTY_HIT )
	{		
		if ( IsHitLess ( tLeft, tRight ) )
			AddHit ( tRowID, tLeft );
		else
			AddHit ( tRowID, tRight );
	}
}


template <bool USE_BM25,bool TEST_FIELDS>
void ExtMultiAnd_T<USE_BM25,TEST_FIELDS>::DoHitMerge ( RowID_t tRowID, HitInfo_t & tHit1, HitInfo_t & tHit2, HitInfo_t & tHit3 )
{
	while ( tHit1.m_uHitpos!=EMPTY_HIT && tHit2.m_uHitpos!=EMPTY_HIT && tHit3.m_uHitpos!=EMPTY_HIT )
	{
		if ( IsHitLess ( tHit1, tHit2 ) && IsHitLess ( tHit1, tHit3 ) )
			AddHit ( tRowID, tHit1 );
		else if ( IsHitLess ( tHit2, tHit1 ) && IsHitLess ( tHit2, tHit3 ) )
			AddHit ( tRowID, tHit2 );
		else
			AddHit ( tRowID, tHit3 );
	}

	if ( tHit1.m_uHitpos==EMPTY_HIT )
		DoHitMerge ( tRowID, tHit2, tHit3 );
	else if ( tHit2.m_uHitpos==EMPTY_HIT )
		DoHitMerge ( tRowID, tHit1, tHit3 );
	else
		DoHitMerge ( tRowID, tHit1, tHit2 );
}


template <bool USE_BM25,bool TEST_FIELDS>
void ExtMultiAnd_T<USE_BM25,TEST_FIELDS>::CopyHits ( RowID_t tRowID, HitInfo_t & tHitInfo, int iNode )
{
	while ( tHitInfo.m_uHitpos!=EMPTY_HIT )
	{
		if constexpr (TEST_FIELDS)
		{
			if ( m_dNodes[iNode].m_dQueriedFields.Test ( HITMAN::GetField ( tHitInfo.m_uHitpos ) ) )
				m_dHits.Add ( ExtHit_t { tRowID, tHitInfo.m_uHitpos, tHitInfo.m_uQueryPos, tHitInfo.m_uNodePos, 1, 1, 1, 0 } );
		}
		else
			m_dHits.Add ( ExtHit_t { tRowID, tHitInfo.m_uHitpos, tHitInfo.m_uQueryPos, tHitInfo.m_uNodePos, 1, 1, 1, 0 } );

		tHitInfo.m_uHitpos = tHitInfo.m_pQword->GetNextHit();
	}
}


template <bool USE_BM25,bool TEST_FIELDS>
void ExtMultiAnd_T<USE_BM25,TEST_FIELDS>::CopySingleHits ( const StoredMultiHit_t & tStoredHit )
{
	HitInfo_t tHit;
	InitHitMerge ( tHit, 0, tStoredHit );
	CopyHits ( tStoredHit.m_tRowID, tHit, 0 );
}


template <bool USE_BM25,bool TEST_FIELDS>
void ExtMultiAnd_T<USE_BM25,TEST_FIELDS>::MergeHits2 ( const StoredMultiHit_t & tStoredHit )
{
	const int NUM_STREAMS = 2;
	HitInfo_t dHits[NUM_STREAMS];
	RowID_t tRowID = tStoredHit.m_tRowID;

	for ( int i = 0; i < NUM_STREAMS; i++ )
		InitHitMerge ( dHits[i], i, tStoredHit );

	DoHitMerge ( tRowID, dHits[0], dHits[1] );

	for ( int i = 0; i < NUM_STREAMS; i++ )
		CopyHits ( tRowID, dHits[i], i );
}


template <bool USE_BM25,bool TEST_FIELDS>
void ExtMultiAnd_T<USE_BM25,TEST_FIELDS>::MergeHits3 ( const StoredMultiHit_t & tStoredHit )
{
	const int NUM_STREAMS = 3;
	HitInfo_t dHits[NUM_STREAMS];
	RowID_t tRowID = tStoredHit.m_tRowID;

	for ( int i = 0; i < NUM_STREAMS; i++ )
		InitHitMerge ( dHits[i], i, tStoredHit );

	DoHitMerge ( tRowID, dHits[0], dHits[1], dHits[2] );

	for ( int i = 0; i < NUM_STREAMS; i++ )
		CopyHits ( tRowID, dHits[i], i );
}


template <bool USE_BM25,bool TEST_FIELDS>
void ExtMultiAnd_T<USE_BM25,TEST_FIELDS>::MergeHits4 ( const StoredMultiHit_t & tStoredHit )
{
	auto GetKey = [] ( const HitInfo_t & tHit )
	{
		return tHit.m_uHitpos ? (uint64_t(tHit.m_uHitpos)<<16) | tHit.m_uQueryPos : UINT64_MAX;
	};

	HitInfo_t dHits[4];
	uint64_t dKeys[4];
	for ( int i=0; i<4; ++i )
	{
		InitHitMerge ( dHits[i], i, tStoredHit );
		dKeys[i] = GetKey(dHits[i]);
	}

	while ( true )
	{
		int iLeft = dKeys[0]<=dKeys[1] ? 0 : 1;
		int iRight = dKeys[2]<=dKeys[3] ? 2 : 3;
		int iNext = dKeys[iLeft]<=dKeys[iRight] ? iLeft : iRight;
		if ( dKeys[iNext]==UINT64_MAX )
			return;

		AddHit ( tStoredHit.m_tRowID, dHits[iNext] );
		dKeys[iNext] = GetKey(dHits[iNext]);
	}
}


template <bool USE_BM25,bool TEST_FIELDS>
void ExtMultiAnd_T<USE_BM25,TEST_FIELDS>::PushNextHit ( int iNode )
{
	NodeInfo_t & tNode = m_dNodes[iNode];
	while ( !tNode.m_bHitsOver )
	{
		Hitpos_t uHit = tNode.m_pQword->GetNextHit();
		if ( uHit==EMPTY_HIT )
			tNode.m_bHitsOver = true;
		else if ( tNode.m_dQueriedFields.Test ( HITMAN::GetField(uHit) ) )
		{
			m_tQueue.Push ( HitWithQpos_t ( iNode, uHit, (WORD)tNode.m_iAtomPos ) );
			break;
		}
	}
}


template <bool USE_BM25,bool TEST_FIELDS>
void ExtMultiAnd_T<USE_BM25,TEST_FIELDS>::MergeHitsN ( const StoredMultiHit_t & tStoredHit )
{
	// setup hitlist reader
	ARRAY_FOREACH ( i, m_dNodes )
	{
		m_dNodes[i].m_pQword->SeekHitlist ( tStoredHit.m_dHitlistOffsets[i] );
		m_dNodes[i].m_bHitsOver = false;
	}

	// merge hitlists from all nodes for a given rowid
	assert ( !m_tQueue.GetLength() );
	ARRAY_FOREACH ( i, m_dNodes )
		PushNextHit(i);

	while ( m_tQueue.GetLength() )
	{
		const HitWithQpos_t & tHitWithQpos = m_tQueue.Root();
		int iNode = tHitWithQpos.m_iNode;
		NodeInfo_t & tNode = m_dNodes[iNode];
		ExtHit_t & tHit = m_dHits.Add();
		tHit.m_tRowID = tStoredHit.m_tRowID;
		tHit.m_uHitpos = tHitWithQpos.m_uHit;
		tHit.m_uQuerypos = tHitWithQpos.m_uQueryPos; // assume less that 64K words per query
		tHit.m_uWeight = tHit.m_uMatchlen = tHit.m_uSpanlen = 1;
		tHit.m_uNodepos = tNode.m_uNodepos;

		m_tQueue.Pop();

		PushNextHit(iNode);
	}
}

// one hitlist prefetch request per term for the matched documents, before CollectHits walks them one by one;
// hit counts are not stored here, so each document gets one page. pStoredHit is the first stored hit of the chunk
template <bool USE_BM25,bool TEST_FIELDS>
void ExtMultiAnd_T<USE_BM25,TEST_FIELDS>::PrefetchMatchedHits ( const ExtDoc_t * pMatched, const StoredMultiHit_t * pStoredHit ) const
{
	ARRAY_FOREACH ( iNode, m_dNodes )
	{
		if ( !m_dNodes[iNode].m_pQword->WantHitPrefetch() )
			continue;

		SphOffset_t dOffsets[MAX_BLOCK_DOCS];
		int iToPrefetch = 0;
		const StoredMultiHit_t * pScan = pStoredHit;
		for ( const ExtDoc_t * pDoc = pMatched; HasDocs(pDoc) && iToPrefetch<MAX_BLOCK_DOCS; pDoc++ )
		{
			while ( pScan->m_tRowID < pDoc->m_tRowID )
				pScan++;

			if ( pScan->m_tRowID!=pDoc->m_tRowID )
				continue;

			dOffsets[iToPrefetch++] = pScan->m_dHitlistOffsets[iNode];
		}

		m_dNodes[iNode].m_pQword->PrefetchHits ( dOffsets, nullptr, iToPrefetch );
	}
}


// The merge already orders documents, hit positions and increasing query
// positions. Positional matchers only need the equal-position runs reversed.
static void ReverseHitQueryPositions ( VecTraits_T<ExtHit_t> dHits )
{
	for ( int i=0; i<dHits.GetLength(); )
	{
		int iStart = i++;
		while ( i<dHits.GetLength() && dHits[i].m_tRowID==dHits[iStart].m_tRowID && dHits[i].m_uHitpos==dHits[iStart].m_uHitpos )
			i++;

		if ( i-iStart>1 )
			std::reverse ( dHits.Begin()+iStart, dHits.Begin()+i );
	}
}


template <bool USE_BM25,bool TEST_FIELDS>
void ExtMultiAnd_T<USE_BM25,TEST_FIELDS>::CollectHits ( const ExtDoc_t * pMatched )
{
	if ( !pMatched )
		return;

	m_dStoredHits.Add().m_tRowID = INVALID_ROWID;
	StoredMultiHit_t * pStoredHit = m_dStoredHits.Begin();

	PrefetchMatchedHits ( pMatched, pStoredHit );

	for ( ; HasDocs(pMatched); pMatched++ )
	{
		while ( pStoredHit->m_tRowID < pMatched->m_tRowID )
			pStoredHit++;

		if ( pStoredHit->m_tRowID!=pMatched->m_tRowID )
			continue;

		switch ( m_dNodes.GetLength() )
		{
		case 1:		CopySingleHits ( *pStoredHit );	break;
		case 2:		MergeHits2 ( *pStoredHit );	break;
		case 3:		MergeHits3 ( *pStoredHit );	break;
		case 4:
			if ( m_bQPosReverse )
			{
				MergeHits4 ( *pStoredHit );
				break;
			}
			[[fallthrough]];
		default:	MergeHitsN ( *pStoredHit );	break;
		}
	}

	int nHits = m_dHits.GetLength();
	if ( m_pStats )
		m_pStats->m_iFetchedHits += nHits;

	// look at ExtTerm_T for more info on this code
	int nProcessed = int ( pStoredHit-m_dStoredHits.Begin() );
	m_dStoredHits.Pop();	// end marker
	m_dStoredHits.Remove ( 0, nProcessed );

	if ( m_bQPosReverse )
		ReverseHitQueryPositions(m_dHits);
}


template <bool USE_BM25,bool TEST_FIELDS>
void ExtMultiAnd_T<USE_BM25,TEST_FIELDS>::ResetNode ( const ISphQwordSetup & tSetup )
{
	m_pProducer.reset();
	m_tProducerHint = 0;
	m_pExecution = &tSetup.m_tExecution;
	m_iNodesSet = 0;
	m_iTotalDocs = tSetup.m_pIndex ? tSetup.m_pIndex->GetStats().m_iTotalDocuments : 0;
	SetMaxTimeout ( tSetup.m_iMaxTimer );
	for ( auto & i : m_dNodes )
	{
		i.m_bHitsOver = false;
		i.UpdateWideFieldFlag(tSetup);
		i.m_pQword->Reset ();
		// need to track active nodes for every segment
		// however AND requires all nodes that is why can use fast reject
		if ( tSetup.QwordSetup ( i.m_pQword ) )
			m_iNodesSet++;
	}
	
	for ( auto & tNode : m_dExcluded )
	{
		tNode.UpdateWideFieldFlag(tSetup);
		tNode.m_pQword->Reset();
		tSetup.QwordSetup(tNode.m_pQword);
	}

	m_dStoredHits.Resize(0);
}


template <bool USE_BM25,bool TEST_FIELDS>
int ExtMultiAnd_T<USE_BM25,TEST_FIELDS>::GetQword ( NodeInfo_t & tNode, ExtQwordsHash_t & hQwords )
{
	tNode.m_fIDF = 0.0f;

	ExtQword_t * pQword = hQwords ( tNode.m_pQword->QwordKey() );
	if ( !tNode.m_bNotWeighted && pQword && !pQword->m_bExcluded )
		pQword->m_iQueryPos = Min ( pQword->m_iQueryPos, tNode.m_pQword->m_iAtomPos );

	if ( tNode.m_bNotWeighted || pQword )
		return tNode.m_pQword->m_bExcluded ? -1 : tNode.m_pQword->m_iAtomPos;

	tNode.m_fIDF = -1.0f;
	ExtQword_t tInfo;
	tInfo.m_sWord = tNode.m_pQword->m_sWord;
	tInfo.m_sDictWord = tNode.m_pQword->m_sDictWord;
	tInfo.m_iDocs = tNode.m_pQword->m_iDocs;
	tInfo.m_iHits = tNode.m_pQword->m_iHits;
	tInfo.m_iQueryPos = tNode.m_pQword->m_iAtomPos;
	tInfo.m_fIDF = -1.0f; // suppress gcc 4.2.3 warning
	tInfo.m_fBoost = tNode.m_pQword->m_fBoost;
	tInfo.m_bExpanded = tNode.m_pQword->m_bExpanded;
	tInfo.m_bExcluded = tNode.m_pQword->m_bExcluded;
	hQwords.Add ( tInfo, tNode.m_pQword->QwordKey() );
	return tNode.m_pQword->m_bExcluded ? -1 : tNode.m_pQword->m_iAtomPos;
}


template <bool USE_BM25,bool TEST_FIELDS>
int ExtMultiAnd_T<USE_BM25,TEST_FIELDS>::GetQwords ( ExtQwordsHash_t & hQwords )
{
	int iMax = -1;
	for ( auto & i : m_dNodes )
	{
		int iRes = GetQword ( i, hQwords );
		iMax = Max ( iRes, iMax );
	}

	for ( auto & tNode : m_dExcluded )
		GetQword ( tNode, hQwords );

	return iMax;
}


template <bool USE_BM25,bool TEST_FIELDS>
void ExtMultiAnd_T<USE_BM25,TEST_FIELDS>::SetQwordsIDF ( const ExtQwordsHash_t & hQwords )
{
	for ( auto & i : m_dNodes )
		if ( i.m_fIDF<0.0f )
		{
			assert ( hQwords ( i.m_pQword->QwordKey() ) );
			i.m_fIDF = hQwords ( i.m_pQword->QwordKey() )->m_fIDF;
		}
}


template <bool USE_BM25,bool TEST_FIELDS>
void ExtMultiAnd_T<USE_BM25,TEST_FIELDS>::GetTerms ( const ExtQwordsHash_t & hQwords, CSphVector<TermPos_t> & dTermDupes ) const
{
	for ( const auto & i : m_dNodes )
		if ( i.m_bNotWeighted || !i.m_pQword->m_bExcluded )
		{
			ExtQword_t & tQword = hQwords[i.m_pQword->QwordKey()];

			TermPos_t & tPos = dTermDupes.Add();
			tPos.m_uAtomPos = (WORD)i.m_pQword->m_iAtomPos;
			tPos.m_uQueryPos = (WORD)tQword.m_iQueryPos;
		}
}


template <bool USE_BM25,bool TEST_FIELDS>
uint64_t ExtMultiAnd_T<USE_BM25,TEST_FIELDS>::GetWordID() const
{
	ARRAY_FOREACH ( i, m_dNodes )
	{
		NodeInfo_t & tNode = m_dNodes[i];
		if ( tNode.m_pQword->m_uWordID ) 
			m_dWordIds[i] = tNode.m_pQword->m_uWordID;
		else
			m_dWordIds[i] = sphFNV64 ( tNode.m_pQword->m_sDictWord.cstr() );
	}

	if ( m_dExcluded.GetLength() )
	{
		int iOffset = m_dNodes.GetLength();
		m_dWordIds[iOffset++] = 0; // separate positive and excluded operands
		for ( const auto & tNode : m_dExcluded )
			m_dWordIds[iOffset++] = tNode.m_pQword->m_uWordID ? tNode.m_pQword->m_uWordID : sphFNV64(tNode.m_pQword->m_sDictWord.cstr());
	}

	return sphFNV64 ( m_dWordIds.Begin(), (int) m_dWordIds.GetLengthBytes() );
}


template <bool USE_BM25,bool TEST_FIELDS>
int ExtMultiAnd_T<USE_BM25,TEST_FIELDS>::GetDocsCount() const
{
	if ( !m_dNodes.GetLength() || !m_dNodes[0].m_pQword->m_iDocs )
		return 0;

	return ExtNode_c::GetDocsCount();
}


template <bool USE_BM25,bool TEST_FIELDS>
void ExtMultiAnd_T<USE_BM25,TEST_FIELDS>::HintRowID ( RowID_t tRowID )
{
	m_tProducerHint = Max ( m_tProducerHint, tRowID );
	if ( m_pProducer )
		m_pProducer->HintRowID(tRowID);
}


template <bool USE_BM25,bool TEST_FIELDS>
void ExtMultiAnd_T<USE_BM25,TEST_FIELDS>::DebugDump ( int iLevel )
{
	DebugIndent ( iLevel );
	printf ( "%s\n", m_dExcluded.GetLength() ? "ExtMultiAndNot" : "ExtMultiAnd" );

	DebugIndent ( iLevel+1 );
	for ( const auto & i : m_dNodes )
	{
		printf ( "%s at: %d ", i.m_pQword->m_sWord.cstr(), i.m_pQword->m_iAtomPos );

		if ( i.m_dQueriedFields.TestAll(true) )
			printf ( "(all)\n" );
		else
		{
			bool bFirst = true;
			printf ( "in: " );
			for ( int iField=0; iField<SPH_MAX_FIELDS; iField++ )
			{
				if ( i.m_dQueriedFields.Test ( iField ) )
				{
					if ( !bFirst )
						printf ( ", " );
					printf ( "%d", iField );
					bFirst = false;
				}
			}
			printf ( "\n" );
		}
	}	

	for ( const auto & tNode : m_dExcluded )
	{
		DebugIndent(iLevel+1);
		printf ( "!%s at: %d fields: %08x\n", tNode.m_pQword->m_sWord.cstr(), tNode.m_pQword->m_iAtomPos, tNode.m_dQueriedFields.GetMask32() );
	}
}


static float CalcQwordReadCost ( ISphQword * pQword )
{
	assert(pQword);
	return float(pQword->m_iDocs)*COST_SCALE*55.0f;
}


template <bool USE_BM25,bool TEST_FIELDS>
NodeEstimate_t ExtMultiAnd_T<USE_BM25,TEST_FIELDS>::Estimate ( int64_t iTotalDocs ) const
{
	float fRatio = 1.0f;
	float fCostLeft = 0.0f;
	ARRAY_FOREACH ( i, m_dNodes )
	{
		const auto & tNode = m_dNodes[i];
		assert(tNode.m_pQword);

		if (!i)
			fCostLeft = CalcQwordReadCost ( tNode.m_pQword );
		else
		{
			float fCostRight = CalcQwordReadCost ( tNode.m_pQword );
			NodeEstimate_t tEst1 = { fCostLeft, int64_t(fRatio*iTotalDocs), i };
			NodeEstimate_t tEst2 = { fCostRight, tNode.m_pQword->m_iDocs, 1 };
			fCostLeft = CalcFTIntersectCost ( tEst1, tEst2, iTotalDocs, MAX_BLOCK_DOCS, MAX_BLOCK_DOCS );
		}

		fRatio *= float(tNode.m_pQword->m_iDocs) / iTotalDocs;
	}

	for ( const auto & tNode : m_dExcluded )
		fCostLeft += CalcQwordReadCost(tNode.m_pQword);

	return { fCostLeft, int64_t(fRatio*iTotalDocs), m_dNodes.GetLength()+m_dExcluded.GetLength() };
}

//////////////////////////////////////////////////////////////////////////

bool ExtAndZonespanned_c::IsSameZonespan ( const ExtHit_t * pHit1, const ExtHit_t * pHit2 ) const
{
	for ( auto iZone : m_dZones )
	{
		int iSpan1, iSpan2;
		if ( m_pZoneChecker->IsInZone ( iZone, pHit1, &iSpan1 )==SPH_ZONE_FOUND && m_pZoneChecker->IsInZone ( iZone, pHit2, &iSpan2 )==SPH_ZONE_FOUND )
		{
			assert ( iSpan1>=0 && iSpan2>=0 );
			if ( iSpan1==iSpan2 )
				return true;
		}
	}
	return false;
}

void ExtAndZonespanned_c::CollectHits ( const ExtDoc_t * pDocs )
{
	if ( !pDocs )
		return;

	const ExtHit_t * pCurL = m_pLeft->GetHits(pDocs);
	const ExtHit_t * pCurR = m_pRight->GetHits(pDocs);
	const WORD uNodePosL = m_uNodePosL;
	const WORD uNodePosR = m_uNodePosR;

	while ( HasHits(pCurL) && HasHits(pCurR) )
	{
		if ( pCurL->m_tRowID < pCurR->m_tRowID )
			pCurL++;
		else if ( pCurL->m_tRowID > pCurR->m_tRowID )
			pCurR++;
		else
		{
			if ( IsHitLess ( pCurL, pCurR ) )
			{
				if ( IsSameZonespan ( pCurL, pCurR ) )
				{
					m_dHits.Add ( *pCurL );
					if ( uNodePosL!=0 )
						m_dHits.Last().m_uNodepos = uNodePosL;
				}

				pCurL++;
			}
			else
			{
				if ( IsSameZonespan ( pCurL, pCurR ) )
				{
					m_dHits.Add ( *pCurR );
					if ( uNodePosR!=0 )
						m_dHits.Last().m_uNodepos = uNodePosR;	
				}

				pCurR++;
			}
		}
	}

	if ( m_bQPosReverse )
		m_dHits.Sort ( CmpAndHitReverse_fn() );
}


void ExtAndZonespanned_c::DebugDump ( int iLevel )
{
	DebugDumpT ( "ExtAndZonespan", iLevel );
}

//////////////////////////////////////////////////////////////////////////

ExtOr_c::ExtOr_c ( ExtNode_i * pLeft, ExtNode_i * pRight )
	: ExtTwofer_c ( pLeft, pRight )
{}


void ExtOr_c::SetFlatTerms ( const std::vector<ExtNode_i *> & dTerms )
{
	assert ( dTerms.size()>=2 );
	m_dTerms.clear();
	for ( auto * pTerm : dTerms )
		m_dTerms.push_back ( { pTerm } );
}


CountWindowIterator_i * ExtOr_c::GetCountWindows()
{
	return m_pMatcher.get();
}


void ExtOr_c::HintRowID ( RowID_t tRow )
{
	if ( m_pMatcher )
		m_pMatcher->HintRowID(tRow);
	else
		ExtTwofer_c::HintRowID(tRow);
}


void ExtOr_c::SetRowidBoundaries ( const RowIdBoundaries_t & tBounds )
{
	if ( m_pMatcher )
		m_pMatcher->SetRowidBoundaries(tBounds);
	else
		ExtTwofer_c::SetRowidBoundaries(tBounds);
}


void ExtOr_c::SetCollectHits()
{
	assert ( !m_pMatcher );

	// Disable flat merging so intermediate OR nodes maintain the document cursors needed for hit collection.
	m_dTerms.clear();
	ExtTwofer_c::SetCollectHits();
}


void ExtOr_c::ResetNode ( const ISphQwordSetup & tSetup )
{
	ExtTwofer_c::ResetNode(tSetup);
	if ( m_pMatcher )
	{
		SetMaxTimeout(tSetup.m_iMaxTimer);
		m_pMatcher->Reset(tSetup);
		return;
	}

	m_pRightFilter.reset();
	for ( auto & tTerm : m_dTerms )
	{
		tTerm.m_pDoc = nullptr;
		tTerm.m_bEOF = false;
	}

	m_bStopped = false;
}


bool ExtOr_c::SetCandidateFilter ( PostingCandidateFilter_c * pFilter )
{
	if ( m_pMatcher )
		return false;

	if ( !pFilter )
	{
		m_pLeft->SetCandidateFilter(nullptr);
		m_pRight->SetCandidateFilter(nullptr);
		m_pRightFilter.reset();
		return true;
	}

	auto pRightFilter = pFilter->CloneCursor();
	if ( !pRightFilter || !m_pLeft->SetCandidateFilter(pFilter) )
		return false;

	if ( !m_pRight->SetCandidateFilter(pRightFilter.get()) )
	{
		m_pLeft->SetCandidateFilter(nullptr);
		return false;
	}

	m_pRightFilter = std::move(pRightFilter);
	return true;
}


bool ExtOr_c::RefillTerm ( Term_t & tTerm )
{
	if ( !tTerm.m_bEOF && (!tTerm.m_pDoc || tTerm.m_pDoc->m_tRowID==INVALID_ROWID) )
	{
		tTerm.m_pDoc = tTerm.m_pNode->GetDocsChunk();
		tTerm.m_bEOF = !tTerm.m_pDoc;
		m_bStopped |= tTerm.m_bEOF && tTerm.m_pNode->TimeExceeded();
	}

	return !m_bStopped;
}


template<int TERMS>
int ExtOr_c::MergeFlatDocs()
{
	if ( m_bStopped )
		return 0;

	for ( auto & tTerm : m_dTerms )
		if ( !RefillTerm(tTerm) )
			return 0;

	int iDocs = 0;
	const int iTerms = TERMS ? TERMS : int(m_dTerms.size());
	while ( iDocs<MAX_BLOCK_DOCS-1 )
	{
		int iFirst = -1;
		RowID_t tFirst = INVALID_ROWID;
		RowID_t tSecond = INVALID_ROWID;
		for ( int i=0; i<iTerms; ++i )
		{
			auto & tTerm = m_dTerms[i];
			if ( tTerm.m_bEOF )
				continue;

			RowID_t tRow = tTerm.m_pDoc->m_tRowID;
			if ( tRow<tFirst )
			{
				tSecond = tFirst;
				tFirst = tRow;
				iFirst = i;
			} else
				tSecond = Min ( tSecond, tRow );
		}

		if ( iFirst<0 )
			break;

		auto & tLead = m_dTerms[iFirst];
		if ( tFirst<tSecond )
		{
			// A sole contributor can copy a run without another multiway comparison.
			do
				m_dDocs[iDocs++] = *tLead.m_pDoc++;
			while ( iDocs<MAX_BLOCK_DOCS-1 && tLead.m_pDoc->m_tRowID<tSecond );

			if ( !RefillTerm(tLead) )
				return iDocs;
		} else
		{
			ExtDoc_t tDoc = *tLead.m_pDoc++;
			for ( int i=iFirst+1; i<iTerms; ++i )
			{
				auto & tTerm = m_dTerms[i];
				if ( tTerm.m_bEOF || tTerm.m_pDoc->m_tRowID!=tFirst )
					continue;

				tDoc.m_uDocFields |= tTerm.m_pDoc->m_uDocFields;
				tDoc.m_fTFIDF += tTerm.m_pDoc++->m_fTFIDF;
				if ( !RefillTerm(tTerm) )
					return iDocs;
			}

			m_dDocs[iDocs++] = tDoc;
			if ( !RefillTerm(tLead) )
				return iDocs;
		}
	}

	return iDocs;
}


int ExtOr_c::MergeFlatDocs()
{
	switch ( m_dTerms.size() )
	{
	case 4:		return MergeFlatDocs<4>();
	case 8:		return MergeFlatDocs<8>();
	default:	return MergeFlatDocs<0>();
	}
}


const ExtDoc_t * ExtOr_c::GetDocsChunk()
{
	if ( m_pMatcher )
		return ReturnDocsChunk ( m_pMatcher->ReadDocs(m_dDocs), "or" );

	// The flat path merges term chunks directly, skipping intermediate OR nodes.
	if ( !m_dTerms.empty() )
		return ReturnDocsChunk ( MergeFlatDocs(), "or" );

	int iDoc = 0;

	const ExtDoc_t * pDocL = m_pDocL;
	const ExtDoc_t * pDocR = m_pDocR;

	// Refill each child when its chunk ends. Reserve the last output slot for the row ID sentinel.
	while ( iDoc<MAX_BLOCK_DOCS-1 )
	{
		if ( !HasDocs(pDocL) )
		{
			pDocL = m_pLeft->GetDocsChunk();
			if ( !pDocL && TimeExceeded() )
				break;
		}

		if ( !HasDocs(pDocR) )
		{
			pDocR = m_pRight->GetDocsChunk();
			if ( !pDocR && TimeExceeded() )
				break;
		}

		if ( !pDocL || !pDocR )
		{
			if ( !pDocL && !pDocR )
				break;

			// Only one child has rows left, so its remaining rows are already in output order.
			const ExtDoc_t * & pTail = pDocL ? pDocL : pDocR;
			do
				m_dDocs[iDoc++] = *pTail++;
			while ( iDoc<MAX_BLOCK_DOCS-1 && HasDocs(pTail) );

			continue;
		}

		// Copy consecutive rows from the leading child while they precede the other child's next row.
		// The INVALID_ROWID sentinel at the end of each input chunk stops either run.
		do
		{
			if ( pDocL->m_tRowID<pDocR->m_tRowID )
			{
				do
					m_dDocs[iDoc++] = *pDocL++;
				while ( iDoc<MAX_BLOCK_DOCS-1 && pDocL->m_tRowID<pDocR->m_tRowID );
			} else if ( pDocR->m_tRowID<pDocL->m_tRowID )
			{
				do
					m_dDocs[iDoc++] = *pDocR++;
				while ( iDoc<MAX_BLOCK_DOCS-1 && pDocR->m_tRowID<pDocL->m_tRowID );
			} else
			{
				// Both children matched this row. Emit it once with their combined fields and score.
				ExtDoc_t & tDoc = m_dDocs[iDoc++];
				tDoc = *pDocL++;
				tDoc.m_uDocFields |= pDocR->m_uDocFields;
				tDoc.m_fTFIDF += pDocR++->m_fTFIDF;
			}
		} while ( iDoc<MAX_BLOCK_DOCS-1 && HasDocs(pDocL) && HasDocs(pDocR) );
	}

	// The output can fill midway through an input chunk. Resume at the first unconsumed row on each side.
	m_pDocL = pDocL;
	m_pDocR = pDocR;

	return ReturnDocsChunk ( iDoc, "or" );
}


void ExtOr_c::CollectHits ( const ExtDoc_t * pDocs )
{
	if ( !pDocs )
		return;

	const ExtHit_t * pCurL = m_pLeft->GetHits(pDocs);
	const ExtHit_t * pCurR = m_pRight->GetHits(pDocs);

	// merge, while possible
	while ( HasHits(pCurL) && HasHits(pCurR) )
	{
		if ( pCurL->m_tRowID < pCurR->m_tRowID )
			m_dHits.Add ( *pCurL++ );
		else if ( pCurL->m_tRowID > pCurR->m_tRowID )
			m_dHits.Add ( *pCurR++ );
		else
		{
			if ( IsHitLess ( pCurL, pCurR ) )
				m_dHits.Add ( *pCurL++ );
			else
				m_dHits.Add ( *pCurR++ );
		}
	}

	while ( HasHits(pCurL) )
		m_dHits.Add ( *pCurL++ );

	while ( HasHits(pCurR) )
		m_dHits.Add ( *pCurR++ );
}


void ExtOr_c::DebugDump ( int iLevel )
{
	DebugDumpT ( "ExtOr", iLevel );
}


static NodeEstimate_t EstimateOr ( const ExtNode_i & tLeft, const ExtNode_i & tRight, int64_t iTotalDocs )
{
	auto tLeftEstimate = tLeft.Estimate(iTotalDocs);
	auto tRightEstimate = tRight.Estimate(iTotalDocs);

	float fIntersection = float(tLeftEstimate.m_iDocs)/iTotalDocs*float(tRightEstimate.m_iDocs)/iTotalDocs;
	int64_t iIntersectionDocs = int64_t(fIntersection*iTotalDocs);

	int64_t iResDocs = tLeftEstimate.m_iDocs+tRightEstimate.m_iDocs>=iIntersectionDocs ? tLeftEstimate.m_iDocs+tRightEstimate.m_iDocs-iIntersectionDocs : iIntersectionDocs;

	float fMergeCost = float(tLeftEstimate.m_iDocs + tRightEstimate.m_iDocs)*COST_SCALE*10.0f;
	return { tLeftEstimate.m_fCost + tRightEstimate.m_fCost + fMergeCost, iResDocs, tLeftEstimate.m_iTerms + tRightEstimate.m_iTerms };
}


NodeEstimate_t ExtOr_c::Estimate ( int64_t iTotalDocs ) const
{
	assert ( m_pLeft && m_pRight );
	return EstimateOr ( *m_pLeft, *m_pRight, iTotalDocs );
}


//////////////////////////////////////////////////////////////////////////

ExtMaybe_c::ExtMaybe_c ( ExtNode_i * pLeft, ExtNode_i * pRight )
	: ExtOr_c ( pLeft, pRight )
{}

// returns documents from left subtree only
//
// each call returns only one document and rewinds docs in rhs to look for the
// same docID as in lhs
//
// we do this to return hits from rhs too which we need to affect match rank
const ExtDoc_t * ExtMaybe_c::GetDocsChunk()
{
	const ExtDoc_t * pDocL = m_pDocL;
	const ExtDoc_t * pDocR = m_pDocR;

	int iDoc = 0;
	bool bRightEmpty = false;
	while ( iDoc<MAX_BLOCK_DOCS-1 )
	{
		if ( !WarmupDocs ( pDocL, m_pLeft.get() ) )
			break;

		if ( !bRightEmpty )
		{
			if ( !WarmupDocs ( pDocR, m_pRight.get() ) )
			{
				if ( TimeExceeded() )
					break;

				bRightEmpty = true;
			}
		}

		if ( !bRightEmpty )
		{
			if ( pDocL->m_tRowID==pDocR->m_tRowID )
			{
				m_dDocs[iDoc] = *pDocL;
				m_dDocs[iDoc].m_uDocFields = pDocL->m_uDocFields | pDocR->m_uDocFields;
				m_dDocs[iDoc].m_fTFIDF = pDocL->m_fTFIDF + pDocR->m_fTFIDF;
				iDoc++;
				pDocL++;
				pDocR++;
			}
			else if ( pDocL->m_tRowID<pDocR->m_tRowID )
				m_dDocs[iDoc++] = *pDocL++;
			else
				pDocR++;
		}
		else
			m_dDocs[iDoc++] = *pDocL++;
	}

	m_pDocL = pDocL;
	m_pDocR = pDocR;

	return ReturnDocsChunk ( iDoc, "maybe" );
}


void ExtMaybe_c::DebugDump ( int iLevel )
{
	DebugDumpT ( "ExtMaybe", iLevel );
}

//////////////////////////////////////////////////////////////////////////

ExtAndNot_c::ExtAndNot_c ( ExtNode_i * pFirst, ExtNode_i * pSecond )
	: ExtTwofer_c ( pFirst, pSecond )
{}

const ExtDoc_t * ExtAndNot_c::GetDocsChunk()
{
	// if reject-list is over, simply pass through to accept-list
	if ( m_bPassthrough )
		return m_pLeft->GetDocsChunk();

	const ExtDoc_t * pDocL = m_pDocL;
	const ExtDoc_t * pDocR = m_pDocR;

	int iDoc = 0;
	while ( iDoc<MAX_BLOCK_DOCS-1 )
	{
		if ( !WarmupDocs ( pDocL, m_pLeft.get() ) )
			break;

		if ( !WarmupDocs ( pDocR, m_pRight.get() ) && TimeExceeded() )
			break;

		// if there's nothing to filter against, simply copy leftovers
		if ( !HasDocs(pDocR) )
		{
			while ( HasDocs(pDocL) && iDoc<MAX_BLOCK_DOCS-1 )
				m_dDocs[iDoc++] = *pDocL++;

			m_bPassthrough = !HasDocs(pDocL);
			break;
		}

		// perform filtering
		assert ( pDocL );
		assert ( pDocR );
		while (true)
		{
			assert ( iDoc<MAX_BLOCK_DOCS-1 );
			assert ( HasDocs(pDocL) && HasDocs(pDocR) );

			// copy accepted until min rejected id
			while ( pDocL->m_tRowID < pDocR->m_tRowID && iDoc<MAX_BLOCK_DOCS-1 )
				m_dDocs[iDoc++] = *pDocL++;

			if ( !HasDocs(pDocL) || iDoc==MAX_BLOCK_DOCS-1 )
				break;

			// skip rejected until min accepted id
			while ( pDocR->m_tRowID < pDocL->m_tRowID )
				pDocR++;

			if ( !HasDocs(pDocR) )
				break;

			// skip both while ids match
			while ( pDocL->m_tRowID==pDocR->m_tRowID && HasDocs(pDocL) )
			{
				pDocL++;
				pDocR++;
			}

			if ( !HasDocs(pDocL) || !HasDocs(pDocR) )
				break;
		}
	}

	m_pDocL = pDocL;
	m_pDocR = pDocR;

	return ReturnDocsChunk ( iDoc, "andnot" );
}


void ExtAndNot_c::CollectHits ( const ExtDoc_t * pDocs )
{
	if ( !pDocs )
		return;

	const ExtHit_t * pHit = m_pLeft->GetHits(pDocs);
	while ( HasHits(pHit) )
		m_dHits.Add ( *pHit++ );
}

void ExtAndNot_c::ResetNode ( const ISphQwordSetup & tSetup )
{
	m_bPassthrough = false;
	ExtTwofer_c::ResetNode ( tSetup );
}

void ExtAndNot_c::SetCollectHits()
{
	m_pLeft->SetCollectHits();
	// m_pRight always ignores hits
}

void ExtAndNot_c::DebugDump ( int iLevel )
{
	DebugDumpT ( "ExtAndNot", iLevel );
}

//////////////////////////////////////////////////////////////////////////

ExtNWay_c::ExtNWay_c ( int iAtomPos, const ISphQwordSetup & tSetup )
	: ExtNode_c { tSetup.m_iMaxTimer }
{
	m_iAtomPos = iAtomPos;
}


ExtNWay_c::~ExtNWay_c ()
{
	SafeDelete ( m_pNode );
}

void ExtNWay_c::ResetNode ( const ISphQwordSetup & tSetup )
{
	BufferedNode_c::Reset();
	SetMaxTimeout ( tSetup.m_iMaxTimer );

	m_pNode->Reset ( tSetup );
	m_pDocs = nullptr;
	m_pHits = nullptr;
}

int ExtNWay_c::GetQwords ( ExtQwordsHash_t & hQwords )
{
	assert ( m_pNode );
	return m_pNode->GetQwords ( hQwords );
}

void ExtNWay_c::SetQwordsIDF ( const ExtQwordsHash_t & hQwords )
{
	assert ( m_pNode );
	m_pNode->SetQwordsIDF ( hQwords );
}

void ExtNWay_c::GetTerms ( const ExtQwordsHash_t & hQwords, CSphVector<TermPos_t> & dTermDupes ) const
{
	assert ( m_pNode );
	m_pNode->GetTerms ( hQwords, dTermDupes );
}


void ExtNWay_c::HintRowID ( RowID_t tRowID )
{
	m_pNode->HintRowID ( tRowID );
}


uint64_t ExtNWay_c::GetWordID() const
{
	assert ( m_pNode );
	return m_pNode->GetWordID();
}


inline void ExtNWay_c::ConstructNode ( const CSphVector<ExtNode_i *> & dNodes, const CSphVector<WORD> & dPositions, const ISphQwordSetup & tSetup )
{
	assert ( m_pNode==NULL );
	WORD uLPos = dPositions[0];
	ExtNode_i * pCur = dNodes[uLPos++]; // ++ for zero-based to 1-based
	ExtAnd_c * pCurEx = NULL;
	DWORD uLeaves = dNodes.GetLength();
	WORD uRPos;
	for ( DWORD i=1; i<uLeaves; i++ )
	{
		uRPos = dPositions[i];
		pCur = pCurEx = new ExtAnd_c ( pCur, dNodes[uRPos++] ); // ++ for zero-based to 1-based
		pCurEx->SetNodePos ( uLPos, uRPos );
		uLPos = 0;
	}
	if ( pCurEx )
		pCurEx->SetQPosReverse();

	pCur->SetCollectHits();
	m_pNode = pCur;
}


//////////////////////////////////////////////////////////////////////////

static CSphVector<int> GetAtomPositions ( const CSphVector<ExtNode_i *> & dNodes )
{
	CSphVector<int> dAtomPos;
	for ( const ExtNode_i * pNode : dNodes )
		dAtomPos.Add ( pNode->GetAtomPos() );

	return dAtomPos;
}


template < class FSM >
ExtNWay_T<FSM>::ExtNWay_T ( const CSphVector<ExtNode_i *> & dNodes, const XQNode_t & tNode, const ISphQwordSetup & tSetup )
	: ExtNWay_c ( dNodes[0]->GetAtomPos(), tSetup )
	, FSM ( GetAtomPositions(dNodes), tNode, tSetup )
{
	CSphVector<WORD> dPositions ( dNodes.GetLength() );
	ARRAY_FOREACH ( i, dPositions )
		dPositions[i] = (WORD) i;
	dPositions.Sort ( ExtNodeTFExt_fn ( dNodes ) );
	ConstructNode ( dNodes, dPositions, tSetup );
}


template <class FSM>
ExtNWay_T<FSM>::ExtNWay_T ( ExtNode_i * pAnd, const VecTraits_T<int> & dAtomPos, const XQNode_t & tNode, const ISphQwordSetup & tSetup )
	: ExtNWay_c ( dAtomPos[0], tSetup )
	, FSM ( dAtomPos, tNode, tSetup )
{
	m_pNode = pAnd;
	m_pNode->SetCollectHits();
}


template <class FSM>
PositionalMatcher_t ExtNWay_T<FSM>::SelectPositionalMatcher() const
{
	if constexpr ( std::is_same_v<FSM,FSMphrase_c> || std::is_same_v<FSM,FSMproximity_c> )
		if ( !FSM::m_bCollectHits )
			return m_pNode->GetPositionalMatcher ( std::is_same_v<FSM,FSMproximity_c> );

	return {};
}


template <class FSM>
MatchCapabilities_t ExtNWay_T<FSM>::GetMatchCapabilities ( const PostingWindowContext_c & ) const
{
	const auto tMatcher = SelectPositionalMatcher();
	return { tMatcher.m_fnFillOr!=nullptr, tMatcher.m_fnProbe!=nullptr, false };
}


template <class FSM>
std::unique_ptr<MatchWindow_c> ExtNWay_T<FSM>::CreateMembershipCursor ( const PostingWindowContext_c & tContext )
{
	const auto tMatcher = SelectPositionalMatcher();
	if ( tMatcher.m_fnProbe || tMatcher.m_fnFillOr )
		return CreatePhraseWindow ( *this, tContext, *m_pNode, tMatcher );

	return CreateDocsToWindowAdapter ( *this, tContext );
}


template < class FSM >
void ExtNWay_T<FSM>::SetCollectHits()
{
	if constexpr ( std::is_same_v<FSM,FSMphrase_c> || std::is_same_v<FSM,FSMproximity_c> )
		FSM::m_bCollectHits = true;
}


template < class FSM >
const ExtDoc_t * ExtNWay_T<FSM>::GetDocsChunk()
{
	if constexpr ( std::is_same_v<FSM,FSMphrase_c> || std::is_same_v<FSM,FSMproximity_c> )
	{
		if ( auto fnNext = SelectPositionalMatcher().m_fnNext )
		{
			int iMaxGap = 0;
			if constexpr ( std::is_same_v<FSM,FSMproximity_c> )
			{
				// Leave proximity windows large enough to cross a packed field boundary to the FSM.
				const int64_t iGap = int64_t(FSM::m_iMaxDistance) + FSM::m_uQLen - 1;
				if ( iGap>=HITMAN::GetPos(UINT32_MAX) )
					return GetDocsChunkImpl<false>();

				iMaxGap = int(iGap);
			}

			return ReturnDocsChunk ( fnNext ( m_pNode, m_dDocs, iMaxGap ), FSM::GetName() );
		}

		if ( !FSM::m_bCollectHits )
			return GetDocsChunkImpl<false>();
	}

	return GetDocsChunkImpl<true>();
}


template < class FSM >
template<bool COLLECT_HITS>
const ExtDoc_t * ExtNWay_T<FSM>::GetDocsChunkImpl()
{
	if ( !WarmupDocs ( m_pDocs, m_pHits, m_pNode ) )
		return nullptr;

	const ExtDoc_t * pDoc = m_pDocs;
	const ExtHit_t * pHit = m_pHits;

	FSM::ResetFSM();

	int iDoc = 0;
	while ( iDoc<MAX_BLOCK_DOCS-1 )
	{
		assert ( pHit->m_tRowID==pDoc->m_tRowID );

		FSM::ResetFSM();

		// iterate all hits for this doc
		while ( pHit->m_tRowID==pDoc->m_tRowID )
		{
			// emit document, if its new and acceptable
			if ( FSM::HitFSM ( pHit, m_dMyHits ) && ( !iDoc || pHit->m_tRowID!=m_dDocs[iDoc-1].m_tRowID ) )
			{
				m_dDocs[iDoc].m_tRowID = pHit->m_tRowID;
				m_dDocs[iDoc].m_uDocFields = 1<< ( HITMAN::GetField ( pHit->m_uHitpos ) ); // not necessary
				m_dDocs[iDoc].m_fTFIDF = pDoc->m_fTFIDF;
				iDoc++;

				if constexpr ( !COLLECT_HITS )
				{
					// Document-only consumers need one positional match per document.
					if constexpr ( std::is_same_v<FSM,FSMphrase_c> )
						m_dMyHits.Pop();
					do
						++pHit;
					while ( pHit->m_tRowID==pDoc->m_tRowID );

					break;
				}
			}

			pHit++;
		}

		pDoc++;

		if ( !WarmupDocs ( pDoc, pHit, m_pNode ) )
			break;
	}

	m_pDocs = pDoc;
	m_pHits = pHit;

	return ReturnDocsChunk ( iDoc, "nway" );
}


template < class FSM >
void ExtNWay_T<FSM>::CollectHits ( const ExtDoc_t * pDocs )
{
	CopyMatchingHits ( m_dHits, pDocs );
}


template < class FSM >
void ExtNWay_T<FSM>::DebugDump ( int iLevel )
{
	DebugIndent ( iLevel );
	printf ( "%s\n", FSM::GetName() );
	m_pNode->DebugDump ( iLevel+1 );
}


//////////////////////////////////////////////////////////////////////////

static DWORD GetQposMask ( const VecTraits_T<int> & dAtomPos )
{
	DWORD uQposMask = 0;
	for ( int iQpos : dAtomPos )
	{
		// no more than 32 query terms could be checked, all other skipped
		if ( iQpos<0x1f )
			uQposMask |= ( 1 << iQpos );
	}

	return uQposMask;
}


FSMphrase_c::FSMphrase_c ( const VecTraits_T<int> & dAtomPos, const XQNode_t & , const ISphQwordSetup & tSetup )
	: m_dAtomPos ( dAtomPos.GetLength() )
{
	ARRAY_FOREACH ( i, dAtomPos )
		m_dAtomPos[i] = dAtomPos[i];

	assert ( ( m_dAtomPos.Last()-m_dAtomPos[0]+1 )>0 );
	m_dQposDelta.Resize ( m_dAtomPos.Last()-m_dAtomPos[0]+1 );
	ARRAY_FOREACH ( i, m_dQposDelta )
		m_dQposDelta[i] = -INT_MAX;
	for ( int i=1; i<(int)m_dAtomPos.GetLength(); i++ )
		m_dQposDelta [ dAtomPos[i-1] - dAtomPos[0] ] = dAtomPos[i] - dAtomPos[i-1];

	if ( tSetup.m_bSetQposMask )
		m_uQposMask = GetQposMask ( dAtomPos );
}


inline bool FSMphrase_c::HitFSM ( const ExtHit_t * pHit, CSphVector<ExtHit_t> & dHits )
{
	DWORD uHitposWithField = HITMAN::GetPosWithField ( pHit->m_uHitpos );

	// adding start state for start hit
	if ( pHit->m_uQuerypos==m_dAtomPos[0] )
	{
		State_t & tState = m_dStates.Add();
		tState.m_iTagQword = 0;
		tState.m_uExpHitposWithField = uHitposWithField + m_dQposDelta[0];
	}

	// updating states
	for ( int i=m_dStates.GetLength()-1; i>=0; i-- )
	{
		if ( m_dStates[i].m_uExpHitposWithField<uHitposWithField )
		{
			m_dStates.RemoveFast(i); // failed to match
			continue;
		}

		// get next state
		if ( m_dStates[i].m_uExpHitposWithField==uHitposWithField && m_dAtomPos [ m_dStates[i].m_iTagQword+1 ]==pHit->m_uQuerypos )
		{
			m_dStates[i].m_iTagQword++; // check for next elm in query
			m_dStates[i].m_uExpHitposWithField = uHitposWithField + m_dQposDelta [ pHit->m_uQuerypos - m_dAtomPos[0] ];
		}

		// checking if state successfully matched
		if ( m_dStates[i].m_iTagQword==m_dAtomPos.GetLength()-1 )
		{
			DWORD uSpanlen = m_dAtomPos.Last() - m_dAtomPos[0];

			ExtHit_t & tTarget = dHits.Add();
			tTarget.m_tRowID = pHit->m_tRowID;
			tTarget.m_uHitpos = uHitposWithField - uSpanlen;
			tTarget.m_uQuerypos = (WORD) m_dAtomPos[0];
			tTarget.m_uMatchlen = tTarget.m_uSpanlen = (WORD)( uSpanlen + 1 );
			tTarget.m_uWeight = m_dAtomPos.GetLength();
			tTarget.m_uQposMask = m_uQposMask;
			ResetFSM ();
			return true;
		}
	}

	return false;
}


inline void FSMphrase_c::ResetFSM()
{
	m_dStates.Resize(0);
}


template <bool USE_BM25,bool TEST_FIELDS>
PositionalMatcher_t ExtMultiAnd_T<USE_BM25,TEST_FIELDS>::GetPositionalMatcher ( bool bProximity ) const
{
	if ( !m_bQPosReverse || m_dNodes.GetLength()<2 || m_dNodes.GetLength()>MAX_LAZY_PHRASE_TERMS )
		return {};

	if ( bProximity && m_dNodes.GetLength()!=2 )
		return {};

	int iMinTermDocFreq = INT_MAX;
	for ( const auto & tNode : m_dNodes )
	{
		if ( tNode.m_bHasWideFields )
			return {};

		iMinTermDocFreq = Min ( iMinTermDocFreq, tNode.m_pQword->m_iDocs );
	}

	if ( bProximity )
		return { MatchPositionalBatch<true>, nullptr };

	PositionalMatcher_t tMatcher { MatchPositionalBatch<false>, nullptr };
	if ( !USE_BM25 && !m_pProducer && !WasStopped() && m_bCollectHits && m_dExcluded.IsEmpty() )
	{
		tMatcher.m_fnProbe = ProbePhraseRow;

		// A sparse phrase can serve several windows from one verified document batch.
		if ( int64_t(iMinTermDocFreq)*MatchWindow_t::ROWS>=m_iTotalDocs*(MAX_BLOCK_DOCS-1) )
			tMatcher.m_fnFillOr = FillPhraseOr;
	}

	return tMatcher;
}


template <bool USE_BM25,bool TEST_FIELDS>
MatchWindowResult_t ExtMultiAnd_T<USE_BM25,TEST_FIELDS>::FillPhraseOr ( ExtNode_i * pNode, const MatchWindow_t & tWindow, DWORD * pBits, ExtDoc_t * pNext, const PostingWindowContext_c & tContext )
{
	auto * pAnd = static_cast<ExtMultiAnd_T *>(pNode);
	PhraseBitmapCollector_t tOutput { { pNext }, tWindow, pBits };
	pAnd->MatchPhraseCandidates ( tOutput, tContext );
	pNext[tOutput.m_iDocs].m_tRowID = INVALID_ROWID;
	return { pNext[0].m_tRowID, tOutput.m_iRows, pAnd->WasStopped() };
}


template <bool USE_BM25,bool TEST_FIELDS>
template<bool PROXIMITY>
int ExtMultiAnd_T<USE_BM25,TEST_FIELDS>::MatchPositionalBatch ( ExtNode_i * pNode, ExtDoc_t * pMatches, int iMaxGap )
{
	return static_cast<ExtMultiAnd_T *>(pNode)->template NextPositionalMatches<PROXIMITY> ( pMatches, iMaxGap );
}


template <bool USE_BM25,bool TEST_FIELDS>
std::optional<MatchProbeResult_t> ExtMultiAnd_T<USE_BM25,TEST_FIELDS>::ProbePhraseRow ( ExtNode_i * pNode, RowID_t tRow )
{
	return static_cast<ExtMultiAnd_T *>(pNode)->ProbePhrase(tRow);
}


template <bool USE_BM25,bool TEST_FIELDS>
template<bool PROXIMITY>
DWORD ExtMultiAnd_T<USE_BM25,TEST_FIELDS>::MatchInlinePair ( postings::HitRef_c tLeft, postings::HitRef_c tRight, int iMaxGap, int64_t & iHits ) const
{
	Hitpos_t uLeft = tLeft.GetFirstHit();
	Hitpos_t uRight = tRight.GetFirstHit();
	const int iField = HITMAN::GetField(uLeft);
	const int iRightField = HITMAN::GetField(uRight);
	if constexpr ( TEST_FIELDS )
	{
		if ( !m_dNodes[0].m_dQueriedFields.Test(iField) )
			return 0;

		if ( !m_dNodes[1].m_dQueriedFields.Test(iRightField) )
		{
			++iHits;
			return 0;
		}
	}

	iHits += 2;
	if ( iField!=iRightField )
		return 0;

	// Exact phrases align positions relative to their query offsets, even after term reordering.
	const int64_t iOffset = PROXIMITY ? 0 : int64_t(m_dNodes[0].m_iAtomPos)-m_dNodes[1].m_iAtomPos;
	while ( true )
	{
		const int64_t iDelta = int64_t(HITMAN::GetPos(uLeft))-HITMAN::GetPos(uRight)-iOffset;
		if ( iDelta>=-iMaxGap && iDelta<=iMaxGap )
			return 1U<<iField;

		if ( iDelta<0 )
		{
			if ( tLeft.IsSingle() )
				return 0;

			tLeft.PopHit();
			uLeft = tLeft.GetFirstHit();
		} else
		{
			if ( tRight.IsSingle() )
				return 0;

			tRight.PopHit();
			uRight = tRight.GetFirstHit();
		}

		++iHits;
	}
}


template <bool USE_BM25,bool TEST_FIELDS>
DWORD ExtMultiAnd_T<USE_BM25,TEST_FIELDS>::MatchAnchoredProximity ( int iAnchor, Hitpos_t uAnchor, postings::HitRef_c tOtherRef, int iMaxGap, DWORD & uReads, int64_t & iHits )
{
	const int iField = HITMAN::GetField(uAnchor);
	if constexpr ( TEST_FIELDS )
		if ( !m_dNodes[iAnchor].m_dQueriedFields.Test(iField) )
			return 0;

	++iHits;
	const auto & tOther = m_dNodes[1-iAnchor];
	if constexpr ( TEST_FIELDS )
		if ( !tOther.m_dQueriedFields.Test(iField) )
			return 0;

	// Only hits in the anchor's field and within the inclusive distance can match.
	const int iPos = HITMAN::GetPos(uAnchor);
	const Hitpos_t uMin = HITMAN::Create ( iField, std::max ( 0, iPos-iMaxGap ) );
	const Hitpos_t uMax = HITMAN::Create ( iField, std::min ( HITMAN::GetPos(UINT32_MAX), iPos+iMaxGap ) );

	postings::HitCursor_c tCursor ( *tOther.m_pQword, tOtherRef );
	const Hitpos_t uPos = tCursor.AdvanceTo ( uMin, uReads, iHits, [this]() { return CheckContinue(); } );
	return uPos!=EMPTY_HIT && uPos<=uMax ? 1U<<iField : 0;
}


template <bool USE_BM25,bool TEST_FIELDS>
std::optional<DWORD> ExtMultiAnd_T<USE_BM25,TEST_FIELDS>::MatchAnchoredPhrase ( const SphOffset_t * pRefs, DWORD & uReads, int64_t & iHits )
{
	int iAnchor = 0;
	while ( iAnchor<m_dNodes.GetLength() && !postings::HitRef_c(pRefs[iAnchor]).IsSingle() )
		++iAnchor;

	if ( iAnchor==m_dNodes.GetLength() )
		return {};

	const Hitpos_t uAnchor = postings::HitRef_c(pRefs[iAnchor]).GetFirstHit();
	const int iField = HITMAN::GetField(uAnchor);
	if constexpr ( TEST_FIELDS )
		if ( iField>=32 || !(m_uPhraseFields & (1U<<iField)) )
			return 0;

	++iHits;

	// Terms are ordered by document frequency. Their original query positions
	// determine the only possible alignment relative to the single hit.
	const int64_t iStart = int64_t(HITMAN::GetPos(uAnchor))-m_dNodes[iAnchor].m_iAtomPos;
	ARRAY_FOREACH ( i, m_dNodes )
	{
		if ( i==iAnchor )
			continue;

		const auto & tNode = m_dNodes[i];
		const int64_t iPos = iStart+tNode.m_iAtomPos;
		if ( iPos<=0 || iPos>HITMAN::GetPos(UINT32_MAX) )
			return 0;

		const Hitpos_t uTarget = HITMAN::Create ( iField, int(iPos) );
		const postings::HitRef_c tRef ( pRefs[i] );
		if ( tRef.IsSingle() )
		{
			++iHits;
			if ( HITMAN::GetPosWithField(tRef.GetFirstHit())!=uTarget )
				return 0;
		} else
		{
			postings::HitCursor_c tCursor ( *tNode.m_pQword, tRef );
			if ( tCursor.AdvanceTo ( uTarget, uReads, iHits, [this]() { return CheckContinue(); } )!=uTarget )
				return 0;
		}
	}

	return 1U<<iField;
}


template <bool USE_BM25,bool TEST_FIELDS>
template<bool PROXIMITY>
DWORD ExtMultiAnd_T<USE_BM25,TEST_FIELDS>::MatchHitlistPositions ( const SphOffset_t * pRefs, int iMaxGap, DWORD & uReads, int64_t & iHits )
{
	const int iTerms = m_dNodes.GetLength();
	for ( int i=0; i<iTerms; ++i )
		m_dNodes[i].m_pQword->SeekHitlist ( pRefs[i] );

	// Exact phrases align positions after subtracting query offsets. Two-term
	// proximity accepts either order within iMaxGap positions of the anchor.
	int64_t iStart = -int64_t(UINT32_MAX);
	int iAligned = 0;
	int iTerm = 0;
	while ( true )
	{
		const auto & tNode = m_dNodes[iTerm];
		Hitpos_t uHit = tNode.m_pQword->GetNextHit();
		if ( uHit==EMPTY_HIT || (!(++uReads & 4095) && !CheckContinue()) )
			return 0;

		int iField = HITMAN::GetField(uHit);
		if constexpr ( TEST_FIELDS )
			if ( !tNode.m_dQueriedFields.Test(iField) )
				continue;

		++iHits;
		// Keep fields disjoint even when the position minus the query offset is negative.
		int64_t iHitStart = (int64_t(iField)<<32) + HITMAN::GetPos(uHit) - (PROXIMITY ? 0 : tNode.m_iAtomPos);
		if ( iHitStart+(PROXIMITY ? iMaxGap : 0)<iStart )
			continue;

		if ( iHitStart>iStart+(PROXIMITY ? iMaxGap : 0) )
		{
			iStart = iHitStart;
			iAligned = 0;
		}

		if ( ++iAligned==iTerms )
			return 1U<<iField;

		if ( ++iTerm==iTerms )
			iTerm = 0;
	}
}


template <bool USE_BM25,bool TEST_FIELDS>
template<bool PROXIMITY>
DWORD ExtMultiAnd_T<USE_BM25,TEST_FIELDS>::MatchPairPositions ( SphOffset_t iLeft, SphOffset_t iRight, int iMaxGap, DWORD & uReads, int64_t & iHits )
{
	const postings::HitRef_c tLeft ( iLeft );
	const postings::HitRef_c tRight ( iRight );
	if ( tLeft.IsInline() && tRight.IsInline() )
		return MatchInlinePair<PROXIMITY> ( tLeft, tRight, iMaxGap, iHits );

	if constexpr ( PROXIMITY )
	{
		if ( tLeft.IsSingle() )
			return MatchAnchoredProximity ( 0, tLeft.GetFirstHit(), tRight, iMaxGap, uReads, iHits );

		if ( tRight.IsSingle() )
			return MatchAnchoredProximity ( 1, tRight.GetFirstHit(), tLeft, iMaxGap, uReads, iHits );
	}

	const SphOffset_t dPair[] = { iLeft, iRight };
	return MatchHitlistPositions<PROXIMITY> ( dPair, iMaxGap, uReads, iHits );
}


template <bool USE_BM25,bool TEST_FIELDS>
template<bool PROXIMITY>
DWORD ExtMultiAnd_T<USE_BM25,TEST_FIELDS>::MatchDocPositions ( const SphOffset_t * pRefs, bool bCheckInlineHits, int iMaxGap, DWORD & uReads, int64_t & iHits )
{
	if ( !bCheckInlineHits )
		return MatchHitlistPositions<PROXIMITY> ( pRefs, iMaxGap, uReads, iHits );

	if ( PROXIMITY || m_dNodes.GetLength()==2 )
		return MatchPairPositions<PROXIMITY> ( pRefs[0], pRefs[1], iMaxGap, uReads, iHits );

	if ( auto uFields = MatchAnchoredPhrase ( pRefs, uReads, iHits ) )
		return *uFields;

	return MatchHitlistPositions<PROXIMITY> ( pRefs, iMaxGap, uReads, iHits );
}


template <bool USE_BM25,bool TEST_FIELDS>
std::optional<MatchProbeResult_t> ExtMultiAnd_T<USE_BM25,TEST_FIELDS>::ProbePhrase ( RowID_t tRow )
{
	if ( !CheckContinue() )
		return MatchProbeResult_t { { INVALID_ROWID, 0, true }, false };

	if ( !m_pProducer )
		m_pProducer = CreateProducer(nullptr);

	if ( !m_pProducer || tRow==INVALID_ROWID )
		return MatchProbeResult_t {};

	const auto tNext = m_pProducer->ProbeCandidate(tRow);
	if ( !tNext )
		return std::nullopt;

	if ( *tNext!=tRow || WasStopped() )
		return MatchProbeResult_t { { *tNext, 0, WasStopped() }, false };

	// Gather references only after all terms pass at this row. The producer
	// can reuse the same payload buffer for successive terms.
	SphOffset_t dRefs[MAX_LAZY_PHRASE_TERMS];
	ARRAY_FOREACH ( i, m_dNodes )
	{
		const auto * pDoc = m_pProducer->ReadPayloads(i);
		if ( !pDoc )
		{
			m_pExecution->Stop();
			return MatchProbeResult_t { { INVALID_ROWID, 0, true }, false };
		}

		dRefs[i] = pDoc->m_iHitlistPos;
	}

	DWORD uReads = 0;
	int64_t iHits = 0;
	bool bMatch = MatchDocPositions<false> ( dRefs, m_pProducer->HasTaggedHitRefs(), 0, uReads, iHits )!=0;
	if ( m_pStats )
		m_pStats->m_iFetchedHits += iHits;

	return MatchProbeResult_t { { bMatch ? tRow : tRow+1, 0, WasStopped() }, bMatch && !WasStopped() };
}


template <bool USE_BM25,bool TEST_FIELDS>
template<bool PROXIMITY>
int ExtMultiAnd_T<USE_BM25,TEST_FIELDS>::NextPositionalMatches ( ExtDoc_t * pMatches, int iMaxGap )
{
	if constexpr ( !USE_BM25 )
		if ( m_dNodes.GetLength()==2 )
		{
			if ( !m_pProducer )
				m_pProducer = CreateProducer(nullptr);

			if ( m_pProducer && m_pProducer->HasTaggedHitRefs() )
			{
				PositionalDocCollector_t tOutput { pMatches };
				MatchPairs<PROXIMITY> ( tOutput, iMaxGap );
				return tOutput.m_iDocs;
			}
		}

	while ( const ExtDoc_t * pDocs = GetDocsChunk() )
	{
		int iDocs = MatchDocs<PROXIMITY> ( pDocs, pMatches, iMaxGap );
		if ( iDocs )
			return iDocs;
	}

	return 0;
}


template <bool USE_BM25,bool TEST_FIELDS>
void ExtMultiAnd_T<USE_BM25,TEST_FIELDS>::MatchPhraseCandidates ( PhraseBitmapCollector_t & tOutput, const PostingWindowContext_c & tContext )
{
	if ( !m_pProducer )
		m_pProducer = CreateProducer(nullptr);

	if ( !m_pProducer )
		return;

	const bool bTagged = m_pProducer->HasTaggedHitRefs();
	if ( bTagged && m_dNodes.GetLength()==2 )
		return MatchPairs<false> ( tOutput, 0, &tContext );

	SphOffset_t dRefs[MAX_BLOCK_DOCS-1][MAX_LAZY_PHRASE_TERMS];
	DWORD uReads = 0;
	int64_t iHits = 0;
	while ( tOutput.NeedsBatch() && CheckContinue(&tContext) )
	{
		const auto tRows = m_pProducer->NextCandidates(MAX_BLOCK_DOCS-1);
		if ( !tRows.m_iCount )
			break;

		// The next payload read can reuse the same storage. Keep only the references.
		ARRAY_FOREACH ( iTerm, m_dNodes )
		{
			const auto * pDocs = m_pProducer->ReadPayloads(iTerm);
			if ( !pDocs )
			{
				m_pExecution->Stop();
				break;
			}

			for ( int i=0; i<tRows.m_iCount; ++i )
				dRefs[i][iTerm] = pDocs[i].m_iHitlistPos;

			auto * pWord = m_dNodes[iTerm].m_pQword;
			if ( pWord->WantHitPrefetch() )
			{
				SphOffset_t dOffsets[MAX_BLOCK_DOCS-1];
				for ( int i=0; i<tRows.m_iCount; ++i )
					dOffsets[i] = pDocs[i].m_iHitlistPos;

				pWord->PrefetchHits ( dOffsets, nullptr, tRows.m_iCount );
			}
		}

		for ( int i=0; i<tRows.m_iCount && !m_pExecution->IsStopped(); ++i )
		{
			const DWORD uFields = MatchDocPositions<false> ( dRefs[i], bTagged, 0, uReads, iHits );
			if ( uFields )
				tOutput.Add ( tRows.GetRowID(i), uFields, 0.0f );
		}
	}

	if ( m_pStats )
		m_pStats->m_iFetchedHits += iHits;
}


template <bool USE_BM25,bool TEST_FIELDS>
template<bool PROXIMITY, typename OUTPUT>
void ExtMultiAnd_T<USE_BM25,TEST_FIELDS>::MatchPairs ( OUTPUT & tOutput, int iMaxGap, const PostingWindowContext_c * pContext )
{
	DWORD uReads = 0;
	int64_t iHits = 0;
	while ( tOutput.NeedsBatch() && CheckContinue(pContext) )
	{
		auto tRows = m_pProducer->NextCandidates(MAX_BLOCK_DOCS-1);
		if ( !tRows.m_iCount )
			break;

		// ReadPayloads reuses the same buffer for both terms. Save the left references
		// and verify each pair against the right term's payloads.
		const QwordDoc_t * pLeft = m_pProducer->ReadPayloads(0);
		if ( !pLeft )
		{
			m_pExecution->Stop();
			break;
		}

		SphOffset_t dLeftRefs[MAX_BLOCK_DOCS-1];
		for ( int i=0; i<tRows.m_iCount; ++i )
			dLeftRefs[i] = pLeft[i].m_iHitlistPos;

		auto * pLeftWord = m_dNodes[0].m_pQword;
		if ( pLeftWord->WantHitPrefetch() )
			pLeftWord->PrefetchHits ( dLeftRefs, nullptr, tRows.m_iCount );

		const QwordDoc_t * pRight = m_pProducer->ReadPayloads(1);
		if ( !pRight )
		{
			m_pExecution->Stop();
			break;
		}

		auto * pRightWord = m_dNodes[1].m_pQword;
		if ( pRightWord->WantHitPrefetch() )
		{
			SphOffset_t dRightRefs[MAX_BLOCK_DOCS-1];
			for ( int i=0; i<tRows.m_iCount; ++i )
				dRightRefs[i] = pRight[i].m_iHitlistPos;

			pRightWord->PrefetchHits ( dRightRefs, nullptr, tRows.m_iCount );
		}

		for ( int i=0; i<tRows.m_iCount && !m_pExecution->IsStopped(); ++i )
		{
			const DWORD uFields = MatchPairPositions<PROXIMITY> ( dLeftRefs[i], pRight[i].m_iHitlistPos, iMaxGap, uReads, iHits );
			if ( uFields )
				tOutput.Add ( tRows.GetRowID(i), uFields, 0.0f );
		}
	}

	if ( m_pStats )
		m_pStats->m_iFetchedHits += iHits;
}


template <bool USE_BM25,bool TEST_FIELDS>
template<bool PROXIMITY>
int ExtMultiAnd_T<USE_BM25,TEST_FIELDS>::MatchDocs ( const ExtDoc_t * pDocs, ExtDoc_t * pMatches, int iMaxGap )
{
	assert ( m_bCollectHits && m_bQPosReverse );
	PrefetchMatchedHits ( pDocs, m_dStoredHits.Begin() );

	const bool bCheckInlineHits = m_pProducer->HasTaggedHitRefs();
	int iDocs = 0;
	DWORD uReads = 0;
	int64_t iHits = 0;
	const StoredMultiHit_t * pStored = m_dStoredHits.Begin();
	for ( ; HasDocs(pDocs) && !m_pExecution->IsStopped(); ++pDocs, ++pStored )
	{
		assert ( pStored!=m_dStoredHits.End() && pStored->m_tRowID==pDocs->m_tRowID );

		const DWORD uFields = MatchDocPositions<PROXIMITY> ( pStored->m_dHitlistOffsets.Begin(), bCheckInlineHits, iMaxGap, uReads, iHits );
		if ( uFields )
		{
			pMatches[iDocs] = *pDocs;
			pMatches[iDocs++].m_uDocFields = uFields;
		}
	}

	if ( m_pStats )
		m_pStats->m_iFetchedHits += iHits;

	m_dStoredHits.Resize(0);
	return iDocs;
}


//////////////////////////////////////////////////////////////////////////

FSMproximity_c::FSMproximity_c ( const VecTraits_T<int> & dAtomPos, const XQNode_t & tNode, const ISphQwordSetup & tSetup )
	: m_iMaxDistance ( tNode.m_iOpArg )
	, m_uWordsExpected ( dAtomPos.GetLength() )
{
	assert ( m_iMaxDistance>0 );
	m_uMinQpos = dAtomPos[0];
	m_uQLen = dAtomPos.Last() - m_uMinQpos;
	m_dProx.Resize ( m_uQLen+1 );
	m_dDeltas.Resize ( m_uQLen+1 );

	if ( tSetup.m_bSetQposMask )
		m_uQposMask = GetQposMask ( dAtomPos );
}


inline bool FSMproximity_c::HitFSM ( const ExtHit_t * pHit, CSphVector<ExtHit_t> & dHits )
{
	// walk through the hitlist and update context
	int iQindex = pHit->m_uQuerypos - m_uMinQpos;
	DWORD uHitposWithField = HITMAN::GetPosWithField ( pHit->m_uHitpos );

	// check if the word is new
	if ( m_dProx[iQindex]==UINT_MAX )
		m_uWords++;

	// update the context
	m_dProx[iQindex] = uHitposWithField;

	// check if the incoming hit is out of bounds, or affects min pos
	if ( uHitposWithField>=m_uExpPos // out of expected bounds
		|| iQindex==m_iMinQindex ) // or simply affects min pos
	{
		m_iMinQindex = iQindex;
		int iMinPos = uHitposWithField - m_uQLen - m_iMaxDistance;

		ARRAY_FOREACH ( i, m_dProx )
			if ( m_dProx[i]!=UINT_MAX )
			{
				if ( (int)m_dProx[i]<=iMinPos )
				{
					m_dProx[i] = UINT_MAX;
					m_uWords--;
					continue;
				}
				if ( m_dProx[i]<uHitposWithField )
				{
					m_iMinQindex = i;
					uHitposWithField = m_dProx[i];
				}
			}

		m_uExpPos = m_dProx[m_iMinQindex] + m_uQLen + m_iMaxDistance;
	}

	// all words were found within given distance?
	if ( m_uWords!=m_uWordsExpected )
		return false;

	// A membership check ends at the first qualifying window in this document.
	if ( !m_bCollectHits )
		return true;

	// compute phrase weight
	//
	// FIXME! should also account for proximity factor, which is in 1 to maxdistance range:
	// m_iMaxDistance - ( pHit->m_uHitpos - m_dProx[m_iMinQindex] - m_uQLen )
	DWORD uMax = 0;
	ARRAY_FOREACH ( i, m_dProx )
		if ( m_dProx[i]!=UINT_MAX )
		{
			m_dDeltas[i] = m_dProx[i] - i;
			uMax = Max ( uMax, m_dProx[i] );
		} else
			m_dDeltas[i] = INT_MAX;

	m_dDeltas.Sort ();

	DWORD uCurWeight = 0;
	DWORD uWeight = 0;
	int iLast = -INT_MAX;
	ARRAY_FOREACH_COND ( i, m_dDeltas, m_dDeltas[i]!=INT_MAX )
	{
		if ( m_dDeltas[i]==iLast )
			uCurWeight++;
		else
		{
			uWeight += uCurWeight ? ( 1+uCurWeight ) : 0;
			uCurWeight = 0;
		}
		iLast = m_dDeltas[i];
	}

	uWeight += uCurWeight ? ( 1+uCurWeight ) : 0;
	if ( !uWeight )
		uWeight = 1;

	// emit hit
	ExtHit_t & tTarget = dHits.Add();
	tTarget.m_tRowID = pHit->m_tRowID;
	tTarget.m_uHitpos = Hitpos_t ( m_dProx[m_iMinQindex] ); // !COMMIT strictly speaking this is creation from LCS not value
	tTarget.m_uQuerypos = (WORD) m_uMinQpos;
	tTarget.m_uSpanlen = tTarget.m_uMatchlen = (WORD)( uMax-m_dProx[m_iMinQindex]+1 );
	tTarget.m_uWeight = uWeight;
	tTarget.m_uQposMask = m_uQposMask;

	// remove current min, and force recompue
	m_dProx[m_iMinQindex] = UINT_MAX;
	m_iMinQindex = -1;
	m_uWords--;
	m_uExpPos = 0;
	return true;
}


inline void FSMproximity_c::ResetFSM()
{
	m_uExpPos = 0;
	m_uWords = 0;
	m_iMinQindex = -1;
	ARRAY_FOREACH ( i, m_dProx )
		m_dProx[i] = UINT_MAX;
}


//////////////////////////////////////////////////////////////////////////

FSMmultinear_c::FSMmultinear_c ( const VecTraits_T<int> & dAtomPos, const XQNode_t & tNode, const ISphQwordSetup & tSetup )
	: m_iNear ( tNode.m_iOpArg )
	, m_uWordsExpected ( dAtomPos.GetLength() )
	, m_bQposMask ( tSetup.m_bSetQposMask )
{
	if ( m_uWordsExpected==2 )
		m_bTwofer = true;
	else
	{
		m_dNpos.Reserve ( m_uWordsExpected );
		m_dRing.Resize ( m_uWordsExpected );
		m_bTwofer = false;
	}
	assert ( m_iNear>0 );
}


inline bool FSMmultinear_c::HitFSM ( const ExtHit_t * pHit, CSphVector<ExtHit_t> & dHits )
{
	// walk through the hitlist and update context
	DWORD uHitposWithField = HITMAN::GetPosWithField ( pHit->m_uHitpos );
	WORD uNpos = pHit->m_uNodepos;
	WORD uQpos = pHit->m_uQuerypos;

	// skip dupe hit (may be emitted by OR node, for example)
	if ( m_uLastP==uHitposWithField )
	{
		// lets choose leftmost (in query) from all dupes. 'a NEAR/2 a' case
		if ( m_bTwofer && uNpos<m_uFirstNpos )
		{
			m_uFirstQpos = uQpos;
			m_uFirstNpos = uNpos;
			return false;
		} else if ( !m_bTwofer && uNpos<m_dRing [ RingTail() ].m_uNodepos ) // 'a NEAR/2 a NEAR/2 a' case
		{
			WORD * p = const_cast<WORD *>( m_dNpos.BinarySearch ( uNpos ) );
			if ( !p )
			{
				p = const_cast<WORD *>( m_dNpos.BinarySearch ( m_dRing [ RingTail() ].m_uNodepos ) );
				*p = uNpos;
				m_dNpos.Sort();
				m_dRing [ RingTail() ].m_uNodepos = uNpos;
				m_dRing [ RingTail() ].m_uQuerypos = uQpos;
			}
			return false;
		} else if ( m_uPrelastP && m_uLastML < pHit->m_uMatchlen ) // check if the hit is subset of another one
		{
			// roll back pre-last to check agains this new hit.
			m_uLastML = m_uPrelastML;
			m_uLastSL = m_uPrelastSL;
			m_uFirstHit = m_uLastP = m_uPrelastP;
			m_uWeight = m_uWeight - m_uLastW + m_uPrelastW;
		} else
			return false;
	}

	// probably new chain
	if ( m_uLastP==0 || ( m_uLastP + m_uLastML + m_iNear )<=uHitposWithField )
	{
		m_uFirstHit = m_uLastP = uHitposWithField;
		m_uLastML = pHit->m_uMatchlen;
		m_uLastSL = pHit->m_uSpanlen;
		m_uWeight = m_uLastW = pHit->m_uWeight;
		m_uFirstQpos = uQpos;
		if ( m_bTwofer )
		{
			m_uFirstNpos = uNpos;
		} else
		{
			m_dNpos.Resize(1);
			m_dNpos[0] = uNpos;
			Add2Ring ( pHit );
		}
		return false;
	}

	// this hit (with such querypos) already was there. Skip the hit.
	if ( m_bTwofer )
	{
		// special case for twofer: hold the overlapping
		if ( ( m_uFirstHit + m_uLastML )>uHitposWithField
			&& ( m_uFirstHit + m_uLastML )<( uHitposWithField + pHit->m_uMatchlen )
			&& m_uLastML!=pHit->m_uMatchlen )
		{
			m_uFirstHit = m_uLastP = uHitposWithField;
			m_uLastML = pHit->m_uMatchlen;
			m_uLastSL = pHit->m_uSpanlen;
			m_uWeight = m_uLastW = pHit->m_uWeight;
			m_uFirstQpos = uQpos;
			m_uFirstNpos = uNpos;
			return false;
		}
		if ( uNpos==m_uFirstNpos )
		{
			if ( m_uLastP < uHitposWithField )
			{
				m_uPrelastML = m_uLastML;
				m_uPrelastSL = m_uLastSL;
				m_uPrelastP = m_uLastP;
				m_uPrelastW = pHit->m_uWeight;

				m_uFirstHit = m_uLastP = uHitposWithField;
				m_uLastML = pHit->m_uMatchlen;
				m_uLastSL = pHit->m_uSpanlen;
				m_uWeight = m_uLastW = m_uPrelastW;
				m_uFirstQpos = uQpos;
				m_uFirstNpos = uNpos;
			}
			return false;
		}
	} else
	{
		if ( uNpos < m_dNpos[0] )
		{
			m_uFirstQpos = Min ( m_uFirstQpos, uQpos );
			m_dNpos.Insert ( 0, uNpos );
		} else if ( uNpos > m_dNpos.Last() )
		{
			m_uFirstQpos = Min ( m_uFirstQpos, uQpos );
			m_dNpos.Add ( uNpos );
		} else if ( uNpos!=m_dNpos[0] && uNpos!=m_dNpos.Last() )
		{
			int iEnd = m_dNpos.GetLength();
			int iStart = 0;
			int iMid = -1;
			while ( iEnd-iStart>1 )
			{
				iMid = ( iStart + iEnd ) / 2;
				if ( uNpos==m_dNpos[iMid] )
				{
					const ExtHit_t& dHit = m_dRing[m_iRing];
					// last addition same as the first. So, we can shift
					if ( uNpos==dHit.m_uNodepos )
					{
						m_uWeight -= dHit.m_uWeight;
						m_uFirstHit = HITMAN::GetPosWithField ( dHit.m_uHitpos );
						ShiftRing();
					// last addition same as the first. So, we can shift
					} else if ( uNpos==m_dRing [ RingTail() ].m_uNodepos )
						m_uWeight -= m_dRing [ RingTail() ].m_uWeight;
					else
						return false;
				}

				if ( uNpos<m_dNpos[iMid] )
					iEnd = iMid;
				else
					iStart = iMid;
			}
			m_dNpos.Insert ( iEnd, uNpos );
			m_uFirstQpos = Min ( m_uFirstQpos, uQpos );
		// last addition same as the first. So, we can shift
		} else if ( uNpos==m_dRing[m_iRing].m_uNodepos )
		{
			m_uWeight -= m_dRing[m_iRing].m_uWeight;
			m_uFirstHit = HITMAN::GetPosWithField ( m_dRing[m_iRing].m_uHitpos );
			ShiftRing();
		// last addition same as the tail. So, we can move the tail onto it.
		} else if ( uNpos==m_dRing [ RingTail() ].m_uNodepos )
			m_uWeight -= m_dRing [ RingTail() ].m_uWeight;
		else
			return false;
	}

	m_uWeight += pHit->m_uWeight;
	m_uLastML = pHit->m_uMatchlen;
	m_uLastSL = pHit->m_uSpanlen;
	Add2Ring ( pHit );

	// finally got the whole chain - emit it!
	// warning: we don't support overlapping in generic chains.
	if ( m_bTwofer || (int)m_uWordsExpected==m_dNpos.GetLength() )
	{
		ExtHit_t & tTarget = dHits.Add();
		tTarget.m_tRowID = pHit->m_tRowID;
		tTarget.m_uHitpos = Hitpos_t ( m_uFirstHit ); // !COMMIT strictly speaking this is creation from LCS not value
		tTarget.m_uMatchlen = (WORD)( uHitposWithField - m_uFirstHit + m_uLastML );
		tTarget.m_uWeight = m_uWeight;
		m_uPrelastP = 0;

		if ( m_bTwofer ) // for exactly 2 words allow overlapping - so, just shift the chain, not reset it
		{
			tTarget.m_uQuerypos = Min ( m_uFirstQpos, pHit->m_uQuerypos );
			tTarget.m_uSpanlen = 2;
			tTarget.m_uQposMask = ( 1 << ( Max ( m_uFirstQpos, pHit->m_uQuerypos ) - tTarget.m_uQuerypos ) );
			m_uFirstHit = m_uLastP = uHitposWithField;
			m_uWeight = pHit->m_uWeight;
			m_uFirstQpos = pHit->m_uQuerypos;
		} else
		{
			tTarget.m_uQuerypos = Min ( m_uFirstQpos, pHit->m_uQuerypos );
			tTarget.m_uSpanlen = (WORD) m_dNpos.GetLength();
			tTarget.m_uQposMask = 0;
			m_uLastP = 0;
			if ( m_bQposMask && tTarget.m_uSpanlen>1 )
			{
				int iNpos0 = m_dNpos[0];
				ARRAY_FOREACH ( i, m_dNpos )
				{
					int iQposDelta = ( m_dNpos[i] - iNpos0 ) + tTarget.m_uQuerypos;
					assert ( iQposDelta<(int)sizeof(tTarget.m_uQposMask)*8 );
					tTarget.m_uQposMask |= ( 1 << iQposDelta );
				}
			}
		}
		return true;
	}

	m_uLastP = uHitposWithField;
	return false;
}


inline void FSMmultinear_c::ResetFSM()
{
	m_iRing = m_uLastP = m_uPrelastP = 0;
}


inline int FSMmultinear_c::RingTail() const
{
	return ( m_iRing + m_dNpos.GetLength() - 1 ) % m_uWordsExpected;
}


inline void FSMmultinear_c::Add2Ring ( const ExtHit_t* pHit )
{
	if ( !m_bTwofer )
		m_dRing [ RingTail() ] = *pHit;
}


inline void FSMmultinear_c::ShiftRing()
{
	if ( ++m_iRing==(int)m_uWordsExpected )
		m_iRing=0;
}


//////////////////////////////////////////////////////////////////////////

struct QuorumDupeNodeHash_t
{
	uint64_t m_uWordID;
	int m_iIndex;

	bool operator < ( const QuorumDupeNodeHash_t & b ) const
	{
		if ( m_uWordID==b.m_uWordID )
			return m_iIndex<b.m_iIndex;
		else
			return m_uWordID<b.m_uWordID;
	}
};

struct QuorumNodeAtomPos_fn
{
	inline bool IsLess ( const ExtQuorum_c::TermTuple_t & a, const ExtQuorum_c::TermTuple_t & b ) const
	{
		return a.m_pTerm->GetAtomPos() < b.m_pTerm->GetAtomPos();
	}
};


ExtQuorum_c::ExtQuorum_c ( CSphVector<ExtNode_i*> & dQwords, const XQNode_t & tNode, const ISphQwordSetup & tSetup )
	: ExtNode_c ( tSetup.m_iMaxTimer)
{
	assert ( tNode.GetOp()==SPH_QUERY_QUORUM );
	assert ( dQwords.GetLength()<MAX_HITS );

	m_iThresh = GetThreshold ( tNode, dQwords.GetLength() );
	m_iThresh = Max ( m_iThresh, 1 );

	assert ( dQwords.GetLength()>1 ); // use TERM instead
	assert ( dQwords.GetLength()<=256 ); // internal masks are upto 256 bits
	assert ( m_iThresh>=1 ); // 1 is also OK; it's a bit different from just OR
	assert ( m_iThresh<dQwords.GetLength() ); // use AND instead

	if ( dQwords.GetLength()>0 )
	{
		m_iAtomPos = dQwords[0]->GetAtomPos();

		// compute duplicate keywords mask (aka dupe mask)
		// FIXME! will fail with wordforms and stuff; sorry, no wordforms vs expand vs quorum support for now!
		CSphFixedVector<QuorumDupeNodeHash_t> dHashes ( dQwords.GetLength() );
		ARRAY_FOREACH ( i, dQwords )
		{
			dHashes[i].m_uWordID = dQwords[i]->GetWordID();
			dHashes[i].m_iIndex = i;
		}
		sphSort ( dHashes.Begin(), dHashes.GetLength() );

		QuorumDupeNodeHash_t tParent = *dHashes.Begin();
		m_dInitialChildren.Add().m_pTerm = dQwords[tParent.m_iIndex];
		m_dInitialChildren.Last().m_iCount = 1;
		tParent.m_iIndex = 0;

		for ( int i=1; i<dHashes.GetLength(); i++ )
		{
			QuorumDupeNodeHash_t & tElem = dHashes[i];
			if ( tParent.m_uWordID!=tElem.m_uWordID )
			{
				tParent = tElem;
				tParent.m_iIndex = m_dInitialChildren.GetLength();
				m_dInitialChildren.Add().m_pTerm = dQwords [ tElem.m_iIndex ];
				m_dInitialChildren.Last().m_iCount = 1;
			} else
			{
				m_dInitialChildren[tParent.m_iIndex].m_iCount++;
				SafeDelete ( dQwords[tElem.m_iIndex] );
				m_bHasDupes = true;
			}
		}

		// sort back to qpos order
		m_dInitialChildren.Sort ( QuorumNodeAtomPos_fn() );
	}

	// Repeated terms need distinct occurrences to count towards the quorum.
	if ( m_bHasDupes )
		SetCollectHits();

	m_dChildren = m_dInitialChildren;
}


ExtQuorum_c::~ExtQuorum_c ()
{
	ARRAY_FOREACH ( i, m_dInitialChildren )
		SafeDelete ( m_dInitialChildren[i].m_pTerm );
}

void ExtQuorum_c::ResetNode ( const ISphQwordSetup & tSetup )
{
	BufferedNode_c::Reset();

	m_dChildren = m_dInitialChildren;

	ARRAY_FOREACH ( i, m_dChildren )
		m_dChildren[i].m_pTerm->Reset ( tSetup );
}

int ExtQuorum_c::GetQwords ( ExtQwordsHash_t & hQwords )
{
	int iMax = -1;
	ARRAY_FOREACH ( i, m_dChildren )
	{
		int iKidMax = m_dChildren[i].m_pTerm->GetQwords ( hQwords );
		iMax = Max ( iMax, iKidMax );
	}
	return iMax;
}

void ExtQuorum_c::SetQwordsIDF ( const ExtQwordsHash_t & hQwords )
{
	ARRAY_FOREACH ( i, m_dChildren )
		m_dChildren[i].m_pTerm->SetQwordsIDF ( hQwords );
}

void ExtQuorum_c::GetTerms ( const ExtQwordsHash_t & hQwords, CSphVector<TermPos_t> & dTermDupes ) const
{
	ARRAY_FOREACH ( i, m_dChildren )
		m_dChildren[i].m_pTerm->GetTerms ( hQwords, dTermDupes );
}

uint64_t ExtQuorum_c::GetWordID() const
{
	uint64_t uHash = SPH_FNV64_SEED;
	ARRAY_FOREACH ( i, m_dChildren )
	{
		uint64_t uCur = m_dChildren[i].m_pTerm->GetWordID();
		uHash = sphFNV64 ( uCur, uHash );
	}

	return uHash;
}


void ExtQuorum_c::HintRowID ( RowID_t tRowID )
{
	for ( auto & i : m_dChildren )
		if ( i.m_pTerm )
			i.m_pTerm->HintRowID ( tRowID );
}


NodeEstimate_t ExtQuorum_c::Estimate ( int64_t iTotalDocs ) const
{
	NodeEstimate_t tEst;
	for ( auto & i : m_dChildren )
		if ( i.m_pTerm )
			tEst += i.m_pTerm->Estimate(iTotalDocs);

	return tEst;
}


void ExtQuorum_c::SetRowidBoundaries ( const RowIdBoundaries_t & tBoundaries )
{
	for ( auto & i : m_dChildren )
		if ( i.m_pTerm )
			i.m_pTerm->SetRowidBoundaries(tBoundaries);
}


void ExtQuorum_c::SetCollectHits()
{
	if ( m_bCollectHits )
		return;

	m_bCollectHits = true;
	for ( auto & tChild : m_dInitialChildren )
		tChild.m_pTerm->SetCollectHits();
}


bool ExtQuorum_c::FetchChildDocs ( TermTuple_t & tChild )
{
	tChild.m_pCurDoc = tChild.m_pTerm->GetDocsChunk();
	if ( !tChild.m_pCurDoc )
		return false;

	if ( m_bCollectHits )
		tChild.m_pCurHit = tChild.m_pTerm->GetHits ( tChild.m_pCurDoc );

	return true;
}


const ExtDoc_t * ExtQuorum_c::GetDocsChunk()
{
	// warmup
	ARRAY_FOREACH ( i, m_dChildren )
	{
		TermTuple_t & tElem = m_dChildren[i];
		if ( HasDocs(tElem.m_pCurDoc) )
			continue;

		if ( !FetchChildDocs(tElem) )
		{
			m_dChildren.RemoveFast(i);
			i--;
		}
	}

	// main loop
	int iDoc = 0;
	int iQuorumLeft = CountQuorum ( true );
	while ( iDoc<MAX_BLOCK_DOCS-1 && iQuorumLeft>=m_iThresh )
	{
		// find min document ID, count occurrences
		ExtDoc_t tCand;

		tCand.m_tRowID = INVALID_ROWID; // current candidate id
		tCand.m_uDocFields = 0; // non necessary
		tCand.m_fTFIDF = 0.0f;

		int iQuorum = 0;
		for ( auto & tChild : m_dChildren )
		{
			assert ( HasDocs ( tChild.m_pCurDoc ) );
			if ( tChild.m_pCurDoc->m_tRowID < tCand.m_tRowID )
			{
				tCand = *tChild.m_pCurDoc;
				iQuorum = tChild.m_iCount;
			}
			else if ( tChild.m_pCurDoc->m_tRowID==tCand.m_tRowID )
			{
				tCand.m_uDocFields |= tChild.m_pCurDoc->m_uDocFields; // FIXME!!! check hits in case of dupes or field constrain
				tCand.m_fTFIDF += tChild.m_pCurDoc->m_fTFIDF;
				iQuorum += tChild.m_iCount;
			}
		}

		if ( iQuorum>=m_iThresh && ( !m_bCollectHits || CollectMatchingHits ( tCand.m_tRowID, m_iThresh ) ) )
			m_dDocs[iDoc++] = tCand;

		// advance children
		int iNumChildren = m_dChildren.GetLength();
		ARRAY_FOREACH ( i, m_dChildren )
		{
			TermTuple_t & tElem = m_dChildren[i];
			if ( tElem.m_pCurDoc->m_tRowID!=tCand.m_tRowID )
				continue;

			tElem.m_pCurDoc++;
			if ( HasDocs(tElem.m_pCurDoc) )
				continue;

			if ( !FetchChildDocs(tElem) )
			{
				m_dChildren.RemoveFast ( i );
				i--;
			}
		}

		if ( iNumChildren!=m_dChildren.GetLength() )
			iQuorumLeft = CountQuorum ( false );
	}

	return ReturnDocsChunk ( iDoc, "quorum" );
}


struct QuorumCmpHitPos_fn
{
	inline bool IsLess ( const ExtHit_t & a, const ExtHit_t & b ) const
	{
		if ( a.m_tRowID==b.m_tRowID )
		{
			DWORD uHitPosA = HITMAN::GetPosWithField(a.m_uHitpos);
			DWORD uHitPosB = HITMAN::GetPosWithField(b.m_uHitpos);

			if ( uHitPosA==uHitPosB )
			{
				if ( a.m_uQuerypos==b.m_uQuerypos )
					return HITMAN::IsEnd ( a.m_uHitpos ) < HITMAN::IsEnd ( b.m_uHitpos );
				else
					return ( a.m_uQuerypos<b.m_uQuerypos );
			}

			return uHitPosA<uHitPosB;
		}

		return a.m_tRowID<b.m_tRowID;
	}
};


void ExtQuorum_c::CollectHits ( const ExtDoc_t * pDocs )
{
	CopyMatchingHits ( m_dHits, pDocs );
	m_dHits.Sort ( QuorumCmpHitPos_fn() );
}


int ExtQuorum_c::CountQuorum ( bool bFixDupes )
{
	if ( !m_bHasDupes )
		return m_dChildren.GetLength();

	int iSum = 0;
	bool bHasDupes = false;
	ARRAY_FOREACH ( i, m_dChildren )
	{
		iSum += m_dChildren[i].m_iCount;
		bHasDupes |= ( m_dChildren[i].m_iCount>1 );
	}

#if QDEBUG
	if ( bFixDupes && bHasDupes!=m_bHasDupes )
		printf ( "quorum dupes %d -> %d\n", m_bHasDupes, bHasDupes );
#endif

	m_bHasDupes = bFixDupes ? bHasDupes : m_bHasDupes;
	return iSum;
}


int ExtQuorum_c::GetThreshold ( const XQNode_t & tNode, int iQwords )
{
	return ( tNode.m_bPercentOp ? (int)floor ( 1.0f / 100.0f * tNode.m_iOpArg * iQwords + 0.5f ) : tNode.m_iOpArg );
}

bool ExtQuorum_c::CollectMatchingHits ( RowID_t tRowID, int iThreshold )
{
	if ( !m_bHasDupes )
	{
		for ( auto & tChild : m_dChildren )
		{
			while ( tChild.m_pCurHit->m_tRowID < tRowID )
				tChild.m_pCurHit++;

			while ( tChild.m_pCurHit->m_tRowID==tRowID )
				m_dMyHits.Add ( *tChild.m_pCurHit++ );
		}

		return true;
	}

	int iOldHitLen = m_dMyHits.GetLength();
	int iQuorum = 0;
	for ( auto & tChild : m_dChildren )
	{
		const ExtHit_t * & pHit = tChild.m_pCurHit;
		if ( !HasHits(pHit) )
			continue;

		while ( pHit->m_tRowID<tRowID )
			pHit++;

		// collect matched hits but only up to quorum.count per-term
		for ( int iTermHits = 0; iTermHits<tChild.m_iCount && pHit->m_tRowID==tRowID; iTermHits++, iQuorum++ )
			m_dMyHits.Add ( *pHit++ );

		// got quorum - no need to check further
		if ( iQuorum>=iThreshold )
			break;
	}

	// discard collected hits in case of no quorum matched
	if ( iQuorum<iThreshold )
	{
		m_dMyHits.Resize ( iOldHitLen );
		return false;
	}

	// collect all hits to move docs/hits further
	for ( auto & tChild : m_dChildren )
	{
		while ( tChild.m_pCurHit->m_tRowID==tRowID )
			m_dMyHits.Add ( *tChild.m_pCurHit++ );
	}

	return true;
}

//////////////////////////////////////////////////////////////////////////

ExtOrder_c::ExtOrder_c ( const CSphVector<ExtNode_i *> & dChildren, const ISphQwordSetup & tSetup )
	: ExtNode_c { tSetup.m_iMaxTimer }
	, m_dChildren ( dChildren )
	, m_bDone ( false )
{
	int iChildren = dChildren.GetLength();
	assert ( iChildren>=2 );

	m_dChildDoc.Resize ( iChildren );
	m_dChildHit.Resize ( iChildren );
	m_dChildDocsChunk.Resize ( iChildren );

	if ( dChildren.GetLength()>0 )
		m_iAtomPos = dChildren[0]->GetAtomPos();

	ARRAY_FOREACH ( i, dChildren )
	{
		assert ( m_dChildren[i] );
		m_dChildDoc[i] = nullptr;
		m_dChildHit[i] = nullptr;
		m_dChildren[i]->SetCollectHits();
	}
}


void ExtOrder_c::ResetNode ( const ISphQwordSetup & tSetup )
{
	m_bDone = false;
	m_dMyHits.Resize(0);

	m_dChildDoc.Fill(nullptr);
	m_dChildHit.Fill(nullptr);

	for ( auto pChild : m_dChildren )
	{
		assert(pChild);
		pChild->Reset(tSetup);
	}
}


ExtOrder_c::~ExtOrder_c()
{
	for ( auto & pChild : m_dChildren )
		SafeDelete ( pChild );
}


// rewinds all children hitlists to given row id
// returns the one with min hitpos
int ExtOrder_c::GetChildIdWithNextHit ( RowID_t tRowID )
{
	// OPTIMIZE! implement PQ instead of full-scan
	DWORD uMinPosWithField = UINT_MAX;
	int iChild = -1;
	ARRAY_FOREACH ( i, m_dChildren )
	{
		const ExtHit_t * & pHit = m_dChildHit[i];

		// skip until proper hit
		while ( pHit->m_tRowID<tRowID )
			pHit++;

		// is this our man at all?
		if ( pHit->m_tRowID==tRowID )
		{
			// is he the best we can get?
			if ( HITMAN::GetPosWithField ( pHit->m_uHitpos ) < uMinPosWithField )
			{
				uMinPosWithField = HITMAN::GetPosWithField ( pHit->m_uHitpos );
				iChild = i;
			}
		}
	}
	return iChild;
}


bool ExtOrder_c::GetMatchingHits ( RowID_t tRowID )
{
	// my trackers
	CSphVector<ExtHit_t> dAccLongest;
	CSphVector<ExtHit_t> dAccRecent;
	int iPosLongest = 0; // needed to handle cases such as "a b c" << a
	int iPosRecent = 0;
	int iField = -1;

	dAccLongest.Reserve ( m_dChildren.GetLength() );
	dAccRecent.Reserve ( m_dChildren.GetLength() );

	int nOldHits = m_dMyHits.GetLength();

	while ( true )
	{
		// get next hit (in hitpos ascending order)
		int iChild = GetChildIdWithNextHit ( tRowID );
		if ( iChild<0 )
			break; // OPTIMIZE? no trailing hits on this route

		const ExtHit_t * & pHit = m_dChildHit[iChild];
		assert ( pHit->m_tRowID==tRowID );

		// most recent subseq must never be longer
		assert ( dAccRecent.GetLength()<=dAccLongest.GetLength() );

		// handle that hit!
		int iHitField = HITMAN::GetField ( pHit->m_uHitpos );
		int iHitPos = HITMAN::GetPos ( pHit->m_uHitpos );

		if ( iHitField!=iField )
		{
			// new field; reset both trackers
			dAccLongest.Resize ( 0 );
			dAccRecent.Resize ( 0 );

			// initial seeding, if needed
			if ( iChild==0 )
			{
				dAccLongest.Add ( *pHit );
				iPosLongest = iHitPos + pHit->m_uSpanlen;
				iField = iHitField;
			}

		} else if ( iChild==dAccLongest.GetLength() && iHitPos>=iPosLongest )
		{
			// it fits longest tracker
			dAccLongest.Add ( *pHit );
			iPosLongest = iHitPos + pHit->m_uSpanlen;

			// fully matched subsequence
			if ( dAccLongest.GetLength()==m_dChildren.GetLength() )
			{
				// flush longest tracker into buffer, and keep it terminated
				ARRAY_FOREACH ( i, dAccLongest )
					m_dMyHits.Add ( dAccLongest[i] );

				// reset both trackers
				dAccLongest.Resize ( 0 );
				dAccRecent.Resize ( 0 );
				iPosRecent = iPosLongest;
			}

		} else if ( iChild==0 )
		{
			// it restarts most-recent tracker
			dAccRecent.Resize ( 0 );
			dAccRecent.Add ( *pHit );
			iPosRecent = iHitPos + pHit->m_uSpanlen;
			if ( !dAccLongest.GetLength() )
			{
				dAccLongest.Add	( *pHit );
				iPosLongest = iHitPos + pHit->m_uSpanlen;
			}
		} else if ( iChild==dAccRecent.GetLength() && iHitPos>=iPosRecent )
		{
			// it fits most-recent tracker
			dAccRecent.Add ( *pHit );
			iPosRecent = iHitPos + pHit->m_uSpanlen;

			// maybe most-recent just became longest too?
			if ( dAccRecent.GetLength()==dAccLongest.GetLength() )
			{
				dAccLongest.SwapData ( dAccRecent );
				dAccRecent.Resize ( 0 );
				iPosLongest = iPosRecent;
			}
		}

		// advance hit stream
		pHit++;
	}

	return nOldHits!=m_dMyHits.GetLength();
}


const ExtDoc_t * ExtOrder_c::GetDocsChunk()
{
	if ( m_bDone )
		return nullptr;

	// warm up
	ARRAY_FOREACH ( i, m_dChildren )
	{
		if ( !m_dChildDoc[i] )
		{
			m_dChildDoc[i] = m_dChildDocsChunk[i] = m_dChildren[i]->GetDocsChunk();
			m_dChildHit[i] = nullptr;
		}

		if ( !m_dChildDoc[i] )
		{
			m_bDone = true;
			return nullptr;
		}
	}

	// match while there's enough space in buffer
	int iDoc = 0;
	while ( iDoc<MAX_BLOCK_DOCS-1 )
	{
		// find next candidate document (that has all the words)
		RowID_t tRowID = m_dChildDoc[0]->m_tRowID;
		assert ( tRowID!=INVALID_ROWID );

		int iChild = 1;
		while ( iChild < m_dChildren.GetLength() )
		{
			// skip docs with too small ids
			assert ( m_dChildDoc[iChild] );
			while ( m_dChildDoc[iChild]->m_tRowID < tRowID )
				m_dChildDoc[iChild]++;

			// block end? pull next block and keep scanning
			if ( !HasDocs ( m_dChildDoc[iChild] ) )
			{
				m_dChildDoc[iChild] = m_dChildDocsChunk[iChild] = m_dChildren[iChild]->GetDocsChunk();
				m_dChildHit[iChild] = nullptr;
				if ( !m_dChildDoc[iChild] )
				{
					m_bDone = true;
					return ReturnDocsChunk ( iDoc, "order" );
				}
				continue;
			}

			// too big id? its out next candidate
			if ( m_dChildDoc[iChild]->m_tRowID > tRowID )
			{
				tRowID = m_dChildDoc[iChild]->m_tRowID;
				iChild = 0;
				continue;
			}

			assert ( m_dChildDoc[iChild]->m_tRowID==tRowID );
			iChild++;
		}

		#ifndef NDEBUG
		assert ( tRowID!=INVALID_ROWID );
		for ( auto pChildDoc : m_dChildDoc )
		{
			assert ( pChildDoc );
			assert ( pChildDoc->m_tRowID==tRowID );
		}
		#endif

		// fetch hits
		ARRAY_FOREACH ( i, m_dChildren )
		{
			if ( !m_dChildHit[i] )
				m_dChildHit[i] = m_dChildren[i]->GetHits ( m_dChildDoc[i] );
		}

		// match and save hits
		if ( GetMatchingHits ( tRowID ) )
			m_dDocs[iDoc++] = *m_dChildDoc[0];

		// advance doc stream
		m_dChildDoc[0]++;
		if ( !HasDocs ( m_dChildDoc[0] ) )
		{
			m_dChildDoc[0] = m_dChildDocsChunk[0] = m_dChildren[0]->GetDocsChunk();
			m_dChildHit[0] = nullptr;
			if ( !m_dChildDoc[0] )
			{
				m_bDone = true;
				break;
			}
		}
	}

	return ReturnDocsChunk ( iDoc, "order" );
}


void ExtOrder_c::CollectHits ( const ExtDoc_t * pDocs )
{
	CopyMatchingHits ( m_dHits, pDocs );
	PrintHitsChunk ( m_dHits.GetLength(), m_iAtomPos, m_dHits.Begin(), this );
}


int ExtOrder_c::GetQwords ( ExtQwordsHash_t & hQwords )
{
	int iMax = -1;
	ARRAY_FOREACH ( i, m_dChildren )
	{
		int iKidMax = m_dChildren[i]->GetQwords ( hQwords );
		iMax = Max ( iMax, iKidMax );
	}
	return iMax;
}

void ExtOrder_c::SetQwordsIDF ( const ExtQwordsHash_t & hQwords )
{
	ARRAY_FOREACH ( i, m_dChildren )
		m_dChildren[i]->SetQwordsIDF ( hQwords );
}

void ExtOrder_c::GetTerms ( const ExtQwordsHash_t & hQwords, CSphVector<TermPos_t> & dTermDupes ) const
{
	ARRAY_FOREACH ( i, m_dChildren )
		m_dChildren[i]->GetTerms ( hQwords, dTermDupes );
}

uint64_t ExtOrder_c::GetWordID () const
{
	uint64_t uHash = SPH_FNV64_SEED;
	ARRAY_FOREACH ( i, m_dChildren )
	{
		uint64_t uCur = m_dChildren[i]->GetWordID();
		uHash = sphFNV64 ( uCur, uHash );
	}

	return uHash;
}


void ExtOrder_c::HintRowID ( RowID_t tRowID )
{
	for ( auto i : m_dChildren )
		i->HintRowID ( tRowID );
}


NodeEstimate_t ExtOrder_c::Estimate ( int64_t iTotalDocs ) const
{
	NodeEstimate_t tEst;
	for ( const auto & i : m_dChildren )
		tEst += i->Estimate(iTotalDocs);

	return tEst;
}


void ExtOrder_c::SetRowidBoundaries ( const RowIdBoundaries_t & tBoundaries )
{
	for ( auto & i : m_dChildren )
		i->SetRowidBoundaries(tBoundaries);
}

//////////////////////////////////////////////////////////////////////////

template<bool ROWID_LIMITS>
ExtUnit_T<ROWID_LIMITS>::ExtUnit_T ( ExtNode_i * pFirst, ExtNode_i * pSecond, const FieldMask_t & uFields, const ISphQwordSetup & tSetup, const char * szUnit )
	: ExtNode_c { tSetup.m_iMaxTimer }
	, m_pArg1 ( pFirst )
	, m_pArg2 ( pSecond )
{
	XQKeyword_t tDot;
	tDot.m_sWord = szUnit;

	if ( tSetup.m_pStats )
		m_pDot = new ExtTerm_T<false,true> ( CreateQueryWord ( tDot, tSetup ), uFields, tSetup, true );
	else
		m_pDot = new ExtTerm_T<false,false> ( CreateQueryWord ( tDot, tSetup ), uFields, tSetup, true );

	m_pArg1->SetCollectHits();
	m_pArg2->SetCollectHits();
	m_pDot->SetCollectHits();
}

template<bool ROWID_LIMITS>
ExtUnit_T<ROWID_LIMITS>::~ExtUnit_T ()
{
	SafeDelete ( m_pArg1 );
	SafeDelete ( m_pArg2 );
	SafeDelete ( m_pDot );
}

template<bool ROWID_LIMITS>
void ExtUnit_T<ROWID_LIMITS>::ResetNode ( const ISphQwordSetup & tSetup )
{
	m_pArg1->Reset ( tSetup );
	m_pArg2->Reset ( tSetup );
	m_pDot->Reset ( tSetup );

	m_pDocs1 = m_pDocs2 = m_pDotDocs = nullptr;
	m_pDoc1 = m_pDoc2 = m_pDotDoc = nullptr;
	m_bNeedDotHits = false;

	BufferedNode_c::Reset();
}

template<bool ROWID_LIMITS>
int ExtUnit_T<ROWID_LIMITS>::GetQwords ( ExtQwordsHash_t & hQwords )
{
	int iMax1 = m_pArg1->GetQwords ( hQwords );
	int iMax2 = m_pArg2->GetQwords ( hQwords );
	return Max ( iMax1, iMax2 );
}

template<bool ROWID_LIMITS>
void ExtUnit_T<ROWID_LIMITS>::SetQwordsIDF ( const ExtQwordsHash_t & hQwords )
{
	m_pArg1->SetQwordsIDF ( hQwords );
	m_pArg2->SetQwordsIDF ( hQwords );
}

template<bool ROWID_LIMITS>
void ExtUnit_T<ROWID_LIMITS>::GetTerms ( const ExtQwordsHash_t & hQwords, CSphVector<TermPos_t> & dTermDupes ) const
{
	m_pArg1->GetTerms ( hQwords, dTermDupes );
	m_pArg2->GetTerms ( hQwords, dTermDupes );
}

template<bool ROWID_LIMITS>
uint64_t ExtUnit_T<ROWID_LIMITS>::GetWordID() const
{
	uint64_t dHash[2];
	dHash[0] = m_pArg1->GetWordID();
	dHash[1] = m_pArg2->GetWordID();
	return sphFNV64 ( dHash, sizeof(dHash) );
}

template<bool ROWID_LIMITS>
void ExtUnit_T<ROWID_LIMITS>::HintRowID ( RowID_t tRowID )
{
	m_pArg1->HintRowID ( tRowID );
	m_pArg2->HintRowID ( tRowID );
}

template<bool ROWID_LIMITS>
void ExtUnit_T<ROWID_LIMITS>::DebugDump ( int iLevel )
{
	DebugIndent ( iLevel );
	printf ( "ExtSentence\n" );
	m_pArg1->DebugDump ( iLevel+1 );
	m_pArg2->DebugDump ( iLevel+1 );
}

template<bool ROWID_LIMITS>
NodeEstimate_t ExtUnit_T<ROWID_LIMITS>::Estimate ( int64_t iTotalDocs ) const
{
	assert ( m_pArg1 && m_pArg2 && m_pDot );

	NodeEstimate_t tRes;
	tRes += m_pArg1->Estimate(iTotalDocs);
	tRes += m_pArg2->Estimate(iTotalDocs);
	tRes += m_pDot->Estimate(iTotalDocs);

	return tRes;
}

template<bool ROWID_LIMITS>
void ExtUnit_T<ROWID_LIMITS>::SetRowidBoundaries ( const RowIdBoundaries_t & tBoundaries )
{
	m_pArg1->SetRowidBoundaries(tBoundaries);
	m_pArg2->SetRowidBoundaries(tBoundaries);
	m_pDot->SetRowidBoundaries(tBoundaries);
}

/// skips hits within current document while their position is less or equal than the given limit
/// returns true if a matching hit (with big enough position, and in current document) was found
/// returns false otherwise
static inline bool SkipHitsLtePos ( const ExtHit_t * & pHits, Hitpos_t uPos )
{
	assert ( pHits );
	RowID_t tRowID = pHits->m_tRowID;
	if ( tRowID==INVALID_ROWID )
		return false;

	while ( pHits->m_tRowID==tRowID && pHits->m_uHitpos<=uPos )
		pHits++;

	return pHits->m_tRowID==tRowID;
}

template<bool ROWID_LIMITS>
void ExtUnit_T<ROWID_LIMITS>::FilterHits ( const ExtDoc_t * pDoc1, const ExtDoc_t * pDoc2, const ExtHit_t * & pHit1, const ExtHit_t * & pHit2, const ExtHit_t * & pDotHit, DWORD uSentenceEnd, RowID_t tRowID, int & iDoc )
{
	bool bRegistered = false;
	while ( true )
	{
		if ( uSentenceEnd )
		{
			// we're in a matched sentence state
			// copy hits until next dot
			bool bValid1 = pHit1->m_tRowID==tRowID && pHit1->m_uHitpos<uSentenceEnd;
			bool bValid2 = pHit2->m_tRowID==tRowID && pHit2->m_uHitpos<uSentenceEnd;

			if ( !bValid1 && !bValid2 )
			{
				// no more hits in this sentence
				uSentenceEnd = 0;
				if ( pHit1->m_tRowID==tRowID && pHit2->m_tRowID==tRowID )
					continue; // no more in-sentence hits, but perhaps more sentences in this document
				else
					break; // document is over
			}

			// register document as matching
			if ( !bRegistered )
			{
				ExtDoc_t & tDoc = m_dDocs[iDoc++];
				tDoc.m_tRowID = pDoc1->m_tRowID;
				tDoc.m_uDocFields = pDoc1->m_uDocFields | pDoc2->m_uDocFields; // non necessary
				tDoc.m_fTFIDF = pDoc1->m_fTFIDF + pDoc2->m_fTFIDF;
				bRegistered = true; // just once
			}

			if ( bValid1 && ( !bValid2 || IsHitLess ( pHit1, pHit2 ) ) )
				m_dMyHits.Add ( *pHit1++ );
			else
				m_dMyHits.Add ( *pHit2++ );
		}
		else
		{
			// no sentence matched yet
			// let's check the next hit pair
			assert ( pHit1->m_tRowID==tRowID );
			assert ( pHit2->m_tRowID==tRowID );
			assert ( pDotHit->m_tRowID==tRowID );

			// our current hit pair locations
			DWORD uMin = Min ( pHit1->m_uHitpos, pHit2->m_uHitpos );
			DWORD uMax = Max ( pHit1->m_uHitpos, pHit2->m_uHitpos );

			// skip all dots beyond the min location
			if ( !SkipHitsLtePos ( pDotHit, uMin ) )
			{
				// we have a match!
				// moreover, no more dots past min location in current document
				// copy hits until next document
				uSentenceEnd = UINT_MAX;
				continue;
			}

			// does the first post-pair-start dot separate our hit pair?
			if ( pDotHit->m_uHitpos < uMax )
			{
				// yes, got an "A dot B" case
				// rewind candidate hits past this dot, break if current document is over
				if ( !SkipHitsLtePos ( pHit1, pDotHit->m_uHitpos ) )
					break;
				if ( !SkipHitsLtePos ( pHit2, pDotHit->m_uHitpos ) )
					break;

				continue;
			}
			else
			{
				// we have a match!
				// copy hits until next dot
				if ( !SkipHitsLtePos ( pDotHit, uMax ) )
					uSentenceEnd = UINT_MAX; // correction, no next dot, so make it "next document"
				else
					uSentenceEnd = pDotHit->m_uHitpos;

				assert ( uSentenceEnd );
			}
		}
	}
}

template<bool ROWID_LIMITS>
const ExtDoc_t * ExtUnit_T<ROWID_LIMITS>::GetDocsChunk()
{
	// SENTENCE operator is essentially AND on steroids
	// that also takes relative dot positions into account
	//
	// when document matches both args but not the dot, it degenerates into AND
	// we immediately lookup and copy matching document hits anyway, though
	// this is suboptimal (because these hits might never be required at all)
	// but this is expected to be rare case, so let's keep code simple
	//
	// when document matches both args and the dot, we need to filter the hits
	// only those left/right pairs that are not (!) separated by a dot should match

	int iDoc = 0;
	const ExtHit_t * pHit1 = m_pHit1;
	const ExtHit_t * pHit2 = m_pHit2;
	const ExtHit_t * pDotHit = m_pDotHit;
	const ExtDoc_t * pDoc1 = m_pDoc1;
	const ExtDoc_t * pDoc2 = m_pDoc2;
	const ExtDoc_t * pDotDoc = m_pDotDoc;

	bool bNeedDoc1Hits = false;
	bool bNeedDoc2Hits = false;
	while ( iDoc<MAX_BLOCK_DOCS-1 )
	{
		// fetch more candidate docs, if needed
		if ( !HasDocs(pDoc1) )
		{
			if ( HasDocs(pDoc2)  )
				m_pArg1->HintRowID ( pDoc2->m_tRowID );

			pDoc1 = m_pArg1->GetDocsChunk();
			if ( !HasDocs(pDoc1) )
				break;

			bNeedDoc1Hits = true;
		}

		if ( !HasDocs(pDoc2) )
		{
			if ( HasDocs(pDoc1)  )
				m_pArg2->HintRowID ( pDoc1->m_tRowID );

			pDoc2 = m_pArg2->GetDocsChunk();
			if ( !HasDocs(pDoc2) )
				break;

			bNeedDoc2Hits = true;
		}

		// find next candidate match
		while ( pDoc1->m_tRowID!=pDoc2->m_tRowID && HasDocs(pDoc1) && HasDocs(pDoc2) )
		{
			while ( pDoc1->m_tRowID < pDoc2->m_tRowID && HasDocs(pDoc2) )
				pDoc1++;
			while ( pDoc1->m_tRowID > pDoc2->m_tRowID && HasDocs(pDoc1) )
				pDoc2++;
		}

		// got our candidate that matches AND?
		RowID_t tRowID = pDoc1->m_tRowID;
		if ( !HasDocs(pDoc1) || !HasDocs(pDoc2) )
			continue;

		// yes, now fetch more dots docs, if needed
		// note how NULL is accepted here, "A and B but no dots" case is valid!
		if ( !HasDocs(pDotDoc) )
		{
			m_pDot->HintRowID(tRowID);
			pDotDoc = m_pDotDocs = m_pDot->GetDocsChunk();
			m_bNeedDotHits = true;
		}

		// skip preceding docs
		while ( pDotDoc && pDotDoc->m_tRowID < tRowID )
		{
			while ( pDotDoc->m_tRowID < tRowID )
				pDotDoc++;

			if ( !HasDocs(pDotDoc) )
			{
				pDotDoc = m_pDotDocs = m_pDot->GetDocsChunk();
				m_bNeedDotHits = true;
			}
		}

		// we will need document hits on both routes below
		if ( bNeedDoc1Hits )
		{
			pHit1 = m_pArg1->GetHits(pDoc1);
			bNeedDoc1Hits = false;
		}

		while ( pHit1->m_tRowID < tRowID )
			pHit1++;

		if ( bNeedDoc2Hits )
		{
			pHit2 = m_pArg2->GetHits(pDoc2);
			bNeedDoc2Hits = false;
		}

		while ( pHit2->m_tRowID < tRowID )
			pHit2++;

		assert ( pHit1->m_tRowID==tRowID );
		assert ( pHit2->m_tRowID==tRowID );

		DWORD uSentenceEnd = 0;
		if ( !pDotDoc || pDotDoc->m_tRowID!=tRowID )
		{
			// no dots in current document?
			// just copy all hits until next document
			uSentenceEnd = UINT_MAX;

		} else
		{
			// got both hits and dots
			// rewind to relevant dots hits, then do sentence boundary detection
			if ( m_bNeedDotHits )
			{
				pDotHit = m_pDot->GetHits ( pDotDoc );
				m_bNeedDotHits = false;
			}

			while ( pDotHit->m_tRowID < tRowID )
				pDotHit++;
		}

		// do those hits
		FilterHits ( pDoc1, pDoc2, pHit1, pHit2, pDotHit, uSentenceEnd, tRowID, iDoc );

		// all hits copied; do the next candidate
		pDoc1++;
		pDoc2++;
	}

	m_pDoc1 = pDoc1;
	m_pDoc2 = pDoc2;
	m_pDotDoc = pDotDoc;
	m_pHit1 = pHit1;
	m_pHit2 = pHit2;
	m_pDotHit = pDotHit;

	return ReturnDocsChunk ( iDoc, "unit" );
}

template<bool ROWID_LIMITS>
void ExtUnit_T<ROWID_LIMITS>::CollectHits ( const ExtDoc_t * pDocs )
{
	CopyMatchingHits ( m_dHits, pDocs );
	PrintHitsChunk ( m_dHits.GetLength(), m_iAtomPos, m_dHits.Begin(), this );
}

//////////////////////////////////////////////////////////////////////////

ExtNotNear_c::ExtNotNear_c ( ExtNode_i * pMust, ExtNode_i * pNot, int iDist )
	: ExtTwofer_c ( pMust, pNot )
	, m_iDist ( iDist )
{
	m_sNodeName.SetSprintf ( "NOTNEAR/%d", m_iDist );

	// need hits from both nodes
	pMust->SetCollectHits();
	pNot->SetCollectHits();
}


void ExtNotNear_c::ResetNode ( const ISphQwordSetup & tSetup )
{
	ExtTwofer_c::ResetNode ( tSetup );
	BufferedNode_c::Reset();
	m_pHitL = nullptr;
	m_pHitR = nullptr;
}


void ExtNotNear_c::DebugDump ( int iLevel )
{
	DebugDumpT ( "ExtNotNear_c", iLevel );
}

bool ExtNotNear_c::FilterHits ( RowID_t tRowID, const ExtHit_t * & pMust, const ExtHit_t * & pNot )
{
	assert ( pMust && pNot && HasHits ( pMust ) && HasHits ( pNot ) );

	const int iWasHits = m_dMyHits.GetLength();
	
	while ( pMust->m_tRowID==tRowID )
	{
		DWORD uMustField = HITMAN::GetField ( pMust->m_uHitpos );
		DWORD uMustPos = HITMAN::GetPosWithField ( pMust->m_uHitpos ); 
		
		// pNot sliding window start pos
		//( notEnd + dist ) < mustStart means Not very far left and safe to move
		while ( pNot->m_tRowID==tRowID )
		{
			DWORD uNotField = HITMAN::GetField ( pNot->m_uHitpos );
			if ( uNotField<uMustField ) 
			{
				pNot++;
				continue;
			}
			
			if ( uNotField>uMustField )
				break;

			DWORD uNotPos = HITMAN::GetPosWithField ( pNot->m_uHitpos );
			
			// ( notEnd + dist ) < mustStart
			if ( ( uNotPos + pNot->m_uMatchlen - 1 + m_iDist )<uMustPos )
			{
				pNot++;
				continue;
			}

			// pNot is inside backward traking
			break;
		}

		bool bWindowHit = false;
		const ExtHit_t * pScan = pNot;
		while ( pScan->m_tRowID==tRowID )
		{
			DWORD uScanField = HITMAN::GetField ( pScan->m_uHitpos );
			
			if ( uScanField>uMustField )
				break;

			if ( uScanField<uMustField )
			{
				pScan++;
				continue;
			}

			DWORD uScanPos = HITMAN::GetPosWithField ( pScan->m_uHitpos );
			// ( mustEnd + dist ) < scanStart
			if ( ( uMustPos + pMust->m_uMatchlen - 1 + m_iDist )<uScanPos )
				break; 

			bWindowHit = true;
			break;
		}

		if ( !bWindowHit )
			m_dMyHits.Add ( *pMust );

		pMust++;
	}

	return ( iWasHits<m_dMyHits.GetLength() );
}

const ExtDoc_t * ExtNotNear_c::GetDocsChunk()
{
	const ExtDoc_t * pDocL = m_pDocL;
	const ExtDoc_t * pDocR = m_pDocR;
	const ExtHit_t * pHitL = m_pHitL;
	const ExtHit_t * pHitR = m_pHitR;

	int iDoc = 0;
	bool bRightEmpty = false;

	while ( iDoc<MAX_BLOCK_DOCS-1 )
	{
		if ( !WarmupDocs ( pDocL, pHitL, m_pLeft.get() ) )
			break;
		
		if ( !bRightEmpty )
		{
			if ( HasDocs(pDocL) )
				m_pRight->HintRowID ( pDocL->m_tRowID );

			if ( !WarmupDocs ( pDocR, pHitR, m_pRight.get() ) )
			{
				if ( TimeExceeded() )
					break;

				bRightEmpty = true;
			}
		}

		RowID_t tNotRowID = ( bRightEmpty ? INVALID_ROWID : pDocR->m_tRowID );

		// copy none matched from MUST
		while ( pDocL->m_tRowID < tNotRowID && iDoc<MAX_BLOCK_DOCS-1 )
		{
			m_dDocs[iDoc++] = *pDocL;

			while ( pHitL->m_tRowID<pDocL->m_tRowID )
				pHitL++;

			while ( pHitL->m_tRowID==pDocL->m_tRowID )
				m_dMyHits.Add ( *pHitL++ );

			pDocL++;
		}

		if ( !HasDocs(pDocL) || iDoc==MAX_BLOCK_DOCS-1 )
			continue;

		if ( bRightEmpty )
			continue;

		// skip NOT until min accepted id
		while ( pDocR->m_tRowID<pDocL->m_tRowID ) pDocR++;
		while ( pHitR->m_tRowID<pDocR->m_tRowID ) pHitR++;
		if ( !HasHits(pHitR) || pDocL->m_tRowID!=pDocR->m_tRowID )
			continue;

		// filter must with not
		assert ( HasDocs(pDocL) );
		assert ( pDocL->m_tRowID==pDocR->m_tRowID );
		assert ( pDocL->m_tRowID==pHitL->m_tRowID && pDocL->m_tRowID==pHitR->m_tRowID );

		bool bMatched = FilterHits ( pDocL->m_tRowID, pHitL, pHitR );
		bMatched |= pHitL->m_tRowID==pDocL->m_tRowID;

		// copy MUST tail hits
		while ( pHitL->m_tRowID==pDocL->m_tRowID )
			m_dMyHits.Add ( *pHitL++ );

		if ( bMatched )
			m_dDocs[iDoc++] = *pDocL;

		pDocL++;
		pDocR++;

		if ( HasDocs(pDocL) )
		{
			while ( pHitL->m_tRowID<pDocL->m_tRowID )
				pHitL++;
		}

		if ( HasDocs(pDocR) )
		{
			while ( pHitR->m_tRowID<pDocR->m_tRowID )
				pHitR++;
		}
	}

	m_pDocL = pDocL;
	m_pDocR = pDocR;
	m_pHitL = pHitL;
	m_pHitR = pHitR;

	return ReturnDocsChunk ( iDoc, "notnear" );
}


void ExtNotNear_c::CollectHits ( const ExtDoc_t * pDocs )
{
	CopyMatchingHits ( m_dHits, pDocs );
	PrintHitsChunk ( m_dHits.GetLength(), m_iAtomPos, m_dHits.Begin(), this );
}


//////////////////////////////////////////////////////////////////////////
// INTRA-BATCH CACHING
//////////////////////////////////////////////////////////////////////////

/// container that does intra-batch query-sub-tree caching
/// actually carries the cached data, NOT to be recreated frequently (see thin wrapper below)
class NodeCacheContainer_c
{
	friend class ExtNodeCached_c;
	friend class CSphQueryNodeCache;

public:
	void						Release();
	ExtNode_i *					CreateCachedWrapper ( ExtNode_i* pChild, const XQNode_t * pRawChild, const ISphQwordSetup & tSetup );

private:
	int							m_iRefCount {1};
	bool						m_bStateOk {true};
	const ISphQwordSetup *		m_pSetup {nullptr};

	CSphVector<ExtDoc_t>		m_dDocs;
	CSphVector<ExtHit_t>		m_dHits;
	int							m_iAtomPos {0}; // minimal position from original donor, used for shifting

	CSphQueryNodeCache *		m_pNodeCache {nullptr};

	bool						WarmupCache ( ExtNode_i * pChild, int iQWords );
	void						Invalidate();
};


/// cached node wrapper to be injected into actual search trees
/// (special container actually carries all the data and does the work, see below)
class ExtNodeCached_c : public ExtNode_c
{
	friend class NodeCacheContainer_c;

public:
						~ExtNodeCached_c() override;

	void				ResetNode ( const ISphQwordSetup & tSetup ) override;
	void				HintRowID ( RowID_t tRowID ) override {}
	const ExtDoc_t *	GetDocsChunk() override;
	void				CollectHits ( const ExtDoc_t * pMatched ) override;
	int					GetQwords ( ExtQwordsHash_t & hQwords ) override;
	void				SetQwordsIDF ( const ExtQwordsHash_t & hQwords ) override;
	void				GetTerms ( const ExtQwordsHash_t & hQwords, CSphVector<TermPos_t> & dTermDupes ) const override;
	bool				GotHitless () override;
	uint64_t			GetWordID() const override;
	void				SetCollectHits() override;
	NodeEstimate_t		Estimate ( int64_t iTotalDocs ) const override { return { 0.0f, 0, 0 }; }
	void				SetRowidBoundaries ( const RowIdBoundaries_t & tBoundaries ) override;

private:
	NodeCacheContainer_c * m_pNode;
	const ExtDoc_t *	m_pHitDoc;			///< points to entry in m_dDocs which GetHitsChunk() currently emits hits for
	QueryExecution_c *	m_pExecution = nullptr;
	int					m_iHitIndex;		///< store the current position in m_Hits for GetHitsChunk()
	int					m_iDocIndex;		///< store the current position in m_Docs for GetDocsChunk()
	ExtNode_i *			m_pChild;			///< pointer to donor for the sake of AtomPos procession
	int					m_iQwords;			///< number of tokens in parent query


						// creation possible ONLY via NodeCacheContainer_c
						ExtNodeCached_c ( NodeCacheContainer_c * pNode, ExtNode_i * pChild, const ISphQwordSetup & tSetup );

	void				StepForwardToHitsFor ( RowID_t tRowID );
	bool				RewindDocs ( const ExtDoc_t * & pDoc, const ExtDoc_t * & pMatched );
};

//////////////////////////////////////////////////////////////////////////

void NodeCacheContainer_c::Release()
{
	if ( --m_iRefCount<=0 )
		Invalidate();
}


ExtNode_i * NodeCacheContainer_c::CreateCachedWrapper ( ExtNode_i * pChild, const XQNode_t * pRawChild, const ISphQwordSetup & tSetup )
{
	if ( !m_bStateOk )
		return pChild;

	// wow! we have a virgin!
	if ( !m_dDocs.GetLength() )
	{
		m_iRefCount = pRawChild->GetCount();
		m_pSetup = &tSetup;
	}
	return new ExtNodeCached_c ( this, pChild, tSetup );
}


bool NodeCacheContainer_c::WarmupCache ( ExtNode_i * pChild, int iQwords )
{
	assert ( pChild );
	assert ( m_pSetup );

	// Cached subtrees may also serve consumers that need every occurrence.
	pChild->SetCollectHits();

	m_iAtomPos = pChild->GetAtomPos();
	const ExtDoc_t * pChunk = pChild->GetDocsChunk();

	while ( pChunk )
	{
		const ExtDoc_t * pChunkHits = pChunk;
		bool iHasDocs = false;
		for ( ; HasDocs(pChunk); pChunk++ )
		{
			m_dDocs.Add ( *pChunk );
			// exclude number or Qwords from FIDF
			m_dDocs.Last().m_fTFIDF *= iQwords;
			m_pNodeCache->m_iMaxCachedDocs--;
			iHasDocs = true;
		}

		if ( iHasDocs )
		{
			const ExtHit_t * pHit = pChild->GetHits(pChunkHits);
			while (	HasHits(pHit) )
			{
				m_dHits.Add ( *pHit++ );
				m_pNodeCache->m_iMaxCachedHits--;
			}
		}

		// too many values, stop caching
		if ( m_pNodeCache->m_iMaxCachedDocs<0 || m_pNodeCache->m_iMaxCachedHits<0 )
		{
			Invalidate ();
			pChild->Reset ( *m_pSetup );
			m_pSetup = NULL;
			return false;
		}
		pChunk = pChild->GetDocsChunk();
	}

	m_dDocs.Add().m_tRowID = INVALID_ROWID;
	m_dHits.Add().m_tRowID = INVALID_ROWID;
	pChild->Reset ( *m_pSetup );
	m_pSetup = NULL;
	return true;
}


void NodeCacheContainer_c::Invalidate()
{
	m_pNodeCache->m_iMaxCachedDocs += m_dDocs.GetLength();
	m_pNodeCache->m_iMaxCachedHits += m_dDocs.GetLength();
	m_dDocs.Reset();
	m_dHits.Reset();
	m_bStateOk = false;
}

//////////////////////////////////////////////////////////////////////////

ExtNodeCached_c::~ExtNodeCached_c ()
{
	SafeDelete ( m_pChild );
	SafeRelease ( m_pNode );
}


void ExtNodeCached_c::ResetNode ( const ISphQwordSetup & tSetup )
{
	if ( m_pChild )
		m_pChild->Reset ( tSetup );

	m_iHitIndex = 0;
	m_iDocIndex = 0;
	m_pHitDoc = NULL;
	SetMaxTimeout ( tSetup.m_iMaxTimer );
	m_pExecution = &tSetup.m_tExecution;
}


int ExtNodeCached_c::GetQwords ( ExtQwordsHash_t & hQwords )
{
	if ( !m_pChild )
		return -1;

	int iChildAtom = m_pChild->GetQwords ( hQwords );
	if ( iChildAtom<0 )
		return -1;

	return m_iAtomPos + iChildAtom;
}


void ExtNodeCached_c::SetQwordsIDF ( const ExtQwordsHash_t & hQwords )
{
	m_iQwords = hQwords.GetLength();
	if ( m_pNode->m_pSetup && m_pChild )
	{
		m_pChild->SetQwordsIDF ( hQwords );
		m_pNode->WarmupCache ( m_pChild, m_iQwords );
	}
}


void ExtNodeCached_c::GetTerms ( const ExtQwordsHash_t & hQwords, CSphVector<TermPos_t> & dTermDupes ) const
{
	if ( m_pChild )
		m_pChild->GetTerms ( hQwords, dTermDupes );
}


bool ExtNodeCached_c::GotHitless ()
{
	if ( m_pChild )
		return m_pChild->GotHitless();

	return false;
}


uint64_t ExtNodeCached_c::GetWordID() const
{
	if ( m_pChild )
		return m_pChild->GetWordID();

	return 0;
}


void ExtNodeCached_c::SetCollectHits()
{
	if ( m_pChild )
		m_pChild->SetCollectHits();
}


void ExtNodeCached_c::SetRowidBoundaries ( const RowIdBoundaries_t & tBoundaries )
{
	if ( m_pChild )
		m_pChild->SetRowidBoundaries(tBoundaries);
}


ExtNodeCached_c::ExtNodeCached_c ( NodeCacheContainer_c * pNode, ExtNode_i * pChild, const ISphQwordSetup & tSetup )
	: ExtNode_c ( tSetup.m_iMaxTimer )
	, m_pNode ( pNode )
	, m_pHitDoc ( NULL )
	, m_pExecution ( &tSetup.m_tExecution )
	, m_iHitIndex ( 0 )
	, m_iDocIndex ( 0 )
	, m_pChild ( pChild )
	, m_iQwords ( 0 )
{
	m_iAtomPos = pChild->GetAtomPos();
}


void ExtNodeCached_c::StepForwardToHitsFor ( RowID_t tRowID )
{
	assert ( m_pNode );
	assert ( m_pNode->m_bStateOk );

	CSphVector<ExtHit_t> & dHits = m_pNode->m_dHits;

	int iEnd = dHits.GetLength()-1;
	if ( m_iHitIndex>=iEnd )
		return;

	if ( dHits[m_iHitIndex].m_tRowID==tRowID )
		return;

	m_iHitIndex = sphBinarySearchFirst ( dHits.Begin(), m_iHitIndex, iEnd, bind ( &ExtHit_t::m_tRowID ),tRowID );
}


const ExtDoc_t * ExtNodeCached_c::GetDocsChunk()
{
	if ( !m_pNode || !m_pChild )
		return NULL;

	if ( !m_pNode->m_bStateOk )
		return m_pChild->GetDocsChunk();

	if ( !m_pExecution->CheckContinue() )
		return nullptr;

	int iDoc = Min ( m_iDocIndex+MAX_BLOCK_DOCS-1, m_pNode->m_dDocs.GetLength()-1 ) - m_iDocIndex;
	memcpy ( &m_dDocs[0], &m_pNode->m_dDocs[m_iDocIndex], sizeof(ExtDoc_t)*iDoc );
	m_iDocIndex += iDoc;

	// funny trick based on the formula of FIDF calculation.
	for ( int i=0; i<iDoc; i++ )
		m_dDocs[i].m_fTFIDF /= m_iQwords;

	return ReturnDocsChunk ( iDoc, "cached" );
}


bool ExtNodeCached_c::RewindDocs ( const ExtDoc_t * & pDoc, const ExtDoc_t * & pMatched )
{
	do
	{
		while ( pDoc->m_tRowID < pMatched->m_tRowID )
			pDoc++;

		if ( !HasDocs(pDoc) )
			return false; // matched docs block is over for me, gimme another one

		while ( pMatched->m_tRowID < pDoc->m_tRowID )
			pMatched++;

		if ( !HasDocs(pMatched) )
			return false; // matched doc block did not yet begin for me, gimme another one
	}
	while ( pDoc->m_tRowID!=pMatched->m_tRowID );

	// setup hitlist reader
	StepForwardToHitsFor ( pDoc->m_tRowID );

	return true;
}


void ExtNodeCached_c::CollectHits ( const ExtDoc_t * pMatched )
{
	if ( !m_pNode || !m_pChild )
		return;

	if ( !m_pNode->m_bStateOk )
	{
		const ExtHit_t * pHit = m_pChild->GetHits(pMatched);
		while ( HasHits(pHit) )
			m_dHits.Add ( *pHit++ );

		return;
	}

	if ( !pMatched )
		return;

	// aim to the right document
	const ExtDoc_t * pDoc = m_pHitDoc;
	m_pHitDoc = NULL;

	if ( !pDoc )
	{
		// find match
		pDoc = m_dDocs;
		RewindDocs ( pDoc, pMatched );
	}

	// hit emission
	while ( true )
	{
		// get next hit
		ExtHit_t & tCachedHit = m_pNode->m_dHits[m_iHitIndex];
		if ( !HasHits(&tCachedHit) )
			break;

		if ( tCachedHit.m_tRowID==pDoc->m_tRowID )
		{
			m_iHitIndex++;
			ExtHit_t & tHit = m_dHits.Add();
			tHit = tCachedHit;
			tHit.m_uQuerypos = (WORD)( tCachedHit.m_uQuerypos + m_iAtomPos - m_pNode->m_iAtomPos );
		}
		else
		{
			// no more hits; get next acceptable document
			pDoc++;
			if ( !RewindDocs ( pDoc, pMatched ) )
			{
				pDoc = nullptr;
				break;
			}

			assert ( pDoc->m_tRowID==pMatched->m_tRowID );

			// setup hitlist reader
			StepForwardToHitsFor ( pDoc->m_tRowID );
		}
	}

	m_pHitDoc = pDoc;
}

//////////////////////////////////////////////////////////////////////////

CSphQueryNodeCache::CSphQueryNodeCache ( int iCells, int iMaxCachedDocs, int iMaxCachedHits )
{
	if ( iCells>0 && iMaxCachedHits>0 && iMaxCachedDocs>0 )
	{
		m_pPool = new NodeCacheContainer_c [ iCells ];
		for ( int i=0; i<iCells; i++ )
			m_pPool[i].m_pNodeCache = this;
	}
	m_iMaxCachedDocs = iMaxCachedDocs / sizeof(ExtDoc_t);
	m_iMaxCachedHits = iMaxCachedHits / sizeof(ExtHit_t);
}

CSphQueryNodeCache::~CSphQueryNodeCache ()
{
	SafeDeleteArray ( m_pPool );
}

ExtNode_i * CSphQueryNodeCache::CreateProxy ( ExtNode_i * pChild, const XQNode_t * pRawChild, const ISphQwordSetup & tSetup )
{
	// TEMPORARILY DISABLED
	return pChild;

/*	if ( m_iMaxCachedDocs<=0 || m_iMaxCachedHits<=0 )
		return pChild;

	assert ( pRawChild );
	return m_pPool [ pRawChild->GetOrder() ].CreateCachedWrapper ( pChild, pRawChild, tSetup );*/
}

//////////////////////////////////////////////////////////////////////////

std::unique_ptr<ExtNode_i> CreatePseudoFTNode ( ExtNode_i * pNode, RowidIterator_i * pIterator )
{
	return std::make_unique<ExtAndRightHits_c> ( new ExtIterator_c(pIterator), pNode );
}

/// Immediately interrupt current operation
void sphInterruptNow()
{
	g_bInterruptNow = true;
}

bool sphInterrupted()
{
	return g_bInterruptNow;
}
