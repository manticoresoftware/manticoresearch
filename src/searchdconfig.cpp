//
// Copyright (c) 2017-2026, Manticore Software LTD (https://manticoresearch.com)
// All rights reserved
//
// This program is free software; you can redistribute it and/or modify
// it under the terms of the GNU General Public License. You should have
// received a copy of the GPL license along with this program; if you
// did not, you can find it at http://www.gnu.org/
//

#include "searchdconfig.h"
#include "daemon/frozen_table.h"
#include "daemon/sharding_ddl.h"
#include "sphinxjson.h"
#include "searchdaemon.h"
#include "searchdha.h"
#include "searchdreplication.h"
#include "replication/configuration.h"
#include "fileutils.h"
#include "sphinxint.h"
#include "coroutine.h"
#include "sphinxpq.h"
#include "binlog.h"
#include "global_idf.h"
#include "indexer_rt_bulk.h"
#include "searchd_shard_bulk.h"

using namespace Threads;

static Coro::Mutex_c g_tSaveInProgress;
static Coro::RWLock_c g_tConfigSealLock;
static bool g_bConfigSealed = false; // written with both locks held
static const char * const CONFIG_SEALED_ERROR = "daemon is shutting down";
Coro::Mutex_c g_tClusterAssignLock;
static Coro::RWLock_c g_tCfgIndexesLock;

// description of clusters and indexes loaded from internal config
static CSphVector<ClusterDesc_t> g_dCfgClusters;
static CSphVector<IndexDesc_t> g_dCfgIndexes GUARDED_BY ( g_tCfgIndexesLock );

static CSphString	g_sDataDir;
static CSphString	g_sConfigPath;
static bool			g_bConfigless = false;

static CSphString GetPathForNewIndex ( const CSphString & sIndexName )
{
	return sphGetConfiglessTablePath ( g_sDataDir, sIndexName );
}


static CSphString GetPathForExistingIndex ( const CSphString & sIndexName )
{
	return sphGetExistingConfiglessTablePath ( g_sDataDir, sIndexName );
}


CSphString GetDataDirInt()
{
	return g_sDataDir;
}

CSphString GetDatadirPath ( const CSphString& sPath )
{
	if ( sPath.IsEmpty() )
		return GetDataDirInt();

	return SphSprintf ( "%s/%s", GetDataDirInt().cstr(), sPath.cstr() );
}


bool IsConfigless()
{
	return g_bConfigless;
}


const CSphVector<ClusterDesc_t> & GetClustersInt()
{
	return g_dCfgClusters;
}


void ModifyDaemonPaths ( CSphConfigSection & hSearchd, FixPathAbsolute_fn && fnPathFix )
{
	if ( !IsConfigless() )
		return;

	const char * szBinlogKey = "binlog_path";
	if ( !hSearchd.Exists(szBinlogKey) )
	{
		CSphString sBinlogDir;
		sBinlogDir.SetSprintf ( "%s/binlog", GetDataDirInt().cstr() );
		if ( !sphDirExists ( sBinlogDir.cstr() ) )
		{
			if ( !MkDir ( sBinlogDir.cstr() ) )
			{
				sphWarning ( "Unable to create binlog dir '%s'", sBinlogDir.cstr() );
				return;
			}
		}

		hSearchd.AddEntry ( szBinlogKey, sBinlogDir.cstr() );
	}

	if ( !fnPathFix )
		return;

	CSphString sBinlogPath ( hSearchd.GetStr( szBinlogKey ) );
	fnPathFix ( sBinlogPath );
	hSearchd.Delete ( szBinlogKey );
	hSearchd.AddEntry ( szBinlogKey, sBinlogPath.cstr() );
}


// support for old-style absolute paths
static void MakeRelativePath ( CSphString & sPath )
{
	bool bAbsolute = strchr ( sPath.cstr(), '/' ) || strchr ( sPath.cstr(), '\\' );
	if ( !bAbsolute )
		sPath.SetSprintf ( "%s/%s/%s", GetDataDirInt().cstr(), sPath.cstr(), sPath.cstr() );
}

//////////////////////////////////////////////////////////////////////////

class FilenameBuilder_c : public FilenameBuilder_i
{
public:
					explicit FilenameBuilder_c ( CSphString sIndex );

	CSphString		GetFullPath ( const CSphString & sName ) const final;

private:
	const CSphString		m_sIndex;
};


FilenameBuilder_c::FilenameBuilder_c ( CSphString sIndex )
	: m_sIndex ( std::move ( sIndex ) )
{}


CSphString FilenameBuilder_c::GetFullPath ( const CSphString & sName ) const
{
	if ( !IsConfigless() || !sName.Length() )
		return sName;

	CSphString sPath = GetPathForExistingIndex ( m_sIndex );

	StringBuilder_c sNewValue {" "};
	StringBuilder_c sTmp;

	// we assume that path has been stripped before
	StrVec_t dValues = sphSplit ( sName.cstr(), sName.Length(), " \t," );
	for ( auto & i : dValues )
	{
		if ( !i.Length() )
			continue;

		sTmp.Clear();
		sTmp.Appendf ( "%s/%s", sPath.cstr(), i.Trim().cstr() );
		sNewValue << RealPath ( sTmp.cstr() );
	}

	return (CSphString)sNewValue;
}


//////////////////////////////////////////////////////////////////////////
// parse and set cluster options into hash from single string
void ClusterOptions_t::Parse ( const CSphString & sOptions )
{
	if ( !sOptions.IsEmpty() )
		sph::ParseKeyValues ( sOptions.cstr(), [this] ( CSphString&& sIdent, const CSphString& sValue ) {	m_hOptions.Add ( sValue, std::move(sIdent) ); }, ";" );
}

// get string of cluster options with semicolon delimiter
CSphString ClusterOptions_t::AsStr () const
{
	StringBuilder_c tBuf ( ";" );
	for ( const auto& tOpt : m_hOptions )
		tBuf.Sprintf ( "%s=%s", tOpt.first.cstr(), tOpt.second.cstr() );
	return (CSphString)tBuf;
}

bool ClusterOptions_t::IsEmpty() const noexcept
{
	return m_hOptions.IsEmpty();
}

//////////////////////////////////////////////////////////////////////////

bool ClusterDesc_t::Parse ( const bson::Bson_c& tBson, const CSphString& sName, CSphString& sWarning )
{
	using namespace bson;
	if ( sName.IsEmpty() )
		return TlsMsg::Err ( "empty cluster name" );

	m_sName = sName;

	m_dClusterNodes.Reset();
	Bson_c tNodes { tBson.ChildByName ( "nodes" ) };
	if ( tNodes.IsString() ) // old config - all nodes in one line, ','-separated
		sphSplit ( m_dClusterNodes, String ( tNodes ).cstr(), "," );
	else
		tNodes.ForEach ( [this] ( const NodeHandle_t& tNode ) { m_dClusterNodes.Add ( String ( tNode ) ); } );

	m_tOptions.m_hOptions.Reset();
	Bson_c tOptions { tBson.ChildByName ( "options" ) };
	if ( tOptions.IsString() ) // old config - all options in one line, need to be parsed
		m_tOptions.Parse ( String ( tOptions ) );
	else
		tOptions.ForEach ( [this] ( CSphString&& sName, const NodeHandle_t& tNode ) { m_tOptions.m_hOptions.Add ( String ( tNode ), sName ); } );

	int iItem = 0;
	Bson_c ( tBson.ChildByName ( "indexes" ) ).ForEach ( [this,&iItem,&sWarning] ( const NodeHandle_t& tNode ) {
		if ( IsString(tNode ) )
			m_hIndexes.Add ( String ( tNode ));
		else
			sWarning.SetSprintf ( "table %d: name '%s' should be a string, skipped", iItem, m_sName.cstr() );
		++iItem;
	} );

	m_iFilesSeqNo = Int ( tBson.ChildByName ( "files_seqno" ) );
	m_bSelfBootstrapOnStartup = Bool ( tBson.ChildByName ( "self_bootstrap_on_startup" ), false );
	m_bLacksRows = Bool ( tBson.ChildByName ( "lacks_rows" ), false );
	m_sPath = String ( tBson.ChildByName ( "path" ) );
	m_sUser = String ( tBson.ChildByName ( "user" ) );

	return true;
}

void operator<< ( JsonEscapedBuilder& tOut, const ClusterOptions_t& tOptions )
{
	auto _ = tOut.ObjectW();
	for ( const auto& tOpt : tOptions.m_hOptions )
	{
		if ( tOpt.first == "pc.bootstrap" ) // we always skip pc.bootstrap when store value into json
			continue;

		tOut.NamedString ( tOpt.first.cstr(), tOpt.second );
	}
}

void ClusterDesc_t::Save ( JsonEscapedBuilder& tOut ) const
{
	tOut.Named ( m_sName.cstr() );
	auto _0 = tOut.ObjectW();
	if ( !m_dClusterNodes.IsEmpty() )
	{
		tOut.Named ( "nodes" );
		auto _1 = tOut.Array();
		for_each ( m_dClusterNodes, [&tOut] ( const auto& sNode ) { tOut.String ( sNode ); } );
	}
	if ( !m_tOptions.IsEmpty() )
		tOut.NamedVal ( "options", m_tOptions );
	if ( !m_hIndexes.IsEmpty() )
	{
		tOut.Named ( "indexes" );
		auto _1 = tOut.Array();
		for_each ( m_hIndexes, [&tOut] ( const auto& tIndex ) { tOut.String ( tIndex.first ); } );
	}
	if ( m_iFilesSeqNo > 0 )
		tOut.NamedVal ( "files_seqno", m_iFilesSeqNo );
	tOut.NamedValNonDefault ( "self_bootstrap_on_startup", m_bSelfBootstrapOnStartup, false );
	tOut.NamedValNonDefault ( "lacks_rows", m_bLacksRows, false );
	tOut.NamedStringNonEmpty ( "path", m_sPath );
	tOut.NamedStringNonEmpty ( "user", m_sUser );
}

//////////////////////////////////////////////////////////////////////////

bool IndexDescDistr_t::Parse ( const bson::Bson_c& tBson, CSphString& sWarning )
{
	using namespace bson;
	Bson_c ( tBson.ChildByName ( "locals" ) ).ForEach ( [this,&sWarning] ( const NodeHandle_t& tNode ) {
		if ( !IsString(tNode) )
		{
			sWarning = "lists of local tables must only contain strings, skipped";
			return;
		}
		m_dLocals.Add ( String ( tNode ) );
	} );
	Bson_c ( tBson.ChildByName ( "agents" ) ).ForEach ( [this, &sWarning] ( const NodeHandle_t& tNode ) {
		AgentConfigDesc_t& tNew = m_dAgents.Add();
		auto tBson = bson::Bson_c { tNode };
		tNew.m_sConfig = String ( tBson.ChildByName ( "config" ) );
		tNew.m_bBlackhole = Bool ( tBson.ChildByName ( "blackhole" ) );
		tNew.m_bPersistent = Bool ( tBson.ChildByName ( "persistent" ) );
	} );
	m_iAgentConnectTimeout = Int ( tBson.ChildByName( "agent_connect_timeout" ));
	m_iAgentQueryTimeout = Int ( tBson.ChildByName ( "agent_query_timeout" ) );
	m_iAgentRetryCount = Int ( tBson.ChildByName ( "agent_retry_count" ) );
	m_bDivideRemoteRanges = Bool ( tBson.ChildByName ( "divide_remote_ranges" ) );
	m_sHaStrategy = String ( tBson.ChildByName ( "ha_strategy" ), {} );
	return true;
}

void operator<< ( JsonEscapedBuilder& tOut, const AgentConfigDesc_t& tAgent )
{
	auto _ = tOut.ObjectW();
	tOut.NamedString ( "config", tAgent.m_sConfig );
	tOut.NamedVal ( "blackhole", tAgent.m_bBlackhole );
	tOut.NamedVal ( "persistent", tAgent.m_bPersistent );
}

static void SaveDist ( JsonEscapedBuilder& tOut, const IndexDescDistr_t& tDesc )
{
	if ( !tDesc.m_dLocals.IsEmpty() )
	{
		tOut.Named ( "locals" );
		auto _ = tOut.Array();
		for_each ( tDesc.m_dLocals, [&tOut] ( const auto& sNode ) { tOut.String ( sNode ); } );
	}
	if ( !tDesc.m_dAgents.IsEmpty() )
	{
		tOut.Named ( "agents" );
		auto _ = tOut.Array();
		for_each ( tDesc.m_dAgents, [&tOut] ( const auto& sNode ) { tOut << sNode; } );
	}

	tOut.NamedValNonDefault ( "agent_connect_timeout", tDesc.m_iAgentConnectTimeout, 0 );
	tOut.NamedValNonDefault ( "agent_query_timeout", tDesc.m_iAgentQueryTimeout, 0 );
	tOut.NamedValNonDefault ( "agent_retry_count", tDesc.m_iAgentRetryCount, 0 );
	tOut.NamedVal ( "divide_remote_ranges", tDesc.m_bDivideRemoteRanges );
	tOut.NamedStringNonDefault ( "ha_strategy", tDesc.m_sHaStrategy, {} );
}

void IndexDescDistr_t::Save ( JsonEscapedBuilder& tOut ) const
{
	auto _0 = tOut.ObjectW();
	tOut.NamedString ( "type", GetIndexTypeName ( IndexType_e::DISTR ) );
	SaveDist ( tOut, *this );
}


void IndexDescDistr_t::Save ( CSphConfigSection & hIndex ) const
{
	for ( const auto & i : m_dLocals )
		hIndex.AddEntry ( "local", i.cstr() );

	for ( const auto & i : m_dAgents )
	{
		const char * szConf = i.m_sConfig.cstr();

		if ( i.m_bBlackhole )
			hIndex.AddEntry ( "agent_blackhole", szConf );
		else if ( i.m_bPersistent )
			hIndex.AddEntry ( "agent_persistent", szConf );
		else
			hIndex.AddEntry ( "agent", szConf );
	}

	CSphString sTmp;
	if ( m_iAgentConnectTimeout>0 )
		hIndex.AddEntry ( "agent_connect_timeout",	sTmp.SetSprintf ( "%d", m_iAgentConnectTimeout ).cstr() );
	if ( m_iAgentQueryTimeout>0 )
		hIndex.AddEntry ( "agent_query_timeout",	sTmp.SetSprintf ( "%d", m_iAgentQueryTimeout ).cstr() );
	if ( m_iAgentRetryCount > 0 )
		hIndex.AddEntry ( "agent_retry_count",		sTmp.SetSprintf ( "%d", m_iAgentRetryCount ).cstr() );

	hIndex.AddEntry ( "divide_remote_ranges",	m_bDivideRemoteRanges ? "1" : "0" );

	if ( !m_sHaStrategy.IsEmpty() )
		hIndex.AddEntry ( "ha_strategy",		m_sHaStrategy.cstr() );
}

//////////////////////////////////////////////////////////////////////////

