//
// Copyright (c) 2001-2016, Andrew Aksyonoff
// Copyright (c) 2008-2016, Sphinx Technologies Inc
// All rights reserved
//
// This program is free software; you can redistribute it and/or modify
// it under the terms of the GNU General Public License. You should have
// received a copy of the GPL license along with this program; if you
// did not, you can find it at http://www.gnu.org/
//

#ifndef _searchnode_
#define _searchnode_

#include "sphinxquery/sphinxquery.h"
#include "postingwindow.h"

#include <optional>


enum
{
	MAX_BLOCK_DOCS = 32
};

/// query debugging printouts
#define QDEBUG 0

struct TermPos_t
{
	WORD m_uQueryPos;
	WORD m_uAtomPos;
};

/// word in the query
struct ExtQword_t
{
	CSphString	m_sWord;		///< word
	CSphString	m_sDictWord;	///< word as processed by dict
	int			m_iDocs;		///< matching documents
	int			m_iHits;		///< matching hits
	float		m_fIDF;			///< IDF value
	float		m_fBoost;		///< IDF multiplier
	int			m_iQueryPos;	///< position in the query
	bool		m_bExpanded;	///< added by prefix expansion
	bool		m_bExcluded;	///< excluded by the query (eg. bb in (aa AND NOT bb))
};


struct QwordsHash_fn
{
	static inline int Hash ( const CSphString & sKey )
	{
		return sphCRC32 ( sKey.cstr() );
	}
};


/// query words set
using ExtQwordsHash_t = CSphOrderedHash<ExtQword_t, CSphString, QwordsHash_fn, 256>;

struct ExtHit_t;
struct ExtDoc_t;
struct RowIdBoundaries_t;

// An aligned row ID window for counting or producing unranked document chunks.
// A single contributing clause may return sorted, unique row batches instead of
// constructing a bitmap. Several batches may share a base; a base never mixes
// row batches and bitmaps. Storage is owned by the producer until NextWindow or
// Reset; hints, bounds changes and CheckContinue must preserve returned storage.
struct CountWindow_t
{
	static constexpr int ROWS = MatchWindow_t::ROWS;
	static constexpr int WORDS = ROWS/32;

	RowID_t			m_tBase = 0;
	DWORD			m_dBits[WORDS] = {};
	const RowID_t *	m_pRows = nullptr; // non-null: use rows; bitmap is undefined
	int				m_iRows = 0;
};

class CountWindowIterator_i
{
public:
	virtual ~CountWindowIterator_i() = default;
	// Mutable until the next call; null means EOF (or interruption).
	virtual CountWindow_t * NextWindow() = 0;
	// Also checked while an adapter drains an already produced window.
	virtual bool CheckContinue() = 0;
	virtual const char * GetName() const { return "WindowOrCount"; }
};

class ExtNode_i;

// Native positional operations available on a conjunction for the current segment.
struct PositionalMatcher_t
{
	using Next_fn = int (*) ( ExtNode_i * pNode, ExtDoc_t * pMatches, int iMaxGap );
	using FillOr_fn = MatchWindowResult_t (*) ( ExtNode_i * pNode, const MatchWindow_t & tWindow, DWORD * pBits, ExtDoc_t * pNext, const PostingWindowContext_c & tContext );
	using Probe_fn = std::optional<MatchProbeResult_t> (*) ( ExtNode_i * pNode, RowID_t tRow );

	Next_fn		m_fnNext = nullptr;		// Produce a batch of verified phrase or proximity matches.
	Probe_fn	m_fnProbe = nullptr;	// Verify an exact phrase at one candidate row.
	FillOr_fn	m_fnFillOr = nullptr;	// Set verified phrase bits and retain the next batch of matches.
};


// Lifecycle and metadata shared by document and window producers.
class QueryNode_i
{
public:
	virtual						~QueryNode_i() = default;

