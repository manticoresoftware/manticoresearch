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

#include "postings/singleton.h"
#include "indexformat.h"
#include "diskqword.h"

#if WITH_RE2
#include <string>
#include <re2/re2.h>
#endif

// let uDocs be DWORD here to prevent int overflow in case of hitless word (highest bit is 1)
int DoclistHintUnpack ( DWORD uDocs, BYTE uHint )
{
	if ( uDocs<(DWORD)DOCLIST_HINT_THRESH )
		return (int)Min ( 8*(int64_t)uDocs, INT_MAX );
	else
		return (int)Min ( 4*(int64_t)uDocs+( int64_t(uDocs)*uHint/64 ), INT_MAX );
}

static int GetReaderSizeHint ( int64_t iSize )
{
	return ( iSize>0 && iSize<=INT_MAX ) ? (int)iSize : READ_NO_SIZE_HINT;
}

//////////////////////////////////////////////////////////////////////////

DiskIndexQwordTraits_c::DiskIndexQwordTraits_c ( bool bUseMini, bool bExcluded )
{
	m_bExcluded = bExcluded;

	if ( bUseMini )
	{
		m_pDocsBuf = m_dDoclistBuf;
		m_pHitsBuf = m_dHitlistBuf;
	}
}


void DiskIndexQwordTraits_c::SetDocReader ( DataReaderFactory_c * pReader, QueryProfile_c * pProfile )
{
	if ( !pReader )
		return;

	m_iDocFileSize = pReader->GetFilesize();
	m_rdDoclist = pReader->MakeReader ( m_pDocsBuf, MINIBUFFER_LEN, pProfile );
	OnDocReaderChanged();
}


void DiskIndexQwordTraits_c::SetHitReader ( DataReaderFactory_c * pReader, QueryProfile_c * pProfile )
{
	if ( !pReader )
		return;

	m_rdHitlist = pReader->MakeReader ( m_pHitsBuf, MINIBUFFER_LEN, pProfile );
	m_pHitFactory = pReader;
	OnHitReaderChanged();
}


void DiskIndexQwordTraits_c::ResetDecoderState ()
{
	ISphQword::Reset();
	m_uHitPosition = 0;
	m_uInlinedHit = 0;
	m_uHitState = 0;
	m_tDoc.m_tRowID = INVALID_ROWID;
	m_iHitPos = EMPTY_HIT;
}

//////////////////////////////////////////////////////////////////////////

class CheckpointReader_c
{
public:
	const BYTE * ReadEntry ( const BYTE * pBuf, CSphWordlistCheckpoint & tCP ) const
	{
		tCP.m_uWordID = (SphWordID_t)sphUnalignedRead ( *(SphOffset_t *)pBuf );
		pBuf += sizeof(SphOffset_t);

		tCP.m_iWordlistOffset = sphUnalignedRead ( *(SphOffset_t *)pBuf );
		pBuf += sizeof(SphOffset_t);

		return pBuf;
	}

	int GetStride() const { return m_iSrcStride; }

private:
	int m_iSrcStride = 2*sizeof(SphOffset_t);
};



struct MappedCheckpoint_fn : public ISphNoncopyable
{
	const CSphWordlistCheckpoint *	m_pDstStart;
	const BYTE *					m_pSrcStart;
	const CheckpointReader_c *		m_pReader;

	MappedCheckpoint_fn ( const CSphWordlistCheckpoint * pDstStart, const BYTE * pSrcStart, const CheckpointReader_c * pReader )
		: m_pDstStart ( pDstStart )
		, m_pSrcStart ( pSrcStart )
		, m_pReader ( pReader )
	{}

	CSphWordlistCheckpoint operator() ( const CSphWordlistCheckpoint * pCP ) const
	{
		assert ( m_pDstStart<=pCP );
		const BYTE * pCur = ( pCP - m_pDstStart ) * m_pReader->GetStride() + m_pSrcStart;
		CSphWordlistCheckpoint tEntry;
		m_pReader->ReadEntry ( pCur, tEntry );
		return tEntry;
	}
};

//////////////////////////////////////////////////////////////////////////

struct DiskExpandedEntry_t
{
	int		m_iNameOff;
	int		m_iNameLen;
	int		m_iDocs;
	int		m_iHits;
};


struct DiskExpandedPayload_t
{
	int			m_iDocs;
	int			m_iHits;
	uint64_t	m_uDoclistOff;
	int			m_iDoclistHint;
	const BYTE * m_pSingletonPayload;
};


//////////////////////////////////////////////////////////////////////////

struct DictEntryDiskPayload_t : public DictTerm2Expanded_i
{
	DictEntryDiskPayload_t ( bool bPayload, ESphHitless eHitless )
	{
		m_bPayload = bPayload;
		m_eHitless = eHitless;
		if ( bPayload )
			m_dWordPayload.Reserve ( 1000 );

		m_dWordExpand.Reserve ( 1000 );
		m_dWordBuf.Reserve ( 8096 );
	}

