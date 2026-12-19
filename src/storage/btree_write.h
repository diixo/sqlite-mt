#ifndef SQLITE_MT_STORAGE_BTREE_WRITE_H
#define SQLITE_MT_STORAGE_BTREE_WRITE_H

// Writing table and index b-trees of a SQLite format 3 file (roadmap M3-8,
// M3-8b; docs/file_format/spec.md §3, §4, §5, §7). Changes go to the
// Pager's dirty pages; Pager::flush() writes them. write_row and erase_row
// keep a table's indexes in step with its rows.
//
// A call that fails may leave its changes half applied among the dirty
// pages: the caller must then Pager::discard() (which drops everything
// since the last flush) instead of flushing.
//
// Layout choices (any valid layout is allowed, spec §3): a page whose cells
// no longer fit is split into as many pages as needed, filled in order; the
// root keeps its page number (its content moves down when it splits); a
// non-root page that loses its last cell is removed from its parent (in an
// index, the parent's divider entry moves down into the neighbouring leaf);
// a root left with one child takes that child's content back when it fits.

#include "core/bytes.h"
#include "core/result.h"
#include "format/compare.h"
#include "format/sqlite_codec.h"
#include "storage/pager.h"
#include "storage/schema.h"

#include <cstdint>
#include <optional>
#include <string>
#include <vector>

namespace sqlite_mt {
namespace btree {

// A new, empty table b-tree; returns its root page.
Result<PageNumber> create_table(Pager& pager);

// Inserts the row, or replaces it if `rowid` exists (an update).
Status insert_row(Pager& pager, PageNumber root, std::int64_t rowid, ByteView payload);

// Deletes the row; returns whether it existed.
Result<bool> delete_row(Pager& pager, PageNumber root, std::int64_t rowid);

// Frees every page of the tree, the root included, and their overflow pages
// (table or index).
Status drop_tree(Pager& pager, PageNumber root);

// --- Index b-trees (roadmap M3-8b) --------------------------------------------
// Entries are records ordered by `columns` (sqlite_format::compare_keys):
// the indexed values, then the rowid. Each entry is in the tree once, in a
// leaf or an interior cell.

// A new, empty index b-tree; returns its root page.
Result<PageNumber> create_index(Pager& pager);

// Inserts `entry`; an identical entry already there is left as it is.
Status insert_index_entry(Pager& pager, PageNumber root,
                          const std::vector<sqlite_format::Value>& entry,
                          const std::vector<sqlite_format::KeyColumn>& columns);

// Deletes `entry`; returns whether it was there. An entry in an interior
// cell is replaced by its predecessor (the last entry of its left subtree).
Result<bool> delete_index_entry(Pager& pager, PageNumber root,
                                const std::vector<sqlite_format::Value>& entry,
                                const std::vector<sqlite_format::KeyColumn>& columns);

// The first entry >= `probe` (which may be a prefix), or nullopt.
Result<std::optional<std::vector<sqlite_format::Value>>> first_index_entry_at_or_after(
    Pager& pager, PageNumber root, const std::vector<sqlite_format::Value>& probe,
    const std::vector<sqlite_format::KeyColumn>& columns);

// The largest rowid in the table, or nullopt if it is empty.
Result<std::optional<std::int64_t>> max_rowid(Pager& pager, PageNumber root);

// Whether rows of table `name` may be written now: the file must be
// writable (classify_file) and the table's indexes understood
// (table_definition). UNSUPPORTED otherwise; NOT_FOUND if there is no such
// table.
Status table_is_writable(Pager& pager, const std::string& name);

// --- Rows with their indexes (roadmap M3-8b) ------------------------------------

// Writes the row `rowid` with `values` (one per declared column; the rowid
// alias column's value is the rowid, stored as NULL in the record, as
// SQLite does), replacing an existing row, and keeps every index in step.
// CONSTRAINT, with nothing changed, if a unique index already holds the
// key for another row (NULLs never conflict).
Status write_row(Pager& pager, const TableDefinition& table, std::int64_t rowid,
                 const std::vector<sqlite_format::Value>& values);

// Deletes the row and its index entries; returns whether it existed.
Result<bool> erase_row(Pager& pager, const TableDefinition& table, std::int64_t rowid);

// Adds an index to the schema and fills it from the table's rows. `sql` is
// the CREATE INDEX text (M4 will produce it). CONSTRAINT if the name exists
// or a UNIQUE index finds duplicates (the caller must then discard()).
Result<PageNumber> create_index_in_schema(Pager& pager, const std::string& name,
                                          const std::string& table, const std::string& sql);

// Adds a table to the schema: a new root page and a sqlite_schema row with
// `sql` (the CREATE TABLE text, which the M4 parser will produce); the
// schema cookie is incremented. Returns the root page. CONSTRAINT if an
// object of that name exists (names compare without case); MISUSE for a
// name starting with "sqlite_" (reserved by SQLite).
Result<PageNumber> create_table_in_schema(Pager& pager, const std::string& name,
                                          const std::string& sql);

// Removes a table and its indexes: frees their trees and deletes their
// sqlite_schema rows; the schema cookie is incremented. NOT_FOUND if there
// is no such table.
Status drop_table_in_schema(Pager& pager, const std::string& name);

}  // namespace btree
}  // namespace sqlite_mt

#endif  // SQLITE_MT_STORAGE_BTREE_WRITE_H
