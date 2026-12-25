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

#include "indexsettings.h"

#include "sphinxstd.h"
#include "sphinxint.h"
#include "memio.h"
#include "fileutils.h"
#include "dict/stem/sphinxstem.h"
#include "icu.h"
#include "jieba.h"
#include "attribute.h"
#include "knnmisc.h"
#include "indexfiles.h"
#include "tokenizer/tokenizer.h"
#include "client_task_info.h"
#include "knnlib.h"
#include "secondarylib.h"
#include "embeddingutils.h"

#if !_WIN32
	#include <glob.h>
#endif


static CreateFilenameBuilder_fn g_fnCreateFilenameBuilder = nullptr;
static AttrEngine_e	g_eAttrEngine = AttrEngine_e::ROWWISE;

void SetIndexFilenameBuilder ( CreateFilenameBuilder_fn pBuilder )
{
	g_fnCreateFilenameBuilder = pBuilder;
}


CreateFilenameBuilder_fn GetIndexFilenameBuilder()
{
	return g_fnCreateFilenameBuilder;
}


static inline SphWordID_t cast2wordid ( int64_t iVal )
{
	return *(SphWordID_t*)&iVal;
}


static const char * BigramName ( ESphBigram eType )
{
	switch ( eType )
	{
	case SPH_BIGRAM_ALL:
		return "all";

	case SPH_BIGRAM_FIRSTFREQ:
		return "first_freq";

	case SPH_BIGRAM_BOTHFREQ:
		return "both_freq";

	case SPH_BIGRAM_SECONDNUMERIC:
		return "second_numeric";

	case SPH_BIGRAM_SECONDHASDIGIT:
		return "second_has_digit";

	case SPH_BIGRAM_NONE:
	default:
		return "none";
	}
}

const char * DictFormatName ( DictFormat_e eFormat )
{
	switch ( eFormat )
	{
	case DictFormat_e::CRC:			return "crc";
	case DictFormat_e::KEYWORDS:		return "keywords";
	case DictFormat_e::KEYWORDS_V2:	return "keywords_32k";
	}

	return "keywords";
}


bool ParseDictFormat ( const CSphString & sValue, DictFormat_e & eFormat )
{
	if ( sValue=="crc" )
	{
		eFormat = DictFormat_e::CRC;
		return true;
	}

	if ( sValue=="keywords" )
	{
		eFormat = DictFormat_e::KEYWORDS;
		return true;
	}

	if ( sValue=="keywords_32k" )
	{
		eFormat = DictFormat_e::KEYWORDS_V2;
		return true;
	}

	return false;
}


int GetMaxTokenBytes ( DictFormat_e eFormat )
{
	return eFormat==DictFormat_e::KEYWORDS_V2 ? SPH_V2_MAX_TOKEN_BYTES : SPH_LEGACY_TOKEN_BYTES;
}


bool ShouldBypassMorphology ( DictFormat_e eFormat, int iTokenBytes )
{
	return eFormat==DictFormat_e::KEYWORDS_V2 && iTokenBytes>SPH_LEGACY_TOKEN_BYTES;
}

static const char * BigramDelimiterName ( BigramDelimiter_e eType )
{
	switch ( eType )
	{
	case BigramDelimiter_e::NONE:
		return "none";

	case BigramDelimiter_e::BOTH:
		return "both";

	case BigramDelimiter_e::DELIMITED:
	default:
		return "true";
	}
}


CSphString CompressionToStr ( Compression_e eComp )
{
	switch ( eComp )
	{
	case Compression_e::LZ4:
		return "lz4";

	case Compression_e::LZ4HC:
		return "lz4hc";

	case Compression_e::NONE:
	default:
		return "none";
	}
}

//////////////////////////////////////////////////////////////////////////

struct SettingsFormatterState_t
{
	FILE *				m_pFile = nullptr;
	StringBuilder_c *	m_pBuf = nullptr;
	bool				m_bFirst = true;

						SettingsFormatterState_t ( FILE * pFile );
						SettingsFormatterState_t ( StringBuilder_c & tBuf );
};


SettingsFormatterState_t::SettingsFormatterState_t ( FILE * pFile )
	: m_pFile ( pFile )
{}


SettingsFormatterState_t::SettingsFormatterState_t ( StringBuilder_c & tBuf )
	: m_pBuf ( &tBuf )
{}


class SettingsFormatter_c
{
public:
				SettingsFormatter_c ( SettingsFormatterState_t & tState, const char * szPrefix, const char * szEq, const char * szPostfix, const char * szSeparator, bool bIgnoreConf = false, bool bEscapeValues = false, ExtFilesFormat_e eExt = ExtFilesFormat_e::FILE );

	template <typename T>
	void		Add ( const char * szKey, T tVal, bool bCond );

	template <typename T>
	void		AddEmbedded ( const char * szKey, const VecTraits_T<T> & dEmbedded, bool bCond );

private:
	template <typename T>
	CSphString FormatValue(T tVal);

	SettingsFormatterState_t & m_tState;
	CSphString			m_sPrefix;
	CSphString			m_sEq;
	CSphString			m_sPostfix;
	CSphString			m_sSeparator;
	bool				m_bIgnoreCond = false;
	bool				m_bEscapeValues = false;

public:
	const ExtFilesFormat_e m_eExt = ExtFilesFormat_e::FILE;
	bool		m_bConfig = false;	// a config section: a key with several values (wordforms) takes one line per value
};


SettingsFormatter_c::SettingsFormatter_c ( SettingsFormatterState_t & tState, const char * szPrefix, const char * szEq, const char * szPostfix, const char * szSeparator, bool bIgnoreCond, bool bEscapeValues, ExtFilesFormat_e eExt )
	: m_tState			( tState )
	, m_sPrefix			( szPrefix )
	, m_sEq				( szEq )
	, m_sPostfix		( szPostfix )
	, m_sSeparator		( szSeparator )
	, m_bIgnoreCond		( bIgnoreCond )
	, m_bEscapeValues	( bEscapeValues )
	, m_eExt ( eExt )
{}

using SqlEscapedBuilder_c = EscapedStringBuilder_T<BaseQuotation_T<SqlQuotator_t>>;

template<typename T>
CSphString SettingsFormatter_c::FormatValue(T tVal) {
	SqlEscapedBuilder_c dEscaped;

	// convert tVal to CSphString
	CSphString sVal;
	dEscaped << tVal;
	dEscaped.MoveTo(sVal);

	if (!m_bEscapeValues) {
		// return plain string
		return sVal;
	}

	// build escaped string
	CSphString sRes;
	dEscaped.AppendEscapedSkippingCommaNoQuotes(sVal.cstr());
	dEscaped.MoveTo( sRes);

	return sRes;
}

template <typename T>
void SettingsFormatter_c::Add ( const char * szKey, T tVal, bool bCond )
{
	if ( !m_bIgnoreCond && !bCond )
		return;

	if ( m_tState.m_pBuf )
	{
		if ( !m_tState.m_bFirst )
			(*m_tState.m_pBuf) << m_sSeparator;

		(*m_tState.m_pBuf) << m_sPrefix << szKey << m_sEq << FormatValue(tVal) << m_sPostfix;
	}

	if ( m_tState.m_pFile )
	{
		StringBuilder_c tBuilder;
		if ( !m_tState.m_bFirst )
			tBuilder << m_sSeparator;

		tBuilder << m_sPrefix << szKey << m_sEq << FormatValue(tVal) << m_sPostfix;
		fputs ( tBuilder.cstr(), m_tState.m_pFile );
	}

	m_tState.m_bFirst = false;
}

template <typename T>
void SettingsFormatter_c::AddEmbedded ( const char * szKey, const VecTraits_T<T> & dEmbedded, bool bCond )
{
	CSphString sPlural;
	sPlural.SetSprintf( "%ss", szKey );
	Add ( sPlural.cstr(), bCond ? 1 : 0, true );

	if ( bCond )
	{
		ARRAY_FOREACH ( i, dEmbedded )
		{
			CSphString sName;
			sName.SetSprintf ( "%s [%d]", szKey, i );
			Add ( sName.cstr(), dEmbedded[i], true );
		}
	}
}


//////////////////////////////////////////////////////////////////////////

void SettingsWriter_c::DumpReadable ( SettingsFormatterState_t & tState, const CSphEmbeddedFiles & tEmbeddedFiles, FilenameBuilder_i * pFilenameBuilder ) const
{
	SettingsFormatter_c tFormatter ( tState, "", ": ", "", "\n", true );
	Format ( tFormatter, pFilenameBuilder );
}


//////////////////////////////////////////////////////////////////////////

static RtTypedAttr_t g_dRtTypedAttrs[]=
{
	{ SPH_ATTR_INTEGER,		"rt_attr_uint" },
	{ SPH_ATTR_BIGINT,		"rt_attr_bigint" },
	{ SPH_ATTR_TIMESTAMP,	"rt_attr_timestamp" },
	{ SPH_ATTR_BOOL,		"rt_attr_bool" },
	{ SPH_ATTR_FLOAT,		"rt_attr_float" },
	{ SPH_ATTR_STRING,		"rt_attr_string" },
	{ SPH_ATTR_JSON,		"rt_attr_json" },
	{ SPH_ATTR_UINT32SET,	"rt_attr_multi" },
	{ SPH_ATTR_INT64SET,	"rt_attr_multi_64" },
	{ SPH_ATTR_FLOAT_VECTOR,"rt_attr_float_vector" },
	{ SPH_ATTR_FLOAT_VECTOR_ARRAY,"rt_attr_float_vector_array" }
};


int	GetNumRtTypes()
{
	return sizeof(g_dRtTypedAttrs)/sizeof(g_dRtTypedAttrs[0]);
}


const RtTypedAttr_t & GetRtType ( int iType )
{
	return g_dRtTypedAttrs[iType];
}


const char * sphGetUuidDocidName()
{
	static const char * UUID_DOCID_ATTR = "@uuid_id";
	return UUID_DOCID_ATTR;
}

bool sphHasUuidDocid ( const ISphSchema & tSchema )
{
	const CSphColumnInfo * pDocid = tSchema.GetAttr ( sphGetDocidName() );
	if ( !pDocid || !pDocid->IsUuidLinkedDocid() )
		return false;

#ifndef NDEBUG
	const CSphColumnInfo * pUuidId = tSchema.GetAttr ( sphGetUuidDocidName() );
	assert ( pUuidId && pUuidId->m_eAttrType==SPH_ATTR_STRING );
#endif
	return true;
}


static constexpr int UUID_DOCID_LENGTH = 36;
static constexpr int UUID_DOCID_VERSION_POS = 14;
static constexpr int UUID_DOCID_VARIANT_POS = 19;
static constexpr int UUID_DOCID_GROUP_LENGTHS[] = { 8, 4, 4, 4, 12 };


static bool IsUuidHex ( char c )
{
	return ( c>='0' && c<='9' ) || ( c>='a' && c<='f' ) || ( c>='A' && c<='F' );
}


static bool IsUuidVersion ( char c )
{
	return c>='1' && c<='8';
}


static bool IsUuidVariant ( char c )
{
	return c=='8' || c=='9' || c=='a' || c=='A' || c=='b' || c=='B';
}


static bool IsUuidDocid ( Str_t tUuid )
{
	if ( !tUuid.first || tUuid.second!=UUID_DOCID_LENGTH )
		return false;

	const char * pCur = tUuid.first;
	const char * pEnd = pCur + UUID_DOCID_LENGTH;
	for ( int iGroupLength : UUID_DOCID_GROUP_LENGTHS )
	{
		const char * pGroupEnd = pCur + iGroupLength;
		while ( pCur<pGroupEnd )
			if ( !IsUuidHex ( *pCur++ ) )
				return false;

		if ( pCur<pEnd && *pCur++!='-' )
			return false;
	}

	assert ( pCur==pEnd );
	return IsUuidVersion ( tUuid.first[UUID_DOCID_VERSION_POS] ) && IsUuidVariant ( tUuid.first[UUID_DOCID_VARIANT_POS] );
}


bool sphPrepareUuidDocid ( const char * szUuid, CSphString & sNormalizedUuid, CSphString & sError )
{
	if ( !szUuid || !*szUuid )
	{
		sError = "uuid id must be a non-empty string";
		return false;
	}

	if ( !IsUuidDocid ( { szUuid, (int)strlen(szUuid) } ) )
	{
		sError.SetSprintf ( "invalid uuid id '%s'", szUuid );
		return false;
	}

	CSphString sNormalized = szUuid;
	sNormalized.ToLower();
	sNormalizedUuid.Swap ( sNormalized );
	return true;
}


bool sphIsNormalizedUuidDocid ( Str_t tUuid )
{
	if ( !IsUuidDocid ( tUuid ) )
		return false;

	for ( int i=0; i<tUuid.second; ++i )
		if ( tUuid.first[i]>='A' && tUuid.first[i]<='F' )
			return false;

	return true;
}


CSphString FormatPath ( const CSphString & sFile, const FilenameBuilder_i * pFilenameBuilder )
{
	if ( !pFilenameBuilder || sFile.IsEmpty() || IsPathAbsolute ( sFile ) )
		return sFile;

	return pFilenameBuilder->GetFullPath(sFile);
}

//////////////////////////////////////////////////////////////////////////

ESphWordpart CSphSourceSettings::GetWordpart ( const char * sField, bool bWordDict )
{
	if ( bWordDict )
		return SPH_WORDPART_WHOLE;

	bool bPrefix = ( m_iMinPrefixLen>0 ) && ( m_dPrefixFields.IsEmpty () || m_dPrefixFields.Contains ( sField ) );
	bool bInfix = ( m_iMinInfixLen>0 ) && ( m_dInfixFields.IsEmpty() || m_dInfixFields.Contains ( sField ) );

	assert ( !( bPrefix && bInfix ) ); // no field must be marked both prefix and infix
	if ( bPrefix )
		return SPH_WORDPART_PREFIX;
	if ( bInfix )
		return SPH_WORDPART_INFIX;
	return SPH_WORDPART_WHOLE;
}

int CSphSourceSettings::GetMinPrefixLen ( bool bWordDict ) const
{
	if ( !bWordDict )
		return m_iMinPrefixLen;

	if ( m_iMinPrefixLen )
		return m_iMinPrefixLen;

	if ( m_iMinInfixLen )
		return 1;

	return 0;
}

void CSphSourceSettings::SetMinPrefixLen ( int iMinPrefixLen )
{
	m_iMinPrefixLen = iMinPrefixLen;
}

int CSphSourceSettings::RawMinPrefixLen () const
{
	return m_iMinPrefixLen;
}

//////////////////////////////////////////////////////////////////////////

void DocstoreSettings_t::Format ( SettingsFormatter_c & tOut, FilenameBuilder_i * pFilenameBuilder ) const
{
	DocstoreSettings_t tDefault;

	tOut.Add ( "docstore_compression",			CompressionToStr(m_eCompression), m_eCompression!=tDefault.m_eCompression );
	tOut.Add ( "docstore_compression_level",	m_iCompressionLevel,	m_iCompressionLevel!=tDefault.m_iCompressionLevel );
	tOut.Add ( "docstore_block_size",			m_uBlockSize,			m_uBlockSize!=tDefault.m_uBlockSize );
}

//////////////////////////////////////////////////////////////////////////

void CSphTokenizerSettings::Setup ( const CSphConfigSection & hIndex, CSphString & sWarning )
{
	m_iNgramLen = Max ( hIndex.GetInt ( "ngram_len" ), 0 );

	if ( hIndex ( "ngram_chars" ) )
	{
		if ( m_iNgramLen )
			m_iType = TOKENIZER_NGRAM;
		else
			sWarning = "ngram_chars specified, but ngram_len=0; IGNORED";
	}

	m_sCaseFolding = hIndex.GetStr ( "charset_table", "non_cont" );
	m_iMinWordLen = Max ( hIndex.GetInt ( "min_word_len", 1 ), 1 );
	m_sNgramChars = hIndex.GetStr ( "ngram_chars" );
	m_sSynonymsFile = hIndex.GetStr ( "exceptions" ); // new option name
	m_sIgnoreChars = hIndex.GetStr ( "ignore_chars" );
	m_sBlendChars = hIndex.GetStr ( "blend_chars" );
	m_sBlendMode = hIndex.GetStr ( "blend_mode" );

	// phrase boundaries
	int iBoundaryStep = Max ( hIndex.GetInt ( "phrase_boundary_step" ), -1 );
	if ( iBoundaryStep!=0 )
		m_sBoundary = hIndex.GetStr ( "phrase_boundary" );
}


bool CSphTokenizerSettings::Load ( const FilenameBuilder_i * pFilenameBuilder, CSphReader & tReader, CSphEmbeddedFiles & tEmbeddedFiles, CSphString & sWarning )
{
	m_iType = tReader.GetByte ();
	if ( m_iType!=TOKENIZER_UTF8 && m_iType!=TOKENIZER_NGRAM )
	{
		sWarning = "can't load an old table with SBCS tokenizer";
		return false;
	}

	m_sCaseFolding = tReader.GetString ();
	m_iMinWordLen = tReader.GetDword ();
	tEmbeddedFiles.m_bEmbeddedSynonyms = false;
	tEmbeddedFiles.m_bEmbeddedSynonyms = !!tReader.GetByte();
	if ( tEmbeddedFiles.m_bEmbeddedSynonyms )
	{
		int nSynonyms = (int)tReader.GetDword();
		tEmbeddedFiles.m_dSynonyms.Resize ( nSynonyms );
		ARRAY_FOREACH ( i, tEmbeddedFiles.m_dSynonyms )
			tEmbeddedFiles.m_dSynonyms[i] = tReader.GetString();
	}

	m_sSynonymsFile = tReader.GetString ();
	CSphString sFilePath = FormatPath ( m_sSynonymsFile, pFilenameBuilder );
	tEmbeddedFiles.m_tSynonymFile.Read ( tReader, sFilePath.cstr(), false, tEmbeddedFiles.m_bEmbeddedSynonyms ? NULL : &sWarning );
	m_sBoundary = tReader.GetString ();
	m_sIgnoreChars = tReader.GetString ();
	m_iNgramLen = tReader.GetDword ();
	m_sNgramChars = tReader.GetString ();
	m_sBlendChars = tReader.GetString ();
	m_sBlendMode = tReader.GetString();

	return true;
}

bool CSphTokenizerSettings::Load ( const FilenameBuilder_i* pFilenameBuilder, const bson::Bson_c& tNode, CSphEmbeddedFiles& tEmbeddedFiles, CSphString& sWarning )
{
	using namespace bson;
	m_iType = (int)Int ( tNode.ChildByName ( "type" ) );
	if ( m_iType != TOKENIZER_UTF8 && m_iType != TOKENIZER_NGRAM )
	{
		sWarning = "can't load an old table with SBCS tokenizer";
		return false;
	}

	m_sCaseFolding = String ( tNode.ChildByName ( "case_folding" ) );
	m_iMinWordLen = (int)Int ( tNode.ChildByName ( "min_word_len" ), 1 );

	auto tSynonymsNode = tNode.ChildByName ( "synonyms" );
	tEmbeddedFiles.m_bEmbeddedSynonyms = !IsNullNode ( tSynonymsNode );
	if ( tEmbeddedFiles.m_bEmbeddedSynonyms )
	{
		Bson_c ( tSynonymsNode ).ForEach ( [&tEmbeddedFiles] ( const NodeHandle_t& tNode ) {
			tEmbeddedFiles.m_dSynonyms.Add ( String (tNode));
		} );
	}

	m_sSynonymsFile = String ( tNode.ChildByName ( "synonyms_file" ) );
	if ( !m_sSynonymsFile.IsEmpty() )
	{
		CSphString sFilePath = FormatPath ( m_sSynonymsFile, pFilenameBuilder );
		tEmbeddedFiles.m_tSynonymFile.Read ( tNode.ChildByName ( "syn_file_info" ), sFilePath.cstr(), false, tEmbeddedFiles.m_bEmbeddedSynonyms ? nullptr : &sWarning );
	}

	m_sBoundary = String ( tNode.ChildByName ( "boundary" ) );
	m_sIgnoreChars = String ( tNode.ChildByName ( "ignore_chars" ) );
	m_iNgramLen = (int)Int ( tNode.ChildByName ( "ngram_len" ) );
	m_sNgramChars = String ( tNode.ChildByName ( "ngram_chars" ) );
	m_sBlendChars = String ( tNode.ChildByName ( "blend_chars" ) );
	m_sBlendMode = String ( tNode.ChildByName ( "blend_mode" ) );

	return true;
}

static void FormatFileContent ( const CSphString & sFile, FilenameBuilder_i * pFilenameBuilder, bool bSplitLine, StringBuilder_c & sRes );
static void FormatFileContent ( const VecTraits_T<CSphString> & dFiles, FilenameBuilder_i * pFilenameBuilder, bool bSplitLine, StringBuilder_c & sRes );

void CSphTokenizerSettings::Format ( SettingsFormatter_c & tOut, FilenameBuilder_i * pFilenameBuilder ) const
{
	bool bKnownTokenizer = ( m_iType==TOKENIZER_UTF8 || m_iType==TOKENIZER_NGRAM );
	tOut.Add ( "charset_type",		bKnownTokenizer ? "utf-8" : "unknown tokenizer (deprecated sbcs?)", !bKnownTokenizer );

	// fixme! need unified default charset handling
	tOut.Add ( "charset_table",		m_sCaseFolding,	!m_sCaseFolding.IsEmpty() && m_sCaseFolding!="non_cont" );
	tOut.Add ( "min_word_len",		m_iMinWordLen,	m_iMinWordLen>1 );
	tOut.Add ( "ngram_len",			m_iNgramLen,	m_iNgramLen && !m_sNgramChars.IsEmpty() );
	tOut.Add ( "ngram_chars",		m_sNgramChars,	m_iNgramLen && !m_sNgramChars.IsEmpty() );
	tOut.Add ( "phrase_boundary",	m_sBoundary,	!m_sBoundary.IsEmpty() );
	tOut.Add ( "ignore_chars",		m_sIgnoreChars,	!m_sIgnoreChars.IsEmpty() );
	tOut.Add ( "blend_chars",		m_sBlendChars,	!m_sBlendChars.IsEmpty() );
	tOut.Add ( "blend_mode",		m_sBlendMode,	!m_sBlendMode.IsEmpty() );

	if ( tOut.m_eExt==ExtFilesFormat_e::FILE )
	{
		CSphString sSynonymsFile = FormatPath ( m_sSynonymsFile, pFilenameBuilder );
		tOut.Add ( "exceptions",		sSynonymsFile,	!sSynonymsFile.IsEmpty() );
	} else
	{
		StringBuilder_c sSynonymsContent ( "; " );
		FormatFileContent ( m_sSynonymsFile, pFilenameBuilder, false, sSynonymsContent );
		tOut.Add ( "exceptions_list", sSynonymsContent.cstr(), !sSynonymsContent.IsEmpty() );
	}
}


void CSphTokenizerSettings::DumpReadable ( SettingsFormatterState_t & tState, const CSphEmbeddedFiles & tEmbeddedFiles, FilenameBuilder_i * pFilenameBuilder ) const
{
	SettingsFormatter_c tFormatter ( tState, "tokenizer-", ": ", "", "\n", true );
	Format ( tFormatter, pFilenameBuilder );

	tFormatter.AddEmbedded ( "embedded_exception", tEmbeddedFiles.m_dSynonyms, tEmbeddedFiles.m_bEmbeddedSynonyms );
}


