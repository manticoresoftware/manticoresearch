//
// Copyright (c) 2017-2026, Manticore Software LTD (https://manticoresearch.com)
// All rights reserved
//
// This program is free software; you can redistribute it and/or modify
// it under the terms of the GNU General Public License. You should have
// received a copy of the GPL license along with this program; if you
// did not, you can find it at http://www.gnu.org/
//

#include "es_compat.h"
#include "auth/auth_perms.h"
#include "search_handler.h"
#include "searchdsql.h"
#include "searchdconfig.h"
#include "sphinxjsonquery.h"
#include "table_ops.h"
#include "table_rows.h"
#include "digest_sha256.h"
#include "http/es_replies.h"

static const char * const ES_ENTITY_TABLE = "system.kibana_entities";
static const char * const ES_ALIAS_TABLE = "system.kibana_aliases";
static const char * const ES_TEMPLATE_TABLE = "system.kibana_templates";

static const char * const KIBANA_ALIAS = ".kibana";
static const char * const KIBANA_TASK_MANAGER_ALIAS = ".kibana_task_manager";

static constexpr int ES_MAX_ROWS = 1000;

EsReply_t EsOk ( const EsJson_t & tBody )
{
	return { EHTTP_STATUS::_200, tBody.dump ( -1, ' ', false, EsJson_t::error_handler_t::replace ) };
}

EsReply_t EsError ( EHTTP_STATUS eStatus, const char * szError )
{
	EsReply_t tReply = EsOk ( { { "error", szError } } );
	tReply.m_eStatus = eStatus;
	return tReply;
}

static EsReply_t EsBadRequest ( const CSphString & sError )
{
	return EsError ( EHTTP_STATUS::_400, sError.cstr() );
}

static bool ParseEsObject ( Str_t sBody, EsJson_t & tRes )
{
	tRes = EsJson_t::parse ( sBody.first, sBody.first+sBody.second, nullptr, false );
	return tRes.is_object();
}

static const char * EsString ( const EsJson_t & tObj, const char * szKey )
{
	auto tIt = tObj.find ( szKey );
	return tIt!=tObj.end() && tIt->is_string() ? tIt->get_ptr<const std::string *>()->c_str() : "";
}

//////////////////////////////////////////////////////////////////////////
// storage

// 60 bits of the hash, so that the same key always goes to the same document
static DocID_t EsDocid ( const CSphString & sIndex, const CSphString & sId )
{
	std::string sKey = sIndex.scstr();
	sKey.push_back ( '\0' );
	sKey += sId.scstr();
	const HASH256_t dHash = CalcBinarySHA2 ( sKey.data(), (int)sKey.size() );
	uint64_t uDocid = 0;
	for ( int i=0; i<8; ++i )
		uDocid = ( uDocid<<8 ) | dHash[i];

	return (DocID_t)Max ( uDocid>>4, (uint64_t)1 );
}

struct EsColumn_t
{
	const char *	m_szName;
	ESphAttr		m_eAttr;	///< SPH_ATTR_NONE when the column is a field only
	bool			m_bField;
};

static bool CreateEsSystemTable ( const char * szTable, const VecTraits_T<const EsColumn_t> & dColumns, const char * szOption, CSphString & sError )
{
	if ( GetServed ( szTable ) )
		return true;

	if ( !IsConfigless() )
	{
		sError = "Elasticsearch-compatible storage requires RT mode";
		return false;
	}

	if ( !sphCheckWeCanModify ( sError ) )
		return false;

	CreateTableSettings_t tSettings;
	tSettings.m_bIfNotExists = true;
	for ( const EsColumn_t & tColumn : dColumns )
	{
		if ( tColumn.m_eAttr!=SPH_ATTR_NONE )
		{
			auto & tAttr = tSettings.m_dAttrs.Add().m_tAttr;
			tAttr.m_sName = tColumn.m_szName;
			tAttr.m_eAttrType = tColumn.m_eAttr;
		}
		if ( tColumn.m_bField )
			tSettings.AddField ( tColumn.m_szName, CSphColumnInfo::FIELD_INDEXED | ( tColumn.m_eAttr==SPH_ATTR_NONE ? CSphColumnInfo::FIELD_STORED : 0 ) );
	}

	if ( szOption )
		tSettings.m_dOpts.Add ( { szOption, "2" } );

	return CreateLocalTable ( szTable, tSettings, sError );
}

static bool CreateEsEntityTable ( CSphString & sError )
{
	static const EsColumn_t dColumns[] = { { "_id", SPH_ATTR_STRING, false }, { "_index", SPH_ATTR_STRING, false }, { "_index_alias", SPH_ATTR_STRING, false },
		{ "_type", SPH_ATTR_STRING, false }, { "_source", SPH_ATTR_JSON, false } };
	return CreateEsSystemTable ( ES_ENTITY_TABLE, { dColumns, (int)std::size ( dColumns ) }, nullptr, sError );
}

