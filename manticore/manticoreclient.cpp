// Copyright (c) 2017-2026, Manticore Software LTD (https://manticoresearch.com)
//
// Manticore SQL client target selection and entry point.

#include "manticoreclient.h"
#include "searchdlocalinternal.h"

#include "config.h"

#include <cerrno>
#include <climits>
#include <clocale>
#include <csignal>
#include <cstdio>
#include <cstring>
#include <iostream>
#include <memory>
#include <string>

#if !_WIN32
#include <arpa/inet.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <netdb.h>
#include <strings.h>
#include <sys/stat.h>
#include <unistd.h>
#endif

namespace
{
constexpr const char * LOCAL_DATA_DIR = "manticore_data";
constexpr const char * LOCAL_MARKER = ".manticore-local";
constexpr const char * LOCAL_MARKER_CONTENT = "1\n";
constexpr const char * LOCAL_PID = "searchd.pid";
constexpr const char * LOCAL_SOCKET = "searchd.sock";
std::string g_sLocalDataDir;

std::string LocalPath ( const char * szName )
{
	std::string sPath;
	sPath = Format ( "%s/%s", g_sLocalDataDir.c_str(), szName );
	return sPath;
}

#if !_WIN32
void SetTcpEndpoint ( localmode::SqlEndpoint_t & tEndpoint, uint32_t uIP, int iPort )
{
	tEndpoint.m_uIP = uIP==htonl(INADDR_ANY) ? htonl(INADDR_LOOPBACK) : uIP;
	tEndpoint.m_iPort = iPort;
	char szAddress[INET_ADDRSTRLEN] {};
	in_addr tAddress { tEndpoint.m_uIP };
	const char * szText = inet_ntop ( AF_INET, &tAddress, szAddress, sizeof(szAddress) );
	tEndpoint.m_sDescription = Format ( "%s:%d", szText ? szText : "unknown", iPort );
}

bool ResolveConfiguredEndpoint ( const char * szConfigFile, localmode::SqlEndpoint_t & tEndpoint, std::string & sError )
{
	Config_t tConfig;
	if ( !ReadConfig ( szConfigFile, tConfig, sError ) )
		return false;
	const auto & sConfigFile = tConfig.m_sFile;
	if ( tConfig.m_dListeners.empty() )
	{
		SetTcpEndpoint ( tEndpoint, htonl(INADDR_LOOPBACK), SPHINXAPI_PORT );
		return true;
	}

	bool bFound = false;
	std::string sRelativeUnix;
	std::string sPortRange;
	for ( const auto & sListener : tConfig.m_dListeners )
	{
		std::string sListenerError;
		ListenerDesc_t tListener = ParseListener ( sListener, sListenerError );
		if ( !sListenerError.empty() )
		{
			sError = Format ( "invalid listener '%s' in '%s': %s", sListener.c_str(), sConfigFile.c_str(), sListenerError.c_str() );
			return false;
		}

		if ( bFound || !tListener.m_bSql )
			continue;

		if ( !tListener.m_sUnix.empty() )
		{
			if ( tListener.m_sUnix.front()!='/' )
			{
				if ( sRelativeUnix.empty() )
					sRelativeUnix = tListener.m_sUnix;
				continue;
			}
			tEndpoint.m_sUnix = tListener.m_sUnix;
			tEndpoint.m_sDescription = tListener.m_sUnix;
		}
		else
		{
			if ( tListener.m_iPortsCount>1 )
			{
				if ( sPortRange.empty() )
					sPortRange = sListener.c_str();
				continue;
			}
			SetTcpEndpoint ( tEndpoint, tListener.m_uIP, tListener.m_iPort );
		}
		bFound = true;
	}

	if ( !bFound )
	{
		if ( !sRelativeUnix.empty() )
			sError = Format ( "relative Unix listener '%s' in '%s' cannot be resolved safely; use an absolute socket path or a TCP HTTP/binary listener", sRelativeUnix.c_str(), sConfigFile.c_str() );
		else if ( !sPortRange.empty() )
			sError = Format ( "listener port range '%s' in '%s' cannot be resolved safely; use a fixed HTTP/binary listener", sPortRange.c_str(), sConfigFile.c_str() );
		else
			sError = Format ( "no HTTP or binary listener found in config file '%s'", sConfigFile.c_str() );
		return false;
	}

	return true;
}

bool ResolveRemoteEndpoint ( const char * szHost, int iPort, localmode::SqlEndpoint_t & tEndpoint, std::string & sError )
{
	const char * szEffectiveHost = szHost && *szHost ? szHost : "127.0.0.1";
	addrinfo tHints {};
	tHints.ai_family = AF_INET;
	tHints.ai_socktype = SOCK_STREAM;
	addrinfo * pAddresses = nullptr;
	int iResult = getaddrinfo ( szEffectiveHost, nullptr, &tHints, &pAddresses );
	if ( iResult || !pAddresses )
	{
		sError = Format ( "cannot resolve Manticore host '%s': %s", szEffectiveHost, gai_strerror(iResult) );
		return false;
	}
	ScopeExit tCleanup { [&] { freeaddrinfo(pAddresses); } };

	const auto * pAddress = (const sockaddr_in*)pAddresses->ai_addr;
	tEndpoint.m_uIP = pAddress->sin_addr.s_addr;
	tEndpoint.m_iPort = iPort;
	tEndpoint.m_bMysql = true;
	tEndpoint.m_sDescription = Format ( "%s:%d", szEffectiveHost, iPort );
	return true;
}

bool ValidateLocalDaemonOwnership ( int & iPid, std::string & sError )
{
	std::string sPidPath = LocalPath ( LOCAL_PID );
	int iFile = -1;
	if ( !OpenManticorePidFile(sPidPath,iFile,iPid,sError) )
	{
		std::string sDetail = sError;
		sError = Format ( "local PID file '%s' is missing or invalid: %s", sPidPath.c_str(), sDetail.c_str() );
		return false;
	}
	ScopeExit tCleanup { [&] { SafeClose(iFile); } };
	if ( !ValidateManticorePidFileOwner(iFile,iPid,sError) || ( kill(iPid,0)<0 && errno==ESRCH ) )
	{
		if ( sError.empty() )
			sError = Format ( "local PID file '%s' is not owned by its recorded live daemon", sPidPath.c_str() );
		return false;
	}
	return true;
}

volatile sig_atomic_t g_iBasicInputSignal = 0;

void HandleBasicInputSignal ( int iSignal )
{
	g_iBasicInputSignal = iSignal;
	const char cNewline = '\n';
	(void)write ( STDOUT_FILENO, &cNewline, 1 );
}

class ScopedBasicInputSignals_c
{
	bool m_bActive = false;
	struct sigaction m_tOldInt {};
	struct sigaction m_tOldQuit {};

public:
	explicit ScopedBasicInputSignals_c ( bool bActive )
		: m_bActive ( bActive )
	{
		if ( !m_bActive )
			return;
		g_iBasicInputSignal = 0;
		struct sigaction tHandler {};
		sigemptyset ( &tHandler.sa_mask );
		tHandler.sa_handler = HandleBasicInputSignal;
		sigaction ( SIGINT, &tHandler, &m_tOldInt );
		sigaction ( SIGQUIT, &tHandler, &m_tOldQuit );
	}

