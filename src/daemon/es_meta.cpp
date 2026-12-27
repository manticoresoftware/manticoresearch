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
#include "searchdconfig.h"
#include "indexsettings.h"
#include "knnmisc.h"
#include "searchdsql.h"
#include "searchdha.h"
#include "attribute.h"
#include "sphinxutils.h"
#include "sphinxrt.h"
#include "secondaryindex.h"
#include "sharding_recovery.h"
#include "table_name_reservation.h"
#include "http/es_replies.h"

static CSphString g_sKibanaVersion = "7.6.0";

// the address Kibana is told to connect to: the first HTTP listener
static CSphString g_sEsNodeIp;
static int g_iEsNodePort = 0;

static constexpr int ES_HNSW_M = 16;
static constexpr int ES_HNSW_EF_CONSTRUCTION = 100;

// _field_caps learns the members of JSON attributes from so many documents,
// and then reads at most so many single documents for members which only the secondary indexes know
static constexpr int ES_CAPS_DOCUMENTS = 100;
static constexpr int ES_CAPS_LOOKUPS = 100;

void SetKibanaVersion ( const CSphString & sVersion )
{
	if ( !sVersion.IsEmpty() )
		g_sKibanaVersion = sVersion;
}

const CSphString & GetKibanaVersion()
{
	return g_sKibanaVersion;
}

void AddEsNodeListener ( const ListenerDesc_t & tDesc )
{
	if ( tDesc.m_eProto!=Proto_e::HTTP || g_iEsNodePort )
		return;

	g_iEsNodePort = tDesc.m_iPort;
	if ( tDesc.m_sAddr.IsEmpty() )
	{
		g_sEsNodeIp = "127.0.0.1";
		return;
	}

	g_sEsNodeIp = tDesc.m_sAddr;
	char sHost[256] = {0};
	if ( g_sEsNodeIp=="0.0.0.0" && !gethostname ( sHost, sizeof(sHost)-1 ) )
	{
		char sIp[SPH_ADDRESS_SIZE];
		const DWORD uIp = sphGetAddress ( sHost );
		if ( uIp )
			g_sEsNodeIp = sphFormatIP ( sIp, sizeof(sIp), uIp );
	}
}

//////////////////////////////////////////////////////////////////////////
// fixed replies

static EsReply_t EsStored ( const char * szJson )
{
	// sent as written: parsing would change how its numbers are printed
	return { EHTTP_STATUS::_200, szJson };
}

static EsReply_t EsNodes()
{
	if ( !g_iEsNodePort )
		return EsError ( EHTTP_STATUS::_400, "Node parameters cannot be resolved" );

	CSphString sAddress;
	sAddress.SetSprintf ( "%s:%d", g_sEsNodeIp.cstr(), g_iEsNodePort );
	const EsJson_t tNode = { { "http", { { "publish_address", sAddress.cstr() } } }, { "ip", g_sEsNodeIp.cstr() }, { "version", g_sKibanaVersion.cstr() } };
	return EsOk ( { { "nodes", { { "fWM984kTSbGjOAoF1qWQew", tNode } } } } );
}

static EsReply_t EsLicense()
{
	return EsOk ( { { "license", { { "status", "active" }, { "uid", "no_license" }, { "type", "basic" }, { "issue_date", "2023-01-01T00:00:000.000Z" },
		{ "issue_date_in_millis", 0 }, { "max_nodes", 1000 }, { "issued_to", "docker-cluster" }, { "issuer", "elasticsearch" }, { "start_date_in_millis", -1 } } } } );
}

// Kibana asks whether the user has seen its notice about telemetry
static EsReply_t EsTelemetry()
{
	const EsJson_t tSource = { { "references", EsJson_t::array() }, { "telemetry", { { "userHasSeenNotice", true } } }, { "type", "telemetry" },
		{ "updated_at", "2024-05-28T11:23:42.444Z" } };
	return EsOk ( { { "_primary_term", 1 }, { "_seq_no", 0 }, { "updated", 1 }, { "_id", "telemetry:telemetry" }, { "_index", ".kibana" }, { "_source", tSource },
		{ "_type", "_doc" }, { "_version", 1 }, { "found", true } } );
}

