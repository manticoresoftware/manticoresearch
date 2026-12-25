// Copyright (c) 2026, Manticore Software LTD (https://manticoresearch.com)
// All rights reserved
//
// This program is free software; you can redistribute it and/or modify
// it under the terms of the GNU General Public License. You should have
// received a copy of the GPL license along with this program; if you
// did not, you can find it at http://www.gnu.org/

#include "postings/blockqword.h"
#include "postings/disk.h"
#include "postingsproducers/andproducer.h"
#include "postingsproducers/termproducer.h"
#include "std/bitmap/bitmap.h"

#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <fstream>
#include <iostream>

static unsigned g_uChecks = 0;

#define Check(...) CheckAt ( (__VA_ARGS__), __LINE__ )

static void CheckAt ( bool bCondition, int iLine )
{
	++g_uChecks;
	if ( !bCondition )
	{
		std::cerr << "failed check " << g_uChecks << " at line " << iLine << '\n';
		std::exit(1);
	}
}


class MemoryOutput_c final : public postings::Output_i
{
public:
	std::vector<uint8_t>	m_dData = std::vector<uint8_t>(postings::FILE_HEADER_SIZE);

	uint64_t	GetPos() const final	{ return m_dData.size(); }
	void		Rewind ( uint64_t uOffset ) final	{ Check ( uOffset<=m_dData.size() ); m_dData.resize(uOffset); }

	bool		Write ( VecTraits_T<const BYTE> tData, std::string & ) final
	{
		if ( !tData.IsEmpty() )
			m_dData.insert ( m_dData.end(), tData.Begin(), tData.End() );
		return true;
	}


	bool		Patch ( uint64_t uOffset, VecTraits_T<const BYTE> tData, std::string & ) final
	{
		Check ( uOffset+tData.GetLengthBytes()<=m_dData.size() );
		std::copy_n ( tData.Begin(), tData.GetLengthBytes(), m_dData.data()+uOffset );
		return true;
	}
};


class CountingQword_c final : public BlockIndexQword_c
{
public:
	CountingQword_c() : BlockIndexQword_c ( false, false, 0 ) {}

	unsigned	m_uCalls = 0;
	const PostingWindowContext_c * m_pWindowContext = nullptr;

	std::unique_ptr<QwordWindow_i> CreatePostingWindow ( DWORD uFields, const PostingWindowContext_c & tContext ) final
	{
		return BlockIndexQword_c::CreatePostingWindow ( uFields, m_pWindowContext ? *m_pWindowContext : tContext );
	}



	const CSphMatch &	GetNextDoc() final
	{
		++m_uCalls;
		return BlockIndexQword_c::GetNextDoc();
	}
};


static void CheckState ( const CountingQword_c & a, const CountingQword_c & b )
{
	Check ( a.m_tDoc.m_tRowID==b.m_tDoc.m_tRowID );
	Check ( a.m_uMatchHits==b.m_uMatchHits && a.m_iHitlistPos==b.m_iHitlistPos && a.m_uHitPosition==b.m_uHitPosition );
	for ( unsigned f=0; f<postings::FIELD_WORDS; ++f )
		Check ( a.m_dQwordFields[f]==b.m_dQwordFields[f] );

	Check ( !a.GetReadError() && !b.GetReadError() );
}


static void Test ( const char * sFile, unsigned uCount, int iPayload, FileAccess_e eAccess )
{
	MemoryOutput_c tOutput;
	auto pWriter = std::make_unique<postings::Writer_c>(tOutput);
	postings::TermDesc_t tDesc;
	tDesc.m_uFields = 256;
	std::string sError;
	Check ( pWriter->Begin ( tDesc, sError ) );
	for ( unsigned i=0; i<uCount; ++i )
	{
		postings::Posting_t t;
		t.m_uRow = i*3;
		t.m_uTF = i%7+1;
		t.m_uHitRef = (uint64_t(1)<<34)+i*29;
		t.m_dFields[i%8] = 1U<<(i%32);
		Check ( pWriter->Add ( t, sError ) );
	}

	Check ( pWriter->Finish(sError) );
	{
		std::ofstream tFile ( sFile, std::ios::binary | std::ios::trunc );
		tFile.write ( reinterpret_cast<const char *>(tOutput.m_dData.data()), tOutput.m_dData.size() );
		Check ( bool(tFile) );
	}

	CSphString sReadError;
	DataReaderFactoryPtr_c pFactory ( NewProxyReader ( sFile, sReadError, DataReaderFactory_c::DOCS, 1024, eAccess ) );
	Check ( bool(pFactory) );
	for ( int iBatch : { 1, 31, 128, 255, 256, 257, 600, 1024 } )
	{
		CountingQword_c a, b;
		a.SetDocReader(pFactory);
		b.SetDocReader(pFactory);
		a.SetPayloadRequirements ( iPayload!=0, iPayload==2 );
		b.SetPayloadRequirements ( iPayload!=0, iPayload==2 );

		for ( bool bHints : { false, true } )
		{
			a.Reset();
			b.Reset();
			a.SeekDocReader ( postings::FILE_HEADER_SIZE, 0 );
			b.SeekDocReader ( postings::FILE_HEADER_SIZE, 0 );
			std::array<QwordDoc_t,1024> dA, dB;
			Check ( a.GetNextDocs ( nullptr, 0 )==0 );
			unsigned uSeen = 0;
			for ( unsigned turn=0; ; ++turn )
			{
				if ( bHints && turn%2==0 )
				{
					RowID_t tHint = turn ? a.m_tDoc.m_tRowID+17 : 751;
					a.HintRowID(tHint);
					b.HintRowID(tHint);
				}

				unsigned uCalls = a.m_uCalls;
				int iA = a.GetNextDocs ( dA.data(), iBatch );
				int iB = b.ISphQword::GetNextDocs ( dB.data(), iBatch );
				Check ( a.m_uCalls==uCalls );
				Check ( iA==iB );
				for ( int i=0; i<iA; ++i )
				{
					Check ( dA[i].m_tRowID==dB[i].m_tRowID && dA[i].m_uFields==dB[i].m_uFields );
					Check ( dA[i].m_uMatchHits==dB[i].m_uMatchHits && dA[i].m_iHitlistPos==dB[i].m_iHitlistPos );

					unsigned uOrdinal = dA[i].m_tRowID/3;
					Check ( dA[i].m_uMatchHits==(iPayload ? uOrdinal%7+1 : 0) );
					Check ( dA[i].m_iHitlistPos==(iPayload==2 ? (uint64_t(1)<<34)+uOrdinal*29 : 0) );
					if ( !bHints )
						Check ( dA[i].m_tRowID==uSeen++*3 );
				}

				CheckState ( a, b );
				if ( iA<iBatch )
					break;

				if ( bHints )
				{
					Check ( a.AdvanceTo(a.m_tDoc.m_tRowID)==b.AdvanceTo(b.m_tDoc.m_tRowID) );
					Check ( a.GetNextDoc().m_tRowID==b.GetNextDoc().m_tRowID );
					CheckState ( a, b );
				}
			}

			if ( !bHints )
				Check ( uSeen==uCount );

			Check ( a.GetNextDocs ( dA.data(), iBatch )==0 );
			Check ( a.GetNextDoc().m_tRowID==INVALID_ROWID );

			const auto & dDecodes = a.GetDecodeCounts();
			if ( !bHints )
			{
				Check ( bool(dDecodes[unsigned(postings::Column_e::TF)])==bool(iPayload) );
				Check ( bool(dDecodes[unsigned(postings::Column_e::HITREFS)])==(iPayload==2) );
			}
		}
	}
}


