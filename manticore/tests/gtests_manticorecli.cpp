// Copyright (c) 2017-2026, Manticore Software LTD (https://manticoresearch.com)

#include <gtest/gtest.h>

#include "manticorecli.h"
#include "config.h"
#include "searchdlocalinternal.h"

#include <string>
#include <vector>
#include <cerrno>

#if !_WIN32
#include <arpa/inet.h>
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>
#endif

namespace
{
manticorecli::ParseResult_t Parse ( std::initializer_list<const char *> dArgs )
{
	std::vector<const char *> dArgv { "manticore" };
	dArgv.insert ( dArgv.end(), dArgs.begin(), dArgs.end() );
	return manticorecli::ParseArgs ( (int)dArgv.size(), dArgv.data() );
}
}

TEST ( manticore_cli, bare_command_selects_automatic_client )
{
	auto tResult = Parse ( {} );
	ASSERT_TRUE ( tResult.m_bOk ) << tResult.m_sError;
	EXPECT_EQ ( tResult.m_tOptions.m_eCommand, manticorecli::Command_e::CLIENT );
	EXPECT_EQ ( tResult.m_tOptions.m_eTarget, manticorecli::Target_e::AUTO );
	EXPECT_FALSE ( tResult.m_tOptions.m_bExecute );
}

TEST ( manticore_cli, recognizes_complete_multiline_sql_input )
{
	using localmode::SqlInputState_e;
	EXPECT_EQ ( localmode::InspectSqlInput("SELECT\n  1"), SqlInputState_e::PENDING );
	EXPECT_EQ ( localmode::InspectSqlInput("SELECT\n  1;"), SqlInputState_e::COMPLETE );
	EXPECT_EQ ( localmode::InspectSqlInput("SELECT 'unterminated\n"), SqlInputState_e::UNTERMINATED_QUOTE );
	EXPECT_EQ ( localmode::InspectSqlInput("SELECT ';' AS value; -- trailing comment\n"), SqlInputState_e::COMPLETE );
	EXPECT_EQ ( localmode::InspectSqlInput("SELECT 'first\nsecond';"), SqlInputState_e::COMPLETE );
	EXPECT_EQ ( localmode::InspectSqlInput("SELECT '\\G' AS value"), SqlInputState_e::PENDING );
	EXPECT_EQ ( localmode::InspectSqlInput("SELECT 1 /* ;\ncomment */;"), SqlInputState_e::COMPLETE );
	EXPECT_EQ ( localmode::InspectSqlInput("SELECT 1;\nSELECT 2"), SqlInputState_e::PENDING );
	EXPECT_EQ ( localmode::InspectSqlInput("SELECT 1 /* open"), SqlInputState_e::UNTERMINATED_BLOCK_COMMENT );
	EXPECT_EQ ( localmode::InspectSqlInput("SELECT 1; /* open"), SqlInputState_e::UNTERMINATED_BLOCK_COMMENT );
	EXPECT_EQ ( localmode::InspectSqlInput("SELECT\n  1\\G"), SqlInputState_e::COMPLETE );
	EXPECT_EQ ( localmode::InspectSqlInput(nullptr), SqlInputState_e::EMPTY );
}

TEST ( manticore_cli, keeps_vertical_marker_inside_quotes )
{
	auto dStatements = SplitLocalSqlStatements ( "SELECT '\\G' AS value; SELECT 2" );
	ASSERT_EQ ( dStatements.size(), 2 );
	EXPECT_EQ ( dStatements[0], "SELECT '\\G' AS value" );
	EXPECT_EQ ( dStatements[1], "SELECT 2" );
}

