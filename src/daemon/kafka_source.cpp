//
// Copyright (c) 2026, Manticore Software LTD (https://manticoresearch.com)
// All rights reserved
//
// This program is free software; you can redistribute it and/or modify
// it under the terms of the GNU General Public License. You should have
// received a copy of the GPL license along with this program; if you
// did not, you can find it at http://www.gnu.org
//

#include "kafka_source.h"

#include "auth/auth_proto_mysql.h"
#include "client_task_info.h"
#include "coroutine.h"
#include "searchdaemon.h"
#include "searchdconfig.h"
#include "searchdha.h"
#include "show_mysql.h"
#include "sphinxrt.h"
#include "sphinxutils.h"
#include "table_ops.h"
#include "table_rows.h"

static constexpr const char * KAFKA_DEFAULT_GROUP = "manticore";
static constexpr int KAFKA_DEFAULT_BATCH = 100;

// a row of a source table: one consumer
struct KafkaSource_t
{
	CSphString						m_sFullName;
	CSphString						m_sBuffer;
	CSphString						m_sBrokers;
	CSphString						m_sTopics;
	CSphString						m_sGroup;
	CSphVector<int>					m_dPartitions;
	int								m_iBatch = 0;
	SmallStringHash_T<CSphString>	m_hKeys;
	CSphString						m_sQuery;
};

// a view table has one row per consumer of its source, equal except for the source name
struct KafkaViewRecord_t
{
	CSphString	m_sName;
	CSphString	m_sSource;
	CSphString	m_sDestination;
	CSphString	m_sSelect;
	CSphString	m_sQuery;
	bool		m_bSuspended = false;
	CSphVector<int64_t>	m_dIds;	// of the rows in the view table
};

// serialises the statements on sources and views; consumers take no locks
static Threads::Coro::Mutex_c g_tKafkaLock;
static CSphVector<std::unique_ptr<KafkaConsumer_c>> g_dKafkaConsumers GUARDED_BY ( g_tKafkaLock );

static CSphString KafkaTable ( const char * szPrefix, const CSphString & sName )
{
	CSphString sTable;
	sTable.SetSprintf ( "%s%s", szPrefix, sName.cstr() );
	return sTable;
}

// name of the source or view, given its system table
static CSphString KafkaName ( const char * szPrefix, const CSphString & sTable )
{
	int iPrefix = (int)strlen ( szPrefix );
	return sTable.SubString ( iPrefix, sTable.Length()-iPrefix );
}

// name of one consumer of a source
static CSphString ConsumerName ( const CSphString & sName, int iConsumer )
{
	CSphString sConsumer;
	sConsumer.SetSprintf ( "%s_%d", sName.cstr(), iConsumer );
	return sConsumer;
}

static CSphString BufferTable ( const CSphString & sName, int iConsumer )
{
	return KafkaTable ( KAFKA_BUFFER_PREFIX, ConsumerName ( sName, iConsumer ) );
}

// the rows of a system table; there must be some
static bool ReadRows ( const CSphString & sTable, const std::function<bool ( const TableRow_t & )> & fnRow, CSphString & sError )
{
	int iRows = 0;
	bool bOk = SelectRows ( AllRowsQuery ( sTable, DEFAULT_MAX_MATCHES ), [&] ( const AggrResult_t & tRes, const VecTraits_T<CSphMatch> & dMatches )
	{
		iRows = dMatches.GetLength();
		return dMatches.all_of ( [&] ( const CSphMatch & tMatch ) { return fnRow ( { tRes.m_tSchema, tMatch } ); } );
	}, sError );

	if ( bOk && !iRows )
		sError.SetSprintf ( "no rows in '%s'", sTable.cstr() );
	return bOk && iRows;
}

static bool ReadSourceRow ( const TableRow_t & tRow, KafkaSource_t & tSource, CSphString & sError )
{
	tSource.m_sFullName = tRow.GetStr ( "full_name" );
	tSource.m_sBuffer = tRow.GetStr ( "buffer_table" );
	tSource.m_sQuery = tRow.GetStr ( "original_query" );

	JsonObj_c tAttrs = tRow.GetJson ( "attrs" );
	JsonObj_c tBatch = tAttrs ? tAttrs.GetItem ( "batch" ) : JsonNull;
	if ( !tBatch )
	{
		sError = "the source has no readable settings";
		return false;
	}

	if ( !tAttrs.FetchStrItem ( tSource.m_sBrokers, "broker", sError ) || !tAttrs.FetchStrItem ( tSource.m_sTopics, "topic", sError )
		|| !tAttrs.FetchStrItem ( tSource.m_sGroup, "group", sError ) )
		return false;

	for ( const auto & tPartition : tAttrs.GetItem ( "partitions" ) )
		tSource.m_dPartitions.Add ( (int)tPartition.IntVal() );
	tSource.m_iBatch = tBatch.IsStr() ? atoi ( tBatch.SzVal() ) : (int)tBatch.IntVal(); // a stored source may keep it as a string

	for ( const auto & tKey : tRow.GetJson ( "custom_mapping" ) )
		if ( tKey.IsStr() )
			tSource.m_hKeys.Add ( tKey.StrVal(), tKey.Name() );
	return true;
}

static bool ReadSource ( const CSphString & sName, CSphVector<KafkaSource_t> & dSources, CSphString & sError )
{
	return ReadRows ( KafkaTable ( KAFKA_SOURCE_PREFIX, sName ), [&] ( const TableRow_t & tRow ) { return ReadSourceRow ( tRow, dSources.Add(), sError ); }, sError );
}

