# Roadmap and backlog

**Status:** Draft for M0 owner review. Milestones and gates come from spec §12; a milestone starts only after the previous gate passes or a waiver is recorded in [`progress.md`](progress.md) (CON-11).

Each task is one reviewable pull request (a vertical slice where possible). "Accept" lists the evidence that closes it. M1 and M2 are detailed; later milestones are refined at the end of the milestone before them.

## M0 — Discovery

| ID | Task | Deliverable | Accept |
|---|---|---|---|
| M0-1 | Requirements with IDs, ambiguities, proposed resolutions | [`requirements.md`](requirements.md) | Owner review |
| M0-2 | Architecture, lifecycle, invariants, interfaces | [`architecture.md`](architecture.md) | Owner review |
| M0-3 | ADRs 0001–0005 | [`adr/`](adr/) | Owner accepts or changes each |
| M0-4 | Testing strategy, compatibility baseline, threat model | [`testing/strategy.md`](testing/strategy.md), [`compatibility/matrix.md`](compatibility/matrix.md), [`threat-model.md`](threat-model.md) | Owner review |
| M0-5 | SDLC adapted to C++ (agent rules, reviewer checklist, ADR and PR templates) | `AGENT_GUIDE.md`, `.claude/`, `.agents/`, `.github/` | Owner review |
| M0-6 | Owner decisions | [`m0-review.md`](m0-review.md) answered | **Gate M0:** decisions recorded in `progress.md` |

## M1 — Core

Goal: a strict C++17 build on all CI platforms with the foundations M2 needs. No transactions, no files.

| ID | Task | Depends on | Accept | Requirements |
|---|---|---|---|---|
| M1-1 | CMake skeleton: root `CMakeLists.txt`, presets (MSVC, GCC, Clang, ASan, TSan), `cxx_std_17`, warnings as errors, GoogleTest pinned via FetchContent, one smoke test, `docs/dependencies.md` | M0 | `ctest` passes locally with MSVC; a deliberate C++20 construct fails the build (checked once, recorded in the PR) | CON-01, CON-02, NFR-DEP-01 |
| M1-2 | CI matrix: Windows/MSVC, Linux GCC + Clang, macOS, Linux ASan+UBSan, Linux TSan, one job on the minimum CMake 3.20, Linux Clang `fuzz` preset build plus a short run of each fuzz target; hook tests keep running | M1-1 | All jobs green on the PR | NFR-PORT-01, NFR-REL-01 |
| M1-3 | `core`: `Status`, `Result<T>`, error codes, limits struct | M1-1 | Unit tests for every code path, including moved-from and error propagation | FR-TX-06, NFR-SEC-02 |
| M1-4 | `core`: bounded `ByteReader`/`ByteWriter`, little-endian fixed ints, varint, CRC32C | M1-3 | Unit tests at every boundary (empty, exact fit, one short, overflowing varint); known CRC32C vectors; libFuzzer target builds in Linux Clang job | FR-DUR-05, INV-10, NFR-SEC-01 |
| M1-5 | `storage`: in-memory ordered table behind a project-owned writer-preferring latch, get/put/erase/batched range scan | M1-3 | Unit tests; concurrent readers + one writer test passes in the CI TSan job; writer is not starved by a stream of readers | FR-TX-01 (base), INV-06 |
| M1-6 | Reference model + property test harness (seeded, replayable) | M1-5 | 10 000 random operations per seed match the model for the fixed CI seed set | testing strategy |
| M1-7 | `vfs` skeleton: interface for positional read/write, sync, lock; in-memory implementation with fault-injection hooks | M1-3 | Unit tests; no real file I/O yet | FR-DUR-06 (base) |

**Gate M1:** strict C++17 build on the full CI matrix; deterministic unit and property tests pass; ASan/UBSan and TSan clean.

## M2 — Concurrent transactions (in memory)

Goal: prove the central requirement before persistence: disjoint writers execute concurrently and commit; every anomaly is caught.

