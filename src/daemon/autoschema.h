//
// Copyright (c) 2017-2026, Manticore Software LTD (https://manticoresearch.com)
// All rights reserved
//
// This program is free software; you can redistribute it and/or modify
// it under the terms of the GNU General Public License. You should have
// received a copy of the GPL license along with this program; if you
// did not, you can find it at http://www.gnu.org
//

#pragma once

#include "indexsettings.h"
#include "searchdsql.h"
#include "sphinxjson.h"

enum class AutoType_e : BYTE
{
	NONE,		// only nulls seen so far
	BOOL,
	INTEGER,
	BIGINT,
	FLOAT,
	TEXT,
	STRING,
	INDEXED_STRING,
	TIMESTAMP,
	MVA,
	MVA64,
	JSON,
	INDEXED_JSON
};

/// the kind of request whose insert creates the table
enum class AutoSchemaSource_e : BYTE
{
	SQL,
	JSON,
	ELASTIC
};

/// detects the columns of a missing table from the values of its first insert
class AutoSchema_c
{
public:
	/// Elasticsearch-like requests get indexed strings and JSON. They and SQL statements get infix search,
	/// which CALL AUTOCOMPLETE and OPTION fuzzy=1 need
	explicit AutoSchema_c ( AutoSchemaSource_e eSource = AutoSchemaSource_e::SQL ) : m_eSource ( eSource ) {}

	/// add the rows of an SQL INSERT
	bool	AddRows ( const SqlStmt_t & tStmt, CSphString & sError );

	/// add one JSON document
	bool	AddDocument ( const JsonObj_c & tDoc, CSphString & sError );

	bool	MakeCreateTable ( CreateTableSettings_t & tCreateTable, CSphString & sError ) const;

	/// drop from a one-row insert the columns which got no type, as the created table lacks them
	void	RemoveNullColumns ( SqlStmt_t & tStmt ) const;

private:
	struct Column_t
	{
		CSphString	m_sName;
		AutoType_e	m_eType = AutoType_e::NONE;
	};

	CSphVector<Column_t>	m_dColumns;
	AutoSchemaSource_e		m_eSource;

	void	AddValue ( const CSphString & sName, AutoType_e eType, StringBuilder_c & sIncompatible );
};
