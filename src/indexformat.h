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
#ifndef _indexformat_
#define _indexformat_

#include "sphinxstd.h"
#include "sphinxsearch.h"
#include "datareader.h"
#include "fileutils.h"
#include "indexing_sources/source_stats.h"
#include "dict/dict_entry.h"
#include "dict/infix/infix_builder.h"

const int	DOCLIST_HINT_THRESH = 256;
const DWORD HITLESS_DOC_MASK = 0x7FFFFFFF;
const DWORD	HITLESS_DOC_FLAG = 0x80000000;

#define UnzipWordidBE UnzipOffsetBE

class DiskIndexQwordSetup_c;

/// query word from the searcher's point of view
class DiskIndexQwordTraits_c : public ISphQword
{
public:
	/// tricky bit
	/// m_uHitPosition is always a current position in the .spp file
	/// base ISphQword::m_iHitlistPos carries the inlined hit data when m_iDocs==1
	/// but this one is always a real position, used for delta coding
	SphOffset_t		m_uHitPosition = 0;
	CSphMatch		m_tDoc;			///< current match (partial)

					DiskIndexQwordTraits_c ( bool bUseMini, bool bExcluded );

	void			SetDocReader ( DataReaderFactory_c * pReader, QueryProfile_c * pProfile = nullptr );
	void			SetHitReader ( DataReaderFactory_c * pReader, QueryProfile_c * pProfile = nullptr );
	void			ResetDecoderState();
	bool			WantHitPrefetch() final;
	void			PrefetchHits ( const SphOffset_t * pOffsets, const DWORD * pHits, int iCount ) final;
	virtual bool	Setup ( const DiskIndexQwordSetup_c * pSetup ) = 0;
	virtual void	SetReadErrorTarget ( CSphString * pError ) {}
	virtual const char *	GetReadError() const { return nullptr; }

	// reader positioning for setup, merge and check code; the templated qword routes these to its reader policy
	virtual void		SeekDocReader ( SphOffset_t iPos, int iHint, const BYTE * pSingleton = nullptr )	{ m_rdDoclist->SeekTo ( iPos, iHint ); }
	virtual void		SeekHitReader ( SphOffset_t iPos, int iHint )	{ m_rdHitlist->SeekTo ( iPos, iHint ); }
	virtual SphOffset_t	GetDocReaderPos() const							{ return m_rdDoclist->GetPos(); }
	virtual SphOffset_t	GetHitReaderPos() const							{ return m_rdHitlist->GetPos(); }

protected:
	PrefetchGate_t			m_tHitGate;	// one per term, shared by legacy and block hit readers
	SphOffset_t				m_iDocFileSize = 0;
	FileBlockReaderPtr_c	m_rdDoclist;	///< my doclist accessor; outside code positions it through SeekDocReader/GetDocReaderPos
	FileBlockReaderPtr_c	m_rdHitlist;	///< my hitlist accessor; outside code positions it through SeekHitReader/GetHitReaderPos
	DataReaderFactory_c *	m_pHitFactory = nullptr;	///< the hitlist's factory (owned by the index), for prefetch requests

	// called after SetDocReader/SetHitReader replaced the corresponding reader
	virtual void	OnDocReaderChanged() {}
	virtual void	OnHitReaderChanged() {}

	Hitpos_t		m_uInlinedHit {0};
	DWORD			m_uHitState = 0;
	Hitpos_t		m_iHitPos {EMPTY_HIT};	///< current hit postition, from hitlist

	static const int MINIBUFFER_LEN = 1024;
	BYTE			m_dHitlistBuf[MINIBUFFER_LEN];
	BYTE			m_dDoclistBuf[MINIBUFFER_LEN];

	BYTE *			m_pHitsBuf = nullptr;
	BYTE *			m_pDocsBuf = nullptr;

#ifndef NDEBUG
	bool			m_bHitlistOver = true;
#endif

};


struct CSphWordlistCheckpoint
{
	union
	{
		SphWordID_t		m_uWordID;
		const char *	m_szWord;
	};
	SphOffset_t			m_iWordlistOffset;
};


int DoclistHintUnpack ( DWORD uDocs, BYTE uHint );


// dictionary header
struct DictHeader_t
{
	int64_t			m_iDictCheckpoints = 0;			///< how many dict checkpoints (keyword blocks) are there
	SphOffset_t		m_iDictCheckpointsOffset = 0;	///< dict checkpoints file position

	int				m_iInfixCodepointBytes = 0;		///< max bytes per infix codepoint (0 means no infixes)
	int64_t			m_iInfixBlocksOffset = 0;		///< infix blocks file position (stored as unsigned 32bit int as keywords dictionary is pretty small)
	int64_t			m_iInfixBlocksWordsSize = 0;	///< infix checkpoints size
};


class CheckpointReader_c;

