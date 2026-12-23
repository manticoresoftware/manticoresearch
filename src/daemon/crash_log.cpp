//
// Copyright (c) 2026, Manticore Software LTD (https://manticoresearch.com)
// All rights reserved
//
// This program is free software; you can redistribute it and/or modify
// it under the terms of the GNU General Public License. You should have
// received a copy of the GPL license along with this program; if you
// did not, you can find it at http://www.gnu.org
//

#include "crash_log.h"

#include "coroutine.h"
#include "daemon/logger.h"
#include "fileutils.h"

#include <sys/stat.h>

#if _WIN32
	#define fseeko _fseeki64
	#define ftello _ftelli64
#endif

namespace
{

/// what was read from the log, and up to where
struct CrashLogReader_t
{
	CrashLog_t	m_tFound;
	int64_t		m_iPos = 0;
	uint64_t	m_uInode = 0;
	bool		m_bDumpSinceStart = false;

	void Parse ( const char * szLine )
	{
		if ( strstr ( szLine, "FATAL: CRASH DUMP" ) )
			++m_tFound.m_iCrashes;

		if ( strstr ( szLine, "CRASH DUMP END" ) )
			m_bDumpSinceStart = true;

		// what was dumped before a start belongs to the previous run
		if ( strstr ( szLine, "starting daemon version" ) )
		{
			m_tFound.m_bCrashedBeforeStart = m_bDumpSinceStart;
			m_bDumpSinceStart = false;
		}
	}
};

Threads::Coro::Mutex_c g_tCrashLogLock;
CrashLogReader_t g_tCrashLog GUARDED_BY ( g_tCrashLogLock );

} // namespace


CrashLog_t ReadCrashLog()
{
	Threads::ScopedCoroMutex_t tLock ( g_tCrashLogLock );
	const CSphString & sPath = sphGetLogFile();

	// the log may be a pipe or a terminal, and reading one waits forever
	struct_stat tStat;
	if ( stat ( sPath.scstr(), &tStat ) || ( tStat.st_mode & S_IFMT )!=S_IFREG )
		return {};

	// another file, or the same one truncated
	if ( (uint64_t)tStat.st_ino!=g_tCrashLog.m_uInode || (int64_t)tStat.st_size<g_tCrashLog.m_iPos )
	{
		g_tCrashLog = CrashLogReader_t();
		g_tCrashLog.m_uInode = tStat.st_ino;
	}

	FILE * pFile = fopen ( sPath.scstr(), "rb" );
	if ( !pFile )
		return g_tCrashLog.m_tFound;

	fseeko ( pFile, g_tCrashLog.m_iPos, SEEK_SET );
	char sLine[4096];
	while ( fgets ( sLine, sizeof ( sLine ), pFile ) )
	{
		// a line which is still being written is left for the next call
		if ( !strchr ( sLine, '\n' ) && feof ( pFile ) )
			break;

		g_tCrashLog.Parse ( sLine );
		g_tCrashLog.m_iPos = ftello ( pFile );
	}
	fclose ( pFile );
	return g_tCrashLog.m_tFound;
}
