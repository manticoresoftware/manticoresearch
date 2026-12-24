//
// Copyright (c) 2026, Manticore Software LTD (https://manticoresearch.com)
// All rights reserved
//
// This program is free software; you can redistribute it and/or modify
// it under the terms of the GNU General Public License. You should have
// received a copy of the GPL license along with this program; if you
// did not, you can find it at http://www.gnu.org/
//

#include "backup.h"

#include "columnarlib.h"
#include "compressed_zstd_mysql.h"
#include "coroutine.h"
#include "daemon/notifier.h"
#include "dict/dict_base.h"
#include "fileio.h"
#include "fileutils.h"
#include "knnlib.h"
#include "searchdconfig.h"
#include "searchdha.h"
#include "searchdtask.h"
#include "secondarylib.h"
#include "sphinxjson.h"
#include "taskflushattrs.h"
#include "tasksavestate.h"

#include <ctime>
#include <sys/stat.h>

#if !_WIN32
#include <unistd.h>
#endif

using namespace Threads;

static constexpr int BACKUP_COPY_THREADS = 4;
static constexpr int BACKUP_DIR_MODE = 0755;
// manticore-backup restores only backups of its own major version
static const char * BACKUP_FORMAT_VERSION = "1.0.0";
static const char * SHARD_TABLE_PREFIX = "system.";
static const char * BACKUP_DATA_DIR = "data/";
static constexpr int BACKUP_SHUTDOWN_POLL_MS = 50;

static std::atomic<int> g_iBackups { 0 };

struct RunningBackup_t : ISphNoncopyable
{
	RunningBackup_t() { ++g_iBackups; }
	~RunningBackup_t() { --g_iBackups; }
};

void ShutdownBackups()
{
	while ( g_iBackups )
	{
		sd::extend30s();
		sphSleepMsec ( BACKUP_SHUTDOWN_POLL_MS );
	}
}

// a rewritten file gets a new inode, a removed one has none; in-place updates such as kills keep it
static int64_t FileIdentity ( const CSphString & sFile )
{
	struct_stat tStat;
	return stat ( sFile.cstr(), &tStat ) ? -1 : (int64_t)tStat.st_ino;
}

static CSphMutex g_tHeldTablesLock;
static StrVec_t g_dHeldTables GUARDED_BY ( g_tHeldTablesLock ); // one entry per backup which holds the table

bool IsTableInBackup ( const CSphString & sName )
{
	ScopedMutex_t tLock ( g_tHeldTablesLock );
	return g_dHeldTables.Contains ( sName );
}

static void SetTableHeld ( const CSphString & sName, bool bHeld )
{
	ScopedMutex_t tLock ( g_tHeldTablesLock );
	if ( bHeld )
		g_dHeldTables.Add ( sName );
	else
		g_dHeldTables.RemoveValue ( sName );
}

/// local table which stays frozen until its files are copied
/// the reference is dropped together with the freeze, as DROP TABLE waits for it
class BackupTable_c : ISphNoncopyable
{
public:
	BackupTable_c ( CSphString sName, cServedIndexRefPtr_c pIndex )
		: m_sName { std::move ( sName ) }
		, m_pIndex { std::move ( pIndex ) }
	{}

	~BackupTable_c() { Unfreeze(); }

	const CSphString & GetName() const { return m_sName; }

	bool Freeze()
	{
		SetTableHeld ( m_sName, true ); // before the lock, so that whoever meets the lock finds its holder
		m_bFrozen = FreezeServedIndex ( m_pIndex, m_dFiles, &m_tLock );
		if ( m_bFrozen )
		{
			// no table lock while anything is frozen: ATTACH holds the write lock while it waits for the unlock
			m_sDir = GetPathOnly ( UnlockedHazardIdxFromServed ( *m_pIndex )->GetFilebase() );
		} else
			SetTableHeld ( m_sName, false );
		for ( const CSphString & sFile : m_dFiles )
			m_dIdentities.Add ( FileIdentity ( sFile ) );
		return m_bFrozen;
	}