TEST ( manticore_cli, extracts_completed_prefix_before_pending_suffix )
{
	std::string sInput = "SELECT 1;\nSELECT\n  2";
	std::string sComplete;
	ASSERT_TRUE ( localmode::ExtractCompleteSqlPrefix(sInput,sComplete) );
	EXPECT_EQ ( sComplete, "SELECT 1;" );
	EXPECT_EQ ( sInput, "\nSELECT\n  2" );
	EXPECT_FALSE ( localmode::ExtractCompleteSqlPrefix(sInput,sComplete) );
}

TEST ( manticore_cli, normalizes_multiline_history_without_extending_line_comments )
{
	EXPECT_EQ ( localmode::NormalizeSqlForHistory("SELECT 1 -- keep semantics\n+ 2 AS value;"), "SELECT 1 + 2 AS value;" );
	EXPECT_EQ ( localmode::NormalizeSqlForHistory("SELECT ';' AS value\\G"), "SELECT ';' AS value \\G" );
}

TEST ( manticore_cli, parses_client_target_overrides )
{
	auto tLocal = Parse ( { "--local" } );
	ASSERT_TRUE ( tLocal.m_bOk ) << tLocal.m_sError;
	EXPECT_EQ ( tLocal.m_tOptions.m_eTarget, manticorecli::Target_e::LOCAL );

	auto tGlobal = Parse ( { "--global", "-e", "SELECT 1" } );
	ASSERT_TRUE ( tGlobal.m_bOk ) << tGlobal.m_sError;
	EXPECT_EQ ( tGlobal.m_tOptions.m_eTarget, manticorecli::Target_e::GLOBAL );
	EXPECT_TRUE ( tGlobal.m_tOptions.m_bExecute );
	EXPECT_EQ ( tGlobal.m_tOptions.m_sQuery, "SELECT 1" );

	auto tConfig = Parse ( { "--config", "/tmp/manticore.conf" } );
	ASSERT_TRUE ( tConfig.m_bOk ) << tConfig.m_sError;
	EXPECT_EQ ( tConfig.m_tOptions.m_eTarget, manticorecli::Target_e::GLOBAL );
	EXPECT_EQ ( tConfig.m_tOptions.m_sConfig, "/tmp/manticore.conf" );

	auto tRemote = Parse ( { "-h", "search.example.com", "-P", "9306", "-e", "SELECT 1" } );
	ASSERT_TRUE ( tRemote.m_bOk ) << tRemote.m_sError;
	EXPECT_EQ ( tRemote.m_tOptions.m_eTarget, manticorecli::Target_e::REMOTE );
	EXPECT_EQ ( tRemote.m_tOptions.m_sHost, "search.example.com" );
	EXPECT_EQ ( tRemote.m_tOptions.m_iPort, 9306 );

	auto tHostOnly = Parse ( { "--host", "db.internal" } );
	ASSERT_TRUE ( tHostOnly.m_bOk ) << tHostOnly.m_sError;
	EXPECT_EQ ( tHostOnly.m_tOptions.m_eTarget, manticorecli::Target_e::REMOTE );
	EXPECT_EQ ( tHostOnly.m_tOptions.m_sHost, "db.internal" );
	EXPECT_EQ ( tHostOnly.m_tOptions.m_iPort, 9306 );

	auto tPortOnly = Parse ( { "--port", "19306" } );
	ASSERT_TRUE ( tPortOnly.m_bOk ) << tPortOnly.m_sError;
	EXPECT_EQ ( tPortOnly.m_tOptions.m_eTarget, manticorecli::Target_e::REMOTE );
	EXPECT_EQ ( tPortOnly.m_tOptions.m_sHost, "127.0.0.1" );
	EXPECT_EQ ( tPortOnly.m_tOptions.m_iPort, 19306 );
}

