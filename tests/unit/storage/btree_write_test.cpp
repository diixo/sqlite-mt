// Writing table b-trees (roadmap M3-8; docs/file_format/spec.md §3, §4, §7;
// FR-FMT-02, FR-FMT-06): every file sqlite-mt writes is opened by the pinned
// SQLite, which must find it intact (PRAGMA integrity_check) and read the
// same rows; a property test compares with a reference map.

#include "storage/btree_write.h"

#include "format/database_header.h"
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
#include <map>
#include <memory>
#include <optional>
#include <random>
#include <stdexcept>
#include <string>
#include <vector>

namespace sqlite_mt {
namespace {

using sqlite_format::Value;
using test_support::OracleDb;
using test_support::TempDir;

// A pager on a writable file.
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
};

std::string row_record(const std::string& b) {
  return sqlite_format::encode_record({Value::null(), Value::of_text(b)});
}

ByteView view(const std::string& s) {
  return ByteView(reinterpret_cast<const std::uint8_t*>(s.data()), s.size());
}

void require_ok(const Status& status, const char* what) {
  if (!status.ok()) throw std::runtime_error(std::string(what) + ": " + status.to_string());
}

// A value of `size` bytes that encodes `rowid` (so mismatches are visible).
std::string value_for(std::int64_t rowid, std::size_t size) {
  std::string value = std::to_string(rowid) + ":";
  while (value.size() < size) value += static_cast<char>('a' + (value.size() * 7 + rowid) % 26);
  value.resize(size);
  return value;
}

// What SQLite sees in table t: integrity check result and rowid -> b.
struct SqliteView {
  std::string integrity;
  std::map<std::int64_t, std::string> rows;
};
SqliteView sqlite_view(const std::string& path) {
  OracleDb db(path);
  SqliteView view;
  view.integrity = db.integrity_check();
  for (const auto& row : db.query("SELECT rowid, b FROM t")) view.rows[std::stoll(row[0])] = row[1];
  return view;
}

const char* kCreateT = "CREATE TABLE t(a INTEGER PRIMARY KEY, b TEXT)";

// A new database written only by sqlite-mt, with rows of every size from a
// few bytes to several overflow pages: SQLite finds it intact and reads the
// same rows.
TEST(BtreeWriteTest, ANewDatabaseIsValidForSqlite) {
  TempDir dir;
  const std::string path = dir.file("new.db");
  std::map<std::int64_t, std::string> expected;
  {
    Writer w(path);
    const Result<PageNumber> root = btree::create_table_in_schema(*w.pager, "t", kCreateT);
    ASSERT_TRUE(root.ok()) << root.status().to_string();
    for (std::int64_t rowid = 1; rowid <= 1500; ++rowid) {
      const std::size_t size = rowid % 100 == 0 ? 9000 + rowid : 10 + (rowid * 37) % 400;
      expected[rowid] = value_for(rowid, size);
      require_ok(btree::insert_row(*w.pager, root.value(), rowid, view(row_record(expected[rowid]))),
                 "insert");
    }
    require_ok(w.pager->flush(), "flush");
  }
  const SqliteView seen = sqlite_view(path);
  EXPECT_EQ(seen.integrity, "ok");
  EXPECT_EQ(seen.rows, expected);
  OracleDb db(path);
  EXPECT_EQ(db.query("SELECT sql FROM sqlite_schema WHERE name='t'").at(0).at(0), kCreateT);
}

// A database SQLite created, then changed by sqlite-mt: inserts, updates
// (some growing into overflow) and deletes. Shrinking out of overflow is
// covered by the random test.
TEST(BtreeWriteTest, ChangesToASqliteDatabaseKeepItValid) {
  TempDir dir;
  const std::string path = dir.file("existing.db");
  {
    OracleDb db(path);
    db.exec(std::string("PRAGMA page_size=1024;") + kCreateT + ";"
            "WITH RECURSIVE n(i) AS (SELECT 1 UNION ALL SELECT i + 1 FROM n WHERE i < 800)"
            " INSERT INTO t SELECT i, printf('%0150d', i) FROM n;");
  }
  std::map<std::int64_t, std::string> expected = sqlite_view(path).rows;
  {
    Writer w(path);
    require_ok(btree::table_is_writable(*w.pager, "t"), "writable");
    PageNumber root = 0;
    const Result<std::vector<SchemaEntry>> schema = read_schema(*w.pager);  // kept alive
    ASSERT_TRUE(schema.ok());
    for (const SchemaEntry& e : schema.value()) {
      if (e.name == "t") root = static_cast<PageNumber>(e.root_page);
    }
    ASSERT_NE(root, 0u);
    for (std::int64_t rowid = 1; rowid <= 800; rowid += 3) {  // deletes
      const Result<bool> deleted = btree::delete_row(*w.pager, root, rowid);
      ASSERT_TRUE(deleted.ok()) << rowid << ": " << deleted.status().to_string();
      ASSERT_TRUE(deleted.value()) << rowid;
      expected.erase(rowid);
    }
    for (std::int64_t rowid = 2; rowid <= 800; rowid += 5) {  // updates, some into overflow
      expected[rowid] = value_for(rowid, rowid % 10 == 0 ? 3000 : 20);
      require_ok(btree::insert_row(*w.pager, root, rowid, view(row_record(expected[rowid]))), "update");
    }
    for (std::int64_t rowid = 801; rowid <= 1200; ++rowid) {  // appends
      expected[rowid] = value_for(rowid, 60);
      require_ok(btree::insert_row(*w.pager, root, rowid, view(row_record(expected[rowid]))), "insert");
    }
    EXPECT_FALSE(btree::delete_row(*w.pager, root, 1).value());  // already gone
    require_ok(w.pager->flush(), "flush");
  }
  const SqliteView seen = sqlite_view(path);
  EXPECT_EQ(seen.integrity, "ok");
  EXPECT_EQ(seen.rows, expected);
}

// Deleting every row collapses the tree to an empty root and puts its pages
// on the freelist; inserting again reuses them instead of growing the file.
TEST(BtreeWriteTest, DeletingEverythingFreesPagesForReuse) {
  TempDir dir;
  const std::string path = dir.file("collapse.db");
  Writer w(path);
  require_ok(w.pager->initialize(512), "initialize");
  const PageNumber root = btree::create_table_in_schema(*w.pager, "t", kCreateT).value();
  for (std::int64_t rowid = 1; rowid <= 400; ++rowid) {
    require_ok(btree::insert_row(*w.pager, root, rowid, view(row_record(value_for(rowid, 80)))), "insert");
  }
  require_ok(w.pager->flush(), "flush");
  const PageNumber grown = w.pager->page_count();
  ASSERT_GT(grown, 50u);
  for (std::int64_t rowid = 400; rowid >= 1; --rowid) {
    ASSERT_TRUE(btree::delete_row(*w.pager, root, rowid).value()) << rowid;
  }
  require_ok(w.pager->flush(), "flush");
  EXPECT_EQ(sqlite_view(path).integrity, "ok");
  EXPECT_EQ(sqlite_view(path).rows.size(), 0u);
  EXPECT_GT(w.pager->header().freelist_count, grown - 10);
  for (std::int64_t rowid = 1; rowid <= 400; ++rowid) {
    require_ok(btree::insert_row(*w.pager, root, rowid, view(row_record(value_for(rowid, 80)))), "insert");
  }
  require_ok(w.pager->flush(), "flush");
  EXPECT_EQ(w.pager->page_count(), grown);  // all from the freelist
  EXPECT_EQ(sqlite_view(path).integrity, "ok");
}

// Deleting in ascending order and a range from the middle empties interior
// pages on both sides of their siblings (the left-child and right-child
// merge paths), on a tree at least three levels deep.
TEST(BtreeWriteTest, DeletingAscendingAndMiddleRangesKeepsTheTreeValid) {
  TempDir dir;
  for (const bool ascending : {true, false}) {
    SCOPED_TRACE(ascending ? "ascending" : "middle range");
    const std::string path = dir.file(ascending ? "asc.db" : "middle.db");
    Writer w(path);
    require_ok(w.pager->initialize(512), "initialize");
    const PageNumber root = btree::create_table_in_schema(*w.pager, "t", kCreateT).value();
    std::map<std::int64_t, std::string> model;
    for (std::int64_t rowid = 1; rowid <= 3000; ++rowid) {
      model[rowid] = value_for(rowid, 60);
      require_ok(btree::insert_row(*w.pager, root, rowid, view(row_record(model[rowid]))), "insert");
    }
    require_ok(w.pager->flush(), "flush");
    const std::int64_t first = ascending ? 1 : 700;
    const std::int64_t last = ascending ? 2990 : 2300;
    for (std::int64_t rowid = first; rowid <= last; ++rowid) {
      ASSERT_TRUE(btree::delete_row(*w.pager, root, rowid).value()) << rowid;
      model.erase(rowid);
      if (rowid % 500 == 0) {
        require_ok(w.pager->flush(), "flush");
        const SqliteView seen = sqlite_view(path);
        ASSERT_EQ(seen.integrity, "ok") << rowid;
        ASSERT_EQ(seen.rows, model) << rowid;
      }
    }
    require_ok(w.pager->flush(), "flush");
    const SqliteView seen = sqlite_view(path);
    EXPECT_EQ(seen.integrity, "ok");
    EXPECT_EQ(seen.rows, model);
    // Hundreds of freed pages: the freelist needs several trunks, and
    // reinserting takes leaves and then trunks from it.
    EXPECT_GT(w.pager->header().freelist_count, 200u);
    const PageNumber pages = w.pager->page_count();
    for (std::int64_t rowid = first; rowid <= last; ++rowid) {
      require_ok(btree::insert_row(*w.pager, root, rowid, view(row_record(value_for(rowid, 60)))), "insert");
    }
    require_ok(w.pager->flush(), "flush");
    // Freed pages were taken first; splits in the middle leave pages half
    // full, so a few more may be needed than were freed.
    EXPECT_LT(w.pager->header().freelist_count, 10u);
    EXPECT_LE(w.pager->page_count(), pages + pages / 10);
    EXPECT_EQ(sqlite_view(path).integrity, "ok");
  }
}

// Many tables on small pages: sqlite_schema's root (page 1, with the
// header before its cells) splits, and dropping the tables again shrinks
// and collapses it; SQLite checks every step.
TEST(BtreeWriteTest, ManyTablesSplitAndCollapsePageOne) {
  TempDir dir;
  const std::string path = dir.file("tables.db");
  Writer w(path);
  require_ok(w.pager->initialize(512), "initialize");
  const auto check = [&](int step) -> int {
    require_ok(w.pager->flush(), "flush");
    OracleDb db(path);
    EXPECT_EQ(db.integrity_check(), "ok") << "step " << step;
    return std::stoi(db.query("SELECT count(*) FROM sqlite_schema").at(0).at(0));
  };
  for (int i = 0; i < 60; ++i) {
    const std::string name = "table_with_a_long_name_" + std::to_string(i);
    const PageNumber root = btree::create_table_in_schema(
        *w.pager, name, "CREATE TABLE " + name + "(a INTEGER PRIMARY KEY, b TEXT)").value();
    require_ok(btree::insert_row(*w.pager, root, 1, view(row_record(name))), "insert");
    if (i % 10 == 9) {
      EXPECT_EQ(check(i), i + 1);
    }
  }
  const Result<PageRef> page1 = w.pager->page(1);
  ASSERT_TRUE(page1.ok());
  EXPECT_EQ((*page1.value())[100], 5) << "sqlite_schema's root should have split";
  for (int i = 59; i >= 0; --i) {
    require_ok(btree::drop_table_in_schema(*w.pager, "TABLE_WITH_A_LONG_NAME_" + std::to_string(i)),
               "drop");  // names compare without case
    if (i % 10 == 0) {
      EXPECT_EQ(check(i), i);
    }
  }
  EXPECT_EQ((*w.pager->page(1).value())[100], 13);  // back to one leaf
  EXPECT_EQ(w.pager->header().freelist_count + 1, w.pager->page_count());  // all freed
}

TEST(BtreeWriteTest, SchemaNamesAreCheckedWhenCreating) {
  TempDir dir;
  Writer w(dir.file("names.db"));
  require_ok(btree::create_table_in_schema(*w.pager, "t", kCreateT).status(), "create");
  EXPECT_EQ(btree::create_table_in_schema(*w.pager, "T", "CREATE TABLE T(x)").status().code(),
            StatusCode::kConstraint);
  EXPECT_EQ(btree::create_table_in_schema(*w.pager, "sqlite_mine", "CREATE TABLE sqlite_mine(x)").status().code(),
            StatusCode::kMisuse);
  EXPECT_EQ(btree::drop_table_in_schema(*w.pager, "missing").code(), StatusCode::kNotFound);
  EXPECT_EQ(w.pager->initialize(1000).code(), StatusCode::kMisuse);
}

// Page 1 may be an interior root with no cells and only a right child
// (SQLite leaves it so when the child does not fit beside the header).
// Deleting the child's last row leaves an empty leaf root, as SQLite would.
TEST(BtreeWriteTest, AnEmptyInteriorPageOneLosingItsLastRowBecomesALeaf) {
  TempDir dir;
  const std::string path = dir.file("emptyroot.db");
  const std::uint32_t size = 512;
  std::vector<std::uint8_t> image(2 * size, 0);
  sqlite_format::DatabaseHeader h = sqlite_format::new_database_header(size, 0);
  h.page_count = 2;
  const auto header = sqlite_format::encode_header(h);
  std::copy(header.begin(), header.end(), image.begin());
  image[100] = 5;                                    // interior, no cells
  sqlite_format::put_be(size, 2, image.data() + 105);  // empty content area
  sqlite_format::put_be(2, 4, image.data() + 108);     // right child: page 2
  // Page 2: a leaf with one sqlite_schema-shaped row (rowid 1).
  const std::string record = sqlite_format::encode_record(
      {Value::of_text("table"), Value::of_text("x"), Value::of_text("x"), Value::of_integer(0),
       Value::of_text("CREATE TABLE x(a)")});
  std::vector<std::uint8_t> cell = {static_cast<std::uint8_t>(record.size()), 1};
  cell.insert(cell.end(), record.begin(), record.end());
  std::uint8_t* leaf = image.data() + size;
  leaf[0] = 13;
  sqlite_format::put_be(1, 2, leaf + 3);
  sqlite_format::put_be(size - cell.size(), 2, leaf + 5);
  sqlite_format::put_be(size - cell.size(), 2, leaf + 8);
  std::copy(cell.begin(), cell.end(), leaf + size - cell.size());
  {
    OsVfs vfs;
    auto file = std::move(vfs.open(path, {true, false})).value();
    ASSERT_TRUE(file->write_at(0, ByteView(image.data(), image.size())).ok());
  }
  Writer w(path);
  ASSERT_TRUE(btree::delete_row(*w.pager, 1, 1).value());
  EXPECT_EQ((*w.pager->page(1).value())[100], 13);
  require_ok(w.pager->flush(), "flush");
  OracleDb db(path);
  EXPECT_EQ(db.query("SELECT count(*) FROM sqlite_schema").at(0).at(0), "0");
}

// A damaged overflow chain never puts a page that is in use on the freelist.
TEST(BtreeWriteTest, ADamagedOverflowChainFreesNothing) {
  TempDir dir;
  const std::string path = dir.file("chain.db");
  PageNumber root = 0;
  PageNumber first_overflow = 0;
  {
    Writer w(path);
    require_ok(w.pager->initialize(1024), "initialize");
    root = btree::create_table_in_schema(*w.pager, "t", kCreateT).value();
    require_ok(btree::insert_row(*w.pager, root, 1, view(row_record(value_for(1, 5000)))), "insert");
    require_ok(w.pager->flush(), "flush");
    const btree::Page page = btree::read_page(*w.pager, root).value();
    first_overflow = btree::read_cell(page, 0, w.pager->usable_size()).value().first_overflow;
  }
  // The second overflow page now points back to the first: a loop.
  std::vector<unsigned char> back(4);
  sqlite_format::put_be(first_overflow, 4, back.data());
  test_support::overwrite_file(path, std::size_t{first_overflow} * 1024, back);
  Writer w(path);
  const std::uint32_t free_before = w.pager->header().freelist_count;
  EXPECT_EQ(btree::delete_row(*w.pager, root, 1).status().code(), StatusCode::kCorrupt);
  EXPECT_EQ(w.pager->header().freelist_count, free_before);
  w.pager->discard();
}

// Random inserts, updates and deletes against a reference map, on small
// and default pages, flushed and checked by SQLite along the way.
// SQLITE_MT_SEED replays one seed.
TEST(BtreeWriteTest, RandomChangesMatchTheReferenceModel) {
  TempDir dir;
  std::uint64_t first = 1;
  std::uint64_t count = 6;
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
    const std::string path = dir.file("random" + std::to_string(seed) + ".db");
    std::mt19937_64 rng(seed);
    std::map<std::int64_t, std::string> model;
    Writer w(path);
    require_ok(w.pager->initialize(page_size), "initialize");
    const PageNumber root = btree::create_table_in_schema(*w.pager, "t", kCreateT).value();
    for (int step = 1; step <= 3000; ++step) {
      const std::int64_t rowid = static_cast<std::int64_t>(rng() % 700) - 50;  // negatives too
      const int op = static_cast<int>(rng() % 10);
      if (op < 6) {
        const std::size_t size = rng() % 20 == 0 ? 2000 + rng() % 6000 : rng() % 300;
        model[rowid] = value_for(rowid, size);
        require_ok(btree::insert_row(*w.pager, root, rowid, view(row_record(model[rowid]))), "insert");
      } else {
        const bool existed = btree::delete_row(*w.pager, root, rowid).value();
        EXPECT_EQ(existed, model.erase(rowid) == 1) << "step " << step;
      }
      if (step % 1000 == 0) {
        require_ok(w.pager->flush(), "flush");
        const SqliteView seen = sqlite_view(path);
        ASSERT_EQ(seen.integrity, "ok") << "step " << step;
        ASSERT_EQ(seen.rows, model) << "step " << step;
      }
    }
    // And our own reader agrees.
    std::map<std::int64_t, std::string> read;
    require_ok(btree::scan_table(*w.pager, root, [&](std::int64_t rowid, const std::string& payload) {
                 read[rowid] = sqlite_format::decode_record(
                                   reinterpret_cast<const std::uint8_t*>(payload.data()), payload.size())
                                   .value()[1].bytes;
                 return Status::Ok();
               }),
               "scan");
    EXPECT_EQ(read, model);
  }
}

