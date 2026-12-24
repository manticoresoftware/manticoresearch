//
// Copyright (c) 2026, Manticore Software LTD (https://manticoresearch.com)
// All rights reserved
//
// This program is free software; you can redistribute it and/or modify
// it under the terms of the GNU General Public License. You should have
// received a copy of the GPL license along with this program; if you
// did not, you can find it at http://www.gnu.org/
//

#include "frozen_table.h"

#include "fileutils.h"

#include <sys/stat.h>

// a rewritten file gets a new inode, a removed one has none; in-place updates such as kills keep it
static int64_t FileIdentity ( const CSphString & sFile )
{
	struct_stat tStat;
	return stat ( sFile.cstr(), &tStat ) ? -1 : (int64_t)tStat.st_ino;
}


FrozenTable_c::FrozenTable_c ( CSphString sName, cServedIndexRefPtr_c pIndex, const char * szOperation, std::function<void(bool)> fnHeld )
	: m_sName { std::move ( sName ) }
	, m_pIndex { std::move ( pIndex ) }
	, m_szOperation { szOperation }
	, m_fnHeld { std::move ( fnHeld ) }
{}


RtIndex_i * FrozenTable_c::GetRt() const
{
	return ServedDesc_t::IsMutable ( m_pIndex ) ? static_cast<RtIndex_i *> ( UnlockedHazardIdxFromServed ( *m_pIndex ) ) : nullptr;
}


int FrozenTable_c::CountRefusedSaves() const
{
	auto * pRt = GetRt();
	return pRt ? pRt->GetRefusedSaves() : 0;
}


int FrozenTable_c::CountFullUnlocks() const
{
	auto * pRt = GetRt();
	return pRt ? pRt->GetFullUnlocks() : 0;
}


void FrozenTable_c::SetHeld ( bool bHeld ) const
{
	if ( m_fnHeld )
		m_fnHeld ( bHeld );
}


CSphString FrozenTable_c::GetFilebase() const
{
	return UnlockedHazardIdxFromServed ( *m_pIndex )->GetFilebase();
}


bool FrozenTable_c::Freeze()
{
	SetHeld ( true ); // before the lock, so that whoever meets the lock finds its holder
	m_bFrozen = FreezeServedIndex ( m_pIndex, m_dFiles, &m_tLock );
	if ( m_bFrozen )
	{
		// no table lock while anything is frozen: ATTACH holds the write lock while it waits for the unlock
		m_sDir = GetPathOnly ( GetFilebase() );
	} else
		SetHeld ( false );
	for ( const CSphString & sFile : m_dFiles )
		m_dIdentities.Add ( FileIdentity ( sFile ) );
	return m_bFrozen;
}


// DROP, TRUNCATE, ALTER and ATTACH do not wait for a freeze: check that the files were the whole table all the time
bool FrozenTable_c::Release ( CSphString & sError )
{
	// checked before the unlock, which lets waiting saves replace files after the copy.
	// A change which has saved during the copy or earlier in the freeze has replaced a file or was refused
	const bool bServed = GetServed ( m_sName )==m_pIndex;
	bool bFilesKept = true;
	ARRAY_FOREACH ( i, m_dFiles )
		bFilesKept &= FileIdentity ( m_dFiles[i] )==m_dIdentities[i];
	bFilesKept &= CountRefusedSaves()==m_tLock.m_iRefusedSaves;
	const bool bStayedFrozen = CountFullUnlocks()==m_tLock.m_iFullUnlocks;

	Unfreeze();
	m_pIndex = nullptr;

	if ( !bStayedFrozen )
	{
		sError.SetSprintf ( "table '%s' was unfrozen during the %s", m_sName.cstr(), m_szOperation );
		return false;
	}

	if ( bFilesKept && bServed )
		return true;

	sError.SetSprintf ( "table '%s' was dropped or changed during the %s", m_sName.cstr(), m_szOperation );
	return false;
}


bool FrozenTable_c::Seal ( CSphString & sError )
{
	auto * pRt = GetRt();
	m_bSealed = pRt && pRt->SealFiles ( m_tLock.m_iFullUnlocks );
	if ( m_bSealed )
		return true;

	if ( CountFullUnlocks()!=m_tLock.m_iFullUnlocks )
		sError.SetSprintf ( "table '%s' was unfrozen during the %s", m_sName.cstr(), m_szOperation );
	else
		sError.SetSprintf ( "table '%s' is frozen, can not issue %s", m_sName.cstr(), m_szOperation );
	return false;
}


void FrozenTable_c::Forget()
{
	m_bFrozen = false;
	m_bSealed = false;
	m_pIndex = nullptr;
}


void FrozenTable_c::Unfreeze()
{
	if ( m_bSealed )
		GetRt()->UnsealFiles();
	m_bSealed = false;

	// a user's UNFREEZE may have released the last lock, which was ours: then nothing is left to release
	if ( m_bFrozen && CountFullUnlocks()==m_tLock.m_iFullUnlocks )
		UnfreezeServedIndex ( m_pIndex );
	if ( m_bFrozen )
		SetHeld ( false );
	m_bFrozen = false;
}
