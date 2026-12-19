# ADR-0008: SQLite C API equivalents and exclusive transactions — keep SQLite applications and their retry loops working with many writers

**Status:** Accepted (2026-12-19, project owner: option B for `BEGIN IMMEDIATE`/`EXCLUSIVE`, and the API additions to the roadmap). **Requirements:** FR-API-01, FR-API-02, FR-TX-*, CON-08. **Spec:** §5.4. Amends [ADR-0001](0001-concurrency-control.md) (autocommit retry, DDL starvation).

## Context

sqlite-mt reads and writes SQLite format 3 files (ADR-0007), and its Python module is meant to replace `sqlite3` (ADR-0004, ADR-0006). Applications, the Python driver and Django use SQLite through its C API (319 functions in SQLite 3.55.0). A full SQLite C ABI is out of scope (requirements §4), but each family of functions those clients need should have an equivalent in sqlite-mt's own C ABI (M4) and Python layer (M5), with the same meaning where the concurrency model allows.

Some SQLite semantics assume one writer at a time:

- Applications expect `SQLITE_BUSY` before a write, almost never at `COMMIT`; sqlite-mt fails at commit with `CONFLICT`.
- `BEGIN IMMEDIATE` and `BEGIN EXCLUSIVE` take the write lock in SQLite, after which the transaction cannot fail because of other writers. Django 5.1+ can issue `BEGIN IMMEDIATE` (to verify in M6). sqlite-mt has no global writer lock, and the compatibility matrix left their meaning open.
- Hooks (`commit_hook`, `update_hook`) run inside the commit in SQLite; sqlite-mt runs no user code inside the commit critical section (INV-06).
- ADR-0001 forbids an autocommit retry once a user-defined function ran. Django registers functions on every connection, so retries would be off for many ORM statements.
- ADR-0001 records that large DDL may conflict repeatedly under write load (starvation) and expects "a bounded-retry-then-exclusive-mode policy".

## Options considered

**A. `BEGIN IMMEDIATE`/`EXCLUSIVE` as a synonym of `BEGIN DEFERRED`.** Nothing new in the engine. But a transaction the application started precisely to avoid failing at commit can still get `CONFLICT`, which breaks code written for SQLite, and DDL starvation needs a separate remedy.

**B. A real exclusive writer mode.** `BEGIN IMMEDIATE` and `BEGIN EXCLUSIVE` take an engine-wide exclusive-writer token; while it is held no other transaction commits writes, so the exclusive transaction never conflicts. It costs a wait for other writers while it runs, as in SQLite, and one more state in the commit protocol. The same mode serves DDL that keeps conflicting.

## Decision

### Exclusive transactions (option B)

- `BEGIN IMMEDIATE` and `BEGIN EXCLUSIVE` both start an **exclusive transaction**. In SQLite's WAL mode the two are equivalent, and readers are never blocked; sqlite-mt keeps both properties.
- **The token and the commit mutex:** the token is taken and released only while holding the commit mutex, and a commit that has writes checks the token after taking the commit mutex, inside the critical section. If another transaction holds the token, that commit releases the mutex without changing anything and waits for the token, then starts its critical section again. So no write can be accepted between "the token is free" and "the token is taken".
- **Begin:** the transaction takes the token. While another exclusive transaction holds it, the `BEGIN` waits. Then, without holding any mutex or latch, it waits until every accepted commit is visible (`visible_ts` equals the last assigned CTS; from M3 that means durable), and only then takes its snapshot. So its snapshot contains every write that was accepted before it. Both waits count against the connection's `timeout` (D23) and end with `BUSY_TIMEOUT`, the counterpart of SQLite's `SQLITE_BUSY`, giving the token back. The visibility wait also ends with `IO_ERROR` if the database becomes read-only until reopen, like the autocommit retry wait (ADR-0001). Waiting `BEGIN`s take the token in arrival order. A `BEGIN` that is waiting also has priority over commits with writes that have not yet entered their critical section, so a steady stream of commits cannot starve it.
- **While held:** other transactions keep reading and running statements. A commit with writes waits for the token as described above. That wait counts against its `timeout` and ends with `BUSY_TIMEOUT`, and the transaction then **stays active**: the caller may retry `COMMIT` or roll back, as after `SQLITE_BUSY` in SQLite. Read-only commits do not wait.
- **Commit:** no write can have been accepted since the snapshot, so validation never reports `CONFLICT`. The commit can still fail for reasons other than other writers: constraints, I/O (`IO_ERROR`, `COMMIT_OUTCOME_UNKNOWN`), `SNAPSHOT_TOO_OLD` if the long-reader limit expires its snapshot, `INTERRUPTED`, `NO_MEMORY`. The token is released, under the commit mutex, once the commit is accepted, or at rollback. The next exclusive `BEGIN` still sees that commit, because of its visibility wait.
- Transactions that began before the exclusive one and conflict with its writes get `CONFLICT` at their own commit, as before.
- **DDL starvation:** a DDL statement in autocommit that conflicts after its bounded retries is retried once more as an exclusive transaction instead of returning `CONFLICT`. An explicit transaction is never upgraded by the engine; the application uses `BEGIN IMMEDIATE`. Django runs migrations inside `atomic()`, an explicit transaction, so for migrations under write load the Django backend uses `BEGIN IMMEDIATE` for schema changes (to settle in M6).

