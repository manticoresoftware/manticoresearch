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

#include "accumulator.h"
#include "client_session.h"
#include "client_task_info.h"
#include "coroutine.h"
#include "conversion.h"
#include "queuecreator.h"
#include "search_handler.h"
#include "searchdaemon.h"
#include "searchdreplication.h"
#include "searchd_shard.h"
#include "searchdha.h"
#include "searchdsql.h"
#include "sphinxint.h"
#include "sphinxrt.h"
#include "sphinxql_debug.h"
#include "attribute.h"
#include "sphinxjsonquery.h"
#include "sphinxquery/xqparser.h"
#include "sphinxutils.h"
#include "task_info.h"

// librdkafka is loaded at run time, so only the used part of its C API is declared here
struct rd_kafka_conf_s;
struct rd_kafka_topic_partition_list_s;
struct rd_kafka_queue_s;
struct rd_kafka_event_s;
struct rd_kafka_error_s;
struct rd_kafka_topic_s;

struct KafkaMessage_t // the head of rd_kafka_message_t
{
	int			m_iError;
	rd_kafka_topic_s *	m_pTopic;
	int32_t		m_iPartition;
	void *		m_pPayload;
	size_t		m_uLength;
	void *		m_pKey;
	size_t		m_uKeyLength;
	int64_t		m_iOffset;
};

using KafkaRebalance_fn = void (*) ( rd_kafka_s *, int, rd_kafka_topic_partition_list_s *, void * );

static constexpr int KAFKA_CONSUMER = 1;				// RD_KAFKA_CONSUMER
static constexpr int KAFKA_ERR_PARTITION_EOF = -191;	// RD_KAFKA_RESP_ERR__PARTITION_EOF
static constexpr int KAFKA_ASSIGN_PARTITIONS = -175;	// RD_KAFKA_RESP_ERR__ASSIGN_PARTITIONS
static constexpr int KAFKA_ANY_PARTITION = -1;			// RD_KAFKA_PARTITION_UA
static constexpr int KAFKA_NO_CONSUMER_CLOSE = 0x8;		// RD_KAFKA_DESTROY_F_NO_CONSUMER_CLOSE

static rd_kafka_conf_s * (*sph_rd_kafka_conf_new) () = nullptr;
static void (*sph_rd_kafka_conf_destroy) ( rd_kafka_conf_s * ) = nullptr;
static int (*sph_rd_kafka_conf_set) ( rd_kafka_conf_s *, const char *, const char *, char *, size_t ) = nullptr;
static rd_kafka_s * (*sph_rd_kafka_new) ( int, rd_kafka_conf_s *, char *, size_t ) = nullptr;
static void (*sph_rd_kafka_destroy) ( rd_kafka_s * ) = nullptr;
static void (*sph_rd_kafka_destroy_flags) ( rd_kafka_s *, int ) = nullptr;
static int (*sph_rd_kafka_poll_set_consumer) ( rd_kafka_s * ) = nullptr;
static rd_kafka_topic_partition_list_s * (*sph_rd_kafka_topic_partition_list_new) ( int ) = nullptr;
static void * (*sph_rd_kafka_topic_partition_list_add) ( rd_kafka_topic_partition_list_s *, const char *, int32_t ) = nullptr;
static void (*sph_rd_kafka_topic_partition_list_destroy) ( rd_kafka_topic_partition_list_s * ) = nullptr;
static int (*sph_rd_kafka_subscribe) ( rd_kafka_s *, const rd_kafka_topic_partition_list_s * ) = nullptr;
static int (*sph_rd_kafka_assign) ( rd_kafka_s *, const rd_kafka_topic_partition_list_s * ) = nullptr;
static KafkaMessage_t * (*sph_rd_kafka_consumer_poll) ( rd_kafka_s *, int ) = nullptr;
static void (*sph_rd_kafka_message_destroy) ( KafkaMessage_t * ) = nullptr;
static int (*sph_rd_kafka_commit) ( rd_kafka_s *, const rd_kafka_topic_partition_list_s *, int ) = nullptr;
static rd_kafka_queue_s * (*sph_rd_kafka_queue_new) ( rd_kafka_s * ) = nullptr;
static rd_kafka_event_s * (*sph_rd_kafka_queue_poll) ( rd_kafka_queue_s *, int ) = nullptr;
static void (*sph_rd_kafka_queue_destroy) ( rd_kafka_queue_s * ) = nullptr;
static void (*sph_rd_kafka_event_destroy) ( rd_kafka_event_s * ) = nullptr;
static rd_kafka_error_s * (*sph_rd_kafka_consumer_close_queue) ( rd_kafka_s *, rd_kafka_queue_s * ) = nullptr;
static int (*sph_rd_kafka_consumer_closed) ( rd_kafka_s * ) = nullptr;
static void (*sph_rd_kafka_error_destroy) ( rd_kafka_error_s * ) = nullptr;
static const char * (*sph_rd_kafka_err2str) ( int ) = nullptr;
static void (*sph_rd_kafka_conf_set_rebalance_cb) ( rd_kafka_conf_s *, KafkaRebalance_fn ) = nullptr;
static void (*sph_rd_kafka_conf_set_opaque) ( rd_kafka_conf_s *, void * ) = nullptr;
static int (*sph_rd_kafka_assignment) ( rd_kafka_s *, rd_kafka_topic_partition_list_s ** ) = nullptr;
static int (*sph_rd_kafka_pause_partitions) ( rd_kafka_s *, rd_kafka_topic_partition_list_s * ) = nullptr;
static int (*sph_rd_kafka_resume_partitions) ( rd_kafka_s *, rd_kafka_topic_partition_list_s * ) = nullptr;
static const char * (*sph_rd_kafka_topic_name) ( const rd_kafka_topic_s * ) = nullptr;
static int (*sph_rd_kafka_topic_partition_list_set_offset) ( rd_kafka_topic_partition_list_s *, const char *, int32_t, int64_t ) = nullptr;

