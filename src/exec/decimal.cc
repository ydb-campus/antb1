#include "decimal.h"

#include <array>
#include <charconv>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <format>
#include <limits>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <system_error>
#include <type_traits>
#include <vector>

#include <arrow/api.h>

#include "antb1/common/int128.h"
#include "antb1/common/narrow.h"
#include "antb1/plan/literal.h"
#include "antb1/plan/logical_plan.h"
#include "antb1/plan/types.h"

#include "decimal_bytes.h"

namespace antb1::exec {
namespace {

using ArrayPtr = std::shared_ptr<arrow::Array>;

// A borrowed, slice-adjusted view of an exact numeric input. Arrow stores decimals as
// native-endian, two's-complement unscaled integers. Copying one value works even for
// unaligned buffers. Callers test validity before reading (an all-NULL array may omit data).
template <class Value>
struct UnscaledView {
  const std::uint8_t* bytes;
  int scale;

  [[nodiscard]] Int128 operator[](int64_t row) const {
    Value value = 0;
    std::memcpy(&value, bytes + (static_cast<std::size_t>(row) * sizeof(Value)), sizeof(Value));
    return value;
  }
};

// Resolve signedness and physical width once, outside the consuming loop. INT64 and
// DECIMAL64 share a reader. A column's declared precision never restricts what we read.
template <class Result = ArrayPtr, class Visit>
arrow::Result<Result> VisitUnscaled(const arrow::Array& array, const Visit& visit) {
  const auto bind = [&]<class Value>(int scale = 0) {
    constexpr int64_t kWidth = sizeof(Value);
    const auto* bytes = array.data()->GetValuesSafe<std::uint8_t>(1, array.offset() * kWidth);
    return visit(UnscaledView<Value>{bytes, scale});
  };
  switch (array.type_id()) {
    case arrow::Type::INT16:
      return bind.template operator()<std::int16_t>();
    case arrow::Type::UINT16:
      return bind.template operator()<std::uint16_t>();
    case arrow::Type::INT32:
      return bind.template operator()<std::int32_t>();
    case arrow::Type::INT64:
      return bind.template operator()<std::int64_t>();
    case arrow::Type::DECIMAL64:
      return bind.template operator()<std::int64_t>(
          static_cast<const arrow::DecimalType&>(*array.type()).scale());
    case arrow::Type::DECIMAL128:
      return bind.template operator()<Int128>(
          static_cast<const arrow::DecimalType&>(*array.type()).scale());
    default:
      return arrow::Status::Invalid("exact comparison of ", array.type()->ToString());
  }
}

bool Holds(plan::CompareOp op, int order) {
  switch (op) {
    case plan::CompareOp::kEq:
      return order == 0;
    case plan::CompareOp::kNe:
      return order != 0;
    case plan::CompareOp::kLt:
      return order < 0;
    case plan::CompareOp::kLe:
      return order <= 0;
    case plan::CompareOp::kGt:
      return order > 0;
    case plan::CompareOp::kGe:
      return order >= 0;
  }
  return false;
}

}  // namespace

Int128 ToInt128(const arrow::Decimal128& d) {
  return static_cast<Int128>((static_cast<UInt128>(static_cast<uint64_t>(d.high_bits())) << 64U) |
                             d.low_bits());
}

arrow::Decimal128 FromInt128(Int128 v) {
  const auto bits = static_cast<UInt128>(v);
  return {static_cast<int64_t>(bits >> 64U), static_cast<uint64_t>(bits)};
}

DecimalColumnBuilder::DecimalColumnBuilder(plan::LogicalType type, arrow::MemoryPool* pool)
    : narrow_(plan::ToArrow(type)->id() == arrow::Type::DECIMAL64),
      narrow_builder_(narrow_ ? plan::ToArrow(type) : arrow::decimal64(1, 0), pool),
      wide_builder_(narrow_ ? arrow::decimal128(1, 0) : plan::ToArrow(type), pool) {}

arrow::Status DecimalColumnBuilder::Reserve(std::int64_t rows) {
  return narrow_ ? narrow_builder_.Reserve(rows) : wide_builder_.Reserve(rows);
}

void DecimalColumnBuilder::UnsafeAppend(Int128 value) {
  if (narrow_) {
    narrow_builder_.UnsafeAppend(arrow::Decimal64(static_cast<std::int64_t>(value)));
  } else {
    wide_builder_.UnsafeAppend(FromInt128(value));
  }
}

void DecimalColumnBuilder::UnsafeAppendNull() {
  if (narrow_) {
    narrow_builder_.UnsafeAppendNull();
  } else {
    wide_builder_.UnsafeAppendNull();
  }
}

arrow::Status DecimalColumnBuilder::Finish(std::shared_ptr<arrow::Array>* out) {
  return narrow_ ? narrow_builder_.Finish(out) : wide_builder_.Finish(out);
}

arrow::Result<UnscaledValues> ReadUnscaled(const arrow::Array& array) {
  return VisitUnscaled<UnscaledValues>(array, [&](auto read) {
    UnscaledValues out{.values = std::vector<Int128>(static_cast<std::size_t>(array.length())),
                       .scale = read.scale};
    for (int64_t i = 0; i < array.length(); ++i) {
      if (array.IsValid(i)) {
        out.values[static_cast<std::size_t>(i)] = read[i];
      }
    }
    return out;
  });
}

arrow::Result<ArrayPtr> DecimalToDouble(const arrow::Array& values, arrow::MemoryPool* pool) {
  if (!IsDecimalType(*values.type())) {
    return arrow::Status::Invalid("DECIMAL to DOUBLE of ", values.type()->ToString());
  }
  const auto precision = static_cast<const arrow::DecimalType&>(*values.type()).precision();
  return VisitUnscaled(values, [&](auto read) -> arrow::Result<ArrayPtr> {
    arrow::DoubleBuilder builder(pool);
    ARROW_RETURN_NOT_OK(builder.Reserve(values.length()));
    for (int64_t i = 0; i < values.length(); ++i) {
      if (values.IsNull(i)) {
        builder.UnsafeAppendNull();
      } else {
        builder.UnsafeAppend(DuckDbDecimalToDouble(read[i], precision, read.scale));
      }
    }
    return builder.Finish();
  });
}

arrow::Status DecimalCastError(Int128 value, plan::LogicalType from, plan::LogicalType to,
                               std::string_view column) {
  const std::string target = std::format("DECIMAL({},{})", to.width(), to.scale());
  const std::string suffix =
      column.empty() ? std::string() : std::format(" when casting from source column {}", column);
  if (from == plan::LogicalType::kDecimal) {
    return arrow::Status::ExecutionError(
        "Casting value \"", plan::FormatDecimal(value, from.width(), from.scale()), "\" to type ",
        target, " failed: value is out of range!", suffix);
  }
  return arrow::Status::ExecutionError("Could not cast value ", Int128ToString(value), " to ",
                                       target, suffix);
}

arrow::Result<ArrayPtr> CastToDecimal(const arrow::Array& values, plan::LogicalType from,
                                      plan::LogicalType to, std::string_view column,
                                      arrow::MemoryPool* pool) {
  return VisitUnscaled(values, [&](auto read) -> arrow::Result<ArrayPtr> {
    const plan::IntegerRange range = plan::RangeOf(to);
    DecimalColumnBuilder builder(to, pool);
    ARROW_RETURN_NOT_OK(builder.Reserve(values.length()));
    for (int64_t i = 0; i < values.length(); ++i) {
      if (values.IsNull(i)) {
        builder.UnsafeAppendNull();
        continue;
      }
      const Int128 value = read[i];
      const std::optional<Int128> cast = Rescale(value, read.scale, to.scale());
      if (!cast.has_value() || *cast < range.min || *cast > range.max) {
        return DecimalCastError(value, from, to, column);
      }
      builder.UnsafeAppend(*cast);
    }
    ArrayPtr out;
    ARROW_RETURN_NOT_OK(builder.Finish(&out));
    return out;
  });
}

std::string DuckDbDoubleText(double value) {
  if (std::isnan(value)) {
    return "nan";
  }
  if (std::isinf(value)) {
    return value > 0 ? "inf" : "-inf";
  }
  std::array<char, 64> buf{};
  const auto scientific =
      std::to_chars(buf.data(), buf.data() + buf.size(), value, std::chars_format::scientific);
  std::string text(buf.data(), scientific.ptr);
  const std::size_t e = text.find('e');
  const int exponent = e == std::string::npos ? 0 : std::stoi(text.substr(e + 1));
  if (exponent < -4 || exponent >= 16) {
    return text;  // 1e+20, 1.25e-05: two exponent digits at least, as DuckDB prints them
  }
  const auto fixed =
      std::to_chars(buf.data(), buf.data() + buf.size(), value, std::chars_format::fixed);
  text.assign(buf.data(), fixed.ptr);
  return text.contains('.') ? text : text + ".0";
}

namespace {

// DuckDB's physical name of an integer type, as its conversion errors print it.
std::string_view PhysicalName(plan::LogicalType type) {
  switch (type.id()) {
    case plan::LogicalType::kSmallInt:
      return "INT16";
    case plan::LogicalType::kInteger:
      return "INT32";
    case plan::LogicalType::kBigInt:
      return "INT64";
    case plan::LogicalType::kHugeInt:
      return "INT128";
    case plan::LogicalType::kUSmallInt:
      return "UINT16";
    default:
      return "?";
  }
}

// The integer of each row of `values` that `convert` gives (a NULL row stays NULL), appended to
// `builder` as it is computed: one pass, no buffer of the values.
template <class Builder, class Convert>
arrow::Result<ArrayPtr> BuildIntegers(Builder builder, const arrow::Array& values,
                                      const Convert& convert) {
  ARROW_RETURN_NOT_OK(builder.Reserve(values.length()));
  for (int64_t i = 0; i < values.length(); ++i) {
    if (values.IsNull(i)) {
      builder.UnsafeAppendNull();
      continue;
    }
    ARROW_ASSIGN_OR_RAISE(const Int128 value, convert(i));
    if constexpr (std::is_same_v<Builder, DecimalColumnBuilder>) {
      builder.UnsafeAppend(value);
    } else {
      builder.UnsafeAppend(static_cast<Builder::value_type>(value));
    }
  }
  ArrayPtr out;
  ARROW_RETURN_NOT_OK(builder.Finish(&out));
  return out;
}

// The integers `convert` gives for `values`, as a column of the integer type `to`.
template <class Convert>
arrow::Result<ArrayPtr> IntegersOf(const arrow::Array& values, plan::LogicalType to,
                                   arrow::MemoryPool* pool, const Convert& convert) {
  switch (to.id()) {
    case plan::LogicalType::kSmallInt:
      return BuildIntegers(arrow::Int16Builder(pool), values, convert);
    case plan::LogicalType::kInteger:
      return BuildIntegers(arrow::Int32Builder(pool), values, convert);
    case plan::LogicalType::kBigInt:
      return BuildIntegers(arrow::Int64Builder(pool), values, convert);
    case plan::LogicalType::kUSmallInt:
      return BuildIntegers(arrow::UInt16Builder(pool), values, convert);
    case plan::LogicalType::kHugeInt:
      return BuildIntegers(DecimalColumnBuilder(plan::LogicalType::Decimal(38, 0), pool), values,
                           convert);
    default:
      return arrow::Status::Invalid("a cast to ", plan::ToString(to), ", which is no integer type");
  }
}

std::string SourceSuffix(std::string_view column) {
  return column.empty() ? std::string()
                        : std::format(" when casting from source column {}", column);
}

}  // namespace

arrow::Result<ArrayPtr> DecimalAbs(const arrow::Array& values, plan::LogicalType type,
                                   arrow::MemoryPool* pool) {
  // A file can hold values beyond its declared precision. Only the storage minimum
  // has no positive counterpart: it would overflow Int128 on negation or int64 on store.
  const Int128 minimum = values.type_id() == arrow::Type::DECIMAL64
                             ? std::numeric_limits<std::int64_t>::min()
                             : kInt128Min;
  return VisitUnscaled(values, [&](auto read) {
    const auto magnitude = [&](int64_t i) -> arrow::Result<Int128> {
      const Int128 value = read[i];
      if (value == minimum) {
        return arrow::Status::ExecutionError("Overflow on abs(", Int128ToString(value), ")");
      }
      return value < 0 ? -value : value;
    };
    return BuildIntegers(DecimalColumnBuilder(type, pool), values, magnitude);
  });
}

arrow::Result<ArrayPtr> CastToInteger(const arrow::Array& values, plan::LogicalType from,
                                      plan::LogicalType to, std::string_view column,
                                      arrow::MemoryPool* pool) {
  const plan::IntegerRange range = plan::RangeOf(to);
  if (from == plan::LogicalType::kDouble) {
    if (to == plan::LogicalType::kHugeInt) {
      // DuckDB's HUGEINT reaches 2^127, antb1's 38 digits: IsExecutableCast admits no such cast.
      return arrow::Status::Invalid("a cast of DOUBLE to HUGEINT, which the executor does not run");
    }
    const auto& doubles = static_cast<const arrow::DoubleArray&>(values);
    // The range as doubles: [min, max + 1), each a power of two or zero for these types, so exact,
    // as DuckDB checks a DOUBLE before it rounds it.
    const auto low = static_cast<double>(range.min);
    const double high = static_cast<double>(range.max) + 1.0;
    return IntegersOf(values, to, pool, [&](int64_t i) -> arrow::Result<Int128> {
      const double value = doubles.Value(i);
      // Half to even, as DuckDB rounds a DOUBLE. A value just below max + 1 that rounds up to it
      // has no value of the type: DuckDB's conversion of it depends on the platform (32767.5 to
      // SMALLINT is -32768 on arm64), and antb1 fails it as out of range (divergence D28).
      const double rounded = std::nearbyint(value);
      if (std::isnan(value) || value < low || value >= high || rounded >= high) {
        return arrow::Status::ExecutionError(
            "Type DOUBLE with value ", DuckDbDoubleText(value),
            " can't be cast because the value is out of range for the destination type ",
            PhysicalName(to), SourceSuffix(column));
      }
      return static_cast<Int128>(rounded);
    });
  }
  return VisitUnscaled(values, [&](auto read) {
    return IntegersOf(values, to, pool, [&](int64_t i) -> arrow::Result<Int128> {
      const Int128 value = read[i];
      // A DECIMAL rounds half away from zero (Rescale); an integer is kept.
      const std::optional<Int128> integer = Rescale(value, read.scale, 0);
      if (integer.has_value() && *integer >= range.min && *integer <= range.max) {
        return *integer;
      }
      if (from == plan::LogicalType::kDecimal) {
        return arrow::Status::ExecutionError("Failed to cast decimal value ",
                                             Int128ToString(integer.value_or(value)), " to type ",
                                             PhysicalName(to), SourceSuffix(column));
      }
      return arrow::Status::ExecutionError(
          "Type ", PhysicalName(from), " with value ", Int128ToString(value),
          " can't be cast because the value is out of range for the destination type ",
          PhysicalName(to), SourceSuffix(column));
    });
  });
}

arrow::Result<ArrayPtr> CompareExact(const arrow::Array& left, const arrow::Array& right,
                                     plan::CompareOp op, arrow::MemoryPool* pool) {
  if (left.length() != right.length()) {
    return arrow::Status::Invalid("exact comparison of arrays of ", left.length(), " and ",
                                  right.length(), " values");
  }
  return VisitUnscaled(left, [&](auto l) {
    return VisitUnscaled(right, [&](auto r) -> arrow::Result<ArrayPtr> {
      arrow::BooleanBuilder builder(pool);
      ARROW_RETURN_NOT_OK(builder.Reserve(left.length()));
      for (int64_t i = 0; i < left.length(); ++i) {
        if (left.IsNull(i) || right.IsNull(i)) {
          builder.UnsafeAppendNull();
          continue;
        }
        builder.UnsafeAppend(Holds(op, CompareScaled(l[i], l.scale, r[i], r.scale)));
      }
      return builder.Finish();
    });
  });
}

}  // namespace antb1::exec
