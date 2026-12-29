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
%token	TOK_ENGINES
%token	TOK_EVENTS
%token	TOK_EXISTS
%token	TOK_FIELDS
%token	TOK_FLUSH
%token	TOK_FROM
%token	TOK_FULL
%token	TOK_FUNCTION
%token	TOK_GLOBAL
%token	TOK_IF
%token	TOK_IN
%token	TOK_INDEX
%token	TOK_INDEXES
%token	TOK_KEYS
%token	TOK_LIKE
%token	TOK_LOCAL
%token	TOK_LOCK
%token	TOK_NOT
%token	TOK_OPEN
%token	TOK_PRIVILEGES
%token	TOK_PROCEDURE
%token	TOK_PROCESSLIST
%token	TOK_QUERIES
%token	TOK_READ
%token	TOK_RELOAD
%token	TOK_SAVEPOINT
%token	TOK_SCHEMAS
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
%token	TOK_VARIABLES
%token	TOK_VERSION
%token	TOK_WHERE
%token	TOK_WITH
%token	TOK_WRITE
%token	TOK_AND
%token	TOK_COLLATION
%token	TOK_DISTINCT
%token	TOK_GTE
%token	TOK_LTE
%token	TOK_NE
%token	TOK_OR
%token	TOK_OTHER
%token	TOK_QUOTED_NAME
%token	TOK_SELECT
%token	TOK_SESSION_VAR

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
	statement_body
	| statement_body semicolons		// HTTP requests keep them
	;

semicolons:
	';'
	| semicolons ';'
	;

statement_body:
	set_global_stmt
	| set_session_variable
	| flush_tables
	| unlock_tables
	| lock_tables
	| use_database
	| savepoint_sp
	| show_fields
	| show_sharding
	| show_replies
	| show_tables
	| show_statements
	| create_database
	| select_files
	;

//////////////////////////////////////////////////////////////////////////

// generic ident - like name of the variable, column, etc. but NOT name of the table.
ident:
	TOK_FIELDS | TOK_FLUSH | TOK_FROM | TOK_LOCAL | TOK_LOCK | TOK_READ | TOK_RELOAD | TOK_SAVEPOINT
	| TOK_SET | TOK_SHOW | TOK_TABLE | TOK_TABLES | TOK_UNLOCK | TOK_USE | TOK_WITH | TOK_IDENT
	| TOK_TRIGGERS | TOK_LIKE | TOK_CREATE | TOK_DATABASE | TOK_COLUMNS | TOK_CHARACTER | TOK_CHARSET | TOK_COLLATE
	| TOK_DEFAULT | TOK_EXISTS | TOK_IF | TOK_NOT | TOK_SHARDING | TOK_STATUS | TOK_MASTER
	| TOK_ENGINES | TOK_EVENTS | TOK_FULL | TOK_FUNCTION | TOK_IN
	| TOK_INDEX | TOK_INDEXES | TOK_KEYS | TOK_OPEN | TOK_PRIVILEGES | TOK_PROCEDURE | TOK_PROCESSLIST
	| TOK_QUERIES | TOK_SCHEMAS | TOK_VARIABLES | TOK_VERSION | TOK_WHERE
	| TOK_AND | TOK_OR | TOK_COLLATION
	; // no TOK_SESSION, no TOK_GLOBAL

//////////////////////////////////////////////////////////////////////////
param_ident: ident;
savepoint_ident: ident;
database_ident:
	ident
	| TOK_QUOTED_NAME		// as `abc def`
	| TOK_TABLE_IDENT		// as `my-db`
	;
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

// SET @@session.name = <any expression>, ...: accepted without effect
set_session_variable:
	TOK_SET TOK_SESSION_VAR ignored_tokens
		{
			pParser->DefaultOk();
		}
	;

// the rest of a statement whose reply does not depend on it. It is still read up to the end of the request,
// so that a statement after ';' is an error and is not lost behind an OK
ignored_tokens:
	// empty
	| ignored_tokens ignored_token
	;

ignored_token:
	ident | TOK_SESSION | TOK_GLOBAL | TOK_WRITE | TOK_SELECT | TOK_DISTINCT | TOK_SESSION_VAR
	| TOK_CONST_INT | TOK_CONST_FLOAT | TOK_QUOTED_STRING | TOK_TABLE_IDENT | TOK_QUOTED_NAME
	| TOK_NE | TOK_LTE | TOK_GTE | '=' | '<' | '>' | '(' | ')' | ',' | '.' | ':' | '-' | TOK_OTHER
	;

//////////////////////////////////////////////////////////////////////////

// information_schema.files is always empty, so any condition on it gives the same reply. mysqldump asks it
// with subqueries which the main grammar does not have; only the column names are needed from such a query
select_files:
	TOK_SELECT opt_distinct file_columns TOK_FROM ident '.' ident TOK_WHERE ignored_tokens
		{
			if ( !pParser->IsDb ( $5, "information_schema" ) || !pParser->IsDb ( $7, "files" ) )
				YYERROR;
			pParser->DefaultOk();
		}
	;

opt_distinct:
	// empty
	| TOK_DISTINCT
	;

