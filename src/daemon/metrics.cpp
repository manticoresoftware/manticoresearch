//
// Copyright (c) 2026, Manticore Software LTD (https://manticoresearch.com)
// All rights reserved
//
// This program is free software; you can redistribute it and/or modify
// it under the terms of the GNU General Public License. You should have
// received a copy of the GPL license along with this program; if you
// did not, you can find it at http://www.gnu.org
//

#include "metrics.h"

#include "auth/auth.h"
#include "auth/auth_perms.h"
#include "binlog.h"
#include "crash_log.h"
#include "daemon/logger.h"
#include "digest_sha256.h"
#include "fileutils.h"
#include "searchdconfig.h"
#include "searchdha.h"
#include "sphinxjson.h"
#include "sphinxutils.h"
#include "task_info.h"

namespace
{

struct MetricDef_t
{
	const char *	m_szSource;	///< name of the value in the daemon
	const char *	m_szName;	///< name of the family, without the 'manticore_' prefix
	const char *	m_szType;
	const char *	m_szHelp;
	const char *	m_szDeprecatedBy = nullptr;
	bool			m_bAlwaysListed = true;
};

// families of the first part are listed even without a value, ones of the second only with it
const MetricDef_t g_dMetricDefs[] =
{
	{ "uptime", "uptime_seconds", "counter", "Time in seconds since start", "uptime_seconds_gauge" },
	{ "connections", "connections_count", "gauge", "Connections count since start", "connections_total" },
	{ "maxed_out", "maxed_out_error_count", "counter", "Count of maxed_out errors since start" },
	{ "version", "version", "gauge", "Manticore Search version" },
	{ "mysql_version", "mysql_version", "gauge", "Manticore Search version" },
	{ "command_search", "command_search_count", "counter", "Count of search queries since start" },
	{ "command_excerpt", "command_excerpt_count", "counter", "Count of snippet queries since start" },
	{ "command_update", "command_update_count", "counter", "Count of update queries since start" },
	{ "command_keywords", "command_keywords_count", "counter", "Count of CALL KEYWORDS since start" },
	{ "command_persist", "command_persist_count", "counter", "Count of commands initiating a persistent connection since start" },
	{ "command_status", "command_status_count", "counter", "Count of SHOW STATUS runs since start" },
	{ "command_flushattrs", "command_flushattrs_count", "counter", "Count of manual attributes flushes since start" },
	{ "command_sphinxql", "command_sphinxql_count", "counter", "Count of sphinxql API calls since start" },
	{ "command_ping", "command_ping_count", "counter", "Count of pings since start" },
	{ "command_delete", "command_delete_count", "counter", "Count of deletes since start" },
	{ "command_insert", "command_insert_count", "counter", "Count of inserts since start" },
	{ "command_replace", "command_replace_count", "counter", "Count of replaces since start" },
	{ "command_commit", "command_commit_count", "counter", "Count of transaction commits since start" },
	{ "command_suggest", "command_suggest_count", "counter", "Count of CALL SUGGEST | CALL_QSUGGEST runs" },
	{ "command_callpq", "command_callpq_count", "counter", "Count of CALL PQ runs" },
	{ "command_set", "command_set_count", "counter", "Count of SET runs" },
	{ "command_json", "command_json_count", "counter", "Count of JSON runs" },
	{ "command_cluster", "command_cluster_count", "counter", "Count of cluster commands run" },
	{ "command_getfield", "command_getfield_count", "counter", "Count of cluster docstore requests" },
	{ "insert_replace_stats_ms_avg_1m", "insert_replace_stats_ms_avg_1m_millisecond", "gauge", "Average time spent on insert or replace operations in the past 1min" },
	{ "insert_replace_stats_ms_avg_5m", "insert_replace_stats_ms_avg_5m_millisecond", "gauge", "Average time spent on insert or replace operations in the past 5min" },
	{ "insert_replace_stats_ms_avg_15m", "insert_replace_stats_ms_avg_15m_millisecond", "gauge", "Average time spent on insert or replace operations in the past 15min" },
	{ "insert_replace_stats_ms_min_1m", "insert_replace_stats_ms_min_1m_millisecond", "gauge", "Minimum time spent on insert or replace operations in the past 1min" },
	{ "insert_replace_stats_ms_min_5m", "insert_replace_stats_ms_min_5m_millisecond", "gauge", "Minimum time spent on insert or replace operations in the past 5min" },
	{ "insert_replace_stats_ms_min_15m", "insert_replace_stats_ms_min_15m_millisecond", "gauge", "Minimum time spent on insert or replace operations in the past 15min" },
	{ "insert_replace_stats_ms_max_1m", "insert_replace_stats_ms_max_1m_millisecond", "gauge", "Maximum time spent on insert or replace operations in the past 1min" },
	{ "insert_replace_stats_ms_max_5m", "insert_replace_stats_ms_max_5m_millisecond", "gauge", "Maximum time spent on insert or replace operations in the past 5min" },
	{ "insert_replace_stats_ms_max_15m", "insert_replace_stats_ms_max_15m_millisecond", "gauge", "Maximum time spent on insert or replace operations in the past 15min" },
	{ "insert_replace_stats_ms_pct95_1m", "insert_replace_stats_ms_pct95_1m_millisecond", "gauge", "95th percentile of time spent on insert or replace operations in the past 1min" },
	{ "insert_replace_stats_ms_pct95_5m", "insert_replace_stats_ms_pct95_5m_millisecond", "gauge", "95th percentile of time spent on insert or replace operations in the past 5min" },
	{ "insert_replace_stats_ms_pct95_15m", "insert_replace_stats_ms_pct95_15m_millisecond", "gauge", "95th percentile of time spent on insert or replace operations in the past 15min" },
	{ "insert_replace_stats_ms_pct99_1m", "insert_replace_stats_ms_pct99_1m_millisecond", "gauge", "99th percentile of time spent on insert or replace operations in the past 1min" },
	{ "insert_replace_stats_ms_pct99_5m", "insert_replace_stats_ms_pct99_5m_millisecond", "gauge", "99th percentile of time spent on insert or replace operations in the past 5min" },
	{ "insert_replace_stats_ms_pct99_15m", "insert_replace_stats_ms_pct99_15m_millisecond", "gauge", "99th percentile of time spent on insert or replace operations in the past 15min" },
	{ "search_stats_ms_avg_1m", "search_stats_ms_avg_1m_millisecond", "gauge", "Average time spent on search operations in the past 1min" },
	{ "search_stats_ms_avg_5m", "search_stats_ms_avg_5m_millisecond", "gauge", "Average time spent on search operations in the past 5min" },
	{ "search_stats_ms_avg_15m", "search_stats_ms_avg_15m_millisecond", "gauge", "Average time spent on search operations in the past 15min" },
	{ "search_stats_ms_min_1m", "search_stats_ms_min_1m_millisecond", "gauge", "Minimum time spent on search operations in the past 1min" },
	{ "search_stats_ms_min_5m", "search_stats_ms_min_5m_millisecond", "gauge", "Minimum time spent on search operations in the past 5min" },
	{ "search_stats_ms_min_15m", "search_stats_ms_min_15m_millisecond", "gauge", "Minimum time spent on search operations in the past 15min" },
	{ "search_stats_ms_max_1m", "search_stats_ms_max_1m_millisecond", "gauge", "Maximum time spent on search operations in the past 1min" },
	{ "search_stats_ms_max_5m", "search_stats_ms_max_5m_millisecond", "gauge", "Maximum time spent on search operations in the past 5min" },
	{ "search_stats_ms_max_15m", "search_stats_ms_max_15m_millisecond", "gauge", "Maximum time spent on search operations in the past 15min" },
	{ "search_stats_ms_pct95_1m", "search_stats_ms_pct95_1m_millisecond", "gauge", "95th percentile of time spent on search operations in the past 1min" },
	{ "search_stats_ms_pct95_5m", "search_stats_ms_pct95_5m_millisecond", "gauge", "95th percentile of time spent on search operations in the past 5min" },
	{ "search_stats_ms_pct95_15m", "search_stats_ms_pct95_15m_millisecond", "gauge", "95th percentile of time spent on search operations in the past 15min" },
	{ "search_stats_ms_pct99_1m", "search_stats_ms_pct99_1m_millisecond", "gauge", "99th percentile of time spent on search operations in the past 1min" },
	{ "search_stats_ms_pct99_5m", "search_stats_ms_pct99_5m_millisecond", "gauge", "99th percentile of time spent on search operations in the past 5min" },
	{ "search_stats_ms_pct99_15m", "search_stats_ms_pct99_15m_millisecond", "gauge", "99th percentile of time spent on search operations in the past 15min" },
	{ "update_stats_ms_avg_1m", "update_stats_ms_avg_1m_millisecond", "gauge", "Average time spent on update operations in the past 1min" },
	{ "update_stats_ms_avg_5m", "update_stats_ms_avg_5m_millisecond", "gauge", "Average time spent on update operations in the past 5min" },
	{ "update_stats_ms_avg_15m", "update_stats_ms_avg_15m_millisecond", "gauge", "Average time spent on update operations in the past 15min" },
	{ "update_stats_ms_min_1m", "update_stats_ms_min_1m_millisecond", "gauge", "Minimum time spent on update operations in the past 1min" },
	{ "update_stats_ms_min_5m", "update_stats_ms_min_5m_millisecond", "gauge", "Minimum time spent on update operations in the past 5min" },
	{ "update_stats_ms_min_15m", "update_stats_ms_min_15m_millisecond", "gauge", "Minimum time spent on update operations in the past 15min" },
	{ "update_stats_ms_max_1m", "update_stats_ms_max_1m_millisecond", "gauge", "Maximum time spent on update operations in the past 1min" },
	{ "update_stats_ms_max_5m", "update_stats_ms_max_5m_millisecond", "gauge", "Maximum time spent on update operations in the past 5min" },
	{ "update_stats_ms_max_15m", "update_stats_ms_max_15m_millisecond", "gauge", "Maximum time spent on update operations in the past 15min" },
	{ "update_stats_ms_pct95_1m", "update_stats_ms_pct95_1m_millisecond", "gauge", "95th percentile of time spent on update operations in the past 1min" },
	{ "update_stats_ms_pct95_5m", "update_stats_ms_pct95_5m_millisecond", "gauge", "95th percentile of time spent on update operations in the past 5min" },
	{ "update_stats_ms_pct95_15m", "update_stats_ms_pct95_15m_millisecond", "gauge", "95th percentile of time spent on update operations in the past 15min" },
	{ "update_stats_ms_pct99_1m", "update_stats_ms_pct99_1m_millisecond", "gauge", "99th percentile of time spent on update operations in the past 1min" },
	{ "update_stats_ms_pct99_5m", "update_stats_ms_pct99_5m_millisecond", "gauge", "99th percentile of time spent on update operations in the past 5min" },
	{ "update_stats_ms_pct99_15m", "update_stats_ms_pct99_15m_millisecond", "gauge", "99th percentile of time spent on update operations in the past 15min" },
	{ "agent_connect", "agent_connect_count", "counter", "Count of connections to agents since start" },
	{ "agent_retry", "agent_retry_count", "counter", "Count of agent connection retries since start" },
	{ "queries", "queries_count", "counter", "Count of queries since start" },
	{ "dist_queries", "dist_queries_count", "counter", "Count of queries to agent-based distributed table since start" },
	{ "workers_total", "workers_total_count", "gauge", "Number of worker threads" },
	{ "workers_clients", "current_connections_count", "gauge", "Current connections count" },
	{ "workers_clients_buddy", "workers_clients_buddy_count", "gauge", "Current connections count From buddy" },
	{ "query_wall", "query_wall_seconds", "counter", "Query wall time in seconds since start" },
	{ "dist_wall", "dist_wall_seconds", "counter", "Wall time in seconds spent on distributed queries since start" },
	{ "dist_local", "dist_local_seconds", "counter", "Wall time in seconds spent searching local tables in distributed queries since start" },
	{ "dist_wait", "dist_wait_seconds", "counter", "Time in seconds spent waiting for remote agents in distributed queries since start" },
	{ "avg_query_wall", "avg_query_wall_seconds", "gauge", "Average query time in seconds since start" },
	{ "avg_dist_wall", "avg_dist_wall_seconds", "gauge", "Average distributed query time in seconds since start" },
	{ "avg_dist_local", "avg_dist_local_seconds", "gauge", "Average time in seconds spent searching local tables in distributed queries since start" },
	{ "qcache_max_bytes", "qcache_max_bytes", "gauge", "The maximum RAM allocated for cached result sets (current value of the variable)" },
	{ "qcache_thresh_msec", "qcache_thresh_microseconds", "gauge", "The minimum wall time (milliseconds) threshold for a query result to be cached (current value of the variable)" },
	{ "qcache_ttl_sec", "qcache_ttl_sec", "gauge", "The expiration period (seconds) for a cached result set (current value of the variable)" },
	{ "qcache_cached_queries", "qcache_cached_queries_count", "gauge", "Number of queries currently in query cache" },
	{ "qcache_used_bytes", "qcache_used_bytes", "gauge", "How much (bytes) query cache takes" },
	{ "qcache_hits", "qcache_hits_count", "counter", "Query cache hits since start" },
	{ "thread_count", "thread_count", "gauge", "Count of active threads" },
	{ "slowest_thread", "slowest_thread_seconds", "gauge", "Longest current query time in seconds" },
	{ "indexed_documents", "indexed_documents_count", "gauge", "Number of indexed documents" },
	{ "indexed_bytes", "indexed_bytes", "gauge", "Indexed documents size in bytes" },
	{ "ram_bytes", "ram_bytes", "gauge", "Total size (in bytes) of RAM-resident tables part" },
	{ "disk_bytes", "disk_bytes", "gauge", "Total size (in bytes) of all tables files" },
	{ "disk_mapped", "disk_mapped_bytes", "gauge", "Amount of mmaped disk data in bytes" },
	{ "disk_mapped_cached", "disk_mapped_cached_bytes", "gauge", "Amount of mmaped disk data in bytes that is cached in RAM" },
	{ "disk_mapped_doclists", "disk_mapped_doclists_bytes", "gauge", "Amount of mmaped doclists data in bytes" },
	{ "disk_mapped_cached_doclists", "disk_mapped_cached_doclists_bytes", "gauge", "Amount of mmaped doclists data in bytes that is cached in RAM" },
	{ "disk_mapped_hitlists", "disk_mapped_hitlists_bytes", "gauge", "Amount of mmaped hitlists data in bytes" },
	{ "disk_mapped_cached_hitlists", "disk_mapped_cached_hitlists_bytes", "gauge", "Amount of mmaped hitlists data in bytes that is cached in RAM" },
	{ "killed_documents", "killed_documents_count", "gauge", "Number of killed (deleted) documents" },
	{ "ram_bytes_retired", "ram_bytes_retired", "gauge", "Retired RAM bytes" },
	{ "ram_chunk_segments_count", "ram_chunk_segments_count", "gauge", "Number of RAM chunk segments" },
	{ "mem_limit_rate", "mem_limit_rate_percent", "gauge", "Memory limit usage rate in percent" },
	{ "optimizing", "optimizing", "gauge", "Table is optimizing (1/0)" },
	{ "locked", "locked", "gauge", "Table is locked (1/0)" },
	{ "tid", "tid", "gauge", "Current transaction ID" },
	{ "tid_saved", "tid_saved", "gauge", "Saved transaction ID" },
	{ "killed_rate", "killed_rate", "gauge", "Rate of deleted/indexed documents" },
	{ "disk_mapped_cached_ratio_percent", "disk_mapped_cached_ratio_percent", "gauge", "Disc mapped cached ratio %" },
	{ "ram_chunk", "ram_chunk_size", "gauge", "Ram chunk size" },
	{ "disk_chunks", "disk_chunks_count", "gauge", "Number of RT tables disk chunks" },
	{ "mem_limit", "mem_limit_bytes", "gauge", "Actual value (bytes) of rt_mem_limit" },
	{ "query_time_1min", "query_time_1min", "gauge", "Query execution time statistics for last 1 minute; the data is encapsulated in JSON including number of queries and min, max, avg, 95 and 99 percentile values" },
	{ "found_rows_1min", "found_rows_1min", "gauge", "Statistics of rows found by queries for last 1 minute. Includes number of queries and min, max, avg, 95 and 99 percentile values" },
	{ "found_rows_total", "found_rows_total", "gauge", "Statistics of rows found by queries for all time since server start. Includes number of queries and min, max, avg, 95 and 99 percentile values" },
	{ "agent_tfo", "agent_tfo_total_count", "gauge", "Number of successfully sent TFO packets", "agent_tfo_total" },
	{ "workers_active", "workers_active_count", "gauge", "Number of active worker threads" },
	{ "workers_clients_vip", "workers_clients_vip_count", "gauge", "Current connections count by vip protocol" },
	{ "work_queue_length", "work_queue_length_count", "gauge", "Count " },
	{ "load_1m", "load_1m_total", "gauge", "Load average in all queues for 1min" },
	{ "load_5m", "load_5m_total", "gauge", "Load average in all queues for 5min" },
	{ "load_15m", "load_15m_total", "gauge", "Load average in all queues for 15min" },
	{ "load_primary_1m", "load_primary_1m_total", "gauge", "Load average in primary queue for 1min" },
	{ "load_primary_5m", "load_primary_5m_total", "gauge", "Load average in primary queue for 5min" },
	{ "load_primary_15m", "load_primary_15m_total", "gauge", "Load average in primary queue for 15min" },
	{ "load_secondary_1m", "load_secondary_1m_total", "gauge", "Load average in secondary queue for 1min" },
	{ "load_secondary_5m", "load_secondary_5m_total", "gauge", "Load average in secondary queue for 5min" },
	{ "load_secondary_15m", "load_secondary_15m_total", "gauge", "Load average in secondary queue for 15min" },
	{ "query_cpu", "query_cpu_total", "gauge", "Query CPU time since start" },
	{ "query_reads", "query_reads_total", "gauge", "Total read IO calls (fired by search queries)", "query_reads_count_total" },
	{ "query_readkb", "query_readkb_total", "gauge", "Total read IO traffic", "query_readkb_bytes_total" },
	{ "query_readtime", "query_readtime_total", "gauge", "Total read IO time", "query_readtime_seconds_total" },
	{ "avg_query_cpu", "avg_query_cpu_total", "gauge", "Average CPU time since start" },
	{ "avg_dist_wait", "avg_dist_wait_total", "gauge", "Time spent waiting for remote agents in distributed queries" },
	{ "avg_query_reads", "avg_query_reads_total", "gauge", "Average read IO calls (fired by search queries)" },
	{ "avg_query_readkb", "avg_query_readkb_total", "gauge", "Average read IO traffic" },
	{ "avg_query_readtime", "avg_query_readtime_total", "gauge", "Average read IO time" },
	{ "connect_ok", "connect_ok", "gauge", "Manticore connectivity check result (1 = OK, 0 = failed)" },
	{ "connect_time", "connect_time_seconds", "gauge", "Manticore connectivity check time in seconds" },
	{ "searchd_processes_count", "searchd_processes_count", "gauge", "Number of searchd processes (from /proc)" },
	{ "searchd_anon_rss_bytes", "searchd_anon_rss_bytes", "gauge", "searchd anonymous RSS in bytes (from /proc)" },
	{ "searchd_rss_bytes", "searchd_rss_bytes", "gauge", "searchd RSS in bytes (from /proc)" },
	{ "searchd_virt_bytes", "searchd_virt_bytes", "gauge", "searchd virtual memory size in bytes (from /proc)" },
	{ "searchd_fd_count", "searchd_fd_count", "gauge", "searchd file descriptors count (from /proc)" },
	{ "searchd_crashes_total", "searchd_crashes_total", "counter", "Count of detected searchd crashes (from searchd.log)" },
	{ "tables_count", "tables_count", "gauge", "Number of tables returned by SHOW TABLES" },
	{ "binlog_files_count", "binlog_files_count", "gauge", "Number of binlog files (from searchd.binlog_path)" },
	{ "binlog_files_bytes", "binlog_files_bytes", "gauge", "Total size of binlog files in bytes (from searchd.binlog_path)" },
	{ "table_files_count", "table_files_count", "gauge", "Number of files in table data directory" },
	{ "table_files_bytes", "table_files_bytes", "gauge", "Total size of files in table data directory in bytes" },
	{ "index_files_count", "index_files_count", "gauge", "Number of files in all table data directories" },
	{ "index_files_bytes", "index_files_bytes", "gauge", "Total size of files in all table data directories in bytes" },
	{ "query_time_5min", "query_time_5min", "gauge", "Query execution time statistics for last 5 minutes; the data is encapsulated in JSON including number of queries and min, max, avg, 95 and 99 percentile values" },
	{ "query_time_15min", "query_time_15min", "gauge", "Query execution time statistics for last 15 minutes; the data is encapsulated in JSON including number of queries and min, max, avg, 95 and 99 percentile values" },
	{ "query_time_total", "query_time_total", "gauge", "Query execution time statistics for all time since server start; the data is encapsulated in JSON including number of queries and min, max, avg, 95 and 99 percentile values" },
	{ "found_rows_5min", "found_rows_5min", "gauge", "Statistics of rows found by queries for last 5 minutes. Includes number of queries and min, max, avg, 95 and 99 percentile values" },
	{ "found_rows_15min", "found_rows_15min", "gauge", "Statistics of rows found by queries for last 15 minutes. Includes number of queries and min, max, avg, 95 and 99 percentile values" },
	{ "schema_hash", "schema_hash", "gauge", "Schema hash (sha256) derived from manticore.json index names" },
	{ "non_served_tables_count", "non_served_tables_count", "gauge", "Count of non-served tables (present in manticore.json but missing in SHOW TABLES)" },
	{ "non_served_table", "non_served_table", "gauge", "Non-served tables (present in manticore.json but missing in SHOW TABLES)" },
	{ "cluster_numeric", "cluster_numeric", "gauge", "Cluster numeric status values" },
	{ "cluster_string", "cluster_string", "gauge", "Cluster string status values" },

	{ "connect_time_legacy", "connect_time", "gauge", "Manticore connectivity check time in seconds", nullptr, false },
	{ "uptime_seconds_gauge", "uptime_seconds_gauge", "gauge", "Time in seconds since start", nullptr, false },
	{ "connections_total", "connections_total", "counter", "Connections count since start", nullptr, false },
	{ "agent_tfo_total", "agent_tfo_total", "counter", "Number of successfully sent TFO packets", nullptr, false },
	{ "query_cpu_enabled", "query_cpu_enabled", "gauge", "1 when query CPU stats are enabled, 0 when disabled", nullptr, false },
	{ "query_reads_enabled", "query_reads_enabled", "gauge", "1 when query read IO calls stats are enabled, 0 when disabled", nullptr, false },
	{ "query_reads_count_total", "query_reads_count_total", "counter", "Total read IO calls (fired by search queries)", nullptr, false },
	{ "query_readkb_enabled", "query_readkb_enabled", "gauge", "1 when query read IO traffic stats are enabled, 0 when disabled", nullptr, false },
	{ "query_readkb_bytes_total", "query_readkb_bytes_total", "counter", "Total read IO traffic in bytes", nullptr, false },
	{ "query_readtime_enabled", "query_readtime_enabled", "gauge", "1 when query read IO time stats are enabled, 0 when disabled", nullptr, false },
	{ "query_readtime_seconds_total", "query_readtime_seconds_total", "counter", "Total read IO time in seconds", nullptr, false },
};

constexpr int METRIC_DEFS = sizeof ( g_dMetricDefs ) / sizeof ( g_dMetricDefs[0] );

int FindMetricDef ( const char * szSource )
{
	static const SmallStringHash_T<int> hDefs = []
	{
		SmallStringHash_T<int> hRes;
		for ( int i=0; i<METRIC_DEFS; ++i )
			hRes.Add ( i, g_dMetricDefs[i].m_szSource );
		return hRes;
	}();

	const int * pDef = hDefs ( szSource );
	return pDef ? *pDef : -1;
}

CSphString MetricNumber ( double fValue )
{
	CSphString sValue;
	sValue.SetSprintf ( "%.14g", fValue );
	return sValue;
}

CSphString MetricNumber ( int64_t iValue )
{
	CSphString sValue;
	sValue.SetSprintf ( INT64_FMT, iValue );
	return sValue;
}

bool IsMetricNumber ( const char * szValue )
{
	char * pEnd = nullptr;
	strtod ( szValue, &pEnd );
	return pEnd!=szValue && !*pEnd;
}

// status values which are not numbers, like OFF or N/A, are reported as 0
const char * MetricValue ( const char * szValue )
{
	return IsMetricNumber ( szValue ) ? szValue : "0";
}

/// appends name="value" to a label list
void AddMetricLabel ( StringBuilder_c & sLabels, const char * szName, const char * szValue )
{
	sLabels << ( sLabels.IsEmpty() ? "" : ", " ) << szName << "=\"";
	for ( const char * p = szValue; *p; ++p )
		switch ( *p )
		{
		case '\\': sLabels << "\\\\"; break;
		case '"': sLabels << "\\\""; break;
		case '\n': sLabels << "\\n"; break;
		default: sLabels.AppendRawChunk ( { p, 1 } );
		}
	sLabels << "\"";
}


class Metrics_c
{
public:
	/// adds a sample of the family fed by the source value; unknown sources are not exported
	void Add ( const char * szSource, const char * szValue, const char * szLabels = "" )
	{
		int iDef = FindMetricDef ( szSource );
		if ( iDef<0 )
			return;

		if ( m_dSamples[iDef].IsEmpty() )
			m_dOrder.Add ( iDef );

		StringBuilder_c sSample;
		sSample << "manticore_" << g_dMetricDefs[iDef].m_szName;
		if ( *szLabels )
			sSample << "{" << szLabels << "}";
		sSample << " " << szValue << "\n";
		m_dSamples[iDef].Add ( sSample.cstr() );
	}