bool LoadKafkaLibrary ( CSphString & sError )
{
#if __APPLE__
	static CSphDynamicLibrary dLib ( "librdkafka.1.dylib" );
#elif _WIN32
	static CSphDynamicLibrary dLib ( "rdkafka.dll" );
#else
	static CSphDynamicLibrary dLib ( "librdkafka.so.1" );
#endif
	const char * dNames[] = {
		"rd_kafka_conf_new",
		"rd_kafka_conf_destroy",
		"rd_kafka_conf_set",
		"rd_kafka_new",
		"rd_kafka_destroy",
		"rd_kafka_destroy_flags",
		"rd_kafka_poll_set_consumer",
		"rd_kafka_topic_partition_list_new",
		"rd_kafka_topic_partition_list_add",
		"rd_kafka_topic_partition_list_destroy",
		"rd_kafka_subscribe",
		"rd_kafka_assign",
		"rd_kafka_consumer_poll",
		"rd_kafka_message_destroy",
		"rd_kafka_commit",
		"rd_kafka_queue_new",
		"rd_kafka_queue_poll",
		"rd_kafka_queue_destroy",
		"rd_kafka_event_destroy",
		"rd_kafka_consumer_close_queue",
		"rd_kafka_consumer_closed",
		"rd_kafka_error_destroy",
		"rd_kafka_err2str",
		"rd_kafka_conf_set_rebalance_cb",
		"rd_kafka_conf_set_opaque",
		"rd_kafka_assignment",
		"rd_kafka_pause_partitions",
		"rd_kafka_resume_partitions",
		"rd_kafka_topic_name",
		"rd_kafka_topic_partition_list_set_offset",
	};
	void ** dFuncs[] = {
		(void**)&sph_rd_kafka_conf_new,
		(void**)&sph_rd_kafka_conf_destroy,
		(void**)&sph_rd_kafka_conf_set,
		(void**)&sph_rd_kafka_new,
		(void**)&sph_rd_kafka_destroy,
		(void**)&sph_rd_kafka_destroy_flags,
		(void**)&sph_rd_kafka_poll_set_consumer,
		(void**)&sph_rd_kafka_topic_partition_list_new,
		(void**)&sph_rd_kafka_topic_partition_list_add,
		(void**)&sph_rd_kafka_topic_partition_list_destroy,
		(void**)&sph_rd_kafka_subscribe,
		(void**)&sph_rd_kafka_assign,
		(void**)&sph_rd_kafka_consumer_poll,
		(void**)&sph_rd_kafka_message_destroy,
		(void**)&sph_rd_kafka_commit,
		(void**)&sph_rd_kafka_queue_new,
		(void**)&sph_rd_kafka_queue_poll,
		(void**)&sph_rd_kafka_queue_destroy,
		(void**)&sph_rd_kafka_event_destroy,
		(void**)&sph_rd_kafka_consumer_close_queue,
		(void**)&sph_rd_kafka_consumer_closed,
		(void**)&sph_rd_kafka_error_destroy,
		(void**)&sph_rd_kafka_err2str,
		(void**)&sph_rd_kafka_conf_set_rebalance_cb,
		(void**)&sph_rd_kafka_conf_set_opaque,
		(void**)&sph_rd_kafka_assignment,
		(void**)&sph_rd_kafka_pause_partitions,
		(void**)&sph_rd_kafka_resume_partitions,
		(void**)&sph_rd_kafka_topic_name,
		(void**)&sph_rd_kafka_topic_partition_list_set_offset,
	};
	static_assert ( sizeof(dNames)/sizeof(dNames[0])==sizeof(dFuncs)/sizeof(dFuncs[0]), "names and functions of librdkafka differ" );

	if ( dLib.LoadSymbols ( dNames, dFuncs, sizeof(dNames)/sizeof(dNames[0]) ) )
		return true;

	sError = "Kafka sources require librdkafka, which can't be loaded";
	return false;
}

//////////////////////////////////////////////////////////////////////////

// statement handlers work within a client session
class KafkaSession_c
{
public:
	explicit KafkaSession_c ( const std::atomic<bool> * pStop=nullptr )
	{
		m_tInfo->SetClientSession ( m_pSession.get() );
		m_tInfo->m_pStopLockWait = pStop;
	}
	~KafkaSession_c()	{ m_tInfo->SetClientSession ( nullptr ); }

private:
	std::unique_ptr<ClientSession_c>	m_pSession = std::make_unique<ClientSession_c>();
	ScopedInfo_T<ClientTaskInfo_t>		m_tInfo { new ClientTaskInfo_t };
};