	void Add ( const DictEntry_t & tWord, int iWordLen )
	{
		if ( !m_bPayload || !sphIsExpandedPayload ( tWord.m_iDocs, tWord.m_iHits ) ||
			m_eHitless==SPH_HITLESS_ALL || ( m_eHitless==SPH_HITLESS_SOME && ( tWord.m_iDocs & HITLESS_DOC_FLAG )!=0 ) ) // FIXME!!! do we need hitless=some as payloads?
		{
			DiskExpandedEntry_t & tExpand = m_dWordExpand.Add();

			int iOff = m_dWordBuf.GetLength();
			tExpand.m_iNameOff = iOff;
			tExpand.m_iNameLen = iWordLen;
			tExpand.m_iDocs = tWord.m_iDocs;
			tExpand.m_iHits = tWord.m_iHits;
			m_dWordBuf.Resize ( iOff + iWordLen );
			memcpy ( m_dWordBuf.Begin() + iOff, tWord.m_szKeyword, iWordLen );

		} else
		{
			DiskExpandedPayload_t & tExpand = m_dWordPayload.Add();
			tExpand.m_iDocs = tWord.m_iDocs;
			tExpand.m_iHits = tWord.m_iHits;
			tExpand.m_uDoclistOff = tWord.m_iDoclistOffset;
			tExpand.m_iDoclistHint = tWord.m_iDoclistHint;
			tExpand.m_pSingletonPayload = tWord.m_pSingletonPayload;
		}
	}

	void Convert ( ISphWordlist::Args_t & tArgs ) override
	{
		if ( !m_dWordExpand.GetLength() && !m_dWordPayload.GetLength() )
			return;

		int iTotalDocs = 0;
		int iTotalHits = 0;
		if ( m_dWordExpand.GetLength() )
		{
			LimitExpanded ( tArgs.m_iExpansionLimit, m_dWordExpand );

			const BYTE * sBase = m_dWordBuf.Begin();
			ARRAY_FOREACH ( i, m_dWordExpand )
			{
				const DiskExpandedEntry_t & tCur = m_dWordExpand[i];
				int iDocs = tCur.m_iDocs;

				if ( m_eHitless==SPH_HITLESS_SOME )
					iDocs = ( tCur.m_iDocs & HITLESS_DOC_MASK );

				tArgs.AddExpanded ( sBase + tCur.m_iNameOff, tCur.m_iNameLen, iDocs, tCur.m_iHits );

				iTotalDocs += iDocs;
				iTotalHits += tCur.m_iHits;
			}

			tArgs.m_tExpansionStats.m_iTerms += m_dWordExpand.GetLength();
		}

		if ( m_dWordPayload.GetLength() )
		{
			LimitExpanded ( tArgs.m_iExpansionLimit, m_dWordPayload );

			std::unique_ptr<DiskSubstringPayload_t> pPayload ( new DiskSubstringPayload_t ( m_dWordPayload.GetLength() ) );
			// Read physical doclists in file order. Multi-hit dictionary records all share locator 1.
			if ( m_dWordPayload.any_of ( []( const auto & tWord ){ return !tWord.m_pSingletonPayload; } ) )
				sphSort ( m_dWordPayload.Begin(), m_dWordPayload.GetLength(), bind ( &DiskExpandedPayload_t::m_uDoclistOff ) );

			ARRAY_FOREACH ( i, m_dWordPayload )
			{
				const DiskExpandedPayload_t & tCur = m_dWordPayload[i];
				assert ( m_eHitless==SPH_HITLESS_NONE || ( m_eHitless==SPH_HITLESS_SOME && ( tCur.m_iDocs & HITLESS_DOC_FLAG )==0 ) );

				iTotalDocs += tCur.m_iDocs;
				iTotalHits += tCur.m_iHits;
				pPayload->m_dDoclist[i].m_uOff = tCur.m_uDoclistOff;
				pPayload->m_dDoclist[i].m_iLen = tCur.m_iDoclistHint;
				if ( tCur.m_pSingletonPayload )
					pPayload->m_dDoclist[i].SetDictionaryRecord(tCur.m_pSingletonPayload);
			}

			pPayload->m_iTotalDocs = iTotalDocs;
			pPayload->m_iTotalHits = iTotalHits;
			tArgs.m_pPayload = std::move ( pPayload );
			tArgs.m_tExpansionStats.m_iMerged += m_dWordPayload.GetLength();
		}
		tArgs.m_iTotalDocs = iTotalDocs;
		tArgs.m_iTotalHits = iTotalHits;
	}

	// sort expansions by frequency desc
	// clip the less frequent ones if needed, as they are likely misspellings
	template < typename T >
	void LimitExpanded ( int iExpansionLimit, CSphVector<T> & dVec ) const
	{
		if ( !iExpansionLimit || dVec.GetLength()<=iExpansionLimit )
			return;

		sphSort ( dVec.Begin(), dVec.GetLength(), ExpandedOrderDesc_T<T>() );
		dVec.Resize ( iExpansionLimit );
	}

	bool								m_bPayload;
	ESphHitless							m_eHitless;
	CSphVector<DiskExpandedEntry_t>		m_dWordExpand;
	CSphVector<DiskExpandedPayload_t>	m_dWordPayload;
	CSphVector<BYTE>					m_dWordBuf;
};

//////////////////////////////////////////////////////////////////////////

CWordlist::~CWordlist ()
{
	Reset();
}


void CWordlist::Reset ()
{
	m_tBuf.Reset ();
	m_dCheckpoints.Reset ( 0 );
	m_dWords.Reset ( 0 );
	SafeDeleteArray ( m_pInfixBlocksWords );
	SafeDelete ( m_pCpReader );
}


