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


#include "sphinx_alter.h"
#include "attribute.h"
#include "fileio.h"
#include "columnarmisc.h"
#include "docstore.h"

namespace {

void CreateAttrMap ( CSphVector<int> & dAttrMap, const CSphSchema & tOldSchema, const CSphSchema & tNewSchema, int iAttrToRemove )
{
	dAttrMap.Resize ( tOldSchema.GetAttrsCount() );
	for ( int iAttr = 0; iAttr < tOldSchema.GetAttrsCount(); iAttr++ )
	{
		const CSphColumnInfo & tOldAttr = tOldSchema.GetAttr(iAttr);
		if ( iAttr!=iAttrToRemove && !tOldAttr.IsColumnar() )
			dAttrMap[iAttr] = tNewSchema.GetAttrIndex ( tOldAttr.m_sName.cstr() );
		else
			dAttrMap[iAttr] = -1;
	}
}


const CSphRowitem * CopyRow ( const CSphRowitem * pDocinfo, DWORD * pTmpDocinfo, int iOldStride )
{
	if ( iOldStride )
		memcpy ( pTmpDocinfo, pDocinfo, iOldStride*sizeof(DWORD) );
	return pDocinfo + iOldStride;
}


const CSphRowitem * CopyRowAttrByAttr ( const CSphRowitem * pDocinfo, DWORD * pTmpDocinfo, const CSphSchema & tOldSchema, const CSphSchema & tNewSchema, const CSphVector<int> & dAttrMap, int iOldStride )
{
	for ( int iAttr = 0; iAttr < tOldSchema.GetAttrsCount(); iAttr++ )
	{
		if ( dAttrMap[iAttr]==-1 )
			continue;

		const CSphColumnInfo & tOldAttr = tOldSchema.GetAttr(iAttr);
		const CSphColumnInfo & tNewAttr = tNewSchema.GetAttr(dAttrMap[iAttr]);

		if ( sphIsBlobAttr(tOldAttr) )
			continue;

		SphAttr_t tValue = sphGetRowAttr ( pDocinfo, tOldAttr.m_tLocator );
		sphSetRowAttr ( pTmpDocinfo, tNewAttr.m_tLocator, tValue );
	}

	return pDocinfo + iOldStride;
}


void AddToSchema ( CSphSchema & tSchema, const AttrAddRemoveCtx_t & tCtx, CSphString & sError )
{
	bool bColumnar = !!(tCtx.m_uFlags & CSphColumnInfo::ATTR_COLUMNAR);
	const CSphColumnInfo * pBlobLocator = tSchema.GetAttr ( sphGetBlobLocatorName() );

	bool bBlob = sphIsBlobAttr ( tCtx.m_eType );
	bool bRebuild = false;
	if ( bBlob && !bColumnar && !pBlobLocator )
	{
		bRebuild = true;
		CSphColumnInfo tCol ( sphGetBlobLocatorName() );
		tCol.m_eAttrType = SPH_ATTR_BIGINT;

		// should be right after docid
		tSchema.InsertAttr ( 1, tCol, false );
	}

	CSphColumnInfo tInfo ( tCtx.m_sName.cstr(), tCtx.m_eType );
	tInfo.m_uAttrFlags			= tCtx.m_uFlags;
	tInfo.m_eEngine				= tCtx.m_eEngine;
	tInfo.m_tLocator.m_iBitCount = tCtx.m_iBits;
	tInfo.m_tKNN				= tCtx.m_tKNN;
	tInfo.m_tKNNModel			= tCtx.m_tKNNModel;
	tInfo.m_sKNNFrom			= tCtx.m_sKNNFrom;
	tInfo.m_tKNNChunk			= tCtx.m_tKNNChunk;

	auto iIdxExisting = tSchema.GetAttrIndex ( tCtx.m_sName.cstr() );
	if ( iIdxExisting >= 0 )
	{
		bRebuild = true;
		tSchema.RemoveAttr ( tCtx.m_sName.cstr(), false );
		tSchema.InsertAttr ( iIdxExisting, tInfo, false );
	} else if ( tSchema.GetAttrId_FirstFieldLen()!=-1 )
	{
		bRebuild = true;
		tSchema.InsertAttr ( tSchema.GetAttrId_FirstFieldLen(), tInfo, false );
	}
	else
		tSchema.AddAttr ( tInfo, false );

	// rebuild locators in the schema
	if ( bRebuild )
	{
		const char * szTmpColName = "$_tmp";
		CSphColumnInfo tTmpCol ( szTmpColName, SPH_ATTR_BIGINT );
		tSchema.AddAttr ( tTmpCol, false );
		tSchema.RemoveAttr ( szTmpColName, false );
	}
}


bool RemoveFromSchema ( CSphSchema & tSchema, const CSphString & sAttrName, ESphAttr eAttrType, CSphString & sError )
{
	bool bColumnar = false;
	const CSphColumnInfo * pAttrToRemove = tSchema.GetAttr ( sAttrName.cstr() );
	if ( pAttrToRemove )
		bColumnar = pAttrToRemove->IsColumnar();

	bool bBlob = sphIsBlobAttr(eAttrType);
	const CSphColumnInfo * pBlobLocator = tSchema.GetAttr ( sphGetBlobLocatorName() );

	tSchema.RemoveAttr ( sAttrName.cstr(), false );
	if ( bBlob && !bColumnar && pBlobLocator )
	{
		// remove blob locator if no blobs are left
		int nBlobs = 0;
		for ( int i = 0; i < tSchema.GetAttrsCount(); i++ )
			if ( sphIsBlobAttr ( tSchema.GetAttr(i) ) )
				nBlobs++;

		if ( !nBlobs )
			tSchema.RemoveAttr ( sphGetBlobLocatorName(), false );
	}

	if ( !tSchema.GetAttrsCount() )
	{
		sError = "unable to remove the only attribute left";
		return false;
	}

	return true;
}


class AddRemoveCtx_c
{
public:
			AddRemoveCtx_c ( const CSphSchema & tOldSchema, const CSphSchema & tNewSchema, const CSphRowitem * pDocinfo, DWORD uNumRows, const BYTE * pBlobPool, WriteWrapper_c & tSPAWriter, WriteWrapper_c & tSPBWriter, const CSphString & sAttrName, const IndexAlterHelper_c & tMinMaxer );

