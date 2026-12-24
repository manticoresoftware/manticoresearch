%{
#if _WIN32
#pragma warning(push,1)
#pragma warning(disable:4702) // unreachable code
#endif

#ifdef __GNUC__
#pragma GCC diagnostic ignored "-Wfree-nonheap-object"
#pragma GCC diagnostic ignored "-Wunused-but-set-variable"
#endif
%}

%lex-param		{ class SqlSecondParser_c * pParser }
%parse-param	{ class SqlSecondParser_c * pParser }
%pure-parser
%error-verbose

%token	END 0 "$end"
%token	TOK_CONST_FLOAT
%token	TOK_CONST_INT
%token	TOK_IDENT "identifier"
%token	TOK_OFF
%token	TOK_ON
%token	TOK_OPTIONS
%token	TOK_QUOTED_STRING "string"
%token	TOK_DOT_NUMBER ".number"

%token	TOK_ATTACH
%token	TOK_ATTRIBUTES
%token  TOK_AUTH
%token	TOK_BACKUP
%token	TOK_BACKTICKED_SUBKEY
%token	TOK_BAD_NUMERIC
%token	TOK_CACHE
%token	TOK_CALL
%token	TOK_CHAT
%token	TOK_CHAT_BARE "value"
%token	TOK_CLUSTER
%token	TOK_COMMITTED
%token	TOK_COMPRESS
%token	TOK_CREATE
%token	TOK_DELETE
%token	TOK_DESC
%token	TOK_DESCRIBE
%token	TOK_DROP
%token	TOK_EXISTS
%token	TOK_EXIT
%token	TOK_FLUSH
%token	TOK_FREEZE
%token	TOK_GLOBAL
%token	TOK_HOSTNAMES
%token	TOK_IF
%token	TOK_INDEX "index"
%token	TOK_INDEXES "indexes"
%token	TOK_ISOLATION
%token	TOK_KILL
%token	TOK_LEVEL
%token	TOK_LIKE
%token	TOK_LOGS
%token	TOK_MODEL
%token	TOK_MODELS
%token	TOK_ONLY
%token	TOK_OPTION
%token	TOK_QUERY
%token	TOK_RAMCHUNK
%token	TOK_READ
%token	TOK_RECONFIGURE
%token	TOK_REPEATABLE
%token	TOK_RTINDEX "rtindex"
%token	TOK_SERIALIZABLE
%token	TOK_SESSION
%token	TOK_SET
%token	TOK_SHOW
%token	TOK_SYSVAR "@@sysvar"
%token	TOK_TABLE "table"
%token	TOK_TABLES "tables"
%token	TOK_TO
%token	TOK_TRANSACTION
%token	TOK_UNCOMMITTED
%token	TOK_UNFREEZE
%token	TOK_USERVAR "@uservar"
%token	TOK_WAIT
%token	TOK_WITH
%token	TOK_WRITE
%token  TOK_FROM
%token  TOK_PLUGINS
%token  TOK_PURGE
%token  TOK_RELOAD
%token  TOK_SONAME
%token  TOK_TRUNCATE
%token	TOK_SYSTEM_DOT "system."


%{

#define TRACK_BOUNDS(_res,_left,_right) \
	_res = _left; \
	if ( _res.m_iStart>0 && pParser->m_pBuf[_res.m_iStart-1]=='`' ) \
		_res.m_iStart--; \
	_res.m_iEnd = _right.m_iEnd; \
	_res.m_iType = 0;

%}

%%


statement:
	set_global_stmt
	| set_transaction
	| attach_index
	| truncate
	| flush_rtindex
	| flush_ramchunk
	| flush_index
	| flush_hostnames
	| flush_logs
	| drop_cache
	| backup
	| reload_plugins
	| reload_index
    | reload_indexes
    | delete_cluster
    | exit_cluster
    | freeze_indexes
    | unfreeze_indexes
  	| kill_connid
	| reload_auth
	| purge
	| create_chat_model opt_chat_semicolon
	| show_chat_models opt_chat_semicolon
	| describe_chat_model opt_chat_semicolon
	| drop_chat_model opt_chat_semicolon
	| call_chat opt_chat_semicolon
	;

