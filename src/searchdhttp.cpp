//
// Copyright (c) 2017-2026, Manticore Software LTD (https://manticoresearch.com)
// Copyright (c) 2001-2016, Andrew Aksyonoff
// Copyright (c) 2008-2016, Sphinx Technologies Inc
// All rights reserved
//
// This program is free software; you can redistribute it and/or modify
// it under the terms of the GNU General Public License. You should have
// received a copy of the GPL license along with this program; if you
// did not, you can find it at http://www.gnu.org/
//

#include "searchdhttp.h"
#include "sphinxql_debug.h"
#include "jsonqueryfilter.h"
#include "attribute.h"
#include "sphinxpq.h"

#include "http/http_parser.h"
#include "searchdaemon.h"
#include "searchdha.h"
#include "searchdreplication.h"
#include "accumulator.h"
#include "networking_daemon.h"
#include "client_session.h"
#include "tracer.h"
#include "searchdbuddy.h"
#include "compressed_http.h"
#include "daemon/chat.h"
#include "daemon/cli_table.h"
#include "daemon/logger.h"
#include "daemon/metrics.h"
#include "daemon/search_handler.h"
#include "daemon/autocomplete.h"
#include "daemon/autoschema.h"
#include "sphinxquery/xqparser.h"
#include "aggrexpr.h"
#include "auth/auth.h"
#include "auth/auth_perms.h"
#include "auth/auth_proto_http.h"
#include "auth/auth_proto_mysql.h"
#include "netfetch.h"
#include "indexer_rt_bulk.h"
#include "searchd_shard_bulk.h"
#include "daemon/es_compat.h"
#include "coro_stack.h"

static bool g_bLogBadHttpReq = env_exists ( "MANTICORE_LOG_HTTP_BAD_REQ" ); // log content of bad http requests, ruled by this env variable
static int g_iLogHttpData = env_long ( "MANTICORE_LOG_HTTP_DATA" ).value_or(0); // verbose logging of http data, ruled by this env variable

static bool LOG_LEVEL_HTTP = env_exists ( "MANTICORE_LOG_HTTP" ); // verbose logging http processing events, ruled by this env variable
#define LOG_COMPONENT_HTTP ""
#define HTTPINFO LOGMSG ( VERBOSE_DEBUG, HTTP, HTTP )

extern CSphString g_sStatusVersion;

static const Str_t g_sDataDisabled = FROMS("-");
Str_t Data2Log ( Str_t tMsg )
{
	if ( !g_iLogHttpData )
		return g_sDataDisabled;

	const Str_t sShown = HideKeyedData ( tMsg );
	return { sShown.first, Min ( sShown.second, g_iLogHttpData ) };
}
Str_t Data2Log ( ByteBlob_t tMsg ) { return Data2Log ( Str_t ( (const char *)tMsg.first, tMsg.second ) ); }

int HttpGetStatusCodes ( EHTTP_STATUS eStatus ) noexcept
{
	switch ( eStatus )
	{
	case EHTTP_STATUS::_100: return 100;
	case EHTTP_STATUS::_200: return 200;
	case EHTTP_STATUS::_206: return 206;
	case EHTTP_STATUS::_400: return 400;
	case EHTTP_STATUS::_403: return 403;
	case EHTTP_STATUS::_404: return 404;
	case EHTTP_STATUS::_405: return 405;
	case EHTTP_STATUS::_409: return 409;
	case EHTTP_STATUS::_413: return 413;
	case EHTTP_STATUS::_415: return 415;
	case EHTTP_STATUS::_500: return 500;
	case EHTTP_STATUS::_501: return 501;
	case EHTTP_STATUS::_503: return 503;
	case EHTTP_STATUS::_526: return 526;

	default: return 503;
	};
};

EHTTP_STATUS HttpGetStatusCodes ( int iStatus ) noexcept
{
	switch ( iStatus )
	{
	case 100: return EHTTP_STATUS::_100;
	case 200: return EHTTP_STATUS::_200;
	case 206: return EHTTP_STATUS::_206;
	case 400: return EHTTP_STATUS::_400;
	case 401: return EHTTP_STATUS::_401;
	case 403: return EHTTP_STATUS::_403;
	case 404: return EHTTP_STATUS::_404;
	case 405: return EHTTP_STATUS::_405;
	case 409: return EHTTP_STATUS::_409;
	case 413: return EHTTP_STATUS::_413;
	case 415: return EHTTP_STATUS::_415;
	case 500: return EHTTP_STATUS::_500;
	case 501: return EHTTP_STATUS::_501;
	case 503: return EHTTP_STATUS::_503;
	case 526: return EHTTP_STATUS::_526;

	default: return EHTTP_STATUS::_503;
	};
}

inline constexpr const char* HttpGetStatusName ( EHTTP_STATUS eStatus ) noexcept
{
	switch ( eStatus )
	{
	case EHTTP_STATUS::_100: return "100 Continue";
	case EHTTP_STATUS::_200: return "200 OK";
	case EHTTP_STATUS::_206: return "206 Partial Content";
	case EHTTP_STATUS::_400: return "400 Bad Request";
	case EHTTP_STATUS::_401: return "401 Unauthorized";
	case EHTTP_STATUS::_403: return "403 Forbidden";
	case EHTTP_STATUS::_404: return "404 Not Found";
	case EHTTP_STATUS::_405: return "405 Method Not Allowed";
	case EHTTP_STATUS::_409: return "409 Conflict";
	case EHTTP_STATUS::_413: return "413 Request Entity Too Large";
	case EHTTP_STATUS::_415: return "415 Unsupported Media Type";
	case EHTTP_STATUS::_500: return "500 Internal Server Error";
	case EHTTP_STATUS::_501: return "501 Not Implemented";
	case EHTTP_STATUS::_503: return "503 Service Unavailable";
	case EHTTP_STATUS::_526: return "526 Invalid SSL Certificate";

	default: return "503 Service Unavailable";
	};
}

void HttpBuildReply ( const HttpReplyTrait_t & tReply, CSphVector<BYTE> & dData )
{
	assert ( tReply.m_sBody.first && tReply.m_sBody.second );

	const char * sContentType = tReply.m_sContentType;
	if ( !sContentType )
		sContentType = ( tReply.m_bHtml ? "text/html" : "application/json" );

	CSphString sHttp;
	sHttp.SetSprintf ( "HTTP/1.1 %s\r\nServer: %s\r\nContent-Type: %s; charset=UTF-8\r\nContent-Length: %d\r\n\r\n", HttpGetStatusName ( tReply.m_eCode ), g_sStatusVersion.cstr(), sContentType, tReply.m_sBody.second );

	int iHeaderLen = sHttp.Length();
	int iBufLen = iHeaderLen;
	if ( !tReply.m_bHeadReply )
		iBufLen += tReply.m_sBody.second;
	dData.Resize ( iBufLen );
	memcpy ( dData.Begin(), sHttp.cstr(), iHeaderLen );
	if ( !tReply.m_bHeadReply )
		memcpy ( dData.Begin() + iHeaderLen, tReply.m_sBody.first, tReply.m_sBody.second );
}

void HttpBuildReplyHead ( CSphVector<BYTE> & dData, EHTTP_STATUS eCode, const char * sBody, int iBodyLen, bool bHeadReply )
{
	HttpReplyTrait_t tReply { eCode, Str_t ( sBody, iBodyLen ) };
	tReply.m_bHeadReply = bHeadReply;
	HttpBuildReply ( tReply, dData );
}

void HttpErrorReply ( CSphVector<BYTE> & dData, EHTTP_STATUS eCode, const char * szError )
{
	JsonObj_c tErr;
	tErr.AddStr ( "error", szError );
	CSphString sJsonError = tErr.AsString();
	
	HttpReplyTrait_t tReply { eCode, FromStr ( sJsonError ) };
	HttpBuildReply ( tReply, dData );
}

struct Endpoint_t
{
	const char* m_szName1;
	const char* m_szName2;
};

static Endpoint_t g_dEndpoints[(size_t)EHTTP_ENDPOINT::TOTAL] =
	{
		{ "index.html", nullptr },
		{ "sql", nullptr },
		{ "search", "json/search" },
		{ "index", "json/index" },
		{ "create", "json/create" },
		{ "insert", "json/insert" },
		{ "replace", "json/replace" },
		{ "update", "json/update" },
		{ "delete", "json/delete" },
		{ "bulk", "json/bulk" },
		{ "pq", "json/pq" },
		{ "cli", nullptr },
		{ "cli_json", nullptr },
		{ "_bulk", "_bulk/" },
		{ "token", nullptr },
		{ "metrics", nullptr },
		{ "autocomplete", nullptr }
};

EHTTP_ENDPOINT StrToHttpEndpoint ( const CSphString& sEndpoint ) noexcept
{
	if ( sEndpoint.Begins ( g_dEndpoints[(int)EHTTP_ENDPOINT::PQ].m_szName1 ) || sEndpoint.Begins ( g_dEndpoints[(int)EHTTP_ENDPOINT::PQ].m_szName2 ) )
		return EHTTP_ENDPOINT::PQ;

	for ( int i = 0; i < (int)EHTTP_ENDPOINT::TOTAL; ++i )
		if ( sEndpoint == g_dEndpoints[i].m_szName1 || ( g_dEndpoints[i].m_szName2 && sEndpoint == g_dEndpoints[i].m_szName2 ) )
			return EHTTP_ENDPOINT ( i );

	return EHTTP_ENDPOINT::TOTAL;
}

///////////////////////////////////////////////////////////////////////
/// Stream reader

bool CharStream_c::GetError() const
{
	return ( ( m_pIn && m_pIn->GetError() ) || !m_sError.IsEmpty() );
}

const CSphString & CharStream_c::GetErrorMessage() const
{
	if ( m_pIn && m_pIn->GetError() )
		return m_pIn->GetErrorMessage();
	else
		return m_sError;
}

EHTTP_STATUS CharStream_c::GetErrorCode() const
{
	// m_pIn (the shared, protocol-agnostic network buffer) has no status code of its
	// own; callers keep matching its message text for that case, same as before this
	// got added. m_eErrorCode is only for errors CharStream_c itself raises (m_sError).
	if ( m_pIn && m_pIn->GetError() )
		return EHTTP_STATUS::_400;
	return m_eErrorCode;
}

/// stub - returns feed string
class BlobStream_c final: public CharStream_c
{
	Str_t m_sData;

public:
	BlobStream_c ( const CSphString & sData )
		: BlobStream_c ( FromStr ( sData ) )
	{}

	explicit BlobStream_c ( Str_t sData )
		: CharStream_c ( nullptr )
		, m_sData { sData }
	{}

	Str_t Read() final
	{
		if ( m_bDone )
			return dEmptyStr;

		m_bDone = true;
		return m_sData;
	}

	Str_t ReadAll() final
	{
		auto sData = Read();

		Str_t sDescr = { sData.first, Min ( sData.second, 100 ) };
		myinfo::SetDescription ( sDescr, sDescr.second );
		return sData;
	}
};
/// stream with known content length and no special massage over socket
class RawSocketStream_c final : public CharStream_c
{
	int m_iContentLength;
	bool m_bTerminated = false;
	BYTE m_uOldTerminator = 0;
	CSphVector<BYTE> m_dUnpacked;
	bool m_bCompressed = false;

public:
	RawSocketStream_c ( AsyncNetInputBuffer_c * pIn, int iContentLength, bool bCompressed )
		: CharStream_c ( pIn )
		, m_iContentLength ( iContentLength )
		, m_bCompressed ( bCompressed )
	{
		assert ( pIn );
		m_bDone = !m_iContentLength;
	}

	~RawSocketStream_c() final
	{
		if ( m_bTerminated )
			m_pIn->Terminate ( 0, m_uOldTerminator );
		m_pIn->DiscardProcessed ( 0 );
	}

	Str_t Read() final
	{
		if ( m_bDone )
			return dEmptyStr;

		m_pIn->DiscardProcessed ( 0 );
		if ( !m_pIn->HasBytes() && m_pIn->ReadAny()<0 )
		{
			if ( !m_pIn->GetError() )
				m_sError.SetSprintf ( "failed to receive HTTP request (error='%s')", sphSockError() );
			m_bDone = true;
			return dEmptyStr;
		}

		auto iChunk = Min ( m_iContentLength, m_pIn->HasBytes() );
		m_iContentLength -= iChunk;
		m_bDone = !m_iContentLength;

		// Temporary write \0 at the end, since parser wants z-terminated buf
		if ( m_bDone )
		{
			m_uOldTerminator = m_pIn->Terminate ( iChunk, '\0' );
			m_bTerminated = true;
		}

		return Decompress ( m_pIn->PopTail ( iChunk ) );
	}

	Str_t ReadAll() final
	{
		if ( m_bDone )
			return dEmptyStr;

		// that is oneshot read - we sure, we're done
		m_bDone = true;

		if ( m_iContentLength && !m_pIn->ReadFrom ( m_iContentLength ) )
		{
			if ( !m_pIn->GetError() )
				m_sError.SetSprintf ( "failed to receive HTTP request (error='%s')", sphSockError() );
			return dEmptyStr;
		}

		m_uOldTerminator = m_pIn->Terminate ( m_iContentLength, '\0' );
		return Decompress ( m_pIn->PopTail ( m_iContentLength ) );
	}

	Str_t Decompress ( const ByteBlob_t & tIn )
	{
		if ( !m_bCompressed )
			return B2S ( tIn );

		m_dUnpacked.Resize ( 0 );
		if ( !GzipDecompress ( tIn, m_dUnpacked, g_iMaxPacketSize, m_sError, m_eErrorCode ) )
		{
			m_bDone = true;
			return dEmptyStr;
		}
		return { (const char*)m_dUnpacked.Begin(), m_dUnpacked.GetLength()-1 };
	}
};

/// chunked stream - i.e. total content length is unknown
class ChunkedSocketStream_c final: public CharStream_c
{
	CSphVector<BYTE>	m_dData;	// used only in ReadAll() call
	int m_iLastParsed;
	bool m_bBodyDone;
	CSphVector<Str_t> m_dBodies;
	http_parser_settings m_tParserSettings;
	http_parser* m_pParser;

private:
	// callbacks
	static int cbParserBody ( http_parser* pParser, const char* sAt, size_t iLen )
	{
		assert ( pParser->data );
		auto pThis = static_cast<ChunkedSocketStream_c*> ( pParser->data );
		return pThis->ParserBody ( { sAt, (int)iLen } );
	}

	static int cbMessageComplete ( http_parser* pParser )
	{
		assert ( pParser->data );
		auto pThis = static_cast<ChunkedSocketStream_c*> ( pParser->data );
		return pThis->MessageComplete();
	}

	inline int MessageComplete()
	{
		HTTPINFO << "ChunkedSocketStream_c::MessageComplete";

		m_bBodyDone = true;
		return 0;
	}

	inline int ParserBody ( Str_t sData )
	{
		HTTPINFO << "ParserBody chunked str with " << sData.second << " bytes '" << Data2Log ( sData ) << "'";;

		if ( !IsEmpty ( sData ) )
			m_dBodies.Add ( sData );
		return 0;
	}

	void ParseBody ( ByteBlob_t sData )
	{
		HTTPINFO << "ParseBody chunked blob with " << sData.second << " bytes '" << Data2Log ( sData ) << "'";;
		m_iLastParsed = (int)http_parser_execute ( m_pParser, &m_tParserSettings, (const char*)sData.first, sData.second );
		if ( m_iLastParsed != sData.second )
		{
			HTTPINFO << "ParseBody error: parsed " << m_iLastParsed << ", chunk " << sData.second;
			if ( !m_pIn->GetError() )
				m_sError = http_errno_description ( (http_errno)m_pParser->http_errno );
		}
	}

public:
	ChunkedSocketStream_c ( AsyncNetInputBuffer_c * pIn, http_parser * pParser, bool bBodyDone, CSphVector<Str_t> dBodies, int iLastParsed )
		: CharStream_c ( pIn )
		, m_iLastParsed ( iLastParsed )
		, m_bBodyDone ( bBodyDone )
		, m_pParser ( pParser )
	{
		assert ( pIn );
		m_dBodies = std::move ( dBodies );
		http_parser_settings_init ( &m_tParserSettings );
		m_tParserSettings.on_body = cbParserBody;
		m_tParserSettings.on_message_complete = cbMessageComplete;
		m_pParser->data = this;
	}

	void DiscardLast()
	{
		m_pIn->PopTail ( std::exchange ( m_iLastParsed, 0 ) );
		m_pIn->DiscardProcessed ( 0 );
	}

	~ChunkedSocketStream_c() final
	{
		DiscardLast();
	}

	bool BodyComplete() const final { return m_bBodyDone; }

	Str_t Read() final
	{
		if ( m_bDone )
			return dEmptyStr;

		while ( m_dBodies.IsEmpty() )
		{
			if ( m_bBodyDone )
			{
				m_bDone = true;
				return dEmptyStr;
			}

			DiscardLast();
			if ( !m_pIn->HasBytes() )
			{
				switch ( m_pIn->ReadAny() )
				{
				case -1:
				case 0:
					m_bDone = true;
					return dEmptyStr;
				default:
					break;
				}
			}
			ParseBody ( m_pIn->Tail() );
		}

		auto sResult = m_dBodies.First();
		m_dBodies.Remove ( 0 );

		if ( m_bBodyDone && m_dBodies.IsEmpty() )
		{
			m_bDone = true;
			const_cast<char&> ( sResult.first[sResult.second] ) = '\0';
		}
		return sResult;
	}

	Str_t ReadAll() final
	{
		auto sFirst = Read();

		if ( m_bDone )
			return sFirst;

		m_dData.Append ( sFirst );
		do
			m_dData.Append ( Read() );
		while ( !m_bDone );

		m_dData.Add ( '\0' );
		m_dData.Resize ( m_dData.GetLength() - 1 );
		return m_dData;
	}
};

///////////////////////////////////////////////////////////////////////

CSphString HttpEndpointToStr ( EHTTP_ENDPOINT eEndpoint )
{
	assert ( eEndpoint < EHTTP_ENDPOINT::TOTAL );
	return g_dEndpoints[(int)eEndpoint].m_szName1;
}

void HttpBuildReply ( CSphVector<BYTE> & dData, EHTTP_STATUS eCode, Str_t sReply, const char * sHeaderField )
{
	StringBuilder_c sHttp;
	sHttp.Sprintf ( "HTTP/1.1 %s\r\n", HttpGetStatusName ( eCode ) );
	sHttp.Sprintf ( "Content-Type: application/json; charset=UTF-8\r\n" );
	sHttp.Sprintf ( "Content-Length: %d\r\n", sReply.second );
	if ( sHeaderField && *sHeaderField )
		sHttp.Sprintf ( "%s\r\n", sHeaderField );

	sHttp.Sprintf ( "\r\n" );

	dData.Reserve ( sHttp.GetLength() + sReply.second );
	dData.Append ( (Str_t)sHttp );
	dData.Append ( sReply );
}
HttpRequestParser_c::HttpRequestParser_c()
{
	http_parser_settings_init ( &m_tParserSettings );

	m_tParserSettings.on_url = cbParserUrl;
	m_tParserSettings.on_header_field = cbParserHeaderField;
	m_tParserSettings.on_header_value = cbParserHeaderValue;
	m_tParserSettings.on_headers_complete = cbParseHeaderCompleted;
	m_tParserSettings.on_body = cbParserBody;

	m_tParserSettings.on_message_begin = cbMessageBegin;
	m_tParserSettings.on_message_complete = cbMessageComplete;
	m_tParserSettings.on_status = cbMessageStatus;

	Reinit();
}

void HttpRequestParser_c::Reinit()
{
	HTTPINFO << "HttpRequestParser_c::Reinit()";

	http_parser_init ( &m_tParser, HTTP_REQUEST );
	m_sEndpoint = "";
	m_sCurField.Clear();
	m_sCurValue.Clear();
	m_hOptions.Reset();
	m_eType = HTTP_GET;
	m_sUrl.Clear();
	m_bHeaderDone = false;
	m_bBodyDone = false;
	m_dParsedBodies.Reset();
	m_iParsedBodyLength = 0;
	m_iLastParsed = 0;
	m_szError = nullptr;
	m_tParser.data = this;
}

bool HttpRequestParser_c::ParseHeader ( ByteBlob_t sData )
{
	HTTPINFO << "ParseChunk with " << sData.second << " bytes '" << Data2Log ( sData ) << "'";

	m_iLastParsed = (int) http_parser_execute ( &m_tParser, &m_tParserSettings, (const char *)sData.first, sData.second );
	if ( m_iLastParsed != sData.second )
	{
		if ( g_bLogBadHttpReq )
		{
			sphWarning ( "ParseChunk error: parsed %d, chunk %d, conn %d, %.*s", m_iLastParsed, sData.second, session::GetConnID(), sData.second, sData.first );
		} else
		{
			HTTPINFO << "ParseChunk error: parsed " << m_iLastParsed << ", chunk " << sData.second;
		}
		m_szError = http_errno_description ( (http_errno)m_tParser.http_errno );
		return true;
	}

	return m_bHeaderDone;
}


int HttpRequestParser_c::ParsedBodyLength() const
{
	return m_iParsedBodyLength;
}

bool HttpRequestParser_c::Expect100() const
{
	return m_hOptions.Exists ( "expect" ) && m_hOptions["expect"] == "100-continue";
}

bool HttpRequestParser_c::KeepAlive() const
{
	return m_bKeepAlive;
}

const char* HttpRequestParser_c::Error() const
{
	return m_szError;
}

bool HttpRequestParser_c::IsBuddyQuery () const
{
	return ::IsBuddyQuery ( m_hOptions );
}

inline int Char2Hex ( BYTE uChar )
{
	switch (uChar)
	{
	case '0': return 0;
	case '1': return 1;
	case '2': return 2;
	case '3': return 3;
	case '4': return 4;
	case '5': return 5;
	case '6': return 6;
	case '7': return 7;
	case '8': return 8;
	case '9': return 9;
	case 'a': case 'A': return 10;
	case 'b': case 'B': return 11;
	case 'c': case 'C': return 12;
	case 'd': case 'D': return 13;
	case 'e': case 'E': return 14;
	case 'f': case 'F': return 15;
	default: break;
	}
	return -1;
}

inline int Chars2Hex ( const char* pSrc )
{
	int iRes = Char2Hex ( *( pSrc + 1 ) );
	return iRes < 0 ? iRes : iRes + Char2Hex ( *pSrc ) * 16;
}

void UriPercentReplace ( Str_t & sEntity, Replace_e ePlus )
{
	if ( IsEmpty ( sEntity ) )
		return;

	const char* pSrc = sEntity.first;
	auto* pDst = const_cast<char*> ( pSrc );
	char cPlus = ( ePlus==Replace_e::NoPlus ? ' ' : '+' );
	auto* pEnd = pSrc + sEntity.second;
	while ( pSrc < pEnd )
	{
		if ( *pSrc=='%' && *(pSrc+1) && *(pSrc+2) )
		{
			auto iCode = Chars2Hex ( pSrc + 1 );
			if ( iCode<0 )
			{
				*pDst++ = *pSrc++;
				continue;
			}
			pSrc += 3;
			*pDst++ = (char) iCode;
		} else
		{
			*pDst++ = ( *pSrc=='+' ? cPlus : *pSrc );
			pSrc++;
		}
	}
	sEntity.second = int ( pDst - sEntity.first );
}