	bool	AddRowwiseAttr();
	bool	RemoveRowwiseAttr();

private:
	const CSphSchema & 			m_tOldSchema;
	const CSphSchema & 			m_tNewSchema;
	const CSphRowitem * 		m_pDocinfo = nullptr;
	DWORD						m_uNumRows = 0;
	const BYTE * 				m_pBlobPool = nullptr;
	WriteWrapper_c & 			m_tSPAWriter;
	WriteWrapper_c & 			m_tSPBWriter;
	const CSphString & 			m_sAttrName;
	const IndexAlterHelper_c &	m_tMinMaxer;

	const CSphColumnInfo *		m_pOldBlobRowLocator = nullptr;
	const CSphColumnInfo *		m_pNewBlobRowLocator = nullptr;
	int							m_iNumOldBlobs = 0;
	int							m_iNumNewBlobs = 0;
	int							m_iNumNewSPAAttrs = 0;
	bool						m_bHadBlobs = false;
	bool						m_bHaveBlobs = false;
	int							m_iOldStride = 0;
	int							m_iNewStride = 0;

	CSphFixedVector<DWORD>	m_dAttrRow {0};
	CSphTightVector<BYTE>	m_dBlobRow;
};


AddRemoveCtx_c::AddRemoveCtx_c ( const CSphSchema & tOldSchema, const CSphSchema & tNewSchema, const CSphRowitem * pDocinfo, DWORD uNumRows, const BYTE * pBlobPool, WriteWrapper_c & tSPAWriter, WriteWrapper_c & tSPBWriter, const CSphString & sAttrName, const IndexAlterHelper_c & tMinMaxer )
	: m_tOldSchema ( tOldSchema )
	, m_tNewSchema ( tNewSchema )
	, m_pDocinfo ( pDocinfo )
	, m_uNumRows ( uNumRows )
	, m_pBlobPool ( pBlobPool )
	, m_tSPAWriter ( tSPAWriter )
	, m_tSPBWriter ( tSPBWriter )
	, m_sAttrName ( sAttrName )
	, m_tMinMaxer ( tMinMaxer )
	, m_pOldBlobRowLocator ( tOldSchema.GetAttr ( sphGetBlobLocatorName() ) )
	, m_pNewBlobRowLocator ( tNewSchema.GetAttr ( sphGetBlobLocatorName() ) )
	, m_iOldStride ( tOldSchema.GetRowSize() )
	, m_iNewStride ( tNewSchema.GetRowSize() )
{
	for ( int i = 0; i<tOldSchema.GetAttrsCount(); i++ )
		if ( sphIsBlobAttr ( tOldSchema.GetAttr(i) ) )
			m_iNumOldBlobs++;

	for ( int i = 0; i<tNewSchema.GetAttrsCount(); i++ )
		if ( sphIsBlobAttr ( tNewSchema.GetAttr(i) ) )
			m_iNumNewBlobs++;
		else if ( !tNewSchema.GetAttr(i).IsColumnar() )
			m_iNumNewSPAAttrs++;

	m_bHadBlobs = m_iNumOldBlobs>0;
	m_bHaveBlobs = m_iNumNewBlobs>0;

	m_dAttrRow.Reset(m_iNewStride);
	m_dAttrRow.ZeroVec();
}


bool AddRemoveCtx_c::AddRowwiseAttr()
{
	bool bKeepVal = m_tOldSchema.GetAttrIndex ( m_sAttrName.cstr() ) >= 0;
	const CSphColumnInfo * pNewAttr = m_tNewSchema.GetAttr ( m_sAttrName.cstr() );
	assert ( pNewAttr );
	// Token counts are appended, so all existing row locators stay valid.
	bool bNeedRemap = bKeepVal || m_bHadBlobs != m_bHaveBlobs ||
		( m_tNewSchema.GetAttrId_FirstFieldLen()!=-1 && pNewAttr->m_eAttrType!=SPH_ATTR_TOKENCOUNT );

	CSphVector<int> dAttrMap;
	if ( bNeedRemap )
		CreateAttrMap ( dAttrMap, m_tOldSchema, m_tNewSchema, -1 );

	bool bBlob = sphIsBlobAttr ( *pNewAttr );

	const CSphRowitem * pNextDocinfo = nullptr;
	CSphVector<float> dFakeKNN;

	for ( RowID_t tRowID = 0; tRowID<m_uNumRows; tRowID++ )
	{
		if ( bNeedRemap )
			pNextDocinfo = CopyRowAttrByAttr ( m_pDocinfo, m_dAttrRow.Begin(), m_tOldSchema, m_tNewSchema, dAttrMap, m_iOldStride );
		else
			pNextDocinfo = CopyRow ( m_pDocinfo, m_dAttrRow.Begin(), m_iOldStride );

		if ( !bKeepVal && !pNewAttr->m_tLocator.IsBlobAttr() )
			sphSetRowAttr ( m_dAttrRow.Begin(), pNewAttr->m_tLocator, 0 );

		if ( bBlob && !m_tMinMaxer.Alter_IsMinMax ( tRowID ) )
		{
			if ( pNewAttr->m_eAttrType==SPH_ATTR_FLOAT_VECTOR && pNewAttr->IsIndexedKNN() )
			{
				int iOldLen = dFakeKNN.GetLength();
				dFakeKNN.Resize ( pNewAttr->m_tKNN.m_iDims );
				if ( dFakeKNN.GetLength()>iOldLen )
					dFakeKNN.ZeroVec();

				sphAddAttrToBlobRow ( m_pDocinfo, m_dBlobRow, m_pBlobPool, m_iNumOldBlobs, m_pOldBlobRowLocator ? &m_pOldBlobRowLocator->m_tLocator : nullptr, (const BYTE*)dFakeKNN.Begin(), dFakeKNN.GetLengthBytes() );
			}
			else
				sphAddAttrToBlobRow ( m_pDocinfo, m_dBlobRow, m_pBlobPool, m_iNumOldBlobs, m_pOldBlobRowLocator ? &m_pOldBlobRowLocator->m_tLocator : nullptr );

			SphOffset_t tRowOffset = m_tSPBWriter.GetPos();
			m_tSPBWriter.PutBytes ( m_dBlobRow.Begin(), m_dBlobRow.GetLength() );
			if ( m_tSPBWriter.IsError() )
				return false;

			assert(m_pNewBlobRowLocator);
			sphSetRowAttr ( m_dAttrRow.Begin(), m_pNewBlobRowLocator->m_tLocator, tRowOffset );
		}

		m_tSPAWriter.PutBytes ( (const BYTE *)m_dAttrRow.Begin(), m_iNewStride*sizeof(CSphRowitem) );
		if ( m_tSPAWriter.IsError() )
			return false;

		m_pDocinfo = pNextDocinfo;
	}

	return true;
}


bool AddRemoveCtx_c::RemoveRowwiseAttr()
{
	int iAttrToRemove = m_tOldSchema.GetAttrIndex ( m_sAttrName.cstr() );
	const CSphColumnInfo & tOldAttr = m_tOldSchema.GetAttr ( iAttrToRemove );
	assert ( iAttrToRemove>=0 );

	bool bBlob = sphIsBlobAttr ( tOldAttr );
	bool bBlobsModified = bBlob && ( m_bHaveBlobs==m_bHadBlobs );
	bool bHaveNonBlobs = m_iNumNewSPAAttrs>0;

	if ( !m_bHaveBlobs && !bHaveNonBlobs )
		return true;

	CSphVector<int> dAttrMap;
	CreateAttrMap ( dAttrMap, m_tOldSchema, m_tNewSchema, iAttrToRemove );

	const CSphRowitem * pNextDocinfo = nullptr;

	for ( RowID_t tRowID = 0; tRowID<m_uNumRows; tRowID++ )
	{
		pNextDocinfo = CopyRowAttrByAttr ( m_pDocinfo, m_dAttrRow.Begin(), m_tOldSchema, m_tNewSchema, dAttrMap, m_iOldStride );

		if ( m_bHaveBlobs && bBlobsModified && !m_tMinMaxer.Alter_IsMinMax ( tRowID ) )
		{
			assert(m_pOldBlobRowLocator);
			sphRemoveAttrFromBlobRow ( m_pDocinfo, m_dBlobRow, m_pBlobPool, m_iNumOldBlobs, tOldAttr.m_tLocator.m_iBlobAttrId, m_pOldBlobRowLocator->m_tLocator );

			SphOffset_t tRowOffset = m_tSPBWriter.GetPos();
			m_tSPBWriter.PutBytes ( m_dBlobRow.Begin(), m_dBlobRow.GetLength() );
			if ( m_tSPBWriter.IsError() )
				return false;

			assert(m_pNewBlobRowLocator);
			sphSetRowAttr ( m_dAttrRow.Begin(), m_pNewBlobRowLocator->m_tLocator, tRowOffset );
		}

		m_tSPAWriter.PutBytes ( (const BYTE *)m_dAttrRow.Begin(), m_iNewStride*sizeof(CSphRowitem) );
		if ( m_tSPAWriter.IsError() )
			return false;

		m_pDocinfo = pNextDocinfo;
	}

	return true;
}


} // unnamed namespace