// The range fixture contains consecutive rows starting three rows before the window boundary.
static void TestMatchWindow ( MatchWindow_c & tCursor )
{
	Check ( tCursor.AdvanceTo(4093).m_tNext==4093 );
	Check ( tCursor.Probe(4094).m_bMatch );
	Check ( tCursor.Probe(4094).m_bMatch );

	// One of the two matches is already set. Preserve the unrelated bit below the range.
	DWORD uBits = 0x40000001;
	auto tResult = tCursor.FillOr ( { 4064, 4094, 4096 }, &uBits );
	Check ( !tResult.m_bStopped && tResult.m_iRows==2 && tResult.m_tNext==4096 );
	Check ( uBits==0xc0000001 );

	RowID_t tRow;
	tResult = tCursor.ReadRows ( { 4096, 4096, 4129 }, &tRow, 1 );
	Check ( !tResult.m_bStopped && tResult.m_iRows==1 && tRow==4096 && tResult.m_tNext==4097 );

	DWORD dBits[] = { UINT32_MAX, UINT32_MAX };
	tResult = tCursor.FillAnd ( { 4096, 4097, 4129 }, dBits );
	Check ( !tResult.m_bStopped && tResult.m_iRows==32 && tResult.m_tNext==4129 );
	Check ( dBits[0]==0xfffffffe && dBits[1]==1 );

	uBits = UINT32_MAX;
	tResult = tCursor.FillAndNot ( { 4128, 4129, 4132 }, &uBits );
	Check ( !tResult.m_bStopped && !tResult.m_iRows && tResult.m_tNext==4132 && !uBits );
}