	// false for a table which the user has frozen and written to afterwards
	bool AreFilesCurrent() const { return m_tLock.m_bFilesCurrent; }

	const StrVec_t & GetFiles() const { return m_dFiles; }
	const CSphString & GetDir() const { return m_sDir; }

	void AddFile() { ++m_iFilesLeft; }

	bool FileCopied ( CSphString & sError )
	{
		return --m_iFilesLeft || Release ( sError );
	}

private:
	CSphString				m_sName;
	cServedIndexRefPtr_c	m_pIndex;
	StrVec_t				m_dFiles;
	CSphVector<int64_t>		m_dIdentities;
	std::atomic<int>		m_iFilesLeft { 0 };
	CSphString				m_sDir;
	FileLock_t				m_tLock;
	bool					m_bFrozen = false;

	int CountRefusedSaves() const
	{
		return ServedDesc_t::IsMutable ( m_pIndex ) ? static_cast<RtIndex_i *> ( UnlockedHazardIdxFromServed ( *m_pIndex ) )->GetRefusedSaves() : 0;
	}

	int CountFullUnlocks() const
	{
		return ServedDesc_t::IsMutable ( m_pIndex ) ? static_cast<RtIndex_i *> ( UnlockedHazardIdxFromServed ( *m_pIndex ) )->GetFullUnlocks() : 0;
	}

	// DROP, TRUNCATE, ALTER and ATTACH do not wait for a freeze: check that the copied files were the whole table all the time
	bool Release ( CSphString & sError )
	{
		// checked before the unlock, which lets waiting saves replace files after the copy.
		// A change which has saved during the copy or earlier in the freeze has replaced a file or was refused
		const bool bServed = GetServed ( m_sName )==m_pIndex;
		bool bFilesKept = true;
		ARRAY_FOREACH ( i, m_dFiles )
			bFilesKept &= FileIdentity ( m_dFiles[i] )==m_dIdentities[i];
		bFilesKept &= CountRefusedSaves()==m_tLock.m_iRefusedSaves;
		const bool bStayedFrozen = CountFullUnlocks()==m_tLock.m_iFullUnlocks;

		Unfreeze();
		m_pIndex = nullptr;

		if ( !bStayedFrozen )
		{
			sError.SetSprintf ( "table '%s' was unfrozen during the backup", m_sName.cstr() );
			return false;
		}

		if ( bFilesKept && bServed )
			return true;

		sError.SetSprintf ( "table '%s' was dropped or changed during the backup", m_sName.cstr() );
		return false;
	}

	void Unfreeze()
	{
		// a user's UNFREEZE may have released the last lock, which was ours: then nothing is left to release
		if ( m_bFrozen && CountFullUnlocks()==m_tLock.m_iFullUnlocks )
			UnfreezeServedIndex ( m_pIndex );
		if ( m_bFrozen )
			SetTableHeld ( m_sName, false );
		m_bFrozen = false;
	}
};

struct BackupFile_t
{
	CSphString		m_sSource;
	CSphString		m_sTarget;	// relative to the backup directory
	BackupTable_c *	m_pTable = nullptr;
};

// by name, as keeping the copied files open would take a descriptor per file
// sync() is not used: it waits for everything the whole host has to write
static bool SyncPath ( const CSphString & sPath, CSphString & sError )
{
#if _WIN32
	// flushing needs write access, and a directory cannot be opened at all
	if ( sphDirExists ( sPath ) )
		return true;
	const int iMode = O_RDWR | SPH_O_BINARY;
#else
	const int iMode = SPH_O_READ;
#endif

	CSphAutofile tFile;
	if ( tFile.Open ( sPath, iMode, sError )<0 )
		return false;

	if ( sphFsync ( tFile.GetFD() ) )
		return true;

	sError.SetSprintf ( "failed to sync '%s': %s", sPath.cstr(), strerrorm(errno) );
	return false;
}