bool GetEsFixedReply ( const StrVec_t & dUrl, EsReply_t & tReply )
{
	StringBuilder_c sBuilder ( "/" );
	for ( const CSphString & sPart : dUrl )
		sBuilder << sPart;
	const CSphString sPath = sBuilder.cstr();

	if ( sPath=="_nodes" )
		tReply = EsNodes();
	else if ( sPath=="_license" )
		tReply = EsLicense();
	else if ( sPath=="_xpack" )
		tReply = EsStored ( szEsXpack );
	else if ( sPath=="_cluster/settings" )
		tReply = EsStored ( szEsClusterSettings );
	else if ( sPath=="_cluster/stats" )
		tReply = EsStored ( szEsClusterStats );
	else if ( sPath=="_plugins/_security/api/account" )
		tReply = EsStored ( szEsSecurityAccount );
	else if ( sPath=="_plugins/_ism/policies" )
		tReply = EsStored ( szEsIsmPolicies );
	else if ( sPath=="_plugins/_query/_datasources" )
		tReply = EsStored ( szEsDatasources );
	else if ( sPath=="_data_stream" || sPath.Begins ( "_data_stream/" ) )
		tReply = EsOk ( { { "data_streams", EsJson_t::array() } } );
	else if ( sPath==".kibana_task_manager/_update_by_query" )
		tReply = EsStored ( szEsUpdateByQuery );
	else if ( sPath==".kibana/_count" || sPath==".kibana_task_manager/_count" )
		tReply = EsOk ( { { "_shards", { { "failed", 0 }, { "skipped", 0 }, { "successful", 1 }, { "total", 1 } } }, { "count", 0 } } );
	else if ( dUrl.GetLength()==2 && dUrl[0].Begins ( ".kibana" ) && dUrl[1].Ends ( "telemetry" ) )
		tReply = EsTelemetry();
	else if ( dUrl.GetLength()==2 && dUrl[0].Begins ( ".kibana" ) && dUrl[1].Begins ( "ui-metric" ) )
		tReply = EsOk ( EsJson_t::array() );
	else
		return false;

	return true;
}

EsReply_t CatEsPlugins()
{
	if ( g_sKibanaVersion=="3.4.0" )
		return EsStored ( szEsPlugins340 );
	if ( g_sKibanaVersion=="7.6.0" )
		return EsStored ( szEsPlugins760 );

	CSphString sError;
	sError.SetSprintf ( "Unknown Kibana version requested %s", g_sKibanaVersion.cstr() );
	return EsError ( EHTTP_STATUS::_400, sError.cstr() );
}

//////////////////////////////////////////////////////////////////////////
// replies built from the tables

// tables which the user may read and whose name matches, system tables excluded
static StrVec_t GetEsTables ( const CSphString & sPattern )
{
	StrVec_t dRes;
	auto Add = [&dRes, &sPattern] ( const CSphString & sName )
	{
		if ( !sName.Begins ( "system." ) && sphWildcardMatch ( sName.cstr(), sPattern.cstr() ) && CanReadTable ( sName ) )
			dRes.Add ( sName );
	};

	ServedSnap_t hLocal = g_pLocalIndexes->GetHash();
	for ( const auto & tIt : *hLocal )
		if ( tIt.second )
			Add ( tIt.first );

	auto hDistr = g_pDistIndexes->GetHash();
	for ( const auto & tIt : *hDistr )
		Add ( tIt.first );

	dRes.Sort();
	return dRes;
}

// a sharded table has its documents in other tables, and some of them on other nodes
static bool CountShardedDocs ( const CSphString & sTable, int64_t & iDocs )
{
	CSphString sReply, sError;
	if ( !RunEsSearch ( EsJson_t ( { { "table", sTable.cstr() }, { "limit", 1 }, { "_source", EsJson_t::array ( { sphGetDocidName() } ) }, { "options", { { "cutoff", 0 } } } } ).dump(), sReply, sError ) )
		return false;

	const EsJson_t tReply = EsJson_t::parse ( sReply.cstr(), nullptr, false );
	iDocs = tReply["hits"]["total"].get<int64_t>();
	return true;
}