static bool ReadView ( const CSphString & sName, KafkaViewRecord_t & tView, CSphString & sError )
{
	// the rows differ only in the number of the consumer
	return ReadRows ( KafkaTable ( KAFKA_VIEW_PREFIX, sName ), [&] ( const TableRow_t & tRow )
	{
		CSphString sSourceName = tRow.GetStr ( "source_name" );
		const char * szIndex = strrchr ( sSourceName.scstr(), '_' );
		tView.m_sName = sName;
		tView.m_sSource = szIndex ? sSourceName.SubString ( 0, int ( szIndex-sSourceName.cstr() ) ) : sSourceName;
		tView.m_sDestination = tRow.GetStr ( "destination_name" );
		tView.m_sSelect = tRow.GetStr ( "query" );
		tView.m_sQuery = tRow.GetStr ( "original_query" );
		tView.m_bSuspended = tRow.GetInt ( "suspended" )!=0;
		tView.m_dIds.Add ( tRow.GetInt ( sphGetDocidName() ) );
		return true;
	}, sError );
}

static CSphVector<KafkaViewRecord_t> ReadViewsOfSource ( const CSphString & sSource )
{
	CSphVector<KafkaViewRecord_t> dViews;
	for ( const CSphString & sName : ListNamesByPrefix ( KAFKA_VIEW_PREFIX ) )
	{
		KafkaViewRecord_t tView;
		CSphString sError;
		if ( !ReadView ( sName, tView, sError ) )
			sphWarning ( "kafka view '%s': %s", sName.cstr(), sError.cstr() );
		else if ( tView.m_sSource.IsEmpty() )
			sphWarning ( "kafka view '%s': the view has no readable settings", sName.cstr() );
		else if ( tView.m_sSource==sSource )
			dViews.Add ( std::move ( tView ) );
	}
	return dViews;
}

static bool WriteViewRows ( const KafkaViewRecord_t & tView, int iConsumers, CSphString & sError )
{
	JsonObj_c tRows ( true );
	for ( int i = 0; i<iConsumers; ++i )
	{
		JsonObj_c tRow;
		tRow.AddInt ( "id", i<tView.m_dIds.GetLength() ? tView.m_dIds[i] : 0 );
		tRow.AddStr ( "name", tView.m_sName );
		tRow.AddStr ( "source_name", ConsumerName ( tView.m_sSource, i ) );
		tRow.AddStr ( "destination_name", tView.m_sDestination );
		tRow.AddStr ( "query", tView.m_sSelect );
		tRow.AddStr ( "original_query", tView.m_sQuery );
		tRow.AddInt ( "suspended", tView.m_bSuspended );
		tRows.AddItem ( tRow );
	}

	CSphString sTable = KafkaTable ( KAFKA_VIEW_PREFIX, tView.m_sName );
	// one REPLACE over the ids of the old rows, so the view keeps its definition if the daemon dies here
	if ( !ReplaceDocs ( sTable, tRows, sError ) )
		return false;

	// rows of consumers which the source, created anew, no longer has
	return iConsumers>=tView.m_dIds.GetLength() || DeleteRows ( sTable, tView.m_dIds.Slice ( iConsumers ), sError );
}

//////////////////////////////////////////////////////////////////////////

static bool ParseViewSelect ( const CSphString & sSelect, CSphVector<SqlStmt_t> & dStmt, CSphString & sError )
{
	if ( !sphParseSqlQuery ( FromStr ( sSelect ), dStmt, sError, session::GetCollation() ) )
		return false;

	if ( dStmt.GetLength()!=1 || dStmt[0].m_eStmt!=STMT_SELECT || !dStmt[0].m_tQuery.m_sJoinIdx.IsEmpty() )
	{
		sError = "a materialized view expects a single SELECT from a source";
		return false;
	}
	return true;
}

bool GetKafkaColumns ( const CSphString & sTable, CSphVector<KafkaColumn_t> & dColumns, CSphString & sError )
{
	auto pServed = GetServed ( sTable );
	if ( !ServedDesc_t::IsMutable ( pServed ) )
	{
		sError.SetSprintf ( "no table '%s'", sTable.cstr() );
		return false;
	}

	RIdx_T<RtIndex_i *> pIndex { pServed };
	const CSphSchema & tSchema = pIndex->GetInternalSchema();
	for ( int i = 0; i<tSchema.GetAttrsCount(); ++i )
	{
		const CSphColumnInfo & tAttr = tSchema.GetAttr(i);
		if ( sphIsInternalAttr ( tAttr ) || tSchema.GetField ( tAttr.m_sName.cstr() ) )
			continue;

		ESphAttr eType = tAttr.m_eAttrType;
		if ( tAttr.IsUuidLinkedDocid() )
			eType = SPH_ATTR_STRING;
		else if ( tAttr.m_sName==sphGetDocidName() )
			eType = SPH_ATTR_UINT64; // the schema calls it a bigint, but document ids are unsigned
		dColumns.Add ( { tAttr.m_sName, tAttr.m_sName, eType } );
	}
	for ( int i = 0; i<tSchema.GetFieldsCount(); ++i )
		dColumns.Add ( { tSchema.GetFieldName(i), tSchema.GetFieldName(i), SPH_ATTR_STRING } );

	return true;
}

