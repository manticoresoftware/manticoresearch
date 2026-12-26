//
// Copyright (c) 2017-2020, Manticore Software LTD (https://manticoresearch.com)
// Copyright (c) 2001-2016, Andrew Aksyonoff
// Copyright (c) 2008-2016, Sphinx Technologies Inc
// All rights reserved
//
// This program is free software; you can redistribute it and/or modify
// it under the terms of the GNU General Public License. You should have
// received a copy of the GPL license along with this program; if you
// did not, you can find it at http://www.gnu.org/
//

#include "searchdsql.h"
#include "searchdhttp.h"
#include "daemon/search_handler.h"
#include "daemon/partial_replace.h"
#include "daemon/table_rows.h"
#include "daemon/es_compat.h"
#include "nlohmann/json.hpp"
#include "auth/auth.h"
#include "auth/auth_proto_http.h"

#include <iostream>

using nljson = nlohmann::json;
#include "http/log_management.h"

static RwLock_t g_tLockKbnTable;
static nljson g_tKbnTable = nljson::parse ( "{}" );

static bool g_bEnabled = true;

static CSphString g_sKbnTableName = ".kibana";
static CSphString g_sKbnTableAlias = ".kibana_1";
static std::vector<CSphString> g_dKbnTablesNames { ".kibana_task_manager", ".apm-agent-configuration", g_sKbnTableName };

bool IsKbnTableName ( const CSphString & sName )
{
	return std::any_of ( g_dKbnTablesNames.cbegin(), g_dKbnTablesNames.cend(), [&sName] ( const CSphString & sPrefix ) { return sName.Begins ( sPrefix.cstr() ); } );
}

static nljson::json_pointer g_tConfigTables ( "/dashboards/tables" );
static nljson::json_pointer g_tMode ( "/dashboards/mode" );

static const bool LOG_LEVEL_COMPAT = env_exists ( "MANTICORE_LOG_ES_COMPAT" ); // verbose logging compat events, ruled by this env variable
#define LOG_COMPONENT_COMPATINFO ""
#define COMPATINFO LOGINFO ( COMPAT, COMPATINFO )

#define CompatWarning( ... ) do if ( LOG_LEVEL_COMPAT ) sphWarning_impl (__VA_ARGS__); while(0)

struct CompatInsert_t;

class HttpCompatHandler_c : public HttpCompatBaseHandler_c
{
public:
	HttpCompatHandler_c ( Str_t sBody, int iReqType, const SmallStringHash_T<CSphString> & hOpts );
	bool Process () final;
	static void SetLogFilter ( const CSphString & sVal );

private:
	bool ProcessEndpoints();
	bool CheckIndexPerms ( AuthAction_e eAction, const CSphString & sIndex );
	bool ProcessPartialReplace();
	bool ProcessEsRequest ( bool & bOk );
	bool SendEsReply ( const EsReply_t & tReply );

	void ReportMissedIndex ( const CSphString & sIndex );
	void ReportExistingIndex ( const CSphString & sIndex );
	void ReportIncorrectMethod ( const char * sAllowed );
	void ReportMissedScript ( const CSphString & sIndex );
	
	void EmptyReply();

	bool ProcessMSearch ();
	bool ProcessSearch();

	void ProcessEmptyHead();
	bool ProcessKbnTableDoc();
	bool ProcessInsertDoc();
	void ProcessILM();
	void ProcessCCR();
	void ProcessKbnTableGet();
	bool ProcessCount();
	void ProcessIgnored();
	bool ProcessCreateTable();
	bool ProcessDeleteDoc();
	void ProcessDeleteTable();
	void ProcessRefresh ( const CSphString * pName );

	static CSphMutex m_tReqStatLock;
	static SmallStringHash_T<int> m_tReqStat;
	static CSphString m_sLogHttpFilter;
};

Str_t FromStd ( const std::string & sVal ) { return { sVal.c_str(), sVal.length() }; }

//////////////////////////////////////////////////////////////////////////
// compatibility mode

static void ReplaceSubstring ( std::string & s, const std::string & f, const std::string & t )
{
    assert ( !f.empty() );
    for (auto pos = s.find(f);                // find first occurrence of f
            pos != std::string::npos;         // make sure f was found
            s.replace(pos, f.size(), t),      // replace with t, and
            pos = s.find(f, pos + t.size()))  // find next occurrence of f
    {}
}

static void CreateKbnTable ( const CSphString & sParent, bool bRoot, const nljson & tProps, CreateTableSettings_t & tOpts )
{
	if ( tProps.contains( "properties" ) )
	{
		CreateKbnTable ( sParent, false, tProps["properties"], tOpts );
		return;
	}

	for ( auto & tVal : tProps.items() )
	{
		if ( !tVal.value().is_object() )
			continue;

		CSphString sName;
		if ( bRoot )
			sName = tVal.key().c_str();
		else
			sName.SetSprintf ( "%s.%s", sParent.cstr(), tVal.key().c_str() );

		if ( tVal.value().contains( "properties" ) )
		{
			// create all fields from children objects
			CreateKbnTable ( sName, false, tVal.value()["properties"], tOpts );

			// complex types is simple JSON attribute
			if ( bRoot )
			{
				CreateTableAttr_t & tAttr = tOpts.m_dAttrs.Add();
				tAttr.m_tAttr.m_sName = tVal.key().c_str();
				tAttr.m_tAttr.m_eAttrType = SPH_ATTR_JSON;
			}
			continue;
		}

		if ( !tVal.value().contains( "type" ) )
			continue;

		std::string sType = tVal.value()["type"].get<std::string>();

		// fields at all levels
		if ( sType=="text" )
		{
			CSphColumnInfo & tRaw = tOpts.m_dFields.Add();
			tRaw.m_sName = sName;
			tRaw.m_uFieldFlags = CSphColumnInfo::FIELD_INDEXED;
		}

		if ( !bRoot )
			continue;
		
		// simple types at top level are attributes
		if ( sType=="keyword" || strncmp ( sType.c_str(), "date", sType.size() )==0 )
		{
			CreateTableAttr_t & tAttr = tOpts.m_dAttrs.Add();
			tAttr.m_tAttr.m_sName = sName;
			tAttr.m_tAttr.m_eAttrType = SPH_ATTR_STRING;

			// keywords also got indexed to allows filter by columns
			if ( sType=="keyword" )
			{
				CSphColumnInfo & tRaw = tOpts.m_dFields.Add();
				tRaw.m_sName = sName;
				tRaw.m_uFieldFlags = CSphColumnInfo::FIELD_INDEXED;
			}
		} else if ( sType=="integer" || sType=="long" || sType=="boolean" )
		{
			CreateTableAttr_t & tAttr = tOpts.m_dAttrs.Add();
			tAttr.m_tAttr.m_sName = sName;
			tAttr.m_tAttr.m_eAttrType = SPH_ATTR_INTEGER;
		} else if ( sType=="object" )
		{
			CreateTableAttr_t & tAttr = tOpts.m_dAttrs.Add();
			tAttr.m_tAttr.m_sName = sName;
			tAttr.m_tAttr.m_eAttrType = SPH_ATTR_JSON;
		} else
		{
			std::string sVal = tVal.value().dump();
			CompatWarning ( "skipped column '%s' %s", sName.cstr(), sVal.c_str() );
		}
	}
}

typedef CSphVector< std::pair < nljson::json_pointer, CSphString > > ComplexFields_t;

static void AddComplexField ( const char * sFieldName, ComplexFields_t & dFields )
{
	assert ( sFieldName );
	const char * sDot = strchr ( sFieldName, '.' );
	if ( !sDot )
		return;

	std::string sName = sFieldName;
	ReplaceSubstring ( sName, ".", "/" );
	sName = "/" + sName;

	auto & tFieldTrait = dFields.Add ();
	tFieldTrait.first = nljson::json_pointer ( sName );
	tFieldTrait.second = sFieldName;
}

static void CreateKbnTable ( CreateTableSettings_t & tOpts, const nljson & tTbl, ComplexFields_t & dFields )
{
	NameValueStr_t & tIdxType = tOpts.m_dOpts.Add();
	tIdxType.m_sName = "type";
	tIdxType.m_sValue = "rt";

	// need for exists bool query
	NameValueStr_t & tIdxFL = tOpts.m_dOpts.Add();
	tIdxFL.m_sName = "index_field_lengths";
	tIdxFL.m_sValue = "1";

	CSphColumnInfo & tRaw = tOpts.m_dFields.Add();
	tRaw.m_sName = "_raw";
	tRaw.m_uFieldFlags = CSphColumnInfo::FIELD_STORED;

	CSphColumnInfo & tMissedExists = tOpts.m_dFields.Add();
	tMissedExists.m_sName = "missed_exists";
	tMissedExists.m_uFieldFlags = CSphColumnInfo::FIELD_INDEXED;

	CreateTableAttr_t & tId = tOpts.m_dAttrs.Add();
	tId.m_tAttr.m_sName = 	"_id";
	tId.m_tAttr.m_eAttrType = SPH_ATTR_STRING;
	CreateTableAttr_t & tVersion = tOpts.m_dAttrs.Add();
	tVersion.m_tAttr.m_sName = 	"_version";
	tVersion.m_tAttr.m_eAttrType = SPH_ATTR_INTEGER;

	const nljson & tMappings = tTbl["mappings"];
	const auto tProps = tMappings.find ( "properties" );
	if ( tProps!=tMappings.end() && tProps->is_object() )
	{
		CSphString sName;
		CreateKbnTable ( sName, true, *tProps, tOpts );
	}

	for ( const CSphColumnInfo & tField : tOpts.m_dFields )
		AddComplexField ( tField.m_sName.cstr(), dFields );
}

int64_t GetDocID ( const char * sID )
{
	uint64_t uDocid = 0;
	if ( !sID )
		return uDocid;

	const char * p = sID;
	while ( sphIsInteger ( *p ) )
		p++;

	// could be document_id with only numbers or a hash that should fold into number
	if ( !*p )
	{
		uDocid = strtoll ( sID, NULL, 10 );
	} else
	{
		uDocid = sphFNV64 ( sID );
	}

	return ( uDocid & INT64_MAX );
}

static int GetVersion ( const nljson & tDoc )
{
	int iVer = 1;
	if ( tDoc.contains ( "_version" ) )
		iVer = tDoc["_version"].get<int>();

	return iVer;
}

static bool InsertDoc ( const SqlStmt_t & tStmt, CSphString & sError );

bool InsertDoc ( Str_t sSrc, bool bReplace, CSphString & sError )
{
	DocID_t tTmpID;
	SqlStmt_t tStmt;
	if ( !sphParseJsonInsert ( sSrc, tStmt, tTmpID, false, sError ) )
		return false;

	assert ( tTmpID>=0 );
	tStmt.m_eStmt = ( bReplace ? STMT_REPLACE : STMT_INSERT );

	return InsertDoc ( tStmt, sError );
}

static bool InsertDoc ( const SqlStmt_t & tStmt, CSphString & sError )
{
	std::unique_ptr<StmtErrorReporter_i> pReporter ( CreateHttpErrorReporter() );
	sphHandleMysqlInsert ( *pReporter.get(), tStmt );

	if ( pReporter->IsError() )
	{
		sError = pReporter->GetError();
		return false;
	}

	return true;
}

static bool InsertDoc ( const CSphString & sIndex, const ComplexFields_t & dFields, const nljson & tSrc, bool bReplace, const char * sId, int iVersion, CSphString & sError )
{
	nljson tVal;
	tVal["table"] = sIndex.cstr();
	tVal["id"] = GetDocID(sId);
	tVal["doc"] = tSrc;
	tVal["doc"]["_id"] = sId;
	tVal["doc"]["_version"] = iVersion;
	tVal["doc"]["_raw"] = tSrc;
	// add fields from objects
	for ( const auto & tField : dFields )
	{
		if ( tSrc.contains ( tField.first ) )
			tVal["doc"][tField.second.cstr()] = tSrc[tField.first].dump().c_str();
	}

	std::string sSrc  = tVal.dump();
	return InsertDoc ( FromStd ( sSrc ), bReplace, sError );
}

static void InsertIntoKbnTable ( const CSphString & sIndex, const nljson & tTbl, const ComplexFields_t & dFields )
{
	CSphString sError;
	[[maybe_unused]] int iDocs = 0;
	[[maybe_unused]] int iFailed = 0;
	const nljson & tHits = tTbl["hits"];
	for ( auto & tDoc : tHits.items() )
	{
		if ( !tDoc.value().is_object() )
			continue;

		iDocs++;
		const CSphString sRefDocID ( tDoc.value()["_id"].get<std::string>().c_str() );
		const nljson & tSrc = tDoc.value()["_source"];

		if ( !InsertDoc ( sIndex, dFields, tSrc, false, sRefDocID.cstr(), GetVersion ( tDoc.value() ), sError ) )
		{
			iFailed++;
			CompatWarning ( "doc '%s', error: %s", sRefDocID.cstr(), sError.cstr() );
			continue;
		}
	}

	//sphInfo ( "kibana table '%s' docs: inserted %d, failed %d", sIndex.cstr(), (int)iDocs-iFailed, iFailed ); // !COMMIT
}

