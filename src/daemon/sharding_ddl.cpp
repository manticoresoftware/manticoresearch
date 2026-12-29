//
// Copyright (c) 2026, Manticore Software LTD (https://manticoresearch.com)
// All rights reserved
//
// This program is free software; you can redistribute it and/or modify
// it under the terms of the GNU General Public License. You should have
// received a copy of the GPL license along with this program; if you
// did not, you can find it at http://www.gnu.org/
//

#include "sharding_ddl.h"

#include "coroutine.h"
#include "searchdconfig.h"
#include "searchdha.h"
#include "replication/configuration.h"
#include "sharding_cluster.h"
#include "sharding_recovery.h"

static constexpr int64_t DEFAULT_TIMEOUT_SEC = 30;
// the replies of the nodes are waited for in milliseconds, and those have to fit an int
static constexpr int64_t MAX_TIMEOUT_SEC = INT_MAX/1000;
static constexpr int64_t IMPORT_WAIT_SEC = 10;
static constexpr int IMPORT_CHECK_MS = 1;
static const char * SHARD_NAME_PREFIX = "system.";

struct ShardingOptions_t
{
	std::optional<int64_t>	m_iShards;
	std::optional<int64_t>	m_iReplicas;
	std::optional<int64_t>	m_iTimeoutSec;
};


static bool IsShardingOption ( const CSphString & sName )
{
	return sName=="shards" || sName=="rf" || sName=="timeout";
}


bool IsShardedCreate ( const CreateTableSettings_t & tCreateTable )
{
	return tCreateTable.m_dOpts.any_of ( [] ( const NameValueStr_t & tOpt ) { return tOpt.m_sName=="shards" || tOpt.m_sName=="rf"; } );
}


static bool ParseShardingOptions ( const CSphVector<NameValueStr_t> & dOpts, ShardingOptions_t & tResult, CSphString & sError )
{
	for ( const auto & tOpt : dOpts )
	{
		if ( !IsShardingOption ( tOpt.m_sName ) )
			continue;

		std::optional<int64_t> & tValue = tOpt.m_sName=="shards" ? tResult.m_iShards : ( tOpt.m_sName=="rf" ? tResult.m_iReplicas : tResult.m_iTimeoutSec );
		if ( tValue )
			sError.SetSprintf ( "Duplicate parameter '%s' found", tOpt.m_sName.cstr() );
		else if ( tOpt.m_sValue.IsEmpty() )
			sError.SetSprintf ( "Parameter '%s' requires to have a value", tOpt.m_sName.cstr() );
		else if ( !VecTraits_T<const char> ( tOpt.m_sValue.cstr(), tOpt.m_sValue.Length() ).all_of ( [] ( char c ) { return c>='0' && c<='9'; } ) )
			sError.SetSprintf ( "Parameter '%s' requires to have a numeric value", tOpt.m_sName.cstr() );
		else
			tValue = CSphVariant ( tOpt.m_sValue.cstr() ).int64val();

		if ( !sError.IsEmpty() )
			return false;
	}

	return true;
}


static bool CheckTimeout ( const std::optional<int64_t> & iTimeoutSec, CSphString & sError )
{
	if ( iTimeoutSec && *iTimeoutSec<1 )
		sError = "You cannot set timeout less than 1 second";
	else if ( iTimeoutSec && *iTimeoutSec>MAX_TIMEOUT_SEC )
		sError.SetSprintf ( "You cannot set timeout greater than " INT64_FMT " seconds", MAX_TIMEOUT_SEC );

	return sError.IsEmpty();
}


