// SQLite's value and key order (roadmap M3-8b; spec §5; FR-FMT-06), checked
// against ORDER BY in the pinned SQLite for every built-in collation.

#include "format/compare.h"

#include "support/sqlite_oracle.h"

#include <gtest/gtest.h>

#include <algorithm>
#include <cstdint>
#include <limits>
#include <string>
#include <vector>

namespace sqlite_mt {
namespace {

using namespace sqlite_format;

struct Sample {
  Value value;
  std::string literal;  // the same value in SQL
};

std::vector<Sample> samples() {
  const auto i = [](std::int64_t v) { return Sample{Value::of_integer(v), std::to_string(v)}; };
  return {
      {Value::null(), "NULL"},
      i(0), i(1), i(-1), i(2), i(9007199254740993LL), i(std::numeric_limits<std::int64_t>::max()),
      i(std::numeric_limits<std::int64_t>::min()),
      {Value::of_real(1.0), "1.0"},
      {Value::of_real(1.5), "1.5"},
      {Value::of_real(-0.5), "-0.5"},
      {Value::of_real(9007199254740992.0), "9007199254740992.0"},
      {Value::of_real(9223372036854775808.0), "9223372036854775808.0"},
      {Value::of_real(-9223372036854775808.0), "-9223372036854775808.0"},
      {Value::of_real(1e300), "1e300"},
      {Value::of_text(""), "''"},
      {Value::of_text("a"), "'a'"},
      {Value::of_text("A"), "'A'"},
      {Value::of_text("a "), "'a '"},
      {Value::of_text("a  "), "'a  '"},
      {Value::of_text("ab"), "'ab'"},
      {Value::of_text("AB"), "'AB'"},
      {Value::of_text("b"), "'b'"},
      {Value::of_text("Z"), "'Z'"},
      {Value::of_text("_"), "'_'"},
      {Value::of_text("\xc3\xa9"), "'\xc3\xa9'"},  // é: NOCASE leaves non-ASCII alone
      {Value::of_text("\xc3\x89"), "'\xc3\x89'"},  // É
      {Value::of_text(" a"), "' a'"},
      // NOCASE stops at a NUL in the left string (sqlite3StrNICmp).
      {Value::of_text(std::string("a\0y", 3)), "CAST(x'610079' AS TEXT)"},
      {Value::of_text(std::string("a\0x", 3)), "CAST(x'610078' AS TEXT)"},
      {Value::of_text(std::string("A\0", 2)), "CAST(x'4100' AS TEXT)"},
      {Value::of_blob(""), "x''"},
      {Value::of_blob(std::string("\x00", 1)), "x'00'"},
      {Value::of_blob("a"), "x'61'"},
      {Value::of_blob("\xff"), "x'ff'"},
  };
}

// For each collation, SQLite's ORDER BY v COLLATE c, rowid gives the same
// order as compare_values with the rowid as tie-breaker.
TEST(CompareTest, ValuesSortAsSqliteSortsThem) {
  const std::vector<Sample> all = samples();
  test_support::TempDir dir;
  test_support::OracleDb db(dir.file("order.db"));
  db.exec("CREATE TABLE t(v)");  // no affinity: values stay as given
  for (std::size_t i = 0; i < all.size(); ++i) {
    db.exec("INSERT INTO t(rowid, v) VALUES (" + std::to_string(i + 1) + ", " + all[i].literal + ")");
  }
  for (const auto& c : {std::make_pair(Collation::kBinary, "BINARY"),
                        std::make_pair(Collation::kNocase, "NOCASE"),
                        std::make_pair(Collation::kRtrim, "RTRIM")}) {
    SCOPED_TRACE(c.second);
    std::vector<std::size_t> expected;
    for (const auto& row :
         db.query(std::string("SELECT rowid FROM t ORDER BY v COLLATE ") + c.second + ", rowid")) {
      expected.push_back(std::stoul(row[0]) - 1);
    }
    std::vector<std::size_t> ours(all.size());
    for (std::size_t i = 0; i < ours.size(); ++i) ours[i] = i;
    std::stable_sort(ours.begin(), ours.end(), [&](std::size_t a, std::size_t b) {
      return compare_values(all[a].value, all[b].value, c.first) < 0;
    });
    EXPECT_EQ(ours, expected);
  }
}

// SQLite cannot store a NaN (it becomes NULL), and orders one as NULL:
// below every integer (sqlite3IntFloatCompare).
TEST(CompareTest, NanSortsBelowIntegersAsSqliteDoes) {
  const Value nan = Value::of_real(std::numeric_limits<double>::quiet_NaN());
  EXPECT_GT(compare_values(Value::of_integer(0), nan, Collation::kBinary), 0);
  EXPECT_LT(compare_values(nan, Value::of_integer(std::numeric_limits<std::int64_t>::min()), Collation::kBinary), 0);
}

TEST(CompareTest, CollationsByName) {
  Collation c = Collation::kBinary;
  EXPECT_TRUE(collation_from_name("NoCase", &c));
  EXPECT_EQ(c, Collation::kNocase);
  EXPECT_TRUE(collation_from_name("rtrim", &c));
  EXPECT_EQ(c, Collation::kRtrim);
  EXPECT_TRUE(collation_from_name("BINARY", &c));
  EXPECT_EQ(c, Collation::kBinary);
  EXPECT_FALSE(collation_from_name("icu", &c));
}

TEST(CompareTest, KeysCompareColumnByColumnWithDescAndTheRowidLast) {
  const std::vector<KeyColumn> columns = {{Collation::kNocase, false}, {Collation::kBinary, true}};
  const auto key = [](const std::string& a, std::int64_t b, std::int64_t rowid) {
    return std::vector<Value>{Value::of_text(a), Value::of_integer(b), Value::of_integer(rowid)};
  };
  EXPECT_LT(compare_keys(key("a", 1, 1), key("B", 1, 1), columns), 0);   // NOCASE
  EXPECT_EQ(compare_keys(key("a", 1, 1), key("A", 1, 1), columns), 0);
  EXPECT_GT(compare_keys(key("a", 1, 1), key("a", 2, 1), columns), 0);   // DESC
  EXPECT_LT(compare_keys(key("a", 1, 1), key("a", 1, 2), columns), 0);   // rowid ascending
  EXPECT_LT(compare_keys({Value::of_text("a")}, key("a", 1, 1), columns), 0);  // prefix first
}

}  // namespace
}  // namespace sqlite_mt
