//
// Copyright (c) 2026, Manticore Software LTD (https://manticoresearch.com)
// All rights reserved
//
// This program is free software; you can redistribute it and/or modify
// it under the terms of the GNU General Public License. You should have
// received a copy of the GPL license along with this program; if you
// did not, you can find it at http://www.gnu.org/
//

#pragma once

#include "searchdsql.h"

class RowBuffer_i;

// a local= or agent= list in ALTER TABLE replaces the whole definition of a distributed table
bool IsDistrDefinitionAlter ( const SqlStmt_t & tStmt );

void HandleMysqlAlterDistributed ( RowBuffer_i & tOut, const SqlStmt_t & tStmt, CSphString & sWarning );
void HandleMysqlRenameTable ( RowBuffer_i & tOut, const SqlStmt_t & tStmt, CSphString & sWarning );
// CREATE TABLE ... LIKE ... WITH DATA
void HandleMysqlCopyTable ( RowBuffer_i & tOut, const SqlStmt_t & tStmt, CSphString & sWarning );