static bool CheckShardingOptions ( const ShardingOptions_t & tOptions, bool bCluster, CSphString & sError )
{
	if ( !tOptions.m_iShards )
		sError = "option 'rf' needs 'shards'";
	else if ( *tOptions.m_iShards>MAX_SHARDS )
		sError.SetSprintf ( "Shard count cannot be greater than %d", MAX_SHARDS );
	else if ( !tOptions.m_iReplicas )
		sError = "Sharded table requires `rf=n`";
	else if ( !bCluster && *tOptions.m_iReplicas>1 )
		sError = "You cannot set rf greater than 1 when creating single node sharded table.";
	else if ( CheckTimeout ( tOptions.m_iTimeoutSec, sError ) && ( *tOptions.m_iReplicas<1 || *tOptions.m_iShards<1 ) )
		sError = "Invalid shards or rf options are set";

	return sError.IsEmpty();
}


bool ParseShardingDropOptions ( const CSphVector<NameValueStr_t> & dOpts, std::optional<int64_t> & iTimeoutSec, CSphString & sError )
{
	ShardingOptions_t tOptions;
	if ( !ParseShardingOptions ( dOpts, tOptions, sError ) )
		return false;

	iTimeoutSec = tOptions.m_iTimeoutSec;
	if ( dOpts.any_of ( [] ( const NameValueStr_t & tOpt ) { return tOpt.m_sName!="timeout"; } ) )
	{
		sError = "DROP TABLE takes no option but timeout";
		return false;
	}

	return CheckTimeout ( iTimeoutSec, sError );
}


CSphString ShardName ( const CSphString & sTable, int iShard )
{
	return SphSprintf ( "%s%s_s%d", SHARD_NAME_PREFIX, sTable.cstr(), iShard );
}


StrVec_t ShardNames ( const CSphString & sTable, int iShards )
{
	StrVec_t dNames;
	for ( int i=0; i<iShards; ++i )
		dNames.Add ( ShardName ( sTable, i ) );

	return dNames;
}


bool ParseShardName ( const CSphString & sName, CSphString & sTable, int & iShard )
{
	if ( !sName.Begins ( SHARD_NAME_PREFIX ) )
		return false;

	const char * szTable = sName.cstr() + strlen ( SHARD_NAME_PREFIX );
	const char * szNumber = nullptr;
	for ( const char * szFound = szTable; ( szFound = strstr ( szFound, "_s" ) )!=nullptr; ++szFound )
		szNumber = szFound;
	if ( !szNumber )
		return false;

	sTable.SetBinary ( szTable, int ( szNumber-szTable ) );
	iShard = atoi ( szNumber + strlen ( "_s" ) );
	return ShardName ( sTable, iShard )==sName;
}


static CreateTableSettings_t WithoutShardingOptions ( const CreateTableSettings_t & tCreateTable )
{
	CreateTableSettings_t tSettings = tCreateTable;
	tSettings.m_dOpts.Reset();
	for ( const auto & tOpt : tCreateTable.m_dOpts )
		if ( !IsShardingOption ( tOpt.m_sName ) && tOpt.m_sName!="type" )
			tSettings.m_dOpts.Add ( tOpt );

	return tSettings;
}


// shards are RT tables of this node: the statement cannot say otherwise
static bool CheckShardedOptions ( const CSphVector<NameValueStr_t> & dOpts, CSphString & sError )
{
	for ( const auto & tOpt : dOpts )
	{
		if ( tOpt.m_sName=="type" && tOpt.m_sValue!="rt" )
			sError = "Sharded table requires type='rt'";
		else if ( tOpt.m_sName=="local" || tOpt.m_sName=="agent" || tOpt.m_sName=="agent_persistent" || tOpt.m_sName=="agent_blackhole" )
			sError.SetSprintf ( "Parameter '%s' is not allowed for a sharded table", tOpt.m_sName.cstr() );

		if ( !sError.IsEmpty() )
			return false;
	}
	return true;
}


