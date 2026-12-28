//
// Copyright (c) 2017-2026, Manticore Software LTD (https://manticoresearch.com)
// All rights reserved
//
// This program is free software; you can redistribute it and/or modify
// it under the terms of the GNU General Public License. You should have
// received a copy of the GPL license along with this program; if you
// did not, you can find it at http://www.gnu.org/
//

#ifndef _searchdconfig_
#define _searchdconfig_

#include "sphinxutils.h"
#include "indexsettings.h"
#include "coroutine.h"

enum class IndexType_e
{
	PLAIN = 0,
	TEMPLATE,
	RT,
	PERCOLATE,
	DISTR,
	SHARD,
	ERROR_, // simple "ERROR" doesn't work on win due to '#define ERROR 0' somewhere.
};

const char * szIndexType ( IndexType_e eType );

struct ClusterOptions_t
{
	SmallStringHash_T<CSphString> m_hOptions;

	void						Parse ( const CSphString & sOptions );
	[[nodiscard]] CSphString	AsStr () const;
	[[nodiscard]] bool			IsEmpty() const noexcept;
};

// cluster data that gets stored and loaded
struct ClusterDesc_t
{
	CSphString				m_sName;			// cluster name
	CSphString				m_sPath;			// path relative to data_dir
	sph::StringSet			m_hIndexes;			// list of index name in cluster
	StrVec_t				m_dClusterNodes;	// string list of nodes (node - address:API_port)
	ClusterOptions_t		m_tOptions;			// options for Galera
	int64_t					m_iFilesSeqNo = 0;	// seqno of the last command whose replay needs table files; 0 - none yet
	bool					m_bLacksRows = false;	// this node lacks rows of the cluster: it joins by SST and donates to nobody
	bool					m_bSelfBootstrapOnStartup = false;
	CSphString				m_sUser;			// user that owns that cluster

	bool					Parse ( const bson::Bson_c & tBson, const CSphString& sName, CSphString & sWarning );
	void					Save ( JsonEscapedBuilder& tOut ) const;
};


struct AgentConfigDesc_t
{
	CSphString		m_sConfig;
	bool			m_bPersistent = false;
	bool			m_bBlackhole = false;
};


struct IndexDescDistr_t
{
	StrVec_t		m_dLocals;
	CSphVector<AgentConfigDesc_t> m_dAgents;
	int				m_iAgentConnectTimeout = 0;
	int				m_iAgentQueryTimeout = 0;
	int				m_iAgentRetryCount = 0;
	bool			m_bDivideRemoteRanges = false;
	CSphString		m_sHaStrategy;

	bool			Parse ( const bson::Bson_c & tBson, CSphString & sWarning );
	void 			Save ( JsonEscapedBuilder& tOut ) const;
	void			Save ( CSphConfigSection & hIndex ) const;
};


struct IndexDesc_t
{
	CSphString	m_sName;
	CSphString	m_sPath;
	IndexType_e	m_eType = IndexType_e::ERROR_;
	int64_t		m_iShardLayoutVersion = 0;

	IndexDescDistr_t m_tDistr;

	bool		Parse ( const bson::Bson_c & tBson, const CSphString& sName, CSphString & sWarning );
	void		Save ( JsonEscapedBuilder& tOut ) const;
	void		Save ( CSphConfigSection & hIndex ) const;
};


// load data from internal config on daemon start
bool		LoadConfigInt ( const CSphConfig & hConf, const CSphString & sConfigFile, CSphString & sError );
bool		SaveConfigInt ( CSphString & sError );
// no config is saved after this: the shutdown is about to take the lists of tables and clusters apart
void		SealConfig();

// held by whoever deletes files of tables and then saves the config. The config is not sealed meanwhile. Once it is, the
// config which is there is the one of the next start, and nothing which it names may be deleted
class ConfigChange_c : public ISphNoncopyable
{
public:
	ConfigChange_c();
	~ConfigChange_c();
	bool IsAllowed ( CSphString & sError ) const;
};
// names of all tables of manticore.json, both served and not
StrVec_t	GetSavedTableNames();


// ALTER CLUSTER changes the cluster of a table without the lock of the table, and RENAME checks it under this one
extern Threads::Coro::Mutex_c g_tClusterAssignLock;

bool		CheckCreateTableSettings ( const CreateTableSettings_t & tCreateTable, CSphString & sError );
bool		CheckExistingTables ( const CSphString & sIndex, bool bIfNotExists, bool bNameQuoted, CSphString & sError );
bool		CheckCreateTableColumns ( const CreateTableSettings_t & tCreateTable, CSphString & sError );
bool		CheckCreateTable ( const CSphString & sIndex, const CreateTableSettings_t & tCreateTable, CSphString & sError );
struct DistributedIndex_t;
IndexDescDistr_t GetDistributedDesc ( const DistributedIndex_t & tDist );