static bool GetBufferColumns ( const KafkaSource_t & tSource, CSphVector<KafkaColumn_t> & dColumns, CSphString & sError )
{
	if ( !GetKafkaColumns ( tSource.m_sBuffer, dColumns, sError ) )
		return false;

	for ( KafkaColumn_t & tColumn : dColumns )
	{
		CSphString * pKey = tSource.m_hKeys ( tColumn.m_sName );
		if ( pKey )
			tColumn.m_sKey = *pKey;
	}
	return true;
}

static bool BuildConsumerSettings ( const CSphString & sName, const KafkaSource_t & tSource, const CSphVector<KafkaViewRecord_t> & dViews, KafkaConsumerSettings_t & tSettings, CSphString & sError )
{
	tSettings.m_sSource = sName;
	tSettings.m_sBrokers = tSource.m_sBrokers;
	sphSplit ( tSettings.m_dTopics, tSource.m_sTopics.cstr(), ", " );
	tSettings.m_sGroup = tSource.m_sGroup;
	tSettings.m_dPartitions = tSource.m_dPartitions;
	tSettings.m_iBatch = tSource.m_iBatch;
	tSettings.m_sBuffer = tSource.m_sBuffer;

	for ( const KafkaViewRecord_t & tView : dViews )
	{
		if ( tView.m_bSuspended )
			continue;

		CSphVector<SqlStmt_t> dStmt;
		if ( !ParseViewSelect ( tView.m_sSelect, dStmt, sError ) )
			return false;

		KafkaView_t & tTarget = tSettings.m_dViews.Add();
		tTarget.m_sDestination = tView.m_sDestination;
		tTarget.m_tQuery = dStmt[0].m_tQuery;
		tTarget.m_tQuery.m_sIndexes = tSource.m_sBuffer;
		// a stored view selects FROM system.buffer_..., which parses as a name with a subkey
		tTarget.m_tQuery.m_dStringSubkeys.Reset();
		tTarget.m_tQuery.m_iLimit = tSource.m_iBatch;
		tTarget.m_tQuery.m_iMaxMatches = Max ( tSource.m_iBatch, DEFAULT_MAX_MATCHES );
	}

	return tSettings.m_dViews.IsEmpty() || GetBufferColumns ( tSource, tSettings.m_dColumns, sError );
}

static void StopSource ( const CSphString & sName ) REQUIRES ( g_tKafkaLock )
{
	// the consumers stop in parallel
	for ( const auto & pConsumer : g_dKafkaConsumers )
		if ( pConsumer->GetSource()==sName )
			pConsumer->RequestStop();
	WakeLockWaits();

	ARRAY_FOREACH ( i, g_dKafkaConsumers )
		if ( g_dKafkaConsumers[i]->GetSource()==sName )
		{
			// Remove() keeps the last element alive in the unused tail of the vector
			g_dKafkaConsumers[i].reset();
			g_dKafkaConsumers.Remove ( i-- );
		}
}

// the consumers of the source must be stopped, as the check needs the buffer table
static bool CanRunView ( const KafkaViewRecord_t & tView, const KafkaSource_t & tSource, CSphString & sError )
{
	CSphVector<KafkaViewRecord_t> dViews;
	dViews.Add ( tView );
	KafkaConsumerSettings_t tSettings;
	return BuildConsumerSettings ( tView.m_sSource, tSource, dViews, tSettings, sError ) && KafkaConsumer_c ( std::move ( tSettings ) ).CanRunViews ( sError );
}

// consumers commit offsets for all views of their source, so one view which can't run keeps all of them stopped
static bool CanRunViews ( const CSphString & sSource, const CSphVector<KafkaViewRecord_t> & dViews )
{
	for ( const KafkaViewRecord_t & tView : dViews )
	{
		CSphVector<SqlStmt_t> dStmt;
		CSphString sError;
		if ( tView.m_bSuspended || ParseViewSelect ( tView.m_sSelect, dStmt, sError ) )
			continue;

		sphWarning ( "kafka source '%s' is not started: materialized view '%s' can't run: %s; DROP this view or ALTER it with suspended=1",
			sSource.cstr(), tView.m_sName.cstr(), sError.cstr() );
		return false;
	}
	return true;
}

// (re)starts consumers of a source according to the system tables
static bool RestartSource ( const CSphString & sName, CSphString & sError ) REQUIRES ( g_tKafkaLock )
{
	StopSource ( sName );
	if ( !GetServed ( KafkaTable ( KAFKA_SOURCE_PREFIX, sName ) ) )
		return true;

	CSphVector<KafkaSource_t> dSources;
	CSphString sReadError;
	// not a failure of the statement: it has to succeed for the DROP or ALTER which repairs the source
	if ( !ReadSource ( sName, dSources, sReadError ) )
	{
		sphWarning ( "kafka source '%s' is not started: %s", sName.cstr(), sReadError.cstr() );
		return true;
	}

	CSphVector<KafkaViewRecord_t> dViews = ReadViewsOfSource ( sName );
	if ( !CanRunViews ( sName, dViews ) )
		return true;

	for ( const KafkaSource_t & tSource : dSources )
	{
		KafkaConsumerSettings_t tSettings;
		if ( !BuildConsumerSettings ( sName, tSource, dViews, tSettings, sError ) )
			return false;

		if ( tSettings.m_dViews.IsEmpty() )
			continue;

		auto pConsumer = std::make_unique<KafkaConsumer_c> ( std::move ( tSettings ) );
		if ( !pConsumer->Start ( sError ) )
			return false;

		g_dKafkaConsumers.Add ( std::move ( pConsumer ) );
	}
	return true;
}