TEST ( manticore_cli, rejects_conflicting_client_targets_and_missing_values )
{
	EXPECT_FALSE ( Parse ( { "--local", "--global" } ).m_bOk );
	EXPECT_FALSE ( Parse ( { "--local", "--config", "/tmp/manticore.conf" } ).m_bOk );
	EXPECT_FALSE ( Parse ( { "--local", "--host", "127.0.0.1" } ).m_bOk );
	EXPECT_FALSE ( Parse ( { "--config", "/tmp/manticore.conf", "--port", "9306" } ).m_bOk );
	EXPECT_FALSE ( Parse ( { "--host" } ).m_bOk );
	EXPECT_FALSE ( Parse ( { "--host", "" } ).m_bOk );
	EXPECT_FALSE ( Parse ( { "--port" } ).m_bOk );
	EXPECT_FALSE ( Parse ( { "--port", "0" } ).m_bOk );
	EXPECT_FALSE ( Parse ( { "--port", "65536" } ).m_bOk );
	EXPECT_FALSE ( Parse ( { "--port", "9306x" } ).m_bOk );
	EXPECT_FALSE ( Parse ( { "-e" } ).m_bOk );
	EXPECT_FALSE ( Parse ( { "--config" } ).m_bOk );
}

TEST ( manticore_cli, help_uses_question_mark_after_h_becomes_host )
{
	auto tHelp = Parse ( { "-?" } );
	ASSERT_TRUE ( tHelp.m_bOk ) << tHelp.m_sError;
	EXPECT_EQ ( tHelp.m_tOptions.m_eCommand, manticorecli::Command_e::HELP );
	EXPECT_FALSE ( Parse ( { "-h" } ).m_bOk );
}

TEST ( manticore_cli, parses_lifecycle_targets )
{
	for ( auto eCommand : { manticorecli::Command_e::START, manticorecli::Command_e::STOP, manticorecli::Command_e::STATUS } )
	{
		const char * szCommand = eCommand==manticorecli::Command_e::START ? "start" : eCommand==manticorecli::Command_e::STOP ? "stop" : "status";
		auto tAuto = Parse ( { szCommand } );
		ASSERT_TRUE ( tAuto.m_bOk ) << tAuto.m_sError;
		EXPECT_EQ ( tAuto.m_tOptions.m_eCommand, eCommand );
		EXPECT_EQ ( tAuto.m_tOptions.m_eTarget, manticorecli::Target_e::AUTO );

		auto tLocal = Parse ( { szCommand, "local" } );
		ASSERT_TRUE ( tLocal.m_bOk ) << tLocal.m_sError;
		EXPECT_EQ ( tLocal.m_tOptions.m_eTarget, manticorecli::Target_e::LOCAL );

		auto tGlobal = Parse ( { szCommand, "global" } );
		ASSERT_TRUE ( tGlobal.m_bOk ) << tGlobal.m_sError;
		EXPECT_EQ ( tGlobal.m_tOptions.m_eTarget, manticorecli::Target_e::GLOBAL );
	}
}

TEST ( manticore_cli, rejects_removed_or_ambiguous_commands )
{
	EXPECT_FALSE ( Parse ( { "stopwait" } ).m_bOk );
	EXPECT_FALSE ( Parse ( { "start", "somewhere" } ).m_bOk );
	EXPECT_FALSE ( Parse ( { "status", "local", "extra" } ).m_bOk );
	EXPECT_FALSE ( Parse ( { "start", "--local" } ).m_bOk );
	EXPECT_FALSE ( Parse ( { "SELECT 1" } ).m_bOk );
}

