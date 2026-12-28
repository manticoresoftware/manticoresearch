//
// Copyright (c) 2026, Manticore Software LTD (https://manticoresearch.com)
// All rights reserved
//
// This program is free software; you can redistribute it and/or modify
// it under the terms of the GNU General Public License. You should have
// received a copy of the GPL license along with this program; if you
// did not, you can find it at http://www.gnu.org/
//

#pragma once

#include "searchdsql.h"
#include "searchdha.h"

struct ShardSpanRef_t
{
	int		m_iOff = -1;
	int		m_iLen = 0;
};

struct ShardMvaRef_t
{
	int		m_iOff = -1;
	int		m_iCount = 0;
};

struct ShardBufferedRow_t
{
	int				m_iAttrRowOff = -1;
	int				m_iColumnarOff = -1;
	ShardMvaRef_t	m_tMva;
	int				m_iFieldRefOff = -1;
	int				m_iStringRefOff = -1;
	bool			m_bReplace = false;
	int				m_iTxnOrdinal = -1;
};

struct ShardDocStorage_t
{
	CSphVector<BYTE>					m_dAttrRows;
	CSphVector<SphAttr_t>				m_dColumnar;
	CSphVector<int64_t>					m_dMvaPool;
	CSphVector<ShardSpanRef_t>			m_dFieldRefs;
	CSphVector<ShardSpanRef_t>			m_dStringRefs;
	CSphVector<BYTE>					m_dBlobPool;
	CSphVector<ShardBufferedRow_t>		m_dRows;

	void Cleanup();
};

struct ShardDeletePredicate_t
{
	CSphString							m_sQuery;
	CSphVector<CSphFilterSettings>		m_dFilters;
	CSphVector<FilterTreeItem_t>		m_dFilterTree;
	QueryType_e							m_eQueryType { QUERY_SQL };
};

enum class ShardTxnOp_e : BYTE
{
	ROW_WRITE = 0,
	DOC_DELETE,
	QUERY_DELETE
};

struct ShardBatchOp_t
{
	ShardTxnOp_e	m_eOp { ShardTxnOp_e::ROW_WRITE };
	int				m_iData = -1;
	int				m_iCount = 1;
};

struct ShardTargetBatch_t
{
	CSphString				m_sIndex;
	CSphString				m_sCluster;
	MultiAgentDescRefPtr_c	m_pAgent;
	AgentDesc_t				m_tPinnedAgent;
	int						m_iRouteId = -1;
	bool					m_bLocal = true;
	bool					m_bHasPinnedAgent = false;
	bool					m_bCommitted = false;
	CSphVector<int>			m_dRowIds;
	CSphVector<int64_t>		m_dDeleteDocids;
	CSphVector<ShardBatchOp_t> m_dOps;
};

struct ShardTxnOrderRef_t
{
	int				m_iTarget = -1;
	ShardTxnOp_e	m_eOp { ShardTxnOp_e::ROW_WRITE };
	int				m_iData = -1;
	int				m_iCount = 1;
};

struct ShardTxnState_t
{
	CSphString						m_sShard;
	int64_t							m_iShardInstance = 0;	// of the table object which the txn writes to
	SqlStmt_e						m_eWriteStmt { STMT_DUMMY };
	ShardDocStorage_t				m_tStorage;
	CSphVector<ShardDeletePredicate_t> m_dDeletePredicates;
	CSphVector<ShardTargetBatch_t>	m_dTargets;
	CSphVector<ShardTxnOrderRef_t>	m_dOrder;

	bool HasPendingData() const;
	void Cleanup();
};

class ClientSession_c;

bool IsHttpStmt ( const SqlStmt_t & tStmt );
bool CreateAttrMaps ( CSphVector<int> & dAttrSchema, CSphVector<int> & dFieldSchema, CSphVector<bool> & dFieldAttrs, const CSphSchema & tSchema, const StrVec_t & dStmtInsertSchema, StmtErrorReporter_i & tOut );
bool ConfigureRTPercolate ( CSphSchema & tSchema, CSphIndexSettings & tSettings, const char * szIndexName, const CSphConfigSection & hIndex, bool bWordDict, bool bPercolate, StrVec_t * pWarnings, CSphString & sError );

struct StringPtrTraits_t
{
	CSphVector<BYTE> m_dPackedData;
	CSphFixedVector<int> m_dOff { 0 };
	CSphVector<BYTE> m_dParserBuf;

	// remap offsets to string pointers
	void SavePointersTo ( VecTraits_T<const char *> & dStrings, bool bSkipInvalid=true ) const;
	void Reset ();
	BYTE * ReserveBlob ( int iBlobSize, int iOffset );
};