void StoreRawQuery ( OptionsHash_t& hOptions, CSphString sRawBody )
{
	if ( sRawBody.IsEmpty() )
		return;
	hOptions.Add ( std::move ( sRawBody ), "raw_query" );
}

void DecodeAndStoreRawQuery ( OptionsHash_t& hOptions, const Str_t& sWholeData )
{
	if ( IsEmpty ( sWholeData ) )
		return;

	// store raw query
	CSphString sRawBody ( sWholeData );				   // copy raw data, important!
	Str_t sRaw { sRawBody.cstr(), sWholeData.second }; // FromStr implies strlen(), but we don't need it
	UriPercentReplace ( sRaw, Replace_e::NoPlus );				   // avoid +-decoding
	*const_cast<char*> ( sRaw.first + sRaw.second ) = '\0';

	StoreRawQuery ( hOptions, std::move ( sRawBody ));
}

void HttpRequestParser_c::ParseList ( Str_t sData, OptionsHash_t & hOptions )
{
	HTTPINFO << "ParseList with " << sData.second << " bytes '" << Data2Log ( sData ) << "'";

	CSphString sBuf ( sData );
	const char * sCur = sBuf.cstr();
	const char * sLast = sCur;
	const char * sEnd = sCur + sData.second;

	Str_t sName = dEmptyStr;
	bool bName = false; // a parameter without '=', as in ?shared, is a name with an empty value
	for ( ; sCur<sEnd; ++sCur )
	{
		switch (*sCur)
		{
		case '=':
			{
				sName = { sLast, int ( sCur - sLast ) };
				UriPercentReplace ( sName, Replace_e::NoPlus );
				sLast = sCur + 1;
				bName = true;
				break;
			}
		case '&':
			{
				Str_t sVal { sLast, int ( sCur - sLast ) };
				UriPercentReplace ( sVal, Replace_e::NoPlus );
				if ( !bName )
					std::swap ( sName, sVal );
				ToLower ( sName );
				hOptions.Add ( sVal, sName );
				sLast = sCur + 1;
				sName = dEmptyStr;
				bName = false;
				break;
			}
		default:
			break;
		}
	}

	Str_t sVal { sLast, int ( sCur - sLast ) };
	UriPercentReplace ( sVal, Replace_e::NoPlus );
	if ( !bName )
		std::swap ( sName, sVal );
	if ( IsEmpty ( sName ) )
		return;

	ToLower ( sName );
	hOptions.Add ( sVal, sName );
}

inline int HttpRequestParser_c::ParserUrl ( Str_t sData )
{
	HTTPINFO << "ParseUrl with " << sData.second << " bytes '" << HideKeyedData ( sData ) << "'";

	m_sUrl << sData;
	return 0;
}

inline void HttpRequestParser_c::FinishParserUrl ()
{
	if ( m_sUrl.IsEmpty() )
	{
		m_szError = "invalid HTTP request target";
		return;
	}

	auto _ = AtScopeExit ( [this] { m_sUrl.Clear(); } );
	auto sData = (Str_t) m_sUrl;
	http_parser_url tUri;
	if ( http_parser_parse_url ( sData.first, sData.second, 0, &tUri ) )
	{
		m_szError = "invalid HTTP request target";
		return;
	}

	DWORD uPath = ( 1UL<<UF_PATH );
	DWORD uQuery = ( 1UL<<UF_QUERY );

	if ( ( tUri.field_set & uPath )!=0 )
	{
		const char * sPath = sData.first + tUri.field_data[UF_PATH].off;
		int iPathLen = tUri.field_data[UF_PATH].len;
		if ( *sPath=='/' )
		{
			++sPath;
			--iPathLen;
		}

		// URL should be split fully to point to proper endpoint 
		m_sEndpoint.SetBinary ( sPath, iPathLen );
	} else
	{
		// An absolute URI may omit the path; treat it as the root path.
		m_sEndpoint = "";
	}
	// Transfer endpoint for further parse, including the root endpoint.
	m_hOptions.Add ( m_sEndpoint, "endpoint" );

	if ( ( tUri.field_set & uQuery )!=0 )
	{
		Str_t sRawGetQuery { sData.first + tUri.field_data[UF_QUERY].off, tUri.field_data[UF_QUERY].len };
		if ( m_eType==HTTP_GET )
			DecodeAndStoreRawQuery ( m_hOptions, sRawGetQuery );
		ParseList ( sRawGetQuery, m_hOptions );
	}

	CSphString sFullURL;
	if ( ( tUri.field_set & uPath )!=0 && ( tUri.field_set & uQuery )!=0 )
	{
		const char * sStart = sData.first + tUri.field_data[UF_PATH].off;
		const char * sEnd = sData.first + tUri.field_data[UF_QUERY].off + tUri.field_data[UF_QUERY].len;
		sFullURL.SetBinary ( sStart, sEnd-sStart );
		m_hOptions.Add ( sFullURL, "full_url" );
	} else if ( ( tUri.field_set & uPath )!=0 )
	{
		const char * sPath = sData.first + tUri.field_data[UF_PATH].off;
		int iPathLen = tUri.field_data[UF_PATH].len;

		// URL should be split fully to point to proper endpoint 
		sFullURL.SetBinary ( sPath, iPathLen );
		m_hOptions.Add ( sFullURL, "full_url" );
	} else
	{
		if ( ( tUri.field_set & uQuery )!=0 )
		{
			StringBuilder_c sFoo;
			sFoo << "/?" << Str_t {sData.first + tUri.field_data[UF_QUERY].off,tUri.field_data[UF_QUERY].len};
			sFoo.MoveTo(sFullURL);
		}
		else
			sFullURL = "/";
		m_hOptions.Add ( sFullURL, "full_url" );
	}
}

inline int HttpRequestParser_c::ParserHeaderField ( Str_t sData )
{
	FinishParserKeyVal();
	m_sCurField << sData;
	return 0;
}

inline int HttpRequestParser_c::ParserHeaderValue ( Str_t sData )
{
	m_sCurValue << sData;
	return 0;
}

inline void HttpRequestParser_c::FinishParserKeyVal()
{
	if ( m_sCurValue.IsEmpty() )
		return;

	CSphString sField = (CSphString)m_sCurField;
	sField.ToLower();
	m_hOptions.Add ( (CSphString)m_sCurValue, sField );
	m_sCurField.Clear();
	m_sCurValue.Clear();
}

inline int HttpRequestParser_c::ParserBody ( Str_t sData )
{
	HTTPINFO << "ParserBody parser with " << sData.second << " bytes '" << Data2Log ( sData ) << "'";

	if ( !m_dParsedBodies.IsEmpty() )
	{
		auto& sLast = m_dParsedBodies.Last();
		if ( sLast.first + sLast.second == sData.first )
			sLast.second += sData.second;
		else
			m_dParsedBodies.Add ( sData );
	} else
		m_dParsedBodies.Add ( sData );
	m_iParsedBodyLength += sData.second;
	return 0;
}

inline int HttpRequestParser_c::MessageComplete ()
{
	HTTPINFO << "MessageComplete";

	m_bBodyDone = true;
	m_bKeepAlive = (http_should_keep_alive (&m_tParser)!=0) ;
	return 0;
}

inline int HttpRequestParser_c::ParseHeaderCompleted ()
{
	HTTPINFO << "ParseHeaderCompleted. Upgrade=" << (unsigned int)m_tParser.upgrade << ", length=" << (int64_t) m_tParser.content_length;

	// we're not support connection upgrade - so just reset upgrade flag, if detected.
	// rfc7540 section-3.2 (for http/2) says, we just should continue as if no 'upgrade' header was found
	m_tParser.upgrade = 0;

	// connection wide http options
	m_bKeepAlive = (http_should_keep_alive (&m_tParser)!=0) ;
	m_eType = (http_method)m_tParser.method;

	FinishParserKeyVal();
	FinishParserUrl();
	m_bHeaderDone = true;
	return 0;
}

int HttpRequestParser_c::cbParserUrl ( http_parser* pParser, const char* sAt, size_t iLen )
{
	assert ( pParser->data );
	auto pThis = static_cast<HttpRequestParser_c*> ( pParser->data );
	return pThis->ParserUrl ( { sAt, (int)iLen } );
}

int HttpRequestParser_c::cbParserHeaderField ( http_parser* pParser, const char* sAt, size_t iLen )
{
	assert ( pParser->data );
	auto pThis = static_cast<HttpRequestParser_c*> ( pParser->data );
	return pThis->ParserHeaderField ( { sAt, (int)iLen } );
}

int HttpRequestParser_c::cbParserHeaderValue ( http_parser* pParser, const char* sAt, size_t iLen )
{
	assert ( pParser->data );
	auto pThis = static_cast<HttpRequestParser_c*> ( pParser->data );
	return pThis->ParserHeaderValue ( { sAt, (int)iLen } );
}

int HttpRequestParser_c::cbParseHeaderCompleted ( http_parser* pParser )
{
	assert ( pParser->data );
	auto pThis = static_cast<HttpRequestParser_c*> ( pParser->data );
	return pThis->ParseHeaderCompleted ();
}

int HttpRequestParser_c::cbMessageBegin ( http_parser* pParser )
{
	HTTPINFO << "cbMessageBegin";
	return 0;
}

int HttpRequestParser_c::cbMessageComplete ( http_parser* pParser )
{
	assert ( pParser->data );
	auto pThis = static_cast<HttpRequestParser_c*> ( pParser->data );
	return pThis->MessageComplete();
}

int HttpRequestParser_c::cbMessageStatus ( http_parser* pParser, const char* sAt, size_t iLen )
{
	HTTPINFO << "cbMessageStatus with '" << Str_t { sAt, (int)iLen } << "'";
	return 0;
}

int HttpRequestParser_c::cbParserBody ( http_parser* pParser, const char* sAt, size_t iLen )
{
	assert ( pParser->data );
	auto pThis = static_cast<HttpRequestParser_c*> ( pParser->data );
	return pThis->ParserBody ( { sAt, (int)iLen } );
}

static const char * g_sIndexPage =
R"index(<!DOCTYPE html>
<html>
<head>
<title>Manticore</title>
</head>
<body>
<h1>Manticore daemon</h1>
<p>%s</p>
</body>
</html>)index";


static void HttpHandlerIndexPage ( CSphVector<BYTE> & dData )
{
	StringBuilder_c sIndexPage;
	sIndexPage.Appendf ( g_sIndexPage, g_sStatusVersion.cstr() );

	HttpReplyTrait_t tReply { EHTTP_STATUS::_200, (Str_t)sIndexPage };
	tReply.m_bHtml = true;
	HttpBuildReply ( tReply, dData );
}

//////////////////////////////////////////////////////////////////////////
class JsonRequestBuilder_c : public RequestBuilder_i
{
public:
	JsonRequestBuilder_c ( const char* szQuery, CSphString sEndpoint, const CSphString & sRawQuery, const CSphString & sFullUrl, DWORD uApiFlags )
		: m_sEndpoint ( std::move ( sEndpoint ) )
		, m_tQuery ( szQuery )
		, m_sRawQuery ( sRawQuery )
		, m_sFullUrl ( sFullUrl )
		, m_uApiFlags ( uApiFlags )
	{
		// fixme: we can implement replacing indexes in a string (without parsing) if it becomes a performance issue
	}

	void BuildRequest ( const AgentConn_t & tAgent, ISphOutputBuffer & tOut ) const final
	{
		// replace "table" value in the json query
		m_tQuery.DelItem ( "table" );
		m_tQuery.AddStr ( "table", tAgent.m_tDesc.m_sIndexes.cstr() );

		CSphString sRequest = m_tQuery.AsString();

		auto tWr = APIHeader ( tOut, SEARCHD_COMMAND_JSON, VER_COMMAND_JSON ); // API header
		tOut.SendString ( m_sEndpoint.cstr() );
		tOut.SendString ( sRequest.cstr() );
		tOut.SendString ( m_sRawQuery.cstr() );
		tOut.SendString ( m_sFullUrl.cstr() );
		tOut.SendDword ( m_uApiFlags );
	}

private:
	CSphString			m_sEndpoint;
	mutable JsonObj_c	m_tQuery;
	const CSphString & m_sRawQuery;
	const CSphString & m_sFullUrl;
	DWORD				m_uApiFlags = 0;
};


class JsonReplyParser_c : public ReplyParser_i
{
public:
	JsonReplyParser_c ( int & iAffected, int & iWarnings, SearchFailuresLog_c & tFails )
		: m_iAffected ( iAffected )
		, m_iWarnings ( iWarnings )
		, m_tFails  ( tFails )
	{}

	bool ParseReply ( MemInputBuffer_c & tReq, AgentConn_t & tAgent ) const final
	{
		CSphString sEndpoint = tReq.GetString();
		EHTTP_ENDPOINT eEndpoint = StrToHttpEndpoint ( sEndpoint );
		if ( eEndpoint!=EHTTP_ENDPOINT::JSON_UPDATE && eEndpoint!=EHTTP_ENDPOINT::JSON_DELETE )
			return false;

		DWORD uLength = tReq.GetDword();
		CSphFixedVector<BYTE> dResult ( uLength+1 );
		tReq.GetBytes ( dResult.Begin(), (int)uLength );
		dResult[uLength] = '\0';

		CSphString sError;
		int iAffected = 0;
		int iWarnings = 0;
		bool bOk = sphGetResultStats ( (const char *)dResult.Begin(), iAffected, iWarnings, eEndpoint==EHTTP_ENDPOINT::JSON_UPDATE, sError );
		m_iAffected += iAffected;
		m_iWarnings += iWarnings;
		if ( !sError.IsEmpty() )
			m_tFails.Submit ( tAgent.m_tDesc.m_sIndexes, nullptr, sError.cstr() );

		return bOk;
	}

protected:
	int &	m_iAffected;
	int &	m_iWarnings;
	SearchFailuresLog_c & m_tFails;
};

std::unique_ptr<QueryParser_i> CreateQueryParser ( bool bJson ) noexcept
{
	return bJson ? sphCreateJsonQueryParser() : sphCreatePlainQueryParser();
}

std::unique_ptr<RequestBuilder_i> CreateRequestBuilder ( Str_t sQuery, const SqlStmt_t & tStmt, bool bShardPhysicalUpdate )
{
	DWORD uApiFlags = ( tStmt.m_bShardPhysicalUpdate || bShardPhysicalUpdate ) ? API_FLAG_SHARD_PHYSICAL_UPDATE : 0;
	if ( tStmt.m_bJson )
	{
		assert ( !tStmt.m_sEndpoint.IsEmpty() );
		return std::make_unique<JsonRequestBuilder_c> ( sQuery.first, tStmt.m_sEndpoint, tStmt.m_sRawQuery, tStmt.m_sFullUrl, uApiFlags );
	} else
	{
		return std::make_unique<SphinxqlRequestBuilder_c> ( sQuery, tStmt, uApiFlags );
	}
}

std::unique_ptr<ReplyParser_i> CreateReplyParser ( bool bJson, int & iUpdated, int & iWarnings, SearchFailuresLog_c & tFails, CSphString * pWarning )
{
	if ( bJson )
		return std::make_unique<JsonReplyParser_c> ( iUpdated, iWarnings, tFails );
	else
		return std::make_unique<SphinxqlReplyParser_c> ( &iUpdated, &iWarnings, pWarning );
}

//////////////////////////////////////////////////////////////////////////
class HttpErrorReporter_c final : public StmtErrorReporter_i
{
public:
	void			Ok ( int iAffectedRows, const CSphString & /*sWarning*/, int64_t /*iLastInsertId*/ ) final { m_iAffected = iAffectedRows; }
	void			Ok ( int iAffectedRows, int /*nWarnings*/ ) final { m_iAffected = iAffectedRows; }
	void			ErrorEx ( EMYSQL_ERR eErr, const char * sError ) final;
	RowBuffer_i * 	GetBuffer() final { return nullptr; }

	bool			IsError() const { return m_bError; }
	const char *	GetError() const { return m_sError.cstr(); }
	EMYSQL_ERR		GetErrorCode() const { return m_eError; }
	int				GetAffectedRows() const { return m_iAffected; }

private:
	bool			m_bError {false};
	CSphString		m_sError;
	EMYSQL_ERR		m_eError { EMYSQL_ERR::UNKNOWN_COM_ERROR };
	int				m_iAffected {0};
};


void HttpErrorReporter_c::ErrorEx ( EMYSQL_ERR iErr, const char * sError )
{
	m_bError = true;
	m_sError = sError;
	m_eError = iErr;
}


static EHTTP_STATUS GetHttpStatusForSqlError ( EMYSQL_ERR eErr )
{
	if ( eErr==EMYSQL_ERR::ACCESS_DENIED_ERROR )
		return EHTTP_STATUS::_403;

	return EHTTP_STATUS::_500;
}

StmtErrorReporter_i * CreateHttpErrorReporter()
{
	return new HttpErrorReporter_c();
}

//////////////////////////////////////////////////////////////////////////
// all the handlers for http queries

void ReplyBuf ( const HttpReplyTrait_t & tReply, CSphVector<BYTE> & dData )
{
	if ( tReply.m_bSendHeaders )
	{
		HttpBuildReply ( tReply, dData );
	}
	else
	{
		dData.Resize ( 0 );
		dData.Append ( tReply.m_sBody );
	}
}

void HttpHandler_c::SetErrorFormat ( bool bNeedHttpResponse )
{
	m_bNeedHttpResponse = bNeedHttpResponse;
}

CSphVector<BYTE> & HttpHandler_c::GetResult()
{
	return m_dData;
}

const CSphString & HttpHandler_c::GetError () const
{
	return m_sError;
}

EHTTP_STATUS HttpHandler_c::GetStatusCode() const
{
	return m_eHttpCode;
}

void HttpHandler_c::ReportError ( const char * szError, EHTTP_STATUS eStatus )
{
	m_sError = szError;
	ReportError ( eStatus );
}

void HttpHandler_c::ReportError ( EHTTP_STATUS eStatus )
{
	m_eHttpCode = eStatus;
	if ( m_bNeedHttpResponse )
		sphHttpErrorReply ( m_dData, eStatus, m_sError.cstr() );
	else
	{
		m_dData.Resize ( m_sError.Length() );
		memcpy ( m_dData.Begin(), m_sError.cstr(), m_dData.GetLength() );
	}
}

void HttpHandler_c::FormatError ( EHTTP_STATUS eStatus, const char * sError, ... )
{
	va_list ap;
	va_start ( ap, sError );
	m_sError.SetSprintfVa ( sError, ap );
	va_end ( ap );

	m_eHttpCode = eStatus;
	if ( m_bNeedHttpResponse )
		sphHttpErrorReply ( m_dData, eStatus, m_sError.cstr() );
	else
	{
		int iLen = m_sError.Length();
		m_dData.Resize ( iLen+1 );
		memcpy ( m_dData.Begin(), m_sError.cstr(), iLen );
		m_dData[iLen] = '\0';
	}
}

void HttpHandler_c::ReportError ( const char * sError, HttpErrorType_e eType, EHTTP_STATUS eStatus, const char * sIndex )
{
	if ( sError )
		m_sError = sError;
	m_eHttpCode = eStatus;

	const char * sErrorType = GetErrorTypeName ( eType );
	int iStatus = HttpGetStatusCodes ( eStatus );
	CSphString sReply = ( sErrorType ? JsonEncodeResultError ( m_sError, sErrorType, iStatus, sIndex ) : JsonEncodeResultError ( m_sError, iStatus ) );
	BuildReply ( sReply, eStatus );
}

void HttpHandler_c::BuildReply ( const CSphString & sResult, EHTTP_STATUS eStatus )
{
	m_eHttpCode = eStatus;
	HttpReplyTrait_t tReply { eStatus, FromStr ( sResult ) };
	tReply.m_bSendHeaders = m_bNeedHttpResponse;
	ReplyBuf ( tReply, m_dData );
}

void HttpHandler_c::BuildReply ( const char* szResult, EHTTP_STATUS eStatus )
{
	m_eHttpCode = eStatus;
	HttpReplyTrait_t tReply { eStatus, FromSz( szResult ) };
	tReply.m_bSendHeaders = m_bNeedHttpResponse;
	ReplyBuf ( tReply, m_dData );
}

void HttpHandler_c::BuildReply ( const StringBuilder_c & sResult, EHTTP_STATUS eStatus )
{
	m_eHttpCode = eStatus;
	HttpReplyTrait_t tReply { eStatus, (Str_t)sResult };
	tReply.m_bSendHeaders = m_bNeedHttpResponse;
	ReplyBuf ( tReply, m_dData );
}

void HttpHandler_c::BuildReply ( Str_t sResult, EHTTP_STATUS eStatus )
{
	m_eHttpCode = eStatus;
	HttpReplyTrait_t tReply { eStatus, sResult };
	tReply.m_bSendHeaders = m_bNeedHttpResponse;
	ReplyBuf ( tReply, m_dData );
}

// check whether given served index is exist and has requested type
bool HttpHandler_c::CheckValid ( const ServedIndex_c* pServed, const CSphString& sIndex, IndexType_e eType )
{
	if ( !pServed )
	{
		FormatError ( EHTTP_STATUS::_500, "no such table '%s'", sIndex.cstr () );
		return false;
	}
	if ( pServed->m_eType!=eType )
	{
		FormatError ( EHTTP_STATUS::_500, "table '%s' is not %s", sIndex.cstr(), GetIndexTypeName ( eType ) );
		return false;
	}
	return true;
}



struct HttpOptionTrait_t
{
	const OptionsHash_t & m_tOptions;
	explicit HttpOptionTrait_t ( const OptionsHash_t & tOptions ) 
		: m_tOptions ( tOptions )
	{}
};

