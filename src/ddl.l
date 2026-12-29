%{

#if _WIN32
#define YY_NO_UNISTD_H 1
#endif

#include "bisddl.h"

#ifdef __GNUC__
	#pragma GCC diagnostic push
	#pragma GCC diagnostic ignored "-Wsign-compare"
	#pragma GCC diagnostic ignored "-Wpragmas"
	#pragma GCC diagnostic ignored "-Wunneeded-internal-declaration"
#endif

#if _WIN32
#pragma warning(push,1)
#endif

// warning, lexer generator dependent!
// this macro relies on that in flex yytext points to the actual location in the buffer
#define YYSTOREBOUNDS \
	{ \
		lvalp->m_iStart = yytext - pParser->m_pBuf; \
		lvalp->m_iEnd = lvalp->m_iStart + yyleng; \
		pParser->m_pLastTokenStart = yytext; \
	}

%}

TABLE_IDENT			[a-zA-Z_\200-\377][a-zA-Z0-9_\200-\377]*
QUOTED_TABLE_IDENT	[0-9]*[a-zA-Z_\200-\377][a-zA-Z0-9_\200-\377]*
IDENT				[@a-zA-Z_\200-\377][a-zA-Z0-9_\200-\377]*
QUOTED_IDENT		[0-9]*[@a-zA-Z_\200-\377][a-zA-Z0-9_\200-\377]*



%option prefix="yy3"
%option noyywrap
%option nounput
%option reentrant
%option case-insensitive
%option batch
%option align

%x ccomment

%%

"/*"         		{ BEGIN(ccomment); }
<ccomment>.			{ }
<ccomment>"*/"		{ BEGIN(INITIAL); }

