# File format: the supported subset of SQLite format 3 and its WAL

**Status:** Approved by the project owner on 2026-12-19 (roadmap M3-2, [ADR-0007](../adr/0007-sqlite-format-3-compatibility.md)). Changes to it need the owner's approval. **Requirements:** CON-08, FR-FMT-01…06, FR-DUR-01…07.

sqlite-mt reads and writes databases in SQLite format 3 and journals in SQLite's WAL format. This document fixes which parts of those formats sqlite-mt implements, what it does with everything else, and the rules it follows when writing. It restates only what an implementer and a reviewer need; the authoritative descriptions are SQLite's public documents, referred to here by title:

- "Database File Format" (sqlite.org/fileformat2.html) — the database file, B-trees, records, freelist, schema table.
- "Write-Ahead Logging" and "WAL-mode File Format" (sqlite.org/wal.html, sqlite.org/walformat.html) — the WAL file and checkpoints.
- "File Locking And Concurrency In SQLite Version 3" (sqlite.org/lockingv3.html) — locks and the rollback journal.

Where this document and SQLite's documents disagree, SQLite's documents win and this document is corrected. Byte offsets below are decimal; all multi-byte integers in the database file and the rollback journal are **big-endian**.

## 1. What a file can be

On open, sqlite-mt classifies the file into one of three outcomes:

| Outcome | When | Result |
|---|---|---|
| **Read-write** | Everything in the file is in the supported subset (sections 2–7). | Normal use. |
| **Read-only** | The file is a valid SQLite 3 database but uses something outside the supported subset (section 8). | Opens; every write fails with `UNSUPPORTED` naming the feature. Nothing is written to the file, its WAL or its journal, except the recovery in section 10 when SQLite itself would do it. |
| **Rejected** | The file is not a valid SQLite 3 database, or is corrupt in a way detected on open (section 9). | Open fails with `INCOMPATIBLE_FORMAT` or `CORRUPT`; the file is not modified. |

A database created by sqlite-mt is always read-write for sqlite-mt and a valid database for SQLite 3.

## 2. Database header (first 100 bytes of page 1)