// Dropping a tree frees every page it used, overflow pages included.
TEST(BtreeWriteTest, DroppingATreeFreesAllItsPages) {
  TempDir dir;
  const std::string path = dir.file("drop.db");
  Writer w(path);
  require_ok(w.pager->initialize(1024), "initialize");
  require_ok(btree::create_table_in_schema(*w.pager, "t", kCreateT).status(), "create");
  require_ok(w.pager->flush(), "flush");
  const PageNumber before = w.pager->page_count();
  const PageNumber root = btree::create_table(*w.pager).value();
  for (std::int64_t rowid = 1; rowid <= 300; ++rowid) {
    require_ok(btree::insert_row(*w.pager, root, rowid, view(row_record(value_for(rowid, rowid % 50 == 0 ? 5000 : 90)))),
               "insert");
  }
  const PageNumber used = w.pager->page_count() - before;
  require_ok(btree::drop_tree(*w.pager, root), "drop");
  EXPECT_EQ(w.pager->header().freelist_count, used);
  require_ok(w.pager->flush(), "flush");
  EXPECT_EQ(sqlite_view(path).integrity, "ok");
}

// discard() drops every change since the last flush.
TEST(BtreeWriteTest, DiscardDropsUnflushedChanges) {
  TempDir dir;
  const std::string path = dir.file("discard.db");
  Writer w(path);
  const PageNumber root = btree::create_table_in_schema(*w.pager, "t", kCreateT).value();
  require_ok(btree::insert_row(*w.pager, root, 1, view(row_record("kept"))), "insert");
  require_ok(w.pager->flush(), "flush");
  const PageNumber pages = w.pager->page_count();
  for (std::int64_t rowid = 2; rowid <= 500; ++rowid) {
    require_ok(btree::insert_row(*w.pager, root, rowid, view(row_record(value_for(rowid, 200)))), "insert");
  }
  const std::uint32_t cookie = w.pager->header().schema_cookie;
  const std::uint32_t free_pages = w.pager->header().freelist_count;
  require_ok(btree::create_table_in_schema(*w.pager, "u", "CREATE TABLE u(x)").status(), "create");
  for (std::int64_t rowid = 2; rowid <= 300; ++rowid) {
    ASSERT_TRUE(btree::delete_row(*w.pager, root, rowid).value());  // pages to the freelist
  }
  ASSERT_NE(w.pager->header().schema_cookie, cookie);
  ASSERT_TRUE(w.pager->has_changes());
  w.pager->discard();
  EXPECT_FALSE(w.pager->has_changes());
  EXPECT_EQ(w.pager->page_count(), pages);
  EXPECT_EQ(w.pager->header().schema_cookie, cookie);
  EXPECT_EQ(w.pager->header().freelist_count, free_pages);
  const SqliteView seen = sqlite_view(path);
  EXPECT_EQ(seen.integrity, "ok");
  EXPECT_EQ(seen.rows, (std::map<std::int64_t, std::string>{{1, "kept"}}));
}