class KafkaErrorReporter_c final : public StmtErrorReporter_i
{
public:
	CSphString	m_sError;
	bool		m_bValueRefused = false;

	void ValueError ( const char * sError ) final { m_bValueRefused = true; m_sError = sError; }
	void Ok ( int, const CSphString &, int64_t ) final {}
	void Ok ( int, int ) final {}
	void ErrorEx ( EMYSQL_ERR, const char * sError ) final { m_sError = sError; }
	RowBuffer_i * GetBuffer() final { return nullptr; }
};

// a write to a frozen table may wait until UNFREEZE, and a consumer which waits does not poll and loses its partitions
bool IsFrozen ( const CSphString & sTable )
{
	auto pServed = GetServed ( sTable );
	return ServedDesc_t::IsMutable ( pServed ) && RIdx_T<RtIndex_i *> ( pServed )->GetNumOfLocks()>0;
}

static KafkaStore_e InsertRows ( const SqlStmt_t & tStmt, CSphString & sError, const std::atomic<bool> * pStop=nullptr )
{
	if ( !tStmt.m_iRowsAffected )
		return KafkaStore_e::STORED;

	if ( IsFrozen ( tStmt.m_sIndex ) )
	{
		sError.SetSprintf ( "table '%s' is frozen", tStmt.m_sIndex.cstr() );
		return KafkaStore_e::FAILED;
	}

	KafkaSession_c tSession ( pStop );
	KafkaErrorReporter_c tOut;
	sphHandleMysqlInsert ( tOut, tStmt );
	sError = tOut.m_sError;
	if ( sError.IsEmpty() )
		return KafkaStore_e::STORED;

	return tOut.m_bValueRefused ? KafkaStore_e::VALUE_REFUSED : KafkaStore_e::FAILED;
}

bool SelectRows ( const CSphQuery & tQuery, const std::function<bool ( const AggrResult_t &, const VecTraits_T<CSphMatch> & )> & fnRead, CSphString & sError )
{
	KafkaSession_c tSession;
	SearchHandler_c tHandler ( 1, sphCreatePlainQueryParser(), QUERY_SQL, true );
	tHandler.SetQuery ( 0, tQuery, nullptr );
	tHandler.m_dQueries[0].m_uDebugFlags |= QUERY_DEBUG_NO_LOG;
	tHandler.RunQueries();

	const AggrResult_t & tRes = tHandler.m_dAggrResults[0];
	if ( !tRes.m_iSuccesses )
	{
		sError = tRes.m_sError;
		return false;
	}

	return tRes.IsEmpty() || fnRead ( tRes, tRes.m_dResults.First().m_dMatches.Slice ( tRes.m_iOffset, tRes.m_iCount ) );
}

template<typename T>
static void SetKafkaList ( SqlInsert_t & tValue, ByteBlob_t dBlob )
{
	tValue.m_iType = SqlInsert_t::CONST_MVA;
	tValue.m_pVals = new RefcountedVector_c<AttrValue_t>;
	for ( T tElem : VecTraits_T<T> ( (T*)dBlob.first, dBlob.second / sizeof(T) ) )
		tValue.m_pVals->Add ( { (int64_t)tElem, (float)tElem, std::is_floating_point<T>::value } );
}

// a value of a JSON field, such as doc.tags, gets the type which the same JSON would have in an inserted document
static bool SetKafkaJsonField ( SqlInsert_t & tValue, ByteBlob_t dField, CSphString & sError )
{
	ESphJsonType eType = dField.second ? ESphJsonType ( *dField.first ) : JSON_NULL;
	if ( eType==JSON_NULL )
	{
		tValue.m_iType = SqlInsert_t::TOK_NULL;
		return true;
	}

	JsonEscapedBuilder sDoc;
	sDoc << "{\"v\":";
	sphJsonFieldFormat ( sDoc, dField.first+1, eType, true );
	sDoc << "}";

	SqlStmt_t tStmt;
	if ( !ParseJsonInsertSource ( JsonObj_c ( sDoc.cstr() ), tStmt, false, sError ) )
		return false;

	tValue = tStmt.m_dInsertValues[0];
	return true;
}