// load indexes got from internal config on daemon indexes preload (part of ConfigureAndPreload work done here)
void		ConfigureAndPreloadConfiglessIndexes ( int & iValidIndexes, int & iCounter );

std::unique_ptr<FilenameBuilder_i> CreateFilenameBuilder ( const char * szIndex );

void		ModifyDaemonPaths ( CSphConfigSection & hSearchd, FixPathAbsolute_fn && fnPathFix = nullptr );
CSphString	GetDataDirInt();

// create string by join global data_dir and given path
CSphString	GetDatadirPath ( const CSphString& sPath );

bool		IsConfigless();
const CSphVector<ClusterDesc_t> & GetClustersInt();

struct DistributedIndex_t;
struct ShardIndex_c;
struct ShardLayouts_t;
class ServedIndex_c;
using cServedIndexRefPtr_c = CSphRefcountedPtr<const ServedIndex_c>;
CSphString	BuildCreateTableDistr ( const CSphString & sName, const DistributedIndex_t & tDistr );
CSphString	BuildCreateTableShard ( const CSphString & sName, const ShardIndex_c & tShard, ExtFilesFormat_e eExt, bool bShowTopology = false );
bool		SaveShardMeta ( const char * szIndexName, const ShardIndex_c & tShard, CSphString & sError );
bool		LoadShardMeta ( const char * szIndexName, const CSphString & sIndexPath, ShardIndex_c & tShard, StrVec_t & dWarnings, CSphString & sError );

/// pLayouts: the layouts that a shard table gets when it is made
bool		CreateNewIndexConfigless ( const CSphString & sIndex, const CreateTableSettings_t & tCreateTable, StrVec_t & dWarnings, CSphString & sError, bool bSaveConfig=true, const ShardLayouts_t * pLayouts=nullptr );
/// as above, from settings which are already filled in
bool		CreateIndexFromSettings ( const CSphString & sIndex, IndexSettingsContainer_i & tSettings, StrVec_t & dWarnings, CSphString & sError, bool bSaveConfig=true, const ShardLayouts_t * pLayouts=nullptr );
bool		AddExistingIndexConfigless ( const CSphString & sIndex, IndexType_e eType, StrVec_t & dWarnings, CSphString & sError );
/// drop a local table from the daemon's list of tables and from the config to be saved
void		RemoveConfigIndex ( const CSphString & sIndex );
/// the type of the table in the daemon config, as loaded or saved last; ERROR_ when it is not listed
IndexType_e	GetDaemonConfigType ( const CSphString & sIndex );
/// remove the files and the directory of a table, its meta file last
bool		DeleteTableDirFiles ( const CSphString & sDir, CSphString & sError );
/// the file which describes a sharded table, as another node needs it
bool		ReadShardMetaFile ( const ShardIndex_c & tShard, CSphString & sMeta, CSphString & sError );

/// the directory of a table made with pLayouts and without bSaveConfig stays: the config has the table now
void		KeepTableDir ( const CSphString & sIndex );

/// where the meta of a sharded table of this name is kept
CSphString	GetShardMetaPath ( const CSphString & sTable );

/// fills tShard from the meta which another node sent, and keeps the meta; the parts are left empty
bool		LoadSentShardMeta ( const CSphString & sIndex, const CSphString & sMeta, ShardIndex_c & tShard, CSphString & sError );

/// write sFile through a temporary file, so that after a crash it is either whole or as it was
bool		WriteFileSynced ( const CSphString & sFile, const CSphString & sContent, CSphString & sError );
bool		DropIndexInt ( const CSphString & sIndex, bool bIfExists, bool bForce, CSphString & sError, CSphString * pWarning=nullptr, bool bSaveConfig=true );
/// local tables whose live files IMPORT TABLE would take from this path
StrVec_t	GetTablesOfFiles ( const CSphString & sPathToIndex );
// bLink: files that are not rewritten become hard links, not copies
bool		CopyIndexFiles ( const CSphString & sIndex, const CSphString & sPathToIndex, bool & bPQ, StrVec_t & dWarnings, CSphString & sError, bool bLink=false );
// copy or rename of a mutable table by its files; the source must be frozen, so that they do not change
class FrozenTable_c;
bool		CopyTableFiles ( FrozenTable_c & tFrom, const CSphString & sTo, StrVec_t & dWarnings, CSphString & sError );
bool		MoveTableFiles ( const CSphString & sFrom, cServedIndexRefPtr_c & pFrom, const CSphString & sTo, StrVec_t & dWarnings, CSphString & sError );
bool		IsDistrTableHasSystem ( const DistributedIndex_t & tDistr, bool bForce );

enum RunIdx_e : int {
	NOTSERVED = 0,
	LOCAL,
	DISTR,
};
RunIdx_e		IndexIsServed ( const CSphString& sName );

int ParseShardRouteOrderId ( const CSphString & sName );
bool BuildShardRouteTargets ( const char * szIndexName, ShardIndex_c & tShard, CSphString & sError );

#endif // _searchdconfig_