EsReply_t CatEsIndices ( const CSphString & sPattern )
{
	EsJson_t dRes = EsJson_t::array();
	for ( const CSphString & sTable : GetEsTables ( sPattern ) )
	{
		int64_t iDocs = 0;
		int64_t iDeleted = 0;
		bool bReadable = true;
		if ( auto pServed = GetServed ( sTable ) )
		{
			RIdx_c pIndex ( pServed );
			CSphIndexStatus tStatus;
			pIndex->GetStatus ( &tStatus );
			iDocs = pIndex->GetStats().m_iTotalDocuments;
			iDeleted = tStatus.m_iDead;
		} else if ( AsShard ( GetDistr ( sTable ).Ptr() ) )
			bReadable = CountShardedDocs ( sTable, iDocs );

		dRes.push_back ( { { "docs.count", std::to_string ( iDocs ) }, { "docs.deleted", std::to_string ( iDeleted ) }, { "health", bReadable ? "green" : "red" },
			{ "index", sTable.cstr() }, { "pri", "1" }, { "rep", "1" }, { "status", "open" } } );
	}

	return EsOk ( dRes );
}

EsReply_t ResolveEsIndex ( const CSphString & sPattern )
{
	CSphString sError;
	CSphVector<EsAlias_t> dAliases;
	if ( !LoadEsAliases ( dAliases, sError ) )
		return EsError ( EHTTP_STATUS::_400, sError.cstr() );

	StrVec_t dTables = GetEsTables ( sPattern );

	// clients know the tables of saved objects and aliases by these names
	const std::pair<const char *, const char *> dStorage[] = { { "system.kibana_aliases", "_aliases" }, { "system.kibana_entities", "_kibana_entities" } };
	for ( const auto & [szTable, szName] : dStorage )
		if ( GetServed ( szTable ) && sphWildcardMatch ( szName, sPattern.cstr() ) && CanReadTable ( szTable ) )
			dTables.Add ( szName );

	// a matching alias brings its table into the list
	EsJson_t dResAliases = EsJson_t::array();
	for ( const EsAlias_t & tAlias : dAliases )
	{
		if ( !sphWildcardMatch ( tAlias.m_sAlias.cstr(), sPattern.cstr() ) || !CanReadTable ( tAlias.m_sIndex ) )
			continue;

		if ( !dTables.Contains ( tAlias.m_sIndex ) )
			dTables.Add ( tAlias.m_sIndex );
		dResAliases.push_back ( { { "name", tAlias.m_sAlias.cstr() }, { "indices", EsJson_t::array ( { tAlias.m_sIndex.cstr() } ) } } );
	}

	EsJson_t dIndices = EsJson_t::array();
	for ( const CSphString & sTable : dTables )
	{
		EsJson_t tInfo = { { "name", sTable.cstr() }, { "attributes", "open" } };
		for ( const EsAlias_t & tAlias : dAliases )
			if ( tAlias.m_sIndex==sTable )
				tInfo["alias"] = tAlias.m_sAlias.cstr();
		dIndices.push_back ( std::move ( tInfo ) );
	}

	return EsOk ( { { "indices", dIndices }, { "aliases", dResAliases }, { "data_streams", EsJson_t::array() } } );
}

//////////////////////////////////////////////////////////////////////////
// field capabilities

// field name -> type -> tables which have the field with that type
struct EsFieldCaps_t
{
	EsJson_t m_tFields = EsJson_t::object();

	void Add ( const std::string & sField, const char * szType, bool bAggregatable, bool bSearchable, const CSphString & sTable )
	{
		EsJson_t & tCaps = m_tFields[sField][szType];
		if ( tCaps.is_null() )
			tCaps = { { "aggregatable", bAggregatable }, { "searchable", bSearchable }, { "type", szType }, { "indices", EsJson_t::array() } };

		tCaps["indices"].push_back ( sTable.cstr() );
	}
};