	~ScopedBasicInputSignals_c()
	{
		if ( !m_bActive )
			return;
		sigaction ( SIGINT, &m_tOldInt, nullptr );
		sigaction ( SIGQUIT, &m_tOldQuit, nullptr );
	}
};
#endif
}

int ExecuteManticoreSql ( const char * szSql, ManticoreClientTarget_e eTarget, const char * szConfigFile, const char * szHost, int iPort )
{
#if _WIN32
	(void)szHost;
	(void)iPort;
	fprintf ( stderr, "manticore: client mode is not supported on Windows\n" );
	return 1;
#else
	bool bLocal = eTarget==ManticoreClientTarget_e::LOCAL;
	bool bRemote = eTarget==ManticoreClientTarget_e::REMOTE;
	if ( eTarget==ManticoreClientTarget_e::AUTO || eTarget==ManticoreClientTarget_e::LOCAL )
	{
		std::string sCwd = CurrentDirectory();
		if ( sCwd.empty() )
		{
			fprintf ( stderr, "manticore: failed to determine current directory: %s\n", strerror(errno) );
			return 1;
		}

		g_sLocalDataDir = Format ( "%s/%s", sCwd.c_str(), LOCAL_DATA_DIR );
		struct stat tStat {};
		if ( lstat ( g_sLocalDataDir.c_str(), &tStat )<0 )
		{
			if ( errno==ENOENT && eTarget==ManticoreClientTarget_e::AUTO )
				bLocal = false;
			else if ( errno==ENOENT )
			{
				fprintf ( stderr, "manticore: local data path '%s' does not exist; run 'manticore start local' to create it\n", g_sLocalDataDir.c_str() );
				return 1;
			}
			else
			{
				fprintf ( stderr, "manticore: cannot inspect local data path '%s': %s\n", g_sLocalDataDir.c_str(), strerror(errno) );
				return 1;
			}
		}
		else if ( !S_ISDIR(tStat.st_mode) )
		{
			if ( eTarget==ManticoreClientTarget_e::AUTO )
				bLocal = false;
			else
			{
				fprintf ( stderr, "manticore: local data path '%s' is not a directory\n", g_sLocalDataDir.c_str() );
				return 1;
			}
		}
		else
		{
			const std::string sMarker = g_sLocalDataDir + '/' + LOCAL_MARKER;
			int iMarkerStat = lstat ( sMarker.c_str(), &tStat );
			if ( iMarkerStat<0 && errno==ENOENT && eTarget==ManticoreClientTarget_e::AUTO )
				bLocal = false;
			else if ( iMarkerStat<0 || !S_ISREG(tStat.st_mode) )
			{
				fprintf ( stderr, "manticore: local instance marker '%s' is missing or invalid; run 'manticore start local' to create it\n", sMarker.c_str() );
				return 1;
			}
			else
			{
				int iMarker = open ( sMarker.c_str(), O_RDONLY|O_NOFOLLOW|O_NONBLOCK );
				char sContent[8] {};
				struct stat tOpenedStat {};
				bool bSameRegularFile = iMarker>=0 && fstat(iMarker,&tOpenedStat)==0 && S_ISREG(tOpenedStat.st_mode)
					&& tOpenedStat.st_dev==tStat.st_dev && tOpenedStat.st_ino==tStat.st_ino;
				ssize_t iRead = bSameRegularFile ? read(iMarker,sContent,sizeof(sContent)) : -1;
				if ( iMarker>=0 ) close(iMarker);
				if ( iRead!=(ssize_t)strlen(LOCAL_MARKER_CONTENT) || memcmp(sContent,LOCAL_MARKER_CONTENT,strlen(LOCAL_MARKER_CONTENT))!=0 )
				{
					fprintf ( stderr, "manticore: local instance marker '%s' is invalid\n", sMarker.c_str() );
					return 1;
				}
				bLocal = true;
			}
		}
	}

	localmode::SqlEndpoint_t tEndpoint;
	std::string sError;
	int iOwnedPid = 0;
	if ( bRemote )
	{
		if ( !ResolveRemoteEndpoint(szHost,iPort,tEndpoint,sError) )
		{
			fprintf ( stderr, "manticore: %s\n", sError.c_str() );
			return 1;
		}
	}
	else if ( bLocal )
	{
		tEndpoint.m_sUnix = Format ( "%s/%s", LOCAL_DATA_DIR, LOCAL_SOCKET );
		tEndpoint.m_sDescription = tEndpoint.m_sUnix;
		if ( !ValidateLocalDaemonOwnership(iOwnedPid,sError) )
		{
			fprintf ( stderr, "manticore: local instance is not running: %s\nRun 'manticore start local' to start it.\n", sError.c_str() );
			return 1;
		}
	}
	else if ( !ResolveConfiguredEndpoint ( szConfigFile, tEndpoint, sError ) )
	{
		fprintf ( stderr, "manticore: %s\n", sError.c_str() );
		return 1;
	}

	int iSocket = localmode::ConnectSocket ( sError, tEndpoint );
	if ( iSocket<0 )
	{
		if ( !bLocal )
		{
			fprintf ( stderr, "manticore: %s\n", sError.c_str() );
			return 1;
		}
		// The daemon binds the socket before it finishes module loading and calls
		// listen(). Let an immediate `searchd -l; manticore -e ...` sequence wait
		// for the already validated owned process instead of reopening mutable PID metadata.
		const int64_t iDeadline = MicroTimer() + 300000000;
		while ( iSocket<0 && MicroTimer()<iDeadline )
		{
			if ( kill ( iOwnedPid, 0 )<0 && errno==ESRCH )
				break;
			usleep ( 50000 );
			iSocket = localmode::ConnectSocket ( sError, tEndpoint, iDeadline );
		}
		if ( iSocket<0 )
		{
			fprintf ( stderr, "manticore: local instance is not running: %s\nRun 'manticore start local' to start it.\n", sError.c_str() );
			return 1;
		}
	}


	if ( szSql && *szSql )
	{
		const bool bAligned = isatty ( STDOUT_FILENO );
		localmode::QueryResult_e eResult = localmode::ExecuteSqlBatch ( iSocket, szSql, bAligned, bAligned, tEndpoint );
		close ( iSocket );
		return eResult==localmode::QueryResult_e::OK ? 0 : 1;
	}

	const bool bShowPrompt = isatty ( STDIN_FILENO ) && isatty ( STDOUT_FILENO );
	std::unique_ptr<localmode::LineEditor_i> pEditor;
	if ( bShowPrompt )
	{
		setlocale ( LC_CTYPE, "" );
		std::string sWarning;
		pEditor = localmode::CreateLineEditor ( g_sLocalDataDir, sWarning, localmode::CreateCompletionProvider ( tEndpoint ), bLocal );
		if ( !sWarning.empty() )
			fprintf ( stderr, "Warning: %s\n", sWarning.c_str() );
		if ( !pEditor )
			fprintf ( stderr, "Warning: interactive history is unavailable; using basic input\n" );
	}
	ScopedBasicInputSignals_c tBasicInputSignals ( bShowPrompt && !pEditor );
	int iResult = 0;
	std::string sPending;
	auto ReportIncompleteInput = [&] ( localmode::SqlInputState_e eState )
	{
		if ( eState==localmode::SqlInputState_e::UNTERMINATED_BLOCK_COMMENT )
			fputs ( "ERROR: unterminated block comment\n", stderr );
		else
			fputs ( "ERROR: unterminated quoted string\n", stderr );
		iResult = 1;
	};
	auto ExecuteSql = [&] ( const std::string & sInput )
	{
		std::string sSql = localmode::TrimInput ( sInput );
		if ( sSql.empty() )
			return true;
		if ( pEditor )
		{
			std::string sHistory = localmode::NormalizeSqlForHistory ( sSql.c_str() );
			std::string sHistoryError;
			if ( !pEditor->AddHistory(sHistory,sHistoryError) )
				fprintf ( stderr, "Warning: %s\n", sHistoryError.c_str() );
		}

		localmode::QueryResult_e eResult = localmode::ExecuteSqlBatch ( iSocket, sSql.c_str(), false, bShowPrompt, tEndpoint );
		if ( pEditor )
			pEditor->RefreshCompletions ( sSql, eResult==localmode::QueryResult_e::OK );
		if ( eResult!=localmode::QueryResult_e::OK )
			iResult = 1;
		if ( eResult==localmode::QueryResult_e::SQL_ERROR )
		{
			close ( iSocket );
			iSocket = localmode::ConnectSocket ( sError, tEndpoint );
			if ( iSocket<0 )
			{
				fprintf ( stderr, "manticore: %s\n", sError.c_str() );
				return false;
			}
		}
		return eResult!=localmode::QueryResult_e::CONNECTION_ERROR;
	};

	while ( true )
	{
		std::string sLine;
		bool bInterrupted = false;
		bool bRead = false;
		if ( pEditor )
			bRead = pEditor->Read ( sLine, sPending.empty() ? "manticore> " : "       -> ", bInterrupted );
		else
		{
			if ( bShowPrompt )
			{
				fputs ( sPending.empty() ? "manticore> " : "       -> ", stdout );
				fflush ( stdout );
			}
			bRead = (bool)std::getline ( std::cin, sLine );
			if ( !bRead && g_iBasicInputSignal )
			{
				g_iBasicInputSignal = 0;
				std::cin.clear();
				bInterrupted = true;
			}
		}

		if ( bInterrupted )
		{
			sPending.clear();
			continue;
		}
		if ( !bRead )
		{
			if ( sPending.empty() )
				break;
			localmode::SqlInputState_e eState = localmode::InspectSqlInput ( sPending.c_str() );
			if ( eState==localmode::SqlInputState_e::UNTERMINATED_QUOTE || eState==localmode::SqlInputState_e::UNTERMINATED_BLOCK_COMMENT )
				ReportIncompleteInput ( eState );
			else
				ExecuteSql ( sPending ); // EOF terminates a final un-delimited statement for compatibility.
			break;
		}

		if ( sPending.empty() )
		{
			std::string sCommand = localmode::TrimInput ( sLine );
			while ( !sCommand.empty() && sCommand.back()==';' )
			{
				sCommand.pop_back();
				sCommand = localmode::TrimInput ( sCommand );
			}
			if ( strcasecmp ( sCommand.c_str(), "exit" )==0 || strcasecmp ( sCommand.c_str(), "quit" )==0 )
				break;
		}

		if ( !sPending.empty() )
			sPending.push_back ( '\n' );
		sPending += sLine;
		std::string sComplete;
		if ( localmode::ExtractCompleteSqlPrefix(sPending,sComplete) && !ExecuteSql(sComplete) )
			break;
		localmode::SqlInputState_e eState = localmode::InspectSqlInput ( sPending.c_str() );
		if ( eState==localmode::SqlInputState_e::EMPTY )
			sPending.clear();
	}

	close ( iSocket );
	return iResult;
#endif
}

bool ProbeManticoreReady ( ManticoreClientTarget_e eTarget, const char * szConfigFile, std::string & sErrorOut, int64_t iDeadlineUS )
{
#if _WIN32
	(void)eTarget;
	(void)szConfigFile;
	(void)iDeadlineUS;
	sErrorOut = "client mode is not supported on Windows";
	return false;
#else
	localmode::SqlEndpoint_t tEndpoint;
	std::string sError;
	if ( eTarget==ManticoreClientTarget_e::LOCAL )
	{
		// searchd binds this relative name so local mode also works when the
		// absolute working-directory path exceeds sockaddr_un::sun_path.
		tEndpoint.m_sUnix = Format ( "%s/%s", LOCAL_DATA_DIR, LOCAL_SOCKET );
		tEndpoint.m_sDescription = tEndpoint.m_sUnix;
	}
	else if ( !ResolveConfiguredEndpoint ( szConfigFile, tEndpoint, sError ) )
	{
		sErrorOut = sError.c_str();
		return false;
	}

	bool bReady = localmode::ProbeEndpoint ( tEndpoint, sError, iDeadlineUS )==localmode::QueryResult_e::OK;
	if ( !bReady )
		sErrorOut = sError.c_str();
	return bReady;
#endif
}