bool IndexDesc_t::Parse ( const bson::Bson_c& tBson, const CSphString& sName, CSphString & sWarning )
{
	using namespace bson;
	if ( sName.IsEmpty() )
		return TlsMsg::Err ( "empty table name" );

	CSphString sNameError;
	if ( !sphValidateTableName ( sName.cstr(), IdentifierValidation_e::ALLOW_LEADING_DIGIT_AND_PATH_PUNCTUATION, sNameError ) )
		return TlsMsg::Err ( "invalid table name '%s': %s", sName.cstr(), sNameError.cstr() );

	m_sName = sName;

	CSphString sType = String ( tBson.ChildByName ( "type" ) );
	m_eType = TypeOfIndexConfig ( sType );
	if ( m_eType == IndexType_e::ERROR_ )
		return TlsMsg::Err ( "type '%s' is invalid", sType.cstr() );

	if ( m_eType != IndexType_e::DISTR && m_eType != IndexType_e::SHARD )
	{
		m_sPath = String ( tBson.ChildByName ( "path" ) );
		MakeRelativePath ( m_sPath );
		m_iShardLayoutVersion = Int ( tBson.ChildByName ( "shard_layout_version" ) );
		return true;
	}

	if ( m_eType == IndexType_e::SHARD )
	{
		auto tPath = tBson.ChildByName ( "path" );
		m_sPath = String ( tPath );
		if ( IsNullNode ( tPath ) || m_sPath.IsEmpty() )
			return TlsMsg::Err ( "table %s: path is missing", m_sName.cstr() );
		MakeRelativePath ( m_sPath );
	}

	bool bParseOk = m_tDistr.Parse ( tBson, sWarning );
	if ( TlsMsg::HasErr() )
		TlsMsg::Err ( "table %s: %s", m_sName.cstr(), TlsMsg::szError() );

	if ( !sWarning.IsEmpty() )
		sWarning.SetSprintf ( "table %s: %s", m_sName.cstr(), sWarning.cstr() );

	return bParseOk;
}

void IndexDesc_t::Save ( JsonEscapedBuilder& tOut ) const
{
	tOut.Named ( m_sName.cstr() );
	if ( m_eType == IndexType_e::DISTR )
		return m_tDistr.Save ( tOut );

	auto _ = tOut.ObjectW();
	tOut.NamedString ("type", GetIndexTypeName ( m_eType ) );
	CSphString sPath = m_sPath;
	tOut.NamedString ( "path", StripPath ( sPath ) );
	tOut.NamedValNonDefault ( "shard_layout_version", m_iShardLayoutVersion );
	if ( m_eType == IndexType_e::SHARD )
		SaveDist ( tOut, m_tDistr );
}


void IndexDesc_t::Save ( CSphConfigSection & hIndex ) const
{
	hIndex.Add ( CSphVariant ( GetIndexTypeName ( m_eType ) ), "type" );

	if ( m_eType==IndexType_e::DISTR )
		m_tDistr.Save (hIndex);
	else if ( m_eType==IndexType_e::SHARD )
	{
		hIndex.Add ( CSphVariant ( m_sPath.cstr() ), "path" );
		m_tDistr.Save ( hIndex );
	}
	else
	{
		hIndex.Add ( CSphVariant ( m_sPath.cstr() ), "path" );
		if ( m_iShardLayoutVersion )
			hIndex.Add ( CSphVariant ( SphSprintf ( INT64_FMT, m_iShardLayoutVersion ).cstr() ), "shard_layout_version" );

		// dummy
		hIndex.Add ( CSphVariant ( "text" ), "rt_field" );
		hIndex.Add ( CSphVariant ( "gid" ), "rt_attr_uint" );
	}
}

//////////////////////////////////////////////////////////////////////////

// reads and parses manticore.json; dJsonText and dBson stay empty if there is no file
static bool ReadJsonFile ( const CSphString& sConfigPath, CSphFixedVector<char>& dJsonText, CSphVector<BYTE>& dBson, CSphString& sError )
{
	if ( !sphIsReadable ( sConfigPath, nullptr ) )
		return true;

	CSphAutoreader tConfigFile;
	if ( !tConfigFile.Open ( sConfigPath, sError ) )
		return false;

	int iSize = (int)tConfigFile.GetFilesize();
	if ( !iSize )
	{
		sError = "file is empty";
		return false;
	}

	dJsonText.Reset ( iSize + 2 );
	auto iRead = (int64_t)sphReadThrottled ( tConfigFile.GetFD(), dJsonText.begin(), iSize );
	if ( iRead != iSize )
		return false;

	if ( tConfigFile.GetErrorFlag() )
	{
		sError = tConfigFile.GetErrorMessage();
		return false;
	}

	CSphFixedVector<char>::POLICY_T::Zero ( dJsonText.begin() + iSize, 2 ); // safe gap

	return sphJsonParse ( dBson, dJsonText.begin(), false, false, false, sError );
}

// read info about cluster and indexes from manticore.json and validate data
static bool ConfigRead ( const CSphString& sConfigPath, CSphVector<ClusterDesc_t>& dClusters, CSphVector<IndexDesc_t>& dIndexes, CSphString& sError )
{
	CSphFixedVector<char> dJsonText { 0 };
	CSphVector<BYTE> dBson;
	if ( !ReadJsonFile ( sConfigPath, dJsonText, dBson, sError ) )
		return false;

	if ( dJsonText.IsEmpty() )
		return true;

	using namespace bson;
	Bson_c tBson ( dBson );
	if ( tBson.IsEmpty() || !tBson.IsAssoc() )
	{
		sError = "Something wrong read from json config - it is either empty, either not root object.";
		return false;
	}

	LoadCompatHttp ( (const char*)dJsonText.Begin() );

	Bson_c ( tBson.ChildByName ( "indexes" ) ).ForEach ( [&dIndexes] ( CSphString&& sName, const NodeHandle_t& tNode ) {

		Bson_c tNodeBson { tNode };

		IndexDesc_t tIndex;
		CSphString sWarning;
		if ( !tIndex.Parse ( tNodeBson, sName, sWarning ) )
		{
			sphWarning ( "table '%s'(%d) error: %s", sName.cstr(), dIndexes.GetLength(), TlsMsg::szError() );
			return;
		}

		if ( !sWarning.IsEmpty() )
			sphWarning ( "table '%s'(%d) warning: %s", sName.cstr(), dIndexes.GetLength(), sWarning.cstr() );

		int iExists = dIndexes.GetFirst ( [&] ( const IndexDesc_t& tItem ) {
			return tItem.m_sName == tIndex.m_sName || ( !tItem.m_sPath.IsEmpty() && !tIndex.m_sPath.IsEmpty() && tItem.m_sPath == tIndex.m_sPath );
		} );

		if ( iExists != -1 )
		{
			const IndexDesc_t& tItem = dIndexes[iExists];
			sphWarning ( "table with the same %s already exists: %s, %s, SKIPPED", ( tItem.m_sName == tIndex.m_sName ? "name" : "path" ), tIndex.m_sName.scstr(), tIndex.m_sPath.scstr() );
			return;
		}

		dIndexes.Add ( tIndex );
	} );


	// check clusters
	Bson_c ( tBson.ChildByName ( "clusters" ) ).ForEach ( [&dClusters] ( CSphString&& sName, const NodeHandle_t& tNode ) {

		Bson_c tNodeBson { tNode };
		ClusterDesc_t tCluster;
		CSphString sClusterWarning;
		bool bParsed = tCluster.Parse ( tNodeBson, sName, sClusterWarning );

		if ( !sClusterWarning.IsEmpty() )
			sphWarning ( "cluster '%s': %s", tCluster.m_sName.cstr(), sClusterWarning.cstr() );

		if ( !bParsed )
		{
			sphWarning ( "cluster '%s': disabled at JSON config, %s", tCluster.m_sName.cstr(), TlsMsg::szError() );
			return;
		}

		int iExists = dClusters.GetFirst ( [&] ( const ClusterDesc_t& tItem ) { return ( tItem.m_sName == tCluster.m_sName || tItem.m_sPath == tCluster.m_sPath ); } );
		if ( iExists != -1 )
		{
			const ClusterDesc_t& tItem = dClusters[iExists];
			sphWarning ( "cluster with the same %s already exists: %s, %s, SKIPPED", ( tItem.m_sName == tCluster.m_sName ? "name" : "path" ), tCluster.m_sName.scstr(), tCluster.m_sPath.scstr() );
			return;
		}

		dClusters.Add ( tCluster );
	} );

	sphLogDebug ( "config loaded, tables %d, clusters %d", dIndexes.GetLength(), dClusters.GetLength() );
	return true;
}

static bool ConfigWrite ( const CSphString & sConfigPath, const CSphVector<ClusterDesc_t> & dClusters, const CSphVector<IndexDesc_t> & dIndexes, CSphString & sError )
{
	JsonEscapedBuilder tOut;
	tOut.ObjectWBlock();
	tOut.Named ( "clusters" );
	{
		auto _ = tOut.Object();
		for_each ( dClusters, [&tOut] ( const auto& tCluster ) { tCluster.Save ( tOut ); } );
	}
	tOut.Named ( "indexes" );
	{
		auto _ = tOut.Object();
		for_each ( dIndexes, [&tOut] ( const auto& tIndex ) { tIndex.Save ( tOut ); } );
	}
	SaveCompatHttp ( tOut );

	tOut.FinishBlocks();

	CSphString sNew;
	sNew.SetSprintf ( "%s.new", sConfigPath.cstr() );

	CSphAutofile tNewFile;
	if ( tNewFile.Open ( sNew, SPH_O_NEW, sError, true )<0 )
		return false;

	assert ( bson::ValidateJson ( tOut.cstr() ) );
	if ( !sphWriteThrottled ( tNewFile.GetFD(), tOut.cstr(), tOut.GetLength(), sNew.cstr(), sError ) )
		return false;

	if ( !sphFsync ( tNewFile.GetFD() ) )
	{
		sError.SetSprintf ( "failed to sync JSON config '%s': %s", sNew.cstr(), strerrorm(errno) );
		return false;
	}

#if !_WIN32
	CSphAutofile tDir;
	if ( tDir.Open ( g_sDataDir, SPH_O_READ, sError )<0 )
		return false;
#endif

	// Replacing the file directly keeps the previous config available until the new one is ready.
	tNewFile.SetPersistent();
	tNewFile.Close();

	if ( sph::rename ( sNew.cstr(), sConfigPath.cstr() ) )
	{
		sError.SetSprintf ( "failed to replace JSON config '%s': %s", sConfigPath.cstr(), strerrorm(errno) );
		unlink ( sNew.cstr() );
		return false;
	}

#if !_WIN32
	// The new config is already in use, and an error here would make CREATE roll back the table.
	// Without the directory sync, a power loss can only bring back the previous config.
	if ( !sphFsync ( tDir.GetFD() ) )
		sphWarning ( "failed to sync JSON config directory '%s' after replacing the config: %s", g_sDataDir.cstr(), strerrorm(errno) );
#endif

	sphLogDebug ( "config saved, tables %d, clusters %d", dIndexes.GetLength(), dClusters.GetLength() );

	return true;
}

// ClientSession_c::Execute -> HandleMysqlImportTable -> AddExistingIndexConfigless -> ConfiglessPreloadIndex
// ServiceMain -> ConfigureAndPreload -> ConfigureAndPreloadConfiglessIndexes -> ConfiglessPreloadIndex
static ESphAddIndex ConfiglessPreloadIndex ( const IndexDesc_t & tIndex, StrVec_t & dWarnings, CSphString & sError )
{
	assert ( IsConfigless() );
	CSphConfigSection hIndex;
	tIndex.Save(hIndex);

	ESphAddIndex eAdd = ConfigureAndPreloadIndex ( hIndex, tIndex.m_sName.cstr(), dWarnings, sError );
	if ( eAdd==ADD_ERROR )
		dWarnings.Add ( "disabled at the JSON config" );

	return eAdd;
}


// a directory with this file is thrown away if the daemon dies before it has removed the file or the directory itself:
// the next table of that name may delete its files, unless the config has such a table
static CSphString GetDiscardMarker ( const CSphString & sDir )
{
	return SphSprintf ( "%s/discard.marker", sDir.cstr() );
}


static bool MarkForDiscard ( const CSphString & sDir, CSphString & sError )
{
	CSphAutofile tMarker;
	if ( tMarker.Open ( GetDiscardMarker ( sDir ), SPH_O_NEW, sError )<0 )
		return false;

	tMarker.SetPersistent();
	return true;
}


static void UnmarkForDiscard ( const CSphString & sDir )
{
	::unlink ( GetDiscardMarker ( sDir ).cstr() );
}


// what a RENAME or a copy left when the daemon died. The config says which directories are tables
static void RemoveUnfinishedTableDirs () REQUIRES_SHARED ( g_tCfgIndexesLock )
{
	// not always the name of the table: names with special characters are encoded
	sph::StringSet hTableDirs;
	for ( const IndexDesc_t & tIndex : g_dCfgIndexes )
	{
		CSphString sDirName = sphGetExistingConfiglessTablePath ( g_sDataDir, tIndex.m_sName );
		StripPath ( sDirName );
		hTableDirs.Add ( sDirName );
	}

	for ( const CSphString & sFound : FindFiles ( SphSprintf ( "%s/*", g_sDataDir.cstr() ).cstr(), true ) )
	{
		// directories are found with a slash at the end, which would leave no name to look for
		if ( !sFound.Ends ( "/" ) )
			continue;

		const CSphString sDir = sFound.SubString ( 0, sFound.Length()-1 );
		if ( !sphIsReadable ( GetDiscardMarker ( sDir ) ) )
			continue;

		CSphString sDirName = sDir;
		StripPath ( sDirName );
		if ( hTableDirs[sDirName] )
		{
			UnmarkForDiscard ( sDir );
			continue;
		}

		CSphString sError;
		if ( DeleteTableDirFiles ( sDir, sError ) )
			sphInfo ( "removed the directory '%s', left by an unfinished RENAME or copy of a table", sDir.cstr() );
		else
			sphWarning ( "failed to remove the directory of an unfinished table: %s", sError.cstr() );
	}
}


// load indexes got from JSON config on daemon indexes preload (part of ConfigureAndPreload work done here)
// ServiceMain -> ConfigureAndPreload -> ConfigureAndPreloadConfiglessIndexes
void ConfigureAndPreloadConfiglessIndexes ( int & iValidIndexes, int & iCounter ) REQUIRES ( MainThread )
{
	// assume g_dCfgIndexes has all locals, then all distributed. Otherwise, distr with yet invisible local agents will fail to load!
	assert ( IsConfigless() );
	SccRL_t tCfgRLock { g_tCfgIndexesLock };
	RemoveUnfinishedTableDirs();
	for ( const IndexDesc_t & tIndex : g_dCfgIndexes )
	{
		CSphString sError;
		StrVec_t dWarnings;
		auto pDesc = PublishSystemInfo ( "PRELOAD" );
		pDesc->m_dCrashIndex = FromStr ( tIndex.m_sName );
		ESphAddIndex eAdd = ConfiglessPreloadIndex ( tIndex, dWarnings, sError );
		iValidIndexes += ( eAdd==ADD_ERROR ? 0 : 1 );
		iCounter += ( eAdd== ADD_NEEDLOAD ? 1 : 0 );

		for ( const auto & i : dWarnings )
			sphWarning ( "table '%s': %s", tIndex.m_sName.cstr(), i.cstr() );

		if ( eAdd==ADD_ERROR )
			sphWarning ( "table '%s': %s - NOT SERVING", tIndex.m_sName.cstr(), sError.cstr() );
	}
}