TEST ( manticore_cli, resolves_automatic_target_without_falling_through_invalid_marker )
{
	EXPECT_EQ ( manticorecli::ResolveTarget ( manticorecli::Target_e::AUTO, manticorecli::Marker_e::ABSENT ), manticorecli::Target_e::GLOBAL );
	EXPECT_EQ ( manticorecli::ResolveTarget ( manticorecli::Target_e::AUTO, manticorecli::Marker_e::UNMARKED ), manticorecli::Target_e::GLOBAL );
	EXPECT_EQ ( manticorecli::ResolveTarget ( manticorecli::Target_e::AUTO, manticorecli::Marker_e::DIRECTORY ), manticorecli::Target_e::LOCAL );
	EXPECT_EQ ( manticorecli::ResolveTarget ( manticorecli::Target_e::AUTO, manticorecli::Marker_e::INVALID ), manticorecli::Target_e::LOCAL );
	EXPECT_EQ ( manticorecli::ResolveTarget ( manticorecli::Target_e::GLOBAL, manticorecli::Marker_e::DIRECTORY ), manticorecli::Target_e::GLOBAL );
	EXPECT_EQ ( manticorecli::ResolveTarget ( manticorecli::Target_e::LOCAL, manticorecli::Marker_e::ABSENT ), manticorecli::Target_e::LOCAL );
}

#if !_WIN32
TEST ( manticore_cli, only_explicit_marker_selects_local_instance )
{
	char szDirectory[] = "/tmp/manticore-local-marker-XXXXXX";
	ASSERT_NE ( nullptr, mkdtemp(szDirectory) );
	std::string sDataDir = std::string(szDirectory) + "/manticore_data";
	std::string sMarker = sDataDir + "/.manticore-local";
	std::string sError;

	EXPECT_EQ ( manticorecli::InspectLocalMarker(szDirectory,sError), manticorecli::Marker_e::ABSENT );
	ASSERT_EQ ( 0, mkdir(sDataDir.c_str(),0700) );
	EXPECT_EQ ( manticorecli::InspectLocalMarker(szDirectory,sError), manticorecli::Marker_e::UNMARKED );

	int iMarker = open ( sMarker.c_str(), O_CREAT|O_WRONLY|O_TRUNC, 0600 );
	ASSERT_GE ( iMarker, 0 );
	ASSERT_EQ ( 2, write(iMarker,"1\n",2) );
	close ( iMarker );
	EXPECT_EQ ( manticorecli::InspectLocalMarker(szDirectory,sError), manticorecli::Marker_e::DIRECTORY ) << sError;

	iMarker = open ( sMarker.c_str(), O_WRONLY|O_TRUNC );
	ASSERT_GE ( iMarker, 0 );
	ASSERT_EQ ( 4, write(iMarker,"bad\n",4) );
	close ( iMarker );
	EXPECT_EQ ( manticorecli::InspectLocalMarker(szDirectory,sError), manticorecli::Marker_e::INVALID );

	ASSERT_EQ ( 0, unlink(sMarker.c_str()) );
	ASSERT_EQ ( 0, mkfifo(sMarker.c_str(),0600) );
	EXPECT_EQ ( manticorecli::InspectLocalMarker(szDirectory,sError), manticorecli::Marker_e::INVALID );
	ASSERT_EQ ( 0, unlink(sMarker.c_str()) );
	ASSERT_EQ ( 0, symlink("missing-marker",sMarker.c_str()) );
	EXPECT_EQ ( manticorecli::InspectLocalMarker(szDirectory,sError), manticorecli::Marker_e::INVALID );
	ASSERT_EQ ( 0, unlink(sMarker.c_str()) );
	ASSERT_EQ ( 0, rmdir(sDataDir.c_str()) );
	ASSERT_EQ ( 0, rmdir(szDirectory) );
}

TEST ( manticore_cli, listener_resolution_prefers_non_loopback_when_first_address_is_loopback )
{
	uint32_t dAddresses[] = { htonl(0x7f000001), htonl(0x0a000007), htonl(0xc0000201) };
	EXPECT_EQ ( SelectListenerAddress ( dAddresses, 3 ), dAddresses[1] );
	EXPECT_EQ ( SelectListenerAddress ( dAddresses+1, 2 ), dAddresses[1] );
}
#endif