// runs fnAction for each index on the copy threads; stops at the first error, which is reported
template<typename ACTION>
static bool ForEachInParallel ( int iCount, CSphString & sError, ACTION && fnAction )
{
	if ( !iCount )
		return true;

	std::atomic<int> iNext { 0 };
	std::atomic<bool> bFailed { false };
	Coro::ExecuteN ( Min ( BACKUP_COPY_THREADS, iCount ), [&]
	{
		for ( int i = iNext++; i<iCount && !bFailed; i = iNext++ )
		{
			CSphString sActionError;
			if ( !fnAction ( i, sActionError ) && !bFailed.exchange ( true ) )
				sError = sActionError;
		}
	});

	return !bFailed;
}

class Backup_c : ISphNoncopyable
{
public:
	Backup_c ( CSphString sConfigFile, bool bCompress )
		: m_sConfigFile { std::move ( sConfigFile ) }
		, m_bCompress { bCompress }
	{}

	bool Prepare ( const CSphString & sPath, const StrVec_t & dNames, CSphString & sError );
	bool Store ( CSphString & sError );
	const CSphString & GetDir() const { return m_sDir; }

private:
	RunningBackup_t	m_tRunning;		// first member: leaves the count after the tables are unfrozen
	CSphString	m_sConfigFile;
	bool		m_bCompress = false;
	bool		m_bFull = false;
	CSphString	m_sDir;
	CSphVector<std::unique_ptr<BackupTable_c>> m_dTables;
	CSphVector<BackupFile_t> m_dTableFiles;
	SmallStringHash_T<CSphString> m_hShardedDirs;	// sharded tables and the directories of their definitions
	StrVec_t	m_dManifest;

	bool CreateDir ( const CSphString & sPath, CSphString & sError );
	bool SelectTables ( const StrVec_t & dNames, CSphString & sError );
	bool StoreFiles ( CSphString & sError );
	bool WriteVersions ( CSphString & sError );
	bool CollectSettings ( CSphVector<BackupFile_t> & dFiles, CSphString & sError ) const;
	void AddFile ( CSphVector<BackupFile_t> & dFiles, const CSphString & sSource, const CSphString & sTarget, BackupTable_c * pTable ) const;
	bool FreezeTables ( CSphString & sError );
	bool CopyFiles ( const CSphVector<BackupFile_t> & dFiles, CSphString & sError );
	bool CopyOne ( const BackupFile_t & tFile, CSphString & sError ) const;
	bool SyncFiles ( CSphString & sError ) const;
	bool WriteFile ( const char * szName, const CSphString & sContent, CSphString & sError ) const;
	bool WriteManifest ( CSphString & sError ) const;
};

static StrVec_t GetUserTables()
{
	StrVec_t dNames;
	ServedSnap_t hLocals = g_pLocalIndexes->GetHash();
	for ( const auto & tIt : *hLocals )
		if ( !tIt.first.Begins ( SHARD_TABLE_PREFIX ) )
			dNames.Add ( tIt.first );

	auto hDists = g_pDistIndexes->GetHash();
	for ( const auto & tIt : *hDists )
		dNames.Add ( tIt.first );

	return dNames;
}

// shards with replicas are listed as agents only, some of which may be this node
static StrVec_t GetLocalShards ( const DistributedIndex_t & tDist )
{
	StrVec_t dNames = tDist.m_dLocal;
	for ( const auto & pMultiAgent : tDist.m_dAgents )
		for ( const AgentDesc_t & tAgent : *pMultiAgent )
		{
			StrVec_t dRemote;
			sphSplit ( dRemote, tAgent.m_sIndexes.cstr(), "," );
			for ( CSphString & sName : dRemote )
				if ( GetServed ( sName.Trim() ) )
					dNames.Add ( sName );
		}

	StrVec_t dShards;
	for ( const CSphString & sName : dNames )
		if ( sName.Begins ( SHARD_TABLE_PREFIX ) )
			dShards.Add ( sName );
	return dShards;
}