// the type names Elasticsearch clients know
static const char * EsFieldType ( ESphAttr eAttr )
{
	switch ( eAttr )
	{
	case SPH_ATTR_STRING:
	case SPH_ATTR_STRINGPTR:		return "keyword";
	case SPH_ATTR_BOOL:				return "boolean";
	case SPH_ATTR_TIMESTAMP:		return "date";
	case SPH_ATTR_FLOAT:			return "float";
	case SPH_ATTR_DOUBLE:			return "double";
	case SPH_ATTR_BIGINT:			return "long";
	case SPH_ATTR_INTEGER:			return "integer";
	case SPH_ATTR_JSON:				return "object";
	case SPH_ATTR_FLOAT_VECTOR:		return "knn_vector";
	case SPH_ATTR_UINT32SET:		return "mva";
	case SPH_ATTR_INT64SET:			return "mva64";
	default:						return nullptr;
	}
}

static bool IsEsDate ( const std::string & sValue )
{
	time_t tTime;
	return sValue.size()>=10 && sValue[4]=='-' && sValue[7]=='-' && ParseDateMath ( sValue.c_str(), 0, tTime );
}

// adds the types of the members of a JSON object, and of the objects in it
static void CollectEsSubFields ( const EsJson_t & tObject, const std::string & sParent, std::map<std::string, const char *> & hFields )
{
	for ( const auto & tItem : tObject.items() )
	{
		const std::string sName = sParent + "." + tItem.key();
		const EsJson_t & tValue = tItem.value();
		const char * szType = "object";
		if ( tValue.is_number_integer() )
			szType = tValue.get<int64_t>()>INT_MAX ? "long" : "integer";
		else if ( tValue.is_number_float() )
			szType = "float";
		else if ( tValue.is_string() )
			szType = IsEsDate ( tValue.get_ref<const std::string &>() ) ? "date" : "keyword";
		else if ( tValue.is_boolean() )
			szType = "boolean";
		else if ( tValue.is_object() )
			CollectEsSubFields ( tValue, sName, hFields );

		// a null is an "object" too, until another document has a value
		auto [ tField, bAdded ] = hFields.emplace ( sName, szType );
		if ( !bAdded && !strcmp ( tField->second, "object" ) )
			tField->second = szType;
	}
}

// adds the members which the JSON attributes of the documents have; with sMember, only of documents where it is not null
static bool AddEsMembers ( const CSphString & sTable, const StrVec_t & dJson, const CSphString & sMember, int iDocuments, std::map<std::string, const char *> & hFields, CSphString & sError )
{
	EsJson_t dSource = EsJson_t::array();
	for ( const CSphString & sAttr : dJson )
		dSource.push_back ( sAttr.cstr() );

	const std::string sRequest = EsJson_t ( { { "table", sTable.cstr() }, { "limit", iDocuments }, { "_source", dSource } } ).dump();
	CSphFilterSettings tNotNull;
	tNotNull.m_sAttrName = sMember;
	tNotNull.m_eType = SPH_FILTER_NULL;
	tNotNull.m_bIsNull = false;

	CSphString sReply;
	if ( !RunEsSearch ( sRequest, sReply, sError, sMember.IsEmpty() ? nullptr : &tNotNull, iDocuments ) )
		return false;

	EsJson_t tReply = EsJson_t::parse ( sReply.cstr(), nullptr, false );
	if ( tReply.is_discarded() )
	{
		// a broken UTF-8 character in one document must not hide the members of all others
		std::string sAscii = sReply.cstr();
		for ( char & cByte : sAscii )
			if ( (BYTE)cByte>=0x80 )
				cByte = '?';
		tReply = EsJson_t::parse ( sAscii, nullptr, false );
	}

	if ( !tReply.is_object() || !tReply.contains ( "hits" ) )
		return true;

	for ( const EsJson_t & tHit : tReply["hits"]["hits"] )
		for ( const auto & tAttr : tHit["_source"].items() )
			if ( tAttr.value().is_object() )
				CollectEsSubFields ( tAttr.value(), tAttr.key(), hFields );

	return true;
}