//////////////////////////////////////////////////////////////////////////

ident_no_option:
	TOK_ATTACH | TOK_ATTRIBUTES | TOK_BACKUP | TOK_CALL | TOK_CLUSTER | TOK_COMMITTED | TOK_COMPRESS | TOK_FLUSH | TOK_FREEZE | TOK_GLOBAL
	| TOK_HOSTNAMES | TOK_INDEX | TOK_INDEXES | TOK_ISOLATION | TOK_KILL | TOK_LEVEL | TOK_LIKE | TOK_LOGS | TOK_OFF
	| TOK_ON | TOK_QUERY | TOK_RAMCHUNK | TOK_READ | TOK_RECONFIGURE | TOK_REPEATABLE | TOK_DELETE | TOK_EXIT
	| TOK_RTINDEX | TOK_SERIALIZABLE | TOK_SESSION | TOK_SET | TOK_TABLE | TOK_TABLES | TOK_TO
	| TOK_UNCOMMITTED | TOK_UNFREEZE | TOK_WAIT | TOK_WITH | TOK_FROM | TOK_PLUGINS | TOK_RELOAD | TOK_SONAME
	| TOK_TRUNCATE | TOK_PURGE | TOK_ONLY | TOK_WRITE | TOK_IDENT
	| TOK_CHAT | TOK_CREATE | TOK_DESC | TOK_DESCRIBE | TOK_EXISTS | TOK_IF | TOK_MODEL | TOK_MODELS | TOK_SHOW
	;

ident:
	ident_no_option
	| TOK_OPTION
	| TOK_OPTIONS
	;

ident_all:
	ident
	| TOK_TRANSACTION
	;

/// id of columns
identcol:
	ident
	| identcol ':' ident {TRACK_BOUNDS ( $$, $1, $3 );}
	;
//////////////////////////////////////////////////////////////////////////

like_filter:
	// empty
	| TOK_LIKE TOK_QUOTED_STRING		{ pParser->m_pStmt->m_sStringParam = pParser->ToStringUnescape ($2 ); }
	;

set_string_value:
	ident_all
	| TOK_QUOTED_STRING
	;

index_or_table:
	TOK_INDEX
	| TOK_TABLE
	;

indexes_or_tables:
	TOK_INDEXES
	| TOK_TABLES
	;

index_id:
	ident_all
	| TOK_SYSTEM_DOT ident_all
		{
			TRACK_BOUNDS ( $$, $1, $2 );
		}
	;

one_index:
	index_id
	| ident_all ':' index_id
		{
			pParser->ToString (pParser->m_pStmt->m_sCluster, $1);
			$$ = $3;
		}
	;

/// indexes
only_one_index:
	one_index
		{
			pParser->SetIndex ($1);
		}
	;

list_of_indexes:
	one_index ',' one_index
		{
    		TRACK_BOUNDS ( $$, $1, $3 );
    	}
	| list_of_indexes ',' one_index
		{
			TRACK_BOUNDS ( $$, $1, $3 );
		}
	;

one_or_more_indexes:
	one_index
		{
			pParser->ToString (pParser->m_pStmt->m_sIndex, $1);
		}
	| list_of_indexes
		{
			pParser->ToString (pParser->m_pStmt->m_sIndex, $1);
        }
	;


//////////////////////////////////////////////////////////////////////////