class AttributeConverter_c : public InsertDocData_c
{
public:
				AttributeConverter_c ( const CSphSchema & tSchema, const CSphVector<bool> & dFieldAttrs, CSphString & sError, CSphString & sWarning );

	bool		SetAttrValue ( int iCol, const SqlInsert_t & tVal, int iRow, int iQuerySchemaIdx, CSphString & sError );
	void		SetDefaultAttrValue ( int iCol );

	bool		SetFieldValue ( int iField, const SqlInsert_t & tVal, int iRow, int iQuerySchemaIdx );
	void		SetDefaultFieldValue ( int iField );

	void		NewRow();
	void		Finalize();

private:
	const CSphSchema &		m_tSchema;
	const CSphColumnInfo *	m_pDocId = nullptr;
	int						m_iUuidDocidAttr = -1;

	const CSphVector<bool> & m_dFieldAttrs;

	StringPtrTraits_t 		m_tStrings;
	StrVec_t				m_dTmpFieldStorage;
	CSphVector<float>		m_dTmpFloats;
	CSphVector<int>			m_dColumnarRemap;

	CSphString &			m_sError;
	CSphString &			m_sWarning;

	bool		String2JsonPack ( char * pStr, CSphVector<BYTE> & dBuf );

	bool		CheckStrings ( const CSphColumnInfo & tCol, const SqlInsert_t & tVal, int iCol, int iRow );
	bool		CheckJson ( const CSphColumnInfo & tCol, const SqlInsert_t & tVal );
	bool		CheckMVA ( const CSphColumnInfo & tCol, const SqlInsert_t & tVal, int iCol, int iRow );
	bool		ConvertFloatVecArray ( const CSphColumnInfo & tCol, const SqlInsert_t & tVal, const AttrValueVec_t & tAddVals, int iCol, int iRow );
};

// the document id of an INSERT value as AttributeConverter_c::SetAttrValue takes it; 0 asks for an auto-id there
bool ConvertInsertDocId ( const SqlInsert_t & tVal, int iRow, int iQuerySchemaIdx, uint64_t & uDocID, CSphString & sError );

ResultAndIndex_t AddShardIndex ( const char * szIndexName, const CSphConfigSection & hIndex, bool bLoadMeta, CSphString & sError, StrVec_t * pWarnings=nullptr, const ShardLayouts_t * pLayouts=nullptr );

/// give a shard table the parts named by the local= and agent= lines of hIndex. With bStored the definition was saved or
/// sent, and may name no parts while the table has no layout
bool SetShardParts ( ShardIndex_c & tShard, const char * szIndexName, const CSphConfigSection & hIndex, CSphString & sError, StrVec_t * pWarnings=nullptr, bool bStored=true );

/// set the current layout and count its version
void SetShardLayout ( ShardIndex_c & tShard, const ShardLayout_t & dLayout );

int GetShardTargetOrdinal ( const ShardIndex_c & tShard, int64_t iDocID );

bool EnsureNoPendingShardTxn ( const ClientSession_c & tSession, CSphString & sError );
void RollbackShardTxn ( ShardTxnState_t & tShardTxn );
bool CommitShardTxn ( ClientSession_c & tSession, CSphString & sError, CSphVector<int64_t> * pCommittedDocIDs = nullptr, int * pDeletedCount = nullptr, const ShardIndex_c * pStatement = nullptr );
void HandleCommandShardWrite ( GenericOutputBuffer_c & tOut, WORD uVer, InputBuffer_c & tReq );
void SendShardWriteRequestPreamble ( ISphOutputBuffer & tOut, DWORD uHeartbeatIntervalMs, const CSphString & sTargetName );
/// a sharded table made with shards= takes statements with and without the name of its cluster
bool ValidateShardCluster ( const SqlStmt_t & tStmt, const ShardIndex_c & tShard );

/// false when the table is only prepared, so that there is no shard to write to
bool CheckShardWritable ( const ShardIndex_c & tShard, const CSphString & sTable, CSphString & sError );
bool AddDocumentShard ( const SqlStmt_t & tStmt, const ShardIndex_c & tShard, StmtErrorReporter_i & tOut, int & iAffectedRows );
bool DeleteDocumentShard ( const SqlStmt_t & tStmt, const ShardIndex_c & tShard, StmtErrorReporter_i & tOut, int & iAffectedRows );

/// where an UPDATE goes: to the shards of the ids it names, or to all of them. A shard which is not on this node gets it on
/// one of its nodes, and replication brings it to the others
void GetShardUpdateTargets ( const SqlStmt_t & tStmt, const ShardIndex_c & tShard, StrVec_t & dLocal, VecRefPtrsAgentConn_t & dAgents );
