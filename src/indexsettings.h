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

#ifndef _indexsettings_
#define _indexsettings_

#include "sphinxstd.h"
#include "sphinxutils.h"
#include "fileutils.h"
#include "sphinxexpr.h"
#include "columnarlib.h"
#include "sphinxdefs.h"
#include "schema/columninfo.h"

inline int64_t cast2signed ( SphWordID_t tVal )
{
	return *(int64_t*)&tVal;
}

class CSphWriter;
class CSphReader;
class FilenameBuilder_i;
class ISphSchema;

struct StoredQueryExecutionSettings_t
{
	ESphRankMode	m_eRanker = SPH_RANK_DEFAULT;
	CSphString		m_sRankerExpr;
	CSphString		m_sUDRanker;
	CSphString		m_sUDRankerOpts;
	bool			m_bDefaultBoolOr = false;

	void SetRanker ( const StoredQueryExecutionSettings_t & tOther )
	{
		m_eRanker = tOther.m_eRanker;
		m_sRankerExpr = tOther.m_sRankerExpr;
		m_sUDRanker = tOther.m_sUDRanker;
		m_sUDRankerOpts = tOther.m_sUDRankerOpts;
	}
};

enum
{
	// where was TOKENIZER_SBCS=1 once
	TOKENIZER_UTF8 = 2,
	TOKENIZER_NGRAM = 3
};


struct CSphEmbeddedFiles
{
	bool						m_bEmbeddedSynonyms = false;
	bool						m_bEmbeddedStopwords = false;
	bool						m_bEmbeddedWordforms = false;
	CSphSavedFile				m_tSynonymFile;
	StrVec_t					m_dSynonyms;
	CSphVector<CSphSavedFile>	m_dStopwordFiles;
	CSphVector<SphWordID_t>		m_dStopwords;
	StrVec_t					m_dWordforms;
	CSphVector<CSphSavedFile>	m_dWordformFiles;

	void						Reset();
};


class SettingsFormatter_c;
struct SettingsFormatterState_t;
namespace bson { class Bson_c; }

class SettingsWriter_c
{
public:
	virtual			~SettingsWriter_c() = default;

	virtual void	DumpReadable ( SettingsFormatterState_t & tState, const CSphEmbeddedFiles & tEmbeddedFiles, FilenameBuilder_i * pFilenameBuilder ) const;
	virtual void	Format ( SettingsFormatter_c & tOut, FilenameBuilder_i * pFilenameBuilder ) const = 0;
};


class CSphTokenizerSettings : public SettingsWriter_c
{
public:
	int				m_iType { TOKENIZER_UTF8 };
	CSphString		m_sCaseFolding;
	int				m_iMinWordLen = 1;
	CSphString		m_sSynonymsFile;
	CSphString		m_sBoundary;
	CSphString		m_sIgnoreChars;
	int				m_iNgramLen = 0;
	CSphString		m_sNgramChars;
	CSphString		m_sBlendChars;
	CSphString		m_sBlendMode;

	void			Setup ( const CSphConfigSection & hIndex, CSphString & sWarning );
	bool			Load ( const FilenameBuilder_i * pFilenameBuilder, CSphReader & tReader, CSphEmbeddedFiles & tEmbeddedFiles, CSphString & sWarning );
	bool			Load ( const FilenameBuilder_i* pFilenameBuilder, const bson::Bson_c& tNode, CSphEmbeddedFiles& tEmbeddedFiles, CSphString& sWarning );

	void			DumpReadable ( SettingsFormatterState_t & tState, const CSphEmbeddedFiles & tEmbeddedFiles, FilenameBuilder_i * pFilenameBuilder ) const override;
	void			Format ( SettingsFormatter_c & tOut, FilenameBuilder_i * pFilenameBuilder ) const override;
};


enum class DictFormat_e
{
	CRC,
	KEYWORDS,
	KEYWORDS_V2
};