static bool HasConfigLocal ( const CSphString & sName )
{
	SccRL_t tCfgRLock { g_tCfgIndexesLock };
	return g_dCfgIndexes.Contains ( bind ( &IndexDesc_t::m_sName ), sName );
}

// collect local indexes that should be saved into JSON config
static void CollectLocalIndexesInt ( CSphVector<IndexDesc_t> & dIndexes )
{
	if ( !IsConfigless() )
		return;

	assert ( g_pLocalIndexes );
	ServedSnap_t hLocals = g_pLocalIndexes->GetHash();
	for ( const auto & tIt : *hLocals )
	{
		assert ( tIt.second );
		IndexDesc_t & tIndex = dIndexes.Add();
		tIndex.m_sName = tIt.first;
		tIndex.m_sPath = tIt.second->m_sIndexPath;
		tIndex.m_eType = tIt.second->m_eType;
		tIndex.m_iShardLayoutVersion = tIt.second->m_iShardLayoutVersion;
	}

	SmallStringHash_T<IndexDesc_t*> hConfigLocal;
	SccRL_t tCfgRLock { g_tCfgIndexesLock };
	for_each ( g_dCfgIndexes, [&hConfigLocal] ( IndexDesc_t& tDesc )
	{
		if ( tDesc.m_eType!=IndexType_e::DISTR && tDesc.m_eType!=IndexType_e::SHARD )
			hConfigLocal.Add ( &tDesc, tDesc.m_sName );
	});
	for_each ( *hLocals, [&hConfigLocal] ( auto& tIt ) { hConfigLocal.Delete ( tIt.first ); } );

	// keep indexes loaded from JSON but disabled due to errors
	for_each ( hConfigLocal, [&dIndexes] ( auto& tIt ) { assert ( tIt.second); dIndexes.Add ( *tIt.second ); } );
}


// collect distributed indexes that should be saved into JSON config
static void CollectDistIndexesInt ( CSphVector<IndexDesc_t> & dIndexes )
{
	if ( !IsConfigless() )
		return;

	assert ( g_pDistIndexes );
	auto pDistSnapshot = g_pDistIndexes->GetHash();
	for ( auto& tIt : *pDistSnapshot )
	{
		IndexDesc_t & tIndex = dIndexes.Add();
		tIndex.m_sName = tIt.first;
		tIndex.m_eType = tIt.second->GetType();
		tIndex.m_tDistr = GetDistributedDesc ( *tIt.second );
		if ( auto pShard = AsShard ( tIt.second.Ptr() ) )
			tIndex.m_sPath = pShard->m_sIndexPath;
	}
}


StrVec_t GetSavedTableNames()
{
	// from the file and not from the tables in memory: a table which failed to load is only there
	CSphFixedVector<char> dJsonText { 0 };
	CSphVector<BYTE> dBson;
	CSphString sError;
	StrVec_t dNames;
	if ( !ReadJsonFile ( g_sConfigPath, dJsonText, dBson, sError ) )
		sphWarning ( "failed to read %s: %s", g_sConfigPath.cstr(), sError.cstr() );
	else if ( !dJsonText.IsEmpty() )
		bson::Bson_c ( bson::Bson_c ( dBson ).ChildByName ( "indexes" ) ).ForEach ( [&dNames] ( CSphString&& sName, const bson::NodeHandle_t& ) { dNames.Add ( sName ); } );
	return dNames;
}


std::unique_ptr<FilenameBuilder_i> CreateFilenameBuilder ( const char * szIndex )
{
	if ( IsConfigless() )
		return std::make_unique<FilenameBuilder_c>(szIndex);

	return nullptr;
}


static bool SetupConfiglessMode ( const CSphConfig & hConf, const CSphString & sConfigFile, CSphString & sError )
{
	const CSphConfigSection & hSearchd = hConf["searchd"]["searchd"];

	if ( !hSearchd.Exists("data_dir") )
		return false;

	g_sDataDir = hSearchd["data_dir"].strval();

	if ( !sphDirExists ( g_sDataDir.cstr(), &sError ) )
	{
		sError.SetSprintf ( "%s; make sure it is accessible or remove data_dir from the config file", sError.cstr() );
		return false;
	}

	if ( hConf.Exists("index") )
	{
		sError.SetSprintf ( "'data_dir' cannot be mixed with table declarations in '%s'", sConfigFile.cstr() );
		return false;
	}

	if ( hConf.Exists("source") )
	{
		sError.SetSprintf ( "'data_dir' cannot be mixed with source declarations in '%s'", sConfigFile.cstr() );
		return false;
	}

	SetIndexFilenameBuilder ( CreateFilenameBuilder );

	return true;
}

static const char * g_sJsonConfName = "manticore.json";

// load data from JSON config on daemon start
bool LoadConfigInt ( const CSphConfig & hConf, const CSphString & sConfigFile, CSphString & sError ) REQUIRES (MainThread)
{
	const CSphConfigSection & hSearchd = hConf["searchd"]["searchd"];

	g_bConfigless = hSearchd.Exists("data_dir");
	if ( !g_bConfigless )
		return true;

	if ( !SetupConfiglessMode ( hConf, sConfigFile, sError ) )
		return false;

	// node with empty incoming addresses works as GARB - does not affect FC
	// might hung on pushing 1500 transactions
	ReplicationSetIncoming ( hSearchd.GetStr ( "node_address" ) );

	// check data_dir exists and could write there
	if ( !CheckPath ( g_sDataDir, true, sError ) )
		return false;

	g_sConfigPath.SetSprintf ( "%s/%s", g_sDataDir.cstr(), g_sJsonConfName );
	
	// check that file is readable in case it exists
	if ( sphFileExists ( g_sConfigPath.cstr(), nullptr ) && !sphIsReadable ( g_sConfigPath.cstr(), &sError ) )
	{
		sError.SetSprintf ( "failed to use JSON config %s: %s", g_sConfigPath.cstr(), sError.cstr() );
		return false;
	}

	SccWL_t tCfgWLock { g_tCfgIndexesLock };
	// reset index and cluster descs on restart (watchdog resurrect)
	g_dCfgClusters.Reset();
	g_dCfgIndexes.Reset();
	if ( !ConfigRead ( g_sConfigPath, g_dCfgClusters, g_dCfgIndexes, sError ) )
	{
		sError.SetSprintf ( "failed to use JSON config %s: %s", g_sConfigPath.cstr(), sError.cstr() );
		return false;
	}

	return true;
}


void SealConfig()
{
	SccWL_t tSeal { g_tConfigSealLock };
	ScopedCoroMutex_t tSaving ( g_tSaveInProgress );
	g_bConfigSealed = true;
}

ConfigChange_c::ConfigChange_c()
{
	g_tConfigSealLock.ReadLock();
}

ConfigChange_c::~ConfigChange_c()
{
	g_tConfigSealLock.Unlock();
}

bool ConfigChange_c::IsAllowed ( CSphString & sError ) const
{
	if ( g_bConfigSealed )
		sError = CONFIG_SEALED_ERROR;
	return !g_bConfigSealed;
}

bool SaveConfigInt ( CSphString & sError )
{
	return Threads::CallCoroutineRes ( [&sError]
	{

	ScopedCoroMutex_t tSaving ( g_tSaveInProgress );

	if ( !ReplicationEnabled() && !IsConfigless() )
		return true;

	if ( g_bConfigSealed )
	{
		sError = CONFIG_SEALED_ERROR;
		return false;
	}

	// save clusters and their indexes into JSON config on daemon shutdown
	auto dClusters = ReplicationCollectClusters ();

	CSphVector<IndexDesc_t> dIndexes;
	CollectLocalIndexesInt ( dIndexes );
	CollectDistIndexesInt ( dIndexes );

	if ( !ConfigWrite ( g_sConfigPath, dClusters, dIndexes, sError ) )
	{
		sphWarning ( "%s", sError.cstr() );
		return false;
	}

	return true;
	});
}

//////////////////////////////////////////////////////////////////////////

void KeepTableDir ( const CSphString & sIndex )
{
	UnmarkForDiscard ( GetPathForNewIndex ( sIndex ) );
}


static bool PrepareDirForNewIndex ( CSphString & sPath, CSphString & sIndexPath, const CSphString & sIndexName, CSphString & sError )
{
	CSphString sNewPath = GetPathForNewIndex(sIndexName);
	CSphString sPhysicalName = sNewPath;
	StripPath ( sPhysicalName );
	CSphString sNewIndexPath;
	sNewIndexPath.SetSprintf ( "%s/%s", sNewPath.cstr(), sPhysicalName.cstr() );

	if ( g_pLocalIndexes )
	{
		ServedSnap_t hLocals = g_pLocalIndexes->GetHash();
		for ( const auto & tIt : *hLocals )
			if ( tIt.first!=sIndexName && tIt.second && tIt.second->m_sIndexPath==sNewIndexPath )
			{
				sError.SetSprintf ( "physical table-name collision between '%s' and '%s'", sIndexName.cstr(), tIt.first.cstr() );
				return false;
			}
	}

	StringBuilder_c sRes;
	sRes << sNewPath;

	// what is left of a RENAME or a copy which the daemon did not survive
	if ( sphIsReadable ( GetDiscardMarker ( sNewPath ) ) && IndexIsServed ( sIndexName )==NOTSERVED && !HasConfigLocal ( sIndexName ) )
	{
		CSphString sWhy;
		if ( !DeleteTableDirFiles ( sNewPath, sWhy ) )
			sphWarning ( "table '%s': %s", sIndexName.cstr(), sWhy.cstr() );
	}

	if ( sphDirExists ( sRes.cstr() ) )
	{
		StringBuilder_c sMask;
		sMask << sRes.cstr() << "/*";
		StrVec_t dFiles = FindFiles ( sMask.cstr() );
		if ( dFiles.GetLength() )
		{
			bool bLockFileLeft = dFiles.GetLength()==1 && dFiles[0].Ends (".lock");
			if ( !bLockFileLeft )
			{
				sError.SetSprintf ( "directory is not empty: %s", sRes.cstr() );
				return false;
			}
		}
	}
	else if ( !MkDir ( sRes.cstr() ) )
	{
		sError.SetSprintf ( "can't create directory: %s", sRes.cstr() );
		return false;
	}

	sRes << "/";
	sPath = sRes.cstr();
	sRes << sPhysicalName;
	sIndexPath = sRes.cstr();

	return true;
}

using OptInt_t = std::optional<int>;
// the files already copied, by the name the source had them under
struct CopiedFiles : SmallStringHash_T<CSphSavedFile>
{
	bool m_bChunkNames = false; // RENAME names the files the way CREATE TABLE and ATTACH do
};

static bool CopyExternalFile ( const CSphString & sSrcPath, const CSphString & sDstPath, const char * sDstName, OptInt_t iPostfix, OptInt_t iChunk, CSphSavedFile & tExternal, CopiedFiles & hCopied, CSphString & sError )
{
	CSphString sFromFile = tExternal.m_sFilename;
	const CSphSavedFile * pDstExternal = hCopied ( sFromFile );
	if ( pDstExternal )
	{
		tExternal = *pDstExternal;
		return true;
	}

	assert ( sDstName && !sSrcPath.IsEmpty() && !sDstPath.IsEmpty() && !tExternal.m_sFilename.IsEmpty() );

	StringBuilder_c sFile;
	if ( hCopied.m_bChunkNames )
	{
		// the first name of chunk 0 is the one a new table takes, so ATTACH, which renamed tables before, started at 1
		const int iSuffix = iPostfix.value_or ( 0 );
		int iFile = iSuffix ? 0 : 1;
		CSphString sName = GetExternalName ( sDstPath.SubString ( 0, sDstPath.Length()-1 ), sDstName, iSuffix, iFile );
		sFile << StripPath ( sName ).cstr();
	} else
	{
		sFile << sDstName;
		if ( iPostfix.has_value() )
			sFile.Appendf ( "_chunk%d", iPostfix.value() );
		if ( iChunk.has_value() )
			sFile.Appendf ( "_%d", iChunk.value() );
		sFile << ".txt";
	}

	CSphString sDst;
	sDst.SetSprintf ( "%s%s", sDstPath.cstr(), sFile.cstr() );

	CSphString sSrc;
	if ( !IsPathAbsolute ( tExternal.m_sFilename ) )
		sSrc.SetSprintf ( "%s%s", sSrcPath.cstr(), tExternal.m_sFilename.cstr() );
	else
		sSrc = tExternal.m_sFilename;

	if ( !CopyFile ( sSrc.cstr(), sDst.cstr(), sError ) )
		return false;

	if ( !tExternal.Collect ( sDst.cstr(), &sError ) )
		return false;

	tExternal.m_sFilename = sFile.cstr();
	hCopied.Add ( tExternal, sFromFile );
	return true;
}

static JsonObj_c DumpFileInfoWoName ( const CSphSavedFile & tInfo )
{
	JsonObj_c tInfoDump;
	tInfoDump.AddUint ( "size", tInfo.m_uSize );
	tInfoDump.AddUint ( "ctime", tInfo.m_uCTime );
	tInfoDump.AddUint ( "mtime", tInfo.m_uMTime );
	tInfoDump.AddUint ( "crc32", tInfo.m_uCRC32 );
	return tInfoDump;
}


static JsonObj_c DumpFileInfo ( const CSphSavedFile & tInfo )
{
	JsonObj_c tFileDump;
	tFileDump.AddStr ( "name", tInfo.m_sFilename );
	JsonObj_c tInfoDump;
	tInfoDump.AddUint ( "size", tInfo.m_uSize );
	tInfoDump.AddUint ( "ctime", tInfo.m_uCTime );
	tInfoDump.AddUint ( "mtime", tInfo.m_uMTime );
	tInfoDump.AddUint ( "crc32", tInfo.m_uCRC32 );
	tFileDump.AddItem ( "info", tInfoDump );
	return tFileDump;
}

static bool CopyExceptions ( const CSphString & sSrcPath, const CSphString & sDstPath, OptInt_t iPostfix, JsonObj_c & tTokSettings, CopiedFiles & hCopied, CSphString & sError )
{
	assert ( tTokSettings && tTokSettings.HasItem( "synonyms_file" ) && tTokSettings.GetItem( "synonyms_file" ).IsStr() );

	CSphSavedFile tExceptions;
	tExceptions.m_sFilename = tTokSettings.GetItem( "synonyms_file" ).StrVal();
	if ( !CopyExternalFile ( sSrcPath, sDstPath, "exceptions", iPostfix, std::nullopt, tExceptions, hCopied, sError ) )
		return false;

	tTokSettings.DelItem ( "synonyms_file" );
	tTokSettings.DelItem ( "syn_file_info" );
	tTokSettings.AddStr ( "synonyms_file", tExceptions.m_sFilename );
	JsonObj_c tFileInfo = DumpFileInfoWoName ( tExceptions );
	tTokSettings.AddItem ( "syn_file_info", tFileInfo );
	return true;
}