| Offset | Size | Field | Accepted when reading | Written by sqlite-mt |
|---|---|---|---|---|
| 0 | 16 | Magic `"SQLite format 3\0"` | Must match, else rejected | Same |
| 16 | 2 | Page size (1 means 65536) | Power of two 512…65536, else rejected | 4096 for new files; existing files keep theirs |
| 18 | 1 | File format write version (1 legacy, 2 WAL) | 1 or 2; above 2 → read-only (SQLite's rule) | 2 |
| 19 | 1 | File format read version | 1 or 2; above 2 → rejected (SQLite cannot read it either) | 2 |
| 20 | 1 | Reserved bytes per page | 0; non-zero → read-only | 0 |
| 21–23 | 3 | Payload fractions 64, 32, 32 | Must be exactly these, else rejected | Same |
| 24 | 4 | File change counter | Any | Incremented whenever the file is changed outside WAL mode (section 10) |
| 28 | 4 | Database size in pages | Used only if valid (non-zero and offset 24 = offset 92); otherwise computed from the file size, as SQLite does | Kept valid |
| 32 | 4 | First freelist trunk page | Checked during use | Maintained |
| 36 | 4 | Total freelist pages | Checked during use | Maintained |
| 40 | 4 | Schema cookie | Any | Incremented on every schema change |
| 44 | 4 | Schema format number | 1–4 | 4 for new files; existing files keep theirs (formats 1–3 are a subset of 4 for writing rowid tables and plain indexes; descending indexes need 4) |
| 48 | 4 | Default page cache size | Ignored | Kept |
| 52 | 4 | Largest root page (auto-vacuum) | 0; non-zero → read-only | 0 |
| 56 | 4 | Text encoding (1 UTF-8, 2 UTF-16le, 3 UTF-16be) | 1; 2 or 3 → read-only | 1 |
| 60 | 4 | User version | Any | Kept (written by `PRAGMA user_version`, M4) |
| 64 | 4 | Incremental vacuum mode | 0; non-zero → read-only | 0 |
| 68 | 4 | Application id | Any | Kept |
| 72 | 20 | Reserved, zero | Any | Zero |
| 92 | 4 | Version-valid-for | Any | Set to the change counter |
| 96 | 4 | `SQLITE_VERSION_NUMBER` of the last writer | Any | The version number of the pinned SQLite release that sqlite-mt is tested against (M3-3), so that SQLite tools see a known writer version |

## 3. Pages and B-trees

- Pages are numbered from 1; page 1 starts with the 100-byte header, and its B-tree page header follows at offset 100.
- Usable size per page `U` = page size − reserved bytes (always the page size for writable files).
- **Page types** (first byte of the B-tree page header): 2 interior index, 5 interior table, 10 leaf index, 13 leaf table. Any other value where a B-tree page is expected → `CORRUPT`.
- **B-tree page header:** 8 bytes for leaves, 12 for interior pages: type, first freeblock, number of cells, start of the cell content area (0 means 65536), number of fragmented free bytes, and for interior pages the right-most child pointer.
- **Cell pointer array** follows the header, sorted in key order. The cell content area grows from the end of the page towards it; free space inside the content area is a chain of freeblocks (each at least 4 bytes) plus fragments of 1–3 bytes, at most 60 fragmented bytes per page.
- **Cells:**
  - leaf table: payload size (varint), rowid (varint), payload, overflow page number if it overflows;
  - interior table: left child page (4 bytes), rowid (varint);
  - leaf index: payload size (varint), payload, overflow page number if needed;
  - interior index: left child page (4 bytes), payload size, payload, overflow page number if needed.
- **Overflow:** with `U` the usable size, the largest payload stored on the page is `X = U − 35` for table leaves and `X = ((U − 12) × 64 / 255) − 23` for index pages; the minimum is `M = ((U − 12) × 32 / 255) − 23`. A payload `P > X` keeps `K = M + ((P − M) mod (U − 4))` bytes on the page if `K ≤ X`, else `M`, and the rest goes to a chain of overflow pages (4-byte next pointer, then `U − 4` bytes of payload each). sqlite-mt reproduces these numbers exactly, because SQLite's integrity check verifies them.
- **Balance:** when sqlite-mt splits or merges pages it may choose different split points than SQLite; any layout that satisfies the format and SQLite's integrity check is valid. Every non-root page must hold at least one cell; interior pages keep keys in order with correct child pointers.
- **Root pages** are named in the schema table (section 6). Page 1 is the root of the schema table.

## 4. Records

- A record is a header followed by the column values. The header starts with its own size (varint, including itself), then one serial type (varint) per column.
- **Serial types:** 0 NULL; 1, 2, 3, 4, 5, 6 signed big-endian integers of 1, 2, 3, 4, 6 and 8 bytes; 7 an IEEE 754 double, big-endian; 8 the integer 0 and 9 the integer 1 (schema format 4 only); 10, 11 reserved → `CORRUPT`; N ≥ 12 even a BLOB of (N − 12)/2 bytes; N ≥ 13 odd a text of (N − 13)/2 bytes in the database encoding.
- **Writing:** an integer uses the smallest serial type that holds it (with 8 and 9 for 0 and 1 in format 4 files, as SQLite writes them); a real is stored as type 7, except NaN, which SQLite stores as NULL, and so does sqlite-mt. Reading type 7 with NaN bits gives NULL, as in SQLite.
- **Reading:** SQLite may store a REAL value without a fractional part as an integer when the column has REAL affinity (an optimisation it documents); the value is still a REAL. Converting it back is part of affinity handling in M4; M3 returns the stored serial type.
- A record with fewer values than the table has columns is valid: the missing trailing columns take their default (`ALTER TABLE ADD COLUMN`); M4 handles defaults.
- **Varints** are SQLite's: 1 to 9 bytes, big-endian groups of 7 bits with the high bit as a continuation flag, and the ninth byte contributes all 8 bits. This differs from the LEB128 varints in `core/bytes.h`; M3-4 adds SQLite's as a separate codec.

## 5. Index keys and order

- An index entry is a record of the indexed columns followed by the rowid.
- Order follows SQLite's comparison exactly: NULL < numbers (integers and reals compared by value) < text < BLOB; text by the column's collation; BLOBs with `memcmp` then length; descending columns reversed.
- **Collations supported:** `BINARY` (`memcmp` of UTF-8 bytes), `NOCASE` (ASCII A–Z folded to a–z only, like SQLite), `RTRIM` (trailing spaces ignored). An index with any other collation makes the file read-only.

## 6. Schema table (`sqlite_schema`, root page 1)

- Columns: `type` (`table`, `index`, `view`, `trigger`), `name`, `tbl_name`, `rootpage`, `sql`.
- M3 reads the rows to find root pages and to classify the file (section 8). Parsing the `sql` text to know columns, types and constraints is M4; until then M3 tests use tables through their root pages.
- Internal objects SQLite creates are recognised: `sqlite_autoindex_*` (indexes for `UNIQUE` and `PRIMARY KEY`), `sqlite_sequence` (for `AUTOINCREMENT`), `sqlite_stat1` (statistics, read and kept, not used by M3).

## 7. Freelist

- Trunk pages: next trunk page (4 bytes), number of leaf pointers `L` (4 bytes), then `L` leaf page numbers. Leaf pages hold no data.
- sqlite-mt reuses free pages before growing the file and puts freed pages on the list. It does not shrink the file in M3 (no `VACUUM`).
- A trunk with `L` above `(U / 4) − 2` → `CORRUPT`.

## 8. Outside the supported subset: the file opens read-only

Each item below makes the file read-only (with the feature named in the error). Items move into the supported subset, and into the compatibility matrix, as they are implemented.

- Non-zero reserved bytes per page (encryption or checksum extensions).
- UTF-16 text encoding.
- Auto-vacuum or incremental vacuum (pointer-map pages, header offsets 52 and 64).
- File format write version above 2.
- Schema objects other than ordinary tables with rowids and indexes on plain columns: `WITHOUT ROWID` tables, virtual tables (FTS, R-Tree, ...), triggers, views, generated columns, expression indexes, partial indexes, indexes with collations other than `BINARY`/`NOCASE`/`RTRIM`. Recognising these needs the `sql` text: M3 recognises them by simple, conservative tests on the text (any `CREATE TRIGGER`, `CREATE VIEW`, `CREATE VIRTUAL TABLE`, `WITHOUT ROWID`, `GENERATED`, `AS (`, `WHERE` in `CREATE INDEX`, `COLLATE` with another name, an index column that is not a plain name); M4 replaces them with the real parser. Anything the test cannot classify counts as unsupported.
- A `-wal` file with a valid header (section 10.1) whose format version is not 3007000 — this is rejected rather than read-only, see section 9.

## 9. Rejected files

Open fails, and the file is left untouched, when: the magic is wrong; the page size is invalid; the read version is above 2; the payload fractions differ; the header's page count is valid but larger than the database holds (SQLite's `lockBtree` rule; the size is the file's size in pages, rounded up, with a partial last page read zero-filled, as SQLite's `pagerPagecount` does — or, when the WAL has a valid commit, that commit frame's database size); page 1 is not a table B-tree page; a structure read during open is out of bounds; or the WAL has a valid header (longer than 32 bytes, valid magic and page size, correct header checksum) whose format version is not 3007000 (SQLite returns `SQLITE_CANTOPEN`; with any of those defects the WAL counts as empty instead, section 10.1). These checks apply to page 1 as it is after the WAL is replayed. A WAL or rollback journal that is damaged in any other way is not a reason to reject: SQLite's rules (section 10) say how much of it counts, possibly none. Errors found later, during use, return `CORRUPT` for that operation and do not repair anything (FR-DUR-05).

## 10. Journals and recovery

### 10.1 WAL (sqlite-mt's journal)

- Files sqlite-mt writes are in WAL mode (header offsets 18 and 19 = 2). The WAL is `<database>-wal`.
- **Which files use the WAL:** as in SQLite (`pagerOpenWalIfPresent`, `lockBtree`), a database is read through its WAL whenever a `-wal` file exists, whatever offsets 18 and 19 say, and also when they are 2. If the database file has no pages, a `-wal` file is deleted instead. The rollback-journal check of 10.2 comes first, for every file.
- **WAL header (32 bytes):** magic `0x377f0682` or `0x377f0683` (the low bit selects the byte order of the checksum: 0 little-endian, 1 big-endian; sqlite-mt writes `0x377f0682` on little-endian machines and `0x377f0683` on big-endian ones, as SQLite does), format version 3007000, page size, checkpoint sequence number, salt-1, salt-2, checksum-1, checksum-2 over the first 24 bytes. Header fields are big-endian.
- **Frames:** a 24-byte frame header (page number; database size in pages for a commit frame, 0 otherwise; salt-1; salt-2; checksum-1; checksum-2), then one full page image.
- **Checksum** (SQLite's `walChecksumBytes`): two 32-bit sums `s1`, `s2`, starting from the previous values in the chain (0, 0 for the WAL header). The input is read as 32-bit words in the byte order the magic selects, two at a time: `s1 += w0 + s2; s2 += w1 + s1` (wrapping). The header checksum covers the header's first 24 bytes; a frame's covers its frame header's first 8 bytes and then the page, continuing from the previous frame (the first frame from the header checksum). The page size is stored in full (65536 as 65536). salt-2 is random and salt-1 is chosen when the WAL is started or restarted (section 10.1, Checkpoint).
- **Commits:** a transaction's pages are appended as frames; its last frame is the commit frame. Concurrent sqlite-mt transactions are appended one after another inside the commit critical section, in CTS order (ADR-0001), and several commits may share one sync (group commit). A commit is acknowledged only after its frames are synced (FR-DUR-01).
- **A WAL that counts as empty** (SQLite's `walIndexRecover`): a file of 32 bytes or less, wrong magic, a page size that is not a power of two from 512 to 65536, or a wrong header checksum. sqlite-mt then reads the database file alone and starts a new WAL. Only after those checks pass is the format version checked: a version other than 3007000 is an error (section 9).
- **Valid prefix:** otherwise frames are read from the start; a frame is valid if its page number is not 0, its salts match the header and its checksum continues the chain. The WAL content is the valid prefix up to and including the last valid commit frame; anything after it is ignored (an unfinished commit), and the next writer continues the checksum chain from that commit frame, writing over what follows it. This is exactly SQLite's rule, so SQLite and sqlite-mt recover the same state. Pages above a commit's database size are not part of that commit's database.
- **WAL index (`-shm`):** sqlite-mt holds the database exclusively (section 11) and keeps its WAL index in memory, like SQLite's `locking_mode=EXCLUSIVE`. It does not create or require a `-shm` file. A `-shm` file left behind by SQLite is ignored and rebuilt by SQLite when it next opens the file.
- **Checkpoint:** copies the newest valid version of each page up to the last commit frame into the database file, syncs the database file, then restarts the WAL (new salt-1 incremented, new random salt-2, checkpoint sequence + 1) and truncates it. It runs when the WAL exceeds a size limit, on close, and on request; in-memory snapshots never need WAL frames, because old row versions live in memory (ADR-0002), so a checkpoint never waits for readers.
- On close, sqlite-mt checkpoints and removes the WAL, so a closed file is a self-contained database file in WAL mode. After a crash the WAL remains and either engine replays it.

### 10.2 Rollback journal (left by SQLite)

- A database may have a hot journal `<database>-journal` after SQLite crashed. On open, before reading anything else (and before the WAL), sqlite-mt checks it as SQLite does (`hasHotJournal`, `pager_playback`), whatever the header's journal mode. Playing a journal back writes only page images, so it is done also for a file that is read-only for sqlite-mt under section 8. A file the OS lets sqlite-mt open only read-only, with a hot journal, is rejected (SQLite: `SQLITE_READONLY_ROLLBACK`).
  - **Hot:** the journal exists, no other process holds the reserved lock (sqlite-mt holds the exclusive lock, section 11), the database has more than 0 pages, and the journal's first byte is not 0. A journal beside a database of 0 pages is deleted. A journal that is not hot is left alone.
  - **Headers:** a journal is a sequence of segments, each starting with a header on a sector boundary (magic `d9 d5 05 f9 20 a1 63 d7`, record count, checksum nonce, original database size in pages, sector size, page size). The first header gives the sector size (a power of two from 32 to 65536) and the page size (0 in journals from before SQLite 3.5.8, meaning the database's page size); a record count of `0xFFFFFFFF` means "as many records as the segment's size holds". A header that is not valid ends the playback; if it is the first one, nothing is restored and the journal is discarded.
  - **Records:** 4-byte page number, page image, 4-byte checksum: the nonce plus the bytes of the page at offsets `page_size - 200`, `page_size - 400`, ... while the offset is greater than 0. Each record is checked in SQLite's order (`pager_playback_one_page`): page 0 or the lock-byte page ends the playback; then a page above the original database size (the first header's value) is skipped without looking at its checksum; then a wrong checksum ends the playback (it is not an error).
  - **Playback:** the journal is synced first (`pagerSyncHotJournal`), then the database is truncated, or extended, to the original size of the first header, the page images are written back, the database is synced, and the journal is deleted.
  - **Super-journal:** a journal may end with the name of a super-journal (a multi-database commit through `ATTACH`). The name counts only if it passes SQLite's checks (`readSuperJournal`): a length from 1 to the maximum path length that fits in the file, a matching name checksum, the journal magic after it, and SQLite's super-journal name pattern (`pagerIsSuperJrnlName`); otherwise the journal has no super-journal and is played back normally. A journal whose super-journal does not exist is stale: it is deleted without playback, as SQLite does. If the super-journal exists, sqlite-mt plays the journal back as above and then, as SQLite's `pager_delsuper`, deletes the super-journal only if it lists this database's journal and no other journal it lists still exists and names it.
- After that, if the file is read-write for sqlite-mt, it switches the file to WAL mode (offsets 18 and 19 = 2, change counter incremented, synced), as `PRAGMA journal_mode=WAL` does in SQLite. A read-only file is not switched; it stays in rollback mode and is never written.

## 11. Locks: one engine at a time

- While a database is open, sqlite-mt holds SQLite's **exclusive** lock on the database file for the whole time: on Windows `LockFileEx` and on POSIX `fcntl` byte-range locks on SQLite's lock bytes (the pending byte at offset 0x40000000, the reserved byte after it, and the 510-byte shared range after that). A SQLite process that tries to read or write the database then gets `SQLITE_BUSY`.
- A second sqlite-mt process is refused the same way (FR-DUR-06). Within one process, one engine per file identity (architecture §"Engine and threads"), so the database file is opened once and POSIX locks are never lost by closing another descriptor of it.
- If sqlite-mt cannot take the exclusive lock within the open timeout, open fails with `BUSY_TIMEOUT`.
- A database opened read-only (for example a read-only file, or one that is read-only for sqlite-mt under §8) is held with a shared lock instead: SQLite readers may use it at the same time, writers are kept out.
- Limits of the protection, all on the SQLite side or the OS: a SQLite connection opened with the URI parameters `nolock=1` or `immutable=1`, or through the `unix-none` or `unix-dotfile` VFS, takes no locks and is not kept out. On platforms without open file description locks (older macOS, other BSDs; Linux and current macOS have them), locks belong to the process, so if the application itself opens and closes the same database with SQLite in the same process, the OS drops sqlite-mt's lock; sqlite-mt keeps its own handles from doing so (M3-5).

## 12. Durability

- New files: the database file, then its directory, are synced after creation. The same holds for a new WAL: its first sync is followed by a sync of its directory (SQLite's `UNIXFILE_DIRSYNC` for new journals), because the WAL is deleted on close and created again on the next open, and its frames are lost after a crash unless its directory entry is durable.
- Commit: WAL frames are synced before the commit is acknowledged (equivalent to SQLite's `synchronous=FULL` in WAL mode). A relaxed mode is a separate, labelled option (CON-07), not in M3.
- Checkpoint: the database file is synced before the WAL is restarted; the WAL restart is synced before frames are reused.
- Sync primitive per platform: `FlushFileBuffers` on Windows, `fsync` on Linux, `fcntl(F_FULLFSYNC)` on macOS (stronger than SQLite's default, which uses `F_FULLFSYNC` only with `PRAGMA fullfsync`; benchmarks against SQLite say which setting they compare).
- **Powersafe overwrite** is assumed, as SQLite assumes it by default (`SQLITE_POWERSAFE_OVERWRITE`): a crash damages at most the bytes being written, never bytes next to them in the same sector. So sqlite-mt does not pad commits to a sector boundary, and the crash tests (MemoryVfs) tear only bytes that were being written.

## 13. Row ids

The format has no place for sqlite-mt's per-table rowid counter (requirements §5 item 3). When a table is first used after open, its counter starts at `max(rowid) + 1` (the last cell of the rightmost leaf); for `AUTOINCREMENT` tables at `max(that, sqlite_sequence value) + 1`, and sqlite-mt updates `sqlite_sequence` when it commits such inserts, as SQLite does.

## 14. Verification (summary; the tests belong to M3-3…M3-12)

- Round trips against the pinned SQLite: databases built by SQLite with every page size, overflow records, freelists, indexes with each supported collation, and files in rollback and WAL mode, are read by sqlite-mt identically; databases written by sqlite-mt pass `PRAGMA integrity_check` and read back identically in SQLite.
- Crash and fault injection: after a crash at every injected point, SQLite and sqlite-mt recover the same committed state; torn WAL tails and bad checksums end the valid prefix; hot journals left by a crashed SQLite are rolled back.
- Each item of section 8 opens read-only with a named `UNSUPPORTED` error, and each item of section 9 is rejected without modifying the file.
- Fuzzing of the varint, record, page and WAL frame decoders.
