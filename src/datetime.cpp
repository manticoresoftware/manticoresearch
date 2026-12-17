//
// Copyright (c) 2024-2026, Manticore Software LTD (https://manticoresearch.com)
// All rights reserved
//
// This program is free software; you can redistribute it and/or modify
// it under the terms of the GNU General Public License. You should have
// received a copy of the GPL license along with this program; if you
// did not, you can find it at http://www.gnu.org/
//

#include "datetime.h"
#include "fileutils.h"

#include "cctz/time_zone.h"
#include <stdlib.h>

static bool g_bIntialized = false;
static bool g_bTimeZoneUTC = false;
static bool g_bTimeZoneSet = false;
static cctz::time_zone g_hTimeZone, g_hTimeZoneLocal, g_hTimeZoneUTC;


static void CheckForUTC()
{
	g_bTimeZoneUTC = !strcasecmp ( g_hTimeZone.name().c_str(), "UTC" );
}

#if !_WIN32
static CSphString DetermineLocalTimeZoneName ( CSphString & sWarning )
{
	CSphString sPrefix = "Error resolving local time zone from";
	CSphString sTimeZoneFile = "/etc/localtime";
	const char * szTZDefault = getenv("TZDEFAULT");
	if ( szTZDefault )
		sTimeZoneFile = szTZDefault;

	const char * szTZ = getenv("TZ");
	if ( szTZ )
	{
		sPrefix.SetSprintf ( "%s TZ='%s'", sPrefix.cstr(), szTZ );

		if ( *szTZ==':' )
			++szTZ;

		if ( *szTZ )
			sTimeZoneFile = szTZ;
	}
	else
		sPrefix.SetSprintf ( "%s '%s'", sPrefix.cstr(), sTimeZoneFile.cstr() );

	CSphString sTimeZoneDir = "/usr/share/zoneinfo/";
	const char * szTZDIR = getenv("TZDIR");
	if ( szTZDIR )
	{
		sPrefix.SetSprintf ( "%s and TZDIR='%s'", sPrefix.cstr(), szTZDIR );
		sTimeZoneDir = szTZDIR;
	}
	else
		sPrefix.SetSprintf ( "%s and time zone dir '%s'", sPrefix.cstr(), sTimeZoneDir.cstr() );

	if ( !sTimeZoneDir.Ends("/") )
		sTimeZoneDir.SetSprintf ( "%s/", sTimeZoneDir.cstr() );

	CSphString sTimeZonePath;
	if ( IsPathAbsolute(sTimeZoneFile) )
		sTimeZonePath = sTimeZoneFile;
	else
		sTimeZonePath.SetSprintf ( "%s%s", sTimeZoneDir.cstr(), sTimeZoneFile.cstr() );

	bool bExists = false, bSymlink = false;
	std::tie ( bExists, bSymlink ) = IsSymlink(sTimeZonePath);
	if ( !bExists )
	{
		sWarning = sPrefix;
		return "UTC";
	}

	if ( bSymlink )
	{
		CSphString sResolved;
		if ( !ResolveSymlink ( sTimeZonePath, sResolved ) )
		{
			sWarning = sPrefix;
			return "UTC";
		}

		sTimeZonePath = sResolved;
	}

	sTimeZonePath = RealPath(sTimeZonePath);
	if ( !sphFileExists(sTimeZonePath) )
	{
		sWarning = sPrefix;
		return "UTC";
	}

	if ( sTimeZonePath.Begins ( sTimeZoneDir.cstr() ) )
		return sTimeZonePath.SubString ( sTimeZoneDir.Length(), sTimeZonePath.Length()-sTimeZoneDir.Length() );

	sWarning = sPrefix;
	return "UTC";
}


static CSphString FixupZoneName ( const CSphString & sName )
{
	if ( sName=="Etc/UTC" )
		return "UTC";

	return sName;
}
#endif

static void SetTimeZoneLocal ( StrVec_t & dWarnings )
{
	CSphString sDirName;
	sDirName.SetSprintf ( "%s/tzdata", GET_FULL_SHARE_DIR() );

#if _WIN32
	_putenv_s ( "TZDIR", sDirName.cstr() );

	// use cctz's internal local time zone code
	g_hTimeZoneLocal = cctz::local_time_zone();
#else
	CSphString sWarning;
	CSphString sZone = DetermineLocalTimeZoneName(sWarning);
	if ( !sWarning.IsEmpty() )
		dWarnings.Add(sWarning);

	sZone = FixupZoneName(sZone);

	setenv ( "TZDIR", sDirName.cstr(), 1 );

	if ( !cctz::load_time_zone ( sZone.cstr(), &g_hTimeZoneLocal ) )
	{
		sWarning.SetSprintf ( "Unable to load local time zone '%s' from '%s' dir", sZone.cstr(), sDirName.cstr() );
		dWarnings.Add(sWarning);
		g_hTimeZoneLocal = g_hTimeZoneUTC;
	}
#endif

	g_hTimeZone = g_hTimeZoneLocal;
	CheckForUTC();
}