	// A node may expose both documents and windows. Use one traversal until Reset.
	// Capabilities describe this node, never an unfiltered descendant.
	// Attach a borrowed candidate prefilter before iteration starts.
	virtual bool				SetCandidateFilter ( PostingCandidateFilter_c * ) { return false; }
	virtual ExtNode_i *			GetDocsNode() { return nullptr; }
	virtual CountWindowIterator_i * GetCountWindows() { return nullptr; }

	virtual void				Reset ( const ISphQwordSetup & tSetup ) = 0;
	virtual void				HintRowID ( RowID_t tRowID ) = 0;

	virtual int					GetQwords ( ExtQwordsHash_t & hQwords ) = 0;
	virtual void				SetQwordsIDF ( const ExtQwordsHash_t & hQwords ) = 0;
	virtual void				GetTerms ( const ExtQwordsHash_t & hQwords, CSphVector<TermPos_t> & dTermDupes ) const = 0;
	virtual bool				GotHitless () = 0;
	virtual int					GetDocsCount() const { return INT_MAX; }
	virtual int					GetHitsCount() const { return 0; }
	virtual uint64_t			GetWordID () const = 0;			///< for now, only used for duplicate keyword checks in quorum operator
	virtual void 				SetAtomPos ( int iPos ) = 0;
	virtual int					GetAtomPos() const = 0;
	virtual NodeEstimate_t		Estimate ( int64_t iTotalDocs ) const = 0;
	virtual void				SetRowidBoundaries ( const RowIdBoundaries_t & tBoundaries ) = 0;

	virtual void				DebugDump ( int iLevel ) = 0;
	virtual bool				TimeExceeded() const = 0;
	virtual int64_t				GetMaxTimeout() const = 0;
};

// Operations a node can perform directly, without adapting its own document batches.
struct MatchCapabilities_t
{
	bool	m_bNativeFill = false;	// populate a membership bitmap
	bool	m_bNativeProbe = false;	// test an individual row
	bool	m_bNativeRows = false;	// read a batch of matching row IDs
};

// Search nodes supply documents and hits or answer membership requests from their parent.
class ExtNode_i : public QueryNode_i, public MatchWindow_c
{
public:
	static ExtNode_i *			Create ( const XQNode_t * pNode, const ISphQwordSetup & tSetup, bool bUseBM25, const RowIdBoundaries_t * pBoundaries );
	static ExtNode_i *			Create ( const XQKeyword_t & tWord, const XQNode_t * pNode, const ISphQwordSetup & tSetup, bool bUseBM25 );
	static ExtNode_i *			Create ( ISphQword * pQword, const XQNode_t * pNode, const ISphQwordSetup & tSetup, bool bUseBM25 );
	static ExtNode_i *			Create ( const XQKeyword_t & tWord, const ISphQwordSetup & tSetup, DictRefPtr_c pZonesDict, bool bUseBM25 );

	ExtNode_i *					GetDocsNode() final { return this; }

	void						Reset ( const ISphQwordSetup & tSetup ) final;

	// Inspect the intended traversal before binding, without opening a cursor or reading postings.
	virtual MatchCapabilities_t	GetMatchCapabilities ( const PostingWindowContext_c & ) const { return {}; }

	// Bind once before using the membership operations below. Reset before switching to documents.
	// If a child declines, discard or reset the whole plan before trying another traversal.
	bool						BindWindow ( const PostingWindowContext_c & tContext );
	MatchWindowResult_t			AdvanceTo ( RowID_t tMin ) final { return m_pMembership->AdvanceTo(tMin); }
	MatchProbeResult_t			Probe ( RowID_t tRow ) final { return m_pMembership->Probe(tRow); }
	MatchWindowResult_t			FillOr ( const MatchWindow_t & tWindow, DWORD * pBits ) final { return m_pMembership->FillOr ( tWindow, pBits ); }
	MatchWindowResult_t			FillAnd ( const MatchWindow_t & tWindow, DWORD * pBits ) final { return m_pMembership->FillAnd ( tWindow, pBits ); }
	MatchWindowResult_t			FillAndNot ( const MatchWindow_t & tWindow, DWORD * pBits ) final { return m_pMembership->FillAndNot ( tWindow, pBits ); }
	MatchWindowResult_t			ReadRows ( const MatchWindow_t & tWindow, RowID_t * pRows, int iCapacity ) final { return m_pMembership->ReadRows ( tWindow, pRows, iCapacity ); }