const char * DictFormatName ( DictFormat_e eFormat );
bool ParseDictFormat ( const CSphString & sValue, DictFormat_e & eFormat );
int GetMaxTokenBytes ( DictFormat_e eFormat );
constexpr int GetKeywordBufSize ( DictFormat_e eFormat )
{
	return eFormat==DictFormat_e::KEYWORDS_V2
		? SPH_V2_MAX_TOKEN_BYTES + CSphString::GetGap()
		: SPH_LEGACY_TOKEN_BYTES + CSphString::GetGap()*4;
}
constexpr int GetKeywordMaxStoredBytes ( DictFormat_e eFormat )
{
	return eFormat==DictFormat_e::KEYWORDS_V2
		? SPH_V2_MAX_TOKEN_BYTES
		: SPH_LEGACY_TOKEN_BYTES;
}

struct KeywordBuf_t : ISphNoncopyable
{
	BYTE				m_dBuf[GetKeywordBufSize ( DictFormat_e::KEYWORDS )];
	CSphFixedVector<BYTE> m_dBufV2 { 0 };

	explicit KeywordBuf_t ( DictFormat_e eDict = DictFormat_e::KEYWORDS )
	{
		Reset ( eDict );
	}

	void Reset ( DictFormat_e eDict )
	{
		m_dBufV2.Reset ( eDict==DictFormat_e::KEYWORDS_V2 ? GetKeywordBufSize ( DictFormat_e::KEYWORDS_V2 ) : 0 );
	}

	BYTE * Begin()
	{
		return m_dBufV2.GetLength() ? m_dBufV2.Begin() : m_dBuf;
	}

	int GetLength() const
	{
		return m_dBufV2.GetLength() ? m_dBufV2.GetLength() : (int)sizeof ( m_dBuf );
	}
};

bool ShouldBypassMorphology ( DictFormat_e eFormat, int iTokenBytes );

class CSphDictSettings : public SettingsWriter_c
{
public:
	CSphString		m_sMorphology;
	CSphString		m_sMorphFields;
	CSphString		m_sStopwords;
	StrVec_t		m_dWordforms;
	int				m_iMinStemmingLen = 1;
	DictFormat_e	m_eDictFormat = DictFormat_e::KEYWORDS;
	bool			m_bStopwordsUnstemmed = false;
	CSphString		m_sMorphFingerprint;		///< not used for creation; only for a check when loading

	void			SetDictFormat ( DictFormat_e eFormat ) { m_eDictFormat = eFormat; }
	DictFormat_e	GetDictFormat () const { return m_eDictFormat; }
	bool			IsCRC () const { return GetDictFormat()==DictFormat_e::CRC; }
	bool			IsKeywords () const { return GetDictFormat()==DictFormat_e::KEYWORDS; }
	bool			IsKeywordsV2 () const { return GetDictFormat()==DictFormat_e::KEYWORDS_V2; }
	bool			IsWordDict () const { return GetDictFormat()!=DictFormat_e::CRC; }
	const char *	GetDictFormatName () const { return DictFormatName ( GetDictFormat() ); }

	void			Setup ( const CSphConfigSection & hIndex, FilenameBuilder_i * pFilenameBuilder, CSphString & sWarning );
	void			Load ( CSphReader & tReader, CSphEmbeddedFiles & tEmbeddedFiles, FilenameBuilder_i * pFilenameBuilder, CSphString & sWarning );
	void			Load ( const bson::Bson_c & tNode, CSphEmbeddedFiles& tEmbeddedFiles, FilenameBuilder_i * pFilenameBuilder, CSphString & sWarning );

	void			DumpReadable ( SettingsFormatterState_t & tState, const CSphEmbeddedFiles & tEmbeddedFiles, FilenameBuilder_i * pFilenameBuilder ) const override;
	void			Format ( SettingsFormatter_c & tOut, FilenameBuilder_i * pFilenameBuilder ) const override;
};

class Writer_i;
class CSphFieldFilterSettings : public SettingsWriter_c
{
public:
	StrVec_t		m_dRegexps;

	bool			Setup  ( const CSphConfigSection & hIndex, CSphString & sWarning );
	void			Load ( CSphReader & tReader );
	void			Save ( Writer_i & tWriter ) const;
	void			Format ( SettingsFormatter_c & tOut, FilenameBuilder_i * pFilenameBuilder ) const override;
};


struct KillListTarget_t
{
	enum
	{
		USE_KLIST	= 1 << 0,
		USE_DOCIDS	= 1 << 1
	};

	CSphString		m_sIndex;
	DWORD			m_uFlags {USE_KLIST|USE_DOCIDS};

	CSphString		Format() const;
};


