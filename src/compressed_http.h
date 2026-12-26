//
// Copyright (c) 2021-2026, Manticore Software LTD (https://manticoresearch.com)
// All rights reserved
//
// This program is free software; you can redistribute it and/or modify
// it under the terms of the GNU General Public License. You should have
// received a copy of the GPL license along with this program; if you
// did not, you can find it at http://www.gnu.org/
//

#include "sphinxstd.h"
#include "searchdaemon.h" // for EHTTP_STATUS

bool GzipDecompress ( const ByteBlob_t sIn, CSphVector<BYTE> & dRes, int iMaxDecompressed, CSphString & sError, EHTTP_STATUS & eStatus );
bool GzipCompress ( const ByteBlob_t sIn, CSphVector<BYTE> & dRes );
bool HasGzip();