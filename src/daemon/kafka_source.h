//
// Copyright (c) 2026, Manticore Software LTD (https://manticoresearch.com)
// All rights reserved
//
// This program is free software; you can redistribute it and/or modify
// it under the terms of the GNU General Public License. You should have
// received a copy of the GPL license along with this program; if you
// did not, you can find it at http://www.gnu.org
//

#pragma once

#include "coroutine.h"
#include "searchdsql.h"
#include "sphinxjson.h"
#include "threadutils.h"

#include <atomic>
#include <functional>

class RowBuffer_i;

// the system tables of sources and views; grants name them
inline constexpr const char * KAFKA_SOURCE_PREFIX = "system.source_";
inline constexpr const char * KAFKA_VIEW_PREFIX = "system.materialized_view_";
inline constexpr const char * KAFKA_BUFFER_PREFIX = "system.buffer_";

void HandleMysqlKafka ( RowBuffer_i & tOut, const SqlStmt_t & tStmt, Str_t sQuery );
void StartKafkaSources();
void StopKafkaSources();

struct KafkaColumn_t
{
	CSphString	m_sName;
	CSphString	m_sKey;		// key of the message which holds the value
	ESphAttr	m_eType = SPH_ATTR_NONE;
};

struct KafkaView_t
{
	CSphString	m_sDestination;
	CSphQuery	m_tQuery;	// reads the buffer table
};

struct KafkaConsumerSettings_t
{
	CSphString					m_sSource;
	CSphString					m_sBrokers;
	StrVec_t					m_dTopics;
	CSphString					m_sGroup;
	CSphVector<int>				m_dPartitions;
	int							m_iBatch = 0;
	CSphString					m_sBuffer;
	CSphVector<KafkaColumn_t>	m_dColumns;
	CSphVector<KafkaView_t>		m_dViews;
};

// a consumed message
struct KafkaRecord_t
{
	CSphString	m_sTopic;
	int			m_iPartition = 0;
	int64_t		m_iOffset = 0;
	CSphString	m_sPayload;
	bool		m_bSkip = false;	// the buffer table refused it
};

enum class KafkaStore_e
{
	STORED,
	VALUE_REFUSED,	// a value of a row is wrong
	FAILED			// the table can't take rows now
};

struct rd_kafka_s;
struct rd_kafka_topic_partition_list_s;

// consumes messages into one buffer table of a source, on a dedicated thread
class KafkaConsumer_c : public ISphNoncopyable
{
public:
	explicit KafkaConsumer_c ( KafkaConsumerSettings_t tSettings ) : m_tSettings ( std::move ( tSettings ) ) {}
	~KafkaConsumer_c();	// stops between batches and leaves the consumer group; must run in a coroutine

	void				RequestStop() { m_bStop = true; }

	bool				Start ( CSphString & sError );
	const CSphString &	GetSource() const { return m_tSettings.m_sSource; }

private:
	KafkaConsumerSettings_t	m_tSettings;
	rd_kafka_s *			m_pKafka = nullptr;
	SphThread_t				m_tThread;
	std::atomic<bool>		m_bStop { false };
	bool					m_bAssignAgain = false;
	int						m_iRevokes = 0;	// how often partitions were taken away
	CSphVector<KafkaRecord_t>	m_dBatch;	// messages polled and not yet delivered
	// not a timed wait, as timers do not run during the shutdown
	Threads::Coro::Waitable_T<bool>	m_tFinished { false };

	int		Listen();	// subscribes to the topics or assigns the partitions; returns a librdkafka error code
	static void OnRebalance ( rd_kafka_s * pKafka, int iEvent, rd_kafka_topic_partition_list_s * pPartitions, void * pConsumer );
	void	Poll ( int iTimeoutMs );	// adds a message to m_dBatch
	void	Consume();
	void	Close();
	void	WaitForRetry ( int iWaitMs );
	void	Deliver ( CSphVector<KafkaRecord_t> & dBatch );
	void	Commit ( const CSphVector<KafkaRecord_t> & dBatch );
	bool	StoreBatch ( CSphVector<KafkaRecord_t> & dBatch, CSphVector<bool> & dDone, CSphString & sError ) const;
	bool	StoreEachMessage ( const KafkaView_t & tView, CSphVector<KafkaRecord_t> & dBatch, CSphString & sError ) const;
	bool	LoadBuffer ( VecTraits_T<KafkaRecord_t> dRecords, CSphString & sError ) const;
	void	WarnSkipped ( const KafkaRecord_t & tRecord, const CSphString & sError ) const;
	bool	IsStopping() const;
};

bool LoadKafkaLibrary ( CSphString & sError );

// a local table under FREEZE or BACKUP
bool IsFrozen ( const CSphString & sTable );

// columns of a local table, each with its own name as the message key
bool GetKafkaColumns ( const CSphString & sTable, CSphVector<KafkaColumn_t> & dColumns, CSphString & sError );

void SetKafkaText ( SqlInsert_t & tValue, const CSphString & sText, ESphAttr eType );
CSphString KafkaJsonText ( const JsonObj_c & tValue );
// converts a value of a view result to the type of the destination column
void ConvertKafkaValue ( SqlInsert_t & tValue, ESphAttr eType );

// calls fnRead with the found rows, if there are any
bool SelectRows ( const CSphQuery & tQuery, const std::function<bool ( const AggrResult_t &, const VecTraits_T<CSphMatch> & )> & fnRead, CSphString & sError );
// writes rows given as a JSON array of documents
bool ReplaceDocs ( const CSphString & sTable, const JsonObj_c & tDocs, CSphString & sError );
bool TruncateTable ( const CSphString & sTable, CSphString & sError );