class HttpSearchHandler_c : public HttpHandler_c, public HttpOptionTrait_t
{
public:
	bool Process () override
	{
		TRACE_CONN ( "conn", "HttpSearchHandler_c::Process" );
		CSphString sWarning;
		std::unique_ptr<QueryParser_i> pQueryParser = PreParseQuery();
		if ( !pQueryParser )
			return m_eHttpCode==EHTTP_STATUS::_200; // there is no query to run: it is either refused or already answered

		if ( IsBuddyQuery ( m_tOptions ) )
			m_tParsed.m_tQuery.m_uDebugFlags |= QUERY_DEBUG_NO_LOG;

		CSphString sError;
		auto tHandler = CreateMsearchHandler ( std::move ( pQueryParser ), m_eQueryType, m_tParsed, sError );
		if ( !sError.IsEmpty() )
		{
			ReportError ( sError.cstr(), EHTTP_STATUS::_500 );
			return false;
		}
		SetStmt ( tHandler );

		if ( !CheckReadPerms() )
			return false;

		QueryProfile_c tProfile;
		tProfile.m_eNeedPlan = (PLAN_FLAVOUR)m_tParsed.m_iPlan;
		tProfile.m_bNeedProfile = m_tParsed.m_bProfile;
		bool bNeedProfile = m_tParsed.m_bProfile || ( m_tParsed.m_iPlan != 0 );
		if ( bNeedProfile )
			tHandler.SetProfile ( &tProfile );

		// search
		tHandler.RunQueries();

		if ( bNeedProfile )
			tProfile.Stop();

		AggrResult_t & tRes = tHandler.m_dAggrResults.First();
		if ( !tRes.m_sError.IsEmpty() )
		{
			ReportError ( tRes.m_sError.cstr(), EHTTP_STATUS::_500 );
			return false;
		}

		// fixme: handle more than one warning at once?
		if ( tRes.m_sWarning.IsEmpty() && !m_tParsed.m_sWarning.IsEmpty() )
			tRes.m_sWarning = m_tParsed.m_sWarning;

		ARRAY_FOREACH ( i, tHandler.m_dQueries )
		{
			const auto & tMeta = tHandler.m_dAggrResults[i];
			auto uMatches = tMeta.m_dResults.IsEmpty() ? 0 : tMeta.m_dResults.First().m_dMatches.GetLength();

			if ( !session::GetBuddy() )
				gStats().AddDeltaDetailed ( SearchdStats_t::eSearch, uMatches, tMeta.GetQueryTimeUs() );
		}

		CSphString sResult = EncodeResult ( tHandler.m_dAggrResults, bNeedProfile ? &tProfile : nullptr );
		BuildReply ( sResult, EHTTP_STATUS::_200 );

		return true;
	}

	explicit HttpSearchHandler_c ( const OptionsHash_t & tOptions )
		: HttpOptionTrait_t ( tOptions )
	{}

protected:
	QueryType_e				m_eQueryType {QUERY_SQL};
	ParsedJsonQuery_t		m_tParsed;

	virtual std::unique_ptr<QueryParser_i> PreParseQuery() = 0;
	CSphString		EncodeResult ( const VecTraits_T<AggrResult_t> & dRes, QueryProfile_c * pProfile )
	{
		return sphEncodeResultJson ( dRes, m_tParsed.m_tQuery, pProfile, ResultSetFormat_e::MntSearch );
	}
	virtual void			SetStmt ( SearchHandler_c & tHandler ) {};
	virtual bool CheckReadPerms()
	{
		if ( !HttpCheckPerms ( session::GetUser(), AuthAction_e::READ, m_tParsed.m_tQuery.m_sIndexes, m_eHttpCode, m_sError, m_dData ) )
			return false;

		// explicit JOIN's right-hand table is not part of m_sIndexes
		const CSphString & sJoinIdx = m_tParsed.m_tQuery.m_sJoinIdx;
		if ( sJoinIdx.IsEmpty() )
			return true;

		return HttpCheckPerms ( session::GetUser(), AuthAction_e::READ, sJoinIdx, m_eHttpCode, m_sError, m_dData );
	}
};

static void AddAggs ( const VecTraits_T<SqlStmt_t> & dStmt, JsonQuery_c & tQuery )
{
	assert ( dStmt.GetLength()>1 && dStmt[0].m_tQuery.m_bFacetHead );
	tQuery.m_dAggs.Reserve ( dStmt.GetLength()-1 );

	for ( int i=1; i<dStmt.GetLength(); i++ )
	{
		const CSphQuery & tRef = dStmt[i].m_tQuery;
		assert ( tRef.m_dRefItems.GetLength() );

		JsonAggr_t & tBucket = tQuery.m_dAggs.Add();
		tBucket.m_sBucketName = tRef.m_dRefItems[0].m_sExpr;
		tBucket.m_sCol = tRef.m_dRefItems[0].m_sAlias;
	}
}

class HttpSearchHandler_SQL_c final: public HttpSearchHandler_c
{
public:
	explicit HttpSearchHandler_SQL_c ( const OptionsHash_t & tOptions )
		: HttpSearchHandler_c ( tOptions )
	{}

protected:
	CSphVector<SqlStmt_t> m_dStmt;
	std::unique_ptr<QueryParser_i> PreParseQuery() final
	{
		const CSphString * pRawQl = m_tOptions ( "query" );
		if ( !pRawQl || pRawQl->IsEmpty() )
		{
			ReportError ( "query missing", EHTTP_STATUS::_400 );
			return nullptr;
		}

		// clients talk to chat models through this endpoint and get the reply of mode=raw.
		// The text goes there unparsed, as the parser masks the api_key in it
		if ( IsChatStatement ( FromStr ( *pRawQl ) ) )
		{
			SkipBuddyForChat();
			ReplyAsRawSql ( FromStr ( *pRawQl ) );
			return nullptr;
		}

		if ( !sphParseSqlQuery ( FromStr ( *pRawQl ), m_dStmt, m_sError, SPH_COLLATION_DEFAULT ) )
		{
			ReportError ( EHTTP_STATUS::_400 );
			return nullptr;
		}

		// clients rename and copy tables through this endpoint too, and get the reply of mode=raw
		if ( m_dStmt.GetLength()==1 && ( m_dStmt[0].m_eStmt==STMT_RENAME_TABLE || ( m_dStmt[0].m_eStmt==STMT_CREATE_TABLE_LIKE && m_dStmt[0].m_tCreateTable.m_bWithData ) ) )
		{
			ReplyAsRawSql ( FromStr ( *pRawQl ) );
			return nullptr;
		}

		for ( auto & tStmt : m_dStmt )
		{
			tStmt.m_sStmt = pRawQl->cstr();
			FixupSystemTableName ( &tStmt );
		}

		( (CSphQuery &) m_tParsed.m_tQuery ) = m_dStmt[0].m_tQuery;
		bool bFacet = ( m_dStmt.GetLength()>1 );
		for ( const auto & tStmt : m_dStmt )
		{
			// should be all FACET in case of multiple queries
			bFacet &= ( tStmt.m_tQuery.m_bFacet || tStmt.m_tQuery.m_bFacetHead );

			if ( tStmt.m_eStmt!=STMT_SELECT )
			{
				ReportError ( "only SELECT queries are supported", EHTTP_STATUS::_501 );
				return nullptr;
			}
		}

		if ( m_dStmt.GetLength()>1 && !bFacet )
		{
			ReportError ( "only FACET multiple queries supported", EHTTP_STATUS::_501 );
			return nullptr;
		}
		if ( bFacet )
			AddAggs ( m_dStmt, m_tParsed.m_tQuery );

		m_eQueryType = QUERY_SQL;

		return sphCreatePlainQueryParser();
	}

	void ReplyAsRawSql ( Str_t sQuery );

	// same statement rules as over MySQL, e.g. server-wide diagnostics need more than READ on @@system
	bool CheckReadPerms() final
	{
		if ( SqlCheckPerms ( session::GetUser(), m_dStmt, m_sError ) )
			return true;

		ReportError ( EHTTP_STATUS::_403 );
		return false;
	}

	void SetStmt ( SearchHandler_c & tHandler )
	{
		ARRAY_FOREACH ( i, m_dStmt )
			tHandler.SetStmt ( i, m_dStmt[i] );
		for  ( int i=1; i<m_dStmt.GetLength(); ++i )
			tHandler.SetQuery ( i, m_dStmt[i].m_tQuery, nullptr );
	}
};

static const char * GetMysqlTypeName ( MysqlColumnType_e eType )
{
	switch ( eType )
	{
		case MYSQL_COL_DECIMAL:		return "decimal";
		case MYSQL_COL_LONG:		return "long";
		case MYSQL_COL_FLOAT:		return "float";
		case MYSQL_COL_DOUBLE:		return "double";
		case MYSQL_COL_LONGLONG:	return "long long";
		case MYSQL_TYPE_VAR_STRING:
		case MYSQL_COL_STRING:		return "string";
		default: return "unknown";
	};
}

static MysqlColumnType_e GetMysqlTypeByName ( const CSphString& sType )
{
	if ( sType=="decimal")
		return MYSQL_COL_DECIMAL;

	if ( sType == "long" )
		return MYSQL_COL_LONG;

	if ( sType == "bool" )
		return MYSQL_COL_LONG;

	if ( sType == "float" )
		return MYSQL_COL_FLOAT;

	if ( sType == "double" )
		return MYSQL_COL_DOUBLE;

	if ( sType == "long long" )
		return MYSQL_COL_LONGLONG;

	assert ( (sType == "string" || sType == "multi" || sType == "json") && "Unknown column");
	return MYSQL_COL_STRING;
}

JsonEscapedBuilder& operator<< ( JsonEscapedBuilder& tOut, MysqlColumnType_e eType )
{
	tOut.FixupSpacedAndAppendEscaped ( GetMysqlTypeName ( eType ) );
	return tOut;
}

constexpr const char* AttrType2Json ( ESphAttr eAttrType ) noexcept
{
	switch ( eAttrType )
	{
	case SPH_ATTR_INTEGER:
	case SPH_ATTR_TIMESTAMP:  return "long";
	case SPH_ATTR_BOOL: return "bool";
	case SPH_ATTR_FLOAT: return "float";
	case SPH_ATTR_DOUBLE: return "double";
	case SPH_ATTR_BIGINT:
	case SPH_ATTR_UINT64: return "long long";
	case SPH_ATTR_JSON_PTR:
	case SPH_ATTR_JSON:	return "json";
	case SPH_ATTR_UINT32SET_PTR:
	case SPH_ATTR_UINT32SET:
	case SPH_ATTR_INT64SET_PTR:
	case SPH_ATTR_INT64SET: return "multi";
	default: break;
	}
	return "string";
}

// wrapper need, because direct definition of operator<< for ESphAttr affects also another places (unexpectedly)
struct ESphAttrStr
{
	ESphAttr m_tVal;
	explicit ESphAttrStr ( const ESphAttr eVal ) noexcept
		: m_tVal ( eVal ) {};
};

JsonEscapedBuilder& operator<< ( JsonEscapedBuilder& tOut, ESphAttrStr tType )
{
	tOut.FixupSpacedAndAppendEscaped ( AttrType2Json ( tType.m_tVal ) );
	return tOut;
}

const StrBlock_t dJsonObjCustom { { ",\n", 2 }, { "[", 1 }, { "]", 1 } }; // json object with custom formatting

class JsonRowBuffer_c final : public RowBuffer_i
{
public:
	JsonRowBuffer_c()
	{
		m_dBuf.StartBlock ( dJsonObjCustom );
	}

	void PutFloatAsString ( float fVal, const char * ) override
	{
		AddDataColumn();
		m_dBuf << fVal;
	}

	void PutDoubleAsString ( double fVal, const char * ) override
	{
		AddDataColumn();
		m_dBuf << fVal;
	}

	void PutNumAsString ( int64_t iVal ) override
	{
		AddDataColumn();
		m_dBuf << iVal;
	}

	void PutNumAsString ( uint64_t uVal ) override
	{
		AddDataColumn();
		m_dBuf << uVal;
	}

	void PutNumAsString ( int iVal ) override
	{
		AddDataColumn();
		m_dBuf << iVal;
	}
	
	void PutNumAsString ( DWORD uVal ) override
	{
		AddDataColumn();
		m_dBuf << uVal;
	}

	void PutFloat ( float fVal ) final
	{
		PutFloatAsString ( fVal, nullptr );
	}

	void PutDouble ( double fVal ) final
	{
		PutDoubleAsString ( fVal, nullptr );
	}

	void PutInt ( int iVal ) final
	{
		PutNumAsString ( iVal );
	}

	void PutInt64 ( int64_t iVal ) final
	{
		PutNumAsString ( iVal );
	}

	void PutDWORD ( DWORD uVal ) override
	{
		PutNumAsString ( uVal );
	}

	void PutUint64 ( uint64_t uVal ) final
	{
		PutNumAsString ( uVal );
	}


	void PutArray ( const ByteBlob_t& dBlob, bool ) override
	{
		AddDataColumn();
		m_dBuf.FixupSpacedAndAppendEscaped ( (const char*)dBlob.first, dBlob.second );
	}

	void PutString ( Str_t sMsg ) override
	{
		PutArray ( S2B ( sMsg ), false );
	}

	void PutMicrosec ( int64_t iUsec ) override
	{
		PutNumAsString ( iUsec );
	}

	void PutNULL() override
	{
		AddDataColumn();
		m_dBuf << "null";
	}

	bool Commit() override
	{
		m_dBuf.FinishBlock ( false ); // finish previous item
		m_dBuf.ObjectBlock(); // start new item
		++m_iTotalRows;
		m_iCol = 0;
		return true;
	}

	void Eof ( bool bMoreResults, int iWarns, const char* ) override
	{
		m_dBuf.FinishBlock ( true ); // last doc, allow empty
		m_dBuf.FinishBlock ( false ); // docs section
		DataFinish ( m_iTotalRows, nullptr, nullptr );
		m_dBuf.FinishBlock ( false ); // root object
	}

	void Error ( const char * szError, EMYSQL_ERR eErr ) override
	{
		auto _ = m_dBuf.Object ( false );
		DataFinish ( 0, szError, nullptr );
		m_bError = true;
		m_sError = szError;
		m_eError = eErr;
	}

	void Ok ( int iAffectedRows, int iWarns, const char * sMessage, bool bMoreResults, int64_t iLastInsertId ) override
	{
		auto _ = m_dBuf.Object ( false );
		DataFinish ( iAffectedRows, nullptr, sMessage );
	}

	void HeadBegin () override
	{
		m_iTotalRows = 0;
		m_dBuf.ObjectWBlock();
		m_dBuf.Named ( "columns" );
		m_dBuf.ArrayBlock();
	}

	bool HeadEnd ( bool , int ) override
	{
		m_dBuf.FinishBlock(false);
		m_dBuf.Named ( "data" );
		m_dBuf.ArrayWBlock();
		m_dBuf.ObjectBlock();
		return true;
	}

	void HeadColumn ( const char * szName, MysqlColumnType_e eType ) override
	{
		JsonEscapedBuilder sEscapedName;
		sEscapedName.FixupSpacedAndAppendEscaped ( szName );
		auto _ = m_dBuf.Object(false);
		m_dBuf.AppendName ( sEscapedName.cstr(), false );
		auto tTypeBlock = m_dBuf.Object(false);
		m_dBuf.NamedVal ( "type", eType );
		m_dColumns.Add ( (CSphString)sEscapedName );
	}

	void HeadColumnRaw ( const char * szName, ESphAttr uType ) final
	{
		JsonEscapedBuilder sEscapedName;
		sEscapedName.FixupSpacedAndAppendEscaped ( szName );
		auto _ = m_dBuf.Object(false);
		m_dBuf.AppendName ( sEscapedName.cstr(), false );
		auto tTypeBlock = m_dBuf.Object(false);
		m_dBuf.NamedVal ( "type", ESphAttrStr {uType} );
		m_dColumns.Add ( (CSphString)sEscapedName );
	}

	void Add ( BYTE ) override {}

	const JsonEscapedBuilder & Finish()
	{
		m_dBuf.FinishBlocks();
		return m_dBuf;
	}

	EMYSQL_ERR m_eError = EMYSQL_ERR::UNKNOWN_COM_ERROR;

private:
	JsonEscapedBuilder m_dBuf;
	StrVec_t m_dColumns;
	int m_iTotalRows = 0;
	int m_iCol = 0;

	void AddDataColumn()
	{
		m_dBuf.AppendName ( m_dColumns[m_iCol].cstr(), false );
		++m_iCol;
	}

	void DataFinish ( int iTotal, const char* szError, const char* szWarning )
	{
		m_dBuf.NamedVal ( "total", iTotal );
		m_dBuf.NamedString ( "error", szError );
		m_dBuf.NamedString ( "warning", szWarning );
		m_iCol = 0;
		m_dColumns.Reset();
	}
};

/* Below is typical answer sent back by sql endpoint query mode=raw
[{
"columns":[{"id":{"type":"long long"}},{"proto":{"type":"string"}},{"state":{"type":"string"}},{"host":{"type":"string"}},{"connid":{"type":"long long"}},{"killed":{"type":"string"}},{"last cmd":{"type":"string"}}],
"data":[
{"id":2,"proto":"http","state":"query","host":"127.0.0.1:50787","connid":9,"killed":"0","last cmd":"select"},
{"id":1,"proto":"mysql,ssl","state":"query","host":"127.0.0.1:50514","connid":1,"killed":"0","last cmd":"show queries"}
],
"total":2,
"error":"",
"warning":""
}]
 */

inline static void PutAnyValAsString ( RowBuffer_i & tOut, const JsonObj_c& tDataCol ) noexcept
{
	if ( tDataCol.IsInt () )
		tOut.PutNumAsString ( tDataCol.IntVal() );
	else if ( tDataCol.IsDbl () )
		tOut.PutDoubleAsString ( tDataCol.DblVal() );
	else if ( tDataCol.IsBool () )
		tOut.PutString ( tDataCol.BoolVal() ? "true" : "false" );
	else
		tOut.PutString ( tDataCol.StrVal() );
}

inline static int64_t NumberAsInt ( const JsonObj_c& tDataCol ) noexcept
{
	if ( tDataCol.IsInt () )
		return tDataCol.IntVal();
	if ( tDataCol.IsDbl () )
		return (int64_t)tDataCol.DblVal();
	assert (false && "Wrong value");
	return 0;
}

inline static double NumberAsDouble ( const JsonObj_c& tDataCol ) noexcept
{
	if ( tDataCol.IsInt () )
		return (double)tDataCol.IntVal();
	if ( tDataCol.IsDbl () )
		return tDataCol.DblVal();
	assert (false && "Wrong value");
	return 0.0;
}


void ConvertJsonDataset ( const JsonObj_c & tRoot, const char * sStmt, RowBuffer_i & tOut )
{
	assert ( tRoot.IsArray() );

	int iItem = 0;
	int iItemsCount = tRoot.Size();
	CSphString sParseError;

	for ( const auto & tItem : tRoot )
	{
		int iTotal = 0;
		CSphString sError, sWarning;

		if ( !tItem.FetchIntItem ( iTotal, "total", sParseError, true ) )
		{
			tOut.Error ( sParseError.cstr() );
			break;
		}
		if ( !tItem.FetchStrItem ( sError, "error", sParseError, true ) )
		{
			tOut.Error ( sParseError.cstr() );
			break;
		}
		if ( !tItem.FetchStrItem ( sWarning, "warning", sParseError, true ) )
		{
			tOut.Error ( sParseError.cstr() );
			break;
		}

		if ( !sError.IsEmpty() )
		{
			LogSphinxqlError ( sStmt, FromStr ( sError ) );
			session::GetClientSession()->m_sError = sError;
			session::GetClientSession()->m_tLastMeta.m_sError = sError;
			tOut.Error ( sError.cstr() );
			break;
		}
		if ( !iItem ) // only zero result set sets meta
		{
			session::GetClientSession()->m_tLastMeta.m_iTotalMatches = iTotal;
			session::GetClientSession()->m_tLastMeta.m_sWarning = sWarning;
		}

		using ColType_t = std::pair<CSphString, MysqlColumnType_e>;
		CSphVector<ColType_t> dSqlColumns;
		assert ( tItem.IsObj() );
		JsonObj_c tColumnsNode = tItem.GetArrayItem ( "columns", sParseError, true );
		for ( const auto & tColumnNode : tColumnsNode )
		{
			assert ( tColumnNode.IsObj() ); // like {"id":{"type":"long long"}}
			for ( const auto & tColumn : tColumnNode )
			{
				CSphString sType;
				if ( !tColumn.FetchStrItem ( sType, "type", sParseError, false ) )
					return;
				auto eType = GetMysqlTypeByName ( sType );
				dSqlColumns.Add ( { tColumn.Name(), eType } );
			}
		}


		// fill headers
		if ( !dSqlColumns.IsEmpty() )
		{
			tOut.HeadBegin ();
			dSqlColumns.for_each ( [&] ( const auto& tColumn ) { tOut.HeadColumn ( tColumn.first.cstr(), tColumn.second ); } );
			tOut.HeadEnd();
		} else
		{
			// just simple OK reply without table
			tOut.Ok ( iTotal, ( sWarning.IsEmpty() ? 0 : 1 ) );
			break;
		}

		JsonObj_c tDataNodes = tItem.GetItem ( "data" );
		for ( const auto & tDataRow : tDataNodes )
		{
			assert ( tDataRow.IsObj() ); // like {"id":2,"proto":"http","state":"query","host":"127.0.0.1:50787","connid":9,"killed":"0","last cmd":"select"}
			int iCol = 0;
			for ( const auto & tDataCol : tDataRow )
			{
				assert ( iCol < dSqlColumns.GetLength() );
				if ( tDataCol.IsNull() )
					tOut.PutNULL();
				else
					switch ( dSqlColumns[iCol].second ) {
						case MYSQL_COL_LONG : tOut.PutDWORD (NumberAsInt(tDataCol)); break;
						case MYSQL_COL_LONGLONG : tOut.PutInt64 (NumberAsInt(tDataCol)); break;
						case MYSQL_COL_FLOAT : tOut.PutFloat (NumberAsDouble(tDataCol)); break;
						case MYSQL_COL_DOUBLE : tOut.PutDouble (NumberAsDouble(tDataCol)); break;
						default: PutAnyValAsString ( tOut, tDataCol );
					}
				++iCol;
			}
			if ( !tOut.Commit() )
				return;
		}

		tOut.Eof ( iItem+1!=iItemsCount, ( sWarning.IsEmpty() ? 0 : 1 ) );
		iItem++;
	}
}

class HttpRawSqlHandler_c final: public HttpHandler_c, public HttpOptionTrait_t
{
	Str_t m_sQuery;

public:
	HttpRawSqlHandler_c ( Str_t sQuery, const OptionsHash_t & tOptions, bool bCliTable = false )
		: HttpOptionTrait_t ( tOptions )
		, m_sQuery ( sQuery )
		, m_bCliTable ( bCliTable )
	{}

	bool Process () final
	{
		TRACE_CONN ( "conn", "HttpRawSqlHandler_c::Process" );
		if ( IsEmpty ( m_sQuery ) )
		{
			ReportError ( "query missing", EHTTP_STATUS::_400 );
			return false;
		}

		if ( IsBuddyQuery ( m_tOptions ) )
			session::SetQueryDisableLog();

		// Buddy sends its own queries to the endpoint of the client and reads JSON
		if ( m_bCliTable && !IsBuddyQuery ( m_tOptions ) )
			return ReplyCliTable();

		JsonRowBuffer_c tOut;
		session::Execute ( m_sQuery, tOut );
		if ( tOut.IsError() )
		{
			ReportError ( tOut.GetError().scstr(), GetHttpStatusForSqlError ( tOut.m_eError ) );
			return false;
		}
		BuildReply ( tOut.Finish(), EHTTP_STATUS::_200 );
		return true;
	}

private:
	const bool m_bCliTable;