bool RunEsSearch ( const std::string & sRequest, CSphString & sReply, CSphString & sError, const CSphFilterSettings * pFilter, int iCutoff )
{
	ParsedJsonQuery_t tParsed;
	tParsed.m_tQuery.m_eQueryType = QUERY_JSON;
	tParsed.m_tQuery.m_sRawQuery = sRequest.c_str();
	if ( !sphParseJsonQuery ( JsonObj_c ( sRequest.c_str() ), tParsed ) )
	{
		sError = TlsMsg::szError();
		return false;
	}

	if ( iCutoff>0 )
		tParsed.m_tQuery.m_iCutoff = iCutoff;
	if ( pFilter )
		tParsed.m_tQuery.m_dFilters.Add ( *pFilter );

	auto tHandler = CreateMsearchHandler ( sphCreateJsonQueryParser(), QUERY_JSON, tParsed, sError );
	if ( !sError.IsEmpty() )
		return false;

	tHandler.RunQueries();
	const AggrResult_t & tResult = tHandler.m_dAggrResults.First();
	if ( !tResult.m_iSuccesses )
	{
		sError = tResult.m_sError;
		return false;
	}

	sReply = sphEncodeResultJson ( tHandler.m_dAggrResults, tParsed.m_tQuery, nullptr, ResultSetFormat_e::MntSearch );
	return true;
}

// rows of a table as {"_id":docid,"_source":{columns}}; no rows when the table is absent
static bool SelectEsRows ( const char * szTable, const EsJson_t & tFilter, EsJson_t & dRows, CSphString & sError )
{
	dRows = EsJson_t::array();
	if ( !GetServed ( szTable ) )
		return true;

	EsJson_t tRequest = { { "table", szTable }, { "limit", ES_MAX_ROWS }, { "max_matches", ES_MAX_ROWS } };
	if ( !tFilter.is_null() )
		tRequest["query"] = tFilter;
	// values from the URL may be invalid UTF-8
	const std::string sRequest = tRequest.dump ( -1, ' ', false, EsJson_t::error_handler_t::replace );

	CSphString sReply;
	if ( !RunEsSearch ( sRequest, sReply, sError ) )
		return false;

	const EsJson_t tReply = EsJson_t::parse ( sReply.cstr(), nullptr, false );
	if ( !tReply.is_object() || !tReply.contains ( "hits" ) )
	{
		sError.SetSprintf ( "unreadable rows of table '%s'", szTable );
		return false;
	}

	dRows = tReply["hits"]["hits"];
	return true;
}

static EsJson_t EsEquals ( const char * szColumn, const char * szValue )
{
	return { { "equals", { { szColumn, szValue } } } };
}

// a zero docid takes the next free one
static bool StoreEsRow ( const char * szTable, DocID_t tDocid, const EsJson_t & tDoc, bool bReplace, CSphString & sError )
{
	EsJson_t tRow = { { "table", szTable } };
	if ( tDocid )
		tRow["id"] = tDocid;
	tRow["doc"] = tDoc;
	const std::string sRow = tRow.dump ( -1, ' ', false, EsJson_t::error_handler_t::replace );
	return InsertDoc ( Str_t { sRow.c_str(), (int)sRow.length() }, bReplace, sError );
}

static bool DeleteEsRow ( const char * szTable, DocID_t tDocid, CSphString & sError )
{
	SqlStmt_t tStmt;
	tStmt.m_sIndex = szTable;
	tStmt.m_tQuery.m_sIndexes = szTable;
	tStmt.m_tQuery.m_dFilters.Add ( MakeDocIdFilter ( tDocid, false ) );

	std::unique_ptr<StmtErrorReporter_i> pReporter ( CreateHttpErrorReporter() );
	sphHandleMysqlDelete ( *pReporter, tStmt, Str_t() );
	if ( !pReporter->IsError() )
		return true;

	sError = pReporter->GetError();
	return false;
}

//////////////////////////////////////////////////////////////////////////
// aliases

bool LoadEsAliases ( CSphVector<EsAlias_t> & dAliases, CSphString & sError )
{
	EsJson_t dRows;
	if ( !SelectEsRows ( ES_ALIAS_TABLE, EsJson_t(), dRows, sError ) )
		return false;

	for ( const auto & tRow : dRows )
		dAliases.Add ( { EsString ( tRow["_source"], "index" ), EsString ( tRow["_source"], "alias" ), tRow["_id"].get<DocID_t>() } );

	return true;
}

bool ParseEsAliasRequest ( Str_t sBody, CSphString & sIndex, CSphString & sAlias, CSphString & sError )
{
	EsJson_t tRequest;
	if ( !ParseEsObject ( sBody, tRequest ) || !tRequest.contains ( "actions" ) || !tRequest["actions"].is_array() )
	{
		sError = "Cannot parse request";
		return false;
	}

	// only the first addition is used
	for ( const auto & tAction : tRequest["actions"] )
		if ( tAction.is_object() && tAction.contains ( "add" ) && tAction["add"].is_object() )
		{
			sIndex = EsString ( tAction["add"], "index" );
			sAlias = EsString ( tAction["add"], "alias" );
			if ( sIndex.IsEmpty() || sAlias.IsEmpty() )
				break;
			return true;
		}

	sError = "Unknown error on alias creation";
	return false;
}

// Kibana expects its index to have settings as soon as it has got its alias
static bool StoreKibanaSettings ( const CSphString & sIndex, const CSphString & sAlias, CSphString & sError );