void StartKafkaSources()
{
	Threads::ScopedCoroMutex_t tLock ( g_tKafkaLock );
	for ( const CSphString & sName : ListNamesByPrefix ( KAFKA_SOURCE_PREFIX ) )
	{
		CSphString sError;
		if ( !RestartSource ( sName, sError ) )
			sphWarning ( "kafka source '%s' is not started: %s", sName.cstr(), sError.cstr() );
	}
}

void StopKafkaSources()
{
	Threads::CallCoroutine ( []
	{
		Threads::ScopedCoroMutex_t tLock ( g_tKafkaLock );
		for ( const auto & pConsumer : g_dKafkaConsumers )
			pConsumer->RequestStop();
		WakeLockWaits();
		g_dKafkaConsumers.Reset();
	});
}

//////////////////////////////////////////////////////////////////////////

struct KafkaSourceOptions_t
{
	CSphString		m_sBrokers;
	CSphString		m_sTopics;
	CSphString		m_sGroup = KAFKA_DEFAULT_GROUP;
	CSphVector<int>	m_dPartitions;
	int				m_iBatch = KAFKA_DEFAULT_BATCH;
	int				m_iConsumers = 1;
};

static bool ParseNumber ( const char * szValue, int iMin, int & iResult )
{
	char * pEnd = nullptr;
	long iValue = strtol ( szValue, &pEnd, 10 );
	if ( pEnd==szValue || *pEnd || iValue<iMin || iValue>INT_MAX )
		return false;

	iResult = (int)iValue;
	return true;
}

static bool ParsePartitions ( const char * szList, CSphVector<int> & dPartitions, CSphString & sError )
{
	for ( const CSphString & sPartition : sphSplit ( szList, ", " ) )
		if ( !ParseNumber ( sPartition.cstr(), 0, dPartitions.Add() ) )
		{
			sError.SetSprintf ( "Invalid partition value: %s", sPartition.cstr() );
			return false;
		}
	return true;
}

static bool ParseSourceOptions ( const CSphVector<NameValueStr_t> & dOptions, KafkaSourceOptions_t & tOptions, CSphString & sError )
{
	bool bTyped = false;
	for ( const NameValueStr_t & tOption : dOptions )
	{
		const CSphString & sName = tOption.m_sName;
		const char * szValue = tOption.m_sValue.scstr();
		bool bValid = true;

		if ( sName=="broker_list" )
			tOptions.m_sBrokers = szValue;
		else if ( sName=="topic_list" )
			tOptions.m_sTopics = szValue;
		else if ( sName=="consumer_group" )
			tOptions.m_sGroup = szValue;
		else if ( sName=="batch" )
			bValid = ParseNumber ( szValue, 1, tOptions.m_iBatch );
		else if ( sName=="num_consumers" )
			bValid = ParseNumber ( szValue, 1, tOptions.m_iConsumers ) && tOptions.m_iConsumers<=DEFAULT_MAX_MATCHES;
		else if ( sName=="partition_list" )
		{
			if ( !ParsePartitions ( szValue, tOptions.m_dPartitions, sError ) )
				return false;
		} else if ( sName=="type" )
		{
			bTyped = strcmp ( szValue, "kafka" )==0;
			bValid = bTyped;
		} else
		{
			sError.SetSprintf ( "unknown source option '%s'", sName.cstr() );
			return false;
		}

		if ( !bValid )
		{
			sError.SetSprintf ( "invalid value of '%s': '%s'", sName.cstr(), szValue );
			return false;
		}
	}

	if ( !bTyped )
	{
		sError = "type='kafka' is required";
		return false;
	}

	if ( tOptions.m_sBrokers.IsEmpty() || tOptions.m_sTopics.IsEmpty() )
	{
		sError = "broker_list and topic_list are required";
		return false;
	}

	if ( !tOptions.m_dPartitions.IsEmpty() && tOptions.m_iConsumers>1 )
	{
		sError = "You can't create multiple consumers when specifying a partition. In this case, num_consumers must be set to 1.";
		return false;
	}

	return true;
}

static bool DropKafkaTable ( const CSphString & sTable, CSphString & sError )
{
	return DropIndexInt ( sTable, true, false, sError );
}

static void AddSystemAttr ( CreateTableSettings_t & tSettings, const char * szName, ESphAttr eType )
{
	CreateTableAttr_t & tAttr = tSettings.m_dAttrs.Add();
	tAttr.m_tAttr.m_sName = szName;
	tAttr.m_tAttr.m_eAttrType = eType;
}

static void AddSystemField ( CreateTableSettings_t & tSettings, const char * szName, DWORD uFlags = CSphColumnInfo::FIELD_INDEXED | CSphColumnInfo::FIELD_STORED )
{
	CSphColumnInfo & tField = tSettings.m_dFields.Add();
	tField.m_sName = szName;
	tField.m_uFieldFlags = uFlags;
}