	// /cli reports errors as a part of the text. A denied statement still gets 403, so it is never passed further
	bool ReplyCliTable()
	{
		StringBuilder_c sReply;
		EMYSQL_ERR eError = EMYSQL_ERR::UNKNOWN_COM_ERROR;
		bool bOk = ExecuteCliTable ( m_sQuery, sReply, m_sError, eError );
		BuildReply ( sReply, eError==EMYSQL_ERR::ACCESS_DENIED_ERROR ? EHTTP_STATUS::_403 : EHTTP_STATUS::_200 );
		return bOk;
	}
};


class HttpHandler_Autocomplete_c final: public HttpHandler_c, public HttpOptionTrait_t
{
	Str_t m_sBody;

public:
	explicit HttpHandler_Autocomplete_c ( Str_t sBody, const OptionsHash_t & tOptions )
		: HttpOptionTrait_t ( tOptions )
		, m_sBody ( sBody )
	{}

	bool Process () final
	{
		TRACE_CONN ( "conn", "HttpHandler_Autocomplete_c::Process" );
		AutocompleteArgs_t tArgs;
		CSphString sError;
		if ( !ParseAutocompleteJson ( m_sBody, tArgs, sError ) )
		{
			ReportError ( sError.cstr(), EHTTP_STATUS::_400 );
			return false;
		}

		if ( !HttpCheckPerms ( session::GetUser(), AuthAction_e::READ, tArgs.m_sTable, m_eHttpCode, m_sError, m_dData ) )
			return false;

		StrVec_t dResult;
		if ( !Autocomplete ( tArgs, dResult, sError ) )
		{
			ReportError ( sError.cstr(), EHTTP_STATUS::_500 );
			return false;
		}

		BuildReply ( AutocompleteResultToJson ( dResult ), EHTTP_STATUS::_200 );
		return true;
	}
};


void HttpSearchHandler_SQL_c::ReplyAsRawSql ( Str_t sQuery )
{
	HttpRawSqlHandler_c tRaw ( sQuery, m_tOptions );
	tRaw.SetErrorFormat ( m_bNeedHttpResponse );
	tRaw.Process();
	m_dData = std::move ( tRaw.GetResult() );
	m_sError = tRaw.GetError();
	m_eHttpCode = tRaw.GetStatusCode();
}


class HttpHandler_JsonSearch_c : public HttpSearchHandler_c
{
	Str_t m_sQuery;
	JsonObj_c m_tRoot;

public:
	explicit HttpHandler_JsonSearch_c ( Str_t sQuery, const OptionsHash_t &	tOptions )
		: HttpSearchHandler_c ( tOptions )
		, m_sQuery ( sQuery )
	{}

	bool Process () final
	{
		m_tRoot = JsonObj_c ( m_sQuery );
		JsonObj_c tChat = m_tRoot ? m_tRoot.GetItem ( "chat" ) : JsonNull;
		if ( tChat && tChat.IsObj() )
			return ReplyChat ( tChat );

		return HttpSearchHandler_c::Process();
	}

	std::unique_ptr<QueryParser_i> PreParseQuery() override
	{
		// TODO!!! add parsing collation from the query
		m_tParsed.m_tQuery.m_eCollation = session::GetCollation();
		m_tParsed.m_tQuery.m_sRawQuery = m_sQuery;

		if ( !sphParseJsonQuery ( m_tRoot, m_tParsed ) )
		{
			ReportError ( TlsMsg::szError(), EHTTP_STATUS::_400 );
			return nullptr;
		}

		m_eQueryType = QUERY_JSON;
		return sphCreateJsonQueryParser();
	}

private:
	// {"chat":{...}} is CALL CHAT and is answered as /sql?mode=raw answers it
	bool ReplyChat ( const JsonObj_c & tChat )
	{
		SkipBuddyForChat();
		CSphVector<SqlStmt_t> dStmt;
		SqlStmt_t & tStmt = dStmt.Add();
		if ( !ParseChatRequest ( tChat, tStmt, m_sError ) )
		{
			ReportError ( m_sError.cstr(), EHTTP_STATUS::_400 );
			return false;
		}

		if ( !SqlCheckPerms ( session::GetUser(), dStmt, m_sError ) )
		{
			ReportError ( m_sError.cstr(), EHTTP_STATUS::_403 );
			return false;
		}

		JsonRowBuffer_c tOut;
		HandleCallChat ( tOut, tStmt );
		if ( tOut.IsError() )
		{
			ReportError ( tOut.GetError().scstr(), GetHttpStatusForSqlError ( tOut.m_eError ) );
			return false;
		}
		BuildReply ( tOut.Finish(), EHTTP_STATUS::_200 );
		return true;
	}
};


class HttpJsonTxnTraits_c
{
protected:
	HttpJsonTxnTraits_c() = default;
	explicit HttpJsonTxnTraits_c ( ResultSetFormat_e eFormat )
		: m_eFormat ( eFormat )
	{}

	void ProcessBegin ( const CSphString& sIndex, bool bAllowShardTxn )
	{
		bool bCanBeginTxn = false;
		{
			auto pIndex = GetServed ( sIndex );
			bCanBeginTxn = ServedDesc_t::IsMutable ( pIndex );
		}

		if ( !bCanBeginTxn && bAllowShardTxn )
		{
			auto pDist = GetDistr ( sIndex );
			bCanBeginTxn = AsShard ( pDist.Ptr() )!=nullptr;
		}

		if ( !bCanBeginTxn )
			return;

		HttpErrorReporter_c tReporter;
		sphHandleMysqlBegin ( tReporter, FromStr (sIndex) );
		m_iInserts = 0;
		m_iUpdates = 0;
	}

	bool ProcessCommitRollback ( Str_t sIndex, DocID_t & tDocId, JsonObj_c & tResult, CSphString & sError ) const
	{
		HttpErrorReporter_c tReporter;
		sphHandleMysqlCommitRollback ( tReporter, sIndex, true );

		if ( tReporter.IsError() )
		{
			sError = tReporter.GetError();
			tResult = sphEncodeInsertErrorJson ( sIndex.first, sError.cstr(), m_eFormat );
		} else
		{
			auto iDeletes = tReporter.GetAffectedRows();
			auto dLastIds = session::LastIds();
			if ( !dLastIds.IsEmpty() )
				tDocId = dLastIds[0];
			auto dLastIdStrings = session::LastIdStrings();
			const char * szDocId = dLastIdStrings.IsEmpty() ? nullptr : dLastIdStrings[0].cstr();
			tResult = sphEncodeTxnResultJson ( sIndex.first, tDocId, szDocId, m_iInserts, iDeletes, m_iUpdates, m_eFormat );
		}
		return !tReporter.IsError();
	}

	void ProcessRollback ( Str_t sIndex ) const
	{
		HttpErrorReporter_c tReporter;
		sphHandleMysqlCommitRollback ( tReporter, sIndex, false );
	}

	int m_iInserts = 0;
	int m_iUpdates = 0;
	const ResultSetFormat_e m_eFormat = ResultSetFormat_e::MntSearch;
};

bool ProcessInsert ( SqlStmt_t & tStmt, DocID_t & tDocId, JsonObj_c & tResult, CSphString & sError, ResultSetFormat_e eFormat )
{
	int iDocidPos = tStmt.m_dInsertSchema.GetFirst ( [] ( const CSphString & sName ) { return sName==sphGetDocidName(); } );

	HttpErrorReporter_c tReporter;
	sphHandleMysqlInsert ( tReporter, tStmt );

	if ( tReporter.IsError() )
	{
		sError = tReporter.GetError();
		tResult = sphEncodeInsertErrorJson ( tStmt.m_sIndex.cstr(), sError.cstr(), eFormat );
	} else
	{
		auto dLastIds = session::LastIds();
		if ( !dLastIds.IsEmpty() )
			tDocId = dLastIds[0];

		const char * szDocId = nullptr;
		auto dLastIdStrings = session::LastIdStrings();
		if ( !dLastIdStrings.IsEmpty() )
			szDocId = dLastIdStrings[0].cstr();

		const bool bGeneratedUuidDocid = iDocidPos==-1 && szDocId!=nullptr;
		const bool bReplyAsReplace = tStmt.m_eStmt==STMT_REPLACE && !bGeneratedUuidDocid;
		tResult = sphEncodeInsertResultJson ( tStmt.m_sIndex.cstr(), bReplyAsReplace, tDocId, szDocId, eFormat );
	}

	return !tReporter.IsError();
}

static const char * GetStringDocidForReply ( const SqlStmt_t & tStmt )
{
	for ( const auto & tFilter : tStmt.m_tQuery.m_dFilters )
	{
		if ( tFilter.m_sAttrName!=sphGetDocidName() )
			continue;

		if ( tFilter.m_eType==SPH_FILTER_STRING && tFilter.m_dStrings.GetLength()==1 )
			return tFilter.m_dStrings[0].cstr();

		if ( tFilter.m_eType==SPH_FILTER_STRING_LIST && tFilter.m_dStrings.GetLength()==1 )
			return tFilter.m_dStrings[0].cstr();
	}

	return nullptr;
}


static bool ProcessDelete ( Str_t sRawRequest, const SqlStmt_t& tStmt, DocID_t tDocId, JsonObj_c & tResult, CSphString & sError, ResultSetFormat_e eFormat )
{
	HttpErrorReporter_c tReporter;
	sphHandleMysqlDelete ( tReporter, tStmt, std::move ( sRawRequest ) );

	if ( tReporter.IsError() )
	{
		sError = tReporter.GetError();
		tResult = sphEncodeInsertErrorJson ( tStmt.m_sIndex.cstr(), sError.cstr(), eFormat );
	} else
	{
		const char * szDocId = GetStringDocidForReply ( tStmt );
		tResult = sphEncodeDeleteResultJson ( tStmt.m_sIndex.cstr(), tDocId, tReporter.GetAffectedRows(), eFormat, szDocId );
	}

	return !tReporter.IsError();
}

class HttpHandler_JsonInsert_c final : public HttpHandler_c
{
	Str_t m_sQuery;
	bool m_bReplace;

public:
	HttpHandler_JsonInsert_c ( Str_t sQuery, bool bReplace )
		: m_sQuery ( sQuery )
		, m_bReplace ( bReplace )
	{}

	bool Process () final
	{
		TRACE_CONN ( "conn", "HttpHandler_JsonInsert_c::Process" );
		SqlStmt_t tStmt;
		DocID_t tDocId = 0;
		if ( !sphParseJsonInsert ( m_sQuery, tStmt, tDocId, m_bReplace, m_sError ) )
		{
			ReportError ( nullptr, HttpErrorType_e::Parse, EHTTP_STATUS::_400, tStmt.m_sIndex.cstr() );
			return false;
		}

		if ( !HttpCheckPerms ( session::GetUser(), AuthAction_e::WRITE, tStmt.m_tQuery.m_sIndexes, m_eHttpCode, m_sError, m_dData ) )
			return false;

		// an insert into a missing table creates it
		CSphString sTable = tStmt.m_sIndex;
		if ( tStmt.m_sCluster.IsEmpty() && NeedsAutoSchema ( sTable )
			&& !HttpCheckPerms ( session::GetUser(), AuthAction_e::SCHEMA, sTable, m_eHttpCode, m_sError, m_dData ) )
			return false;

		tStmt.m_sEndpoint = HttpEndpointToStr ( m_bReplace ? EHTTP_ENDPOINT::JSON_REPLACE : EHTTP_ENDPOINT::JSON_INSERT );
		if ( !AutoCreateTableForDocument ( tStmt, m_sQuery, false, m_sError ) )
		{
			ReportError ( nullptr, HttpErrorType_e::ActionRequestValidation, EHTTP_STATUS::_409, tStmt.m_sIndex.cstr() );
			return false;
		}

		JsonObj_c tResult = JsonNull;
		bool bResult = ProcessInsert ( tStmt, tDocId, tResult, m_sError, ResultSetFormat_e::MntSearch );

		if ( bResult )
			BuildReply ( tResult.AsString(), bResult ? EHTTP_STATUS::_200 : EHTTP_STATUS::_409 );
		else
			ReportError ( nullptr, HttpErrorType_e::ActionRequestValidation, EHTTP_STATUS::_409, tStmt.m_sIndex.cstr() );

		return bResult;
	}
};


class HttpJsonUpdateTraits_c
{
	int m_iLastUpdated = 0;

protected:
	HttpJsonUpdateTraits_c() = default;
	explicit HttpJsonUpdateTraits_c ( ResultSetFormat_e eFormat )
		: m_eFormat ( eFormat )
	{}

	bool ProcessUpdate ( Str_t sRawRequest, const SqlStmt_t & tStmt, DocID_t tDocId, JsonObj_c & tResult, CSphString & sError )
	{
		HttpErrorReporter_c tReporter;
		sphHandleMysqlUpdate ( tReporter, tStmt, sRawRequest );

		if ( tReporter.IsError() )
		{
			sError = tReporter.GetError();
			tResult = sphEncodeInsertErrorJson ( tStmt.m_sIndex.cstr(), sError.cstr(), m_eFormat );
		} else
		{
			const char * szDocId = GetStringDocidForReply ( tStmt );
			tResult = sphEncodeUpdateResultJson ( tStmt.m_sIndex.cstr(), tDocId, tReporter.GetAffectedRows(), m_eFormat, szDocId );
		}

		m_iLastUpdated = tReporter.GetAffectedRows();

		return !tReporter.IsError();
	}

	int GetLastUpdated() const
	{
		return m_iLastUpdated;
	}

	const ResultSetFormat_e m_eFormat = ResultSetFormat_e::MntSearch;
};

static void SetQueryOptions ( const OptionsHash_t & hOpts, SqlStmt_t & tStmt )
{
	if ( tStmt.m_eStmt==STMT_UPDATE || tStmt.m_eStmt==STMT_DELETE )
	{
		const CSphString * pRawQuery = hOpts ( "raw_query" );
		if ( pRawQuery )
			tStmt.m_sRawQuery = *pRawQuery;
		const CSphString * pFullUrl = hOpts  ( "full_url" );
		if ( pFullUrl )
			tStmt.m_sFullUrl = *pFullUrl;
		tStmt.m_bShardPhysicalUpdate = session::GetClientSession()->m_bShardPhysicalUpdate;
	}
}

class HttpHandler_JsonUpdate_c : public HttpHandler_c, HttpJsonUpdateTraits_c, HttpOptionTrait_t
{
protected:
	Str_t m_sQuery;

public:
	explicit HttpHandler_JsonUpdate_c ( Str_t sQuery, const OptionsHash_t & tOptions )
		: HttpOptionTrait_t ( tOptions )
		, m_sQuery ( sQuery )
	{}

	bool Process () final
	{
		TRACE_CONN ( "conn", "HttpHandler_JsonUpdate_c::Process" );
		SqlStmt_t tStmt;
		tStmt.m_bJson = true;
		tStmt.m_tQuery.m_eQueryType = QUERY_JSON;
		tStmt.m_sEndpoint = HttpEndpointToStr ( EHTTP_ENDPOINT::JSON_UPDATE );
		tStmt.m_eStmt = STMT_UPDATE;

		DocID_t tDocId = 0;
		if ( !ParseQuery ( tStmt, tDocId ) )
		{
			ReportError ( nullptr, HttpErrorType_e::Parse, EHTTP_STATUS::_400, tStmt.m_sIndex.cstr() );
			return false;
		}

		SetQueryOptions ( m_tOptions, tStmt );
		
		if ( !HttpCheckPerms ( session::GetUser(), AuthAction_e::WRITE, tStmt.m_tQuery.m_sIndexes, m_eHttpCode, m_sError, m_dData ) )
			return false;

		JsonObj_c tResult = JsonNull;
		bool bResult = ProcessQuery ( tStmt, tDocId, tResult );

		if ( bResult )
			BuildReply ( tResult.AsString(), bResult ? EHTTP_STATUS::_200 : EHTTP_STATUS::_409 );
		else
			ReportError ( nullptr, HttpErrorType_e::ActionRequestValidation, EHTTP_STATUS::_409, tStmt.m_sIndex.cstr() );

		return bResult;
	}

protected:
	virtual bool ParseQuery ( SqlStmt_t & tStmt, DocID_t & tDocId )
	{
		return sphParseJsonUpdate ( m_sQuery, tStmt, tDocId, m_sError );
	}

	virtual bool ProcessQuery ( const SqlStmt_t & tStmt, DocID_t tDocId, JsonObj_c & tResult )
	{
		return ProcessUpdate ( m_sQuery, tStmt, tDocId, tResult, m_sError );
	}
};


class HttpHandler_JsonDelete_c final : public HttpHandler_JsonUpdate_c
{
public:
	explicit HttpHandler_JsonDelete_c ( Str_t sQuery, const OptionsHash_t & tOptions )
		: HttpHandler_JsonUpdate_c ( sQuery, tOptions )
	{}

protected:
	bool ParseQuery ( SqlStmt_t & tStmt, DocID_t & tDocId ) final
	{
		tStmt.m_sEndpoint = HttpEndpointToStr ( EHTTP_ENDPOINT::JSON_DELETE );
		tStmt.m_eStmt = STMT_DELETE;
		return sphParseJsonDelete ( m_sQuery, tStmt, tDocId, m_sError );
	}

	bool ProcessQuery ( const SqlStmt_t & tStmt, DocID_t tDocId, JsonObj_c & tResult ) final
	{
		return ProcessDelete ( m_sQuery, tStmt, tDocId, tResult, m_sError, ResultSetFormat_e::MntSearch );
	}
};

// stream for lines - each 'Read()' returns single line (lines split by \r or \n)
class NDJsonStream_c
{
	CharStream_c & m_tIn;
	CSphVector<char> m_dLastChunk;
	Str_t m_sCurChunk { dEmptyStr };
	bool m_bDone;

	int m_iJsons = 0;

public:
	explicit NDJsonStream_c ( CharStream_c& tIn )
		: m_tIn { tIn }
		, m_bDone { m_tIn.Eof() }
	{}

	inline bool Eof() const { return m_bDone;}
	bool BodyComplete() const { return m_tIn.BodyComplete(); }

	Str_t ReadLine()
	{
		assert ( !m_bDone );
		while (true)
		{
			if ( IsEmpty ( m_sCurChunk ) )
			{
				if ( m_tIn.Eof() || m_tIn.GetError() )
					break;
				m_sCurChunk = m_tIn.Read();
			}

			const char* szLine = m_sCurChunk.first;
			const char* pEnd = szLine + m_sCurChunk.second;
			const char* p = szLine;

			while ( p<pEnd && *p!='\r' && *p!='\n' )
				++p;

			if ( p==pEnd )
			{
				m_dLastChunk.Append ( szLine, p-szLine );
				m_sCurChunk = dEmptyStr;
				continue;
			}

			*( const_cast<char*> ( p ) ) = '\0';
			++p;
			m_sCurChunk = { p, pEnd - p };

			Str_t sResult;
			if ( m_dLastChunk.IsEmpty () )
			{
				sResult =  { szLine, p - szLine - 1 };
// that is commented out, as we better will deal with empty strings on parser level instead.
//				if ( IsEmpty ( sResult ) )
//					continue;
				++m_iJsons;
				HTTPINFO << "chunk " << m_iJsons << " '" << Data2Log ( sResult ) << "'";;
			} else
			{
				m_dLastChunk.Append ( szLine, p - szLine );
				sResult = m_dLastChunk;
				--sResult.second; // exclude terminating \0
				m_dLastChunk.Resize ( 0 );
				++m_iJsons;
				HTTPINFO << "chunk last " << m_iJsons << " '" << Data2Log ( sResult ) << "'";;
			}
			return sResult;
		}

		m_bDone = true;
		m_dLastChunk.Add ( '\0' );
		m_dLastChunk.Resize ( m_dLastChunk.GetLength() - 1 );
		Str_t sResult = m_dLastChunk;
		++m_iJsons;
		HTTPINFO << "chunk termination " << m_iJsons << " '" << Data2Log ( sResult ) << "'";
		return sResult;
	}

	bool GetError() const { return m_tIn.GetError(); }
	const CSphString & GetErrorMessage() const { return m_tIn.GetErrorMessage(); }
};

static Str_t TrimHeadSpace ( Str_t tLine )
{
	if ( IsEmpty ( tLine ) )
		return tLine;

	const char * sCur = tLine.first;
	const char * sEnd = sCur + tLine.second;
	while ( sCur<sEnd && sphIsSpace ( *sCur ) )
		sCur++;

	return Str_t { sCur, sEnd-sCur };
}

class HttpHandler_JsonBulk_c : public HttpHandler_c, public HttpJsonUpdateTraits_c, public HttpJsonTxnTraits_c
{
protected:
	struct BulkTxnState_t
	{
		CSphString	m_sIndex;
		bool		m_bIsShard = false;
		SqlStmt_e	m_eShardWriteStmt = STMT_DUMMY;

		void Reset ()
		{
			m_sIndex = "";
			m_bIsShard = false;
			m_eShardWriteStmt = STMT_DUMMY;
		}

		bool HasIndex () const
		{
			return !m_sIndex.IsEmpty();
		}
	};

	NDJsonStream_c m_tSource;
	const OptionsHash_t& m_tOptions;

public:
	HttpHandler_JsonBulk_c ( CharStream_c& tSource, const OptionsHash_t & tOptions )
		: m_tSource ( tSource )
		, m_tOptions ( tOptions )
	{}

