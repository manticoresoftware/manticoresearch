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

%lex-param		{ class SqlExtraParser_c * pParser }
%parse-param	{ class SqlExtraParser_c * pParser }
%pure-parser
%error-verbose

%token	END 0 "$end"
%token	TOK_CONST_FLOAT
%token	TOK_CONST_INT
%token	TOK_IDENT "identifier"
%token	TOK_TABLE_IDENT "tablename"

%token	TOK_QUOTED_STRING "string"

%token	TOK_CHARACTER
%token	TOK_CHARSET
%token	TOK_COLLATE
%token	TOK_CREATE
%token	TOK_COLUMNS
%token	TOK_DATABASE
%token	TOK_DEFAULT
%token	TOK_EXISTS
%token	TOK_FIELDS
%token	TOK_FLUSH
%token	TOK_FROM
%token	TOK_GLOBAL
%token	TOK_IF
%token	TOK_LIKE
%token	TOK_LOCAL
%token	TOK_LOCK
%token	TOK_NOT
%token	TOK_READ
%token	TOK_RELOAD
%token	TOK_SAVEPOINT
%token	TOK_SESSION
%token	TOK_SET
%token	TOK_SHOW
%token	TOK_SHARDING
%token	TOK_STATUS
%token	TOK_MASTER
%token	TOK_TABLE
%token	TOK_TABLES
%token	TOK_TRIGGERS
%token	TOK_UNLOCK
%token	TOK_USE
%token	TOK_WITH
%token	TOK_WRITE
%token	TOK_COMMENT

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
	| flush_tables
	| unlock_tables
	| lock_tables
	| use_database
	| savepoint_sp
	| show_fields
	| show_sharding
	| show_triggers
	| create_database
	| comments
	;

//////////////////////////////////////////////////////////////////////////

// generic ident - like name of the variable, column, etc. but NOT name of the table.
ident:
	TOK_FIELDS | TOK_FLUSH | TOK_FROM | TOK_LOCAL | TOK_LOCK | TOK_READ | TOK_RELOAD | TOK_SAVEPOINT
	| TOK_SET | TOK_SHOW | TOK_TABLE | TOK_TABLES | TOK_UNLOCK | TOK_USE | TOK_WITH | TOK_IDENT
	| TOK_TRIGGERS | TOK_LIKE | TOK_CREATE | TOK_DATABASE | TOK_COLUMNS | TOK_CHARACTER | TOK_CHARSET | TOK_COLLATE
	| TOK_DEFAULT | TOK_EXISTS | TOK_IF | TOK_NOT | TOK_SHARDING | TOK_STATUS | TOK_MASTER
	; // no TOK_SESSION, no TOK_GLOBAL

//////////////////////////////////////////////////////////////////////////
param_ident: ident;
savepoint_ident: ident;
database_ident: ident;
table_db_ident:
	ident
	| ident '.' ident { TRACK_BOUNDS ( $$, $1, $3 ); }
	;

table_ident:
	table_db_ident
	| TOK_TABLE_IDENT // covers all like `cluster:table` and `cluster:db.table`
	| ident ':' table_db_ident { TRACK_BOUNDS ( $$, $1, $3 ); }
	;

