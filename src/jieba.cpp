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

// this file is should build ONLY when 'WITH_JIEBA" defined

#include "jieba.h"

static_assert ( WITH_JIEBA, "should not build without WITH_JIEBA definition" );

#include "cjkpreprocessor.h"

#include "config.h"
#include "Jieba.hpp"
#include "fileutils.h"
#include "std/mutex.h"
#include "std/stringbuilder.h"
#include "std/stringhash.h"
#if HAVE_MALLOC_TRIM
#include <malloc.h>
#endif


static constexpr size_t JIEBA_MAX_WORDS_CAPACITY = 65536;

enum class JiebaFiles_e : int
{
	DICT = 0,
	HMM,
	USER_DICT,
	IDF,
	STOP_WORD,
	TOTAL
};


class JiebaCache_c
{
public:
	std::shared_ptr<cppjieba::Jieba> GetOrCreate ( const VecTraits_T<CSphString> & dJiebaFiles );

private:
	struct CacheEntry_t
	{
		std::weak_ptr<cppjieba::Jieba>	m_pJieba;
		std::shared_ptr<CSphMutex>		m_pInitLock;
	};

	CSphMutex m_tLock;
	CSphOrderedHash<CacheEntry_t, CSphString, CSphStrHashFunc, 256> m_hCache;

	CSphString	BuildKey ( const VecTraits_T<CSphString> & dJiebaFiles ) const;
	void		PruneExpired() REQUIRES ( m_tLock );
	std::shared_ptr<cppjieba::Jieba> CreateJieba ( const VecTraits_T<CSphString> & dJiebaFiles ) const;
};


CSphString JiebaCache_c::BuildKey ( const VecTraits_T<CSphString> & dJiebaFiles ) const
{
	StringBuilder_c sKey ( "\n" );
	for ( const auto & sFile : dJiebaFiles )
	{
		// Fingerprint file contents so per-table copied user dicts (e.g. RT tables
		// sharing the same jieba_user_dict_path) share a single Jieba instance,
		// and in-place dictionary updates do not hit stale cache entries.
		CSphSavedFile tInfo;
		if ( tInfo.Collect ( sFile.cstr(), nullptr ) )
			sKey.Appendf ( INT64_FMT ":%u", tInfo.m_uSize, (unsigned)tInfo.m_uCRC32 );
		else
			sKey << RealPath ( sFile );
	}

	return sKey.cstr();
}


void JiebaCache_c::PruneExpired()
{
	CSphVector<CSphString> dExpired;
	for ( const auto & tIt : m_hCache )
	{
		const CacheEntry_t & tEntry = tIt.second;
		if ( tEntry.m_pJieba.expired() && ( !tEntry.m_pInitLock || tEntry.m_pInitLock.use_count()==1 ) )
			dExpired.Add ( tIt.first );
	}

	for ( const auto & sExpiredKey : dExpired )
		m_hCache.Delete ( sExpiredKey );
}


std::shared_ptr<cppjieba::Jieba> JiebaCache_c::CreateJieba ( const VecTraits_T<CSphString> & dJiebaFiles ) const
{
	// fixme! jieba responds to load errors with abort() call
	auto * pRaw = new cppjieba::Jieba (
		dJiebaFiles[(int)JiebaFiles_e::DICT].cstr(),
		dJiebaFiles[(int)JiebaFiles_e::HMM].cstr(),
		dJiebaFiles[(int)JiebaFiles_e::USER_DICT].cstr(),
		dJiebaFiles[(int)JiebaFiles_e::IDF].cstr(),
		dJiebaFiles[(int)JiebaFiles_e::STOP_WORD].cstr()
	);

	return std::shared_ptr<cppjieba::Jieba> ( pRaw, [] ( cppjieba::Jieba * p ) {
		delete p;
#if HAVE_MALLOC_TRIM
		// Return freed dictionary heap pages to the OS when the last
		// table/filter referencing this Jieba instance is destroyed.
		malloc_trim ( 0 );
#endif
	} );
}