//////////////////////////////////////////////////////////////////////////

void CSphDictSettings::Setup ( const CSphConfigSection & hIndex, FilenameBuilder_i * pFilenameBuilder, CSphString & sWarning )
{
	m_sMorphology = hIndex.GetStr ( "morphology" );
	m_sMorphFields = hIndex.GetStr ( "morphology_skip_fields" );
	m_sStopwords = hIndex.GetStr ( "stopwords" );
	m_iMinStemmingLen = hIndex.GetInt ( "min_stemming_len", 1 );
	m_bStopwordsUnstemmed = hIndex.GetInt ( "stopwords_unstemmed" )!=0;

	for ( CSphVariant * pWordforms = hIndex("wordforms"); pWordforms; pWordforms = pWordforms->m_pNext )
	{
		if ( !pWordforms->cstr() || !*pWordforms->cstr() )
			continue;

		CSphString sWordformFile = FormatPath ( pWordforms->cstr(), pFilenameBuilder );
		StrVec_t dFilesFound = FindFiles ( sWordformFile.cstr() );

		for ( auto & i : dFilesFound )
		{
			if ( pFilenameBuilder )
				StripPath(i);

			m_dWordforms.Add(i);
		}
	}

	if ( hIndex("dict") )
	{
		DictFormat_e eFormat = DictFormat_e::KEYWORDS;
		CSphString sDict = hIndex["dict"].strval();
		if ( ParseDictFormat ( sDict, eFormat ) )
			SetDictFormat ( eFormat );
		else
		{
			SetDictFormat ( DictFormat_e::KEYWORDS );
			sWarning.SetSprintf ( "WARNING: unknown dict=%s, defaulting to keywords\n", hIndex["dict"].cstr() );
		}
	}
}


void CSphDictSettings::Load ( CSphReader & tReader, CSphEmbeddedFiles & tEmbeddedFiles, FilenameBuilder_i * pFilenameBuilder, CSphString & sWarning )
{
	m_sMorphology = tReader.GetString();
	m_sMorphFields = tReader.GetString();

	tEmbeddedFiles.m_bEmbeddedStopwords = false;
	tEmbeddedFiles.m_bEmbeddedStopwords = !!tReader.GetByte();
	if ( tEmbeddedFiles.m_bEmbeddedStopwords )
	{
		int nStopwords = (int)tReader.GetDword();
		tEmbeddedFiles.m_dStopwords.Resize ( nStopwords );
		ARRAY_FOREACH ( i, tEmbeddedFiles.m_dStopwords )
			tEmbeddedFiles.m_dStopwords[i] = (SphWordID_t)tReader.UnzipOffset();
	}

	m_sStopwords = tReader.GetString ();
	int nFiles = tReader.GetDword ();

	CSphString sFile;
	tEmbeddedFiles.m_dStopwordFiles.Resize ( nFiles );
	for ( int i = 0; i < nFiles; i++ )
	{
		sFile = FormatPath ( tReader.GetString (), pFilenameBuilder );
		tEmbeddedFiles.m_dStopwordFiles[i].Read ( tReader, sFile.cstr(), true, tEmbeddedFiles.m_bEmbeddedSynonyms ? NULL : &sWarning );
	}

	tEmbeddedFiles.m_bEmbeddedWordforms = false;
	tEmbeddedFiles.m_bEmbeddedWordforms = !!tReader.GetByte();
	if ( tEmbeddedFiles.m_bEmbeddedWordforms )
	{
		int nWordforms = (int)tReader.GetDword();
		tEmbeddedFiles.m_dWordforms.Resize ( nWordforms );
		ARRAY_FOREACH ( i, tEmbeddedFiles.m_dWordforms )
			tEmbeddedFiles.m_dWordforms[i] = tReader.GetString();
	}

	m_dWordforms.Resize ( tReader.GetDword() );

	tEmbeddedFiles.m_dWordformFiles.Resize ( m_dWordforms.GetLength() );
	ARRAY_FOREACH ( i, m_dWordforms )
	{
		m_dWordforms[i] = tReader.GetString();
		sFile = FormatPath ( m_dWordforms[i], pFilenameBuilder );
		tEmbeddedFiles.m_dWordformFiles[i].Read ( tReader, sFile.cstr(), false, tEmbeddedFiles.m_bEmbeddedWordforms ? NULL : &sWarning );
	}

	m_iMinStemmingLen = tReader.GetDword ();

	SetDictFormat ( tReader.GetByte()!=0 ? DictFormat_e::KEYWORDS : DictFormat_e::CRC );

	m_bStopwordsUnstemmed = ( tReader.GetByte()!=0 );
	m_sMorphFingerprint = tReader.GetString();
}


void CSphDictSettings::Load ( const bson::Bson_c& tNode, CSphEmbeddedFiles& tEmbeddedFiles, FilenameBuilder_i * pFilenameBuilder, CSphString& sWarning )
{
	CSphString sFile;
	using namespace bson;
	m_sMorphology = String ( tNode.ChildByName ( "morphology" ) );
	m_sMorphFields = String ( tNode.ChildByName ( "morph_fields" ) );
	m_sStopwords = String ( tNode.ChildByName ( "stopwords" ) );


	auto tStopwordsEmbedded = tNode.ChildByName ( "stopwords_list" );
	tEmbeddedFiles.m_bEmbeddedStopwords = !IsNullNode ( tStopwordsEmbedded );
	if ( tEmbeddedFiles.m_bEmbeddedStopwords )
		Bson_c ( tStopwordsEmbedded ).ForEach ( [&tEmbeddedFiles] ( const NodeHandle_t& tNode ) {
			tEmbeddedFiles.m_dStopwords.Add ( cast2wordid ( Int ( tNode ) ) );
		} );

	auto tWordformsEmbedded = tNode.ChildByName ( "word_forms" );
	tEmbeddedFiles.m_bEmbeddedWordforms = !IsNullNode ( tWordformsEmbedded ); // fixme!
	if ( tEmbeddedFiles.m_bEmbeddedWordforms )
		Bson_c ( tWordformsEmbedded ).ForEach ( [&tEmbeddedFiles] ( const NodeHandle_t& tNode ) {
			tEmbeddedFiles.m_dWordforms.Add ( String ( tNode ) );
		} );


	auto tStopwordsNode = tNode.ChildByName ( "stopwords_file_infos" );
	if ( !IsNullNode ( tStopwordsNode ) )
		Bson_c ( tStopwordsNode ).ForEach ( [ &tEmbeddedFiles, &sWarning, &sFile, &pFilenameBuilder ] ( const NodeHandle_t& tNode )
		{
			auto & tStopwordsFile = tEmbeddedFiles.m_dStopwordFiles.Add();
			sFile = FormatPath ( String ( Bson_c ( tNode ).ChildByName ( "name" ) ), pFilenameBuilder );
			tStopwordsFile.Read ( Bson_c ( tNode ).ChildByName ( "info" ), sFile.cstr(), true, tEmbeddedFiles.m_bEmbeddedStopwords ? nullptr : &sWarning );
		} );

	auto tWordformsFiles = tNode.ChildByName ( "wordforms_file_infos" );
	if ( !IsNullNode ( tWordformsFiles ) )
		Bson_c ( tWordformsFiles ).ForEach ( [ &tEmbeddedFiles, &sWarning, this, &sFile, &pFilenameBuilder ] ( const NodeHandle_t& tNode )
		{
			auto & sWordformsFileName = m_dWordforms.Add();
			auto & tWordformsFile = tEmbeddedFiles.m_dWordformFiles.Add();
			sWordformsFileName = String ( Bson_c ( tNode ).ChildByName ( "name" ) );
			sFile = FormatPath ( sWordformsFileName, pFilenameBuilder );
			tWordformsFile.Read ( Bson_c ( tNode ).ChildByName ( "info" ), sFile.cstr(), false, tEmbeddedFiles.m_bEmbeddedWordforms ? nullptr : &sWarning );
		} );

	m_iMinStemmingLen = (int)Int ( tNode.ChildByName ( "min_stemming_len" ), 1 );

	auto tDictFormat = tNode.ChildByName ( "dict_format" );
	if ( !IsNullNode ( tDictFormat ) )
	{
		DictFormat_e eFormat = DictFormat_e::KEYWORDS;
		CSphString sFormat = String ( tDictFormat );
		if ( ParseDictFormat ( sFormat, eFormat ) )
			SetDictFormat ( eFormat );
		else
		{
			SetDictFormat ( DictFormat_e::KEYWORDS );
			sWarning.SetSprintf ( "unknown dict_format=%s, defaulting to keywords", sFormat.cstr() );
		}
	} else
		SetDictFormat ( Bool ( tNode.ChildByName ( "word_dict" ), true ) ? DictFormat_e::KEYWORDS : DictFormat_e::CRC );

	m_bStopwordsUnstemmed = Bool ( tNode.ChildByName ( "stopwords_unstemmed" ), false );
	m_sMorphFingerprint = String ( tNode.ChildByName ( "morph_data_fingerprint" ) );
}


void CSphDictSettings::Format ( SettingsFormatter_c & tOut, FilenameBuilder_i * pFilenameBuilder ) const
{
	tOut.Add ( "dict",					GetDictFormatName(), GetDictFormat()!=DictFormat_e::KEYWORDS );
	tOut.Add ( "morphology",			m_sMorphology,		!m_sMorphology.IsEmpty() );
	tOut.Add ( "morphology_skip_fields",m_sMorphFields,		!m_sMorphFields.IsEmpty() );
	tOut.Add ( "min_stemming_len",		m_iMinStemmingLen,	m_iMinStemmingLen>1 );
	tOut.Add ( "stopwords_unstemmed",	1,					m_bStopwordsUnstemmed );

	if ( tOut.m_eExt==ExtFilesFormat_e::FILE )
	{
		CSphString sStopwordsFile = FormatPath ( m_sStopwords, pFilenameBuilder );
		tOut.Add ( "stopwords", sStopwordsFile, !sStopwordsFile.IsEmpty() );

		if ( tOut.m_bConfig )
		{
			for ( const auto & i : m_dWordforms )
				tOut.Add ( "wordforms", FormatPath ( i, pFilenameBuilder ), true );
		} else
		{
			StringBuilder_c sAllWordforms(" ");
			for ( const auto & i : m_dWordforms )
				sAllWordforms << FormatPath ( i, pFilenameBuilder );

			tOut.Add ( "wordforms",	sAllWordforms.cstr(), !sAllWordforms.IsEmpty() );
		}

	} else
	{
		StringBuilder_c sStopwordsContent ( "; " );
		FormatFileContent ( m_sStopwords, pFilenameBuilder, true, sStopwordsContent );
		tOut.Add ( "stopwords_list", sStopwordsContent.cstr(), !sStopwordsContent.IsEmpty() );

		StringBuilder_c sWordformContent ( "; " );
		FormatFileContent ( m_dWordforms, pFilenameBuilder, false, sWordformContent );
		tOut.Add ( "wordforms_list",	sWordformContent.cstr(), !sWordformContent.IsEmpty() );
	}
}


void CSphDictSettings::DumpReadable ( SettingsFormatterState_t & tState, const CSphEmbeddedFiles & tEmbeddedFiles, FilenameBuilder_i * pFilenameBuilder ) const
{
	SettingsFormatter_c tFormatter ( tState, "dictionary-", ": ", "", "\n", true );
	Format ( tFormatter, pFilenameBuilder );

	tFormatter.AddEmbedded ( "embedded_stopword", tEmbeddedFiles.m_dStopwords, tEmbeddedFiles.m_bEmbeddedStopwords );
	tFormatter.AddEmbedded ( "embedded_wordform", tEmbeddedFiles.m_dWordforms, tEmbeddedFiles.m_bEmbeddedWordforms );
}

//////////////////////////////////////////////////////////////////////////

bool CSphFieldFilterSettings::Setup ( const CSphConfigSection & hIndex, CSphString & sWarning )
{
#if WITH_RE2
	// regular expressions
	m_dRegexps.Resize ( 0 );
	for ( CSphVariant * pFilter = hIndex("regexp_filter"); pFilter; pFilter = pFilter->m_pNext )
		m_dRegexps.Add ( pFilter->cstr() );

	return m_dRegexps.GetLength() > 0;
#else
	if ( hIndex ( "regexp_filter" ) )
		sWarning.SetSprintf ( "regexp_filter specified but no regexp support compiled" );

	return false;
#endif
}


void CSphFieldFilterSettings::Load ( CSphReader & tReader )
{
	int nRegexps = tReader.GetDword();
	if ( !nRegexps )
		return;

	m_dRegexps.Resize ( nRegexps );
	for ( auto & i : m_dRegexps )
		i = tReader.GetString();
}


void CSphFieldFilterSettings::Save ( Writer_i & tWriter ) const
{
	tWriter.PutDword ( m_dRegexps.GetLength() );
	for ( const auto & i : m_dRegexps )
		tWriter.PutString(i);
}


void CSphFieldFilterSettings::Format ( SettingsFormatter_c & tOut, FilenameBuilder_i * /*pFilenameBuilder*/ ) const
{
	for ( const auto & i : m_dRegexps )
		tOut.Add ( "regexp_filter", i, !i.IsEmpty() );
}

//////////////////////////////////////////////////////////////////////////

CSphString KillListTarget_t::Format() const
{
	CSphString sTarget, sFlags;

	DWORD uMask = KillListTarget_t::USE_KLIST | KillListTarget_t::USE_DOCIDS;
	if ( (m_uFlags & uMask) != uMask )
	{
		if ( m_uFlags & KillListTarget_t::USE_KLIST )
			sFlags=":kl";

		if ( m_uFlags & KillListTarget_t::USE_DOCIDS )
			sFlags=":id";
	} else
		sFlags = "";

	sTarget.SetSprintf ( "%s%s", m_sIndex.cstr(), sFlags.cstr() );

	return sTarget;
}


bool KillListTargets_c::Parse ( const CSphString & sTargets, const char * szIndexName, CSphString & sError )
{
	StrVec_t dIndexes;
	sphSplit ( dIndexes, sTargets.cstr(), " \t," );

	m_dTargets.Resize(dIndexes.GetLength());
	ARRAY_FOREACH ( i, m_dTargets )
	{
		KillListTarget_t & tTarget = m_dTargets[i];
		const char * szTargetName = dIndexes[i].cstr();
		const char * sSplit = strstr ( szTargetName, ":" );
		if ( sSplit )
		{
			CSphString sOptions = sSplit+1;

			if ( sOptions=="kl" )
				tTarget.m_uFlags = KillListTarget_t::USE_KLIST;
			else if ( sOptions=="id" )
				tTarget.m_uFlags = KillListTarget_t::USE_DOCIDS;
			else
			{
				sError.SetSprintf ( "unknown kill list target option near '%s'\n", dIndexes[i].cstr() );
				return false;
			}

			tTarget.m_sIndex = dIndexes[i].SubString ( 0, sSplit-szTargetName );
		}
		else
			tTarget.m_sIndex = szTargetName;

		if ( tTarget.m_sIndex == szIndexName )
		{
			sError.SetSprintf ( "cannot apply kill list to myself: killlist_target=%s\n", sTargets.cstr() );
			return false;
		}
	}

	return true;
}


void KillListTargets_c::Format ( SettingsFormatter_c & tOut, FilenameBuilder_i * /*pFilenameBuilder*/ ) const
{
	StringBuilder_c sTargets;
	auto tComma = ScopedComma_c ( sTargets, "," );
	for ( const auto & i : m_dTargets )
		sTargets += i.Format().cstr();

	tOut.Add ( "killlist_target", sTargets.cstr(), !sTargets.IsEmpty() );
}

//////////////////////////////////////////////////////////////////////////

void CSphIndexSettings::ParseStoredFields ( const CSphConfigSection & hIndex )
{
	CSphString sFields = hIndex.GetStr ( "stored_fields", "*" );
	sFields.Trim();
	sFields.ToLower();
	if ( sFields=="*" )
		m_dStoredFields.Add("*");
	else
	{
		sphSplit ( m_dStoredFields, sFields.cstr(), ", " );
		m_dStoredFields.Uniq();
	}

	sFields = hIndex.GetStr ( "stored_only_fields" );
	sFields.ToLower();
	sphSplit ( m_dStoredOnlyFields, sFields.cstr(), ", " );
	m_dStoredOnlyFields.Uniq();
}


bool CSphIndexSettings::ParseColumnarSettings ( const CSphConfigSection & hIndex, CSphString & sError )
{
	if ( ( hIndex.Exists("columnar_attrs") || hIndex.Exists("columnar_no_fast_fetch") || ( hIndex.Exists("engine") && hIndex["engine"]=="columnar" ) ) && !IsColumnarLibLoaded() )
	{
		sError = "columnar library not loaded";
		return false;
	}

	{
		CSphString sEngine = hIndex.GetStr ( "engine" );
		sEngine.ToLower();
		if ( !StrToAttrEngine ( m_eEngine, AttrEngine_e::DEFAULT, sEngine, sError ) )
			return false;
	}

	{
		CSphString sEngine = hIndex.GetStr ( "engine_default" );
		sEngine.ToLower();
		if ( !StrToAttrEngine ( m_eDefaultEngine, AttrEngine_e::ROWWISE, sEngine, sError ) )
			return false;
	}

	{
		CSphString sAttrs = hIndex.GetStr ( "columnar_attrs" );
		sAttrs.Trim();
		sAttrs.ToLower();
		if ( sAttrs=="*" )
			m_dColumnarAttrs.Add("*");
		else
		{
			sphSplitNames ( m_dColumnarAttrs, sAttrs.cstr() );
			m_dColumnarAttrs.Uniq();
		}
	}

	{
		CSphString sAttrs = hIndex.GetStr ( "columnar_no_fast_fetch" );
		sAttrs.ToLower();
		sphSplitNames ( m_dColumnarNonStoredAttrs, sAttrs.cstr() );
		m_dColumnarNonStoredAttrs.Uniq();
	}

	{
		CSphString sAttrs = hIndex.GetStr ( "rowwise_attrs" );
		sAttrs.ToLower();
		sphSplitNames ( m_dRowwiseAttrs, sAttrs.cstr() );
		m_dRowwiseAttrs.Uniq();
	}

	{
		CSphString sAttrs = hIndex.GetStr ( "columnar_strings_no_hash" );
		sAttrs.ToLower();
		sphSplitNames ( m_dColumnarStringsNoHash, sAttrs.cstr() );
		m_dColumnarStringsNoHash.Uniq();
	}

	return true;
}


bool CSphIndexSettings::ParseKNNSettings ( const CSphConfigSection & hIndex, CSphString & sError )
{
	if ( !hIndex.Exists("knn") )
		return true;

	if ( !IsKNNLibLoaded() )
	{
		sError = "knn library not loaded";
		return false;
	}

	return ParseKNNConfigStr ( hIndex.GetStr("knn"), m_dKNN, sError );
}


bool CSphIndexSettings::ParseSISettings ( const CSphConfigSection & hIndex, CSphString & sError )
{
	if ( !hIndex.Exists("json_secondary_indexes") )
		return true;

	if ( !IsSecondaryLibLoaded() )
	{
		sError = "secondary index library not loaded";
		return false;
	}

	{
		CSphString sAttrs = hIndex.GetStr ( "json_secondary_indexes" );
		sAttrs.ToLower();
		sphSplitNames ( m_dJsonSIAttrs, sAttrs.cstr() );
		m_dJsonSIAttrs.Uniq();
	}

	return true;
}


bool CSphIndexSettings::ParseDocstoreSettings ( const CSphConfigSection & hIndex, CSphString & sWarning, CSphString & sError )
{
	m_uBlockSize = hIndex.GetSize ( "docstore_block_size", DEFAULT_DOCSTORE_BLOCK );
	m_iCompressionLevel = hIndex.GetInt ( "docstore_compression_level", DEFAULT_COMPRESSION_LEVEL );

	if ( !hIndex.Exists("docstore_compression") )
		return true;

	CSphString sCompression = hIndex["docstore_compression"].cstr();

	if ( sCompression=="none" )
		m_eCompression = Compression_e::NONE;
	else if ( sCompression=="lz4" )
		m_eCompression = Compression_e::LZ4;
	else if ( sCompression=="lz4hc" )
		m_eCompression = Compression_e::LZ4HC;
	else
	{
		sError.SetSprintf ( "unknown compression specified in 'docstore_compression': '%s'\n", sCompression.cstr() );
		return false;
	}

	if ( hIndex.Exists("docstore_compression_level") && m_eCompression!=Compression_e::LZ4HC )
		sWarning.SetSprintf ( "docstore_compression_level works only with LZ4HC compression" );

	return true;
}


bool CSphIndexSettings::ParseCJKSegmentation ( const CSphConfigSection & hIndex, const StrVec_t & dMorphs, CSphString & sWarning, CSphString & sError )
{
	bool bICU = dMorphs.Contains ( "icu_chinese" );
	bool bJieba = dMorphs.Contains ( "jieba_chinese" );

	if ( bICU && bJieba )
	{
		sError = "ICU and Jieba cannot both be enabled at the same time";
		return false;
	}
	else
		m_ePreprocessor = bICU ? Preprocessor_e::ICU : ( bJieba ? Preprocessor_e::JIEBA : Preprocessor_e::NONE );

	if ( !sphCheckConfigICU ( *this, sError ) )
		return false;

	if ( !CheckConfigJieba ( *this, sError ) )
		return false;

	if ( hIndex.Exists("jieba_hmm") && m_ePreprocessor!=Preprocessor_e::JIEBA )
	{
		sError = "jieba_hmm can't be used without Jieba morphology enabled";
		return false;
	}

	if ( hIndex.Exists("jieba_mode") && m_ePreprocessor!=Preprocessor_e::JIEBA )
	{
		sError = "jieba_mode can't be used without Jieba morphology enabled";
		return false;
	}

	if ( hIndex.Exists("jieba_user_dict_path") && m_ePreprocessor!=Preprocessor_e::JIEBA )
	{
		sError = "jieba_user_dict_path can't be used without Jieba morphology enabled";
		return false;
	}

	m_bJiebaHMM = hIndex.GetBool ( "jieba_hmm", true );
	CSphString sJiebaMode = hIndex.GetStr ( "jieba_mode", "accurate" );
	if ( !StrToJiebaMode ( m_eJiebaMode , sJiebaMode, sError ) )
		return false;

	if ( m_eJiebaMode==JiebaMode_e::FULL && hIndex.Exists("jieba_hmm")  )
		sWarning = "jieba_hmm has no effect when jieba_mode=full";

	m_sJiebaUserDictPath = hIndex.GetStr("jieba_user_dict_path");

	return true;
}

static const int64_t DEFAULT_ATTR_UPDATE_RESERVE = 131072;