// copy multiple externals from the array object
static std::optional<JsonObj_c> CopyExternalFilesArray ( const CSphString & sSrcPath, const CSphString & sDstPath, OptInt_t iPostfix, const JsonObj_c & tInfos, const char * sItemName, CopiedFiles & hCopied, CSphString & sError)
{
	JsonObj_c tResArray ( true );
	for ( int i=0; i<tInfos.Size(); i++ )
	{
		JsonObj_c tItemName = tInfos[i].GetItem ( "name" );
		if ( !tItemName || !tItemName.IsStr() )
		{
			sError.SetSprintf ( "invalid %s", sItemName );
			return std::nullopt;
		}

		CSphSavedFile tFileInfo;
		tFileInfo.m_sFilename = tItemName.StrVal();
		if ( !CopyExternalFile ( sSrcPath, sDstPath, sItemName, iPostfix, i, tFileInfo, hCopied, sError ) )
			return std::nullopt;

		JsonObj_c tFileItem = DumpFileInfo ( tFileInfo );
		tResArray.AddItem ( tFileItem );
	}

	return tResArray;
}

static bool CopyWordforms ( const CSphString & sSrcPath, const CSphString & sDstPath, OptInt_t iPostfix, JsonObj_c & tDictSettings, CopiedFiles & hCopied, CSphString & sError )
{
	assert ( tDictSettings && tDictSettings.HasItem( "wordforms_file_infos" ) && tDictSettings.GetItem( "wordforms_file_infos" ).IsArray() && tDictSettings.GetItem( "wordforms_file_infos" ).Size()>0 );

	auto tWfDst = CopyExternalFilesArray ( sSrcPath, sDstPath, iPostfix, tDictSettings.GetItem( "wordforms_file_infos" ), "wordforms", hCopied, sError );
	if ( !tWfDst.has_value() )
		return false;

	tDictSettings.DelItem ( "wordforms_file_infos" );
	tDictSettings.AddItem ( "wordforms_file_infos", tWfDst.value() );

	return true;
}

static bool CopyStopwords ( const CSphString & sSrcPath, const CSphString & sDstPath, OptInt_t iPostfix, JsonObj_c & tDictSettings, CopiedFiles & hCopied, CSphString & sError )
{
	assert ( tDictSettings );

	// could by just stopwords without stopwords_file_infos
	if ( tDictSettings && !tDictSettings.HasItem( "stopwords_file_infos" ) )
	{
		assert ( tDictSettings.HasItem( "stopwords" ) && tDictSettings.GetItem( "stopwords" ).IsStr() );
		CSphString sStopwords = tDictSettings.GetItem( "stopwords" ).StrVal();
		StrVec_t dStops = sphSplit ( sStopwords.cstr(), sStopwords.Length(), " \t," );

		JsonObj_c tStopwordsInfo ( true );
		for ( const CSphString & sFile : dStops )
		{
			JsonObj_c tInfo;
			tInfo.AddStr ( "name", sFile );
			tStopwordsInfo.AddItem ( tInfo );
		};
		tDictSettings.AddItem ( "stopwords_file_infos", tStopwordsInfo );
	}

	assert ( tDictSettings.HasItem( "stopwords_file_infos" ) && tDictSettings.GetItem( "stopwords_file_infos" ).IsArray() && tDictSettings.GetItem( "stopwords_file_infos" ).Size()>0 );

	auto tStopsDst = CopyExternalFilesArray ( sSrcPath, sDstPath, iPostfix, tDictSettings.GetItem( "stopwords_file_infos" ), "stopwords", hCopied, sError );
	if ( !tStopsDst.has_value() )
		return false;

	StringBuilder_c sStopwords ( " " );
	for ( const JsonObj_c tFile : tStopsDst.value() )
	{
		assert ( tFile.HasItem ( "name" ) && tFile.GetItem ( "name" ).IsStr() );
		sStopwords << tFile.GetItem ( "name" ).SzVal();
	}
	tDictSettings.DelItem ( "stopwords" );
	tDictSettings.AddStr ( "stopwords", sStopwords.cstr() );
	tDictSettings.DelItem ( "stopwords_file_infos" );
	tDictSettings.AddItem ( "stopwords_file_infos", tStopsDst.value() );

	return true;
}


static bool CopyJiebaDict ( const CSphString & sSrcPath, const CSphString & sDstPath, OptInt_t iPostfix, JsonObj_c & tHeader, CopiedFiles & hCopied, CSphString & sError )
{
	const char * szDict = "jieba_user_dict_path";
	assert ( tHeader && tHeader.HasItem(szDict) && tHeader.GetItem(szDict).IsStr() );

	CSphSavedFile tJiebaDict;
	tJiebaDict.m_sFilename = tHeader.GetItem(szDict).StrVal();
	if ( !CopyExternalFile ( sSrcPath, sDstPath, szDict, iPostfix, std::nullopt, tJiebaDict, hCopied, sError ) )
		return false;

	tHeader.DelItem(szDict);
	tHeader.AddStr ( szDict, tJiebaDict.m_sFilename );
	return true;
}

static bool CopyHitless ( const CSphString & sSrcPath, const CSphString & sDstPath, OptInt_t iPostfix, JsonObj_c & tHeader, CopiedFiles & hCopied, CSphString & sError )
{
	const char * szHitless = "hitless_files";
	assert ( tHeader && tHeader.HasItem ( szHitless ) && tHeader.GetItem ( szHitless ).IsStr() );

	CSphString sHitless = tHeader.GetItem ( szHitless ).StrVal();
	if ( sHitless=="all" || sHitless=="none" )
		return true;

	StrVec_t dHitless = sphSplit ( sHitless.cstr(), sHitless.Length(), " \t," );
	StringBuilder_c sHitlessDst ( " " );

	int iFile = 0;
	for ( const auto & sFile : dHitless )
	{
		if ( sFile.IsEmpty() )
			continue;

		CSphSavedFile tHitless;
		tHitless.m_sFilename = sFile;
		if ( !CopyExternalFile ( sSrcPath, sDstPath, "hitless_words", iPostfix, iFile, tHitless, hCopied, sError ) )
			return false;

		++iFile;
		sHitlessDst << tHitless.m_sFilename;
	}

	tHeader.DelItem ( szHitless );
	tHeader.AddStr ( szHitless, sHitlessDst.cstr() );
	return true;
}


static std::optional<JsonObj_c> ReadJsonHeader ( const CSphString & sFilename, CSphString & sError )
{
	CSphAutofile tFile;
	if ( tFile.Open ( sFilename, SPH_O_READ, sError )<0 )
		return std::nullopt;

	int64_t iSize = tFile.GetSize();
	CSphFixedVector<char> sMeta { iSize + 2 }; // and zero-gap at the end
	if ( !tFile.Read ( sMeta.Begin(), iSize, sError ) )
		return std::nullopt;

	sMeta[iSize] = sMeta[iSize + 1] = '\0';
	JsonObj_c tMeta ( sMeta );
	if ( tMeta.GetError ( sMeta.Begin(), iSize, sError ) )
		return std::nullopt;

	return tMeta;
}

static bool WriteJsonHeader ( const CSphString & sFilename, const JsonObj_c & tMeta, CSphString & sError )
{
	CSphAutofile tFile;
	if ( tFile.Open ( sFilename, SPH_O_NEW, sError, true )<0 )
		return false;

	CSphString sDump = tMeta.AsString ( true );
	if ( !sphWriteThrottled ( tFile.GetFD(), sDump.cstr(), sDump.Length(), sFilename.cstr(), sError ) )
		return false;

	tFile.SetPersistent();
	return true;
}

// check for any external files and copy all available
static bool CopyExternalsFromHeader ( const CSphString & sSrcPath, const CSphString & sDstIndex, OptInt_t iPostfix, JsonObj_c & tHeader, CopiedFiles & hCopied, CSphString & sError )
{
	JsonObj_c tTokSettings = tHeader.GetItem ( "tokenizer_settings" );
	JsonObj_c tDictSettings = tHeader.GetItem ( "dictionary_settings" );

	bool bHasExceptions = tTokSettings && tTokSettings.HasItem( "synonyms_file" ) && tTokSettings.GetItem( "synonyms_file" ).IsStr();

	bool bHasStopwords = false;
	if ( tDictSettings && tDictSettings.HasItem( "stopwords_file_infos" ) )
	{
		JsonObj_c tStopwords = tDictSettings.GetItem( "stopwords_file_infos" );
		bHasStopwords = ( tStopwords.IsArray() && tStopwords.Size()>0 );
	}

	if ( !bHasStopwords && tDictSettings.HasItem( "stopwords" ) )
		bHasStopwords = tDictSettings.GetItem( "stopwords" ).IsStr();

	bool bHasWordforms = false;
	if ( tDictSettings && tDictSettings.HasItem( "wordforms_file_infos" ) )
	{
		JsonObj_c tWordforms = tDictSettings.GetItem( "wordforms_file_infos" );
		bHasWordforms = ( tWordforms.IsArray() && tWordforms.Size()>0 );
	}

	bool bHasJiebaDict = tHeader.HasItem("jieba_user_dict_path");
	bool bHasHitless = tHeader.HasItem ( "hitless_files" ) && tHeader.GetItem ( "hitless_files" ).IsStr() && !tHeader.GetItem ( "hitless_files" ).StrVal().IsEmpty();

	if ( !bHasExceptions && !bHasStopwords && !bHasWordforms && !bHasJiebaDict && !bHasHitless )
		return true;

	CSphString sDstPath = GetPathOnly ( sDstIndex );

	if ( bHasExceptions && !CopyExceptions ( GetPathOnly ( sSrcPath ), sDstPath, iPostfix, tTokSettings, hCopied, sError ) )
		return false;

	if ( bHasStopwords && !CopyStopwords ( GetPathOnly ( sSrcPath ), sDstPath, iPostfix, tDictSettings, hCopied, sError ) )
		return false;

	if ( bHasWordforms && !CopyWordforms ( GetPathOnly ( sSrcPath ), sDstPath, iPostfix, tDictSettings, hCopied, sError ) )
		return false;

	if ( bHasJiebaDict && !CopyJiebaDict ( GetPathOnly ( sSrcPath ), sDstPath, iPostfix, tHeader, hCopied, sError ) )
		return false;

	if ( bHasHitless && !CopyHitless ( GetPathOnly ( sSrcPath ), sDstPath, iPostfix, tHeader, hCopied, sError ) )
		return false;

	return true;
}

// copy external from the either .meta or .sph
static bool CopyExternal ( const CSphString & sSrcPath, const CSphString & sDstIndex, const CSphString & sHeaderName, OptInt_t iPostfix, CopiedFiles & hCopied, CSphString & sError )
{
	std::optional<JsonObj_c> tRes = ReadJsonHeader ( sHeaderName, sError );
	if ( !tRes )
		return false;

	JsonObj_c & tMeta = tRes.value();

	// copy external from the RAM part
	if ( !CopyExternalsFromHeader ( sSrcPath, sDstIndex, iPostfix, tMeta, hCopied, sError ) )
		return false;

	// copy external from the disk chunks
	if ( tMeta.HasItem ( "chunk_names" ) && tMeta.GetItem ( "chunk_names" ).IsArray() && tMeta.GetItem ( "chunk_names" ).Size()>0 )
	{
		JsonObj_c tChunks = tMeta.GetItem ( "chunk_names" );
		for ( const JsonObj_c & tChunk : tChunks )
		{
			if ( !tChunk.IsInt() )
			{
				sError.SetSprintf ( "invalid chunk: %s", tChunk.AsString().cstr() );
				return false;
			}

			int iChunk = (int)tChunk.IntVal();
			CSphString sChunkName;
			sChunkName.SetSprintf ( "%s.%d.sph", sDstIndex.cstr(), iChunk );
			if ( !CopyExternal ( sSrcPath, sDstIndex, sChunkName, iChunk, hCopied, sError ) )
				return false;
		}
	}

	if ( !WriteJsonHeader ( sHeaderName, tMeta, sError ) )
		return false;

	return true;
}

// remove index_id from the .meta to prevent duplicate of active indexes
static bool CleanupHeader ( const CSphString & sHeaderName, const CSphString & sIndex, bool & bPQ, CSphString & sError )
{
	std::optional<JsonObj_c> tRes = ReadJsonHeader ( sHeaderName, sError );
	if ( !tRes )
		return false;

	JsonObj_c & tMeta = tRes.value();
	if ( tMeta.HasItem ( "index_id" ) )
		tMeta.DelItem ( "index_id" );

	bPQ = tMeta.HasItem ( "pqs" );

	// else the binlog of a dropped table with the same name is replayed into this one
	// a negative one stands for binlog='0'
	if ( tMeta.HasItem ( "tid" ) && tMeta.GetItem ( "tid" ).IntVal()>=0 )
	{
		tMeta.DelItem ( "tid" );
		tMeta.AddInt ( "tid", Binlog::LastTidFor ( sIndex ) );
	}

	if ( !WriteJsonHeader ( sHeaderName, tMeta, sError ) )
		return false;

	return true;
}

static bool LinkFile ( const CSphString & sFrom, const CSphString & sTo )
{
#if _WIN32
	return false;
#else
	return ::link ( sFrom.cstr(), sTo.cstr() )==0;
#endif
}

// the path is a glob pattern for the import
static StrVec_t FindImportFiles ( const CSphString & sPathToIndex )
{
	CSphString sFind;
	sFind.SetSprintf ( "%s.*", sPathToIndex.cstr() );
	return FindFiles ( sFind.cstr(), false );
}

StrVec_t GetTablesOfFiles ( const CSphString & sPathToIndex )
{
	StrVec_t dTables;
	if ( !IsConfigless() )
		return dTables;

	// the directory of a table can be a link to another disk
	sph::StringSet hDirs;
	for ( const CSphString & sFile : FindImportFiles ( sPathToIndex ) )
		hDirs.Add ( GetPathOnly ( RealPath ( sFile ) ) );

	ServedSnap_t hLocal = g_pLocalIndexes->GetHash();
	for ( const auto & tIt : *hLocal )
		if ( hDirs[SphSprintf ( "%s/", RealPath ( sphGetExistingConfiglessTablePath ( GetDataDirInt(), tIt.first ) ).cstr() )] )
			dTables.Add ( tIt.first );

	return dTables;
}

