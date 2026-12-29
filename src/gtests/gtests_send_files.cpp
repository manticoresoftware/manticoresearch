//
// Copyright (c) 2017-2026, Manticore Software LTD (https://manticoresearch.com)
// Copyright (c) 2001-2016, Andrew Aksyonoff
// Copyright (c) 2008-2016, Sphinx Technologies Inc
// All rights reserved
//
// This program is free software; you can redistribute it and/or modify
// it under the terms of the GNU General Public License. You should have
// received a copy of the GPL license along with this program; if you
// did not, you can find it at http://www.gnu.org
//

#include <gtest/gtest.h>
#include "replication/send_files.h"
#include "replication/cluster_file_reserve.h"
#include "replication/recv_state.h"
#include "coroutine.h"
#include "digest_sha1.h"
#include "fileutils.h"
#include "searchdha.h"
#include "replication/cluster_sst_progress.h"
#include <thread>

TEST ( SstHashLayout, PreferredLayoutFits )
{
	for ( int64_t iMaxHashes : { 9, 10 } )
	{
		SCOPED_TRACE ( iMaxHashes );
		CSphFixedVector<FileChunks_t> dFiles { 3 };
		dFiles[0] = { 0, 0, 1 };
		dFiles[1] = { 7, 0, 7 };
		dFiles[2] = { 10000, 0, 2048 };
		FileSyncLayout_t tLayout { dFiles };
		tLayout.m_iMaxHashes = iMaxHashes;
		tLayout.m_iBufferSize = 8192;

		ASSERT_TRUE ( AdjustFileSyncLayout ( tLayout ) ) << tLayout.m_sError.cstr();
		EXPECT_EQ ( tLayout.m_iHashes, 9 );
		EXPECT_EQ ( tLayout.m_iMaxChunkBytes, 2048 );
		EXPECT_EQ ( dFiles[0].m_iChunkBytes, 1 );
		EXPECT_EQ ( dFiles[1].m_iChunkBytes, 7 );
		EXPECT_EQ ( dFiles[2].m_iChunkBytes, 2048 );
		EXPECT_EQ ( dFiles[0].m_iHashStartItem, 3 );
		EXPECT_EQ ( dFiles[1].m_iHashStartItem, 3 );
		EXPECT_EQ ( dFiles[2].m_iHashStartItem, 4 );
	}
}


TEST ( SstHashLayout, MinimumFloorRetainsFittingCount )
{
	CSphFixedVector<FileChunks_t> dFiles { 1 };
	dFiles[0] = { 10000, 0, 2048 };
	FileSyncLayout_t tLayout { dFiles };
	tLayout.m_iMaxHashes = 4;
	tLayout.m_iBufferSize = 8192;

	// 3334 fits; the final probe at 3333 needs one more hash.
	ASSERT_TRUE ( AdjustFileSyncLayout ( tLayout ) ) << tLayout.m_sError.cstr();
	EXPECT_EQ ( dFiles[0].m_iChunkBytes, 3334 );
	EXPECT_EQ ( dFiles[0].m_iHashStartItem, 1 );
	EXPECT_EQ ( tLayout.m_iHashes, 4 );
	EXPECT_EQ ( tLayout.m_iMaxChunkBytes, 3334 );
}


TEST ( SstHashLayout, OnlyMaximumFloorFits )
{
	CSphFixedVector<FileChunks_t> dFiles { 1 };
	dFiles[0] = { 8192, 0, 2048 };
	FileSyncLayout_t tLayout { dFiles };
	tLayout.m_iMaxHashes = 3;
	tLayout.m_iBufferSize = 4096;

	ASSERT_TRUE ( AdjustFileSyncLayout ( tLayout ) ) << tLayout.m_sError.cstr();
	EXPECT_EQ ( dFiles[0].m_iChunkBytes, 4096 );
	EXPECT_EQ ( dFiles[0].m_iHashStartItem, 1 );
	EXPECT_EQ ( tLayout.m_iHashes, 3 );
	EXPECT_EQ ( tLayout.m_iMaxChunkBytes, 4096 );
}


TEST ( SstHashLayout, ImpossibleLayoutPreservesRecords )
{
	CSphFixedVector<FileChunks_t> dFiles { 2 };
	dFiles[0] = { 8192, 42, 2048 };
	dFiles[1] = { 7, 43, 7 };
	FileSyncLayout_t tLayout { dFiles };
	tLayout.m_iMaxHashes = 4;
	tLayout.m_iBufferSize = 4096;

	ASSERT_FALSE ( AdjustFileSyncLayout ( tLayout ) );
	EXPECT_STREQ ( tLayout.m_sError.cstr(), "SST metadata is too large: FILE_RESERVE requires at least 5 hashes and exceeds the safe hash budget of 4 hashes for the 128 MiB cluster packet limit" );
	EXPECT_EQ ( dFiles[0].m_iFileSize, 8192 );
	EXPECT_EQ ( dFiles[0].m_iChunkBytes, 2048 );
	EXPECT_EQ ( dFiles[0].m_iHashStartItem, 42 );
	EXPECT_EQ ( dFiles[1].m_iFileSize, 7 );
	EXPECT_EQ ( dFiles[1].m_iChunkBytes, 7 );
	EXPECT_EQ ( dFiles[1].m_iHashStartItem, 43 );
	EXPECT_EQ ( tLayout.m_iHashes, 0 );
	EXPECT_EQ ( tLayout.m_iMaxChunkBytes, 0 );
}


