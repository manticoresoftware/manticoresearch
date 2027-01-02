%{

#if _WIN32
#define YY_NO_UNISTD_H 1
#endif

#include "bissphinxql_second.h"

#define YY_NO_INPUT

#ifdef __GNUC__
	#pragma GCC diagnostic push
	#pragma GCC diagnostic ignored "-Wsign-compare"
	#pragma GCC diagnostic ignored "-Wpragmas"
	#pragma GCC diagnostic ignored "-Wunneeded-internal-declaration"
#endif

#if _WIN32
#pragma warning(push,1)
#endif

#define STORE_BOUNDS \
	{ \
		lvalp->m_iStart = yytext - pParser->m_pBuf; \
		lvalp->m_iEnd = lvalp->m_iStart + yyleng; \
		pParser->m_pLastTokenStart = yytext; \
	}

#define Q_START \
	{ \
		pParser->m_pLastTokenStart = yytext  + yyleng - 1; \
	    lvalp->m_iStart = yytext  + yyleng - pParser->m_pBuf - 1; \
	}

#define Q_END \
	{ \
		lvalp->m_iEnd = yytext + yyleng - pParser->m_pBuf; \
	}

%}

%option noyywrap
%option nounput
%option reentrant
%option case-insensitive
%option batch
%option prefix="yy5"
%option align

ID					[a-zA-Z_@\200-\377][a-zA-Z_0-9\200-\377]*
SYS_ID				[a-zA-Z_][a-zA-Z_0-9]*
ALPHA				[a-zA-Z_]+
SPACE				[ \t\n\r]
DIGIT				[0-9]
SIGN                [+-]?
EXPONENT			[eE](\+|-)?{DIGIT}+
INT                 {DIGIT}+
FLOAT_CONSTANT      ({INT}\.{INT}?|{INT}?\.{INT}){EXPONENT}?

%x ccomment
%x QSTR
%x BACKTICK
%x DQSTR
%x CHATVAL