class KillListTargets_c : public SettingsWriter_c
{
public:
	CSphVector<KillListTarget_t>	m_dTargets;

	bool			Parse ( const CSphString & sTargets, const char * szIndexName, CSphString & sError );
	void			Format ( SettingsFormatter_c & tOut, FilenameBuilder_i * pFilenameBuilder ) const override;
};


/// indexing-related source settings
/// NOTE, newly added fields should be synced with CSphSource::Setup()
class CSphSourceSettings
{
public:
	int		m_iMinInfixLen = 0;			///< min indexable infix length (0 means don't index infixes)
	int		m_iMaxSubstringLen = 0;		///< max indexable infix and prefix (0 means don't limit infixes and prefixes)
	int		m_iBoundaryStep = 0;		///< additional boundary word position increment
	bool	m_bIndexExactWords = false;	///< exact (non-stemmed) word indexing flag
	int		m_iOvershortStep = 1;		///< position step on overshort token (default is 1)
	int		m_iStopwordStep = 1;		///< position step on stopword token (default is 1)
	bool	m_bIndexSP = false;			///< whether to index sentence and paragraph delimiters
	bool	m_bIndexFieldLens = false;	///< whether to index field lengths

	StrVec_t m_dPrefixFields;		///< list of prefix fields
	StrVec_t m_dInfixFields;		///< list of infix fields
	StrVec_t m_dStoredFields;		///< list of stored fields
	StrVec_t m_dStoredOnlyFields;	///< list of "fields" that are stored but not indexed

	AttrEngine_e m_eEngine = AttrEngine_e::DEFAULT;	///< attribute storage engine
	AttrEngine_e m_eDefaultEngine = AttrEngine_e::ROWWISE; ///< default storage engine set by daemon

	StrVec_t m_dColumnarAttrs;			///< list of attributes to be placed in columnar store
	StrVec_t m_dColumnarNonStoredAttrs;	///< list of columnar attributes that should be not added to document storage
	StrVec_t m_dRowwiseAttrs;			///< list of attributes to NOT be placed in columnar store
	StrVec_t m_dColumnarStringsNoHash;	///< list of columnar string attributes that don't need pregenerated hashes

	StrVec_t m_dJsonSIAttrs;			///< list of JSON attributes that need secondary indexes generated

	CSphVector<NamedKNNSettings_t> m_dKNN;		///< knn index settings

	ESphWordpart GetWordpart ( const char * sField, bool bWordDict );
	int GetMinPrefixLen ( bool bWordDict ) const;
	void SetMinPrefixLen ( int iMinPrefixLen );
	int RawMinPrefixLen () const;

private:
	int		m_iMinPrefixLen = 0;		///< min indexable prefix (0 means don't index prefixes)
};


enum class Preprocessor_e
{
	NONE,			///< no preprocessor
	ICU,			///< ICU chinese preprocessor
	JIEBA			///< Jieba chinese preprocessor
};


enum class Compression_e
{
	NONE,
	LZ4,
	LZ4HC
};


CSphString CompressionToStr ( Compression_e eComp );


const DWORD DEFAULT_DOCSTORE_BLOCK = 16384;
const int DEFAULT_COMPRESSION_LEVEL = 9;

struct DocstoreSettings_t : public SettingsWriter_c
{
	Compression_e	m_eCompression		= Compression_e::LZ4;
	int				m_iCompressionLevel	= DEFAULT_COMPRESSION_LEVEL;
	DWORD			m_uBlockSize		= DEFAULT_DOCSTORE_BLOCK;

	void			Format ( SettingsFormatter_c & tOut, FilenameBuilder_i * pFilenameBuilder ) const override;
};


enum ESphHitless
{
	SPH_HITLESS_NONE		= 0,	///< all hits are present
	SPH_HITLESS_SOME		= 1,	///< some of the hits might be omitted (check the flag bit)
	SPH_HITLESS_ALL			= 2		///< no hits in this index
};


enum ESphHitFormat
{
	SPH_HIT_FORMAT_PLAIN	= 0,	///< all hits are stored in hitlist
	SPH_HIT_FORMAT_INLINE	= 1		///< hits can be split and inlined into doclist (aka 9-23)
};