| ID | Task | Depends on | Accept | Requirements |
|---|---|---|---|---|
| M2-1 | Deterministic interleaving harness | M1 | Harness self-test: a scripted two-thread schedule runs in the stated order every time | NFR-REL-01 |
| M2-1b | Asynchronous steps for the harness: `step_async` starts a body on its actor's thread and lets the script continue; a later step awaits it (with the step timeout) and can assert it is still pending | M2-1 | Self-tests: a step blocked on a latch stays pending until another actor releases it, then completes; an await that exceeds the timeout fails with the step's label | NFR-REL-01 |
| M2-2 | Version chains per key, snapshot reads, install at CTS; snapshot registry (atomic take-and-register); test-only sync points in the engine (a named point where a schedule can park a thread and release it later) | M1-5, M2-1b | Unit tests: visibility by snapshot, tombstones, own-writes | FR-TX-03, FR-TX-07, INV-01 |
| M2-3 | `TransactionManager`: begin/commit/rollback, read set, write set, commit critical section, point-read validation, acknowledge only when visible | M2-2 | Interleaving tests: lost update and point-read write skew abort the second committer; disjoint updates both commit; a committed transaction's next transaction sees its writes | FR-TX-01, FR-TX-04, FR-TX-05, INV-02, INV-03 |
| M2-4 | Scan sets with visited `(key, CTS)` pairs and range re-validation excluding own writes; scans overlay the transaction's own staged writes (FR-TX-07 for scans); covered ranges need an inclusive end (or the successor key) | M2-3 | Interleaving tests: phantom insert, phantom delete, delete plus insert, and scan-based write skew with value-only updates ("doctors on call") are caught; inserts outside a scanned range do not conflict; single-threaded write-then-scan, delete-then-scan and `LIMIT` scan then write commit | FR-TX-04, FR-TX-07 |
| M2-5 | Inserts and uniqueness: absent-key reads, per-table rowid counter advanced by explicit ids, `CONSTRAINT` vs `CONFLICT` reporting | M2-3 | Concurrent inserts of the same key: exactly one commits, the other gets `CONSTRAINT`; insert, then a concurrent insert and delete of the same key: `CONFLICT`; insert of an already committed key fails at the statement; of different keys: both commit; an explicit id ahead of the counter does not make later implicit inserts fail; the counter saturates instead of overflowing | FR-TX-02, FR-TX-04 |
| M2-6 | Concurrency proof: in-engine execution intervals, N threads × disjoint rows | M2-3 | Test asserts overlapping intervals and all commits for N = 2, 4, 8 | FR-TX-02 |
| M2-7 | History recorder and serializability checker | M2-4, M2-5 | 1 000 random concurrent histories per CI run replay correctly in CTS order | FR-TX-04, INV-04 |
| M2-8 | Garbage collection with horizon `min(active ∪ {visible_ts})` in bounded batches; per-registration snapshot handles so that expiry can remove registrations which their owners release later; `SNAPSHOT_TOO_OLD` limits on snapshot lag (in commits) and on memory held by old versions; a deterministic test (with a test sync point) that a snapshot being taken during a GC pass keeps its versions | M2-3 | Old reader keeps seeing its snapshot while writers churn; a snapshot registered during a GC pass keeps its versions; exceeding a limit gives `SNAPSHOT_TOO_OLD` on read and on the commit of a read-write transaction, never wrong rows, and an expired registration no longer pins memory; GC runs in bounded batches; memory returns after readers end; ASan clean | FR-TX-08, INV-05 |
| M2-8b | Cursor snapshot registrations: a statement keeps its own registration after its transaction commits; at commit its remaining range joins the scan set and a frozen copy of the transaction's writes in that range is kept | M2-8 | A cursor read after commit returns the state at the transaction's commit point, including its own writes; an open cursor whose unread range changed concurrently makes the commit conflict; a leaked cursor no longer pins memory once expired | FR-TX-08 |
| M2-9 | Connection object, one transaction per connection, misuse detection, interrupt flag, autocommit retry rules (a conflict must report the CTS it conflicted with, so a retry can wait for it to become visible) | M2-3 | Concurrent use of one connection returns `MISUSE`; interrupt aborts a long scan; an autocommit statement is retried after a conflict only if nothing reached the caller; the wait before a retry ends on timeout | FR-TX-01, FR-TX-06 |
| M2-10 | Scheduler skeleton: bounded pool with help-while-waiting | M1-3 | Nested task test on a pool of size 1 completes | spec §5.2 |
| M2-11 | Metrics counters | M2-3 | Counters change as expected in tests | NFR-OBS-01 |