file_columns:
	ident				{ pParser->m_pStmt->m_dInsertSchema.Add ( pParser->GetString ( $1 ) ); }
	| file_columns ',' ident	{ pParser->m_pStmt->m_dInsertSchema.Add ( pParser->GetString ( $3 ) ); }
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
	table_ident read_or_write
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
	TOK_SHOW fields_or_columns from_or_in table_ident opt_from_db show_filter
		{
			pParser->SetIndex ($4);
			pParser->m_pStmt->m_eStmt = STMT_DESCRIBE;
			pParser->m_pStmt->m_iIntParam = -2; // indicates we want show fields from
		}
	| TOK_SHOW TOK_FULL fields_or_columns from_or_in table_ident opt_from_db show_filter
		{
			pParser->SetIndex ($5);
			pParser->m_pStmt->m_eStmt = STMT_DESCRIBE;
			pParser->m_pStmt->m_iIntParam = -3; // indicates we want show full columns from
		}
	;

from_or_in:
	TOK_FROM | TOK_IN
	;

opt_from_db:
	// empty
	| from_or_in database_ident		{ pParser->ToString ( pParser->m_pStmt->m_sShowDb, $2 ); }
	;

// a table may also be named by words which are kept out of ident, so that SET can tell a scope from a name
sharding_table:
	table_ident
	| scope_word
	| ident ':' scope_word { TRACK_BOUNDS ( $$, $1, $3 ); }
	;

scope_word:
	TOK_SESSION | TOK_GLOBAL | TOK_WRITE
	;

show_sharding:
	TOK_SHOW TOK_SHARDING TOK_STATUS
		{
			pParser->m_pStmt->m_eStmt = STMT_SHOW_SHARDING_STATUS;
		}
	| TOK_SHOW TOK_SHARDING TOK_STATUS sharding_table
		{
			pParser->ShowShardingStatus ($4);
		}
	| TOK_SHOW TOK_SHARDING TOK_MASTER
		{
			pParser->m_pStmt->m_eStmt = STMT_SHOW_SHARDING_MASTER;
		}
	;

//////////////////////////////////////////////////////////////////////////

// statements of MySQL clients where the reply does not depend on the tail, mostly about things that Manticore does not have
show_replies:
	show_reply_head ignored_tail
	;

ignored_tail:
	like_filter
	| TOK_WHERE ignored_tokens
	;

show_reply_head:
	TOK_SHOW TOK_ENGINES		{ pParser->m_pStmt->m_eStmt = STMT_SHOW_ENGINES; }	// its one row, whatever follows
	| TOK_SHOW TOK_TRIGGERS
		{
			pParser->DefaultOk({"Trigger","Event","Table","Statement","Timing","Created"});
		}
	| TOK_SHOW TOK_TRIGGERS from_or_in database_ident
		{
			pParser->DefaultOk({"Trigger","Event","Table","Statement","Timing","Created","sql_mode","Definer","character_set_client","collation_connection","Database Collation"});
		}
	| TOK_SHOW TOK_EVENTS opt_from_db
		{
			pParser->DefaultOk({"Db","Name","Definer","Time zone","Type","Execute at","Interval value","Interval field","Starts","Ends","Status","Originator","character_set_client","collation_connection","Database Collation"});
		}
	| TOK_SHOW function_or_procedure TOK_STATUS
		{
			pParser->DefaultOk({"Db","Name","Type","Definer","Modified","Created","Security_type","Invoker","Comment","character_set_client","collation_connection","Database Collation"});
		}
	| TOK_SHOW TOK_GLOBAL TOK_STATUS		{ pParser->DefaultOk({"Variable_name","Value"}); }
	| TOK_SHOW TOK_SESSION TOK_STATUS		{ pParser->DefaultOk({"Variable_name","Value"}); }
	| TOK_SHOW TOK_FULL TOK_PROCESSLIST		{ pParser->DefaultOk({"Id","User","Host","db","Command","Time","State","Info"}); }
	| TOK_SHOW TOK_PRIVILEGES				{ pParser->DefaultOk({"Privilege","Context","Comment"}); }
	| TOK_SHOW index_or_keys from_or_in table_ident opt_from_db
		{
			pParser->DefaultOk({"Table","Non_unique","Key_name","Column_name","Collation","Null"});
		}
	;

function_or_procedure:
	TOK_FUNCTION | TOK_PROCEDURE
	;

index_or_keys:
	TOK_INDEX | TOK_INDEXES | TOK_KEYS
	;

//////////////////////////////////////////////////////////////////////////