// a format contract: sources and views already stored in these columns must keep working
static CreateTableSettings_t SourceTableSettings()
{
	CreateTableSettings_t tSettings;
	AddSystemField ( tSettings, "type" );
	AddSystemAttr ( tSettings, "name", SPH_ATTR_STRING );
	AddSystemField ( tSettings, "name", CSphColumnInfo::FIELD_INDEXED );
	AddSystemField ( tSettings, "full_name" );
	AddSystemField ( tSettings, "buffer_table" );
	AddSystemAttr ( tSettings, "attrs", SPH_ATTR_JSON );
	AddSystemAttr ( tSettings, "custom_mapping", SPH_ATTR_JSON );
	AddSystemField ( tSettings, "original_query" );
	return tSettings;
}

static CreateTableSettings_t ViewTableSettings()
{
	CreateTableSettings_t tSettings;
	AddSystemAttr ( tSettings, "name", SPH_ATTR_STRING );
	AddSystemField ( tSettings, "name", CSphColumnInfo::FIELD_INDEXED );
	AddSystemField ( tSettings, "source_name" );
	AddSystemField ( tSettings, "destination_name" );
	AddSystemField ( tSettings, "query" );
	AddSystemField ( tSettings, "original_query" );
	AddSystemAttr ( tSettings, "suspended", SPH_ATTR_BOOL );
	return tSettings;
}

static JsonObj_c SourceAttrs ( const KafkaSourceOptions_t & tOptions )
{
	JsonObj_c tPartitions ( true );
	for ( int iPartition : tOptions.m_dPartitions )
	{
		JsonObj_c tPartition = JsonObj_c::CreateInt ( iPartition );
		tPartitions.AddItem ( tPartition );
	}

	JsonObj_c tAttrs;
	tAttrs.AddStr ( "broker", tOptions.m_sBrokers );
	tAttrs.AddStr ( "topic", tOptions.m_sTopics );
	tAttrs.AddStr ( "group", tOptions.m_sGroup );
	tAttrs.AddItem ( "partitions", tPartitions );
	tAttrs.AddInt ( "batch", tOptions.m_iBatch );
	return tAttrs;
}

static bool CreateSourceTables ( const CSphString & sName, const SqlStmt_t & tStmt, const KafkaSourceOptions_t & tOptions, const CSphString & sQuery, CSphString & sError )
{
	CreateTableSettings_t tBufferSettings = tStmt.m_tCreateTable;
	tBufferSettings.m_dOpts.Reset();

	JsonObj_c tMapping;
	ARRAY_FOREACH ( i, tStmt.m_dCallOptNames )
		tMapping.AddStr ( tStmt.m_dCallOptNames[i].cstr(), tStmt.m_dCallStrings[i] );

	if ( !CreateLocalTable ( tStmt.m_sIndex, SourceTableSettings(), sError ) )
		return false;

	JsonObj_c tAttrs = SourceAttrs ( tOptions );
	JsonObj_c tRows ( true );
	for ( int i = 0; i<tOptions.m_iConsumers; ++i )
	{
		CSphString sFullName = ConsumerName ( sName, i );
		CSphString sBuffer = BufferTable ( sName, i );
		if ( !CreateLocalTable ( sBuffer, tBufferSettings, sError ) )
			return false;

		JsonObj_c tRow;
		tRow.AddStr ( "type", "kafka" );
		tRow.AddStr ( "name", sName );
		tRow.AddStr ( "full_name", sFullName );
		tRow.AddStr ( "buffer_table", sBuffer );
		JsonObj_c tRowAttrs = tAttrs.Clone();
		tRow.AddItem ( "attrs", tRowAttrs );
		JsonObj_c tRowMapping = tMapping.Clone();
		tRow.AddItem ( "custom_mapping", tRowMapping );
		tRow.AddStr ( "original_query", sQuery );
		tRows.AddItem ( tRow );
	}
	return ReplaceDocs ( tStmt.m_sIndex, tRows, sError );
}

// the source table goes last, so a DROP which failed can be run again
static bool DropSourceTables ( const CSphString & sName, int iConsumers, CSphString & sError )
{
	for ( int i = 0; i<iConsumers; ++i )
	{
		CSphString sBuffer = BufferTable ( sName, i );
		// DROP waits until nobody holds the table, so don't keep the pointer which GetServed() returns
		bool bExists = !!GetServed ( sBuffer );
		if ( bExists && !DropKafkaTable ( sBuffer, sError ) )
			return false;
	}
	return DropKafkaTable ( KafkaTable ( KAFKA_SOURCE_PREFIX, sName ), sError );
}

// a kill between the creation of a system table and the write of its rows leaves it empty
static bool IsEmptyTable ( const CSphString & sTable )
{
	auto pServed = GetServed ( sTable );
	return ServedDesc_t::IsMutable ( pServed ) && !RIdx_T<RtIndex_i *> ( pServed )->GetStats().m_iTotalDocuments;
}

// starts again the consumers which a statement stopped, also when the statement failed
static bool ResumeSource ( const CSphString & sName, bool bDone, CSphString & sError ) REQUIRES ( g_tKafkaLock )
{
	CSphString sStartError;
	if ( RestartSource ( sName, sStartError ) )
		return bDone;

	if ( bDone )
		sError = sStartError;
	else
		sphWarning ( "kafka source '%s' is not started: %s", sName.cstr(), sStartError.cstr() );
	return false;
}

