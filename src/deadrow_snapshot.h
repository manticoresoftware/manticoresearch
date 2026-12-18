// Copyright (c) 2026, Manticore Software LTD (https://manticoresearch.com)
// This program is free software; you can redistribute it and/or modify
// it under the terms of the GNU General Public License.
#pragma once

#include "std/ints.h"
#include <algorithm>
#include <atomic>
#include <array>
#include <cassert>
#include <bitset>
#include <cstdint>
#include <memory>
#include <vector>
#include <utility>

// Account allocations, rather than references: sharing a page with ten readers
// costs the same as sharing it with one. The allocator owns the counter, so a
// retired page can safely outlive the table's last published snapshot.
class DeadRowMemory_c
{
public:
	explicit DeadRowMemory_c ( std::shared_ptr<DeadRowMemory_c> pParent={} ) : m_pParent(std::move(pParent)) {}
	int64_t Bytes() const noexcept { return m_iBytes.load(std::memory_order_relaxed); }
	void Add ( int64_t iBytes ) noexcept
	{
		m_iBytes.fetch_add(iBytes,std::memory_order_relaxed);
		if ( m_pParent )
			m_pParent->Add(iBytes);
	}

private:
	std::atomic<int64_t> m_iBytes {0};
	std::shared_ptr<DeadRowMemory_c> m_pParent;
};

template<typename T>
class DeadRowAllocator_t
{
public:
	using value_type = T;
	DeadRowAllocator_t() = default;
	explicit DeadRowAllocator_t ( std::shared_ptr<DeadRowMemory_c> pMemory, std::atomic<int64_t> * pCharge=nullptr ) noexcept : m_pMemory(std::move(pMemory)), m_pCharge(pCharge) {}

	template<typename U>
	DeadRowAllocator_t ( const DeadRowAllocator_t<U> & rhs ) noexcept : m_pMemory(rhs.m_pMemory), m_pCharge(rhs.m_pCharge) {}

	T * allocate ( size_t iCount )
	{
		auto * pData = std::allocator<T>().allocate(iCount);
		const auto iBytes = int64_t(iCount*sizeof(T));
		// The allocation size for each allocate_shared specialization is fixed.
		// Avoid writing a process-wide cache line for every page allocation.
		if ( m_pCharge && !m_pCharge->load(std::memory_order_relaxed) )
			m_pCharge->store(iBytes,std::memory_order_relaxed);
		if ( m_pMemory )
			m_pMemory->Add(iBytes);
		return pData;
	}

	void deallocate ( T * pData, size_t iCount ) noexcept
	{
		std::allocator<T>().deallocate(pData,iCount);
		if ( m_pMemory )
			m_pMemory->Add(-int64_t(iCount*sizeof(T)));
	}

	template<typename U> bool operator== ( const DeadRowAllocator_t<U> & rhs ) const noexcept { return m_pMemory==rhs.m_pMemory; }
	template<typename U> bool operator!= ( const DeadRowAllocator_t<U> & rhs ) const noexcept { return !(*this==rhs); }

private:
	template<typename U> friend class DeadRowAllocator_t;
	std::shared_ptr<DeadRowMemory_c> m_pMemory;
	std::atomic<int64_t> * m_pCharge = nullptr;
};

// Record the actual allocate_shared allocation, including the control block.
// Each specialization always uses the same allocator and object type.
template<typename T> inline std::atomic<int64_t> & DeadRowSharedCharge()
{
	static std::atomic<int64_t> iCharge {0};
	return iCharge;
}

template<typename T, typename... ARGS> std::shared_ptr<T> DeadRowAllocateShared ( const std::shared_ptr<DeadRowMemory_c> & pMemory, ARGS&&... args )
{
	return std::allocate_shared<T> ( DeadRowAllocator_t<T>(pMemory,&DeadRowSharedCharge<T>()), std::forward<ARGS>(args)... );
}

template<typename T> int64_t DeadRowSharedBytes()
{
	return DeadRowSharedCharge<T>().load(std::memory_order_relaxed);
}

// Immutable once published; only the writer's unshared root may be edited.
// The two-level directory avoids cloning thousands of page references for a
// single kill. A batch clones each touched shared directory/page at most once.
class DeadRowMapVersion_c
{
public:
	using Word_t = DWORD;
	static constexpr size_t PAGE_WORDS = 256; // 1 KiB / 8192 rows
	static constexpr size_t DIR_PAGES = 64;

	explicit DeadRowMapVersion_c ( uint32_t uRows, const Word_t * pWords=nullptr, std::shared_ptr<DeadRowMemory_c> pMemory={} )
		: m_pMemory ( std::move(pMemory) )
		, m_dDirs ( DeadRowAllocator_t<std::shared_ptr<Directory_t>>(m_pMemory) )
		, m_uRows ( uRows )
	{
		const size_t iWords = ( uint64_t(uRows)+31 )/32;
		const size_t iPages = (iWords+PAGE_WORDS-1)/PAGE_WORDS;
		m_pZeroPage = Allocate<Page_t>();
		m_pZeroDir = Allocate<Directory_t>();
		m_pZeroDir->m_dPages.fill ( m_pZeroPage );
		m_dDirs.assign ( (iPages+DIR_PAGES-1)/DIR_PAGES, m_pZeroDir );
		if ( !pWords )
			return;

		for ( size_t i=0; i<iPages; ++i )
		{
			const auto iStart = i*PAGE_WORDS;
			const auto iCount = std::min ( PAGE_WORDS, iWords-iStart );
			if ( std::none_of ( pWords+iStart, pWords+iStart+iCount, []( Word_t u ){ return u!=0; } ) )
				continue;
			auto & tPage = WritablePage(i);
			std::copy_n ( pWords+iStart, iCount, tPage.begin() );
			if ( iStart+iCount==iWords && (uRows&31) )
				tPage[iCount-1] &= (Word_t(1)<<(uRows&31))-1;
			for ( size_t j=0; j<iCount; ++j )
				m_uDeads += uint32_t(std::bitset<32>(tPage[j]).count());
		}
	}

