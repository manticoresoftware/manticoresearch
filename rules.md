# Rules for writing Manticore code

What the Manticore core team accepts and rejects in code review, collected for the Buddy migration ([migration.md](migration.md)) and usable for any change to the daemon.

**Sources.** 1,341 inline review comments in `manticoresearch` (2019 to December 2026), 24 in `columnar`, 386 in `manticoresearch-buddy`, the review summaries and discussions of 1,182 pull requests in these three repositories updated since September 2025, the coding standard in [doc/internals-coding-standard.txt](doc/internals-coding-standard.txt), and commit messages of the core developers since October 2026. Most rules come from the last 14 months. Comments by review bots were left out.

**Whose word it is.** The three developers who wrote most of `src/` are tomatolog (Stas Klinov), klirichek (Aleksey N. Vinogradov) and glookka (Ilya Kuznetsov). sanikolaev (Sergey Nikolaev) reviews behaviour, tests and documentation. KlimTodrik, donhardman and others review tests, Buddy and CI. Every link names its author.

**Terms.** *Ubertest*: a functional test in `test/test_NNN`, run by `ubertest.php`. *Model*: the saved expected answers of an ubertest, `model.bin`. *CLT*: command-line tests, `.rec` files in `test/clt-tests`. *Coroutine*: a task that can pause and continue on another thread; nearly all daemon work runs this way.

## Contents