TEST ( SplitLocalSqlStatements, quoted_delimiters_and_comments )
{
	auto dQuoted = SplitLocalSqlStatements ( "SELECT 'a;b'; SELECT \"c;d\"; SELECT `e;f`; SELECT 'a\\';b'; SELECT 'x'';y';" );
	ASSERT_EQ ( 5U, dQuoted.size() );
	EXPECT_EQ ( "SELECT 'a;b'", dQuoted[0] );
	EXPECT_EQ ( "SELECT \"c;d\"", dQuoted[1] );
	EXPECT_EQ ( "SELECT `e;f`", dQuoted[2] );
	EXPECT_EQ ( "SELECT 'a\\';b'", dQuoted[3] );
	EXPECT_EQ ( "SELECT 'x'';y'", dQuoted[4] );

	auto dComments = SplitLocalSqlStatements ( "SELECT 1 /* block ; */; -- line ;\nSELECT 2; # hash ;\nSELECT 5--2;" );
	ASSERT_EQ ( 3U, dComments.size() );
	EXPECT_EQ ( "SELECT 1", dComments[0] );
	EXPECT_EQ ( "SELECT 2", dComments[1] );
	EXPECT_EQ ( "SELECT 5--2", dComments[2] );

	auto dDashComment = SplitLocalSqlStatements ( "SELECT 1-- comment ;\n;" );
	ASSERT_EQ ( 1U, dDashComment.size() );
	EXPECT_EQ ( "SELECT 1", dDashComment[0] );
	auto dDashArithmetic = SplitLocalSqlStatements ( "SELECT 5 --2;" );
	ASSERT_EQ ( 1U, dDashArithmetic.size() );
	EXPECT_EQ ( "SELECT 5 --2", dDashArithmetic[0] );

	auto dVertical = SplitLocalSqlStatements ( "SELECT 1\\G SELECT 2; SELECT '\\G'; SELECT 3 /* \\G */\\G" );
	ASSERT_EQ ( 4U, dVertical.size() );
	EXPECT_EQ ( "SELECT 1", dVertical[0] );
	EXPECT_EQ ( "SELECT 2", dVertical[1] );
	EXPECT_EQ ( "SELECT '\\G'", dVertical[2] );
	EXPECT_EQ ( "SELECT 3", dVertical[3] );
	auto dCommentedVertical = SplitLocalSqlStatements ( "SELECT 4 -- \\G\n\\G" );
	ASSERT_EQ ( 1U, dCommentedVertical.size() );
	EXPECT_EQ ( "SELECT 4", dCommentedVertical[0] );
	auto dOtherQuotes = SplitLocalSqlStatements ( "SELECT \"\\G\"; SELECT `\\G`; SELECT 5 # \\G\n\\G" );
	ASSERT_EQ ( 3U, dOtherQuotes.size() );
	EXPECT_EQ ( "SELECT \"\\G\"", dOtherQuotes[0] );
	EXPECT_EQ ( "SELECT `\\G`", dOtherQuotes[1] );
	EXPECT_EQ ( "SELECT 5", dOtherQuotes[2] );
	EXPECT_TRUE ( SplitLocalSqlStatements ( "\\G;" ).empty() );
	EXPECT_TRUE ( SplitLocalSqlStatements ( nullptr ).empty() );
}

#if !_WIN32
class ScopedLocale_c
{
public:
	explicit ScopedLocale_c ( const char * szLocale )
		: m_bHadPrevious ( getenv("LC_ALL")!=nullptr )
		, m_sPrevious ( m_bHadPrevious ? getenv("LC_ALL") : "" )
	{
		setenv ( "LC_ALL", szLocale, 1 );
	}

	~ScopedLocale_c()
	{
		if ( m_bHadPrevious )
			setenv ( "LC_ALL", m_sPrevious.c_str(), 1 );
		else
			unsetenv ( "LC_ALL" );
	}

private:
	bool m_bHadPrevious;
	std::string m_sPrevious;
};
#endif