bool CSphIndexSettings::Setup ( const CSphConfigSection & hIndex, const char * szIndexName, CSphString & sWarning, CSphString & sError )
{
	// misc settings
	SetMinPrefixLen ( Max ( hIndex.GetInt ( "min_prefix_len" ), 0 ) );
	m_iMinInfixLen = Max ( hIndex.GetInt ( "min_infix_len" ), 0 );
	m_iMaxSubstringLen = Max ( hIndex.GetInt ( "max_substring_len" ), 0 );
	m_iBoundaryStep = Max ( hIndex.GetInt ( "phrase_boundary_step" ), -1 );
	m_bIndexExactWords = hIndex.GetInt ( "index_exact_words" )!=0;
	m_iOvershortStep = Min ( Max ( hIndex.GetInt ( "overshort_step", 1 ), 0 ), 1 );
	m_iStopwordStep = Min ( Max ( hIndex.GetInt ( "stopword_step", 1 ), 0 ), 1 );
	m_iEmbeddedLimit = hIndex.GetSize ( "embedded_limit", 16384 );
	m_bIndexFieldLens = hIndex.GetInt ( "index_field_lengths" )!=0;
	m_sIndexTokenFilter = hIndex.GetStr ( "index_token_filter" );
	m_tBlobUpdateSpace = hIndex.GetSize64 ( "attr_update_reserve", DEFAULT_ATTR_UPDATE_RESERVE );
	m_bBinlog = hIndex.GetBool ( "binlog", true );

	if ( !m_tKlistTargets.Parse ( hIndex.GetStr ( "killlist_target" ), szIndexName, sError ) )
		return false;

	// prefix/infix fields
	CSphString sFields;

	sFields = hIndex.GetStr ( "prefix_fields" );
	sFields.ToLower();
	sphSplitNames ( m_dPrefixFields, sFields.cstr() );

	sFields = hIndex.GetStr ( "infix_fields" );
	sFields.ToLower();
	sphSplitNames ( m_dInfixFields, sFields.cstr() );

	ParseStoredFields(hIndex);

	if ( !ParseColumnarSettings ( hIndex, sError ) )
		return false;

	if ( !ParseKNNSettings ( hIndex, sError ) )
		return false;

	if ( !ParseSISettings ( hIndex, sError ) )
		return false;

	if ( RawMinPrefixLen()==0 && m_dPrefixFields.GetLength()!=0 )
	{
		sWarning = "min_prefix_len=0, prefix_fields ignored";
		m_dPrefixFields.Reset();
	}

	if ( m_iMinInfixLen==0 && m_dInfixFields.GetLength()!=0 )
	{
		sWarning = "min_infix_len=0, infix_fields ignored";
		m_dInfixFields.Reset();
	}

	m_dPrefixFields.Uniq();
	m_dInfixFields.Uniq();

	for ( const auto & sField : m_dPrefixFields )
		if ( m_dInfixFields.Contains(sField) )
		{
			sError.SetSprintf ( "field '%s' marked both as prefix and infix", sField.cstr() );
			return false;
		}

	if ( m_iMaxSubstringLen && m_iMaxSubstringLen<m_iMinInfixLen )
	{
		sError.SetSprintf ( "max_substring_len=%d is less than min_infix_len=%d", m_iMaxSubstringLen, m_iMinInfixLen );
		return false;
	}

	if ( m_iMaxSubstringLen && m_iMaxSubstringLen<RawMinPrefixLen() )
	{
		sError.SetSprintf ( "max_substring_len=%d is less than min_prefix_len=%d", m_iMaxSubstringLen, RawMinPrefixLen() );
		return false;
	}

	if ( !ParseDocstoreSettings ( hIndex, sWarning, sError ) )
		return false;

	CSphString sIndexType = hIndex.GetStr ( "dict", "keywords" );
	DictFormat_e eDictFormat = DictFormat_e::KEYWORDS;
	if ( !ParseDictFormat ( sIndexType, eDictFormat ) )
	{
		sError.SetSprintf ( "table '%s': unknown dict=%s; only 'keywords', 'keywords_32k' or 'crc' values allowed", szIndexName, sIndexType.cstr() );
		return false;
	}
	bool bWordDict = ( eDictFormat!=DictFormat_e::CRC );

	if ( hIndex("type") && hIndex["type"]=="rt" && ( m_iMinInfixLen>0 || RawMinPrefixLen()>0 ) && !bWordDict )
	{
		sError.SetSprintf ( "RT tables support prefixes and infixes with only dict=keywords" );
		return false;
	}

	if ( bWordDict && m_iMaxSubstringLen>0 )
	{
		sError.SetSprintf ( "max_substring_len can not be used with dict=keywords or dict=keywords_32k" );
		return false;
	}

	// the only way we could have both prefixes and infixes enabled is when specific field subsets are configured
	if ( !bWordDict && m_iMinInfixLen>0 && RawMinPrefixLen()>0
		&& ( !m_dPrefixFields.GetLength() || !m_dInfixFields.GetLength() ) )
	{
		sError.SetSprintf ( "prefixes and infixes can not both be enabled on all fields" );
		return false;
	}

	// html stripping
	if ( hIndex ( "html_strip" ) )
	{
		m_bHtmlStrip = hIndex.GetInt ( "html_strip" )!=0;
		m_sHtmlIndexAttrs = hIndex.GetStr ( "html_index_attrs" );
		m_sHtmlRemoveElements = hIndex.GetStr ( "html_remove_elements" );
	}

	// hit format
	// TODO! add the description into documentation.
	m_eHitFormat = SPH_HIT_FORMAT_INLINE;
	if ( hIndex("hit_format") )
	{
		if ( hIndex["hit_format"]=="plain" )		m_eHitFormat = SPH_HIT_FORMAT_PLAIN;
		else if ( hIndex["hit_format"]=="inline" )	m_eHitFormat = SPH_HIT_FORMAT_INLINE;
		else
			sWarning.SetSprintf ( "unknown hit_format=%s, defaulting to inline", hIndex["hit_format"].cstr() );
	}

	// hit-less indices
	if ( hIndex("hitless_words") )
	{
		const CSphString & sValue = hIndex["hitless_words"].strval();
		if ( sValue=="all" )
			m_eHitless = SPH_HITLESS_ALL;
		else
		{
			m_eHitless = SPH_HITLESS_SOME;
			m_sHitlessFiles = sValue;
		}
	}

	// sentence and paragraph indexing
	m_bIndexSP = ( hIndex.GetInt ( "index_sp" )!=0 );
	m_sZones = hIndex.GetStr ( "index_zones" );

	// bigrams
	m_eBigramIndex = SPH_BIGRAM_NONE;
	if ( hIndex("bigram_index") )
	{
		CSphString s = hIndex["bigram_index"].strval();
		s.ToLower();
		if ( s=="all" )
			m_eBigramIndex = SPH_BIGRAM_ALL;
		else if ( s=="first_freq" )
			m_eBigramIndex = SPH_BIGRAM_FIRSTFREQ;
		else if ( s=="both_freq" )
			m_eBigramIndex = SPH_BIGRAM_BOTHFREQ;
		else if ( s=="second_numeric" )
			m_eBigramIndex = SPH_BIGRAM_SECONDNUMERIC;
		else if ( s=="second_has_digit" )
			m_eBigramIndex = SPH_BIGRAM_SECONDHASDIGIT;
		else
		{
			sError.SetSprintf ( "unknown bigram_index=%s (must be all, first_freq, both_freq, second_numeric, or second_has_digit)", s.cstr() );
			return false;
		}
	}

	m_eBigramDelimiter = BigramDelimiter_e::DEFAULT;
	if ( hIndex("bigram_delimiter") )
	{
		CSphString s = hIndex["bigram_delimiter"].strval();
		s.ToLower();
		if ( s=="true" )
			m_eBigramDelimiter = BigramDelimiter_e::DELIMITED;
		else if ( s=="none" )
			m_eBigramDelimiter = BigramDelimiter_e::NONE;
		else if ( s=="both" )
			m_eBigramDelimiter = BigramDelimiter_e::BOTH;
		else
		{
			sError.SetSprintf ( "unknown bigram_delimiter=%s (must be true, none, or both)", s.cstr() );
			return false;
		}
	}

	m_sBigramWords = hIndex.GetStr ( "bigram_freq_words" );
	m_sBigramWords.Trim();

	bool bEmptyOk = !BigramNeedsFreq ( m_eBigramIndex );
	if ( bEmptyOk!=m_sBigramWords.IsEmpty() )
	{
		sError.SetSprintf ( "bigram_index=%s, bigram_freq_words must%s be empty", hIndex["bigram_index"].cstr(),
			bEmptyOk ? "" : " not" );
		return false;
	}

	// aot
	CSphString sMorphology = hIndex.GetStr ( "morphology" );
	m_uAotFilterMask = sphParseMorphAot ( sMorphology.cstr() );

	StrVec_t dMorphs;
	sphSplit ( dMorphs, sMorphology.cstr() );

	if ( !ParseCJKSegmentation ( hIndex, dMorphs, sWarning, sError ) )
		return false;

	// all good
	return true;
}


static void AddEngineSettings ( AttrEngine_e eEngine, SettingsFormatter_c & tOut )
{
	if ( eEngine==AttrEngine_e::COLUMNAR )
		tOut.Add ( "engine", "columnar", true );
	else if ( eEngine==AttrEngine_e::ROWWISE )
		tOut.Add ( "engine", "rowwise", true );
}


void CSphIndexSettings::Format ( SettingsFormatter_c & tOut, FilenameBuilder_i * pFilenameBuilder ) const
{
	tOut.Add ( "min_prefix_len",		RawMinPrefixLen(),		RawMinPrefixLen()!=0 );
	tOut.Add ( "min_infix_len",			m_iMinInfixLen,			m_iMinInfixLen!=0 );
	tOut.Add ( "max_substring_len",		m_iMaxSubstringLen,		m_iMaxSubstringLen!=0 );
	tOut.Add ( "index_exact_words",		1,						m_bIndexExactWords );
	tOut.Add ( "html_strip",			1,						m_bHtmlStrip );
	tOut.Add ( "html_index_attrs",		m_sHtmlIndexAttrs,		!m_sHtmlIndexAttrs.IsEmpty() );
	tOut.Add ( "html_remove_elements",	m_sHtmlRemoveElements,	!m_sHtmlRemoveElements.IsEmpty() );
	tOut.Add ( "index_zones",			m_sZones,				!m_sZones.IsEmpty() );
	tOut.Add ( "index_field_lengths",	1,						m_bIndexFieldLens );
	tOut.Add ( "index_sp",				1,						m_bIndexSP );
	tOut.Add ( "phrase_boundary_step",	m_iBoundaryStep,		m_iBoundaryStep!=0 );
	tOut.Add ( "stopword_step",			m_iStopwordStep,		m_iStopwordStep!=1 );
	tOut.Add ( "overshort_step",		m_iOvershortStep,		m_iOvershortStep!=1 );
	tOut.Add ( "bigram_index",			BigramName(m_eBigramIndex), m_eBigramIndex!=SPH_BIGRAM_NONE );
	tOut.Add ( "bigram_delimiter",		BigramDelimiterName(m_eBigramDelimiter), m_eBigramDelimiter!=BigramDelimiter_e::DEFAULT );
	tOut.Add ( "bigram_freq_words",		m_sBigramWords,			!m_sBigramWords.IsEmpty() );
	tOut.Add ( "index_token_filter",	m_sIndexTokenFilter,	!m_sIndexTokenFilter.IsEmpty() );
	tOut.Add ( "attr_update_reserve",	m_tBlobUpdateSpace,		m_tBlobUpdateSpace!=DEFAULT_ATTR_UPDATE_RESERVE );
	tOut.Add ( "binlog",				0,						!m_bBinlog );

	if ( m_eHitless==SPH_HITLESS_ALL )
	{
		tOut.Add ( "hitless_words",		"all",					true );
	} else if ( m_eHitless==SPH_HITLESS_SOME )
	{
		if ( tOut.m_eExt==ExtFilesFormat_e::FILE )
		{
			CSphString sHitlessFiles = FormatPath ( m_sHitlessFiles, pFilenameBuilder );
			tOut.Add ( "hitless_words", sHitlessFiles, true );

		} else
		{
			StringBuilder_c sHitlessContent ( "; " );
			FormatFileContent ( m_sHitlessFiles, pFilenameBuilder, true, sHitlessContent );
			tOut.Add ( "hitless_words_list", sHitlessContent.cstr(), true );
		}
	}

	AddEngineSettings ( m_eEngine, tOut );
	if ( m_eEngine==AttrEngine_e::DEFAULT && m_eDefaultEngine!=GetDefaultAttrEngine() )
		AddEngineSettings ( m_eDefaultEngine, tOut );

	if ( m_eJiebaMode==JiebaMode_e::FULL )
		tOut.Add ( "jieba_mode",		"full",					true );
	else if ( m_eJiebaMode==JiebaMode_e::SEARCH )
		tOut.Add ( "jieba_mode",		"search",				true );

	tOut.Add ( "jieba_hmm",				0,						!m_bJiebaHMM );

	CSphString sJiebaDict = FormatPath ( m_sJiebaUserDictPath, pFilenameBuilder );
	tOut.Add ( "jieba_user_dict_path",	sJiebaDict,				!sJiebaDict.IsEmpty() );

	DocstoreSettings_t::Format ( tOut, pFilenameBuilder );
}

//////////////////////////////////////////////////////////////////////////

void FileAccessSettings_t::Format ( SettingsFormatter_c & tOut, FilenameBuilder_i * pFilenameBuilder ) const
{
	FileAccessSettings_t tDefault;

	tOut.Add ( "read_buffer_docs",		m_iReadBufferDocList,		m_iReadBufferDocList!=tDefault.m_iReadBufferDocList );
	tOut.Add ( "read_buffer_hits",		m_iReadBufferHitList,		m_iReadBufferHitList!=tDefault.m_iReadBufferHitList );

	tOut.Add ( "access_doclists",		FileAccessName(m_eDoclist),		m_eDoclist!=tDefault.m_eDoclist );
	tOut.Add ( "access_hitlists",		FileAccessName(m_eHitlist),		m_eHitlist!=tDefault.m_eHitlist );
	tOut.Add ( "access_plain_attrs",	FileAccessName(m_eAttr) ,		m_eAttr!=tDefault.m_eAttr );
	tOut.Add ( "access_blob_attrs",		FileAccessName(m_eBlob) ,		m_eBlob!=tDefault.m_eBlob );
	tOut.Add ( "access_dict",			FileAccessName(m_eDict) ,		m_eDict!=tDefault.m_eDict );
	tOut.Add ( "access_columnar_attrs",	FileAccessName(m_eColumnar),	m_eColumnar!=tDefault.m_eColumnar );
	tOut.Add ( "access_secondary",		FileAccessName(m_eSecondary),	m_eSecondary!=tDefault.m_eSecondary );
}

//////////////////////////////////////////////////////////////////////////

static void SplitArg ( const CSphString & sValue, StrVec_t & dFiles )
{
	dFiles = sphSplit ( sValue.cstr(), sValue.Length(), " \t," );
	for ( auto & sFile : dFiles )
		sFile.Trim();
}

bool StrToAttrEngine ( AttrEngine_e & eEngine, AttrEngine_e eDefault, const CSphString & sValue, CSphString & sError )
{
	if ( sValue.IsEmpty() )
	{
		eEngine = eDefault;
		return true;
	}

	if ( sValue!="columnar" && sValue!="rowwise" )
	{
		sError.SetSprintf ( "unknown engine: %s", sValue.cstr() );
		return false;
	}

	if ( sValue=="columnar" )
		eEngine = AttrEngine_e::COLUMNAR;
	else if ( sValue=="rowwise" )
		eEngine = AttrEngine_e::ROWWISE;

	return true;
}

struct ExtFiles_t
{
	StrVec_t	m_dFiles;
	bool		m_bFilesSet = false;	// was this option set?
	bool		m_bExtCopy = false;		// copy external files to table's folder?
	CSphString	m_sListVals;			// values set from _list option
};

CSphString GetExternalName ( const CSphString & sDestPath, const char * sKeyName, int iSuffix, int & iFile )
{
	CSphString sDstFile;
	do
	{
		sDstFile.SetSprintf ( "%s/%s_chunk%d_%d.txt", sDestPath.cstr(), sKeyName, iSuffix, iFile );
		iFile++;

	} while ( sphIsReadable ( sDstFile.cstr() ) );

	return sDstFile;
}

class IndexSettingsContainer_c : public IndexSettingsContainer_i
{
public:
					IndexSettingsContainer_c() = default;
					~IndexSettingsContainer_c() override;

	bool			Populate ( const CreateTableSettings_t & tCreateTable, bool bExtCopy ) override;
	bool			Add ( const char * szName, const CSphString & sValue ) override;
	bool			Add ( const CSphString & sName, const CSphString & sValue ) override;
	CSphString		Get ( const CSphString & sName ) const override;
	CSphString		GetList ( const CSphString & sName ) const override;
	bool			Contains ( const char * szName ) const override;
	void			RemoveKeys ( const CSphString & sName ) override;
	bool			AddOption ( const CSphString & sName, const CSphString & sValue, bool bExtCopy ) override;
	bool			CheckPaths() override;
	bool			CopyExternalFiles ( const CSphString & sIndexPath, int iSuffix ) override;
	void			ResetCleanup() override;
	void			Save ( MemoryWriter_c & tOut ) const override;
	void			Load ( MemoryReader_c & tIn ) override;

	const CSphConfigSection &	AsCfg() const override;
	const CSphString &			GetError() const override { return m_sError; }

private:
	CSphConfigSection m_hCfg;

	ExtFiles_t		m_tStopword;
	ExtFiles_t		m_tException;
	ExtFiles_t		m_tWordform;
	ExtFiles_t		m_tHitless;
	ExtFiles_t		m_tJiebaDict;
	StrVec_t		m_dCleanupFiles;

	// in the order in which they are saved
	static constexpr ExtFiles_t IndexSettingsContainer_c::* SAVED_EXT_FILES[EXT_FILE_SETS] = { &IndexSettingsContainer_c::m_tStopword,
		&IndexSettingsContainer_c::m_tException, &IndexSettingsContainer_c::m_tWordform, &IndexSettingsContainer_c::m_tHitless, &IndexSettingsContainer_c::m_tJiebaDict };

	CSphString		m_sError;
	AttrEngine_e	m_eEngine = AttrEngine_e::DEFAULT;

	void			SetupColumnarAttrs ( const CreateTableSettings_t & tCreateTable );
	bool			SetupKNNAttrs ( const CreateTableSettings_t & tCreateTable );
	void			SetupSIAttrs ( const CreateTableSettings_t & tCreateTable );

	void			SetDefaults();

	StrVec_t 		GetFiles();
	bool			CopyExternalFiles ( const ExtFiles_t & tExt, const CSphString & sDestPath, const char * sKeyName, int iSuffix, int & iFile );
	bool			CopyExternalFile ( const CSphString & sSrcFile, const CSphString & sDestPath, const char * sKeyName, int iSuffix, StringBuilder_c & sFilesOpt, int & iFile );
	bool			CopyListFiles ( const ExtFiles_t & tExt, const CSphString & sDestPath, const char * sKeyName, int iSuffix, int & iFile, StringBuilder_c & sFilesOpt );
};

IndexSettingsContainer_i * CreateIndexSettingsContainer ()
{
	return new IndexSettingsContainer_c();
}

IndexSettingsContainer_c::~IndexSettingsContainer_c()
{
	for ( const auto & sFile : m_dCleanupFiles )
		unlink ( sFile.cstr() );
}

void IndexSettingsContainer_c::ResetCleanup()
{
	m_dCleanupFiles.Reset();
}

static bool ParseStoredBooleanMode ( const CSphString & sValue, bool & bDefaultBoolOr, CSphString & sError )
{
	if ( sValue=="or" )
	{
		bDefaultBoolOr = true;
		return true;
	}

	if ( sValue=="and" )
	{
		bDefaultBoolOr = false;
		return true;
	}

	sError.SetSprintf ( "unknown boolean_mode='%s' (must be and or or)", sValue.cstr() );
	return false;
}

static bool ValidateStoredRanker ( const CSphString & sValue, CSphString & sError )
{
	QueryExecutionSettings_t tSettings;
	return ParseStoredRanker ( sValue, tSettings, sError );
}

bool MutableIndexSettings_c::SetStoredRanker ( const CSphString & sRanker, CSphString & sError )
{
	QueryExecutionSettings_t tRankerSettings;
	if ( !ParseStoredRanker ( sRanker, tRankerSettings, sError ) )
		return false;

	m_sRanker = sRanker;
	m_tQueryExecutionSettings.m_eRanker = tRankerSettings.m_eRanker;
	m_tQueryExecutionSettings.m_sRankerExpr = tRankerSettings.m_sRankerExpr;
	m_tQueryExecutionSettings.m_sUDRanker = tRankerSettings.m_sUDRanker;
	m_tQueryExecutionSettings.m_sUDRankerOpts = tRankerSettings.m_sUDRankerOpts;
	return true;
}

bool MutableIndexSettings_c::SetStoredBooleanMode ( const CSphString & sValue, CSphString & sError )
{
	bool bDefaultBoolOr = false;
	if ( !ParseStoredBooleanMode ( sValue, bDefaultBoolOr, sError ) )
		return false;

	m_tQueryExecutionSettings.m_bDefaultBoolOr = bDefaultBoolOr;
	return true;
}

