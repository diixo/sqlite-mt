#ifndef SQLITE_MT_STORAGE_SCHEMA_H
#define SQLITE_MT_STORAGE_SCHEMA_H

// The schema table of a SQLite format 3 file and the schema-level part of
// classifying a file (roadmap M3-7; docs/file_format/spec.md §6, §8).

#include "core/result.h"
#include "format/compare.h"
#include "format/database_header.h"
#include "storage/pager.h"

#include <cstdint>
#include <string>
#include <vector>

namespace sqlite_mt {

// One row of sqlite_schema (root page 1).
struct SchemaEntry {
  std::string type;      // "table", "index", "view" or "trigger"
  std::string name;
  std::string table_name;
  std::int64_t root_page = 0;  // 0 for views and triggers
  std::string sql;       // empty for automatic indexes (NULL in the file)
};

// Reads every row of sqlite_schema. CORRUPT if a row is not a record of the
// five expected columns with the expected types.
Result<std::vector<SchemaEntry>> read_schema(Pager& pager);

// Whether sqlite-mt may write a database with this schema (spec §8). Until
// the SQL parser (M4), the `sql` text is classified by simple, conservative
// tests: triggers, views, virtual tables, WITHOUT ROWID, STRICT, generated
// columns, collations other than BINARY/NOCASE/RTRIM, partial indexes and
// indexes on anything but plain columns make the file read-only; anything
// the tests cannot classify does too.
sqlite_format::Writability classify_schema(const std::vector<SchemaEntry>& schema);

// The header and the schema together: what sqlite-mt may do with the file.
Result<sqlite_format::Writability> classify_file(Pager& pager);

// --- Table and index definitions for writing (roadmap M3-8b) --------------------

// One index of a table: which table columns make its key, in order (-1 is
// the rowid, for an INTEGER PRIMARY KEY column), and how each compares.
struct IndexDefinition {
  std::string name;
  PageNumber root = 0;
  bool unique = false;  // UNIQUE or PRIMARY KEY: NULLs never conflict
  std::vector<int> columns;
  std::vector<sqlite_format::KeyColumn> key;  // collation and order per column
};

struct TableDefinition {
  std::string name;
  PageNumber root = 0;
  std::vector<std::string> columns;      // declared names
  std::vector<bool> has_default;         // a DEFAULT clause (needed for short records)
  std::vector<sqlite_format::Collation> collations;  // declared per column (BINARY default)
  int rowid_alias = -1;                  // the INTEGER PRIMARY KEY column, if any
  bool honours_desc = true;              // schema format 4: DESC in indexes is kept
  std::vector<IndexDefinition> indexes;  // every index, automatic ones included
};

// The definition of table `name` (names compare without case) from the SQL
// text in sqlite_schema, as SQLite reads it: column collations, the rowid
// alias (a column of type INTEGER with a PRIMARY KEY that is not DESC, or
// a table-level PRIMARY KEY on one such column), automatic indexes for
// UNIQUE and PRIMARY KEY constraints numbered in order of appearance (with
// SQLite's rule that a constraint identical to an earlier one adds none),
// and explicit indexes. DESC in an index counts only in schema format 4
// (SQLite ignores it in formats 1-3). NOT_FOUND if there is no such table;
// UNSUPPORTED if the definitions cannot be matched with the schema.
Result<TableDefinition> table_definition(Pager& pager, const std::string& name);

// The key columns of an index defined by `sql` (CREATE [UNIQUE] INDEX ...)
// on `table`; UNSUPPORTED if it is not an index on plain columns of that
// table.
Result<IndexDefinition> parse_index(const TableDefinition& table, const std::string& sql);

}  // namespace sqlite_mt

#endif  // SQLITE_MT_STORAGE_SCHEMA_H
