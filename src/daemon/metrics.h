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

/// the text of the /metrics reply, in the Prometheus exposition format.
/// Tables the current user can not read are left out
void BuildMetrics ( StringBuilder_c & sReply );

/// appends name="value" to a label list
void AddMetricLabel ( StringBuilder_c & sLabels, const char * szName, const char * szValue );