bool CWordlist::Preread ( const CSphString & sName, DictFormat_e eDictFormat, int iSkiplistBlockSize, bool bMultiHitSingletons, CSphString & sError )
{
	assert ( m_iDictCheckpointsOffset>0 );

	m_eDictFormat = eDictFormat;
	m_bMultiHitSingletons = bMultiHitSingletons;
	m_bWordDict = eDictFormat!=DictFormat_e::CRC;
	m_iWordsEnd = m_iDictCheckpointsOffset; // set wordlist end
	m_iSkiplistBlockSize = iSkiplistBlockSize;

	////////////////////////////
	// preload word checkpoints
	////////////////////////////

	////////////////////////////
	// fast path for CRC checkpoints - just maps data and use inplace CP reader
	if ( !m_bWordDict )
	{
		if ( !m_tBuf.Setup ( sName, sError ) )
			return false;

		m_pCpReader = new CheckpointReader_c;
		return true;
	}

	////////////////////////////
	// regular path that loads checkpoints data

	CSphAutoreader tReader;
	if ( !tReader.Open ( sName, sError ) )
		return false;

	int64_t iFileSize = tReader.GetFilesize();

	int64_t iCheckpointOnlySize = iFileSize - m_iDictCheckpointsOffset;
	if ( m_iInfixCodepointBytes && m_iInfixBlocksOffset )
		iCheckpointOnlySize = m_iInfixBlocksOffset - g_sTagInfixBlocks.second - m_iDictCheckpointsOffset;

	if ( m_eDictFormat!=DictFormat_e::KEYWORDS_V2 && iFileSize-m_iDictCheckpointsOffset>=UINT_MAX )
	{
		sError.SetSprintf ( "dictionary meta overflow: meta size=" INT64_FMT ", total size=" INT64_FMT ", meta offset=" INT64_FMT,
			iFileSize-m_iDictCheckpointsOffset, iFileSize, (int64_t)m_iDictCheckpointsOffset );
		return false;
	}

	tReader.SeekTo ( m_iDictCheckpointsOffset, GetReaderSizeHint ( iCheckpointOnlySize ) );

	assert ( m_bWordDict );
	const bool bKeywordsV2 = m_eDictFormat==DictFormat_e::KEYWORDS_V2;
	int64_t iArenaSize = 0;
	if ( bKeywordsV2 )
	{
		iArenaSize = iCheckpointOnlySize - (int64_t)sizeof(SphOffset_t)*m_dCheckpoints.GetLength64();
		assert ( iArenaSize>=0 );
	} else
	{
		int iCheckpointOnlySizeLegacy = (int)iCheckpointOnlySize;
		iArenaSize = iCheckpointOnlySizeLegacy
			- (sizeof(DWORD)+sizeof(SphOffset_t))*m_dCheckpoints.GetLength()
			+ sizeof(BYTE)*m_dCheckpoints.GetLength();
		assert ( iArenaSize>=0 );
	}
	m_dWords.Reset ( iArenaSize );

	int64_t iWordOffset = 0;
	for ( auto & dCheckpoint : m_dCheckpoints )
	{
		dCheckpoint.m_uWordID = iWordOffset;

		const int iLen = bKeywordsV2 ? tReader.UnzipInt() : tReader.GetDword();
		if ( bKeywordsV2 && ( iLen<=0 || iLen>GetKeywordMaxStoredBytes ( m_eDictFormat ) ) )
		{
			sError.SetSprintf ( "invalid keywords_32k checkpoint keyword length %d", iLen );
			return false;
		}

		assert ( iLen>0 );

		int64_t iNextWordOffset = iWordOffset + iLen + 1;
		assert ( iNextWordOffset<=iArenaSize );

		BYTE * pWord = m_dWords.Begin() + iWordOffset;
		tReader.GetBytes ( pWord, iLen );
		pWord[iLen] = '\0';
		iWordOffset = iNextWordOffset;

		dCheckpoint.m_iWordlistOffset = tReader.GetOffset();
	}

	for ( auto & dCheckpoint : m_dCheckpoints )
		dCheckpoint.m_szWord = (const char*)m_dWords.Begin()+dCheckpoint.m_uWordID;

	////////////////////////
	// preload infix blocks
	////////////////////////

	if ( m_iInfixCodepointBytes && m_iInfixBlocksOffset )
	{
		// reading to vector as old version doesn't store total infix words length
		CSphTightVector<BYTE> dInfixWords;
		dInfixWords.Reserve ( m_iInfixBlocksWordsSize );

		tReader.SeekTo ( m_iInfixBlocksOffset, GetReaderSizeHint ( iFileSize-m_iInfixBlocksOffset ) );
		m_dInfixBlocks.Resize ( m_eDictFormat==DictFormat_e::KEYWORDS_V2 ? (int64_t)tReader.UnzipOffset() : (int64_t)tReader.UnzipInt() );
		for ( auto & dInfixBlock : m_dInfixBlocks )
		{
			int iBytes = tReader.UnzipInt();

			int64_t iOff = dInfixWords.GetLength64();
			dInfixBlock.m_iInfixOffset = iOff; /// FIXME! name convention of m_iInfixOffset
			dInfixWords.Resize ( iOff+iBytes+1 );

			tReader.GetBytes ( dInfixWords.Begin()+iOff, iBytes );
			dInfixWords[iOff+iBytes] = '\0';

			dInfixBlock.m_iOffset = m_eDictFormat==DictFormat_e::KEYWORDS_V2 ? (SphOffset_t)tReader.UnzipOffset() : (SphOffset_t)tReader.UnzipInt();
			if ( m_eDictFormat==DictFormat_e::KEYWORDS_V2 && dInfixBlock.m_iOffset < (SphOffset_t)g_sTagInfixEntries.second )
			{
				sError.SetSprintf ( "invalid keywords_32k infix block offset " INT64_FMT, (int64_t)dInfixBlock.m_iOffset );
				return false;
			}
		}

		// fix-up offset to pointer
		m_pInfixBlocksWords = dInfixWords.LeakData();
		ARRAY_FOREACH ( i, m_dInfixBlocks )
			m_dInfixBlocks[i].m_sInfix = (const char *)m_pInfixBlocksWords + m_dInfixBlocks[i].m_iInfixOffset;

		// FIXME!!! store and load that explicitly
		if ( m_dInfixBlocks.GetLength() )
			m_iWordsEnd = m_dInfixBlocks.Begin()->m_iOffset - g_sTagInfixEntries.second;
		else
			m_iWordsEnd -= g_sTagInfixEntries.second;
	}

	if ( tReader.GetErrorFlag() )
	{
		sError = tReader.GetErrorMessage();
		return false;
	}

	tReader.Close();

	// mapping up only wordlist without meta (checkpoints, infixes, etc.)
	return m_tBuf.Setup ( sName, sError );
}


