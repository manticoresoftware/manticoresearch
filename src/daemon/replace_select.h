//
// Copyright (c) 2017-2026, Manticore Software LTD (https://manticoresearch.com)
// All rights reserved
//
// This program is free software; you can redistribute it and/or modify
// it under the terms of the GNU General Public License. You should have
// received a copy of the GPL license along with this program; if you
// did not, you can find it at http://www.gnu.org
//

#pragma once

#include "searchdsql.h"

class RowBuffer_i;

/// REPLACE INTO ... SELECT: copy the selected rows into another table
void HandleMysqlReplaceSelect ( RowBuffer_i & tOut, const SqlStmt_t & tStmt, CSphString & sWarning );