void InitTimeZones ( StrVec_t & dWarnings )
{
	cctz::load_time_zone ( "UTC", &g_hTimeZoneUTC );
	SetTimeZoneLocal ( dWarnings );
	g_bIntialized = true;
}


bool LoadTimeZone ( const char * szTZ, cctz::time_zone & tTZ, CSphString & sError )
{
	if ( !cctz::load_time_zone ( szTZ, &tTZ ) )
	{
		sError.SetSprintf ( "Unable to set time zone '%s'", szTZ );
		return false;
	}

	return true;
}


bool SetTimeZone ( const char * szTZ, CSphString & sError )
{
	if ( !LoadTimeZone ( szTZ, g_hTimeZone, sError ) )
		return false;

	g_bTimeZoneSet = !g_hTimeZone.name().empty() && strcasecmp ( g_hTimeZone.name().c_str(), "UTC" );

	CheckForUTC();
	return true;
}


bool IsTimeZoneSet()
{
	return g_bTimeZoneSet;
}


CSphString GetTimeZoneName()
{
	if ( !g_bIntialized )
		return "";

	return g_hTimeZone.name().c_str();
}


CSphString GetLocalTimeZoneName()
{
	if ( !g_bIntialized )
		return "";

	return g_hTimeZoneLocal.name().c_str();
}


cctz::civil_second ConvertTime ( time_t tTime )
{
	return cctz::convert ( std::chrono::system_clock::from_time_t(tTime), g_hTimeZone );
}


cctz::civil_second ConvertTime ( time_t tTime, const cctz::time_zone & tTZ )
{
	return cctz::convert ( std::chrono::system_clock::from_time_t(tTime), tTZ );
}


cctz::civil_second ConvertTimeLocal ( time_t tTime )
{
	return cctz::convert ( std::chrono::system_clock::from_time_t(tTime), g_hTimeZoneLocal );
}


cctz::civil_second ConvertTimeUTC ( time_t tTime )
{
	return cctz::convert ( std::chrono::system_clock::from_time_t(tTime), g_hTimeZoneUTC );
}


time_t ConvertTime ( const cctz::civil_second & tCS )
{
	return std::chrono::system_clock::to_time_t ( cctz::convert ( tCS, g_hTimeZone ) );
}


time_t ConvertTime ( const cctz::civil_second & tCS, const cctz::time_zone & tTZ )
{
	return std::chrono::system_clock::to_time_t ( cctz::convert ( tCS, tTZ ) );
}


time_t PackLocalTimeAsUTC ( time_t tTime )
{
	if ( g_bTimeZoneUTC )
		return tTime;

	// convert time to local timezone
	auto tSec = cctz::convert ( std::chrono::system_clock::from_time_t(tTime), g_hTimeZone );

	// interpret it as absolute UTC time
	return cctz::convert ( tSec, g_hTimeZoneUTC ).time_since_epoch().count();
}


int GetWeekDay ( const cctz::civil_second & tTime, bool bSundayFirst )
{
	if ( !bSundayFirst )
		return (int)cctz::get_weekday(tTime) + 1;

	// make sunday #1
	int iWeekDay = (int)cctz::get_weekday(tTime) + 2;
	if ( iWeekDay==8 )
		return 1;

	return iWeekDay;
}


int GetYearDay ( const cctz::civil_second & tTime )
{
	return (int)cctz::get_yearday(tTime);
}


int GetQuarter ( const cctz::civil_second & tTime )
{
	return ( ( tTime.month() - 1 ) / 3 ) + 1;
}


cctz::civil_second AddMonths ( const cctz::civil_second & tTime, int64_t iMonths )
{
	const auto tMonth = cctz::civil_month(tTime) + iMonths;
	const int iLastDay = ( cctz::civil_day ( tMonth + 1 ) - 1 ).day();
	return cctz::civil_second ( tMonth.year(), tMonth.month(), Min ( tTime.day(), iLastDay ), tTime.hour(), tTime.minute(), tTime.second() );
}


static FORCE_INLINE bool IsLeapYear ( int iYear )
{
	return ( iYear & 3 ) == 0 && ( iYear % 100 != 0 || iYear % 400 == 0 );
}