	bool Process ()
	{
		TRACE_CONN ( "conn", "HttpHandler_JsonBulk_c::Process" );

		if ( IsShared ( m_tOptions ) )
			return ProcessShared();

		if ( !CheckNDJson() )
			return false;

		auto pSession = session::Info().GetClientSession();
		auto & tIndexerState = pSession->m_tIndexerRtBulk;
		const CSphString * pIndexerRtBulk = m_tOptions ( "bulk_import" );
		CSphString sActivateIndexerRtBulk = pIndexerRtBulk ? *pIndexerRtBulk : CSphString();
		const bool bExitIndexerRtBulk = tIndexerState.IsEnabled() && sActivateIndexerRtBulk=="0";
		const bool bHadPendingIndexerRtBulk = tIndexerState.HasPendingData();
		if ( tIndexerState.IsEnabled() || sActivateIndexerRtBulk=="0" )
			sActivateIndexerRtBulk = "";
		else
			sActivateIndexerRtBulk.ToLower();

		JsonObj_c tResults ( true );
		bool bResult = true;
		int iCurLine = 0;
		int iLastTxStartLine = 0;

		if ( m_tSource.GetError() )
		{
			m_sError = m_tSource.GetErrorMessage();
			return FinishBulk ( tResults, bResult, iCurLine, iLastTxStartLine, EHTTP_STATUS::_400 );
		}

		if ( m_tSource.Eof() )
			return FinishBulk ( tResults, bResult, iCurLine, iLastTxStartLine );

		// originally we execute txn for single index
		// if there is combo, we fall back to query-by-query commits

		BulkTxnState_t tTxnState;
		CSphString sStmt;

		while ( !m_tSource.Eof() )
		{
			auto tQuery = m_tSource.ReadLine();
			++iCurLine;

			if ( m_tSource.GetError() )
			{
				m_sError = m_tSource.GetErrorMessage();
				RollbackBulkTxn ( tTxnState );
				return FinishBulk ( tResults, bResult, iCurLine, iLastTxStartLine, EHTTP_STATUS::_400 );
			}

			tQuery = TrimHeadSpace ( tQuery ); // could be a line with only whitespace chars

			DocID_t tDocId = 0;
			JsonObj_c tResult = JsonNull;

			if ( IsEmpty ( tQuery ) )
			{
				if ( IsGroupOpen ( tTxnState ) )
				{
					assert ( tTxnState.HasIndex() );
					// empty query finishes current txn
					bResult = CommitBulkTxn ( tTxnState, tDocId, tResult, tResults, iLastTxStartLine, iCurLine );
					if ( !bResult )
						break;
				}
				continue;
			}

			bResult = false;
			auto& tCrashQuery = GlobalCrashQueryGetRef();
			tCrashQuery.m_dQuery = { (const BYTE*) tQuery.first, tQuery.second };
			tCrashQuery.m_dIndex = {};
			const char* szStmt = tQuery.first;
			SqlStmt_t tStmt;
			tStmt.m_bJson = true;
			tStmt.m_tQuery.m_eQueryType = QUERY_JSON;

			CSphString sQuery;
			const CSphString * pBulkImportTable = !sActivateIndexerRtBulk.IsEmpty() ? &sActivateIndexerRtBulk : ( tIndexerState.IsEnabled() ? &tIndexerState.m_sTable : nullptr );
			if ( !sphParseJsonStatement ( szStmt, tStmt, sStmt, sQuery, tDocId, m_sError, pBulkImportTable ) )
			{
				HTTPINFO << "inserted " << iCurLine << ", error: " << m_sError;
				RollbackBulkTxn ( tTxnState );
				return FinishBulk ( tResults, bResult, iCurLine, iLastTxStartLine, EHTTP_STATUS::_400 );
			}

			const bool bStmtShard = IsShardTxn ( tStmt.m_sIndex );
			const bool bShardUpdateStmt = bStmtShard && tStmt.m_eStmt==STMT_UPDATE;
			const bool bNeedShardBreak = NeedShardBreak ( tTxnState, tStmt, bStmtShard );

			// Check permissions for every transaction target, but keep same-index bulk lines together.
			if ( ( !tTxnState.HasIndex() || tStmt.m_sIndex!=tTxnState.m_sIndex ) && !HttpCheckPerms ( session::GetUser(), AuthAction_e::WRITE, tStmt.m_sIndex, m_eHttpCode, m_sError, m_dData ) )
				return false;

			if ( bHadPendingIndexerRtBulk )
			{
				m_sError = "bulk_import already has pending data in this session";
				return FinishBulk ( tResults, false, iCurLine, iLastTxStartLine, EHTTP_STATUS::_400 );
			}

			if ( !sActivateIndexerRtBulk.IsEmpty() )
			{
				if ( tStmt.m_sIndex!=sActivateIndexerRtBulk )
				{
					m_sError.SetSprintf ( "bulk_import target '%s' does not match operation table '%s'", sActivateIndexerRtBulk.cstr(), tStmt.m_sIndex.cstr() );
					return FinishBulk ( tResults, false, iCurLine, iLastTxStartLine, EHTTP_STATUS::_400 );
				}
				if ( !ActivateIndexerRtBulk ( *pSession, sActivateIndexerRtBulk, m_sError ) )
				{
					tResult = sphEncodeInsertErrorJson ( tStmt.m_sIndex.cstr(), m_sError.cstr(), ResultSetFormat_e::MntSearch );
					AddBulkResult ( tResults, sStmt.cstr(), tResult );
					return FinishBulk ( tResults, false, iCurLine, iLastTxStartLine );
				}
				sActivateIndexerRtBulk = "";
			}

			if ( IsGroupOpen ( tTxnState ) && tTxnState.m_sIndex!=tStmt.m_sIndex )
			{
				assert ( tTxnState.HasIndex() );
				// we should finish current txn, as we got another index
				bResult = CommitBulkTxn ( tTxnState, tDocId, tResult, tResults, iLastTxStartLine, iCurLine-1 );
				if ( !bResult )
					break;

			} else if ( bNeedShardBreak )
			{
				assert ( tTxnState.HasIndex() );
				// shard updates are non-transactional, and INSERT/REPLACE can not share a shard txn
				bResult = CommitBulkTxn ( tTxnState, tDocId, tResult, tResults, iLastTxStartLine, iCurLine-1 );
				if ( !bResult )
					break;
			}

			if ( !tTxnState.HasIndex() )
			{
				tTxnState.m_sIndex = tStmt.m_sIndex;
				tTxnState.m_bIsShard = bStmtShard;
				ProcessBegin ( tTxnState.m_sIndex, true );
			}

			SetQueryOptions ( m_tOptions, tStmt );
			switch ( tStmt.m_eStmt )
			{
			case STMT_INSERT:
			case STMT_REPLACE:
				bResult = ProcessInsert ( tStmt, tDocId, tResult, m_sError, ResultSetFormat_e::MntSearch );
				if ( bResult )
				{
					++m_iInserts;
					if ( tTxnState.m_bIsShard )
						tTxnState.m_eShardWriteStmt = tStmt.m_eStmt;
				}
				break;

			case STMT_UPDATE:
				tStmt.m_sEndpoint = HttpEndpointToStr ( EHTTP_ENDPOINT::JSON_UPDATE );
				bResult = ProcessUpdate ( FromStr ( sQuery ), tStmt, tDocId, tResult, m_sError );
				if ( bResult )
					m_iUpdates += GetLastUpdated();
				break;

			case STMT_DELETE:
				tStmt.m_sEndpoint = HttpEndpointToStr ( EHTTP_ENDPOINT::JSON_DELETE );
				bResult = ProcessDelete ( FromStr ( sQuery ), tStmt, tDocId, tResult, m_sError, ResultSetFormat_e::MntSearch );
				break;

			default:
				HTTPINFO << "inserted  " << iCurLine << ", got unknown statement:" << (int)tStmt.m_eStmt;
				RollbackBulkTxn ( tTxnState );
				return FinishBulk ( tResults, bResult, iCurLine, iLastTxStartLine, EHTTP_STATUS::_400 );
			}

			if ( bResult && bShardUpdateStmt && session::IsInTrans() )
			{
				if ( !CommitBulkTxn ( tTxnState, tDocId, tResult, tResults, iLastTxStartLine, iCurLine ) )
					break;
				continue;
			}

			if ( !bResult || !IsGroupOpen ( tTxnState ) )
				AddBulkResult ( tResults, sStmt.cstr(), tResult );

			// no further than the first error
			if ( !bResult )
				break;

			if ( !IsGroupOpen ( tTxnState ) )
				iLastTxStartLine = iCurLine;
		}

		if ( bResult && IsGroupOpen ( tTxnState ) )
		{
			assert ( tTxnState.HasIndex() );
			// We're in txn - that is, nothing committed, and we should do it right now
			JsonObj_c tResult;
			DocID_t tDocId = 0;
			bResult = CommitBulkTxn ( tTxnState, tDocId, tResult, tResults, iLastTxStartLine, iCurLine );
		}

		if ( !bResult )
			RollbackBulkTxn ( tTxnState );
		else if ( tTxnState.HasIndex() )
		{
			session::SetInTrans ( false );
			tTxnState.Reset ();
		}

		if ( bExitIndexerRtBulk )
			CleanupIndexerRtBulk ( *pSession );

		HTTPINFO << "inserted  " << iCurLine << " result: " << (int)bResult << ", error:" << m_sError;
		return FinishBulk ( tResults, bResult, iCurLine, iLastTxStartLine );
	}

private:
	// Shared bulk_import: INSERT lines feed the table's pool, and a request without documents commits it with an empty line;
	// empty lines among documents mean nothing. A broken body fails only this request.
	bool ProcessShared()
	{
		const CSphString * pTable = m_tOptions ( "bulk_import" );
		CSphString sTable = pTable ? *pTable : CSphString();
		sTable.ToLower();
		if ( !CheckNDJson() )
			return FinishShared ( SharedBulkResult_e::PRECONDITION, 0 );
		if ( sTable.IsEmpty() || sTable=="0" )
		{
			m_sError = "shared bulk_import requires bulk_import=<table>";
			return FinishShared ( SharedBulkResult_e::PRECONDITION, 0 );
		}
		if ( !HttpCheckPerms ( session::GetUser(), AuthAction_e::WRITE, sTable, m_eHttpCode, m_sError, m_dData ) )
			return FinishShared ( SharedBulkResult_e::PRECONDITION, 0, m_eHttpCode );

		const CSphString * pShared = m_tOptions ( "shared" );
		const CSphString sShared = pShared ? *pShared : CSphString();
		const bool bJoin = m_tOptions.Exists ( "shared_join" );
		if ( AsShard ( GetDistr ( sTable ).Ptr() ) )
		{
			ShardBulkRequest_c tRequest ( sTable, sShared, bJoin );
			return ProcessSharedRequest ( tRequest );
		}

		SharedBulkRequest_c tRequest ( sTable, sShared, bJoin );
		return ProcessSharedRequest ( tRequest );
	}

	template<typename REQUEST>
	bool ProcessSharedRequest ( REQUEST & tRequest )
	{
		tRequest.Begin();
		auto eResult = SharedBulkResult_e::STAGED;
		int iCurLine = 0;
		bool bEmptyLine = false;
		while ( eResult==SharedBulkResult_e::STAGED && !m_tSource.Eof() )
		{
			auto tLine = TrimHeadSpace ( m_tSource.ReadLine() );
			if ( m_tSource.GetError() || ( m_tSource.Eof() && !m_tSource.BodyComplete() ) )
			{
				m_sError = m_tSource.GetError() ? m_tSource.GetErrorMessage() : "HTTP request body ended before its last chunk";
				return FinishShared ( SharedBulkResult_e::FAILED_INPUT, iCurLine );
			}
			if ( IsEmpty ( tLine ) )
			{
				bEmptyLine |= !m_tSource.Eof(); // what follows the last line break is not a line
				continue;
			}

			++iCurLine;
			eResult = tRequest.StageLine ( tLine, m_sError );
		}

		if ( eResult==SharedBulkResult_e::STAGED )
			eResult = iCurLine || !bEmptyLine ? tRequest.End ( m_sError ) : tRequest.Commit ( m_sError );
		return FinishShared ( eResult, iCurLine ? iCurLine : (int)bEmptyLine );
	}

	// Exactly one JSON object; the client reads errors, shared_state, error_code and error.
	bool FinishShared ( SharedBulkResult_e eResult, int iCurLine, EHTTP_STATUS eRejected = EHTTP_STATUS::_400 )
	{
		const bool bResult = eResult==SharedBulkResult_e::STAGED || eResult==SharedBulkResult_e::PUBLISHED;
		const char * szState = "failed";
		const char * szCode = "shared_failed";
		EHTTP_STATUS eStatus = EHTTP_STATUS::_500;
		switch ( eResult )
		{
		case SharedBulkResult_e::STAGED: szState = "staged"; break;
		case SharedBulkResult_e::PUBLISHED: szState = "published"; break;
		case SharedBulkResult_e::BUSY: szState = "busy"; szCode = "shared_busy"; eStatus = EHTTP_STATUS::_409; break;
		case SharedBulkResult_e::CLOSING: szState = "closing"; szCode = "shared_closing"; eStatus = EHTTP_STATUS::_409; break;
		case SharedBulkResult_e::NO_POOL: szState = "no_pool"; szCode = "shared_no_pool"; eStatus = EHTTP_STATUS::_409; break;
		case SharedBulkResult_e::PRECONDITION: szState = "rejected"; szCode = "shared_precondition"; eStatus = eRejected; break;
		case SharedBulkResult_e::FAILED_INPUT: eStatus = EHTTP_STATUS::_400; break;
		case SharedBulkResult_e::FAILED_ALREADY: eStatus = EHTTP_STATUS::_409; break;
		case SharedBulkResult_e::FAILED: break;
		}

		JsonObj_c tRoot;
		JsonObj_c tItems ( true );
		tRoot.AddItem ( "items", tItems );
		tRoot.AddInt ( "current_line", iCurLine );
		tRoot.AddInt ( "skipped_lines", bResult ? 0 : iCurLine );
		tRoot.AddBool ( "errors", !bResult );
		tRoot.AddStr ( "error", bResult ? "" : m_sError.cstr() );
		tRoot.AddStr ( "error_code", bResult ? "" : szCode );
		tRoot.AddStr ( "shared_state", szState );
		BuildReply ( tRoot.AsString(), bResult ? EHTTP_STATUS::_200 : eStatus );
		return bResult;
	}

	static bool IsShared ( const OptionsHash_t & tOptions )
	{
		if ( tOptions.Exists ( "shared" ) || tOptions.Exists ( "shared_join" ) )
			return true;

		const CSphString * pTable = tOptions ( "bulk_import" );
		if ( !pTable )
			return false;

		CSphString sTable = *pTable;
		sTable.ToLower();
		return AsShard ( GetDistr ( sTable ).Ptr() )!=nullptr;
	}

	static bool IsGroupOpen ( const BulkTxnState_t & tTxnState )
	{
		return tTxnState.HasIndex()
			&& ( session::IsInTrans() || session::Info().GetClientSession()->m_tIndexerRtBulk.IsEnabled() );
	}

	bool FinishBulk ( JsonObj_c & tResults, bool bResult, int iCurLine, int iLastTxStartLine, EHTTP_STATUS eStatus = EHTTP_STATUS::_200 )
	{
		JsonObj_c tRoot;
		tRoot.AddItem ( "items", tResults );
		tRoot.AddInt ( "current_line", iCurLine );
		tRoot.AddInt ( "skipped_lines", iCurLine - iLastTxStartLine );
		tRoot.AddBool ( "errors", !bResult );
		tRoot.AddStr ( "error", m_sError.IsEmpty() ? "" : m_sError );
		if ( eStatus == EHTTP_STATUS::_200 && !bResult )
			eStatus = EHTTP_STATUS::_500;
		BuildReply ( tRoot.AsString(), eStatus );
		HTTPINFO << "inserted  " << iCurLine;
		return bResult;
	}

	static void AddBulkResult ( JsonObj_c & tResults, const char * szStmt, JsonObj_c & tResult )
	{
		JsonObj_c tItem;
		tItem.AddItem ( szStmt, tResult );
		tResults.AddItem ( tItem );
	}

	static bool IsShardTxn ( const CSphString & sIndex )
	{
		auto pDist = GetDistr ( sIndex );
		return AsShard ( pDist.Ptr() )!=nullptr;
	}

	static bool NeedShardBreak ( const BulkTxnState_t & tTxnState, const SqlStmt_t & tStmt, bool bStmtShard )
	{
		const bool bShardUpdateStmt = bStmtShard && tStmt.m_eStmt==STMT_UPDATE;
		return session::IsInTrans()
			&& tTxnState.m_bIsShard
			&& tTxnState.m_sIndex==tStmt.m_sIndex
			&& ( bShardUpdateStmt
				|| ( ( tStmt.m_eStmt==STMT_INSERT || tStmt.m_eStmt==STMT_REPLACE )
					&& tTxnState.m_eShardWriteStmt!=STMT_DUMMY
					&& tTxnState.m_eShardWriteStmt!=tStmt.m_eStmt ) );
	}

	bool CommitBulkTxn ( BulkTxnState_t & tTxnState, DocID_t & tDocId, JsonObj_c & tResult, JsonObj_c & tResults, int & iLastTxStartLine, int iCommittedThroughLine )
	{
		assert ( tTxnState.HasIndex() );
		GlobalCrashQueryGetRef().m_dQuery = S2B ( FROMS ( "bulk commit" ) ); // not the line that triggered the commit
		bool bResult = ProcessCommitRollback ( FromStr ( tTxnState.m_sIndex ), tDocId, tResult, m_sError );
		AddBulkResult ( tResults, "bulk", tResult );
		if ( bResult )
		{
			tTxnState.Reset();
			iLastTxStartLine = iCommittedThroughLine;
		}

		return bResult;
	}

	void RollbackBulkTxn ( BulkTxnState_t & tTxnState ) const
	{
		if ( IsGroupOpen ( tTxnState ) )
			ProcessRollback ( FromStr ( tTxnState.m_sIndex ) );

		session::SetInTrans ( false );
		tTxnState.Reset();
	}

	bool CheckNDJson()
	{
		if ( !m_tOptions.Exists ( "content-type" ) )
		{
			ReportError ( "Content-Type must be set", HttpErrorType_e::Parse, EHTTP_STATUS::_400 );
			return false;
		}

		auto sContentType = m_tOptions["content-type"].ToLower();
		auto dParts = sphSplit ( sContentType.cstr(), ";" );
		if ( dParts.IsEmpty() || dParts[0] != "application/x-ndjson" )
		{
			ReportError ( "Content-Type must be application/x-ndjson", HttpErrorType_e::Parse, EHTTP_STATUS::_400 );
			return false;
		}

		return true;
	}
};

class HttpHandlerPQ_c final : public HttpHandler_c, public HttpOptionTrait_t
{
	Str_t m_sQuery;
public:
	HttpHandlerPQ_c ( Str_t sQuery, const OptionsHash_t & tOptions )
		: HttpOptionTrait_t ( tOptions )
		, m_sQuery ( sQuery )
	{}

	bool Process () final;

private:
	// FIXME!!! handle replication for InsertOrReplaceQuery and Delete
	bool DoCallPQ ( const CSphString & sIndex, const JsonObj_c & tPercolate, bool bVerbose );
	bool InsertOrReplaceQuery ( const CSphString& sIndex, const JsonObj_c& tJsonQuery, const JsonObj_c& tRoot, CSphString* pUID, bool bReplace );
	bool ListQueries ( const CSphString & sIndex );
	bool Delete ( const CSphString & sIndex, const JsonObj_c & tRoot );
};

enum class BulkDocid_e : BYTE
{
	NONE,
	NUMERIC,
	STRING
};


struct BulkDoc_t
{
	CSphString m_sAction;
	CSphString m_sIndex;
	DocID_t m_tDocid { 0 };
	CSphString m_sDocid;
	BulkDocid_e m_eDocid { BulkDocid_e::NONE };
	CSphString m_sKibanaId;	///< "_id" of a saved object, which is never a number
	Str_t m_tDocLine;
};

struct BulkTnx_t
{
	int m_iFrom { -1 };
	int m_iCount { 0 };
};


class HttpHandlerEsBulk_c : public HttpCompatBaseHandler_c, public HttpJsonUpdateTraits_c, public HttpJsonTxnTraits_c
{
public:
	HttpHandlerEsBulk_c ( Str_t sBody, int iReqType, const SmallStringHash_T<CSphString> & hOpts )
		: HttpCompatBaseHandler_c ( sBody, iReqType, hOpts )
		, HttpJsonUpdateTraits_c ( ResultSetFormat_e::ES )
		, HttpJsonTxnTraits_c ( ResultSetFormat_e::ES )
	{}

	bool Process () override;

private:
	bool ProcessTnx ( const VecTraits_T<BulkTnx_t> & dTnx, VecTraits_T<BulkDoc_t> & dDocs, const SmallStringHash_T<AutoSchema_c> & hCreated, const SmallStringHash_T<CSphString> & hCreateErrors, StrVec_t & dItems );
	void CreateMissingTables ( VecTraits_T<BulkDoc_t> & dDocs, SmallStringHash_T<AutoSchema_c> & hCreated, SmallStringHash_T<CSphString> & hCreateErrors );
	bool Validate();
	void ReportLogError ( const char * sError, HttpErrorType_e eType , EHTTP_STATUS eStatus, bool bLogOnly );
};

class HttpTokenHandler_c final: public HttpHandler_c, public HttpOptionTrait_t
{
public:
	explicit HttpTokenHandler_c ( const OptionsHash_t & tOptions );
	bool Process () final;
};

class HttpMetricsHandler_c final : public HttpHandler_c
{
public:
	bool Process () final
	{
		TRACE_CONN ( "conn", "HttpMetricsHandler_c::Process" );

		// the same permission as SHOW STATUS needs
		CSphString sError;
		if ( IsAuthEnabled() && !CheckPermsOrBackup ( session::GetUser(), AuthAction_e::SCHEMA, "", true, sError ) )
		{
			ReportError ( sError.cstr(), EHTTP_STATUS::_403 );
			return false;
		}

		StringBuilder_c sMetrics;
		BuildMetrics ( sMetrics );

		HttpReplyTrait_t tReply { EHTTP_STATUS::_200, (Str_t)sMetrics };
		tReply.m_sContentType = "text/plain";
		tReply.m_bSendHeaders = m_bNeedHttpResponse;
		ReplyBuf ( tReply, m_dData );
		return true;
	}
};