// The header tells other readers what changed (spec §2): every flush bumps
// the change counter and keeps the page count valid; a schema change bumps
// the schema cookie, so SQLite connections reload their schema.
TEST(BtreeWriteTest, TheHeaderRecordsEveryChange) {
  TempDir dir;
  const std::string path = dir.file("header.db");
  Writer w(path);
  const PageNumber root = btree::create_table_in_schema(*w.pager, "t", kCreateT).value();
  require_ok(w.pager->flush(), "flush");
  const auto field = [&](std::size_t offset) {
    return test_support::read_be(test_support::read_file(path), offset, 4);
  };
  const std::uint64_t counter = field(24);
  const std::uint64_t cookie = field(40);
  EXPECT_EQ(field(92), counter);  // version-valid-for: the page count is valid
  EXPECT_EQ(field(96), Pager::kWriterVersion);
  require_ok(btree::insert_row(*w.pager, root, 1, view(row_record("x"))), "insert");
  require_ok(w.pager->flush(), "flush");
  EXPECT_EQ(field(24), counter + 1);
  EXPECT_EQ(field(92), counter + 1);
  EXPECT_EQ(field(40), cookie);  // rows only: schema unchanged
  EXPECT_EQ(field(28), w.pager->page_count());
  require_ok(btree::create_table_in_schema(*w.pager, "u", "CREATE TABLE u(x)").status(), "create");
  require_ok(w.pager->flush(), "flush");
  EXPECT_EQ(field(40), cookie + 1);
  EXPECT_EQ(field(24), counter + 2);
}