//////////////////////////////////////////////////////////////////////////

class WriteWrapper_Disk_c : public WriteWrapper_c
{
public:
	WriteWrapper_Disk_c ( CSphWriter & tWriter )
		: m_tWriter ( tWriter )
	{}

	void PutBytes ( const BYTE * pData, int iSize ) override
	{
		m_tWriter.PutBytes ( pData, iSize );
	}

	SphOffset_t	GetPos() const override
	{
		return m_tWriter.GetPos();
	}

	bool IsError() const override
	{
		return m_tWriter.IsError();
	}

private:
	CSphWriter & m_tWriter;
};

//////////////////////////////////////////////////////////////////////////

template<typename T>
class WriteWrapper_Mem_T : public WriteWrapper_c
{
public:
	WriteWrapper_Mem_T ( CSphTightVector<T> & tBuffer )
		: m_tBuffer ( tBuffer )
	{}

	void PutBytes ( const BYTE * pData, int iSize ) override
	{
		assert ( iSize % sizeof(T) == 0 );
		T * pNew = m_tBuffer.AddN ( iSize/sizeof(T) );
		memcpy ( pNew, pData, iSize );
	}

	SphOffset_t	GetPos() const override
	{
		return m_tBuffer.GetLength()*sizeof(T);
	}

	bool IsError() const override
	{
		return false;
	}

protected:
	CSphTightVector<T> & m_tBuffer;
};