static void TestWindows ( const char * sFile, unsigned uShape, unsigned uFieldCount, DWORD uMask, RowID_t tBase, FileAccess_e eAccess, bool bUniform=false )
{
	MemoryOutput_c tOutput;
	auto pWriter = std::make_unique<postings::Writer_c>(tOutput);
	postings::TermDesc_t tDesc;
	tDesc.m_uFields = uint16_t(uFieldCount);
	std::string sError;
	Check ( pWriter->Begin ( tDesc, sError ) );
	constexpr unsigned COUNT = 2051;
	for ( unsigned i=0; i<COUNT; ++i )
	{
		postings::Posting_t t;
		t.m_uRow = tBase+(uShape==0 ? i : uShape==1 ? i*3/2 : i*97);
		t.m_uTF = 1;
		t.m_uHitRef = 8+i;
		unsigned f = bUniform ? 1 : i%uFieldCount;
		t.m_dFields[f/32] = 1U<<(f%32);
		Check ( pWriter->Add ( t, sError ) );
	}

	Check ( pWriter->Finish(sError) );
	{
		std::ofstream tFile ( sFile, std::ios::binary | std::ios::trunc );
		tFile.write ( reinterpret_cast<const char *>(tOutput.m_dData.data()), tOutput.m_dData.size() );
		Check ( bool(tFile) );
	}

	// Each fixture must actually exercise its intended persisted container.
	Check ( tOutput.m_dData[postings::FILE_HEADER_SIZE+postings::TERM_HEADER_SIZE+postings::LEAF_HEADER_SIZE+5]==unsigned(uShape==0 ? postings::Rows_e::RANGE : uShape==1 ? postings::Rows_e::BITMAP : postings::Rows_e::DELTA) );
	CSphString sReadError;
	DataReaderFactoryPtr_c pFactory ( NewProxyReader ( sFile, sReadError, DataReaderFactory_c::DOCS, 1024, eAccess ) );
	Check ( bool(pFactory) );
	CountingQword_c a, b;
	a.SetDocReader(pFactory);
	b.SetDocReader(pFactory);
	a.m_iDocs = b.m_iDocs = COUNT;
	auto pNative = a.CreatePostingWindow ( uMask, {} );
	auto pBuffered = CreateBufferedPostingWindow ( b, uMask, {} );

	if ( uShape==0 && uFieldCount==1 && uMask==UINT32_MAX && tBase==4093 )
		for ( int i=0; i<2; ++i )
		{
			a.SeekDocReader ( postings::FILE_HEADER_SIZE, 0 );
			b.SeekDocReader ( postings::FILE_HEADER_SIZE, 0 );
			pNative->Reset ( true, {} );
			pBuffered->Reset ( true, {} );

			TestMatchWindow ( *pNative );
			TestMatchWindow ( *pBuffered );
		}

	for ( unsigned mode=0; mode<4; ++mode )
	{
		a.SeekDocReader ( postings::FILE_HEADER_SIZE, 0 );
		b.SeekDocReader ( postings::FILE_HEADER_SIZE, 0 );
		pNative->Reset ( true, {} );
		pBuffered->Reset ( true, {} );
		RowID_t tNext = 0;
		for ( unsigned turn=0; ; ++turn )
		{
			Check ( turn<10000 );
			auto na = pNative->AdvanceTo(tNext), nb = pBuffered->AdvanceTo(tNext);
			Check ( na.m_tNext==nb.m_tNext && !na.m_bStopped && !nb.m_bStopped );
			if ( na.m_tNext==INVALID_ROWID )
				break;

			RowID_t tMin = na.m_tNext;
			if ( mode==2 )
			{
				auto pa = pNative->Probe(tMin), pb = pBuffered->Probe(tMin);
				Check ( pa.m_bMatch==pb.m_bMatch && pa.m_tState.m_tNext==pb.m_tState.m_tNext );
			}

			MatchWindow_t tWindow { tMin>17 ? tMin-17 : 0, tMin, std::min ( uint64_t(INVALID_ROWID)+1, uint64_t(tMin)+1+turn%4*997 ) };
			DWORD dA[MatchWindow_t::WORDS], dB[MatchWindow_t::WORDS];
			std::fill_n ( dA, MatchWindow_t::WORDS, mode==1 ? 0x55555555 : 0x80000001 );
			std::copy_n ( dA, MatchWindow_t::WORDS, dB );
			if ( mode==0 )
			{
				na = pNative->FillOr ( tWindow, dA );
				nb = pBuffered->FillOr ( tWindow, dB );
			} else if ( mode==1 )
			{
				na = pNative->FillAnd ( tWindow, dA );
				nb = pBuffered->FillAnd ( tWindow, dB );
			} else if ( mode==3 )
			{
				na = pNative->FillAndNot ( tWindow, dA );
				nb = pBuffered->FillAndNot ( tWindow, dB );
			} else
			{
				RowID_t dRowsA[128], dRowsB[128];
				int iCapacity = 1+turn%128;
				na = pNative->ReadRows ( tWindow, dRowsA, iCapacity );
				nb = pBuffered->ReadRows ( tWindow, dRowsB, iCapacity );
				Check ( na.m_iRows==nb.m_iRows && std::equal ( dRowsA, dRowsA+na.m_iRows, dRowsB ) );
			}

			Check ( na.m_tNext==nb.m_tNext && na.m_iRows==nb.m_iRows && !na.m_bStopped );
			Check ( std::equal ( dA, dA+MatchWindow_t::WORDS, dB ) );
			if ( na.m_tNext==INVALID_ROWID )
				break;

			tNext = na.m_tNext;
			if ( mode==2 && turn%5==0 )
				tNext = RowID_t(std::min ( uint64_t(INVALID_ROWID), uint64_t(tNext)+113 ));
		}

		Check ( !a.GetReadError() && a.m_uCalls==0 );
		const auto & dCounts = a.GetDecodeCounts();
		Check ( !dCounts[2] && !dCounts[3] );
		if ( bUniform && uShape!=2 )
			Check ( !dCounts[0] && dCounts[1]>0 );

		if ( uFieldCount==1 && uMask==UINT32_MAX )
			Check ( !dCounts[1] && (uShape==2 || !dCounts[0]) );
	}

	// Compare fused AND with the former FillOr+AND implementation using identical
	// native cursors and continuation budgets, including partially consumed leaves.
	pBuffered.reset();
	auto pReference = b.CreatePostingWindow ( uMask, {} );
	for ( unsigned iTry=0; iTry<64; ++iTry )
	{
		struct Continue_t { int m_iCalls = 0; int m_iLimit; };
		Continue_t tA { 0, int(iTry%8)-1 }, tB { 0, int(iTry%8)-1 };
		auto fnContinue = [] ( void * p ) { auto & t = *static_cast<Continue_t *>(p); return t.m_iLimit<0 || ++t.m_iCalls<=t.m_iLimit; };
		a.SeekDocReader ( postings::FILE_HEADER_SIZE, 0 );
		b.SeekDocReader ( postings::FILE_HEADER_SIZE, 0 );
		pNative->Reset ( true, { &tA, fnContinue, nullptr } );
		pReference->Reset ( true, { &tB, fnContinue, nullptr } );
		RowID_t tMin = tBase+(iTry%32/8)*17;
		MatchWindow_t tRange { tBase-7, tMin, std::min ( uint64_t(INVALID_ROWID)+1, uint64_t(tBase)+4077 ) };
		DWORD dA[MatchWindow_t::WORDS], dB[MatchWindow_t::WORDS], dScratch[MatchWindow_t::WORDS] = {};
		for ( unsigned i=0; i<MatchWindow_t::WORDS; ++i )
			dA[i] = dB[i] = iTry/8==0 ? 0 : iTry/8==1 ? UINT32_MAX : (i*1664525U+1013904223U) ^ (iTry*2654435761U);

		auto na = iTry<32 ? pNative->FillAnd ( tRange, dA ) : pNative->FillAndNot ( tRange, dA );
		auto nb = pReference->FillOr ( tRange, dScratch );
		size_t iWords = size_t((tRange.m_uEnd-tRange.m_tBase+31)/32);
		if ( iTry<32 )
			bitmap::And ( dB, dB, dScratch, iWords );
		else
		{
			bitmap::AndNot ( dB, dB, dScratch, iWords );
			for ( unsigned bit=0; bit<iWords*32; ++bit )
			{
				uint64_t row = uint64_t(tRange.m_tBase)+bit;
				if ( nb.m_bStopped || row<tRange.m_tMin || row>=tRange.m_uEnd || row>=INVALID_ROWID )
					dB[bit/32] &= ~(DWORD(1)<<(bit%32));
			}
		}
		Check ( na.m_iRows==int(bitmap::Count ( dB, iWords )) );
		Check ( na.m_bStopped==nb.m_bStopped && na.m_tNext==nb.m_tNext );
		Check ( std::equal ( dA, dA+MatchWindow_t::WORDS, dB ) );
		Check ( tA.m_iCalls==tB.m_iCalls );
		if ( !na.m_bStopped )
		{
			RowID_t dRowsA[128], dRowsB[128];
			na = pNative->ReadRows ( tRange, dRowsA, 128 );
			nb = pReference->ReadRows ( tRange, dRowsB, 128 );
			Check ( na.m_iRows==nb.m_iRows && na.m_tNext==nb.m_tNext );
			Check ( std::equal ( dRowsA, dRowsA+na.m_iRows, dRowsB ) );
		}
	}

	a.SeekDocReader ( postings::FILE_HEADER_SIZE, 0 );
	int iChecks = 0;
	PostingWindowContext_c tContext { &iChecks, [] ( void * p ) { return ++*static_cast<int *>(p)<=2; }, nullptr };
	pNative->Reset ( true, tContext );
	DWORD dBits[MatchWindow_t::WORDS] = {};
	MatchWindow_t tWindow { tBase, tBase, std::min ( uint64_t(INVALID_ROWID)+1, uint64_t(tBase)+4096 ) };
	auto tResult = pNative->FillOr ( tWindow, dBits );
	Check ( tResult.m_bStopped || uShape==2 );
	Check ( tResult.m_iRows==int(bitmap::Count ( dBits, MatchWindow_t::WORDS )) );
	Check ( !tResult.m_bStopped || pNative->AdvanceTo(tBase).m_bStopped );
	a.SeekDocReader ( postings::FILE_HEADER_SIZE, 0 );
	iChecks = 0;
	pNative->Reset ( true, tContext );
	Check ( pNative->AdvanceTo(tBase+(uShape==2 ? 100000 : 1024)).m_bStopped );
	Check ( !a.GetDecodeCounts()[0] && !a.GetDecodeCounts()[1] );

	pNative->Reset ( false, {} );
	Check ( pNative->AdvanceTo(0).m_tNext==INVALID_ROWID );
}