void CWordlist::DebugPopulateCheckpoints()
{
	if ( !m_pCpReader )
		return;

	const BYTE * pCur = m_tBuf.GetReadPtr() + m_iDictCheckpointsOffset;
	ARRAY_FOREACH ( i, m_dCheckpoints )
		pCur = m_pCpReader->ReadEntry ( pCur, m_dCheckpoints[i] );

	SafeDelete(m_pCpReader);
}


const CSphWordlistCheckpoint * CWordlist::FindCheckpointCrc ( SphWordID_t iWordID ) const
{
	if ( m_pCpReader ) // FIXME!!! fall to regular checkpoints after data got read
	{
		MappedCheckpoint_fn tPred ( m_dCheckpoints.Begin(), m_tBuf.GetReadPtr() + m_iDictCheckpointsOffset, m_pCpReader );
		return sphSearchCheckpointCrc( iWordID, m_dCheckpoints, std::move(tPred));
	}

	return sphSearchCheckpointCrc ( iWordID, m_dCheckpoints );
}

const CSphWordlistCheckpoint * CWordlist::FindCheckpointWrd ( const char* sWord, int iWordLen, bool bStarMode ) const
{
	if ( m_pCpReader ) // FIXME!!! fall to regular checkpoints after data got read
	{
		MappedCheckpoint_fn tPred ( m_dCheckpoints.Begin(), m_tBuf.GetReadPtr() + m_iDictCheckpointsOffset, m_pCpReader );
		return sphSearchCheckpointWrd ( sWord, iWordLen, bStarMode, m_dCheckpoints, std::move ( tPred ) );
	}

	return sphSearchCheckpointWrd ( sWord, iWordLen, bStarMode, m_dCheckpoints );
}


bool CWordlist::GetWord ( const BYTE * pBuf, SphWordID_t iWordID, DictEntry_t & tWord ) const
{
	SphWordID_t iLastID = 0;
	SphOffset_t uLastOff = 0;

	while (true)
	{
		// unpack next word ID
		const SphWordID_t iDeltaWord = UnzipWordidBE ( pBuf ); // FIXME! slow with 32bit wordids

		if ( iDeltaWord==0 ) // wordlist chunk is over
			return false;

		iLastID += iDeltaWord;

		// list is sorted, so if there was no match, there's no such word
		if ( iLastID>iWordID )
			return false;

		// unpack next offset
		const SphOffset_t iDeltaOffset = UnzipOffsetBE ( pBuf );
		uLastOff += iDeltaOffset;

		// unpack doc/hit count
		const int iDocs = UnzipIntBE ( pBuf );
		const int iHits = UnzipIntBE ( pBuf );
		SphOffset_t iSkiplistPos = 0;
		const int iLayoutDocs = iDocs & HITLESS_DOC_MASK;
		if ( iLayoutDocs > m_iSkiplistBlockSize )
			iSkiplistPos = UnzipOffsetBE ( pBuf );

		assert ( iDeltaOffset );
		assert ( iDocs );
		assert ( iHits );

		// it matches?!
		if ( iLastID==iWordID )
		{
			UnzipWordidBE ( pBuf ); // might be 0 at checkpoint
			const SphOffset_t iDoclistLen = UnzipOffsetBE ( pBuf );

			tWord.m_iDoclistOffset = uLastOff;
			tWord.m_iDocs = iDocs;
			tWord.m_iHits = iHits;
			tWord.m_iDoclistHint = (int)iDoclistLen;
			tWord.m_iSkiplistOffset = iSkiplistPos;
			return true;
		}
	}
}


const BYTE * CWordlist::AcquireDict ( const CSphWordlistCheckpoint * pCheckpoint ) const
{
	assert ( pCheckpoint );
	assert ( m_dCheckpoints.GetLength() );
	assert ( pCheckpoint>=m_dCheckpoints.Begin() && pCheckpoint<=&m_dCheckpoints.Last() );

	SphOffset_t iOff = pCheckpoint->m_iWordlistOffset;
	if ( m_pCpReader )
	{
		MappedCheckpoint_fn tPred ( m_dCheckpoints.Begin(), m_tBuf.GetReadPtr() + m_iDictCheckpointsOffset, m_pCpReader );
		iOff = tPred ( pCheckpoint ).m_iWordlistOffset;
	}

	assert ( !m_tBuf.IsEmpty() );
	assert ( iOff>0 && iOff<(int64_t)m_tBuf.GetLengthBytes() );

	return m_tBuf.GetReadPtr()+iOff;
}