bool IndexSettingsContainer_c::AddOption ( const CSphString & sName, const CSphString & sValue, bool bExtCopy )
{
	if ( sName=="type" && sValue=="pq" )
	{
		CSphString sNewValue = "percolate";
		return Add ( sName, sNewValue );
	}

	if ( sName=="stopwords" )
	{
		// new value replaces previous
		m_tStopword.m_dFiles.Reset();
		m_tStopword.m_bExtCopy = bExtCopy;
		m_tStopword.m_bFilesSet = true;

		SplitArg ( sValue, m_tStopword.m_dFiles );

		// m_dStopwordFiles now holds the files with olds paths
		// there's a hack in stopword loading code that modifies the folder to pre-installed
		// let's use this hack here and copy that file too so that we're fully standalone
		for ( auto & sFile : m_tStopword.m_dFiles )
		{
			if ( !sphIsReadable ( sFile ) )
			{
				CSphString sFilename;
				sFilename.SetSprintf ( "%s/stopwords/%s", GET_FULL_SHARE_DIR (), StripPath ( sFile ).cstr() );
				if ( sphIsReadable ( sFilename.cstr() ) )
				{
					sFile = sFilename;
				} else
				{
					m_sError.SetSprintf ( "'stopwords' file missed %s", sFile.cstr() );
					return false;
				}
			}
		}

		// will add string option after copy
		return true;
	}

	if ( sName=="stopwords_list" )
	{
		m_tStopword.m_dFiles.Reset();
		m_tStopword.m_bExtCopy = bExtCopy;
		m_tStopword.m_bFilesSet = true;
		m_tStopword.m_sListVals = sValue;
		return true;
	}

	if ( sName=="exceptions" )
	{
		// new value replaces previous
		m_tException.m_dFiles.Reset();
		m_tException.m_bExtCopy = bExtCopy;
		m_tException.m_bFilesSet = true;

		SplitArg ( sValue, m_tException.m_dFiles );

		if ( m_tException.m_dFiles.GetLength()>1 )
		{
			m_sError = "'exceptions' options only supports a single file";
			return false;
		} else if ( m_tException.m_dFiles.IsEmpty() )
		{
			// needs an empty value
			m_tException.m_dFiles.Add();
		}

		// will add string option after copy
		return true;
	}

	if ( sName=="exceptions_list" )
	{
		m_tException.m_dFiles.Reset();
		m_tException.m_bExtCopy = bExtCopy;
		m_tException.m_bFilesSet = true;
		m_tException.m_sListVals = sValue;
		return true;
	}

	if ( sName=="wordforms" )
	{
		// multiple wordworms are ok - no need to reset
		m_tWordform.m_bExtCopy = bExtCopy;
		m_tWordform.m_bFilesSet = true;

		// will add string option after copy
		SplitArg ( sValue, m_tWordform.m_dFiles );

		return true;
	}

	if ( sName=="wordforms_list" )
	{
		m_tWordform.m_bExtCopy = bExtCopy;
		m_tWordform.m_bFilesSet = true;
		m_tWordform.m_sListVals = sValue;
		return true;
	}

	if ( sName=="hitless_words" && ( sValue!="none" && sValue!="all" ) )
	{
		// new value replaces previous
		m_tHitless.m_dFiles.Reset();
		m_tHitless.m_bExtCopy = bExtCopy;
		m_tHitless.m_bFilesSet = true;

		SplitArg ( sValue, m_tHitless.m_dFiles );

		// will add string option after copy
		return true;
	}

	if ( sName=="hitless_words_list" )
	{
		m_tHitless.m_dFiles.Reset();
		m_tHitless.m_bExtCopy = bExtCopy;
		m_tHitless.m_bFilesSet = true;
		m_tHitless.m_sListVals = sValue;
		return true;
	}

	if ( sName=="jieba_user_dict_path" )
	{
		// new value replaces previous
		m_tJiebaDict.m_dFiles.Reset();
		m_tJiebaDict.m_bExtCopy = bExtCopy;
		m_tJiebaDict.m_bFilesSet = true;

		SplitArg ( sValue, m_tJiebaDict.m_dFiles );

		if ( m_tJiebaDict.m_dFiles.GetLength()>1 )
		{
			m_sError = "'jieba_user_dict_path' options only supports a single file";
			return false;
		}
		else if ( m_tJiebaDict.m_dFiles.IsEmpty() )
		{
			// needs an empty value
			m_tJiebaDict.m_dFiles.Add();
		}

		// will add string option after copy
		return true;
	}

	if ( sName=="engine" )
	{
		if ( !StrToAttrEngine ( m_eEngine, AttrEngine_e::DEFAULT, sValue, m_sError ) )
			return false;

		return Add ( sName, sValue );
	}

	if ( sName=="ranker" )
	{
		if ( !ValidateStoredRanker ( sValue, m_sError ) )
			return false;

		return Add ( sName, sValue );
	}

	if ( sName=="boolean_mode" )
	{
		bool bDefaultBoolOr = false;
		if ( !ParseStoredBooleanMode ( sValue, bDefaultBoolOr, m_sError ) )
			return false;

		return Add ( sName, sValue );
	}

	return Add ( sName, sValue );
}


bool ExpandCreateTableProfiles ( CreateTableSettings_t & tCreateTable, CSphString & sError )
{
	if ( !tCreateTable.m_dOpts.GetLength() )
		return true;

	CSphVector<NameValueStr_t> dExpanded;
	dExpanded.Reserve ( tCreateTable.m_dOpts.GetLength() + 6 );

	for ( const auto & tOpt : tCreateTable.m_dOpts )
	{
		if ( tOpt.m_sName!="profile" )
		{
			dExpanded.Add ( tOpt );
			continue;
		}

		if ( tOpt.m_sValue=="relevance" )
		{
			NameValueStr_t & tMinInfix = dExpanded.Add();
			tMinInfix.m_sName = "min_infix_len";
			tMinInfix.m_sValue = "2";

			NameValueStr_t & tIndexFieldLengths = dExpanded.Add();
			tIndexFieldLengths.m_sName = "index_field_lengths";
			tIndexFieldLengths.m_sValue = "1";

			NameValueStr_t & tIndexExactWords = dExpanded.Add();
			tIndexExactWords.m_sName = "index_exact_words";
			tIndexExactWords.m_sValue = "1";

			NameValueStr_t & tRanker = dExpanded.Add();
			tRanker.m_sName = "ranker";
			tRanker.m_sValue = "expr('1000*bm25a(1.2,0.75,256)')";

			NameValueStr_t & tMorphology = dExpanded.Add();
			tMorphology.m_sName = "morphology";
			tMorphology.m_sValue = "stem_en";

			NameValueStr_t & tBooleanMode = dExpanded.Add();
			tBooleanMode.m_sName = "boolean_mode";
			tBooleanMode.m_sValue = "or";
			continue;
		}

		sError.SetSprintf ( "unknown profile='%s'", tOpt.m_sValue.cstr() );
		return false;
	}

	tCreateTable.m_dOpts.SwapData ( dExpanded );
	return true;
}


void IndexSettingsContainer_c::RemoveKeys ( const CSphString & sName )
{
	m_hCfg.Delete(sName);
}


void IndexSettingsContainer_c::SetupColumnarAttrs ( const CreateTableSettings_t & tCreateTable )
{
	StringBuilder_c sColumnarAttrs(",");
	StringBuilder_c sRowwiseAttrs(",");
	StringBuilder_c sColumnarNonStored(",");
	StringBuilder_c sColumnarStringsNoHash(",");

	for ( const auto & i : tCreateTable.m_dAttrs )
	{
		const CSphColumnInfo & tAttr = i.m_tAttr;

		if ( tAttr.m_eEngine==AttrEngine_e::COLUMNAR )
			sColumnarAttrs << tAttr.m_sName;
		else if ( tAttr.m_eEngine==AttrEngine_e::ROWWISE )
			sRowwiseAttrs << tAttr.m_sName;

		if ( CombineEngines ( m_eEngine, tAttr.m_eEngine )==AttrEngine_e::COLUMNAR )
		{
			if ( !i.m_bFastFetch )
				sColumnarNonStored << tAttr.m_sName;

			if ( !i.m_bStringHash )
				sColumnarStringsNoHash << tAttr.m_sName;
		}
	}

	if ( sColumnarAttrs.GetLength() )
		Add ( "columnar_attrs", sColumnarAttrs.cstr() );

	if ( sRowwiseAttrs.GetLength() )
		Add ( "rowwise_attrs", sRowwiseAttrs.cstr() );

	if ( sColumnarNonStored.GetLength() )
		Add ( "columnar_no_fast_fetch", sColumnarNonStored.cstr() );

	if ( sColumnarStringsNoHash.GetLength() )
		Add ( "columnar_strings_no_hash", sColumnarStringsNoHash.cstr() );
}


bool IndexSettingsContainer_c::SetupKNNAttrs ( const CreateTableSettings_t & tCreateTable )
{
	StringBuilder_c sColumnarAttrs(",");

	CSphVector<NamedKNNSettings_t> dKNNAttrs;
	for ( const auto & i : tCreateTable.m_dAttrs )
		if ( i.m_bKNN )
		{
			NamedKNNSettings_t & tNamedKNN = dKNNAttrs.Add();
			(knn::IndexSettings_t&)tNamedKNN = i.m_tKNN;
			(knn::ModelSettings_t&)tNamedKNN = i.m_tKNNModel;
			tNamedKNN.m_sName = i.m_tAttr.m_sName;
			tNamedKNN.m_sFrom = i.m_sKNNFrom;
			tNamedKNN.m_tChunk = i.m_tKNNChunk;

			if ( !ValidateSettingModel ( i, m_sError ) )
				return false;
		}

	if ( !dKNNAttrs.GetLength() )
		return true;

	Add ( "knn", FormatKNNConfigStr(dKNNAttrs).cstr() );
	return true;
}


void IndexSettingsContainer_c::SetupSIAttrs ( const CreateTableSettings_t & tCreateTable )
{
	StringBuilder_c sJsonSIAttrs(",");

	for ( const auto & i : tCreateTable.m_dAttrs )
		if ( i.m_bIndexed )
			sJsonSIAttrs << i.m_tAttr.m_sName;

	if ( sJsonSIAttrs.GetLength() )
		Add ( "json_secondary_indexes", sJsonSIAttrs.cstr() );
}


bool IndexSettingsContainer_c::Populate ( const CreateTableSettings_t & tCreateTable, bool bExtCopy )
{
	StringBuilder_c sStoredFields(",");
	StringBuilder_c sStoredOnlyFields(",");
	for ( const auto & i : tCreateTable.m_dFields )
	{
		Add ( "rt_field", i.m_sName );

		DWORD uFlags = i.m_uFieldFlags;
		if ( !uFlags )
			uFlags = CSphColumnInfo::FIELD_INDEXED | CSphColumnInfo::FIELD_STORED;

		if ( uFlags==CSphColumnInfo::FIELD_STORED )
			sStoredOnlyFields << i.m_sName;
		else if ( uFlags & CSphColumnInfo::FIELD_STORED )
			sStoredFields << i.m_sName;
	}

	Add ( "stored_fields", sStoredFields.cstr() );

	if ( sStoredOnlyFields.GetLength() )
		Add ( "stored_only_fields", sStoredOnlyFields.cstr() );

	for ( const auto & i : tCreateTable.m_dAttrs )
		for ( const auto & j : g_dRtTypedAttrs )
		{
			const CSphColumnInfo & tAttr = i.m_tAttr;

			if ( tAttr.m_eAttrType==j.m_eType )
			{
				CSphString sValue;
				if ( tAttr.m_eAttrType==SPH_ATTR_INTEGER && tAttr.m_tLocator.m_iBitCount!=-1 )
					sValue.SetSprintf ( "%s:%d", tAttr.m_sName.cstr(), tAttr.m_tLocator.m_iBitCount );
				else
					sValue = tAttr.m_sName;

				Add ( j.m_szName, sValue );
				break;
			}
		}

	for ( const auto & i : tCreateTable.m_dOpts )
		if ( !AddOption ( i.m_sName, i.m_sValue, bExtCopy ) )
			return false;

	SetupColumnarAttrs(tCreateTable);
	if ( !SetupKNNAttrs(tCreateTable) )
		return false;

	SetupSIAttrs(tCreateTable);

	if ( !Contains("type") )
		Add ( "type", "rt" );

	if ( !Contains("engine_default") && GetDefaultAttrEngine()==AttrEngine_e::COLUMNAR )
		Add ( "engine_default", "columnar" );

	bool bDistributed = Get("type")=="distributed";
	if ( !bDistributed )
		Add ( "embedded_limit", "0" );

	SetDefaults();

	return CheckPaths();
}


static void SaveExtFiles ( const ExtFiles_t & tFiles, MemoryWriter_c & tOut )
{
	SaveArray ( tFiles.m_dFiles, tOut );
	tOut.PutByte ( tFiles.m_bFilesSet );
	tOut.PutByte ( tFiles.m_bExtCopy );
	tOut.PutString ( tFiles.m_sListVals );
}

static void LoadExtFiles ( ExtFiles_t & tFiles, MemoryReader_c & tIn )
{
	GetArray ( tFiles.m_dFiles, tIn );
	tFiles.m_bFilesSet = !!tIn.GetVal<BYTE>();
	tFiles.m_bExtCopy = !!tIn.GetVal<BYTE>();
	tFiles.m_sListVals = tIn.GetString();
}

void IndexSettingsContainer_c::Save ( MemoryWriter_c & tOut ) const
{
	// the tags keep the order in which the values were added, which is the order of the columns
	CSphVector<std::pair<const CSphString *, const CSphVariant *>> dValues;
	for ( const auto & tIt : m_hCfg )
		for ( const CSphVariant * pValue = &tIt.second; pValue; pValue = pValue->m_pNext )
			dValues.Add ( { &tIt.first, pValue } );

	dValues.Sort ( Lesser ( [] ( const auto & a, const auto & b ) { return a.second->m_iTag<b.second->m_iTag; } ) );

	StrVec_t dEntries;
	for ( const auto & [pName, pValue] : dValues )
	{
		dEntries.Add ( *pName );
		dEntries.Add ( pValue->strval() );
	}

	SaveArray ( dEntries, tOut );
	for ( auto pFiles : SAVED_EXT_FILES )
		SaveExtFiles ( this->*pFiles, tOut );
}

void IndexSettingsContainer_c::Load ( MemoryReader_c & tIn )
{
	StrVec_t dEntries;
	GetArray ( dEntries, tIn );
	for ( int i=0; i+1<dEntries.GetLength(); i+=2 )
		Add ( dEntries[i], dEntries[i+1] );

	for ( auto pFiles : SAVED_EXT_FILES )
		LoadExtFiles ( this->*pFiles, tIn );
}

bool IndexSettingsContainer_c::Add ( const char * szName, const CSphString & sValue )
{
	// same behavior as an ordinary config parser
	m_hCfg.AddEntry ( szName, sValue.cstr() );
	return true;
}


bool IndexSettingsContainer_c::Add ( const CSphString & sName, const CSphString & sValue )
{
	return Add ( sName.cstr(), sValue );
}


CSphString IndexSettingsContainer_c::Get ( const CSphString & sName ) const
{
	if ( !Contains ( sName.cstr() ) )
		return "";

	return m_hCfg[sName].strval();
}

CSphString IndexSettingsContainer_c::GetList ( const CSphString & sName ) const
{
	if ( !Contains ( sName.cstr() ) )
		return "";

	CSphVariant * pVal = m_hCfg ( sName.cstr() );
	if ( !pVal || !pVal->m_pNext )
		return m_hCfg[sName].strval();

	StringBuilder_c sList ( " " );
	for ( ; pVal; pVal = pVal->m_pNext )
		sList << pVal->cstr();

	return (CSphString)sList;
}


bool IndexSettingsContainer_c::Contains ( const char * szName ) const
{
	return m_hCfg.Exists(szName);
}


StrVec_t IndexSettingsContainer_c::GetFiles()
{
	StrVec_t dFiles;
	for ( const auto & i : m_tStopword.m_dFiles )
		dFiles.Add ( i );

	for ( const auto & i : m_tException.m_dFiles )
		dFiles.Add ( i );

	for ( const auto & i : m_tWordform.m_dFiles )
	{
		StrVec_t dFilesFound = FindFiles ( i.cstr() );
		for ( const auto & j : dFilesFound )
			dFiles.Add(j);

		// missed wordforms for file without wildcard should fail create table
		if ( dFilesFound.IsEmpty() && !HasWildcards ( i.cstr() ) )
		{
			m_sError.SetSprintf ( "file not found: '%s'", i.cstr() );
			return StrVec_t();
		}
	}

	for ( const auto & i : m_tHitless.m_dFiles )
		dFiles.Add(i);

	for ( const auto & i : m_tJiebaDict.m_dFiles )
		dFiles.Add(i);

	return dFiles;
}


const CSphConfigSection & IndexSettingsContainer_c::AsCfg() const
{
	return m_hCfg;
}

// TODO: read defaults from file or predefined templates
static std::pair<const char* , const char *> g_dIndexSettingsDefaults[] =
{
	{ "charset_table", "non_cont" }
};

void IndexSettingsContainer_c::SetDefaults()
{
	for ( const auto & tItem : g_dIndexSettingsDefaults )
	{
		if ( !m_hCfg.Exists ( tItem.first ) )
			Add ( tItem.first, tItem.second );
	}
}


bool IndexSettingsContainer_c::CheckPaths()
{
	StrVec_t dFiles = GetFiles();
	if ( !m_sError.IsEmpty() )
		return false;

	for ( const auto & i : dFiles )
	{
		if ( i.IsEmpty() )
			continue;

		if ( HasWildcard ( i.cstr() ) && FindFiles ( i.cstr(), false ).IsEmpty() )
		{
			m_sError.SetSprintf ( "fileы not found: '%s'", i.cstr() );
			return false;
		}

		if ( !sphIsReadable(i) )
		{
			m_sError.SetSprintf ( "file not found: '%s'", i.cstr() );
			return false;
		}

		if ( !IsPathAbsolute(i) )
		{
			m_sError.SetSprintf ( "paths to external files should be absolute: '%s'" , i.cstr() );
			return false;
		}
	}

	return true;
}

bool IndexSettingsContainer_c::CopyExternalFiles ( const CSphString & sIndexPath, int iSuffix )
{
	int iFile = 0;
	if ( !CopyExternalFiles ( m_tStopword, sIndexPath, "stopwords", iSuffix, iFile ) )
		return false;

	iFile = 0;
	if ( !CopyExternalFiles ( m_tException, sIndexPath, "exceptions", iSuffix, iFile ) )
		return false;

	iFile = 0;
	if ( !CopyExternalFiles ( m_tHitless, sIndexPath, "hitless_words", iSuffix, iFile ) )
		return false;

	iFile = 0;
	if ( !CopyExternalFiles ( m_tJiebaDict, sIndexPath, "jieba_user_dict_path", iSuffix, iFile ) )
		return false;

	if ( m_tWordform.m_bFilesSet )
	{
		if ( !m_tWordform.m_sListVals.IsEmpty() )
			return CopyExternalFiles ( m_tWordform, sIndexPath, "wordforms", iSuffix, iFile );

		int iFile = 0;
		ExtFiles_t tFiles;
		tFiles.m_bFilesSet = true;
		tFiles.m_bExtCopy = m_tWordform.m_bExtCopy;
		for ( const auto & sWordformFiles : m_tWordform.m_dFiles )
		{
			StrVec_t dFiles = FindFiles ( sWordformFiles.cstr() );
			for ( const auto & sSingleFile : dFiles )
			{
				tFiles.m_dFiles.Reset();
				tFiles.m_dFiles.Add ( sSingleFile );
				if ( !CopyExternalFiles ( tFiles, sIndexPath, "wordforms", iSuffix, iFile ) )
					return false;
			}
		}
	}

	return true;
}

bool IndexSettingsContainer_c::CopyExternalFile ( const CSphString & sSrcFile, const CSphString & sDestPath, const char * sKeyName, int iSuffix, StringBuilder_c & sFilesOpt, int & iFile )
{
	CSphString sDstFile = GetExternalName ( sDestPath, sKeyName, iSuffix, iFile );
	if ( !CopyFile ( sSrcFile, sDstFile, m_sError ) )
		return false;

	m_dCleanupFiles.Add ( sDstFile );
	sFilesOpt << StripPath ( sDstFile ).cstr();
	return true;
}

bool IndexSettingsContainer_c::CopyExternalFiles ( const ExtFiles_t & tExt, const CSphString & sDestPath, const char * sKeyName, int iSuffix, int & iFile )
{
	if ( !tExt.m_bFilesSet )
		return true;

	StringBuilder_c sFilesOpt ( " "  );

	if ( !tExt.m_sListVals.IsEmpty() )
	{
		if ( !CopyListFiles ( tExt, sDestPath, sKeyName, iSuffix, iFile, sFilesOpt ) )
			return false;

	} else if ( tExt.m_bExtCopy )
	{
		for ( const auto & sSrcFile : tExt.m_dFiles )
		{
			if ( sSrcFile.IsEmpty() )
				continue;
			if ( !CopyExternalFile ( sSrcFile, sDestPath, sKeyName, iSuffix, sFilesOpt, iFile ) )
				return false;
		}
	} else
	{
		for ( const auto & sSrcFile : tExt.m_dFiles )
		{
			CSphString sDstFile = sSrcFile;
			sFilesOpt << StripPath ( sDstFile ).cstr();
		}
	}

	Add ( sKeyName, sFilesOpt.cstr() );

	return true;
}

//////////////////////////////////////////////////////////////////////////

static void WriteFileInfo ( Writer_i & tWriter, const CSphSavedFile & tInfo )
{
	tWriter.PutOffset ( tInfo.m_uSize );
	tWriter.PutOffset ( tInfo.m_uCTime );
	tWriter.PutOffset ( tInfo.m_uMTime );
	tWriter.PutDword ( tInfo.m_uCRC32 );
}

void operator<< ( JsonEscapedBuilder & tOut, const CSphSavedFile & tInfo )
{
	auto _ = tOut.Object ();
	tOut.NamedValNonDefault ( "size", tInfo.m_uSize );
	tOut.NamedValNonDefault ( "ctime", tInfo.m_uCTime );
	tOut.NamedValNonDefault ( "mtime", tInfo.m_uMTime );
	tOut.NamedValNonDefault ( "crc32", tInfo.m_uCRC32 );
}

/// gets called from and MUST be in sync with RtIndex_c::SaveDiskHeader()!
/// note that SaveDiskHeader() occasionaly uses some PREVIOUS format version!
void SaveTokenizerSettings ( Writer_i & tWriter, const TokenizerRefPtr_c & pTokenizer, int iEmbeddedLimit )
{
	assert ( pTokenizer );

	const CSphTokenizerSettings & tSettings = pTokenizer->GetSettings ();
	tWriter.PutByte ( tSettings.m_iType );
	tWriter.PutString ( tSettings.m_sCaseFolding.cstr() );
	tWriter.PutDword ( tSettings.m_iMinWordLen );

	bool bEmbedSynonyms = ( iEmbeddedLimit>0 && pTokenizer->GetSynFileInfo ().m_uSize<=(SphOffset_t)iEmbeddedLimit );
	tWriter.PutByte ( bEmbedSynonyms ? 1 : 0 );
	if ( bEmbedSynonyms )
		pTokenizer->WriteSynonyms ( tWriter );

	tWriter.PutString ( tSettings.m_sSynonymsFile.cstr() );
	WriteFileInfo ( tWriter, pTokenizer->GetSynFileInfo () );
	tWriter.PutString ( tSettings.m_sBoundary.cstr() );
	tWriter.PutString ( tSettings.m_sIgnoreChars.cstr() );
	tWriter.PutDword ( tSettings.m_iNgramLen );
	tWriter.PutString ( tSettings.m_sNgramChars.cstr() );
	tWriter.PutString ( tSettings.m_sBlendChars.cstr() );
	tWriter.PutString ( tSettings.m_sBlendMode.cstr() );
}

void SaveTokenizerSettings ( JsonEscapedBuilder& tOut, const TokenizerRefPtr_c& pTokenizer, int iEmbeddedLimit )
{
	auto _ = tOut.ObjectW();
	const CSphTokenizerSettings& tSettings = pTokenizer->GetSettings();
	tOut.NamedVal ( "type", tSettings.m_iType );
	tOut.NamedStringNonEmpty( "case_folding", tSettings.m_sCaseFolding );
	tOut.NamedValNonDefault ( "min_word_len", tSettings.m_iMinWordLen, 1);

	bool bEmbedSynonyms = ( iEmbeddedLimit>0 && pTokenizer->GetSynFileInfo ().m_uSize<=(SphOffset_t)iEmbeddedLimit );
	if ( bEmbedSynonyms )
		pTokenizer->WriteSynonyms ( tOut );

	if ( !tSettings.m_sSynonymsFile.IsEmpty() )
	{
		tOut.NamedString ( "synonyms_file", tSettings.m_sSynonymsFile );
		tOut.NamedVal ( "syn_file_info", pTokenizer->GetSynFileInfo() );
	}
	tOut.NamedStringNonEmpty ( "boundary", tSettings.m_sBoundary );
	tOut.NamedStringNonEmpty ( "ignore_chars", tSettings.m_sIgnoreChars );
	tOut.NamedValNonDefault ( "ngram_len", tSettings.m_iNgramLen );
	tOut.NamedStringNonEmpty ( "ngram_chars", tSettings.m_sNgramChars );
	tOut.NamedStringNonEmpty ( "blend_chars", tSettings.m_sBlendChars );
	tOut.NamedStringNonEmpty ( "blend_mode", tSettings.m_sBlendMode );
}