set_global_stmt:
	TOK_SET TOK_GLOBAL ident '=' '(' const_list ')'
		{
			pParser->SetStatement ( $3, SET_GLOBAL_UVAR, $6.m_iValues );
		}
	| TOK_SET TOK_GLOBAL ident '=' set_string_value
		{
			pParser->SetStatement ( $3, SET_GLOBAL_SVAR );
			pParser->ToString ( pParser->m_pStmt->m_sSetValue, $5 ).Unquote();
		}
	| TOK_SET TOK_GLOBAL ident '=' const_int
		{
			pParser->SetStatement ( $3, SET_GLOBAL_SVAR );
			pParser->m_pStmt->m_iSetValue = $5.GetValueInt();
		}
	| TOK_SET index_or_table index_id TOK_GLOBAL ident '=' '(' const_list ')'
		{
			pParser->SetStatement ( $5, SET_INDEX_UVAR, $8.m_iValues );
			pParser->ToString ( pParser->m_pStmt->m_sIndex, $3 );
		}
	| TOK_SET TOK_CLUSTER ident_all TOK_GLOBAL TOK_QUOTED_STRING '=' set_string_value
		{
			pParser->SetStatement ( $5, SET_CLUSTER_UVAR );
			pParser->ToString ( pParser->m_pStmt->m_sIndex, $3 );
			pParser->ToString ( pParser->m_pStmt->m_sSetName, $5 ).Unquote();
			pParser->ToString ( pParser->m_pStmt->m_sSetValue, $7 ).Unquote();
		}
	| TOK_SET TOK_CLUSTER ident_all TOK_GLOBAL TOK_QUOTED_STRING '=' const_int
		{
			pParser->SetStatement ( $5, SET_CLUSTER_UVAR );
			pParser->ToString ( pParser->m_pStmt->m_sIndex, $3 );
			pParser->ToString ( pParser->m_pStmt->m_sSetName, $5 ).Unquote();
			pParser->m_pStmt->m_sSetValue.SetSprintf ( INT64_FMT, $7.GetValueInt() );
		}
	;

const_list_entry:
	const_int
	| const_float
	;

const_list:
	const_list_entry
		{
			assert ( $$.m_iValues<0 );
			$$.m_iValues = pParser->AddMvaVec ();
			auto& dVec = pParser->GetMvaVec ( $$.m_iValues );
			dVec.Add ( { $1.GetValueInt(), $1.GetValueFloat() } );
		}
	| const_list ',' const_list_entry
		{
			auto& dVec = pParser->GetMvaVec ( $$.m_iValues );
			dVec.Add ( { $3.GetValueInt(), $3.GetValueFloat() } );
		}
	;

const_int:
	TOK_CONST_INT
		{
			$$.m_iType = TOK_CONST_INT;
			$$.SetValueInt ( $1.GetValueUint(), false );
		}
	| '-' TOK_CONST_INT
		{
			$$.m_iType = TOK_CONST_INT;
			$$.SetValueInt ( $2.GetValueUint(), true );
		}
	;

const_float:
	const_float_unsigned		{ $$.m_iType = TOK_CONST_FLOAT; $$.m_fValue = $1.m_fValue; }
	| '-' const_float_unsigned	{ $$.m_iType = TOK_CONST_FLOAT; $$.m_fValue = -$2.m_fValue; }
	;

// fixme! That is non-consequetive behaviour.
// in `select id*.1 a from indexrt where a>.4` - first .1 is part of expression and is passed
// to expr parser. Second .4 is part of the filter - and is parsed immediately here.
const_float_unsigned:
	TOK_CONST_FLOAT			{ $$.m_fValue = $1.m_fValue; }
	| TOK_DOT_NUMBER		{ $$.m_fValue = pParser->ToFloat ($1); }
	;

global_or_session:
	// empty
	| TOK_GLOBAL
		{
			pParser->m_pStmt->m_iIntParam = 0;
		}
	| TOK_SESSION
		{
    		pParser->m_pStmt->m_iIntParam = 1;
    	}
	;

set_transaction:
	TOK_SET global_or_session TOK_TRANSACTION transaction_modes
		{
			pParser->m_pStmt->m_eStmt = STMT_DUMMY;
		}
	;

transaction_modes:
	transaction_mode
	| transaction_modes ',' transaction_mode
	;

transaction_mode:
	TOK_ISOLATION TOK_LEVEL isolation_level
	| TOK_READ TOK_ONLY
	| TOK_READ TOK_WRITE
	;

isolation_level:
	TOK_READ TOK_UNCOMMITTED
	| TOK_READ TOK_COMMITTED
	| TOK_REPEATABLE TOK_READ
	| TOK_SERIALIZABLE
	;