static std::unique_ptr<HttpHandler_c> CreateHttpHandler ( EHTTP_ENDPOINT eEndpoint, CharStream_c & tSource, Str_t & sQuery, OptionsHash_t & tOptions,
	http_method eRequestType, bool bCompressed, std::unique_ptr<CharStream_c> & pDecodedSource )
{
	const CSphString * pOption = nullptr;
	sQuery = dEmptyStr;

	auto SetQuery = [&sQuery] ( Str_t&& sData ) {
		auto& tCrashQuery = GlobalCrashQueryGetRef();
		tCrashQuery.m_dQuery = { (const BYTE*)sData.first, sData.second };
		sQuery = sData;
	};

	// SPH_HTTP_ENDPOINT_SQL SPH_HTTP_ENDPOINT_CLI SPH_HTTP_ENDPOINT_CLI_JSON these endpoints url-encoded, all others are plain json, and we don't want to waste time pre-parsing them
	if ( eEndpoint== EHTTP_ENDPOINT::SQL || eEndpoint== EHTTP_ENDPOINT::CLI || eEndpoint== EHTTP_ENDPOINT::CLI_JSON )
	{
		auto sWholeData = tSource.ReadAll();
		if ( tSource.GetError() )
			return nullptr;
		if ( eEndpoint == EHTTP_ENDPOINT::SQL )
		{
			const std::array<Str_t, 3> sQueries { FROMS ( "query=" ), FROMS ( "mode=raw&query=" ), FROMS ( "raw_response=true&query=" ) };
			if ( std::any_of ( sQueries.cbegin(), sQueries.cend(), [&sWholeData] ( const Str_t& S ) { return sWholeData.second >= S.second && 0 == memcmp ( sWholeData.first, S.first, S.second ); } ) )
			{
				DecodeAndStoreRawQuery ( tOptions, sWholeData );
				HttpRequestParser_c::ParseList ( sWholeData, tOptions );
			} else
			{
				StoreRawQuery ( tOptions, { sWholeData } );
				tOptions.Add ( sWholeData, "query" );
			}
		} else
			StoreRawQuery ( tOptions, { sWholeData } );
	}

	switch ( eEndpoint )
	{
	case EHTTP_ENDPOINT::SQL:
		{
			bool bRawMode = false;
			pOption = tOptions ( "mode" );
			if ( pOption )
				bRawMode = *pOption == "raw";
			else
			{
				pOption = tOptions ( "raw_response" );
				if ( pOption )
					bRawMode = *pOption == "true";
			}

			if ( bRawMode )
			{
				auto pQuery = tOptions ( "query" );
				if ( pQuery )
					SetQuery ( FromStr ( *pQuery ) );
				return std::make_unique<HttpRawSqlHandler_c> ( sQuery, tOptions ); // non-json
			}
			else
			{
				pOption = tOptions ( "raw_query" );
				if ( pOption )
					SetQuery ( FromStr (*pOption) );

				return std::make_unique<HttpSearchHandler_SQL_c> ( tOptions ); // non-json
			}
		}

	case EHTTP_ENDPOINT::CLI:
	case EHTTP_ENDPOINT::CLI_JSON:
		{
			pOption = tOptions ( "raw_query" );
			auto tQuery = pOption ? FromStr ( *pOption ) : dEmptyStr;
			const bool bCliTable = eEndpoint==EHTTP_ENDPOINT::CLI;

			// clients of /cli may send the query as they do to /sql
			constexpr Str_t sQueryHead { FROMS ( "query=" ) };
			if ( bCliTable && tQuery.second>=sQueryHead.second && !memcmp ( tQuery.first, sQueryHead.first, sQueryHead.second ) )
				tQuery = { tQuery.first+sQueryHead.second, tQuery.second-sQueryHead.second };

			SetQuery ( std::move ( tQuery ) );
			return std::make_unique<HttpRawSqlHandler_c> ( sQuery, tOptions, bCliTable ); // text table or non-json
		}

	case EHTTP_ENDPOINT::JSON_SEARCH:
		SetQuery ( tSource.ReadAll() );
		if ( tSource.GetError() )
			return nullptr;
		return std::make_unique<HttpHandler_JsonSearch_c> ( sQuery, tOptions ); // json

	case EHTTP_ENDPOINT::AUTOCOMPLETE:
		SetQuery ( tSource.ReadAll() );
		if ( tSource.GetError() )
			return nullptr;
		return std::make_unique<HttpHandler_Autocomplete_c> ( sQuery, tOptions ); // json

	case EHTTP_ENDPOINT::JSON_INDEX:
	case EHTTP_ENDPOINT::JSON_CREATE:
	case EHTTP_ENDPOINT::JSON_INSERT:
	case EHTTP_ENDPOINT::JSON_REPLACE:
		SetQuery ( tSource.ReadAll() );
		if ( tSource.GetError() )
			return nullptr;
		else
			return std::make_unique<HttpHandler_JsonInsert_c> ( sQuery, eEndpoint==EHTTP_ENDPOINT::JSON_INDEX || eEndpoint==EHTTP_ENDPOINT::JSON_REPLACE ); // json

	case EHTTP_ENDPOINT::JSON_UPDATE:
		SetQuery ( tSource.ReadAll() );
		if ( tSource.GetError() )
			return nullptr;
		else
			return std::make_unique<HttpHandler_JsonUpdate_c> ( sQuery, tOptions ); // json

	case EHTTP_ENDPOINT::JSON_DELETE:
		SetQuery ( tSource.ReadAll() );
		if ( tSource.GetError() )
			return nullptr;
		else
			return std::make_unique<HttpHandler_JsonDelete_c> ( sQuery, tOptions ); // json

	case EHTTP_ENDPOINT::JSON_BULK:
		if ( bCompressed )
		{
			// Decode and validate the complete gzip entity before streaming decoded NDJSON lines into /bulk.
			SetQuery ( tSource.ReadAll() );
			if ( tSource.GetError() )
				return std::make_unique<HttpHandler_JsonBulk_c> ( tSource, tOptions ); // json

			pDecodedSource = std::make_unique<BlobStream_c> ( sQuery );
			return std::make_unique<HttpHandler_JsonBulk_c> ( *pDecodedSource, tOptions ); // json
		}
		else
			return std::make_unique<HttpHandler_JsonBulk_c> ( tSource, tOptions ); // json

	case EHTTP_ENDPOINT::PQ:
		SetQuery ( tSource.ReadAll() );
		if ( tSource.GetError() )
			return nullptr;
		else
			return std::make_unique<HttpHandlerPQ_c> ( sQuery, tOptions ); // json

	case EHTTP_ENDPOINT::ES_BULK:
		SetQuery ( tSource.ReadAll() );
		if ( tSource.GetError() )
			return nullptr;
		else
			return std::make_unique<HttpHandlerEsBulk_c> ( sQuery, eRequestType, tOptions );

	case EHTTP_ENDPOINT::TOKEN:
		return std::make_unique<HttpTokenHandler_c> ( tOptions );

	case EHTTP_ENDPOINT::METRICS:
		// the body is not used, but what is left of it would be read as the next request
		tSource.ReadAll();
		if ( tSource.GetError() )
			return nullptr;
		return std::make_unique<HttpMetricsHandler_c>();

	case EHTTP_ENDPOINT::TOTAL:
		SetQuery ( tSource.ReadAll() );
		if ( tSource.GetError() )
			return nullptr;
		else
			return CreateCompatHandler ( sQuery, eRequestType, tOptions );

	default:
		break;
	}

	return nullptr;
}

bool IsJsonNestedTooDeep ( Str_t sBody, int iMaxDepth )
{
	int iDepth = 0;
	bool bString = false;
	for ( int i=0; i<sBody.second; ++i )
	{
		const char c = sBody.first[i];
		if ( bString )
		{
			if ( c=='\\' )
				++i;
			else
				bString = ( c!='"' );
		} else if ( c=='"' )
			bString = true;
		else if ( c=='[' || c=='{' )
		{
			if ( ++iDepth>iMaxDepth )
				return true;
		} else if ( c==']' || c=='}' )
			--iDepth;
	}

	return false;
}

CSphString JsonNestingError()
{
	CSphString sError;
	sError.SetSprintf ( "request body is nested deeper than %d levels", MAX_JSON_NESTING );
	return sError;
}

HttpProcessResult_t ProcessHttpQuery ( CharStream_c & tSource, Str_t & sSrcQuery, OptionsHash_t & hOptions, CSphVector<BYTE> & dResult, bool bNeedHttpResponse, http_method eRequestType, bool bSkipAuth, bool bCompressed )
{
	TRACE_CONN ( "conn", "ProcessHttpQuery" );
	auto & tCrashQuery = GlobalCrashQueryGetRef();
	tCrashQuery.m_eType = QUERY_JSON;
	tCrashQuery.m_dQuery = {};
	tCrashQuery.m_dIndex = {};

	HttpProcessResult_t tRes;

	const CSphString * pEndpoint = hOptions ( "endpoint" );
	if ( !pEndpoint )
	{
		tRes.m_eReplyHttpCode = EHTTP_STATUS::_400;
		tRes.m_sError = "missing HTTP endpoint";
		tRes.m_bSkipBuddy = true;
		sphHttpErrorReply ( dResult, tRes.m_eReplyHttpCode, tRes.m_sError.cstr() );
		return tRes;
	}
	const CSphString & sEndpoint = *pEndpoint;
	tRes.m_eEndpoint = StrToHttpEndpoint ( sEndpoint );
	if ( IsLogManagementEnabled() && tRes.m_eEndpoint==EHTTP_ENDPOINT::TOTAL && sEndpoint.Ends ( "/_bulk" ) )
		tRes.m_eEndpoint = EHTTP_ENDPOINT::ES_BULK;
	CSphString sUser;
	if ( !bSkipAuth && !CheckAuth ( hOptions, tRes, dResult, sUser ) )
		return tRes;

	// should set client user to pass it further into distributed index
	session::SetUser ( sUser );
	session::GetClientSession()->m_bSkipBuddy = false; // the connection may be reused

	// Keeps the decoded /bulk blob stream alive while the handler reads it.
	std::unique_ptr<CharStream_c> pDecodedSource;
	std::unique_ptr<HttpHandler_c> pHandler = CreateHttpHandler ( tRes.m_eEndpoint, tSource, sSrcQuery, hOptions, eRequestType, bCompressed, pDecodedSource );
	if ( !pHandler )
	{
		if ( tRes.m_eEndpoint == EHTTP_ENDPOINT::INDEX )
		{
			HttpHandlerIndexPage ( dResult );
		} else
		{
			DumpHttp ( eRequestType, sEndpoint, tSource.ReadAll() );
			tRes.m_eReplyHttpCode = EHTTP_STATUS::_501;
			if ( tSource.GetError() )
			{
				tRes.m_sError = tSource.GetErrorMessage();
				if ( tRes.m_sError.Begins ( "length out of bounds" ) )
					tRes.m_eReplyHttpCode = EHTTP_STATUS::_413;
				else
					tRes.m_eReplyHttpCode = tSource.GetErrorCode();
			} else
			{
				tRes.m_sError.SetSprintf ( "/%s - unsupported endpoint", sEndpoint.cstr() );
			}
			sphHttpErrorReply ( dResult, tRes.m_eReplyHttpCode, tRes.m_sError.cstr() );
		}
		return tRes;
	}
	pHandler->SetErrorFormat ( bNeedHttpResponse );
	const bool bJsonEndpoint = [&] {
		switch ( tRes.m_eEndpoint )
		{
		case EHTTP_ENDPOINT::INDEX:
		case EHTTP_ENDPOINT::SQL:
		case EHTTP_ENDPOINT::CLI:
		case EHTTP_ENDPOINT::CLI_JSON:
		case EHTTP_ENDPOINT::TOKEN:
		case EHTTP_ENDPOINT::METRICS:
			return false;
		default:
			return true;
		}
	} ();

	if ( tRes.m_eEndpoint==EHTTP_ENDPOINT::TOTAL && IsJsonNestedTooDeep ( sSrcQuery, MAX_JSON_NESTING ) )
	{
		tRes.m_eReplyHttpCode = EHTTP_STATUS::_400;
		tRes.m_sError = JsonNestingError();
		tRes.m_bSkipBuddy = true;
		sphHttpErrorReply ( dResult, tRes.m_eReplyHttpCode, tRes.m_sError.cstr() );
		return tRes;
	}

	const int iRequiredStack = bJsonEndpoint ? CJSON_STACK_SIZE : -1;
	tRes.m_bOk = Threads::Coro::ContinueBool ( iRequiredStack, [&pHandler] { return pHandler->Process(); } );
	tRes.m_sError = pHandler->GetError();
	tRes.m_eReplyHttpCode = pHandler->GetStatusCode();
	// error with status code 403 Forbidden should not route into buddy
	// bulk can not be procesed by buddy due to buddy unsupported Transfer-Encoding: chunked
	// Buddy has no plugin for the endpoints of Elasticsearch any more
	tRes.m_bSkipBuddy = ( tRes.m_eReplyHttpCode==EHTTP_STATUS::_403 || tRes.m_eEndpoint==EHTTP_ENDPOINT::JSON_BULK
		|| tRes.m_eEndpoint==EHTTP_ENDPOINT::ES_BULK || tRes.m_eEndpoint==EHTTP_ENDPOINT::TOTAL
		|| session::GetClientSession()->m_bSkipBuddy );
	dResult = std::move ( pHandler->GetResult() );

	return tRes;
}

/// json command over API
void ProcessHttpJsonQuery ( const CSphString & sQuery, OptionsHash_t & hOptions, CSphVector<BYTE> & dResult )
{
	http_method eReqType = HTTP_POST;

	BlobStream_c tQuery ( sQuery );
	Str_t sSrcQuery;
	// no need to issue authentification as it checked at the API interface
	HttpProcessResult_t tRes = ProcessHttpQuery ( tQuery, sSrcQuery, hOptions, dResult, false, eReqType, true, false );
	ProcessHttpQueryBuddy ( tRes, sSrcQuery, hOptions, dResult, false, eReqType );
}

static bool IsCompressed ( const OptionsHash_t & hOptions )
{
	const CSphString * pEncoding = hOptions ( "content-encoding" );
	if ( !pEncoding )
		return false;

	return ( *pEncoding=="gzip" );
}

bool HttpRequestParser_c::ProcessClientHttp ( AsyncNetInputBuffer_c& tIn, CSphVector<BYTE>& dResult )
{
	assert ( !m_szError );
	std::unique_ptr<CharStream_c> pSource;
	bool bCompressed = IsCompressed ( m_hOptions );

	if ( m_tParser.flags & F_CHUNKED )
	{
		pSource = std::make_unique<ChunkedSocketStream_c> ( &tIn, &m_tParser, m_bBodyDone, std::move ( m_dParsedBodies ), m_iLastParsed );
	} else
	{
		// for non-chunked - need to throw out beginning of the packet (with header). Only body rest in the buffer.
		tIn.PopTail ( m_iLastParsed - ParsedBodyLength() );
		int iFullLength = ParsedBodyLength() + ( (int)m_tParser.content_length > 0 ? (int)m_tParser.content_length : 0 );
		pSource = std::make_unique<RawSocketStream_c> ( &tIn, iFullLength, bCompressed );
	}

	EHTTP_ENDPOINT eEndpoint = StrToHttpEndpoint ( m_sEndpoint );
	if ( IsLogManagementEnabled() && eEndpoint==EHTTP_ENDPOINT::TOTAL && m_sEndpoint.Ends ( "_bulk" ) )
		eEndpoint = EHTTP_ENDPOINT::ES_BULK;

	HttpProcessResult_t tRes;
	tRes.m_eEndpoint = eEndpoint;
	Str_t sSrcQuery;

	if ( bCompressed && !HasGzip() )
	{
		// 14.11 Content-Encoding
		// If the content-coding of an entity in a request message is not acceptable to the origin server, the server SHOULD respond with a status code of 415 (Unsupported Media Type)
		tRes.m_eReplyHttpCode = EHTTP_STATUS::_415;
		tRes.m_bOk = false;
		tRes.m_sError = "gzip error: unpack is not supported, rebuild with zlib";
		sphHttpErrorReply ( dResult, tRes.m_eReplyHttpCode, tRes.m_sError.cstr() );

	} else if ( bCompressed && ( m_tParser.flags & F_CHUNKED ) )
	{
		tRes.m_eReplyHttpCode = EHTTP_STATUS::_415;
		tRes.m_bOk = false;
		tRes.m_sError = "can not process chunked transfer-coding along with gzip";
		sphHttpErrorReply ( dResult, tRes.m_eReplyHttpCode, tRes.m_sError.cstr() );

	} else
	{
		tRes = ProcessHttpQuery ( *pSource, sSrcQuery, m_hOptions, dResult, true, m_eType, false, bCompressed );
	}

	return ProcessHttpQueryBuddy ( tRes, sSrcQuery, m_hOptions, dResult, true, m_eType );
}

void sphHttpErrorReply ( CSphVector<BYTE> & dData, EHTTP_STATUS eCode, const char * szError )
{
	JsonObj_c tErr;
	tErr.AddStr ( "error", szError );
	CSphString sJsonError = tErr.AsString();

	HttpReplyTrait_t tReply { eCode, FromStr ( sJsonError ) };
	HttpBuildReply ( tReply, dData );
}

void sphHttpErrorReply ( CSphVector<BYTE> & dData, EHTTP_STATUS eCode, const char * sError, const char * sHeaderField )
{
	JsonObj_c tErr;
	tErr.AddStr ( "error", sError );
	CSphString sJsonError = tErr.AsString();

	HttpBuildReply ( dData, eCode, FromStr ( sJsonError ), sHeaderField );
}

static void EncodePercolateMatchResult ( const PercolateMatchResult_t & tRes, const CSphFixedVector<int64_t> & dDocids,	const CSphString & sIndex, JsonEscapedBuilder & tOut )
{
	ScopedComma_c sRootBlock ( tOut, ",", "{", "}" );

	// column names
	tOut.Sprintf ( R"("took":%d,"timed_out":false)", ( int ) ( tRes.m_tmTotal / 1000 ));

	// hits {
	ScopedComma_c sHitsBlock ( tOut, ",", R"("hits":{)", "}");
	tOut.Sprintf ( R"("total":%d,"max_score":1)", tRes.m_dQueryDesc.GetLength()); // FIXME!!! track and provide weight
	if ( tRes.m_bVerbose )
		tOut.Sprintf ( R"("early_out_queries":%d,"matched_queries":%d,"matched_docs":%d,"only_terms_queries":%d,"total_queries":%d)",
			tRes.m_iEarlyOutQueries, tRes.m_iQueriesMatched, tRes.m_iDocsMatched, tRes.m_iOnlyTerms, tRes.m_iTotalQueries );

	// documents
	tOut.StartBlock ( ",", R"("hits":[)", "]");

	int iDocOff = 0;
	for ( const auto& tDesc : tRes.m_dQueryDesc )
	{
		ScopedComma_c sQueryComma ( tOut, ",","{"," }");
		tOut.Sprintf ( R"("table":"%s","_type":"doc","_id":%U,"_score":1)", sIndex.cstr(), tDesc.m_iQUID );
		{
			ScopedComma_c sBrackets ( tOut, ",", R"("_source":{)", "}");
			if ( !tDesc.m_bQL )
			{
				tOut.Sprintf ( R"("query":%s)", tDesc.m_sQuery.cstr() );
			} else
			{
				ScopedComma_c sBrackets ( tOut, nullptr, R"("query": {"ql":)", "}");
				tOut.AppendEscapedWithComma ( tDesc.m_sQuery.cstr() );
			}
			if ( !tDesc.m_sTags.IsEmpty() )
				tOut.Sprintf ( R"("tags":"%s")", tDesc.m_sTags.cstr() );
		}

		// document count + document id(s)
		if ( tRes.m_bGetDocs )
		{
			ScopedComma_c sFields ( tOut, ",",R"("fields":{"_percolator_document_slot": [)", "] }");
			int iDocs = tRes.m_dDocs[iDocOff];
			for ( int iDoc = 1; iDoc<=iDocs; ++iDoc )
			{
				auto iRow = tRes.m_dDocs[iDocOff + iDoc];
				tOut.Sprintf ("%l", DocID_t ( dDocids.IsEmpty () ? iRow : dDocids[iRow] ) );
			}
			iDocOff += iDocs + 1;
		}
	}

	tOut.FinishBlock ( false ); // hits[]
	// all the rest blocks (root, hits) will be auto-closed here.
}


bool HttpHandlerPQ_c::DoCallPQ ( const CSphString & sIndex, const JsonObj_c & tPercolate, bool bVerbose )
{
	CSphString sWarning, sTmp;
	BlobVec_t dDocs;

	// single document
	JsonObj_c tJsonDoc = tPercolate.GetObjItem ( "document", sTmp );
	if ( tJsonDoc )
	{
		auto & tDoc = dDocs.Add();
		if ( !bson::JsonObjToBson ( tJsonDoc, tDoc, g_bJsonAutoconvNumbers, g_bJsonKeynamesToLowercase ) )
		{
			ReportError ( "Bad cjson", EHTTP_STATUS::_400 );
			return false;
		}
	}

	// multiple documents
	JsonObj_c tJsonDocs = tPercolate.GetArrayItem ( "documents", m_sError, true );
	if ( !m_sError.IsEmpty() )
	{
		ReportError ( EHTTP_STATUS::_400 );
		return false;
	}

	for ( auto i : tJsonDocs )
	{
		auto & tDoc = dDocs.Add();
		if ( !bson::JsonObjToBson ( i, tDoc, g_bJsonAutoconvNumbers, g_bJsonKeynamesToLowercase ) )
		{
			ReportError ( "Bad cjson", EHTTP_STATUS::_400 );
			return false;
		}
	}

	if ( dDocs.IsEmpty() )
	{
		ReportError ( "no documents found", EHTTP_STATUS::_400 );
		return false;
	}

	PercolateOptions_t tOpts;
	tOpts.m_sIndex = sIndex;
	tOpts.m_bGetDocs = true;
	tOpts.m_bVerbose = bVerbose;
	tOpts.m_bGetQuery = true;
	// fixme! id alias here is 'id' or 'uid'. Process it!

	CSphSessionAccum tAcc;
	CPqResult tResult;
	tResult.m_dResult.m_bGetFilters = false;

	PercolateMatchDocuments ( dDocs, tOpts, tAcc, tResult );

	JsonEscapedBuilder sRes;
	EncodePercolateMatchResult ( tResult.m_dResult, tResult.m_dDocids, sIndex, sRes );
	BuildReply ( sRes, EHTTP_STATUS::_200 );

	return true;
}


static void EncodePercolateQueryResult ( bool bReplace, const CSphString & sIndex, int64_t iID, StringBuilder_c & tOut )
{
	if ( bReplace )
		tOut.Sprintf (R"({"table":"%s","type":"doc","_id":"%U","result":"updated","forced_refresh":true})", sIndex.cstr(), iID);
	else
		tOut.Sprintf ( R"({"table":"%s","type":"doc","_id":"%U","result":"created"})", sIndex.cstr (), iID );
}


bool HttpHandlerPQ_c::InsertOrReplaceQuery ( const CSphString & sIndex, const JsonObj_c & tJsonQuery, const JsonObj_c & tRoot, CSphString * pUID, bool bReplace )
{
	CSphString sTmp, sWarning;

	bool bQueryQL = true;
	CSphQuery tQuery;
	const char * sQuery = nullptr;
	JsonObj_c tQueryQL = tJsonQuery.GetStrItem ( "ql", sTmp );
	if ( tQueryQL )
		sQuery = tQueryQL.SzVal();
	else
	{
		bQueryQL = false;
		if ( !ParseJsonQueryFilters ( tJsonQuery, tQuery, m_sError, sWarning ) )
		{
			ReportError ( EHTTP_STATUS::_400 );
			return false;
		}

		if ( NonEmptyQuery ( tJsonQuery ) )
			sQuery = tQuery.m_sQuery.cstr();
	}

	if ( !sQuery || *sQuery=='\0' )
	{
		ReportError ( "no query found", EHTTP_STATUS::_400 );
		return false;
	}

	int64_t iID = 0;
	if ( pUID && !pUID->IsEmpty() )
		iID = strtoll ( pUID->cstr(), nullptr, 10 );

	JsonObj_c tTagsArray = tRoot.GetArrayItem ( "tags", m_sError, true );
	if ( !m_sError.IsEmpty() )
	{
		ReportError ( EHTTP_STATUS::_400 );
		return false;
	}

	StringBuilder_c sTags (", ");
	for ( const auto & i : tTagsArray )
		sTags << i.SzVal();

	JsonObj_c tFilters = tRoot.GetStrItem ( "filters", m_sError, true );
	if ( !m_sError.IsEmpty() )
	{
		ReportError ( EHTTP_STATUS::_400 );
		return false;
	}

	if ( tFilters && !bQueryQL && tQuery.m_dFilters.GetLength() )
	{
		ReportError ( "invalid combination of SphinxQL and query filter provided", EHTTP_STATUS::_501 );
		return false;
	}

	CSphVector<CSphFilterSettings> dFilters;
	CSphVector<FilterTreeItem_t> dFilterTree;
	if ( tFilters )
	{
		auto pServed = GetServed ( sIndex );
		if ( !CheckValid ( pServed, sIndex, IndexType_e::PERCOLATE ) )
			return false;

		RIdx_T<const PercolateIndex_i*> pIndex { pServed };

		if ( !PercolateParseFilters ( tFilters.SzVal(), SPH_COLLATION_UTF8_GENERAL_CI, pIndex->GetInternalSchema (), dFilters, dFilterTree, m_sError ) )
		{
			ReportError ( EHTTP_STATUS::_400 );
			return false;
		}
	} else
	{
		dFilters.SwapData ( tQuery.m_dFilters );
		dFilterTree.SwapData ( tQuery.m_dFilterTree );
	}

	// scope for index lock
	bool bOk = false;
	{
		auto pServed = GetServed ( sIndex );
		if ( !CheckValid ( pServed, sIndex, IndexType_e::PERCOLATE ))
			return false;

		RIdx_T<PercolateIndex_i*> pIndex { pServed };

		PercolateQueryArgs_t tArgs ( dFilters, dFilterTree );
		tArgs.m_sQuery = sQuery;
		tArgs.m_sTags = sTags.cstr();
		tArgs.m_iQUID = iID;
		tArgs.m_bReplace = bReplace;
		tArgs.m_bQL = bQueryQL;

		// add query
		auto pStored = pIndex->CreateQuery ( tArgs, m_sError );
		if ( pStored )
		{
			auto* pSession = session::GetClientSession();
			auto& tAcc = pSession->m_tAcc;
			auto* pAccum = tAcc.GetAcc( pIndex, m_sError );

			ReplicationCommand_t * pCmd = pAccum->AddCommand ( ReplCmd_e::PQUERY_ADD, sIndex );
			// refresh query's UID for reply as it might be auto-generated
			iID = pStored->m_iQUID;
			pCmd->m_pStored = std::move ( pStored );

			bOk = HandleCmdReplicate ( *pAccum );
			TlsMsg::MoveError ( m_sError );
		}
	}

	if ( !bOk )
	{
		ReportError ( EHTTP_STATUS::_500 );
	} else
	{
		StringBuilder_c sRes;
		EncodePercolateQueryResult ( bReplace, sIndex, iID, sRes );
		BuildReply ( sRes, EHTTP_STATUS::_200 );
	}

	return bOk;
}

