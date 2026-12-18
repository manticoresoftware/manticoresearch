// Copyright (c) 2017-2026, Manticore Software LTD (https://manticoresearch.com)
//
// Local zero-configuration searchd startup.

#pragma once

#include "sphinxutils.h"

/// Create/validate ./manticore_data and build the in-memory local searchd configuration.
bool BuildLocalSearchdConfig ( CSphConfig & hConf, CSphString & sDataDir, CSphString & sError, bool bCreateMarker=true );
