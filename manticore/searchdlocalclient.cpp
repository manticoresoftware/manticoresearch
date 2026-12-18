// Copyright (c) 2017-2026, Manticore Software LTD (https://manticoresearch.com)
//
// SQL client support for configless local searchd mode.

#include "searchdlocalinternal.h"

#include <nlohmann/json.hpp>

#include <cerrno>
#include <algorithm>
#include <cctype>
#include <climits>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <vector>

#if !_WIN32
#include <fcntl.h>
#include <netinet/in.h>
#include <poll.h>
#include <strings.h>
#include <sys/ioctl.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <sys/un.h>
#include <unistd.h>
#endif

namespace localmode
{

std::string TrimInput ( const std::string & sValue )
{
	auto iStart = sValue.find_first_not_of ( " \t\r\n\f\v" );
	if ( iStart==std::string::npos )
		return {};
	return sValue.substr ( iStart, sValue.find_last_not_of ( " \t\r\n\f\v" )-iStart+1 );
}

template<typename T>
T ClientError ( std::string & sError, T tResult, const char * szMessage, const char * szDetail=nullptr )
{
	if ( szDetail ) sError = Format ( "%s: %s", szMessage, szDetail ); else sError = szMessage;
	return tResult;
}

using Json = nlohmann::json;

const Json & GetItem ( const Json & tObject, const char * szName )
{
	static const Json tMissing;
	auto i = tObject.find(szName);
	return i==tObject.end() ? tMissing : *i;
}

struct LocalStatement_t
{
	std::string m_sSql;
	bool m_bVertical = false;
	bool m_bUnterminatedBlockComment = false;
};

struct SqlInputAnalysis_t
{
	SqlInputState_e m_eState = SqlInputState_e::EMPTY;
	size_t m_iCompleteEnd = 0;
};

SqlInputAnalysis_t AnalyzeSqlInput ( const char * szSql )
{
	enum class State_e { NORMAL, QUOTE, LINE_COMMENT, BLOCK_COMMENT };
	State_e eState = State_e::NORMAL;
	char cQuote = 0;
	bool bPending = false;
	SqlInputAnalysis_t tResult;
	const size_t iLength = szSql ? strlen ( szSql ) : 0;
	for ( size_t i=0; i<iLength; ++i )
	{
		char c = szSql[i];
		if ( eState==State_e::QUOTE )
		{
			if ( c=='\\' && i+1<iLength )
				++i;
			else if ( c==cQuote )
			{
				if ( i+1<iLength && szSql[i+1]==cQuote )
					++i;
				else
					eState = State_e::NORMAL;
			}
			continue;
		}
		if ( eState==State_e::LINE_COMMENT )
		{
			if ( c=='\n' || c=='\r' )
				eState = State_e::NORMAL;
			continue;
		}
		if ( eState==State_e::BLOCK_COMMENT )
		{
			if ( c=='*' && i+1<iLength && szSql[i+1]=='/' )
			{
				++i;
				eState = State_e::NORMAL;
			}
			continue;
		}

		if ( c=='\'' || c=='"' || c=='`' )
		{
			bPending = true;
			cQuote = c;
			eState = State_e::QUOTE;
		}
		else if ( c=='#' )
			eState = State_e::LINE_COMMENT;
		else if ( c=='-' && i+1<iLength && szSql[i+1]=='-' && ( i+2==iLength || isspace ( (unsigned char)szSql[i+2] ) ) )
		{
			++i;
			eState = State_e::LINE_COMMENT;
		}
		else if ( c=='/' && i+1<iLength && szSql[i+1]=='*' )
		{
			++i;
			eState = State_e::BLOCK_COMMENT;
		}
		else if ( c==';' || ( c=='\\' && i+1<iLength && szSql[i+1]=='G' ) )
		{
			if ( c=='\\' )
				++i;
			if ( bPending )
				tResult.m_iCompleteEnd = i+1;
			bPending = false;
		}
		else if ( !isspace ( (unsigned char)c ) )
			bPending = true;
	}

	if ( eState==State_e::QUOTE )
		tResult.m_eState = SqlInputState_e::UNTERMINATED_QUOTE;
	else if ( eState==State_e::BLOCK_COMMENT )
		tResult.m_eState = SqlInputState_e::UNTERMINATED_BLOCK_COMMENT;
	else if ( bPending )
		tResult.m_eState = SqlInputState_e::PENDING;
	else if ( tResult.m_iCompleteEnd )
		tResult.m_eState = SqlInputState_e::COMPLETE;
	return tResult;
}

SqlInputState_e InspectSqlInput ( const char * szSql )
{
	return AnalyzeSqlInput ( szSql ).m_eState;
}

bool ExtractCompleteSqlPrefix ( std::string & sInput, std::string & sComplete )
{
	size_t iCompleteEnd = AnalyzeSqlInput ( sInput.c_str() ).m_iCompleteEnd;
	if ( !iCompleteEnd )
		return false;
	sComplete.assign ( sInput, 0, iCompleteEnd );
	sInput.erase ( 0, iCompleteEnd );
	return true;
}

std::vector<LocalStatement_t> SplitSqlBatch ( const char * szSql )
{
	enum class State_e { NORMAL, QUOTE, LINE_COMMENT, BLOCK_COMMENT };
	State_e eState = State_e::NORMAL;
	char cQuote = 0;
	std::vector<LocalStatement_t> dStatements;
	std::string sCurrent;
	const size_t iLength = szSql ? strlen ( szSql ) : 0;
	auto AddSpace = [&] { if ( !sCurrent.empty() && !isspace ( (unsigned char)sCurrent.back() ) ) sCurrent.push_back ( ' ' ); };
	auto AddStatement = [&] ( bool bVertical, bool bUnterminatedBlockComment=false )
	{
		std::string sStatement = TrimInput ( sCurrent );
		if ( !sStatement.empty() || bUnterminatedBlockComment )
			dStatements.push_back ( { std::move(sStatement), bVertical, bUnterminatedBlockComment } );
		sCurrent.clear();
	};

	for ( size_t i=0; i<iLength; ++i )
	{
		char c = szSql[i];
		if ( eState==State_e::QUOTE )
		{
			sCurrent.push_back ( c );
			if ( c=='\\' && i+1<iLength )
				sCurrent.push_back ( szSql[++i] );
			else if ( c==cQuote )
			{
				if ( i+1<iLength && szSql[i+1]==cQuote )
					sCurrent.push_back ( szSql[++i] );
				else
					eState = State_e::NORMAL;
			}
			continue;
		}
		if ( eState==State_e::LINE_COMMENT )
		{
			if ( c=='\n' || c=='\r' )
			{
				AddSpace();
				eState = State_e::NORMAL;
			}
			continue;
		}
		if ( eState==State_e::BLOCK_COMMENT )
		{
			if ( c=='*' && i+1<iLength && szSql[i+1]=='/' )
			{
				AddSpace();
				++i;
				eState = State_e::NORMAL;
			}
			continue;
		}

		if ( c=='\'' || c=='"' || c=='`' )
		{
			cQuote = c;
			eState = State_e::QUOTE;
			sCurrent.push_back ( c );
		}
		else if ( c=='#' )
		{
			AddSpace();
			eState = State_e::LINE_COMMENT;
		}
		else if ( c=='-' && i+1<iLength && szSql[i+1]=='-' && ( i+2==iLength || isspace ( (unsigned char)szSql[i+2] ) ) )
		{
			AddSpace();
			++i;
			eState = State_e::LINE_COMMENT;
		}
		else if ( c=='/' && i+1<iLength && szSql[i+1]=='*' )
		{
			AddSpace();
			++i;
			eState = State_e::BLOCK_COMMENT;
		}
		else if ( c==';' )
			AddStatement ( false );
		else if ( c=='\\' && i+1<iLength && szSql[i+1]=='G' )
		{
			AddStatement ( true );
			++i;
		}
		else
			sCurrent.push_back ( c );
	}

	AddStatement ( false, eState==State_e::BLOCK_COMMENT );
	return dStatements;
}

std::string NormalizeSqlForHistory ( const char * szSql )
{
	std::string sHistory;
	for ( const LocalStatement_t & tStatement : SplitSqlBatch(szSql) )
	{
		if ( tStatement.m_sSql.empty() )
			continue;
		if ( !sHistory.empty() )
			sHistory.push_back ( ' ' );
		sHistory += tStatement.m_sSql;
		sHistory += tStatement.m_bVertical ? " \\G" : ";";
	}
	return sHistory;
}

std::vector<std::string> SplitSqlStatements ( const char * szSql )
{
	std::vector<std::string> dStatements;
	for ( LocalStatement_t & tStatement : SplitSqlBatch(szSql) )
		if ( !tStatement.m_sSql.empty() )
			dStatements.push_back ( std::move(tStatement.m_sSql) );
	return dStatements;
}

#if !_WIN32
bool HasSchemaChange ( const std::string & sLine )
{
	for ( const std::string & sStatement : SplitSqlStatements ( sLine.c_str() ) )
	{
		size_t iWordEnd = 0;
		while ( iWordEnd<sStatement.size() && isalpha ( (unsigned char)sStatement[iWordEnd] ) )
			++iWordEnd;
		std::string sCommand = sStatement.substr ( 0, iWordEnd );
		if ( strcasecmp ( sCommand.c_str(), "CREATE" )==0 || strcasecmp ( sCommand.c_str(), "ALTER" )==0
			|| strcasecmp ( sCommand.c_str(), "DROP" )==0 || strcasecmp ( sCommand.c_str(), "TRUNCATE" )==0 )
			return true;
	}
	return false;
}

bool ReportsAffectedRows ( const std::string & sStatement )
{
	std::string sTrimmed = TrimInput ( sStatement );
	static constexpr const char * dStatements[] = { "DELETE", "INSERT", "REPLACE", "UPDATE" };
	for ( const char * szKeyword : dStatements )
	{
		size_t iLength = strlen ( szKeyword );
		if ( sTrimmed.size()>=iLength && strncasecmp ( sTrimmed.c_str(), szKeyword, iLength )==0
			&& ( sTrimmed.size()==iLength || isspace ( (unsigned char)sTrimmed[iLength] ) ) )
			return true;
	}
	return false;
}
#endif

#if !_WIN32
int64_t EffectiveDeadline ( int64_t iDeadlineUS )
{
	return iDeadlineUS ? iDeadlineUS : MicroTimer()+30000000;
}

bool WaitSocket ( int iSocket, short iEvents, int64_t iDeadlineUS, std::string & sError )
{
	while ( true )
	{
		int64_t iRemaining = iDeadlineUS-MicroTimer();
		if ( iRemaining<=0 )
			return ClientError ( sError, false, "Manticore socket operation timed out" );
		pollfd tPoll { iSocket, iEvents, 0 };
		int iWaitMS = (int)std::min<int64_t> ( ( iRemaining+999 )/1000, INT_MAX );
		int iReady = poll ( &tPoll, 1, iWaitMS );
		if ( iReady>0 )
			return true;
		if ( iReady<0 && errno==EINTR )
			return ClientError ( sError, false, "Manticore socket operation interrupted" );
		if ( iReady<0 )
			return ClientError ( sError, false, "failed waiting for Manticore socket", strerror(errno) );
	}
}

bool SendAll ( int iSocket, const char * pData, size_t iLength, std::string & sError, int64_t iDeadlineUS=0 )
{
	iDeadlineUS = EffectiveDeadline ( iDeadlineUS );
	while ( iLength )
	{
		ssize_t iSent = send ( iSocket, pData, iLength, MSG_NOSIGNAL );
		if ( iSent<0 && ( errno==EAGAIN || errno==EWOULDBLOCK ) )
		{
			if ( !WaitSocket(iSocket,POLLOUT,iDeadlineUS,sError) )
				return false;
			continue;
		}
		if ( iSent<0 && errno==EINTR )
			return ClientError ( sError, false, "Manticore socket operation interrupted" );
		if ( iSent<=0 )
			return ClientError ( sError, false, "failed to send query", strerror(errno) );
		pData += iSent;
		iLength -= (size_t)iSent;
	}
	return true;
}

struct MysqlPacket_t
{
	BYTE m_uSequence = 0;
	std::vector<BYTE> m_dBody;
};

bool ReadExact ( int iSocket, BYTE * pData, size_t iLength, std::string & sError, int64_t iDeadlineUS )
{
	iDeadlineUS = EffectiveDeadline ( iDeadlineUS );
	while ( iLength )
	{
		ssize_t iRead = recv ( iSocket, pData, iLength, 0 );
		if ( iRead<0 && ( errno==EAGAIN || errno==EWOULDBLOCK ) )
		{
			if ( !WaitSocket(iSocket,POLLIN,iDeadlineUS,sError) )
				return false;
			continue;
		}
		if ( iRead<0 && errno==EINTR )
			return ClientError ( sError, false, "Manticore socket operation interrupted" );
		if ( iRead<=0 )
			return ClientError ( sError, false, "failed to read Manticore MySQL response", iRead==0 ? "connection closed" : strerror(errno) );
		pData += iRead;
		iLength -= (size_t)iRead;
	}
	return true;
}

bool ReadMysqlPacket ( int iSocket, MysqlPacket_t & tPacket, std::string & sError, int64_t iDeadlineUS=0 )
{
	static constexpr size_t MAX_CHUNK = 0xffffff;
	static constexpr size_t MAX_PACKET = 64*1024*1024;
	tPacket.m_dBody.clear();
	BYTE uExpectedSequence = 0;
	bool bFirst = true;
	while ( true )
	{
		BYTE dHeader[4];
		if ( !ReadExact(iSocket,dHeader,sizeof(dHeader),sError,iDeadlineUS) )
			return false;
		size_t iLength = dHeader[0] | ( (size_t)dHeader[1]<<8 ) | ( (size_t)dHeader[2]<<16 );
		if ( bFirst )
		{
			tPacket.m_uSequence = dHeader[3];
			uExpectedSequence = dHeader[3];
			bFirst = false;
		}
		if ( dHeader[3]!=uExpectedSequence )
			return ClientError ( sError, false, "invalid MySQL packet sequence from Manticore listener" );
		++uExpectedSequence;
		if ( iLength>MAX_PACKET-tPacket.m_dBody.size() )
			return ClientError ( sError, false, "Manticore MySQL packet is too large" );
		size_t iOldSize = tPacket.m_dBody.size();
		tPacket.m_dBody.resize ( iOldSize+iLength );
		if ( iLength && !ReadExact(iSocket,tPacket.m_dBody.data()+iOldSize,iLength,sError,iDeadlineUS) )
			return false;
		if ( iLength<MAX_CHUNK )
			return true;
	}
}

bool SendMysqlPacket ( int iSocket, BYTE uSequence, const std::vector<BYTE> & dBody, std::string & sError, int64_t iDeadlineUS=0 )
{
	static constexpr size_t MAX_CHUNK = 0xffffff;
	size_t iOffset = 0;
	while ( true )
	{
		size_t iLength = std::min ( MAX_CHUNK, dBody.size()-iOffset );
		BYTE dHeader[4] { (BYTE)iLength, (BYTE)(iLength>>8), (BYTE)(iLength>>16), uSequence++ };
		if ( !SendAll(iSocket,(const char*)dHeader,sizeof(dHeader),sError,iDeadlineUS)
			|| ( iLength && !SendAll(iSocket,(const char*)dBody.data()+iOffset,iLength,sError,iDeadlineUS) ) )
			return false;
		iOffset += iLength;
		if ( iLength<MAX_CHUNK )
			return true;
	}
}

std::string MysqlErrorText ( const std::vector<BYTE> & dBody )
{
	if ( dBody.size()<3 || dBody[0]!=0xff )
		return "invalid MySQL error packet";
	unsigned iCode = dBody[1] | ( (unsigned)dBody[2]<<8 );
	size_t iMessage = dBody.size()>=9 && dBody[3]=='#' ? 9 : 3;
	return "[" + std::to_string(iCode) + "] " + std::string ( (const char*)dBody.data()+iMessage, dBody.size()-iMessage );
}

bool InitializeMysqlConnection ( int iSocket, std::string & sError, int64_t iDeadlineUS )
{
	MysqlPacket_t tHandshake;
	if ( !ReadMysqlPacket(iSocket,tHandshake,sError,iDeadlineUS) )
		return false;
	if ( tHandshake.m_dBody.empty() || tHandshake.m_dBody[0]!=10 )
		return ClientError ( sError, false, "invalid handshake from Manticore MySQL listener" );

	constexpr uint32_t CLIENT_LONG_PASSWORD = 1;
	constexpr uint32_t CLIENT_LONG_FLAG = 4;
	constexpr uint32_t CLIENT_PROTOCOL_41 = 0x0200;
	constexpr uint32_t CLIENT_TRANSACTIONS = 0x2000;
	constexpr uint32_t CLIENT_SECURE_CONNECTION = 0x8000;
	constexpr uint32_t CLIENT_MULTI_RESULTS = 0x20000;
	constexpr uint32_t CLIENT_PLUGIN_AUTH = 0x80000;
	uint32_t uCapabilities = CLIENT_LONG_PASSWORD | CLIENT_LONG_FLAG | CLIENT_PROTOCOL_41 | CLIENT_TRANSACTIONS
		| CLIENT_SECURE_CONNECTION | CLIENT_MULTI_RESULTS | CLIENT_PLUGIN_AUTH;
	std::vector<BYTE> dReply;
	auto PutDword = [&] ( uint32_t uValue ) { for ( int i=0; i<4; ++i ) dReply.push_back ( (BYTE)(uValue>>(i*8)) ); };
	PutDword ( uCapabilities );
	PutDword ( 16*1024*1024 );
	dReply.push_back ( 33 );
	dReply.insert ( dReply.end(), 23, 0 );
	dReply.push_back ( 0 ); // anonymous user
	dReply.push_back ( 0 ); // empty authentication response
	static constexpr char sPlugin[] = "mysql_native_password";
	dReply.insert ( dReply.end(), sPlugin, sPlugin+sizeof(sPlugin) );
	if ( !SendMysqlPacket(iSocket,1,dReply,sError,iDeadlineUS) )
		return false;

	MysqlPacket_t tAuth;
	if ( !ReadMysqlPacket(iSocket,tAuth,sError,iDeadlineUS) )
		return false;
	if ( !tAuth.m_dBody.empty() && tAuth.m_dBody[0]==0x00 )
		return true;
	if ( !tAuth.m_dBody.empty() && tAuth.m_dBody[0]==0xff )
	{
		sError = MysqlErrorText ( tAuth.m_dBody ).c_str();
		return false;
	}
	return ClientError ( sError, false, "unsupported authentication response from Manticore MySQL listener" );
}

bool StartNonblockingConnect ( int iSocket, const sockaddr * pAddress, socklen_t iLength, int64_t iDeadlineUS, std::string & sError )
{
	int iFlags = fcntl ( iSocket, F_GETFL, 0 );
	if ( iFlags<0 || fcntl(iSocket,F_SETFL,iFlags|O_NONBLOCK)<0 )
		return ClientError ( sError, false, "failed to make Manticore socket nonblocking", strerror(errno) );
	if ( connect(iSocket,pAddress,iLength)==0 )
		return true;
	if ( errno!=EINPROGRESS && errno!=EWOULDBLOCK )
		return false;
	if ( !WaitSocket(iSocket,POLLOUT,iDeadlineUS,sError) )
		return false;
	int iConnectError = 0;
	socklen_t iErrorLength = sizeof(iConnectError);
	if ( getsockopt(iSocket,SOL_SOCKET,SO_ERROR,&iConnectError,&iErrorLength)<0 || iConnectError )
	{
		errno = iConnectError ? iConnectError : errno;
		return false;
	}
	return true;
}

int ConnectSocket ( std::string & sError, const SqlEndpoint_t & tEndpoint, int64_t iDeadlineUS )
{
	iDeadlineUS = EffectiveDeadline ( iDeadlineUS );
	sError = "";
	if ( tEndpoint.m_sUnix.empty() )
	{
		int iSocket = socket ( AF_INET, SOCK_STREAM, 0 );
		if ( iSocket<0 )
			return ClientError ( sError, -1, "failed to create configured socket", strerror(errno) );

		sockaddr_in tAddress {};
		tAddress.sin_family = AF_INET;
		tAddress.sin_port = htons ( tEndpoint.m_iPort );
		tAddress.sin_addr.s_addr = tEndpoint.m_uIP;
		if ( !StartNonblockingConnect(iSocket,(sockaddr*)&tAddress,sizeof(tAddress),iDeadlineUS,sError) )
		{
			if ( sError.empty() )
				sError = Format ( "cannot connect to Manticore instance at %s: %s", tEndpoint.m_sDescription.c_str(), strerror(errno) );
			close ( iSocket );
			return -1;
		}
		if ( tEndpoint.m_bMysql && !InitializeMysqlConnection(iSocket,sError,iDeadlineUS) )
		{
			close ( iSocket );
			return -1;
		}
		return iSocket;
	}

	sockaddr_un tAddress {};
	if ( tEndpoint.m_sUnix.size()>= (int)sizeof(tAddress.sun_path) )
		return ClientError ( sError, -1, "Manticore socket path is too long", tEndpoint.m_sUnix.c_str() );

	int iSocket = socket ( AF_UNIX, SOCK_STREAM, 0 );
	if ( iSocket<0 )
		return ClientError ( sError, -1, "failed to create Manticore socket", strerror(errno) );

	tAddress.sun_family = AF_UNIX;
	strncpy ( tAddress.sun_path, tEndpoint.m_sUnix.c_str(), sizeof(tAddress.sun_path)-1 );
	if ( !StartNonblockingConnect(iSocket,(sockaddr*)&tAddress,sizeof(tAddress),iDeadlineUS,sError) )
	{
		if ( sError.empty() )
			sError = Format ( "cannot connect to Manticore instance at %s: %s", tEndpoint.m_sDescription.c_str(), strerror(errno) );
		close ( iSocket );
		return -1;
	}
	return iSocket;
}

bool IsSocketClosed ( int iSocket )
{
	char cProbe;
	ssize_t iRead = recv ( iSocket, &cProbe, 1, MSG_PEEK | MSG_DONTWAIT );
	return iRead==0 || ( iRead<0 && errno!=EAGAIN && errno!=EWOULDBLOCK && errno!=EINTR );
}

bool ReadHttpResponse ( int iSocket, int & iStatus, std::string & sBody, std::string & sError, int64_t iDeadlineUS=0 )
{
	iDeadlineUS = EffectiveDeadline ( iDeadlineUS );
	std::string sResponse;
	char sBuffer[8192];
	size_t iHeaderEnd = std::string::npos;

	while ( ( iHeaderEnd=sResponse.find("\r\n\r\n") )==std::string::npos )
	{
		ssize_t iRead = recv ( iSocket, sBuffer, sizeof(sBuffer), 0 );
		if ( iRead<0 && ( errno==EAGAIN || errno==EWOULDBLOCK ) )
		{
			if ( !WaitSocket(iSocket,POLLIN,iDeadlineUS,sError) ) return false;
			continue;
		}
		if ( iRead<0 && errno==EINTR ) return ClientError ( sError, false, "Manticore socket operation interrupted" );
		if ( iRead<=0 )
			return ClientError ( sError, false, "failed to read Manticore HTTP response", iRead==0 ? "connection closed" : strerror(errno) );
		sResponse.append ( sBuffer, (size_t)iRead );
		if ( sResponse.size()>1024*1024 )
			return ClientError ( sError, false, "Manticore HTTP response header is too large" );
	}

	if ( sscanf ( sResponse.c_str(), "HTTP/%*d.%*d %d", &iStatus )!=1 )
		return ClientError ( sError, false, "invalid response from Manticore instance" );

	size_t iContentLength = std::string::npos;
	size_t iLine = sResponse.find ( "\r\n" )+2;
	while ( iLine<iHeaderEnd )
	{
		size_t iLineEnd = sResponse.find ( "\r\n", iLine );
		std::string sHeader = sResponse.substr ( iLine, iLineEnd-iLine );
		if ( strncasecmp ( sHeader.c_str(), "content-length:", 15 )==0 )
			iContentLength = strtoull ( sHeader.c_str()+15, nullptr, 10 );
		iLine = iLineEnd+2;
	}

	if ( iContentLength==std::string::npos )
		return ClientError ( sError, false, "Manticore HTTP response has no Content-Length" );

	const size_t iBodyBegin = iHeaderEnd+4;
	while ( sResponse.size()-iBodyBegin<iContentLength )
	{
		ssize_t iRead = recv ( iSocket, sBuffer, sizeof(sBuffer), 0 );
		if ( iRead<0 && ( errno==EAGAIN || errno==EWOULDBLOCK ) )
		{
			if ( !WaitSocket(iSocket,POLLIN,iDeadlineUS,sError) ) return false;
			continue;
		}
		if ( iRead<0 && errno==EINTR ) return ClientError ( sError, false, "Manticore socket operation interrupted" );
		if ( iRead<=0 )
			return ClientError ( sError, false, "incomplete Manticore HTTP response", iRead==0 ? "connection closed" : strerror(errno) );
		sResponse.append ( sBuffer, (size_t)iRead );
	}

	sBody.assign ( sResponse, iBodyBegin, iContentLength );
	return true;
}

QueryResult_e ProbeEndpoint ( const SqlEndpoint_t & tEndpoint, std::string & sError, int64_t iDeadlineUS )
{
	iDeadlineUS = EffectiveDeadline ( iDeadlineUS );
	int iSocket = ConnectSocket ( sError, tEndpoint, iDeadlineUS );
	if ( iSocket<0 )
		return QueryResult_e::CONNECTION_ERROR;
	ScopeExit tCleanup { [&] { close ( iSocket ); } };

	static constexpr char sQuery[] = "SELECT 1";
	std::string sRequest = "POST /sql?mode=raw HTTP/1.1\r\nHost: localhost\r\nContent-Type: text/plain\r\nConnection: close\r\nContent-Length: ";
	sRequest += std::to_string ( sizeof(sQuery)-1 );
	sRequest += "\r\n\r\n";
	sRequest += sQuery;
	if ( !SendAll ( iSocket, sRequest.data(), sRequest.size(), sError, iDeadlineUS ) )
		return QueryResult_e::CONNECTION_ERROR;

	int iStatus = 0;
	std::string sBody;
	if ( !ReadHttpResponse ( iSocket, iStatus, sBody, sError, iDeadlineUS ) )
		return QueryResult_e::CONNECTION_ERROR;
	if ( iStatus<200 || iStatus>=300 )
	{
		sError = Format ( "Manticore readiness query returned HTTP status %d", iStatus );
		return QueryResult_e::SQL_ERROR;
	}
	const auto tRoot = Json::parse ( sBody, nullptr, false );
	if ( !tRoot.is_array() || tRoot.size()!=1 )
	{
		sError = "invalid response to Manticore readiness query";
		return QueryResult_e::SQL_ERROR;
	}
	const auto & tResult = tRoot.front();
	const auto & tError = GetItem ( tResult, "error" );
	if ( tError.is_string() && *tError.get_ref<const std::string &>().c_str() )
	{
		sError = tError.get_ref<const std::string &>().c_str();
		return QueryResult_e::SQL_ERROR;
	}
	const auto & tRows = GetItem ( tResult, "data" );
	if ( !tRows.is_array() || tRows.size()!=1 )
	{
		sError = "invalid data in Manticore readiness response";
		return QueryResult_e::SQL_ERROR;
	}
	const auto & tRow = tRows.front();
	const auto & tValue = GetItem ( tRow, "1" );
	if ( !tValue.is_number_integer() || tValue!=1 )
	{
		sError = "unexpected result from Manticore readiness query";
		return QueryResult_e::SQL_ERROR;
	}
	return QueryResult_e::OK;
}
#endif

std::string EscapeValue ( const char * szValue )
{
	if ( !szValue )
		return "NULL";

	std::string sResult;
	for ( const unsigned char * p=(const unsigned char*)szValue; *p; ++p )
	{
		switch ( *p )
		{
		case '\n': sResult += "\\n"; break;
		case '\r': sResult += "\\r"; break;
		case 9: sResult.push_back ( '\\' ); sResult.push_back ( 't' ); break;
		case '\\': sResult += "\\\\"; break;
		default: sResult.push_back ( (char)*p ); break;
		}
	}
	return sResult;
}

std::string JsonValueToString ( const Json & tValue )
{
	if ( tValue.is_null() )
		return "NULL";
	if ( tValue.is_string() )
		return EscapeValue ( tValue.get_ref<const std::string &>().c_str() );
	if ( tValue.is_boolean() )
		return tValue.get<bool>() ? "1" : "0";
	if ( tValue.is_number_float() )
	{
		char szNumber[64];
		snprintf ( szNumber, sizeof(szNumber), "%.17g", tValue.get<double>() );
		return szNumber;
	}
	return EscapeValue ( tValue.dump().c_str() );
}

struct LocalColumn_t
{
	std::string m_sName;
	bool m_bNumeric = false;
};

bool IsUtf8Terminal()
{
	const char * szLocale = getenv ( "LC_ALL" );
	if ( !szLocale || !*szLocale ) szLocale = getenv ( "LC_CTYPE" );
	if ( !szLocale || !*szLocale ) szLocale = getenv ( "LANG" );
	if ( !szLocale )
		return false;
	std::string sLocale = szLocale;
	std::transform ( sLocale.begin(), sLocale.end(), sLocale.begin(), [] ( unsigned char c ) { return (char)toupper(c); } );
	return sLocale.find("UTF-8")!=std::string::npos || sLocale.find("UTF8")!=std::string::npos;
}

struct FrameChars_t
{
	const char * m_szTopLeft;
	const char * m_szTopMiddle;
	const char * m_szTopRight;
	const char * m_szMiddleLeft;
	const char * m_szMiddle;
	const char * m_szMiddleRight;
	const char * m_szBottomLeft;
	const char * m_szBottomMiddle;
	const char * m_szBottomRight;
	const char * m_szHorizontal;
	const char * m_szVertical;
	const char * m_szEllipsis;
};

FrameChars_t GetFrameChars()
{
	if ( IsUtf8Terminal() )
		return { "┌", "┬", "┐", "├", "┼", "┤", "└", "┴", "┘", "─", "│", "…" };
	return { "+", "+", "+", "+", "+", "+", "+", "+", "+", "-", "|", "~" };
}

size_t CodepointWidth ( int iCode )
{
	bool bCombining = ( iCode>=0x0300 && iCode<=0x036F ) || ( iCode>=0x1AB0 && iCode<=0x1AFF )
		|| ( iCode>=0x1DC0 && iCode<=0x1DFF ) || ( iCode>=0x20D0 && iCode<=0x20FF ) || ( iCode>=0xFE20 && iCode<=0xFE2F );
	bool bWide = ( iCode>=0x1100 && iCode<=0x115F ) || iCode==0x2329 || iCode==0x232A
		|| ( iCode>=0x2E80 && iCode<=0xA4CF && iCode!=0x303F ) || ( iCode>=0xAC00 && iCode<=0xD7A3 )
		|| ( iCode>=0xF900 && iCode<=0xFAFF ) || ( iCode>=0xFE10 && iCode<=0xFE19 )
		|| ( iCode>=0xFE30 && iCode<=0xFE6F ) || ( iCode>=0xFF00 && iCode<=0xFF60 )
		|| ( iCode>=0xFFE0 && iCode<=0xFFE6 ) || ( iCode>=0x1F300 && iCode<=0x1FAFF )
		|| ( iCode>=0x20000 && iCode<=0x3FFFD );
	return bCombining ? 0 : bWide ? 2 : 1;
}

inline int DecodeUtf8 ( const BYTE * & pBuf )
{
	BYTE v = *pBuf++;
	if ( !v )
		return 0;

	// check for 7-bit case
	if ( v<128 )
		return v;

	// get number of bytes
	int iBytes = 0;
	while ( v & 0x80 )
	{
		iBytes++;
		v <<= 1;
	}

	// check for valid number of bytes
	if ( iBytes<2 || iBytes>4 )
		return -1;

	int iCode = ( v >> iBytes );
	iBytes--;
	do
	{
		if ( !(*pBuf) )
			return 0; // unexpected eof

		if ( ((*pBuf) & 0xC0)!=0x80 )
			return -1; // invalid code

		iCode = ( iCode<<6 ) + ( (*pBuf) & 0x3F );
		iBytes--;
		pBuf++;
	} while ( iBytes );

	// all good
	return iCode;
}

size_t TerminalWidth ( const std::string & sValue )
{
	size_t iWidth = 0;
	const BYTE * p = (const BYTE*)sValue.c_str();
	while ( *p )
	{
		int iCode = DecodeUtf8 ( p );
		iWidth += iCode<0 ? 1 : CodepointWidth ( iCode );
	}
	return iWidth;
}

std::string TruncateCell ( const std::string & sValue, size_t iLimit, const char * szEllipsis )
{
	if ( TerminalWidth(sValue)<=iLimit )
		return sValue;
	if ( !iLimit )
		return {};
	std::string sResult;
	size_t iWidth = 0;
	const BYTE * p = (const BYTE*)sValue.c_str();
	while ( *p )
	{
		const BYTE * pStart = p;
		int iCode = DecodeUtf8 ( p );
		size_t iCodeWidth = iCode<0 ? 1 : CodepointWidth ( iCode );
		if ( iWidth+iCodeWidth>=iLimit )
			break;
		sResult.append ( (const char*)pStart, p-pStart );
		iWidth += iCodeWidth;
	}
	return sResult + szEllipsis;
}

void LimitWidthsToTerminal ( std::vector<size_t> & dWidths )
{
#if !_WIN32
	winsize tSize {};
	if ( ioctl ( STDOUT_FILENO, TIOCGWINSZ, &tSize )<0 || !tSize.ws_col || dWidths.empty() )
		return;
	size_t iFixed = dWidths.size()*3+1;
	if ( iFixed+dWidths.size()>tSize.ws_col )
		return;
	size_t iAvailable = tSize.ws_col-iFixed;
	size_t iTotal = 0;
	for ( size_t iWidth : dWidths )
		iTotal += iWidth;
	if ( iTotal<=iAvailable )
		return;
	size_t iInitial = std::max ( (size_t)1, iAvailable/dWidths.size() );
	std::vector<size_t> dOriginal = dWidths;
	for ( size_t & iWidth : dWidths )
		iWidth = std::min ( iWidth, iInitial );
	iTotal = 0;
	for ( size_t iWidth : dWidths )
		iTotal += iWidth;
	while ( iTotal<iAvailable )
	{
		bool bChanged = false;
		for ( size_t i=0; i<dWidths.size() && iTotal<iAvailable; ++i )
			if ( dWidths[i]<dOriginal[i] )
			{
				++dWidths[i];
				++iTotal;
				bChanged = true;
			}
		if ( !bChanged )
			break;
	}
#endif
}

bool IsNumericType ( const char * szType )
{
	if ( !szType )
		return false;
	std::string sType = szType;
	for ( char & c : sType )
		c = (char)tolower ( (unsigned char)c );
	for ( const char * szNumeric : { "int", "long", "float", "double", "decimal", "uint", "bool" } )
		if ( sType.find ( szNumeric )!=std::string::npos )
			return true;
	return false;
}

void PrintBorder ( const char * szLeft, const char * szMiddle, const char * szRight, const char * szHorizontal, const std::vector<size_t> & dWidths )
{
	fputs ( szLeft, stdout );
	for ( size_t i=0; i<dWidths.size(); ++i )
	{
		if ( i )
			fputs ( szMiddle, stdout );
		for ( size_t j=0; j<dWidths[i]+2; ++j )
			fputs ( szHorizontal, stdout );
	}
	fprintf ( stdout, "%s\n", szRight );
}

void PrintInteractiveRow ( const std::vector<std::string> & dRow, const std::vector<size_t> & dWidths, const std::vector<LocalColumn_t> & dColumns, const FrameChars_t & tFrame, bool bHeader=false )
{
	fputs ( tFrame.m_szVertical, stdout );
	for ( size_t i=0; i<dRow.size(); ++i )
	{
		std::string sCell = TruncateCell ( dRow[i], dWidths[i], tFrame.m_szEllipsis );
		fputc ( ' ', stdout );
		size_t iPadding = dWidths[i]-TerminalWidth ( sCell );
		if ( !bHeader && dColumns[i].m_bNumeric )
			fprintf ( stdout, "%*s", (int)iPadding, "" );
		fputs ( sCell.c_str(), stdout );
		if ( bHeader || !dColumns[i].m_bNumeric )
			fprintf ( stdout, "%*s", (int)iPadding, "" );
		fprintf ( stdout, " %s", tFrame.m_szVertical );
	}
	fputc ( '\n', stdout );
}

void PrintVerticalRows ( const std::vector<std::string> & dColumnNames, const std::vector<std::vector<std::string>> & dRows )
{
	size_t iNameWidth = 0;
	for ( const std::string & sName : dColumnNames )
		iNameWidth = std::max ( iNameWidth, TerminalWidth(sName) );

	for ( size_t iRow=0; iRow<dRows.size(); ++iRow )
	{
		fprintf ( stdout, "*************************** %zu. row ***************************\n", iRow+1 );
		for ( size_t iColumn=0; iColumn<dColumnNames.size(); ++iColumn )
		{
			fprintf ( stdout, "%*s", (int)( iNameWidth-TerminalWidth(dColumnNames[iColumn]) ), "" );
			fprintf ( stdout, "%s: %s\n", dColumnNames[iColumn].c_str(), dRows[iRow][iColumn].c_str() );
		}
	}
}

void PrintElapsed ( int64_t iElapsedUS )
{
	if ( iElapsedUS>=0 )
		fprintf ( stdout, " (%.3f ms)", iElapsedUS/1000.0 );
	fputc ( '\n', stdout );
}

bool PrintSqlResponse ( const std::string & sBody, std::string & sError, bool bInteractive, int64_t iElapsedUS, bool bAffectedRows, bool bVertical )
{
	const auto tRoot = Json::parse ( sBody, nullptr, false );
	if ( tRoot.is_discarded() )
		return ClientError ( sError, false, "invalid JSON response from Manticore instance" );

	if ( !tRoot.is_array() )
	{
		const auto & tError = GetItem ( tRoot, "error" );
		sError = tError.is_string() ? tError.get_ref<const std::string &>().c_str() : sBody.c_str();
		return false;
	}

	for ( const auto & tResult : tRoot )
	{
		const auto & tError = GetItem ( tResult, "error" );
		if ( tError.is_string() && *tError.get_ref<const std::string &>().c_str() )
		{
			sError = tError.get_ref<const std::string &>().c_str();
			return false;
		}

		std::vector<LocalColumn_t> dColumnInfo;
		const auto & tColumns = GetItem ( tResult, "columns" );
		if ( tColumns.is_array() )
			for ( const auto & tColumn : tColumns )
			{
				if ( !tColumn.is_object() )
					return ClientError ( sError, false, "invalid column metadata in Manticore response" );
				LocalColumn_t tInfo;
				if ( !tColumn.empty() )
				{
					tInfo.m_sName = tColumn.begin().key();
					const auto & tType = GetItem ( *tColumn.begin(), "type" );
					tInfo.m_bNumeric = tType.is_string() && IsNumericType ( tType.get_ref<const std::string &>().c_str() );
				}
				if ( tInfo.m_sName.empty() )
					return ClientError ( sError, false, "invalid column metadata in Manticore response" );
				dColumnInfo.push_back ( std::move(tInfo) );
			}

		std::vector<std::vector<std::string>> dRows;
		std::vector<size_t> dWidths;
		dWidths.reserve ( dColumnInfo.size() );
		for ( const LocalColumn_t & tColumn : dColumnInfo )
			dWidths.push_back ( TerminalWidth ( tColumn.m_sName ) );

		const auto & tRows = GetItem ( tResult, "data" );
		if ( tRows.is_array() )
			for ( const auto & tRow : tRows )
			{
				std::vector<std::string> dRow;
				dRow.reserve ( dColumnInfo.size() );
				for ( size_t i=0; i<dColumnInfo.size(); ++i )
				{
					dRow.push_back ( JsonValueToString ( GetItem ( tRow, dColumnInfo[i].m_sName.c_str() ) ) );
					dWidths[i] = std::max ( dWidths[i], TerminalWidth ( dRow.back() ) );
				}
				dRows.push_back ( std::move(dRow) );
			}

		if ( !dColumnInfo.empty() && ( !bInteractive || !dRows.empty() ) )
		{
			std::vector<std::string> dColumnNames;
			for ( const LocalColumn_t & tColumn : dColumnInfo )
				dColumnNames.push_back ( tColumn.m_sName );
			if ( bVertical )
				PrintVerticalRows ( dColumnNames, dRows );
			else if ( bInteractive )
			{
				FrameChars_t tFrame = GetFrameChars();
				LimitWidthsToTerminal ( dWidths );
				PrintBorder ( tFrame.m_szTopLeft, tFrame.m_szTopMiddle, tFrame.m_szTopRight, tFrame.m_szHorizontal, dWidths );
				PrintInteractiveRow ( dColumnNames, dWidths, dColumnInfo, tFrame, true );
				PrintBorder ( tFrame.m_szMiddleLeft, tFrame.m_szMiddle, tFrame.m_szMiddleRight, tFrame.m_szHorizontal, dWidths );
				for ( const auto & dRow : dRows )
					PrintInteractiveRow ( dRow, dWidths, dColumnInfo, tFrame );
				PrintBorder ( tFrame.m_szBottomLeft, tFrame.m_szBottomMiddle, tFrame.m_szBottomRight, tFrame.m_szHorizontal, dWidths );
			}
			else
			{
				auto PrintTsv = [] ( const std::vector<std::string> & dRow )
				{
					for ( size_t i=0; i<dRow.size(); ++i )
					{
						if ( i ) fputc ( '	', stdout );
						fputs ( dRow[i].c_str(), stdout );
					}
					fputc ( '\n', stdout );
				};
				PrintTsv ( dColumnNames );
				for ( const auto & dRow : dRows )
					PrintTsv ( dRow );
			}
		}

		if ( bInteractive )
		{
			if ( !dColumnInfo.empty() )
			{
				if ( dRows.empty() )
					fputs ( "Empty set", stdout );
				else
					fprintf ( stdout, "%zu row%s in set", dRows.size(), dRows.size()==1 ? "" : "s" );
			}
			else
			{
				const auto & tTotal = GetItem ( tResult, "total" );
				int64_t iAffected = tTotal.is_number_integer() ? tTotal.get<int64_t>() : 0;
				if ( bAffectedRows || iAffected )
					fprintf ( stdout, "Query OK, %lld row%s affected", (long long)iAffected, iAffected==1 ? "" : "s" );
				else
					fputs ( "Query OK", stdout );
			}
			PrintElapsed ( iElapsedUS );
		}

		const auto & tWarning = GetItem ( tResult, "warning" );
		if ( tWarning.is_string() && *tWarning.get_ref<const std::string &>().c_str() )
			fprintf ( stderr, "Warning: %s\n", tWarning.get_ref<const std::string &>().c_str() );
	}

	return true;
}

bool ParseHttpError ( const std::string & sBody, std::string & sError )
{
	const auto tRoot = Json::parse ( sBody, nullptr, false );
	if ( tRoot.is_discarded() )
		return ClientError ( sError, false, sBody.c_str() );
	const auto & tError = GetItem ( tRoot, "error" );
	sError = tError.is_string() ? tError.get_ref<const std::string &>().c_str() : sBody.c_str();
	return true;
}

#if !_WIN32
bool ReadLengthEncodedInteger ( const std::vector<BYTE> & dBody, size_t & iPos, uint64_t & uValue, bool & bNull )
{
	if ( iPos>=dBody.size() )
		return false;
	BYTE uFirst = dBody[iPos++];
	bNull = uFirst==0xfb;
	if ( bNull ) { uValue = 0; return true; }
	if ( uFirst<0xfb ) { uValue = uFirst; return true; }
	size_t iBytes = uFirst==0xfc ? 2 : uFirst==0xfd ? 3 : uFirst==0xfe ? 8 : 0;
	if ( !iBytes || iPos+iBytes>dBody.size() )
		return false;
	uValue = 0;
	for ( size_t i=0; i<iBytes; ++i )
		uValue |= (uint64_t)dBody[iPos++] << ( i*8 );
	return true;
}

bool ReadLengthEncodedString ( const std::vector<BYTE> & dBody, size_t & iPos, std::string & sValue, bool & bNull )
{
	uint64_t uLength = 0;
	if ( !ReadLengthEncodedInteger(dBody,iPos,uLength,bNull) || ( !bNull && ( uLength>dBody.size() || iPos+uLength>dBody.size() ) ) )
		return false;
	if ( bNull )
		sValue = "NULL";
	else
	{
		sValue.assign ( (const char*)dBody.data()+iPos, (size_t)uLength );
		iPos += (size_t)uLength;
	}
	return true;
}

std::string EscapeJsonString ( const std::string & sValue )
{
	static constexpr char dHex[] = "0123456789abcdef";
	std::string sEscaped;
	for ( unsigned char c : sValue )
	{
		switch ( c )
		{
		case '"': sEscaped += "\\\""; break;
		case '\\': sEscaped += "\\\\"; break;
		case '\b': sEscaped += "\\b"; break;
		case '\f': sEscaped += "\\f"; break;
		case '\n': sEscaped += "\\n"; break;
		case '\r': sEscaped += "\\r"; break;
		case '\t': sEscaped += "\\t"; break;
		default:
			if ( c<0x20 )
			{
				sEscaped += "\\u00";
				sEscaped.push_back ( dHex[c>>4] );
				sEscaped.push_back ( dHex[c&15] );
			}
			else
				sEscaped.push_back ( (char)c );
		}
	}
	return sEscaped;
}

bool IsMysqlNumericType ( BYTE uType )
{
	switch ( uType )
	{
	case 1: case 2: case 3: case 4: case 5: case 8: case 9: case 13: case 16: case 246:
		return true;
	default:
		return false;
	}
}

bool ParseMysqlColumn ( const std::vector<BYTE> & dBody, LocalColumn_t & tColumn )
{
	size_t iPos = 0;
	std::string sIgnored;
	bool bNull = false;
	for ( int i=0; i<4; ++i )
		if ( !ReadLengthEncodedString(dBody,iPos,sIgnored,bNull) ) return false;
	if ( !ReadLengthEncodedString(dBody,iPos,tColumn.m_sName,bNull) || bNull ) return false;
	if ( !ReadLengthEncodedString(dBody,iPos,sIgnored,bNull) ) return false;
	if ( iPos>=dBody.size() ) return false;
	BYTE uFixedLength = dBody[iPos++];
	if ( uFixedLength<7 || iPos+uFixedLength>dBody.size() ) return false;
	tColumn.m_bNumeric = IsMysqlNumericType ( dBody[iPos+6] );
	return true;
}

std::string BuildMysqlJsonResult ( const std::vector<LocalColumn_t> & dColumns, const std::vector<std::vector<std::string>> & dRows, uint64_t uAffected )
{
	std::string sJson = "[{";
	if ( !dColumns.empty() )
	{
		sJson += "\"columns\":[";
		for ( size_t i=0; i<dColumns.size(); ++i )
		{
			if ( i ) sJson += ',';
			sJson += "{\"" + EscapeJsonString(dColumns[i].m_sName) + "\":{\"type\":\"" + ( dColumns[i].m_bNumeric ? "int" : "string" ) + "\"}}";
		}
		sJson += "],\"data\":[";
		for ( size_t iRow=0; iRow<dRows.size(); ++iRow )
		{
			if ( iRow ) sJson += ',';
			sJson += '{';
			for ( size_t iCol=0; iCol<dColumns.size(); ++iCol )
			{
				if ( iCol ) sJson += ',';
				sJson += "\"" + EscapeJsonString(dColumns[iCol].m_sName) + "\":\"" + EscapeJsonString(dRows[iRow][iCol]) + "\"";
			}
			sJson += '}';
		}
		sJson += "],";
	}
	sJson += "\"total\":" + std::to_string ( dColumns.empty() ? uAffected : dRows.size() ) + ",\"error\":\"\",\"warning\":\"\"}]";
	return sJson;
}

QueryResult_e ExecuteMysqlStatement ( int iSocket, const std::string & sStatement, std::string & sBody, std::string & sError )
{
	std::vector<BYTE> dQuery { 3 }; // COM_QUERY
	dQuery.insert ( dQuery.end(), sStatement.begin(), sStatement.end() );
	if ( !SendMysqlPacket(iSocket,0,dQuery,sError) )
		return QueryResult_e::CONNECTION_ERROR;

	MysqlPacket_t tPacket;
	if ( !ReadMysqlPacket(iSocket,tPacket,sError) )
		return QueryResult_e::CONNECTION_ERROR;
	if ( tPacket.m_dBody.empty() )
	{
		sError = "empty response from Manticore MySQL listener";
		return QueryResult_e::SQL_ERROR;
	}
	if ( tPacket.m_dBody[0]==0xff )
	{
		sError = MysqlErrorText ( tPacket.m_dBody ).c_str();
		return QueryResult_e::SQL_ERROR;
	}
	if ( tPacket.m_dBody[0]==0x00 )
	{
		size_t iPos = 1;
		uint64_t uAffected = 0;
		bool bNull = false;
		if ( !ReadLengthEncodedInteger(tPacket.m_dBody,iPos,uAffected,bNull) )
		{
			sError = "invalid OK packet from Manticore MySQL listener";
			return QueryResult_e::SQL_ERROR;
		}
		sBody = BuildMysqlJsonResult ( {}, {}, uAffected );
		return QueryResult_e::OK;
	}

	size_t iPos = 0;
	uint64_t uColumnCount = 0;
	bool bNull = false;
	if ( !ReadLengthEncodedInteger(tPacket.m_dBody,iPos,uColumnCount,bNull) || bNull || uColumnCount>4096 )
	{
		sError = "invalid column count from Manticore MySQL listener";
		return QueryResult_e::SQL_ERROR;
	}
	std::vector<LocalColumn_t> dColumns ( (size_t)uColumnCount );
	for ( LocalColumn_t & tColumn : dColumns )
	{
		if ( !ReadMysqlPacket(iSocket,tPacket,sError) ) return QueryResult_e::CONNECTION_ERROR;
		if ( !ParseMysqlColumn(tPacket.m_dBody,tColumn) )
		{
			sError = "invalid column metadata from Manticore MySQL listener";
			return QueryResult_e::SQL_ERROR;
		}
	}
	if ( !ReadMysqlPacket(iSocket,tPacket,sError) ) return QueryResult_e::CONNECTION_ERROR;
	if ( tPacket.m_dBody.empty() || tPacket.m_dBody[0]!=0xfe || tPacket.m_dBody.size()>=9 )
	{
		sError = "missing column terminator from Manticore MySQL listener";
		return QueryResult_e::SQL_ERROR;
	}

	std::vector<std::vector<std::string>> dRows;
	while ( true )
	{
		if ( !ReadMysqlPacket(iSocket,tPacket,sError) ) return QueryResult_e::CONNECTION_ERROR;
		if ( !tPacket.m_dBody.empty() && tPacket.m_dBody[0]==0xfe && tPacket.m_dBody.size()<9 )
			break;
		if ( !tPacket.m_dBody.empty() && tPacket.m_dBody[0]==0xff )
		{
			sError = MysqlErrorText ( tPacket.m_dBody ).c_str();
			return QueryResult_e::SQL_ERROR;
		}
		std::vector<std::string> dRow;
		dRow.reserve ( dColumns.size() );
		size_t iRowPos = 0;
		for ( size_t i=0; i<dColumns.size(); ++i )
		{
			std::string sValue;
			if ( !ReadLengthEncodedString(tPacket.m_dBody,iRowPos,sValue,bNull) )
			{
				sError = "invalid row from Manticore MySQL listener";
				return QueryResult_e::SQL_ERROR;
			}
			dRow.push_back ( std::move(sValue) );
		}
		dRows.push_back ( std::move(dRow) );
	}
	sBody = BuildMysqlJsonResult ( dColumns, dRows, 0 );
	return QueryResult_e::OK;
}

bool FetchCompletionColumn ( const std::string & sStatement, std::vector<std::string> & dValues, const SqlEndpoint_t & tEndpoint )
{
	std::string sError;
	int iSocket = ConnectSocket ( sError, tEndpoint );
	if ( iSocket<0 )
		return false;
	ScopeExit tCleanup { [&] { close ( iSocket ); } };

	std::string sRequest = "POST /sql?mode=raw HTTP/1.1\r\nHost: localhost\r\nContent-Type: text/plain\r\nConnection: close\r\nContent-Length: ";
	sRequest += std::to_string ( sStatement.size() );
	sRequest += "\r\n\r\n";
	sRequest += sStatement;
	if ( !SendAll ( iSocket, sRequest.data(), sRequest.size(), sError ) )
		return false;

	int iStatus = 0;
	std::string sBody;
	if ( !ReadHttpResponse ( iSocket, iStatus, sBody, sError ) || iStatus<200 || iStatus>=300 )
		return false;
	const auto tRoot = Json::parse ( sBody, nullptr, false );
	if ( !tRoot.is_array() || !tRoot.size() )
		return false;
	const auto & tResult = tRoot.front();
	const auto & tColumns = GetItem ( tResult, "columns" );
	const auto & tRows = GetItem ( tResult, "data" );
	if ( !tColumns.is_array() || !tColumns.size() || !tRows.is_array() )
		return false;
	const auto & tFirstColumn = tColumns.front();
	if ( !tFirstColumn.is_object() || tFirstColumn.empty() )
		return false;
	const char * szName = tFirstColumn.begin().key().c_str();
	for ( const auto & tRow : tRows )
	{
		const auto & tValue = GetItem ( tRow, szName );
		if ( tValue.is_string() )
			dValues.emplace_back ( tValue.get_ref<const std::string &>().c_str() );
	}
	return true;
}

std::string QuoteCompletionIdentifier ( const std::string & sIdentifier )
{
	std::string sQuoted = "`";
	for ( char c : sIdentifier )
	{
		sQuoted.push_back ( c );
		if ( c=='`' )
			sQuoted.push_back ( '`' );
	}
	sQuoted.push_back ( '`' );
	return sQuoted;
}
#endif

CompletionProvider_fn CreateCompletionProvider ( SqlEndpoint_t tEndpoint )
{
	auto pCachedWords = std::make_shared<std::vector<std::string>>();
	return [pCachedWords,tEndpoint=std::move(tEndpoint)] ( const std::string & sLine )
	{
		static constexpr const char * dKeywords[] =
		{
			"ALTER", "AND", "AS", "ASC", "BEGIN", "BETWEEN", "BY", "CALL", "COMMIT", "CREATE",
			"DELETE", "DESC", "DESCRIBE", "DISTINCT", "DROP", "FACET", "FALSE", "FROM", "GROUP", "HAVING",
			"IN", "INDEX", "INSERT", "INTO", "JOIN", "KILL", "LIKE", "LIMIT", "MATCH", "NOT", "NULL",
			"OFFSET", "OPTION", "OR", "ORDER", "REPLACE", "ROLLBACK", "SELECT", "SET", "SHOW", "TABLE",
			"TABLES", "TRANSACTION", "TRUE", "TRUNCATE", "UNION", "UPDATE", "VALUES", "WHERE",
			"BIGINT", "BOOL", "DOUBLE", "FLOAT", "FLOAT_VECTOR", "INTEGER", "JSON", "MULTI", "MULTI64", "STRING", "TEXT", "TIMESTAMP",
			"charset_table", "html_strip", "index_exact_words", "min_infix_len", "morphology", "rt_mem_limit", "stopwords", "stored_fields", "wordforms"
		};
		if ( !sLine.empty() )
		{
#if !_WIN32
			if ( HasSchemaChange(sLine) )
				pCachedWords->clear();
#endif
			return *pCachedWords;
		}
		if ( !pCachedWords->empty() )
			return *pCachedWords;

		std::vector<std::string> dWords ( std::begin(dKeywords), std::end(dKeywords) );
#if !_WIN32
		if ( tEndpoint.m_bMysql )
		{
			*pCachedWords = std::move(dWords);
			return *pCachedWords;
		}
		std::vector<std::string> dTables;
		if ( FetchCompletionColumn ( "SHOW TABLES", dTables, tEndpoint ) )
		{
			dWords.insert ( dWords.end(), dTables.begin(), dTables.end() );
			constexpr size_t MAX_TABLES_WITH_COLUMN_COMPLETION = 100;
			for ( size_t i=0; i<std::min ( dTables.size(), MAX_TABLES_WITH_COLUMN_COMPLETION ); ++i )
				FetchCompletionColumn ( "DESCRIBE " + QuoteCompletionIdentifier(dTables[i]), dWords, tEndpoint );
		}
#endif
		*pCachedWords = std::move(dWords);
		return *pCachedWords;
	};
}

#if !_WIN32
QueryResult_e ExecuteSqlBatch ( int & iSocket, const char * szQuery, bool bPrintStatements, bool bAligned, const SqlEndpoint_t & tEndpoint )
{
	auto dStatements = SplitSqlBatch ( szQuery );
	if ( dStatements.empty() )
		return QueryResult_e::OK;

	std::string sQueryError;
	auto ConnectionError = [&] { fprintf ( stderr, "manticore: %s\n", sQueryError.c_str() ); return QueryResult_e::CONNECTION_ERROR; };
	for ( const LocalStatement_t & tStatement : dStatements )
	{
		const std::string & sStatement = tStatement.m_sSql;
		if ( tStatement.m_bUnterminatedBlockComment )
		{
			fputs ( "ERROR: unterminated block comment\n", stderr );
			return QueryResult_e::SQL_ERROR;
		}
		if ( IsSocketClosed ( iSocket ) )
		{
			close ( iSocket );
			iSocket = ConnectSocket ( sQueryError, tEndpoint );
			if ( iSocket<0 )
				return ConnectionError();
		}

		if ( bPrintStatements )
		{
			fprintf ( stdout, "--------------\n%s\n--------------\n\n", sStatement.c_str() );
			fflush ( stdout );
		}

		int64_t iStartedUS = MicroTimer();
		std::string sBody;
		if ( tEndpoint.m_bMysql )
		{
			QueryResult_e eMysql = ExecuteMysqlStatement ( iSocket, sStatement, sBody, sQueryError );
			if ( eMysql==QueryResult_e::CONNECTION_ERROR ) return ConnectionError();
			if ( eMysql==QueryResult_e::SQL_ERROR )
			{
				fprintf ( stderr, "ERROR: %s\n", sQueryError.c_str() );
				return eMysql;
			}
		}
		else
		{
			std::string sRequest = "POST /sql?mode=raw HTTP/1.1\r\nHost: localhost\r\nContent-Type: text/plain\r\nConnection: keep-alive\r\nContent-Length: ";
			sRequest += std::to_string ( sStatement.size() );
			sRequest += "\r\n\r\n";
			sRequest += sStatement;
			if ( !SendAll ( iSocket, sRequest.data(), sRequest.size(), sQueryError ) )
				return ConnectionError();

			int iStatus = 0;
			if ( !ReadHttpResponse ( iSocket, iStatus, sBody, sQueryError ) )
				return ConnectionError();

			if ( iStatus<200 || iStatus>=300 )
			{
				ParseHttpError ( sBody, sQueryError );
				fprintf ( stderr, "ERROR %d: %s\n", iStatus, sQueryError.c_str() );
				return QueryResult_e::SQL_ERROR;
			}
		}

		if ( !PrintSqlResponse ( sBody, sQueryError, bAligned, MicroTimer()-iStartedUS, ReportsAffectedRows(sStatement), tStatement.m_bVertical ) )
		{
			fprintf ( stderr, "ERROR: %s\n", sQueryError.c_str() );
			return QueryResult_e::SQL_ERROR;
		}
	}

	return QueryResult_e::OK;
}
#endif
}

std::vector<std::string> SplitLocalSqlStatements ( const char * szSql )
{
	return localmode::SplitSqlStatements ( szSql );
}
