#ifndef SQLITE_MT_FORMAT_COMPARE_H
#define SQLITE_MT_FORMAT_COMPARE_H

// SQLite's ordering of values and index keys (roadmap M3-8b;
// docs/file_format/spec.md §5): bytes on disk must be in exactly SQLite's
// order, or SQLite finds the index corrupt (FR-FMT-06).

#include "format/sqlite_codec.h"

#include <string>
#include <vector>

namespace sqlite_mt {
namespace sqlite_format {

enum class Collation { kBinary, kNocase, kRtrim };

// The collation named (case-insensitively) BINARY, NOCASE or RTRIM.
bool collation_from_name(const std::string& name, Collation* out);

// Text comparison under a collation, as SQLite's built-in ones: BINARY is
// memcmp then length; NOCASE folds ASCII A-Z only, then compares like
// BINARY; RTRIM ignores trailing spaces, then compares like BINARY.
// Negative, zero or positive.
int compare_text(Collation collation, const std::string& a, const std::string& b) noexcept;

// SQLite's value order (sqlite3MemCompare): NULL < numbers < text < BLOB;
// integers and reals compare by exact value; text by `collation`; BLOBs by
// memcmp then length.
int compare_values(const Value& a, const Value& b, Collation collation) noexcept;

struct KeyColumn {
  Collation collation = Collation::kBinary;
  bool descending = false;
};

// Compares two index records column by column: column i under columns[i]
// (DESC reverses it); columns past `columns` (the rowid) are BINARY and
// ascending. A record that is a prefix of the other sorts first.
int compare_keys(const std::vector<Value>& a, const std::vector<Value>& b,
                 const std::vector<KeyColumn>& columns) noexcept;

}  // namespace sqlite_format
}  // namespace sqlite_mt

#endif  // SQLITE_MT_FORMAT_COMPARE_H