enum ESphBigram : BYTE
{
	SPH_BIGRAM_NONE			= 0,	///< no bigrams
	SPH_BIGRAM_ALL			= 1,	///< index all word pairs
	SPH_BIGRAM_FIRSTFREQ	= 2,	///< only index pairs where one of the words is in a frequent words list
	SPH_BIGRAM_BOTHFREQ		= 3,	///< only index pairs where both words are in a frequent words list
	SPH_BIGRAM_SECONDNUMERIC = 4,	///< only index pairs where second token contains ASCII digits only
	SPH_BIGRAM_SECONDHASDIGIT = 5	///< only index pairs where second token contains at least one ASCII digit
};

bool BigramNeedsFreq ( ESphBigram eMode ) noexcept;
bool BigramHasDigit ( const BYTE * pWord, int iLen ) noexcept;
bool BigramIsDigitsOnly ( const BYTE * pWord, int iLen ) noexcept;
bool BigramIsSecondDigit ( ESphBigram eMode, const BYTE * pSecond, int iLen ) noexcept;

enum class BigramDelimiter_e : BYTE
{
	NONE = 0,		///< store concatenated bigram only
	DELIMITED,	///< store internal delimited bigram only
	BOTH,		///< store both internal and concatenated bigrams

	DEFAULT = DELIMITED
};

enum class JiebaMode_e
{
	NONE,
	ACCURATE,
	FULL,
	SEARCH,

	DEFAULT = ACCURATE
};

class CSphIndexSettings : public CSphSourceSettings, public DocstoreSettings_t
{
public:
	ESphHitFormat	m_eHitFormat = SPH_HIT_FORMAT_PLAIN;
	bool			m_bHtmlStrip = false;
	CSphString		m_sHtmlIndexAttrs;
	CSphString		m_sHtmlRemoveElements;
	CSphString		m_sZones;
	ESphHitless		m_eHitless = SPH_HITLESS_NONE;
	CSphString		m_sHitlessFiles;
	int				m_iEmbeddedLimit = 0;
	SphOffset_t		m_tBlobUpdateSpace {0};
	int				m_iSkiplistBlockSize {32};

	KillListTargets_c m_tKlistTargets;	///< list of indexes to apply killlist to

	ESphBigram		m_eBigramIndex = SPH_BIGRAM_NONE;
	BigramDelimiter_e m_eBigramDelimiter = BigramDelimiter_e::DEFAULT;
	CSphString		m_sBigramWords;
	StrVec_t		m_dBigramWords;

	DWORD			m_uAotFilterMask = 0;			///< lemmatize_XX_all forces us to transform queries on the index level too
	Preprocessor_e	m_ePreprocessor = Preprocessor_e::NONE;
	JiebaMode_e		m_eJiebaMode = JiebaMode_e::DEFAULT;
	bool			m_bJiebaHMM = true;
	CSphString		m_sJiebaUserDictPath;

	CSphString		m_sIndexTokenFilter;	///< indexing time token filter spec string (pretty useless for disk, vital for RT)
	bool 			m_bBinlog = true;

	bool			Setup ( const CSphConfigSection & hIndex, const char * szIndexName, CSphString & sWarning, CSphString & sError );
	void			Format ( SettingsFormatter_c & tOut, FilenameBuilder_i * pFilenameBuilder ) const override;

private:
	void			ParseStoredFields ( const CSphConfigSection & hIndex );
	bool			ParseColumnarSettings ( const CSphConfigSection & hIndex, CSphString & sError );
	bool			ParseKNNSettings ( const CSphConfigSection & hIndex, CSphString & sError );
	bool			ParseSISettings ( const CSphConfigSection & hIndex, CSphString & sError );
	bool			ParseDocstoreSettings ( const CSphConfigSection & hIndex, CSphString & sWarning, CSphString & sError );
	bool			ParseCJKSegmentation ( const CSphConfigSection & hIndex, const StrVec_t & dMorphs, CSphString & sWarning, CSphString & sError );
};


enum class FileAccess_e
{
	FILE,
	MMAP,
	MMAP_PREREAD,
	MLOCK,
	UNKNOWN
};