TEST ( SstHashLayout, OneHashOverBudgetKeepsMixedOffsets )
{
	CSphFixedVector<FileChunks_t> dFiles { 3 };
	dFiles[0] = { 0, 0, 1 };
	dFiles[1] = { 7, 0, 7 };
	dFiles[2] = { 10000, 0, 2048 };
	FileSyncLayout_t tLayout { dFiles };
	tLayout.m_iMaxHashes = 8;
	tLayout.m_iBufferSize = 8192;

	// Preferred layout needs nine hashes; only the large file needs adjustment.
	ASSERT_TRUE ( AdjustFileSyncLayout ( tLayout ) ) << tLayout.m_sError.cstr();
	EXPECT_EQ ( tLayout.m_iHashes, 8 );
	EXPECT_EQ ( tLayout.m_iMaxChunkBytes, 2500 );
	EXPECT_EQ ( dFiles[0].m_iChunkBytes, 1 );
	EXPECT_EQ ( dFiles[1].m_iChunkBytes, 7 );
	EXPECT_EQ ( dFiles[2].m_iChunkBytes, 2500 );
	EXPECT_EQ ( dFiles[0].m_iHashStartItem, 3 );
	EXPECT_EQ ( dFiles[1].m_iHashStartItem, 3 );
	EXPECT_EQ ( dFiles[2].m_iHashStartItem, 4 );
}


TEST ( SstFileNames, AcceptsBasenames )
{
	EXPECT_TRUE ( IsReplicationFileName ( "products" ) );
	EXPECT_TRUE ( IsReplicationFileName ( "products.meta" ) );
	EXPECT_TRUE ( IsReplicationFileName ( "products.0.spa" ) );
}


TEST ( SstFileNames, RejectsPaths )
{
	for ( const char * szName : { "", ".", "..", "/", "\\", "../", "..\\", "./", ".\\", "../products", "dir/products", "/tmp/products", "products/", "..\\products", "dir\\products", "products\\" } )
	{
		SCOPED_TRACE ( szName );
		EXPECT_FALSE ( IsReplicationFileName ( szName ) );
	}
}


// a received file is hashed once, when its sender says it is complete: a write which comes after that has to be noticed
TEST ( RecvState, FileWrittenAfterItsCheck )
{
	Threads::CallCoroutine ( []
	{
		char sFile[] = "what the donor sends";
		char sOther[] = "what an old one sent";
		static_assert ( sizeof ( sFile )==sizeof ( sOther ) );
		const int iLen = sizeof ( sFile ) - 1;

		CSphString sStaged;
		sStaged.SetSprintf ( "%sgtest_recv_state.new", testing::TempDir().c_str() );

		SyncSrc_t tSrc;
		tSrc.m_dChunks.Reset ( 1 );
		tSrc.m_dChunks[0] = { iLen, 0, iLen };
		tSrc.m_dHashes.Reset ( 1 );
		SHA1_c tHash;
		tHash.Init();
		tHash.Update ( (const BYTE *)sFile, iLen );
		tHash.Final ( tSrc.m_dHashes[0] );

		SyncDst_t tDst;
		tDst.m_dNodeChunksMask.Init ( 1 );
		tDst.m_dRemotePaths.Add ( sStaged );
		StrVec_t dFilesRef;
		dFilesRef.Add ( "gtest_recv_state.none" );

		CSphRefcountedPtr<RecvState_c> pState { new RecvState_c };
		pState->SetMerge ( tSrc, tDst, sStaged, dFilesRef );
		// the file has to come
		EXPECT_EQ ( pState->FindUnverified(), 0 );

		auto fnSend = [&pState, iLen] ( char * sContent, bool bComplete )
		{
			CSphVector<FileOp_t> dOps;
			auto & tCopy = dOps.Add();
			tCopy.m_eOp = FileOp_e::COPY_BUFFER;
			tCopy.m_iSize = iLen;
			if ( bComplete )
				dOps.Add().m_eOp = FileOp_e::VERIFY_FILE;
			return pState->Write ( 0, dOps, VecTraits_T<BYTE> ( (BYTE *)sContent, iLen ) );
		};

		EXPECT_EQ ( fnSend ( sFile, true ), WriteResult_e::OK );
		EXPECT_EQ ( pState->FindUnverified(), -1 );

		// the write itself is done as before: a sender repeats a packet when the reply got lost
		EXPECT_EQ ( fnSend ( sOther, false ), WriteResult_e::OK );
		EXPECT_EQ ( pState->FindUnverified(), 0 );

		TlsMsg::ResetErr();
		EXPECT_EQ ( fnSend ( sFile, true ), WriteResult_e::OK ) << TlsMsg::szError();
		EXPECT_EQ ( pState->FindUnverified(), -1 );

		// a packet from the middle of a file comes twice
		auto fnPart = [&pState, iLen] ( char * sContent, int iOff, int iSize, bool bComplete )
		{
			CSphVector<FileOp_t> dOps;
			auto & tCopy = dOps.Add();
			tCopy.m_eOp = FileOp_e::COPY_BUFFER;
			tCopy.m_iOffFile = iOff;
			tCopy.m_iOffBuf = iOff;
			tCopy.m_iSize = iSize;
			if ( bComplete )
				dOps.Add().m_eOp = FileOp_e::VERIFY_FILE;
			return pState->Write ( 0, dOps, VecTraits_T<BYTE> ( (BYTE *)sContent, iLen ) );
		};
		const int iHalf = iLen / 2;
		TlsMsg::ResetErr();
		EXPECT_EQ ( fnPart ( sFile, 0, iHalf, false ), WriteResult_e::OK ) << TlsMsg::szError();
		EXPECT_EQ ( fnPart ( sFile, iHalf, iLen - iHalf, false ), WriteResult_e::OK ) << TlsMsg::szError();
		EXPECT_EQ ( fnPart ( sFile, iHalf, iLen - iHalf, true ), WriteResult_e::OK ) << TlsMsg::szError();
		EXPECT_EQ ( pState->FindUnverified(), -1 );
		EXPECT_TRUE ( SyncSigVerify ( sStaged, tSrc.m_dHashes[0] ) ) << TlsMsg::szError();

		// the file of a writer which is open when the merge is handed out stays: a rollback renames it
		EXPECT_EQ ( fnSend ( sOther, false ), WriteResult_e::OK );
		std::unique_ptr<MergeState_t> pMerge { pState->Flush() };
		EXPECT_TRUE ( pMerge );
		EXPECT_EQ ( pState->FindUnverified(), 0 );
		EXPECT_TRUE ( sphFileExists ( sStaged.cstr() ) );
		EXPECT_EQ ( fnSend ( sOther, false ), WriteResult_e::WRITE_FAILED );
		TlsMsg::ResetErr();
		::unlink ( sStaged.cstr() );
	});
}