"ADD"				{ YYSTOREBOUNDS; return TOK_ADD; }
"ALTER"				{ YYSTOREBOUNDS; return TOK_ALTER; }
"AS"				{ YYSTOREBOUNDS; return TOK_AS; }
"AS"[ \t\n\r]+"SELECT"(.|\n)*	{ YYSTOREBOUNDS; return TOK_AS_SELECT; } // the SELECT is parsed later
"AT"				{ YYSTOREBOUNDS; return TOK_AT; }
"ATTRIBUTE"			{ YYSTOREBOUNDS; return TOK_ATTRIBUTE; }
"API_KEY"			{ YYSTOREBOUNDS; return TOK_API_KEY; }
"API_URL"			{ YYSTOREBOUNDS; return TOK_API_URL; }
"API_TIMEOUT"		{ YYSTOREBOUNDS; return TOK_API_TIMEOUT; }
"BIGINT"			{ YYSTOREBOUNDS; return TOK_BIGINT; }
"BIT"				{ YYSTOREBOUNDS; return TOK_BIT; }
"BOOL"				{ YYSTOREBOUNDS; return TOK_BOOL; }
"CACHE_PATH"		{ YYSTOREBOUNDS; return TOK_CACHE_PATH; }
"CHUNK_STRATEGY"	{ YYSTOREBOUNDS; return TOK_CHUNK_STRATEGY; }
"CLUSTER"			{ YYSTOREBOUNDS; return TOK_CLUSTER; }
"COLUMN"			{ YYSTOREBOUNDS; return TOK_COLUMN; }
"COLUMNAR"			{ YYSTOREBOUNDS; return TOK_COLUMNAR; }
"CREATE"			{ YYSTOREBOUNDS; return TOK_CREATE; }
"DROP"				{ YYSTOREBOUNDS; return TOK_DROP; }
"EMBEDDINGS"		{ YYSTOREBOUNDS; return TOK_EMBEDDINGS; }
"ENGINE"			{ YYSTOREBOUNDS; return TOK_ENGINE; }
"EXISTS"			{ YYSTOREBOUNDS; return TOK_EXISTS; }
"FAST_FETCH"		{ YYSTOREBOUNDS; return TOK_FAST_FETCH; }
"FLOAT"				{ YYSTOREBOUNDS; return TOK_FLOAT; }
"FLOAT_VECTOR"		{ YYSTOREBOUNDS; return TOK_FLOAT_VECTOR; }
"FLOAT_VECTOR_ARRAY"	{ YYSTOREBOUNDS; return TOK_FLOAT_VECTOR_ARRAY; }
"FROM"				{ YYSTOREBOUNDS; return TOK_FROM; }
"FUNCTION"			{ YYSTOREBOUNDS; return TOK_FUNCTION; }
"HASH"				{ YYSTOREBOUNDS; return TOK_HASH; }
"HNSW_EF_CONSTRUCTION" { YYSTOREBOUNDS; return TOK_HNSW_EF_CONSTRUCTION; }
"HNSW_M" 			{ YYSTOREBOUNDS; return TOK_HNSW_M; }
"HNSW_SIMILARITY" 	{ YYSTOREBOUNDS; return TOK_HNSW_SIMILARITY; }
"IMPORT"			{ YYSTOREBOUNDS; return TOK_IMPORT; }
"INDEXED"			{ YYSTOREBOUNDS; return TOK_INDEXED; }
"INTEGER"			{ YYSTOREBOUNDS; return TOK_INTEGER; }
"INT"				{ YYSTOREBOUNDS; return TOK_INT; }
"IF"				{ YYSTOREBOUNDS; return TOK_IF; }
"JOIN"				{ YYSTOREBOUNDS; return TOK_JOIN; }
"JSON"				{ YYSTOREBOUNDS; return TOK_JSON; }
"KILLLIST_TARGET"	{ YYSTOREBOUNDS; return TOK_KILLLIST_TARGET; }
"KNN"				{ YYSTOREBOUNDS; return TOK_KNN; }
"KNN_DIMS"			{ YYSTOREBOUNDS; return TOK_KNN_DIMS; }
"KNN_TYPE"			{ YYSTOREBOUNDS; return TOK_KNN_TYPE; }
"LIKE"				{ YYSTOREBOUNDS; return TOK_LIKE; }
"MATERIALIZED"		{ YYSTOREBOUNDS; return TOK_MATERIALIZED; }
"MV"				{ YYSTOREBOUNDS; return TOK_MV; }
"MVS"				{ YYSTOREBOUNDS; return TOK_MVS; }
"MAX_CHUNKS"		{ YYSTOREBOUNDS; return TOK_MAX_CHUNKS; }
"MAX_TOKENS"		{ YYSTOREBOUNDS; return TOK_MAX_TOKENS; }
"MODEL_NAME"		{ YYSTOREBOUNDS; return TOK_MODEL_NAME; }
"MAX_INPUT_TOKENS"	{ YYSTOREBOUNDS; return TOK_MAX_INPUT_TOKENS; }
"MODIFY"			{ YYSTOREBOUNDS; return TOK_MODIFY; }
"MODIFY"[ \t\n\r]+"COLUMN" { return TOK_MODIFY_COLUMN; }
"MULTI"				{ YYSTOREBOUNDS; return TOK_MULTI; }
"MVA"				{ YYSTOREBOUNDS; return TOK_MVA; }
"MULTI64"			{ YYSTOREBOUNDS; return TOK_MULTI64; }
"MVA64" 			{ YYSTOREBOUNDS; return TOK_MVA64; }
"NOT"				{ YYSTOREBOUNDS; return TOK_NOT; }
"OPTION"			{ YYSTOREBOUNDS; return TOK_OPTION; }
"OVERLAP_TOKENS"	{ YYSTOREBOUNDS; return TOK_OVERLAP_TOKENS; }
"PLUGIN"			{ YYSTOREBOUNDS; return TOK_PLUGIN; }
"QUANTIZATION"		{ YYSTOREBOUNDS; return TOK_QUANTIZATION; }
"REBUILD"			{ YYSTOREBOUNDS; return TOK_REBUILD; }
"RECONFIGURE"		{ YYSTOREBOUNDS; return TOK_RECONFIGURE; }
"RENAME"			{ YYSTOREBOUNDS; return TOK_RENAME; }
"RETURNS"			{ YYSTOREBOUNDS; return TOK_RETURNS; }
"RTINDEX"			{ YYSTOREBOUNDS; return TOK_RTINDEX; }
"SECONDARY"			{ YYSTOREBOUNDS; return TOK_SECONDARY; }
"SECONDARY_INDEX"	{ YYSTOREBOUNDS; return TOK_SECONDARY_INDEX; }
"SHOW"				{ YYSTOREBOUNDS; return TOK_SHOW; }
"SOURCE"			{ YYSTOREBOUNDS; pParser->m_bDoubleQuotes = true; return TOK_SOURCE; }
"SOURCES"			{ YYSTOREBOUNDS; return TOK_SOURCES; }
"SONAME"			{ YYSTOREBOUNDS; return TOK_SONAME; }
"STORED"			{ YYSTOREBOUNDS; return TOK_STORED; }
"STRING"			{ YYSTOREBOUNDS; return TOK_STRING; }
"TABLE"				{ YYSTOREBOUNDS; return TOK_TABLE; }
"TEXT"				{ YYSTOREBOUNDS; return TOK_TEXT; }
"TIMESTAMP"			{ YYSTOREBOUNDS; return TOK_TIMESTAMP; }
"TO"				{ YYSTOREBOUNDS; return TOK_TO; }
"VIEW"				{ YYSTOREBOUNDS; return TOK_VIEW; }
"VIEWS"				{ YYSTOREBOUNDS; return TOK_VIEWS; }
"TYPE"				{ YYSTOREBOUNDS; return TOK_TYPE; }
"USER"				{ YYSTOREBOUNDS; return TOK_USER; }
"UINT"				{ YYSTOREBOUNDS; return TOK_UINT; }
"UPDATE"			{ YYSTOREBOUNDS; return TOK_UPDATE; }
"USE_GPU"			{ YYSTOREBOUNDS; return TOK_USE_GPU; }

 /* WITH DATA is a clause only at the end of a statement; otherwise the longest match below gives WITH back as a name */
