//
// Copyright (c) 2021-2026, Manticore Software LTD (https://manticoresearch.com)
// All rights reserved
//
// This program is free software; you can redistribute it and/or modify
// it under the terms of the GNU General Public License. You should have
// received a copy of the GPL license along with this program; if you
// did not, you can find it at http://www.gnu.org/
//

#pragma once

#include <cstdint>
#include <memory>
#include "timeout_queue.h"
#include "threadutils.h"

namespace sph
{
	/// we use useconds for timestamps, however sleep obey mseconds. Interval less than granularity should be considered as 0, timestamps inside granularity should be considered as equal
	constexpr int64_t TICKS_GRANULARITY = 1000ll;

	inline bool TimeExceeded ( int64_t iTimestampUS, int64_t iPivotUS, int64_t GRANULARITY=TICKS_GRANULARITY ) noexcept
	{
		assert ( iPivotUS > 0 );
		return ( iTimestampUS - GRANULARITY ) < iPivotUS;
	}

	/// call sphMicroTime, track value and return it
	[[nodiscard]] int64_t MicroTimer() noexcept;

	/// return last tracked value of MicroTimer (don't call sphMicroTime)
	[[nodiscard]] int64_t LastTimestamp() noexcept;

	/// returns true if provided timestamp is already reached or not
	/// it IMPLIES timer is engaged to given limit timestamp.
	/// non-engaged timer doesn't tick and may infinitely return false.
	[[nodiscard]] bool TimeExceeded ( int64_t iTimestampUS ) noexcept;

	/// should be called on shutdown
	void ShutdownMiniTimer();

	/// statistic - reveal engaged timers
	struct ScheduleInfo_t
	{
		int64_t m_iTimeoutStamp;
		CSphString m_sTask;
	};

	CSphVector<ScheduleInfo_t> GetSchedInfo();
}

/// RAII timer thread ticker.
class MiniTimer_c final : public EnqueuedTimeout_t, public ISphNoncopyable
{
	friend class TinyTimer_c;
	const char*			m_szName;
	Threads::Handler	m_fnOnTimer;	// notice, will be called from naked thread, not coroutine ctx!

public:

	// name is used to display engaged timer in 'debug sched', or 'select ... from @@system.sched'
	// fnOnTimer callback is optional, that is ok to work without it, and just check TimeExceeded() periodically.
	explicit MiniTimer_c ( const char* szName = "mini-timer", Threads::Handler&& fnOnTimer=nullptr )
		: m_szName ( szName )
		, m_fnOnTimer { std::move ( fnOnTimer ) }
	{}

	void SetHandler ( Threads::Handler&& fnOnTimer = nullptr ) noexcept;

	/// on period<=0 does nothing, returns 0. On positive - engage tick after given period; returns timestamp where it should tick.
	int64_t Engage ( int64_t iTimePeriodMS ) noexcept;
	int64_t Engage ( int64_t iTimePeriodMS, Threads::Handler&& fnOnTimer ) noexcept; // fnOnTimer may be set here alternatively to be set in ctr

	/// engage to be kicked at absolute time (in microseconds)
	void EngageAt ( int64_t iTimeStampUS ) noexcept;
	void EngageAt ( int64_t iTimeStampUS, Threads::Handler&& fnOnTimer ) noexcept; // fnOnTimer may be set here alternatively to be set in ctr

	void 	UnEngage() noexcept;

	// dtr calls UnEngage(), so it is safe to delete engaged timer
	~MiniTimer_c();
};

/// Timer whose callback may touch its owner. The timer thread copies a due callback and calls it out of its lock,
/// so UnEngage() can't stop a callback that is already popped, and the owner may be gone when it runs.
/// Here the callback runs under a guard shared with the timer: Cancel() waits for a running callback, and no callback
/// runs after it returns. The callback must not call Cancel() or SetHandler() of its own timer.
class GuardedTimer_c final : public ISphNoncopyable
{
	struct Guard_t
	{
		CSphMutex m_tLock;
		Threads::Handler m_fnOnTimer GUARDED_BY ( m_tLock );
		bool m_bCancelled GUARDED_BY ( m_tLock ) = false;

		void Fire() noexcept;
	};

	std::shared_ptr<Guard_t> m_pGuard;
	MiniTimer_c m_tTimer;

public:
	explicit GuardedTimer_c ( const char* szName = "mini-timer" );
	~GuardedTimer_c();

	void SetHandler ( Threads::Handler&& fnOnTimer ) noexcept;
	void EngageAt ( int64_t iTimeStampUS ) noexcept { m_tTimer.EngageAt ( iTimeStampUS ); }

	/// stop for good: waits for a running callback; after it returns no callback runs. Call it first in the owner's dtr
	void Cancel() noexcept;
};