static void CreateKbnIndexes()
{
	ScRL_t tLockTbl ( g_tLockKbnTable );
	for ( auto & tTbl : g_tKbnTable.items() )
	{
		if ( !tTbl.value().is_object() )
			continue;

		CSphString sName = tTbl.key().c_str();
		ComplexFields_t dFields;

		if ( tTbl.value().contains( "mappings" ) )
		{
			StrVec_t dWarnings;
			CSphString sError;

			if ( !DropIndexInt ( sName, true, false, sError ) )
				CompatWarning ( "%s", sError.cstr() );

			CreateTableSettings_t tOpts;
			CreateKbnTable ( tOpts, tTbl.value(), dFields );

			if ( !CreateNewIndexConfigless ( sName, tOpts, dWarnings, sError ) )
				CompatWarning ( "%s", sError.cstr() );

			for ( const CSphString & sWarn : dWarnings )
				CompatWarning ( "%s", sWarn.cstr() );

			COMPATINFO << "created kibana table '" << sName.cstr() << "'";
		}

		if ( tTbl.value().contains( "hits" ) )
		{
			InsertIntoKbnTable ( sName, tTbl.value(), dFields );
			tTbl.value().erase ( "hits" );
		}
	}
}

void SetupCompatHttp()
{
}

void LoadCompatHttp ( const char * sData )
{
	nljson tRaw = nljson::parse ( sData, nullptr, false );
	int iLoadedItems = 0;

	if ( tRaw.contains ( g_tConfigTables ) )
	{
		ScWL_t tLock ( g_tLockKbnTable );
		g_tKbnTable = tRaw[g_tConfigTables];
		iLoadedItems = (int)g_tKbnTable.size();
	}

	if ( tRaw.contains ( g_tMode ) )
		g_bEnabled = tRaw[g_tMode].get<bool>();

	COMPATINFO << "load compat http complete, loaded " << iLoadedItems << " items, mode " << g_bEnabled;
}

void SaveCompatHttp ( JsonEscapedBuilder & tOut )
{
	if ( IsLogManagementEnabled() )
	{
		JsonObj_c tRaw ( false );
		{
			ScRL_t tLockTbl ( g_tLockKbnTable );
			if ( !g_tKbnTable.size() )
				return;

			{
				JsonObj_c tTable ( g_tKbnTable.dump().c_str() );
				tRaw.AddItem ( g_tConfigTables.back().c_str(), tTable );
			}
			tRaw.AddBool ( g_tMode.back().c_str(), IsLogManagementEnabled() );
		}

		tOut.Named ( g_tConfigTables.parent_pointer().back().c_str() );
		tOut.Appendf ( "%s", tRaw.AsString().cstr() );
	}
}

static void DumpHttp ( int iReqType, const CSphString & sURL, Str_t sBody, const VecTraits_T<BYTE> & dResult )
{
	if ( !LOG_LEVEL_COMPAT )
		return;

	JsonEscapedBuilder sReq;
	sReq += R"({"request": {)";
	sReq.Appendf ( R"( "method": "%s")", http_method_str ( (http_method)iReqType ) );
	sReq.Appendf ( R"(, "url": "%s")", sURL.cstr() );
	sBody = HideKeyedData ( sBody );
	if ( !IsEmpty ( sBody ) )
	{
		sReq.StartBlock ( nullptr, R"(, "postData": { "text": )", " }" );
		sReq.AppendEscaped ( sBody.first, EscBld::eEscape );
		sReq.FinishBlock ( false );
	}
	sReq += "}";
	if ( !dResult.IsEmpty() )
	{
		const BYTE * pReply = (const BYTE *)memchr  ( dResult.Begin(), '{', dResult.GetLength() );
		if ( pReply )
		{
			int iLen = dResult.GetLength() - ( pReply - dResult.Begin() );
			sReq.StartBlock ( nullptr, R"( , "reply": )", nullptr );
			sReq.AppendEscaped ( (const char *)pReply, EscBld::eNone, iLen );
			sReq.FinishBlock ( false );
		}
	}
	sReq += "}";

	CompatWarning ( "--->\n%s\n<---", sReq.cstr() );
}

void DumpHttp ( int iReqType, const CSphString & sURL, Str_t sBody )
{
	DumpHttp ( iReqType, sURL, sBody, VecTraits_T<BYTE>() );
}

static StrVec_t SplitURL ( const CSphString & sURL )
{
	StrVec_t dParts;
	sph::Split ( sURL.cstr(), sURL.Length(), "/", [&dParts, &sURL] ( const char * sPart, int iLen )
		{
			if ( !iLen )
				return;

			CSphString sBuf;
			sBuf.SetBinary ( sPart, iLen );
			Str_t tItem = FromStr ( sBuf );
			UriPercentReplace ( tItem );
			dParts.Add ( tItem );
		}
	);

	return dParts;
}

void DumpNLJson ( const nljson & tVal, int iTabs )
{
	const bool bIsObject = tVal.is_object();
	for ( auto it=tVal.cbegin(); it!=tVal.cend(); it++ )
	{
		if ( bIsObject )
		{
			for ( int iT=0; iT<iTabs; iT++ )
				std::cout << "\t";
			std::cout << "key = " << it.key() << " : " << "\n";
		}
		for ( int iT=0; iT<iTabs; iT++ )
			std::cout << "\t";
		std::cout << it.value() << "\n";

		if ( it->is_object() || it->is_array() )
		{
			DumpNLJson ( it.value(), iTabs+1 );
		}
	}
}

class ColumnFuxupTrait_t
{
public:
	ColumnFuxupTrait_t ( const CSphSchema & tSchema )
	{
		for ( int i=0; i<tSchema.GetFieldsCount(); i++ )
		{
			const CSphString & sName = tSchema.GetField ( i ).m_sName;
			const char * sDot = strchr ( sName.cstr(), '.' );
			if ( !sDot )
				continue;

			CSphString sParentName;
			sParentName.SetBinary ( sName.cstr(), sDot-sName.cstr() );
			// might be already has field with such name
			if ( tSchema.GetFieldIndex ( sParentName.cstr() )!=-1 )
				continue;

			StrVec_t & tFields = m_hParentFields.AddUnique ( sParentName );
			tFields.Add ( sName );
		}
	}

	SmallStringHash_T < StrVec_t > m_hParentFields;
	CSphVector<nljson::json_pointer> m_dAttr;
	CSphVector<nljson::json_pointer> m_dFieldsExists;
	CSphVector<nljson::json_pointer> m_dMissedExists;

	void AddColumn ( const CSphSchema & tSchema, const char * sName, const nljson & tItem, const nljson::json_pointer & tPath )
	{
		AddReplaceColumn ( tSchema, sName, tItem, tPath );
		AddExistsParentField ( tSchema, sName, tItem, tPath );
	}

	void ReplaceColumn ( nljson & tFullQuery )
	{
		ReplaceAttrs ( tFullQuery );
		ReplaceFields ( tFullQuery );
		ReplaceMissedExists ( tFullQuery );
	}

private:
	void AddReplaceColumn ( const CSphSchema & tSchema, const char * sName, const nljson & tItem, const nljson::json_pointer & tPath )
	{
		// a filter without a column; the query parser reports it
		if ( !tItem.is_object() || tItem.empty() )
			return;

		bool bMatch = strcmp ( sName, "match" )==0 || strcmp ( sName, "term" )==0;
		bool bTerms = strcmp ( sName, "terms" )==0;
		bool bPhrase = strcmp ( sName, "match_phrase" )==0;

		bool bAdd = false;

		if ( bMatch || bPhrase )
		{
			assert ( tItem.is_object() && tItem.size()==1 );
			bAdd = ( tSchema.GetFieldIndex ( tItem.cbegin().key().c_str() )==-1 );
		} else if ( bTerms )
		{
			assert ( tItem.is_object() );
			bAdd = ( tSchema.GetFieldIndex ( tItem.cbegin().key().c_str() )==-1 );
		}

		if ( bAdd )
			m_dAttr.Add ( tPath );
	}

	void AddExistsParentField ( const CSphSchema & tSchema, const char * sName, const nljson & tItem, const nljson::json_pointer & tPath )
	{
		bool bExists = strcmp ( sName, "exists" )==0;
		if ( bExists && tItem.is_object() && !tItem.empty() )
		{
			CSphString sFieldName = tItem.cbegin().value().get<std::string>().c_str();
			if ( tSchema.GetFieldIndex ( sFieldName.cstr() )!=-1 )
				return;

			if ( m_hParentFields.Exists ( sFieldName ) )
				m_dFieldsExists.Add ( tPath );
			else
				m_dMissedExists.Add ( tPath );
		}
	}

	void ReplaceAttrs ( nljson & tFullQuery )
	{
		if ( !m_dAttr.GetLength() )
			return;

		//std::cout << "attrs to replace: " << dAttr.GetLength() << "\n";
		for ( const auto & tIt : m_dAttr )
		{
			//std::cout << tIt << " : " << tFullQuery[tIt] << "\n";

			nljson::json_pointer tParent = tIt.parent_pointer();
			nljson::json_pointer tNew = tParent;
			tNew /= "equals";
			tFullQuery[tNew] = tFullQuery[tIt];
			tFullQuery[tParent].erase ( tIt.back() );

			if ( tFullQuery[tNew].cbegin().value().count ( "query" )==1 )
			{
				nljson tEq = nljson::parse ( R"({})" );
				tEq[tFullQuery[tNew].cbegin().key()] = tFullQuery[tNew].cbegin().value()["query"];
				tFullQuery[tNew] = tEq;
			}

			//std::cout << tParent << " : " << tFullQuery[tParent] << "\n";
		}

		//std::cout << tFullQuery << "\n";
	}
	
	void ReplaceFields ( nljson & tFullQuery )
	{
		if ( !m_dFieldsExists.GetLength() )
			return;

		//std::cout << "fields to replace: " << m_dFieldsExists.GetLength() << "\n";
		for ( const auto & tIt : m_dFieldsExists )
		{
			//std::cout << tIt << " : " << tFullQuery[tIt] << "\n";
			const nljson & tRefExists = tFullQuery[tIt];

			assert ( tRefExists.is_object() && tRefExists.size()==1 && tRefExists.cbegin().key()=="field" );
			CSphString sFieldName = tRefExists.cbegin().value().get<std::string>().c_str();

			const StrVec_t & dFields = m_hParentFields[sFieldName];

			nljson tExistVec = nljson::parse ( R"([])" );
			for ( const auto & tFieldIt : dFields )
			{
				nljson tNewField;
				tNewField["exists"] = { { "field", tFieldIt.cstr() } };
				tExistVec.push_back ( tNewField );
			}

			nljson tShouldObj;
			tShouldObj["should"] = tExistVec;
			nljson tBoolObj;
			tBoolObj["bool"] = tShouldObj;
			nljson::json_pointer tParent = tIt.parent_pointer();
			tFullQuery[tParent] = tBoolObj;

			//std::cout << tParent << " : " << tFullQuery[tParent] << "\n";
		}

		//std::cout << tFullQuery << "\n";
	}

	void ReplaceMissedExists ( nljson & tFullQuery )
	{
		if ( !m_dMissedExists.GetLength() )
			return;

		// std::cout << "missed exists: " << m_dMissedExists.GetLength() << "\n";
		for ( const auto & tIt : m_dMissedExists )
		{
			//std::cout << tIt << " : " << tFullQuery[tIt] << "\n";

			nljson::json_pointer tParent = tIt.parent_pointer();
			tFullQuery[tParent] = nljson::parse ( R"({ "term": { "missed_exists": "none" } })" );

			//std::cout << tFullQuery[tParent] << "\n";
		}

		//std::cout << tFullQuery << "\n";
	}
};

static void FixupFilterFeilds ( const CSphSchema & tSchema, const nljson::json_pointer & tParent, const nljson & tVal, ColumnFuxupTrait_t & tArg )
{
	const bool bIsObject = tVal.is_object();
	const bool bIsArray = tVal.is_array();
	int iItem = 0;
	for ( auto tIt=tVal.cbegin(); tIt!=tVal.cend(); tIt++ )
	{
		//std::cout << "(" << tParent << ")\t";
		//if ( bIsObject )
		//	std::cout << tIt.key() << " : \t";

		//if ( bIsObject )
		//	std::cout << "obj \n";
		//if ( bIsArray )
		//	std::cout << "arr[" << iItem << "]\n";

		if ( tIt->is_object() || tIt->is_array() )
		{
			nljson::json_pointer tPath = tParent;
			if ( bIsObject )
				tPath /= tIt.key();
			if ( bIsArray )
				tPath /= iItem;

			if ( bIsObject ) 
				tArg.AddColumn ( tSchema, tIt.key().c_str(), tIt.value(), tPath );

			FixupFilterFeilds ( tSchema, tPath, tIt.value(), tArg );
		}

		iItem++;
	}

}