// for now - forcibly route query as /json/search POST {"table":"<idx>"}. Later matter of deprecate/delete
bool HttpHandlerPQ_c::ListQueries ( const CSphString & sIndex )
{
	StringBuilder_c sQuery;
	sQuery.Sprintf(R"({"table":"%s"})", sIndex.scstr());
	auto pHandler = std::make_unique<HttpHandler_JsonSearch_c> ( (Str_t)sQuery, m_tOptions ) ;
	if ( !pHandler )
		return false;

	pHandler->SetErrorFormat (m_bNeedHttpResponse);
	pHandler->Process ();
	m_dData = std::move ( pHandler->GetResult ());
	return true;
}

bool HttpHandlerPQ_c::Delete ( const CSphString & sIndex, const JsonObj_c & tRoot )
{
	auto* pSession = session::GetClientSession();
	auto& tAcc = pSession->m_tAcc;
	auto* pAccum = tAcc.GetAcc ();

	ReplicationCommand_t * pCmd = pAccum->AddCommand ( ReplCmd_e::PQUERY_DELETE, sIndex );

	JsonObj_c tTagsArray = tRoot.GetArrayItem ( "tags", m_sError, true );
	if ( !m_sError.IsEmpty() )
	{
		ReportError ( EHTTP_STATUS::_400 );
		return false;
	}

	StringBuilder_c sTags ( ", " );
	for ( const auto & i : tTagsArray )
		sTags << i.SzVal();

	JsonObj_c tUidsArray = tRoot.GetArrayItem ( "id", m_sError, true );
	if ( !m_sError.IsEmpty() )
	{
		ReportError ( EHTTP_STATUS::_400 );
		return false;
	}

	for ( const auto & i : tUidsArray )
		pCmd->m_dDeleteQueries.Add ( i.IntVal() );

	if ( !sTags.GetLength() && !pCmd->m_dDeleteQueries.GetLength() )
	{
		ReportError ( "no tags or id field arrays found", EHTTP_STATUS::_400 );
		return false;
	}

	pCmd->m_sDeleteTags = sTags.cstr();
	uint64_t tmStart = sphMicroTimer();

	int iDeleted = 0;
	bool bOk = HandleCmdReplicateDelete ( *pAccum, iDeleted );
	TlsMsg::MoveError ( m_sError );

	uint64_t tmTotal = sphMicroTimer() - tmStart;

	if ( !bOk )
	{
		FormatError ( EHTTP_STATUS::_400, "%s", m_sError.cstr() );
		return false;
	}

	StringBuilder_c tOut;
	tOut.Sprintf (R"({"took":%d,"timed_out":false,"deleted":%d,"total":%d,"failures":[]})",
		( int ) ( tmTotal / 1000 ), iDeleted, iDeleted );
	BuildReply ( tOut, EHTTP_STATUS::_200 );

	return true;
}

bool HttpHandlerPQ_c::Process()
{
	TRACE_CONN ( "conn", "HttpHandlerPQ_c::Process" );
	CSphString * sEndpoint = m_tOptions ( "endpoint" );
	if ( !sEndpoint || sEndpoint->IsEmpty() )
	{
		FormatError ( EHTTP_STATUS::_400, "invalid empty endpoint, should be pq/index_name/operation");
		return false;
	}

	assert ( sEndpoint->Begins ( "json/pq/" ) || sEndpoint->Begins ( "pq/" ) );
	const char * sEndpointMethod = sEndpoint->cstr() + sizeof("pq/") - 1;
	if ( sEndpoint->Begins ( "json/pq/" ) )
		sEndpointMethod = sEndpoint->cstr() + sizeof("json/pq/") - 1;

	StrVec_t dPoints;
	sphSplit ( dPoints, sEndpointMethod, "/" );
	if ( dPoints.GetLength()<2 )
	{
		FormatError ( EHTTP_STATUS::_400, "invalid endpoint '%s', should be pq/index_name/operation", sEndpoint->scstr() );
		return false;
	}

	const CSphString & sIndex = dPoints[0];
	const CSphString & sOp = dPoints[1];
	CSphString * pUID = nullptr;
	if ( dPoints.GetLength()>2 )
		pUID = dPoints.Begin() + 2;

	enum class PercolateOp_e
	{
		UNKNOWN,
		ADD,
		DEL,
		SEARCH
	} eOp = PercolateOp_e::UNKNOWN;

	if ( sOp=="_delete_by_query" )
		eOp = PercolateOp_e::DEL;
	else if ( sOp=="doc" )
		eOp = PercolateOp_e::ADD;
	else if ( sOp=="search" )
		eOp = PercolateOp_e::SEARCH;

	if ( IsEmpty ( m_sQuery ) )
	{
		if ( !HttpCheckPerms ( session::GetUser(), AuthAction_e::READ, sIndex, m_eHttpCode, m_sError, m_dData ) )
			return false;

		return ListQueries ( sIndex );
	}

	const JsonObj_c tRoot ( m_sQuery );
	if ( !tRoot )
	{
		ReportError ( "bad JSON object", EHTTP_STATUS::_400 );
		return false;
	}

	if ( !tRoot.Size() )
	{
		if ( !HttpCheckPerms ( session::GetUser(), AuthAction_e::READ, sIndex, m_eHttpCode, m_sError, m_dData ) )
			return false;

		return ListQueries ( sIndex );
	}

	if ( eOp==PercolateOp_e::UNKNOWN )
	{
		m_sError.SetSprintf ( "invalid percolate operation '%s', should be one of 'search' or 'doc' or '_delete_by_query'", sOp.cstr() );
		ReportError ( EHTTP_STATUS::_400 );
		return false;
	}


	JsonObj_c tQuery = tRoot.GetObjItem ( "query", m_sError, ( eOp==PercolateOp_e::DEL ) );
	if ( !tQuery && ( eOp!=PercolateOp_e::DEL ) )
	{
		ReportError ( EHTTP_STATUS::_400 );
		return false;
	}

	JsonObj_c tPerc = ( ( eOp==PercolateOp_e::SEARCH ) ? tQuery.GetObjItem ( "percolate", m_sError ) : JsonNull );
	if ( ( eOp==PercolateOp_e::SEARCH ) && !tPerc )
	{
		ReportError ( EHTTP_STATUS::_400 );
		return false;
	}

	if ( !HttpCheckPerms ( session::GetUser(), ( eOp==PercolateOp_e::SEARCH ? AuthAction_e::READ : AuthAction_e::WRITE ), sIndex, m_eHttpCode, m_sError, m_dData ) )
		return false;

	bool bVerbose = false;
	JsonObj_c tVerbose = tRoot.GetItem ( "verbose" );
	if ( tVerbose )
	{
		if ( tVerbose.IsDbl() )
			bVerbose = tVerbose.DblVal()!=0.0;
		else if ( tVerbose.IsInt() )
			bVerbose = tVerbose.IntVal()!=0;
		else if ( tVerbose.IsBool() )
			bVerbose = tVerbose.BoolVal();
	}

	if ( eOp==PercolateOp_e::SEARCH )
		return DoCallPQ ( sIndex, tPerc, bVerbose );
	else if ( eOp==PercolateOp_e::DEL )
		return Delete ( sIndex, tRoot );
	else
	{
		bool bRefresh = false;
		CSphString * pRefresh = m_tOptions ( "refresh" );
		if ( pRefresh && !pRefresh->IsEmpty() )
		{
			if ( *pRefresh=="0" )
				bRefresh = false;
			else if ( *pRefresh=="1" )
				bRefresh = true;
		}

		return InsertOrReplaceQuery ( sIndex, tQuery, tRoot, pUID, bRefresh );
	}
}

static void SetEsBulkDocidFromString ( BulkDoc_t & tDoc, const char * szDocid );

static void SetEsBulkNumericDocid ( BulkDoc_t & tDoc, DocID_t tDocid )
{
	tDoc.m_tDocid = tDocid;
	tDoc.m_sDocid.SetSprintf ( UINT64_FMT, (uint64_t)tDocid );
	tDoc.m_eDocid = BulkDocid_e::NUMERIC;
}


// sPathIndex is the table of "/<table>/_bulk", which lines without "_index" go to
static bool ParseMetaLine ( const char * sLine, const CSphString & sPathIndex, BulkDoc_t & tDoc, CSphString & sError )
{
	JsonObj_c tLineMeta ( sLine );
	if ( !tLineMeta || !tLineMeta.IsObj() || tLineMeta.Size()!=1 )
	{
		sError = "action metadata line should contain exactly one action";
		return false;
	}

	JsonObj_c tAction = tLineMeta[0];
	if ( !tAction )
	{
		sError = "no statement found";
		return false;
	}

	tDoc.m_sAction = tAction.Name();
	if ( tDoc.m_sAction!="create" && tDoc.m_sAction!="delete" && tDoc.m_sAction!="index" && tDoc.m_sAction!="update" )
	{
		sError.SetSprintf ( "unknown action: %s", tDoc.m_sAction.cstr() );
		return false;
	}

	if ( !tAction.IsObj() )
	{
		sError.SetSprintf ( "statement %s should be an object", tDoc.m_sAction.cstr() );
		return false;
	}

	if ( !sPathIndex.IsEmpty() && !tAction.HasItem ( "_index" ) )
		tDoc.m_sIndex = sPathIndex;
	else
	{
		JsonObj_c tIndex = tAction.GetStrItem ( "_index", sError );
		if ( !tIndex )
			return false;

		tDoc.m_sIndex = tIndex.StrVal();
	}

	if ( !strchr ( tDoc.m_sIndex.cstr(), ':' ) )
		CanonicalizeIndexName ( tDoc.m_sIndex );

	JsonObj_c tId = tAction.GetItem ( "_id" );
	if ( tId )
	{
		if ( tId.IsNum() )
			SetEsBulkNumericDocid ( tDoc, tId.IntVal() );
		else if ( tId.IsStr() )
		{
			SetEsBulkDocidFromString ( tDoc, tId.SzVal() );
			if ( tDoc.m_sIndex.Begins ( ".kibana" ) )
				tDoc.m_sKibanaId = tId.StrVal();
		} else if ( tId.IsNull() )
			SetEsBulkNumericDocid ( tDoc, 0 );
		else
		{
			sError.SetSprintf ( "_id should be an int or string" );
			return false;
		}
	}

	return true;
}

static bool TryParseEsBulkNumericDocid ( const char * szDocid, DocID_t & tDocid )
{
	if ( !szDocid || !sphIsInteger ( *szDocid ) )
		return false;

	char * pEnd = nullptr;
	errno = 0;
	int64_t iDocid = strtoll ( szDocid, &pEnd, 10 );
	if ( pEnd==szDocid || *pEnd || errno==ERANGE )
		return false;

	tDocid = (DocID_t)iDocid;
	return true;
}


static void PrepareEsBulkStringDocid ( const char * szDocid, DocID_t & tDocid, CSphString & sUuidDocid )
{
	if ( TryParseEsBulkNumericDocid ( szDocid, tDocid ) )
		return;

	CSphString sUuidError;
	if ( sphPrepareUuidDocid ( szDocid, sUuidDocid, sUuidError ) )
		return;

	tDocid = GetDocID ( szDocid );
}


static void SetEsBulkDocidFromString ( BulkDoc_t & tDoc, const char * szDocid )
{
	DocID_t tDocid = 0;
	CSphString sUuidDocid;
	PrepareEsBulkStringDocid ( szDocid, tDocid, sUuidDocid );

	if ( !sUuidDocid.IsEmpty() )
	{
		tDoc.m_sDocid = sUuidDocid;
		tDoc.m_eDocid = BulkDocid_e::STRING;
		tDoc.m_tDocid = 0;
	} else
		SetEsBulkNumericDocid ( tDoc, tDocid );
}


static bool AddDocid ( SqlStmt_t & tStmt, BulkDoc_t & tDoc, CSphString & sError )
{
	int iDocidPos = tStmt.m_dInsertSchema.GetFirst ( [&] ( const CSphString & sName ) { return sName==sphGetDocidName(); } );
	if ( iDocidPos!=-1 )
	{
		SqlInsert_t & tVal = tStmt.m_dInsertValues[iDocidPos];
		if ( tVal.m_iType==SqlInsert_t::QUOTED_STRING )
		{
			DocID_t tSrcDocid = 0;
			CSphString sSrcUuidDocid;
			PrepareEsBulkStringDocid ( tVal.m_sVal.cstr(), tSrcDocid, sSrcUuidDocid );

			if ( !sSrcUuidDocid.IsEmpty() )
			{
				if ( tDoc.m_eDocid==BulkDocid_e::NUMERIC || ( tDoc.m_eDocid==BulkDocid_e::STRING && tDoc.m_sDocid!=sSrcUuidDocid ) )
				{
					sError = "id has already been specified";
					return false;
				}

				tVal.m_sVal = sSrcUuidDocid;
				if ( tDoc.m_eDocid==BulkDocid_e::NONE )
				{
					tDoc.m_eDocid = BulkDocid_e::STRING;
					tDoc.m_sDocid = sSrcUuidDocid;
				}

				return true;
			}

			if ( tDoc.m_eDocid==BulkDocid_e::STRING || ( tDoc.m_eDocid==BulkDocid_e::NUMERIC && tDoc.m_tDocid && tDoc.m_tDocid!=tSrcDocid ) )
			{
				sError = "id has already been specified";
				return false;
			}

			tVal.m_iType = SqlInsert_t::CONST_INT;
			tVal.SetValueInt ( tSrcDocid );
			if ( tDoc.m_eDocid==BulkDocid_e::NONE )
				SetEsBulkNumericDocid ( tDoc, tSrcDocid );
			return true;
		}

		DocID_t tSrcDocid = (int64_t)tVal.GetValueUint();
		// can not set id at the same time via es meta and via document id property
		if ( tDoc.m_eDocid==BulkDocid_e::STRING || ( tDoc.m_eDocid==BulkDocid_e::NUMERIC && tDoc.m_tDocid && tDoc.m_tDocid!=tSrcDocid ) )
		{
			sError = "id has already been specified";
			return false;
		}
		
		SetEsBulkNumericDocid ( tDoc, tSrcDocid );
		return true;
	}

	if ( tDoc.m_eDocid==BulkDocid_e::NONE || ( tDoc.m_eDocid==BulkDocid_e::NUMERIC && !tDoc.m_tDocid ) )
		return true;

	tStmt.m_dInsertSchema.Add ( sphGetDocidName() );
	SqlInsert_t & tId = tStmt.m_dInsertValues.Add();
	if ( tDoc.m_eDocid==BulkDocid_e::STRING )
	{
		tId.m_iType = SqlInsert_t::QUOTED_STRING;
		tId.m_sVal = tDoc.m_sDocid;
	} else
	{
		tId.m_iType = SqlInsert_t::CONST_INT;
		tId.SetValueInt ( tDoc.m_tDocid );
	}

	tStmt.m_iSchemaSz = tStmt.m_dInsertSchema.GetLength();
	return true;
}


// sAgentRequest gets an update or a delete in the form of /update and /delete, which is what agents understand
static bool ParseSourceLine ( const char * sLine, BulkDoc_t & tDoc, SqlStmt_t & tStmt, CSphString & sAgentRequest, CSphString & sError )
{
	// FIXME!!! update and delete ES compat endpoints
	if ( tDoc.m_sAction=="index" )
	{
		JsonObj_c tRoot ( sLine );
		if ( !ParseJsonInsertSource ( tRoot, tStmt, true, sError ) )
			return false;
		if ( !AddDocid ( tStmt, tDoc, sError ) )
			return false;

	}  else if ( tDoc.m_sAction=="create" )
	{
		JsonObj_c tRoot ( sLine );
		if ( !ParseJsonInsertSource ( tRoot, tStmt, false, sError ) )
			return false;
		if ( !AddDocid ( tStmt, tDoc, sError ) )
			return false;

	} else if ( tDoc.m_sAction=="update" )
	{
		JsonObj_c tUpd ( FromSz ( sLine ) );
		tUpd.AddStr ( "table", tStmt.m_sIndex );
		if ( tDoc.m_eDocid==BulkDocid_e::STRING )
			tUpd.AddStr ( "id", tDoc.m_sDocid );
		else
			tUpd.AddInt ( "id", tDoc.m_tDocid );

		if ( !ParseJsonUpdate ( tUpd, tStmt, tDoc.m_tDocid, sError ) )
			return false;

		tStmt.m_bJson = true;
		sAgentRequest = tUpd.AsString();
	} else if ( tDoc.m_sAction=="delete" )
	{
		JsonObj_c tDelete;
		if ( tDoc.m_eDocid==BulkDocid_e::STRING )
			tDelete.AddStr ( "id", tDoc.m_sDocid );
		else
			tDelete.AddUint ( "id", (uint64_t)tDoc.m_tDocid );

		tStmt.m_bJson = true;
		sAgentRequest = tDelete.AsString();
		tStmt.m_eStmt = STMT_DELETE;
		tStmt.m_tQuery.m_sSelect = "id";
		CSphFilterSettings & tFilter = tStmt.m_tQuery.m_dFilters.Add();
		if ( tDoc.m_eDocid==BulkDocid_e::STRING )
		{
			tFilter.m_eType = SPH_FILTER_STRING;
			tFilter.m_dStrings.Add ( tDoc.m_sDocid );
		} else
		{
			tFilter.m_eType = SPH_FILTER_VALUES;
			tFilter.m_dValues.Add ( tDoc.m_tDocid );
		}
		tFilter.m_sAttrName = "id";
	} else
	{
		sError.SetSprintf ( "unknown action: %s", tDoc.m_sAction.cstr() );
		return false;
	}

	// _bulk could have cluster:index format
	SqlParser_SplitClusterIndex ( tStmt.m_sIndex, &tStmt.m_sCluster );

	return true;
}

char * SkipSpace ( char * p )
{
	while ( sphIsSpace ( *p ) )
		p++;

	return p;
}

static CSphString sphHttpEndpointToStr ( EHTTP_ENDPOINT eEndpoint )
{
	assert ( eEndpoint < EHTTP_ENDPOINT::TOTAL );
	return g_dEndpoints[(int)eEndpoint].m_szName1;
}

bool Ends ( const Str_t tVal, const char * sSuffix )
{
	if ( IsEmpty ( tVal ) || !sSuffix )
		return false;

	auto iSuffix = (int) strlen ( sSuffix );
	if ( tVal.second<iSuffix )
		return false;

	return strncmp ( tVal.first + tVal.second - iSuffix, sSuffix, iSuffix )==0;
}

void HttpHandlerEsBulk_c::ReportLogError ( const char * sError, HttpErrorType_e eType, EHTTP_STATUS eStatus, bool bLogOnly )
{
	if ( !bLogOnly )
		ReportError ( sError, eType, eStatus );

	for ( char * sCur = (char *)GetBody().first; sCur<GetBody().first+GetBody().second; sCur++ )
	{
		if ( *sCur=='\0' )
			*sCur = '\n';
	}

	const CSphString * pUrl = GetOptions() ( "full_url" );
	HTTPINFO << sError << "\n" << ( pUrl ? HideKeyedData ( FromStr ( *pUrl ) ).first : "" ) << "\n" << HideKeyedData ( GetBody() ).first;
}

bool HttpHandlerEsBulk_c::Validate()
{
	CSphString sError;

	CSphString * pOptContentType = GetOptions() ( "content-type" );
	if ( !pOptContentType )
	{
		ReportLogError ( "Content-Type must be set", HttpErrorType_e::IllegalArgument, EHTTP_STATUS::_400, false );
		return false;
	}

	// HTTP field could have multiple values
	StrVec_t dOptContentType = sphSplit ( pOptContentType->cstr(), ",; " );
	if ( !dOptContentType.Contains ( "application/x-ndjson" ) && !dOptContentType.Contains ( "application/json" ) )
	{
		sError.SetSprintf ( "Content-Type header [%s] is not supported", pOptContentType->cstr() );
		ReportLogError ( sError.cstr(), HttpErrorType_e::IllegalArgument, EHTTP_STATUS::_400, false );
		return false;
	}

	if ( IsEmpty ( GetBody() ) )
	{
		ReportLogError ( "request body is required", HttpErrorType_e::Parse, EHTTP_STATUS::_400, false );
		return false;
	}
	// auto schema repairs it, see Process()
	if ( !IsAutoSchemaEnabled() && !Ends ( GetBody(), "\n" ) )
	{
		ReportLogError ( "The bulk request must be terminated by a newline [\n]", HttpErrorType_e::IllegalArgument, EHTTP_STATUS::_400, false );
		return false;
	}
	if ( GetOptions().Exists ( "bulk_import" ) )
	{
		ReportLogError ( "direct-to-disk bulk loading is unsupported on Elasticsearch /_bulk; use SQL or Manticore /bulk", HttpErrorType_e::ActionRequestValidation, EHTTP_STATUS::_400, false );
		return false;
	}

	return true;
}

