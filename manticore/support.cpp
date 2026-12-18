// Copyright (c) 2001-2026, Manticore Software LTD (https://manticoresearch.com)
#include "support.h"
#include "manticoreclient.h"

#include <chrono>
#include <climits>
#include <cstdarg>
#include <cstdio>
#include <cstring>
#include <filesystem>
#if !_WIN32
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>
#endif

std::string Format ( const char * szFormat, ... )
{
	va_list tArgs, tCopy;
	va_start ( tArgs, szFormat );
	va_copy ( tCopy, tArgs );
	int iSize = vsnprintf ( nullptr, 0, szFormat, tCopy );
	va_end ( tCopy );
	std::string sValue;
	if ( iSize>0 )
	{
		sValue.resize(iSize);
		vsnprintf ( sValue.data(), sValue.size()+1, szFormat, tArgs );
	}
	va_end ( tArgs );
	return sValue;
}

int64_t MicroTimer()
{
	using namespace std::chrono;
	return duration_cast<microseconds> ( steady_clock::now().time_since_epoch() ).count();
}

std::string CurrentDirectory()
{
	std::error_code tError;
	return std::filesystem::current_path(tError).string();
}

#if !_WIN32
void SafeClose ( int & iFD )
{
	if ( iFD>=0 )
		close(iFD);
	iFD = -1;
}

bool OpenManticorePidFile ( const std::string & sPath, int & iFD, int & iPid, std::string & sError )
{
	iFD = -1;
	iPid = 0;
	int iFlags = O_RDONLY | O_NONBLOCK;
#ifdef O_CLOEXEC
	iFlags |= O_CLOEXEC;
#endif
#ifdef O_NOFOLLOW
	iFlags |= O_NOFOLLOW;
#endif
	iFD = open ( sPath.c_str(), iFlags );
	if ( iFD<0 )
	{
		sError = "cannot open PID file '" + sPath + "': " + strerror(errno);
		return false;
	}

	struct stat tStat {};
	int iStatResult = fstat ( iFD, &tStat );
	if ( iStatResult<0 || !S_ISREG(tStat.st_mode) )
	{
		sError = iStatResult<0 ? "cannot inspect PID file '" + sPath + "': " + strerror(errno) : "PID file '" + sPath + "' is not a regular file";
		close ( iFD );
		iFD = -1;
		return false;
	}

	char sPid[65] {};
	ssize_t iLength = read ( iFD, sPid, sizeof(sPid) );
	size_t iDigits = 0;
	int64_t iValue = 0;
	while ( iLength>0 && iDigits<(size_t)iLength && sPid[iDigits]>='0' && sPid[iDigits]<='9' )
	{
		iValue = iValue*10 + sPid[iDigits]-'0';
		if ( iValue>INT_MAX )
			break;
		++iDigits;
	}
	size_t iTail = iDigits;
	if ( iLength>0 && iTail<(size_t)iLength && sPid[iTail]=='\r' ) ++iTail;
	if ( iLength>0 && iTail<(size_t)iLength && sPid[iTail]=='\n' ) ++iTail;
	if ( iLength<=0 || iLength>=(ssize_t)sizeof(sPid) || !iDigits || iValue<=0 || iValue>INT_MAX || iTail!=(size_t)iLength )
	{
		sError = "invalid PID file '" + sPath + "'";
		close ( iFD );
		iFD = -1;
		return false;
	}
	iPid = (int)iValue;
	return true;
}

bool ValidateManticorePidFileOwner ( int iFD, int iPid, std::string & sError )
{
	struct flock tLock {};
	tLock.l_type = F_RDLCK;
	tLock.l_whence = SEEK_SET;
	if ( fcntl(iFD,F_GETLK,&tLock)<0 )
	{
		sError = "cannot inspect PID-file lock: " + std::string(strerror(errno));
		return false;
	}
	if ( tLock.l_type==F_UNLCK || tLock.l_pid!=iPid )
	{
		sError = "PID file is not owned by recorded PID " + std::to_string(iPid);
		return false;
	}
	return true;
}
#endif