EsReply_t AddEsAlias ( const CSphString & sIndex, const CSphString & sAlias )
{
	if ( !GetServed ( sIndex ) && !GetDistr ( sIndex ) )
	{
		CSphString sError;
		sError.SetSprintf ( "Index '%s' does not exist", sIndex.cstr() );
		return EsBadRequest ( sError );
	}

	CSphString sError;
	static const EsColumn_t dColumns[] = { { "index", SPH_ATTR_NONE, true }, { "alias", SPH_ATTR_NONE, true } };
	if ( !CreateEsSystemTable ( ES_ALIAS_TABLE, { dColumns, (int)std::size ( dColumns ) }, "min_infix_len", sError ) )
		return EsBadRequest ( sError );

	CSphVector<EsAlias_t> dAliases;
	if ( !LoadEsAliases ( dAliases, sError ) )
		return EsBadRequest ( sError );

	// an index has one alias; rows stored before may have automatic ids
	const EsAlias_t * pOld = nullptr;
	for ( const EsAlias_t & tAlias : dAliases )
		if ( tAlias.m_sIndex==sIndex )
			pOld = &tAlias;

	const bool bKibana = sAlias==KIBANA_ALIAS || sAlias==KIBANA_TASK_MANAGER_ALIAS;
	if ( !pOld && bKibana && !StoreKibanaSettings ( sIndex, sAlias, sError ) )
		return EsBadRequest ( sError );

	const DocID_t tDocid = pOld ? pOld->m_tDocid : EsDocid ( sIndex, sIndex );
	if ( !StoreEsRow ( ES_ALIAS_TABLE, tDocid, { { "index", sIndex.cstr() }, { "alias", sAlias.cstr() } }, true, sError ) )
		return EsBadRequest ( sError );

	return EsOk ( { { "acknowledged", "true" } } );
}

EsReply_t GetEsAlias ( const CSphString & sAlias )
{
	CSphString sError;
	CSphVector<EsAlias_t> dAliases;
	if ( !LoadEsAliases ( dAliases, sError ) )
		return EsBadRequest ( sError );

	EsJson_t tRes;
	for ( const EsAlias_t & tAlias : dAliases )
		if ( tAlias.m_sAlias==sAlias && CanReadTable ( tAlias.m_sIndex ) )
			tRes[tAlias.m_sIndex.cstr()]["aliases"][sAlias.cstr()] = EsJson_t::object();

	// clients expect an empty list when there is no such alias
	return EsOk ( tRes.is_null() ? EsJson_t::array() : tRes );
}

EsReply_t GetKibanaIndex ( const CSphString & sAlias )
{
	CSphString sError;
	EsJson_t dRows;
	const EsJson_t tFilter = { { "bool", { { "must", { EsEquals ( "_index_alias", sAlias.cstr() ), EsEquals ( "_type", "settings" ) } } } } };
	if ( !SelectEsRows ( ES_ENTITY_TABLE, tFilter, dRows, sError ) )
		return EsBadRequest ( sError );

	EsJson_t tRes;
	for ( const auto & tRow : dRows )
	{
		const EsJson_t & tColumns = tRow["_source"];
		EsJson_t & tIndex = tRes[EsString ( tColumns, "_index" )];
		tIndex["aliases"][sAlias.cstr()] = EsJson_t::object();
		if ( tColumns["_source"].is_object() )
			for ( const auto & tItem : tColumns["_source"].items() )
				tIndex[tItem.key()] = tItem.value();
	}

	if ( !tRes.is_null() )
		return EsOk ( tRes );

	CSphString sReason;
	sReason.SetSprintf ( "no such index [%s]", sAlias.cstr() );
	const EsJson_t tCause = { { "index", sAlias.cstr() }, { "index_uuid", "_na_" }, { "reason", sReason.cstr() }, { "resource.id", sAlias.cstr() },
		{ "resource.type", "index_or_alias" }, { "type", "index_not_found_exception" } };
	const EsJson_t tError = { { "index", sAlias.cstr() }, { "index_uuid", "_na_" }, { "reason", sReason.cstr() }, { "resource.id", sAlias.cstr() },
		{ "resource.type", "index_or_alias" }, { "root_cause", EsJson_t::array ( { tCause } ) }, { "type", "index_not_found_exception" } };
	EsReply_t tReply = EsOk ( { { "error", tError }, { "status", 404 } } );
	tReply.m_eStatus = EHTTP_STATUS::_404;
	return tReply;
}

//////////////////////////////////////////////////////////////////////////
// saved objects

struct EsEntity_t
{
	CSphString	m_sIndex;
	CSphString	m_sAlias;
	CSphString	m_sId;
	CSphString	m_sType;	///< the part of the id before ':'
	EsJson_t	m_dRows;	///< stored rows with this id, the current one first

	bool Load ( CSphString & sError );
};

bool EsEntity_t::Load ( CSphString & sError )
{
	const char * szColon = strchr ( m_sId.scstr(), ':' );
	if ( szColon )
		m_sType.SetBinary ( m_sId.cstr(), int ( szColon-m_sId.cstr() ) );
	else
		m_sType = m_sId;

	// "_index" is not the same in every stored row of one object, so rows are found by the alias
	const EsJson_t tFilter = { { "bool", { { "must", { EsEquals ( "_id", m_sId.scstr() ), EsEquals ( "_index_alias", m_sAlias.scstr() ) } } } } };
	if ( !SelectEsRows ( ES_ENTITY_TABLE, tFilter, m_dRows, sError ) )
		return false;

	// rows which older versions stored by /_bulk have an empty "_index"; a row which has one supersedes them
	std::stable_partition ( m_dRows.begin(), m_dRows.end(), [] ( const EsJson_t & tRow ) { return *EsString ( tRow["_source"], "_index" )!='\0'; } );

	const auto fnHasIndex = [this] ( const EsJson_t & tRow ) { return m_sIndex==EsString ( tRow["_source"], "_index" ); };
	if ( !m_dRows.empty() && std::none_of ( m_dRows.begin(), m_dRows.end(), fnHasIndex ) )
	{
		const char * szStored = EsString ( m_dRows[0]["_source"], "_index" );
		if ( *szStored )
			m_sIndex = szStored;
	}

	return true;
}