// A new page is never the lock-byte page: allocating past it skips it (a
// 1 GiB file on the real file system; sparse where the file system allows).
TEST(BtreeWriteTest, AllocationSkipsTheLockBytePage) {
  TempDir dir;
  const std::string path = dir.file("big.db");
  const std::uint32_t page_size = 65536;
  const PageNumber lock_page = sqlite_format::lock_byte_page(page_size);
  OsVfs vfs;
  auto file = std::move(vfs.open(path, {true, false})).value();
  sqlite_format::DatabaseHeader h = sqlite_format::new_database_header(page_size, 0);
  h.page_count = lock_page - 1;
  std::vector<std::uint8_t> page1(page_size, 0);
  const auto header = sqlite_format::encode_header(h);
  std::copy(header.begin(), header.end(), page1.begin());
  page1[100] = 13;
  ASSERT_TRUE(file->write_at(0, ByteView(page1.data(), page1.size())).ok());
  if (!file->truncate(std::uint64_t{lock_page - 1} * page_size).ok()) {
    GTEST_SKIP() << "cannot make a 1 GiB file here";
  }
  auto pager = std::move(Pager::open(*file)).value();
  EXPECT_EQ(pager->allocate().value(), lock_page + 1);
  EXPECT_EQ(pager->page_count(), lock_page + 1);
  pager->discard();
}