//////////////////////////////////////////////////////////////////////////

truncate:
	TOK_TRUNCATE rtindex only_one_index opt_with_reconfigure
		{
			SqlStmt_t & tStmt = *pParser->m_pStmt;
			tStmt.m_eStmt = STMT_TRUNCATE_RTINDEX;
			pParser->SetListPosition ( $3 );
		}
	;

//////////////////////////////////////////////////////////////////////////

purge:
	TOK_PURGE ident_all TOK_FROM TOK_TABLE index_id
		{
			CSphString sError;
			if ( !pParser->SetPurge ( $2, $5, sError ) )
			{
				yyerror ( pParser, sError.cstr() );
				YYERROR;
			}
		}
		opt_option_clause
	;

rtindex:
	TOK_RTINDEX
	| TOK_TABLE
	;

opt_with_reconfigure:
	// empty
	| TOK_WITH TOK_RECONFIGURE
		{
			pParser->m_pStmt->m_iIntParam = 1;
		}
	;

////////////////////////////////////////////////////////////

attach_index:
	TOK_ATTACH index_or_table ident_all TOK_TO rtindex index_id opt_with_truncate
		{
			SqlStmt_t & tStmt = *pParser->m_pStmt;
			tStmt.m_eStmt = STMT_ATTACH_INDEX;
			pParser->ToString ( tStmt.m_sIndex, $3 );
			pParser->ToString ( tStmt.m_sStringParam, $6 );
		}
	;

opt_with_truncate:
	// empty
	| TOK_WITH TOK_TRUNCATE
		{
			pParser->m_pStmt->m_iIntParam = 1;
		}
	;
//////////////////////////////////////////////////////////////////////////

flush_rtindex:
	TOK_FLUSH rtindex index_id
		{
			SqlStmt_t & tStmt = *pParser->m_pStmt;
			tStmt.m_eStmt = STMT_FLUSH_RTINDEX;
			pParser->ToString ( tStmt.m_sIndex, $3 );
		}
	;

flush_ramchunk:
	TOK_FLUSH TOK_RAMCHUNK index_id
		{
			SqlStmt_t & tStmt = *pParser->m_pStmt;
			tStmt.m_eStmt = STMT_FLUSH_RAMCHUNK;
			pParser->ToString ( tStmt.m_sIndex, $3 );
			pParser->SetListPosition ( $3 );
		}
	;

flush_index:
	TOK_FLUSH TOK_ATTRIBUTES
		{
			SqlStmt_t & tStmt = *pParser->m_pStmt;
			tStmt.m_eStmt = STMT_FLUSH_INDEX;
		}
	;

flush_hostnames:
	TOK_FLUSH TOK_HOSTNAMES
		{
			SqlStmt_t & tStmt = *pParser->m_pStmt;
			tStmt.m_eStmt = STMT_FLUSH_HOSTNAMES;
		}
	;

flush_logs:
	TOK_FLUSH TOK_LOGS
		{
			SqlStmt_t & tStmt = *pParser->m_pStmt;
			tStmt.m_eStmt = STMT_FLUSH_LOGS;
		}
	;

drop_cache:
	TOK_DROP TOK_CACHE
		{
			SqlStmt_t & tStmt = *pParser->m_pStmt;
			tStmt.m_eStmt = STMT_DROP_CACHE;
		}
	;

backup:
	TOK_BACKUP TOK_TO backup_target
	| TOK_BACKUP index_or_table one_or_more_indexes TOK_TO backup_target
	| TOK_BACKUP indexes_or_tables one_or_more_indexes TOK_TO backup_target
	;

backup_target:
	backup_path opt_backup_options
		{
			pParser->m_pStmt->m_eStmt = STMT_BACKUP;
			pParser->ToString ( pParser->m_pStmt->m_sStringParam, $1 );
		}
	;

backup_path:
	TOK_QUOTED_STRING
	| unquoted_path
	;

unquoted_path:
	unquoted_path_token
	| unquoted_path unquoted_path_token
		{
			TRACK_BOUNDS ( $$, $1, $2 );
		}
	;

