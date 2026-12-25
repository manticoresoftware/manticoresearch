//
// Copyright (c) 2017-2026, Manticore Software LTD (https://manticoresearch.com)
// All rights reserved
//
// This program is free software; you can redistribute it and/or modify
// it under the terms of the GNU General Public License. You should have
// received a copy of the GPL license along with this program; if you
// did not, you can find it at http://www.gnu.org/
//

#pragma once

#include "searchdaemon.h"
#include "searchdhttp.h"
#include "nlohmann/json.hpp"

// Elasticsearch and OpenSearch requests which Kibana, OpenSearch Dashboards and ingest tools send.
// The caller checks the permissions for the tables named in a request; lists show only readable tables.

// clients compare replies byte by byte, so keys keep the order in which they were added
using EsJson_t = nlohmann::ordered_json;

struct EsReply_t
{
	EHTTP_STATUS	m_eStatus = EHTTP_STATUS::_200;
	std::string		m_sBody;
};

EsReply_t EsOk ( const EsJson_t & tBody );
EsReply_t EsError ( EHTTP_STATUS eStatus, const char * szError );

// defined by the HTTP compatibility handler
bool InsertDoc ( Str_t sSrc, bool bReplace, CSphString & sError );

// startup settings
void SetKibanaVersion ( const CSphString & sVersion );
void AddEsNodeListener ( const ListenerDesc_t & tDesc );

// aliases, saved objects and templates, kept in system.kibana_* tables
bool ParseEsAliasRequest ( Str_t sBody, CSphString & sIndex, CSphString & sAlias, CSphString & sError );
EsReply_t AddEsAlias ( const CSphString & sIndex, const CSphString & sAlias );
EsReply_t GetEsAlias ( const CSphString & sAlias );
EsReply_t GetKibanaIndex ( const CSphString & sAlias );

EsReply_t WriteEsEntity ( const CSphString & sAlias, const CSphString & sId, Str_t sBody, bool bCreateOnly );
EsReply_t GetEsEntity ( const CSphString & sAlias, const CSphString & sId );
EsReply_t UpdateEsEntity ( const CSphString & sAlias, const CSphString & sId, Str_t sBody );
EsReply_t DeleteEsEntity ( const CSphString & sAlias, const CSphString & sId );
EsReply_t SearchEsEntities ( Str_t sBody );
bool ParseEsMgetIndexes ( Str_t sBody, StrVec_t & dIndexes, CSphString & sError );
EsReply_t MgetEsEntities ( Str_t sBody );
// Kibana's own tables: recreated at start from the stored mappings, so their names may break the usual rule
bool IsKbnTableName ( const CSphString & sName );

/// stores the saved objects of the source lines of /_bulk actions; lines with other objects are skipped
bool ImportEsObjects ( const VecTraits_T<Str_t> & dSources, int & iImported, CSphString & sError );

EsReply_t PutEsTemplate ( const CSphString & sName, Str_t sBody );
EsReply_t CatEsTemplates ( const CSphString & sPattern );

// replies built from the tables and fixed replies
bool GetEsFixedReply ( const StrVec_t & dUrl, EsReply_t & tReply );
EsReply_t CatEsIndices ( const CSphString & sPattern );
EsReply_t CatEsPlugins();
EsReply_t GetEsFieldCaps ( const CSphString & sPattern, Str_t sBody );
EsReply_t ResolveEsIndex ( const CSphString & sPattern );
EsReply_t CreateEsMappingTable ( const CSphString & sName, Str_t sBody );

// shared by the files above
// runs a request written as for /search, optionally with one more filter and a cutoff; sReply is what /search would send
bool RunEsSearch ( const std::string & sRequest, CSphString & sReply, CSphString & sError, const CSphFilterSettings * pFilter=nullptr, int iCutoff=-1 );

struct EsAlias_t
{
	CSphString	m_sIndex;
	CSphString	m_sAlias;
	DocID_t		m_tDocid = 0;
};
bool LoadEsAliases ( CSphVector<EsAlias_t> & dAliases, CSphString & sError );
const CSphString & GetKibanaVersion();