//////////////////////////////////////////////////////////////////////////

bool IndexAlterHelper_c::Alter_AddRemoveRowwiseAttr ( const CSphSchema & tOldSchema, const CSphSchema & tNewSchema, const CSphRowitem * pDocinfo, DWORD uNumRows, const BYTE * pBlobPool, WriteWrapper_c & tSPAWriter,
	WriteWrapper_c & tSPBWriter, bool bAddAttr, const CSphString & sAttrName )
{
	if ( !pDocinfo && tOldSchema.GetRowSize() )
		return false;
	AddRemoveCtx_c tCtx ( tOldSchema, tNewSchema, pDocinfo, uNumRows, pBlobPool, tSPAWriter, tSPBWriter, sAttrName, *this );
	if ( bAddAttr )
		return tCtx.AddRowwiseAttr();
	else
		return tCtx.RemoveRowwiseAttr();
}


bool IndexAlterHelper_c::Alter_AddRemoveColumnar ( bool bAdd, const ISphSchema & tOldSchema, const ISphSchema & tNewSchema, columnar::Columnar_i * pColumnar, columnar::Builder_i * pBuilder, DWORD uRows, const CSphString & sIndex, CSphString & sError )
{
	std::string sErrorSTL;

	CSphVector<std::pair<std::unique_ptr<columnar::Iterator_i>,const CSphColumnInfo *>> dIterators;
	for ( int i = 0; i < tNewSchema.GetAttrsCount(); i++ )
	{
		const CSphColumnInfo & tNewAttr = tNewSchema.GetAttr(i);
		if ( !tNewAttr.IsColumnar() )
			continue;

		const CSphColumnInfo * pOldAttr = tOldSchema.GetAttr ( tNewAttr.m_sName.cstr() );
		if ( !pOldAttr )
		{
			dIterators.Add ( { nullptr, &tNewAttr } );
			continue;
		}

		assert(pColumnar);
		auto pIterator = CreateColumnarIterator ( pColumnar, tNewAttr.m_sName.cstr(), sErrorSTL );
		if ( !pIterator )
		{
			sError.SetSprintf ( "%s attribute to %s: %s", bAdd ? "adding" : "removing", sIndex.cstr(), sErrorSTL.c_str() );
			return false;
		}

		dIterators.Add ( { std::move (pIterator), pOldAttr } );
	}

	CSphVector<int64_t> dTmp;
	for ( RowID_t tRowID = 0; tRowID < uRows; tRowID++ )
	{
		for ( int iColumnarAttr = 0; iColumnarAttr < dIterators.GetLength(); iColumnarAttr++ )
		{
			auto & tIterator = dIterators[iColumnarAttr];
			assert(tIterator.second);
			if ( tIterator.first )
				SetColumnarAttr ( iColumnarAttr, tIterator.second->m_eAttrType, pBuilder, tIterator.first, tRowID, dTmp );
			else
				SetDefaultColumnarAttr ( iColumnarAttr, *tIterator.second, pBuilder, dTmp );
		}
	}

	if ( pBuilder && !pBuilder->Done(sErrorSTL) )
	{
		sError = sErrorSTL.c_str();
		return false;
	}

	return true;
}