TEST ( LocalSqlResponse, case_sensitive_columns )
{
	const std::string sResponse = R"([{"columns":[{"Foo":{"type":"long"}},{"foo":{"type":"long"}}],"data":[{"Foo":1,"foo":2}],"error":"","warning":""}])";
	std::string sError;
	testing::internal::CaptureStdout();
	EXPECT_TRUE ( localmode::PrintSqlResponse ( sResponse, sError, false ) ) << sError.c_str();
	EXPECT_EQ ( "Foo	foo\n1	2\n", testing::internal::GetCapturedStdout() );
}

TEST ( LocalSqlResponse, interactive_table_and_outcomes )
{
#if !_WIN32
	ScopedLocale_c tLocale ( "C.UTF-8" );
#endif
	std::string sError;
	const std::string sRows = R"([{"columns":[{"name":{"type":"string"}},{"id":{"type":"long long"}}],"data":[{"name":"one","id":1},{"name":"twenty","id":20}],"total":2,"error":"","warning":""}])";
	testing::internal::CaptureStdout();
	EXPECT_TRUE ( localmode::PrintSqlResponse ( sRows, sError, true, 1250 ) ) << sError.c_str();
	EXPECT_EQ (
		"┌────────┬────┐\n"
		"│ name   │ id │\n"
		"├────────┼────┤\n"
		"│ one    │  1 │\n"
		"│ twenty │ 20 │\n"
		"└────────┴────┘\n"
		"2 rows in set (1.250 ms)\n",
		testing::internal::GetCapturedStdout() );

	const std::string sEmpty = R"([{"columns":[{"id":{"type":"long long"}}],"data":[],"total":0,"error":"","warning":""}])";
	testing::internal::CaptureStdout();
	EXPECT_TRUE ( localmode::PrintSqlResponse ( sEmpty, sError, true, 500 ) ) << sError.c_str();
	EXPECT_EQ ( "Empty set (0.500 ms)\n", testing::internal::GetCapturedStdout() );

	const std::string sDdl = R"([{"total":0,"error":"","warning":""}])";
	testing::internal::CaptureStdout();
	EXPECT_TRUE ( localmode::PrintSqlResponse ( sDdl, sError, true, 2000 ) ) << sError.c_str();
	EXPECT_EQ ( "Query OK (2.000 ms)\n", testing::internal::GetCapturedStdout() );

	const std::string sAffected = R"([{"total":1,"error":"","warning":""}])";
	testing::internal::CaptureStdout();
	EXPECT_TRUE ( localmode::PrintSqlResponse ( sAffected, sError, true, 700 ) ) << sError.c_str();
	EXPECT_EQ ( "Query OK, 1 row affected (0.700 ms)\n", testing::internal::GetCapturedStdout() );

	testing::internal::CaptureStdout();
	EXPECT_TRUE ( localmode::PrintSqlResponse ( sDdl, sError, true, 2500, true ) ) << sError.c_str();
	EXPECT_EQ ( "Query OK, 0 rows affected (2.500 ms)\n", testing::internal::GetCapturedStdout() );
}

TEST ( LocalSqlResponse, vertical_rows )
{
	std::string sError;
	const std::string sRows = R"([{"columns":[{"name":{"type":"string"}},{"id":{"type":"long long"}}],"data":[{"name":"one","id":1},{"name":"two","id":2}],"total":2,"error":"","warning":""}])";
	testing::internal::CaptureStdout();
	EXPECT_TRUE ( localmode::PrintSqlResponse ( sRows, sError, false, -1, false, true ) ) << sError.c_str();
	EXPECT_EQ (
		"*************************** 1. row ***************************\n"
		"name: one\n"
		"  id: 1\n"
		"*************************** 2. row ***************************\n"
		"name: two\n"
		"  id: 2\n",
		testing::internal::GetCapturedStdout() );

	testing::internal::CaptureStdout();
	EXPECT_TRUE ( localmode::PrintSqlResponse ( sRows, sError, true, 750, false, true ) ) << sError.c_str();
	std::string sInteractive = testing::internal::GetCapturedStdout();
	EXPECT_NE ( std::string::npos, sInteractive.find ( "*************************** 1. row ***************************\n" ) );
	const std::string sFooter = "2 rows in set (0.750 ms)\n";
	ASSERT_GE ( sInteractive.size(), sFooter.size() );
	EXPECT_EQ ( sFooter, sInteractive.substr ( sInteractive.size()-sFooter.size() ) );
}

