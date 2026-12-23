//
// Copyright (c) 2026, Manticore Software LTD (https://manticoresearch.com)
// All rights reserved
//
// This program is free software; you can redistribute it and/or modify
// it under the terms of the GNU General Public License. You should have
// received a copy of the GPL license along with this program; if you
// did not, you can find it at http://www.gnu.org
//

#pragma once

#include "searchdaemon.h"

/// runs the query and prints its result sets as the text tables of the /cli endpoint.
/// false if a statement failed; its error is printed into sReply too, and returned
bool ExecuteCliTable ( Str_t sQuery, StringBuilder_c & sReply, CSphString & sError, EMYSQL_ERR & eError );
