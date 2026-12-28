# Moving Buddy into the daemon

Status: phases 0 to 9 are done and committed; Buddy is removed. CI passes on `43f58c7d4`: all builds, all functional tests and all integration tests, except the Kafka and DBeaver tests, which run on the image of `main` and need the merge. What is left for later is in section 12. Branch: `feature/buddy-to-daemon`, based on `fe9927dee` of `origin/main`; most checks before 2026-12-24 ran on `d6b1f607f`.
Sources: `src/` of this repo, `../manticoresearch-buddy` at `9b0103ca` (version 4.4.16 and the commits after it), and test runs on a shared Linux server (called dev2 here) against `manticoresearch/manticore:dev` 32.2.27.

Buddy is a PHP process that `searchd` starts next to itself. When a query fails in the daemon, the daemon sends the query and the error text to Buddy, and Buddy tries to answer instead. This document describes how to give the daemon the same abilities itself, so that the PHP process and the bridge between them can be removed. The PHP runtime (`manticore-executor`) stays a package for now, because `manticore-backup` and `manticore-load` run on it (section 12).

**How to write the code: [rules.md](rules.md).** It collects what the core team accepts and rejects in review, with links, and lessons from the first attempt to port a Buddy plugin. Read it before each change.

## 1. Rules for this work

1. **The existing tests are the contract.** A test is never edited to match the new code. If a test fails, the code is wrong until proven otherwise. Tests that check Buddy itself, such as switching a Buddy plugin off, cannot pass without Buddy. They are listed in section 7.3; section 9 says what happens to them.
2. **All behaviour is preserved; the mechanism is not.** This is the main goal. For every feature: what problem was Buddy solving, who relies on it, and which part of the daemon should have solved it. The answer may be a grammar rule, a statement handler, a filter type, an HTTP endpoint, a background task or a new module. **Where the daemon can do it better than Buddy could, it does.** Buddy often takes a detour only because it sits outside: helper tables, polling, several statements instead of one operation. The outcome has to be the same or better; the detour is not copied. Sharding is the main example (section 6.4). What the user sees must not get worse anywhere.
3. **No plugin layer and no query rewriting in C++.** No matching on error text, no regular expressions over SQL, no building SQL strings to send back to ourselves.
4. **Hacks and redundant plugins are not moved, but nothing they achieve may be lost.** A plugin is skipped only with proof: either the daemon already gives the same result, or the plugin does nothing today. If a hack produced a result somebody relies on, that result gets a proper implementation.
5. **Follow the daemon's own patterns, and choose the place first.** Every change starts with the question of where it belongs and how neighbouring code solves the same kind of problem (section 6.2). Use the daemon's parsers, table locks, accumulators, replication commands, coroutines, task manager and permission checks. Section 4 maps each need to the existing part, and [rules.md](rules.md) says how to write it.
6. **Use caches and parallel execution wherever they are safe.** Section 5 has the rules. Results must be identical with caches on and off, and with one thread or many.
7. **Buddy is absent during validation.** Otherwise it silently answers for a missing native feature and the test passes for the wrong reason.
8. **The code must be easy to maintain.** Small functions with one purpose, names that explain themselves, existing helpers instead of copies, no leftovers from Buddy's structure. If a change is hard to explain in a few sentences, simplify it before the audit.
9. **Every change is audited before its commit** (section 6.3).
10. **One change, one commit**, staged by explicit path, on this branch. Edits happen on this machine; builds and tests run on dev2 only (section 8).

## 2. How Buddy works today

1. The daemon runs the statement. For MySQL this is `ExecuteSqlQuery` (`src/netreceive_ql.cpp:1569`), for HTTP `ProcessHttpQuery` (`src/searchdhttp.cpp:2960`).
2. If the result is an error, and nothing was sent to the client yet, the daemon posts JSON with the query, the error text and the user name to Buddy (`BuddyQuery` in `src/searchdbuddy.cpp`). A 403 reply and `/bulk` never go to Buddy (`src/searchdhttp.cpp:3041`). `/cli` always does (`:3013`).
3. Buddy asks 31 plugins in a fixed order whether they recognise the query (`src/init.php`, `QueryProcessor::detectPluginPrefixFromRequest`). Most look for fragments of the daemon's error text.
4. The chosen plugin sends one or more new queries to the daemon over HTTP and returns JSON, which the daemon converts into a MySQL or HTTP reply.

Consequences that matter for the plan:

- **The switch-over can be gradual.** Buddy is only called after an error. Once the daemon handles a statement, Buddy is no longer asked. `/cli` is the exception and switches when its native handler lands.
- **Changing an error message silently switches off a plugin.** This has already happened; see section 3.
- Some daemon code behaves differently when Buddy is running: unknown `@@variables` (`src/searchd.cpp:11091`) and `information_schema` (`src/daemon/system_tables.cpp:114`).

## 3. What the daemon does with and without Buddy

I ran the same statements against two containers of the same image, one with Buddy and one with its files removed. Results that change the plan:

| Statement | With Buddy | Without Buddy |
|---|---|---|
| `ALTER TABLE manticore.t ADD/DROP COLUMN`, `DROP TABLE manticore.t` | fails | fails: `unexpected db 'manticore', only 'system' allowed` |
| `RENAME TABLE a TO b` | fails | fails |
| `CREATE TABLE ... ENGINE=innodb`, quoted or not | fails | fails |
| `SELECT t.id FROM z1 t WHERE t.price=20` | fails | fails: `unknown column: t` |
| `WHERE price='20'`, `WHERE s LIKE 'x%'` on a plain table name | fails | fails |
| `UPDATE` of a full-text field from DBeaver | fails | fails |
| `OPTIMIZE` of a distributed table without `sync=1` | fails | fails |
| `CREATE DATABASE`, `SET SESSION character_set_results`, `SHOW TRIGGERS`, `SELECT manticore.t`, `SELECT t.*`, `version()`, `database()` | works | works |
| `SELECT @@unknown` | error `unknown sysvar` | returns `<empty>` |
| `CREATE TABLE LIKE ... WITH DATA`, `ALTER TABLE RENAME`, auto-schema, `REPLACE ... SET`, fuzzy, autocomplete, `SHOW QUERIES/VERSION/SCHEMAS`, `TRUNCATE`/`FLUSH RAMCHUNK` on a distributed table | works | fails |

So the `Drop` and `AlterColumn` plugins no longer do anything for the forms tried: the daemon's error text changed and they stopped matching. The intent, accepting `manticore.t` as a table name, is still valid. It is a rule in the DDL grammar, in the one of the administrative statements (`TRUNCATE`, `FLUSH`, `FREEZE`, `BACKUP` and others) and for the table of a `JOIN`. `LOCK TABLES`, the table named in `MATCH()` and names inside strings, as in `CALL SUGGEST`, stay without the prefix.

**Buddy needs up to 3 seconds to start or it is disabled.** On the busy dev2 host it missed that limit. Every comparison run must set `MANTICORE_BUDDY_TIMEOUT=60` and check for `[BUDDY] started`.

### Data loss found in the daemon

`PUT /<table>` with a `mappings` body, sent for an existing ordinary table, **drops that table and creates an empty one**, then answers `{"acknowledged":true}`. Reproduced on 32.2.27 without Buddy: 2 rows before, 0 after. Cause: `HttpCompatHandler_c::ProcessCreateTable` (`src/searchdhttpcompat.cpp:1925`) refuses only tables it knows as Kibana tables and calls `DropTable` for all others. Elasticsearch returns `resource_already_exists_exception`. This is a separate bug and the first fix proposed in phase 1.

## 4. Where each kind of behaviour belongs

| Need | Part of the daemon | Reference |
|---|---|---|
| New or extended SQL statement | Main grammar `sphinxql.y`; table definitions `ddl.y`; administrative statements `sphinxql_second.y` | parser chain at `src/searchdsql.cpp:2937` |
| Statements from MySQL clients that need no action | `sphinxql_extra.y`, which already does this for `CREATE DATABASE` and `FLUSH TABLES` | `src/sphinxql_extra.y` |
| Running a statement | `ClientSession_c::Execute` | `src/searchd.cpp:13111` |
| Virtual tables | `ParseInformationSchema` and dynamic tables | `src/daemon/system_tables.cpp` |
| Filter behaviour (type conversion, `LIKE`) | `FixupFilterSettings` and the filter tree | `src/sphinxfilter.cpp:1746` |
| Search options | `ParseOption`/`CheckOption` and `CSphQuery` | `src/searchdsql.cpp:744` |
| HTTP endpoint | `EHTTP_ENDPOINT` and `CreateHttpHandler` | `src/searchdhttp.cpp:2812` |
| Elasticsearch-style URL | `HttpCompatHandler_c::ProcessEndpoints` | `src/searchdhttpcompat.cpp:2070` |
| Fan-out to local and remote tables | `ExecuteN`, `PerformRemoteTasks` and the existing distributed `OPTIMIZE` | `src/coroutine.h:235`, `src/searchdha.h:651`, `src/searchd.cpp:10917` |
| Background and periodic work | `TaskManager::RegisterGlobal`, `ScheduleJob`, `StartJob` | `src/searchdtask.h` |
| Change ordered across a cluster | new `ReplCmd_e` sent with `ReplicateTOI` | `src/accumulator.h:43`, `src/searchdreplication.cpp:810` |
| Permissions | `SqlCheckPerms`, `HttpCheckPerms` | `src/auth/` |

New modules are justified only for autocomplete, fuzzy expansion, backup, shard management, Kafka and chat. Each gets its own `.cpp`/`.h`. Everything else extends an existing file. `searchd.cpp` is large already, so it receives only dispatch code.

## 5. Caches and parallel execution

**Reuse, do not add.** Buddy keeps its own copies of table lists, schemas and a 30-second `min_infix_len` check because it asks over HTTP. The daemon has the live table object, so these caches disappear. Existing caches to use:

- the query cache (`src/sphinxqcache.h:83`), for searches expanded by `fuzzy`. The key must include the expanded words;
- the document store block cache (`src/docstore.cpp:320`), for partial replace, KNN by document id and `REPLACE ... SELECT`;
- the query node cache shared by queries in one batch (`src/searchnode.h:166`), so that `FACET` queries share one fuzzy expansion.

A new cache needs a measurement that shows the cost, a size limit and a defined moment of invalidation. The one likely candidate is word suggestions per table, valid until the table changes.

**Parallel by default where the work is independent:**

| Work | How it is split |
|---|---|
| Fuzzy search | one task per keyboard layout and table; agents in parallel |
| Autocomplete | one task per variant of the last word and per completion that is checked; agents in parallel. The layouts go one after another, because the next one is tried only while there are too few completions |
| `FLUSH RAMCHUNK`, `OPTIMIZE` of a distributed or sharded table | up to 8 local tables at a time; every replica, not only the first |
| Backup | parallel file copy and compression |
| Kafka | one consumer per partition group |

Planned as parallel and left as they are, after measuring on dev2:

| Work | Why |
|---|---|
| `TRUNCATE` of a distributed or sharded table | the local tables go one after another, as they share the accumulator of the session; 32 shards take 3.9 seconds. The nodes work at the same time |
| `REPLACE ... SELECT` | writing takes most of the time, so reading the next page meanwhile would gain little. 300,000 rows take about 10 seconds; with Buddy it was 92 |
| `/metrics`, `information_schema` | 1,000 tables take 0.4 and 0.1 seconds |
| Shard tables of a new table | 100 shards take 1.2 seconds, 8 shards 0.7 |

**Safety checks for each parallel feature:** bounded concurrency; no lock held while waiting for the network; stable result order; first error reported and the rest cancelled; run under ThreadSanitizer; compared with a single-threaded run.

## 6. The work

Size: S is a local change, M touches several functions, L is a new module or cuts across several, XL needs its own design document before code.

### 6.1 Verdict for each plugin