	void Add ( const char * szSource, int64_t iValue, const char * szLabels = "" )
	{
		Add ( szSource, MetricNumber ( iValue ).cstr(), szLabels );
	}

	void Add ( const char * szSource, double fValue, const char * szLabels = "" )
	{
		Add ( szSource, MetricNumber ( fValue ).cstr(), szLabels );
	}

	/// families with values in the order of collection, then the rest of the listed ones
	void Render ( StringBuilder_c & sReply ) const
	{
		for ( int iDef : m_dOrder )
			RenderFamily ( iDef, sReply );

		for ( int i=0; i<METRIC_DEFS; ++i )
			if ( g_dMetricDefs[i].m_bAlwaysListed && m_dSamples[i].IsEmpty() )
				RenderFamily ( i, sReply );
	}

private:
	StrVec_t			m_dSamples[METRIC_DEFS];
	CSphVector<int>		m_dOrder;

	void RenderFamily ( int iDef, StringBuilder_c & sReply ) const
	{
		const MetricDef_t & tDef = g_dMetricDefs[iDef];
		if ( tDef.m_szDeprecatedBy )
			sReply << "# DEPRECATED: manticore_" << tDef.m_szName << " use manticore_" << tDef.m_szDeprecatedBy << "\n";
		sReply << "# HELP manticore_" << tDef.m_szName << " " << tDef.m_szHelp << "\n";
		sReply << "# TYPE manticore_" << tDef.m_szName << " " << tDef.m_szType << "\n";
		for ( const auto & sSample : m_dSamples[iDef] )
			sReply << sSample;
	}
};


// 'load' and '*_stats_ms_*' values have three numbers, for 1, 5 and 15 minutes
bool AddIntervalMetrics ( Metrics_c & tMetrics, const char * szName, const char * szValue, const char * szLabels )
{
	if ( strncmp ( szName, "load", 4 )!=0 && !strstr ( szName, "_stats_ms_" ) )
		return false;

	StrVec_t dParts;
	sphSplit ( dParts, szValue, " " );
	if ( dParts.GetLength()<3 )
		return true;

	const char * dIntervals[] = { "1m", "5m", "15m" };
	for ( int i=0; i<3; ++i )
		tMetrics.Add ( SphSprintf ( "%s_%s", szName, dIntervals[i] ).cstr(), MetricValue ( dParts[i].cstr() ), szLabels );

	return true;
}

// 'query_time_*' and 'found_rows_*' values are JSON objects, one sample per member
bool AddQueryStatsMetrics ( Metrics_c & tMetrics, const char * szName, const char * szValue, const char * szTable )
{
	if ( !strstr ( szName, "query_time_" ) && !strstr ( szName, "found_rows_" ) )
		return false;

	JsonObj_c tStats ( szValue );
	for ( const auto & tStat : tStats )
	{
		StringBuilder_c sLabels;
		AddMetricLabel ( sLabels, "table", szTable );
		AddMetricLabel ( sLabels, "type", tStat.Name() );
		if ( tStat.IsInt() )
			tMetrics.Add ( szName, tStat.IntVal(), sLabels.cstr() );
		else if ( tStat.IsDbl() )
			tMetrics.Add ( szName, tStat.DblVal(), sLabels.cstr() );
		else
			tMetrics.Add ( szName, MetricValue ( tStat.SzVal() ), sLabels.cstr() );
	}
	return true;
}

// values of an enabled or disabled counter which have their own families
void AddIoStatMetrics ( Metrics_c & tMetrics, const char * szEnabled, const char * szTotal, const char * szValue, int64_t iScale )
{
	const bool bEnabled = strcmp ( szValue, "OFF" )!=0;
	tMetrics.Add ( szEnabled, (int64_t)bEnabled );
	tMetrics.Add ( szTotal, bEnabled ? (int64_t)atoll ( szValue ) * iScale : 0 );
}

void AddClusterMetric ( Metrics_c & tMetrics, const CSphString & sCluster, const char * szName, const char * szValue )
{
	CSphString sPrefix = SphSprintf ( "cluster_%s_", sCluster.cstr() );
	if ( sCluster.IsEmpty() || !CSphString ( szName ).Begins ( sPrefix.cstr() ) || !*szValue )
		return;

	StringBuilder_c sLabels;
	AddMetricLabel ( sLabels, "cluster", sCluster.cstr() );
	AddMetricLabel ( sLabels, "key", szName+sPrefix.Length() );
	if ( IsMetricNumber ( szValue ) )
	{
		tMetrics.Add ( "cluster_numeric", szValue, sLabels.cstr() );
		return;
	}

	AddMetricLabel ( sLabels, "value", szValue );
	tMetrics.Add ( "cluster_string", "1", sLabels.cstr() );
}

void CollectStatusMetrics ( Metrics_c & tMetrics )
{
	VectorLike dStatus;
	BuildStatus ( dStatus );

	CSphString sCluster;
	for ( int i=0; i<dStatus.GetLength(); i+=2 )
	{
		const char * szName = dStatus[i].cstr();
		const char * szValue = dStatus[i+1].scstr();

		// rows of a cluster follow the row with its name
		if ( !strcmp ( szName, "cluster_name" ) )
			sCluster = szValue;
		else if ( !strncmp ( szName, "cluster_", 8 ) )
			AddClusterMetric ( tMetrics, sCluster, szName, szValue );
		else if ( !strcmp ( szName, "version" ) || !strcmp ( szName, "mysql_version" ) )
		{
			StringBuilder_c sLabels;
			AddMetricLabel ( sLabels, "version", szValue );
			tMetrics.Add ( szName, "1", sLabels.cstr() );
		} else if ( !AddIntervalMetrics ( tMetrics, szName, szValue, "" ) )
		{
			if ( !strcmp ( szName, "uptime" ) )
				tMetrics.Add ( "uptime_seconds_gauge", MetricValue ( szValue ) );
			else if ( !strcmp ( szName, "connections" ) )
				tMetrics.Add ( "connections_total", MetricValue ( szValue ) );
			else if ( !strcmp ( szName, "agent_tfo" ) )
				tMetrics.Add ( "agent_tfo_total", MetricValue ( szValue ) );
			else if ( !strcmp ( szName, "query_cpu" ) )
				tMetrics.Add ( "query_cpu_enabled", (int64_t)( strcmp ( szValue, "OFF" )!=0 ) );
			else if ( !strcmp ( szName, "query_reads" ) )
				AddIoStatMetrics ( tMetrics, "query_reads_enabled", "query_reads_count_total", szValue, 1 );
			else if ( !strcmp ( szName, "query_readkb" ) )
				AddIoStatMetrics ( tMetrics, "query_readkb_enabled", "query_readkb_bytes_total", szValue, 1024 );
			else if ( !strcmp ( szName, "query_readtime" ) )
				AddIoStatMetrics ( tMetrics, "query_readtime_enabled", "query_readtime_seconds_total", szValue, 1 );

			tMetrics.Add ( szName, MetricValue ( szValue ) );
		}
	}
}

struct MetricsThreads_t
{
	int64_t m_iCount = 0;
	int64_t m_tmSlowestUS = 0;
	int64_t m_tmListingUS = 0;
};

MetricsThreads_t ListThreads()
{
	const int64_t tmStart = sphMicroTimer();
	MetricsThreads_t tRes;
	Threads::IterateActive ( [&] ( Threads::LowThreadDesc_t * pThread )
	{
		if ( !pThread )
			return;

		PublicThreadDesc_t tThread = GatherPublicThreadInfo ( pThread, 0 );
		if ( tThread.m_eTaskState==TaskState_e::UNKNOWN )
			return;

		++tRes.m_iCount;
		if ( tThread.m_tmLastJobStartTimeUS<0 )
			return;

		int64_t tmDone = tThread.m_tmLastJobDoneTimeUS<0 ? sphMicroTimer() : tThread.m_tmLastJobDoneTimeUS;
		tRes.m_tmSlowestUS = Max ( tRes.m_tmSlowestUS, tmDone-tThread.m_tmLastJobStartTimeUS );
	});

	tRes.m_tmListingUS = sphMicroTimer()-tmStart;
	return tRes;
}

// connectivity is checked by the scrape itself; the time is the one of listing the threads
void AddConnectivityMetrics ( Metrics_c & tMetrics, const MetricsThreads_t & tThreads )
{
	const double fTime = tThreads.m_tmListingUS / 1000000.0;
	tMetrics.Add ( "connect_ok", "1" );
	tMetrics.Add ( "connect_time_legacy", fTime );
	tMetrics.Add ( "connect_time", fTime );
}

void AddThreadMetrics ( Metrics_c & tMetrics, const MetricsThreads_t & tThreads )
{
	tMetrics.Add ( "thread_count", tThreads.m_iCount );
	tMetrics.Add ( "slowest_thread", tThreads.m_tmSlowestUS / 1000000.0 );
}

/// lines of a text file, empty if it can't be read. Files of /proc have no size, so they are read until the end
template<typename LINE>
void ForEachMetricsLine ( const char * szPath, LINE && fnLine )
{
	FILE * pFile = fopen ( szPath, "rb" );
	if ( !pFile )
		return;

	char sLine[4096];
	while ( fgets ( sLine, sizeof ( sLine ), pFile ) )
		fnLine ( sLine );

	fclose ( pFile );
}

bool IsSearchdProcess ( const CSphString & sDir )
{
	bool bSearchd = false;
	ForEachMetricsLine ( SphSprintf ( "%scomm", sDir.cstr() ).cstr(), [&bSearchd] ( const char * szComm ) { bSearchd |= !strcmp ( szComm, "searchd\n" ); } );

	// arguments are separated by zeroes, so the string is the path of the executable
	ForEachMetricsLine ( SphSprintf ( "%scmdline", sDir.cstr() ).cstr(), [&bSearchd] ( const char * szProgram )
	{
		const char * szSlash = strrchr ( szProgram, '/' );
		bSearchd |= !strcmp ( szSlash ? szSlash+1 : szProgram, "searchd" );
	} );
	return bSearchd;
}

// sums over all searchd processes of the host; zeroes without /proc
void CollectProcessMetrics ( Metrics_c & tMetrics )
{
	int64_t iProcesses = 0, iAnonRss = 0, iRss = 0, iVirt = 0, iFiles = 0;
	for ( const CSphString & sDir : FindFiles ( "/proc/[0-9]*", true ) )
	{
		if ( !IsSearchdProcess ( sDir ) )
			continue;

		++iProcesses;
		ForEachMetricsLine ( SphSprintf ( "%sstatus", sDir.cstr() ).cstr(), [&] ( const char * szLine )
		{
			long long iKb = 0;
			if ( sscanf ( szLine, "RssAnon: %lld", &iKb )==1 )
				iAnonRss += iKb*1024;
			else if ( sscanf ( szLine, "VmRSS: %lld", &iKb )==1 )
				iRss += iKb*1024;
			else if ( sscanf ( szLine, "VmSize: %lld", &iKb )==1 )
				iVirt += iKb*1024;
		} );
		iFiles += FindFiles ( SphSprintf ( "%sfd/*", sDir.cstr() ).cstr(), true ).GetLength();
	}

	tMetrics.Add ( "searchd_processes_count", iProcesses );
	tMetrics.Add ( "searchd_anon_rss_bytes", iAnonRss );
	tMetrics.Add ( "searchd_rss_bytes", iRss );
	tMetrics.Add ( "searchd_virt_bytes", iVirt );
	tMetrics.Add ( "searchd_fd_count", iFiles );
}

void CollectTableStatusMetrics ( Metrics_c & tMetrics, const CSphString & sTable, const char * szName )
{
	VectorLike dStatus;
	if ( !BuildTableStatus ( dStatus, sTable ) )
		return;

	StringBuilder_c sLabels;
	AddMetricLabel ( sLabels, "table", szName );

	int64_t iMapped = 0, iMappedCached = 0;
	for ( int i=0; i<dStatus.GetLength(); i+=2 )
	{
		const char * szRow = dStatus[i].cstr();
		const char * szValue = dStatus[i+1].scstr();

		if ( !strcmp ( szRow, "disk_mapped" ) )
			iMapped = atoll ( szValue );
		else if ( !strcmp ( szRow, "disk_mapped_cached" ) )
			iMappedCached = atoll ( szValue );

		// these are percents
		if ( !strcmp ( szRow, "killed_rate" ) || !strcmp ( szRow, "mem_limit_rate" ) )
			tMetrics.Add ( szRow, atof ( szValue ), sLabels.cstr() );
		else if ( !AddIntervalMetrics ( tMetrics, szRow, szValue, sLabels.cstr() ) && !AddQueryStatsMetrics ( tMetrics, szRow, szValue, szName ) )
			tMetrics.Add ( szRow, MetricValue ( szValue ), sLabels.cstr() );
	}

	if ( iMapped && iMappedCached )
		tMetrics.Add ( "disk_mapped_cached_ratio_percent", Min ( 100.0 * iMappedCached / iMapped, 100.0 ), sLabels.cstr() );
}

/// a table of SHOW TABLES: the listed name has the cluster prefix, the plain one is to look the table up
struct MetricsTable_t
{
	CSphString m_sListedName;
	CSphString m_sName;
	bool m_bDistributed = false;
};

CSphVector<MetricsTable_t> GetMetricsTables()
{
	VectorLike dRows;
	BuildTablesList ( dRows, false );

	CSphVector<MetricsTable_t> dTables;
	for ( int i=0; i<dRows.GetLength(); i+=2 )
	{
		MetricsTable_t & tTable = dTables.Add();
		tTable.m_sListedName = dRows[i];
		const char * szColon = strchr ( dRows[i].cstr(), ':' );
		tTable.m_sName = szColon ? szColon+1 : dRows[i].cstr();
		tTable.m_bDistributed = dRows[i+1]=="distributed" || dRows[i+1]=="shard";
	}
	return dTables;
}

// tables present in manticore.json which are not served
void CollectSchemaMetrics ( Metrics_c & tMetrics )
{
	if ( !IsConfigless() )
		return;

	StrVec_t dSaved = GetSavedTableNames();
	dSaved.Sort();

	const bool bAuth = IsAuthEnabled();
	int64_t iNonServed = 0;
	CSphVector<BYTE> dNames;
	ARRAY_FOREACH ( i, dSaved )
	{
		const CSphString & sName = dSaved[i];
		if ( i )
			dNames.Add ( 0 );
		dNames.Append ( sName.cstr(), sName.Length() );

		if ( GetServed ( sName ) || GetDistr ( sName ) )
			continue;

		++iNonServed;
		CSphString sError;
		if ( bAuth && !CheckPerms ( session::GetUser(), AuthAction_e::READ, sName, false, sError ) )
			continue;

		StringBuilder_c sLabels;
		AddMetricLabel ( sLabels, "table", sName.cstr() );
		tMetrics.Add ( "non_served_table", "1", sLabels.cstr() );
	}
	tMetrics.Add ( "non_served_tables_count", iNonServed );

	StringBuilder_c sLabels;
	AddMetricLabel ( sLabels, "hash", BinToHex ( CalcBinarySHA2 ( dNames.Begin(), dNames.GetLength() ) ).cstr() );
	tMetrics.Add ( "schema_hash", "1", sLabels.cstr() );
}

struct MetricsFiles_t
{
	int64_t m_iCount = 0;
	int64_t m_iBytes = 0;

