//
// Copyright (c) 2017-2026, Manticore Software LTD (https://manticoresearch.com)
// Copyright (c) 2001-2016, Andrew Aksyonoff
// Copyright (c) 2008-2016, Sphinx Technologies Inc
// All rights reserved
//
// This program is free software; you can redistribute it and/or modify
// it under the terms of the GNU General Public License. You should have
// received a copy of the GPL license along with this program; if you
// did not, you can find it at http://www.gnu.org/
//
#include "taskflushmutable.h"
#include "searchdtask.h"
#include "task_info.h"
#include "searchdaemon.h"

int64_t& FlushPeriodUs()
{
	/// config searchd.rt_flush_period
	static int64_t iRtFlushPeriodUs = DEFAULT_FLUSH_PERIOD; // default period is 10 hours
	return iRtFlushPeriodUs;
}

void SetRtFlushPeriod ( int64_t iPeriod )
{
	FlushPeriodUs() = iPeriod;
}

namespace
{
std::atomic<bool> g_bFlushDisabled { false };

void FlushMutable ( const CSphString& sName );

TaskID RtFlushTask()
{
	static TaskID iRtFlushTask = TaskManager::RegisterGlobal ( RtIndex_i::szPeriodicFlush );
	return iRtFlushTask;
}

// the timer belongs to the table, so a dropped table takes it away; the job finds the table by name
void EngageFlush ( RtIndex_i& tTable, const CSphString& sName, int64_t iTimeStampUS )
{
	TaskID iTask = RtFlushTask();
	tTable.EngagePeriodicFlush ( iTimeStampUS, [sName, iTask] { TaskManager::StartJob ( iTask, [sName] { FlushMutable ( sName ); } ); } );
}

// flush the table once rt_flush_period passed since its own last save, then engage the timer for the next one
void FlushMutable ( const CSphString& sName )
{
	auto pDesc = PublishSystemInfo ( "FLUSH RT" );
	pDesc->m_dCrashIndex = FromStr ( sName );
	if ( g_bFlushDisabled.load ( std::memory_order_relaxed ) )
		return;

	auto pServed = GetServed ( sName );
	if ( !ServedDesc_t::IsMutable ( pServed ) ) // table went away or is not suitable
		return;

	RIdx_T<RtIndex_i*> pRT { pServed };
	assert ( pRT );

	if ( sph::TimeExceeded ( pRT->GetLastFlushTimestamp() + FlushPeriodUs(), sphMicroTimer() ) )
		pRT->ForceRamFlush ( "periodic" );

	// once more check for disabled - since ForceRamFlush may be long
	if ( g_bFlushDisabled.load ( std::memory_order_relaxed ) )
		return;

	auto iNow = sphMicroTimer();
	auto iNext = pRT->GetLastFlushTimestamp() + FlushPeriodUs();
	if ( iNext<=iNow ) // nothing was saved (nothing to flush, or the save failed)
		iNext = iNow + FlushPeriodUs();
	EngageFlush ( *pRT, sName, iNext );
}
} // namespace

void HookSubscribeMutableFlush ( const CSphString& sName )
{
	if ( g_bFlushDisabled.load ( std::memory_order_relaxed ) )
		return;

	auto pServed = GetServed ( sName );
	if ( !ServedDesc_t::IsMutable ( pServed ) )
		return;

	// only engages the timer of the table, so no lock on the table is needed; pServed keeps the table alive meanwhile
	EngageFlush ( *static_cast<RtIndex_i*> ( UnlockedHazardIdxFromServed ( *pServed ) ), sName, sphMicroTimer() + FlushPeriodUs() );
}

void ShutdownFlushingMutable ()
{
	g_bFlushDisabled.store ( true, std::memory_order_relaxed );
}