class AllRowsFilter_c final : public PostingCandidateFilter_c
{
public:
	RowID_t	AdvanceTo ( RowID_t tMin ) final { return tMin; }
	int		SelectRows ( RowID_t *, int iCount ) final { return iCount; }
};


static void TestBlockRows ( const DataReaderFactoryPtr_c & pFactory, uint64_t uStart, const std::vector<QwordDoc_t> & dExpected, DWORD uFields, bool bDirect )
{
	for ( int iMode=0; iMode<3; ++iMode )
	{
		CountingQword_c tWord;
		tWord.SetDocReader(pFactory);
		tWord.m_iDocs = int(dExpected.size());
		tWord.SeekDocReader ( uStart, 0 );

		RowID_t tMin = dExpected.front().m_tRowID+5;
		uint64_t uEnd = uint64_t(dExpected.back().m_tRowID)+1;
		AllRowsFilter_c tFilter;
		std::unique_ptr<PostingBlock_i> pCursor;
		std::unique_ptr<PostingProducer_i> pProducer;
		FieldMask_t tFields;
		tFields.Assign32(uFields);

		if ( iMode==0 )
			pCursor = tWord.CreatePostingBlock ( uFields, {} );
		else if ( iMode==1 )
		{
			TermProducerSetup_t tSetup;
			tSetup.m_tFields = tFields;
			tSetup.m_pFilter = &tFilter;
			tSetup.m_tMin = tMin;
			tSetup.m_uEnd = RowID_t(uEnd);
			tSetup.m_iCapacity = MatchWindow_t::ROWS;
			pProducer = CreateTermProducer ( tWord, tSetup );
			Check ( bool(pProducer) );
			Check ( !pProducer->ProbeCandidate(tMin).has_value() );
		} else
		{
			AndProducerSetup_t tSetup;
			tSetup.m_dTerms = { { &tWord, tFields } };
			tSetup.m_tMin = tMin;
			tSetup.m_uEnd = RowID_t(uEnd);
			tSetup.m_iCapacity = MatchWindow_t::ROWS;
			pProducer = CreateAndProducer(tSetup);
			Check ( bool(pProducer) );
		}

		size_t iExpected = 0;
		while ( iExpected<dExpected.size() && dExpected[iExpected].m_tRowID<tMin )
			++iExpected;

		for ( unsigned iTurn=0; tMin<uEnd; ++iTurn )
		{
			Check ( iTurn<10000 );

			const int dSizes[] = { 1, 31, 32, 33, 127, MatchWindow_t::ROWS };
			int iSize = dSizes[iTurn%6];
			std::array<RowID_t,MatchWindow_t::ROWS+1> dRows;
			dRows.back() = INVALID_ROWID;

			PostingCandidateBatch_t tRows;
			if ( iMode==0 )
			{
				PostingLeaf_t tLeaf;
				if ( !pCursor->Prepare ( tMin, tLeaf ) )
					break;

				RowID_t tFirst = std::max ( tMin, tLeaf.m_tFirst );
				uint64_t uLimit = std::min ( { uEnd, tLeaf.m_uEnd, uint64_t(tFirst)+iSize } );
				tRows = { dRows.data(), nullptr, pCursor->ReadRows ( { tFirst, tFirst, uLimit }, dRows.data() ) };
				tMin = RowID_t(uLimit);
				Check ( dRows.back()==INVALID_ROWID );
			} else
			{
				pProducer->HintRowID(tMin);
				tRows = pProducer->NextCandidates(iSize);
				if ( !tRows.m_iCount )
					break;

				tMin = tRows.m_pRows[tRows.m_iCount-1]+1;
			}

			Check ( tRows.m_iCount<=iSize );
			Check ( !tWord.GetDecodeCounts()[2] && !tWord.GetDecodeCounts()[3] );

			std::array<QwordDoc_t,MatchWindow_t::ROWS> dDocs;
			const QwordDoc_t * pDocs = dDocs.data();
			if ( iMode==0 )
				Check ( pCursor->ReadPayloads ( tRows.m_pRows, tRows.m_iCount, dDocs.data(), false, false ) );
			else
			{
				pDocs = pProducer->ReadPayloads();
				Check(pDocs);
			}
			for ( int i=0; i<tRows.m_iCount; ++i )
			{
				while ( iExpected<dExpected.size() && !(dExpected[iExpected].m_uFields & uFields) )
					++iExpected;

				Check ( iExpected<dExpected.size() );
				const auto & tExpected = dExpected[iExpected++];
				Check ( tRows.m_pRows[i]==tExpected.m_tRowID && pDocs[i].m_tRowID==tExpected.m_tRowID );
				Check ( pDocs[i].m_uFields==tExpected.m_uFields && !pDocs[i].m_uMatchHits && !pDocs[i].m_iHitlistPos );
			}
		}

		while ( iExpected<dExpected.size() && !(dExpected[iExpected].m_uFields & uFields) )
			++iExpected;

		Check ( iExpected==dExpected.size() && !tWord.GetReadError() );
		// Full bitmap/range leaves stay encoded; the three-row tail may use deltas.
		if ( bDirect )
			Check ( tWord.GetDecodeCounts()[0]<=1 );
	}
}