	void Add ( const StrVec_t & dFiles )
	{
		for ( const CSphString & sFile : dFiles )
		{
			++m_iCount;
			m_iBytes += Max ( sphGetFileSize ( sFile ), (int64_t)0 );
		}
	}
};

void CollectFileMetrics ( Metrics_c & tMetrics, const VecTraits_T<MetricsTable_t> & dTables )
{
	CSphString sBinlog = Binlog::GetPath();
	if ( !sBinlog.IsEmpty() )
	{
		MetricsFiles_t tBinlog;
		tBinlog.Add ( FindFiles ( SphSprintf ( "%s/*", sBinlog.cstr() ).cstr() ) );
		tMetrics.Add ( "binlog_files_count", tBinlog.m_iCount );
		tMetrics.Add ( "binlog_files_bytes", tBinlog.m_iBytes );
	}

	MetricsFiles_t tTotal;
	for ( const MetricsTable_t & tTable : dTables )
	{
		if ( tTable.m_bDistributed )
			continue;

		auto pServed = GetServed ( tTable.m_sName );
		if ( !pServed )
			continue;

		StrVec_t dFiles, dExternal;
		RIdx_c ( pServed )->GetIndexFiles ( dFiles, dExternal );

		MetricsFiles_t tFiles;
		tFiles.Add ( dFiles );
		tTotal.m_iCount += tFiles.m_iCount;
		tTotal.m_iBytes += tFiles.m_iBytes;

		StringBuilder_c sLabels;
		AddMetricLabel ( sLabels, "table", tTable.m_sListedName.cstr() );
		tMetrics.Add ( "table_files_count", tFiles.m_iCount, sLabels.cstr() );
		tMetrics.Add ( "table_files_bytes", tFiles.m_iBytes, sLabels.cstr() );
	}

	tMetrics.Add ( "index_files_count", tTotal.m_iCount );
	tMetrics.Add ( "index_files_bytes", tTotal.m_iBytes );
}

} // namespace


void BuildMetrics ( StringBuilder_c & sReply )
{
	auto pMetrics = std::make_unique<Metrics_c>();
	Metrics_c & tMetrics = *pMetrics;

	// the order of the calls is the order of the families in the reply
	const MetricsThreads_t tThreads = ListThreads();
	AddConnectivityMetrics ( tMetrics, tThreads );
	CollectProcessMetrics ( tMetrics );
	tMetrics.Add ( "searchd_crashes_total", ReadCrashLog().m_iCrashes );
	CollectStatusMetrics ( tMetrics );
	AddThreadMetrics ( tMetrics, tThreads );

	CSphVector<MetricsTable_t> dTables = GetMetricsTables();
	tMetrics.Add ( "tables_count", (int64_t)dTables.GetLength() );
	for ( const MetricsTable_t & tTable : dTables )
		CollectTableStatusMetrics ( tMetrics, tTable.m_sName, tTable.m_sListedName.cstr() );

	CollectSchemaMetrics ( tMetrics );
	CollectFileMetrics ( tMetrics, dTables );

	tMetrics.Render ( sReply );
}
