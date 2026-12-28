//
// Copyright (c) 2018-2026, Manticore Software LTD (https://manticoresearch.com)
// All rights reserved
//
// This program is free software; you can redistribute it and/or modify
// it under the terms of the GNU General Public License. You should have
// received a copy of the GPL license along with this program; if you
// did not, you can find it at http://www.gnu.org/
//

#include "killlist.h"
#include "sphinxint.h"
#include "std/bitmap/bitmap.h"
#include "std/env.h"

bool RtCowVisibilityEnabled()
{
	// Draft full-suite validation: exercise COW in every searchd and test process,
	// including the daemons started inside CLT containers. Explicit 0 retains
	// the legacy path for differential tests.
	static const bool bEnabled = env_long ( "MANTICORE_RT_COW_VISIBILITY" ).value_or(1)!=0;
	return bEnabled;
}

DeadRowVersionPtr_t DeadRowMap_c::Snapshot ( const DWORD * pData, const std::shared_ptr<DeadRowMemory_c> & pMemory ) const
{
	if ( !RtCowVisibilityEnabled() )
		return {};
	std::lock_guard<std::mutex> tLock(m_tVersionLock);
	if ( !m_pVersion || m_pVersion->Memory()!=pMemory )
		m_pVersion = DeadRowMapVersion_c::Create ( m_uRows, pData, pMemory );
	m_pVersion->PublishCacheVersion();
	return m_pVersion;
}

void DeadRowMap_Disk_c::MaskAlive ( RowID_t tBase, DWORD * pBits, int iWords, const DeadRowMapVersion_c * pVersion ) const
{
	assert ( !(tBase&31) && iWords>=0 );
	const uint64_t uRows = tBase<m_uRows ? uint64_t(m_uRows)-tBase : 0;
	const int iLiveWords = int ( Min ( uint64_t(iWords), (uRows+31)/32 ) );
	if ( HasDead(pVersion) && iLiveWords )
	{
		if ( !pVersion )
			bitmap::AndNot ( pBits, pBits, m_tData.GetReadPtr()+(tBase>>5), iLiveWords );
		else
			for ( int i=0; i<iLiveWords; )
			{
				size_t iAvailable = 0;
				const auto * pWords = pVersion->WordsAt ( (tBase>>5)+i, iAvailable );
				const int iSpan = Min ( int(iAvailable), iLiveWords-i );
				bitmap::AndNot ( pBits+i, pBits+i, pWords, iSpan );
				i += iSpan;
			}
	}

	if ( iLiveWords && uRows<uint64_t(iLiveWords)*32 )
		pBits[iLiveWords-1] &= (DWORD(1)<<(uRows&31))-1;

	for ( int i=iLiveWords; i<iWords; ++i )
		pBits[i] = 0;
}


//////////////////////////////////////////////////////////////////////////

bool DeadRowMap_c::HasDead ( const DeadRowMapVersion_c * pVersion ) const
{
	return pVersion ? pVersion->HasDead() : m_bHaveDead;
}

DWORD DeadRowMap_c::GetNumDeads ( const DeadRowMapVersion_c * pVersion ) const
{
	if ( pVersion )
		return pVersion->GetNumDeads();
	if ( m_iNumDeads<0 )
		m_iNumDeads = HasDead () ? CountDeads () : 0;

	return (DWORD)m_iNumDeads;
}


bool DeadRowMap_c::Set ( RowID_t tRowID, DWORD * pData )
{
	if ( tRowID==INVALID_ROWID )
		return false;

	assert ( tRowID < m_uRows );

	std::unique_lock<std::mutex> tVersionLock ( m_tVersionLock, std::defer_lock );
	if ( RtCowVisibilityEnabled() )
		tVersionLock.lock();

	DWORD * pDword = pData + (tRowID>>5);
	DWORD uMask = 1UL<<( tRowID&31 );

#ifdef HAVE_SYNC_FETCH
	DWORD uPrev = __sync_fetch_and_or ( pDword, uMask );
#elif _WIN32
	DWORD uPrev = _InterlockedOr ( (long*)pDword, (long)uMask );
#else
	ScopedMutex_t tLock ( m_tLock );
	DWORD uPrev = *pDword;
	*pDword |= uMask;
#endif

	bool bSet = !( uPrev & uMask );
	m_bHaveDead |= bSet;
	if ( bSet && m_iNumDeads>=0 )
		++m_iNumDeads;

	if ( bSet && m_pVersion )
	{
		if ( m_pVersion.use_count()!=1 )
			m_pVersion = m_pVersion->Clone();
		[[maybe_unused]] const bool bAdded = m_pVersion->Set(tRowID);
		assert(bAdded);
	}

	return bSet;
}

static DWORD CountBits ( const VecTraits_T<DWORD>& dData )
{
	DWORD U = 0;
	dData.Apply ( [&U] ( DWORD uData ) { U += sphBitCount ( uData ); } );
	return U;
}