bool Backup_c::Prepare ( const CSphString & sPath, const StrVec_t & dNames, CSphString & sError )
{
	if ( m_bCompress && !IsZstdCompressionAvailable() )
	{
		sError = "compress=1 is not available: searchd has no zstd support";
		return false;
	}

	// freeze before the client gets the answer, so that a backup holds the tables as they were at that moment
	if ( !CreateDir ( sPath, sError ) )
		return false;

	if ( SelectTables ( dNames, sError ) )
	{
		// saves the attributes of plain tables; done before the freeze, as it may take long
		CommandFlush();
		if ( FreezeTables ( sError ) )
			return true;
	}

	sphWarning ( "backup: the incomplete backup is left in '%s'", m_sDir.cstr() );
	return false;
}

bool Backup_c::CreateDir ( const CSphString & sPath, CSphString & sError )
{
	CSphString sReason;
	if ( !sphDirExists ( sPath, &sReason ) )
	{
		sError.SetSprintf ( "Backup directory is not accessible: %s", sReason.cstr() );
		return false;
	}

	const time_t tNow = time ( nullptr );
	struct tm tUtc;
	gmtime_r ( &tNow, &tUtc );
	char sStamp[32];
	strftime ( sStamp, sizeof(sStamp), "%Y%m%d%H%M%S", &tUtc );

	m_sDir.SetSprintf ( "%s/backup-%s", RealPath ( sPath ).cstr(), sStamp );
	if ( !MkNewDir ( m_sDir.cstr(), BACKUP_DIR_MODE ) )
	{
		if ( errno==EEXIST )
			sError.SetSprintf ( "Failed to create backup directory for the backup, the dir already exists: %s", m_sDir.cstr() );
		else
			sError.SetSprintf ( "Failed to create directory '%s': %s", m_sDir.cstr(), strerrorm(errno) );
		return false;
	}

	// restore expects all three of them, even when empty
	for ( const char * szSubdir : { "data", "config", "state" } )
	{
		CSphString sSubdir;
		sSubdir.SetSprintf ( "%s/%s", m_sDir.cstr(), szSubdir );
		if ( !MkDir ( sSubdir.cstr(), BACKUP_DIR_MODE ) )
		{
			sError.SetSprintf ( "Failed to create directory '%s': %s", sSubdir.cstr(), strerrorm(errno) );
			return false;
		}
	}
	return true;
}

bool Backup_c::SelectTables ( const StrVec_t & dNames, CSphString & sError )
{
	const StrVec_t dUserTables = GetUserTables();
	const StrVec_t & dWanted = dNames.IsEmpty() ? dUserTables : dNames;
	if ( dWanted.IsEmpty() )
	{
		sError = "You have no tables to backup.";
		return false;
	}

	sph::StringSet hWanted { dWanted };
	m_bFull = dUserTables.all_of ( [&hWanted] ( const CSphString & sName ) { return hWanted[sName]; } );

	sph::StringSet hSelected;
	StrVec_t dLocals;
	StringBuilder_c sMissing ( ", " );
	for ( const CSphString & sName : dWanted )
	{
		if ( auto pDist = GetDistr ( sName ) )
		{
			const ShardIndex_c * pShard = AsShard ( pDist.Ptr() );
			if ( pShard && !pShard->m_sIndexPath.IsEmpty() )
				m_hShardedDirs.Add ( GetPathOnly ( pShard->m_sIndexPath ), sName );

			// the rows of a distributed table are not its own, but the shards of a sharded one are hidden from the user
			for ( const CSphString & sShard : GetLocalShards ( *pDist ) )
				if ( hSelected.Add ( sShard ) )
					dLocals.Add ( sShard );
		} else if ( !sName.Begins ( SHARD_TABLE_PREFIX ) && GetServed ( sName ) )
		{
			if ( hSelected.Add ( sName ) )
				dLocals.Add ( sName );
		} else
			sMissing << sName;
	}

	if ( !sMissing.IsEmpty() )
	{
		sError.SetSprintf ( "Can't find some of the tables: %s", sMissing.cstr() );
		return false;
	}

	for ( const CSphString & sName : dLocals )
	{
		auto pIndex = GetServed ( sName );
		if ( !pIndex )
		{
			sError.SetSprintf ( "table '%s' is not available", sName.cstr() );
			return false;
		}

		// templates have no files
		if ( pIndex->m_eType!=IndexType_e::TEMPLATE )
			m_dTables.Add ( std::make_unique<BackupTable_c> ( sName, std::move ( pIndex ) ) );
	}
	return true;
}