void CWordlist::GetPrefixedWords ( const char * sSubstring, int iSubLen, const char * sWildcard, Args_t & tArgs ) const
{
	assert ( sSubstring && *sSubstring && iSubLen>0 );

	// empty index?
	if ( !m_dCheckpoints.GetLength() )
		return;

	DictEntryDiskPayload_t tDict2Payload ( tArgs.m_bPayload, tArgs.m_eHitless );

	WildcardBuf_t tWildcardBuf ( m_eDictFormat==DictFormat_e::KEYWORDS_V2 ? WildcardBufMode_e::Extended : WildcardBufMode_e::Legacy );
	const int * pWildcard = tWildcardBuf.DecodePattern ( sWildcard );

	// assume dict=crc never has word with wordid=0, however just don't consider it and explicitly set nullptr.
	const CSphWordlistCheckpoint * pCheckpoint = m_bWordDict ? FindCheckpointWrd ( sSubstring, iSubLen, true ) : nullptr;
	const int iSkipMagic = ( BYTE(*sSubstring)<0x20 ); // whether to skip heading magic chars in the prefix, like NONSTEMMED maker
	auto pDictReader = pCheckpoint ? CreateKeywordsBlockReader ( nullptr, m_iSkiplistBlockSize, m_eDictFormat, m_bMultiHitSingletons ) : nullptr;
	while ( pCheckpoint )
	{
		// decode wordlist chunk
		pDictReader->Reset ( AcquireDict ( pCheckpoint ) );
		while ( pDictReader->UnpackWord() )
		{
			// block is sorted
			// so once keywords are greater than the prefix, no more matches
			int iCmp = sphDictCmp ( sSubstring, iSubLen, pDictReader->GetWord(), pDictReader->GetWordLen() );
			if ( iCmp<0 )
				break;

			if ( sphInterrupted() )
				break;

			// does it match the prefix *and* the entire wildcard?
			if ( iCmp==0 && sphWildcardMatch ( pDictReader->GetWord() + iSkipMagic, sWildcard, pWildcard, &tWildcardBuf ) )
				tDict2Payload.Add ( *pDictReader, pDictReader->GetWordLen() );
		}

		if ( sphInterrupted () )
			break;

		pCheckpoint++;
		if ( pCheckpoint > &m_dCheckpoints.Last() )
			break;

		if ( sphDictCmp ( sSubstring, iSubLen, pCheckpoint->m_szWord, (int) strlen ( pCheckpoint->m_szWord ) )<0 )
			break;
	}

	tDict2Payload.Convert ( tArgs );
}


void CWordlist::GetInfixedWords ( const char * sSubstring, int iSubLen, const char * sWildcard, Args_t & tArgs ) const
{
	// dict must be of keywords type, and fully cached
	// mmap()ed in the worst case, should we ever banish it to disk again
	if ( !m_bWordDict || m_tBuf.IsEmpty() || !m_dCheckpoints.GetLength() )
		return;

	assert ( !m_pCpReader );

	// extract key1, upto 6 chars from infix start
	int iBytes1 = sphGetInfixLength ( sSubstring, iSubLen, m_iInfixCodepointBytes );

	// lookup key1
	// OPTIMIZE? maybe lookup key2 and reduce checkpoint set size, if possible?
	CSphVector<DWORD> dPoints;
	if ( !sphLookupInfixCheckpoints ( sSubstring, iBytes1, m_tBuf.GetReadPtr(), m_dInfixBlocks, m_iInfixCodepointBytes, dPoints, m_eDictFormat ) )
		return;

	DictEntryDiskPayload_t tDict2Payload ( tArgs.m_bPayload, tArgs.m_eHitless );
	const int iSkipMagic = ( tArgs.m_bHasExactForms ? 1 : 0 ); // whether to skip heading magic chars in the prefix, like NONSTEMMED maker

	WildcardBuf_t tWildcardBuf ( m_eDictFormat==DictFormat_e::KEYWORDS_V2 ? WildcardBufMode_e::Extended : WildcardBufMode_e::Legacy );
	const int * pWildcard = tWildcardBuf.DecodePattern ( sWildcard );
	auto pDictReader = CreateKeywordsBlockReader ( nullptr, m_iSkiplistBlockSize, m_eDictFormat, m_bMultiHitSingletons );

	// walk those checkpoints, check all their words
	ARRAY_FOREACH ( i, dPoints )
	{
		// OPTIMIZE? add a quicker path than a generic wildcard for "*infix*" case?
		pDictReader->Reset ( m_tBuf.GetReadPtr() + m_dCheckpoints[dPoints[i]-1].m_iWordlistOffset );
		while ( pDictReader->UnpackWord() )
		{
			if ( sphInterrupted () )
				break;

			// stemmed terms should not match suffixes
			if ( tArgs.m_bHasExactForms && *pDictReader->GetWord()!=MAGIC_WORD_HEAD_NONSTEMMED )
				continue;

			if ( sphWildcardMatch ( pDictReader->GetWord()+iSkipMagic, sWildcard, pWildcard, &tWildcardBuf ) )
				tDict2Payload.Add ( *pDictReader, pDictReader->GetWordLen() );
		}

		if ( sphInterrupted () )
			break;
	}

	tDict2Payload.Convert ( tArgs );
}