static void FixupFilterMatchPhrase ( const CSphSchema & tSchema, nljson & tVal )
{
	const auto & tAttrObj = tVal.begin();
	if ( !tAttrObj.value().is_object() || tAttrObj.value().empty() )
		return;

	const auto & tAttrType = tAttrObj.value().begin();
	if ( !tAttrType.value().is_object() || !tAttrType.value().contains( "query" ) )
		return;

	if ( tSchema.GetField ( tAttrType.key().c_str() ) )
		return;

	nljson tNew;
	tNew["equals"][tAttrType.key()] = tAttrType.value()["query"];
	tVal = tNew;
}

static void FixupFilterType ( const CSphSchema & tSchema, nljson & tVal )
{
	if ( !tVal.is_object() || tVal.empty() )
		return;

	auto tAttrObj = tVal.begin();
	const CSphColumnInfo * pCol = tSchema.GetAttr ( tAttrObj.key().c_str() );
	if ( !pCol )
		return;

	// FIXME!!! implement full N to M mappings
	if ( tAttrObj.value().is_string() && pCol->m_eAttrType!=SPH_ATTR_STRING )
	{
		CSphVariant tVal ( tAttrObj.value().get<std::string>().c_str() );
		switch ( pCol->m_eAttrType )
		{
		case SPH_ATTR_TIMESTAMP:
		case SPH_ATTR_INTEGER:
		case SPH_ATTR_BOOL:
			tAttrObj.value() = tVal.intval();
			break;
		case SPH_ATTR_FLOAT:
			tAttrObj.value() = tVal.floatval();
			break;
		case SPH_ATTR_BIGINT:
			tAttrObj.value() = tVal.int64val();
			break;

		default: break; // implement full N to M mappings
		}
	}
}

static void FixupValues ( const nljson::json_pointer & tQueryFilter, const CSphSchema & tSchema, nljson & tFullQuery )
{
	if ( !tFullQuery.contains ( tQueryFilter ) || !tFullQuery[tQueryFilter].size() )
		return;

	for ( auto & tVal : tFullQuery[tQueryFilter].items() )
	{
		if ( !tVal.value().is_object() || tVal.value().empty() )
			continue;

		if ( tVal.value().cbegin().key()=="match_phrase" )
		{
			FixupFilterMatchPhrase ( tSchema, tVal.value() );
			continue;
		}

		if ( tVal.value().cbegin().key()=="equals" )
		{
			FixupFilterType ( tSchema, tVal.value().begin().value() );
			continue;
		}
	}
}

static void FixupQuery ( const CSphSchema & tSchema, nljson & tQuery )
{
	ColumnFuxupTrait_t tArg ( tSchema );
	nljson::json_pointer tParent;
	FixupFilterFeilds ( tSchema, tParent, tQuery, tArg );
	tArg.ReplaceColumn ( tQuery );

	// FIXME!!! move into FixupFilterFeilds
	nljson::json_pointer tQueryFilter ( "/bool/filter" );
	FixupValues ( tQueryFilter, tSchema, tQuery );
	nljson::json_pointer tQueryMustNot ( "/bool/must_not" );
	FixupValues ( tQueryMustNot, tSchema, tQuery );
}

// the conditions of "filter" and "filters" aggregations are queries, and are prepared as the query of the search
static void FixupAggrConditions ( const CSphSchema & tSchema, nljson & tAggs )
{
	if ( !tAggs.is_object() )
		return;

	for ( nljson & tAggr : tAggs )
	{
		if ( !tAggr.is_object() )
			continue;

		for ( auto & tItem : tAggr.items() )
		{
			nljson & tValue = tItem.value();
			if ( tItem.key()=="aggs" )
				FixupAggrConditions ( tSchema, tValue );
			else if ( tItem.key()=="filter" && tValue.is_object() )
				FixupQuery ( tSchema, tValue );
			else if ( tItem.key()=="filters" && tValue.is_object() && tValue.contains ( "filters" ) && tValue["filters"].is_object() )
				for ( nljson & tCondition : tValue["filters"] )
					if ( tCondition.is_object() )
						FixupQuery ( tSchema, tCondition );
		}
	}
}

static void FixupFilter ( const StrVec_t & dIndexes, nljson & tFullQuery )
{
	CSphSchema tSchema;
	for ( const CSphString & sName : dIndexes )
	{
		auto tIndex ( GetServed ( sName ) );
		if ( tIndex )
		{
			tSchema = RIdx_c( tIndex )->GetMatchSchema();
			break;
		}
	}

	if ( !tSchema.GetAttrsCount() )
		return;
	
	if ( tFullQuery.contains ( "aggs" ) )
		FixupAggrConditions ( tSchema, tFullQuery["aggs"] );

	if ( tFullQuery.contains ( "query" ) )
		FixupQuery ( tSchema, tFullQuery["query"] );
}

template<class T_FN>
static void RecursiveIterate ( const nljson::json_pointer & tParent, const nljson & tVal, T_FN fn )
{
	const bool bIsObject = tVal.is_object();
	const bool bIsArray = tVal.is_array();
	int iItem = 0;
	for ( auto tIt=tVal.cbegin(); tIt!=tVal.cend(); tIt++ )
	{
		if ( tIt->is_structured() )
		{
			nljson::json_pointer tPath = tParent;
			if ( bIsObject )
				tPath /= tIt.key();
			if ( bIsArray )
				tPath /= iItem;
			RecursiveIterate ( tPath, tIt.value(), fn );
		} else
		{
			fn ( tIt, bIsObject, bIsArray, tParent );
		}
		iItem++;
	}

}

static bool IsKibanTable ( const VecTraits_T<CSphString> & dIndexes )
{
	if ( dIndexes.GetLength()!=1 )
		return false;

	bool bKbnTable = false;
	{
		ScRL_t tLockTbl ( g_tLockKbnTable );
		bKbnTable = ( dIndexes.any_of ( [] ( const CSphString & tVal ) { return g_tKbnTable.contains ( tVal.cstr() ); } ) );
	}
	return bKbnTable;
}

static void EscapeKibanaColumnNames ( const StrVec_t & dIndexes, nljson & tFullQuery )
{
	if ( !IsKibanTable ( dIndexes ) )
		return;

	CSphVector<nljson::json_pointer> dEscNames;
	nljson::json_pointer tRootPath;
	RecursiveIterate ( tRootPath, tFullQuery, [&] ( nljson::const_iterator tIt, bool bIsObject, bool bIsArray, const nljson::json_pointer & tParent )
		{
			if ( !bIsObject )
				return;

			const std::string & sKey = tIt.key();
			if ( strchr ( sKey.c_str(), '-' )!= nullptr && strchr ( sKey.c_str(), '.' )!=nullptr )
			{
				nljson::json_pointer tPath = tParent;
				tPath /= tIt.key();
				dEscNames.Add ( tPath );
			}
		}
	);

	StringBuilder_c sNewKey;
	for ( const auto & tPath : dEscNames )
	{
		const char * sKey = tPath.back().c_str();
		sNewKey.Clear();
		sNewKey << '`';
		while ( *sKey )
		{
			if ( *sKey=='.' )
				sNewKey << "`.`";
			else
				sNewKey << *sKey;

			sKey++;
		}
		sNewKey << '`';

		nljson::json_pointer tParent = tPath.parent_pointer();
		nljson::json_pointer tNewPath = tParent;
		tNewPath /= sNewKey.cstr();

		nljson tVal = tFullQuery[tPath];
		tFullQuery[tNewPath] = tVal;
		tFullQuery[tParent].erase ( tPath.back() );
	}
}

static void FixupKibana ( const StrVec_t & dIndexes, nljson & tFullQuery )
{
	// kibana tables query fixup
	nljson::json_pointer tSortScript ( "/sort/_script" );
	if ( tFullQuery.contains ( tSortScript ) )
	{
		tFullQuery.erase ( "sort" );

		if ( dIndexes.GetLength() )
		{
			bool bKbnTable = false;
			{
				ScRL_t tLockTbl ( g_tLockKbnTable );
				bKbnTable = ( dIndexes.any_of ( [] ( const CSphString & tVal ) { return g_tKbnTable.contains ( tVal.cstr() ); } ) );
			}

			if ( !bKbnTable )
				CompatWarning ( "removed sort[_script] property at query to not kibana index '%s'", dIndexes[0].cstr() );
		}
	}
}

static StrVec_t ExpandIndexes ( const CSphString & sSrcIndexes, CSphString & sResIndex )
{
	StrVec_t dLocalIndexes;

	StrVec_t dNames = sphSplit ( sSrcIndexes.cstr(), "," );

	for ( const CSphString & sName : dNames )
	{
		if ( !HasWildcard ( sName.cstr() ) )
		{
			// then look for local/distributed index
			auto pServed ( GetServed ( sName ) );
			if ( pServed || GetDistr ( sName ) )
				dLocalIndexes.Add ( sName );
		} else
		{
			// look for local indexes from wildcards
			ServedSnap_t hLocal = g_pLocalIndexes->GetHash();
			for ( const auto & tIt : *hLocal )
			{
				if ( !tIt.second )
					continue;

				if ( !sphWildcardMatch ( tIt.first.cstr(), sName.cstr() ) )
					continue;

				// the keys of chat models are for admins only, who name such a table to read it
				if ( IsAuthEnabled() && IsChatModelTable ( tIt.first ) )
					continue;

				dLocalIndexes.Add ( tIt.first );
			}
		}
	}

	// remove duplicates
	dLocalIndexes.Uniq();

	StringBuilder_c sIndexes ( "," );
	dLocalIndexes.Apply ( [&sIndexes] ( const CSphString & sName ) { sIndexes += sName.cstr(); }  );

	sResIndex = sIndexes.cstr();
	return dLocalIndexes;
}

static bool Ends ( const char * sSrc, const char * sSuffix )
{
	if ( !sSrc || !sSuffix )
		return false;

	auto iVal = (int)strlen ( sSrc );
	auto iSuffix = (int)strlen ( sSuffix );
	if ( iVal < iSuffix )
		return false;
	return strncmp ( sSrc + iVal - iSuffix, sSuffix, iSuffix ) == 0;
}

static const char g_sReplaceKw[] = ".keyword";

static void FixupAggs ( const StrVec_t & dIndexes, nljson & tFullQuery )
{
	nljson::json_pointer tPathAggs ( "/aggs" );
	if ( !tFullQuery.contains ( tPathAggs ) )
		return;

	CSphVector<nljson::json_pointer> dReplace;

	for ( const auto & tAggItem : tFullQuery[tPathAggs].items() )
	{
		if ( !tAggItem.value().size() || !tAggItem.value().front().size() )
			continue;

		const auto & tVal = tAggItem.value().front().front();
		if ( !tVal.is_string() )
			continue;

		const char * sVal = tVal.get_ptr<const nljson::string_t *>()->c_str();
		if ( !Ends ( sVal, g_sReplaceKw ) )
			continue;

		nljson::json_pointer tPath = tPathAggs / tAggItem.key() / tAggItem.value().cbegin().key() / tAggItem.value().front().cbegin().key();
		dReplace.Add ( tPath );
	}

	if ( dReplace.IsEmpty() )
		return;

	CSphSchema tSchema;
	for ( const CSphString & sName : dIndexes )
	{
		auto tIndex ( GetServed ( sName ) );
		if ( tIndex )
		{
			tSchema = RIdx_c( tIndex )->GetMatchSchema();
			break;
		}
	}

	if ( !tSchema.GetAttrsCount() )
		return;

	for ( const auto & tPath : dReplace )
	{
		const char * sAttr = tFullQuery[tPath].get_ptr<const nljson::string_t *>()->c_str();;
		if ( tSchema.GetAttr ( sAttr ) )
			continue;

		int iLen = strlen ( sAttr );
		CSphString sNameReplace;
		sNameReplace.SetBinary ( sAttr, iLen - sizeof(g_sReplaceKw) + 1 );

		const CSphColumnInfo * pCol = tSchema.GetAttr ( sNameReplace.cstr() );
		if ( pCol && pCol->m_eAttrType==SPH_ATTR_STRING )
			tFullQuery[tPath] = sNameReplace.cstr();
	}
}

static CSphString g_sEmptySearch = R"(
{
  "took": 0,
  "timed_out": false,
  "_shards": {
    "total": 0,
    "successful": 0,
    "skipped": 0,
    "failed": 0
  },
  "hits": {
    "total": {
      "value": 0,
      "relation": "eq"
    },
    "max_score": 0,
    "hits": []
  }
}
)";

// Kibana sends a boolean "_source" and expects the request to work
static bool FixupSource ( nljson & tFullQuery )
{
	auto tSource = tFullQuery.find ( "_source" );
	if ( tSource==tFullQuery.end() || tSource->is_string() || tSource->is_array() || tSource->is_object() )
		return true;

	*tSource = nljson::array();
	tFullQuery.erase ( "script_fields" );

	auto tQuery = tFullQuery.find ( "query" );
	if ( tQuery==tFullQuery.end() || !tQuery->is_object() )
		return true;

	auto tIds = tQuery->find ( "ids" );
	if ( tIds==tQuery->end() || !tIds->is_object() )
		return true;

	auto tValues = tIds->find ( "values" );
	if ( tValues==tIds->end() || !tValues->is_array() )
		return true;

	nljson dIds = nljson::array();
	for ( const auto & tId : *tValues )
	{
		if ( !tId.is_string() && !tId.is_number() )
			return false;
		dIds.push_back ( tId.is_string() ? (int64_t)strtoll ( tId.get_ref<const std::string &>().c_str(), nullptr, 10 ) : tId.get<int64_t>() );
	}

	tQuery->erase ( "ids" );
	(*tQuery)["in"] = { { "id", std::move ( dIds ) } };
	return true;
}