bool Backup_c::Store ( CSphString & sError )
{
	// copying and compression must not occupy the threads which serve queries
	WorkerSharedPtr_t pPool = MakeThreadPool ( BACKUP_COPY_THREADS, "backup" );
	Scheduler_i * pCaller = Coro::CurrentScheduler();
	Coro::MoveTo ( pPool );
	const bool bStored = StoreFiles ( sError );
	Coro::MoveTo ( pCaller );

	if ( !bStored )
	{
		sError.SetSprintf ( "%s; the incomplete backup is left in '%s'", CSphString ( sError ).cstr(), m_sDir.cstr() );
		sphWarning ( "backup failed: %s", sError.cstr() );
	}
	return bStored;
}

bool Backup_c::StoreFiles ( CSphString & sError )
{
	// unfreezes whatever is still frozen on every way out
	const auto dTables = std::move ( m_dTables );

	// flushed to disk once no table is frozen; the manifest appears only when everything it lists is on disk
	CSphVector<BackupFile_t> dSettings;
	return WriteVersions ( sError ) && CollectSettings ( dSettings, sError ) && CopyFiles ( dSettings, sError ) && CopyFiles ( m_dTableFiles, sError )
		&& SyncFiles ( sError ) && WriteManifest ( sError );
}

// the number with the build suffix, as manticore-backup reads it from `searchd --version`
static CSphString BackupVersion ( const char * szVersion )
{
	if ( !szVersion )
		return "0.0.0";

	const char * pEnd = strchr ( szVersion, ' ' );
	if ( pEnd )
		pEnd = strchr ( pEnd+1, ' ' );

	return pEnd ? CSphString ( szVersion, int ( pEnd-szVersion ) ) : CSphString ( szVersion );
}

bool Backup_c::WriteVersions ( CSphString & sError )
{
	JsonObj_c tVersions;
	tVersions.AddStr ( "backup", BACKUP_FORMAT_VERSION );
	tVersions.AddStr ( "manticore", BackupVersion ( szMANTICORE_VERSION ) );
	tVersions.AddStr ( "columnar", BackupVersion ( GetColumnarVersionStr() ) );
	tVersions.AddStr ( "secondary", BackupVersion ( GetSecondaryVersionStr() ) );
	tVersions.AddStr ( "embeddings", BackupVersion ( GetKNNEmbeddingsVersionStr() ) );
	tVersions.AddStr ( "knn", BackupVersion ( GetKNNVersionStr() ) );
	tVersions.AddStr ( "buddy", BackupVersion ( nullptr ) );

	m_dManifest.Add ( "versions.json" );
	return WriteFile ( "versions.json", tVersions.AsString(), sError );
}

void Backup_c::AddFile ( CSphVector<BackupFile_t> & dFiles, const CSphString & sSource, const CSphString & sTarget, BackupTable_c * pTable ) const
{
	BackupFile_t & tFile = dFiles.Add();
	tFile.m_sSource = sSource;
	tFile.m_sTarget.SetSprintf ( "%s%s", sTarget.cstr(), m_bCompress ? ".zst" : "" );
	tFile.m_pTable = pTable;
}