// turns a value of a found row back into an insert value
static bool MakeKafkaValue ( const CSphMatch & tMatch, const CSphColumnInfo & tColumn, SqlInsert_t & tValue, CSphString & sError )
{
	const SphAttr_t tAttr = tMatch.GetAttr ( tColumn.m_tLocator );
	switch ( tColumn.m_eAttrType )
	{
	case SPH_ATTR_INTEGER:
	case SPH_ATTR_BOOL:
	case SPH_ATTR_BIGINT:
	case SPH_ATTR_TIMESTAMP:
	case SPH_ATTR_TOKENCOUNT:
		tValue.m_iType = SqlInsert_t::CONST_INT;
		tValue.SetValueInt ( (int64_t)tAttr );
		return true;

	case SPH_ATTR_FLOAT:
		tValue.m_iType = SqlInsert_t::CONST_FLOAT;
		tValue.m_fVal = tMatch.GetAttrFloat ( tColumn.m_tLocator );
		return true;

	case SPH_ATTR_DOUBLE:
		tValue.m_iType = SqlInsert_t::CONST_FLOAT;
		tValue.m_fVal = (float)sphQW2D ( tAttr );
		return true;

	default:
		break;
	}

	const ByteBlob_t dBlob = sphUnpackPtrAttr ( (const BYTE *)tAttr );
	switch ( tColumn.m_eAttrType )
	{
	case SPH_ATTR_STRINGPTR:
		tValue.m_iType = SqlInsert_t::QUOTED_STRING;
		tValue.m_sVal.SetBinary ( (const char *)dBlob.first, dBlob.second );
		return true;

	case SPH_ATTR_JSON_PTR:
	{
		tValue.m_iType = SqlInsert_t::QUOTED_STRING;
		JsonEscapedBuilder sJson;
		if ( dBlob.second )
			sphJsonFormat ( sJson, dBlob.first );
		// copy: the json parser needs the zeroes which CSphString keeps after the text
		tValue.m_sVal = sJson.cstr();
		return true;
	}

	case SPH_ATTR_JSON_FIELD_PTR:
		return SetKafkaJsonField ( tValue, dBlob, sError );

	case SPH_ATTR_UINT32SET_PTR:
		SetKafkaList<DWORD> ( tValue, dBlob );
		return true;

	case SPH_ATTR_INT64SET_PTR:
		SetKafkaList<int64_t> ( tValue, dBlob );
		return true;

	case SPH_ATTR_FLOAT_VECTOR_PTR:
		SetKafkaList<float> ( tValue, dBlob );
		return true;

	default:
		sError.SetSprintf ( "materialized views do not support the type of column '%s'", tColumn.m_sName.cstr() );
		return false;
	}
}

// a write to a table of a replication cluster has to name the cluster, as INSERT INTO cluster:table does
static CSphString ClusterOfTable ( const CSphString & sTable )
{
	auto pServed = GetServed ( sTable );
	if ( pServed )
		return pServed->m_sCluster;

	auto pDist = GetDistr ( sTable );
	const ShardIndex_c * pShard = AsShard ( pDist.Ptr() );
	return pShard ? pShard->m_sCluster : CSphString();
}

static SqlStmt_t EmptyReplace ( const CSphString & sTable )
{
	SqlStmt_t tStmt;
	tStmt.m_sCluster = ClusterOfTable ( sTable );
	tStmt.m_eStmt = STMT_REPLACE;
	tStmt.m_sIndex = sTable;
	return tStmt;
}

// the result of a view as rows of its destination table
static bool ReadViewRows ( const KafkaView_t & tView, SqlStmt_t & tReplace, CSphString & sError )
{
	const CSphQuery & tQuery = tView.m_tQuery;
	bool bDocid = tQuery.m_dItems.any_of ( [] ( const CSphQueryItem & tItem ) { return tItem.m_sAlias=="*" || tItem.m_sAlias==sphGetDocidName(); } );

	// a missing or a distributed table has no columns here, and its values are written as they are
	CSphVector<KafkaColumn_t> dDestination;
	CSphString sNoColumns;
	GetKafkaColumns ( tView.m_sDestination, dDestination, sNoColumns );

	auto fnRead = [&] ( const AggrResult_t & tRes, const VecTraits_T<CSphMatch> & dMatches )
	{
		const ISphSchema & tSchema = tRes.m_tSchema;
		CSphBitvec tAttrs;
		sphGetAttrsToSend ( tSchema, false, bDocid, tAttrs );

		CSphVector<std::pair<int, ESphAttr>> dColumns;
		for ( int i=0; i<tSchema.GetAttrsCount(); ++i )
		{
			const CSphString & sName = tSchema.GetAttr(i).m_sName;
			if ( !tAttrs.BitGet(i) || ( !bDocid && sName==sphGetDocidName() ) )
				continue;

			ESphAttr eType = SPH_ATTR_NONE;
			for ( const KafkaColumn_t & tColumn : dDestination )
				if ( tColumn.m_sName==sName )
					eType = tColumn.m_eType;
			dColumns.Add ( { i, eType } );
			tReplace.AddSchemaItem ( sName.cstr() );
		}

		for ( const CSphMatch & tMatch : dMatches )
		{
			for ( const auto & tColumn : dColumns )
			{
				SqlInsert_t & tValue = tReplace.m_dInsertValues.Add();
				if ( !MakeKafkaValue ( tMatch, tSchema.GetAttr ( tColumn.first ), tValue, sError ) )
					return false;
				if ( tColumn.second!=SPH_ATTR_NONE )
					ConvertKafkaValue ( tValue, tColumn.second );
			}
			Verify ( tReplace.CheckInsertIntegrity() );
		}
		return true;
	};
	return SelectRows ( tQuery, fnRead, sError );
}