static bool DoSearch ( const CSphString & sDefaultIndex, nljson & tReq, const CSphString & sURL, CSphString & sRes, EHTTP_STATUS & eReplyHttpCode, CSphString & sAuthError, CSphVector<BYTE> & dReply )
{
	auto fnNotString = [&tReq] ( const char * szKey ) { return tReq.contains ( szKey ) && !tReq[szKey].is_string(); };
	if ( !tReq.is_object() || fnNotString ( "table" ) || fnNotString ( "index" ) )
	{
		TlsMsg::Err ( "request body should be an object, \"table\" and \"index\" strings" );
		sRes = JsonEncodeResultError ( TlsMsg::szError(), GetErrorTypeName ( HttpErrorType_e::Parse ), 400 );
		return false;
	}

	// expand index(es) to index list
	CSphString sIndex = sDefaultIndex;
	if ( tReq.contains ( "table" ) )
		sIndex = tReq["table"].get<std::string>().c_str();
	else if ( tReq.contains ( "index" ) )
		sIndex = tReq["index"].get<std::string>().c_str();

	if ( sIndex.Begins ( ".kibana" ) )
	{
		TlsMsg::Err ( "not supported index [%s]", sIndex.cstr() );
		sRes = JsonEncodeResultError ( TlsMsg::szError(), GetErrorTypeName ( HttpErrorType_e::IllegalArgument ), 400 );
		return false;
	}

	CSphString sExpandedIndex;
	StrVec_t dIndexes = ExpandIndexes ( sIndex, sExpandedIndex );

	// Check the resolved tables: JSON can override the URL index, and a
	// wildcard or comma-separated target may expand to several tables.
	if ( IsAuthEnabled() )
	{
		if ( dIndexes.IsEmpty() && !sIndex.IsEmpty() &&
			!HttpCheckPerms ( session::GetUser(), AuthAction_e::READ, sIndex, eReplyHttpCode, sAuthError, dReply ) )
			return false;

		for ( const CSphString & sName : dIndexes )
			if ( !HttpCheckPerms ( session::GetUser(), AuthAction_e::READ, sName, eReplyHttpCode, sAuthError, dReply ) )
				return false;
	}

	if ( !dIndexes.GetLength() )
	{
		sRes = R"(
{
  "took": 0,
  "timed_out": false,
  "_shards": {
    "total": 0,
    "successful": 0,
    "skipped": 0,
    "failed": 0
  },
  "hits": {
    "total": {
      "value": 0,
      "relation": "eq"
    },
    "max_score": 0,
    "hits": []
  }
}
)";
		return true;
	}

	tReq["table"] = sExpandedIndex.cstr();

	EscapeKibanaColumnNames ( dIndexes, tReq );
	FixupKibana ( dIndexes, tReq );
	FixupFilter ( dIndexes, tReq );
	FixupAggs ( dIndexes, tReq );
	if ( !FixupSource ( tReq ) )
	{
		TlsMsg::Err ( "\"ids.values\" should hold numbers or strings" );
		sRes = JsonEncodeResultError ( TlsMsg::szError(), GetErrorTypeName ( HttpErrorType_e::Parse ), 400 );
		return false;
	}

	ParsedJsonQuery_t tParsedQuery;
	auto& tQuery = tParsedQuery.m_tQuery;
	tQuery.m_eQueryType = QUERY_JSON;
	tQuery.m_sRawQuery = tReq.dump().c_str();
	tParsedQuery.m_bProfile = false;
	JsonObj_c tMntReq = JsonObj_c ( tQuery.m_sRawQuery.cstr() );

	if ( !sphParseJsonQuery ( tMntReq, tParsedQuery ) )
	{
		const char * sError = TlsMsg::szError();
		CompatWarning ( "%s at '%s' body '%s'", sError, sURL.cstr(), tQuery.m_sRawQuery.cstr() );
		sRes = JsonEncodeResultError ( sError, GetErrorTypeName ( HttpErrorType_e::Parse ), 400 );
		return false;
	}

	if ( !tParsedQuery.m_sWarning.IsEmpty() )
		CompatWarning ( "%s", tParsedQuery.m_sWarning.cstr() );

	CSphString sError;
	auto tHandler = CreateMsearchHandler ( sphCreateJsonQueryParser(), QUERY_JSON, tParsedQuery, sError );
	if ( !sError.IsEmpty() )
	{
		CompatWarning ( "'%s' at '%s' body '%s'", sError.cstr(), sURL.cstr(), tQuery.m_sRawQuery.cstr() );
		sRes = JsonEncodeResultError ( sError, GetErrorTypeName ( HttpErrorType_e::Parse ), 400 );
		TlsMsg::Err ( sError );
		return false;
	}
	tHandler.RunQueries();

	sRes = sphEncodeResultJson ( tHandler.m_dAggrResults, tQuery, nullptr, ResultSetFormat_e::ES );
	bool bOk = true;
	// want to see at log url and query for search error
	for ( const AggrResult_t& tAggr : tHandler.m_dAggrResults )
	{
		if ( !tAggr.m_iSuccesses )
		{
			CompatWarning ( "'%s' at '%s' body '%s'", tAggr.m_sError.cstr(), sURL.cstr(), tQuery.m_sRawQuery.cstr() );
			// every aggregation is a query of its own, all of which report what is wrong with the request
			if ( bOk )
				TlsMsg::Err ( tAggr.m_sError );
			bOk = false;
		}
	}

	if ( bOk )
	{
		ARRAY_FOREACH ( i, tHandler.m_dQueries )
		{
			const auto & tMeta = tHandler.m_dAggrResults[i];
			auto uMatches = tMeta.m_dResults.IsEmpty() ? 0 : tMeta.m_dResults.First().m_dMatches.GetLength();

			gStats().AddDeltaDetailed ( SearchdStats_t::eSearch, uMatches, tMeta.GetQueryTimeUs() );
		}
	}

	return bOk;
}

bool HttpCompatHandler_c::ProcessMSearch ()
{
	if ( IsEmpty ( GetBody() ) )
	{
		ReportError ( "request body or source parameter is required", HttpErrorType_e::Parse, EHTTP_STATUS::_400 );
		return false;
	}
	if ( !Ends ( GetBody(), "\n" ) )
	{
		ReportError ( "The msearch request must be terminated by a newline [\n]", HttpErrorType_e::IllegalArgument, EHTTP_STATUS::_400 );
		return false;
	}

	int64_t tmStarted = sphMicroTimer();
	CSphString sWarning;
	//const HttpOptionsHash_t & hOpts = tParser.GetOptions();

	CSphString sDefaultIndex;
	if ( GetUrlParts().GetLength()>1 )
		sDefaultIndex = GetUrlParts()[0];

	//bool bRestTotalHitsInt = IsTrue ( hOpts, "rest_total_hits_as_int" );

	bool bParsedOk = true;
	bool bTooDeep = false;
	CSphVector<nljson> tSourceReq;
	int iSourceLine = 0;
	SplitNdJson ( GetBody(),
		[&] ( const char * sLine, int iLen )
		{
			// each line is a document of its own; a broken line can hide the depth of the next ones from the check of the whole body
			if ( IsJsonNestedTooDeep ( { sLine, iLen }, MAX_JSON_NESTING ) )
			{
				bTooDeep = true;
				return;
			}

			nljson tItem = nljson::parse ( sLine, nullptr, false );
			if ( tItem.is_discarded() )
				bParsedOk = false;

			if ( ( iSourceLine%2 )==0 )
			{
				tSourceReq.Add ( tItem );
			} else
			{
				tSourceReq.Last().update ( tItem );
			}
			iSourceLine++;
		}
	);

	if ( bTooDeep )
	{
		ReportError ( JsonNestingError().cstr(), HttpErrorType_e::Parse, EHTTP_STATUS::_400 );
		return false;
	}

	if ( iSourceLine<2 || !bParsedOk )
	{
		ReportError ( "Validation Failed: 1: no requests added;", HttpErrorType_e::ActionRequestValidation, EHTTP_STATUS::_400 );
		return false;
	}

	CSphFixedVector<CSphString> dRes ( tSourceReq.GetLength() );
	for ( int i=0; i<dRes.GetLength(); i++ )
	{
		nljson & tReq = tSourceReq[i];
		if ( !DoSearch ( sDefaultIndex, tReq, GetFullURL(), dRes[i], m_eHttpCode, m_sError, GetResult() ) && m_eHttpCode==EHTTP_STATUS::_403 )
			return false;
	}

	int64_t tmTook = sphMicroTimer() - tmStarted;

	JsonEscapedBuilder tReply;

	tReply.Appendf ( R"({"took":%d,"responses": [)", (int)( tmTook/1000 ));

	ARRAY_FOREACH ( i, dRes )
	{
		if ( i )
			tReply += ",\n";
		else
			tReply += "\n";

		tReply += dRes[i].cstr();
	}

	tReply += "\n";
	tReply += "]\n";
	tReply += "}";

	BuildReply ( tReply, EHTTP_STATUS::_200 );
	return true;
}

typedef CSphVector< std::pair < CSphString, int > > DocIdVer_t;

static bool GetDocIds ( const char * sIndexName, const char * sFilterID, DocIdVer_t & dIds, CSphString & sError )
{
	assert ( sIndexName );

	const char * sIdName = "_id";
	const char * sVerName = "_version";

	ParsedJsonQuery_t tParsed;
	JsonQuery_c & tQuery = tParsed.m_tQuery;
	CSphQueryItem & tItem = tQuery.m_dItems.Add();
	tItem.m_sAlias = sIdName;
	tItem.m_sExpr = sIdName;
	CSphQueryItem & tVer = tQuery.m_dItems.Add();
	tVer.m_sAlias = sVerName;
	tVer.m_sExpr = sVerName;
	tQuery.m_sIndexes = sIndexName;
	// need full index
	tQuery.m_iLimit = 1000;
	tQuery.m_iMaxMatches = 1000;

	if ( sFilterID )
	{
		CSphFilterSettings & tFilter = tQuery.m_dFilters.Add();
		tFilter.m_sAttrName = "_id";
		tFilter.m_eType = SPH_FILTER_STRING;
		tFilter.m_dStrings.Add ( sFilterID );
		tFilter.m_bExclude = false;
	}

	auto tHandler = CreateMsearchHandler ( sphCreateJsonQueryParser(), QUERY_JSON, tParsed, sError );
	if ( !sError.IsEmpty() )
		return false;

	tHandler.RunQueries();

	if ( tHandler.m_dAggrResults.IsEmpty() )
	{
		sError.SetSprintf ( "invalid search for index '%s'", sIndexName );
		return false;
	}

	const AggrResult_t & tRes = tHandler.m_dAggrResults.First();

	if ( !tRes.m_iSuccesses )
	{
		sError.SetSprintf ( "%s", tRes.m_sError.cstr() );
		return false;
	}

	if ( !tRes.m_sWarning.IsEmpty() )
		CompatWarning ( "%s", tRes.m_sWarning.cstr() );

	const ISphSchema & tSchema = tRes.m_tSchema;
	const CSphColumnInfo * pColId = tSchema.GetAttr ( sIdName );
	const CSphColumnInfo * pColVer = tSchema.GetAttr ( sVerName );

	if ( !pColId || !pColVer)
	{
		sError.SetSprintf ( "invalid attrs count %d, id=%d, version=%d, index '%s'", tSchema.GetAttrsCount(), ( pColId ? 1 : 0 ), ( pColVer ? 1 : 0 ), sIndexName );
		return false;
	}
	if ( pColId->m_eAttrType!=SPH_ATTR_STRINGPTR && pColId->m_eAttrType!=SPH_ATTR_TDIGEST_PTR )
	{
		sError.SetSprintf ( "invalid attr type '%s', index '%s'", AttrType2Str ( pColVer->m_eAttrType ), sIndexName );
		return false;
	}
	if ( pColVer->m_eAttrType!=SPH_ATTR_INTEGER )
	{
		sError.SetSprintf ( "invalid attr type '%s', index '%s'", AttrType2Str ( pColId->m_eAttrType ), sIndexName );
		return false;
	}

	const CSphAttrLocator & tLocId = pColId->m_tLocator;
	const CSphAttrLocator & tLocVer = pColVer->m_tLocator;

	auto dMatches = tRes.m_dResults.First ().m_dMatches.Slice ( tRes.m_iOffset, tRes.m_iCount );
	for ( const CSphMatch & tMatch : dMatches )
	{
		const BYTE * pData = ( const BYTE * ) tMatch.GetAttr ( tLocId );
		ByteBlob_t tStr = sphUnpackPtrAttr ( pData );

		auto & tId = dIds.Add();
		tId.first.SetBinary ( (const char *)tStr.first, tStr.second );
		tId.second = tMatch.GetAttr ( tLocVer );
	}

	return true;
}