**Gate M2:** concurrent disjoint writes proven (M2-6); conflict, phantom and write-skew tests and the history checker pass; TSan clean.

## M3 — Durable storage in SQLite format 3

Goal: committed transactions survive crashes, on files that SQLite 3 can open and that SQLite 3 created ([ADR-0007](adr/0007-sqlite-format-3-compatibility.md)). Refined from the M3 row below on 2026-12-19, approved by the owner.

| ID | Task | Depends on | Accept | Requirements |
|---|---|---|---|---|
| M3-1 | Stable table ids instead of addresses in the commit lock order and validation (candidate: the SQLite root page number) | M2 | Commit order of tables no longer depends on addresses; existing concurrency and history tests pass | FR-TX-02, INV-02 |
| M3-2 | `docs/file_format/spec.md`: the supported subset of SQLite format 3 and SQLite's WAL format, with references to the sqlite.org documents; **owner approval before any persistence code** | ADR-0007 | Owner approves the spec; unsupported content and the read-only rule are listed | CON-08, FR-FMT-01…06 |
| M3-3 | Test oracle: a pinned SQLite 3 amalgamation (public domain), test-only, fetched with a verified hash; helpers that create and inspect databases in tests | M3-2 | A test creates a database with SQLite and reads its header back; `dependencies.md` lists it as tests only | FR-FMT-01, FR-FMT-02, NFR-DEP-01 |
| M3-4 | SQLite codecs: big-endian integers, SQLite varints, record format and serial types; fuzz targets | M3-2, M3-3 | Byte-for-byte agreement with records SQLite writes; every boundary case; fuzzing in CI | FR-FMT-06, FR-DUR-05 |
| M3-5 | Real VFS for Windows and POSIX: positional I/O, sync, SQLite's locking protocol, file identity, non-inheritable handles, `fork` detection | M1-7 | A SQLite process gets `SQLITE_BUSY` on a file we hold; a second sqlite-mt process is rejected; fault injection still available | FR-FMT-04, FR-DUR-06 |
| M3-6 | Pager: header validation, page size, bounded page cache, freelist; detection of unsupported content (encoding, auto-vacuum, reserved bytes, ...) that makes a file read-only | M3-4, M3-5 | Files from SQLite open; corrupt headers fail with `CORRUPT`; unsupported content opens read-only | FR-FMT-05, FR-DUR-05 |
| M3-7 | Reading table and index B-trees, including overflow pages | M3-6 | Content of databases created by SQLite (several page sizes, overflow records, indexes) reads back identically | FR-FMT-01 |
| M3-8 | Writing table b-trees: insert, update and delete by rowid, page splits (the root keeps its page number), removal of emptied pages, overflow chains, page allocation from the freelist, header upkeep; writes go straight to the database file until the WAL (M3-9); writing a table that has indexes is `UNSUPPORTED` until M3-8b | M3-7 | Files written by sqlite-mt pass SQLite's `PRAGMA integrity_check` and read back identically in SQLite; property tests against the reference model | FR-FMT-02, FR-FMT-06 |
| M3-8b | Writing index b-trees: SQLite's key comparison (type order, BINARY/NOCASE/RTRIM collations, DESC, the rowid last), insert and delete in index b-trees, and keeping every index of a table in step with its rows | M3-8 | Tables with indexes written by sqlite-mt pass `PRAGMA integrity_check`; index order matches SQLite for every collation; property tests | FR-FMT-02, FR-FMT-06 |
| M3-8c | Format hardening found by comparing with SQLite 3.55.0: cells shorter than 4 bytes padded to 4, as SQLite does; a record header larger than 98307 bytes is `CORRUPT`; serial types 10 and 11 read as NULL, as SQLite reads them; writes capped at SQLite's 1,000,000,000-byte value limit; page checks when reading (cell pointers up to usable size − 4, the freeblock chain, cells that overlap) | M3-8b | SQLite's `integrity_check` accepts files with the smallest cells; fuzz and corrupt-file tests for the new checks | FR-FMT-02, FR-FMT-06, FR-DUR-05 |
| M3-9 | WAL in SQLite's format: frames, salts, checksums, commit frames, group commit inside the commit critical section; acknowledge a commit only after sync | M3-8 | WAL files are accepted by SQLite; a commit is acknowledged only after its frames are durable | FR-DUR-01, FR-FMT-03 |
| M3-10 | Recovery: WAL replay on open, SQLite hot-journal rollback, crash and fault-injection tests | M3-9 | After a crash at any injected point, sqlite-mt and SQLite recover the same committed state; no partial or lost acknowledged commits | FR-DUR-02, FR-DUR-03, FR-FMT-03 |
| M3-11 | Checkpoint and WAL restart, keeping what open snapshots need; a manual checkpoint with SQLite's modes and frame counts, and an autocheckpoint threshold (ADR-0008) | M3-10 | Checkpoint under concurrent readers and writers; WAL restarts with new salts; the file reads correctly in SQLite after a checkpoint | FR-DUR-04 |
| M3-12 | Integration: tables backed by B-trees (latest version on disk, older versions in memory), commits through the WAL, rowid counters from `max(rowid)` and `sqlite_sequence`, restart tests | M3-1, M3-11 | M2 concurrency and history tests pass on durable tables; data survives restart; the autocommit wait for visibility is tested through `Connection`; table ids stay unique within a transaction although SQLite reuses freed pages at once (`DROP` then `CREATE` in one transaction must not give the new table the old id: a fresh id or no reuse of a root page freed in the same transaction) | FR-TX-02, FR-DUR-01…04, FR-FMT-01…03 |

