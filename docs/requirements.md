# Requirements

**Status:** Draft for M0 owner review. Nothing here is approved until [`progress.md`](progress.md) records the approval.
**Source:** [`SQLITE_CPP17_SDLC.md`](SQLITE_CPP17_SDLC.md) (specification v0.1). Section references such as §5.3 point into that document.

Each requirement has an ID. Tests, ADRs and pull requests cite these IDs so every requirement can be traced to code and evidence ([`roadmap.md`](roadmap.md) keeps the trace table).

## 1. Product goal

An embedded relational database engine, written in strict C++17, loaded into the host process like SQLite, with SQLite-like SQL and a `sqlite3`-like Python interface. Its defining property: **several write transactions execute concurrently on the same database, and even the same table**, while committed transactions stay serializable and durable. Parallel execution of a single query comes later. A Django backend is a planned deliverable.

What does not count as meeting the goal (§1, §5.1): wrapping stock SQLite, pooling SQLite connections, an async façade, or a queue that runs whole write transactions one at a time. A short serialized section at commit (validation, ordering, WAL append) is allowed; serializing transaction *execution* is not.

## 2. Hard constraints

These come straight from the specification. Changing any of them needs an ADR and explicit owner approval (§13).

| ID | Constraint | Source |
|---|---|---|
| CON-01 | ISO C++17 at most for all first-party native code, bindings and tests. No C++20/23 library or language features (`std::span`, `std::jthread`, semaphores, barriers, coroutines, concepts). | §2, §3 |
| CON-02 | CMake + CTest build. `CMAKE_CXX_STANDARD 17`, `CMAKE_CXX_STANDARD_REQUIRED ON`, `CMAKE_CXX_EXTENSIONS OFF`, `cxx_std_17` on targets. | §3 |
| CON-03 | Embedded library in the host process. No server, no required daemon. | §1, §5.5 |
| CON-04 | Runtime independent of Python and Django. | §2 |
| CON-05 | Must not use stock SQLite as the runtime storage or transaction engine. SQLite may be linked into separate test and import tools as a reference. | §1, §7 |
| CON-06 | Default mode is serializable for committed transactions, not just snapshot isolation. | §5.3 |
| CON-07 | Default released mode is durable. Relaxed durability only as an explicit, separately labelled mode. | §6.2 |
| CON-08 | The database file is SQLite format 3 and the journal is SQLite's WAL format ([ADR-0007](adr/0007-sqlite-format-3-compatibility.md), owner decision 2026-12-19, replacing "own format"). A file using anything outside the supported subset is opened read-only, never written. | §1.1, §6.1 |
| CON-09 | No C++ exceptions or STL types cross the C ABI. | §8.1 |
| CON-10 | Never claim production readiness, full SQL compatibility, thread safety or a speedup before the matching gate passes with evidence. | §2, §11 |
| CON-11 | Work in milestones; do not start the next one until the previous gate passes or the owner records a waiver. | §12 |
| CON-12 | The Python package does not replace or monkey-patch the standard `sqlite3` module. | §1.1 |

## 3. Functional requirements

### Transactions and concurrency (§5)

| ID | Requirement | Milestone |
|---|---|---|
| FR-TX-01 | Independent connections in one process can run transactions at the same time; each connection has at most one active transaction. | M2 |
| FR-TX-02 | Two or more transactions that insert or update different rows of the same table execute concurrently and both commit. Proven by instrumented execution intervals, not API entry times. | M2 |
| FR-TX-03 | Readers see a consistent snapshot while writers run and commit. No dirty reads, no partial visibility of a commit. | M2 |
| FR-TX-04 | Committed histories are serializable: no lost updates, write skew, phantoms or uniqueness races. | M2 |
| FR-TX-05 | Conflicts are reported explicitly with a distinct code; the losing transaction is rolled back and may be retried by the caller. | M2 |
| FR-TX-06 | Conflict, timeout, cancellation, I/O failure and *ambiguous commit outcome* are distinct results. | M2–M3 |
| FR-TX-07 | Read-your-own-writes inside a transaction. | M2 |
| FR-TX-08 | Old versions are reclaimed only when no active snapshot can see them; long-running readers are bounded by documented limits (`SNAPSHOT_TOO_OLD`, ADR-0001). | M2 |
| FR-TX-09 | Schema changes follow a defined schema-version and concurrency policy (proposed: transactional DDL validated like data, ADR-0001). | M4 |
| FR-TX-10 | Savepoints (nested transactions). | M6 |

### Durability and storage (§6)