	static std::shared_ptr<DeadRowMapVersion_c> Create ( uint32_t uRows, const Word_t * pWords, const std::shared_ptr<DeadRowMemory_c> & pMemory )
	{
		return DeadRowAllocateShared<DeadRowMapVersion_c> ( pMemory, uRows, pWords, pMemory );
	}

	std::shared_ptr<DeadRowMapVersion_c> Clone() const
	{
		return DeadRowAllocateShared<DeadRowMapVersion_c> ( m_pMemory, *this );
	}

	const std::shared_ptr<DeadRowMemory_c> & Memory() const { return m_pMemory; }

	// Called under the owning bitmap's lock before publishing a snapshot.
	// A published root keeps its ID until privately mutated; IDs do not pin
	// bitmap allocations in the query cache.
	void PublishCacheVersion()
	{
		if ( !m_uCacheVersion )
		{
			static std::atomic<uint64_t> uNext {1};
			m_uCacheVersion = uNext.fetch_add ( 1, std::memory_order_relaxed );
		}
	}

	uint64_t CacheVersion() const { assert(m_uCacheVersion); return m_uCacheVersion; }

	// Current reachable allocations, in O(1), for a tracked Create/Clone root.
	// Nonzero pages/directories occur only once in a root; the two shared
	// zero nodes remain owned by all its descendants.
	int64_t LiveBytes() const
	{
		return DeadRowSharedBytes<DeadRowMapVersion_c>()
			+ int64_t(m_dDirs.capacity()*sizeof(std::shared_ptr<Directory_t>))
			+ int64_t(m_iDirtyDirs+1)*DeadRowSharedBytes<Directory_t>()
			+ int64_t(m_iDirtyPages+1)*DeadRowSharedBytes<Page_t>();
	}

	bool IsSet ( uint32_t uRow ) const
	{
		if ( !m_uDeads || uRow>=m_uRows )
			return false;
		const size_t iWord = uRow>>5;
		return ( Page(iWord/PAGE_WORDS)[iWord%PAGE_WORDS] & (Word_t(1)<<(uRow&31)) )!=0;
	}

	bool Set ( uint32_t uRow )
	{
		if ( uRow>=m_uRows || IsSet(uRow) )
			return false;
		const size_t iWord = uRow>>5;
		WritablePage(iWord/PAGE_WORDS)[iWord%PAGE_WORDS] |= Word_t(1)<<(uRow&31);
		++m_uDeads;
		m_uCacheVersion = 0;
		return true;
	}

	bool HasDead() const { return m_uDeads!=0; }
	uint32_t GetNumDeads() const { return m_uDeads; }
	uint32_t GetNumAlive() const { return m_uRows-m_uDeads; }

	// A contiguous span starting at a word offset, for the existing SIMD mask.
	const Word_t * WordsAt ( size_t iWord, size_t & iAvailable ) const
	{
		const auto iOffset = iWord%PAGE_WORDS;
		iAvailable = PAGE_WORDS-iOffset;
		return Page(iWord/PAGE_WORDS).data()+iOffset;
	}

private:
	using Page_t = std::array<Word_t,PAGE_WORDS>;
	struct Directory_t { std::array<std::shared_ptr<Page_t>,DIR_PAGES> m_dPages; };
	std::shared_ptr<DeadRowMemory_c> m_pMemory;
	std::vector<std::shared_ptr<Directory_t>,DeadRowAllocator_t<std::shared_ptr<Directory_t>>> m_dDirs;
	std::shared_ptr<Page_t> m_pZeroPage;
	std::shared_ptr<Directory_t> m_pZeroDir;
	size_t m_iDirtyDirs = 0;
	size_t m_iDirtyPages = 0;
	uint32_t m_uRows = 0;
	uint32_t m_uDeads = 0;
	uint64_t m_uCacheVersion = 0;

	template<typename T, typename... ARGS>
	std::shared_ptr<T> Allocate ( ARGS&&... args )
	{
		return DeadRowAllocateShared<T> ( m_pMemory, std::forward<ARGS>(args)... );
	}

	const Page_t & Page ( size_t iPage ) const
	{
		return *m_dDirs[iPage/DIR_PAGES]->m_dPages[iPage%DIR_PAGES];
	}

	Page_t & WritablePage ( size_t iPage )
	{
		auto & pDir = m_dDirs[iPage/DIR_PAGES];
		if ( pDir==m_pZeroDir )
			++m_iDirtyDirs;
		if ( pDir.use_count()!=1 )
			pDir = Allocate<Directory_t>(*pDir);
		auto & pPage = pDir->m_dPages[iPage%DIR_PAGES];
		if ( pPage==m_pZeroPage )
			++m_iDirtyPages;
		if ( pPage.use_count()!=1 )
			pPage = Allocate<Page_t>(*pPage);
		return *pPage;
	}
};

using DeadRowVersionPtr_t = std::shared_ptr<const DeadRowMapVersion_c>;
