cmake_minimum_required ( VERSION 3.20 )

add_library ( daemon OBJECT
		api_search.cpp
		api_search.h
		cli_table.cpp
		cli_table.h
		autocomplete.cpp
		autocomplete.h
		fuzzy.cpp
		fuzzy.h
		keyboard_layouts.inl
		suggest.h
		crash_logger.cpp
		crash_logger.h
		daemon_log.cpp
		distr_maintenance.cpp
		distr_maintenance.h
		failures_log.cpp
		failures_log.h
		logger.h
		match_iterator.cpp
		match_iterator.h
		metrics.cpp
		crash_log.cpp
		metrics.h
		crash_log.h
		minimize_aggr_result.cpp
		minimize_aggr_result.h
		http_log.cpp
		knn_by_id.cpp
		knn_by_id.h
		query_log.cpp
		search_handler.cpp
		search_handler.h
		system_tables.cpp
		telemetry.cpp
		telemetry.h
		information_schema.cpp
		information_schema.h
		mysql_vars.cpp
		mysql_vars.h
		show_mysql.cpp
		show_mysql.h
		table_rows.cpp
		table_rows.h
		winservice.cpp
		winservice.h
		api_commands.h
		notifier.h
		notifier.cpp
		partial_replace.cpp
		partial_replace.h
		daemon_ipc.cpp
		daemon_ipc.h
)
target_include_directories ( daemon PRIVATE "${MANTICORE_SOURCE_DIR}/src" )
target_link_libraries ( daemon PRIVATE lextra )