/// dict=keywords block reader
class KeywordsBlockReader_c final : public ISphKeywordsBlockReader
{
public:
					KeywordsBlockReader_c ( const BYTE * pBuf, int iSkiplistBlockSize, bool bMultiHitSingletons );

	void			Reset ( const BYTE * pBuf ) override;
	bool			UnpackWord() override;
	bool			ReadKeywordText();
	void			SkipPosting();
	using ISphKeywordsBlockReader::ReadPosting;

private:
	std::array<BYTE, MAX_KEYWORD_BYTES>	m_sWord;
};


#if WITH_RE2
struct RegexMatch_t
{
	std::unique_ptr<RE2> m_pRe { nullptr };
	std::unique_ptr<DictEntryDiskPayload_t> m_pPayload { nullptr };
};
#endif

void CWordlist::ScanRegexWords ( const VecTraits_T<RegexTerm_t> & dTerms, const ISphWordlist::Args_t & tArgs, const VecExpandConv_t & dConverters ) const
{
	if ( !m_bWordDict || m_eDictFormat==DictFormat_e::KEYWORDS_V2 )
		return;

	// dict must be of keywords type, and fully cached
	// mmap()ed in the worst case, should we ever banish it to disk again
	if ( m_tBuf.IsEmpty() || !m_dCheckpoints.GetLength() )
		return;

	assert ( dTerms.GetLength() && dTerms.GetLength()==dConverters.GetLength() );

#if WITH_RE2

	CSphFixedVector<RegexMatch_t> dRegex ( dTerms.GetLength() );
	RE2::Options tOptions;
	tOptions.set_encoding ( RE2::Options::Encoding::EncodingUTF8 );
	ARRAY_FOREACH ( i, dRegex )
	{
		dRegex[i].m_pRe = std::make_unique<RE2> ( dTerms[i].first.cstr(), tOptions );
		dRegex[i].m_pPayload = std::make_unique<DictEntryDiskPayload_t> ( tArgs.m_bPayload, tArgs.m_eHitless );
		assert ( dRegex[i].m_pRe && dRegex[i].m_pPayload );
	}

	const int iSkipMagic = ( tArgs.m_bHasExactForms ? 1 : 0 ); // whether to skip heading magic chars in the prefix, like NONSTEMMED maker
	KeywordsBlockReader_c tReader ( nullptr, m_iSkiplistBlockSize, m_bMultiHitSingletons );

	// walk those checkpoints, check all their words
	ARRAY_FOREACH ( i, m_dCheckpoints )
	{
		const auto & tCP = m_dCheckpoints[i];

		tReader.Reset ( m_tBuf.GetReadPtr() + tCP.m_iWordlistOffset );
		while ( tReader.ReadKeywordText() )
		{
			if ( sphInterrupted () )
				break;

			// stemmed terms should not match suffixes
			if ( tArgs.m_bHasExactForms && *tReader.GetWord()!=MAGIC_WORD_HEAD_NONSTEMMED )
			{
				tReader.SkipPosting();
				continue;
			}

			bool bPostingRead = false;
			int iLen = tReader.GetWordLen();
			re2::StringPiece sDictToken ( tReader.GetWord()+iSkipMagic, iLen );

			ARRAY_FOREACH ( i, dRegex )
			{
				if ( !RE2::FullMatchN ( sDictToken, *dRegex[i].m_pRe, nullptr, 0 ) )
					continue;

				if ( !bPostingRead )
				{
					tReader.ReadPosting();
					bPostingRead = true;
				}

				dRegex[i].m_pPayload->Add ( tReader, iLen );
			}

			if ( !bPostingRead )
				tReader.SkipPosting();
		}

		if ( sphInterrupted () )
			break;
	}

	ARRAY_FOREACH ( i, dRegex )
		dConverters[i] = std::move( dRegex[i].m_pPayload );
#endif
}

void CWordlist::SuffixGetChekpoints ( const SuggestResult_t & , const char * sSuffix, int iLen, CSphVector<DWORD> & dCheckpoints ) const
{
	sphLookupInfixCheckpoints ( sSuffix, iLen, m_tBuf.GetReadPtr(), m_dInfixBlocks, m_iInfixCodepointBytes, dCheckpoints, m_eDictFormat );
}


void CWordlist::SetCheckpoint ( SuggestResult_t & tRes, DWORD iCP ) const
{
	assert ( tRes.m_pWordReader );
	ISphKeywordsBlockReader * pReader = (ISphKeywordsBlockReader *)tRes.m_pWordReader;
	pReader->Reset ( m_tBuf.GetReadPtr() + m_dCheckpoints[iCP-1].m_iWordlistOffset );
}


bool CWordlist::ReadNextWord ( SuggestResult_t & tRes, DictWord_t & tWord ) const
{
	ISphKeywordsBlockReader * pReader = (ISphKeywordsBlockReader *)tRes.m_pWordReader;
	if ( !pReader->UnpackWord() )
		return false;

	tWord.m_sWord = pReader->GetWord();
	tWord.m_iLen = pReader->GetWordLen();
	tWord.m_iDocs = pReader->m_iDocs;
	return true;
}

//////////////////////////////////////////////////////////////////////////

/// dict=keywords_v2 block reader
class KeywordsBlockReaderV2_c final : public ISphKeywordsBlockReader
{
public:
					KeywordsBlockReaderV2_c ( const BYTE * pBuf, int iSkiplistBlockSize, bool bMultiHitSingletons );