void operator<< ( JsonEscapedBuilder& tOut, const CSphFieldFilterSettings& tFieldFilterSettings )
{
	auto _ = tOut.Array();
	for ( const auto& i : tFieldFilterSettings.m_dRegexps )
		tOut.FixupSpacedAndAppendEscaped(i.cstr());
}


/// gets called from and MUST be in sync with RtIndex_c::SaveDiskHeader()!
/// note that SaveDiskHeader() occasionaly uses some PREVIOUS format version!
void SaveDictionarySettings ( Writer_i & tWriter, const DictRefPtr_c & pDict, bool bForceWordDict, int iEmbeddedLimit )
{
	assert ( pDict );
	const CSphDictSettings & tSettings = pDict->GetSettings ();

	tWriter.PutString ( tSettings.m_sMorphology.cstr() );
	tWriter.PutString ( tSettings.m_sMorphFields.cstr() );

	const CSphVector <CSphSavedFile> & dSWFileInfos = pDict->GetStopwordsFileInfos ();
	SphOffset_t uTotalSize = 0;
	ARRAY_FOREACH ( i, dSWFileInfos )
		uTotalSize += dSWFileInfos[i].m_uSize;

	// embed only in case it allowed
	bool bEmbedStopwords = ( iEmbeddedLimit>0 && uTotalSize<=(SphOffset_t)iEmbeddedLimit );
	tWriter.PutByte ( bEmbedStopwords ? 1 : 0 );
	if ( bEmbedStopwords )
		pDict->WriteStopwords ( tWriter );

	tWriter.PutString ( tSettings.m_sStopwords.cstr() );
	tWriter.PutDword ( dSWFileInfos.GetLength () );
	ARRAY_FOREACH ( i, dSWFileInfos )
	{
		tWriter.PutString ( dSWFileInfos[i].m_sFilename.cstr() );
		WriteFileInfo ( tWriter, dSWFileInfos[i] );
	}

	const CSphVector <CSphSavedFile> & dWFFileInfos = pDict->GetWordformsFileInfos ();
	uTotalSize = 0;
	ARRAY_FOREACH ( i, dWFFileInfos )
		uTotalSize += dWFFileInfos[i].m_uSize;

	bool bEmbedWordforms = uTotalSize<=(SphOffset_t)iEmbeddedLimit;
	tWriter.PutByte ( bEmbedWordforms ? 1 : 0 );
	if ( bEmbedWordforms )
		pDict->WriteWordforms ( tWriter );

	tWriter.PutDword ( dWFFileInfos.GetLength() );
	ARRAY_FOREACH ( i, dWFFileInfos )
	{
		tWriter.PutString ( tSettings.m_dWordforms[i] );
		WriteFileInfo ( tWriter, dWFFileInfos[i] );
	}

	tWriter.PutDword ( tSettings.m_iMinStemmingLen );
	tWriter.PutByte ( tSettings.IsWordDict() || bForceWordDict );
	tWriter.PutByte ( tSettings.m_bStopwordsUnstemmed );
	tWriter.PutString ( pDict->GetMorphDataFingerprint() );
}

void SaveDictionarySettings ( JsonEscapedBuilder& tOut, const DictRefPtr_c& pDict, bool, int iEmbeddedLimit )
{
	assert ( pDict );
	auto _ = tOut.ObjectW();
	const CSphDictSettings& tSettings = pDict->GetSettings();

	tOut.NamedStringNonEmpty ( "morphology", tSettings.m_sMorphology );
	tOut.NamedStringNonEmpty ( "morph_fields", tSettings.m_sMorphFields );
	tOut.NamedStringNonEmpty ( "stopwords", tSettings.m_sStopwords );

	SphOffset_t uTotalSize = 0;
	const auto& dStopwordsInfos = pDict->GetStopwordsFileInfos();
	if ( !dStopwordsInfos.IsEmpty() )
	{
		tOut.Named ( "stopwords_file_infos" );
		auto _ = tOut.ArrayW();
		for ( const auto& tInfo: dStopwordsInfos )
			if ( !tInfo.m_sFilename.IsEmpty() )
			{
				auto _ = tOut.Object();
				tOut.NamedString ( "name", tInfo.m_sFilename );
				tOut.NamedVal ( "info", tInfo );
				uTotalSize += tInfo.m_uSize;
			}
	}

	// embed only in case it allowed
	if ( iEmbeddedLimit > 0 && uTotalSize <= (SphOffset_t)iEmbeddedLimit )
		pDict->WriteStopwords ( tOut );

	uTotalSize = 0;
	const auto& dWordformsInfos = pDict->GetWordformsFileInfos();
	if ( !dWordformsInfos.IsEmpty() )
	{
		tOut.Named ( "wordforms_file_infos" );
		auto _ = tOut.ArrayW();
		ARRAY_FOREACH ( i, dWordformsInfos )
		{
			const auto& tInfo = dWordformsInfos[i];
			if ( !tInfo.m_sFilename.IsEmpty() )
			{
				auto _ = tOut.Object();
				tOut.NamedString ( "name", tSettings.m_dWordforms[i] ); // trick! tInfo.m_sFilename contains full path, but we need tSettings.m_dWordforms is stripped one
				tOut.NamedVal ( "info", tInfo );
				uTotalSize += tInfo.m_uSize;
			}
		}
	}

	// embed only in case it allowed
	if ( iEmbeddedLimit > 0 && uTotalSize <= (SphOffset_t)iEmbeddedLimit )
		pDict->WriteWordforms ( tOut );

	tOut.NamedValNonDefault ( "min_stemming_len", tSettings.m_iMinStemmingLen, 1 );
	tOut.NamedString ( "dict_format", tSettings.GetDictFormatName() );
	tOut.NamedValNonDefault ( "stopwords_unstemmed", tSettings.m_bStopwordsUnstemmed, false );
	tOut.NamedStringNonEmpty ( "morph_data_fingerprint", pDict->GetMorphDataFingerprint() );
}

//////////////////////////////////////////////////////////////////////////

static void FormatAllSettings ( const CSphIndex & tIndex, SettingsFormatter_c & tFormatter, FilenameBuilder_i * pFilenameBuilder )
{
	if ( tIndex.IsPQ() )
		tFormatter.Add ( "type", "pq", true );

	tIndex.GetSettings().Format ( tFormatter, pFilenameBuilder );

	CSphFieldFilterSettings tFieldFilter;
	tIndex.GetFieldFilterSettings ( tFieldFilter );
	tFieldFilter.Format ( tFormatter, pFilenameBuilder );

	KillListTargets_c tKlistTargets;
	CSphString sWarning;
	if ( !tIndex.LoadKillList ( nullptr, tKlistTargets, sWarning ) )
		tKlistTargets.m_dTargets.Reset();

	tKlistTargets.Format ( tFormatter, pFilenameBuilder );

	auto pTokenizer = tIndex.GetTokenizer();
	if ( pTokenizer )
		pTokenizer->GetSettings().Format ( tFormatter, pFilenameBuilder );

	auto pDict = tIndex.GetDictionary();
	if ( pDict )
		pDict->GetSettings().Format ( tFormatter, pFilenameBuilder );

	tIndex.GetMutableSettings().Format ( tFormatter, pFilenameBuilder );
	if ( tIndex.m_iTID==-1 )
		tFormatter.Add ( "binlog", "0", true );
}


static void FormatAllSettings ( const CSphIndexSettings & tSettings, const CSphFieldFilterSettings & tFieldFilterSettings, const CSphTokenizerSettings & tTokenizerSettings, const CSphDictSettings & tDictSettings, const MutableIndexSettings_c & tMutableSettings, SettingsFormatter_c & tFormatter, FilenameBuilder_i * pFilenameBuilder )
{
	tSettings.Format ( tFormatter, pFilenameBuilder );
	tFieldFilterSettings.Format ( tFormatter, pFilenameBuilder );
	tTokenizerSettings.Format ( tFormatter, pFilenameBuilder );
	tDictSettings.Format ( tFormatter, pFilenameBuilder );
	tMutableSettings.Format ( tFormatter, pFilenameBuilder );
	if ( !tSettings.m_bBinlog )
		tFormatter.Add ( "binlog", "0", true );
}


// fixme! this is basically a duplicate of the above function, but has extra code due to embedded
void DumpReadable ( FILE * fp, const CSphIndex & tIndex, const CSphEmbeddedFiles & tEmbeddedFiles, FilenameBuilder_i * pFilenameBuilder )
{
	SettingsFormatterState_t tState(fp);
	tIndex.GetSettings().DumpReadable ( tState, tEmbeddedFiles, pFilenameBuilder );

	CSphFieldFilterSettings tFieldFilter;
	tIndex.GetFieldFilterSettings ( tFieldFilter );
	tFieldFilter.DumpReadable ( tState, tEmbeddedFiles, pFilenameBuilder );

	KillListTargets_c tKlistTargets;
	CSphString sWarning;
	if ( !tIndex.LoadKillList ( nullptr, tKlistTargets, sWarning ) )
		tKlistTargets.m_dTargets.Reset();

	tKlistTargets.DumpReadable ( tState, tEmbeddedFiles, pFilenameBuilder );

	auto pTokenizer = tIndex.GetTokenizer();
	if ( pTokenizer )
		pTokenizer->GetSettings().DumpReadable ( tState, tEmbeddedFiles, pFilenameBuilder );

	auto pDict = tIndex.GetDictionary();
	if ( pDict )
		pDict->GetSettings().DumpReadable ( tState, tEmbeddedFiles, pFilenameBuilder );

	tIndex.GetMutableSettings().m_tFileAccess.DumpReadable ( tState, tEmbeddedFiles, pFilenameBuilder );
}


void DumpSettings ( StringBuilder_c & tBuf, const CSphIndex & tIndex, FilenameBuilder_i * pFilenameBuilder )
{
	SettingsFormatterState_t tState(tBuf);
	SettingsFormatter_c tFormatter ( tState, "", " = ", "", "\n" );
	FormatAllSettings ( tIndex, tFormatter, pFilenameBuilder );
}


void DumpSettings ( StringBuilder_c & tBuf, const CSphIndexSettings & tSettings, const CSphFieldFilterSettings & tFieldFilterSettings, const CSphTokenizerSettings & tTokenizerSettings, const CSphDictSettings & tDictSettings, const MutableIndexSettings_c & tMutableSettings, FilenameBuilder_i * pFilenameBuilder )
{
	SettingsFormatterState_t tState(tBuf);
	SettingsFormatter_c tFormatter ( tState, "", " = ", "", "\n" );
	FormatAllSettings ( tSettings, tFieldFilterSettings, tTokenizerSettings, tDictSettings, tMutableSettings, tFormatter, pFilenameBuilder );
}


// the column storage of a schema as the config keys CSphSchema::SetupFlags reads; CREATE TABLE writes the same keys
// from its statement (IndexSettingsContainer_c::Populate)
static void FormatColumnStorageCfg ( const CSphSchema & tSchema, SettingsFormatter_c & tOut )
{
	StringBuilder_c sStored ( "," ), sStoredOnly ( "," );
	for ( int i = 0; i < tSchema.GetFieldsCount(); ++i )
	{
		const CSphColumnInfo & tField = tSchema.GetField(i);
		if ( tField.m_uFieldFlags==CSphColumnInfo::FIELD_STORED )
			sStoredOnly << tField.m_sName;
		else if ( tField.m_uFieldFlags & CSphColumnInfo::FIELD_STORED )
			sStored << tField.m_sName;
	}

	StringBuilder_c sColumnar ( "," ), sRowwise ( "," ), sNoFastFetch ( "," ), sNoHash ( "," ), sJsonSI ( "," );
	CSphVector<NamedKNNSettings_t> dKNN;
	const int iNumColumnar = tSchema.GetColumnarAttrsCount();
	for ( int i = 0; i < tSchema.GetAttrsCount(); ++i )
	{
		const CSphColumnInfo & tAttr = tSchema.GetAttr(i);
		if ( sphIsInternalAttr ( tAttr.m_sName ) || tAttr.m_eAttrType==SPH_ATTR_TOKENCOUNT )
			continue;

		if ( tAttr.m_eEngine==AttrEngine_e::COLUMNAR )
			sColumnar << tAttr.m_sName;
		else if ( tAttr.m_eEngine==AttrEngine_e::ROWWISE )
			sRowwise << tAttr.m_sName;

		// SetupFlags makes columnar attrs fast fetch when there are several
		if ( tAttr.IsColumnar() && tAttr.m_eAttrType!=SPH_ATTR_JSON && !tAttr.IsStored() && iNumColumnar>1 )
			sNoFastFetch << tAttr.m_sName;

		if ( tAttr.IsColumnar() && tAttr.m_eAttrType==SPH_ATTR_STRING && !( tAttr.m_uAttrFlags & CSphColumnInfo::ATTR_COLUMNAR_HASHES ) )
			sNoHash << tAttr.m_sName;

		if ( tAttr.IsIndexedSI() )
			sJsonSI << tAttr.m_sName;

		if ( tAttr.IsIndexedKNN() )
		{
			NamedKNNSettings_t & tKNN = dKNN.Add();
			(knn::IndexSettings_t &)tKNN = tAttr.m_tKNN;
			(knn::ModelSettings_t &)tKNN = tAttr.m_tKNNModel;
			tKNN.m_sName = tAttr.m_sName;
			tKNN.m_sFrom = tAttr.m_sKNNFrom;
			tKNN.m_tChunk = tAttr.m_tKNNChunk;
		}
	}

	tOut.Add ( "stored_fields",				sStored.cstr(),			true );
	tOut.Add ( "stored_only_fields",		sStoredOnly.cstr(),		!sStoredOnly.IsEmpty() );
	tOut.Add ( "columnar_attrs",			sColumnar.cstr(),		!sColumnar.IsEmpty() );
	tOut.Add ( "rowwise_attrs",				sRowwise.cstr(),		!sRowwise.IsEmpty() );
	tOut.Add ( "columnar_no_fast_fetch",	sNoFastFetch.cstr(),	!sNoFastFetch.IsEmpty() );
	tOut.Add ( "columnar_strings_no_hash",	sNoHash.cstr(),			!sNoHash.IsEmpty() );
	tOut.Add ( "json_secondary_indexes",	sJsonSI.cstr(),			!sJsonSI.IsEmpty() );
	if ( !dKNN.IsEmpty() )
		tOut.Add ( "knn", FormatKNNConfigStr ( dKNN ), true );
}


void DumpIndexCfg ( StringBuilder_c & tBuf, const CSphIndex & tIndex, const CSphSchema & tSchema, FilenameBuilder_i * pFilenameBuilder )
{
	SettingsFormatterState_t tState(tBuf);
	SettingsFormatter_c tFormatter ( tState, "\t", " = ", "", "\n" );
	tFormatter.m_bConfig = true;
	FormatAllSettings ( tIndex, tFormatter, pFilenameBuilder );

	const CSphIndexSettings & tSettings = tIndex.GetSettings();
	tFormatter.Add ( "embedded_limit", tSettings.m_iEmbeddedLimit, true );
	FormatColumnStorageCfg ( tSchema, tFormatter );

	// the settings omit the engine that matches the searchd default, and an indexer does not read searchd
	bool bDefaultColumnar = tSettings.m_eEngine==AttrEngine_e::DEFAULT && tSettings.m_eDefaultEngine==AttrEngine_e::COLUMNAR && GetDefaultAttrEngine()==AttrEngine_e::COLUMNAR;
	tFormatter.Add ( "engine", "columnar", bDefaultColumnar );
	tBuf << "\n";
}


static void DumpCreateTable ( StringBuilder_c & tBuf, const CSphIndex & tIndex, FilenameBuilder_i * pFilenameBuilder, ExtFilesFormat_e eExt )
{
	SettingsFormatterState_t tState(tBuf);
	// all ext files should be in the _list format by default
	SettingsFormatter_c tFormatter ( tState, "", "='", "'", " ", false, true, eExt );
	FormatAllSettings ( tIndex, tFormatter, pFilenameBuilder );
}


static void DumpCreateTable ( StringBuilder_c & tBuf, const CSphIndexSettings & tSettings, const CSphFieldFilterSettings & tFieldFilterSettings, const CSphTokenizerSettings & tTokenizerSettings, const CSphDictSettings & tDictSettings, const MutableIndexSettings_c & tMutableSettings, FilenameBuilder_i * pFilenameBuilder, ExtFilesFormat_e eExt )
{
	SettingsFormatterState_t tState(tBuf);
	SettingsFormatter_c tFormatter ( tState, "", "='", "'", " ", false, true, eExt );
	FormatAllSettings ( tSettings, tFieldFilterSettings, tTokenizerSettings, tDictSettings, tMutableSettings, tFormatter, pFilenameBuilder );
}

//////////////////////////////////////////////////////////////////////////

static void AddWarning ( StrVec_t & dWarnings, const CSphString & sWarning )
{
	if ( !sWarning.IsEmpty() )
		dWarnings.Add(sWarning);
}


static void LoadDictSettings ( const CSphConfigSection & hIndex, FilenameBuilder_i * pFilenameBuilder, StrVec_t & dWarnings, CSphDictSettings & tSettings, bool & bLoaded )
{
	if ( bLoaded )
		return;

	CSphString sWarning;
	tSettings.Setup ( hIndex, pFilenameBuilder, sWarning );
	AddWarning ( dWarnings, sWarning );
	bLoaded = true;
}


bool sphFixupIndexSettings ( CSphIndex * pIndex, const CSphConfigSection & hIndex, bool bStripPath, FilenameBuilder_i * pFilenameBuilder, StrVec_t & dWarnings, CSphString & sError )
{
	bool bTokenizerSpawned = false;
	CSphDictSettings tDictSettings;
	bool bDictSettingsLoaded = false;

	if ( !pIndex->GetTokenizer () )
	{
		CSphTokenizerSettings tSettings;
		CSphString sWarning;
		tSettings.Setup ( hIndex, sWarning );
		AddWarning ( dWarnings, sWarning );

		LoadDictSettings ( hIndex, pFilenameBuilder, dWarnings, tDictSettings, bDictSettingsLoaded );
		TokenizerRefPtr_c pTokenizer = Tokenizer::Create ( tSettings, nullptr, pFilenameBuilder, dWarnings, sError, GetMaxTokenBytes ( tDictSettings.GetDictFormat() ) );
		if ( !pTokenizer )
			return false;

		bTokenizerSpawned = true;
		pIndex->SetTokenizer ( pTokenizer );
	}

	if ( !pIndex->GetDictionary () )
	{
		LoadDictSettings ( hIndex, pFilenameBuilder, dWarnings, tDictSettings, bDictSettingsLoaded );

		DictRefPtr_c pDict = tDictSettings.IsWordDict()
			? sphCreateDictionaryKeywords ( tDictSettings, nullptr, pIndex->GetTokenizer (), pIndex->GetName (), bStripPath, pIndex->GetSettings().m_iSkiplistBlockSize, pFilenameBuilder, sError )
			: sphCreateDictionaryCRC ( tDictSettings, nullptr, pIndex->GetTokenizer (), pIndex->GetName (), bStripPath, pIndex->GetSettings().m_iSkiplistBlockSize, pFilenameBuilder, sError );
		if ( !pDict )
			return false;

		pIndex->SetDictionary ( std::move ( pDict ) );
	}

	if ( bTokenizerSpawned )
		Tokenizer::AddToMultiformFilterTo ( pIndex->ModifyTokenizer(), pIndex->GetDictionary ()->GetMultiWordforms () );

	if ( !pIndex->GetFieldFilter() )
	{
		CSphFieldFilterSettings tFilterSettings;
		bool bSetupOk = tFilterSettings.Setup ( hIndex, sError );

		// treat warnings as errors
		if ( !sError.IsEmpty() )
			return false;

		std::unique_ptr<ISphFieldFilter> pFieldFilter;
		if ( bSetupOk )
		{
			CSphString sWarning;
			pFieldFilter = sphCreateRegexpFilter ( tFilterSettings, sWarning );
			AddWarning ( dWarnings, sWarning );
		}

		CSphString sWarning;
		sphSpawnFilterICU ( pFieldFilter, pIndex->GetSettings(), pIndex->GetTokenizer()->GetSettings(), pIndex->GetName(), sWarning );
		SpawnFilterJieba ( pFieldFilter, pIndex->GetSettings(), pIndex->GetTokenizer()->GetSettings(), pIndex->GetName(), pFilenameBuilder, sWarning );
		AddWarning ( dWarnings, sWarning );

		pIndex->SetFieldFilter ( std::move ( pFieldFilter ) );
	}

	// exact words fixup, needed for RT indexes
	// cloned from indexer, remove somehow?
	DictRefPtr_c pDict = pIndex->GetDictionary();
	assert ( pDict );

	CSphIndexSettings tSettings = pIndex->GetSettings ();
	bool bNeedExact = ( pDict->HasMorphology() || pDict->GetWordformsFileInfos().GetLength() || pIndex->GetMutableSettings().m_iExpandKeywords );
	if ( tSettings.m_bIndexExactWords && !bNeedExact )
	{
		tSettings.m_bIndexExactWords = false;
		pIndex->Setup ( tSettings );
		dWarnings.Add ( "no morphology, index_exact_words=1 has no effect, ignoring" );
	}

	if ( !tSettings.m_bIndexExactWords && ForceExactWords ( pDict->GetSettings().IsWordDict(), pDict->HasMorphology(), tSettings.RawMinPrefixLen(), tSettings.m_iMinInfixLen, pDict->GetSettings().m_sMorphFields.IsEmpty() ) )
	{
		tSettings.m_bIndexExactWords = true;
		pIndex->Setup ( tSettings );
		dWarnings.Add ( "dict=keywords and prefixes and morphology enabled, forcing index_exact_words=1" );
	}

	pIndex->PostSetup();
	return true;
}

bool ForceExactWords ( bool bWordDict, bool bHasMorphology, int iMinPrefixLen, int iMinInfixLen, bool bMorphFieldsEmpty )
{
	return ( bWordDict && bHasMorphology && ( iMinPrefixLen || iMinInfixLen || !bMorphFieldsEmpty ) );
}

static RtTypedAttr_t g_dTypeNames[] =
{
	{ SPH_ATTR_INTEGER,		"integer" },
	{ SPH_ATTR_BIGINT,		"bigint" },
	{ SPH_ATTR_FLOAT,		"float" },
	{ SPH_ATTR_BOOL,		"bool" },
	{ SPH_ATTR_UINT32SET,	"multi" },
	{ SPH_ATTR_INT64SET,	"multi64" },
	{ SPH_ATTR_JSON,		"json" },
	{ SPH_ATTR_STRING,		"string" },
	{ SPH_ATTR_STRINGPTR,	"string" },
	{ SPH_ATTR_TDIGEST_PTR,	"tdigest" },
	{ SPH_ATTR_TIMESTAMP,	"timestamp" },
	{ SPH_ATTR_FLOAT_VECTOR, "float_vector" },
	{ SPH_ATTR_FLOAT_VECTOR_ARRAY, "float_vector_array" }
};


