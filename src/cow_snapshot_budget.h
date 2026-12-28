// Copyright (c) 2026, Manticore Software LTD (https://manticoresearch.com)
// This program is free software; you can redistribute it and/or modify
// it under the terms of the GNU General Public License.
#pragma once

#include <atomic>
#include <cassert>
#include <cstdint>
#include <limits>
#include <memory>
#include <utility>

// A quota on reservations, not an allocator or a process RSS limit.
// All leases own their counters: a snapshot can outlive its table.
class CowSnapshotQuota_c
{
public:
	explicit CowSnapshotQuota_c ( int64_t iLimit )
		: m_iLimit ( iLimit>0 ? iLimit : std::numeric_limits<int64_t>::max() )
	{}

	int64_t Limit() const noexcept { return m_iLimit; }
	int64_t Bytes() const noexcept { return m_iBytes.load(std::memory_order_relaxed); }

	bool TryReserve ( int64_t iBytes ) noexcept
	{
		assert(iBytes>=0);
		if ( iBytes<0 || iBytes>m_iLimit )
			return false;
		auto iUsed = Bytes();
		while ( iUsed<=m_iLimit-iBytes )
			if ( m_iBytes.compare_exchange_weak(iUsed,iUsed+iBytes,std::memory_order_relaxed) )
				return true;
		return false;
	}

	void Release ( int64_t iBytes ) noexcept
	{
		[[maybe_unused]] auto iOld = m_iBytes.fetch_sub(iBytes,std::memory_order_relaxed);
		assert(iOld>=iBytes && iBytes>=0);
	}

private:
	const int64_t m_iLimit;
	std::atomic<int64_t> m_iBytes {0};
};

// Charge once per admitted snapshot, not per alias/copy of the lease.
// Deliberately double-charge overlapping snapshots, since sharing is not
// guaranteed to persist across publications. A failed global reservation
// rolls back the table reservation before returning.
class CowSnapshotReservation_c
{
public:
	static std::shared_ptr<const CowSnapshotReservation_c> TryAcquire (
		const std::shared_ptr<CowSnapshotQuota_c> & pLocal,
		const std::shared_ptr<CowSnapshotQuota_c> & pGlobal, int64_t iBytes )
	{
		auto pLease = std::make_shared<CowSnapshotReservation_c>();
		if ( !pLocal->TryReserve(iBytes) )
			return {};
		if ( !pGlobal->TryReserve(iBytes) )
		{
			pLocal->Release(iBytes);
			return {};
		}
		pLease->m_pLocal = pLocal;
		pLease->m_pGlobal = pGlobal;
		pLease->m_iBytes = iBytes;
		return pLease;
	}

	CowSnapshotReservation_c() = default;
	CowSnapshotReservation_c ( const CowSnapshotReservation_c & ) = delete;
	CowSnapshotReservation_c & operator= ( const CowSnapshotReservation_c & ) = delete;
	~CowSnapshotReservation_c()
	{
		if ( m_pLocal )
		{
			m_pLocal->Release(m_iBytes);
			m_pGlobal->Release(m_iBytes);
		}
	}

private:
	std::shared_ptr<CowSnapshotQuota_c> m_pLocal, m_pGlobal;
	int64_t m_iBytes = 0;
};
