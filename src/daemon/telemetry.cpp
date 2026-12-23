//
// Copyright (c) 2026, Manticore Software LTD (https://manticoresearch.com)
// All rights reserved
//
// This program is free software; you can redistribute it and/or modify
// it under the terms of the GNU General Public License. You should have
// received a copy of the GPL license along with this program; if you
// did not, you can find it at http://www.gnu.org
//

#include "telemetry.h"

#include "binlog.h"
#include "compressed_http.h"
#include "crash_log.h"
#include "daemon/logger.h"
#include "digest_sha256.h"
#include "fileutils.h"
#include "netfetch.h"
#include "searchdaemon.h"
#include "searchdbuddy.h"
#include "searchdconfig.h"
#include "searchdha.h"
#include "searchdtask.h"
#include "secondarylib.h"
#include "sphinxrt.h"
#include "sphinxsort.h"
#include "sphinxutils.h"

#if !_WIN32
#include <sys/utsname.h>
#include <unistd.h>
#endif

namespace
{

constexpr int64_t TELEMETRY_FIRST_DELAY_US = 10 * 1000000LL;
constexpr int64_t TELEMETRY_PERIOD_US = 300 * 1000000LL;
constexpr int TELEMETRY_SEND_TIMEOUT_S = 1;
constexpr int64_t TELEMETRY_VOLUME_LIMIT_US = 1000000;	// a slower walk over table files is not repeated
constexpr const char * TELEMETRY_URL = "https://telemetry.manticoresearch.com:443/api/v1/import/prometheus";

using TelemetryCounters_t = SmallStringHash_T<int64_t>;

CSphString ReadTelemetryLine ( const char * szPath )
{
	char sLine[1024] = {0};
	FILE * pFile = fopen ( szPath, "rb" );
	if ( !pFile )
		return "";

	if ( !fgets ( sLine, sizeof ( sLine ), pFile ) )
		sLine[0] = '\0';
	fclose ( pFile );

	CSphString sRes ( sLine );
	sRes.Trim();
	return sRes;
}

// value of KEY="value" of /etc/os-release
CSphString ReadOsRelease ( const char * szKey )
{
	CSphString sValue = "unknown";
	FILE * pFile = fopen ( "/etc/os-release", "rb" );
	if ( !pFile )
		return sValue;

	const int iKeyLen = (int)strlen ( szKey );
	char sLine[1024];
	while ( fgets ( sLine, sizeof ( sLine ), pFile ) )
	{
		if ( strncasecmp ( sLine, szKey, iKeyLen )!=0 || sLine[iKeyLen]!='=' )
			continue;

		sValue = sLine+iKeyLen+1;
		sValue.Trim();
		sValue.Unquote();
	}
	fclose ( pFile );
	return sValue;
}

#if !_WIN32
CSphString ReadCommandLine ( const char * szCommand )
{
	char sLine[1024] = {0};
	FILE * pPipe = popen ( szCommand, "r" );
	if ( !pPipe )
		return "";

	if ( !fgets ( sLine, sizeof ( sLine ), pPipe ) )
		sLine[0] = '\0';
	pclose ( pPipe );

	CSphString sRes ( sLine );
	sRes.Trim();
	return sRes;
}
#endif

// the id must stay the same as the receiving side knows it, or every node is counted as new
CSphString GetTelemetryMachineId ( const char * szOsName )
{
	CSphString sId;
#if _WIN32
	sId = "";
#else
	if ( !strcmp ( szOsName, "Linux" ) )
	{
		for ( const char * szPath : { "/var/lib/dbus/machine-id", "/etc/machine-id", "/etc/hostname" } )
		{
			sId = ReadTelemetryLine ( szPath );
			if ( !sId.IsEmpty() )
				break;
		}

		char sHost[256] = {0};
		if ( sId.IsEmpty() && !gethostname ( sHost, sizeof ( sHost )-1 ) )
			sId = sHost;
	} else if ( !strcmp ( szOsName, "Darwin" ) )
		sId = ReadCommandLine ( "ioreg -rd1 -c IOPlatformExpertDevice | awk '/IOPlatformSerialNumber/ {print $3}'" );
	else
		sId = ReadCommandLine ( "kenv -q smbios.system.uuid || sysctl -n kern.hostuuid" );
#endif

	if ( sId.IsEmpty() )
		return "unknown";

	CSphString sSalted = SphSprintf ( "manticore:%s", sId.cstr() );
	return BinToHex ( CalcBinarySHA2 ( sSalted.cstr(), sSalted.Length() ) );
}

const char * GetDockerized()
{
	CSphString sInit = ReadTelemetryLine ( "/proc/1/sched" );
	if ( sInit.IsEmpty() )
		return "unknown";

	// the first word is the name of the init process
	StrVec_t dWords;
	sphSplit ( dWords, sInit.cstr(), " " );
	bool bHostInit = dWords[0].Begins ( "init" ) || dWords[0].Ends ( "systemd" );
	return bHostInit ? "no" : "yes";
}

/// labels of the metrics, rendered as name="value", ...
class TelemetryLabels_c
{
public:
	void Add ( const char * szName, const char * szValue )
	{
		CSphString sValue ( szValue );
		sValue.Trim();
		if ( sValue.IsEmpty() )
			return;

		m_sLabels << ( m_sLabels.IsEmpty() ? "" : ", " ) << szName << "=\"";
		for ( const char * p = sValue.cstr(); *p; ++p )
		{
			if ( *p=='"' || *p=='\\' )
				m_sLabels << "\\";
			if ( *p=='\n' )
				m_sLabels << "\\n";
			else
				m_sLabels.AppendRawChunk ( { p, 1 } );
		}
		m_sLabels << "\"";
	}

