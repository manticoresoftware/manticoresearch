// Copyright (c) 2026, Manticore Software LTD (https://manticoresearch.com)
// This program is free software; you can redistribute it and/or modify
// it under the terms of the GNU General Public License.
#pragma once

#include "std/ints.h"
#include <algorithm>
#include <array>
#include <cassert>
#include <bitset>
#include <cstdint>
#include <memory>
#include <vector>

// Immutable once published; only the writer's unshared root may be edited.
// The two-level directory avoids cloning thousands of page references for a
// single kill. A batch clones each touched shared directory/page at most once.
class DeadRowMapVersion_c
{
public:
	using Word_t = DWORD;
	static constexpr size_t PAGE_WORDS = 256; // 1 KiB / 8192 rows
	static constexpr size_t DIR_PAGES = 64;

	explicit DeadRowMapVersion_c ( uint32_t uRows, const Word_t * pWords=nullptr )
		: m_uRows ( uRows )
	{
		const size_t iWords = ( uint64_t(uRows)+31 )/32;
		const size_t iPages = (iWords+PAGE_WORDS-1)/PAGE_WORDS;
		auto pZero = std::make_shared<Page_t>();
		auto pZeroDir = std::make_shared<Directory_t>();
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
	std::vector<std::shared_ptr<Directory_t>> m_dDirs;
	uint32_t m_uRows = 0;
	uint32_t m_uDeads = 0;

	const Page_t & Page ( size_t iPage ) const
	{
		return *m_dDirs[iPage/DIR_PAGES]->m_dPages[iPage%DIR_PAGES];
	}

	Page_t & WritablePage ( size_t iPage )
	{
		auto & pDir = m_dDirs[iPage/DIR_PAGES];
		if ( pDir.use_count()!=1 )
			pDir = std::make_shared<Directory_t>(*pDir);
		auto & pPage = pDir->m_dPages[iPage%DIR_PAGES];
		if ( pPage.use_count()!=1 )
			pPage = std::make_shared<Page_t>(*pPage);
		return *pPage;
	}
};

using DeadRowVersionPtr_t = std::shared_ptr<const DeadRowMapVersion_c>;