std::optional<CSphVector<int>> GetLocalShards ( const CSphString & sTable )
{
	auto pDist = GetDistr ( sTable );
	if ( !AsShard ( pDist.Ptr() ) || !pDist->m_dAgents.IsEmpty() || pDist->m_dLocal.IsEmpty() )
		return std::nullopt;

	CSphVector<int> dShards;
	for ( const auto & sLocal : pDist->m_dLocal )
	{
		CSphString sOwner;
		int iShard = 0;
		if ( !ParseShardName ( sLocal, sOwner, iShard ) || sOwner!=sTable )
			return std::nullopt;

		dShards.Add ( iShard );
	}

	return dShards;
}


// the replication cluster which has sharded tables, or empty
static CSphString GetShardingCluster()
{
	auto pDistributed = g_pDistIndexes->GetHash();
	for ( const auto & tIt : *pDistributed )
		if ( AsShard ( tIt.second.Ptr() ) && !tIt.second->m_sCluster.IsEmpty() )
			return tIt.second->m_sCluster;

	return CSphString();
}


bool StampShard ( const CSphString & sShard, int64_t iVersion, CSphString & sError )
{
	auto pServed = GetServed ( sShard );
	if ( !pServed )
	{
		sError.SetSprintf ( "table '%s' was dropped", sShard.cstr() );
		return false;
	}

	ServedIndexRefPtr_c pStamped = MakeFullClone ( pServed );
	pStamped->m_iShardLayoutVersion = iVersion;
	g_pLocalIndexes->Replace ( pStamped, sShard );
	return true;
}


// nothing reaches the daemon config until the whole table exists, so writing it is what creates the table.
// dCreated gets what the statement has made so far, the wrapper first
static bool CreateLocalShards ( const CSphString & sTable, const CreateTableSettings_t & tCreateTable, const ShardLayout_t & dLayout, StrVec_t & dCreated, StrVec_t & dWarnings, CSphString & sError )
{
	int64_t iFirstVersion = sphMicroTimer();
	CreateTableSettings_t tShard = WithoutShardingOptions ( tCreateTable );
	// an existing table must be an error, not a table that this statement takes for its own
	tShard.m_bIfNotExists = false;
	CreateTableSettings_t tWrapper = tShard;
	tWrapper.m_dOpts.Add ( { "type", "shard" } );
	for ( int iShard : dLayout[0].m_dShards )
	{
		CSphString sShard = ShardName ( sTable, iShard );
		if ( !CreateNewIndexConfigless ( sShard, tShard, dWarnings, sError, false ) )
			return false;

		dCreated.Add ( sShard );
		if ( !StampShard ( sShard, iFirstVersion, sError ) )
			return false;

		tWrapper.m_dOpts.Add ( { "local", sShard } );
	}

	ShardLayouts_t tLayouts { dLayout, {}, iFirstVersion };
	if ( !CreateNewIndexConfigless ( sTable, tWrapper, dWarnings, sError, false, &tLayouts ) )
		return false;

	dCreated.Insert ( 0, sTable );
	if ( !SaveConfigInt ( sError ) )
		return false;

	// only now: a daemon which dies earlier leaves a directory which the next table of the name may throw away
	KeepTableDir ( sTable );
	return true;
}


// a table of that name would be taken for a shard and removed with the others
static bool CheckShardNamesFree ( const CSphString & sTable, const CSphVector<int> & dShards, CSphString & sError )
{
	for ( int iShard : dShards )
	{
		CSphString sShard = ShardName ( sTable, iShard );
		if ( GetServed ( sShard ) || GetDistr ( sShard ) )
		{
			sError.SetSprintf ( "table '%s' already exists", sShard.cstr() );
			return false;
		}
	}
	return true;
}