**Gate M3:** crash and fault injection pass with no partial or lost acknowledged commits; a second process and SQLite processes are rejected while the file is open; files round-trip with SQLite (`PRAGMA integrity_check`), and SQLite recovers our WAL after a crash.

## M3–M9 (refined later)

| Milestone | First tasks | Gate (spec §12) |
|---|---|---|
| M3 Durable storage | Stable table ids (transactions order tables by address today; WAL records and the ADR-0001 lock order need a stable order); spec of the supported SQLite format 3 subset and WAL format + owner approval (ADR-0007); real VFS (Windows, POSIX) with SQLite's locking protocol; page and record codec (SQLite format 3); table and index B-trees; WAL in SQLite's format with group commit; recovery, including SQLite hot-journal rollback; checkpoint; pinned SQLite as a test oracle | Crash/fault injection passes; no partial commits or lost acknowledged commits; second process and SQLite processes rejected; files round-trip with SQLite (`PRAGMA integrity_check`), and SQLite recovers our WAL after a crash |
| M4 SQL MVP | Catalog read from `sqlite_schema` (schema of existing SQLite files); lexer/parser/AST; binder with affinity; planner; iterator executor; differential test tool; C ABI per FR-API-01 with the SQLite API equivalents and error codes of ADR-0008; exclusive transactions (`BEGIN IMMEDIATE`/`EXCLUSIVE`, ADR-0008) | Differential tests for the supported subset; transactional SQL concurrency tests |
| M5 Python driver | Limited-API module; DB-API layer; GIL tests; wheels in CI (scikit-build-core and cibuildwheel, published to GitHub Releases, ADR-0006); CLI; `sqlite_errorcode`/`sqlite_errorname` on exceptions, `setlimit`/`getlimit`, named parameters, `complete_statement` (ADR-0008) | Python concurrency and lifetime tests; clean installs |
| M6 Django | SQL expansion; indexes, constraints, savepoints, ALTER strategy; backend; migrate and ORM suites; user functions, aggregates and window functions (deterministic ones keep autocommit retry), progress handler and trace, `decltype`, named shared in-memory databases if Django needs them, the PRAGMAs Django needs (ADR-0008) | Django suite passes for 5.2 LTS, single process |
| M7 Scaling | Benchmarks vs SQLite WAL; latch sharding; group-commit tuning; parallel operators | Fair benchmarks published; no correctness regression |
| M8 Multi-process | Shared-memory or file-based coordination design (ADR), cross-process WAL and visibility | Multi-process histories, crash/restart, multi-worker Django |
| M9 Release candidate | Backup, integrity check, hardening, release artifacts (no import/export tool: SQLite files are used directly, ADR-0007); snapshot backup, serialize/deserialize, blob I/O, snapshot API, split hooks (ADR-0008) | Published support matrix, reproducible builds, owner approval |