### Autocommit retry and user functions (amends ADR-0001)

A user-defined function registered as deterministic or innocuous (`SQLITE_DETERMINISTIC`, `SQLITE_INNOCUOUS`; Python `create_function(..., deterministic=True)`) does not prevent the retry of an autocommit statement. Any other function, any callback and any delivered result row still do. A deterministic function promises the same result for the same arguments, not freedom from side effects. If it has side effects (logging, counters), they may happen again on a retry. SQLite gives no promise about how often it calls such a function either, and the documentation says so.

### Error codes

The C ABI reports each `StatusCode` together with the SQLite result code an application expects. Python exceptions carry `sqlite_errorcode` and `sqlite_errorname`, as CPython 3.11+ does. The Python column follows CPython's mapping of SQLite codes to exceptions (`Modules/_sqlite/util.c`); it is checked against CPython before M5.

| sqlite-mt | SQLite code | Python exception |
|---|---|---|
| `CONFLICT` | `SQLITE_BUSY_SNAPSHOT` ("the snapshot is stale, restart the transaction", so SQLite retry loops work) | `OperationalError` |
| `BUSY_TIMEOUT` | `SQLITE_BUSY` | `OperationalError` |
| `SNAPSHOT_TOO_OLD` | `SQLITE_ABORT` | `OperationalError` |
| `CONSTRAINT` | `SQLITE_CONSTRAINT_UNIQUE`, `_PRIMARYKEY`, `_NOTNULL`, ... | `IntegrityError` |
| `INTERRUPTED` | `SQLITE_INTERRUPT` | `OperationalError` |
| `IO_ERROR`, `COMMIT_OUTCOME_UNKNOWN` | `SQLITE_IOERR` (extended codes chosen in M4) | `OperationalError` |
| `CORRUPT` | `SQLITE_CORRUPT` | `DatabaseError` |
| `INCOMPATIBLE_FORMAT` | `SQLITE_NOTADB` | `DatabaseError` |
| `UNSUPPORTED` on a file that is read-only for sqlite-mt | `SQLITE_READONLY` | `OperationalError` |
| `UNSUPPORTED` otherwise | `SQLITE_ERROR` | `OperationalError` or `NotSupportedError` |
| `LIMIT_EXCEEDED` | `SQLITE_TOOBIG` or `SQLITE_RANGE` | `DataError` for `SQLITE_TOOBIG`, `InterfaceError` for `SQLITE_RANGE` (as CPython) |
| `MISUSE` | `SQLITE_MISUSE` | `InterfaceError` (as CPython maps `SQLITE_MISUSE`; misuse the Python layer detects itself, such as a closed cursor, stays `ProgrammingError`) |
| `NO_MEMORY` | `SQLITE_NOMEM` | `MemoryError` |
| `NOT_FOUND` (open) | `SQLITE_CANTOPEN` | `OperationalError` |

### API families

These are added to the C ABI (FR-API-01) or to later milestones (roadmap):

- **M4:**
  - Open flags (read-only, read-write, create), `:memory:` and URI filenames (`mode=ro`, `mode=memory`).
  - `close_v2` semantics: closing with live statements is deferred until they end.
  - `db_readonly`: a file that is read-only for sqlite-mt (ADR-0007) can be detected.
  - `changes64`, `total_changes64`, `last_insert_rowid`: the values of the attempt that committed, never of a discarded autocommit attempt.
  - `get_autocommit`, `txn_state`.
  - `stmt_readonly`: a read-only statement in autocommit starts a read-only transaction.
  - The prepare tail, for running scripts.
  - `busy_timeout`, mapped to the connection `timeout`.
  - `limit`, over the engine `Limits`.
  - Extended error codes with the table above, `errmsg`, `interrupt`, `is_interrupted`.
  - Version functions.