1. [What blocks a merge most often](#1-what-blocks-a-merge-most-often)
2. [Porting Buddy features](#2-porting-buddy-features)
3. [Fix the cause, in the place where it arises](#3-fix-the-cause-in-the-place-where-it-arises)
4. [Where code goes](#4-where-code-goes)
5. [What already exists](#5-what-already-exists)
6. [Size and shape of a change](#6-size-and-shape-of-a-change)
7. [Names, formatting, comments](#7-names-formatting-comments)
8. [C++ design](#8-c-design)
9. [Memory and strings](#9-memory-and-strings)
10. [Threads, coroutines and locks](#10-threads-coroutines-and-locks)
11. [SQL parsing and execution](#11-sql-parsing-and-execution)
12. [Protocols, files and upgrades](#12-protocols-files-and-upgrades)
13. [Numbers, limits and the query cache](#13-numbers-limits-and-the-query-cache)
14. [Performance](#14-performance)
15. [Tests](#15-tests)
16. [Documentation](#16-documentation)
17. [Commits and pull requests](#17-commits-and-pull-requests)
18. [Habits of AI-written code that reviewers reject](#18-habits-of-ai-written-code-that-reviewers-reject)
19. [Where reviewers disagreed](#19-where-reviewers-disagreed)
20. [Checklist](#20-checklist)

## 1. What blocks a merge most often

1. **The crash is hidden, not fixed.** An `assert` became an `if`, or a check was added where the symptom shows. ([tomatolog, #4834](https://github.com/manticoresoftware/manticoresearch/pull/4834#discussion_r3879737184)) ([tomatolog, #4267](https://github.com/manticoresoftware/manticoresearch/pull/4267#discussion_r2822039003))
2. **A second mechanism next to an existing one.** A new reader, hash, escaper, parser or limit where the daemon already has one. ([tomatolog, #4414](https://github.com/manticoresoftware/manticoresearch/pull/4414#discussion_r3028325725)) ([klirichek, #4886](https://github.com/manticoresoftware/manticoresearch/pull/4886#discussion_r3946529935))
3. **More code than the problem needs.** Several reviews replaced a whole patch with a few moved lines. ([klirichek, #4217](https://github.com/manticoresoftware/manticoresearch/pull/4217#pullrequestreview-3789845889)) ([klirichek, #4859](https://github.com/manticoresoftware/manticoresearch/pull/4859#discussion_r3879223525))
4. **Unrelated changes in the diff**: whitespace, a changed `const`, an unused include. ([glookka, #4034](https://github.com/manticoresoftware/manticoresearch/pull/4034#discussion_r2713473381)) ([glookka, columnar#123](https://github.com/manticoresoftware/columnar/pull/123#discussion_r2717595687)) ([glookka, #4034](https://github.com/manticoresoftware/manticoresearch/pull/4034#discussion_r2713481370))
5. **No test, or a test that proves nothing.** ([klirichek, #4845](https://github.com/manticoresoftware/manticoresearch/pull/4845#pullrequestreview-5007171082)) ([glookka, #4648](https://github.com/manticoresoftware/manticoresearch/pull/4648#pullrequestreview-4530446526)) ([klirichek, #3431](https://github.com/manticoresoftware/manticoresearch/pull/3431#discussion_r2160363440))
6. **Copied code**, including three classes that differ only in assert texts. ([tomatolog, #3865](https://github.com/manticoresoftware/manticoresearch/pull/3865#discussion_r2496087260)) ([glookka, #4034](https://github.com/manticoresoftware/manticoresearch/pull/4034#discussion_r2679271007))
7. **A system mutex held where a coroutine can pause.** ([klirichek, #3431](https://github.com/manticoresoftware/manticoresearch/pull/3431#discussion_r2149017468)) ([tomatolog, #5109](https://github.com/manticoresoftware/manticoresearch/pull/5109#issuecomment-7009193942))
8. **An old master or agent breaks** because the protocol changed without a version. ([tomatolog, #3682](https://github.com/manticoresoftware/manticoresearch/pull/3682#discussion_r2281732677))
9. **Extra work on a path that every query takes.** ([tomatolog, #3790](https://github.com/manticoresoftware/manticoresearch/pull/3790#pullrequestreview-3317934501)) ([klirichek, #5079](https://github.com/manticoresoftware/manticoresearch/pull/5079#discussion_r4629186996)) ([tomatolog, #5177](https://github.com/manticoresoftware/manticoresearch/pull/5177#pullrequestreview-6260866961))
10. **Comments that repeat the code.** ([klirichek, #4873](https://github.com/manticoresoftware/manticoresearch/pull/4873#discussion_r3921242202)) ([glookka, #4034](https://github.com/manticoresoftware/manticoresearch/pull/4034#discussion_r2713437044))

## 2. Porting Buddy features

**Status: experience, not binding.** Buddy is gone; this section keeps what the first port and its review taught. The migration in [migration.md](migration.md) followed its own design. Where this section and the plan differ, the plan won: the logic of a plugin is preserved and the existing tests pass, while its mechanism was not moved.

The first port, the `EmptyString` plugin, is pull request [#5177](https://github.com/manticoresoftware/manticoresearch/pull/5177). tomatolog rejected its first version and attached three documents ([tomatolog, #5177](https://github.com/manticoresoftware/manticoresearch/pull/5177#pullrequestreview-6260866961)): [GROUNDING.md](https://github.com/user-attachments/files/36097214/GROUNDING.md) (rules for whoever ports the next plugin), [DESIGN.md](https://github.com/user-attachments/files/36097211/DESIGN.md) (where ported code lives) and [REVIEW.md](https://github.com/user-attachments/files/36097206/REVIEW.md). This section is a summary. On 22 December 2026 the pull request was rewritten along these lines; it is still open.

### Decisions the documents record

| Decision | Date | Meaning |
|---|---|---|
| Buddy is not reproduced one to one | 2026-12-09 | Port what a named client needs. Whatever Buddy's regular expressions happened to accept becomes an error, and each difference is listed in the pull request |
| Statements that Buddy emulates with several queries get one directory in `src/` with its own CMake target | 2026-12-08 | No separate repository, no loadable library. The directory name and its header of daemon services are not chosen yet, so these ports wait |
| Large subsystems (Kafka, sharding, the Elasticsearch API) need a written design each | 2026-12-09 | They are not started as an ordinary port |

The first and second decisions are not followed here: the plan preserves the logic of each plugin, and chooses the place for each one separately.

### Four questions before any code

1. What does the daemon already do without Buddy? Run each statement and write down the result. For `EmptyString`, five of eight patterns already worked fully or partly.
2. Who sends this statement, and what do they need back? No named sender, no port.
3. Which kind is it? The kind decides the place:

| Kind | Examples | Place |
|---|---|---|
| A. Statements of other databases' clients | `EmptyString`, unsupported `SHOW`, `manticore.` prefix, `IF NOT EXISTS`, table alias | existing grammars and handlers; no new file |
| B. One statement emulated with several | rename, copy with data, `REPLACE ... SET`, KNN by id, fuzzy, autocomplete, auto-schema | own `STMT_*`, code in the agreed module directory |
| C. Subsystems with background work | Kafka, sharding | maintainers decide, own design |
| D. Foreign protocol | Elasticsearch and Kibana | same; `searchdhttpcompat.cpp` exists |
| E. Tools | backup, metrics, `/cli` table output | one by one |

4. Does the daemon have a mechanism of this kind? A second one next to it is a defect even if it works.

### Must

- Recognise the statement in a grammar and turn it into a statement type. It must not depend on something having failed first.
- For kind B, touch the main code in three places only: a grammar rule, an enum value, one line in the dispatcher.
- Hand the code parsed input. Reply through `RowBuffer_i` and report errors through `StmtErrorReporter_i`.
- Decide every accidental behaviour of the PHP code: keep it for a named client or drop it. List them in the pull request.
- Remove the ported part from Buddy in a paired pull request.

### Must not

- Match raw request text by prefix, substring or regular expression, or match the daemon's own error text.
- Add native code to `searchdbuddy.cpp`, or make native behaviour depend on `HasBuddy()` or `SqlSkipBuddy()`.
- Bring Buddy's structure into C++: payload and handler pairs, ordered plugin lists, emulated PHP functions.
- Answer OK to input that was not understood. The rejected version answered OK to `SET ...; INSERT ...` while the `INSERT` never ran.
- Do work that grows with the request size after a failure. The rejected version spent about 57 ms and a 16 MB copy on each failed 16 MB `INSERT`.
- Give SQL behaviour to endpoints that do not take SQL, such as `/search`.
- Invent an interface, registry or plugin API. If a port seems to need one, stop and ask.

The rewritten pull request shows the expected size for kind A: a few tokens and rules in `sphinxql_extra.y` and `sphinxql_second.y`, two additions in `HandleSetLocal`, cases added to the existing `test_429`, including statements that must keep failing.

## 3. Fix the cause, in the place where it arises

- **Do not turn an assert into a condition.** The assert says what must be true. If it is not, find out why; otherwise the crash moves one level up. ([tomatolog, #4834](https://github.com/manticoresoftware/manticoresearch/pull/4834#discussion_r3879737184)) A later version of the same patch still only hid the bug, and tomatolog replaced it with a real fix. ([tomatolog, #4834](https://github.com/manticoresoftware/manticoresearch/pull/4834#issuecomment-5476972842))
- **Do not return `false` to avoid a crash.** Wrong matching results come later and are harder to trace. ([tomatolog, #4267](https://github.com/manticoresoftware/manticoresearch/pull/4267#discussion_r2822039003))
- **Repair state where it goes bad, not where it is noticed.** One fix cleaned up cluster membership during a later `DROP`. The accepted one corrected it when the node rejoined, where the authoritative table list is known. ([tomatolog, #4302](https://github.com/manticoresoftware/manticoresearch/pull/4302#issuecomment-4182776327))
- **Ask whether the whole model is wrong.** A crash in `@files` looked like a missing check. The cause was that dynamic tables used coroutine pause and resume for passing data, so any lock inside broke them. klirichek rebuilt the exchange. ([klirichek, #4581](https://github.com/manticoresoftware/manticoresearch/pull/4581#pullrequestreview-4344655031))
- **Fix the affected platform only.** A generic patch for a problem seen only with kqueue was called "definitely wrong". ([klirichek, #4266](https://github.com/manticoresoftware/manticoresearch/pull/4266#pullrequestreview-3847907285))
- **One bug, one place.** If two paths have the same logic, make them share it, so that the next bug is fixed once. ([tomatolog, #3881](https://github.com/manticoresoftware/manticoresearch/pull/3881#pullrequestreview-3408869236))
- **Prove that the problem exists.** Hardening against something that "may be" is refused or needs a reproduction. ([klirichek, #4748](https://github.com/manticoresoftware/manticoresearch/pull/4748#issuecomment-5128163566)) About 200 to 300 lines protecting the PID file were judged not worth it. ([klirichek, #4895](https://github.com/manticoresoftware/manticoresearch/pull/4895#pullrequestreview-5244430490))
- **A larger constant is a workaround.** Raising a stack from 128 KB to 1 MB was accepted only with proof that the parser limits nesting, written as a comment. ([klirichek, #5019](https://github.com/manticoresoftware/manticoresearch/pull/5019#pullrequestreview-5795911912)) ([klirichek, #5019](https://github.com/manticoresoftware/manticoresearch/pull/5019#pullrequestreview-5822964651))
- **Look for siblings.** After fixing one query cache key, tomatolog fixed the same mistake in five more expressions ([0e39e511e](https://github.com/manticoresoftware/manticoresearch/commit/0e39e511e57f5129777843b37ea1da8a263487ad), [4c3772d3c](https://github.com/manticoresoftware/manticoresearch/commit/4c3772d3c23208311f8aba97ffe7a069fc61ca39), [ae6dfb4e1](https://github.com/manticoresoftware/manticoresearch/commit/ae6dfb4e19d9c4cc9f2c4f8b57a0a5b95b2bbbef)). A fix for document id order made klirichek list the other places where the same signed comparison can bite. ([klirichek, #5067](https://github.com/manticoresoftware/manticoresearch/pull/5067#pullrequestreview-5870960061))

## 4. Where code goes

- **Do not grow `searchd.cpp`.** It is being split up. New daemon code goes to a new file in `src/daemon`, added to its `CMakeLists.txt`. ([klirichek, #3431](https://github.com/manticoresoftware/manticoresearch/pull/3431#discussion_r2160334289))
- **No logic in grammar files.** Code inside a bison rule is hard to debug. Set fields in the rule and extend the handler, for example `HandleMysqlSet`. ([klirichek, #3431](https://github.com/manticoresoftware/manticoresearch/pull/3431#discussion_r2160355654))
- **A function does what its name says.** `RewriteHeader` rewrites the header. Upgrading other files belongs to its caller. Casting away `const` to do more was rejected. ([klirichek, #4858](https://github.com/manticoresoftware/manticoresearch/pull/4858#discussion_r3894151381))
- **Loading a table does not repair it.** Refuse the table with a clear message and point to `indextool`. ([klirichek, #4858](https://github.com/manticoresoftware/manticoresearch/pull/4858#discussion_r3894116481)) ([klirichek, #4858](https://github.com/manticoresoftware/manticoresearch/pull/4858#pullrequestreview-5066029048))
- **A setting stays with its owner.** Table defaults for ranker and boolean mode were first copied into the query object. The review asked to keep them in the table and pass the effective value to the parser and ranker, because every path had to remember the copy, and one (`MultiQueryEx`) forgot. ([tomatolog, #4608](https://github.com/manticoresoftware/manticoresearch/pull/4608#issuecomment-4647095538))
- **Session state lives in the session.** Prepared statements in a global table could be run by another client. ([klirichek, #3431](https://github.com/manticoresoftware/manticoresearch/pull/3431#discussion_r2149014233)) Profiling switched on by one session affected others ([c73ad72c5](https://github.com/manticoresoftware/manticoresearch/commit/c73ad72c5c68990f7ea2be836e04ce7b2988465b)).
- **A new kind of data gets its own type.** T-digest state stored as a string attribute forced a check on every string copy; it became a separate attribute type. ([tomatolog, #4175](https://github.com/manticoresoftware/manticoresearch/pull/4175#pullrequestreview-3853482974))
- **Separate the independent parts.** An unrelated fix found on the way becomes its own issue and pull request. ([klirichek, #4786](https://github.com/manticoresoftware/manticoresearch/pull/4786#discussion_r3932219146))
- **Header files expose what others need.** Constants and strings stay in the `.cpp`, with an accessor if necessary. ([glookka, #4034](https://github.com/manticoresoftware/manticoresearch/pull/4034#discussion_r2713444277)) Do not export a function only to test it (GROUNDING.md, section 6).

## 5. What already exists

Search here before writing a helper. The last column says who pointed to it.

| Need | Use | Source |
|---|---|---|
| Set of strings | `sph::StringSet` | ([klirichek, #4886](https://github.com/manticoresoftware/manticoresearch/pull/4886#discussion_r3946529935)) |
| Hash, vector, string | `CSphOrderedHash`, `CSphVector`, `CSphString`, also in unit tests | ([klirichek, #4779](https://github.com/manticoresoftware/manticoresearch/pull/4779#discussion_r3810137319)) |
| Building text, lists with separators | `StringBuilder_c`, which handles delimiters itself | ([klirichek, #3431](https://github.com/manticoresoftware/manticoresearch/pull/3431#discussion_r2168345485)) |
| Escaping for SQL | `SqlEscapedBuilder_c`; it extends `StringBuilder_c`, so use one builder, not two | ([klirichek, #3431](https://github.com/manticoresoftware/manticoresearch/pull/3431#discussion_r2160321842)) ([klirichek, #4913](https://github.com/manticoresoftware/manticoresearch/pull/4913#discussion_r4037107115)) |
| Reading binary data from memory | `MemoryReader_c` | ([tomatolog, #4414](https://github.com/manticoresoftware/manticoresearch/pull/4414#discussion_r3028325725)) |
| Word and token size limits | `SPH_MAX_WORD_LEN`, `MAX_KEYWORD_BYTES` | ([tomatolog, #4414](https://github.com/manticoresoftware/manticoresearch/pull/4414#discussion_r3028318748)) |
| Character checks | `sphIsAlpha`, `sphIsAttr`, `sphIsDigital`, `sphIsInteger`; not `isalpha`, whose result depends on the locale | ([klirichek, #4779](https://github.com/manticoresoftware/manticoresearch/pull/4779#discussion_r3810219314)) ([klirichek, #4779](https://github.com/manticoresoftware/manticoresearch/pull/4779#discussion_r3818808774)) |
| Path separator | `IsSlash` | ([klirichek, #4779](https://github.com/manticoresoftware/manticoresearch/pull/4779#discussion_r3810190920)) |
| Limiting a value | `Clamp` | ([klirichek, #2799](https://github.com/manticoresoftware/manticoresearch/pull/2799#discussion_r1863377969)) |
| Prefix of internal attributes | `GetInternalAttrPrefix()` | ([glookka, #3936](https://github.com/manticoresoftware/manticoresearch/pull/3936#discussion_r2573052607)) |
| Is an attribute a pointer to allocated data | `sphIsDataPtrAttr()` and the schema, not a separate list of pointers | ([glookka, #3936](https://github.com/manticoresoftware/manticoresearch/pull/3936#discussion_r2573052909)) |
| Column definition packets | the existing MySQL column code | ([klirichek, #3431](https://github.com/manticoresoftware/manticoresearch/pull/3431#discussion_r2160318642)) |
| One-row reply | `DataTableOneline` | ([klirichek, #4835](https://github.com/manticoresoftware/manticoresearch/pull/4835#discussion_r3829227800)) |
| Running with a larger stack | `Threads::Coro::ContinueBool`, which also covers "no change needed" | ([klirichek, #5019](https://github.com/manticoresoftware/manticoresearch/pull/5019#discussion_r4510429157)) |
| Statement that only answers OK | `DefaultOk()`, `STMT_DUMMY` | GROUNDING.md |
| SQL from inside the daemon | `session::Execute` with a `RowBuffer_i` | DESIGN.md |

If similar code exists but cannot be called as it is, extract the common part and use it from both places. ([klirichek, #4909](https://github.com/manticoresoftware/manticoresearch/pull/4909#discussion_r4043914475)) ([tomatolog, #3865](https://github.com/manticoresoftware/manticoresearch/pull/3865#discussion_r2496156105))

## 6. Size and shape of a change

- **Try the smallest version first.** For one hang, a hash rebuild moved a few lines up replaced changes in four files. ([klirichek, #4859](https://github.com/manticoresoftware/manticoresearch/pull/4859#discussion_r3879223525)) A new class for signed subtraction became a one-line change in an existing macro call. ([klirichek, #4550](https://github.com/manticoresoftware/manticoresearch/pull/4550#discussion_r3289984459))
- **Follow the neighbour's form.** Next to a four-line special case, add another four-line special case, not a selector with internal logic. ([klirichek, #4835](https://github.com/manticoresoftware/manticoresearch/pull/4835#discussion_r3829227800))
- **Remove what no longer does anything.** tomatolog deleted part of a fix and the test still passed, so that part stayed out. ([tomatolog, #4181](https://github.com/manticoresoftware/manticoresearch/pull/4181#pullrequestreview-3727353749)) Unused fields, flags and always-true conditions go too. ([klirichek, #3431](https://github.com/manticoresoftware/manticoresearch/pull/3431#discussion_r2168302716)) ([klirichek, #3431](https://github.com/manticoresoftware/manticoresearch/pull/3431#discussion_r2160350499)) ([klirichek, #2799](https://github.com/manticoresoftware/manticoresearch/pull/2799#discussion_r1863368931))
- **Optional optimisations must earn their complexity.** A path that saved one copy per query added five new names and was removed. ([tomatolog, #4175](https://github.com/manticoresoftware/manticoresearch/pull/4175#pullrequestreview-3853482974))
- **No compatibility code for data that was never released.** ([tomatolog, #4175](https://github.com/manticoresoftware/manticoresearch/pull/4175#pullrequestreview-3853482974)) The same holds for version numbers: a new format in a branch starts at version 1. ([tomatolog, #4414](https://github.com/manticoresoftware/manticoresearch/pull/4414#discussion_r3028333758))
- **Prefer plain sequential logic.** Pending jobs, shared pointers and callbacks only to keep log lines in order were "not worth it". ([klirichek, #4091](https://github.com/manticoresoftware/manticoresearch/pull/4091#discussion_r2911769969))
- **Do not add restrictions without a reason.** "Why is it forbidden?" was asked about options that could not be combined. ([klirichek, #4786](https://github.com/manticoresoftware/manticoresearch/pull/4786#discussion_r3932255079))

## 7. Names, formatting, comments

The coding standard is mandatory; if it does not answer the question, copy the surrounding code.

- Tabs of width 4, one space inside parentheses with arguments: `Call ( iFirst, sSecond )`, `Call()`, `Short(i)`.
- Members start with `m_`. A type letter follows: `i` int, `u` unsigned, `b` bool, `f` float, `s` string, `sz` zero-terminated `char *`, `d` array, `h` hash, `p` pointer, `e` enum, `t` other types. Example: `m_dAttrsWithModels`.
- Types end with `_c` (class), `_t` (struct), `_i` (interface), `_e` (enum). Constants are `ALL_CAPS`.
- Wrong prefixes are corrected in review: `uStreamLength` for a `DWORD` ([klirichek, #630](https://github.com/manticoresoftware/manticoresearch/pull/630#discussion_r710215544)), `d` and not `p` for a vector ([klirichek, #605](https://github.com/manticoresoftware/manticoresearch/pull/605#discussion_r698994196)), no `snake_case` ([glookka, #3792](https://github.com/manticoresoftware/manticoresearch/pull/3792#pullrequestreview-3317806593)) ([klirichek, #2432](https://github.com/manticoresoftware/manticoresearch/pull/2432#discussion_r1702781094)).
- Names say what the thing is. `Waitable` "explains nearly nothing" ([klirichek, #4091](https://github.com/manticoresoftware/manticoresearch/pull/4091#discussion_r2911514802)), and `LoadV3` does not fit a format without versions 1 and 2 ([tomatolog, #4414](https://github.com/manticoresoftware/manticoresearch/pull/4414#discussion_r3028347503)). A function tied to one version says so ([klirichek, #4858](https://github.com/manticoresoftware/manticoresearch/pull/4858#discussion_r3894202907)).
- One thing has one name within a function. ([klirichek, #4858](https://github.com/manticoresoftware/manticoresearch/pull/4858#discussion_r3954523226))
- **No unnamed constants.** `"system."` was used in many places together with the number 7. ([klirichek, #4779](https://github.com/manticoresoftware/manticoresearch/pull/4779#discussion_r3818756838)) But do not name a string that is used twice and reads better in place. ([klirichek, #4779](https://github.com/manticoresoftware/manticoresearch/pull/4779#discussion_r3859717002))
- **A list of special names exists once**, not inline in each condition. ([klirichek, #4779](https://github.com/manticoresoftware/manticoresearch/pull/4779#discussion_r3818739685))

**Comments** explain why, and only when the code cannot. Reviewers ask for removal again and again:

- "white is white": what the code does is visible, and the reason belongs in the commit message. ([klirichek, #4841](https://github.com/manticoresoftware/manticoresearch/pull/4841#discussion_r3831022071))
- A comment that repeats the error message on the next line. ([glookka, #4034](https://github.com/manticoresoftware/manticoresearch/pull/4034#discussion_r2713465909))
- A paragraph where "fix #4872" is enough. ([klirichek, #4873](https://github.com/manticoresoftware/manticoresearch/pull/4873#discussion_r3930999166))
- A comment that makes sense only inside the pull request and becomes noise after the merge. ([klirichek, #5198](https://github.com/manticoresoftware/manticoresearch/pull/5198#issuecomment-7700779954))

A comment is expected when a number or a limit comes from outside ([klirichek, #2799](https://github.com/manticoresoftware/manticoresearch/pull/2799#discussion_r1863362277)), when a decision would look wrong without it ([klirichek, #5019](https://github.com/manticoresoftware/manticoresearch/pull/5019#pullrequestreview-5822964651)), and for the purpose of a special case ([klirichek, #4835](https://github.com/manticoresoftware/manticoresearch/pull/4835#discussion_r3829227800)).

## 8. C++ design

- **Contracts are asserts.** Release builds carry no extra checks, so the compiler can optimise. The caller must not break the contract, and tests in debug builds find those who do. ([klirichek, #4859](https://github.com/manticoresoftware/manticoresearch/pull/4859#discussion_r3879193302)) ([klirichek, #4859](https://github.com/manticoresoftware/manticoresearch/pull/4859#discussion_r3879252090)) ([glookka, #3936](https://github.com/manticoresoftware/manticoresearch/pull/3936#discussion_r2573052807)) An assert with a message is better: `assert ( false && "unknown value" )`. ([klirichek, #1900](https://github.com/manticoresoftware/manticoresearch/pull/1900#discussion_r1521199844))
- **Write down an assumption as an assert.** For example, that the last filter is the one from `HAVING`. ([glookka, #3828](https://github.com/manticoresoftware/manticoresearch/pull/3828#pullrequestreview-3371604130))
- **Input from outside is not a contract.** User values, network data and files are checked and give an error.
- **Do not pass a pointer with a `nullptr` default** for something the only caller always has. Take a reference. tomatolog named this as a typical habit of language models. ([tomatolog, #3990](https://github.com/manticoresoftware/manticoresearch/pull/3990#issuecomment-3589571655))
- **Enums, not two booleans.** `Validate ( sName, false, true )` says nothing at the call. ([klirichek, #4779](https://github.com/manticoresoftware/manticoresearch/pull/4779#discussion_r3859667433)) ([klirichek, #4779](https://github.com/manticoresoftware/manticoresearch/pull/4779#discussion_r3859678743))
- **One state, one variable.** An enum with "not equal" next to an existing "exclude" flag created combinations nobody handled. ([klirichek, #1900](https://github.com/manticoresoftware/manticoresearch/pull/1900#discussion_r1521377310))
- **Return an error type, do not parse error text.** Even less text produced by our own code. ([glookka, #4034](https://github.com/manticoresoftware/manticoresearch/pull/4034#discussion_r2713461226))
- **One class with a parameter instead of clones.** ([tomatolog, #3865](https://github.com/manticoresoftware/manticoresearch/pull/3865#discussion_r2496087260)) ([tomatolog, #3865](https://github.com/manticoresoftware/manticoresearch/pull/3865#discussion_r2496125142))
- **Specialise by deriving**, so that the common case keeps its speed and its code. ([tomatolog, #1900](https://github.com/manticoresoftware/manticoresearch/pull/1900#discussion_r1508783705))
- **Do not repeat a block inside one function.** ([glookka, #4034](https://github.com/manticoresoftware/manticoresearch/pull/4034#discussion_r2679271520)) Validation goes into its own function, not into a `switch` branch. ([glookka, #4034](https://github.com/manticoresoftware/manticoresearch/pull/4034#discussion_r2679270789))
- Use `switch` for a choice by type. ([klirichek, #3431](https://github.com/manticoresoftware/manticoresearch/pull/3431#discussion_r2168330069)) Invert a condition instead of a lone `continue` when there is only one alternative. ([klirichek, #4921](https://github.com/manticoresoftware/manticoresearch/pull/4921#discussion_r4059184518)) Avoid conditions like "if a==b then a=b". ([klirichek, #4841](https://github.com/manticoresoftware/manticoresearch/pull/4841#discussion_r3841609837))
- **Report the error that happened**, not the first field that could hold one. ([glookka, #3885](https://github.com/manticoresoftware/manticoresearch/pull/3885#pullrequestreview-3443916584))

## 9. Memory and strings

- **Do not copy to convert.** Three buffers per call in a lowercase function were rejected, because it runs for every document. Pass a view: `Str_t` or `VecTraits_T`. ([tomatolog, #3790](https://github.com/manticoresoftware/manticoresearch/pull/3790#discussion_r2416077389)) ([tomatolog, #3790](https://github.com/manticoresoftware/manticoresearch/pull/3790#pullrequestreview-3317934501))
- **An iterator does not copy its input.** The list may be huge, or mapped from a file. ([klirichek, #4869](https://github.com/manticoresoftware/manticoresearch/pull/4869#discussion_r3880659864))
- **Use a view for data already in memory** instead of building a temporary vector, and reuse scratch buffers in code that runs per group. ([tomatolog, #4175](https://github.com/manticoresoftware/manticoresearch/pull/4175#pullrequestreview-3745738798))
- **Know who owns each buffer.** Returned data is either given to the caller or freed on every path. ([tomatolog, #605](https://github.com/manticoresoftware/manticoresearch/pull/605#discussion_r697204271))
- **No extra ownership layers.** A `CSphFixedVector` is already a pointer and a size; `unique_ptr` around it adds nothing. ([klirichek, #4091](https://github.com/manticoresoftware/manticoresearch/pull/4091#discussion_r2911373390))
- **Mind alignment.** Casting packed bytes to a struct is undefined behaviour on some processors. ([tomatolog, #4175](https://github.com/manticoresoftware/manticoresearch/pull/4175#pullrequestreview-3745738798))
- **`SetSprintf` cuts at 1,023 characters.** Use `StringBuilder_c` for text of unknown length. ([klirichek, #4631](https://github.com/manticoresoftware/manticoresearch/pull/4631#discussion_r3448584312))
- **No string object for a constant message.** ([klirichek, #3789](https://github.com/manticoresoftware/manticoresearch/pull/3789#discussion_r2391244381))

## 10. Threads, coroutines and locks

This is where the worst bugs came from.

- **Assume that any wait can continue on another thread.** A system mutex must then not be held, because unlocking from another thread has undefined results. Use `Coro::Mutex_c` and `Coro::RWLock_c` with `SccRL_t` and `SccWL_t`. ([klirichek, #3431](https://github.com/manticoresoftware/manticoresearch/pull/3431#discussion_r2149017468)) ([klirichek, #3431](https://github.com/manticoresoftware/manticoresearch/pull/3431#discussion_r2160348691)) The percolate table hung for exactly this reason: it held a system lock while the binlog waited on a coroutine mutex. ([tomatolog, #5109](https://github.com/manticoresoftware/manticoresearch/pull/5109#issuecomment-7009193942))
- **Say what a lock protects.** Mark data with `GUARDED_BY` and functions with `REQUIRES` or `EXCLUDES`; clang checks them. ([klirichek, #3431](https://github.com/manticoresoftware/manticoresearch/pull/3431#discussion_r2149017468))
- **Lock for the shortest time.** Take the value out and release before substituting parameters ([klirichek, #3431](https://github.com/manticoresoftware/manticoresearch/pull/3431#discussion_r2160333221)), and never hold a global lock while a query runs, which can take hours ([klirichek, #3431](https://github.com/manticoresoftware/manticoresearch/pull/3431#discussion_r2168340457)). A table read lock over a whole commit was refused; it belongs in the preparation step only. ([tomatolog, #4862](https://github.com/manticoresoftware/manticoresearch/pull/4862#discussion_r3869966345))
- **No lock is better than a lock.** Data that belongs to one session needs none. ([klirichek, #3431](https://github.com/manticoresoftware/manticoresearch/pull/3431#discussion_r2149017468))
- **Keep a fixed lock order.** All writes hung when the flush task held the binlog list lock while waiting for tables, and a table held its lock while waiting for that list. The fix works on a snapshot. [993c2ae2a](https://github.com/manticoresoftware/manticoresearch/commit/993c2ae2a9e00480df9f5652e8f4a5ef0ebfe83d)
- **Find the serial section.** Disk chunk saving is protected by running in one serial worker. A wait inside opens it to other tasks. The right fix moved the wait to where changes are still collected. ([klirichek, #4217](https://github.com/manticoresoftware/manticoresearch/pull/4217#pullrequestreview-3789845889))
- **Background jobs must outlive nothing they use.** Jobs and timers that touched destroyed tables caused three separate fixes in December 2026: [b050c43fa](https://github.com/manticoresoftware/manticoresearch/commit/b050c43fa703d24e44f3b7fee8f196ff0c986c4a), [bc89fe896](https://github.com/manticoresoftware/manticoresearch/commit/bc89fe896c5e8f965908ca8a51e079023fad6f88), [69ebc4d05](https://github.com/manticoresoftware/manticoresearch/commit/69ebc4d059c9dc42e8f4bc54f76c5dbbde839300). A timer belongs to its table as a member, and the destructor cancels it and waits ([b8ded4507](https://github.com/manticoresoftware/manticoresearch/commit/b8ded45076d49ce23460edcc3911a34b8b5a526b)).
- **Do not queue work without a limit.** Each search queued a check that did nothing. At most one pending check per table is enough. [f7249a4fe](https://github.com/manticoresoftware/manticoresearch/commit/f7249a4fe1f37b404a927621f8daee3eff9bc3ea)
- **Nothing extra on a coroutine switch.** Most coroutines do network or merge work and have no query. ([klirichek, #5079](https://github.com/manticoresoftware/manticoresearch/pull/5079#discussion_r4629186996)) ([klirichek, #5012](https://github.com/manticoresoftware/manticoresearch/pull/5012#pullrequestreview-5795803942))
- **Copy crash information only for parallel tasks.** One task with one owner needs no copy. ([klirichek, #5019](https://github.com/manticoresoftware/manticoresearch/pull/5019#discussion_r4547782829))
- **Snapshot and its number are read together.** Saving data first and reading the transaction number later lost rules after a crash. ([tomatolog, #5109](https://github.com/manticoresoftware/manticoresearch/pull/5109#issuecomment-7009193942))

## 11. SQL parsing and execution

- The main grammar runs first, then `ParseDdlEx`, `ParseSecond`, `ParseDebugCmd` and `ParseExtra` (`ParseNext` in `src/searchdsql.cpp`). Put a statement where its neighbours are.
- **Extending an expression rule needs tests and documentation.** `@@variables` are printed values, not general operands. ([klirichek, #3431](https://github.com/manticoresoftware/manticoresearch/pull/3431#discussion_r2168382722))
- **Never build a query by replacing text.** A value containing `?` was taken for the next placeholder. Split once and store the parts. ([klirichek, #3431](https://github.com/manticoresoftware/manticoresearch/pull/3431#discussion_r2160331662)) ([klirichek, #3431](https://github.com/manticoresoftware/manticoresearch/pull/3431#discussion_r2168332954))
- **Check write permission only for writes.** Preparing a `SELECT` is not a modification. ([klirichek, #3431](https://github.com/manticoresoftware/manticoresearch/pull/3431#discussion_r2168318073))
- **A batch is OK only if every statement ran.** Batches may combine only `SELECT`, `SHOW` and `SET`; everything else is sent one by one. ([klirichek, #4834](https://github.com/manticoresoftware/manticoresearch/pull/4834#discussion_r3863223476))
- **Validate at definition time.** A wrong ranker name accepted by `CREATE TABLE` failed at every later search. Check SQL, stored metadata and the config file with the same function. ([tomatolog, #4608](https://github.com/manticoresoftware/manticoresearch/pull/4608#issuecomment-4647095538))
- **Every path gets the feature**: single query, `MultiQueryEx`, RT, plain, distributed, columnar, JSON and SQL. Batched queries skipped the field filter until [401f9a005](https://github.com/manticoresoftware/manticoresearch/commit/401f9a0053b9491337a8576e9e1e0968a7db824c).
- **Unsupported client statements** get a small stub with a comment and a named client, such as [b5b060ee4](https://github.com/manticoresoftware/manticoresearch/commit/b5b060ee40e93106b0b865f0dc23bb7a26ef0c11).

## 12. Protocols, files and upgrades

**Between daemons.** Agents are upgraded first, then masters. So a new agent must read the old format, and an old agent must refuse a newer master with a clear error. ([tomatolog, #3682](https://github.com/manticoresoftware/manticoresearch/pull/3682#discussion_r2285166447))

- Any change to the search request increases the version in `src/searchdaemon.h`, and the reader keeps a branch for older versions. ([tomatolog, #3682](https://github.com/manticoresoftware/manticoresearch/pull/3682#discussion_r2281732677))
- Make the protocol change a separate commit near the end of the work. ([tomatolog, #1900](https://github.com/manticoresoftware/manticoresearch/pull/1900#discussion_r1508634881)) ([tomatolog, #1900](https://github.com/manticoresoftware/manticoresearch/pull/1900#discussion_r1508786076))
- Test with an old client. `sphinxapi.php` in the test suite uses the old version. ([tomatolog, #3682](https://github.com/manticoresoftware/manticoresearch/pull/3682#discussion_r2285166447))
- Remember settings that travel as files. Table metadata is replicated without a protocol check, so an old node may ignore a new key silently. ([tomatolog, #4608](https://github.com/manticoresoftware/manticoresearch/pull/4608#issuecomment-4647095538))

**On disk.**

- Header and data files change together, in the operation that writes them. ([klirichek, #4858](https://github.com/manticoresoftware/manticoresearch/pull/4858#pullrequestreview-5066029048))
- If released versions wrote a wrong format, raise the version so that every newer file is known to be good, and check only the suspicious ones. ([klirichek, #4858](https://github.com/manticoresoftware/manticoresearch/pull/4858#discussion_r3954508262))
- Offer a repair tool, not only an error. ([klirichek, #4858](https://github.com/manticoresoftware/manticoresearch/pull/4858#pullrequestreview-5137436608))
- Record format changes in [doc/internals-format-versions.txt](doc/internals-format-versions.txt).

**For users.** An unwanted rename of a visible name was withdrawn as a breaking change. ([klirichek, #4050](https://github.com/manticoresoftware/manticoresearch/pull/4050#issuecomment-3673885876))

## 13. Numbers, limits and the query cache

- **Document ids are unsigned**, although the code stores them signed. Compare them as unsigned. ([klirichek, #5067](https://github.com/manticoresoftware/manticoresearch/pull/5067#pullrequestreview-5870960061))
- **Sums can overflow.** `offset + limit` did, and returned no rows. Add as 64-bit, then clamp ([568df1b41](https://github.com/manticoresoftware/manticoresearch/commit/568df1b4153d10a53977a2a1cf33b9c9ac09715a)).
- **Out-of-range input is an error, not a cut** ([a47c7bf48](https://github.com/manticoresoftware/manticoresearch/commit/a47c7bf4873ff9b91371846aeb825b1c11b837a0)). An exception exists for a named client: MySQL tools send `LIMIT 18446744073709551615` for "all rows", which is capped ([721b5dd15](https://github.com/manticoresoftware/manticoresearch/commit/721b5dd151dacaf906540bc5137d878453c64024)).
- **Check the exact limit.** Oversampling must be at least 1.0, not only above 0. ([glookka, #3789](https://github.com/manticoresoftware/manticoresearch/pull/3789#pullrequestreview-3313088193)) If one parameter is checked, check the others too. ([glookka, #3789](https://github.com/manticoresoftware/manticoresearch/pull/3789#pullrequestreview-3293599201))
- **A wider type costs memory for everyone.** Changing results from 32 to 64 bits required measurements. ([tomatolog, #4550](https://github.com/manticoresoftware/manticoresearch/pull/4550#issuecomment-4476290441))
- **Every new argument, flag or option becomes part of the query cache key.** Otherwise one query gets the cached result of another. Hash contents, not addresses or offsets, and include child expressions: [e05153040](https://github.com/manticoresoftware/manticoresearch/commit/e05153040f2ffb08191e6e8f9a7dc8f80c22d764), [0e39e511e](https://github.com/manticoresoftware/manticoresearch/commit/0e39e511e57f5129777843b37ea1da8a263487ad), [ae6dfb4e1](https://github.com/manticoresoftware/manticoresearch/commit/ae6dfb4e19d9c4cc9f2c4f8b57a0a5b95b2bbbef), [faa000acb](https://github.com/manticoresoftware/manticoresearch/commit/faa000acb914d8644e8a097b9ce33ff6c465b044). The macros are in `src/exprtraits.h`; `CALC_POD_HASH` on a string hashes its pointer, use `CALC_STR_HASH`.

## 14. Performance

- **Find out how often the code runs.** Per document, per match and per coroutine switch are the paths where copies, virtual calls and extra loops are refused. ([tomatolog, #3790](https://github.com/manticoresoftware/manticoresearch/pull/3790#pullrequestreview-3317934501)) ([tomatolog, #4175](https://github.com/manticoresoftware/manticoresearch/pull/4175#pullrequestreview-3745738798))
- **The reverse holds too.** Tuning code that runs once at model load was called pointless. ([glookka, columnar#123](https://github.com/manticoresoftware/columnar/pull/123#discussion_r2717583294))
- **Failure is a hot path.** Large failed inserts go through it (section 2).
- **Measure before and after**, with the script in the pull request: data, schema, queries, timing. ([tomatolog, #4175](https://github.com/manticoresoftware/manticoresearch/pull/4175#issuecomment-3841832009)) For result types: large result sets, full scans with a filter, and grouping, with `cutoff=0`, and memory use as well as time. ([tomatolog, #4550](https://github.com/manticoresoftware/manticoresearch/pull/4550#issuecomment-4476290441))
- **Drop an optimisation that does not help.** Removing a double buffer slowed inserts and was abandoned. ([tomatolog, #4065](https://github.com/manticoresoftware/manticoresearch/pull/4065#issuecomment-5585046173))
- **A limit may stop early only if every row counts.** Cutoff on an iterator lost results when rows were filtered later. ([tomatolog, #5138](https://github.com/manticoresoftware/manticoresearch/pull/5138#issuecomment-7218046324))

## 15. Tests

### Choosing the kind

| Kind | Use for |
|---|---|
| Ubertest | behaviour of the daemon alone; simultaneous sessions are supported, as in `test_316` ([klirichek, #3982](https://github.com/manticoresoftware/manticoresearch/pull/3982#discussion_r2821687946)) |
| CLT | tools, Buddy, clusters, restarts, anything outside one daemon ([klirichek, #3982](https://github.com/manticoresoftware/manticoresearch/pull/3982#pullrequestreview-3819152222)) |
| Unit test in `src/gtests` | a self-contained function with edge cases ([klirichek, #4779](https://github.com/manticoresoftware/manticoresearch/pull/4779#discussion_r3818747645)) |

- Every code change has a test ([klirichek, #4845](https://github.com/manticoresoftware/manticoresearch/pull/4845#pullrequestreview-5007171082)), and the test fails without the fix.
- **Extend the test that covers the area** instead of adding a similar one. ([klirichek, #4835](https://github.com/manticoresoftware/manticoresearch/pull/4835#discussion_r3829242705))
- New `<custom_test>` blocks are not accepted in ubertests; use CLT. ([tomatolog, #4790](https://github.com/manticoresoftware/manticoresearch/pull/4790#pullrequestreview-4903951615))
- Use RT mode without `indexer` when possible. ([klirichek, #4795](https://github.com/manticoresoftware/manticoresearch/pull/4795#pullrequestreview-4905037461)) Good examples: `test_507` for RT, `test_430` for the binary protocol through a distributed table that points to itself. ([klirichek, #4878](https://github.com/manticoresoftware/manticoresearch/pull/4878#issuecomment-5505215488))

### Ubertests

- One statement per line. Several statements on a line are sent as one batch, which works only for `SELECT`, `SHOW` and `SET`; end such a line with `;;`. ([klirichek, #4834](https://github.com/manticoresoftware/manticoresearch/pull/4834#discussion_r3863206883))
- SQL goes into `<sphinxql>`. A plain `<query>` searches for the words "show table status". ([klirichek, #5159](https://github.com/manticoresoftware/manticoresearch/pull/5159#discussion_r4868930466))
- **Read `report.txt` line by line before saving the model.** A saved mistake becomes the expected behaviour. ([klirichek, #3431](https://github.com/manticoresoftware/manticoresearch/pull/3431#discussion_r2160366273)) ([klirichek, #5159](https://github.com/manticoresoftware/manticoresearch/pull/5159#discussion_r4868930466)) Check new numbers against the raw data. ([tomatolog, #3682](https://github.com/manticoresoftware/manticoresearch/pull/3682#discussion_r2285179975))
- Commit `test.xml` and `model.bin` together, in `test/test_NNN` with a free number. ([klirichek, #4909](https://github.com/manticoresoftware/manticoresearch/pull/4909#discussion_r4059210449)) ([klirichek, #4779](https://github.com/manticoresoftware/manticoresearch/pull/4779#discussion_r3859776919))
- For parallel execution use `threads_ex`. `threads=4` promises nothing. ([klirichek, #4831](https://github.com/manticoresoftware/manticoresearch/pull/4831#discussion_r3946507078))
- A race test must fail on every run without the fix, or repeat often enough. One failure in seven tries was not enough. ([klirichek, #4834](https://github.com/manticoresoftware/manticoresearch/pull/4834#discussion_r3869442764))
- Remove unrelated settings, columns and queries. ([klirichek, #1900](https://github.com/manticoresoftware/manticoresearch/pull/1900#discussion_r1521210243)) ([tomatolog, #605](https://github.com/manticoresoftware/manticoresearch/pull/605#discussion_r697190870))

### What to cover

- All combinations of the options that real callers use ([klirichek, #4779](https://github.com/manticoresoftware/manticoresearch/pull/4779#discussion_r3859667433)) ([klirichek, #4779](https://github.com/manticoresoftware/manticoresearch/pull/4779#discussion_r3859697232)), the edge values, and statements that must fail.
- Distributed tables, both kinds: results from agents and merged local tables. ([tomatolog, #3865](https://github.com/manticoresoftware/manticoresearch/pull/3865#pullrequestreview-3408871444))
- Sharding with several nodes and replication, not one instance. ([klirichek, #4779](https://github.com/manticoresoftware/manticoresearch/pull/4779#discussion_r3863115852))
- The successful case, not only the errors. ([klirichek, #3431](https://github.com/manticoresoftware/manticoresearch/pull/3431#discussion_r2169011094))
- If a statement runs in two ways, run it both ways and compare. ([klirichek, #3431](https://github.com/manticoresoftware/manticoresearch/pull/3431#discussion_r2160366273))

### Unit tests

- Use our containers, not `std::` ones, so that the real code path is tested. ([klirichek, #4779](https://github.com/manticoresoftware/manticoresearch/pull/4779#discussion_r3810137319)) Do not test third-party behaviour. ([klirichek, #4779](https://github.com/manticoresoftware/manticoresearch/pull/4779#discussion_r3810158157))
- Write non-ASCII and invisible characters as codes. A test must not be a puzzle for the reader. ([klirichek, #4779](https://github.com/manticoresoftware/manticoresearch/pull/4779#discussion_r3819356539)) ([klirichek, #4779](https://github.com/manticoresoftware/manticoresearch/pull/4779#discussion_r3840571302))
- `ASSERT_*` leaves the function at once, so register cleanup first. ([klirichek, #4779](https://github.com/manticoresoftware/manticoresearch/pull/4779#discussion_r3810179852))

### CLT

- **Check the content.** `wc -l` always prints a number, so expecting "a number" proves nothing. ([klirichek, #4005](https://github.com/manticoresoftware/manticoresearch/pull/4005#discussion_r2581062985)) Neither does "contains AI at least once" when the expected ids are known. ([KlimTodrik, #4269](https://github.com/manticoresoftware/manticoresearch/pull/4269#discussion_r2907068576))
- Do not print "created" before checking. ([sanikolaev, #3982](https://github.com/manticoresoftware/manticoresearch/pull/3982#discussion_r2596854595))
- A lock ends with its connection. A lock taken in one `mysql -e` call is gone in the next, so the test checks nothing. ([sanikolaev, #3982](https://github.com/manticoresoftware/manticoresearch/pull/3982#discussion_r2642108893))
- Add `ORDER BY`. ([KlimTodrik, #3794](https://github.com/manticoresoftware/manticoresearch/pull/3794#discussion_r2408946298)) Put repeated steps into a shared block. ([KlimTodrik, #3794](https://github.com/manticoresoftware/manticoresearch/pull/3794#discussion_r2449090381)) Avoid `sleep`; wait for the condition. ([KlimTodrik, #3794](https://github.com/manticoresoftware/manticoresearch/pull/3794#discussion_r2449055744))
- Do not weaken a test while repairing its setup. ([KlimTodrik, #3794](https://github.com/manticoresoftware/manticoresearch/pull/3794#discussion_r2408975812))

## 16. Documentation

- New statements, options and visible changes are documented in `manual/english` in the same pull request; translations follow.
- Write for the user. Plugin and extension names interest nobody. ([sanikolaev, #4559](https://github.com/manticoresoftware/manticoresearch/pull/4559#discussion_r3218382481)) State defaults ([sanikolaev, #4559](https://github.com/manticoresoftware/manticoresearch/pull/4559#discussion_r3218550298)) and show an example beside the explanation ([sanikolaev, #4559](https://github.com/manticoresoftware/manticoresearch/pull/4559#discussion_r3218413708)).
- Run each example, including its escaping. ([sanikolaev, #4011](https://github.com/manticoresoftware/manticoresearch/pull/4011#discussion_r2612834015)) Prefer the JSON endpoints to `/sql?mode=raw` where they can do the same. ([sanikolaev, #4011](https://github.com/manticoresoftware/manticoresearch/pull/4011#discussion_r2629956823))
- Do not describe internals that the optimizer decides at run time. ([glookka, #3595](https://github.com/manticoresoftware/manticoresearch/pull/3595#discussion_r2225109867))
- Do not write "historical name" about something new. ([sanikolaev, #4559](https://github.com/manticoresoftware/manticoresearch/pull/4559#discussion_r3218491207)) Avoid orders and "there is no ..."; offer the alternative. ([sanikolaev, #4927](https://github.com/manticoresoftware/manticoresearch/pull/4927#discussion_r4070339385)) ([sanikolaev, #4927](https://github.com/manticoresoftware/manticoresearch/pull/4927#discussion_r4070324533))

## 17. Commits and pull requests

- **One problem, one commit.** Two causes behind one report become two commits. ([klirichek, #4485](https://github.com/manticoresoftware/manticoresearch/pull/4485#pullrequestreview-4146821969)) ([klirichek, #4631](https://github.com/manticoresoftware/manticoresearch/pull/4631#discussion_r3448584312)) Formatting is a separate commit or none. ([tomatolog, #1900](https://github.com/manticoresoftware/manticoresearch/pull/1900#discussion_r1510394039))
- **Compare your diff with `main` before the review** and revert every line you cannot explain. ([tomatolog, #1900](https://github.com/manticoresoftware/manticoresearch/pull/1900#discussion_r1508644711)) ([tomatolog, #4175](https://github.com/manticoresoftware/manticoresearch/pull/4175#pullrequestreview-3966868698))
- Subject: `fix: what was wrong for the user`. Body: cause, then the change, then `Fixes #N`. Good models: [993c2ae2a](https://github.com/manticoresoftware/manticoresearch/commit/993c2ae2a9e00480df9f5652e8f4a5ef0ebfe83d), [69ebc4d05](https://github.com/manticoresoftware/manticoresearch/commit/69ebc4d059c9dc42e8f4bc54f76c5dbbde839300), [568df1b41](https://github.com/manticoresoftware/manticoresearch/commit/568df1b4153d10a53977a2a1cf33b9c9ac09715a).
- The description says what changes for a user, not which function was overridden. ([klirichek, #4799](https://github.com/manticoresoftware/manticoresearch/pull/4799#pullrequestreview-4915262160)) For larger fixes: cause, changes, cost, tests, and a before and after table, as in ([tomatolog, #5130](https://github.com/manticoresoftware/manticoresearch/pull/5130#issuecomment-7102450453)) and ([tomatolog, #5138](https://github.com/manticoresoftware/manticoresearch/pull/5138#issuecomment-7218046324)).
- A bug needs a minimal reproduction. ([glookka, #3792](https://github.com/manticoresoftware/manticoresearch/pull/3792#issuecomment-3384837719)) A feature needs an issue that says what problem it solves. ([glookka, #4917](https://github.com/manticoresoftware/manticoresearch/pull/4917#issuecomment-5790461822))
- **Tests pass before you ask for a review.** ([glookka, #3952](https://github.com/manticoresoftware/manticoresearch/pull/3952#pullrequestreview-3477703804)) Explain why a model changed. ([glookka, #3936](https://github.com/manticoresoftware/manticoresearch/pull/3936#pullrequestreview-3520729599))
- Answer every comment, with the commit that fixes it. ([klirichek, #4779](https://github.com/manticoresoftware/manticoresearch/pull/4779#pullrequestreview-5030917602)) A reviewer can be wrong: explain with facts, as in the exchange about the chunk counter. ([tudorvasinca, #4924](https://github.com/manticoresoftware/manticoresearch/pull/4924#discussion_r4081507783)) ([klirichek, #4924](https://github.com/manticoresoftware/manticoresearch/pull/4924#discussion_r4101538558))
- Do not force-push over a reviewer's commits. ([tomatolog, #3840](https://github.com/manticoresoftware/manticoresearch/pull/3840#issuecomment-3425188753))
- Mention problems found on the way and open an issue for them. ([tomatolog, #4175](https://github.com/manticoresoftware/manticoresearch/pull/4175#issuecomment-3958465014))

## 18. Habits of AI-written code that reviewers reject

Reviewers say this openly: test cases written by a model must be "proven and reasonable, because debug these will be us, humans" ([klirichek, #3431](https://github.com/manticoresoftware/manticoresearch/pull/3431#discussion_r2160363440)), and generated code should be reviewed by its author first ([donhardman, manticoresearch-buddy#644](https://github.com/manticoresoftware/manticoresearch-buddy/pull/644#discussion_r2835922647)).

| Habit | What reviewers want | Example |
|---|---|---|
| Extra null checks and early returns "to be safe" | an assert, or the real cause | ([glookka, #3936](https://github.com/manticoresoftware/manticoresearch/pull/3936#discussion_r2573052807)) ([tomatolog, #4834](https://github.com/manticoresoftware/manticoresearch/pull/4834#discussion_r3879737184)) |
| Optional pointer arguments for future callers | a reference for today's caller | ([tomatolog, #3990](https://github.com/manticoresoftware/manticoresearch/pull/3990#issuecomment-3589571655)) |
| A new helper without searching | the existing function | ([klirichek, #4779](https://github.com/manticoresoftware/manticoresearch/pull/4779#discussion_r3810190920)) ([tomatolog, #4414](https://github.com/manticoresoftware/manticoresearch/pull/4414#discussion_r3028325725)) |
| Cloned classes and pasted blocks | one class with a parameter | ([tomatolog, #3865](https://github.com/manticoresoftware/manticoresearch/pull/3865#discussion_r2496125142)) |
| A comment above every line | no comment | ([glookka, #4034](https://github.com/manticoresoftware/manticoresearch/pull/4034#discussion_r2679271336)) ([klirichek, #5079](https://github.com/manticoresoftware/manticoresearch/pull/5079#discussion_r4629152902)) |
| Confident comments that are false | check the claim or remove it | ([glookka, #4034](https://github.com/manticoresoftware/manticoresearch/pull/4034#discussion_r2679270626)) |
| Unrelated clean-up in the same diff | revert it | ([glookka, columnar#123](https://github.com/manticoresoftware/columnar/pull/123#discussion_r2717563061)) ([glookka, columnar#123](https://github.com/manticoresoftware/columnar/pull/123#discussion_r2717595687)) |
| Fixing the place named in the crash log | the place that created the bad state | ([tomatolog, #4302](https://github.com/manticoresoftware/manticoresearch/pull/4302#issuecomment-4182776327)) |
| Leftovers of an abandoned attempt | remove them | ([klirichek, #4407](https://github.com/manticoresoftware/manticoresearch/pull/4407#discussion_r3045272189)) |
| Machinery for a rare case: jobs, flags, modes | sequential code | ([klirichek, #4091](https://github.com/manticoresoftware/manticoresearch/pull/4091#discussion_r2911769969)) |
| Compatibility with formats never released | delete it | ([tomatolog, #4175](https://github.com/manticoresoftware/manticoresearch/pull/4175#pullrequestreview-3853482974)) |
| Reading our own error text | an enum or a flag | ([glookka, #4034](https://github.com/manticoresoftware/manticoresearch/pull/4034#discussion_r2713461226)) |
| Hardening against imagined failures | a reproduction first | ([klirichek, #4895](https://github.com/manticoresoftware/manticoresearch/pull/4895#pullrequestreview-5244430490)) |
| Many similar tests, "performance" tests with 20 statements | a few cases with a purpose | ([klirichek, #3431](https://github.com/manticoresoftware/manticoresearch/pull/3431#discussion_r2160362063)) ([klirichek, #3431](https://github.com/manticoresoftware/manticoresearch/pull/3431#discussion_r2166415701)) |
| Tests with syntax errors saved as expected | read every result | ([klirichek, #3431](https://github.com/manticoresoftware/manticoresearch/pull/3431#discussion_r2160366273)) ([klirichek, #3431](https://github.com/manticoresoftware/manticoresearch/pull/3431#discussion_r2160367136)) |
| `std::string`, `std::unordered_set` in daemon code | our own types | ([klirichek, #4886](https://github.com/manticoresoftware/manticoresearch/pull/4886#discussion_r3946529935)) |
| Copying another system's structure | the daemon's own mechanism | ([tomatolog, #5177](https://github.com/manticoresoftware/manticoresearch/pull/5177#pullrequestreview-6260866961)) |
| Editor and agent files in the commit | leave them out | ([glookka, #4034](https://github.com/manticoresoftware/manticoresearch/pull/4034#discussion_r2679272123)) |

## 19. Where reviewers disagreed

- **Size of an enum.** tomatolog: use `BYTE`, not `char` ([tomatolog, #1900](https://github.com/manticoresoftware/manticoresearch/pull/1900#discussion_r1508632226)). klirichek: leave the default, since padding bytes are undefined and break hashing of the structure ([klirichek, #1900](https://github.com/manticoresoftware/manticoresearch/pull/1900#discussion_r1521560156)). Default to no explicit type unless the value is stored or sent.
- **Copying crash information.** The author kept a test showing that the context is lost ([sanikolaev, #5019](https://github.com/manticoresoftware/manticoresearch/pull/5019#discussion_r4566992615)); klirichek answered that nothing is there to lose ([klirichek, #5019](https://github.com/manticoresoftware/manticoresearch/pull/5019#discussion_r4629361162)). The current HTTP code does not copy it.
- **Compare-and-swap in the chunk counter.** klirichek asked for a plain store and withdrew after the explanation. ([klirichek, #4924](https://github.com/manticoresoftware/manticoresearch/pull/4924#discussion_r4101538558))
- **Local names for short strings.** Both a named constant and the literal were offered; the literal won. ([klirichek, #4779](https://github.com/manticoresoftware/manticoresearch/pull/4779#discussion_r3859717002))

These are single cases, not rules.

## 20. Checklist

**Before coding**
- [ ] The problem is reproduced, and its cause can be explained in two sentences.
- [ ] The place is chosen, and a neighbour that works the same way is named.
- [ ] Section 5 and the code were searched for existing helpers.
- [ ] For a Buddy feature: the four questions of section 2 are answered in writing.

**Code**
- [ ] No assert was replaced with a condition; no error text is parsed.
- [ ] No system mutex is held across a wait; shared data has `GUARDED_BY`.
- [ ] Jobs and timers cannot outlive the table or session they use.
- [ ] New query arguments are in the cache key; sums and limits are safe at the integer edges.
- [ ] Protocol or file format changes have a version and a branch for the old one.
- [ ] Nothing was added to paths that run per document, per switch or per failed request.
- [ ] RT, plain, distributed, columnar, batched, SQL and JSON paths were considered.

**Before committing**
- [ ] Every line of the diff belongs to this change.
- [ ] Every comment explains a reason that the code cannot show.
- [ ] The test fails without the change, and its results were read by eye.
- [ ] Failing cases and edge values are tested.
- [ ] The manual is updated if a user can see the change.
- [ ] The commit message states the problem, the cause and the change.