static CSphString GetAttrTypeName ( const CSphColumnInfo & tAttr )
{
	if ( tAttr.m_eAttrType==SPH_ATTR_INTEGER && tAttr.m_tLocator.m_iBitCount!=32 )
	{
		CSphString sRes;
		sRes.SetSprintf( "bit(%d)", tAttr.m_tLocator.m_iBitCount );
		return sRes;
	}

	for ( const auto & i : g_dTypeNames )
		if ( tAttr.m_eAttrType==i.m_eType )
			return i.m_szName;

	assert ( 0 && "Internal error: unknown attr type" );
	return "";
}


static void AddFieldSettings ( StringBuilder_c & sRes, const CSphColumnInfo & tField )
{
	DWORD uAllSet = CSphColumnInfo::FIELD_INDEXED | CSphColumnInfo::FIELD_STORED;
	if ( (tField.m_uFieldFlags & uAllSet) != uAllSet )
	{
		if ( tField.m_uFieldFlags & CSphColumnInfo::FIELD_INDEXED )
			sRes << " indexed";

		if ( tField.m_uFieldFlags & CSphColumnInfo::FIELD_STORED )
			sRes << " stored";
	}
}


static void AddStorageSettings ( StringBuilder_c & sRes, const CSphColumnInfo & tAttr, const CSphIndexSettings & tSettings, bool bField, int iNumColumnar )
{
	if ( !bField && tAttr.m_eAttrType==SPH_ATTR_STRING )
		sRes << " attribute";

	bool bColumnar = CombineEngines ( tSettings.m_eEngine, tAttr.m_eEngine )==AttrEngine_e::COLUMNAR;
	if ( bColumnar )
	{
		if ( tAttr.m_eAttrType!=SPH_ATTR_JSON && !tAttr.IsStored() && iNumColumnar>1 )
			sRes << " fast_fetch='0'";

		if ( tAttr.m_eAttrType==SPH_ATTR_STRING && !(tAttr.m_uAttrFlags & CSphColumnInfo::ATTR_COLUMNAR_HASHES) )
			sRes << " hash='0'";
	}
}


static void AddEngineSettings ( StringBuilder_c & sRes, const CSphColumnInfo & tAttr )
{
	if ( tAttr.m_eEngine==AttrEngine_e::COLUMNAR )
		sRes << " engine='columnar'";
	else if ( tAttr.m_eEngine==AttrEngine_e::ROWWISE )
		sRes << " engine='rowwise'";
}


static void AddSISettings ( StringBuilder_c & sRes, const CSphColumnInfo & tAttr )
{
	if ( tAttr.IsIndexedSI() )
		sRes << " secondary_index='1'";
}


static bool IsDDLToken ( const CSphString & sTok )
{
	static const CSphString dTokens[] =
	{
		"ADD",
		"ALTER",
		"AS",
		"AT",
		"ATTRIBUTE",
		"BIGINT",
		"BIT",
		"BOOL",
		"CLUSTER",
		"COLUMN",
		"COLUMNAR",
		"CREATE",
		"DOUBLE",
		"DROP",
		"ENGINE",
		"EXISTS",
		"FAST_FETCH",
		"FLOAT",
		"FROM",
		"FUNCTION",
		"HASH",
		"IMPORT",
		"INDEXED",
		"INTEGER",
		"INT",
		"IF",
		"KNN",
		"JOIN",
		"JSON",
		"KILLLIST_TARGET",
		"LIKE",
		"MULTI",
		"MULTI64",
		"NOT",
		"PLUGIN",
		"REBUILD",
		"RECONFIGURE",
		"RETURNS",
		"RTINDEX",
		"SECONDARY",
		"SONAME",
		"STORED",
		"STRING",
		"TABLE",
		"TEXT",
		"TIMESTAMP",
		"TYPE",
		"UINT",
		"UPDATE"
	};

	CSphString sToken = sTok;
	sToken.ToUpper();
	return any_of ( dTokens, [&sToken] ( const auto& i ) { return i == sToken; } );
}


CSphString FormatCreateTableIdentifier ( const CSphString & sName, bool bQuoteAll )
{
	bool bSystem = sName.Begins ( "system." );
	const char * szIdentifier = bSystem ? sName.cstr()+7 : sName.cstr();
	CSphString sIdentifier = szIdentifier;
	CSphString sError;
	bool bQuote = bQuoteAll || IsDDLToken ( sIdentifier ) || CSphSchema::IsReserved ( szIdentifier ) || !sphValidateIdentifier ( szIdentifier, IdentifierValidation_e::ALLOW_NONE, 0, sError );
	if ( !bQuote )
		return sName;

	CSphString sQuoted;
	sQuoted.SetSprintf ( bSystem ? "system.`%s`" : "`%s`", szIdentifier );
	return sQuoted;
}


static CSphString FormatCreateTableAttr ( const CSphColumnInfo & tAttr, const CSphIndexSettings & tSettings, int iNumColumnar, bool bQuote, const char * szTypeOverride=nullptr )
{
	StringBuilder_c sRes;

	CSphString sQuotedName = FormatCreateTableIdentifier ( tAttr.m_sName, bQuote );
	sRes << sQuotedName << " " << ( szTypeOverride ? szTypeOverride : GetAttrTypeName(tAttr).cstr() );

	AddStorageSettings ( sRes, tAttr, tSettings, false, iNumColumnar );
	AddEngineSettings ( sRes, tAttr );
	AddKNNSettings ( sRes, tAttr );
	AddSISettings ( sRes, tAttr );

	return sRes.cstr();
}


static CSphString FormatCreateTableField ( const CSphColumnInfo & tField, const CSphIndexSettings & tSettings, const CSphSchema & tSchema, int iNumColumnar, bool bQuote )
{
	StringBuilder_c sRes;

	CSphString sQuotedName = FormatCreateTableIdentifier ( tField.m_sName, bQuote );
	const CSphColumnInfo * pAttr = tSchema.GetAttr ( tField.m_sName.cstr() );
	bool bAttr = pAttr && pAttr->m_eAttrType==SPH_ATTR_STRING;

	sRes << sQuotedName << ( bAttr ? " string" : " text" );
	AddFieldSettings ( sRes, tField );

	if ( bAttr )
	{
		sRes << " attribute";

		AddStorageSettings ( sRes, *pAttr, tSettings, true, iNumColumnar );
		AddEngineSettings ( sRes, *pAttr );
	}

	return sRes.cstr();
}


template <typename DUMP_SETTINGS>
static CSphString BuildCreateTableImpl ( const CSphString & sName, const CSphSchema & tSchema, const CSphIndexSettings & tSettings, DUMP_SETTINGS && fnDumpSettings )
{
	auto& tSess = session::Info();
	bool bQuote = tSess.GetSqlQuoteShowCreate();

	int iNumColumnar = tSchema.GetColumnarAttrsCount();

	StringBuilder_c sRes;
	sRes << "CREATE TABLE " << FormatCreateTableIdentifier ( sName, bQuote ) << " (\n";

	CSphVector<const CSphColumnInfo *> dExcludeAttrs;
	for ( int i = 0; i < tSchema.GetAttrsCount(); i++ )
	{
		const auto & tAttr = tSchema.GetAttr(i);
		const auto * pField = tSchema.GetField ( tAttr.m_sName.cstr() );
		if ( pField && tAttr.m_eAttrType==SPH_ATTR_STRING )
			dExcludeAttrs.Add(&tAttr);
	}

	dExcludeAttrs.Uniq(sph::unstable);

	const CSphColumnInfo * pId = tSchema.GetAttr("id");
	assert(pId);

	sRes << FormatCreateTableAttr ( *pId, tSettings, iNumColumnar, bQuote, pId->IsUuidLinkedDocid() ? "uuid" : nullptr );

	for ( int i = 0; i < tSchema.GetFieldsCount(); i++ )
	{
		sRes << ",\n";
		sRes << FormatCreateTableField ( tSchema.GetField(i), tSettings, tSchema, iNumColumnar, bQuote );
	}

	for ( int i = 0; i < tSchema.GetAttrsCount(); i++ )
	{
		const CSphColumnInfo & tAttr = tSchema.GetAttr(i);
		if ( sphIsInternalAttr ( tAttr.m_sName ) || tAttr.m_eAttrType==SPH_ATTR_TOKENCOUNT || &tAttr==pId )
			continue;

		if ( dExcludeAttrs.BinarySearch(&tAttr) )
			continue;

		sRes << ",\n";
		sRes << FormatCreateTableAttr ( tAttr, tSettings, iNumColumnar, bQuote );
	}

	sRes << "\n)";

	StringBuilder_c tBuf;
	fnDumpSettings ( tBuf );

	if ( tBuf.GetLength() )
		sRes << " " << tBuf.cstr();

	CSphString sResult = sRes.cstr();
	return sResult;
}


CSphString BuildCreateTable ( const CSphString & sName, const CSphIndex * pIndex, const CSphSchema & tSchema, ExtFilesFormat_e eExt )
{
	assert ( pIndex );

	std::unique_ptr<FilenameBuilder_i> pFilenameBuilder;
	if ( g_fnCreateFilenameBuilder )
		pFilenameBuilder = g_fnCreateFilenameBuilder ( pIndex->GetName() );

	return BuildCreateTableImpl ( sName, tSchema, pIndex->GetSettings(), [&] ( StringBuilder_c & tBuf ) { DumpCreateTable ( tBuf, *pIndex, pFilenameBuilder.get(), eExt ); } );
}


CSphString BuildCreateTable ( const CSphString & sName, const CSphSchema & tSchema, const CSphIndexSettings & tSettings, const CSphFieldFilterSettings & tFieldFilterSettings, const CSphTokenizerSettings & tTokenizerSettings, const CSphDictSettings & tDictSettings, const MutableIndexSettings_c & tMutableSettings, ExtFilesFormat_e eExt, FilenameBuilder_i * pFilenameBuilder )
{
	return BuildCreateTableImpl ( sName, tSchema, tSettings, [&] ( StringBuilder_c & tBuf ) { DumpCreateTable ( tBuf, tSettings, tFieldFilterSettings, tTokenizerSettings, tDictSettings, tMutableSettings, pFilenameBuilder, eExt ); } );
}


const char * FileAccessName ( FileAccess_e eValue )
{
	switch ( eValue )
	{
	case FileAccess_e::FILE : return "file";
	case FileAccess_e::MMAP : return "mmap";
	case FileAccess_e::MMAP_PREREAD : return "mmap_preread";
	case FileAccess_e::MLOCK : return "mlock";
	case FileAccess_e::UNKNOWN : return "unknown";
	default:
		assert ( 0 && "Not all values of FileAccess_e named");
		return "";
	}
}


FileAccess_e ParseFileAccess ( CSphString sVal )
{
	if ( sVal=="file" ) return FileAccess_e::FILE;
	if ( sVal=="mmap" )	return FileAccess_e::MMAP;
	if ( sVal=="mmap_preread" ) return FileAccess_e::MMAP_PREREAD;
	if ( sVal=="mlock" ) return FileAccess_e::MLOCK;
	return FileAccess_e::UNKNOWN;
}

int ParseKeywordExpansion ( const char * sValue )
{
	if ( !sValue || *sValue=='\0' )
		return KWE_DISABLED;

	int iOpt = KWE_DISABLED;
	while ( sValue && *sValue )
	{
		if ( !sphIsAlpha ( *sValue ) )
		{
			sValue++;
			continue;
		}

		if ( *sValue>='0' && *sValue<='9' )
		{
			int iVal = atoi ( sValue );
			if ( iVal!=0 )
				iOpt = KWE_ENABLED;
			break;
		}

		if ( sphStrMatchStatic ( "exact", sValue ) )
		{
			iOpt |= KWE_EXACT;
			sValue += 5;
		} else if ( sphStrMatchStatic ( "star", sValue ) )
		{
			iOpt |= KWE_STAR;
			sValue += 4;
		} else
		{
			sValue++;
		}
	}

	return iOpt;
}

const char * GetMutableName ( MutableName_e eName )
{
	switch ( eName )
	{
		case MutableName_e::EXPAND_KEYWORDS: return "expand_keywords";
		case MutableName_e::RT_MEM_LIMIT: return "rt_mem_limit";
		case MutableName_e::PREOPEN: return "preopen";
		case MutableName_e::RANKER: return "ranker";
		case MutableName_e::BOOLEAN_MODE: return "boolean_mode";
		case MutableName_e::ACCESS_PLAIN_ATTRS: return "access_plain_attrs";
		case MutableName_e::ACCESS_BLOB_ATTRS: return "access_blob_attrs";
		case MutableName_e::ACCESS_DOCLISTS: return "access_doclists";
		case MutableName_e::ACCESS_HITLISTS: return "access_hitlists";
		case MutableName_e::ACCESS_DICT: return "access_dict";
		case MutableName_e::ACCESS_COLUMNAR_ATTRS: return "access_columnar_attrs";
		case MutableName_e::ACCESS_SECONDARY: return "access_secondary";
		case MutableName_e::READ_BUFFER_DOCS: return "read_buffer_docs";
		case MutableName_e::READ_BUFFER_HITS: return "read_buffer_hits";
		case MutableName_e::OPTIMIZE_CUTOFF: return "optimize_cutoff";
		case MutableName_e::GLOBAL_IDF: return "global_idf";
		case MutableName_e::DISKCHUNK_FLUSH_WRITE_TIMEOUT: return "diskchunk_flush_write_timeout";
		case MutableName_e::DISKCHUNK_FLUSH_SEARCH_TIMEOUT: return "diskchunk_flush_search_timeout";
		default: assert ( 0 && "Invalid mutable option" ); return "";
	}
}

static bool GetFileAccess ( const CSphString & sVal, const char * sKey, bool bList, FileAccess_e & eRes )
{
	// should use original value as default due to deprecated options
	if ( sVal.IsEmpty() )
		return false;

	FileAccess_e eParsed = ParseFileAccess ( sVal.cstr() );
	if ( eParsed==FileAccess_e::UNKNOWN )
	{
		sphWarning( "%s unknown value %s, use default %s", sKey, sVal.cstr(), FileAccessName( eRes ) );
		return false;
	}

	// but then check might reset invalid value to real default
	if ( ( bList && eParsed==FileAccess_e::MMAP_PREREAD) ||
		( !bList && eParsed==FileAccess_e::FILE) )
	{
		sphWarning( "%s invalid value %s, use default %s", sKey, FileAccessName ( eParsed ), FileAccessName ( eRes ));
		return false;
	}

	eRes = eParsed;
	return true;
}

FileAccess_e GetFileAccess (  const CSphConfigSection & hIndex, const char * sKey, bool bList, FileAccess_e eDefault )
{
	FileAccess_e eRes = eDefault;
	if ( !GetFileAccess ( hIndex.GetStr ( sKey ), sKey, bList, eRes ) )
		return eDefault;

	return eRes;
}

static void GetFileAccess ( const JsonObj_c & tSetting, MutableName_e eName, bool bList, FileAccess_e & eRes, CSphBitvec & dLoaded )
{
	const char * sName = GetMutableName ( eName );

	CSphString sError;
	JsonObj_c tVal = tSetting.GetStrItem ( sName, sError, true );
	if ( !tVal )
	{
		if ( !sError.IsEmpty() )
			sphWarning ( "%s", sError.cstr() );
		return;
	}

	if ( !GetFileAccess ( tVal.StrVal(), sName, bList, eRes ) )
		return;

	dLoaded.BitSet ( (int)eName );
}

static void GetFileAccess (  const CSphConfigSection & hIndex, MutableName_e eName, bool bList, FileAccess_e & eRes, CSphBitvec & dLoaded )
{
	const char * sName = GetMutableName ( eName );
	if ( !GetFileAccess ( hIndex.GetStr ( sName ), sName, bList, eRes ) )
		return;

	dLoaded.BitSet ( (int)eName );
}

// columnar (.spc) and secondary (.spidx) support only file (buffered) / mmap
static bool GetFileMmapAccess ( const CSphString & sVal, const char * sKey, FileAccess_e & eRes )
{
	if ( sVal.IsEmpty() )
		return false;

	FileAccess_e eParsed = ParseFileAccess ( sVal.cstr() );
	if ( eParsed!=FileAccess_e::FILE && eParsed!=FileAccess_e::MMAP )
	{
		sphWarning ( "%s: only 'file' or 'mmap' is supported, use default %s", sKey, FileAccessName(eRes) );
		return false;
	}

	eRes = eParsed;
	return true;
}


FileAccess_e GetFileMmapAccess ( const CSphConfigSection & hIndex, const char * sKey, FileAccess_e eDefault )
{
	FileAccess_e eRes = eDefault;
	if ( !GetFileMmapAccess ( hIndex.GetStr(sKey), sKey, eRes ) )
		return eDefault;

	return eRes;
}


static void GetFileMmapAccess ( const JsonObj_c & tSetting, MutableName_e eName, FileAccess_e & eRes, CSphBitvec & dLoaded )
{
	const char * sName = GetMutableName(eName);

	CSphString sError;
	JsonObj_c tVal = tSetting.GetStrItem ( sName, sError, true );
	if ( !tVal )
	{
		if ( !sError.IsEmpty() )
			sphWarning ( "%s", sError.cstr() );
		return;
	}

	if ( !GetFileMmapAccess ( tVal.StrVal(), sName, eRes ) )
		return;

	dLoaded.BitSet ( (int)eName );
}


static void GetFileMmapAccess ( const CSphConfigSection & hIndex, MutableName_e eName, FileAccess_e & eRes, CSphBitvec & dLoaded )
{
	const char * sName = GetMutableName(eName);
	if ( !GetFileMmapAccess ( hIndex.GetStr(sName), sName, eRes ) )
		return;

	dLoaded.BitSet ( (int)eName );
}


static const int g_iOptimizeCutoff = 1;

MutableIndexSettings_c::MutableIndexSettings_c()
	: m_iExpandKeywords { KWE_DISABLED }
	, m_iMemLimit { DEFAULT_RT_MEM_LIMIT }
	, m_iOptimizeCutoff ( g_iOptimizeCutoff )
	, m_iOptimizeCutoffKNN ( g_iOptimizeCutoff )
	, m_iFlushWrite ( -1 )
	, m_iFlushSearch ( -1 )
	, m_dLoaded ( (int)MutableName_e::TOTAL )
	, m_dRemoved ( (int)MutableName_e::TOTAL )
{
#if !_WIN32
	m_bPreopen	= true;
#else
	m_bPreopen	= false;
#endif
}

static int64_t GetMemLimit ( int64_t iMemLimit, StrVec_t * pWarnings )
{
	if ( iMemLimit<128 * 1024 )
	{
		if ( pWarnings )
			pWarnings->Add ( "rt_mem_limit extremely low, using 128K instead" );
		else
			sphWarning ( "rt_mem_limit extremely low, using 128K instead" );
		iMemLimit = 128 * 1024;
	} else if ( iMemLimit<8 * 1024 * 1024 )
	{
		if ( pWarnings )
			pWarnings->Add ( "rt_mem_limit very low (under 8 MB)" );
		else
			sphWarning ( "rt_mem_limit very low (under 8 MB)" );
	}

	return iMemLimit;
}

bool MutableIndexSettings_c::Load ( const char * sFileName, const char * sIndexName )
{
	CSphString sError;
	CSphAutofile tReader;
	int iFD = tReader.Open ( sFileName, SPH_O_READ, sError );
	if ( iFD<0 ) // mutable settings is optional file - no need to fail
		return true;

	int64_t iSize = tReader.GetSize();
	if ( !iSize )
		return true;

	CSphFixedVector<BYTE> dBuf ( iSize+1 );
	if ( !tReader.Read ( dBuf.Begin(), iSize, sError ) )
	{
		sphWarning ( "table %s, error: %s", sIndexName, sError.cstr() );
		return false;
	}
	dBuf[iSize] = '\0';

	JsonObj_c tParser ( (const char *)dBuf.Begin() );
	if ( !tParser )
		return false;

	// read values

	JsonObj_c tExpand = tParser.GetStrItem ( GetMutableName ( MutableName_e::EXPAND_KEYWORDS ), sError, true );
	if ( tExpand )
	{
		m_iExpandKeywords = ParseKeywordExpansion ( tExpand.StrVal().cstr() );
		m_dLoaded.BitSet ( (int)MutableName_e::EXPAND_KEYWORDS );
	}

	JsonObj_c tMemLimit = tParser.GetIntItem ( GetMutableName ( MutableName_e::RT_MEM_LIMIT ), sError, true );
	if ( tMemLimit )
	{
		m_iMemLimit = GetMemLimit ( tMemLimit.IntVal(), nullptr );
		m_dLoaded.BitSet ( (int)MutableName_e::RT_MEM_LIMIT );
	}

	JsonObj_c tPreopen = tParser.GetBoolItem ( GetMutableName ( MutableName_e::PREOPEN ), sError, true );
	if ( tPreopen )
	{
		m_bPreopen = tPreopen.BoolVal() || MutableIndexSettings_c::GetDefaults().m_bPreopen;
		m_dLoaded.BitSet ( (int)MutableName_e::PREOPEN );
	}

	JsonObj_c tRanker = tParser.GetStrItem ( GetMutableName ( MutableName_e::RANKER ), sError, true );
	if ( tRanker )
	{
		if ( tRanker.StrVal().IsEmpty() )
			m_dRemoved.BitSet ( (int)MutableName_e::RANKER );
		else if ( !SetStoredRanker ( tRanker.StrVal(), sError ) )
		{
			sphWarning ( "table %s, error: %s", sIndexName, sError.cstr() );
			return false;
		}
		else
			m_dLoaded.BitSet ( (int)MutableName_e::RANKER );
	}

	JsonObj_c tBooleanMode = tParser.GetStrItem ( GetMutableName ( MutableName_e::BOOLEAN_MODE ), sError, true );
	if ( tBooleanMode )
	{
		if ( tBooleanMode.StrVal().IsEmpty() )
			m_dRemoved.BitSet ( (int)MutableName_e::BOOLEAN_MODE );
		else if ( !SetStoredBooleanMode ( tBooleanMode.StrVal(), sError ) )
		{
			sphWarning ( "table %s, error: %s", sIndexName, sError.cstr() );
			return false;
		}
		else
			m_dLoaded.BitSet ( (int)MutableName_e::BOOLEAN_MODE );
	}

	GetFileAccess( tParser, MutableName_e::ACCESS_PLAIN_ATTRS, false, m_tFileAccess.m_eAttr, m_dLoaded );
	GetFileAccess( tParser, MutableName_e::ACCESS_BLOB_ATTRS, false, m_tFileAccess.m_eBlob, m_dLoaded );
	GetFileAccess( tParser, MutableName_e::ACCESS_DOCLISTS, true, m_tFileAccess.m_eDoclist, m_dLoaded );
	GetFileAccess( tParser, MutableName_e::ACCESS_HITLISTS, true, m_tFileAccess.m_eHitlist, m_dLoaded );
	GetFileAccess( tParser, MutableName_e::ACCESS_DICT, false, m_tFileAccess.m_eDict, m_dLoaded );
	GetFileMmapAccess( tParser, MutableName_e::ACCESS_COLUMNAR_ATTRS, m_tFileAccess.m_eColumnar, m_dLoaded );
	GetFileMmapAccess( tParser, MutableName_e::ACCESS_SECONDARY, m_tFileAccess.m_eSecondary, m_dLoaded );

	JsonObj_c tReadBuffer = tParser.GetIntItem ( GetMutableName ( MutableName_e::READ_BUFFER_DOCS ), sError, true );
	if ( tReadBuffer )
	{
		m_tFileAccess.m_iReadBufferDocList = GetReadBuffer ( tReadBuffer.IntVal() );
		m_dLoaded.BitSet ( (int)MutableName_e::READ_BUFFER_DOCS );
	}

	tReadBuffer = tParser.GetIntItem ( GetMutableName ( MutableName_e::READ_BUFFER_HITS ), sError, true );
	if ( tReadBuffer )
	{
		m_tFileAccess.m_iReadBufferHitList = GetReadBuffer ( tReadBuffer.IntVal() );
		m_dLoaded.BitSet ( (int)MutableName_e::READ_BUFFER_HITS );
	}

	JsonObj_c tOptimizeCutoff = tParser.GetIntItem ( GetMutableName ( MutableName_e::OPTIMIZE_CUTOFF ), sError, true );
	if ( tOptimizeCutoff )
	{
		m_iOptimizeCutoff = tOptimizeCutoff.IntVal();
		m_iOptimizeCutoff = Max ( m_iOptimizeCutoff, 1 );
		m_iOptimizeCutoffKNN = m_iOptimizeCutoff;
		m_dLoaded.BitSet ( (int)MutableName_e::OPTIMIZE_CUTOFF );
	}

	JsonObj_c tGlobalIdf = tParser.GetStrItem ( GetMutableName ( MutableName_e::GLOBAL_IDF ), sError, true );
	if ( tGlobalIdf )
	{
		m_sGlobalIDFPath = tGlobalIdf.StrVal();
		m_dLoaded.BitSet ( (int)MutableName_e::GLOBAL_IDF );
	}

	JsonObj_c tFlushWrite = tParser.GetIntItem ( GetMutableName ( MutableName_e::DISKCHUNK_FLUSH_WRITE_TIMEOUT ), sError, true );
	if ( tFlushWrite )
	{
		m_iFlushWrite = tFlushWrite.IntVal();
		m_dLoaded.BitSet ( (int)MutableName_e::DISKCHUNK_FLUSH_WRITE_TIMEOUT );
	}

	JsonObj_c tFlushSearch = tParser.GetIntItem ( GetMutableName ( MutableName_e::DISKCHUNK_FLUSH_SEARCH_TIMEOUT ), sError, true );
	if ( tFlushSearch )
	{
		m_iFlushSearch = tFlushSearch.IntVal();
		m_dLoaded.BitSet ( (int)MutableName_e::DISKCHUNK_FLUSH_SEARCH_TIMEOUT );
	}

	if ( !sError.IsEmpty() )
		sphWarning ( "table %s: %s", sIndexName, sError.cstr() );

	m_bNeedSave = true;

	return true;
}