static bool CreateSource ( const CSphString & sName, const SqlStmt_t & tStmt, const CSphString & sQuery, CSphString & sError ) REQUIRES ( g_tKafkaLock )
{
	KafkaSourceOptions_t tOptions;
	if ( !ParseSourceOptions ( tStmt.m_tCreateTable.m_dOpts, tOptions, sError ) || !LoadKafkaLibrary ( sError ) )
		return false;

	if ( GetServed ( tStmt.m_sIndex ) )
	{
		sError.SetSprintf ( "Source %s already exist", sName.cstr() );
		return false;
	}

	if ( !CreateSourceTables ( sName, tStmt, tOptions, sQuery, sError ) )
	{
		CSphString sDropError;
		if ( !DropSourceTables ( sName, tOptions.m_iConsumers, sDropError ) )
			sphWarning ( "kafka source '%s': %s", sName.cstr(), sDropError.cstr() );
		return false;
	}

	// views left by DROP SOURCE stay suspended and follow the new number of consumers
	for ( const KafkaViewRecord_t & tView : ReadViewsOfSource ( sName ) )
		if ( !WriteViewRows ( tView, tOptions.m_iConsumers, sError ) )
			return false;

	return RestartSource ( sName, sError );
}

static bool CreateView ( const CSphString & sName, const SqlStmt_t & tStmt, const CSphString & sSelect, const CSphString & sQuery, EMYSQL_ERR & eError, CSphString & sError ) REQUIRES ( g_tKafkaLock )
{
	if ( GetServed ( tStmt.m_sIndex ) )
	{
		sError.SetSprintf ( "View %s already exist", sName.cstr() );
		return false;
	}

	const CSphString & sDestination = tStmt.m_sStringParam;
	if ( !GetServed ( sDestination ) && !GetDistr ( sDestination ) )
	{
		sError = "Destination table non exist";
		return false;
	}

	CSphVector<SqlStmt_t> dStmt;
	if ( !ParseViewSelect ( sSelect, dStmt, sError ) )
		return false;

	CSphQuery & tSelect = dStmt[0].m_tQuery;
	if ( tSelect.m_iLimit!=CSphQuery().m_iLimit || tSelect.m_iOffset )
	{
		sError = "Can't use query with limit";
		return false;
	}

	KafkaViewRecord_t tView;
	tView.m_sName = sName;
	tView.m_sSource = tSelect.m_sIndexes;
	tView.m_sSource.ToLower();
	tView.m_sDestination = sDestination;
	tView.m_sSelect = sSelect;
	tView.m_sQuery = sQuery;

	CSphString sSourceTable = KafkaTable ( KAFKA_SOURCE_PREFIX, tView.m_sSource );
	if ( !GetServed ( sSourceTable ) )
	{
		sError = "Chosen source not exist";
		return false;
	}

	// reading a source requires the permission to read its system table
	tSelect.m_sIndexes = sSourceTable;
	dStmt[0].m_sIndex = sSourceTable;
	if ( !SqlCheckPerms ( session::GetUser(), dStmt, sError ) )
	{
		eError = EMYSQL_ERR::ACCESS_DENIED_ERROR;
		return false;
	}

	CSphVector<KafkaSource_t> dSources;
	if ( !ReadSource ( tView.m_sSource, dSources, sError ) )
		return false;

	StopSource ( tView.m_sSource );
	if ( !CanRunView ( tView, dSources[0], sError ) || !CreateLocalTable ( tStmt.m_sIndex, ViewTableSettings(), sError ) )
		return ResumeSource ( tView.m_sSource, false, sError );

	if ( WriteViewRows ( tView, dSources.GetLength(), sError ) && RestartSource ( tView.m_sSource, sError ) )
		return true;

	CSphString sDropError;
	if ( !DropKafkaTable ( tStmt.m_sIndex, sDropError ) )
		sphWarning ( "kafka view '%s': %s", sName.cstr(), sDropError.cstr() );
	return ResumeSource ( tView.m_sSource, false, sError );
}

static bool AlterView ( const CSphString & sName, const SqlStmt_t & tStmt, int & iAffected, CSphString & sError ) REQUIRES ( g_tKafkaLock )
{
	if ( tStmt.m_sSetName!="suspended" || ( tStmt.m_iSetValue!=0 && tStmt.m_iSetValue!=1 ) )
	{
		sError = "only suspended=0 or suspended=1 can be altered";
		return false;
	}

	if ( !GetServed ( tStmt.m_sIndex ) )
	{
		sError.SetSprintf ( "no such materialized view '%s'", sName.cstr() );
		return false;
	}

	KafkaViewRecord_t tView;
	if ( !ReadView ( sName, tView, sError ) )
		return false;

	bool bSuspend = tStmt.m_iSetValue==1;
	if ( tView.m_bSuspended==bSuspend )
	{
		sError.SetSprintf ( "Selected materialized view has already %s", bSuspend ? "suspended" : "resumed" );
		return false;
	}

	if ( !GetServed ( KafkaTable ( KAFKA_SOURCE_PREFIX, tView.m_sSource ) ) )
	{
		sError.SetSprintf ( "Can't ALTER view without referred source. Create source (%s_0) first", tView.m_sSource.cstr() );
		return false;
	}

	CSphVector<SqlStmt_t> dStmt;
	if ( !bSuspend && !ParseViewSelect ( tView.m_sSelect, dStmt, sError ) )
		return false;

	CSphVector<KafkaSource_t> dSources;
	if ( !ReadSource ( tView.m_sSource, dSources, sError ) )
		return false;

	tView.m_bSuspended = bSuspend;
	StopSource ( tView.m_sSource );
	bool bWritten = WriteViewRows ( tView, dSources.GetLength(), sError );
	if ( bWritten )
		iAffected = dSources.GetLength();
	return ResumeSource ( tView.m_sSource, bWritten, sError );
}