// OpenSearch Dashboards versions end at 3.x, compatible Kibana versions start at 6.x
static bool IsOpenSearch()
{
	const int iFirstKibanaMajor = 6;
	return atoi ( GetKibanaVersion().cstr() )<iFirstKibanaMajor;
}

static bool FindEsEntity ( const CSphString & sAlias, const CSphString & sId, EsEntity_t & tEntity, CSphString & sError )
{
	tEntity.m_sAlias = sAlias;
	tEntity.m_sId = sId;
	CSphString sTable = sAlias;

	CSphVector<EsAlias_t> dAliases;
	if ( !LoadEsAliases ( dAliases, sError ) )
		return false;

	for ( const EsAlias_t & tAlias : dAliases )
		if ( tAlias.m_sAlias==sAlias )
			sTable = tAlias.m_sIndex;

	// OpenSearch Dashboards expects its objects under the aliased table, Kibana under the name it used
	tEntity.m_sIndex = IsOpenSearch() ? sTable : sAlias;

	return tEntity.Load ( sError );
}

static bool StoreEsEntity ( const EsEntity_t & tEntity, const EsJson_t & tSource, bool bCreateOnly, CSphString & sError )
{
	if ( !CreateEsEntityTable ( sError ) )
		return false;

	const DocID_t tDocid = EsDocid ( tEntity.m_sIndex, tEntity.m_sId );
	for ( const auto & tRow : tEntity.m_dRows )
		if ( tRow["_id"].get<DocID_t>()!=tDocid && !DeleteEsRow ( ES_ENTITY_TABLE, tRow["_id"].get<DocID_t>(), sError ) )
			return false;

	const EsJson_t tDoc = { { "_id", tEntity.m_sId.cstr() }, { "_index", tEntity.m_sIndex.cstr() }, { "_index_alias", tEntity.m_sAlias.cstr() },
		{ "_type", tEntity.m_sType.cstr() }, { "_source", tSource.dump ( -1, ' ', false, EsJson_t::error_handler_t::replace ) } };
	return StoreEsRow ( ES_ENTITY_TABLE, tDocid, tDoc, !bCreateOnly, sError );
}

static bool StoreKibanaSettings ( const CSphString & sIndex, const CSphString & sAlias, CSphString & sError )
{
	const char * szSettings = szEsTaskManagerSettings;
	if ( sAlias==KIBANA_ALIAS )
	{
		if ( GetKibanaVersion()=="3.4.0" )
			szSettings = szEsKibanaSettings340;
		else if ( GetKibanaVersion()=="7.6.0" )
			szSettings = szEsKibanaSettings760;
		else
		{
			sError.SetSprintf ( "Unknown Kibana version requested %s", GetKibanaVersion().cstr() );
			return false;
		}
	}

	EsJson_t tSettings = EsJson_t::parse ( szSettings );
	CSphString sUuid;
	sUuid.SetSprintf ( "%08x%08x", sphRand(), sphRand() );
	tSettings["settings"]["index"]["created"] = (int64_t)time ( nullptr );
	tSettings["settings"]["index"]["uuid"] = sUuid.cstr();

	EsEntity_t tEntity;
	tEntity.m_sIndex = sIndex;
	tEntity.m_sAlias = sAlias;
	tEntity.m_sId.SetSprintf ( "settings:%s", sIndex.cstr() );
	return tEntity.Load ( sError ) && StoreEsEntity ( tEntity, tSettings, false, sError );
}

static EsJson_t EsWriteReply ( const EsEntity_t & tEntity, const char * szResult )
{
	return { { "_id", tEntity.m_sId.cstr() }, { "_index", tEntity.m_sIndex.cstr() }, { "_primary_term", 1 }, { "_seq_no", 0 },
		{ "_shards", { { "failed", 0 }, { "successful", 1 }, { "total", 1 } } }, { "_type", "_doc" }, { "_version", 1 }, { "result", szResult } };
}

static EsReply_t EsVersionConflict ( const EsEntity_t & tEntity )
{
	CSphString sReason;
	sReason.SetSprintf ( "[%s]: version conflict, document already exists (current version [1])", tEntity.m_sId.cstr() );
	const EsJson_t tCause = { { "type", "version_conflict_engine_exception" }, { "reason", sReason.cstr() }, { "index_uuid", "_na_" },
		{ "shard", "0" }, { "index", tEntity.m_sIndex.cstr() } };

	EsJson_t tError = { { "root_cause", EsJson_t::array ( { tCause } ) } };
	for ( const auto & tItem : tCause.items() )
		tError[tItem.key()] = tItem.value();

	EsReply_t tReply = EsOk ( { { "error", tError }, { "status", 409 } } );
	tReply.m_eStatus = EHTTP_STATUS::_409;
	return tReply;
}

