//
// Copyright (c) 2022-2026, Manticore Software LTD (https://manticoresearch.com)
// All rights reserved
//
// This program is free software; you can redistribute it and/or modify
// it under the terms of the GNU General Public License. You should have
// received a copy of the GPL license along with this program; if you
// did not, you can find it at http://www.gnu.org
//

#pragma once

#include "std/string.h"

#include <functional>

CSphString FetchUrl ( const CSphString& sUrl );

std::pair<bool, CSphString> PostToHelperUrl ( CSphString sUrl, Str_t sQuery, const VecTraits_T<CSphString>& dHeaders );

/// POST with the given headers only, giving up after iTimeoutS seconds
std::pair<bool,CSphString> PostUrl ( CSphString sUrl, Str_t sBody, const VecTraits_T<CSphString>& dHeaders, int iTimeoutS );

/// POST as PostUrl, but also report the HTTP status and give up as soon as fnAbort returns true.
/// Redirects are not followed, so the headers go nowhere else, and a reply over iMaxReply bytes is an error.
/// fnAbort is polled on the curl thread, which has no client session
std::pair<bool,CSphString> PostUrlAbortable ( CSphString sUrl, Str_t sBody, const VecTraits_T<CSphString>& dHeaders, int iTimeoutS, std::function<bool()> fnAbort, int iMaxReply, long & iStatus );

void ShutdownCurl();

bool IsCurlAvailable();