"WITH"[ \t\n\r]+"DATA"[ \t\n\r;]*				{ YYSTOREBOUNDS; return TOK_WITH_DATA; }
"WITH"[ \t\n\r]+"DATA"[ \t\n\r;]*"/*"			{ yyless ( yyleng-2 ); YYSTOREBOUNDS; return TOK_WITH_DATA; }
"WITH"[ \t\n\r]+"DATA"[ \t\n\r;]*[^ \t\n\r;]	{ yyless ( 4 ); YYSTOREBOUNDS; return TOK_TABLEIDENT; }

 /* a string in double quotes is one only in the definition of a Kafka source */
\"([^"\\]|\\.|\\\\)*\" {
						if ( !pParser->m_bDoubleQuotes )
						{
							yyless ( 1 );
							YYSTOREBOUNDS;
							return yytext[0];
						}
						YYSTOREBOUNDS;
						lvalp->SetValueInt ( ( (SphAttr_t)lvalp->m_iStart<<32 ) | ( lvalp->m_iEnd-lvalp->m_iStart ) );
						return TOK_DQUOTED_STRING;
					}

'([^'\\]|\\.|\\\\)*' { YYSTOREBOUNDS; pParser->m_pLastTokenStart = yytext; lvalp->SetValueInt ( ( (SphAttr_t)lvalp->m_iStart<<32 ) | ( lvalp->m_iEnd-lvalp->m_iStart ) ); return TOK_QUOTED_STRING; }

\-?[0-9]+			{ YYSTOREBOUNDS; lvalp->SetValueInt ( strtoull ( yytext, NULL, 10 ), false ); return TOK_CONST_INT; }
[-+]?([0-9]*\.?[0-9]+|[0-9]+\.)([Ee][-+]?[0-9]+)?	{ YYSTOREBOUNDS; lvalp->m_fValue = (float)strtod ( yytext, NULL ); return TOK_CONST_FLOAT; }

{TABLE_IDENT}                     { YYSTOREBOUNDS; return TOK_TABLEIDENT; }
`{QUOTED_TABLE_IDENT}`            { YYSTOREBOUNDS; ++lvalp->m_iStart; --lvalp->m_iEnd; return TOK_TABLEIDENT; } // allow `123xyz` table names

{IDENT}                           { YYSTOREBOUNDS; return TOK_IDENT; }
`{QUOTED_IDENT}`                  { YYSTOREBOUNDS; ++lvalp->m_iStart; --lvalp->m_iEnd; return TOK_IDENT; } // allow `123xyz` column names

[ \t\n\r]+			{ ; }
.					{ YYSTOREBOUNDS; return yytext[0]; }

%%

// warning, lexer generator dependent!
// flex inserts trailing zero as needed into the buffer when lexing
// but we need that rolled back when doing error reporting from yyerror
static void yy3lex_unhold ( yyscan_t yyscanner )
{
	struct yyguts_t * yyg = (struct yyguts_t*)yyscanner;
	if ( YY_CURRENT_BUFFER )
	{
		*yyg->yy_c_buf_p = yyg->yy_hold_char;
		YY_CURRENT_BUFFER_LVALUE->yy_buf_pos = yyg->yy_c_buf_p;
		YY_CURRENT_BUFFER_LVALUE->yy_n_chars = yyg->yy_n_chars;
	}
}

#if _WIN32
#pragma warning(pop)
#endif

#ifdef __GNUC__
	#pragma GCC diagnostic pop
#endif