// visualizations follow an imported index pattern to the one Kibana writes with the same title
static bool LinkImportedPattern ( const EsEntity_t & tPattern, const EsJson_t & tSource, CSphString & sError );

EsReply_t WriteEsEntity ( const CSphString & sAlias, const CSphString & sId, Str_t sBody, bool bCreateOnly )
{
	EsJson_t tSource;
	if ( !ParseEsObject ( sBody, tSource ) )
		return EsError ( EHTTP_STATUS::_400, "Cannot parse request" );

	CSphString sError;
	EsEntity_t tEntity;
	if ( !FindEsEntity ( sAlias, sId, tEntity, sError ) )
		return EsBadRequest ( sError );

	const bool bExists = !tEntity.m_dRows.empty();
	if ( bCreateOnly && bExists )
		return EsVersionConflict ( tEntity );

	if ( !StoreEsEntity ( tEntity, tSource, bCreateOnly, sError ) )
	{
		// somebody else may have created the object after the check above
		CSphString sCheckError;
		if ( bCreateOnly && tEntity.Load ( sCheckError ) && !tEntity.m_dRows.empty() )
			return EsVersionConflict ( tEntity );
		return EsBadRequest ( sError );
	}

	if ( !LinkImportedPattern ( tEntity, tSource, sError ) )
		return EsBadRequest ( sError );

	return EsOk ( EsWriteReply ( tEntity, bExists ? "updated" : "created" ) );
}

static EsJson_t EsFoundDoc ( const char * szId, const char * szIndex, const EsJson_t & tSource )
{
	return { { "_id", szId }, { "_index", szIndex }, { "_primary_term", 1 }, { "_seq_no", 0 }, { "_source", tSource },
		{ "_type", "_doc" }, { "_version", 1 }, { "found", true } };
}

EsReply_t GetEsEntity ( const CSphString & sAlias, const CSphString & sId )
{
	CSphString sError;
	EsEntity_t tEntity;
	if ( !FindEsEntity ( sAlias, sId, tEntity, sError ) )
		return EsBadRequest ( sError );

	if ( tEntity.m_dRows.empty() )
		return EsOk ( { { "_id", sId.cstr() }, { "_index", tEntity.m_sIndex.cstr() }, { "_type", "_doc" }, { "found", false } } );

	return EsOk ( EsFoundDoc ( sId.cstr(), tEntity.m_sIndex.cstr(), tEntity.m_dRows[0]["_source"]["_source"] ) );
}

EsReply_t DeleteEsEntity ( const CSphString & sAlias, const CSphString & sId )
{
	CSphString sError;
	EsEntity_t tEntity;
	if ( !FindEsEntity ( sAlias, sId, tEntity, sError ) )
		return EsBadRequest ( sError );

	for ( const auto & tRow : tEntity.m_dRows )
		if ( !DeleteEsRow ( ES_ENTITY_TABLE, tRow["_id"].get<DocID_t>(), sError ) )
			return EsBadRequest ( sError );

	EsReply_t tReply = EsOk ( EsWriteReply ( tEntity, tEntity.m_dRows.empty() ? "not_found" : "deleted" ) );
	if ( tEntity.m_dRows.empty() )
		tReply.m_eStatus = EHTTP_STATUS::_404;
	return tReply;
}

// a shallow merge: the keys of object values are merged, any other value is replaced
static void MergeEsSource ( EsJson_t & tStored, const EsJson_t & tChange )
{
	for ( const auto & tItem : tChange.items() )
	{
		EsJson_t & tOld = tStored[tItem.key()];
		if ( tItem.value().is_object() && tOld.is_object() )
			tOld.update ( tItem.value() );
		else
			tOld = tItem.value();
	}
}

EsReply_t UpdateEsEntity ( const CSphString & sAlias, const CSphString & sId, Str_t sBody )
{
	EsJson_t tRequest;
	if ( !ParseEsObject ( sBody, tRequest ) || tRequest.empty() || !tRequest.begin()->is_object() )
		return EsError ( EHTTP_STATUS::_400, "Cannot parse request" );

	const EsJson_t & tChange = tRequest.contains ( "doc" ) ? tRequest["doc"] : tRequest;
	if ( !tChange.is_object() )
		return EsError ( EHTTP_STATUS::_400, "Cannot parse request" );

	CSphString sError;
	EsEntity_t tEntity;
	if ( !FindEsEntity ( sAlias, sId, tEntity, sError ) )
		return EsBadRequest ( sError );

	const bool bNew = tEntity.m_dRows.empty();
	EsJson_t tSource = EsJson_t::object();
	if ( !bNew && tEntity.m_dRows[0]["_source"]["_source"].is_object() )
		tSource = tEntity.m_dRows[0]["_source"]["_source"];
	MergeEsSource ( tSource, tChange );

	if ( !StoreEsEntity ( tEntity, tSource, false, sError ) || ( bNew && !LinkImportedPattern ( tEntity, tSource, sError ) ) )
		return EsBadRequest ( sError );

	// Kibana reads back the first object of its request
	EsJson_t tUpdated = *tRequest.begin();
	const std::string sType = tUpdated.empty() ? std::string() : tUpdated.begin().key();
	if ( !tUpdated.contains ( "references" ) )
		tUpdated["references"] = EsJson_t::array();
	if ( !tUpdated.contains ( "type" ) )
		tUpdated["type"] = sType;

	EsJson_t tReply = EsWriteReply ( tEntity, "updated" );
	tReply["get"] = { { "_primary_term", 1 }, { "_seq_no", 0 }, { "_source", tUpdated }, { "found", true } };
	return EsOk ( tReply );
}

