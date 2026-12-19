#include "format/compare.h"

#include <algorithm>
#include <cmath>
#include <cstring>

namespace sqlite_mt {
namespace sqlite_format {
namespace {

int sign(int v) noexcept { return (v > 0) - (v < 0); }

int compare_bytes(const char* a, std::size_t na, const char* b, std::size_t nb) noexcept {
  const std::size_t n = std::min(na, nb);
  const int r = n == 0 ? 0 : std::memcmp(a, b, n);
  if (r != 0) return sign(r);
  return (na > nb) - (na < nb);
}

unsigned char fold(unsigned char c) noexcept {
  return (c >= 'A' && c <= 'Z') ? static_cast<unsigned char>(c - 'A' + 'a') : c;
}

// SQLite's sqlite3IntFloatCompare: an integer against a real, exactly.
int compare_int_real(std::int64_t i, double r) noexcept {
  if (std::isnan(r)) return 1;  // SQLite treats NaN as NULL, below every integer
  if (r < -9223372036854775808.0) return 1;
  if (r >= 9223372036854775808.0) return -1;
  const std::int64_t y = static_cast<std::int64_t>(r);
  if (i < y) return -1;
  if (i > y) return 1;
  const double s = static_cast<double>(i);
  return (s > r) - (s < r);
}

int type_class(const Value& v) noexcept {
  switch (v.type) {
    case Value::Type::kNull: return 0;
    case Value::Type::kInteger:
    case Value::Type::kReal: return 1;
    case Value::Type::kText: return 2;
    case Value::Type::kBlob: return 3;
  }
  return 0;
}

}  // namespace

bool collation_from_name(const std::string& name, Collation* out) {
  std::string upper;
  for (const char c : name) upper += static_cast<char>(fold(static_cast<unsigned char>(c)));
  if (upper == "binary") {
    *out = Collation::kBinary;
  } else if (upper == "nocase") {
    *out = Collation::kNocase;
  } else if (upper == "rtrim") {
    *out = Collation::kRtrim;
  } else {
    return false;
  }
  return true;
}

int compare_text(Collation collation, const std::string& a, const std::string& b) noexcept {
  switch (collation) {
    case Collation::kBinary:
      return compare_bytes(a.data(), a.size(), b.data(), b.size());
    case Collation::kNocase: {
      // As sqlite3StrNICmp, which also stops at a NUL in the left string.
      const std::size_t n = std::min(a.size(), b.size());
      for (std::size_t i = 0; i < n; ++i) {
        const int d = fold(static_cast<unsigned char>(a[i])) - fold(static_cast<unsigned char>(b[i]));
        if (d != 0 || a[i] == '\0') {
          if (d != 0) return sign(d);
          break;  // both NUL here: the lengths decide
        }
      }
      return (a.size() > b.size()) - (a.size() < b.size());
    }
    case Collation::kRtrim: {
      std::size_t na = a.size();
      std::size_t nb = b.size();
      while (na > 0 && a[na - 1] == ' ') --na;
      while (nb > 0 && b[nb - 1] == ' ') --nb;
      return compare_bytes(a.data(), na, b.data(), nb);
    }
  }
  return 0;
}

int compare_values(const Value& a, const Value& b, Collation collation) noexcept {
  const int ca = type_class(a);
  const int cb = type_class(b);
  if (ca != cb) return ca < cb ? -1 : 1;
  switch (ca) {
    case 0:
      return 0;
    case 1:
      if (a.type == Value::Type::kInteger && b.type == Value::Type::kInteger) {
        return (a.integer > b.integer) - (a.integer < b.integer);
      }
      if (a.type == Value::Type::kReal && b.type == Value::Type::kReal) {
        return (a.real > b.real) - (a.real < b.real);
      }
      if (a.type == Value::Type::kInteger) return compare_int_real(a.integer, b.real);
      return -compare_int_real(b.integer, a.real);
    case 2:
      return compare_text(collation, a.bytes, b.bytes);
    default:
      return compare_bytes(a.bytes.data(), a.bytes.size(), b.bytes.data(), b.bytes.size());
  }
}

int compare_keys(const std::vector<Value>& a, const std::vector<Value>& b,
                 const std::vector<KeyColumn>& columns) noexcept {
  const std::size_t n = std::min(a.size(), b.size());
  for (std::size_t i = 0; i < n; ++i) {
    const KeyColumn column = i < columns.size() ? columns[i] : KeyColumn{};
    int r = compare_values(a[i], b[i], column.collation);
    if (column.descending) r = -r;
    if (r != 0) return r;
  }
  return (a.size() > b.size()) - (a.size() < b.size());
}

}  // namespace sqlite_format
}  // namespace sqlite_mt