bool Backup_c::CollectSettings ( CSphVector<BackupFile_t> & dFiles, CSphString & sError ) const
{
	auto fnAdd = [this, &dFiles] ( const char * szSubdir, const CSphString & sPattern )
	{
		const StrVec_t dFound = FindFiles ( sPattern.cstr() );
		for ( const CSphString & sFile : dFound )
		{
			CSphString sTarget;
			sTarget.SetSprintf ( "%s%s", szSubdir, RealPath ( sFile ).cstr() );
			AddFile ( dFiles, sFile, sTarget, nullptr );
		}
		return !dFound.IsEmpty();
	};

	// a backup which lacks these cannot be restored
	auto fnRequire = [&fnAdd, &sError] ( const CSphString & sFile )
	{
		if ( fnAdd ( "config", sFile ) )
			return true;

		sError.SetSprintf ( "file '%s' is not found", sFile.cstr() );
		return false;
	};

	if ( !fnRequire ( m_sConfigFile ) || ( IsConfigless() && !fnRequire ( GetDatadirPath ( "manticore.json" ) ) ) )
		return false;

	for ( const auto & tSharded : m_hShardedDirs )
	{
		const StrVec_t dFound = FindFiles ( SphSprintf ( "%s*", tSharded.second.cstr() ).cstr() );
		if ( dFound.IsEmpty() )
		{
			sError.SetSprintf ( "table '%s' was dropped during the backup", tSharded.first.cstr() );
			return false;
		}

		for ( const CSphString & sFile : dFound )
		{
			CSphString sName = sFile;
			StripPath ( sName );
			CSphString sTarget;
			sTarget.SetSprintf ( "%s%s/%s", BACKUP_DATA_DIR, sphGetTablePhysicalName ( tSharded.first ).cstr(), sName.cstr() );
			AddFile ( dFiles, sFile, sTarget, nullptr );
		}
	}

	if ( !m_bFull )
		return true;

	if ( !GetSphinxqlStatePath().IsEmpty() )
		fnAdd ( "state", GetSphinxqlStatePath() );

	if ( !g_sLemmatizerBase.IsEmpty() )
		fnAdd ( "state", SphSprintf ( "%s/*.pak", g_sLemmatizerBase.cstr() ) );

	return true;
}

bool Backup_c::FreezeTables ( CSphString & sError )
{
	sph::StringSet hSources, hTargets;
	for ( auto & pTable : m_dTables )
	{
		if ( !pTable->Freeze() )
		{
			sError.SetSprintf ( "table '%s' cannot be frozen", pTable->GetName().cstr() );
			return false;
		}

		if ( !pTable->AreFilesCurrent() )
		{
			sError.SetSprintf ( "table '%s' has changes which are not in its files: it was written while frozen, or saving it failed", pTable->GetName().cstr() );
			return false;
		}

		for ( const CSphString & sFile : pTable->GetFiles() )
		{
			CSphString sName = sFile;
			StripPath ( sName );
			CSphString sTarget;
			sTarget.SetSprintf ( "%s%s/%s", BACKUP_DATA_DIR, sphGetTablePhysicalName ( pTable->GetName() ).cstr(), sName.cstr() );
			// a file listed twice is copied once; two different files cannot share one name in the backup
			if ( !hSources.Add ( RealPath ( sFile ) ) )
				continue;

			if ( !hTargets.Add ( sTarget ) )
			{
				sError.SetSprintf ( "table '%s': several files are named '%s'", pTable->GetName().cstr(), sName.cstr() );
				return false;
			}

			AddFile ( m_dTableFiles, sFile, sTarget, pTable.get() );
			pTable->AddFile();
		}
	}
	return true;
}

bool Backup_c::CopyFiles ( const CSphVector<BackupFile_t> & dFiles, CSphString & sError )
{
	for ( const BackupFile_t & tFile : dFiles )
		m_dManifest.Add ( tFile.m_sTarget );

	return ForEachInParallel ( dFiles.GetLength(), sError, [this, &dFiles] ( int i, CSphString & sCopyError )
	{
		BackupTable_c * pTable = dFiles[i].m_pTable;
		if ( CopyOne ( dFiles[i], sCopyError ) )
			return !pTable || pTable->FileCopied ( sCopyError );

		if ( pTable )
			sCopyError.SetSprintf ( "table '%s': %s", pTable->GetName().cstr(), CSphString ( sCopyError ).cstr() );
		return false;
	});
}

