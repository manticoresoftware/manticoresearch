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

#include "sphinxstd.h"

struct CrashLog_t
{
	int64_t	m_iCrashes = 0;						///< crash dumps in the log
	bool	m_bCrashedBeforeStart = false;		///< the run before the current one ended with a crash dump
};

/// reads what was added to the daemon log since the previous call. Nothing is read from a log which is not a regular file
CrashLog_t ReadCrashLog();