bool MutableIndexSettings_c::Load ( const CSphConfigSection & hIndex, bool bNeedSave, StrVec_t * pWarnings, CSphString & sError )
{
	m_bNeedSave |= bNeedSave;

	if ( hIndex.Exists ( GetMutableName ( MutableName_e::EXPAND_KEYWORDS ) ) )
	{
		m_iExpandKeywords = ParseKeywordExpansion ( hIndex.GetStr( GetMutableName ( MutableName_e::EXPAND_KEYWORDS ) ).cstr() );
		m_dLoaded.BitSet ( (int)MutableName_e::EXPAND_KEYWORDS );
	}

	// RAM chunk size
	if ( hIndex.Exists ( GetMutableName ( MutableName_e::RT_MEM_LIMIT ) ) )
	{
		m_iMemLimit = GetMemLimit ( hIndex.GetSize64 ( GetMutableName ( MutableName_e::RT_MEM_LIMIT ), DEFAULT_RT_MEM_LIMIT ), pWarnings );
		m_dLoaded.BitSet ( (int)MutableName_e::RT_MEM_LIMIT );
	}

	if (  hIndex.Exists ( GetMutableName ( MutableName_e::PREOPEN ) )  )
	{
		m_bPreopen = hIndex.GetBool ( GetMutableName ( MutableName_e::PREOPEN ), false ) || MutableIndexSettings_c::GetDefaults().m_bPreopen;
		m_dLoaded.BitSet ( (int)MutableName_e::PREOPEN );
	}

	if ( hIndex.Exists ( GetMutableName ( MutableName_e::RANKER ) ) )
	{
		CSphString sRanker = hIndex.GetStr ( GetMutableName ( MutableName_e::RANKER ) );
		if ( sRanker.IsEmpty() )
			m_dRemoved.BitSet ( (int)MutableName_e::RANKER );
		else if ( !SetStoredRanker ( sRanker, sError ) )
			return false;
		else
			m_dLoaded.BitSet ( (int)MutableName_e::RANKER );
	}

	if ( hIndex.Exists ( GetMutableName ( MutableName_e::BOOLEAN_MODE ) ) )
	{
		CSphString sBooleanMode = hIndex.GetStr ( GetMutableName ( MutableName_e::BOOLEAN_MODE ) );
		if ( sBooleanMode.IsEmpty() )
			m_dRemoved.BitSet ( (int)MutableName_e::BOOLEAN_MODE );
		else if ( !SetStoredBooleanMode ( sBooleanMode, sError ) )
			return false;
		else
			m_dLoaded.BitSet ( (int)MutableName_e::BOOLEAN_MODE );
	}

	// DEPRICATED - remove these 2 options
	if ( hIndex.GetBool ( "mlock", false ) )
	{
		m_tFileAccess.m_eAttr = FileAccess_e::MLOCK;
		m_tFileAccess.m_eBlob = FileAccess_e::MLOCK;
		m_dLoaded.BitSet ( (int)MutableName_e::ACCESS_PLAIN_ATTRS );
		m_dLoaded.BitSet ( (int)MutableName_e::ACCESS_BLOB_ATTRS );
	}
	if ( hIndex.Exists ( "ondisk_attrs" ) )
	{
		bool bOnDiskAttrs = hIndex.GetBool ( "ondisk_attrs", false );
		bool bOnDiskPools = ( hIndex.GetStr ( "ondisk_attrs" )=="pool" );

		if ( bOnDiskAttrs || bOnDiskPools )
		{
			m_tFileAccess.m_eAttr = FileAccess_e::MMAP;
			m_dLoaded.BitSet ( (int)MutableName_e::ACCESS_PLAIN_ATTRS );
		}
		if ( bOnDiskPools )
		{
			m_tFileAccess.m_eBlob = FileAccess_e::MMAP;
			m_dLoaded.BitSet ( (int)MutableName_e::ACCESS_BLOB_ATTRS );
		}
	}

	// need to keep value from deprecated options for some time - use it as defaults on parse for now
	GetFileAccess( hIndex, MutableName_e::ACCESS_PLAIN_ATTRS, false, m_tFileAccess.m_eAttr, m_dLoaded );
	GetFileAccess( hIndex, MutableName_e::ACCESS_BLOB_ATTRS, false, m_tFileAccess.m_eBlob, m_dLoaded );
	GetFileAccess( hIndex, MutableName_e::ACCESS_DOCLISTS, true, m_tFileAccess.m_eDoclist, m_dLoaded );
	GetFileAccess( hIndex, MutableName_e::ACCESS_HITLISTS, true, m_tFileAccess.m_eHitlist, m_dLoaded );
	GetFileAccess( hIndex, MutableName_e::ACCESS_DICT, false, m_tFileAccess.m_eDict, m_dLoaded );
	GetFileMmapAccess( hIndex, MutableName_e::ACCESS_COLUMNAR_ATTRS, m_tFileAccess.m_eColumnar, m_dLoaded );
	GetFileMmapAccess( hIndex, MutableName_e::ACCESS_SECONDARY, m_tFileAccess.m_eSecondary, m_dLoaded );

	if ( hIndex.Exists ( GetMutableName ( MutableName_e::READ_BUFFER_DOCS ) ) )
	{
		m_tFileAccess.m_iReadBufferDocList = GetReadBuffer ( hIndex.GetSize ( GetMutableName ( MutableName_e::READ_BUFFER_DOCS ), m_tFileAccess.m_iReadBufferDocList ) );
		m_dLoaded.BitSet ( (int)MutableName_e::READ_BUFFER_DOCS );
	}

	if ( hIndex.Exists ( GetMutableName ( MutableName_e::READ_BUFFER_HITS ) ) )
	{
		m_tFileAccess.m_iReadBufferHitList = GetReadBuffer ( hIndex.GetSize ( GetMutableName ( MutableName_e::READ_BUFFER_HITS ), m_tFileAccess.m_iReadBufferHitList ) );
		m_dLoaded.BitSet ( (int)MutableName_e::READ_BUFFER_HITS );
	}

	if ( hIndex.Exists ( GetMutableName ( MutableName_e::OPTIMIZE_CUTOFF ) ) )
	{
		m_iOptimizeCutoff = hIndex.GetInt ( GetMutableName ( MutableName_e::OPTIMIZE_CUTOFF ), g_iOptimizeCutoff );
		m_iOptimizeCutoff = Max ( m_iOptimizeCutoff, 1 );
		m_iOptimizeCutoffKNN = m_iOptimizeCutoff;
		m_dLoaded.BitSet ( (int)MutableName_e::OPTIMIZE_CUTOFF );
	}

	if ( hIndex.Exists ( GetMutableName ( MutableName_e::GLOBAL_IDF ) ) )
	{
		m_sGlobalIDFPath = hIndex.GetStr ( GetMutableName ( MutableName_e::GLOBAL_IDF ) );
		m_dLoaded.BitSet ( (int)MutableName_e::GLOBAL_IDF );
	}

	if ( hIndex.Exists ( GetMutableName ( MutableName_e::DISKCHUNK_FLUSH_WRITE_TIMEOUT ) ) )
	{
		m_iFlushWrite = hIndex.GetInt ( GetMutableName ( MutableName_e::DISKCHUNK_FLUSH_WRITE_TIMEOUT ) );
		m_dLoaded.BitSet ( (int)MutableName_e::DISKCHUNK_FLUSH_WRITE_TIMEOUT );
	}

	if ( hIndex.Exists ( GetMutableName ( MutableName_e::DISKCHUNK_FLUSH_SEARCH_TIMEOUT ) ) )
	{
		m_iFlushSearch = hIndex.GetInt ( GetMutableName ( MutableName_e::DISKCHUNK_FLUSH_SEARCH_TIMEOUT ) );
		m_dLoaded.BitSet ( (int)MutableName_e::DISKCHUNK_FLUSH_SEARCH_TIMEOUT );
	}

	return true;
}

static void AddStr ( const CSphBitvec & dLoaded, MutableName_e eName, JsonObj_c & tRoot, const char * sVal )
{
	if ( !dLoaded.BitGet ( (int)eName ) )
		return;

	tRoot.AddStr ( GetMutableName ( eName ), sVal );
}

static void AddInt ( const CSphBitvec & dLoaded, MutableName_e eName, JsonObj_c & tRoot, int64_t iVal )
{
	if ( !dLoaded.BitGet ( (int)eName ) )
		return;

	tRoot.AddInt ( GetMutableName ( eName ), iVal );
}

static const char * GetExpandKwName ( int iExpandKeywords )
{
	if ( ( iExpandKeywords & KWE_ENABLED )==KWE_ENABLED )
		return "1";
	else if ( ( iExpandKeywords & KWE_EXACT )==KWE_EXACT )
		return "exact";
	else if ( ( iExpandKeywords & KWE_STAR )==KWE_STAR )
		return "star";
	else
		return "0";

}

bool MutableIndexSettings_c::Save ( CSphString & sBuf ) const
{
	if ( !m_bNeedSave )
		return false;

	JsonObj_c tRoot;

	if ( m_dLoaded.BitGet ( (int)MutableName_e::EXPAND_KEYWORDS ) )
		tRoot.AddStr ( "expand_keywords", GetExpandKwName ( m_iExpandKeywords ) );

	AddInt ( m_dLoaded, MutableName_e::RT_MEM_LIMIT, tRoot, m_iMemLimit );
	if ( m_dLoaded.BitGet ( (int)MutableName_e::PREOPEN ) )
		tRoot.AddBool ( "preopen", m_bPreopen );
	AddStr ( m_dLoaded, MutableName_e::RANKER, tRoot, m_sRanker.cstr() );
	AddStr ( m_dLoaded, MutableName_e::BOOLEAN_MODE, tRoot, m_tQueryExecutionSettings.m_bDefaultBoolOr ? "or" : "and" );

	AddStr ( m_dLoaded, MutableName_e::ACCESS_PLAIN_ATTRS, tRoot, FileAccessName ( m_tFileAccess.m_eAttr ) );
	AddStr ( m_dLoaded, MutableName_e::ACCESS_BLOB_ATTRS, tRoot, FileAccessName ( m_tFileAccess.m_eBlob ) );
	AddStr ( m_dLoaded, MutableName_e::ACCESS_DOCLISTS, tRoot, FileAccessName ( m_tFileAccess.m_eDoclist ) );
	AddStr ( m_dLoaded, MutableName_e::ACCESS_HITLISTS, tRoot, FileAccessName ( m_tFileAccess.m_eHitlist ) );
	AddStr ( m_dLoaded, MutableName_e::ACCESS_DICT, tRoot, FileAccessName ( m_tFileAccess.m_eDict ) );
	AddStr ( m_dLoaded, MutableName_e::ACCESS_COLUMNAR_ATTRS, tRoot, FileAccessName ( m_tFileAccess.m_eColumnar ) );
	AddStr ( m_dLoaded, MutableName_e::ACCESS_SECONDARY, tRoot, FileAccessName ( m_tFileAccess.m_eSecondary ) );

	AddInt ( m_dLoaded, MutableName_e::READ_BUFFER_DOCS, tRoot, m_tFileAccess.m_iReadBufferDocList );
	AddInt ( m_dLoaded, MutableName_e::READ_BUFFER_HITS, tRoot, m_tFileAccess.m_iReadBufferHitList );

	AddInt ( m_dLoaded, MutableName_e::OPTIMIZE_CUTOFF, tRoot, m_iOptimizeCutoff );
	AddStr ( m_dLoaded, MutableName_e::GLOBAL_IDF, tRoot, m_sGlobalIDFPath.cstr() );
	AddInt ( m_dLoaded, MutableName_e::DISKCHUNK_FLUSH_WRITE_TIMEOUT, tRoot, m_iFlushWrite );
	AddInt ( m_dLoaded, MutableName_e::DISKCHUNK_FLUSH_SEARCH_TIMEOUT, tRoot, m_iFlushSearch );

	sBuf = tRoot.AsString ( true );

	return true;
}

void MutableIndexSettings_c::Combine ( const MutableIndexSettings_c & tOther )
{
	if ( tOther.m_dLoaded.BitGet ( (int)MutableName_e::EXPAND_KEYWORDS ) )
	{
		m_iExpandKeywords = tOther.m_iExpandKeywords;
		m_dLoaded.BitSet ( (int)MutableName_e::EXPAND_KEYWORDS );
	}

	if ( tOther.m_dLoaded.BitGet ( (int)MutableName_e::RT_MEM_LIMIT ) )
	{
		m_iMemLimit = tOther.m_iMemLimit;
		m_dLoaded.BitSet ( (int)MutableName_e::RT_MEM_LIMIT );
	}

	if ( tOther.m_dLoaded.BitGet ( (int)MutableName_e::PREOPEN ) )
	{
		m_bPreopen = tOther.m_bPreopen;
		m_dLoaded.BitSet ( (int)MutableName_e::PREOPEN );
	}

	if ( tOther.m_dRemoved.BitGet ( (int)MutableName_e::RANKER ) )
	{
		m_sRanker = "";
		m_tQueryExecutionSettings.SetRanker ( StoredQueryExecutionSettings_t() );
		m_dLoaded.BitClear ( (int)MutableName_e::RANKER );
	}

	if ( tOther.m_dLoaded.BitGet ( (int)MutableName_e::RANKER ) )
	{
		m_sRanker = tOther.m_sRanker;
		m_tQueryExecutionSettings.SetRanker ( tOther.m_tQueryExecutionSettings );
		m_dLoaded.BitSet ( (int)MutableName_e::RANKER );
	}

	if ( tOther.m_dRemoved.BitGet ( (int)MutableName_e::BOOLEAN_MODE ) )
	{
		m_tQueryExecutionSettings.m_bDefaultBoolOr = false;
		m_dLoaded.BitClear ( (int)MutableName_e::BOOLEAN_MODE );
	}

	if ( tOther.m_dLoaded.BitGet ( (int)MutableName_e::BOOLEAN_MODE ) )
	{
		m_tQueryExecutionSettings.m_bDefaultBoolOr = tOther.m_tQueryExecutionSettings.m_bDefaultBoolOr;
		m_dLoaded.BitSet ( (int)MutableName_e::BOOLEAN_MODE );
	}

	if ( tOther.m_dLoaded.BitGet ( (int)MutableName_e::ACCESS_PLAIN_ATTRS ) )
	{
		m_tFileAccess.m_eAttr = tOther.m_tFileAccess.m_eAttr;
		m_dLoaded.BitSet ( (int)MutableName_e::ACCESS_PLAIN_ATTRS );
	}
	if ( tOther.m_dLoaded.BitGet ( (int)MutableName_e::ACCESS_BLOB_ATTRS ) )
	{
		m_tFileAccess.m_eBlob = tOther.m_tFileAccess.m_eBlob;
		m_dLoaded.BitSet ( (int)MutableName_e::ACCESS_BLOB_ATTRS );
	}
	if ( tOther.m_dLoaded.BitGet ( (int)MutableName_e::ACCESS_DOCLISTS ) )
	{
		m_tFileAccess.m_eDoclist = tOther.m_tFileAccess.m_eDoclist;
		m_dLoaded.BitSet ( (int)MutableName_e::ACCESS_DOCLISTS );
	}
	if ( tOther.m_dLoaded.BitGet ( (int)MutableName_e::ACCESS_HITLISTS ) )
	{
		m_tFileAccess.m_eHitlist = tOther.m_tFileAccess.m_eHitlist;
		m_dLoaded.BitSet ( (int)MutableName_e::ACCESS_HITLISTS );
	}
	if ( tOther.m_dLoaded.BitGet ( (int)MutableName_e::ACCESS_DICT ) )
	{
		m_tFileAccess.m_eDict = tOther.m_tFileAccess.m_eDict;
		m_dLoaded.BitSet ( (int)MutableName_e::ACCESS_DICT );
	}
	if ( tOther.m_dLoaded.BitGet ( (int)MutableName_e::ACCESS_COLUMNAR_ATTRS ) )
	{
		m_tFileAccess.m_eColumnar = tOther.m_tFileAccess.m_eColumnar;
		m_dLoaded.BitSet ( (int)MutableName_e::ACCESS_COLUMNAR_ATTRS );
	}
	if ( tOther.m_dLoaded.BitGet ( (int)MutableName_e::ACCESS_SECONDARY ) )
	{
		m_tFileAccess.m_eSecondary = tOther.m_tFileAccess.m_eSecondary;
		m_dLoaded.BitSet ( (int)MutableName_e::ACCESS_SECONDARY );
	}

	if ( tOther.m_dLoaded.BitGet ( (int)MutableName_e::READ_BUFFER_DOCS ) )
	{
		m_tFileAccess.m_iReadBufferDocList = tOther.m_tFileAccess.m_iReadBufferDocList;
		m_dLoaded.BitSet ( (int)MutableName_e::READ_BUFFER_DOCS );
	}
	if ( tOther.m_dLoaded.BitGet ( (int)MutableName_e::READ_BUFFER_HITS ) )
	{
		m_tFileAccess.m_iReadBufferHitList = tOther.m_tFileAccess.m_iReadBufferHitList;
		m_dLoaded.BitSet ( (int)MutableName_e::READ_BUFFER_HITS );
	}
	if ( tOther.m_dLoaded.BitGet ( (int)MutableName_e::OPTIMIZE_CUTOFF ) )
	{
		m_iOptimizeCutoff = tOther.m_iOptimizeCutoff;
		m_iOptimizeCutoffKNN = tOther.m_iOptimizeCutoffKNN;
		m_dLoaded.BitSet ( (int)MutableName_e::OPTIMIZE_CUTOFF );
	}

	if ( tOther.m_dLoaded.BitGet ( (int)MutableName_e::GLOBAL_IDF ) )
	{
		m_sGlobalIDFPath = tOther.m_sGlobalIDFPath;
		m_dLoaded.BitSet ( (int)MutableName_e::GLOBAL_IDF );
	}

	if ( tOther.m_dLoaded.BitGet ( (int)MutableName_e::DISKCHUNK_FLUSH_WRITE_TIMEOUT ) )
	{
		m_iFlushWrite = tOther.m_iFlushWrite;
		m_dLoaded.BitSet ( (int)MutableName_e::DISKCHUNK_FLUSH_WRITE_TIMEOUT );
	}
	if ( tOther.m_dLoaded.BitGet ( (int)MutableName_e::DISKCHUNK_FLUSH_SEARCH_TIMEOUT ) )
	{
		m_iFlushSearch = tOther.m_iFlushSearch;
		m_dLoaded.BitSet ( (int)MutableName_e::DISKCHUNK_FLUSH_SEARCH_TIMEOUT );
	}
}

MutableIndexSettings_c & MutableIndexSettings_c::GetDefaults ()
{
	static MutableIndexSettings_c tMutableDefaults;
	return tMutableDefaults;
}

static bool FormatCond ( const MutableIndexSettings_c * pOpt, MutableName_e eName, bool bNotEq )
{
	assert ( pOpt );
	const bool bNeedSave = pOpt->NeedSave();
	return ( ( bNeedSave && pOpt->IsSet ( eName ) ) || ( !bNeedSave && bNotEq ) );
}

template <typename T>
void FormatSetting ( const MutableIndexSettings_c * pOpt, SettingsFormatter_c & tOut, MutableName_e eName, const T & tVal, bool bNotEq )
{
	tOut.Add ( GetMutableName ( eName ), tVal, FormatCond ( pOpt, eName, bNotEq ) );
}