| Plugin | Verdict | What the daemon gets | Size |
|---|---|---|---|
| `EmptyString` | migrate | the remaining `SET` forms: `SQL_SELECT_LIMIT=100`, `SET @x = @@y` | S |
| `CreateCluster` | migrate | `CREATE CLUSTER IF NOT EXISTS`. Buddy hides every error when this is used; only "already exists" may be ignored | S |
| `AlterColumn`, `Drop` | replace | `manticore.t` accepted in all DDL. MySQL type names are left out | S |
| `Alias` | replace | table alias resolved in `WHERE`, `ORDER BY` and `GROUP BY` | M |
| `AlterRenameTable` | migrate | real rename of table files and registration, instead of create, attach and drop | M |
| `AlterDistributedTable` | migrate | replace the definition in one step, instead of drop and create | S |
| `CreateTable` (`WITH DATA`) | migrate | copy under the table lock, unlock on every path | M |
| `CreateTable` (`ENGINE=`) | drop | does not work today. Buddy's version also ignored all columns | - |
| `Truncate`, `Flush`, `Optimize` | migrate | fan-out for distributed and sharded tables with real error reporting | M |
| `Show` | migrate | `SHOW QUERIES`, `VERSION`, `SCHEMAS`, `FULL TABLES`, `TABLES FROM`. Fixed replies for other MySQL statements stay | M |
| `Select` | migrate the intent | `information_schema`, variables, number/string conversion, `LIKE` | L |
| `Replace` | migrate | `REPLACE ... SET ... WHERE id=` and `/_update/` | M |
| `Insert` (auto-schema) | migrate | type inference in the insert path | L |
| `ReplaceSelect` | migrate | `REPLACE INTO ... SELECT` as a streaming statement | L |
| `Knn` | migrate | search by document id | M |
| `CliTable` | migrate | table formatter for `/cli` | M |
| `Metrics` | migrate | `/metrics` from in-memory counters | M |
| `Autocomplete` | migrate | `CALL AUTOCOMPLETE` and `/autocomplete` | L |
| `Fuzzy` | migrate | word expansion in the parsed query tree | XL |
| `Backup` | migrate | `BACKUP` statement; grammar already exists | L |
| `PluginsAuthPermissions` | migrate | permission targets for sources, views and chat models | S |
| `EmulateElastic` | migrate in parts | see phase 6 | XL |
| `Sharding` | redesign | shard management in the daemon | XL |
| `Queue` (Kafka, materialized views) | migrate | consumers and views in the daemon | XL |
| `ConversationalSearch` | migrate | `CALL CHAT` and chat models | XL |
| `ModifyTable` | drop | dead: its check returns false for every input (`Payload.php:105`) | - |
| `Update` | drop | dead for its purpose: it looks for `not found`, the daemon says `can not be updated` | - |
| `Plugin` | drop | installs PHP packages into Buddy | - |
| `Test` | drop | makes Buddy hang on purpose | - |

Also dropped: `OpenSearchDashboards/` and `FindEntityHandler` inside `EmulateElastic`, and `HealthMonitor` and `CleanupManager` inside `Sharding`. Nothing calls them.

### 6.2 Procedure for each plugin

Plugins are moved **one at a time**. The next one starts when the current one is finished and committed.