// OPTION and OPTIONS are not here: they end the path
unquoted_path_token:
	ident_no_option
	| TOK_TRANSACTION
	| TOK_AUTH
	| TOK_CACHE
	| TOK_DROP
	| TOK_CONST_INT
	| TOK_CONST_FLOAT
	| TOK_DOT_NUMBER
	| TOK_SYSVAR
	| TOK_USERVAR
	| TOK_BACKTICKED_SUBKEY
	| TOK_BAD_NUMERIC
	| TOK_SYSTEM_DOT
	| '='
	| ','
	| '/'
	| '\\'
	| ':'
	| '.'
	| '-'
	| '+'
	| '*'
	;

opt_backup_options:
	// empty
	| backup_options_keyword backup_option_list
	;

backup_options_keyword:
	TOK_OPTION
	| TOK_OPTIONS
	;

backup_option_list:
	backup_option
	| backup_option_list ',' backup_option
	;

backup_option:
	ident_no_option '=' ident
		{
			CSphString sError;
			if ( !pParser->SetBackupOption ( $1, $3, sError ) )
			{
				yyerror ( pParser, sError.cstr() );
				YYERROR;
			}
		}
	| ident_no_option '=' TOK_CONST_INT
		{
			CSphString sError;
			if ( !pParser->SetBackupOption ( $1, $3, sError ) )
			{
				yyerror ( pParser, sError.cstr() );
				YYERROR;
			}
		}
	;

//////////////////////////////////////////////////////////////////////////

reload_plugins:
	TOK_RELOAD TOK_PLUGINS TOK_FROM TOK_SONAME TOK_QUOTED_STRING
		{
			SqlStmt_t & s = *pParser->m_pStmt;
			s.m_eStmt = STMT_RELOAD_PLUGINS;
			s.m_sUdfLib = pParser->ToStringUnescape ( $5 );
		}
	;

//////////////////////////////////////////////////////////////////////////

opt_reload_index_from:
	// empty
	| TOK_FROM TOK_QUOTED_STRING
		{
			pParser->m_pStmt->m_sStringParam = pParser->ToStringUnescape ( $2 );
		}
	;

reload_index:
	TOK_RELOAD index_or_table ident_all
		{
			pParser->m_pStmt->m_eStmt = STMT_RELOAD_INDEX;
			pParser->ToString ( pParser->m_pStmt->m_sIndex, $3);
		} opt_reload_index_from opt_option_clause
	;

reload_indexes:
	TOK_RELOAD indexes_or_tables
		{
			SqlStmt_t & tStmt = *pParser->m_pStmt;
			tStmt.m_eStmt = STMT_RELOAD_INDEXES;
		}
	;

delete_cluster:
	TOK_DELETE TOK_CLUSTER ident
		{
			SqlStmt_t & tStmt = *pParser->m_pStmt;
			tStmt.m_eStmt = STMT_CLUSTER_DELETE;
			pParser->ToString ( tStmt.m_sCluster, $3 );
		}
	;

exit_cluster:
	TOK_EXIT TOK_CLUSTER ident
		{
			SqlStmt_t & tStmt = *pParser->m_pStmt;
			tStmt.m_eStmt = STMT_CLUSTER_EXIT;
			pParser->ToString ( tStmt.m_sCluster, $3 );
		}
	;

freeze_indexes:
	TOK_FREEZE one_or_more_indexes like_filter
		{
			pParser->m_pStmt->m_eStmt = STMT_FREEZE;
		}
	;

unfreeze_indexes:
	TOK_UNFREEZE one_or_more_indexes
		{
			pParser->m_pStmt->m_eStmt = STMT_UNFREEZE;
		}
	;

opt_word_query:
	// empty
	| TOK_QUERY
	;

kill_connid:
	TOK_KILL opt_word_query TOK_CONST_INT
		{
			pParser->m_pStmt->m_eStmt = STMT_KILL;
			pParser->m_pStmt->m_iIntParam = $3.GetValueInt();
		}
    ;

//////////////////////////////////////////////////////////////////////////
// common option clause