static bool SuspendViews ( const CSphString & sName, int iConsumers, CSphString & sError )
{
	for ( KafkaViewRecord_t & tView : ReadViewsOfSource ( sName ) )
	{
		tView.m_bSuspended = true;
		if ( !WriteViewRows ( tView, iConsumers, sError ) )
			return false;
	}
	return true;
}

// DROP SOURCE changes its views, its buffers and its own table: it must not start when one of them can't be changed
static bool CheckSourceWritable ( const CSphString & sName, int iConsumers, CSphString & sError )
{
	StrVec_t dTables;
	dTables.Add ( KafkaTable ( KAFKA_SOURCE_PREFIX, sName ) );
	for ( int i = 0; i<iConsumers; ++i )
		dTables.Add ( BufferTable ( sName, i ) );
	for ( const KafkaViewRecord_t & tView : ReadViewsOfSource ( sName ) )
		dTables.Add ( KafkaTable ( KAFKA_VIEW_PREFIX, tView.m_sName ) );

	for ( const CSphString & sTable : dTables )
		if ( IsFrozen ( sTable ) )
		{
			sError.SetSprintf ( "table '%s' is frozen", sTable.cstr() );
			return false;
		}
	return true;
}

static bool DropSource ( const CSphString & sName, const SqlStmt_t & tStmt, int & iAffected, CSphString & sError ) REQUIRES ( g_tKafkaLock )
{
	if ( !GetServed ( tStmt.m_sIndex ) )
		return true;

	if ( IsEmptyTable ( tStmt.m_sIndex ) )
	{
		int iBuffers = 0;
		while ( GetServed ( BufferTable ( sName, iBuffers ) ) )
			++iBuffers;
		return DropSourceTables ( sName, iBuffers, sError );
	}

	// only the number of rows matters, so a source whose settings can't be read is dropped too
	int iConsumers = 0;
	auto fnCount = [&iConsumers] ( const TableRow_t & ) { ++iConsumers; return true; };
	if ( !ReadRows ( tStmt.m_sIndex, fnCount, sError ) || !CheckSourceWritable ( sName, iConsumers, sError ) )
		return false;

	StopSource ( sName );
	if ( !SuspendViews ( sName, iConsumers, sError ) || !DropSourceTables ( sName, iConsumers, sError ) )
		return ResumeSource ( sName, false, sError );

	iAffected = iConsumers;
	return true;
}

static bool DropView ( const CSphString & sName, const SqlStmt_t & tStmt, int & iAffected, CSphString & sError ) REQUIRES ( g_tKafkaLock )
{
	if ( !GetServed ( tStmt.m_sIndex ) )
		return true;

	if ( IsEmptyTable ( tStmt.m_sIndex ) )
		return DropKafkaTable ( tStmt.m_sIndex, sError );

	KafkaViewRecord_t tView;
	if ( !ReadView ( sName, tView, sError ) )
		return false;

	StopSource ( tView.m_sSource );
	bool bDropped = DropKafkaTable ( tStmt.m_sIndex, sError );
	if ( bDropped )
		iAffected = tView.m_dIds.GetLength();
	return ResumeSource ( tView.m_sSource, bDropped, sError );
}

//////////////////////////////////////////////////////////////////////////

// clients see the statement with a line per bracket and per quoted option
static CSphString FormatCreateSource ( const CSphString & sQuery )
{
	StringBuilder_c sResult;
	const char * pCur = sQuery.scstr();
	while ( *pCur && *pCur!=')' )
	{
		// the output given back as a statement has the line already
		if ( *pCur=='(' && pCur>sQuery.cstr() && pCur[-1]!='\n' )
			sResult << "\n";
		const char * pNext = *pCur=='\'' || *pCur=='"' ? SkipQuotedString ( pCur ) : pCur+1;
		sResult.AppendRawChunk ( { pCur, int ( pNext-pCur ) } );
		pCur = pNext;
	}
	if ( *pCur )
	{
		sResult << ")\n";
		++pCur;
	}

	const char * pOpen;
	while ( ( pOpen = strpbrk ( pCur, "'\"" ) )!=nullptr )
	{
		const char * pKeyEnd = pOpen;
		while ( pKeyEnd>pCur && ( sphIsSpace ( pKeyEnd[-1] ) || pKeyEnd[-1]=='=' ) )
			--pKeyEnd;
		const char * pKey = pKeyEnd;
		while ( pKey>pCur && sphIsAlpha ( pKey[-1] ) )
			--pKey;
		const char * pBefore = pKey;
		while ( pBefore>pCur && sphIsSpace ( pBefore[-1] ) )
			--pBefore;

		sResult.AppendRawChunk ( { pCur, int ( pBefore-pCur ) } );
		sResult.AppendRawChunk ( { pKey, int ( pKeyEnd-pKey ) } );
		sResult << "=";
		pCur = SkipQuotedString ( pOpen );
		sResult.AppendRawChunk ( { pOpen, int ( pCur-pOpen ) } );
		sResult << "\n";
	}
	sResult << pCur;
	return sResult.cstr();
}

