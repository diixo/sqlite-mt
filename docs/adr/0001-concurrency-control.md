# ADR-0001: Concurrency control — MVCC with optimistic validation at a serialized commit point

**Status:** Accepted (2026-12-18, project owner, M0 review). **Requirements:** FR-TX-01…08, CON-06. **Spec:** §5.

## Context

The engine's reason to exist is concurrent execution of write transactions (FR-TX-02) while committed histories stay serializable (CON-06, FR-TX-04). Readers must never see partial commits (FR-TX-03). Durability (M3) will add a WAL and group commit, so the design must leave room for "validated but not yet durable" commits.

## Options considered

### A. Pessimistic locking (strict two-phase locking) over multi-version storage

Transactions take shared/exclusive row locks and next-key or predicate locks for phantoms; readers use MVCC snapshots and take no locks.

- Writers to different rows run in parallel; conflicts wait instead of aborting.
- Serializable needs next-key/range locks on every index used, which is complex to get right with B+Tree splits.
- Needs deadlock detection or timeouts and a lock manager that becomes a shared hot spot.
- Lock waits inside a transaction interact badly with the Python GIL and with applications that hold transactions open.

### B. MVCC with optimistic validation (OCC) at a serialized commit point — **recommended**

Transactions read from a snapshot, record what they read (keys, absent keys, scanned ranges), and stage writes privately. At commit, a short critical section validates that everything read is still current, assigns a commit timestamp, and installs the new versions.

- Execution needs no transaction locks: no deadlocks between transactions, no lock manager.
- Serializability has a simple argument (below); write skew and phantoms are caught by read-set and range validation.
- Read-only transactions never abort because of conflicts and never block. (The one exception is a transaction without writes that attempted an insert which failed on a key committed after its snapshot, whatever else it read: it has seen newer state, so its commit is validated; see "Why this is serializable".) (They can still fail for resource limits such as "snapshot too old", see Garbage collection.)
- Under contention on the same rows, transactions abort and must retry; wasted work grows with contention.
- The commit critical section is serial; it must stay short (validation plus pointer installation, no I/O inside in M2).

### C. MVCC with Serializable Snapshot Isolation (SSI, as in PostgreSQL)

Snapshot isolation plus tracking of read-write antidependencies; abort when a dangerous structure (two consecutive rw-edges) appears.

- Fewer aborts than B for some workloads; readers and writers do not block.
- Considerably more complex: per-read conflict tracking, SIREAD locks kept after commit, false positives on summarised state, and a harder correctness argument.
- Best kept as a later optimisation if measured abort rates of B are too high.

## Decision

Adopt **B** for M2, with the simplest structures that are clearly correct, and refine only after the correctness tests pass (spec §2 SHOULD, §5.3).

### Timestamps

- `commit_counter`: last assigned commit timestamp (CTS). Incremented only inside the commit critical section.
- `visible_ts`: highest CTS whose effects readers may see. In M2 it equals `commit_counter` after installation; from M3 it advances only when all commits up to it are durable, in CTS order.
- A transaction's snapshot `S` is `visible_ts` at begin. Reading `visible_ts` and registering `S` in the active-snapshot registry happen atomically, under the registry mutex, so garbage collection can never miss a snapshot that is being taken.

### Execution