// inserts rows one at a time, so only the refused ones are left out
static bool InsertEachRow ( const SqlStmt_t & tStmt, const std::function<void ( int, const CSphString & )> & fnRefused, CSphString & sError, const std::atomic<bool> * pStop )
{
	int iColumns = tStmt.m_dInsertValues.GetLength() / tStmt.m_iRowsAffected;
	for ( int iRow = 0; iRow<tStmt.m_iRowsAffected; ++iRow )
	{
		SqlStmt_t tRow = EmptyReplace ( tStmt.m_sIndex );
		tRow.m_dInsertSchema = tStmt.m_dInsertSchema;
		tRow.m_iSchemaSz = tStmt.m_iSchemaSz;
		for ( int i = 0; i<iColumns; ++i )
			tRow.m_dInsertValues.Add ( tStmt.m_dInsertValues[iRow*iColumns+i] );
		Verify ( tRow.CheckInsertIntegrity() );

		KafkaStore_e eStored = InsertRows ( tRow, sError, pStop );
		if ( eStored==KafkaStore_e::FAILED )
			return false;
		if ( eStored==KafkaStore_e::VALUE_REFUSED )
			fnRefused ( iRow, sError );
	}
	return true;
}

bool ReplaceDocs ( const CSphString & sTable, const JsonObj_c & tDocs, CSphString & sError )
{
	SqlStmt_t tStmt;
	tStmt.m_sIndex = sTable;
	for ( const auto & tDoc : tDocs )
	{
		if ( !ParseJsonInsertSource ( tDoc, tStmt, true, sError ) )
			return false;

		tStmt.m_dInsertSchema.Resize ( tStmt.m_iSchemaSz ); // every document has the same keys
	}
	return InsertRows ( tStmt, sError )==KafkaStore_e::STORED;
}

bool TruncateTable ( const CSphString & sTable, CSphString & sError )
{
	KafkaSession_c tSession;
	RtAccum_t * pAccum = session::GetClientSession()->m_tAcc.GetAcc();
	pAccum->m_dCmd.Add ( MakeReplicationCommand ( ReplCmd_e::TRUNCATE, sTable ) );
	if ( HandleCmdReplicate ( *pAccum ) )
		return true;

	sError = TlsMsg::szError();
	return false;
}

//////////////////////////////////////////////////////////////////////////

static void SetBufferValue ( SqlInsert_t & tValue, const JsonObj_c & tMessage, const KafkaColumn_t & tColumn )
{
	if ( tMessage && tMessage.IsObj() )
		for ( const auto & tItem : tMessage )
		{
			CSphString sName = tItem.Name();
			sName.ToLower();
			if ( sName==tColumn.m_sKey && !tItem.IsNull() )
			{
				SetKafkaText ( tValue, KafkaJsonText ( tItem ), tColumn.m_eType );
				return;
			}
		}

	// a missing value gets the default of the type
	SetKafkaText ( tValue, "", tColumn.m_eType );
}

// an invalid message gives a row of default values
static void AddBufferRow ( SqlStmt_t & tStmt, const CSphString & sMessage, const CSphVector<KafkaColumn_t> & dColumns )
{
	JsonObj_c tMessage ( sMessage.cstr() );
	for ( const KafkaColumn_t & tColumn : dColumns )
		SetBufferValue ( tStmt.m_dInsertValues.Add(), tMessage, tColumn );
	Verify ( tStmt.CheckInsertIntegrity() );
}

//////////////////////////////////////////////////////////////////////////

static constexpr int KAFKA_POLL_MS = 1000;
static constexpr int KAFKA_PARTIAL_BATCH_MS = 10000;	// how long an incomplete batch waits for more messages
static constexpr int KAFKA_MIN_RETRY_MS = 1000;
static constexpr int KAFKA_MAX_RETRY_MS = 60000;
static constexpr int KAFKA_STOP_CHECK_MS = 100;
static constexpr int KAFKA_CLOSE_MS = 3000;

bool KafkaConsumer_c::Start ( CSphString & sError )
{
	if ( !LoadKafkaLibrary ( sError ) )
		return false;

	char sKafkaError[512];
	rd_kafka_conf_s * pConf = sph_rd_kafka_conf_new();
	const std::pair<const char *, const char *> dOptions[] = {
		{ "group.id", m_tSettings.m_sGroup.cstr() },
		{ "metadata.broker.list", m_tSettings.m_sBrokers.cstr() },
		{ "enable.auto.commit", "false" },
		{ "auto.offset.reset", "earliest" }
	};
	sph_rd_kafka_conf_set_opaque ( pConf, this );
	sph_rd_kafka_conf_set_rebalance_cb ( pConf, OnRebalance );
	for ( const auto & tOption : dOptions )
		if ( sph_rd_kafka_conf_set ( pConf, tOption.first, tOption.second, sKafkaError, sizeof(sKafkaError) ) )
		{
			sph_rd_kafka_conf_destroy ( pConf );
			sError = sKafkaError;
			return false;
		}

	m_pKafka = sph_rd_kafka_new ( KAFKA_CONSUMER, pConf, sKafkaError, sizeof(sKafkaError) );
	if ( !m_pKafka )
	{
		sph_rd_kafka_conf_destroy ( pConf );
		sError = sKafkaError;
		return false;
	}
	sph_rd_kafka_poll_set_consumer ( m_pKafka );

	int iError = Listen();
	if ( iError )
		sError = sph_rd_kafka_err2str ( iError );
	else if ( !Threads::Create ( &m_tThread, [this] { Consume(); }, false, "kafka" ) )
		sError = "failed to create a consumer thread";
	else
		return true;

	sph_rd_kafka_destroy ( m_pKafka );
	m_pKafka = nullptr;
	return false;
}

