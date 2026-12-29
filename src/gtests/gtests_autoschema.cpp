//
// Copyright (c) 2017-2026, Manticore Software LTD (https://manticoresearch.com)
// All rights reserved
//
// This program is free software; you can redistribute it and/or modify
// it under the terms of the GNU General Public License. You should have
// received a copy of the GPL license along with this program; if you
// did not, you can find it at http://www.gnu.org
//

#include <gtest/gtest.h>

#include "daemon/autoschema.h"

static CSphString ColumnTypes ( const CreateTableSettings_t & tCreateTable )
{
	StringBuilder_c sRes ( "," );
	for ( const auto & tAttr : tCreateTable.m_dAttrs )
		sRes.Sprintf ( "%s:%d%s", tAttr.m_tAttr.m_sName.cstr(), (int)tAttr.m_tAttr.m_eAttrType, tAttr.m_bIndexed ? "i" : "" );
	for ( const auto & tField : tCreateTable.m_dFields )
		sRes.Sprintf ( "%s:field", tField.m_sName.cstr() );
	return (CSphString)sRes;
}

static CSphString DetectJson ( std::initializer_list<const char *> dDocs, bool bElasticLike=false )
{
	AutoSchema_c tSchema ( bElasticLike ? AutoSchemaSource_e::ELASTIC : AutoSchemaSource_e::JSON );
	CSphString sError;
	for ( const char * szDoc : dDocs )
		if ( !tSchema.AddDocument ( JsonObj_c ( szDoc ), sError ) )
			return sError;

	CreateTableSettings_t tCreateTable;
	if ( !tSchema.MakeCreateTable ( tCreateTable, sError ) )
		return sError;

	return ColumnTypes ( tCreateTable );
}

static CSphString Expected ( std::initializer_list<std::pair<const char *, ESphAttr>> dAttrs, std::initializer_list<const char *> dFields = {} )
{
	StringBuilder_c sRes ( "," );
	for ( const auto & tAttr : dAttrs )
		sRes.Sprintf ( "%s:%d", tAttr.first, (int)tAttr.second );
	for ( const char * szField : dFields )
		sRes.Sprintf ( "%s:field", szField );
	return (CSphString)sRes;
}

TEST ( autoschema, scalar_types )
{
	ASSERT_STREQ ( DetectJson ( { R"({"i":1,"b":2147483648,"f":0.5,"o":true,"n":null,"id":5,"@timestamp":"x"})" } ).cstr(),
		Expected ( { { "i", SPH_ATTR_INTEGER }, { "b", SPH_ATTR_BIGINT }, { "f", SPH_ATTR_FLOAT }, { "o", SPH_ATTR_BOOL }, { "@timestamp", SPH_ATTR_TIMESTAMP } } ).cstr() );
}

TEST ( autoschema, string_types )
{
	ASSERT_STREQ ( DetectJson ( { R"({"e":"test@mail.com","t":"some text","d":"2000-01-01"})" } ).cstr(),
		Expected ( { { "e", SPH_ATTR_STRING }, { "d", SPH_ATTR_TIMESTAMP } }, { "t" } ).cstr() );

	for ( const char * szDate : { "2000-01-01T01", "2000-01-01T01:01", "2000-01-01T01:01:01", "2000-01-01T01:01:01.001" } )
	{
		CSphString sDoc;
		sDoc.SetSprintf ( R"({"d":"%s"})", szDate );
		ASSERT_STREQ ( DetectJson ( { sDoc.cstr() } ).cstr(), Expected ( { { "d", SPH_ATTR_TIMESTAMP } } ).cstr() ) << szDate;
	}

	// a timestamp column would not keep these as written
	for ( const char * szText : { "2000-01-01 01:01:01", "2000-01-01T01:01:01+01:00", "2000-01-01T01:01:01Z", "2000-13-45" } )
	{
		CSphString sDoc;
		sDoc.SetSprintf ( R"({"d":"%s"})", szText );
		ASSERT_STREQ ( DetectJson ( { sDoc.cstr() } ).cstr(), Expected ( {}, { "d" } ).cstr() ) << szText;
	}
}

// the Elasticsearch-like endpoints index strings and objects
TEST ( autoschema, elastic_like )
{
	CSphString sExpected;
	sExpected.SetSprintf ( "e:%d,t:%d,o:%di,d:%d,e:field,t:field", (int)SPH_ATTR_STRING, (int)SPH_ATTR_STRING, (int)SPH_ATTR_JSON, (int)SPH_ATTR_TIMESTAMP );
	ASSERT_STREQ ( DetectJson ( { R"({"e":"test@mail.com","t":"some text","o":{"a":1},"d":"2000-01-01"})" }, true ).cstr(), sExpected.cstr() );
}

TEST ( autoschema, arrays_and_objects )
{
	ASSERT_STREQ ( DetectJson ( { R"({"m":[1,2],"b":[1,1099511627776],"f":[1,0.5],"o":{"a":1},"e":[]})" } ).cstr(),
		Expected ( { { "m", SPH_ATTR_UINT32SET }, { "b", SPH_ATTR_INT64SET }, { "f", SPH_ATTR_JSON }, { "o", SPH_ATTR_JSON }, { "e", SPH_ATTR_UINT32SET } } ).cstr() );
}

TEST ( autoschema, integer_edges )
{
	ASSERT_STREQ ( DetectJson ( { R"({"neg":-1,"zero":0,"max":2147483647,"over":2147483648,"low":-2147483649,"huge":18446744073709551615})" } ).cstr(),
		Expected ( { { "neg", SPH_ATTR_BIGINT }, { "zero", SPH_ATTR_INTEGER }, { "max", SPH_ATTR_INTEGER }, { "over", SPH_ATTR_BIGINT }, { "low", SPH_ATTR_BIGINT }, { "huge", SPH_ATTR_BIGINT } } ).cstr() );

	ASSERT_STREQ ( DetectJson ( { R"({"empty":[],"neg":[-1,2]})" } ).cstr(),
		Expected ( { { "empty", SPH_ATTR_UINT32SET }, { "neg", SPH_ATTR_INT64SET } } ).cstr() );

	// a negative number in a later document widens the column
	ASSERT_STREQ ( DetectJson ( { R"({"i":1,"m":[1]})", R"({"i":-1,"m":[-1]})" } ).cstr(),
		Expected ( { { "i", SPH_ATTR_BIGINT }, { "m", SPH_ATTR_INT64SET } } ).cstr() );
}

TEST ( autoschema, merge_and_incompatible )
{
	ASSERT_STREQ ( DetectJson ( { R"({"a":1,"b":"some text","c":null})", R"({"a":1.5,"b":"test@mail.com","c":1})" } ).cstr(),
		Expected ( { { "a", SPH_ATTR_FLOAT }, { "c", SPH_ATTR_INTEGER } }, { "b" } ).cstr() );

	ASSERT_STREQ ( DetectJson ( { R"({"col1":1,"col2":"a b"})", R"({"col1":"a b","col2":[1]})" } ).cstr(),
		"Incompatible types in 'col1': 'text int',; 'col2': 'multi text'," );
}
