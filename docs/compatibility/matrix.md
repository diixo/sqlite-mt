# Compatibility matrix

**Status:** Baseline at M0. Nothing is implemented yet.
**Levels:** ✅ implemented and tested · 🟡 partial (limits listed) · ❌ unsupported (fails with a clear error) · ⏳ planned for the milestone shown.
**Reference versions (to pin at M4):** SQLite 3.x for differential tests, Python 3.11–3.14, Django 5.2 LTS.

## SQL

| Feature | Status | Milestone | Notes |
|---|---|---|---|
| CREATE TABLE / DROP TABLE | ⏳ | M4 | |
| INSERT / SELECT / UPDATE / DELETE | ⏳ | M4 | |
| WHERE, expressions, ORDER BY, LIMIT | ⏳ | M4 | |
| Bound parameters `?` | ⏳ | M4 | Named parameters `:name` at M5 |
| INTEGER, REAL, TEXT, BLOB, NULL with SQLite affinity rules | ⏳ | M4 | Requirements §5 item 1 |
| PRIMARY KEY | ⏳ | M4 | |
| BEGIN / COMMIT / ROLLBACK | ⏳ | M4 | `BEGIN IMMEDIATE`/`EXCLUSIVE`: an exclusive transaction that never conflicts; other writers' commits wait while it runs, readers are not blocked (ADR-0008) |
| Joins, aggregates, GROUP BY/HAVING, DISTINCT, OFFSET | ⏳ | M6 | |
| Secondary indexes, UNIQUE, NOT NULL, CHECK, FOREIGN KEY | ⏳ | M6 | |
| SAVEPOINT / RELEASE | ⏳ | M6 | |
| ALTER TABLE | ⏳ | M6 | Strategy driven by Django's schema editor |
| CTEs, window functions, triggers, UPSERT, views | ⏳ | M9+ | |
| `PRAGMA` | ⏳ | M6 | Only pragmas the Python driver or Django need (`journal_mode`, `wal_checkpoint`, `foreign_keys`, `table_info`, ..., ADR-0008), each listed here when added |
| Extensions (FTS5, R*Tree, `load_extension`) | ❌ | — | Non-goal (spec §2) |

## Documented intentional differences

| Topic | SQLite | sqlite-mt | Reason |
|---|---|---|---|
| Concurrent writers | One writer at a time | Many; conflicts detected at commit | Product goal |
| Commit of an explicit transaction | Fails only on I/O, constraints, busy | May also fail with a conflict error, reported as `SQLITE_BUSY_SNAPSHOT` so SQLite retry loops apply; the caller retries. A lost uniqueness race is a constraint error. `BEGIN IMMEDIATE` transactions never conflict | ADR-0001, ADR-0008 |
| Transaction state | `txn_state` is NONE after a deferred `BEGIN` until the first read | READ from `BEGIN` (the snapshot is taken at begin) | ADR-0008 |
| Hooks | `commit_hook`/`update_hook` run inside the commit | Split into a pre-validation hook and a post-commit notification (M9) | ADR-0008 |
| Rowid allocation | `max+1`, may reuse; `AUTOINCREMENT` never reuses, gaps only in some failure cases | Per-table counter outside validation, so concurrent inserts do not conflict; gaps after rollback; explicit rowids advance the counter. After the file is opened the counter starts at `max(rowid)+1` (`sqlite_sequence` for `AUTOINCREMENT`), as in SQLite, because the format has no place for it | Requirements §5 item 3, ADR-0007 |
| File format | SQLite format 3 | SQLite format 3 and SQLite's WAL format: files created by SQLite 3 open and can be written; our files open in SQLite. Content outside the supported subset (see below as it grows: triggers, `WITHOUT ROWID`, virtual tables, expression and partial indexes, UTF-16, auto-vacuum, reserved bytes) opens read-only. Not yet implemented (M3) | CON-08, ADR-0007 |
| Same file used by SQLite and sqlite-mt | Many SQLite processes share a file | One engine at a time: while sqlite-mt has it open, SQLite gets `SQLITE_BUSY`; shared access decided in M8 | ADR-0007 |
| Multi-process write access | Supported | Second process rejected until M8 | Spec §5.5 |

Behaviour kept deliberately the same as SQLite: an open cursor keeps reading its snapshot after `commit()` (ADR-0001).

## Python DB-API

| Feature | Status | Milestone |
|---|---|---|
| `apilevel = "2.0"`, `threadsafety = 1`, `paramstyle = "qmark"` | ⏳ | M5 |
| `connect`, `Connection`, `Cursor`, `execute`, `executemany`, `fetch*`, `description`, `rowcount`, `lastrowid` | ⏳ | M5 |
| DB-API exception hierarchy, conflict/timeout codes | ⏳ | M5 |
| Context manager, `isolation_level`, `in_transaction` | ⏳ | M5 |
| `autocommit` attribute (Python 3.12 semantics) | ⏳ | M5 |
| `row_factory`, adapters/converters | ⏳ | M6 |

## Django

| Feature | Status | Milestone |
|---|---|---|
| Backend `sqlite_mt_django`, `migrate` from empty database | ⏳ | M6 |
| ORM CRUD, lookups, relations, aggregation | ⏳ | M6 |
| `transaction.atomic()`, savepoints | ⏳ | M6 |
| Multi-threaded single-process deployment | ⏳ | M6 |
| Multi-process deployment (gunicorn/uWSGI workers) | ❌ | M8 |

## Platforms

| Platform | Build | Tests | Wheels |
|---|---|---|---|
| Windows x64, MSVC | ⏳ M1 | ⏳ M1 | ⏳ M5 |
| Linux x64, GCC and Clang | ⏳ M1 | ⏳ M1 | ⏳ M5 |
| macOS ARM64, AppleClang | ⏳ M1 | ⏳ M1 | ⏳ M5 |
| Linux ARM64, Windows ARM64 | ⏳ when CI runners are available | | |