| ID | Requirement | Milestone |
|---|---|---|
| FR-DUR-01 | A commit is acknowledged only after its WAL records are durable. Group commit is allowed. | M3 |
| FR-DUR-02 | Recovery replays exactly the complete committed transactions; acknowledged commits are never lost under the documented model. | M3 |
| FR-DUR-03 | Torn pages are recovered, not just detected. | M3 |
| FR-DUR-04 | Checkpoint makes pages durable before WAL content is recycled, and keeps versions active readers need. | M3 |
| FR-DUR-05 | Every byte read from DB/WAL files is bounds-checked; corrupt or incompatible files fail safely without destructive conversion. | M1 (codec), M3 |
| FR-DUR-06 | Only one process can open a database for writing; a second process is rejected. Stale ownership is recovered after a crash. `fork()` invalidates inherited handles. | M3 |
| FR-DUR-07 | The same closed, checkpointed file is readable on all supported OS/CPU combinations. | M3, M9 |
| FR-DUR-08 | Shared multi-process access to one database. | M8 |

### File format compatibility with SQLite 3 ([ADR-0007](adr/0007-sqlite-format-3-compatibility.md))

| ID | Requirement | Milestone |
|---|---|---|
| FR-FMT-01 | Databases created by SQLite 3 open in sqlite-mt and read back identically. | M3 (storage), M4 (tables via schema) |
| FR-FMT-02 | Files written by sqlite-mt are valid SQLite 3 databases: they pass SQLite's `PRAGMA integrity_check` and read back identically in SQLite. | M3, M4 |
| FR-FMT-03 | The WAL is in SQLite's format, so after a crash SQLite and sqlite-mt recover the same committed state; a hot rollback journal left by SQLite is rolled back on open. | M3 |
| FR-FMT-04 | While sqlite-mt has a file open it holds SQLite's file locks, so a SQLite process gets `SQLITE_BUSY` instead of opening it. Simultaneous access with SQLite processes: M8. | M3 |
| FR-FMT-05 | A file with content outside the supported subset (listed in the compatibility matrix) opens read-only; writes fail with `UNSUPPORTED`. | M3, M4 |
| FR-FMT-06 | Bytes on disk follow SQLite exactly: record serial types, number encoding, collation order of index keys (BINARY, NOCASE, RTRIM). | M3, M4 |

### SQL (§7)

| ID | Requirement | Milestone |
|---|---|---|
| FR-SQL-01 | SQL MVP: CREATE/DROP TABLE, INSERT, SELECT, UPDATE, DELETE, WHERE, expressions, parameters, ORDER BY, LIMIT, INTEGER/REAL/TEXT/BLOB/NULL, PRIMARY KEY, BEGIN/COMMIT/ROLLBACK. | M4 |
| FR-SQL-02 | Prepared statements with real value binding (qmark first, named later). | M4 |
| FR-SQL-03 | ORM baseline: joins, aggregates, GROUP BY/HAVING, DISTINCT, OFFSET, secondary indexes, UNIQUE/NOT NULL/CHECK, foreign keys, introspection. | M6 |
| FR-SQL-04 | Unsupported syntax fails with a clear error; nothing is silently approximated. | M4 onward |
| FR-SQL-05 | Compatibility is tracked in [`compatibility/matrix.md`](compatibility/matrix.md) and checked by differential tests against a pinned SQLite. | M4 onward |

### APIs (§8, §9)

| ID | Requirement | Milestone |
|---|---|---|
| FR-API-01 | Stable C ABI with opaque handles: open/close (open flags, `:memory:`, URI filenames, close deferred while statements live), prepare (with the tail), bind, step, column access, transactions (`BEGIN IMMEDIATE`/`EXCLUSIVE` as exclusive transactions, autocommit and transaction state), changes and last insert rowid, read-only queries (`db_readonly`, `stmt_readonly`), busy timeout, limits, errors (with the matching SQLite result codes), interrupt, version. Equivalents of the SQLite C API families, as listed in ADR-0008. | M4 |
| FR-API-02 | C++ RAII façade over the engine. | M4 |
| FR-PY-01 | PEP 249 driver, `import sqlite_mt as sqlite3`, `threadsafety = 1`, qmark params, DB-API exceptions. | M5 |
| FR-PY-02 | Native work runs with the GIL released; objects stay alive while native work is in flight. | M5 |
| FR-PY-03 | Platform wheels; no manual compilation for supported targets. | M5 |
| FR-DJ-01 | Separate backend `sqlite_mt_django`; `migrate`, ORM CRUD, `atomic()`, savepoints, constraints pass for the pinned Django version. | M6 |
| FR-DJ-02 | Until M8, a second worker process is rejected rather than corrupting data. | M3, M6 |

## 4. Non-functional requirements

| ID | Requirement |
|---|---|
| NFR-PORT-01 | Windows, Linux and macOS; x86-64 and ARM64 where CI is available. GCC, Clang and MSVC. |
| NFR-SEC-01 | SQL text and file bytes are untrusted; parsers and decoders are fuzzed. No extension loading or native code execution. |
| NFR-SEC-02 | Explicit limits: SQL size, bind count, blob/page size, memory, snapshots, workers, result buffering. |
| NFR-SEC-03 | Logs contain no secrets or unbounded SQL by default. |
| NFR-REL-01 | RAII, explicit error handling, documented lock order; ASan/UBSan and TSan builds in CI where supported. |
| NFR-OBS-01 | Counters for transactions, conflicts, locks, WAL, cache and queries. |
| NFR-PERF-01 | Benchmarks follow §11: fair SQLite WAL baseline, equal durability, committed throughput and latency percentiles. No promised speedup. |
| NFR-DEP-01 | Minimal pinned dependencies with documented licenses. |