static bool GetIndexDoc ( const CSphIndex * pIndex, const char * sID, int64_t iSessionUID, CSphVector<BYTE> & dField, CSphString & sError )
{
	assert ( pIndex );

	CSphFixedVector<int> dFieldIds ( 1 );
	dFieldIds[0] = pIndex->GetFieldId ( "_raw", DOCSTORE_TEXT );
	if ( dFieldIds[0]==-1 )
	{
		sError.SetSprintf ( "unknown '_raw' stored field" );
		return false;
	}

	DocID_t tDocid = (DocID_t)GetDocID(sID);

	DocstoreDoc_t tDoc;
	pIndex->GetDoc ( tDoc, tDocid, &dFieldIds, iSessionUID, false );
	if ( !tDoc.m_dFields.GetLength() )
		return true;

	assert ( tDoc.m_dFields.GetLength()==1 );
	tDoc.m_dFields[0].SwapData ( dField );
	return true;
}

bool HttpCompatHandler_c::ProcessKbnTableDoc()
{
	assert ( GetUrlParts().GetLength() );
	const CSphString & sId = GetUrlParts().Last();

	CSphString sIndex = GetUrlParts()[0];
	auto tServed ( GetServed ( sIndex ) );
	if ( !tServed )
	{
		CompatWarning ( "unknown kibana table %s", sIndex.cstr() );
		return false;
	}

	RIdx_c pIndex ( tServed );

	DocstoreSession_c tSession;
	pIndex->CreateReader ( tSession.GetUID() );

	CSphVector<BYTE> dField;
	if ( !GetIndexDoc ( pIndex, sId.cstr(), tSession.GetUID(), dField, m_sError ) )
	{
		CompatWarning ( "%s", m_sError.cstr() );
		return false;
	}

	// the stored text is what a client has sent as a string, so no depth check has seen it
	if ( IsJsonNestedTooDeep ( B2S ( dField ), MAX_JSON_NESTING ) )
	{
		CompatWarning ( "document %s is nested too deep", sId.cstr() );
		return false;
	}

	DocIdVer_t dDocVer;
	if ( !GetDocIds ( sIndex.cstr(), sId.cstr(), dDocVer, m_sError ) )
	{
		CompatWarning ( "%s", m_sError.cstr() );
		return false;
	}
	if ( dField.GetLength() && !dDocVer.GetLength() )
	{
		CompatWarning ( "%s mismatch document", sId.cstr() );
		return false;
	}

	nljson tDoc;
	tDoc["_index"] = sIndex.cstr();
	tDoc["_type"] = "_doc";
	tDoc["_id"] = sId.cstr();

	if ( !dField.GetLength() )
	{
		tDoc["found"] = false;
	} else
	{
		nljson tSrc = nljson::parse ( dField.Begin() );
		tDoc["_source"] = tSrc;
		tDoc["_version"] = dDocVer[0].second;
		tDoc["_seq_no"] = 0;
		tDoc["_primary_term"] = 1;
		tDoc["found"] = true;
	}

	JsonEscapedBuilder tReply;
	tReply += tDoc.dump().c_str();

	BuildReplyHead ( Str_t ( tReply ), EHTTP_STATUS::_200 );

	return true;
}

void HttpCompatHandler_c::ProcessIgnored()
{
	const char * sRes = "{\"took\":0, \"ignored\":true, \"errors\":false}";
	BuildReply ( FromSz ( sRes ), EHTTP_STATUS::_200 );
}

static bool ProcessFilterPath ( const nljson & tNode, const VecTraits_T<CSphString> & dParts, int iPart, nljson & tPart )
{
	if ( iPart>=dParts.GetLength() )
		return false;

	const CSphString & sPart = dParts[iPart];
	if ( sPart!="*" )
	{
		nljson::const_iterator tIt = tNode.find ( sPart.cstr() );
		if ( tIt==tNode.end() )
			return false;

		if ( iPart+1<dParts.GetLength() && ( tIt->is_object() || tIt->is_array() ) )
		{
			nljson tVal ( tIt->is_array() ? nljson::array() : nljson::object() );
			tPart[sPart.cstr()] = tVal;
			return ProcessFilterPath ( *tIt, dParts, iPart+1, tPart[sPart.cstr()] );
		} else
		{
			tPart[sPart.cstr()] = *tIt;
			return true;
		}

	} else
	{
		bool bGotMatch = false;
		for ( const auto & tItem : tNode.items() )
		{
			if ( iPart+1<dParts.GetLength() && ( tItem.value().is_object() || tItem.value().is_array() ) )
			{
				nljson tVal ( tItem.value().is_array() ? nljson::array() : nljson::object() );
				if ( tPart.is_array() )
				{
					tPart.push_back ( tVal );
					bGotMatch |= ProcessFilterPath ( tItem.value(), dParts, iPart+1, tPart.back() );
				} else
				{
					tPart[tItem.key()] = ( tVal );
					bGotMatch |= ProcessFilterPath ( tItem.value(), dParts, iPart+1, tPart[tItem.key()] );
				}
			} else if ( iPart+1==dParts.GetLength() ) // add only matched leaf items
			{
				if ( tPart.is_array() )
				{
					tPart.push_back ( tItem.value() );
				} else
				{
					tPart[tItem.key()] = tItem.value();
				}
				bGotMatch = true;
			}
		}

		return bGotMatch;
	}
}

static int ProcessFilter ( const CSphString * sFilters, nljson & tRes )
{
	if ( !sFilters )
		return 0;

	nljson tResFiltered = nljson::parse ( R"({})" );

	StrVec_t dFilters = sphSplit ( sFilters->cstr(), "," );
	for ( const CSphString & sFilter : dFilters )
	{
		nljson tPartJs = nljson::parse ( R"({})" );
		StrVec_t dParts = sphSplit ( sFilter.cstr(), "." );
		if ( ProcessFilterPath ( tRes, dParts, 0, tPartJs ) )
			tResFiltered.merge_patch ( tPartJs );
	}

	tRes = tResFiltered;
	return 1;
}

void HttpCompatHandler_c::ProcessKbnTableGet()
{
	const CSphString & sSrcIndexName = GetUrlParts()[0];

	nljson::json_pointer tTblName;
	{
		ScRL_t tLockTbl ( g_tLockKbnTable );
		if ( g_tKbnTable.contains ( sSrcIndexName.cstr() ) )
			tTblName /= sSrcIndexName.cstr();

		if ( tTblName.empty() || !g_tKbnTable.contains ( tTblName ) )
		{
			ReportMissedIndex ( sSrcIndexName );
			return;
		}
	}

	nljson tRes;
	if ( tTblName.to_string().rfind ( "/_" )==0 )
	{
		ScRL_t tLockTbl ( g_tLockKbnTable );
		tRes = g_tKbnTable[tTblName];
	} else
	{
		{
			ScRL_t tLockTbl ( g_tLockKbnTable );
			tRes[tTblName] = g_tKbnTable[tTblName];
		}

		// get inner object
		if ( GetUrlParts().GetLength()>1 )
		{
			nljson::json_pointer tInner = tTblName;
			for ( int i=1; i<GetUrlParts().GetLength(); i++ )
				tInner /= GetUrlParts()[i].cstr();

			if ( tRes.contains ( tInner ) )
			{
				nljson tTbl = tRes[tInner];
				tRes = tTbl;
			}
		}
	}

	ProcessFilter ( GetOptions() ( "filter_path" ), tRes );

	JsonEscapedBuilder tReply;
	tReply += tRes.dump().c_str();

	BuildReplyHead ( Str_t ( tReply ), EHTTP_STATUS::_200 );
}

static int ProcessFilterSource ( const CSphString * sSourceFilter, nljson & tRes )
{
	if ( !sSourceFilter )
		return 0;

	// create list of json_pointer to columns at _source field
	StrVec_t dFilters = sphSplit ( sSourceFilter->cstr(), "," );
	CSphFixedVector<nljson::json_pointer> dColumns ( dFilters.GetLength() );
	ARRAY_FOREACH ( i, dColumns )
	{
		std::string sVal = dFilters[i].cstr();
		ReplaceSubstring ( sVal, ".", "/" );
		sVal = "/" + sVal;
		dColumns[i] = nljson::json_pointer ( sVal );
	}

	// filter _source field
	nljson::json_pointer tHits ( "/hits/hits" );
	nljson::json_pointer tSrcCol ( "/_source" );
	for ( auto & tItem : tRes[tHits].items() )
	{
		nljson & tHit = tItem.value();
		if ( !tHit.is_object() || !tHit.contains ( tSrcCol ) )
			continue;
		
		const nljson & tSrc = tHit[tSrcCol];

		nljson tSrcFiltered = nljson::parse ( R"({})" );
		for ( const auto & tCol : dColumns )
		{
			if ( tSrc.contains ( tCol ) )
				tSrcFiltered[tCol] = tSrc[tCol];
		}
		tHit[tSrcCol] = tSrcFiltered;
	}

	return dColumns.GetLength();
}

static void ProcessKbnResult ( const CSphString * sSourceFilter, const CSphString * sFilterPath, CSphString & sRes )
{
	nljson tRes = nljson::parse ( sRes.cstr(), nullptr, false );
	if ( tRes.is_discarded() )
		return;

	nljson::json_pointer tHits ( "/hits/hits" );
	if ( !tRes.contains ( tHits ) )
		return;

	int iFixed = 0;
	nljson::json_pointer tRawCol ( "/_source/_raw" );

	for ( auto & tItem : tRes[tHits].items() )
	{
		nljson & tHit = tItem.value();
		if ( !tHit.is_object() || !tHit.contains ( tRawCol ) )
			continue;

		const auto & tRaw = tHit[tRawCol];
		const auto tRawStr = tRaw.get<std::string>();
		if ( tRawStr.empty() )
			continue;

		// a string of a stored document, so no depth check has seen what is inside
		if ( IsJsonNestedTooDeep ( FromStd ( tRawStr ), MAX_JSON_NESTING ) )
			return;

		nljson tRawObj = nljson::parse ( tRawStr, nullptr, false );
		if ( tRawObj.is_discarded() )
			return;
		
		nljson & tSrc = tHit["_source"];
		tSrc.merge_patch ( tRawObj );
		tSrc.erase ( "_raw" );
		iFixed++;
	}

	iFixed += ProcessFilter ( sFilterPath, tRes );
	iFixed += ProcessFilterSource ( sSourceFilter, tRes );

	if ( iFixed )
		sRes = tRes.dump().c_str();
}

// FIXME!!! replace with requests to every index with count(*) \ implicit grouper instead of this hack
// or implement group by IndexTag
static bool EmulateIndexCount ( const CSphString & sIndex, const nljson & tReq, CSphVector<BYTE> & dResult )
{
	bool bCountFromIdx = ( tReq.size()>=1 && ( tReq.contains ( "aggs" ) || ( tReq.size()==2 && tReq.contains ( "size" ) ) ) );
	if ( !bCountFromIdx )
		return false;

	nljson::json_pointer tField ( "/aggs/indices/terms/field" );
	bool bFieldIndex = ( tReq.contains ( tField ) && tReq[tField]=="_index" );
	if ( !bFieldIndex )
		return false;

	CSphString sFilter = sIndex;
	if ( sFilter=="_all" )
		sFilter = "*";

nljson tRes = nljson::parse ( R"({
    "took": 10, 
    "timed_out": false, 
    "_shards": {
        "total": 0, 
        "successful": 0, 
        "skipped": 0, 
        "failed": 0
    }, 
    "hits": {
        "total": {
            "value": 10, 
            "relation": "eq"
        }, 
        "max_score": null, 
        "hits": []
    }, 
    "aggregations": {
        "indices": {
            "doc_count_error_upper_bound": 0, 
            "sum_other_doc_count": 0, 
            "buckets": []
        }
    }
})" );

	nljson::json_pointer tBuckets ( "/aggregations/indices/buckets" );

	int iIndexes = 0;
	int iDocsTotal = 0;
	ServedSnap_t hLocal = g_pLocalIndexes->GetHash();
	for ( const auto & tIt : *hLocal )
	{
		if ( !tIt.second )
			continue;

		if ( !sFilter.IsEmpty() && !sphWildcardMatch ( tIt.first.cstr(), sFilter.cstr() ) )
			continue;

		if ( !CanReadTable ( tIt.first ) )
			continue;

		RIdx_c tIdx ( tIt.second );
		int iDocsCount = tIdx->GetStats().m_iTotalDocuments;
		if ( !iDocsCount )
			continue;

		iIndexes++;
		iDocsTotal += iDocsCount;
		nljson tItem = nljson::parse ( R"({})" );
		tItem["key"] = tIt.first.cstr();
		tItem["doc_count"] = iDocsCount;

		tRes[tBuckets].push_back ( tItem );
	}

	tRes["_shards"]["total"] = iIndexes;
	tRes["_shards"]["successful"] = iIndexes;
	tRes["hits"]["total"]["value"] = iDocsTotal;

	std::string sRes = tRes.dump();
	HttpReplyTrait_t tReply { EHTTP_STATUS::_200, FromSz ( sRes.c_str() ) };
	HttpBuildReply ( tReply, dResult );

	return true;
}