opt_option_clause:
	// empty
	| TOK_OPTION option_list
	;

option_list:
	option_item
	| option_list ',' option_item
	;

option_item:
	ident_no_option '=' identcol
		{
			if ( !pParser->AddOption ( $1, $3 ) )
				YYERROR;
		}
	| ident_no_option '=' TOK_CONST_INT
		{
			if ( !pParser->AddOption ( $1, $3 ) )
				YYERROR;
		}
	| ident_no_option '=' TOK_QUOTED_STRING
		{
			if ( !pParser->AddOption ( $1, $3 ) )
				YYERROR;
		}
	;

//////////////////////////////////////////////////////////////////////////

create_chat_model:
	TOK_CREATE chat_model_keywords chat_model_name '(' chat_options ')'
		{
			pParser->m_pStmt->m_eStmt = STMT_CREATE_CHAT_MODEL;
		}
	;

show_chat_models:
	TOK_SHOW TOK_CHAT TOK_MODELS
		{
			pParser->m_pStmt->m_eStmt = STMT_SHOW_CHAT_MODELS;
		}
	;

describe_chat_model:
	describe_tok chat_model_keywords chat_model_name
		{
			pParser->m_pStmt->m_eStmt = STMT_DESCRIBE_CHAT_MODEL;
		}
	;

drop_chat_model:
	TOK_DROP chat_model_keywords chat_model_name
		{
			pParser->m_pStmt->m_eStmt = STMT_DROP_CHAT_MODEL;
		}
	// not an optional rule: 'if' is also a possible name
	| TOK_DROP chat_model_keywords TOK_IF TOK_EXISTS chat_model_name
		{
			pParser->m_pStmt->m_eStmt = STMT_DROP_CHAT_MODEL;
			pParser->m_pStmt->m_bIfExists = true;
		}
	;

// reduced before the next token is read, so the lexer already knows that a chat statement follows
chat_model_keywords:
	TOK_CHAT TOK_MODEL		{ pParser->m_eChatValues = ChatValues_e::OPTIONS; }
	;

chat_call_keyword:
	TOK_CHAT				{ pParser->StartChatCall(); }
	;

opt_chat_semicolon:
	// empty
	| ';'
	;

// the daemon's main parser takes CALL CHAT with plain strings, this one takes the other forms
call_chat:
	TOK_CALL chat_call_keyword '(' chat_arguments ')'
		{
			pParser->FinishChatCall();
		}
	;

chat_arguments:
	chat_argument
	| chat_arguments ',' chat_argument
	;

chat_argument:
	// empty
		{
			pParser->AddChatArgument ( nullptr );
		}
	| chat_value
		{
			pParser->AddChatArgument ( &$1 );
		}
	;

chat_value:
	TOK_QUOTED_STRING
	| TOK_CHAT_BARE
	;

describe_tok:
	TOK_DESCRIBE
	| TOK_DESC
	;

// keywords which 'ident' doesn't list are names too
chat_model_keyword_name:
	ident_all
	| TOK_AUTH
	| TOK_CACHE
	| TOK_DROP
	;

chat_model_name:
	chat_model_keyword_name
		{
			pParser->ToString ( pParser->m_pStmt->m_sStringParam, $1 );
		}
	| TOK_QUOTED_STRING
		{
			pParser->m_pStmt->m_sStringParam = pParser->ToStringUnescape ( $1 );
		}
	;

chat_options:
	chat_option
	| chat_options ',' chat_option
	;

// empty items make a trailing comma and '()' valid
chat_option:
	// empty
	| ident_all '=' chat_value
		{
			pParser->AddChatOption ( $1, &$3 );
		}
	| ident_all '='
		{
			pParser->AddChatOption ( $1, nullptr );
		}
	;

reload_auth:
	TOK_RELOAD TOK_AUTH
		{
			SqlStmt_t & tStmt = *pParser->m_pStmt;
			tStmt.m_eStmt = STMT_RELOAD_AUTH;
		}
	;

%%

#if _WIN32
#pragma warning(pop)
#endif
