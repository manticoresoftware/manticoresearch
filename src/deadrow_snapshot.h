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
	int64_t Bytes() const noexcept { return m_iBytes.load(std::memory_order_relaxed); }
	void Add ( int64_t iBytes ) noexcept { m_iBytes.fetch_add(iBytes,std::memory_order_relaxed); }

private:
	std::atomic<int64_t> m_iBytes {0};
};

template<typename T>
class DeadRowAllocator_t
{
public:
	using value_type = T;
	DeadRowAllocator_t() = default;
	explicit DeadRowAllocator_t ( std::shared_ptr<DeadRowMemory_c> pMemory ) noexcept : m_pMemory(std::move(pMemory)) {}

	template<typename U>
	DeadRowAllocator_t ( const DeadRowAllocator_t<U> & rhs ) noexcept : m_pMemory(rhs.m_pMemory) {}

	T * allocate ( size_t iCount )
	{
		auto * pData = std::allocator<T>().allocate(iCount);
		if ( m_pMemory )
			m_pMemory->Add(int64_t(iCount*sizeof(T)));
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
};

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
		auto pZero = Allocate<Page_t>();
		auto pZeroDir = Allocate<Directory_t>();
		pZeroDir->m_dPages.fill ( pZero );
		m_dDirs.assign ( (iPages+DIR_PAGES-1)/DIR_PAGES, pZeroDir );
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
		return std::allocate_shared<DeadRowMapVersion_c> ( DeadRowAllocator_t<DeadRowMapVersion_c>(pMemory), uRows, pWords, pMemory );
	}

	std::shared_ptr<DeadRowMapVersion_c> Clone() const
	{
		return std::allocate_shared<DeadRowMapVersion_c> ( DeadRowAllocator_t<DeadRowMapVersion_c>(m_pMemory), *this );
	}

	const std::shared_ptr<DeadRowMemory_c> & Memory() const { return m_pMemory; }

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
	uint32_t m_uRows = 0;
	uint32_t m_uDeads = 0;

	template<typename T, typename... ARGS>
	std::shared_ptr<T> Allocate ( ARGS&&... args )
	{
		return std::allocate_shared<T> ( DeadRowAllocator_t<T>(m_pMemory), std::forward<ARGS>(args)... );
	}

	const Page_t & Page ( size_t iPage ) const
	{
		return *m_dDirs[iPage/DIR_PAGES]->m_dPages[iPage%DIR_PAGES];
	}

	Page_t & WritablePage ( size_t iPage )
	{
		auto & pDir = m_dDirs[iPage/DIR_PAGES];
		if ( pDir.use_count()!=1 )
			pDir = Allocate<Directory_t>(*pDir);
		auto & pPage = pDir->m_dPages[iPage%DIR_PAGES];
		if ( pPage.use_count()!=1 )
			pPage = Allocate<Page_t>(*pPage);
		return *pPage;
	}
};

using DeadRowVersionPtr_t = std::shared_ptr<const DeadRowMapVersion_c>;