// the members of JSON attributes in the secondary indexes, or on the way there with the next flush, as j['a']['b']
static StrVec_t GetEsIndexedMembers ( const cServedIndexRefPtr_c & pServed, const StrVec_t & dJson )
{
	sph::StringSet hUnflushed;
	std::vector<SI::IndexAttrInfo_t> dInfo;
	auto fnCollect = [&dInfo] ( const CSphIndex * pIndex )
	{
		if ( pIndex && pIndex->GetSI() )
			pIndex->GetSI()->GetIndexAttrInfo ( dInfo );
		return !!pIndex;
	};

	if ( pServed->m_eType==IndexType_e::RT )
	{
		RIdx_T<const RtIndex_i *> pRt ( pServed );
		pRt->CollectRamJsonMembers ( hUnflushed );
		bool bMore = true;
		for ( int iChunk = 0; bMore; ++iChunk )
			pRt->ProcessDiskChunk ( iChunk, [&bMore,&fnCollect] ( const CSphIndex * pChunk ) { bMore = fnCollect ( pChunk ); } );
	} else
		fnCollect ( RIdx_c ( pServed ) );

	StrVec_t dMembers;
	auto fnAdd = [&dMembers,&dJson] ( const std::string & sName )
	{
		const size_t iAttrLen = sName.find ( "['" );
		if ( iAttrLen!=std::string::npos && dJson.Contains ( CSphString ( sName.substr ( 0, iAttrLen ).c_str() ) ) )
			dMembers.Add ( sName.c_str() );
	};
	for ( const SI::IndexAttrInfo_t & tInfo : dInfo )
		fnAdd ( tInfo.m_sName );
	for ( const auto & tMember : hUnflushed )
		fnAdd ( tMember.first.cstr() );

	dMembers.Uniq();
	return dMembers;
}

// j['a']['b'] is j.a.b for Elasticsearch clients
static std::string EsMemberName ( const CSphString & sMember )
{
	std::string sName = sMember.cstr();
	for ( size_t iPos; ( iPos = sName.find ( "['" ) )!=std::string::npos; )
		sName.replace ( iPos, 2, "." );
	for ( size_t iPos; ( iPos = sName.find ( "']" ) )!=std::string::npos; )
		sName.erase ( iPos, 2 );
	return sName;
}

static bool AddEsTableCaps ( const CSphString & sTable, const StrVec_t & dRequested, EsFieldCaps_t & tCaps, CSphString & sError )
{
	auto pServed = GetServed ( sTable );
	if ( !pServed )
		return true;

	auto IsRequested = [&dRequested] ( const CSphString & sField ) { return dRequested.IsEmpty() || dRequested.Contains ( sField ); };
	StrVec_t dJson;
	{
		RIdx_c pIndex ( pServed );
		const CSphSchema & tSchema = pIndex->GetMatchSchema();
		for ( int i=0; i<tSchema.GetAttrsCount(); ++i )
		{
			const CSphColumnInfo & tAttr = tSchema.GetAttr ( i );
			const char * szType = EsFieldType ( tAttr.m_eAttrType );
			if ( !szType || sphIsInternalAttr ( tAttr ) || !IsRequested ( tAttr.m_sName ) )
				continue;

			const bool bJson = tAttr.m_eAttrType==SPH_ATTR_JSON;
			tCaps.Add ( tAttr.m_sName.cstr(), szType, !bJson, !bJson, sTable );
			if ( bJson )
				dJson.Add ( tAttr.m_sName );
		}

		for ( int i=0; i<tSchema.GetFieldsCount(); ++i )
		{
			const CSphString & sField = tSchema.GetField ( i ).m_sName;
			// a text with a string attribute of its name is a "keyword" only, or Kibana reports a conflict
			const CSphColumnInfo * pAttr = tSchema.GetAttr ( sField.cstr() );
			if ( IsRequested ( sField ) && !( pAttr && pAttr->m_eAttrType==SPH_ATTR_STRING ) )
				tCaps.Add ( sField.cstr(), "text", false, true, sTable );
		}
	}

	if ( dJson.IsEmpty() )
		return true;

	std::map<std::string, const char *> hFields;
	if ( !AddEsMembers ( sTable, dJson, CSphString(), ES_CAPS_DOCUMENTS, hFields, sError ) )
		return false;

	// the index keeps an object or a boolean as a number, so the type comes from a document;
	// a member that can't be looked up, for example with a quote in its name, is left out
	int iLookups = 0;
	for ( const CSphString & sMember : GetEsIndexedMembers ( pServed, dJson ) )
		if ( !hFields.count ( EsMemberName ( sMember ) ) && iLookups++<ES_CAPS_LOOKUPS )
		{
			CSphString sLookupError; // of its own: an error which is left set fails the next search
			AddEsMembers ( sTable, dJson, sMember, 1, hFields, sLookupError );
		}

	for ( const auto & tField : hFields )
	{
		const bool bLeaf = strcmp ( tField.second, "object" )!=0;
		tCaps.Add ( tField.first, tField.second, bLeaf, bLeaf, sTable );
	}

	return true;
}

