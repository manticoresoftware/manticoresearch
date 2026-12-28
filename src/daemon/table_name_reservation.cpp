//
// Copyright (c) 2017-2026, Manticore Software LTD (https://manticoresearch.com)
// All rights reserved
//
// This program is free software; you can redistribute it and/or modify
// it under the terms of the GNU General Public License. You should have
// received a copy of the GPL license along with this program; if you
// did not, you can find it at http://www.gnu.org
//

#include "table_name_reservation.h"
#include "coroutine.h"
#include "fileutils.h"
#include "searchdconfig.h"

static Threads::Coro::Mutex_c g_tTableNamesLock;
static Threads::Coro::ConditionVariable_c g_tNameReleased;
static SmallStringHash_T<NameUse_e> g_hReservedNames GUARDED_BY ( g_tTableNamesLock );


bool TableNameReservation_c::Reserve ( const StrVec_t & dNames, NameUse_e eUse, CSphString & sError, NameUse_e * pHeld )
{
	Threads::ScopedCoroMutex_t tLock ( g_tTableNamesLock );
	while ( true )
	{
		bool bWait = false;
		for ( const auto & sName : dNames )
		{
			const NameUse_e * pUse = g_hReservedNames ( sName );
			if ( !pUse || m_dNames.Contains ( sName ) )
				continue;

			// a CREATE ends soon, and DROP after DROP finds what the first one left
			if ( *pUse==NameUse_e::CREATE || ( *pUse==NameUse_e::DROP && eUse==NameUse_e::DROP ) )
			{
				bWait = true;
				break;
			}

			// the answers of these statements while an IMPORT, or a DROP that waits for queries, runs
			if ( *pUse==NameUse_e::IMPORT )
				sError.SetSprintf ( "directory is not empty: %s", sphGetConfiglessTablePath ( GetDataDirInt(), sName ).cstr() );
			else
				sError.SetSprintf ( "table '%s' already exists", sName.cstr() );

			if ( pHeld )
				*pHeld = *pUse;
			return false;
		}

		if ( !bWait )
			break;

		g_tNameReleased.Wait ( tLock );
	}

	for ( const auto & sName : dNames )
		if ( g_hReservedNames.Add ( eUse, sName ) )
			m_dNames.Add ( sName );

	return true;
}


bool TableNameReservation_c::Reserve ( const CSphString & sName, NameUse_e eUse, CSphString & sError, NameUse_e * pHeld )
{
	StrVec_t dNames;
	dNames.Add ( sName );
	return Reserve ( dNames, eUse, sError, pHeld );
}


TableNameReservation_c::~TableNameReservation_c()
{
	if ( m_dNames.IsEmpty() )
		return;

	Threads::ScopedCoroMutex_t tLock ( g_tTableNamesLock );
	for ( const auto & sName : m_dNames )
		g_hReservedNames.Delete ( sName );

	g_tNameReleased.NotifyAll();
}