## 5. Ambiguities and conflicts found during M0

Each item has a proposed resolution; the owner confirms or changes it in the M0 review ([`m0-review.md`](m0-review.md)).

1. **SQLite typing vs "explicit subset".** §7 says to implement a tested subset, but differential tests and Django both depend on SQLite's dynamic typing, type affinity and comparison rules. *Proposal:* adopt SQLite's storage classes and affinity rules for every supported type from M4; the subset limits features, not typing semantics.
2. **Commit-time conflicts in autocommit mode.** SQLite applications never see a commit fail because another writer touched a related row; they see `SQLITE_BUSY` or "database is locked". With optimistic concurrency, a single autocommit `UPDATE` can lose validation. §5.4 forbids replaying user transactions with external side effects, but a single autocommit statement runs entirely inside the engine. *Proposal:* the engine retries an autocommit statement internally with bounded backoff, but only if no result rows (for example from `RETURNING`) reached the caller and no user-defined function ran; otherwise, and always for explicit transactions, it returns a conflict error. Python maps conflicts to `OperationalError` with a machine-readable code. A lost uniqueness race on a key the transaction itself inserted is reported as a constraint error (`IntegrityError`), because Django's `get_or_create` depends on that.
3. **Rowid allocation.** SQLite assigns `max(rowid)+1`. Under concurrent inserts this makes every two inserters conflict. *Proposal:* allocate rowids from a per-table atomic counter outside transaction validation; explicit rowids advance it, and it is persisted from M3. Rolled-back inserts leave gaps and rowids are never reused, like a PostgreSQL sequence. This differs from SQLite in both modes: by default SQLite may reuse the largest rowid after a delete, and with `AUTOINCREMENT` it never reuses rowids, and gaps appear only in some failure cases. Record as a documented difference in the compatibility matrix.
4. **Serializable vs throughput.** Conservative phantom detection (spec §5.3 suggests table/range generation counters) would make concurrent inserts into a table conflict whenever either transaction also scanned it, while success criterion §1.2 needs disjoint writes to commit. *Proposal:* track point reads by key and scans by covered range with the exact `(key, CTS)` pairs visited; blind inserts and point updates by primary key then do not conflict with each other, and coarser schemes such as generation counters are allowed later only as optimisations at least as strict. See [ADR-0001](adr/0001-concurrency-control.md).
5. **Platform order.** §14 suggests Linux first; the only local toolchain is MSVC on Windows, and ThreadSanitizer is not available with MSVC. *Proposal:* develop locally on Windows/MSVC, and make Linux (GCC + Clang, ASan/UBSan, TSan) and macOS required CI jobs from M1 (task M1-2). TSan results come only from CI unless a WSL environment is added. See [ADR-0005](adr/0005-toolchain-and-dependencies.md).
6. **Python version.** Django 5.2 LTS supports Python 3.10–3.14 (3.14 since 5.2.8). Python 3.10 reached end of life in October 2026, and the only local interpreter is 3.10. `sqlite3.Connection.autocommit` exists only from Python 3.12. *Proposal:* pin Django 5.2 LTS and Python 3.11–3.14; install Python 3.11+ locally before M5; implement legacy `isolation_level` behaviour first and the 3.12 `autocommit` attribute as an addition.
7. **"Equivalent durability" baseline.** SQLite's default is `synchronous=FULL`, but WAL deployments and published benchmarks often use `NORMAL`, which can lose the most recent commits on power loss. *Proposal:* benchmarks compare our durable mode with SQLite `journal_mode=WAL, synchronous=FULL`, and our relaxed mode only with `synchronous=NORMAL`, labelled separately. The sync primitive is named per platform and must match on both sides: `FlushFileBuffers` on Windows, `fdatasync`/`fsync` on Linux, `fcntl(F_FULLFSYNC)` on macOS (SQLite `PRAGMA fullfsync=ON`, which is off by default). The file format spec (M3) fixes the same rules for the engine.
8. **Repository location.** The specification proposes a `sqlite-mt/` root; this repository *is* that root. The template's tooling (agent hook, its Python tests) stays alongside the engine.

## 6. Out of scope until a later gate

Full SQLite C ABI, the SQLite 2 file format, simultaneous access with SQLite processes to one file before M8, writing files that use features outside the supported subset, complete SQLite grammar, distributed or networked storage, lock-free requirements, GPU acceleration, FTS5/R*Tree, multi-process write access before M8, intra-query parallelism before M7.
