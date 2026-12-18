// Copyright (c) 2017-2026, Manticore Software LTD (https://manticoresearch.com)
//
// Private interfaces for configless local searchd mode.

#pragma once

#include "support.h"

#include <memory>
#include <string>
#include <functional>
#include <vector>

namespace localmode
{
std::string TrimInput ( const std::string & sValue );
enum class SqlInputState_e { EMPTY, PENDING, COMPLETE, UNTERMINATED_QUOTE, UNTERMINATED_BLOCK_COMMENT };
SqlInputState_e InspectSqlInput ( const char * szSql );
bool ExtractCompleteSqlPrefix ( std::string & sInput, std::string & sComplete );
std::string NormalizeSqlForHistory ( const char * szSql );
bool PrintSqlResponse ( const std::string & sBody, std::string & sError, bool bInteractive, int64_t iElapsedUS=-1, bool bAffectedRows=false, bool bVertical=false );
using CompletionProvider_fn = std::function<std::vector<std::string> ( const std::string & )>;

enum class QueryResult_e { OK, SQL_ERROR, CONNECTION_ERROR };

struct SqlEndpoint_t
{
	std::string m_sUnix;
	uint32_t m_uIP = 0;
	int m_iPort = 0;
	bool m_bMysql = false;
	std::string m_sDescription;
};

#if !_WIN32
int ConnectSocket ( std::string & sError, const SqlEndpoint_t & tEndpoint, int64_t iDeadlineUS=0 );
QueryResult_e ProbeEndpoint ( const SqlEndpoint_t & tEndpoint, std::string & sError, int64_t iDeadlineUS=0 );
QueryResult_e ExecuteSqlBatch ( int & iSocket, const char * szQuery, bool bPrintStatements, bool bAligned, const SqlEndpoint_t & tEndpoint );
#endif

class LineEditor_i
{
public:
	virtual ~LineEditor_i() = default;
	virtual bool Read ( std::string & sLine, const char * szPrompt, bool & bInterrupted ) = 0;
	virtual bool AddHistory ( const std::string & sLine, std::string & sError ) = 0;
	virtual void RefreshCompletions ( const std::string & sLine, bool bSuccessful ) = 0;
};

std::unique_ptr<LineEditor_i> CreateLineEditor ( const std::string & sDataDir, std::string & sWarning, CompletionProvider_fn fnCompletionProvider={}, bool bPersistHistory=true );
CompletionProvider_fn CreateCompletionProvider ( SqlEndpoint_t tEndpoint );
}

/// Split a local -e SQL batch without treating delimiters in quoted values,
/// quoted identifiers, escapes, or comments as statement boundaries.
std::vector<std::string> SplitLocalSqlStatements ( const char * szSql );
