//
// Copyright (c) 2026, Manticore Software LTD (https://manticoresearch.com)
// All rights reserved
//
// This program is free software; you can redistribute it and/or modify
// it under the terms of the GNU General Public License. You should have
// received a copy of the GPL license along with this program; if you
// did not, you can find it at http://www.gnu.org/
//

/// @file frozen_table.h
/// a local table kept frozen while its files are used, for BACKUP, CREATE TABLE LIKE ... WITH DATA and RENAME

#pragma once

#include "searchdaemon.h"
#include "sphinxrt.h"

#include <functional>

/// the reference to the table is dropped together with the freeze, as DROP TABLE waits for it
class FrozenTable_c : ISphNoncopyable
{
public:
	/// szOperation names the statement in errors; fnHeld is told when the freeze is about to be taken and when it is gone
	FrozenTable_c ( CSphString sName, cServedIndexRefPtr_c pIndex, const char * szOperation, std::function<void(bool)> fnHeld = {} );
	~FrozenTable_c() { Unfreeze(); }

	const CSphString &	GetName() const { return m_sName; }
	bool				Freeze();
	/// false for a table which the user has frozen and written to afterwards
	bool				AreFilesCurrent() const { return m_tLock.m_bFilesCurrent; }
	const StrVec_t &	GetFiles() const { return m_dFiles; }
	const CSphString &	GetDir() const { return m_sDir; }
	CSphString			GetFilebase() const;

	void				AddFile() { ++m_iFilesLeft; }
	/// releases the table after the last of the added files
	bool				FileCopied ( CSphString & sError ) { return --m_iFilesLeft || Release ( sError ); }
	/// unfreezes; false when the files which were there at the freeze were not the whole table all the time since
	bool				Release ( CSphString & sError );
	/// for RENAME: fails when someone else holds a freeze, else nobody can take one until this one is gone
	bool				Seal ( CSphString & sError );
	/// for a table which is gone: it must stay unable to save
	void				Forget();

private:
	CSphString						m_sName;
	cServedIndexRefPtr_c			m_pIndex;
	const char *					m_szOperation;
	std::function<void(bool)>		m_fnHeld;
	StrVec_t						m_dFiles;
	CSphVector<int64_t>				m_dIdentities;
	std::atomic<int>				m_iFilesLeft { 0 };
	CSphString						m_sDir;
	FileLock_t						m_tLock;
	bool							m_bFrozen = false;
	bool							m_bSealed = false;

	RtIndex_i *		GetRt() const; // nullptr for a plain table
	int				CountRefusedSaves() const;
	int				CountFullUnlocks() const;
	void			SetHeld ( bool bHeld ) const;
	void			Unfreeze();
};