bool CopyIndexFiles ( const CSphString & sIndex, const CSphString & sPathToIndex, bool & bPQ, StrVec_t & dWarnings, CSphString & sError, bool bLink )
{
	CSphString sPath, sNewIndexPath;
	// should the daemon be killed now, this tells why a directory is there
	sphInfo ( "copying the files of '%s' into the directory of table '%s'", sPathToIndex.cstr(), sIndex.cstr() );
	if ( !PrepareDirForNewIndex ( sPath, sNewIndexPath, sIndex, sError ) )
		return false;

	StrVec_t dWipe;
	CopiedFiles hCopied;
	hCopied.m_bChunkNames = bLink;
	auto tCleanup = AtScopeExit ( [&dWipe, &hCopied, &sNewIndexPath]
	{
			dWipe.for_each ( [] ( const auto& i ) { unlink ( i.cstr() ); } );
			for  ( const auto & tItem : hCopied )
			{
				CSphString sName;
				sName.SetSprintf ( "%s%s", GetPathOnly ( sNewIndexPath ).cstr(), tItem.second.m_sFilename.cstr() );
				unlink ( sName.cstr() );
			};
			::rmdir ( GetPathOnly ( sNewIndexPath ).cstr() ); // stays when it holds anything
	});

	// removed by the caller once the table is in the config
	if ( !MarkForDiscard ( GetPathOnly ( sNewIndexPath ), sError ) )
		return false;
	dWipe.Add ( GetDiscardMarker ( GetPathOnly ( sNewIndexPath ) ) );

	StrVec_t dFoundFiles = FindImportFiles ( sPathToIndex );

	// checks for source index
	if ( !dFoundFiles.GetLength() )
	{
		sError = "no table files found";
		return false;
	}

	if ( !dFoundFiles.any_of ( [] ( const CSphString & sFile ) { return sFile.Ends ( ".meta" ); } ) )
	{
		sError.SetSprintf ( "missing %s.meta table file", sPathToIndex.cstr() );
		return false;
	}

	for ( const auto & i : dFoundFiles )
	{
		CSphString sDest;
		const char * sExt = GetExtension(i);
		if ( !sExt || StrEq ( sExt, "spl" ) || StrEq ( sExt, "lock" ) )
			continue;

		sDest.SetSprintf ( "%s.%s", sNewIndexPath.cstr(), sExt );
		dWipe.Add(sDest);
		// the headers are rewritten below, those of the disk chunks too: through a link this would change the source
		const bool bHeader = i.Ends ( ".meta" ) || i.Ends ( ".sph" );
		if ( bLink && !bHeader && LinkFile ( i, sDest ) )
			continue;

		if ( !CopyFile ( i, sDest, sError ) )
			return false;
	}

	CSphString sMetaName;
	sMetaName.SetSprintf ( "%s.meta", sNewIndexPath.cstr() );
	if ( !CopyExternal ( sPathToIndex, sNewIndexPath, sMetaName, std::nullopt, hCopied, sError ) )
		return false;

	if ( !CleanupHeader ( sMetaName, sIndex, bPQ, sError ) )
		return false;

	dWipe.Reset();
	hCopied.Reset();
	return true;
}


bool CheckCreateTableSettings ( const CreateTableSettings_t & tCreateTable, CSphString & sError )
{
	static const char * dForbidden[] = { "path", "stored_fields", "stored_only_fields", "columnar_attrs", "columnar_no_fast_fetch", "rowwise_attrs", "rt_field", "embedded_limit", "knn", "json_secondary_indexes" };
	static const char * dTypes[] = { "rt", "pq", "percolate", "distributed", "shard" };

	for ( const auto & i : tCreateTable.m_dOpts )
	{
		for ( const auto & j : dForbidden )
			if ( i.m_sName==j )
			{
				sError.SetSprintf ( "setting not allowed: %s='%s'", i.m_sName.cstr(), i.m_sValue.cstr() );
				return false;
			}

		for ( int j = 0; j < GetNumRtTypes(); j++ )
			if ( i.m_sName==GetRtType(j).m_szName )
			{
				sError.SetSprintf ( "setting not allowed: %s='%s'", i.m_sName.cstr(), i.m_sValue.cstr() );
				return false;
			}

		if ( i.m_sName=="type" )
		{
			bool bFound = false;
			for ( const auto & j : dTypes )
				bFound |= i.m_sValue==j;

			if ( !bFound )
			{
				sError.SetSprintf ( "setting not allowed: %s='%s'", i.m_sName.cstr(), i.m_sValue.cstr() );
				return false;
			}
		}
	}

	bool bUuidDocid = false;
	bool bUuidLinkedId = false;
	for ( const auto & tAttr : tCreateTable.m_dAttrs )
	{
		const CSphColumnInfo & tCol = tAttr.m_tAttr;
		if ( tCol.m_sName=="@id" )
		{
			sError = "attribute '@id' is internal";
			return false;
		}

		if ( tCol.m_sName==sphGetDocidName() && tCol.IsUuidLinkedDocid() )
		{
			if ( tCol.m_eAttrType!=SPH_ATTR_BIGINT )
			{
				sError.SetSprintf ( "uuid id schema is invalid: '%s' must be bigint", sphGetDocidName() );
				return false;
			}
			bUuidLinkedId = true;
		}

		if ( tCol.m_sName==sphGetUuidDocidName() )
		{
			if ( tCol.m_eAttrType!=SPH_ATTR_STRING )
			{
				sError.SetSprintf ( "uuid id schema is invalid: hidden '%s' must be string", sphGetUuidDocidName() );
				return false;
			}
			bUuidDocid = true;
		}
	}

	if ( bUuidDocid!=bUuidLinkedId )
	{
		sError.SetSprintf ( "uuid id schema is invalid: linked '%s' and hidden '%s' must be created together", sphGetDocidName(), sphGetUuidDocidName() );
		return false;
	}

	return true;
}


static const char * g_sTableNameSystem = "system.";

static void AppendSorted ( StringBuilder_c & sRes, StrVec_t & dLines, bool bSort )
{
	if ( bSort )
		dLines.Sort ( Lesser ( [] ( const CSphString & a, const CSphString & b ) { return strcmp ( a.cstr(), b.cstr() )<0; } ) );

	for ( const auto & sLine : dLines )
		sRes << sLine;

	dLines.Reset();
}


static void AppendCreateTableTopology ( StringBuilder_c & sRes, const DistributedIndex_t & tDistr )
{
	// a sharded table is shown with its parts sorted as text, as Buddy made it.
	// Writes find a shard by the number in its name, so the order means nothing else
	bool bSort = AsShard ( &tDistr );
	StrVec_t dLines;
	for ( const auto & i : tDistr.m_dLocal )
		dLines.Add ( SphSprintf ( "local='%s'", i.cstr() ) );
	AppendSorted ( sRes, dLines, bSort );

	for ( const auto& i : tDistr.m_dAgents )
	{
		CSphString sAgent;

		if ( !i || !i->GetLength() )
			continue;

		if ( (*i)[0].m_bBlackhole )
			sAgent = "agent_blackhole";
		else if ( (*i)[0].m_bPersistent )
			sAgent = "agent_persistent";
		else
			sAgent = "agent";

		dLines.Add ( SphSprintf ( "%s='%s'", sAgent.cstr(), i->GetConfigStr().cstr() ) );
	}
	AppendSorted ( sRes, dLines, bSort );

	DistributedIndexRefPtr_t pDefault ( new DistributedIndex_t );
	CSphString sOpt;
	if ( tDistr.GetAgentConnectTimeoutMs ( true )!=pDefault->GetAgentConnectTimeoutMs ( true ) )
		sRes << sOpt.SetSprintf ( "agent_connect_timeout='%d'", tDistr.GetAgentConnectTimeoutMs ( true ) );

	if ( tDistr.GetAgentQueryTimeoutMs ( true )!=pDefault->GetAgentQueryTimeoutMs ( true ) )
		sRes << sOpt.SetSprintf ( "agent_query_timeout='%d'", tDistr.GetAgentQueryTimeoutMs ( true ) );

	if ( tDistr.m_iAgentRetryCount!=pDefault->m_iAgentRetryCount )
		sRes << sOpt.SetSprintf ( "agent_retry_count='%d'", tDistr.m_iAgentRetryCount );

	if ( tDistr.m_bDivideRemoteRanges!=pDefault->m_bDivideRemoteRanges )
		sRes << sOpt.SetSprintf ( "divide_remote_ranges='%d'", tDistr.m_bDivideRemoteRanges ? 1 : 0 );

	if ( tDistr.m_eHaStrategy!=pDefault->m_eHaStrategy )
		sRes << sOpt.SetSprintf ( "ha_strategy='%s'", HAStrategyToStr ( tDistr.m_eHaStrategy ).cstr() );
}


CSphString BuildCreateTableDistr ( const CSphString & sName, const DistributedIndex_t & tDistr )
{
	StringBuilder_c sRes(" ");
	sRes << "CREATE TABLE" << FormatCreateTableIdentifier ( sName ) << "type='distributed'";
	AppendCreateTableTopology ( sRes, tDistr );
	return sRes.cstr();
}

// Returns true when every shard target name carries the internal "system." prefix,
// meaning the table was created with "shards=/rf=", by this daemon or by the former helper process.
// In that case SHOW CREATE TABLE should round-trip back to the original "shards=/rf="
// form (re-runnable on a fresh node), instead of leaking internal topology.
static bool IsMadeByShardsOption ( const ShardIndex_c & tShard )
{
	if ( tShard.m_dLocal.IsEmpty() && tShard.m_dAgents.IsEmpty() )
		return false;

	for ( const auto & sLocal : tShard.m_dLocal )
		if ( !sLocal.Begins ( g_sTableNameSystem ) )
			return false;

	for ( const auto & pAgent : tShard.m_dAgents )
	{
		if ( !pAgent || !pAgent->GetLength() )
			return false;
		for ( const AgentDesc_t & tDesc : *pAgent )
			if ( strstr ( tDesc.m_sIndexes.cstr(), g_sTableNameSystem )==nullptr )
				return false;
	}

	return true;
}

static void AppendCreateTableShardSummary ( StringBuilder_c & sRes, const ShardIndex_c & tShard )
{
	int iShards = tShard.m_dLocal.GetLength() + tShard.m_dAgents.GetLength();

	int iRf = 0;
	for ( const auto & pAgent : tShard.m_dAgents )
		if ( pAgent && pAgent->GetLength() > iRf )
			iRf = pAgent->GetLength();
	if ( !iRf )
		iRf = 1;

	CSphString sOpt;
	sRes << sOpt.SetSprintf ( "shards='%d'", iShards );
	sRes << sOpt.SetSprintf ( "rf='%d'", iRf );
}

CSphString BuildCreateTableShard ( const CSphString & sName, const ShardIndex_c & tShard, ExtFilesFormat_e eExt, bool bShowTopology )
{
	StringBuilder_c sRes ( " " );
	const MutableIndexSettings_c & tMutableDefaults = MutableIndexSettings_c::GetDefaults();

	std::unique_ptr<FilenameBuilder_i> pFilenameBuilder = CreateFilenameBuilder ( sName.cstr() );
	sRes << BuildCreateTable ( sName, tShard.m_tSchema, tShard.m_tSettings, tShard.m_tFieldFilterSettings, tShard.m_tTokenizerSettings, tShard.m_tDictSettings, tMutableDefaults, eExt, pFilenameBuilder.get() ).cstr();

	if ( !bShowTopology && IsMadeByShardsOption ( tShard ) )
	{
		AppendCreateTableShardSummary ( sRes, tShard );
		return sRes.cstr();
	}

	sRes << "type='shard'";
	AppendCreateTableTopology ( sRes, tShard );
	return sRes.cstr();
}


static void DeleteExtraIndexFiles ( CSphIndex * pIndex, const StrVec_t * pExtFiles )
{
	assert(pIndex);

	CSphString sTmp;
	CSphString sPath = GetPathForExistingIndex ( pIndex->GetName() );

	auto pTokenizer = pIndex->GetTokenizer();
	auto pDict = pIndex->GetDictionary();

	if ( pTokenizer )
	{
		// single file
		const CSphString & sExceptions = pTokenizer->GetSettings().m_sSynonymsFile;
		if ( sExceptions.Length() )
		{
			sTmp.SetSprintf ( "%s/%s", sPath.cstr(), sExceptions.cstr() );
			::unlink ( sTmp.cstr() );
		}
	}

	if ( pDict )
	{
		// space-separated string
		const CSphString & sStopwords =  pDict->GetSettings().m_sStopwords;
		StrVec_t dStops = sphSplit ( sStopwords.cstr(), sStopwords.Length(), " \t," );
		for ( const auto & i : dStops )
		{
			sTmp.SetSprintf ( "%s/%s", sPath.cstr(), i.cstr() );
			::unlink ( sTmp.cstr() );
		}

		// array
		for ( const auto & i : pDict->GetSettings().m_dWordforms )
		{
			sTmp.SetSprintf ( "%s/%s", sPath.cstr(), i.cstr() );
			::unlink ( sTmp.cstr() );
		}
	}

	// also remove external files from disk chunks (could be another list of files not same as RT index itself)
	if ( pExtFiles )
	{
		for ( const auto & sName : *pExtFiles )
		{
			if  ( sphIsReadable ( sName ) )
				::unlink ( sName.cstr() );
		}
	}
}

bool DeleteTableDirFiles ( const CSphString & sDir, CSphString & sError )
{
	if ( !sphDirExists ( sDir.cstr() ) )
		return true;

	CSphString sName = sDir;
	StripPath ( sName );
	CSphString sMeta = SphSprintf ( "%s/%s.meta", sDir.cstr(), sName.cstr() );

	CSphString sMask = SphSprintf ( "%s/*", sDir.cstr() );
	StrVec_t dFiles = FindFiles ( sMask.cstr(), false );
	// the meta goes last: while anything else is left, it tells what the directory is. The discard mark goes after it:
	// with the mark gone first, dying in between would leave files which block the name
	for ( const CSphString & sLast : { sMeta, GetDiscardMarker ( sDir ) } )
	{
		int iFile = dFiles.GetFirst ( [&sLast] ( const CSphString & sFile ) { return sFile==sLast; } );
		if ( iFile>=0 )
			Swap ( dFiles[iFile], dFiles.Last() );
	}

	for ( const auto & sFile : dFiles )
	{
		if ( ::unlink ( sFile.cstr() ) )
		{
			sError.SetSprintf ( "failed to remove '%s': %s", sFile.cstr(), strerror ( errno ) );
			return false;
		}
	}

	// the files are gone, so the table is too: as for other tables, a directory that stays is no error
	if ( ::rmdir ( sDir.cstr() ) )
		sphWarning ( "failed to remove directory '%s': %s", sDir.cstr(), strerrorm ( errno ) );

	return true;
}


static bool DeleteShardFiles ( const CSphString & sIndex, CSphString & sError )
{
	return DeleteTableDirFiles ( GetPathForExistingIndex ( sIndex ), sError );
}


static void DeleteRtIndex ( CSphIndex * pIdx, const StrVec_t * pExtFiles, Handler fnOnDestroy )
{
	assert ( IsConfigless() );
	if ( !pIdx->IsRT() && !pIdx->IsPQ() )
		return;
	auto pRt = static_cast<RtIndex_i*> ( pIdx );
	pRt->IndexDeleted ( std::move ( fnOnDestroy ) );
	DeleteExtraIndexFiles ( pRt, pExtFiles );
}

static void FixupIndexTID ( CSphIndex * pIdx, int64_t iTID )
{
	assert ( IsConfigless () );
	if ( pIdx && ( pIdx->IsRT () || pIdx->IsPQ () ) && pIdx->m_iTID!=-1 )
		pIdx->m_iTID = iTID;
}

static void RemoveAndDeleteRtIndex ( const CSphString& sIndex )
{
	assert ( IsConfigless() );
	cServedIndexRefPtr_c pServed = GetServed ( sIndex );
	if ( !pServed )
		return;

	WIdx_c pIdx { pServed };
	DeleteRtIndex ( pIdx, nullptr, nullptr );
	g_pLocalIndexes->Delete ( sIndex );
}