static void TestAndProducerHitRefs ( DataReaderFactoryPtr_c pFactory, const std::array<uint64_t,3> & dStarts, const std::array<std::vector<QwordDoc_t>,3> & dExpected, bool bRestricted, RowID_t tBase, bool bProbe )
{
	std::array<CountingQword_c,3> dWords;
	AndProducerSetup_t tSetup;
	tSetup.m_iCapacity = 31;
	tSetup.m_tMin = tBase+17;
	tSetup.m_uEnd = dExpected[0].back().m_tRowID-3;
	tSetup.m_tPayloads = { false, true };
	for ( unsigned i=0; i<3; ++i )
	{
		dWords[i].SetDocReader(pFactory);
		dWords[i].m_iDocs = int(dExpected[i].size());
		dWords[i].SeekDocReader ( dStarts[i], 0 );

		AndProducerTerm_t tTerm;
		tTerm.m_pQword = &dWords[i];
		tTerm.m_tFields.Assign32 ( bRestricted ? 1U<<(i%2) : UINT32_MAX );
		tSetup.m_dTerms.push_back(tTerm);
	}

	auto pProducer = CreateAndProducer(tSetup);
	Check ( bool(pProducer) );

	unsigned iSeen = 0;
	size_t iTarget = 0;
	for ( unsigned turn=0; ; ++turn )
	{
		Check ( turn<10000 );

		// Alternate between probes and partial batches, including rows that
		// were intersected earlier and still have buffered posting ordinals.
		PostingCandidateBatch_t tBatch;
		RowID_t tTarget = 0;
		if ( bProbe && turn%3!=2 )
		{
			while ( iTarget<dExpected[0].size() && dExpected[0][iTarget].m_tRowID<tSetup.m_tMin )
				++iTarget;

			if ( iTarget==dExpected[0].size() )
				break;

			tTarget = dExpected[0][iTarget].m_tRowID;
			bool bExpected = tTarget<tSetup.m_uEnd && iTarget%7 && iTarget%17 && (iTarget<=700 || iTarget>=1250) && (!bRestricted || !(iTarget%2));
			const auto tNext = pProducer->ProbeCandidate(tTarget);
			Check ( tNext.has_value() );
			Check ( (*tNext==tTarget)==bExpected );
			++iTarget;
			if ( !bExpected )
			{
				Check ( *tNext>tTarget );
				continue;
			}

			tBatch = { &tTarget, nullptr, 1 };
		} else
			tBatch = pProducer->NextCandidates ( turn%2 ? 31 : 1 );

		if ( !tBatch.m_iCount )
			break;

		iSeen += tBatch.m_iCount;
		while ( iTarget<dExpected[0].size() && dExpected[0][iTarget].m_tRowID<=tBatch.GetRowID(tBatch.m_iCount-1) )
			++iTarget;

		for ( unsigned iTerm=0; iTerm<3; ++iTerm )
		{
			const auto * pDocs = pProducer->ReadPayloads(iTerm);
			Check ( pDocs );
			Check ( !dWords[iTerm].GetDecodeCounts()[2] );
			Check ( dWords[iTerm].GetDecodeCounts()[3]>0 );
			for ( int j=0; j<tBatch.m_iCount; ++j )
			{
				auto pExpected = std::lower_bound ( dExpected[iTerm].begin(), dExpected[iTerm].end(), tBatch.GetRowID(j), [] ( const QwordDoc_t & t, RowID_t r ) { return t.m_tRowID<r; } );
				Check ( pExpected!=dExpected[iTerm].end() && pExpected->m_tRowID==pDocs[j].m_tRowID );
				Check ( pDocs[j].m_iHitlistPos==pExpected->m_iHitlistPos );
				Check ( !pDocs[j].m_uMatchHits );
			}
		}
	}

	Check ( iSeen>0 );
}


