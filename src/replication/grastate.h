//
// Copyright (c) 2019-2026, Manticore Software LTD (https://manticoresearch.com)
// All rights reserved
//
// This program is free software; you can redistribute it and/or modify
// it under the terms of the GNU General Public License. You should have
// received a copy of the GPL license along with this program; if you
// did not, you can find it at http://www.gnu.org
//

#pragma once

#include "std/string.h"
#include "wsrep_cxx.h"

// clean up Galera files
void CleanClusterFiles ( const CSphString& sPath );

// set safe_to_bootstrap: 1 at cluster/grastate.dat for Galera to start properly
bool NewClusterForce ( const CSphString& sPath );

bool CheckClusterNew ( const CSphString& sPath );

// what grastate.dat says of a stopped cluster: the last write, -1 when not recorded, as after a crash; and whether Galera
// marked this node as the last one to leave
void ReadGrastate ( const CSphString& sPath, Wsrep::GlobalTid_t& tPosition, bool& bSafeToBootstrap );

// sets uuid and seqno of the grastate.dat of a stopped cluster; nothing when there is no such file
bool SaveGrastatePosition ( const CSphString& sPath, const Wsrep::GlobalTid_t& tPosition );