std::shared_ptr<cppjieba::Jieba> JiebaCache_c::GetOrCreate ( const VecTraits_T<CSphString> & dJiebaFiles )
{
	const CSphString sKey = BuildKey ( dJiebaFiles );
	std::shared_ptr<CSphMutex> pInitLock;

	{
		ScopedMutex_t tGuard ( m_tLock );
		CacheEntry_t * pEntry = m_hCache(sKey);
		if ( pEntry )
		{
			if ( auto pShared = pEntry->m_pJieba.lock() )
				return pShared;
		}
		else
		{
			PruneExpired();
			pEntry = &m_hCache.AddUnique ( sKey );
		}

		if ( !pEntry->m_pInitLock )
			pEntry->m_pInitLock = std::make_shared<CSphMutex>();

		pInitLock = pEntry->m_pInitLock;
	}

	// Serialize concurrent initializations of the same key so multiple threads
	// do not allocate duplicate full Jieba dictionaries simultaneously.
	ScopedMutex_t tInitGuard ( *pInitLock );

	{
		ScopedMutex_t tGuard ( m_tLock );
		if ( auto * pEntry = m_hCache(sKey) )
		{
			if ( auto pShared = pEntry->m_pJieba.lock() )
				return pShared;
		}
	}

	auto pJieba = CreateJieba ( dJiebaFiles );

	{
		ScopedMutex_t tGuard ( m_tLock );
		CacheEntry_t * pEntry = m_hCache(sKey);
		if ( !pEntry )
			pEntry = &m_hCache.AddUnique ( sKey );

		pEntry->m_pJieba = pJieba;
	}

	return pJieba;
}

static JiebaCache_c g_tJiebaCache;

////////////////////////////////////////////////////////////////////////////////

class JiebaPreprocessor_c : public CJKPreprocessor_c
{
public:
						JiebaPreprocessor_c ( JiebaMode_e eMode, bool bHMM, const CSphString & sJiebaUserDictPath );

	bool				Init ( CSphString & sError ) override;
	CJKPreprocessor_c * Clone ( const FieldFilterOptions_t * pOptions ) override { return new JiebaPreprocessor_c ( pOptions && pOptions->m_eJiebaMode!=JiebaMode_e::NONE ? pOptions->m_eJiebaMode : m_eMode, m_bHMM, m_sJiebaUserDictPath, m_pJieba ); }

protected:
	void				ProcessBuffer ( const BYTE * pBuffer, int iLength ) override;
	const BYTE *		GetNextToken ( int & iTokenLen ) override;

private:
	std::shared_ptr<cppjieba::Jieba> m_pJieba;
	std::vector<cppjieba::Word>	m_dWords;
	cppjieba::CutContext		m_tCtx;
	int							m_iToken = 0;

	JiebaMode_e					m_eMode;
	bool						m_bHMM = true;
	CSphString					m_sJiebaUserDictPath;

						JiebaPreprocessor_c ( JiebaMode_e eMode, bool bHMM, const CSphString & sJiebaUserDictPath, std::shared_ptr<cppjieba::Jieba> pJieba );
};


JiebaPreprocessor_c::JiebaPreprocessor_c ( JiebaMode_e eMode, bool bHMM, const CSphString & sJiebaUserDictPath )
	: m_eMode ( eMode )
	, m_bHMM ( bHMM )
	, m_sJiebaUserDictPath ( sJiebaUserDictPath )
{}


JiebaPreprocessor_c::JiebaPreprocessor_c ( JiebaMode_e eMode, bool bHMM, const CSphString & sJiebaUserDictPath, std::shared_ptr<cppjieba::Jieba> pJieba )
	: m_pJieba ( pJieba )
	, m_eMode ( eMode )
	, m_bHMM ( bHMM )
	, m_sJiebaUserDictPath ( sJiebaUserDictPath )
{}