- **Read** of key *k*: first the transaction's own write set (read-your-own-writes, FR-TX-07); otherwise the newest committed version with `CTS ≤ S`. Record `(table, k, observed CTS or ABSENT)` in the read set.
- **Range scan** (predicate on a table or index): record the **covered range** and **every row version the scan visited in it, as `(key, CTS)` pairs**, in the scan set. The covered range runs from the start bound to the last visited key (inclusive, in scan direction), or to the declared end bound if the scan ran out of rows; a scan stopped early by `LIMIT`, `EXISTS` or an unfinished cursor therefore does not claim rows it never looked at. A count or hash of keys is not enough: it misses value-only updates and a delete plus an insert in the same range.
- **Write** (insert/update/delete): stage the new version or tombstone in the private write set. Nothing shared changes until commit.
- **Insert uniqueness at the statement:** an insert first checks the key against the snapshot plus own writes *and* against the newest accepted version; if a live version exists in either, the statement fails with `CONSTRAINT` right away (needed for savepoints, `INSERT OR IGNORE`/`ON CONFLICT` and Django's `get_or_create` inside an outer `atomic()`). The caller has then learned that the key exists, so the live version (key, CTS) it failed on is recorded as a read and validated in step 1; otherwise a transaction could act on an existence that a concurrent commit removed (write skew through a failed insert). A row id the engine skips because it is live is not recorded: the caller never saw it. Otherwise the key is recorded as an absent-key read. A key that was absent at the snapshot stays an insert after the transaction deletes and re-inserts it; re-inserting a committed row the transaction deleted is an update. A race that happens after this check still surfaces at commit (step 4), which inside an outer transaction means at the outer `COMMIT`.

### Commit (serialization point)

Inside the commit critical section, in order:

1. **Validate reads:** for each read-set entry, the newest *accepted* version of *k* must be the one observed (same CTS, or still absent).
2. **Validate scans:** re-run each covered range against the newest accepted state and compare the resulting `(key, CTS)` pairs with the recorded ones. Keys in the transaction's own write set are removed from both sides first (step 3 checks concurrent changes to them). Any added key, missing key or different CTS is a conflict: this catches phantoms and also value-only changes to scanned rows (write skew through a scan).
3. **Validate writes:** for each written key, the newest accepted version must have `CTS ≤ S` (first committer wins); for inserts, the key must still be absent (uniqueness, FR-TX-04). From M6, the same absent-key check applies to every unique secondary-index entry the transaction inserts, and foreign-key parent lookups are recorded as point reads, so constraints are validated at the commit point.
4. All checks are evaluated (no short-circuit). If any fails: release the critical section, discard the write set, and return an error (FR-TX-05): `CONSTRAINT` if every failing entry concerns a key the transaction itself inserted **and** the newest accepted version of each such key is live (not a tombstone); otherwise `CONFLICT`. This holds for blind inserts and for read-then-insert patterns such as `get_or_create` alike. Both errors mean the transaction was rolled back; `CONSTRAINT` additionally tells the caller that the key exists now.
5. Otherwise assign `CTS = ++commit_counter`, install all staged versions (data and, later, secondary indexes) with that CTS, and advance `visible_ts` (M2) or hand over to the WAL (M3).

"Accepted" means validated and installed, even if not yet visible. Later validators therefore see earlier commits of the same group (spec §5.3 step 4).

**Acknowledgement:** `commit()` returns success only when `visible_ts ≥ CTS`, that is, after the commit is durable (M3) and published. The client's next transaction therefore always sees its own commit.

### Why this is serializable

Every committed read-write transaction *T* with commit timestamp *c* behaves as if it ran atomically at *c*:

- its reads equal the accepted state just before *c*: step 1 checked every point read and absent-key read, and step 2 checked every row version each scan visited and that no row entered or left a scanned range (own writes are excluded on both sides because they are the transaction's own effects, checked by step 3), and
- its writes become part of the state at *c* (step 5).

So committed read-write transactions are equivalent to running serially in CTS order. A read-only transaction with snapshot *S* sees exactly the state after commits `1…S`, which is a prefix of that serial order; it can be placed right after commit *S*. A transaction without writes that nevertheless observed newer state (an insert that failed at the statement on a key committed after *S*) cannot be placed at *S*; its commit runs steps 1 and 2 inside the commit critical section without taking a commit timestamp, returns `CONFLICT` if any read is stale, and is otherwise placed right after the newest accepted commit (found by the M2-7 history checker). Hence all committed histories are serializable, including read-only ones (the read-only anomaly of snapshot isolation cannot occur, because read-write transactions are validated against the commit point, not their snapshot). Uncommitted versions are never visible to others, so there are no dirty reads; versions are installed and `visible_ts` advances in one step, so no partial visibility.

### Synchronisation (M2)

- One commit mutex protects steps 1–5. No I/O happens while it is held.
- Each table has a short-lived reader/writer latch around its ordered map: shared for point reads, scans during execution and validation in steps 1–3; exclusive only for installation in step 5 and for garbage collection.
- Latch hold scope is bounded: a scan holds the shared latch for at most one batch of rows (a configurable small number, one leaf page from M3), copies the rows out, releases the latch and re-seeks by the last key for the next batch. Latches are never held across user callbacks, API returns or between statements.
- The latch is writer-preferring (a project-owned latch built from `std::mutex` and `std::condition_variable`), because `std::shared_mutex` fairness is unspecified and reader-preferring implementations could starve installation while the commit mutex is held.
- Lock order: commit mutex → table latches in ascending table id. A table id is unique among the tables of one transaction (M3-1: automatic ids at or above 2^32; durable tables get ids from their SQLite root page in M3-12, kept unique in a transaction); nothing is ordered by address. A thread holding a table latch never requests the commit mutex.

### Garbage collection (FR-TX-08)

Track active snapshots. Let `horizon = min(active snapshots ∪ {visible_ts})`, computed while holding the registry mutex so no snapshot can be registered between reading the registry and reading `visible_ts`; including `visible_ts` protects versions that new snapshots will need while later commits are accepted but not yet visible. A version is reclaimable when a newer version exists with `CTS ≤ horizon`. Reclamation runs under the table's exclusive latch in bounded batches, releasing the latch between batches so installation is never stalled for long; readers copy values out while holding the shared latch, so no reader can hold a pointer to a reclaimed version. In M2 each batch also holds the commit mutex (taken first, per the lock order), so a batch never runs while a commit is between preparing and installing its writes; the mutex is released between batches, so a commit is not held up for a whole pass. In each chain, every version older than the newest one with `CTS ≤ horizon` is reclaimed; a key whose only remaining version is a tombstone with `CTS ≤ horizon` is removed entirely, since every snapshot that can still read sees it as absent and commit validation treats a tombstone and an absent key alike. The newest live version is never reclaimed, so validation (which reads only the newest accepted versions) is unaffected.

**Statements and cursors** keep their own snapshot registration until they are exhausted, reset or closed, even if their transaction commits first (Python's `sqlite3` allows `conn.commit()` before `cur.fetchall()`). At commit, each open statement of the transaction extends its scan-set entry to its *remaining* range, so step 2 also validates the rows it has not read yet, and keeps a frozen copy of the transaction's writes in that range. After commit it continues reading from its snapshot overlaid with that frozen copy, which equals the state at the transaction's CTS: the rest of the result includes the transaction's own writes, as in SQLite, and remains serializable. The cost is that a still-open cursor can make the commit conflict on rows it has not fetched. A statement of a read-only transaction simply keeps its snapshot; one of a read-only transaction that observed newer state (and is therefore validated and serialized at its commit point) is extended like a read-write one. In M2 the extension reads the unread range at the snapshot before the critical section, and step 2 re-scans it under the commit mutex, so an open cursor over a large range makes the commit hold the mutex for time proportional to that range. The frozen copy is not counted by the memory limit; it is freed when the cursor is exhausted, closed, destroyed or found expired. An expired cursor of a transaction without writes is ended at commit instead of failing it. A statement whose transaction rolls back (explicitly, by a failed commit or by being dropped while active) fails with `MISUSE` on its next fetch, like SQLite's `SQLITE_ABORT` for pending reads.

**Long-running readers** are bounded by a configurable limit on snapshot age and on memory held by old versions. In M2 the age is measured in commits (how far a snapshot lags behind `visible_ts`), which keeps tests deterministic; a wall-clock age can be added with the scheduler (M2-10). Memory is the size of every value that is no longer the newest of its key plus a fixed overhead per version, summed over the tables the collector is given. When a limit is exceeded, the oldest snapshot is expired (for the memory limit one at a time, reclaiming after each, until the old versions fit; only snapshots older than `visible_ts` at the start of the GC run are candidates, so a run is bounded and readers that begin during it are not expired by it): every registration with that snapshot, including those held by statements and leaked cursors, is removed from the horizon so its versions can be reclaimed. Its next read fails with `SNAPSHOT_TOO_OLD`, and so does the commit of an expired read-write transaction (step 3 would be unsafe once its versions are gone); the commit checks the flag inside the critical section, where no reclamation can run. An expired read-only transaction still commits: every read it made either succeeded before expiry or failed. The expiry flag is checked *after* taking the shared latch for each batch, so GC cannot reclaim between the check and the read; an expired snapshot never returns wrong data. Defaults are set from M2 measurements. Owner decision D15.

### Conflicts in autocommit statements

The engine retries an autocommit statement internally a bounded number of times with backoff before returning `CONFLICT`, but only if the attempt had no effects outside the engine: no result rows were delivered to the caller (for example from `RETURNING`) and no user-defined function or callback ran, except functions registered as deterministic or innocuous ([ADR-0008](0008-sqlite-api-equivalents-and-exclusive-transactions.md)). Otherwise it returns `CONFLICT` immediately. Before retrying, it waits until `visible_ts` covers the commit it conflicted with, so the retry's new snapshot sees it. The wait holds no mutex or latch, counts against the statement's `timeout` (D23), and ends early with `IO_ERROR` if the database enters the read-only-until-reopen state; it never depends on the waiting thread to trigger a WAL flush. Explicit transactions are never retried by the engine (spec §5.4). See requirements §5 item 2. In M2 (`Connection`, roadmap M2-9) a failed validation reports the newest commit accepted at that moment, which is at or after every commit it conflicted with, and the retry waits for that one; since M2 publishes inside the critical section, it is already visible and the wait returns at once; the wait matters from M3, where visibility follows the WAL. The read-only-until-reopen exit of the wait also comes with M3. A commit that fails with `CONSTRAINT` (lost insert race) or any other error is not retried.

### Row ids

Rowids come from a per-table atomic counter outside validation, so disjoint inserts never conflict on allocation. An insert with an explicit rowid advances the counter to at least that rowid + 1 (atomic max) before its uniqueness check. An implicitly allocated rowid that is found live by the statement-time check is skipped and a new one allocated; a residual race with a concurrent explicit insert of the same rowid is reported as `CONSTRAINT` and documented. The counter saturates at the maximum 64-bit value: it never overflows, and an implicit insert at the limit fails with `LIMIT_EXCEEDED`. From M3 the counter is persisted as a separate, non-versioned sequence record logged in the WAL, **not** in the versioned catalog entries that statements validate, so allocation never causes conflicts and rowids are never reused after a restart. The history checker's reference model treats allocation as non-transactional.

## Consequences

- Disjoint point updates and primary-key inserts commit concurrently: their read sets do not overlap and inserts of different keys do not conflict.
- Transactions that scan a range conflict with concurrent inserts, deletes and updates of rows in that range, which is the correct serializable outcome. A full-table scan (no usable index) therefore conflicts with any concurrent write to the table; indexes reduce false conflicts.
- Schema changes use the same mechanism: catalog entries are versioned like rows, every statement records the catalog entries it used as point reads, and DDL writes them. A transaction that used a table changed by a concurrent DDL commit gets `CONFLICT` (owner decision D22). DDL that derives data from the table (CREATE INDEX, ALTER with defaults or a rebuild) records its build as a full-table scan, so a write committed between its snapshot and its commit makes the DDL conflict instead of producing an index that misses rows. Known limitations, to be addressed before M6 if measurements require: installing a large index happens inside the commit critical section, and under steady write load such DDL may conflict repeatedly (starve). Remedy decided in [ADR-0008](0008-sqlite-api-equivalents-and-exclusive-transactions.md): after its bounded retries, an autocommit DDL statement is retried as an exclusive transaction (the mode `BEGIN IMMEDIATE`/`EXCLUSIVE` also use), which cannot conflict. DDL inside an explicit transaction (Django migrations run in `atomic()`) is not upgraded; it uses `BEGIN IMMEDIATE`.
- Validation cost is proportional to read and scan set size; the scan re-check is the most expensive part and the first candidate for optimisation (generation counters per index range, or precision locks), which must stay at least as strict as `(key, CTS)` comparison.
- The single commit mutex limits commit throughput. It is acceptable for M2; M3 adds group commit and M7 may split validation by table.
- Hot-row workloads abort more than with locking. Benchmarks (M7) must report the abort rate.

## Verification

- Deterministic interleaving tests for each anomaly: lost update, write skew through point reads *and through a scan with value-only updates* ("doctors on call"), phantom insert/delete, delete plus insert in a scanned range, uniqueness race reported as `CONSTRAINT`, read-only snapshot stability, cursor reading after its transaction committed.
- Single-threaded tests: write-then-scan, delete-then-scan and a `LIMIT` scan followed by a write commit without conflict.
- Uniqueness: blind insert losing a race gets `CONSTRAINT`; insert, then a concurrent insert and delete of the same key, gets `CONFLICT`; insert of an already committed key fails at the statement.
- Cursors: a cursor opened after the transaction's own insert and read after commit returns that row; an open cursor whose unread range was changed concurrently makes the commit conflict.
- Long readers: an expired read-write transaction's commit fails with `SNAPSHOT_TOO_OLD`; a leaked cursor does not prevent reclamation once expired.
- Autocommit retry: the wait for `visible_ts` ends on timeout and on the read-only-until-reopen transition.
- GC race test: a snapshot being registered while GC computes the horizon never loses its versions.
- History checker: small random concurrent workloads; committed read-write transactions are replayed in CTS order and read-only ones where the engine serialized them (their snapshot, or their commit point if they observed newer state), against the reference model, comparing every read result and constraint outcome.
- Instrumented execution intervals proving that disjoint writers overlap (FR-TX-02).
- TSan job in CI for every concurrency test.

## Revisit when

- Abort rates in M7 benchmarks are high for realistic workloads (consider precision locks or SSI).
- The commit critical section dominates profiles (consider parallel validation by table or partition).
- Persistence (M3) needs a different installation or visibility protocol.