static bool CreateMarkedShards ( const CSphString & sTable, const CreateTableSettings_t & tCreateTable, const ShardLayout_t & dLayout, TableNameReservation_c & tName, StrVec_t & dWarnings, CSphString & sError )
{
	const CSphVector<int> & dShards = dLayout[0].m_dShards;
	StrVec_t dShardNames;
	for ( int iShard : dShards )
		dShardNames.Add ( ShardName ( sTable, iShard ) );

	if ( !tName.Reserve ( dShardNames, NameUse_e::CREATE, sError ) || !CheckShardNamesFree ( sTable, dShards, sError ) || !CheckTableDirFree ( sTable, sError ) )
		return false;

	for ( int iShard : dShards )
		if ( !CheckTableDirFree ( ShardName ( sTable, iShard ), sError ) )
			return false;

	if ( !MarkShardingChange ( sTable, dShards.GetLength(), false, sError ) )
		return false;

	StrVec_t dCreated;
	if ( CreateLocalShards ( sTable, tCreateTable, dLayout, dCreated, dWarnings, sError ) )
	{
		UnmarkShardingChange ( sTable );
		return true;
	}

	// if this fails too, the mark stays and the next start tries again
	ConfigChange_c tChange;
	CSphString sRemoveError;
	if ( tChange.IsAllowed ( sRemoveError ) && RemoveTables ( dCreated, sRemoveError ) && SaveConfigInt ( sRemoveError ) )
		UnmarkShardingChange ( sTable );
	else
		sphWarning ( "failed to remove the remains of sharded table '%s': %s", sTable.cstr(), sRemoveError.cstr() );

	return false;
}


void CreateShardedTable ( RowBuffer_i & tOut, const CSphString & sTable, const CSphString & sCluster, const CreateTableSettings_t & tCreateTable, TableNameReservation_c & tName, CSphString & sWarning )
{
	CSphString sError;
	ShardingOptions_t tOptions;
	if ( !ParseShardingOptions ( tCreateTable.m_dOpts, tOptions, sError ) || !CheckShardingOptions ( tOptions, !sCluster.IsEmpty(), sError ) || !CheckShardedOptions ( tCreateTable.m_dOpts, sError ) )
	{
		tOut.Error ( sError.cstr() );
		return;
	}

	// only IF NOT EXISTS gets here with an existing table
	if ( GetServed ( sTable ) || GetDistr ( sTable ) )
	{
		tOut.Ok();
		return;
	}

	if ( !sCluster.IsEmpty() )
	{
		ClusterShardedCreate_t tCreate;
		tCreate.m_sTable = sTable;
		tCreate.m_sCluster = sCluster;
		tCreate.m_tShardSettings = WithoutShardingOptions ( tCreateTable );
		tCreate.m_iShards = (int)*tOptions.m_iShards;
		tCreate.m_iReplicas = *tOptions.m_iReplicas;
		tCreate.m_iTimeoutSec = tOptions.m_iTimeoutSec.value_or ( DEFAULT_TIMEOUT_SEC );
		if ( CreateClusterShardedTable ( tCreate, sError ) )
		{
			tOut.Ok();
			return;
		}

		tOut.Error ( sError.cstr() );
		return;
	}

	CSphString sShardingCluster = GetShardingCluster();
	if ( !sShardingCluster.IsEmpty() )
	{
		sError.SetSprintf ( "Local sharded tables cannot be created on a node that is part of a replication cluster ('%s'). Use CREATE TABLE %s:%s instead.",
			sShardingCluster.cstr(), sShardingCluster.cstr(), sTable.cstr() );
		tOut.Error ( sError.cstr() );
		return;
	}

	StrVec_t dNodes;
	dNodes.Add ( szIncomingProto() );
	ShardLayout_t dLayout = CreateShardLayout ( dNodes, (int)*tOptions.m_iShards, 1 );

	StrVec_t dWarnings;
	if ( !CreateMarkedShards ( sTable, tCreateTable, dLayout, tName, dWarnings, sError ) )
	{
		sError.SetSprintf ( "table '%s': CREATE TABLE failed: %s", sTable.cstr(), sError.cstr() );
		tOut.Error ( sError.cstr() );
		return;
	}

	sWarning = ConcatWarnings ( dWarnings );
	tOut.Ok ( 0, dWarnings.GetLength() );
}