bool CreateNewIndexConfigless ( const CSphString & sIndex, const CreateTableSettings_t & tCreateTable, StrVec_t & dWarnings, CSphString & sError, bool bSaveConfig, const ShardLayouts_t * pLayouts )
{
	assert ( IsConfigless() );
	if ( tCreateTable.m_bIfNotExists && IndexIsServed ( sIndex ) )
		return true;

	// a table with a name which the next start refuses would be lost
	CSphString sNameError;
	if ( !sphValidateTableName ( sIndex.cstr() + ( IsKbnTableName ( sIndex ) ? 1 : 0 ), IdentifierValidation_e::ALLOW_LEADING_DIGIT_AND_PATH_PUNCTUATION, sNameError ) )
	{
		sError.SetSprintf ( "invalid table name '%s': %s", sIndex.cstr(), sNameError.cstr() );
		return false;
	}

	if ( !CheckCreateTableSettings ( tCreateTable, sError ) )
		return false;

	std::unique_ptr<IndexSettingsContainer_i> pSettingsContainer { CreateIndexSettingsContainer() };
	if ( !pSettingsContainer->Populate ( tCreateTable, true ) )
	{
		sError = pSettingsContainer->GetError();
		return false;
	}

	return CreateIndexFromSettings ( sIndex, *pSettingsContainer, dWarnings, sError, bSaveConfig, pLayouts );
}


bool CreateIndexFromSettings ( const CSphString & sIndex, IndexSettingsContainer_i & tSettings, StrVec_t & dWarnings, CSphString & sError, bool bSaveConfig, const ShardLayouts_t * pLayouts )
{
	IndexSettingsContainer_i * pSettingsContainer = &tSettings;
	if ( pSettingsContainer->Get ( "type" )!="distributed")
	{
		CSphString sPath, sIndexPath;
		if ( !PrepareDirForNewIndex ( sPath, sIndexPath, sIndex, sError ) )
		{
			if ( HasConfigLocal ( sIndex ) )
				sError.SetSprintf ( "%s (the table may be corrupted, refer to Manticore log)", sError.cstr() );
			return false;
		}

		// a sharded table of a cluster gets into the config only after the command which makes it: until KeepTableDir a
		// daemon which dies leaves a directory which the next table of the name throws away
		if ( pLayouts && !bSaveConfig && !MarkForDiscard ( GetPathOnly ( sIndexPath ), sError ) )
			return false;

		pSettingsContainer->Add ( "path", sIndexPath );
		if ( !pSettingsContainer->CopyExternalFiles ( sPath, 0 ) )
		{
			sError = pSettingsContainer->GetError();
			return false;
		}
	}

	const CSphConfigSection & hCfg = pSettingsContainer->AsCfg();

	ESphAddIndex eAdd;
	ServedIndexRefPtr_c pDesc;
	std::tie ( eAdd, pDesc ) = AddIndex ( sIndex.cstr(), hCfg, true, true, false, &dWarnings, sError, pLayouts );
	switch ( eAdd )
	{
	case ADD_ERROR: return false;
	case ADD_NEEDLOAD:
		{
			assert ( pDesc );
			if ( !pDesc->m_sGlobalIDFPath.IsEmpty() && !sph::PrereadGlobalIDF ( pDesc->m_sGlobalIDFPath, sError ) )
				dWarnings.Add ( "global IDF unavailable - IGNORING" );

			FixupIndexTID ( UnlockedHazardIdxFromServed ( *pDesc ), Binlog::LastTidFor ( sIndex ) );
			if ( !PreallocNewIndex ( *pDesc, &hCfg, sIndex.cstr(), dWarnings, sError ) )
			{
				DeleteRtIndex ( UnlockedHazardIdxFromServed ( *pDesc ), nullptr, nullptr );
				return false;
			}
		}
		// no break
	case ADD_SERVED:
		g_pLocalIndexes->Add ( pDesc, sIndex );
	case ADD_DISTR:
	default:
		break;
	}

	if ( auto pShard = AsShard ( GetDistr ( sIndex ).Ptr() ) )
	{
		if ( !SaveShardMeta ( sIndex.cstr(), *pShard, sError ) )
		{
			g_pDistIndexes->Delete ( sIndex );
			if ( !DeleteShardFiles ( sIndex, sError ) )
				sphWarning ( "table '%s': %s", sIndex.cstr(), sError.cstr() );
			return false;
		}
	}

	if ( !bSaveConfig || SaveConfigInt ( sError ) )
	{
		pSettingsContainer->ResetCleanup();
		return true;
	}

	cServedIndexRefPtr_c pServed = GetServed ( sIndex );
	if ( pServed )
		RemoveAndDeleteRtIndex ( sIndex );
	else
	{
		bool bShard = AsShard ( GetDistr ( sIndex ).Ptr() );
		g_pDistIndexes->Delete ( sIndex );
		if ( bShard )
			DeleteShardFiles ( sIndex, sError );
	}
	return false;
}


class ScopedCleanup_c
{
public:
	explicit ScopedCleanup_c ( CSphString sIndex )
		: m_sIndex ( std::move ( sIndex ) )
	{}

	void Ok()
	{
		m_bOk = true;
	}

	~ScopedCleanup_c()
	{
		if ( m_bOk )
			return;

		RemoveAndDeleteRtIndex ( m_sIndex );
	}

private:
	CSphString	m_sIndex;
	bool		m_bOk = false;
};

// ClientSession_c::Execute -> HandleMysqlImportTable -> AddExistingIndexConfigless
bool AddExistingIndexConfigless ( const CSphString & sIndex, IndexType_e eType, StrVec_t & dWarnings, CSphString & sError )
{
	assert ( IsConfigless() );
	ScopedCleanup_c tCleanup ( sIndex );

	IndexDesc_t tNewIndex;
	tNewIndex.m_eType = eType;
	tNewIndex.m_sName = sIndex;
	CSphString sDir = GetPathForNewIndex(sIndex);
	CSphString sPhysicalName = sDir;
	StripPath ( sPhysicalName );
	tNewIndex.m_sPath.SetSprintf ( "%s/%s", sDir.cstr(), sPhysicalName.cstr() );

	if ( ConfiglessPreloadIndex ( tNewIndex, dWarnings, sError )!= ADD_NEEDLOAD )
		return false;

	if ( !SaveConfigInt ( sError ) )
		return false;

	tCleanup.Ok();
	UnmarkForDiscard ( sDir );
	return true;
}


// CREATE TABLE LIKE of older versions made a table which has the shards of its source and none of its own
static bool HasOnlyShardsOfOthers ( const CSphString & sIndex, const DistributedIndex_t & tDistr )
{
	if ( !AsShard ( &tDistr ) )
		return false;

	auto fnOfOther = [&sIndex] ( const CSphString & sShard )
	{
		CSphString sTable;
		int iShard = 0;
		return ParseShardName ( sShard, sTable, iShard ) && sTable!=sIndex;
	};
	return tDistr.m_dLocal.all_of ( fnOfOther ) && tDistr.m_dAgents.all_of ( [&fnOfOther] ( const MultiAgentDescRefPtr_c & pAgent )
	{
		return pAgent->all_of ( [&fnOfOther] ( const AgentDesc_t & tDesc ) { return fnOfOther ( tDesc.m_sIndexes ); } );
	} );
}


static bool DropDistrIndex ( const CSphString & sIndex, bool bForce, CSphString & sError )
{
	assert ( IsConfigless() );
	ScopedCoroMutex_t tNoClusterChange ( g_tClusterAssignLock );
	auto pDistr = GetDistr(sIndex);
	if ( !pDistr )
	{
		sError.SetSprintf ( "DROP TABLE failed: unknown table '%s'", sIndex.cstr() );
		return false;
	}

	if ( IsDistrTableHasSystem ( *pDistr, bForce ) && !HasOnlyShardsOfOthers ( sIndex, *pDistr ) )
	{
		sError.SetSprintf ( "can not drop table '%s' because it contains system table", sIndex.cstr() );
		return false;
	}

	if ( !pDistr->m_sCluster.IsEmpty() )
	{
		sError.SetSprintf ( "DROP TABLE failed: unable to drop a cluster table '%s'", sIndex.cstr() );
		return false;
	}

	if ( pDistr->GetType()==IndexType_e::SHARD && !DeleteShardFiles ( sIndex, sError ) )
		return false;

	g_pDistIndexes->Delete(sIndex);
	if ( pDistr->GetType()==IndexType_e::SHARD )
	{
		tNoClusterChange.Unlock(); // the cancel of the load may wait for other nodes
		DropShardBulkImport ( sIndex );
	}

	return true;
}

void RemoveConfigIndex ( const CSphString & sIndex )
{
	g_pLocalIndexes->Delete ( sIndex );

	// also remove index from list of indexes at the JSON config
	SccWL_t tCfgWLock { g_tCfgIndexesLock };
	int iIdx = g_dCfgIndexes.GetFirst ( [&] ( const IndexDesc_t & tIdx ) { return tIdx.m_sName==sIndex; } );

	if ( iIdx>=0 )
		g_dCfgIndexes.Remove ( iIdx );
}

static sph::StringSet g_dAllowedExt = { "meta", "ram", "settings", "lock"};

static bool ReportEmptyDir ( const CSphString & sIndexName, CSphString * pMsg )
{
	if ( !pMsg )
		return true;

	CSphString sIndexPath = GetPathForExistingIndex ( sIndexName );
	CSphString sSearchPath; 
	sSearchPath.SetSprintf ( "%s/*", sIndexPath.cstr() );

	StrVec_t dFiles = FindFiles ( sSearchPath.cstr(), false );

	// no files in the index dir is ok
	if ( dFiles.IsEmpty() )
		return true;
	
	// some files removed at RT index dtor are ok
	bool bAllAllowed = dFiles.all_of ( [&] ( const CSphString & sFile )
	{
		const char * sExt = GetExtension ( sFile );
		return g_dAllowedExt[sExt];
	});
	if ( bAllAllowed )
		return true;

	StringBuilder_c sFiles ( ", " );
	dFiles.for_each ( [&] ( CSphString & sFile)
	{
		const char * sExt = GetExtension ( sFile );
		if ( !g_dAllowedExt[sExt] )
			sFiles += StripPath ( sFile ).cstr();
	});

	sphWarning ( "index %s directory '%s' is not empty after table drop, clean up files manually: %s", sIndexName.cstr(), sIndexPath.cstr(), sFiles.cstr() );
	pMsg->SetSprintf ( "index %s directory '%s' is not empty after table drop, clean up files manually: %s", sIndexName.cstr(), sIndexPath.cstr(), sFiles.cstr() );

	return false;
}

// the caller has the table locked for writing; its files go when the last reference to it does
static bool EraseRtIndex ( RtIndex_i * pRt, CSphString & sError, Handler fnOnDestroy )
{
	// need to collect all external files prior to truncate as disk chunks could have different options for externals
	StrVec_t dIndexFiles;
	StrVec_t dExtFiles;
	pRt->GetIndexFiles ( dIndexFiles, dExtFiles );

	if ( !pRt->Truncate ( sError, RtIndex_i::DROP ) )
		return false;

	DeleteRtIndex ( pRt, &dExtFiles, std::move ( fnOnDestroy ) );
	return true;
}


// the last reference to the table may be dropped on another thread, which is still inside NotifyOne() when the
// waiting coroutine wakes up and returns: the callback shares the waitable, so it never lives on a stack
using TableDestroyed_t = std::shared_ptr<Coro::Waitable_T<bool>>;

static Handler NotifyDestroyed ( const TableDestroyed_t & pDestroyed )
{
	return [pDestroyed] { pDestroyed->SetValueAndNotifyOne ( true ); };
}


cServedIndexRefPtr_c DetachLocalTable ( const CSphString & sIndex, CSphString & sError )
{
	cServedIndexRefPtr_c pServed = GetServed ( sIndex );
	if ( !pServed || pServed->m_eType!=IndexType_e::RT )
	{
		sError.SetSprintf ( "DROP TABLE failed: unknown local table '%s'", sIndex.cstr() );
		return {};
	}

	CSphString sRoot = GetIndexerRtBulkRoot ( *RIdx_T<const RtIndex_i *> { pServed }.Ptr() );
	if ( !RemoveIndexerRtBulkRoot ( sIndex, sRoot, sError ) )
		return {};

	ProhibitSave ( *pServed );
	RemoveConfigIndex ( sIndex );
	return pServed;
}


bool EraseDetachedTable ( cServedIndexRefPtr_c pServed, CSphString & sError )
{
	auto pDestroyed = std::make_shared<Coro::Waitable_T<bool>> ( false );
	{
		WIdx_T<RtIndex_i*> pRt { pServed };
		if ( !EraseRtIndex ( pRt, sError, NotifyDestroyed ( pDestroyed ) ) )
			return false;
	}
	pServed = nullptr;
	pDestroyed->Wait ( [] ( bool bVal ) { return bVal; } );
	return true;
}


static bool DropLocalIndexWithCb ( const CSphString & sIndex, CSphString & sError, CSphString * pWarning, Handler fnOnDestroy=nullptr )
{
	assert ( IsConfigless() );
	auto pServed = GetServed(sIndex);
	if ( !pServed )
	{
		sError.SetSprintf ( "DROP TABLE failed: unknown local table '%s'", sIndex.cstr() );
		return false;
	}

	if ( ServedDesc_t::IsCluster ( pServed ) )
	{
		sError.SetSprintf ( "DROP TABLE failed: unable to drop a cluster table '%s'", sIndex.cstr() );
		return false;
	}

	if ( pServed->m_eType==IndexType_e::RT )
	{
		CSphString sRoot;
		{
			RIdx_T<const RtIndex_i *> pRt { pServed };
			sRoot = GetIndexerRtBulkRoot ( *pRt.Ptr() );
		}

		if ( !RemoveIndexerRtBulkRoot ( sIndex, sRoot, sError ) )
			return false;
	}

	// need to stop all long time write operation at the index as it will be dropped anyway
	ProhibitSave ( *pServed );

	// scope for index removal on exit
	{
		WIdx_T<RtIndex_i*> pRt { pServed };
		ScopedCoroMutex_t tNoClusterChange ( g_tClusterAssignLock );
		if ( !pRt || !IsStillServed ( sIndex, pServed ) )
		{
			sError.SetSprintf ( "DROP TABLE failed: unknown local table '%s'", sIndex.cstr() );
			return false;
		}

		// ALTER CLUSTER ADD does not take the lock of the table
		if ( ServedDesc_t::IsCluster ( GetServed ( sIndex ) ) )
		{
			pRt->EnableSave();
			sError.SetSprintf ( "DROP TABLE failed: unable to drop a cluster table '%s'", sIndex.cstr() );
			return false;
		}

		if ( !EraseRtIndex ( pRt, sError, std::move ( fnOnDestroy ) ) )
			return false;

		RemoveConfigIndex ( sIndex );
	}

	// left by a RENAME which died right after its commit
	UnmarkForDiscard ( GetPathForExistingIndex ( sIndex ) );
	ReportEmptyDir ( sIndex, pWarning );
	return true;
}