## Main risks

| Risk | Impact | Mitigation |
|---|---|---|
| Serializability bugs that only appear under rare interleavings | Silent data corruption | Deterministic interleavings, history checker, TSan, small validation logic reviewed against ADR-0001 |
| Range re-validation cost grows with scan sizes | Slow commits, long critical section | Measure in M2; switch to generation counters or precision locks per ADR-0001 "revisit when" |
| High abort rates on hot rows | Poor throughput vs SQLite for some workloads | Report abort rate honestly; consider SSI or locking for hot keys after M7 |
| Durability protocol mistakes | Lost acknowledged commits | File format spec before coding; crash injection at every boundary; no power-loss claims beyond tests |
| Django needs far more SQL than the MVP | M6 grows large | Drive SQL expansion by queries Django actually emits; keep the matrix honest |
| No local TSan or GCC/Clang | Slower feedback on races | CI required from M1; optional WSL |
| Scale of the project | Milestones take much longer than one session each | One PR per task; progress report after each; no claims beyond evidence |

## Traceability

Every requirement maps to tasks above; [`progress.md`](progress.md) adds the test names and CI evidence as tasks close.

| Requirement | Tasks |
|---|---|
| CON-01, CON-02 | M1-1, M1-2 |
| CON-03, CON-04, CON-05, CON-09, CON-12 | Architecture rules; checked in every review (reviewer checklist); M4 (C ABI), M5 (Python package) |
| CON-06 | ADR-0001; M2-3, M2-4, M2-7 |
| CON-07, CON-08 | M3 (file format spec, WAL) |
| CON-10 | Every PR (progress and matrix updates); M7 benchmarks |
| CON-11 | `progress.md` gate records |
| FR-TX-01 | M1-5, M2-3, M2-9 |
| FR-TX-02 | M2-5, M2-6 |
| FR-TX-03, FR-TX-07 | M2-2 (point reads), M2-4 (scans) |
| FR-TX-04 | M2-3, M2-4, M2-5, M2-7 |
| FR-TX-05, FR-TX-06 | M1-3, M2-3, M2-9; M3 (ambiguous commit outcome) |
| FR-TX-08 | M2-8, M2-8b |
| FR-TX-09 | ADR-0001 (versioned catalog); M4 |
| FR-TX-10 | M6 |
| FR-DUR-05 | M1-4, M3 |
| FR-DUR-06 | M1-7, M3 |
| FR-DUR-01…04, 07 | M3 |
| FR-DUR-08 | M8 |
| FR-FMT-01…06 | M3 (storage, WAL, locks, recovery), M4 (tables through the schema); ADR-0007 |
| FR-SQL-*, FR-API-* | M4 (FR-SQL-03: M6) |
| FR-PY-* | M5 |
| FR-DJ-01 | M6 |
| FR-DJ-02 | M3, M6 |
| NFR-PORT-01, NFR-REL-01 | M1-1, M1-2 |
| NFR-SEC-01 | M1-4 (codec fuzzing), M3, M4; [`threat-model.md`](threat-model.md) |
| NFR-SEC-02 | M1-3 (limits), M2-8, M4 |
| NFR-SEC-03 | M1-3 (`Status` messages carry no user data) |
| NFR-OBS-01 | M2-11 |
| NFR-PERF-01 | M7 |
| NFR-DEP-01 | M1-1 (`docs/dependencies.md`) |