static void SendKafkaNames ( RowBuffer_i & tOut, const char * szPrefix )
{
	tOut.HeadOfStrings ( { "name" } );
	for ( const CSphString & sName : ListNamesByPrefix ( szPrefix ) )
	{
		tOut.PutString ( sName );
		if ( !tOut.Commit() )
			break;
	}
	tOut.Eof();
}

static void ShowSource ( RowBuffer_i & tOut, const CSphString & sName, const SqlStmt_t & tStmt )
{
	if ( !GetServed ( tStmt.m_sIndex ) || IsEmptyTable ( tStmt.m_sIndex ) )
	{
		tOut.Ok();
		return;
	}

	CSphVector<KafkaSource_t> dSources;
	CSphString sError;
	if ( !ReadSource ( sName, dSources, sError ) )
	{
		tOut.Error ( sError.cstr() );
		return;
	}

	tOut.HeadTuplet ( "Source", "Create Table" );
	tOut.PutString ( sName );
	tOut.PutString ( FormatCreateSource ( dSources[0].m_sQuery ) );
	tOut.Commit();
	tOut.Eof();
}

static void ShowView ( RowBuffer_i & tOut, const CSphString & sName, const SqlStmt_t & tStmt )
{
	if ( !GetServed ( tStmt.m_sIndex ) || IsEmptyTable ( tStmt.m_sIndex ) )
	{
		tOut.Ok();
		return;
	}

	KafkaViewRecord_t tView;
	CSphString sError;
	if ( !ReadView ( sName, tView, sError ) )
	{
		tOut.Error ( sError.cstr() );
		return;
	}

	StringBuilder_c sQuery;
	for ( const char * pCur = tView.m_sQuery.scstr(); *pCur; ++pCur )
		if ( *pCur!='\n' )
			sQuery.AppendRawChunk ( { pCur, 1 } );

	tOut.HeadOfStrings ( { "View", "Create Table", "suspended" } );
	tOut.PutString ( sName );
	tOut.PutString ( sQuery );
	tOut.PutNumAsString ( (int)tView.m_bSuspended );
	tOut.Commit();
	tOut.Eof();
}

static CSphString TrimStatement ( Str_t sQuery )
{
	int iLen = sQuery.second;
	while ( iLen && ( sphIsSpace ( sQuery.first[iLen-1] ) || sQuery.first[iLen-1]==';' ) )
		--iLen;

	CSphString sResult;
	sResult.SetBinary ( sQuery.first, iLen );
	return sResult;
}

static void ModifyKafka ( RowBuffer_i & tOut, const CSphString & sName, const SqlStmt_t & tStmt, const CSphString & sQuery )
{
	CSphString sError;
	EMYSQL_ERR eError = EMYSQL_ERR::PARSE_ERROR;
	int iAffected = 0;
	bool bOk = false;

	Threads::ScopedCoroMutex_t tLock ( g_tKafkaLock );
	switch ( tStmt.m_eStmt )
	{
	case STMT_CREATE_SOURCE:
		bOk = CreateSource ( sName, tStmt, sQuery, sError );
		break;

	case STMT_CREATE_VIEW:
	{
		// the parser stores the position of AS, which is followed by the SELECT
		int iSelect = tStmt.m_iListStart + (int)strlen ( "AS" );
		CSphString sSelect = sQuery.SubString ( iSelect, sQuery.Length()-iSelect );
		sSelect.Trim();
		bOk = CreateView ( sName, tStmt, sSelect, sQuery, eError, sError );
		break;
	}

	case STMT_ALTER_VIEW:
		bOk = AlterView ( sName, tStmt, iAffected, sError );
		break;

	case STMT_DROP_SOURCE:
		bOk = DropSource ( sName, tStmt, iAffected, sError );
		break;

	case STMT_DROP_VIEW:
		bOk = DropView ( sName, tStmt, iAffected, sError );
		break;

	default:
		assert ( false && "not a Kafka statement" );
		break;
	}

	if ( bOk )
		tOut.Ok ( iAffected );
	else
		tOut.Error ( sError.cstr(), eError );
}

void HandleMysqlKafka ( RowBuffer_i & tOut, const SqlStmt_t & tStmt, Str_t sQuery )
{
	switch ( tStmt.m_eStmt )
	{
	case STMT_SHOW_SOURCES:
		SendKafkaNames ( tOut, KAFKA_SOURCE_PREFIX );
		return;

	case STMT_SHOW_VIEWS:
		SendKafkaNames ( tOut, KAFKA_VIEW_PREFIX );
		return;

	case STMT_SHOW_SOURCE:
		ShowSource ( tOut, KafkaName ( KAFKA_SOURCE_PREFIX, tStmt.m_sIndex ), tStmt );
		return;

	case STMT_SHOW_VIEW:
		ShowView ( tOut, KafkaName ( KAFKA_VIEW_PREFIX, tStmt.m_sIndex ), tStmt );
		return;

	default:
		break;
	}

	if ( !sphCheckWeCanModify ( tOut ) )
		return;

	if ( !IsConfigless() )
	{
		tOut.Error ( "Kafka sources require data_dir to be set in the config file" );
		return;
	}

	bool bSource = tStmt.m_eStmt==STMT_CREATE_SOURCE || tStmt.m_eStmt==STMT_DROP_SOURCE;
	ModifyKafka ( tOut, KafkaName ( bSource ? KAFKA_SOURCE_PREFIX : KAFKA_VIEW_PREFIX, tStmt.m_sIndex ), tStmt, TrimStatement ( sQuery ) );
}