	void Add ( const char * szName, bool bValue )
	{
		Add ( szName, bValue ? "yes" : "no" );
	}

	const char * cstr() const { return m_sLabels.cstr(); }

private:
	StringBuilder_c m_sLabels;
};

void AddHostLabels ( TelemetryLabels_c & tLabels )
{
	CSphString sOsName = "Windows", sMachine = "unknown";
#if !_WIN32
	utsname tName;
	if ( !uname ( &tName ) )
	{
		sOsName = tName.sysname;
		sMachine = tName.machine;
	}
#endif

	const char * szDaemonUrl = getenv ( "DAEMON_URL" );

	tLabels.Add ( "os_name", sOsName.cstr() );
	tLabels.Add ( "os_release_name", ReadOsRelease ( "name" ).cstr() );
	tLabels.Add ( "os_release_version", ReadOsRelease ( "version" ).cstr() );
	tLabels.Add ( "machine_type", sMachine.cstr() );
	tLabels.Add ( "machine_id", GetTelemetryMachineId ( sOsName.cstr() ).cstr() );
	tLabels.Add ( "dockerized", GetDockerized() );
	tLabels.Add ( "official_docker", szDaemonUrl && strstr ( szDaemonUrl, "manticore" ) );
}

// "1.2.3 hash@date (columnar 4.5.6 ...) (knn ...)" gives manticore_version, columnar_version, knn_version
void AddVersionLabels ( TelemetryLabels_c & tLabels )
{
	StrVec_t dParts;
	sphSplit ( dParts, szStatusVersion(), "()" );
	ARRAY_FOREACH ( i, dParts )
	{
		CSphString sPart = dParts[i];
		sPart.Trim();
		if ( !i )
		{
			tLabels.Add ( "manticore_version", sPart.cstr() );
			continue;
		}

		const char * szSpace = strchr ( sPart.scstr(), ' ' );
		if ( !szSpace )
			continue;

		CSphString sComponent = sPart.SubString ( 0, int ( szSpace-sPart.cstr() ) );
		sComponent.ToLower();
		tLabels.Add ( SphSprintf ( "%s_version", sComponent.cstr() ).cstr(), szSpace+1 );
	}
}

void AddSettingsLabels ( TelemetryLabels_c & tLabels )
{
	tLabels.Add ( "manticore_mode", IsConfigless() ? "rt" : "plain" );
	tLabels.Add ( "manticore_binlog_enabled", Binlog::IsActive() );
	tLabels.Add ( "manticore_auto_optimize_enabled", AutoOptimizeCutoffMultiplier()!=0 );
	tLabels.Add ( "manticore_secondary_indexes_enabled", GetSecondaryIndexDefault()!=SIDefault_e::DISABLED );
	tLabels.Add ( "manticore_pseudo_sharding_enabled", GetPseudoSharding() );
	tLabels.Add ( "manticore_accurate_aggregation_enabled", GetAccurateAggregationDefault() );
	tLabels.Add ( "manticore_query_log_format", LogFormat()==LOG_FORMAT::_PLAIN ? "plain" : "sphinxql" );
	tLabels.Add ( "manticore_distinct_precision_threshold", SphSprintf ( "%d", GetDistinctThreshDefault() ).cstr() );
	tLabels.Add ( "manticore_max_allowed_packet", SphSprintf ( "%d", g_iMaxPacketSize ).cstr() );
}

void CountTableFields ( TelemetryCounters_t & hMetrics, const CSphSchema & tSchema, const char * szTableType )
{
	VectorLike dFields ( "", 0 );
	DescribeLocalSchema ( dFields, tSchema, false );

	const int iColumns = dFields.Header().GetLength();
	for ( int i=0; i<dFields.GetLength(); i+=iColumns )
	{
		hMetrics.AddUnique ( SphSprintf ( "%s_field_%s_count", szTableType, dFields[i+1].cstr() ) ) += 1;
		if ( strstr ( dFields[i+2].scstr(), "columnar" ) )
			hMetrics.AddUnique ( "columnar_field_count" ) += 1;
	}
}

void CollectTableCounters ( TelemetryCounters_t & hMetrics )
{
	auto fnCount = [&hMetrics] ( const CSphString & sName, const char * szType )
	{
		if ( !sName.Begins ( "system." ) )
			hMetrics.AddUnique ( SphSprintf ( "table_%s_count", szType ) ) += 1;
	};

	ServedSnap_t hLocals = g_pLocalIndexes->GetHash();
	for ( const auto & tIt : *hLocals )
	{
		if ( !tIt.second )
			continue;

		const char * szType = szIndexType ( tIt.second->m_eType );
		fnCount ( tIt.first, szType );
		if ( !tIt.first.Begins ( "system." ) && ServedDesc_t::IsMutable ( tIt.second ) )
			CountTableFields ( hMetrics, RIdx_c ( tIt.second )->GetMatchSchema(), szType );
	}

	auto pDistSnapshot = g_pDistIndexes->GetHash();
	for ( const auto & tIt : *pDistSnapshot )
		fnCount ( tIt.first, szIndexType ( tIt.second->GetType() ) );
}

void CollectStatusCounters ( TelemetryCounters_t & hMetrics )
{
	VectorLike dStatus;
	BuildStatus ( dStatus );
	for ( int i=0; i<dStatus.GetLength(); i+=2 )
	{
		const CSphString & sName = dStatus[i];
		if ( sName=="cluster_name" )
			hMetrics.AddUnique ( "cluster_count" ) += 1;
		else if ( sName.Begins ( "command_" ) || sName=="uptime" || sName=="workers_total" )
			hMetrics.AddUnique ( sName ) = atoll ( dStatus[i+1].scstr() );
	}
}

int64_t GetDirSize ( const CSphString & sDir )
{
	int64_t iSize = 0;
	for ( const CSphString & sEntry : FindFiles ( SphSprintf ( "%s*", sDir.cstr() ).cstr(), true ) )
	{
		if ( sEntry.Ends ( "/" ) )
			iSize += GetDirSize ( sEntry );
		else
			iSize += Max ( sphGetFileSize ( sEntry ), (int64_t)0 );
	}
	return iSize;
}

class Telemetry_c
{
public:
	// runs in a task which has only one runner, so no locking
	void Send()
	{
		TelemetryCounters_t hMetrics;
		if ( m_bFirst )
		{
			hMetrics.AddUnique ( "invocation" ) = 1;
			if ( ReadCrashLog().m_bCrashedBeforeStart )
				hMetrics.AddUnique ( "crash" ) = 1;
			m_bFirst = false;
		}

		CollectStatusCounters ( hMetrics );
		CollectTableCounters ( hMetrics );
		AddRates ( hMetrics );
		AddVolume ( hMetrics );

		Post ( Render ( hMetrics ) );
	}

private:
	bool				m_bFirst = true;
	bool				m_bCollectVolume = true;
	TelemetryCounters_t	m_hPrevious;
	int64_t				m_tmPrevious = 0;