static void TestBlockPayloads ( const char * sFile, unsigned uShape, FileAccess_e eAccess, bool bRestricted, RowID_t tBase )
{
	MemoryOutput_c tOutput;
	auto pWriter = std::make_unique<postings::Writer_c>(tOutput);
	postings::TermDesc_t tDesc;
	tDesc.m_uFields = 2;

	std::string sError;
	std::array<std::vector<QwordDoc_t>,3> dExpected;
	std::array<uint64_t,3> dStarts;
	for ( unsigned iTerm=0; iTerm<3; ++iTerm )
	{
		dStarts[iTerm] = tOutput.GetPos();
		Check ( pWriter->Begin ( tDesc, sError ) );
		for ( unsigned i=0; i<2051; ++i )
		{
			if ( (iTerm==1 && i%7==0) || (iTerm==2 && (i%17==0 || (i>700 && i<1250))) )
				continue;

			postings::Posting_t t;
			t.m_uRow = tBase+(uShape==0 ? i : uShape==1 ? i*3/2 : i*97);
			t.m_uTF = i%11+1;
			t.m_uHitRef = (uint64_t(1)<<34)+i*31+iTerm;

			unsigned f = (i+iTerm)%2;
			t.m_dFields[0] = 1U<<f;
			Check ( pWriter->Add ( t, sError ) );
			dExpected[iTerm].push_back ( { t.m_uRow, t.m_dFields[0], t.m_uTF, SphOffset_t(t.m_uHitRef) } );
		}

		Check ( pWriter->Finish(sError) );
	}
	{
		std::ofstream tFile ( sFile, std::ios::binary | std::ios::trunc );
		tFile.write ( reinterpret_cast<const char *>(tOutput.m_dData.data()), tOutput.m_dData.size() );
		Check ( bool(tFile) );
	}

	CSphString sReadError;
	DataReaderFactoryPtr_c pFactory ( NewProxyReader ( sFile, sReadError, DataReaderFactory_c::DOCS, 1024, eAccess ) );
	Check ( bool(pFactory) );
	TestBlockRows ( pFactory, dStarts[0], dExpected[0], bRestricted ? 1U : UINT32_MAX, !bRestricted && uShape!=2 );
	for ( bool bProbe : { false, true } )
		TestAndProducerHitRefs ( pFactory, dStarts, dExpected, bRestricted, tBase, bProbe );
	for ( unsigned mode=0; mode<4; ++mode )
	{
		std::array<CountingQword_c,3> dWords;
		AndProducerSetup_t tSetup;
		tSetup.m_iCapacity = 257;
		tSetup.m_tPayloads = { bool(mode & 1), bool(mode & 2) };
		for ( unsigned i=0; i<3; ++i )
		{
			dWords[i].SetDocReader(pFactory);
			dWords[i].m_iDocs = int(dExpected[i].size());
			dWords[i].SeekDocReader ( dStarts[i], 0 );
			AndProducerTerm_t tTerm;
			tTerm.m_pQword = &dWords[i];
			tTerm.m_tFields.Assign32 ( bRestricted ? 1U<<(i%2) : UINT32_MAX );
			tSetup.m_dTerms.push_back(tTerm);
		}

		unsigned iExpected = 0;
		unsigned iSeen = 0;
		RowID_t tMin = tBase+17;
		uint64_t uEnd = std::min ( uint64_t(INVALID_ROWID), uint64_t(dExpected[0].back().m_tRowID)-3 );
		tSetup.m_tMin = tMin;
		tSetup.m_uEnd = RowID_t(uEnd);
		auto pProducer = CreateAndProducer(tSetup);
		Check ( bool(pProducer) );

		for ( unsigned turn=0; ; ++turn )
		{
			Check ( turn<10000 );

			pProducer->HintRowID(tMin);
			auto tRows = pProducer->NextCandidates ( int(turn%3==0 ? 1 : turn%3==1 ? 31 : 257) );
			if ( !tRows.m_iCount )
				break;

			for ( unsigned iTerm=0; iTerm<3; ++iTerm )
			{
				const auto & dCounts = dWords[iTerm].GetDecodeCounts();
				if ( !(mode & 1) )
					Check ( !dCounts[2] );

				if ( !(mode & 2) )
					Check ( !dCounts[3] );

				const auto * dDocs = pProducer->ReadPayloads(iTerm);
				Check(dDocs);
				for ( int j=0; j<tRows.m_iCount; ++j )
				{
					auto pExpected = std::lower_bound ( dExpected[iTerm].begin(), dExpected[iTerm].end(), tRows.m_pRows[j], [] ( const QwordDoc_t & t, RowID_t r ) { return t.m_tRowID<r; } );
					Check ( pExpected!=dExpected[iTerm].end() && pExpected->m_tRowID==dDocs[j].m_tRowID );
					Check ( dDocs[j].m_uFields==pExpected->m_uFields );
					Check ( dDocs[j].m_uMatchHits==((mode & 1) ? pExpected->m_uMatchHits : 0) );
					Check ( dDocs[j].m_iHitlistPos==((mode & 2) ? pExpected->m_iHitlistPos : 0) );
				}
			}

			for ( int j=0; j<tRows.m_iCount; ++j )
			{
				bool bFound = false;
				while ( iExpected<2051 )
				{
					unsigned i = iExpected++;
					RowID_t tRow = dExpected[0][i].m_tRowID;
					if ( tRow<tMin || i%7==0 || i%17==0 || (i>700 && i<1250) || (bRestricted && i%2) )
						continue;

					Check ( tRows.m_pRows[j]==tRow && tRow<uEnd );
					++iSeen;
					bFound = true;
					break;
				}

				Check(bFound);
			}

			if ( turn%5==0 )
				tMin = RowID_t(std::min ( uEnd, uint64_t(tRows.m_pRows[tRows.m_iCount-1])+19 ));
		}

		Check ( iSeen>0 );
		for ( unsigned i=iExpected; i<2051; ++i )
			Check ( dExpected[0][i].m_tRowID<tMin || dExpected[0][i].m_tRowID>=uEnd || i%7==0 || i%17==0 || (i>700 && i<1250) || (bRestricted && i%2) );

		Check ( !pProducer->NextCandidates(31).m_iCount );
		for ( const auto & tWord : dWords )
			Check ( !tWord.GetReadError() && !tWord.m_uCalls );

		// The lead fixture is dense throughout; followers have deliberately sparse gaps.
		if ( !bRestricted && uShape!=2 )
			Check ( !dWords[0].GetDecodeCounts()[0] );
	}

	// Exclusion may cross multiple negative leaves while positive payloads stay
	// pinned. Check dense/sparse shapes, fields, empty negatives and short batches.
	for ( unsigned mode=0; mode<4; ++mode )
	{
		std::array<CountingQword_c,3> dWords;
		AndProducerSetup_t tSetup;
		tSetup.m_iCapacity = 31;
		tSetup.m_tMin = tBase;
		tSetup.m_tPayloads = { true, true };
		unsigned iPositive = mode==1 ? 2 : 1;
		for ( unsigned i=0; i<3; ++i )
		{
			dWords[i].SetDocReader(pFactory);
			dWords[i].m_iDocs = mode==3 && i>=iPositive ? 0 : int(dExpected[i].size());
			dWords[i].SeekDocReader ( dStarts[i], 0 );

			AndProducerTerm_t tTerm;
			tTerm.m_pQword = &dWords[i];
			tTerm.m_tFields.Assign32 ( bRestricted ? 1U<<(i%2) : UINT32_MAX );
			if ( i<iPositive )
				tSetup.m_dTerms.push_back(tTerm);
			else if ( mode!=2 || i==1 )
				tSetup.m_dExcluded.push_back(tTerm);
		}

		auto pProducer = CreateAndProducer(tSetup);
		Check ( bool(pProducer) );

		std::vector<RowID_t> dRows;
		for ( const auto & tDoc : dExpected[0] )
		{
			bool bKeep = true;
			for ( unsigned i=0; i<3; ++i )
			{
				if ( mode==2 && i==2 )
					continue;

				auto p = std::lower_bound ( dExpected[i].begin(), dExpected[i].end(), tDoc.m_tRowID, [] ( const QwordDoc_t & t, RowID_t r ) { return t.m_tRowID<r; } );
				bool bMatch = p!=dExpected[i].end() && p->m_tRowID==tDoc.m_tRowID && (!bRestricted || (p->m_uFields & (1U<<(i%2))));
				if ( mode==3 && i>=iPositive )
					bMatch = false;

				bKeep &= i<iPositive ? bMatch : !bMatch;
			}

			if ( bKeep )
				dRows.push_back(tDoc.m_tRowID);
		}

		size_t iExpected = 0;
		RowID_t tMin = tBase;
		for ( unsigned turn=0; ; ++turn )
		{
			Check ( turn<10000 );

			pProducer->HintRowID(tMin);
			auto tRows = pProducer->NextCandidates ( turn%2 ? 31 : 1 );
			if ( !tRows.m_iCount )
				break;

			const auto * dDocs = pProducer->ReadPayloads(0);
			Check(dDocs);
			for ( int i=0; i<tRows.m_iCount; ++i )
			{
				while ( iExpected<dRows.size() && dRows[iExpected]<tMin )
					++iExpected;

				Check ( iExpected<dRows.size() && tRows.m_pRows[i]==dRows[iExpected++] );

				auto p = std::lower_bound ( dExpected[0].begin(), dExpected[0].end(), tRows.m_pRows[i], [] ( const QwordDoc_t & t, RowID_t r ) { return t.m_tRowID<r; } );
				Check ( p!=dExpected[0].end() && dDocs[i].m_iHitlistPos==p->m_iHitlistPos && dDocs[i].m_uMatchHits==p->m_uMatchHits );
			}

			if ( turn%5==0 )
				tMin = RowID_t(uint64_t(tRows.m_pRows[tRows.m_iCount-1])+19);
		}

		while ( iExpected<dRows.size() && dRows[iExpected]<tMin )
			++iExpected;

		Check ( iExpected==dRows.size() );
		for ( unsigned i=iPositive; i<3; ++i )
			Check ( !dWords[i].GetDecodeCounts()[2] && !dWords[i].GetDecodeCounts()[3] );
	}

	// An interrupted negative must not expose any unchecked positive candidates.
	{
		CountingQword_c tPositive, tNegative;
		tPositive.SetDocReader(pFactory);
		tNegative.SetDocReader(pFactory);
		tPositive.m_iDocs = int(dExpected[0].size());
		tNegative.m_iDocs = int(dExpected[1].size());
		tPositive.SeekDocReader ( dStarts[0], 0 );
		tNegative.SeekDocReader ( dStarts[1], 0 );

		int iCalls = 0;
		PostingWindowContext_c tStop { &iCalls, [] ( void * p ) { ++*static_cast<int *>(p); return false; }, nullptr };
		tNegative.m_pWindowContext = &tStop;
		FieldMask_t tFields;
		tFields.SetAll();

		AndProducerSetup_t tSetup;
		tSetup.m_dTerms = { { &tPositive, tFields } };
		tSetup.m_dExcluded = { { &tNegative, tFields } };
		tSetup.m_tMin = tBase;
		tSetup.m_iCapacity = 31;
		auto pProducer = CreateAndProducer(tSetup);
		Check ( bool(pProducer) );
		Check ( !pProducer->NextCandidates(31).m_iCount && iCalls==1 );
		Check ( !pProducer->NextCandidates(31).m_iCount && iCalls==1 );
	}

	// Intersecting and probing must not invalidate payloads, even after the last
	// posting in the leaf was consumed. A fresh view after reset must work too.
	CountingQword_c tWord;
	tWord.SetDocReader(pFactory);
	tWord.m_iDocs = int(dExpected[0].size());
	for ( unsigned iTry=0; iTry<3; ++iTry )
	{
		tWord.Reset();
		tWord.m_iDocs = int(dExpected[0].size());
		tWord.SeekDocReader ( dStarts[0], 0 );

		auto pCursor = tWord.CreatePostingBlock ( UINT32_MAX, {} );
		PostingLeaf_t tLeaf;
		Check ( pCursor->Prepare ( tBase+3, tLeaf ) );

		RowID_t tLast = RowID_t(tLeaf.m_uEnd-1);
		DWORD dBits[MatchWindow_t::WORDS];
		std::fill_n ( dBits, MatchWindow_t::WORDS, UINT32_MAX );

		MatchWindow_t tWindow { tLast, tLast, tLeaf.m_uEnd };
		if ( iTry==1 )
		{
			RowID_t dRows[MatchWindow_t::ROWS];
			Check ( pCursor->ReadRows ( tWindow, dRows )==1 && dRows[0]==tLast );
		} else
			Check ( pCursor->Intersect ( tWindow, dBits )==1 );
		Check ( pCursor->FilterRows ( &tLast, 1 )==1 );
		Check ( !tWord.GetDecodeCounts()[2] && !tWord.GetDecodeCounts()[3] );

		QwordDoc_t tDoc;
		Check ( pCursor->ReadPayloads ( &tLast, 1, &tDoc, true, true ) );
		Check ( tDoc.m_tRowID==tLast && tDoc.m_uMatchHits==dExpected[0][255].m_uMatchHits && tDoc.m_iHitlistPos==dExpected[0][255].m_iHitlistPos );

		// Payload gathering may revisit earlier rows after membership consumed the leaf.
		RowID_t dRevisited[] { dExpected[0][0].m_tRowID, tLast };
		Check ( pCursor->FilterRows ( dRevisited, 2 )==2 );

		QwordDoc_t dRevisitedDocs[2];
		Check ( pCursor->ReadPayloads ( dRevisited, 2, dRevisitedDocs, true, true ) );
		Check ( dRevisitedDocs[0].m_tRowID==dExpected[0][0].m_tRowID && dRevisitedDocs[0].m_iHitlistPos==dExpected[0][0].m_iHitlistPos );
		Check ( dRevisitedDocs[1].m_tRowID==tLast && dRevisitedDocs[1].m_iHitlistPos==dExpected[0][255].m_iHitlistPos );
		Check ( pCursor->ReadPayloads ( dRevisited, 1, dRevisitedDocs, false, true ) );
		Check ( dRevisitedDocs[0].m_iHitlistPos==dExpected[0][0].m_iHitlistPos && !dRevisitedDocs[0].m_uMatchHits );

	}

	int iCalls = 0;
	PostingWindowContext_c tContext { &iCalls, [] ( void * p ) { return ++*static_cast<int *>(p)<3; }, nullptr };
	tWord.Reset();
	tWord.m_iDocs = int(dExpected[0].size());
	tWord.SeekDocReader ( dStarts[0], 0 );

	auto dCountsBefore = tWord.GetDecodeCounts();
	FieldMask_t tFields;
	tFields.SetAll();

	AndProducerSetup_t tSetup;
	tSetup.m_dTerms = { { &tWord, tFields } };
	tSetup.m_tContext = tContext;
	tSetup.m_tMin = tBase;
	tSetup.m_iCapacity = 31;
	auto pStopped = CreateAndProducer(tSetup);
	Check ( bool(pStopped) );
	Check ( !pStopped->NextCandidates(31).m_iCount );

	int iStopped = iCalls;
	Check ( !pStopped->NextCandidates(31).m_iCount && iCalls==iStopped );
	Check ( tWord.GetDecodeCounts()==dCountsBefore );
}


