#include "storage/schema.h"

#include "format/compare.h"
#include "format/sqlite_codec.h"
#include "storage/btree.h"

#include <algorithm>
#include <cctype>
#include <cstddef>
#include <map>
#include <optional>
#include <set>
#include <string>
#include <utility>
#include <vector>

namespace sqlite_mt {
namespace {

constexpr Status kBadSchemaRow(StatusCode::kCorrupt, "malformed sqlite_schema row");

using sqlite_format::Value;
using sqlite_format::Writability;

bool is_text(const Value& v) { return v.type == Value::Type::kText; }

// Upper-cases ASCII letters (SQL keywords are ASCII).
std::string upper(std::string s) {
  for (char& c : s) c = static_cast<char>(std::toupper(static_cast<unsigned char>(c)));
  return s;
}

// The SQL split into tokens: identifiers and keywords (quoted names keep
// their quotes), and single punctuation characters. String literals become
// one token. Comments are dropped.
std::vector<std::string> tokens(const std::string& sql) {
  std::vector<std::string> out;
  std::size_t i = 0;
  while (i < sql.size()) {
    const char c = sql[i];
    if (std::isspace(static_cast<unsigned char>(c)) != 0) {
      ++i;
    } else if (c == '-' && i + 1 < sql.size() && sql[i + 1] == '-') {
      while (i < sql.size() && sql[i] != '\n') ++i;
    } else if (c == '/' && i + 1 < sql.size() && sql[i + 1] == '*') {
      const std::size_t end = sql.find("*/", i + 2);
      i = end == std::string::npos ? sql.size() : end + 2;
    } else if (c == '\'' || c == '"' || c == '`' || c == '[') {
      const char close = c == '[' ? ']' : c;
      std::size_t j = i + 1;
      while (j < sql.size()) {
        if (sql[j] == close) {
          if (close != ']' && j + 1 < sql.size() && sql[j + 1] == close) {
            j += 2;  // doubled quote inside
            continue;
          }
          break;
        }
        ++j;
      }
      out.push_back(sql.substr(i, std::min(j + 1, sql.size()) - i));
      i = j + 1;
    } else if (std::isalnum(static_cast<unsigned char>(c)) != 0 || c == '_' ||
               static_cast<unsigned char>(c) >= 0x80) {
      std::size_t j = i;
      while (j < sql.size() && (std::isalnum(static_cast<unsigned char>(sql[j])) != 0 ||
                                sql[j] == '_' || sql[j] == '$' ||
                                static_cast<unsigned char>(sql[j]) >= 0x80)) {
        ++j;
      }
      out.push_back(sql.substr(i, j - i));
      i = j;
    } else {
      out.push_back(std::string(1, c));
      ++i;
    }
  }
  return out;
}

bool is_name(const std::string& t) {
  if (t.empty()) return false;
  const char c = t[0];
  return c == '"' || c == '`' || c == '[' || std::isalpha(static_cast<unsigned char>(c)) != 0 ||
         c == '_' || static_cast<unsigned char>(c) >= 0x80;
}

// The name a COLLATE token sequence names, unquoted and upper-cased.
std::string collation_name(const std::string& t) {
  std::string name = t;
  if (!name.empty() && (name[0] == '"' || name[0] == '`' || name[0] == '[' || name[0] == '\'')) {
    name = name.substr(1, name.size() >= 2 ? name.size() - 2 : 0);
  }
  return upper(name);
}

// A name token unquoted and upper-cased (SQLite names compare without case).
std::string name_key(const std::string& t) { return collation_name(t); }

// The column names of a CREATE TABLE, upper-cased: the first token of each
// top-level element of the column list that is not a table constraint.
std::set<std::string> table_columns(const std::vector<std::string>& t) {
  std::set<std::string> columns;
  std::size_t i = 0;
  while (i < t.size() && t[i] != "(") ++i;
  int depth = 0;
  bool element_start = true;
  for (++i; i < t.size(); ++i) {
    if (t[i] == "(") {
      ++depth;
    } else if (t[i] == ")") {
      if (depth == 0) break;
      --depth;
    } else if (depth == 0 && t[i] == ",") {
      element_start = true;
      continue;
    } else if (element_start && depth == 0) {
      const std::string u = upper(t[i]);
      if (u != "CONSTRAINT" && u != "PRIMARY" && u != "UNIQUE" && u != "CHECK" && u != "FOREIGN") {
        columns.insert(name_key(t[i]));
      }
    }
    element_start = false;
  }
  return columns;
}

bool supported_collation(const std::string& name) {
  return name == "BINARY" || name == "NOCASE" || name == "RTRIM";
}

// Any COLLATE naming an unsupported collation (in a table, it can reach an
// automatic index through UNIQUE or PRIMARY KEY).
bool has_foreign_collation(const std::vector<std::string>& t) {
  for (std::size_t i = 0; i + 1 < t.size(); ++i) {
    if (upper(t[i]) == "COLLATE" && !supported_collation(collation_name(t[i + 1]))) return true;
  }
  return false;
}

Writability no(std::string reason) { return Writability{false, std::move(reason)}; }

Writability classify_table(const SchemaEntry& entry) {
  const std::vector<std::string> t = tokens(entry.sql);
  if (t.size() < 3 || upper(t[0]) != "CREATE") return no("unrecognised table definition");
  for (std::size_t i = 0; i < t.size(); ++i) {
    const std::string u = upper(t[i]);
    if (i == 1 && u == "VIRTUAL") return no("virtual table " + entry.name);
    if (i == 1 && (u == "TEMP" || u == "TEMPORARY")) return no("temporary table in the file");
    if (u == "WITHOUT" && i + 1 < t.size() && upper(t[i + 1]) == "ROWID") {
      return no("WITHOUT ROWID table " + entry.name);
    }
    if (u == "GENERATED" || (u == "AS" && i + 1 < t.size() && t[i + 1] == "(")) {
      return no("generated column in " + entry.name);
    }
  }
  // STRICT after the closing parenthesis: type rules M4 must enforce.
  for (std::size_t i = t.size(); i > 0; --i) {
    if (t[i - 1] == ")") break;
    if (upper(t[i - 1]) == "STRICT") return no("STRICT table " + entry.name);
  }
  if (has_foreign_collation(t)) return no("collation in " + entry.name);
  return Writability{};
}

Writability classify_index(const SchemaEntry& entry,
                           const std::map<std::string, std::set<std::string>>& columns) {
  if (entry.sql.empty()) return Writability{};  // automatic index (UNIQUE, PRIMARY KEY)
  const std::vector<std::string> t = tokens(entry.sql);
  // CREATE [UNIQUE] INDEX [IF NOT EXISTS] name ON table ( columns ) [WHERE ...]
  std::size_t i = 0;
  if (i >= t.size() || upper(t[i++]) != "CREATE") return no("unrecognised index " + entry.name);
  if (i < t.size() && upper(t[i]) == "UNIQUE") ++i;
  if (i >= t.size() || upper(t[i++]) != "INDEX") return no("unrecognised index " + entry.name);
  while (i < t.size() && t[i] != "(") ++i;  // name, ON, table
  if (i >= t.size()) return no("unrecognised index " + entry.name);
  ++i;
  // Each column: name [COLLATE name] [ASC|DESC], separated by commas. The
  // name must be a column of the table: NULL, TRUE, a string in double
  // quotes and the like are expressions to SQLite.
  const auto table = columns.find(name_key(entry.table_name));
  if (table == columns.end()) return no("index on an unknown table: " + entry.name);
  for (;;) {
    if (i >= t.size() || !is_name(t[i]) || table->second.count(name_key(t[i])) == 0) {
      return no("index on an expression: " + entry.name);
    }
    ++i;
    if (i < t.size() && upper(t[i]) == "COLLATE") {
      if (i + 1 >= t.size() || !supported_collation(collation_name(t[i + 1]))) {
        return no("collation in index " + entry.name);
      }
      i += 2;
    }
    if (i < t.size() && (upper(t[i]) == "ASC" || upper(t[i]) == "DESC")) ++i;
    if (i < t.size() && t[i] == ",") {
      ++i;
      continue;
    }
    if (i < t.size() && t[i] == ")") break;
    return no("index on an expression: " + entry.name);
  }
  ++i;
  if (i < t.size()) {
    if (upper(t[i]) == "WHERE") return no("partial index " + entry.name);
    return no("unrecognised index " + entry.name);
  }
  return Writability{};
}

}  // namespace

Result<std::vector<SchemaEntry>> read_schema(Pager& pager) {
  std::vector<SchemaEntry> schema;
  if (pager.is_new()) return schema;
  const Status scanned = btree::scan_table(
      pager, 1, [&schema](std::int64_t, const std::string& payload) -> Status {
        const Result<std::vector<Value>> record = sqlite_format::decode_record(
            reinterpret_cast<const std::uint8_t*>(payload.data()), payload.size());
        if (!record.ok()) return record.status();
        const std::vector<Value>& v = record.value();
        if (v.size() < 5 || !is_text(v[0]) || !is_text(v[1]) || !is_text(v[2]) ||
            v[3].type != Value::Type::kInteger ||
            !(is_text(v[4]) || v[4].type == Value::Type::kNull)) {
          return kBadSchemaRow;
        }
        SchemaEntry entry;
        entry.type = v[0].bytes;
        entry.name = v[1].bytes;
        entry.table_name = v[2].bytes;
        entry.root_page = v[3].integer;
        entry.sql = v[4].bytes;
        schema.push_back(std::move(entry));
        return Status::Ok();
      });
  if (!scanned.ok()) return scanned;
  return schema;
}

sqlite_format::Writability classify_schema(const std::vector<SchemaEntry>& schema) {
  std::map<std::string, std::set<std::string>> columns;
  for (const SchemaEntry& entry : schema) {
    if (entry.type == "table") columns[name_key(entry.name)] = table_columns(tokens(entry.sql));
  }
  for (const SchemaEntry& entry : schema) {
    Writability w;
    if (entry.type == "trigger") {
      w = no("trigger " + entry.name);
    } else if (entry.type == "view") {
      w = no("view " + entry.name);
    } else if (entry.type == "table") {
      w = classify_table(entry);
    } else if (entry.type == "index") {
      w = classify_index(entry, columns);
    } else {
      w = no("unknown schema object " + entry.name);
    }
    if (!w.writable) return w;
  }
  return Writability{};
}

Result<sqlite_format::Writability> classify_file(Pager& pager) {
  if (!pager.writable()) return Writability{false, pager.read_only_reason()};
  const Result<std::vector<SchemaEntry>> schema = read_schema(pager);
  if (!schema.ok()) return schema.status();
  const Writability by_schema = classify_schema(schema.value());
  if (!by_schema.writable) return by_schema;
  // Writes will trust the root pages: each table and index needs its own,
  // in the database and not page 1 (sqlite_schema's); views and triggers 0.
  std::set<std::int64_t> roots;
  for (const SchemaEntry& entry : schema.value()) {
    const bool has_tree = entry.type == "table" || entry.type == "index";
    const bool valid = has_tree ? entry.root_page >= 2 && entry.root_page <= pager.page_count() &&
                                      roots.insert(entry.root_page).second
                                : entry.root_page == 0;
    if (!valid) return Writability{false, "invalid root page for " + entry.name};
  }
  return Writability{};
}

// --- Table and index definitions ---------------------------------------------------

namespace {

constexpr Status kNoSuchTable(StatusCode::kNotFound, "no such table");
constexpr Status kUnmatched(StatusCode::kUnsupported,
                            "cannot match the table's indexes with its definition");

using sqlite_format::Collation;
using sqlite_format::KeyColumn;

bool is_keyword(const std::string& t, const char* keyword) { return upper(t) == keyword; }

// Splits the tokens between the outermost "(" and its ")" into top-level
// elements (separated by commas).
std::vector<std::vector<std::string>> elements(const std::vector<std::string>& t) {
  std::vector<std::vector<std::string>> out;
  std::size_t i = 0;
  while (i < t.size() && t[i] != "(") ++i;
  int depth = 0;
  std::vector<std::string> current;
  for (++i; i < t.size(); ++i) {
    if (t[i] == "(") {
      ++depth;
    } else if (t[i] == ")") {
      if (depth == 0) break;
      --depth;
    } else if (t[i] == "," && depth == 0) {
      out.push_back(std::move(current));
      current.clear();
      continue;
    }
    current.push_back(t[i]);
  }
  if (!current.empty()) out.push_back(std::move(current));
  return out;
}

// One constraint that makes an automatic index: column positions, and per
// column the collation and order.
struct Constraint {
  std::vector<int> columns;
  std::vector<KeyColumn> key;
  bool primary = false;
};

bool same_index(const Constraint& a, const Constraint& b) {
  if (a.columns != b.columns) return false;
  for (std::size_t i = 0; i < a.key.size(); ++i) {
    if (a.key[i].collation != b.key[i].collation) return false;
  }
  return true;
}

// Parses "( name [COLLATE c] [ASC|DESC], ... )" starting at t[i] == "(",
// resolving names against the table columns.
bool column_list(const std::vector<std::string>& t, std::size_t i, const TableDefinition& table,
                 const std::vector<Collation>& collations, Constraint* out) {
  if (i >= t.size() || t[i] != "(") return false;
  ++i;
  for (;;) {
    if (i >= t.size() || !is_name(t[i])) return false;
    int column = -1;
    for (std::size_t c = 0; c < table.columns.size(); ++c) {
      if (name_key(table.columns[c]) == name_key(t[i])) column = static_cast<int>(c);
    }
    if (column < 0) return false;
    KeyColumn key;
    key.collation = collations[static_cast<std::size_t>(column)];
    ++i;
    if (i + 1 < t.size() && is_keyword(t[i], "COLLATE")) {
      if (!sqlite_format::collation_from_name(collation_name(t[i + 1]), &key.collation)) return false;
      i += 2;
    }
    if (i < t.size() && (is_keyword(t[i], "ASC") || is_keyword(t[i], "DESC"))) {
      key.descending = is_keyword(t[i], "DESC") && table.honours_desc;
      ++i;
    }
    out->columns.push_back(column);
    out->key.push_back(key);
    if (i < t.size() && t[i] == ",") {
      ++i;
      continue;
    }
    return i < t.size() && t[i] == ")";
  }
}

bool is_column_constraint_start(const std::string& t) {
  const std::string u = upper(t);
  return u == "CONSTRAINT" || u == "PRIMARY" || u == "UNIQUE" || u == "NOT" || u == "NULL" ||
         u == "CHECK" || u == "DEFAULT" || u == "COLLATE" || u == "REFERENCES" ||
         u == "GENERATED" || u == "AS";
}

}  // namespace

Result<IndexDefinition> parse_index(const TableDefinition& table, const std::string& sql) {
  const std::vector<std::string> t = tokens(sql);
  IndexDefinition index;
  std::size_t i = 0;
  if (i >= t.size() || !is_keyword(t[i++], "CREATE")) return kUnmatched;
  if (i < t.size() && is_keyword(t[i], "UNIQUE")) {
    index.unique = true;
    ++i;
  }
  if (i >= t.size() || !is_keyword(t[i++], "INDEX")) return kUnmatched;
  while (i < t.size() && t[i] != "(") ++i;
  // "... ON <table> (": the index must be on this table.
  if (i < 2 || i >= t.size() || !is_keyword(t[i - 2], "ON") || name_key(t[i - 1]) != name_key(table.name)) {
    return kUnmatched;
  }
  Constraint key;
  if (!column_list(t, i, table, table.collations, &key)) return kUnmatched;
  // Nothing may follow the column list (a WHERE makes a partial index).
  int depth = 0;
  for (; i < t.size(); ++i) {
    if (t[i] == "(") ++depth;
    if (t[i] == ")" && --depth == 0) break;
  }
  if (i + 1 != t.size()) return kUnmatched;
  index.columns = key.columns;
  index.key = key.key;
  for (int& column : index.columns) {
    if (column == table.rowid_alias) column = -1;
  }
  return index;
}

Result<TableDefinition> table_definition(Pager& pager, const std::string& name) {
  const Result<std::vector<SchemaEntry>> schema = read_schema(pager);
  if (!schema.ok()) return schema.status();
  const SchemaEntry* entry = nullptr;
  for (const SchemaEntry& e : schema.value()) {
    if (e.type == "table" && name_key(e.name) == name_key(name)) entry = &e;
  }
  if (entry == nullptr) return kNoSuchTable;

  TableDefinition table;
  table.name = entry->name;
  table.root = static_cast<PageNumber>(entry->root_page);
  table.honours_desc = pager.header().schema_format >= 4;  // 0 (empty file) reads as 1
  std::vector<Constraint> constraints;  // in order of appearance
  std::optional<Constraint> primary;
  bool primary_desc_on_column = false;
  std::vector<std::string> declared_types;
  const std::vector<std::vector<std::string>> parts = elements(tokens(entry->sql));
  // Columns first (their positions are needed by table constraints).
  for (const auto& part : parts) {
    if (part.empty()) return kUnmatched;
    const std::string first = upper(part[0]);
    if (first == "CONSTRAINT" || first == "PRIMARY" || first == "UNIQUE" || first == "CHECK" ||
        first == "FOREIGN") {
      continue;
    }
    table.columns.push_back(part[0]);
    std::string type;
    Collation collation = Collation::kBinary;
    bool has_default = false;
    for (std::size_t k = 1; k < part.size(); ++k) {
      if (is_column_constraint_start(part[k])) {
        // Only clauses at the top level count: a COLLATE inside CHECK (...)
        // or a DEFAULT (...) expression is not the column's collation.
        int depth = 0;
        for (std::size_t c = k; c < part.size(); ++c) {
          if (part[c] == "(") ++depth;
          if (part[c] == ")") --depth;
          if (depth != 0) continue;
          if (is_keyword(part[c], "DEFAULT")) has_default = true;
          if (is_keyword(part[c], "COLLATE") && c + 1 < part.size() &&
              !sqlite_format::collation_from_name(collation_name(part[c + 1]), &collation)) {
            return kUnmatched;
          }
        }
        break;
      }
      type += (type.empty() ? "" : " ") + upper(part[k]);
    }
    declared_types.push_back(type);
    table.collations.push_back(collation);
    table.has_default.push_back(has_default);
  }
  // Constraints, in order of appearance (column constraints with their
  // column, table constraints where they stand).
  int column = -1;
  for (const auto& part : parts) {
    const std::string first = upper(part[0]);
    const bool table_constraint = first == "CONSTRAINT" || first == "PRIMARY" ||
                                  first == "UNIQUE" || first == "CHECK" || first == "FOREIGN";
    if (!table_constraint) ++column;
    for (std::size_t k = table_constraint ? 0 : 1; k < part.size(); ++k) {
      const bool is_primary = is_keyword(part[k], "PRIMARY") && k + 1 < part.size() &&
                              is_keyword(part[k + 1], "KEY");
      const bool is_unique = is_keyword(part[k], "UNIQUE");
      if (!is_primary && !is_unique) continue;
      Constraint c;
      c.primary = is_primary;
      std::size_t next = k + (is_primary ? 2 : 1);
      if (table_constraint) {
        if (!column_list(part, next, table, table.collations, &c)) return kUnmatched;
      } else {
        KeyColumn key;
        key.collation = table.collations[static_cast<std::size_t>(column)];
        if (next < part.size() && (is_keyword(part[next], "ASC") || is_keyword(part[next], "DESC"))) {
          const bool desc = is_keyword(part[next], "DESC");
          if (is_primary && desc) primary_desc_on_column = true;  // not an alias, in any format
          key.descending = desc && table.honours_desc;
        }
        c.columns.push_back(column);
        c.key.push_back(key);
      }
      if (is_primary) {
        if (primary.has_value()) return kUnmatched;  // SQLite: more than one primary key
        primary = c;
      }
      constraints.push_back(c);
    }
  }
  // The rowid alias: a one-column PRIMARY KEY on a column declared exactly
  // INTEGER (a column-level PRIMARY KEY DESC is not an alias).
  if (primary.has_value() && primary->columns.size() == 1 &&
      declared_types[static_cast<std::size_t>(primary->columns[0])] == "INTEGER" &&
      !primary_desc_on_column) {
    table.rowid_alias = primary->columns[0];
  }
  // Automatic indexes, numbered in order; an alias primary key makes none,
  // and a constraint identical to an earlier one makes none.
  std::vector<Constraint> automatic;
  for (const Constraint& c : constraints) {
    if (c.primary && table.rowid_alias >= 0) continue;
    bool duplicate = false;
    for (const Constraint& earlier : automatic) duplicate = duplicate || same_index(earlier, c);
    if (!duplicate) automatic.push_back(c);
  }
  std::size_t automatic_seen = 0;
  std::set<std::size_t> automatic_numbers;
  for (const SchemaEntry& e : schema.value()) {
    if (e.type != "index" || name_key(e.table_name) != name_key(table.name)) continue;
    IndexDefinition index;
    if (e.sql.empty()) {  // sqlite_autoindex_<table>_<n>
      const std::string prefix = "sqlite_autoindex_" + table.name + "_";
      if (e.name.compare(0, prefix.size(), prefix) != 0) return kUnmatched;
      // A plain decimal number, without leading zeros, each used once.
      const std::string digits = e.name.substr(prefix.size());
      if (digits.empty() || digits.size() > 9 || digits[0] == '0' ||
          !std::all_of(digits.begin(), digits.end(), [](char c) { return c >= '0' && c <= '9'; })) {
        return kUnmatched;
      }
      const std::size_t n = static_cast<std::size_t>(std::stoul(digits));
      if (n > automatic.size() || !automatic_numbers.insert(n).second) return kUnmatched;
      index.name = e.name;
      index.unique = true;
      index.columns = automatic[n - 1].columns;
      index.key = automatic[n - 1].key;
      for (int& c : index.columns) {
        if (c == table.rowid_alias) c = -1;
      }
      ++automatic_seen;
    } else {
      Result<IndexDefinition> parsed = parse_index(table, e.sql);
      if (!parsed.ok()) return parsed.status();
      index = std::move(parsed).value();
      index.name = e.name;
    }
    index.root = static_cast<PageNumber>(e.root_page);
    table.indexes.push_back(std::move(index));
  }
  if (automatic_seen != automatic.size()) return kUnmatched;
  return table;
}

}  // namespace sqlite_mt
