// Copyright (c) 2001-2026, Manticore Software LTD (https://manticoresearch.com)
#pragma once
#include "support.h"

struct Config_t
{
	std::string m_sFile, m_sLog, m_sPid;
	std::vector<std::string> m_dListeners;
};

constexpr int SPHINXAPI_PORT = 9312;
struct ListenerDesc_t
{
	std::string m_sUnix;
	uint32_t m_uIP = 0;
	int m_iPort = SPHINXAPI_PORT;
	int m_iPortsCount = 0;
	bool m_bSql = true;
};

bool ReadConfig ( const char * szFile, Config_t & tConfig, std::string & sError );
ListenerDesc_t ParseListener ( const std::string & sSpec, std::string & sError );
uint32_t SelectListenerAddress ( const uint32_t * pAddresses, int iCount );
