// Copyright (c) 2001-2026, Manticore Software LTD (https://manticoresearch.com)
#include "config.h"

#include <algorithm>
#include <charconv>
#include <cctype>
#include <fstream>
#if !_WIN32
#include <arpa/inet.h>
#include <netdb.h>
#endif

static std::string Trim ( const std::string & s )
{
	auto i = s.find_first_not_of(" \t\r\n");
	return i==std::string::npos ? "" : s.substr ( i, s.find_last_not_of(" \t\r\n")-i+1 );
}

static std::string Lower ( std::string s )
{
	std::transform ( s.begin(), s.end(), s.begin(), [] ( unsigned char c ) { return std::tolower(c); } );
	return s;
}

// Read only the searchd settings used to locate an instance.
bool ReadConfig ( const char * szFile, Config_t & tConfig, std::string & sError )
{
	tConfig = {};
	std::ifstream tFile;
	for ( const char * szPath : { SYSCONFDIR "/manticore.conf",
#if __APPLE__
		"/opt/homebrew/etc/manticoresearch/manticore.conf",
#endif
		"/usr/local/etc/manticoresearch/manticore.conf", "/etc/manticoresearch/manticore.conf", "./manticore.conf" } )
	{
		tConfig.m_sFile = szFile ? szFile : szPath;
		tFile.open(tConfig.m_sFile);
		if ( tFile || szFile )
			break;
	}
	if ( !tFile )
	{
		sError = szFile ? Format ( "cannot read config file '%s'", szFile ) : "no readable config file";
		return false;
	}

	bool bSection = false;
	bool bOpen = false;
	std::string sLine;
	while ( std::getline ( tFile, sLine ) )
	{
		auto iComment = sLine.find('#');
		while ( iComment!=std::string::npos && iComment && sLine[iComment-1]=='\\' )
		{
			sLine.erase ( iComment-1, 1 );
			iComment = sLine.find ( '#', iComment );
		}
		sLine = Trim ( sLine.substr ( 0, iComment ) );
		if ( sLine.empty() )
			continue;
		if ( !bSection )
		{
			auto iBrace = sLine.find('{');
			if ( Lower ( Trim ( sLine.substr ( 0, iBrace ) ) )!="searchd" )
				continue;
			bSection = true;
			sLine = iBrace==std::string::npos ? "" : sLine.substr(iBrace);
			if ( sLine.empty() )
				continue;
		}
		if ( !bOpen )
		{
			if ( sLine.front()!='{' )
				break;
			bOpen = true;
			sLine = Trim(sLine.substr(1));
			if ( sLine.empty() )
				continue;
		}
		bool bEnd = sLine.back()=='}';
		if ( bEnd )
			sLine = Trim(sLine.substr(0,sLine.size()-1));
		auto iEqual = sLine.find('=');
		if ( !sLine.empty() && iEqual==std::string::npos )
			break;
		if ( iEqual!=std::string::npos )
		{
			auto sKey = Lower ( Trim ( sLine.substr(0,iEqual) ) );
			auto sValue = Trim ( sLine.substr(iEqual+1) );
			if ( sKey=="listen" )
				tConfig.m_dListeners.push_back(sValue);
			else if ( sKey=="pid_file" )
				tConfig.m_sPid = sValue;
			else if ( sKey=="log" )
				tConfig.m_sLog = sValue;
		}
		if ( bEnd )
			return true;
	}
	sError = Format ( "missing or invalid 'searchd' section in '%s'", tConfig.m_sFile.c_str() );
	return false;
}

#if !_WIN32
static bool IsLocalhost ( uint32_t uAddress )
{
	return ( ntohl(uAddress)>>24 )==127;
}

uint32_t SelectListenerAddress ( const uint32_t * pAddresses, int iCount )
{
	if ( !pAddresses || iCount<=0 )
		return 0;
	uint32_t uAddress = pAddresses[0];
	if ( IsLocalhost(uAddress) )
		for ( int i=1; i<iCount; ++i )
			if ( !IsLocalhost(pAddresses[i]) )
				return pAddresses[i];
	return uAddress;
}