// FIXME: eliminate this, move it to proper dict impls
class CWordlist : public ISphWordlist, public DictHeader_t, public ISphWordlistSuggest
{
public:
	// !COMMIT slow data
	CSphMappedBuffer<BYTE>						m_tBuf;					///< my cache
	CSphFixedVector<CSphWordlistCheckpoint>		m_dCheckpoints {0};		///< checkpoint offsets


										~CWordlist () override;

	void								Reset();
	bool								Preread ( const CSphString & sName, DictFormat_e eDictFormat, int iSkiplistBlockSize, bool bMultiHitSingletons, CSphString & sError );

	const CSphWordlistCheckpoint *		FindCheckpointCrc ( SphWordID_t iWordID ) const;
	const CSphWordlistCheckpoint *		FindCheckpointWrd ( const char * sWord, int iWordLen, bool bStarMode ) const;
	bool								GetWord ( const BYTE * pBuf, SphWordID_t iWordID, DictEntry_t & tWord ) const;

	const BYTE *						AcquireDict ( const CSphWordlistCheckpoint * pCheckpoint ) const;
	void								GetPrefixedWords ( const char * sSubstring, int iSubLen, const char * sWildcard, Args_t & tArgs ) const override;
	void								GetInfixedWords ( const char * sSubstring, int iSubLen, const char * sWildcard, Args_t & tArgs ) const override;
	void								ScanRegexWords ( const VecTraits_T<RegexTerm_t> & dTerms, const ISphWordlist::Args_t & tArgs, const VecExpandConv_t & dConverters ) const override;

	void								SuffixGetChekpoints ( const SuggestResult_t & tRes, const char * sSuffix, int iLen, CSphVector<DWORD> & dCheckpoints ) const override;
	void								SetCheckpoint ( SuggestResult_t & tRes, DWORD iCP ) const override;
	bool								ReadNextWord ( SuggestResult_t & tRes, DictWord_t & tWord ) const override;
	SphOffset_t							GetWordsEnd() const { return m_iWordsEnd; }

	void								DebugPopulateCheckpoints();

private:
	bool m_bMultiHitSingletons = false;
	bool								m_bWordDict = false;
	DictFormat_e						m_eDictFormat = DictFormat_e::CRC;
	CSphVector<InfixBlock_t>			m_dInfixBlocks {0};
	CSphFixedVector<BYTE>				m_dWords {0};		///< arena for checkpoint's words
	BYTE *								m_pInfixBlocksWords = nullptr;	///< arena for infix checkpoint's words
	int									m_iSkiplistBlockSize {0};

	SphOffset_t							m_iWordsEnd = 0;		///< end of wordlist
	CheckpointReader_c *				m_pCpReader = nullptr;
};


class ISphKeywordsBlockReader : public DictEntry_t
{
public:
	virtual			~ISphKeywordsBlockReader() = default;

	virtual void	Reset ( const BYTE * pBuf ) = 0;
	virtual bool	UnpackWord() = 0;

	const char *	GetWord() const			{ return (const char*)m_szKeyword; }
	int				GetWordLen() const		{ return m_iLen; }

protected:
					ISphKeywordsBlockReader ( int iSkiplistBlockSize, bool bMultiHitSingletons )
						: m_iSkiplistBlockSize ( iSkiplistBlockSize )
						, m_bMultiHitSingletons ( bMultiHitSingletons )
					{}

	void			ReadPosting();

	const BYTE *	m_pBuf = nullptr;
	int				m_iLen = 0;
	int				m_iSkiplistBlockSize = 0;
	bool			m_bMultiHitSingletons;
};

std::unique_ptr<ISphKeywordsBlockReader> CreateKeywordsBlockReader ( const BYTE * pBuf, int iSkiplistBlockSize, DictFormat_e eDictFormat, bool bMultiHitSingletons );

// header of a disk index or chunk
struct BuildHeader_t : public CSphSourceStats, public DictHeader_t
{
	BuildHeader_t() = default;

	DWORD			m_uFormatVersion = 0;	// version to stamp into the header; 0 = current INDEX_FORMAT_VERSION
	explicit BuildHeader_t ( const CSphSourceStats & tStat )
	{
		m_iTotalDocuments = tStat.m_iTotalDocuments;
		m_iTotalBytes = tStat.m_iTotalBytes;
	}

	int64_t				m_iDocinfo {0};
	int64_t				m_iDocinfoIndex {0};
	int64_t				m_iMinMaxIndex {0};
};

struct WriteHeader_t
{
	const CSphIndexSettings *	m_pSettings;
	const CSphSchema * 			m_pSchema;
	TokenizerRefPtr_c			m_pTokenizer;
	DictRefPtr_c				m_pDict;
	const ISphFieldFilter *		m_pFieldFilter;
	const int64_t *				m_pFieldLens;
	const SIContainer_c *		m_pSI = nullptr;
};

void IndexWriteHeader ( const BuildHeader_t & tBuildHeader, const WriteHeader_t & tWriteHeader, JsonEscapedBuilder& sJson, bool bForceWordDict, bool SkipEmbeddDict=false );

#endif // _indexformat_