static void TestQuorum()
{
	uint32_t uSeed = 17;
	for ( int iThreshold=1; iThreshold<=32; ++iThreshold )
	{
		PostingQuorum_c tQuorum(iThreshold);
		for ( int iRound=0; iRound<2; ++iRound )
		{
			tQuorum.Reset();

			unsigned char dCounts[MatchWindow_t::ROWS] {};
			DWORD dInput[MatchWindow_t::WORDS], dOutput[MatchWindow_t::WORDS];
			Check ( !tQuorum.Finish(dOutput) );
			for ( int iTerm=0; iTerm<32; ++iTerm )
			{
				for ( int i=0; i<MatchWindow_t::WORDS; ++i )
				{
					uSeed = uSeed*1664525u+1013904223u;
					dInput[i] = i%3==0 ? UINT32_MAX : i%3==1 ? 0 : uSeed;
					for ( int j=0; j<32; ++j )
						dCounts[i*32+j] += (dInput[i]>>j)&1;
				}

				tQuorum.Add(dInput);

				bool bAny = tQuorum.Finish(dOutput);
				bool bExpected = false;
				for ( int i=0; i<MatchWindow_t::ROWS; ++i )
				{
					bool bMatch = dCounts[i]>=iThreshold;
					Check ( bool((dOutput[i/32]>>(i%32))&1)==bMatch );
					bExpected |= bMatch;
				}

				Check ( bAny==bExpected );
			}
		}
	}
}