	void			Reset ( const BYTE * pBuf ) override;
	bool			UnpackWord() override;

private:
	CSphVector<BYTE> m_dWord;
};


void ISphKeywordsBlockReader::ReadPosting()
{
	m_pSingletonPayload = nullptr;
	m_iDoclistOffset = UnzipOffsetBE ( m_pBuf );
	if ( m_bMultiHitSingletons && m_iDoclistOffset==postings::MULTI_HIT_MARKER )
	{
		m_pSingletonPayload = m_pBuf;
		m_pBuf += 1 + *m_pSingletonPayload;
		m_iDocs = 1;
		m_iHits = postings::SingletonTF(m_pSingletonPayload);
		m_iDoclistHint = 0;
		m_iSkiplistOffset = 0;
		return;
	}

	m_iDocs = UnzipIntBE ( m_pBuf );
	m_iHits = UnzipIntBE ( m_pBuf );
	postings::UnpackKeywordPosting ( m_iDoclistOffset, m_iDocs, m_iHits );
	const DWORD uLayoutDocs = (DWORD)( m_iDocs & HITLESS_DOC_MASK );
	const BYTE uHint = ( uLayoutDocs>=(DWORD)DOCLIST_HINT_THRESH ) ? *m_pBuf++ : 0;
	m_iDoclistHint = DoclistHintUnpack ( uLayoutDocs, uHint );
	if ( uLayoutDocs>(DWORD)m_iSkiplistBlockSize )
		m_iSkiplistOffset = UnzipOffsetBE ( m_pBuf );
	else
		m_iSkiplistOffset = 0;
}


KeywordsBlockReader_c::KeywordsBlockReader_c ( const BYTE * pBuf, int iSkiplistBlockSize, bool bMultiHitSingletons )
	: ISphKeywordsBlockReader ( iSkiplistBlockSize, bMultiHitSingletons )
{
	Reset ( pBuf );
}


void KeywordsBlockReader_c::Reset ( const BYTE * pBuf )
{
	m_pBuf = pBuf;
	m_sWord[0] = '\0';
	m_iLen = 0;
	m_szKeyword = m_sWord.data();
}


bool KeywordsBlockReader_c::UnpackWord()
{
	if ( !ReadKeywordText() )
		return false;

	ReadPosting();
	return true;
}


void KeywordsBlockReader_c::SkipPosting()
{
	// Dictionary singletons have no size hint or skiplist offset.
	if ( *m_pBuf==0 )
	{
		++m_pBuf;
		UnzipIntBE(m_pBuf);
		UnzipIntBE(m_pBuf);
	} else if ( m_bMultiHitSingletons && *m_pBuf==postings::MULTI_HIT_MARKER )
		m_pBuf += 2+m_pBuf[1]; // marker, length and payload
	else
		ReadPosting();
}


bool KeywordsBlockReader_c::ReadKeywordText()
{
	if ( !m_pBuf )
		return false;

	assert ( m_iSkiplistBlockSize>0 );

	// unpack next word
	// must be in sync with DictEnd()!
	BYTE uPack = *m_pBuf++;
	if ( !uPack )
	{
		// ok, this block is over
		m_pBuf = nullptr;
		m_iLen = 0;
		return false;
	}

	int iMatch, iDelta;
	if ( uPack & 0x80 )
	{
		iDelta = ( ( uPack>>4 ) & 7 ) + 1;
		iMatch = uPack & 15;
	} else
	{
		iDelta = uPack & 127;
		iMatch = *m_pBuf++;
	}

	assert ( iDelta>0 );
	assert ( iMatch+iDelta<(int)sizeof(m_sWord)-1 );
	assert ( iMatch<=(int)strlen ( (char *)m_sWord.data() ) );

	memcpy ( m_sWord.data() + iMatch, m_pBuf, iDelta );
	m_pBuf += iDelta;

	m_iLen = iMatch + iDelta;
	m_sWord[m_iLen] = '\0';

	assert ( m_iLen>0 );
	return true;
}


KeywordsBlockReaderV2_c::KeywordsBlockReaderV2_c ( const BYTE * pBuf, int iSkiplistBlockSize, bool bMultiHitSingletons )
	: ISphKeywordsBlockReader ( iSkiplistBlockSize, bMultiHitSingletons )
{
	m_dWord.Resize ( GetKeywordBufSize ( DictFormat_e::KEYWORDS_V2 ) );
	Reset ( pBuf );
}


void KeywordsBlockReaderV2_c::Reset ( const BYTE * pBuf )
{
	m_pBuf = pBuf;
	m_dWord[0] = '\0';
	m_iLen = 0;
	m_szKeyword = m_dWord.Begin();
}


bool KeywordsBlockReaderV2_c::UnpackWord()
{
	if ( !m_pBuf )
		return false;

	assert ( m_iSkiplistBlockSize>0 );

	BYTE uPack = *m_pBuf++;
	if ( !uPack )
	{
		// ok, this block is over
		m_pBuf = nullptr;
		m_iLen = 0;
		return false;
	}

	int iMatch = 0;
	int iDelta = 0;
	if ( uPack & 0x80 )
	{
		iDelta = ( ( uPack>>4 ) & 7 ) + 1;
		iMatch = uPack & 15;
	} else if ( uPack==0x7f )
	{
		iDelta = (int)UnzipIntBE ( m_pBuf );
		iMatch = (int)UnzipIntBE ( m_pBuf );
	} else
	{
		iDelta = uPack;
		iMatch = *m_pBuf++;
	}

	assert ( iDelta>0 );
	assert ( iMatch>=0 );
	assert ( iMatch<=m_iLen );
	assert ( iMatch+iDelta<=GetKeywordMaxStoredBytes ( DictFormat_e::KEYWORDS_V2 ) );

	memcpy ( m_dWord.Begin()+iMatch, m_pBuf, iDelta );
	m_pBuf += iDelta;

	m_iLen = iMatch+iDelta;
	m_dWord[m_iLen] = '\0';
	m_szKeyword = m_dWord.Begin();

	ReadPosting();

	assert ( m_iLen>0 );
	return true;
}