/* an unquoted value of a chat statement: up to a comma or a closing bracket which is not inside brackets */
CHAT_BARE			[^'" \t\r\n,()/;]([^,()]|"("[^()]*")"|"["[^\[\]]*"]"|"{"[^{}]*"}")*

%%

"/*"         		{ BEGIN(ccomment); }
<ccomment>"*/"		{ BEGIN(INITIAL); }
<ccomment>[^*\n]+
<ccomment>"*"[^/]
<ccomment>"\n"

'	                { Q_START; BEGIN (QSTR); }
<QSTR>[^'\\]+
<QSTR>\\[^\n]
<QSTR>''            {
						/* a doubled quote is a character only in a value of a chat statement */
						if ( pParser->m_eChatValues==ChatValues_e::NONE )
						{
							yyless(1);
							Q_END; BEGIN(INITIAL); return TOK_QUOTED_STRING;
						}
					}
<QSTR>'             {  Q_END; BEGIN(INITIAL); return TOK_QUOTED_STRING; }

\"	                {
						if ( pParser->m_eChatValues==ChatValues_e::NONE )
							return yytext[0];
						Q_START; BEGIN (DQSTR);
					}
<DQSTR>[^"\\]+
<DQSTR>\\[^\n]
<DQSTR>\"\"
<DQSTR>\"           {  Q_END; BEGIN(INITIAL); return TOK_QUOTED_STRING; }

"="					{
						if ( pParser->m_eChatValues==ChatValues_e::OPTIONS )
							BEGIN(CHATVAL);
						return yytext[0];
					}
"("|","				{
						if ( pParser->m_eChatValues==ChatValues_e::ARGUMENTS )
							BEGIN(CHATVAL);
						return yytext[0];
					}
<CHATVAL>{SPACE}+
<CHATVAL>"/*"		{ BEGIN(ccomment); }
<CHATVAL>{CHAT_BARE}	{
						STORE_BOUNDS;
						while ( isspace ( (BYTE)pParser->m_pBuf[lvalp->m_iEnd-1] ) )
							--lvalp->m_iEnd;
						BEGIN(INITIAL);
						return TOK_CHAT_BARE;
					}
<CHATVAL>.|\n		{ yyless(0); BEGIN(INITIAL); }

\.{SPACE}*`	           	{ Q_START; BEGIN (BACKTICK); }
<BACKTICK>[^\n\\`]+		/* eat everything except \n, \, ` */
<BACKTICK>\\[^\n]		/* eat one symbol after \ (aka escaping) except \n  */
<BACKTICK>`				{
							Q_END;
							BEGIN(INITIAL);
							return TOK_BACKTICKED_SUBKEY;
						}

<BACKTICK>\n			|	/* terminate on \n or EOF inside unclosed backtick */
<BACKTICK><<EOF>>		{
							BEGIN(INITIAL);
							return -1;
						}

"ATTACH"    		{ STORE_BOUNDS; return TOK_ATTACH; }
"ATTRIBUTES"   		{ STORE_BOUNDS; return TOK_ATTRIBUTES; }
"AUTH"    			{ STORE_BOUNDS; return TOK_AUTH; }
"BACKUP"			{ STORE_BOUNDS; return TOK_BACKUP; }
"CACHE"				{ STORE_BOUNDS; return TOK_CACHE; }
"CALL"				{ STORE_BOUNDS; return TOK_CALL; }
"CHAT"				{ STORE_BOUNDS; return TOK_CHAT; }
"CLUSTER"			{ STORE_BOUNDS; return TOK_CLUSTER; }
"COMMITTED"         { STORE_BOUNDS; return TOK_COMMITTED; }
"COMPRESS"			{ STORE_BOUNDS; return TOK_COMPRESS; }
"CREATE"			{ STORE_BOUNDS; return TOK_CREATE; }
"DELETE"			{ STORE_BOUNDS; return TOK_DELETE; }
"DESC"				{ STORE_BOUNDS; return TOK_DESC; }
"DESCRIBE"			{ STORE_BOUNDS; return TOK_DESCRIBE; }
"DROP"				{ STORE_BOUNDS; return TOK_DROP; }
"EXISTS"			{ STORE_BOUNDS; return TOK_EXISTS; }
"EXIT"				{ STORE_BOUNDS; return TOK_EXIT; }
"FLUSH"             { STORE_BOUNDS; return TOK_FLUSH; }
"FREEZE"			{ STORE_BOUNDS; return TOK_FREEZE; }
"FROM"              { STORE_BOUNDS; return TOK_FROM; }
"GLOBAL"			{ STORE_BOUNDS; return TOK_GLOBAL; }
"HOSTNAMES"         { STORE_BOUNDS; return TOK_HOSTNAMES; }
"IF"				{ STORE_BOUNDS; return TOK_IF; }
"INDEX"				{ STORE_BOUNDS; return TOK_INDEX; }
"INDEXES"	    	{ STORE_BOUNDS; return TOK_INDEXES; }
"ISOLATION"			{ STORE_BOUNDS; return TOK_ISOLATION; }
"KILL"				{ STORE_BOUNDS; return TOK_KILL; }
"LEVEL"				{ STORE_BOUNDS; return TOK_LEVEL; }
"LIKE"				{ STORE_BOUNDS; return TOK_LIKE; }
"LOGS"              { STORE_BOUNDS; return TOK_LOGS; }
"MODEL"				{ STORE_BOUNDS; return TOK_MODEL; }
"MODELS"			{ STORE_BOUNDS; return TOK_MODELS; }
"OFF"				{ STORE_BOUNDS; return TOK_OFF; }
"ON"				{ STORE_BOUNDS; return TOK_ON; }
"ONLY"				{ STORE_BOUNDS; return TOK_ONLY; }
"OPTION"			{ STORE_BOUNDS; return TOK_OPTION; }
"OPTIONS"			{ STORE_BOUNDS; return TOK_OPTIONS; }
"PLUGINS"           { STORE_BOUNDS; return TOK_PLUGINS; }
"PURGE"             { STORE_BOUNDS; return TOK_PURGE; }
"QUERY"				{ STORE_BOUNDS; return TOK_QUERY; }
"RAMCHUNK"          { STORE_BOUNDS; return TOK_RAMCHUNK; }
"READ"				{ STORE_BOUNDS; return TOK_READ; }
"RECONFIGURE"       { STORE_BOUNDS; return TOK_RECONFIGURE; }
"RELOAD"            { STORE_BOUNDS; return TOK_RELOAD; }
"REPEATABLE"        { STORE_BOUNDS; return TOK_REPEATABLE; }
"RTINDEX"           { STORE_BOUNDS; return TOK_RTINDEX; }
"SERIALIZABLE"      { STORE_BOUNDS; return TOK_SERIALIZABLE; }
"SESSION"			{ STORE_BOUNDS; return TOK_SESSION; }
"SET"	    		{ STORE_BOUNDS; return TOK_SET; }
"SHOW"				{ STORE_BOUNDS; return TOK_SHOW; }
"SONAME"            { STORE_BOUNDS; return TOK_SONAME; }
"TABLE"				{ STORE_BOUNDS; return TOK_TABLE; }
"TABLES"			{ STORE_BOUNDS; return TOK_TABLES; }
"TO"                { STORE_BOUNDS; return TOK_TO; }
"TRANSACTION"		{ STORE_BOUNDS; return TOK_TRANSACTION; }
"TRUNCATE"          { STORE_BOUNDS; return TOK_TRUNCATE; }
"UNCOMMITTED"       { STORE_BOUNDS; return TOK_UNCOMMITTED; }
"UNFREEZE"			{ STORE_BOUNDS; return TOK_UNFREEZE; }
"WAIT"				{ STORE_BOUNDS; return TOK_WAIT; }
"WITH"              { STORE_BOUNDS; return TOK_WITH; }
"WRITE"             { STORE_BOUNDS; return TOK_WRITE; }

"SYSTEM."           { STORE_BOUNDS; return TOK_SYSTEM_DOT; }
"MANTICORE."        |
"`MANTICORE`."      { STORE_BOUNDS; return TOK_MANTICORE_DOT; }


{FLOAT_CONSTANT}	{ STORE_BOUNDS; lvalp->m_fValue = (float)strtod ( yytext, NULL ); return TOK_CONST_FLOAT; }
{INT}   			{ STORE_BOUNDS; lvalp->SetValueInt ( strtoull ( yytext, NULL, 10 ), false); return TOK_CONST_INT; }

{ID}				{ STORE_BOUNDS; return TOK_IDENT; }
`{ID}`				{ STORE_BOUNDS; ++lvalp->m_iStart; --lvalp->m_iEnd; return TOK_IDENT; }
`{DIGIT}+{ID}`		{ STORE_BOUNDS; ++lvalp->m_iStart; --lvalp->m_iEnd; return TOK_IDENT; } // allow `123xyz` column names
@@{SYS_ID}			{ STORE_BOUNDS; return TOK_SYSVAR; }

{SPACE}+
.					{  lvalp->m_iStart = yytext - pParser->m_pBuf; lvalp->m_iEnd = lvalp->m_iStart + 1; return yytext[0]; }

%%

static void yy5lex_unhold ( yyscan_t yyscanner )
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