// all copied files, then every directory which got an entry, up to the one the backup was created in
bool Backup_c::SyncFiles ( CSphString & sError ) const
{
	StrVec_t dPaths;
	sph::StringSet hDirs;
	const int iTop = GetPathOnly ( m_sDir ).Length();
	for ( const CSphString & sFile : m_dManifest )
	{
		CSphString sPath;
		sPath.SetSprintf ( "%s/%s", m_sDir.cstr(), sFile.cstr() );
		dPaths.Add ( sPath );
		for ( CSphString sDir = GetPathOnly ( sPath ); sDir.Length()>=iTop; sDir = GetPathOnly ( sDir.SubString ( 0, sDir.Length()-1 ) ) )
			if ( hDirs.Add ( sDir ) )
				dPaths.Add ( sDir );
	}

	return ForEachInParallel ( dPaths.GetLength(), sError, [&dPaths] ( int i, CSphString & sSyncError )
	{
		return SyncPath ( dPaths[i], sSyncError );
	});
}

// the daemon may run as root; restore gives the restored files the owner found in the backup
static bool PreserveOwner ( const CSphString & sSource, const CSphString & sTarget, CSphString & sError )
{
#if !_WIN32
	if ( geteuid() )
		return true;

	struct stat tStat;
	if ( stat ( sSource.cstr(), &tStat ) || chown ( sTarget.cstr(), tStat.st_uid, tStat.st_gid ) || chmod ( sTarget.cstr(), tStat.st_mode ) )
	{
		sError.SetSprintf ( "failed to copy ownership of '%s' to '%s': %s", sSource.cstr(), sTarget.cstr(), strerrorm(errno) );
		return false;
	}
#endif
	return true;
}

bool Backup_c::CopyOne ( const BackupFile_t & tFile, CSphString & sError ) const
{
	if ( sphInterrupted() )
	{
		sError = "daemon is shutting down";
		return false;
	}

	CSphString sTarget;
	sTarget.SetSprintf ( "%s/%s", m_sDir.cstr(), tFile.m_sTarget.cstr() );
	const CSphString sTargetDir = GetPathOnly ( sTarget );
	if ( !MkDir ( sTargetDir.cstr(), BACKUP_DIR_MODE ) )
	{
		sError.SetSprintf ( "Failed to create directory '%s': %s", sTargetDir.cstr(), strerrorm(errno) );
		return false;
	}

	const bool bCopied = m_bCompress
		? ZstdCompressFile ( tFile.m_sSource, sTarget, sError )
		: CopyFile ( tFile.m_sSource, sTarget, sError, SPH_O_NEW, true );

	return bCopied
		&& PreserveOwner ( tFile.m_sSource, sTarget, sError )
		&& ( !tFile.m_sTarget.Begins ( BACKUP_DATA_DIR ) || PreserveOwner ( tFile.m_pTable ? tFile.m_pTable->GetDir() : GetPathOnly ( tFile.m_sSource ), sTargetDir, sError ) );
}

bool Backup_c::WriteFile ( const char * szName, const CSphString & sContent, CSphString & sError ) const
{
	CSphString sPath;
	sPath.SetSprintf ( "%s/%s", m_sDir.cstr(), szName );

	CSphWriter tWriter;
	if ( !tWriter.OpenFile ( sPath, sError ) )
		return false;

	tWriter.PutBytes ( sContent.cstr(), sContent.Length() );
	tWriter.CloseFile();
	return !tWriter.IsError();
}