- **M3-11:** a manual checkpoint equivalent to `wal_checkpoint_v2`, returning the frames in the WAL and the frames copied, and an autocheckpoint threshold (SQLite's default is 1000 pages). The modes map as follows:
  - PASSIVE copies what needs no wait.
  - FULL, RESTART and TRUNCATE serialize with the commit critical section.
- **M5:** the exception attributes above, `setlimit`/`getlimit`, named parameters, `complete_statement`.
- **M6:**
  - User functions, aggregates and window functions, under the retry rule above.
  - `progress_handler` and `trace`, run between scan batches with no latch held.
  - `column_decltype`, for `detect_types`.
  - Named shared in-memory databases (`file:name?mode=memory&cache=shared`, one engine per name), if Django's test runner needs them (to verify).
  - The PRAGMAs Django and the driver need (`journal_mode`, `wal_checkpoint`, `foreign_keys`, `table_info`, ...).
- **M9, earlier if operations need it:**
  - Online backup from an MVCC snapshot, which never blocks writers, to a plain SQLite file.
  - `serialize`/`deserialize`.
  - Blob I/O: a write replaces the whole value as one versioned update.
  - A snapshot API (open a read transaction at a given snapshot).
  - Hooks in a split form: a pre-validation hook outside the critical section that may veto (the commit can still conflict afterwards), and a post-commit notification once the commit is visible. Hook events from discarded autocommit attempts are buffered and dropped, never delivered twice.
- **Not provided:**
  - `load_extension` and the extension and virtual-table APIs, session and changeset.
  - Shared cache and `unlock_notify`.
  - UTF-16 variants, deprecated functions, and engine internals (`config`, `mutex_*`, `malloc`, `vfs_*`, `test_control`, ...).
  - `SQLITE_OPEN_FULLMUTEX`: a connection is used by one thread at a time (`MISUSE` otherwise), as `check_same_thread` and DB-API `threadsafety = 1` already state.

## Consequences

- Code written for SQLite keeps working: its `BEGIN IMMEDIATE` transactions never fail with a conflict, and its `SQLITE_BUSY_SNAPSHOT` / `SQLITE_BUSY` retry loops also handle sqlite-mt's commit-time conflicts.
- An exclusive transaction stops other writers' commits while it runs, as SQLite does. Workloads that use `BEGIN IMMEDIATE` everywhere lose most of the multi-writer gain; this is documented, and plain `BEGIN` is the way to get concurrent writers.
- The commit protocol gets one more state (waiting for the token); a commit with writes checks the token inside the critical section, and waiting `BEGIN`s are served in order ahead of new commits.
- As in SQLite, a thread that holds the token on one connection and commits writes on another connection stalls until its timeout: the second commit waits for a token only that thread can release. Documented; the same pattern gives `SQLITE_BUSY` in SQLite.
- `txn_state` reports READ from `BEGIN`, because sqlite-mt takes its snapshot at begin (SQLite: at the first read). Documented in the compatibility matrix.
- Rowids and change counts of retried autocommit statements come from the committed attempt; rowid gaps remain possible (requirements §5 item 3).
- Claims marked "to verify" (Django's `BEGIN IMMEDIATE` option, its in-memory test URIs, function registration in 5.2) are checked against Django and CPython sources before M6 relies on them.

## Verification

- Deterministic interleavings:
  - An exclusive transaction commits while concurrent plain transactions write overlapping rows. Their commits wait, then commit or conflict.
  - A second exclusive `BEGIN` waits and ends with `BUSY_TIMEOUT` after the timeout.
  - Readers are never blocked.
  - The history checker includes exclusive transactions.
- An exclusive `BEGIN` right after another exclusive commit, while that commit is not yet durable (M3), waits for it and does not conflict. A writer that checked the token just before an exclusive `BEGIN` took it cannot install writes the exclusive transaction misses.
- A plain commit that times out waiting for the token stays active, and a retried `COMMIT` succeeds after the token is released.
- DDL under steady write load completes through the exclusive upgrade, and Django migrations under write load (M6).
- Autocommit statements calling a deterministic function are retried; statements calling a non-deterministic one are not.
- The C ABI tests check every row of the error-code table. The Python tests check the exception classes and attributes.
- Backup, hooks and blob I/O each get tests with their milestone.

## Revisit when

- Benchmarks show applications using `BEGIN IMMEDIATE` widely, so that the exclusive mode serializes most work. A finer token (per table, declared in advance) could then be considered.
- Django or CPython behaviour checked in M6 differs from the assumptions above.