bool IsLeapYear ( const cctz::civil_second & tTime )
{
	return IsLeapYear ( tTime.year() );
}


int	CalcNumYearDays ( const cctz::civil_second & tTime )
{
	return IsLeapYear(tTime) ? 366 : 365;
}


CSphString FormatTime ( time_t tTime, const char * szFmt )
{
	std::string sRes = cctz::format ( szFmt, std::chrono::system_clock::from_time_t(tTime), g_hTimeZone );
	return sRes.c_str();
}


CSphString FormatTime ( time_t tTime, const char * szFmt, const cctz::time_zone & tTZ )
{
	std::string sRes = cctz::format ( szFmt, std::chrono::system_clock::from_time_t(tTime), tTZ );
	return sRes.c_str();
}


int CalcYearMonth ( const cctz::civil_second & tTime )
{
	return tTime.year()*100 + tTime.month();
}


int CalcYearMonthDay ( const cctz::civil_second & tTime )
{
	return tTime.year()*10000 + tTime.month()*100 + tTime.day();
}


int CalcYearWeek ( const cctz::civil_second & tTime )
{
	int iPrevSunday = GetYearDay(tTime) - GetWeekDay ( tTime, true ) + 1;
	int iYear = tTime.year();
	if ( iPrevSunday<=0 ) // check if we crossed year boundary
	{
		// adjust day and year
		iPrevSunday += 365;
		iYear--;

		if ( IsLeapYear(iYear) )
			iPrevSunday++;
	}
	return iYear*1000 + iPrevSunday;
}


static int CalcDayNumber ( const cctz::civil_day & tTime )
{
	cctz::civil_day tFirstDay;
	return tTime - tFirstDay;
}


enum WeekFlags_e : uint32_t
{
	WEEK_FLAG_MONDAY_FIRST = 1,
	WEEK_FLAG_YEAR = 2,
	WEEK_FLAG_FIRST_WEEKDAY = 4
};


static uint32_t FixupWeekFlags ( uint32_t uFlags )
{
	uFlags &= 7;
	if ( !( uFlags & WEEK_FLAG_MONDAY_FIRST ) )
		uFlags ^= WEEK_FLAG_FIRST_WEEKDAY;

	return uFlags;
}


int CalcWeekNumber ( const cctz::civil_second & tTime, uint32_t uFlags )
{
	uFlags = FixupWeekFlags(uFlags);
	bool bStartsWithMonday = uFlags & WEEK_FLAG_MONDAY_FIRST;
	bool bWeekOfYear = uFlags & WEEK_FLAG_YEAR;
	bool bFirstWeekDay = uFlags & WEEK_FLAG_FIRST_WEEKDAY;

	cctz::civil_day tFirstDayOfYear ( tTime.year(), 1, 1 );
	int iNumDays = CalcDayNumber( cctz::civil_day(tTime) );
	int iNumDaysFirst = CalcDayNumber(tFirstDayOfYear);

	int iWeekday = GetWeekDay ( tFirstDayOfYear, !bStartsWithMonday ) - 1;
	int iYear = tTime.year();

	if ( tTime.month()==1 && tTime.day()<=7-iWeekday )
	{
		if ( !bWeekOfYear && ( ( bFirstWeekDay && iWeekday!=0) || (!bFirstWeekDay && iWeekday >= 4) ) )
			return 0;

		bWeekOfYear = true;
		iYear--;
		int iDays = CalcNumYearDays ( cctz::civil_year(iYear) );
		iNumDaysFirst -= iDays;
		iWeekday = ( iWeekday + 53*7 - iDays ) % 7;
	}

	int iDays = 0;
	if ( (bFirstWeekDay && iWeekday != 0) || (!bFirstWeekDay && iWeekday >= 4) )
		iDays = iNumDays - ( iNumDaysFirst + ( 7 - iWeekday ) );
	else
		iDays = iNumDays - ( iNumDaysFirst - iWeekday );

	if ( bWeekOfYear && iDays>=52*7 )
	{
		iWeekday = ( iWeekday + CalcNumYearDays ( cctz::civil_year(iYear) ) ) % 7;
		if ( ( !bFirstWeekDay && iWeekday < 4 ) || ( bFirstWeekDay && !iWeekday ) )
			return 1;
	}

	return iDays/7 + 1;
}


bool ParseAsLocalTime ( const char * szFmt, const CSphString & sTime, time_t & tRes )
{
	std::chrono::time_point<std::chrono::system_clock, std::chrono::seconds> tTP;
	if ( !cctz::parse ( szFmt, sTime.cstr(), g_hTimeZone, &tTP ) )
		return false;

	tRes = tTP.time_since_epoch().count();
	return true;
}