// written last: a backup without the manifest is incomplete
bool Backup_c::WriteManifest ( CSphString & sError ) const
{
	JsonObj_c tFiles ( true );
	for ( const CSphString & sFile : m_dManifest )
	{
		JsonObj_c tFile = JsonObj_c::CreateStr ( sFile );
		tFiles.AddItem ( tFile );
	}

	JsonObj_c tManifest;
	tManifest.AddItem ( "files", tFiles );
	tManifest.AddInt ( "version", 1 );

	// written aside, so that manifest.json is never there incomplete or unflushed
	CSphString sManifest, sNew;
	sManifest.SetSprintf ( "%s/manifest.json", m_sDir.cstr() );
	sNew.SetSprintf ( "%s.new", sManifest.cstr() );
	if ( !WriteFile ( "manifest.json.new", tManifest.AsString(), sError ) || !SyncPath ( sNew, sError ) )
		return false;

	if ( sph::rename ( sNew.cstr(), sManifest.cstr() ) )
	{
		sError.SetSprintf ( "failed to rename '%s': %s", sNew.cstr(), strerrorm(errno) );
		return false;
	}

	if ( SyncPath ( m_sDir, sError ) )
		return true;

	unlink ( sManifest.cstr() );
	return false;
}

static CSphMutex g_tBackupJobsLock;
static CSphVector<BackupJobInfo_t> g_dBackupJobs GUARDED_BY ( g_tBackupJobsLock );

CSphVector<BackupJobInfo_t> GetRunningBackups()
{
	ScopedMutex_t tLock ( g_tBackupJobsLock );
	return g_dBackupJobs;
}

static int AddBackupJob ( const char * szStatement )
{
	static int iLastId = 0;
	ScopedMutex_t tLock ( g_tBackupJobsLock );
	BackupJobInfo_t & tJob = g_dBackupJobs.Add();
	tJob.m_iId = ++iLastId;
	tJob.m_sStatement = szStatement;
	tJob.m_tmStarted = sphMicroTimer();
	return tJob.m_iId;
}

static void RemoveBackupJob ( int iId )
{
	ScopedMutex_t tLock ( g_tBackupJobsLock );
	ARRAY_FOREACH ( i, g_dBackupJobs )
		if ( g_dBackupJobs[i].m_iId==iId )
		{
			g_dBackupJobs.Remove ( i );
			return;
		}
}

static void StartBackupJob ( std::shared_ptr<Backup_c> pBackup, const char * szStatement )
{
	static const TaskID iTask = TaskManager::RegisterGlobal ( "backup" );
	const int iJob = AddBackupJob ( szStatement );
	TaskManager::StartJob ( iTask, [pBackup = std::move ( pBackup ), iJob]
	{
		CSphString sError;
		pBackup->Store ( sError ); // logs its failure
		RemoveBackupJob ( iJob );
	});
}

// a quoted path is taken as is, an unquoted one must be a single word
static bool ParseBackupPath ( const CSphString & sWritten, CSphString & sPath )
{
	if ( sWritten.Begins ( "'" ) )
	{
		sPath = sWritten.SubString ( 1, sWritten.Length()-2 );
		return true;
	}

	sPath = sWritten;
	return !strpbrk ( sPath.cstr(), " \t\r\n" );
}

void HandleMysqlBackup ( RowBuffer_i & tOut, const SqlStmt_t & tStmt, const CSphString & sConfigFile )
{
	if ( !sphCheckWeCanModify ( tOut ) )
		return;

	CSphString sPath;
	if ( !ParseBackupPath ( tStmt.m_sStringParam, sPath ) )
	{
		tOut.Error ( "You have an error in your query. Please, double check it." );
		return;
	}

	CSphString sError;
	auto pBackup = std::make_shared<Backup_c> ( sConfigFile, tStmt.m_bBackupCompress );
	if ( !pBackup->Prepare ( sPath, tStmt.m_dCallStrings, sError ) )
	{
		tOut.Error ( sError.cstr() );
		return;
	}

	const CSphString sDir = pBackup->GetDir();
	if ( tStmt.m_bBackupAsync )
		StartBackupJob ( std::move ( pBackup ), tStmt.m_sStmt );
	else if ( !pBackup->Store ( sError ) )
	{
		tOut.Error ( sError.cstr() );
		return;
	}

	tOut.DataTableOneline ( "Path", sDir.cstr() );
}