//////////////////////////////////////////////////////////////////////////
// import of saved objects through /_bulk

// Kibana writes the title of an index pattern under the object type or, in its export format, under "attributes"
static std::string EsPatternTitle ( const EsJson_t & tSource )
{
	for ( const char * szKey : { "index-pattern", "attributes" } )
		if ( tSource.is_object() && tSource.contains ( szKey ) && tSource[szKey].is_object() )
			return EsString ( tSource[szKey], "title" );

	return "";
}

// id of the object a saved object refers to in its first reference, or an empty string
static std::string EsFirstReference ( const EsJson_t & tSource )
{
	if ( !tSource.is_object() || !tSource.contains ( "references" ) || !tSource["references"].is_array() || tSource["references"].empty() || !tSource["references"][0].is_object() )
		return "";

	return EsString ( tSource["references"][0], "id" );
}

// id, without the type, of a stored index pattern of the given kind with the given title
static bool FindEsPattern ( const char * szType, const std::string & sTitle, std::string & sFound, CSphString & sError )
{
	EsJson_t dRows;
	if ( sTitle.empty() || !SelectEsRows ( ES_ENTITY_TABLE, EsEquals ( "_type", szType ), dRows, sError ) )
		return sTitle.empty();

	for ( const auto & tRow : dRows )
		if ( EsPatternTitle ( tRow["_source"]["_source"] )==sTitle )
		{
			const std::string sId = EsString ( tRow["_source"], "_id" );
			sFound = sId.substr ( sId.find ( ':' ) + 1 );
			break;
		}

	return true;
}

// points visualizations which use an imported index pattern to the stored pattern of the same title
static bool ReplaceEsPatternRefs ( const std::string & sImported, const std::string & sStored, CSphString & sError )
{
	EsJson_t dRows;
	if ( !SelectEsRows ( ES_ENTITY_TABLE, EsEquals ( "_type", "visualization" ), dRows, sError ) )
		return false;

	for ( const auto & tRow : dRows )
	{
		EsJson_t tColumns = tRow["_source"];
		if ( EsFirstReference ( tColumns["_source"] )!=sImported )
			continue;

		tColumns["_source"]["references"][0]["id"] = sStored;
		tColumns["_source"] = tColumns["_source"].dump ( -1, ' ', false, EsJson_t::error_handler_t::replace );
		if ( !StoreEsRow ( ES_ENTITY_TABLE, tRow["_id"].get<DocID_t>(), tColumns, true, sError ) )
			return false;
	}

	return true;
}

static bool LinkImportedPattern ( const EsEntity_t & tPattern, const EsJson_t & tSource, CSphString & sError )
{
	if ( tPattern.m_sType!="index-pattern" )
		return true;

	std::string sImported;
	if ( !FindEsPattern ( "import", EsPatternTitle ( tSource ), sImported, sError ) )
		return false;

	const char * szColon = strchr ( tPattern.m_sId.scstr(), ':' );
	return sImported.empty() || ReplaceEsPatternRefs ( sImported, szColon ? szColon+1 : "", sError );
}

// an imported visualization or dashboard may name an imported copy of a pattern which is already stored
static bool RelinkEsPattern ( EsJson_t & tObject, CSphString & sError )
{
	const std::string sReference = EsFirstReference ( tObject );
	if ( sReference.empty() )
		return true;

	EsJson_t dRows;
	if ( !SelectEsRows ( ES_ENTITY_TABLE, EsEquals ( "_id", ( "index-pattern:" + sReference ).c_str() ), dRows, sError ) )
		return false;

	std::string sStored;
	if ( !dRows.empty() && !FindEsPattern ( "index-pattern", EsPatternTitle ( dRows[0]["_source"]["_source"] ), sStored, sError ) )
		return false;

	if ( !sStored.empty() )
		tObject["references"][0]["id"] = sStored;
	return true;
}

static bool ImportEsObject ( EsJson_t tObject, const CSphString & sActionId, bool & bImported, CSphString & sError )
{
	bImported = false;
	const std::string sType = tObject.is_object() ? EsString ( tObject, "type" ) : "";
	const bool bPattern = sType=="index-pattern";
	if ( !( bPattern || sType=="visualization" || sType=="dashboard" ) )
		return true;

	std::string sImportedId = EsString ( tObject, "id" );
	const bool bExported = !sImportedId.empty();
	if ( !bExported )
	{
		// Kibana names its own objects only in the action, with the type in front of the id
		const std::string sPrefix = sType + ":";
		sImportedId = sActionId.scstr();
		if ( !sImportedId.compare ( 0, sPrefix.size(), sPrefix ) )
			sImportedId.erase ( 0, sPrefix.size() );
	}
	if ( sImportedId.empty() )
	{
		sError.SetSprintf ( "%s without an id", sType.c_str() );
		return false;
	}

	if ( tObject.contains ( "attributes" ) )
	{
		tObject[sType] = tObject["attributes"];
		tObject.erase ( "attributes" );
	}

	if ( bPattern )
	{
		std::string sStored;
		if ( !FindEsPattern ( "index-pattern", EsPatternTitle ( tObject ), sStored, sError ) )
			return false;
		if ( !sStored.empty() && !ReplaceEsPatternRefs ( sImportedId, sStored, sError ) )
			return false;
	} else if ( !RelinkEsPattern ( tObject, sError ) )
		return false;

	// SetSprintf would cut a long id
	const CSphString sId = ( sType + ":" + sImportedId ).c_str();
	EsEntity_t tEntity;
	if ( !FindEsEntity ( KIBANA_ALIAS, sId, tEntity, sError ) )
		return false;

	// patterns of an export file are kept apart from the ones Kibana has made itself
	if ( bPattern && bExported )
		tEntity.m_sType = "import";

	bImported = true;
	return StoreEsEntity ( tEntity, tObject, false, sError );
}

