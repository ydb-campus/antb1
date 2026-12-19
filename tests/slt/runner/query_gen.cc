#include "query_gen.h"

#include <algorithm>
#include <array>
#include <charconv>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <exception>
#include <expected>
#include <format>
#include <limits>
#include <memory>
#include <numeric>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <system_error>
#include <utility>
#include <vector>

#include <arrow/api.h>
#include <arrow/io/file.h>
#include <parquet/arrow/reader.h>
#include <parquet/exception.h>
#include <parquet/file_reader.h>
#include <parquet/metadata.h>

#include "antb1/common/int128.h"
#include "antb1/common/narrow.h"
#include "antb1/plan/catalog.h"

#include "canonical.h"
#include "supported_features.h"
#include "tables.h"

namespace antb1::slt {
namespace {

// ---- random numbers: splitmix64 (the same generator as tools/fixturegen) ----

constexpr uint64_t kGamma = 0x9E3779B97F4A7C15ULL;

constexpr uint64_t Mix(uint64_t z) {
  z = (z ^ (z >> 30U)) * 0xBF58476D1CE4E5B9ULL;
  z = (z ^ (z >> 27U)) * 0x94D049BB133111EBULL;
  return z ^ (z >> 31U);
}

class Rng {
 public:
  explicit Rng(uint64_t seed) : state_(seed) {}

  uint64_t Next() {
    state_ += kGamma;
    return Mix(state_);
  }
  std::size_t Below(std::size_t n) {
    if (n == 0) {
      return 0;
    }
    const std::size_t r = Next() % n;  // uint64_t and size_t: both 64 bits on every target
    return r;
  }
  bool Percent(unsigned percent) { return Next() % 100U < percent; }
  template <class T>
  const T& Pick(const std::vector<T>& values) {
    return values[Below(values.size())];
  }
  template <class T, std::size_t N>
  const T& Pick(const std::array<T, N>& values) {
    return values[Below(N)];
  }

 private:
  uint64_t state_;
};

// ---- tables ----

constexpr std::size_t kMaxSamples = 12;
constexpr std::size_t kSampleProbes = 32;
constexpr std::size_t kMaxSampleBytes = 40;

std::string ParquetError(const std::string& path, const std::exception& e) {
  return std::format("cannot read Parquet file '{}': {}", path, e.what());
}

std::expected<int64_t, std::string> CountRows(const std::string& path) {
  try {
    return parquet::ParquetFileReader::OpenFile(path)->metadata()->num_rows();
  } catch (const std::exception& e) {
    return std::unexpected(ParquetError(path, e));
  }
}

std::expected<std::shared_ptr<arrow::Table>, std::string> ReadFile(const std::string& path) {
  try {
    auto input = arrow::io::ReadableFile::Open(path);
    if (!input.ok()) {
      return std::unexpected(input.status().ToString());
    }
    auto reader = parquet::arrow::OpenFile(*input, arrow::default_memory_pool());
    if (!reader.ok()) {
      return std::unexpected(reader.status().ToString());
    }
    auto table = (*reader)->ReadTable();
    if (!table.ok()) {
      return std::unexpected(table.status().ToString());
    }
    return (*table)->CombineChunks().ValueOr(*table);
  } catch (const std::exception& e) {
    return std::unexpected(ParquetError(path, e));
  }
}

std::optional<GenColumn> ColumnOf(const arrow::Field& field, bool clickbench) {
  GenColumn c;
  c.name = field.name();
  auto integer = [&c](int64_t lo, int64_t hi) {
    c.kind = ValueKind::kInteger;
    c.min = lo;
    c.max = hi;
  };
  switch (field.type()->id()) {
    case arrow::Type::INT8:
      integer(std::numeric_limits<int8_t>::min(), std::numeric_limits<int8_t>::max());
      break;
    case arrow::Type::UINT8:
      integer(0, std::numeric_limits<uint8_t>::max());
      break;
    case arrow::Type::INT16:
      integer(std::numeric_limits<int16_t>::min(), std::numeric_limits<int16_t>::max());
      break;
    case arrow::Type::UINT16:
      integer(0, std::numeric_limits<uint16_t>::max());
      break;
    case arrow::Type::INT32:
      integer(std::numeric_limits<int32_t>::min(), std::numeric_limits<int32_t>::max());
      break;
    case arrow::Type::UINT32:
      integer(0, std::numeric_limits<uint32_t>::max());
      break;
    case arrow::Type::INT64:
      integer(std::numeric_limits<int64_t>::min(), std::numeric_limits<int64_t>::max());
      break;
    case arrow::Type::DOUBLE:
      c.kind = ValueKind::kDouble;
      break;
    case arrow::Type::BINARY:
    case arrow::Type::STRING:
      c.kind = ValueKind::kVarchar;
      break;
    case arrow::Type::DATE32:
      c.kind = ValueKind::kDate;
      break;
    case arrow::Type::DECIMAL128: {
      const auto& decimal = static_cast<const arrow::Decimal128Type&>(*field.type());
      c.kind = ValueKind::kDecimal;
      c.precision = decimal.precision();
      c.scale = decimal.scale();
      break;
    }
    // A FLOAT column's results are DOUBLE on antb1 but FLOAT on DuckDB: divergence D11 in
    // docs/sql-subset.md. (WHERE compares alike; tests/slt/cases/where/float.slt covers it.)
    case arrow::Type::FLOAT:
    default:
      return std::nullopt;  // a type neither engine reads the same way: never referenced
  }
  // tables.txt `clickbench`: EventDate (days since 1970-01-01) reads as DATE on both engines.
  if (clickbench && plan::AsciiLower(c.name) == "eventdate" && c.kind == ValueKind::kInteger) {
    c.kind = ValueKind::kDate;
    c.via_override = true;
  }
  return c;
}

std::optional<int64_t> IntegerAt(const arrow::Array& a, int64_t row) {
  switch (a.type_id()) {
    case arrow::Type::INT8:
      return static_cast<const arrow::Int8Array&>(a).Value(row);
    case arrow::Type::UINT8:
      return static_cast<const arrow::UInt8Array&>(a).Value(row);
    case arrow::Type::INT16:
      return static_cast<const arrow::Int16Array&>(a).Value(row);
    case arrow::Type::UINT16:
      return static_cast<const arrow::UInt16Array&>(a).Value(row);
    case arrow::Type::INT32:
      return static_cast<const arrow::Int32Array&>(a).Value(row);
    case arrow::Type::UINT32:
      return static_cast<const arrow::UInt32Array&>(a).Value(row);
    case arrow::Type::INT64:
      return static_cast<const arrow::Int64Array&>(a).Value(row);
    case arrow::Type::DATE32:
      return static_cast<const arrow::Date32Array&>(a).Value(row);
    default:
      return std::nullopt;
  }
}

// The shortest round-trip text of a double in fixed notation ("0.5", "-9007199254740992").
std::string FixedDouble(double value) {
  std::array<char, 512> buf{};
  const auto [end, ec] =
      std::to_chars(buf.data(), buf.data() + buf.size(), value, std::chars_format::fixed);
  return ec == std::errc{} ? std::string(buf.data(), end) : std::string("0");
}

// An unscaled DECIMAL value ("-1234") as a literal of `scale` fraction digits ("-12.34", "0.05"):
// always with a digit before the point, which every SQL dialect reads.
std::string DecimalLiteralText(std::string unscaled, int scale) {
  const bool negative = unscaled.starts_with('-');
  if (negative) {
    unscaled.erase(0, 1);
  }
  const auto digits = static_cast<std::size_t>(scale);
  if (unscaled.size() <= digits) {
    unscaled.insert(0, digits + 1 - unscaled.size(), '0');
  }
  if (digits > 0) {
    unscaled.insert(unscaled.size() - digits, ".");
  }
  return negative ? "-" + unscaled : unscaled;
}

std::optional<std::string> SampleAt(const arrow::Array& a, int64_t row, const GenColumn& c) {
  if (a.IsNull(row)) {
    return std::nullopt;
  }
  switch (c.kind) {
    case ValueKind::kInteger: {
      const auto v = IntegerAt(a, row);
      return v.has_value() ? std::optional(std::to_string(*v)) : std::nullopt;
    }
    case ValueKind::kDate: {
      const auto v = IntegerAt(a, row);
      return v.has_value() ? std::optional(CanonicalDate(static_cast<int32_t>(*v))) : std::nullopt;
    }
    case ValueKind::kDouble: {
      const double v = static_cast<const arrow::DoubleArray&>(a).Value(row);
      return std::isfinite(v) ? std::optional(FixedDouble(v)) : std::nullopt;
    }
    case ValueKind::kDecimal: {
      const arrow::Decimal128 v(static_cast<const arrow::Decimal128Array&>(a).GetValue(row));
      return DecimalLiteralText(v.ToIntegerString(), c.scale);
    }
    case ValueKind::kVarchar: {
      std::string v(static_cast<const arrow::BinaryArray&>(a).GetView(row));
      // Only text that reads the same as an slt cell: valid UTF-8, no control characters, no
      // edge spaces; both engines then parse the literal to the same bytes.
      if (v.empty() || v.size() > kMaxSampleBytes || SltCell(v) != v) {
        return std::nullopt;
      }
      return v;
    }
  }
  return std::nullopt;
}

void AddSamples(GenColumn& c, const arrow::Array& a) {
  const int64_t rows = a.length();
  const int64_t stride = std::max<int64_t>(1, rows / static_cast<int64_t>(kSampleProbes));
  for (int64_t row = 0; row < rows && c.samples.size() < kMaxSamples; row += stride) {
    auto v = SampleAt(a, row, c);
    if (v.has_value() && !std::ranges::contains(c.samples, *v)) {
      c.samples.push_back(std::move(*v));
    }
  }
}

// Widens the column's data range by the non-NULL values of `a` (an integer array).
void AddRange(GenColumn& c, const arrow::Array& a) {
  const auto add = [&c](int64_t v) {
    c.data_min = std::min(c.data_min.value_or(v), v);
    c.data_max = std::max(c.data_max.value_or(v), v);
  };
  const auto each = [&]<class ArrayType> {
    const auto& values = static_cast<const ArrayType&>(a);
    for (int64_t i = 0; i < values.length(); ++i) {
      if (values.IsValid(i)) {
        add(static_cast<int64_t>(values.Value(i)));
      }
    }
  };
  switch (a.type_id()) {
    case arrow::Type::INT8:
      each.template operator()<arrow::Int8Array>();
      break;
    case arrow::Type::UINT8:
      each.template operator()<arrow::UInt8Array>();
      break;
    case arrow::Type::INT16:
      each.template operator()<arrow::Int16Array>();
      break;
    case arrow::Type::UINT16:
      each.template operator()<arrow::UInt16Array>();
      break;
    case arrow::Type::INT32:
      each.template operator()<arrow::Int32Array>();
      break;
    case arrow::Type::UINT32:
      each.template operator()<arrow::UInt32Array>();
      break;
    case arrow::Type::INT64:
      each.template operator()<arrow::Int64Array>();
      break;
    case arrow::Type::DECIMAL128: {
      const auto& values = static_cast<const arrow::Decimal128Array&>(a);
      for (int64_t i = 0; i < values.length(); ++i) {
        if (values.IsValid(i)) {
          const arrow::Decimal128 v(values.GetValue(i));
          const auto bits =
              (static_cast<UInt128>(static_cast<uint64_t>(v.high_bits())) << 64U) | v.low_bits();
          const auto value = static_cast<Int128>(bits);
          // A file may hold the 128-bit minimum, beyond any width: the largest Int128 stands in,
          // which no SUM or arithmetic bound accepts.
          Int128 magnitude = value;
          if (value < 0 && __builtin_sub_overflow(Int128{0}, value, &magnitude)) {
            magnitude = kInt128Max;
          }
          c.abs_max = std::max(c.abs_max.value_or(0), magnitude);
        }
      }
      break;
    }
    default:
      break;
  }
}

// ---- key statistics of refs ----

void AppendUint64(std::string& out, uint64_t v) {
  for (unsigned shift = 0; shift < 64; shift += 8) {
    out.push_back(static_cast<char>((v >> shift) & 0xFFU));
  }
}

// Appends the bytes of the key value at `row` of `a`; false for NULL. An integer or a DATE is 8
// bytes, a DECIMAL its 16, a string its length (8 bytes) and its bytes: one encoding per column
// type, so equal keys of a column have equal bytes and a key of several columns stays unambiguous.
bool AppendKeyBytes(const arrow::Array& a, int64_t row, std::string& out) {
  if (a.IsNull(row)) {
    return false;
  }
  if (const std::optional<int64_t> v = IntegerAt(a, row)) {
    AppendUint64(out, static_cast<uint64_t>(*v));
    return true;
  }
  switch (a.type_id()) {
    case arrow::Type::DECIMAL128: {
      const arrow::Decimal128 v(static_cast<const arrow::Decimal128Array&>(a).GetValue(row));
      AppendUint64(out, static_cast<uint64_t>(v.high_bits()));
      AppendUint64(out, v.low_bits());
      return true;
    }
    case arrow::Type::BINARY:
    case arrow::Type::STRING: {
      const std::string_view v = static_cast<const arrow::BinaryArray&>(a).GetView(row);
      AppendUint64(out, v.size());
      out.append(v);
      return true;
    }
    default:
      return false;  // not a key kind: LoadGenTables collects none
  }
}

// The keys of some columns of one table (LoadGenTables), collected file by file.
struct KeyCollector {
  std::vector<int> fields;        // the key's columns: their fields in the files
  bool usable = true;             // every column is a GenColumn of a key kind
  std::vector<std::string> keys;  // the bytes of every non-NULL key so far
};

// Adds the keys of every row of `file` whose key columns are all non-NULL. A column's chunks are
// walked in turn, so the columns may be chunked differently.
void AddKeys(const arrow::Table& file, KeyCollector& k) {
  const auto rows = static_cast<std::size_t>(file.num_rows());
  std::vector<std::string> parts(rows);
  std::vector<std::uint8_t> valid(rows, 1);
  for (const int field : k.fields) {
    if (field >= file.num_columns()) {
      return;  // (all files have the first one's schema)
    }
    std::size_t row = 0;
    for (const auto& chunk : file.column(field)->chunks()) {
      for (int64_t i = 0; i < chunk->length() && row < rows; ++i, ++row) {
        if (valid[row] != 0 && !AppendKeyBytes(*chunk, i, parts[row])) {
          valid[row] = 0;
        }
      }
    }
  }
  for (std::size_t row = 0; row < rows; ++row) {
    if (valid[row] != 0) {
      k.keys.push_back(std::move(parts[row]));
    }
  }
}

// Counts the keys: sorted, so equal keys form runs (no unordered container, deterministic).
GenKeyStats StatsOf(std::vector<std::string> keys) {
  std::ranges::sort(keys);
  GenKeyStats stats;
  stats.non_null = std::ssize(keys);
  for (std::size_t begin = 0; begin < keys.size();) {
    std::size_t end = begin + 1;
    while (end < keys.size() && keys[end] == keys[begin]) {
      ++end;
    }
    ++stats.distinct;
    stats.max_multiplicity = std::max(stats.max_multiplicity, static_cast<int64_t>(end - begin));
    begin = end;
  }
  return stats;
}

bool SameName(std::string_view a, std::string_view b) {
  return plan::AsciiLower(a) == plan::AsciiLower(b);
}

int64_t SaturatingProduct(int64_t a, int64_t b) {
  int64_t product = 0;
  return __builtin_mul_overflow(a, b, &product) ? std::numeric_limits<int64_t>::max() : product;
}

int64_t SaturatingSum(int64_t a, int64_t b) {
  int64_t sum = 0;
  return __builtin_add_overflow(a, b, &sum) ? std::numeric_limits<int64_t>::max() : sum;
}

// 10^n - 1, the largest unscaled value of n digits (n <= 38).
Int128 MaxOfDigits(int digits) {
  Int128 power = 1;
  for (int i = 0; i < digits; ++i) {
    power *= 10;
  }
  return power - 1;
}

// A literal operand of DECIMAL arithmetic as DuckDB types it: an INTEGER counts as DECIMAL(10,0), a
// decimal literal is DECIMAL(digits, fraction digits) (ADR 0021 rules 3 and 4).
struct LiteralOperand {
  std::string text;
  int width = 0;
  int scale = 0;
  Int128 unscaled = 0;

  static LiteralOperand Integer(int64_t k) {
    return {.text = std::to_string(k), .width = 10, .scale = 0, .unscaled = k};
  }
};

// DECIMAL's largest width.
constexpr int kMaxDecimalDigits = 38;

// A DECIMAL or integer column as the DECIMAL(width, scale) DuckDB counts it as in a comparison: an
// integer by its type, SMALLINT and USMALLINT (5,0), INTEGER (10,0), BIGINT (19,0) (ADR 0021 rule
// 4).
std::pair<int, int> DecimalShape(const GenColumn& c) {
  if (c.kind == ValueKind::kDecimal) {
    return {c.precision, c.scale};
  }
  if (c.min >= -32'768 && c.max <= 65'535) {
    return {5, 0};
  }
  if (c.min >= std::numeric_limits<int32_t>::min() &&
      c.max <= std::numeric_limits<int32_t>::max()) {
    return {10, 0};
  }
  return {19, 0};
}

// The digits of DuckDB's common type of two DECIMAL or integer columns before its 38-digit cap
// (ADR 0021 rule 10): the larger integer digits plus the larger scale.
int CommonDigits(const GenColumn& a, const GenColumn& b) {
  const auto [pa, sa] = DecimalShape(a);
  const auto [pb, sb] = DecimalShape(b);
  return std::max(pa - sa, pb - sb) + std::max(sa, sb);
}

// Whether SUM of a DECIMAL column over every row stays within DECIMAL(38,s): an overflow fails
// antb1, while DuckDB returns up to 39 digits (a divergence).
bool Summable(const GenColumn& c, int64_t rows) {
  if (c.kind != ValueKind::kDecimal) {
    return false;
  }
  const Int128 bound = c.abs_max.value_or(0);
  return bound == 0 || bound <= MaxOfDigits(38) / std::max<int64_t>(rows, 1);
}

// A value of a DECIMAL CASE as DuckDB's fold counts it (ADR 0021 rule 10): DECIMAL(width, scale),
// or an integer by its type's digits (every value meets a DECIMAL there, so an integer literal is
// an INTEGER), with the largest magnitude of its unscaled values.
struct CaseValue {
  const GenColumn* column = nullptr;  // else `literal`
  std::string literal;                // the text, after a minus when `negative`
  bool negative = false;
  int width = 0;
  int scale = 0;
  bool integer = false;
  Int128 abs_max = 0;
};

// DuckDB's type of DECIMAL CASE values in fold order (the ELSE value first, then the THEN values;
// the first THEN value is a DECIMAL): with e the larger number of integer digits and s the larger
// scale, DECIMAL(e + s, s), or DECIMAL(38, 38 - e) beyond 38 digits; an integer keeps the DECIMAL's
// scale, its width capped at 38.
std::pair<int, int> CaseFold(const std::vector<const CaseValue*>& order) {
  int width = order.front()->width;
  int scale = order.front()->scale;
  bool integer = order.front()->integer;
  for (std::size_t i = 1; i < order.size(); ++i) {
    const CaseValue& v = *order[i];
    if (integer || v.integer) {
      const int digits = integer ? width : v.width;  // the integer's
      const int p = integer ? v.width : width;       // the DECIMAL's
      const int s = integer ? v.scale : scale;
      width = digits <= p - s ? p : std::min(kMaxDecimalDigits, digits + s);
      scale = s;
      integer = integer && v.integer;
      continue;
    }
    const int digits = std::max(width - scale, v.width - v.scale);
    scale = std::max(scale, v.scale);
    if (digits + scale > kMaxDecimalDigits) {
      scale = kMaxDecimalDigits - digits;
    }
    width = digits + scale;
  }
  return {width, scale};
}

// The largest magnitude of a CASE value's unscaled values at `scale`: rescaled, rounded up where
// the scale shrinks; std::nullopt beyond 128 bits.
std::optional<Int128> ScaledMax(const CaseValue& v, int scale) {
  if (scale < v.scale) {
    return (v.abs_max / (MaxOfDigits(v.scale - scale) + 1)) + 1;
  }
  Int128 scaled = 0;
  if (__builtin_mul_overflow(v.abs_max, MaxOfDigits(scale - v.scale) + 1, &scaled)) {
    return std::nullopt;
  }
  return scaled;
}

// ---- query building ----

enum class Shape : std::uint8_t { kAggregates, kColumns, kStar };
enum class Agg : std::uint8_t { kCountStar, kCount, kSum, kAvg, kMin, kMax, kCountDistinct };

// Row count above which SELECT * gets a LIMIT (keeps results small).
constexpr int64_t kStarMaxRows = 50;

Feature TypeFeature(ValueKind kind) {
  switch (kind) {
    case ValueKind::kInteger:
      return Feature::kIntegerColumns;
    case ValueKind::kDouble:
      return Feature::kDoubleColumns;
    case ValueKind::kVarchar:
      return Feature::kVarcharColumns;
    case ValueKind::kDate:
      return Feature::kDateColumns;
    case ValueKind::kDecimal:
      return Feature::kDecimalColumns;
  }
  return Feature::kIntegerColumns;
}

Feature AggFeature(Agg agg) {
  switch (agg) {
    case Agg::kCountStar:
      return Feature::kCountStar;
    case Agg::kCount:
      return Feature::kCountColumn;
    case Agg::kSum:
      return Feature::kSum;
    case Agg::kAvg:
      return Feature::kAvg;
    case Agg::kMin:
      return Feature::kMin;
    case Agg::kMax:
      return Feature::kMax;
    case Agg::kCountDistinct:
      return Feature::kCountDistinct;
  }
  return Feature::kCountStar;
}

std::string_view AggName(Agg agg) {
  switch (agg) {
    case Agg::kCountStar:
    case Agg::kCount:
    case Agg::kCountDistinct:
      return "COUNT";
    case Agg::kSum:
      return "SUM";
    case Agg::kAvg:
      return "AVG";
    case Agg::kMin:
      return "MIN";
    case Agg::kMax:
      return "MAX";
  }
  return "COUNT";
}

bool IsNumeric(ValueKind kind) { return kind == ValueKind::kInteger || kind == ValueKind::kDouble; }

std::string SqlString(std::string_view s) {
  std::string out = "'";
  for (const char c : s) {
    out += c;
    if (c == '\'') {
      out += '\'';
    }
  }
  return out + "'";
}

std::string QuoteIdentifier(std::string_view s) {
  std::string out = "\"";
  for (const char c : s) {
    out += c;
    if (c == '"') {
      out += '"';
    }
  }
  return out + "\"";
}

// W2 has its own stream. Declining a window leaves every existing query and feature draw
// untouched. These standalone cases use bounded fixture tables and never truncate an unordered
// answer. Raw rows, grouped output, computed keys and multiple specifications are independent
// choices; the ordinary generator continues to cover joins and the rest of the grammar.
std::optional<GeneratedQuery> WindowQuery(const std::vector<GenTable>& tables, FeatureSet allowed,
                                          Rng& rng) {
  const FeatureSet required = {Feature::kWindowWholePartition, Feature::kTableName,
                               Feature::kQuotedIdentifier, Feature::kCountStar};
  if (!allowed.Contains(required) || !rng.Percent(3)) {
    return std::nullopt;
  }
  const auto& table = rng.Pick(tables);
  if (table.rows > 10000 || table.columns.empty()) {
    return std::nullopt;
  }
  const auto& key = rng.Pick(table.columns);
  const auto& arg = rng.Pick(table.columns);
  const auto feature = [](ValueKind kind) {
    switch (kind) {
      case ValueKind::kInteger:
        return Feature::kIntegerColumns;
      case ValueKind::kDouble:
        return Feature::kDoubleColumns;
      case ValueKind::kVarchar:
        return Feature::kVarcharColumns;
      case ValueKind::kDate:
        return Feature::kDateColumns;
      case ValueKind::kDecimal:
        return Feature::kDecimalColumns;
    }
    return Feature::kIntegerColumns;
  };
  GeneratedQuery q{.table = table.name,
                   .row_bound = table.rows,
                   .features = required,
                   .sort = SortMode::kRowSort};
  const bool grouped = allowed.Has(Feature::kGroupBy) && rng.Percent(35);
  const bool partitioned = grouped || rng.Percent(70);
  std::string partition;
  std::string key_sql = QuoteIdentifier(key.name);
  if (partitioned) {
    if (!allowed.Has(Feature::kColumns) || !allowed.Has(feature(key.kind))) {
      return std::nullopt;
    }
    q.features.Add({Feature::kColumns, feature(key.kind)});
    if (key.kind == ValueKind::kInteger &&
        allowed.Contains({Feature::kArithmetic, Feature::kIntegerLiteral}) && rng.Percent(35)) {
      key_sql += " % 3";
      q.features.Add({Feature::kArithmetic, Feature::kIntegerLiteral});
    }
    partition = "PARTITION BY " + key_sql;
  }
  std::string value = "COUNT(*)";
  if (!grouped && allowed.Has(Feature::kColumns) && allowed.Has(feature(arg.kind)) &&
      rng.Percent(80)) {
    std::vector<std::pair<std::string, Feature>> functions;
    for (const auto& f : std::vector<std::pair<std::string, Feature>>{
             {"COUNT", Feature::kCountColumn}, {"MIN", Feature::kMin}, {"MAX", Feature::kMax}}) {
      functions.push_back(f);
    }
    // Every integer sum of <= 10,000 storage-width values fits HUGEINT. Avoid unbounded DOUBLE
    // and decimal sums here; the independent SLTs exercise their overflow and NaN behavior.
    if (arg.kind == ValueKind::kInteger) {
      for (const auto& f :
           std::vector<std::pair<std::string, Feature>>{{"SUM", Feature::kSum},
                                                        {"AVG", Feature::kAvg},
                                                        {"VAR_POP", Feature::kVariance},
                                                        {"STDDEV_SAMP", Feature::kVariance}}) {
        functions.push_back(f);
      }
    }
    if (!functions.empty()) {
      const auto& f = rng.Pick(functions);
      if (allowed.Has(f.second)) {
        value = f.first + "(" + QuoteIdentifier(arg.name) + ")";
        q.features.Add({f.second, Feature::kColumns, feature(arg.kind)});
      }
    }
  }
  if (grouped && allowed.Has(Feature::kSum)) {
    value = "SUM(COUNT(*))";
    q.features.Add(Feature::kSum);
  }
  q.sql = "SELECT " + value + " OVER (" + partition + ")";
  if (allowed.Has(Feature::kMultipleItems) && rng.Percent(60)) {
    q.sql += ", COUNT(*) OVER ()";
    q.features.Add(Feature::kMultipleItems);
  }
  q.sql += " FROM " + QuoteIdentifier(table.name);
  if (grouped) {
    q.sql += " GROUP BY " + key_sql;
    q.features.Add(Feature::kGroupBy);
  }
  return q;
}

// RANK gives peers the same value, so the comparison can project other columns.
// For ROW_NUMBER project only partition and order keys, which are equal for peers.
// The row-sorted comparison then checks numbering without depending on peer identity.
std::optional<GeneratedQuery> RankingQuery(const std::vector<GenTable>& tables, FeatureSet allowed,
                                           Rng& rng, Feature feature) {
  const FeatureSet required = {feature, Feature::kTableName, Feature::kQuotedIdentifier,
                               Feature::kColumns};
  if (!allowed.Contains(required) || !rng.Percent(3)) {
    return std::nullopt;
  }
  const auto& table = rng.Pick(tables);
  if (table.rows > 10000 || table.columns.empty()) {
    return std::nullopt;
  }
  const auto& key = rng.Pick(table.columns);
  const auto& value = rng.Pick(table.columns);
  if (!allowed.Has(TypeFeature(key.kind)) || !allowed.Has(TypeFeature(value.kind))) {
    return std::nullopt;
  }
  GeneratedQuery q{.table = table.name,
                   .row_bound = table.rows,
                   .features = required,
                   .sort = SortMode::kRowSort};
  q.features.Add({TypeFeature(key.kind), TypeFeature(value.kind)});
  std::string key_sql = QuoteIdentifier(key.name);
  if (key.kind == ValueKind::kInteger &&
      allowed.Contains({Feature::kArithmetic, Feature::kIntegerLiteral}) && rng.Percent(50)) {
    key_sql += " % 3";
    q.features.Add({Feature::kArithmetic, Feature::kIntegerLiteral});
  }
  const bool grouped =
      allowed.Contains({Feature::kGroupBy, Feature::kCountStar}) && rng.Percent(35);
  const std::string order_sql = grouped ? "COUNT(*)" : QuoteIdentifier(value.name);
  std::string specification;
  const bool partitioned = rng.Percent(60);
  if (partitioned) {
    specification = "PARTITION BY " + key_sql + " ";
  }
  const bool ordered = rng.Percent(90);
  if (ordered) {
    specification += "ORDER BY " + order_sql + (rng.Percent(50) ? " DESC" : " ASC");
    if (allowed.Has(Feature::kNullsOrder)) {
      specification += rng.Percent(50) ? " NULLS FIRST" : " NULLS LAST";
      q.features.Add(Feature::kNullsOrder);
    }
  }
  const bool rank = feature == Feature::kWindowRank;
  q.sql = (rank ? "SELECT RANK() OVER (" : "SELECT ROW_NUMBER() OVER (") + specification + ")";
  if (rank && allowed.Has(Feature::kMultipleItems) && rng.Percent(65)) {
    q.sql += ", RANK() OVER (ORDER BY " + key_sql + " DESC), RANK() OVER (" + specification + ")";
    q.features.Add(Feature::kMultipleItems);
  }
  if (!rank && allowed.Has(Feature::kMultipleItems) && (partitioned || ordered)) {
    if (partitioned) {
      q.sql += ", " + key_sql;
    }
    if (ordered) {
      q.sql += ", " + order_sql;
    }
    q.features.Add(Feature::kMultipleItems);
  }
  q.sql += " FROM " + QuoteIdentifier(table.name);
  if (grouped) {
    q.sql += " GROUP BY " + key_sql;
    q.features.Add({Feature::kGroupBy, Feature::kCountStar});
  }
  return q;
}

std::optional<GeneratedQuery> PerBindingSliceQuery(const GenTable& outer, const GenTable& inner,
                                                   const GenColumn& outer_key,
                                                   const GenColumn& inner_key, FeatureSet required,
                                                   FeatureSet allowed, Rng& rng) {
  constexpr int64_t kMaxSlicePairs = 10'000;
  if (!allowed.Contains({Feature::kLimit, Feature::kIntegerLiteral}) ||
      SaturatingProduct(outer.rows, inner.rows) > kMaxSlicePairs) {
    return std::nullopt;
  }
  required.Add({Feature::kLimit, Feature::kIntegerLiteral});
  const auto probe = "o." + QuoteIdentifier(outer_key.name);
  const auto key = "i." + QuoteIdentifier(inner_key.name);
  const auto inner_from = " FROM " + QuoteIdentifier(inner.name) + " AS i WHERE ";
  const auto from = std::format(" FROM {} AS o ORDER BY 1", QuoteIdentifier(outer.name));
  const bool membership =
      allowed.Contains({Feature::kInMark, Feature::kCase, Feature::kBooleanExpressions}) &&
      rng.Percent(35);
  std::string bounds = std::format(" LIMIT {}", rng.Below(membership ? 4 : 2));
  if (allowed.Has(Feature::kOffset) && rng.Percent(50)) {
    bounds += std::format(" OFFSET {}", 1 + rng.Below(3));
    required.Add(Feature::kOffset);
  }
  GeneratedQuery q{.table = outer.name,
                   .row_bound = outer.rows,
                   .features = required,
                   .sort = SortMode::kNoSort};
  if (membership) {
    q.features.Add({Feature::kInMark, Feature::kCase, Feature::kBooleanExpressions});
    // Lower keys produce NULL items. Sorting by the selected value means
    // ties have identical payloads, including when a slice cuts through them.
    const auto slice = std::format("SELECT CASE WHEN {} = {} THEN {} END{}{} <= {} ORDER BY 1{}",
                                   key, probe, key, inner_from, key, probe, bounds);
    q.sql = std::format(
        "SELECT CASE WHEN {} IN ({}) THEN 1 WHEN {} NOT IN ({}) "
        "THEN 0 ELSE 2 END{}",
        probe, slice, probe, slice, from);
  } else {
    const bool aggregate = allowed.Has(Feature::kCountStar) && rng.Percent(50);
    if (aggregate) {
      q.features.Add(Feature::kCountStar);
    }
    q.sql = std::format("SELECT (SELECT {}{}{} = {}{}){}", aggregate ? "COUNT(*)" : "7", inner_from,
                        key, probe, bounds, from);
  }
  return q;
}

bool IsDirectInteger(const GenColumn& column) {
  return column.kind == ValueKind::kInteger && !column.via_override;
}

struct IntegerRef {
  const GenTable* inner;
  const GenColumn* outer_key;
  const GenColumn* inner_key;
};

std::optional<IntegerRef> BoundedIntegerRef(const std::vector<GenTable>& tables,
                                            const GenTable& outer, const GenRef& ref) {
  const auto inner = std::ranges::find(tables, ref.table, &GenTable::name);
  if (inner == tables.end() || inner->rows > 4096 || ref.columns.size() != 1 ||
      ref.ref_columns.size() != 1) {
    return std::nullopt;
  }
  const auto outer_key = std::ranges::find(outer.columns, ref.columns.front(), &GenColumn::name);
  const auto inner_key =
      std::ranges::find(inner->columns, ref.ref_columns.front(), &GenColumn::name);
  if (outer_key == outer.columns.end() || inner_key == inner->columns.end() ||
      !IsDirectInteger(*outer_key) || !IsDirectInteger(*inner_key) ||
      outer_key->min != inner_key->min || outer_key->max != inner_key->max) {
    return std::nullopt;
  }
  return IntegerRef{.inner = &*inner, .outer_key = &*outer_key, .inner_key = &*inner_key};
}

std::optional<GeneratedQuery> CorrelatedSliceQuery(const std::vector<GenTable>& tables,
                                                   FeatureSet allowed, Feature feature, Rng& rng) {
  const FeatureSet required = {feature,
                               Feature::kTableName,
                               Feature::kQuotedIdentifier,
                               Feature::kTableAlias,
                               Feature::kQualifiedName,
                               Feature::kIntegerColumns,
                               Feature::kColumns,
                               Feature::kWhere,
                               Feature::kCompareColumns,
                               Feature::kOrderBy,
                               Feature::kPosition};
  const bool allow_limit = allowed.Has(Feature::kLimit);
  const bool allow_offset = allowed.Has(Feature::kOffset);
  if (!allowed.Contains(required) || (!allow_limit && !allow_offset) || !rng.Percent(3)) {
    return std::nullopt;
  }
  const auto& outer = rng.Pick(tables);
  if (outer.rows > 1024 || outer.refs.empty()) {
    return std::nullopt;
  }
  const auto& ref = rng.Pick(outer.refs);
  const auto key = BoundedIntegerRef(tables, outer, ref);
  if (!key) {
    return std::nullopt;
  }
  const auto [inner, outer_key, inner_key] = *key;
  if (feature == Feature::kPerBindingSlice) {
    return PerBindingSliceQuery(outer, *inner, *outer_key, *inner_key, required, allowed, rng);
  }
  std::vector<const GenColumn*> integers;
  for (const auto& column : inner->columns) {
    if (IsDirectInteger(column)) {
      integers.push_back(&column);
    }
  }
  const auto order = QuoteIdentifier(rng.Pick(integers)->name);
  const bool null_equal = rng.Percent(25) && allowed.Has(Feature::kNullEqualKeys);
  // The value is also the order key, so ties cannot change the scalar result.
  GeneratedQuery q{.table = outer.name,
                   .row_bound = outer.rows,
                   .features = required,
                   .sort = SortMode::kNoSort};
  q.sql = std::format("SELECT (SELECT i.{} FROM {} AS i WHERE i.{} {} o.{} ORDER BY i.{} {}", order,
                      QuoteIdentifier(inner->name), QuoteIdentifier(inner_key->name),
                      null_equal ? "IS NOT DISTINCT FROM" : "=", QuoteIdentifier(outer_key->name),
                      order, rng.Percent(50) ? "ASC" : "DESC");
  if (null_equal) {
    q.features.Add(Feature::kNullEqualKeys);
  }
  if ((rng.Percent(30) || !allow_limit) && allow_offset) {
    // Keep at most one row for every key, including the NULL partition when it matches.
    const auto matches = std::max(ref.ref_stats.max_multiplicity,
                                  null_equal ? inner->rows - ref.ref_stats.non_null : int64_t{0});
    if (rng.Percent(50) && allow_limit) {
      q.sql += std::format(" LIMIT {}", 2 + rng.Below(2));
      q.features.Add(Feature::kLimit);
    }
    q.sql += std::format(" OFFSET {}", std::max(int64_t{1}, matches - 1));
    q.features.Add(Feature::kOffset);
  } else {
    q.sql += " LIMIT 1";
    q.features.Add(Feature::kLimit);
    if (rng.Percent(50) && allow_offset) {
      q.sql += std::format(" OFFSET {}", 1 + rng.Below(3));
      q.features.Add(Feature::kOffset);
    }
  }
  q.sql += ") FROM " + QuoteIdentifier(outer.name) + " AS o ORDER BY 1";
  return q;
}

std::optional<GeneratedQuery> CorrelatedAggregateFilterQuery(const std::vector<GenTable>& tables,
                                                             FeatureSet allowed, Rng& rng) {
  const FeatureSet required = {Feature::kCorrelatedAggregateFilter,
                               Feature::kWindowFilter,
                               Feature::kTableName,
                               Feature::kQuotedIdentifier,
                               Feature::kTableAlias,
                               Feature::kQualifiedName,
                               Feature::kColumns,
                               Feature::kIntegerColumns,
                               Feature::kCountStar,
                               Feature::kIntegerLiteral,
                               Feature::kWhere,
                               Feature::kCompareColumns};
  if (!allowed.Contains(required) || !rng.Percent(1)) {
    return std::nullopt;
  }
  const auto& table = rng.Pick(tables);
  if (table.rows > 1024 || table.refs.empty()) {
    return std::nullopt;
  }
  const auto key = BoundedIntegerRef(tables, table, rng.Pick(table.refs));
  if (!key) {
    return std::nullopt;
  }
  const std::string name = QuoteIdentifier(table.name);
  const std::string column = QuoteIdentifier(key->inner_key->name);
  const std::string outer_column = QuoteIdentifier(key->outer_key->name);
  const bool null_equal = allowed.Has(Feature::kNullEqualKeys) && rng.Percent(50);
  const std::string from =
      std::format(" FROM {} AS i WHERE i.{} {} o.{}", QuoteIdentifier(key->inner->name), column,
                  null_equal ? "IS NOT DISTINCT FROM" : "=", outer_column);
  std::vector<std::pair<std::string, FeatureSet>> predicates{
      {"(SELECT COUNT(*)" + from + ") > 1", {}}};
  if (allowed.Has(Feature::kMax)) {
    predicates.emplace_back("(SELECT MAX(i." + column + ")" + from + ") > 1",
                            FeatureSet{Feature::kMax});
  }
  if (allowed.Has(Feature::kWhereAnd)) {
    predicates.emplace_back("EXISTS (SELECT 1" + from + " AND i." + column + " > 1)",
                            FeatureSet{Feature::kWhereAnd});
  }
  // The key decides which rows are in the set. A different column supplies
  // their values, including NULLs and non-matches.
  const auto member = std::ranges::find_if(key->inner->columns, [&](const GenColumn& item) {
    return &item != key->inner_key && IsDirectInteger(item);
  });
  if (member != key->inner->columns.end()) {
    const FeatureSet local_filter = {Feature::kScalarSubquery, Feature::kCorrelatedItemValue};
    if (allowed.Contains(local_filter) && rng.Percent(25)) {
      auto features = required;
      features.Add(local_filter);
      if (null_equal) {
        features.Add(Feature::kNullEqualKeys);
      }
      return GeneratedQuery{
          .sql = std::format("SELECT (SELECT COUNT(*) FILTER (WHERE i.{} > o.{}){}) FROM {} AS o",
                             QuoteIdentifier(member->name), outer_column, from, name),
          .table = table.name,
          .row_bound = table.rows,
          .features = features,
          .sort = SortMode::kRowSort};
    }
    predicates.emplace_back(
        "o." + outer_column + " NOT IN (SELECT i." + QuoteIdentifier(member->name) + from + ")",
        FeatureSet{});
  }
  const auto& [predicate, used] = rng.Pick(predicates);
  auto features = required;
  features.Add(used);
  if (null_equal) {
    features.Add(Feature::kNullEqualKeys);
  }
  return GeneratedQuery{
      .sql = std::format("SELECT COUNT(*) FILTER (WHERE {}) FROM {} AS o", predicate, name),
      .table = table.name,
      .row_bound = table.rows,
      .features = features,
      .sort = SortMode::kRowSort};
}

std::optional<GeneratedQuery> CorrelatedWindowQuery(const std::vector<GenTable>& tables,
                                                    FeatureSet allowed, Feature stage, Rng& rng) {
  const FeatureSet required = {stage,
                               Feature::kTableName,
                               Feature::kTableAlias,
                               Feature::kQualifiedName,
                               Feature::kQuotedIdentifier,
                               Feature::kColumns,
                               Feature::kIntegerColumns,
                               Feature::kWhere,
                               Feature::kCompareColumns};
  if (!allowed.Contains(required) || tables.empty() || !rng.Percent(1)) {
    return std::nullopt;
  }
  const auto& table = rng.Pick(tables);
  if (table.rows > 1024 || table.refs.empty()) {
    return std::nullopt;
  }
  const auto key = BoundedIntegerRef(tables, table, rng.Pick(table.refs));
  if (!key) {
    return std::nullopt;
  }
  const auto name = QuoteIdentifier(table.name);
  const auto outer_field = QuoteIdentifier(key->outer_key->name);
  const auto inner_field = QuoteIdentifier(key->inner_key->name);
  const auto inner = std::format("FROM {} AS i WHERE i.{} = o.{}",
                                 QuoteIdentifier(key->inner->name), inner_field, outer_field);
  constexpr int64_t kMaxWindowPairs = 1'048'576;
  GeneratedQuery query{.table = table.name,
                       .row_bound = table.rows,
                       .features = required,
                       .sort = SortMode::kRowSort};
  const FeatureSet ranking = {Feature::kWindowRank, Feature::kMax};
  if (stage == Feature::kCorrelatedWindowConsumers) {
    if (!allowed.Contains(ranking)) {
      return std::nullopt;
    }
    query.features.Add(ranking);
    query.sql =
        std::format("SELECT RANK() OVER (ORDER BY o.{}), (SELECT MAX(i.{}) {}) FROM {} AS o",
                    outer_field, inner_field, inner, name);
    return query;
  }
  if (stage == Feature::kCorrelatedWindowMembership) {
    if (SaturatingProduct(table.rows, key->inner->rows) > kMaxWindowPairs) {
      return std::nullopt;
    }
    const auto shape = rng.Below(4);
    const auto candidates =
        std::format("FROM {} AS i WHERE i.{} <= o.{}", QuoteIdentifier(key->inner->name),
                    inner_field, outer_field);
    if (shape == 0) {
      query.features.Add({Feature::kCorrelatedExists, Feature::kWindowRowNumber,
                          Feature::kSelectDistinct, Feature::kLimit, Feature::kOffset,
                          Feature::kPerBindingSlice});
      query.sql = std::format(
          "SELECT o.{} FROM {} AS o WHERE EXISTS "
          "(SELECT DISTINCT ROW_NUMBER() OVER (ORDER BY i.{}) {} LIMIT 1 OFFSET 1)",
          outer_field, name, inner_field, candidates);
    } else {
      query.features.Add({Feature::kCorrelatedIn, Feature::kMin, Feature::kWindowWholePartition});
      const auto window = std::format("SELECT MIN(i.{}) OVER (PARTITION BY i.{}) {}", inner_field,
                                      inner_field, candidates);
      if (shape == 3) {
        query.features.Add(
            {Feature::kInMark, Feature::kCase, Feature::kIntegerLiteral, Feature::kConstant});
        query.sql = std::format("SELECT CASE WHEN o.{} IN ({}) THEN 1 ELSE 0 END FROM {} AS o",
                                outer_field, window, name);
      } else {
        query.features.Add({Feature::kOrderBy, Feature::kPosition, Feature::kLimit,
                            Feature::kOffset, Feature::kPerBindingSlice});
        query.sql =
            std::format("SELECT o.{} FROM {} AS o WHERE o.{} {} ({} ORDER BY 1 LIMIT 1 OFFSET 1)",
                        outer_field, name, outer_field, shape == 1 ? "IN" : "NOT IN", window);
      }
    }
    return allowed.Contains(query.features) ? std::optional{std::move(query)} : std::nullopt;
  }
  if (stage == Feature::kCorrelatedScalarWindows) {
    if (SaturatingProduct(table.rows, key->inner->rows) > kMaxWindowPairs) {
      return std::nullopt;
    }
    const auto shape = rng.Below(4);
    if (shape == 2) {
      query.features.Add({Feature::kSum, Feature::kWindowWholePartition, Feature::kWindowFilter,
                          Feature::kSelectDistinct});
      if (!allowed.Contains(query.features)) {
        return std::nullopt;
      }
      query.sql = std::format(
          "SELECT (SELECT DISTINCT SUM(i.{}) FILTER (WHERE i.{} = o.{}) OVER () FROM {} AS i) "
          "FROM {} AS o",
          inner_field, inner_field, outer_field, QuoteIdentifier(key->inner->name), name);
      return query;
    }
    const FeatureSet slice = {Feature::kAlias, Feature::kOrderBy, Feature::kLimit,
                              Feature::kPerBindingSlice};
    if (!allowed.Contains(slice)) {
      return std::nullopt;
    }
    query.features.Add(slice);
    std::string window;
    if (shape < 2) {
      query.features.Add(shape == 0 ? Feature::kWindowRank : Feature::kWindowRowNumber);
      window =
          std::format("{}() OVER (ORDER BY i.{})", shape == 0 ? "RANK" : "ROW_NUMBER", inner_field);
    } else {
      query.features.Add({Feature::kCountStar, Feature::kWindowFilter, Feature::kWindowRowsPrefix});
      window = std::format(
          "COUNT(*) FILTER (WHERE i.{} < o.{}) "
          "OVER (ORDER BY i.{} ROWS UNBOUNDED PRECEDING)",
          inner_field, outer_field, inner_field);
    }
    if (!allowed.Contains(query.features)) {
      return std::nullopt;
    }
    // Ordering by the window value itself makes the selected value independent of tie order.
    query.sql = std::format(
        "SELECT (SELECT {} AS n FROM {} AS i WHERE i.{} <= o.{} ORDER BY n DESC LIMIT 1) "
        "FROM {} AS o",
        window, QuoteIdentifier(key->inner->name), inner_field, outer_field, name);
    return query;
  }
  const FeatureSet filtered = {Feature::kWindowWholePartition, Feature::kCountStar,
                               Feature::kWindowFilter};
  if (stage == Feature::kEnclosingWindowFilter) {
    if (!allowed.Contains(filtered) || !allowed.Has(Feature::kSelectDistinct)) {
      return std::nullopt;
    }
    query.features.Add(filtered);
    query.features.Add(Feature::kSelectDistinct);
    const auto shape = rng.Below(3);
    const auto value = std::ranges::find_if(table.columns, [&](const GenColumn& column) {
      return &column != key->outer_key && IsDirectInteger(column);
    });
    if (shape == 0 && value != table.columns.end()) {
      // Reusing the referencing table lets one key match multiple rows. Compare a
      // second column so the mask can keep only part of that binding's input.
      const auto item = QuoteIdentifier(value->name);
      query.sql = std::format(
          "SELECT (SELECT DISTINCT COUNT(*) FILTER (WHERE i.{} <= o.{}) OVER () "
          "FROM {} AS i WHERE i.{} = o.{}) FROM {} AS o",
          item, item, name, outer_field, outer_field, name);
      return query;
    }
    if (SaturatingProduct(table.rows, key->inner->rows) > kMaxWindowPairs) {
      return std::nullopt;
    }
    // With no row filter, the outer-only and equality masks exercise different
    // reductions of the binding product. Keep the generated input bounded.
    const bool outer_only = shape == 1 && allowed.Has(Feature::kIntegerLiteral);
    const auto predicate = outer_only ? std::format("o.{} > 0", outer_field)
                                      : std::format("i.{} = o.{}", inner_field, outer_field);
    query.features =
        query.features.Minus({outer_only ? Feature::kCompareColumns : Feature::kWhere});
    if (outer_only) {
      query.features.Add(Feature::kIntegerLiteral);
    }
    query.sql = std::format(
        "SELECT (SELECT DISTINCT COUNT(*) FILTER (WHERE {}) "
        "OVER () FROM {} AS i) FROM {} AS o",
        predicate, QuoteIdentifier(key->inner->name), name);
    return query;
  }
  const auto shape = rng.Below(3);
  if (shape == 0 && allowed.Contains(ranking)) {
    query.features.Add(ranking);
    query.sql = std::format("SELECT RANK() OVER (ORDER BY (SELECT MAX(i.{}) {})) FROM {} AS o",
                            inner_field, inner, name);
    return query;
  }
  if (!allowed.Contains(filtered)) {
    return std::nullopt;
  }
  query.features.Add(filtered);
  if (shape == 1 && allowed.Has(Feature::kGroupBy)) {
    query.features.Add(Feature::kGroupBy);
    query.sql = std::format(
        "SELECT COUNT(*) FILTER (WHERE o.{} IN (SELECT i.{} {})) "
        "OVER () FROM {} AS o GROUP BY o.{}",
        outer_field, inner_field, inner, name, outer_field);
  } else {
    query.sql = std::format(
        "SELECT COUNT(*) FILTER (WHERE EXISTS (SELECT i.{} {})) "
        "OVER () FROM {} AS o",
        inner_field, inner, name);
  }
  return query;
}

std::optional<GeneratedQuery> WindowSubqueryQuery(const std::vector<GenTable>& tables,
                                                  FeatureSet allowed, Rng& rng) {
  const FeatureSet required = {Feature::kWindowSubqueries, Feature::kTableName,
                               Feature::kQuotedIdentifier, Feature::kColumns,
                               Feature::kIntegerColumns};
  if (!allowed.Contains(required) || tables.empty()) {
    return std::nullopt;
  }
  const auto& table = rng.Pick(tables);
  if (table.rows > 1024 || !rng.Percent(1)) {
    return std::nullopt;
  }
  const auto column = std::ranges::find_if(table.columns, IsDirectInteger);
  if (column == table.columns.end()) {
    return std::nullopt;
  }
  const std::string name = QuoteIdentifier(table.name);
  const std::string field = QuoteIdentifier(column->name);
  GeneratedQuery query{.table = table.name,
                       .row_bound = table.rows,
                       .features = required,
                       .sort = SortMode::kRowSort};
  const std::string scalar = std::format("(SELECT MAX({}) FROM {})", field, name);
  const std::string predicate = std::format("{} = {}", field, scalar);
  const auto shape = rng.Below(5);
  const FeatureSet ordered = {Feature::kWindowRank, Feature::kCase, Feature::kMax,
                              Feature::kCompareColumns};
  if (shape == 0 && allowed.Contains(ordered)) {
    query.sql = std::format(
        "SELECT RANK() OVER (PARTITION BY {} "
        "ORDER BY CASE WHEN {} THEN {} END) FROM {}",
        scalar, predicate, field, name);
    query.features.Add(ordered);
    return query;
  }
  if (!allowed.Has(Feature::kWindowWholePartition)) {
    return std::nullopt;
  }
  query.features.Add(Feature::kWindowWholePartition);
  const FeatureSet filtered_count = {Feature::kWindowFilter, Feature::kWhere, Feature::kCountStar};
  if (shape == 1 && allowed.Contains(filtered_count)) {
    query.sql = std::format(
        "SELECT COUNT(*) FILTER (WHERE EXISTS (SELECT {} FROM {})) "
        "OVER (PARTITION BY {}) FROM {}",
        field, name, field, name);
    query.features.Add(filtered_count);
    return query;
  }
  if (shape == 2 && allowed.Contains(filtered_count) && allowed.Has(Feature::kGroupBy)) {
    query.sql = std::format(
        "SELECT COUNT(*) FILTER (WHERE COUNT(*) IN (SELECT {} FROM {})) "
        "OVER () FROM {} GROUP BY {}",
        field, name, name, field);
    query.features.Add(filtered_count);
    query.features.Add(Feature::kGroupBy);
    return query;
  }
  const FeatureSet scalar_input = {Feature::kCountColumn, Feature::kMax, Feature::kCompareColumns};
  if (!allowed.Contains(scalar_input)) {
    return std::nullopt;
  }
  query.features.Add(scalar_input);
  if (shape == 3 && allowed.Contains({Feature::kWindowFilter, Feature::kWhere})) {
    query.sql =
        std::format("SELECT COUNT({}) FILTER (WHERE {}) OVER () FROM {}", field, predicate, name);
    query.features.Add({Feature::kWindowFilter, Feature::kWhere});
  } else if (allowed.Has(Feature::kCase)) {
    query.sql = std::format("SELECT COUNT(CASE WHEN {} THEN {} END) OVER () FROM {}", predicate,
                            field, name);
    query.features.Add(Feature::kCase);
  } else {
    return std::nullopt;
  }
  return query;
}

std::optional<GeneratedQuery> AggregateFilterQuery(const GenTable& table, FeatureSet allowed,
                                                   Rng& rng) {
  const FeatureSet required = {
      Feature::kWindowFilter, Feature::kTableName,      Feature::kQuotedIdentifier,
      Feature::kColumns,      Feature::kIntegerColumns, Feature::kIntegerLiteral,
      Feature::kWhere};
  if (!allowed.Contains(required) || !rng.Percent(15)) {
    return std::nullopt;
  }
  if (table.rows > 10000) {
    return std::nullopt;
  }
  std::vector<std::string> integers;
  for (const GenColumn& column : table.columns) {
    if (column.kind == ValueKind::kInteger && !column.via_override) {
      integers.push_back(QuoteIdentifier(column.name));
    }
  }
  if (integers.empty()) {
    return std::nullopt;
  }
  const auto shape = rng.Pick(std::array<std::optional<Feature>, 4>{
      std::nullopt, Feature::kGroupBy, Feature::kWindowWholePartition, Feature::kWindowRowsPrefix});
  if (shape && !allowed.Has(*shape)) {
    return std::nullopt;
  }
  const bool window =
      shape == Feature::kWindowWholePartition || shape == Feature::kWindowRowsPrefix;
  GeneratedQuery query{.table = table.name,
                       .row_bound = table.rows,
                       .features = required,
                       .sort = SortMode::kRowSort};
  if (shape) {
    query.features.Add(*shape);
  }
  const auto& key = rng.Pick(integers);
  const auto& arg = rng.Pick(integers);
  std::vector<std::pair<Feature, std::string>> calls{{Feature::kCountStar, "COUNT(*)"},
                                                     {Feature::kSum, "SUM(" + arg + ")"},
                                                     {Feature::kMin, "MIN(" + arg + ")"},
                                                     {Feature::kMax, "MAX(" + arg + ")"}};
  if (!window) {
    calls.emplace_back(Feature::kCountDistinct, "COUNT(DISTINCT " + arg + ")");
  }
  const auto& [function, call] = rng.Pick(calls);
  if (!allowed.Has(function)) {
    return std::nullopt;
  }
  query.features.Add(function);
  const bool below = rng.Percent(50);
  std::string predicate = std::format("{} {} 1", key, below ? "<" : ">=");
  if (allowed.Has(Feature::kBooleanExpressions) && rng.Percent(50)) {
    predicate +=
        std::format(" {} {} {} 1", rng.Percent(50) ? "AND" : "OR", arg, below ? ">=" : "<");
    query.features.Add(Feature::kBooleanExpressions);
  }
  query.sql = "SELECT " + call + " FILTER (WHERE " + predicate + ")";
  if (shape == Feature::kWindowWholePartition) {
    query.sql += " OVER (PARTITION BY " + key + ")";
  } else if (shape == Feature::kWindowRowsPrefix) {
    // Ties have the same aggregate argument and filter result.
    const std::string order = key == arg ? key : key + ", " + arg;
    query.sql += " OVER (ORDER BY " + order + " ROWS UNBOUNDED PRECEDING)";
  }
  query.sql += " FROM " + QuoteIdentifier(table.name);
  if (shape == Feature::kGroupBy) {
    query.sql += " GROUP BY " + key;
  }
  return query;
}

// W4 has its own stream. Ordering by every column makes tied rows' arguments identical, so
// the prefix-result multiset is independent of either engine's traversal within a tie.
std::optional<GeneratedQuery> RowsPrefixQuery(const std::vector<GenTable>& tables,
                                              FeatureSet allowed, Rng& rng) {
  const FeatureSet required = {Feature::kWindowRowsPrefix, Feature::kTableName,
                               Feature::kQuotedIdentifier, Feature::kColumns, Feature::kCountStar};
  if (!allowed.Contains(required) || !rng.Percent(3)) {
    return std::nullopt;
  }
  const auto& table = rng.Pick(tables);
  if (table.rows > 10000 || table.columns.empty()) {
    return std::nullopt;
  }
  GeneratedQuery q{.table = table.name,
                   .row_bound = table.rows,
                   .features = required,
                   .sort = SortMode::kRowSort};
  const auto& key = rng.Pick(table.columns);
  const auto& arg = rng.Pick(table.columns);
  const bool grouped = allowed.Contains({Feature::kGroupBy, Feature::kSum}) && rng.Percent(35);
  std::string order;
  for (const auto& column : table.columns) {
    if (grouped && column.name != key.name) {
      continue;
    }
    if (!allowed.Has(TypeFeature(column.kind))) {
      return std::nullopt;
    }
    q.features.Add(TypeFeature(column.kind));
    if (!order.empty()) {
      order += ", ";
    }
    order += QuoteIdentifier(column.name) + (rng.Percent(50) ? " DESC" : " ASC");
    if (allowed.Has(Feature::kNullsOrder)) {
      order += rng.Percent(50) ? " NULLS FIRST" : " NULLS LAST";
      q.features.Add(Feature::kNullsOrder);
    }
  }
  std::string value = "COUNT(*)";
  if (grouped) {
    value = "SUM(COUNT(*))";
    q.features.Add({Feature::kGroupBy, Feature::kSum});
  } else if (allowed.Has(TypeFeature(arg.kind))) {
    std::vector<std::pair<std::string, Feature>> functions{
        {"COUNT", Feature::kCountColumn}, {"MIN", Feature::kMin}, {"MAX", Feature::kMax}};
    if (arg.kind == ValueKind::kInteger) {
      functions.emplace_back("SUM", Feature::kSum);
      functions.emplace_back("AVG", Feature::kAvg);
      functions.emplace_back("VAR_POP", Feature::kVariance);
    }
    const auto& function = rng.Pick(functions);
    if (allowed.Has(function.second)) {
      value = function.first + "(" + QuoteIdentifier(arg.name) + ")";
      q.features.Add({function.second, TypeFeature(arg.kind)});
    }
  }
  std::string partition;
  if (rng.Percent(65) && allowed.Has(TypeFeature(key.kind))) {
    std::string expression = QuoteIdentifier(key.name);
    q.features.Add(TypeFeature(key.kind));
    if (key.kind == ValueKind::kInteger &&
        allowed.Contains({Feature::kArithmetic, Feature::kIntegerLiteral}) && rng.Percent(50)) {
      expression += " % 3";
      q.features.Add({Feature::kArithmetic, Feature::kIntegerLiteral});
    }
    partition = "PARTITION BY " + expression + " ";
  }
  const std::string frame = rng.Percent(50) ? " ROWS UNBOUNDED PRECEDING"
                                            : " ROWS BETWEEN UNBOUNDED PRECEDING AND CURRENT ROW";
  const std::string over = " OVER (" + partition + "ORDER BY " + order + frame + ")";
  q.sql = "SELECT " + value + over;
  if (allowed.Has(Feature::kMultipleItems) && rng.Percent(60)) {
    q.sql += ", COUNT(*)" + over;
    q.features.Add(Feature::kMultipleItems);
  }
  q.sql += " FROM " + QuoteIdentifier(table.name);
  if (grouped) {
    q.sql += " GROUP BY " + QuoteIdentifier(key.name);
  }
  return q;
}

// Whether both engines convert the decimal text to the same double: the digits form an integer of
// at most 2^53 and the scale is at most 22, so the value is one correctly rounded division of two
// exact doubles (DuckDB's DECIMAL -> DOUBLE cast) and also what strtod returns.
bool ExactDecimalDouble(std::string_view text) {
  uint64_t mantissa = 0;
  std::size_t scale = 0;
  bool after_point = false;
  for (const char c : text) {
    if (c == '-') {
      continue;
    }
    if (c == '.') {
      after_point = true;
      continue;
    }
    const auto digit = static_cast<uint64_t>(c - '0');
    if (mantissa > ((uint64_t{1} << 53U) - digit) / 10U) {
      return false;
    }
    mantissa = (mantissa * 10U) + digit;
    scale += after_point ? 1 : 0;
  }
  return scale <= 22;
}

struct Token {
  enum class Kind : std::uint8_t { kKeyword, kIdentifier, kAlias, kSymbol, kLiteral };
  Kind kind = Kind::kSymbol;
  std::string text;
};

struct Literal {
  std::vector<Token> tokens;  // one token, or DATE + string
  FeatureSet features;
};

constexpr auto kOps = std::to_array<std::string_view>({"=", "<>", "!=", "<", "<=", ">", ">="});

std::string_view Flip(std::string_view op) {
  if (op == "<") {
    return ">";
  }
  if (op == "<=") {
    return ">=";
  }
  if (op == ">") {
    return "<";
  }
  if (op == ">=") {
    return "<=";
  }
  return op;  // = <> != are symmetric
}

// ---- joins along refs (ADR 0022) ----

// Rows a join may have at most, unless one of its tables has more: a projection of it stays as
// small as one of a table.
constexpr int64_t kMaxJoinRows = 10'000;
// Share of the queries over a table that can join (a join feature allowed) that join.
constexpr unsigned kJoinPercent = 60;
// Salt of the second random stream of a query (Generate), which every draw that only a join needs
// takes, so that the first stream of a query that joins nothing is never touched.
constexpr uint64_t kJoinStreamSalt = 0x6A6F696E2D726E67ULL;
// Share of the queries over one table that read it through a nested block (ADR 0022's J4).
constexpr unsigned kNestPercent = 25;
// Salt of the third random stream, which every draw that only a nested block needs takes, so that
// a query without one is the query this seed generated before the nesting PR.
constexpr uint64_t kBlockStreamSalt = 0x626C6F636B2D726EULL;
// Share of the eligible JOIN items (one per join at most: the one the walk added last) that a
// LEFT JOIN replaces (ADR 0022's J6).
constexpr unsigned kLeftPercent = 25;
// Salt of the fourth random stream, which every draw that only a left join needs takes, so that a
// query without one is the query this seed generated before the left-join PR.
constexpr uint64_t kLeftStreamSalt = 0x6C6566742D726E67ULL;
// Share of the LEFT JOIN promotions whose ON writes its keys as inequalities: a LEFT or FULL JOIN
// without an equality key (ADR 0040's OJ4c).
constexpr unsigned kKeylessPercent = 25;
// Salt of the random stream which every draw that only such a keyless outer join needs takes.
constexpr uint64_t kKeylessStreamSalt = 0x6B65796C6573732DULL;
// Share of the inner joins whose keys compare IS NOT DISTINCT FROM, a NULL matching a NULL, and of
// the correlated subqueries whose correlation does (ADR 0037's OJ5b).
constexpr unsigned kNullEqualPercent = 20;
// Salt of the random stream which every draw that only a NULL-equal key needs takes, so that a
// query without one is the query this seed generated before the NULL-equal PR.
constexpr uint64_t kNullEqualStreamSalt = 0x6E756C6C2D657121ULL;
// Share of the joins of two keyed items that cross a third, unkeyed one (ADR 0040's OJ4b).
constexpr unsigned kCrossPercent = 20;
// Salt of the random stream which every draw that only a cross product needs takes, so that a
// query without one is the query this seed generated before the cross-product PR.
constexpr uint64_t kCrossStreamSalt = 0x63726F73732D726EULL;
// Share of the LEFT JOIN promotions that a FULL JOIN replaces (ADR 0037's OJ3).
constexpr unsigned kFullPercent = 40;
// Salt of the random stream which every draw that only a FULL JOIN needs takes, so that a query
// without one is the query this seed generated before the FULL JOIN PR.
constexpr uint64_t kFullStreamSalt = 0x66756C6C2D726E67ULL;
// Share of the queries with a usable probe that take an uncorrelated subquery (ADR 0022's T2b).
constexpr unsigned kSubqueryPercent = 25;
// Share of the queries with a usable probe and neither subquery conjunct that take an uncorrelated
// value of any shape (ADR 0041's SQ4a).
constexpr unsigned kValuePercent = 30;
// Salt of the random stream which every draw of an uncorrelated value's own shape takes, so that a
// query without one is the query this seed generated before the SQ4a PR. Its probe is a column
// like any other, qualified by the join stream's draw (Column).
constexpr uint64_t kValueStreamSalt = 0x76616C75652D726EULL;
// Share of the queries with a usable probe and no subquery conjunct above that take an uncorrelated
// value inside a condition instead (ADR 0041's SQ1).
constexpr unsigned kConditionValuePercent = 30;
// Salt of the random stream which every draw of a value inside a condition takes, so that a query
// without one is the query this seed generated before the SQ1 PR.
constexpr uint64_t kConditionValueStreamSalt = 0x636F6E642D76616CULL;
// Share of the HAVING clauses with a GROUP BY key a value can be compared with that take one more
// conjunct holding a value (ADR 0041's SQ1b), and the salt of the stream of all its draws, so that
// a query without one is the query this seed generated before the SQ1b PR.
constexpr unsigned kHavingValuePercent = 70;
constexpr uint64_t kHavingValueStreamSalt = 0x686176672D76616CULL;
// Share of the projections without another subquery that take one more select item holding a
// value (ADR 0041's SQ2a), and the salt of the stream of all its draws, so that a query without one
// is the query this seed generated before the SQ2a PR.
constexpr unsigned kItemValuePercent = 50;
constexpr uint64_t kItemValueStreamSalt = 0x6974656D2D76616CULL;
// The same for a block that aggregates (ADR 0041's SQ2b): one more select item holding a value.
constexpr unsigned kGroupValuePercent = 20;
constexpr uint64_t kGroupValueStreamSalt = 0x67726F75702D7661ULL;
// Share of the queries with a usable probe and no other subquery that take an uncorrelated IN or
// NOT IN inside a condition, a null-aware mark (ADR 0041's SQ7a), and the salt of the stream of all
// its draws, so that a query without one is the query this seed generated before the SQ7a PR. It is
// drawn last, after ORDER BY, so that it displaces no other subquery.
constexpr unsigned kInMarkPercent = 35;
constexpr uint64_t kInMarkStreamSalt = 0x696E2D6D61726B21ULL;
// The same for SQ7b's IN forms (ADR 0041), drawn right after an IN mark that did not fire and on
// the same terms: = ANY, = SOME, <> ALL and != ALL, a literal probe, a set operation as the set,
// and NOTs over a top-level IN conjunct. Its stream is its own, so a query without one is the
// query this seed generated before the SQ7b PR.
constexpr unsigned kInFormPercent = 40;
constexpr uint64_t kInFormStreamSalt = 0x696E2D666F726D73ULL;
// The same for SQ6's empty values (ADR 0041): a correlated scalar subquery whose block aggregates
// over every row, a direct operand of a comparison in one more top-level WHERE conjunct, drawn last
// (after the IN forms) where the query holds no other subquery. Its stream is its own, so a query
// without one is the query this seed generated before the SQ6 PR.
constexpr unsigned kEmptyValuePercent = 60;
constexpr uint64_t kEmptyValueStreamSalt = 0x656D7074792D7661ULL;
// The same for SQ5a's correlated values in conditions (ADR 0041): SQ6's block as a value inside
// one more top-level WHERE conjunct, drawn after the empty values where none was written, so on
// the 40% of their queries they leave. Its stream is its own, so a query without one is the query
// this seed generated before the SQ5a PR.
constexpr unsigned kConditionCorrelatedPercent = 75;
constexpr uint64_t kConditionCorrelatedStreamSalt = 0x636F72722D636E64ULL;
// The same for SQ5b's correlated values outside conditions (ADR 0041): SQ6's block as a value in a
// select item, an ORDER BY item, a GROUP BY key or an aggregate's argument, drawn after SQ5a's
// values where none was written, so on the 25% of their queries they leave. Its stream is its own,
// so a query without one is the query this seed generated before the SQ5b PR.
constexpr unsigned kItemCorrelatedPercent = 90;
constexpr uint64_t kItemCorrelatedStreamSalt = 0x636F72722D69746DULL;
// The same for SQ8a's correlated EXISTS marks (ADR 0041): [NOT] EXISTS under OR, NOT or a CASE WHEN
// in a condition, a select item, an ORDER BY item, a GROUP BY key or an aggregate's argument, drawn
// after SQ5b's values where none was written, so on the queries they leave. Its stream is its own,
// so a query without one is the query this seed generated before the SQ8a PR. Then the share of
// them that take a top-level [NOT] EXISTS conjunct beside the mark, and the shares of the blocks
// that compare an inner column with a literal and that hold a residual.
constexpr unsigned kExistsMarkPercent = 90;
constexpr unsigned kExistsBesidePercent = 25;
constexpr unsigned kMarkFilterPercent = 35;
constexpr unsigned kMarkResidualPercent = 30;
constexpr uint64_t kComputedKeyStreamSalt = 0x636F6D707574654BULL;
constexpr uint64_t kKeylessDomainStreamSalt = 0x6B65796C65737344ULL;
constexpr uint64_t kKeyedDomainStreamSalt = 0x646F6D61696E2D44ULL;
constexpr uint64_t kExistsMarkStreamSalt = 0x65786973742D6D6BULL;
// Salt of the fifth random stream, which every draw that only a subquery needs takes, so that a
// query without one is the query this seed generated before the subquery PR.
constexpr uint64_t kSubqueryStreamSalt = 0x7375622D71756572ULL;
// Share of the VARCHAR-valued string functions that are substring rather than regexp_replace
// (ADR 0023's S5).
constexpr unsigned kSubstringPercent = 55;
// Salt of the sixth random stream, which every draw that only substring needs takes, so that a
// query without one is the query this seed generated before the substring PR.
constexpr uint64_t kSubstringStreamSalt = 0x7375627374722D72ULL;
// Share of a select item's AVG of an integer or DECIMAL that one of the variance family replaces
// (ADR 0037's AG2).
constexpr unsigned kVariancePercent = 30;
// Salt of the random stream which every draw that only the variance family needs takes, so that a
// query without one is the query this seed generated before the AG2 PR.
constexpr uint64_t kVarianceStreamSalt = 0x76617269616E6365ULL;
// Share of the outer blocks that are SELECT DISTINCT (ADR 0037's AG3).
constexpr unsigned kDistinctPercent = 15;
// Salt of the random stream which every draw that only SELECT DISTINCT needs takes, so that a query
// without it is the query this seed generated before the AG3 PR.
constexpr uint64_t kDistinctStreamSalt = 0x64697374696E6374ULL;
// Share of the GROUP BY lists written as a ROLLUP (ADR 0037's RU3), and, of those, the share of two
// keys that keep the first one plain before the ROLLUP and the share that repeat a key in it.
constexpr unsigned kRollupPercent = 30;
constexpr unsigned kRollupPlainKeyPercent = 30;
constexpr unsigned kRollupRepeatPercent = 10;
// Share of the grouped queries that select a GROUPING() of their keys (ADR 0037's RU4), drawn from
// the ROLLUP's stream.
constexpr unsigned kGroupingPercent = 25;
// Share of the grouped queries without a ROLLUP whose keys are a GROUPING SETS list (RU5), drawn
// from the ROLLUP's stream.
constexpr unsigned kGroupingSetsPercent = 25;
// Share of the grouped queries without a ROLLUP or GROUPING SETS whose keys are a CUBE (RU6), drawn
// from the same stream.
constexpr unsigned kCubePercent = 25;
// Salt of the random stream which every draw that only grouping sets need takes (ROLLUP, and
// GROUPING() since RU4), so that a query without either is the query this seed generated before the
// RU3 PR.
constexpr uint64_t kRollupStreamSalt = 0x726F6C6C75703A33ULL;
// Share of the queries that have a correlated candidate and no uncorrelated subquery which take a
// correlated conjunct (ADR 0023's T3), and, of those, the share that write NOT EXISTS rather than
// EXISTS and the share that add a non-equality residual to the key.
constexpr unsigned kCorrelatedPercent = 30;
constexpr unsigned kNotExistsPercent = 40;
// Share of the correlated conjuncts that are an aggregate under a comparison (ADR 0023's Path 2)
// rather than [NOT] EXISTS (Path 1), where the candidate admits one.
constexpr unsigned kCorrelatedAggregatePercent = 45;
constexpr unsigned kCorrelatedResidualPercent = 35;
// Salt of the seventh random stream, which every draw that only a correlated subquery needs takes,
// so that a query without one is the query this seed generated before the correlated PR.
constexpr uint64_t kCorrelatedStreamSalt = 0x636F72722D726E67ULL;
// Share of the nested blocks written as copies of the block joined by UNION ALL (ADR 0036's X2).
constexpr unsigned kUnionPercent = 30;
// Salt of the eighth random stream, which every draw that only a compound needs takes, so that a
// query without one is the query this seed generated before the compound PR.
constexpr uint64_t kUnionStreamSalt = 0x756E696F6E2D726EULL;
// Share of the compounds whose copies are written with parentheses (ADR 0039's X4a): one copy in
// them, or a run of two, which the binder splices back into the compound.
constexpr unsigned kSetOpParenthesesPercent = 40;
// Salt of the random stream which every draw that only a set operation's form needs takes (ADR
// 0039: parentheses since X4a), so that a query without one is the query this seed generated
// before.
constexpr uint64_t kSetOpStreamSalt = 0x7365746F702D726EULL;
// Shares of a compound's operators, one draw each (ADR 0039): below the first bound UNION (X4b),
// below the second INTERSECT and below the third INTERSECT ALL (X4c), below the fourth EXCEPT and
// below the fifth EXCEPT ALL (X4d), each where its features are allowed, and UNION ALL otherwise --
// so turning one feature off changes only the queries that draw it. Then the share of the copies of
// a compound with any of them that read rows of their own through a condition, so that the copies
// differ.
constexpr unsigned kUnionBelow = 40;
constexpr unsigned kIntersectBelow = 60;
constexpr unsigned kIntersectAllBelow = 72;
constexpr unsigned kExceptBelow = 84;
constexpr unsigned kExceptAllBelow = 90;
constexpr unsigned kCopyConditionPercent = 75;
// Salt of the random stream which every draw that only a set operator other than UNION ALL needs
// takes (since X4b), so that a query without one is the query this seed generated before, its
// parentheses included.
constexpr uint64_t kSetOperatorStreamSalt = 0x7365746F702D6F70ULL;
// Share of the projections where a star may stand that take one among their items (`a, *`), of the
// lone stars that take a second one (`*, t.*`), and of the stars written qualified (`t.*`) where
// a FROM item can be named.
constexpr unsigned kStarItemPercent = 30;
constexpr unsigned kSecondStarPercent = 25;
constexpr unsigned kQualifiedStarPercent = 40;
// Salt of the ninth random stream, which every draw that only a star item or a qualified star needs
// takes, so that a query with neither is the query this seed generated before the stars PR.
constexpr uint64_t kStarStreamSalt = 0x737461722D726E67ULL;

std::optional<std::size_t> ColumnIndex(const GenTable& t, std::string_view name) {
  const auto it = std::ranges::find_if(
      t.columns, [&name](const GenColumn& c) { return SameName(c.name, name); });
  return it == t.columns.end() ? std::nullopt
                               : std::optional(static_cast<std::size_t>(it - t.columns.begin()));
}

// A ref whose columns a join can compare: indexes into the tables and their GenTable::columns.
struct Edge {
  std::size_t child = 0;   // the table whose columns reference
  std::size_t parent = 0;  // the referenced table (child itself for a self-reference)
  std::vector<std::size_t> child_columns;
  std::vector<std::size_t> parent_columns;
  GenKeyStats child_stats;
  GenKeyStats parent_stats;
};

// The refs of `tables` that joins can follow: the table and every column resolve (ASCII
// case-insensitively), the column lists have one length, every pair is of one kind and not DOUBLE
// (ADR 0022 has no DOUBLE keys yet), every DECIMAL pair has a common type of at most 38 digits
// (DuckDB caps it there, divergence D13), and no column is DATE through the clickbench option.
std::vector<Edge> UsableEdges(const std::vector<GenTable>& tables) {
  std::vector<Edge> edges;
  for (std::size_t child = 0; child < tables.size(); ++child) {
    for (const GenRef& ref : tables[child].refs) {
      const auto parent = std::ranges::find_if(
          tables, [&ref](const GenTable& t) { return SameName(t.name, ref.table); });
      if (parent == tables.end() || ref.columns.empty() ||
          ref.columns.size() != ref.ref_columns.size()) {
        continue;
      }
      Edge edge{.child = child,
                .parent = static_cast<std::size_t>(parent - tables.begin()),
                .child_columns = {},
                .parent_columns = {},
                .child_stats = ref.stats,
                .parent_stats = ref.ref_stats};
      for (std::size_t k = 0; k < ref.columns.size(); ++k) {
        const auto a = ColumnIndex(tables[child], ref.columns[k]);
        const auto b = ColumnIndex(*parent, ref.ref_columns[k]);
        if (!a.has_value() || !b.has_value()) {
          break;
        }
        const GenColumn& ca = tables[child].columns[*a];
        const GenColumn& cb = parent->columns[*b];
        if (ca.kind != cb.kind || ca.kind == ValueKind::kDouble || ca.via_override ||
            cb.via_override ||
            (ca.kind == ValueKind::kDecimal && CommonDigits(ca, cb) > kMaxDecimalDigits)) {
          break;
        }
        edge.child_columns.push_back(*a);
        edge.parent_columns.push_back(*b);
      }
      if (edge.child_columns.size() == ref.columns.size()) {
        edges.push_back(std::move(edge));
      }
    }
  }
  return edges;
}

// The name of a FROM '<path>' item without an alias (ADR 0022 rule 1): its file name up to the
// first dot, leading dots skipped, or its whole text when it has a glob character.
std::string PathName(std::string_view path) {
  if (path.find_first_of("*?[") != std::string_view::npos) {
    return std::string(path);
  }
  const std::size_t slash = path.rfind('/');
  std::string_view file = slash == std::string_view::npos ? path : path.substr(slash + 1);
  while (file.starts_with('.')) {
    file.remove_prefix(1);
  }
  return std::string(file.substr(0, file.find('.')));
}

// Whether a table read by path may go without an alias: its path names it as its own name does.
bool PathNamesTable(const GenTable& t) { return SameName(PathName(t.path), t.name); }

// An uncorrelated subquery a query can write (ADR 0022's T2b): a probe column of one of its FROM
// bindings, and the one-table block it is compared against. For the IN forms and for MIN/MAX the
// two columns are the ends of a single-column usable edge, so UsableEdges' guard is what makes them
// comparable in both engines -- one ValueKind, never DOUBLE, never DATE through the clickbench
// option, DECIMAL only within 38 common digits -- and the ref makes their values overlap, so the
// answer is neither empty nor everything. COUNT(*) reads no column of the inner table and so needs
// no edge, only a probe whose own values can reach a row count.
struct SubqueryCandidate {
  const GenColumn* probe = nullptr;   // of a FROM binding, so PositionOf finds its position
  const GenTable* inner = nullptr;    // the block's only table, always named, never by path
  const GenColumn* column = nullptr;  // of `inner`: what the block selects (nullptr: COUNT(*))
  int64_t non_null = 0;               // rows of `column` that are not NULL (a NOT IN set sees them)
};

// How a FROM item joins the items before it.
enum class FromConnector : std::uint8_t { kFirst, kComma, kCross, kJoin, kLeft, kFull };

// Whether the connector writes an ON (so the item's keys go there, not in WHERE).
bool IsJoin(FromConnector connector) {
  return connector == FromConnector::kJoin || connector == FromConnector::kLeft ||
         connector == FromConnector::kFull;
}

// An equality of two key columns of two FROM items, written in either order.
struct KeyPair {
  const GenColumn* left = nullptr;  // pointers into Binding::columns
  const GenColumn* right = nullptr;
};

// A FROM item: a table by name or by path, its alias, and how it joins the items before it.
struct Binding {
  const GenTable* table = nullptr;
  bool by_path = false;
  // What qualifies its columns: the alias, else the table's name or its path's (rule 1).
  std::string name;
  bool aliased = false;
  bool as_keyword = false;  // AS before the alias
  FromConnector connector = FromConnector::kFirst;
  bool inner_keyword = false;  // INNER JOIN
  bool outer_keyword = false;  // kLeft and kFull: LEFT OUTER JOIN, FULL OUTER JOIN
  // kLeft and kFull: the FROM position its join group starts at, which is the first item its ON may
  // read (rule 10 of ADR 0022: a LEFT JOIN's ON sees its own two inputs, so not a comma sibling
  // before the group — DuckDB refuses one with "Non-inner join on correlated columns not
  // supported"). The same for a kJoin inside a FULL JOIN's left input, whose ON may not read
  // such a sibling either (ADR 0022's OJ3 update). 0 for every other item, where the clause is a
  // no-op.
  std::size_t on_scope_start = 0;
  std::vector<KeyPair> on;  // kJoin, kLeft and kFull: the keys of its ON (at least one)
  // kLeft and kFull: its ON writes `on` with inequalities, not equalities -- a nested loop without
  // a key (ADR 0040's OJ4c).
  bool unkeyed = false;
  // A join's copy of the table's columns, so that every binding's columns have their own
  // addresses (a table may stand twice); `columns` views it, or the table's columns when the
  // query reads one table.
  std::vector<GenColumn> owned;
  std::span<const GenColumn> columns;
  // A nested block instead of a table (ADR 0022's J4): the binding reads
  // `(SELECT <inner[i]> AS <columns[i].name> ... FROM <table>)`, written in FROM as a derived
  // table or above the block as a WITH list. `columns` are the block's output columns, so every
  // one is aliased and no output name depends on rule 7's de-duplication. A nested binding is the
  // only FROM item of its block (it has no key statistics, so JoinRowBound could not bound a join
  // of one), and the inner block is a projection, so the row bound is the table's.
  std::vector<std::string> inner;  // per column: the name it reads from the table
  bool as_cte = false;             // the block goes in a WITH list, not in FROM
  // The block's copies, joined by UNION ALL (ADR 0036): the same columns of the same table in each,
  // so their types agree, and as many times the table's rows (FromList::rows counts them).
  std::size_t copies = 1;
  // The copies [paren_first, paren_last] in one pair of parentheses (ADR 0039's X4a); kNoCopy:
  // none.
  static constexpr std::size_t kNoCopy = std::numeric_limits<std::size_t>::max();
  std::size_t paren_first = kNoCopy;
  std::size_t paren_last = kNoCopy;
  // Per copy (ADR 0039's X4b and X4c): the operator before it (unused for the first), and the
  // condition that keeps its own rows, if any: `inner[column] < value` or `inner[column] >= value`.
  // Empty: every operator UNION ALL, no condition.
  enum class CopyOp : std::uint8_t {
    kUnionAll,
    kUnion,
    kIntersect,
    kIntersectAll,
    kExcept,
    kExceptAll
  };
  struct CopyCondition {
    std::size_t column = 0;
    bool less = false;
    int64_t value = 0;
  };
  std::vector<CopyOp> ops;
  std::vector<std::optional<CopyCondition>> conditions;
};

// One correlated subquery this query could write (ADR 0023's T3): an equality between a column of
// a FROM binding and a column of a table the block reads, which is the key the subquery correlates
// through. Both ends have the same SQL type. SQ10 may choose a different-width inner column
// for an ungrouped scalar aggregate; shapes that depend on the ref's statistics keep its key.
struct CorrelatedCandidate {
  const Binding* outer = nullptr;        // the FROM item the subquery reads out to
  const GenColumn* outer_key = nullptr;  // of `outer`
  bool inner_unique = false;             // including the NULL key, for NULL-equal correlations
  int64_t binding_bound = 0;             // distinct outer key values, including a possible NULL
  const GenTable* inner = nullptr;       // the block's only table, always named, never by path
  const GenColumn* inner_key = nullptr;  // of `inner`, of the same type as `outer_key`
};

struct FromList {
  std::vector<Binding> bindings;    // in FROM order
  std::vector<KeyPair> where_keys;  // the keys WHERE holds
  std::string root;                 // the table the query starts from
  int64_t rows = 0;                 // at least the rows FROM yields
  bool any_path = false;  // a binding is read by path: no column typed through clickbench (D2)
  // A binding's table has columns the generator skips, whose names it does not know: every
  // reference is qualified.
  bool other_columns = false;
  std::vector<std::string> shared;  // lower-case names of several bindings: always qualified
  std::size_t qualify = 0;          // the other references: 0 bare, 1 qualified, 2 by a draw each
  bool crossed = false;             // an item no key joins: a cross product (ADR 0040), kCrossJoin
  bool null_equal = false;          // every key compares IS NOT DISTINCT FROM (ADR 0037's OJ5b)
};

// The FROM position the join group of item `item` starts at (rule 10 of ADR 0022): the last comma
// before it, else the first item. A CROSS JOIN and a JOIN continue the group they join into.
std::size_t GroupStart(const FromList& from, std::size_t item) {
  std::size_t start = 0;
  for (std::size_t k = 1; k <= item; ++k) {
    if (from.bindings[k].connector == FromConnector::kComma) {
      start = k;
    }
  }
  return start;
}

class Builder {
 public:
  // `join_rng`: the query's second stream, which every draw that only a join needs takes.
  Builder(const std::vector<GenTable>& tables, Rng& rng, Rng& join_rng, Rng& block_rng,
          Rng& left_rng, Rng& sub_rng, Rng& substring_rng, Rng& corr_rng, Rng& union_rng,
          Rng& star_rng, Rng& variance_rng, Rng& distinct_rng, Rng& rollup_rng, Rng& setop_rng,
          Rng& operator_rng, Rng& full_rng, Rng& cross_rng, Rng& keyless_rng, Rng& null_equal_rng,
          Rng& value_rng, Rng& condition_value_rng, Rng& having_value_rng, Rng& item_value_rng,
          Rng& group_value_rng, Rng& in_mark_rng, Rng& in_form_rng, Rng& empty_value_rng,
          Rng& condition_correlated_rng, Rng& item_correlated_rng, Rng& exists_mark_rng,
          Rng& domain_rng, Rng& keyless_domain_rng, Rng& computed_key_rng, FeatureSet allowed)
      : tables_(tables),
        rng_(rng),
        join_rng_(join_rng),
        block_rng_(block_rng),
        left_rng_(left_rng),
        sub_rng_(sub_rng),
        substring_rng_(substring_rng),
        corr_rng_(corr_rng),
        union_rng_(union_rng),
        star_rng_(star_rng),
        variance_rng_(variance_rng),
        distinct_rng_(distinct_rng),
        rollup_rng_(rollup_rng),
        setop_rng_(setop_rng),
        operator_rng_(operator_rng),
        full_rng_(full_rng),
        cross_rng_(cross_rng),
        keyless_rng_(keyless_rng),
        null_equal_rng_(null_equal_rng),
        value_rng_(value_rng),
        condition_value_rng_(condition_value_rng),
        having_value_rng_(having_value_rng),
        item_value_rng_(item_value_rng),
        group_value_rng_(group_value_rng),
        in_mark_rng_(in_mark_rng),
        in_form_rng_(in_form_rng),
        empty_value_rng_(empty_value_rng),
        condition_correlated_rng_(condition_correlated_rng),
        item_correlated_rng_(item_correlated_rng),
        exists_mark_rng_(exists_mark_rng),
        domain_rng_(domain_rng),
        keyless_domain_rng_(keyless_domain_rng),
        computed_key_rng_(computed_key_rng),
        allowed_(allowed),
        edges_(UsableEdges(tables)) {}

  // A query over the first table (in random order) that admits one under `allowed`.
  std::optional<GeneratedQuery> Build() {
    std::vector<std::size_t> order(tables_.size());
    std::ranges::iota(order, std::size_t{0});
    for (std::size_t i = order.size(); i > 1; --i) {
      std::swap(order[i - 1], order[rng_.Below(i)]);
    }
    for (const std::size_t t : order) {
      if (auto q = TryTable(t)) {
        return q;
      }
    }
    return std::nullopt;
  }

 private:
  [[nodiscard]] bool Usable(const GenColumn& c, bool by_path) const {
    return (!by_path || !c.via_override) && allowed_.Has(TypeFeature(c.kind));
  }

  [[nodiscard]] bool CanLiteral(ValueKind kind) const {
    switch (kind) {
      case ValueKind::kInteger:
      case ValueKind::kDouble:
        return allowed_.Has(Feature::kIntegerLiteral) || allowed_.Has(Feature::kDecimalLiteral);
      case ValueKind::kVarchar:
        return allowed_.Has(Feature::kStringLiteral);
      case ValueKind::kDate:
        return allowed_.Has(Feature::kDateLiteral) || allowed_.Has(Feature::kCastDate) ||
               allowed_.Has(Feature::kStringLiteral);
      case ValueKind::kDecimal:  // an integer always fits DuckDB's common type (DecimalText)
        return allowed_.Has(Feature::kIntegerLiteral);
    }
    return false;
  }

  // Appends the date `quoted` (a string literal) typed DATE: DATE 'd' for `spelling` 0 and 1,
  // CAST('d' AS DATE) for 2 and 'd'::DATE for 3, among the spellings `allowed_` permits (the
  // keyword without kCastDate). Returns whether it wrote a cast.
  bool TypedDate(std::vector<Token>& out, std::string quoted, std::size_t spelling) const {
    if (!allowed_.Has(Feature::kCastDate) ||
        (spelling < 2 && allowed_.Has(Feature::kDateLiteral))) {
      out.push_back({.kind = Token::Kind::kKeyword, .text = "DATE"});
      out.push_back({.kind = Token::Kind::kLiteral, .text = std::move(quoted)});
      return false;
    }
    if (spelling % 2 == 0) {
      out.push_back({.kind = Token::Kind::kKeyword, .text = "CAST"});
      out.push_back({.kind = Token::Kind::kSymbol, .text = "("});
      out.push_back({.kind = Token::Kind::kLiteral, .text = std::move(quoted)});
      out.push_back({.kind = Token::Kind::kKeyword, .text = "AS"});
      out.push_back({.kind = Token::Kind::kKeyword, .text = "DATE"});
      out.push_back({.kind = Token::Kind::kSymbol, .text = ")"});
    } else {
      out.push_back({.kind = Token::Kind::kLiteral, .text = std::move(quoted)});
      out.push_back({.kind = Token::Kind::kSymbol, .text = "::"});
      out.push_back({.kind = Token::Kind::kKeyword, .text = "DATE"});
    }
    return true;
  }

  // By name or by path (as rolled; the other form if the rolled one admits no query), now and then
  // joined with other tables along refs. A join draws from join_rng_ only, and TryJoin fails, if it
  // does, before any draw from rng_: a query that joins nothing is the one the table gives
  // without refs.
  std::optional<GeneratedQuery> TryTable(std::size_t index) {
    const GenTable& t = tables_[index];
    const bool can_name = allowed_.Has(Feature::kTableName);
    const bool can_path = allowed_.Has(Feature::kTablePath) && !t.path.empty();
    if (!can_name && !can_path) {
      return std::nullopt;
    }
    const bool by_path = can_path && (!can_name || rng_.Percent(20));
    if ((allowed_.Has(Feature::kCommaJoin) || allowed_.Has(Feature::kJoinOn)) &&
        HasJoinStep(index) && join_rng_.Percent(kJoinPercent)) {
      if (auto q = TryJoin(index, by_path)) {
        return q;
      }
    }
    if (auto q = TryTableAs(t, by_path)) {
      return q;
    }
    const bool other_form_allowed = by_path ? can_name : can_path;
    if (!other_form_allowed) {
      return std::nullopt;
    }
    return TryTableAs(t, !by_path);
  }

  // ---- joins: a walk along usable edges ----

  // A FROM item of a join being planned, in walk order.
  struct Planned {
    std::size_t table = 0;
    bool by_path = false;
  };
  // A key of the join: `edge` between the planned bindings on its child and its parent side.
  struct PlannedKey {
    std::size_t edge = 0;
    std::size_t child = 0;
    std::size_t parent = 0;
    friend bool operator==(const PlannedKey&, const PlannedKey&) = default;
  };
  // A step of the walk: from the planned binding `from` along edge `edge` to its parent side
  // (`forward`) or to its child side, a new binding of `table`; the join then has at most `rows`
  // rows, and `multiplicity` is the rows of the most frequent key of the binding it adds (what a
  // LEFT JOIN of that binding pads by, LeftJoinRowBound).
  struct Step {
    std::size_t from = 0;
    std::size_t edge = 0;
    bool forward = true;
    std::size_t table = 0;
    int64_t rows = 0;
    int64_t multiplicity = 0;
  };

  // Whether the key columns' types are allowed.
  [[nodiscard]] bool KeyAllowed(const Edge& edge) const {
    const auto allowed = [this](const GenTable& t, const std::vector<std::size_t>& columns) {
      return std::ranges::all_of(
          columns, [&](std::size_t c) { return allowed_.Has(TypeFeature(t.columns[c].kind)); });
    };
    return allowed(tables_[edge.child], edge.child_columns) &&
           allowed(tables_[edge.parent], edge.parent_columns);
  }

  // Whether the keys read the same without qualified names: no planned table has columns the
  // generator skips (their names are unknown), and no key column's name is another binding's.
  [[nodiscard]] bool KeysNeedNoQualifier(const std::vector<Planned>& planned,
                                         const std::vector<PlannedKey>& keys) const {
    if (std::ranges::any_of(planned,
                            [this](const Planned& p) { return tables_[p.table].other_columns; })) {
      return false;
    }
    const auto unique = [&](const GenTable& t, std::size_t column) {
      return std::ranges::count_if(planned, [&](const Planned& p) {
               return ColumnIndex(tables_[p.table], t.columns[column].name).has_value();
             }) == 1;
    };
    return std::ranges::all_of(keys, [&](const PlannedKey& key) {
      const Edge& edge = edges_[key.edge];
      return std::ranges::all_of(edge.child_columns,
                                 [&](std::size_t c) { return unique(tables_[edge.child], c); }) &&
             std::ranges::all_of(edge.parent_columns,
                                 [&](std::size_t c) { return unique(tables_[edge.parent], c); });
    });
  }

  // Whether a new binding of `table` can be named under the allowed features: by name, or by
  // path (with an alias unless its path names the table, ADR 0022 rule 1), and with an alias when
  // the join has the table already.
  [[nodiscard]] bool Nameable(const std::vector<Planned>& planned, std::size_t table) const {
    const GenTable& t = tables_[table];
    const bool alias = allowed_.Has(Feature::kTableAlias);
    if (!alias &&
        std::ranges::any_of(planned, [&](const Planned& p) { return p.table == table; })) {
      return false;
    }
    return allowed_.Has(Feature::kTableName) ||
           (allowed_.Has(Feature::kTablePath) && !t.path.empty() && (alias || PathNamesTable(t)));
  }

  // Whether a new binding of `table` is read by path: as TryTable rolls it, among the forms that
  // can name it.
  bool PartnerByPath(std::size_t table) {
    const GenTable& t = tables_[table];
    const bool can_name = allowed_.Has(Feature::kTableName);
    const bool can_path = allowed_.Has(Feature::kTablePath) && !t.path.empty() &&
                          (allowed_.Has(Feature::kTableAlias) || PathNamesTable(t));
    return can_path && (!can_name || join_rng_.Percent(20));
  }

  // Rows a join of the planned bindings may have at most, unless one of its own tables has more
  // (pure: no draw).
  [[nodiscard]] int64_t RowLimit(const std::vector<Planned>& planned) const {
    int64_t limit = kMaxJoinRows;
    for (const Planned& p : planned) {
      limit = std::max(limit, tables_[p.table].rows);
    }
    return limit;
  }

  // The steps the walk can take from the planned bindings (pure: no draw): along a usable edge
  // whose key columns are allowed, never from one binding along one edge in one direction twice
  // (`taken`), to a table that can be named, within max(kMaxJoinRows, the rows of the join's
  // largest table) by the bound (JoinRowBound for the first step, then the rows so far times the
  // new key's largest multiplicity), and, without kQualifiedName, with keys that need no qualifier.
  [[nodiscard]] std::vector<Step> Steps(const std::vector<Planned>& planned,
                                        const std::vector<PlannedKey>& keys,
                                        const std::vector<Step>& taken, int64_t rows) const {
    const int64_t limit = RowLimit(planned);
    std::vector<Step> steps;
    for (std::size_t from = 0; from < planned.size(); ++from) {
      for (std::size_t e = 0; e < edges_.size(); ++e) {
        const Edge& edge = edges_[e];
        if (!KeyAllowed(edge)) {
          continue;
        }
        for (const bool forward : {true, false}) {
          const bool repeated = std::ranges::any_of(taken, [&](const Step& s) {
            return s.from == from && s.edge == e && s.forward == forward;
          });
          if ((forward ? edge.child : edge.parent) != planned[from].table || repeated) {
            continue;
          }
          const std::size_t table = forward ? edge.parent : edge.child;
          const int64_t multiplicity =
              (forward ? edge.parent_stats : edge.child_stats).max_multiplicity;
          const int64_t bound = planned.size() == 1
                                    ? JoinRowBound(edge.child_stats, edge.parent_stats)
                                    : SaturatingProduct(rows, multiplicity);
          if (bound > std::max(limit, tables_[table].rows) || !Nameable(planned, table)) {
            continue;
          }
          if (!allowed_.Has(Feature::kQualifiedName)) {
            std::vector<Planned> next = planned;
            next.push_back(Planned{.table = table, .by_path = false});
            std::vector<PlannedKey> next_keys = keys;
            next_keys.push_back(
                forward ? PlannedKey{.edge = e, .child = from, .parent = planned.size()}
                        : PlannedKey{.edge = e, .child = planned.size(), .parent = from});
            if (!KeysNeedNoQualifier(next, next_keys)) {
              continue;
            }
          }
          steps.push_back(Step{.from = from,
                               .edge = e,
                               .forward = forward,
                               .table = table,
                               .rows = bound,
                               .multiplicity = multiplicity});
        }
      }
    }
    return steps;
  }

  // Whether a join can start at table `root` (pure: no draw).
  [[nodiscard]] bool HasJoinStep(std::size_t root) const {
    return !Steps({Planned{.table = root, .by_path = false}}, {}, {}, tables_[root].rows).empty();
  }

  // The alias of the FROM item at `position`: t<position + 1>, unless a table or a binding has
  // that name (`naturals`: every binding's name without an alias; `names`: the bindings' names
  // so far, lower case); t2_2 and so on then.
  [[nodiscard]] std::string Alias(std::size_t position, const std::vector<std::string>& naturals,
                                  const std::vector<std::string>& names) const {
    const auto taken = [&](const std::string& alias) {
      const std::string lower = plan::AsciiLower(alias);
      return std::ranges::any_of(tables_,
                                 [&](const GenTable& t) { return SameName(t.name, lower); }) ||
             std::ranges::any_of(naturals,
                                 [&](const std::string& n) { return SameName(n, lower); }) ||
             std::ranges::contains(names, lower);
    };
    std::string alias = std::format("t{}", position + 1);
    for (int n = 2; taken(alias); ++n) {
      alias = std::format("t{}_{}", position + 1, n);
    }
    return alias;
  }

  // A join of 2 or 3 tables from table `root` (read by path when `root_by_path`) along usable
  // edges, every draw from join_rng_: the walk, closing edges (another edge between two joined
  // bindings, a second key, which only removes rows), the FROM order, the connectors, the aliases
  // and the qualification. An edge's equalities go to the ON of the later of its two items when
  // that item is a JOIN, else to WHERE. std::nullopt (no draw from rng_) when no join can be
  // named or written; then TryFrom's, which also fails only before its first draw from rng_.
  std::optional<GeneratedQuery> TryJoin(std::size_t root, bool root_by_path) {
    const GenTable& first = tables_[root];
    if (root_by_path && !allowed_.Has(Feature::kTableAlias) && !PathNamesTable(first)) {
      return std::nullopt;
    }
    std::vector<Planned> planned = {Planned{.table = root, .by_path = root_by_path}};
    std::vector<PlannedKey> keys;
    std::vector<Step> taken;
    int64_t rows = first.rows;
    // The bound without the binding the walk added last, and the multiplicity of that binding's
    // key: what LeftJoinRowBound needs to bound a LEFT JOIN of it.
    int64_t rows_before_last = first.rows;
    int64_t last_multiplicity = 0;
    const std::size_t size = join_rng_.Percent(35) ? 3 : 2;
    while (planned.size() < size) {
      const std::vector<Step> steps = Steps(planned, keys, taken, rows);
      if (steps.empty()) {
        break;
      }
      const Step step = steps[join_rng_.Below(steps.size())];
      const std::size_t added = planned.size();
      planned.push_back(Planned{.table = step.table, .by_path = PartnerByPath(step.table)});
      keys.push_back(step.forward
                         ? PlannedKey{.edge = step.edge, .child = step.from, .parent = added}
                         : PlannedKey{.edge = step.edge, .child = added, .parent = step.from});
      taken.push_back(step);
      rows_before_last = rows;
      rows = step.rows;
      last_multiplicity = step.multiplicity;
    }
    if (planned.size() < 2) {
      return std::nullopt;
    }
    for (std::size_t e = 0; e < edges_.size(); ++e) {
      if (!KeyAllowed(edges_[e])) {
        continue;
      }
      for (std::size_t c = 0; c < planned.size(); ++c) {
        for (std::size_t p = 0; p < planned.size(); ++p) {
          const PlannedKey key{.edge = e, .child = c, .parent = p};
          if (c == p || planned[c].table != edges_[e].child ||
              planned[p].table != edges_[e].parent || std::ranges::contains(keys, key)) {
            continue;
          }
          std::vector<PlannedKey> next = keys;
          next.push_back(key);
          if ((allowed_.Has(Feature::kQualifiedName) || KeysNeedNoQualifier(planned, next)) &&
              join_rng_.Percent(25)) {
            keys = std::move(next);
          }
        }
      }
    }
    // Now and then a third item that no key joins (ADR 0040's cross product), after a walk of two:
    // a table that keeps the product of the bounds within the join's row limit, named by an alias
    // where it stands twice, its shared names qualified. It takes no LEFT or FULL promotion, whose
    // bounds do not count a product.
    const std::size_t walked = planned.size();
    bool crossed = false;
    if (walked == 2 && allowed_.Has(Feature::kCrossJoin) && allowed_.Has(Feature::kCommaJoin) &&
        allowed_.Has(Feature::kTableAlias) && allowed_.Has(Feature::kQualifiedName)) {
      std::vector<std::size_t> candidates;
      for (std::size_t t = 0; t < tables_.size(); ++t) {
        if (SaturatingProduct(rows, tables_[t].rows) <= RowLimit(planned)) {
          candidates.push_back(t);
        }
      }
      if (!candidates.empty() && cross_rng_.Percent(kCrossPercent)) {
        const std::size_t table = candidates[cross_rng_.Below(candidates.size())];
        planned.push_back(Planned{.table = table, .by_path = false});
        rows = SaturatingProduct(rows, tables_[table].rows);
        crossed = true;
      }
    }
    // The FROM order: the walk's, or now and then a shuffle (with commas), which can start with
    // two tables that share no key.
    std::vector<std::size_t> order(planned.size());  // FROM position -> planned binding
    std::ranges::iota(order, std::size_t{0});
    if (allowed_.Has(Feature::kCommaJoin) && join_rng_.Percent(40)) {
      for (std::size_t i = order.size(); i > 1; --i) {
        std::swap(order[i - 1], order[join_rng_.Below(i)]);
      }
    }
    std::vector<std::size_t> position(planned.size());
    for (std::size_t k = 0; k < order.size(); ++k) {
      position[order[k]] = k;
    }
    const auto home = [&position](const PlannedKey& key) {
      return std::max(position[key.child], position[key.parent]);
    };
    FromList from;
    from.root = first.name;
    from.rows = rows;
    from.bindings.resize(order.size());
    std::vector<std::string> naturals;  // every binding's name without an alias
    for (std::size_t k = 0; k < order.size(); ++k) {
      Binding& b = from.bindings[k];
      b.table = &tables_[planned[order[k]].table];
      b.by_path = planned[order[k]].by_path;
      b.owned = b.table->columns;
      naturals.push_back(b.by_path ? PathName(b.table->path) : b.table->name);
      from.any_path = from.any_path || b.by_path;
      from.other_columns = from.other_columns || b.table->other_columns;
    }
    // The connector of each later item: a comma or CROSS JOIN (kCommaJoin), or a JOIN (kJoinOn)
    // when a key links the item to an earlier one, whose ON then holds that key.
    for (std::size_t k = 1; k < order.size(); ++k) {
      const bool commas = allowed_.Has(Feature::kCommaJoin);
      const bool linked =
          std::ranges::any_of(keys, [&](const PlannedKey& key) { return home(key) == k; });
      const std::array<unsigned, 3> weights = {commas ? 40U : 0U, commas ? 15U : 0U,
                                               allowed_.Has(Feature::kJoinOn) && linked ? 45U : 0U};
      const unsigned total = weights[0] + weights[1] + weights[2];
      if (total == 0) {
        return std::nullopt;
      }
      const auto roll = static_cast<unsigned>(join_rng_.Below(total));
      Binding& b = from.bindings[k];
      if (roll < weights[0]) {
        b.connector = FromConnector::kComma;
      } else if (roll - weights[0] < weights[1]) {
        b.connector = FromConnector::kCross;
      } else {
        b.connector = FromConnector::kJoin;
        b.inner_keyword = join_rng_.Percent(50);  // always drawn: a later draw must not shift
        // A LEFT JOIN of this item, now and then, when it is the one the walk added last (what
        // LeftJoinRowBound's `left_rows` bounds), every key that touches it reaches back inside
        // its own join group (rule 10), and the padded rows stay within the join's row limit.
        const std::size_t group = GroupStart(from, k);
        const auto reaches_back = [&](const PlannedKey& key) {
          const std::array<std::size_t, 2> ends = {position[key.child], position[key.parent]};
          const std::size_t other = ends[0] == k ? ends[1] : ends[0];
          return (ends[0] != k && ends[1] != k) || (other >= group && other < k);
        };
        // `rows` bounds the inner join of every item, `rows_before_last` the one without this
        // item, which only holds because this item is the one the walk added last.
        const int64_t matched = rows;
        const int64_t left_rows = rows_before_last;
        const int64_t bound = LeftJoinRowBound(matched, left_rows, last_multiplicity);
        if (allowed_.Has(Feature::kLeftJoin) && !crossed && order[k] + 1 == walked &&
            std::ranges::all_of(keys, reaches_back) && bound <= RowLimit(planned) &&
            left_rng_.Percent(kLeftPercent)) {
          b.connector = FromConnector::kLeft;
          b.outer_keyword = left_rng_.Percent(50);
          b.on_scope_start = group;
          from.rows = bound;
          // Now and then without a key (ADR 0040's OJ4c): its keys written as inequalities, a
          // nested loop whose residuals decide. Every left row then meets every right row or is
          // padded once, which bounds it, and a FULL JOIN pads every right row once more (below).
          const int64_t right_rows = b.table->rows;
          const int64_t unkeyed_left =
              SaturatingProduct(left_rows, std::max<int64_t>(1, right_rows));
          if (allowed_.Has(Feature::kCrossJoin) && allowed_.Has(Feature::kCompareColumns) &&
              allowed_.Has(Feature::kWhere) && unkeyed_left <= RowLimit(planned) &&
              keyless_rng_.Percent(kKeylessPercent)) {
            b.unkeyed = true;
            from.rows = unkeyed_left;
          }
          // Now and then a FULL JOIN instead (ADR 0037's OJ3), from a stream of its own, so a
          // query that stays LEFT is the query this seed gave before. Its ON obeys the same scope.
          // It pads its left input, so nothing that joins that input may stand above it: no key
          // between two of its items in WHERE (a CROSS JOIN's), which leaves the input a cross
          // product, and no inner ON in it that reads a comma sibling before the group. Both are
          // exit code 4 (ADR 0022's OJ3 update), where a key between such a sibling and the input
          // in WHERE joins the sibling to the whole FULL JOIN, and is answered.
          const auto stays_inside = [&](const PlannedKey& key) {
            const std::size_t at = home(key);
            const bool from_sibling = std::min(position[key.child], position[key.parent]) < group;
            return at < group || at >= k || IsJoin(from.bindings[at].connector) != from_sibling;
          };
          const int64_t full =
              b.unkeyed ? SaturatingSum(unkeyed_left, right_rows)
                        : FullJoinRowBound(matched, left_rows, last_multiplicity, b.table->rows);
          if (allowed_.Has(Feature::kFullJoin) && full <= RowLimit(planned) &&
              std::ranges::all_of(keys, stays_inside) && full_rng_.Percent(kFullPercent)) {
            b.connector = FromConnector::kFull;
            from.rows = full;
            // An inner ON in the left input draws its extra conjunct from the group alone too.
            for (std::size_t j = group + 1; j < k; ++j) {
              from.bindings[j].on_scope_start = group;
            }
          }
        }
      }
    }
    // Now and then every key compares IS NOT DISTINCT FROM (ADR 0037's OJ5b), in an inner join that
    // crosses nothing: a key's rows with a NULL in it then match each other too. The bound replays
    // the walk with them counted, each step's NULL rows a key value of their own: the first adds
    // the pairs of the two sides' NULL rows, a later one multiplies by the larger of the added
    // side's multiplicity and its NULL rows. A closing edge only removes rows, as an `=` key does.
    if (allowed_.Has(Feature::kNullEqualKeys) && !crossed &&
        std::ranges::none_of(from.bindings, [](const Binding& b) {
          return b.connector == FromConnector::kLeft || b.connector == FromConnector::kFull;
        })) {
      int64_t bound = first.rows;
      for (std::size_t i = 0; i < taken.size(); ++i) {
        const Step& step = taken[i];
        const Edge& edge = edges_[step.edge];
        const auto nulls = [this](std::size_t table, const GenKeyStats& stats) {
          return std::max<int64_t>(0, tables_[table].rows - stats.non_null);
        };
        if (i == 0) {
          bound = SaturatingSum(JoinRowBound(edge.child_stats, edge.parent_stats),
                                SaturatingProduct(nulls(edge.child, edge.child_stats),
                                                  nulls(edge.parent, edge.parent_stats)));
        } else {
          const bool forward = step.forward;
          const int64_t added = nulls(forward ? edge.parent : edge.child,
                                      forward ? edge.parent_stats : edge.child_stats);
          bound = SaturatingProduct(bound, std::max(step.multiplicity, added));
        }
      }
      if (bound <= RowLimit(planned) && null_equal_rng_.Percent(kNullEqualPercent)) {
        from.null_equal = true;
        from.rows = bound;
      }
    }
    // Distinct names: an alias for a table read again or under another name, now and then for
    // any item.
    std::vector<std::string> names;  // the bindings' names so far, lower case
    for (std::size_t k = 0; k < order.size(); ++k) {
      Binding& b = from.bindings[k];
      const bool forced = (b.by_path && !PathNamesTable(*b.table)) ||
                          std::ranges::contains(names, plan::AsciiLower(naturals[k]));
      b.aliased = allowed_.Has(Feature::kTableAlias) && (forced || join_rng_.Percent(40));
      if (forced && !b.aliased) {
        return std::nullopt;  // (the walk avoids it: Nameable)
      }
      if (b.aliased) {
        b.name = Alias(k, naturals, names);
        b.as_keyword = join_rng_.Percent(50);
      } else {
        b.name = naturals[k];
      }
      names.push_back(plan::AsciiLower(b.name));
    }
    // The bindings' columns stand now: the keys point into them.
    for (Binding& b : from.bindings) {
      b.columns = b.owned;
    }
    for (const PlannedKey& key : keys) {
      const Edge& edge = edges_[key.edge];
      const Binding& child = from.bindings[position[key.child]];
      const Binding& parent = from.bindings[position[key.parent]];
      Binding& later = from.bindings[home(key)];
      std::vector<KeyPair>& to = IsJoin(later.connector) ? later.on : from.where_keys;
      for (std::size_t c = 0; c < edge.child_columns.size(); ++c) {
        to.push_back(KeyPair{.left = &child.columns[edge.child_columns[c]],
                             .right = &parent.columns[edge.parent_columns[c]]});
      }
    }
    for (const Binding& b : from.bindings) {
      for (const GenColumn& c : b.columns) {
        const std::string name = plan::AsciiLower(c.name);
        const auto holders = std::ranges::count_if(from.bindings, [&](const Binding& other) {
          return std::ranges::any_of(other.columns,
                                     [&](const GenColumn& o) { return SameName(o.name, name); });
        });
        if (holders > 1 && !std::ranges::contains(from.shared, name)) {
          from.shared.push_back(name);
        }
      }
    }
    from.qualify = join_rng_.Below(3);
    from.crossed = crossed;
    return TryFrom(from);
  }

  // A query over one table, by name or by path, now and then through a nested block over it.
  std::optional<GeneratedQuery> TryTableAs(const GenTable& t, bool by_path) {
    FromList from;
    from.bindings.emplace_back();
    Binding& b = from.bindings.back();
    b.table = &t;
    b.by_path = by_path;
    b.name = t.name;
    b.columns = t.columns;
    from.root = t.name;
    from.rows = t.rows;
    from.any_path = by_path;
    from.other_columns = t.other_columns;
    Nest(b, from, by_path);
    return TryFrom(from);
  }

  // Wraps `b`'s table in a block that projects some of its columns, each aliased: the binding then
  // reads that block, by its own alias. Drawn from block_rng_ alone, so a query that is not nested
  // is the one this seed generated before the nesting PR. The outer block sees only the projected
  // columns, so a column the table has and the block does not is simply not there.
  void Nest(Binding& b, FromList& from, bool by_path) {
    // The block writes plain column select items, so it needs kColumns; it records that feature no
    // more than it records its own aliases, because kColumns describes the outer query's own select
    // list, from which query_gen_test infers how many rows the query returns.
    // A table read by path stays unnested: the block's `*` would then be a `SELECT *` over a path,
    // which divergence D2 keeps out of the generated grammar (query_gen_test checks for it).
    // The derived form writes an alias, so it needs that feature; the WITH form names the block
    // instead and needs none.
    // Neither form needs an alias: a WITH list names the block, and an unaliased derived table is
    // named by rule 1 (`unnamed_subquery`). Requiring kTableAlias here would tie nesting to a join
    // feature and change which form a seed picks when the join features are off.
    const bool derived = allowed_.Has(Feature::kDerivedTable);
    const bool cte = allowed_.Has(Feature::kCommonTableExpr);
    if (by_path || (!derived && !cte) || !allowed_.Has(Feature::kColumns) ||
        !block_rng_.Percent(kNestPercent)) {
      return;
    }
    std::vector<const GenColumn*> usable;
    for (const auto& c : b.table->columns) {
      if (Usable(c, by_path)) {
        usable.push_back(&c);
      }
    }
    if (usable.empty()) {
      return;
    }
    // At least one column, in table order: a projection the outer block then reads by alias.
    std::vector<GenColumn> projected;
    std::vector<std::string> inner;
    for (const GenColumn* c : usable) {
      if (!projected.empty() && !block_rng_.Percent(35)) {
        continue;
      }
      projected.push_back(*c);
      inner.push_back(c->name);
    }
    b.owned = std::move(projected);
    b.columns = b.owned;
    b.inner = std::move(inner);
    b.as_cte = cte && (!derived || block_rng_.Percent(40));
    // A WITH list names the block; a derived table takes no alias, so rule 1 names it
    // `unnamed_subquery`. Aliasing it would need kTableAlias, which is a join feature, and would
    // make a non-join query differ by whether the join features are on.
    b.name = b.as_cte ? Alias(0, {}, {}) : "unnamed_subquery";
    b.aliased = false;
    b.as_keyword = false;
    // The block names every column, so no name is shared and none needs a qualifier, and the
    // table's own skipped columns are out of reach.
    from.other_columns = false;
    from.any_path = false;
    // Now and then two or three copies of the block joined by UNION ALL (ADR 0036), and as many
    // times the rows, which every row guard of the query reads. Drawn from union_rng_ alone.
    if (allowed_.Has(Feature::kUnionAll) && union_rng_.Percent(kUnionPercent)) {
      b.copies = 2 + union_rng_.Below(2);
      from.rows *= static_cast<int64_t>(b.copies);
      // Now and then parentheses around one copy or a run of two (ADR 0039's X4a), drawn from the
      // set operations' own stream: the rows are the same.
      if (allowed_.Has(Feature::kSetOpParentheses) &&
          setop_rng_.Percent(kSetOpParenthesesPercent)) {
        b.paren_first = setop_rng_.Below(b.copies);
        b.paren_last = std::min(b.copies - 1, b.paren_first + setop_rng_.Below(2));
      }
      DrawSetOperators(b);
    }
  }

  // Now and then UNION, INTERSECT [ALL] or EXCEPT [ALL] for some of a compound's operators (ADR
  // 0039's X4b to X4d), drawn from the set operators' own stream, and then a condition per copy
  // that keeps rows of its own: a comparison of an INTEGER column with a literal inside its data's
  // non-negative range (a small one inside its type where the data's is unknown). None over a
  // DOUBLE column, whose -0.0 and NaN a deduplication may keep either way (divergence D29). The
  // row bound stays the copies' sum, which these operators and a condition only lower.
  void DrawSetOperators(Binding& b) {
    const bool union_ok = allowed_.Has(Feature::kUnion);
    const bool intersect_ok = allowed_.Has(Feature::kIntersect);
    const bool all_ok = allowed_.Has(Feature::kSetOpAll);
    const bool except_ok = allowed_.Has(Feature::kExcept);
    if ((!union_ok && !intersect_ok && !except_ok) || !allowed_.Has(Feature::kIntegerLiteral) ||
        std::ranges::any_of(b.columns,
                            [](const GenColumn& c) { return c.kind == ValueKind::kDouble; })) {
      return;
    }
    using CopyOp = Binding::CopyOp;
    std::vector<CopyOp> ops(b.copies, CopyOp::kUnionAll);
    bool any = false;
    for (std::size_t copy = 1; copy < b.copies; ++copy) {
      const std::size_t draw = operator_rng_.Below(100);
      if (draw < kUnionBelow) {
        ops[copy] = union_ok ? CopyOp::kUnion : CopyOp::kUnionAll;
      } else if (draw < kIntersectBelow) {
        ops[copy] = intersect_ok ? CopyOp::kIntersect : CopyOp::kUnionAll;
      } else if (draw < kIntersectAllBelow) {
        ops[copy] = intersect_ok && all_ok ? CopyOp::kIntersectAll : CopyOp::kUnionAll;
      } else if (draw < kExceptBelow) {
        ops[copy] = except_ok ? CopyOp::kExcept : CopyOp::kUnionAll;
      } else if (draw < kExceptAllBelow) {
        ops[copy] = except_ok && all_ok ? CopyOp::kExceptAll : CopyOp::kUnionAll;
      }
      any = any || ops[copy] != CopyOp::kUnionAll;
    }
    if (!any) {
      return;
    }
    b.ops = std::move(ops);
    std::vector<std::size_t> candidates;
    for (std::size_t i = 0; i < b.columns.size(); ++i) {
      const GenColumn& c = b.columns[i];
      if (c.kind == ValueKind::kInteger && c.data_max.value_or(c.max) >= 0) {
        candidates.push_back(i);
      }
    }
    b.conditions.assign(b.copies, std::nullopt);
    for (std::size_t copy = 0; copy < b.copies && !candidates.empty(); ++copy) {
      if (!operator_rng_.Percent(kCopyConditionPercent)) {
        continue;
      }
      const std::size_t column = candidates[operator_rng_.Below(candidates.size())];
      const GenColumn& c = b.columns[column];
      // The data's range, or a small one inside the type where the data's is unknown.
      const int64_t low = std::max<int64_t>(0, c.data_min.value_or(0));
      const int64_t high = c.data_max.value_or(std::min<int64_t>(c.max, 100));
      const auto span = static_cast<uint64_t>(high - low) + 1;
      b.conditions[copy] =
          Binding::CopyCondition{.column = column,
                                 .less = operator_rng_.Below(2) == 0,
                                 .value = low + static_cast<int64_t>(operator_rng_.Below(span))};
    }
  }

  std::optional<GeneratedQuery> TryFrom(const FromList& from) {
    from_ = &from;
    std::optional<GeneratedQuery> q = QueryFrom(from);
    from_ = nullptr;
    return q;
  }

  // A query over the FROM list: its shape, select list, WHERE (with the keys the list puts there),
  // GROUP BY, HAVING, ORDER BY, LIMIT and OFFSET. Over one binding its draws and tokens are those
  // of the query over the table alone. Fails (std::nullopt) only before its first draw from rng_.
  std::optional<GeneratedQuery> QueryFrom(const FromList& from) {
    rows_ = from.rows;
    std::vector<const GenColumn*> cols;
    std::vector<const GenColumn*> numeric;
    std::size_t columns = 0;
    std::size_t usable = 0;
    for (const Binding& b : from.bindings) {
      columns += b.columns.size();
      for (const auto& c : b.columns) {
        if (!Usable(c, from.any_path)) {
          continue;
        }
        ++usable;
        if (!allowed_.Has(Feature::kQualifiedName) && MustQualify(c)) {
          continue;  // a name of several bindings, which only a qualifier writes
        }
        cols.push_back(&c);
        // SUM and AVG arguments: numbers, and DECIMAL columns whose sum fits DECIMAL(38,s).
        if (IsNumeric(c.kind) || Summable(c, from.rows)) {
          numeric.push_back(&c);
        }
      }
    }
    std::vector<Agg> aggs;
    if (allowed_.Has(Feature::kCountStar)) {
      aggs.push_back(Agg::kCountStar);
    }
    for (const Agg agg : {Agg::kCount, Agg::kMin, Agg::kMax, Agg::kCountDistinct}) {
      if (allowed_.Has(AggFeature(agg)) && !cols.empty()) {
        aggs.push_back(agg);
      }
    }
    for (const Agg agg : {Agg::kSum, Agg::kAvg}) {
      if (allowed_.Has(AggFeature(agg)) && !numeric.empty()) {
        aggs.push_back(agg);
      }
    }
    // SELECT * reads every column of every binding (a column of several bindings needs no
    // qualifier there). A star among other items, or a qualified one, stands only where a lone one
    // could (SelectList), so it reads no column the lone one could not.
    const bool star_ok = allowed_.Has(Feature::kStar) && columns > 0 && !from.other_columns &&
                         usable == columns &&
                         (from.rows <= kStarMaxRows || allowed_.Has(Feature::kLimit));
    const std::array<unsigned, 3> weights = {
        aggs.empty() ? 0U : 60U,
        allowed_.Has(Feature::kColumns) && !cols.empty() ? 25U : 0U,
        star_ok ? 15U : 0U,
    };
    const unsigned total = weights[0] + weights[1] + weights[2];
    if (total == 0) {
      return std::nullopt;
    }
    auto roll = static_cast<unsigned>(rng_.Below(total));
    Shape shape = Shape::kStar;
    if (roll < weights[0]) {
      shape = Shape::kAggregates;
    } else if (roll - weights[0] < weights[1]) {
      shape = Shape::kColumns;
    }

    // GROUP BY: 1 or 2 keys of the aggregate shape (no DOUBLE key: both engines group -0.0 with
    // 0.0, but which of the two a group prints is the first seen, an order the engines need not
    // share).
    std::vector<const GenColumn*> keys;
    if (shape == Shape::kAggregates && allowed_.Has(Feature::kGroupBy)) {
      std::vector<const GenColumn*> candidates;
      for (const auto* c : cols) {
        if (c->kind != ValueKind::kDouble) {
          candidates.push_back(c);
        }
      }
      if (!candidates.empty() && rng_.Percent(35)) {
        const std::size_t count = 1 + rng_.Below(2);
        for (std::size_t i = 0; i < count; ++i) {
          const GenColumn* key = rng_.Pick(candidates);
          if (std::ranges::find(keys, key) == keys.end()) {
            keys.push_back(key);
          }
        }
      }
    }
    std::vector<const GenColumn*> selected_keys;
    if (allowed_.Has(Feature::kColumns)) {
      for (const auto* key : keys) {
        if (rng_.Percent(70)) {
          selected_keys.push_back(key);
        }
      }
    }

    comparable_.clear();
    for (const auto* c : cols) {
      if (CanLiteral(c->kind)) {
        comparable_.push_back(c);
      }
    }
    tokens_.clear();
    used_ = FeatureSet{};
    order_aliases_.clear();
    aggregate_aliases_.clear();
    order_positions_.clear();
    key_positions_.clear();
    constant_positions_.clear();
    aggregate_emitted_ = false;
    starred_ = false;
    select_items_ = 0;
    EmitWith(from);
    // Now and then the keys are a ROLLUP (ADR 0037's RU3), from a stream of its own: all of them,
    // or the second after the first one plain, and now and then the last one twice (a duplicate
    // set). Each set is the GROUP BY of its keys, a key NULL in the sets without it.
    std::size_t plain = keys.size();
    std::string_view wrapper = "ROLLUP";  // the keyword of the keys from `plain` on
    bool repeat = false;
    if (!keys.empty() && allowed_.Has(Feature::kRollup) && rollup_rng_.Percent(kRollupPercent)) {
      plain = keys.size() == 2 && rollup_rng_.Percent(kRollupPlainKeyPercent) ? 1 : 0;
      repeat = rollup_rng_.Percent(kRollupRepeatPercent);
      used_.Add(Feature::kRollup);
    }
    // Or GROUPING SETS (ADR 0037's RU5), from the same stream: the set of every key first (so every
    // selected key is grouped), then one or two subsets of the keys, () included, each key spelled
    // the same everywhere. A one-key set is written bare or in parentheses.
    std::vector<std::vector<std::size_t>> grouping_sets;
    std::vector<bool> bare;  // per set of one key: written without parentheses
    if (!keys.empty() && plain == keys.size() && allowed_.Has(Feature::kGroupingSets) &&
        rollup_rng_.Percent(kGroupingSetsPercent)) {
      used_.Add(Feature::kGroupingSets);
      std::vector<std::size_t> every(keys.size());
      std::ranges::iota(every, std::size_t{0});
      grouping_sets.push_back(std::move(every));
      for (std::size_t n = 1 + rollup_rng_.Below(2); n > 0; --n) {
        std::vector<std::size_t> subset;
        for (std::size_t k = 0; k < keys.size(); ++k) {
          if (rollup_rng_.Percent(50)) {
            subset.push_back(k);
          }
        }
        grouping_sets.push_back(std::move(subset));
      }
      for (const auto& set : grouping_sets) {
        bare.push_back(set.size() == 1 && rollup_rng_.Percent(50));
      }
    }
    // Or a CUBE (RU6), from the same stream, as a ROLLUP is written: all the keys, or the second
    // after the first one plain.
    if (!keys.empty() && plain == keys.size() && grouping_sets.empty() &&
        allowed_.Has(Feature::kCube) && rollup_rng_.Percent(kCubePercent)) {
      plain = keys.size() == 2 && rollup_rng_.Percent(kRollupPlainKeyPercent) ? 1 : 0;
      wrapper = "CUBE";
      used_.Add(Feature::kCube);
    }
    Keyword("SELECT");
    // Now and then DISTINCT, from a stream of its own: its rows are the distinct rows of the list,
    // whatever its shape, and its ORDER BY takes only select items (OrderBy).
    const bool distinct =
        allowed_.Has(Feature::kSelectDistinct) && distinct_rng_.Percent(kDistinctPercent);
    if (distinct) {
      used_.Add(Feature::kSelectDistinct);
      Keyword("DISTINCT");
    }
    distinct_items_ = distinct;
    SelectList(shape, star_ok, from, cols, numeric, aggs, selected_keys);
    distinct_items_ = false;
    // Now and then GROUPING() (or its alias GROUPING_ID()) of some of the keys, last in the list,
    // from the ROLLUP's stream: over a ROLLUP it tells a rolled-up NULL from one of the data, over
    // a plain GROUP BY it is 0 (ADR 0037's RU4).
    if (shape == Shape::kAggregates && !keys.empty() && allowed_.Has(Feature::kGroupingFunction) &&
        allowed_.Has(Feature::kMultipleItems) && rollup_rng_.Percent(kGroupingPercent)) {
      used_.Add(Feature::kGroupingFunction);
      used_.Add(Feature::kMultipleItems);
      ++select_items_;
      Symbol(",");
      Keyword(rollup_rng_.Percent(20) ? "GROUPING_ID" : "GROUPING");
      Symbol("(");
      const std::size_t args = 1 + rollup_rng_.Below(keys.size());
      for (std::size_t i = 0; i < args; ++i) {
        if (i > 0) {
          Symbol(",");
        }
        Column(*rollup_rng_.Pick(keys));
      }
      Symbol(")");
    }
    const std::size_t select_end = tokens_.size();
    Keyword("FROM");
    EmitFrom(from);
    const std::size_t where_start = tokens_.size();
    Where(from.where_keys, from.null_equal);
    const bool where_written = tokens_.size() > where_start;
    if (shape != Shape::kAggregates) {
      ItemValue(select_end, /*lone_star=*/shape == Shape::kStar);
    } else {
      GroupValue(select_end);
    }
    const std::size_t where_end = tokens_.size();
    // GROUP BY a constant's position alone still groups: no row over no input rows.
    const bool constant_group =
        shape == Shape::kAggregates && keys.empty() && allowed_.Has(Feature::kGroupBy) &&
        allowed_.Has(Feature::kPosition) && !constant_positions_.empty() && rng_.Percent(30);
    // A repeated key is written as its column, spelled the same both times (its tokens copied):
    // DuckDB keeps two spellings of one column (with and without a qualifier, or a column and its
    // position) as two grouping expressions, each NULL in its own sets, so that HAVING and the
    // select list can read different ones; antb1 groups by one key (docs/sql-subset.md).
    const auto key = [&](const GenColumn* column, bool position_ok) {
      const auto selected =
          std::ranges::find_if(key_positions_, [&](const auto& kp) { return kp.first == column; });
      if (position_ok && selected != key_positions_.end() && allowed_.Has(Feature::kPosition) &&
          rng_.Percent(40)) {
        Position(selected->second);
      } else {
        Column(*column);
      }
    };
    if (!grouping_sets.empty()) {
      // Each key spelled once, its tokens copied into every set that has it.
      std::vector<std::vector<Token>> spelled;
      for (const GenColumn* column : keys) {
        const std::size_t first = tokens_.size();
        key(column, true);
        spelled.emplace_back(tokens_.begin() + static_cast<std::ptrdiff_t>(first), tokens_.end());
        tokens_.resize(first);
      }
      used_.Add(Feature::kGroupBy);
      Keyword("GROUP");
      Keyword("BY");
      Keyword("GROUPING");
      Keyword("SETS");
      Symbol("(");
      for (std::size_t s = 0; s < grouping_sets.size(); ++s) {
        if (s > 0) {
          Symbol(",");
        }
        if (!bare[s]) {
          Symbol("(");
        }
        for (std::size_t i = 0; i < grouping_sets[s].size(); ++i) {
          if (i > 0) {
            Symbol(",");
          }
          const std::vector<Token>& tokens = spelled[grouping_sets[s][i]];
          tokens_.insert(tokens_.end(), tokens.begin(), tokens.end());
        }
        if (!bare[s]) {
          Symbol(")");
        }
      }
      Symbol(")");
    }
    for (std::size_t i = 0; i < keys.size() && grouping_sets.empty(); ++i) {
      if (i == 0) {
        used_.Add(Feature::kGroupBy);
        Keyword("GROUP");
        Keyword("BY");
      } else {
        Symbol(",");
      }
      if (i == plain) {
        Keyword(wrapper);
        Symbol("(");
      }
      const std::size_t first = tokens_.size();
      key(keys[i], !repeat || i + 1 < keys.size());
      if (repeat && i + 1 == keys.size()) {
        const std::vector<Token> spelled(tokens_.begin() + static_cast<std::ptrdiff_t>(first),
                                         tokens_.end());
        Symbol(",");
        tokens_.insert(tokens_.end(), spelled.begin(), spelled.end());
      }
    }
    if (plain < keys.size()) {
      Symbol(")");
    }
    if (constant_group) {
      used_.Add(Feature::kGroupBy);
      Keyword("GROUP");
      Keyword("BY");
      Position(rng_.Pick(constant_positions_));
    }
    const std::size_t group_end = tokens_.size();
    const bool having = Having(shape, from.rows, cols, numeric, aggs, keys);
    const std::size_t having_end = tokens_.size();
    distinct_ = distinct;  // set here: a block built for FROM may have changed it
    bool ordered = OrderBy(shape, cols, numeric, aggs, keys);
    const MarkSlots slots{.select_end = select_end,
                          .where_end = where_end,
                          .where_written = where_written,
                          .group_end = group_end,
                          .having_end = having_end,
                          .having = having,
                          .constant_group = constant_group,
                          .lone_star = shape == Shape::kStar};
    InMark(slots, shape, keys, ordered);
    // Where no mark was written (InForm writes nothing then), and only there: the slots stand.
    InForm(slots, shape, keys, ordered);
    // Where neither wrote a mark, and only there: the slots stand.
    CorrelatedEmptyValue(slots);
    // Where none of the three wrote anything, and only there: the slots stand.
    CorrelatedConditionValue(slots);
    // Where none of the four wrote anything, and only there: the slots stand. A GROUP BY key it
    // writes makes the block grouped, whatever it was.
    bool value_grouped = false;
    CorrelatedItemValue(slots, shape, keys, ordered, value_grouped);
    // Where none of the five wrote anything, and only there: the slots, and the ends of the inner
    // ONs EmitFrom recorded, stand. A GROUP BY key it writes makes the block grouped, as SQ5b's.
    CorrelatedExistsMark(slots, shape, keys, ordered, value_grouped);
    // Any star of the select list over more than kStarMaxRows rows takes a LIMIT, as a lone one
    // does: the guard is FROM's bound, even for a qualified star of a smaller binding.
    const bool limited = Limit(starred_ && from.rows > kStarMaxRows);
    const bool offset = Offset(limited);
    if (allowed_.Has(Feature::kSemicolon) && rng_.Percent(15)) {
      used_.Add(Feature::kSemicolon);
      Symbol(";");
    }
    GeneratedQuery q;
    q.sql = Render();
    q.table = from.root;
    q.row_bound = from.rows;
    q.features = used_;
    // A select list of constants only (no aggregate emitted) has a row per table row, unless HAVING
    // makes the query aggregate.
    const bool rows = shape != Shape::kAggregates || !keys.empty() || constant_group ||
                      value_grouped || (!aggregate_emitted_ && !having);
    q.sort = rows && !ordered ? SortMode::kRowSort : SortMode::kNoSort;
    q.unordered_limit = rows && !ordered && (limited || offset);
    return q;
  }

  // `keys`: GROUP BY keys to select too, before or after the aggregates. `star_ok`: a star may
  // stand in the list (QueryFrom). Shape::kStar writes the lone one; now and then, drawn from
  // star_rng_ alone, a second star follows it, or a projection takes one among its items.
  void SelectList(Shape shape, bool star_ok, const FromList& from,
                  const std::vector<const GenColumn*>& cols,
                  const std::vector<const GenColumn*>& numeric, const std::vector<Agg>& aggs,
                  const std::vector<const GenColumn*>& keys) {
    // A star next to another item makes a list of several items, which needs both features.
    const bool star_items =
        star_ok && allowed_.Has(Feature::kStarItems) && allowed_.Has(Feature::kMultipleItems);
    if (shape == Shape::kStar) {
      Star(from);
      select_items_ = 1;
      if (star_items && star_rng_.Percent(kSecondStarPercent)) {
        used_.Add(Feature::kStarItems);
        used_.Add(Feature::kMultipleItems);
        Symbol(",");
        Star(from);
        select_items_ = 2;
      }
      return;
    }
    std::size_t items = 1;
    if (allowed_.Has(Feature::kMultipleItems) && rng_.Percent(35)) {
      used_.Add(Feature::kMultipleItems);
      items = 2 + rng_.Below(2);
    }
    // A star before item `star_at`, or after the last one (`star_at == items`). A projection only:
    // in an aggregate query every column a star reads would have to be a GROUP BY key.
    std::optional<std::size_t> star_at;
    if (shape == Shape::kColumns && star_items && star_rng_.Percent(kStarItemPercent)) {
      star_at = star_rng_.Below(items + 1);
    }
    std::size_t emitted = 0;
    const auto star_item = [&] {
      if (emitted++ > 0) {
        Symbol(",");
      }
      used_.Add(Feature::kStarItems);
      used_.Add(Feature::kMultipleItems);
      Star(from);
    };
    // No position after a star: a position counts the star's columns, which `emitted` does not.
    const auto emit_keys = [&] {
      for (const auto* key : keys) {
        if (emitted++ > 0) {
          Symbol(",");
        }
        used_.Add(Feature::kColumns);
        Column(*key);
        if (!starred_) {
          key_positions_.emplace_back(key, emitted);
          order_positions_.push_back(emitted);
        }
      }
    };
    const bool keys_first = rng_.Percent(60);
    if (keys_first) {
      emit_keys();
    }
    for (std::size_t i = 0; i < items; ++i) {
      if (star_at == i) {
        star_item();
      }
      if (emitted++ > 0) {
        Symbol(",");
      }
      bool orderable = true;
      std::optional<std::pair<Agg, const GenColumn*>> call;
      if (allowed_.Has(Feature::kConstant) && rng_.Percent(10)) {
        // A constant item; a decimal is DECIMAL(digits, fraction digits) (ADR 0021 rule 3).
        static constexpr auto kConstants = std::to_array<std::string_view>(
            {"1", "-7", "42", "3000000000", "'k'", "'it''s'", "DATE '2020-01-02'"});
        static constexpr auto kDecimalConstants =
            std::to_array<std::string_view>({"2.5", "-0.25", "007.50", ".125"});
        used_.Add(Feature::kConstant);
        // One roll picks the constant (the roll modulo the size) and the spelling of the date; a
        // decimal constant replaces it with a second draw.
        const std::size_t roll = rng_.Below(4 * kConstants.size());
        std::string_view constant = kConstants[roll % kConstants.size()];
        if (allowed_.Has(Feature::kDecimalLiteral) && rng_.Percent(20)) {
          constant = rng_.Pick(kDecimalConstants);
          used_.Add(Feature::kDecimalLiteral);
        }
        if (constant.starts_with("DATE ")) {
          if (TypedDate(tokens_, std::string(constant.substr(5)), roll / kConstants.size())) {
            used_.Add(Feature::kCastDate);
          }
        } else if (constant.starts_with('-')) {
          Symbol("-");
          tokens_.push_back(
              {.kind = Token::Kind::kLiteral, .text = std::string(constant.substr(1))});
        } else {
          tokens_.push_back({.kind = Token::Kind::kLiteral, .text = std::string(constant)});
        }
        if (!starred_) {
          constant_positions_.push_back(emitted);
        }
      } else if (shape == Shape::kColumns) {
        const GenColumn& c = *rng_.Pick(cols);
        std::optional<bool> exact;
        if (rng_.Percent(8)) {
          exact = Case(c);
        } else if (rng_.Percent(8) && Temporal(c, /*number=*/false)) {
          exact = true;
        } else if (c.kind == ValueKind::kVarchar && rng_.Percent(20)) {
          if (StringFunction(c, rng_.Percent(50)).has_value()) {
            exact = true;
          }
        } else if (rng_.Percent(20)) {
          exact = Arithmetic(c, /*aggregated=*/false, /*summed=*/false, /*wide_modulo=*/true);
        }
        if (exact.has_value()) {
          orderable = *exact;
        } else {
          used_.Add(Feature::kColumns);
          Column(c);
        }
      } else {
        const Agg agg = rng_.Pick(aggs);
        const GenColumn* arg = agg == Agg::kCountStar ? nullptr : ArgumentOf(agg, cols, numeric);
        orderable = Orderable(agg, arg);
        const bool arithmetic = arg != nullptr && rng_.Percent(20);
        const std::optional<bool> exact = Aggregate(agg, arg, arithmetic);
        if (exact.has_value() && !*exact) {
          orderable = false;
        }
        aggregate_emitted_ = true;
        // A string or timestamp function changes the argument's values and type: HAVING has no
        // literals for them.
        if (!arg_retyped_) {
          call.emplace(agg, arg);
        }
      }
      if (allowed_.Has(Feature::kAlias) && rng_.Percent(15)) {
        used_.Add(Feature::kAlias);
        if (rng_.Percent(50)) {
          Keyword("AS");
        }
        std::string alias = std::format("a{}", i + 1);
        if (orderable) {
          order_aliases_.push_back(alias);
          if (call.has_value()) {
            aggregate_aliases_.push_back(AggregateAlias{.alias = alias, .call = *call});
          }
        }
        tokens_.push_back({.kind = Token::Kind::kAlias, .text = std::move(alias)});
      }
      if (orderable && !starred_) {
        order_positions_.push_back(emitted);
      }
    }
    if (star_at == items) {
      star_item();
    }
    if (!keys_first) {
      emit_keys();
    }
    select_items_ = emitted;
  }

  // One star of the select list: `*`, which reads every FROM item, or now and then `<name>.*`,
  // which reads one (ADR 0022 rule 5). The qualifier is rule 1's name of an item whose name the
  // generator holds (KnowsRuleOneName), written as an identifier token like any other name, and
  // never through Column(), which would record kQualifiedName and draw from join_rng_. Records
  // kStar and the type of every column the star reads, and kQualifiedStar for a qualifier.
  void Star(const FromList& from) {
    std::vector<const Binding*> nameable;
    if (allowed_.Has(Feature::kQualifiedStar)) {
      for (const Binding& b : from.bindings) {
        if (KnowsRuleOneName(b)) {
          nameable.push_back(&b);
        }
      }
    }
    const Binding* named = !nameable.empty() && star_rng_.Percent(kQualifiedStarPercent)
                               ? nameable[star_rng_.Below(nameable.size())]
                               : nullptr;
    used_.Add(Feature::kStar);
    for (const Binding& b : from.bindings) {
      if (named == nullptr || &b == named) {
        for (const auto& c : b.columns) {
          used_.Add(TypeFeature(c.kind));
        }
      }
    }
    if (named != nullptr) {
      used_.Add(Feature::kQualifiedStar);
      tokens_.push_back({.kind = Token::Kind::kIdentifier, .text = named->name});
      Symbol(".");
    }
    Symbol("*");
    starred_ = true;
  }

  // Whether Binding::name is rule 1's name of `b`: an alias, a table's name, a nested block's name,
  // or the file name of a path that names its table. A table read by path under another name (a
  // glob, say) is named by its path's text, which TryTableAs does not keep.
  static bool KnowsRuleOneName(const Binding& b) {
    return !b.by_path || b.aliased || PathNamesTable(*b.table);
  }

  // A select item's aggregate argument: a number for SUM and AVG, now and then a DATE for AVG
  // (a TIMESTAMP, as in DuckDB), any column for the others.
  const GenColumn* ArgumentOf(Agg agg, const std::vector<const GenColumn*>& cols,
                              const std::vector<const GenColumn*>& numeric) {
    if (agg == Agg::kAvg && allowed_.Has(Feature::kTimestamps) && rng_.Percent(15)) {
      std::vector<const GenColumn*> dates;
      for (const GenColumn* c : cols) {
        if (c->kind == ValueKind::kDate) {
          dates.push_back(c);
        }
      }
      if (!dates.empty()) {
        used_.Add(Feature::kTimestamps);
        return rng_.Pick(dates);
      }
    }
    return rng_.Pick(agg == Agg::kSum || agg == Agg::kAvg ? numeric : cols);
  }

  // A position in the select list (1-based) as a GROUP BY or ORDER BY item.
  void Position(std::size_t position) {
    used_.Add(Feature::kPosition);
    tokens_.push_back({.kind = Token::Kind::kLiteral, .text = std::to_string(position)});
  }

  // `arithmetic`: the argument is an arithmetic expression of the column, when one fits; returns
  // whether its values are exact then (std::nullopt: the plain column).
  //
  // Now and then an AVG of an integer or DECIMAL column becomes one of the variance family (ADR
  // 0037's AG2), drawn from a stream of its own. Only a select item's AVG gets here: ORDER BY and
  // HAVING take Orderable calls, which AVG is not, and a correlated block writes its own. Both are
  // DOUBLE values that only a value test compares. A DOUBLE column's NaN and infinities would fail
  // both engines with an out-of-range error, so it keeps its AVG. Nor does a SELECT DISTINCT's
  // item: two values a last digit apart are two rows in one engine and one in the other.
  std::optional<bool> Aggregate(Agg agg, const GenColumn* arg, bool arithmetic = false) {
    static constexpr auto kVarianceNames = std::to_array<std::string_view>(
        {"STDDEV_SAMP", "STDDEV", "STDDEV_POP", "VAR_SAMP", "VARIANCE", "VAR_POP"});
    const bool variance = agg == Agg::kAvg && arg != nullptr &&
                          (arg->kind == ValueKind::kInteger || arg->kind == ValueKind::kDecimal) &&
                          allowed_.Has(Feature::kVariance) && !distinct_items_ &&
                          variance_rng_.Percent(kVariancePercent);
    if (variance) {
      used_.Add(Feature::kVariance);
      Keyword(variance_rng_.Pick(kVarianceNames));
    } else {
      used_.Add(AggFeature(agg));
      Keyword(AggName(agg));
    }
    Symbol("(");
    std::optional<bool> exact;
    arg_retyped_ = false;
    if (arg == nullptr) {
      Symbol("*");
    } else {
      if (agg == Agg::kCountDistinct) {
        Keyword("DISTINCT");
      }
      if (arithmetic && rng_.Percent(30)) {
        exact = Case(*arg, /*aggregated=*/true, /*summed=*/agg == Agg::kSum || agg == Agg::kAvg);
      }
      // SUM and the variance family take only EXTRACT's BIGINT; AVG a TIMESTAMP too.
      if (arithmetic && !exact.has_value() && rng_.Percent(25) &&
          Temporal(*arg, /*number=*/agg == Agg::kSum || variance)) {
        exact = true;
        arg_retyped_ = true;
      }
      if (arithmetic && !exact.has_value()) {
        if (arg->kind == ValueKind::kVarchar) {
          const std::optional<ValueKind> kind = StringFunction(*arg, rng_.Percent(50));
          exact = kind.has_value() ? std::optional(true) : std::nullopt;
          arg_retyped_ = exact.has_value();
        } else {
          exact = Arithmetic(*arg, /*aggregated=*/true,
                             /*summed=*/agg == Agg::kSum || agg == Agg::kAvg);
        }
      }
      if (!exact.has_value()) {
        Column(*arg);
      }
    }
    Symbol(")");
    return exact;
  }

  // Whether the aggregate's values compare exactly in both engines (an I or T result): a sort key
  // with R values could order near-equal values differently.
  static bool Orderable(Agg agg, const GenColumn* arg) {
    switch (agg) {
      case Agg::kCountStar:
      case Agg::kCount:
      case Agg::kCountDistinct:
        return true;
      case Agg::kSum:  // an integer SUM is HUGEINT, a DECIMAL one DECIMAL(38,s)
        return arg != nullptr &&
               (arg->kind == ValueKind::kInteger || arg->kind == ValueKind::kDecimal);
      case Agg::kAvg:
        return false;
      case Agg::kMin:
      case Agg::kMax:
        return arg != nullptr && arg->kind != ValueKind::kDouble;
    }
    return false;
  }

  // ORDER BY 1 to 3 items: select aliases, and columns (a projection: any column; GROUP BY: its
  // keys) or aggregates with I or T values (an aggregate query). Returns whether it wrote one.
  bool OrderBy(Shape shape, const std::vector<const GenColumn*>& cols,
               const std::vector<const GenColumn*>& numeric, const std::vector<Agg>& aggs,
               const std::vector<const GenColumn*>& keys) {
    if (!allowed_.Has(Feature::kOrderBy) || !rng_.Percent(35)) {
      return false;
    }
    const bool aggregate = shape == Shape::kAggregates;
    // SELECT DISTINCT orders by its select items alone: aliases and positions.
    const std::vector<const GenColumn*> none;
    const std::vector<const GenColumn*>& listed = aggregate ? keys : cols;
    const std::vector<const GenColumn*>& columns = distinct_ ? none : listed;
    std::vector<std::pair<Agg, const GenColumn*>> calls;
    if (aggregate && !distinct_) {
      for (const Agg agg : aggs) {
        if (agg == Agg::kCountStar) {
          calls.emplace_back(agg, nullptr);
          continue;
        }
        const GenColumn* arg = rng_.Pick(agg == Agg::kSum || agg == Agg::kAvg ? numeric : cols);
        if (Orderable(agg, arg)) {
          calls.emplace_back(agg, arg);
        }
      }
    }
    const std::vector<std::size_t> positions =
        allowed_.Has(Feature::kPosition) ? order_positions_ : std::vector<std::size_t>{};
    if (columns.empty() && calls.empty() && order_aliases_.empty() && positions.empty()) {
      return false;
    }
    used_.Add(Feature::kOrderBy);
    Keyword("ORDER");
    Keyword("BY");
    const std::size_t items = 1 + rng_.Below(3);
    for (std::size_t i = 0; i < items; ++i) {
      if (i > 0) {
        Symbol(",");
      }
      const std::size_t pick =
          rng_.Below(columns.size() + calls.size() + order_aliases_.size() + positions.size());
      if (pick < columns.size()) {
        Column(*columns[pick]);
      } else if (pick < columns.size() + calls.size()) {
        const auto& [agg, arg] = calls[pick - columns.size()];
        Aggregate(agg, arg);
      } else if (pick < columns.size() + calls.size() + order_aliases_.size()) {
        tokens_.push_back({.kind = Token::Kind::kAlias,
                           .text = order_aliases_[pick - columns.size() - calls.size()]});
      } else {
        Position(positions[pick - columns.size() - calls.size() - order_aliases_.size()]);
      }
      const std::size_t direction = rng_.Below(10);
      if (direction < 3) {
        Keyword("DESC");
      } else if (direction < 5) {
        Keyword("ASC");
      }
      if (allowed_.Has(Feature::kNullsOrder) && rng_.Percent(20)) {
        used_.Add(Feature::kNullsOrder);
        Keyword("NULLS");
        Keyword(rng_.Percent(50) ? "FIRST" : "LAST");
      }
    }
    return true;
  }

  // The values an aggregate with I or T values takes, as a column for MakeLiteral: a count is
  // between 0 and the row count, an integer SUM gets its argument's literals, MIN and MAX are their
  // argument. Over a DECIMAL the literals take 38 digits without spare ones: SUM is DECIMAL(38,s),
  // and MIN or MAX of an arithmetic argument can be wider than the column.
  // `rows`: at least the rows the query reads.
  static GenColumn ValuesOf(int64_t rows, Agg agg, const GenColumn* arg) {
    switch (agg) {
      case Agg::kCountStar:
      case Agg::kCount:
      case Agg::kCountDistinct:
        return GenColumn{.name = {}, .kind = ValueKind::kInteger, .min = 0, .max = rows};
      case Agg::kSum:
      case Agg::kAvg:
      case Agg::kMin:
      case Agg::kMax:
        break;
    }
    GenColumn values = *arg;
    if (values.kind == ValueKind::kDecimal) {
      values.precision = 38;  // SUM is DECIMAL(38,s); an argument keeps the column's scale
    }
    return values;
  }

  // HAVING 1 or 2 conditions of an aggregate query (AND): a GROUP BY key, an aggregate call with I
  // or T values or the select alias of one, compared with a literal of its type (or [NOT] LIKE, or
  // [NOT] IN, as in WHERE). Returns whether it wrote one.
  bool Having(Shape shape, int64_t rows, const std::vector<const GenColumn*>& cols,
              const std::vector<const GenColumn*>& numeric, const std::vector<Agg>& aggs,
              const std::vector<const GenColumn*>& keys) {
    if (shape != Shape::kAggregates || !allowed_.Has(Feature::kHaving) || !rng_.Percent(25)) {
      return false;
    }
    struct Operand {
      const GenColumn* key = nullptr;
      std::optional<std::pair<Agg, const GenColumn*>> call;
      std::string alias;
      GenColumn values;
    };
    std::vector<Operand> operands;
    for (const GenColumn* key : keys) {
      if (CanLiteral(key->kind)) {
        operands.push_back(Operand{.key = key, .call = {}, .alias = {}, .values = *key});
      }
    }
    for (const Agg agg : aggs) {
      const GenColumn* arg = agg == Agg::kCountStar
                                 ? nullptr
                                 : rng_.Pick(agg == Agg::kSum || agg == Agg::kAvg ? numeric : cols);
      GenColumn values = ValuesOf(rows, agg, arg);
      if (Orderable(agg, arg) && CanLiteral(values.kind)) {
        operands.push_back(Operand{
            .key = nullptr, .call = std::pair(agg, arg), .alias = {}, .values = std::move(values)});
      }
    }
    for (const AggregateAlias& alias : aggregate_aliases_) {
      GenColumn values = ValuesOf(rows, alias.call.first, alias.call.second);
      if (CanLiteral(values.kind)) {
        operands.push_back(
            Operand{.key = nullptr, .call = {}, .alias = alias.alias, .values = std::move(values)});
      }
    }
    if (operands.empty()) {
      return false;
    }
    used_.Add(Feature::kHaving);
    Keyword("HAVING");
    const auto leaf = [&] {
      const Operand& operand = operands[rng_.Below(operands.size())];
      const auto write_operand = [&] {
        if (operand.key != nullptr) {
          Column(*operand.key);
        } else if (operand.call.has_value()) {
          Aggregate(operand.call->first, operand.call->second);
        } else {
          tokens_.push_back({.kind = Token::Kind::kAlias, .text = operand.alias});
        }
      };
      if (operand.values.kind == ValueKind::kVarchar && allowed_.Has(Feature::kLike) &&
          rng_.Percent(25)) {
        write_operand();
        Like(operand.values);
        return;
      }
      if (allowed_.Has(Feature::kIn) && rng_.Percent(15)) {
        write_operand();
        In(operand.values);
        return;
      }
      const std::string_view op = rng_.Pick(kOps);
      Literal lit = MakeLiteral(rng_, operand.values);
      used_.Add(lit.features);
      if (allowed_.Has(Feature::kLiteralFirst) && rng_.Percent(20)) {
        used_.Add(Feature::kLiteralFirst);
        tokens_.insert(tokens_.end(), lit.tokens.begin(), lit.tokens.end());
        Symbol(Flip(op));
        write_operand();
      } else {
        write_operand();
        Symbol(op);
        tokens_.insert(tokens_.end(), lit.tokens.begin(), lit.tokens.end());
      }
    };
    const std::size_t terms = 1 + rng_.Below(2);
    for (std::size_t i = 0; i < terms; ++i) {
      if (i > 0) {
        Keyword("AND");
      }
      Compound(leaf);
    }
    // Only where the query holds no other subquery, as a value inside a WHERE condition.
    const bool other_subquery =
        used_.Has(Feature::kInSubquery) || used_.Has(Feature::kScalarSubquery) ||
        used_.Has(Feature::kCorrelatedExists) || used_.Has(Feature::kCorrelatedIn) ||
        used_.Has(Feature::kCorrelatedAggregate) || used_.Has(Feature::kUncorrelatedValue) ||
        used_.Has(Feature::kConditionValue) || used_.Has(Feature::kGroupValue) ||
        used_.Has(Feature::kInMark) || used_.Has(Feature::kInForm);
    if (const std::vector<SubqueryCandidate> values = HavingValueCandidates(keys);
        !other_subquery && !values.empty() && having_value_rng_.Percent(kHavingValuePercent)) {
      Keyword("AND");
      HavingValue(values[having_value_rng_.Below(values.size())]);
    }
    return true;
  }

  // A condition of `leaf`s: now and then a parenthesized OR/AND mix of two or three of them, or
  // NOT of one (kBooleanExpressions), else one leaf.
  template <class Leaf>
  void Compound(const Leaf& leaf) {
    if (!allowed_.Has(Feature::kBooleanExpressions) || !rng_.Percent(25)) {
      leaf();
      return;
    }
    used_.Add(Feature::kBooleanExpressions);
    const auto maybe_not = [&] {
      if (rng_.Percent(20)) {
        Keyword("NOT");
        Symbol("(");
        leaf();
        Symbol(")");
      } else {
        leaf();
      }
    };
    if (rng_.Percent(30)) {
      Keyword("NOT");
      Symbol("(");
      leaf();
      Symbol(")");
      return;
    }
    Symbol("(");
    const std::size_t n = 2 + rng_.Below(2);
    for (std::size_t j = 0; j < n; ++j) {
      if (j > 0) {
        Keyword(rng_.Percent(60) ? "OR" : "AND");
      }
      maybe_not();
    }
    Symbol(")");
  }

  // OFFSET m, after (or before) the LIMIT. Returns whether it wrote one.
  bool Offset(bool limited) {
    if (!allowed_.Has(Feature::kOffset) || !rng_.Percent(limited ? 30 : 10)) {
      return false;
    }
    static constexpr auto kOffsets = std::to_array<int>({0, 1, 2, 5, 100});
    used_.Add(Feature::kOffset);
    std::vector<Token> offset;
    offset.push_back({.kind = Token::Kind::kKeyword, .text = "OFFSET"});
    offset.push_back({.kind = Token::Kind::kLiteral, .text = std::to_string(rng_.Pick(kOffsets))});
    // Before the LIMIT (the parser takes either order) now and then.
    const auto at = limited && rng_.Percent(20) ? tokens_.end() - 2 : tokens_.end();
    tokens_.insert(at, offset.begin(), offset.end());
    return true;
  }

  // WHERE with the join keys FROM leaves to it (no feature of their own beyond the join's) and
  // now and then 1 to 3 conditions (kWhere, kWhereAnd), all joined by AND.
  // Whether an aggregate may go inside a subquery's block. It records its feature on the whole
  // query, and the row-shape rule query_gen_test derives from the feature set cannot tell which
  // block an aggregate belongs to: for a select list of constants alone the query is still a row
  // per table row, so an inner aggregate would make it look like a global one. Every other select
  // list settles the shape on its own -- a column, a star, or an aggregate of its own.
  [[nodiscard]] bool InnerAggregateFits() const {
    // The select list has already been written, so used_ says what shape it settled: a column or a
    // star makes the query a row per table row whatever aggregates appear, and an aggregate of its
    // own makes it global. A list of constants alone settles nothing, and an inner aggregate would
    // then be read as the query's own. (The shape drawn is no use here: a kColumns select list of
    // constants alone records no kColumns feature.)
    return aggregate_emitted_ || used_.Has(Feature::kColumns) || used_.Has(Feature::kStar);
  }

  // The candidates this query may actually write, by the forms it is allowed and the shape of its
  // select list (pure: no draw). The IN forms need a column of the inner table; the scalar form
  // needs an aggregate, so it waits for InnerAggregateFits.
  [[nodiscard]] std::vector<SubqueryCandidate> WhereSubqueries() const {
    const bool in_form = allowed_.Has(Feature::kInSubquery);
    const bool scalar = allowed_.Has(Feature::kScalarSubquery) && InnerAggregateFits() &&
                        (allowed_.Has(Feature::kMin) || allowed_.Has(Feature::kMax) ||
                         allowed_.Has(Feature::kCountStar));
    if (!allowed_.Has(Feature::kWhere) || (!in_form && !scalar)) {
      return {};
    }
    std::vector<SubqueryCandidate> out = SubqueryCandidates();
    std::erase_if(out, [&](const SubqueryCandidate& c) {
      return c.column == nullptr ? !scalar : !in_form && !scalar;
    });
    return out;
  }

  void Where(const std::vector<KeyPair>& keys, bool null_equal = false) {
    const bool conditions =
        allowed_.Has(Feature::kWhere) && !comparable_.empty() && rng_.Percent(45);
    // An uncorrelated subquery as one more top-level AND conjunct (ADR 0022's T2b), appended after
    // the drawn conditions and never routed through Condition(), which would put it under an OR or
    // a NOT. It may be the only reason this query has a WHERE. Every draw it needs comes from the
    // fifth stream, so a query without one is the query this seed gave before.
    const std::vector<SubqueryCandidate> candidates = WhereSubqueries();
    const bool subquery = !candidates.empty() && sub_rng_.Percent(kSubqueryPercent);
    // A correlated subquery as one more top-level AND conjunct (ADR 0023's T3), on the same terms
    // and from the seventh stream. Only where the uncorrelated one did not fire, so a seed that
    // took one is untouched and a query still holds at most one subquery.
    const std::vector<CorrelatedCandidate> corr =
        subquery ? std::vector<CorrelatedCandidate>{} : CorrelatedCandidates();
    const bool correlated = !corr.empty() && corr_rng_.Percent(kCorrelatedPercent);
    // An uncorrelated value of any shape (ADR 0041's SQ4a) as one more top-level AND conjunct, on
    // the same terms and from a stream of its own, only where neither subquery above fired: a seed
    // that took one is untouched, and a query still holds at most one subquery conjunct.
    const std::vector<SubqueryCandidate> values =
        subquery || correlated ? std::vector<SubqueryCandidate>{} : ValueCandidates();
    const bool value = !values.empty() && value_rng_.Percent(kValuePercent);
    // A value inside a condition (ADR 0041's SQ1), on the same terms and from a stream of its own,
    // only where no subquery above fired.
    const std::vector<SubqueryCandidate> in_conditions = subquery || correlated || value
                                                             ? std::vector<SubqueryCandidate>{}
                                                             : ConditionValueCandidates();
    const bool condition_value =
        !in_conditions.empty() && condition_value_rng_.Percent(kConditionValuePercent);
    if (keys.empty() && !conditions && !subquery && !correlated && !value && !condition_value) {
      return;
    }
    std::size_t terms = 0;
    if (conditions) {
      used_.Add(Feature::kWhere);
      terms = 1;
      if (allowed_.Has(Feature::kWhereAnd) && rng_.Percent(40)) {
        used_.Add(Feature::kWhereAnd);
        terms = 2 + rng_.Below(2);
      }
    }
    Keyword("WHERE");
    Keys(keys, /*unkeyed=*/false, null_equal);
    for (std::size_t i = 0; i < terms; ++i) {
      if (i > 0 || !keys.empty()) {
        Keyword("AND");
      }
      Condition();
    }
    if (subquery) {
      if (terms > 0 || !keys.empty()) {
        Keyword("AND");
      }
      used_.Add(Feature::kWhere);
      SubqueryConjunct(candidates);
    }
    if (correlated) {
      if (terms > 0 || !keys.empty()) {
        Keyword("AND");
      }
      used_.Add(Feature::kWhere);
      const CorrelatedCandidate& c = corr[corr_rng_.Below(corr.size())];
      // The aggregate form where this candidate admits one, else the EXISTS form, which every
      // candidate admits.
      if (!allowed_.Has(Feature::kCorrelatedAggregate) ||
          !corr_rng_.Percent(kCorrelatedAggregatePercent) || !CorrelatedAggregate(c)) {
        CorrelatedExists(c, !conditions && from_->bindings.size() == 1);
      }
    }
    if (value) {
      if (terms > 0 || !keys.empty()) {
        Keyword("AND");
      }
      used_.Add(Feature::kWhere);
      ValueConjunct(values[value_rng_.Below(values.size())]);
    }
    if (condition_value) {
      if (terms > 0 || !keys.empty()) {
        Keyword("AND");
      }
      used_.Add(Feature::kWhere);
      ConditionValue(in_conditions[condition_value_rng_.Below(in_conditions.size())]);
    }
  }

  // The block of a subquery: `( SELECT <column | AGG(column) | COUNT(*)> FROM <table> )`, one
  // table named and one output column, and nothing else -- no WHERE, no GROUP BY, no alias -- so
  // nothing in it can read the outer query and the subquery is uncorrelated by construction.
  void SubqueryBlock(const SubqueryCandidate& c, std::optional<Agg> agg) {
    Symbol("(");
    Keyword("SELECT");
    if (agg.has_value()) {
      used_.Add(AggFeature(*agg));
      Keyword(AggName(*agg));
      Symbol("(");
      // COUNT(*) counts rows, so it never names the column a candidate carries for the IN forms:
      // COUNT(column) is a different aggregate and would record a different feature.
      if (*agg == Agg::kCountStar) {
        Symbol("*");
      } else {
        used_.Add(TypeFeature(c.column->kind));
        tokens_.push_back({.kind = Token::Kind::kIdentifier, .text = c.column->name});
      }
      Symbol(")");
    } else {
      used_.Add(TypeFeature(c.column->kind));
      tokens_.push_back({.kind = Token::Kind::kIdentifier, .text = c.column->name});
    }
    Keyword("FROM");
    used_.Add(Feature::kTableName);
    tokens_.push_back({.kind = Token::Kind::kIdentifier, .text = c.inner->name});
    Symbol(")");
  }

  // IS NOT DISTINCT FROM between two operands (ADR 0037's OJ5b).
  void NotDistinctFrom() {
    used_.Add(Feature::kNullEqualKeys);
    Keyword("IS");
    Keyword("NOT");
    Keyword("DISTINCT");
    Keyword("FROM");
  }

  // A correlated key's comparison: `=`, or now and then IS NOT DISTINCT FROM, from a stream of its
  // own so that a query without one is the query this seed gave before.
  bool CorrelatedKeyComparison() {
    if (allowed_.Has(Feature::kNullEqualKeys) && null_equal_rng_.Percent(kNullEqualPercent)) {
      NotDistinctFrom();
      return false;
    }
    Symbol("=");
    return true;
  }

  // `<outer>.<k>`, the outer end of a correlated key. Written directly rather than through
  // Column(), which draws from join_rng_ and qualifies only against the outer bindings.
  void OuterColumn(const CorrelatedCandidate& c) { OuterValue(c, *c.outer_key); }

  // `<outer>.<column>`, a column of the binding a correlated candidate reads out to, written as
  // OuterColumn writes its key.
  void OuterValue(const CorrelatedCandidate& c, const GenColumn& column) {
    used_.Add(Feature::kQualifiedName);
    used_.Add(TypeFeature(column.kind));
    tokens_.push_back({.kind = Token::Kind::kIdentifier, .text = c.outer->name});
    Symbol(".");
    tokens_.push_back({.kind = Token::Kind::kIdentifier, .text = column.name});
  }

  // `<inner>.<k>`, the inner end, qualified by the block's table name.
  void InnerColumn(const CorrelatedCandidate& c, const GenColumn& column) {
    used_.Add(Feature::kQualifiedName);
    used_.Add(TypeFeature(column.kind));
    tokens_.push_back({.kind = Token::Kind::kIdentifier, .text = c.inner->name});
    Symbol(".");
    tokens_.push_back({.kind = Token::Kind::kIdentifier, .text = column.name});
  }

  void ComputedMembershipMark(const CorrelatedCandidate& c, bool negated, bool checked_item) {
    used_.Add({Feature::kComputedMembershipMark, Feature::kCorrelatedIn,
               Feature::kBooleanExpressions, Feature::kWhere});
    Symbol("(");
    OuterColumn(c);
    if (negated) {
      Keyword("NOT");
    }
    Keyword("IN");
    Symbol("(");
    Keyword("SELECT");
    if (checked_item) {
      Keyword("CAST");
      Symbol("(");
      Keyword("CAST");
      Symbol("(");
      InnerColumn(c, *c.inner_key);
      Keyword("AS");
      Keyword("BIGINT");
      Symbol(")");
      Symbol("%");
      ValueNumber(31);
      Symbol("+");
      ValueNumber(1);
      Keyword("AS");
      Keyword("SMALLINT");
      Symbol(")");
    } else {
      InnerColumn(c, *c.inner_key);
    }
    Keyword("FROM");
    used_.Add({Feature::kTableName, Feature::kArithmetic, Feature::kIntegerLiteral});
    tokens_.push_back({.kind = Token::Kind::kIdentifier, .text = c.inner->name});
    Keyword("WHERE");
    InnerColumn(c, *c.inner_key);
    Symbol("%");
    ValueNumber(5);
    CorrelatedKeyComparison();
    OuterColumn(c);
    Symbol("%");
    ValueNumber(5);
    Symbol("+");
    ValueNumber(1);
    Symbol(")");
    Keyword("OR");
    OuterColumn(c);
    Keyword("IS");
    Keyword("NULL");
    Symbol(")");
  }

  // `[NOT] EXISTS (SELECT * FROM inner WHERE inner.k = outer.k [AND inner.x <op> outer.x])`, ADR
  // 0023's Path 1: a plain block with a key and optional residual, or a bounded keyless variant.
  // The select list is `*`, which U2 checks but does not expand, and records no shape feature.
  void CorrelatedExists(const CorrelatedCandidate& c, bool plain_outer_scan) {
    const auto original_features = used_;
    const bool membership = allowed_.Has(Feature::kCorrelatedIn) && corr_rng_.Percent(25);
    used_.Add(membership ? Feature::kCorrelatedIn : Feature::kCorrelatedExists);
    // A mixed item or a nested NOT IN can visit every pair sharing the correlation key.
    const bool bounded_membership =
        !membership || c.inner_unique ||
        (from_->bindings.size() == 1 &&
         SaturatingProduct(c.outer->table->rows, c.inner->rows) <= kMaxJoinRows);
    const GenColumn* item = c.inner_key;
    const GenColumn* probe = c.outer_key;
    if (membership) {
      const auto pairs = ResidualPairs(c);
      if (!pairs.empty()) {
        const auto& pair = pairs[corr_rng_.Below(pairs.size())];
        item = pair.first;
        probe = pair.second;
      }
    }
    const bool negated = corr_rng_.Percent(kNotExistsPercent);
    Rng item_rng = corr_rng_;
    const auto item_bucket = item_rng.Next() % 100U;
    // For a single outer input, the base row counts bound every pair the join can consider.
    const bool bounded_pairs =
        from_->bindings.size() == 1 &&
        SaturatingProduct(c.outer->table->rows, c.inner->rows) <= kMaxJoinRows;
    const bool keyless_exists = !membership && allowed_.Has(Feature::kKeylessExists) &&
                                allowed_.Has(Feature::kCompareColumns) && item_bucket >= 75 &&
                                bounded_pairs && !item_rng.Percent(50);
    const bool keyless_membership = membership && allowed_.Has(Feature::kKeylessMembership) &&
                                    allowed_.Has(Feature::kCompareColumns) && bounded_pairs &&
                                    item_bucket >= 25 && item_bucket < 50;
    // Use the unjoined half of the derived projection draw. This keeps both the two-input and
    // nested-key draws available to the other variants.
    const bool grouped_item = membership && allowed_.Has(Feature::kGroupedMembershipItem) &&
                              allowed_.Has(Feature::kGroupBy) && item_bucket >= 75 &&
                              !item_rng.Percent(50);
    const std::size_t predicate_start = tokens_.size();
    const auto draws_mark = [&](Feature feature) {
      return plain_outer_scan && allowed_.Contains({feature, Feature::kBooleanExpressions}) &&
             item_rng.Percent(50);
    };
    const bool grouped_mark = grouped_item && draws_mark(Feature::kGroupedMembershipMark);
    const bool grouped_count = grouped_mark && probe->kind == ValueKind::kInteger &&
                               allowed_.Has(Feature::kCountColumn) && item_rng.Percent(50);
    const bool grouped_min =
        grouped_mark && !grouped_count && allowed_.Has(Feature::kMin) && Orderable(Agg::kMin, item);
    const auto membership_mark = [&](Feature feature) {
      used_.Add({feature, Feature::kBooleanExpressions});
      const auto form = item_rng.Below(4);
      const bool use_case =
          form >= 2 && allowed_.Contains({Feature::kCase, Feature::kIntegerLiteral});
      const std::size_t prefix = tokens_.size();
      if (use_case) {
        used_.Add({Feature::kCase, Feature::kIntegerLiteral});
        Keyword("CASE");
        Keyword("WHEN");
      } else if (form == 1) {
        Keyword("NOT");
      }
      Symbol("(");
      std::rotate(tokens_.begin() + static_cast<std::ptrdiff_t>(predicate_start),
                  tokens_.begin() + static_cast<std::ptrdiff_t>(prefix), tokens_.end());
      Keyword("OR");
      OuterColumn(c);
      Keyword("IS");
      Keyword("NULL");
      Symbol(")");
      if (use_case) {
        Keyword("THEN");
        ValueNumber(1);
        Keyword("ELSE");
        ValueNumber(0);
        Keyword("END");
        Symbol("=");
        ValueNumber(1);
      }
    };
    if (membership) {
      OuterValue(c, grouped_item && !grouped_count && !grouped_min ? *c.outer_key : *probe);
    }
    if (negated) {
      Keyword("NOT");
    }
    Keyword(membership ? "IN" : "EXISTS");
    Symbol("(");
    // Use the upper quarter of the same draw that reserves the lower quarter for mixed items.
    // Copy the stream so disabling either projection form preserves the ordinary query.
    Rng derived_rng = corr_rng_;
    if (!grouped_item && !keyless_exists && allowed_.Has(Feature::kDerivedCorrelation) &&
        allowed_.Has(Feature::kDerivedTable) && !derived_rng.Percent(75)) {
      used_.Add(Feature::kDerivedCorrelation);
      used_.Add(Feature::kDerivedTable);
      // The nested join belongs to this shape. The general join features describe outer FROM.
      const bool joined =
          allowed_.Has(Feature::kJoinedCorrelation) &&
          (c.inner_unique ||
           SaturatingProduct(from_->rows, SaturatingProduct(c.inner->rows, c.inner->rows)) <=
               kMaxJoinRows) &&
          derived_rng.Percent(50);
      Keyword("SELECT");
      const std::string_view alias =
          SameName(c.outer->name, "binding_left") ? "binding_first" : "binding_left";
      if (joined && membership) {
        tokens_.push_back({.kind = Token::Kind::kIdentifier, .text = std::string(alias)});
        Symbol(".");
        tokens_.push_back({.kind = Token::Kind::kIdentifier, .text = item->name});
      } else {
        Symbol("*");
      }
      Keyword("FROM");
      const auto emit_input = [&] {
        Symbol("(");
        Keyword("SELECT");
        InnerColumn(c, *item);
        Keyword("FROM");
        used_.Add(Feature::kTableName);
        tokens_.push_back({.kind = Token::Kind::kIdentifier, .text = c.inner->name});
        Keyword("WHERE");
        InnerColumn(c, *c.inner_key);
        static_cast<void>(CorrelatedKeyComparison());
        OuterColumn(c);
        Symbol(")");
      };
      emit_input();
      if (joined) {
        used_.Add(Feature::kJoinedCorrelation);
        Keyword("AS");
        tokens_.push_back({.kind = Token::Kind::kIdentifier, .text = std::string(alias)});
        Keyword("CROSS");
        Keyword("JOIN");
        emit_input();
      }
      Symbol(")");
      return;
    }
    Keyword("SELECT");
    // General outer predicates and join residuals may contain checked expressions.
    const bool mixed_item = membership && plain_outer_scan && bounded_membership &&
                            allowed_.Has(Feature::kMixedMembershipItem) && item_bucket < 25;
    const bool outer_item = keyless_membership && item_rng.Percent(50);
    Rng deferred_rng = item_rng;
    // The remainder always fits SMALLINT. The checked cast makes plain-item IN evaluate
    // the correlation on candidate pairs instead of skipping unequal membership items.
    const bool checked =
        keyless_membership && !negated && !outer_item && c.inner_key->kind == ValueKind::kInteger &&
        allowed_.Contains({Feature::kArithmetic, Feature::kIntegerLiteral}) && item_rng.Percent(50);
    const bool residual_mark = keyless_membership && !checked && !outer_item &&
                               draws_mark(Feature::kResidualMembershipMark);
    const bool deferred_keyless =
        keyless_membership && !residual_mark && plain_outer_scan &&
        allowed_.Contains({Feature::kDeferredMembershipMark, Feature::kBooleanExpressions}) &&
        (outer_item || (item->kind == ValueKind::kInteger &&
                        allowed_.Contains({Feature::kArithmetic, Feature::kIntegerLiteral}))) &&
        deferred_rng.Percent(50);
    const bool projection_only_mark = deferred_keyless && outer_item && deferred_rng.Percent(50);
    const bool projection_coalesce = projection_only_mark && deferred_rng.Percent(67);
    const bool outer_first = projection_coalesce && deferred_rng.Percent(50);
    if (grouped_item) {
      if (grouped_count || grouped_min) {
        used_.Add(grouped_count ? Feature::kCountColumn : Feature::kMin);
        Keyword(grouped_count ? "COUNT" : "MIN");
        Symbol("(");
        InnerColumn(c, *item);
        Symbol(")");
      } else {
        used_.Add(Feature::kGroupedMembershipItem);
        OuterColumn(c);
      }
    } else if (mixed_item || projection_coalesce) {
      if (mixed_item) {
        used_.Add(Feature::kMixedMembershipItem);
      }
      Keyword("COALESCE");
      Symbol("(");
      if (outer_first) {
        OuterValue(c, *probe);
        Symbol(",");
        InnerColumn(c, *item);
      } else {
        InnerColumn(c, *item);
        Symbol(",");
        OuterValue(c, *probe);
      }
      Symbol(")");
    } else if (outer_item) {
      OuterValue(c, *probe);
    } else if (membership) {
      InnerColumn(c, *item);
      if (deferred_keyless) {
        used_.Add({Feature::kArithmetic, Feature::kIntegerLiteral});
        Symbol("%");
        ValueNumber(2);
      }
    } else {
      Symbol("*");
    }
    Keyword("FROM");
    used_.Add(Feature::kTableName);
    tokens_.push_back({.kind = Token::Kind::kIdentifier, .text = c.inner->name});
    if (projection_only_mark) {
      used_.Add(Feature::kKeylessMembership);
      if (deferred_rng.Percent(50)) {
        Keyword("WHERE");
        InnerColumn(c, *c.inner_key);
        Keyword("IS");
        if (deferred_rng.Percent(50)) {
          Keyword("NOT");
        }
        Keyword("NULL");
      }
      Symbol(")");
      membership_mark(Feature::kDeferredMembershipMark);
      return;
    }
    Keyword("WHERE");
    if (keyless_membership) {
      used_.Add(Feature::kKeylessMembership);
      used_.Add(Feature::kCompareColumns);
      if (residual_mark && item_rng.Percent(50)) {
        OuterColumn(c);
        Keyword("IS");
        Keyword("NOT");
        Keyword("NULL");
        Symbol(")");
        membership_mark(Feature::kResidualMembershipMark);
        return;
      }
      if (checked && !deferred_keyless) {
        used_.Add({Feature::kArithmetic, Feature::kIntegerLiteral});
        Keyword("CAST");
        Symbol("(");
      }
      InnerColumn(c, *c.inner_key);
      if (checked && !deferred_keyless) {
        Symbol("%");
        ValueNumber(16);
        Keyword("AS");
        Keyword("SMALLINT");
        Symbol(")");
      }
      Symbol("<");
      OuterColumn(c);
      Symbol(")");
      if (deferred_keyless) {
        membership_mark(Feature::kDeferredMembershipMark);
      } else if (residual_mark) {
        membership_mark(Feature::kResidualMembershipMark);
      }
      return;
    }
    if (keyless_exists) {
      used_.Add(Feature::kKeylessExists);
      const Literal bound = MakeLiteral(item_rng, *c.outer_key);
      if (item_rng.Percent(50) && allowed_.Contains(bound.features)) {
        OuterColumn(c);
        Symbol("<");
        Emit(bound.tokens);
        used_.Add(bound.features);
      } else {
        InnerColumn(c, *c.inner_key);
        used_.Add(Feature::kCompareColumns);
        Symbol("<");
        OuterColumn(c);
      }
      Symbol(")");
      return;
    }
    InnerColumn(c, *c.inner_key);
    const bool ordinary_key = CorrelatedKeyComparison();
    OuterColumn(c);
    // An optional non-equality over the same pair, which only a residual can evaluate: it keeps
    // the key, so the shape stays inside Path 1.
    const bool residual = corr_rng_.Percent(kCorrelatedResidualPercent);
    if (residual) {
      static constexpr auto kResidualOps = std::to_array<std::string_view>({"<", "<=", ">", ">="});
      used_.Add(Feature::kCompareColumns);
      Keyword("AND");
      InnerColumn(c, *c.inner_key);
      Symbol(corr_rng_.Pick(kResidualOps));
      OuterColumn(c);
    }
    if (!membership && allowed_.Has(Feature::kNestedCorrelation) &&
        allowed_.Has(Feature::kBooleanExpressions) && allowed_.Has(Feature::kCompareColumns) &&
        c.outer->table->name != c.inner->name && corr_rng_.Percent(25)) {
      const Literal literal = MakeLiteral(corr_rng_, *c.outer_key);
      if (allowed_.Contains(literal.features)) {
        used_.Add(Feature::kNestedCorrelation);
        used_.Add(Feature::kBooleanExpressions);
        used_.Add(Feature::kCompareColumns);
        used_.Add(literal.features);
        const auto nested_key = [&] {
          tokens_.push_back({.kind = Token::Kind::kIdentifier, .text = c.outer->table->name});
          Symbol(".");
          tokens_.push_back({.kind = Token::Kind::kIdentifier, .text = c.outer_key->name});
        };
        Keyword("AND");
        Symbol("(");
        Keyword("EXISTS");
        Symbol("(");
        Keyword("SELECT");
        Symbol("*");
        Keyword("FROM");
        tokens_.push_back({.kind = Token::Kind::kIdentifier, .text = c.outer->table->name});
        Keyword("WHERE");
        nested_key();
        Symbol("=");
        InnerColumn(c, *c.inner_key);
        Keyword("AND");
        nested_key();
        Symbol(">");
        Emit(literal.tokens);
        Symbol(")");
        Keyword("OR");
        OuterColumn(c);
        Symbol("<");
        InnerColumn(c, *c.inner_key);
        Symbol(")");
      }
    }
    if (!grouped_item && !mixed_item && bounded_membership && ordinary_key &&
        !used_.Has(Feature::kNestedCorrelation) && allowed_.Has(Feature::kMiddleEqualityExists)) {
      // Reuse the middle table name in the innermost block. It shadows the middle binding and
      // differs from the outer binding, so the equality must read two blocks out.
      Rng rng = corr_rng_;
      if (rng.Percent(35)) {
        used_.Add(Feature::kMiddleEqualityExists);
        Keyword("AND");
        if (rng.Percent(kNotExistsPercent)) {
          Keyword("NOT");
        }
        Keyword("EXISTS");
        Symbol("(");
        Keyword("SELECT");
        Symbol("*");
        Keyword("FROM");
        tokens_.push_back({.kind = Token::Kind::kIdentifier, .text = c.inner->name});
        Keyword("WHERE");
        InnerColumn(c, *c.inner_key);
        Symbol("=");
        OuterColumn(c);
        const Literal literal = MakeLiteral(rng, *c.inner_key);
        if (allowed_.Contains(literal.features)) {
          Keyword("AND");
          InnerColumn(c, *c.inner_key);
          Symbol(">");
          Emit(literal.tokens);
          used_.Add(literal.features);
        }
        Symbol(")");
      }
    }
    Rng enclosing_rng = corr_rng_;
    // The nested-key variant already draws from the start of this copy.
    enclosing_rng = Rng(enclosing_rng.Next());
    const auto branch_column = std::ranges::find_if(c.inner->columns, [&](const GenColumn& column) {
      return &column != c.inner_key && Usable(column, from_->any_path);
    });
    if (!membership && c.outer->table->name != c.inner->name &&
        !used_.Has(Feature::kNestedCorrelation) && !used_.Has(Feature::kMiddleEqualityExists) &&
        allowed_.Contains({Feature::kEnclosingMembershipProbe, Feature::kBooleanExpressions}) &&
        branch_column != c.inner->columns.end() && enclosing_rng.Percent(50)) {
      used_.Add({Feature::kEnclosingMembershipProbe, Feature::kBooleanExpressions});
      const GenColumn* mark_item = c.inner_key;
      const GenColumn* mark_probe = c.outer_key;
      if (enclosing_rng.Percent(50)) {
        auto pairs = ResidualPairs(c);
        std::erase_if(pairs, [&c](const auto& pair) { return pair.second == c.outer_key; });
        if (!pairs.empty()) {
          std::tie(mark_item, mark_probe) = pairs[enclosing_rng.Below(pairs.size())];
        }
      }
      Keyword("AND");
      const auto form = enclosing_rng.Below(3);
      const bool use_case =
          form == 2 && allowed_.Contains({Feature::kCase, Feature::kIntegerLiteral});
      if (use_case) {
        used_.Add({Feature::kCase, Feature::kIntegerLiteral});
        Keyword("CASE");
        Keyword("WHEN");
      } else if (form == 1) {
        Keyword("NOT");
      }
      Symbol("(");
      OuterValue(c, *mark_probe);
      if (enclosing_rng.Percent(50)) {
        Keyword("NOT");
      }
      Keyword("IN");
      Symbol("(");
      Keyword("SELECT");
      InnerColumn(c, *mark_item);
      Keyword("FROM");
      tokens_.push_back({.kind = Token::Kind::kIdentifier, .text = c.inner->name});
      const Literal cutoff = MakeLiteral(enclosing_rng, *mark_item);
      if (allowed_.Contains(cutoff.features) && enclosing_rng.Percent(75)) {
        used_.Add(cutoff.features);
        Keyword("WHERE");
        InnerColumn(c, *mark_item);
        Symbol(">");
        Emit(cutoff.tokens);
      }
      Symbol(")");
      Keyword("OR");
      InnerColumn(c, *branch_column);
      const Literal threshold = MakeLiteral(enclosing_rng, *branch_column);
      if (allowed_.Contains(threshold.features)) {
        used_.Add(threshold.features);
        Symbol(">");
        Emit(threshold.tokens);
      } else {
        Keyword("IS");
        Keyword("NULL");
      }
      Symbol(")");
      if (use_case) {
        Keyword("THEN");
        ValueNumber(1);
        Keyword("ELSE");
        ValueNumber(0);
        Keyword("END");
        Symbol("=");
        ValueNumber(1);
      }
    }
    if (grouped_item) {
      Keyword("GROUP");
      Keyword("BY");
      InnerColumn(c, *c.inner_key);
      if ((grouped_count || grouped_min) && item != c.inner_key && item_rng.Percent(50)) {
        Symbol(",");
        InnerColumn(c, *item);
      }
      if (grouped_mark &&
          allowed_.Contains({Feature::kHaving, Feature::kCountStar, Feature::kIntegerLiteral}) &&
          item_rng.Percent(50)) {
        used_.Add({Feature::kHaving, Feature::kCountStar, Feature::kIntegerLiteral});
        Keyword("HAVING");
        Keyword("COUNT");
        Symbol("(");
        Symbol("*");
        Symbol(")");
        Symbol(">");
        ValueNumber(Narrow<int64_t>(item_rng.Below(3)));
      }
    }
    Symbol(")");
    // Replace a plain EXISTS draw to keep the other subquery families in their streams.
    // Remainders can collapse many keys into one bucket. The oracle may join each
    // distinct outer binding to all inner rows, even when the original key is unique.
    Rng computed_rng = item_rng;
    if (!membership && from_->bindings.size() == 1 && c.inner_key->kind == ValueKind::kInteger &&
        SaturatingProduct(c.binding_bound, c.inner->rows) <= kMaxJoinRows &&
        !used_.Has(Feature::kNestedCorrelation) && !used_.Has(Feature::kMiddleEqualityExists) &&
        !used_.Has(Feature::kEnclosingMembershipProbe) &&
        allowed_.Contains({Feature::kComputedMembershipMark, Feature::kCorrelatedIn,
                           Feature::kBooleanExpressions, Feature::kArithmetic,
                           Feature::kIntegerLiteral}) &&
        computed_rng.Percent(75)) {
      tokens_.resize(predicate_start);
      // This plain branch writes only tokens and feature flags. Its random draws
      // stay consumed so later clauses keep their own stream positions.
      used_ = original_features;
      ComputedMembershipMark(c, negated, plain_outer_scan && computed_rng.Percent(60));
      return;
    }
    // Keep the nested draw and some top-level predicates in the same stream.
    const Feature mark_feature =
        residual ? Feature::kResidualMembershipMark : Feature::kKeyedMembershipMark;
    if (grouped_mark) {
      membership_mark(Feature::kGroupedMembershipMark);
    } else if (mixed_item && draws_mark(Feature::kDeferredMembershipMark)) {
      membership_mark(Feature::kDeferredMembershipMark);
    } else if (membership && !mixed_item && !grouped_item &&
               (residual ? bounded_membership : item_bucket >= 50 && item_bucket < 75) &&
               !used_.Has(Feature::kMiddleEqualityExists) && draws_mark(mark_feature)) {
      membership_mark(mark_feature);
    }
  }

  // Whether a correlated block may aggregate `arg` with `agg` and compare the result with a
  // literal exactly in both engines. Orderable's rule, plus AVG of a DECIMAL or an integer: ADR
  // 0021 rule 13 and ADR 0037's AG1 make both agree bit for bit, while a DOUBLE AVG adds its values
  // in another order in each engine and is only accurate to about one ulp -- which a value test
  // tolerates and a WHERE comparison, deciding row membership, does not. Orderable itself is left
  // alone: widening it would move every existing HAVING and ORDER BY seed.
  static bool CorrelatedAggregateFits(Agg agg, const GenColumn* arg) {
    if (agg == Agg::kAvg) {
      return arg != nullptr &&
             (arg->kind == ValueKind::kDecimal || arg->kind == ValueKind::kInteger);
    }
    return (agg == Agg::kSum || agg == Agg::kMin || agg == Agg::kMax) && Orderable(agg, arg);
  }

  // `<lit> <op> (SELECT <AGG>(inner.c) FROM inner WHERE inner.k = outer.k)`, or the mirror, ADR
  // 0023's Path 2: an ungrouped aggregate under a NULL-rejecting comparison that is a top-level
  // WHERE conjunct, correlated through two columns with an exact common key type. The other operand
  // is a literal: comparing against an outer column needs a result-type rule for divergence D13
  // that the generator does not have, and the hand-written .slt records cover that shape.
  // Returns whether it wrote one.
  bool CorrelatedAggregate(const CorrelatedCandidate& c) {
    std::vector<std::pair<Agg, const GenColumn*>> calls;
    for (const Agg agg : {Agg::kSum, Agg::kAvg, Agg::kMin, Agg::kMax}) {
      if (!allowed_.Has(AggFeature(agg))) {
        continue;
      }
      for (const GenColumn& arg : c.inner->columns) {
        if (CorrelatedAggregateFits(agg, &arg) &&
            CanLiteral(ValuesOf(c.inner->rows, agg, &arg).kind)) {
          calls.emplace_back(agg, &arg);
        }
      }
    }
    if (calls.empty()) {
      return false;
    }
    const auto [agg, arg] = calls[corr_rng_.Below(calls.size())];
    const Literal lit = MakeLiteral(corr_rng_, ValuesOf(c.inner->rows, agg, arg));
    const std::string_view op = corr_rng_.Pick(kOps);
    const bool literal_first = corr_rng_.Percent(50);
    used_.Add(Feature::kCorrelatedAggregate);
    used_.Add(AggFeature(agg));
    used_.Add(lit.features);
    if (literal_first) {
      tokens_.insert(tokens_.end(), lit.tokens.begin(), lit.tokens.end());
      Symbol(Flip(op));
    }
    Symbol("(");
    Keyword("SELECT");
    Keyword(AggName(agg));
    Symbol("(");
    InnerColumn(c, *arg);
    Symbol(")");
    Keyword("FROM");
    used_.Add(Feature::kTableName);
    tokens_.push_back({.kind = Token::Kind::kIdentifier, .text = c.inner->name});
    Keyword("WHERE");
    const bool keyless = allowed_.Has(Feature::kKeylessDomainAggregate) &&
                         allowed_.Has(Feature::kCompareColumns) &&
                         SaturatingProduct(c.binding_bound, c.inner->rows) <= kMaxJoinRows &&
                         keyless_domain_rng_.Percent(25);
    const GenColumn* inner_key = c.inner_key;
    // Use a copy so a mixed-width key never perturbs the surrounding clauses.
    Rng widen_rng = corr_rng_;
    if (!keyless && allowed_.Has(Feature::kWidenedScalarKey) &&
        c.outer_key->kind == ValueKind::kInteger && widen_rng.Below(4) == 0) {
      std::vector<const GenColumn*> alternatives;
      for (const GenColumn& column : c.inner->columns) {
        if (column.kind == ValueKind::kInteger && !OneSqlType(column, *c.outer_key)) {
          alternatives.push_back(&column);
        }
      }
      if (!alternatives.empty()) {
        inner_key = widen_rng.Pick(alternatives);
        used_.Add(Feature::kWidenedScalarKey);
      }
    }
    // A positive divisor gives a many-to-one key without overflow, including at signed minima.
    const bool computed = !keyless && inner_key == c.inner_key &&
                          inner_key->kind == ValueKind::kInteger &&
                          allowed_.Contains({Feature::kComputedScalarKey, Feature::kArithmetic,
                                             Feature::kIntegerLiteral}) &&
                          (agg == Agg::kMin || agg == Agg::kMax) && computed_key_rng_.Percent(35);
    const auto mod = [&] {
      Symbol("%");
      ValueNumber(7);
      used_.Add({Feature::kComputedScalarKey, Feature::kArithmetic, Feature::kIntegerLiteral});
    };
    const bool inner_expr = computed && computed_key_rng_.Percent(50);
    InnerColumn(c, *inner_key);
    if (inner_expr) {
      mod();
    }
    if (keyless) {
      used_.Add(Feature::kKeylessDomainAggregate);
      used_.Add(Feature::kCompareColumns);
      Symbol("<");
    } else {
      CorrelatedKeyComparison();
    }
    OuterColumn(c);
    if (computed && (!inner_expr || computed_key_rng_.Percent(50))) {
      mod();
    }
    if (!computed && !keyless && inner_key == c.inner_key &&
        allowed_.Has(Feature::kKeyedDomainAggregate) && allowed_.Has(Feature::kWhereAnd) &&
        domain_rng_.Percent(35)) {
      auto pairs = ResidualPairs(c);
      std::erase_if(pairs, [&c](const auto& pair) { return pair.second == c.outer_key; });
      if (!pairs.empty()) {
        const auto& [inner, outer] = pairs[domain_rng_.Below(pairs.size())];
        used_.Add(Feature::kKeyedDomainAggregate);
        used_.Add(Feature::kWhereAnd);
        used_.Add(Feature::kCompareColumns);
        Keyword("AND");
        InnerColumn(c, *inner);
        Symbol("<");
        OuterValue(c, *outer);
      }
    }
    // Group by the correlation key to produce zero or one group per binding. A second
    // grouping key exercises SINGLE when the measured inner key is already unique.
    // Copy the stream so that enabling this draw never changes an unrelated clause.
    Rng group_rng = corr_rng_;
    if (!computed && !keyless && inner_key == c.inner_key &&
        !used_.Has(Feature::kKeyedDomainAggregate) && allowed_.Has(Feature::kGroupBy) &&
        allowed_.Has(Feature::kCorrelatedSingle) && group_rng.Percent(25)) {
      used_.Add(Feature::kCorrelatedSingle);
      used_.Add(Feature::kGroupBy);
      Keyword("GROUP");
      Keyword("BY");
      InnerColumn(c, *c.inner_key);
      if (c.inner_unique && c.inner_key != arg) {
        Symbol(",");
        InnerColumn(c, *arg);
      }
    } else if (!keyless && !used_.Has(Feature::kKeyedDomainAggregate) &&
               allowed_.Contains({Feature::kScalarOuterCondition, Feature::kWhereAnd})) {
      Rng predicate_rng = corr_rng_;
      auto columns = BranchColumns(c);
      std::erase(columns, c.outer_key);
      if (!columns.empty() && predicate_rng.Percent(45)) {
        const GenColumn& column = *predicate_rng.Pick(columns);
        used_.Add({Feature::kScalarOuterCondition, Feature::kWhereAnd});
        Keyword("AND");
        OuterValue(c, column);
        const Literal bound = MakeLiteral(predicate_rng, column);
        if (allowed_.Contains(bound.features)) {
          used_.Add(bound.features);
          Symbol(predicate_rng.Pick(kOps));
          Emit(bound.tokens);
        } else {
          Keyword("IS");
          Keyword("NULL");
        }
      }
    }
    Symbol(")");
    if (!literal_first) {
      Symbol(op);
      tokens_.insert(tokens_.end(), lit.tokens.begin(), lit.tokens.end());
    }
    return true;
  }

  // One top-level conjunct: `probe [NOT] IN (block)`, `NOT (probe IN (block))`, or
  // `probe <op> (block)` and its mirror, the block holding an aggregate then.
  void SubqueryConjunct(const std::vector<SubqueryCandidate>& candidates) {
    std::vector<const SubqueryCandidate*> in_forms;
    for (const SubqueryCandidate& c : candidates) {
      if (c.column != nullptr) {
        in_forms.push_back(&c);
      }
    }
    const bool can_in = allowed_.Has(Feature::kInSubquery) && !in_forms.empty();
    const bool can_scalar = std::ranges::any_of(
        candidates, [this](const SubqueryCandidate& c) { return !ScalarAggs(c).empty(); });
    if (can_in && (!can_scalar || sub_rng_.Percent(55))) {
      // A NOT IN set that holds a NULL keeps no row at all. Both engines agree, so it is correct
      // SQL, but the answer is then empty whatever the data: prefer a set without one, and take a
      // NULL-carrying set now and then so the behaviour is still generated.
      const bool negated = sub_rng_.Percent(40);
      std::vector<const SubqueryCandidate*> pool = in_forms;
      if (negated && !sub_rng_.Percent(15)) {
        std::vector<const SubqueryCandidate*> full;
        for (const SubqueryCandidate* c : in_forms) {
          if (c->non_null == c->inner->rows) {
            full.push_back(c);
          }
        }
        if (!full.empty()) {
          pool = std::move(full);
        }
      }
      const SubqueryCandidate& c = *pool[sub_rng_.Below(pool.size())];
      used_.Add(Feature::kInSubquery);
      const bool prefix_not =
          negated && allowed_.Has(Feature::kBooleanExpressions) && sub_rng_.Percent(30);
      if (prefix_not) {
        used_.Add(Feature::kBooleanExpressions);
        Keyword("NOT");
        Symbol("(");
      }
      Column(*c.probe);
      if (negated && !prefix_not) {
        Keyword("NOT");
      }
      Keyword("IN");
      SubqueryBlock(c, std::nullopt);
      if (prefix_not) {
        Symbol(")");
      }
      return;
    }
    std::vector<const SubqueryCandidate*> pool;
    for (const SubqueryCandidate& c : candidates) {
      if (!ScalarAggs(c).empty()) {
        pool.push_back(&c);
      }
    }
    const SubqueryCandidate& c = *pool[sub_rng_.Below(pool.size())];
    const std::vector<Agg> aggs = ScalarAggs(c);
    const Agg agg = aggs[sub_rng_.Below(aggs.size())];
    used_.Add(Feature::kScalarSubquery);
    const std::string_view op = kOps[sub_rng_.Below(kOps.size())];
    if (allowed_.Has(Feature::kLiteralFirst) && sub_rng_.Percent(30)) {
      used_.Add(Feature::kLiteralFirst);
      SubqueryBlock(c, agg);
      Symbol(Flip(op));
      Column(*c.probe);
      return;
    }
    Column(*c.probe);
    Symbol(op);
    SubqueryBlock(c, agg);
  }

  // The aggregates a candidate's block may hold: COUNT(*) when the probe reaches the row count,
  // and MIN/MAX of the inner column, whose result is that column's own type and so needs no type
  // rule of its own beyond the edge's.
  [[nodiscard]] std::vector<Agg> ScalarAggs(const SubqueryCandidate& c) const {
    std::vector<Agg> aggs;
    if (!allowed_.Has(Feature::kScalarSubquery) || !InnerAggregateFits()) {
      return aggs;  // the same gate WhereSubqueries applies: an inner aggregate must fit
    }
    if (allowed_.Has(Feature::kCountStar) && c.inner->rows <= ProbeMax(*c.probe) &&
        c.probe->kind == ValueKind::kInteger) {
      aggs.push_back(Agg::kCountStar);
    }
    if (c.column != nullptr) {
      for (const Agg agg : {Agg::kMin, Agg::kMax}) {
        if (allowed_.Has(AggFeature(agg))) {
          aggs.push_back(agg);
        }
      }
    }
    return aggs;
  }

  // The candidates of an uncorrelated value (ADR 0041's SQ4a): those with a column of the inner
  // table, which every block selects (pure: no draw).
  [[nodiscard]] std::vector<SubqueryCandidate> ValueCandidates() const {
    if (!allowed_.Has(Feature::kUncorrelatedValue) || !allowed_.Has(Feature::kWhere)) {
      return {};
    }
    std::vector<SubqueryCandidate> out = SubqueryCandidates();
    std::erase_if(out, [](const SubqueryCandidate& c) { return c.column == nullptr; });
    return out;
  }

  // The candidates of a value inside a condition (ADR 0041's SQ1): those of ValueCandidates (pure:
  // no draw).
  [[nodiscard]] std::vector<SubqueryCandidate> ConditionValueCandidates() const {
    if (!allowed_.Has(Feature::kConditionValue) || !allowed_.Has(Feature::kWhere)) {
      return {};
    }
    std::vector<SubqueryCandidate> out = SubqueryCandidates();
    std::erase_if(out, [](const SubqueryCandidate& c) { return c.column == nullptr; });
    return out;
  }

  // One top-level conjunct with an uncorrelated value inside it (ADR 0041's SQ1): under OR or NOT,
  // in a CASE, plus 1 where neither the value nor the probe can overflow, as both values of an IN
  // list or a BETWEEN, two values compared, or [NOT] EXISTS under OR or in a CASE. Its value blocks
  // are ValueBody's and its EXISTS blocks ExistsBody's, so no generated query meets the row error,
  // nor an error that the order of evaluation could hide (divergences D16 and D35). A form the
  // allowed features rule out is the plain comparison instead, with no draw of its own.
  void ConditionValue(const SubqueryCandidate& c) {
    block_draws_ = &condition_value_rng_;
    form_rng_ = &condition_value_rng_;
    form_feature_ = Feature::kConditionValue;
    ConditionValueForm(c);
    block_draws_ = nullptr;
  }

  // The same forms as one more conjunct of HAVING (ADR 0041's SQ1b), whose probe is a GROUP BY key.
  void HavingValue(const SubqueryCandidate& c) {
    block_draws_ = &having_value_rng_;
    form_rng_ = &having_value_rng_;
    form_feature_ = Feature::kHavingValue;
    ConditionValueForm(c);
    block_draws_ = nullptr;
  }

  // The candidates of a value in HAVING: those of a value inside a condition whose probe is a
  // GROUP BY key (pure: no draw).
  [[nodiscard]] std::vector<SubqueryCandidate> HavingValueCandidates(
      const std::vector<const GenColumn*>& keys) const {
    if (!allowed_.Has(Feature::kHavingValue)) {
      return {};
    }
    std::vector<SubqueryCandidate> out = SubqueryCandidates();
    std::erase_if(out, [&keys](const SubqueryCandidate& c) {
      return c.column == nullptr || std::ranges::find(keys, c.probe) == keys.end();
    });
    return out;
  }

  // One more select item holding an uncorrelated value (ADR 0041's SQ2a), in a projection (no
  // aggregate, no GROUP BY) whose query holds no other subquery: the value alone, or `CASE WHEN
  // <condition> THEN 1 ELSE 0 END` over one of ConditionValueForm's conditions. It is written after
  // WHERE, which tells whether another subquery fired, and moved to `at`, the end of the select
  // list. It is no ORDER BY item. Its value blocks are ValueBody's and its EXISTS blocks
  // ExistsBody's, so no generated query meets the row error.
  // `lone_star`: the list is Shape::kStar's, so the item makes it a star among items.
  void ItemValue(std::size_t at, bool lone_star) {
    const bool other_subquery =
        used_.Has(Feature::kInSubquery) || used_.Has(Feature::kScalarSubquery) ||
        used_.Has(Feature::kCorrelatedExists) || used_.Has(Feature::kCorrelatedIn) ||
        used_.Has(Feature::kCorrelatedAggregate) || used_.Has(Feature::kUncorrelatedValue) ||
        used_.Has(Feature::kConditionValue) || used_.Has(Feature::kInMark) ||
        used_.Has(Feature::kInForm);
    if (other_subquery || !allowed_.Has(Feature::kItemValue) ||
        !allowed_.Has(Feature::kMultipleItems) ||
        (lone_star && !allowed_.Has(Feature::kStarItems))) {
      return;
    }
    const std::vector<SubqueryCandidate> values = ItemValueCandidates();
    if (values.empty() || !item_value_rng_.Percent(kItemValuePercent)) {
      return;
    }
    const SubqueryCandidate& c = values[item_value_rng_.Below(values.size())];
    const std::size_t end = tokens_.size();
    block_draws_ = &item_value_rng_;
    form_rng_ = &item_value_rng_;
    form_feature_ = Feature::kItemValue;
    used_.Add(Feature::kItemValue);
    used_.Add(Feature::kMultipleItems);
    if (lone_star) {
      used_.Add(Feature::kStarItems);
    }
    Symbol(",");
    if (allowed_.Has(Feature::kCase) && allowed_.Has(Feature::kIntegerLiteral) &&
        item_value_rng_.Percent(50)) {
      used_.Add(Feature::kCase);
      used_.Add(Feature::kIntegerLiteral);
      Keyword("CASE");
      Keyword("WHEN");
      ConditionValueForm(c);
      Keyword("THEN");
      ValueNumber(1);
      Keyword("ELSE");
      ValueNumber(0);
      Keyword("END");
    } else {
      ValueBlock(c);
    }
    block_draws_ = nullptr;
    std::rotate(tokens_.begin() + static_cast<std::ptrdiff_t>(at),
                tokens_.begin() + static_cast<std::ptrdiff_t>(end), tokens_.end());
  }

  // One more select item holding an uncorrelated value in a block that aggregates (ADR 0041's
  // SQ2b), on ItemValue's terms: `COUNT(CASE WHEN <condition> THEN probe END)`, a value inside an
  // aggregate's argument that reads a column (one of values alone waits for constant aggregate
  // arguments), computed per row; or the value alone, joined after the aggregation. The COUNT makes
  // a list of constants a global aggregate, so it counts as an aggregate of the list's.
  void GroupValue(std::size_t at) {
    const bool other_subquery =
        used_.Has(Feature::kInSubquery) || used_.Has(Feature::kScalarSubquery) ||
        used_.Has(Feature::kCorrelatedExists) || used_.Has(Feature::kCorrelatedIn) ||
        used_.Has(Feature::kCorrelatedAggregate) || used_.Has(Feature::kUncorrelatedValue) ||
        used_.Has(Feature::kConditionValue) || used_.Has(Feature::kInMark) ||
        used_.Has(Feature::kInForm);
    if (other_subquery || !allowed_.Has(Feature::kGroupValue) ||
        !allowed_.Has(Feature::kMultipleItems)) {
      return;
    }
    std::vector<SubqueryCandidate> values = SubqueryCandidates();
    std::erase_if(values, [](const SubqueryCandidate& c) { return c.column == nullptr; });
    if (values.empty() || !group_value_rng_.Percent(kGroupValuePercent)) {
      return;
    }
    const SubqueryCandidate& c = values[group_value_rng_.Below(values.size())];
    const std::size_t end = tokens_.size();
    block_draws_ = &group_value_rng_;
    form_rng_ = &group_value_rng_;
    form_feature_ = Feature::kGroupValue;
    used_.Add(Feature::kGroupValue);
    used_.Add(Feature::kMultipleItems);
    Symbol(",");
    if (allowed_.Has(Feature::kCountColumn) && allowed_.Has(Feature::kCase) &&
        group_value_rng_.Percent(50)) {
      used_.Add(Feature::kCountColumn);
      used_.Add(Feature::kCase);
      aggregate_emitted_ = true;
      Keyword("COUNT");
      Symbol("(");
      Keyword("CASE");
      Keyword("WHEN");
      ConditionValueForm(c);
      Keyword("THEN");
      Column(*c.probe);
      Keyword("END");
      Symbol(")");
    } else {
      ValueBlock(c);
    }
    block_draws_ = nullptr;
    std::rotate(tokens_.begin() + static_cast<std::ptrdiff_t>(at),
                tokens_.begin() + static_cast<std::ptrdiff_t>(end), tokens_.end());
  }

  // Where InMark may write in the block QueryFrom has just written: the token positions where its
  // select list, its WHERE, its GROUP BY and its HAVING end, and what the block holds.
  struct MarkSlots {
    std::size_t select_end = 0;
    std::size_t where_end = 0;
    bool where_written = false;  // WHERE holds something: a mark there is one more AND conjunct
    std::size_t group_end = 0;   // where HAVING starts (a GROUP BY key goes before it)
    std::size_t having_end = 0;
    bool having = false;          // HAVING was written
    bool constant_group = false;  // GROUP BY a constant's position
    bool lone_star = false;       // the list is Shape::kStar's
  };

  // One uncorrelated IN or NOT IN inside a condition (ADR 0041's SQ7a), a null-aware mark, where
  // the query holds no other subquery. It is drawn last, once ORDER BY is written, from a stream of
  // its own, so it displaces no other subquery and a query without one is the query its seed gave
  // before; its tokens are written at the end and moved to their place (PlaceMark). A conjunct is
  // never a bare IN, which would be a semi or anti join (kInSubquery), but an OR, a NOT or a CASE
  // over it. Its probe reads a column, never arithmetic that can overflow, and the block holds no
  // value that can fail. `ordered`: whether the block has an ORDER BY; set when this writes the
  // first one.
  void InMark(const MarkSlots& slots, Shape shape, const std::vector<const GenColumn*>& keys,
              bool& ordered) {
    const bool other_subquery =
        used_.Has(Feature::kInSubquery) || used_.Has(Feature::kScalarSubquery) ||
        used_.Has(Feature::kCorrelatedExists) || used_.Has(Feature::kCorrelatedIn) ||
        used_.Has(Feature::kCorrelatedAggregate) || used_.Has(Feature::kUncorrelatedValue) ||
        used_.Has(Feature::kConditionValue) || used_.Has(Feature::kHavingValue) ||
        used_.Has(Feature::kItemValue) || used_.Has(Feature::kGroupValue) ||
        used_.Has(Feature::kInForm);
    if (other_subquery || !allowed_.Has(Feature::kInMark)) {
      return;
    }
    const std::vector<SubqueryCandidate> candidates = MarkCandidates();
    if (candidates.empty() || !in_mark_rng_.Percent(kInMarkPercent)) {
      return;
    }
    const SubqueryCandidate& c = candidates[in_mark_rng_.Below(candidates.size())];
    mark_rng_ = &in_mark_rng_;
    in_form_.reset();
    PlaceMark(slots, shape, keys, ordered, c, Feature::kInMark);
  }

  // The candidates of a mark: a probe column WHERE can compare with a literal (an OR's other
  // branch), against a column of the inner table (pure: no draw).
  [[nodiscard]] std::vector<SubqueryCandidate> MarkCandidates() const {
    std::vector<SubqueryCandidate> candidates = SubqueryCandidates();
    std::erase_if(candidates, [this](const SubqueryCandidate& c) {
      return c.column == nullptr || std::ranges::find(comparable_, c.probe) == comparable_.end();
    });
    return candidates;
  }

  // What InForm draws for the mark it writes (ADR 0041's SQ7b): each IN spelled `= ANY` or
  // `= SOME` and each NOT IN `<> ALL` or `!= ALL`; a literal of the set's type family as the probe
  // of every IN; a set operation over these arms as the set. At least one of the three, so that
  // the query holds a form InMark never writes.
  struct InFormDraw {
    bool quantified = false;
    std::optional<Literal> literal;
    std::vector<SubqueryCandidate> arms;  // none: the set is MarkSet's block
  };

  // SQ7b's IN forms (ADR 0041), where the query holds no other subquery and InMark wrote no mark:
  // drawn right after it, from a stream of its own, so that a query without one is the query its
  // seed gave before. It is a mark written InMark's way (PlaceMark), in WHERE, HAVING, a select
  // item or ORDER BY, with InFormDraw's forms; in WHERE and HAVING it may also be the bare IN (a
  // semi or an anti join) or `NOT NOT (probe IN (set))` and `NOT (probe NOT IN (set))`, which fold
  // into one. A literal probe is of the set's family (an integer against integers, a string
  // against strings or dates), never a number against a VARCHAR or a DATE nor a string against a
  // number; a set operation's arms read one column of the set column's own type each, unqualified,
  // from one named table, so they read no enclosing block; neither the compound nor an arm has an
  // ORDER BY or a LIMIT. The other quantified comparisons (`< ANY`, `= ALL`) are never written.
  void InForm(const MarkSlots& slots, Shape shape, const std::vector<const GenColumn*>& keys,
              bool& ordered) {
    const bool other_subquery =
        used_.Has(Feature::kInSubquery) || used_.Has(Feature::kScalarSubquery) ||
        used_.Has(Feature::kCorrelatedExists) || used_.Has(Feature::kCorrelatedIn) ||
        used_.Has(Feature::kCorrelatedAggregate) || used_.Has(Feature::kUncorrelatedValue) ||
        used_.Has(Feature::kConditionValue) || used_.Has(Feature::kHavingValue) ||
        used_.Has(Feature::kItemValue) || used_.Has(Feature::kGroupValue) ||
        used_.Has(Feature::kInMark);
    if (other_subquery || !allowed_.Has(Feature::kInForm)) {
      return;
    }
    const std::vector<SubqueryCandidate> candidates = MarkCandidates();
    if (candidates.empty() || !in_form_rng_.Percent(kInFormPercent)) {
      return;
    }
    const SubqueryCandidate& c = candidates[in_form_rng_.Below(candidates.size())];
    // The arms a set operation may read: the columns of the set column's own type (DECIMAL: its
    // precision and scale too) that the same probe has candidates for, c's among them.
    std::vector<SubqueryCandidate> arms;
    if (allowed_.Has(Feature::kUnionAll)) {
      for (const SubqueryCandidate& other : candidates) {
        if (other.probe == c.probe && other.column->kind == c.column->kind &&
            (c.column->kind != ValueKind::kDecimal ||
             (other.column->precision == c.column->precision &&
              other.column->scale == c.column->scale))) {
          arms.push_back(other);
        }
      }
    }
    InFormDraw draw;
    draw.quantified = in_form_rng_.Percent(55);
    bool literal = in_form_rng_.Percent(30);
    bool setop = !arms.empty() && in_form_rng_.Percent(45);
    if (!draw.quantified && !literal && !setop) {
      switch (in_form_rng_.Below(3)) {
        case 0:
          draw.quantified = true;
          break;
        case 1:
          literal = true;
          break;
        default:
          setop = !arms.empty();
          draw.quantified = arms.empty();
          break;
      }
    }
    if (literal) {
      draw.literal = ProbeLiteral(*c.column);
      if (!draw.literal.has_value() && !setop) {
        draw.quantified = true;  // the features rule the literal out
      }
    }
    if (setop) {
      draw.arms = std::move(arms);
    }
    mark_rng_ = &in_form_rng_;
    in_form_ = std::move(draw);
    PlaceMark(slots, shape, keys, ordered, c, Feature::kInForm);
    in_form_.reset();
  }

  // A literal of the set column's type family, InForm's probe: one of its values or a small
  // number, never a fraction against integers nor DuckDB's DOUBLE spelling of a DECIMAL (an IN's
  // keys are never DOUBLE), or a string or a date as MakeLiteral writes one (a date also as a
  // string). std::nullopt where the allowed features rule it out.
  std::optional<Literal> ProbeLiteral(const GenColumn& set) {
    if (set.kind == ValueKind::kVarchar || set.kind == ValueKind::kDate) {
      if (!CanLiteral(set.kind)) {
        return std::nullopt;
      }
      Literal lit = MakeLiteral(in_form_rng_, set);
      if (!allowed_.Contains(lit.features)) {
        return std::nullopt;
      }
      return lit;
    }
    static constexpr auto kSmall = std::to_array<std::string_view>({"0", "1", "2", "3", "-1"});
    std::string text = !set.samples.empty() && in_form_rng_.Percent(70)
                           ? in_form_rng_.Pick(set.samples)
                           : std::string(in_form_rng_.Pick(kSmall));
    if (set.kind == ValueKind::kInteger && text.contains('.')) {
      text.resize(text.find('.'));
    }
    Literal lit;
    lit.features.Add(text.contains('.') ? Feature::kDecimalLiteral : Feature::kIntegerLiteral);
    if (text.starts_with('-')) {
      lit.features.Add(Feature::kNegativeLiteral);
    }
    if (!allowed_.Contains(lit.features)) {
      return std::nullopt;
    }
    lit.tokens.push_back({.kind = Token::Kind::kLiteral, .text = std::move(text)});
    return lit;
  }

  // A call of SQ6's block (ADR 0041's SQ6): an aggregate and its argument (none for COUNT(*)), or,
  // where `variance` is set, one of the variance family over the argument.
  struct EmptyCall {
    Agg agg = Agg::kCountStar;
    const GenColumn* arg = nullptr;
    bool variance = false;

    // COUNT(*), COUNT(x) and COUNT(DISTINCT x): 0 over no rows, where every other call is NULL.
    [[nodiscard]] bool Counts() const {
      return !variance &&
             (agg == Agg::kCountStar || agg == Agg::kCount || agg == Agg::kCountDistinct);
    }
  };

  // The calls SQ6's block over `inner` may write (pure: no draw). `counts`: COUNT(*), COUNT(x) and
  // COUNT(DISTINCT x) of any column but a DOUBLE one (whose NaN and -0.0 DISTINCT may tell apart
  // differently). `values`: SUM, AVG, MIN and MAX where CorrelatedAggregateFits and a literal of
  // their values can be written. `variances`: the variance family over an integer or DECIMAL
  // argument, as AG2 writes it.
  void EmptyCalls(const GenTable& inner, std::vector<EmptyCall>& counts,
                  std::vector<EmptyCall>& values, std::vector<EmptyCall>& variances) const {
    if (allowed_.Has(Feature::kCountStar)) {
      counts.push_back({.agg = Agg::kCountStar, .arg = nullptr, .variance = false});
    }
    for (const GenColumn& arg : inner.columns) {
      if (!allowed_.Has(TypeFeature(arg.kind))) {
        continue;
      }
      if (allowed_.Has(Feature::kCountColumn)) {
        counts.push_back({.agg = Agg::kCount, .arg = &arg, .variance = false});
      }
      if (allowed_.Has(Feature::kCountDistinct) && arg.kind != ValueKind::kDouble) {
        counts.push_back({.agg = Agg::kCountDistinct, .arg = &arg, .variance = false});
      }
      for (const Agg agg : {Agg::kSum, Agg::kAvg, Agg::kMin, Agg::kMax}) {
        if (allowed_.Has(AggFeature(agg)) && CorrelatedAggregateFits(agg, &arg) &&
            CanLiteral(ValuesOf(inner.rows, agg, &arg).kind)) {
          values.push_back({.agg = agg, .arg = &arg, .variance = false});
        }
      }
      if (allowed_.Has(Feature::kVariance) &&
          (arg.kind == ValueKind::kInteger || arg.kind == ValueKind::kDecimal)) {
        variances.push_back({.agg = Agg::kAvg, .arg = &arg, .variance = true});
      }
    }
  }

  // `AGG(inner.x)`, `COUNT(*)`, `COUNT(DISTINCT inner.x)` or `VAR_POP(inner.x)` and its kin, the
  // variance family's spelling drawn from `rng`.
  void EmptyCallText(Rng& rng, const CorrelatedCandidate& c, const EmptyCall& call) {
    static constexpr auto kVarianceNames = std::to_array<std::string_view>(
        {"STDDEV_SAMP", "STDDEV", "STDDEV_POP", "VAR_SAMP", "VARIANCE", "VAR_POP"});
    if (call.variance) {
      used_.Add(Feature::kVariance);
      Keyword(rng.Pick(kVarianceNames));
    } else {
      used_.Add(AggFeature(call.agg));
      Keyword(AggName(call.agg));
    }
    Symbol("(");
    if (call.arg == nullptr) {
      Symbol("*");
    } else {
      if (call.agg == Agg::kCountDistinct && !call.variance) {
        Keyword("DISTINCT");
      }
      InnerColumn(c, *call.arg);
    }
    Symbol(")");
  }

  // A small integer literal: a count, a CASE's value or a constant item.
  static Literal SmallLiteral(int64_t value) {
    Literal lit;
    lit.features.Add(Feature::kIntegerLiteral);
    if (value < 0) {
      lit.features.Add(Feature::kNegativeLiteral);
    }
    lit.tokens.push_back({.kind = Token::Kind::kLiteral, .text = std::to_string(value)});
    return lit;
  }

  // A literal for a count of up to `rows` rows: mostly 0 to 3, where the empty value and small
  // groups tell apart, else MakeLiteral's over the whole range.
  Literal CountLiteral(Rng& rng, int64_t rows) {
    if (rng.Percent(60)) {
      return SmallLiteral(static_cast<int64_t>(rng.Below(4)));
    }
    return MakeLiteral(rng, ValuesOf(rows, Agg::kCountStar, nullptr));
  }

  // Whether COALESCE(call, k) has one type in both engines for an integer constant k: an integer,
  // a DOUBLE (AVG) or a DECIMAL whose scale leaves room for an INTEGER's ten digits within 38, or a
  // VARCHAR against a string. Not a DATE, which a string constant would have to be cast to.
  static bool Coalescible(const EmptyCall& call) {
    if (call.Counts() || call.variance || call.arg == nullptr) {
      return false;
    }
    switch (call.agg == Agg::kAvg ? ValueKind::kDouble : call.arg->kind) {
      case ValueKind::kInteger:
      case ValueKind::kDouble:
      case ValueKind::kVarchar:
        return true;
      case ValueKind::kDecimal:
        return call.arg->scale <= kMaxDecimalDigits - 10;
      case ValueKind::kDate:
        return false;
    }
    return false;
  }

  // The item of SQ6's block (DrawEmptyBlock): a call, COALESCE over one, a CASE over one, a count
  // plus a constant, a constant, or one of the variance family.
  enum class EmptyItem : std::uint8_t { kCall, kCoalesce, kCase, kPlus, kConstant, kVariance };

  // SQ6's block over a correlated candidate, as DrawEmptyBlock draws it and EmptyBlockText writes
  // it: `(SELECT <item> FROM inner WHERE inner.k = outer.k [HAVING <count> <op> n] [ORDER BY
  // COUNT(*)])`, with a literal of the item's values.
  struct EmptyBlock {
    // The values of the item, for a literal of them: a count's (0 to the inner table's rows), or
    // for a call, or COALESCE over one, its argument's.
    GenColumn result;
    const CorrelatedCandidate* c = nullptr;
    int64_t then = 0;       // CASE's
    int64_t otherwise = 0;  // CASE's
    int64_t constant = 0;   // a constant item, or what a count adds
    std::string_view when_op;
    std::vector<EmptyCall> counts;  // the COUNT kinds the block may write, COUNT(*) first
    EmptyCall call;                 // unused for a constant
    Literal fallback;               // COALESCE's constant
    Literal when;                   // CASE's: the call <op> when
    Literal lit;                    // a literal of the item's values
    EmptyItem item = EmptyItem::kCall;
    bool columns_ok = true;  // an outer column of `result`'s type may stand for `lit`
    bool ordered = false;    // ORDER BY COUNT(*), under a constant
    bool having = false;     // a HAVING over a count
  };

  // A call of `from`, COUNT(*) (the first of `counts`, where allowed) with `star_percent` more
  // weight: one of many counts otherwise.
  EmptyCall PickEmptyCall(Rng& rng, const std::vector<EmptyCall>& counts,
                          const std::vector<EmptyCall>& from, unsigned star_percent) const {
    if (allowed_.Has(Feature::kCountStar) && rng.Percent(star_percent)) {
      return counts.front();
    }
    return from[rng.Below(from.size())];
  }

  // SQ6's block over `c`, its item, the item's literal and its clauses drawn from `rng`
  // (EmptyBlockText draws the rest as it writes the block): std::nullopt, with nothing drawn, where
  // the inner table offers no call.
  std::optional<EmptyBlock> DrawEmptyBlock(Rng& rng, const CorrelatedCandidate& c) {
    EmptyBlock b;
    b.c = &c;
    std::vector<EmptyCall> values;
    std::vector<EmptyCall> variances;
    EmptyCalls(*c.inner, b.counts, values, variances);
    const std::vector<EmptyCall>& counts = b.counts;
    std::vector<EmptyCall> calls = counts;
    calls.insert(calls.end(), values.begin(), values.end());
    if (calls.empty()) {
      return std::nullopt;
    }
    std::vector<EmptyCall> coalescible;
    std::ranges::copy_if(values, std::back_inserter(coalescible), Coalescible);
    const uint64_t roll = rng.Below(100);
    EmptyItem item = EmptyItem::kCall;
    if (roll >= 88) {
      item = EmptyItem::kVariance;
    } else if (roll >= 75) {
      item = EmptyItem::kConstant;
    } else if (roll >= 60) {
      item = EmptyItem::kPlus;
    } else if (roll >= 45) {
      item = EmptyItem::kCase;
    } else if (roll >= 30) {
      item = EmptyItem::kCoalesce;
    }
    if ((item == EmptyItem::kVariance && variances.empty()) ||
        (item == EmptyItem::kConstant && counts.empty()) ||
        (item == EmptyItem::kPlus && (counts.empty() || !allowed_.Has(Feature::kArithmetic))) ||
        (item == EmptyItem::kCase && !allowed_.Has(Feature::kCase)) ||
        (item == EmptyItem::kCoalesce && coalescible.empty())) {
      item = EmptyItem::kCall;
    }
    b.item = item;
    const int64_t rows = c.inner->rows;
    b.result = GenColumn{.name = {}, .kind = ValueKind::kInteger, .min = 0, .max = rows};
    switch (item) {
      case EmptyItem::kCall:
        b.call = PickEmptyCall(rng, counts, calls, 20);
        if (b.call.Counts()) {
          b.lit = CountLiteral(rng, rows);
        } else {
          b.result = ValuesOf(rows, b.call.agg, b.call.arg);
          b.columns_ok = b.call.agg != Agg::kAvg;
          b.lit = MakeLiteral(rng, b.result);
        }
        break;
      case EmptyItem::kCoalesce: {
        b.call = coalescible[rng.Below(coalescible.size())];
        b.result = ValuesOf(rows, b.call.agg, b.call.arg);
        if (b.call.agg == Agg::kAvg) {
          b.columns_ok = false;
        }
        if (b.call.arg->kind == ValueKind::kVarchar) {
          b.fallback = MakeLiteral(rng, *b.call.arg);
        } else {
          static constexpr auto kFallbacks = std::to_array<int64_t>({0, 1, -1, 100});
          b.fallback = SmallLiteral(rng.Pick(kFallbacks));
        }
        if (!allowed_.Contains(b.fallback.features)) {
          b.fallback = SmallLiteral(0);
        }
        // The constant itself now and then, which only the empty value (and equal values) give.
        b.lit = rng.Percent(40) ? b.fallback : MakeLiteral(rng, b.result);
        break;
      }
      case EmptyItem::kCase: {
        b.call = PickEmptyCall(rng, counts, calls, 20);
        b.when = b.call.Counts() ? CountLiteral(rng, rows)
                                 : MakeLiteral(rng, ValuesOf(rows, b.call.agg, b.call.arg));
        b.when_op = rng.Pick(kOps);
        b.then = static_cast<int64_t>(rng.Below(3));
        b.otherwise = (b.then + 1 + static_cast<int64_t>(rng.Below(2))) % 3;
        // One of its values mostly, else any of 0 to 3.
        const int64_t value = rng.Percent(50) ? b.then : b.otherwise;
        b.lit = SmallLiteral(rng.Percent(70) ? value : static_cast<int64_t>(rng.Below(4)));
        if (!allowed_.Contains(b.when.features)) {
          b.when = SmallLiteral(0);
        }
        break;
      }
      case EmptyItem::kPlus:
        b.call = PickEmptyCall(rng, counts, counts, 50);
        b.constant = 1 + static_cast<int64_t>(rng.Below(9));
        b.lit = rng.Percent(40) ? SmallLiteral(b.constant) : CountLiteral(rng, rows);
        break;
      case EmptyItem::kConstant: {
        static constexpr auto kConstants = std::to_array<int64_t>({1, 5, 7, 42});
        b.constant = rng.Pick(kConstants);
        b.lit = SmallLiteral(rng.Percent(60) ? b.constant : static_cast<int64_t>(rng.Below(3)));
        break;
      }
      case EmptyItem::kVariance:
        b.call = variances[rng.Below(variances.size())];
        b.columns_ok = false;
        b.lit = SmallLiteral(0);
        break;
    }
    // ORDER BY COUNT(*) under a constant (DuckDB's form of decision 29's family), else a HAVING
    // over a count; any other item takes a HAVING now and then.
    b.ordered =
        item == EmptyItem::kConstant && allowed_.Has(Feature::kCountStar) && rng.Percent(60);
    b.having = !counts.empty() &&
               (item == EmptyItem::kConstant ? !b.ordered || rng.Percent(30) : rng.Percent(25));
    return b;
  }

  // The block DrawEmptyBlock drew, its text drawing from `rng` what only the text needs: the
  // variance family's spelling, the order of the key's two columns and its comparison, and the
  // HAVING's count, operator and number.
  void EmptyBlockText(Rng& rng, const EmptyBlock& b) {
    const CorrelatedCandidate& c = *b.c;
    Symbol("(");
    Keyword("SELECT");
    switch (b.item) {
      case EmptyItem::kCall:
      case EmptyItem::kVariance:
        EmptyCallText(rng, c, b.call);
        break;
      case EmptyItem::kCoalesce:
        Keyword("COALESCE");
        Symbol("(");
        EmptyCallText(rng, c, b.call);
        Symbol(",");
        used_.Add(b.fallback.features);
        Emit(b.fallback.tokens);
        Symbol(")");
        break;
      case EmptyItem::kCase:
        used_.Add(Feature::kCase);
        Keyword("CASE");
        Keyword("WHEN");
        EmptyCallText(rng, c, b.call);
        Symbol(b.when_op);
        used_.Add(b.when.features);
        Emit(b.when.tokens);
        Keyword("THEN");
        ValueNumber(b.then);
        Keyword("ELSE");
        ValueNumber(b.otherwise);
        Keyword("END");
        used_.Add(Feature::kIntegerLiteral);
        break;
      case EmptyItem::kPlus:
        used_.Add(Feature::kArithmetic);
        EmptyCallText(rng, c, b.call);
        Symbol("+");
        ValueNumber(b.constant);
        used_.Add(Feature::kIntegerLiteral);
        break;
      case EmptyItem::kConstant:
        ValueNumber(b.constant);
        used_.Add(Feature::kIntegerLiteral);
        break;
    }
    Keyword("FROM");
    used_.Add(Feature::kTableName);
    tokens_.push_back({.kind = Token::Kind::kIdentifier, .text = c.inner->name});
    Keyword("WHERE");
    const bool outer_first = rng.Percent(25);
    if (outer_first) {
      OuterColumn(c);
    } else {
      InnerColumn(c, *c.inner_key);
    }
    // Drawn whether or not NULL-equal keys are allowed, so that ruling them out changes only the
    // queries that write one.
    if (rng.Percent(kNullEqualPercent) && allowed_.Has(Feature::kNullEqualKeys)) {
      NotDistinctFrom();
    } else {
      Symbol("=");
    }
    if (outer_first) {
      InnerColumn(c, *c.inner_key);
    } else {
      OuterColumn(c);
    }
    if (b.having) {
      static constexpr auto kCounts = std::to_array<int64_t>({0, 1, 2, 3, 5});
      Keyword("HAVING");
      EmptyCallText(rng, c, PickEmptyCall(rng, b.counts, b.counts, 50));
      Symbol(rng.Pick(kOps));
      ValueNumber(rng.Pick(kCounts));
      used_.Add(Feature::kIntegerLiteral);
    }
    if (b.ordered) {
      used_.Add(Feature::kCountStar);
      Keyword("ORDER");
      Keyword("BY");
      Keyword("COUNT");
      Symbol("(");
      Symbol("*");
      Symbol(")");
    }
    Symbol(")");
  }

  // SQ6's empty values (ADR 0041's SQ6), where the query holds no other subquery and no IN mark or
  // form was written: drawn last, from a stream of its own, so that a query without one is the
  // query its seed gave before. One more top-level WHERE conjunct (written at the end and moved to
  // its place, as a mark's), `<literal> <op> (q)`, `(q) <op> <literal>`, or q against a column of
  // the outer binding of the item's type in either order, where q is
  // `(SELECT <item> FROM inner WHERE inner.k = outer.k [HAVING <count> <op> n] [ORDER BY
  // COUNT(*)])`, correlated through one key of one type (`=` or IS NOT DISTINCT FROM, either way
  // round). The item is a call (SUM, AVG, MIN, MAX and the COUNT kinds), COALESCE(call, k) over a
  // call that is NULL over no rows, `CASE WHEN call <op> k THEN a ELSE b END`, a COUNT plus a small
  // constant, a constant over ORDER BY COUNT(*) or under a HAVING, or one of the variance family
  // compared with the literal 0 alone (`> 0` or `= 0`, its DOUBLE value exact only there). A HAVING
  // reads a COUNT kind. Never a constant item or a HAVING in a block whose every call is NULL over
  // no rows, which DuckDB answers wrongly (docs/testing.md's family of ADR 0041's decision 29), a
  // division, arithmetic that can overflow (a count plus at most 9), a correlation of two types
  // (CorrelatedCandidates), nor an AVG or a variance against a column. DrawEmptyBlock draws the
  // block and EmptyBlockText writes it, SQ5a's correlated values reusing both.
  void CorrelatedEmptyValue(const MarkSlots& slots) {
    const bool other_subquery =
        used_.Has(Feature::kInSubquery) || used_.Has(Feature::kScalarSubquery) ||
        used_.Has(Feature::kCorrelatedExists) || used_.Has(Feature::kCorrelatedIn) ||
        used_.Has(Feature::kCorrelatedAggregate) || used_.Has(Feature::kUncorrelatedValue) ||
        used_.Has(Feature::kConditionValue) || used_.Has(Feature::kHavingValue) ||
        used_.Has(Feature::kItemValue) || used_.Has(Feature::kGroupValue) ||
        used_.Has(Feature::kInMark) || used_.Has(Feature::kInForm);
    // An inner aggregate needs a select list that settles the row shape (InnerAggregateFits).
    if (other_subquery || !allowed_.Has(Feature::kCorrelatedEmptyValue) ||
        !allowed_.Has(Feature::kWhere) || !allowed_.Has(Feature::kIntegerLiteral) ||
        !InnerAggregateFits()) {
      return;
    }
    const std::vector<CorrelatedCandidate> candidates = CorrelatedCandidates();
    if (candidates.empty() || !empty_value_rng_.Percent(kEmptyValuePercent)) {
      return;
    }
    Rng& rng = empty_value_rng_;
    const CorrelatedCandidate& c = candidates[rng.Below(candidates.size())];
    std::optional<EmptyBlock> drawn = DrawEmptyBlock(rng, c);
    if (!drawn.has_value()) {
      return;
    }
    EmptyBlock& b = *drawn;
    // The other operand: an outer column of the item's type now and then.
    std::vector<const GenColumn*> outer_columns;
    if (b.columns_ok) {
      for (const GenColumn& column : c.outer->columns) {
        const bool same_type =
            column.kind == b.result.kind &&
            (column.kind != ValueKind::kDecimal || column.scale == b.result.scale);
        if (same_type && allowed_.Has(TypeFeature(column.kind))) {
          outer_columns.push_back(&column);
        }
      }
    }
    const GenColumn* against = !outer_columns.empty() && rng.Percent(30)
                                   ? outer_columns[rng.Below(outer_columns.size())]
                                   : nullptr;
    std::string_view op = rng.Pick(kOps);
    if (b.item == EmptyItem::kVariance) {
      op = rng.Percent(50) ? ">" : "=";
    }
    const bool other_first = rng.Percent(50);
    if (!allowed_.Contains(b.lit.features)) {
      b.lit = SmallLiteral(0);
    }
    const std::size_t end = tokens_.size();
    used_.Add(Feature::kCorrelatedEmptyValue);
    used_.Add(Feature::kWhere);
    Keyword(slots.where_written ? "AND" : "WHERE");
    const auto other = [&] {
      if (against != nullptr) {
        OuterValue(c, *against);
      } else {
        used_.Add(b.lit.features);
        Emit(b.lit.tokens);
      }
    };
    if (other_first) {
      other();
      Symbol(Flip(op));
    }
    EmptyBlockText(rng, b);
    if (!other_first) {
      Symbol(op);
      other();
    }
    std::rotate(tokens_.begin() + static_cast<std::ptrdiff_t>(slots.where_end),
                tokens_.begin() + static_cast<std::ptrdiff_t>(end), tokens_.end());
  }

  // The bounds of an integer's SQL type, and within them those of the values a block can give.
  struct IntegerRange {
    std::pair<Int128, Int128> type;
    std::pair<Int128, Int128> values;
  };

  // What SQ5a's forms read of a block's value (CorrelatedConditionValue): its kind; whether it is a
  // DOUBLE (AVG and the variance family), compared with the literal 0 alone; for an integer of a
  // known type its range, which arithmetic keeps the result inside; and its SQL type, which the
  // two values of a pair share.
  struct EmptyValue {
    ValueKind kind = ValueKind::kInteger;
    bool real = false;                    // a DOUBLE
    std::optional<IntegerRange> integer;  // an integer of a known type
    std::optional<std::string> sql_type;  // none: never one of a pair
  };

  // The bounds of an integer column's values: its data's where measured, else its type's.
  static std::pair<Int128, Int128> IntegerBounds(const GenColumn& column) {
    return {column.data_min.value_or(column.min), column.data_max.value_or(column.max)};
  }

  // A block's value as SQ5a's forms read it: a count is BIGINT, a count plus a constant BIGINT
  // too, a CASE or a constant INTEGER, an integer SUM HUGEINT (within 10^38 - 1), a DECIMAL SUM
  // DECIMAL(38,s), MIN and MAX their argument's type, AVG and the variance family DOUBLE. A
  // COALESCE item's type is left unknown: it takes no arithmetic and stands in no pair.
  static EmptyValue ValueOfBlock(const EmptyBlock& b) {
    const std::pair<Int128, Int128> bigint = {std::numeric_limits<int64_t>::min(),
                                              std::numeric_limits<int64_t>::max()};
    const std::pair<Int128, Int128> integer = {std::numeric_limits<int32_t>::min(),
                                               std::numeric_limits<int32_t>::max()};
    const Int128 rows = b.c->inner->rows;
    EmptyValue v;
    const auto integer_typed = [&v](std::pair<Int128, Int128> type,
                                    std::pair<Int128, Int128> values) {
      v.sql_type =
          std::format("INTEGER[{},{}]", Int128ToString(type.first), Int128ToString(type.second));
      v.integer = IntegerRange{.type = type, .values = values};
    };
    switch (b.item) {
      case EmptyItem::kPlus:
        integer_typed(bigint, {b.constant, rows + b.constant});
        return v;
      case EmptyItem::kCase:  // its values are 0, 1 and 2
        integer_typed(integer, {0, 2});
        return v;
      case EmptyItem::kConstant:
        integer_typed(integer, {b.constant, b.constant});
        return v;
      case EmptyItem::kVariance:
        v.kind = ValueKind::kDouble;
        v.real = true;
        return v;
      case EmptyItem::kCoalesce:
        v.real = b.call.agg == Agg::kAvg;
        v.kind = v.real ? ValueKind::kDouble : b.call.arg->kind;
        return v;
      case EmptyItem::kCall:
        break;
    }
    if (b.call.Counts()) {
      integer_typed(bigint, {0, rows});
      return v;
    }
    const GenColumn& arg = *b.call.arg;
    if (b.call.agg == Agg::kAvg) {
      v.kind = ValueKind::kDouble;
      v.real = true;
      return v;
    }
    v.kind = arg.kind;
    if (b.call.agg == Agg::kSum) {
      if (arg.kind == ValueKind::kInteger) {
        // |bound| <= 2^63 and rows < 2^63, so no product leaves Int128.
        const auto [low, high] = IntegerBounds(arg);
        const Int128 hugeint = MaxOfDigits(kMaxDecimalDigits);
        integer_typed({-hugeint, hugeint},
                      {std::min<Int128>(0, low * rows), std::max<Int128>(0, high * rows)});
      } else {
        v.sql_type = std::format("DECIMAL(38,{})", arg.scale);
      }
      return v;
    }
    switch (arg.kind) {  // MIN and MAX: their argument's type
      case ValueKind::kInteger:
        integer_typed({arg.min, arg.max}, IntegerBounds(arg));
        break;
      case ValueKind::kDecimal:
        v.sql_type = std::format("DECIMAL({},{})", arg.precision, arg.scale);
        break;
      case ValueKind::kVarchar:
        v.sql_type = "VARCHAR";
        break;
      case ValueKind::kDate:
        v.sql_type = "DATE";
        break;
      case ValueKind::kDouble:  // never: CorrelatedAggregateFits
        break;
    }
    return v;
  }

  // Whether `factor` times every value within `values` stays within `type`.
  static bool ScaledFits(std::pair<Int128, Int128> type, std::pair<Int128, Int128> values,
                         int64_t factor) {
    Int128 low = 0;
    Int128 high = 0;
    return !__builtin_mul_overflow(values.first, factor, &low) &&
           !__builtin_mul_overflow(values.second, factor, &high) && low >= type.first &&
           high <= type.second;
  }

  // Whether every sum of a value within `a` and one within `b` stays within `type`.
  static bool SumFits(std::pair<Int128, Int128> type, std::pair<Int128, Int128> a,
                      std::pair<Int128, Int128> b) {
    Int128 low = 0;
    Int128 high = 0;
    return !__builtin_add_overflow(a.first, b.first, &low) &&
           !__builtin_add_overflow(a.second, b.second, &high) && low >= type.first &&
           high <= type.second;
  }

  // `v` within BIGINT, for the bounds of a literal's GenColumn.
  static int64_t ClampToBigint(Int128 v) {
    constexpr Int128 kMin = std::numeric_limits<int64_t>::min();
    constexpr Int128 kMax = std::numeric_limits<int64_t>::max();
    return static_cast<int64_t>(std::clamp(v, kMin, kMax));
  }

  // `lit` with its fraction cut off: an IN list or a BETWEEN of integers keeps one integer type
  // only with whole numbers (a decimal literal would make it DECIMAL).
  static Literal WholeLiteral(Literal lit) {
    if (lit.tokens.size() != 1 || !lit.tokens.front().text.contains('.')) {
      return lit;
    }
    std::string& text = lit.tokens.front().text;
    text.resize(text.find('.'));
    if (text.empty() || text == "-" || text == "-0") {
      text = "0";
    }
    lit.features = {};
    lit.features.Add(Feature::kIntegerLiteral);
    if (text.starts_with('-')) {
      lit.features.Add(Feature::kNegativeLiteral);
    }
    return lit;
  }

  // The whole number `low` plus `span`, or `low` itself where its text is no integer of fewer than
  // ten digits.
  static Literal Above(const Literal& low, int64_t span) {
    if (low.tokens.size() != 1) {
      return low;
    }
    const std::string& text = low.tokens.front().text;
    int64_t value = 0;
    const auto [end, error] = std::from_chars(text.data(), text.data() + text.size(), value);
    if (error != std::errc{} || end != text.data() + text.size() || value >= 1'000'000'000 ||
        value <= -1'000'000'000) {
      return low;
    }
    return SmallLiteral(value + span);
  }

  // Where SQ5a's correlated value stands in its conjunct (CorrelatedConditionValue lists them).
  enum class ConditionForm : std::uint8_t {
    kOr,
    kNot,
    kCase,
    kArithmetic,
    kCoalesce,
    kIsNull,
    kBetween,
    kIn,
    kPair,
    kTwice
  };

  // SQ6's block as SQ5a's forms read it (DrawConditionBlock): the block, its value, the literal it
  // is compared with (SQ6's, 0 for a DOUBLE) and whether the allowed features admit that literal;
  // and the columns of the binding it reads out to that a form reads: OR's other branch compares
  // one with a literal, an IN list's operand is one of the value's kind, an addend is an integer
  // one whose values, added to the value's, stay within its type; and the factors (2 and 3) that
  // keep the value within its type.
  struct ConditionBlock {
    EmptyBlock block;
    EmptyValue value;
    Literal lit;
    bool compare = false;
    std::vector<const GenColumn*> plain;
    std::vector<const GenColumn*> probes;
    std::vector<const GenColumn*> addends;
    std::vector<int64_t> factors;
  };

  // A DOUBLE is exact against 0 alone: an AVG a CASE item compares too.
  static void ExactCase(EmptyBlock& block) {
    if (block.item == EmptyItem::kCase && block.call.agg == Agg::kAvg) {
      block.when = SmallLiteral(0);
    }
  }

  // SQ6's block over `c` (DrawEmptyBlock), its CASE made exact, with what SQ5a's forms read of it.
  std::optional<ConditionBlock> DrawConditionBlock(Rng& rng, const CorrelatedCandidate& c) {
    std::optional<EmptyBlock> block = DrawEmptyBlock(rng, c);
    if (!block.has_value()) {
      return std::nullopt;
    }
    ConditionBlock d;
    d.block = *std::move(block);
    ExactCase(d.block);
    d.value = ValueOfBlock(d.block);
    const EmptyValue& value = d.value;
    // A number's literal kinds are allowed (CanLiteral), a string's and a date's always are
    // (EmptyCalls).
    d.lit = value.real ? SmallLiteral(0) : d.block.lit;
    if (!allowed_.Contains(d.lit.features) && value.kind != ValueKind::kVarchar &&
        value.kind != ValueKind::kDate) {
      d.lit = SmallLiteral(0);
    }
    d.compare = allowed_.Contains(d.lit.features);
    for (const GenColumn& column : c.outer->columns) {
      if (!Usable(column, from_->any_path) || !CanLiteral(column.kind)) {
        continue;
      }
      d.plain.push_back(&column);
      if (OneType(value) && column.kind == value.kind) {
        d.probes.push_back(&column);
      }
      if (column.kind == ValueKind::kInteger && value.integer.has_value() &&
          SumFits(value.integer->type, value.integer->values, IntegerBounds(column))) {
        d.addends.push_back(&column);
      }
    }
    for (const int64_t factor : {int64_t{2}, int64_t{3}}) {
      if (value.integer.has_value() &&
          ScaledFits(value.integer->type, value.integer->values, factor)) {
        d.factors.push_back(factor);
      }
    }
    return d;
  }

  // Whether a value compares in one type with literals of its own in a BETWEEN or an IN list, as
  // DuckDB has them: an integer, a string or a date, never a DOUBLE or a DECIMAL.
  static bool OneType(const EmptyValue& value) {
    return !value.real && (value.kind == ValueKind::kInteger || value.kind == ValueKind::kVarchar ||
                           value.kind == ValueKind::kDate);
  }

  // Whether `form` can hold the block: the features it needs are allowed (CorrelatedConditionValue
  // draws only such forms), and the value suits it.
  static bool Admits(const ConditionBlock& d, ConditionForm form) {
    switch (form) {
      case ConditionForm::kOr:
        return d.compare && !d.plain.empty();
      case ConditionForm::kNot:
      case ConditionForm::kCase:
        return d.compare;
      case ConditionForm::kArithmetic:
        return !d.factors.empty() || !d.addends.empty();
      case ConditionForm::kCoalesce:
        return d.compare && d.block.item == EmptyItem::kCall && Coalescible(d.block.call);
      case ConditionForm::kIsNull:
        return true;
      case ConditionForm::kBetween:
        return d.compare && OneType(d.value);
      case ConditionForm::kIn:
        return !d.probes.empty();
      case ConditionForm::kPair:
        return d.value.sql_type.has_value();
      case ConditionForm::kTwice:
        return d.compare && !d.value.real;
    }
    return false;
  }

  // SQ5a's correlated values in conditions (ADR 0041's SQ5a), where the query holds no other
  // subquery and no empty value was written: drawn after them, from a stream of its own, so that a
  // query without one is the query its seed gave before. SQ6's block q (DrawEmptyBlock),
  // correlated to a FROM binding o, stands as a value in one more top-level WHERE conjunct (written
  // at the end and moved to its place, as an empty value's), in one of these forms, each drawn as
  // often as the others the allowed features admit:
  //   - `((q) <op> k OR o.x <op> k)` in either order, and `NOT ((q) <op> k)`;
  //   - `CASE WHEN (q) <op> k THEN 1 ELSE 0 END = n`;
  //   - `m * (q) <op> k` (m 2 or 3) or `(q) + o.x <op> k`, either way round, over an integer value
  //     (a count, a count plus a constant, a CASE, a constant, an integer SUM, MIN or MAX of an
  //     integer) whose type holds the result for every value both operands can take;
  //   - `COALESCE((q), k) <op> k` over a call that is NULL over no rows;
  //   - `(q) IS [NOT] NULL`;
  //   - `(q) [NOT] BETWEEN k AND k` and `o.x [NOT] IN (k, (q))`, either way round, over integers,
  //     strings or dates, a whole number against integers;
  //   - `(q1) <op> (q2)`, two different blocks whose values are of one SQL type;
  //   - the same block twice, `(q) > k AND (q) < k`, two conjuncts (alike up to the case and the
  //     quoting Render draws).
  // Blocks are drawn until one suits the form (8 at most, the last then IS [NOT] NULL, which any
  // block suits). A DOUBLE value (AVG and the variance family) is compared with the literal 0
  // alone (the variance family by `>` or `=`), an AVG in a CASE item too, and takes no arithmetic,
  // BETWEEN, IN list, pair or second comparison. The block keeps SQ6's never-list: no constant item
  // or HAVING over calls that are all NULL over no rows (decision 29's family), no division, no
  // correlation of two types.
  void CorrelatedConditionValue(const MarkSlots& slots) {
    const bool other_subquery =
        used_.Has(Feature::kInSubquery) || used_.Has(Feature::kScalarSubquery) ||
        used_.Has(Feature::kCorrelatedExists) || used_.Has(Feature::kCorrelatedIn) ||
        used_.Has(Feature::kCorrelatedAggregate) || used_.Has(Feature::kUncorrelatedValue) ||
        used_.Has(Feature::kConditionValue) || used_.Has(Feature::kHavingValue) ||
        used_.Has(Feature::kItemValue) || used_.Has(Feature::kGroupValue) ||
        used_.Has(Feature::kInMark) || used_.Has(Feature::kInForm) ||
        used_.Has(Feature::kCorrelatedEmptyValue);
    // An inner aggregate needs a select list that settles the row shape (InnerAggregateFits).
    if (other_subquery || !allowed_.Has(Feature::kCorrelatedConditionValue) ||
        !allowed_.Has(Feature::kWhere) || !allowed_.Has(Feature::kIntegerLiteral) ||
        !InnerAggregateFits()) {
      return;
    }
    Rng& rng = condition_correlated_rng_;
    const std::vector<CorrelatedCandidate> candidates = CorrelatedCandidates();
    if (candidates.empty() || !rng.Percent(kConditionCorrelatedPercent)) {
      return;
    }
    const bool booleans = allowed_.Has(Feature::kBooleanExpressions);
    std::vector<ConditionForm> forms = {ConditionForm::kCoalesce, ConditionForm::kIsNull,
                                        ConditionForm::kPair};
    if (booleans) {
      forms.push_back(ConditionForm::kOr);
      forms.push_back(ConditionForm::kNot);
    }
    if (allowed_.Has(Feature::kCase)) {
      forms.push_back(ConditionForm::kCase);
    }
    if (allowed_.Has(Feature::kArithmetic)) {
      forms.push_back(ConditionForm::kArithmetic);
    }
    if (allowed_.Has(Feature::kBetween)) {
      forms.push_back(ConditionForm::kBetween);
    }
    if (allowed_.Has(Feature::kIn)) {
      forms.push_back(ConditionForm::kIn);
    }
    if (allowed_.Has(Feature::kWhereAnd)) {
      forms.push_back(ConditionForm::kTwice);
    }
    ConditionForm form = forms[rng.Below(forms.size())];
    std::optional<ConditionBlock> drawn;
    for (int attempt = 0; attempt < 8 && !(drawn.has_value() && Admits(*drawn, form)); ++attempt) {
      if (std::optional<ConditionBlock> next =
              DrawConditionBlock(rng, candidates[rng.Below(candidates.size())])) {
        drawn = std::move(next);
      }
    }
    if (!drawn.has_value()) {
      return;  // no inner table offers a call
    }
    const ConditionBlock& d = *drawn;
    const EmptyBlock& b = d.block;
    const CorrelatedCandidate& c = *b.c;
    const EmptyValue& value = d.value;
    const Literal& lit = d.lit;
    if (!Admits(d, form)) {
      form = ConditionForm::kIsNull;
    }
    // A pair's second block: of the same SQL type, and another candidate, item or call.
    std::optional<EmptyBlock> second;
    for (int attempt = 0; form == ConditionForm::kPair && attempt < 8 && !second.has_value();
         ++attempt) {
      std::optional<EmptyBlock> next =
          DrawEmptyBlock(rng, candidates[rng.Below(candidates.size())]);
      if (next.has_value() && ValueOfBlock(*next).sql_type == value.sql_type &&
          (next->c != b.c || next->item != b.item || next->call.agg != b.call.agg ||
           next->call.arg != b.call.arg)) {
        ExactCase(*next);
        second = std::move(next);
      }
    }
    if (form == ConditionForm::kPair && !second.has_value()) {
      form = ConditionForm::kIsNull;
    }
    static constexpr auto kSpans = std::to_array<int64_t>({0, 1, 2, 5, 50});
    const auto value_op = [&] -> std::string_view {
      if (b.item == EmptyItem::kVariance) {
        return rng.Percent(50) ? ">" : "=";
      }
      return rng.Pick(kOps);
    };
    const auto literal = [this](const Literal& l) {
      used_.Add(l.features);
      Emit(l.tokens);
    };
    // `(q) <op> k`.
    const auto comparison = [&] {
      EmptyBlockText(rng, b);
      Symbol(value_op());
      literal(lit);
    };
    const std::size_t end = tokens_.size();
    used_.Add(Feature::kCorrelatedConditionValue);
    used_.Add(Feature::kWhere);
    Keyword(slots.where_written ? "AND" : "WHERE");
    switch (form) {
      case ConditionForm::kOr: {
        const GenColumn& column = *d.plain[rng.Below(d.plain.size())];
        const Literal other = MakeLiteral(rng, column);
        const std::string_view other_op = rng.Pick(kOps);
        const bool value_first = rng.Percent(50);
        const auto branch = [&] {
          OuterValue(c, column);
          if (allowed_.Contains(other.features)) {
            Symbol(other_op);
            literal(other);
          } else {
            Keyword("IS");
            Keyword("NULL");
          }
        };
        used_.Add(Feature::kBooleanExpressions);
        Symbol("(");
        if (value_first) {
          comparison();
          Keyword("OR");
          branch();
        } else {
          branch();
          Keyword("OR");
          comparison();
        }
        Symbol(")");
        break;
      }
      case ConditionForm::kNot:
        used_.Add(Feature::kBooleanExpressions);
        Keyword("NOT");
        Symbol("(");
        comparison();
        Symbol(")");
        break;
      case ConditionForm::kCase:
        used_.Add(Feature::kCase);
        used_.Add(Feature::kIntegerLiteral);
        Keyword("CASE");
        Keyword("WHEN");
        comparison();
        Keyword("THEN");
        ValueNumber(1);
        Keyword("ELSE");
        ValueNumber(0);
        Keyword("END");
        Symbol("=");
        ValueNumber(rng.Percent(50) ? 1 : 0);
        break;
      case ConditionForm::kArithmetic: {
        // The result's values, for a literal of them: an addend's samples are values of it. (An
        // integer of a known type is what admits the form: factors and addends hold none else.)
        const std::pair<Int128, Int128> range = value.integer.value_or(IntegerRange{}).values;
        const bool add = !d.addends.empty() && (d.factors.empty() || rng.Percent(50));
        GenColumn values{.name = {}, .kind = ValueKind::kInteger};
        const GenColumn* addend = nullptr;
        int64_t factor = 0;
        if (add) {
          addend = d.addends[rng.Below(d.addends.size())];
          const auto [low, high] = IntegerBounds(*addend);
          values.min = ClampToBigint(range.first + low);
          values.max = ClampToBigint(range.second + high);
          values.samples = addend->samples;
        } else {
          factor = rng.Pick(d.factors);
          values.min = ClampToBigint(range.first * factor);
          values.max = ClampToBigint(range.second * factor);
        }
        Literal bound = MakeLiteral(rng, values);
        if (!allowed_.Contains(bound.features)) {
          bound = SmallLiteral(0);
        }
        const bool value_first = rng.Percent(50);
        const std::string_view op = rng.Pick(kOps);
        used_.Add(Feature::kArithmetic);
        if (!add) {
          used_.Add(Feature::kIntegerLiteral);
        }
        const auto other = [&] {
          if (add) {
            OuterValue(c, *addend);
          } else {
            ValueNumber(factor);
          }
        };
        if (value_first) {
          EmptyBlockText(rng, b);
          Symbol(add ? "+" : "*");
          other();
        } else {
          other();
          Symbol(add ? "+" : "*");
          EmptyBlockText(rng, b);
        }
        Symbol(op);
        literal(bound);
        break;
      }
      case ConditionForm::kCoalesce: {
        Literal fallback;
        if (b.call.arg->kind == ValueKind::kVarchar) {
          fallback = MakeLiteral(rng, *b.call.arg);
        } else {
          static constexpr auto kFallbacks = std::to_array<int64_t>({0, 1, -1, 100});
          fallback = SmallLiteral(rng.Pick(kFallbacks));
        }
        if (!allowed_.Contains(fallback.features)) {
          fallback = SmallLiteral(0);
        }
        // The constant itself now and then, which only the empty value (and equal values) give.
        const bool constant = !value.real && rng.Percent(40);
        Keyword("COALESCE");
        Symbol("(");
        EmptyBlockText(rng, b);
        Symbol(",");
        literal(fallback);
        Symbol(")");
        Symbol(rng.Pick(kOps));
        literal(constant ? fallback : lit);
        break;
      }
      case ConditionForm::kIsNull:
        EmptyBlockText(rng, b);
        Keyword("IS");
        if (rng.Percent(50)) {
          Keyword("NOT");
        }
        Keyword("NULL");
        break;
      case ConditionForm::kBetween: {
        // Integers between a whole number and one at most 50 above it, strings and dates between
        // two literals of their values.
        const bool integers = value.kind == ValueKind::kInteger;
        const Literal low = integers ? WholeLiteral(lit) : lit;
        Literal high = integers ? Above(low, rng.Pick(kSpans)) : MakeLiteral(rng, b.result);
        if (!allowed_.Contains(high.features)) {
          high = low;
        }
        used_.Add(Feature::kBetween);
        EmptyBlockText(rng, b);
        if (rng.Percent(30)) {
          Keyword("NOT");
        }
        Keyword("BETWEEN");
        literal(low);
        Keyword("AND");
        literal(high);
        break;
      }
      case ConditionForm::kIn: {
        const GenColumn& probe = *d.probes[rng.Below(d.probes.size())];
        Literal element = MakeLiteral(rng, probe);
        if (probe.kind == ValueKind::kInteger) {
          element = WholeLiteral(element);
        }
        if (!allowed_.Contains(element.features)) {
          element = SmallLiteral(0);  // an integer's: CanLiteral holds for strings and dates
        }
        const bool negated = rng.Percent(30);
        const bool value_first = rng.Percent(50);
        used_.Add(Feature::kIn);
        OuterValue(c, probe);
        if (negated) {
          Keyword("NOT");
        }
        Keyword("IN");
        Symbol("(");
        if (value_first) {
          EmptyBlockText(rng, b);
          Symbol(",");
          literal(element);
        } else {
          literal(element);
          Symbol(",");
          EmptyBlockText(rng, b);
        }
        Symbol(")");
        break;
      }
      case ConditionForm::kPair:
        EmptyBlockText(rng, b);
        Symbol(rng.Pick(kOps));
        if (second.has_value()) {  // (always: the form falls back to IS NULL without one)
          EmptyBlockText(rng, *second);
        }
        break;
      case ConditionForm::kTwice: {
        // One text twice, the value between two literals: a whole number above the first for an
        // integer, another literal of its values otherwise.
        const std::vector<Token> q = Spell([&] { EmptyBlockText(rng, b); });
        Literal high = value.kind == ValueKind::kInteger
                           ? Above(WholeLiteral(lit), rng.Pick(kSpans))
                           : MakeLiteral(rng, b.result);
        if (!allowed_.Contains(high.features)) {
          high = lit;
        }
        used_.Add(Feature::kWhereAnd);
        Emit(q);
        Symbol(rng.Percent(50) ? ">" : ">=");
        literal(lit);
        Keyword("AND");
        Emit(q);
        Symbol(rng.Percent(50) ? "<" : "<=");
        literal(high);
        break;
      }
    }
    std::rotate(tokens_.begin() + static_cast<std::ptrdiff_t>(slots.where_end),
                tokens_.begin() + static_cast<std::ptrdiff_t>(end), tokens_.end());
  }

  // Where SQ5b's correlated value stands (CorrelatedItemValue lists them): one more select item, an
  // ORDER BY item, a GROUP BY key, or an aggregate's argument; and where that aggregate stands.
  enum class ItemPlace : std::uint8_t { kItem, kOrderBy, kGroupBy, kArgument };
  enum class ArgumentPlace : std::uint8_t { kItem, kHaving, kOrderBy };

  // The expression of SQ5b's value item, ORDER BY item or GROUP BY key (ItemExpression).
  enum class ItemForm : std::uint8_t { kAlone, kAdded, kCase, kCoalesce };

  // The alias of SQ5b's value item: no column of the tables is named so, and the select list's own
  // aliases are a1 to a3.
  static constexpr std::string_view kValueAlias = "cv";

  // Whether `form` can hold the block's value (the features it needs are allowed: the forms are
  // drawn among those). `exact`: the value is a sort key, a key or a SELECT DISTINCT item, which a
  // DOUBLE (AVG, the variance family) is not: the engines may tell two of its values apart, or
  // order them, otherwise; a CASE compares it with 0 alone, which is exact.
  static bool AdmitsItem(const ConditionBlock& d, ItemForm form, bool exact) {
    switch (form) {
      case ItemForm::kAlone:
        return !exact || !d.value.real;
      case ItemForm::kAdded:
        return !d.addends.empty();
      case ItemForm::kCase:
        return d.compare;
      case ItemForm::kCoalesce:
        return (!exact || !d.value.real) && d.block.item == EmptyItem::kCall &&
               Coalescible(d.block.call);
    }
    return false;
  }

  // The block's value as `form` writes it, every draw from `rng`: `(q)`; `(q) + o.x` either way
  // round (an addend whose sum with the value stays within its type, DrawConditionBlock);
  // `CASE WHEN (q) <op> k THEN 1 ELSE 0 END` (the variance family by > or = only); or
  // `COALESCE((q), k)` over a call NULL over no rows.
  void ItemExpression(Rng& rng, const ConditionBlock& d, ItemForm form) {
    const EmptyBlock& b = d.block;
    switch (form) {
      case ItemForm::kAlone:
        EmptyBlockText(rng, b);
        break;
      case ItemForm::kAdded: {
        const GenColumn& addend = *d.addends[rng.Below(d.addends.size())];
        used_.Add(Feature::kArithmetic);
        if (rng.Percent(50)) {
          EmptyBlockText(rng, b);
          Symbol("+");
          OuterValue(*b.c, addend);
        } else {
          OuterValue(*b.c, addend);
          Symbol("+");
          EmptyBlockText(rng, b);
        }
        break;
      }
      case ItemForm::kCase: {
        std::string_view op = rng.Pick(kOps);
        if (b.item == EmptyItem::kVariance) {
          op = rng.Percent(50) ? ">" : "=";
        }
        used_.Add(Feature::kCase);
        used_.Add(Feature::kIntegerLiteral);
        Keyword("CASE");
        Keyword("WHEN");
        EmptyBlockText(rng, b);
        Symbol(op);
        used_.Add(d.lit.features);
        Emit(d.lit.tokens);
        Keyword("THEN");
        ValueNumber(1);
        Keyword("ELSE");
        ValueNumber(0);
        Keyword("END");
        break;
      }
      case ItemForm::kCoalesce: {
        Literal fallback;
        if (b.call.arg->kind == ValueKind::kVarchar) {
          fallback = MakeLiteral(rng, *b.call.arg);
        } else {
          static constexpr auto kFallbacks = std::to_array<int64_t>({0, 1, -1, 100});
          fallback = SmallLiteral(rng.Pick(kFallbacks));
        }
        if (!allowed_.Contains(fallback.features)) {
          fallback = SmallLiteral(0);
        }
        Keyword("COALESCE");
        Symbol("(");
        EmptyBlockText(rng, b);
        Symbol(",");
        used_.Add(fallback.features);
        Emit(fallback.tokens);
        Symbol(")");
        break;
      }
    }
  }

  // An aggregate's argument over the block's value (CorrelatedItemValue): `o.x * (q)` or
  // `o.x + (q)` over an integer column of the binding the block reads out to, and the bounds of
  // its values.
  struct ValueArgument {
    const GenColumn* column = nullptr;
    bool product = false;
    std::pair<Int128, Int128> values;
  };

  // The bounds of every product of a value within `a` and one within `b`; std::nullopt where one
  // leaves Int128.
  static std::optional<std::pair<Int128, Int128>> ProductBounds(std::pair<Int128, Int128> a,
                                                                std::pair<Int128, Int128> b) {
    std::optional<std::pair<Int128, Int128>> out;
    for (const Int128 x : {a.first, a.second}) {
      for (const Int128 y : {b.first, b.second}) {
        Int128 product = 0;
        if (__builtin_mul_overflow(x, y, &product)) {
          return std::nullopt;
        }
        out = out.has_value()
                  ? std::pair(std::min(out->first, product), std::max(out->second, product))
                  : std::pair(product, product);
      }
    }
    return out;
  }

  // Whether a SUM of at most `rows` values within `values` stays within HUGEINT's 38 digits, the
  // bound antb1 keeps (DuckDB's is wider), whatever the order of the additions.
  static bool SumTotalFits(std::pair<Int128, Int128> values, int64_t rows) {
    const Int128 largest = std::max(values.first < 0 ? -values.first : values.first,
                                    values.second < 0 ? -values.second : values.second);
    Int128 total = 0;
    return !__builtin_mul_overflow(largest, Int128{std::max<int64_t>(rows, 1)}, &total) &&
           total <= MaxOfDigits(kMaxDecimalDigits);
  }

  // The arguments the block's value admits (pure: no draw): every integer column of the binding it
  // reads out to whose sum with the value, or product, stays within the value's type for every pair
  // of values the two can take. The result's type is the wider of the two, so the value's own holds
  // it wherever it holds the result.
  [[nodiscard]] std::vector<ValueArgument> ValueArguments(const ConditionBlock& d) const {
    std::vector<ValueArgument> out;
    if (!d.value.integer.has_value()) {
      return out;
    }
    const IntegerRange& range = *d.value.integer;
    for (const GenColumn& column : d.block.c->outer->columns) {
      if (column.kind != ValueKind::kInteger || !Usable(column, from_->any_path)) {
        continue;
      }
      const std::pair<Int128, Int128> bounds = IntegerBounds(column);
      if (SumFits(range.type, range.values, bounds)) {
        out.push_back(ValueArgument{
            .column = &column,
            .product = false,
            .values = {range.values.first + bounds.first, range.values.second + bounds.second}});
      }
      const std::optional<std::pair<Int128, Int128>> product = ProductBounds(range.values, bounds);
      if (product.has_value() && product->first >= range.type.first &&
          product->second <= range.type.second) {
        out.push_back(ValueArgument{.column = &column, .product = true, .values = *product});
      }
    }
    return out;
  }

  // The columns of `outer` that break the ties of an ORDER BY over a value read out to it: a column
  // a ref's statistics prove unique and never NULL, else all of them, so that over one table the
  // order is total (pure: no draw).
  [[nodiscard]] std::vector<const GenColumn*> TieBreakers(const Binding& outer) const {
    for (const Edge& edge : edges_) {
      if (edge.child_columns.size() != 1) {
        continue;
      }
      for (const bool as_child : {true, false}) {
        const GenTable& table = tables_[as_child ? edge.child : edge.parent];
        const GenKeyStats& stats = as_child ? edge.child_stats : edge.parent_stats;
        const std::size_t index = as_child ? edge.child_columns[0] : edge.parent_columns[0];
        if (SameName(table.name, outer.table->name) && index < outer.columns.size() &&
            table.rows > 0 && stats.non_null == table.rows && stats.distinct == table.rows &&
            stats.max_multiplicity == 1 && Usable(outer.columns[index], from_->any_path)) {
          return {&outer.columns[index]};
        }
      }
    }
    std::vector<const GenColumn*> all;
    for (const GenColumn& column : outer.columns) {
      if (Usable(column, from_->any_path)) {
        all.push_back(&column);
      }
    }
    return all;
  }

  // An ORDER BY item's direction, drawn from `rng`: DESC, ASC or neither, and now and then NULLS
  // FIRST or LAST.
  void SortDirection(Rng& rng) {
    const std::size_t direction = rng.Below(10);
    if (direction < 3) {
      Keyword("DESC");
    } else if (direction < 5) {
      Keyword("ASC");
    }
    if (allowed_.Has(Feature::kNullsOrder) && rng.Percent(20)) {
      used_.Add(Feature::kNullsOrder);
      Keyword("NULLS");
      Keyword(rng.Percent(50) ? "FIRST" : "LAST");
    }
  }

  // One more ORDER BY item, after the keys the block's ORDER BY has: `ORDER BY` first where it has
  // none, which `ordered` then records.
  void NextOrderItem(bool& ordered) {
    if (ordered) {
      Symbol(",");
      return;
    }
    used_.Add(Feature::kOrderBy);
    Keyword("ORDER");
    Keyword("BY");
    ordered = true;
  }

  // SQ5b's correlated values outside conditions (ADR 0041's SQ5b), where the query holds no other
  // subquery and SQ5a's wrote none: drawn after them, from a stream of its own, so that a query
  // without one is the query its seed gave before. SQ6's block q (DrawConditionBlock), correlated
  // to a FROM binding o, stands as a value in one of four places, each drawn as often as the others
  // the block and the allowed features admit (its pieces written at the end and moved to their
  // places):
  //   - one more select item of a block that does not aggregate: `(q)`, `(q) + o.x` either way
  //     round (an integer value whose type holds every sum), `CASE WHEN (q) <op> k THEN 1 ELSE 0
  //     END`, or `COALESCE((q), k)` over a call NULL over no rows (ItemExpression);
  //   - an ORDER BY item of such a block, after the keys its ORDER BY has: one of those
  //     expressions, or such a select item (aliased `cv` or not) ordered by its alias or position
  //     (a position before any star), the only form under SELECT DISTINCT; then, but under
  //     DISTINCT, o's columns that make the order total over one table (TieBreakers). `ordered`
  //     records the ORDER BY, so the answer is compared in order (CompareOrdered);
  //   - a GROUP BY key of a block that aggregates without grouping sets: such a select item,
  //     grouped by its alias or position, and now and then ordered by its position too; `grouped`
  //     records that the block now groups;
  //   - an aggregate's argument beside an integer column of o, `AGG(o.x * (q))` or `AGG(o.x + (q))`
  //     either way round (SUM, MIN, MAX or COUNT [DISTINCT]), whose type holds every value it can
  //     take, a SUM's total within HUGEINT's 38 digits too, as one more select item, or in HAVING
  //     (against a literal) or ORDER BY of a block that groups or aggregates already.
  // Never: a correlated value above an aggregation (a grouped or global block's select item or
  // ORDER BY item that is no GROUP BY key and holds it outside an aggregate, HAVING over it; SQ13),
  // an aggregate's argument of the value alone or with literals only, a value inside ROLLUP, CUBE
  // or GROUPING SETS; a DOUBLE value (AVG, the variance family) as a sort key, a key or a SELECT
  // DISTINCT item but in a CASE that compares it with 0; an ORDER BY expression over the alias of
  // the value's item (D37: only the alias alone or the item's position); a key written again (D38:
  // the select list holds the value once, GROUP BY reads its alias or position); and no map that
  // can fail, whose error would depend on the plan (D16, D24, D32): no CAST, no division,
  // arithmetic only where the result's type holds every value. The block keeps SQ6's never-list: no
  // constant item or HAVING over calls that are all NULL over no rows (decision 29's family), no
  // correlation of two types. An inner aggregate needs a select list that settles the row shape
  // (InnerAggregateFits), which a GROUP BY key and an aggregate of the block settle themselves.
  void CorrelatedItemValue(const MarkSlots& slots, Shape shape,
                           const std::vector<const GenColumn*>& keys, bool& ordered,
                           bool& grouped) {
    const bool other_subquery =
        used_.Has(Feature::kInSubquery) || used_.Has(Feature::kScalarSubquery) ||
        used_.Has(Feature::kCorrelatedExists) || used_.Has(Feature::kCorrelatedIn) ||
        used_.Has(Feature::kCorrelatedAggregate) || used_.Has(Feature::kUncorrelatedValue) ||
        used_.Has(Feature::kConditionValue) || used_.Has(Feature::kHavingValue) ||
        used_.Has(Feature::kItemValue) || used_.Has(Feature::kGroupValue) ||
        used_.Has(Feature::kInMark) || used_.Has(Feature::kInForm) ||
        used_.Has(Feature::kCorrelatedEmptyValue) || used_.Has(Feature::kCorrelatedConditionValue);
    if (other_subquery || !allowed_.Has(Feature::kCorrelatedItemValue) ||
        !allowed_.Has(Feature::kIntegerLiteral)) {
      return;
    }
    Rng& rng = item_correlated_rng_;
    const std::vector<CorrelatedCandidate> candidates = CorrelatedCandidates();
    if (candidates.empty() || !rng.Percent(kItemCorrelatedPercent)) {
      return;
    }
    const bool aggregate = shape == Shape::kAggregates;
    // One more select item makes a list of several items, after a lone star a star among items.
    const bool new_item = allowed_.Has(Feature::kMultipleItems) &&
                          (!slots.lone_star || allowed_.Has(Feature::kStarItems));
    // What reads that item again: its alias, or its position where no star stands before it.
    const bool alias = allowed_.Has(Feature::kAlias);
    const bool position = allowed_.Has(Feature::kPosition) && !starred_;
    // A block that does not aggregate, whose select list settles the row shape.
    const bool projection = !aggregate && InnerAggregateFits();
    const bool grouping_sets = used_.Has(Feature::kRollup) || used_.Has(Feature::kGroupingSets) ||
                               used_.Has(Feature::kCube);
    // The block groups or aggregates already, so a HAVING or an ORDER BY aggregate keeps its shape.
    const bool aggregated =
        aggregate && (aggregate_emitted_ || !keys.empty() || slots.constant_group || slots.having);
    const bool order_ok = allowed_.Has(Feature::kOrderBy);
    std::vector<ArgumentPlace> argument_places;
    if (new_item) {
      argument_places.push_back(ArgumentPlace::kItem);
    }
    if (aggregated && allowed_.Has(Feature::kHaving)) {
      argument_places.push_back(ArgumentPlace::kHaving);
    }
    if (aggregated && order_ok && !distinct_) {
      argument_places.push_back(ArgumentPlace::kOrderBy);
    }
    std::vector<Agg> aggs;
    for (const Agg agg : {Agg::kSum, Agg::kMin, Agg::kMax, Agg::kCount, Agg::kCountDistinct}) {
      if (allowed_.Has(AggFeature(agg))) {
        aggs.push_back(agg);
      }
    }
    std::vector<ItemPlace> places;
    if (projection && new_item) {
      places.push_back(ItemPlace::kItem);
    }
    if (projection && order_ok && (!distinct_ || (new_item && (alias || position)))) {
      places.push_back(ItemPlace::kOrderBy);
    }
    if (aggregate && !grouping_sets && allowed_.Has(Feature::kGroupBy) && new_item &&
        (alias || position)) {
      places.push_back(ItemPlace::kGroupBy);
    }
    if (aggregate && allowed_.Has(Feature::kArithmetic) && !argument_places.empty() &&
        !aggs.empty()) {
      places.push_back(ItemPlace::kArgument);
    }
    if (places.empty()) {
      return;
    }
    const ItemPlace place = places[rng.Below(places.size())];
    ItemForm form = ItemForm::kAlone;
    if (place != ItemPlace::kArgument) {
      std::vector<ItemForm> forms = {ItemForm::kAlone, ItemForm::kCoalesce};
      if (allowed_.Has(Feature::kArithmetic)) {
        forms.push_back(ItemForm::kAdded);
      }
      if (allowed_.Has(Feature::kCase)) {
        forms.push_back(ItemForm::kCase);
      }
      form = forms[rng.Below(forms.size())];
    }
    const bool exact = place != ItemPlace::kItem || distinct_;
    const auto suits = [&](const ConditionBlock& d) {
      return place == ItemPlace::kArgument ? !ValueArguments(d).empty()
                                           : AdmitsItem(d, form, exact);
    };
    // Blocks are drawn until one suits the place (8 at most); a value expression then falls back to
    // the value alone, or to a CASE (a DOUBLE compared with 0), one of which suits every block.
    std::optional<ConditionBlock> drawn;
    for (int attempt = 0; attempt < 8 && !(drawn.has_value() && suits(*drawn)); ++attempt) {
      if (std::optional<ConditionBlock> next =
              DrawConditionBlock(rng, candidates[rng.Below(candidates.size())])) {
        drawn = std::move(next);
      }
    }
    if (!drawn.has_value()) {
      return;  // no inner table offers a call
    }
    const ConditionBlock& d = *drawn;
    const CorrelatedCandidate& c = *d.block.c;
    if (place != ItemPlace::kArgument && !AdmitsItem(d, form, exact)) {
      if (AdmitsItem(d, ItemForm::kAlone, exact)) {
        form = ItemForm::kAlone;
      } else if (allowed_.Has(Feature::kCase) && AdmitsItem(d, ItemForm::kCase, exact)) {
        form = ItemForm::kCase;
      } else {
        return;
      }
    }
    // The value as one more select item, last in the list, with its alias where `aliased`.
    const auto value_item = [&](bool aliased) {
      const std::size_t end = tokens_.size();
      used_.Add(Feature::kMultipleItems);
      if (slots.lone_star) {
        used_.Add(Feature::kStarItems);
      }
      Symbol(",");
      ItemExpression(rng, d, form);
      if (aliased) {
        used_.Add(Feature::kAlias);
        if (rng.Percent(50)) {
          Keyword("AS");
        }
        tokens_.push_back({.kind = Token::Kind::kAlias, .text = std::string(kValueAlias)});
      }
      std::rotate(tokens_.begin() + static_cast<std::ptrdiff_t>(slots.select_end),
                  tokens_.begin() + static_cast<std::ptrdiff_t>(end), tokens_.end());
    };
    // The item `value_item` writes, read by its alias or its position.
    const auto item_reference = [&](bool aliased) {
      if (aliased) {
        tokens_.push_back({.kind = Token::Kind::kAlias, .text = std::string(kValueAlias)});
      } else {
        Position(select_items_ + 1);
      }
    };
    switch (place) {
      case ItemPlace::kItem:
        used_.Add(Feature::kCorrelatedItemValue);
        value_item(/*aliased=*/false);
        return;
      case ItemPlace::kOrderBy: {
        // The ORDER BY first, at the end of the block; then the item, before the FROM.
        const bool by_item = distinct_ || (new_item && (alias || position) && rng.Percent(50));
        const bool aliased = by_item && alias && (!position || rng.Percent(50));
        used_.Add(Feature::kCorrelatedItemValue);
        NextOrderItem(ordered);
        if (by_item) {
          item_reference(aliased);
        } else {
          ItemExpression(rng, d, form);
        }
        SortDirection(rng);
        // A SELECT DISTINCT orders by its items alone.
        if (!distinct_) {
          for (const GenColumn* column : TieBreakers(*c.outer)) {
            Symbol(",");
            OuterValue(c, *column);
          }
        }
        if (by_item) {
          value_item(aliased);
        }
        return;
      }
      case ItemPlace::kGroupBy: {
        // The ORDER BY first, at the end of the block; then the key, before HAVING; then the item.
        const bool aliased = alias && (!position || rng.Percent(50));
        used_.Add(Feature::kCorrelatedItemValue);
        used_.Add(Feature::kGroupBy);
        if (order_ok && position && rng.Percent(35)) {
          NextOrderItem(ordered);
          item_reference(/*aliased=*/false);
          SortDirection(rng);
        }
        const std::size_t end = tokens_.size();
        if (!keys.empty() || slots.constant_group) {
          Symbol(",");
        } else {
          Keyword("GROUP");
          Keyword("BY");
        }
        item_reference(aliased);
        std::rotate(tokens_.begin() + static_cast<std::ptrdiff_t>(slots.group_end),
                    tokens_.begin() + static_cast<std::ptrdiff_t>(end), tokens_.end());
        value_item(aliased);
        grouped = true;
        return;
      }
      case ItemPlace::kArgument:
        break;
    }
    const std::vector<ValueArgument> arguments = ValueArguments(d);
    if (arguments.empty()) {
      return;  // no block of the 8 admits one
    }
    const ValueArgument& argument = arguments[rng.Below(arguments.size())];
    std::vector<Agg> fitting;
    for (const Agg agg : aggs) {
      if (agg != Agg::kSum || SumTotalFits(argument.values, rows_)) {
        fitting.push_back(agg);
      }
    }
    if (fitting.empty()) {
      return;
    }
    const Agg agg = fitting[rng.Below(fitting.size())];
    const ArgumentPlace where = argument_places[rng.Below(argument_places.size())];
    // `AGG(o.x * (q))`, `AGG((q) + o.x)` and their kin.
    const auto call = [&] {
      used_.Add(AggFeature(agg));
      used_.Add(Feature::kArithmetic);
      Keyword(AggName(agg));
      Symbol("(");
      if (agg == Agg::kCountDistinct) {
        Keyword("DISTINCT");
      }
      const std::string_view op = argument.product ? "*" : "+";
      if (rng.Percent(50)) {
        EmptyBlockText(rng, d.block);
        Symbol(op);
        OuterValue(c, *argument.column);
      } else {
        OuterValue(c, *argument.column);
        Symbol(op);
        EmptyBlockText(rng, d.block);
      }
      Symbol(")");
    };
    used_.Add(Feature::kCorrelatedItemValue);
    switch (where) {
      case ArgumentPlace::kItem: {
        const std::size_t end = tokens_.size();
        used_.Add(Feature::kMultipleItems);
        aggregate_emitted_ = true;
        Symbol(",");
        call();
        std::rotate(tokens_.begin() + static_cast<std::ptrdiff_t>(slots.select_end),
                    tokens_.begin() + static_cast<std::ptrdiff_t>(end), tokens_.end());
        return;
      }
      case ArgumentPlace::kHaving: {
        // The aggregate's values, for a literal of them: a count's, a SUM's of at most the rows
        // the block reads, MIN's and MAX's its argument's.
        std::pair<Int128, Int128> values = argument.values;
        if (agg == Agg::kSum) {
          values = {std::min<Int128>(0, argument.values.first * rows_),
                    std::max<Int128>(0, argument.values.second * rows_)};
        } else if (agg == Agg::kCount || agg == Agg::kCountDistinct) {
          values = {0, rows_};
        }
        Literal bound = MakeLiteral(rng, GenColumn{.name = {},
                                                   .kind = ValueKind::kInteger,
                                                   .min = ClampToBigint(values.first),
                                                   .max = ClampToBigint(values.second)});
        if (!allowed_.Contains(bound.features)) {
          bound = SmallLiteral(0);
        }
        const std::string_view op = rng.Pick(kOps);
        const std::size_t end = tokens_.size();
        used_.Add(Feature::kHaving);
        Keyword(slots.having ? "AND" : "HAVING");
        call();
        Symbol(op);
        used_.Add(bound.features);
        Emit(bound.tokens);
        std::rotate(tokens_.begin() + static_cast<std::ptrdiff_t>(slots.having_end),
                    tokens_.begin() + static_cast<std::ptrdiff_t>(end), tokens_.end());
        return;
      }
      case ArgumentPlace::kOrderBy:
        NextOrderItem(ordered);
        call();
        SortDirection(rng);
        return;
    }
  }

  // An inner JOIN's ON as EmitFrom wrote it: the FROM position of its item, and the token position
  // where the ON ends.
  struct OnSlot {
    std::size_t item = 0;
    std::size_t end = 0;
  };

  // Where SQ8a's mark stands (CorrelatedExistsMark lists them).
  enum class ExistsPlace : std::uint8_t { kWhere, kOn, kItem, kOrderBy, kGroupBy, kArgument };

  // The forms of a condition that holds SQ8a's marks (ExistsCondition lists them).
  enum class ExistsForm : std::uint8_t { kAlone, kOr, kTwo, kNotAnd, kNotOr };

  // The alias of SQ8a's mark item: no column of the tables is named so, the select list's own
  // aliases are a1 to a3, and SQ5b's value item's is cv.
  static constexpr std::string_view kMarkAlias = "cm";

  // An aggregate over SQ8a's CASE (MarkCalls): the call, the column of the mark's binding that its
  // THEN reads, and whether it has ELSE 0.
  struct MarkCall {
    Agg agg = Agg::kCount;
    const GenColumn* column = nullptr;
    bool otherwise = false;
  };

  // SQ8a's correlated EXISTS marks (ADR 0041's SQ8a), where the query holds no other subquery:
  // drawn after SQ5b's values, from a stream of its own, so that a query without one is the query
  // its seed gave before. A mark is `[NOT] EXISTS (q)` over ExistsMarkBlock's plain block,
  // correlated to a FROM binding o, TRUE or FALSE and never NULL. It stands inside a condition of
  // ExistsCondition's forms, never as a conjunct by itself (a semi or an anti join), in one of six
  // places, each drawn as often as the others the block and the allowed features admit (WHERE
  // twice as often), its pieces written at the end and moved to their places:
  //   - one more top-level conjunct of WHERE (ExistsFilter);
  //   - one more conjunct of the ON of an inner JOIN with no comma before it, outside a FULL JOIN's
  //     left input (MarkOns), whose marks read the FROM items up to that JOIN alone;
  //   - one more select item of a block that does not aggregate, `CASE WHEN <condition> THEN v
  //     ELSE w END` (ExistsCase), now and then aliased cm;
  //   - an ORDER BY item of such a block, after the keys its ORDER BY has: that CASE, or such an
  //     item read by its alias or position (no star before it), the only form under SELECT
  //     DISTINCT; `ordered` records the ORDER BY;
  //   - a GROUP BY key of a block that aggregates without grouping sets: such an item, grouped by
  //     its alias or position, now and then ordered by its position too; `grouped` records that
  //     the block now groups;
  //   - an aggregate's argument that reads a column of o beside the marks, `AGG(CASE WHEN
  //     <condition> THEN o.x [ELSE 0] END)` (MarkCalls), as one more select item, or in HAVING
  //     (against a literal) or ORDER BY of a block that groups or aggregates already.
  // A quarter of them take one more top-level WHERE conjunct beside, `[NOT] EXISTS (q)`: a semi or
  // an anti join next to the mark. Never: a mark in HAVING, or in a select item or ORDER BY item
  // of a block that aggregates, outside an aggregate's argument (SQ13); an aggregate over marks and
  // literals alone; EXISTS as a value (`SELECT EXISTS (q)`, `EXISTS (q) = TRUE`); a mark in a LEFT
  // or FULL JOIN's ON, inside a FULL JOIN's left input, or in an ON that reads a comma sibling
  // (DuckDB answers a correlated subquery there wrongly, docs/testing.md); a residual by <> or !=
  // (DuckDB answers it wrongly under a mark, ExistsMarkBlock); the mark item's text written again
  // (D38) or an ORDER BY expression over its alias (D37); and no arithmetic, so that nothing can
  // fail (D35).
  void CorrelatedExistsMark(const MarkSlots& slots, Shape shape,
                            const std::vector<const GenColumn*>& keys, bool& ordered,
                            bool& grouped) {
    const bool other_subquery =
        used_.Has(Feature::kInSubquery) || used_.Has(Feature::kScalarSubquery) ||
        used_.Has(Feature::kCorrelatedExists) || used_.Has(Feature::kCorrelatedIn) ||
        used_.Has(Feature::kCorrelatedAggregate) || used_.Has(Feature::kUncorrelatedValue) ||
        used_.Has(Feature::kConditionValue) || used_.Has(Feature::kHavingValue) ||
        used_.Has(Feature::kItemValue) || used_.Has(Feature::kGroupValue) ||
        used_.Has(Feature::kInMark) || used_.Has(Feature::kInForm) ||
        used_.Has(Feature::kCorrelatedEmptyValue) ||
        used_.Has(Feature::kCorrelatedConditionValue) || used_.Has(Feature::kCorrelatedItemValue);
    if (other_subquery || !allowed_.Has(Feature::kCorrelatedExistsMark)) {
      return;
    }
    Rng& rng = exists_mark_rng_;
    const std::vector<CorrelatedCandidate> candidates = CorrelatedCandidates();
    if (candidates.empty() || !rng.Percent(kExistsMarkPercent)) {
      return;
    }
    // The candidate whose binding the marks' other branches and an aggregate's argument read.
    const CorrelatedCandidate& home = candidates[rng.Below(candidates.size())];
    const bool booleans = allowed_.Has(Feature::kBooleanExpressions);
    const bool cases = MarkCases();
    const bool filters = allowed_.Has(Feature::kWhere) && (booleans || cases);
    const bool aggregate = shape == Shape::kAggregates;
    // One more select item makes a list of several items, after a lone star a star among items.
    const bool new_item = allowed_.Has(Feature::kMultipleItems) &&
                          (!slots.lone_star || allowed_.Has(Feature::kStarItems));
    // What reads that item again: its alias, or its position where no star stands before it.
    const bool alias = allowed_.Has(Feature::kAlias);
    const bool position = allowed_.Has(Feature::kPosition) && !starred_;
    const bool grouping_sets = used_.Has(Feature::kRollup) || used_.Has(Feature::kGroupingSets) ||
                               used_.Has(Feature::kCube);
    // The block groups or aggregates already, so a HAVING or an ORDER BY aggregate keeps its shape.
    const bool aggregated =
        aggregate && (aggregate_emitted_ || !keys.empty() || slots.constant_group || slots.having);
    const bool order_ok = allowed_.Has(Feature::kOrderBy);
    // The ONs a mark may join that reach the home binding.
    std::vector<OnSlot> ons;
    if (filters) {
      const std::size_t home_at = BindingPosition(*home.outer);
      for (const OnSlot& slot : MarkOns()) {
        if (slot.item >= home_at) {
          ons.push_back(slot);
        }
      }
    }
    std::vector<ArgumentPlace> argument_places;
    if (new_item) {
      argument_places.push_back(ArgumentPlace::kItem);
    }
    if (aggregated && allowed_.Has(Feature::kHaving)) {
      argument_places.push_back(ArgumentPlace::kHaving);
    }
    if (aggregated && order_ok && !distinct_) {
      argument_places.push_back(ArgumentPlace::kOrderBy);
    }
    const std::vector<MarkCall> calls = MarkCalls(home);
    std::vector<ExistsPlace> places;
    if (filters) {
      places.push_back(ExistsPlace::kWhere);
      places.push_back(ExistsPlace::kWhere);
    }
    if (!ons.empty()) {
      places.push_back(ExistsPlace::kOn);
    }
    if (!aggregate && cases && new_item) {
      places.push_back(ExistsPlace::kItem);
    }
    if (!aggregate && cases && order_ok && (!distinct_ || (new_item && (alias || position)))) {
      places.push_back(ExistsPlace::kOrderBy);
    }
    if (aggregate && cases && !grouping_sets && allowed_.Has(Feature::kGroupBy) && new_item &&
        (alias || position)) {
      places.push_back(ExistsPlace::kGroupBy);
    }
    if (aggregate && allowed_.Has(Feature::kCase) && !argument_places.empty() && !calls.empty()) {
      places.push_back(ExistsPlace::kArgument);
    }
    if (places.empty()) {
      return;
    }
    const ExistsPlace place = places[rng.Below(places.size())];
    // The candidates the marks may read: in an ON, those whose binding the ON reaches.
    OnSlot on;
    std::vector<CorrelatedCandidate> scope = candidates;
    if (place == ExistsPlace::kOn) {
      on = ons[rng.Below(ons.size())];
      std::erase_if(
          scope, [&](const CorrelatedCandidate& c) { return BindingPosition(*c.outer) > on.item; });
    }
    // A top-level [NOT] EXISTS conjunct beside the mark, now and then: first in WHERE, its tokens
    // moved there, where the slots after it shift by their count. WHERE's mark writes it itself.
    MarkSlots at = slots;
    const bool beside = allowed_.Has(Feature::kWhere) && rng.Percent(kExistsBesidePercent);
    used_.Add(Feature::kCorrelatedExistsMark);
    if (beside && place != ExistsPlace::kWhere) {
      const std::size_t end = tokens_.size();
      used_.Add(Feature::kWhere);
      Keyword(at.where_written ? "AND" : "WHERE");
      ExistsMark(rng, candidates, nullptr);
      const std::size_t written = tokens_.size() - end;
      std::rotate(tokens_.begin() + static_cast<std::ptrdiff_t>(at.where_end),
                  tokens_.begin() + static_cast<std::ptrdiff_t>(end), tokens_.end());
      at.where_end += written;
      at.group_end += written;
      at.having_end += written;
      at.where_written = true;
    }
    // The mark as one more select item, last in the list, with its alias where `aliased`.
    const auto mark_item = [&](bool aliased) {
      const std::size_t end = tokens_.size();
      used_.Add(Feature::kMultipleItems);
      if (at.lone_star) {
        used_.Add(Feature::kStarItems);
      }
      Symbol(",");
      ExistsCase(rng, scope, home);
      if (aliased) {
        used_.Add(Feature::kAlias);
        if (rng.Percent(50)) {
          Keyword("AS");
        }
        tokens_.push_back({.kind = Token::Kind::kAlias, .text = std::string(kMarkAlias)});
      }
      std::rotate(tokens_.begin() + static_cast<std::ptrdiff_t>(at.select_end),
                  tokens_.begin() + static_cast<std::ptrdiff_t>(end), tokens_.end());
    };
    // The item `mark_item` writes, read by its alias or its position.
    const auto item_reference = [&](bool aliased) {
      if (aliased) {
        tokens_.push_back({.kind = Token::Kind::kAlias, .text = std::string(kMarkAlias)});
      } else {
        Position(select_items_ + 1);
      }
    };
    switch (place) {
      case ExistsPlace::kWhere: {
        const std::size_t end = tokens_.size();
        const bool beside_first = beside && rng.Percent(50);
        used_.Add(Feature::kWhere);
        Keyword(at.where_written ? "AND" : "WHERE");
        if (beside_first) {
          ExistsMark(rng, candidates, nullptr);
          Keyword("AND");
        }
        ExistsFilter(rng, scope, home);
        if (beside && !beside_first) {
          Keyword("AND");
          ExistsMark(rng, candidates, nullptr);
        }
        std::rotate(tokens_.begin() + static_cast<std::ptrdiff_t>(at.where_end),
                    tokens_.begin() + static_cast<std::ptrdiff_t>(end), tokens_.end());
        return;
      }
      case ExistsPlace::kOn: {
        const std::size_t end = tokens_.size();
        used_.Add(Feature::kWhere);  // as for any condition of an ON beyond its keys
        Keyword("AND");
        ExistsFilter(rng, scope, home);
        std::rotate(tokens_.begin() + static_cast<std::ptrdiff_t>(on.end),
                    tokens_.begin() + static_cast<std::ptrdiff_t>(end), tokens_.end());
        return;
      }
      case ExistsPlace::kItem:
        mark_item(alias && rng.Percent(30));
        return;
      case ExistsPlace::kOrderBy: {
        // The ORDER BY first, at the end of the block; then the item, before the FROM.
        const bool by_item = distinct_ || (new_item && (alias || position) && rng.Percent(50));
        const bool aliased = by_item && alias && (!position || rng.Percent(50));
        NextOrderItem(ordered);
        if (by_item) {
          item_reference(aliased);
        } else {
          ExistsCase(rng, scope, home);
        }
        SortDirection(rng);
        if (by_item) {
          mark_item(aliased);
        }
        return;
      }
      case ExistsPlace::kGroupBy: {
        // The ORDER BY first, at the end of the block; then the key, before HAVING; then the item.
        const bool aliased = alias && (!position || rng.Percent(50));
        used_.Add(Feature::kGroupBy);
        if (order_ok && position && rng.Percent(35)) {
          NextOrderItem(ordered);
          item_reference(/*aliased=*/false);
          SortDirection(rng);
        }
        const std::size_t end = tokens_.size();
        if (!keys.empty() || at.constant_group) {
          Symbol(",");
        } else {
          Keyword("GROUP");
          Keyword("BY");
        }
        item_reference(aliased);
        std::rotate(tokens_.begin() + static_cast<std::ptrdiff_t>(at.group_end),
                    tokens_.begin() + static_cast<std::ptrdiff_t>(end), tokens_.end());
        mark_item(aliased);
        grouped = true;
        return;
      }
      case ExistsPlace::kArgument:
        break;
    }
    const MarkCall& call = calls[rng.Below(calls.size())];
    switch (argument_places[rng.Below(argument_places.size())]) {
      case ArgumentPlace::kItem: {
        const std::size_t end = tokens_.size();
        used_.Add(Feature::kMultipleItems);
        aggregate_emitted_ = true;
        Symbol(",");
        MarkCallText(rng, call, scope, home);
        std::rotate(tokens_.begin() + static_cast<std::ptrdiff_t>(at.select_end),
                    tokens_.begin() + static_cast<std::ptrdiff_t>(end), tokens_.end());
        return;
      }
      case ArgumentPlace::kHaving: {
        const Literal bound = MarkCallLiteral(rng, call);
        const std::string_view op = rng.Pick(kOps);
        const std::size_t end = tokens_.size();
        used_.Add(Feature::kHaving);
        Keyword(at.having ? "AND" : "HAVING");
        MarkCallText(rng, call, scope, home);
        if (allowed_.Contains(bound.features)) {
          Symbol(op);
          used_.Add(bound.features);
          Emit(bound.tokens);
        } else {
          Keyword("IS");
          Keyword("NOT");
          Keyword("NULL");
        }
        std::rotate(tokens_.begin() + static_cast<std::ptrdiff_t>(at.having_end),
                    tokens_.begin() + static_cast<std::ptrdiff_t>(end), tokens_.end());
        return;
      }
      case ArgumentPlace::kOrderBy:
        NextOrderItem(ordered);
        MarkCallText(rng, call, scope, home);
        SortDirection(rng);
        return;
    }
  }

  // Whether SQ8a's CASE can be written: kCase, and the literals of its values, 1 and 0 or 'y' and
  // 'n'.
  [[nodiscard]] bool MarkCases() const {
    return allowed_.Has(Feature::kCase) &&
           (allowed_.Has(Feature::kIntegerLiteral) || allowed_.Has(Feature::kStringLiteral));
  }

  // The FROM position of binding `b`, or the number of bindings.
  [[nodiscard]] std::size_t BindingPosition(const Binding& b) const {
    for (std::size_t k = 0; k < from_->bindings.size(); ++k) {
      if (&from_->bindings[k] == &b) {
        return k;
      }
    }
    return from_->bindings.size();
  }

  // The inner ONs SQ8a's mark may join (pure: no draw): those of a JOIN with no comma before it,
  // so that the ON reads its own join group alone, and outside a FULL JOIN's left input (a FULL
  // JOIN after it, no comma between), which the binder refuses a correlated subquery in.
  [[nodiscard]] std::vector<OnSlot> MarkOns() const {
    std::vector<OnSlot> out;
    for (const OnSlot& slot : on_slots_) {
      if (GroupStart(*from_, slot.item) != 0) {
        continue;
      }
      bool padded = false;
      for (std::size_t p = slot.item + 1; p < from_->bindings.size(); ++p) {
        const FromConnector connector = from_->bindings[p].connector;
        if (connector == FromConnector::kComma) {
          break;
        }
        if (connector == FromConnector::kFull) {
          padded = true;
          break;
        }
      }
      if (!padded) {
        out.push_back(slot);
      }
    }
    return out;
  }

  // The columns of `home`'s binding that a mark's other branch compares with a literal (pure: no
  // draw).
  [[nodiscard]] std::vector<const GenColumn*> BranchColumns(const CorrelatedCandidate& home) const {
    std::vector<const GenColumn*> out;
    for (const GenColumn& column : home.outer->columns) {
      if (Usable(column, from_->any_path) && CanLiteral(column.kind)) {
        out.push_back(&column);
      }
    }
    return out;
  }

  // Whether two columns are of one SQL type, not merely one ValueKind, and neither DOUBLE nor read
  // otherwise than the other: a residual of SQ8a's block compares them in that type in both
  // engines.
  static bool OneSqlType(const GenColumn& a, const GenColumn& b) {
    if (a.kind != b.kind || a.kind == ValueKind::kDouble || a.via_override != b.via_override) {
      return false;
    }
    switch (a.kind) {
      case ValueKind::kInteger:
        return a.min == b.min && a.max == b.max;
      case ValueKind::kDecimal:
        return a.precision == b.precision && a.scale == b.scale;
      case ValueKind::kDouble:
      case ValueKind::kVarchar:
      case ValueKind::kDate:
        break;
    }
    return true;
  }

  // The pairs of an inner and an outer column that a residual of SQ8a's block over `c` compares
  // (pure: no draw): both usable, of one SQL type (OneSqlType), the key's own two among them.
  [[nodiscard]] std::vector<std::pair<const GenColumn*, const GenColumn*>> ResidualPairs(
      const CorrelatedCandidate& c) const {
    std::vector<std::pair<const GenColumn*, const GenColumn*>> out;
    if (!allowed_.Has(Feature::kCompareColumns)) {
      return out;
    }
    for (const GenColumn& inner : c.inner->columns) {
      for (const GenColumn& outer : c.outer->columns) {
        if (OneSqlType(inner, outer) && Usable(inner, from_->any_path) &&
            Usable(outer, from_->any_path)) {
          out.emplace_back(&inner, &outer);
        }
      }
    }
    return out;
  }

  // The aggregates over SQ8a's CASE that the columns of `home`'s binding admit (pure: no draw):
  // COUNT of any usable column; COUNT DISTINCT, MIN and MAX of one that is not DOUBLE (whose NaN
  // and -0.0 the engines need not tell apart alike); SUM of an integer whose total over the rows
  // stays within HUGEINT's 38 digits, with and without ELSE 0.
  [[nodiscard]] std::vector<MarkCall> MarkCalls(const CorrelatedCandidate& home) const {
    std::vector<MarkCall> out;
    for (const GenColumn& column : home.outer->columns) {
      if (!Usable(column, from_->any_path)) {
        continue;
      }
      if (allowed_.Has(Feature::kCountColumn)) {
        out.push_back(MarkCall{.agg = Agg::kCount, .column = &column, .otherwise = false});
      }
      if (column.kind == ValueKind::kDouble) {
        continue;
      }
      for (const Agg agg : {Agg::kCountDistinct, Agg::kMin, Agg::kMax}) {
        if (allowed_.Has(AggFeature(agg))) {
          out.push_back(MarkCall{.agg = agg, .column = &column, .otherwise = false});
        }
      }
      if (column.kind == ValueKind::kInteger && allowed_.Has(Feature::kSum)) {
        const auto [low, high] = IntegerBounds(column);
        if (SumTotalFits({std::min<Int128>(0, low), std::max<Int128>(0, high)}, rows_)) {
          out.push_back(MarkCall{.agg = Agg::kSum, .column = &column, .otherwise = false});
          if (allowed_.Has(Feature::kIntegerLiteral)) {
            out.push_back(MarkCall{.agg = Agg::kSum, .column = &column, .otherwise = true});
          }
        }
      }
    }
    return out;
  }

  // `[NOT] EXISTS (q)` over `c`, or over a candidate of `scope` without one, NOT EXISTS 40% of the
  // time (ExistsMarkBlock writes q).
  void ExistsMark(Rng& rng, const std::vector<CorrelatedCandidate>& scope,
                  const CorrelatedCandidate* c) {
    const CorrelatedCandidate& over = c != nullptr ? *c : scope[rng.Below(scope.size())];
    if (rng.Percent(kNotExistsPercent)) {
      Keyword("NOT");
    }
    Keyword("EXISTS");
    ExistsMarkBlock(rng, over);
  }

  // SQ8a's plain block over `c`, every draw from `rng`: `(SELECT * FROM inner WHERE <key> [AND
  // inner.x <op> k] [AND inner.y <op> o.z])`. The key is `inner.k = o.k`, or now and then IS NOT
  // DISTINCT FROM, either way round, over the candidate's two columns of one SQL type; the inner
  // conjunct compares a column of the inner table with a literal of it, before or after the key;
  // the residual compares an inner and an outer column of one SQL type (ResidualPairs) by =, <, <=,
  // > or >=, either way round. Nothing in it groups, orders, limits, aggregates, computes or reads
  // a block two levels out, and its select list `*` and its clauses record no feature of their own.
  void ExistsMarkBlock(Rng& rng, const CorrelatedCandidate& c) {
    std::vector<const GenColumn*> literal_columns;
    for (const GenColumn& column : c.inner->columns) {
      if (Usable(column, from_->any_path) && CanLiteral(column.kind)) {
        literal_columns.push_back(&column);
      }
    }
    const GenColumn* filtered = nullptr;
    Literal filter;
    std::string_view filter_op = "=";
    if (!literal_columns.empty() && rng.Percent(kMarkFilterPercent)) {
      filtered = literal_columns[rng.Below(literal_columns.size())];
      filter = MakeLiteral(rng, *filtered);
      filter_op = rng.Pick(kOps);
      if (!allowed_.Contains(filter.features)) {
        filtered = nullptr;
      }
    }
    // Never <> or !=: under a mark DuckDB 1.5 takes `inner.x <> o.y` for true where o.y is NULL
    // (but over a filter of the outer rows first), so it answers such a block wrongly; its semi
    // join and every other comparison it answers right.
    static constexpr auto kResidualOps =
        std::to_array<std::string_view>({"=", "<", "<=", ">", ">="});
    const std::vector<std::pair<const GenColumn*, const GenColumn*>> pairs = ResidualPairs(c);
    const std::pair<const GenColumn*, const GenColumn*>* residual = nullptr;
    std::string_view residual_op = "<";
    bool residual_outer_first = false;
    if (!pairs.empty() && rng.Percent(kMarkResidualPercent)) {
      residual = &pairs[rng.Below(pairs.size())];
      residual_op = rng.Pick(kResidualOps);
      residual_outer_first = rng.Percent(30);
    }
    // SQ8b shapes correlate through the key alone; general residual bindings need SQ9.
    const std::size_t shape =
        allowed_.Has(Feature::kCorrelatedExistsBlock) && rng.Percent(35) ? 1 + rng.Below(7) : 0;
    if (shape != 0) {
      used_.Add(Feature::kCorrelatedExistsBlock);
      residual = nullptr;
    }
    const bool filter_first = filtered != nullptr && rng.Percent(30);
    const bool outer_first = rng.Percent(25);
    // Drawn whether or not NULL-equal keys are allowed, so that ruling them out changes only the
    // queries that write one.
    const bool null_equal = rng.Percent(kNullEqualPercent) && allowed_.Has(Feature::kNullEqualKeys);
    const auto inner_filter = [&] {
      InnerColumn(c, *filtered);
      Symbol(filter_op);
      used_.Add(filter.features);
      Emit(filter.tokens);
    };
    Symbol("(");
    Keyword("SELECT");
    if (shape == 1) {
      Keyword("DISTINCT");
      InnerColumn(c, *c.inner_key);
    } else if (shape == 2 || shape == 7) {
      InnerColumn(c, *c.inner_key);
    } else if (shape == 3) {
      Keyword("COUNT");
      Symbol("(");
      Symbol("*");
      Symbol(")");
    } else {
      Symbol("*");
    }
    Keyword("FROM");
    used_.Add(Feature::kTableName);
    tokens_.push_back({.kind = Token::Kind::kIdentifier, .text = c.inner->name});
    Keyword("WHERE");
    if (filter_first) {
      inner_filter();
      Keyword("AND");
    }
    if (outer_first) {
      OuterColumn(c);
    } else {
      InnerColumn(c, *c.inner_key);
    }
    if (null_equal) {
      NotDistinctFrom();
    } else {
      Symbol("=");
    }
    if (outer_first) {
      InnerColumn(c, *c.inner_key);
    } else {
      OuterColumn(c);
    }
    if (filtered != nullptr && !filter_first) {
      Keyword("AND");
      inner_filter();
    }
    if (residual != nullptr) {
      used_.Add(Feature::kCompareColumns);
      Keyword("AND");
      if (residual_outer_first) {
        OuterValue(c, *residual->second);
        Symbol(residual_op);
        InnerColumn(c, *residual->first);
      } else {
        InnerColumn(c, *residual->first);
        Symbol(residual_op);
        OuterValue(c, *residual->second);
      }
    }
    if (shape == 2 || shape == 7) {
      Keyword("GROUP");
      Keyword("BY");
      InnerColumn(c, *c.inner_key);
    }
    if (shape == 2 || shape == 3) {
      Keyword("HAVING");
      Keyword("COUNT");
      Symbol("(");
      Symbol("*");
      Symbol(")");
      Symbol(shape == 2 ? ">" : "=");
      tokens_.push_back({.kind = Token::Kind::kLiteral, .text = shape == 2 ? "1" : "0"});
    }
    if (shape == 4 || shape == 5) {
      Keyword("LIMIT");
      tokens_.push_back({.kind = Token::Kind::kLiteral, .text = shape == 4 ? "0" : "1"});
    }
    if (shape == 1 || shape == 6 || shape == 7) {
      Keyword("OFFSET");
      tokens_.push_back({.kind = Token::Kind::kLiteral, .text = std::to_string(rng.Below(4))});
    }
    Symbol(")");
  }

  // A condition that holds SQ8a's marks over `scope`, every draw from `rng`, in one of these forms,
  // each drawn as often as the others the allowed features and `home`'s binding admit: the mark
  // alone, where `alone` admits it (a CASE WHEN's condition; a conjunct by itself would be a semi
  // or an anti join), `(mark OR o.x <op> k)` either way round, `(mark OR mark)`, and `NOT (mark AND
  // o.x <op> k)` or `NOT (mark OR o.x <op> k)` either way round. The first mark reads `home`, the
  // other branch a column of its binding (BranchComparison). Callers without `alone` allow
  // kBooleanExpressions, which `(mark OR mark)` needs alone.
  void ExistsCondition(Rng& rng, const std::vector<CorrelatedCandidate>& scope,
                       const CorrelatedCandidate& home, bool alone) {
    std::vector<ExistsForm> forms;
    if (alone) {
      forms.push_back(ExistsForm::kAlone);
    }
    if (allowed_.Has(Feature::kBooleanExpressions)) {
      forms.push_back(ExistsForm::kTwo);
      if (!BranchColumns(home).empty()) {
        forms.insert(forms.end(), {ExistsForm::kOr, ExistsForm::kNotAnd, ExistsForm::kNotOr});
      }
    }
    const ExistsForm form = forms[rng.Below(forms.size())];
    if (form == ExistsForm::kAlone) {
      ExistsMark(rng, scope, &home);
      return;
    }
    used_.Add(Feature::kBooleanExpressions);
    if (form == ExistsForm::kTwo) {
      Symbol("(");
      ExistsMark(rng, scope, &home);
      Keyword("OR");
      ExistsMark(rng, scope, nullptr);
      Symbol(")");
      return;
    }
    const bool mark_first = rng.Percent(50);
    if (form != ExistsForm::kOr) {
      Keyword("NOT");
    }
    Symbol("(");
    if (mark_first) {
      ExistsMark(rng, scope, &home);
    } else {
      BranchComparison(rng, home);
    }
    Keyword(form == ExistsForm::kNotAnd ? "AND" : "OR");
    if (mark_first) {
      BranchComparison(rng, home);
    } else {
      ExistsMark(rng, scope, &home);
    }
    Symbol(")");
  }

  // `o.x <op> k`, a column of `home`'s binding (BranchColumns, which the caller found one in)
  // against a literal of it, or `o.x IS NULL` where the literal's features are not allowed.
  void BranchComparison(Rng& rng, const CorrelatedCandidate& home) {
    const std::vector<const GenColumn*> columns = BranchColumns(home);
    const GenColumn& column = *columns[rng.Below(columns.size())];
    const Literal lit = MakeLiteral(rng, column);
    const std::string_view op = rng.Pick(kOps);
    OuterValue(home, column);
    if (!allowed_.Contains(lit.features)) {
      Keyword("IS");
      Keyword("NULL");
      return;
    }
    used_.Add(lit.features);
    Symbol(op);
    Emit(lit.tokens);
  }

  // One more conjunct of a filter (WHERE or an inner ON) over SQ8a's marks: one of
  // ExistsCondition's conditions but the mark alone, or `CASE WHEN <condition> THEN v ELSE w END =
  // v` (ExistsCase), whichever the allowed features admit (the caller's admit one).
  void ExistsFilter(Rng& rng, const std::vector<CorrelatedCandidate>& scope,
                    const CorrelatedCandidate& home) {
    if (MarkCases() && (!allowed_.Has(Feature::kBooleanExpressions) || rng.Percent(30))) {
      const bool strings = ExistsCase(rng, scope, home);
      Symbol("=");
      MarkValue(strings, rng.Percent(60));
      return;
    }
    ExistsCondition(rng, scope, home, /*alone=*/false);
  }

  // `CASE WHEN <condition> THEN v ELSE w END` over one of ExistsCondition's conditions, the mark
  // alone too: v and w 1 and 0, or now and then the strings 'y' and 'n', either way round. Returns
  // whether they are strings.
  bool ExistsCase(Rng& rng, const std::vector<CorrelatedCandidate>& scope,
                  const CorrelatedCandidate& home) {
    const bool strings = allowed_.Has(Feature::kStringLiteral) &&
                         (!allowed_.Has(Feature::kIntegerLiteral) || rng.Percent(30));
    const bool yes_first = rng.Percent(75);
    used_.Add(Feature::kCase);
    used_.Add(strings ? Feature::kStringLiteral : Feature::kIntegerLiteral);
    Keyword("CASE");
    Keyword("WHEN");
    ExistsCondition(rng, scope, home, /*alone=*/true);
    Keyword("THEN");
    MarkValue(strings, yes_first);
    Keyword("ELSE");
    MarkValue(strings, !yes_first);
    Keyword("END");
    return strings;
  }

  // A value of SQ8a's CASE: 1 or 0, or the string 'y' or 'n'.
  void MarkValue(bool strings, bool yes) {
    std::string text;
    if (strings) {
      text = yes ? "'y'" : "'n'";
    } else {
      text = yes ? "1" : "0";
    }
    tokens_.push_back({.kind = Token::Kind::kLiteral, .text = std::move(text)});
  }

  // `AGG([DISTINCT] CASE WHEN <condition> THEN o.x [ELSE 0] END)` over one of ExistsCondition's
  // conditions, the mark alone too: an aggregate's argument that reads a column of `home`'s binding
  // beside the marks, computed per row.
  void MarkCallText(Rng& rng, const MarkCall& call, const std::vector<CorrelatedCandidate>& scope,
                    const CorrelatedCandidate& home) {
    used_.Add(AggFeature(call.agg));
    used_.Add(Feature::kCase);
    Keyword(AggName(call.agg));
    Symbol("(");
    if (call.agg == Agg::kCountDistinct) {
      Keyword("DISTINCT");
    }
    Keyword("CASE");
    Keyword("WHEN");
    ExistsCondition(rng, scope, home, /*alone=*/true);
    Keyword("THEN");
    OuterValue(home, *call.column);
    if (call.otherwise) {
      used_.Add(Feature::kIntegerLiteral);
      Keyword("ELSE");
      ValueNumber(0);
    }
    Keyword("END");
    Symbol(")");
  }

  // A literal of the values of `call` over at most rows_ rows, for HAVING: a count's 0 to rows_
  // (CountLiteral), MIN's and MAX's their column's (ValuesOf), and a SUM's between 0 and its
  // column's bounds times the rows.
  Literal MarkCallLiteral(Rng& rng, const MarkCall& call) {
    switch (call.agg) {
      case Agg::kCountStar:
      case Agg::kCount:
      case Agg::kCountDistinct:
        return CountLiteral(rng, rows_);
      case Agg::kSum: {
        const auto [low, high] = IntegerBounds(*call.column);
        return MakeLiteral(rng, GenColumn{.name = {},
                                          .kind = ValueKind::kInteger,
                                          .min = ClampToBigint(std::min<Int128>(0, low * rows_)),
                                          .max = ClampToBigint(std::max<Int128>(0, high * rows_))});
      }
      case Agg::kAvg:
      case Agg::kMin:
      case Agg::kMax:
        break;
    }
    return MakeLiteral(rng, ValuesOf(rows_, call.agg, call.column));
  }

  // A mark over candidate `c` in one of four places of the block QueryFrom has just written,
  // recording `feature` (kInMark or kInForm), every draw from mark_rng_: one more WHERE conjunct;
  // one more select item, a projection's CASE, or in a block that aggregates a CASE over a GROUP
  // BY key or a COUNT of a CASE over a column; one more HAVING conjunct over a key or MIN or MAX of
  // a column; or one more ORDER BY item, a CASE. A place the block rules out is WHERE instead,
  // with no draw of its own.
  void PlaceMark(const MarkSlots& slots, Shape shape, const std::vector<const GenColumn*>& keys,
                 bool& ordered, const SubqueryCandidate& c, Feature feature) {
    Rng& rng = *mark_rng_;
    const bool booleans = allowed_.Has(Feature::kBooleanExpressions);
    const bool cases = allowed_.Has(Feature::kCase) && allowed_.Has(Feature::kIntegerLiteral);
    const bool aggregate = shape == Shape::kAggregates;
    // A key written again is the key only without grouping sets: DuckDB keeps two spellings of one
    // column as two grouping expressions there, each NULL in its own sets.
    const bool grouping_sets = used_.Has(Feature::kRollup) || used_.Has(Feature::kGroupingSets) ||
                               used_.Has(Feature::kCube);
    const bool key_probe =
        aggregate && !grouping_sets && std::ranges::find(keys, c.probe) != keys.end();
    const bool extremes = allowed_.Has(Feature::kMin) || allowed_.Has(Feature::kMax);
    // The block groups or aggregates already, so an aggregate written here keeps its row shape.
    const bool aggregated =
        aggregate && (aggregate_emitted_ || !keys.empty() || slots.constant_group || slots.having);
    const bool filter = booleans || cases;
    const bool item_ok =
        allowed_.Has(Feature::kMultipleItems) && cases &&
        (aggregate ? aggregated && (key_probe || allowed_.Has(Feature::kCountColumn))
                   : !slots.lone_star || allowed_.Has(Feature::kStarItems));
    const bool having_ok =
        aggregated && allowed_.Has(Feature::kHaving) && filter && (key_probe || extremes);
    const bool order_ok = !distinct_ && allowed_.Has(Feature::kOrderBy) && cases &&
                          (!aggregate || key_probe || (aggregated && extremes));
    enum class Place : std::uint8_t { kWhere, kItem, kHaving, kOrderBy };
    const uint64_t roll = rng.Below(100);
    Place place = Place::kOrderBy;
    if (roll < 40) {
      place = Place::kWhere;
    } else if (roll < 65) {
      place = Place::kItem;
    } else if (roll < 85) {
      place = Place::kHaving;
    }
    if ((place == Place::kItem && !item_ok) || (place == Place::kHaving && !having_ok) ||
        (place == Place::kOrderBy && !order_ok)) {
      place = Place::kWhere;
    }
    if (place == Place::kWhere && !(allowed_.Has(Feature::kWhere) && filter)) {
      return;
    }
    const std::size_t end = tokens_.size();
    used_.Add(feature);
    // The probe over the block's rows (a column), or over its groups (a key, or MIN or MAX of the
    // column) outside an aggregate's argument.
    const auto column = [&] { return Spell([&] { Column(*c.probe); }); };
    const auto over_groups = [&] {
      if (key_probe && (!extremes || rng.Percent(50))) {
        return column();
      }
      const Agg agg =
          !allowed_.Has(Feature::kMax) || (allowed_.Has(Feature::kMin) && rng.Percent(50))
              ? Agg::kMin
              : Agg::kMax;
      return Spell([&] {
        used_.Add(AggFeature(agg));
        Keyword(AggName(agg));
        Symbol("(");
        Column(*c.probe);
        Symbol(")");
      });
    };
    std::size_t at = end;
    switch (place) {
      case Place::kWhere:
        at = slots.where_end;
        used_.Add(Feature::kWhere);
        Keyword(slots.where_written ? "AND" : "WHERE");
        MarkFilter(c, column());
        break;
      case Place::kHaving:
        at = slots.having_end;
        used_.Add(Feature::kHaving);
        Keyword(slots.having ? "AND" : "HAVING");
        MarkFilter(c, over_groups());
        break;
      case Place::kItem:
        at = slots.select_end;
        used_.Add(Feature::kMultipleItems);
        if (slots.lone_star) {
          used_.Add(Feature::kStarItems);
        }
        Symbol(",");
        if (aggregate &&
            (!key_probe || (allowed_.Has(Feature::kCountColumn) && !rng.Percent(40)))) {
          // COUNT(CASE WHEN <condition> THEN probe END): the mark per row, inside an argument.
          const std::vector<Token> probe = column();
          used_.Add(Feature::kCountColumn);
          used_.Add(Feature::kCase);
          aggregate_emitted_ = true;
          Keyword("COUNT");
          Symbol("(");
          Keyword("CASE");
          Keyword("WHEN");
          MarkCondition(c, probe);
          Keyword("THEN");
          Emit(probe);
          Keyword("END");
          Symbol(")");
        } else {
          MarkCase(c, column());
        }
        break;
      case Place::kOrderBy:
        if (ordered) {
          Symbol(",");
        } else {
          used_.Add(Feature::kOrderBy);
          Keyword("ORDER");
          Keyword("BY");
          ordered = true;
        }
        MarkCase(c, aggregate ? over_groups() : column());
        if (rng.Percent(40)) {
          Keyword("DESC");
        }
        break;
    }
    std::rotate(tokens_.begin() + static_cast<std::ptrdiff_t>(at),
                tokens_.begin() + static_cast<std::ptrdiff_t>(end), tokens_.end());
  }

  // The tokens `write` appends, taken off the end again (its features stay recorded): a probe
  // spelled once and written as often as a mark needs it, alike each time.
  template <class Write>
  std::vector<Token> Spell(const Write& write) {
    const std::size_t first = tokens_.size();
    write();
    std::vector<Token> out(tokens_.begin() + static_cast<std::ptrdiff_t>(first), tokens_.end());
    tokens_.resize(first);
    return out;
  }

  void Emit(const std::vector<Token>& tokens) {
    tokens_.insert(tokens_.end(), tokens.begin(), tokens.end());
  }

  // A filter's conjunct over a mark (WHERE or HAVING): MarkOr's `(mark OR probe <op> literal)`,
  // NOT over it or over `probe NOT IN (set) AND probe <op> literal`, `CASE WHEN <condition> THEN 1
  // ELSE 0 END = n`, or the three-valued CASE compared with 0, 1 or 2, which tells a NULL mark from
  // FALSE. InMark's are never the bare IN nor NOTs over it alone, which are a semi or an anti join
  // (kInSubquery's forms, and SQ7b folds `NOT (probe NOT IN (set))` into a semi join); InForm's
  // may be the bare IN, and `NOT NOT (probe IN (set))` or `NOT (probe NOT IN (set))`.
  void MarkFilter(const SubqueryCandidate& c, const std::vector<Token>& probe) {
    const bool booleans = allowed_.Has(Feature::kBooleanExpressions);
    const bool cases = allowed_.Has(Feature::kCase) && allowed_.Has(Feature::kIntegerLiteral);
    const bool forms = in_form_.has_value();
    uint64_t form = mark_rng_->Below(forms ? 6 : 4);
    if ((form <= 1 && !booleans) || (form == 2 && !cases) || (form == 3 && !(cases && booleans)) ||
        (form == 5 && !booleans)) {
      form = booleans ? 1 : 2;
    }
    switch (form) {
      case 0:
        if (MarkOr(c, probe)) {
          return;
        }
        [[fallthrough]];
      case 1:
        used_.Add(Feature::kBooleanExpressions);
        Keyword("NOT");
        Symbol("(");
        if (mark_rng_->Percent(50) || !MarkOr(c, probe)) {
          MarkIn(c, probe, /*negated=*/true);
          // NOT (probe NOT IN (set)) alone folds into a semi join (SQ7b), InForm's form: InMark's
          // NOT stands over `probe NOT IN (set) AND probe <op> literal`, a mark.
          if (!in_form_.has_value()) {
            AndLiteral(c, probe);
          }
        }
        Symbol(")");
        return;
      case 2:
        used_.Add(Feature::kCase);
        used_.Add(Feature::kIntegerLiteral);
        Keyword("CASE");
        Keyword("WHEN");
        MarkCondition(c, probe);
        Keyword("THEN");
        ValueNumber(1);
        Keyword("ELSE");
        ValueNumber(0);
        Keyword("END");
        Symbol("=");
        ValueNumber(mark_rng_->Percent(60) ? 1 : 0);
        return;
      case 3:
        ThreeValued(c, probe, /*otherwise=*/2);
        Symbol("=");
        ValueNumber(static_cast<int64_t>(mark_rng_->Below(3)));
        return;
      case 4:  // InForm's bare IN or NOT IN: a semi or an anti join
        MarkIn(c, probe, /*negated=*/mark_rng_->Percent(35));
        return;
      default: {  // InForm's NOTs over an IN, which fold into a semi join
        used_.Add(Feature::kBooleanExpressions);
        const bool twice = mark_rng_->Percent(50);
        Keyword("NOT");
        if (twice) {
          Keyword("NOT");
        }
        Symbol("(");
        MarkIn(c, probe, /*negated=*/!twice);
        Symbol(")");
        return;
      }
    }
  }

  // A select item's or an ORDER BY item's CASE over a mark: `CASE WHEN <condition> THEN 1 ELSE 0
  // END` over one of MarkCondition's conditions, or the three-valued CASE, NULL or 2 where the
  // mark is NULL.
  void MarkCase(const SubqueryCandidate& c, const std::vector<Token>& probe) {
    if (allowed_.Has(Feature::kBooleanExpressions) && mark_rng_->Percent(35)) {
      ThreeValued(c, probe, mark_rng_->Percent(50) ? std::optional<int64_t>(2) : std::nullopt);
      return;
    }
    used_.Add(Feature::kCase);
    used_.Add(Feature::kIntegerLiteral);
    Keyword("CASE");
    Keyword("WHEN");
    MarkCondition(c, probe);
    Keyword("THEN");
    ValueNumber(1);
    Keyword("ELSE");
    ValueNumber(0);
    Keyword("END");
  }

  // `CASE WHEN <mark> THEN 1 WHEN NOT (<mark>) THEN 0 [ELSE otherwise] END`, the one mark written
  // twice alike: 1, 0 and NULL (or `otherwise`) tell TRUE, FALSE and NULL apart.
  void ThreeValued(const SubqueryCandidate& c, const std::vector<Token>& probe,
                   std::optional<int64_t> otherwise) {
    used_.Add(Feature::kCase);
    used_.Add(Feature::kIntegerLiteral);
    used_.Add(Feature::kBooleanExpressions);
    const std::vector<Token> mark = Spell([&] { Mark(c, probe); });
    Keyword("CASE");
    Keyword("WHEN");
    Emit(mark);
    Keyword("THEN");
    ValueNumber(1);
    Keyword("WHEN");
    Keyword("NOT");
    Symbol("(");
    Emit(mark);
    Symbol(")");
    Keyword("THEN");
    ValueNumber(0);
    if (otherwise.has_value()) {
      Keyword("ELSE");
      ValueNumber(*otherwise);
    }
    Keyword("END");
  }

  // A condition that holds a mark, for a CASE WHEN or under NOT: the mark alone, or MarkOr's.
  void MarkCondition(const SubqueryCandidate& c, const std::vector<Token>& probe) {
    if (!allowed_.Has(Feature::kBooleanExpressions) || mark_rng_->Percent(35) ||
        !MarkOr(c, probe)) {
      Mark(c, probe);
    }
  }

  // ` AND probe <op> literal` after a mark, nothing where the literal's features are not allowed.
  void AndLiteral(const SubqueryCandidate& c, const std::vector<Token>& probe) {
    const Literal lit = MakeLiteral(*mark_rng_, *c.probe);
    if (!allowed_.Contains(lit.features)) {
      return;
    }
    used_.Add(lit.features);
    Keyword("AND");
    Emit(probe);
    Symbol(mark_rng_->Pick(kOps));
    Emit(lit.tokens);
  }

  // `(mark OR probe <op> literal)` in either order. Returns false, having written nothing, where
  // the literal's features are not allowed.
  bool MarkOr(const SubqueryCandidate& c, const std::vector<Token>& probe) {
    const Literal lit = MakeLiteral(*mark_rng_, *c.probe);
    if (!allowed_.Has(Feature::kBooleanExpressions) || !allowed_.Contains(lit.features)) {
      return false;
    }
    used_.Add(Feature::kBooleanExpressions);
    used_.Add(lit.features);
    const auto literal = [&] {
      Emit(probe);
      Symbol(mark_rng_->Pick(kOps));
      Emit(lit.tokens);
    };
    Symbol("(");
    if (mark_rng_->Percent(50)) {
      Mark(c, probe);
      Keyword("OR");
      literal();
    } else {
      literal();
      Keyword("OR");
      Mark(c, probe);
    }
    Symbol(")");
    return true;
  }

  // `probe [NOT] IN (set)`.
  void Mark(const SubqueryCandidate& c, const std::vector<Token>& probe) {
    MarkIn(c, probe, /*negated=*/mark_rng_->Percent(35));
  }

  // `probe IN (set)`, or with `negated` `probe NOT IN (set)`. While InForm writes, its literal
  // stands for the probe, and where it drew the quantified forms IN is `= ANY` or `= SOME` and NOT
  // IN `<> ALL` or `!= ALL`.
  void MarkIn(const SubqueryCandidate& c, const std::vector<Token>& probe, bool negated) {
    if (in_form_.has_value() && in_form_->literal.has_value()) {
      used_.Add(in_form_->literal->features);
      Emit(in_form_->literal->tokens);
    } else {
      Emit(probe);
    }
    if (in_form_.has_value() && in_form_->quantified) {
      if (negated) {
        Symbol(mark_rng_->Percent(50) ? "<>" : "!=");
        Keyword("ALL");
      } else {
        Symbol("=");
        Keyword(mark_rng_->Percent(50) ? "ANY" : "SOME");
      }
    } else {
      if (negated) {
        Keyword("NOT");
      }
      Keyword("IN");
    }
    MarkSet(c);
  }

  // InForm's set operation: `(SELECT a FROM t [WHERE ...] <op> SELECT b FROM u [WHERE ...] [<op>
  // ...])`, two arms or now and then three, each one column of InFormDraw's arms from one named
  // table, unqualified, so it reads no enclosing block; an arm's WHERE keeps its values, its NULLs
  // or those that hold a literal comparison, and records no feature of its own (a literal records
  // its own). The operators are UNION ALL, UNION, INTERSECT [ALL] and EXCEPT [ALL], each recording
  // its feature as in the outer grammar (every compound kUnionAll); nothing orders or limits the
  // compound or an arm.
  void SetOperationSet(const std::vector<SubqueryCandidate>& arms) {
    Rng& rng = *mark_rng_;
    struct Op {
      std::string_view keyword;
      bool all = false;
      Feature feature = Feature::kUnionAll;
    };
    std::vector<Op> ops = {{.keyword = "UNION", .all = true, .feature = Feature::kUnionAll}};
    if (allowed_.Has(Feature::kUnion)) {
      ops.push_back({.keyword = "UNION", .all = false, .feature = Feature::kUnion});
    }
    for (const Op& op : {Op{.keyword = "INTERSECT", .all = false, .feature = Feature::kIntersect},
                         Op{.keyword = "EXCEPT", .all = false, .feature = Feature::kExcept}}) {
      if (allowed_.Has(op.feature)) {
        ops.push_back(op);
        if (allowed_.Has(Feature::kSetOpAll)) {
          ops.push_back({.keyword = op.keyword, .all = true, .feature = op.feature});
        }
      }
    }
    const std::size_t count = rng.Percent(25) ? 3 : 2;
    used_.Add(Feature::kUnionAll);
    Symbol("(");
    for (std::size_t i = 0; i < count; ++i) {
      if (i > 0) {
        const Op& op = rng.Pick(ops);
        used_.Add(op.feature);
        Keyword(op.keyword);
        if (op.all) {
          Keyword("ALL");
          if (op.feature != Feature::kUnionAll) {
            used_.Add(Feature::kSetOpAll);
          }
        }
      }
      const SubqueryCandidate& arm = arms[rng.Below(arms.size())];
      const GenColumn& column = *arm.column;
      Keyword("SELECT");
      ValueColumn(column);
      ValueFrom(*arm.inner);
      const uint64_t filter = rng.Below(6);
      if (filter == 2 || filter == 3) {
        Keyword("WHERE");
        ValueColumn(column);
        Keyword("IS");
        if (filter == 2) {
          Keyword("NOT");
        }
        Keyword("NULL");
      } else if (filter >= 4 && CanLiteral(column.kind)) {
        const Literal lit = MakeLiteral(rng, column);
        if (allowed_.Contains(lit.features)) {
          used_.Add(lit.features);
          Keyword("WHERE");
          ValueColumn(column);
          Symbol(rng.Pick(kOps));
          Emit(lit.tokens);
        }
      }
    }
    Symbol(")");
  }

  // The set of a mark, `(SELECT ... FROM inner ...)` over the candidate's column, of any row count
  // and any NULL make-up: the column (NULLs where the table has them, no row over the empty
  // promos), its values that are not NULL, its NULLs alone (or no row), the column where it holds
  // a literal comparison and NULL elsewhere (a CASE), the first rows in its order under NULLS
  // FIRST or LAST (LIMIT 0: no row; ties are equal values, so the set is one in any order),
  // DISTINCT or GROUP BY, and its NULLs with the values that hold a literal comparison. The block
  // names one table and reads one column of the probe's type family, unqualified; its WHERE, IS
  // [NOT] NULL, ORDER BY, NULLS FIRST or LAST, LIMIT, OFFSET, DISTINCT and GROUP BY record no
  // feature of their own (they are kInMark's or kInForm's). A shape the allowed features rule out
  // is the column. While InForm writes a set operation, SetOperationSet writes it instead.
  void MarkSet(const SubqueryCandidate& c) {
    if (in_form_.has_value() && !in_form_->arms.empty()) {
      SetOperationSet(in_form_->arms);
      return;
    }
    const GenColumn& column = *c.column;
    uint64_t shape = mark_rng_->Below(8);
    std::optional<Literal> lit;
    if (shape == 3 || shape == 7) {
      if (CanLiteral(column.kind)) {
        Literal l = MakeLiteral(*mark_rng_, column);
        if (allowed_.Contains(l.features)) {
          lit = std::move(l);
        }
      }
      if (!lit.has_value() || (shape == 3 && !allowed_.Has(Feature::kCase))) {
        shape = 0;
      }
    }
    const auto compare = [&] {
      used_.Add(lit->features);
      ValueColumn(column);
      Symbol(mark_rng_->Pick(kOps));
      Emit(lit->tokens);
    };
    Symbol("(");
    Keyword("SELECT");
    if (shape == 3) {
      used_.Add(Feature::kCase);
      Keyword("CASE");
      Keyword("WHEN");
      compare();
      Keyword("THEN");
      ValueColumn(column);
      Keyword("END");
    } else {
      if (shape == 5) {
        Keyword("DISTINCT");
      }
      ValueColumn(column);
    }
    ValueFrom(*c.inner);
    switch (shape) {
      case 1:
      case 2:
        Keyword("WHERE");
        ValueColumn(column);
        Keyword("IS");
        if (shape == 1) {
          Keyword("NOT");
        }
        Keyword("NULL");
        break;
      case 4: {
        static constexpr auto kLimits = std::to_array<int64_t>({0, 1, 3, 10});
        Keyword("ORDER");
        Keyword("BY");
        ValueColumn(column);
        if (mark_rng_->Percent(40)) {
          Keyword("DESC");
        }
        Keyword("NULLS");
        Keyword(mark_rng_->Percent(50) ? "FIRST" : "LAST");
        Keyword("LIMIT");
        ValueNumber(mark_rng_->Pick(kLimits));
        if (mark_rng_->Percent(25)) {
          Keyword("OFFSET");
          ValueNumber(2);
        }
        break;
      }
      case 6:
        Keyword("GROUP");
        Keyword("BY");
        ValueColumn(column);
        break;
      case 7:
        Keyword("WHERE");
        ValueColumn(column);
        Keyword("IS");
        Keyword("NULL");
        Keyword("OR");
        compare();
        break;
      default:
        break;
    }
    Symbol(")");
  }

  // The candidates of a value in a select item: those of a value inside a condition (pure: no
  // draw).
  [[nodiscard]] std::vector<SubqueryCandidate> ItemValueCandidates() const {
    if (!allowed_.Has(Feature::kItemValue)) {
      return {};
    }
    std::vector<SubqueryCandidate> out = SubqueryCandidates();
    std::erase_if(out, [](const SubqueryCandidate& c) { return c.column == nullptr; });
    return out;
  }

  void ConditionValueForm(const SubqueryCandidate& c) {
    used_.Add(form_feature_);
    const GenColumn& probe = *c.probe;
    const GenColumn& column = *c.column;
    // IN and BETWEEN compare all their values in one type in DuckDB: integers, strings or dates
    // only, so that no DOUBLE or DECIMAL mixes in (CheckInListTypes, CheckBetweenTypes).
    const bool one_type = column.kind == ValueKind::kInteger ||
                          column.kind == ValueKind::kVarchar || column.kind == ValueKind::kDate;
    const bool booleans = allowed_.Has(Feature::kBooleanExpressions);
    const bool cases = allowed_.Has(Feature::kCase) && allowed_.Has(Feature::kIntegerLiteral);
    switch (form_rng_->Below(9)) {
      case 0:
        if (booleans) {
          used_.Add(Feature::kBooleanExpressions);
          const bool value_first = form_rng_->Percent(50);
          Symbol("(");
          if (value_first) {
            ConditionComparison(c);
            Keyword("OR");
            LiteralComparison(c);
          } else {
            LiteralComparison(c);
            Keyword("OR");
            ConditionComparison(c);
          }
          Symbol(")");
          return;
        }
        break;
      case 1:
        if (booleans) {
          used_.Add(Feature::kBooleanExpressions);
          Keyword("NOT");
          Symbol("(");
          ConditionComparison(c);
          Symbol(")");
          return;
        }
        break;
      case 2:
        if (cases) {
          CaseOf([&] { ConditionComparison(c); });
          return;
        }
        break;
      case 3:
        // The value plus 1, which no value of the column reaches past its type's maximum, against a
        // probe that 1 below its minimum still holds, in case a constant moves across.
        if (column.kind == ValueKind::kInteger && probe.kind == ValueKind::kInteger &&
            column.data_max.has_value() && *column.data_max < column.max &&
            probe.data_min.has_value() && *probe.data_min > probe.min &&
            allowed_.Has(Feature::kArithmetic) && allowed_.Has(Feature::kIntegerLiteral)) {
          used_.Add(Feature::kArithmetic);
          used_.Add(Feature::kIntegerLiteral);
          Column(probe);
          Symbol(form_rng_->Pick(kOps));
          ValueBlock(c);
          Symbol("+");
          ValueNumber(1);
          return;
        }
        break;
      case 4:
        if (one_type && allowed_.Has(Feature::kIn)) {
          used_.Add(Feature::kIn);
          Column(probe);
          if (form_rng_->Percent(30)) {
            Keyword("NOT");
          }
          Keyword("IN");
          Symbol("(");
          ValueBlock(c);
          Symbol(",");
          ValueBlock(c);
          Symbol(")");
          return;
        }
        break;
      case 5:
        if (one_type && allowed_.Has(Feature::kBetween)) {
          used_.Add(Feature::kBetween);
          Column(probe);
          if (form_rng_->Percent(30)) {
            Keyword("NOT");
          }
          Keyword("BETWEEN");
          ValueBlock(c);
          Keyword("AND");
          ValueBlock(c);
          return;
        }
        break;
      case 6:
        ValueBlock(c);
        Symbol(form_rng_->Pick(kOps));
        ValueBlock(c);
        return;
      case 7:
        if (booleans) {
          used_.Add(Feature::kBooleanExpressions);
          Symbol("(");
          ConditionExists(c);
          Keyword("OR");
          LiteralComparison(c);
          Symbol(")");
          return;
        }
        break;
      default:
        if (cases) {
          CaseOf([&] { ConditionExists(c); });
          return;
        }
        break;
    }
    ConditionComparison(c);
  }

  // `probe <op> (value)`.
  void ConditionComparison(const SubqueryCandidate& c) {
    Column(*c.probe);
    Symbol(form_rng_->Pick(kOps));
    ValueBlock(c);
  }

  // `probe <op> literal` where the probe takes literals (WhereLeaf's columns), else a comparison
  // with the value.
  void LiteralComparison(const SubqueryCandidate& c) {
    if (std::ranges::find(comparable_, c.probe) == comparable_.end()) {
      ConditionComparison(c);
      return;
    }
    Literal lit = MakeLiteral(*form_rng_, *c.probe);
    used_.Add(lit.features);
    Column(*c.probe);
    Symbol(form_rng_->Pick(kOps));
    tokens_.insert(tokens_.end(), lit.tokens.begin(), lit.tokens.end());
  }

  // `[NOT] EXISTS (block)` over the candidate's inner table.
  void ConditionExists(const SubqueryCandidate& c) {
    if (form_rng_->Percent(kNotExistsPercent)) {
      Keyword("NOT");
    }
    Keyword("EXISTS");
    Symbol("(");
    ExistsBody(c);
    Symbol(")");
  }

  // `CASE WHEN <condition> THEN 1 ELSE 0 END = 1`.
  template <class Condition>
  void CaseOf(const Condition& condition) {
    used_.Add(Feature::kCase);
    used_.Add(Feature::kIntegerLiteral);
    Keyword("CASE");
    Keyword("WHEN");
    condition();
    Keyword("THEN");
    ValueNumber(1);
    Keyword("ELSE");
    ValueNumber(0);
    Keyword("END");
    Symbol("=");
    ValueNumber(1);
  }

  // One top-level conjunct holding an uncorrelated value (ADR 0041's SQ4a): `[NOT] EXISTS (block)`
  // over a block of any shape, `probe BETWEEN (value) AND (value)`, or `probe <op> (value)` and its
  // mirror. A value block returns at most one row whatever the data (ValueBody), so no generated
  // query meets the row error, and no block computes anything that can fail, so none meets an
  // error that the order of the joins could hide either (divergence D35).
  void ValueConjunct(const SubqueryCandidate& c) {
    used_.Add(Feature::kUncorrelatedValue);
    const uint64_t form = value_rng_.Below(10);
    if (form < 3) {
      if (value_rng_.Percent(kNotExistsPercent)) {
        Keyword("NOT");
      }
      Keyword("EXISTS");
      Symbol("(");
      ExistsBody(c);
      Symbol(")");
      return;
    }
    // A BETWEEN of integers, strings or dates: the three values then share DuckDB's common type
    // without a DOUBLE or a DECIMAL, which some type mixes of a BETWEEN refuse (exit code 4).
    const ValueKind kind = c.column->kind;
    if (form < 5 && allowed_.Has(Feature::kBetween) &&
        (kind == ValueKind::kInteger || kind == ValueKind::kVarchar || kind == ValueKind::kDate)) {
      used_.Add(Feature::kBetween);
      Column(*c.probe);
      Keyword("BETWEEN");
      ValueBlock(c);
      Keyword("AND");
      ValueBlock(c);
      return;
    }
    const std::string_view op = value_rng_.Pick(kOps);
    if (allowed_.Has(Feature::kLiteralFirst) && value_rng_.Percent(30)) {
      used_.Add(Feature::kLiteralFirst);
      ValueBlock(c);
      Symbol(Flip(op));
      Column(*c.probe);
      return;
    }
    Column(*c.probe);
    Symbol(op);
    ValueBlock(c);
  }

  void ValueBlock(const SubqueryCandidate& c) {
    Symbol("(");
    ValueBody(c);
    Symbol(")");
  }

  // The body of a value block over the candidate's inner table and column, of at most one row
  // whatever the data:
  //   - the first value of the column in either order, or the first of its groups, now and then
  //     after an OFFSET (past the end too);
  //   - LIMIT 0: no row;
  //   - MIN or MAX under a HAVING COUNT(*) that holds or not: one row or none;
  //   - an INTERSECT or EXCEPT, ALL or not, of two such aggregates without HAVING, one row each --
  //     never a UNION, whose rows add up.
  // Its ORDER BY, LIMIT, OFFSET, GROUP BY and HAVING record no feature of their own: they are
  // kUncorrelatedValue's. Its aggregates and its set operator record theirs, as in the outer
  // grammar (every compound kUnionAll). A shape that the allowed features rule out is the first
  // value instead, with no draw of its own.
  void ValueBody(const SubqueryCandidate& c) {
    const GenColumn& column = *c.column;
    uint64_t shape = BlockRng().Below(6);
    if ((shape == 4 && !(ValueAggregates() && allowed_.Has(Feature::kCountStar))) ||
        (shape == 5 && !(ValueAggregates() && allowed_.Has(Feature::kUnionAll) &&
                         (allowed_.Has(Feature::kIntersect) || allowed_.Has(Feature::kExcept))))) {
      shape = 0;
    }
    switch (shape) {
      case 0:
      case 1:
      case 2: {
        Keyword("SELECT");
        ValueColumn(column);
        ValueFrom(*c.inner);
        if (shape == 2) {
          Keyword("GROUP");
          Keyword("BY");
          ValueColumn(column);
        }
        Keyword("ORDER");
        Keyword("BY");
        ValueColumn(column);
        if (BlockRng().Percent(40)) {
          Keyword("DESC");
        }
        Keyword("LIMIT");
        ValueNumber(1);
        if (BlockRng().Percent(30)) {
          static constexpr auto kOffsets = std::to_array<int64_t>({1, 2});
          Keyword("OFFSET");
          ValueNumber(BlockRng().Percent(25) ? c.inner->rows : BlockRng().Pick(kOffsets));
        }
        return;
      }
      case 3:
        Keyword("SELECT");
        ValueColumn(column);
        ValueFrom(*c.inner);
        Keyword("LIMIT");
        ValueNumber(0);
        return;
      case 4:
        Keyword("SELECT");
        ValueAggregate(column);
        ValueFrom(*c.inner);
        Keyword("HAVING");
        CountStar();
        Symbol(">");
        // The table's row count, or one less: COUNT(*) passes for the second only.
        ValueNumber(std::max<int64_t>(c.inner->rows - 1, 0) + (BlockRng().Percent(50) ? 1 : 0));
        return;
      default: {
        const bool intersect = allowed_.Has(Feature::kIntersect) &&
                               (!allowed_.Has(Feature::kExcept) || BlockRng().Percent(50));
        used_.Add(Feature::kUnionAll);  // every compound records it
        used_.Add(intersect ? Feature::kIntersect : Feature::kExcept);
        Keyword("SELECT");
        ValueAggregate(column);
        ValueFrom(*c.inner);
        Keyword(intersect ? "INTERSECT" : "EXCEPT");
        if (allowed_.Has(Feature::kSetOpAll) && BlockRng().Percent(30)) {
          used_.Add(Feature::kSetOpAll);
          Keyword("ALL");
        }
        Keyword("SELECT");
        ValueAggregate(column);
        ValueFrom(*c.inner);
        return;
      }
    }
  }

  // The body of an EXISTS block over the candidate's inner table: a block of any shape and any row
  // count, since EXISTS reads only whether it has a row -- every row of the table, through a star
  // or the column, the groups a HAVING keeps, a UNION [ALL] or EXCEPT of the column with itself
  // (EXCEPT: never a row), or a value block. A shape that the allowed features rule out is the
  // column's rows instead, with no draw of its own.
  void ExistsBody(const SubqueryCandidate& c) {
    const GenColumn& column = *c.column;
    uint64_t shape = BlockRng().Below(7);
    if ((shape == 2 && !(InnerAggregateFits() && allowed_.Has(Feature::kCountStar))) ||
        (shape == 3 && !allowed_.Has(Feature::kUnionAll))) {
      shape = 1;
    }
    switch (shape) {
      case 0:
        // A star, checked against the table but never expanded: the block's select list is dropped
        // (it records no kStar, which would tell the outer select list's shape).
        Keyword("SELECT");
        Symbol("*");
        ValueFrom(*c.inner);
        return;
      case 1:
        Keyword("SELECT");
        ValueColumn(column);
        ValueFrom(*c.inner);
        return;
      case 2: {
        static constexpr auto kCounts = std::to_array<int64_t>({1, 2, 5});
        Keyword("SELECT");
        ValueColumn(column);
        ValueFrom(*c.inner);
        Keyword("GROUP");
        Keyword("BY");
        ValueColumn(column);
        Keyword("HAVING");
        CountStar();
        Symbol(">");
        ValueNumber(BlockRng().Pick(kCounts));
        return;
      }
      case 3: {
        used_.Add(Feature::kUnionAll);  // every compound records it
        Keyword("SELECT");
        ValueColumn(column);
        ValueFrom(*c.inner);
        const uint64_t op = BlockRng().Below(3);
        if (op == 1 && allowed_.Has(Feature::kUnion)) {
          used_.Add(Feature::kUnion);
          Keyword("UNION");
        } else if (op == 2 && allowed_.Has(Feature::kExcept)) {
          used_.Add(Feature::kExcept);
          Keyword("EXCEPT");
        } else {
          Keyword("UNION");
          Keyword("ALL");
        }
        Keyword("SELECT");
        ValueColumn(column);
        ValueFrom(*c.inner);
        return;
      }
      default:
        ValueBody(c);
        return;
    }
  }

  // Whether a value block may hold MIN or MAX: an inner aggregate must fit (InnerAggregateFits).
  [[nodiscard]] bool ValueAggregates() const {
    return InnerAggregateFits() && (allowed_.Has(Feature::kMin) || allowed_.Has(Feature::kMax));
  }

  // MIN or MAX of the inner column, whichever is allowed, drawn when both are.
  void ValueAggregate(const GenColumn& column) {
    const Agg agg =
        !allowed_.Has(Feature::kMax) || (allowed_.Has(Feature::kMin) && BlockRng().Percent(50))
            ? Agg::kMin
            : Agg::kMax;
    used_.Add(AggFeature(agg));
    Keyword(AggName(agg));
    Symbol("(");
    ValueColumn(column);
    Symbol(")");
  }

  // COUNT(*), an aggregate of the block it is in.
  void CountStar() {
    used_.Add(Feature::kCountStar);
    Keyword(AggName(Agg::kCountStar));
    Symbol("(");
    Symbol("*");
    Symbol(")");
  }

  // A column of a value block's table, unqualified: the block's only table is the first scope it
  // resolves in.
  void ValueColumn(const GenColumn& column) {
    used_.Add(TypeFeature(column.kind));
    tokens_.push_back({.kind = Token::Kind::kIdentifier, .text = column.name});
  }

  // `FROM table`, the table always named.
  void ValueFrom(const GenTable& table) {
    Keyword("FROM");
    used_.Add(Feature::kTableName);
    tokens_.push_back({.kind = Token::Kind::kIdentifier, .text = table.name});
  }

  // A count of LIMIT, OFFSET or HAVING COUNT(*), never negative.
  void ValueNumber(int64_t n) {
    tokens_.push_back({.kind = Token::Kind::kLiteral, .text = std::to_string(n)});
  }

  // The equalities of key pairs, joined by AND, each in a drawn order: never kCompareColumns, and
  // never under OR or NOT, so that they connect the join graph (ADR 0022). `null_equal`: each an IS
  // NOT DISTINCT FROM, a NULL-equal key (ADR 0037's OJ5b).
  void Keys(const std::vector<KeyPair>& keys, bool unkeyed = false, bool null_equal = false) {
    for (std::size_t i = 0; i < keys.size(); ++i) {
      if (i > 0) {
        Keyword("AND");
      }
      const bool flip = join_rng_.Percent(50);
      Column(flip ? *keys[i].right : *keys[i].left);
      // A keyless outer join's pairs compare otherwise (ADR 0040's OJ4c): the columns share a
      // kind, as keys do, so the comparison is DuckDB's too.
      if (unkeyed) {
        static constexpr std::array<std::string_view, 5> kInequalities = {"<", "<=", ">",
                                                                          ">=", "<>"};
        Symbol(keyless_rng_.Pick(kInequalities));
      } else if (null_equal) {
        NotDistinctFrom();
      } else {
        Symbol("=");
      }
      Column(flip ? *keys[i].left : *keys[i].right);
    }
  }

  // FROM's items: each one's connector, its table by name or path and its alias, and for a JOIN
  // its ON: its keys, and now and then (with kWhere allowed) a condition of WHERE's forms over the
  // columns of the items up to its own, the scope of an ON (ADR 0022 rule 10).
  // `WITH <name> AS ( ... )` for a binding whose block goes above the statement instead of in its
  // FROM. One binding at most nests, so the list never has a second entry.
  void EmitWith(const FromList& from) {
    for (const Binding& b : from.bindings) {
      if (b.inner.empty() || !b.as_cte) {
        continue;
      }
      used_.Add(Feature::kCommonTableExpr);
      Keyword("WITH");
      tokens_.push_back({.kind = Token::Kind::kIdentifier, .text = b.name});
      Keyword("AS");
      EmitNestedBlock(b);
      return;
    }
  }

  // `( SELECT <inner> AS <column> , ... FROM <table> )`: the block a nested binding reads, or its
  // copies joined by UNION ALL. In FROM its alias follows, written by EmitFrom like any other; in a
  // WITH list its name precedes it.
  void EmitNestedBlock(const Binding& b) {
    Symbol("(");
    for (std::size_t copy = 0; copy < b.copies; ++copy) {
      if (copy > 0) {
        // Every compound records kUnionAll, and each other operator among its operators its own.
        used_.Add(Feature::kUnionAll);
        switch (b.ops.empty() ? Binding::CopyOp::kUnionAll : b.ops[copy]) {
          case Binding::CopyOp::kUnionAll:
            Keyword("UNION");
            Keyword("ALL");
            break;
          case Binding::CopyOp::kUnion:
            used_.Add(Feature::kUnion);
            Keyword("UNION");
            break;
          case Binding::CopyOp::kIntersect:
            used_.Add(Feature::kIntersect);
            Keyword("INTERSECT");
            break;
          case Binding::CopyOp::kIntersectAll:
            used_.Add(Feature::kIntersect);
            used_.Add(Feature::kSetOpAll);
            Keyword("INTERSECT");
            Keyword("ALL");
            break;
          case Binding::CopyOp::kExcept:
            used_.Add(Feature::kExcept);
            Keyword("EXCEPT");
            break;
          case Binding::CopyOp::kExceptAll:
            used_.Add(Feature::kExcept);
            used_.Add(Feature::kSetOpAll);
            Keyword("EXCEPT");
            Keyword("ALL");
            break;
        }
      }
      if (copy == b.paren_first) {
        used_.Add(Feature::kSetOpParentheses);
        Symbol("(");
      }
      Keyword("SELECT");
      for (std::size_t i = 0; i < b.inner.size(); ++i) {
        if (i > 0) {
          Symbol(",");
        }
        tokens_.push_back({.kind = Token::Kind::kIdentifier, .text = b.inner[i]});
        used_.Add(TypeFeature(b.columns[i].kind));
      }
      // Nest() never nests a table read by path, so the block always names one.
      Keyword("FROM");
      used_.Add(Feature::kTableName);
      tokens_.push_back({.kind = Token::Kind::kIdentifier, .text = b.table->name});
      const std::optional<Binding::CopyCondition> drawn =
          b.conditions.empty() ? std::nullopt : b.conditions[copy];
      if (drawn.has_value()) {
        const Binding::CopyCondition& condition = *drawn;
        used_.Add(Feature::kIntegerLiteral);
        Keyword("WHERE");
        tokens_.push_back({.kind = Token::Kind::kIdentifier, .text = b.inner[condition.column]});
        Symbol(condition.less ? "<" : ">=");
        tokens_.push_back({.kind = Token::Kind::kLiteral, .text = std::to_string(condition.value)});
      }
      if (copy == b.paren_last) {
        Symbol(")");
      }
    }
    Symbol(")");
  }

  void EmitFrom(const FromList& from) {
    on_slots_.clear();
    if (from.crossed) {
      used_.Add(Feature::kCrossJoin);
    }
    for (std::size_t k = 0; k < from.bindings.size(); ++k) {
      const Binding& b = from.bindings[k];
      switch (b.connector) {
        case FromConnector::kFirst:
          break;
        case FromConnector::kComma:
          used_.Add(Feature::kCommaJoin);
          Symbol(",");
          break;
        case FromConnector::kCross:
          used_.Add(Feature::kCommaJoin);
          Keyword("CROSS");
          Keyword("JOIN");
          break;
        case FromConnector::kJoin:
          used_.Add(Feature::kJoinOn);
          if (b.inner_keyword) {
            Keyword("INNER");
          }
          Keyword("JOIN");
          break;
        case FromConnector::kLeft:
          // Not kJoinOn: a LEFT JOIN is its own feature, and a query that has only this ON must
          // not count as one an inner join could have written.
          used_.Add(Feature::kLeftJoin);
          Keyword("LEFT");
          if (b.outer_keyword) {
            Keyword("OUTER");
          }
          Keyword("JOIN");
          break;
        case FromConnector::kFull:
          used_.Add(Feature::kFullJoin);  // its own feature, as kLeftJoin is
          Keyword("FULL");
          if (b.outer_keyword) {
            Keyword("OUTER");
          }
          Keyword("JOIN");
          break;
      }
      if (!b.inner.empty() && !b.as_cte) {
        used_.Add(Feature::kDerivedTable);
        EmitNestedBlock(b);
      } else if (!b.inner.empty()) {
        used_.Add(Feature::kCommonTableExpr);
        tokens_.push_back({.kind = Token::Kind::kIdentifier, .text = b.name});
      } else if (b.by_path) {
        used_.Add(Feature::kTablePath);
        tokens_.push_back({.kind = Token::Kind::kLiteral, .text = SqlString(b.table->path)});
      } else {
        used_.Add(Feature::kTableName);
        tokens_.push_back({.kind = Token::Kind::kIdentifier, .text = b.table->name});
      }
      if (b.aliased) {
        used_.Add(Feature::kTableAlias);
        if (b.as_keyword) {
          Keyword("AS");
        }
        tokens_.push_back({.kind = Token::Kind::kIdentifier, .text = b.name});
      }
      if (!IsJoin(b.connector)) {
        continue;
      }
      Keyword("ON");
      if (b.unkeyed) {  // conditions of WHERE's forms, comparing columns, and no key
        used_.Add(Feature::kCrossJoin);
        used_.Add(Feature::kCompareColumns);
        used_.Add(Feature::kWhere);
      }
      Keys(b.on, b.unkeyed, from.null_equal);
      if (allowed_.Has(Feature::kWhere) && join_rng_.Percent(20)) {
        std::vector<const GenColumn*> all = comparable_;
        std::erase_if(comparable_, [&](const GenColumn* c) {
          const std::size_t p = PositionOf(*c);
          return p > k || p < b.on_scope_start;
        });
        if (!comparable_.empty()) {  // (WhereLeaf picks one)
          used_.Add(Feature::kWhere);
          Keyword("AND");
          Condition();
        }
        comparable_ = std::move(all);
      }
      if (b.connector == FromConnector::kJoin) {
        on_slots_.push_back(OnSlot{.item = k, .end = tokens_.size()});
      }
    }
  }

  // The largest value a column is known to hold, for deciding whether comparing it with a row
  // count can be true at all: its measured data range where LoadGenTables found one, else its
  // storage type's maximum (the hand-built table sets of the tests measure none).
  [[nodiscard]] static int64_t ProbeMax(const GenColumn& c) { return c.data_max.value_or(c.max); }

  // The uncorrelated subqueries this query could write (pure: no draw). A probe is a column of a
  // FROM binding that is not a nested block, since a nested binding projects a drawn subset of its
  // table's columns under its own names and no property test can resolve a probe inside one
  // (CheckJoin takes two FROM items at least, and Nest() only ever nests the single item of a
  // one-table query). Every probe reaches the outer scope by name alone, which is what keeps the
  // subquery uncorrelated: its block names one table and selects one of that table's own columns.
  // The correlated subqueries this query could write. Pure: it draws nothing.
  [[nodiscard]] std::vector<CorrelatedCandidate> CorrelatedCandidates() const {
    std::vector<CorrelatedCandidate> out;
    if (from_ == nullptr || !allowed_.Has(Feature::kCorrelatedExists) ||
        !allowed_.Has(Feature::kTableName) || !allowed_.Has(Feature::kQualifiedName)) {
      return out;  // the block names its table, and both ends of the key are qualified
    }
    for (const Binding& b : from_->bindings) {
      // A nested block's columns are its own, and a path binding's name in SQL is its path's, not
      // the one Binding::name holds for every FROM form, so neither can be qualified reliably.
      if (!b.inner.empty() || b.by_path) {
        continue;
      }
      for (const Edge& edge : edges_) {
        if (edge.child_columns.size() != 1) {
          continue;
        }
        for (const bool as_child : {true, false}) {
          const GenTable& own = tables_[as_child ? edge.child : edge.parent];
          const GenTable& other = tables_[as_child ? edge.parent : edge.child];
          const std::size_t mine = as_child ? edge.child_columns[0] : edge.parent_columns[0];
          const std::size_t theirs = as_child ? edge.parent_columns[0] : edge.child_columns[0];
          if (!SameName(own.name, b.table->name) || mine >= b.columns.size()) {
            continue;
          }
          // The inner table must not be named like the outer binding: it would shadow it, and the
          // subquery would silently be uncorrelated (the self-reference edges of the fixtures).
          if (SameName(other.name, b.name)) {
            continue;
          }
          const GenColumn& outer_key = b.columns[mine];
          const GenColumn& inner_key = other.columns[theirs];
          if (outer_key.kind != inner_key.kind || outer_key.kind == ValueKind::kDouble ||
              outer_key.via_override != inner_key.via_override) {
            continue;  // no DOUBLE key (ADR 0022), and both read the same way
          }
          // One SQL type on both ends, not merely one ValueKind: kInteger spans SMALLINT through
          // BIGINT, and for an integer column the storage range is the type. ADR 0023's Path 2
          // feeds an equivalence class only from an equality of two columns of ONE type, so a
          // widening pair writes an aggregate form U3 refuses -- which would be a diff failure
          // rather than an unsupported answer once U3 declares the feature.
          if (outer_key.kind == ValueKind::kInteger &&
              (outer_key.min != inner_key.min || outer_key.max != inner_key.max)) {
            continue;
          }
          if (outer_key.kind == ValueKind::kDecimal &&
              (outer_key.precision != inner_key.precision || outer_key.scale != inner_key.scale)) {
            continue;  // one DECIMAL type on both ends, not merely one ValueKind
          }
          const GenKeyStats& stats = as_child ? edge.child_stats : edge.parent_stats;
          // A join can pad this binding even when its base column has no NULL.
          const bool may_have_null = stats.non_null < own.rows || from_->bindings.size() > 1;
          const GenKeyStats& inner_stats = as_child ? edge.parent_stats : edge.child_stats;
          out.push_back(CorrelatedCandidate{
              .outer = &b,
              .outer_key = &outer_key,
              .inner_unique =
                  inner_stats.max_multiplicity <= 1 && other.rows - inner_stats.non_null <= 1,
              .binding_bound = SaturatingSum(stats.distinct, may_have_null ? 1 : 0),
              .inner = &other,
              .inner_key = &inner_key});
        }
      }
    }
    return out;
  }

  [[nodiscard]] std::vector<SubqueryCandidate> SubqueryCandidates() const {
    std::vector<SubqueryCandidate> out;
    if (from_ == nullptr || !allowed_.Has(Feature::kTableName)) {
      return out;  // the block always names its table
    }
    for (const Binding& b : from_->bindings) {
      if (!b.inner.empty()) {
        continue;  // a nested block's columns are its own, not its table's
      }
      for (const Edge& edge : edges_) {
        if (edge.child_columns.size() != 1) {
          continue;  // one output column, so one end of the edge
        }
        for (const bool as_child : {true, false}) {
          const GenTable& own = tables_[as_child ? edge.child : edge.parent];
          const GenTable& other = tables_[as_child ? edge.parent : edge.child];
          const std::size_t mine = as_child ? edge.child_columns[0] : edge.parent_columns[0];
          const std::size_t theirs = as_child ? edge.parent_columns[0] : edge.child_columns[0];
          const GenKeyStats& stats = as_child ? edge.parent_stats : edge.child_stats;
          if (!SameName(own.name, b.table->name) || mine >= b.columns.size()) {
            continue;
          }
          const GenColumn& probe = b.columns[mine];
          if (!CanLiteral(probe.kind) || probe.via_override != other.columns[theirs].via_override) {
            continue;
          }
          out.push_back(SubqueryCandidate{.probe = &probe,
                                          .inner = &other,
                                          .column = &other.columns[theirs],
                                          .non_null = stats.non_null});
          // COUNT(*) over the same pair: it reads no column of the inner table, so the edge is
          // needed only to have picked a probe at all, and the count must be a value the probe
          // can reach or the comparison is never true.
          if (probe.kind == ValueKind::kInteger && other.rows > 0 &&
              other.rows <= ProbeMax(probe)) {
            out.push_back(SubqueryCandidate{
                .probe = &probe, .inner = &other, .column = nullptr, .non_null = other.rows});
          }
        }
      }
    }
    return out;
  }

  // A condition over the table: WHERE's forms, or a compound of them.
  void Condition() {
    Compound([this] { WhereLeaf(); });
  }

  // column <op> literal (in either order, with arithmetic or strlen on the column now and then),
  // [NOT] LIKE or [NOT] IN over a column comparable_ holds.
  void WhereLeaf() {
    {
      const GenColumn& c = *rng_.Pick(comparable_);
      if (c.kind == ValueKind::kVarchar && allowed_.Has(Feature::kLike) && rng_.Percent(30)) {
        Column(c);
        Like(c);
        return;
      }
      if (allowed_.Has(Feature::kIn) && rng_.Percent(15)) {
        Column(c);
        In(c);
        return;
      }
      // A DECIMAL column against another column of numbers. Only DECIMAL columns draw here, so
      // the queries of other tables stay as they were.
      if (c.kind == ValueKind::kDecimal && allowed_.Has(Feature::kCompareColumns) &&
          rng_.Percent(15) && ColumnComparison(c)) {
        return;
      }
      // One draw picks the operator (roll % 7, as Pick did) and, with kBetween, now and then a
      // [NOT] BETWEEN instead of the plain comparison below (roll / 7), so that every seed keeps
      // generating the queries it did before kBetween, apart from those.
      const std::size_t op_roll = rng_.Below(kOps.size() * 10);
      const std::string_view op = kOps[op_roll % kOps.size()];
      const std::size_t between = op_roll / kOps.size();  // 1: BETWEEN, 2: NOT BETWEEN
      if (rng_.Percent(6) && TimestampComparison(c, op)) {
        return;
      }
      if (rng_.Percent(6) && allowed_.Has(Feature::kIntegerLiteral) &&
          Temporal(c, /*number=*/true)) {
        used_.Add(Feature::kIntegerLiteral);
        Symbol(op);
        tokens_.push_back({.kind = Token::Kind::kLiteral, .text = std::to_string(rng_.Below(60))});
        return;
      }
      if (c.kind == ValueKind::kVarchar && rng_.Percent(10) &&
          allowed_.Has(Feature::kIntegerLiteral) && StringFunction(c, true).has_value()) {
        used_.Add(Feature::kIntegerLiteral);
        Symbol(op);
        tokens_.push_back({.kind = Token::Kind::kLiteral, .text = std::to_string(rng_.Below(25))});
        return;
      }
      if (IsNumeric(c.kind) && rng_.Percent(15)) {
        if (const std::optional<bool> exact = Arithmetic(c)) {
          // An exact result takes the column's literals; a DOUBLE one those of a DOUBLE column.
          Literal lit = MakeLiteral(rng_, *exact ? c : GenColumn{.kind = ValueKind::kDouble});
          used_.Add(lit.features);
          Symbol(op);
          tokens_.insert(tokens_.end(), lit.tokens.begin(), lit.tokens.end());
          return;
        }
      }
      Literal lit = MakeLiteral(rng_, c);
      used_.Add(lit.features);
      const bool literal_first = allowed_.Has(Feature::kLiteralFirst) && rng_.Percent(20);
      if (allowed_.Has(Feature::kBetween) && (between == 1 || between == 2)) {
        Between(c, lit, /*negated=*/between == 2);
        return;
      }
      if (literal_first) {
        used_.Add(Feature::kLiteralFirst);
        tokens_.insert(tokens_.end(), lit.tokens.begin(), lit.tokens.end());
        Symbol(Flip(op));
        Column(c);
      } else {
        Column(c);
        Symbol(op);
        tokens_.insert(tokens_.end(), lit.tokens.begin(), lit.tokens.end());
      }
    }
  }

  // c <op> other (or other <op> c) for a DECIMAL column c and another column of numbers: a DOUBLE
  // one (compared in DOUBLE), or a DECIMAL or integer one whose common type with c has at most 38
  // digits, where DuckDB compares exactly as antb1 does; beyond them DuckDB fails on a value its
  // capped type cannot hold (divergence D13). Returns whether it wrote one.
  bool ColumnComparison(const GenColumn& c) {
    std::vector<const GenColumn*> others;
    for (const GenColumn* other : comparable_) {
      const bool number = other->kind == ValueKind::kDecimal ||
                          other->kind == ValueKind::kInteger || other->kind == ValueKind::kDouble;
      if (other != &c && number &&
          (other->kind == ValueKind::kDouble || CommonDigits(c, *other) <= kMaxDecimalDigits)) {
        others.push_back(other);
      }
    }
    if (others.empty()) {
      return false;
    }
    const GenColumn& other = *rng_.Pick(others);
    const std::string_view op = rng_.Pick(kOps);
    used_.Add(Feature::kCompareColumns);
    if (rng_.Percent(30)) {
      Column(other);
      Symbol(Flip(op));
      Column(c);
    } else {
      Column(c);
      Symbol(op);
      Column(other);
    }
    return true;
  }

  // c [NOT] BETWEEN lit AND high. The upper bound comes from the literal without another draw: an
  // integer plus 5, any other literal itself (a single-value range). Not plus 5 for a DECIMAL of
  // more than 36 digits: one more integer digit could leave DuckDB's 38-digit common type
  // (DecimalText).
  void Between(const GenColumn& c, const Literal& lit, bool negated) {
    used_.Add(Feature::kBetween);
    Column(c);
    if (negated) {
      Keyword("NOT");
    }
    Keyword("BETWEEN");
    tokens_.insert(tokens_.end(), lit.tokens.begin(), lit.tokens.end());
    Keyword("AND");
    std::vector<Token> high = lit.tokens;
    if (high.size() == 1 && high[0].kind == Token::Kind::kLiteral &&
        (c.kind != ValueKind::kDecimal || c.precision <= 36)) {
      const std::string& text = high[0].text;
      int64_t value = 0;
      const auto [end, error] = std::from_chars(text.data(), text.data() + text.size(), value);
      if (error == std::errc{} && end == text.data() + text.size() && value < 1'000'000'000) {
        high[0].text = std::to_string(value + 5);
      }
    }
    tokens_.insert(tokens_.end(), high.begin(), high.end());
  }

  // [NOT] LIKE 'pattern' after an operand with the values of `c`: a part of a sample value between
  // %s, a prefix or a suffix, with _ now and then, or an edge pattern. Only the ASCII bytes of
  // samples are used, so the SQL text stays valid UTF-8.
  void Like(const GenColumn& c) {
    used_.Add(Feature::kLike);
    std::string sample;
    if (!c.samples.empty()) {
      for (const char ch : rng_.Pick(c.samples)) {
        if (static_cast<unsigned char>(ch) >= 0x20 && static_cast<unsigned char>(ch) < 0x7F &&
            ch != '%' && ch != '_') {
          sample += ch;
        }
      }
    }
    std::string pattern;
    if (sample.empty() || rng_.Percent(15)) {
      static constexpr auto kEdges = std::to_array<std::string_view>(
          {"%", "", "_", "%_%", "%a%", "a%", "%e", "__%", "%\\%", "%\xC3\xA9%", "%.%", "%/%"});
      pattern = std::string(rng_.Pick(kEdges));
    } else {
      const std::size_t begin = rng_.Below(sample.size());
      const std::size_t length = 1 + rng_.Below(std::min<std::size_t>(6, sample.size() - begin));
      std::string part = sample.substr(begin, length);
      if (rng_.Percent(25)) {
        part[rng_.Below(part.size())] = '_';
      }
      switch (rng_.Below(4)) {
        case 0:
          pattern = "%" + part + "%";
          break;
        case 1:
          pattern = sample.substr(0, length) + "%";
          break;
        case 2:
          pattern = "%" + sample.substr(sample.size() - length);
          break;
        default:
          pattern = rng_.Percent(50) ? sample : "%" + part + "%" + part + "%";
          break;
      }
    }
    if (rng_.Percent(30)) {
      Keyword("NOT");
    }
    Keyword("LIKE");
    tokens_.push_back({.kind = Token::Kind::kLiteral, .text = SqlString(pattern)});
  }

  // [NOT] IN (1 to 4 literals of the type of `c`, as comparisons get them) after an operand.
  void In(const GenColumn& c) {
    used_.Add(Feature::kIn);
    if (rng_.Percent(30)) {
      Keyword("NOT");
    }
    Keyword("IN");
    Symbol("(");
    for (std::size_t n = 1 + rng_.Below(4), i = 0; i < n; ++i) {
      if (i > 0) {
        Symbol(",");
      }
      Literal lit = MakeLiteral(rng_, c);
      used_.Add(lit.features);
      tokens_.insert(tokens_.end(), lit.tokens.begin(), lit.tokens.end());
    }
    Symbol(")");
  }

  bool Limit(bool required) {
    if (!allowed_.Has(Feature::kLimit) || (!required && !rng_.Percent(20))) {
      return false;
    }
    static constexpr auto kSmall = std::to_array<int>({0, 1, 2, 5, 10});
    static constexpr auto kAny = std::to_array<int>({0, 1, 2, 3, 5, 10, 100, 1000, 100000});
    used_.Add(Feature::kLimit);
    Keyword("LIMIT");
    tokens_.push_back({.kind = Token::Kind::kLiteral,
                       .text = std::to_string(required ? rng_.Pick(kSmall) : rng_.Pick(kAny))});
    return true;
  }

  // An integer literal in the column's range, at its edges or just outside.
  static std::string IntegerText(Rng& rng, const GenColumn& c) {
    if (!c.samples.empty() && rng.Percent(50)) {
      return rng.Pick(c.samples);
    }
    const Int128 lo = c.min;
    const Int128 hi = c.max;
    if (rng.Percent(60)) {
      const std::array<Int128, 7> edges = {lo, hi, lo - 1, hi + 1, 0, 1, -1};
      return Int128ToString(rng.Pick(edges));
    }
    const auto span = static_cast<UInt128>(hi - lo) + 1U;
    return Int128ToString(lo + static_cast<Int128>(static_cast<UInt128>(rng.Next()) % span));
  }

  static std::string DoubleText(Rng& rng, const GenColumn& c) {
    static constexpr auto kEdges =
        std::to_array<std::string_view>({"0", "0.5", "-1.5", "1000000", "-0.25", "123456789.125"});
    if (!c.samples.empty() && rng.Percent(60)) {
      const std::string& s = rng.Pick(c.samples);
      if (ExactDecimalDouble(s)) {
        return s;
      }
    }
    return std::string(rng.Pick(kEdges));
  }

  // A literal for a DECIMAL(p,s) column: a sample value, the type's extremes, 0 and +-1, an
  // integer part, and, for p <= 36 only, one more integer digit (out of range) or one more fraction
  // digit (between two values). DuckDB compares in one DECIMAL of max(integer digits) + max(scale)
  // digits, capped at 38: within the cap it is exact, beyond it a column value fails the cast
  // (divergence D13). With p <= 36, two literals with a spare digit each stay within 38 digits
  // (an IN list shares one type), and an integer literal's type (INTEGER, BIGINT, HUGEINT) only
  // shortens the integer digits the cap leaves to 38 - s >= p - s.
  static std::string DecimalText(Rng& rng, const GenColumn& c) {
    const auto int_digits = static_cast<std::size_t>(c.precision - c.scale);
    const auto scale = static_cast<std::size_t>(c.scale);
    const bool spare = c.precision <= 36;
    const std::string fraction = scale > 0 ? "." + std::string(scale, '9') : "";
    const std::string max = (int_digits > 0 ? std::string(int_digits, '9') : "0") + fraction;
    const std::string sample = c.samples.empty() ? std::string("0") : rng.Pick(c.samples);
    std::vector<std::string> choices = {sample, sample, sample, max, "-" + max, "0"};
    if (int_digits > 0) {
      choices.emplace_back("1");
      choices.emplace_back("-1");
      choices.push_back(sample.substr(0, sample.find('.')));  // its integer part
    }
    if (spare) {
      const std::string outside = "1" + std::string(int_digits, '0');
      choices.push_back(outside);
      choices.push_back("-" + outside);
      choices.push_back(sample + (scale > 0 ? "5" : ".5"));
    }
    return rng.Pick(choices);
  }

  // A number with an exponent for a DECIMAL column: a sample value with e0 (DuckDB reads it as the
  // nearest double, as antb1 does), or an edge.
  static std::string ExponentText(Rng& rng, const GenColumn& c) {
    static constexpr auto kEdges =
        std::to_array<std::string_view>({"1e1", "2.5e0", "-1e-1", "1e28", "-1.5e2", "0e0"});
    if (!c.samples.empty() && rng.Percent(60)) {
      return rng.Pick(c.samples) + "e0";
    }
    return std::string(rng.Pick(kEdges));
  }

  Literal MakeLiteral(Rng& rng, const GenColumn& c) {
    Literal lit;
    auto single = [&lit](std::string text, Feature feature) {
      lit.tokens.push_back({.kind = Token::Kind::kLiteral, .text = std::move(text)});
      lit.features.Add(feature);
    };
    switch (c.kind) {
      case ValueKind::kInteger:
      case ValueKind::kDouble: {
        std::string text = c.kind == ValueKind::kInteger ? IntegerText(rng, c) : DoubleText(rng, c);
        const bool want_decimal = c.kind == ValueKind::kInteger &&
                                  allowed_.Has(Feature::kDecimalLiteral) &&
                                  (!allowed_.Has(Feature::kIntegerLiteral) || rng.Percent(20));
        if (want_decimal) {
          static constexpr auto kFractions = std::to_array<std::string_view>({".5", ".25", ".0"});
          text += rng.Pick(kFractions);
        }
        const bool decimal = text.contains('.');
        if (!allowed_.Has(decimal ? Feature::kDecimalLiteral : Feature::kIntegerLiteral)) {
          text = decimal ? "0" : "0.5";  // the other literal kind is allowed (CanLiteral)
        }
        if (text.starts_with('-') && !allowed_.Has(Feature::kNegativeLiteral)) {
          text = text.contains('.') ? "0.5" : "0";
        }
        if (text.starts_with('-')) {
          lit.features.Add(Feature::kNegativeLiteral);
        }
        const Feature kind =
            text.contains('.') ? Feature::kDecimalLiteral : Feature::kIntegerLiteral;
        single(std::move(text), kind);
        break;
      }
      case ValueKind::kDecimal: {
        // Now and then a number DuckDB types as DOUBLE, which both engines compare in DOUBLE
        // (ADR 0021 rule 11), so does the rest of an IN list with it. Only DECIMAL columns draw
        // here: an integer column compares such a number with the nearest doubles (divergence D7).
        if (allowed_.Has(Feature::kDecimalLiteral) && rng.Percent(10)) {
          std::string text = ExponentText(rng, c);
          if (text.starts_with('-') && !allowed_.Has(Feature::kNegativeLiteral)) {
            text.erase(0, 1);
          }
          if (text.starts_with('-')) {
            lit.features.Add(Feature::kNegativeLiteral);
          }
          single(std::move(text), Feature::kDecimalLiteral);
          break;
        }
        std::string text = DecimalText(rng, c);
        if (text.starts_with('-') && !allowed_.Has(Feature::kNegativeLiteral)) {
          text.erase(0, 1);
        }
        if (text.contains('.') && !allowed_.Has(Feature::kDecimalLiteral)) {
          text.resize(text.find('.'));  // the integer part (CanLiteral: integers are allowed)
        }
        if (text == "-0") {
          text = "0";
        }
        if (text.starts_with('-')) {
          lit.features.Add(Feature::kNegativeLiteral);
        }
        const Feature kind =
            text.contains('.') ? Feature::kDecimalLiteral : Feature::kIntegerLiteral;
        single(std::move(text), kind);
        break;
      }
      case ValueKind::kVarchar: {
        static constexpr auto kEdges =
            std::to_array<std::string_view>({"", "a", "zzzz", "~", "O'Brien", "alpha beta", "é"});
        const std::string text = !c.samples.empty() && rng.Percent(60)
                                     ? rng.Pick(c.samples)
                                     : std::string(rng.Pick(kEdges));
        single(SqlString(text), Feature::kStringLiteral);
        break;
      }
      case ValueKind::kDate: {
        static constexpr auto kEdges =
            std::to_array<std::string_view>({"2013-06-30", "2013-07-01", "2013-07-15", "2013-07-31",
                                             "2013-08-01", "1970-01-01", "2100-12-31"});
        const std::string text = !c.samples.empty() && rng.Percent(60)
                                     ? rng.Pick(c.samples)
                                     : std::string(rng.Pick(kEdges));
        // A typed date 70% of the time: the roll modulo 100 is the old Percent(70) roll, and the
        // rest picks the spelling (see the constants in SelectList).
        const bool typed = allowed_.Has(Feature::kDateLiteral) || allowed_.Has(Feature::kCastDate);
        const std::size_t roll =
            typed && allowed_.Has(Feature::kStringLiteral) ? rng.Below(400) : 0;
        if (typed && roll % 100 < 70) {
          lit.features.Add(TypedDate(lit.tokens, SqlString(text), roll / 100)
                               ? Feature::kCastDate
                               : Feature::kDateLiteral);
        } else {
          single(SqlString(text), Feature::kStringLiteral);
        }
        break;
      }
    }
    return lit;
  }

  void Keyword(std::string_view k) {
    tokens_.push_back({.kind = Token::Kind::kKeyword, .text = std::string(k)});
  }
  void Symbol(std::string_view s) {
    tokens_.push_back({.kind = Token::Kind::kSymbol, .text = std::string(s)});
  }
  // A column, over several bindings qualified by its binding's name where another binding has
  // the name too (or the generator cannot tell), and otherwise as the query's style draws it.
  void Column(const GenColumn& c) {
    used_.Add(TypeFeature(c.kind));
    if (from_ != nullptr && from_->bindings.size() > 1 && allowed_.Has(Feature::kQualifiedName) &&
        (MustQualify(c) || from_->qualify == 1 || (from_->qualify == 2 && join_rng_.Percent(50)))) {
      if (const std::size_t k = PositionOf(c); k < from_->bindings.size()) {
        used_.Add(Feature::kQualifiedName);
        tokens_.push_back({.kind = Token::Kind::kIdentifier, .text = from_->bindings[k].name});
        Symbol(".");
      }
    }
    tokens_.push_back({.kind = Token::Kind::kIdentifier, .text = c.name});
  }

  // Whether a reference to `c` needs a qualifier: another binding has its name, or a binding has
  // columns of names the generator does not know.
  [[nodiscard]] bool MustQualify(const GenColumn& c) const {
    return from_ != nullptr && from_->bindings.size() > 1 &&
           (from_->other_columns || std::ranges::contains(from_->shared, plan::AsciiLower(c.name)));
  }

  // The FROM position of the binding that `c` is a column of, or the number of bindings.
  [[nodiscard]] std::size_t PositionOf(const GenColumn& c) const {
    for (std::size_t k = 0; k < from_->bindings.size(); ++k) {
      if (std::ranges::any_of(from_->bindings[k].columns,
                              [&c](const GenColumn& column) { return &column == &c; })) {
        return k;
      }
    }
    return from_->bindings.size();
  }

  // toDateTime(c) <op> TIMESTAMP '...' for an integer column of seconds whose values times 1000
  // fit its type, the literal a second inside the column's data range and in years 0001 to 9999
  // (what a TIMESTAMP literal spells). Returns whether it wrote one.
  bool TimestampComparison(const GenColumn& c, std::string_view op) {
    // 0001-01-01 00:00:00: year 0 prints as 0001-01-01 (BC), which a literal does not spell.
    constexpr int64_t kFirst = -62'135'596'800;
    constexpr int64_t kLast = 253'402'300'799;  // 9999-12-31 23:59:59
    if (!allowed_.Has(Feature::kTimestamps) || c.kind != ValueKind::kInteger ||
        !c.data_min.has_value() || !c.data_max.has_value() || *c.data_max > c.max / 1000 ||
        *c.data_min < c.min / 1000) {
      return false;
    }
    const int64_t low = std::max(*c.data_min, kFirst);
    const int64_t high = std::min(*c.data_max, kLast);
    if (low > high) {
      return false;
    }
    const int64_t seconds =
        low + static_cast<int64_t>(rng_.Below(static_cast<uint64_t>(high - low) + 1));
    used_.Add(Feature::kTimestamps);
    Keyword("toDateTime");
    Symbol("(");
    Column(c);
    Symbol(")");
    Symbol(op);
    Keyword("TIMESTAMP");
    tokens_.push_back({.kind = Token::Kind::kLiteral,
                       .text = SqlString(CanonicalTimestamp(seconds * 1'000'000))});
    return true;
  }

  // toDateTime(c) of an integer column (seconds) whose values times 1000 fit its type (both
  // engines fail on the overflow), or a DATE column; as is (TIMESTAMP), under EXTRACT (BIGINT) or
  // under date_trunc (TIMESTAMP). `number`: only EXTRACT. Returns whether it wrote one.
  bool Temporal(const GenColumn& c, bool number) {
    if (!allowed_.Has(Feature::kTimestamps)) {
      return false;
    }
    const bool date = c.kind == ValueKind::kDate;
    const bool seconds = c.kind == ValueKind::kInteger && c.data_min.has_value() &&
                         c.data_max.has_value() && *c.data_max <= c.max / 1000 &&
                         *c.data_min >= c.min / 1000;
    if (!date && !seconds) {
      return false;
    }
    used_.Add(Feature::kTimestamps);
    const auto source = [&] {
      if (date) {
        Column(c);
        return;
      }
      Keyword("toDateTime");
      Symbol("(");
      Column(c);
      Symbol(")");
    };
    const bool trunc = !number && allowed_.Has(Feature::kStringLiteral) && rng_.Percent(40);
    if (number || (!trunc && (date || rng_.Percent(50)))) {
      // BIGINT fields only (epoch is a DOUBLE), in a few of DuckDB's spellings.
      static constexpr auto kFields = std::to_array<std::string_view>(
          {"year", "month", "day", "hour", "minute", "second", "quarter", "week", "isoyear", "dow",
           "isodow", "doy", "millisecond", "decade", "century", "millennium", "yrs", "mins"});
      Keyword("EXTRACT");
      Symbol("(");
      Keyword(rng_.Pick(kFields));
      Keyword("FROM");
      source();
      Symbol(")");
      return true;
    }
    if (trunc) {
      static constexpr auto kUnits = std::to_array<std::string_view>(
          {"year", "quarter", "month", "week", "day", "hour", "minute", "second", "millisecond",
           "decade", "century", "millennium", "isoyear", "dow", "epoch", "Hours"});
      used_.Add(Feature::kStringLiteral);
      Keyword("date_trunc");
      Symbol("(");
      tokens_.push_back({.kind = Token::Kind::kLiteral, .text = SqlString(rng_.Pick(kUnits))});
      Symbol(",");
      source();
      Symbol(")");
      return true;
    }
    source();
    return true;
  }

  // CASE WHEN <condition> THEN c [WHEN <condition> THEN c or a literal] [ELSE c or a literal] END
  // over a column: the values share c's kind (a literal of it, as DuckDB types CASE); a DECIMAL c
  // gets the values DecimalCase writes. `aggregated` and `summed` as for Arithmetic. Returns
  // whether the result is exact (not DOUBLE), or std::nullopt (nothing written).
  std::optional<bool> Case(const GenColumn& c, bool aggregated = false, bool summed = false) {
    if (!allowed_.Has(Feature::kCase) || comparable_.empty()) {
      return std::nullopt;
    }
    if (c.kind == ValueKind::kDecimal) {
      return DecimalCase(c, aggregated, summed);
    }
    used_.Add(Feature::kCase);
    const auto value = [&](bool column) {
      if (column || !CaseLiteral(c)) {
        Column(c);
      }
    };
    Keyword("CASE");
    const std::size_t branches = 1 + rng_.Below(2);
    for (std::size_t b = 0; b < branches; ++b) {
      Keyword("WHEN");
      Condition();
      Keyword("THEN");
      value(b == 0 || rng_.Percent(50));
    }
    if (rng_.Percent(70)) {
      Keyword("ELSE");
      value(rng_.Percent(30));
    }
    Keyword("END");
    return c.kind != ValueKind::kDouble;
  }

  // CASE over a DECIMAL column c (ADR 0021 rule 10): c as the first THEN value, and as the others c
  // or another DECIMAL or integer column, an integer literal or a short decimal literal, typed by
  // DuckDB's fold (CaseFold), which casts every value to the result. A value is dropped (c instead)
  // when its cast could fail (an integer's data range beyond the result's integer digits, which
  // both engines fail on), and `aggregated` (an aggregate's argument) when it changes c's scale,
  // since HAVING writes literals of that scale (ValuesOf), or, `summed`, when the sum over every
  // row could leave 38 digits (antb1 fails there, divergence D18).
  std::optional<bool> DecimalCase(const GenColumn& c, bool aggregated, bool summed) {
    used_.Add(Feature::kCase);
    const auto of_column = [](const GenColumn& col) {
      if (col.kind == ValueKind::kDecimal) {
        return CaseValue{.column = &col,
                         .width = col.precision,
                         .scale = col.scale,
                         .abs_max = col.abs_max.value_or(0)};
      }
      Int128 largest = 0;
      for (const std::optional<int64_t> bound : {col.data_min, col.data_max}) {
        if (bound.has_value()) {
          largest = std::max(largest, *bound < 0 ? -Int128{*bound} : Int128{*bound});
        }
      }
      return CaseValue{
          .column = &col, .width = DecimalShape(col).first, .integer = true, .abs_max = largest};
    };
    std::vector<CaseValue> columns;
    for (const GenColumn* other : comparable_) {
      if (other != &c &&
          (other->kind == ValueKind::kDecimal || other->kind == ValueKind::kInteger)) {
        columns.push_back(of_column(*other));
      }
    }
    std::vector<CaseValue> literals;
    if (allowed_.Has(Feature::kIntegerLiteral)) {
      for (const int64_t k : {0, 7, 100000}) {
        literals.push_back(CaseValue{
            .literal = std::to_string(k), .width = 10, .integer = true, .abs_max = Int128{k}});
      }
      if (allowed_.Has(Feature::kNegativeLiteral)) {
        literals.push_back(CaseValue{
            .literal = "1", .negative = true, .width = 10, .integer = true, .abs_max = 1});
      }
    }
    if (allowed_.Has(Feature::kDecimalLiteral)) {
      literals.push_back(CaseValue{.literal = "0.5", .width = 2, .scale = 1, .abs_max = 5});
      literals.push_back(CaseValue{.literal = "2.25", .width = 3, .scale = 2, .abs_max = 225});
      if (allowed_.Has(Feature::kNegativeLiteral)) {
        literals.push_back(
            CaseValue{.literal = "1.5", .negative = true, .width = 2, .scale = 1, .abs_max = 15});
      }
    }
    const CaseValue self = of_column(c);
    // c 30% of the time, else another column (60%) or a literal.
    const auto pick = [&] -> const CaseValue* {
      if (rng_.Percent(30)) {
        return &self;
      }
      if (!columns.empty() && (literals.empty() || rng_.Percent(60))) {
        return &rng_.Pick(columns);
      }
      return literals.empty() ? &self : &rng_.Pick(literals);
    };
    const std::size_t branches = 1 + rng_.Below(2);
    const CaseValue* then_value = branches == 2 ? pick() : &self;
    const bool has_else = rng_.Percent(70);
    const CaseValue* else_value = has_else ? pick() : &self;
    // Every value's cast fits the folded type (and its scale and sum, under an aggregate).
    const auto fits = [&] {
      std::vector<const CaseValue*> order;
      if (has_else) {
        order.push_back(else_value);
      }
      order.push_back(&self);
      if (branches == 2) {
        order.push_back(then_value);
      }
      const auto [width, scale] = CaseFold(order);
      if (aggregated && scale != c.scale) {
        return false;
      }
      return std::ranges::all_of(order, [&](const CaseValue* v) {
        const std::optional<Int128> largest = ScaledMax(*v, scale);
        return largest.has_value() && *largest <= MaxOfDigits(width) &&
               (!summed || *largest <= MaxOfDigits(38) / std::max<int64_t>(rows_, 1));
      });
    };
    if (!fits()) {
      then_value = &self;
    }
    if (!fits()) {
      else_value = &self;
    }
    const auto write = [&](const CaseValue& v) {
      if (v.column != nullptr) {
        Column(*v.column);
        return;
      }
      if (v.negative) {
        used_.Add(Feature::kNegativeLiteral);
        Symbol("-");
      }
      used_.Add(v.integer ? Feature::kIntegerLiteral : Feature::kDecimalLiteral);
      tokens_.push_back({.kind = Token::Kind::kLiteral, .text = v.literal});
    };
    Keyword("CASE");
    for (std::size_t b = 0; b < branches; ++b) {
      Keyword("WHEN");
      Condition();
      Keyword("THEN");
      write(b == 0 ? self : *then_value);
    }
    if (has_else) {
      Keyword("ELSE");
      write(*else_value);
    }
    Keyword("END");
    return true;
  }

  // A literal of the column's kind for a CASE value; false if none is allowed (nothing written).
  bool CaseLiteral(const GenColumn& c) {
    const auto emit = [&](std::string text, Feature feature) {
      if (!allowed_.Has(feature)) {
        return false;
      }
      used_.Add(feature);
      tokens_.push_back({.kind = Token::Kind::kLiteral, .text = std::move(text)});
      return true;
    };
    switch (c.kind) {
      case ValueKind::kInteger: {
        static constexpr auto kValues = std::to_array<std::string_view>({"0", "7", "100000"});
        if (rng_.Percent(20) && allowed_.Has(Feature::kNegativeLiteral) &&
            allowed_.Has(Feature::kIntegerLiteral)) {
          used_.Add(Feature::kNegativeLiteral);
          Symbol("-");
          return emit("1", Feature::kIntegerLiteral);
        }
        return emit(std::string(rng_.Pick(kValues)), Feature::kIntegerLiteral);
      }
      case ValueKind::kDouble:
        return rng_.Percent(50) ? emit("0.5", Feature::kDecimalLiteral)
                                : emit("2", Feature::kIntegerLiteral);
      case ValueKind::kVarchar:
        return emit(rng_.Percent(50) ? "''" : "'k'", Feature::kStringLiteral);
      case ValueKind::kDecimal:  // never: DecimalCase writes these
        return false;
      case ValueKind::kDate: {
        // As in MakeLiteral: the roll modulo 100 is the old Percent(50) roll.
        const std::size_t roll = rng_.Below(400);
        if (roll % 100 < 50 &&
            (allowed_.Has(Feature::kDateLiteral) || allowed_.Has(Feature::kCastDate))) {
          used_.Add(TypedDate(tokens_, "'2013-07-15'", roll / 100) ? Feature::kCastDate
                                                                   : Feature::kDateLiteral);
          return true;
        }
        return emit("'2013-07-16'", Feature::kStringLiteral);
      }
    }
    return false;
  }

  // strlen(c) (`length`: an exact BIGINT), or one of the VARCHAR-valued functions of a VARCHAR
  // column: regexp_replace(c, 'pattern', 'replacement'), or substring(c, start[, length]) when it
  // is allowed and the substring stream draws it. Returns the result's kind, or std::nullopt
  // (nothing written).
  std::optional<ValueKind> StringFunction(const GenColumn& c, bool length) {
    if (!allowed_.Has(Feature::kStringFunctions) || c.kind != ValueKind::kVarchar) {
      return std::nullopt;
    }
    // Its own stream decides, so a query that writes regexp_replace is the query this seed wrote
    // before substring existed.
    const bool substring = !length && allowed_.Has(Feature::kSubstring) &&
                           allowed_.Has(Feature::kIntegerLiteral) &&
                           substring_rng_.Percent(kSubstringPercent);
    if (!length && !substring && !allowed_.Has(Feature::kStringLiteral)) {
      return std::nullopt;
    }
    used_.Add(Feature::kStringFunctions);
    if (substring) {
      return Substring(c);
    }
    if (length) {
      Keyword("STRLEN");
      Symbol("(");
      Column(c);
      Symbol(")");
      return ValueKind::kInteger;
    }
    static constexpr auto kPatterns =
        std::to_array<std::string_view>({"a", "[0-9]+", "^(.)", "(.)$", "e.", "^([a-z]+)://([^/]*)",
                                         "\\s+", "e\\B", "(e)$|(e)", "\\b"});
    static constexpr auto kReplacements =
        std::to_array<std::string_view>({"", "X", "\\1", "<\\0>"});
    used_.Add(Feature::kStringLiteral);
    Keyword("REGEXP_REPLACE");
    Symbol("(");
    Column(c);
    Symbol(",");
    const std::string_view pattern = rng_.Pick(kPatterns);
    tokens_.push_back({.kind = Token::Kind::kLiteral, .text = SqlString(pattern)});
    Symbol(",");
    const std::string_view replacement = rng_.Pick(kReplacements);
    // The answer generator emits valid replacements; negative cases live in strings.slt.
    tokens_.push_back(
        {.kind = Token::Kind::kLiteral,
         .text = SqlString(replacement == "\\1" && !pattern.contains('(') ? "\\0" : replacement)});
    Symbol(")");
    return ValueKind::kVarchar;
  }

  // substring(c, start[, length]) of a VARCHAR column, in the comma form or in its SQL-standard
  // spelling (ADR 0023's S5). Every argument is a literal, so the window is the same for every
  // row: the start reaches from before the value to past its end and may count from the end, and
  // the length, when one is written, may be negative, which extends the window backwards. The
  // bounds stay small -- DuckDB fails a start or a length above 4294967295, which no query of the
  // workload writes -- and the result is VARCHAR either way.
  ValueKind Substring(const GenColumn& c) {
    used_.Add(Feature::kSubstring);
    used_.Add(Feature::kIntegerLiteral);
    const int64_t start = substring_rng_.Percent(25)
                              ? -static_cast<int64_t>(substring_rng_.Below(6)) - 1
                              : static_cast<int64_t>(substring_rng_.Below(8));
    const bool with_length = substring_rng_.Percent(75);
    const int64_t count = substring_rng_.Percent(20)
                              ? -static_cast<int64_t>(substring_rng_.Below(4)) - 1
                              : static_cast<int64_t>(substring_rng_.Below(6));
    if (start < 0) {
      used_.Add(Feature::kNegativeLiteral);
    }
    if (with_length && count < 0) {
      used_.Add(Feature::kNegativeLiteral);
    }
    // The standard spelling needs no FROM when it has a FOR, and the engines read both as the
    // comma form, so it writes the same query.
    const bool standard = substring_rng_.Percent(35);
    Keyword("SUBSTRING");
    Symbol("(");
    Column(c);
    const auto number = [&](int64_t v) {
      tokens_.push_back({.kind = Token::Kind::kLiteral, .text = std::to_string(v)});
    };
    if (standard) {
      Keyword("FROM");
      number(start);
      if (with_length) {
        Keyword("FOR");
        number(count);
      }
    } else {
      Symbol(",");
      number(start);
      if (with_length) {
        Symbol(",");
        number(count);
      }
    }
    Symbol(")");
    return ValueKind::kVarchar;
  }

  // A numeric column with a constant under an operator that both engines compute alike and
  // without an overflow (the column's data range decides): c + k, c - k, c * k, c / k (DOUBLE),
  // c // k, c % k, -c. `aggregated`: an aggregate's argument, where a DECIMAL keeps its scale (no
  // decimal literal), since HAVING writes literals of the column's scale (ValuesOf); `summed`: the
  // argument of a SUM or AVG, which gets no new inexact DOUBLE (a DECIMAL divided, an integer
  // divided by a decimal literal), as the sum's rounding follows the order of the additions.
  // `wide_modulo`: a plain select item, where a DECIMAL % beyond 38 digits (DOUBLE, -0 for a
  // negative multiple) may stand; never under an aggregate or in a condition. Returns whether the
  // result is exact (I values; / and DOUBLE give R), or std::nullopt when none fits (nothing
  // written).
  std::optional<bool> Arithmetic(const GenColumn& c, bool aggregated = false, bool summed = false,
                                 bool wide_modulo = false) {
    if (!allowed_.Has(Feature::kArithmetic)) {
      return std::nullopt;
    }
    struct Choice {
      std::string_view op;
      std::string literal;  // empty: the unary minus
      bool exact = true;
    };
    std::vector<Choice> choices;
    const bool integers = allowed_.Has(Feature::kIntegerLiteral);
    const bool decimals = allowed_.Has(Feature::kDecimalLiteral);
    if (c.kind == ValueKind::kDouble) {
      if (decimals) {
        choices.push_back({.op = "+", .literal = "1.5", .exact = false});
        choices.push_back({.op = "-", .literal = "0.25", .exact = false});
      }
      if (integers) {
        for (const std::string_view op : {"*", "/", "//", "%"}) {
          choices.push_back({.op = op, .literal = op == "%" ? "3" : "4", .exact = false});
        }
      }
      choices.push_back({.op = "-", .literal = "", .exact = false});
    } else if (c.kind == ValueKind::kInteger && integers) {
      for (const int64_t k : {2, 3, 7}) {
        choices.push_back({.op = "//", .literal = std::to_string(k), .exact = true});
        choices.push_back({.op = "%", .literal = std::to_string(k), .exact = true});
      }
      choices.push_back({.op = "/", .literal = "4", .exact = false});
      if (c.data_min.has_value() && c.data_max.has_value()) {
        for (const int64_t k : {1, 7, 100}) {
          if (*c.data_max <= c.max - k) {
            choices.push_back({.op = "+", .literal = std::to_string(k), .exact = true});
          }
          if (*c.data_min >= c.min + k) {
            choices.push_back({.op = "-", .literal = std::to_string(k), .exact = true});
          }
        }
        for (const int64_t k : {2, 3}) {
          if (*c.data_max <= c.max / k && *c.data_min >= c.min / k) {
            choices.push_back({.op = "*", .literal = std::to_string(k), .exact = true});
          }
        }
        if (c.min < 0 && *c.data_min > c.min) {  // not USMALLINT: DuckDB wraps its negation
          choices.push_back({.op = "-", .literal = "", .exact = true});
        }
      }
      if (decimals) {
        // DECIMAL(k+1, 1) or (k+2, 2) and wider than any integer value: never an overflow (ADR
        // 0021 rules 3 to 6); / and // are DOUBLE, % exact.
        choices.push_back({.op = "+", .literal = "1.5", .exact = true});
        choices.push_back({.op = "-", .literal = "0.25", .exact = true});
        choices.push_back({.op = "*", .literal = "1.5", .exact = true});
        choices.push_back({.op = "%", .literal = "2.5", .exact = true});
        if (!summed) {  // inexact doubles: a sum's rounding follows the order of the additions
          choices.push_back({.op = "/", .literal = "1.5", .exact = false});
          choices.push_back({.op = "//", .literal = "2.5", .exact = false});
        }
      }
    } else if (c.kind == ValueKind::kDecimal && (integers || decimals)) {
      // DuckDB's type of c <op> k with an INTEGER k (DECIMAL(10,0)) or a decimal literal k
      // (DECIMAL(digits, fraction digits)), and whether every value, and its sum over every row
      // (the argument of a SUM), stays inside it (ADR 0021 rules 3 to 7).
      const Int128 bound = c.abs_max.value_or(0);
      const auto power = [](int n) { return MaxOfDigits(n) + 1; };
      const auto fits = [&](bool multiply, const LiteralOperand& k) {
        int width = 0;
        Int128 largest = 0;
        if (multiply) {
          if (c.scale + k.scale > 38) {
            return false;  // a bind error in both engines
          }
          width = c.precision + k.width;
          if (width > 18 && c.precision <= 18 && k.width <= 18 && c.scale + k.scale < 18) {
            width = 18;
          }
          if (__builtin_mul_overflow(bound, k.unscaled, &largest)) {
            return false;
          }
        } else {
          const int scale = std::max(c.scale, k.scale);
          width = std::max(c.precision - c.scale, k.width - k.scale) + scale + 1;
          if (width > 18 && c.precision <= 18 && k.width <= 18) {
            width = 18;
          }
          Int128 scaled_bound = 0;
          Int128 scaled_k = 0;
          if (__builtin_mul_overflow(bound, power(scale - c.scale), &scaled_bound) ||
              __builtin_mul_overflow(k.unscaled, power(scale - k.scale), &scaled_k) ||
              __builtin_add_overflow(scaled_bound, scaled_k, &largest)) {
            return false;
          }
        }
        width = std::min(width, 38);
        return largest <= MaxOfDigits(width) &&
               largest <= MaxOfDigits(38) / std::max<int64_t>(rows_, 1);
      };
      // % computes in the common type, which is DOUBLE beyond 38 digits.
      const auto modulo_fits = [&](const LiteralOperand& k) {
        return std::max(c.precision - c.scale, k.width - k.scale) + std::max(c.scale, k.scale) <=
               38;
      };
      std::vector<LiteralOperand> addends;
      std::vector<LiteralOperand> factors;
      std::vector<LiteralOperand> divisors;
      if (integers) {
        for (const int64_t k : {1, 7, 100}) {
          addends.push_back(LiteralOperand::Integer(k));
        }
        for (const int64_t k : {2, 3}) {
          factors.push_back(LiteralOperand::Integer(k));
        }
        for (const int64_t k : {3, 7}) {
          divisors.push_back(LiteralOperand::Integer(k));
        }
      }
      if (decimals && !aggregated) {
        addends.push_back({.text = "0.5", .width = 2, .scale = 1, .unscaled = 5});
        addends.push_back({.text = "0.25", .width = 3, .scale = 2, .unscaled = 25});
        factors.push_back({.text = "1.5", .width = 2, .scale = 1, .unscaled = 15});
        divisors.push_back({.text = "2.5", .width = 2, .scale = 1, .unscaled = 25});
      }
      for (const LiteralOperand& k : addends) {
        if (fits(false, k)) {
          choices.push_back({.op = "+", .literal = k.text, .exact = true});
          choices.push_back({.op = "-", .literal = k.text, .exact = true});
        }
      }
      for (const LiteralOperand& k : factors) {
        if (fits(true, k)) {
          choices.push_back({.op = "*", .literal = k.text, .exact = true});
        }
      }
      for (const LiteralOperand& k : divisors) {
        // / and // are DOUBLE (rule 8), % exact in DECIMAL (rule 9). The doubles are inexact, so
        // not under SUM or AVG, whose rounding follows the order of the additions.
        if (!summed) {
          choices.push_back({.op = "/", .literal = k.text, .exact = false});
          choices.push_back({.op = "//", .literal = k.text, .exact = false});
        }
        if (modulo_fits(k)) {
          choices.push_back({.op = "%", .literal = k.text, .exact = true});
        } else if (wide_modulo) {
          choices.push_back({.op = "%", .literal = k.text, .exact = false});
        }
      }
      choices.push_back({.op = "-", .literal = "", .exact = true});  // the type is kept
    }
    if (choices.empty()) {
      return std::nullopt;
    }
    const Choice& pick = rng_.Pick(choices);
    used_.Add(Feature::kArithmetic);
    if (pick.literal.empty()) {
      Symbol("-");
      Column(c);
      return pick.exact;
    }
    Column(c);
    Symbol(pick.op);
    used_.Add(pick.literal.contains('.') ? Feature::kDecimalLiteral : Feature::kIntegerLiteral);
    tokens_.push_back({.kind = Token::Kind::kLiteral, .text = pick.literal});
    return pick.exact;
  }

  std::string RandomCase(std::string_view text, bool all_lower) {
    std::string out(text);
    for (char& ch : out) {
      const bool lower = all_lower || rng_.Percent(50);
      if (ch >= 'A' && ch <= 'Z' && lower) {
        ch = static_cast<char>(ch - 'A' + 'a');
      } else if (ch >= 'a' && ch <= 'z' && !lower) {
        ch = static_cast<char>(ch - 'a' + 'A');
      }
    }
    return out;
  }

  // Joins the tokens, applying the lexical variants that `allowed` permits.
  std::string Render() {
    const bool keyword_case = allowed_.Has(Feature::kKeywordCase) && rng_.Percent(25);
    const bool identifier_case = allowed_.Has(Feature::kIdentifierCase) && rng_.Percent(20);
    const bool quoted = allowed_.Has(Feature::kQuotedIdentifier) && rng_.Percent(15);
    const bool layout = allowed_.Has(Feature::kLayout) && rng_.Percent(15);
    static constexpr auto kSpaced =
        std::to_array<std::string_view>({" ", "  ", "\n", "\t", "\n  ", " /* c */ ", " -- c\n"});
    static constexpr auto kTight = std::to_array<std::string_view>({"", " ", "\n"});
    std::string sql;
    for (std::size_t i = 0; i < tokens_.size(); ++i) {
      const Token& tok = tokens_[i];
      if (i > 0) {
        const bool spaced = tok.text != "(" && tok.text != ")" && tok.text != "," &&
                            tok.text != ";" && tok.text != "::" && tok.text != "." &&
                            tokens_[i - 1].text != "(" && tokens_[i - 1].text != "::" &&
                            tokens_[i - 1].text != ".";
        std::string_view gap = spaced ? " " : "";
        if (layout) {
          gap = spaced ? rng_.Pick(kSpaced) : rng_.Pick(kTight);
          if (gap != (spaced ? " " : "")) {
            used_.Add(Feature::kLayout);
          }
        }
        sql += gap;
      }
      std::string text = tok.text;
      if (tok.kind == Token::Kind::kKeyword && keyword_case) {
        text = RandomCase(text, rng_.Percent(50));
        if (text != tok.text) {
          used_.Add(Feature::kKeywordCase);
        }
      } else if (tok.kind == Token::Kind::kIdentifier) {
        if (identifier_case) {
          text = RandomCase(text, rng_.Percent(30));
          if (text != tok.text) {
            used_.Add(Feature::kIdentifierCase);
          }
        }
        if (quoted && rng_.Percent(60)) {
          text = QuoteIdentifier(text);
          used_.Add(Feature::kQuotedIdentifier);
        }
      }
      sql += text;
    }
    return sql;
  }

  const std::vector<GenTable>& tables_;
  Rng& rng_;
  Rng& join_rng_;                  // the draws that only a join needs
  Rng& block_rng_;                 // the draws that only a nested block needs
  Rng& left_rng_;                  // the draws that only a left join needs
  Rng& sub_rng_;                   // the draws that only an uncorrelated subquery needs
  Rng& substring_rng_;             // the draws that only substring needs
  Rng& corr_rng_;                  // the draws that only a correlated subquery needs
  Rng& union_rng_;                 // the draws that only a compound needs
  Rng& star_rng_;                  // the draws that only a star item or a qualified star needs
  Rng& variance_rng_;              // the draws that only the variance family needs
  Rng& distinct_rng_;              // the draws that only SELECT DISTINCT needs
  Rng& rollup_rng_;                // the draws that only grouping sets need
  Rng& setop_rng_;                 // the draws that only a set operation's form needs
  Rng& operator_rng_;              // the draws that only a set operator other than UNION ALL needs
  Rng& full_rng_;                  // the draws that only a FULL JOIN needs
  Rng& cross_rng_;                 // the draws that only a cross product needs
  Rng& keyless_rng_;               // the draws that only a keyless LEFT or FULL JOIN needs
  Rng& null_equal_rng_;            // the draws that only a NULL-equal key needs
  Rng& value_rng_;                 // the draws that only an uncorrelated value needs
  Rng& condition_value_rng_;       // the draws that only a value inside a condition needs
  Rng& having_value_rng_;          // the draws that only a value inside a HAVING condition needs
  Rng& item_value_rng_;            // the draws that only a value in a select item needs
  Rng& group_value_rng_;           // the draws that only a value in a block that aggregates needs
  Rng& in_mark_rng_;               // the draws that only an IN or NOT IN inside a condition needs
  Rng& in_form_rng_;               // the draws that only SQ7b's IN forms need
  Rng& empty_value_rng_;           // the draws that only SQ6's empty values need
  Rng& condition_correlated_rng_;  // the draws that only SQ5a's correlated values need
  Rng& item_correlated_rng_;       // the draws that only SQ5b's correlated values need
  Rng& exists_mark_rng_;           // the draws that only SQ8a's correlated EXISTS marks need
  Rng& domain_rng_;                // SQ9's additional keyed aggregate comparison
  Rng& keyless_domain_rng_;        // SQ9's inequality-only aggregate
  Rng& computed_key_rng_;          // SQ10's computed scalar keys
  // The stream of the mark being written: in_mark_rng_ or in_form_rng_ (PlaceMark).
  Rng* mark_rng_ = nullptr;
  // What InForm drew for the mark being written; std::nullopt while InMark writes one.
  std::optional<InFormDraw> in_form_;
  // The stream and the feature of the value form being written (ConditionValue, HavingValue,
  // ItemValue).
  Rng* form_rng_ = nullptr;
  Feature form_feature_ = Feature::kConditionValue;
  // While ConditionValue writes, the stream its value and EXISTS blocks draw from (BlockRng).
  Rng* block_draws_ = nullptr;
  // The stream a value block's or an EXISTS block's shape draws from: an uncorrelated value's own,
  // or that of a value inside a condition while one is written.
  Rng& BlockRng() { return block_draws_ != nullptr ? *block_draws_ : value_rng_; }
  bool distinct_ = false;        // the outer block is SELECT DISTINCT
  bool distinct_items_ = false;  // writing a SELECT DISTINCT's select list
  FeatureSet allowed_;
  std::vector<Edge> edges_;         // the refs joins can follow
  const FromList* from_ = nullptr;  // the FROM list of the query being written (TryFrom)
  std::vector<Token> tokens_;
  FeatureSet used_;
  std::vector<const GenColumn*> comparable_;  // the query's columns WHERE can compare
  int64_t rows_ = 0;                          // at least the rows the query reads
  bool arg_retyped_ =
      false;  // the last Aggregate() wrapped its column in a string or time function
  std::vector<std::string> order_aliases_;  // select aliases of items with I or T values
  struct AggregateAlias {
    std::string alias;
    std::pair<Agg, const GenColumn*> call;
  };
  std::vector<AggregateAlias> aggregate_aliases_;  // those of them that name aggregates
  std::vector<std::size_t> order_positions_;  // positions of items with I or T values (keys too)
  std::vector<std::pair<const GenColumn*, std::size_t>> key_positions_;  // selected GROUP BY keys
  std::vector<std::size_t> constant_positions_;  // positions of constant items
  bool aggregate_emitted_ = false;  // the select list has an aggregate (constants alone: rows)
  bool starred_ = false;            // the select list has a star: positions stop there
  // The items of the select list, a star counted as one (a position past a star is unknown).
  std::size_t select_items_ = 0;
  // The inner JOINs of the FROM list EmitFrom wrote last, in FROM order: where SQ8a's mark may
  // join one more conjunct of an ON (CorrelatedExistsMark).
  std::vector<OnSlot> on_slots_;
};

}  // namespace

int64_t JoinRowBound(const GenKeyStats& a, const GenKeyStats& b) {
  // Each row of one side meets at most the other side's largest multiplicity of rows, and each
  // key both sides have gives at most the product of the two.
  return std::min(
      {SaturatingProduct(a.non_null, b.max_multiplicity),
       SaturatingProduct(b.non_null, a.max_multiplicity),
       SaturatingProduct(SaturatingProduct(std::min(a.distinct, b.distinct), a.max_multiplicity),
                         b.max_multiplicity)});
}

int64_t FullJoinRowBound(int64_t matched, int64_t left_rows, int64_t right_multiplicity,
                         int64_t right_rows) {
  // The rows of the LEFT JOIN, and at most one padded row per right row.
  return SaturatingSum(LeftJoinRowBound(matched, left_rows, right_multiplicity), right_rows);
}

int64_t LeftJoinRowBound(int64_t matched, int64_t left_rows, int64_t right_multiplicity) {
  // A LEFT JOIN emits, per left row q, max(1, matches(q)) rows. Summed over the left rows,
  // max(1, c) <= 1 + c gives the first bound and max(1, c) <= max(1, right_multiplicity) the
  // second, since no left row meets more rows than the right input's largest multiplicity.
  return std::min(SaturatingSum(left_rows, matched),
                  SaturatingProduct(left_rows, std::max<int64_t>(1, right_multiplicity)));
}

std::expected<std::vector<GenTable>, std::string> LoadGenTables(
    const std::vector<TableDef>& tables) {
  // The keys each table collects: the columns of its refs to tables of this call, and the columns
  // that refs of such tables reference in it, each column list once.
  std::vector<std::vector<std::vector<std::string>>> needs(tables.size());
  const auto need = [&needs](std::size_t table, const std::vector<std::string>& columns) {
    auto& lists = needs[table];
    const auto same = [&columns](const std::vector<std::string>& list) {
      return std::ranges::equal(list, columns, SameName);
    };
    if (const auto it = std::ranges::find_if(lists, same); it != lists.end()) {
      return static_cast<std::size_t>(it - lists.begin());
    }
    lists.push_back(columns);
    return lists.size() - 1;
  };
  struct RefSite {
    std::size_t table = 0;    // the table whose ref it is
    std::size_t ref = 0;      // index in its TableDef::refs
    std::size_t key = 0;      // need of `table`
    std::size_t target = 0;   // the referenced table
    std::size_t ref_key = 0;  // need of `target`
  };
  std::vector<RefSite> sites;
  for (std::size_t i = 0; i < tables.size(); ++i) {
    for (std::size_t r = 0; r < tables[i].refs.size(); ++r) {
      const ForeignKey& ref = tables[i].refs[r];
      const auto target = std::ranges::find_if(
          tables, [&ref](const TableDef& def) { return SameName(def.name, ref.table); });
      if (target == tables.end()) {
        continue;  // a table this call does not load
      }
      const auto j = static_cast<std::size_t>(target - tables.begin());
      const std::size_t key = need(i, ref.columns);
      sites.push_back(RefSite{
          .table = i, .ref = r, .key = key, .target = j, .ref_key = need(j, ref.ref_columns)});
    }
  }
  // Per table and need: the key's statistics, none when a column is no GenColumn of a key kind.
  std::vector<std::vector<std::optional<GenKeyStats>>> stats(tables.size());
  std::vector<GenTable> out;
  for (std::size_t i = 0; i < tables.size(); ++i) {
    const TableDef& def = tables[i];
    GenTable t;
    t.name = def.name;
    if (def.patterns.size() == 1) {
      t.path = def.patterns.front();
    }
    if (def.files.empty()) {
      return std::unexpected(std::format("table '{}' has no files", def.name));
    }
    for (const auto& f : def.files) {
      auto rows = CountRows(f);
      if (!rows) {
        return std::unexpected(rows.error());
      }
      t.rows += *rows;
    }
    auto data = ReadFile(def.files.front());
    if (!data) {
      return std::unexpected(data.error());
    }
    const arrow::Table& table = **data;
    std::vector<int> fields;  // per column of t: its field in the file
    for (int f = 0; f < table.num_columns(); ++f) {
      auto column = ColumnOf(*table.schema()->field(f), def.clickbench);
      if (!column.has_value()) {
        t.other_columns = true;
        continue;
      }
      if (table.column(f)->num_chunks() == 1) {
        AddSamples(*column, *table.column(f)->chunk(0));
      }
      t.columns.push_back(std::move(*column));
      fields.push_back(f);
    }
    // The keys of refs: their columns as the first file names them (ASCII case-insensitively).
    std::vector<KeyCollector> keys(needs[i].size());
    for (std::size_t n = 0; n < needs[i].size(); ++n) {
      for (const std::string& name : needs[i][n]) {
        const auto& names = table.schema()->fields();
        const auto field = std::ranges::find_if(
            names, [&name](const auto& candidate) { return SameName(candidate->name(), name); });
        if (field == names.end()) {
          return std::unexpected(std::format("table '{}': ref column '{}' is not a column of '{}'",
                                             def.name, name, def.files.front()));
        }
        const auto index = antb1::Narrow<int>(field - names.begin());
        const auto column = std::ranges::find(fields, index);
        // A type the generator skips, a DOUBLE (no DOUBLE keys yet, ADR 0022) or a column typed
        // through the clickbench option (FROM '<path>' reads it raw): the ref is dropped.
        if (column == fields.end()) {
          keys[n].usable = false;
          continue;
        }
        const GenColumn& c = t.columns[static_cast<std::size_t>(column - fields.begin())];
        keys[n].usable = keys[n].usable && c.kind != ValueKind::kDouble && !c.via_override;
        keys[n].fields.push_back(index);
      }
    }
    // The integer and DECIMAL columns' value ranges and the keys of refs over every file (all files
    // have the first one's schema).
    for (const auto& f : def.files) {
      auto file = f == def.files.front() ? data : ReadFile(f);
      if (!file) {
        return std::unexpected(file.error());
      }
      for (std::size_t k = 0; k < t.columns.size(); ++k) {
        if ((t.columns[k].kind != ValueKind::kInteger &&
             t.columns[k].kind != ValueKind::kDecimal) ||
            fields[k] >= (*file)->num_columns()) {
          continue;
        }
        for (const auto& chunk : (*file)->column(fields[k])->chunks()) {
          AddRange(t.columns[k], *chunk);
        }
      }
      for (KeyCollector& k : keys) {
        if (k.usable) {
          AddKeys(**file, k);
        }
      }
    }
    for (KeyCollector& k : keys) {
      stats[i].push_back(k.usable ? std::optional(StatsOf(std::move(k.keys))) : std::nullopt);
    }
    out.push_back(std::move(t));
  }
  for (const RefSite& site : sites) {
    const std::optional<GenKeyStats>& key = stats[site.table][site.key];
    const std::optional<GenKeyStats>& ref_key = stats[site.target][site.ref_key];
    if (key.has_value() && ref_key.has_value()) {
      const ForeignKey& ref = tables[site.table].refs[site.ref];
      out[site.table].refs.push_back(GenRef{.columns = ref.columns,
                                            .table = out[site.target].name,
                                            .ref_columns = ref.ref_columns,
                                            .stats = *key,
                                            .ref_stats = *ref_key});
    }
  }
  return out;
}

std::expected<QueryGenerator, std::string> QueryGenerator::Make(std::vector<GenTable> tables,
                                                                uint64_t seed,
                                                                GeneratorOptions options) {
  if (tables.empty()) {
    return std::unexpected("no tables to generate queries for");
  }
  if (options.target_percent > 100) {
    return std::unexpected("the target grammar share must be at most 100 percent");
  }
  Rng rng(seed);
  Rng join_rng(Mix(seed ^ kJoinStreamSalt));
  Rng block_rng(Mix(seed ^ kBlockStreamSalt));
  Rng left_rng(Mix(seed ^ kLeftStreamSalt));
  Rng sub_rng(Mix(seed ^ kSubqueryStreamSalt));
  Rng substring_rng(Mix(seed ^ kSubstringStreamSalt));
  Rng corr_rng(Mix(seed ^ kCorrelatedStreamSalt));
  Rng union_rng(Mix(seed ^ kUnionStreamSalt));
  Rng star_rng(Mix(seed ^ kStarStreamSalt));
  Rng variance_rng(Mix(seed ^ kVarianceStreamSalt));
  Rng distinct_rng(Mix(seed ^ kDistinctStreamSalt));
  Rng rollup_rng(Mix(seed ^ kRollupStreamSalt));
  Rng setop_rng(Mix(seed ^ kSetOpStreamSalt));
  Rng operator_rng(Mix(seed ^ kSetOperatorStreamSalt));
  Rng full_rng(Mix(seed ^ kFullStreamSalt));
  Rng cross_rng(Mix(seed ^ kCrossStreamSalt));
  Rng keyless_rng(Mix(seed ^ kKeylessStreamSalt));
  Rng null_equal_rng(Mix(seed ^ kNullEqualStreamSalt));
  Rng value_rng(Mix(seed ^ kValueStreamSalt));
  Rng condition_value_rng(Mix(seed ^ kConditionValueStreamSalt));
  Rng having_value_rng(Mix(seed ^ kHavingValueStreamSalt));
  Rng item_value_rng(Mix(seed ^ kItemValueStreamSalt));
  Rng group_value_rng(Mix(seed ^ kGroupValueStreamSalt));
  Rng in_mark_rng(Mix(seed ^ kInMarkStreamSalt));
  Rng in_form_rng(Mix(seed ^ kInFormStreamSalt));
  Rng empty_value_rng(Mix(seed ^ kEmptyValueStreamSalt));
  Rng condition_correlated_rng(Mix(seed ^ kConditionCorrelatedStreamSalt));
  Rng item_correlated_rng(Mix(seed ^ kItemCorrelatedStreamSalt));
  Rng exists_mark_rng(Mix(seed ^ kExistsMarkStreamSalt));
  Rng domain_rng(Mix(seed ^ kKeyedDomainStreamSalt));
  Rng keyless_domain_rng(Mix(seed ^ kKeylessDomainStreamSalt));
  Rng computed_key_rng(Mix(seed ^ kComputedKeyStreamSalt));
  if (!Builder(tables, rng, join_rng, block_rng, left_rng, sub_rng, substring_rng, corr_rng,
               union_rng, star_rng, variance_rng, distinct_rng, rollup_rng, setop_rng, operator_rng,
               full_rng, cross_rng, keyless_rng, null_equal_rng, value_rng, condition_value_rng,
               having_value_rng, item_value_rng, group_value_rng, in_mark_rng, in_form_rng,
               empty_value_rng, condition_correlated_rng, item_correlated_rng, exists_mark_rng,
               domain_rng, keyless_domain_rng, computed_key_rng, options.supported)
           .Build()
           .has_value()) {
    return std::unexpected(
        std::format("no query can be built from the supported features ({}) over these tables",
                    options.supported.Names()));
  }
  return QueryGenerator(std::move(tables), seed, options);
}

std::size_t QueryGenerator::joinable_refs() const { return UsableEdges(tables_).size(); }

std::size_t QueryGenerator::KnobVariantIndex(uint64_t index, std::size_t variants) const {
  constexpr uint64_t kKnobStreamSalt = 0x6B6E6F622D726E67ULL;  // "knob-rng"
  const uint64_t state = Mix(seed_ + Mix(index + kGamma));
  return Rng(Mix(state ^ kKnobStreamSalt)).Below(variants);
}

GeneratedQuery QueryGenerator::Generate(uint64_t index) const {
  const uint64_t state = Mix(seed_ + Mix(index + kGamma));
  Rng rng(state);
  Rng join_rng(Mix(state ^ kJoinStreamSalt));
  Rng block_rng(Mix(state ^ kBlockStreamSalt));
  Rng left_rng(Mix(state ^ kLeftStreamSalt));
  Rng sub_rng(Mix(state ^ kSubqueryStreamSalt));
  Rng substring_rng(Mix(state ^ kSubstringStreamSalt));
  Rng corr_rng(Mix(state ^ kCorrelatedStreamSalt));
  Rng union_rng(Mix(state ^ kUnionStreamSalt));
  Rng star_rng(Mix(state ^ kStarStreamSalt));
  Rng variance_rng(Mix(state ^ kVarianceStreamSalt));
  Rng distinct_rng(Mix(state ^ kDistinctStreamSalt));
  Rng rollup_rng(Mix(state ^ kRollupStreamSalt));
  Rng setop_rng(Mix(state ^ kSetOpStreamSalt));
  Rng operator_rng(Mix(state ^ kSetOperatorStreamSalt));
  Rng full_rng(Mix(state ^ kFullStreamSalt));
  Rng cross_rng(Mix(state ^ kCrossStreamSalt));
  Rng keyless_rng(Mix(state ^ kKeylessStreamSalt));
  Rng null_equal_rng(Mix(state ^ kNullEqualStreamSalt));
  Rng value_rng(Mix(state ^ kValueStreamSalt));
  Rng condition_value_rng(Mix(state ^ kConditionValueStreamSalt));
  Rng having_value_rng(Mix(state ^ kHavingValueStreamSalt));
  Rng item_value_rng(Mix(state ^ kItemValueStreamSalt));
  Rng group_value_rng(Mix(state ^ kGroupValueStreamSalt));
  Rng in_mark_rng(Mix(state ^ kInMarkStreamSalt));
  Rng in_form_rng(Mix(state ^ kInFormStreamSalt));
  Rng empty_value_rng(Mix(state ^ kEmptyValueStreamSalt));
  Rng condition_correlated_rng(Mix(state ^ kConditionCorrelatedStreamSalt));
  Rng item_correlated_rng(Mix(state ^ kItemCorrelatedStreamSalt));
  Rng exists_mark_rng(Mix(state ^ kExistsMarkStreamSalt));
  Rng domain_rng(Mix(state ^ kKeyedDomainStreamSalt));
  Rng keyless_domain_rng(Mix(state ^ kKeylessDomainStreamSalt));
  Rng computed_key_rng(Mix(state ^ kComputedKeyStreamSalt));
  const bool target = rng.Percent(options_.target_percent);
  const FeatureSet allowed = target ? FeatureSet::All() : options_.supported;
  Rng window_rng(Mix(state ^ 0x77696E646F772D32ULL));
  if (auto window = WindowQuery(tables_, allowed, window_rng)) {
    window->index = index;
    window->target_sample = target;
    return std::move(*window);
  }
  Rng rank_rng(Mix(state ^ 0x77696E646F772D33ULL));
  // Keep the existing ranking slots so the additional function does not displace other families.
  Rng row_number_rng(Mix(state ^ 0x77696E646F772D35ULL));
  const Feature ranking = allowed.Has(Feature::kWindowRowNumber) && row_number_rng.Percent(25)
                              ? Feature::kWindowRowNumber
                              : Feature::kWindowRank;
  if (auto ranked = RankingQuery(tables_, allowed, rank_rng, ranking)) {
    ranked->index = index;
    ranked->target_sample = target;
    return std::move(*ranked);
  }
  Rng prefix_rng(Mix(state ^ 0x77696E646F772D34ULL));
  if (auto prefix = RowsPrefixQuery(tables_, allowed, prefix_rng)) {
    prefix->index = index;
    prefix->target_sample = target;
    return std::move(*prefix);
  }
  Rng slice_rng(Mix(state ^ 0x73712D6C696D6974ULL));
  if (auto slice =
          CorrelatedSliceQuery(tables_, allowed, Feature::kOrderedScalarSlice, slice_rng)) {
    slice->index = index;
    slice->target_sample = target;
    return std::move(*slice);
  }
  Rng binding_slice_rng(Mix(state ^ 0x73712D726F77734EULL));
  if (auto slice =
          CorrelatedSliceQuery(tables_, allowed, Feature::kPerBindingSlice, binding_slice_rng)) {
    slice->index = index;
    slice->target_sample = target;
    return std::move(*slice);
  }
  Rng window_subquery_rng(Mix(state ^ 0x77696E646F772D53ULL));
  if (auto window = WindowSubqueryQuery(tables_, allowed, window_subquery_rng)) {
    window->index = index;
    window->target_sample = target;
    return std::move(*window);
  }
  Rng correlated_filter_rng(Mix(state ^ 0x737131372D466C74ULL));
  if (auto filter = CorrelatedAggregateFilterQuery(tables_, allowed, correlated_filter_rng)) {
    filter->index = index;
    filter->target_sample = target;
    return std::move(*filter);
  }
  Rng correlated_window_rng(Mix(state ^ 0x737131372D57696EULL));
  if (auto window = CorrelatedWindowQuery(tables_, allowed, Feature::kCorrelatedWindowInputs,
                                          correlated_window_rng)) {
    window->index = index;
    window->target_sample = target;
    return std::move(*window);
  }
  Rng window_consumer_rng(Mix(state ^ 0x737131372D506F73ULL));
  if (auto window = CorrelatedWindowQuery(tables_, allowed, Feature::kCorrelatedWindowConsumers,
                                          window_consumer_rng)) {
    window->index = index;
    window->target_sample = target;
    return std::move(*window);
  }
  Rng enclosing_window_filter_rng(Mix(state ^ 0x737131372D466C57ULL));
  if (auto window = CorrelatedWindowQuery(tables_, allowed, Feature::kEnclosingWindowFilter,
                                          enclosing_window_filter_rng)) {
    window->index = index;
    window->target_sample = target;
    return std::move(*window);
  }
  Rng scalar_window_rng(Mix(state ^ 0x737131372D536357ULL));
  if (auto window = CorrelatedWindowQuery(tables_, allowed, Feature::kCorrelatedScalarWindows,
                                          scalar_window_rng)) {
    window->index = index;
    window->target_sample = target;
    return std::move(*window);
  }
  Rng window_membership_rng(Mix(state ^ 0x737131372D576D62ULL));
  if (auto window = CorrelatedWindowQuery(tables_, allowed, Feature::kCorrelatedWindowMembership,
                                          window_membership_rng)) {
    window->index = index;
    window->target_sample = target;
    return std::move(*window);
  }
  // Make() proved that the supported set admits a query over these tables; All() is a superset.
  GeneratedQuery q =
      Builder(tables_, rng, join_rng, block_rng, left_rng, sub_rng, substring_rng, corr_rng,
              union_rng, star_rng, variance_rng, distinct_rng, rollup_rng, setop_rng, operator_rng,
              full_rng, cross_rng, keyless_rng, null_equal_rng, value_rng, condition_value_rng,
              having_value_rng, item_value_rng, group_value_rng, in_mark_rng, in_form_rng,
              empty_value_rng, condition_correlated_rng, item_correlated_rng, exists_mark_rng,
              domain_rng, keyless_domain_rng, computed_key_rng, allowed)
          .Build()
          .value_or(GeneratedQuery{});
  // Use only simple single-table draws so FILTER preserves the seeded coverage of other families.
  constexpr FeatureSet kPlain = {
      Feature::kTableName,   Feature::kTablePath,      Feature::kQuotedIdentifier,
      Feature::kColumns,     Feature::kIntegerColumns, Feature::kDoubleColumns,
      Feature::kDateColumns, Feature::kVarcharColumns, Feature::kDecimalColumns,
      Feature::kCountStar,   Feature::kStar,           Feature::kMultipleItems,
      Feature::kAlias,       Feature::kKeywordCase,    Feature::kIdentifierCase,
      Feature::kLayout};
  if (kPlain.Contains(q.features) && q.sort == SortMode::kRowSort) {
    const auto table = std::ranges::find(tables_, q.table, &GenTable::name);
    if (table != tables_.end()) {
      Rng filter_rng(Mix(state ^ 0x77696E646F772D46ULL));
      if (auto filtered = AggregateFilterQuery(*table, allowed, filter_rng)) {
        q = std::move(*filtered);
      }
    }
  }
  q.index = index;
  q.target_sample = target;
  return q;
}

}  // namespace antb1::slt