// the shards of a table that DROP TABLE has to remove. A table that is not served may be the remains
// of a sharded table: a shard of it failed to load, or an earlier DROP did not finish
static CSphVector<int> GetShardsToDrop ( const CSphString & sTable )
{
	CSphVector<int> dShards;
	ShardLayout_t dLayout;
	auto pDist = GetDistr ( sTable );
	if ( pDist )
	{
		const ShardIndex_c * pShard = AsShard ( pDist.Ptr() );
		if ( pShard && pShard->m_sCluster.IsEmpty() )
			dLayout = pShard->m_dLayout;
	} else
	{
		if ( GetServed ( sTable ) || !IsUnservedWrapper ( sTable ) )
			return dShards;

		dLayout = ReadStoredLayout ( sTable );
		std::optional<ShardingMark_t> tMark = ReadShardingMark ( sTable );
		// dropped already: what is kept of it goes by itself
		if ( tMark && tMark->IsKeptCopies() )
			return dShards;

		if ( dLayout.IsEmpty() && tMark )
			for ( int i=0; i<tMark->m_iShards; ++i )
				dShards.Add ( i );
	}

	for ( const auto & tNode : dLayout )
		dShards.Append ( tNode.m_dShards );

	// the layout of a table of a cluster names each shard once per replica
	dShards.Uniq();
	return dShards;
}


// what is left of a DROP TABLE once nobody sees the table
struct ShardedDrop_t
{
	StrVec_t							m_dTables;	///< the table and its shards
	CSphVector<cServedIndexRefPtr_c>	m_dShards;	///< the shards that were served
	CSphString							m_sError;
};


// take the table and its shards out of sight and out of the daemon config; false when nothing was removed
static bool DetachShardedTable ( const CSphString & sTable, const CSphVector<int> & dShards, TableNameReservation_c & tName, ShardedDrop_t & tDrop )
{
	StrVec_t dTables;
	for ( int iShard : dShards )
	{
		CSphString sShard = ShardName ( sTable, iShard );
		auto pServed = GetServed ( sShard );
		// refused before anything is removed, so the table stays whole
		if ( pServed && !pServed->m_sCluster.IsEmpty() )
		{
			tDrop.m_sError.SetSprintf ( "DROP TABLE failed: unable to drop a cluster table '%s'", sShard.cstr() );
			return false;
		}
		dTables.Add ( sShard );
	}

	if ( !tName.Reserve ( dTables, NameUse_e::DROP, tDrop.m_sError ) || !MarkShardingChange ( sTable, dShards.GetLength(), true, tDrop.m_sError ) )
		return false;

	tDrop.m_dTables.Add ( sTable );
	tDrop.m_dTables.Append ( dTables );

	// the wrapper has no queries to wait for; while it is there, nothing is removed
	ConfigChange_c tChange;
	StrVec_t dWrapper;
	dWrapper.Add ( sTable );
	if ( !tChange.IsAllowed ( tDrop.m_sError ) || ( !RemoveTables ( dWrapper, tDrop.m_sError ) && GetDistr ( sTable ) ) )
	{
		UnmarkShardingChange ( sTable );
		return false;
	}

	for ( int i=1; i<tDrop.m_dTables.GetLength() && tDrop.m_sError.IsEmpty(); ++i )
	{
		const CSphString & sShard = tDrop.m_dTables[i];
		if ( !GetServed ( sShard ) )
			RemoveConfigIndex ( sShard ); // a shard that failed to load is still listed
		else if ( auto pShard = DetachLocalTable ( sShard, tDrop.m_sError ) )
			tDrop.m_dShards.Add ( std::move ( pShard ) );
	}

	CSphString sSaveError;
	if ( !SaveConfigInt ( sSaveError ) && tDrop.m_sError.IsEmpty() )
		tDrop.m_sError = sSaveError;

	return true;
}