bool HttpCompatHandler_c::ProcessSearch()
{
	if ( IsEmpty ( GetBody() ) )
	{
		ReportError ( "request body or source parameter is required", HttpErrorType_e::Parse, EHTTP_STATUS::_400 );
		return false;
	}

	const CSphString & sIndex = GetUrlParts()[0];
	nljson tReq = nljson::parse ( GetBody().first, nullptr, false );
	if ( tReq.is_discarded())
	{
		ReportError ( "invalid body", HttpErrorType_e::Parse, EHTTP_STATUS::_400 );
		return false;
	}

	if ( EmulateIndexCount ( sIndex, tReq, GetResult() ) )
		return true;

	CSphString sRes;
	if ( !DoSearch ( sIndex, tReq, GetFullURL(), sRes, m_eHttpCode, m_sError, GetResult() ) )
	{
		if ( m_eHttpCode==EHTTP_STATUS::_403 )
			return false;
		m_sError = TlsMsg::MoveToString();
		ReportError ( nullptr, HttpErrorType_e::Parse, EHTTP_STATUS::_400 );
		return false;
	}

	// filter_path and _source uri params
	ProcessKbnResult ( GetOptions()( "_source" ), GetOptions()( "filter_path" ), sRes );

	BuildReply ( FromStr ( sRes ), EHTTP_STATUS::_200 );
	return true;
}

bool HttpCompatHandler_c::ProcessCount()
{
	if ( IsEmpty ( GetBody() ) )
	{
		ReportError ( "request body or source parameter is required", HttpErrorType_e::Parse, EHTTP_STATUS::_400 );
		return false;
	}

	const CSphString & sIndex = GetUrlParts()[0];
	nljson tReq = nljson::parse ( GetBody().first, nullptr, false );
	if ( tReq.is_discarded())
	{
		ReportError ( "invalid body", HttpErrorType_e::Parse, EHTTP_STATUS::_400 );
		return false;
	}

	CSphString sRes;
	if ( !DoSearch ( sIndex, tReq, GetFullURL(), sRes, m_eHttpCode, m_sError, GetResult() ) )
	{
		if ( m_eHttpCode==EHTTP_STATUS::_403 )
			return false;
		m_sError = sRes;
		BuildReply ( FromStr ( sRes ), EHTTP_STATUS::_400 );
		return false;
	}

	nljson tRef = nljson::parse ( sRes.cstr(), nullptr, false );
	if ( !tRef.contains ( "error" ) )
	{
		// _count transform
		// FIXME !!! work only up to limit now
		nljson tRes;
		tRes["count"] = tRef["hits"]["total"];
		tRes["_shards"] = tRef["_shards"];
		sRes = tRes.dump().c_str();
	}

	// filter_path and _source uri params
	ProcessKbnResult ( GetOptions()( "_source" ), GetOptions()( "filter_path" ), sRes );
	BuildReply ( FromStr ( sRes ), EHTTP_STATUS::_200 );
	return true;
}

void HttpCompatHandler_c::ProcessEmptyHead ()
{
	nljson tJsonRes = nljson::parse ( R"(
{
  "name" : "4e9d933ebde2",
  "cluster_name" : "docker-cluster",
  "cluster_uuid" : "Z7igA6xDRDKCVwnMuyXCOQ",
  "version" : {
    "number" : "7.4.1",
    "build_flavor" : "default",
    "build_type" : "docker",
    "build_hash" : "fc0eeb6e2c25915d63d871d344e3d0b45ea0ea1e",
    "build_date" : "2019-10-22T17:16:35.176724Z",
    "build_snapshot" : false,
    "lucene_version" : "10.3.1",
    "minimum_wire_compatibility_version" : "6.8.0",
    "minimum_index_compatibility_version" : "6.0.0-beta1"
  },
  "tagline" : "You Know, for Search"
}
)" );

	std::string sRes = tJsonRes.dump();
	BuildReplyHead ( FromStd ( sRes ), EHTTP_STATUS::_200 );
}

// POST and PUT of <table>/_doc[/<id>] and <table>/_create/<id>; names with '.' or '_' belong to Kibana and the ES API
static bool IsInsertDocRequest ( int iReqType, const StrVec_t & dUrlParts )
{
	if ( ( iReqType!=HTTP_POST && iReqType!=HTTP_PUT ) || dUrlParts.GetLength()<2 || dUrlParts.GetLength()>3 )
		return false;

	if ( dUrlParts[0].Begins ( "." ) || dUrlParts[0].Begins ( "_" ) )
		return false;

	return dUrlParts[1]=="_doc" || ( dUrlParts[1]=="_create" && dUrlParts.GetLength()==3 );
}

// POST or PUT of <table>/_update/<id>, with the same rule for names
static bool IsPartialReplaceRequest ( int iReqType, const StrVec_t & dUrlParts )
{
	return ( iReqType==HTTP_POST || iReqType==HTTP_PUT ) && dUrlParts.GetLength()==3 && dUrlParts[1]=="_update"
		&& !dUrlParts[0].Begins ( "." ) && !dUrlParts[0].Begins ( "_" );
}

bool HttpCompatHandler_c::ProcessInsertDoc()
{
	const CSphString & sTable = GetUrlParts()[0];
	if ( !CheckIndexPerms ( AuthAction_e::WRITE, sTable ) )
		return false;

	JsonObj_c tDoc ( GetBody() );
	if ( !tDoc || !tDoc.IsObj() )
	{
		ReportError ( "request body or source parameter is required", HttpErrorType_e::Parse, EHTTP_STATUS::_400 );
		return false;
	}

	JsonObj_c tRequest;
	tRequest.AddStr ( "table", sTable );
	// an id which is not a number gives an automatic one
	errno = 0;
	int64_t iDocid = GetUrlParts().GetLength()==3 ? strtoll ( GetUrlParts()[2].cstr(), nullptr, 10 ) : 0;
	if ( errno==ERANGE )
	{
		FormatError ( EHTTP_STATUS::_400, "document id '%s' is out of range", GetUrlParts()[2].cstr() );
		return false;
	}
	if ( iDocid )
		tRequest.AddInt ( "id", iDocid );
	tRequest.AddItem ( "doc", tDoc );
	CSphString sRequest = tRequest.AsString();

	SqlStmt_t tStmt;
	DocID_t tDocId = 0;
	if ( !sphParseJsonInsert ( FromStr ( sRequest ), tStmt, tDocId, false, m_sError ) )
	{
		ReportError ( nullptr, HttpErrorType_e::Parse, EHTTP_STATUS::_400 );
		return false;
	}

	// an insert into a missing table creates it
	CSphString sNewTable = tStmt.m_sIndex;
	if ( tStmt.m_sCluster.IsEmpty() && NeedsAutoSchema ( sNewTable ) && !CheckIndexPerms ( AuthAction_e::SCHEMA, sNewTable ) )
		return false;

	JsonObj_c tResult;
	if ( !AutoCreateTableForDocument ( tStmt, FromStr ( sRequest ), true, m_sError ) || !ProcessInsert ( tStmt, tDocId, tResult, m_sError, ResultSetFormat_e::MntSearch ) )
	{
		ReportError ( nullptr, HttpErrorType_e::ActionRequestValidation, EHTTP_STATUS::_409, tStmt.m_sIndex.cstr() );
		return false;
	}

	tResult.DelItem ( "id" );
	auto dLastIdStrings = session::LastIdStrings();
	if ( dLastIdStrings.IsEmpty() )
		tResult.AddUint ( "_id", tDocId );
	else
		tResult.AddStr ( "_id", dLastIdStrings[0].cstr() );

	CSphString sReply = tResult.AsString();
	BuildReply ( FromStr ( sReply ), EHTTP_STATUS::_200 );
	return true;
}

bool HttpCompatHandler_c::ProcessDeleteDoc()
{
	CSphString sIndex;
	StrVec_t dIndexes = ExpandIndexes ( GetUrlParts()[0], sIndex );
	for ( const CSphString & sName : dIndexes )
		if ( !CheckIndexPerms ( AuthAction_e::WRITE, sName ) )
			return false;
	const CSphString & sId = GetUrlParts()[2];

	if ( sIndex.IsEmpty() )
	{
		ReportMissedIndex ( GetUrlParts()[0] );
		return true;
	}

	// get document version vs _create
	int iVersion = 1;
	DocIdVer_t dIds;
	if ( !GetDocIds ( sIndex.cstr(), sId.cstr(), dIds, m_sError ) )
	{
		CompatWarning ( "doc '%s', error: %s", sId.cstr(), m_sError.cstr() );
		return false;
	}

	if ( dIds.GetLength() )
	{
		if ( dIds.GetLength()!=1 )
		{
			CompatWarning ( "multiple (%d) docs '%s' found", dIds.GetLength(), sId.cstr() );
			return false;
		}

		iVersion = dIds[0].second;

		SqlStmt_t tStmt;
		tStmt.m_sIndex = sIndex;
		tStmt.m_tQuery.m_sIndexes = sIndex;
		CSphFilterSettings & tFilter = tStmt.m_tQuery.m_dFilters.Add();
		tFilter.m_sAttrName = "id";
		tFilter.m_eType = SPH_FILTER_VALUES;
		tFilter.m_dValues.Add ( (int64_t)GetDocID ( sId.cstr() ) );
		tFilter.m_bExclude = false;

		std::unique_ptr<StmtErrorReporter_i> pReporter ( CreateHttpErrorReporter() );
		sphHandleMysqlDelete ( *pReporter.get(), tStmt, Str_t() );

		if ( pReporter->IsError() )
		{
			CompatWarning ( "doc '%s', error: %s", sId.cstr(), pReporter->GetError() );
			ReportError ( "request body or source parameter is required", HttpErrorType_e::Parse, EHTTP_STATUS::_400 );
			return false;
		}
	}

	nljson tRes;
	tRes["_index"] = sIndex.cstr();
	tRes["_type"] = "_doc";
	tRes["_id"] = sId.cstr();
	tRes["_version"] = iVersion;
	tRes["_seq_no"] = 0;
	tRes["_primary_term"] = 1;
	tRes["result"] = ( dIds.GetLength() ? "deleted" : "not_found" );
	tRes["_shards"] = nljson::parse ( R"( { "total": 1, "successful": 1, "failed": 0 } )" );

	std::string sRes = tRes.dump();
	BuildReply ( FromStd ( sRes ), EHTTP_STATUS::_200 );

	return true;
}

// POST /[cluster:]table/_update/id {"doc":{...}}
bool HttpCompatHandler_c::ProcessPartialReplace()
{
	SqlStmt_t tStmt;
	const StrVec_t dName = sphSplit ( GetUrlParts()[0].cstr(), ":" );
	if ( dName.GetLength()==2 )
		tStmt.m_sCluster = dName[0];
	tStmt.m_sIndex = dName.Last();
	CanonicalizeIndexName ( tStmt.m_sIndex );

	if ( !CheckIndexPerms ( AuthAction_e::READ, tStmt.m_sIndex ) || !CheckIndexPerms ( AuthAction_e::WRITE, tStmt.m_sIndex ) )
		return false;

	const char * szId = GetUrlParts()[2].cstr();
	char * pIdEnd = nullptr;
	errno = 0;
	const DocID_t tDocId = (DocID_t)strtoull ( szId, &pIdEnd, 10 );
	if ( pIdEnd==szId || *pIdEnd || errno==ERANGE )
	{
		FormatError ( EHTTP_STATUS::_400, "document id must be an integer, got '%s'", szId );
		return false;
	}

	const JsonObj_c tRoot ( GetBody() );
	const JsonObj_c tDoc = tRoot ? tRoot.GetItem ( "doc" ) : JsonNull;
	CSphString sError;
	if ( !tDoc || !tDoc.IsObj() )
		sError = R"("doc" object is required)";

	if ( !sError.IsEmpty() || !ParseJsonInsertSource ( tDoc, tStmt, true, sError ) )
	{
		FormatError ( EHTTP_STATUS::_400, "%s", sError.cstr() );
		return false;
	}

	// the values are floats; the text keeps the digits of a double for the conversion to the type of the column
	int iValue = 0;
	for ( const auto & tItem : tDoc )
	{
		SqlInsert_t & tValue = tStmt.m_dInsertValues[iValue++];
		if ( tValue.m_iType==SqlInsert_t::CONST_FLOAT )
		{
			char sNumber[64];
			sphPrintShortest ( sNumber, sizeof(sNumber), tItem.DblVal(), false );
			tValue.m_sVal = sNumber;
		}

		// a number above the largest bigint turns negative in a numeric column, as with INSERT; a string keeps it
		if ( tItem.IsUint() )
			tValue.m_sVal.SetSprintf ( UINT64_FMT, (uint64_t)tItem.IntVal() );
	}

	tStmt.m_eStmt = STMT_REPLACE_SET;
	tStmt.m_bNegativeDocId = *szId=='-';
	tStmt.m_sEndpoint = "_update";

	tStmt.m_tQuery.m_dFilters.Add ( MakeDocIdFilter ( tDocId, false ) );

	std::unique_ptr<StmtErrorReporter_i> pReporter ( CreateHttpErrorReporter() );
	HandlePartialReplace ( *pReporter, tStmt );
	if ( pReporter->IsError() )
	{
		FormatError ( EHTTP_STATUS::_400, "%s", pReporter->GetError() );
		return false;
	}

	nljson tRes;
	tRes["_index"] = tStmt.m_sIndex.cstr();
	tRes["updated"] = 1;
	const std::string sRes = tRes.dump();
	BuildReply ( FromStd ( sRes ), EHTTP_STATUS::_200 );
	return true;
}