	virtual const ExtDoc_t *	GetDocsChunk() = 0;
	virtual bool				WasStopped() const { return false; }	// document production stopped before EOF
	virtual const ExtHit_t *	GetHits ( const ExtDoc_t * pDocs ) = 0;
	virtual void				SetCollectHits() {}
	virtual PositionalMatcher_t	GetPositionalMatcher ( bool bProximity ) const { return {}; }

protected:
	void						ReleaseWindow() { m_pMembership.reset(); }
	virtual void				ResetNode ( const ISphQwordSetup & tSetup ) = 0;
	virtual std::unique_ptr<MatchWindow_c> CreateMembershipCursor ( const PostingWindowContext_c & tContext );

private:
	std::unique_ptr<MatchWindow_c> m_pMembership;
};

// Count/membership-only producer; no document or hit iteration interface.
class WindowNode_i : public QueryNode_i, public CountWindowIterator_i
{
public:
	CountWindowIterator_i *		GetCountWindows() final { return this; }
};

class WindowDocsAdapter_i : public ExtNode_i
{
public:
	// Recover the source after Reset and detaching the adapter from its consumer.
	// Does not rewind a partially consumed window; invalidates adapter buffers.
	virtual std::unique_ptr<QueryNode_i> ReleaseSource() = 0;

private:
	std::unique_ptr<MatchWindow_c> CreateMembershipCursor ( const PostingWindowContext_c & ) final { return nullptr; }
};

// Caller must guarantee disk qwords and a membership-only consumer (ranker=none).
WindowNode_i * CreateWindowTermCountNode ( const XQNode_t * pNode, const ISphQwordSetup & tSetup, const RowIdBoundaries_t * pBounds );
WindowNode_i * CreateWindowOrCountNode ( const XQNode_t * pNode, const ISphQwordSetup & tSetup, const RowIdBoundaries_t * pBounds );
ExtNode_i * CreateMixedOrNode ( const XQNode_t * pNode, const ISphQwordSetup & tSetup, const RowIdBoundaries_t * pBounds, bool bCountOnly );
WindowNode_i * CreateMixedAndNode ( const XQNode_t * pNode, const ISphQwordSetup & tSetup, const RowIdBoundaries_t * pBounds );
WindowNode_i * CreateWindowAndCountNode ( const XQNode_t * pNode, const ISphQwordSetup & tSetup, const RowIdBoundaries_t * pBounds );
WindowNode_i * CreateWindowQuorumCountNode ( const XQNode_t * pNode, const ISphQwordSetup & tSetup, const RowIdBoundaries_t * pBounds );

// Takes exclusive ownership of a window-only source; exposes no window capability.
std::unique_ptr<WindowDocsAdapter_i> CreateWindowDocsAdapter ( std::unique_ptr<QueryNode_i> pSource );

class RowidIterator_i;
std::unique_ptr<ExtNode_i> CreatePseudoFTNode ( ExtNode_i * pNode, RowidIterator_i * pIterator );

class NodeCacheContainer_c;

/// intra-batch node cache
class CSphQueryNodeCache
{
	friend class NodeCacheContainer_c;

public:
									CSphQueryNodeCache ( int iCells, int MaxCachedDocs, int MaxCachedHits );
									~CSphQueryNodeCache();

	ExtNode_i *						CreateProxy ( ExtNode_i * pChild, const XQNode_t * pRawChild, const ISphQwordSetup & tSetup );

protected:
	NodeCacheContainer_c *			m_pPool {nullptr};
	int								m_iMaxCachedDocs {0};
	int								m_iMaxCachedHits {0};
};

#endif // _searchnode_
