//
// Copyright (c) 2026, Manticore Software LTD (https://manticoresearch.com)
// All rights reserved
//
// This program is free software; you can redistribute it and/or modify
// it under the terms of the GNU General Public License. You should have
// received a copy of the GPL license along with this program; if you
// did not, you can find it at http://www.gnu.org/
//

#include "table_ops.h"

#include "searchdaemon.h"
#include "searchdha.h"
#include "searchdconfig.h"
#include "searchdreplication.h"
#include "daemon/frozen_table.h"
#include "daemon/sharding_recovery.h"
#include "sphinxrt.h"

bool CreateLocalTable ( const CSphString & sTable, const CreateTableSettings_t & tSettings, CSphString & sError )
{
	TableNameReservation_c tName;
	if ( !tName.Reserve ( sTable, NameUse_e::CREATE, sError ) || ( !IndexIsServed ( sTable ) && !FinishShardingChange ( sTable, tName, sError ) ) )
		return false;

	StrVec_t dWarnings;
	if ( !CheckCreateTable ( sTable, tSettings, sError ) || !CreateNewIndexConfigless ( sTable, tSettings, dWarnings, sError ) )
		return false;

	for ( const CSphString & sWarning : dWarnings )
		sphWarning ( "table '%s': %s", sTable.cstr(), sWarning.cstr() );

	return true;
}


bool IsDistrDefinitionAlter ( const SqlStmt_t & tStmt )
{
	const auto & dOpts = tStmt.m_tCreateTable.m_dOpts;
	return !dOpts.IsEmpty() && ( dOpts[0].m_sName=="local" || dOpts[0].m_sName=="agent" );
}


static DistributedIndexRefPtr_t MakeDistrDefinition ( const CSphString & sTable, const CreateTableSettings_t & tSettings, StrVec_t & dWarnings, CSphString & sError )
{
	if ( !CheckCreateTableSettings ( tSettings, sError ) )
		return {};

	std::unique_ptr<IndexSettingsContainer_i> pSettings { CreateIndexSettingsContainer() };
	pSettings->Add ( "type", "distributed" );
	if ( !pSettings->Populate ( tSettings, true ) )
	{
		sError = pSettings->GetError();
		return {};
	}

	return MakeDistributedIndex ( sTable.cstr(), pSettings->AsCfg(), sError, &dWarnings );
}


// the table stays served all the way: queries see either the old definition or the new one
static bool ReplaceDistrDefinition ( const CSphString & sTable, const DistributedIndex_t & tOld, const DistributedIndexRefPtr_t & pNew, CSphString & sError )
{
	DistributedIndexRefPtr_t pRestore { tOld.Clone() };
	// ALTER CLUSTER serves a new object with its mark, which this definition lacks
	if ( !g_pDistIndexes->Replace ( pNew, sTable, &tOld ) )
	{
		sError.SetSprintf ( "table '%s' was changed by another statement, ALTER is not done", sTable.cstr() );
		return false;
	}

	if ( SaveConfigInt ( sError ) )
		return true;

	g_pDistIndexes->Replace ( pRestore, sTable );
	return false;
}


void HandleMysqlAlterDistributed ( RowBuffer_i & tOut, const SqlStmt_t & tStmt, CSphString & sWarning )
{
	const CSphString & sTable = tStmt.m_sIndex;
	// two ALTERs of one table wait for each other, and DROP waits for them
	TableNameReservation_c tName;
	CSphString sError;
	if ( !tName.Reserve ( sTable, NameUse_e::CREATE, sError ) )
	{
		tOut.Error ( sError.cstr() );
		return;
	}

	auto pDist = GetDistr ( sTable );
	if ( !pDist && !GetServed ( sTable ) )
	{
		tOut.ErrorEx ( "Table %s doesn't exist", sTable.cstr() );
		return;
	}

	if ( AsShard ( pDist.Ptr() ) )
	{
		tOut.ErrorEx ( "table '%s' is sharded, ALTER of local and agent is not supported", sTable.cstr() );
		return;
	}

	if ( !pDist )
	{
		tOut.ErrorEx ( "Table %s should be distributed", sTable.cstr() );
		return;
	}

	if ( !pDist->m_sCluster.IsEmpty() )
	{
		tOut.ErrorEx ( "table '%s' is part of cluster %s, ALTER is not supported for tables in cluster", sTable.cstr(), pDist->m_sCluster.cstr() );
		return;
	}

	if ( IsDistrTableHasSystem ( *pDist, false ) )
	{
		tOut.ErrorEx ( "can not alter table '%s' because it contains system table", sTable.cstr() );
		return;
	}

	StrVec_t dWarnings;
	DistributedIndexRefPtr_t pNew = MakeDistrDefinition ( sTable, tStmt.m_tCreateTable, dWarnings, sError );
	if ( !pNew )
	{
		sError.SetSprintf ( "error adding table '%s': %s", sTable.cstr(), sError.cstr() );
		tOut.Error ( sError.cstr() );
		return;
	}

	if ( !ReplaceDistrDefinition ( sTable, *pDist, pNew, sError ) )
	{
		tOut.Error ( sError.cstr() );
		return;
	}

	sWarning = ConcatWarnings ( dWarnings );
	tOut.Ok ( 0, dWarnings.GetLength() );
}


static bool CheckRenameSource ( const CSphString & sFrom, const cServedIndexRefPtr_c & pFrom, CSphString & sError )
{
	auto pDist = pFrom ? cDistributedIndexRefPtr_t() : GetDistr ( sFrom );
	if ( !pFrom && !pDist )
		sError.SetSprintf ( "Source table %s not exists", sFrom.cstr() );
	else if ( AsShard ( pDist.Ptr() ) )
		sError.SetSprintf ( "table %s is sharded, can not issue RENAME", sFrom.cstr() );
	else if ( !pFrom || pFrom->m_eType!=IndexType_e::RT )
		sError.SetSprintf ( "Table %s should be RT", sFrom.cstr() );
	else if ( auto sCluster = IsPartOfCluster ( pFrom ) )
		sError.SetSprintf ( "table %s is part of cluster %s, can not issue RENAME", sFrom.cstr(), sCluster->cstr() );
	else
		return true;

	return false;
}


