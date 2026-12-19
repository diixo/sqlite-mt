// Writing index b-trees and keeping indexes in step with rows (roadmap
// M3-8b; spec §5; FR-FMT-02, FR-FMT-06). SQLite's integrity_check verifies
// that every row is in every index, in SQLite's order, with nothing extra.

#include "storage/btree_write.h"

#include "format/compare.h"
#include "format/sqlite_codec.h"
#include "storage/btree.h"
#include "storage/pager.h"
#include "storage/schema.h"
#include "support/seed.h"
#include "support/sqlite_oracle.h"
#include "vfs/os_vfs.h"

#include <gtest/gtest.h>

#include <algorithm>
#include <cstdint>
#include <limits>
#include <map>
#include <memory>
#include <optional>
#include <random>
#include <stdexcept>
#include <string>
#include <vector>

namespace sqlite_mt {
namespace {

using sqlite_format::Collation;
using sqlite_format::Value;
using test_support::OracleDb;
using test_support::TempDir;

struct Writer {
  OsVfs vfs;
  std::unique_ptr<File> file;
  std::unique_ptr<Pager> pager;
  explicit Writer(const std::string& path) {
    Result<std::unique_ptr<File>> f = vfs.open(path, {true, false});
    if (!f.ok()) throw std::runtime_error("open: " + f.status().to_string());
    file = std::move(f).value();
    Result<std::unique_ptr<Pager>> p = Pager::open(*file);
    if (!p.ok()) throw std::runtime_error("pager: " + p.status().to_string());
    pager = std::move(p).value();
  }
  TableDefinition table(const std::string& name) {
    Result<TableDefinition> t = table_definition(*pager, name);
    if (!t.ok()) throw std::runtime_error("table: " + t.status().to_string());
    return std::move(t).value();
  }
};

void require_ok(const Status& status, const char* what) {
  if (!status.ok()) throw std::runtime_error(std::string(what) + ": " + status.to_string());
}

const char* kSchema =
    "CREATE TABLE t(id INTEGER PRIMARY KEY, a TEXT COLLATE NOCASE UNIQUE, b INT, c TEXT, d BLOB,"
    " UNIQUE(b, c));"
    "CREATE INDEX t_c ON t(c COLLATE RTRIM DESC);"
    "CREATE INDEX t_bd ON t(b DESC, d);";

// The test's own model of rows, with the uniqueness rules of kSchema.
using Row = std::vector<Value>;  // id (NULL), a, b, c, d
bool conflicts(const std::map<std::int64_t, Row>& model, std::int64_t rowid, const Row& row) {
  for (const auto& entry : model) {
    if (entry.first == rowid) continue;
    const Row& other = entry.second;
    if (row[1].type != Value::Type::kNull && other[1].type != Value::Type::kNull &&
        sqlite_format::compare_values(row[1], other[1], Collation::kNocase) == 0) {
      return true;
    }
    if (row[2].type != Value::Type::kNull && row[3].type != Value::Type::kNull &&
        other[2].type != Value::Type::kNull && other[3].type != Value::Type::kNull &&
        sqlite_format::compare_values(row[2], other[2], Collation::kBinary) == 0 &&
        sqlite_format::compare_values(row[3], other[3], Collation::kBinary) == 0) {
      return true;
    }
  }
  return false;
}

std::string text_of(const Value& v) {
  switch (v.type) {
    case Value::Type::kNull: return "NULL";
    case Value::Type::kInteger: return std::to_string(v.integer);
    case Value::Type::kReal: return std::to_string(v.real);
    default: return v.bytes;
  }
}

// What SQLite sees: integrity and rowid -> "a|b|c|length(d)".
std::pair<std::string, std::map<std::int64_t, std::string>> sqlite_view(const std::string& path) {
  OracleDb db(path);
  std::map<std::int64_t, std::string> rows;
  for (const auto& r : db.query("SELECT id, a, b, c, length(d) FROM t")) {
    rows[std::stoll(r[0])] = r[1] + "|" + r[2] + "|" + r[3] + "|" + r[4];
  }
  return {db.integrity_check(), rows};
}

std::map<std::int64_t, std::string> model_view(const std::map<std::int64_t, Row>& model) {
  std::map<std::int64_t, std::string> rows;
  for (const auto& e : model) {
    const Row& r = e.second;
    rows[e.first] = text_of(r[1]) + "|" + text_of(r[2]) + "|" + text_of(r[3]) + "|" +
                    (r[4].type == Value::Type::kNull ? "NULL" : std::to_string(r[4].bytes.size()));
  }
  return rows;
}

// Random writes and deletes through write_row/erase_row on a table with
// six indexes (automatic NOCASE UNIQUE, composite UNIQUE, RTRIM DESC,
// DESC+BLOB), including keys long enough to overflow index cells; the
// expected CONSTRAINT results come from the model. SQLITE_MT_SEED replays.
TEST(IndexWriteTest, RandomRowChangesKeepEveryIndexValid) {
  TempDir dir;
  std::uint64_t first = 1;
  std::uint64_t count = 4;
  const std::string variable = test_support::seed_variable();
  if (!variable.empty()) {
    std::string error;
    const std::optional<std::uint64_t> seed = test_support::parse_seed(variable, &error);
    ASSERT_TRUE(seed.has_value()) << error;
    first = *seed;
    count = 1;
  }
  for (std::uint64_t seed = first; seed < first + count; ++seed) {
    const std::uint32_t page_size = seed % 2 == 0 ? 512 : 4096;
    SCOPED_TRACE("seed " + std::to_string(seed) + ", page size " + std::to_string(page_size));
    const std::string path = dir.file("idx" + std::to_string(seed) + ".db");
    {
      OracleDb db(path);
      db.exec("PRAGMA page_size=" + std::to_string(page_size) + ";" + kSchema);
    }
    Writer w(path);
    const TableDefinition t = w.table("t");
    ASSERT_EQ(t.indexes.size(), 4u);  // two automatic, two explicit
    ASSERT_EQ(t.rowid_alias, 0);
    std::mt19937_64 rng(seed);
    std::map<std::int64_t, Row> model;
    const char* words[] = {"apple", "Apple", "APPLE", "pear", "Pear ", "plum", "fig", "kiwi"};
    int constraints = 0;
    for (int step = 1; step <= 1500; ++step) {
      const std::int64_t rowid = static_cast<std::int64_t>(rng() % 300) + 1;
      if (rng() % 4 == 0) {
        const bool existed = btree::erase_row(*w.pager, t, rowid).value();
        EXPECT_EQ(existed, model.erase(rowid) == 1) << "step " << step;
      } else {
        Row row(5);
        row[0] = Value::null();
        // One draw per statement, so a seed replays the same on every compiler.
        const std::uint64_t pick = rng() % 10;
        const std::uint64_t word_a = rng() % 8;
        const std::uint64_t number_a = rng() % 400;
        row[1] = pick == 0 ? Value::null() : Value::of_text(std::string(words[word_a]) + std::to_string(number_a));
        const bool null_b = rng() % 6 == 0;
        const std::uint64_t number_b = rng() % 50;
        row[2] = null_b ? Value::null() : Value::of_integer(static_cast<std::int64_t>(number_b));
        const bool long_c = rng() % 25 == 0;
        const std::uint64_t long_length = 600 + rng() % 2500;
        const std::uint64_t short_length = rng() % 30;
        const std::size_t length = long_c ? long_length : short_length;
        const std::uint64_t word_c = rng() % 8;
        const bool space_c = rng() % 2 == 0;
        row[3] = Value::of_text(std::string(words[word_c]) + std::string(length, 'x') + (space_c ? " " : ""));
        const bool null_d = rng() % 3 == 0;
        const std::uint64_t length_d = rng() % 40;
        row[4] = null_d ? Value::null() : Value::of_blob(std::string(length_d, '\x7f'));
        const bool expect_conflict = conflicts(model, rowid, row);
        const Status status = btree::write_row(*w.pager, t, rowid, row);
        if (expect_conflict) {
          EXPECT_EQ(status.code(), StatusCode::kConstraint) << "step " << step;
          ++constraints;
        } else {
          ASSERT_TRUE(status.ok()) << "step " << step << ": " << status.to_string();
          model[rowid] = row;
        }
      }
      if (step % 500 == 0) {
        require_ok(w.pager->flush(), "flush");
        const auto seen = sqlite_view(path);
        ASSERT_EQ(seen.first, "ok") << "step " << step;
        ASSERT_EQ(seen.second, model_view(model)) << "step " << step;
      }
    }
    EXPECT_GT(constraints, 0);  // the uniqueness rules were exercised
  }
}

// The index b-tree alone: random inserts and deletes of keys of mixed
// lengths (some overflowing) against a sorted set, read back in order with
// first_index_entry_at_or_after every 100 changes.
TEST(IndexWriteTest, IndexTreeMatchesASortedSet) {
  TempDir dir;
  for (std::uint64_t seed = 1; seed <= 3; ++seed) {
    SCOPED_TRACE("seed " + std::to_string(seed));
    Writer w(dir.file("tree" + std::to_string(seed) + ".db"));
    require_ok(w.pager->initialize(512), "initialize");
    const Result<PageNumber> root = btree::create_index(*w.pager);
    ASSERT_TRUE(root.ok());
    const std::vector<sqlite_format::KeyColumn> columns = {{Collation::kRtrim, true}};
    std::mt19937_64 rng(seed);
    std::map<std::pair<std::string, std::int64_t>, int> model;  // ordered as the index: text DESC, rowid ASC
    const auto key = [](const std::string& text, std::int64_t rowid) {
      return std::vector<Value>{Value::of_text(text), Value::of_integer(rowid)};
    };
    for (int step = 1; step <= 2000; ++step) {
      const std::int64_t rowid = static_cast<std::int64_t>(rng() % 200);
      const bool long_text = rng() % 20 == 0;
      const std::uint64_t long_length = 300 + rng() % 1500;
      const std::uint64_t short_length = rng() % 40;
      const std::size_t length = long_text ? long_length : short_length;
      const char first = static_cast<char>('a' + rng() % 6);
      const std::string text = std::string(1, first) + std::string(length, 'x');
      const bool erase = rng() % 3 == 0;
      if (erase && !model.empty()) {
        auto it = model.begin();
        std::advance(it, static_cast<std::ptrdiff_t>(rng() % model.size()));
        const Result<bool> erased = btree::delete_index_entry(*w.pager, root.value(),
                                                             key(it->first.first, it->first.second), columns);
        ASSERT_TRUE(erased.ok()) << "step " << step << ": " << erased.status().to_string();
        ASSERT_TRUE(erased.value()) << "step " << step;
        model.erase(it);
      } else {
        require_ok(btree::insert_index_entry(*w.pager, root.value(), key(text, rowid), columns), "insert");
        model[{text, rowid}] = 0;
      }
      if (step % 100 != 0) continue;
      // Read everything back in index order.
      std::vector<std::pair<std::string, std::int64_t>> seen;
      std::vector<Value> probe;  // empty: before everything
      for (;;) {
        const auto next = btree::first_index_entry_at_or_after(*w.pager, root.value(), probe, columns);
        ASSERT_TRUE(next.ok()) << "step " << step << ": " << next.status().to_string();
        if (!next.value()) break;
        const std::vector<Value>& entry = *next.value();
        seen.emplace_back(entry[0].bytes, entry[1].integer);
        probe = {entry[0], Value::of_integer(entry[1].integer + 1)};
        ASSERT_LE(seen.size(), model.size() + 1) << "step " << step;
      }
      std::vector<std::pair<std::string, std::int64_t>> expected;
      for (const auto& e : model) expected.push_back(e.first);
      std::sort(expected.begin(), expected.end(), [](const auto& a, const auto& b) {
        const int r = sqlite_format::compare_text(Collation::kRtrim, a.first, b.first);
        return r != 0 ? r > 0 : a.second < b.second;
      });
      ASSERT_EQ(seen, expected) << "step " << step;
    }
  }
}

TEST(IndexWriteTest, UniquenessFollowsSqlitesRules) {
  TempDir dir;
  const std::string path = dir.file("unique.db");
  {
    OracleDb db(path);
    db.exec(kSchema);
  }
  Writer w(path);
  const TableDefinition t = w.table("t");
  const auto row = [](const char* a, std::optional<std::int64_t> b, const char* c) {
    return Row{Value::null(), a ? Value::of_text(a) : Value::null(),
               b ? Value::of_integer(*b) : Value::null(), Value::of_text(c), Value::null()};
  };
  require_ok(btree::write_row(*w.pager, t, 1, row("Key", 1, "x")), "first");
  EXPECT_EQ(btree::write_row(*w.pager, t, 2, row("kEY", 2, "y")).code(), StatusCode::kConstraint);  // NOCASE
  EXPECT_EQ(btree::write_row(*w.pager, t, 2, row("other", 1, "x")).code(), StatusCode::kConstraint);  // (b, c)
  require_ok(btree::write_row(*w.pager, t, 2, row(nullptr, 1, "y")), "NULL a");
  require_ok(btree::write_row(*w.pager, t, 3, row(nullptr, std::nullopt, "x")), "NULL a and b");
  require_ok(btree::write_row(*w.pager, t, 4, row(nullptr, std::nullopt, "x")), "NULLs never conflict");
  require_ok(btree::write_row(*w.pager, t, 1, row("KEY", 1, "x")), "rewriting a row keeps its own key");
  require_ok(w.pager->flush(), "flush");
  const auto seen = sqlite_view(path);
  EXPECT_EQ(seen.first, "ok");
  EXPECT_EQ(seen.second.size(), 4u);
}

// The automatic indexes are numbered as SQLite numbers them: constraints in
// order of appearance, an alias primary key and repeated constraints adding
// none. Writing through the definition must leave every index valid.
TEST(IndexWriteTest, AutomaticIndexesAreMatchedAsSqliteNumbersThem) {
  TempDir dir;
  const std::string path = dir.file("auto.db");
  {
    OracleDb db(path);
    db.exec("CREATE TABLE x(p TEXT PRIMARY KEY, q UNIQUE, r INT, UNIQUE(r, q), UNIQUE(q),"
            " CONSTRAINT c UNIQUE(r COLLATE NOCASE DESC));"
            "CREATE TABLE y(k INTEGER PRIMARY KEY DESC, v UNIQUE);"  // DESC: not a rowid alias
            "CREATE TABLE z(k INTEGER, v TEXT, PRIMARY KEY(k));");    // table-level: an alias
  }
  Writer w(path);
  const TableDefinition x = w.table("x");
  EXPECT_EQ(x.indexes.size(), 4u);  // p, q, (r, q), r NOCASE DESC; UNIQUE(q) repeats q
  const TableDefinition y = w.table("y");
  EXPECT_EQ(y.rowid_alias, -1);
  EXPECT_EQ(y.indexes.size(), 2u);
  const TableDefinition z = w.table("z");
  EXPECT_EQ(z.rowid_alias, 0);
  EXPECT_EQ(z.indexes.size(), 0u);
  for (std::int64_t i = 1; i <= 300; ++i) {
    require_ok(btree::write_row(*w.pager, x, i,
                                {Value::of_text("p" + std::to_string(i)), Value::of_integer(i * 7),
                                 Value::of_integer(i % 1000)}),
               "x");
    require_ok(btree::write_row(*w.pager, y, i, {Value::of_integer(i), Value::of_text("v" + std::to_string(i))}),
               "y");
    require_ok(btree::write_row(*w.pager, z, i, {Value::of_integer(i), Value::of_text("z")}), "z");
  }
  for (std::int64_t i = 1; i <= 300; i += 4) ASSERT_TRUE(btree::erase_row(*w.pager, x, i).value());
  require_ok(btree::drop_table_in_schema(*w.pager, "y"), "drop y");  // and its automatic indexes
  require_ok(w.pager->flush(), "flush");
  OracleDb db(path);
  EXPECT_EQ(db.integrity_check(), "ok");
  EXPECT_EQ(db.query("SELECT count(*) FROM x").at(0).at(0), "225");
  EXPECT_EQ(db.query("SELECT count(*) FROM sqlite_schema WHERE tbl_name = 'y'").at(0).at(0), "0");
}

// A new index is filled from the rows already there; a UNIQUE index over
// duplicates is refused with nothing added; dropping a table drops its
// indexes and frees every page.
TEST(IndexWriteTest, CreatingAndDroppingIndexes) {
  TempDir dir;
  const std::string path = dir.file("create.db");
  Writer w(path);
  require_ok(w.pager->initialize(1024), "initialize");
  require_ok(btree::create_table_in_schema(*w.pager, "t", "CREATE TABLE t(a INTEGER PRIMARY KEY, b TEXT)")
                 .status(),
             "create table");
  TableDefinition t = w.table("t");
  for (std::int64_t i = 1; i <= 500; ++i) {
    require_ok(btree::write_row(*w.pager, t, i, {Value::null(), Value::of_text("v" + std::to_string(i % 100))}),
               "row");
  }
  require_ok(btree::create_index_in_schema(*w.pager, "t_b", "t", "CREATE INDEX t_b ON t(b)").status(),
             "index");
  require_ok(w.pager->flush(), "flush");
  // A UNIQUE index over duplicates is refused; discarding drops its pages.
  EXPECT_EQ(btree::create_index_in_schema(*w.pager, "t_u", "t", "CREATE UNIQUE INDEX t_u ON t(b)")
                .status()
                .code(),
            StatusCode::kConstraint);
  w.pager->discard();
  require_ok(w.pager->flush(), "flush");
  {
    OracleDb db(path);
    EXPECT_EQ(db.integrity_check(), "ok");
    EXPECT_EQ(db.query("SELECT count(*) FROM t WHERE b = 'v7'").at(0).at(0), "5");
  }
  t = w.table("t");
  ASSERT_EQ(t.indexes.size(), 1u);
  for (std::int64_t i = 1; i <= 500; i += 2) ASSERT_TRUE(btree::erase_row(*w.pager, t, i).value());
  require_ok(btree::drop_table_in_schema(*w.pager, "t"), "drop");
  require_ok(w.pager->flush(), "flush");
  OracleDb db(path);
  EXPECT_EQ(db.integrity_check(), "ok");
  EXPECT_EQ(db.query("SELECT count(*) FROM sqlite_schema").at(0).at(0), "0");
  EXPECT_EQ(w.pager->header().freelist_count + 1, w.pager->page_count());
}

// Writes 300 rows through `table` and checks the file with SQLite.
void write_rows_and_check(Writer& w, const std::string& path, const std::string& name,
                          const std::vector<std::string>& texts) {
  const TableDefinition t = w.table(name);
  for (std::int64_t i = 1; i <= 300; ++i) {
    std::vector<Value> row;
    for (std::size_t c = 0; c < t.columns.size(); ++c) {
      row.push_back(Value::of_text(texts[static_cast<std::size_t>(i * 7 + static_cast<std::int64_t>(c)) % texts.size()] +
                                   std::to_string(i)));
    }
    require_ok(btree::write_row(*w.pager, t, i, row), "row");
  }
  require_ok(w.pager->flush(), "flush");
  OracleDb db(path);
  EXPECT_EQ(db.integrity_check(), "ok");
}

// In schema formats 1-3 SQLite ignores DESC in indexes (sqlite3CreateIndex:
// sortOrderMask), so the entries must be written in ascending order there.
TEST(IndexWriteTest, DescIsIgnoredBeforeSchemaFormat4) {
  TempDir dir;
  const std::string path = dir.file("legacy.db");
  {
    OracleDb db(path);
    db.exec("CREATE TABLE first(x)");
  }
  test_support::overwrite_file(path, 44, {0, 0, 0, 1});  // schema format 1
  {
    OracleDb db(path);
    db.exec("CREATE TABLE t(a TEXT, b TEXT, UNIQUE(a DESC)); CREATE INDEX t_b ON t(b DESC)");
  }
  Writer w(path);
  ASSERT_EQ(w.pager->header().schema_format, 1u);
  const TableDefinition t = w.table("t");
  ASSERT_EQ(t.indexes.size(), 2u);
  EXPECT_FALSE(t.indexes[0].key[0].descending);
  EXPECT_FALSE(t.indexes[1].key[0].descending);
  write_rows_and_check(w, path, "t", {"q", "B", "a", "zz", "m"});
}

// A COLLATE inside a CHECK expression is not the column's collation.
TEST(IndexWriteTest, OnlyATopLevelCollateSetsTheColumnCollation) {
  TempDir dir;
  const std::string path = dir.file("check.db");
  {
    OracleDb db(path);
    db.exec("CREATE TABLE t(a TEXT CHECK (a COLLATE NOCASE <> 'x') UNIQUE, b TEXT COLLATE NOCASE UNIQUE)");
  }
  Writer w(path);
  const TableDefinition t = w.table("t");
  ASSERT_EQ(t.collations.size(), 2u);
  EXPECT_EQ(t.collations[0], Collation::kBinary);
  EXPECT_EQ(t.collations[1], Collation::kNocase);
  require_ok(btree::write_row(*w.pager, t, 1, {Value::of_text("a"), Value::of_text("one")}), "a");
  require_ok(btree::write_row(*w.pager, t, 2, {Value::of_text("A"), Value::of_text("two")}), "A: BINARY");
  EXPECT_EQ(btree::write_row(*w.pager, t, 3, {Value::of_text("c"), Value::of_text("ONE")}).code(),
            StatusCode::kConstraint);  // NOCASE
  w.pager->discard();
  write_rows_and_check(w, path, "t", {"q", "B", "a", "Zz", "m"});
}

// A NaN is stored as NULL, so it is indexed as NULL and never conflicts.
TEST(IndexWriteTest, NanIsIndexedAsNull) {
  TempDir dir;
  const std::string path = dir.file("nan.db");
  {
    OracleDb db(path);
    db.exec("CREATE TABLE t(a REAL UNIQUE)");
  }
  Writer w(path);
  const TableDefinition t = w.table("t");
  const Value nan = Value::of_real(std::numeric_limits<double>::quiet_NaN());
  require_ok(btree::write_row(*w.pager, t, 1, {Value::of_real(2.5)}), "2.5");
  require_ok(btree::write_row(*w.pager, t, 2, {nan}), "NaN");
  require_ok(btree::write_row(*w.pager, t, 3, {nan}), "another NaN");
  require_ok(btree::write_row(*w.pager, t, 4, {Value::of_integer(-7)}), "-7");
  require_ok(w.pager->flush(), "flush");
  OracleDb db(path);
  EXPECT_EQ(db.integrity_check(), "ok");
  EXPECT_EQ(db.query("SELECT count(*) FROM t WHERE a IS NULL").at(0).at(0), "2");
}

// Indexes sqlite-mt cannot match keep a table from being written; an index
// is created only on the table its SQL names, and only in writable files.
TEST(IndexWriteTest, UnmatchedIndexesAreRefused) {
  TempDir dir;
  const std::string path = dir.file("refuse.db");
  {
    OracleDb db(path);
    db.exec("CREATE TABLE t(a UNIQUE, b); CREATE TABLE u(a, b);");
  }
  {
    Writer w(path);
    EXPECT_EQ(btree::create_index_in_schema(*w.pager, "i", "t", "CREATE INDEX i ON u(a)").status().code(),
              StatusCode::kUnsupported);
    EXPECT_EQ(btree::create_index_in_schema(*w.pager, "i", "t", "CREATE INDEX i ON t(a) WHERE a > 1")
                  .status()
                  .code(),
              StatusCode::kUnsupported);
    EXPECT_FALSE(w.pager->has_changes());
  }
  {
    OracleDb db(path);  // an automatic index renamed with a leading zero
    db.exec("PRAGMA writable_schema=ON;"
            "UPDATE sqlite_schema SET name='sqlite_autoindex_t_01' WHERE name='sqlite_autoindex_t_1';");
  }
  {
    Writer w(path);
    EXPECT_EQ(table_definition(*w.pager, "t").status().code(), StatusCode::kUnsupported);
    EXPECT_TRUE(table_definition(*w.pager, "u").ok());
  }
  {
    OracleDb db(path);  // a view makes the file read-only for sqlite-mt
    db.exec("PRAGMA writable_schema=ON;"
            "UPDATE sqlite_schema SET name='sqlite_autoindex_t_1' WHERE name='sqlite_autoindex_t_01';"
            "PRAGMA writable_schema=OFF; CREATE VIEW v AS SELECT a FROM u;");
  }
  Writer w(path);
  EXPECT_EQ(btree::create_index_in_schema(*w.pager, "i", "u", "CREATE INDEX i ON u(a)").status().code(),
            StatusCode::kUnsupported);
}

}  // namespace
}  // namespace sqlite_mt
