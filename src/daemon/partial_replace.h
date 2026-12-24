//
// Copyright (c) 2017-2026, Manticore Software LTD (https://manticoresearch.com)
// All rights reserved
//
// This program is free software; you can redistribute it and/or modify
// it under the terms of the GNU General Public License. You should have
// received a copy of the GPL license along with this program; if you
// did not, you can find it at http://www.gnu.org/
//

#pragma once

#include "searchdaemon.h"
#include "searchdsql.h"

/// REPLACE INTO t SET ... WHERE id=N: the columns which the statement does not name keep their values.
/// tStmt has the SET list as the columns and values of an insert, and the id as its only filter
void HandlePartialReplace ( StmtErrorReporter_i & tOut, const SqlStmt_t & tStmt );

/// Turns the value of an insert into what a column of the type stores; SPH_ATTR_NONE is a text field.
/// An empty string is zero for a number.
/// A number which does not fit is refused. bExact also refuses to cut a fraction, which INSERT does.
/// Returns false when the value can't be converted; NULL stays NULL
bool ConvertToColumnType ( SqlInsert_t & tValue, ESphAttr eType, bool bExact );
