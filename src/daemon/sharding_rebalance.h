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

#include "sphinxstd.h"

/// look at the sharded tables of every cluster, after a short wait: called when a view changes and when this node is synced
void ScheduleShardingJobs();

/// the same for one cluster; another node asks for it
void ScheduleShardingJob ( const CSphString & sCluster );