enum class MutableName_e
{
	EXPAND_KEYWORDS,
	RT_MEM_LIMIT,
	PREOPEN,
	RANKER,
	BOOLEAN_MODE,
	ACCESS_PLAIN_ATTRS,
	ACCESS_BLOB_ATTRS,
	ACCESS_DOCLISTS,
	ACCESS_HITLISTS,
	ACCESS_DICT,
	ACCESS_COLUMNAR_ATTRS,
	ACCESS_SECONDARY,
	READ_BUFFER_DOCS,
	READ_BUFFER_HITS,
	OPTIMIZE_CUTOFF,
	GLOBAL_IDF,
	DISKCHUNK_FLUSH_WRITE_TIMEOUT,
	DISKCHUNK_FLUSH_SEARCH_TIMEOUT,

	TOTAL
};

const int DEFAULT_READ_BUFFER = 256*1024;
const int DEFAULT_READ_UNHINTED = 32768;

struct FileAccessSettings_t : public SettingsWriter_c
{
	FileAccess_e	m_eAttr = FileAccess_e::MMAP_PREREAD;
	FileAccess_e	m_eBlob = FileAccess_e::MMAP_PREREAD;
	FileAccess_e	m_eDoclist = FileAccess_e::MMAP;
	FileAccess_e	m_eHitlist = FileAccess_e::MMAP;
	FileAccess_e	m_eDict = FileAccess_e::MMAP_PREREAD;
	FileAccess_e	m_eColumnar = FileAccess_e::MMAP;
	FileAccess_e	m_eSecondary = FileAccess_e::FILE;
	int				m_iReadBufferDocList = DEFAULT_READ_BUFFER;
	int				m_iReadBufferHitList = DEFAULT_READ_BUFFER;

	bool operator== ( const FileAccessSettings_t & tOther ) const;
	bool operator!= ( const FileAccessSettings_t & tOther ) const;

	void			Format ( SettingsFormatter_c & tOut, FilenameBuilder_i * pFilenameBuilder ) const override;
};

class MutableIndexSettings_c : public SettingsWriter_c
{
public:
	int			m_iExpandKeywords;
	int64_t		m_iMemLimit;
	bool		m_bPreopen = false;
	CSphString	m_sRanker; ///< persisted user-visible value for SHOW CREATE/SETTINGS and sidecar save
	StoredQueryExecutionSettings_t m_tQueryExecutionSettings; ///< prepared table-owned execution defaults
	FileAccessSettings_t m_tFileAccess;
	int			m_iOptimizeCutoff;
	int			m_iOptimizeCutoffKNN;
	CSphString	m_sGlobalIDFPath;
	// flush check periods, in seconds
	int			m_iFlushWrite;
	int			m_iFlushSearch;
	
	MutableIndexSettings_c();

	static MutableIndexSettings_c & GetDefaults();

	bool Load ( const char * sFileName, const char * sIndexName );
	bool Load ( const CSphConfigSection & hIndex, bool bNeedSave, StrVec_t * pWarnings, CSphString & sError );
	bool Save ( CSphString & sBuf ) const;

	bool NeedSave() const { return m_bNeedSave; }
	bool HasSettings() const { return ( m_dLoaded.BitCount()>0 || m_dRemoved.BitCount()>0 ); }
	bool IsSet ( MutableName_e eOpt ) const { return ( HasSettings() && m_dLoaded.BitGet ( (int)eOpt ) ); }

	void Format ( SettingsFormatter_c & tOut, FilenameBuilder_i * ) const override;

	void Combine ( const MutableIndexSettings_c & tOther );

private:
	bool		SetStoredRanker ( const CSphString & sRanker, CSphString & sError );
	bool		SetStoredBooleanMode ( const CSphString & sValue, CSphString & sError );
	CSphBitvec	m_dLoaded;
	CSphBitvec	m_dRemoved;
	bool		m_bNeedSave = false;
};

struct RtTypedAttr_t
{
	ESphAttr		m_eType;
	const char *	m_szName;
};


int						GetNumRtTypes();
const RtTypedAttr_t &	GetRtType ( int iType );

const char *			sphGetUuidDocidName();
bool					sphHasUuidDocid ( const ISphSchema & tSchema );
bool					sphPrepareUuidDocid ( const char * szUuid, CSphString & sNormalizedUuid, CSphString & sError );
bool					sphIsNormalizedUuidDocid ( Str_t tUuid );

bool					StrToAttrEngine ( AttrEngine_e & eEngine, AttrEngine_e eDefault, const CSphString & sValue, CSphString & sError );