static bool ParseEsRequestedFields ( Str_t sBody, StrVec_t & dFields )
{
	if ( IsEmpty ( sBody ) )
		return true;

	const EsJson_t tRequest = EsJson_t::parse ( sBody.first, sBody.first+sBody.second, nullptr, false );
	if ( tRequest.is_object() && tRequest.empty() )
		return true;

	if ( !tRequest.is_object() || !tRequest.contains ( "fields" ) )
		return false;

	const EsJson_t & tFields = tRequest["fields"];
	if ( tFields=="*" )
		return true;

	if ( !tFields.is_array() )
		return false;

	for ( const auto & tField : tFields )
		if ( tField.is_string() )
			dFields.Add ( tField.get_ptr<const std::string *>()->c_str() );
	return true;
}

EsReply_t GetEsFieldCaps ( const CSphString & sPattern, Str_t sBody )
{
	StrVec_t dRequested;
	if ( !ParseEsRequestedFields ( sBody, dRequested ) )
		return EsError ( EHTTP_STATUS::_400, "Cannot parse request" );

	EsJson_t dTables = EsJson_t::array();
	EsFieldCaps_t tCaps;
	for ( const CSphString & sTable : GetEsTables ( sPattern ) )
	{
		if ( sTable.Begins ( "_" ) || sTable.Begins ( "." ) || !GetServed ( sTable ) )
			continue;

		CSphString sError;
		if ( !AddEsTableCaps ( sTable, dRequested, tCaps, sError ) )
			return EsError ( EHTTP_STATUS::_400, sError.cstr() );

		dTables.push_back ( sTable.cstr() );
	}

	EsJson_t tFields = EsJson_t::object();
	auto AddMetaField = [&tFields] ( const char * szName, bool bAggregatable, bool bSearchable )
	{
		tFields[szName][szName] = { { "aggregatable", bAggregatable }, { "searchable", bSearchable }, { "type", szName } };
	};
	AddMetaField ( "_feature", false, false );
	AddMetaField ( "_field_names", false, true );
	AddMetaField ( "_id", true, true );
	AddMetaField ( "_ignored", false, false );
	AddMetaField ( "_index", true, true );
	AddMetaField ( "_seq_no", false, false );
	AddMetaField ( "_source", false, false );
	AddMetaField ( "_type", true, true );
	AddMetaField ( "_version", false, false );

	// tables are named only when not all of them have the field
	for ( auto & tField : tCaps.m_tFields.items() )
	{
		for ( auto & tType : tField.value().items() )
			if ( tType.value()["indices"]==dTables )
				tType.value().erase ( "indices" );

		if ( !tFields.contains ( tField.key() ) )
			tFields[tField.key()] = tField.value();
	}

	return EsOk ( { { "fields", tFields }, { "indices", dTables } } );
}

//////////////////////////////////////////////////////////////////////////
// PUT /<table>/_mapping

struct EsType_t
{
	const char *	m_szElastic;
	ESphAttr		m_eAttr;	///< SPH_ATTR_NONE for a full-text field
};