void DeadRowMap_c::CheckForDead ( const DWORD * pData, const DWORD * pDataEnd )
{
	m_bHaveDead = false;
	while ( pData<pDataEnd && !m_bHaveDead )
		m_bHaveDead |= !!*pData++;

	if ( !m_bHaveDead )
		m_iNumDeads = 0;
	else if ( pData==pDataEnd )
		m_iNumDeads = sphBitCount ( *( pData-1 ) );
}


//////////////////////////////////////////////////////////////////////////


DeadRowMap_Ram_c::DeadRowMap_Ram_c ( DWORD uRows )
{
	Reset ( uRows );
}


bool DeadRowMap_Ram_c::Set ( RowID_t tRowID )
{
	return DeadRowMap_c::Set ( tRowID, m_dData.Begin() );
}


bool DeadRowMap_Ram_c::IsSet ( RowID_t tRowID, const DeadRowMapVersion_c * pVersion ) const
{
	return pVersion ? pVersion->IsSet(tRowID) : DeadRowMap_c::IsSet ( tRowID, m_dData.Begin() );
}


int64_t DeadRowMap_Ram_c::GetLengthBytes() const
{
	return m_dData.GetLengthBytes64();
}

uint64_t DeadRowMap_Ram_c::GetCoreSize () const
{
	return m_dData.GetLengthBytes64 ();
}

void DeadRowMap_Ram_c::Reset ( DWORD uRows )
{
	ResetVersion();
	m_uRows = uRows;
	m_dData.Reset ( (uRows+31)/32 );
	m_dData.Fill(0);
	m_bHaveDead = false;
	m_iNumDeads = 0;
}


void DeadRowMap_Ram_c::Load ( DWORD uRows, CSphReader & tReader, CSphString & sError )
{
	ResetVersion();
	m_uRows = uRows;
	m_dData.Reset ( (m_uRows+31)/32 );
	if ( uRows & 0x1F )
		m_dData[m_dData.GetLength()-1] = 0; // ensure tail bits after the end are zeroed
	tReader.GetBytes ( m_dData.Begin(), m_dData.GetLength()*sizeof(m_dData[0]) );
	m_iNumDeads = -1;
	CheckForDead ( m_dData.Begin(), m_dData.Begin()+m_dData.GetLength() );
}


void DeadRowMap_Ram_c::Save ( CSphWriter & tWriter ) const
{
	tWriter.PutBytes ( m_dData.Begin(), m_dData.GetLength()*sizeof(m_dData[0]) );
}

DWORD DeadRowMap_Ram_c::CountDeads () const
{
	return CountBits ( m_dData );
}

DWORD DeadRowMap_Ram_c::GetNumAlive ( const DeadRowMapVersion_c * pVersion ) const
{
	return m_uRows-GetNumDeads (pVersion);
}



//////////////////////////////////////////////////////////////////////////


DeadRowMap_Disk_c::~DeadRowMap_Disk_c()
{
	CSphString sError;
	Flush ( true, sError );
}


bool DeadRowMap_Disk_c::Set ( RowID_t tRowID )
{
	return DeadRowMap_c::Set ( tRowID, m_tData.GetWritePtr() );
}


bool DeadRowMap_Disk_c::Flush ( bool bWaitComplete, CSphString & sError ) const
{
	return m_tData.Flush ( bWaitComplete, sError );
}


bool DeadRowMap_Disk_c::Prealloc ( DWORD uRows, const CSphString & sFilename, CSphString & sError )
{
	ResetVersion();
	// we'll reset this flag after preread
	m_bHaveDead = true;
	m_uRows = uRows;
	return m_tData.Setup ( sFilename.cstr(), sError, true );
}


void DeadRowMap_Disk_c::Preread ( const char * sIndexName, const char * sFor, bool bMlock )
{
	m_iNumDeads = PrereadMappingCountingBits ( sIndexName, sFor, bMlock, false, m_tData );
	m_bHaveDead = m_iNumDeads>0;
}


void DeadRowMap_Disk_c::Dealloc()
{
	ResetVersion();
	m_tData.Reset();
}


int64_t DeadRowMap_Disk_c::GetLengthBytes() const
{
	return m_tData.GetLengthBytes64();
}

uint64_t DeadRowMap_Disk_c::GetCoreSize () const
{
	return m_tData.GetCoreSize();
}

DWORD DeadRowMap_Disk_c::CountDeads () const
{
	return CountBits ( m_tData );
}

//////////////////////////////////////////////////////////////////////////

bool WriteDeadRowMap ( const CSphString & sFilename, DWORD uTotalDocs, CSphString & sError )
{
	// empty dead row map
	CSphWriter tRowMapWriter;
	if ( !tRowMapWriter.OpenFile ( sFilename, sError ) )
		return false;

	int nEntries = int(( uTotalDocs+31 ) / 32);
	for ( int i=0; i < nEntries; ++i )
		tRowMapWriter.PutDword(0);

	tRowMapWriter.CloseFile();
	if ( tRowMapWriter.IsError() )
	{
		sError.SetSprintf ( "error writing row map to %s", sFilename.cstr() );
		return false;
	}

	return true;
}