KafkaConsumer_c::~KafkaConsumer_c()
{
	if ( !m_pKafka )
		return;

	RequestStop();
	WakeLockWaits(); // the thread may be writing to a frozen table
	// the thread may be storing a batch in a coroutine, so don't block the worker while waiting for it
	m_tFinished.Wait ( [] ( bool bFinished ) { return bFinished; } );
	Threads::Join ( &m_tThread );
}

bool KafkaConsumer_c::IsStopping() const
{
	return m_bStop || sphInterrupted();
}

int KafkaConsumer_c::Listen()
{
	bool bAssign = !m_tSettings.m_dPartitions.IsEmpty();
	rd_kafka_topic_partition_list_s * pTopics = sph_rd_kafka_topic_partition_list_new ( m_tSettings.m_dTopics.GetLength() );
	for ( const CSphString & sTopic : m_tSettings.m_dTopics )
	{
		for ( int iPartition : m_tSettings.m_dPartitions )
			sph_rd_kafka_topic_partition_list_add ( pTopics, sTopic.cstr(), iPartition );
		if ( !bAssign )
			sph_rd_kafka_topic_partition_list_add ( pTopics, sTopic.cstr(), KAFKA_ANY_PARTITION );
	}
	int iError = bAssign ? sph_rd_kafka_assign ( m_pKafka, pTopics ) : sph_rd_kafka_subscribe ( m_pKafka, pTopics );
	sph_rd_kafka_topic_partition_list_destroy ( pTopics );
	return iError;
}

// a partition which goes to another consumer of the group takes the uncommitted messages with it
void KafkaConsumer_c::OnRebalance ( rd_kafka_s * pKafka, int iEvent, rd_kafka_topic_partition_list_s * pPartitions, void * pConsumer )
{
	if ( iEvent==KAFKA_ASSIGN_PARTITIONS )
	{
		sph_rd_kafka_assign ( pKafka, pPartitions );
		return;
	}

	sph_rd_kafka_assign ( pKafka, nullptr );
	// dropped here: the same poll may go on to return messages of the new assignment
	auto * pThis = static_cast<KafkaConsumer_c *> ( pConsumer );
	pThis->m_dBatch.Reset();
	++pThis->m_iRevokes;
}

void KafkaConsumer_c::Poll ( int iTimeoutMs )
{
	KafkaMessage_t * pMessage = sph_rd_kafka_consumer_poll ( m_pKafka, iTimeoutMs );
	if ( !pMessage )
		return;

	if ( !pMessage->m_iError )
	{
		KafkaRecord_t & tRecord = m_dBatch.Add();
		tRecord.m_sTopic = sph_rd_kafka_topic_name ( pMessage->m_pTopic );
		tRecord.m_iPartition = pMessage->m_iPartition;
		tRecord.m_iOffset = pMessage->m_iOffset;
		tRecord.m_sPayload.SetBinary ( (const char *)pMessage->m_pPayload, (int)pMessage->m_uLength );
	} else if ( pMessage->m_iError!=KAFKA_ERR_PARTITION_EOF )
	{
		sphWarning ( "kafka source '%s': %s", GetSource().cstr(), sph_rd_kafka_err2str ( pMessage->m_iError ) );
		// librdkafka does not ask again for the committed offsets of assigned partitions after a failure
		m_bAssignAgain = !m_tSettings.m_dPartitions.IsEmpty();
	}
	sph_rd_kafka_message_destroy ( pMessage );
}

void KafkaConsumer_c::Consume()
{
	int64_t tmLastMessage = 0;
	int64_t tmAssigned = sphMicroTimer();
	while ( !IsStopping() )
	{
		// a poll made while a batch was retried may have left messages
		if ( m_dBatch.GetLength()<m_tSettings.m_iBatch )
		{
			int iMessages = m_dBatch.GetLength();
			Poll ( KAFKA_POLL_MS );
			if ( m_dBatch.GetLength()>iMessages )
				tmLastMessage = sphMicroTimer();
		}

		if ( m_bAssignAgain && sphMicroTimer()-tmAssigned>KAFKA_MIN_RETRY_MS*1000 )
		{
			// reading restarts from the committed offsets, so the messages of the batch come again
			m_dBatch.Reset();
			int iError = Listen();
			if ( iError )
				sphWarning ( "kafka source '%s': %s", GetSource().cstr(), sph_rd_kafka_err2str ( iError ) );
			m_bAssignAgain = iError!=0;
			tmAssigned = sphMicroTimer();
		}

		// a stop drops an incomplete batch; its offsets are not committed, so it is read again
		if ( m_dBatch.GetLength()>=m_tSettings.m_iBatch || ( !m_dBatch.IsEmpty() && sphMicroTimer()-tmLastMessage>KAFKA_PARTIAL_BATCH_MS*1000 ) )
		{
			// the views read at most one batch from the buffer table
			int iTaken = Min ( m_dBatch.GetLength(), m_tSettings.m_iBatch );
			CSphVector<KafkaRecord_t> dBatch;
			dBatch.Reserve ( iTaken );
			for ( int i = 0; i<iTaken; ++i )
				dBatch.Add ( std::move ( m_dBatch[i] ) );
			m_dBatch.Remove ( 0, iTaken );
			Deliver ( dBatch );
		}
	}

	Close();
	Threads::CallCoroutine ( [this] { m_tFinished.SetValueAndNotifyOne ( true ); } );
}