static bool DropLocalIndex ( const CSphString& sIndex, CSphString& sError, CSphString* pWarning )
{
	if ( !IsInsideCoroutine() )
		return DropLocalIndexWithCb ( sIndex, sError, pWarning );

	auto pDestroyed = std::make_shared<Coro::Waitable_T<bool>> ( false );
	if ( !DropLocalIndexWithCb ( sIndex, sError, pWarning, NotifyDestroyed ( pDestroyed ) ) )
		return false;
	pDestroyed->Wait ( [] ( bool bVal ) { return bVal; } );
	return true;
}


bool DropIndexInt ( const CSphString & sIndex, bool bIfExists, bool bForce, CSphString & sError, CSphString * pWarning, bool bSaveConfig )
{
	assert ( IsConfigless() );
	std::optional<ConfigChange_c> tChange;
	if ( bSaveConfig && !tChange.emplace().IsAllowed ( sError ) )
		return false;

	bool bLocal = GetServed ( sIndex );
	bool bDistr = GetDistr ( sIndex );
	if ( bDistr )
	{
		if ( !DropDistrIndex ( sIndex, bForce, sError ) )
			return false;
	}
	else if ( bLocal )
	{
		if ( !DropLocalIndex ( sIndex, sError, pWarning ) )
			return false;
	}
	else
	{
		if ( bIfExists )
			return true;

		sError.SetSprintf ( "DROP TABLE failed: unknown table '%s'", sIndex.cstr() );
		return false;
	}

	// we are unable to roll back the drop at this point
	if ( bSaveConfig && !SaveConfigInt(sError) )
	{
		sError.SetSprintf ( "DROP TABLE failed for table '%s': %s", sIndex.cstr(), sError.cstr() );
		return false;
	}

	return true;
}

//////////////////////////////////////////////////////////////////////////
IndexType_e GetDaemonConfigType ( const CSphString & sIndex )
{
	SccRL_t tCfgRLock { g_tCfgIndexesLock };
	int iIdx = g_dCfgIndexes.GetFirst ( [&] ( const IndexDesc_t & tIdx ) { return tIdx.m_sName==sIndex; } );
	return iIdx>=0 ? g_dCfgIndexes[iIdx].m_eType : IndexType_e::ERROR_;
}


static CSphString GetNewTablePath ( const CSphString & sIndex )
{
	CSphString sDir = GetPathForNewIndex ( sIndex );
	CSphString sPhysicalName = sDir;
	StripPath ( sPhysicalName );
	CSphString sPath;
	sPath.SetSprintf ( "%s/%s", sDir.cstr(), sPhysicalName.cstr() );
	return sPath;
}


static void DeleteUnservedTableDir ( const CSphString & sIndex )
{
	CSphString sError;
	if ( !DeleteTableDirFiles ( GetPathForExistingIndex ( sIndex ), sError ) )
		sphWarning ( "table '%s': %s", sIndex.cstr(), sError.cstr() );
}


bool CopyTableFiles ( FrozenTable_c & tFrom, const CSphString & sTo, StrVec_t & dWarnings, CSphString & sError )
{
	// no lock of the source: writes and searches go on, and Release() tells whether a change went past the freeze
	bool bPQ = false;
	CSphString sCopyError;
	const bool bCopied = CopyIndexFiles ( sTo, tFrom.GetFilebase(), bPQ, dWarnings, sCopyError );
	if ( !tFrom.Release ( sError ) )
	{
		if ( bCopied )
			DeleteUnservedTableDir ( sTo );
		return false;
	}

	if ( !bCopied )
	{
		sError = sCopyError;
		return false;
	}

	if ( AddExistingIndexConfigless ( sTo, bPQ ? IndexType_e::PERCOLATE : IndexType_e::RT, dWarnings, sError ) )
		return true;

	DeleteUnservedTableDir ( sTo );
	return false;
}


// loads the table from the files in the directory of its name, without serving it
static ServedIndexRefPtr_c PreloadUnservedRt ( const CSphString & sIndex, StrVec_t & dWarnings, CSphString & sError )
{
	IndexDesc_t tDesc;
	tDesc.m_eType = IndexType_e::RT;
	tDesc.m_sName = sIndex;
	tDesc.m_sPath = GetNewTablePath ( sIndex );
	CSphConfigSection hIndex;
	tDesc.Save ( hIndex );

	auto [eAdd, pDesc] = AddIndex ( sIndex.cstr(), hIndex, true, false, true, nullptr, sError );
	if ( eAdd!=ADD_NEEDLOAD )
		return ServedIndexRefPtr_c();

	if ( !PreallocNewIndex ( *pDesc, &hIndex, sIndex.cstr(), dWarnings, sError ) )
	{
		UnlockedHazardIdxFromServed ( *pDesc )->Unlock();
		return ServedIndexRefPtr_c();
	}

	if ( !pDesc->m_sGlobalIDFPath.IsEmpty() && !sph::PrereadGlobalIDF ( pDesc->m_sGlobalIDFPath, sError ) )
		dWarnings.Add ( "global IDF unavailable - IGNORING" );

	return pDesc;
}


// one write of the config turns sFrom into sTo: before it a restart brings the old table, after it the new one.
// No config has both names, as their files are the same
static bool CommitRename ( const CSphString & sFrom, const CSphString & sTo, const ServedIndexRefPtr_c & pTo, CSphString & sError )
{
	return Threads::CallCoroutineRes ( [&]
	{
		ScopedCoroMutex_t tSaving ( g_tSaveInProgress );
		ScopedCoroMutex_t tNoClusterChange ( g_tClusterAssignLock );

		if ( g_bConfigSealed )
		{
			sError = CONFIG_SEALED_ERROR;
			return false;
		}

		// ALTER CLUSTER ADD does not take the lock of the table
		if ( auto sCluster = IsPartOfCluster ( GetServed ( sFrom ) ) )
		{
			sError.SetSprintf ( "table %s is part of cluster %s, can not issue RENAME", sFrom.cstr(), sCluster->cstr() );
			return false;
		}

		CSphVector<IndexDesc_t> dIndexes;
		CollectLocalIndexesInt ( dIndexes );
		CollectDistIndexesInt ( dIndexes );
		for ( auto & tDesc : dIndexes )
			if ( tDesc.m_sName==sFrom )
			{
				tDesc.m_sName = sTo;
				tDesc.m_sPath = pTo->m_sIndexPath;
			}

		if ( !ConfigWrite ( g_sConfigPath, ReplicationCollectClusters(), dIndexes, sError ) )
			return false;

		g_pLocalIndexes->Add ( pTo, sTo );
		RemoveConfigIndex ( sFrom );
		return true;
	});
}


// copies the files of the frozen table under its new name and makes that the table
static bool SwitchToNewName ( const CSphString & sFrom, const RtIndex_i & tFrom, FrozenTable_c & tFrozen, const CSphString & sTo, StrVec_t & dWarnings, CSphString & sError )
{
	if ( !RemoveIndexerRtBulkRoot ( sFrom, GetIndexerRtBulkRoot ( tFrom ), sError ) )
		return false;

	bool bPQ = false;
	if ( !CopyIndexFiles ( sTo, tFrom.GetFilebase(), bPQ, dWarnings, sError, true ) )
		return false;

	// a restart before the commit throws the new directory away (it is marked by the copy), after it the old one
	const CSphString sOldDir = GetPathForExistingIndex ( sFrom );
	ServedIndexRefPtr_c pTo = PreloadUnservedRt ( sTo, dWarnings, sError );
	// sealed last: a FREEZE or a BACKUP which came during the copy wins, and none can come after
	if ( pTo && tFrozen.Seal ( sError ) && MarkForDiscard ( sOldDir, sError ) && CommitRename ( sFrom, sTo, pTo, sError ) )
	{
		UnmarkForDiscard ( GetPathForExistingIndex ( sTo ) );
		return true;
	}

	UnmarkForDiscard ( sOldDir );

	if ( pTo )
		ProhibitSave ( *pTo );
	pTo = nullptr;
	DeleteUnservedTableDir ( sTo );
	return false;
}


// writes wait this long for the ones already running before RENAME gives up
static const int64_t RENAME_WRITES_TIMEOUT_US = 3000000;


// The order of the locks, which every step keeps to:
// 1. the write reservation (the one of LOCK TABLES): no new writes start and the running ones finish. It comes before
//    the index lock, as an UPDATE of a frozen table waits for the unfreeze before it takes that lock. Held to the end.
// 2. the write lock of the index: running ALTER, ATTACH and TRUNCATE end first. The table is not frozen yet, which
//    matters, as they wait for saving to be enabled while holding this lock. Searches and the periodic flush wait.
//    OPTIMIZE runs without this lock, the freeze stops it.
// 3. under both: flush and freeze, the files of the new table, the seal of the freeze, the commit in manticore.json,
//    the old object is marked as deleted. Who waited for the lock finds with IsStillServed() that the table is gone.
// 4. without the index lock: wait for the old object to go, delete its files. It has its own links to the data.
bool MoveTableFiles ( const CSphString & sFrom, cServedIndexRefPtr_c & pFrom, const CSphString & sTo, StrVec_t & dWarnings, CSphString & sError )
{
	ServedIndexWriteReservation_c tNoWrites;
	if ( !tNoWrites.AcquireAfterWrites ( pFrom, RENAME_WRITES_TIMEOUT_US ) )
	{
		sError.SetSprintf ( "table '%s' is locked", sFrom.cstr() );
		return false;
	}

	auto pDestroyed = std::make_shared<Coro::Waitable_T<bool>> ( false );
	CSphString sFiles;
	{
		WIdx_T<RtIndex_i *> pRt { pFrom };
		if ( !IsStillServed ( sFrom, pFrom ) )
		{
			sError.SetSprintf ( "Source table %s not exists", sFrom.cstr() );
			return false;
		}

		if ( !pRt->IsSaveEnabled() )
		{
			sError.SetSprintf ( "table '%s' is frozen, can not issue RENAME", sFrom.cstr() );
			return false;
		}

		FrozenTable_c tFrozen ( sFrom, pFrom, "RENAME" );
		tFrozen.Freeze();
		if ( !tFrozen.AreFilesCurrent() )
		{
			sError.SetSprintf ( "can not save table '%s', see the daemon log", sFrom.cstr() );
			return false;
		}

		if ( !SwitchToNewName ( sFrom, *pRt.Ptr(), tFrozen, sTo, dWarnings, sError ) )
			return false;

		// the old table must never write again, its files are shared with the new one
		pRt->ProhibitSave();
		tFrozen.Forget();
		sFiles.SetSprintf ( "%s.*", pRt->GetFilebase() );
		StrVec_t dIndexFiles, dExtFiles;
		pRt->GetIndexFiles ( dIndexFiles, dExtFiles );
		DeleteRtIndex ( pRt, &dExtFiles, NotifyDestroyed ( pDestroyed ) );
	}

	pFrom = nullptr;
	pDestroyed->Wait ( [] ( bool bVal ) { return bVal; } );

	for ( const auto & sFile : FindFiles ( sFiles.cstr(), false ) )
		if ( ::unlink ( sFile.cstr() ) )
			sphWarning ( "table '%s': failed to remove '%s': %s", sFrom.cstr(), sFile.cstr(), strerrorm ( errno ) );

	UnmarkForDiscard ( GetPathForExistingIndex ( sFrom ) );
	// an empty directory is not an error, the next table of that name can use it
	CSphString sWarning;
	if ( ReportEmptyDir ( sFrom, &sWarning ) )
		::rmdir ( GetPathForExistingIndex ( sFrom ).cstr() );
	if ( !sWarning.IsEmpty() )
		dWarnings.Add ( sWarning );
	return true;
}

//////////////////////////////////////////////////////////////////////////
RunIdx_e IndexIsServed ( const CSphString& sName )
{
	if ( g_pLocalIndexes && g_pLocalIndexes->Contains ( sName ) )
		return LOCAL;

	if ( g_pDistIndexes && g_pDistIndexes->Contains ( sName ) )
		return DISTR;
	return NOTSERVED;
}

IndexDescDistr_t GetDistributedDesc ( const DistributedIndex_t & tDist )
{
	IndexDescDistr_t tIndex;

	tIndex.m_dLocals				= tDist.m_dLocal;
	tIndex.m_iAgentConnectTimeout	= tDist.GetAgentConnectTimeoutMs ( true );
	tIndex.m_iAgentQueryTimeout		= tDist.GetAgentQueryTimeoutMs ( true );
	tIndex.m_iAgentRetryCount		= tDist.m_iAgentRetryCount;
	tIndex.m_bDivideRemoteRanges	= tDist.m_bDivideRemoteRanges;
	tIndex.m_sHaStrategy			= HAStrategyToStr ( tDist.m_eHaStrategy );

	for ( const auto & tAgentIt : tDist.m_dAgents )
	{
		if ( !tAgentIt || !tAgentIt->GetLength() )
			continue;

		AgentConfigDesc_t & tAgent = tIndex.m_dAgents.Add();
		tAgent.m_sConfig		= tAgentIt->GetConfigStr();
		tAgent.m_bBlackhole		= (*tAgentIt)[0].m_bBlackhole;
		tAgent.m_bPersistent	= (*tAgentIt)[0].m_bPersistent;
	}

	return tIndex;
}

bool IsDistrTableHasSystem ( const DistributedIndex_t & tDistr, bool bForce )
{
	if ( bForce )
		return false;

	for ( const auto & sName : tDistr.m_dLocal )
	{
		if ( sName.Begins ( g_sTableNameSystem ) )
			return true;
	}

	for ( const auto & pAgent : tDistr.m_dAgents )
	{
		for ( const AgentDesc_t & tDesc : *pAgent )
		{
			if ( strstr ( tDesc.m_sIndexes.cstr(), g_sTableNameSystem )!=nullptr )
				return true;
		}
	}

	return false;
}

bool WriteFileSynced ( const CSphString & sFile, const CSphString & sContent, CSphString & sError )
{
	CSphString sNew = SphSprintf ( "%s.new", sFile.cstr() );

	// removed by the destructor unless the rename succeeds
	CSphAutofile tFile;
	if ( tFile.Open ( sNew, SPH_O_NEW, sError, true )<0 )
		return false;

	if ( !sphWriteThrottled ( tFile.GetFD(), sContent.cstr(), sContent.Length(), sNew.cstr(), sError ) )
		return false;

	if ( !sphFsync ( tFile.GetFD() ) )
	{
		sError.SetSprintf ( "failed to sync '%s': %s", sNew.cstr(), strerrorm(errno) );
		return false;
	}

	// Windows cannot rename an open file
	tFile.SetPersistent();
	tFile.Close();
	if ( sph::rename ( sNew.cstr(), sFile.cstr() ) )
	{
		sError.SetSprintf ( "failed to rename '%s' to '%s': %s", sNew.cstr(), sFile.cstr(), strerrorm(errno) );
		unlink ( sNew.cstr() );
		return false;
	}

#if !_WIN32
	// without the directory sync a power loss can undo the rename; the file is in use already, so no error
	CSphString sDir = sFile;
	const char * szSlash = strrchr ( sFile.cstr(), '/' );
	sDir = szSlash ? sFile.SubString ( 0, int ( szSlash - sFile.cstr() ) ) : CSphString ( "." );
	CSphAutofile tDir;
	CSphString sDirError;
	if ( tDir.Open ( sDir, SPH_O_READ, sDirError )<0 || !sphFsync ( tDir.GetFD() ) )
		sphWarning ( "failed to sync directory '%s': %s", sDir.cstr(), strerrorm(errno) );
#endif

	return true;
}