struct CreateTableAttr_t
{
	CSphColumnInfo			m_tAttr;
	bool					m_bFastFetch = true;
	bool					m_bStringHash = true;
	bool					m_bIndexed = false;
	bool					m_bKNN = false;
	bool					m_bKNNFromSet = false;
	knn::IndexSettings_t	m_tKNN;
	knn::ModelSettings_t	m_tKNNModel;
	CSphString				m_sKNNFrom;
	knn::ChunkSettings_t	m_tKNNChunk;
};

struct NameValueStr_t
{
	CSphString m_sName;
	CSphString m_sValue;
};

struct CreateTableSettings_t
{
	CSphString						m_sLike;
	bool							m_bIfNotExists = false;
	bool							m_bNameQuoted = false;
	bool							m_bWithData = false;
	CSphVector<CreateTableAttr_t>	m_dAttrs;
	CSphVector<CSphColumnInfo>		m_dFields;
	CSphVector<NameValueStr_t>		m_dOpts;

	CreateTableAttr_t & AddAttr ( const CSphString & sName, ESphAttr eType )
	{
		CreateTableAttr_t & tAttr = m_dAttrs.Add();
		tAttr.m_tAttr.m_sName = sName;
		tAttr.m_tAttr.m_eAttrType = eType;
		return tAttr;
	}

	void AddField ( const CSphString & sName, DWORD uFlags = CSphColumnInfo::FIELD_INDEXED | CSphColumnInfo::FIELD_STORED )
	{
		CSphColumnInfo & tField = m_dFields.Add();
		tField.m_sName = sName;
		tField.m_uFieldFlags = uFlags;
	}
};

bool ExpandCreateTableProfiles ( CreateTableSettings_t & tCreateTable, CSphString & sError );

class MemoryReader_c;
class MemoryWriter_c;

/// the lists of external files which IndexSettingsContainer_i::Save writes after the entries
inline constexpr int EXT_FILE_SETS = 5;

class IndexSettingsContainer_i
{
public:
	virtual ~IndexSettingsContainer_i() {};

	virtual bool			Populate ( const CreateTableSettings_t & tCreateTable, bool bExtCopy ) = 0;
	virtual bool			Add ( const char * szName, const CSphString & sValue ) = 0;
	virtual bool			Add ( const CSphString & sName, const CSphString & sValue ) = 0;
	virtual CSphString		Get ( const CSphString & sName ) const =0 ;
	virtual CSphString		GetList ( const CSphString & sName ) const = 0;
	virtual bool			Contains ( const char * szName ) const = 0;
	virtual void			RemoveKeys ( const CSphString & sName ) = 0;
	virtual bool			AddOption ( const CSphString & sName, const CSphString & sValue, bool bExtCopy ) = 0;
	virtual bool			CheckPaths() = 0;
	virtual bool			CopyExternalFiles ( const CSphString & sIndexPath, int iSuffix ) = 0;
	virtual void			ResetCleanup() = 0;
	virtual void			Save ( MemoryWriter_c & tOut ) const = 0;	///< everything Populate() made, for another node
	virtual void			Load ( MemoryReader_c & tIn ) = 0;

	virtual const CSphConfigSection &	AsCfg() const = 0;
	virtual const CSphString &			GetError() const = 0;
};

IndexSettingsContainer_i * CreateIndexSettingsContainer ();
// a free name <path>/<key>_chunk<suffix>_<n>.txt for an external file of a table, n counted from iFile
CSphString GetExternalName ( const CSphString & sDestPath, const char * sKeyName, int iSuffix, int & iFile );

class ISphTokenizer;
class CSphDict;
class CSphIndex;
class Writer_i;

enum class ExtFilesFormat_e
{
	FILE,
	LIST
};

void		SaveTokenizerSettings ( Writer_i & tWriter, const TokenizerRefPtr_c& pTokenizer, int iEmbeddedLimit );
void		SaveDictionarySettings ( Writer_i & tWriter, const DictRefPtr_c& pDict, bool bForceWordDict, int iEmbeddedLimit );

