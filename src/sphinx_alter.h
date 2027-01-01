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

#ifndef _sphinx_alter_
#define _sphinx_alter_

#include "sphinxexpr.h"
#include "columnarlib.h"
#include "indexsettings.h"

class WriteWrapper_c
{
public:
	virtual ~WriteWrapper_c() = default;

	virtual void		PutBytes ( const BYTE * pData, int iSize ) = 0;
	virtual SphOffset_t	GetPos() const = 0;
	virtual bool		IsError() const = 0;
};

class CSphWriter;
std::unique_ptr<WriteWrapper_c> CreateWriteWrapperDisk ( CSphWriter & tWriter );

class CSphSchema;
class Docstore_i;
class DocstoreBuilder_i;

struct AttrAddRemoveCtx_t
{
	CSphString		m_sName;
	ESphAttr		m_eType;
	int				m_iBits;
	DWORD			m_uFlags;
	AttrEngine_e	m_eEngine;
	knn::IndexSettings_t m_tKNN;
	knn::ModelSettings_t m_tKNNModel;
	CSphString		m_sKNNFrom;
	knn::ChunkSettings_t m_tKNNChunk;
};

// one ALTER ADD/DROP COLUMN: a full-text field, an attribute or both of them under the same name
struct AlterColumn_t
{
	bool			m_bAdd = true;
	bool			m_bField = false;
	bool			m_bAttr = false;
	DWORD			m_uFieldFlags = 0;
	AttrAddRemoveCtx_t m_tAttr {};	// the name is always set
};

// the attribute that keeps the token count of the field
CSphString FieldLengthName ( const CSphString & sField );

// files written aside; they replace the current ones as a set, and everything is put back unless committed
class AlterFiles_c : public ISphNoncopyable
{
public:
			~AlterFiles_c() { Rollback(); }

	void	Add ( const CSphString & sFile, const CSphString & sTmp );	// no sTmp on disk means that the file goes away
	bool	Swap ( CSphString & sError );
	void	Rollback();
	void	Commit();

private:
	StrVec_t	m_dFiles;
	StrVec_t	m_dTmp;
	bool		m_bSwapped = false;		// the previous files are kept as .old

	void	Reset();
};

// common add/remove attribute/field code for both RT and plain indexes
class IndexAlterHelper_c
{
public:
	virtual			~IndexAlterHelper_c() = default;
	virtual bool	Alter_IsMinMax ( RowID_t tRowID ) const { return false; }

protected:
	bool			Alter_AddRemoveRowwiseAttr ( const CSphSchema & tOldSchema, const CSphSchema & tNewSchema, const CSphRowitem * pDocinfo, DWORD uNumRows, const BYTE * pBlobPool, WriteWrapper_c & tSPAWriter, WriteWrapper_c & tSPBWriter, bool bAddAttr, const CSphString & sAttrName );
	static bool		Alter_ChangeSchema ( CSphSchema & tSchema, AlterColumn_t & tAlter, const CSphIndexSettings & tSettings, CSphString & sError );
	bool			Alter_AddRemoveColumnar ( bool bAdd, const ISphSchema & tOldSchema, const ISphSchema & tNewSchema, columnar::Columnar_i * pColumnar, columnar::Builder_i * pBuilder, DWORD uRows, const CSphString & sIndex, CSphString & sError );
	void			Alter_AddRemoveFromDocstore ( DocstoreBuilder_i & tBuilder, const Docstore_i * pDocstore, DWORD uNumDocs, const CSphSchema & tNewSchema );
};


#endif // _sphinx_alter_