bool JiebaPreprocessor_c::Init ( CSphString & sError )
{
	// skip init if reusing existing jieba
	if ( m_pJieba )
		return true;

	CSphString sJiebaPath = GetJiebaDataDir();
	
	CSphString dJiebaFiles[] =
	{
		"jieba.dict.utf8",
		"hmm_model.utf8",
		"user.dict.utf8",
		"idf.utf8",
		"stop_words.utf8"
	};

	for ( auto & i : dJiebaFiles )
		i.SetSprintf ( "%s/%s", sJiebaPath.cstr(), i.cstr() );

	if ( !m_sJiebaUserDictPath.IsEmpty() )
		dJiebaFiles[(int)JiebaFiles_e::USER_DICT] = m_sJiebaUserDictPath;

	for ( auto & i : dJiebaFiles )
		if ( !sphIsReadable ( i.cstr() ) )
		{
			sError.SetSprintf ( "Error initializing Jieba: unable to read '%s'", i.cstr() );
			return false;
		}

	m_pJieba = g_tJiebaCache.GetOrCreate ( { dJiebaFiles, (size_t)JiebaFiles_e::TOTAL } );
	return true;
}


void JiebaPreprocessor_c::ProcessBuffer ( const BYTE * pBuffer, int iLength )
{
	m_dWords.resize(0);

	switch ( m_eMode )
	{
	case JiebaMode_e::ACCURATE:
		m_pJieba->Cut ( { (const char*)pBuffer, (size_t)iLength }, m_dWords, m_tCtx, m_bHMM );
		break;

	case JiebaMode_e::FULL:
		m_pJieba->CutAll ( { (const char*)pBuffer, (size_t)iLength }, m_dWords, m_tCtx );
		break;

	case JiebaMode_e::SEARCH:
		m_pJieba->CutForSearch ( { (const char*)pBuffer, (size_t)iLength }, m_dWords, m_tCtx, m_bHMM );
		break;

	default:
		break;
	}

	m_iToken = 0;
}


const BYTE * JiebaPreprocessor_c::GetNextToken ( int & iTokenLen )
{
	if ( (size_t)m_iToken>=m_dWords.size() )
	{
		// Release peak buffer memory after processing an unusually large chunk.
		if ( m_dWords.capacity()>JIEBA_MAX_WORDS_CAPACITY )
			std::vector<cppjieba::Word>().swap ( m_dWords );

		return nullptr;
	}

	const auto & tWord = m_dWords[m_iToken++];
	iTokenLen = tWord.word.length();
	return (const BYTE*)tWord.word.c_str();
}

//////////////////////////////////////////////////////////////////////////

bool CheckConfigJieba ( CSphIndexSettings & tSettings, CSphString & sError )
{
	return true;
}


bool StrToJiebaMode ( JiebaMode_e & eMode, const CSphString & sValue, CSphString & sError )
{
	if ( sValue=="accurate" )
		eMode = JiebaMode_e::ACCURATE;
	else if ( sValue=="full" )
		eMode = JiebaMode_e::FULL;
	else if ( sValue=="search" )
		eMode = JiebaMode_e::SEARCH;
	else
	{
		sError.SetSprintf ( "unknown jieba mode: %s", sValue.cstr() );
		return false;
	}

	return true;
}


bool SpawnFilterJieba ( std::unique_ptr<ISphFieldFilter> & pFieldFilter, const CSphIndexSettings & tSettings, const CSphTokenizerSettings & tTokSettings, const char * szIndex, FilenameBuilder_i * pFilenameBuilder, CSphString & sError )
{
	if ( tSettings.m_ePreprocessor!=Preprocessor_e::JIEBA )
		return true;

	CSphString sJiebaUserDictPath = tSettings.m_sJiebaUserDictPath;
	if ( !sJiebaUserDictPath.IsEmpty() && pFilenameBuilder )
		sJiebaUserDictPath = pFilenameBuilder->GetFullPath(sJiebaUserDictPath);

	auto pFilterICU = CreateFilterCJK ( std::move ( pFieldFilter ), std::make_unique<JiebaPreprocessor_c> ( tSettings.m_eJiebaMode, tSettings.m_bJiebaHMM, sJiebaUserDictPath ), tTokSettings.m_sBlendChars.cstr(), sError );
	if ( !sError.IsEmpty() )
	{
		sError.SetSprintf ( "table '%s': Error initializing Jieba: %s", szIndex, sError.cstr() );
		return false;
	}

	pFieldFilter = std::move ( pFilterICU );
	return true;
}