void MutableIndexSettings_c::Format ( SettingsFormatter_c & tOut, FilenameBuilder_i * ) const
{
	const MutableIndexSettings_c & tDefaults = GetDefaults ();

	FormatSetting ( this, tOut, MutableName_e::EXPAND_KEYWORDS, GetExpandKwName ( m_iExpandKeywords ), m_iExpandKeywords!=tDefaults.m_iExpandKeywords );
	FormatSetting ( this, tOut, MutableName_e::RT_MEM_LIMIT, m_iMemLimit, m_iMemLimit!=tDefaults.m_iMemLimit );
	FormatSetting ( this, tOut, MutableName_e::PREOPEN, m_bPreopen, m_bPreopen!=tDefaults.m_bPreopen );
	FormatSetting ( this, tOut, MutableName_e::RANKER, m_sRanker, IsSet ( MutableName_e::RANKER ) );
	FormatSetting ( this, tOut, MutableName_e::BOOLEAN_MODE, m_tQueryExecutionSettings.m_bDefaultBoolOr ? "or" : "and", IsSet ( MutableName_e::BOOLEAN_MODE ) );

	FormatSetting ( this, tOut, MutableName_e::ACCESS_PLAIN_ATTRS, FileAccessName ( m_tFileAccess.m_eAttr ), m_tFileAccess.m_eAttr!=tDefaults.m_tFileAccess.m_eAttr );
	FormatSetting ( this, tOut, MutableName_e::ACCESS_BLOB_ATTRS, FileAccessName ( m_tFileAccess.m_eBlob ), m_tFileAccess.m_eBlob!=tDefaults.m_tFileAccess.m_eBlob );
	FormatSetting ( this, tOut, MutableName_e::ACCESS_DOCLISTS, FileAccessName ( m_tFileAccess.m_eDoclist ), m_tFileAccess.m_eDoclist!=tDefaults.m_tFileAccess.m_eDoclist );
	FormatSetting ( this, tOut, MutableName_e::ACCESS_HITLISTS, FileAccessName ( m_tFileAccess.m_eHitlist ), m_tFileAccess.m_eHitlist!=tDefaults.m_tFileAccess.m_eHitlist );
	FormatSetting ( this, tOut, MutableName_e::ACCESS_DICT, FileAccessName ( m_tFileAccess.m_eDict ), m_tFileAccess.m_eDict!=tDefaults.m_tFileAccess.m_eDict );
	FormatSetting ( this, tOut, MutableName_e::ACCESS_COLUMNAR_ATTRS, FileAccessName ( m_tFileAccess.m_eColumnar ), m_tFileAccess.m_eColumnar!=tDefaults.m_tFileAccess.m_eColumnar );
	FormatSetting ( this, tOut, MutableName_e::ACCESS_SECONDARY, FileAccessName ( m_tFileAccess.m_eSecondary ), m_tFileAccess.m_eSecondary!=tDefaults.m_tFileAccess.m_eSecondary );

	FormatSetting ( this, tOut, MutableName_e::READ_BUFFER_DOCS, m_tFileAccess.m_iReadBufferDocList, m_tFileAccess.m_iReadBufferDocList!=tDefaults.m_tFileAccess.m_iReadBufferDocList );
	FormatSetting ( this, tOut, MutableName_e::READ_BUFFER_HITS, m_tFileAccess.m_iReadBufferHitList, m_tFileAccess.m_iReadBufferHitList!=tDefaults.m_tFileAccess.m_iReadBufferHitList );

	FormatSetting ( this, tOut, MutableName_e::OPTIMIZE_CUTOFF, m_iOptimizeCutoff, IsSet ( MutableName_e::OPTIMIZE_CUTOFF ) );
	FormatSetting ( this, tOut, MutableName_e::GLOBAL_IDF, m_sGlobalIDFPath, IsSet ( MutableName_e::GLOBAL_IDF ) );
	FormatSetting ( this, tOut, MutableName_e::DISKCHUNK_FLUSH_WRITE_TIMEOUT, m_iFlushWrite, false );
	FormatSetting ( this, tOut, MutableName_e::DISKCHUNK_FLUSH_SEARCH_TIMEOUT, m_iFlushSearch, false );
}


void LoadIndexSettingsJson ( bson::Bson_c tNode, CSphIndexSettings & tSettings )
{
	using namespace bson;
	tSettings.SetMinPrefixLen ( (int)Int ( tNode.ChildByName ( "min_prefix_len" ) ) );
	tSettings.m_iMinInfixLen = (int)Int ( tNode.ChildByName ( "min_infix_len" ) );
	tSettings.m_iMaxSubstringLen = (int)Int ( tNode.ChildByName ( "max_substring_len" ) );
	tSettings.m_bHtmlStrip = Bool ( tNode.ChildByName ( "strip_html" ) );
	tSettings.m_sHtmlIndexAttrs = String ( tNode.ChildByName ( "html_index_attrs" ) );
	tSettings.m_sHtmlRemoveElements = String ( tNode.ChildByName ( "html_remove_elements" ) );
	tSettings.m_bIndexExactWords = Bool ( tNode.ChildByName ( "index_exact_words" ) );
	tSettings.m_eHitless = (ESphHitless)Int ( tNode.ChildByName ( "hitless" ), SPH_HITLESS_NONE );
	tSettings.m_eHitFormat = (ESphHitFormat)Int ( tNode.ChildByName ( "hit_format" ), SPH_HIT_FORMAT_PLAIN );
	tSettings.m_bIndexSP = Bool ( tNode.ChildByName ( "index_sp" ) );
	tSettings.m_sZones = String ( tNode.ChildByName ( "zones" ) );
	tSettings.m_iBoundaryStep = (int)Int ( tNode.ChildByName ( "boundary_step" ) );
	tSettings.m_iStopwordStep = (int)Int ( tNode.ChildByName ( "stopword_step" ), 1 );
	tSettings.m_iOvershortStep = (int)Int ( tNode.ChildByName ( "overshort_step" ), 1 );
	tSettings.m_iEmbeddedLimit = (int)Int ( tNode.ChildByName ( "embedded_limit" ) );
	tSettings.m_eBigramIndex = (ESphBigram)Int ( tNode.ChildByName ( "bigram_index" ), SPH_BIGRAM_NONE );
	tSettings.m_eBigramDelimiter = (BigramDelimiter_e)Int ( tNode.ChildByName ( "bigram_delimiter" ), (DWORD)BigramDelimiter_e::DEFAULT );
	tSettings.m_sBigramWords = String ( tNode.ChildByName ( "bigram_words" ) );
	tSettings.m_bIndexFieldLens = Bool ( tNode.ChildByName ( "index_field_lens" ) );
	tSettings.m_ePreprocessor = (Preprocessor_e)Int ( tNode.ChildByName ( "icu" ), (DWORD)Preprocessor_e::NONE  );
	tSettings.m_sIndexTokenFilter = String ( tNode.ChildByName ( "index_token_filter" ) );
	tSettings.m_tBlobUpdateSpace = Int ( tNode.ChildByName ( "blob_update_space" ) );
	tSettings.m_iSkiplistBlockSize = (int)Int ( tNode.ChildByName ( "skiplist_block_size" ), 32 );
	tSettings.m_sHitlessFiles = String ( tNode.ChildByName ( "hitless_files" ) );
	tSettings.m_eEngine = (AttrEngine_e)Int ( tNode.ChildByName ( "engine" ), (DWORD)AttrEngine_e::DEFAULT );
	tSettings.m_eDefaultEngine = (AttrEngine_e)Int ( tNode.ChildByName ( "engine_default" ), (DWORD)AttrEngine_e::ROWWISE );
	tSettings.m_eJiebaMode = (JiebaMode_e)Int ( tNode.ChildByName ( "jieba_mode" ), (DWORD)JiebaMode_e::DEFAULT );
	tSettings.m_bJiebaHMM = Bool ( tNode.ChildByName ( "jieba_hmm" ), true );
	tSettings.m_sJiebaUserDictPath = String ( tNode.ChildByName ( "jieba_user_dict_path" ) );
}


void LoadIndexSettings ( CSphIndexSettings & tSettings, CSphReader & tReader, DWORD uVersion )
{
	tSettings.SetMinPrefixLen ( tReader.GetDword() );
	tSettings.m_iMinInfixLen = tReader.GetDword ();
	tSettings.m_iMaxSubstringLen = tReader.GetDword();

	tSettings.m_bHtmlStrip = !!tReader.GetByte ();
	tSettings.m_sHtmlIndexAttrs = tReader.GetString ();
	tSettings.m_sHtmlRemoveElements = tReader.GetString ();

	tSettings.m_bIndexExactWords = !!tReader.GetByte ();
	tSettings.m_eHitless = (ESphHitless)tReader.GetDword();

	tSettings.m_eHitFormat = (ESphHitFormat)tReader.GetDword();
	tSettings.m_bIndexSP = !!tReader.GetByte();

	tSettings.m_sZones = tReader.GetString();

	tSettings.m_iBoundaryStep = (int)tReader.GetDword();
	tSettings.m_iStopwordStep = (int)tReader.GetDword();

	tSettings.m_iOvershortStep = (int)tReader.GetDword();
	tSettings.m_iEmbeddedLimit = (int)tReader.GetDword();

	tSettings.m_eBigramIndex = (ESphBigram)tReader.GetByte();
	if ( uVersion>=69 )
		tSettings.m_eBigramDelimiter = (BigramDelimiter_e)tReader.GetByte();
	else
		tSettings.m_eBigramDelimiter = BigramDelimiter_e::DEFAULT;
	tSettings.m_sBigramWords = tReader.GetString();

	tSettings.m_bIndexFieldLens = ( tReader.GetByte()!=0 );

	tSettings.m_ePreprocessor = tReader.GetByte()==1 ? Preprocessor_e::ICU : Preprocessor_e::NONE;
	tReader.GetString(); // was: RLP context

	tSettings.m_sIndexTokenFilter = tReader.GetString();
	tSettings.m_tBlobUpdateSpace = tReader.GetOffset();

	if ( uVersion<56 )
		tSettings.m_iSkiplistBlockSize = 128;
	else
		tSettings.m_iSkiplistBlockSize = (int)tReader.GetDword();

	if ( uVersion>=60 )
		tSettings.m_sHitlessFiles = tReader.GetString();

	if ( uVersion>=63 )
		tSettings.m_eEngine = (AttrEngine_e)tReader.GetDword();

	if ( uVersion>=67 )
	{
		tSettings.m_eJiebaMode = (JiebaMode_e)tReader.GetDword();
		tSettings.m_bJiebaHMM = !!tReader.GetByte();
	}
}


void SaveIndexSettings ( Writer_i & tWriter, const CSphIndexSettings & tSettings )
{
	tWriter.PutDword ( tSettings.RawMinPrefixLen() );
	tWriter.PutDword ( tSettings.m_iMinInfixLen );
	tWriter.PutDword ( tSettings.m_iMaxSubstringLen );
	tWriter.PutByte ( tSettings.m_bHtmlStrip ? 1 : 0 );
	tWriter.PutString ( tSettings.m_sHtmlIndexAttrs.cstr () );
	tWriter.PutString ( tSettings.m_sHtmlRemoveElements.cstr () );
	tWriter.PutByte ( tSettings.m_bIndexExactWords ? 1 : 0 );
	tWriter.PutDword ( tSettings.m_eHitless );
	tWriter.PutDword ( tSettings.m_eHitFormat );
	tWriter.PutByte ( tSettings.m_bIndexSP );
	tWriter.PutString ( tSettings.m_sZones );
	tWriter.PutDword ( tSettings.m_iBoundaryStep );
	tWriter.PutDword ( tSettings.m_iStopwordStep );
	tWriter.PutDword ( tSettings.m_iOvershortStep );
	tWriter.PutDword ( tSettings.m_iEmbeddedLimit );
	tWriter.PutByte ( tSettings.m_eBigramIndex );
	tWriter.PutByte ( (BYTE)tSettings.m_eBigramDelimiter );
	tWriter.PutString ( tSettings.m_sBigramWords );
	tWriter.PutByte ( tSettings.m_bIndexFieldLens );
	tWriter.PutByte ( tSettings.m_ePreprocessor==Preprocessor_e::ICU ? 1 : 0 );
	tWriter.PutString("");	// was: RLP context
	tWriter.PutString ( tSettings.m_sIndexTokenFilter );
	tWriter.PutOffset ( tSettings.m_tBlobUpdateSpace );
	tWriter.PutDword ( tSettings.m_iSkiplistBlockSize );
	tWriter.PutString ( tSettings.m_sHitlessFiles );
	tWriter.PutDword ( (DWORD)tSettings.m_eEngine );
	tWriter.PutDword ( (DWORD)tSettings.m_eJiebaMode );
	tWriter.PutByte ( tSettings.m_bJiebaHMM ? 1 : 0 );
	tWriter.PutString ( tSettings.m_sJiebaUserDictPath );
}


void operator << ( JsonEscapedBuilder & tOut, const CSphIndexSettings & tSettings )
{
	auto _ = tOut.ObjectW();
	tOut.NamedValNonDefault ( "min_prefix_len", tSettings.RawMinPrefixLen() );
	tOut.NamedValNonDefault ( "min_infix_len", tSettings.m_iMinInfixLen );
	tOut.NamedValNonDefault ( "max_substring_len", tSettings.m_iMaxSubstringLen );
	tOut.NamedValNonDefault ( "strip_html", tSettings.m_bHtmlStrip, false );
	tOut.NamedStringNonEmpty ( "html_index_attrs", tSettings.m_sHtmlIndexAttrs );
	tOut.NamedStringNonEmpty ( "html_remove_elements", tSettings.m_sHtmlRemoveElements );
	tOut.NamedValNonDefault ( "index_exact_words", tSettings.m_bIndexExactWords, false );
	tOut.NamedValNonDefault ( "hitless", tSettings.m_eHitless, SPH_HITLESS_NONE );
	tOut.NamedValNonDefault ( "hit_format", tSettings.m_eHitFormat, SPH_HIT_FORMAT_PLAIN );
	tOut.NamedValNonDefault ( "index_sp", tSettings.m_bIndexSP, false );
	tOut.NamedStringNonEmpty ( "zones", tSettings.m_sZones );
	tOut.NamedValNonDefault ( "boundary_step", tSettings.m_iBoundaryStep );
	tOut.NamedValNonDefault ( "stopword_step", tSettings.m_iStopwordStep, 1 );
	tOut.NamedValNonDefault ( "overshort_step", tSettings.m_iOvershortStep, 1 );
	tOut.NamedValNonDefault ( "embedded_limit", tSettings.m_iEmbeddedLimit );
	tOut.NamedValNonDefault ( "bigram_index", tSettings.m_eBigramIndex, SPH_BIGRAM_NONE );
	tOut.NamedValNonDefault ( "bigram_delimiter", (DWORD)tSettings.m_eBigramDelimiter, (DWORD)BigramDelimiter_e::DEFAULT );
	tOut.NamedStringNonEmpty ( "bigram_words", tSettings.m_sBigramWords );
	tOut.NamedValNonDefault ( "index_field_lens", tSettings.m_bIndexFieldLens, false );
	tOut.NamedValNonDefault ( "icu", (DWORD)tSettings.m_ePreprocessor, (DWORD)Preprocessor_e::NONE );
	tOut.NamedStringNonEmpty ( "index_token_filter", tSettings.m_sIndexTokenFilter );
	tOut.NamedValNonDefault ( "blob_update_space", tSettings.m_tBlobUpdateSpace );
	tOut.NamedValNonDefault ( "skiplist_block_size", tSettings.m_iSkiplistBlockSize, 32 );
	tOut.NamedStringNonEmpty ( "hitless_files", tSettings.m_sHitlessFiles );
	tOut.NamedValNonDefault ( "engine", (DWORD)tSettings.m_eEngine, (DWORD)AttrEngine_e::DEFAULT );
	tOut.NamedValNonDefault ( "engine_default", (DWORD)tSettings.m_eDefaultEngine, (DWORD)AttrEngine_e::ROWWISE );
	tOut.NamedValNonDefault ( "jieba_mode", (DWORD)tSettings.m_eJiebaMode, (DWORD)JiebaMode_e::DEFAULT );
	tOut.NamedValNonDefault ( "jieba_hmm", tSettings.m_bJiebaHMM, true );
	tOut.NamedStringNonEmpty ( "jieba_user_dict_path", tSettings.m_sJiebaUserDictPath );
}


void SaveMutableSettings ( const MutableIndexSettings_c & tSettings, const CSphString & sSettingsFile )
{
	CSphString sBuf;
	if ( !tSettings.Save ( sBuf ) ) // no need to save in case settings were set from config
		return;

	CSphString sError;
	CSphString sSettingsFileNew = SphSprintf ( "%s.new", sSettingsFile.cstr() );

	CSphWriterNonThrottled tWriter;
	if ( !tWriter.OpenFile ( sSettingsFileNew, sError ) )
		sphDie ( "failed to serialize mutable settings: %s", sError.cstr() ); // !COMMIT handle this gracefully

	tWriter.PutBytes ( sBuf.cstr(), sBuf.Length() );
	tWriter.CloseFile();

	if ( tWriter.IsError() )
	{
		sphWarning ( "%s", sError.cstr() );
		return;
	}

	// rename
	if ( sph::rename ( sSettingsFileNew.cstr(), sSettingsFile.cstr() ) )
		sphDie ( "failed to rename mutable settings(src=%s, dst=%s, errno=%d, error=%s)", sSettingsFileNew.cstr(), sSettingsFile.cstr(), errno, strerrorm(errno) ); // !COMMIT handle this gracefully
}


AttrEngine_e CombineEngines ( AttrEngine_e eIndexEngine, AttrEngine_e eAttrEngine )
{
	AttrEngine_e eEngine = eIndexEngine;
	if ( eAttrEngine!=AttrEngine_e::DEFAULT )
		eEngine = eAttrEngine;

	return eEngine;
}


void SetDefaultAttrEngine ( AttrEngine_e eEngine )
{
	g_eAttrEngine = eEngine;
}


AttrEngine_e GetDefaultAttrEngine()
{
	return g_eAttrEngine;
}

static void ParseListVals ( const CSphString & sVal, StringBuilder_c & sRes, CSphString & sError )
{
	if ( sVal.IsEmpty() )
		return;
	
	// fix sVal in place to unescape
	char * pWrite = const_cast<char*>( sVal.cstr() );
	const char * pRead = sVal.cstr();
	const char * pEnd = pRead + sVal.Length();
	
	while ( pRead<pEnd )
	{
		while ( pRead<pEnd && sphIsSpace ( *pRead ) )
			pRead++;
		
		if ( pRead>=pEnd )
			break;

		const char * pEntryStart = pWrite;
		
		while ( pRead<pEnd )
		{
			// escape sequence
			if ( *pRead=='\\' && ( pRead+1 )<pEnd )
			{
				char cNext = *( pRead+1 );
				if ( cNext==';' )
				{
					// unescape \; to ;
					pRead++;
					*pWrite++ = *pRead++;

				} else
				{
					*pWrite++ = *pRead++;
					*pWrite++ = *pRead++;
				}
				continue;
			}
			
			// check for ; separator
			if ( *pRead==';' )
			{
				pRead++;
				break;
			}
			
			*pWrite++ = *pRead++;
		}
		
		if ( pWrite>pEntryStart )
		{
			Str_t sEntry { pEntryStart, ( pWrite - pEntryStart ) };
			sRes << sEntry;
		}
	}
}

static void ProcessLine ( CSphVector<char> & dLine, bool bSplitLine, StringBuilder_c & sRes )
{
	if ( dLine.IsEmpty() )
		return;

	if ( bSplitLine )
	{
		const char * pLine = dLine.Begin();
		const char * pLineEnd = pLine + dLine.GetLength();
					
		while ( pLine<pLineEnd )
		{
			while ( pLine<pLineEnd && sphIsSpace ( *pLine ) )
				pLine++;
						
			if ( pLine>=pLineEnd )
				break;
						
			// new token
			const char * pTokenStart = pLine;
			while ( pLine < pLineEnd && !sphIsSpace ( *pLine ) )
				pLine++;
						
			Str_t sToken { pTokenStart, pLine - pTokenStart };
			if ( !IsEmpty ( sToken ) )
				sRes << sToken;
		}
	}
	else
	{
		sRes << Str_t { dLine.Begin(), dLine.GetLength() };
	}
				
	dLine.Resize ( 0 );
}

static void ParseFileContent ( CSphAutoreader & tReader, bool bSplitLine, StringBuilder_c & sRes )
{
	const int iReadBlock = 4 * 1024;
	CSphVector<char> dLine ( iReadBlock + 2 );
	dLine.Resize ( 0 );
	
	while ( true )
	{
		const BYTE * pData = nullptr;
		int iGot = tReader.GetBytesZerocopy ( &pData, iReadBlock );
		if ( iGot<=0 )
			break;
		
		const BYTE * s = pData;
		const BYTE * pEnd = pData + iGot;
		
		while ( s<pEnd )
		{
			if ( *s=='\n' || *s=='\r' )
			{
				ProcessLine ( dLine, bSplitLine, sRes );
				
				// skip newline
				s++;
				while ( s<pEnd && ( *s=='\n' || *s=='\r' ) )
					s++;

				continue;
			}
			
			// accumulate chars for whole line and escape separator chars
			if ( *s == ';' )
				dLine.Add ( '\\' );
			dLine.Add ( *s );
			s++;
		}
	}
	
	// tail line
	ProcessLine ( dLine, bSplitLine, sRes );
}

void FormatFileContent ( const CSphString & sFile, FilenameBuilder_i * pFilenameBuilder, bool bSplitLine, StringBuilder_c & sRes )
{
	CSphString sFilePath = FormatPath ( sFile, pFilenameBuilder );
	if ( sFilePath.IsEmpty() )
		return;
	
	CSphString sError;
	CSphAutoreader tRd;
	if ( !tRd.Open ( sFilePath, sError ) )
		return;
	
	ParseFileContent ( tRd, bSplitLine, sRes );
}

void FormatFileContent ( const VecTraits_T<CSphString> & dFiles, FilenameBuilder_i * pFilenameBuilder, bool bSplitLine, StringBuilder_c & sRes )
{
	for ( const auto & sFile : dFiles )
		FormatFileContent ( sFile, pFilenameBuilder, bSplitLine, sRes );
}

bool IndexSettingsContainer_c::CopyListFiles ( const ExtFiles_t & tExt, const CSphString & sDestPath, const char * sKeyName, int iSuffix, int & iFile, StringBuilder_c & sFilesOpt )
{
	assert ( tExt.m_bFilesSet && !tExt.m_sListVals.IsEmpty() );

	// _list values
	StringBuilder_c sContent ( "\n" );
	ParseListVals ( tExt.m_sListVals, sContent, m_sError );

	CSphString sDstFile = GetExternalName ( sDestPath, sKeyName, iSuffix, iFile );
	CSphWriter tWriter;
	if ( !tWriter.OpenFile ( sDstFile, m_sError ) )
		return false;

	tWriter.PutBytes ( sContent.cstr(), sContent.GetLength() );
	tWriter.CloseFile();

	if ( tWriter.IsError() )
		return false;

	m_dCleanupFiles.Add ( sDstFile );
	sFilesOpt << StripPath ( sDstFile ).cstr();

	return true;
}

bool BigramNeedsFreq ( ESphBigram eMode ) noexcept
{
	return eMode==SPH_BIGRAM_FIRSTFREQ || eMode==SPH_BIGRAM_BOTHFREQ;
}

bool BigramHasDigit ( const BYTE * pWord, int iLen ) noexcept
{
	assert ( iLen>=0 );
	for ( int i=0; i<iLen; ++i )
		if ( pWord[i]>='0' && pWord[i]<='9' )
			return true;

	return false;
}

bool BigramIsDigitsOnly ( const BYTE * pWord, int iLen ) noexcept
{
	assert ( iLen>=0 );
	if ( !iLen )
		return false;

	for ( int i=0; i<iLen; ++i )
		if ( pWord[i]<'0' || pWord[i]>'9' )
			return false;

	return true;
}

bool BigramIsSecondDigit ( ESphBigram eMode, const BYTE * pSecond, int iLen ) noexcept
{
	switch ( eMode )
	{
	case SPH_BIGRAM_SECONDNUMERIC:
		return BigramIsDigitsOnly ( pSecond, iLen );

	case SPH_BIGRAM_SECONDHASDIGIT:
		return BigramHasDigit ( pSecond, iLen );

	default:
		return false;
	}
}
