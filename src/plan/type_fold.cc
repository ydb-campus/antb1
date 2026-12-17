#include "antb1/plan/type_fold.h"

#include <algorithm>
#include <cstdint>
#include <optional>

#include "antb1/common/narrow.h"
#include "antb1/plan/planner_trace.h"
#include "antb1/plan/types.h"

#include "key_type.h"

namespace antb1::plan {
namespace {

// The integer type DuckDB gives two integer types together: unlike arithmetic, USMALLINT with
// SMALLINT is INTEGER.
LogicalType CommonInteger(LogicalType a, LogicalType b) {
  const bool mixed = (a == LogicalType::kUSmallInt && b == LogicalType::kSmallInt) ||
                     (a == LogicalType::kSmallInt && b == LogicalType::kUSmallInt);
  return mixed ? LogicalType::kInteger : CombineIntegers(a, b);
}

// A DECIMAL with a DECIMAL or an integer type (ADR 0021 rule 10).
LogicalType CommonDecimal(LogicalType decimal, LogicalType other) {
  constexpr int kMax = LogicalType::kMaxDecimalWidth;
  const int p = decimal.width();
  const int s = decimal.scale();
  if (other != LogicalType::kDecimal) {
    const int digits = DecimalOfInteger(other).width();
    return digits <= p - s ? decimal
                           : LogicalType::Decimal(Narrow<std::uint8_t>(std::min(kMax, digits + s)),
                                                  Narrow<std::uint8_t>(s));
  }
  const int integers = std::max(p - s, other.width() - other.scale());
  const int scale = std::max<int>(s, other.scale());
  if (integers + scale <= kMax) {
    return LogicalType::Decimal(Narrow<std::uint8_t>(integers + scale),
                                Narrow<std::uint8_t>(scale));
  }
  return LogicalType::Decimal(Narrow<std::uint8_t>(kMax), Narrow<std::uint8_t>(kMax - integers));
}

bool IsTemporal(LogicalType type) {
  return type == LogicalType::kDate || type == LogicalType::kTimestamp;
}

// An integer, a DECIMAL or a DOUBLE.
bool IsNumber(LogicalType type) { return IsNumeric(type) || type == LogicalType::kDecimal; }

}  // namespace

ValueType CommonValueType(ValueType a, ValueType b, PlannerTrace* trace) {
  const auto result = [&](ValueType type, std::string_view reason) {
    if (trace != nullptr && trace->WantsDecisions()) {
      const auto id = [](ValueType t) { return t ? static_cast<int>(t->id()) : -1; };
      const bool reduced = type && type->id() == LogicalType::kDecimal &&
                           ((a && type->scale() < a->scale()) || (b && type->scale() < b->scale()));
      trace->Decision("binding", "common_type",
                      a == b ? TraceOutcome::kUnchanged : TraceOutcome::kApplied,
                      reduced ? "decimal_scale_reduced" : reason,
                      {{"left_type", id(a)},
                       {"right_type", id(b)},
                       {"result_type", id(type)},
                       {"width", type ? type->width() : 0},
                       {"scale", type ? type->scale() : 0}});
    }
    return type;
  };
  if (!a.has_value()) {
    return result(b, "null_left");
  }
  if (!b.has_value() || *a == *b) {
    return result(a, !b ? "null_right" : "same_type");
  }
  const LogicalType x = *a;
  const LogicalType y = *b;
  if (x == LogicalType::kVarchar || y == LogicalType::kVarchar) {
    return result(LogicalType::kVarchar, "varchar");
  }
  if (IsTemporal(x) && IsTemporal(y)) {
    return result(LogicalType::kTimestamp, "timestamp");  // DATE with TIMESTAMP
  }
  if (IsTemporal(x) || IsTemporal(y)) {
    return result(IsTemporal(x) ? x : y, "temporal");  // with a number or BOOLEAN
  }
  if (x == LogicalType::kBoolean || y == LogicalType::kBoolean) {
    return result(x == LogicalType::kBoolean ? y : x, "boolean_to_numeric");  // with a number
  }
  if (x == LogicalType::kDouble || y == LogicalType::kDouble) {
    return result(LogicalType::kDouble, "double");
  }
  if (x == LogicalType::kDecimal || y == LogicalType::kDecimal) {
    return result(x == LogicalType::kDecimal ? CommonDecimal(x, y) : CommonDecimal(y, x),
                  "decimal");
  }
  return result(CommonInteger(x, y), "integer");
}

bool DuckDbCaseMixes(ValueType a, ValueType b) {
  if (!a.has_value() || !b.has_value() || *a == *b) {
    return true;
  }
  const LogicalType x = *a;
  const LogicalType y = *b;
  if (IsTemporal(x) || IsTemporal(y)) {
    return IsTemporal(x) && IsTemporal(y);
  }
  if (x == LogicalType::kBoolean || y == LogicalType::kBoolean) {
    const LogicalType other = x == LogicalType::kBoolean ? y : x;
    return IsInteger(other);
  }
  return IsNumber(x) && IsNumber(y);
}

}  // namespace antb1::plan
