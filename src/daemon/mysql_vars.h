//
// Copyright (c) 2017-2026, Manticore Software LTD (https://manticoresearch.com)
// All rights reserved
//
// This program is free software; you can redistribute it and/or modify
// it under the terms of the GNU General Public License. You should have
// received a copy of the GPL license along with this program; if you
// did not, you can find it at http://www.gnu.org
//

// MySQL system variables which clients ask about

#pragma once

/// "@@session.name", "@@global.name" or "@@name" without the prefix; nullptr if it is not a system variable
const char * GetSysvarName ( const char * szExpr );

/// value of a MySQL variable by its name without @@ and the scope, nullptr for an unknown name
const char * FindMysqlVariable ( const char * szName );
