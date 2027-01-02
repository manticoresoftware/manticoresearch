//
// Copyright (c) 2021-2026, Manticore Software LTD (https://manticoresearch.com)
// All rights reserved
//
// This program is free software; you can redistribute it and/or modify
// it under the terms of the GNU General Public License. You should have
// received a copy of the GPL license along with this program; if you
// did not, you can find it at http://www.gnu.org/
//

#include "compressed_http.h"

#if WITH_ZLIB
#include <zlib.h>
#endif

// eStatus, like sError, is only written on a return-false path; a successful
// decompression (return true) never touches either and leaves the caller's
// prior value alone.
bool GzipDecompress ( const ByteBlob_t sIn, CSphVector<BYTE> & dRes, int iMaxDecompressed, CSphString & sError, EHTTP_STATUS & eStatus )
{
#if WITH_ZLIB
	const int iWindowBits =  MAX_WBITS | 32;
	z_stream tInflate;
	tInflate.zalloc = Z_NULL;
	tInflate.zfree = Z_NULL;
	tInflate.opaque = Z_NULL;
	tInflate.avail_in = 0;
	tInflate.next_in = Z_NULL;

	if ( inflateInit2 ( &tInflate, iWindowBits )!=Z_OK )
	{
		sError = "gzip error: init failed";
		eStatus = EHTTP_STATUS::_400;
		return false;
	}
	tInflate.next_in = (z_const Bytef *)sIn.first;
	tInflate.avail_in = sIn.second;
	tInflate.avail_out = 0;

	int iDecompressed = 0;
	int iBufSize = Max ( 4096, sIn.second * 2 );

	while ( tInflate.avail_out==0 )
	{
		if ( iDecompressed>=iMaxDecompressed )
		{
			sError.SetSprintf ( "gzip error: decompressed size exceeds %d bytes limit", iMaxDecompressed );
			eStatus = EHTTP_STATUS::_413;
			inflateEnd ( &tInflate );
			return false;
		}

		dRes.Resize ( iDecompressed + iBufSize + 1 );

		tInflate.next_out = dRes.Begin() + iDecompressed;
		tInflate.avail_out = iBufSize;
		
		int iRes = inflate ( &tInflate, Z_FINISH );
		int iProduced = iBufSize - tInflate.avail_out;
		iDecompressed += iProduced;

		if ( iRes==Z_STREAM_END )
			break;

		if ( iRes!=Z_OK && iRes!=Z_BUF_ERROR )
		{
			sError.SetSprintf ( "gzip error: %s", tInflate.msg ? tInflate.msg : "decompression failed" );
			eStatus = EHTTP_STATUS::_400;
			inflateEnd ( &tInflate );
			return false;
		}

		if ( tInflate.avail_out!=0 )
		{
			sError = "gzip error: unexpected end of stream";
			eStatus = EHTTP_STATUS::_400;
			inflateEnd ( &tInflate );
			return false;
		}

		if ( !iProduced )
		{
			sError = "gzip error: decompressor made no progress";
			eStatus = EHTTP_STATUS::_400;
			inflateEnd ( &tInflate );
			return false;
		}
	}

	inflateEnd ( &tInflate );
	dRes.Resize ( iDecompressed + 1);
	dRes[iDecompressed] = 0; // zero-terminate, as it may be processed by cjson
	return true;

#else
	sError = "gzip error: unpack is not supported, rebuild with zlib";
	eStatus = EHTTP_STATUS::_415;
	return false;
#endif
}


bool GzipCompress ( const ByteBlob_t sIn, CSphVector<BYTE> & dRes )
{
#if WITH_ZLIB
	const int iGzipWindowBits = MAX_WBITS + 16;
	const int iMemLevel = 8; // the default of zlib
	z_stream tDeflate {};
	if ( deflateInit2 ( &tDeflate, Z_DEFAULT_COMPRESSION, Z_DEFLATED, iGzipWindowBits, iMemLevel, Z_DEFAULT_STRATEGY )!=Z_OK )
		return false;

	dRes.Resize ( (int)deflateBound ( &tDeflate, sIn.second ) );
	tDeflate.next_in = (z_const Bytef *)sIn.first;
	tDeflate.avail_in = sIn.second;
	tDeflate.next_out = dRes.Begin();
	tDeflate.avail_out = dRes.GetLength();

	bool bDone = deflate ( &tDeflate, Z_FINISH )==Z_STREAM_END;
	dRes.Resize ( (int)tDeflate.total_out );
	deflateEnd ( &tDeflate );
	return bDone;
#else
	return false;
#endif
}


bool HasGzip()
{
#if WITH_ZLIB
	return true;
#else
	return false;
#endif
}