static const EsType_t g_dEsTypes[] =
{
	{ "aggregate_metric", SPH_ATTR_JSON }, { "binary", SPH_ATTR_STRING }, { "boolean", SPH_ATTR_BOOL }, { "completion", SPH_ATTR_STRING },
	{ "date", SPH_ATTR_TIMESTAMP }, { "date_nanos", SPH_ATTR_BIGINT }, { "dense_vector", SPH_ATTR_JSON }, { "flattened", SPH_ATTR_JSON },
	{ "flat_object", SPH_ATTR_JSON }, { "geo_point", SPH_ATTR_JSON }, { "geo_shape", SPH_ATTR_JSON }, { "histogram", SPH_ATTR_JSON },
	{ "ip", SPH_ATTR_STRING }, { "long", SPH_ATTR_BIGINT }, { "integer", SPH_ATTR_INTEGER }, { "keyword", SPH_ATTR_STRING },
	{ "knn_vector", SPH_ATTR_FLOAT_VECTOR }, { "short", SPH_ATTR_INTEGER }, { "byte", SPH_ATTR_INTEGER }, { "float", SPH_ATTR_FLOAT },
	{ "half_float", SPH_ATTR_FLOAT }, { "scaled_float", SPH_ATTR_FLOAT }, { "unsigned_long", SPH_ATTR_INTEGER }, { "object", SPH_ATTR_JSON },
	{ "point", SPH_ATTR_JSON }, { "integer_range", SPH_ATTR_JSON }, { "float_range", SPH_ATTR_JSON }, { "long_range", SPH_ATTR_JSON },
	{ "date_range", SPH_ATTR_JSON }, { "ip_range", SPH_ATTR_JSON }, { "search_as_you_type", SPH_ATTR_NONE }, { "shape", SPH_ATTR_JSON },
	{ "text", SPH_ATTR_NONE }, { "match_only_text", SPH_ATTR_NONE }, { "version", SPH_ATTR_STRING }
};

static bool SetEsKnn ( const EsJson_t & tColumn, CreateTableAttr_t & tAttr, CSphString & sError )
{
	if ( !tColumn.contains ( "dimension" ) || !tColumn["dimension"].is_number_integer() )
	{
		sError = "Mandatory property `dimension` is missing for `knn_vector` type";
		return false;
	}

	tAttr.m_bKNN = true;
	tAttr.m_tKNN.m_iDims = tColumn["dimension"].get<int>();
	tAttr.m_tKNN.m_eHNSWSimilarity = knn::HNSWSimilarity_e::L2;
	tAttr.m_tKNN.m_iHNSWM = ES_HNSW_M;
	tAttr.m_tKNN.m_iHNSWEFConstruction = ES_HNSW_EF_CONSTRUCTION;
	if ( !tColumn.contains ( "method" ) || !tColumn["method"].is_object() )
		return true;

	const EsJson_t & tMethod = tColumn["method"];
	const bool bSupportedSpace = !tMethod.contains ( "space_type" ) || tMethod["space_type"]=="l2" || tMethod["space_type"]=="innerproduct" || tMethod["space_type"]=="cosinesimil";
	if ( ( tMethod.contains ( "name" ) && tMethod["name"]!="hnsw" ) || ( tMethod.contains ( "engine" ) && tMethod["engine"]!="nmslib" ) || !bSupportedSpace )
	{
		sError = "Unsupported settings for `knn_vector` type found in the data schema";
		return false;
	}

	if ( tMethod.contains ( "space_type" ) && tMethod["space_type"]=="innerproduct" )
		tAttr.m_tKNN.m_eHNSWSimilarity = knn::HNSWSimilarity_e::IP;
	else if ( tMethod.contains ( "space_type" ) && tMethod["space_type"]=="cosinesimil" )
		tAttr.m_tKNN.m_eHNSWSimilarity = knn::HNSWSimilarity_e::COSINE;

	if ( tMethod.contains ( "parameters" ) && tMethod["parameters"].is_object() )
	{
		const EsJson_t & tParams = tMethod["parameters"];
		if ( tParams.contains ( "m" ) && tParams["m"].is_number_integer() )
			tAttr.m_tKNN.m_iHNSWM = tParams["m"].get<int>();
		if ( tParams.contains ( "ef_construction" ) && tParams["ef_construction"].is_number_integer() )
			tAttr.m_tKNN.m_iHNSWEFConstruction = tParams["ef_construction"].get<int>();
	}

	return true;
}