bool ImportEsObjects ( const VecTraits_T<EsImport_t> & dImports, int & iImported, CSphString & sError )
{
	iImported = 0;
	for ( const EsImport_t & tImport : dImports )
	{
		EsJson_t tObject;
		if ( !ParseEsObject ( tImport.m_tSource, tObject ) )
		{
			sError = "Cannot parse request";
			return false;
		}

		bool bImported = false;
		if ( !ImportEsObject ( std::move ( tObject ), tImport.m_sActionId, bImported, sError ) )
			return false;
		iImported += bImported;
	}

	return true;
}

//////////////////////////////////////////////////////////////////////////
// search and multi-get of saved objects

struct EsSearchConds_t
{
	StrVec_t			m_dTypes;
	const EsJson_t *	m_pText = nullptr;	///< a simple_query_string
};

static void CollectEsSearchConds ( const EsJson_t & tNode, EsSearchConds_t & tConds )
{
	for ( const auto & tItem : tNode.items() )
	{
		const EsJson_t & tValue = tItem.value();
		if ( !tValue.is_structured() )
			continue;

		if ( tNode.is_object() && tItem.key()=="term" && tValue.contains ( "type" ) && tValue["type"].is_string() )
			tConds.m_dTypes.Add ( EsString ( tValue, "type" ) );
		else if ( tNode.is_object() && tItem.key()=="simple_query_string" )
			tConds.m_pText = &tValue;
		else
			CollectEsSearchConds ( tValue, tConds );
	}
}

// the text query is an exact value of its first field
static bool MatchesEsText ( const EsJson_t & tSource, const EsJson_t * pText )
{
	if ( !pText || !pText->contains ( "fields" ) || !( *pText )["fields"].is_array() || ( *pText )["fields"].empty() || !( *pText )["fields"][0].is_string() )
		return true;

	const EsJson_t * pValue = &tSource;
	for ( const CSphString & sProp : sphSplit ( ( *pText )["fields"][0].get_ptr<const std::string *>()->c_str(), "." ) )
	{
		auto tIt = pValue->find ( sProp.cstr() );
		if ( tIt==pValue->end() )
			return false;
		pValue = &*tIt;
	}

	std::string sQuery = EsString ( *pText, "query" );
	if ( sQuery.size()>1 && sQuery.front()=='"' && sQuery.back()=='"' )
		sQuery = sQuery.substr ( 1, sQuery.size()-2 );

	return pValue->is_string() && pValue->get<std::string>()==sQuery;
}

EsReply_t SearchEsEntities ( Str_t sBody )
{
	EsJson_t tRequest;
	if ( !ParseEsObject ( sBody, tRequest ) )
		return EsError ( EHTTP_STATUS::_400, "Cannot parse request" );

	// saved objects are not aggregated; every aggregation is empty
	if ( tRequest.contains ( "aggs" ) && tRequest["aggs"].is_object() )
	{
		EsJson_t tAggs = EsJson_t::object();
		for ( const auto & tAgg : tRequest["aggs"].items() )
			tAggs[tAgg.key()] = EsJson_t::array();
		return EsOk ( { { "aggregations", tAggs } } );
	}

	EsSearchConds_t tConds;
	CollectEsSearchConds ( tRequest, tConds );

	EsJson_t tFilter;
	for ( const CSphString & sType : tConds.m_dTypes )
		tFilter["bool"]["should"].push_back ( EsEquals ( "_type", sType.scstr() ) );

	CSphString sError;
	EsJson_t dRows;
	if ( !SelectEsRows ( ES_ENTITY_TABLE, tFilter, dRows, sError ) )
		return EsBadRequest ( sError );

	EsJson_t dHits = EsJson_t::array();
	for ( const auto & tRow : dRows )
	{
		const EsJson_t & tColumns = tRow["_source"];
		if ( !MatchesEsText ( tColumns["_source"], tConds.m_pText ) )
			continue;

		dHits.push_back ( { { "_primary_term", 1 }, { "_score", 0 }, { "_seq_no", 1 }, { "_type", "_doc" }, { "id", tRow["_id"] },
			{ "_id", tColumns["_id"] }, { "_index", tColumns["_index"] }, { "_index_alias", tColumns["_index_alias"] }, { "_source", tColumns["_source"] } } );
	}

	const size_t iTotal = dHits.size();
	return EsOk ( { { "_shards", { { "failed", 0 }, { "skipped", 0 }, { "successful", 1 }, { "total", 1 } } },
		{ "hits", { { "hits", std::move ( dHits ) }, { "max_score", 0 }, { "total", iTotal }, { "total_relation", "eq" } } },
		{ "status", 200 }, { "timed_out", false }, { "took", 0 } } );
}

