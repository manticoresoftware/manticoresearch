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

#pragma once

#include "send_files.h"

#include "std/ints.h"
#include "std/string.h"
#include "coroutine.h"
#include "cluster_file_reserve.h"
#include "std/refcounted_mt.h"


class CSphIndex;
class ServedIndex_c;

enum class FileOp_e : BYTE {
	COPY_FILE,
	COPY_BUFFER,
	VERIFY_FILE
};

struct FileOp_t
{
	FileOp_e m_eOp { FileOp_e::COPY_FILE };
	int64_t m_iOffFile { 0 };
	int m_iOffBuf { 0 };
	int64_t m_iSize { 0 };
};

enum class WriteResult_e : BYTE {
	OK,
	WRITE_FAILED,
	VERIFY_FAILED
};

uint64_t DoubleStringKey ( const CSphString& sFirst, const CSphString& sSecond );

// the key of a table's files in a transfer asked for by join uJoinId (0: none) of the node which gets them. A donor of
// an earlier join then finds no state to write to
uint64_t WriterKey ( const CSphString& sCluster, const CSphString& sIndex, uint64_t uJoinId );

class RecvState_c : public ISphRefcountedMT
{
public:
	WriteResult_e Write ( int iFile, const CSphVector<FileOp_t>& dOps, const VecTraits_T<BYTE>& dBuf ) EXCLUDES ( m_tLock );
	MergeState_t* Flush () EXCLUDES ( m_tLock );
	// a file which has to come and has not passed its check, or was written after it did; -1 when there is none
	int FindUnverified () EXCLUDES ( m_tLock );
	void SetMerge ( const SyncSrc_t& tSync, const SyncDst_t& tRes, const CSphString& sIndexPath, const VecTraits_T<CSphString>& dFilesRef ) EXCLUDES ( m_tLock );
	// the transfer is over: closes the writers, removes what is still staged and releases the saves of the table
	void Cancel() EXCLUDES ( m_tLock );
	// a ProhibitSave() on the served table for this transfer, which Cancel() releases unless the table was replaced
	void NoteProhibitSave ( const CSphString& sCluster, uint64_t uJoinId, const CSphString& sIndex, const ServedIndex_c* pServed ) EXCLUDES ( m_tLock );
	bool HoldsForJoin ( const CSphString& sCluster, uint64_t uKeptJoinId ) EXCLUDES ( m_tLock );

private:
	bool SetFile ( int iFile, bool bRestart ) REQUIRES ( m_tLock );
	bool CmdCopyFile ( int64_t iOff, int64_t iSize ) REQUIRES ( m_tLock );
	bool CmdCopyBuffer ( int64_t iOffFile, const VecTraits_T<BYTE>& dBuf, int iOffBuf, int64_t iSize ) REQUIRES ( m_tLock );
	WriteResult_e CmdVerifyFile ( int iFile ) REQUIRES ( m_tLock );
	bool VerifyHashWriter () REQUIRES ( m_tLock );
	// Close() which keeps the written file; false, with TlsMsg, when it could not be written
	bool CloseKeepingFile() REQUIRES ( m_tLock );
	void Close() REQUIRES ( m_tLock );
	bool CheckFiles ( bool bSeekReader, int64_t iOff ) REQUIRES ( m_tLock );
	[[nodiscard]] inline const char* GetFilename() const noexcept REQUIRES ( m_tLock )
	{
		return ( ( m_iFile == -1 || !m_pMerge ) ? "" : m_pMerge->m_dFilesNew[m_iFile].cstr() );
	}

private:
	Threads::Coro::Mutex_c m_tLock; // prevent writing to same file from multiple clients

	std::unique_ptr<WriterWithHash_c> m_pWriter GUARDED_BY ( m_tLock );
	std::unique_ptr<CSphAutoreader> m_pReader GUARDED_BY ( m_tLock );
	std::unique_ptr<MergeState_t> m_pMerge GUARDED_BY ( m_tLock );
	CSphBitvec m_dUnverified GUARDED_BY ( m_tLock ); // by file of m_pMerge: has to come or was opened, no check passed since
	CSphString m_sError; // writer need a string to put error message there

	int m_iFile GUARDED_BY ( m_tLock ) { -1 };
	int m_bFileRestarted GUARDED_BY ( m_tLock ) { false };

	CSphString m_sCluster GUARDED_BY ( m_tLock );
	CSphString m_sIndex GUARDED_BY ( m_tLock );
	uint64_t m_uJoinId GUARDED_BY ( m_tLock ) { 0 };
	const CSphIndex* m_pHeld GUARDED_BY ( m_tLock ) { nullptr }; // the table which is held, only compared with
	int64_t m_iHeldId GUARDED_BY ( m_tLock ) { 0 };
	int m_iProhibits GUARDED_BY ( m_tLock ) { 0 };
};

namespace RecvState {

using RefPtr_t = RefCountedRefPtr_T<RecvState_c>;
RefPtr_t GetState ( uint64_t tWriterKey );
RefPtr_t FindState ( uint64_t tWriterKey ); // pin an existing state; a late packet must not recreate one
void Free ( uint64_t tWriterKey );
bool HasState ( uint64_t tWriterKey );
// frees what the last transfer of the table left: it would write into the same files
void StartTransfer ( uint64_t uTable, uint64_t tWriterKey );
// ends the transfers which hold a table for a join of the cluster, but for the join it waits for now
void FreeJoinStates ( const CSphString& sCluster );

}