1. **Behaviour.** List everything the plugin does for a user: statements, options, defaults, limits, results, error texts, side effects. Sources: its code, PHPUnit tests, CLT tests, the manual, and a comparison run with and without Buddy.
2. **Already there?** Mark each item: the daemon does it already, Buddy does it, or it works nowhere today.
3. **Place.** Name the file and function where the daemon should do it, and one existing feature built the same way that serves as the pattern. If two places are possible, write down why one is right. If no place fits, the plugin needs a module, and a short design is written here first (section 9). Check the place against the kinds in [rules.md, section 2](rules.md#2-porting-buddy-features).
4. **Reuse.** List the existing functions, caches and parallel helpers to call. Extract shared code only when the existing function cannot be called as it is.
5. **Tests first**, then the implementation (section 7.2), in changes that each build and pass. Go through the [checklist in rules.md](rules.md#20-checklist) for each one.
6. **Audit** the change (section 6.3), fix what is confirmed, and commit.
7. **Close.** Every item from step 1 is covered by a passing test on the image without Buddy, or listed as an open decision. Only then is the plugin marked done or skipped.

The large pieces have a written design in section 6.4. For the others the entry of the phase and the commit message hold what was decided.

Order, from small and independent to large. Later plugins use what earlier ones build:

| # | Plugin | Place in the daemon | Existing pattern to follow |
|---|---|---|---|
| 1 | `EmptyString` | `sphinxql_extra.y`, `sphinxql_second.y`, `HandleSetLocal` | `create_database`, `set_transaction`, the list of ignored variables |
| 2 | `AlterColumn`, `Drop` | table name rule in `ddl.y` | `manticore.` prefix in `sphinxql.y` |
| 3 | `CreateCluster` | `ddl.y`, cluster creation | `CREATE TABLE IF NOT EXISTS` |
| 4 | `Alias` | column name resolution in the main parser | `SELECT t.id`, which already resolves the alias |
| 5 | `AlterDistributedTable` | `ddl.y`, distributed table registration | `CREATE TABLE type='distributed'` |
| 6 | `Truncate`, `Flush`, `Optimize` | their handlers in `searchd.cpp` | `HandleMysqlOptimize` with `sync=1` |
| 7 | `AlterRenameTable` | `ddl.y`, `searchdconfig.cpp` | `ATTACH TABLE`, `IMPORT TABLE` |
| 8 | `CreateTable` | `ddl.y`, `searchdconfig.cpp` | `CREATE TABLE LIKE`, `IMPORT TABLE` |
| 9 | `Show` | `show_what` in `sphinxql.y` | `SHOW DATABASES`, `SHOW THREADS` |
| 10 | `Select` | `system_tables.cpp`, `sphinxfilter.cpp`, variables | `@@system` tables, existing filter types |
| 11 | `Replace` | `sphinxql.y`, insert path | `UPDATE ... SET`, `REPLACE ... VALUES` |
| 12 | `Insert` | `sphHandleMysqlInsert` | `CreateNewIndexConfigless` |
| 13 | `ReplaceSelect` | `sphinxql.y`, insert path | `SELECT` and accumulator commits |
| 14 | `Knn` | `knn_item` in `sphinxql.y`, JSON parser | KNN by text, which also resolves a vector first |
| 15 | `CliTable` | `searchdhttp.cpp` | `/cli_json` |
| 16 | `Metrics` | `searchdhttp.cpp` | `SHOW STATUS` |
| 17 | `Autocomplete` | new module, `CALL` dispatch | `CALL SUGGEST` |
| 18 | `Fuzzy` | query tree, before distribution | `expand_keywords` |
| 19 | `Backup` | new module, `STMT_BACKUP` | `FREEZE`, cluster file transfer |
| 20 | `EmulateElastic` | `searchdhttpcompat.cpp` | existing Kibana handlers there |
| 21 | `Sharding` | new module next to `searchd_shard.cpp` | replicated cluster commands |
| 22 | `Queue` | new module | `TaskManager` tasks |
| 23 | `ConversationalSearch` | new module, `CALL` dispatch | auto-embeddings library |
| 24 | `PluginsAuthPermissions` | `src/auth` | existing `GRANT` targets; follows 22 and 23 |

"Pattern to follow" is a starting point from reading the code; step 3 confirms or changes it.

Skipped as redundant: `ModifyTable`, `Update`, `Test`, and `Plugin`. The table of plugins above gives the reasons, and the comparison of every branch in phase 9 confirmed them.

### 6.3 Audit before each commit

The audit is done by a separate reviewer who did not write the code. The reviewer gets the task, the diff and [rules.md](rules.md), but not the author's reasoning or opinion of the result.

1. **Questions for the reviewer.** Is the behaviour correct, including empty input, limits, errors, missing permissions, concurrent use, and distributed and cluster tables? Is any existing behaviour lost? Are locks, lifetimes and waiting safe? Is this the right place, and does it reuse what exists? Is it simple to read and maintain? Would the test fail without the change?
2. **Form of a finding.** File and line, the exact input or sequence that goes wrong, the wrong result, and the code that proves it. Style preferences and "could be a problem" are not findings.
3. **Checking.** The author opens the code for every finding and tries to disprove it, by reproducing it on dev2 where possible. Only confirmed findings are fixed. Rejected ones are reported with the reason.
4. **After a fix**, build and run the tests again. If the fix changed the logic, the audit is repeated on the new diff.
5. **Commit** when the tests pass and no confirmed finding is left.

### Phase 0. Baseline

- [x] Baseline build of `d6b1f607f` on dev2: passed on 2026-12-23, 15 minutes with 12 CPUs.
- [x] An incremental build works: 55 seconds after changing one file.
- [x] Build two test images from the same binaries: one with Buddy, one with the `manticore-buddy` directory removed.
- [x] Run all CLT tests on both. Record three lists: passes on both, passes only with Buddy (**this is the work list**), fails on both (not ours).
- [x] Assign every test in the work list to a phase below. A phase is done when all its tests pass on the image without Buddy. Replaced by a simpler rule: the whole list runs on the daemon without Buddy, and every file that fails there but not with Buddy is explained in section 7.3, 9 or 11.
- [x] Turn the statement comparison from section 3 into a repeatable check. Each statement of that table is now part of a functional or CLT test.

### Phase 1. Statements and grammar

- [x] Fix the `PUT /<table>` data loss, with a new test (`test_553`).
- [x] DDL: accept `manticore.` like the main grammar does (`DdlParser_c::AddTableOfDb`, tests in `test_429`).
- [x] The logic of `EmptyString`: the statements it accepts for MySQL clients work through the grammars. Its prefix matching is not moved: a statement with something wrong after a known beginning is an error now. Tests in `test_429`.
- [x] `CREATE CLUSTER IF NOT EXISTS`: the check is made in `ClusterCreate` under the lock of cluster operations. Test: `replication/test-create-cluster-if-not-exists.rec`.
- [x] Table alias in every part of a query, also for remote agents and `UPDATE`. Code: `ResolveTableAliases` in `src/searchdsql.cpp`. Tests: `test_550`, `core/test-table-alias-remote.rec`.
- [x] `ALTER TABLE ... RENAME` with external files. Refused for sharded tables and tables of a cluster. Code: `src/daemon/table_ops.cpp`. Tests: `bugs/4176-rename-rt-externals.rec`, `core/test-rename-*.rec`.
- [x] `ALTER TABLE` for distributed tables; `CREATE TABLE LIKE ... WITH DATA`, which freezes the source and copies its files, so no acknowledged row is missing while writes go on. Tests: `core/test-copy-*.rec`, `core/test-alter-table-distributed.rec`.
- [x] `TRUNCATE`, `FLUSH RAMCHUNK` and asynchronous shard `OPTIMIZE`, based on `HandleMysqlOptimize`. Buddy ignores errors, reaches only the first replica and loses `WITH RECONFIGURE` and `cutoff`. None of that is copied.
- [x] `SHOW` statements. Code: `src/daemon/show_mysql.cpp`. `SHOW QUERIES` reads the same data as `@@system.sessions` and lists backups that run with `async=1`. Tests: `test_560`, `expected-errors/buddy-plugin-show.rec`.

### Phase 2. Selects from tools and BI clients

- [x] `information_schema.tables`, `.columns` and `.schemata` are virtual tables that support normal filters, grouping, `LIKE`, `count(*)` and `count(distinct)`. They list only tables the user can read. Code: `src/daemon/information_schema.cpp`. Tests: `test_560`, `core/test-information-schema-auth.rec`.
- [x] Variables: those from Buddy's `mysql_vars.json` are in `src/daemon/mysql_vars.cpp`; an unknown one is the error `unknown sysvar` without Buddy too. Test: `test_429`.
- [x] A string such as `'20'` is converted to a number when the column is numeric, for SQL queries only; `'abc'` is an error.
- [x] `LIKE` and `NOT LIKE` on string and JSON attributes with `%` and `_`; `CONTAINS()` and `COALESCE()` in `WHERE`. A missing JSON key counts as an empty string in `COALESCE(j.key,'')`. Buddy gave an error for `COALESCE`.
- [x] Any other select form that a work-list test needs, implemented in the expression parser. Left as it was with Buddy: `count(nosuchcolumn)` counts the rows.

### Phase 3. Writing and KNN

- [x] **Partial replace.** `REPLACE INTO t SET a=1 WHERE id=1` in `sphinxql.y:1990` and `/_update/`. The stored row is read and written under one lock per document, so two partial replaces at once keep both changes; Buddy's version lost one. The lock is among partial replaces of one node only: an `UPDATE`, a full `REPLACE` or a `DELETE` of the same document between the read and the write is overwritten, and so is a write on another node of a cluster. The manual says so. The error for text fields that are not stored is kept.
- [x] **Auto-schema.** Code: `src/daemon/autoschema.cpp`. SQL, `/insert`, `/replace` and `/_bulk` create a missing table when `auto_schema` is on (the default) and the user has the schema permission. `/_bulk` looks at all documents of the request before it creates the table. A `/_bulk` body may end without a newline when `auto_schema` works, as with Buddy; in plain mode and with `auto_schema=0` it is an error. The unit tests of Buddy became `src/gtests/gtests_autoschema.cpp`. Test: `test_565`.
- [x] **REPLACE INTO ... SELECT.** Code: `src/daemon/replace_select.cpp`. Pages of 1000 rows are read with the scroll feature, ordered by `id`, and each page is written as one `REPLACE`. Buddy paged with `LIMIT/OFFSET`, which can skip or repeat rows during writes and slows down with size. A `JOIN` is still paged that way, as several of its rows have one `id`. A KNN or hybrid search and an order which scrolling does not know (a JSON key, `RAND()`, five columns) run once, and all their rows wait in memory. Buddy ran a KNN search again for each page, and with quantized vectors it stored 4,598 (`8bit`) and 5,489 (`1bit`) of 8,000 rows in a test. A table or agent of the source which gives no result stops the copy with an error. `max_query_time` is refused, as a page which ran out of time looks like the last one. Tests: `test_566`, `core/test-replace-select-pages.rec`, `data-manipulation/test-replace-into.rec`, `buddy/test-replace-select-no-fallback.rec`.
- [x] **KNN by document id.** Grammar at `sphinxql.y:793`, `doc_id` in the JSON parser. Resolve the vector before the search; for distributed tables the coordinator fetches it first. Keep `ef`, oversampling and rescore, which Buddy loses over HTTP.

### Phase 4. HTTP output

- [x] `/cli` table output: borders, multi-line cells, wide characters, `N rows in set` and error lines, as in `TableFormatter.php`.
- [x] `/metrics` with the same metric names, types and labels as `metric_definitions.json`, built from `BuildStatus` (`src/searchd.cpp:2801`).
- [x] Telemetry: same opt-out settings, same fields, sent by a scheduled task through the existing curl code. The counters `plugin_*`, one for each use of a Buddy plugin, are gone with the plugins.

### Phase 5. Suggestions and fuzzy search

- [x] Split `CALL SUGGEST` and `CALL KEYWORDS` into functions that C++ code can call, without going through a result set.
- [x] Check and fix suspected problems in distributed suggestions, found by reading only: words from plain tables may be merged because their hash is 0 (`src/sphinx.cpp:13906`), and failures of agents may be ignored. Both were true, and the first is fixed. For the second nothing changes: `CALL SUGGEST` and autocomplete use what the other nodes give and say nothing about an agent which did not answer. `core/test-distributed-agent-timeouts-fanout.rec`, a test from before the migration, records that. A fuzzy search reports the agent through the search itself.
- [x] Embed the keyboard layout data (17 layouts, 35 KB).
- [x] **Autocomplete** as a module, with `CALL AUTOCOMPLETE` and `/autocomplete` as thin front ends. Count characters, not bytes: Buddy's lengths are wrong for Cyrillic.
- [x] **Fuzzy search**: options `fuzzy`, `distance`, `preserve`, `layouts`, `force_bigrams` and `quorum`. Replace each word of the query text with its variants before the search is distributed. SQL and JSON use the same code.
- [x] Design first: does the coordinator send the variants to agents, or does each agent expand on its own? The first gives the same variants everywhere but changes the protocol between daemons.

### Phase 6. Backup and Elasticsearch-compatible API

- [x] **Backup.** Code: `src/daemon/backup.cpp`. Each table is frozen, copied, checked and unfrozen by itself. The manifest is written last, so a directory without it is an incomplete backup. A missing config file is an error. While a table is frozen by a backup and was written to, a second `BACKUP` of it is refused: the old tool lost those rows without a message, and waiting could block two backups on each other. Tests: `test_580`, `core/test-backup-statement.rec`, `replication/test-join-frozen-written-table.rec`.
- [x] **Mappings and templates**, including `knn_vector`. Code: `src/daemon/es_meta.cpp`.
- [x] **Saved objects and aliases.** One storage, the tables `system.kibana_*`, which keep what Buddy has written to them. Code: `src/daemon/es_entities.cpp`. Tests: `http-interface/test-es-kibana-upgrade.rec`, `test-es-kibana-import-and-tables.rec`.
- [x] **_field_caps**, **_cat**, **_resolve**, **_mget** from live table data, without the `FLUSH RAMCHUNK` that Buddy runs on a read. `_field_caps` lists the members of a JSON column which the first 100 documents have, and, when the column has a secondary index, up to 100 further ones from that index and from the rows which are still in memory. Test: `http-interface/test-es-buddy-routes.rec`.
- [x] **Fixed replies**: those for cluster settings and plugins are data in `src/http/es_replies.h`; licence and nodes are built in `src/daemon/es_meta.cpp`, as the second one has the version and the address.
- [x] **Nested aggregations**, for every JSON search and not only for Kibana. Code: `src/sphinxjsonquery.cpp`, `src/daemon/search_handler.cpp`. Tests: `http-interface/test-es-nested-aggs-*.rec`.

### Phase 7. Sharding

The daemon had the shard table type, routing of writes and reads, `DESCRIBE` and `SHOW CREATE TABLE` (`src/searchd_shard.cpp`). What was missing: creating and dropping with `shards=` and `rf=`, placement, reaction to node loss, and `SHOW SHARDING STATUS/MASTER`.

Buddy keeps a queue of SQL strings in `system.sharding_queue` and checks it every second. This is replaced by the design in section 6.4: the layout belongs to the sharded table itself, nodes agree on it through ordered replication commands, and there are no helper tables.

- [x] Design (section 6.4), covering node loss, node return, `rf=1`, interrupted moves and clusters where some nodes still run Buddy.
- [x] Grammar for `shards`, `rf`, `timeout` and cluster prefixes; create and drop, on one node and in a cluster (`src/daemon/sharding_ddl.cpp`, `sharding_recovery.cpp`, `sharding_cluster.cpp`).
- [x] Placement: Buddy's algorithm in `src/daemon/sharding_placement.cpp`, its unit cases in `src/gtests/gtests_sharding.cpp`.
- [x] Rebalance and recovery (`src/daemon/sharding_rebalance.cpp`). The cases of a node which is lost, returns or is stopped in the middle of a move are in `test/clt-tests/sharding/regression`.
- [x] `SHOW SHARDING STATUS` and `MASTER`, from what the nodes have (`src/daemon/sharding_show.cpp`).
- [x] Take over tables created by Buddy (`src/daemon/sharding_takeover.cpp`, its planning in `sharding_takeover_plan.cpp`).

Known errors that are not copied: `CREATE` can report success after a failed step (`Operator.php:305`); rollback runs on the wrong node (`Queue.php:576`); a failed rebalance is not retried (`Operator.php:143`).

### Phase 8. Kafka and chat

- [x] **Kafka sources and materialized views.** The Kafka offset is committed only after the destination table has the rows. Buddy cleared the buffer even when the insert had failed (`Workers/Kafka/View.php:123`) and forgot a failed batch (`Batch.php:65`), so messages could be lost. Code: `src/daemon/kafka_source.cpp`, `kafka_consumer.cpp`. Tests: `integrations/kafka` (the missing destination is in `test-integration-kafka-branches.rec`), `core/test-kafka-*.rec`.
- [x] **Chat**: chat models, history, routing, retrieval through the daemon's own KNN and hybrid search, and the request to the language model. Code: `src/daemon/chat*.cpp`, `llm_client.cpp`. Tests: `test_598`, `core/test-chat-*.rec` with a local model server.
- [x] Permission targets for chat models, sources and views. `CheckAuthTargetForBuddy` is gone.

### Phase 9. Remove Buddy

Starts only when the whole work list passes without Buddy.

- [x] `searchdbuddy.*`, all `HasBuddy` branches, the session flags, the `system.buddy` user and token, the extra HTTPS listener and `--with-buddy` are deleted.
- [x] `buddy_path` is a removed setting: the daemon starts, and a warning says that the key does nothing any more.
- [x] Packaging: `deps.txt`, `CommonRpm.cmake`, `CommonDeb.cmake`, `dist/`, the installer, the Windows installer (no more Docker) and the CI workflows. An upgrade removes an installed `manticore-buddy` package. `manticore-executor` stays: `manticore-backup` and `manticore-load` need it (section 12).
- [x] Documentation: the English pages. The Chinese and Russian ones are translated from them later.
- [x] Before anything is removed: go through every branch of every Buddy plugin (`hasMatch`, `matchError`, the handlers) and compare the reply with that of the daemon. List each branch with its test, or with the reason why it is dropped. Done in seven comparisons with about 800 rows, which were working notes and are not in the repository; those with a difference were checked again after the last merges. What stays different is in section 9.
- [x] `system.sharding_table` and `system.sharding_state` on a node with tables of Buddy from before the upgrade. Until the tables are taken over, a query reads them, as in the released version: only they have the layout then. The take-over removes them, and from then on the views of the daemon answer. Checked with data written by the original daemon and Buddy: on one node the views answer right after the start, on a node of a cluster whose other node is missing the old tables stay.
- [x] The builds of CI: Windows x64, Linux debug, Linux release (x86_64 and aarch64) and FreeBSD with all their programs, on the test server with the containers and settings of CI. The unit tests and the functional suite also pass on the debug build, with asserts on; the four functional tests which fail (241, 309, 310, 311) fail with the original daemon too.
- [x] The first full run in CI, on 26 December 2026: 478 of 483 integration tests pass, among them the ten tests `mcl/auto-embeddings-*.rec` and `buddy-plugins/test-conversational-advanced.rec`, which need the keys of the test accounts.
- [x] `buddy-plugins/test-conversational-{basic,intent}.rec` failed in that run and in the next one: the language model took two questions for small talk, so nothing was searched. With Buddy it searched in all 14 runs looked at. The request which asks the model whether to search listed the fields of its function in another order. A model fills them in the order given. Buddy sent them sorted by name, so the model wrote its reason before it chose the route; ours asked for the route first. The order is now the one of Buddy, and `"strict": false`, which was missing too, is sent. Both tests pass in CI since then, in the third full run, where all 483 integration tests passed. The same code is covered without a key by `core/test-chat-*.rec`, which use a small local server in place of the model.
- [x] Two jobs of the nightly workflow stay red on the pull request until the merge: "Test DBeaver integration" and, in "Test Kafka integration", `test-integration-kafka-branches`. They run the tests of this branch with the published image of `main`, which still has Buddy. Both tests pass with a build of this branch.

### 6.4 Designs of the large parts
#### backup

What the user gets: `BACKUP [TABLE|TABLES a, b] TO path [OPTION async=1, compress=1]` answers with one column `Path`, and the `manticore-backup` tool restores the result.

- **Place.** `src/daemon/backup.cpp`; one dispatch line in `ClientSession_c::Execute`. The `backup` rule in `sphinxql_second.y` keeps the path as written and the options.
- **Reuse.** The per-table part of `FREEZE` and `UNFREEZE` is extracted from its handlers and called from both. Versions come from the getters behind `searchd --version`.
- **Steps.** Create the directory; check tables; copy config and state; freeze all tables; flush attributes; copy the files of the tables in parallel with a fixed bound, and unfreeze each table when its files are done; write `manifest.json` last. A backup without a manifest is incomplete by definition.
- **Locks and threads.** A freeze is held by an object that releases it on every path. Copying and compression run on their own small thread pool, never on search threads. No table lock is held while copying: a frozen table does not change its files.
- **Failures.** The first error stops the copy, all tables are unfrozen and the error is returned. For `async` it goes to the log and the job disappears from `SHOW QUERIES`.
- **Better than before.** The physical tables of a sharded table are copied too; today their data is missing from the backup.
- **Tests.** Backup and restore with the tool, compressed and not; a table dropped during the copy; an unwritable path; permissions; a table already frozen by the user stays frozen.

#### Elasticsearch-compatible requests

- **Place.** Routes in `HttpCompatHandler_c::ProcessEndpoints`, before the rule that treats every `GET` as a table name. Storage of saved objects, aliases and templates, and the replies built from table data (`_cat`, `_field_caps`, `_resolve`, `_mget`), go to separate files next to it.
- **Storage.** The tables `system.kibana_entities`, `system.kibana_aliases` and `system.kibana_templates` stay, with the same columns and document ids, so existing installations keep their objects. Values are written through the insert path as values, never as SQL text.
- **Permissions.** Checked for the index named in the request before a `system.` table is touched. Lists show only tables the user can read.
- **Replies.** Where a test in the CI list expects a reply, that reply is the contract, including `PUT /_template/<name>` with `mappings`. Fixed replies are data files in `src/http`, as `log_management.h` is.
- **Nested aggregations.** `JsonAggr_t` gets children. For every level one grouped query runs over the grouping columns of that level and the levels above it, in one batch, as facets do today. The reply is assembled from parent to child. Bucket kinds that exist on one level (terms, histogram, date histogram, ranges) work on every level, except `terms` over a multi-value attribute: the daemon can not group by several keys when one of them is such an attribute. With Buddy it was an error too, except for one level with a metric in it: that reply had the values of a document as one key and wrong sums. The manual names the limit. The number of buckets per level and the depth are limited.

#### sharding

What the user gets: the same statements, options, errors, table names and data. What gets better: a sharded table appears on all nodes at once or not at all, a failed step is reported, and nothing has to be polled.

Buddy keeps the layout in three tables, a queue of SQL text, a heartbeat every second and an elected master, because it sits outside the daemon. None of this is moved. The daemon already has what is needed: the table type `shard` (`ShardIndex_c`) with its own meta file, tables owned by a cluster and copied to joining nodes, cluster commands with total order, and the list of living nodes from Galera.

- **The layout belongs to the table.** `ShardIndex_c` and its meta file (`SaveShardMeta`) get the layout: nodes, shards, replica count, a version number, and during a change the target layout. There is no second copy of this state.
- **The table is a member of the user's cluster,** as a distributed table can be today. A joining node receives it on the normal way (`SendClusterIndexes`), which is extended to this type. Sent are the schema, the settings with their files, the current and the target layout, not the agent list: each node derives its own local and remote parts. A table that is prepared but not active yet has an empty current layout and is sent too. Statements on such a table work with and without the cluster prefix, as today.
- **A change has two ordered commands and an ID.** *Prepare* stores the target layout under a new change ID. It is refused if the layout it was computed from is no longer the current one, or while the table has a target, unless the command names the change it replaces: a rebalance which no longer fits, because another node was lost, gets a new target this way. *Activate* switches the definition to the target; *cancel* removes a table which was never activated. The target of a rebalance is never cancelled, only replaced or reached. Both name the change ID and do nothing for any other. Galera does not report a refusal to the sender, so the sender reads the stored ID after the command and stops with an error if it is not its own. Reads and writes use the old definition until the switch.
- **Doing the work.** The replicated command only stores state and starts a job; it takes no cluster lock and waits for nothing. The job brings the node to the target: create a shard table, or join the shard's cluster. Each step compares wanted and present state, so it can be repeated after a restart. A node makes its shard tables and joins the shard clusters one after another: cluster operations of a node exclude each other, and a plain table takes about 5 milliseconds. The nodes work at the same time.
- **Dropping old shards.** Only after every living node has confirmed that it uses the new definition and that its writes with the old one are finished. A shard cluster is deleted by one node, one cluster at a time. If a command fails on one node only, that node rejoins the user's cluster with a full state transfer, as for `BULK_IMPORT_ATTACH`.
- **Waiting.** The node that leads the change asks each living node with one cluster API request, answered when that node is done or has failed. No polling, and no lock is held while waiting.
- **CREATE** is prepare, wait, activate. On an error or timeout it is cancel, and nothing is left behind. **DROP** is one ordered command; nodes then remove their shards and shard clusters nobody uses. It is refused, as today, unless the cluster is primary, synced and all its members are reachable.
- **Losing and adding nodes.** The view change of Galera is the trigger. The first node of the primary view in sorted order leads the change, after a short grace period so that a brief disconnect moves no data. If it is lost, the next one continues from the stored target or cancels it. A node without a primary view changes nothing. `SHOW SHARDING MASTER` shows the leading node.
- **Data safety.** With `rf>=2` an old replica is removed only after the new one is synced and active everywhere. With `rf=1` a shard moves only between living nodes, and nothing moves while a node is lost.
- **Restarting a shard cluster that lost its majority.** Only while the user's cluster is primary, and only from a replica that surely has all writes: one that has been running since the last time the shard cluster was primary, or, if all replicas are reachable, the one with the highest sequence number. Otherwise the shard stays read-only and the log says why.
- **Returning nodes.** The layout records for each shard the version in which its set of nodes last changed. A local shard table and its cluster carry the version they were made for. A returning node compares the two for each shard: equal means the shard is valid and stays; older means other nodes have taken over, so the node removes its copy before it joins anything, even if the name is the same. A copy is removed only if the current layout has a living, synced replica of that shard elsewhere.
- **Placement.** Buddy's algorithm, with its unit cases in `src/gtests`. Shard tables keep their names `system.<table>_s<N>`, shard clusters theirs.
- **What replaces the three tables.** `SHOW SHARDING STATUS` is built from the layout and the answers of the nodes. For scripts that read them, `system.sharding_table` and `system.sharding_state` (rows `node:*` and `master`) are read-only views computed on request, like `information_schema`. `system.sharding_queue` disappears.
- **Upgrade.** Layouts of tables created by Buddy are read once from its tables into the table's own meta. Buddy's tables are removed only after every node of the cluster has stored its layouts. Nodes of the released version and of this one form no cluster, so an upgrade is a stop of all nodes and a start with the new version.
- **Log lines** that the tests look for keep their text.
- **Failure cases to test.** Node lost before, during and after a change; the leading node lost between prepare and activate; two CREATEs of one table at once; a late activate or cancel of an older change; a node that returns with old shards of the same name; one replica stopped, writes to the other, that one lost, the first returns; a full cluster restart; a cluster without a majority; `rf=1` with a dead node; CREATE that fails on one node leaves nothing; DROP with a stopped node is refused. All have a test but one: a late activate or cancel can not be made to happen on purpose from outside, as the commands have one order in the cluster. The check of the change ID covers it (`GetPreparedTable()`).

#### Kafka

- **Place.** `src/daemon/kafka_source.cpp` for statements and state, `kafka_consumer.cpp` for consuming. `librdkafka` is a module of the daemon, loaded when the first source needs it, as Galera is.
- **State.** The system tables of Buddy stay, with their columns: grants name them. The buffer table stays, because the view's `SELECT` runs over it.
- **Consuming.** One background thread per consumer waits for Kafka. The work on a batch runs in the daemon's coroutines: write the batch to the buffer, run the view's parsed query, write the rows to the destination, commit the offset, empty the buffer. The offset is committed only after the destination has the rows. A failed batch is tried again after a growing pause and is visible in the log.
- **Consistency.** Delivery is at least once. Rows with an `id` are replaced, so a repeated batch does not duplicate them.
- **Permissions.** As today on the system tables, and also `WRITE` on the destination when the view is created.
- **Stopping.** Suspend, drop and shutdown stop the consumer between batches and leave the consumer group.
- **Clusters.** Consumers run where the source was created. The definition is not replicated, as today.
- **Test that cannot pass as written.** `integrations/kafka/test-integration-kafka-auth.rec` waits for the text of Buddy's HTTP request in the log. That wait is a wait for Buddy, so it is replaced when Buddy is removed.

#### chat

- **Place.** `src/daemon/chat.cpp` for the statements, models and history, `llm_client.cpp` for the requests to the language model through the daemon's curl code.
- **State.** `system.chat_model_<name>` and `system.chat_history_<name>` stay as they are.
- **Flow.** The same steps, limits, prompts and errors as in Buddy. Retrieval fills a search query object directly; no SQL text is built from user input.
- **Threads.** The request to the language model is awaited by a coroutine without holding a table or a worker thread. The timeout of the model limits it, and closing the client connection ends it.
- **Secrets.** `api_key` never appears in replies, logs or error texts.
- **Tests.** A small local server plays the language model, as the existing tests do.

## 7. Tests

### 7.1 What exists

| Suite | Size | Use |
|---|---|---|
| CLT, `test/clt-tests` | 434 `.rec` files, 72 of them for sharding, 54 in `buddy-plugins` | main contract |
| Main functional suite, `test/test_*` | 553 directories | must stay green; protects the parsers |
| C++ unit tests, `src/gtests` | 22 files | home for ported unit cases |
| Buddy's PHPUnit tests | 688 test functions | source of edge cases: type inference, placement, fuzzy, column validation |

67 CLT tests start the daemon through `base/start-searchd-with-buddy.recb`. Others use Buddy without naming it, which is why phase 0 measures instead of searching for names.

### 7.2 For each change

1. Find the CLT tests and PHPUnit cases for the feature and write down the intended behaviour.
2. Settle the place (section 6.2). Port the unit cases to `src/gtests` or a new `.rec` **before** the code, and see them fail.
3. Implement; build on dev2; run the feature's tests on the image without Buddy.
4. Run the same tests on the image with Buddy, to be sure that nothing depends on which one answers.
5. Run the neighbouring groups. Grammar changes run the whole main suite.
6. Test the limits: empty input, first and last allowed value and one beyond, missing table, missing permission, concurrent execution, distributed and cluster tables.

### 7.3 Tests that check Buddy itself

These cannot pass without Buddy, whatever the daemon does. Start blocks are replaced by a normal start; the rest is removed in phase 9 (section 9):

- `base/start-searchd-with-buddy.recb` and the other start blocks that wait for `[BUDDY] started` in the log
- `buddy-plugins/test-enable-disable-buddy-plugin.rec`, `test-skipping-plugin-loading.rec`
- `buddy/test-log-level-buddy-sync.rec`, `test-buddy-protocol-validation.rec`, `test-manticore-version-in-telemetry.rec`
- `expected-errors/test-character-transformation-when-sending-to-buddy.rec`
- `http-interface/show-version-http.rec` and `show-version-trailing-semicolon.rec`, which expect a `Buddy` row
- `test-configuration/test-buddy-max-connections-configuration.rec`, `bugs/5134-vip-buddy-client-count.rec`

Phase 0 completes this list.

### 7.4 Checks beside the test suites

- **Statements people really sent.** 800 sessions: the examples of the manual, the scripts of other projects on dev2 and old query logs. They ran against the original daemon with Buddy and against this one, first from one client and then three times from 8 clients at once. No crash. The replies which differ are other error texts, or statements at which the original daemon closed the connection and this one answers.
- **Many statements at once on the same few tables.** 12 mixes of inserts, deletes, updates, `ALTER`, `ATTACH`, `TRUNCATE`, `FREEZE`, `FLUSH RAMCHUNK`, `OPTIMIZE`, `DROP` and searches, about 2 million statements for each build, and a part of them with AddressSanitizer. This found hangs and crashes between writes and `ALTER`, `ATTACH`, `FREEZE` and `DROP`. Most of them are in the original daemon too. All are fixed here, with `core/test-concurrent-table-changes.rec` as their test.
- **Random requests** in SQL and JSON with AddressSanitizer. This found the faults which `http-interface/test-es-bad-requests.rec` now covers.
- **The integration tests with one worker thread, and with the query cache off.** With one thread, 13 tests fail on the original daemon too, because they block the only thread or print the setting. The run also found that nodes hang when as many clusters write as there are worker threads: a write waits inside Galera on a worker, and the earlier write of another node needs a worker to finish. A sharded table has a cluster for each set of nodes, so the original daemon hangs for good with 3 nodes of 2 threads and 4 clients which update such a table. Here a write waits on a thread of its cluster, and the speed of replicated writes is the same. Test: `sharding/regression/test-cluster-sharded-one-worker.rec`.

## 8. Working on dev2

Everything lives in `~/buddy-native` on the server; other directories and containers there are not touched.

| Path | Content |
|---|---|
| `src/` | clone of this repo at the branch's base commit, `mcl` at the tracked commit |
| `bin/build.sh` | builds `searchd`, `indexer` and `indextool` in the toolchain container, limited to 12 CPUs and 14 GB |
| `bin/probe.sh`, `bin/probe-more.sh`, `bin/probes*.sql` | statement comparison from section 3 |
| `cache/` | downloaded build dependencies, kept between builds |

For each change:

1. Edit here.
2. Copy changed files to dev2. Comparing content instead of dates keeps unchanged files untouched, so only what changed is rebuilt:
   ```bash
   git ls-files -z | rsync -rlp --checksum --from0 --files-from=- ./ dev2:buddy-native/src/
   ```
   New files must be staged first, and deleted files removed on dev2 separately.
3. Build and test there (section 7.2).
4. Commit here, naming each file. `git add -A` is not used: `mcl` and several untracked files in this directory do not belong to this work.

To save time: keep the build directory and dependency cache, build once per change and test many times, and run CLT tests in parallel containers. dev2 had 19 GB of free memory when checked, so start with 4 test containers at a time. Cluster and performance tests run alone.

## 9. Decisions

Nothing is open.

- **Own design.** This work follows its own design, from scratch. Pull request #5177 and the documents attached to it are used as experience, not as binding rules.
- **Logic, not mechanism (was D7).** A plugin that is useless as code is not moved as it is. What it achieves is preserved, and the existing tests pass.
- **Following from that:** fixed replies for MySQL statements stay (D5), and telemetry stays with the same data and opt-out (D6). MySQL type names in DDL are left out, because they do not work today (D4).
- **Place and design (was D8 and D9).** The place is chosen per plugin in step 3 of section 6.2. Design decisions are delegated to whoever does this work, including Kafka, sharding, the Elasticsearch API, backup, metrics and `/cli`. Each large one gets a written design in this file before code: place, existing parts reused, locks and threads, failure cases, tests. `/metrics` and `/cli` turned out small enough to do without. It is checked against [rules.md](rules.md) by a separate reviewer.
- **Kafka (was D1).** Consumers live inside `searchd`. `librdkafka` is loaded only when a source exists.
- **Chat (was D2).** It is part of the behaviour to preserve, so it moves too, last. Requests to language models go through the curl code the daemon already has, outside search threads.
- **Tests of Buddy itself (was D3).** They are removed together with Buddy, in phase 9, in a separate commit.
- **Blocks that start the daemon with Buddy.** They are replaced by a normal start. The content of the tests that use them stays exactly as it is.
- **Buddy's internal sharding tables are not kept.** Decided by the user: the outcome of sharding must be the same or better, the tables behind it are not needed. Two tests print lists that contain these tables: `SHOW TABLES FROM SYSTEM` in `sharding/replication/test-distributed-inserts-with-replication.rec` and `cluster_c_indexes` in `sharding/replication/test-data-manipulation.rec`. Only these lines change, in the commit that ports sharding. The tests that query the tables keep working through read-only views.
- **One error text that Buddy damaged.** `http-interface/error-handling.rec` sends `DESCRIBE t; SELECT * FROM t` to `/cli_json` and expects `unexpected ';' near '; SELECT * FROM '`. The table name is missing there because Buddy's `Alias` plugin takes the table `t` for an alias, removes it and sends the broken statement again. The daemon itself reports `unexpected SELECT, expecting $end near 'SELECT * FROM t'`, which is the correct place. The request stays an error; only this text changes, in the commit that removes Buddy.
- **Tests that expect an error because Buddy is absent (was D10).** These are lines in `expected-errors/buddy-plugin-{empty-string,select,show,backup}.rec`. The commit that ports a statement replaces its line with the working result. Other lines do not change.
- **Two functional tests that recorded the missing Buddy.** `test_272` and `test_273` replay `mysqldump` on a daemon without Buddy, so they contain `No such table information_schema.COLUMN_STATISTICS` and `<empty>` for `@@collation_database`. `mysqldump` 8 stops at that error. With Buddy the table is empty and the variable has a value, so these replies are recorded again in the commit that ports `SELECT`. `test_264` stays as it is: `@@system` and `@@session` are names of the daemon and keep `<empty>`; all other unknown names give `unknown sysvar`.
- **The second half of `expected-errors/test-system-variables-error-handling.rec`.** The file runs the same statements twice. With Buddy an unknown variable is the error `unknown sysvar`; after "Switching to searchd without Buddy" it is `<empty>`, and so is `@@version`. One daemon cannot give both. The first half describes the normal setup and is kept as it is. The lines of the second half that differ change in the commit that removes Buddy.
- **The newline at the end of `/_bulk`.** `test_504` checks the space in the header `Content-Length: N` and uses a `/_bulk` body without the last newline to get a reply. The daemon alone refused that body; Buddy added the newline, created the table if needed and inserted the row, so users have seen a success. The reply is recorded again; the header with its space is still checked. `test_454` runs in plain mode, where Buddy could not repair the request, and keeps its reference.
- **`SELECT DISTINCT`.** Only `information_schema` supports it. All other uses keep the old error `unexpected DISTINCT` (`test_389`).
- **Order of system tables.** Without `ORDER BY`, rows of `@@system.tables`, `t.@table` and similar tables come in the order of `id`. Before, the order depended on the sorting queue.
- **The error text in `test_505`.** The test checks that a long parse error is not cut in the middle of a UTF-8 character. It uses a wrong `REPLACE INTO t SET ..., WHERE id=1000`. The partial `REPLACE` first changed the text of that error, and the reference was recorded again. Now a wrong `SET` list gives the original text, and the original reference is back.
- **Replies that Buddy encoded again.** Buddy decoded the JSON reply of the daemon and encoded it again, so a few tests expect its form for one kind of query only: another order of the keys, no line breaks, `0.05` for `0.05000000`. The daemon answers these queries itself now, in the form it uses for all others. The values are equal, and no query gets a format of its own. Only the form changes in these tests, never the values:
  - `vector-knn/test-knn-search-by-doc-id.rec`: the number patterns accept both forms. The daemon's form for vectors is pinned by `vector-knn/test-knn-validation.rec`.
  - `buddy-plugins/test-fuzzy-trailing-semicolon.rec`, the fuzzy query and `SHOW VERSION` in `http-interface/cli-json-endpoint.rec`, and `SHOW VERSION` in `show-version-trailing-semicolon.rec`: key order and line breaks. `total` of `SHOW VERSION` is 5, as the row of Buddy is gone.
  - `bugs/3832-fuzzy-cli-json-multiquery.rec`: the same, and one more difference. For `SELECT ... option fuzzy=1; SHOW META` Buddy lost the second result. The daemon returns both, as for every other pair of statements.
- **The full functional suite runs after every merge.** `test_505` failed on the branch without being noticed, because only the tests of the merged statements were run. On the test server the original daemon fails `test_241` (its agent on a unix socket does not start) and `test_309`, `test_310`, `test_311` (another Jieba dictionary than the recorded one). In a run of all odd test numbers it also fails `test_445`, `test_451`, `test_513` and `test_541` with `agent closed connection`; these pass in a small group, so they depend on tests that run before them. The branch fails the same eight, and they are no regressions. Any other failure is.
- **`buddy-plugins/test-inconsistent-comunication-with-buddy.rec`.** It expected at least three rows from `SHOW QUERIES`, because Buddy's own requests to the daemon were in the list. Now the list has the statements of the client only, so the test expects at least one row and checks the same columns in it. In `SHOW VERSION` the row of Buddy is gone and the keys come in the order of the daemon.
- `integrations/dbeaver/test-integrations-dbeaver.rec` expects an empty reply to `SELECT COUNT(*) as table_count, 'tables' as type FROM information_schema.tables`, because Buddy answered with nothing. The daemon answers with the number of tables, so the expected output of this one statement changes.
- `information_schema.columns` gives MySQL type names (`varchar`, `int unsigned`) to every client. Buddy did so only if the text of the query contained `DBeaver` or `HeidiSQL`, and in upper case. The names are in lower case, as in MySQL and as Buddy gave them to all other clients. `DESCRIBE` keeps Manticore's names.
- `buddy/test-es-bulk-autoschema.rec` expects `"_id":3` in one error reply of `/_bulk`, because Buddy encoded the reply again and turned the string into a number. `test_420` and `test_518` expect a string for the same kind of request. The daemon's own form stands: the id is a string, as in Elasticsearch, and the one line of the CLT test changes.
- **Permission checks take table names the way the statement takes them.** The daemon compared the whole text of a table list with the rules, so a user with `read` on `ok_*` could read a protected table with `SELECT ... FROM ok_1, secret`. A joined table was not checked at all, and an API request with several queries was checked for the first one only. This is older than the migration and is fixed in its own commit. The automatic tables made one more case possible, a name in another letter case; the name is now brought to its final form before the check. Two more holes of the same kind were found with this work. A search in all tables (`"table":"*"` or `"_all"`) ignored the rules that deny a table. And `/search` on `system.auth_users` returned the salts and password hashes of all users to everyone with `read` on `*`. A search in all tables now needs access without any deny rule, and nobody can read the two `system.auth_*` tables, as it already was in SQL.
- **Tests that ran without Buddy and so without automatic tables.** `test_420` and `expected-errors/test-errors-insert-for-distributed-missing-table.rec` write to a missing table and expect `absent`. The daemon in them has no Buddy, so nothing created the table. The daemon creates it by itself now. These tests get `auto_schema = 0` in the configuration they start with, which is the environment they had. What they expect does not change. The same line went into `test_309`.
- **Buddy started without the plugins that had moved.** Buddy got every statement that the daemon refused, and some of its plugins looked only at the text. A refused statement would have run a second time. Until Buddy was removed, the daemon therefore started it with `--skip` for each plugin that had moved.
- **Branches of the replaced plugins that are left out.** A comparison of every branch of the 16 replaced plugins found these: a fourth argument of `knn()` that Buddy ignored and that neither the manual nor a test mentions; and the `manticore_buddy_*` process metrics.
- **Small differences that stay.** After the last merges every row of that comparison was checked once more against the code. What a user could miss was added. These differences are left as they are:
  - `information_schema`: an unknown column, `NULL AS x` and `CASE` are errors. Buddy answered with an empty result or with `NULL`, which was no answer to the question. `engine` is `MyISAM` for a table created without its own `engine`, with and without a condition on the table name; Buddy said `ROWWISE` in one of the two cases.
  - `SHOW CREATE TABLE other.t` is an error, since the only database is `Manticore`. Buddy ignored the name of the database.
  - `SET character_set_client = @@variable` is an error. The forms that dumps use, with a user variable or a constant, work.
  - `REPLACE INTO ... SELECT` inside a transaction is refused. Buddy wrote the rows at once, and a `ROLLBACK` did not remove them. With `autocommit = 0` the copy runs as long as no other change waits for its `COMMIT`.
  - The variables `BUDDY_REPLACE_SELECT_BATCH_SIZE` and `BUDDY_REPLACE_SELECT_MAX_BATCH_SIZE` are gone. A batch has 1000 rows.
  - `CREATE CHAT MODEL` refuses to take over a history table that was left without its model, and names the way out: `DROP CHAT MODEL`. `DESCRIBE CHAT MODEL` lists the settings in the order of the `CREATE` statement.
  - `hash`, `join` and `cluster` as the name of a Kafka source or view need backticks, as they do for tables.
  - `GET /metrics` needs the `SCHEMA` permission, as `SHOW STATUS` does. Buddy gave a user with `read` only a part of the metrics.
  - `DELETE /_template/x` replies with status 501. Buddy sent the same error text with status 200, although nothing was deleted.
  - `PUT /_template/x` and `PUT /_index_template/x` store every template. The replies are the ones known from Buddy, one for a template with `mappings` and one without. Buddy took a template with `mappings` for a request to create a table with the name `_template`: the first one created that table, every later one failed, and none was stored.
  - An invalid fuzzy option in `/search` gives status 500, as every other error of a search does. Buddy gave 400.
  - `POST /sql` without `mode=raw` runs `SELECT` only, as the manual says. The daemon always refused other statements there, but Buddy got the refused ones and ran those it knew, such as a partial `REPLACE`. `/sql?mode=raw`, `/cli` and `/cli_json` run them.
  - A transaction writes to one table. With Buddy an insert into a second, missing table worked inside a transaction, because Buddy wrote it outside of the transaction and a `ROLLBACK` did not remove it.
- **The baseline of the CLT tests.** The original daemon with Buddy passes 359 of 375 files on the test server. `bugs/4345-json-si-fallbacks` and `sharding/functional/functional-sharding-positive` (3000 shards with 3 replicas) also fail when they run alone. 13 files take longer than the time limit there (12 of `mysqldump/maria`, `test-mysql-connector-j-8`). `es-like-search/percentile-mad-aggregations` fails on both daemons too: it expects 50 for the 90th percentile of 10, 20, 30, 40, 50, the code answers 47.5, and no CI workflow runs this test. Every other failure is a regression. The list has no result for 59 files, most of which need an outside service, an API key or the installation of packages. If one of these fails, it is run with the original daemon and Buddy before it is judged.
- **A stray character in `sharding/functional/functional-sharding-positive.rec`.** One statement had a `?` after its closing quote (`... rf='3'"?`). Buddy ignored it; the grammar refuses it, rightly. The `?` is removed and the expected reply stays. The test also needs more than 8 GB of memory when the data of its nodes is kept in memory: with 8 GB a node is stopped during the statement with 3000 shards.
- **FREEZE and running saves.** `FREEZE` and `BACKUP` wait for a disk chunk that is being saved. The first native version stopped all writes to the table during that time, 32 seconds in a test with 50,000 vectors. Now writes go on, and the longest `INSERT` took 0.5 to 0.8 seconds. Only after three rounds in which a new save has started in between, the writes are stopped.
- **The key of a chat model.** With authorization on, only an administrator reaches a table `system.chat_model_*` directly: reading, writing, creating, renaming or dropping it. `CREATE`, `DESCRIBE` and `DROP CHAT MODEL` need the usual permissions on that name. Searches in `*` leave these tables out. A user with the `BACKUP` permission can copy all data, these keys included, as before.
- **`IMPORT TABLE` of live files.** With authorization on, importing the files of a table that the daemon serves needs the permission to read that table. Before, the `SCHEMA` permission was enough to copy any table under a new name.
- **Distributed table over a denied table.** A user with the `SCHEMA` permission can create a distributed table over a table that they may not read, and read it. The original daemon allows that too. It is changed for chat models only.
- **Replication version.** Sharding in a cluster adds replicated commands, so `VER_COMMAND_REPLICATE` is raised by one, as the authorization and the KNN change did. Nodes with different versions do not form a cluster.
- **A long statement must not stop CREATE TABLE.** The first native versions of `RENAME`, the copy of a table, `IMPORT TABLE` and `DROP` of a sharded table held the lock of `CREATE TABLE` while they copied files or waited for running searches. With Buddy other tables could be created meanwhile, so this has to stay possible. These statements reserve the name of their table instead, and only a statement for the same name waits or is refused.
- **Tests with many clients at the same moment can hang.** `listen_backlog` is 5 by default. When about 50 clients connect at once, the queue of the operating system overflows, and a client can wait for ever for a greeting that the daemon never sends. The original daemon does the same (3 hangs in 46 rounds of 50 clients; none in 250 rounds with `listen_backlog = 1000`). Tests therefore send many statements over a few connections. The default was not changed.
- **Providers of chat models.** Buddy reached language models through a library that knows many providers. The daemon speaks three forms of request itself: Chat Completions, the Messages API and the Responses API. That covers every provider of the library which offers one of them with a plain API key. Left out are `amazon`, `google-vertex`, `cloudflare`, `chatgpt`, `cli` and `octohub`, which need another way to sign in or another protocol. The list is in the manual.
- **Requests to language models.** A reply with status 429 or 5xx is asked for again up to three times, within the timeout of the model (60 seconds by default). Redirects are not followed, only `http` and `https` are allowed, and a reply may have 16 MiB. A model with its own `base_url` and without an `api_key` can be created by an administrator only, since the daemon would otherwise send the key from its environment to that address. The variables `*_API_URL` belong to whoever runs the server and need no such check.
- **The key of a model never leaves the daemon.** `api_key` is hidden in the query log, in error texts and in `SHOW QUERIES`. The parser hides it in the buffer of the statement, which is also what a crash dump prints, so a dump shows it only if the daemon crashes before the statement is parsed. Because the parser hides it in the text of the statement, chat statements sent to `/sql` are handed on before the first parse; otherwise the hidden form was stored as the key.
- **Values in a partial `REPLACE` and in `REPLACE INTO ... SELECT`.** Buddy wrote whatever PHP made of a value. The daemon converts a value to the type of the column and refuses it when that would lose data, with an error that names the column. An empty string becomes 0 in a number column, as before. A float column takes any finite number and rounds it. `REPLACE INTO ... SELECT` stops with an error when an agent of the source fails; with Buddy the copy was incomplete without a word.
- **A partial `REPLACE` is not part of a transaction.** With Buddy it took effect at once, whatever transaction the client had open. The first native version joined the transaction, and the second partial `REPLACE` of one document then lost the columns of the first, because it read the stored document. It runs in a session of its own now and takes effect at once again. The manual says so.
- **Libraries that the packages ask for.** The package of Buddy required `libcurl`, and `searchd` loads that library at run time. `manticore-server-core` and the bundle now require it themselves (`libcurl4` in deb packages, `libcurl` in rpm packages, 7.29.0 or newer).
- **How `librdkafka` is bound.** With Buddy the library was built into the PHP runtime, so Kafka sources worked right after the installation. A library of the system would have ended that: Amazon Linux and Windows have none, and RHEL 9 ships 1.6. So `librdkafka` is a module of our own, as Galera is: `cmake/GetRDKAFKA.cmake` builds a pinned version from source, the packages install it as `lib_manticore_rdkafka.so` (`.dll` on Windows) into the `modules` directory, and the daemon loads it when the first source needs it. The environment variable `LIB_MANTICORE_RDKAFKA` names another file, as for the other modules. It is not linked statically, because it brings its own versions of LZ4 and cJSON, which `searchd` has too. zstd is compiled into it, because the build environment for Windows has that library without all of its headers. Encryption and authentication are left out of the build: Kafka sources have no options for them, and had none with Buddy.
- **Root certificates on Windows.** Requests to language models and the telemetry go out from `searchd` now. The curl which the Windows package ships has no root certificates, so every HTTPS request failed there. `src/netfetch.cpp` now makes it use the certificate store of Windows.
- **Automatic tables.** Dates with a time zone, or with a space in place of the `T`, create a text column. Buddy made a timestamp column of dates with a space or an offset such as `+02:00`. The daemon then stored 0 for the first and ignored the offset of the second, without a word. A text column keeps the value as it was sent. The manual describes this. `/bulk` still creates no tables, `/_bulk` does. Negative integers create `bigint` columns, since an unsigned column cannot hold them.
- **`GRANT` for names of chat models, sources and views.** The daemon turns these names into the names of their system tables, as Buddy's permission plugin did. `GRANT` with authorization switched off is an error; for a short time during this work it crashed (`test_552`).
- **The helper plugin `test`.** `test [N]` only made Buddy wait. No test and no page of the manual uses it, so it is not moved.
- **Loading `libcurl`.** The daemon loaded it as a side effect of starting Buddy. Without Buddy, the first request with headers (`CALL CHAT`) called a function that was not there, and the daemon crashed. It is loaded on first use now.
- **`test_427` runs by itself in local full runs.** It sets the environment variable `MANTICORE_STORED_TIMEOUT` to 1 ms, and `ubertest.php` keeps it for all tests that follow in the same process. `test_555` then failed with `agent closed connection`. CTest starts one process for each test, so CI is not affected.
- **Elasticsearch-compatible interface switched off.** With `es_compat = off` its endpoints reply with 501. Writing documents through `_doc`, `_create` and `_update` works all the same, as it did with Buddy.
- **Aggregations `filter` and `filters`.** A nested `filters` has the shape and the counts of Buddy's reply. A nested `filter` has the form of Elasticsearch, `{"doc_count": N, ...}`; this is a change. Both are refused together with `knn` and `hybrid`. One request may hold 1024 aggregations, on at most 5 levels, and what goes beyond is an error with status 400.
- **Days in a `date_histogram` with a time zone.** An interval of one day starts at midnight in that zone. Buddy cut the days in UTC. Intervals such as `30s` or `12h` together with a zone stay an error.
- **Intervals of histograms.** Zero and negative intervals are an error, also in SQL. `DATE_HISTOGRAM(..., {fixed_interval='0d'})` divided by zero before. Negative keys are printed as negative numbers.
- **A Kafka view that can no longer run.** If the stored `SELECT` of a view is not valid any more, for example after an upgrade, the consumers of its source do not start. They commit one offset for all views, so the messages would be lost for this view. The log names the view and what to do: drop it or suspend it. Other sources and the daemon itself start.
- **A new Kafka view that cannot run.** `CREATE MATERIALIZED VIEW` runs the `SELECT` over one row of default values and refuses a view with, for example, an unknown column. Buddy accepted it and threw its messages away; here it would have kept the other views of the source waiting. A view stored by Buddy is not checked this way: when it fails, its batch is retried and the log says why.
- **Errors of a statement which a later grammar knows.** The daemon tries its grammars one after another and showed the error of the first one. A wrong column type in `CREATE SOURCE` gave "expecting USER". When a grammar knows the statement and refuses a part of it, its error is shown now.
- **Rows that Kafka delivers but the table refuses.** A row with a wrong value is left out with a warning. A message which is not a JSON object gives a row of default values, as with Buddy. When the table itself is the problem (missing, read-only, frozen), the batch is tried again and nothing is committed.
- **Ignored statements of a batch.** In `SELECT ...; SHOW TABLES` the daemon ignores the second statement, as the manual says, but it told the client that one more result follows, and the client waited for ever. It does not do that any more. A batch in which all statements are ignored gets an OK.
- **Options of `CREATE SOURCE`.** `type='kafka'` is required, and unknown options are an error. Double quotes, and commas between options, are accepted in statements for sources and views only.
- **Writing to a frozen table with full RAM segments.** Such a write waits until `UNFREEZE`. It now also ends, with an error, when the daemon stops or the Kafka source that writes is dropped or changed.
- **A node that misses a write of its cluster.** In a cluster, a write that waits for `UNFREEZE` may already have its place in the order of writes, and the other nodes apply it. If this node gives it up because it stops, it lacks these rows. It notes that as `lacks_rows` in `manticore.json` and copies all tables of the cluster from another node at the next start. The failed write is still finished in Galera as if it had been committed: otherwise its place is never given back, and the daemon hangs when it stops.
- **Tables of the daemon are not created by an insert.** An insert into a missing table whose name begins with `system.` is refused, as it was with Buddy. For some time the branch created such a table. An automatic `system.source_x` has not the columns of a source, and the daemon crashed at every start. Rows it cannot read are now an error of that source or view, and the daemon starts.
- **Deeply nested JSON outside HTTP.** The JSON parser goes down to 1000 levels, which needs more stack than a coroutine has by default. Only the JSON endpoints had a larger one. An `INSERT` into a missing table over SQL and a Kafka message with about 700 levels crashed the daemon; both are parsed on the larger stack now.
- **`CREATE TABLE x LIKE y` of a sharded table.** The new table gets shards of its own. Before, it was a second name for the shards of the source: writes went to the same rows, and it could not be dropped. In a cluster the statement needs the name of the cluster, `CREATE TABLE c:x LIKE y`. A table made the old way can be dropped, and the shards of the source stay.
- **Semicolons at the end of a statement.** A request over HTTP keeps them. `CREATE TABLE t(a int);` and all other statements of the DDL grammar were a syntax error there, and so were `FREEZE t;` or `KILL 5;`. Buddy took the refused ones which it knew, such as `CREATE SOURCE ...;` and `CREATE CLUSTER c;`. Every grammar takes one or more semicolons now.
- **Rows of a `JOIN` above the size of its first table (fixed).** `max_matches` above 1000 was cut to the number of rows of the first table, but not below 1000, also in the released version. `SELECT ... FROM users JOIN orders ... OPTION max_matches=3000` returned 1000 of 1800 rows, and `REPLACE INTO ... SELECT` copied only these. The bound is now the number of pairs which both tables can give.
- **Pages of a scroll (fixed).** `REPLACE INTO ... SELECT` reads its source with the scroll feature, so faults of that feature became lost rows. In the released version a scroll stopped after the first page when it was ordered by a float in ascending order, and failed when the last row of a page had an empty string. Both work now, also for `double` values and on remote agents. An order by a JSON key gives no token.
- **An empty list in a JSON `in` filter (fixed).** `{"in":{"id":[]}}` matched every document, so `/delete` with it emptied the table, and on a columnar table `searchd` crashed; both also in the released version. It matches nothing now, as it did for multi-value columns.
- **An unknown query type in a JSON request (fixed).** A typing error such as `eqals`, or `ids` of Elasticsearch, was left out of the query, which then matched every document, so `/delete` with it emptied the table; also in the released version. It is an error now, and so are a filter next to `bool` and several filters in one object of a `bool` node, where only one of them was used. `match_all` next to `bool` works as before, as the manual shows it. Stored percolate rules are read as before, so no saved rule is lost.
- **A KNN search with a `JOIN` and a huge `LIMIT` (fixed).** The daemon allocated places for as many matches as the `LIMIT` said, so 100000000 took all memory; also in the released version. The match queues without grouping and the storage of `PACKEDFACTORS()` now grow with the matches they hold. `GROUP BY` still allocates `max_matches` places at once.
- **A table with a damaged file (fixed).** `IMPORT TABLE` of a table with a dictionary file which was cut short crashed the daemon, also in the released version. Sizes and positions in the files are now checked when a table is loaded, and the error names the file.
- **`COALESCE()` in the `ON` of a `JOIN` is refused.** It worked nowhere before. For a JSON key it needs an `OR`, which the filters of `ON` do not have.
- **Numbers written as strings and joined tables.** `r.n = '5'` stays an error in `WHERE` and in `ON`, as `test_278` expects. `BETWEEN '4' AND '5'` works there, as it was a syntax error before.
- **`LIKE` on a JSON value.** A document without the key matches neither `LIKE` nor `NOT LIKE`, as with `=` and `!=`. At first the missing value counted as an empty string, so `j.typo LIKE '%'` found every document.
- **`UPDATE` of a sharded table.** It goes to the shards of the ids in its `WHERE`, or to all shards, and to one copy of each. Before, it went to every copy although replication brings it there too. So one row could count as two, and updates from several nodes got into conflict. An error of one shard was dropped as long as another shard had answered: while a node was down, an `UPDATE` could reply with success and change nothing, on the original daemon too. It is an error now, as for `INSERT` and `DELETE`.
- **Sharded tables and the end of their cluster.** `ALTER CLUSTER c DROP t` refuses a sharded table and names `DROP TABLE c:t`: its shards live in clusters of their own, which the statement cannot take apart. For some time the branch accepted it, and the table could never be dropped. After `DELETE CLUSTER` each node keeps its sharded tables as after `EXIT CLUSTER`, and `DROP TABLE t` removes them. With Buddy only `OPTION force=1` did.
- **Lists with something else than numbers in a partial update.** `[1,"x",3]` for a multi-value column is an error, and numbers in quotes are taken, as with Buddy. For some time the branch stored `1` and replied with success. `/insert` and `/replace` still end such a list at the first value which is no number, also at one above 2^63-1; this is older than the migration, and `http-interface/test-inserts.rec` records it.
- **Updates and deletes in `/_bulk` for tables of other nodes.** The daemon passed the text of the `/_bulk` line on to the agent, which could not read it. The agent now gets the request in the form of `/update` and `/delete`.
- **Numbers above 2^63-1 in automatic tables.** In a JSON request they make a `bigint` column, which keeps all their bits and shows them as negative numbers, as in a table made by hand. Buddy made a text column, and the insert failed. In SQL they make a `float` column, as with Buddy.
- **Saved objects of Kibana sent through `/_bulk`.** An object without `"id"` in its source takes the id from the action, without the `type:` in front. Buddy skipped it and replied with success.
- **Metrics in nested aggregations.** A type that is not supported there (`cardinality`, `value_count`, `stats`) is an error, as it was with Buddy.
- **A wrong `UPDATE` in a cluster.** `UPDATE c:t SET j.nokey=1`, where the key does not exist, makes every other node leave the cluster with "Node consistency compromised". The original daemon does the same. It is not part of this work and is not changed.
- **Conditions on `information_schema.files`.** The table is always empty, so any `WHERE` gives an empty reply, also one with subqueries, as `mysqldump` sends it. Subqueries on other tables stay an error.
- **System tables return at most 100,000 rows** to one query, unless the query has its own smaller limit.
- **Restarting a shard cluster without a majority.** Buddy restarted any replica that was left, which can lose confirmed writes if the others are only cut off and not dead. The daemon does it by itself only if the lost members could not have formed a majority without this replica, or if all replicas answer. Otherwise the shard is read-only until they return or an administrator runs `SET CLUSTER ... GLOBAL 'pc.bootstrap' = 1` on the node to restart from. The statement also starts a cluster which did not start on that node, a user cluster too. It is refused when another member which answers has the cluster running or starting, has later writes of it than this node, has another history of it, or can not tell which writes it has; the error names that member. The original refused the statement for every closed cluster. Members which do not answer are not compared. When there is one, the cluster starts with a new history (a new state uuid), and the log names it: on its return it takes a full copy, and writes which only it had are dropped. With the old history its daemon would stop again and again when it has more writes than the cluster, and the copies would differ without a word when the cluster has passed its position, as Galera then sends only the writes after it. When every member answers, and when the leader starts a shard cluster, the history goes on. A shard cluster is also started by the statement, with a new history, when the position of a member is unknown or it has another history: there is nothing else an administrator can use for this one cluster. Still refused there: a member which runs or starts it, later writes in the same history, and a node without a position while an answering one has it. The position of a closed shard cluster is kept over a clean stop, so the leader can still choose. `--new-cluster` and `--new-cluster-force` work as before on the clusters of the user and no longer touch shard clusters: forced, a shard cluster could start from an older copy of a shard. After a reboot or a power loss of all its nodes, or a restart of all their containers, the positions of the copies are not known: the position which survives a killed daemon is in shared memory, and Galera's file of a running cluster has none. The shard cluster stays read-only until the statement is run. Buddy restarted any copy there by itself; we ask, as an older copy could win.
- **Restarting a shard cluster with a replica which lacks rows.** A replica on which a write failed to commit is never the one a shard cluster restarts from. When such a replica may have later writes than the complete ones (its position is higher or unknown), the daemon does not restart the cluster at all: the shard is read-only, `SHOW SHARDING STATUS` shows its copies as `inactive`, and the log names the replica. An administrator chooses with `SET CLUSTER ... GLOBAL 'pc.bootstrap' = 1` on the node whose data to keep; writes which only the other replicas had are then lost. It works on the replica which lacks rows too. A start from it takes its mark away, with a warning in the log: the data of the first node of a cluster is the data of the cluster, and a node which keeps the mark gives it to no other.
- **A node which starts before the others have the cluster.** A node which starts while no other node runs the cluster keeps its Galera state, so it can still restart the cluster or join by an incremental transfer. Before, it took an answer "no files" from a node which had not started the cluster as a difference, erased its state and waited for a full copy. This lost `safe_to_bootstrap` and the position of the last stopped node when it was not the first one to start. It holds for every replication cluster, not only for those of sharded tables. A node which lacks rows is erased at start as before.
- **Copies of a shard which are out of their cluster.** The daemon refuses `ALTER CLUSTER ADD` and `DROP`, `DELETE CLUSTER` and `JOIN CLUSTER` on shard clusters, and `ALTER CLUSTER ADD` and `DROP` of the shard tables of a sharded table of a cluster; Buddy did not. The shard tables of a sharded table of one node stay the user's: they can be taken into a cluster with it by hand. A replica of a shard which is in no cluster for a moment takes no writes, and `SHOW SHARDING STATUS` shows it as `inactive`. Reads are not refused. A node which reads a shard takes a copy which is known to have every write; if there is none, one it knows nothing of; and only then one which may lack writes. A copy may lack writes when its node is not synced in the shard cluster, lacks rows of it, or does not have the table in a cluster. Each node checks its own copies directly and learns about the others from the ping of `ha_ping_interval`, so a read can still reach such a copy for about one second after it falls behind. The leader's replicated metadata was not used for this: it would be 5 to 60 seconds late. A shard cluster member which has been in no primary view for 30 seconds while another member is primary leaves the cluster and joins it again. A read takes a copy with less only on its last attempt, or when the other node does not answer at all: after more than 3 errors in a row and until 10 seconds after the last one, it is asked after every other copy. Without this a read with one attempt, as every query through the API, went to the dead node and failed while a living copy was there. For about 4 seconds after a node dies such a read can still go to it and fail; after that a copy which may lack writes is read rather than none. After a node is killed, a `SELECT` of its shards takes up to about 1 second until the surviving shard cluster is restarted, as two attempts go to the dead node first: measured with 200 reads during a `kill -9`, 0 errors, 0 incomplete, longest read of two `SELECT`s 2.0 seconds against 1.0 before this rule. A node which lost the majority of the user's cluster still answers reads, with what it knew last, and may lack newer rows: a shard which was being moved is read only at the node it moves from, which can be this node itself, and this order does not come into it. `cluster_<name>_status` shows `non-primary` there and `SHOW SHARDING STATUS` shows the copies it cannot use as `inactive`. A replicated table answers on such a node too.
- **Writes to a sharded table with authentication on.** In `main` no write reaches a shard of another node then: the request goes out unencrypted. It is now sent as the user who made the write, the receiving node asks for the write right on it, and reading and writing a shard table takes the rights on its sharded table: a grant on `system.t_s0` alone no longer gives them, and a deny on `t` covers its shards.
- **Sharding: what a user sees differently from Buddy.** Every branch of the plugin was compared with the daemon. These differences stay:
  - `CREATE TABLE` places shards on the living nodes only. Buddy also used nodes that were down, and the statement ended with `Waiting timeout exceeded.`
  - A node that joins gets shards at once, also while another node is lost and its shards have already moved. Buddy waited until the lost node was back.
  - The leading node is always the first living one in sorted order. With Buddy a node stayed the leader until it was lost.
  - `DROP TABLE` of a sharded table of a cluster waits up to 120 seconds by default instead of 30 and takes `timeout=`; for a local one the option has no effect. It refuses any other option, which Buddy ignored.
  - A local sharded table can be created on a node of a cluster as soon as the cluster has no sharded table any more. Buddy refused it for ever, since its helper tables stayed in the cluster.
  - `replication_cluster` in `SHOW SHARDING STATUS` is empty for a local table, because no such cluster exists.
  - A listener at `0.0.0.0` gives the node name `127.0.0.1`, as everywhere in the daemon, unless `node_address` is set.
  - In the read-only views `system.sharding_table` and `system.sharding_state`, the columns `shards` and `value` are strings.
  - `CREATE TABLE c:t (...)` without `shards` says that only a sharded table can be created in a cluster. It was a syntax error.
  - `DESC` of a hand-made distributed table over a `system.` table is refused, as the daemon does; sharded tables are described.
- **`EXIT CLUSTER` with sharded tables.** The tables stay on the node, like plain ones, and a later `JOIN CLUSTER` replaces them with those of the cluster. A table which the cluster no longer has is kept.
- **A sharded table that one node only has.** `JOIN CLUSTER` refuses when the cluster has a sharded table of the same name, since the join would replace the definition of the local one. The error names the table to drop first.
- **A table with wrong bytes after a restart in the middle of a full copy.** In the released version, a node which is restarted while another node sends it a table can get pieces of that old transfer into the files of the new one, because the old sender goes on sending. A file is compared with its hash once, when its sender says that it is complete, so a piece which arrives later can replace checked data, and the node takes the table into use with it. This is read from the code and not reproduced. Each join has a number now, which the sender gives back with all it sends for that join. A sender of an earlier join then writes nowhere, and the new copy succeeds while the old sender is still busy. The nodes of one cluster are of one version, so both sides always know the number. As a second line of defence the receiving node does not take a table into use when a file it was to get did not pass its check, or was written after it.
- **A crash of a joining node during a long copy (fixed).** In the released version a node which has sent a full copy goes on pushing its progress for that copy when it sends the next one, so a joining node can get two pushes at once. Both write the name of the table without a lock, and the joining node crashes in the memory allocator. Seen in one of two such copies, and again in run 8 of 10 with the memory checks of `glibc`. A unit test of pushes and reads at once crashed in 6 of 6 runs without the lock and in 0 of 6 with it. The pushes of a copy now end with it, and the progress is written under a lock.
- **A refused permission has one error number.** The daemon answers with 1045, and over HTTP with status 403. Buddy gave 1064 for the statements it handled. The two lines of `buddy-plugins/test-auth-sharding.rec` with `Permission denied` change from 1064 to 1045; the text stays.
- **Error numbers which Buddy replaced.** When a statement failed and Buddy could not help, the client got the text of the daemon with the number 1064, whatever the daemon had sent. Now the number of the daemon arrives. `data-manipulation/test-indexer-rt-bulk-validation.rec` expected 1064 for `column 'title' specified twice` in an ordinary `INSERT`, while the functional test `test_087` expects 1110 for the same statement. The number stays 1110, as MySQL has it, and the line of the first test changes.
- **Backups in the same second.** The directory of a backup is named by the second. With Buddy a second backup into the same place within that second was refused. The daemon now waits for the next second, for up to 10 seconds.
- **`sources` in the reply of `CALL CHAT`.** Each document has `knn_dist`, or `hybrid_score` after a hybrid search, as the manual shows. Buddy added the same value a second time as `@knn_dist` or `@hybrid_score`, and after a hybrid search also the distance as `@knn_dist`. Numbers of `FLOAT` columns have six decimals, as in other JSON replies of the daemon.
- **Taking over the sharded tables of Buddy.** It starts when every node of the cluster is back and its shard clusters are synced; until then the log names what it waits for. A move of shards which Buddy left half done is ended: the layout which the nodes read from is kept, or the new one when all its copies are complete, and the copies which are left over are removed. Buddy moved a table by dropping it on every node and creating it again, so a stop at that moment leaves shards and no table; the daemon then creates the table from the `CREATE` which is still in Buddy's queue. Buddy's own tables are deleted last. When the nodes read a shard from different places and nothing tells which one is right, the table is not taken over: its shards stay, and the log names the nodes and the `DROP TABLE ... OPTION force=1` which decides it.
- **Upgrading after every daemon was killed.** After a kill of all daemons the clusters of the released version wait for the administrator, as they did there: nobody started them by themselves, with the positions kept or lost. After a restart of the machines the positions are gone, so the user's cluster needs `--new-cluster-force`.
- **A node of the released version may abort while it stops.** In the upgrade tests from the released version a node which was stopped in order ended with `unknown cluster '<shard cluster>'`, `Failed to apply trx` and `Node consistency compromised, aborting...`, in every run of one of the two old builds, also with Buddy stopped first. So this is the usual upgrade from it, and the new version has to start on what is left. The native version showed no abort in 82 stops.
- **Nodes which do not find each other after a restart (fixed).** In the released version a node takes new replication ports at every start, although Galera could listen on the old ones: the search for a free port took a port for a used one while it still had closed connections. The other nodes know only the old address. When every node was restarted before a common view was formed, no node had a majority, and after `pc.bootstrap` on one of them the others did not come back. A node now gets its port again, and a node which is asked for the members of a cluster also gives the address it listens on. Each node was killed again during the restart of the others: with an ordinary table the original daemon had no primary node after 60 seconds in 6 of 6 trials and did not get whole again in any. With the address alone this was 0 of 9, and with sharded tables 2 of 10 did not get whole again; with the port kept, too, 0 of 10. `replication/test-cluster-bootstrap-others-return.rec` covers it.
- **One more check in two sharding tests.** `sharding/regression/test-create-if-not-exists-clustered.rec` and `test-create-if-not-exists-local.rec` also look for a `discard.marker` left behind by a create. What they checked before is unchanged.
- **A `JOIN CLUSTER` which never ends (fixed).** In the released version a join whose only peer goes away between the connect and the request of the data waits for ever. It holds the lock of all cluster operations, so `CREATE`, `JOIN` and `DELETE CLUSTER` and every restart of a cluster wait behind it. `pc.bootstrap` of another cluster was not blocked. The daemon sends such a join by itself when it moves or heals shards. It now ends after 30 seconds without a majority, with the error `the cluster lost its majority before the state transfer`.
- **A daemon which is killed while it takes over a table from a queued `CREATE`.** It makes the table on its own node and then writes down that the table belongs to the cluster. A kill between these two writes leaves a table which a join of the node refuses, and the error names the way out. `DROP TABLE t OPTION force=1` on that node removes the table and no shard, and `JOIN CLUSTER` then succeeds. Plain `DROP TABLE` is refused there, as the table reads system tables.
- **A table whose copy was cut.** A node which is sent a table that it already has stops saving that table to disk until the copy ends. In the released version a copy which breaks off leaves the saves stopped. Now the end of a transfer starts them again, however it ends. One case stays: when the node which sends a shard in a move, or a table in `ALTER CLUSTER ADD`, dies, they start again only with the next transfer of that table.
- **A donor which cannot send the data.** When the node which was asked for the data fails to send it, it reports that to the cluster, and the joining node stops with `Will never receive state. Need to abort`. The watchdog starts it again, and it takes a full copy. This is how Galera works and it is not changed.
- **A stop in the first moment of a join.** A node which is stopped just as it asks for the data of the cluster can end with `Requesting state transfer failed: -77` and an abort by Galera. The released version does the same (seen in 1 of 10 stops), and it is not changed.
- **One join too many.** The daemon ends a join for which no node sends the data. A donor which is only busy for more than 30 seconds, while a node leaves or joins the cluster in that time, is taken for gone. The node then joins a second time.
- **Reads on a node which lost the majority of its cluster.** Such a node still answers reads of a sharded table with what it knew last, and may lack newer rows. `cluster_<name>_status` and `SHOW SHARDING STATUS` show the state.
- **What the removal of Buddy changes for a user.**
  - `SHOW VERSION`, the version text of the daemon and the telemetry name no Buddy version. `SHOW STATUS` has no `workers_clients_buddy`. The variables `MANTICORE_BUDDY_TIMEOUT` and `MANTICORE_HELPER_URL` do nothing.
  - `SHOW BUDDY PLUGINS`, `ENABLE` and `DISABLE BUDDY PLUGIN` are syntax errors.
  - The user `system.buddy` does not exist. A file of users which has it from before is read, and the user is left out. A user of that name cannot be created.
  - With authentication on, the certificate which the daemon makes in memory stays, for clients which connect with TLS. The extra local HTTPS listener was only for Buddy and is gone.
  - The option `/NOEXECUTOR` of the Windows installer is accepted and does nothing.
- **Tests which go with Buddy.** Eight tests looked only at the helper process, its plugins, its log or its protocol, and are deleted: `test-enable-disable-buddy-plugin`, `test-skipping-plugin-loading`, `test-buddy-protocol-validation`, `test-log-level-buddy-sync`, `test-manticore-version-in-telemetry`, `test-character-transformation-when-sending-to-buddy`, `test-buddy-max-connections-configuration` and `test-buddy-requests-not-logged`. The others keep their names, also where the name has "buddy" in it. Those which waited for `[BUDDY] started` wait for the daemon now.

## 10. Main risks

- **Grammar conflicts.** The parsers run one after another, so a new rule in one can change errors or results of another. Error texts are part of many tests.
- **Mixed clusters.** Nodes of the released version and of this one form no cluster, so sharding is never managed by both. An upgrade stops all nodes.
- **Fuzzy ranking.** Expanding the query tree instead of the query text can change weights. The existing tests decide.
- **Blocking work in the daemon.** Backup, Kafka and language model calls must not occupy search threads.
- **Crashes.** An error in Buddy killed a helper process; the same error in the daemon stops the server. New modules get fuzzing and sanitizer runs.

## 11. Not verified

- The suggestion problems in phase 5 and the Kafka message loss in phase 8 were found by reading Buddy's code. They were not reproduced with Buddy.
- Tests which need something that the test server does not have, so they must run in CI: `indexer/indexer-latest-mysql-postgres` and `indexing-error/test-id-attribute-error-during-indexing` (an image from `ghcr.io`). The two Logstash version tests and `mysqldump/maria/pq-table-mysqldump` end there with a broken pipe or at the time limit, with the original daemon and Buddy too.
- `integrations/kafka/test-integration-kafka-version` looks for the rows 15 seconds after the last message, which is too early on the test server: its broker needs 17 to 19 seconds to form the first consumer group. Measured there with Kafka 3.7.0 and 4.1.0, the rows arrive after 35 and 30 seconds, and after 34 and 31 with the original daemon and Buddy. So it has to run in CI.
- `integrations/kafka/test-integration-kafka-auth` fails now and then because of the `mysql` client. With `-N` the client of version 8.0.46 pads the first column on the left or on the right by chance: of 400 equal calls against one daemon, 41 differed. Without `-N` 200 of 200 were equal. The test sorts these lines, so their order changes too.
- `integrations/kafka/test-integration-kafka-ms` failed once in three runs of the final build, on a loaded server: no rows within 60 seconds. The log of that run is lost, so a slow broker is the likely cause, not a proven one. When the broker was frozen for 75 seconds right after the import, all 57 messages arrived within 31 seconds after it went on.
- `integrations/kafka/test-unserialize-error-absence-kafka-operations` fails with the original daemon and Buddy too, with the same reply as here. It expects `SHOW TABLES` to list `_sources`, `_views` and `_buffer_kafka_*`, the names Buddy used in January 2025. Buddy renamed these tables to `system.source_*`, `system.materialized_view_*` and `system.buffer_*`, which `SHOW TABLES` does not list. The daemon keeps the new names. The test is left as it is.

**Upgrade from Buddy.** The original daemon with Buddy wrote the data, then the new daemon started on the same directory. Kafka sources, views, their paused state and the position in the consumer group are taken over, and new messages arrive once. Chat models, saved objects and aliases of Kibana, templates and automatic tables give the same replies as before. A table whose name starts with a dot, which Kibana creates with `PUT /.kibana_1`, is not loaded: the original daemon does not load it after a restart either. The saved objects are in `system.kibana_entities` and are not affected.

## 12. After the migration

Work that is not part of this plan and comes next:

- [ ] **Decide whether PHP should leave Manticore completely.** After this plan the server needs no PHP, but installations with `manticore-backup` or `manticore-load` do: both tools are written in PHP and run on `manticore-executor`. To drop the runtime, both have to be rewritten. The daemon already has the `BACKUP` statement, so check first how much of `manticore-backup` can use it.
- [ ] **Release notes:** say that the server no longer needs PHP or Buddy. Do not promise "no more PHP" or a much smaller installation while the two tools ship with the runtime.
- [ ] **Other repositories still name Buddy.** They have to change together with the release:
  - `homebrew-tap` and `homebrew-tap-dev`: the formula links `manticore-buddy` and tests that it exists, so `brew test` fails with a package without it.
  - `docker`: the `Dockerfile` installs `manticore-buddy` in the dev image, and the README names it.
  - `grafana-dashboard`: the panels `RSS Bytes (Total)` and `Anon RSS (Total)` add up `searchd` and Buddy, so they stay empty, and two alerts about Buddy can no longer fire.
  - `manticoresearch-buddy`: a release there writes its version into `deps.txt` of this repository, which has no such line any more, so that step fails.
- [ ] **A sharded table that cannot be loaded at start is forgotten.** This concerns tables written by hand with `type='shard'` and `local=` lines. If their local tables are missing at start, the daemon logs `NOT SERVING`, and the next statement that saves `manticore.json` removes the definition for good. The daemon did this before the migration too, so it is not changed here.
- [ ] **Leave clusters in parallel at a stop.** Galera takes about 5.5 seconds to leave a cluster, and the daemon leaves one after the other, as it did before. A node with sharded tables is in one cluster for each set of nodes, so its stop takes that long for each of them.
- [ ] **A stop during a join can take minutes.** The node asks for the tables of the cluster while the only donor still sends them to another node that no longer answers. Galera then repeats the request once per second and holds a lock (`sst_mutex_`) that the stop needs (`send_state_request()` in `replicator_str.cpp`). The loop should end when the transfer was cancelled (`SST_CANCELED`); the fix belongs in the Galera fork, whose commit is set in `cmake/GetGALERA.cmake`. In a forced case the daemon from before the migration needed 143 seconds to stop, the present one 31.
- [ ] **Run the integration tests with asserts on.** The debug job of CI runs the functional suite with `assert()` checked, but the integration tests use release packages, which define `NDEBUG`. A build with `-O1 -g1` instead of `-O2 -g -DNDEBUG` is fast enough for them. Four asserts of the code from before the migration fail there: `indexer` with `id` declared as an attribute of a `tsvpipe` source (`source_svpipe.cpp`), an `UPDATE` in a cluster which gives a warning (`ValidateUpdate()`, marked `FIXME`), the reply `100 Continue`, which has no body (`HttpBuildReply()`), and the `UPDATE` of the next item. Release builds answer correctly in the first three cases.
- [ ] **`UPDATE` of a string attribute with a number does nothing.** `UPDATE t SET s=123` reports success and leaves the row as it was; `s='123'` works. It should convert the number or return an error. The daemon did this before the migration too, and no other row or column is changed by it.
- [ ] **A user cluster can get stuck while a node joins.** Galera 3 then reports views with no majority many times a second (measured with shard clusters: up to 600 a second, 40,054 in one log, for up to 33 s, at up to 75% of a core) and can refuse `SET CLUSTER c GLOBAL 'pc.bootstrap' = 1` with "error in node state, must reinit". A shard cluster is then closed and started again by the daemon, and a member leaves by itself after 30 s without a majority. A user cluster has neither: the statement returns the error, and the administrator restarts the node. Each start of a node gives its clusters new replication ports, so the addresses Galera remembers no longer hold; whether that feeds the storm is not verified.
- [ ] **`--new-cluster-force` on a node which is behind loses writes, in two ways.** As before the migration, for user clusters. (1) A node with later writes stops again and again with `Reversing history`: with the original daemon, 3 nodes, the node with 3 rows forced and the others at 5, one run had 5 and 4 aborts on the two others, which were still joining after 30 s; in two runs one node aborted 5 and 4 times, and all nodes came up with 3 rows. (2) Once the forced node has written past them, nothing aborts and the copies differ silently: 2 nodes, the forced one 5 writes behind, 21 writes there, the other returns with an incremental transfer of 16 writesets; both report synced and 23 rows, one lacks rows 2-6, the other 10-14. Galera compares only the number of the last write within one history.
- [ ] **A distributed table written by hand over replicas can read a copy which is behind.** It picks a mirror without asking whether that node is synced, and a node which joins answers reads. Sharded tables prefer copies with every write; hand-made tables have no such check.
- [ ] **A node which starts together with its peers may leave a cluster closed.** `CoReplicationServiceStart()` holds `g_tClustersLock` for writing until the last cluster is started, the questions to the peers included, so it cannot answer them. Two nodes which start at once wait for each other, both give up after a short time, and the cluster stays `recovery-required` until an administrator acts. Older than the migration. Measured with a node with sharded tables, where each node is killed again while the others start: the original daemon with Buddy closed a cluster in 3 of 4 trials, this one in 0 of 20; an earlier build of this branch did it in 2 of 27 with other orders of the kills. A change has to start each cluster without that lock, as a rejoin does; it then needs `g_tClusterOpsLock`, the shutdown must not run beside it, and until all are started the node has to report its clusters as starting, else the node which leads the shards makes it leave them.
- [ ] **Galera can give up a cluster on one node.** After several nodes were killed within seconds, Galera ended the cluster of a node with `exception from gcomm` and `install timer expired` in 2 of 10 trials, and in 1 of 4 with the original daemon. It was not seen in the 20 trials after the nodes kept their ports, which does not prove that it is gone. The daemon runs on, the cluster stays closed there, and nothing starts it again.
- [ ] **A start of the daemon returns before clients can connect.** `searchd` gives the shell back when the tables are loaded, and calls `listen()` only after the binlog is replayed, so a client which connects at once can be refused. Older than the migration, and this part of `ServiceMain()` was not changed by it. Measured on a host with busy disks: the first connection was refused in 4 of 40 restarts of the original daemon and in 2 of 40 of this one. `bugs/4176-attach-rt-externals.rec` connects this way and fails now and then for it.
- [ ] **A materialized view does not write to other nodes when authorization is on.** Its consumer runs without a user, so if the destination is a sharded table with shards on other nodes, those nodes refuse the rows, and the messages stay uncommitted. Buddy could not do it either: it wrote as `system.buddy`, whose key each node makes for itself. The view would have to store the user who created it, and the consumer would have to write as that user.
- [ ] **Copies of the shards may end up uneven.** After many losses of nodes, one node can hold 2 copies and another 6 while each could hold 4. No row is missing. Buddy left it so too. The plan evens out the copies when a node comes or goes, and takes a layout in which every node is alive for a good one.
- [ ] **After a cluster is started anew from one node, the others may have to be restarted.** When every node was restarted and none has had a primary view since, `pc.bootstrap` makes a primary in the lower layer of Galera which the upper one refuses, as no member has a complete state. The daemon then starts the cluster anew from the node which was asked, and that node works. The others keep the refused primary, so they stay `non-primary`, and connecting them ends the provider of one side with `conflicting prims`. The nodes of a shard cluster are taken out and joined again by the daemon; those of a cluster made by `CREATE CLUSTER` have to be restarted, one by one or together, and are then in sync. The log and the manual say so. The released daemon has no way out of this case: after the same steps its writes hang, or end the providers of the other nodes.