// leaves the consumer group, but does not wait for a broker which does not answer
void KafkaConsumer_c::Close()
{
	rd_kafka_queue_s * pQueue = sph_rd_kafka_queue_new ( m_pKafka );
	rd_kafka_error_s * pError = sph_rd_kafka_consumer_close_queue ( m_pKafka, pQueue );
	if ( pError )
		sph_rd_kafka_error_destroy ( pError );
	else
		for ( int64_t tmDeadline = sphMicroTimer() + KAFKA_CLOSE_MS*1000; !sph_rd_kafka_consumer_closed ( m_pKafka ) && sphMicroTimer()<tmDeadline; )
		{
			rd_kafka_event_s * pEvent = sph_rd_kafka_queue_poll ( pQueue, KAFKA_STOP_CHECK_MS );
			if ( !pEvent )
				continue;

			// the close waits until the partitions are given back
			sph_rd_kafka_assign ( m_pKafka, nullptr );
			sph_rd_kafka_event_destroy ( pEvent );
		}
	sph_rd_kafka_queue_destroy ( pQueue );
	sph_rd_kafka_destroy_flags ( m_pKafka, KAFKA_NO_CONSUMER_CLOSE );
}

// keeps the group membership while waiting, without taking new messages
void KafkaConsumer_c::WaitForRetry ( int iWaitMs )
{
	rd_kafka_topic_partition_list_s * pPartitions = nullptr;
	if ( !sph_rd_kafka_assignment ( m_pKafka, &pPartitions ) )
		sph_rd_kafka_pause_partitions ( m_pKafka, pPartitions );

	// ends at once when the partitions are taken away: messages of new ones may follow, which stay for the next batch
	int iRevokes = m_iRevokes;
	for ( int64_t tmDeadline = sphMicroTimer() + iWaitMs*1000; sphMicroTimer()<tmDeadline && !IsStopping() && m_iRevokes==iRevokes; )
		Poll ( KAFKA_STOP_CHECK_MS );

	if ( !pPartitions )
		return;

	sph_rd_kafka_resume_partitions ( m_pKafka, pPartitions );
	sph_rd_kafka_topic_partition_list_destroy ( pPartitions );
}

// commits the offsets which follow the messages of the batch, and nothing else
void KafkaConsumer_c::Commit ( const CSphVector<KafkaRecord_t> & dBatch )
{
	CSphVector<const KafkaRecord_t *> dLast;
	for ( const KafkaRecord_t & tRecord : dBatch )
	{
		int iLast = 0;
		while ( iLast<dLast.GetLength() && ( dLast[iLast]->m_iPartition!=tRecord.m_iPartition || dLast[iLast]->m_sTopic!=tRecord.m_sTopic ) )
			++iLast;
		if ( iLast==dLast.GetLength() )
			dLast.Add ( &tRecord );
		else
			dLast[iLast] = &tRecord;
	}

	rd_kafka_topic_partition_list_s * pOffsets = sph_rd_kafka_topic_partition_list_new ( dLast.GetLength() );
	for ( const KafkaRecord_t * pRecord : dLast )
	{
		sph_rd_kafka_topic_partition_list_add ( pOffsets, pRecord->m_sTopic.cstr(), pRecord->m_iPartition );
		sph_rd_kafka_topic_partition_list_set_offset ( pOffsets, pRecord->m_sTopic.cstr(), pRecord->m_iPartition, pRecord->m_iOffset+1 );
	}
	// asynchronous, as a synchronous commit may wait for a lost broker without a limit
	int iError = sph_rd_kafka_commit ( m_pKafka, pOffsets, 1 );
	sph_rd_kafka_topic_partition_list_destroy ( pOffsets );
	if ( iError )
		sphWarning ( "kafka source '%s': commit failed: %s", GetSource().cstr(), sph_rd_kafka_err2str ( iError ) );
}

// the offset is committed only after all destination tables have the rows
void KafkaConsumer_c::Deliver ( CSphVector<KafkaRecord_t> & dBatch )
{
	CSphVector<bool> dDone ( m_tSettings.m_dViews.GetLength() );
	dDone.ZeroVec();
	int iRetryMs = KAFKA_MIN_RETRY_MS;
	int iRevokes = m_iRevokes;
	while ( !IsStopping() && m_iRevokes==iRevokes )
	{
		CSphString sError;
		bool bStored = false;
		Threads::CallCoroutine ( [&] { bStored = StoreBatch ( dBatch, dDone, sError ); } );
		if ( bStored )
		{
			Commit ( dBatch );
			Threads::CallCoroutine ( [&] { bStored = TruncateTable ( m_tSettings.m_sBuffer, sError ); } );
			if ( !bStored )
				sphWarning ( "kafka source '%s': %s", GetSource().cstr(), sError.cstr() );
			return;
		}

		if ( IsStopping() )
			return;

		sphWarning ( "kafka source '%s': %s; the batch will be retried in %d ms", GetSource().cstr(), sError.cstr(), iRetryMs );
		WaitForRetry ( iRetryMs );
		iRetryMs = Min ( iRetryMs*2, KAFKA_MAX_RETRY_MS );
	}
}