	// commands per second since the previous send, multiplied by 1000
	void AddRates ( TelemetryCounters_t & hMetrics )
	{
		const int64_t tmNow = sphMicroTimer();
		TelemetryCounters_t hCommands, hRates;
		for ( const auto & tMetric : hMetrics )
		{
			if ( !tMetric.first.Begins ( "command_" ) )
				continue;

			hCommands.Add ( tMetric.second, tMetric.first );
			const int64_t * pPrevious = m_hPrevious ( tMetric.first );
			if ( pPrevious )
				hRates.Add ( (int64_t)( 1000.0 * ( tMetric.second-*pPrevious ) * 1000000 / ( tmNow-m_tmPrevious ) ), SphSprintf ( "%s_rps", tMetric.first.cstr() ) );
		}

		for ( const auto & tRate : hRates )
			hMetrics.Add ( tRate.second, tRate.first );

		m_hPrevious = std::move ( hCommands );
		m_tmPrevious = tmNow;
	}

	// size of the files of the tables, only known in RT mode
	void AddVolume ( TelemetryCounters_t & hMetrics )
	{
		if ( !m_bCollectVolume || !IsConfigless() )
			return;

		const int64_t tmStart = sphMicroTimer();
		int64_t iSize = 0;
		ServedSnap_t hLocals = g_pLocalIndexes->GetHash();
		for ( const auto & tIt : *hLocals )
			if ( tIt.second )
				iSize += GetDirSize ( GetPathOnly ( tIt.second->m_sIndexPath ) );

		const int64_t tmSpent = sphMicroTimer()-tmStart;
		m_bCollectVolume = tmSpent<=TELEMETRY_VOLUME_LIMIT_US;
		hMetrics.AddUnique ( "volume_size_bytes" ) = iSize;
		hMetrics.AddUnique ( "volume_size_time_ms" ) = tmSpent / 1000;
	}