static uint32_t ResolveIPv4 ( const char * szHost, std::string & sError )
{
	addrinfo tHints {};
	tHints.ai_family = AF_INET;
	tHints.ai_socktype = SOCK_STREAM;
	addrinfo * pResult = nullptr;
	int iError = getaddrinfo ( szHost, nullptr, &tHints, &pResult );
	if ( iError || !pResult )
	{
		sError = Format ( "failed to resolve host '%s': %s", szHost, iError ? gai_strerror(iError) : "no IPv4 address" );
		if ( pResult ) freeaddrinfo ( pResult );
		return 0;
	}

	std::vector<uint32_t> dAddresses;
	for ( auto * p=pResult; p; p=p->ai_next )
		dAddresses.push_back ( reinterpret_cast<sockaddr_in *>(p->ai_addr)->sin_addr.s_addr );
	freeaddrinfo(pResult);
	return SelectListenerAddress ( dAddresses.data(), (int)dAddresses.size() );
}

static bool ParsePort ( const std::string & sPort, int & iPort )
{
	auto pEnd = sPort.data()+sPort.size();
	auto tParsed = std::from_chars ( sPort.data(), pEnd, iPort );
	return tParsed.ec==std::errc() && tParsed.ptr==pEnd && iPort>0 && iPort<=65535;
}

ListenerDesc_t ParseListener ( const std::string & sSpec, std::string & sError )
{
	ListenerDesc_t tResult;
	sError.clear();
	auto Fail = [&] ( const char * szError ) { sError = szError; return ListenerDesc_t{}; };
	if ( sSpec.empty() )
		return Fail("empty listener");

	bool bUnix = sSpec.compare(0,5,"unix:")==0;
	auto sAddress = bUnix ? sSpec.substr(5) : sSpec;
	auto iColon = sAddress.find(':');
	auto sFirst = sAddress.substr(0,iColon);
	auto sRest = iColon==std::string::npos ? "" : sAddress.substr(iColon+1);
	std::string sProto;
	if ( bUnix || sSpec.front()=='/' )
	{
		if ( sFirst.empty() )
			return Fail("empty Unix socket path");
		tResult.m_sUnix = sFirst;
		sProto = sRest;
	}
	else if ( !sFirst.empty() && sFirst.find_first_not_of("0123456789")==std::string::npos )
	{
		if ( !ParsePort ( sFirst, tResult.m_iPort ) )
			return Fail("invalid port");
		sProto = sRest;
	}
	else
	{
		if ( !sFirst.empty() )
		{
			tResult.m_uIP = ResolveIPv4 ( sFirst.c_str(), sError );
			if ( !sError.empty() )
				return {};
		}
		if ( iColon!=std::string::npos )
		{
			auto iProto = sRest.find(':');
			auto sPorts = sRest.substr(0,iProto);
			auto iDash = sPorts.find('-');
			if ( !ParsePort ( sPorts.substr(0,iDash), tResult.m_iPort ) )
				return Fail("invalid port");
			if ( iDash!=std::string::npos )
			{
				int iEnd;
				if ( !ParsePort ( sPorts.substr(iDash+1), iEnd ) || iEnd<=tResult.m_iPort )
					return Fail("invalid port range");
				tResult.m_iPortsCount = iEnd-tResult.m_iPort+1;
			}
			if ( iProto!=std::string::npos )
				sProto = sRest.substr(iProto+1);
		}
	}

	sProto = Lower(sProto);
	for ( std::string sSuffix : { "_readonly", "_vip" } )
		if ( sProto.size()>=sSuffix.size() && sProto.compare(sProto.size()-sSuffix.size(),sSuffix.size(),sSuffix)==0 )
			sProto.resize(sProto.size()-sSuffix.size());
	tResult.m_bSql = sProto.empty() || sProto=="http";
	if ( !tResult.m_bSql && sProto!="mysql" && sProto!="mysql41" && sProto!="https" && sProto!="replication" && sProto!="sphinx" )
		return Fail("unknown listener protocol");
	return tResult;
}
#endif