void		DumpSettings ( StringBuilder_c & tBuf, const CSphIndex & tIndex, FilenameBuilder_i * pFilenameBuilder );
void		DumpSettings ( StringBuilder_c & tBuf, const CSphIndexSettings & tSettings, const CSphFieldFilterSettings & tFieldFilterSettings, const CSphTokenizerSettings & tTokenizerSettings, const CSphDictSettings & tDictSettings, const MutableIndexSettings_c & tMutableSettings, FilenameBuilder_i * pFilenameBuilder );
// the body of an index section for a standalone indexer: the settings of tIndex and the column storage of tSchema
void		DumpIndexCfg ( StringBuilder_c & tBuf, const CSphIndex & tIndex, const CSphSchema & tSchema, FilenameBuilder_i * pFilenameBuilder );
void		DumpReadable ( FILE * fp, const CSphIndex & tIndex, const CSphEmbeddedFiles & tEmbeddedFiles, FilenameBuilder_i * pFilenameBuilder );

/// try to set dictionary, tokenizer and misc settings for an index (if not already set)
bool		sphFixupIndexSettings ( CSphIndex * pIndex, const CSphConfigSection & hIndex, bool bStripFile, FilenameBuilder_i * pFilenameBuilder, StrVec_t & dWarnings, CSphString & sError );
CSphString	FormatCreateTableIdentifier ( const CSphString & sName, bool bQuoteAll = false );
CSphString	BuildCreateTable ( const CSphString & sName, const CSphIndex * pIndex, const CSphSchema & tSchema, ExtFilesFormat_e eExt );
CSphString	BuildCreateTable ( const CSphString & sName, const CSphSchema & tSchema, const CSphIndexSettings & tSettings, const CSphFieldFilterSettings & tFieldFilterSettings, const CSphTokenizerSettings & tTokenizerSettings, const CSphDictSettings & tDictSettings, const MutableIndexSettings_c & tMutableSettings, ExtFilesFormat_e eExt, FilenameBuilder_i * pFilenameBuilder );

// daemon-level callback
using CreateFilenameBuilder_fn = std::unique_ptr<FilenameBuilder_i> (*) ( const char * szIndex );
void		SetIndexFilenameBuilder ( CreateFilenameBuilder_fn pBuilder );
CreateFilenameBuilder_fn GetIndexFilenameBuilder();

const char * FileAccessName ( FileAccess_e eValue );
FileAccess_e ParseFileAccess ( CSphString sVal );

int			ParseKeywordExpansion ( const char * sValue );
void		SaveMutableSettings ( const MutableIndexSettings_c & tSettings, const CSphString & sSettingsFile );
FileAccess_e GetFileAccess (  const CSphConfigSection & hIndex, const char * sKey, bool bList, FileAccess_e eDefault );
FileAccess_e GetFileMmapAccess ( const CSphConfigSection & hIndex, const char * sKey, FileAccess_e eDefault );

// combine per-index and per-attribute engine settings
AttrEngine_e CombineEngines ( AttrEngine_e eIndexEngine, AttrEngine_e eAttrEngine );
class JsonEscapedBuilder;

void operator<< ( JsonEscapedBuilder& tOut, const CSphFieldFilterSettings& tFieldFilterSettings );
void operator<< ( JsonEscapedBuilder& tOut, const CSphIndexSettings& tIndexSettings );

void		SaveTokenizerSettings ( JsonEscapedBuilder& tOut, const TokenizerRefPtr_c& pTokenizer, int iEmbeddedLimit );
void		SaveDictionarySettings ( JsonEscapedBuilder& tOut, const DictRefPtr_c& pDict, bool bForceWordDict, int iEmbeddedLimit );

void		SetDefaultAttrEngine ( AttrEngine_e eEngine );
AttrEngine_e GetDefaultAttrEngine();

bool		ForceExactWords ( bool bWordDict, bool bHasMorphology, int iMinPrefixLen, int iMinInfixLen, bool bMorphFieldsEmpty );

void		LoadIndexSettingsJson ( bson::Bson_c tNode, CSphIndexSettings & tSettings );
void		operator << ( JsonEscapedBuilder & tOut, const CSphIndexSettings & tSettings );
void		LoadIndexSettings ( CSphIndexSettings & tSettings, CSphReader & tReader, DWORD uVersion );
void		SaveIndexSettings ( Writer_i & tWriter, const CSphIndexSettings & tSettings );

CSphString		FormatPath ( const CSphString & sFile, const FilenameBuilder_i * pFilenameBuilder );

#endif // _indexsettings_