	// the text of OpenMetrics, one counter per name
	static CSphString Render ( const TelemetryCounters_t & hMetrics )
	{
		TelemetryLabels_c tLabels;
		tLabels.Add ( "collector", "buddy" ); // the receiving side groups by it, so it stays
		AddHostLabels ( tLabels );
		AddVersionLabels ( tLabels );
		AddSettingsLabels ( tLabels );

		StringBuilder_c sBody;
		for ( const auto & tMetric : hMetrics )
		{
			const char * szName = tMetric.first.cstr();
			sBody.Appendf ( "# TYPE %s counter\n%s_total", szName, szName );
			sBody << "{" << tLabels.cstr() << "}";
			sBody.Appendf ( " %lld.000000\n", (long long)tMetric.second );
		}
		return sBody.cstr();
	}

	static void Post ( const CSphString & sBody )
	{
		sphLogDebugv ( "telemetry: %s", sBody.cstr() );

		CSphVector<BYTE> dGzipped;
		if ( !IsCurlAvailable() || !GzipCompress ( S2B ( FromStr ( sBody ) ), dGzipped ) )
			return;

		StrVec_t dHeaders;
		dHeaders.Add ( "Content-Encoding: gzip" );
		dHeaders.Add ( "Content-Type: text/plain" );
		// the result is not checked: a lost batch is not sent again
		PostUrl ( TELEMETRY_URL, { (const char *)dGzipped.Begin(), dGzipped.GetLength() }, dHeaders, TELEMETRY_SEND_TIMEOUT_S );
	}
};

void ScheduleTelemetry ( std::shared_ptr<Telemetry_c> pTelemetry, int64_t tmDelayUS )
{
	static int iTask = TaskManager::RegisterGlobal ( "Telemetry", 1 );
	if ( sphInterrupted() )
		return;

	TaskManager::ScheduleJob ( iTask, sphMicroTimer()+tmDelayUS, [pTelemetry]
	{
		auto pDesc = PublishSystemInfo ( "TELEMETRY" );
		// Buddy sends the same data, a node must not be counted twice
		if ( !HasBuddy() )
			pTelemetry->Send();
		ScheduleTelemetry ( pTelemetry, TELEMETRY_PERIOD_US );
	});
}

} // namespace


void StartTelemetry()
{
	ScheduleTelemetry ( std::make_shared<Telemetry_c>(), TELEMETRY_FIRST_DELAY_US );
}