// Tables with indexes are written (M3-8b); a file with an index sqlite-mt
// cannot maintain (here an expression index) is read-only, as are files in
// other encodings; unknown tables are not written.
TEST(BtreeWriteTest, WhatMayNotBeWrittenIsRefused) {
  TempDir dir;
  const std::string indexed = dir.file("indexed.db");
  {
    OracleDb db(indexed);
    db.exec("CREATE TABLE t(a INTEGER PRIMARY KEY, b TEXT UNIQUE); CREATE TABLE u(x);");
  }
  {
    Writer w(indexed);
    EXPECT_TRUE(btree::table_is_writable(*w.pager, "t").ok());
    EXPECT_TRUE(btree::table_is_writable(*w.pager, "u").ok());
    EXPECT_EQ(btree::table_is_writable(*w.pager, "nope").code(), StatusCode::kNotFound);
  }
  {
    OracleDb db(indexed);
    db.exec("CREATE INDEX t_e ON t(b || 'x');");
  }
  {
    Writer w(indexed);
    EXPECT_EQ(btree::table_is_writable(*w.pager, "t").code(), StatusCode::kUnsupported);
    EXPECT_EQ(btree::table_is_writable(*w.pager, "u").code(), StatusCode::kUnsupported);
  }
  const std::string utf16 = dir.file("utf16.db");
  {
    OracleDb db(utf16);
    db.exec("PRAGMA encoding='UTF-16le'; CREATE TABLE u(x);");
  }
  Writer w(utf16);
  EXPECT_EQ(btree::table_is_writable(*w.pager, "u").code(), StatusCode::kUnsupported);
  EXPECT_EQ(w.pager->allocate().status().code(), StatusCode::kUnsupported);
  EXPECT_EQ(w.pager->modify(1).status().code(), StatusCode::kUnsupported);
}

}  // namespace
}  // namespace sqlite_mt
