cmake_minimum_required ( VERSION 3.11.0 )

# Read docs at https://github.com/google/googletest.git
include ( GetGoogletest )
if (NOT TARGET GTest::gmock_main)
	return ()
endif ()

set ( GTESTS_SRC
		gtests_bitmap.cpp
		gtests_docidlookup.cpp
		gtests_rtstuff.cpp
		gtests_windowcount.cpp
		gtests_text.cpp
		gtests_functions.cpp
		gtests_globalstate.cpp
		gtests_hugetokenizer.cpp
		gtests_searchd.cpp
		gtests_filter.cpp
		gtests_searchdaemon.cpp
		gtests_api_reply_stream.cpp
		gtests_send_files.cpp
		gtests_ssl.cpp
		gtests_stringbuilder.cpp
		gtests_strfmt.cpp
		gtests_pqstuff.cpp
		gtests_json.cpp
		gtests_threadstuff.cpp
		gtests_wsrep.cpp
		gtests_uklemmatizer.cpp )

add_executable ( gmanticoretest ${GTESTS_SRC} )
target_include_directories ( gmanticoretest PRIVATE "${MANTICORE_SOURCE_DIR}/src" )
target_link_libraries ( gmanticoretest PRIVATE
		GTest::gmock_main
		lmanticore
		lsearchd
		searchd_ssl
		source_svpipe
		daemon
)

if (WITH_SSL)
	target_link_libraries ( gmanticoretest PRIVATE OpenSSL::SSL OpenSSL::Crypto )
endif ()

if (WITH_EXPAT)
	target_link_libraries ( gmanticoretest PRIVATE source_xmlpipe2 )
endif ()

target_compile_options ( gmanticoretest PRIVATE $<$<OR:$<COMPILE_LANG_AND_ID:CXX,GNU>,$<COMPILE_LANG_AND_ID:C,GNU>>:-Wno-array-bounds -Wno-stringop-truncation -Wno-restrict -Wno-stringop-overflow> )

set ( CMAKE_GTEST_DISCOVER_TESTS_DISCOVERY_MODE PRE_TEST )

include ( GoogleTest )
GTEST_DISCOVER_TESTS ( gmanticoretest PROPERTIES LABELS GOOGLE ENVIRONMENT "GTEST_DICT=${CMAKE_CURRENT_SOURCE_DIR}")
# Keep the explicit COW tests even when the legacy mode is selected.
# Do not use the test_ prefix: Windows plain CI selects ubertests by that
# prefix and does not install the GoogleTest executable in that job.
add_test ( NAME COW.rt_visibility COMMAND gmanticoretest --gtest_filter=RT.Cow*:DeadRowSnapshot.* )
set_tests_properties ( COW.rt_visibility PROPERTIES LABELS GOOGLE
	ENVIRONMENT "GTEST_DICT=${CMAKE_CURRENT_SOURCE_DIR};MANTICORE_RT_COW_VISIBILITY=1" )
message ( STATUS "Discovered and added individual google-tests" )

if (WIN32)
#	getruntime ( libs common )
#	getruntime ( libs indexer )
#	getruntime ( libs daemon )
	add_custom_command ( TARGET gmanticoretest POST_BUILD COMMAND ${CMAKE_COMMAND} -E copy ${libs} "$<TARGET_FILE_DIR:gmanticoretest>" VERBATIM )
	message ( STATUS "Collected libs is ${libs}" )
endif ()

if (QFUZZER)
	target_link_libraries ( gmanticoretest PRIVATE -fsanitize=address )
endif()
