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
#include "searchdaemon.h"
#include "common.h"
#include "wsrep_cxx.h"

// command to all remote nodes at cluster to get actual nodes list
StrVec_t GetNodeListFromRemotes ( const ClusterDesc_t& tDesc );

struct RemoteNodeClusterState_t
{
	CSphString m_sNode;
	ClusterState_e m_eState = ClusterState_e::CLOSED; // also of a node which does not have the cluster
	CSphString m_sHash;
	Wsrep::GlobalTid_t m_tPosition;	// the last write which the node has of the cluster, seqno -1 when not known
	int64_t m_iConfID = -1;			// of its primary view, -1 when it is in none or does not say
	bool m_bAwaitsState = false;	// waits for the data of the cluster, so it has nothing to compare
};

using ClusterNodesStatesVec_t = CSphVector<RemoteNodeClusterState_t>;

// command to all remote nodes at cluster to get actual nodes states
ClusterNodesStatesVec_t GetStatesFromRemotes ( const ClusterDesc_t & tDesc );
bool ClusterGetState ( const CSphString & sCluster, RemoteNodeClusterState_t & tState );

// of a node which does not run the cluster: it can not tell which table files are current
inline constexpr int64_t FILES_SEQNO_UNKNOWN = -1;

bool CheckRemotesVersions ( const ClusterDesc_t & tDesc, CSphString & sUser, int64_t * pFilesSeqNo = nullptr );

bool GetRemotesAuth ( const ClusterDesc_t & tDesc );