// false, with the error, when what is left of a sharded table of this name could not be removed: the next start
// would take the new table for a part of it
static bool ClearTargetName ( const CSphString & sTo, TableNameReservation_c & tName, CSphString & sError )
{
	return IndexIsServed ( sTo ) || FinishShardingChange ( sTo, tName, sError );
}


static bool RenameTable ( const CSphString & sFrom, const CSphString & sTo, bool bToQuoted, StrVec_t & dWarnings, CSphString & sError )
{
	// both names to the end, so that nothing is created in the directory which is being emptied. Other names go on
	TableNameReservation_c tNames;
	StrVec_t dNames;
	dNames.Add ( sFrom );
	dNames.Add ( sTo );
	if ( !tNames.Reserve ( dNames, NameUse_e::CREATE, sError ) )
		return false;

	cServedIndexRefPtr_c pFrom = GetServed ( sFrom );
	if ( !CheckRenameSource ( sFrom, pFrom, sError ) || !ClearTargetName ( sTo, tNames, sError ) )
		return false;

	if ( IndexIsServed ( sTo ) )
	{
		sError.SetSprintf ( "Destination table %s already exists", sTo.cstr() );
		return false;
	}

	if ( !CheckExistingTables ( sTo, false, bToQuoted, sError ) )
		return false;

	return MoveTableFiles ( sFrom, pFrom, sTo, dWarnings, sError );
}


void HandleMysqlRenameTable ( RowBuffer_i & tOut, const SqlStmt_t & tStmt, CSphString & sWarning )
{
	if ( !sphCheckWeCanModify ( tOut ) )
		return;

	if ( !IsConfigless() )
	{
		tOut.Error ( "RENAME TABLE requires data_dir to be set in the config file" );
		return;
	}

	CSphString sError;
	StrVec_t dWarnings;
	if ( !RenameTable ( tStmt.m_sIndex, tStmt.m_sStringParam, tStmt.m_tCreateTable.m_bNameQuoted, dWarnings, sError ) )
	{
		tOut.Error ( sError.cstr() );
		return;
	}

	sWarning = ConcatWarnings ( dWarnings );
	tOut.Ok ( 0, dWarnings.GetLength() );
}


// copies the files of a table, which stays frozen for that time while writes go on. Freezes are counted, so one
// taken by a backup survives
void HandleMysqlCopyTable ( RowBuffer_i & tOut, const SqlStmt_t & tStmt, CSphString & sWarning )
{
	if ( !sphCheckWeCanModify ( tOut ) )
		return;

	const CSphString & sFrom = tStmt.m_tCreateTable.m_sLike;
	const CSphString & sTo = tStmt.m_sIndex;

	if ( !IndexIsServed ( sFrom ) )
	{
		tOut.ErrorEx ( "Source table %s not exists", sFrom.cstr() );
		return;
	}

	auto fnTargetExists = [&]
	{
		if ( !IndexIsServed ( sTo ) )
			return false;

		if ( tStmt.m_tCreateTable.m_bIfNotExists )
			tOut.Ok();
		else
			tOut.ErrorEx ( "Destination table %s already exists", sTo.cstr() );
		return true;
	};

	if ( fnTargetExists() )
		return;

	// held as by IMPORT: the statement may be long, and only statements about this name are refused
	TableNameReservation_c tName;
	CSphString sError;
	if ( !tName.Reserve ( sTo, NameUse_e::IMPORT, sError ) )
	{
		tOut.Error ( sError.cstr() );
		return;
	}

	if ( fnTargetExists() )
		return;

	if ( !ClearTargetName ( sTo, tName, sError ) || !CheckExistingTables ( sTo, false, tStmt.m_tCreateTable.m_bNameQuoted, sError ) )
	{
		tOut.Error ( sError.cstr() );
		return;
	}

	auto pFrom = GetServed ( sFrom );
	if ( AsShard ( GetDistr ( sFrom ).Ptr() ) )
	{
		tOut.ErrorEx ( "Source table %s is sharded, can not copy it with data", sFrom.cstr() );
		return;
	}

	if ( !ServedDesc_t::IsMutable ( pFrom ) )
	{
		tOut.ErrorEx ( "Source table %s should be real-time or percolate", sFrom.cstr() );
		return;
	}

	StrVec_t dWarnings;
	bool bCopied = false;
	{
		FrozenTable_c tFrom ( sFrom, std::move ( pFrom ), "copy" );
		// no freeze when RENAME is taking the source away
		if ( !tFrom.Freeze() )
		{
			tOut.ErrorEx ( "Source table %s not exists", sFrom.cstr() );
			return;
		}

		// rows written since a user's FREEZE are only in memory, a copy of the files would not have them
		if ( !tFrom.AreFilesCurrent() )
		{
			tOut.ErrorEx ( "table '%s' is frozen, can not copy", sFrom.cstr() );
			return;
		}

		bCopied = CopyTableFiles ( tFrom, sTo, dWarnings, sError );
	}

	if ( !bCopied )
	{
		tOut.ErrorEx ( "unable to copy table '%s' to '%s': %s", sFrom.cstr(), sTo.cstr(), sError.cstr() );
		return;
	}

	sWarning = ConcatWarnings ( dWarnings );
	tOut.Ok ( 0, dWarnings.GetLength() );
}