bool Alter_AddRemoveFromSchema ( CSphSchema & tSchema, AttrAddRemoveCtx_t tCtx, AttrEngine_e eEngine, bool bAdd, CSphString & sError )
{
	if ( !bAdd )
		return RemoveFromSchema ( tSchema, tCtx.m_sName, tCtx.m_eType, sError );

	if ( CombineEngines ( eEngine, tCtx.m_eEngine )==AttrEngine_e::COLUMNAR )
		tCtx.m_uFlags |= CSphColumnInfo::ATTR_COLUMNAR;
	else
		tCtx.m_uFlags &= ~( CSphColumnInfo::ATTR_COLUMNAR_HASHES | CSphColumnInfo::ATTR_STORED );

	if ( tCtx.m_uFlags & CSphColumnInfo::ATTR_COLUMNAR )
	{
		if ( !IsColumnarLibLoaded() )
		{
			sError.SetSprintf ( "Unable to add columnar attribute '%s': columnar library not loaded", tCtx.m_sName.cstr() );
			return false;
		}

		if ( tCtx.m_eType==SPH_ATTR_JSON )
		{
			sError.SetSprintf ( "Unable to add columnar attribute '%s': JSON attribute type is not supported in columnar storage", tCtx.m_sName.cstr() );
			return false;
		}
	}

	AddToSchema ( tSchema, tCtx, sError );
	return true;
}