static void DropTable ( const CSphString & sName )
{
	CSphString sError;
	if ( !DropIndexInt ( sName, true, false, sError ) )
		CompatWarning ( "%s", sError.cstr() );

	{
		ScWL_t tLockTbl ( g_tLockKbnTable );
		g_tKbnTable.erase ( sName.cstr() );
	}
}

// the mappings are saved with the config by a coroutine with a small stack
static constexpr int MAX_MAPPING_NESTING = 100;

bool HttpCompatHandler_c::ProcessCreateTable()
{
	assert ( GetUrlParts().GetLength() );
	const CSphString & sName = GetUrlParts()[0];

	const bool bExists = IndexIsServed ( sName );
	bool bKnownTable = false;
	if ( bExists )
	{
		ScRL_t tLockTbl ( g_tLockKbnTable );
		bKnownTable = g_tKbnTable.contains ( sName.cstr() );
	}

	if ( bKnownTable )
	{
		ReportExistingIndex ( sName );
		return true;
	}

	if ( IsEmpty ( GetBody() ) )
	{
		ReportError ( "request body or source parameter is required", HttpErrorType_e::Parse, EHTTP_STATUS::_400 );
		return false;
	}

	nljson tTbl = nljson::parse ( GetBody().first, nullptr, false );
	if ( tTbl.is_discarded() )
	{
		ReportError ( "request body or source parameter is required", HttpErrorType_e::Parse, EHTTP_STATUS::_400 );
		return false;
	}

	// direct create index path (wo template)
	if ( !tTbl.contains( "mappings" ) )
	{
		ReportError ( "request body mappings is required", HttpErrorType_e::Parse, EHTTP_STATUS::_400 );
		return false;
	}

	if ( IsJsonNestedTooDeep ( GetBody(), MAX_MAPPING_NESTING ) )
	{
		CSphString sError;
		sError.SetSprintf ( "mappings are nested deeper than %d levels", MAX_MAPPING_NESTING );
		ReportError ( sError.cstr(), HttpErrorType_e::Parse, EHTTP_STATUS::_400 );
		return false;
	}

	if ( !IsConfigless() )
	{
		ReportError ( "CREATE TABLE requires data_dir to be set in the config file", HttpErrorType_e::IllegalArgument, EHTTP_STATUS::_400 );
		return false;
	}

	// only a Kibana table may be recreated without meta at json file; any other table holds user data
	if ( bExists && !IsKbnTableName ( sName ) )
	{
		ReportExistingIndex ( sName );
		return true;
	}

	// need to delete table loaded by manticore but without meta at json file
	if ( bExists )
		DropTable ( sName );

	ComplexFields_t dFields;
	CreateTableSettings_t tOpts;
	CreateKbnTable ( tOpts, tTbl, dFields );

	StrVec_t dWarnings;
	if ( !CreateNewIndexConfigless ( sName, tOpts, dWarnings, m_sError ) )
	{
		ReportError ( nullptr, HttpErrorType_e::IllegalArgument, EHTTP_STATUS::_400 );
		return true;
	}

	for ( const CSphString & sWarn : dWarnings )
		CompatWarning ( "%s", sWarn.cstr() );

	{
		ScWL_t tLockTbl ( g_tLockKbnTable );
		g_tKbnTable[sName.cstr()] = tTbl;
	}

	COMPATINFO << "created table '" << sName.cstr() << "'";

	nljson tRes = nljson::parse ( R"(
{
    "acknowledged": true, 
    "shards_acknowledged": true
})" );
	tRes["index"] = sName.cstr();

	std::string sRes = tRes.dump();
	BuildReply ( FromStd ( sRes ), EHTTP_STATUS::_200 );
	return true;
}

void HttpCompatHandler_c::ProcessDeleteTable()
{
	const CSphString & sName = GetUrlParts()[0];
	{
		auto tIndex ( GetServed ( sName ) );
		if ( !tIndex )
		{
			m_sError.SetSprintf ( "no such index [%s]", sName.cstr() );
			ReportError ( nullptr, HttpErrorType_e::IndexNotFound, EHTTP_STATUS::_404, sName.cstr() );
			return;
		}
	}

	DropTable ( sName );

	const char * sRes = "{ \"acknowledged\": true }";
	BuildReply ( FromSz ( sRes ), EHTTP_STATUS::_200 );
}

void HttpCompatHandler_c::ProcessRefresh ( const CSphString * pName )
{
	if ( pName )
	{
		auto tIndex ( GetServed ( *pName ) );
		if ( !tIndex )
		{
			ReportMissedIndex ( *pName );
			return;
		}
	}

	const char * sRes = "{ \"_shards\": { \"total\": 1, \"successful\": 1, \"failed\": 0 } }";
	BuildReply ( FromSz ( sRes ), EHTTP_STATUS::_200 );
}

void HttpCompatHandler_c::ProcessCCR()
{
	const char * sRes = "{ \"follower_indices\": [] }";
	BuildReplyHead ( FromSz ( sRes ), EHTTP_STATUS::_200 );
}

void HttpCompatHandler_c::ProcessILM()
{
	nljson tItems = nljson::parse ( R"({})" );

	ServedSnap_t hLocal = g_pLocalIndexes->GetHash();
	for ( const auto & tIt : *hLocal )
	{
		if ( !tIt.second )
			continue;

		if ( !CanReadTable ( tIt.first ) )
			continue;

		nljson tItem = nljson::parse ( R"({"managed": false})" );
		tItem["index"] = tIt.first.cstr();

		tItems[tIt.first.cstr()] = tItem;
	}

	nljson tRes = nljson::parse ( R"({})" );
	tRes["indices"] = tItems;
	std::string sRes = tRes.dump();
	BuildReplyHead ( FromStd ( sRes ), EHTTP_STATUS::_200 );
}

bool HttpCompatHandler_c::CheckIndexPerms ( AuthAction_e eAction, const CSphString & sIndex )
{
	return HttpCheckPerms ( session::GetUser(), eAction, sIndex, m_eHttpCode, m_sError, GetResult() );
}

bool HttpCompatHandler_c::SendEsReply ( const EsReply_t & tReply )
{
	BuildReplyHead ( FromStd ( tReply.m_sBody ), tReply.m_eStatus );
	return true;
}

// names which es_compat has loaded keep their stored replies
static bool IsStoredKbnName ( const CSphString & sName )
{
	ScRL_t tLockTbl ( g_tLockKbnTable );
	return g_tKbnTable.contains ( sName.cstr() );
}

// Requests of Kibana, OpenSearch Dashboards and ingest tools which daemon/es_compat.h answers.
// Returns false when the request is not one of them.
bool HttpCompatHandler_c::ProcessEsRequest ( bool & bOk )
{
	const StrVec_t & dUrl = m_dUrlParts;
	const int iParts = dUrl.GetLength();
	const bool bRead = GetRequestType()==HTTP_GET || GetRequestType()==HTTP_HEAD;
	const bool bPost = GetRequestType()==HTTP_POST;
	const bool bWrite = bPost || GetRequestType()==HTTP_PUT;
	const bool bDelete = GetRequestType()==HTTP_DELETE;
	if ( !iParts || !( bRead || bWrite || bDelete ) || ( bRead && IsStoredKbnName ( dUrl[0] ) ) )
		return false;

	const CSphString & sFirst = dUrl[0];
	const CSphString & sLast = dUrl.Last();
	const bool bKibana = sFirst==".kibana" || sFirst==".kibana_task_manager";

	auto Reply = [this, &bOk] ( const EsReply_t & tReply ) { bOk = SendEsReply ( tReply ); return true; };
	auto Refused = [&bOk] { bOk = false; return true; };

	if ( bKibana && iParts==3 && !GetServed ( sFirst ) )
	{
		const CSphString & sAction = dUrl[1];
		const bool bDoc = sAction=="_doc";
		const bool bCreate = sAction=="_create";
		if ( bDelete && bDoc )
			return CheckIndexPerms ( AuthAction_e::WRITE, sFirst ) ? Reply ( DeleteEsEntity ( sFirst, sLast ) ) : Refused();

		if ( bRead && bDoc )
			return CheckIndexPerms ( AuthAction_e::READ, sFirst ) ? Reply ( GetEsEntity ( sFirst, sLast ) ) : Refused();

		if ( bWrite && ( bDoc || bCreate ) )
			return CheckIndexPerms ( AuthAction_e::WRITE, sFirst ) ? Reply ( WriteEsEntity ( sFirst, sLast, GetBody(), bCreate ) ) : Refused();

		if ( bPost && sAction=="_update" )
			return CheckIndexPerms ( AuthAction_e::WRITE, sFirst ) ? Reply ( UpdateEsEntity ( sFirst, sLast, GetBody() ) ) : Refused();
	}

	if ( bPost && iParts==2 && sLast=="_search" && sFirst.Begins ( ".kibana" ) )
		return CheckIndexPerms ( AuthAction_e::READ, sFirst ) ? Reply ( SearchEsEntities ( GetBody() ) ) : Refused();

	if ( bRead && iParts==1 && bKibana && !GetServed ( sFirst ) )
		return CheckIndexPerms ( AuthAction_e::READ, sFirst ) ? Reply ( GetKibanaIndex ( sFirst ) ) : Refused();

	if ( bRead && iParts==2 && sFirst=="_alias" )
		return Reply ( GetEsAlias ( sLast ) );

	if ( bWrite && iParts==1 && sFirst=="_aliases" )
	{
		CSphString sIndex, sAlias, sError;
		if ( !ParseEsAliasRequest ( GetBody(), sIndex, sAlias, sError ) )
			return Reply ( EsError ( EHTTP_STATUS::_400, sError.cstr() ) );

		return CheckIndexPerms ( AuthAction_e::SCHEMA, sIndex ) ? Reply ( AddEsAlias ( sIndex, sAlias ) ) : Refused();
	}

	if ( ( bPost || GetRequestType()==HTTP_GET ) && iParts==1 && sFirst=="_mget" )
	{
		StrVec_t dIndexes;
		CSphString sError;
		if ( !ParseEsMgetIndexes ( GetBody(), dIndexes, sError ) )
			return Reply ( EsError ( EHTTP_STATUS::_400, sError.cstr() ) );

		for ( const CSphString & sIndex : dIndexes )
			if ( !CheckIndexPerms ( AuthAction_e::READ, sIndex ) )
				return Refused();

		return Reply ( MgetEsEntities ( GetBody() ) );
	}

	if ( iParts==2 && ( sFirst=="_template" || sFirst=="_index_template" ) )
	{
		// Elasticdump reads templates and fails on an HTTP error
		if ( bRead )
		{
			EsReply_t tReply = EsError ( EHTTP_STATUS::_200, "" );
			if ( IsHead() )
				tReply.m_eStatus = EHTTP_STATUS::_404;
			return Reply ( tReply );
		}

		if ( bDelete )
			return false;

		// a template with mappings creates a table
		const nljson tBody = nljson::parse ( GetBody().first, nullptr, false );
		if ( tBody.contains ( "mappings" ) )
			return false;

		return CheckIndexPerms ( AuthAction_e::SCHEMA, sFirst ) ? Reply ( PutEsTemplate ( sLast, GetBody() ) ) : Refused();
	}

	if ( bRead && iParts>=2 && iParts<=3 && sFirst=="_cat" )
	{
		const CSphString sPattern = iParts==3 ? sLast : CSphString ( "*" );
		if ( dUrl[1]=="indices" )
			return Reply ( CatEsIndices ( sPattern ) );
		if ( dUrl[1]=="templates" )
			return Reply ( CatEsTemplates ( sPattern ) );
		if ( dUrl[1]=="plugins" && iParts==2 )
			return Reply ( CatEsPlugins() );
	}

	if ( ( bRead || bPost ) && iParts<=2 && sLast=="_field_caps" )
		return Reply ( GetEsFieldCaps ( iParts==2 ? sFirst : CSphString ( "*" ), GetBody() ) );

	if ( bRead && iParts==3 && sFirst=="_resolve" && dUrl[1]=="index" )
		return Reply ( ResolveEsIndex ( sLast ) );

	if ( bWrite && iParts==2 && sLast=="_mapping" )
	{
		// the name which CREATE TABLE gives it: documents are written to the table of that name
		CSphString sTable = sFirst;
		CanonicalizeIndexName ( sTable );
		return CheckIndexPerms ( AuthAction_e::SCHEMA, sTable ) ? Reply ( CreateEsMappingTable ( sTable, GetBody() ) ) : Refused();
	}

	EsReply_t tFixed;
	const bool bPutSettings = GetRequestType()==HTTP_PUT && iParts==2 && sFirst=="_cluster" && sLast=="settings";
	if ( ( bRead || bPost || bPutSettings ) && GetEsFixedReply ( dUrl, tFixed ) )
		return Reply ( tFixed );

	return false;
}