anysetvalue:
	ident
		{
    		pParser->AddStrval ( pParser->m_pStmt->m_dInsertValues, $1 );
    	}
    | TOK_QUOTED_STRING
		{
			pParser->AddStrval ( pParser->m_pStmt->m_dInsertValues, $1 );
		}
	| const_int
		{
			pParser->AddIntval ( pParser->m_pStmt->m_dInsertValues, $1 );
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

ident_value:
	param_ident '=' anysetvalue
		{
			pParser->AddSetName ( pParser->m_pStmt->m_dInsertSchema, $1 );
		}
	;

global_or_session:
	// empty
	| TOK_GLOBAL
		{
			pParser->SetGlobalScope();
		}
	| TOK_SESSION
		{
			pParser->SetSessionScope();
		}
	;

set_clause:
	global_or_session ident_value
	;

set_clause_list:
	set_clause
	| set_clause_list ',' set_clause
	;

set_global_stmt:
	TOK_SET set_clause_list
		{
			pParser->SetStatement ();
		}
	;

//////////////////////////////////////////////////////////////////////////

flush_tables:
	TOK_FLUSH TOK_TABLES optional_with_read_lock
		{
			pParser->DefaultOk();
		}
	;

optional_with_read_lock:
	// empty
	| TOK_WITH TOK_READ TOK_LOCK
	;

//////////////////////////////////////////////////////////////////////////

unlock_tables:
	TOK_UNLOCK TOK_TABLES
		{
			pParser->UnlockStatement ();
		}
	;

//////////////////////////////////////////////////////////////////////////

lock_tables:
	TOK_LOCK TOK_TABLES list_locked
		{
			pParser->LockStatement ();
		}
	;

list_locked:
	lock_table
	| list_locked ',' lock_table

lock_table:
	table_ident read_or_write opt_comment
		{
			pParser->AddStrval ( pParser->m_pStmt->m_dInsertValues, $1 );
		}
	;

read_or_write:
	TOK_READ opt_local
		{
			pParser->LockType(false);
		}
	| TOK_WRITE
		{
			pParser->LockType(true);
		}
	;

opt_local:
	// empty
	| TOK_LOCAL
	;

opt_comment:
	// empty
	| comment
	;

//////////////////////////////////////////////////////////////////////////

use_database:
	TOK_USE database_ident
		{
			pParser->DefaultOk();
		}
	;

//////////////////////////////////////////////////////////////////////////

savepoint_sp:
	TOK_SAVEPOINT savepoint_ident
		{
			pParser->DefaultOk();
		}
	;

//////////////////////////////////////////////////////////////////////////
fields_or_columns:
	TOK_FIELDS | TOK_COLUMNS
	;

show_fields:
	TOK_SHOW fields_or_columns TOK_FROM table_ident like_filter
		{
			pParser->SetIndex ($4);
			pParser->m_pStmt->m_eStmt = STMT_DESCRIBE;
			pParser->m_pStmt->m_iIntParam = -2; // indicates we want show fields from
		}
	;

show_sharding:
	TOK_SHOW TOK_SHARDING TOK_STATUS
		{
			pParser->m_pStmt->m_eStmt = STMT_SHOW_SHARDING_STATUS;
		}
	| TOK_SHOW TOK_SHARDING TOK_STATUS table_ident
		{
			pParser->ShowShardingStatus ($4);
		}
	| TOK_SHOW TOK_SHARDING TOK_MASTER
		{
			pParser->m_pStmt->m_eStmt = STMT_SHOW_SHARDING_MASTER;
		}
	;

//////////////////////////////////////////////////////////////////////////

show_triggers:
	TOK_SHOW TOK_TRIGGERS like_filter
		{
			pParser->DefaultOk({"Trigger","Event","Table","Statement","Timing","Created"});
		}
	;

like_filter:
	// empty
	| TOK_LIKE TOK_QUOTED_STRING		{ pParser->m_pStmt->m_sStringParam = pParser->ToStringUnescape ($2 ); }
	;


create_database:
	TOK_CREATE TOK_DATABASE opt_comments database_name opt_database_options
		{
    		pParser->DefaultOk();
    	}
    ;

database_name:
	database_ident
	| TOK_IF TOK_NOT TOK_EXISTS database_ident
	;

opt_database_options:
	// empty
	| opt_database_options database_option
	;

database_option:
	comment
	| opt_default character_set opt_equal charset_name
	| opt_default TOK_COLLATE opt_equal charset_name
	;

character_set:
	TOK_CHARACTER TOK_SET
	| TOK_CHARSET
	;

opt_default:
	// empty
	| TOK_DEFAULT
	;

opt_equal:
	// empty
	| '='
	;

charset_name:
	TOK_IDENT
	| TOK_QUOTED_STRING
	;

opt_comments:
	// empty
	| comments
	;

comment:
	TOK_COMMENT
		{
    		pParser->Comment($1);
    	}
    ;

comments:
	comments comment
	| comment
	;
%%

#if _WIN32
#pragma warning(pop)
#endif