static CSphString GetShardFilename ( const CSphString & sIndexPath )
{
	return SphSprintf ( "%s.meta", sIndexPath.cstr() );
}

CSphString GetShardMetaPath ( const CSphString & sTable )
{
	return GetShardFilename ( GetNewTablePath ( sTable ) );
}

bool SaveShardMeta ( const char * szIndexName, const ShardIndex_c & tShard, CSphString & sError )
{
	assert ( szIndexName );

	std::unique_ptr<FilenameBuilder_i> pFilenameBuilder = CreateFilenameBuilder ( szIndexName );

	StrVec_t dWarnings;
	TokenizerRefPtr_c pTokenizer = Tokenizer::Create ( tShard.m_tTokenizerSettings, nullptr, pFilenameBuilder.get(), dWarnings, sError, GetMaxTokenBytes ( tShard.m_tDictSettings.GetDictFormat() ) );
	if ( !pTokenizer )
		return false;

	for ( const auto & sWarning : dWarnings )
		sphWarning ( "table '%s': %s", szIndexName, sWarning.cstr() );

	DictRefPtr_c pDict = sphCreateDictionaryCRC ( tShard.m_tDictSettings, nullptr, pTokenizer, szIndexName, false, tShard.m_tSettings.m_iSkiplistBlockSize, pFilenameBuilder.get(), sError );
	if ( !pDict )
		return false;

	Tokenizer::AddToMultiformFilterTo ( pTokenizer, pDict->GetMultiWordforms() );

	JsonEscapedBuilder sNewMeta;
	sNewMeta.ObjectWBlock();
	sNewMeta.NamedString ( "meta_created_time_utc", sphCurrentUtcTime() );
	sNewMeta.NamedVal ( "meta_version", 1 );
	sNewMeta.NamedVal ( "schema", tShard.m_tSchema );
	sNewMeta.NamedVal ( "index_settings", tShard.m_tSettings );
	sNewMeta.Named ( "tokenizer_settings" );
	SaveTokenizerSettings ( sNewMeta, pTokenizer, tShard.m_tSettings.m_iEmbeddedLimit );
	sNewMeta.Named ( "dictionary_settings" );
	SaveDictionarySettings ( sNewMeta, pDict, tShard.m_tDictSettings.IsWordDict(), tShard.m_tSettings.m_iEmbeddedLimit );
	if ( !tShard.m_tFieldFilterSettings.m_dRegexps.IsEmpty() )
		sNewMeta.NamedVal ( "field_filter_settings", tShard.m_tFieldFilterSettings );
	// a prepared table has them before it has a layout
	sNewMeta.NamedVal ( "first_version", tShard.m_iFirstVersion );
	sNewMeta.NamedVal ( "layout_version", tShard.m_iLayoutVersion );
	if ( !tShard.m_dLayout.IsEmpty() )
	{
		sNewMeta.Named ( "layout" );
		SaveShardLayout ( sNewMeta, tShard.m_dLayout );
		sNewMeta.Named ( "shard_versions" );
		auto _ = sNewMeta.ArrayW();
		for ( int64_t iVersion : tShard.m_dShardVersions )
			sNewMeta << iVersion;
	}
	if ( !tShard.m_sLeftCluster.IsEmpty() )
		sNewMeta.NamedString ( "left_cluster", tShard.m_sLeftCluster );
	if ( tShard.m_bExited )
		sNewMeta.NamedVal ( "exited", tShard.m_bExited );
	if ( tShard.m_tTarget.m_iChangeId )
	{
		sNewMeta.NamedVal ( "change_id", tShard.m_tTarget.m_iChangeId );
		sNewMeta.Named ( "target_layout" );
		SaveShardLayout ( sNewMeta, tShard.m_tTarget.m_dLayout );
		sNewMeta.Named ( "change_sources" );
		auto _ = sNewMeta.ArrayW();
		for ( const auto & sSource : tShard.m_tTarget.m_dSources )
			sNewMeta.String ( sSource );
	}

	sNewMeta.FinishBlocks();

	CSphString sMeta = sNewMeta.cstr();
	assert ( bson::ValidateJson ( sMeta.cstr() ) );
	if ( !WriteFileSynced ( GetShardFilename ( tShard.m_sIndexPath ), sMeta, sError ) )
		return false;

	return true;
}

bool ReadShardMetaFile ( const ShardIndex_c & tShard, CSphString & sMeta, CSphString & sError )
{
	CSphAutoreader tReader;
	if ( !tReader.Open ( GetShardFilename ( tShard.m_sIndexPath ), sError ) )
		return false;

	CSphFixedVector<char> dContent { (int)tReader.GetFilesize()+1 };
	tReader.GetBytes ( dContent.Begin(), dContent.GetLength()-1 );
	dContent.Last() = '\0';
	sMeta = dContent.Begin();
	return true;
}

bool LoadSentShardMeta ( const CSphString & sIndex, const CSphString & sMeta, ShardIndex_c & tShard, CSphString & sError )
{
	CSphString sDir = GetPathForNewIndex ( sIndex );
	CSphString sIndexPath = GetNewTablePath ( sIndex );

	StrVec_t dWarnings;
	if ( !MkDir ( sDir.cstr() ) || !WriteFileSynced ( GetShardFilename ( sIndexPath ), sMeta, sError )
		|| !LoadShardMeta ( sIndex.cstr(), sIndexPath, tShard, dWarnings, sError ) )
	{
		if ( sError.IsEmpty() )
			sError.SetSprintf ( "cannot create directory '%s'", sDir.cstr() );
		return false;
	}

	for ( const auto & sWarning : dWarnings )
		sphWarning ( "table '%s': %s", sIndex.cstr(), sWarning.cstr() );

	return true;
}

bool LoadShardMeta ( const char * szIndexName, const CSphString & sIndexPath, ShardIndex_c & tShard, StrVec_t & dWarnings, CSphString & sError )
{
	using namespace bson;

	tShard.m_sIndexPath = sIndexPath;

	std::unique_ptr<FilenameBuilder_i> pFilenameBuilder = CreateFilenameBuilder ( szIndexName );

	CSphVector<BYTE> dData;
	CSphString sMeta = GetShardFilename ( sIndexPath );
	if ( sphJsonParse ( dData, sMeta, sError )!=JsonFileParse_e::OK )
		return false;

	Bson_c tBson ( dData );
	if ( tBson.IsEmpty() || !tBson.IsAssoc() )
	{
		sError = "Something wrong read from shard meta - it is either empty, either not root object.";
		return false;
	}

	ReadSchemaJson ( tBson.ChildByName ( "schema" ), tShard.m_tSchema );
	LoadIndexSettingsJson ( tBson.ChildByName ( "index_settings" ), tShard.m_tSettings );

	CSphEmbeddedFiles tEmbeddedFiles;
	CSphString sWarning;
	if ( !tShard.m_tTokenizerSettings.Load ( pFilenameBuilder.get(), tBson.ChildByName ( "tokenizer_settings" ), tEmbeddedFiles, sWarning ) )
	{
		sError = sWarning.IsEmpty() ? "failed to load tokenizer settings" : sWarning;
		return false;
	}

	if ( !sWarning.IsEmpty() )
		dWarnings.Add ( sWarning );

	sWarning = "";
	tShard.m_tDictSettings.Load ( tBson.ChildByName ( "dictionary_settings" ), tEmbeddedFiles, pFilenameBuilder.get(), sWarning );
	if ( !sWarning.IsEmpty() )
		dWarnings.Add ( sWarning );

	auto tFieldFilterNode = tBson.ChildByName ( "field_filter_settings" );
	if ( !IsNullNode ( tFieldFilterNode ) )
		Bson_c ( tFieldFilterNode ).ForEach ( [&tShard] ( const NodeHandle_t & tNode ) { tShard.m_tFieldFilterSettings.m_dRegexps.Add ( String ( tNode ) ); } );

	tShard.m_iFirstVersion = Int ( tBson.ChildByName ( "first_version" ) );
	tShard.m_iLayoutVersion = Int ( tBson.ChildByName ( "layout_version" ) );
	tShard.m_sLeftCluster = String ( tBson.ChildByName ( "left_cluster" ) );
	tShard.m_bExited = Bool ( tBson.ChildByName ( "exited" ), false );
	tShard.m_dLayout = LoadShardLayout ( tBson.ChildByName ( "layout" ) );
	Bson_c ( tBson.ChildByName ( "shard_versions" ) ).ForEach ( [&tShard] ( const NodeHandle_t & tNode ) { tShard.m_dShardVersions.Add ( Int ( tNode ) ); } );
	tShard.m_tTarget.m_iChangeId = Int ( tBson.ChildByName ( "change_id" ) );
	tShard.m_tTarget.m_dLayout = LoadShardLayout ( tBson.ChildByName ( "target_layout" ) );
	Bson_c ( tBson.ChildByName ( "change_sources" ) ).ForEach ( [&tShard] ( const NodeHandle_t & tNode ) { tShard.m_tTarget.m_dSources.Add ( String ( tNode ) ); } );

	return true;
}

const ShardIndex_c * AsShard ( const DistributedIndex_t * pIndex )
{
	return pIndex && pIndex->GetType()==IndexType_e::SHARD ? ( const ShardIndex_c * )( pIndex ) : nullptr;
}

ShardIndex_c * AsShard ( DistributedIndex_t * pIndex )
{
	return pIndex && pIndex->GetType()==IndexType_e::SHARD ? ( ShardIndex_c * )( pIndex ) : nullptr;
}


int ParseShardRouteOrderId ( const CSphString & sName )
{
	// Shard order id lives in the "_s<digits>" suffix at the end of the
	// table name (e.g. "system.test_s0" -> 0). We only trust this suffix
	// shape so that a stray trailing number in some unrelated identifier
	// (e.g. "table_v2") does not get misread as a shard order.
	const char * sBeg = sName.cstr();
	if ( !sBeg )
		return -1;

	const char * sEnd = sBeg + sName.Length();
	const char * pDigit = sEnd;
	while ( pDigit > sBeg && isdigit ( (unsigned char)*(pDigit-1) ) )
		--pDigit;

	if ( pDigit == sEnd )
		return -1;

	if ( pDigit - sBeg < 2 || pDigit[-1] != 's' || pDigit[-2] != '_' )
		return -1;

	return (int)strtol ( pDigit, nullptr, 10 );
}

static bool ResolveSingleShardAgentTarget ( const char * szIndexName, const MultiAgentDescRefPtr_c & pAgent, CSphString & sTargetName, CSphString & sError )
{
	if ( !pAgent || !pAgent->GetLength() )
	{
		sError.SetSprintf ( "table '%s': invalid empty shard remote target", szIndexName );
		return false;
	}

	const CSphString & sAgentCfg = pAgent->GetConfigStr();
	for ( const auto & tMirror : *pAgent )
	{
		if ( tMirror.m_bBlackhole )
		{
			sError.SetSprintf ( "table '%s': shard remote target '%s' can not be blackhole", szIndexName, sAgentCfg.cstr() );
			return false;
		}

		StrVec_t dIndexes;
		ParseIndexList ( tMirror.m_sIndexes, dIndexes );
		if ( dIndexes.GetLength() != 1 )
		{
			sError.SetSprintf ( "table '%s': shard remote target '%s' must name exactly one remote table", szIndexName, sAgentCfg.cstr() );
			return false;
		}

		if ( sTargetName.IsEmpty() )
			sTargetName = dIndexes[0];
		else if ( sTargetName != dIndexes[0] )
		{
			sError.SetSprintf ( "table '%s': shard remote target '%s' must name the same remote table on every mirror", szIndexName, sAgentCfg.cstr() );
			return false;
		}
	}

	if ( sTargetName.IsEmpty() )
	{
		sError.SetSprintf ( "table '%s': invalid shard remote target '%s'", szIndexName, sAgentCfg.cstr() );
		return false;
	}

	return true;
}

bool BuildShardRouteTargets ( const char * szIndexName, ShardIndex_c & tShard, CSphString & sError )
{
	tShard.m_dRouteTargets.Resize ( 0 );
	tShard.m_dRouteTargets.Reserve ( tShard.m_dLocal.GetLength() + tShard.m_dAgents.GetLength() );

	int iMaxOrderId = -1;
	for ( const auto & sLocal : tShard.m_dLocal )
	{
		auto & tTarget = tShard.m_dRouteTargets.Add();
		tTarget.m_sName = sLocal;
		tTarget.m_iOrderId = ParseShardRouteOrderId ( sLocal );
		tTarget.m_bLocal = true;
		iMaxOrderId = Max ( iMaxOrderId, tTarget.m_iOrderId );
	}

	for ( const auto & pAgent : tShard.m_dAgents )
	{
		if ( !pAgent || !pAgent->GetLength() )
			continue;

		CSphString sTargetName;
		if ( !ResolveSingleShardAgentTarget ( szIndexName, pAgent, sTargetName, sError ) )
			return false;

		// The copies of a table whose layout the daemon keeps are chosen by what they know. A wrapper written by hand has
		// no layout and keeps its ha_strategy
		if ( pAgent->IsHA() && !tShard.m_dLayout.IsEmpty() )
			pAgent->ServeShardCopies();

		auto & tTarget = tShard.m_dRouteTargets.Add();
		tTarget.m_sName = sTargetName;
		tTarget.m_pAgent = pAgent;
		tTarget.m_bLocal = false;
		tTarget.m_iOrderId = ParseShardRouteOrderId ( tTarget.m_sName );
		iMaxOrderId = Max ( iMaxOrderId, tTarget.m_iOrderId );
	}

	int iNextOrderId = iMaxOrderId + 1;
	for ( auto & tTarget : tShard.m_dRouteTargets )
	{
		if ( tTarget.m_iOrderId >= 0 )
			continue;

		tTarget.m_iOrderId = iNextOrderId++;
	}

	tShard.m_dRouteTargets.Sort ( Lesser ( [] ( const ShardIndex_c::RouteTarget_t & a, const ShardIndex_c::RouteTarget_t & b ) {
		return a.m_iOrderId < b.m_iOrderId;
	} ) );

	for ( int i = 1; i < tShard.m_dRouteTargets.GetLength(); ++i )
	{
		if ( tShard.m_dRouteTargets[i-1].m_iOrderId != tShard.m_dRouteTargets[i].m_iOrderId )
			continue;

		sError.SetSprintf ( "table '%s': duplicate shard suffix order %d for targets '%s' and '%s'", szIndexName, tShard.m_dRouteTargets[i].m_iOrderId, tShard.m_dRouteTargets[i-1].m_sName.cstr(), tShard.m_dRouteTargets[i].m_sName.cstr() );
		return false;
	}

	if ( tShard.m_dRouteTargets.IsEmpty() )
	{
		sError.SetSprintf ( "table '%s': no valid shard route targets", szIndexName );
		return false;
	}

	for ( int i = 0; i < tShard.m_dRouteTargets.GetLength(); ++i )
		tShard.m_dRouteTargets[i].m_iRouteId = i;

	return true;
}
