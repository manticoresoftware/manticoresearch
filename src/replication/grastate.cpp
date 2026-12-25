//
// Copyright (c) 2019-2026, Manticore Software LTD (https://manticoresearch.com)
// All rights reserved
//
// This program is free software; you can redistribute it and/or modify
// it under the terms of the GNU General Public License. You should have
// received a copy of the GPL license along with this program; if you
// did not, you can find it at http://www.gnu.org
//

#include "grastate.h"

#include "sphinxutils.h"
#include "fileutils.h"
#include "fileio.h"

#include <optional>

const char* dGaleraFiles[] = { "grastate.dat", "galera.cache" };
const char* szGrastatePath = "%s/grastate.dat";
const char* szGrastatePathNew = "%s/grastate.dat.new";
const char* szGrastatePathOld = "%s/grastate.dat.old";

const auto sSafePattern = FROMS ( "safe_to_bootstrap" );
const auto sSafeMsg = FROMS ( "safe_to_bootstrap: 1" );
const auto sSeqNoPattern = FROMS ( "seqno" );
const auto sUuidPattern = FROMS ( "uuid" );


static bool FilterGrastate ( const CSphString& sPath, std::function<bool ( Str_t )> fnGraFilter )
{
	auto sClusterState = SphSprintf ( szGrastatePath, sPath.cstr() );

	// cluster starts well without grastate.dat file
	if ( !sphIsReadable ( sClusterState ) )
		return true;

	TLS_MSG_STRING ( sError );
	CSphAutoreader tReader;
	if ( !tReader.Open ( sClusterState, sError ) )
		return false;

	CSphFixedVector<char> dBuf { 2048 };
	SphOffset_t iStateSize = tReader.GetFilesize();
	while ( tReader.GetPos() < iStateSize )
	{
		auto iLineLen = tReader.GetLine ( dBuf.Begin(), (int)dBuf.GetLengthBytes() );
		if ( !fnGraFilter ( { dBuf.Begin(), iLineLen } ) )
			break;
	}
	return true;
}

// trimmed key and value of a "key: value" line of grastate.dat; both are empty for any other line
static std::pair<CSphString, CSphString> SplitGrastateLine ( Str_t sLine )
{
	auto dKeyVal = sphSplit ( sLine.first, sLine.second, ":" );
	if ( dKeyVal.GetLength() < 2 )
		return {};

	dKeyVal.Apply ( [] ( CSphString& sVal ) { sVal.Trim(); } );
	return { std::move ( dKeyVal[0] ), std::move ( dKeyVal[1] ) };
}

bool CheckClusterNew ( const CSphString& sPath )
{
	std::optional<int> iVal;
	FilterGrastate ( sPath, [&iVal] ( Str_t sLine ) {
		const auto [sKey, sValue] = SplitGrastateLine ( sLine );
		if ( sKey != sSafePattern )
			return true;

		iVal = atoi ( sValue.cstr() );

		return false;
	} );

	return !iVal.has_value() // can start cluster without any safe_to_bootstrap flag
		|| iVal == 1
		|| TlsMsg::Err ( "can not start cluster without 'safe_to_bootstrap: 1' at the '%s/grastate.dat', got '%d', use '--new-cluster-force' to bootstrap this node and bypassing cluster restart protection", sPath.cstr(), iVal.value_or(0) );
}


void ReadGrastate ( const CSphString& sPath, Wsrep::GlobalTid_t& tPosition, bool& bSafeToBootstrap )
{
	tPosition = {};
	bSafeToBootstrap = false;
	FilterGrastate ( sPath, [&tPosition, &bSafeToBootstrap] ( Str_t sLine ) {
		const auto [sKey, sValue] = SplitGrastateLine ( sLine );
		if ( sKey == sUuidPattern )
			tPosition.m_tUuid = Wsrep::Str2Uuid ( sValue );
		else if ( sKey == sSeqNoPattern )
			tPosition.m_iSeqNo = strtoll ( sValue.cstr(), nullptr, 10 );
		else if ( sKey == sSafePattern )
			bSafeToBootstrap = atoi ( sValue.cstr() )==1;

		return true;
	} );
}


// writes grastate.dat anew, each line as fnLine leaves it
static bool RewriteGrastate ( const CSphString& sPath, std::function<void ( Str_t& )> fnLine )
{
	auto sClusterState = SphSprintf ( szGrastatePath, sPath.cstr() );
	auto sNewState = SphSprintf ( szGrastatePathNew, sPath.cstr() );
	auto sOldState = SphSprintf ( szGrastatePathOld, sPath.cstr() );

	TLS_MSG_STRING ( sError );

	CSphWriter tWriter;
	if ( !tWriter.OpenFile ( sNewState, sError ) )
		return false;

	FilterGrastate ( sPath, [&tWriter, &fnLine] ( Str_t sLine ) {
		fnLine ( sLine );
		tWriter.PutBytes ( sLine.first, sLine.second );
		tWriter.PutByte ( '\n' );
		return true;
	} );

	if ( TlsMsg::HasErr() || tWriter.IsError() )
		return false;

	tWriter.CloseFile();

	if ( sph::rename ( sClusterState.cstr(), sOldState.cstr() ) != 0 )
		return TlsMsg::Err ( "failed to rename %s to %s", sClusterState.cstr(), sOldState.cstr() );

	if ( sph::rename ( sNewState.cstr(), sClusterState.cstr() ) != 0 )
		return TlsMsg::Err ( "failed to rename %s to %s", sNewState.cstr(), sClusterState.cstr() );

	::unlink ( sOldState.cstr() );
	return true;
}


// set safe_to_bootstrap: 1 at cluster/grastate.dat for Galera to start properly
bool NewClusterForce ( const CSphString& sPath )
{
	return RewriteGrastate ( sPath, [] ( Str_t& sLine ) {
		if ( SplitGrastateLine ( sLine ).first == sSafePattern )
			sLine = sSafeMsg;
	} );
}


bool SaveGrastatePosition ( const CSphString& sPath, const Wsrep::GlobalTid_t& tPosition )
{
	if ( !sphIsReadable ( SphSprintf ( szGrastatePath, sPath.cstr() ) ) )
		return true;

	CSphString sUuid, sSeqNo;
	sUuid.SetSprintf ( "uuid:    %s", Wsrep::Uuid2Str ( tPosition.m_tUuid ).cstr() );
	sSeqNo.SetSprintf ( "seqno:   " INT64_FMT, tPosition.m_iSeqNo );
	return RewriteGrastate ( sPath, [&sUuid, &sSeqNo] ( Str_t& sLine ) {
		const CSphString sKey = SplitGrastateLine ( sLine ).first;
		if ( sKey == sUuidPattern )
			sLine = FromStr ( sUuid );
		else if ( sKey == sSeqNoPattern )
			sLine = FromStr ( sSeqNo );
	} );
}


// clean up Galera files at cluster path to start new and fresh cluster again
void CleanClusterFiles ( const CSphString& sPath )
{
	for ( const char* szFile : dGaleraFiles )
		::unlink ( SphSprintf ( "%s/%s", sPath.cstr(), szFile ).cstr() );
}