// saved objects go to the Kibana storage unless somebody has made a table of this name
static bool IsKibanaImport ( const BulkDoc_t & tDoc )
{
	return ( tDoc.m_sAction=="index" || tDoc.m_sAction=="create" ) && tDoc.m_sIndex.Begins ( ".kibana" )
		&& !GetServed ( tDoc.m_sIndex ) && !GetDistr ( tDoc.m_sIndex );
}

// the reply does not name the objects; Kibana counts the items
static JsonObj_c GetKibanaImportReply()
{
	JsonObj_c tRes ( "{ \"_index\": \"kibana\", \"_primary_term\": 1, \"_seq_no\": 0, \"_shards\": { \"failed\": 0, \"successful\": 1, \"total\": 1 },"
		" \"_type\": \"doc\", \"_version\": 1, \"result\": \"created\", \"status\": 201 }" );
	JsonObj_c tAction;
	tAction.AddItem ( "index", tRes );
	return tAction;
}

bool HttpHandlerEsBulk_c::Process()
{
	if ( !Validate() )
		return false;

	auto & tCrashQuery = GlobalCrashQueryGetRef();
	tCrashQuery.m_dQuery = S2B ( GetBody() );

	// the format wants a newline after the last line too, but not every client sends it
	Str_t sBody = GetBody();
	CSphVector<char> dTerminated;
	if ( !Ends ( sBody, "\n" ) )
	{
		dTerminated.Append ( sBody.first, sBody.second );
		dTerminated.Add ( '\n' );
		sBody = { dTerminated.Begin(), dTerminated.GetLength() };
	}

	CSphVector<Str_t> dLines;
	SplitNdJson ( sBody, [&] ( const char * sLine, int iLen ) { dLines.Add ( Str_t ( sLine, iLen ) ); } );
	
	CSphString sError;
	CSphVector<BulkDoc_t> dDocs;
	dDocs.Reserve ( dLines.GetLength() / 2 );

	CSphString sPathIndex;
	const CSphString * pEndpoint = GetOptions() ( "endpoint" );
	if ( pEndpoint && pEndpoint->Ends ( "/_bulk" ) )
		sPathIndex = pEndpoint->SubString ( 0, pEndpoint->Length() - (int)strlen ( "/_bulk" ) );
	bool bNextLineMeta = true;
	for ( const Str_t & tLine : dLines )
	{
		if ( !bNextLineMeta )
		{
			dDocs.Last().m_tDocLine = tLine;
			bNextLineMeta = true;
		} else
		{
			// skip empty lines if they are meta information
			if ( IsEmpty ( tLine ) )
				continue;

			// any bad meta result in general error
			BulkDoc_t & tDoc = dDocs.Add();
			if ( !ParseMetaLine ( tLine.first, sPathIndex, tDoc, sError ) )
			{
				ReportLogError ( sError.cstr(), HttpErrorType_e::ActionRequestValidation, EHTTP_STATUS::_400, false );
				return false;
			}
			if ( tDoc.m_sAction=="delete" )
			{
				tDoc.m_tDocLine = tLine;
				bNextLineMeta = true;
			} else
			{
				bNextLineMeta = false;
			}

			if ( !HttpCheckPerms ( session::GetUser(), AuthAction_e::WRITE, tDoc.m_sIndex, m_eHttpCode, m_sError, m_dData ) )
				return false;

			// as in CreateMissingTables, these actions create a missing table
			CSphString sTable = tDoc.m_sIndex;
			if ( ( tDoc.m_sAction=="index" || tDoc.m_sAction=="create" ) && !IsKibanaImport ( tDoc ) && !strchr ( sTable.cstr(), ':' ) && NeedsAutoSchema ( sTable )
				&& !HttpCheckPerms ( session::GetUser(), AuthAction_e::SCHEMA, sTable, m_eHttpCode, m_sError, m_dData ) )
				return false;
		}
	}

	if ( dDocs.IsEmpty() )
	{
		ReportLogError ( "no requests added", HttpErrorType_e::ActionRequestValidation, EHTTP_STATUS::_400, false );
		return false;
	}

	for ( const BulkDoc_t & tDoc : dDocs )
	{
		if ( tDoc.m_sAction!="delete" && IsEmpty ( tDoc.m_tDocLine ) )
		{
			sError.SetSprintf ( "source is missing for action %s", tDoc.m_sAction.cstr() );
			ReportLogError ( sError.cstr(), HttpErrorType_e::ActionRequestValidation, EHTTP_STATUS::_400, false );
			return false;
		}
	}

	// saved objects of Kibana are imported one by one, the other documents are written below
	CSphVector<EsImport_t> dKibana;
	int iDocs = 0;
	for ( const BulkDoc_t & tDoc : dDocs )
		if ( IsKibanaImport ( tDoc ) )
		{
			// unlike the other documents these are not read by cJSON, so nothing else limits their depth
			if ( IsJsonNestedTooDeep ( tDoc.m_tDocLine, MAX_JSON_NESTING ) )
			{
				ReportLogError ( JsonNestingError().cstr(), HttpErrorType_e::Parse, EHTTP_STATUS::_400, false );
				return false;
			}
			dKibana.Add ( { tDoc.m_tDocLine, tDoc.m_sKibanaId } );
		} else
			dDocs[iDocs++] = tDoc;
	dDocs.Resize ( iDocs );

	int iImported = 0;
	if ( !dKibana.IsEmpty() && !ImportEsObjects ( dKibana, iImported, sError ) )
	{
		ReportLogError ( sError.cstr(), HttpErrorType_e::ActionRequestValidation, EHTTP_STATUS::_400, false );
		return true;
	}

	if ( dDocs.IsEmpty() )
	{
		JsonObj_c tItems ( true );
		for ( int i = 0; i<iImported; ++i )
		{
			JsonObj_c tReply = GetKibanaImportReply();
			tItems.AddItem ( tReply );
		}

		JsonObj_c tRoot;
		tRoot.AddBool ( "errors", false );
		tRoot.AddItem ( "items", tItems );
		BuildReply ( tRoot.AsString(), EHTTP_STATUS::_200 );
		return true;
	}

	CSphVector<BulkTnx_t> dTnx;
	const BulkDoc_t * pLastDoc = dDocs.Begin();
	for ( const BulkDoc_t * pCurDoc = pLastDoc + 1; pCurDoc<dDocs.End(); pCurDoc++ )
	{
		// chain the same statements to the same index but not the updates
		if ( pLastDoc->m_sIndex==pCurDoc->m_sIndex && pLastDoc->m_sAction==pCurDoc->m_sAction && pCurDoc->m_sAction!="update" )
			continue;

		BulkTnx_t & tTnx = dTnx.Add();
		tTnx.m_iFrom = pLastDoc - dDocs.Begin();
		tTnx.m_iCount = pCurDoc - pLastDoc;
		pLastDoc = pCurDoc;
	}
	if ( pLastDoc )
	{
		BulkTnx_t & tTnx = dTnx.Add();
		tTnx.m_iFrom = pLastDoc - dDocs.Begin();
		tTnx.m_iCount = dDocs.GetLength() - tTnx.m_iFrom;
	}

	SmallStringHash_T<AutoSchema_c> hCreated;
	SmallStringHash_T<CSphString> hCreateErrors;
	CreateMissingTables ( dDocs, hCreated, hCreateErrors );

	StrVec_t dItems;
	bool bOk = ProcessTnx ( dTnx, dDocs, hCreated, hCreateErrors, dItems );
	for ( int i = 0; i<iImported; ++i )
		dItems.Add ( GetKibanaImportReply().AsString() );

	// not a JSON array: adding an item to it goes over all the items before
	StringBuilder_c tReply;
	tReply.StartBlock ( ",", R"({"items":[)", "]" );
	for ( const CSphString & sItem : dItems )
		tReply << sItem;
	tReply.FinishBlock ( false );
	tReply.Appendf ( R"(,"errors":%s,"took":1})", bOk ? "false" : "true" ); // FIXME!!! add delta
	BuildReply ( tReply, EHTTP_STATUS::_200 );

	// Restore NDJSON separators for Buddy after the in-place parsing, without replacing the HTTP 200 reply.
	if ( !bOk )
		ReportLogError ( "failed to commit", HttpErrorType_e::Unknown, EHTTP_STATUS::_400, true );

	return bOk;
}

// creates each missing table from all of its documents before any document of the request is written
void HttpHandlerEsBulk_c::CreateMissingTables ( VecTraits_T<BulkDoc_t> & dDocs, SmallStringHash_T<AutoSchema_c> & hCreated, SmallStringHash_T<CSphString> & hCreateErrors )
{
	// a table name in the request mapped to the name to write to
	struct Target_t
	{
		CSphString	m_sName;
		bool		m_bMissing = false;
	};
	SmallStringHash_T<Target_t> hTargets;

	for ( BulkDoc_t & tDoc : dDocs )
	{
		if ( tDoc.m_sAction!="index" && tDoc.m_sAction!="create" )
			continue;

		if ( !hTargets ( tDoc.m_sIndex ) )
		{
			Target_t tTarget { tDoc.m_sIndex };
			// names with ':' belong to a cluster, and cluster writes never create tables
			tTarget.m_bMissing = !strchr ( tTarget.m_sName.cstr(), ':' ) && NeedsAutoSchema ( tTarget.m_sName );
			hTargets.Add ( tTarget, tDoc.m_sIndex );
		}

		const Target_t & tTarget = hTargets[tDoc.m_sIndex];
		tDoc.m_sIndex = tTarget.m_sName;
		if ( !tTarget.m_bMissing )
			continue;

		const CSphString & sTable = tTarget.m_sName;
		if ( hCreateErrors ( sTable ) )
			continue;

		// parse copies, as ProcessTnx parses the line again
		BulkDoc_t tParsedDoc = tDoc;
		SqlStmt_t tStmt;
		CSphString sError;
		CSphString sAgentRequest;
		if ( !ParseSourceLine ( tDoc.m_tDocLine.first, tParsedDoc, tStmt, sAgentRequest, sError ) || !CheckAutoSchemaDocid ( tStmt, sError ) )
			continue;

		if ( !hCreated ( sTable ) )
			hCreated.Add ( AutoSchema_c ( AutoSchemaSource_e::ELASTIC ), sTable );

		if ( !hCreated[sTable].AddDocument ( JsonObj_c ( tDoc.m_tDocLine.first ), sError ) )
			hCreateErrors.Add ( sError, sTable );
	}

	for ( const auto & tTable : hCreated )
	{
		CSphString sError;
		if ( !hCreateErrors ( tTable.first ) && !CreateAutoSchemaTable ( tTable.first, tTable.second, sError ) )
			hCreateErrors.Add ( sError, tTable.first );
	}
}

static void AddEsReply ( const BulkDoc_t & tDoc, StrVec_t & dItems )
{
	const JsonObj_c tRefShards ( "{ \"total\": 1, \"successful\": 1, \"failed\": 0 }" );

	const char * sActionRes = "created";
	if ( tDoc.m_sAction=="delete" )
		sActionRes = "deleted";
	else if ( tDoc.m_sAction=="update" )
		sActionRes = "updated";
	JsonObj_c tShard ( tRefShards.Clone() );

	JsonObj_c tRes;
	tRes.AddStr ( "_index", tDoc.m_sIndex.cstr() );
	tRes.AddStr ( "_type", "doc" );
	tRes.AddStr ( "_id", tDoc.m_sDocid.scstr() );
	tRes.AddInt ( "_version", 1 );
	tRes.AddStr ( "result", sActionRes );
	tRes.AddItem ( "_shards", tShard );
	tRes.AddInt ( "_seq_no", 0 );
	tRes.AddInt ( "_primary_term", 1 );
	tRes.AddInt ( "status", 201 );

	JsonObj_c tAction;
	tAction.AddItem ( tDoc.m_sAction.cstr(), tRes );
	dItems.Add ( tAction.AsString() );
}

static void AddEsError ( int iReply, const CSphString & sError, const char * sErrorType, const BulkDoc_t & tDoc, StrVec_t & dItems )
{
	const bool bVersionConflict = tDoc.m_sAction=="create"
		&& ( sError.Begins ( "duplicate id '" ) || sError.Begins ( "duplicate uuid id '" ) );

	JsonObj_c tErrorObj;
	tErrorObj.AddStr ( "type", bVersionConflict ? "version_conflict_engine_exception" : sErrorType );
	tErrorObj.AddStr ( "reason", sError.cstr() );

	JsonObj_c tRes;
	tRes.AddStr ( "_index", tDoc.m_sIndex.cstr() );
	tRes.AddStr ( "_type", "doc" );
	tRes.AddStr ( "_id", tDoc.m_sDocid.scstr() );
	tRes.AddInt ( "status", bVersionConflict ? 409 : 400 );
	tRes.AddItem ( "error", tErrorObj );

	JsonObj_c tAction;
	tAction.AddItem ( tDoc.m_sAction.cstr(), tRes );

	if ( iReply!=-1 )
		dItems[iReply] = tAction.AsString();
	else
		dItems.Add ( tAction.AsString() );
}


bool HttpHandlerEsBulk_c::ProcessTnx ( const VecTraits_T<BulkTnx_t> & dTnx, VecTraits_T<BulkDoc_t> & dDocs, const SmallStringHash_T<AutoSchema_c> & hCreated, const SmallStringHash_T<CSphString> & hCreateErrors, StrVec_t & dItems )
{
	bool bOk = true;

	CSphVector<std::pair<int, CSphString>> dErrors;

	for ( const BulkTnx_t & tTnx : dTnx )
	{
		const CSphString & sIdx = dDocs[tTnx.m_iFrom].m_sIndex;
		assert ( !sIdx.IsEmpty() );
		ProcessBegin ( sIdx, false );

		bool bUpdate = false;
		sph::StringSet hCreatedIds;
		bOk &= dErrors.IsEmpty();
		dErrors.Resize ( 0 );
		for ( int i = 0; i<tTnx.m_iCount; i++ )
		{
			int iDoc = tTnx.m_iFrom + i;
			BulkDoc_t & tDoc = dDocs[iDoc];

			if ( IsEmpty ( tDoc.m_tDocLine ) )
			{
				dErrors.Add ( { iDoc, "failed to parse, document is empty" } );
				continue;
			}

			const CSphString * pCreateError = hCreateErrors ( sIdx );
			if ( pCreateError )
			{
				dErrors.Add ( { iDoc, *pCreateError } );
				continue;
			}

			SqlStmt_t tStmt;
			tStmt.m_sEndpoint = sphHttpEndpointToStr ( EHTTP_ENDPOINT::ES_BULK );
			tStmt.m_tQuery.m_sIndexes = tDoc.m_sIndex;
			tStmt.m_sIndex = tDoc.m_sIndex;
			tStmt.m_sStmt = tDoc.m_tDocLine.first;

			CSphString sAgentRequest;
			bool bParsed = ParseSourceLine ( tDoc.m_tDocLine.first, tDoc, tStmt, sAgentRequest, m_sError );
			if ( !bParsed )
			{
				dErrors.Add ( { iDoc, m_sError } );
				continue;
			}

			if ( tDoc.m_sAction=="create" && !tDoc.m_sDocid.IsEmpty() && hCreatedIds[tDoc.m_sDocid] )
			{
				CSphString sDuplicate;
				sDuplicate.SetSprintf ( "duplicate id '%s'", tDoc.m_sDocid.cstr() );
				dErrors.Add ( { iDoc, sDuplicate } );
				continue;
			}

			const AutoSchema_c * pNewTable = hCreated ( sIdx );
			if ( pNewTable )
				pNewTable->RemoveNullColumns ( tStmt );

			bool bAction = false;
			JsonObj_c tResult = JsonNull;

			SetQueryOptions ( m_hOpts, tStmt );

			switch ( tStmt.m_eStmt )
			{
			case STMT_INSERT:
			case STMT_REPLACE:
				bAction = ProcessInsert ( tStmt, tDoc.m_tDocid, tResult, m_sError, ResultSetFormat_e::ES );
				break;

			case STMT_UPDATE:
				tStmt.m_sEndpoint = sphHttpEndpointToStr ( EHTTP_ENDPOINT::JSON_UPDATE );
				bAction = ProcessUpdate ( FromStr ( sAgentRequest ), tStmt, tDoc.m_tDocid, tResult, m_sError );
				bUpdate = true;
				break;

			case STMT_DELETE:
				tStmt.m_sEndpoint = sphHttpEndpointToStr ( EHTTP_ENDPOINT::JSON_DELETE );
				bAction = ProcessDelete ( FromStr ( sAgentRequest ), tStmt, tDoc.m_tDocid, tResult, m_sError, ResultSetFormat_e::ES );
				break;

			default:
				sphWarning ( "unknown statement \"%s\":%s", tStmt.m_sStmt, tDoc.m_tDocLine.first );
				break; // ignore statement as ES does
			}

			if ( !bAction )
			{
				JsonObj_c tError = JsonNull;
				JsonObj_c tErrorType = JsonNull;
				if ( !tResult.Empty() && tResult.HasItem( "error" ) )
					tError = tResult.GetItem ( "error" );
				if ( !tError.Empty() && tError.HasItem ( "type" ))
					tErrorType = tError.GetItem ( "type" );

				if ( !tErrorType.Empty() )
					dErrors.Add ( { iDoc, tErrorType.StrVal() } );
				else
				{
					dErrors.Add ( { iDoc, CSphString() } );
					dErrors.Last().second.SetSprintf ( "unknown statement \"%s\":%s", tStmt.m_sStmt, tDoc.m_tDocLine.first );
				}
			} else if ( tStmt.m_eStmt==STMT_INSERT || tStmt.m_eStmt==STMT_REPLACE )
			{
				if ( tDoc.m_sAction=="create" && !tDoc.m_sDocid.IsEmpty() )
					hCreatedIds.Add ( tDoc.m_sDocid );

				auto dLastIdStrings = session::LastIdStrings();
				if ( tDoc.m_eDocid==BulkDocid_e::NONE && !dLastIdStrings.IsEmpty() )
				{
					tDoc.m_sDocid = dLastIdStrings[0];
					tDoc.m_eDocid = BulkDocid_e::STRING;
				} else if ( tDoc.m_eDocid!=BulkDocid_e::STRING )
					SetEsBulkNumericDocid ( tDoc, tDoc.m_tDocid );
			}
		}

		// FIXME!!! check commit of empty accum
		JsonObj_c tResult;
		DocID_t tDocId = 0;
		bool bCommited = ProcessCommitRollback ( FromStr ( sIdx ), tDocId, tResult, m_sError );
		if ( bCommited )
		{
			if ( bUpdate && !GetLastUpdated() )
			{
				bOk = false;
				assert ( tTnx.m_iCount==1 );
				const BulkDoc_t & tUpdDoc = dDocs[tTnx.m_iFrom];
				CSphString sUpdError;
				sUpdError.SetSprintf ( "[_doc][%s]: document missing", tUpdDoc.m_sDocid.scstr() );
				AddEsError ( -1, sUpdError, "document_missing_exception", tUpdDoc, dItems );
			} else
			{
				for ( int i=0; i<tTnx.m_iCount; i++ )
					AddEsReply ( dDocs[tTnx.m_iFrom+i], dItems );
			}
		} else
		{
			bOk = false;
			for ( int i=0; i<tTnx.m_iCount; i++ )
			{
				const BulkDoc_t & tErrDoc = dDocs[tTnx.m_iFrom+i];
				JsonObj_c tErr = tResult.GetItem ( "error" );
				if ( tErr && tErr.IsStr() )
					AddEsError ( -1, tErr.StrVal(), "mapper_parsing_exception", tErrDoc, dItems );
				else if ( tErr && tErr.IsObj() && tErr.HasItem ( "type" ) && tErr.GetItem ( "type" ).IsStr() )
					AddEsError ( -1, tErr.GetItem ( "type" ).StrVal(), "mapper_parsing_exception", tErrDoc, dItems );
				else
					AddEsError ( -1, m_sError.cstr(), "mapper_parsing_exception", tErrDoc, dItems );
			}
		}

		for ( const auto & tErr : dErrors )
			AddEsError ( tErr.first, tErr.second, "mapper_parsing_exception", dDocs[tErr.first], dItems );
	}

	bOk &= dErrors.IsEmpty();
	session::SetInTrans ( false );
	return bOk;
}

void SplitNdJson ( Str_t sBody, SplitAction_fn && fnAction )
{
	const char * sBodyEnd = sBody.first + sBody.second;
	while ( sBody.first<sBodyEnd )
	{
		const char * sNext = sBody.first;
		// break on CR or LF
		while ( sNext<sBodyEnd && *sNext != '\r' && *sNext != '\n' )
			sNext++;

		if ( sNext==sBodyEnd )
			break;

		*(const_cast<char*>(sNext)) = '\0';
		fnAction ( sBody.first, sNext-sBody.first );
		sBody.first = sNext + 1;

		// skip new lines
		while ( sBody.first<sBodyEnd && *sBody.first == '\n' )
			sBody.first++;
	}
}

bool HttpSetLogVerbosity ( const CSphString & sVal )
{
	if ( !sVal.Begins( "http_" ) )
		return false;

	bool bOn = ( sVal.Ends ( "_1" ) || sVal.Ends ( "_on" ) );
	
	if ( sVal.Begins ( "http_bad_req" ) )
		g_bLogBadHttpReq = bOn;
	else
		LOG_LEVEL_HTTP = bOn;

	return true;
}

void LogReplyStatus100()
{
	HTTPINFO << "100 Continue sent";
}

const char * GetErrorTypeName ( HttpErrorType_e eType )
{
	switch ( eType )
	{
	case HttpErrorType_e::Parse: return "parse_exception";
	case HttpErrorType_e::IllegalArgument: return "illegal_argument_exception";
	case HttpErrorType_e::ActionRequestValidation: return "action_request_validation_exception";
	case HttpErrorType_e::IndexNotFound: return "index_not_found_exception";
	case HttpErrorType_e::ContentParse: return "x_content_parse_exception";
	case HttpErrorType_e::VersionConflictEngine: return "version_conflict_engine_exception";
	case HttpErrorType_e::DocumentMissing: return "document_missing_exception";
	case HttpErrorType_e::ResourceAlreadyExists: return "resource_already_exists_exception";
	case HttpErrorType_e::AliasesNotFound: return "aliases_not_found_exception";
	default:
		return nullptr;;
	}
}

HttpTokenHandler_c::HttpTokenHandler_c ( const OptionsHash_t & tOptions )
	: HttpOptionTrait_t ( tOptions )
{
}
bool HttpTokenHandler_c::Process ()
{
	TRACE_CONN ( "conn", "HttpTokenHandler_c::Process" );

	CSphString sToken;
	if ( !CreateSessionToken ( sToken, m_sError ) )
	{
		m_eHttpCode = EHTTP_STATUS::_403;
		sphHttpErrorReply ( m_dData, m_eHttpCode, m_sError.cstr() );
		return false;
	}
	
	StringBuilder_c tOut;
	tOut.Sprintf ( R"( {"token":"%s"} )", sToken.cstr() );

	BuildReply ( tOut.cstr(), EHTTP_STATUS::_200 );
	return true;
}