show_tables:
	TOK_SHOW TOK_FULL TOK_TABLES opt_from_db show_filter
		{
			pParser->m_pStmt->m_eStmt = STMT_SHOW_FULL_TABLES;
		}
	| TOK_SHOW TOK_OPEN TOK_TABLES opt_from_db show_filter
		{
			pParser->m_pStmt->m_eStmt = STMT_SHOW_OPEN_TABLES;
		}
	| TOK_SHOW TOK_TABLES from_or_in database_ident show_filter
		{
			if ( pParser->IsDb ( $4, "information_schema" ) )
				pParser->m_pStmt->m_sShowDb = "information_schema";
			else if ( !pParser->IsDb ( $4, "manticore" ) )
				YYERROR;
			pParser->m_pStmt->m_eStmt = STMT_SHOW_TABLES;
		}
	| TOK_SHOW TOK_TABLES TOK_WHERE show_conditions
		{
			pParser->m_pStmt->m_eStmt = STMT_SHOW_TABLES;
		}
	| TOK_SHOW TOK_TABLE TOK_STATUS from_or_in table_status_of show_filter
		{
			pParser->ToString ( pParser->m_pStmt->m_sShowDb, $5 );
			pParser->m_pStmt->m_eStmt = STMT_SHOW_TABLE_STATUS;
		}
	;

//////////////////////////////////////////////////////////////////////////

// the database, or a table of it
table_status_of:
	database_ident
	| TOK_QUOTED_STRING		{ $$ = $1; ++$$.m_iStart; --$$.m_iEnd; }
	;

show_statements:
	TOK_SHOW TOK_QUERIES		{ pParser->m_pStmt->m_eStmt = STMT_SHOW_QUERIES; }
	| TOK_SHOW TOK_VERSION		{ pParser->m_pStmt->m_eStmt = STMT_SHOW_VERSION; }
	| TOK_SHOW TOK_SCHEMAS		{ pParser->m_pStmt->m_eStmt = STMT_SHOW_DATABASES; }
	| TOK_SHOW TOK_CHARSET show_filter		{ pParser->m_pStmt->m_eStmt = STMT_SHOW_CHARSET; }
	| TOK_SHOW TOK_CHARACTER TOK_SET show_filter	{ pParser->m_pStmt->m_eStmt = STMT_SHOW_CHARACTER_SET; }
	| TOK_SHOW TOK_COLLATION show_filter	{ pParser->m_pStmt->m_eStmt = STMT_SHOW_COLLATION; }
	| TOK_SHOW global_or_session TOK_VARIABLES TOK_WHERE show_conditions
		{
			pParser->m_pStmt->m_eStmt = STMT_SHOW_VARIABLES;
		}
	;

//////////////////////////////////////////////////////////////////////////

// conditions on the columns of a SHOW reply
show_filter:
	like_filter opt_show_where
	;

opt_show_where:
	// empty
	| TOK_WHERE show_conditions
	;

// AND binds tighter than OR, so a list is enough
show_conditions:
	show_condition
	| show_conditions TOK_AND show_condition
	| show_conditions TOK_OR { pParser->NextShowOr(); } show_condition
	;

show_condition:
	show_column show_operator show_value				{ pParser->AddShowCondition ( $1, ShowOp_e($2.m_iType) ); }
	| show_column TOK_LIKE show_value					{ pParser->AddShowCondition ( $1, ShowOp_e::LIKE ); }
	| show_column TOK_NOT TOK_LIKE show_value			{ pParser->AddShowCondition ( $1, ShowOp_e::NOT_LIKE ); }
	| show_column TOK_IN '(' show_values ')'			{ pParser->AddShowCondition ( $1, ShowOp_e::EQ ); }
	| show_column TOK_NOT TOK_IN '(' show_values ')'	{ pParser->AddShowCondition ( $1, ShowOp_e::NE ); }
	;

show_column:
	ident
	| TOK_QUOTED_NAME
	| TOK_TABLE_IDENT		// as `Default collation`
	;

show_operator:
	'='				{ $$.m_iType = (int)ShowOp_e::EQ; }
	| TOK_NE		{ $$.m_iType = (int)ShowOp_e::NE; }
	| '<'			{ $$.m_iType = (int)ShowOp_e::LT; }
	| '>'			{ $$.m_iType = (int)ShowOp_e::GT; }
	| TOK_LTE		{ $$.m_iType = (int)ShowOp_e::LTE; }
	| TOK_GTE		{ $$.m_iType = (int)ShowOp_e::GTE; }
	;

show_values:
	show_value
	| show_values ',' show_value
	;

show_value:
	TOK_QUOTED_STRING		{ pParser->AddShowValue ( pParser->ToStringUnescape ( $1 ) ); }
	| TOK_IDENT				{ pParser->AddShowValue ( pParser->GetString ( $1 ) ); }
	| const_int				// a number has no place in the query, only the value
		{
			CSphString sNumber;
			sNumber.SetSprintf ( INT64_FMT, $1.GetValueInt() );
			pParser->AddShowValue ( std::move ( sNumber ) );
		}
	;

like_filter:
	// empty
	| TOK_LIKE TOK_QUOTED_STRING		{ pParser->m_pStmt->m_sStringParam = pParser->ToStringUnescape ($2 ); }
	;


create_database:
	TOK_CREATE TOK_DATABASE database_name opt_database_options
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
	opt_default character_set opt_equal charset_name
	| opt_default TOK_COLLATE opt_equal charset_name
	| opt_default TOK_IDENT opt_equal charset_name		// as ENCRYPTION='N'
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

%%

#if _WIN32
#pragma warning(pop)
#endif