template<typename QWORD>
static void TestHitReader ( const char * sFile, std::initializer_list<FileAccess_e> dAccess )
{
	std::vector<std::vector<DWORD>> dHits { {1,127,128,16384,0x1fffff,0x10000000,UINT32_MAX}, {}, {}, {1}, {1,2} };
	for ( unsigned i=0; i<9000; ++i )
		dHits[1].push_back(i+1);

	std::vector<BYTE> dBytes(postings::FILE_HEADER_SIZE);
	std::vector<SphOffset_t> dStarts;
	std::vector<std::vector<SphOffset_t>> dPositions;
	for ( const auto & dDoc : dHits )
	{
		dStarts.push_back(dBytes.size());
		dPositions.emplace_back();

		DWORD uPrevious = 0;
		for ( DWORD uHit : dDoc )
		{
			ZipValueBE ( [&dBytes] ( BYTE uByte ) { dBytes.push_back(uByte); }, uHit-uPrevious );
			dPositions.back().push_back(dBytes.size());
			uPrevious = uHit;
		}

		dBytes.push_back(0);
		dPositions.back().push_back(dBytes.size());
	}

	{
		std::ofstream tFile ( sFile, std::ios::binary | std::ios::trunc );
		tFile.write ( reinterpret_cast<const char *>(dBytes.data()), dBytes.size() );
		Check ( bool(tFile) );
	}

	QWORD tWord ( false, false, 0 );
	tWord.m_bHasHitlist = true;

	// Rebind the same qword across mapped and buffered readers, including the map tail.
	for ( auto eAccess : dAccess )
	{
		CSphString sError;
		DataReaderFactoryPtr_c pFactory ( NewProxyReader ( sFile, sError, DataReaderFactory_c::HITS, 1024, eAccess ) );
		Check ( bool(pFactory) );
		tWord.SetHitReader(pFactory);
		tWord.SeekHitReader ( 1, 0 );
		Check ( tWord.GetHitReaderPos()==postings::FILE_HEADER_SIZE );
		Check ( tWord.GetNextHit()==EMPTY_HIT );
		tWord.m_bHasHitlist = false;
		tWord.SeekHitlist(dStarts[0]);
		Check ( tWord.GetNextHit()==EMPTY_HIT );
		tWord.m_bHasHitlist = true;

		for ( bool bReverse : {false,true} )
			for ( size_t i=0; i<dHits.size(); ++i )
			{
				size_t iDoc = bReverse ? dHits.size()-i-1 : i;
				tWord.Reset();
				tWord.SeekHitlist(dStarts[iDoc]);
				Check ( tWord.GetHitReaderPos()==dStarts[iDoc] );
				for ( size_t j=0; j<dHits[iDoc].size(); ++j )
				{
					Check ( tWord.GetNextHit()==dHits[iDoc][j] );
					Check ( tWord.GetHitReaderPos()==dPositions[iDoc][j] );
				}

				Check ( tWord.GetNextHit()==EMPTY_HIT );
				Check ( tWord.GetHitReaderPos()==dPositions[iDoc].back() );
				Check ( tWord.GetNextHit()==EMPTY_HIT && !tWord.GetReadError() );
			}

		const uint64_t uTriple = postings::INLINE_HIT | (uint64_t(15)<<40) | (uint64_t(8)<<32) | 0x01000002;
		tWord.SeekHitlist(uTriple);
		Check ( tWord.GetNextHit()==0x01000002 );
		tWord.SeekHitlist(uTriple);
		Check ( tWord.GetNextHit()==0x01000002 && tWord.GetNextHit()==0x01000004 );
		Check ( tWord.GetNextHit()==0x01800007 && tWord.GetNextHit()==EMPTY_HIT );

		for ( DWORD uHit : {1u,127u,128u,0x800001u,0xff800123u} )
		{
			tWord.SeekHitlist ( postings::INLINE_HIT | uHit );
			Check ( tWord.GetNextHit()==uHit );
			Check ( tWord.GetNextHit()==EMPTY_HIT && tWord.GetNextHit()==EMPTY_HIT );
			tWord.SeekHitlist ( postings::INLINE_HIT | uHit );
			tWord.SeekHitlist(dStarts[0]);
			Check ( tWord.GetNextHit()==dHits[0][0] );
			tWord.SeekHitlist ( postings::INLINE_HIT | uHit );
			tWord.Reset();
			Check ( tWord.GetNextHit()==EMPTY_HIT );
		}

		// A failed doclist open must also prevent a later hit seek from reviving the qword.
		tWord.SetDocReader(pFactory);
		tWord.SeekDocReader ( 1, 0 );
		Check ( tWord.GetNextDoc().m_tRowID==INVALID_ROWID && tWord.GetReadError() );
		tWord.SeekHitlist(dStarts[0]);
		Check ( tWord.GetNextHit()==EMPTY_HIT && tWord.GetReadError() );
		tWord.Reset();
		tWord.SeekHitlist(dStarts[0]);
		Check ( tWord.GetNextHit()==dHits[0][0] && !tWord.GetReadError() );
		tWord.Reset();
	}
}


int main ( int argc, char ** argv )
{
	TestQuorum();

	if ( argc!=2 )
		return 2;

	TestHitReader<BlockIndexQword_c> ( argv[1], {FileAccess_e::MMAP,FileAccess_e::FILE,FileAccess_e::MMAP} );
	TestHitReader<BlockIndexQword_T<true>> ( argv[1], {FileAccess_e::MMAP,FileAccess_e::MMAP} );
	TestHitReader<BlockIndexQword_T<false>> ( argv[1], {FileAccess_e::FILE,FileAccess_e::FILE} );

	for ( unsigned n : { 1u, 2u, 3u, 4u, 8u, 16u, 17u, 127u, 128u, 255u, 256u, 257u, 513u, 1025u } )
		for ( int iPayload : { 0, 1, 2 } )
			for ( auto eAccess : { FileAccess_e::MMAP, FileAccess_e::FILE } )
				Test ( argv[1], n, iPayload, eAccess );

	for ( unsigned shape=0; shape<3; ++shape )
		for ( unsigned fields : { 1u, 2u, 33u } )
			for ( DWORD mask : { 0u, 1u, UINT32_MAX } )
				for ( RowID_t base : { 4093u, UINT32_MAX-(shape==0 ? 2050u : shape==1 ? 3075u : 198850u)-1 } )
					for ( auto access : { FileAccess_e::MMAP, FileAccess_e::FILE } )
						TestWindows ( argv[1], shape, fields, mask, base, access );

	for ( unsigned shape=0; shape<3; ++shape )
		TestWindows ( argv[1], shape, 33, 2, 4093, FileAccess_e::FILE, true );

	for ( unsigned shape=0; shape<3; ++shape )
		for ( auto access : { FileAccess_e::MMAP, FileAccess_e::FILE } )
			for ( bool restricted : { false, true } )
				for ( RowID_t base : { 4093u, UINT32_MAX-(shape==0 ? 2050u : shape==1 ? 3075u : 198850u)-1 } )
					TestBlockPayloads ( argv[1], shape, access, restricted, base );

	Check ( !std::remove(argv[1]) );
	std::cout << g_uChecks << " qword batch checks passed\n";
}