static bool ParseEsMget ( Str_t sBody, EsJson_t & tRequest )
{
	if ( !ParseEsObject ( sBody, tRequest ) || !tRequest.contains ( "docs" ) || !tRequest["docs"].is_array() )
		return false;

	return std::all_of ( tRequest["docs"].begin(), tRequest["docs"].end(), [] ( const EsJson_t & tDoc ) { return tDoc.is_object() && *EsString ( tDoc, "_id" ) && *EsString ( tDoc, "_index" ); } );
}

bool ParseEsMgetIndexes ( Str_t sBody, StrVec_t & dIndexes, CSphString & sError )
{
	EsJson_t tRequest;
	if ( !ParseEsMget ( sBody, tRequest ) )
	{
		sError = "Cannot parse request";
		return false;
	}

	for ( const auto & tDoc : tRequest["docs"] )
		dIndexes.Add ( EsString ( tDoc, "_index" ) );
	dIndexes.Uniq();
	return true;
}

EsReply_t MgetEsEntities ( Str_t sBody )
{
	EsJson_t tRequest;
	if ( !ParseEsMget ( sBody, tRequest ) )
		return EsError ( EHTTP_STATUS::_400, "Cannot parse request" );

	EsJson_t dDocs = EsJson_t::array();
	for ( const auto & tDoc : tRequest["docs"] )
	{
		CSphString sError;
		EsJson_t dRows;
		const EsJson_t tFilter = { { "bool", { { "must", { EsEquals ( "_id", EsString ( tDoc, "_id" ) ), EsEquals ( "_index_alias", EsString ( tDoc, "_index" ) ) } } } } };
		if ( !SelectEsRows ( ES_ENTITY_TABLE, tFilter, dRows, sError ) )
			return EsBadRequest ( sError );

		if ( !dRows.empty() )
			dDocs.push_back ( EsFoundDoc ( EsString ( tDoc, "_id" ), EsString ( tDoc, "_index" ), dRows[0]["_source"]["_source"] ) );
	}

	return EsOk ( { { "docs", dDocs } } );
}

//////////////////////////////////////////////////////////////////////////
// templates

EsReply_t PutEsTemplate ( const CSphString & sName, Str_t sBody )
{
	EsJson_t tRequest;
	if ( !ParseEsObject ( sBody, tRequest ) || !tRequest.contains ( "index_patterns" ) )
		return EsError ( EHTTP_STATUS::_400, "Cannot parse request" );

	// a single pattern may be given without a list
	EsJson_t & tPatterns = tRequest["index_patterns"];
	if ( !tPatterns.is_array() )
		tPatterns = EsJson_t::array ( { tPatterns } );
	const std::string sPatterns = tPatterns.dump();
	tRequest.erase ( "index_patterns" );

	CSphString sError;
	static const EsColumn_t dColumns[] = { { "name", SPH_ATTR_STRING, true }, { "patterns", SPH_ATTR_JSON, false }, { "content", SPH_ATTR_JSON, false } };
	if ( !CreateEsSystemTable ( ES_TEMPLATE_TABLE, { dColumns, (int)std::size ( dColumns ) }, "min_prefix_len", sError ) )
		return EsBadRequest ( sError );

	EsJson_t dRows;
	if ( !SelectEsRows ( ES_TEMPLATE_TABLE, EsEquals ( "name", sName.cstr() ), dRows, sError ) )
		return EsBadRequest ( sError );

	const bool bMappings = tRequest.contains ( "mappings" );
	const DocID_t tDocid = dRows.empty() ? EsDocid ( sName, sName ) : dRows[0]["_id"].get<DocID_t>();
	const EsJson_t tDoc = { { "name", sName.cstr() }, { "patterns", sPatterns }, { "content", tRequest.dump() } };
	if ( !StoreEsRow ( ES_TEMPLATE_TABLE, tDocid, tDoc, true, sError ) )
		return EsBadRequest ( sError );

	// clients know a template with mappings by the reply of a created index
	if ( bMappings )
		return EsOk ( { { "acknowledged", true }, { "index", "_template" }, { "shards_acknowledged", true } } );

	return EsOk ( { { "acknowledged", "true" }, { "index", sName.cstr() }, { "shards_acknowledged", "true" } } );
}

EsReply_t CatEsTemplates ( const CSphString & sPattern )
{
	CSphString sError;
	EsJson_t dRows;
	if ( !SelectEsRows ( ES_TEMPLATE_TABLE, EsJson_t(), dRows, sError ) )
		return EsBadRequest ( sError );

	EsJson_t dRes = EsJson_t::array();
	for ( const auto & tRow : dRows )
	{
		const EsJson_t & tColumns = tRow["_source"];
		if ( !sphWildcardMatch ( EsString ( tColumns, "name" ), sPattern.cstr() ) )
			continue;

		EsJson_t tTemplate = { { "name", tColumns["name"] }, { "order", 0 }, { "index_patterns", tColumns["patterns"] } };
		if ( tColumns["content"].is_object() )
			for ( const auto & tItem : tColumns["content"].items() )
				if ( !tTemplate.contains ( tItem.key() ) )
					tTemplate[tItem.key()] = tItem.value();

		dRes.push_back ( std::move ( tTemplate ) );
	}

	return EsOk ( dRes );
}