// two pushes of the donor may come to a joiner at once, while SHOW STATUS and the watcher of its join read
TEST ( SstProgress, PushesAndReadsAtOnce )
{
	constexpr int THREADS_OF_A_KIND = 2;
	constexpr int RUN_MS = 500;
	// long enough to be a block of its own on the heap
	const char * szTable = "a_table_with_a_rather_long_name";

	CSphRefcountedPtr<SstProgress_i> pProgress = CreateProgress();
	pProgress->Init ( SstProgress_i::Role_e::JOINER );

	std::atomic<bool> bStop { false };
	std::atomic<int> iWrongNames { 0 };
	std::vector<std::thread> dThreads;
	for ( int i = 0; i<THREADS_OF_A_KIND; ++i )
	{
		dThreads.emplace_back ( [&]
		{
			SstProgressStatus_t tPushed;
			tPushed.m_sTable = szTable;
			while ( !bStop )
				pProgress->UpdateFromRemote ( tPushed );
		});
		dThreads.emplace_back ( [&]
		{
			while ( !bStop )
			{
				SstProgressStatus_t tRead;
				pProgress->GetStatus ( tRead );
				if ( !tRead.m_sTable.IsEmpty() && tRead.m_sTable!=szTable )
					++iWrongNames;
			}
		});
	}

	std::this_thread::sleep_for ( std::chrono::milliseconds ( RUN_MS ) );
	bStop = true;
	for ( auto & tThread : dThreads )
		tThread.join();

	EXPECT_EQ ( iWrongNames.load(), 0 );
}

// a push of an earlier donation of the sender may reach a node which donates by now
TEST ( SstProgress, DonorIgnoresAPush )
{
	const char * szTable = "a_table_with_a_rather_long_name";
	CSphRefcountedPtr<SstProgress_i> pProgress = CreateProgress();
	pProgress->Init ( SstProgress_i::Role_e::DONOR );
	StrVec_t dTables;
	dTables.Add ( szTable );
	pProgress->CollectFilesStats ( dTables, 0, 1 );
	pProgress->SetTable ( szTable );
	pProgress->StageBegin ( SstStage_e::SEND_FILES );

	SstProgressStatus_t tPushed;
	tPushed.m_sTable = "another_table";
	tPushed.m_eCurrentStage = SstStage_e::CALC_SHA1;
	pProgress->UpdateFromRemote ( tPushed );

	SstProgressStatus_t tStatus;
	pProgress->GetStatus ( tStatus );
	EXPECT_STREQ ( tStatus.m_sTable.cstr(), szTable );
	EXPECT_EQ ( tStatus.m_eCurrentStage, SstStage_e::SEND_FILES );
}