bool HttpCompatHandler_c::ProcessEndpoints()
{
	if ( m_dUrlParts.GetLength() && m_dUrlParts.Last().Ends ( "_msearch" ) )
		return ProcessMSearch();

	bool bEsOk = false;
	if ( ProcessEsRequest ( bEsOk ) )
		return bEsOk;

	if ( GetRequestType()==HTTP_GET || GetRequestType()==HTTP_HEAD )
	{
		if ( !m_dUrlParts.GetLength() )
		{
			ProcessEmptyHead();
			return true;
		}

		if ( m_dUrlParts.GetLength()>1 && m_dUrlParts[1].Begins( "_" ) &&
			m_dUrlParts[1]=="_doc" &&
			( m_dUrlParts[0]==g_sKbnTableName || m_dUrlParts[0]==g_sKbnTableAlias ) )
		{
			if ( !CheckIndexPerms ( AuthAction_e::READ, m_dUrlParts[0] ) )
				return false;
			if ( ProcessKbnTableDoc() )
				return true;
		}

		if ( ( m_dUrlParts.GetLength() && m_dUrlParts[0]=="_rollup" ) || ( m_dUrlParts.GetLength()>=2 && m_dUrlParts[1]=="_rollup" )
			|| ( m_dUrlParts.GetLength() && m_dUrlParts[0]=="_ingest" ) )
		{
			EmptyReply();
			return true;
		}

		if ( m_dUrlParts.GetLength()>=2 && m_dUrlParts[1]=="_ilm" )
		{
			ProcessILM();
			return true;
		}

		if ( m_dUrlParts.GetLength()>=2 && m_dUrlParts[1]=="_ccr" )
		{
			if ( !CheckIndexPerms ( AuthAction_e::READ, m_dUrlParts[0] ) )
				return false;
			ProcessCCR();
			return true;
		}

		if ( m_dUrlParts.GetLength() )
		{
			// names starting with '_' are ES API stubs (/_nodes, /_xpack), not tables
			if ( !m_dUrlParts[0].Begins ( "_" ) && !CheckIndexPerms ( AuthAction_e::READ, m_dUrlParts[0] ) )
				return false;
			ProcessKbnTableGet();
			return true;
		}
	}

	if ( ( GetRequestType()==HTTP_POST || GetRequestType()==HTTP_PUT ) && m_dUrlParts.GetLength()==3 && m_dUrlParts[1]=="_update" )
		return ProcessPartialReplace();

	if ( IsInsertDocRequest ( GetRequestType(), m_dUrlParts ) )
		return ProcessInsertDoc();

	if ( GetRequestType()==HTTP_POST && m_dUrlParts.GetLength()>1 && m_dUrlParts[1]=="_search" )
		return ProcessSearch();

	if ( GetRequestType()==HTTP_POST && m_dUrlParts.GetLength()>1 && m_dUrlParts[1]=="_count" )
		return ProcessCount();

	if ( GetRequestType()==HTTP_PUT )
	{
		if ( m_dUrlParts.GetLength() && m_dUrlParts[0]=="_monitoring" )
		{
			ProcessIgnored();
			return true;
		}

		if ( m_dUrlParts.GetLength() )
		{
			if ( !CheckIndexPerms ( AuthAction_e::SCHEMA, m_dUrlParts[0] ) )
				return false;
			return ProcessCreateTable();
		}
	}

	if ( GetRequestType()==HTTP_DELETE && m_dUrlParts.GetLength()>2 && m_dUrlParts[1]=="_doc" )
	{
		if ( ProcessDeleteDoc() )
			return true;
		if ( m_eHttpCode==EHTTP_STATUS::_403 )
			return false;
	}

	if ( GetRequestType()==HTTP_DELETE && m_dUrlParts.GetLength()==1 )
	{
		if ( !CheckIndexPerms ( AuthAction_e::SCHEMA, m_dUrlParts[0] ) )
			return false;
		ProcessDeleteTable();
		return true;
	}

	if ( GetRequestType()==HTTP_POST && m_dUrlParts.GetLength()>=2 && m_dUrlParts[1]=="_refresh" )
	{
		if ( !CheckIndexPerms ( AuthAction_e::READ, m_dUrlParts[0] ) )
			return false;
		ProcessRefresh ( m_dUrlParts.Begin() );
		return true;
	}
	if ( GetRequestType()==HTTP_POST && m_dUrlParts.GetLength()>=1 && m_dUrlParts[0]=="_refresh" )
	{
		ProcessRefresh ( nullptr );
		return true;
	}

	if ( ( GetRequestType()==HTTP_POST || GetRequestType()==HTTP_PUT ) && m_dUrlParts.GetLength() && m_dUrlParts[0]=="_monitoring" )
	{
		ProcessIgnored();
		return true;
	}

	FormatError ( EHTTP_STATUS::_501, "%s - unsupported endpoint", GetFullURL().cstr() );
	return false;
}

static void DropKbnTables()
{
	CSphVector<CSphString> dIdx;
	{
		ScRL_t tLock ( g_tLockKbnTable );
		for ( auto & tTbl : g_tKbnTable.items() )
			if ( IsKbnTableName ( tTbl.key().c_str() ) )
				dIdx.Add ( tTbl.key().c_str() );
	}
	{
		ScWL_t tLock ( g_tLockKbnTable );
		g_tKbnTable = nljson::parse ( "{}" );
	}

	// look for local indexes with kibana names; the snapshot must be gone before the drop, which waits for its users
	{
		ServedSnap_t hLocal = g_pLocalIndexes->GetHash();
		for ( const auto & tIt : *hLocal )
		{
			if ( !tIt.second )
				continue;

			if ( IsKbnTableName ( tIt.first ) )
				dIdx.Add ( tIt.first );
		}
	}

	dIdx.Uniq();

	CSphString sError;
	for ( const CSphString & sName : dIdx )
	{
		if ( !DropIndexInt ( sName, true, false, sError ) )
			CompatWarning ( "%s", sError.cstr() );
	}

	if ( dIdx.GetLength() )
		CompatWarning ( "dropped %d system tables", dIdx.GetLength() );
}

bool SetLogManagement ( const CSphString & sVal, CSphString & sError )
{
	g_bEnabled = ( sVal=="on" || sVal=="1" || sVal=="dashboards" );
	DropKbnTables();

	if ( IsLogManagementEnabled() )
	{
		nljson tSys = GetSystemTable();
		g_tKbnTable.update ( tSys );
		CreateKbnIndexes();
	}

	return true;
}

bool IsLogManagementEnabled ()
{
	return g_bEnabled;
}

HttpCompatBaseHandler_c::HttpCompatBaseHandler_c ( Str_t sBody, int iReqType, const SmallStringHash_T<CSphString> & hOpts )
	: m_sBody ( sBody )
	, m_iReqType ( iReqType )
	, m_hOpts ( hOpts )
{
	const CSphString & sEndpoint = m_hOpts["endpoint"];
	m_dUrlParts = SplitURL ( sEndpoint );
}

HttpCompatHandler_c::HttpCompatHandler_c ( Str_t sBody, int iReqType, const SmallStringHash_T<CSphString> & hOpts )
	: HttpCompatBaseHandler_c ( sBody, iReqType, hOpts )
{
	// table names are not case sensitive; other names keep their case
	if ( m_dUrlParts.GetLength()>1 )
	{
		CSphString sTable = m_dUrlParts[0];
		CanonicalizeIndexName ( sTable );
		if ( GetServed ( sTable ) || GetDistr ( sTable ) )
			m_dUrlParts[0] = sTable;
	}
}

bool HttpCompatHandler_c::Process()
{
	CSphString sRefBody;
	bool bDumpHttp = false;
	if ( !m_sLogHttpFilter.IsEmpty() && sphWildcardMatch ( GetOptions()["endpoint"].cstr(), m_sLogHttpFilter.cstr() ) )
	{
		bDumpHttp = true;
		sRefBody = GetBody();
	}

	bool bOk = false;
	// the requests are read as JSON documents all over this handler; a value of an unexpected type throws
	try
	{
		bOk = ProcessEndpoints();
	} catch ( const nljson::exception & tErr )
	{
		const CSphString sReply = JsonEncodeResultError ( tErr.what(), GetErrorTypeName ( HttpErrorType_e::Parse ), 400 );
		BuildReply ( FromStr ( sReply ), EHTTP_STATUS::_400 );
		bOk = true;
	}

	if ( !bOk || !m_sError.IsEmpty() )
	{
		bOk = false;
		if ( m_sError.IsEmpty() )
			FormatError ( EHTTP_STATUS::_501, "%s - unsupported endpoint", GetFullURL().cstr() );

		COMPATINFO << m_sError.cstr();
	}
	
	if ( !bOk || bDumpHttp )
	{
		if ( !bOk )
			DumpHttp ( GetRequestType(), GetFullURL(), GetBody() );
		else
			DumpHttp ( GetRequestType(), GetFullURL(), FromStr ( sRefBody ), m_dData );
	}

	ScopedMutex_t tLock ( m_tReqStatLock );
	m_tReqStat.AddUnique ( GetFullURL() )++;
	return bOk;
}

void HttpCompatHandler_c::SetLogFilter ( const CSphString & sVal )
{
	if ( sVal=="dumpq" )
	{
		StringBuilder_c tOut ( "\n" );

		ScopedMutex_t tLock ( m_tReqStatLock );
		for ( const auto & tIt : m_tReqStat )
			tOut.Appendf ( "%s, total = %d", tIt.first.cstr(), tIt.second );
		tOut.Appendf ( "total %d\n", m_tReqStat.GetLength() );

		COMPATINFO << tOut;
		return;
	}
	m_sLogHttpFilter = sVal;
}

void HttpCompatBaseHandler_c::BuildReplyHead ( Str_t sRes, EHTTP_STATUS eStatus )
{
	m_eHttpCode = eStatus;
	HttpBuildReplyHead ( GetResult(), eStatus, sRes.first, sRes.second, IsHead() );
}

void HttpCompatHandler_c::EmptyReply()
{
	const char * sRes = "{}";
	BuildReplyHead ( FromSz ( sRes ), EHTTP_STATUS::_200 );
}

void HttpCompatHandler_c::ReportMissedIndex ( const CSphString & sIndex )
{
	m_sError.SetSprintf ( "no such index [%s]", sIndex.cstr() );
	ReportError ( nullptr, HttpErrorType_e::IndexNotFound, EHTTP_STATUS::_404, sIndex.cstr() );
}

void HttpCompatHandler_c::ReportExistingIndex ( const CSphString & sIndex )
{
	m_sError.SetSprintf ( "index [%s] already exists", sIndex.cstr() );
	ReportError ( nullptr, HttpErrorType_e::ResourceAlreadyExists, EHTTP_STATUS::_400, sIndex.cstr() );
}

void HttpCompatHandler_c::ReportIncorrectMethod ( const char * sAllowed )
{
	m_sError.SetSprintf ( "Incorrect HTTP method for uri [%s] and method [%s], allowed: [%s]", GetFullURL().cstr(), http_method_str ( (http_method)GetRequestType() ), sAllowed );
	ReportError ( nullptr, HttpErrorType_e::Unknown, EHTTP_STATUS::_405, nullptr );
}

void HttpCompatHandler_c::ReportMissedScript ( const CSphString & sIndex )
{
	CompatWarning ( "missed script '%s' at '%s' body '%s'", sIndex.cstr(), GetFullURL().cstr(), GetBody().first );
	ReportError ( "failed to execute script", HttpErrorType_e::IllegalArgument, EHTTP_STATUS::_400 );
}

CSphMutex HttpCompatHandler_c::m_tReqStatLock;
SmallStringHash_T<int> HttpCompatHandler_c::m_tReqStat;
CSphString HttpCompatHandler_c::m_sLogHttpFilter;

std::unique_ptr<HttpHandler_c> CreateCompatHandler ( Str_t sBody, int iReqType, const SmallStringHash_T<CSphString> & hOpts )
{
	// writing a document does not depend on log management
	const CSphString * pEndpoint = hOpts ( "endpoint" );
	bool bDocument = false;
	if ( pEndpoint )
	{
		const StrVec_t dUrlParts = SplitURL ( *pEndpoint );
		bDocument = IsInsertDocRequest ( iReqType, dUrlParts ) || IsPartialReplaceRequest ( iReqType, dUrlParts );
	}

	if ( IsLogManagementEnabled() || bDocument )
		return std::make_unique<HttpCompatHandler_c>( sBody, iReqType, hOpts );

	return nullptr;
}

void SetLogHttpFilter ( const CSphString & sVal )
{
	HttpCompatHandler_c::SetLogFilter ( sVal );
}