static bool AddEsColumn ( const std::string & sColumn, const EsJson_t & tColumn, CreateTableSettings_t & tSettings, CSphString & sError )
{
	const bool bTyped = tColumn.is_object() && tColumn.contains ( "type" ) && tColumn["type"].is_string();
	if ( !bTyped && !( tColumn.is_object() && tColumn.contains ( "properties" ) ) )
	{
		sError.SetSprintf ( "Data type not found for column %s", sColumn.c_str() );
		return false;
	}

	const std::string sType = bTyped ? tColumn["type"].get<std::string>() : std::string ( "object" );
	const auto * pType = std::find_if ( std::begin ( g_dEsTypes ), std::end ( g_dEsTypes ), [&sType] ( const EsType_t & tType ) { return sType==tType.m_szElastic; } );
	if ( pType==std::end ( g_dEsTypes ) )
	{
		sError.SetSprintf ( "Unsupported data type %s found in the data schema", sType.c_str() );
		return false;
	}

	CSphString sName = sColumn.c_str();
	sName.ToLower();
	ESphAttr eAttr = pType->m_eAttr;

	// a text with a 'keyword' sub-field is filtered and sorted as well as searched
	const bool bKeywordText = ( sType=="text" || sType=="match_only_text" || sType=="search_as_you_type" ) && tColumn.contains ( "fields" ) && tColumn["fields"].contains ( "keyword" );
	if ( bKeywordText )
		tSettings.AddField ( sName, CSphColumnInfo::FIELD_INDEXED );
	else if ( eAttr==SPH_ATTR_NONE )
	{
		tSettings.AddField ( sName, CSphColumnInfo::FIELD_INDEXED | CSphColumnInfo::FIELD_STORED );
		return true;
	}

	// the document id is a column of every table
	if ( sName==sphGetDocidName() )
		return true;

	CreateTableAttr_t & tAttr = tSettings.m_dAttrs.Add();
	tAttr.m_tAttr.m_sName = sName;
	tAttr.m_tAttr.m_eAttrType = bKeywordText ? SPH_ATTR_STRING : eAttr;
	return eAttr!=SPH_ATTR_FLOAT_VECTOR || SetEsKnn ( tColumn, tAttr, sError );
}

EsReply_t CreateEsMappingTable ( const CSphString & sName, Str_t sBody )
{
	const EsJson_t tRequest = EsJson_t::parse ( sBody.first, sBody.first+sBody.second, nullptr, false );
	if ( !tRequest.is_object() || !tRequest.contains ( "properties" ) || !tRequest["properties"].is_object() )
		return EsError ( EHTTP_STATUS::_400, "Invalid request body: \"properties\" is required" );

	CreateTableSettings_t tSettings;
	tSettings.m_bIfNotExists = true;
	CSphString sError;
	for ( const auto & tColumn : tRequest["properties"].items() )
		if ( !AddEsColumn ( tColumn.key(), tColumn.value(), tSettings, sError ) )
			return EsError ( EHTTP_STATUS::_400, sError.cstr() );

	if ( !IsConfigless() )
		return EsError ( EHTTP_STATUS::_400, "Creating tables requires RT mode" );

	if ( !sphCheckWeCanModify ( sError ) )
		return EsError ( EHTTP_STATUS::_400, sError.cstr() );

	// not CreateLocalTable(): CREATE TABLE refuses names such as 'good.name-1', which this request accepts
	TableNameReservation_c tName;
	StrVec_t dWarnings;
	if ( !tName.Reserve ( sName, NameUse_e::CREATE, sError ) || !FinishShardingChange ( sName, tName, sError )
		|| !CreateNewIndexConfigless ( sName, tSettings, dWarnings, sError ) )
		return EsError ( EHTTP_STATUS::_400, sError.cstr() );

	return EsOk ( EsJson_t::array ( { { { "total", 0 }, { "error", "" }, { "warning", "" } } } ) );
}