TEST ( LocalSqlResponse, interactive_table_uses_terminal_width_for_utf8 )
{
#if !_WIN32
	ScopedLocale_c tLocale ( "C.UTF-8" );
#endif
	std::string sError;
	const std::string sResponse = R"([{"columns":[{"字":{"type":"string"}}],"data":[{"字":"猫猫"}],"total":1,"error":"","warning":""}])";
	testing::internal::CaptureStdout();
	EXPECT_TRUE ( localmode::PrintSqlResponse ( sResponse, sError, true, 100 ) ) << sError.c_str();
	EXPECT_EQ (
		"┌──────┐\n"
		"│ 字   │\n"
		"├──────┤\n"
		"│ 猫猫 │\n"
		"└──────┘\n"
		"1 row in set (0.100 ms)\n",
		testing::internal::GetCapturedStdout() );
}

#if !_WIN32
TEST ( LocalSqlResponse, interactive_table_falls_back_to_ascii )
{
	ScopedLocale_c tLocale ( "C" );

	std::string sError;
	const std::string sResponse = R"([{"columns":[{"name":{"type":"string"}}],"data":[{"name":"one"}],"total":1,"error":"","warning":""}])";
	testing::internal::CaptureStdout();
	EXPECT_TRUE ( localmode::PrintSqlResponse ( sResponse, sError, true, 100 ) ) << sError.c_str();
	EXPECT_EQ (
		"+------+\n"
		"| name |\n"
		"+------+\n"
		"| one  |\n"
		"+------+\n"
		"1 row in set (0.100 ms)\n",
		testing::internal::GetCapturedStdout() );
}
#endif

TEST ( LocalSqlResponse, malformed_columns_fail_cleanly )
{
	const std::string sResponse = R"([{"columns":[["long"]],"data":[],"error":"","warning":""}])";
	std::string sError;
	EXPECT_FALSE ( localmode::PrintSqlResponse ( sResponse, sError, false ) );
	EXPECT_STREQ ( "invalid column metadata in Manticore response", sError.c_str() );
}

#if !_WIN32
TEST ( manticore_cli, configured_listeners )
{
	std::string sError;
	auto tHttp = ParseListener ( "127.0.0.1:9308:http_vip", sError );
	ASSERT_TRUE ( sError.empty() ) << sError;
	EXPECT_TRUE ( tHttp.m_bSql );
	EXPECT_EQ ( tHttp.m_iPort, 9308 );
	EXPECT_EQ ( tHttp.m_uIP, htonl(INADDR_LOOPBACK) );
	EXPECT_FALSE ( ParseListener ( "9306:mysql", sError ).m_bSql );
	EXPECT_TRUE ( sError.empty() );
	EXPECT_EQ ( ParseListener ( "unix:relative.sock:http", sError ).m_sUnix, "relative.sock" );
	EXPECT_EQ ( ParseListener ( "/tmp/searchd.sock", sError ).m_sUnix, "/tmp/searchd.sock" );
	EXPECT_EQ ( ParseListener ( "127.0.0.1:9400-9402", sError ).m_iPortsCount, 3 );

	for ( auto szInvalid : { "", "unix:", "unix::http", "0", "65536", "127.0.0.1:12x", "9308:unknown" } )
	{
		ParseListener ( szInvalid, sError );
		EXPECT_FALSE ( sError.empty() ) << szInvalid;
	}
}
#endif