// waits for the queries that still run on the shards, then deletes their files
static bool EraseShardedTable ( ShardedDrop_t & tDrop )
{
	for ( auto & pShard : tDrop.m_dShards )
		if ( !EraseDetachedTable ( std::move ( pShard ), tDrop.m_sError ) )
			return false;

	// a shard that could not be detached is still served: its files stay
	if ( !tDrop.m_sError.IsEmpty() )
		return false;

	for ( int i=1; i<tDrop.m_dTables.GetLength(); ++i )
		if ( !DeleteTableDirFiles ( sphGetConfiglessTablePath ( GetDataDirInt(), tDrop.m_dTables[i] ), tDrop.m_sError ) )
			return false;

	return true;
}


bool ReserveForDrop ( TableNameReservation_c & tName, const CSphString & sTable, CSphString & sError )
{
	int64_t tmDeadline = sphMicroTimer() + IMPORT_WAIT_SEC*1000000;
	while ( !tName.Reserve ( sTable, NameUse_e::DROP, sError ) )
	{
		// IMPORT TABLE of the name of a sharded table refuses at once, but holds the name while it does
		if ( !AsShard ( GetDistr ( sTable ).Ptr() ) )
			return false;

		if ( sphMicroTimer()>=tmDeadline || sphInterrupted() )
		{
			sError.SetSprintf ( "DROP TABLE failed: table '%s' is in use by another statement, retry later", sTable.cstr() );
			return false;
		}

		Threads::Coro::SleepMsec ( IMPORT_CHECK_MS );
	}
	sError = ""; // an attempt before the wait left its own
	return true;
}


static bool IsExitedTable ( const CSphString & sTable )
{
	auto pDist = GetDistr ( sTable );
	const ShardIndex_c * pShard = AsShard ( pDist.Ptr() );
	return pShard && pShard->m_bExited;
}


bool DropShardedTable ( RowBuffer_i & tOut, const CSphString & sTable, CSphString & sWarning )
{
	// a name which is no table must not be reserved: a CREATE of it at this moment would find a table being dropped
	if ( GetShardsToDrop ( sTable ).IsEmpty() )
		return false;

	TableNameReservation_c tName;
	ShardedDrop_t tDrop;
	if ( !ReserveForDrop ( tName, sTable, tDrop.m_sError ) )
	{
		// a name that an import holds otherwise is not a table yet, which the ordinary DROP says
		if ( !AsShard ( GetDistr ( sTable ).Ptr() ) )
			return false;

		tOut.Error ( tDrop.m_sError.cstr() );
		return true;
	}

	// another DROP may have ended during the wait
	CSphVector<int> dShards = GetShardsToDrop ( sTable );
	if ( dShards.IsEmpty() )
		return false;

	if ( IsExitedTable ( sTable ) )
	{
		if ( !DropExitedShardedTable ( sTable, dShards.Last()+1, tDrop.m_sError ) )
		{
			tOut.Error ( tDrop.m_sError.cstr() );
			return true;
		}

		if ( ReadShardingMark ( sTable ) )
		{
			sWarning = KeptCopiesError ( sTable );
			sphWarning ( "%s", sWarning.cstr() );
		}
		tOut.Ok ( 0, sWarning.IsEmpty() ? 0 : 1 );
		return true;
	}

	bool bDetached = DetachShardedTable ( sTable, dShards, tName, tDrop );
	if ( bDetached && EraseShardedTable ( tDrop ) )
	{
		UnmarkShardingChange ( sTable );
		tOut.Ok();
		return true;
	}

	if ( bDetached )
	{
		// what failed may name long paths, and the end says what to do: SetSprintf could cut it
		StringBuilder_c sMessage;
		sMessage.Sprintf ( "DROP TABLE failed: table '%s' is dropped in part (%s). Repeat DROP TABLE to remove the rest, or it is removed at the next start", sTable.cstr(), tDrop.m_sError.cstr() );
		sMessage.MoveTo ( tDrop.m_sError );
	}

	tOut.Error ( tDrop.m_sError.cstr() );
	return true;
}