void KafkaConsumer_c::WarnSkipped ( const KafkaRecord_t & tRecord, const CSphString & sError ) const
{
	sphWarning ( "kafka source '%s': topic '%s', partition %d, offset " INT64_FMT ": %s; the message is skipped",
		GetSource().cstr(), tRecord.m_sTopic.cstr(), tRecord.m_iPartition, tRecord.m_iOffset, sError.cstr() );
}

// fills the buffer table; messages which it refuses are marked and left out from now on
bool KafkaConsumer_c::LoadBuffer ( VecTraits_T<KafkaRecord_t> dRecords, CSphString & sError ) const
{
	SqlStmt_t tStmt = EmptyReplace ( m_tSettings.m_sBuffer );
	for ( const KafkaColumn_t & tColumn : m_tSettings.m_dColumns )
		tStmt.AddSchemaItem ( tColumn.m_sName.cstr() );

	CSphVector<KafkaRecord_t *> dRows;
	for ( KafkaRecord_t & tRecord : dRecords )
		if ( !tRecord.m_bSkip )
		{
			AddBufferRow ( tStmt, tRecord.m_sPayload, m_tSettings.m_dColumns );
			dRows.Add ( &tRecord );
		}

	// rows of an earlier attempt may be left in the buffer
	if ( !TruncateTable ( m_tSettings.m_sBuffer, sError ) )
		return false;

	KafkaStore_e eStored = InsertRows ( tStmt, sError, &m_bStop );
	if ( eStored!=KafkaStore_e::VALUE_REFUSED )
		return eStored==KafkaStore_e::STORED;

	return InsertEachRow ( tStmt, [this, &dRows] ( int iRow, const CSphString & sRefused )
	{
		dRows[iRow]->m_bSkip = true;
		WarnSkipped ( *dRows[iRow], sRefused );
	}, sError, &m_bStop );
}

static bool IsGrouping ( const CSphQuery & tQuery )
{
	return !tQuery.m_sGroupBy.IsEmpty() || HasImplicitGrouping ( tQuery );
}

// the destination refused the batch, so find the messages whose rows it does not take
bool KafkaConsumer_c::StoreEachMessage ( const KafkaView_t & tView, CSphVector<KafkaRecord_t> & dBatch, CSphString & sError ) const
{
	// rows of a grouping view do not belong to single messages
	if ( IsGrouping ( tView.m_tQuery ) )
	{
		SqlStmt_t tRows = EmptyReplace ( tView.m_sDestination );
		return ReadViewRows ( tView, tRows, sError ) && InsertEachRow ( tRows, [this, &dBatch] ( int iRow, const CSphString & sRefused )
		{
			sphWarning ( "kafka source '%s': row %d of the batch which starts at topic '%s', partition %d, offset " INT64_FMT ": %s; the row is skipped",
				GetSource().cstr(), iRow+1, dBatch[0].m_sTopic.cstr(), dBatch[0].m_iPartition, dBatch[0].m_iOffset, sRefused.cstr() );
		}, sError, &m_bStop );
	}

	for ( KafkaRecord_t & tRecord : dBatch )
	{
		if ( IsStopping() )
			return false;
		if ( tRecord.m_bSkip )
			continue;

		SqlStmt_t tRows = EmptyReplace ( tView.m_sDestination );
		if ( !LoadBuffer ( VecTraits_T<KafkaRecord_t> ( &tRecord, 1 ), sError ) || !ReadViewRows ( tView, tRows, sError ) )
			return false;

		KafkaStore_e eStored = InsertRows ( tRows, sError, &m_bStop );
		if ( eStored==KafkaStore_e::FAILED )
			return false;
		if ( eStored==KafkaStore_e::VALUE_REFUSED )
			WarnSkipped ( tRecord, sError );
	}
	return true;
}

// dDone keeps the views which have the batch, so a retry does not write them again
bool KafkaConsumer_c::StoreBatch ( CSphVector<KafkaRecord_t> & dBatch, CSphVector<bool> & dDone, CSphString & sError ) const
{
	bool bBuffered = false;
	ARRAY_FOREACH ( i, m_tSettings.m_dViews )
	{
		if ( dDone[i] )
			continue;
		if ( IsStopping() || ( !bBuffered && !LoadBuffer ( dBatch, sError ) ) )
			return false;
		bBuffered = true;

		const KafkaView_t & tView = m_tSettings.m_dViews[i];
		SqlStmt_t tRows = EmptyReplace ( tView.m_sDestination );
		if ( !ReadViewRows ( tView, tRows, sError ) )
			return false;

		KafkaStore_e eStored = InsertRows ( tRows, sError, &m_bStop );
		if ( eStored==KafkaStore_e::FAILED )
			return false;
		if ( eStored==KafkaStore_e::VALUE_REFUSED )
		{
			bBuffered = false;
			if ( !StoreEachMessage ( tView, dBatch, sError ) )
				return false;
		}
		dDone[i] = true;
	}
	return true;
}