bool CSphIndex::AddRemoveField ( bool bAdd, const CSphString & sFieldName, DWORD uFieldFlags, CSphString & sError, const AttrAddRemoveCtx_t * pAttr )
{
	CSphSchema tSchema = m_tSchema;
	FieldAlter_t tAlter { bAdd, sFieldName, tSchema };
	auto & sLengthAttr = tAlter.m_sLength;
	const auto & tSettings = m_tSettings;
	if ( tSettings.m_bIndexFieldLens )
	{
		sLengthAttr.SetSprintf ( "%s_len", sFieldName.cstr() );
		const CSphColumnInfo * pLengthAttr = tSchema.GetAttr ( sLengthAttr.cstr() );
		if ( bAdd && pLengthAttr )
		{
			sError.SetSprintf ( "attribute %s conflicts with index_field_lengths=1; remove it", sLengthAttr.cstr() );
			return false;
		}

		if ( !bAdd && ( !pLengthAttr || pLengthAttr->m_eAttrType!=SPH_ATTR_TOKENCOUNT ) )
		{
			sError.SetSprintf ( "missing field length attribute '%s'", sLengthAttr.cstr() );
			return false;
		}
	}

	if ( bAdd )
	{
		if ( tSchema.GetFieldsCount() >= SPH_MAX_FIELDS )
		{
			sError.SetSprintf ( "Can not alter: table can't have more than %d full-text fields.", SPH_MAX_FIELDS );
			return false;
		}

		CSphColumnInfo tField;
		tField.m_sName = sFieldName;
		tField.m_uFieldFlags = uFieldFlags;
		tSchema.AddField ( tField );

		if ( !sLengthAttr.IsEmpty() )
		{
			// Token counts follow field order and must be appended after all existing attributes.
			CSphSchema tFlags = tSchema;
			tFlags.AddAttr ( CSphColumnInfo ( sLengthAttr.cstr(), SPH_ATTR_TOKENCOUNT ), false );
			tFlags.SetupFlags ( tSettings, false, nullptr );
			const auto & tLength = *tFlags.GetAttr ( sLengthAttr.cstr() );
			if ( tLength.IsColumnar() && !IsColumnarLibLoaded() )
			{
				sError = "unable to add field length attribute: columnar library not loaded";
				return false;
			}
			tSchema.AddAttr ( tLength, false );
		}
	}
	else
	{
		tSchema.RemoveField ( sFieldName.cstr() );
		if ( !sLengthAttr.IsEmpty() )
			tSchema.RemoveAttr ( sLengthAttr.cstr(), false );
	}

	if ( pAttr && !Alter_AddRemoveFromSchema ( tSchema, *pAttr, tSettings.m_eEngine, bAdd, sError ) )
		return false;

	const auto & tSource = bAdd ? tSchema : m_tSchema;
	if ( !sLengthAttr.IsEmpty() )
		tAlter.m_pLength = tSource.GetAttr ( sLengthAttr.cstr() );
	tAlter.m_pAttr = pAttr ? tSource.GetAttr ( sFieldName.cstr() ) : tAlter.m_pLength;
	return ApplyFieldAlter ( tAlter, sError );
}