std::unique_ptr<ISphKeywordsBlockReader> CreateKeywordsBlockReader ( const BYTE * pBuf, int iSkiplistBlockSize, DictFormat_e eDictFormat, bool bMultiHitSingletons )
{
	switch ( eDictFormat )
	{
	case DictFormat_e::KEYWORDS:
		return std::make_unique<KeywordsBlockReader_c> ( pBuf, iSkiplistBlockSize, bMultiHitSingletons );

	case DictFormat_e::KEYWORDS_V2:
		return std::make_unique<KeywordsBlockReaderV2_c> ( pBuf, iSkiplistBlockSize, bMultiHitSingletons );

	case DictFormat_e::CRC:
		break;
	}

	assert ( 0 && "unsupported dictionary format for keywords block reader" );
	return nullptr;
}

static int g_iExpandMergeDocs = 32;
static int g_iExpandMergeHits = 256;

bool sphIsExpandedPayload ( int iDocs, int iHits )
{
	return ( iHits<g_iExpandMergeHits || iDocs<g_iExpandMergeDocs );
}

void ExpandedMergeThdDocs ( int iDocs )
{
	g_iExpandMergeDocs = iDocs;
}

void ExpandedMergeThdHits ( int iHits )
{
	g_iExpandMergeHits = iHits;
}


////////////////////////////////////////////////////////////////////

void IndexWriteHeader ( const BuildHeader_t & tBuildHeader, const WriteHeader_t & tWriteHeader, JsonEscapedBuilder& sJson, bool bForceWordDict, bool SkipEmbeddDict )
{
	auto _ = sJson.ObjectW();

	// human-readable sugar
	sJson.NamedString ( "meta_created_time_utc", sphCurrentUtcTime() );

	// version
	sJson.NamedVal ( "index_format_version", tBuildHeader.m_uFormatVersion ? tBuildHeader.m_uFormatVersion : (tWriteHeader.m_pSettings->m_uPostingsFormat ? INDEX_FORMAT_VERSION : 74) );

	// index stats - json (put here to be similar with .meta)
	sJson.NamedValNonDefault ( "total_documents", tBuildHeader.m_iTotalDocuments );
	sJson.NamedValNonDefault ( "total_bytes", tBuildHeader.m_iTotalBytes );

	// schema
	sJson.NamedVal ( "schema", *tWriteHeader.m_pSchema );

	// index settings
	sJson.NamedVal ( "index_settings", *tWriteHeader.m_pSettings );

	// tokenizer info
	assert ( tWriteHeader.m_pTokenizer );
	sJson.Named ( "tokenizer_settings" );
	SaveTokenizerSettings ( sJson, tWriteHeader.m_pTokenizer, tWriteHeader.m_pSettings->m_iEmbeddedLimit );

	// dictionary info
	assert ( tWriteHeader.m_pDict );
	sJson.Named ( "dictionary_settings" );
	SaveDictionarySettings ( sJson, tWriteHeader.m_pDict, bForceWordDict, SkipEmbeddDict ? 0 : tWriteHeader.m_pSettings->m_iEmbeddedLimit );

	// wordlist checkpoints - json
	sJson.NamedValNonDefault ( "dict_checkpoints_offset", tBuildHeader.m_iDictCheckpointsOffset );
	sJson.NamedValNonDefault ( "dict_checkpoints", tBuildHeader.m_iDictCheckpoints );
	sJson.NamedValNonDefault ( "infix_codepoint_bytes", tBuildHeader.m_iInfixCodepointBytes );
	sJson.NamedValNonDefault ( "infix_blocks_offset", tBuildHeader.m_iInfixBlocksOffset );
	sJson.NamedValNonDefault ( "infix_block_words_size", tBuildHeader.m_iInfixBlocksWordsSize );

	sJson.NamedValNonDefault ( "docinfo", tBuildHeader.m_iDocinfo );
	sJson.NamedValNonDefault ( "docinfo_index", tBuildHeader.m_iDocinfoIndex );
	sJson.NamedValNonDefault ( "min_max_index", tBuildHeader.m_iMinMaxIndex );

	// field filter info
	CSphFieldFilterSettings tFieldFilterSettings;
	if ( tWriteHeader.m_pFieldFilter )
	{
		tWriteHeader.m_pFieldFilter->GetSettings ( tFieldFilterSettings );
		sJson.NamedVal ( "field_filter_settings", tFieldFilterSettings );
	}

	// average field lengths
	if ( tWriteHeader.m_pSettings->m_bIndexFieldLens )
	{
		sJson.Named ( "index_fields_lens" );
		auto _ = sJson.Array();
		for ( int i=0; i < tWriteHeader.m_pSchema->GetFieldsCount(); ++i )
		{
			sJson << tWriteHeader.m_pFieldLens[i];
		}
	}
}