void IndexAlterHelper_c::Alter_RemapFieldLengths ( const int64_t * pOld, int64_t * pNew, int iOldCount, int iRemoved )
{
	// ADD appends an empty field. DROP shifts the following fields left. RAM updates in place.
	assert ( iRemoved>=-1 && iRemoved<iOldCount && ( iRemoved>=0 || iOldCount<SPH_MAX_FIELDS ) );
	int iDst = pNew==pOld ? ( iRemoved<0 ? iOldCount : iRemoved ) : 0;
	for ( int i = iDst; i < iOldCount; ++i )
		if ( i!=iRemoved )
			pNew[iDst++] = pOld[i];

	pNew[iDst] = 0;
}


void IndexAlterHelper_c::Alter_AddRemoveFromDocstore ( DocstoreBuilder_i & tBuilder, const Docstore_i * pDocstore, DWORD uNumDocs, const CSphSchema & tNewSchema )
{
	struct Field_t
	{
		CSphString			m_sName;
		DocstoreDataType_e	m_eType = DOCSTORE_TEXT;
		int					m_iOldId = -1;
		int					m_iRsetId = -1;
	};

	CSphVector<DocstoreFieldDesc_t> dNewFields;
	CollectDocstoreFields ( tNewSchema, dNewFields );

	// entries are matched by name and type; whatever the old docstore lacks (e.g. chunk spans in a chunk
	// written before they existed) is stored empty
	CSphVector<Field_t> dStoredFields;
	for ( const auto & i : dNewFields )
	{
		int iFieldId = pDocstore ? pDocstore->GetFieldId ( i.m_sName, i.m_eType ) : -1;
		dStoredFields.Add ( { i.m_sName, i.m_eType, iFieldId, -1 } );
	}

	IntVec_t dStoredFieldIds;
	for ( auto & i : dStoredFields )
	{
		if ( i.m_iOldId>=0 )
		{
			i.m_iRsetId = dStoredFieldIds.GetLength();
			dStoredFieldIds.Add ( i.m_iOldId );
		}

		tBuilder.AddField ( i.m_sName, i.m_eType );
	}

	DocstoreDoc_t tOldDoc;
	DocstoreBuilder_i::Doc_t tNewDoc;
	tNewDoc.m_dFields.Resize ( dStoredFields.GetLength() );

	for ( RowID_t tRowID = 0; tRowID < uNumDocs; tRowID++ )
	{
		if ( pDocstore )
			tOldDoc = pDocstore->GetDoc ( tRowID, &dStoredFieldIds, -1, false );

		ARRAY_FOREACH ( i, dStoredFields )
		{
			const Field_t & tField = dStoredFields[i];
			if ( tField.m_iRsetId!=-1 )
				tNewDoc.m_dFields[i] = tOldDoc.m_dFields[tField.m_iRsetId];
			else
				tNewDoc.m_dFields[i] = {nullptr,0};
		}

		tBuilder.AddDoc ( tRowID, tNewDoc );
	}

	tBuilder.Finalize();
}

//////////////////////////////////////////////////////////////////////////

std::unique_ptr<WriteWrapper_c> CreateWriteWrapperDisk ( CSphWriter & tWriter )
{
	return std::make_unique<WriteWrapper_Disk_c>(tWriter);
}


std::unique_ptr<WriteWrapper_c> CreateWriteWrapperMem ( CSphTightVector<CSphRowitem> & dSPA )
{
	return std::make_unique<WriteWrapper_Mem_T<CSphRowitem>>(dSPA);
}


std::unique_ptr<WriteWrapper_c> CreateWriteWrapperMem ( CSphTightVector<BYTE> & dSPB )
{
	return std::make_unique<WriteWrapper_Mem_T<BYTE>>(dSPB);
}
