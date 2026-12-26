#include "antb1/plan/binder.h"

#include <algorithm>
#include <array>
#include <charconv>
#include <chrono>
#include <cmath>
#include <cstddef>
#include <deque>
#include <format>
#include <functional>
#include <limits>
#include <memory>
#include <numeric>
#include <optional>
#include <ranges>
#include <set>
#include <span>
#include <string>
#include <string_view>
#include <system_error>
#include <unordered_map>
#include <utility>
#include <variant>
#include <vector>

#include <arrow/array/array_primitive.h>
#include <arrow/buffer.h>
#include <arrow/record_batch.h>
#include <arrow/result.h>
#include <arrow/type.h>

#include "antb1/common/check.h"
#include "antb1/common/int128.h"
#include "antb1/common/narrow.h"
#include "antb1/common/source_span.h"
#include "antb1/plan/catalog.h"
#include "antb1/plan/join_search_details.h"
#include "antb1/plan/knob_bindings.h"
#include "antb1/plan/literal.h"
#include "antb1/plan/logical_plan.h"
#include "antb1/plan/optimizer.h"
#include "antb1/plan/planner_trace.h"
#include "antb1/plan/sql_status.h"
#include "antb1/plan/type_fold.h"
#include "antb1/plan/types.h"
#include "antb1/sql/ast.h"
#include "antb1/sql/error.h"
#include "antb1/sql/parser.h"
#include "antb1/sql/unparse.h"

#include "arithmetic_rewrite.h"
#include "column_classes.h"
#include "compute_safety.h"
#include "join_cost.h"
#include "join_order.h"
#include "join_statistics.h"
#include "key_type.h"
#include "logical_plan_internal.h"
#include "or_factoring.h"
#include "post_unnesting_search.h"
#include "relation_count.h"
#include "scope.h"
#include "unnesting.h"

// The binding rules are documented in docs/sql-subset.md and
// docs/adr/0004-types-null-overflow-semantics.md.
//
// A function that answers for every kind of expression node visits the node with a struct of one
// overload per kind (FoldDateCastsOf, FirstUnsupportedOf, RejectConditionOf, ReadsColumnOf,
// ContainsAggregateOf, ExprNameOf, BindInputOf, BindOutputOf, BindConditionOf), so a new kind fails
// to compile until each one handles it.

namespace antb1::plan {
namespace {

constexpr std::size_t kMaxEchoedBytes = 32;

// Literal text echoed in an error message, clipped (it may be long).
std::string Clip(std::string_view text) {
  if (text.size() <= kMaxEchoedBytes) {
    return std::string(text);
  }
  return std::string(text.substr(0, kMaxEchoedBytes)) + "...";
}

SourceSpan Cover(SourceSpan first, SourceSpan last) {
  return SourceSpan{.offset = first.offset, .length = last.offset + last.length - first.offset};
}

// `span` widened to cover `by`, which starts no earlier: `by` alone while `span` is unset. No span
// of the query is empty, so a length of 0 is the unset one.
void Widen(SourceSpan& span, SourceSpan by) { span = span.length == 0 ? by : Cover(span, by); }

LogicalNodePtr Make(LogicalNode node) {
  return std::make_shared<const LogicalNode>(std::move(node));
}

CompareOp ToPlan(sql::CompareOp op) {
  switch (op) {
    case sql::CompareOp::kEq:
      return CompareOp::kEq;
    case sql::CompareOp::kNe:
      return CompareOp::kNe;
    case sql::CompareOp::kLt:
      return CompareOp::kLt;
    case sql::CompareOp::kLe:
      return CompareOp::kLe;
    case sql::CompareOp::kGt:
      return CompareOp::kGt;
    case sql::CompareOp::kGe:
      return CompareOp::kGe;
    case sql::CompareOp::kLike:  // bound as Predicate::Kind::kLike, never as a comparison
    case sql::CompareOp::kNotLike:
    case sql::CompareOp::kIn:  // bound as Predicate::Kind::kIn
    case sql::CompareOp::kNotIn:
      break;
  }
  return CompareOp::kEq;
}

AggKind ToPlan(sql::AggKind kind) {
  switch (kind) {
    case sql::AggKind::kCountStar:
      return AggKind::kCountStar;
    case sql::AggKind::kCount:
      return AggKind::kCount;
    case sql::AggKind::kSum:
      return AggKind::kSum;
    case sql::AggKind::kAvg:
      return AggKind::kAvg;
    case sql::AggKind::kMin:
      return AggKind::kMin;
    case sql::AggKind::kMax:
      return AggKind::kMax;
    case sql::AggKind::kStddevSamp:
    case sql::AggKind::kStddev:
      return AggKind::kStddevSamp;
    case sql::AggKind::kStddevPop:
      return AggKind::kStddevPop;
    case sql::AggKind::kVarSamp:
    case sql::AggKind::kVariance:
      return AggKind::kVarSamp;
    case sql::AggKind::kVarPop:
      return AggKind::kVarPop;
  }
  return AggKind::kCountStar;
}

// The argument of DuckDB's result name of an aggregate: as written in the query, double-quoted
// when it is not a plain identifier or is a reserved word (sum("from"), sum("a b")).
std::string ArgumentName(std::string_view name) {
  if (IsPlainIdentifier(name) && !sql::IsReservedWord(name)) {
    return std::string(name);
  }
  std::string out = "\"";
  for (const char c : name) {
    out += c;
    if (c == '"') {
      out += '"';
    }
  }
  return out + "\"";
}

// Rule 6 of ADR 0022: a column reference's name inside a result name, with its qualifier as
// written, each part quoted by ArgumentName's rule (sum(t.i16), "Mixed Case"."from").
std::string RefName(const sql::ColumnRef& ref) {
  return ref.qualifier.empty() ? ArgumentName(ref.name)
                               : ArgumentName(ref.qualifier) + "." + ArgumentName(ref.name);
}

// A column reference as the user wrote it, unquoted, for a message that echoes it back: `t.label`.
// Unqualified it is the name alone, so every message of a single-table query is unchanged.
std::string WrittenName(const sql::ColumnRef& ref) {
  return ref.qualifier.empty() ? ref.name : ref.qualifier + "." + ref.name;
}

// DuckDB's name of a literal inside an expression: numbers as their value (a DECIMAL as its value
// prints, 007.50 as 7.50; a DOUBLE as written), strings quoted.
std::string LiteralName(const sql::Literal& lit) {
  switch (lit.kind) {
    case sql::Literal::Kind::kInteger: {
      const auto exact = ParseExactNumber(lit.text, lit.negative);
      if (exact.has_value() && !exact->huge) {
        return Int128ToString(exact->negative ? -exact->magnitude : exact->magnitude);
      }
      break;
    }
    case sql::Literal::Kind::kDecimal:
      if (const auto decimal = ParseDecimalLiteral(lit.text, lit.negative)) {
        return FormatDecimal(decimal->unscaled, decimal->type.width(), decimal->type.scale());
      }
      break;
    case sql::Literal::Kind::kString:
    case sql::Literal::Kind::kDate:
    case sql::Literal::Kind::kTimestamp:
      return "'" + lit.text + "'";
    case sql::Literal::Kind::kNull:
      return "NULL";
    case sql::Literal::Kind::kBoolean:
      return lit.text;
  }
  return (lit.negative ? "-" : "") + lit.text;
}

std::string ResultName(const sql::AggregateCall& call);

// DuckDB's date part spellings (checked against DuckDB 1.5.5), lower case: the EXTRACT field and
// the date_trunc unit each one means ("": not one). date_trunc to a day-of-week or day-of-year
// part is to the day, to epoch to the second; `dec` is a date_trunc unit only (EXTRACT(dec ...)
// does not parse in DuckDB).
struct DatePart {
  std::string_view spelling;
  std::string_view field;
  std::string_view unit;
  bool keyword = false;  // a DuckDB keyword: EXTRACT names it by its field, in lower case
};

constexpr auto kDateParts = std::to_array<DatePart>({
    {.spelling = "year", .field = "year", .unit = "year", .keyword = true},
    {.spelling = "years", .field = "year", .unit = "year", .keyword = true},
    {.spelling = "y", .field = "year", .unit = "year"},
    {.spelling = "yr", .field = "year", .unit = "year"},
    {.spelling = "yrs", .field = "year", .unit = "year"},
    {.spelling = "month", .field = "month", .unit = "month", .keyword = true},
    {.spelling = "months", .field = "month", .unit = "month", .keyword = true},
    {.spelling = "mon", .field = "month", .unit = "month"},
    {.spelling = "mons", .field = "month", .unit = "month"},
    {.spelling = "day", .field = "day", .unit = "day", .keyword = true},
    {.spelling = "days", .field = "day", .unit = "day", .keyword = true},
    {.spelling = "d", .field = "day", .unit = "day"},
    {.spelling = "dayofmonth", .field = "day", .unit = "day"},
    {.spelling = "hour", .field = "hour", .unit = "hour", .keyword = true},
    {.spelling = "hours", .field = "hour", .unit = "hour", .keyword = true},
    {.spelling = "h", .field = "hour", .unit = "hour"},
    {.spelling = "hr", .field = "hour", .unit = "hour"},
    {.spelling = "hrs", .field = "hour", .unit = "hour"},
    {.spelling = "minute", .field = "minute", .unit = "minute", .keyword = true},
    {.spelling = "minutes", .field = "minute", .unit = "minute", .keyword = true},
    {.spelling = "m", .field = "minute", .unit = "minute"},
    {.spelling = "min", .field = "minute", .unit = "minute"},
    {.spelling = "mins", .field = "minute", .unit = "minute"},
    {.spelling = "second", .field = "second", .unit = "second", .keyword = true},
    {.spelling = "seconds", .field = "second", .unit = "second", .keyword = true},
    {.spelling = "s", .field = "second", .unit = "second"},
    {.spelling = "sec", .field = "second", .unit = "second"},
    {.spelling = "secs", .field = "second", .unit = "second"},
    {.spelling = "millisecond", .field = "millisecond", .unit = "millisecond", .keyword = true},
    {.spelling = "milliseconds", .field = "millisecond", .unit = "millisecond", .keyword = true},
    {.spelling = "ms", .field = "millisecond", .unit = "millisecond"},
    {.spelling = "msec", .field = "millisecond", .unit = "millisecond"},
    {.spelling = "msecs", .field = "millisecond", .unit = "millisecond"},
    {.spelling = "microsecond", .field = "microsecond", .unit = "microsecond", .keyword = true},
    {.spelling = "microseconds", .field = "microsecond", .unit = "microsecond", .keyword = true},
    {.spelling = "us", .field = "microsecond", .unit = "microsecond"},
    {.spelling = "usec", .field = "microsecond", .unit = "microsecond"},
    {.spelling = "usecs", .field = "microsecond", .unit = "microsecond"},
    {.spelling = "quarter", .field = "quarter", .unit = "quarter", .keyword = true},
    {.spelling = "quarters", .field = "quarter", .unit = "quarter", .keyword = true},
    {.spelling = "week", .field = "week", .unit = "week", .keyword = true},
    {.spelling = "weeks", .field = "week", .unit = "week", .keyword = true},
    {.spelling = "w", .field = "week", .unit = "week"},
    {.spelling = "weekofyear", .field = "week", .unit = "week"},
    {.spelling = "dow", .field = "dow", .unit = "day"},
    {.spelling = "dayofweek", .field = "dow", .unit = "day"},
    {.spelling = "weekday", .field = "dow", .unit = "day"},
    {.spelling = "isodow", .field = "isodow", .unit = "day"},
    {.spelling = "doy", .field = "doy", .unit = "day"},
    {.spelling = "dayofyear", .field = "doy", .unit = "day"},
    {.spelling = "isoyear", .field = "isoyear", .unit = "isoyear"},
    {.spelling = "epoch", .field = "epoch", .unit = "second"},
    {.spelling = "decade", .field = "decade", .unit = "decade", .keyword = true},
    {.spelling = "decades", .field = "decade", .unit = "decade", .keyword = true},
    {.spelling = "dec", .field = "", .unit = "decade"},
    {.spelling = "decs", .field = "decade", .unit = "decade"},
    {.spelling = "century", .field = "century", .unit = "century", .keyword = true},
    {.spelling = "centuries", .field = "century", .unit = "century", .keyword = true},
    {.spelling = "c", .field = "century", .unit = "century"},
    {.spelling = "cent", .field = "century", .unit = "century"},
    {.spelling = "millennium", .field = "millennium", .unit = "millennium", .keyword = true},
    {.spelling = "millennia", .field = "millennium", .unit = "millennium", .keyword = true},
    {.spelling = "mil", .field = "millennium", .unit = "millennium"},
    {.spelling = "mils", .field = "millennium", .unit = "millennium"},
});

// The date part a spelling (any case) means, or std::nullopt.
std::optional<DatePart> FindDatePart(std::string_view spelling) {
  const std::string lower = AsciiLower(spelling);
  const auto* part = std::ranges::find(kDateParts, lower, &DatePart::spelling);
  return part == kDateParts.end() ? std::nullopt : std::optional(*part);
}

// Whether a spelling (any case) is a date_trunc unit.
bool IsTruncUnit(std::string_view spelling) {
  const std::optional<DatePart> part = FindDatePart(spelling);
  return part.has_value() && !part->unit.empty();
}

// The field of EXTRACT as DuckDB names it: a keyword spelling by its field in lower case
// (EXTRACT(Years ...) is 'year'), any other spelling as written.
std::string ExtractFieldName(std::string_view field) {
  const std::optional<DatePart> part = FindDatePart(field);
  return part.has_value() && part->keyword ? std::string(part->field) : std::string(field);
}

std::string ExprName(const sql::Expr& expr);

// CASE  WHEN ((a = 1)) THEN (b) ELSE NULL END, as DuckDB names it; the simple form as the searched
// one.
std::string CaseName(const sql::CaseExpr& c) {
  std::string out = "CASE ";
  for (const sql::CaseBranch& branch : c.branches) {
    const std::string when = c.operand.has_value() ? std::format("({} = {})", ExprName(**c.operand),
                                                                 ExprName(*branch.when))
                                                   : ExprName(*branch.when);
    out += std::format(" WHEN ({}) THEN ({})", when, ExprName(*branch.then));
  }
  return out + " ELSE " + (c.otherwise.has_value() ? ExprName(**c.otherwise) : "NULL") + " END";
}

bool IsComparison(sql::BinaryOp op) {
  switch (op) {
    case sql::BinaryOp::kEq:
    case sql::BinaryOp::kNe:
    case sql::BinaryOp::kLt:
    case sql::BinaryOp::kLe:
    case sql::BinaryOp::kGt:
    case sql::BinaryOp::kGe:
      return true;
    default:
      return false;
  }
}

// The operator as DuckDB names it (<> is !=).
std::string_view OperatorName(sql::BinaryOp op) {
  return op == sql::BinaryOp::kNe ? "!=" : sql::ToString(op);
}

// The comparison that NOT of `op` is (DuckDB names NOT (a < b) as (a >= b)).
sql::BinaryOp Negated(sql::BinaryOp op) {
  switch (op) {
    case sql::BinaryOp::kEq:
      return sql::BinaryOp::kNe;
    case sql::BinaryOp::kNe:
      return sql::BinaryOp::kEq;
    case sql::BinaryOp::kLt:
      return sql::BinaryOp::kGe;
    case sql::BinaryOp::kLe:
      return sql::BinaryOp::kGt;
    case sql::BinaryOp::kGt:
      return sql::BinaryOp::kLe;
    case sql::BinaryOp::kGe:
      return sql::BinaryOp::kLt;
    default:
      return op;
  }
}

std::string InName(const sql::InExpr& in, bool negated) {
  std::string values;
  for (const sql::Expr& value : in.list) {
    values += (values.empty() ? "" : ", ") + ExprName(value);
  }
  return std::format("({} {}IN ({}))", ExprName(*in.operand), negated ? "NOT " : "", values);
}

// `distinct` named as DuckDB names it, IS NOT DISTINCT FROM where `negated`.
std::string DistinctFromName(const sql::DistinctFromExpr& distinct, bool negated) {
  return std::format("({} IS {}DISTINCT FROM {})", ExprName(*distinct.left), negated ? "NOT " : "",
                     ExprName(*distinct.right));
}

// The IS [NOT] DISTINCT FROM under the NOTs of `expr`, DuckDB folding each NOT into it: `flipped`
// toggles once per NOT. nullptr when there is none.
const sql::DistinctFromExpr* DistinctUnderNots(const sql::Expr& expr, bool& flipped) {
  if (const auto* distinct = std::get_if<sql::DistinctFromExpr>(&expr)) {
    return distinct;
  }
  if (const auto* unary = std::get_if<sql::UnaryExpr>(&expr);
      unary != nullptr && unary->op == sql::UnaryOp::kNot) {
    flipped = !flipped;
    return DistinctUnderNots(*unary->operand, flipped);
  }
  return nullptr;
}

// The comparison `expr` is once DuckDB folds its NOTs in (each NOT flips it), or std::nullopt when
// no comparison is under the NOTs.
struct ComparisonUnderNots {
  const sql::Expr* left;
  sql::BinaryOp op;
  const sql::Expr* right;
};
std::optional<ComparisonUnderNots> FoldNots(const sql::Expr& expr) {
  if (const auto* binary = std::get_if<sql::BinaryExpr>(&expr);
      binary != nullptr && IsComparison(binary->op)) {
    return ComparisonUnderNots{.left = &*binary->left, .op = binary->op, .right = &*binary->right};
  }
  if (const auto* unary = std::get_if<sql::UnaryExpr>(&expr);
      unary != nullptr && unary->op == sql::UnaryOp::kNot) {
    if (auto inner = FoldNots(*unary->operand)) {
      inner->op = Negated(inner->op);
      return inner;
    }
  }
  return std::nullopt;
}

// NOT of `operand` as DuckDB names it: over a comparison (through any NOTs) the flipped
// comparison, over IN a NOT IN, else (NOT x).
std::string NotName(const sql::Expr& operand) {
  if (const auto folded = FoldNots(operand)) {
    return std::format("({} {} {})", ExprName(*folded->left), OperatorName(Negated(folded->op)),
                       ExprName(*folded->right));
  }
  if (const auto* in = std::get_if<sql::InExpr>(&operand); in != nullptr && !in->negated) {
    return InName(*in, /*negated=*/true);
  }
  bool flipped = true;  // the NOT being named
  if (const sql::DistinctFromExpr* distinct = DistinctUnderNots(operand, flipped)) {
    return DistinctFromName(*distinct, distinct->negated != flipped);
  }
  return "(NOT " + ExprName(operand) + ")";
}

// The type of a cast as ToSql writes it: DECIMAL(15, 2).
std::string TypeText(const sql::CastExpr& cast) {
  std::string out = cast.type;
  for (std::size_t i = 0; i < cast.type_params.size(); ++i) {
    out += (i == 0 ? "(" : ", ") + cast.type_params[i];
  }
  return cast.type_params.empty() ? out : out + ")";
}

// A cast's target (ADR 0037's CT1): antb1's type, and the type as DuckDB names it in a result name
// (CAST(x AS "DOUBLE"), CAST(x AS DECIMAL(12, 2))), whatever alias was written (INT is INTEGER).
struct CastTarget {
  LogicalType type;
  std::string name;
};

struct CastTypeName {
  std::string_view written;  // as the parser keeps it, upper case
  LogicalType::Id type;
  std::string_view name;  // DuckDB's
};

constexpr auto kCastTypes = std::to_array<CastTypeName>({
    {.written = "SMALLINT", .type = LogicalType::kSmallInt, .name = "SMALLINT"},
    {.written = "INT2", .type = LogicalType::kSmallInt, .name = "SMALLINT"},
    {.written = "SHORT", .type = LogicalType::kSmallInt, .name = "SMALLINT"},
    {.written = "INTEGER", .type = LogicalType::kInteger, .name = "INTEGER"},
    {.written = "INT", .type = LogicalType::kInteger, .name = "INTEGER"},
    {.written = "INT4", .type = LogicalType::kInteger, .name = "INTEGER"},
    {.written = "SIGNED", .type = LogicalType::kInteger, .name = "INTEGER"},
    {.written = "BIGINT", .type = LogicalType::kBigInt, .name = "BIGINT"},
    {.written = "INT8", .type = LogicalType::kBigInt, .name = "BIGINT"},
    {.written = "LONG", .type = LogicalType::kBigInt, .name = "BIGINT"},
    {.written = "HUGEINT", .type = LogicalType::kHugeInt, .name = "\"HUGEINT\""},
    {.written = "INT128", .type = LogicalType::kHugeInt, .name = "\"HUGEINT\""},
    {.written = "USMALLINT", .type = LogicalType::kUSmallInt, .name = "\"USMALLINT\""},
    {.written = "UINT16", .type = LogicalType::kUSmallInt, .name = "\"USMALLINT\""},
    {.written = "DOUBLE", .type = LogicalType::kDouble, .name = "\"DOUBLE\""},
    {.written = "FLOAT8", .type = LogicalType::kDouble, .name = "\"DOUBLE\""},
    {.written = "VARCHAR", .type = LogicalType::kVarchar, .name = "VARCHAR"},
    {.written = "TEXT", .type = LogicalType::kVarchar, .name = "VARCHAR"},
    {.written = "STRING", .type = LogicalType::kVarchar, .name = "VARCHAR"},
    {.written = "DATE", .type = LogicalType::kDate, .name = "\"DATE\""},
    {.written = "TIMESTAMP", .type = LogicalType::kTimestamp, .name = "TIMESTAMP"},
    {.written = "DATETIME", .type = LogicalType::kTimestamp, .name = "TIMESTAMP"},
    {.written = "BOOLEAN", .type = LogicalType::kBoolean, .name = "BOOLEAN"},
    {.written = "BOOL", .type = LogicalType::kBoolean, .name = "BOOLEAN"},
});

bool IsDecimalName(std::string_view type) { return type == "DECIMAL" || type == "NUMERIC"; }

// Whether antb1 has a type for the cast's target: one of kCastTypes without parameters, or a
// DECIMAL with at most two (whose values CastTargetOf checks).
bool KnownCastTarget(const sql::CastExpr& cast) {
  if (IsDecimalName(cast.type)) {
    return cast.type_params.size() <= 2;
  }
  return cast.type_params.empty() && std::ranges::find(kCastTypes, std::string_view(cast.type),
                                                       &CastTypeName::written) != kCastTypes.end();
}

// The cast's target, std::nullopt where KnownCastTarget is false. A DECIMAL is DECIMAL(18,3) bare
// and DECIMAL(p,0) with one parameter, as in DuckDB; a width outside 1 to 38 or a scale above it
// is DuckDB's bind error.
arrow::Result<std::optional<CastTarget>> CastTargetOf(const sql::CastExpr& cast) {
  if (!KnownCastTarget(cast)) {
    return std::nullopt;
  }
  if (!IsDecimalName(cast.type)) {
    const auto* entry =
        std::ranges::find(kCastTypes, std::string_view(cast.type), &CastTypeName::written);
    return CastTarget{.type = LogicalType(entry->type), .name = std::string(entry->name)};
  }
  if (cast.type_params.empty()) {
    return CastTarget{.type = LogicalType::Decimal(18, 3), .name = "DECIMAL"};
  }
  std::vector<int> params;
  for (const std::string& text : cast.type_params) {
    int value = 0;
    const auto [end, error] = std::from_chars(text.data(), text.data() + text.size(), value);
    if (error != std::errc{} || end != text.data() + text.size()) {
      value = std::numeric_limits<int>::max();  // beyond any width: the range error below
    }
    params.push_back(value);
  }
  const int width = params[0];
  const int scale = params.size() > 1 ? params[1] : 0;
  if (width < 1 || width > int{LogicalType::kMaxDecimalWidth}) {
    return BindError("DECIMAL type width must be between 1 and 38", cast.type_span);
  }
  if (scale > width) {
    return BindError("DECIMAL type scale cannot be greater than width", cast.type_span);
  }
  return CastTarget{
      .type = LogicalType::Decimal(Narrow<std::uint8_t>(width), Narrow<std::uint8_t>(scale)),
      .name = params.size() > 1 ? std::format("DECIMAL({}, {})", width, scale)
                                : std::format("DECIMAL({})", width)};
}

[[noreturn]] void RejectedSubquery();
// The opening of a function call's result name, through to its '(' (defined with the function table
// below, which knows which names DuckDB reserves). One rule for both name builders: ExprNameOf,
// which names a call nested in another expression, and BindFunction, which names one bound as a
// value.
std::string FunctionNameOpening(const sql::FunctionCall& call);

// DuckDB's name of an expression of the binder's subset: (a + 1), -(a), sum((a + 1)); conditions
// as ((a = 1) OR (b != 2) OR (c IN (1, 2))).
struct ExprNameOf {
  std::string operator()(const sql::WindowCall& call) const { return sql::ToSql(sql::Expr(call)); }
  std::string operator()(const sql::ColumnRef& ref) const { return RefName(ref); }
  std::string operator()(const sql::Literal& lit) const {
    if (lit.kind == sql::Literal::Kind::kDate) {
      return "CAST('" + lit.text + "' AS \"DATE\")";
    }
    if (lit.kind == sql::Literal::Kind::kTimestamp) {
      return "CAST('" + lit.text + "' AS TIMESTAMP)";
    }
    return LiteralName(lit);
  }
  std::string operator()(const sql::AggregateCall& call) const { return ResultName(call); }
  std::string operator()(const sql::UnaryExpr& unary) const {
    return unary.op == sql::UnaryOp::kNot ? NotName(*unary.operand)
                                          : "-(" + ExprName(*unary.operand) + ")";
  }
  std::string operator()(const sql::BinaryExpr& binary) const {
    if (binary.op != sql::BinaryOp::kAnd && binary.op != sql::BinaryOp::kOr) {
      return std::format("({} {} {})", ExprName(*binary.left), OperatorName(binary.op),
                         ExprName(*binary.right));
    }
    // A chain of one operator is one list: ((a) OR (b) OR (c)).
    std::vector<const sql::Expr*> chain;
    std::vector<const sql::Expr*> pending{&*binary.right, &*binary.left};
    while (!pending.empty()) {
      const sql::Expr* e = pending.back();
      pending.pop_back();
      const auto* b = std::get_if<sql::BinaryExpr>(e);
      if (b != nullptr && b->op == binary.op) {
        pending.push_back(&*b->right);
        pending.push_back(&*b->left);
      } else {
        chain.push_back(e);
      }
    }
    std::string out;
    for (const sql::Expr* e : chain) {
      out += (out.empty() ? "(" : std::format(" {} ", sql::ToString(binary.op))) + ExprName(*e);
    }
    return out + ")";
  }
  std::string operator()(const sql::LikeExpr& like) const {
    return std::format("({} {} {})", ExprName(*like.operand), like.negated ? "!~~" : "~~",
                       ExprName(*like.pattern));
  }
  std::string operator()(const sql::InExpr& in) const { return InName(in, in.negated); }
  // DuckDB names both negations alike: (NOT (x BETWEEN 1 AND 2)).
  std::string operator()(const sql::BetweenExpr& between) const {
    const std::string name = std::format("({} BETWEEN {} AND {})", ExprName(*between.operand),
                                         ExprName(*between.low), ExprName(*between.high));
    return between.negated ? "(NOT " + name + ")" : name;
  }
  std::string operator()(const sql::IsNullExpr& is_null) const {
    return std::format("({} IS {}NULL)", ExprName(*is_null.operand), is_null.negated ? "NOT " : "");
  }
  std::string operator()(const sql::DistinctFromExpr& distinct) const {
    return DistinctFromName(distinct, distinct.negated);
  }
  std::string operator()(const sql::FunctionCall& call) const {
    std::string args;
    for (const sql::Expr& arg : call.args) {
      args += (args.empty() ? "" : ", ") + ExprName(arg);
    }
    return FunctionNameOpening(call) + args + ")";
  }
  std::string operator()(const sql::CaseExpr& c) const { return CaseName(c); }
  std::string operator()(const sql::ExtractExpr& e) const {
    return std::format("main.date_part('{}', {})", ExtractFieldName(e.field), ExprName(*e.source));
  }
  std::string operator()(const sql::CastExpr& cast) const {
    std::string type = TypeText(cast);
    if (const arrow::Result<std::optional<CastTarget>> target = CastTargetOf(cast); target.ok()) {
      if (const std::optional<CastTarget>& known = *target; known.has_value()) {
        type = known->name;
      }
    }
    return std::format("CAST({} AS {})", ExprName(*cast.operand), type);
  }
  // DuckDB names a subquery by a deparse of it (ADR 0041's decision 11); antb1 by its own unparse,
  // which shows in EXPLAIN and in messages only (divergence D8).
  std::string operator()(const sql::SubqueryExpr& s) const {
    std::string query = "(" + sql::ToSql(*s.query) + ")";
    switch (s.kind) {
      case sql::SubqueryExpr::Kind::kScalar:
        break;
      case sql::SubqueryExpr::Kind::kExists:
        return (s.negated ? "NOT EXISTS " : "EXISTS ") + query;
      case sql::SubqueryExpr::Kind::kIn:
        // The parser gives every IN its operand.
        return (s.operand.has_value() ? ExprName(**s.operand) : std::string()) +
               (s.negated ? " NOT IN " : " IN ") + query;
    }
    return query;
  }
};

std::string ExprName(const sql::Expr& expr) {
  return std::visit(ExprNameOf{}, static_cast<const sql::ExprNode&>(expr));
}

// count_star(), count(x), count(DISTINCT x), sum(x), avg(x), min(x), max(x), sum((x + 1)); an
// alias as written (stddev(x), variance(x)), as DuckDB names it.
std::string ResultName(const sql::AggregateCall& call) {
  std::string name = call.kind == sql::AggKind::kCountStar || !call.arg.has_value()
                         ? "count_star()"
                         : AsciiLower(sql::ToString(call.kind)) + "(" +
                               (call.distinct ? "DISTINCT " : "") + ExprName(**call.arg) + ")";
  if (call.filter) {
    name += " FILTER (WHERE " + ExprName(**call.filter) + ")";
  }
  return name;
}

// ---- expressions the binder does not answer (yet): kUnsupported at their first token ----

struct Rejection {
  SourceSpan span;
  std::string message;
};

// The first construct of a value expression, in source order, that is not a column, a literal
// or (where allowed) an aggregate of a column. `values`: inside a condition of WHERE or of an inner
// ON, where a scalar subquery is a value (ADR 0041's decision 8).
std::optional<Rejection> FirstUnsupported(const sql::Expr& expr, bool values = false,
                                          bool where = false);

// Why a condition (WHERE, HAVING, CASE WHEN) is not one the binder answers, or std::nullopt.
// `values`: one of WHERE or of an inner ON, where a scalar subquery is a value and EXISTS a
// condition (ADR 0041's decision 8).
std::optional<Rejection> RejectCondition(const sql::Expr& expr, bool having, bool values = false);

// Why an IN subquery inside a condition that takes values is not answered, or std::nullopt: the
// rule of a top-level IN conjunct (RejectSubqueryConjunct), for the mark it becomes there.
std::optional<Rejection> RejectInCondition(const sql::SubqueryExpr& s, bool having);

// Whether the expression reads a column (or, `aggregates`, calls an aggregate; or, `subqueries`,
// holds a scalar subquery's value): one that does none of these is a constant.
bool ReadsColumn(const sql::Expr& expr, bool aggregates = false, bool subqueries = false);

// What an argument of a scalar function takes (ADR 0012's function table).
enum class ArgKind : std::uint8_t {
  kVarchar,        // a VARCHAR value
  kInteger,        // a value of an integer type but HUGEINT, computed per row
  kTemporal,       // a TIMESTAMP or a DATE
  kStringLiteral,  // a string literal: a pattern, a replacement, a unit
  kDouble,         // a DOUBLE value
  kNumber,         // a value of an integer type, a DECIMAL or a DOUBLE
  kPrecision,      // a constant integer expression of at least 0, as an INTEGER (round's digits)
};

bool Accepts(ArgKind kind, LogicalType type) {
  switch (kind) {
    case ArgKind::kVarchar:
      return type == LogicalType::kVarchar;
    case ArgKind::kInteger:
      return IsInteger(type) && type != LogicalType::kHugeInt;
    case ArgKind::kTemporal:
      return type == LogicalType::kTimestamp || type == LogicalType::kDate;
    case ArgKind::kDouble:
      return type == LogicalType::kDouble;
    case ArgKind::kNumber:
      return IsNumeric(type) || type == LogicalType::kDecimal;
    case ArgKind::kStringLiteral:
    case ArgKind::kPrecision:
      return false;  // a constant, checked as one where the call is bound
  }
  return false;
}

// One overload of a scalar function the binder answers: the kinds of its arguments in order (the
// first `min_args` of them required), which one is its value -- the argument the kernel reads first
// and a type refusal names -- and its result type, fixed or the value's own. The overloads of one
// name are adjacent rows of kFunctions, share the position of the value and the kinds of the other
// arguments, and are told apart by their arity and the value's type, first match first.
// toDateTime is ClickBench's DuckDB macro, epoch_ms(t * 1000).
struct FunctionOverload {
  std::string_view name;  // lower case, as DuckDB names the result
  Function function;
  std::array<ArgKind, 3> args{};
  std::size_t min_args = 1;
  std::size_t max_args = 1;
  std::size_t value_arg = 0;
  std::optional<LogicalType::Id> result;  // std::nullopt: the value's type
  std::string_view refused_name;          // the function as a refusal of the value's type names it
  std::string_view needs;                 // the value's types as that refusal names them
  bool reserved_name = false;  // DuckDB qualifies and quotes a function whose name it reserves
  // A number the value does not take is unsupported (DuckDB has an overload for it that antb1
  // lacks), not a bind error.
  bool other_numbers_unsupported = false;
  // Any other type of value is unsupported (DuckDB casts it), not a bind error.
  bool other_types_unsupported = false;
  // Every argument is a value of the kind args[0] names, and there may be any number of them from
  // min_args on (max_args is kAnyNumber).
  bool variadic = false;

  [[nodiscard]] bool TakesArgs(std::size_t n) const { return n >= min_args && n <= max_args; }
  // The kind of argument i, which TakesArgs admits.
  [[nodiscard]] ArgKind KindAt(std::size_t i) const { return variadic ? args[0] : args.at(i); }
};

constexpr std::size_t kAnyNumber = std::numeric_limits<std::size_t>::max();

constexpr auto kFunctions = std::to_array<FunctionOverload>({
    {.name = "strlen",
     .function = Function::kStrlen,
     .args = {ArgKind::kVarchar},
     .result = LogicalType::kBigInt,
     .refused_name = "strlen",
     .needs = "a VARCHAR"},
    {.name = "regexp_replace",
     .function = Function::kRegexpReplace,
     .args = {ArgKind::kVarchar, ArgKind::kStringLiteral, ArgKind::kStringLiteral},
     .min_args = 3,
     .max_args = 3,
     .result = LogicalType::kVarchar,
     .refused_name = "regexp_replace",
     .needs = "a VARCHAR"},
    {.name = "todatetime",
     .function = Function::kEpochMs,
     .args = {ArgKind::kInteger},
     .result = LogicalType::kTimestamp,
     .refused_name = "toDateTime",
     .needs = "an integer (seconds)"},
    {.name = "date_trunc",
     .function = Function::kDateTrunc,
     .args = {ArgKind::kStringLiteral, ArgKind::kTemporal},
     .min_args = 2,
     .max_args = 2,
     .value_arg = 1,
     .result = LogicalType::kTimestamp,
     .refused_name = "date_trunc",
     .needs = "a TIMESTAMP or DATE"},
    // substring's start and length are evaluated per row, so a column or an expression stands
    // where every other function takes a string literal. DuckDB reserves the name `substring`, so
    // it names the result main."substring"(...) where it names substr(...) plainly.
    {.name = "substring",
     .function = Function::kSubstring,
     .args = {ArgKind::kVarchar, ArgKind::kInteger, ArgKind::kInteger},
     .min_args = 2,
     .max_args = 3,
     .result = LogicalType::kVarchar,
     .refused_name = "substring",
     .needs = "a VARCHAR",
     .reserved_name = true},
    {.name = "substr",
     .function = Function::kSubstring,
     .args = {ArgKind::kVarchar, ArgKind::kInteger, ArgKind::kInteger},
     .min_args = 2,
     .max_args = 3,
     .result = LogicalType::kVarchar,
     .refused_name = "substr",
     .needs = "a VARCHAR"},
    // round of a DOUBLE (ADR 0037's FN2), with or without a precision. DuckDB's overloads for a
    // DECIMAL (a DECIMAL) and an integer type (that type) are unsupported here.
    {.name = "round",
     .function = Function::kRound,
     .args = {ArgKind::kDouble},
     .result = LogicalType::kDouble,
     .refused_name = "round",
     .needs = "a DOUBLE",
     .other_numbers_unsupported = true},
    {.name = "round",
     .function = Function::kRound,
     .args = {ArgKind::kDouble, ArgKind::kPrecision},
     .min_args = 2,
     .max_args = 2,
     .result = LogicalType::kDouble,
     .refused_name = "round",
     .needs = "a DOUBLE",
     .other_numbers_unsupported = true},
    // abs of any number, in its own type (ADR 0037's FN3).
    {.name = "abs",
     .function = Function::kAbs,
     .args = {ArgKind::kNumber},
     .refused_name = "abs",
     .needs = "a number"},
    // upper and lower of a VARCHAR (ADR 0037's FN4), with DuckDB's aliases ucase and lcase.
    {.name = "upper",
     .function = Function::kUpper,
     .args = {ArgKind::kVarchar},
     .result = LogicalType::kVarchar,
     .refused_name = "upper",
     .needs = "a VARCHAR"},
    {.name = "ucase",
     .function = Function::kUpper,
     .args = {ArgKind::kVarchar},
     .result = LogicalType::kVarchar,
     .refused_name = "ucase",
     .needs = "a VARCHAR"},
    {.name = "lower",
     .function = Function::kLower,
     .args = {ArgKind::kVarchar},
     .result = LogicalType::kVarchar,
     .refused_name = "lower",
     .needs = "a VARCHAR"},
    {.name = "lcase",
     .function = Function::kLower,
     .args = {ArgKind::kVarchar},
     .result = LogicalType::kVarchar,
     .refused_name = "lcase",
     .needs = "a VARCHAR"},
    // concat of VARCHAR values (ADR 0037's FN5): a NULL value is skipped, so the result is never
    // NULL. DuckDB casts a value of any other type to VARCHAR; antb1 does not yet.
    {.name = "concat",
     .function = Function::kConcat,
     .args = {ArgKind::kVarchar},
     .max_args = kAnyNumber,
     .result = LogicalType::kVarchar,
     .refused_name = "concat",
     .needs = "a VARCHAR",
     .other_types_unsupported = true,
     .variadic = true},
});

// COALESCE(value, ...), which the binder answers as a CASE (ADR 0037's NL5), not a Function.
// Unquoted only: DuckDB's COALESCE is an operator, and "coalesce"(...) a function it does not have.
bool IsCoalesce(const sql::FunctionCall& call) {
  return !call.quoted && AsciiLower(call.name) == "coalesce";
}

// The overloads of the function `call` names, adjacent in kFunctions; none for a function the
// binder does not answer.
std::span<const FunctionOverload> FindFunction(const sql::FunctionCall& call) {
  const std::string name = AsciiLower(call.name);
  const auto* first = std::ranges::find(kFunctions, name, &FunctionOverload::name);
  const auto* last = std::find_if(first, kFunctions.end(),
                                  [&name](const FunctionOverload& o) { return o.name != name; });
  return {first, last};
}

// The fewest and the most arguments any overload of a function takes.
std::pair<std::size_t, std::size_t> ArityRange(std::span<const FunctionOverload> overloads) {
  std::size_t least = std::numeric_limits<std::size_t>::max();
  std::size_t most = 0;
  for (const FunctionOverload& o : overloads) {
    least = std::min(least, o.min_args);
    most = std::max(most, o.max_args);
  }
  return {least, most};
}

// The first overload that takes `n` arguments, or nullptr.
const FunctionOverload* WithArity(std::span<const FunctionOverload> overloads, std::size_t n) {
  const auto found =
      std::ranges::find_if(overloads, [n](const FunctionOverload& o) { return o.TakesArgs(n); });
  return found == overloads.end() ? nullptr : &*found;
}

// DuckDB re-serializes a function's name and quotes it only where the identifier needs quoting,
// which is a property of the name and not of the call: `strlen` is plain however it was written
// (`"strlen"` and `"STRLEN"` included), while `substring` -- a word DuckDB reserves -- is
// main."substring" when the call was written unquoted and "substring" when it was quoted, lower
// case either way, since DuckDB resolves a quoted function name case-insensitively.
std::string FunctionNameOpening(const sql::FunctionCall& call) {
  if (IsCoalesce(call)) {
    return "COALESCE(";  // an operator to DuckDB, named in upper case however it is written
  }
  const std::span<const FunctionOverload> overloads = FindFunction(call);
  if (overloads.empty() || !overloads.front().reserved_name) {
    return AsciiLower(call.name) + "(";
  }
  const std::string_view name = overloads.front().name;
  return call.quoted ? std::format("\"{}\"(", name) : std::format("main.\"{}\"(", name);
}

struct ReadsColumnOf {
  bool operator()(const sql::WindowCall& /*call*/) const { return true; }
  bool aggregates = false;
  bool subqueries = false;

  bool operator()(const sql::ColumnRef& /*column*/) const { return true; }
  bool operator()(const sql::Literal& /*lit*/) const { return false; }
  bool operator()(const sql::AggregateCall& /*call*/) const { return aggregates; }
  bool operator()(const sql::UnaryExpr& unary) const {
    return ReadsColumn(*unary.operand, aggregates, subqueries);
  }
  bool operator()(const sql::BinaryExpr& binary) const {
    return ReadsColumn(*binary.left, aggregates, subqueries) ||
           ReadsColumn(*binary.right, aggregates, subqueries);
  }
  bool operator()(const sql::LikeExpr& like) const {
    return ReadsColumn(*like.operand, aggregates, subqueries) ||
           ReadsColumn(*like.pattern, aggregates, subqueries);
  }
  bool operator()(const sql::InExpr& in) const {
    return ReadsColumn(*in.operand, aggregates, subqueries);
  }
  bool operator()(const sql::BetweenExpr& between) const {
    return ReadsColumn(*between.operand, aggregates, subqueries) ||
           ReadsColumn(*between.low, aggregates, subqueries) ||
           ReadsColumn(*between.high, aggregates, subqueries);
  }
  bool operator()(const sql::IsNullExpr& is_null) const {
    return ReadsColumn(*is_null.operand, aggregates, subqueries);
  }
  bool operator()(const sql::DistinctFromExpr& distinct) const {
    return ReadsColumn(*distinct.left, aggregates, subqueries) ||
           ReadsColumn(*distinct.right, aggregates, subqueries);
  }
  bool operator()(const sql::FunctionCall& call) const {
    return std::ranges::any_of(
        call.args, [this](const sql::Expr& a) { return ReadsColumn(a, aggregates, subqueries); });
  }
  bool operator()(const sql::CaseExpr& c) const {
    const auto reads = [this](const sql::Expr& e) {
      return ReadsColumn(e, aggregates, subqueries);
    };
    return (c.operand.has_value() && reads(**c.operand)) ||
           (c.otherwise.has_value() && reads(**c.otherwise)) ||
           std::ranges::any_of(c.branches, [&](const sql::CaseBranch& b) {
             return reads(*b.when) || reads(*b.then);
           });
  }
  bool operator()(const sql::ExtractExpr& e) const {
    return ReadsColumn(*e.source, aggregates, subqueries);
  }
  bool operator()(const sql::CastExpr& cast) const {
    return ReadsColumn(*cast.operand, aggregates, subqueries);
  }
  // A subquery's own block reads its own columns, which are no columns of this one; a correlated
  // reference would be, and ADR 0023's U-series revisits this when it answers one. Its IN operand
  // belongs to this block, though, and a subquery's value -- a scalar's, an EXISTS's, an IN's mark
  // -- is an operand where `subqueries` (ADR 0041's decisions 9 and 13: `(q) > 5` is no comparison
  // of two literals, nor is a CASE over an EXISTS or over `2 IN (q)`).
  bool operator()(const sql::SubqueryExpr& s) const {
    return subqueries ||
           (s.operand.has_value() && ReadsColumn(**s.operand, aggregates, subqueries));
  }
};

bool ReadsColumn(const sql::Expr& expr, bool aggregates, bool subqueries) {
  return std::visit(ReadsColumnOf{.aggregates = aggregates, .subqueries = subqueries},
                    static_cast<const sql::ExprNode&>(expr));
}

void CollectRefs(const sql::Expr& expr, std::vector<const sql::ColumnRef*>& out);

bool IsGroupingCall(const sql::FunctionCall& call);

// Every column reference of an expression, in query order; nothing is resolved or bound. With
// `aggregate_args_only`, only those inside the argument of an aggregate call or of GROUPING(),
// which DuckDB reads in the block's scope: an aggregate's never as a select alias, GROUPING()'s as
// one only where the block groups by that alias as a bare key (a GROUPING() of an alias, which
// antb1 refuses in any case).
struct CollectRefsOf {
  void operator()(const sql::WindowCall& call) const {
    for (const sql::Expr* child : sql::WindowOperands(call)) {
      CollectRefs(*child, out);
    }
  }
  std::vector<const sql::ColumnRef*>& out;
  bool aggregate_args_only = false;

  void Recurse(const sql::Expr& e) const {
    std::visit(*this, static_cast<const sql::ExprNode&>(e));
  }

  void operator()(const sql::ColumnRef& column) const {
    if (!aggregate_args_only) {
      out.push_back(&column);
    }
  }
  void operator()(const sql::Literal& /*lit*/) const {}
  void operator()(const sql::AggregateCall& call) const {
    if (call.arg.has_value()) {
      CollectRefs(**call.arg, out);  // every reference of the argument
    }
    if (call.filter) {
      CollectRefs(**call.filter, out);
    }
  }
  void operator()(const sql::UnaryExpr& unary) const { Recurse(*unary.operand); }
  void operator()(const sql::BinaryExpr& binary) const {
    Recurse(*binary.left);
    Recurse(*binary.right);
  }
  void operator()(const sql::LikeExpr& like) const {
    Recurse(*like.operand);
    Recurse(*like.pattern);
  }
  void operator()(const sql::InExpr& in) const {
    Recurse(*in.operand);
    for (const sql::Expr& value : in.list) {
      Recurse(value);
    }
  }
  void operator()(const sql::BetweenExpr& between) const {
    Recurse(*between.operand);
    Recurse(*between.low);
    Recurse(*between.high);
  }
  void operator()(const sql::IsNullExpr& is_null) const { Recurse(*is_null.operand); }
  void operator()(const sql::DistinctFromExpr& distinct) const {
    Recurse(*distinct.left);
    Recurse(*distinct.right);
  }
  void operator()(const sql::FunctionCall& call) const {
    for (const sql::Expr& arg : call.args) {
      if (aggregate_args_only && IsGroupingCall(call)) {
        CollectRefs(arg, out);  // every reference of the argument, as an aggregate's
      } else {
        Recurse(arg);
      }
    }
  }
  void operator()(const sql::CaseExpr& c) const {
    if (c.operand.has_value()) {
      Recurse(**c.operand);
    }
    for (const sql::CaseBranch& branch : c.branches) {
      Recurse(*branch.when);
      Recurse(*branch.then);
    }
    if (c.otherwise.has_value()) {
      Recurse(**c.otherwise);
    }
  }
  void operator()(const sql::ExtractExpr& e) const { Recurse(*e.source); }
  void operator()(const sql::CastExpr& cast) const { Recurse(*cast.operand); }
  // Only its IN operand: the refs inside its block resolve in that block's own scope.
  void operator()(const sql::SubqueryExpr& s) const {
    if (s.operand.has_value()) {
      Recurse(**s.operand);
    }
  }
};

void CollectRefs(const sql::Expr& expr, std::vector<const sql::ColumnRef*>& out) {
  std::visit(CollectRefsOf{.out = out}, static_cast<const sql::ExprNode&>(expr));
}

void CollectAggregateInputRefs(const sql::AggregateCall& call,
                               std::vector<const sql::ColumnRef*>& out) {
  if (call.arg) {
    CollectRefs(**call.arg, out);
  }
  if (call.filter) {
    CollectRefs(**call.filter, out);
  }
}

// The column references inside the arguments of an expression's aggregate and GROUPING() calls.
void CollectAggregateArgRefs(const sql::Expr& expr, std::vector<const sql::ColumnRef*>& out) {
  std::visit(CollectRefsOf{.out = out, .aggregate_args_only = true},
             static_cast<const sql::ExprNode&>(expr));
}

std::optional<Rejection> FirstUnsupportedIn(const std::vector<sql::Expr>& exprs,
                                            bool values = false, bool where = false) {
  for (const sql::Expr& e : exprs) {
    if (auto r = FirstUnsupported(e, values, where)) {
      return r;
    }
  }
  return std::nullopt;
}

constexpr const char* kConditionsOnly =
    " is only supported in conditions (WHERE, HAVING and CASE WHEN)";

// GROUPING(...) or its alias GROUPING_ID(...) (ADR 0038), unquoted: which keys a row's set lacks.
bool IsGroupingCall(const sql::FunctionCall& call) {
  if (call.quoted) {
    return false;
  }
  const std::string name = AsciiLower(call.name);
  return name == "grouping" || name == "grouping_id";
}

std::optional<sql::AggKind> WindowAggregate(const sql::WindowCall& call) {
  for (const sql::AggKind kind :
       {sql::AggKind::kCount, sql::AggKind::kSum, sql::AggKind::kAvg, sql::AggKind::kMin,
        sql::AggKind::kMax, sql::AggKind::kStddevSamp, sql::AggKind::kStddev,
        sql::AggKind::kStddevPop, sql::AggKind::kVarSamp, sql::AggKind::kVariance,
        sql::AggKind::kVarPop}) {
    if (AsciiLower(call.name) == AsciiLower(sql::ToString(kind))) {
      return kind == sql::AggKind::kCount && call.star ? sql::AggKind::kCountStar : kind;
    }
  }
  return std::nullopt;
}

std::optional<Rejection> DeferredWindow(const sql::WindowCall& call) {
  const auto refuse = [](SourceSpan span, std::string message) {
    return Rejection{.span = span, .message = std::move(message)};
  };
  if (call.quantifier != sql::WindowQuantifier::kOmitted) {
    return refuse(call.quantifier_span, "W10a: window ALL/DISTINCT is not supported");
  }
  if (call.direction != sql::WindowDirection::kOmitted) {
    return refuse(call.direction_span, "W9d: NTH_VALUE direction is not supported");
  }
  if (call.null_treatment != sql::WindowNullTreatment::kOmitted) {
    return refuse(call.null_treatment_span, "W9c: window null treatment is not supported");
  }
  const sql::WindowSpec& spec = call.specification;
  if (spec.kind != sql::WindowSpec::Kind::kInline) {
    return refuse(spec.name_span, "W7: named window resolution and inheritance is not supported");
  }
  const std::string name = AsciiLower(call.name);
  const bool ranking = name == "rank" || name == "row_number";
  if (name == "dense_rank" || name == "percent_rank" || name == "cume_dist" || name == "ntile") {
    return refuse(call.name_span, "W5: this ranking function is not supported");
  }
  if (name == "lead" || name == "lag") {
    return refuse(call.name_span, "W9a: navigation windows are not supported");
  }
  if (name == "first_value" || name == "last_value" || name == "nth_value") {
    return refuse(call.name_span, "W9b: frame value functions are not supported");
  }
  if (name == "fill") {
    return refuse(call.name_span, "WX3: fill is not supported");
  }
  if (!ranking && !WindowAggregate(call)) {
    return refuse(call.name_span, "W11h: this window function is not supported");
  }
  if (spec.frame) {
    const sql::WindowFrame& frame = *spec.frame;
    if (frame.exclusion != sql::WindowExclusion::kOmitted) {
      return refuse(frame.exclusion_span, "W8d: window frame exclusions are not supported");
    }
    const bool prefix = frame.start.kind == sql::WindowBoundKind::kUnboundedPreceding &&
                        (!frame.end || frame.end->kind == sql::WindowBoundKind::kCurrentRow);
    if (frame.unit == sql::WindowFrameUnit::kGroups) {
      return refuse(frame.span, "W8c: GROUPS frames are not supported");
    }
    if (frame.unit == sql::WindowFrameUnit::kRange) {
      return refuse(frame.span, prefix ? "W6: RANGE peer prefixes are not supported"
                                       : "W8b: general RANGE frames are not supported");
    }
    if (!prefix || ranking) {
      return refuse(frame.span, "W8a: this ROWS frame is not supported");
    }
  } else if (!ranking && !spec.order_by.empty()) {
    return refuse(spec.order_by.front().span,
                  "W6: ordered aggregates with omitted frames require RANGE peers");
  }
  for (const sql::Expr* operand : sql::WindowOperands(call)) {
    if (call.filter && operand == &**call.filter) {
      continue;
    }
    if (const auto* subquery = std::get_if<sql::SubqueryExpr>(operand);
        subquery != nullptr && subquery->kind != sql::SubqueryExpr::Kind::kScalar) {
      return refuse(subquery->op_span, "W11b: BOOLEAN window operands are not supported");
    }
  }
  if (WindowAggregate(call) && !call.star && call.args.size() == 1 &&
      !ReadsColumn(call.args.front(), /*aggregates=*/true)) {
    return refuse(call.args.front().span(),
                  "W11a: constant window aggregate arguments are not supported");
  }
  return std::nullopt;
}

// Invalid placement/nesting wins over deferred support, including programmatically built ASTs.
arrow::Status ValidateWindows(const sql::Expr& expr, bool allowed, bool aggregate = false,
                              bool window = false) {
  const auto* call = std::get_if<sql::WindowCall>(&expr);
  if (call != nullptr) {
    if (!allowed || aggregate || window) {
      return BindError(
          "window functions are only allowed in SELECT and ORDER BY and cannot be nested",
          call->span);
    }
    const std::string name = AsciiLower(call->name);
    const bool value_function = name == "lead" || name == "lag" || name == "first_value" ||
                                name == "last_value" || name == "nth_value";
    if ((call->direction != sql::WindowDirection::kOmitted && name != "nth_value") ||
        (call->null_treatment != sql::WindowNullTreatment::kOmitted && !value_function) ||
        ((call->filter || call->quantifier != sql::WindowQuantifier::kOmitted) &&
         (name == "rank" || name == "row_number" || value_function))) {
      return BindError("invalid modifier on window function " + call->name, call->span);
    }
    const auto kind = WindowAggregate(*call);
    if ((kind && ((call->star && *kind != sql::AggKind::kCountStar) ||
                  (!call->star && call->args.size() != 1))) ||
        ((name == "rank" || name == "row_number") && (call->star || !call->args.empty()))) {
      return BindError("invalid arguments to window function " + call->name, call->span);
    }
  }
  const bool ordinary = std::holds_alternative<sql::AggregateCall>(expr);
  for (const sql::Expr* child : sql::ChildExpressions(expr)) {
    ARROW_RETURN_NOT_OK(
        ValidateWindows(*child, allowed, aggregate || ordinary, window || call != nullptr));
  }
  return arrow::Status::OK();
}

bool FilterConstant(const sql::Expr& expr) {
  const auto* literal = std::get_if<sql::Literal>(&expr);
  return literal != nullptr && (literal->kind == sql::Literal::Kind::kBoolean ||
                                literal->kind == sql::Literal::Kind::kNull);
}

bool IsTrueFilterLiteral(const sql::Expr& filter) {
  const auto* literal = std::get_if<sql::Literal>(&filter);
  return literal != nullptr && literal->kind == sql::Literal::Kind::kBoolean &&
         literal->text == "true";
}

struct FirstUnsupportedOf {
  std::optional<Rejection> operator()(const sql::WindowCall& call) const {
    if (auto refusal = DeferredWindow(call)) {
      return refusal;
    }
    for (const sql::Expr* child : sql::WindowOperands(call)) {
      const bool filter = call.filter && child == &**call.filter;
      if (filter && FilterConstant(*child)) {
        continue;
      }
      auto refusal = filter ? RejectCondition(*child, /*having=*/true, /*values=*/true)
                            : FirstUnsupported(*child, values, where);
      if (refusal) {
        if (!refusal->message.starts_with('W')) {
          const std::string owner = refusal->message.contains("conditions") ? "W11b" : "W11e";
          refusal->message = owner + ": " + refusal->message;
        }
        return refusal;
      }
    }
    return std::nullopt;
  }
  bool values = false;  // see FirstUnsupported
  bool where = false;   // see FirstUnsupported

  // A qualified name is no rejection: the scope resolves it among the bindings it names, and says
  // so when none does (rules 1 to 3 of ADR 0022).
  std::optional<Rejection> operator()(const sql::ColumnRef& /*column*/) const {
    return std::nullopt;
  }
  std::optional<Rejection> operator()(const sql::Literal& /*lit*/) const { return std::nullopt; }
  std::optional<Rejection> operator()(const sql::AggregateCall& call) const {
    if (call.filter) {
      if (!FilterConstant(**call.filter)) {
        if (auto refusal = RejectCondition(**call.filter, /*having=*/false, /*values=*/true)) {
          return refusal;
        }
      }
    }
    if (!call.arg.has_value()) {
      return std::nullopt;
    }
    if (const sql::ColumnRef* column = call.arg_column()) {
      return (*this)(*column);
    }
    const sql::Expr& arg = **call.arg;
    // A subquery's value with a column in an aggregate's argument is one of the values mode's (ADR
    // 0041's SQ2b), bound per row; one that reads no column waits for constant arguments, unless
    // the aggregate stands in a WHERE or ON, where the binder refuses every aggregate (decision
    // 23).
    if (auto r = FirstUnsupported(arg, values, where)) {
      return r;
    }
    if (!where && !ReadsColumn(arg)) {
      if (HoldsSubquery(arg)) {
        return Rejection{.span = arg.span(),
                         .message = "an aggregate of subquery values alone is not supported"};
      }
      return Rejection{.span = arg.span(),
                       .message = std::string("constant aggregate arguments are not supported") +
                                  (call.kind == sql::AggKind::kCount ? " (use COUNT(*))" : "")};
    }
    return std::nullopt;
  }
  std::optional<Rejection> operator()(const sql::UnaryExpr& unary) const {
    if (unary.op == sql::UnaryOp::kNegate) {
      return FirstUnsupported(*unary.operand, values, where);
    }
    return Rejection{.span = unary.op_span, .message = std::string("NOT") + kConditionsOnly};
  }
  std::optional<Rejection> operator()(const sql::BinaryExpr& binary) const {
    if (auto r = FirstUnsupported(*binary.left, values, where)) {
      return r;
    }
    std::string message;
    switch (binary.op) {
      case sql::BinaryOp::kAdd:
      case sql::BinaryOp::kSubtract:
      case sql::BinaryOp::kMultiply:
      case sql::BinaryOp::kDivide:
      case sql::BinaryOp::kIntegerDivide:
      case sql::BinaryOp::kModulo:
        return FirstUnsupported(*binary.right, values, where);
      case sql::BinaryOp::kAnd:
        message = std::string("AND") + kConditionsOnly;
        break;
      case sql::BinaryOp::kOr:
        message = std::string("OR") + kConditionsOnly;
        break;
      default:
        message = "comparisons are only supported in conditions (WHERE, HAVING and CASE WHEN)";
        break;
    }
    return Rejection{.span = binary.op_span, .message = std::move(message)};
  }
  std::optional<Rejection> operator()(const sql::LikeExpr& like) const {
    if (auto r = FirstUnsupported(*like.operand, values, where)) {
      return r;
    }
    return Rejection{.span = like.op_span, .message = std::string("LIKE") + kConditionsOnly};
  }
  std::optional<Rejection> operator()(const sql::InExpr& in) const {
    if (auto r = FirstUnsupported(*in.operand, values, where)) {
      return r;
    }
    return Rejection{.span = in.op_span, .message = std::string("IN") + kConditionsOnly};
  }
  std::optional<Rejection> operator()(const sql::BetweenExpr& between) const {
    if (auto r = FirstUnsupported(*between.operand, values, where)) {
      return r;
    }
    return Rejection{.span = between.op_span, .message = std::string("BETWEEN") + kConditionsOnly};
  }
  std::optional<Rejection> operator()(const sql::IsNullExpr& is_null) const {
    if (auto r = FirstUnsupported(*is_null.operand, values, where)) {
      return r;
    }
    return Rejection{
        .span = is_null.op_span,
        .message = std::string(is_null.negated ? "IS NOT NULL" : "IS NULL") + kConditionsOnly};
  }
  std::optional<Rejection> operator()(const sql::DistinctFromExpr& distinct) const {
    if (auto r = FirstUnsupported(*distinct.left, values, where)) {
      return r;
    }
    if (auto r = FirstUnsupported(*distinct.right, values, where)) {
      return r;
    }
    return Rejection{
        .span = distinct.op_span,
        .message = std::string(distinct.negated ? "IS NOT DISTINCT FROM" : "IS DISTINCT FROM") +
                   kConditionsOnly};
  }
  std::optional<Rejection> operator()(const sql::FunctionCall& call) const {
    if (IsCoalesce(call)) {
      return FirstUnsupportedIn(call.args, values, where);  // any values (ADR 0037's NL5)
    }
    if (IsGroupingCall(call)) {
      return FirstUnsupportedIn(call.args, values, where);  // the keys it reads (ADR 0038)
    }
    const std::span<const FunctionOverload> overloads = FindFunction(call);
    if (overloads.empty()) {
      return Rejection{.span = call.name_span,
                       .message = std::format(
                           "function {}() is not supported (only COUNT, SUM, "
                           "AVG, MIN, MAX, STRLEN, REGEXP_REPLACE, TODATETIME, "
                           "DATE_TRUNC, SUBSTRING, ROUND, ABS, UPPER, LOWER, CONCAT and COALESCE)",
                           Clip(call.name))};
    }
    if (overloads.front().function == Function::kRegexpReplace && call.args.size() == 4) {
      // DuckDB's options argument ('g', 'i', ...): valid there, not here.
      return Rejection{.span = call.args[3].span(),
                       .message =
                           "regexp_replace() with options (a fourth argument) is not "
                           "supported"};
    }
    const FunctionOverload* spec = WithArity(overloads, call.args.size());
    if (spec == nullptr) {
      return std::nullopt;  // a bind error (the binder reports the arity), as in DuckDB
    }
    for (std::size_t i = 0; i < call.args.size(); ++i) {
      // Only a literal argument is checked here; a value's type is checked where the call is bound.
      if (i != spec->value_arg && spec->KindAt(i) == ArgKind::kStringLiteral &&
          !std::holds_alternative<sql::Literal>(call.args[i])) {
        return Rejection{
            .span = call.args[i].span(),
            .message = spec->value_arg == 0
                           ? std::format("the arguments of {}() after the first must be string "
                                         "literals",
                                         spec->name)
                           : std::format("the unit of {}() must be a string literal", spec->name)};
      }
      if (const auto* unit = std::get_if<sql::Literal>(&call.args[i]);
          spec->function == Function::kDateTrunc && i == 0 && unit != nullptr &&
          unit->kind == sql::Literal::Kind::kString && !IsTruncUnit(unit->text)) {
        return Rejection{.span = unit->span,
                         .message = std::format("date_trunc() with the unit '{}' is not supported "
                                                "(docs/sql-subset.md lists the units)",
                                                Clip(unit->text))};
      }
      // The evaluator wraps a pattern that is not anchored at ^ as ^(\C*?)(pattern) and shifts the
      // replacement's groups by two (exec/compute.cc): \8 and \9 would pass RE2's \9, and \Q
      // would quote the ')'. Rejected for every pattern, anchored or not, so that which form the
      // evaluator picks stays invisible.
      const auto* lit = std::get_if<sql::Literal>(&call.args[i]);
      if (spec->function == Function::kRegexpReplace && i > 0 && lit != nullptr) {
        const std::string_view escapes = i == 1 ? "Q" : "89";
        for (std::size_t j = 0; j + 1 < lit->text.size(); ++j) {
          if (lit->text[j] != '\\') {
            continue;
          }
          if (escapes.contains(lit->text[j + 1])) {
            return Rejection{
                .span = call.args[i].span(),
                .message = std::format("regexp_replace() with \\{} in the {} is not "
                                       "supported",
                                       lit->text[j + 1], i == 1 ? "pattern" : "replacement")};
          }
          ++j;  // the escaped character
        }
      }
      if (auto r = FirstUnsupported(call.args[i], values, where)) {
        return r;
      }
    }
    return std::nullopt;
  }
  // CASE: its values as value expressions, its conditions as those of HAVING (an aggregate is an
  // operand; the binder rejects it where the scope has none); CASE x WHEN v as x = v.
  std::optional<Rejection> operator()(const sql::CaseExpr& c) const {
    if (c.operand.has_value()) {
      if (auto r = FirstUnsupported(**c.operand, values, where)) {
        return r;
      }
    }
    for (const sql::CaseBranch& branch : c.branches) {
      if (c.operand.has_value()) {
        const sql::Expr equal(sql::BinaryExpr{.op = sql::BinaryOp::kEq,
                                              .left = sql::Box<sql::Expr>(**c.operand),
                                              .right = sql::Box<sql::Expr>(*branch.when),
                                              .op_span = branch.when->span(),
                                              .span = branch.when->span()});
        if (auto r = RejectCondition(equal, /*having=*/true, values)) {
          return r;
        }
      } else if (auto r = RejectCondition(*branch.when, /*having=*/true, values)) {
        return r;
      }
      if (auto r = FirstUnsupported(*branch.then, values, where)) {
        return r;
      }
    }
    if (c.otherwise.has_value()) {
      return FirstUnsupported(**c.otherwise, values, where);
    }
    return std::nullopt;
  }
  std::optional<Rejection> operator()(const sql::ExtractExpr& e) const {
    if (const auto part = FindDatePart(e.field); !part.has_value() || part->field.empty()) {
      return Rejection{.span = e.field_span,
                       .message = std::format("EXTRACT of {} is not supported (docs/sql-subset.md "
                                              "lists the fields)",
                                              Clip(e.field))};
    }
    return FirstUnsupported(*e.source, values, where);
  }
  // Every cast that FoldDateCasts left (all but CAST('YYYY-MM-DD' AS DATE)): to a type antb1 has
  // (ADR 0037's CT1), whose operands the binder then checks.
  std::optional<Rejection> operator()(const sql::CastExpr& cast) const {
    if (cast.try_cast) {
      return Rejection{.span = cast.op_span, .message = "TRY_CAST is not supported"};
    }
    if (auto r = FirstUnsupported(*cast.operand, values, where)) {
      return r;
    }
    if (!KnownCastTarget(cast)) {
      return Rejection{.span = cast.type_span,
                       .message = std::format("CAST to {} is not supported", Clip(TypeText(cast)))};
    }
    return std::nullopt;
  }
  // Every subquery in an expression, which the grammar parses from roadmap PR S4b on (ADR 0022).
  // This is the one place the forms are refused, so the condition walk and every binder visitor
  // meet only what it admits: the top-level forms AsSubqueryConjunct intercepts (roadmap PR J5's
  // IN, NOT IN and scalar comparison, ADR 0023's correlated EXISTS, ADR 0041's SQ4a), and, where a
  // condition takes values (`values`: WHERE, an inner ON and HAVING, ADR 0041's SQ1), a scalar
  // subquery as a value and EXISTS as a condition (RejectConditionOf), which BindInputOf,
  // BindOutputOf and BindConditionOf bind. The span is the operator, as a FROM item's connector is.
  std::optional<Rejection> operator()(const sql::SubqueryExpr& s) const {
    switch (s.kind) {
      case sql::SubqueryExpr::Kind::kScalar:
        if (values) {
          return std::nullopt;  // a value in a condition (ADR 0041's SQ1); its block is checked as
                                // a block
        }
        return Rejection{.span = s.op_span, .message = "a scalar subquery is not supported"};
      case sql::SubqueryExpr::Kind::kIn:
        return Rejection{.span = s.op_span, .message = "IN (subquery) is not supported"};
      case sql::SubqueryExpr::Kind::kExists:
        // EXISTS as a value: as a condition it never reaches this walk, a top-level conjunct
        // (AsSubqueryConjunct, ADR 0023's U2 and ADR 0041's SQ4a) and, where a condition takes
        // values, one under AND, OR, NOT and CASE WHEN (RejectConditionOf) alike.
        return Rejection{.span = s.op_span, .message = "EXISTS (subqueries) is not supported here"};
    }
    return Rejection{.span = s.span, .message = "a subquery is not supported"};
  }
};

std::optional<Rejection> FirstUnsupported(const sql::Expr& expr, bool values, bool where) {
  return std::visit(FirstUnsupportedOf{.values = values, .where = where},
                    static_cast<const sql::ExprNode&>(expr));
}

arrow::Status Reject(const Rejection& r) {
  return UnsupportedError(r.message + std::string(sql::kUnsupportedHint), r.span);
}

// A value expression (a select, GROUP BY or ORDER BY item, an aggregate argument): kUnsupported
// unless it is a column, a literal or an aggregate of a column -- or, in values mode, an
// uncorrelated subquery's value among them (ADR 0041's SQ2).
arrow::Status CheckValue(const sql::Expr& expr, bool values = false) {
  if (auto r = FirstUnsupported(expr, values)) {
    return Reject(*r);
  }
  return arrow::Status::OK();
}

// operand BETWEEN low AND high as its two comparisons, operand >= low and operand <= high, each
// spanning the BETWEEN (a negation stays with the caller).
std::array<sql::Expr, 2> BetweenComparisons(const sql::BetweenExpr& between) {
  const auto comparison = [&](sql::BinaryOp op, const sql::Expr& bound) {
    return sql::Expr(sql::BinaryExpr{.op = op,
                                     .left = sql::Box<sql::Expr>(*between.operand),
                                     .right = sql::Box<sql::Expr>(bound),
                                     .op_span = between.op_span,
                                     .span = between.span});
  };
  return {comparison(sql::BinaryOp::kGe, *between.low),
          comparison(sql::BinaryOp::kLe, *between.high)};
}

// Whether `expr` is a constant integer expression the binder folds (FoldConstant), overflowing or
// not.
bool IsConstantInteger(const sql::Expr& expr);
// A constant integer expression, or a quotient of numeric literals (ADR 0037's CT4): a constant
// that a comparison, a bound or an IN list folds into the literal of its value (FoldConstant).
bool IsFoldableConstant(const sql::Expr& expr);

// IS [NOT] DISTINCT FROM with a constant side (ADR 0037's OJ5b) as the conditions it means, each
// never NULL as it is: against NULL, IS [NOT] NULL; against a value c, `x = c AND x IS NOT NULL` or
// `x <> c OR x IS NULL`. std::nullopt when neither side is a literal or a folded constant
// (RejectCondition refuses both being one).
std::optional<sql::Expr> LoweredDistinctFrom(const sql::DistinctFromExpr& distinct,
                                             const auto& reads_group) {
  const auto constant = [&](const sql::Expr& side) {
    return (std::holds_alternative<sql::Literal>(side) || IsFoldableConstant(side)) &&
           !reads_group(side);
  };
  const bool right_constant = constant(*distinct.right);
  if (!right_constant && !constant(*distinct.left)) {
    return std::nullopt;
  }
  const sql::Expr& operand = right_constant ? *distinct.left : *distinct.right;
  const sql::Expr& value = right_constant ? *distinct.right : *distinct.left;
  const auto is_null = [&](bool negated) {
    return sql::Expr(sql::IsNullExpr{.operand = sql::Box<sql::Expr>(operand),
                                     .negated = negated,
                                     .op_span = distinct.op_span,
                                     .span = distinct.span});
  };
  const auto* literal = std::get_if<sql::Literal>(&value);
  if (literal != nullptr && literal->kind == sql::Literal::Kind::kNull) {
    return is_null(/*negated=*/!distinct.negated);
  }
  const sql::Expr compared(
      sql::BinaryExpr{.op = distinct.negated ? sql::BinaryOp::kEq : sql::BinaryOp::kNe,
                      .left = sql::Box<sql::Expr>(right_constant ? operand : value),
                      .right = sql::Box<sql::Expr>(right_constant ? value : operand),
                      .op_span = distinct.op_span,
                      .span = distinct.span});
  return sql::Expr(
      sql::BinaryExpr{.op = distinct.negated ? sql::BinaryOp::kAnd : sql::BinaryOp::kOr,
                      .left = sql::Box<sql::Expr>(compared),
                      .right = sql::Box<sql::Expr>(is_null(distinct.negated)),
                      .op_span = distinct.op_span,
                      .span = distinct.span});
}

std::optional<sql::Expr> LoweredDistinctFrom(const sql::DistinctFromExpr& distinct) {
  return LoweredDistinctFrom(distinct, [](const sql::Expr&) { return false; });
}

// Whether `stmt` aggregates every row it reads rather than projecting them (Shape::kGlobal when it
// also has no GROUP BY).
bool IsAggregateQuery(const sql::SelectStatement& stmt);

// DuckDB's limit on the grouping sets of one GROUP BY.
constexpr std::size_t kMaxGroupingSets = 65535;

// Whether `stmt` has a GROUP BY: a plain list or one in grouping-set syntax (ADR 0038). The test
// for a grouped block, so that a ROLLUP's block is never taken for an ungrouped one.
bool HasGroupBy(const sql::SelectStatement& stmt) {
  return !stmt.group_by.empty() || !stmt.grouping.empty();
}

// Whether the query groups by any key: a GROUP BY of empty grouping sets alone (GROUP BY (),
// GROUPING SETS ((), ())) groups by none.
bool HasGroupingKeys(const sql::SelectStatement& stmt) {
  return !stmt.group_by.empty() || !sql::GroupingExprs(stmt.grouping).empty();
}

// `expr` as a scalar subquery -- `(query)` used as a value -- or nullptr when it is anything else.
const sql::SubqueryExpr* AsScalarSubquery(const sql::Expr& expr) {
  const auto* subquery = std::get_if<sql::SubqueryExpr>(&expr);
  return subquery != nullptr && subquery->kind == sql::SubqueryExpr::Kind::kScalar ? subquery
                                                                                   : nullptr;
}

constexpr std::string_view kOtherConditions =
    "conditions other than comparisons, [NOT] LIKE, [NOT] IN, [NOT] BETWEEN, AND, OR and NOT are "
    "not supported";
constexpr std::string_view kThisCondition = "this condition is not supported";

// Why a WHERE (or, with `having`, HAVING) condition is not one the binder answers, or std::nullopt
// when it is (AsComparison / AsHavingComparison accept it, or a conjunction of such).
struct RejectConditionOf {
  std::optional<Rejection> operator()(const sql::WindowCall& call) const {
    return Rejection{.span = call.span, .message = "window result is not a condition"};
  }
  const sql::Expr& expr;  // the condition
  bool having = false;
  bool values = false;  // see RejectCondition

  // An operand reads a column or calls an aggregate; the other side of a comparison is then an
  // operand too, or a literal. Outside HAVING the parser admits an aggregate only in a WHERE or ON
  // inside a subquery that a HAVING encloses, and the binder judges it (ADR 0041's decision 23).
  bool IsOperand(const sql::Expr& e) const { return ReadsColumn(e, /*aggregates=*/true, values); }

  // The sides of a comparison: each supported, one reading a column, and the other a column's
  // value too, a literal or a constant the binder folds.
  std::optional<Rejection> ComparisonSides(const sql::Expr& left, const sql::Expr& right) const {
    if (auto r = FirstUnsupported(left, values, !having)) {
      return r;
    }
    if (auto r = FirstUnsupported(right, values, !having)) {
      return r;
    }
    if (!IsOperand(left) && !IsOperand(right)) {
      return Rejection{.span = right.span(),
                       .message = "comparisons between two literals are not supported"};
    }
    for (const sql::Expr* side : {&left, &right}) {
      if (!IsOperand(*side) && !std::holds_alternative<sql::Literal>(*side) &&
          !IsFoldableConstant(*side)) {
        return Rejection{.span = side->span(),
                         .message =
                             "a constant expression in a comparison is not supported "
                             "(only integer literals under +, - and * and a quotient of "
                             "two numbers are folded)"};
      }
    }
    return std::nullopt;
  }
  std::string_view OperandKind() const { return having ? "a column or an aggregate" : "a column"; }

  // `expr` is no condition the binder answers: the first construct in it that is not supported
  // anywhere, else `message`, at the whole of `expr`.
  std::optional<Rejection> NotACondition(std::string_view message) const {
    if (auto r = FirstUnsupported(expr, values, !having)) {
      return r;
    }
    return Rejection{.span = expr.span(), .message = std::string(message)};
  }

  std::optional<Rejection> operator()(const sql::ColumnRef& /*column*/) const {
    return NotACondition(kOtherConditions);
  }
  std::optional<Rejection> operator()(const sql::Literal& /*lit*/) const {
    return NotACondition(kOtherConditions);
  }
  std::optional<Rejection> operator()(const sql::AggregateCall& /*call*/) const {
    return NotACondition(kOtherConditions);
  }
  std::optional<Rejection> operator()(const sql::UnaryExpr& unary) const {
    if (unary.op == sql::UnaryOp::kNot) {
      return RejectCondition(*unary.operand, having, values);
    }
    return NotACondition(kOtherConditions);
  }
  std::optional<Rejection> operator()(const sql::BinaryExpr& binary) const {
    switch (binary.op) {
      case sql::BinaryOp::kAnd:
      case sql::BinaryOp::kOr:
        if (auto r = RejectCondition(*binary.left, having, values)) {
          return r;
        }
        return RejectCondition(*binary.right, having, values);
      case sql::BinaryOp::kEq:
      case sql::BinaryOp::kNe:
      case sql::BinaryOp::kLt:
      case sql::BinaryOp::kLe:
      case sql::BinaryOp::kGt:
      case sql::BinaryOp::kGe:
        return ComparisonSides(*binary.left, *binary.right);
      default:  // arithmetic
        break;
    }
    return NotACondition(kOtherConditions);
  }
  std::optional<Rejection> operator()(const sql::LikeExpr& like) const {
    if (auto r = FirstUnsupported(*like.operand, values, !having)) {
      return r;
    }
    if (!IsOperand(*like.operand)) {
      return Rejection{.span = like.operand->span(),
                       .message = std::format("LIKE needs {} on the left", OperandKind())};
    }
    if (std::holds_alternative<sql::Literal>(*like.pattern)) {
      return std::nullopt;
    }
    if (auto r = FirstUnsupported(*like.pattern)) {
      return r;
    }
    return Rejection{.span = like.pattern->span(),
                     .message =
                         "LIKE with a column or an aggregate as the pattern is not "
                         "supported"};
  }
  std::optional<Rejection> operator()(const sql::InExpr& in) const {
    if (auto r = FirstUnsupported(*in.operand, values, !having)) {
      return r;
    }
    if (!IsOperand(*in.operand)) {
      return Rejection{.span = in.operand->span(),
                       .message = std::format("IN needs {} on the left", OperandKind())};
    }
    // An IN list of one subquery, which is what a second pair of parentheses reads: `values` and
    // the PIVOT family are names in an expression, so a '(' opens a nested query only before a
    // reserved query word (divergence D21). DuckDB reads `IN ((query))` as an IN subquery instead,
    // which is a divergence of its own (ADR 0022's J5): its own message, since the IN subquery it
    // looks like is answered and this is not.
    if (in.list.size() == 1) {
      if (const auto* only = std::get_if<sql::SubqueryExpr>(&in.list.front());
          only != nullptr && only->kind == sql::SubqueryExpr::Kind::kScalar) {
        return Rejection{.span = only->op_span,
                         .message =
                             "an IN list of one subquery is not supported (write the "
                             "subquery without the second pair of parentheses)"};
      }
    }
    if (auto r = FirstUnsupportedIn(in.list, values, !having)) {
      return r;
    }
    for (const sql::Expr& value : in.list) {
      // A value that reads no column of the block, a subquery's (ADR 0041's SQ1): the list is then
      // an OR of its equalities.
      if (values && !ReadsColumn(value) && HoldsSubquery(value)) {
        continue;
      }
      if (!std::holds_alternative<sql::Literal>(value) && !IsFoldableConstant(value)) {
        return Rejection{.span = value.span(),
                         .message = values ? "only literals, constant integer expressions, "
                                             "quotients of numbers and subquery values that read "
                                             "no column are supported in an IN list"
                                           : "only literals, constant integer expressions and "
                                             "quotients of numbers are supported in an IN list"};
      }
    }
    return std::nullopt;
  }
  // As the two comparisons it means: operand >= low AND operand <= high.
  std::optional<Rejection> operator()(const sql::BetweenExpr& between) const {
    for (const sql::Expr& comparison : BetweenComparisons(between)) {
      if (auto r = RejectCondition(comparison, having, values)) {
        return r;
      }
    }
    return std::nullopt;
  }
  // Of any value: a condition as the operand is refused as a value is ((a = 1) IS NULL).
  std::optional<Rejection> operator()(const sql::IsNullExpr& is_null) const {
    return FirstUnsupported(*is_null.operand, values, !having);
  }
  // As a comparison's sides (ADR 0037's OJ5b): one reads a column; the other may be NULL too.
  std::optional<Rejection> operator()(const sql::DistinctFromExpr& distinct) const {
    return ComparisonSides(*distinct.left, *distinct.right);
  }
  std::optional<Rejection> operator()(const sql::FunctionCall& /*call*/) const {
    return NotACondition(kThisCondition);
  }
  std::optional<Rejection> operator()(const sql::CaseExpr& /*c*/) const {
    return NotACondition(kThisCondition);
  }
  std::optional<Rejection> operator()(const sql::ExtractExpr& /*e*/) const {
    return NotACondition(kThisCondition);
  }
  std::optional<Rejection> operator()(const sql::CastExpr& /*cast*/) const {
    return NotACondition(kThisCondition);
  }
  // A subquery is a condition DuckDB answers, so NotACondition's FirstUnsupported gives the
  // message: the form itself is what is unsupported, not its use as a condition. EXISTS is a
  // condition in a WHERE or inner-ON condition under AND, OR, NOT and CASE WHEN (ADR 0041's SQ1),
  // and so is IN, through a null-aware mark join (SQ7), with the probe a top-level IN conjunct
  // takes; a scalar subquery there is a value, which is no condition.
  std::optional<Rejection> operator()(const sql::SubqueryExpr& s) const {
    if (values && s.kind == sql::SubqueryExpr::Kind::kExists) {
      return std::nullopt;
    }
    if (values && s.kind == sql::SubqueryExpr::Kind::kIn) {
      return RejectInCondition(s, having);
    }
    return NotACondition(kThisCondition);
  }
};

std::optional<Rejection> RejectCondition(const sql::Expr& expr, bool having, bool values) {
  return std::visit(RejectConditionOf{.expr = expr, .having = having, .values = values},
                    static_cast<const sql::ExprNode&>(expr));
}

// One top-level conjunct that is a subquery form the binder answers (ADR 0022's J5): `x IN
// (query)`, `x NOT IN (query)` and `x <op> (query)` in either order, and an IN under any number of
// NOTs, whose parity it folds with the IN's own (ADR 0041's SQ7b): `NOT (x NOT IN (query))` and
// `NOT NOT (x IN (query))` are IN, exactly in three-valued logic, since NOT NOT p is p and a
// conjunct keeps only TRUE. EXISTS takes one NOT: a NOT NOT EXISTS is a mark's (SQ8).
//
// Syntactic only, and the single place that decides: CheckConjunct checks exactly what this
// accepts by the form's own rule (RejectSubqueryConjunct) -- where a condition takes values (ADR
// 0041's SQ1), an IN form alone, since a scalar or EXISTS form is a condition with values like any
// other there -- and the binder intercepts exactly what this accepts, so the two cannot disagree.
struct SubqueryConjunct {
  const sql::SubqueryExpr* subquery = nullptr;
  // kIn: its left-hand side. kScalar: the other side of the comparison, which may be a literal or
  // a constant expression rather than an operand.
  const sql::Expr* other = nullptr;
  bool negated = false;  // kIn: NOT IN, in either of its two spellings

  [[nodiscard]] bool scalar() const { return subquery->kind == sql::SubqueryExpr::Kind::kScalar; }
  // EXISTS and NOT EXISTS (ADR 0023's U2), whose conjunct is the subquery itself: `other` is null,
  // and `negated` is NOT EXISTS.
  [[nodiscard]] bool exists() const { return subquery->kind == sql::SubqueryExpr::Kind::kExists; }
};

std::optional<SubqueryConjunct> AsSubqueryConjunct(const sql::Expr& conjunct) {
  // A comparison with a scalar subquery on exactly one side, in either order. One with a subquery
  // on both sides is AsSubqueryPair's, which a condition that takes values answers.
  if (const auto* binary = std::get_if<sql::BinaryExpr>(&conjunct);
      binary != nullptr && IsComparison(binary->op)) {
    const auto* left = AsScalarSubquery(*binary->left);
    const auto* right = AsScalarSubquery(*binary->right);
    if ((left == nullptr) != (right == nullptr)) {
      return SubqueryConjunct{.subquery = left != nullptr ? left : right,
                              .other = left != nullptr ? &*binary->right : &*binary->left};
    }
    return std::nullopt;
  }
  const sql::Expr* form = &conjunct;
  int nots = 0;
  for (const auto* unary = std::get_if<sql::UnaryExpr>(form);
       unary != nullptr && unary->op == sql::UnaryOp::kNot;
       unary = std::get_if<sql::UnaryExpr>(form)) {
    form = &*unary->operand;
    ++nots;
  }
  const bool negated = nots % 2 == 1;
  const auto* subquery = std::get_if<sql::SubqueryExpr>(form);
  if (subquery == nullptr) {
    return std::nullopt;
  }
  if (subquery->kind == sql::SubqueryExpr::Kind::kExists) {
    // The conjunct is the subquery itself, so there is no other side; the parser writes NOT EXISTS
    // as a kExists node with `negated`, and a written NOT over it negates again.
    if (nots > 1) {
      return std::nullopt;
    }
    return SubqueryConjunct{
        .subquery = subquery, .other = nullptr, .negated = negated != subquery->negated};
  }
  if (subquery->kind != sql::SubqueryExpr::Kind::kIn) {
    return std::nullopt;
  }
  ANTB1_CHECK(subquery->operand.has_value());  // the parser writes no kIn node without one
  return SubqueryConjunct{
      .subquery = subquery, .other = &**subquery->operand, .negated = negated != subquery->negated};
}

// A comparison of two scalar subqueries, each a direct operand: `(q1) <op> (q2)` (ADR 0041's SQ1).
std::optional<std::pair<const sql::SubqueryExpr*, const sql::SubqueryExpr*>> AsSubqueryPair(
    const sql::Expr& conjunct) {
  const auto* binary = std::get_if<sql::BinaryExpr>(&conjunct);
  if (binary == nullptr || !IsComparison(binary->op)) {
    return std::nullopt;
  }
  const sql::SubqueryExpr* left = AsScalarSubquery(*binary->left);
  const sql::SubqueryExpr* right = AsScalarSubquery(*binary->right);
  if (left == nullptr || right == nullptr) {
    return std::nullopt;
  }
  return std::pair{left, right};
}

// Whether two subquery expressions are written alike, whatever their spans: the key of ADR 0041's
// decision 10, by which a subquery binds once per slot.
bool SameSubquery(const sql::SubqueryExpr& a, const sql::SubqueryExpr& b) {
  return a.kind == b.kind && a.negated == b.negated &&
         a.operand.has_value() == b.operand.has_value() &&
         (!a.operand.has_value() || sql::EqualIgnoringSpans(**a.operand, **b.operand)) &&
         sql::EqualIgnoringSpans(*a.query, *b.query);
}

// An operator as messages name it: UNION, UNION ALL, INTERSECT ALL and so on.
std::string SetOperatorName(sql::SetOp op, bool all) {
  return std::string(sql::ToString(op)) + (all ? " ALL" : "");
}

// A compound as messages name it, by its tree's root operator, with its article: "a UNION ALL",
// "an EXCEPT".
std::string CompoundName(const sql::SelectStatement& compound) {
  const sql::SetTree tree = sql::SetOperationTree(compound);
  return (tree.op == sql::SetOp::kUnion ? "a " : "an ") + SetOperatorName(tree.op, tree.all);
}

// Why an accepted shape is still not answered, or std::nullopt when it is, as far as the shape
// alone tells: what depends on whether the subquery reads an enclosing block is checked once its
// block is bound (Binder::BindSubqueryBlock, and GateCorrelatedExists for an EXISTS block).
//
// The IN form's probe is any operand a condition with values takes (ADR 0041's SQ7b): a column, an
// aggregate, a constant, or an expression holding a subquery's value; a construct that is
// unsupported anywhere is refused first. Its query may be a set operation whose arms read no
// enclosing block (ADR 0036's X6), which BindSubqueryBlock checks once bound. CheckConjunct passes
// IN forms alone: a scalar or EXISTS form is a condition with values like any other.
std::optional<Rejection> RejectSubqueryConjunct(const SubqueryConjunct& form, bool having) {
  ANTB1_CHECK(form.subquery->kind == sql::SubqueryExpr::Kind::kIn);
  return FirstUnsupported(*form.other, /*values=*/true, /*where=*/!having);
}

std::optional<Rejection> RejectInCondition(const sql::SubqueryExpr& s, bool having) {
  ANTB1_CHECK(s.operand.has_value());  // the parser writes no kIn node without one
  return RejectSubqueryConjunct(
      SubqueryConjunct{.subquery = &s, .other = &**s.operand, .negated = s.negated}, having);
}

arrow::Result<std::shared_ptr<Table>> ResolveTable(const sql::TableRef& ref,
                                                   const Catalog& catalog) {
  if (ref.kind == sql::TableRef::Kind::kPath) {
    auto table = catalog.OpenPath(ref.name);
    if (!table.ok()) {
      if (table.status().IsNotImplemented()) {
        return UnsupportedError(table.status().message(), ref.span);
      }
      return table.status();  // I/O errors keep their code (exit 3)
    }
    return table;
  }
  auto table = catalog.Find(ref.name);
  if (!table) {
    return BindError("table '" + ref.name + "' does not exist", ref.span);
  }
  return table;
}

arrow::Result<LogicalType> AggregateType(const sql::AggregateCall& call, const BoundColumn& arg) {
  switch (call.kind) {
    case sql::AggKind::kCountStar:
    case sql::AggKind::kCount:
      return LogicalType::kBigInt;
    case sql::AggKind::kSum:
    case sql::AggKind::kAvg:
      // DuckDB's AVG of a DATE or TIMESTAMP is a TIMESTAMP.
      if (call.kind == sql::AggKind::kAvg &&
          (arg.type == LogicalType::kDate || arg.type == LogicalType::kTimestamp)) {
        return LogicalType::kTimestamp;
      }
      // DuckDB's SUM of a DECIMAL(p,s) is DECIMAL(38,s), exact; its AVG is DOUBLE (ADR 0021).
      if (arg.type == LogicalType::kDecimal) {
        return call.kind == sql::AggKind::kSum
                   ? LogicalType::Decimal(LogicalType::kMaxDecimalWidth, arg.type.scale())
                   : LogicalType::kDouble;
      }
      if (!IsNumeric(arg.type)) {
        return BindError(std::format("{} needs a numeric column, but '{}' is {}",
                                     ToString(ToPlan(call.kind)), arg.name, ToString(arg.type)),
                         call.span);
      }
      // Integer SUM is exact in 128 bits (HUGEINT), like DuckDB; AVG is always DOUBLE.
      return call.kind == sql::AggKind::kSum && IsInteger(arg.type) ? LogicalType::kHugeInt
                                                                    : LogicalType::kDouble;
    case sql::AggKind::kMin:
    case sql::AggKind::kMax:
      break;
    case sql::AggKind::kStddevSamp:
    case sql::AggKind::kStddev:
    case sql::AggKind::kStddevPop:
    case sql::AggKind::kVarSamp:
    case sql::AggKind::kVariance:
    case sql::AggKind::kVarPop:
      // DuckDB's variance family takes DOUBLE, any other number cast to it (ADR 0037's AG2).
      if (!IsNumeric(arg.type) && arg.type != LogicalType::kDecimal) {
        return BindError(std::format("{} needs a numeric column, but '{}' is {}",
                                     sql::ToString(call.kind), arg.name, ToString(arg.type)),
                         call.span);
      }
      return LogicalType::kDouble;
  }
  return arg.type;
}

constexpr std::string_view kInvalidTimestamp = "invalid timestamp";
constexpr std::string_view kTimestampForm = "YYYY-MM-DD[ HH:MM[:SS[.fraction]]]";

std::string_view LiteralKind(const sql::Literal& lit) {
  switch (lit.kind) {
    case sql::Literal::Kind::kInteger:
    case sql::Literal::Kind::kDecimal:
      return "a number";
    case sql::Literal::Kind::kString:
      return "a string";
    case sql::Literal::Kind::kDate:
      return "a DATE literal";
    case sql::Literal::Kind::kTimestamp:
      return "a TIMESTAMP literal";
    case sql::Literal::Kind::kNull:
      return "NULL";
    case sql::Literal::Kind::kBoolean:
      return "a BOOLEAN literal";
  }
  return "a literal";
}

// `column [NOT] LIKE 'pattern'`: a VARCHAR column and a string pattern (DuckDB rejects LIKE on
// other types). A pattern of only % holds for every value: LIKE folds to IS NOT NULL, NOT LIKE to
// FALSE.
arrow::Result<Predicate> BindLike(const sql::Comparison& cmp, const BoundColumn& column) {
  const sql::Literal& lit = cmp.literal;
  const bool negated = cmp.op == sql::CompareOp::kNotLike;
  if (column.type != LogicalType::kVarchar) {
    return BindError(std::format("{} needs a VARCHAR column, but '{}' is {}",
                                 negated ? "NOT LIKE" : "LIKE", column.name, ToString(column.type)),
                     cmp.column.span);
  }
  if (lit.kind != sql::Literal::Kind::kString) {
    return BindError(std::format("the pattern of {} must be a string literal ('...')",
                                 negated ? "NOT LIKE" : "LIKE"),
                     lit.span);
  }
  Predicate p{.kind = negated ? Predicate::Kind::kNotLike : Predicate::Kind::kLike,
              .column = column,
              .op = CompareOp::kEq,
              .constant = Constant{.type = LogicalType::kVarchar, .value = lit.text},
              .span = cmp.span};
  if (!lit.text.empty() && std::ranges::all_of(lit.text, [](char c) { return c == '%'; })) {
    p.kind = negated ? Predicate::Kind::kFalse : Predicate::Kind::kIsNotNull;
    if (negated) {
      p.column.reset();  // no row passes, whatever the column holds
    }
  }
  return p;
}

arrow::Result<Predicate> BindEquality(const sql::Comparison& cmp, const BoundColumn& column,
                                      PlannerTrace* trace, bool stored_as_float,
                                      bool as_double = false);

// `column [NOT] IN (v1, ...)`: each value is bound as `column = v` (the same typing and exact
// folding); a value no column value can equal is dropped. With no value left, IN is FALSE and
// NOT IN is IS NOT NULL (NULL still rejects the row). DuckDB gives the list one type: with a
// number it types as DOUBLE every number is a double, so each value is then bound as that DOUBLE
// would be. A DECIMAL column then compares in DOUBLE with every value (ADR 0021 rule 11), and the
// list is DOUBLE for any number DuckDB types so (DuckDbTypesAsDouble). Other columns look for an
// exponent or a decimal of more than 38 digits: an integer column folds the nearest doubles
// exactly (divergence D7), and a FLOAT column takes no FLOAT literals.
arrow::Result<Predicate> BindIn(const sql::Comparison& cmp, const BoundColumn& column,
                                PlannerTrace* trace, bool stored_as_float) {
  const bool negated = cmp.op == sql::CompareOp::kNotIn;
  Predicate p{.kind = negated ? Predicate::Kind::kNotIn : Predicate::Kind::kIn,
              .column = column,
              .op = CompareOp::kEq,
              .constant = {},
              .values = {},
              .span = cmp.span};
  const bool decimal = column.type == LogicalType::kDecimal;
  const bool as_double = std::ranges::any_of(cmp.list, [decimal, trace](const sql::Literal& value) {
    if (value.kind != sql::Literal::Kind::kInteger && value.kind != sql::Literal::Kind::kDecimal) {
      return false;
    }
    return decimal ? DuckDbTypesAsDouble(value.text, value.negative, trace)
                   : IsApproximateNumber(value.text);
  });
  for (const sql::Literal& value : cmp.list) {
    const sql::Comparison equal{.column = cmp.column,
                                .op = sql::CompareOp::kEq,
                                .literal = value,
                                .list = {},
                                .span = cmp.span};
    ARROW_ASSIGN_OR_RAISE(const Predicate one,
                          BindEquality(equal, column, trace, stored_as_float, as_double));
    if (one.kind == Predicate::Kind::kCompare) {
      p.values.push_back(one.constant);
    }
  }
  if (p.values.empty()) {
    p.kind = negated ? Predicate::Kind::kIsNotNull : Predicate::Kind::kFalse;
    if (!negated) {
      p.column.reset();  // no row passes, whatever the column holds
    }
  }
  return p;
}

// `stored_as_float`: the column holds FLOAT values (widened to DOUBLE), which DuckDB compares in
// FLOAT.
arrow::Result<Predicate> BindComparison(const sql::Comparison& cmp, const BoundColumn& column,
                                        PlannerTrace* trace, bool stored_as_float) {
  if (cmp.op == sql::CompareOp::kLike || cmp.op == sql::CompareOp::kNotLike) {
    return BindLike(cmp, column);
  }
  if (cmp.op == sql::CompareOp::kIn || cmp.op == sql::CompareOp::kNotIn) {
    return BindIn(cmp, column, trace, stored_as_float);
  }
  return BindEquality(cmp, column, trace, stored_as_float);
}

// `column <op> literal`, with the literal folded exactly into the column's type. `as_double`: a
// number is read as DuckDB reads a DOUBLE-typed one, even when it is not written that way (an IN
// list with such a number). A DECIMAL column compared in DOUBLE keeps a DOUBLE constant, which the
// executor compares with the column's values converted as DuckDB converts them.
arrow::Result<Predicate> BindEquality(const sql::Comparison& cmp, const BoundColumn& column,
                                      PlannerTrace* trace, bool stored_as_float, bool as_double) {
  const sql::Literal& lit = cmp.literal;
  const auto mismatch = [&](std::string_view hint) {
    return BindError(std::format("cannot compare {} column '{}' with {}; {}", ToString(column.type),
                                 column.name, LiteralKind(lit), hint),
                     lit.span);
  };
  const bool number =
      lit.kind == sql::Literal::Kind::kInteger || lit.kind == sql::Literal::Kind::kDecimal;
  if (number && DuckDbTypesAsBigNum(lit.text, lit.negative, trace)) {
    if (column.type == LogicalType::kDecimal) {
      return BindError("Cannot compare DECIMAL and BIGNUM - an explicit cast is required",
                       lit.span);
    }
    if (column.type == LogicalType::kDouble) {
      return UnsupportedError("BIGNUM literals in floating-point comparisons are not supported",
                              lit.span);
    }
  }
  Predicate p{.kind = Predicate::Kind::kCompare,
              .column = column,
              .op = ToPlan(cmp.op),
              .constant = Constant{.type = column.type, .value = Int128{0}},
              .span = cmp.span};
  switch (column.type.id()) {
    case LogicalType::kSmallInt:
    case LogicalType::kInteger:
    case LogicalType::kBigInt:
    case LogicalType::kUSmallInt:
    case LogicalType::kHugeInt: {
      if (!number) {
        return mismatch("write a number without quotes");
      }
      std::optional<ExactNumber> exact;
      if (as_double || IsApproximateNumber(lit.text)) {
        // DuckDB reads it as a DOUBLE: compare with the nearest double, exactly (divergence D7).
        const auto value = ParseDoubleLiteral(lit.text, lit.negative);
        exact = value.has_value() ? std::optional(ExactNumberOf(*value)) : std::nullopt;
      } else {
        exact = ParseExactNumber(lit.text, lit.negative);
      }
      if (!exact.has_value()) {
        return BindError("invalid number " + Clip(lit.text), lit.span);
      }
      const FoldedComparison folded =
          FoldIntegerComparison(p.op, *exact, RangeOf(column.type), trace);
      p.kind = folded.kind;
      p.op = folded.op;
      p.constant.value = folded.value;
      if (folded.kind == Predicate::Kind::kFalse) {
        p.column.reset();  // no row passes, whatever the column holds
      }
      return p;
    }
    case LogicalType::kDecimal: {
      if (!number) {
        return mismatch("write a number without quotes");
      }
      // A number DuckDB types as DOUBLE (an exponent, a decimal of more than 38 digits, an integer
      // outside -2^127 to 2^128 - 1), or any number of an IN list with one, is compared in DOUBLE,
      // not folded: the literal as DuckDB converts it to DOUBLE, the column as DuckDB converts a
      // DECIMAL (ADR 0021 rules 8 and 11), so `p = 1e-1` holds for 0.10.
      if (as_double || DuckDbTypesAsDouble(lit.text, lit.negative, trace)) {
        const auto value = DuckDbDoubleOf(lit.text, lit.negative, trace);
        if (!value.has_value()) {
          return BindError("invalid number " + Clip(lit.text), lit.span);
        }
        p.constant = Constant{.type = LogicalType::kDouble, .value = *value};
        return p;
      }
      // The literal in the column's scale, folded exactly like an integer literal into an integer
      // column: 1.5 in DECIMAL(15,2) is 150, and x <= 12.345 is x <= 12.34 (ADR 0021 rule 11). An
      // integer literal beyond the type folds to a constant, where DuckDB fails to cast one of more
      // than 38 - s digits to its capped common type DECIMAL(38,s) (divergence D13).
      const auto exact = ParseExactNumber(lit.text, lit.negative, column.type.scale());
      if (!exact.has_value()) {
        return BindError("invalid number " + Clip(lit.text), lit.span);
      }
      const FoldedComparison folded =
          FoldIntegerComparison(p.op, *exact, RangeOf(column.type), trace);
      p.kind = folded.kind;
      p.op = folded.op;
      p.constant.value = folded.value;
      if (folded.kind == Predicate::Kind::kFalse) {
        p.column.reset();
      }
      return p;
    }
    case LogicalType::kDouble: {
      if (!number) {
        return mismatch("write a number without quotes");
      }
      // Rounded to the nearest double, as DuckDB compares a DOUBLE column with a number; a decimal
      // literal is DuckDB's DECIMAL, converted as DuckDB converts one (ADR 0021 rule 8).
      const auto value = ParseDoubleLiteral(lit.text, lit.negative);
      if (!value.has_value()) {
        return BindError("invalid number " + Clip(lit.text), lit.span);
      }
      p.constant.value = *value;
      if (const auto decimal = ParseDecimalLiteral(lit.text, lit.negative)) {
        p.constant.value =
            DuckDbDecimalToDouble(decimal->unscaled, decimal->type.width(), decimal->type.scale());
      }
      // A FLOAT column: DuckDB casts an integer or DECIMAL literal to FLOAT and compares in FLOAT.
      // Widening that float to double is exact and keeps the order, so comparing the widened
      // column with it gives DuckDB's answer.
      if (!as_double && stored_as_float) {
        if (const auto f = DuckDbFloatOf(lit.text, lit.negative, trace)) {
          p.constant.value = static_cast<double>(*f);
        }
      }
      return p;
    }
    case LogicalType::kVarchar:
      if (lit.kind != sql::Literal::Kind::kString) {
        return mismatch("write a string literal ('...')");
      }
      p.constant.value = lit.text;
      return p;
    case LogicalType::kBoolean:
      return UnsupportedError("comparing a condition is not supported", cmp.span);
    case LogicalType::kTimestamp: {
      // A string or TIMESTAMP literal is the timestamp it spells, a DATE literal its midnight (as
      // DuckDB casts them); compared exactly.
      if (number) {
        return mismatch("write a timestamp as TIMESTAMP 'YYYY-MM-DD HH:MM:SS'");
      }
      std::optional<int64_t> micros;
      if (lit.kind == sql::Literal::Kind::kDate) {
        if (const auto days = ParseDate(lit.text)) {
          micros = int64_t{*days} * 86'400'000'000;
        }
      } else {
        micros = ParseTimestamp(lit.text);
      }
      if (!micros.has_value()) {
        return BindError(
            std::string(kInvalidTimestamp) + " '" + Clip(lit.text) + "': expected " +
                std::string(lit.kind == sql::Literal::Kind::kDate ? "YYYY-MM-DD" : kTimestampForm),
            lit.span);
      }
      p.constant.value = Int128{*micros};
      return p;
    }
    case LogicalType::kDate: {
      if (number) {
        return mismatch("write a date as DATE 'YYYY-MM-DD'");
      }
      if (lit.kind == sql::Literal::Kind::kTimestamp) {
        return UnsupportedError(std::format("comparing the DATE '{}' with a TIMESTAMP literal is "
                                            "not supported",
                                            Clip(column.name)),
                                lit.span);
      }
      const auto days = ParseDate(lit.text);
      if (!days.has_value()) {
        return BindError("invalid date '" + Clip(lit.text) + "': expected YYYY-MM-DD", lit.span);
      }
      p.constant.value = Int128{*days};
      return p;
    }
  }
  return p;
}

// What a select item is: a plain column, an aggregate call, a constant or any other expression.
enum class ItemKind : std::uint8_t { kColumn, kAggregate, kConstant, kExpression };

// How DuckDB's ORDER BY finds an un-aliased column item by name, before any FROM column. DuckDB
// aliases a reference spelled otherwise than its column is declared (`t.K` for `k`) by the declared
// name, which its alias step then finds in any case, the last alias winning (FindOrderAlias). A
// star's column and a reference spelled as declared it finds by the declared name in that case
// only, and only when one item carries it (its select-list step, OnlyTheSelectListResolves).
struct ImplicitName {
  std::string name;    // the declared name
  bool alias = false;  // a reference spelled otherwise: an alias
};

// Where a star of an EXISTS block stands, which ADR 0023 checks but does not expand (but under a
// DISTINCT, whose rows its columns are): its first column's position as DuckDB counts them
// (0-based, every such star at its full width), and its width, which ORDER BY positions still
// count (PositionOf).
struct UnexpandedStar {
  std::size_t position = 0;
  std::size_t width = 0;
  // Its columns, which a grouped or aggregate EXISTS block still checks (CheckGrouped, and the
  // plain-column rule of BindSelectList): an uncorrelated EXISTS reads any block (ADR 0041's
  // decision 5), and DuckDB binds its star.
  std::vector<ColumnId> ids;
  std::vector<std::string> names;
  SourceSpan span;
};

struct SelectList {
  std::vector<BoundColumn> columns;       // plain columns and stars' columns, in select order
  std::vector<AggregateCall> aggregates;  // aggregates, in select order (hidden ones appended)
  std::vector<Constant> constants;        // constants, in select order
  std::vector<std::size_t> duplicate_literals;  // entries of constants written as INTEGER 42
  std::vector<const sql::Expr*> exprs;          // other expressions, in select order
  std::vector<BoundColumn> expr_columns;        // per entry of `exprs`: its column (once bound)
  std::vector<OutputColumn> output;
  // Per output column: its kind and an index into `columns`, `aggregates`, `constants` or `exprs`.
  // A star gives one per column it expands to.
  std::vector<std::pair<ItemKind, std::size_t>> items;
  std::vector<SourceSpan> column_spans;     // per entry of `columns`: what the error points at
  std::vector<std::string> column_written;  // per entry of `columns`: the name as written
  std::vector<std::optional<std::string>> aliases;  // per output column
  std::vector<SourceSpan> spans;  // per output column: its expression, or the star it comes from
  std::vector<std::optional<ImplicitName>> implicit_names;  // per output column
  std::vector<UnexpandedStar> unexpanded;                   // an EXISTS block's stars, in order
  std::vector<std::string> unexpanded_names;  // their columns' declared names (ImplicitName)
  SourceSpan span;
};

LogicalType IntegerLiteralType(Int128 value) {
  for (const LogicalType type : {LogicalType::kInteger, LogicalType::kBigInt}) {
    const IntegerRange range = RangeOf(type);
    if (value >= range.min && value <= range.max) {
      return type;
    }
  }
  return LogicalType::kHugeInt;
}

// A constant select item with DuckDB's type and result name: an integer is INTEGER, BIGINT or
// HUGEINT by its value (see below) and named by it ("-5"); a string is VARCHAR named with its
// quotes ('it''s'); a date is DATE named CAST('2020-01-01' AS "DATE"); a decimal is
// DECIMAL(digits, fraction digits) named by its value (ADR 0021 rule 3). A number DuckDB types as
// DOUBLE is not supported.
arrow::Result<std::pair<Constant, std::string>> BindConstant(const sql::Literal& lit) {
  switch (lit.kind) {
    case sql::Literal::Kind::kInteger: {
      const auto exact =
          IsApproximateNumber(lit.text) ? std::nullopt : ParseExactNumber(lit.text, lit.negative);
      const IntegerRange hugeint = RangeOf(LogicalType::kHugeInt);
      if (!exact.has_value() || exact->huge || exact->magnitude > hugeint.max) {
        return UnsupportedError(
            "integer constants outside HUGEINT's range (38 digits) are not supported", lit.span);
      }
      // DuckDB 2.0 types the signed value as INTEGER, BIGINT or HUGEINT, and names the
      // constant by its value (007: 7).
      const Int128 value = exact->negative ? -exact->magnitude : exact->magnitude;
      const LogicalType type = IntegerLiteralType(value);
      return std::pair(Constant{.type = type, .value = value}, Int128ToString(value));
    }
    case sql::Literal::Kind::kDecimal: {
      // DECIMAL(digits, fraction digits) (ADR 0021 rule 3), named by its value.
      const auto decimal = ParseDecimalLiteral(lit.text, lit.negative);
      if (!decimal.has_value()) {
        return UnsupportedError(
            "a number with an exponent or more than 38 digits as a constant is not supported "
            "(DuckDB types it DOUBLE)",
            lit.span);
      }
      return std::pair(Constant{.type = decimal->type, .value = decimal->unscaled},
                       LiteralName(lit));
    }
    case sql::Literal::Kind::kString: {
      std::string name = "'";
      for (const char c : lit.text) {
        name += c;
        if (c == '\'') {
          name += '\'';
        }
      }
      return std::pair(Constant{.type = LogicalType::kVarchar, .value = lit.text}, name + "'");
    }
    case sql::Literal::Kind::kDate: {
      const auto days = ParseDate(lit.text);
      if (!days.has_value()) {
        return BindError("invalid date '" + Clip(lit.text) + "': expected YYYY-MM-DD", lit.span);
      }
      return std::pair(Constant{.type = LogicalType::kDate, .value = Int128{*days}},
                       "CAST('" + lit.text + "' AS \"DATE\")");
    }
    case sql::Literal::Kind::kTimestamp: {
      const auto micros = ParseTimestamp(lit.text);
      if (!micros.has_value()) {
        return BindError(std::string(kInvalidTimestamp) + " '" + Clip(lit.text) + "': expected " +
                             std::string(kTimestampForm),
                         lit.span);
      }
      return std::pair(Constant{.type = LogicalType::kTimestamp, .value = Int128{*micros}},
                       "CAST('" + lit.text + "' AS TIMESTAMP)");
    }
    case sql::Literal::Kind::kNull:
      return UnsupportedError("NULL literals are not supported", lit.span);
    case sql::Literal::Kind::kBoolean:
      return UnsupportedError("BOOLEAN literals are not supported as values", lit.span);
  }
  return UnsupportedError("this constant is not supported", lit.span);
}

// ---- scalar expressions ----

// Whether the expression contains an aggregate call.
bool ContainsAggregate(const sql::Expr& expr);

struct ContainsAggregateOf {
  bool operator()(const sql::WindowCall& call) const {
    return std::ranges::any_of(sql::WindowOperands(call),
                               [](const sql::Expr* child) { return ContainsAggregate(*child); });
  }
  bool operator()(const sql::ColumnRef& /*column*/) const { return false; }
  bool operator()(const sql::Literal& /*lit*/) const { return false; }
  bool operator()(const sql::AggregateCall& /*call*/) const { return true; }
  bool operator()(const sql::UnaryExpr& unary) const { return ContainsAggregate(*unary.operand); }
  bool operator()(const sql::BinaryExpr& binary) const {
    return ContainsAggregate(*binary.left) || ContainsAggregate(*binary.right);
  }
  // A LIKE pattern and the values of an IN list are literals (RejectCondition).
  bool operator()(const sql::LikeExpr& like) const { return ContainsAggregate(*like.operand); }
  bool operator()(const sql::InExpr& in) const { return ContainsAggregate(*in.operand); }
  bool operator()(const sql::BetweenExpr& between) const {
    return ContainsAggregate(*between.operand) || ContainsAggregate(*between.low) ||
           ContainsAggregate(*between.high);
  }
  bool operator()(const sql::IsNullExpr& is_null) const {
    return ContainsAggregate(*is_null.operand);
  }
  bool operator()(const sql::DistinctFromExpr& distinct) const {
    return ContainsAggregate(*distinct.left) || ContainsAggregate(*distinct.right);
  }
  bool operator()(const sql::FunctionCall& call) const {
    return std::ranges::any_of(call.args, ContainsAggregate);
  }
  bool operator()(const sql::CaseExpr& c) const {
    return (c.operand.has_value() && ContainsAggregate(**c.operand)) ||
           (c.otherwise.has_value() && ContainsAggregate(**c.otherwise)) ||
           std::ranges::any_of(c.branches, [](const sql::CaseBranch& b) {
             return ContainsAggregate(*b.when) || ContainsAggregate(*b.then);
           });
  }
  bool operator()(const sql::ExtractExpr& e) const { return ContainsAggregate(*e.source); }
  bool operator()(const sql::CastExpr& cast) const { return ContainsAggregate(*cast.operand); }
  // A subquery starts aggregate-placement contexts of its own (ADR 0022), so an aggregate inside
  // its block is that block's, never this one's. Its IN operand is this block's.
  bool operator()(const sql::SubqueryExpr& s) const {
    return s.operand.has_value() && ContainsAggregate(**s.operand);
  }
};

bool ContainsAggregate(const sql::Expr& expr) {
  return std::visit(ContainsAggregateOf{}, static_cast<const sql::ExprNode&>(expr));
}

// An expression of the binder's subset, typed, with what DuckDB's typing needs to know of it.
struct Typed {
  ExprPtr expr;
  bool literal = false;          // an integer or decimal literal: DuckDB types it by its context
  bool decimal = false;          // a decimal literal: DuckDB's DECIMAL
  bool stored_as_float = false;  // a FLOAT column (read as DOUBLE, divergence D11)
};

Typed Leaf(Expr expr, bool stored_as_float = false) {
  return Typed{.expr = std::make_shared<const Expr>(std::move(expr)),
               .literal = false,
               .decimal = false,
               .stored_as_float = stored_as_float};
}

Typed ColumnLeaf(ColumnId id, LogicalType type, std::string name, bool stored_as_float) {
  return Leaf(Expr{.node = ColumnExpr{.id = id}, .type = type, .name = std::move(name)},
              stored_as_float);
}

bool IsSignedInteger(LogicalType t) {
  return t == LogicalType::kSmallInt || t == LogicalType::kInteger || t == LogicalType::kBigInt;
}

// A constant integer expression (integer literals under unary -, +, - and *) folded as DuckDB
// types it: a literal INTEGER, BIGINT or HUGEINT by its value, an operation in the wider type of
// its operands. std::nullopt for any other expression; an error for a value outside its type.
constexpr std::string_view kHugeIntConstants =
    "integer constants outside HUGEINT's range (38 digits) are not supported";

struct TypedConstant {
  Int128 value = 0;
  LogicalType type = LogicalType::kInteger;
};

std::optional<arrow::Result<TypedConstant>> FoldTyped(const sql::Expr& expr) {
  const auto rank = [](LogicalType t) {
    if (t == LogicalType::kInteger) {
      return 0;
    }
    return t == LogicalType::kBigInt ? 1 : 2;
  };
  if (const auto* lit = std::get_if<sql::Literal>(&expr)) {
    if (lit->kind != sql::Literal::Kind::kInteger || IsApproximateNumber(lit->text)) {
      return std::nullopt;
    }
    const auto exact = ParseExactNumber(lit->text, lit->negative);
    if (!exact.has_value() || exact->fraction) {
      return std::nullopt;
    }
    if (exact->huge || exact->magnitude > RangeOf(LogicalType::kHugeInt).max) {
      return arrow::Result<TypedConstant>(
          UnsupportedError(std::string(kHugeIntConstants), lit->span));
    }
    const Int128 value = exact->negative ? -exact->magnitude : exact->magnitude;
    const LogicalType type = IntegerLiteralType(value);
    return arrow::Result<TypedConstant>(TypedConstant{.value = value, .type = type});
  }
  // DuckDB's HUGEINT reaches 2^127 - 1, antb1's 38 digits: a HUGEINT result outside them is
  // unsupported rather than an overflow.
  const auto overflow_error = [](LogicalType type, std::string_view what,
                                 SourceSpan span) -> arrow::Status {
    if (type == LogicalType::kHugeInt) {
      return UnsupportedError(std::string(kHugeIntConstants), span);
    }
    return BindError(std::format("Overflow in {} of {}", what, ToString(type)), span);
  };
  const auto fits = [&](Int128 value, LogicalType type, std::string_view what,
                        SourceSpan span) -> arrow::Result<TypedConstant> {
    const IntegerRange range = RangeOf(type);
    if (value < range.min || value > range.max) {
      return overflow_error(type, what, span);
    }
    return TypedConstant{.value = value, .type = type};
  };
  if (const auto* unary = std::get_if<sql::UnaryExpr>(&expr);
      unary != nullptr && unary->op == sql::UnaryOp::kNegate) {
    // A minus over an operation, -(1 + 2). One over a number is part of the literal (the parser
    // folds it, as DuckDB's parser does), so -(-9223372036854775808) is the HUGEINT literal
    // 9223372036854775808, not an overflowing negation.
    auto inner = FoldTyped(*unary->operand);
    if (!inner.has_value() || !inner->ok()) {
      return inner;
    }
    return fits(-(*inner)->value, (*inner)->type, "negation", unary->span);
  }
  const auto* binary = std::get_if<sql::BinaryExpr>(&expr);
  if (binary == nullptr ||
      (binary->op != sql::BinaryOp::kAdd && binary->op != sql::BinaryOp::kSubtract &&
       binary->op != sql::BinaryOp::kMultiply)) {
    return std::nullopt;
  }
  auto l = FoldTyped(*binary->left);
  auto r = FoldTyped(*binary->right);
  if (!l.has_value() || !r.has_value()) {
    return std::nullopt;
  }
  if (!l->ok()) {
    return l;
  }
  if (!r->ok()) {
    return r;
  }
  const TypedConstant a = **l;
  const TypedConstant b = **r;
  const LogicalType type = rank(a.type) >= rank(b.type) ? a.type : b.type;
  Int128 out = 0;
  bool overflow = false;
  std::string_view what;
  switch (binary->op) {
    case sql::BinaryOp::kAdd:
      overflow = __builtin_add_overflow(a.value, b.value, &out);
      what = "addition";
      break;
    case sql::BinaryOp::kSubtract:
      overflow = __builtin_sub_overflow(a.value, b.value, &out);
      what = "subtraction";
      break;
    default:
      overflow = __builtin_mul_overflow(a.value, b.value, &out);
      what = "multiplication";
      break;
  }
  if (overflow) {
    return arrow::Result<TypedConstant>(overflow_error(type, what, binary->span));
  }
  return fits(out, type, what, binary->span);
}

bool IsConstantInteger(const sql::Expr& expr) {
  return !std::holds_alternative<sql::Literal>(expr) && FoldTyped(expr).has_value();
}

// The value of an integer constant of a bound expression, or std::nullopt for anything else: an
// operation of constants included, which is what DuckDB's constant folding leaves of one that
// overflows its type (RewriteArithmetic), so that a rewrite needing a constant does not apply.
std::optional<Int128> IntegerConstant(const Expr& expr) {
  const auto* constant = std::get_if<ConstantExpr>(&expr.node);
  const auto* value = constant == nullptr || !IsInteger(expr.type)
                          ? nullptr
                          : std::get_if<Int128>(&constant->value.value);
  return value == nullptr ? std::nullopt : std::optional(*value);
}

// The double DuckDB divides when `expr` is a number it converts for a DOUBLE division: a constant
// integer expression (a literal, negated or not, included) converted by the type DuckDB gives it --
// an INTEGER or a BIGINT to the nearest double, a HUGEINT by DuckDB's two's-complement formula
// (DuckDbHugeintToDouble) -- or a decimal or exponent literal, its sign included, as DuckDbDoubleOf
// converts it: a DECIMAL of more than 18 digits by that formula, which is not symmetric in the
// sign (-(000009007199254740994.) is -9007199254740992). std::nullopt for anything else.
std::optional<double> DivisionOperand(const sql::Expr& expr, PlannerTrace* trace) {
  if (std::optional<arrow::Result<TypedConstant>> folded = FoldTyped(expr); folded.has_value()) {
    if (!folded->ok()) {
      return std::nullopt;
    }
    const TypedConstant constant = **folded;
    if (constant.type == LogicalType::kHugeInt) {
      return DuckDbHugeintToDouble(constant.value);
    }
    return static_cast<double>(static_cast<int64_t>(constant.value));  // INTEGER or BIGINT
  }
  if (const auto* lit = std::get_if<sql::Literal>(&expr);
      lit != nullptr &&
      (lit->kind == sql::Literal::Kind::kInteger || lit->kind == sql::Literal::Kind::kDecimal)) {
    return DuckDbDoubleOf(lit->text, lit->negative, trace);
  }
  return std::nullopt;
}

// `a / b` of two numbers (DivisionOperand) as the DOUBLE DuckDB computes for it (ADR 0037's CT4):
// both converted to double and divided, so 2.0 / 3.0 is 0.6666666666666666. std::nullopt for any
// other expression, and for a quotient that is not finite (a zero divisor), which stays refused.
std::optional<double> ConstantQuotient(const sql::Expr& expr, PlannerTrace* trace = nullptr) {
  const auto* binary = std::get_if<sql::BinaryExpr>(&expr);
  if (binary == nullptr || binary->op != sql::BinaryOp::kDivide) {
    return std::nullopt;
  }
  const std::optional<double> left = DivisionOperand(*binary->left, trace);
  const std::optional<double> right = DivisionOperand(*binary->right, trace);
  if (!left.has_value() || !right.has_value()) {
    return std::nullopt;
  }
  const double quotient = *left / *right;
  if (!std::isfinite(quotient)) {
    return std::nullopt;
  }
  return quotient;
}

bool IsFoldableConstant(const sql::Expr& expr) {
  return IsConstantInteger(expr) || ConstantQuotient(expr).has_value();
}

// The literal of a foldable constant's value, spanning it (IsFoldableConstant): a constant integer
// expression's integer, or the bind error of its overflow; a quotient's DOUBLE, written with an
// exponent so that it reads back as that DOUBLE (DuckDbTypesAsDouble).
arrow::Result<sql::Literal> FoldConstant(const sql::Expr& expr, PlannerTrace* trace) {
  if (const std::optional<double> quotient = ConstantQuotient(expr, trace)) {
    std::array<char, 64> buf{};
    const auto written = std::to_chars(buf.data(), buf.data() + buf.size(), std::fabs(*quotient),
                                       std::chars_format::scientific);
    return sql::Literal{.kind = sql::Literal::Kind::kDecimal,
                        .negative = std::signbit(*quotient),
                        .text = std::string(buf.data(), written.ptr),
                        .span = expr.span()};
  }
  auto folded = FoldTyped(expr);
  ANTB1_CHECK(folded.has_value());
  ARROW_ASSIGN_OR_RAISE(const TypedConstant constant, *std::move(folded));
  return sql::Literal{.kind = sql::Literal::Kind::kInteger,
                      .negative = constant.value < 0,
                      .text = Int128ToString(constant.value < 0 ? -constant.value : constant.value),
                      .span = expr.span()};
}

// Whether an integer constant fits an integer type.
bool Fits(const Expr& constant, LogicalType type) {
  const auto* c = std::get_if<ConstantExpr>(&constant.node);
  const auto* value = c != nullptr ? std::get_if<Int128>(&c->value.value) : nullptr;
  if (value == nullptr) {
    return false;
  }
  const IntegerRange range = RangeOf(type);
  return *value >= range.min && *value <= range.max;
}

std::string DescribeOperand(const Typed& t) {
  return std::format("'{}' is {}", Clip(t.expr->name), ToString(t.expr->type));
}

// DuckDB's type of `l <op> r` for + - * % with a DECIMAL operand (a decimal literal included) and
// the other a DECIMAL or an integer (ADR 0021 rules 4 to 6 and 9): for + - * the width beyond 18
// digits is capped to 18 while both operands have at most 18 (DuckDB computes them in 64 bits),
// and to 38 beyond that; % takes the common type, and beyond 38 digits it is DOUBLE (DuckDB's fmod
// of the operands converted by rule 8, an error for a zero divisor).
arrow::Result<LogicalType> DecimalArithType(ArithOp op, const Typed& l, const Typed& r,
                                            SourceSpan span) {
  const auto decimal = [](LogicalType t) {
    return t == LogicalType::kDecimal ? t : DecimalOfInteger(t);
  };
  const LogicalType a = decimal(l.expr->type);
  const LogicalType b = decimal(r.expr->type);
  const int pa = a.width();
  const int pb = b.width();
  const int sa = a.scale();
  const int sb = b.scale();
  constexpr int kMax = LogicalType::kMaxDecimalWidth;
  constexpr int kSmall = 18;  // DuckDB's 64-bit DECIMAL
  int width = 0;
  int scale = 0;
  if (op == ArithOp::kModulo) {
    scale = std::max(sa, sb);
    width = std::max(pa - sa, pb - sb) + scale;
    if (width > kMax) {
      return LogicalType::kDouble;
    }
  } else if (op == ArithOp::kMultiply) {
    scale = sa + sb;
    if (scale > kMax) {
      return BindError(std::format("Needed scale {} to accurately represent the multiplication "
                                   "result, but this is out of range of the DECIMAL type. Max "
                                   "scale is 38; could not perform an accurate multiplication. "
                                   "Either add a cast to DOUBLE, or add an explicit cast to a "
                                   "decimal with a lower scale.",
                                   scale),
                       span);
    }
    width = pa + pb;
    if (width > kSmall && pa <= kSmall && pb <= kSmall && scale < kSmall) {
      width = kSmall;
    }
  } else {
    scale = std::max(sa, sb);
    width = std::max(pa - sa, pb - sb) + scale + 1;
  }
  width = std::min(width, kMax);
  return LogicalType::Decimal(Narrow<std::uint8_t>(width), Narrow<std::uint8_t>(scale));
}

// The type DuckDB gives `l <op> r` (docs/sql-subset.md), or the error for operands it cannot take.
arrow::Result<LogicalType> ArithType(sql::BinaryOp sql_op, ArithOp op, const Typed& l,
                                     const Typed& r, SourceSpan span) {
  // A DATE plus or minus a number of days, or days plus a DATE (ADR 0037's CT5): a DATE, as in
  // DuckDB, whose days are an INTEGER (SMALLINT and USMALLINT widen to it); another integer type
  // is DuckDB's bind error.
  const bool left_date = l.expr->type == LogicalType::kDate;
  const bool right_date = r.expr->type == LogicalType::kDate;
  if (right_date && !left_date && op == ArithOp::kSubtract && IsNumeric(l.expr->type)) {
    return BindError(std::format("No function matches the given name and argument types '-({}, "
                                 "DATE)'",
                                 ToString(l.expr->type)),
                     span);  // days minus a DATE
  }
  if ((left_date && !right_date && (op == ArithOp::kAdd || op == ArithOp::kSubtract)) ||
      (right_date && !left_date && op == ArithOp::kAdd)) {
    const Typed& days = left_date ? r : l;
    const LogicalType type = days.expr->type;
    if (type == LogicalType::kSmallInt || type == LogicalType::kUSmallInt ||
        type == LogicalType::kInteger) {
      return LogicalType::kDate;
    }
    if (IsInteger(type) || type == LogicalType::kDecimal || type == LogicalType::kDouble) {
      return BindError(
          std::format("No function matches the given name and argument types "
                      "'{}({}, {})'",
                      sql::ToString(sql_op), ToString(l.expr->type), ToString(r.expr->type)),
          span);
    }
  }
  for (const Typed* t : {&l, &r}) {
    if (t->expr->type == LogicalType::kDate || t->expr->type == LogicalType::kTimestamp) {
      const std::string type = ToString(t->expr->type);
      return UnsupportedError(std::format("{} arithmetic ('{}' is {}) is not supported", type,
                                          Clip(t->expr->name), type),
                              span);
    }
    if (t->expr->type == LogicalType::kDecimal) {
      continue;
    }
    if (!IsNumeric(t->expr->type)) {
      return BindError(std::format("arithmetic operator '{}' needs numbers, but {}",
                                   sql::ToString(sql_op), DescribeOperand(*t)),
                       span);
    }
    if (t->stored_as_float) {
      return UnsupportedError(
          std::format("arithmetic on the FLOAT column {} is not supported (antb1 reads FLOAT as "
                      "DOUBLE, divergence D11)",
                      Clip(t->expr->name)),
          span);
    }
  }
  // / is DOUBLE; so is anything with a DOUBLE, and // with a DECIMAL (a decimal literal included),
  // whose DECIMAL operands convert as DuckDB converts them (ADR 0021 rule 8).
  const bool any_decimal =
      l.expr->type == LogicalType::kDecimal || r.expr->type == LogicalType::kDecimal;
  if (op == ArithOp::kDivide || l.expr->type == LogicalType::kDouble ||
      r.expr->type == LogicalType::kDouble || (any_decimal && op == ArithOp::kIntegerDivide)) {
    return LogicalType::kDouble;
  }
  if (any_decimal) {
    return DecimalArithType(op, l, r, span);
  }
  LogicalType type = LogicalType::kHugeInt;
  if (l.literal && !r.literal && Fits(*l.expr, r.expr->type)) {
    type = r.expr->type;
  } else if (r.literal && !l.literal && Fits(*r.expr, l.expr->type)) {
    type = l.expr->type;
  } else {
    type = CombineIntegers(l.expr->type, r.expr->type);
  }
  if (type == LogicalType::kHugeInt && (op == ArithOp::kIntegerDivide || op == ArithOp::kModulo)) {
    return UnsupportedError(std::format("'{}' in HUGEINT (integer SUM results) is not supported",
                                        sql::ToString(sql_op)),
                            span);
  }
  return type;
}

std::optional<ArithOp> ArithOpOf(sql::BinaryOp op) {
  switch (op) {
    case sql::BinaryOp::kAdd:
      return ArithOp::kAdd;
    case sql::BinaryOp::kSubtract:
      return ArithOp::kSubtract;
    case sql::BinaryOp::kMultiply:
      return ArithOp::kMultiply;
    case sql::BinaryOp::kDivide:
      return ArithOp::kDivide;
    case sql::BinaryOp::kIntegerDivide:
      return ArithOp::kIntegerDivide;
    case sql::BinaryOp::kModulo:
      return ArithOp::kModulo;
    default:
      return std::nullopt;
  }
}

// `left <op> right` over typed operands.
arrow::Result<Typed> Arith(const sql::BinaryExpr& binary, Typed left, Typed right) {
  const std::optional<ArithOp> op = ArithOpOf(binary.op);
  if (!op.has_value()) {
    return UnsupportedError("this operator is not supported here", binary.op_span);
  }
  ARROW_ASSIGN_OR_RAISE(const LogicalType type,
                        ArithType(binary.op, *op, left, right, binary.op_span));
  std::string name =
      std::format("({} {} {})", left.expr->name, sql::ToString(binary.op), right.expr->name);
  return Leaf(Expr{
      .node = ArithExpr{.op = *op, .left = std::move(left.expr), .right = std::move(right.expr)},
      .type = type,
      .name = std::move(name)});
}

arrow::Result<Typed> Negate(const sql::UnaryExpr& unary, Typed operand) {
  const LogicalType type = operand.expr->type;  // a DECIMAL keeps its type, as in DuckDB
  if (!IsNumeric(type) && type != LogicalType::kDecimal) {
    return BindError(
        std::format("arithmetic operator '-' needs a number, but {}", DescribeOperand(operand)),
        unary.op_span);
  }
  if (type == LogicalType::kUSmallInt || operand.stored_as_float) {
    return UnsupportedError(std::format("negating a {} is not supported",
                                        operand.stored_as_float ? "FLOAT" : ToString(type)),
                            unary.op_span);
  }
  std::string name = "-(" + operand.expr->name + ")";
  return Leaf(Expr{.node = NegateExpr{.operand = std::move(operand.expr)},
                   .type = type,
                   .name = std::move(name)});
}

// A literal as an expression operand: typed by its value (an integer), DECIMAL (a decimal, ADR 0021
// rule 3: flagged), DOUBLE (an exponent or more than 38 digits), VARCHAR or DATE.
arrow::Result<Typed> LiteralOperand(const sql::Literal& lit) {
  if (lit.kind == sql::Literal::Kind::kNull) {
    return UnsupportedError("NULL literals are not supported", lit.span);  // BindCase takes its own
  }
  // A DATE or TIMESTAMP literal is named as DuckDB names its cast, as in ExprName.
  const std::string name =
      lit.kind == sql::Literal::Kind::kDate || lit.kind == sql::Literal::Kind::kTimestamp
          ? ExprName(sql::Expr(lit))
          : LiteralName(lit);
  const bool number =
      lit.kind == sql::Literal::Kind::kInteger || lit.kind == sql::Literal::Kind::kDecimal;
  if (number && lit.kind == sql::Literal::Kind::kDecimal && !IsApproximateNumber(lit.text)) {
    ARROW_ASSIGN_OR_RAISE(auto constant, BindConstant(lit));
    const LogicalType type = constant.first.type;
    Typed out = Leaf(
        Expr{.node = ConstantExpr{.value = std::move(constant.first)}, .type = type, .name = name});
    out.literal = true;
    out.decimal = true;
    return out;
  }
  if (number && (lit.kind == sql::Literal::Kind::kDecimal || IsApproximateNumber(lit.text))) {
    const auto value = ParseDoubleLiteral(lit.text, lit.negative);
    if (!value.has_value()) {
      return BindError("invalid number " + Clip(lit.text), lit.span);
    }
    Typed out = Leaf(
        Expr{.node = ConstantExpr{.value = Constant{.type = LogicalType::kDouble, .value = *value}},
             .type = LogicalType::kDouble,
             .name = name});
    out.literal = true;
    return out;
  }
  ARROW_ASSIGN_OR_RAISE(auto constant, BindConstant(lit));
  const LogicalType type = constant.first.type;
  Typed out = Leaf(
      Expr{.node = ConstantExpr{.value = std::move(constant.first)}, .type = type, .name = name});
  out.literal = number;
  return out;
}

bool IsConstantExpr(const Expr& expr) { return std::holds_alternative<ConstantExpr>(expr.node); }

// A node that the checks before binding never admit where a binder visits it (programming errors):
// - ConditionAsOperand: [NOT] LIKE and [NOT] IN are conditions. CheckSupported admits them only
//   where BindConditionWith binds them, never where BindInput or BindOutput binds an operand.
// - NotAConditionLeaf: a condition leaf is a comparison, [NOT] LIKE or [NOT] IN. RejectCondition
//   admits no other, and Conjuncts and BindBool take AND, OR and NOT apart before
//   BindConditionWith binds a leaf.
[[noreturn]] void ConditionAsOperand() { ANTB1_CHECK(false); }
[[noreturn]] void NotAConditionLeaf() { ANTB1_CHECK(false); }
// - UnfoldedCast: a cast is a value (BindCast, ADR 0037's CT1), never a condition leaf:
//   RejectCondition refuses a bare cast as a condition.
[[noreturn]] void UnfoldedCast() { ANTB1_CHECK(false); }
// - RejectedSubquery: CheckSupported admits a subquery in an expression only as a scalar value
//   and as an EXISTS condition (FirstUnsupportedOf, RejectConditionOf; ADR 0041's SQ1), so the
//   visitors that bind one never meet another kind.
[[noreturn]] void RejectedSubquery() { ANTB1_CHECK(false); }

// The comparison of a binary comparison operator (any other operator is no condition leaf).
sql::CompareOp SqlCompareOp(sql::BinaryOp op) {
  switch (op) {
    case sql::BinaryOp::kEq:
      return sql::CompareOp::kEq;
    case sql::BinaryOp::kNe:
      return sql::CompareOp::kNe;
    case sql::BinaryOp::kLt:
      return sql::CompareOp::kLt;
    case sql::BinaryOp::kLe:
      return sql::CompareOp::kLe;
    case sql::BinaryOp::kGt:
      return sql::CompareOp::kGt;
    case sql::BinaryOp::kGe:
      return sql::CompareOp::kGe;
    default:  // arithmetic, AND, OR
      break;
  }
  NotAConditionLeaf();
}

// The operator with swapped operands: 5 < c  <=>  c > 5.
sql::CompareOp Mirror(sql::CompareOp op) {
  switch (op) {
    case sql::CompareOp::kLt:
      return sql::CompareOp::kGt;
    case sql::CompareOp::kLe:
      return sql::CompareOp::kGe;
    case sql::CompareOp::kGt:
      return sql::CompareOp::kLt;
    case sql::CompareOp::kGe:
      return sql::CompareOp::kLe;
    default:
      return op;
  }
}

// Whether a comparison between the types is one DuckDB and antb1 make alike: numbers with numbers
// (a DECIMAL of any precision and scale included), VARCHAR with VARCHAR, DATE with DATE.
bool Comparable(LogicalType a, LogicalType b) {
  const auto number = [](LogicalType t) { return IsNumeric(t) || t == LogicalType::kDecimal; };
  return (number(a) && number(b)) || a == b;
}

// The last select item with the alias (DuckDB), if any.
std::optional<std::size_t> FindAlias(const SelectList& select, std::string_view name) {
  const std::string wanted = AsciiLower(name);
  for (std::size_t n = select.items.size(); n > 0; --n) {
    const auto& alias = select.aliases[n - 1];
    if (alias.has_value() && AsciiLower(*alias) == wanted) {
      return n - 1;
    }
  }
  return std::nullopt;
}

// The select item an ORDER BY name is the alias of, as DuckDB finds it: the last item whose alias,
// or whose implicit alias (ImplicitName), the name is, in any case.
std::optional<std::size_t> FindOrderAlias(const SelectList& select, std::string_view name) {
  ANTB1_CHECK(select.implicit_names.size() == select.aliases.size());
  const std::string wanted = AsciiLower(name);
  for (std::size_t n = select.aliases.size(); n > 0; --n) {
    const auto& alias = select.aliases[n - 1];
    const auto& implicit = select.implicit_names[n - 1];
    if ((alias.has_value() && AsciiLower(*alias) == wanted) ||
        (implicit.has_value() && implicit->alias && AsciiLower(implicit->name) == wanted)) {
      return n - 1;
    }
  }
  return std::nullopt;
}

// Whether DuckDB's ORDER BY finds `ref`, a bare name that no alias has (FindOrderAlias), only by
// its select-list step: FROM has two or more columns of the name, and exactly one un-aliased column
// item carries it as declared, an EXISTS block's unexpanded stars included (ImplicitName).
// Unsupported until a later PR answers it.
bool OnlyTheSelectListResolves(const Scope& scope, const SelectList& select,
                               const sql::ColumnRef& ref) {
  if (scope.LookUp(ref).outcome != Lookup::Outcome::kAmbiguous) {
    return false;
  }
  const auto items =
      std::ranges::count_if(select.implicit_names, [&ref](const std::optional<ImplicitName>& n) {
        return n.has_value() && !n->alias && n->name == ref.name;
      });
  return items + std::ranges::count(select.unexpanded_names, ref.name) == 1;
}

bool SameCall(const AggregateCall& a, const AggregateCall& b) {
  if (a.kind != b.kind || a.arg.has_value() != b.arg.has_value()) {
    return false;
  }
  return !a.arg.has_value() || a.arg->id == b.arg->id;
}

// A written integer names a 1-based output column.
arrow::Result<std::optional<std::size_t>> PositionOf(const sql::Literal& lit, std::size_t count,
                                                     std::string_view clause) {
  if (lit.kind != sql::Literal::Kind::kInteger || IsApproximateNumber(lit.text)) {
    if (clause == "ORDER BY" && lit.kind != sql::Literal::Kind::kDate &&
        lit.kind != sql::Literal::Kind::kTimestamp) {
      return BindError("ORDER BY a non-integer literal orders nothing", lit.span);
    }
    return std::nullopt;
  }
  const auto exact = ParseExactNumber(lit.text, lit.negative);
  const auto last = static_cast<Int128>(count);
  if (!exact.has_value() || exact->huge || exact->negative || exact->magnitude < 1 ||
      exact->magnitude > last) {
    return BindError(std::format("{} position {}{} is not between 1 and {}", clause,
                                 lit.negative ? "-" : "", Clip(lit.text), count),
                     lit.span);
  }
  return static_cast<std::size_t>(exact->magnitude) - 1;
}

// An EXISTS block's unexpanded stars count at their full width, as in DuckDB.
arrow::Result<std::optional<std::size_t>> PositionOf(const sql::Literal& lit,
                                                     const SelectList& select,
                                                     std::string_view clause) {
  std::size_t count = select.items.size();
  for (const UnexpandedStar& star : select.unexpanded) {
    count += star.width;
  }
  ARROW_ASSIGN_OR_RAISE(const auto written, PositionOf(lit, count, clause));
  if (!written) {
    return std::nullopt;
  }
  const std::size_t position = *written;
  std::size_t before = 0;  // the widths of the unexpanded stars before the position
  for (const UnexpandedStar& star : select.unexpanded) {
    if (position < star.position) {
      break;
    }
    if (position < star.position + star.width) {
      return UnsupportedError(std::format("{} position {} over a '*' of an EXISTS subquery is not "
                                          "supported",
                                          clause, Clip(lit.text)),
                              lit.span);
    }
    before += star.width;
  }
  return position - before;
}

// How the rows of a query are shaped, which decides what ORDER BY may refer to.
enum class Shape : std::uint8_t {
  kProjection,  // no aggregate: any table column
  kGrouped,     // GROUP BY: keys and aggregates (hidden ones are added)
  kGlobal,      // aggregates without GROUP BY: one row, so only aggregates
};

// An aggregate anywhere in the select list, HAVING or ORDER BY makes the query aggregate, and so
// does HAVING itself (DuckDB).
bool IsAggregateQuery(const sql::SelectStatement& stmt) {
  static_assert(sql::kSelectItemKinds == 2, "revisit this walk");
  return !stmt.having.empty() || std::ranges::any_of(stmt.items, [](const sql::SelectItem& i) {
    const sql::SelectExpr* expr = i.expr();  // a star holds no aggregate
    return expr != nullptr && ContainsAggregate(*expr);
  }) || std::ranges::any_of(stmt.order_by, [](const sql::OrderItem& i) {
    return ContainsAggregate(i.expr);
  });
}

// Facts needed to classify unsupported ORDER BY names in a bounded compound.
struct CompoundOrderNames {
  // The first arm that exposes a name supplies its qualifier. An empty
  // optional denotes an ambiguous name in that arm.
  std::map<std::string, std::optional<std::string>> sources;
  std::set<std::pair<std::string, std::string>> selected_sources;
  std::map<std::string, std::size_t> output_names;
};

// A block bound as a sub-plan: its plan, and the columns a binding of it reads. The columns carry
// the ids its root outputs, so Binding::OfPlan accepts them, and each one's FLOAT flag, so
// divergence D11 survives the block boundary (ADR 0022's J4 note).
struct BoundBlock {
  LogicalPlan plan;
  std::vector<BindingColumn> columns;
  // Per column: the select item it comes from, its expression or the star that expands to it, which
  // a UNION ALL's refusal points at; a compound's are its first leaf's.
  std::vector<SourceSpan> spans;
  bool global_aggregate = false;
  CompoundOrderNames compound_order_names;
};

// The clause whose expressions are binding. ADR 0023 answers an outer reference only in a WHERE
// conjunct of its own block, an inner join's ON included (ADR 0022 rule 10); anywhere else it exits
// 4 at the reference's span, so the binder has to know where it is.
enum class Clause : std::uint8_t {
  kSelect,   // the select list, an aggregate's argument included
  kWhere,    // a WHERE conjunct
  kInnerOn,  // an inner join's ON, which is a WHERE conjunct once bound
  kLeftOn,   // an outer (LEFT or FULL) join's ON, which stays with its join
  kGroupBy,  // GROUP BY
  kHaving,   // HAVING
  kOrderBy,  // ORDER BY
};

// The clauses whose outer references ADR 0023 answers.
bool WhereClause(Clause clause) { return clause == Clause::kWhere || clause == Clause::kInnerOn; }

class Binder;

// The subquery a block is bound for: its operator, at which a refusal of the block points,
// and whether it is a HAVING conjunct. An EXISTS block's select list is checked but its stars are
// not expanded (ADR 0023's Path 1 drops the list, and so does ADR 0041's uncorrelated EXISTS, but
// under a DISTINCT), and when the block is correlated it must be one Path 1 takes
// (Binder::GateCorrelatedExists).
struct SubqueryContext {
  SourceSpan op_span;
  bool membership = false;                // an IN/NOT IN set, rather than an EXISTS block
  bool refuse_above_aggregation = false;  // the containing block cannot supply its bindings
  bool outside_having = false;            // the refusal is in the select list or ORDER BY
  // The EXISTS read a substituted key, or this membership set supplied that key to a nested EXISTS.
  mutable bool used_middle_key = false;
  const Binder* middle = nullptr;  // SQ10: the block whose WHERE supplies an equivalent local key
};

// Binds a nested block as a sub-plan of its own, in a scope whose enclosing one is the given scope,
// seen in the given visibility: the clause the subquery is written in (rule 10's for an ON).
// A Binder has no catalog and no CTE frame -- both belong to BindBlock, which binds the FROM list
// before the Binder exists -- so BindBlock hands it this to reach them for a subquery's query.
// The context is absent for scalar subqueries.
using BindBlockFn = std::function<arrow::Result<BoundBlock>(
    const sql::SelectStatement&, const Scope*, Visibility, const SubqueryContext* exists)>;

// One subquery conjunct's join (ADR 0022's J5): above its block's inner joins for a WHERE or
// inner-ON conjunct, above its aggregation and the filter of HAVING's other conjuncts for a HAVING
// one, in the order the conjuncts are written. `exprs` is a layer of its own directly below the
// join -- an IN probe's cast to the key type, or whatever a scalar subquery's comparison computes
// on the outer side -- so a select-list expression that can overflow is still computed over the
// rows the join keeps only (divergence D16).
// The IN forms key on `left_key` and `right_key` and need no filter; the one-row join of a scalar
// subquery is keyless and appends its row's column, which `filter` then compares.
struct SubqueryJoin {
  JoinKind kind = JoinKind::kSemi;
  // The sub-plan is correlated: it reads columns of the tree below as free variables, so the join
  // is a DependentJoin, which the unnesting pass of plan::Optimize replaces or rejects (ADR 0023).
  // A dependent join keeps correlation in its sub-plan. IN/NOT IN carries a membership pair
  // in `left_key` and `right_key`; other dependent joins leave them empty. `exprs` holds what the
  // comparison computes on the outer side.
  bool dependent = false;
  bool used_middle_key = false;
  bool guard_membership = false;  // The set contains a nested EXISTS with a substituted key.
  LogicalNodePtr right;           // the sub-plan, its column cast to the key type
  BoundColumn left_key;           // of the tree below (the IN forms)
  BoundColumn right_key;          // of the sub-plan (the IN forms)
  std::vector<ExprPtr> exprs;
  std::vector<ColumnId> ids;  // per expression: its column
  std::vector<Predicate> filter;
  SourceSpan span;  // the [NOT] IN, or the comparison's operator
  // A mark join's BOOLEAN: a null-aware one's (ADR 0041's SQ7), a correlated EXISTS's (SQ8a).
  ColumnId mark = kNoColumnId;

  // Whether this join leaves a column above the node it stands on: its own computed layer, a
  // one-row join's appended row, and a mark join's mark. A semi or null-aware anti join outputs its
  // left input's columns alone, so one of those with no layer of its own adds nothing.
  [[nodiscard]] bool AddsColumns() const {
    return !exprs.empty() || Traits(kind).outputs_right || Traits(kind).appends_mark;
  }
};

// A conjunct of WHERE, an inner ON or HAVING that holds a subquery's value (ADR 0041's decision 9):
// what it computes and its predicates, over the entries of its slot bound before it -- never on one
// relation's branch, since it reads a value that no relation has.
struct SlotFilter {
  struct JoinReplacement {
    ColumnId mark;
    JoinKind kind;
  };

  std::vector<ExprPtr> exprs;
  std::vector<ColumnId> ids;  // per expression: its column
  std::vector<Predicate> filter;
  SourceSpan span;  // the conjunct
  // A standalone grouped predicate can use this join kind instead of reading its adjacent mark.
  std::optional<JoinReplacement> join_replacement = std::nullopt;
};

// One entry of a slot (ADR 0041's decision 9): a subquery's join -- a value's one-row join, an IN's
// semi or anti join, a correlated subquery's dependent join -- or the filter of a conjunct that
// holds a value, in the order they were bound.
using SlotEntry = std::variant<SubqueryJoin, SlotFilter>;

class Binder {
 public:
  // `bindings`: the FROM items, in order. `ids` minted their columns' ids and mints the binder's.
  // `outer`: the scope of the enclosing block (nullptr at the top), which Scope::Resolve consults
  // for rule 9 -- a name only an enclosing block has is a correlation and exits 4. `bind_block`
  // binds a subquery's query, and must outlive the binder.
  Binder(const sql::SelectStatement& stmt, std::vector<Binding> bindings, ColumnIdSource& ids,
         const BindOptions& options, RowEstimates& estimates, const Scope* outer = nullptr,
         const BindBlockFn* bind_block = nullptr, bool outer_encloses = false,
         const SubqueryContext* exists = nullptr, Visibility outer_visible = {},
         bool has_preceding_scope = false, const CteFrame* ctes = nullptr,
         bool implicit_global = false)
      : stmt_(stmt),
        scope_(std::move(bindings), outer, outer_visible),
        outer_encloses_(outer_encloses),
        has_preceding_scope_(has_preceding_scope),
        membership_(exists != nullptr && exists->membership ? exists : nullptr),
        exists_(exists != nullptr && !exists->membership ? exists : nullptr),
        ids_(ids),
        options_(options),
        estimates_(estimates),
        bind_block_(bind_block),
        implicit_global_(implicit_global),
        relations_(scope_.bindings().size()) {
    scope_.set_cte_frame(ctes);
    scope_.set_aggregate_binder(&aggregate_binder_);
    // One block: BindBlock binds a compound by its leaves (BindSetOperation), each of which comes
    // here. Bound here, a UNION ALL would read as a block with no select list.
    static_assert(sql::kSelectStatementFields == 21, "revisit this walk");
    ANTB1_CHECK(stmt.set_operation.empty());
    // Relations 0 to bindings - 1 are the bindings, in FROM order, which is the invariant
    // OnVisibility and Scope::Find share; BuildBlocks adds one relation per outer join unit after
    // them, and gathers the relations of each block.
    blocks_.push_back(JoinBlock{});
    for (std::size_t r = 0; r < relations_.size(); ++r) {
      blocks_.front().relations.push_back(r);
    }
  }

  arrow::Result<LogicalPlan> Bind();
  // After Bind: per output column, the select item it comes from (BoundBlock::spans).
  [[nodiscard]] const std::vector<SourceSpan>& OutputSpans() const { return select_.spans; }
  [[nodiscard]] bool NeedsGlobalRebind() const { return needs_global_rebind_; }
  [[nodiscard]] bool GlobalAggregate() const { return shape_ == Shape::kGlobal; }
  [[nodiscard]] const std::vector<Binding>& Bindings() const { return scope_.bindings(); }

 private:
  // ---- the input scope: the bindings' columns, and computed columns over them ----

  struct BindInputOf {
    arrow::Result<Typed> operator()(const sql::WindowCall& call) const {
      return binder.BindWindow(call);
    }
    Binder& binder;

    arrow::Result<Typed> operator()(const sql::ColumnRef& ref) const {
      std::string name = RefName(ref);
      auto resolved = binder.Resolve(ref, &name);
      if (!resolved.ok() && binder.shape_ == Shape::kProjection) {
        if (auto alias = binder.AliasFallback(ref, resolved.status())) {
          return *std::move(alias);
        }
      }
      ARROW_ASSIGN_OR_RAISE(BoundColumn column, std::move(resolved));
      return ColumnLeaf(column.id, column.type, std::move(name),
                        binder.scope_.StoredAsFloat(column.id));
    }
    arrow::Result<Typed> operator()(const sql::Literal& lit) const { return LiteralOperand(lit); }
    arrow::Result<Typed> operator()(const sql::AggregateCall& call) const {
      return binder.AggregateInCondition(call);
    }
    arrow::Result<Typed> operator()(const sql::UnaryExpr& unary) const {
      ARROW_ASSIGN_OR_RAISE(Typed operand, binder.BindInput(*unary.operand));
      return Negate(unary, std::move(operand));
    }
    arrow::Result<Typed> operator()(const sql::BinaryExpr& binary) const {
      ARROW_ASSIGN_OR_RAISE(Typed left, binder.BindInput(*binary.left));
      ARROW_ASSIGN_OR_RAISE(Typed right, binder.BindInput(*binary.right));
      return Arith(binary, std::move(left), std::move(right));
    }
    arrow::Result<Typed> operator()(const sql::LikeExpr& /*like*/) const { ConditionAsOperand(); }
    arrow::Result<Typed> operator()(const sql::InExpr& /*in*/) const { ConditionAsOperand(); }
    arrow::Result<Typed> operator()(const sql::BetweenExpr& /*between*/) const {
      ConditionAsOperand();
    }
    arrow::Result<Typed> operator()(const sql::IsNullExpr& /*is_null*/) const {
      ConditionAsOperand();
    }
    arrow::Result<Typed> operator()(const sql::DistinctFromExpr& /*distinct*/) const {
      ConditionAsOperand();
    }
    arrow::Result<Typed> operator()(const sql::FunctionCall& call) const {
      if (IsGroupingCall(call)) {
        // A row's set exists only above the aggregation: in WHERE, an aggregate's argument or a
        // projection, as DuckDB's binder says.
        return HasGroupBy(binder.stmt_)
                   ? BindError("GROUPING function is not supported here", call.span)
                   : binder.GroupingOutput(call);
      }
      return binder.BindFunction(call, [this](const sql::Expr& e) { return binder.BindInput(e); });
    }
    arrow::Result<Typed> operator()(const sql::CaseExpr& c) const {
      return binder.BindCase(
          c, [this](const sql::Expr& e) { return binder.BindInput(e); }, /*input=*/true);
    }
    arrow::Result<Typed> operator()(const sql::ExtractExpr& e) const {
      return binder.BindExtract(e, [this](const sql::Expr& x) { return binder.BindInput(x); });
    }
    arrow::Result<Typed> operator()(const sql::CastExpr& cast) const {
      return binder.BindCast(cast, [this](const sql::Expr& e) { return binder.BindInput(e); });
    }
    // A scalar subquery's value, in the per-row slot (ADR 0041's decision 9); the gate admits no
    // other kind of subquery as a value.
    arrow::Result<Typed> operator()(const sql::SubqueryExpr& s) const {
      if (s.kind != sql::SubqueryExpr::Kind::kScalar) {
        RejectedSubquery();
      }
      return binder.SubqueryValue(s, /*group=*/false);
    }
  };

  arrow::Result<Typed> BindInput(const sql::Expr& expr) {
    return std::visit(BindInputOf{.binder = *this}, static_cast<const sql::ExprNode&>(expr));
  }

  // The refusal of a value no overload of `spec`'s arity takes: unsupported where DuckDB has an
  // overload antb1 lacks, else a bind error, as DuckDB's.
  static arrow::Status RefusedValue(const FunctionOverload& spec, const Typed& value,
                                    SourceSpan span) {
    const LogicalType type = value.expr->type;
    if (spec.other_types_unsupported ||
        (spec.other_numbers_unsupported && (IsNumeric(type) || type == LogicalType::kDecimal))) {
      return UnsupportedError(std::format("{}() of {} values is not supported (only of {})",
                                          spec.refused_name, ToString(type), spec.needs),
                              span);
    }
    return BindError(
        std::format("{}() needs {}, but {}", spec.refused_name, spec.needs, DescribeOperand(value)),
        span);
  }

  // A function call with its first argument bound by `bind_arg` (the scope's binder).
  template <class BindArg>
  arrow::Result<Typed> BindFunction(const sql::FunctionCall& call, const BindArg& bind_arg,
                                    bool group_output = false) {
    if (IsCoalesce(call)) {
      return BindCoalesce(call, bind_arg);
    }
    const std::span<const FunctionOverload> overloads = FindFunction(call);
    if (overloads.empty()) {
      return UnsupportedError("this function is not supported", call.name_span);
    }
    const FunctionOverload* spec = WithArity(overloads, call.args.size());
    if (spec == nullptr) {
      const auto [least, most] = ArityRange(overloads);
      const std::string plural = least == 1 ? "" : "s";
      std::string takes = std::format("{} or {} arguments", least, most);
      if (most == kAnyNumber) {
        takes = std::format("at least {} argument{}", least, plural);
      } else if (least == most) {
        takes = std::format("{} argument{}", least, plural);
      }
      return BindError(
          std::format("{}() takes {}, not {}", overloads.front().name, takes, call.args.size()),
          call.span);
    }
    ARROW_ASSIGN_OR_RAISE(Typed value, bind_arg(call.args[spec->value_arg]));
    if (spec->variadic && !Accepts(spec->KindAt(0), value.expr->type)) {
      // Before the values after it, so that the first refused value is the one reported.
      return RefusedValue(*spec, value, call.args[spec->value_arg].span());
    }
    // DuckDB re-serializes a function's name, quoting it only where the identifier needs quoting:
    // `strlen` is plain however it was written (`"strlen"` and `"STRLEN"` included), while
    // `substring` -- a word DuckDB reserves -- is `main."substring"` when the call was written
    // unquoted and `"substring"` when it was quoted (in any case: DuckDB resolves a quoted function
    // name case-insensitively and prints it lower-cased).
    std::string name = FunctionNameOpening(call);
    std::vector<ExprPtr> literals;
    std::vector<ExprPtr> integers;
    std::vector<ExprPtr> values;  // a variadic function's values after the first
    for (std::size_t i = 0; i < call.args.size(); ++i) {
      name += i == 0 ? "" : ", ";
      if (i == spec->value_arg) {
        name += value.expr->name;
        continue;
      }
      if (spec->variadic) {
        ARROW_ASSIGN_OR_RAISE(const Typed arg, bind_arg(call.args[i]));
        if (!Accepts(spec->KindAt(i), arg.expr->type)) {
          return RefusedValue(*spec, arg, call.args[i].span());
        }
        name += arg.expr->name;
        values.push_back(arg.expr);
        continue;
      }
      if (spec->KindAt(i) == ArgKind::kPrecision) {
        // A constant integer expression of at least 0, as DuckDB's INTEGER precision; any other
        // precision (a negative one, a column) is unsupported.
        const auto folded = group_output && ReadsDuplicateGroupValue(call.args[i])
                                ? std::nullopt
                                : FoldTyped(call.args[i]);
        if (folded.has_value() && !folded->ok()) {
          return folded->status();
        }
        const std::optional<Int128> digits =
            folded.has_value() ? std::optional((**folded).value) : std::nullopt;
        if (!digits.has_value() || *digits < 0 || *digits > RangeOf(LogicalType::kInteger).max) {
          return UnsupportedError(std::format("{}() with a precision other than an integer "
                                              "constant of at least 0 is not supported",
                                              spec->name),
                                  call.args[i].span());
        }
        name += ExprName(call.args[i]);
        integers.push_back(std::make_shared<const Expr>(Expr{
            .node =
                ConstantExpr{.value = Constant{.type = LogicalType::kInteger, .value = *digits}},
            .type = LogicalType::kInteger,
            .name = ExprName(call.args[i])}));
        continue;
      }
      if (spec->KindAt(i) == ArgKind::kInteger) {
        ARROW_ASSIGN_OR_RAISE(const Typed arg, bind_arg(call.args[i]));
        if (!Accepts(ArgKind::kInteger, arg.expr->type)) {
          return BindError(std::format("argument {} of {}() must be an integer, but {}", i + 1,
                                       spec->name, DescribeOperand(arg)),
                           call.args[i].span());
        }
        name += arg.expr->name;
        integers.push_back(arg.expr);
        continue;
      }
      const auto* lit = std::get_if<sql::Literal>(&call.args[i]);
      if (lit == nullptr || lit->kind != sql::Literal::Kind::kString) {
        return BindError(
            std::format("argument {} of {}() must be a string literal", i + 1, spec->name),
            call.args[i].span());
      }
      name += LiteralName(*lit);
      // date_trunc's unit: the canonical unit its spelling (any case) means.
      const std::optional<DatePart> part =
          spec->function == Function::kDateTrunc ? FindDatePart(lit->text) : std::nullopt;
      const std::string text = part.has_value() ? std::string(part->unit) : lit->text;
      literals.push_back(std::make_shared<const Expr>(Expr{
          .node = ConstantExpr{.value = Constant{.type = LogicalType::kVarchar, .value = text}},
          .type = LogicalType::kVarchar,
          .name = LiteralName(*lit)}));
    }
    name += ')';
    // The overload whose value takes the value's type, among those of this arity.
    const auto chosen = std::ranges::find_if(overloads, [&](const FunctionOverload& o) {
      return o.TakesArgs(call.args.size()) && Accepts(o.args.at(o.value_arg), value.expr->type);
    });
    const SourceSpan value_span = call.args[spec->value_arg].span();
    if (chosen == overloads.end()) {
      return RefusedValue(*spec, value, value_span);
    }
    spec = &*chosen;
    if (value.stored_as_float && (spec->args.at(spec->value_arg) == ArgKind::kDouble ||
                                  spec->args.at(spec->value_arg) == ArgKind::kNumber)) {
      // DuckDB's FLOAT overload computes in FLOAT, and antb1 reads the column as DOUBLE.
      return UnsupportedError(std::format("{}() of a FLOAT column is not supported (antb1 reads "
                                          "FLOAT as DOUBLE, divergence D11)",
                                          spec->refused_name),
                              value_span);
    }
    const LogicalType type =
        spec->result.has_value() ? LogicalType(*spec->result) : value.expr->type;
    if (spec->function == Function::kEpochMs) {
      // toDateTime(t) is epoch_ms(t * 1000): the product is typed and checked as arithmetic.
      const sql::Literal thousand{
          .kind = sql::Literal::Kind::kInteger, .negative = false, .text = "1000", .span = {}};
      const sql::BinaryExpr product{.op = sql::BinaryOp::kMultiply,
                                    .left = sql::Box<sql::Expr>(call.args[0]),
                                    .right = sql::Box<sql::Expr>(sql::Expr(thousand)),
                                    .op_span = call.name_span,
                                    .span = call.span};
      ARROW_ASSIGN_OR_RAISE(Typed literal, LiteralOperand(thousand));
      ARROW_ASSIGN_OR_RAISE(value, Arith(product, std::move(value), std::move(literal)));
    }
    std::vector<ExprPtr> args{std::move(value.expr)};
    args.insert(args.end(), values.begin(), values.end());
    args.insert(args.end(), literals.begin(), literals.end());
    args.insert(args.end(), integers.begin(), integers.end());
    return Leaf(Expr{.node = FunctionExpr{.function = spec->function, .args = std::move(args)},
                     .type = type,
                     .name = std::move(name)});
  }

  // EXTRACT(field FROM source): BIGINT (epoch: DOUBLE) of a TIMESTAMP or DATE, named as DuckDB
  // names it.
  template <class BindArg>
  arrow::Result<Typed> BindExtract(const sql::ExtractExpr& e, const BindArg& bind_arg) {
    ARROW_ASSIGN_OR_RAISE(Typed source, bind_arg(*e.source));
    if (source.expr->type != LogicalType::kTimestamp && source.expr->type != LogicalType::kDate) {
      return BindError(
          std::format("EXTRACT needs a TIMESTAMP or DATE, but {}", DescribeOperand(source)),
          e.source->span());
    }
    const std::optional<DatePart> part = FindDatePart(e.field);
    if (!part.has_value() || part->field.empty()) {
      return UnsupportedError("this EXTRACT field is not supported", e.field_span);
    }
    const std::string field(part->field);
    std::string name =
        std::format("main.date_part('{}', {})", ExtractFieldName(e.field), source.expr->name);
    auto field_expr = std::make_shared<const Expr>(
        Expr{.node = ConstantExpr{.value = Constant{.type = LogicalType::kVarchar, .value = field}},
             .type = LogicalType::kVarchar,
             .name = "'" + field + "'"});
    return Leaf(Expr{.node = FunctionExpr{.function = Function::kExtract,
                                          .args = {std::move(source.expr), std::move(field_expr)}},
                     .type = field == "epoch" ? LogicalType::kDouble : LogicalType::kBigInt,
                     .name = std::move(name)});
  }

  // The column of an input-scope expression: a table column as is, anything else computed (once):
  // a WHERE operand (`where`) before the WHERE filter on computed columns, anything else after it,
  // so that it is computed only for the rows WHERE keeps.
  BoundColumn InputColumn(const Typed& t, bool where = false) {
    // An enclosing membership mark may move to the dependent join's outer input. Keep a definition
    // in the correlated layer so the conjunct extractor can read it as an outer-only condition.
    if (const auto* column = std::get_if<ColumnExpr>(&t.expr->node);
        column != nullptr && (!in_correlated_ || !outer_membership_conjunct_)) {
      // A binding's column is named as declared; a computed column (a select item) by its
      // expression.
      const std::optional<ColumnLocation> location = scope_.Find(column->id);
      return BoundColumn{
          .id = column->id,
          .name = location.has_value() ? scope_.column(*location).name : t.expr->name,
          .type = t.expr->type,
          .qualifier = location.has_value() ? scope_.Qualifier(location->binding) : std::string()};
    }
    // A conjunct that holds a value computes in its own filter's layer, above the slot's joins. Not
    // a HAVING one's: an input expression there is an aggregate's argument, computed below the
    // aggregation like any (HavingColumn routes the conjunct's own operands).
    if (in_slot_ != nullptr && clause_ != Clause::kHaving) {
      return ComputedColumn(t, in_slot_->exprs, in_slot_->ids);
    }
    Relation& relation = relations_[conjunct_relation_];
    // A correlated conjunct sits above this block's joins (ADR 0023), so what it computes cannot
    // go into a relation's layer, which sits below them.
    std::vector<ExprPtr>* layer = &input_exprs_;
    std::vector<ColumnId>* layer_ids = &input_ids_;
    if (in_correlated_) {
      layer = &correlated_exprs_;
      layer_ids = &correlated_ids_;
    } else if (where) {
      layer = &relation.where_exprs;
      layer_ids = &relation.where_ids;
    }
    std::vector<ExprPtr>& exprs = *layer;
    std::vector<ColumnId>& ids = *layer_ids;
    const auto same =
        std::ranges::find_if(exprs, [&](const ExprPtr& e) { return SameExpr(*e, *t.expr); });
    const auto k = Narrow<std::size_t>(same - exprs.begin());
    if (same == exprs.end()) {
      exprs.push_back(t.expr);
      ids.push_back(ids_.Next());
    }
    return BoundColumn{.id = ids[k], .name = t.expr->name, .type = t.expr->type};  // computed
  }

  template <class BindFn>
  arrow::Result<Typed> BindAggregateFilter(const sql::Expr& expr, const BindFn& bind, bool input) {
    if (!FilterConstant(expr)) {
      return BindBool(expr, bind, input);
    }
    const auto& literal = std::get<sql::Literal>(expr);
    constexpr auto kInteger = LogicalType::kInteger;
    const auto one = std::make_shared<const Expr>(
        Expr{.node = ConstantExpr{.value = {.type = kInteger, .value = Int128{1}}},
             .type = kInteger,
             .name = "1"});
    // A NULL condition selects the same rows as FALSE.
    return Leaf(Expr{.node = PredicateExpr{.predicate = {.kind = Predicate::Kind::kIsNull,
                                                         .column = BoundColumn{.type = kInteger}},
                                           .operands = {one}},
                     .type = LogicalType::kBoolean,
                     .name = LiteralName(literal)});
  }

  // FILTER evaluates both sides of AND and OR. Compute the leaves on all rows before
  // combining their BOOLEAN columns. CASE expressions within a leaf keep their own evaluation.
  ExprPtr EagerFilterOperands(ExprPtr expr, std::vector<ExprPtr>& exprs,
                              std::vector<ColumnId>& ids) {
    if (const auto* boolean = std::get_if<BoolExpr>(&expr->node)) {
      BoolExpr combined = *boolean;
      for (ExprPtr& operand : combined.args) {
        operand = EagerFilterOperands(std::move(operand), exprs, ids);
      }
      return Leaf(Expr{.node = std::move(combined), .type = expr->type, .name = expr->name}).expr;
    }
    const auto column = ComputedColumn(Typed{.expr = std::move(expr)}, exprs, ids);
    return ColumnLeaf(column.id, column.type, column.name, false).expr;
  }

  BoundColumn FilteredArgument(const std::optional<BoundColumn>& argument, ExprPtr filter,
                               std::vector<ExprPtr>& exprs, std::vector<ColumnId>& ids,
                               ComputeNode& masks) {
    constexpr auto kCountInput = LogicalType::kInteger;
    const auto value =
        argument ? ColumnLeaf(argument->id, argument->type, argument->name, false).expr
                 : std::make_shared<const Expr>(Expr{
                       .node = ConstantExpr{.value = {.type = kCountInput, .value = Int128{1}}},
                       .type = kCountInput,
                       .name = "1"});
    const bool eager = std::holds_alternative<BoolExpr>(filter->node);
    if (eager) {
      filter = EagerFilterOperands(std::move(filter), exprs, ids);
    }
    if (options_.trace != nullptr) {
      options_.trace->Decision("binding", "aggregate_filter", TraceOutcome::kApplied,
                               argument ? "mask_argument" : "mask_count_star",
                               {{"eager_boolean", eager}, {"window", &masks == &window_masks_}});
    }
    return ComputedColumn(
        Leaf(Expr{.node = CaseExpr{.whens = {std::move(filter)}, .thens = {value}},
                  .type = value->type,
                  .name = "filtered " + value->name}),
        masks.exprs, masks.ids);
  }

  // Materialize the original argument before masking it. DuckDB checks
  // argument expressions even on rows excluded by FILTER.
  arrow::Result<AggregateCall> BindAggregate(const sql::AggregateCall& call) {
    const bool previous_argument = std::exchange(aggregate_argument_, true);
    const bool previous_dry_run = std::exchange(dry_run_, false);
    const bool reads_enclosing = call.filter && !IsTrueFilterLiteral(**call.filter) &&
                                 (ReadsOuterColumn(**call.filter, visible_, clause_) ||
                                  (call.arg && ReadsOuterColumn(**call.arg, visible_, clause_)));
    const bool previous_safety = std::exchange(direct_filter_safety_, reads_enclosing);
    auto result = [&] -> arrow::Result<AggregateCall> {
      AggregateCall bound{.kind = AggKind::kCountStar, .span = call.span};
      if (call.arg) {
        const bool previous_correlation = filter_reads_correlated_value_;
        const bool previous_probe = std::exchange(unsafe_filter_probe_, false);
        auto argument = BindInput(**call.arg);
        filter_reads_correlated_value_ = previous_correlation;
        const bool unsafe_probe = std::exchange(unsafe_filter_probe_, previous_probe);
        ARROW_ASSIGN_OR_RAISE(const Typed value, std::move(argument));
        BoundColumn column = InputColumn(value);
        if (call.arg_column() == nullptr) {
          column.name = value.expr->name;
        }
        ARROW_ASSIGN_OR_RAISE(bound.type, AggregateType(call, column));
        bound.kind = call.distinct ? AggKind::kCountDistinct : ToPlan(call.kind);
        bound.arg = std::move(column);
        // The unmasked argument can also run on rows from unrelated groups.
        if (reads_enclosing &&
            (unsafe_probe || !SafeFilterInput(*value.expr) || CanFailOnGroup(bound))) {
          failing_filter_ = call.filter_span;
        }
      }
      if (call.filter && !IsTrueFilterLiteral(**call.filter)) {
        // An ordinary aggregate can feed a window, but its filter still reads
        // the rows before grouping and uses their subquery slot.
        const bool previous_window_input = std::exchange(window_input_, false);
        const bool previous_filter = std::exchange(aggregate_filter_, true);
        const bool previous_correlation = std::exchange(filter_reads_correlated_value_, false);
        const bool previous_probe = std::exchange(unsafe_filter_probe_, false);
        auto condition = BindAggregateFilter(
            **call.filter, [this](const sql::Expr& expr) { return BindInput(expr); },
            /*input=*/true);
        aggregate_filter_ = previous_filter;
        window_input_ = previous_window_input;
        const bool reads_correlated =
            std::exchange(filter_reads_correlated_value_, previous_correlation);
        const bool unsafe_probe = std::exchange(unsafe_filter_probe_, previous_probe);
        ARROW_ASSIGN_OR_RAISE(auto filter, std::move(condition));
        if ((reads_correlated || reads_enclosing) &&
            (unsafe_probe || !SafeFilterInput(*filter.expr, reads_enclosing))) {
          failing_filter_ = call.filter_span;
        }
        const bool float_arg = bound.arg && scope_.StoredAsFloat(bound.arg->id);
        auto masked = FilteredArgument(bound.arg, std::move(filter.expr), input_exprs_, input_ids_,
                                       aggregate_masks_);
        if (float_arg) {
          filtered_float_arguments_.insert(masked.id);
        }
        bound.arg = std::move(masked);
        if (bound.kind == AggKind::kCountStar) {
          bound.kind = AggKind::kCount;
        }
      }
      return bound;
    }();
    direct_filter_safety_ = previous_safety;
    aggregate_argument_ = previous_argument;
    dry_run_ = previous_dry_run;
    return result;
  }

  arrow::Result<Typed> BindWindow(const sql::WindowCall& call) {
    if (clause_ != Clause::kSelect && clause_ != Clause::kOrderBy) {
      return BindError("window functions are only allowed in SELECT and ORDER BY", call.span);
    }
    if (aggregate_argument_ || window_input_) {
      return BindError("window functions cannot be nested or occur inside an aggregate", call.span);
    }
    for (std::size_t i = 0; i < window_written_.size(); ++i) {
      if (sql::EqualIgnoringSpans(sql::Expr(window_written_[i]), sql::Expr(call))) {
        const WindowCall& known = windows_[i];
        if (options_.trace != nullptr) {
          options_.trace->Decision("binding", "window", TraceOutcome::kApplied, "reuse",
                                   {{"column_id", std::to_underlying(known.id)}});
        }
        return ColumnLeaf(known.id, known.type, known.name, window_float_[i]);
      }
    }
    WindowCall bound{.frame_omitted = !call.specification.frame,
                     .name = sql::ToSql(sql::Expr(call)),
                     .span = call.span,
                     .over_span = call.over_span};
    const std::string name = AsciiLower(call.name);
    if (name == "rank") {
      bound.kind = WindowCall::Kind::kRank;
    } else if (name == "row_number") {
      bound.kind = WindowCall::Kind::kRowNumber;
    }
    const auto operand = [&](const sql::Expr& expr,
                             bool* stored_as_float = nullptr) -> arrow::Result<BoundColumn> {
      const bool previous = std::exchange(window_input_, true);
      auto value = BindScoped(expr);
      window_input_ = previous;
      ARROW_ASSIGN_OR_RAISE(Typed typed, std::move(value));
      if (stored_as_float != nullptr) {
        *stored_as_float = typed.stored_as_float;
      }
      if (dry_run_) {
        return BoundColumn{.name = typed.expr->name, .type = typed.expr->type};
      }
      return ComputedColumn(typed, window_exprs_, window_ids_);
    };
    bool argument_float = false;
    for (const sql::Expr& arg : call.args) {
      ARROW_ASSIGN_OR_RAISE(BoundColumn column, operand(arg, &argument_float));
      bound.arguments.push_back(std::move(column));
    }
    if (bound.kind == WindowCall::Kind::kAggregate) {
      const sql::AggKind kind = WindowAggregate(call).value_or(sql::AggKind::kCountStar);
      bound.aggregate = ToPlan(kind);
      if (kind != sql::AggKind::kCountStar) {
        sql::AggregateCall aggregate{.kind = kind, .span = call.span};
        ARROW_ASSIGN_OR_RAISE(bound.type, AggregateType(aggregate, bound.arguments.at(0)));
      }
      bound.frame = call.specification.frame ? WindowCall::Frame::kRowsPrefix
                                             : WindowCall::Frame::kWholePartition;
    }
    // A count of no rows has the same value in every partition. Keep evaluating
    // keys that may fail, including columns produced by a derived input.
    const bool empty_count =
        call.filter && FilterConstant(**call.filter) && !IsTrueFilterLiteral(**call.filter) &&
        bound.kind == WindowCall::Kind::kAggregate && bound.aggregate == AggKind::kCountStar;
    const bool simple_input =
        empty_count && bound.frame == WindowCall::Frame::kWholePartition &&
        call.specification.order_by.empty() && shape_ == Shape::kProjection && !outer_encloses_ &&
        scope_.bindings().size() == 1 &&
        std::holds_alternative<TableSource>(scope_.bindings().front().source());
    const bool constant_zero =
        simple_input &&
        std::ranges::all_of(call.specification.partition_by, [](const sql::Expr& key) {
          return std::holds_alternative<sql::ColumnRef>(key);
        });
    if (call.filter && !IsTrueFilterLiteral(**call.filter) && !constant_zero) {
      const bool previous = std::exchange(window_input_, true);
      const bool previous_filter = std::exchange(aggregate_filter_, true);
      auto filter = BindAggregateFilter(
          **call.filter, [this](const sql::Expr& expr) { return BindScoped(expr); },
          /*input=*/shape_ == Shape::kProjection);
      aggregate_filter_ = previous_filter;
      window_input_ = previous;
      ARROW_ASSIGN_OR_RAISE(auto typed, std::move(filter));
      if (!dry_run_) {
        const auto argument =
            bound.arguments.empty() ? std::nullopt : std::optional{bound.arguments.front()};
        bound.arguments = {FilteredArgument(argument, std::move(typed.expr), window_exprs_,
                                            window_ids_, window_masks_)};
        if (bound.aggregate == AggKind::kCountStar) {
          bound.aggregate = AggKind::kCount;
        }
      }
    }
    for (const sql::Expr& expr : call.specification.partition_by) {
      ARROW_ASSIGN_OR_RAISE(BoundColumn column, operand(expr));
      if (column.type == LogicalType::kBoolean) {
        return UnsupportedError("W11b: BOOLEAN window keys are not supported", expr.span());
      }
      bound.partition_by.push_back(std::move(column));
    }
    for (const sql::WindowOrder& key : call.specification.order_by) {
      ARROW_ASSIGN_OR_RAISE(BoundColumn column, operand(*key.expr));
      if (column.type == LogicalType::kBoolean) {
        return UnsupportedError("W11b: BOOLEAN window ordering is not supported", key.span);
      }
      // An independent scalar is a peer on every row. Keep its join for eager
      // checks, but skip sorting on it. A grouping key may have identical
      // SQL text and still vary when a grouping set pads it with NULL.
      if (bound.kind != WindowCall::Kind::kAggregate &&
          std::holds_alternative<sql::SubqueryExpr>(*key.expr) &&
          IndependentWindowScalar(column.id)) {
        if (options_.trace != nullptr) {
          options_.trace->Decision("binding", "window", TraceOutcome::kSkipped,
                                   "independent_scalar_order",
                                   {{"column_id", std::to_underlying(column.id)}});
        }
        continue;
      }
      bound.order_by.push_back(
          SortKey{.column = std::move(column),
                  .descending = key.direction == sql::WindowOrder::Direction::kDesc,
                  .nulls_first = key.nulls == sql::WindowOrder::Nulls::kFirst});
    }
    if (options_.trace != nullptr) {
      std::string_view reason = empty_count ? "retain_filtered_count" : "new_window";
      if (constant_zero) {
        reason = "constant_zero";
      }
      options_.trace->Decision(
          "binding", "window", dry_run_ ? TraceOutcome::kSkipped : TraceOutcome::kApplied,
          dry_run_ ? "bind_only" : reason,
          {{"partition_keys", bound.partition_by.size()},
           {"order_keys", bound.order_by.size()},
           {"whole_partition", bound.frame == WindowCall::Frame::kWholePartition},
           {"simple_input", simple_input},
           {"computed_partition", simple_input && !constant_zero}});
    }
    if (constant_zero) {
      return Leaf(Expr{.node = ConstantExpr{.value = {.type = bound.type, .value = Int128{0}}},
                       .type = bound.type,
                       .name = std::move(bound.name)});
    }
    bound.id = ids_.Next();
    const bool float_result =
        argument_float && (bound.aggregate == AggKind::kMin || bound.aggregate == AggKind::kMax);
    // EXISTS can discard the selected window after checking its operand types.
    // Its dry-run subqueries have no input columns to put in the plan.
    if (!dry_run_) {
      windows_.push_back(bound);
      window_written_.push_back(call);
      window_float_.push_back(float_result);
    }
    return ColumnLeaf(bound.id, bound.type, bound.name, float_result);
  }

  // ---- the output scope: the aggregation's keys and aggregates ----

  struct SumRewrite {
    Typed other;  // SUM(other + constant): the argument without its constant, bound
    Int128 constant = 0;
  };

  // DuckDB's sum rewriter, in a query that groups by no key (no GROUP BY, or one of empty grouping
  // sets alone), over the argument as DuckDB's expression rewriter leaves it, which it runs first
  // (RewriteArithmetic: a chain's constants first and folded, x + 0 as x): SUM(other + c) (either
  // order), c a constant antb1 folds -- one that overflows its type is none, since it stays
  // unfolded, nor is a function of constants (divergence D33) -- and the sum of a signed integer
  // type, is
  // SUM(other) + c * COUNT(other), in HUGEINT: the addition is never computed, so it never
  // overflows. So SUM(x + 1 + 2) is SUM(x) + 3 * COUNT(x), and SUM(x + 2147483647 + 1) computes
  // (2147483647 + 1) + x and fails, as in DuckDB. Not in a correlated block, whose aggregation
  // DuckDB has given groups by the time its rewriter runs: there the addition is computed, as in
  // DuckDB, and the SUM stays one that ADR 0023's Path 2 answers.
  arrow::Result<std::optional<SumRewrite>> RewritableSum(const sql::AggregateCall& call) {
    if (call.kind != sql::AggKind::kSum) {
      return std::nullopt;
    }
    const auto refuse = [&](std::string_view reason) -> std::optional<SumRewrite> {
      if (options_.trace != nullptr) {
        options_.trace->Decision("binding", "rewrite_sum", TraceOutcome::kRejected, reason);
      }
      return std::nullopt;
    };
    if (HasGroupingKeys(stmt_)) {
      return refuse("grouping_keys");
    }
    if (call.distinct || call.filter) {
      return refuse(call.distinct ? "distinct" : "filter");
    }
    if (!call.arg.has_value() || Correlated()) {
      return refuse(call.arg ? "correlated" : "no_argument");
    }
    const bool argument = std::exchange(aggregate_argument_, true);
    const bool dry_run = std::exchange(dry_run_, false);  // as BindAggregate's
    const arrow::Result<Typed> whole = BindInput(**call.arg);
    aggregate_argument_ = argument;
    dry_run_ = dry_run;
    ARROW_RETURN_NOT_OK(whole.status());
    auto rewrite = SumRewriteOf(RewriteArithmetic(whole->expr, options_.trace));
    if (!rewrite) {
      return refuse("no_signed_constant_addition");
    }
    return rewrite;
  }

  // The sum rewrite of SUM(arg) for a bound and rewritten `arg`, or std::nullopt.
  static std::optional<SumRewrite> SumRewriteOf(const ExprPtr& arg) {
    const auto* add = std::get_if<ArithExpr>(&arg->node);
    if (add == nullptr || add->op != ArithOp::kAdd || !IsSignedInteger(arg->type)) {
      return std::nullopt;
    }
    const std::optional<Int128> right = IntegerConstant(*add->right);
    const std::optional<Int128> left = IntegerConstant(*add->left);
    if (right.has_value() == left.has_value()) {
      return std::nullopt;  // no constant, or two that DuckDB leaves unfolded
    }
    // `other` of any integer type: DuckDB reads one narrower than the sum through a cast.
    const ExprPtr& other = right.has_value() ? add->left : add->right;
    if (!IsInteger(other->type)) {
      return std::nullopt;
    }
    return SumRewrite{.other = Typed{.expr = other}, .constant = right.value_or(left.value_or(0))};
  }

  // The aggregate as an output column (added as a hidden aggregate when the select list lacks it);
  // a rewritten SUM as its expression over SUM and COUNT.
  arrow::Result<Typed> AggregateOutput(const sql::AggregateCall& call) {
    if (clause_ == Clause::kSelect) {
      ARROW_ASSIGN_OR_RAISE(auto outer, SelectAggregateOwner(call));
      if (outer.has_value()) {
        return std::move(*outer);
      }
    } else {
      ARROW_ASSIGN_OR_RAISE(const auto owner, OutputAggregateOwner(call, clause_));
      if (owner.has_value()) {
        return ForwardAggregate(call, *owner);
      }
    }
    ARROW_ASSIGN_OR_RAISE(const auto rewrite, RewritableSum(call));
    if (rewrite.has_value()) {
      return RewrittenSum(*rewrite, call.span, ResultName(call));
    }
    ARROW_ASSIGN_OR_RAISE(AggregateCall bound, BindAggregate(call));
    return HiddenAggregate(std::move(bound), ResultName(call));
  }

  // SUM(other) + c * COUNT(other) in HUGEINT, named `name`. SUM(other) is rewritten again where it
  // has the shape, as DuckDB applies its rule again through the aggregate it adds, and COUNT counts
  // `other` as it is: SUM(1 + (2 + x)), whose constants lead and so stay apart, is
  // SUM(x) + 2 * COUNT(x) + 1 * COUNT(2 + x), which computes 2 + x, as DuckDB does.
  arrow::Result<Typed> RewrittenSum(const SumRewrite& rewrite, SourceSpan span, std::string name) {
    if (options_.trace != nullptr) {
      options_.trace->Decision("binding", "rewrite_sum", TraceOutcome::kApplied,
                               "sum_plus_scaled_count",
                               {{"type", std::to_underlying(rewrite.other.expr->type.id())}});
    }
    const std::string& other = rewrite.other.expr->name;
    Typed sum_column;
    if (const auto again = SumRewriteOf(rewrite.other.expr)) {
      ARROW_ASSIGN_OR_RAISE(sum_column, RewrittenSum(*again, span, std::format("sum({})", other)));
    } else {
      ARROW_ASSIGN_OR_RAISE(sum_column, BoundAggregate(sql::AggKind::kSum, rewrite.other, span,
                                                       std::format("sum({})", other)));
    }
    const std::string count_name = std::format("count({})", other);
    ARROW_ASSIGN_OR_RAISE(Typed count_column,
                          BoundAggregate(sql::AggKind::kCount, rewrite.other, span, count_name));
    const std::string constant_name = Int128ToString(rewrite.constant);
    auto constant = std::make_shared<const Expr>(
        Expr{.node = ConstantExpr{.value = Constant{.type = LogicalType::kHugeInt,
                                                    .value = rewrite.constant}},
             .type = LogicalType::kHugeInt,
             .name = constant_name});
    auto product = std::make_shared<const Expr>(
        Expr{.node = ArithExpr{.op = ArithOp::kMultiply,
                               .left = std::move(constant),
                               .right = std::move(count_column.expr)},
             .type = LogicalType::kHugeInt,
             .name = std::format("({} * {})", constant_name, count_name)});
    return Leaf(Expr{.node = ArithExpr{.op = ArithOp::kAdd,
                                       .left = std::move(sum_column.expr),
                                       .right = std::move(product)},
                     .type = LogicalType::kHugeInt,
                     .name = std::move(name)});
  }

  // A SUM or a COUNT of a bound argument, as an output column named `name`.
  arrow::Result<Typed> BoundAggregate(sql::AggKind kind, const Typed& arg, SourceSpan span,
                                      std::string name) {
    const sql::AggregateCall call{.kind = kind, .arg = {}, .distinct = false, .span = span};
    AggregateCall bound{.kind = ToPlan(kind), .span = span};
    BoundColumn column = InputColumn(arg);
    ARROW_ASSIGN_OR_RAISE(bound.type, AggregateType(call, column));
    bound.arg = std::move(column);
    return HiddenAggregate(std::move(bound), std::move(name));
  }

  // A bound aggregate as an output column named `name`: the select list's or a hidden one's of the
  // same call, added as a hidden aggregate when there is none.
  Typed HiddenAggregate(AggregateCall bound, std::string name) {
    const auto same = std::ranges::find_if(
        select_.aggregates, [&](const AggregateCall& a) { return SameCall(a, bound); });
    const auto index = Narrow<std::size_t>(same - select_.aggregates.begin());
    if (same == select_.aggregates.end()) {
      bound.id = ids_.Next();
      select_.aggregates.push_back(std::move(bound));
    }
    const AggregateCall& agg = select_.aggregates[index];
    return ColumnLeaf(agg.id, agg.type, std::move(name), FloatResult(agg));
  }

  // GROUPING(k1, ..., kn) as an output column of the grouping-sets node (added when new): a BIGINT,
  // bit n-1-i set when k_i is not in the row's set. Each argument must be a GROUP BY key as an
  // expression -- not an alias, not a position -- as DuckDB matches them; the arguments bind first,
  // so an outer query's column is refused as any outer reference there is.
  arrow::Result<Typed> GroupingOutput(const sql::FunctionCall& call) {
    std::vector<ExprPtr> args;
    args.reserve(call.args.size());
    for (const sql::Expr& arg : call.args) {
      auto bound = BindInput(arg);
      const auto detail = bound.ok() ? nullptr : GetSqlError(bound.status());
      if (!bound.ok() && (detail == nullptr || detail->kind() != SqlErrorDetail::Kind::kBind)) {
        return bound.status();
      }
      args.push_back(bound.ok() ? bound->expr : nullptr);
    }
    if (!HasGroupBy(stmt_)) {
      return BindError("GROUPING statement cannot be used without groups", call.span);
    }
    if (call.args.empty()) {
      return BindError("GROUPING needs at least one argument", call.span);
    }
    if (call.args.size() >= 64) {
      return BindError("GROUPING statement cannot have more than 64 groups", call.span);
    }
    GroupingCall bound{.args = {}, .id = kNoColumnId, .span = call.span};
    std::string name = "GROUPING(";
    for (std::size_t i = 0; i < args.size(); ++i) {
      const auto* ref = std::get_if<sql::ColumnRef>(&call.args[i]);
      const auto alias_key = ref == nullptr ? std::nullopt : RepeatedNamedGroupKey(*ref);
      auto key = alias_key;
      if (!key && duplicate_group_key_ && IsDuplicateGroupLiteral(call.args[i])) {
        key = duplicate_group_key_;
      }
      if (!key && args[i]) {
        key = MatchingGroupKey(*args[i]);
      }
      if (!key && constant_group_item_ && args[i] != nullptr && IsConstantExpr(*args[i])) {
        // DuckDB groups by a constant item, so GROUPING of it is 0; antb1 keeps no key for one.
        return UnsupportedError("GROUPING of a constant GROUP BY item is not supported",
                                call.args[i].span());
      }
      if (!key) {
        return BindError(std::format("GROUPING child \"{}\" must be a grouping column",
                                     sql::ToSql(call.args[i])),
                         call.args[i].span());
      }
      bound.args.push_back(*key);
      name += std::format("{}{}", i == 0 ? "" : ", ", alias_key ? ref->name : args[i]->name);
    }
    name += ')';
    const auto same = std::ranges::find_if(
        grouping_calls_, [&](const GroupingCall& c) { return c.args == bound.args; });
    if (same != grouping_calls_.end()) {
      return ColumnLeaf(same->id, LogicalType::kBigInt, name, false);
    }
    bound.id = ids_.Next();
    grouping_calls_.push_back(bound);
    return ColumnLeaf(bound.id, LogicalType::kBigInt, name, false);
  }

  // DuckDB's MIN and MAX of a FLOAT column are FLOAT; the other aggregates are not.
  [[nodiscard]] bool FloatResult(const AggregateCall& agg) const {
    return (agg.kind == AggKind::kMin || agg.kind == AggKind::kMax) && agg.arg.has_value() &&
           (scope_.StoredAsFloat(agg.arg->id) || filtered_float_arguments_.contains(agg.arg->id));
  }

  // A reference to an expression reads its last matching grouping slot, as in
  // DuckDB. Only equivalent directly written keys share a slot in grouping sets.
  [[nodiscard]] std::optional<std::size_t> FindGroupKey(const auto& matches,
                                                        bool direct_only = false) const {
    for (std::size_t i = key_exprs_.size(); i > 0; --i) {
      const auto key = i - 1;
      if ((!direct_only || select_group_keys_.empty() || select_group_keys_[key] == 0) &&
          matches(*key_exprs_[key])) {
        return key;
      }
    }
    return std::nullopt;
  }

  [[nodiscard]] std::optional<std::size_t> KeyOf(ColumnId id) const {
    return FindGroupKey([&](const Expr& expr) {
      const auto* key = std::get_if<ColumnExpr>(&expr.node);
      return key != nullptr && key->id == id;
    });
  }

  [[nodiscard]] std::optional<std::size_t> MatchingGroupKey(const Expr& expr,
                                                            bool direct_only = false) const {
    return FindGroupKey([&](const Expr& key) { return SameExpr(key, expr); }, direct_only);
  }

  [[nodiscard]] std::optional<std::size_t> KeyOfItem(std::size_t i) const {
    if (i < group_key_of_item_.size() && group_key_of_item_[i]) {
      return group_key_of_item_[i];
    }
    const auto [kind, index] = select_.items[i];
    return kind == ItemKind::kColumn ? KeyOf(select_.columns[index].id) : std::nullopt;
  }

  // A name written after its ordinal denotes the duplicate slot, independently
  // of the expression and select-item lookups above.
  [[nodiscard]] std::optional<std::size_t> RepeatedNamedGroupKey(const sql::ColumnRef& ref) const {
    if (!ref.qualifier.empty() ||
        scope_.LookUp(ref, visible_).outcome != Lookup::Outcome::kMissing) {
      return std::nullopt;
    }
    const auto item = FindAlias(select_, ref.name);
    if (item && *item < repeated_named_group_keys_.size()) {
      return repeated_named_group_keys_[*item];
    }
    return std::nullopt;
  }

  static Typed DuplicateGroupValue() {
    return Leaf(Expr{
        .node = ConstantExpr{.value = Constant{.type = LogicalType::kInteger, .value = Int128{42}}},
        .type = LogicalType::kInteger,
        .name = "42"});
  }

  static bool IsDuplicateGroupLiteral(const sql::Literal& literal) {
    return literal.kind == sql::Literal::Kind::kInteger && !literal.negative &&
           literal.text == "42";
  }

  static bool IsDuplicateGroupLiteral(const sql::Expr& expr) {
    const auto* literal = std::get_if<sql::Literal>(&expr);
    return literal != nullptr && IsDuplicateGroupLiteral(*literal);
  }

  [[nodiscard]] std::optional<std::size_t> PaddedDuplicateGroupKey() const {
    return stmt_.grouping.empty() ? std::nullopt : duplicate_group_key_;
  }

  [[nodiscard]] bool ReadsDuplicateGroupValue(const sql::Expr& expr) const {
    if (!PaddedDuplicateGroupKey() || std::holds_alternative<sql::AggregateCall>(expr)) {
      return false;
    }
    if (IsDuplicateGroupLiteral(expr)) {
      return true;
    }
    return std::ranges::any_of(sql::ChildExpressions(expr), [this](const sql::Expr* child) {
      return ReadsDuplicateGroupValue(*child);
    });
  }

  [[nodiscard]] std::optional<sql::Expr> LoweredGroupedDistinctFrom(
      const sql::DistinctFromExpr& distinct, bool input) const {
    return LoweredDistinctFrom(
        distinct, [&](const sql::Expr& side) { return !input && ReadsDuplicateGroupValue(side); });
  }

  [[nodiscard]] bool InListReadsDuplicateGroupValue(const sql::Expr& expr) const {
    const auto* in = std::get_if<sql::InExpr>(&expr);
    return in != nullptr && PaddedDuplicateGroupKey() &&
           std::ranges::any_of(in->list, [this](const sql::Expr& value) {
             return ReadsDuplicateGroupValue(value);
           });
  }

  [[nodiscard]] std::optional<std::size_t> GroupedLiteralKey(std::size_t constant) const {
    return std::ranges::contains(select_.duplicate_literals, constant) ? PaddedDuplicateGroupKey()
                                                                       : std::nullopt;
  }

  [[nodiscard]] std::optional<Typed> GroupedLiteralItem(std::size_t item) const {
    if (const auto key = GroupedLiteralKey(select_.items[item].second)) {
      return ColumnLeaf(key_ids_[*key], LogicalType::kInteger, select_.output[item].name, false);
    }
    return std::nullopt;
  }

  Typed RepeatedGroupAliasValue(const sql::ColumnRef& ref, std::size_t key) const {
    return stmt_.grouping.empty() ? DuplicateGroupValue()
                                  : ColumnLeaf(key_ids_[key], keys_[key].type, ref.name, false);
  }

  static arrow::Status NotGrouped(std::string_view name, SourceSpan span) {
    return BindError(std::format("column '{}' must appear in the GROUP BY clause or be inside an "
                                 "aggregate function",
                                 name),
                     span);
  }

  // An expression over the aggregation's output that is no GROUP BY key (see BindOutput).
  struct BindOutputOf {
    arrow::Result<Typed> operator()(const sql::WindowCall& call) const {
      return binder.BindWindow(call);
    }
    Binder& binder;

    arrow::Result<Typed> operator()(const sql::ColumnRef& ref) const {
      auto resolved = binder.Resolve(ref);
      if (!resolved.ok()) {
        if (auto alias = binder.AliasFallback(ref, resolved.status())) {
          return *std::move(alias);
        }
        return resolved.status();
      }
      if ((binder.OuterSelectItem() || binder.scope_.checks_aggregate_argument()) &&
          !binder.scope_.Find(resolved->id).has_value()) {
        return ColumnLeaf(resolved->id, resolved->type, resolved->name,
                          binder.scope_.StoredAsFloat(resolved->id));
      }
      return NotGrouped(WrittenName(ref), ref.span);
    }
    arrow::Result<Typed> operator()(const sql::Literal& lit) const { return LiteralOperand(lit); }
    arrow::Result<Typed> operator()(const sql::AggregateCall& call) const {
      return binder.AggregateOutput(call);
    }
    arrow::Result<Typed> operator()(const sql::UnaryExpr& unary) const {
      ARROW_ASSIGN_OR_RAISE(Typed operand, binder.BindOutput(*unary.operand));
      return Negate(unary, std::move(operand));
    }
    arrow::Result<Typed> operator()(const sql::BinaryExpr& binary) const {
      ARROW_ASSIGN_OR_RAISE(Typed left, binder.BindOutput(*binary.left));
      ARROW_ASSIGN_OR_RAISE(Typed right, binder.BindOutput(*binary.right));
      return Arith(binary, std::move(left), std::move(right));
    }
    arrow::Result<Typed> operator()(const sql::LikeExpr& /*like*/) const { ConditionAsOperand(); }
    arrow::Result<Typed> operator()(const sql::InExpr& /*in*/) const { ConditionAsOperand(); }
    arrow::Result<Typed> operator()(const sql::BetweenExpr& /*between*/) const {
      ConditionAsOperand();
    }
    arrow::Result<Typed> operator()(const sql::IsNullExpr& /*is_null*/) const {
      ConditionAsOperand();
    }
    arrow::Result<Typed> operator()(const sql::DistinctFromExpr& /*distinct*/) const {
      ConditionAsOperand();
    }
    arrow::Result<Typed> operator()(const sql::FunctionCall& call) const {
      if (IsGroupingCall(call)) {
        return binder.GroupingOutput(call);
      }
      return binder.BindFunction(
          call, [this](const sql::Expr& e) { return binder.BindOutput(e); },
          /*group_output=*/true);
    }
    arrow::Result<Typed> operator()(const sql::CaseExpr& c) const {
      return binder.BindCase(
          c, [this](const sql::Expr& e) { return binder.BindOutput(e); }, /*input=*/false);
    }
    arrow::Result<Typed> operator()(const sql::ExtractExpr& e) const {
      return binder.BindExtract(e, [this](const sql::Expr& x) { return binder.BindOutput(x); });
    }
    arrow::Result<Typed> operator()(const sql::CastExpr& cast) const {
      return binder.BindCast(
          cast, [this](const sql::Expr& e) { return binder.BindOutput(e); },
          /*group_output=*/true);
    }
    // A scalar subquery's value, in HAVING's slot (ADR 0041's decision 9).
    arrow::Result<Typed> operator()(const sql::SubqueryExpr& s) const {
      if (s.kind != sql::SubqueryExpr::Kind::kScalar) {
        RejectedSubquery();
      }
      return binder.SubqueryValue(s, /*group=*/true);
    }
  };

  // An expression over the aggregation's output: a subexpression equal to a GROUP BY key is that
  // key, an aggregate its column; any other column is a bind error.
  arrow::Result<Typed> BindOutput(const sql::Expr& expr) {
    if (const auto key = PaddedDuplicateGroupKey(); key && IsDuplicateGroupLiteral(expr)) {
      return ColumnLeaf(key_ids_[*key], LogicalType::kInteger, "42", false);
    }
    if (const auto* ref = std::get_if<sql::ColumnRef>(&expr); ref != nullptr) {
      if (const auto key = RepeatedNamedGroupKey(*ref)) {
        return RepeatedGroupAliasValue(*ref, *key);
      }
    }
    // A GROUP BY key that holds a subquery's value has bound it per row before (ADR 0041's SQ2b),
    // so the speculation only looks values up: binding one as an input would plant its join per
    // row, below the aggregation. Saved and restored, so that a nested speculation cannot end it.
    if (!sql::ContainsWindow(expr) && !ContainsAggregate(expr) &&
        !std::holds_alternative<sql::Literal>(expr)) {
      const bool lookup_only = std::exchange(lookup_only_, true);
      auto input = BindInput(expr);
      lookup_only_ = lookup_only;
      if (input.ok()) {
        if (const auto key = MatchingGroupKey(*input->expr)) {
          return ColumnLeaf(key_ids_[*key], keys_[*key].type, input->expr->name,
                            input->stored_as_float);
        }
      }
    }
    return std::visit(BindOutputOf{.binder = *this}, static_cast<const sql::ExprNode&>(expr));
  }

  // The column of an output-scope expression: an output column as is, anything else computed
  // above the aggregation (once).
  BoundColumn OutputColumn(const Typed& t) { return ComputedColumn(t, post_exprs_, post_ids_); }
  // The same for an operand of a HAVING condition, computed below HAVING's filter -- or, for a
  // conjunct that holds a value, in its own filter's layer, above HAVING's slot joins.
  BoundColumn HavingColumn(const Typed& t) {
    if (in_slot_ != nullptr) {
      return ComputedColumn(t, in_slot_->exprs, in_slot_->ids);
    }
    return ComputedColumn(t, having_exprs_, having_ids_);
  }
  // A HAVING operand: a key or a select alias first, the alias of an expression item as its
  // expression (ResolveHavingName), anything else over the aggregation's output.
  arrow::Result<Typed> BindHavingOperand(const sql::Expr& e) {
    if (const auto* ref = std::get_if<sql::ColumnRef>(&e)) {
      ARROW_ASSIGN_OR_RAISE(auto resolved, ResolveHavingName(*ref));
      if (resolved.has_value()) {
        return *std::move(resolved);
      }
    }
    return BindOutput(e);
  }
  BoundColumn ComputedColumn(const Typed& t, std::vector<ExprPtr>& exprs,
                             std::vector<ColumnId>& ids) {
    if (const auto* column = std::get_if<ColumnExpr>(&t.expr->node)) {
      return BoundColumn{.id = column->id,
                         .name = t.expr->name,
                         .type = t.expr->type,
                         .qualifier = QualifierOf(column->id)};
    }
    const auto same =
        std::ranges::find_if(exprs, [&](const ExprPtr& e) { return SameExpr(*e, *t.expr); });
    const auto k = Narrow<std::size_t>(same - exprs.begin());
    if (same == exprs.end()) {
      exprs.push_back(t.expr);
      ids.push_back(ids_.Next());
    }
    return BoundColumn{.id = ids[k], .name = t.expr->name, .type = t.expr->type};
  }

  // An expression of the select list, HAVING or ORDER BY in the query's scope: the input scope of a
  // projection, else the output scope.
  arrow::Result<Typed> BindScoped(const sql::Expr& expr) {
    return shape_ == Shape::kProjection ? BindInput(expr) : BindOutput(expr);
  }

  BoundColumn ScopedColumn(const Typed& t) {
    return shape_ == Shape::kProjection && !PostWindow() ? InputColumn(t) : OutputColumn(t);
  }

  // ---- clauses ----

  arrow::Status BindSelectList();
  // The relations a conjunct reads, ascending: each of its column references looked up in the
  // visibility it binds in, taking the binding of every one that resolves. A reference that does
  // not resolve contributes nothing, so the conjunct keeps its usual path and its usual error.
  // Nothing is bound and no id is minted.
  [[nodiscard]] std::vector<std::size_t> RelationsRead(const sql::Expr& expr) const;
  // The relations a bound expression reads, ascending (its columns that are a binding's).
  [[nodiscard]] std::vector<std::size_t> RelationsOf(const Expr& expr) const;
  arrow::Status BindElement(const sql::Expr& element,
                            const std::vector<const sql::Expr*>& siblings);
  arrow::Status BindConjunct(const sql::Expr& conjunct, SourceSpan element);
  // A conjunct classified in the block `block_` already descended to, by the relations it reads.
  arrow::Status ClassifyConjunct(const sql::Expr& conjunct, SourceSpan element,
                                 const std::vector<std::size_t>& bindings);
  // The block a conjunct over `bindings` is classified in: this one, or, while they all sit in the
  // left input of a single outer join unit of it, that input (ADR 0022's "One relation" rule, whose
  // conjunct moves on into the unit's left input and may become a key there). A conjunct that
  // reads the null-supplying side stops at the unit, so it filters its rows, padded ones included.
  // The innermost outer join unit whose left input holds the inner join at FROM position `item`
  // and that pads that input (a FULL JOIN), or std::nullopt.
  [[nodiscard]] std::optional<std::size_t> PaddedUnitAround(std::size_t item) const;
  [[nodiscard]] std::size_t DescendTo(std::size_t block,
                                      const std::vector<std::size_t>& bindings) const;
  // The blocks and outer join units of the FROM list, before anything is classified.
  void BuildBlocks();
  std::size_t NewBlock(std::vector<std::size_t> relations);
  // The ON of the LEFT JOIN at FROM position `item`, classified into unit `u`.
  arrow::Status BindUnitOn(std::size_t u, const sql::FromItem& item);
  arrow::Status BindUnitConjunct(std::size_t u, const sql::Expr& conjunct, SourceSpan element);
  // A conjunct over one relation at most: routed to it, as a single-table WHERE conjunct is.
  arrow::Status BindOnOneRelation(const sql::Expr& conjunct, SourceSpan element,
                                  std::size_t relation);
  // A conjunct over two or more relations: a join key when it is an equality of two single-relation
  // sides that share a key type, else a residual of the join that first has all its relations.
  arrow::Status BindAcrossRelations(const sql::Expr& conjunct,
                                    const std::vector<std::size_t>& relations);
  // The relation of block `block` that holds binding `binding`, by its index in that block: the
  // binding itself, or the outer join unit it is an input of. std::nullopt when the block holds it
  // nowhere, which only an enclosing block's conjunct can ask.
  [[nodiscard]] std::optional<std::size_t> LocalOf(std::size_t block, std::size_t binding) const;
  // Whether relation `r` holds binding `binding`: it is that binding's relation, or a LEFT JOIN
  // unit one of whose inputs holds it, however deeply nested.
  [[nodiscard]] bool HoldsBinding(std::size_t r, std::size_t binding) const;
  // Whether block `block` holds binding `binding`, through any of its relations.
  [[nodiscard]] bool BlockHolds(std::size_t block, std::size_t binding) const;
  // The relations of block `block` that `bindings` read, by their indices there, ascending.
  [[nodiscard]] std::vector<std::size_t> LocalsOf(std::size_t block,
                                                  const std::vector<std::size_t>& bindings) const;
  // The column of a join key's side on relation `r`: the side itself when it is already a column
  // of that relation of type `type`, else its exact widening, computed on the relation's branch.
  BoundColumn JoinKeyColumn(std::size_t r, const ExprPtr& side, LogicalType type);
  // The domain of a key side for the join order (KeyDomain): a plain column of a table's binding
  // has one, any other expression none. A cast keeps it, an exact widening being injective.
  [[nodiscard]] std::optional<int64_t> KeyDomainOf(const Expr& side);
  arrow::Status BindWhere();
  // A subquery conjunct's block, bound and checked for the join it becomes (ADR 0022's J5): the
  // plan its join builds, the column of its value -- IN's set, a scalar's value (an uncorrelated
  // scalar of any shape through its single value, ADR 0041's decision 4), an uncorrelated EXISTS's
  // count (decision 5) -- and whether it reads an enclosing block.
  struct SubqueryBlock {
    LogicalNodePtr right;
    BindingColumn column;
    JoinKind scalar_kind = JoinKind::kOneRow;
    LogicalType type;  // the column's, which a BindingColumn holds as an optional
    bool correlated = false;
    bool used_middle_key = false;
    // The ids its plan reads from the blocks enclosing it (FreeVariables): empty exactly when it is
    // not correlated. One text binds to the ids its outer names resolve to (ADR 0041's SQ5).
    std::vector<ColumnId> free;
    bool used_group_alias = false;
  };
  arrow::Result<SubqueryBlock> BindSubqueryBlock(const SubqueryConjunct& form, bool having,
                                                 bool where_exists = false);
  // The key type of an IN subquery's join, of its probe and its set's column, or its refusal.
  arrow::Result<LogicalType> InKeyType(const Typed& probe, LogicalType set,
                                       const sql::SubqueryExpr& s) const;
  void InKeys(SubqueryJoin& join, const Typed& probe, const SubqueryBlock& block, LogicalType type,
              SourceSpan span);
  // A subquery's value (ADR 0041's decisions 9 and 10), in HAVING's slot (`group`) or else the
  // per-row slot: its block bound once per slot, the first binding planting its one-row join there,
  // and its column read as one of the scope.
  arrow::Result<Typed> SubqueryValue(const sql::SubqueryExpr& s, bool group);
  // A block's one-row join, planted in its slot -- a dependent join where the block is correlated
  // (ADR 0041's SQ5), in the slot's tail where the select list binds it (SQ5b) -- and its value
  // remembered there.
  Typed PlantValue(const sql::SubqueryExpr& s, SubqueryBlock block, bool group);
  // The value of a subquery written alike in the same slot before, or nullptr.
  struct BoundValue;
  void TraceValueReuse(const BoundValue& value, std::string_view reason,
                       TraceOutcome outcome = TraceOutcome::kApplied) const;
  enum class ValueStage : std::uint8_t { kQueryBlock, kBeforeWindow, kAfterWindow };
  enum class AliasLookup : std::uint8_t { kSameClause, kValidated };
  [[nodiscard]] BoundValue* FindValue(const sql::SubqueryExpr& s, bool group,
                                      const std::function<bool(const BoundValue&)>& also = nullptr,
                                      AliasLookup alias_lookup = AliasLookup::kSameClause);
  // A value or mark read by a clause after the select list: from its slot's tail to the end of the
  // slot's own entries (ADR 0041's SQ7a, SQ5b); nothing for one that is not in the tail.
  void TakeFromTail(BoundValue& known, bool group);
  // Whether a GROUP BY key reads `value`'s column.
  [[nodiscard]] bool KeyReads(const Typed& value) const;
  // Where a correlated value or EXISTS mark may stand (ADR 0041's SQ5 and SQ8): OK, or the
  // refusal of a place inside a padded unit's left input.
  [[nodiscard]] arrow::Status AdmitCorrelatedValue(const sql::SubqueryExpr& s) const;
  [[nodiscard]] bool NeedsFilterSafetyProof() const {
    return (aggregate_filter_ || direct_filter_safety_) && outer_encloses_;
  }
  [[nodiscard]] bool CheckFilterAliases() const {
    return aggregate_filter_ && !window_input_ &&
           (clause_ == Clause::kSelect || clause_ == Clause::kOrderBy) &&
           std::ranges::any_of(stmt_.items,
                               [](const auto& item) { return item.alias.has_value(); });
  }
  static bool SafeColumnSources(const Scope& scope, std::span<const ColumnId> columns) {
    return std::ranges::all_of(columns, [&](ColumnId id) {
      const auto at = scope.Find(id);
      const auto* plan =
          at ? std::get_if<PlanSource>(&scope.bindings()[at->binding].source()) : nullptr;
      return plan == nullptr || SafeForEnclosingMembershipMark(plan->root);
    });
  }
  static bool SafeEnclosingFilterPredicate(const Expr& expr) {
    if (const auto* boolean = std::get_if<BoolExpr>(&expr.node)) {
      return std::ranges::all_of(
          boolean->args, [](const ExprPtr& arg) { return SafeEnclosingFilterPredicate(*arg); });
    }
    if (const auto* test = std::get_if<PredicateExpr>(&expr.node); test != nullptr) {
      const auto& predicate = test->predicate;
      using enum Predicate::Kind;
      // Mixed-width integer comparisons widen exactly. The operands still
      // need a safety check of their own, including any explicit casts.
      if ((predicate.kind == kCompareColumns || predicate.kind == kIsDistinct ||
           predicate.kind == kIsNotDistinct) &&
          predicate.column && predicate.other && IsInteger(predicate.column->type) &&
          IsInteger(predicate.other->type)) {
        return std::ranges::all_of(test->operands, [](const ExprPtr& operand) {
          return CanEvaluateOnUnmatchedRow(*operand, nullptr);
        });
      }
    }
    return CanEvaluateOnUnmatchedRow(expr, nullptr);
  }
  [[nodiscard]] bool SafeFilterInput(const Expr& expr, bool reads_enclosing = false) const {
    std::vector<ColumnId> columns;
    CollectColumnIds(expr, columns);
    return (reads_enclosing ? SafeEnclosingFilterPredicate(expr)
                            : CanEvaluateOnUnmatchedRow(expr, nullptr)) &&
           SafeColumnSources(scope_, columns);
  }
  // An IN subquery inside a condition (ADR 0041's SQ7): the BOOLEAN column of a null-aware mark
  // join of its probe and its set, in HAVING's slot (`group`) or else the per-row slot, bound once
  // per slot as a value is; NOT IN reads it under a NOT.
  template <class BindFn>
  arrow::Result<Typed> MarkValue(const sql::SubqueryExpr& s, const BindFn& bind, bool group);
  // Moves each mark in HAVING's slot tail that `expr` reads to the end of the slot's own entries.
  void PromoteGroupTailValues(const Expr& expr);
  // A WHERE, inner-ON or (`group`) HAVING conjunct that holds a value: a filter of its own at the
  // end of its slot.
  arrow::Status BindValueConjunct(const sql::Expr& conjunct, SourceSpan element,
                                  bool group = false);
  // An input operand can read an aggregate owned by an enclosing block (ADR 0041).
  [[nodiscard]] arrow::Result<Typed> AggregateInCondition(const sql::AggregateCall& call) const;
  [[nodiscard]] arrow::Result<Typed> ForwardAggregate(const sql::AggregateCall& call,
                                                      const Scope::OuterLookup& owner) const;
  [[nodiscard]] arrow::Result<Scope::AggregateOutput> BindEnclosingAggregate(
      const sql::AggregateCall& call);
  [[nodiscard]] arrow::Result<std::optional<Scope::OuterLookup>> OuterAggregateOwner(
      const sql::AggregateCall& call, Clause clause) const;
  [[nodiscard]] arrow::Result<std::optional<Scope::OuterLookup>> OutputAggregateOwner(
      const sql::AggregateCall& call, Clause clause) const;
  [[nodiscard]] arrow::Result<std::optional<Typed>> SelectAggregateOwner(
      const sql::AggregateCall& call);
  [[nodiscard]] bool CanForwardAggregate(const Scope::OuterLookup& owner) const;
  [[nodiscard]] bool HasLocalAggregate(const sql::Expr& expr, Clause clause) const;
  [[nodiscard]] bool IsLocalAggregateQuery() const;
  [[nodiscard]] static arrow::Status OuterAggregateError(Scope::SubqueryPlace place,
                                                         SourceSpan span);
  // Inside a FULL JOIN's left input, a conjunct of that input's slot reads that input's relations
  // only (or none), as any conjunct of that ON does (BindConjunct): the slot stands below the unit.
  [[nodiscard]] arrow::Status CheckInsidePaddedLeft(const sql::Expr& conjunct,
                                                    SourceSpan element) const;
  // One conjunct of a WHERE or inner-ON element, routed by what it reads and what it holds.
  arrow::Status BindRowConjunct(const sql::Expr& conjunct, SourceSpan element);
  // One subquery conjunct, intercepted before any conjunct classification: its block bound
  // against this block's scope (BindSubqueryBlock), then its join (JoinSubquery). `bind` binds the
  // outer side in the scope of the clause it is written in, and `conjunct` is the whole conjunct,
  // which a scalar subquery's comparison is bound from.
  template <class BindFn>
  arrow::Status BindSubqueryConjunct(const sql::Expr& conjunct, const SubqueryConjunct& form,
                                     bool having, const BindFn& bind);
  // The join of a subquery conjunct whose block is bound, appended to the clause's list: for IN,
  // the common key type of the probe and the subquery's one column.
  template <class BindFn>
  arrow::Status JoinSubquery(const sql::Expr& conjunct, const SubqueryConjunct& form, bool having,
                             const BindFn& bind, SubqueryBlock block);
  // One top-level conjunct of HAVING, bound with `bind` (BindHavingOperand).
  template <class BindFn>
  arrow::Status BindGroupConjunct(const sql::Expr& conjunct, const BindFn& bind);
  // Whether `e` names, unqualified, the alias of an expression item that holds a subquery's value,
  // which HAVING then reads from its slot (ADR 0041's SQ2b).
  [[nodiscard]] bool NamesValueItem(const sql::Expr& e) const;
  // The column of a subquery join's own side: a column of the tree below as is, anything else
  // computed in that join's layer directly below it.
  BoundColumn SubqueryColumn(SubqueryJoin& join, const Typed& t);
  // Routes every WHERE semi join that reads one relation onto that relation's own branch, before
  // the joins of its block rather than above them (ADR 0029's D0).
  void PushSemiJoinsDown();
  // The relation `join` can run on the branch of, or none: the conditions are in the definition.
  [[nodiscard]] std::optional<std::size_t> PushableSemiJoin(const SubqueryJoin& join) const;
  // The join order of every block, innermost first: a block's relations must be connected, but for
  // the ones that join as one row, and OrderJoins then picks the order of the others.
  arrow::Status OrderRelations();
  arrow::Status OrderBlock(std::size_t b);
  struct JoinBlock;
  [[nodiscard]] std::vector<JoinStep> OrderConnectedBlock(std::size_t b) const;
  [[nodiscard]] bool CanReorderResultGroups() const;
  [[nodiscard]] bool CanRefineResidualLookup(const JoinBlock& block) const;
  void RefineBuildSides(JoinBlock& block);
  void CapIntersectionJoins(JoinBlock& block) const;
  [[nodiscard]] std::optional<int64_t> EstimateKeyOverlap(const JoinBlock& block,
                                                          const JoinStep& step);
  // Whether the relation at index `i` of block `b` can stand in a cross product: one no key, no
  // residual and no condition reads, of exactly one row, which a one-row join then appends.
  [[nodiscard]] bool JoinsAsOneRow(std::size_t b, std::size_t i) const;
  [[nodiscard]] std::optional<int64_t> RelationEstimate(std::size_t r) const;
  [[nodiscard]] std::optional<int64_t> FilteredRelationRows(std::size_t r) const;
  [[nodiscard]] std::optional<int64_t> UnitEstimate(std::size_t u, std::optional<int64_t> left,
                                                    std::optional<int64_t> right) const;
  [[nodiscard]] std::optional<int64_t> BlockEstimate(std::size_t b) const;
  [[nodiscard]] std::size_t FirstBindingOf(std::size_t r) const;
  // The node of relation `r`: its binding's Scan, then the conjuncts routed to it and the columns
  // they compute. The scan filter stays directly above the Scan on every branch, where part
  // pruning and ADR 0020's pushdown look for it.
  LogicalNodePtr RelationNode(std::size_t r);
  // The relations of block `block` joined in the order OrderRelations chose (a tree of them).
  LogicalNodePtr JoinTree(std::size_t block);
  LogicalNodePtr CoreTree(std::size_t block);
  // The join of outer join unit `u`'s two inputs, built on its right input.
  LogicalNodePtr UnitNode(std::size_t u);
  // The qualifier of the column `id` belongs to (BoundColumn::qualifier, which EXPLAIN shows), or
  // none for a computed column, which belongs to no binding.
  [[nodiscard]] std::string QualifierOf(ColumnId id) const;
  arrow::Status BindGroupBy();
  arrow::Status CheckGrouped();
  arrow::Status BindSelectExpressions();
  // Whether select item `i` is read as a column by a clause other than the select list, as
  // BindOrderBy resolves an ORDER BY item: its position (the unexpanded stars counted, PositionOf)
  // or a bare name the item is the last alias of (FindOrderAlias). In GROUP BY and HAVING, of a
  // block that aggregates, any position or unqualified name equal to its alias counts. An EXISTS
  // block's item that holds a subquery is bound for real only then.
  [[nodiscard]] bool ReadOutsideItems(std::size_t i) const;
  // A WHERE or HAVING conjunct as a predicate over the scope's columns.
  arrow::Result<Predicate> BindCondition(const sql::Expr& conjunct, bool having);
  // BindCondition with the scope's operand binder `bind` and `column_of`, which gives an operand's
  // column (`input`: the input scope, where constants move). `nested`: inside a boolean
  // expression, where a folded predicate keeps its operand's column (NULL stays NULL).
  template <class BindFn, class ColumnOf>
  arrow::Result<Predicate> BindConditionWith(const sql::Expr& conjunct, bool input,
                                             const BindFn& bind, const ColumnOf& column_of,
                                             bool nested);
  // BindConditionWith's visitor over the condition leaves.
  template <class BindFn, class ColumnOf>
  struct BindConditionOf;
  // A condition as a BOOLEAN expression in the scope `bind` binds operands in: AND, OR and NOT
  // over PredicateExpr leaves (WHERE's forms, folded alike).
  template <class BindFn>
  arrow::Result<Typed> BindBool(const sql::Expr& expr, const BindFn& bind, bool input);
  // CASE with its conditions and values bound in the scope of `bind`, typed as DuckDB types it.
  template <class BindFn>
  arrow::Result<Typed> BindCase(const sql::CaseExpr& c, const BindFn& bind, bool input);
  template <class BindFn>
  arrow::Result<Typed> BindCoalesce(const sql::FunctionCall& call, const BindFn& bind);
  template <class BindFn>
  arrow::Result<Typed> BindCast(const sql::CastExpr& cast, const BindFn& bind,
                                bool group_output = false);
  struct Moved {
    enum class Outcome : std::uint8_t { kCompare, kFalse, kNotNull };
    ExprPtr operand;  // bound
    sql::CompareOp op = sql::CompareOp::kEq;
    Int128 k = 0;
    Outcome outcome = Outcome::kCompare;
  };
  // `bind` binds the operand in its scope; `folded_type`: the type of the constant expression the
  // literal was folded from, if it was, or of a bound of the BETWEEN the comparison is written for;
  // `distinct`: the comparison stands for an IS [NOT] DISTINCT FROM.
  template <class BindFn>
  arrow::Result<std::optional<Moved>> MoveConstants(const sql::Expr& operand, sql::CompareOp op,
                                                    const sql::Literal& literal, const BindFn& bind,
                                                    std::optional<LogicalType> folded_type,
                                                    bool distinct);
  // What a comparison the binder writes itself (BetweenComparisons, LoweredDistinctFrom) means that
  // the comparison alone does not say, for MoveConstants, by the comparison's address while it
  // binds: the type a BETWEEN compares all three values in (BetweenType), which DuckDB casts the
  // operand to for both comparisons; whether it stands for an IS [NOT] DISTINCT
  // FROM; and, out, the operand constant moving leaves, which the null test of the IS DISTINCT FROM
  // it is written for then reads in place of the operand as written.
  struct WrittenComparison {
    std::optional<LogicalType> folded_type;
    bool distinct = false;
    ExprPtr moved;
  };
  // While it lives, `comparison` is one the binder wrote, as `what` says.
  class WrittenScope {
   public:
    WrittenScope(Binder& binder, const sql::Expr& comparison, const WrittenComparison& what)
        : binder_(binder), key_(std::get_if<sql::BinaryExpr>(&comparison)) {
      // An outer scope's entry for the comparison stays: its writer knows more (a BETWEEN's type
      // when one of its comparisons binds again on one relation).
      if (key_ != nullptr) {
        owner_ = binder_.written_comparisons_.try_emplace(key_, what).second;
      }
    }
    ~WrittenScope() {
      if (owner_) {
        binder_.written_comparisons_.erase(key_);
      }
    }
    WrittenScope(const WrittenScope&) = delete;
    WrittenScope& operator=(const WrittenScope&) = delete;
    WrittenScope(WrittenScope&&) = delete;
    WrittenScope& operator=(WrittenScope&&) = delete;
    // The operand constant moving left of the comparison, nullptr where it moved nothing.
    [[nodiscard]] ExprPtr moved() const {
      const auto entry = key_ == nullptr ? binder_.written_comparisons_.end()
                                         : binder_.written_comparisons_.find(key_);
      return entry == binder_.written_comparisons_.end() ? nullptr : entry->second.moved;
    }

   private:
    Binder& binder_;
    const sql::BinaryExpr* key_;
    bool owner_ = false;  // the entry is this scope's own
  };
  arrow::Result<std::optional<Typed>> ResolveHavingName(const sql::ColumnRef& ref);
  arrow::Status BindHaving();
  arrow::Status BindOrderBy();

  // Select item i in the query's scope (std::nullopt: a constant).
  arrow::Result<std::optional<Typed>> ItemOutput(std::size_t i);

  // Inside an ORDER BY or HAVING expression a name that is no table column is the last select item
  // with that alias, as in DuckDB (a table column comes first there). A qualified name (t.x) never
  // names an alias, as in DuckDB: its bind error stands. std::nullopt: no such alias, a qualified
  // name, or not in such an expression.
  std::optional<arrow::Result<Typed>> AliasFallback(const sql::ColumnRef& ref,
                                                    const arrow::Status& resolved) {
    const auto detail = GetSqlError(resolved);
    if (window_input_ || !alias_fallback_ || !ref.qualifier.empty() || detail == nullptr ||
        detail->kind() != SqlErrorDetail::Kind::kBind) {
      return std::nullopt;
    }
    const auto alias = FindAlias(select_, ref.name);
    if (!alias.has_value()) {
      return std::nullopt;
    }
    if (select_.output[*alias].null_item) {
      // The NULL item of a UNION ALL block has no type of its own here (ADR 0037's NL3): NULL in
      // an expression stays an unsupported NULL literal.
      return UnsupportedError("NULL literals are not supported", ref.span);
    }
    const auto [kind, index] = select_.items[*alias];
    if (kind == ItemKind::kConstant) {
      if (auto grouped = GroupedLiteralItem(*alias)) {
        return *std::move(grouped);
      }
      const Constant& constant = select_.constants[index];
      return Leaf(Expr{.node = ConstantExpr{.value = constant},
                       .type = constant.type,
                       .name = select_.output[*alias].name});
    }
    if (kind == ItemKind::kExpression) {
      // The item's expression itself (a computed column cannot be read by a computation), bound as
      // in the select list: without the fallback, so that an alias never refers to itself.
      alias_fallback_ = false;
      auto item = BindScoped(*select_.exprs[index]);
      alias_fallback_ = true;
      return item;
    }
    auto item = ItemOutput(*alias);
    if (!item.ok()) {
      return item.status();
    }
    std::optional<Typed> value = *std::move(item);
    if (!value.has_value()) {
      return std::nullopt;
    }
    return *std::move(value);
  }

  bool alias_fallback_ = false;  // binding an ORDER BY or HAVING expression

  [[nodiscard]] const Scope::GroupOutput::Alias* FindEnclosingSelectAlias(
      const sql::ColumnRef& ref) const {
    const Scope* enclosing = scope_.outer();
    if (!outer_encloses_ || has_preceding_scope_ || !ref.qualifier.empty() ||
        enclosing == nullptr || !enclosing->group_output().has_value()) {
      return nullptr;
    }
    const auto name = AsciiLower(ref.name);
    const auto aliases = enclosing->group_output()->aliases;
    // DuckDB selects the last item with this alias, even when it is a forward reference.
    for (const auto& alias : std::views::reverse(aliases)) {
      if (AsciiLower(alias.name) == name) {
        return &alias;
      }
    }
    return nullptr;
  }

  [[nodiscard]] arrow::Result<BoundColumn> ResolveEnclosingSelectAlias(
      const sql::ColumnRef& ref, const Scope::GroupOutput::Alias& alias,
      const std::optional<Scope::OuterLookup>& outer) const {
    *alias.used = true;
    const bool collides = outer.has_value() && outer->scope == scope_.outer();
    if (alias.in_having && (collides || !alias.visible)) {
      return BindError(
          std::format("HAVING clause cannot reference alias '{}' in correlated subquery", ref.name),
          ref.span);
    }
    if (collides) {
      return NotGrouped(WrittenName(ref), ref.span);
    }
    if (!alias.visible) {
      return BindError(
          std::format("SELECT alias '{}' cannot be referenced before it is defined", ref.name),
          ref.span);
    }
    const auto names_relation = [&](const Scope& scope, Visibility visible) {
      const auto bindings = std::span(scope.bindings());
      return std::ranges::any_of(bindings.first(std::min(visible.end, bindings.size())),
                                 [&](const Binding& binding) { return binding.Named(ref.name); });
    };
    if (names_relation(scope_, visible_) ||
        names_relation(*scope_.outer(), scope_.outer_visibility())) {
      return UnsupportedError("row-valued FROM references are not supported", ref.span);
    }
    if ((!WhereClause(clause_) && !OuterSelectItem()) || aggregate_argument_ ||
        !alias.key.has_value()) {
      return UnsupportedError(
          "correlation through an enclosing select alias requires a grouped key", ref.span);
    }
    return *alias.key;
  }

  [[nodiscard]] std::vector<Scope::GroupOutput::Alias> GroupedSubqueryAliases(SourceSpan subquery,
                                                                              bool& used);
  [[nodiscard]] bool GroupsOuterColumn(const sql::ColumnRef& written,
                                       const Scope::OuterLookup& column) const;
  [[nodiscard]] bool HasOnlyEnclosingGroupKeys() const;
  [[nodiscard]] bool SafeGroupedMembershipProbe(const Expr& expr) const;

  [[nodiscard]] arrow::Status CheckEnclosingFilterAlias(const sql::ColumnRef& ref,
                                                        const Scope* column_scope) const {
    if (!ref.qualifier.empty()) {
      return arrow::Status::OK();
    }
    for (const Scope* outer = scope_.outer(); outer != nullptr && outer != column_scope;
         outer = outer->outer()) {
      const auto aliases = outer->filter_aliases();
      const auto items = std::views::reverse(aliases.items);
      const auto alias = std::ranges::find_if(items, [&](const sql::SelectItem& item) {
        return item.alias && AsciiLower(*item.alias) == AsciiLower(ref.name);
      });
      if (alias == items.end()) {
        continue;
      }
      if (alias->span.offset + alias->span.length > aliases.before) {
        return BindError(
            std::format("SELECT alias '{}' cannot be referenced before it is defined", ref.name),
            ref.span);
      }
      if (const auto* expr = alias->expr();
          expr != nullptr && (ContainsAggregate(*expr) || sql::ContainsWindow(*expr))) {
        return BindError(
            std::format("SELECT alias '{}' refers to an aggregate or window function inside FILTER",
                        ref.name),
            ref.span);
      }
      return UnsupportedError("SELECT aliases in aggregate FILTER subqueries are not supported",
                              ref.span);
    }
    return arrow::Status::OK();
  }

  // Every name resolves through here, so that no clause can forget the visibility it binds in: an
  // ON sees only its own join group and the comma siblings before it (rule 10 of ADR 0022), every
  // other clause every binding. `visible_` holds the ON's while its conjuncts bind.
  // Rule 9 is applied here rather than in the scope, after the select-list aliases: an inner
  // block's `GROUP BY <alias>` whose alias happens to name a column of an enclosing block is the
  // alias, not a correlation, and whether it resolves must not depend on the FROM order.
  [[nodiscard]] arrow::Result<BoundColumn> Resolve(const sql::ColumnRef& ref,
                                                   std::string* expr_name = nullptr,
                                                   bool bare_group_key = false) const {
    auto resolved = scope_.Resolve(ref, visible_);
    if (resolved.ok()) {
      return resolved;
    }
    // A name present in FROM keeps its own error. An inner ON cannot see this block's
    // select aliases when looking for an enclosing grouping key.
    if (scope_.LookUp(ref, visible_).outcome != Lookup::Outcome::kMissing) {
      return resolved;
    }
    const auto* enclosing_alias = FindEnclosingSelectAlias(ref);
    if (ref.qualifier.empty() && (clause_ != Clause::kInnerOn || enclosing_alias == nullptr)) {
      if (const auto alias = FindAlias(select_, ref.name)) {
        if (aggregate_filter_ && (clause_ == Clause::kSelect || clause_ == Clause::kOrderBy) &&
            select_.items[*alias].first == ItemKind::kColumn &&
            select_.spans[*alias].offset < ref.span.offset) {
          return UnsupportedError("SELECT aliases in aggregate FILTER predicates are not supported",
                                  ref.span);
        }
        return resolved;
      }
    }
    const std::optional<Scope::OuterLookup> outer = scope_.LookUpOuter(ref);
    ARROW_RETURN_NOT_OK(CheckEnclosingFilterAlias(ref, outer ? outer->scope : nullptr));
    if (enclosing_alias != nullptr) {
      return ResolveEnclosingSelectAlias(ref, *enclosing_alias, outer);
    }
    if (!outer.has_value()) {
      return resolved;  // no enclosing block has the name: a bind error, as rule 9 says
    }
    // An outer reference. ADR 0023 answers one only in a WHERE conjunct of its own block (an inner
    // join's ON counts as WHERE, rule 10). SQ10 can express a more distant equality key
    // through the enclosing block if that block requires the same value.
    if (!outer_encloses_ || (has_preceding_scope_ && outer->distance == 1)) {
      // A derived table or a CTE: the name is in a sibling or declaring scope, so this is a
      // lateral reference, which ADR 0022 refuses and no PR of ADR 0023 answers.
      return Scope::CorrelationError(ref, Scope::Refusal::kLateral);
    }
    const bool checking_aggregate =
        aggregate_owner_ != nullptr || scope_.checks_aggregate_argument();
    const auto resolve_outer = [&] -> arrow::Result<BoundColumn> {
      ARROW_ASSIGN_OR_RAISE(auto column, outer->scope->Resolve(ref, outer->visible));
      if (const auto& group = outer->scope->group_output(); group && !checking_aggregate) {
        const auto output = group->OutputOf(column.id);
        if (!output.has_value()) {
          return NotGrouped(WrittenName(ref), ref.span);
        }
        column.id = *output;
      }
      return column;
    };
    const bool reads_binding_group = (bare_group_key || aggregate_argument_) &&
                                     outer->distance == 1 && HasOnlyEnclosingGroupKeys() &&
                                     (bare_group_key || GroupsOuterColumn(ref, *outer));
    const bool reads_local_argument = aggregate_argument_ && outer->distance == 1;
    const bool slice_order = outer_encloses_ && clause_ == Clause::kOrderBy &&
                             (stmt_.limit.has_value() || stmt_.offset.value_or(0) > 0) &&
                             !aggregate_argument_ && !window_input_;
    if (!WhereClause(clause_) && !OuterSelectItem() && !checking_aggregate &&
        !reads_binding_group && !reads_local_argument && !slice_order) {
      return Scope::CorrelationError(ref, Scope::Refusal::kClause);
    }
    const std::size_t enclosing_distance = has_preceding_scope_ ? 2 : 1;
    if (outer->distance > enclosing_distance && !checking_aggregate) {
      if (outer->distance == 2 && middle_key_ref_ == ref.span) {
        const auto& group = scope_.outer()->group_output();
        if (group && group->equivalent_key) {
          ARROW_ASSIGN_OR_RAISE(const auto column, resolve_outer());
          if (auto key = group->equivalent_key(column.id)) {
            return *key;
          }
        }
      }
      if (outer->distance == 2 && exists_ != nullptr && exists_->middle != nullptr &&
          middle_key_ref_ == ref.span) {
        ARROW_ASSIGN_OR_RAISE(const auto column, resolve_outer());
        if (auto key = exists_->middle->MiddleEqualityKey(column.id)) {
          exists_->used_middle_key = true;
          if (expr_name != nullptr) {
            *expr_name = ArgumentName(key->qualifier) + "." + ArgumentName(key->name);
          }
          return *key;
        }
      }
      // SQ9 carries a binding across an enclosing WHERE or inner ON when
      // equality substitution cannot supply it.
      const auto& group = outer->scope->group_output();
      const bool grouped_alias = ref.qualifier.empty() && group &&
                                 std::ranges::any_of(group->aliases, [&](const auto& alias) {
                                   return AsciiLower(alias.name) == AsciiLower(ref.name);
                                 });
      if (outer->distance != 2 || !WhereClause(clause_) || grouped_alias) {
        return Scope::CorrelationError(ref, Scope::Refusal::kDistance);
      }
    }
    // The outer reference ADR 0023 answers: resolved in the enclosing block's scope, by its id, so
    // the sub-plan has it as a free variable and becomes a dependent join. An outer name that is
    // ambiguous there keeps that scope's own bind error, as it does in DuckDB, and it is resolved
    // in the visibility it was found in: an ON's for a subquery of that ON (rule 10).
    return resolve_outer();
  }

  [[nodiscard]] bool OuterSelectItem() const {
    return outer_encloses_ && clause_ == Clause::kSelect && !aggregate_argument_;
  }

  std::optional<BoundColumn> MiddleEqualityKey(ColumnId outer, bool grouped = false) const;

  // Whether `expr`, bound in `visible`, reads a column that only an enclosing query block has,
  // which makes its conjunct one for the block-top filter rather than one to classify by the
  // relations it reads (ADR 0023). A name a select alias of this block also has is that alias, as
  // in Resolve.
  [[nodiscard]] bool ReadsOuterColumn(const sql::Expr& expr, Visibility visible,
                                      Clause clause) const {
    return ReadsOuterColumnWith(expr, visible, [this, clause](const sql::ColumnRef& ref) {
      return FindAlias(select_, ref.name).has_value() &&
             (clause != Clause::kInnerOn || FindEnclosingSelectAlias(ref) == nullptr);
    });
  }
  // ReadsOuterColumn, with `is_alias` telling whether an unqualified reference names a select
  // alias of this block rather than an enclosing column: Resolve's rule over the bound list, or
  // the gate's before the list binds (GateCorrelatedExists).
  template <class IsAlias>
  [[nodiscard]] bool ReadsOuterColumnWith(const sql::Expr& expr, Visibility visible,
                                          const IsAlias& is_alias) const {
    if (!outer_encloses_) {
      return false;  // a lateral reference is refused where it resolves, never routed
    }
    std::vector<const sql::ColumnRef*> refs;
    CollectRefs(expr, refs);
    return std::ranges::any_of(refs, [&](const sql::ColumnRef* ref) {
      return scope_.LookUp(*ref, visible).outcome == Lookup::Outcome::kMissing &&
             !(ref->qualifier.empty() && is_alias(*ref)) &&
             (scope_.LookUpOuter(*ref).has_value() || FindEnclosingSelectAlias(*ref) != nullptr);
    });
  }

  // Whether this block is correlated: a conjunct of its WHERE or of an inner ON, the clauses where
  // an outer reference is answered, reads an outer column (ReadsOuterColumn). Its aggregation is
  // then unnested into one with groups (ADR 0023's Path 2), which DuckDB's sum rewriter -- run
  // after DuckDB's unnesting, over aggregations without groups -- never rewrites, so RewritableSum
  // leaves it alone too. Asked while the select list binds, before WHERE does, so it reads the
  // statement, each clause in the visibility BindWhere binds it in: an ON in its own (rule 10),
  // where a name that only a later item has besides an enclosing block is that block's.
  [[nodiscard]] bool Correlated() const {
    if (!correlated_.has_value()) {
      correlated_ = std::ranges::any_of(stmt_.where, [this](const sql::Expr& conjunct) {
        return ReadsOuterColumn(conjunct, Visibility{}, Clause::kWhere);
      });
      for (std::size_t i = 0; i < stmt_.from.size() && !*correlated_; ++i) {
        const Visibility on = OnVisibility(stmt_.from, i);
        correlated_ = std::ranges::any_of(stmt_.from[i].on, [this, on](const sql::Expr& conjunct) {
          return ReadsOuterColumn(conjunct, on, Clause::kInnerOn);
        });
      }
    }
    return *correlated_;
  }

  // The block of a correlated EXISTS must be one ADR 0023's Path 1 takes, a plain FROM and WHERE
  // (ADR 0041's decision 23 keeps that until SQ8): before any clause of the block binds (its FROM
  // list is bound already, by BindBlock), so that its error is this refusal and not a bind error
  // of a clause the unnesting could not answer anyway, every clause that would have to act per
  // binding is refused at the EXISTS, as is a correlated EXISTS in HAVING. An uncorrelated EXISTS
  // reads any block (decision 5). "Correlated" asks every clause of the block, grouping-set keys
  // included, whether it reads an enclosing column (ReadsOuterColumn) before the select list
  // binds, so it reads a name that a written select alias has as DuckDB reads it there.
  [[nodiscard]] arrow::Status GateCorrelatedExists() const;

  // One WHERE conjunct of this block that reads an outer column: bound as a condition over the
  // whole block, whose column the block-top filter then tests (ADR 0023).
  arrow::Status BindCorrelatedConjunct(const sql::Expr& conjunct);

  arrow::Result<LogicalPlan> Assemble();
  bool UseExistenceJoinForBindingConstantCount(LogicalNodePtr& input);
  // A grouped HAVING may defer its probe proof until the grouping input is available.
  arrow::Status CheckMembershipProbe(const ExprPtr& expr, SourceSpan span, std::string_view message,
                                     bool use_group_bounds);

  const sql::SelectStatement& stmt_;
  Scope scope_;
  // The potentially distant operand of the ordinary equality currently being bound.
  std::optional<SourceSpan> middle_key_ref_;
  // Populated only when a nested EXISTS first asks for a column two blocks out.
  mutable std::optional<std::unordered_map<ColumnId, BoundColumn>> middle_keys_;
  mutable std::optional<std::unordered_map<ColumnId, BoundColumn>> middle_group_keys_;
  std::map<const sql::BinaryExpr*, WrittenComparison> written_comparisons_;
  Visibility visible_;  // the clause being bound (the default: every binding, in one level)
  mutable std::optional<bool> correlated_;  // Correlated(), once asked
  // Which clause is binding, for ADR 0023's rule that an outer reference is answered only in a
  // WHERE conjunct of its own block. `visible_` cannot say it: BindWhere gives an inner join's ON
  // and an outer join's ON the same visibility, and ADR 0023 answers an outer reference in the
  // first but not the second. Set at each clause's entry; the clauses bind in sequence
  // (Binder::Bind) and a subquery's block gets its own Binder, so it needs no saving and restoring.
  Clause clause_ = Clause::kSelect;
  // Whether `outer` is the scope of the query block that directly encloses this one, which only a
  // subquery expression's block has. A derived table's and a CTE's enclosing scope is a sibling or
  // declaring one, so a name found there is a lateral reference and exits 4 (ADR 0022).
  bool outer_encloses_ = false;
  bool has_preceding_scope_ = false;  // sibling FROM items remain a lateral scope
  bool in_correlated_ = false;        // a correlated conjunct is binding: see InputColumn
  bool outer_membership_conjunct_ = false;
  std::optional<SourceSpan> enclosing_membership_mark_;
  const SubqueryContext* membership_ = nullptr;
  // The EXISTS conjunct this block is bound for, if any. ADR 0023's Path 1 and ADR 0041's
  // uncorrelated EXISTS drop its select list, so a star here, `*` or `t.*`, is checked by name (ADR
  // 0022's rule 5, or its one FROM item) and against the block's grouping (CheckGrouped), but
  // neither expanded into columns nor type-checked, except under a DISTINCT: a table with a column
  // antb1 cannot read still works inside EXISTS, as it does in DuckDB. The other select items bind
  // as usual.
  const SubqueryContext* exists_ = nullptr;
  ColumnIdSource& ids_;
  const BindOptions& options_;  // one per query, and the caller outlives the binder
  RowEstimates& estimates_;
  const BindBlockFn* bind_block_ = nullptr;
  Scope::AggregateBinder aggregate_binder_ = [this](const sql::AggregateCall& call) {
    return BindEnclosingAggregate(call);
  };
  bool implicit_global_ = false;
  bool local_aggregate_ = false;
  bool needs_global_rebind_ = false;
  std::set<ColumnId> forwarded_aggregate_ids_;
  const Scope::OuterLookup* aggregate_owner_ = nullptr;  // only during aggregate argument checks
  // ADR 0023: this block's WHERE conjuncts that read a column of the enclosing block. They are
  // neither keys nor edges of this block's join graph, so they are kept in one filter above all of
  // this block's joins, its subquery joins included, where the unnesting pass finds them. Conjuncts
  // on this block's own columns are classified as usual, so pushdown and part pruning still apply
  // to its scans.
  std::vector<ExprPtr> correlated_exprs_;
  std::vector<ColumnId> correlated_ids_;  // per expression: its column
  std::vector<Predicate> correlated_filter_;
  SourceSpan correlated_span_;
  SelectList select_;
  Shape shape_ = Shape::kProjection;
  // One FROM item's own layers, below the joins: the conjuncts routed to it (ADR 0022's WHERE
  // classification) and the columns they compute, in the order RelationNode stacks them.
  struct Relation {
    std::vector<Predicate> scan_filter;   // conjuncts over the Scan's columns
    std::vector<ExprPtr> where_exprs;     // their operands, computed over the filtered Scan
    std::vector<ColumnId> where_ids;      // per operand: its column
    std::vector<Predicate> input_filter;  // conjuncts over those computed columns
    std::vector<ExprPtr> join_key_exprs;  // a join key's cast, computed above the filters
    std::vector<ColumnId> join_key_ids;   // per key expression: its column
    SourceSpan filter_span;               // the clause elements its conjuncts came from
    // The outer join unit this relation is (into units_), or none for a binding's relation, whose
    // layers stand on its own Scan. A unit's layers stand on its join, so they never reach a Scan
    // and never pad: a conjunct routed here filters the unit's rows, padded ones included.
    std::optional<std::size_t> unit;
    // The semi joins PushSemiJoinsDown routed here: they run on this relation's own branch rather
    // than above every join of its block (ADR 0029's D0).
    std::vector<SubqueryJoin> semi_joins;
  };
  std::vector<Relation> relations_;    // one per binding, in FROM order
  std::size_t conjunct_relation_ = 0;  // the relation the conjunct being bound is routed to
  // A conjunct over two or more relations of one block that is no key: the join that first has all
  // of them evaluates it (JoinNode::residual).
  struct Residual {
    std::vector<std::size_t> relations;  // of the block, by index there; ascending, two or more
    ExprPtr expr;
  };
  // One inner block (ADR 0022, "Inner blocks"): the relations the commas, CROSS JOINs and INNER
  // JOINs of one FROM list connect, with the join order of them (join_order.h), decided once every
  // conjunct is classified. The statement's own FROM list is one, and each input of a LEFT JOIN
  // unit is one of its own, so `relations` holds indices into `relations_` rather than bindings:
  // every other member is indexed by this block's own relation order instead.
  struct JoinBlock {
    std::vector<std::size_t> relations;  // into relations_, in FROM order; never empty
    std::vector<JoinRelation> stats;     // parallel to `relations`
    std::vector<JoinEdge> edges;         // its sides index `relations`
    std::unordered_map<ColumnId, BoundColumn> key_columns;  // includes computed join keys
    std::vector<Residual> residuals;
    // After OrderRelations: one per relation of the key-connected core but its first, which `root`
    // is when there are none; the relations no key connects to the core, each of one row, then join
    // above it in FROM order (`one_row`, indices into `relations`).
    std::vector<JoinStep> steps;
    bool prefer_lookup_build = false;  // applies only to the last step
    std::size_t root = 0;
    std::vector<std::size_t> one_row;
    // Its slot (ADR 0041's decision 9), above its joins: the joins of its conjuncts' subqueries and
    // the filters of its conjuncts that hold a value, in the order they were bound. Block 0's holds
    // those of WHERE and of the inner ONs; the left input of a unit that pads it (a FULL JOIN)
    // those of the inner ONs inside it.
    std::vector<SlotEntry> slot;

    [[nodiscard]] int64_t OperandRows(const JoinOperand& input) const {
      return input.step ? steps[input.index].estimate : stats[input.index].rows.value_or(-1);
    }

    // Orient the edges with the supplied input on the left. The other input may
    // itself be a join of several relations (ADR 0026's C5).
    [[nodiscard]] std::vector<JoinKey> StepKeys(const JoinStep& step,
                                                const RelationSet& left) const {
      std::vector<JoinKey> keys;
      keys.reserve(step.edges.size());
      for (const std::size_t e : step.edges) {
        const JoinEdge& edge = edges[e];
        const bool a_left = left.test(edge.a);
        keys.push_back(JoinKey{.left = key_columns.at(a_left ? edge.a_key : edge.b_key),
                               .right = key_columns.at(a_left ? edge.b_key : edge.a_key),
                               .null_equal = edge.null_equal});
      }
      return keys;
    }
  };
  // An outer join unit (ADR 0022, "Inner blocks"): one relation of its enclosing block, never
  // reordered and always built on its right input, whose two inputs are inner blocks of their own.
  struct Unit {
    // Its kind, whose traits (join_kind.h) decide where a WHERE or an ON conjunct over one input
    // may go and the unit's row estimate: LEFT for a LEFT JOIN, FULL for a FULL JOIN (ADR 0037's
    // OJ3), the two connectors that make a unit.
    JoinKind kind = JoinKind::kLeft;
    std::size_t position = 0;  // its FROM position: its connector's item, the right input
    std::size_t left = 0;      // into blocks_: its left input, preserved (padded too for FULL)
    std::size_t right = 0;     // into blocks_: its right input, null-supplying (preserved for FULL)
    std::vector<JoinKey> keys;      // its ON's equalities between the two inputs (at least one)
    std::vector<ExprPtr> residual;  // every other ON conjunct, a left-only one included
    SourceSpan span;                // its LEFT JOIN connector
    // The largest domain of any of its keys' sides, as join-order rule 3 divides by (0: unknown,
    // which counts as 1). Its keys are edges of neither input's block, so the estimate of the unit
    // computes it here instead.
    int64_t divisor = 0;
  };
  std::vector<Unit> units_;
  // Per FROM position: the unit the LEFT JOIN there is, so BindWhere finds it in FROM order, or
  // kNoUnit for every other connector.
  static constexpr std::size_t kNoUnit = static_cast<std::size_t>(-1);
  std::vector<std::size_t> unit_at_;
  std::vector<JoinBlock> blocks_;  // blocks_[0] is the statement's own; a unit's inputs follow
  std::size_t block_ = 0;          // the block the conjunct being bound is classified in
  // While an inner join's ON binds, its FROM position: an ON before an outer join unit in FROM
  // order is a condition of a join inside that unit's left input (DescendTo).
  std::optional<std::size_t> on_position_;
  // While an inner join's ON binds inside the left input of a unit that pads it (a FULL JOIN), the
  // innermost such unit: every conjunct of that ON must stay inside its left input, since above
  // the unit it would drop the rows the unit pads on the left (CheckInsidePaddedLeft).
  std::optional<std::size_t> padded_unit_;
  // The per-row slot of the conjunct being bound: block 0's, or that of the left input of the unit
  // that pads it.
  [[nodiscard]] std::size_t RowBlock() const {
    return padded_unit_.has_value() ? units_[*padded_unit_].left : 0;
  }
  std::vector<SlotEntry>& RowSlot() { return blocks_[RowBlock()].slot; }

  std::vector<WindowCall> windows_;
  std::vector<sql::WindowCall> window_written_;
  std::vector<bool> window_float_;  // MIN/MAX preserve their argument's FLOAT provenance (D11)
  ComputeNode window_masks_;
  std::vector<ExprPtr> window_exprs_;
  std::vector<ColumnId> window_ids_;
  std::vector<SlotEntry> window_input_slot_;
  std::vector<SlotEntry> window_slot_;
  [[nodiscard]] static bool HasFloatingCorrelation(const LogicalNode& node) {
    if (const auto* join = std::get_if<DependentJoinNode>(&node);
        join != nullptr &&
        std::ranges::any_of(DescribeFreeVariables(*join->right), [](const BoundColumn& column) {
          return column.type == LogicalType::kDouble;
        })) {
      return true;
    }
    return std::ranges::any_of(
        InputsOf(node), [](const LogicalNodePtr& input) { return HasFloatingCorrelation(*input); });
  }
  [[nodiscard]] static bool HasCheckedWindowSubqueryEvaluation(const LogicalNode& node) {
    const bool checked = std::visit(
        [](const auto& operation) {
          using Node = std::decay_t<decltype(operation)>;
          if constexpr (std::is_same_v<Node, ComputeNode>) {
            return std::ranges::any_of(operation.exprs, [&](const ExprPtr& expr) {
              return !CanEvaluateOnUnmatchedRow(*expr, operation.input) &&
                     !SafeEnclosingFilterPredicate(*expr);
            });
          } else if constexpr (std::is_same_v<Node, FilterNode>) {
            return std::ranges::any_of(operation.predicates, [](const Predicate& p) {
              return !CanSkipPredicate(p) && !(p.column && p.other && IsInteger(p.column->type) &&
                                               IsInteger(p.other->type));
            });
          } else if constexpr (std::is_same_v<Node, JoinNode>) {
            return Traits(operation.kind).single_match ||
                   std::ranges::any_of(operation.residual, [](const ExprPtr& expr) {
                     return !SafeEnclosingFilterPredicate(*expr);
                   });
          } else if constexpr (std::is_same_v<Node, DependentJoinNode>) {
            return Traits(operation.kind).single_match;
          } else if constexpr (std::is_same_v<Node, AggregateNode> ||
                               std::is_same_v<Node, GroupAggregateNode> ||
                               std::is_same_v<Node, GroupingSetsNode>) {
            return std::ranges::any_of(operation.aggregates, [](const AggregateCall& call) {
              return call.kind == AggKind::kSingleValue || CanFailOnGroup(call);
            });
          } else {
            return false;
          }
        },
        node);
    return checked || std::ranges::any_of(InputsOf(node), [](const LogicalNodePtr& input) {
             return HasCheckedWindowSubqueryEvaluation(*input);
           });
  }
  [[nodiscard]] std::optional<LogicalType> WindowBindingType(ColumnId id) const {
    if (const auto input = scope_.Find(id)) {
      return scope_.bindings()[input->binding].columns()[input->column].type;
    }
    if (const auto key = std::ranges::find(key_ids_, id); key != key_ids_.end()) {
      return keys_[Narrow<std::size_t>(key - key_ids_.begin())].type;
    }
    if (const auto call = std::ranges::find(select_.aggregates, id, &AggregateCall::id);
        call != select_.aggregates.end()) {
      return call->type;
    }
    if (const auto computed = std::ranges::find(having_ids_, id); computed != having_ids_.end()) {
      return having_exprs_[Narrow<std::size_t>(computed - having_ids_.begin())]->type;
    }
    return std::nullopt;
  }
  bool PreWindow() const { return window_input_ && !aggregate_argument_ && !lookup_only_; }
  bool PostWindow() const {
    return has_windows_ && !aggregate_argument_ && !window_input_ && !lookup_only_ &&
           (clause_ == Clause::kSelect || clause_ == Clause::kOrderBy);
  }
  ValueStage SubqueryStage() const {
    if (PreWindow()) {
      return ValueStage::kBeforeWindow;
    }
    return PostWindow() ? ValueStage::kAfterWindow : ValueStage::kQueryBlock;
  }
  std::vector<SlotEntry>& ValueSlot(bool group) {
    switch (SubqueryStage()) {
      case ValueStage::kBeforeWindow:
        return window_input_slot_;
      case ValueStage::kAfterWindow:
        return window_slot_;
      case ValueStage::kQueryBlock:
        return group ? group_slot_ : RowSlot();
    }
    std::unreachable();
  }

  ComputeNode aggregate_masks_;
  std::set<ColumnId> filtered_float_arguments_;
  std::vector<ExprPtr> input_exprs_;  // computed above the joins, on computed columns
  std::vector<ColumnId> input_ids_;   // per input expression: its column
  std::vector<BoundColumn> keys_;     // GROUP BY keys, as columns of the input
  std::vector<ColumnId> key_ids_;     // per key: its column in the aggregation's output
  std::vector<ExprPtr> key_exprs_;    // per key: its input-scope expression
  std::vector<bool> key_float_;
  std::vector<std::uint8_t> select_group_keys_;  // per key with grouping sets: named or ordinal
  std::vector<std::optional<std::size_t>> group_key_of_item_;  // per item: its original slot
  std::vector<std::optional<std::size_t>> repeated_named_group_keys_;
  std::optional<std::size_t> duplicate_group_key_;  // last synthesized INTEGER 42
  // GROUP BY in grouping-set syntax (ADR 0038): each set as indices into keys_, ascending, in
  // DuckDB's order, duplicates kept; empty for a plain GROUP BY.
  std::vector<std::vector<std::size_t>> grouping_sets_;
  std::vector<GroupingCall> grouping_calls_;  // GROUPING(...) calls, in the order first bound
  bool constant_group_item_ = false;          // a plain GROUP BY item that is a constant (no key)
  bool window_input_ = false;
  bool has_windows_ = false;
  std::vector<ExprPtr> post_exprs_;  // computed over the aggregation's output
  std::vector<ColumnId> post_ids_;   // per post expression: its column
  // What HAVING's conditions compute, below their filter and so below post_exprs_: DuckDB filters
  // HAVING before it computes the select list.
  std::vector<ExprPtr> having_exprs_;
  std::vector<ColumnId> having_ids_;  // per HAVING expression: its column
  std::vector<Predicate> having_;
  std::vector<SortKey> sort_keys_;
  // Under SELECT DISTINCT (ADR 0037's AG3): per sort key, the select item it orders by, which the
  // sort reads above the dedup instead.
  std::vector<std::size_t> sort_items_;
  // HAVING's slot (ADR 0041's decision 9), directly above the filter of HAVING's other conjuncts
  // and below the select list's computed columns.
  std::vector<SlotEntry> group_slot_;
  struct GroupedMembershipProbe {
    ExprPtr expr;
    SourceSpan span;
    std::string message;
  };
  std::vector<GroupedMembershipProbe> grouped_membership_probes_;
  // ADR 0041's decision 10: each subquery value is bound once per slot. The first binding plants
  // its one-row join in the slot, and a later binding of a subquery written alike reads its column.
  // An IN subquery's mark (ADR 0041's SQ7) is remembered alike, by its set's query and its probe
  // as bound, which tells apart one text that resolves differently in two clauses of a slot (an
  // inner ON sees fewer FROM items than WHERE does) and matches two spellings of one column; IN
  // and NOT IN share it.
  struct BoundValue {
    std::optional<std::size_t> block;  // the block whose per-row slot holds it; none: HAVING's
    ValueStage stage = ValueStage::kQueryBlock;
    sql::SubqueryExpr written;  // a copy: the first binding is often of a temporary
    Typed value;
    ExprPtr probe;  // a mark's bound probe; null for a value
    // Its join's sub-plan, by which TakeFromTail finds the join in its slot's tail.
    const LogicalNode* right = nullptr;
    bool deferred = false;  // in its slot's tail (row_tail_, group_tail_)
    // A correlated value (ADR 0041's SQ5): the ids its block reads from the enclosing blocks, by
    // which the memo knows it, and the inner ON it was bound in (none: where the whole FROM is
    // visible), whose names an occurrence elsewhere may resolve differently. Empty for an
    // uncorrelated value and a mark, whose text is their binding.
    std::vector<ColumnId> free;
    std::optional<std::size_t> on_position;
    bool enclosing_probe_checked = false;
    bool bound_in_having = false;
    std::optional<Clause> alias_clause;
    ColumnId replaceable_membership_mark = kNoColumnId;

    [[nodiscard]] bool AliasScopeMatches(Clause clause) const {
      return !alias_clause.has_value() || alias_clause == clause;
    }

    [[nodiscard]] bool MatchesMembership(const sql::SubqueryExpr& query, const Expr& operand,
                                         std::optional<std::size_t> slot, ValueStage at) const {
      return block == slot && stage == at && probe != nullptr && SameExpr(*probe, operand) &&
             sql::EqualIgnoringSpans(*written.query, *query.query);
    }
  };
  std::vector<BoundValue> values_;
  [[nodiscard]] bool IndependentWindowScalar(ColumnId id) const {
    return std::ranges::any_of(values_, [id](const BoundValue& value) {
      const auto* column = std::get_if<ColumnExpr>(&value.value.expr->node);
      return value.stage == ValueStage::kBeforeWindow && value.free.empty() &&
             value.written.kind == sql::SubqueryExpr::Kind::kScalar && column != nullptr &&
             column->id == id;
    });
  }
  // The marks and the correlated values (ADR 0041's SQ7a, SQ5b) the select list plants -- its bare
  // aggregate items bind before WHERE, its other items after WHERE and GROUP BY, all before HAVING:
  // each slot's tail, assembled above the slot's own entries, so a mark computes its probe, and a
  // correlated value's join back its maps, only over the rows that WHERE's and HAVING's filters
  // keep. A later clause that reads one moves it to the end of its slot's own entries
  // (TakeFromTail), below that clause's own entry.
  std::vector<SlotEntry> row_tail_;
  std::vector<SlotEntry> group_tail_;
  bool deferring_ = false;  // while the select list binds
  // OR factoring's bind-only path: subquery values are bound for their errors, and plant nothing.
  bool dry_run_ = false;
  // BindOutput's speculative binding of an expression as a GROUP BY key: a subquery's value is only
  // looked up in the memo (and taken from the tail), never bound or planted (ADR 0041's SQ2b).
  bool lookup_only_ = false;
  // An aggregate's argument is binding: where a subquery's block in it binds (ADR 0041's decision
  // 23).
  bool aggregate_argument_ = false;
  bool aggregate_filter_ = false;
  bool direct_filter_safety_ = false;
  bool filter_reads_correlated_value_ = false;
  bool unsafe_filter_probe_ = false;
  std::optional<SourceSpan> failing_filter_;
  // The filter of the conjunct being bound that holds a value: where its operands are computed.
  SlotFilter* in_slot_ = nullptr;
};

arrow::Status Binder::BindSelectList() {
  static_assert(sql::kSelectItemKinds == 2, "revisit this walk");
  clause_ = Clause::kSelect;
  SelectList& list = select_;
  if (stmt_.items.empty()) {
    return BindError("the select list is empty", stmt_.span);
  }
  list.span = Cover(stmt_.items.front().span, stmt_.items.back().span);
  // Per star: the bindings it expands, [first, last) -- every one for `*`, the one a `t.*` names.
  // Found for every star before any item binds, as DuckDB expands its stars first, so a star's
  // error wins over an earlier item's and over an unsupported column type: rule 5 of ADR 0022 for
  // `*`, and for `t.*` its one FROM item of this block (Scope::StarBinding).
  std::vector<std::pair<std::size_t, std::size_t>> expands(stmt_.items.size());
  std::vector<const Scope*> star_scopes(stmt_.items.size(), &scope_);
  for (std::size_t i = 0; i < stmt_.items.size(); ++i) {
    const sql::SelectStar* star = stmt_.items[i].star();
    if (star == nullptr) {
      continue;
    }
    ANTB1_CHECK(!stmt_.items[i].alias.has_value());  // the parser refuses one (DuckDB renames)
    if (!star->qualifier.empty()) {
      ARROW_ASSIGN_OR_RAISE(const auto outer, scope_.LookUpOuterStar(star->qualifier, star->span));
      if (outer.has_value()) {
        if (exists_ == nullptr || stmt_.distinct) {
          return UnsupportedError(
              "outer qualified stars are supported only in an EXISTS select list", star->span);
        }
        if (outer->scope != scope_.outer() ||
            outer->scope->subquery_place() != Scope::SubqueryPlace::kCondition) {
          return UnsupportedError(
              "outer qualified stars require EXISTS in the directly enclosing "
              "block's WHERE or ON",
              star->span);
        }
        star_scopes[i] = outer->scope;
        expands[i] = {outer->binding, outer->binding + 1};
        continue;
      }
      ARROW_ASSIGN_OR_RAISE(const std::size_t b, scope_.StarBinding(star->qualifier, star->span));
      expands[i] = {b, b + 1};
      continue;
    }
    if (const auto conflict = scope_.FindStarConflict()) {
      return BindError(std::format("'*' is ambiguous: two FROM items named '{}' have a column '{}'",
                                   scope_.bindings()[conflict->first].name(), conflict->column),
                       star->span);
    }
    expands[i] = {0, scope_.bindings().size()};
  }
  // The first plain column, a star's included: the column a query with aggregates and no GROUP BY
  // must not select, named as DuckDB names it.
  std::optional<std::pair<SourceSpan, std::string>> first_column;
  std::size_t unexpanded = 0;  // the columns of the unexpanded stars so far (inside EXISTS)
  for (std::size_t i = 0; i < stmt_.items.size(); ++i) {
    const sql::SelectItem& item = stmt_.items[i];
    if (const sql::SelectStar* star = item.star()) {
      const auto [first, last] = expands[i];
      if (exists_ != nullptr && !stmt_.distinct) {
        // Checked, not expanded (ADR 0023, ADR 0041's decision 5): neither the semi or anti join
        // nor the count of an uncorrelated EXISTS reads these columns, and the expansion below is
        // where a column's engine type is checked. GROUP BY and ORDER BY positions still count its
        // columns (PositionOf), and the grouping checks read them (CheckGrouped). A DISTINCT's list
        // is its rows, which an uncorrelated EXISTS counts (WithoutSelectList keeps it), so its
        // stars expand as any block's do; a correlated EXISTS over a DISTINCT is refused before
        // this (GateCorrelatedExists).
        UnexpandedStar unexpanded_star{.position = list.items.size() + unexpanded,
                                       .width = 0,
                                       .ids = {},
                                       .names = {},
                                       .span = star->span};
        for (std::size_t b = first; b < last; ++b) {
          for (const BindingColumn& column : star_scopes[i]->bindings()[b].columns()) {
            list.unexpanded_names.push_back(column.name);
            ++unexpanded_star.width;
            // An enclosing column is constant within this block's groups. Its select-list
            // value is discarded by EXISTS, so it introduces no runtime correlation.
            if (star_scopes[i] == &scope_) {
              unexpanded_star.ids.push_back(column.id);
              unexpanded_star.names.push_back(column.name);
            }
          }
        }
        unexpanded += unexpanded_star.width;
        if (!first_column.has_value() && !unexpanded_star.names.empty()) {
          first_column.emplace(star->span, unexpanded_star.names.front());
        }
        list.unexpanded.push_back(std::move(unexpanded_star));
        continue;
      }
      for (std::size_t b = first; b < last; ++b) {
        for (std::size_t c = 0; c < scope_.bindings()[b].columns().size(); ++c) {
          ARROW_ASSIGN_OR_RAISE(
              BoundColumn column,
              scope_.Reference(ColumnLocation{.binding = b, .column = c}, star->span));
          if (!first_column.has_value()) {
            first_column.emplace(star->span, column.name);
          }
          list.output.push_back(
              plan::OutputColumn{.name = column.name,
                                 .type = column.type,
                                 .id = kNoColumnId,
                                 .stored_as_float = scope_.StoredAsFloat(column.id)});
          list.items.emplace_back(ItemKind::kColumn, list.columns.size());
          list.column_spans.push_back(star->span);
          list.column_written.push_back(column.name);
          list.aliases.emplace_back();
          list.spans.push_back(star->span);
          list.implicit_names.emplace_back(ImplicitName{.name = column.name, .alias = false});
          list.columns.push_back(std::move(column));
        }
      }
      continue;
    }
    const sql::SelectExpr& expr = *item.expr();
    list.aliases.push_back(item.alias);
    list.spans.push_back(expr.span());
    const auto* call = std::get_if<sql::AggregateCall>(&expr);
    bool rewritten = false;
    if (call != nullptr) {
      ARROW_ASSIGN_OR_RAISE(const auto outer, SelectAggregateOwner(*call));
      if (outer.has_value()) {
        call = nullptr;  // deferred expression over an enclosing aggregate
      } else {
        ARROW_ASSIGN_OR_RAISE(const auto rewrite, RewritableSum(*call));
        rewritten = rewrite.has_value();
      }
    }
    if (call != nullptr && !rewritten) {
      ARROW_ASSIGN_OR_RAISE(AggregateCall bound, BindAggregate(*call));
      list.output.push_back(plan::OutputColumn{.name = item.alias.value_or(ResultName(*call)),
                                               .type = bound.type,
                                               .id = kNoColumnId,
                                               .stored_as_float = FloatResult(bound)});
      list.items.emplace_back(ItemKind::kAggregate, list.aggregates.size());
      list.implicit_names.emplace_back();
      bound.id = ids_.Next();
      list.aggregates.push_back(std::move(bound));
      continue;
    }
    if (const auto* lit = std::get_if<sql::Literal>(&expr)) {
      const bool null_item = lit->kind == sql::Literal::Kind::kNull;
      // A NULL item, which only a UNION ALL branch has (the parser refuses it elsewhere): a NULL
      // of INTEGER here, which BindSetOperation retypes (ADR 0037's NL3).
      std::pair<Constant, std::string> constant{
          Constant{.type = LogicalType::kInteger, .value = std::monostate{}}, "NULL"};
      if (!null_item) {
        ARROW_ASSIGN_OR_RAISE(constant, BindConstant(*lit));
      }
      list.output.push_back(
          plan::OutputColumn{.name = item.alias.value_or(std::move(constant.second)),
                             .type = constant.first.type,
                             .id = kNoColumnId,
                             .stored_as_float = false,
                             .null_item = null_item});
      list.items.emplace_back(ItemKind::kConstant, list.constants.size());
      list.implicit_names.emplace_back();
      if (HasGroupBy(stmt_) && IsDuplicateGroupLiteral(*lit)) {
        list.duplicate_literals.push_back(list.constants.size());
      }
      list.constants.push_back(std::move(constant.first));
      continue;
    }
    if (const auto* ref = std::get_if<sql::ColumnRef>(&expr)) {
      ARROW_ASSIGN_OR_RAISE(BoundColumn column, Resolve(*ref));
      if (OuterSelectItem() && (exists_ != nullptr || HasGroupBy(stmt_) || local_aggregate_) &&
          !scope_.Find(column.id).has_value()) {
        // An enclosing value is constant for each binding and does not need an inner GROUP BY key.
        list.output.push_back(plan::OutputColumn{.name = item.alias.value_or(column.name)});
        list.items.emplace_back(ItemKind::kExpression, list.exprs.size());
        list.implicit_names.emplace_back();
        list.exprs.push_back(&expr);
        continue;
      }
      // DuckDB names a plain column by its declared name, not as written.
      list.output.push_back(plan::OutputColumn{.name = item.alias.value_or(column.name),
                                               .type = column.type,
                                               .id = kNoColumnId,
                                               .stored_as_float = scope_.StoredAsFloat(column.id)});
      list.items.emplace_back(ItemKind::kColumn, list.columns.size());
      list.column_spans.push_back(ref->span);
      list.column_written.push_back(WrittenName(*ref));
      if (item.alias.has_value()) {
        list.implicit_names.emplace_back();
      } else {
        list.implicit_names.emplace_back(
            ImplicitName{.name = column.name, .alias = ref->name != column.name});
      }
      if (!first_column.has_value()) {
        first_column.emplace(ref->span, ref->name);
      }
      list.columns.push_back(std::move(column));
      continue;
    }
    // Bound once the query's shape and keys are known (BindSelectExpressions).
    list.output.push_back(plan::OutputColumn{.name = item.alias.value_or(""), .type = {}});
    list.items.emplace_back(ItemKind::kExpression, list.exprs.size());
    list.implicit_names.emplace_back();
    list.exprs.push_back(&expr);
  }
  if (!HasGroupBy(stmt_) && (implicit_global_ || local_aggregate_) && first_column.has_value()) {
    return BindError(std::format("column '{}' must be inside an aggregate function: a query with "
                                 "aggregates cannot also select plain columns (there is no "
                                 "GROUP BY)",
                                 first_column->second),
                     first_column->first);
  }
  return arrow::Status::OK();
}

namespace {

// One step of DuckDB's MoveConstantsRule (move_constants.cpp) at `<operand> <op> k`, for an operand
// x + c, c + x, x - c, c - x or x * c of an integer type of range `range`: kMove with the new k
// and op; kDecide with the outcome where DuckDB replaces the comparison by a constant_or_null over
// x -- FALSE for an = whose new k is outside the type or whose c does not divide k, TRUE for a <>
// whose c does not divide k, NULL for a NULL x either way; or kStop. An IS [NOT] DISTINCT FROM
// (`distinct`) is never decided, as DuckDB decides only an = and a <>. DuckDB's FALSE for any
// other comparison whose quotient leaves the type (x * -1 against the type's minimum) is a wrong
// answer of its own, and this stops there instead.
struct MoveStep {
  enum class Kind : std::uint8_t { kMove, kDecide, kStop };
  Kind kind = Kind::kStop;
  Int128 k = 0;
  sql::CompareOp op = sql::CompareOp::kEq;
  bool truth = false;  // of a kDecide: TRUE (a <>) or FALSE (an =)
};

MoveStep MoveStepOf(ArithOp arith, Int128 c, bool constant_right, Int128 k, sql::CompareOp op,
                    IntegerRange range, bool distinct, std::string_view& guard) {
  const auto fits = [&range](Int128 v) { return v >= range.min && v <= range.max; };
  const bool equal = op == sql::CompareOp::kEq && !distinct;
  const bool not_equal = op == sql::CompareOp::kNe && !distinct;
  const auto stop = [&](std::string_view reason) {
    guard = reason;
    return MoveStep{};
  };
  const MoveStep never{.kind = MoveStep::Kind::kDecide, .truth = false};
  Int128 moved = 0;
  sql::CompareOp next = op;
  switch (arith) {
    case ArithOp::kAdd:
      if (__builtin_sub_overflow(k, c, &moved)) {
        return stop("subtraction_overflow");
      }
      break;
    case ArithOp::kSubtract:
      if (constant_right ? __builtin_add_overflow(k, c, &moved)
                         : __builtin_sub_overflow(c, k, &moved)) {
        return stop(constant_right ? "addition_overflow" : "subtraction_overflow");
      }
      if (!constant_right) {
        next = Mirror(op);
      }
      break;
    case ArithOp::kMultiply:
      if (c == 0) {
        return stop("zero_multiplier");  // DuckDB leaves x * 0 to its ArithmeticSimplification (and
                                         // k % 0 is none)
      }
      if (k % c != 0) {
        if (equal || not_equal) {
          return MoveStep{.kind = MoveStep::Kind::kDecide, .truth = not_equal};
        }
        return stop("non_integral_quotient");
      }
      moved = k / c;
      next = c < 0 ? Mirror(op) : op;
      break;
    default:
      return stop("unsupported_arithmetic");
  }
  if (!fits(moved)) {
    if (arith == ArithOp::kMultiply && not_equal) {
      return MoveStep{.kind = MoveStep::Kind::kDecide, .truth = true};
    }
    return equal ? never : stop("result_out_of_range");
  }
  return MoveStep{.kind = MoveStep::Kind::kMove, .k = moved, .op = next};
}

// Whether `expr` is an integer literal, the minuses over it included: the parser folds -(1) into
// the literal -1, as DuckDB's parser does.
bool IsIntegerLiteral(const sql::Expr& expr) {
  const auto* literal = std::get_if<sql::Literal>(&expr);
  return literal != nullptr && literal->kind == sql::Literal::Kind::kInteger &&
         !IsApproximateNumber(literal->text);
}

// Whether DuckDB 2.0 removes a comparison's cast from `from` to `to`: the column cast must
// be lossless and the constant k must convert back exactly under its invertibility rules.
// A narrowing or otherwise lossy cast stays in the expression and can still fail at runtime.
bool DropsCast(LogicalType from, LogicalType to, Int128 k, std::string_view& guard) {
  // DuckDB 2.0 checks the column cast before trying to cast the constant back. Integer
  // narrowing can throw; a signed target must also hold every unsigned source value.
  const bool floating = to == LogicalType::kDouble &&
                        (from == LogicalType::kSmallInt || from == LogicalType::kUSmallInt ||
                         from == LogicalType::kInteger);
  if (!floating && !IsExactWidening(from, to)) {
    guard = "lossy_cast";
    return false;
  }
  if (!floating && IsInteger(from) != IsInteger(to)) {
    // Integer/DECIMAL casts do not meet DuckDB's constant-side invertibility rule: an
    // integer type cannot hold all values of a DECIMAL with the same digit width.
    guard = "integer_decimal_cast";
    return false;
  }
  if (from == LogicalType::kDecimal && to == LogicalType::kDecimal && from.scale() != to.scale()) {
    guard = "scale_change";
    return false;
  }
  // An integer k in an integer type's range, or within a DECIMAL(p, s)'s p - s integer digits.
  const auto holds = [k](LogicalType type) {
    if (IsInteger(type)) {
      const IntegerRange range = RangeOf(type);
      return k >= range.min && k <= range.max;
    }
    const Int128 limit = PowerOfTen(type.width() - type.scale());
    return k > -limit && k < limit;
  };
  if (!holds(from) || (!floating && !holds(to))) {
    guard = "constant_out_of_cast_range";
    return false;
  }
  return true;
}

// The type DuckDB's binder gives a BETWEEN, casting its operand and both bounds to it, so that both
// its comparisons compare in it (bind_between_expression.cpp): its comparison typing of the operand
// with the low bound, and of that with the high one, where an integer literal (IsIntegerLiteral)
// takes the other value's type if it fits it and any two other values take their common type
// (CommonValueType). std::nullopt where a value does not bind or is no number (a string literal,
// which takes the other's type, or a date): the comparisons then move as they would alone.
template <class BindFn>
std::optional<LogicalType> BetweenType(const sql::BetweenExpr& between, const BindFn& bind,
                                       PlannerTrace* trace) {
  struct Value {
    LogicalType type;
    std::optional<Int128> literal;  // an integer literal's value, of its own type
  };
  const auto value_of = [&bind](const sql::Expr& expr) -> std::optional<Value> {
    if (IsIntegerLiteral(expr)) {
      const auto literal = FoldTyped(expr);
      if (!literal.has_value() || !literal->ok()) {
        return std::nullopt;
      }
      return Value{.type = (*literal)->type, .literal = (*literal)->value};
    }
    const arrow::Result<Typed> typed = bind(expr);
    if (!typed.ok() ||
        (!IsNumeric(typed->expr->type) && typed->expr->type != LogicalType::kDecimal)) {
      return std::nullopt;
    }
    return Value{.type = typed->expr->type, .literal = std::nullopt};
  };
  const auto fits = [](Int128 value, LogicalType type) {
    if (!IsInteger(type)) {
      return false;
    }
    const IntegerRange range = RangeOf(type);
    return value >= range.min && value <= range.max;
  };
  const auto compared = [&fits, trace](const Value& a, const Value& b) {
    if (a.literal.has_value() && !b.literal.has_value() && fits(*a.literal, b.type)) {
      return b.type;
    }
    if (b.literal.has_value() && !a.literal.has_value() && fits(*b.literal, a.type)) {
      return a.type;
    }
    return CommonValueType(a.type, b.type, trace).value_or(a.type);
  };
  const std::optional<Value> operand = value_of(*between.operand);
  const std::optional<Value> low = value_of(*between.low);
  const std::optional<Value> high = value_of(*between.high);
  if (!operand.has_value() || !low.has_value() || !high.has_value()) {
    return std::nullopt;
  }
  return compared(Value{.type = compared(*operand, *low), .literal = std::nullopt}, *high);
}

}  // namespace

// Move an integer comparison's constants after rewriting its operand bottom-up, as DuckDB
// 2.0 does. Rewrites and moves repeat until stable; a cast is removed only under DropsCast's
// lossless rules. Overflowing constant expressions remain unfolded and fail when evaluated.
// MoveStepOf decides equality or inequality when multiplication cannot reach the compared
// integer, preserving NULL propagation. NOT is applied after its child comparison is rewritten.
// std::nullopt leaves the comparison unchanged; otherwise return its new operand and constant,
// or its decided truth value. folded_type is the common comparison type (including BETWEEN).
template <class BindFn>
arrow::Result<std::optional<Binder::Moved>> Binder::MoveConstants(
    const sql::Expr& operand, sql::CompareOp op, const sql::Literal& literal, const BindFn& bind,
    std::optional<LogicalType> folded_type, bool distinct) {
  const auto stopped = [&](std::string_view guard) {
    if (options_.trace != nullptr && (std::holds_alternative<sql::BinaryExpr>(operand) ||
                                      std::holds_alternative<sql::CastExpr>(operand))) {
      options_.trace->Decision("binding", "move_guard", TraceOutcome::kRejected, guard,
                               {{"comparison", std::to_underlying(op)}, {"distinct", distinct}});
    }
    return std::nullopt;
  };
  if (IsApproximateNumber(literal.text)) {
    return stopped("approximate_literal");
  }
  Int128 k = 0;
  if (literal.kind == sql::Literal::Kind::kDecimal) {
    // A decimal of scale 0 (`5.`, DECIMAL(1,0) to DuckDB) is an integer k compared in a DECIMAL,
    // behind a cast DuckDB drops where k fits the operand's type (DropsCast).
    const std::optional<DecimalLiteral> decimal =
        ParseDecimalLiteral(literal.text, literal.negative);
    if (!decimal.has_value() || decimal->type.scale() != 0) {
      return stopped("non_integral_decimal");
    }
    k = decimal->unscaled;
    folded_type = CommonValueType(folded_type, decimal->type, options_.trace);
  } else if (literal.kind == sql::Literal::Kind::kInteger) {
    const auto exact = ParseExactNumber(literal.text, literal.negative);
    if (!exact.has_value() || exact->huge) {
      return stopped("oversized_integer");
    }
    k = exact->negative ? -exact->magnitude : exact->magnitude;
  } else {
    return stopped("non_numeric_literal");
  }
  sql::CompareOp current = op;
  bool changed = false;
  const auto decided = [&current](ExprPtr x, const MoveStep& step) {
    return Moved{.operand = std::move(x),
                 .op = current,
                 .k = 0,
                 .outcome = step.truth ? Moved::Outcome::kNotNull : Moved::Outcome::kFalse};
  };
  // The type k is compared in: the operand's, or the one DuckDB's binder casts the operand to, of
  // a constant expression k was folded from or of a BETWEEN (BetweenType) where wider; then that
  // of each operand a dropped cast reaches.
  ARROW_ASSIGN_OR_RAISE(const Typed whole, bind(operand));
  LogicalType compared =
      CommonValueType(whole.expr->type, folded_type, options_.trace).value_or(whole.expr->type);
  // In DuckDB 2.0 the complete operand is simplified before the comparison's rules run.
  ExprPtr x = RewriteArithmetic(whole.expr, options_.trace);
  changed = x != whole.expr;
  // The passes, each followed by the moves it allows (a pass reads no cast of a value to its own
  // type, which DuckDB's binder never writes).
  for (;;) {
    ExprPtr passed = RewriteArithmetic(x, options_.trace);
    bool stepped = passed != x;
    x = std::move(passed);
    std::string_view guard;
    for (;;) {
      if (x->type != compared) {
        if (!DropsCast(x->type, compared, k, guard)) {
          break;
        }
        compared = x->type;
        stepped = true;
      }
      const LogicalType type = x->type;
      if (const auto* cast = std::get_if<CastExpr>(&x->node)) {
        if (!DropsCast(cast->operand->type, type, k, guard)) {
          break;
        }
        x = cast->operand;
        compared = x->type;
        stepped = true;
        continue;
      }
      if (!IsInteger(type)) {
        guard = "non_integer_operand";
        break;
      }
      const IntegerRange range = RangeOf(type);
      if (k < range.min || k > range.max) {
        guard = "constant_out_of_range";
        break;
      }
      const auto* arith = std::get_if<ArithExpr>(&x->node);
      if (arith == nullptr) {
        break;
      }
      const std::optional<Int128> right = IntegerConstant(*arith->right);
      const std::optional<Int128> left = IntegerConstant(*arith->left);
      if (right.has_value() == left.has_value()) {
        guard = right ? "two_unfolded_constants" : "no_constant";
        break;
      }
      const ExprPtr& rest = right.has_value() ? arith->left : arith->right;
      const MoveStep step = MoveStepOf(arith->op, right.value_or(left.value_or(0)),
                                       right.has_value(), k, current, range, distinct, guard);
      if (step.kind == MoveStep::Kind::kDecide) {
        return decided(rest, step);
      }
      if (step.kind == MoveStep::Kind::kStop) {
        break;
      }
      x = rest;
      k = step.k;
      current = step.op;
      stepped = true;
    }
    if (!stepped) {
      if (!guard.empty()) {
        stopped(guard);
      }
      break;
    }
    changed = true;
  }
  // An operand of a narrower type left behind a cast DuckDB keeps: compared through it.
  if (x->type != compared) {
    std::string name = std::format("CAST({} AS {})", x->name, ToString(compared));
    x = std::make_shared<const Expr>(
        Expr{.node = CastExpr{.operand = x}, .type = compared, .name = std::move(name)});
  }
  if (!changed) {
    return std::nullopt;
  }
  return Moved{.operand = std::move(x), .op = current, .k = k, .outcome = Moved::Outcome::kCompare};
}

// A condition of WHERE (the input scope) or HAVING (the output scope, `having`): an operand
// <op> literal is folded exactly into the operand's type as for a column; operand <op> operand
// compares two columns; [NOT] LIKE and [NOT] IN take a literal pattern or list. An operand that is
// not a column of the scope is computed.
arrow::Result<Predicate> Binder::BindCondition(const sql::Expr& conjunct, bool having) {
  const auto bind = [&](const sql::Expr& e) -> arrow::Result<Typed> {
    if (having) {
      if (const auto* ref = std::get_if<sql::ColumnRef>(&e)) {
        ARROW_ASSIGN_OR_RAISE(auto resolved, ResolveHavingName(*ref));
        if (resolved.has_value()) {
          return *std::move(resolved);
        }
      }
      return BindOutput(e);
    }
    return BindInput(e);
  };
  const auto column_of = [&](const Typed& t) {
    return having ? HavingColumn(t) : InputColumn(t, /*where=*/true);
  };
  return BindConditionWith(conjunct, /*input=*/!having, bind, column_of, /*nested=*/false);
}

// BindConditionWith's visitor: the condition leaves that RejectCondition admits ([NOT] LIKE,
// [NOT] IN and the comparisons) as predicates. Any other kind of node is no leaf.
template <class BindFn, class ColumnOf>
struct Binder::BindConditionOf {
  arrow::Result<Predicate> operator()(const sql::WindowCall& /*call*/) const {
    ConditionAsOperand();
  }
  Binder& binder;
  const BindFn& bind;
  const ColumnOf& column_of;
  bool input = false;
  bool nested = false;
  // The type of the constant expression a literal side was folded from, or of a BETWEEN's values
  // (MoveConstants), and what the binder wrote the comparison for (written_comparisons_).
  std::optional<LogicalType> folded_type = std::nullopt;
  bool distinct_from = false;
  WrittenComparison* written_for = nullptr;

  // `operand <op> literal` (and the LIKE and IN forms) through the column binders.
  arrow::Result<Predicate> WithLiteral(const sql::Expr& operand_expr, sql::CompareOp op,
                                       const sql::Literal& literal,
                                       const std::vector<sql::Literal>& list,
                                       SourceSpan span) const {
    ARROW_ASSIGN_OR_RAISE(const Typed operand, bind(operand_expr));
    return WithBound(operand, operand_expr.span(), op, literal, list, span);
  }
  // The same over a bound operand, written at `operand_span`.
  arrow::Result<Predicate> WithBound(const Typed& operand, SourceSpan operand_span,
                                     sql::CompareOp op, const sql::Literal& literal,
                                     const std::vector<sql::Literal>& list, SourceSpan span) const {
    const BoundColumn column = column_of(operand);
    // The comparison binders read the operand's name and span from a column reference.
    const sql::Comparison cmp{
        .column = sql::ColumnRef{.name = column.name, .quoted = false, .span = operand_span},
        .op = op,
        .literal = literal,
        .list = list,
        .span = span};
    return BindComparison(cmp, column, binder.options_.trace, operand.stored_as_float);
  }

  arrow::Result<Predicate> operator()(const sql::LikeExpr& like) const {
    return WithLiteral(*like.operand,
                       like.negated ? sql::CompareOp::kNotLike : sql::CompareOp::kLike,
                       std::get<sql::Literal>(*like.pattern), {}, like.span);
  }
  arrow::Result<Predicate> operator()(const sql::InExpr& in) const {
    // A constant integer expression (10 + 1) as the literal of its value, as on a side of a
    // comparison: then typed and folded as any value of the list; one that overflows its type is a
    // bind error.
    std::vector<sql::Literal> list;
    list.reserve(in.list.size());
    for (const sql::Expr& value : in.list) {
      if (const auto* literal = std::get_if<sql::Literal>(&value)) {
        list.push_back(*literal);
      } else {
        auto folded = FoldConstant(value, binder.options_.trace);
        if (auto* trace = binder.options_.trace) {
          trace->Decision("binding", "fold_constant",
                          folded.ok() ? TraceOutcome::kApplied : TraceOutcome::kFailed,
                          folded.ok() ? "in_list" : "in_list_overflow",
                          {{"item_index", list.size()}});
        }
        ARROW_RETURN_NOT_OK(folded.status());
        list.push_back(*std::move(folded));
      }
    }
    return WithLiteral(*in.operand, in.negated ? sql::CompareOp::kNotIn : sql::CompareOp::kIn,
                       sql::Literal{}, list, in.span);
  }
  arrow::Result<Predicate> operator()(const sql::BinaryExpr& binary) const {
    if (written_for == nullptr) {
      if (const auto entry = binder.written_comparisons_.find(&binary);
          entry != binder.written_comparisons_.end()) {
        BindConditionOf with = *this;
        with.written_for = &entry->second;
        with.distinct_from = entry->second.distinct;
        with.folded_type = entry->second.folded_type;
        return with(binary);
      }
    }
    // A constant integer expression on a side (1 + 2) as the literal of its value, which then
    // folds as any literal; one that overflows its type is a bind error. Being no literal, it is
    // of its own type, which DuckDB casts the operand to (MoveConstants).
    for (const bool left : {true, false}) {
      const sql::Expr& side = left ? *binary.left : *binary.right;
      if (std::holds_alternative<sql::Literal>(side) || !IsFoldableConstant(side)) {
        continue;
      }
      auto* trace = binder.options_.trace;
      if (!input && binder.ReadsDuplicateGroupValue(side)) {
        if (trace != nullptr) {
          trace->Decision("binding", "fold_constant", TraceOutcome::kSkipped, "reads_padded_key",
                          {{"left", left}});
        }
        continue;
      }
      auto result = FoldConstant(side, binder.options_.trace);
      if (!result.ok() && trace != nullptr) {
        trace->Decision("binding", "fold_constant", TraceOutcome::kFailed, "comparison_overflow",
                        {{"left", left}});
      }
      ARROW_ASSIGN_OR_RAISE(sql::Literal folded, std::move(result));
      if (!input && binder.PaddedDuplicateGroupKey() && IsDuplicateGroupLiteral(folded)) {
        if (trace != nullptr) {
          trace->Decision("binding", "fold_constant", TraceOutcome::kSkipped, "matches_padded_key",
                          {{"left", left}});
        }
        continue;
      }
      if (trace != nullptr) {
        trace->Decision("binding", "fold_constant", TraceOutcome::kApplied, "comparison",
                        {{"left", left}});
      }
      sql::BinaryExpr literal = binary;
      (left ? literal.left : literal.right) = sql::Box<sql::Expr>(sql::Expr(std::move(folded)));
      BindConditionOf typed = *this;
      if (const auto constant = FoldTyped(side); constant.has_value() && constant->ok()) {
        typed.folded_type =
            CommonValueType(typed.folded_type, (*constant)->type, binder.options_.trace);
      }
      return typed(literal);
    }
    const sql::CompareOp op = SqlCompareOp(binary.op);
    const auto literal_of = [&](const sql::Expr& operand) -> const sql::Literal* {
      if (!input && binder.PaddedDuplicateGroupKey() && IsDuplicateGroupLiteral(operand)) {
        if (auto* trace = binder.options_.trace) {
          trace->Decision("binding", "fold_constant", TraceOutcome::kSkipped, "padded_literal");
        }
        return nullptr;
      }
      return std::get_if<sql::Literal>(&operand);
    };
    const auto* left_literal = literal_of(*binary.left);
    const auto* right_literal = literal_of(*binary.right);
    if (right_literal != nullptr || left_literal != nullptr) {
      const sql::Expr& operand_expr = right_literal != nullptr ? *binary.left : *binary.right;
      const sql::Literal& literal = right_literal != nullptr ? *right_literal : *left_literal;
      const sql::CompareOp oriented = right_literal != nullptr ? op : Mirror(op);
      {
        ARROW_ASSIGN_OR_RAISE(const auto moved,
                              binder.MoveConstants(operand_expr, oriented, literal, bind,
                                                   folded_type, distinct_from));
        if (auto* trace = binder.options_.trace) {
          if (moved.has_value()) {
            const std::string_view decided =
                moved->outcome == Moved::Outcome::kFalse ? "always_false" : "not_null";
            trace->Decision(
                "binding", "move_constants", TraceOutcome::kApplied,
                moved->outcome == Moved::Outcome::kCompare ? "simplified_operand" : decided);
          } else if (std::holds_alternative<sql::BinaryExpr>(operand_expr) ||
                     std::holds_alternative<sql::CastExpr>(operand_expr)) {
            trace->Decision("binding", "move_constants", TraceOutcome::kUnchanged, "no_exact_move");
          }
        }
        if (moved.has_value()) {
          const Typed operand{.expr = moved->operand};
          if (written_for != nullptr) {
            written_for->moved = moved->operand;
          }
          if (moved->outcome != Moved::Outcome::kCompare) {
            // A top-level FALSE reads nothing; inside an expression it is NULL for a NULL operand.
            const bool never = moved->outcome == Moved::Outcome::kFalse;
            return Predicate{
                .kind = never ? Predicate::Kind::kFalse : Predicate::Kind::kIsNotNull,
                .column = never && !nested ? std::nullopt : std::optional(column_of(operand)),
                .op = CompareOp::kEq,
                .constant = {},
                .values = {},
                .span = binary.span};
          }
          const sql::Literal k{.kind = sql::Literal::Kind::kInteger,
                               .negative = moved->k < 0,
                               .text = Int128ToString(moved->k < 0 ? -moved->k : moved->k),
                               .span = literal.span};
          return WithBound(operand, operand_expr.span(), moved->op, k, {}, binary.span);
        }
      }
      return WithLiteral(operand_expr, oriented, literal, {}, binary.span);
    }
    ARROW_ASSIGN_OR_RAISE(const Typed left, bind(*binary.left));
    ARROW_ASSIGN_OR_RAISE(const Typed right, bind(*binary.right));
    ARROW_RETURN_NOT_OK(CheckComparable(left, right, binary.op_span));
    return Predicate{.kind = Predicate::Kind::kCompareColumns,
                     .column = column_of(left),
                     .other = column_of(right),
                     .op = ToPlan(op),
                     .constant = {},
                     .values = {},
                     .span = binary.span};
  }
  // Two values compared as two columns are: a DECIMAL with a DECIMAL of any precision and scale and
  // with an integer exactly by value, and with a DOUBLE in DOUBLE after DuckDB's conversion (ADR
  // 0021 rule 11; the executor's comparison of the two columns).
  static arrow::Status CheckComparable(const Typed& left, const Typed& right, SourceSpan op_span) {
    const auto temporal = [](LogicalType t) {
      return t == LogicalType::kDate || t == LogicalType::kTimestamp;
    };
    if (left.expr->type != right.expr->type && temporal(left.expr->type) &&
        temporal(right.expr->type)) {
      return UnsupportedError("comparing a DATE with a TIMESTAMP is not supported", op_span);
    }
    if (!Comparable(left.expr->type, right.expr->type)) {
      return BindError(
          std::format("cannot compare {} with {}", DescribeOperand(left), DescribeOperand(right)),
          op_span);
    }
    if (left.stored_as_float || right.stored_as_float) {
      return UnsupportedError(
          "comparing a FLOAT column with another expression is not supported (antb1 reads FLOAT as "
          "DOUBLE, divergence D11)",
          op_span);
    }
    return arrow::Status::OK();
  }
  // left IS [NOT] DISTINCT FROM right (ADR 0037's OJ5b). Two values compare as kCompareColumns
  // does, as kIsDistinct or kIsNotDistinct. With a constant side, a conjunct: against NULL, IS
  // [NOT] NULL; IS NOT DISTINCT FROM a value keeps the rows `=` keeps, a NULL failing both. The
  // rest (IS DISTINCT FROM a value, an OR, and any nested one) BindBool binds lowered.
  arrow::Result<Predicate> operator()(const sql::DistinctFromExpr& distinct) const {
    if (const std::optional<sql::Expr> lowered =
            binder.LoweredGroupedDistinctFrom(distinct, input)) {
      if (nested) {
        return arrow::Status::Invalid("a nested IS [NOT] DISTINCT FROM a constant binds lowered");
      }
      if (std::holds_alternative<sql::IsNullExpr>(*lowered)) {
        return (*this)(std::get<sql::IsNullExpr>(*lowered));
      }
      const auto& both = std::get<sql::BinaryExpr>(*lowered);
      if (both.op != sql::BinaryOp::kAnd) {
        return arrow::Status::Invalid("IS DISTINCT FROM a value binds as a compound condition");
      }
      const WrittenScope written(binder, *both.left, WrittenComparison{.distinct = true});
      return (*this)(std::get<sql::BinaryExpr>(*both.left));
    }
    ARROW_ASSIGN_OR_RAISE(const Typed left, bind(*distinct.left));
    ARROW_ASSIGN_OR_RAISE(const Typed right, bind(*distinct.right));
    ARROW_RETURN_NOT_OK(CheckComparable(left, right, distinct.op_span));
    return Predicate{
        .kind = distinct.negated ? Predicate::Kind::kIsNotDistinct : Predicate::Kind::kIsDistinct,
        .column = column_of(left),
        .other = column_of(right),
        .op = CompareOp::kEq,
        .constant = {},
        .values = {},
        .span = distinct.span};
  }
  arrow::Result<Predicate> operator()(const sql::ColumnRef& /*ref*/) const { NotAConditionLeaf(); }
  arrow::Result<Predicate> operator()(const sql::Literal& /*lit*/) const { NotAConditionLeaf(); }
  arrow::Result<Predicate> operator()(const sql::AggregateCall& /*call*/) const {
    NotAConditionLeaf();
  }
  arrow::Result<Predicate> operator()(const sql::UnaryExpr& /*unary*/) const {
    NotAConditionLeaf();
  }
  arrow::Result<Predicate> operator()(const sql::BetweenExpr& /*between*/) const {
    NotAConditionLeaf();
  }
  // operand IS NULL as kIsNull, true or false; IS NOT NULL as a conjunct as kIsNotNull, which a
  // filter evaluates exactly (BindBool binds a nested one as NOT IS NULL, ADR 0037's NL4).
  arrow::Result<Predicate> operator()(const sql::IsNullExpr& is_null) const {
    ARROW_ASSIGN_OR_RAISE(const Typed operand, bind(*is_null.operand));
    if (is_null.negated && nested) {
      return arrow::Status::Invalid("a nested IS NOT NULL binds as NOT IS NULL");
    }
    return Predicate{
        .kind = is_null.negated ? Predicate::Kind::kIsNotNull : Predicate::Kind::kIsNull,
        .column = column_of(operand),
        .span = is_null.span};
  }
  arrow::Result<Predicate> operator()(const sql::FunctionCall& /*call*/) const {
    NotAConditionLeaf();
  }
  arrow::Result<Predicate> operator()(const sql::CaseExpr& /*c*/) const { NotAConditionLeaf(); }
  arrow::Result<Predicate> operator()(const sql::ExtractExpr& /*e*/) const { NotAConditionLeaf(); }
  arrow::Result<Predicate> operator()(const sql::CastExpr& /*cast*/) const { UnfoldedCast(); }
  // EXISTS as a condition (ADR 0041's decision 5): the count of at most one row of its block, a
  // value in the slot of the scope (the per-row one, or HAVING's), compared with 1; or, for a
  // correlated block, its two-valued mark (SQ8a), true where the block has a row. NOT EXISTS is the
  // parser's prefix NOT over it, which BindBool binds as a NOT. The gate admits no other subquery
  // as a condition.
  arrow::Result<Predicate> operator()(const sql::SubqueryExpr& s) const {
    if (s.kind != sql::SubqueryExpr::Kind::kExists) {
      RejectedSubquery();
    }
    ARROW_ASSIGN_OR_RAISE(const Typed value, binder.SubqueryValue(s, /*group=*/!input));
    if (value.expr->type == LogicalType::kBoolean) {
      return Predicate{.kind = Predicate::Kind::kIsTrue,
                       .column = column_of(value),
                       .op = CompareOp::kEq,
                       .constant = {},
                       .values = {},
                       .span = s.span};
    }
    return Predicate{.kind = Predicate::Kind::kCompare,
                     .column = column_of(value),
                     .op = CompareOp::kEq,
                     .constant = Constant{.type = LogicalType::kBigInt, .value = Int128{1}},
                     .values = {},
                     .span = s.span};
  }
};

template <class BindFn, class ColumnOf>
arrow::Result<Predicate> Binder::BindConditionWith(const sql::Expr& conjunct, bool input,
                                                   const BindFn& bind, const ColumnOf& column_of,
                                                   bool nested) {
  return std::visit(
      BindConditionOf<BindFn, ColumnOf>{
          .binder = *this, .bind = bind, .column_of = column_of, .input = input, .nested = nested},
      static_cast<const sql::ExprNode&>(conjunct));
}

namespace {

// DuckDB compares x BETWEEN lo AND hi with one common type of the three values, and x IN (v1, ...)
// with one of all of them (an IN list that holds a subquery's value, ADR 0041's SQ1), while antb1
// compares x >= lo and x <= hi, or x = v for each v, each in its own. They differ only when that
// type is DOUBLE (a DOUBLE column or an approximate literal, which an exponent or more than 38
// digits makes) and a pair that antb1 does not compare in DOUBLE would compare otherwise in DOUBLE:
// a BIGINT or HUGEINT value (a column, or a constant of that type), a FLOAT column, a decimal
// literal against an integer value, and a DECIMAL (ADR 0021): a DECIMAL operand against any value
// that is not DOUBLE (an integer or decimal literal, a constant, a column), or a DECIMAL column or
// expression as another value. Such a BETWEEN or IN is unsupported, unless the operand is DOUBLE:
// then every comparison is in DOUBLE already. `values` starts with the operand.
template <class BindFn>
arrow::Status CheckCommonType(std::span<const sql::Expr* const> values, const BindFn& bind,
                              SourceSpan op_span, std::string_view clause, std::string_view all) {
  bool any_double = false;
  bool any_wide = false;
  bool any_float = false;
  bool any_decimal = false;  // a decimal literal
  bool any_integer = false;
  bool any_varchar = false;
  bool operand_double = false;     // the operand is DOUBLE: both comparisons are DOUBLE anyway
  bool operand_decimal = false;    // the operand is a DECIMAL (a decimal literal too)
  bool any_exact_bound = false;    // a bound that is not DOUBLE
  bool any_decimal_bound = false;  // a bound that is a DECIMAL column or expression
  std::optional<LogicalType> temporal;
  const auto wide = [](LogicalType t) {
    return t == LogicalType::kBigInt || t == LogicalType::kHugeInt;
  };
  for (const sql::Expr* value : values) {
    const bool is_operand = value == values.front();
    bool is_double = false;
    bool is_decimal = false;
    if (const auto* lit = std::get_if<sql::Literal>(value)) {
      const bool number =
          lit->kind == sql::Literal::Kind::kInteger || lit->kind == sql::Literal::Kind::kDecimal;
      if (number && IsApproximateNumber(lit->text)) {
        is_double = true;
      } else if (lit->kind == sql::Literal::Kind::kDecimal) {
        any_decimal = true;
        operand_decimal = operand_decimal || is_operand;
      } else if (lit->kind == sql::Literal::Kind::kInteger) {
        const auto exact = ParseExactNumber(lit->text, lit->negative);
        const bool huge = !exact.has_value() || exact->huge;
        // 38 digits or more: HUGEINT or DOUBLE in DuckDB; antb1 treats it as both.
        any_double = any_double || huge;
        any_wide = any_wide || huge || exact->magnitude > RangeOf(LogicalType::kInteger).max;
      }
    } else if (IsConstantInteger(*value)) {
      auto folded = FoldTyped(*value);
      any_wide = any_wide || (folded.has_value() && folded->ok() && wide((*folded)->type));
    } else if (IsFoldableConstant(*value)) {
      is_double = true;  // a quotient of numbers, a DOUBLE (CT4)
    } else {
      ARROW_ASSIGN_OR_RAISE(const Typed typed, bind(*value));
      const LogicalType type = typed.expr->type;
      any_varchar = any_varchar || type == LogicalType::kVarchar;
      if (type == LogicalType::kDate || type == LogicalType::kTimestamp) {
        temporal = type;
      }
      if (typed.stored_as_float) {
        any_float = true;
      } else if (type == LogicalType::kDouble) {
        is_double = true;
      } else if (type == LogicalType::kDecimal) {
        is_decimal = true;
        operand_decimal = operand_decimal || is_operand;
      } else if (IsInteger(type)) {
        any_integer = true;
        any_wide = any_wide || wide(type);
      }
    }
    any_double = any_double || is_double;
    operand_double = operand_double || (is_operand && is_double);
    any_exact_bound = any_exact_bound || (!is_operand && !is_double);
    any_decimal_bound = any_decimal_bound || (!is_operand && is_decimal);
  }
  // Pairwise, a string literal compares with a VARCHAR value and a DATE value alike; DuckDB
  // rejects the mix.
  if (any_varchar && temporal.has_value()) {
    return BindError(std::format("Cannot mix values of type VARCHAR and {} in {} clause",
                                 ToString(*temporal), clause),
                     op_span);
  }
  const bool decimal_pair = (operand_decimal && any_exact_bound) || any_decimal_bound;
  if (any_double && !operand_double &&
      (any_wide || any_float || (any_decimal && any_integer) || decimal_pair)) {
    return UnsupportedError(
        std::format(
            "{} of a DOUBLE value and a BIGINT, HUGEINT, FLOAT or DECIMAL value, or of a "
            "DOUBLE value, a decimal literal and an integer value, is not supported (DuckDB "
            "compares {} in DOUBLE)",
            clause, all),
        op_span);
  }
  return arrow::Status::OK();
}

template <class BindFn>
arrow::Status CheckBetweenTypes(const sql::BetweenExpr& between, const BindFn& bind) {
  const std::array<const sql::Expr*, 3> values = {&*between.operand, &*between.low, &*between.high};
  return CheckCommonType(values, bind, between.op_span, "BETWEEN", "all three");
}

template <class BindFn>
arrow::Status CheckInListTypes(const sql::InExpr& in, const BindFn& bind) {
  std::vector<const sql::Expr*> values{&*in.operand};
  for (const sql::Expr& value : in.list) {
    values.push_back(&value);
  }
  return CheckCommonType(values, bind, in.op_span, "IN", "all of them");
}

}  // namespace

template <class BindFn>
arrow::Result<Typed> Binder::BindBool(const sql::Expr& expr, const BindFn& bind, bool input) {
  const auto* binary = std::get_if<sql::BinaryExpr>(&expr);
  if (binary != nullptr &&
      (binary->op == sql::BinaryOp::kAnd || binary->op == sql::BinaryOp::kOr)) {
    // A chain of one operator is one node: a AND b AND c.
    std::vector<const sql::Expr*> chain;
    std::vector<const sql::Expr*> pending{&expr};
    while (!pending.empty()) {
      const sql::Expr* e = pending.back();
      pending.pop_back();
      const auto* b = std::get_if<sql::BinaryExpr>(e);
      if (b != nullptr && b->op == binary->op) {
        pending.push_back(&*b->right);
        pending.push_back(&*b->left);
      } else {
        chain.push_back(e);
      }
    }
    BoolExpr node{.op = binary->op == sql::BinaryOp::kAnd ? BoolOp::kAnd : BoolOp::kOr, .args = {}};
    for (const sql::Expr* e : chain) {
      ARROW_ASSIGN_OR_RAISE(Typed arg, BindBool(*e, bind, input));
      node.args.push_back(std::move(arg.expr));
    }
    return Leaf(
        Expr{.node = std::move(node), .type = LogicalType::kBoolean, .name = ExprName(expr)});
  }
  if (const auto* in = std::get_if<sql::InExpr>(&expr);
      in != nullptr &&
      (std::ranges::any_of(in->list, [](const sql::Expr& v) { return HoldsSubquery(v); }) ||
       (!input && InListReadsDuplicateGroupValue(expr)))) {
    // An IN list that holds a subquery's value (ADR 0041's SQ1): the OR of its equalities, which
    // is IN exactly in three-valued logic, under a NOT for NOT IN; checked against DuckDB's typing
    // of the list in one type first (CheckInListTypes).
    ARROW_RETURN_NOT_OK(CheckInListTypes(*in, bind));
    BoolExpr any{.op = BoolOp::kOr, .args = {}};
    for (const sql::Expr& value : in->list) {
      const sql::Expr equal(sql::BinaryExpr{.op = sql::BinaryOp::kEq,
                                            .left = sql::Box<sql::Expr>(*in->operand),
                                            .right = sql::Box<sql::Expr>(value),
                                            .op_span = in->op_span,
                                            .span = in->span});
      ARROW_ASSIGN_OR_RAISE(Typed arg, BindBool(equal, bind, input));
      any.args.push_back(std::move(arg.expr));
    }
    ExprPtr list =
        any.args.size() == 1
            ? any.args.front()
            : std::make_shared<const Expr>(Expr{
                  .node = std::move(any), .type = LogicalType::kBoolean, .name = ExprName(expr)});
    if (in->negated) {
      list = std::make_shared<const Expr>(
          Expr{.node = BoolExpr{.op = BoolOp::kNot, .args = {std::move(list)}},
               .type = LogicalType::kBoolean,
               .name = ExprName(expr)});
    }
    return Typed{.expr = std::move(list)};
  }
  if (const auto* s = std::get_if<sql::SubqueryExpr>(&expr);
      s != nullptr && s->kind == sql::SubqueryExpr::Kind::kIn) {
    // IN and NOT IN inside a condition (ADR 0041's SQ7): a null-aware mark join's column, under a
    // NOT for NOT IN, which is exact in three-valued logic.
    ARROW_ASSIGN_OR_RAISE(Typed mark, MarkValue(*s, bind, /*group=*/!input));
    if (!s->negated) {
      return mark;
    }
    return Leaf(Expr{.node = BoolExpr{.op = BoolOp::kNot, .args = {std::move(mark.expr)}},
                     .type = LogicalType::kBoolean,
                     .name = ExprName(expr)});
  }
  if (const auto* between = std::get_if<sql::BetweenExpr>(&expr)) {
    // operand >= low AND operand <= high, under a NOT when negated; named as DuckDB names it.
    ARROW_RETURN_NOT_OK(CheckBetweenTypes(*between, bind));
    BoolExpr both{.op = BoolOp::kAnd, .args = {}};
    const std::optional<LogicalType> folded = BetweenType(*between, bind, options_.trace);
    for (const sql::Expr& comparison : BetweenComparisons(*between)) {
      const WrittenScope written(*this, comparison, WrittenComparison{.folded_type = folded});
      ARROW_ASSIGN_OR_RAISE(Typed arg, BindBool(comparison, bind, input));
      both.args.push_back(std::move(arg.expr));
    }
    if (!between->negated) {
      return Leaf(
          Expr{.node = std::move(both), .type = LogicalType::kBoolean, .name = ExprName(expr)});
    }
    auto inner = std::make_shared<const Expr>(
        Expr{.node = std::move(both), .type = LogicalType::kBoolean, .name = ExprName(expr)});
    return Leaf(Expr{.node = BoolExpr{.op = BoolOp::kNot, .args = {std::move(inner)}},
                     .type = LogicalType::kBoolean,
                     .name = ExprName(expr)});
  }
  if (const auto* distinct = std::get_if<sql::DistinctFromExpr>(&expr)) {
    // With a constant side, the conditions it means (LoweredDistinctFrom), named as written. DuckDB
    // keeps one comparison, whose constants it moves as for = and <> (MoveConstants, `distinct`):
    // so the null test reads the operand they leave, which is NULL exactly where the operand as
    // written is, and computes nothing that comparison does not.
    if (const std::optional<sql::Expr> lowered = LoweredGroupedDistinctFrom(*distinct, input)) {
      const auto* both = std::get_if<sql::BinaryExpr>(&*lowered);
      if (both == nullptr) {
        ARROW_ASSIGN_OR_RAISE(const Typed bound, BindBool(*lowered, bind, input));
        Expr named = *bound.expr;
        named.name = ExprName(expr);
        return Leaf(std::move(named));
      }
      const WrittenScope written(*this, *both->left, WrittenComparison{.distinct = true});
      ARROW_ASSIGN_OR_RAISE(const Typed compared, BindBool(*both->left, bind, input));
      ExprPtr null_test;
      if (const ExprPtr moved = written.moved(); moved != nullptr) {
        const auto& is_null = std::get<sql::IsNullExpr>(*both->right);
        sql::IsNullExpr positive = is_null;
        positive.negated = false;
        null_test = std::make_shared<const Expr>(Expr{
            .node = PredicateExpr{.predicate = Predicate{.kind = Predicate::Kind::kIsNull,
                                                         .column = BoundColumn{.index = 0,
                                                                               .name = moved->name,
                                                                               .type = moved->type},
                                                         .span = is_null.span},
                                  .operands = {moved}},
            .type = LogicalType::kBoolean,
            .name = ExprName(sql::Expr(std::move(positive)))});
        if (is_null.negated) {
          // IS NOT NULL inside an expression is NOT (IS NULL), as below (ADR 0037's NL4).
          null_test = std::make_shared<const Expr>(
              Expr{.node = BoolExpr{.op = BoolOp::kNot, .args = {std::move(null_test)}},
                   .type = LogicalType::kBoolean,
                   .name = ExprName(*both->right)});
        }
      } else {
        ARROW_ASSIGN_OR_RAISE(const Typed bound, BindBool(*both->right, bind, input));
        null_test = bound.expr;
      }
      return Leaf(
          Expr{.node = BoolExpr{.op = both->op == sql::BinaryOp::kAnd ? BoolOp::kAnd : BoolOp::kOr,
                                .args = {compared.expr, std::move(null_test)}},
               .type = LogicalType::kBoolean,
               .name = ExprName(expr)});
    }
  }
  if (const auto* unary = std::get_if<sql::UnaryExpr>(&expr);
      unary != nullptr && unary->op == sql::UnaryOp::kNot) {
    // DuckDB 2.0 rewrites the child comparison before NOT. Preserve that order because
    // equality may fold an out-of-range arithmetic comparison before its negation is applied.
    ARROW_ASSIGN_OR_RAISE(Typed arg, BindBool(*unary->operand, bind, input));
    return Leaf(Expr{.node = BoolExpr{.op = BoolOp::kNot, .args = {std::move(arg.expr)}},
                     .type = LogicalType::kBoolean,
                     .name = ExprName(expr)});
  }
  if (const auto* is_null = std::get_if<sql::IsNullExpr>(&expr);
      is_null != nullptr && is_null->negated) {
    // IS NOT NULL inside an expression is NOT (IS NULL): false for NULL, where the folded
    // kIsNotNull of a filter would be NULL (ADR 0037's NL4).
    sql::IsNullExpr positive = *is_null;
    positive.negated = false;
    ARROW_ASSIGN_OR_RAISE(Typed arg, BindBool(sql::Expr(std::move(positive)), bind, input));
    return Leaf(Expr{.node = BoolExpr{.op = BoolOp::kNot, .args = {std::move(arg.expr)}},
                     .type = LogicalType::kBoolean,
                     .name = ExprName(expr)});
  }
  std::vector<ExprPtr> operands;
  const auto column_of = [&](const Typed& t) {
    operands.push_back(t.expr);
    return BoundColumn{
        .index = Narrow<int>(operands.size() - 1), .name = t.expr->name, .type = t.expr->type};
  };
  ARROW_ASSIGN_OR_RAISE(Predicate predicate,
                        BindConditionWith(expr, input, bind, column_of, /*nested=*/true));
  if (!predicate.column.has_value()) {
    if (operands.empty()) {
      return arrow::Status::Invalid("a condition without an operand");
    }
    // A folded [NOT] LIKE: NULL for a NULL operand, as the comparison it replaces.
    predicate.column =
        BoundColumn{.index = 0, .name = operands[0]->name, .type = operands[0]->type};
  }
  return Leaf(Expr{
      .node = PredicateExpr{.predicate = std::move(predicate), .operands = std::move(operands)},
      .type = LogicalType::kBoolean,
      .name = ExprName(expr)});
}

namespace {

// An integer type or a DECIMAL: the values a union widens exactly (ADR 0036).
bool IsExactNumber(LogicalType type) { return IsInteger(type) || type == LogicalType::kDecimal; }

// The type of a UNION ALL column's values so far, `so_far`, and the next block's, `next` (ADR
// 0036): a left fold in written order over each block's own type (CommonValueType, ADR 0037's NL1),
// so a literal is typed by itself, unlike in CASE. antb1 takes the fold's type where both are
// integers or DECIMALs, whose blocks it casts below the union, and FLOAT is DOUBLE here, its flag
// aside. Every other mix -- VARCHAR, DATE or TIMESTAMP with another type, a DOUBLE with an integer
// or a DECIMAL -- has no exact widening, so no type.
std::optional<LogicalType> UnionAllType(LogicalType so_far, LogicalType next, PlannerTrace* trace) {
  if (so_far != next && !(IsExactNumber(so_far) && IsExactNumber(next))) {
    return std::nullopt;
  }
  return CommonValueType(so_far, next, trace);
}

// Where values are typed together, as the refusals name it: CASE's values, or COALESCE's
// arguments (ADR 0037's NL5), which DuckDB types alike.
struct ValuesContext {
  std::string_view name;   // "CASE"
  std::string_view value;  // "a CASE value"
};
constexpr ValuesContext kCaseValues{.name = "CASE", .value = "a CASE value"};
constexpr ValuesContext kCoalesceValues{.name = "COALESCE", .value = "a COALESCE argument"};

// The type DuckDB gives two CASE values (a string literal takes the other's type elsewhere): the
// fold's (CommonValueType, ADR 0037's NL1) for two numbers. antb1 refuses DATE with TIMESTAMP
// (exit 4) and every other mix, as DuckDB refuses most of them.
arrow::Result<LogicalType> CaseCommon(LogicalType a, LogicalType b, SourceSpan span,
                                      ValuesContext context, PlannerTrace* trace) {
  const auto number = [](LogicalType t) { return IsNumeric(t) || t == LogicalType::kDecimal; };
  // The fold has a type for any two types; only NULL with NULL is none.
  if (const ValueType common = CommonValueType(a, b, trace);
      common.has_value() && (a == b || (number(a) && number(b)))) {
    return *common;
  }
  if ((a == LogicalType::kDate && b == LogicalType::kTimestamp) ||
      (a == LogicalType::kTimestamp && b == LogicalType::kDate)) {
    return UnsupportedError(
        std::format("{} values of types DATE and TIMESTAMP are not supported", context.name), span);
  }
  return BindError(std::format("cannot mix values of type {} and {} in {}", ToString(a),
                               ToString(b), context.name),
                   span);
}

bool IsNullLiteral(const sql::Expr& expr) {
  const auto* lit = std::get_if<sql::Literal>(&expr);
  return lit != nullptr && lit->kind == sql::Literal::Kind::kNull;
}

bool IsStringLiteral(const sql::Expr& expr) {
  const auto* lit = std::get_if<sql::Literal>(&expr);
  return lit != nullptr && lit->kind == sql::Literal::Kind::kString;
}

// An IN subquery's probe as DuckDB types a string literal one, by its set (ADR 0041's SQ7b): a
// DATE's or a TIMESTAMP's, parsed as a comparison parses it; against a number set it is D3's bind
// error, as the comparison's. Any other probe as bound.
arrow::Result<Typed> TypeInProbe(const sql::Expr& operand, Typed probe, LogicalType set) {
  const auto* lit = IsStringLiteral(operand) ? &std::get<sql::Literal>(operand) : nullptr;
  if (lit == nullptr) {
    return probe;
  }
  const auto constant = [&](LogicalType type, Int128 value) {
    return Leaf(Expr{.node = ConstantExpr{.value = Constant{.type = type, .value = value}},
                     .type = type,
                     .name = probe.expr->name});
  };
  if (set == LogicalType::kDate) {
    const auto days = ParseDate(lit->text);
    if (!days.has_value()) {
      return BindError("invalid date '" + Clip(lit->text) + "': expected YYYY-MM-DD", lit->span);
    }
    return constant(LogicalType::kDate, Int128{*days});
  }
  if (set == LogicalType::kTimestamp) {
    const auto micros = ParseTimestamp(lit->text);
    if (!micros.has_value()) {
      return BindError(std::string(kInvalidTimestamp) + " '" + Clip(lit->text) + "': expected " +
                           std::string(kTimestampForm),
                       lit->span);
    }
    return constant(LogicalType::kTimestamp, Int128{*micros});
  }
  if (IsNumeric(set) || set == LogicalType::kDecimal) {
    return BindError(std::format("cannot compare the {} values of an IN subquery with {}; write a "
                                 "number without quotes",
                                 ToString(set), LiteralKind(*lit)),
                     lit->span);
  }
  return probe;
}

// An integer literal as DuckDB's CASE typing sees one (IsIntegerLiteral: -(7) is one), with its
// value and its type by value (INTEGER, BIGINT or HUGEINT); `1 + 1` and `7 + 0` are none.
std::optional<TypedConstant> CaseIntegerLiteral(const sql::Expr& expr) {
  if (!IsIntegerLiteral(expr)) {
    return std::nullopt;
  }
  auto folded = FoldTyped(expr);
  if (!folded.has_value() || !folded->ok()) {
    return std::nullopt;
  }
  return **folded;
}

// DuckDB's type of CASE values of which one is DECIMAL (ADR 0021 rule 10), folded from the ELSE
// value's type as it is (a literal stays one; NULL without an ELSE) through the THEN values in
// written order, so it can depend on their order. An integer literal takes an integer type it fits,
// else the two types' common one, and counts by its own type next to a DECIMAL; a string literal
// takes the type folded so far; next to NULL (a missing ELSE or a THEN NULL) or another literal
// either becomes a plain type (the string VARCHAR, the pair the integer's type). Values of other
// types are combined by CaseCommon, the type folded so far named first in an error, as by DuckDB.
arrow::Result<LogicalType> DecimalCaseType(const std::vector<Typed>& values,
                                           const std::vector<const sql::Expr*>& exprs,
                                           const std::vector<std::size_t>& order, bool first_kept,
                                           ValuesContext context, PlannerTrace* trace) {
  struct Folded {
    enum class Kind : std::uint8_t { kNull, kPlain, kInteger, kString };
    Kind kind = Kind::kNull;
    LogicalType type = LogicalType::kVarchar;  // kPlain, and kInteger's own type
    Int128 value = 0;                          // kInteger
  };
  using enum Folded::Kind;
  Folded folded;
  const sql::Expr* string_literal = nullptr;
  for (const std::size_t i : order) {
    const sql::Expr& expr = *exprs[i];
    const SourceSpan span = expr.span();
    const bool first = &expr == exprs[order.front()];
    if (values[i].expr == nullptr) {
      // THEN NULL (ADR 0037's NL2): it leaves a type as it is, and a literal its own plain type,
      // as the NULL of a missing ELSE does.
      if (folded.kind == kInteger) {
        folded.kind = kPlain;
      } else if (folded.kind == kString) {
        folded = Folded{.kind = kPlain, .type = LogicalType::kVarchar, .value = 0};
      }
      continue;
    }
    if (values[i].stored_as_float) {
      return UnsupportedError(std::format("a FLOAT column as {} is not supported (antb1 reads "
                                          "FLOAT as DOUBLE, divergence D11)",
                                          context.value),
                              span);
    }
    Folded next{.kind = kPlain, .type = values[i].expr->type, .value = 0};
    if (IsStringLiteral(expr)) {
      next.kind = kString;
      if (string_literal == nullptr) {
        string_literal = &expr;
      }
    } else if (const auto literal =
                   IsConstantExpr(*values[i].expr) ? CaseIntegerLiteral(expr) : std::nullopt) {
      next = Folded{.kind = kInteger, .type = literal->type, .value = literal->value};
    }
    if (first && first_kept) {
      folded = next;
      continue;
    }
    if (folded.kind == kNull || (folded.kind != kPlain && next.kind != kPlain)) {
      // Next to NULL or another literal: a plain type, the string VARCHAR, two literals the
      // integer's type (or VARCHAR for two strings).
      LogicalType plain = next.type;
      if (folded.kind == kInteger && next.kind == kInteger) {
        plain = CombineIntegers(folded.type, next.type);
      } else if (folded.kind == kInteger) {
        plain = folded.type;
      } else if (next.kind == kString) {
        plain = LogicalType::kVarchar;
      }
      folded = Folded{.kind = kPlain, .type = plain, .value = 0};
      continue;
    }
    if (next.kind == kString) {
      continue;  // the string takes the folded type (a literal one stays a literal)
    }
    if (folded.kind == kString) {
      folded = next;  // a plain type, which the string takes
      continue;
    }
    // A plain type and a plain type or an integer literal; the literal takes an integer type it
    // fits.
    if (folded.kind == kInteger || next.kind == kInteger) {
      const Int128 value = folded.kind == kInteger ? folded.value : next.value;
      const LogicalType plain = folded.kind == kInteger ? next.type : folded.type;
      const IntegerRange range = IsInteger(plain) ? RangeOf(plain) : IntegerRange{};
      if (IsInteger(plain) && value >= range.min && value <= range.max) {
        folded = Folded{.kind = kPlain, .type = plain, .value = 0};
        continue;
      }
    }
    ARROW_ASSIGN_OR_RAISE(const LogicalType type,
                          CaseCommon(folded.type, next.type, span, context, trace));
    folded = Folded{.kind = kPlain, .type = type, .value = 0};
  }
  if (string_literal != nullptr) {
    // DuckDB casts the string to the number.
    return UnsupportedError(std::format("a string literal as {} next to {} values is not supported",
                                        context.value, ToString(folded.type)),
                            string_literal->span());
  }
  return folded.type;
}

// DuckDB's type of values typed together -- CASE's, folded from the ELSE value through the THEN
// values, or COALESCE's, from the first argument through the rest -- in `order` (DECIMALs), the
// first kept as
// it is (a literal stays one) when `first_kept`, else folded next to NULL. std::nullopt where every
// value is NULL (a null Typed: THEN NULL). With a DECIMAL value (a decimal literal too), DuckDB's
// fold of rule 10 types them (DecimalCaseType), and each value is cast to it on the rows that take
// it; a DOUBLE value makes it DOUBLE, the DECIMALs converted as DuckDB converts them (ADR 0021
// rules 8 and 10). Otherwise DuckDB's type is the values' common type, where an integer literal
// takes the others' integer type when it fits and a string literal any type (DATE: the date it
// spells, which replaces the literal in `values`); antb1 takes the non-literal values first, so
// some orders type differently (divergence D20). A THEN NULL is the identity of the fold
// (CommonValueType, ADR 0037's NL1).
arrow::Result<std::optional<LogicalType>> ValuesType(std::vector<Typed>& values,
                                                     const std::vector<const sql::Expr*>& exprs,
                                                     const std::vector<std::size_t>& order,
                                                     bool first_kept, ValuesContext context,
                                                     PlannerTrace* trace) {
  if (std::ranges::any_of(values, [](const Typed& v) {
        return v.expr != nullptr && v.expr->type == LogicalType::kDecimal;
      })) {
    return DecimalCaseType(values, exprs, order, first_kept, context, trace);
  }
  std::optional<LogicalType> type;
  // In written order (CASE: the THEN values, then the ELSE value).
  for (const bool literals : {false, true}) {
    for (std::size_t i = 0; i < values.size(); ++i) {
      const Typed& v = values[i];
      if (v.expr == nullptr || v.literal != literals || IsStringLiteral(*exprs[i])) {
        continue;
      }
      const SourceSpan span = exprs[i]->span();
      if (v.stored_as_float) {
        return UnsupportedError(std::format("a FLOAT column as {} is not supported (antb1 reads "
                                            "FLOAT as DOUBLE, divergence D11)",
                                            context.value),
                                span);
      }
      if (!type.has_value()) {
        type = v.expr->type;
      } else if (!(v.literal && IsInteger(*type) && Fits(*v.expr, *type))) {
        ARROW_ASSIGN_OR_RAISE(type, CaseCommon(*type, v.expr->type, span, context, trace));
      }
    }
  }
  for (std::size_t i = 0; i < values.size(); ++i) {
    if (!IsStringLiteral(*exprs[i])) {
      continue;
    }
    const auto& lit = std::get<sql::Literal>(*exprs[i]);
    if (!type.has_value()) {
      type = LogicalType::kVarchar;
    }
    if (*type == LogicalType::kDate) {
      const auto days = ParseDate(lit.text);
      if (!days.has_value()) {
        return BindError("invalid date '" + Clip(lit.text) + "': expected YYYY-MM-DD", lit.span);
      }
      values[i] = Leaf(Expr{.node = ConstantExpr{.value = Constant{.type = LogicalType::kDate,
                                                                   .value = Int128{*days}}},
                            .type = LogicalType::kDate,
                            .name = values[i].expr->name});
    } else if (*type == LogicalType::kTimestamp) {
      const auto micros = ParseTimestamp(lit.text);
      if (!micros.has_value()) {
        return BindError(std::string(kInvalidTimestamp) + " '" + Clip(lit.text) + "': expected " +
                             std::string(kTimestampForm),
                         lit.span);
      }
      values[i] = Leaf(Expr{.node = ConstantExpr{.value = Constant{.type = LogicalType::kTimestamp,
                                                                   .value = Int128{*micros}}},
                            .type = LogicalType::kTimestamp,
                            .name = values[i].expr->name});
    } else if (IsNumeric(*type)) {
      // DuckDB casts the string to the number ('1' next to SMALLINT is 1).
      return UnsupportedError(std::format("a string literal as {} next to {} values is not "
                                          "supported",
                                          context.value, ToString(*type)),
                              lit.span);
    } else if (*type != LogicalType::kVarchar) {
      ARROW_RETURN_NOT_OK(CaseCommon(*type, LogicalType::kVarchar, lit.span, context, trace));
    }
  }
  return type;
}

}  // namespace

template <class BindFn>
arrow::Result<Typed> Binder::BindCase(const sql::CaseExpr& c, const BindFn& bind, bool input) {
  CaseExpr node;
  std::vector<Typed> values;
  std::vector<const sql::Expr*> value_exprs;
  for (const sql::CaseBranch& branch : c.branches) {
    Typed when;
    if (c.operand.has_value()) {
      const sql::Expr equal(sql::BinaryExpr{.op = sql::BinaryOp::kEq,
                                            .left = sql::Box<sql::Expr>(**c.operand),
                                            .right = sql::Box<sql::Expr>(*branch.when),
                                            .op_span = branch.when->span(),
                                            .span = branch.when->span()});
      ARROW_ASSIGN_OR_RAISE(when, BindBool(equal, bind, input));
    } else {
      ARROW_ASSIGN_OR_RAISE(when, BindBool(*branch.when, bind, input));
    }
    node.whens.push_back(std::move(when.expr));
    if (IsNullLiteral(*branch.then)) {
      values.emplace_back();  // THEN NULL: no expression, a null value of the CASE (NL2)
    } else {
      ARROW_ASSIGN_OR_RAISE(Typed then, bind(*branch.then));
      values.push_back(std::move(then));
    }
    value_exprs.push_back(&*branch.then);
  }
  if (c.otherwise.has_value()) {
    ARROW_ASSIGN_OR_RAISE(Typed otherwise, bind(**c.otherwise));
    values.push_back(std::move(otherwise));
    value_exprs.push_back(&**c.otherwise);
  }
  // Folded from the ELSE value (NULL without an ELSE) through the THEN values in written order.
  std::vector<std::size_t> order;
  if (c.otherwise.has_value()) {
    order.push_back(values.size() - 1);
  }
  for (std::size_t i = 0; i < c.branches.size(); ++i) {
    order.push_back(i);
  }
  ARROW_ASSIGN_OR_RAISE(
      const std::optional<LogicalType> type,
      ValuesType(values, value_exprs, order, /*first_kept=*/c.otherwise.has_value(), kCaseValues,
                 options_.trace));
  for (std::size_t i = 0; i < c.branches.size(); ++i) {
    node.thens.push_back(std::move(values[i].expr));
  }
  if (c.otherwise.has_value()) {
    node.otherwise = std::move(values.back().expr);
  }
  if (!type.has_value()) {
    // DuckDB's type is NULL, which no column of antb1 holds (ADR 0037's NL1 note).
    return UnsupportedError("a CASE whose values are all NULL is not supported", c.span);
  }
  return Leaf(Expr{.node = std::move(node), .type = *type, .name = CaseName(c)});
}

// COALESCE(a, b, ..., z) (ADR 0037's NL5): the first of its arguments that is not NULL, as
// CASE WHEN a IS NOT NULL THEN a WHEN b IS NOT NULL THEN b ... ELSE z END, each argument computed
// once, for the rows no earlier one answered (a CaseExpr branch without a condition). DuckDB types
// the arguments as CASE's values, folded from the first through the rest in written order
// (ValuesType), and names it COALESCE(a, b).
template <class BindFn>
arrow::Result<Typed> Binder::BindCoalesce(const sql::FunctionCall& call, const BindFn& bind) {
  if (call.args.empty()) {
    return BindError("COALESCE() takes at least 1 argument", call.span);
  }
  std::vector<Typed> values;
  std::vector<const sql::Expr*> exprs;
  std::vector<std::size_t> order;
  std::string name = "COALESCE(";
  for (std::size_t i = 0; i < call.args.size(); ++i) {
    ARROW_ASSIGN_OR_RAISE(Typed value, bind(call.args[i]));
    name += (i == 0 ? "" : ", ") + value.expr->name;
    values.push_back(std::move(value));
    exprs.push_back(&call.args[i]);
    order.push_back(i);
  }
  name += ')';
  ARROW_ASSIGN_OR_RAISE(
      const std::optional<LogicalType> type,
      ValuesType(values, exprs, order, /*first_kept=*/true, kCoalesceValues, options_.trace));
  if (!type.has_value()) {
    return arrow::Status::Invalid("COALESCE without a typed argument");  // no argument is NULL
  }
  // Each argument but the last is a branch without a condition, which takes the rows where the
  // argument is not NULL: computed once, so a nested COALESCE stays one tree of its arguments.
  CaseExpr node;
  for (std::size_t i = 0; i + 1 < values.size(); ++i) {
    node.whens.emplace_back();
    node.thens.push_back(values[i].expr);
  }
  node.otherwise = values.back().expr;
  return Leaf(Expr{.node = std::move(node), .type = *type, .name = std::move(name)});
}

namespace {

// `expr` as a constant of `to` (ADR 0037's CT1) where it is one that `to` holds: an integer
// constant (a literal, negated or in parentheses, or arithmetic of them) in an integer type's
// range, in a DECIMAL(p,s) without leaving its p digits, or in a DOUBLE up to 2^53; a decimal
// literal in a DECIMAL's p digits, rounded half away from zero where the scale shrinks as DuckDB
// casts (CT2), or in an integer type's range rounded the same way (CT3); a string literal as
// VARCHAR or TIMESTAMP. std::nullopt for anything else, which is cast as a value or refused, as is
// a constant DuckDB would fail to convert; and for arithmetic of integer literals that overflows
// its type, which is cast as a value: computed, as DuckDB leaves it unfolded.
std::optional<arrow::Result<Constant>> CastConstant(const sql::Expr& expr, LogicalType to) {
  const auto in_decimal = [&to](Int128 unscaled, int scale) -> std::optional<Constant> {
    const std::optional<Int128> scaled = Rescale(unscaled, scale, to.scale());
    const Int128 limit = PowerOfTen(to.width());
    if (!scaled.has_value() || *scaled >= limit || *scaled <= -limit) {
      return std::nullopt;
    }
    return Constant{.type = to, .value = *scaled};
  };
  const auto in_integer = [&to](Int128 value) -> std::optional<Constant> {
    const IntegerRange range = RangeOf(to);
    if (value < range.min || value > range.max) {
      return std::nullopt;
    }
    return Constant{.type = to, .value = value};
  };
  const auto* lit = std::get_if<sql::Literal>(&expr);
  if (lit != nullptr && lit->kind == sql::Literal::Kind::kString) {
    if (to == LogicalType::kVarchar) {
      return Constant{.type = to, .value = lit->text};
    }
    if (to == LogicalType::kTimestamp) {
      const auto micros = ParseTimestamp(lit->text);
      if (!micros.has_value()) {
        return BindError(std::string(kInvalidTimestamp) + " '" + Clip(lit->text) + "': expected " +
                             std::string(kTimestampForm),
                         lit->span);
      }
      return Constant{.type = to, .value = Int128{*micros}};
    }
    return std::nullopt;
  }
  if (lit != nullptr && lit->kind == sql::Literal::Kind::kDecimal &&
      !IsApproximateNumber(lit->text)) {
    const auto decimal = ParseDecimalLiteral(lit->text, lit->negative);
    if (!decimal.has_value()) {
      return std::nullopt;
    }
    const int scale = decimal->type.scale();
    std::optional<Constant> out;
    if (to == LogicalType::kDecimal) {
      out = in_decimal(decimal->unscaled, scale);
    } else if (IsInteger(to)) {
      // Rounded half away from zero, as DuckDB casts a DECIMAL to an integer (CT3).
      if (const std::optional<Int128> rounded = Rescale(decimal->unscaled, scale, 0)) {
        out = in_integer(*rounded);
      }
    }
    if (!out.has_value()) {
      return std::nullopt;
    }
    return *out;
  }
  std::optional<arrow::Result<TypedConstant>> folded = FoldTyped(expr);
  if (!folded.has_value()) {
    return std::nullopt;
  }
  if (!folded->ok()) {
    // One that overflows stays unfolded, as DuckDB's constant folding leaves it: it is computed,
    // failing on the first row that computes it. A HUGEINT out of antb1's range is refused.
    if (folded->status().IsInvalid()) {
      return std::nullopt;
    }
    return folded->status();
  }
  const Int128 value = (**folded).value;
  std::optional<Constant> out;
  if (IsInteger(to)) {
    out = in_integer(value);
  } else if (to == LogicalType::kDecimal) {
    out = in_decimal(value, 0);
  } else if (to == LogicalType::kDouble) {
    constexpr Int128 kExact = 9007199254740992;  // 2^53: every integer up to it is a DOUBLE
    if (value >= -kExact && value <= kExact) {
      out = Constant{.type = to, .value = static_cast<double>(value)};
    }
  }
  if (!out.has_value()) {
    return std::nullopt;
  }
  return *out;
}

}  // namespace

// CAST(x AS T) (ADR 0037's CT1 and CT2): a constant that T holds is that constant (CastConstant);
// otherwise a cast the executor runs (IsExecutableCast) is its CastExpr: an identity (a FLOAT
// column as DOUBLE drops its FLOAT flag: the value is the DOUBLE antb1 reads), an exact widening,
// an integer or a DECIMAL cast to a DECIMAL, or an integer, a DECIMAL or a DOUBLE cast to an
// integer type, checked and rounded as DuckDB casts. Every other cast is unsupported, as is a
// constant DuckDB would fail to convert.
// Named as DuckDB names a cast.
template <class BindFn>
arrow::Result<Typed> Binder::BindCast(const sql::CastExpr& cast, const BindFn& bind,
                                      bool group_output) {
  auto resolved = CastTargetOf(cast);
  if (!resolved.ok() && options_.trace != nullptr) {
    options_.trace->Decision("binding", "fold_cast", TraceOutcome::kFailed, "invalid_decimal_type");
  }
  ARROW_ASSIGN_OR_RAISE(const std::optional<CastTarget> target, std::move(resolved));
  if (!target.has_value()) {
    if (options_.trace != nullptr) {
      options_.trace->Decision("binding", "fold_cast", TraceOutcome::kRejected,
                               "unsupported_target");
    }
    return UnsupportedError(std::format("CAST to {} is not supported", Clip(TypeText(cast))),
                            cast.type_span);
  }
  const LogicalType to = target->type;
  std::string name = std::format("CAST({} AS {})", ExprName(*cast.operand), target->name);
  // An integer constant expression already of T's type is no cast to DuckDB, whose binder returns
  // the expression itself: its constants stay in the chain around it (RewriteArithmetic) rather
  // than fold into one here. A literal is a cast DuckDB folds.
  const bool own_type = [&cast, to] {
    if (!IsInteger(to) || IsIntegerLiteral(*cast.operand)) {
      return false;
    }
    const auto folded = FoldTyped(*cast.operand);
    return folded.has_value() && folded->ok() && (*folded)->type == to;
  }();
  const bool padded = !own_type && group_output && ReadsDuplicateGroupValue(*cast.operand);
  if (std::optional<arrow::Result<Constant>> constant =
          own_type || padded ? std::nullopt : CastConstant(*cast.operand, to)) {
    if (options_.trace != nullptr) {
      options_.trace->Decision("binding", "fold_cast",
                               constant->ok() ? TraceOutcome::kApplied : TraceOutcome::kFailed,
                               constant->ok() ? "constant" : "invalid_constant",
                               {{"to_type", std::to_underlying(to.id())}});
    }
    ARROW_ASSIGN_OR_RAISE(Constant value, *std::move(constant));
    return Leaf(Expr{.node = ConstantExpr{.value = std::move(value)}, .type = to, .name = name});
  }
  ARROW_ASSIGN_OR_RAISE(const Typed value, bind(*cast.operand));
  const LogicalType from = value.expr->type;
  const auto report = [&](TraceOutcome outcome, std::string_view reason) {
    if (options_.trace != nullptr) {
      options_.trace->Decision("binding", "fold_cast", outcome, reason,
                               {{"from_type", std::to_underlying(from.id())},
                                {"to_type", std::to_underlying(to.id())},
                                {"padded_key", padded}});
    }
  };
  if (value.literal && from == LogicalType::kDouble) {
    report(TraceOutcome::kRejected, "double_literal");
    // A number DuckDB types as DOUBLE (1e3), which antb1 answers as no value of its own.
    return UnsupportedError(std::format("CAST of the number {} to {} is not supported",
                                        ExprName(*cast.operand), ToString(to)),
                            cast.span);
  }
  // An identity too is a CastExpr (IsExactWidening holds of a type and itself): a computed value,
  // so a GROUP BY of it groups by the cast and not by its column, as in DuckDB.
  if (!value.literal && IsExecutableCast(from, to)) {
    report(TraceOutcome::kUnchanged, own_type ? "preserve_arithmetic" : "runtime_evaluation");
    return Leaf(Expr{.node = CastExpr{.operand = value.expr}, .type = to, .name = std::move(name)});
  }
  report(TraceOutcome::kRejected, value.literal ? "literal_operand" : "unsupported_conversion");
  return UnsupportedError(
      std::format("CAST of {} values to {} is not supported", ToString(from), ToString(to)),
      cast.span);
}

namespace {

// A predicate two relations can join on: an equality, or IS NOT DISTINCT FROM, which makes a
// NULL-equal key (ADR 0037's OJ5b). Its two operands must still each read one relation.
bool IsKeyPredicate(const Predicate& predicate) {
  return (predicate.kind == Predicate::Kind::kCompareColumns && predicate.op == CompareOp::kEq) ||
         predicate.kind == Predicate::Kind::kIsNotDistinct;
}

// A conjunct that is no single predicate (OR, NOT): computed as a BOOLEAN column.
bool IsCompound(const sql::Expr& conjunct) {
  const auto* binary = std::get_if<sql::BinaryExpr>(&conjunct);
  const auto* unary = std::get_if<sql::UnaryExpr>(&conjunct);
  // A plain BETWEEN is two conjuncts (its comparisons), a NOT BETWEEN one compound condition.
  const auto* between = std::get_if<sql::BetweenExpr>(&conjunct);
  // IS DISTINCT FROM a value is `x <> c OR x IS NULL` (LoweredDistinctFrom, ADR 0037's OJ5b).
  const auto* distinct = std::get_if<sql::DistinctFromExpr>(&conjunct);
  std::optional<sql::Expr> lowered;
  if (distinct != nullptr) {
    lowered = LoweredDistinctFrom(*distinct);
  }
  const auto* lowered_binary =
      lowered.has_value() ? std::get_if<sql::BinaryExpr>(&*lowered) : nullptr;
  // An IN list that holds a subquery's value is the OR of its equalities (ADR 0041's SQ1).
  const auto* in = std::get_if<sql::InExpr>(&conjunct);
  return (in != nullptr &&
          std::ranges::any_of(in->list, [](const sql::Expr& v) { return HoldsSubquery(v); })) ||
         (binary != nullptr && binary->op == sql::BinaryOp::kOr) ||
         (unary != nullptr && unary->op == sql::UnaryOp::kNot) ||
         (between != nullptr && between->negated) ||
         (lowered_binary != nullptr && lowered_binary->op == sql::BinaryOp::kOr);
}

// An EXISTS's test of its count of at most one row (ADR 0041's decision 5): 1, or 0 when negated.
Predicate CountTest(const Typed& count, bool negated, SourceSpan span) {
  return Predicate{
      .kind = Predicate::Kind::kCompare,
      .column = BoundColumn{.id = std::get<ColumnExpr>(count.expr->node).id,
                            .name = count.expr->name,
                            .type = LogicalType::kBigInt},
      .op = CompareOp::kEq,
      .constant = Constant{.type = LogicalType::kBigInt, .value = Int128{negated ? 0 : 1}},
      .values = {},
      .span = span};
}

Predicate IsTrue(BoundColumn column, SourceSpan span) {
  return Predicate{.kind = Predicate::Kind::kIsTrue,
                   .column = std::move(column),
                   .op = CompareOp::kEq,
                   .constant = {},
                   .values = {},
                   .span = span};
}

}  // namespace

std::vector<std::size_t> Binder::RelationsRead(const sql::Expr& expr) const {
  std::vector<const sql::ColumnRef*> refs;
  CollectRefs(expr, refs);
  std::vector<std::size_t> out;
  for (const sql::ColumnRef* ref : refs) {
    const Lookup lookup = scope_.LookUp(*ref, visible_);
    if (lookup.outcome == Lookup::Outcome::kFound) {
      out.push_back(lookup.where.binding);
    }
  }
  std::ranges::sort(out);
  out.erase(std::ranges::unique(out).begin(), out.end());
  return out;
}

std::vector<std::size_t> Binder::RelationsOf(const Expr& expr) const {
  std::vector<ColumnId> ids;
  CollectColumnIds(expr, ids);
  std::vector<std::size_t> out;
  for (const ColumnId id : ids) {
    if (const std::optional<ColumnLocation> location = scope_.Find(id)) {
      out.push_back(location->binding);
    }
  }
  std::ranges::sort(out);
  out.erase(std::ranges::unique(out).begin(), out.end());
  return out;
}

// One conjunct of WHERE or of an inner ON, classified by the relations it reads (ADR 0022's WHERE
// classification; rule 10 makes a bound ON conjunct a WHERE conjunct). `element` is the span of
// the clause element it was flattened out of, which widens its relation's filter span.
bool Binder::HoldsBinding(std::size_t r, std::size_t binding) const {
  if (r == binding && !relations_[r].unit.has_value()) {
    return true;
  }
  const std::optional<std::size_t> unit = relations_[r].unit;
  if (!unit.has_value()) {
    return false;
  }
  return BlockHolds(units_[*unit].left, binding) || BlockHolds(units_[*unit].right, binding);
}

bool Binder::BlockHolds(std::size_t block, std::size_t binding) const {
  return std::ranges::any_of(blocks_[block].relations,
                             [&](std::size_t r) { return HoldsBinding(r, binding); });
}

// The blocks and outer join units of the FROM list (ADR 0022, "Inner blocks"). The items a comma
// separates start groups; within a group CROSS JOIN and INNER JOIN add relations, and a LEFT JOIN
// or a FULL JOIN makes the group so far its left input and its own item its right input, taking
// their place as one relation of the group. The statement's own block holds every group's
// relations. Only the shape is built here: an ON's keys and residual are classified in BindWhere,
// in FROM order.
void Binder::BuildBlocks() {
  unit_at_.assign(stmt_.from.size(), kNoUnit);
  std::vector<std::size_t> top;    // the relations of the statement's own block
  std::vector<std::size_t> group;  // the relations of the group being read
  for (std::size_t i = 0; i < stmt_.from.size(); ++i) {
    if (stmt_.from[i].connector == sql::Connector::kComma) {
      top.insert(top.end(), group.begin(), group.end());
      group.clear();
    }
    const sql::Connector connector = stmt_.from[i].connector;
    if (connector != sql::Connector::kLeft && connector != sql::Connector::kFull) {
      group.push_back(i);
      continue;
    }
    ANTB1_CHECK(!group.empty());  // the parser gives the first FROM item kFirst
    const std::size_t left = NewBlock(group);
    const std::size_t right = NewBlock({i});
    units_.push_back(
        Unit{.kind = connector == sql::Connector::kFull ? JoinKind::kFull : JoinKind::kLeft,
             .position = i,
             .left = left,
             .right = right,
             .span = stmt_.from[i].connector_span});
    unit_at_[i] = units_.size() - 1;
    relations_.push_back(Relation{.unit = units_.size() - 1});
    if (auto* trace = options_.trace; trace != nullptr && trace->WantsDecisions()) {
      trace->Decision("binding", "outer_blocks", TraceOutcome::kApplied,
                      connector == sql::Connector::kFull ? "full_join" : "left_join",
                      {{"unit", unit_at_[i]},
                       {"position", i},
                       {"relation", relations_.size() - 1},
                       {"left_block", left},
                       {"right_block", right},
                       {"left_inputs", group.size()}});
    }
    group.assign({relations_.size() - 1});
  }
  top.insert(top.end(), group.begin(), group.end());
  blocks_.front().relations = std::move(top);
}

std::size_t Binder::NewBlock(std::vector<std::size_t> relations) {
  blocks_.push_back(JoinBlock{.relations = std::move(relations)});
  return blocks_.size() - 1;
}

std::optional<std::size_t> Binder::PaddedUnitAround(std::size_t item) const {
  // A unit's left input is its join group before it: the items from the last comma on. So it holds
  // `item` when the unit comes later and no comma stands between them.
  for (std::size_t p = item + 1; p < stmt_.from.size(); ++p) {
    if (stmt_.from[p].connector == sql::Connector::kComma) {
      return std::nullopt;
    }
    if (unit_at_[p] != kNoUnit && Traits(units_[unit_at_[p]].kind).pads_left) {
      return unit_at_[p];
    }
  }
  return std::nullopt;
}

std::size_t Binder::DescendTo(std::size_t block, const std::vector<std::size_t>& bindings) const {
  if (bindings.empty()) {
    return block;
  }
  for (;;) {
    const std::vector<std::size_t> locals = LocalsOf(block, bindings);
    if (locals.size() != 1) {
      return block;
    }
    const std::optional<std::size_t> unit =
        relations_[blocks_[block].relations[locals.front()]].unit;
    if (!unit.has_value()) {
      return block;
    }
    // A conjunct over one input of the unit moves into it where the join never pads that input's
    // columns with NULLs, which a WHERE above would test: a LEFT JOIN's left input. One that reads
    // a padded input, or both, stays above the unit. The ON of an inner join before the unit in
    // FROM order is a condition of a join inside its left input, below the unit, so it goes there
    // whatever the unit pads (a FULL JOIN's left input included).
    const Unit& at = units_[*unit];
    const JoinKindTraits traits = Traits(at.kind);
    const auto inside = [&](std::size_t input) {
      return std::ranges::all_of(bindings, [&](std::size_t b) { return BlockHolds(input, b); });
    };
    const bool on_inside_left = on_position_.has_value() && *on_position_ < at.position;
    if ((on_inside_left || !traits.pads_left) && inside(at.left)) {
      block = at.left;
    } else if (!traits.pads_right && inside(at.right)) {
      block = at.right;
    } else {
      return block;
    }
  }
}

std::optional<std::size_t> Binder::LocalOf(std::size_t block, std::size_t binding) const {
  const JoinBlock& b = blocks_[block];
  for (std::size_t i = 0; i < b.relations.size(); ++i) {
    if (HoldsBinding(b.relations[i], binding)) {
      return i;
    }
  }
  return std::nullopt;
}

std::vector<std::size_t> Binder::LocalsOf(std::size_t block,
                                          const std::vector<std::size_t>& bindings) const {
  std::vector<std::size_t> out;
  for (const std::size_t binding : bindings) {
    if (const std::optional<std::size_t> local = LocalOf(block, binding)) {
      out.push_back(*local);
    }
  }
  std::ranges::sort(out);
  out.erase(std::ranges::unique(out).begin(), out.end());
  return out;
}

arrow::Status Binder::BindConjunct(const sql::Expr& conjunct, SourceSpan element) {
  const std::vector<std::size_t> bindings = RelationsRead(conjunct);
  // An inner ON inside a FULL JOIN's left input that reads a FROM item outside that input (a comma
  // sibling before its join group, which rule 10 lets it see) would be classified above the unit.
  if (padded_unit_.has_value() &&
      (bindings.empty() || !std::ranges::all_of(bindings, [&](std::size_t b) {
         return BlockHolds(units_[*padded_unit_].left, b);
       }))) {
    return UnsupportedError(
        std::format("the ON of a join inside a {} JOIN's left input must read that input only, "
                    "and this reads a FROM item outside it",
                    ToString(units_[*padded_unit_].kind)),
        element);
  }
  const std::size_t outer = block_;
  block_ = DescendTo(block_, bindings);
  const arrow::Status status = ClassifyConjunct(conjunct, element, bindings);
  block_ = outer;
  return status;
}

arrow::Status Binder::ClassifyConjunct(const sql::Expr& conjunct, SourceSpan element,
                                       const std::vector<std::size_t>& bindings) {
  const JoinBlock& block = blocks_[block_];
  const std::vector<std::size_t> relations = LocalsOf(block_, bindings);
  if (relations.size() <= 1) {
    // A conjunct of constants alone belongs to the first relation, which every block has.
    const std::size_t local = relations.empty() ? 0 : relations.front();
    return BindOnOneRelation(conjunct, element, block.relations[local]);
  }
  if (IsCompound(conjunct)) {
    return BindAcrossRelations(conjunct, bindings);
  }
  // A plain BETWEEN is its two comparisons, each classified on its own: one may be a key, and one
  // may belong to a deeper block than the two together do.
  std::vector<sql::Expr> comparisons;
  if (const auto* between = std::get_if<sql::BetweenExpr>(&conjunct)) {
    ARROW_RETURN_NOT_OK(
        CheckBetweenTypes(*between, [this](const sql::Expr& e) { return BindInput(e); }));
    for (sql::Expr& comparison : BetweenComparisons(*between)) {
      comparisons.push_back(std::move(comparison));
    }
  }
  if (comparisons.empty()) {
    return BindAcrossRelations(conjunct, bindings);
  }
  const std::optional<LogicalType> folded = BetweenType(
      std::get<sql::BetweenExpr>(conjunct), [this](const sql::Expr& e) { return BindInput(e); },
      options_.trace);
  for (const sql::Expr* part : {&comparisons.front(), &comparisons.back()}) {
    const WrittenScope written(*this, *part, WrittenComparison{.folded_type = folded});
    ARROW_RETURN_NOT_OK(BindConjunct(*part, element));
  }
  return arrow::Status::OK();
}

// The ON of a LEFT or FULL JOIN (ADR 0022's LEFT JOIN rules), conjunct by conjunct and never
// factored: a hoisted conjunct would have to stay inside the ON anyway, and rule 11 must never push
// one that reads the preserved side below the join.
arrow::Status Binder::BindUnitOn(std::size_t u, const sql::FromItem& item) {
  clause_ = Clause::kLeftOn;
  for (const sql::Expr& element : item.on) {
    std::vector<const sql::Expr*> conjuncts;
    Conjuncts(element, conjuncts);
    for (const sql::Expr* conjunct : conjuncts) {
      ARROW_RETURN_NOT_OK(BindUnitConjunct(u, *conjunct, element.span()));
    }
  }
  // A unit without a key is a nested loop (ADR 0040's OJ4c): every right row is a candidate of
  // every left row, and the ON's residuals decide which pairs match; the unmatched rows pad.
  return arrow::Status::OK();
}

// One ON conjunct of an outer join unit: an equality between its two inputs whose sides share an
// exact key type is a key of the unit; one that reads only its right input is pushed into that
// input (rule 11); every other conjunct is a residual of the join, one that reads only the left
// input included, since a left row that fails it is padded and not dropped. A conjunct that reads a
// binding outside the join's two inputs exits 4: rule 10's visibility already hides a later item,
// so what is left is an earlier comma sibling, which DuckDB refuses as well.
arrow::Status Binder::BindUnitConjunct(std::size_t u, const sql::Expr& conjunct,
                                       SourceSpan element) {
  const std::size_t left = units_[u].left;
  const std::size_t right = units_[u].right;
  std::vector<const sql::ColumnRef*> refs;
  CollectRefs(conjunct, refs);
  bool reads_left = false;
  bool reads_right = false;
  for (const sql::ColumnRef* ref : refs) {
    const Lookup lookup = scope_.LookUp(*ref, visible_);
    if (lookup.outcome != Lookup::Outcome::kFound) {
      continue;  // it keeps its usual path and its usual error
    }
    const std::size_t binding = lookup.where.binding;
    if (BlockHolds(left, binding)) {
      reads_left = true;
    } else if (BlockHolds(right, binding)) {
      reads_right = true;
    } else {
      if (auto* trace = options_.trace; trace != nullptr && trace->WantsDecisions()) {
        trace->Decision("binding", "route_outer_on", TraceOutcome::kRejected, "outside_inputs",
                        {{"unit", u}, {"binding", binding}});
      }
      return UnsupportedError(std::format("a {} JOIN's ON must read its own two inputs only, and "
                                          "this reads a FROM item before them",
                                          ToString(units_[u].kind)),
                              ref->span);
    }
  }
  if (reads_right && !reads_left && !Traits(units_[u].kind).pads_left) {
    // Rule 11: it filters the right input alone, below the join, which keeps the same rows where a
    // right row without a match never comes out on its own (no `pads_left`: a LEFT JOIN). It is
    // classified inside that input, which is an inner block of its own, so a right input of several
    // relations routes it to the right one of them.
    const std::size_t outer = block_;
    if (options_.trace != nullptr) {
      options_.trace->Decision("binding", "route_outer_on", TraceOutcome::kApplied, "right_input",
                               {{"unit", u}});
    }
    block_ = right;
    const arrow::Status status = BindConjunct(conjunct, element);
    block_ = outer;
    return status;
  }
  // Bound once with its operands inline (BindBool computes nothing), so it can serve either as a
  // key pair or as a residual.
  ARROW_ASSIGN_OR_RAISE(
      const Typed bound,
      BindBool(conjunct, [this](const sql::Expr& e) { return BindInput(e); }, /*input=*/true));
  const auto* predicate = std::get_if<PredicateExpr>(&bound.expr->node);
  if (predicate != nullptr && IsKeyPredicate(predicate->predicate) &&
      predicate->operands.size() == 2) {
    // Each side must read exactly one relation of one input, and the two sides different inputs.
    // One relation, not one input: a side is computed on that relation's own branch, below the
    // unit's join, which only has the columns of that relation. A side over two relations of one
    // input is no key, exactly as in an inner join's ON, and the conjunct becomes a residual.
    struct Side {
      std::size_t block = 0;     // the input it reads
      std::size_t relation = 0;  // into relations_: the branch its expression is computed on
    };
    const auto side = [&](std::size_t i) -> std::optional<Side> {
      const std::vector<std::size_t> read = RelationsOf(*predicate->operands[i]);
      if (read.empty()) {
        return std::nullopt;
      }
      for (const std::size_t block : {left, right}) {
        if (!std::ranges::all_of(read, [&](std::size_t b) { return BlockHolds(block, b); })) {
          continue;
        }
        const std::vector<std::size_t> locals = LocalsOf(block, read);
        if (locals.size() != 1) {
          return std::nullopt;
        }
        return Side{.block = block, .relation = blocks_[block].relations[locals.front()]};
      }
      return std::nullopt;
    };
    const std::optional<Side> a = side(0);
    const std::optional<Side> b = side(1);
    const std::optional<LogicalType> type =
        a.has_value() && b.has_value() && a->block != b->block
            ? KeyType(predicate->operands[0]->type, predicate->operands[1]->type, options_.trace)
            : std::nullopt;
    if (type.has_value() && IsExactWidening(predicate->operands[0]->type, *type) &&
        IsExactWidening(predicate->operands[1]->type, *type)) {
      // The cast of a side goes on its own relation's branch, below the unit's join and so below
      // the padding: the same value either way. The preserved side's column is minted first, as
      // for an inner join's key.
      const bool first_left = a->block == left;
      const Side& on_left = first_left ? *a : *b;
      const Side& on_right = first_left ? *b : *a;
      BoundColumn key_left =
          JoinKeyColumn(on_left.relation, predicate->operands[first_left ? 0 : 1], *type);
      BoundColumn key_right =
          JoinKeyColumn(on_right.relation, predicate->operands[first_left ? 1 : 0], *type);
      if (options_.trace != nullptr) {
        options_.trace->Decision("binding", "route_outer_on", TraceOutcome::kApplied, "join_key",
                                 {{"unit", u},
                                  {"left_id", std::to_underlying(key_left.id)},
                                  {"right_id", std::to_underlying(key_right.id)}});
      }
      units_[u].keys.push_back(
          JoinKey{.left = std::move(key_left),
                  .right = std::move(key_right),
                  .null_equal = predicate->predicate.kind == Predicate::Kind::kIsNotDistinct});
      units_[u].divisor =
          std::max({units_[u].divisor, KeyDomainOf(*predicate->operands[0]).value_or(0),
                    KeyDomainOf(*predicate->operands[1]).value_or(0)});
      return arrow::Status::OK();
    }
  }
  if (options_.trace != nullptr) {
    options_.trace->Decision(
        "binding", "route_outer_on", TraceOutcome::kApplied, "residual",
        {{"unit", u}, {"reads_left", reads_left}, {"reads_right", reads_right}});
  }
  units_[u].residual.push_back(bound.expr);
  return arrow::Status::OK();
}

// The SQ10 proof uses only ordinary column equalities required by WHERE. A comparison inside
// an OR, NOT, join ON or another block cannot establish equality for every passing row.
std::optional<std::pair<const sql::ColumnRef*, const sql::ColumnRef*>> EqualityColumns(
    const sql::Expr& expr) {
  const auto* equal = std::get_if<sql::BinaryExpr>(&expr);
  if (equal == nullptr || equal->op != sql::BinaryOp::kEq) {
    return std::nullopt;
  }
  const auto* left = std::get_if<sql::ColumnRef>(&*equal->left);
  const auto* right = std::get_if<sql::ColumnRef>(&*equal->right);
  if (left == nullptr || right == nullptr) {
    return std::nullopt;
  }
  return std::pair{left, right};
}

arrow::Status Binder::BindCorrelatedConjunct(const sql::Expr& conjunct) {
  in_correlated_ = true;
  const bool grouped_middle = scope_.outer() != nullptr && scope_.outer()->group_output() &&
                              scope_.outer()->group_output()->equivalent_key;
  if (clause_ == Clause::kWhere &&
      (grouped_middle || (exists_ != nullptr && exists_->middle != nullptr))) {
    if (const auto columns = EqualityColumns(conjunct)) {
      const auto [left, right] = *columns;
      if (scope_.LookUp(*left).outcome == Lookup::Outcome::kFound) {
        middle_key_ref_ = right->span;
      } else if (scope_.LookUp(*right).outcome == Lookup::Outcome::kFound) {
        middle_key_ref_ = left->span;
      }
    }
  }
  Widen(correlated_span_, conjunct.span());
  arrow::Result<Typed> condition =
      BindBool(conjunct, [this](const sql::Expr& e) { return BindInput(e); }, /*input=*/true);
  if (condition.ok()) {
    correlated_filter_.push_back(IsTrue(InputColumn(*condition, /*where=*/true), conjunct.span()));
  }
  middle_key_ref_.reset();
  in_correlated_ = false;  // restored on the error path too, before the status propagates
  return condition.status();
}

arrow::Status Binder::BindOnOneRelation(const sql::Expr& conjunct, SourceSpan element,
                                        std::size_t relation) {
  conjunct_relation_ = relation;
  Widen(relations_[relation].filter_span, element);
  if (IsCompound(conjunct)) {
    ARROW_ASSIGN_OR_RAISE(
        const Typed condition,
        BindBool(conjunct, [this](const sql::Expr& e) { return BindInput(e); }, /*input=*/true));
    if (options_.trace != nullptr) {
      options_.trace->Decision("binding", "route_predicate", TraceOutcome::kApplied,
                               "compound_filter", {{"relation", relation}});
    }
    relations_[relation].input_filter.push_back(
        IsTrue(InputColumn(condition, /*where=*/true), conjunct.span()));
    return arrow::Status::OK();
  }
  // A plain BETWEEN is its two comparisons, each folded and pushed into the scan where it can.
  std::vector<sql::Expr> comparisons;
  if (const auto* between = std::get_if<sql::BetweenExpr>(&conjunct)) {
    ARROW_RETURN_NOT_OK(
        CheckBetweenTypes(*between, [this](const sql::Expr& e) { return BindInput(e); }));
    for (sql::Expr& comparison : BetweenComparisons(*between)) {
      comparisons.push_back(std::move(comparison));
    }
  }
  const std::vector<const sql::Expr*> parts =
      comparisons.empty()
          ? std::vector<const sql::Expr*>{&conjunct}
          : std::vector<const sql::Expr*>{&comparisons.front(), &comparisons.back()};
  const std::optional<LogicalType> folded =
      comparisons.empty()
          ? std::nullopt
          : BetweenType(
                std::get<sql::BetweenExpr>(conjunct),
                [this](const sql::Expr& e) { return BindInput(e); }, options_.trace);
  for (const sql::Expr* part : parts) {
    const WrittenScope written(*this, *part, WrittenComparison{.folded_type = folded});
    ARROW_ASSIGN_OR_RAISE(Predicate predicate, BindCondition(*part, /*having=*/false));
    // A unit has no Scan below it, only its join: its conjuncts filter the unit's rows, padded
    // ones included, so they never claim the scan layer that ADR 0020's pushdown reads.
    const bool on_scan =
        !relations_[relation].unit.has_value() &&
        (!predicate.column.has_value() || scope_.Find(predicate.column->id).has_value()) &&
        (!predicate.other.has_value() || scope_.Find(predicate.other->id).has_value());
    Relation& own = relations_[relation];
    if (options_.trace != nullptr) {
      const std::string_view input = own.unit ? "padded_input" : "computed_filter";
      options_.trace->Decision(
          "binding", "route_predicate", TraceOutcome::kApplied, on_scan ? "scan_filter" : input,
          {{"relation", relation}, {"kind", std::to_underlying(predicate.kind)}});
    }
    (on_scan ? own.scan_filter : own.input_filter).push_back(std::move(predicate));
  }
  return arrow::Status::OK();
}

arrow::Status Binder::BindAcrossRelations(const sql::Expr& conjunct,
                                          const std::vector<std::size_t>& relations) {
  // Bound once, with its operands inline (BindBool computes nothing), so it can serve either as a
  // key pair or as a residual.
  ARROW_ASSIGN_OR_RAISE(
      const Typed bound,
      BindBool(conjunct, [this](const sql::Expr& e) { return BindInput(e); }, /*input=*/true));
  const auto* predicate = std::get_if<PredicateExpr>(&bound.expr->node);
  std::string_view refusal = "not_key_equality";
  if (predicate != nullptr && IsKeyPredicate(predicate->predicate) &&
      predicate->operands.size() == 2) {
    const std::vector<std::size_t> left = RelationsOf(*predicate->operands[0]);
    const std::vector<std::size_t> right = RelationsOf(*predicate->operands[1]);
    const std::optional<LogicalType> type =
        left.size() == 1 && right.size() == 1 && left.front() != right.front()
            ? KeyType(predicate->operands[0]->type, predicate->operands[1]->type, options_.trace)
            : std::nullopt;
    if (type.has_value() && IsExactWidening(predicate->operands[0]->type, *type) &&
        IsExactWidening(predicate->operands[1]->type, *type)) {
      const bool null_equal = predicate->predicate.kind == Predicate::Kind::kIsNotDistinct;
      // A side is computed on the block's relation that holds its binding: the binding's own
      // branch, or, for a binding inside an outer join unit, the unit's, above its join -- where a
      // padded row's side is what the expression makes of its NULLs (COALESCE(z.x, 1) is 1), not
      // the NULL the branch below the padding would leave.
      struct EdgeKey {
        std::size_t relation;
        BoundColumn column;
      };
      const auto side = [&](std::size_t i) {
        const std::size_t binding = i == 0 ? left.front() : right.front();
        const std::size_t local = *LocalOf(block_, binding);
        return EdgeKey{.relation = local,
                       .column = JoinKeyColumn(blocks_[block_].relations[local],
                                               predicate->operands[i], *type)};
      };
      const EdgeKey a = side(0);
      const EdgeKey b = side(1);
      JoinBlock& block = blocks_[block_];
      // One equality spelled in both an ON and WHERE is one key, not two of the same join. The
      // containers are the block's own, so an equality that an outer join unit already keys on is a
      // conjunct of its own block again: it filters the unit's rows, padded ones included. An `=`
      // and an IS NOT DISTINCT FROM of the same pair are the `=` key: it implies the other.
      const auto same = [&](const JoinEdge& edge) {
        return (edge.a_key == a.column.id && edge.b_key == b.column.id) ||
               (edge.a_key == b.column.id && edge.b_key == a.column.id);
      };
      const auto found = std::ranges::find_if(block.edges, same);
      if (options_.trace != nullptr) {
        options_.trace->Decision("binding", "route_predicate", TraceOutcome::kApplied,
                                 found == block.edges.end() ? "join_key" : "merge_join_key",
                                 {{"left_id", std::to_underlying(a.column.id)},
                                  {"right_id", std::to_underlying(b.column.id)},
                                  {"null_equal", null_equal}});
      }
      if (found == block.edges.end()) {
        block.edges.push_back(JoinEdge{.a = a.relation,
                                       .b = b.relation,
                                       .a_domain = KeyDomainOf(*predicate->operands[0]),
                                       .b_domain = KeyDomainOf(*predicate->operands[1]),
                                       .a_key = a.column.id,
                                       .b_key = b.column.id,
                                       .null_equal = null_equal});
        block.key_columns.try_emplace(a.column.id, a.column);
        block.key_columns.try_emplace(b.column.id, b.column);
      } else if (!null_equal) {
        found->null_equal = false;
      }
      return arrow::Status::OK();
    }
    if (options_.trace != nullptr && options_.trace->WantsDecisions()) {
      if (left.size() != 1 || right.size() != 1) {
        refusal = left.empty() || right.empty() ? "constant_side" : "multiple_inputs";
      } else if (left.front() == right.front()) {
        refusal = "same_input";
      } else {
        refusal = type ? "inexact_widening" : "no_key_type";
      }
    }
  }
  if (options_.trace != nullptr && options_.trace->WantsDecisions()) {
    options_.trace->Decision("binding", "join_key", TraceOutcome::kRejected, refusal,
                             {{"join_block", block_}, {"inputs", relations.size()}});
    options_.trace->Decision("binding", "route_predicate", TraceOutcome::kApplied, "residual",
                             {{"inputs", relations.size()}});
  }
  blocks_[block_].residuals.push_back(
      Residual{.relations = LocalsOf(block_, relations), .expr = bound.expr});
  return arrow::Status::OK();
}

// `expr` as `type`, which an exact widening reaches: the expression itself when it is already of
// that type.

// The column of a subquery join's own side of the comparison: a column of the tree below as is,
// anything else computed in the join's own layer, directly below it. It stands in for InputColumn
// and OutputColumn, which would put the expression on one relation's branch or above the
// aggregation -- neither of which a conjunct that reads no relation of this block belongs to.
BoundColumn Binder::SubqueryColumn(SubqueryJoin& join, const Typed& t) {
  if (const auto* column = std::get_if<ColumnExpr>(&t.expr->node)) {
    const std::optional<ColumnLocation> location = scope_.Find(column->id);
    return BoundColumn{
        .id = column->id,
        .name = location.has_value() ? scope_.column(*location).name : t.expr->name,
        .type = t.expr->type,
        .qualifier = location.has_value() ? scope_.Qualifier(location->binding) : std::string()};
  }
  // No deduplication: one side of the comparison is the subquery's own column, which returns above,
  // so a conjunct computes at most one expression here.
  join.exprs.push_back(t.expr);
  join.ids.push_back(ids_.Next());
  return BoundColumn{.id = join.ids.back(), .name = t.expr->name, .type = t.expr->type};
}

bool ExactlyOneRow(const LogicalNode& node);

// A positive LIMIT is redundant when every written key is fixed by the binding.
// In a grouped value slot a static aggregate also produces at most one row.
bool AtMostOneGroupPerBinding(const LogicalNode& node, std::span<const ColumnId> bindings,
                              bool allow_static) {
  if (allow_static && std::holds_alternative<AggregateNode>(node)) {
    return true;
  }
  if (const auto* group = std::get_if<GroupAggregateNode>(&node)) {
    return !group->keys.empty() && std::ranges::all_of(group->keys, [&](const BoundColumn& key) {
      return std::ranges::contains(bindings, key.id);
    });
  }
  if (std::holds_alternative<SortNode>(node)) {
    return AtMostOneGroupPerBinding(*InputsOf(node).front(), bindings, /*allow_static=*/false);
  }
  if (std::holds_alternative<ProjectNode>(node) || std::holds_alternative<ComputeNode>(node) ||
      std::holds_alternative<FilterNode>(node)) {
    return AtMostOneGroupPerBinding(*InputsOf(node).front(), bindings, allow_static);
  }
  return false;
}

// The plan of an EXISTS block without its select list, as DuckDB plans an EXISTS: the Projects
// among the Limits and Sorts at the top of the plan go, so a select item that is no aggregate and
// that nothing else reads is never computed, under a LIMIT too, while the rows stay those the block
// returns (its aggregates stay: divergence D32). Its ORDER BY stays, whose keys DuckDB computes as
// well (a top-N under the EXISTS's LIMIT 1). A Project under a Sort that reads it -- a DISTINCT's,
// whose Sort reads its keys -- stays with everything below it.
LogicalNodePtr WithoutSelectList(const LogicalNodePtr& node, bool under_sort = false) {
  if (const auto* project = std::get_if<ProjectNode>(node.get());
      project != nullptr && !under_sort) {
    return WithoutSelectList(project->input);
  }
  if (std::holds_alternative<SortNode>(*node) || std::holds_alternative<LimitNode>(*node)) {
    return WithInputs(*node,
                      {WithoutSelectList(InputsOf(*node).at(0),
                                         under_sort || std::holds_alternative<SortNode>(*node))});
  }
  return node;
}

std::optional<BoundColumn> Binder::MiddleEqualityKey(ColumnId outer, bool grouped) const {
  auto& cache = grouped ? middle_group_keys_ : middle_keys_;
  if (!cache) {
    ColumnClasses classes;
    std::vector<BoundColumn> local;
    std::vector<ColumnId> enclosing;
    for (const auto* conjunct : Conjuncts(stmt_.where)) {
      const auto columns = EqualityColumns(*conjunct);
      if (!columns) {
        continue;
      }
      // Look ahead without binding expressions or publishing their errors: even an equality
      // written after EXISTS is necessary, and each conjunct still binds in its original order.
      const auto left = Resolve(*columns->first);
      const auto right = Resolve(*columns->second);
      if (!left.ok() || !right.ok() || left->type != right->type ||
          (left->type == LogicalType::kDouble &&
           (scope_.StoredAsFloat(left->id) || scope_.StoredAsFloat(right->id)))) {
        continue;
      }
      classes.Merge(left->id, right->id);
      for (const BoundColumn* column : {&*left, &*right}) {
        if (const auto location = scope_.Find(column->id)) {
          local.push_back(*column);
          local.back().qualifier = scope_.bindings()[location->binding].name();
        } else {
          enclosing.push_back(column->id);
        }
      }
    }
    std::unordered_map<ColumnId, BoundColumn> representatives;
    for (auto& column : local) {
      const ColumnId equivalent = classes.Find(column.id);
      if (grouped) {
        const auto key = KeyOf(column.id);
        if (!key) {
          continue;
        }
        column.id = key_ids_[*key];
      }
      representatives.try_emplace(equivalent, column);
    }
    cache.emplace();
    for (const ColumnId id : enclosing) {
      if (const auto it = representatives.find(classes.Find(id)); it != representatives.end()) {
        cache->try_emplace(id, it->second);
      }
    }
  }
  const auto it = cache->find(outer);
  if (it == cache->end()) {
    return std::nullopt;
  }
  if (!grouped && membership_ != nullptr) {
    membership_->used_middle_key = true;
  }
  return it->second;
}

std::vector<Scope::GroupOutput::Alias> Binder::GroupedSubqueryAliases(SourceSpan subquery,
                                                                      bool& used) {
  std::vector<Scope::GroupOutput::Alias> aliases;
  if (std::ranges::none_of(select_.aliases, [](const auto& alias) { return alias.has_value(); })) {
    return aliases;
  }
  // DuckDB distinguishes an alias named by GROUP BY from one merely selected over a key.
  std::vector<bool> named(select_.aliases.size());
  const auto remember_key = [&](const sql::Expr& key) {
    if (const auto* ref = std::get_if<sql::ColumnRef>(&key);
        ref != nullptr && ref->qualifier.empty()) {
      if (const auto index = FindAlias(select_, ref->name); index.has_value()) {
        named[*index] = true;
      }
    }
  };
  for (const sql::Expr& key : stmt_.group_by) {
    remember_key(key);
  }
  for (const sql::Expr* key : sql::GroupingExprs(stmt_.grouping)) {
    remember_key(*key);
  }
  for (std::size_t i = 0; i < select_.aliases.size(); ++i) {
    const auto& name = select_.aliases[i];
    if (!name.has_value()) {
      continue;
    }
    const SourceSpan item = select_.spans[i];
    Scope::GroupOutput::Alias alias{
        .name = *name,
        .visible = clause_ == Clause::kOrderBy ||
                   (clause_ == Clause::kSelect && item.offset + item.length <= subquery.offset) ||
                   (clause_ == Clause::kHaving && named[i]),
        .in_having = clause_ == Clause::kHaving,
        .used = &used};
    if (alias.visible) {
      const auto [kind, index] = select_.items[i];
      const auto duplicate =
          i < repeated_named_group_keys_.size() ? repeated_named_group_keys_[i] : std::nullopt;
      if (duplicate.has_value()) {
        const auto key = *duplicate;
        alias.key = stmt_.grouping.empty()
                        ? ComputedColumn(DuplicateGroupValue(), having_exprs_, having_ids_)
                        : BoundColumn{.id = key_ids_[key], .name = *name, .type = keys_[key].type};
      } else if (kind == ItemKind::kColumn) {
        const auto& column = select_.columns[index];
        if (const auto key = KeyOfItem(i)) {
          BoundColumn output = column;
          output.id = key_ids_[*key];
          alias.key = std::move(output);
          alias.stored_as_float = scope_.StoredAsFloat(column.id);
        }
      } else if (kind == ItemKind::kExpression && index < select_.expr_columns.size()) {
        const auto& column = select_.expr_columns[index];
        if (std::ranges::contains(key_ids_, column.id)) {
          alias.key = column;
          alias.stored_as_float = select_.output[i].stored_as_float;
        }
      }
    }
    aliases.push_back(std::move(alias));
  }
  return aliases;
}

// A direct enclosing key is constant within one invocation. Removing it can
// leave an independent slice, so make this decision before choosing the join.
LogicalNodePtr WithoutConstantBindingOrder(const LogicalNodePtr& input,
                                           std::span<const ColumnId> bindings) {
  const auto* limit = std::get_if<LimitNode>(input.get());
  if (limit == nullptr) {
    return input;
  }
  const auto* project = std::get_if<ProjectNode>(limit->input.get());
  const auto* sort =
      std::get_if<SortNode>((project == nullptr ? limit->input : project->input).get());
  if (sort == nullptr) {
    return input;
  }
  SortNode local = *sort;
  if (std::erase_if(local.keys, [&](const SortKey& key) {
        return std::ranges::binary_search(bindings, key.column.id);
      }) == 0) {
    return input;
  }
  auto ordered = local.keys.empty() ? local.input : Make(std::move(local));
  if (project != nullptr) {
    ordered = WithInputs(LogicalNode{*project}, {std::move(ordered)});
  }
  return WithInputs(*input, {std::move(ordered)});
}

arrow::Result<Binder::SubqueryBlock> Binder::BindSubqueryBlock(const SubqueryConjunct& form,
                                                               bool having, bool where_exists) {
  // CheckConjuncts accepted this conjunct, and it runs over the same conjuncts: a Binder with no
  // way to bind a sub-block could never have been handed one.
  ANTB1_CHECK(bind_block_ != nullptr);
  // The sub-plan has its own scope, bound against this block's (rule 9), so a name only an
  // enclosing block has is a correlation that exits 4 rather than a missing column -- which is
  // what keeps a correlated subquery an Unsupported failure and not a bind error. An EXISTS
  // block's binder gates a correlated block itself (GateCorrelatedExists).
  const bool middle_where =
      where_exists && clause_ == Clause::kWhere && (exists_ != nullptr || membership_ != nullptr);
  const bool window_operand = PreWindow();
  const bool window_consumer = PostWindow();
  const bool grouped_value = having && shape_ == Shape::kGrouped &&
                             (!window_input_ || window_operand) && aggregate_owner_ == nullptr;
  const SubqueryContext exists{
      .op_span = form.subquery->op_span,
      .membership = !form.exists() && !form.scalar(),
      .refuse_above_aggregation = having && !grouped_value && shape_ != Shape::kGlobal,
      .outside_having = having && clause_ != Clause::kHaving,
      .middle = middle_where ? this : nullptr};
  // An argument subquery sees the aggregate's owning block where the block was referenced.
  std::optional<Scope> argument_scope;
  Scope* parent = &scope_;
  Visibility visible = visible_;
  Scope::SubqueryPlace place = Scope::SubqueryPlace::kOther;
  if (aggregate_owner_ != nullptr) {
    const Scope& owner = *aggregate_owner_->scope;
    argument_scope.emplace(owner.bindings(), owner.outer(), owner.outer_visibility());
    argument_scope->set_cte_frame(owner.cte_frame());
    argument_scope->check_aggregate_argument();
    parent = &*argument_scope;
    visible = aggregate_owner_->visible;
    place = owner.subquery_place();
    if (place == Scope::SubqueryPlace::kOther) {
      place = Scope::SubqueryPlace::kAggregateArgument;
    }
  } else if (aggregate_argument_) {
    place = Scope::SubqueryPlace::kAggregateArgument;
  } else if (WhereClause(clause_)) {
    place = Scope::SubqueryPlace::kCondition;
  } else if (clause_ == Clause::kGroupBy) {
    place = Scope::SubqueryPlace::kGroupBy;
  }
  // An enclosing aggregate can reenter this binder and bind another subquery.
  const auto previous_place = parent->subquery_place();
  const auto previous_group = parent->group_output();
  const auto previous_aliases = parent->filter_aliases();
  parent->set_subquery_place(place);
  parent->set_group_output(std::nullopt);
  if (parent == &scope_ && CheckFilterAliases()) {
    parent->set_filter_aliases({.items = stmt_.items, .before = form.subquery->op_span.offset});
  }
  bool used_group_alias = false;
  std::vector<ColumnId> forwarded_aggregates;
  const auto aliases = grouped_value && !window_operand
                           ? GroupedSubqueryAliases(form.subquery->op_span, used_group_alias)
                           : std::vector<Scope::GroupOutput::Alias>{};
  if (grouped_value) {
    Scope::GroupOutput group{.input = keys_, .output = key_ids_, .aliases = aliases};
    if (form.scalar() && Correlated() && stmt_.grouping.empty()) {
      // The middle WHERE requires the equality on every row entering grouping. Only
      // a grouping key can carry that value to the nested equality above grouping.
      group.equivalent_key = [this](ColumnId id) -> std::optional<BoundColumn> {
        const Clause previous = std::exchange(clause_, Clause::kWhere);
        auto value = MiddleEqualityKey(id, /*grouped=*/true);
        clause_ = previous;
        return value;
      };
    }
    parent->set_group_output(std::move(group));
  } else if (having && shape_ == Shape::kGlobal && aggregate_owner_ == nullptr) {
    // The global aggregate has no group keys. Keep its input names visible so that
    // a bare reference gets a grouping error while an aggregate can still find its owner.
    parent->set_group_output(Scope::GroupOutput{.forwarded_aggregates = &forwarded_aggregates});
  }
  auto inner =
      (*bind_block_)(*form.subquery->query, parent, visible, !form.scalar() ? &exists : nullptr);
  parent->set_group_output(previous_group);
  parent->set_filter_aliases(previous_aliases);
  parent->set_subquery_place(previous_place);
  if (auto* trace = options_.trace;
      !inner.ok() && trace != nullptr && trace->WantsDecision("subquery_shape")) {
    trace->Decision("binding", "subquery_shape", TraceOutcome::kFailed, "block_refused",
                    {{"scalar", form.scalar()}, {"exists", form.exists()}, {"group", having}});
  }
  ARROW_ASSIGN_OR_RAISE(BoundBlock bound, std::move(inner));
  // A subquery whose plan reads ids its own nodes do not define is correlated, and becomes a
  // dependent join over the block's plan at this point, which defines them (ADR 0023). An
  // uncorrelated one keeps ADR 0022's direct join, so an IN subquery with GROUP BY or HAVING stays
  // allowed. The binder plants an EXISTS as a top-level conjunct of WHERE or an inner ON, a semi
  // or anti join, and as a mark wherever a value stands (ADR 0041's SQ8a), and a scalar subquery
  // as a value in any expression of a condition there (SQ5a), of a select item, an ORDER BY item, a
  // GROUP BY key or an aggregate's argument (SQ5b). Correlations above grouping read the
  // grouping output ids (SQ13). The unnesting pass then rewrites them or rejects the query.
  std::vector<ColumnId> free = FreeVariables(*bound.plan.root);
  if (!free.empty()) {
    auto root = WithoutConstantBindingOrder(bound.plan.root, free);
    if (root != bound.plan.root) {
      if (auto* trace = options_.trace;
          trace != nullptr && trace->WantsDecision("subquery_shape")) {
        trace->Decision("binding", "subquery_shape", TraceOutcome::kApplied, "constant_order",
                        {{"node_id", trace->NodeId(bound.plan.root)}, {"bindings", free.size()}});
      }
      free = FreeVariables(*root);
      bound.plan.root = std::move(root);
    }
  }
  const bool correlated = !free.empty();
  const auto shape = [&](std::string_view reason, TraceOutcome outcome = TraceOutcome::kApplied) {
    if (auto* trace = options_.trace; trace != nullptr && trace->WantsDecision("subquery_shape")) {
      trace->Decision("binding", "subquery_shape", outcome, reason,
                      {{"node_id", trace->NodeId(bound.plan.root)},
                       {"scalar", form.scalar()},
                       {"exists", form.exists()},
                       {"group", having},
                       {"columns", bound.columns.size()},
                       {"global", bound.global_aggregate},
                       {"bindings", free.size()},
                       {"dependent", correlated}});
    }
  };
  if (auto* trace = options_.trace;
      correlated && trace != nullptr && trace->WantsDecision("subquery_binding")) {
    const auto node_id = trace->NodeId(bound.plan.root);
    for (const ColumnId id : free) {
      trace->Decision("binding", "subquery_binding", TraceOutcome::kApplied, "free_variable",
                      {{"node_id", node_id}, {"column_id", std::to_underlying(id)}});
    }
  }
  if ((correlated || direct_filter_safety_) && NeedsFilterSafetyProof()) {
    filter_reads_correlated_value_ |= correlated;
    const auto* limit = std::get_if<LimitNode>(bound.plan.root.get());
    const bool cardinality_check =
        form.scalar() && !bound.global_aggregate &&
        (limit == nullptr || limit->limit.value_or(2) > 1) &&
        !AtMostOneGroupPerBinding(*bound.plan.root, free, /*allow_static=*/true);
    if (cardinality_check || !SafeForEnclosingMembershipMark(bound.plan.root) ||
        !SafeColumnSources(scope_, free)) {
      shape(cardinality_check ? "filter_cardinality" : "unsafe_filter", TraceOutcome::kRejected);
      failing_filter_ = form.subquery->op_span;
    }
  }
  const bool reads_only_aggregates =
      shape_ == Shape::kGlobal && std::ranges::all_of(free, [&](ColumnId id) {
        return forwarded_aggregate_ids_.contains(id) ||
               std::ranges::contains(forwarded_aggregates, id);
      });
  if (correlated && (window_operand || window_consumer)) {
    bool floating_binding = false;
    for (const ColumnId id : free) {
      const auto type = WindowBindingType(id);
      if (!type) {
        shape("outside_window", TraceOutcome::kRejected);
        return UnsupportedError(
            "W11g/SQ17: a window subquery cannot read a binding outside its window block",
            form.subquery->op_span);
      }
      floating_binding |= *type == LogicalType::kDouble;
    }
    // DuckDB can group signed zeros together while a raw probe distinguishes
    // their signs. This applies to nested correlations too.
    if (floating_binding || HasFloatingCorrelation(*bound.plan.root)) {
      shape("floating_window_binding", TraceOutcome::kRejected);
      return UnsupportedError("W11g/SQ17: a window subquery requires non-floating bindings",
                              form.subquery->op_span);
    }
    // A residual may evaluate a checked operand on a candidate pair that ordinary equality
    // would reject on a NULL binding. A projection, aggregate, or nested scalar on the build
    // may also be checked before the outer binding restricts its input.
    if (HasCheckedWindowSubqueryEvaluation(*bound.plan.root)) {
      shape("checked_window_expression", TraceOutcome::kRejected);
      return UnsupportedError(
          "W11g/SQ17: a correlated window subquery with a potentially failing computation is not "
          "supported",
          form.subquery->op_span);
    }
  }
  const sql::SelectStatement& query = *form.subquery->query;
  if (form.exists()) {
    // The scope gate sees expressions of the current block. An admitted projected input can
    // supply the free variables from below its FROM item, so check the bound plan as well.
    if (correlated && having && !grouped_value && !reads_only_aggregates) {
      shape("exists_above_aggregate", TraceOutcome::kRejected);
      return UnsupportedError(
          exists.outside_having
              ? "a correlated EXISTS over a query block's aggregates is not supported"
              : "EXISTS in HAVING is not supported",
          exists.op_span);
    }
    // Before the column-count rule below: an EXISTS block's select list is dropped, so it may have
    // no columns at all.
    if (correlated) {
      shape("dependent_exists");
      return SubqueryBlock{.right = bound.plan.root,
                           .column = {},
                           .type = LogicalType::kBigInt,
                           .correlated = true,
                           .used_middle_key = exists.used_middle_key,
                           .free = std::move(free),
                           .used_group_alias = used_group_alias};
    }
    // An uncorrelated EXISTS is DuckDB's own plan (ADR 0041's decision 5): COUNT(*) over LIMIT 1 of
    // the block, a one-row value, without the block's select list (WithoutSelectList).
    shape("exists_count_limit");
    LogicalNodePtr input = WithoutSelectList(bound.plan.root);
    const ColumnId count = ids_.Next();
    LogicalNodePtr right = Make(AggregateNode{
        .input = Make(LimitNode{
            .input = std::move(input), .limit = 1, .offset = 0, .span = form.subquery->span}),
        .aggregates = {AggregateCall{.kind = AggKind::kCountStar,
                                     .arg = std::nullopt,
                                     .type = LogicalType::kBigInt,
                                     .id = count,
                                     .span = form.subquery->op_span}},
        .span = form.subquery->span});
    return SubqueryBlock{.right = std::move(right),
                         .column = BindingColumn{.name = "count_star()",
                                                 .id = count,
                                                 .type = LogicalType::kBigInt,
                                                 .unsupported_type = {},
                                                 .stored_as_float = false},
                         .type = LogicalType::kBigInt,
                         .correlated = false,
                         .free = {},
                         .used_group_alias = used_group_alias};
  }
  // The column count first, whatever the shape: a subquery of two columns is DuckDB's bind error.
  if (bound.columns.size() != 1) {
    shape("column_count", TraceOutcome::kRejected);
    return BindError(
        form.scalar() && form.other == nullptr
            ? std::format("a scalar subquery must have one column, not {}", bound.columns.size())
            : std::format("a subquery of {} must have one column, not {}",
                          form.scalar() ? "a comparison" : "IN", bound.columns.size()),
        form.subquery->op_span);
  }
  BindingColumn column = bound.columns.front();
  if (!column.type.has_value()) {
    shape("unsupported_column", TraceOutcome::kRejected);
    // Defensive: a block that selects a column of an unsupported type fails while that block is
    // bound, so this is a message no input reaches today rather than an invariant worth aborting
    // on.
    return Reject(Rejection{.span = form.subquery->op_span,
                            .message = std::format("column '{}' of the subquery has the "
                                                   "unsupported type {}",
                                                   column.name, column.unsupported_type)});
  }
  const LogicalType type = *column.type;
  if (correlated && form.scalar() && (query.limit.has_value() || query.offset.has_value())) {
    const auto* limit = std::get_if<LimitNode>(bound.plan.root.get());
    if (limit != nullptr && limit->limit > 0 && limit->offset == 0 &&
        AtMostOneGroupPerBinding(*limit->input, free, /*allow_static=*/grouped_value)) {
      shape("redundant_limit");
      bound.plan.root = limit->input;
    }
  }
  if (correlated && having && !grouped_value && !reads_only_aggregates) {
    shape("binding_above_aggregate", TraceOutcome::kRejected);
    // Outside the grouped binding path, a dependent join above the aggregation would
    // read ids the aggregation does not emit. Refuse before ResolvePositions sees them.
    return Reject(Rejection{.span = form.subquery->op_span,
                            .message = clause_ == Clause::kHaving
                                           ? "a correlated subquery in HAVING is not supported"
                                           : "a correlated subquery over a query block's "
                                             "aggregates is not supported"});
  }
  LogicalNodePtr right = bound.plan.root;
  if (form.scalar() && !correlated && !ExactlyOneRow(*right)) {
    shape("single_value_check");
    // An uncorrelated scalar subquery of any shape is its single value (ADR 0041's decision 4):
    // NULL over no row, the row's over one, DuckDB's error over more. A plan that is exactly one
    // row, an aggregate over every row, needs none, so every scalar subquery answered before keeps
    // its plan.
    const ColumnId value = ids_.Next();
    right = Make(
        AggregateNode{.input = std::move(right),
                      .aggregates = {AggregateCall{
                          .kind = AggKind::kSingleValue,
                          .arg = BoundColumn{.id = column.id, .name = column.name, .type = type},
                          .type = type,
                          .id = value,
                          .span = form.subquery->op_span}},
                      .span = form.subquery->span});
    column.id = value;
  } else if (!form.scalar()) {
    shape(correlated ? "dependent_membership" : "direct_membership");
  } else if (correlated) {
    shape(bound.global_aggregate ? "dependent_aggregate" : "dependent_single");
  } else {
    shape("one_row_proved");
  }
  return SubqueryBlock{.right = std::move(right),
                       .column = std::move(column),
                       .scalar_kind = correlated && form.scalar() && !bound.global_aggregate
                                          ? JoinKind::kSingle
                                          : JoinKind::kOneRow,
                       .type = type,
                       .correlated = correlated,
                       .used_middle_key = exists.used_middle_key,
                       .free = std::move(free),
                       .used_group_alias = used_group_alias};
}

template <class BindFn>
arrow::Status Binder::BindSubqueryConjunct(const sql::Expr& conjunct, const SubqueryConjunct& form,
                                           bool having, const BindFn& bind) {
  ARROW_ASSIGN_OR_RAISE(SubqueryBlock block, BindSubqueryBlock(form, having));
  return JoinSubquery(conjunct, form, having, bind, std::move(block));
}

arrow::Status Binder::CheckMembershipProbe(const ExprPtr& expr, SourceSpan span,
                                           std::string_view message, bool use_group_bounds) {
  if (CanEvaluateOnUnmatchedRow(*expr, nullptr)) {
    return arrow::Status::OK();
  }
  if (use_group_bounds && shape_ == Shape::kGrouped) {
    grouped_membership_probes_.push_back(
        {.expr = expr, .span = span, .message = std::string(message)});
    return arrow::Status::OK();
  }
  return UnsupportedError(std::string(message), span);
}

template <class BindFn>
arrow::Status Binder::JoinSubquery(const sql::Expr& conjunct, const SubqueryConjunct& form,
                                   bool having, const BindFn& bind, SubqueryBlock block) {
  const auto choose = [&](JoinKind kind, std::string_view reason, ColumnId mark = kNoColumnId) {
    if (auto* trace = options_.trace; trace != nullptr && trace->WantsDecisions()) {
      trace->Decision("binding", "subquery_kind", TraceOutcome::kApplied, reason,
                      {{"kind", std::to_underlying(kind)},
                       {"dependent", block.correlated},
                       {"negated", form.negated},
                       {"group", having},
                       {"mark", std::to_underlying(mark)}});
    }
  };
  // Surface references do not include the set's correlations. Every dependent join needs
  // the same placement check, including membership with a local probe and an outer set.
  if (block.correlated && padded_unit_.has_value()) {
    ARROW_RETURN_NOT_OK(AdmitCorrelatedValue(*form.subquery));
  }
  if (form.exists()) {
    if (block.correlated) {
      const auto kind = form.negated ? JoinKind::kAnti : JoinKind::kSemi;
      choose(kind, form.negated ? "not_exists" : "exists");
      RowSlot().emplace_back(SubqueryJoin{.kind = kind,
                                          .dependent = true,
                                          .used_middle_key = block.used_middle_key,
                                          .right = std::move(block.right),
                                          .left_key = {},
                                          .right_key = {},
                                          .exprs = {},
                                          .ids = {},
                                          .filter = {},
                                          .span = form.subquery->op_span,
                                          .mark = kNoColumnId});
      return arrow::Status::OK();
    }
    // The count of at most one row, compared with 1 for EXISTS and with 0 for NOT EXISTS above
    // the one-row join that appends it (ADR 0041's decision 5).
    Predicate test{
        .kind = Predicate::Kind::kCompare,
        .column =
            BoundColumn{
                .id = block.column.id, .name = block.column.name, .type = LogicalType::kBigInt},
        .op = CompareOp::kEq,
        .constant = Constant{.type = LogicalType::kBigInt, .value = Int128{form.negated ? 0 : 1}},
        .span = form.subquery->span};
    SubqueryJoin join{.kind = JoinKind::kOneRow,
                      .dependent = false,
                      .right = std::move(block.right),
                      .left_key = {},
                      .right_key = {},
                      .exprs = {},
                      .ids = {},
                      .filter = {},
                      .span = form.subquery->op_span,
                      .mark = kNoColumnId};
    join.filter.push_back(std::move(test));
    choose(join.kind, "exists_count_filter");
    (having ? group_slot_ : RowSlot()).emplace_back(std::move(join));
    return arrow::Status::OK();
  }
  const BindingColumn& column = block.column;
  SubqueryJoin join{.kind = block.scalar_kind,
                    .dependent = block.correlated,
                    .guard_membership = block.used_middle_key,
                    .right = std::move(block.right),
                    .left_key = {},
                    .right_key = {},
                    .exprs = {},
                    .ids = {},
                    .filter = {},
                    .span = form.subquery->op_span,
                    .mark = kNoColumnId};
  if (form.scalar()) {
    // The block returns exactly one row -- an ungrouped aggregate, or the single value over any
    // other plan -- so the join appends its column to every row and the comparison above it is
    // the conjunct itself, with that column standing for the subquery. Every rule of a comparison
    // then applies unchanged: the DECIMAL and DATE pairs it admits, its folding of a literal side,
    // and its refusal of a FLOAT column (divergence D11), which the sub-plan's column carries
    // across the block boundary.
    // The conjunct's own subquery reads the join's column; any other on the other side, which a
    // condition that takes values admits (ADR 0041's SQ1), is a value bound through `bind`, its
    // join planted in the slot before this one. Matching by structure (SameSubquery) rather than
    // by address matters because BindConditionWith does not promise to hand back the same nodes:
    // folding a constant integer side copies the whole comparison, and sql::Box deep-copies its
    // pointee, so the subquery arrives at a new address.
    const auto bind_side = [&](const sql::Expr& e) -> arrow::Result<Typed> {
      if (const sql::SubqueryExpr* own = AsScalarSubquery(e);
          own != nullptr && SameSubquery(*own, *form.subquery)) {
        return ColumnLeaf(column.id, block.type, column.name, column.stored_as_float);
      }
      return bind(e);
    };
    const auto column_of = [&](const Typed& t) { return SubqueryColumn(join, t); };
    ARROW_ASSIGN_OR_RAISE(Predicate predicate,
                          BindConditionWith(conjunct, /*input=*/!having, bind_side, column_of,
                                            /*nested=*/false));
    join.filter.push_back(std::move(predicate));
    choose(join.kind, "scalar_comparison");
    if (block.correlated) {
      // Decision 10 for a correlated value too (ADR 0041's SQ5): a later occurrence in this slot
      // with the same binding reads this join's column rather than planting a join of its own.
      values_.push_back(BoundValue{
          .block = std::optional(RowBlock()),
          .written = *form.subquery,
          .value = ColumnLeaf(column.id, block.type, column.name, column.stored_as_float),
          .probe = nullptr,
          .right = join.right.get(),
          .deferred = false,
          .free = block.free,
          .on_position = on_position_});
    }
    (having ? group_slot_ : RowSlot()).emplace_back(std::move(join));
    return arrow::Status::OK();
  }
  ARROW_ASSIGN_OR_RAISE(const Typed bound, bind(*form.other));
  ARROW_ASSIGN_OR_RAISE(const Typed probe, TypeInProbe(*form.other, bound, block.type));
  ARROW_ASSIGN_OR_RAISE(const LogicalType type, InKeyType(probe, block.type, *form.subquery));
  join.kind = JoinKind::kSemi;
  if (form.negated) {
    join.kind = block.correlated ? JoinKind::kAnti : JoinKind::kNullAwareAnti;
  }
  if (block.correlated && having) {
    ARROW_RETURN_NOT_OK(CheckMembershipProbe(probe.expr, form.subquery->op_span,
                                             "a correlated grouped membership predicate with a "
                                             "potentially failing probe is not supported",
                                             /*use_group_bounds=*/true));
    // A semi join can skip the entire aggregation if the set is empty. Keep a mark
    // and its filter unless assembly can prove the inputs are safe to skip and the
    // mark has no other consumer.
    const auto known = std::ranges::find_if(values_, [&](const BoundValue& value) {
      return value.MatchesMembership(*form.subquery, *bound.expr, std::nullopt,
                                     ValueStage::kQueryBlock) &&
             value.free == block.free;
    });
    SlotFilter filter{.exprs = {}, .ids = {}, .filter = {}, .span = conjunct.span()};
    Typed mark;
    if (known != values_.end()) {
      if (block.used_group_alias) {
        known->alias_clause = clause_;
      }
      known->bound_in_having = true;
      TakeFromTail(*known, /*group=*/true);
      mark = known->value;
      choose(JoinKind::kNullAwareMark, "reuse_group_mark");
      TraceValueReuse(*known, "group_mark");
    } else {
      InKeys(join, probe, block, type, form.subquery->span);
      filter.join_replacement = SlotFilter::JoinReplacement{.mark = ids_.Next(), .kind = join.kind};
      join.kind = JoinKind::kNullAwareMark;
      join.mark = filter.join_replacement->mark;
      choose(join.kind, "group_mark_filter", join.mark);
      mark = ColumnLeaf(join.mark, LogicalType::kBoolean, ExprName(conjunct),
                        /*stored_as_float=*/false);
      values_.push_back(
          BoundValue{.block = std::nullopt,
                     .written = *form.subquery,
                     .value = mark,
                     .probe = bound.expr,
                     .right = join.right.get(),
                     .free = std::move(block.free),
                     .on_position = on_position_,
                     .bound_in_having = true,
                     .alias_clause = block.used_group_alias ? std::optional(clause_) : std::nullopt,
                     .replaceable_membership_mark = join.mark});
      group_slot_.emplace_back(std::move(join));
    }
    if (form.negated) {
      mark = Leaf(Expr{.node = BoolExpr{.op = BoolOp::kNot, .args = {std::move(mark.expr)}},
                       .type = LogicalType::kBoolean,
                       .name = ExprName(conjunct)});
    }
    filter.filter.push_back(
        IsTrue(ComputedColumn(mark, filter.exprs, filter.ids), form.subquery->span));
    group_slot_.emplace_back(std::move(filter));
    return arrow::Status::OK();
  }
  InKeys(join, probe, block, type, form.subquery->span);
  choose(join.kind, form.negated ? "not_in" : "in");
  (having ? group_slot_ : RowSlot()).emplace_back(std::move(join));
  return arrow::Status::OK();
}

// One key type for both sides of an IN subquery, as a cross-relation equality needs (ADR 0022): a
// DOUBLE has none by decision, and so has a pair no exact widening reaches from. Its semi, anti
// and mark joins type their keys alike.
arrow::Result<LogicalType> Binder::InKeyType(const Typed& probe, LogicalType set,
                                             const sql::SubqueryExpr& s) const {
  // DuckDB's bind error (ADR 0041's decision 23): a VARCHAR against a value of another family, and
  // a DATE or a TIMESTAMP against a number. A DATE against a TIMESTAMP, which DuckDB answers, stays
  // a refusal below.
  const auto family = [](LogicalType t) {
    if (t == LogicalType::kVarchar || t == LogicalType::kDate || t == LogicalType::kTimestamp) {
      return t.id();
    }
    return LogicalType::kDouble;  // every number
  };
  const LogicalType::Id probe_family = family(probe.expr->type);
  const LogicalType::Id set_family = family(set);
  const auto is = [&](LogicalType::Id id) { return probe_family == id || set_family == id; };
  const bool temporal_pair = is(LogicalType::kDate) && is(LogicalType::kTimestamp);
  if (probe_family != set_family && !temporal_pair) {
    if (auto* trace = options_.trace; trace != nullptr && trace->WantsDecisions()) {
      trace->Decision("binding", "join_key", TraceOutcome::kRejected, "incompatible_in_types",
                      {{"left_type", std::to_underlying(probe.expr->type.id())},
                       {"right_type", std::to_underlying(set.id())}});
    }
    return BindError(std::format("cannot compare values of type {} and {} in IN (subquery) (write "
                                 "an explicit CAST)",
                                 ToString(probe.expr->type), ToString(set)),
                     s.op_span);
  }
  const std::optional<LogicalType> type = KeyType(probe.expr->type, set, options_.trace);
  if (type.has_value() && IsExactWidening(probe.expr->type, *type) && IsExactWidening(set, *type)) {
    return *type;
  }
  const bool dbl = probe.expr->type == LogicalType::kDouble || set == LogicalType::kDouble;
  return Reject(Rejection{
      .span = s.op_span,
      .message = dbl ? std::string("IN (subquery) over a DOUBLE is not supported (no DOUBLE "
                                   "join keys yet)")
                     : std::format("IN (subquery) of {} and {} is not supported (no type holds "
                                   "both as a join key)",
                                   ToString(probe.expr->type), ToString(set))});
}

// An IN subquery join's keys of `type`: the probe's on the left, and on the right that of the set,
// whose plan `join.right` already holds.
void Binder::InKeys(SubqueryJoin& join, const Typed& probe, const SubqueryBlock& block,
                    LogicalType type, SourceSpan span) {
  // The probe's key: itself when it is already a column of the key's type, else its widening,
  // computed in the join's own layer, directly below it.
  if (const auto* probe_column =
          probe.expr->type == type ? std::get_if<ColumnExpr>(&probe.expr->node) : nullptr;
      probe_column != nullptr) {
    join.left_key = BoundColumn{.id = probe_column->id, .name = probe.expr->name, .type = type};
  } else {
    join.exprs.push_back(WidenTo(probe.expr, type));
    join.ids.push_back(ids_.Next());
    join.left_key =
        BoundColumn{.id = join.ids.back(), .name = join.exprs.back()->name, .type = type};
  }
  // The set's key: its column, widened above the sub-plan's root when the key type is wider.
  if (block.type == type) {
    join.right_key = BoundColumn{.id = block.column.id, .name = block.column.name, .type = type};
  } else {
    const ExprPtr widened =
        WidenTo(std::make_shared<const Expr>(Expr{.node = ColumnExpr{.id = block.column.id},
                                                  .type = block.type,
                                                  .name = block.column.name}),
                type);
    const ColumnId id = ids_.Next();
    join.right = Make(
        ComputeNode{.input = std::move(join.right), .exprs = {widened}, .ids = {id}, .span = span});
    join.right_key = BoundColumn{.id = id, .name = widened->name, .type = type};
  }
}

// One subquery conjunct's join over `node`.
LogicalNodePtr SubqueryJoinNode(
    LogicalNodePtr node, SubqueryJoin& join, const BindOptions& options,
    DependentJoinNode::MiddleKey middle_key = DependentJoinNode::MiddleKey::kNone) {
  if (!join.exprs.empty()) {
    node = Make(ComputeNode{.input = std::move(node),
                            .exprs = std::move(join.exprs),
                            .ids = std::move(join.ids),
                            .span = join.span});
  }
  // A one-row join is keyless: its build holds the single row of an ungrouped aggregate, which it
  // appends to every row of its probe (ADR 0022's E2a note). The keys are a named local rather
  // than a temporary in the initializer, which GCC's -Wdangling-pointer reads as one that may
  // outlive the statement.
  std::vector<JoinKey> keys;
  if (!join.dependent && !Traits(join.kind).one_row) {
    keys.push_back(JoinKey{.left = join.left_key, .right = join.right_key});
  }
  if (join.dependent) {
    node = Make(DependentJoinNode{
        .kind = join.kind,
        .left = std::move(node),
        .right = std::move(join.right),
        .mark = join.mark,  // the output id of a correlated EXISTS or membership mark
        .membership = join.left_key.id != kNoColumnId
                          ? std::optional(JoinKey{.left = join.left_key, .right = join.right_key})
                          : std::nullopt,
        .middle_key = middle_key,
        .guard_membership = join.guard_membership,
        .span = join.span});
    if (auto* trace = options.trace; trace != nullptr && trace->WantsDecision("subquery_build")) {
      trace->Decision("binding", "subquery_build", TraceOutcome::kSkipped, "dependent",
                      {{"node_id", trace->NodeId(node)},
                       {"kind", std::to_underlying(join.kind)},
                       {"middle_key", std::to_underlying(middle_key)}});
    }
  } else {
    // A semi or anti join keeps a subset of its left input and a one-row join pairs each of its
    // rows with the subquery's single row, so the left input's estimate is an upper bound for
    // every kind this builds -- the same bound ADR 0023's Path 1 keeps on the joins it makes.
    // Without it every pass above reads this join's rows as unknown, which is what kept ADR
    // 0023's semi-join reduction from seeing the one query it gains most on.
    const std::optional<int64_t> left_rows = EstimateRows(*node, options.trace);
    const bool flexible = Traits(join.kind).may_build_left;
    // A fixed build never needs the right estimate. Tracing must not trigger extra footer reads.
    const auto right_rows = flexible ? EstimateRows(*join.right, options.trace) : std::nullopt;
    const BuildSide build =
        flexible ? ChooseBuildSide(left_rows, right_rows, options.build_side_ratio, options.trace)
                 : BuildSide::kRight;
    node = Make(JoinNode{.kind = join.kind,
                         .left = std::move(node),
                         .right = std::move(join.right),
                         .keys = std::move(keys),
                         .residual = {},
                         .mark = join.mark,
                         .build = build,
                         .estimate = left_rows,
                         .span = join.span});
    if (auto* trace = options.trace; trace != nullptr && trace->WantsDecision("subquery_build")) {
      const std::string_view choice = left_rows && right_rows ? "build_ratio" : "unknown_rows";
      trace->Decision("binding", "subquery_build", TraceOutcome::kApplied,
                      flexible ? choice : "fixed_right",
                      {{"node_id", trace->NodeId(node)},
                       {"kind", std::to_underlying(join.kind)},
                       {"build_left", build == BuildSide::kLeft},
                       {"left_rows", left_rows.value_or(-1)},
                       {"right_rows", right_rows.value_or(-1)},
                       {"build_ratio", options.build_side_ratio}});
    }
  }
  if (!join.filter.empty()) {
    node = Make(FilterNode{
        .input = std::move(node), .predicates = std::move(join.filter), .span = join.span});
  }
  return node;
}

// The subquery conjuncts' joins over `node`, in the order they were written.
LogicalNodePtr SubqueryJoins(LogicalNodePtr node, std::vector<SubqueryJoin>& joins,
                             const BindOptions& options) {
  for (SubqueryJoin& join : joins) {
    node = SubqueryJoinNode(std::move(node), join, options);
  }
  return node;
}

// IN probes and filters consuming subquery results run outside the dependent joins. Record
// whether those operations can see extra middle rows, then issue any refusal after binding.
DependentJoinNode::MiddleKey SlotMiddleKey(const std::vector<SlotEntry>& slot,
                                           const LogicalNodePtr& input) {
  using enum DependentJoinNode::MiddleKey;
  if (std::ranges::none_of(slot, [](const SlotEntry& entry) {
        const auto* join = std::get_if<SubqueryJoin>(&entry);
        return join != nullptr && join->used_middle_key;
      })) {
    return kNone;
  }
  const auto safe_expr = [&](const ExprPtr& expr) {
    return CanEvaluateOnUnmatchedRow(*expr, input);
  };
  const auto safe_step = [&](const auto& step) {
    return std::ranges::all_of(step.exprs, safe_expr) &&
           std::ranges::all_of(step.filter, CanSkipPredicate);
  };
  for (const SlotEntry& entry : slot) {
    if (!std::visit(safe_step, entry)) {
      return kUnsafeConsumer;
    }
  }
  return kSubstituted;
}

// A slot's entries over `node`, in the order they were bound: each join, and each filter as what
// it computes, then its predicates.
LogicalNodePtr SlotNodes(LogicalNodePtr node, std::vector<SlotEntry>& slot,
                         const BindOptions& options) {
  using enum DependentJoinNode::MiddleKey;
  const auto slot_key = SlotMiddleKey(slot, node);
  bool safe_matching_input = false;
  for (std::size_t i = 0; i < slot.size(); ++i) {
    const bool follows_safe_join = std::exchange(safe_matching_input, false);
    SlotEntry& entry = slot[i];
    if (auto* join = std::get_if<SubqueryJoin>(&entry)) {
      const auto middle_key = join->used_middle_key || slot_key == kNone ? slot_key : kSibling;
      if (Traits(join->kind).appends_mark) {
        const auto* filter = i + 1 < slot.size() ? std::get_if<SlotFilter>(&slot[i + 1]) : nullptr;
        // A semi or anti join can skip evaluating one input. Keep the mark if
        // either side could raise a value error that the mark would expose.
        // The binder proves a replaceable mark's probe and widening safe before
        // applying the slot, using the grouping output for deferred HAVING probes.
        const bool replaceable = filter != nullptr && filter->join_replacement.has_value() &&
                                 filter->join_replacement->mark == join->mark;
        const bool left_safe =
            replaceable && (follows_safe_join || SafeForEnclosingMembershipMark(node));
        const bool replace = left_safe && SafeForEnclosingMembershipMark(
                                              join->right, /*allow_integer_widening=*/join->kind ==
                                                               JoinKind::kNullAwareMark);
        if (auto* trace = options.trace; trace != nullptr && trace->WantsDecisions()) {
          std::string_view reason = !left_safe ? "unsafe_probe" : "unsafe_build";
          if (!replaceable) {
            reason = "mark_required";
          } else if (replace) {
            reason = "safe_inputs";
          }
          trace->Decision("binding", "replace_mark",
                          replace ? TraceOutcome::kApplied : TraceOutcome::kRejected, reason,
                          {{"mark", std::to_underlying(join->mark)},
                           {"kind", std::to_underlying(replace ? filter->join_replacement->kind
                                                               : join->kind)}});
        }
        if (replace) {
          join->kind = filter->join_replacement->kind;
          join->mark = kNoColumnId;
          // Both inputs were checked for this join. A consecutive conjunct can
          // reuse that proof while the join is still dependent.
          safe_matching_input = true;
          ++i;
        }
      }
      node = SubqueryJoinNode(std::move(node), *join, options, middle_key);
      continue;
    }
    auto& filter = std::get<SlotFilter>(entry);
    if (!filter.exprs.empty()) {
      node = Make(ComputeNode{.input = std::move(node),
                              .exprs = std::move(filter.exprs),
                              .ids = std::move(filter.ids),
                              .span = filter.span});
    }
    if (!filter.filter.empty()) {
      node = Make(FilterNode{
          .input = std::move(node), .predicates = std::move(filter.filter), .span = filter.span});
    }
  }
  return node;
}

BoundColumn Binder::JoinKeyColumn(std::size_t r, const ExprPtr& side, LogicalType type) {
  if (const auto* column = side->type == type ? std::get_if<ColumnExpr>(&side->node) : nullptr;
      column != nullptr) {
    if (const std::optional<ColumnLocation> location = scope_.Find(column->id)) {
      return BoundColumn{.id = column->id,
                         .name = scope_.column(*location).name,
                         .type = type,
                         .qualifier = scope_.Qualifier(location->binding)};
    }
  }
  // Anything else is computed on the relation's own branch, below its join: the side itself, or its
  // exact widening to the key's type.
  ExprPtr expr = side;
  if (side->type != type) {
    expr = std::make_shared<const Expr>(
        Expr{.node = CastExpr{.operand = side},
             .type = type,
             .name = std::format("CAST({} AS {})", side->name, ToString(type))});
  }
  Relation& relation = relations_[r];
  const auto same = std::ranges::find_if(relation.join_key_exprs,
                                         [&](const ExprPtr& e) { return SameExpr(*e, *expr); });
  const auto k = Narrow<std::size_t>(same - relation.join_key_exprs.begin());
  if (same == relation.join_key_exprs.end()) {
    relation.join_key_exprs.push_back(expr);
    relation.join_key_ids.push_back(ids_.Next());
  }
  return BoundColumn{.id = relation.join_key_ids[k], .name = expr->name, .type = type};
}

std::optional<int64_t> Binder::KeyDomainOf(const Expr& side) {
  const Expr* inner = &side;
  // An exact widening is injective; a checked cast to a DECIMAL may round values together.
  if (const auto* cast = std::get_if<CastExpr>(&inner->node);
      cast != nullptr && IsExactWidening(cast->operand->type, side.type)) {
    inner = cast->operand.get();
  }
  const auto* column = std::get_if<ColumnExpr>(&inner->node);
  const auto skip = [&](std::string_view reason) {
    if (auto* trace = options_.trace; trace != nullptr && trace->WantsDecisions()) {
      trace->Decision(
          "statistics", "key_domain", TraceOutcome::kSkipped, reason,
          {{"column_id", std::to_underlying(column != nullptr ? column->id : kNoColumnId)},
           {"domain", -1}});
    }
    return std::nullopt;
  };
  if (column == nullptr) {
    return skip(std::holds_alternative<CastExpr>(inner->node) ? "unsupported_cast" : "expression");
  }
  const std::optional<ColumnLocation> location = scope_.Find(column->id);
  if (!location.has_value()) {
    return skip("outside_scope");
  }
  const auto* source = std::get_if<TableSource>(&scope_.bindings()[location->binding].source());
  if (source == nullptr) {
    return skip("derived_input");
  }
  const int field = Narrow<int>(location->column);
  const auto& column_stats = estimates_.Column(source->table, field);
  if (options_.trace != nullptr) {
    const std::string_view fallback = column_stats.domain ? "distinct_hint" : "unknown_domain";
    options_.trace->Decision("statistics", "key_domain",
                             column_stats.domain ? TraceOutcome::kApplied : TraceOutcome::kSkipped,
                             column_stats.range.exact ? "footer_range" : fallback,
                             {{"column_id", std::to_underlying(column->id)},
                              {"domain", column_stats.domain.value_or(-1)}});
  }
  return column_stats.domain;
}

arrow::Status Binder::BindWhere() {
  // An inner ON binds in its own visibility (rule 10): its join group first, then the comma
  // siblings before it, and never a later item. Once bound its conjuncts are WHERE conjuncts.
  for (std::size_t i = 0; i < stmt_.from.size(); ++i) {
    const sql::Connector connector = stmt_.from[i].connector;
    if (connector != sql::Connector::kInner && connector != sql::Connector::kLeft &&
        connector != sql::Connector::kFull) {
      continue;
    }
    visible_ = OnVisibility(stmt_.from, i);
    clause_ = Clause::kInnerOn;
    on_position_ = i;
    padded_unit_ = PaddedUnitAround(i);
    if (connector == sql::Connector::kLeft || connector == sql::Connector::kFull) {
      // An outer join's ON stays with its join and goes by its own rules, so it is classified into
      // the unit rather than flattened into this block's conjuncts.
      ANTB1_CHECK(unit_at_[i] != kNoUnit);  // BuildBlocks makes one unit per outer join
      ARROW_RETURN_NOT_OK(BindUnitOn(unit_at_[i], stmt_.from[i]));
      continue;
    }
    const std::vector<const sql::Expr*> on_siblings = Conjuncts(stmt_.from[i].on);
    for (const sql::Expr& element : stmt_.from[i].on) {
      ARROW_RETURN_NOT_OK(BindElement(element, on_siblings));
    }
  }
  on_position_.reset();
  padded_unit_.reset();
  visible_ = {};  // WHERE sees every binding, in one level
  clause_ = Clause::kWhere;
  const std::vector<const sql::Expr*> where_siblings = Conjuncts(stmt_.where);
  for (const sql::Expr& element : stmt_.where) {
    ARROW_RETURN_NOT_OK(BindElement(element, where_siblings));
  }
  for (std::size_t b = 0; b < blocks_.size(); ++b) {
    JoinBlock& block = blocks_[b];
    const auto written = block.edges.size();
    InferJoinEdges(block.edges, options_.trace, b);
    if (auto* trace = options_.trace; trace != nullptr && trace->WantsDecisions() && written >= 2) {
      const auto added = block.edges.size() - written;
      trace->Decision("binding", "infer_join_edges",
                      added != 0 ? TraceOutcome::kApplied : TraceOutcome::kUnchanged,
                      added != 0 ? "equivalent_keys" : "no_missing_pairs",
                      {{"join_block", b}, {"written", written}, {"inferred", added}});
    }
  }
  return arrow::Status::OK();
}

void Binder::TraceValueReuse(const BoundValue& value, std::string_view reason,
                             TraceOutcome outcome) const {
  auto* trace = options_.trace;
  if (trace == nullptr || !trace->WantsDecisions()) {
    return;
  }
  const auto* column = std::get_if<ColumnExpr>(&value.value.expr->node);
  trace->Decision("binding", "subquery_reuse", outcome, reason,
                  {{"column_id", std::to_underlying(column != nullptr ? column->id : kNoColumnId)},
                   {"bindings", value.free.size()},
                   {"membership", value.probe != nullptr},
                   {"stage", std::to_underlying(value.stage)},
                   {"deferred", value.deferred},
                   {"same_visibility", value.on_position == on_position_}});
}

Binder::BoundValue* Binder::FindValue(const sql::SubqueryExpr& s, bool group,
                                      const std::function<bool(const BoundValue&)>& also,
                                      AliasLookup alias_lookup) {
  const std::optional<std::size_t> block = group ? std::nullopt : std::optional(RowBlock());
  const auto found = std::ranges::find_if(values_, [&](const BoundValue& bound) {
    return bound.stage == SubqueryStage() && bound.block == block &&
           (alias_lookup == AliasLookup::kValidated || bound.AliasScopeMatches(clause_)) &&
           SameSubquery(bound.written, s) && (!also || also(bound));
  });
  return found == values_.end() ? nullptr : &*found;
}

bool Binder::KeyReads(const Typed& value) const {
  const ColumnId id = std::get<ColumnExpr>(value.expr->node).id;
  return std::ranges::any_of(key_exprs_, [id](const ExprPtr& key) {
    std::vector<ColumnId> reads;
    CollectColumnIds(*key, reads);
    return std::ranges::contains(reads, id);
  });
}

arrow::Status Binder::AdmitCorrelatedValue(const sql::SubqueryExpr& s) const {
  // A correlated value stands where ADR 0041's consumer proof answers it, and a correlated EXISTS's
  // mark wherever its consumer is supported, below aggregation (SQ5 and SQ8a) or over grouped
  // columns (SQ13), but never inside a padded unit's left input.
  // Nested values and marks bind to this block; their containing conjunct may also
  // read its enclosing block (SQ8c).
  std::string message;
  if (padded_unit_.has_value()) {
    message = std::format(
        "a correlated subquery in the ON of a join inside a {} JOIN's left input is not supported",
        ToString(units_[*padded_unit_].kind));
  } else {
    return arrow::Status::OK();
  }
  return Reject(Rejection{.span = s.op_span, .message = std::move(message)});
}

arrow::Result<Typed> Binder::SubqueryValue(const sql::SubqueryExpr& s, bool group) {
  // An uncorrelated value's text is its binding -- all its names resolve inside it -- so a text
  // written alike before is that value (decision 10). A text is uncorrelated in every place of a
  // block or in none, since the block's own names resolve first.
  const bool recheck_binding = CheckFilterAliases() || direct_filter_safety_;
  if (const BoundValue* const known = FindValue(s, group)) {
    if (known->free.empty() && !recheck_binding) {
      TraceValueReuse(*known, "independent");
      return known->value;
    }
    if (recheck_binding || known->on_position != on_position_) {
      TraceValueReuse(*known, recheck_binding ? "recheck_filter" : "visibility_changed",
                      TraceOutcome::kRejected);
    }
  }
  if (lookup_only_) {
    // A GROUP BY key's value is bound before the speculation, so a correlated one written alike is
    // the entry some key reads, else the first (a key that is a mark over it reads the mark). A
    // wrong pick matches no key, and the speculation fails, as it does with no entry at all.
    BoundValue* known =
        FindValue(s, group, [this](const BoundValue& bound) { return KeyReads(bound.value); });
    if (known == nullptr) {
      known = FindValue(s, group);
    }
    if (known == nullptr) {
      if (auto* trace = options_.trace; trace != nullptr && trace->WantsDecisions()) {
        trace->Decision("binding", "subquery_reuse", TraceOutcome::kRejected, "missing_group_key");
      }
      return BindError("a subquery's value that no GROUP BY key holds", s.op_span);
    }
    TraceValueReuse(*known, "group_key");
    TakeFromTail(*known, group);
    return known->value;
  }
  // The gate admits a subquery's value in a condition of WHERE, an inner ON or HAVING (`group`),
  // and in the select list and ORDER BY (ADR 0041's SQ1, SQ2), never in an outer join's ON
  // (decision 3); a dry run (OR factoring's, an EXISTS block's dropped item) binds one of those.
  const bool admitted = dry_run_ || clause_ != Clause::kLeftOn;
  ANTB1_CHECK(admitted);
  // A correlated value written alike before where the same FROM items are visible binds to the
  // same ids, and its bind errors were those of that binding: it is that value (ADR 0041's SQ5),
  // where this place admits one. Under other visibility -- WHERE, which sees more FROM items than
  // an inner ON before it, or the ON of another comma group, which resolves a name in its own group
  // first -- it is bound again below, for this occurrence's own bind errors, and matched by the ids
  // it reads.
  const bool grouped_value = group && shape_ == Shape::kGrouped;
  const bool in_having = clause_ == Clause::kHaving;
  if (BoundValue* const same =
          FindValue(s, group,
                    [&](const BoundValue& bound) {
                      return !recheck_binding && !NeedsFilterSafetyProof() && !bound.free.empty() &&
                             bound.on_position == on_position_ &&
                             (!grouped_value || (in_having && bound.bound_in_having));
                    });
      same != nullptr) {
    // A dry run returns before Admit, as below. Since SQ5b no refusal is left for one to meet here:
    // in_correlated_ is set only inside BindCorrelatedConjunct, which no dry run enters, and a
    // value or a mark is remembered inside a padded unit's left input only by a bind that is then
    // refused.
    if (!dry_run_) {
      ARROW_RETURN_NOT_OK(AdmitCorrelatedValue(s));
    }
    TraceValueReuse(*same, "same_visibility");
    TakeFromTail(*same, group);
    return same->value;
  }
  // Resolve grouped names and check nested FILTER safety before reusing a matching binding.
  const SubqueryConjunct form{.subquery = &s, .other = nullptr, .negated = s.negated};
  ARROW_ASSIGN_OR_RAISE(SubqueryBlock bound, BindSubqueryBlock(form, group));
  if (dry_run_) {
    // A branch OR factoring drops: its block's bind errors stand, and nothing is planted or
    // remembered, whether the block reads an enclosing one or not. A correlated EXISTS's value is
    // its mark, a BOOLEAN under a fresh id, as MarkValue's dry run has it.
    if (s.kind == sql::SubqueryExpr::Kind::kExists && bound.correlated) {
      return ColumnLeaf(ids_.Next(), LogicalType::kBoolean, ExprName(sql::Expr(s)),
                        /*stored_as_float=*/false);
    }
    return ColumnLeaf(bound.column.id, bound.type, bound.column.name, bound.column.stored_as_float);
  }
  if (bound.correlated) {
    // This place's refusals before the memo, so that a value remembered from another conjunct does
    // not carry this one past them.
    ARROW_RETURN_NOT_OK(AdmitCorrelatedValue(s));
    if (BoundValue* const bound_alike = FindValue(
            s, group, [&bound](const BoundValue& known) { return known.free == bound.free; });
        bound_alike != nullptr) {
      bound_alike->bound_in_having |= in_having;
      TraceValueReuse(*bound_alike, "same_bindings");
      TakeFromTail(*bound_alike, group);
      return bound_alike->value;
    }
  } else if (recheck_binding) {
    if (const auto* known =
            FindValue(s, group, [](const BoundValue& value) { return value.free.empty(); })) {
      TraceValueReuse(*known, "rechecked_independent");
      return known->value;
    }
  }
  return PlantValue(s, std::move(bound), group);
}

Typed Binder::PlantValue(const sql::SubqueryExpr& s, SubqueryBlock block, bool group) {
  // Alias visibility has been checked for this occurrence, including references discarded
  // from the subplan. The same runtime bindings can now share the earlier value.
  if (block.used_group_alias) {
    if (BoundValue* const known = FindValue(
            s, group, [&block](const BoundValue& value) { return value.free == block.free; },
            AliasLookup::kValidated);
        known != nullptr) {
      known->alias_clause = clause_;
      known->bound_in_having |= clause_ == Clause::kHaving;
      TraceValueReuse(*known, "validated_alias");
      TakeFromTail(*known, group);
      return known->value;
    }
  }
  // A correlated block is a dependent join (ADR 0041's SQ5), which the unnesting replaces by its
  // join back, still defining this column; an uncorrelated one a one-row join (SQ1). A correlated
  // EXISTS is a dependent mark join instead (SQ8a): its value is the two-valued mark, a BOOLEAN of
  // its own, TRUE where the block has a row for the outer row. At the query-block stage, a
  // correlated value bound by the select list waits in the slot's tail (SQ5b), so its join back
  // sees only the rows WHERE keeps. The pre-window slot already follows WHERE and HAVING.
  const bool dependent = block.correlated;
  const bool mark = dependent && s.kind == sql::SubqueryExpr::Kind::kExists;
  const ColumnId mark_id = mark ? ids_.Next() : kNoColumnId;
  Typed value = mark ? ColumnLeaf(mark_id, LogicalType::kBoolean, ExprName(sql::Expr(s)),
                                  /*stored_as_float=*/false)
                     : ColumnLeaf(block.column.id, block.type, block.column.name,
                                  block.column.stored_as_float);
  const bool deferred = dependent && deferring_ && SubqueryStage() == ValueStage::kQueryBlock;
  const LogicalNode* const right = block.right.get();  // before it moves into the join
  SubqueryJoin join{.kind = mark ? JoinKind::kMark : block.scalar_kind,
                    .dependent = dependent,
                    .right = std::move(block.right),
                    .left_key = {},
                    .right_key = {},
                    .exprs = {},
                    .ids = {},
                    .filter = {},
                    .span = s.op_span,
                    .mark = mark_id};
  if (auto* trace = options_.trace; trace != nullptr && trace->WantsDecisions()) {
    trace->Decision("binding", "subquery_kind", TraceOutcome::kApplied,
                    mark ? "exists_mark" : "subquery_value",
                    {{"kind", std::to_underlying(join.kind)},
                     {"dependent", dependent},
                     {"group", group},
                     {"deferred", deferred},
                     {"mark", std::to_underlying(mark_id)}});
  }
  if (deferred) {
    ANTB1_CHECK(!padded_unit_.has_value());
    (group ? group_tail_ : row_tail_).emplace_back(std::move(join));
  } else {
    ValueSlot(group).emplace_back(std::move(join));
  }
  values_.push_back(
      BoundValue{.block = group ? std::nullopt : std::optional(RowBlock()),
                 .stage = SubqueryStage(),
                 .written = s,
                 .value = value,
                 .probe = nullptr,
                 .right = right,
                 .deferred = deferred,
                 .free = std::move(block.free),
                 .on_position = dependent ? on_position_ : std::nullopt,
                 .bound_in_having = clause_ == Clause::kHaving,
                 .alias_clause = block.used_group_alias ? std::optional(clause_) : std::nullopt});
  TraceValueReuse(values_.back(), "new_value", TraceOutcome::kSkipped);
  return value;
}

void Binder::TakeFromTail(BoundValue& known, bool group) {
  // A second reader keeps the mark that the first standalone membership filter
  // could otherwise replace. Find that filter by the output column it consumes.
  if (!dry_run_ && known.replaceable_membership_mark != kNoColumnId) {
    for (SlotEntry& entry : group_slot_) {
      if (auto* filter = std::get_if<SlotFilter>(&entry);
          filter != nullptr && filter->join_replacement.has_value() &&
          filter->join_replacement->mark == known.replaceable_membership_mark) {
        filter->join_replacement.reset();
        break;
      }
    }
    known.replaceable_membership_mark = kNoColumnId;
  }
  // Read by a clause after the select list: from the slot's tail to the end of its own entries,
  // below the reader, which plants its own entry after it. Never while the select list binds, nor
  // in a dry run, which plants nothing.
  if (!known.deferred || deferring_ || dry_run_) {
    return;
  }
  ANTB1_CHECK(known.right != nullptr);
  std::vector<SlotEntry>& tail = group ? group_tail_ : row_tail_;
  const auto entry = std::ranges::find_if(tail, [&](const SlotEntry& e) {
    const auto* join = std::get_if<SubqueryJoin>(&e);
    return join != nullptr && join->right.get() == known.right;
  });
  ANTB1_CHECK(entry != tail.end());
  ValueSlot(group).push_back(std::move(*entry));
  tail.erase(entry);
  known.deferred = false;
}

void Binder::PromoteGroupTailValues(const Expr& expr) {
  std::vector<ColumnId> reads;
  CollectColumnIds(expr, reads);
  // Through the computed columns over the aggregation it reads, too.
  for (std::size_t i = 0; i < reads.size(); ++i) {
    if (const auto post = std::ranges::find(post_ids_, reads[i]); post != post_ids_.end()) {
      CollectColumnIds(*post_exprs_.at(Narrow<std::size_t>(post - post_ids_.begin())), reads);
    }
  }
  for (BoundValue& value : values_) {
    if (!value.deferred || value.block.has_value()) {
      continue;
    }
    const ColumnId id = std::get<ColumnExpr>(value.value.expr->node).id;
    if (std::ranges::contains(reads, id)) {
      TakeFromTail(value, /*group=*/true);
    }
  }
}

template <class BindFn>
arrow::Result<Typed> Binder::MarkValue(const sql::SubqueryExpr& s, const BindFn& bind, bool group) {
  // The probe first, for its bind errors, which a mark of the same text bound in another clause
  // must not hide; an aggregate in it before the rule below, as a top-level IN conjunct's.
  ANTB1_CHECK(s.operand.has_value());  // the parser writes no kIn node without one
  const sql::Expr& operand = **s.operand;
  const bool reads_enclosing = ReadsOuterColumn(operand, visible_, clause_);
  const bool enclosing_mark = reads_enclosing && !outer_membership_conjunct_ && !group &&
                              in_correlated_ && clause_ == Clause::kWhere;
  const auto outer_probe = [&] -> arrow::Status {
    if (!reads_enclosing || outer_membership_conjunct_ || enclosing_mark) {
      return arrow::Status::OK();
    }
    // Only a correlated WHERE has the unnesting rule that moves or remaps this mark.
    return Reject(Rejection{
        .span = s.op_span,
        .message = "an IN subquery whose probe reads a column of an enclosing query block is not "
                   "supported"});
  };
  const bool aggregate = ContainsAggregate(operand);
  if (!aggregate) {
    ARROW_RETURN_NOT_OK(outer_probe());
  }
  ARROW_ASSIGN_OR_RAISE(const Typed probe, bind(operand));
  if (NeedsFilterSafetyProof() && !SafeFilterInput(*probe.expr)) {
    unsafe_filter_probe_ = true;
  }
  if (aggregate) {
    ARROW_RETURN_NOT_OK(outer_probe());
  }
  std::vector<ColumnId> probe_columns;
  if (outer_membership_conjunct_ || enclosing_mark) {
    if (HoldsSubquery(operand)) {
      return Reject(Rejection{.span = s.op_span,
                              .message = "an IN subquery probe containing another subquery is not "
                                         "supported"});
    }
    CollectColumnIds(*probe.expr, probe_columns);
    if (std::ranges::any_of(probe_columns,
                            [this](ColumnId id) { return scope_.Find(id).has_value(); })) {
      return Reject(Rejection{.span = s.op_span,
                              .message = "an IN subquery probe mixing inner and enclosing columns "
                                         "is not supported"});
    }
  }
  sql::SubqueryExpr written = s;
  written.negated = false;
  const std::optional<std::size_t> block = group ? std::nullopt : std::optional(RowBlock());
  const auto same_mark = [&](const BoundValue& bound) {
    return bound.MatchesMembership(written, *probe.expr, block, SubqueryStage());
  };
  const bool grouped_value = group && shape_ == Shape::kGrouped;
  const bool in_having = clause_ == Clause::kHaving;
  const auto known = std::ranges::find_if(values_, [&](const BoundValue& bound) {
    return same_mark(bound) && bound.AliasScopeMatches(clause_) &&
           (bound.free.empty() || (bound.on_position == on_position_ &&
                                   (!grouped_value || (in_having && bound.bound_in_having))));
  });
  const bool recheck_binding = CheckFilterAliases() || direct_filter_safety_;
  if (known != values_.end() && !recheck_binding &&
      (!enclosing_mark || known->enclosing_probe_checked) &&
      (known->free.empty() || !NeedsFilterSafetyProof())) {
    if (!known->free.empty() && !dry_run_) {
      ARROW_RETURN_NOT_OK(AdmitCorrelatedValue(s));
    }
    TraceValueReuse(*known, "same_mark");
    TakeFromTail(*known, group);
    return known->value;
  }
  if (lookup_only_) {
    // No GROUP BY key holds this mark (a key's is bound first): the speculation fails.
    return BindError("an IN subquery that no GROUP BY key holds", s.op_span);
  }
  if (group && Correlated() && exists_ == nullptr && membership_ == nullptr && !dry_run_) {
    // A join above a correlated block's aggregation stands where ADR 0023's Path 2 does not look.
    return Reject(Rejection{.span = s.op_span,
                            .message = "an IN subquery over the aggregate of a correlated "
                                       "subquery is not supported"});
  }
  const SubqueryConjunct form{.subquery = &s, .other = &operand, .negated = s.negated};
  ARROW_ASSIGN_OR_RAISE(SubqueryBlock bound, BindSubqueryBlock(form, group));
  if (bound.correlated && (outer_membership_conjunct_ || enclosing_mark)) {
    return Reject(Rejection{.span = s.op_span,
                            .message = std::format("a correlated subquery of {} is not supported",
                                                   s.negated ? "NOT IN" : "IN")});
  }
  ARROW_ASSIGN_OR_RAISE(const Typed typed, TypeInProbe(operand, probe, bound.type));
  ARROW_ASSIGN_OR_RAISE(const LogicalType type, InKeyType(typed, bound.type, s));
  const std::string name = ExprName(sql::Expr(written));
  if (dry_run_) {
    // A branch OR factoring drops, or an EXISTS block's dropped item: its bind errors stand, and
    // nothing is planted.
    return ColumnLeaf(ids_.Next(), LogicalType::kBoolean, name, /*stored_as_float=*/false);
  }
  if (enclosing_mark) {
    // A reference to a derived column can hide a checked expression. Check its
    // source before the mark makes that column live on the enclosing input.
    const Scope& outer = *scope_.outer();
    if (!CanEvaluateOnUnmatchedRow(*typed.expr, nullptr) ||
        !SafeForEnclosingMembershipMark(bound.right) || !SafeColumnSources(outer, probe_columns)) {
      return UnsupportedError(
          "an enclosing-block membership mark with potentially failing or order-sensitive "
          "evaluation is not supported",
          s.op_span);
    }
    if (!enclosing_membership_mark_.has_value()) {
      enclosing_membership_mark_ = s.op_span;
    }
    // A standalone conjunct may already have planted this mark without the
    // enclosing-probe proof. Reuse it only after checking the new placement.
    if (known != values_.end()) {
      known->enclosing_probe_checked = true;
      TraceValueReuse(*known, "validated_probe");
      TakeFromTail(*known, group);
      return known->value;
    }
  }
  if (bound.correlated) {
    ARROW_RETURN_NOT_OK(AdmitCorrelatedValue(s));
    if (!grouped_value || in_having || !SafeGroupedMembershipProbe(*typed.expr)) {
      ARROW_RETURN_NOT_OK(CheckMembershipProbe(
          typed.expr, s.op_span,
          "a correlated membership mark with a potentially failing probe is not supported",
          grouped_value && in_having));
    }
  }
  if (bound.correlated || bound.used_group_alias || recheck_binding) {
    // Different clauses can see different FROM items. Rebind first for their own errors,
    // then reuse the mark when the subquery resolves to the same enclosing columns.
    if (const auto same_binding = std::ranges::find_if(
            values_,
            [&](const BoundValue& value) { return same_mark(value) && value.free == bound.free; });
        same_binding != values_.end()) {
      if (bound.used_group_alias) {
        same_binding->alias_clause = clause_;
      }
      same_binding->bound_in_having |= in_having;
      TraceValueReuse(*same_binding, "same_mark_bindings");
      TakeFromTail(*same_binding, group);
      return same_binding->value;
    }
  }
  SubqueryJoin join{.kind = JoinKind::kNullAwareMark,
                    .dependent = bound.correlated,
                    .right = std::move(bound.right),
                    .left_key = {},
                    .right_key = {},
                    .exprs = {},
                    .ids = {},
                    .filter = {},
                    .span = s.op_span,
                    .mark = ids_.Next()};
  InKeys(join, typed, bound, type, s.span);
  Typed value = ColumnLeaf(join.mark, LogicalType::kBoolean, name, /*stored_as_float=*/false);
  const LogicalNode* const right = join.right.get();  // after InKeys, before the join moves
  const bool deferred = deferring_ && SubqueryStage() == ValueStage::kQueryBlock;
  if (auto* trace = options_.trace; trace != nullptr && trace->WantsDecisions()) {
    trace->Decision("binding", "subquery_kind", TraceOutcome::kApplied, "membership_mark",
                    {{"kind", std::to_underlying(join.kind)},
                     {"dependent", bound.correlated},
                     {"group", group},
                     {"deferred", deferred},
                     {"mark", std::to_underlying(join.mark)}});
  }
  if (deferred) {
    ANTB1_CHECK(!padded_unit_.has_value());  // the select list binds outside every ON
    (group ? group_tail_ : row_tail_).emplace_back(std::move(join));
  } else {
    ValueSlot(group).emplace_back(std::move(join));
  }
  values_.push_back(
      BoundValue{.block = block,
                 .stage = SubqueryStage(),
                 .written = std::move(written),
                 .value = value,
                 .probe = probe.expr,
                 .right = right,
                 .deferred = deferred,
                 .free = std::move(bound.free),
                 .on_position = bound.correlated ? on_position_ : std::nullopt,
                 .enclosing_probe_checked = enclosing_mark,
                 .bound_in_having = in_having,
                 .alias_clause = bound.used_group_alias ? std::optional(clause_) : std::nullopt});
  TraceValueReuse(values_.back(), "new_mark", TraceOutcome::kSkipped);
  return value;
}

arrow::Status Binder::CheckInsidePaddedLeft(const sql::Expr& conjunct, SourceSpan element) const {
  if (!padded_unit_.has_value() || std::ranges::all_of(RelationsRead(conjunct), [&](std::size_t b) {
        return BlockHolds(units_[*padded_unit_].left, b);
      })) {
    return arrow::Status::OK();
  }
  return UnsupportedError(
      std::format("the ON of a join inside a {} JOIN's left input must read that input only, "
                  "and this reads a FROM item outside it",
                  ToString(units_[*padded_unit_].kind)),
      element);
}

// An aggregate with only enclosing references belongs to the nearest block it reads.
arrow::Result<std::optional<Scope::OuterLookup>> Binder::OuterAggregateOwner(
    const sql::AggregateCall& call, Clause clause) const {
  std::vector<const sql::ColumnRef*> refs;
  CollectAggregateInputRefs(call, refs);
  std::optional<Scope::OuterLookup> owner;
  bool own = false;
  for (const sql::ColumnRef* ref : refs) {
    if (scope_.LookUp(*ref, visible_).outcome != Lookup::Outcome::kMissing) {
      own = true;
      continue;
    }
    const std::optional<Scope::OuterLookup> outer = scope_.LookUpOuter(*ref);
    if (ref->qualifier.empty() &&
        (clause == Clause::kSelect || clause == Clause::kHaving || clause == Clause::kOrderBy)) {
      const auto alias = std::ranges::find_if(stmt_.items, [&](const sql::SelectItem& item) {
        return item.alias.has_value() && AsciiLower(*item.alias) == AsciiLower(ref->name);
      });
      if (alias != stmt_.items.end()) {
        if (outer.has_value() && clause == Clause::kSelect &&
            alias->span.offset + alias->span.length > call.span.offset) {
          return BindError(
              std::format("SELECT alias '{}' cannot be referenced before it is defined", ref->name),
              ref->span);
        }
        if (call.filter && ref->span.offset >= call.filter_span.offset) {
          // Leave FILTER's own alias diagnostic to its input binder.
          own = true;
          continue;
        }
        return scope_.Resolve(*ref, visible_).status();
      }
    }
    ARROW_RETURN_NOT_OK(CheckEnclosingFilterAlias(*ref, outer ? outer->scope : nullptr));
    if (FindEnclosingSelectAlias(*ref) != nullptr) {
      return UnsupportedError("correlation through an enclosing select alias is not supported",
                              ref->span);
    }
    if (!outer.has_value()) {
      return scope_.Resolve(*ref, visible_).status();  // found nowhere: that bind error
    }
    if (outer->lookup.outcome == Lookup::Outcome::kAmbiguous) {
      return outer->scope->Resolve(*ref, outer->visible).status();
    }
    if (!owner.has_value() || outer->distance < owner->distance) {
      owner = outer;
    }
  }
  if (options_.trace != nullptr) {
    std::string_view reason = own ? "local_reference" : "no_references";
    if (!own && owner) {
      reason = "enclosing_block";
    }
    options_.trace->Decision("binding", "aggregate_owner", TraceOutcome::kApplied, reason,
                             {{"distance", !own && owner ? owner->distance : 0},
                              {"references", refs.size()},
                              {"clause", std::to_underlying(clause)}});
  }
  return own ? std::nullopt : owner;
}

bool Binder::HasLocalAggregate(const sql::Expr& expr, Clause clause) const {
  if (const auto* call = std::get_if<sql::AggregateCall>(&expr)) {
    const auto result = OutputAggregateOwner(*call, clause);
    if (!result.ok()) {
      return true;
    }
    const auto& owner = *result;
    return !owner.has_value() || !CanForwardAggregate(*owner);
  }
  return std::ranges::any_of(sql::ChildExpressions(expr), [&](const sql::Expr* child) {
    return HasLocalAggregate(*child, clause);
  });
}

bool Binder::IsLocalAggregateQuery() const {
  if (!outer_encloses_ || !stmt_.having.empty()) {
    return IsAggregateQuery(stmt_);
  }
  return std::ranges::any_of(stmt_.items,
                             [&](const sql::SelectItem& item) {
                               return item.expr() != nullptr &&
                                      HasLocalAggregate(*item.expr(), Clause::kSelect);
                             }) ||
         std::ranges::any_of(stmt_.order_by, [&](const sql::OrderItem& item) {
           return HasLocalAggregate(item.expr, Clause::kOrderBy);
         });
}

arrow::Result<std::optional<Scope::OuterLookup>> Binder::OutputAggregateOwner(
    const sql::AggregateCall& call, Clause clause) const {
  if (!outer_encloses_ || (!call.arg && !call.filter)) {
    return std::nullopt;
  }
  ARROW_ASSIGN_OR_RAISE(const auto owner, OuterAggregateOwner(call, clause));
  if (!owner.has_value()) {
    return std::nullopt;
  }
  if (has_preceding_scope_ && owner->scope == scope_.outer()) {
    if (options_.trace != nullptr) {
      options_.trace->Decision("binding", "aggregate_owner", TraceOutcome::kRejected,
                               "preceding_scope", {{"distance", owner->distance}});
    }
    return std::nullopt;
  }
  if (!HasGroupBy(stmt_)) {
    return owner;
  }
  // A correlated GROUP BY can bind the enclosing reference as this block's group key.
  std::vector<const sql::ColumnRef*> refs;
  CollectAggregateInputRefs(call, refs);
  const bool reads_group_key = std::ranges::any_of(refs, [&](const sql::ColumnRef* ref) {
    const auto arg = scope_.LookUpOuter(*ref);
    return arg && GroupsOuterColumn(*ref, *arg);
  });
  if (reads_group_key && options_.trace != nullptr) {
    options_.trace->Decision("binding", "aggregate_owner", TraceOutcome::kApplied,
                             "local_group_key", {{"distance", owner->distance}});
  }
  return reads_group_key ? std::nullopt : owner;
}

bool Binder::GroupsOuterColumn(const sql::ColumnRef& written,
                               const Scope::OuterLookup& column) const {
  if (column.lookup.outcome != Lookup::Outcome::kFound) {
    return false;
  }
  const auto matches = [&](const sql::Expr& key) {
    const auto* ref = std::get_if<sql::ColumnRef>(&key);
    // DuckDB matches the written key in the aggregate's argument before
    // resolving enclosing columns. Qualification is part of that identity.
    if (ref == nullptr || AsciiLower(ref->qualifier) != AsciiLower(written.qualifier) ||
        scope_.LookUp(*ref, visible_).outcome != Lookup::Outcome::kMissing) {
      return false;
    }
    if (ref->qualifier.empty() &&
        std::ranges::any_of(stmt_.items, [&](const sql::SelectItem& item) {
          return item.alias && AsciiLower(*item.alias) == AsciiLower(ref->name);
        })) {
      return false;
    }
    const auto grouped = scope_.LookUpOuter(*ref);
    return grouped && grouped->scope == column.scope &&
           grouped->lookup.outcome == Lookup::Outcome::kFound &&
           grouped->lookup.where == column.lookup.where;
  };
  return std::ranges::any_of(stmt_.group_by, matches) ||
         std::ranges::any_of(sql::GroupingExprs(stmt_.grouping),
                             [&](const sql::Expr* key) { return matches(*key); });
}

bool Binder::HasOnlyEnclosingGroupKeys() const {
  return stmt_.grouping.empty() && !stmt_.group_by.empty() &&
         std::ranges::all_of(stmt_.group_by, [&](const sql::Expr& key) {
           const auto* ref = std::get_if<sql::ColumnRef>(&key);
           if (ref == nullptr ||
               scope_.LookUp(*ref, visible_).outcome != Lookup::Outcome::kMissing ||
               (ref->qualifier.empty() && FindAlias(select_, ref->name))) {
             return false;
           }
           const auto outer = scope_.LookUpOuter(*ref);
           return outer && outer->distance == 1 && outer->lookup.outcome == Lookup::Outcome::kFound;
         });
}

bool Binder::SafeGroupedMembershipProbe(const Expr& expr) const {
  if (CanEvaluateOnUnmatchedRow(expr, nullptr)) {
    return true;
  }
  if (shape_ != Shape::kGrouped || scope_.bindings().size() != 1) {
    return false;
  }
  // A grouped key's non-NULL values are a subset of its source values. Ignore
  // row filters and keep the wider scan bounds for this proof.
  const auto group = Make(GroupAggregateNode{
      .input = scope_.bindings().front().Node(), .keys = keys_, .key_ids = key_ids_});
  return CanEvaluateOnUnmatchedRow(expr, group);
}

arrow::Result<std::optional<Typed>> Binder::SelectAggregateOwner(const sql::AggregateCall& call) {
  ARROW_ASSIGN_OR_RAISE(const auto owner, OutputAggregateOwner(call, Clause::kSelect));
  if (!owner.has_value()) {
    return std::nullopt;
  }
  if (CanForwardAggregate(*owner)) {
    ARROW_ASSIGN_OR_RAISE(Typed value, ForwardAggregate(call, *owner));
    return std::optional<Typed>{std::move(value)};
  }
  if (!call.arg) {
    return OuterAggregateError(owner->scope->subquery_place(), call.span);
  }
  // Diagnose an invalid argument or aggregate overload before its owner rejects the call.
  const auto* previous_owner = std::exchange(aggregate_owner_, &*owner);
  const bool argument = std::exchange(aggregate_argument_, true);
  const bool dry_run = std::exchange(dry_run_, true);
  auto bound = BindInput(**call.arg);
  dry_run_ = dry_run;
  aggregate_argument_ = argument;
  aggregate_owner_ = previous_owner;
  ARROW_RETURN_NOT_OK(bound.status());
  ARROW_RETURN_NOT_OK(
      AggregateType(call, BoundColumn{.name = bound->expr->name, .type = bound->expr->type})
          .status());
  return OuterAggregateError(owner->scope->subquery_place(), call.span);
}

arrow::Status Binder::OuterAggregateError(Scope::SubqueryPlace place, SourceSpan span) {
  switch (place) {
    case Scope::SubqueryPlace::kCondition:
      return BindError("WHERE clause cannot contain aggregates!", span);
    case Scope::SubqueryPlace::kGroupBy:
      return BindError("GROUP BY clause cannot contain aggregates!", span);
    case Scope::SubqueryPlace::kAggregateArgument:
      return BindError("aggregate function calls cannot be nested", span);
    case Scope::SubqueryPlace::kOther:
      return UnsupportedError(
          "an aggregate of an enclosing query block's columns inside a subquery is not supported",
          span);
  }
  std::unreachable();
}

arrow::Result<Typed> Binder::AggregateInCondition(const sql::AggregateCall& call) const {
  ARROW_ASSIGN_OR_RAISE(const auto owner, OuterAggregateOwner(call, clause_));
  if (!owner.has_value()) {
    return OuterAggregateError(Scope::SubqueryPlace::kCondition, call.span);
  }
  return ForwardAggregate(call, *owner);
}

arrow::Result<Typed> Binder::ForwardAggregate(const sql::AggregateCall& call,
                                              const Scope::OuterLookup& owner) const {
  if (!CanForwardAggregate(owner)) {
    return OuterAggregateError(owner.scope->subquery_place(), call.span);
  }
  ARROW_ASSIGN_OR_RAISE(const auto value, (*owner.scope->aggregate_binder())(call));
  if (owner.distance == 2) {
    const auto& group = scope_.outer()->group_output();
    if (group && group->forwarded_aggregates != nullptr) {
      group->forwarded_aggregates->push_back(value.column.id);
    }
  }
  return ColumnLeaf(value.column.id, value.column.type, value.column.name, value.stored_as_float);
}

bool Binder::CanForwardAggregate(const Scope::OuterLookup& owner) const {
  const bool through_middle = owner.distance == 2 && (owner.scope->group_output().has_value() ||
                                                      scope_.outer()->subquery_place() ==
                                                          Scope::SubqueryPlace::kAggregateArgument);
  const bool permitted = outer_encloses_ && !has_preceding_scope_ &&
                         (owner.distance == 1 || through_middle) &&
                         owner.scope->aggregate_binder() != nullptr &&
                         owner.scope->subquery_place() == Scope::SubqueryPlace::kOther;
  if (options_.trace != nullptr) {
    options_.trace->Decision("binding", "forward_aggregate",
                             permitted ? TraceOutcome::kApplied : TraceOutcome::kRejected,
                             permitted ? "eligible" : "scope_barrier",
                             {{"distance", owner.distance},
                              {"through_middle", through_middle},
                              {"enclosed", outer_encloses_},
                              {"preceding_scope", has_preceding_scope_},
                              {"has_binder", owner.scope->aggregate_binder() != nullptr},
                              {"placement", std::to_underlying(owner.scope->subquery_place())}});
  }
  return permitted;
}

arrow::Result<Scope::AggregateOutput> Binder::BindEnclosingAggregate(
    const sql::AggregateCall& call) {
  if (shape_ == Shape::kProjection) {
    // The owner chooses its subquery slot before binding the child. Start again
    // with an aggregate shape so all sibling items bind to the right scope too.
    needs_global_rebind_ = true;
    return UnsupportedError("an enclosing aggregate requires a global aggregation", call.span);
  }
  ARROW_ASSIGN_OR_RAISE(const Typed value, AggregateOutput(call));
  const BoundColumn column = ComputedColumn(value, having_exprs_, having_ids_);
  forwarded_aggregate_ids_.insert(column.id);
  return Scope::AggregateOutput{.column = column, .stored_as_float = value.stored_as_float};
}

arrow::Status Binder::BindValueConjunct(const sql::Expr& conjunct, SourceSpan element, bool group) {
  // Inside a FULL JOIN's left input the filter stands in that input's slot, below the unit; in
  // HAVING (`group`), in the slot after the aggregation, its names bound as HAVING binds them.
  if (!group) {
    ARROW_RETURN_NOT_OK(CheckInsidePaddedLeft(conjunct, element));
  }
  SlotFilter filter{.exprs = {}, .ids = {}, .filter = {}, .span = conjunct.span()};
  in_slot_ = &filter;
  const arrow::Status status = [&] -> arrow::Status {
    if (group && (IsCompound(conjunct) || InListReadsDuplicateGroupValue(conjunct))) {
      ARROW_ASSIGN_OR_RAISE(
          const Typed condition,
          BindBool(
              conjunct, [this](const sql::Expr& e) { return BindHavingOperand(e); },
              /*input=*/false));
      filter.filter.push_back(IsTrue(HavingColumn(condition), conjunct.span()));
      return arrow::Status::OK();
    }
    if (IsCompound(conjunct)) {
      ARROW_ASSIGN_OR_RAISE(
          const Typed condition,
          BindBool(conjunct, [this](const sql::Expr& e) { return BindInput(e); }, /*input=*/true));
      filter.filter.push_back(IsTrue(InputColumn(condition, /*where=*/true), conjunct.span()));
      return arrow::Status::OK();
    }
    ARROW_ASSIGN_OR_RAISE(Predicate predicate, BindCondition(conjunct, /*having=*/group));
    filter.filter.push_back(std::move(predicate));
    return arrow::Status::OK();
  }();
  in_slot_ = nullptr;  // restored on the error path too, before the status propagates
  ARROW_RETURN_NOT_OK(status);
  ValueSlot(group).emplace_back(std::move(filter));
  return arrow::Status::OK();
}

arrow::Status Binder::BindRowConjunct(const sql::Expr& conjunct, SourceSpan element) {
  const std::optional<SubqueryConjunct> form = AsSubqueryConjunct(conjunct);
  const bool in = form.has_value() && !form->scalar() && !form->exists();
  const bool outer = ReadsOuterColumn(conjunct, visible_, clause_);
  // An aggregate in an IN's probe, which the parser admits only inside a subquery in HAVING:
  // binding the probe reaches it, and AggregateInCondition judges it by the block it belongs to
  // (ADR 0041's decision 23), before the rule below would read its outer columns as the probe's.
  if (in && ContainsAggregate(*form->other)) {
    ARROW_RETURN_NOT_OK(BindInput(*form->other).status());
  }
  // A conjunct that reads the enclosing block goes above every join of the block, which a unit
  // that pads its join (an inner join inside a FULL JOIN's left input) must not have above it.
  if (outer && padded_unit_.has_value()) {
    return Reject(Rejection{
        .span = conjunct.span(),
        .message = std::format("a column of an enclosing block in the ON of a join inside a {} "
                               "JOIN's left input is not supported",
                               ToString(units_[*padded_unit_].kind))});
  }
  // A conjunct that reads a column of the enclosing block goes into the block-top filter: it is
  // neither a key nor an edge of this block's join graph, and the unnesting pass needs it above
  // the joins (ADR 0023). A block whose relations connect only through such a conjunct is
  // therefore disconnected: a cross product of them (ADR 0040), which the semi join or the join
  // the unnesting pass makes above it then keys on the outer columns. The values it holds plant
  // their joins in the block's slot, below that filter, which reads them as a Path 1 or Path 2
  // residual does (ADR 0041's decision 8), whole: a BETWEEN with a subquery bound is not split.
  if (outer) {
    outer_membership_conjunct_ = in;
    const arrow::Status status = BindCorrelatedConjunct(conjunct);
    outer_membership_conjunct_ = false;
    return status;
  }
  // An IN subquery conjunct becomes a semi or null-aware anti join in the per-row slot.
  if (in) {
    ARROW_RETURN_NOT_OK(CheckInsidePaddedLeft(conjunct, element));
    return BindSubqueryConjunct(conjunct, *form, /*having=*/false,
                                [this](const sql::Expr& e) { return BindInput(e); });
  }
  if (form.has_value()) {
    // A subquery written alike before in this slot is that value (ADR 0041's decision 10); a
    // correlated one is matched by its binding when the conjunct binds (SubqueryValue). A
    // correlated EXISTS remembered as a mark (SQ8a) is not: as a top-level conjunct it plants its
    // own semi or anti join, below.
    if (const BoundValue* known = FindValue(*form->subquery, /*group=*/false);
        known != nullptr && (!form->exists() || known->free.empty())) {
      if (form->exists()) {
        ARROW_RETURN_NOT_OK(CheckInsidePaddedLeft(conjunct, element));
        RowSlot().emplace_back(
            SlotFilter{.exprs = {},
                       .ids = {},
                       .filter = {CountTest(known->value, form->negated, form->subquery->span)},
                       .span = conjunct.span()});
        return arrow::Status::OK();
      }
      return BindValueConjunct(conjunct, element);
    }
    // A correlated EXISTS or scalar comparison is ADR 0023's dependent join; an uncorrelated one is
    // a value in the slot (ADR 0041's decisions 4 and 5), the conjunct a filter reading it.
    ARROW_ASSIGN_OR_RAISE(SubqueryBlock block,
                          BindSubqueryBlock(*form, /*having=*/false, form->exists()));
    if (block.correlated && form->other != nullptr &&
        HoldsSubqueryWhere(*form->other, [&form](const sql::SubqueryExpr& other) {
          return SameSubquery(other, *form->subquery);
        })) {
      // The same subquery inside the other side as well, `(q) > (q) - 1`: one value read by both
      // (decision 10), where the dependent join's own column could not stand below it.
      return BindValueConjunct(conjunct, element);
    }
    if (block.correlated) {
      if (padded_unit_.has_value()) {
        return Reject(
            Rejection{.span = form->subquery->op_span,
                      .message = std::format("a correlated subquery in the ON of a join inside a "
                                             "{} JOIN's left input is not supported",
                                             ToString(units_[*padded_unit_].kind))});
      }
      return JoinSubquery(
          conjunct, *form, /*having=*/false, [this](const sql::Expr& e) { return BindInput(e); },
          std::move(block));
    }
    if (form->exists()) {
      // EXISTS or NOT EXISTS itself, in either spelling: its count compared with 1 or 0.
      ARROW_RETURN_NOT_OK(CheckInsidePaddedLeft(conjunct, element));
      const SourceSpan span = form->subquery->span;
      const Typed count = PlantValue(*form->subquery, std::move(block), /*group=*/false);
      RowSlot().emplace_back(SlotFilter{.exprs = {},
                                        .ids = {},
                                        .filter = {CountTest(count, form->negated, span)},
                                        .span = conjunct.span()});
      return arrow::Status::OK();
    }
    PlantValue(*form->subquery, std::move(block), /*group=*/false);
    return BindValueConjunct(conjunct, element);
  }
  // Two scalar subqueries compared, each a direct operand: their blocks bind in the order written.
  // An uncorrelated one is a value in the slot (the memo first); with one correlated, the
  // comparison is that one's dependent join, the other a value below it, as in `corr > (q) + 0`;
  // with two, the first is a correlated value below the second's (ADR 0041's SQ5).
  if (const auto pair = AsSubqueryPair(conjunct)) {
    const std::array<const sql::SubqueryExpr*, 2> sides = {pair->first, pair->second};
    struct Dependent {
      std::size_t side = 0;
      SubqueryBlock block;
    };
    std::optional<Dependent> dependent;  // the correlated side, if one is
    for (std::size_t i = 0; i < sides.size(); ++i) {
      if (FindValue(*sides[i], /*group=*/false) != nullptr) {
        continue;
      }
      const SubqueryConjunct side{.subquery = sides[i], .other = nullptr, .negated = false};
      ARROW_ASSIGN_OR_RAISE(SubqueryBlock block, BindSubqueryBlock(side, /*having=*/false));
      if (!block.correlated) {
        PlantValue(*sides[i], std::move(block), /*group=*/false);
        continue;
      }
      if (dependent.has_value()) {
        if (SameSubquery(*sides[dependent->side], *sides[i])) {
          continue;  // one subquery on both sides: its join's column is both
        }
        // The first a value in the slot, in the order written, which the second's comparison
        // reads through the memo; the consumer proof passes the upper join to its filter.
        PlantValue(*sides[dependent->side], std::move(dependent->block), /*group=*/false);
      }
      dependent = Dependent{.side = i, .block = std::move(block)};
    }
    if (!dependent.has_value()) {
      return BindValueConjunct(conjunct, element);
    }
    if (padded_unit_.has_value()) {
      return Reject(
          Rejection{.span = sides[dependent->side]->op_span,
                    .message = std::format("a correlated subquery in the ON of a join inside a "
                                           "{} JOIN's left input is not supported",
                                           ToString(units_[*padded_unit_].kind))});
    }
    const auto& comparison = std::get<sql::BinaryExpr>(conjunct);
    const SubqueryConjunct correlated_form{
        .subquery = sides[dependent->side],
        .other = dependent->side == 0 ? &*comparison.right : &*comparison.left,
        .negated = false};
    return JoinSubquery(
        conjunct, correlated_form, /*having=*/false,
        [this](const sql::Expr& e) { return BindInput(e); }, std::move(dependent->block));
  }
  if (HoldsSubquery(conjunct)) {
    // A plain BETWEEN is its two comparisons, typed as DuckDB types all three values (each value
    // bound once, ADR 0041's decision 10), each then bound on its own: a half without a value goes
    // where any conjunct goes, onto a scan, say.
    if (const auto* between = std::get_if<sql::BetweenExpr>(&conjunct);
        between != nullptr && !between->negated) {
      const auto bind = [this](const sql::Expr& e) { return BindInput(e); };
      ARROW_RETURN_NOT_OK(CheckBetweenTypes(*between, bind));
      const std::optional<LogicalType> folded = BetweenType(*between, bind, options_.trace);
      for (const sql::Expr& comparison : BetweenComparisons(*between)) {
        const WrittenScope written(*this, comparison, WrittenComparison{.folded_type = folded});
        ARROW_RETURN_NOT_OK(HoldsSubquery(comparison) ? BindValueConjunct(comparison, element)
                                                      : BindConjunct(comparison, element));
      }
      return arrow::Status::OK();
    }
    return BindValueConjunct(conjunct, element);
  }
  return BindConjunct(conjunct, element);
}

// One element of WHERE or of an inner ON: its conjuncts, with what every branch of a top-level OR
// shares factored out first (ADR 0022's OR factoring), each then routed by BindRowConjunct.
arrow::Status Binder::BindElement(const sql::Expr& element,
                                  const std::vector<const sql::Expr*>& siblings) {
  std::vector<sql::Box<sql::Expr>> owned;  // keeps the rewrite's expressions alive
  std::vector<FactoredConjunct> conjuncts;
  FactorSharedConjuncts(element, siblings, owned, conjuncts, options_.trace);
  if (auto* trace = options_.trace; trace != nullptr && trace->WantsDecisions()) {
    const auto implied = std::ranges::count(conjuncts, true, &FactoredConjunct::implied);
    const auto dropped = std::ranges::count(conjuncts, true, &FactoredConjunct::bind_only);
    // Each owned expression is either a residual OR or an implied IN list.
    const bool shared = std::ssize(owned) > implied || dropped != 0;
    if (shared || implied != 0) {
      trace->Decision(
          "binding", "factor_or", TraceOutcome::kApplied,
          shared ? "shared_conjuncts" : "implied_lists",
          {{"conjuncts", conjuncts.size()}, {"implied_lists", implied}, {"bind_only", dropped}});
    } else if (std::ranges::any_of(conjuncts, [](const FactoredConjunct& entry) {
                 const auto* binary = std::get_if<sql::BinaryExpr>(entry.expr);
                 return binary != nullptr && binary->op == sql::BinaryOp::kOr;
               })) {
      trace->Decision("binding", "factor_or", TraceOutcome::kUnchanged, "no_shared_conjuncts");
    }
  }
  // In the order they are written, so that the error reported is the element's first, as it is
  // without the rewrite and as it is in DuckDB.
  for (const FactoredConjunct& conjunct : conjuncts) {
    if (conjunct.bind_only) {
      // An OR its shared conjuncts imply contributes nothing to the plan, but it is still bound, so
      // that a bind error inside a dropped branch is still that error (ADR 0022): as a dry run,
      // which binds each subquery's block for its errors and plants nothing (ADR 0041's decision
      // 10). BindBool resolves and types every operand, and the result goes without a trace (the
      // sub-blocks mint ids that nothing uses).
      dry_run_ = true;
      const arrow::Result<Typed> dropped = BindBool(
          *conjunct.expr, [this](const sql::Expr& e) { return BindInput(e); },
          /*input=*/true);
      dry_run_ = false;  // restored on the error path too, before the status propagates
      if (options_.trace != nullptr) {
        options_.trace->Decision("binding", "factor_or",
                                 dropped.ok() ? TraceOutcome::kSkipped : TraceOutcome::kFailed,
                                 "bind_only");
      }
      ARROW_RETURN_NOT_OK(dropped.status());
      continue;
    }
    ARROW_RETURN_NOT_OK(BindRowConjunct(*conjunct.expr, element.span()));
  }
  return arrow::Status::OK();
}

// Whether a sub-plan returns exactly one row however the data falls: an aggregate without groups,
// under the Projects and Computes over it -- not a HAVING (a Filter), a LIMIT or an OFFSET, each of
// which can leave none, and not a Scan.
bool ExactlyOneRow(const LogicalNode& node) {
  if (std::holds_alternative<AggregateNode>(node)) {
    return true;
  }
  if (const auto* project = std::get_if<ProjectNode>(&node)) {
    return ExactlyOneRow(*project->input);
  }
  if (const auto* compute = std::get_if<ComputeNode>(&node)) {
    return ExactlyOneRow(*compute->input);
  }
  return false;
}

// The order the relations of every block join in: OrderJoins picks it from footer statistics (its
// cost search, or the greedy left-deep rule beyond kSearchRelations), crossing the relations no key
// connects (ADR 0040), and those of exactly one row join above as one-row joins. A unit's
// inputs are ordered before the block that holds the unit, since its estimate stands in for the
// unit's rows there.
arrow::Status Binder::OrderRelations() { return OrderBlock(0); }

// A relation a one-row join can append (JoinNode kOneRow: no key, no residual, exactly one row on
// its right): a derived table or a CTE reference whose sub-plan has exactly one row, that no key,
// no residual and no condition of this block reads. A condition routed to it could leave it with
// no row, which the join would report as a planner bug.
bool Binder::JoinsAsOneRow(std::size_t b, std::size_t i) const {
  const JoinBlock& block = blocks_[b];
  const std::size_t r = block.relations[i];
  const Relation& relation = relations_[r];
  const auto decide = [&](bool eligible, std::string_view reason) {
    if (auto* trace = options_.trace; trace != nullptr && trace->WantsDecisions()) {
      trace->Decision("binding", "one_row_input",
                      eligible ? TraceOutcome::kApplied : TraceOutcome::kRejected, reason,
                      {{"join_block", b}, {"local_input", i}, {"relation", r}});
    }
    return eligible;
  };
  if (relation.unit.has_value()) {
    return decide(false, "outer_join");
  }
  if (!relation.scan_filter.empty() || !relation.where_exprs.empty() ||
      !relation.input_filter.empty() || !relation.join_key_exprs.empty() ||
      !relation.semi_joins.empty()) {
    return decide(false, "input_conditions");
  }
  if (std::ranges::any_of(block.edges, [i](const JoinEdge& e) { return e.a == i || e.b == i; })) {
    return decide(false, "join_key");
  }
  if (std::ranges::any_of(block.residuals, [i](const Residual& residual) {
        return std::ranges::contains(residual.relations, i);
      })) {
    return decide(false, "residual");
  }
  const bool one = ExactlyOneRow(*scope_.bindings()[r].Node());
  return decide(one, one ? "global_aggregate" : "cardinality_unproved");
}

std::vector<JoinStep> Binder::OrderConnectedBlock(std::size_t b) const {
  const JoinBlock& block = blocks_[b];
  const auto order = [&](std::string_view reason, JoinCostInputs inputs = {}) {
    if (auto* trace = options_.trace;
        trace != nullptr && trace->WantsDecisions() && block.relations.size() > 1) {
      trace->Decision("binding", "residual_cost",
                      inputs.comparisons.empty() ? TraceOutcome::kSkipped : TraceOutcome::kApplied,
                      reason,
                      {{"join_block", b},
                       {"inputs", block.relations.size()},
                       {"residuals", block.residuals.size()},
                       {"comparisons", inputs.comparisons.size()},
                       {"columns", inputs.columns.size()},
                       {"limit", kSearchRelations}});
    }
    return OrderJoins(block.stats, block.edges, options_.build_side_ratio, options_.join_order,
                      inputs, options_.trace, b);
  };
  // Begin with flat projection blocks, where every output dependency is available here.
  if (options_.join_order == JoinOrderSearch::kGreedy || UsesDPhyp(options_.join_order)) {
    return order(options_.join_order == JoinOrderSearch::kGreedy ? "greedy" : "post_unnesting");
  }
  if (block.relations.size() < 3 || block.relations.size() > kSearchRelations) {
    return order("input_count");
  }
  if (block.residuals.empty()) {
    return order("no_residual");
  }
  if (shape_ != Shape::kProjection || !units_.empty()) {
    return order(shape_ != Shape::kProjection ? "aggregation" : "outer_join");
  }
  if (!block.slot.empty() || !row_tail_.empty()) {
    return order("subquery_slot");
  }
  if (!windows_.empty() || !correlated_filter_.empty()) {
    return order(!windows_.empty() ? "window" : "correlated_filter");
  }

  std::vector<RelationSet> comparisons;
  for (const Residual& residual : block.residuals) {
    const auto* test = std::get_if<PredicateExpr>(&residual.expr->node);
    if (test != nullptr && test->predicate.kind == Predicate::Kind::kCompareColumns &&
        test->predicate.op != CompareOp::kEq && test->predicate.op != CompareOp::kNe) {
      RelationSet relations;
      for (const std::size_t r : residual.relations) {
        relations.set(r);
      }
      comparisons.push_back(relations);
    }
  }
  if (comparisons.empty()) {
    return order("no_inequality");
  }

  std::vector<JoinCostColumn> columns;
  std::unordered_map<ColumnId, std::size_t> positions;
  const auto remember = [&](ColumnId id, std::size_t relation,
                            LogicalType type) -> JoinCostColumn& {
    const auto [entry, inserted] = positions.try_emplace(id, columns.size());
    if (inserted) {
      // Use a fixed 32-byte budgeting weight for VARCHAR payload without length statistics.
      const int64_t bits = ToArrow(type)->bit_width();
      columns.push_back({.relation = relation, .bytes = bits > 0 ? (bits + 7) / 8 : 32});
    }
    return columns[entry->second];
  };
  const auto bound_column = [&](ColumnId id) -> JoinCostColumn* {
    const auto location = scope_.Find(id);
    if (!location.has_value()) {
      return nullptr;  // a value computed above the joins
    }
    const BindingColumn& column = scope_.bindings()[location->binding].columns()[location->column];
    // Without outer units, the join block follows the binding order.
    return column.type ? &remember(id, location->binding, *column.type) : nullptr;
  };
  const auto live_above = [&](ColumnId id) {
    if (JoinCostColumn* column = bound_column(id)) {
      column->needed_above = true;
    }
  };
  for (const BoundColumn& column : select_.columns) {
    live_above(column.id);
  }
  for (const SortKey& key : sort_keys_) {
    live_above(key.column.id);
  }
  std::vector<ColumnId> reads;
  for (const auto* layer : {&input_exprs_, &post_exprs_}) {
    for (const ExprPtr& expr : *layer) {
      CollectColumnIds(*expr, reads);
    }
  }
  for (const ColumnId id : reads) {
    live_above(id);
  }

  for (const JoinEdge& edge : block.edges) {
    RelationSet use;
    use.set(edge.a).set(edge.b);
    remember(edge.a_key, edge.a, block.key_columns.at(edge.a_key).type).uses.push_back(use);
    remember(edge.b_key, edge.b, block.key_columns.at(edge.b_key).type).uses.push_back(use);
  }
  for (const Residual& residual : block.residuals) {
    RelationSet use;
    for (const std::size_t r : residual.relations) {
      use.set(r);
    }
    reads.clear();
    CollectColumnIds(*residual.expr, reads);
    for (const ColumnId id : reads) {
      if (JoinCostColumn* column = bound_column(id)) {
        column->uses.push_back(use);
      }
    }
  }
  return order("comparison_and_width", {.comparisons = comparisons, .columns = columns});
}

bool OverlapInteger(const arrow::DataType& type) {
  return type.id() == arrow::Type::INT32 || type.id() == arrow::Type::INT64;
}

int64_t OverlapValue(const arrow::Array& array, int64_t row) {
  return array.type_id() == arrow::Type::INT32
             ? static_cast<const arrow::Int32Array&>(array).Value(row)
             : static_cast<const arrow::Int64Array&>(array).Value(row);
}

// Refine the first join in a fact-led chain. Only the small dimension is read. The estimate
// assumes integer keys are evenly distributed within each fact part's range.
std::optional<int64_t> Binder::EstimateKeyOverlap(const JoinBlock& block, const JoinStep& step) {
  const std::size_t fact = block.relations[step.left.index];
  const std::size_t dimension = block.relations[step.right.index];
  const auto reject = [&](std::string_view reason, int64_t rows = -1, int64_t parts = -1) {
    if (auto* trace = options_.trace; trace != nullptr && trace->WantsDecisions()) {
      trace->Decision("statistics", "key_overlap", TraceOutcome::kRejected, reason,
                      {{"fact", fact},
                       {"dimension", dimension},
                       {"estimate", -1},
                       {"rows", rows},
                       {"parts", parts}});
    }
    return std::nullopt;
  };
  const auto* probe = std::get_if<TableSource>(&scope_.bindings()[fact].source());
  const auto* build = std::get_if<TableSource>(&scope_.bindings()[dimension].source());
  const Relation& fact_relation = relations_[fact];
  const Relation& dim = relations_[dimension];
  // Bound decoded columns and per-row comparisons as well as rows and parts.
  constexpr std::size_t kMaxOverlapPredicates = 8;
  if (probe == nullptr || build == nullptr || !fact_relation.scan_filter.empty() ||
      !fact_relation.where_exprs.empty() || !fact_relation.input_filter.empty() ||
      dim.scan_filter.empty() || !dim.where_exprs.empty() || !dim.input_filter.empty()) {
    return reject("unsupported_input_filters");
  }
  if (dim.scan_filter.size() > kMaxOverlapPredicates) {
    return reject("too_many_filters");
  }
  const JoinEdge& edge = block.edges[step.edges.front()];
  const bool a_is_fact = edge.a == step.left.index;
  const auto probe_key = scope_.Find(a_is_fact ? edge.a_key : edge.b_key);
  const auto build_key = scope_.Find(a_is_fact ? edge.b_key : edge.a_key);
  if (!probe_key.has_value() || !build_key.has_value() || probe_key->binding != fact ||
      build_key->binding != dimension) {
    return reject("nonlocal_keys");
  }
  const int probe_field = Narrow<int>(probe_key->column);
  const int build_field = Narrow<int>(build_key->column);
  if (!OverlapInteger(*probe->table->schema()->field(probe_field)->type()) ||
      !OverlapInteger(*build->table->schema()->field(build_field)->type())) {
    return reject("unsupported_key_type");
  }
  OverlapLookup lookup{.table = build->table, .key = build_field};
  for (const Predicate& filter : dim.scan_filter) {
    const auto* value = std::get_if<Int128>(&filter.constant.value);
    if (filter.kind != Predicate::Kind::kCompare || filter.op != CompareOp::kEq ||
        !filter.column.has_value() || value == nullptr) {
      return reject("requires_integer_equality");
    }
    const auto column = scope_.Find(filter.column->id);
    if (!column.has_value() || column->binding != dimension) {
      return reject("nonlocal_keys");
    }
    const int field = Narrow<int>(column->column);
    if (!OverlapInteger(*build->table->schema()->field(field)->type())) {
      return reject("unsupported_key_type");
    }
    lookup.equalities.emplace_back(field, *value);
  }
  std::ranges::sort(lookup.equalities);
  auto duplicates = std::ranges::unique(lookup.equalities);
  lookup.equalities.erase(duplicates.begin(), duplicates.end());
  constexpr int64_t kMaxProbeParts = 4096;
  const int64_t probe_parts = probe->table->num_parts();
  const int64_t build_parts = build->table->num_parts();
  const int64_t rows = build->table->exact_row_count().value_or(0);
  if (probe_parts <= build_parts || probe_parts > kMaxProbeParts) {
    return reject("probe_part_count", rows, probe_parts);
  }
  auto* selected = estimates_.FindOverlap(lookup);
  const bool cached = selected != nullptr;
  if (!cached) {
    const auto scan =
        estimates_.ReserveOverlapScan(rows, build_parts, UsesDPhyp(options_.join_order));
    if (scan != RowEstimates::OverlapScan::kReserved) {
      return reject(
          scan == RowEstimates::OverlapScan::kDeferred ? "overlap_scan_deferred" : "scan_budget",
          rows, build_parts);
    }
    // Request each field once, even when the join key itself is filtered.
    std::vector<int> fields{build_field};
    std::vector<std::pair<std::size_t, Int128>> tests;
    for (const auto& [field, value] : lookup.equalities) {
      if (field != build_field && field != fields.back()) {
        fields.push_back(field);
      }
      tests.emplace_back(field == build_field ? 0 : fields.size() - 1, value);
    }
    auto storage =
        arrow::AllocateResizableBuffer(rows * Narrow<int64_t>(sizeof(int64_t)), options_.bind_pool);
    if (!storage.ok()) {
      return reject("allocation_failed", rows, build_parts);
    }
    auto* keys = (*storage)->mutable_data_as<int64_t>();
    auto* end = keys;
    auto scans = std::make_shared<ScanContext>();
    int64_t remaining = rows;
    for (int64_t part = 0; part < build_parts; ++part) {
      auto reader = build->table->ScanPart(part, fields, 4096, options_.bind_pool, scans);
      if (!reader.ok()) {
        return reject("scan_failed", rows, build_parts);
      }
      for (;;) {
        auto batch = (*reader)->Next();
        if (!batch.ok() || (*batch != nullptr && (*batch)->num_rows() > remaining)) {
          return reject(batch.ok() ? "row_count_mismatch" : "read_failed", rows, build_parts);
        }
        if (*batch == nullptr) {
          break;
        }
        const auto& columns = (*batch)->columns();
        if (columns.size() != fields.size()) {
          return reject("schema_mismatch", rows, build_parts);
        }
        for (std::size_t j = 0; j < fields.size(); ++j) {
          const auto& type = build->table->schema()->field(fields[j])->type();
          if (!columns[j]->type()->Equals(*type)) {
            return reject("schema_mismatch", rows, build_parts);
          }
        }
        remaining -= (*batch)->num_rows();
        const arrow::Array& join_keys = *columns.front();
        for (int64_t i = 0; i < (*batch)->num_rows(); ++i) {
          if (join_keys.IsValid(i) && std::ranges::all_of(tests, [&](const auto& test) {
                const auto& values = *columns[test.first];
                return values.IsValid(i) && OverlapValue(values, i) == test.second;
              })) {
            *end++ = OverlapValue(join_keys, i);
          }
        }
      }
    }
    if (remaining != 0 || !scans->Finish(options_.bind_pool).ok()) {
      return reject(remaining != 0 ? "row_count_mismatch" : "finish_failed", rows, build_parts);
    }
    std::ranges::sort(keys, end);
    if (std::ranges::adjacent_find(keys, end) != end) {
      return reject("duplicate_keys", rows, build_parts);
    }

    // A slice would keep the full scan allocation charged during later lookups.
    // A zero-size buffer still records a successful selection of no keys.
    const int64_t bytes = Narrow<int64_t>(end - keys) * Narrow<int64_t>(sizeof(int64_t));
    if (!(*storage)->Resize(bytes, /*shrink_to_fit=*/true).ok()) {
      return reject("allocation_failed", rows, build_parts);
    }
    selected = estimates_.CacheOverlap(std::move(lookup), std::move(*storage));
  }
  const auto estimate = selected->Estimate(probe->table, probe_field, probe_parts);
  if (!estimate.rejection.empty()) {
    return reject(estimate.rejection, rows, probe_parts);
  }
  const auto result = estimate.rows;
  if (auto* trace = options_.trace; trace != nullptr && trace->WantsDecisions()) {
    const std::string_view source = cached ? "cached_keys" : "bounded_read";
    trace->Decision("statistics", "key_overlap",
                    result ? TraceOutcome::kApplied : TraceOutcome::kRejected,
                    result ? source : "estimate_overflow",
                    {{"fact", fact},
                     {"dimension", dimension},
                     {"estimate", result.value_or(-1)},
                     {"rows", rows},
                     {"parts", build_parts},
                     {"probe_parts", probe_parts}});
  }
  return result;
}

// A residual can change every estimate above the join that evaluates it. Only price the
// last build, and only if every residual still needs that step's right input. No predicate
// is moved. The ordinary chain checks below still apply to the entire prefix.
bool Binder::CanRefineResidualLookup(const JoinBlock& block) const {
  if (block.steps.size() < 2 || options_.build_side_ratio != kBuildSideRatio ||
      !CanReorderResultGroups()) {
    return false;
  }
  const auto& last = block.steps.back();
  if (last.right.step || last.build != BuildSide::kLeft || last.edges.size() != 1 ||
      !std::ranges::all_of(block.residuals, [&](const Residual& residual) {
        return std::ranges::contains(residual.relations, last.right.index) &&
               IsDeterministic(residual.expr);
      })) {
    return false;
  }
  const auto table = [&](std::size_t index) {
    return std::get_if<TableSource>(&scope_.bindings()[block.relations[index]].source());
  };
  const auto* lookup = table(last.right.index);
  if (lookup == nullptr) {
    return false;
  }
  // A full key domain suggests few duplicates. It is a cost hint, never a uniqueness proof.
  const auto& edge = block.edges[last.edges.front()];
  const auto domain = edge.a == last.right.index ? edge.a_domain : edge.b_domain;
  if (!domain || *domain <= 0 || domain != lookup->table->exact_row_count() ||
      domain != block.stats[last.right.index].rows) {
    return false;
  }
  // Follow the actual probe, which may have stopped streaming the original fact scan.
  auto probe = last.left;
  while (probe.step) {
    const auto& step = block.steps[probe.index];
    probe = step.build == BuildSide::kLeft ? step.right : step.left;
  }
  const auto* source = table(probe.index);
  const int64_t parts = lookup->table->num_parts();
  return source != nullptr && parts > 0 && source->table->num_parts() > parts;
}

void Binder::RefineBuildSides(JoinBlock& block) {
  const auto skip = [&](std::string_view reason, std::size_t i = 0, int64_t left = -1,
                        int64_t right = -1) {
    if (auto* trace = options_.trace;
        trace != nullptr && trace->WantsDecisions() && !block.steps.empty()) {
      trace->Decision("binding", "refine_build", TraceOutcome::kSkipped, reason,
                      {{"join", i},
                       {"steps", block.steps.size()},
                       {"left_rows", left},
                       {"right_rows", right},
                       {"build_ratio", options_.build_side_ratio}});
    }
  };
  const bool residual_lookup = !block.residuals.empty();
  if (!units_.empty() || (residual_lookup && !CanRefineResidualLookup(block))) {
    skip(!units_.empty() ? "outer_join" : "residual");
    return;
  }
  if (block.steps.size() < 2) {
    skip("single_join");
    return;
  }
  const JoinStep& first = block.steps.front();
  if (first.estimate <= 0) {
    skip("empty_first_join");
    return;
  }
  if (first.left.step) {
    skip("composite_probe");
    return;
  }
  const std::size_t fact = first.left.index;
  const auto* probe = std::get_if<TableSource>(&scope_.bindings()[block.relations[fact]].source());
  if (probe == nullptr) {
    skip("derived_probe");
    return;
  }
  for (std::size_t i = 0; i < block.steps.size(); ++i) {
    const JoinStep& step = block.steps[i];
    if (step.right.step || step.edges.size() != 1 || step.left.step != (i != 0) ||
        (i != 0 && step.left.index != i - 1)) {
      skip(step.edges.size() != 1 ? "key_count" : "not_left_deep", i);
      return;
    }
    const JoinEdge& edge = block.edges[step.edges.front()];
    // The final lookup may join through a dimension. Its divisor is never used to
    // estimate the input to another build.
    const bool terminal = residual_lookup && i + 1 == block.steps.size();
    if (edge.null_equal || (!terminal && edge.a != fact && edge.b != fact)) {
      skip(edge.null_equal ? "null_equal" : "not_fact_key", i);
      return;
    }
  }

  // The domain divisor can price the first join against the full dimension even
  // when the fact keys occupy only a small fraction of it. Consider a more distant
  // decision if using the fact domain instead could reverse it.
  const JoinEdge& first_edge = block.edges[first.edges.front()];
  const bool fact_left = first_edge.a == fact;
  const int64_t fact_domain = (fact_left ? first_edge.a_domain : first_edge.b_domain).value_or(0);
  const int64_t dim_domain = (fact_left ? first_edge.b_domain : first_edge.a_domain).value_or(0);
  // Reapply each divisor in order. Scaling a one-row floor would lose the
  // selectivity of later joins. Only propagate through known input sizes.
  std::vector<int64_t> rows;
  const auto propagate = [&](int64_t initial) {
    rows.clear();
    rows.reserve(block.steps.size());
    rows.push_back(initial);
    for (std::size_t i = 1; i < block.steps.size(); ++i) {
      const auto& step = block.steps[i];
      const auto right = block.stats[step.right.index].rows;
      if (!right || *right < 0) {
        break;
      }
      rows.push_back(JoinRowsOf(block.edges, rows.back(), *right, step.edges));
    }
  };
  // A single close or skewed decision justifies the read. Its result also
  // applies to earlier joins that could not justify the read on their own.
  struct Candidate {
    std::size_t index;
    int64_t dimension_rows;
  };
  std::vector<Candidate> candidates;
  bool needs_read = false;
  const std::size_t begin = residual_lookup ? block.steps.size() - 1 : 1;
  for (std::size_t i = begin; i < block.steps.size(); ++i) {
    const JoinStep& step = block.steps[i];
    if (step.build != BuildSide::kLeft) {
      skip("already_build_right", i);
      continue;
    }
    const int64_t left = block.steps[i - 1].estimate;
    const int64_t right = block.stats[step.right.index].rows.value_or(0);
    if (left <= 0 || right <= 0) {
      skip("nonpositive_rows", i, left, right);
      continue;
    }
    const auto* dimension =
        std::get_if<TableSource>(&scope_.bindings()[block.relations[step.right.index]].source());
    if (dimension == nullptr || dimension->table->num_parts() >= probe->table->num_parts()) {
      skip(dimension == nullptr ? "derived_dimension" : "dimension_part_count", i, left, right);
      continue;
    }
    const auto dimension_rows = dimension->table->exact_row_count();
    if (!dimension_rows.has_value() || *dimension_rows < right) {
      skip("invalid_dimension_rows", i, left, right);
      continue;
    }
    // Unique selected keys can match at most the entire fact table. JoinRowsOf
    // is monotone, including its floor and saturation. Avoid requesting a read
    // (and abandoning a provisional order) if even this upper bound falls short.
    if (rows.empty()) {
      propagate(probe->table->exact_row_count().value_or(std::numeric_limits<int64_t>::max()));
    }
    if (i > rows.size()) {
      skip("unknown_intermediate", i, left, right);
      break;
    }
    if (rows[i - 1] < Int128{*dimension_rows} * 2) {
      skip("insufficient_maximum", i, left, right);
      continue;
    }
    candidates.push_back({.index = i, .dimension_rows = *dimension_rows});
    const bool close = Int128{right} * 100 <= Int128{left} * options_.build_side_ratio * 2;
    const bool skew = fact_domain > 0 && Int128{left} * dim_domain >= Int128{right} * fact_domain;
    needs_read = needs_read || close || skew;
  }
  if (!needs_read) {
    for (const auto& candidate : candidates) {
      const auto i = candidate.index;
      skip("outside_ratio", i, block.steps[i - 1].estimate,
           block.OperandRows(block.steps[i].right));
    }
    return;
  }
  const auto overlap = EstimateKeyOverlap(block, first);
  if (!overlap.has_value()) {
    return;
  }
  propagate(*overlap);
  bool changed = false;
  for (const auto& [i, dimension_rows] : candidates) {
    JoinStep& step = block.steps[i];
    const int64_t refined = rows[i - 1];
    const bool flip = refined >= Int128{dimension_rows} * 2;
    if (options_.trace != nullptr) {
      const std::string_view reason = residual_lookup ? "prefer_lookup" : "build_dimension";
      options_.trace->Decision("binding", "refine_build",
                               flip ? TraceOutcome::kApplied : TraceOutcome::kUnchanged,
                               flip ? reason : "insufficient_margin",
                               {{"join", i},
                                {"left_rows", block.steps[i - 1].estimate},
                                {"right_rows", block.OperandRows(step.right)},
                                {"refined_rows", refined},
                                {"dimension_rows", dimension_rows}});
    }
    if (flip && residual_lookup) {
      // The residual's selectivity is unknown. Keep the estimates above it and the
      // original tree for the retry, including all earlier build choices.
      block.prefer_lookup_build = true;
    } else if (flip) {
      step.build = BuildSide::kRight;
      changed = true;
    }
  }
  // Expose the new estimates to downstream joins only when a build changed.
  if (changed) {
    for (std::size_t i = 0; i < rows.size(); ++i) {
      block.steps[i].estimate = rows[i];
    }
  }
}

// Apply full-tuple uniqueness before an enclosing block or semi-join pushdown
// reads this block's estimate. Keep the chosen tree and reprice affected parents
// in dependency order.
void Binder::CapIntersectionJoins(JoinBlock& block) const {
  RelationSet revised;
  const auto changed = [&](const JoinOperand& input) {
    return input.step && revised.test(input.index);
  };
  for (std::size_t k = 0; k < block.steps.size(); ++k) {
    JoinStep& step = block.steps[k];
    const int64_t left_rows = block.OperandRows(step.left);
    const int64_t right_rows = block.OperandRows(step.right);
    const int64_t original = step.estimate;
    if ((changed(step.left) || changed(step.right)) && left_rows >= 0 && right_rows >= 0) {
      step.estimate = JoinRowsOf(block.edges, left_rows, right_rows, step.edges, options_.trace);
      step.build =
          ChooseBuildSide(left_rows, right_rows, options_.build_side_ratio, options_.trace);
    }
    const auto cap = [&](const JoinOperand& input, int64_t other_rows) {
      if (input.step || step.edges.empty() || other_rows < 0 || other_rows >= step.estimate) {
        return;
      }
      const auto relation = block.relations[input.index];
      if (relations_[relation].unit) {
        return;
      }
      // Local filters and semi joins only remove rows. A computed key has a
      // fresh ID, so it cannot stand in for a column of the bound source.
      const auto* source = std::get_if<PlanSource>(&scope_.bindings()[relation].source());
      if (source != nullptr) {
        RelationSet leaf;
        leaf.set(input.index);
        const auto keys = block.StepKeys(step, leaf);
        if (MatchesDistinctIntersection(*source->root, keys, /*left=*/true)) {
          step.estimate = other_rows;
        }
      }
    };
    cap(step.left, right_rows);
    cap(step.right, left_rows);
    revised.set(k, step.estimate != original);
  }
}

arrow::Status Binder::OrderBlock(std::size_t b) {
  // Every unit's own inputs first: its estimate stands in for the unit's rows in this block.
  for (const std::size_t r : blocks_[b].relations) {
    if (const std::optional<std::size_t> u = relations_[r].unit) {
      ARROW_RETURN_NOT_OK(OrderBlock(units_[*u].left));
      ARROW_RETURN_NOT_OK(OrderBlock(units_[*u].right));
    }
  }
  JoinBlock& block = blocks_[b];
  block.stats.clear();
  block.stats.reserve(block.relations.size());
  for (const std::size_t r : block.relations) {
    block.stats.push_back(JoinRelation{.rows = RelationEstimate(r)});
    if (options_.trace != nullptr) {
      const auto rows = block.stats.back().rows;
      std::string_view source = "unknown_rows";
      if (rows.has_value()) {
        if (relations_[r].unit) {
          source = "outer_join";
        } else if (!relations_[r].scan_filter.empty()) {
          source = "filtered_input";
        } else {
          source = std::holds_alternative<TableSource>(scope_.bindings()[r].source())
                       ? "footer_rows"
                       : "derived_input";
        }
      }
      options_.trace->Decision("statistics", "input_rows",
                               rows ? TraceOutcome::kApplied : TraceOutcome::kSkipped, source,
                               {{"relation", r},
                                {"local_input", block.stats.size() - 1},
                                {"join_block", b},
                                {"rows", rows.value_or(-1)}});
    }
  }
  block.root = 0;
  block.one_row.clear();
  if (!FirstUnconnected(block.stats.size(), block.edges).has_value()) {
    block.steps = OrderConnectedBlock(b);
    RefineBuildSides(block);
    CapIntersectionJoins(block);
    return arrow::Status::OK();
  }
  // A cross product (ADR 0040). A relation no key connects that joins as one row (JoinsAsOneRow)
  // joins above the core, in FROM order, as a one-row join; every other relation is in the core,
  // which OrderJoins orders with cross steps where no key connects its parts. The seed is the first
  // relation that does not join as one row, or the first relation when they all do.
  const std::size_t n = block.relations.size();
  std::vector<bool> one_row(n);
  for (std::size_t i = 0; i < n; ++i) {
    one_row[i] = JoinsAsOneRow(b, i);
  }
  const auto seed_at = std::ranges::find(one_row, false);
  const std::size_t seed =
      seed_at == one_row.end() ? 0 : Narrow<std::size_t>(seed_at - one_row.begin());
  std::vector<bool> reached(n, false);
  reached[seed] = true;
  for (bool grew = true; grew;) {
    grew = false;
    for (const JoinEdge& edge : block.edges) {
      if (reached[edge.a] != reached[edge.b]) {
        reached[edge.a] = true;
        reached[edge.b] = true;
        grew = true;
      }
    }
  }
  for (std::size_t i = 0; i < n; ++i) {
    if (reached[i]) {
      continue;
    }
    if (one_row[i]) {
      block.one_row.push_back(i);
    } else {
      reached[i] = true;  // a cross step of the core joins it
    }
  }
  // The core alone goes to OrderJoins, renumbered, and its steps come back in the block's numbers.
  // Every edge is the core's: a relation outside it joins as one row, which no edge touches.
  std::vector<std::size_t> core;
  std::vector<std::size_t> index_in_core(n, 0);
  for (std::size_t i = 0; i < n; ++i) {
    if (reached[i]) {
      index_in_core[i] = core.size();
      core.push_back(i);
    }
  }
  std::vector<JoinRelation> stats;
  stats.reserve(core.size());
  for (const std::size_t i : core) {
    stats.push_back(block.stats[i]);
  }
  std::vector<JoinEdge> edges = block.edges;
  for (JoinEdge& edge : edges) {
    edge.a = index_in_core[edge.a];
    edge.b = index_in_core[edge.b];
  }
  if (options_.trace != nullptr) {
    options_.trace->Decision("binding", "disconnected_inputs", TraceOutcome::kApplied,
                             "separate_components",
                             {{"join_block", b},
                              {"seed", seed},
                              {"core", core.size()},
                              {"one_row", block.one_row.size()}});
  }
  block.steps = OrderJoins(stats, edges, options_.build_side_ratio, options_.join_order, {},
                           options_.trace, b);
  for (JoinStep& step : block.steps) {
    for (JoinOperand* operand : {&step.left, &step.right}) {
      if (!operand->step) {
        operand->index = core[operand->index];
      }
    }
  }
  block.root = seed;
  CapIntersectionJoins(block);
  return arrow::Status::OK();
}

// The rows of relation `r`, estimated: a binding's own, after the conjuncts routed to it
// (FilteredRelationRows), and for an outer join unit its inputs joined as an inner join, but never
// below its left input's rows, since every left row yields one (ADR 0022's join-order rule 3).
std::optional<int64_t> Binder::RelationEstimate(std::size_t r) const {
  const std::optional<std::size_t> unit = relations_[r].unit;
  if (!unit.has_value()) {
    return FilteredRelationRows(r);
  }
  return UnitEstimate(*unit, BlockEstimate(units_[*unit].left), BlockEstimate(units_[*unit].right));
}

// The rows an outer join unit outputs, estimated: like an inner join of its inputs, by join-order
// rule 3 over the unit's own keys, but never below its left input's rows, since every left row
// yields one, matched or padded.
std::optional<int64_t> Binder::UnitEstimate(std::size_t u, std::optional<int64_t> left,
                                            std::optional<int64_t> right) const {
  const Unit& unit = units_[u];
  if (!left.has_value() || !right.has_value()) {
    return std::nullopt;
  }
  const Int128 divisor = std::max<int64_t>(unit.divisor, 1);
  const Int128 joined = Int128{*left} * Int128{*right} / divisor;
  return PaddedJoinRows(unit.kind,
                        Int128ToInt64(joined).value_or(std::numeric_limits<int64_t>::max()), *left,
                        *right);
}

// The rows of a binding's relation after the conjuncts routed to its Scan (ADR 0026): the
// binding's own rows (RelationRows), reduced once per conjunct by what the column's footer
// statistics say it keeps. Only a conjunct on a column of the binding's own table counts: one over
// a column computed above the Scan has no statistics to read, so it is left out and the estimate
// stays an upper bound, which is the side that keeps a build where it already is.
std::optional<int64_t> Binder::FilteredRelationRows(std::size_t r) const {
  const Binding& binding = scope_.bindings()[r];
  const std::optional<int64_t> rows = estimates_.Rows(binding);
  const auto* source = std::get_if<TableSource>(&binding.source());
  if (!rows.has_value() || source == nullptr || *rows < 0) {
    if (auto* trace = options_.trace;
        trace != nullptr && trace->WantsDecisions() && !relations_[r].scan_filter.empty()) {
      trace->Decision("statistics", "predicate_rows", TraceOutcome::kSkipped,
                      source == nullptr ? "derived_input" : "unknown_rows",
                      {{"relation", r},
                       {"predicates", relations_[r].scan_filter.size()},
                       {"rows", rows.value_or(-1)}});
    }
    return rows;
  }
  int64_t kept = *rows;
  for (const Predicate& predicate : relations_[r].scan_filter) {
    const auto before = kept;
    if (!predicate.column.has_value()) {  // kFalse: no column, and it keeps no row
      kept = PredicateRows(kept, predicate, ColumnRange{}, std::nullopt, options_.trace);
      if (auto* trace = options_.trace; trace != nullptr && trace->WantsDecisions()) {
        trace->Decision("statistics", "predicate_rows", TraceOutcome::kApplied, "constant_false",
                        {{"relation", r}, {"input_rows", before}, {"rows", kept}});
      }
      continue;
    }
    const std::optional<ColumnLocation> location = scope_.Find(predicate.column->id);
    if (!location.has_value() || location->binding != r) {
      if (auto* trace = options_.trace; trace != nullptr && trace->WantsDecisions()) {
        trace->Decision("statistics", "predicate_rows", TraceOutcome::kSkipped, "nonlocal_column",
                        {{"relation", r},
                         {"column_id", std::to_underlying(predicate.column->id)},
                         {"rows", kept}});
      }
      continue;  // a column this binding does not define: no statistics of ours to read
    }
    const int field = Narrow<int>(location->column);
    const auto& column = estimates_.Column(source->table, field);
    kept = PredicateRows(kept, predicate, column.range, column.domain, options_.trace);
    if (options_.trace != nullptr) {
      options_.trace->Decision("statistics", "predicate_rows", TraceOutcome::kApplied,
                               "scan_predicate",
                               {{"relation", r},
                                {"column_id", std::to_underlying(predicate.column->id)},
                                {"kind", std::to_underlying(predicate.kind)},
                                {"exact_range", column.range.exact},
                                {"domain", column.domain.value_or(-1)},
                                {"input_rows", before},
                                {"rows", kept}});
    }
  }
  return kept;
}

// The rows block `b` outputs, estimated: its last step's, which OrderJoins already saturated; for
// a block of one relation, which has no step, that relation's own (RelationEstimate).
std::optional<int64_t> Binder::BlockEstimate(std::size_t b) const {
  const JoinBlock& block = blocks_[b];
  if (!block.steps.empty()) {
    return block.steps.back().estimate;
  }
  if (block.relations.size() == 1) {
    return RelationEstimate(block.relations.front());
  }
  return std::nullopt;
}

// The first binding, in FROM order, that relation `r` holds: itself, or the first of the leftmost
// input of an outer join unit. Used for the messages and spans that name a FROM item.
std::size_t Binder::FirstBindingOf(std::size_t r) const {
  const std::optional<std::size_t> unit = relations_[r].unit;
  return unit.has_value() ? FirstBindingOf(blocks_[units_[*unit].left].relations.front()) : r;
}

// The GROUP BY keys: an expression over the table's columns (a table column first), or else the
// alias of a select item that is not an aggregate (the last item with that alias, as in DuckDB),
// or a position in the select list; duplicates are dropped. A constant (a constant item, by alias
// or position, or any other literal) is no key: it still makes the query grouped (one group if
// there is a row at all).
arrow::Status Binder::BindGroupBy() {
  clause_ = Clause::kGroupBy;
  // The key of `t`: a new one, or the earlier key of the same expression.
  const bool separate_keys = !stmt_.grouping.empty();
  const auto append = [&](const Typed& t, bool from_item) -> std::size_t {
    keys_.push_back(InputColumn(t));
    key_ids_.push_back(ids_.Next());
    key_exprs_.push_back(t.expr);
    if (separate_keys) {
      select_group_keys_.push_back(from_item);
      key_float_.push_back(t.stored_as_float);
    }
    return keys_.size() - 1;
  };
  const auto add = [&](const Typed& t, bool from_item) -> std::size_t {
    if (!separate_keys || !from_item) {
      const auto same = MatchingGroupKey(*t.expr, /*direct_only=*/separate_keys);
      if (same) {
        return *same;
      }
    }
    return append(t, from_item);
  };
  // Select item i as a key: its expression, nothing for a constant, an error for an aggregate.
  const auto item_key = [&](std::size_t i, std::string_view what,
                            SourceSpan span) -> arrow::Result<std::optional<std::size_t>> {
    const auto [kind, index] = select_.items[i];
    switch (kind) {
      case ItemKind::kAggregate:
        return BindError(std::format("GROUP BY cannot refer to the aggregate {}", what), span);
      case ItemKind::kConstant:
        return std::nullopt;
      case ItemKind::kColumn: {
        const BoundColumn& column = select_.columns[index];
        return add(ColumnLeaf(column.id, column.type, column.name, false), /*from_item=*/true);
      }
      case ItemKind::kExpression: {
        const sql::Expr& expr = *select_.exprs[index];
        if (ContainsAggregate(expr)) {
          return BindError(std::format("GROUP BY cannot refer to the aggregate {}", what), span);
        }
        ARROW_ASSIGN_OR_RAISE(const Typed t, BindInput(expr));
        if (IsConstantExpr(*t.expr)) {
          return std::nullopt;
        }
        return add(t, /*from_item=*/true);
      }
    }
    return std::nullopt;
  };
  // DuckDB replaces a second spelling of the same select item with INTEGER 42.
  // Keep the named and ordinal slots distinct so a grouping set can pad them independently.
  struct SelectGroupKeys {
    std::optional<std::size_t> named;
    std::optional<std::size_t> ordinal;
  };
  std::vector<SelectGroupKeys> select_keys;
  const auto select_key = [&](std::size_t item, std::string_view what, SourceSpan span,
                              bool named) -> arrow::Result<std::optional<std::size_t>> {
    if (select_keys.empty()) {
      select_keys.resize(select_.items.size());
    }
    auto& keys = select_keys[item];
    auto& key = named ? keys.named : keys.ordinal;
    const auto& other = named ? keys.ordinal : keys.named;
    if (key) {
      return key;
    }
    if (!other) {
      ARROW_ASSIGN_OR_RAISE(key, item_key(item, what, span));
      if (separate_keys && key) {
        if (group_key_of_item_.empty()) {
          group_key_of_item_.resize(select_.items.size());
        }
        group_key_of_item_[item] = key;
      }
      return key;
    }
    if (separate_keys) {
      const auto input = InputColumn(DuplicateGroupValue());
      // Only the literal or its named key may address this slot. A different
      // expression can fold to the same value without grouping by it.
      key = append(ColumnLeaf(input.id, input.type, input.name, false), /*from_item=*/true);
    } else {
      // The constant never splits a plain group. Compute it above grouping only
      // when a consumer references the duplicate name.
      key = other;
    }
    duplicate_group_key_ = key;
    if (named) {
      if (repeated_named_group_keys_.empty()) {
        repeated_named_group_keys_.resize(select_.items.size());
      }
      repeated_named_group_keys_[item] = key;
    }
    return key;
  };
  // One GROUP BY item's key, or std::nullopt for a constant (no key).
  const auto resolve_key =
      [&](const sql::GroupExpr& expr,
          std::string_view& source) -> arrow::Result<std::optional<std::size_t>> {
    if (const auto* lit = std::get_if<sql::Literal>(&expr)) {
      source = "position";
      ARROW_ASSIGN_OR_RAISE(const auto position, PositionOf(*lit, select_, "GROUP BY"));
      if (!position.has_value()) {
        return std::nullopt;
      }
      return select_key(*position, std::format("at position {}", *position + 1), lit->span, false);
    }
    if (const auto* ref = std::get_if<sql::ColumnRef>(&expr)) {
      source = "column";
      auto column = Resolve(*ref, nullptr, /*bare_group_key=*/true);
      if (column.ok()) {
        return add(ColumnLeaf(column->id, column->type, column->name, false), /*from_item=*/false);
      }
      const auto detail = GetSqlError(column.status());
      if (detail == nullptr || detail->kind() != SqlErrorDetail::Kind::kBind) {
        return column.status();
      }
      // A qualified name never names a select alias, as in DuckDB: its bind error stands.
      const auto alias = ref->qualifier.empty() ? FindAlias(select_, ref->name) : std::nullopt;
      if (!alias.has_value()) {
        return column.status();
      }
      source = "alias";
      return select_key(*alias, std::format("'{}'", select_.aliases[*alias].value_or("")),
                        ref->span, true);
    }
    source = "expression";
    ARROW_ASSIGN_OR_RAISE(const Typed t, BindInput(expr));
    std::vector<ColumnId> reads;
    CollectColumnIds(*t.expr, reads);
    if (reads.empty()) {
      return UnsupportedError("GROUP BY a constant expression is not supported", expr.span());
    }
    return add(t, /*from_item=*/false);
  };
  const auto key_of = [&](const sql::GroupExpr& expr) {
    const auto before = keys_.size();
    std::string_view source;
    auto key = resolve_key(expr, source);
    if (options_.trace != nullptr) {
      if (key.ok() && key->has_value()) {
        const auto index = **key;
        options_.trace->Decision("binding", "group_key", TraceOutcome::kApplied, source,
                                 {{"key_index", index},
                                  {"reused", index < before},
                                  {"duplicate_slot", duplicate_group_key_ == index},
                                  {"column_id", std::to_underlying(key_ids_[index])}});
      } else {
        options_.trace->Decision("binding", "group_key",
                                 key.ok() ? TraceOutcome::kSkipped : TraceOutcome::kFailed,
                                 key.ok() ? "constant" : source);
      }
    }
    return key;
  };
  for (const sql::GroupExpr& expr : stmt_.group_by) {
    ARROW_ASSIGN_OR_RAISE(const auto key, key_of(expr));
    constant_group_item_ = constant_group_item_ || !key.has_value();
  }
  if (stmt_.grouping.empty()) {
    return arrow::Status::OK();
  }
  // Grouping-set syntax (ADR 0038), expanded as DuckDB expands it: each item gives a list of sets
  // -- a key one set of itself, a composite (a, b) one set of its keys, () the empty set,
  // ROLLUP (e1, ..., en) its prefixes from () to all n, GROUPING SETS (...) its elements' lists one
  // after another -- and the items combine as a cross product, earlier items varying slowest.
  // Duplicate sets stay. A constant is no key, so it is refused anywhere in grouping-set syntax:
  // DuckDB groups by it, NULL in the sets without it, or in every set beside them.
  const auto keys_of = [&](const sql::GroupingElement& element,
                           std::string_view where) -> arrow::Result<std::vector<std::size_t>> {
    std::vector<std::size_t> keys;
    for (const sql::Expr& expr : element.exprs) {
      ARROW_ASSIGN_OR_RAISE(const auto key, key_of(expr));
      if (!key.has_value()) {
        return UnsupportedError(std::format("a constant {} is not supported", where), expr.span());
      }
      keys.push_back(*key);
    }
    return keys;
  };
  using SetList = std::vector<std::vector<std::size_t>>;
  const auto normalized = [](std::vector<std::size_t> set) {
    std::ranges::sort(set);
    const auto [first, last] = std::ranges::unique(set);
    set.erase(first, last);
    return set;
  };
  // A std::function rather than a lambda with an explicit object parameter: GCC 15 crashes on that
  // one's recursive call (an internal compiler error).
  std::function<arrow::Result<SetList>(const sql::GroupingElement&, std::string_view)> expand;
  expand = [&](const sql::GroupingElement& element,
               std::string_view where) -> arrow::Result<SetList> {
    switch (element.kind) {
      case sql::GroupingElement::Kind::kExpr:
      case sql::GroupingElement::Kind::kRow:
      case sql::GroupingElement::Kind::kEmpty: {
        ARROW_ASSIGN_OR_RAISE(auto keys,
                              keys_of(element, element.kind == sql::GroupingElement::Kind::kRow
                                                   ? "in a composite grouping set"
                                                   : where));
        return SetList{normalized(std::move(keys))};
      }
      case sql::GroupingElement::Kind::kRollup: {
        SetList sets = {{}};
        std::vector<std::size_t> prefix;
        for (const sql::GroupingElement& inner : element.elements) {
          ARROW_ASSIGN_OR_RAISE(const auto keys, keys_of(inner, "in ROLLUP"));
          prefix.insert(prefix.end(), keys.begin(), keys.end());
          sets.push_back(normalized(prefix));
        }
        return sets;
      }
      case sql::GroupingElement::Kind::kSets: {
        SetList sets;
        for (const sql::GroupingElement& inner : element.elements) {
          ARROW_ASSIGN_OR_RAISE(auto inner_sets, expand(inner, "in GROUPING SETS"));
          if (sets.size() + inner_sets.size() > kMaxGroupingSets) {
            return BindError(
                std::format("Maximum grouping set count of {} exceeded", kMaxGroupingSets),
                stmt_.group_by_span);
          }
          sets.insert(sets.end(), std::make_move_iterator(inner_sets.begin()),
                      std::make_move_iterator(inner_sets.end()));
        }
        return sets;
      }
      case sql::GroupingElement::Kind::kCube: {
        // Every subset of its elements, depth first, as DuckDB lists them: the set so far, then
        // each later element added in turn (CUBE (a, b, c): (), (a), (a, b), (a, b, c), (a, c),
        // (b), (b, c), (c)).
        std::vector<std::vector<std::size_t>> elements;
        for (const sql::GroupingElement& inner : element.elements) {
          ARROW_ASSIGN_OR_RAISE(auto keys, keys_of(inner, "in CUBE"));
          elements.push_back(std::move(keys));
        }
        if (elements.size() >= 16) {  // 2^16 sets: past DuckDB's limit
          return BindError(
              std::format("Maximum grouping set count of {} exceeded", kMaxGroupingSets),
              stmt_.group_by_span);
        }
        SetList sets;
        std::vector<std::size_t> current;
        std::function<void(std::size_t)> subsets = [&](std::size_t start) {
          sets.push_back(normalized(current));
          for (std::size_t i = start; i < elements.size(); ++i) {
            const std::size_t size = current.size();
            current.insert(current.end(), elements[i].begin(), elements[i].end());
            subsets(i + 1);
            current.resize(size);
          }
        };
        subsets(0);
        return sets;
      }
    }
    return arrow::Status::Invalid("grouping element of an unknown kind");
  };
  SetList sets = {{}};
  for (const sql::GroupingElement& element : stmt_.grouping) {
    ARROW_ASSIGN_OR_RAISE(const SetList item_sets,
                          expand(element, "GROUP BY item next to grouping sets"));
    if (sets.size() * item_sets.size() > kMaxGroupingSets) {
      return BindError(std::format("Maximum grouping set count of {} exceeded", kMaxGroupingSets),
                       stmt_.group_by_span);
    }
    SetList product;
    product.reserve(sets.size() * item_sets.size());
    for (const std::vector<std::size_t>& set : sets) {
      for (const std::vector<std::size_t>& item : item_sets) {
        std::vector<std::size_t> both = set;
        both.insert(both.end(), item.begin(), item.end());
        product.push_back(normalized(std::move(both)));
      }
    }
    sets = std::move(product);
  }
  if (auto* trace = options_.trace; trace != nullptr && trace->WantsDecision("grouping_sets")) {
    // Sets contain unique key indices. Count their complements without expanding a key by set
    // matrix.
    std::vector<std::size_t> padded(keys_.size(), sets.size());
    for (const auto& set : sets) {
      for (const auto key : set) {
        --padded[key];
      }
    }
    for (std::size_t i = 0; i < padded.size(); ++i) {
      trace->Decision("binding", "grouping_sets", TraceOutcome::kApplied,
                      padded[i] == 0 ? "always_present" : "padded",
                      {{"key_index", i}, {"sets", sets.size()}, {"padded_sets", padded[i]}});
    }
  }
  // One set of every key is a plain GROUP BY (as DuckDB plans it): `GROUP BY (a, b)`, `a, ()`.
  if (sets.size() == 1 && !sets.front().empty()) {
    return arrow::Status::OK();
  }
  grouping_sets_ = std::move(sets);
  return arrow::Status::OK();
}

// Every plain column of a grouped select list must be a key (as in DuckDB), in select order: an
// EXISTS block's unexpanded stars' columns too, at their star.
arrow::Status Binder::CheckGrouped() {
  const auto ungrouped = [](std::string_view name, SourceSpan span) {
    return BindError(std::format("column '{}' must appear in the GROUP BY clause or be inside an "
                                 "aggregate function",
                                 name),
                     span);
  };
  std::size_t next_star = 0;     // the next unexpanded star, by its output position
  std::size_t star_columns = 0;  // the columns of the unexpanded stars before it
  // The stars before select item `k` (all of them for the end), whose output positions count the
  // columns of the stars before each.
  const auto check_stars = [&](std::size_t k) -> arrow::Status {
    for (;
         next_star < select_.unexpanded.size() &&
         (k == select_.items.size() || select_.unexpanded[next_star].position <= k + star_columns);
         ++next_star) {
      const UnexpandedStar& star = select_.unexpanded[next_star];
      for (std::size_t c = 0; c < star.ids.size(); ++c) {
        if (!KeyOf(star.ids[c]).has_value()) {
          return ungrouped(star.names[c], star.span);
        }
      }
      star_columns += star.width;
    }
    return arrow::Status::OK();
  };
  for (std::size_t k = 0; k < select_.items.size(); ++k) {
    ARROW_RETURN_NOT_OK(check_stars(k));
    const auto [kind, i] = select_.items[k];
    if (kind == ItemKind::kColumn && !KeyOfItem(k)) {
      return ungrouped(select_.column_written[i], select_.column_spans[i]);
    }
  }
  return check_stars(select_.items.size());
}

bool Binder::ReadOutsideItems(std::size_t i) const {
  // GROUP BY and HAVING: any position or name that could be the item's.
  const std::string position = std::to_string(i + 1);
  const auto names_item = [&](const sql::Expr& e) {
    if (const auto* lit = std::get_if<sql::Literal>(&e);
        lit != nullptr && lit->kind == sql::Literal::Kind::kInteger && lit->text == position) {
      return true;
    }
    if (!select_.aliases[i].has_value()) {
      return false;
    }
    std::vector<const sql::ColumnRef*> refs;
    CollectRefs(e, refs);
    return std::ranges::any_of(refs, [&](const sql::ColumnRef* ref) {
      return ref->qualifier.empty() && AsciiLower(ref->name) == AsciiLower(*select_.aliases[i]);
    });
  };
  // ORDER BY: what its item resolves to.
  const auto orders_by_item = [&](const sql::OrderItem& item) {
    if (const auto* lit = std::get_if<sql::Literal>(&item.expr)) {
      const arrow::Result<std::optional<std::size_t>> at = PositionOf(*lit, select_, "ORDER BY");
      return at.ok() && *at == i;  // an error is BindOrderBy's to report
    }
    // An alias inside an expression binds the item's expression again (AliasFallback), which
    // plants its value then.
    const auto* ref = std::get_if<sql::ColumnRef>(&item.expr);
    return ref != nullptr && ref->qualifier.empty() && FindOrderAlias(select_, ref->name) == i;
  };
  return std::ranges::any_of(stmt_.group_by, names_item) ||
         std::ranges::any_of(stmt_.having, names_item) ||
         std::ranges::any_of(stmt_.order_by, orders_by_item);
}

// The select items that are neither columns, aggregates nor constants, in the query's scope; each
// gets its column (computed unless it is one already).
arrow::Status Binder::BindSelectExpressions() {
  clause_ = Clause::kSelect;
  for (std::size_t i = 0; i < select_.items.size(); ++i) {
    const auto [kind, index] = select_.items[i];
    if (kind != ItemKind::kExpression) {
      continue;
    }
    const sql::Expr& written = *select_.exprs[index];
    // Bind unused subquery values and enclosing references for their errors without evaluating
    // them. An aggregate still runs when EXISTS drops its output (D32).
    const bool outer_exists_item =
        exists_ != nullptr && ReadsOuterColumn(written, visible_, clause_);
    if (exists_ != nullptr && !stmt_.distinct &&
        (HoldsSubquery(written) || (outer_exists_item && !ContainsAggregate(written))) &&
        !ReadOutsideItems(i)) {
      dry_run_ = true;
      const arrow::Result<Typed> dropped = BindScoped(written);
      dry_run_ = false;  // restored on the error path too, before the status propagates
      ARROW_RETURN_NOT_OK(dropped.status());
      const Typed zero =
          Leaf(Expr{.node = ConstantExpr{.value = Constant{.type = LogicalType::kInteger,
                                                           .value = Int128{0}}},
                    .type = LogicalType::kInteger,
                    .name = ExprName(written)});
      BoundColumn column = ScopedColumn(zero);
      select_.output[i].type = LogicalType::kInteger;
      if (!select_.aliases[i].has_value()) {
        select_.output[i].name = zero.expr->name;
      }
      column.name = select_.output[i].name;
      select_.expr_columns.push_back(std::move(column));
      continue;
    }
    const auto key = KeyOfItem(i);
    ARROW_ASSIGN_OR_RAISE(const Typed t,
                          key ? arrow::Result(ColumnLeaf(key_ids_[*key], keys_[*key].type,
                                                         key_exprs_[*key]->name, key_float_[*key]))
                              : BindScoped(written));
    if (outer_exists_item && !CanEvaluateOnUnmatchedRow(*t.expr, nullptr)) {
      return UnsupportedError(
          "EXISTS with a potentially failing outer-dependent projection "
          "is not supported",
          written.span());
    }
    BoundColumn column = ScopedColumn(t);
    select_.output[i].type = t.expr->type;
    select_.output[i].stored_as_float = t.stored_as_float;
    if (!select_.aliases[i].has_value()) {
      // An item that holds a subquery is named by what is written (ADR 0041's decision 11; DuckDB
      // by a deparse of its own, divergence D8), its value's leaf by its block's column.
      select_.output[i].name = HoldsSubquery(written) ? ExprName(written) : t.expr->name;
    }
    column.name = select_.output[i].name;
    select_.expr_columns.push_back(std::move(column));
  }
  return arrow::Status::OK();
}

arrow::Result<std::optional<Typed>> Binder::ItemOutput(std::size_t i) {
  const auto [kind, index] = select_.items[i];
  switch (kind) {
    case ItemKind::kConstant:
      return GroupedLiteralItem(i);
    case ItemKind::kAggregate:
      return std::optional(ColumnLeaf(select_.aggregates[index].id, select_.aggregates[index].type,
                                      select_.output[i].name, false));
    case ItemKind::kExpression: {
      const BoundColumn& column = select_.expr_columns[index];
      return std::optional(
          ColumnLeaf(column.id, column.type, column.name, select_.output[i].stored_as_float));
    }
    case ItemKind::kColumn:
      break;
  }
  const BoundColumn& column = select_.columns[index];
  if (shape_ == Shape::kProjection) {
    return std::optional(
        ColumnLeaf(column.id, column.type, column.name, scope_.StoredAsFloat(column.id)));
  }
  if (const std::optional<std::size_t> k = KeyOfItem(i)) {
    return std::optional(
        ColumnLeaf(key_ids_[*k], column.type, column.name, scope_.StoredAsFloat(column.id)));
  }
  return NotGrouped(select_.column_written[index], select_.column_spans[index]);
}

// A name in HAVING: a table column that is a GROUP BY key first, else the last select item with
// that alias (DuckDB): a key, an aggregate or an expression. std::nullopt: bind it as any other
// operand.
arrow::Result<std::optional<Typed>> Binder::ResolveHavingName(const sql::ColumnRef& ref) {
  auto table_column = Resolve(ref);
  if (table_column.ok()) {
    if (const std::optional<std::size_t> k = KeyOf(table_column->id)) {
      return std::optional(ColumnLeaf(key_ids_[*k], table_column->type, table_column->name,
                                      scope_.StoredAsFloat(table_column->id)));
    }
  }
  // A qualified name never names a select alias, as in DuckDB: it is bound as any other operand.
  if (const auto key = RepeatedNamedGroupKey(ref)) {
    return RepeatedGroupAliasValue(ref, *key);
  }
  const auto alias = ref.qualifier.empty() ? FindAlias(select_, ref.name) : std::nullopt;
  if (!alias.has_value()) {
    return std::nullopt;
  }
  if (select_.items[*alias].first == ItemKind::kConstant && !GroupedLiteralItem(*alias)) {
    return UnsupportedError("HAVING on a constant select item is not supported", ref.span);
  }
  if (has_windows_ && select_.items[*alias].first == ItemKind::kExpression) {
    // SELECT values stand after the windows. HAVING must bind an alias in its own earlier stage,
    // including a separate subquery memo entry, and may never read a window result.
    const sql::Expr& written = *select_.exprs[select_.items[*alias].second];
    ARROW_RETURN_NOT_OK(ValidateWindows(written, /*allowed=*/false));
    const bool fallback = std::exchange(alias_fallback_, false);
    auto rebound = BindScoped(written);
    alias_fallback_ = fallback;
    ARROW_ASSIGN_OR_RAISE(Typed value, std::move(rebound));
    return std::optional(std::move(value));
  }
  ARROW_ASSIGN_OR_RAISE(auto item, ItemOutput(*alias));
  if (item.has_value() && select_.items[*alias].first == ItemKind::kAggregate) {
    // DuckDB's MIN and MAX of a FLOAT column are FLOAT.
    item->stored_as_float = FloatResult(select_.aggregates[select_.items[*alias].second]);
  }
  // The alias of an item computed over the aggregation is the item's expression: HAVING computes
  // what it reads below its filter, so before the select list is computed.
  if (item.has_value()) {
    if (const auto* column = std::get_if<ColumnExpr>(&item->expr->node); column != nullptr) {
      if (const auto post = std::ranges::find(post_ids_, column->id); post != post_ids_.end()) {
        item->expr = post_exprs_.at(Narrow<std::size_t>(post - post_ids_.begin()));
      }
    }
    // A value the item planted waits in the slot's tail, above where HAVING reads it.
    PromoteGroupTailValues(*item->expr);
  }
  return item;
}

// HAVING conditions as predicates over the aggregation's output (and columns computed over it).
arrow::Status Binder::BindHaving() {
  clause_ = Clause::kHaving;
  alias_fallback_ = true;
  const auto bind = [this](const sql::Expr& e) { return BindHavingOperand(e); };
  for (const sql::Expr* conjunct : Conjuncts(stmt_.having)) {
    ARROW_RETURN_NOT_OK(BindGroupConjunct(*conjunct, bind));
  }
  alias_fallback_ = false;
  return arrow::Status::OK();
}

bool Binder::NamesValueItem(const sql::Expr& e) const {
  std::vector<const sql::ColumnRef*> refs;
  CollectRefs(e, refs);
  return std::ranges::any_of(refs, [this](const sql::ColumnRef* ref) {
    const std::optional<std::size_t> alias =
        ref->qualifier.empty() ? FindAlias(select_, ref->name) : std::nullopt;
    if (!alias.has_value()) {
      return false;
    }
    const auto [kind, index] = select_.items[*alias];
    return kind == ItemKind::kExpression && HoldsSubquery(*select_.exprs[index]);
  });
}

// One top-level conjunct of HAVING. One that holds a subquery stands in HAVING's slot, after the
// aggregation and the filter of the others (ADR 0041's decision 9): an IN as its semi or anti join,
// a value as its one-row join (bound once per slot, decision 10) with the conjunct a filter over
// it. Anything else is a predicate of that filter, computed below the slot.
template <class BindFn>
arrow::Status Binder::BindGroupConjunct(const sql::Expr& conjunct, const BindFn& bind) {
  const SourceSpan span = conjunct.span();
  if (const std::optional<SubqueryConjunct> form = AsSubqueryConjunct(conjunct)) {
    if (!form->scalar() && !form->exists()) {
      // The standalone filter can use semi or anti over this block's groups. If this
      // grouped block also reads its own enclosing block, unnesting still refuses it.
      return BindSubqueryConjunct(conjunct, *form, /*having=*/true, bind);
    }
    if (form->exists()) {
      const bool new_value = FindValue(*form->subquery, /*group=*/true) == nullptr;
      ARROW_ASSIGN_OR_RAISE(Typed value, SubqueryValue(*form->subquery, /*group=*/true));
      SlotFilter filter{.exprs = {}, .ids = {}, .filter = {}, .span = span};
      if (value.expr->type == LogicalType::kBoolean) {
        // An identical occurrence elsewhere can use this mark, including one in a later
        // HAVING conjunct or ORDER BY. A newly planted, otherwise unused mark is adjacent.
        if (new_value &&
            std::ranges::none_of(sql::BlockExpressions(stmt_), [&](const sql::Expr* expr) {
              return HoldsSubqueryWhere(*expr, [&](const sql::SubqueryExpr& other) {
                return other.op_span != form->subquery->op_span &&
                       SameSubquery(other, *form->subquery);
              });
            })) {
          filter.join_replacement = SlotFilter::JoinReplacement{
              .mark = std::get<ColumnExpr>(value.expr->node).id,
              .kind = form->negated ? JoinKind::kAnti : JoinKind::kSemi};
        }
        if (form->negated) {
          value = Leaf(Expr{.node = BoolExpr{.op = BoolOp::kNot, .args = {std::move(value.expr)}},
                            .type = LogicalType::kBoolean,
                            .name = ExprName(conjunct)});
        }
        filter.filter.push_back(
            IsTrue(ComputedColumn(value, filter.exprs, filter.ids), form->subquery->span));
      } else {
        filter.filter.push_back(CountTest(value, form->negated, form->subquery->span));
      }
      group_slot_.emplace_back(std::move(filter));
      return arrow::Status::OK();
    }
    // A correlated value bound per row before -- a GROUP BY key's -- is read over the aggregation
    // as that key (BindOutput, ADR 0041's SQ5b); where no key reads it, its refusal follows there.
    if (const BoundValue* const row = FindValue(*form->subquery, /*group=*/false);
        form->scalar() && row != nullptr && !row->free.empty()) {
      return BindValueConjunct(conjunct, span, /*group=*/true);
    }
    if (FindValue(*form->subquery, /*group=*/true) == nullptr) {
      ARROW_ASSIGN_OR_RAISE(SubqueryBlock block, BindSubqueryBlock(*form, /*having=*/true));
      PlantValue(*form->subquery, std::move(block), /*group=*/true);
    }
    return BindValueConjunct(conjunct, span, /*group=*/true);
  }
  // A conjunct that reads a value item's alias reads its value too, which stands in the slot.
  if (HoldsSubquery(conjunct) || NamesValueItem(conjunct)) {
    // A plain BETWEEN is its two comparisons, typed as DuckDB types all three values; a half
    // without a value is a predicate of HAVING's filter, below the slot.
    if (const auto* between = std::get_if<sql::BetweenExpr>(&conjunct);
        between != nullptr && !between->negated) {
      ARROW_RETURN_NOT_OK(CheckBetweenTypes(*between, bind));
      const std::optional<LogicalType> folded = BetweenType(*between, bind, options_.trace);
      for (const sql::Expr& comparison : BetweenComparisons(*between)) {
        const WrittenScope written(*this, comparison, WrittenComparison{.folded_type = folded});
        if (HoldsSubquery(comparison) || NamesValueItem(comparison)) {
          ARROW_RETURN_NOT_OK(BindValueConjunct(comparison, span, /*group=*/true));
          continue;
        }
        ARROW_ASSIGN_OR_RAISE(Predicate predicate, BindCondition(comparison, /*having=*/true));
        having_.push_back(std::move(predicate));
      }
      return arrow::Status::OK();
    }
    return BindValueConjunct(conjunct, span, /*group=*/true);
  }
  if (IsCompound(conjunct) || InListReadsDuplicateGroupValue(conjunct)) {
    ARROW_ASSIGN_OR_RAISE(const Typed condition, BindBool(conjunct, bind, /*input=*/false));
    having_.push_back(IsTrue(HavingColumn(condition), span));
    return arrow::Status::OK();
  }
  if (const auto* between = std::get_if<sql::BetweenExpr>(&conjunct)) {
    ARROW_RETURN_NOT_OK(CheckBetweenTypes(*between, bind));
    const std::optional<LogicalType> folded = BetweenType(*between, bind, options_.trace);
    for (const sql::Expr& comparison : BetweenComparisons(*between)) {
      const WrittenScope written(*this, comparison, WrittenComparison{.folded_type = folded});
      ARROW_ASSIGN_OR_RAISE(Predicate predicate, BindCondition(comparison, /*having=*/true));
      having_.push_back(std::move(predicate));
    }
    return arrow::Status::OK();
  }
  ARROW_ASSIGN_OR_RAISE(Predicate predicate, BindCondition(conjunct, /*having=*/true));
  having_.push_back(std::move(predicate));
  return arrow::Status::OK();
}

bool HasRowSlice(const sql::SelectStatement& stmt) {
  return stmt.limit.has_value() || stmt.offset.value_or(0) > 0;
}

// ORDER BY items in the query's scope. kGlobal checks the items and returns no key: one row needs
// no sort. A select alias comes before a table column, as in DuckDB, and a qualified name (t.x)
// never names an alias, so it resolves among the bindings alone. An unsigned integer is a position
// in the select list; a constant (a constant item, or any other literal) orders nothing; a later
// key on a column already ordered by changes nothing and is dropped.
arrow::Status Binder::BindOrderBy() {
  clause_ = Clause::kOrderBy;
  alias_fallback_ = true;
  // SELECT DISTINCT sorts its distinct rows, so an item must be one of them: a position, an alias,
  // or a select item written again. DuckDB orders by any other value's first() per row, which
  // depends on the order of the rows.
  const bool distinct = stmt_.distinct && shape_ != Shape::kGlobal;
  const bool plain_list = select_.items.size() == stmt_.items.size() &&
                          std::ranges::none_of(stmt_.items, [](const sql::SelectItem& i) {
                            return i.star() != nullptr;
                          });
  for (const sql::OrderItem& item : stmt_.order_by) {
    std::optional<Typed> key;
    std::optional<std::size_t> select_item;
    const auto same_item = [&] -> std::optional<std::size_t> {
      if (!distinct || !plain_list) {
        return std::nullopt;
      }
      for (std::size_t i = 0; i < stmt_.items.size(); ++i) {
        const sql::SelectExpr* expr = stmt_.items[i].expr();
        if (expr != nullptr && sql::EqualIgnoringSpans(*expr, item.expr)) {
          return i;
        }
      }
      return std::nullopt;
    };
    if (const auto* lit = std::get_if<sql::Literal>(&item.expr)) {
      ARROW_ASSIGN_OR_RAISE(const auto position, PositionOf(*lit, select_, "ORDER BY"));
      if (position.has_value()) {
        ARROW_ASSIGN_OR_RAISE(key, ItemOutput(*position));
        select_item = position;
      }
    } else if (const auto* ref = std::get_if<sql::ColumnRef>(&item.expr);
               ref != nullptr && ref->qualifier.empty() &&
               FindOrderAlias(select_, ref->name).has_value()) {  // t.x never names an alias
      const std::size_t alias = FindOrderAlias(select_, ref->name).value_or(0);
      ARROW_ASSIGN_OR_RAISE(key, ItemOutput(alias));
      select_item = alias;
    } else if (const std::optional<std::size_t> same = same_item()) {
      ARROW_ASSIGN_OR_RAISE(key, ItemOutput(*same));
      select_item = same;
    } else if (const auto* name = std::get_if<sql::ColumnRef>(&item.expr);
               name != nullptr && name->qualifier.empty() &&
               OnlyTheSelectListResolves(scope_, select_, *name)) {
      // DuckDB orders by that select item; FROM alone finds the name ambiguous.
      return UnsupportedError(std::format("ORDER BY {}, which only the select list makes "
                                          "unambiguous, is not supported",
                                          name->name),
                              name->span);
    } else {
      // A global aggregate's only row needs no sort: its ORDER BY items are checked, and computed
      // or hidden aggregates for them dropped again. Retain the inputs to any mark, window, or
      // scalar subquery that is still evaluated with the one row.
      const std::size_t aggregates = select_.aggregates.size();
      const std::size_t having = having_exprs_.size();
      const std::size_t windows = windows_.size();
      const std::size_t posts = post_exprs_.size();
      const std::size_t bound = values_.size();
      ARROW_ASSIGN_OR_RAISE(const Typed t, BindScoped(item.expr));
      if (shape_ == Shape::kGlobal) {
        const bool marked =
            std::ranges::any_of(std::span(values_).subspan(bound),
                                [](const BoundValue& value) { return value.probe != nullptr; });
        if (!marked && windows_.size() == windows) {
          std::vector<ColumnId> forwarded_inputs;
          for (const ExprPtr& expr : std::span(having_exprs_).subspan(having)) {
            CollectColumnIds(*expr, forwarded_inputs);
          }
          const auto discard = [&](const AggregateCall& call) {
            return !forwarded_aggregate_ids_.contains(call.id) &&
                   !std::ranges::contains(forwarded_inputs, call.id);
          };
          const auto first = select_.aggregates.begin() + Narrow<std::ptrdiff_t>(aggregates);
          select_.aggregates.erase(std::remove_if(first, select_.aggregates.end(), discard),
                                   select_.aggregates.end());
        }
        post_exprs_.resize(posts);
        post_ids_.resize(posts);
        if (options_.trace != nullptr) {
          options_.trace->Decision(
              "binding", "order_key", TraceOutcome::kSkipped, "single_row",
              {{"mark_input", marked}, {"window_input", windows_.size() != windows}});
        }
        continue;
      }
      if (exists_ != nullptr && !exists_->membership && HasRowSlice(stmt_) &&
          ReadsOuterColumn(item.expr, visible_, Clause::kOrderBy) &&
          !CanEvaluateOnUnmatchedRow(*t.expr, nullptr)) {
        // EXISTS can discard the sort when the order only selects witnesses,
        // provided that discarding it cannot hide an error.
        return UnsupportedError(
            "a correlated EXISTS with a potentially failing ORDER BY item "
            "is not supported",
            exists_->op_span);
      }
      std::vector<ColumnId> reads;
      CollectColumnIds(*t.expr, reads);
      if (reads.empty()) {
        return UnsupportedError("ORDER BY a constant expression is not supported",
                                item.expr.span());
      }
      key = t;
    }
    if (!key.has_value() || shape_ == Shape::kGlobal) {
      if (options_.trace != nullptr) {
        options_.trace->Decision("binding", "order_key", TraceOutcome::kSkipped,
                                 shape_ == Shape::kGlobal ? "single_row" : "constant");
      }
      continue;
    }
    const BoundColumn column = ScopedColumn(*key);
    if (distinct && !select_item.has_value()) {
      // A table column or expression the select list also has as a column of its own.
      for (std::size_t i = 0; i < select_.items.size() && !select_item.has_value(); ++i) {
        ARROW_ASSIGN_OR_RAISE(const std::optional<Typed> output, ItemOutput(i));
        const auto* leaf =
            output.has_value() ? std::get_if<ColumnExpr>(&output->expr->node) : nullptr;
        if (leaf != nullptr && leaf->id == column.id) {
          select_item = i;
        }
      }
      if (!select_item.has_value()) {
        if (options_.trace != nullptr) {
          options_.trace->Decision("binding", "order_key", TraceOutcome::kRejected,
                                   "outside_distinct_list");
        }
        return UnsupportedError(
            "ORDER BY of an expression that is not in the SELECT DISTINCT list is not supported",
            item.expr.span());
      }
    }
    const bool repeated =
        std::ranges::any_of(sort_keys_, [&](const SortKey& k) { return k.column.id == column.id; });
    if (options_.trace != nullptr) {
      const std::string_view source = select_item ? "select_item" : "extra_expression";
      options_.trace->Decision("binding", "order_key",
                               repeated ? TraceOutcome::kSkipped : TraceOutcome::kApplied,
                               repeated ? "repeated" : source,
                               {{"column_id", std::to_underlying(column.id)},
                                {"select_position", select_item ? *select_item + 1 : 0}});
    }
    if (!repeated) {
      sort_keys_.push_back(SortKey{.column = column,
                                   .descending = item.descending,
                                   .nulls_first = item.nulls == sql::NullsOrder::kFirst});
      if (distinct) {
        sort_items_.push_back(select_item.value_or(0));
      }
    }
  }
  return arrow::Status::OK();
}

LogicalNodePtr ApplyRowSlice(const sql::SelectStatement& stmt, LogicalNodePtr input) {
  if (!HasRowSlice(stmt)) {
    return input;
  }
  const int64_t offset = stmt.offset.value_or(0);
  SourceSpan span = stmt.limit ? stmt.limit_span : stmt.offset_span;
  if (stmt.limit && stmt.offset) {
    span = stmt.limit_span.offset < stmt.offset_span.offset
               ? Cover(stmt.limit_span, stmt.offset_span)
               : Cover(stmt.offset_span, stmt.limit_span);
  }
  return Make(
      LimitNode{.input = std::move(input), .limit = stmt.limit, .offset = offset, .span = span});
}

arrow::Status CheckSliceBounds(const sql::SelectStatement& stmt) {
  if (stmt.limit.value_or(0) < 0) {
    return BindError("LIMIT must not be negative", stmt.limit_span);
  }
  if (stmt.offset.value_or(0) < 0) {
    return BindError("OFFSET must not be negative", stmt.offset_span);
  }
  return arrow::Status::OK();
}

arrow::Status Binder::GateCorrelatedExists() const {
  if (exists_ == nullptr) {
    return arrow::Status::OK();
  }
  // The select list is not bound yet, so the gate reads a name that a written select alias has as
  // DuckDB reads it: the alias in WHERE, the select list, HAVING and ORDER BY outside the argument
  // of an aggregate or of GROUPING(), and as a bare GROUP BY key (a grouping set's too); the
  // enclosing column in an ON, a GROUP BY expression and such an argument (but a GROUPING() of an
  // alias the block groups by, which antb1 refuses in any case: CollectRefsOf). Where the gate
  // takes the alias, the block's binder takes it too (HAVING, ORDER BY, a bare key: Resolve,
  // AliasFallback) or refuses the name: a bind error in WHERE and in a select expression, and a
  // plain select item before its alias reads the enclosing column, refused there (DuckDB answers
  // with the alias in WHERE, and fails in the select list).
  const auto written_alias = [this](const sql::ColumnRef& ref) {
    const std::string wanted = AsciiLower(ref.name);
    return std::ranges::any_of(stmt_.items, [&wanted](const sql::SelectItem& item) {
      return item.alias.has_value() && AsciiLower(*item.alias) == wanted;
    });
  };
  const auto never_alias = [](const sql::ColumnRef& /*ref*/) { return false; };
  const auto reads = [&](const sql::Expr& e, Visibility visible) {
    return ReadsOuterColumnWith(e, visible, never_alias);
  };
  const auto reads_key = [&](const sql::Expr& key) {
    const auto* bare = std::get_if<sql::ColumnRef>(&key);
    return bare != nullptr ? ReadsOuterColumnWith(key, Visibility{}, written_alias)
                           : reads(key, Visibility{});
  };
  const auto reads_aliased = [&](const sql::Expr& e) {
    std::vector<const sql::ColumnRef*> in_aggregates;
    CollectAggregateArgRefs(e, in_aggregates);
    return ReadsOuterColumnWith(e, Visibility{}, [&](const sql::ColumnRef& ref) {
      return written_alias(ref) && !std::ranges::contains(in_aggregates, &ref);
    });
  };
  bool correlated = std::ranges::any_of(stmt_.where, reads_aliased) ||
                    std::ranges::any_of(stmt_.group_by, reads_key) ||
                    std::ranges::any_of(stmt_.having, reads_aliased);
  for (const sql::Expr* key : sql::GroupingExprs(stmt_.grouping)) {
    correlated = correlated || reads_key(*key);  // ROLLUP, CUBE, GROUPING SETS keys
  }
  for (std::size_t i = 0; i < stmt_.from.size() && !correlated; ++i) {
    const Visibility on = OnVisibility(stmt_.from, i);
    correlated =
        std::ranges::any_of(stmt_.from[i].on, [&](const sql::Expr& e) { return reads(e, on); });
  }
  for (const sql::SelectItem& item : stmt_.items) {
    correlated = correlated || (item.expr() != nullptr && reads_aliased(*item.expr()));
  }
  for (const sql::OrderItem& item : stmt_.order_by) {
    correlated = correlated || reads_aliased(item.expr);
  }
  if (!correlated) {
    return arrow::Status::OK();
  }
  if (exists_->refuse_above_aggregation) {
    return Reject(Rejection{.span = exists_->op_span,
                            .message = exists_->outside_having
                                           ? "a correlated EXISTS over a query block's aggregates "
                                             "is not supported"
                                           : "EXISTS in HAVING is not supported"});
  }
  return arrow::Status::OK();
}

arrow::Result<LogicalPlan> Binder::Bind() {
  has_windows_ = std::ranges::any_of(sql::BlockExpressions(stmt_), [](const sql::Expr* expr) {
    return sql::ContainsWindow(*expr);
  });
  ARROW_RETURN_NOT_OK(GateCorrelatedExists());
  BuildBlocks();
  local_aggregate_ = !HasGroupBy(stmt_) && IsLocalAggregateQuery();
  deferring_ = true;
  const arrow::Status items = BindSelectList();
  deferring_ = false;
  ARROW_RETURN_NOT_OK(items);
  ARROW_RETURN_NOT_OK(BindWhere());
  if (HasGroupBy(stmt_)) {
    shape_ = Shape::kGrouped;
    ARROW_RETURN_NOT_OK(BindGroupBy());
    ARROW_RETURN_NOT_OK(CheckGrouped());
  } else if (implicit_global_ || local_aggregate_ || !select_.aggregates.empty()) {
    shape_ = Shape::kGlobal;  // an aggregate anywhere or HAVING makes one row, even of constants
  }
  ARROW_RETURN_NOT_OK(CheckSliceBounds(stmt_));
  deferring_ = true;
  const arrow::Status expressions = BindSelectExpressions();
  deferring_ = false;
  ARROW_RETURN_NOT_OK(expressions);
  ARROW_RETURN_NOT_OK(BindHaving());
  ARROW_RETURN_NOT_OK(BindOrderBy());
  ARROW_RETURN_NOT_OK(OrderRelations());
  ARROW_ASSIGN_OR_RAISE(auto plan, Assemble());
  // The aggregate's input slot can run before the containing block's
  // correlation has removed unrelated rows. Only admit correlated FILTER inputs
  // that cannot raise an error on those rows.
  if (failing_filter_ && !FreeVariables(*plan.root).empty()) {
    return UnsupportedError(
        "SQ17: potentially failing FILTER evaluation in a correlated aggregate is not supported",
        *failing_filter_);
  }
  // Unnesting can read middle rows without a matching outer row. A sibling computation
  // may otherwise fail before the correlation or the extracted mark has a chance to filter it.
  if (enclosing_membership_mark_ && !SafeForEnclosingMembershipMark(plan.root)) {
    return UnsupportedError(
        "an enclosing-block membership mark in a block with potentially failing or "
        "order-sensitive evaluation is not supported",
        *enclosing_membership_mark_);
  }
  return plan;
}

LogicalNodePtr Binder::RelationNode(std::size_t r) {
  Relation& relation = relations_[r];
  // A binding's own Scan (a fresh one per call), or the join of an outer join unit's two inputs,
  // which is the one join of the plan that is never reordered and always builds on its right.
  LogicalNodePtr node =
      relation.unit.has_value() ? UnitNode(*relation.unit) : scope_.bindings()[r].Node();
  if (!relation.scan_filter.empty()) {
    node = Make(FilterNode{.input = std::move(node),
                           .predicates = std::move(relation.scan_filter),
                           .span = relation.filter_span});
  }
  if (!relation.where_exprs.empty()) {
    node = Make(ComputeNode{.input = std::move(node),
                            .exprs = relation.where_exprs,
                            .ids = relation.where_ids,
                            .span = relation.filter_span});
  }
  if (!relation.input_filter.empty()) {
    node = Make(FilterNode{.input = std::move(node),
                           .predicates = std::move(relation.input_filter),
                           .span = relation.filter_span});
  }
  // Above this relation's own filters, so the semi join sees the fewest rows, and below the join
  // keys computed for the joins it now runs under.
  if (!relation.semi_joins.empty()) {
    node = SubqueryJoins(std::move(node), relation.semi_joins, options_);
    relation.semi_joins.clear();  // moved from: this relation's branch is built once (JoinTree)
  }
  if (!relation.join_key_exprs.empty()) {
    node = Make(ComputeNode{.input = std::move(node),
                            .exprs = relation.join_key_exprs,
                            .ids = relation.join_key_ids,
                            .span = relation.filter_span});
  }
  return node;
}

// Construct the outer join node for a join-order unit.
LogicalNodePtr Binder::UnitNode(std::size_t u) {
  Unit& unit = units_[u];
  // JoinTree moves each input's scan predicates out of the binder.
  const std::optional<int64_t> left_rows = BlockEstimate(unit.left);
  const std::optional<int64_t> right_rows = BlockEstimate(unit.right);
  const std::optional<int64_t> rows = UnitEstimate(u, left_rows, right_rows);
  const BuildSide build =
      unit.kind == JoinKind::kLeft && !unit.keys.empty()
          ? ChooseBuildSide(left_rows, right_rows,
                            std::max(kPreservedBuildRatio, options_.build_side_ratio),
                            options_.trace)
          : BuildSide::kRight;
  if (options_.trace != nullptr) {
    options_.trace->Decision(
        "binding", "outer_build", TraceOutcome::kApplied,
        unit.kind == JoinKind::kLeft && !unit.keys.empty() ? "preserved_ratio" : "fixed_build",
        {{"unit", u},
         {"left_rows", left_rows.value_or(-1)},
         {"right_rows", right_rows.value_or(-1)},
         {"build_left", build == BuildSide::kLeft},
         {"build_ratio", std::max(kPreservedBuildRatio, options_.build_side_ratio)}});
  }
  // Its left input's slot inside that input, below the unit, which pads what the slot's filters
  // keep (ADR 0041's decision 9).
  return Make(JoinNode{.kind = unit.kind,
                       .left = SlotNodes(JoinTree(unit.left), blocks_[unit.left].slot, options_),
                       .right = JoinTree(unit.right),
                       .keys = std::move(unit.keys),
                       .residual = std::move(unit.residual),
                       .build = build,
                       .estimate = rows,
                       .left_input_estimate = left_rows,
                       .right_input_estimate = right_rows,
                       .span = unit.span});
}

LogicalNodePtr Binder::JoinTree(std::size_t b) {
  JoinBlock& block = blocks_[b];
  // One step per join of the core, so one fewer than its relations; a core of one relation is its
  // own tree. The relations that join as one row then each append their row, in FROM order.
  ANTB1_CHECK(block.steps.size() + 1 + block.one_row.size() == block.relations.size());
  LogicalNodePtr tree =
      block.steps.empty() ? RelationNode(block.relations[block.root]) : CoreTree(b);
  const std::optional<int64_t> rows = block.steps.empty()
                                          ? RelationEstimate(block.relations[block.root])
                                          : std::optional<int64_t>(block.steps.back().estimate);
  for (const std::size_t i : block.one_row) {
    const sql::FromItem& item = stmt_.from[FirstBindingOf(block.relations[i])];
    tree = Make(JoinNode{
        .kind = JoinKind::kOneRow,
        .left = std::move(tree),
        .right = RelationNode(block.relations[i]),
        .keys = {},
        .residual = {},
        .build = BuildSide::kRight,
        .estimate = rows,  // one row each: the core's rows, unchanged
        .span = item.connector == sql::Connector::kFirst ? item.span : item.connector_span});
  }
  return tree;
}

// The join tree of block `b`'s key-connected core, from its steps (OrderBlock), which are not none.
LogicalNodePtr Binder::CoreTree(std::size_t b) {
  JoinBlock& block = blocks_[b];
  // Per step, the node it produces, the relations below it as a set, and the lowest of them. An
  // operand names either a relation of the block or an earlier step, so all three are indexed by
  // the step that made them. A set rather than a sorted list: every use here is a membership test,
  // the union is a word-wise OR, and it is the representation the search itself wants (C5).
  std::vector<LogicalNodePtr> built(block.steps.size());
  std::vector<RelationSet> below(block.steps.size());
  std::vector<std::size_t> lowest(block.steps.size(), 0);
  const auto node_of = [&](const JoinOperand& operand) {
    return operand.step ? built[operand.index] : RelationNode(block.relations[operand.index]);
  };
  const auto below_of = [&](const JoinOperand& operand) {
    RelationSet out;
    if (operand.step) {
      out = below[operand.index];
    } else {
      out.set(operand.index);
    }
    return out;
  };
  const auto lowest_of = [&](const JoinOperand& operand) {
    return operand.step ? lowest[operand.index] : operand.index;
  };
  for (std::size_t k = 0; k < block.steps.size(); ++k) {
    const JoinStep& step = block.steps[k];
    const RelationSet left_below = below_of(step.left);
    below[k] = left_below | below_of(step.right);
    lowest[k] = std::min(lowest_of(step.left), lowest_of(step.right));
    // The residuals every one of whose relations is below this join, which no earlier one could
    // take. Each is taken once, by the lowest step that holds them all.
    std::vector<ExprPtr> residual;
    for (Residual& r : block.residuals) {
      const bool ready = r.expr != nullptr && std::ranges::all_of(r.relations, [&](std::size_t x) {
                           return below[k].test(x);
                         });
      if (ready) {
        residual.push_back(std::move(r.expr));
        r.expr = nullptr;  // taken by this join
      }
    }
    // The span names a FROM item of the right input: the first binding of its lowest relation, so
    // that a composite input is named by where it begins. A unit's is its own leftmost binding.
    const sql::FromItem& item = stmt_.from[FirstBindingOf(block.relations[lowest_of(step.right)])];
    built[k] = Make(JoinNode{
        .kind = JoinKind::kInner,
        .left = node_of(step.left),
        .right = node_of(step.right),
        .keys = block.StepKeys(step, left_below),
        .residual = std::move(residual),
        .build = step.build,
        .order_source = step.order_source,
        .prefer_lookup_build = block.prefer_lookup_build && k + 1 == block.steps.size(),
        .estimate = step.estimate,  // kept for the passes above (ADR 0026)
        .span = item.connector == sql::Connector::kFirst ? item.span : item.connector_span});
    if (auto* trace = options_.trace; trace != nullptr && trace->WantsDecision("join_step")) {
      const auto& join = std::get<JoinNode>(*built[k]);
      trace->Decision("binding", "join_step", TraceOutcome::kApplied,
                      step.edges.empty() ? "cross_product" : "keyed_join",
                      {{"join_block", b},
                       {"join", k},
                       {"node_id", trace->NodeId(built[k])},
                       {"left_id", trace->NodeId(join.left)},
                       {"right_id", trace->NodeId(join.right)},
                       {"left_rows", block.OperandRows(step.left)},
                       {"right_rows", block.OperandRows(step.right)},
                       {"rows", step.estimate},
                       {"build_left", step.build == BuildSide::kLeft},
                       {"build_ratio", options_.build_side_ratio},
                       {"keys", join.keys.size()},
                       {"residuals", join.residual.size()}});
    }
  }
  return built.back();  // the last step is the root: the steps are in dependency order
}

std::string Binder::QualifierOf(ColumnId id) const {
  const std::optional<ColumnLocation> location = scope_.Find(id);
  return location.has_value() ? scope_.Qualifier(location->binding) : std::string();
}

// A semi join is a filter: it keeps or drops a row of its left input and never duplicates one. So
// when its key reads one relation, it can run on that relation's own branch instead of above every
// join of the block -- a joined row matches exactly when its row from that relation matches, so the
// two answer the same, and the joins above then carry the rows that survived rather than all of
// them. ADR 0022 makes "an outer, semi, anti or one-row join a fixed unit for ordering"; this
// relaxes that for this one case, which ADR 0029's D0 measured as 600,037,902 rows gathered where
// 44,786 are kept.
std::optional<std::size_t> Binder::PushableSemiJoin(const SubqueryJoin& join) const {
  const auto decide = [&](std::string_view reason, std::optional<std::size_t> target = {},
                          int64_t rows = -1, int64_t joined = -1) {
    if (auto* trace = options_.trace; trace != nullptr && trace->WantsDecisions()) {
      trace->Decision("binding", "push_semi_join",
                      target ? TraceOutcome::kApplied : TraceOutcome::kRejected, reason,
                      {{"kind", std::to_underlying(join.kind)},
                       {"column_id", std::to_underlying(join.left_key.id)},
                       {"relation", target ? Narrow<int64_t>(*target) : -1},
                       {"rows", rows},
                       {"joined_rows", joined}});
    }
    return target;
  };
  // A plain semi join only, and only the shape whose left side is already a column of the key's
  // type: a dependent join has no key until the unnesting pass gives it one, a null-aware anti join
  // reads its whole set to answer one row, and a join with a computed layer of its own (`exprs`) or
  // a filter above it would have to carry them down as well, which is only sound where what they
  // read is this relation too. The last two cannot fire today and are kept as the precondition they
  // state: a computed probe's key belongs to no binding, so the lookup below refuses it anyway, and
  // only a one-row join carries a filter, which the kind already excludes.
  // A kind that keeps exactly the left rows with a match (a semi join): one that filters its left
  // input and drops its unmatched rows.
  const JoinKindTraits traits = Traits(join.kind);
  if (!(traits.filters_left && traits.drops_unmatched_left) || join.dependent) {
    return decide(join.dependent ? "dependent" : "not_semi");
  }
  if (!join.exprs.empty() || !join.filter.empty()) {
    return decide(!join.exprs.empty() ? "computed_probe" : "join_filter");
  }
  const std::optional<ColumnLocation> location = scope_.Find(join.left_key.id);
  if (!location.has_value()) {
    return decide("unbound_probe");
  }
  const JoinBlock& block = blocks_.front();
  const std::vector<std::size_t> locals = LocalsOf(0, {location->binding});
  if (locals.size() != 1) {
    return decide(locals.empty() ? "outside_block" : "multiple_inputs");
  }
  const std::size_t relation = block.relations[locals.front()];
  if (relations_[relation].unit.has_value()) {
    // An outer join unit: its branch is a join of its own and its rows pad. Standing above that
    // join would answer the same, since a padded row's NULL key matches nothing either way, but a
    // unit is the one relation this pass has no measurement for, so it keeps its place.
    return decide("outer_join");
  }
  if (block.steps.empty() || std::ranges::contains(block.one_row, locals.front())) {
    // No join to stand below; or a relation that joins as one row, which must keep its row.
    return decide(block.steps.empty() ? "no_join" : "one_row_input");
  }
  // Only where it cannot cost more than it saves. The semi join probes the rows of whatever it
  // stands on, so moving it down is a loss when the branch holds more rows than the tree above it
  // would -- a very selective join below a semi join that keeps nearly everything. Both estimates
  // are the ones ADR 0026's C1 and C5 already computed.
  // Every relation of the block must have a known row count for the comparison to mean anything: an
  // unknown one enters the search as the largest int64 (`join_order.cc`'s kLargest), which
  // saturates the root's estimate, and against a saturated root every relation reads as small --
  // which is the regression this test exists to prevent, not a licence for it.
  if (std::ranges::any_of(block.stats, [](const JoinRelation& r) { return !r.rows.has_value(); })) {
    return decide("unknown_rows");
  }
  const std::optional<int64_t> rows = block.stats[locals.front()].rows;
  const auto joined = block.steps.back().estimate;
  if (!rows.has_value() || *rows > joined) {
    return decide("input_larger", {}, rows.value_or(-1), joined);
  }
  return decide("single_input", relation, *rows, joined);
}

void Binder::PushSemiJoinsDown() {
  if (blocks_.empty() || blocks_.front().relations.size() < 2) {
    if (auto* trace = options_.trace; trace != nullptr && trace->WantsDecisions() &&
                                      !blocks_.empty() && !blocks_.front().slot.empty()) {
      trace->Decision("binding", "push_semi_join", TraceOutcome::kSkipped, "single_relation",
                      {{"inputs", blocks_.front().relations.size()}});
    }
    return;  // one relation: its branch and its tree are the same node, so this would only churn
  }
  std::vector<SlotEntry> kept;
  for (SlotEntry& entry : blocks_.front().slot) {
    const auto* join = std::get_if<SubqueryJoin>(&entry);
    if (const std::optional<std::size_t> relation =
            join != nullptr ? PushableSemiJoin(*join) : std::nullopt) {
      relations_[*relation].semi_joins.push_back(std::get<SubqueryJoin>(std::move(entry)));
    } else {
      kept.push_back(std::move(entry));
    }
  }
  blocks_.front().slot = std::move(kept);
}

// A single COUNT(*) FILTER (WHERE [NOT] EXISTS (...)) can filter its input.
// When EXISTS reads only farther-out bindings, decorrelation can count the
// independent input once instead of pairing its rows with every binding.
bool Binder::UseExistenceJoinForBindingConstantCount(LogicalNodePtr& input) {
  const auto reject = [&](std::string_view reason) {
    if (options_.trace != nullptr) {
      options_.trace->Decision("binding", "filtered_count_join", TraceOutcome::kRejected, reason,
                               {{"enclosed", outer_encloses_},
                                {"global", shape_ == Shape::kGlobal},
                                {"aggregates", select_.aggregates.size()},
                                {"masks", aggregate_masks_.exprs.size()}});
    }
    return false;
  };
  if (!outer_encloses_ || shape_ != Shape::kGlobal || select_.aggregates.size() != 1 ||
      aggregate_masks_.exprs.size() != 1) {
    return reject("requires_single_enclosed_aggregate");
  }
  auto& count = select_.aggregates.front();
  if (count.kind != AggKind::kCount || !count.arg ||
      count.arg->id != aggregate_masks_.ids.front()) {
    return reject("not_masked_count");
  }
  const auto* mask = std::get_if<CaseExpr>(&aggregate_masks_.exprs.front()->node);
  if (mask == nullptr || mask->otherwise || mask->whens.size() != 1 || mask->thens.size() != 1 ||
      mask->whens.front() == nullptr || mask->thens.front() == nullptr ||
      IntegerConstant(*mask->thens.front()) != 1) {
    return reject("not_count_star");
  }
  const Expr* test = mask->whens.front().get();
  const LogicalNode* mark_input = input.get();
  JoinKind kind = JoinKind::kSemi;
  if (const auto* negation = std::get_if<BoolExpr>(&test->node);
      negation != nullptr && negation->op == BoolOp::kNot && negation->args.size() == 1) {
    const auto* computed = std::get_if<ComputeNode>(mark_input);
    const auto* column = std::get_if<ColumnExpr>(&negation->args.front()->node);
    if (computed == nullptr || computed->exprs.size() != 1 || column == nullptr ||
        column->id != computed->ids.front()) {
      return reject("negation_shape");
    }
    test = computed->exprs.front().get();
    mark_input = computed->input.get();
    kind = JoinKind::kAnti;
  }
  const auto* join = std::get_if<DependentJoinNode>(mark_input);
  if (join == nullptr || join->kind != JoinKind::kMark || join->membership) {
    return reject("not_exists_mark");
  }
  const auto* condition = std::get_if<PredicateExpr>(&test->node);
  if (condition == nullptr || condition->predicate.kind != Predicate::Kind::kIsTrue ||
      condition->operands.size() != 1) {
    return reject("not_truth_test");
  }
  const auto* mark = std::get_if<ColumnExpr>(&condition->operands.front()->node);
  const auto reads = FreeVariables(*join->right);
  const auto left_ids = OutputIds(*join->left);
  if (mark == nullptr || mark->id != join->mark) {
    return reject("different_mark");
  }
  if (reads.empty() || std::ranges::any_of(reads, [&](ColumnId id) {
        return std::ranges::contains(left_ids, id);
      })) {
    return reject(reads.empty() ? "uncorrelated" : "reads_local_input");
  }
  if (!FreeVariables(*join->left).empty()) {
    return reject("correlated_input");
  }
  if (!SafeForEnclosingMembershipMark(join->left) || !SafeForEnclosingMembershipMark(join->right)) {
    return reject("unsafe_input");
  }
  if (options_.trace != nullptr) {
    options_.trace->Decision("binding", "filtered_count_join", TraceOutcome::kApplied,
                             kind == JoinKind::kAnti ? "anti" : "semi",
                             {{"enclosing_references", reads.size()}});
  }
  DependentJoinNode existence = *join;
  existence.kind = kind;
  existence.mark = kNoColumnId;
  input = Make(std::move(existence));
  count.kind = AggKind::kCountStar;
  count.arg.reset();
  return true;
}

arrow::Result<LogicalPlan> Binder::Assemble() {
  // SELECT DISTINCT over more than one row (ADR 0037's AG3): a GROUP BY of the select list's
  // columns, without calls, between the Project that makes them and the Sort.
  const bool distinct = stmt_.distinct && shape_ != Shape::kGlobal;
  PushSemiJoinsDown();
  LogicalNodePtr node = JoinTree(0);
  node = SlotNodes(std::move(node), blocks_.front().slot, options_);
  node = SlotNodes(std::move(node), row_tail_, options_);
  // The correlated conjuncts of this block, above all of its joins and below its aggregation, in
  // one filter (ADR 0023): where the unnesting pass finds them, and where the free variables they
  // read are bound by the dependent join this block's plan becomes the right input of.
  if (!correlated_filter_.empty()) {
    if (!correlated_exprs_.empty()) {
      node = Make(ComputeNode{.input = std::move(node),
                              .exprs = correlated_exprs_,
                              .ids = correlated_ids_,
                              .span = correlated_span_});
    }
    node = Make(FilterNode{
        .input = std::move(node), .predicates = correlated_filter_, .span = correlated_span_});
  }
  if (!input_exprs_.empty()) {
    node = Make(ComputeNode{
        .input = std::move(node), .exprs = input_exprs_, .ids = input_ids_, .span = select_.span});
  }
  if (!aggregate_masks_.exprs.empty() && !UseExistenceJoinForBindingConstantCount(node)) {
    aggregate_masks_.input = std::move(node);
    aggregate_masks_.span = select_.span;
    node = Make(std::move(aggregate_masks_));
  }
  // A HAVING subquery's join can leave a column above the aggregation that is no part of the
  // select list -- a probe's cast to the key type, or the row a one-row join appends -- and a
  // global aggregate's Project below is what restores the list. Noted before `above` runs, since
  // that is where the joins are built.
  const auto adds_columns = [](const SlotEntry& entry) {
    const auto* join = std::get_if<SubqueryJoin>(&entry);
    return join != nullptr ? join->AddsColumns() : !std::get<SlotFilter>(entry).exprs.empty();
  };
  const bool having_join_columns = std::ranges::any_of(group_slot_, adds_columns) ||
                                   std::ranges::any_of(group_tail_, adds_columns);
  // Over the aggregation: what HAVING's conditions compute and their filter, then HAVING's
  // subquery joins, as DuckDB filters HAVING before it computes the select list; the select list's
  // and ORDER BY's computed columns; the Sort; then a Project restores the select order.
  const auto above = [&] {
    if (!having_.empty() || !having_exprs_.empty()) {
      const SourceSpan span = stmt_.having.empty()
                                  ? select_.span
                                  : Cover(stmt_.having.front().span(), stmt_.having.back().span());
      if (!having_exprs_.empty()) {
        node = Make(ComputeNode{
            .input = std::move(node), .exprs = having_exprs_, .ids = having_ids_, .span = span});
      }
      if (!having_.empty()) {
        node = Make(
            FilterNode{.input = std::move(node), .predicates = std::move(having_), .span = span});
      }
    }
    // HAVING's subquery conjuncts after its others, as in DuckDB: each join computes what it reads
    // in a layer of its own, from the aggregation's columns.
    node = SlotNodes(std::move(node), group_slot_, options_);
    node = SlotNodes(std::move(node), group_tail_, options_);
    node = SlotNodes(std::move(node), window_input_slot_, options_);
    if (!window_exprs_.empty()) {
      node = Make(ComputeNode{.input = std::move(node),
                              .exprs = window_exprs_,
                              .ids = window_ids_,
                              .span = select_.span});
    }
    if (!window_masks_.exprs.empty()) {
      window_masks_.input = std::move(node);
      window_masks_.span = select_.span;
      node = Make(std::move(window_masks_));
    }
    if (!windows_.empty()) {
      node = Make(WindowNode{
          .input = std::move(node), .calls = windows_, .span = windows_.front().over_span});
    }
    node = SlotNodes(std::move(node), window_slot_, options_);
    if (!post_exprs_.empty()) {
      node = Make(ComputeNode{
          .input = std::move(node), .exprs = post_exprs_, .ids = post_ids_, .span = select_.span});
    }
    if (!sort_keys_.empty() && !distinct) {
      node = Make(SortNode{
          .input = std::move(node), .keys = std::move(sort_keys_), .span = stmt_.order_by_span});
    }
  };
  // The select list over the node below it: a table column (the column that `column_of` gives
  // for it in that node), an aggregate (its call's column), a constant or a (computed) expression.
  // Every output column is a new column.
  const auto project = [&](const auto& column_of) {
    ProjectNode out{
        .input = std::move(node), .columns = {}, .constants = {}, .ids = {}, .span = select_.span};
    for (std::size_t i = 0; i < select_.items.size(); ++i) {
      const auto [kind, index] = select_.items[i];
      std::optional<Constant> constant;
      BoundColumn column{.index = -1,
                         .id = kNoColumnId,
                         .name = select_.output[i].name,
                         .type = select_.output[i].type};
      switch (kind) {
        case ItemKind::kColumn:
          column.id = column_of(i, select_.columns[index].id);
          column.name = select_.columns[index].name;
          break;
        case ItemKind::kAggregate:
          column.id = select_.aggregates[index].id;
          break;
        case ItemKind::kConstant:
          if (const auto key = GroupedLiteralKey(index)) {
            column.id = key_ids_[*key];
          } else {
            constant = select_.constants[index];
          }
          break;
        case ItemKind::kExpression:
          column.id = select_.expr_columns[index].id;
          break;
      }
      // The column it reads in the node below: a binding's column carries that binding's
      // qualifier, while an aggregate, an expression, a constant and a grouping key carry none.
      column.qualifier = QualifierOf(column.id);
      out.columns.push_back(std::move(column));
      out.constants.push_back(std::move(constant));
      out.ids.push_back(ids_.Next());
      select_.output[i].id = out.ids.back();
    }
    if (select_.constants.empty()) {
      out.constants.clear();
    }
    node = Make(std::move(out));
  };
  switch (shape_) {
    case Shape::kGrouped: {
      // GroupAggregate outputs the keys, then the aggregates (hidden HAVING and ORDER BY ones
      // last); GroupingSets the same, a key NULL in the sets without it.
      if (!grouping_sets_.empty() || !grouping_calls_.empty()) {
        if (grouping_sets_.empty()) {  // GROUPING over a plain GROUP BY: one set, every key
          grouping_sets_.emplace_back(keys_.size());
          std::iota(grouping_sets_.front().begin(), grouping_sets_.front().end(), std::size_t{0});
        }
        node = Make(GroupingSetsNode{.input = std::move(node),
                                     .keys = std::move(keys_),
                                     .key_ids = key_ids_,
                                     .sets = std::move(grouping_sets_),
                                     .aggregates = select_.aggregates,
                                     .grouping = grouping_calls_,
                                     .span = stmt_.group_by_span});
      } else {
        node = Make(GroupAggregateNode{.input = std::move(node),
                                       .keys = std::move(keys_),
                                       .key_ids = key_ids_,
                                       .aggregates = select_.aggregates,
                                       .span = stmt_.group_by_span});
      }
      // Check probes against the grouping output before any HAVING filters can remove rows.
      std::vector<const Expr*> probes;
      probes.reserve(grouped_membership_probes_.size());
      for (const GroupedMembershipProbe& probe : grouped_membership_probes_) {
        probes.push_back(probe.expr.get());
      }
      if (const auto failed = FirstUnsafeUnmatchedOperand(probes, node)) {
        const auto& probe = grouped_membership_probes_.at(*failed);
        return UnsupportedError(probe.message, probe.span);
      }
      above();
      // A plain column is the key it groups by (CheckGrouped made sure there is one).
      project([&](std::size_t item, ColumnId) {
        return key_ids_.at(KeyOfItem(item).value_or(key_ids_.size()));
      });
      break;
    }
    case Shape::kProjection:
      above();
      project([](std::size_t, ColumnId field) { return field; });
      break;
    case Shape::kGlobal: {
      const bool hidden =
          select_.aggregates.size() >
          static_cast<std::size_t>(std::ranges::count_if(
              select_.items, [](const auto& item) { return item.first == ItemKind::kAggregate; }));
      node = Make(AggregateNode{
          .input = std::move(node), .aggregates = select_.aggregates, .span = select_.span});
      above();
      // A Project restores the select list when the Aggregate's output is not it (constants,
      // expressions, hidden aggregates, or columns computed for HAVING -- its own, or a subquery
      // conjunct's probe cast -- or appended by the window stage).
      if (!select_.constants.empty() || !select_.exprs.empty() || hidden || !post_exprs_.empty() ||
          !having_exprs_.empty() || having_join_columns || !windows_.empty()) {
        project([](std::size_t, ColumnId column) { return column; });
      } else {
        for (std::size_t i = 0; i < select_.items.size(); ++i) {
          select_.output[i].id = select_.aggregates[select_.items[i].second].id;  // the call itself
        }
      }
      break;
    }
  }
  if (distinct) {
    const auto& select_list = std::get<ProjectNode>(*node);
    std::vector<BoundColumn> keys;
    std::vector<ColumnId> key_ids;
    for (std::size_t i = 0; i < select_.output.size(); ++i) {
      keys.push_back(BoundColumn{.index = -1,
                                 .id = select_list.ids[i],
                                 .name = select_.output[i].name,
                                 .type = select_.output[i].type});
      key_ids.push_back(ids_.Next());
      select_.output[i].id = key_ids.back();
    }
    node = Make(GroupAggregateNode{.input = std::move(node),
                                   .keys = std::move(keys),
                                   .key_ids = key_ids,
                                   .aggregates = {},
                                   .span = stmt_.distinct_span});
    if (!sort_keys_.empty()) {
      std::vector<SortKey> keys_above;
      for (std::size_t k = 0; k < sort_keys_.size(); ++k) {
        const std::size_t item = sort_items_.at(k);
        keys_above.push_back(SortKey{.column = BoundColumn{.index = -1,
                                                           .id = key_ids.at(item),
                                                           .name = select_.output[item].name,
                                                           .type = select_.output[item].type},
                                     .descending = sort_keys_[k].descending,
                                     .nulls_first = sort_keys_[k].nulls_first});
      }
      node = Make(SortNode{
          .input = std::move(node), .keys = std::move(keys_above), .span = stmt_.order_by_span});
    }
  }
  node = ApplyRowSlice(stmt_, std::move(node));
  // The output ids were recorded where the columns were made (the Project, or the Aggregate's
  // calls); ResolvePositions checks them against what the root outputs.
  return LogicalPlan{.root = std::move(node), .output = std::move(select_.output)};
}

// CAST('YYYY-MM-DD' AS DATE) and 'YYYY-MM-DD'::DATE are the literal DATE 'YYYY-MM-DD' in DuckDB,
// with the same name and value: the literal, spanning the cast. std::nullopt for any other cast,
// which CheckSupported rejects.
std::optional<sql::Literal> DateLiteralOf(const sql::CastExpr& cast) {
  const auto* lit = std::get_if<sql::Literal>(&*cast.operand);
  if (cast.try_cast || cast.type != "DATE" || !cast.type_params.empty() || lit == nullptr ||
      lit->kind != sql::Literal::Kind::kString) {
    return std::nullopt;
  }
  return sql::Literal{
      .kind = sql::Literal::Kind::kDate, .negative = false, .text = lit->text, .span = cast.span};
}

struct FoldDateCastsOf {
  PlannerTrace* trace;
  void FoldDateCasts(sql::Expr& expr) const;
  void FoldDateCastsInBlock(sql::SelectStatement& stmt) const;
  void FoldWindowSpec(sql::WindowSpec& spec) const;

  void FoldGrouping(sql::GroupingElement& element) const {
    for (sql::Expr& expr : element.exprs) {
      FoldDateCasts(expr);
    }
    for (sql::GroupingElement& child : element.elements) {
      FoldGrouping(child);
    }
  }

  void operator()(sql::WindowCall& call) const {
    for (sql::Expr& arg : call.args) {
      FoldDateCasts(arg);
    }
    if (call.filter) {
      FoldDateCasts(**call.filter);
    }
    FoldWindowSpec(call.specification);
  }
  void operator()(sql::ColumnRef& /*column*/) const {}
  void operator()(sql::Literal& /*lit*/) const {}
  void operator()(sql::AggregateCall& call) const {
    if (call.arg.has_value()) {
      FoldDateCasts(**call.arg);
    }
    if (call.filter) {
      FoldDateCasts(**call.filter);
    }
  }
  void operator()(sql::UnaryExpr& unary) const { FoldDateCasts(*unary.operand); }
  void operator()(sql::BinaryExpr& binary) const {
    FoldDateCasts(*binary.left);
    FoldDateCasts(*binary.right);
  }
  void operator()(sql::LikeExpr& like) const {
    FoldDateCasts(*like.operand);
    FoldDateCasts(*like.pattern);
  }
  void operator()(sql::InExpr& in) const {
    FoldDateCasts(*in.operand);
    for (sql::Expr& value : in.list) {
      FoldDateCasts(value);
    }
  }
  void operator()(sql::BetweenExpr& between) const {
    FoldDateCasts(*between.operand);
    FoldDateCasts(*between.low);
    FoldDateCasts(*between.high);
  }
  void operator()(sql::IsNullExpr& is_null) const { FoldDateCasts(*is_null.operand); }
  void operator()(sql::DistinctFromExpr& distinct) const {
    FoldDateCasts(*distinct.left);
    FoldDateCasts(*distinct.right);
  }
  // Into its block too, although CheckSupported refuses the form right after: an unfolded cast
  // inside a block is a programming error for whoever answers it, so J5 inherits none.
  void operator()(sql::SubqueryExpr& s) const {
    if (s.operand.has_value()) {
      FoldDateCasts(**s.operand);
    }
    FoldDateCastsInBlock(*s.query);
  }
  void operator()(sql::FunctionCall& call) const {
    for (sql::Expr& arg : call.args) {
      FoldDateCasts(arg);
    }
  }
  void operator()(sql::CaseExpr& c) const {
    if (c.operand.has_value()) {
      FoldDateCasts(**c.operand);
    }
    for (sql::CaseBranch& branch : c.branches) {
      FoldDateCasts(*branch.when);
      FoldDateCasts(*branch.then);
    }
    if (c.otherwise.has_value()) {
      FoldDateCasts(**c.otherwise);
    }
  }
  void operator()(sql::ExtractExpr& e) const { FoldDateCasts(*e.source); }
  void operator()(sql::CastExpr& cast) const { FoldDateCasts(*cast.operand); }
};

void FoldDateCastsOf::FoldWindowSpec(sql::WindowSpec& spec) const {
  for (sql::Expr& expr : spec.partition_by) {
    FoldDateCasts(expr);
  }
  for (auto& key : spec.order_by) {
    FoldDateCasts(*key.expr);
  }
  if (spec.frame) {
    if (spec.frame->start.offset) {
      FoldDateCasts(**spec.frame->start.offset);
    }
    if (spec.frame->end && spec.frame->end->offset) {
      FoldDateCasts(**spec.frame->end->offset);
    }
  }
}

// Every date cast of a string literal in `expr` as its DATE literal, innermost first (a cast of
// that literal again stays a cast).
void FoldDateCastsOf::FoldDateCasts(sql::Expr& expr) const {
  std::visit(*this, static_cast<sql::ExprNode&>(expr));
  if (const auto* cast = std::get_if<sql::CastExpr>(&expr)) {
    if (std::optional<sql::Literal> date = DateLiteralOf(*cast)) {
      if (trace != nullptr) {
        trace->Decision("binding", "fold_date_cast", TraceOutcome::kApplied, "string_literal");
      }
      expr = sql::Expr(*std::move(date));
    }
  }
}

// Every block of the statement, nested ones included: one folded tree serves every level, so a
// nested CAST('YYYY-MM-DD' AS DATE) is a date literal there too (the binder holds a reference to
// the folded statement, so folding per level would fold a copy nothing reads).
void FoldDateCastsOf::FoldDateCastsInBlock(sql::SelectStatement& stmt) const {
  static_assert(sql::kSelectStatementFields == 21, "revisit this walk");
  static_assert(sql::kSelectItemKinds == 2, "revisit this walk");
  for (auto& window : stmt.windows) {
    FoldWindowSpec(window.specification);
  }
  for (sql::CommonTableExpr& cte : stmt.with) {
    FoldDateCastsInBlock(*cte.query);
  }
  for (sql::SetBranch& branch : stmt.set_operation) {
    FoldDateCastsInBlock(*branch.query);
  }
  for (sql::SelectItem& item : stmt.items) {
    if (sql::SelectExpr* expr = item.expr()) {  // a star has nothing to fold
      FoldDateCasts(*expr);
    }
  }
  for (std::vector<sql::Expr>* clause : {&stmt.where, &stmt.group_by, &stmt.having}) {
    for (sql::Expr& expr : *clause) {
      FoldDateCasts(expr);
    }
  }
  // A grouping element's expressions (ADR 0038), as the plain list's.
  for (sql::GroupingElement& element : stmt.grouping) {
    FoldGrouping(element);
  }
  for (sql::FromItem& item : stmt.from) {  // an ON is a conjunction like WHERE (rule 10)
    for (sql::Expr& expr : item.on) {
      FoldDateCasts(expr);
    }
    if (auto* derived = std::get_if<sql::DerivedTable>(&item.source)) {
      FoldDateCastsInBlock(*derived->query);
    }
  }
  for (sql::OrderItem& item : stmt.order_by) {
    FoldDateCasts(item.expr);
  }
}

sql::SelectStatement FoldDateCasts(sql::SelectStatement stmt, PlannerTrace* trace) {
  if (trace != nullptr) {
    trace->BeginAttempt();
  }
  FoldDateCastsOf{.trace = trace}.FoldDateCastsInBlock(stmt);
  return stmt;
}

// One top-level conjunct of CheckConjuncts: a subquery form by its own rule, anything else by
// RejectCondition's. Where a condition takes values (`values`), only IN keeps a rule of its own:
// EXISTS is a condition there, and a comparison with a subquery one of two values.
arrow::Status CheckConjunct(const sql::Expr& conjunct, bool having) {
  if (const std::optional<SubqueryConjunct> form = AsSubqueryConjunct(conjunct);
      form.has_value() && !form->scalar() && !form->exists()) {
    if (auto r = RejectSubqueryConjunct(*form, having)) {
      return Reject(*r);
    }
    return arrow::Status::OK();
  }
  if (auto r = RejectCondition(conjunct, having, /*values=*/true)) {
    return Reject(*r);
  }
  return arrow::Status::OK();
}

// A conjunct list of a clause that answers subquery conjuncts: WHERE, an inner join's ON and
// HAVING. Each top-level conjunct in written order, a subquery form by its own rule and everything
// else by RejectCondition's -- which is where every other placement of a subquery keeps the
// refusal FirstUnsupportedOf gives it, an OR branch included, since Conjuncts flattens AND alone,
// but for the values and EXISTS conditions a condition that takes values admits (ADR 0041's SQ1).
// The conjuncts are the binder's own (plan::Conjuncts, and FactorSharedConjuncts over it), so what
// this accepts is what the binder intercepts.
arrow::Status CheckConjuncts(const std::vector<sql::Expr>& predicate, bool having) {
  for (const sql::Expr* conjunct : Conjuncts(predicate)) {
    ARROW_RETURN_NOT_OK(CheckConjunct(*conjunct, having));
  }
  return arrow::Status::OK();
}

// The FROM list the binder answers: tables and paths, joined by commas, CROSS JOIN or JOIN ... ON,
// each with an alias or without. What it does not answer parses (ADR 0022) and is answered from J4
// and J6 on. The relation limit comes first, like the parser's depth limit, since every walk of a
// plan is recursive per node; then each item in query order, where its connector precedes its
// source, which precedes its ON.
arrow::Status CheckFromList(const std::vector<sql::FromItem>& from) {
  // The parser makes no block without a FROM item; a compound has none of its own, and CheckBlock
  // never passes one here.
  ANTB1_CHECK(!from.empty());
  for (const sql::FromItem& item : from) {
    // A subquery conjunct of an inner join's ON counts as a WHERE conjunct (ADR 0022). A LEFT
    // JOIN's ON keeps its own rules, where rule 11 filters the null-supplying input rather than
    // the join's rows, which a semi join cannot stand for: a subquery there is refused as it is
    // in any other placement.
    if (item.connector == sql::Connector::kInner) {
      ARROW_RETURN_NOT_OK(CheckConjuncts(item.on, /*having=*/false));
      continue;
    }
    for (const sql::Expr& conjunct : item.on) {
      if (auto r = RejectCondition(conjunct, /*having=*/false)) {
        return Reject(*r);
      }
    }
  }
  return arrow::Status::OK();
}

// Expressions, FROM lists and nested queries the binder does not answer yet are kUnsupported,
// reported (like the parser's own kUnsupported errors) before any name is resolved, so also over
// tables that do not exist, at the first one in query order. The relation limit belongs here too;
// the connectivity check cannot, since it needs the ids of the bound conjuncts (Binder::BindWhere).
// Every relation the statement expands to, sub-plans included, before anything else is checked:
// every walk of a plan recurses per node, so the limit comes first, like the parser's depth limit
// (ADR 0022). A derived table, a CTE reference or a subquery expression counts 1 plus its body, so
// a chain of CTEs that each join the previous one with itself is rejected before any sub-plan is
// bound, whether the chain is referenced from a FROM list or from a subquery in an expression.
arrow::Status CheckRelationLimit(const sql::SelectStatement& stmt, PlannerTrace* trace) {
  const std::optional<RelationOverflow> over = RelationsExceedLimit(stmt, trace);
  if (!over.has_value()) {
    return arrow::Status::OK();
  }
  // A FROM item of the outermost block reports at its connector, or at the item itself when it is
  // the first; one of that block's subqueries has no item of its own and carries its span, and so
  // does an item of a UNION ALL's block, since the UNION ALL has no FROM list of its own.
  const SourceSpan span = [&] {
    if (over->span.has_value()) {
      return *over->span;
    }
    const sql::FromItem& item = stmt.from[over->item];
    return item.connector == sql::Connector::kFirst ? item.span : item.connector_span;
  }();
  return Reject(Rejection{
      .span = span,
      .message = std::format("a query of more than {} relations is not supported", kMaxRelations)});
}

// A compound's own clauses: the ORDER BY, LIMIT and OFFSET after its last branch, which ADR 0036's
// X5 answers (its WITH list is answered), at the first of them in the query.
std::optional<Rejection> RejectCompoundTail(const sql::SelectStatement& stmt) {
  const auto on = [&stmt](std::string_view clause) {
    return std::format("{} on {} is not supported", clause, CompoundName(stmt));
  };
  if (!stmt.order_by.empty()) {
    return Rejection{.span = stmt.order_by_span, .message = on("ORDER BY")};
  }
  const bool limit_first =
      stmt.limit.has_value() &&
      (!stmt.offset.has_value() || stmt.limit_span.offset < stmt.offset_span.offset);
  if (limit_first) {
    return Rejection{.span = stmt.limit_span, .message = on("LIMIT")};
  }
  if (stmt.offset.has_value()) {
    return Rejection{.span = stmt.offset_span, .message = on("OFFSET")};
  }
  return std::nullopt;
}

// A GROUP BY element in grouping-set syntax (ADR 0038): its expressions are checked as any GROUP BY
// item's, its elements in turn. A plain key at the top (next to a ROLLUP, say) may hold a
// subquery's value as any key does (ADR 0041's SQ2b); one inside ROLLUP, CUBE or GROUPING SETS may
// not, as no constant may there (decision 8). An alias or a position there names a select item,
// which binds as a key.
arrow::Status CheckGroupingElement(const sql::GroupingElement& element, bool inside = false) {
  for (const sql::Expr& expr : element.exprs) {
    if (const std::optional<SourceSpan> subquery = FirstSubquerySpan(expr); inside && subquery) {
      return Reject(
          Rejection{.span = *subquery,
                    .message = "a subquery inside ROLLUP, CUBE or GROUPING SETS is not supported"});
    }
    ARROW_RETURN_NOT_OK(CheckValue(expr, /*values=*/!inside));
  }
  const bool sets = element.kind == sql::GroupingElement::Kind::kRollup ||
                    element.kind == sql::GroupingElement::Kind::kCube ||
                    element.kind == sql::GroupingElement::Kind::kSets;
  for (const sql::GroupingElement& inner : element.elements) {
    ARROW_RETURN_NOT_OK(CheckGroupingElement(inner, inside || sets));
  }
  return arrow::Status::OK();
}

arrow::Status CheckBlock(const sql::SelectStatement& stmt, bool subquery_expression,
                         std::string_view& gate) {
  static_assert(sql::kSelectStatementFields == 21, "revisit this walk");
  static_assert(sql::kSelectItemKinds == 2, "revisit this walk");
  if (!stmt.set_operation.empty()) {
    // A compound keeps its clauses in its branches, which ReachableBlocks lists before it, so what
    // is left is its tail and its operators, every one of which ADR 0039 answers (X4b to X4d); its
    // FROM list is empty, which CheckFromList must never see. A nested compound is a reachable
    // block of its own, checked the same way.
    // A subquery's slice can only be admitted once its correlation is bound.
    if (!subquery_expression || (!stmt.limit && !stmt.offset)) {
      if (auto r = RejectCompoundTail(stmt)) {
        gate = "compound_tail";
        return Reject(*r);
      }
    }
    return arrow::Status::OK();
  }
  gate = "select_window";
  for (const auto& item : stmt.items) {
    if (item.expr() != nullptr) {
      ARROW_RETURN_NOT_OK(ValidateWindows(*item.expr(), true));
    }
  }
  gate = "order_window";
  for (const auto& item : stmt.order_by) {
    ARROW_RETURN_NOT_OK(ValidateWindows(item.expr, true));
  }
  for (const auto* clause : {&stmt.where, &stmt.group_by, &stmt.having}) {
    gate = clause == &stmt.where ? "where_window" : "group_window";
    if (clause == &stmt.having) {
      gate = "having_window";
    }
    for (const auto& expr : *clause) {
      ARROW_RETURN_NOT_OK(ValidateWindows(expr, false));
    }
  }
  gate = "grouping_set_window";
  for (const auto* expr : sql::GroupingExprs(stmt.grouping)) {
    ARROW_RETURN_NOT_OK(ValidateWindows(*expr, false));
  }
  gate = "join_window";
  for (const auto& item : stmt.from) {
    for (const auto& expr : item.on) {
      ARROW_RETURN_NOT_OK(ValidateWindows(expr, false));
    }
  }
  if (!stmt.windows.empty()) {
    gate = "named_window";
    return UnsupportedError("W7: named WINDOW definitions are not supported",
                            stmt.windows.front().span);
  }
  // A select item, a plain GROUP BY key, an ORDER BY item and an aggregate's argument may hold a
  // subquery's value (ADR 0041's SQ2).
  gate = "select_value";
  for (const sql::SelectItem& item : stmt.items) {
    if (const sql::SelectExpr* expr = item.expr()) {  // a star's names bind later (BindSelectList)
      ARROW_RETURN_NOT_OK(CheckValue(*expr, /*values=*/true));
    }
  }
  gate = "join_condition";
  ARROW_RETURN_NOT_OK(CheckFromList(stmt.from));
  gate = "where_condition";
  ARROW_RETURN_NOT_OK(CheckConjuncts(stmt.where, /*having=*/false));
  gate = "group_value";
  for (const sql::Expr& expr : stmt.group_by) {
    ARROW_RETURN_NOT_OK(CheckValue(expr, /*values=*/true));
  }
  gate = "grouping_set";
  for (const sql::GroupingElement& element : stmt.grouping) {
    ARROW_RETURN_NOT_OK(CheckGroupingElement(element));
  }
  gate = "having_condition";
  ARROW_RETURN_NOT_OK(CheckConjuncts(stmt.having, /*having=*/true));
  gate = "order_value";
  for (const sql::OrderItem& item : stmt.order_by) {
    ARROW_RETURN_NOT_OK(CheckValue(item.expr, /*values=*/true));
  }
  return arrow::Status::OK();
}

// A discarded subquery can request a bounded key scan in just one order.
// UNION ALL can lose an arm before or after aggregate placement, but a movable
// predicate can only rule one out via a visible constant (TruthInBranch).
// BindSelectList exposes only literal items this way, including retyped NULLs.
// Widening a branch column cannot introduce another constant (ADR 0044, J16).
bool MayDiscardOrder(const ReachableBlock& block, std::size_t index, PlannerTrace* trace) {
  const auto decide = [&](bool discard, std::string_view reason) {
    if (trace != nullptr) {
      trace->Decision("binding", "discard_order",
                      discard ? TraceOutcome::kApplied : TraceOutcome::kRejected, reason,
                      {{"block_index", index}, {"max_from", block.max_from}});
    }
    return discard;
  };
  if (block.max_from < 3) {
    return decide(false, "too_few_inputs");
  }
  if (block.subquery_expression) {
    return decide(true, "subquery_expression");
  }
  const auto& branches = block.query->set_operation;
  const auto union_all = [](const sql::SetBranch& branch) {
    return branch.op == sql::SetOp::kUnion && branch.all;
  };
  if (std::ranges::none_of(branches, union_all)) {
    return decide(false, "no_union_all");
  }
  // Include the first branch even though the operator is on the next one.
  const bool literal = std::ranges::any_of(branches, [](const sql::SetBranch& branch) {
    return std::ranges::any_of(branch.query->items, [](const sql::SelectItem& item) {
      const auto* expr = item.expr();
      return expr != nullptr && std::holds_alternative<sql::Literal>(*expr);
    });
  });
  return decide(literal, literal ? "literal_arm" : "no_literal_arm");
}

// What antb1 answers, over the whole statement: the relation limit first, like the parser's depth
// limit, then every block the statement reaches -- its own, each derived table's, each subquery's,
// a UNION ALL's blocks before the UNION ALL itself, and the body of each CTE a reached block
// references. A static walk over names, so every kUnsupported is reported before any name resolves,
// and an unreferenced CTE is not checked at all, as DuckDB never binds one.
arrow::Status CheckSupported(const sql::SelectStatement& stmt, PlannerTrace* trace,
                             bool* can_bind_final = nullptr) {
  ARROW_RETURN_NOT_OK(CheckRelationLimit(stmt, trace));
  if (can_bind_final != nullptr) {
    *can_bind_final = true;
  }
  const auto blocks = ReachableBlocks(stmt, trace);
  for (std::size_t i = 0; i < blocks.size(); ++i) {
    const auto& block = blocks[i];
    std::string_view gate;
    const auto status = CheckBlock(*block.query, block.subquery_expression, gate);
    if (trace != nullptr) {
      trace->Decision("binding", "check_block",
                      status.ok() ? TraceOutcome::kApplied : TraceOutcome::kFailed,
                      status.ok() ? "supported" : gate,
                      {{"block_index", i}, {"subquery", block.subquery_expression}});
    }
    ARROW_RETURN_NOT_OK(status);
    if (can_bind_final != nullptr && MayDiscardOrder(block, i, trace)) {
      *can_bind_final = false;
    }
  }
  return arrow::Status::OK();
}

// Rule 1 of ADR 0022: the name a qualified column reference uses for a FROM item's binding — its
// alias, else a CTE's name as written, else a table's name as written, else a path's
// PathBindingName, else, for a derived table with no alias, `unnamed_subquery` and then
// `unnamed_subquery2`, `unnamed_subquery3`... counting the unaliased derived tables of this block
// alone, as DuckDB names them.
std::string BindingName(const sql::FromItem& item, std::size_t& unnamed) {
  if (item.alias.has_value()) {
    return *item.alias;
  }
  const sql::TableRef* table = item.table();
  if (table == nullptr) {
    ++unnamed;
    return unnamed == 1 ? "unnamed_subquery" : std::format("unnamed_subquery{}", unnamed);
  }
  return table->kind == sql::TableRef::Kind::kPath ? PathBindingName(table->name) : table->name;
}

}  // namespace

// The CTEs a block can see: its own list up to the one being bound, over the frames of the blocks
// around it. `outer` of the frame a CTE was declared in is the scope its body binds against, which
// is its definition site and not whatever block referenced it.
struct CteFrame {
  std::vector<const sql::CommonTableExpr*> visible;
  const CteFrame* outer = nullptr;
  const Scope* scope = nullptr;  // the scope enclosing the block that declared these
  // Per CTE of this block's list, the frame its body binds in: the one holding the CTEs before it.
  std::unordered_map<const sql::CommonTableExpr*, const CteFrame*> declared;

  [[nodiscard]] const sql::CommonTableExpr* Find(std::string_view name) const {
    const std::string lower = AsciiLower(name);
    for (const CteFrame* frame = this; frame != nullptr; frame = frame->outer) {
      const auto it = std::ranges::find_if(frame->visible, [&lower](const sql::CommonTableExpr* c) {
        return AsciiLower(c->name) == lower;
      });
      if (it != frame->visible.end()) {
        return *it;
      }
    }
    return nullptr;
  }

  // A CTE's body binds at its definition site: the scope and the frame of the block that declared
  // it, never the block that referenced it.
  [[nodiscard]] const Scope* ScopeOf(const sql::CommonTableExpr* cte) const {
    for (const CteFrame* frame = this; frame != nullptr; frame = frame->outer) {
      if (std::ranges::contains(frame->visible, cte)) {
        return frame->scope;
      }
    }
    return nullptr;
  }

  [[nodiscard]] const CteFrame* ScopeFrameOf(const sql::CommonTableExpr* cte) const {
    for (const CteFrame* frame = this; frame != nullptr; frame = frame->outer) {
      const auto it = frame->declared.find(cte);
      if (it != frame->declared.end()) {
        return it->second;
      }
    }
    return nullptr;
  }
};

namespace {

// Test eligibility before spending the statement's overlap budget or requesting a rebind.
// Only the outermost plain grouping can consume the alternative directly. With a slice,
// the sort must separate all groups so a retry cannot select a different row at the cutoff.
bool Binder::CanReorderResultGroups() const {
  if (shape_ != Shape::kGrouped || scope_.cte_frame()->outer != nullptr || stmt_.distinct ||
      has_windows_ || !grouping_sets_.empty() || !stmt_.having.empty() || !post_exprs_.empty() ||
      !input_exprs_.empty() || !aggregate_masks_.exprs.empty() || !blocks_.front().slot.empty() ||
      !row_tail_.empty() || !CanReorderGroups(keys_, select_.aggregates)) {
    return false;
  }
  return !HasRowSlice(stmt_) || std::ranges::all_of(key_ids_, [&](ColumnId id) {
    return std::ranges::any_of(sort_keys_, [&](const SortKey& key) { return key.column.id == id; });
  });
}

arrow::Result<BoundBlock> BindBlock(const sql::SelectStatement& stmt, const Catalog& catalog,
                                    const BindOptions& options, ColumnIdSource& ids,
                                    RowEstimates& estimates, const CteFrame* ctes,
                                    const Scope* outer, bool outer_encloses = false,
                                    const SubqueryContext* exists = nullptr,
                                    Visibility outer_visible = {}, bool has_preceding_scope = false,
                                    bool capture_compound_order = false);
BoundBlock BoundBlockOf(LogicalPlan plan);

// Rule 7: the binding's column names. The alias list renames the leading columns, each losing its
// own name, and the de-duplication then runs over the result -- so `(SELECT 1 AS x, 2 AS x) s`
// gives `x`, `x_1`, and `AS g(a, a)` gives `a`, `a_1`, as in DuckDB. A list longer than the block's
// select list is a bind error for a derived table and has its extra names dropped for a CTE, which
// is DuckDB's asymmetry (ADR 0022's J4 note).
arrow::Status ApplyColumnNames(std::vector<BindingColumn>& columns,
                               const std::vector<std::string>& names, bool is_cte,
                               SourceSpan names_span, std::string_view what) {
  if (names.size() > columns.size() && !is_cte) {
    return BindError(std::format("{} has {} columns available but {} columns specified", what,
                                 columns.size(), names.size()),
                     names_span);
  }
  for (std::size_t i = 0; i < std::min(names.size(), columns.size()); ++i) {
    columns[i].name = names[i];
  }
  // The first free `base_N`, N from 1, over the names taken so far, compared case-insensitively.
  std::vector<std::string> taken;
  taken.reserve(columns.size());
  const auto used = [&taken](const std::string& name) {
    const std::string lower = AsciiLower(name);
    return std::ranges::contains(taken, lower);
  };
  for (BindingColumn& column : columns) {
    if (used(column.name)) {
      const std::string base = column.name;
      for (int n = 1; used(column.name); ++n) {
        column.name = std::format("{}_{}", base, n);
      }
    }
    taken.push_back(AsciiLower(column.name));
  }
  return arrow::Status::OK();
}

// Derived arms must preserve row multiplicity. A scalar consumer can also
// aggregate the joined rows for each binding.
bool IsPlainBindingProjection(const sql::SelectStatement& stmt, bool allow_aggregate = false) {
  return !stmt.distinct && !HasGroupBy(stmt) && stmt.having.empty() && stmt.order_by.empty() &&
         !stmt.limit.has_value() && !stmt.offset.has_value() &&
         std::ranges::all_of(stmt.items, [allow_aggregate](const sql::SelectItem& item) {
           const auto* expr = item.expr();
           return expr == nullptr || std::holds_alternative<sql::ColumnRef>(*expr) ||
                  std::holds_alternative<sql::Literal>(*expr) ||
                  (allow_aggregate && std::holds_alternative<sql::AggregateCall>(*expr));
         });
}

bool IsBindingColumnEquality(const sql::Expr& expr) {
  const auto columns = [](const sql::Expr& left, const sql::Expr& right) {
    return std::holds_alternative<sql::ColumnRef>(left) &&
           std::holds_alternative<sql::ColumnRef>(right);
  };
  if (const auto* binary = std::get_if<sql::BinaryExpr>(&expr)) {
    return binary->op == sql::BinaryOp::kEq && columns(*binary->left, *binary->right);
  }
  const auto* distinct = std::get_if<sql::DistinctFromExpr>(&expr);
  return distinct != nullptr && distinct->negated && columns(*distinct->left, *distinct->right);
}

bool HasPlainBindingConditions(const std::vector<sql::Expr>& conditions) {
  return std::ranges::all_of(Conjuncts(conditions), [](const sql::Expr* condition) {
    return IsBindingColumnEquality(*condition);
  });
}

// Admit simple projections on the arms of one join. The unnesting rule
// supplies any missing binding columns on an arm that needs them.
bool HasBindingInputs(const sql::SelectStatement& stmt, bool scalar) {
  if (!IsPlainBindingProjection(stmt, /*allow_aggregate=*/scalar && stmt.from.size() == 2) ||
      !stmt.where.empty()) {
    return false;
  }
  if (stmt.from.size() == 1) {
    return !scalar;
  }
  if (stmt.from.size() != 2) {
    return false;
  }
  const auto& second = stmt.from.back();
  return second.connector != sql::Connector::kComma && HasPlainBindingConditions(second.on);
}

// One FROM item's binding: a table, a path, or a sub-plan over a derived table or a CTE reference.
// `siblings` is the scope of the bindings before it, which a sub-plan binds against so that a
// lateral reference is found and exits 4 (rule 9) instead of reporting a missing column.
arrow::Result<Binding> BindFromItem(const sql::FromItem& item, const Catalog& catalog,
                                    const BindOptions& options, ColumnIdSource& ids,
                                    RowEstimates& estimates, const CteFrame& ctes,
                                    const std::vector<Binding>& siblings, const Scope* outer,
                                    std::size_t& unnamed, std::vector<LogicalPlan>& sub_plans,
                                    std::optional<Visibility> binding_visibility) {
  std::string name = BindingName(item, unnamed);
  const sql::TableRef* ref = item.table();
  const sql::CommonTableExpr* cte = ref == nullptr ? nullptr : ctes.Find(ref->name);
  if (ref != nullptr && cte == nullptr) {
    ARROW_ASSIGN_OR_RAISE(auto table, ResolveTable(*ref, catalog));
    return Binding::OfTable(std::move(name),
                            TableSource{.table = std::move(table),
                                        .table_name = ref->name,
                                        .span = ref->span,
                                        .kind = ref->kind},
                            ids);
  }
  // A sub-plan. A CTE's body binds in the frame and scope of its definition site, a derived table's
  // in this block's frame and against the siblings before it.
  const sql::SelectStatement& block =
      cte == nullptr ? *std::get<sql::DerivedTable>(item.source).query : *cte->query;
  const CteFrame* frame = cte == nullptr ? &ctes : ctes.ScopeFrameOf(cte);
  // A sole projected input can use the same binding as the containing EXISTS or membership
  // block. A CTE must be declared in that block so its lookup uses the declaration's visibility.
  const sql::TableRef* leaf = block.from.size() == 1 ? block.from.front().table() : nullptr;
  const bool carries_binding = binding_visibility.has_value() &&
                               (cte == nullptr || ctes.declared.contains(cte)) &&
                               IsPlainBindingProjection(block) && leaf != nullptr &&
                               frame != nullptr && frame->Find(leaf->name) == nullptr &&
                               block.with.empty() && HasPlainBindingConditions(block.where);
  const Visibility enclosing_visibility = binding_visibility.value_or(Visibility{});
  // The earlier input can shadow an enclosing name, but reading the earlier input would be a
  // lateral join. Keep it in the lookup chain so the binder can distinguish those two cases.
  const bool checks_siblings = carries_binding && cte == nullptr && !siblings.empty();
  const Scope preceding(siblings, outer, checks_siblings ? enclosing_visibility : Visibility{});
  const Scope* parent = outer;
  if (!carries_binding || checks_siblings) {
    parent = cte == nullptr ? &preceding : ctes.ScopeOf(cte);
  }
  ARROW_ASSIGN_OR_RAISE(
      BoundBlock bound,
      BindBlock(block, catalog, options, ids, estimates, frame, parent, carries_binding, nullptr,
                carries_binding && !checks_siblings ? enclosing_visibility : Visibility{},
                checks_siblings));
  std::vector<BindingColumn> columns = std::move(bound.columns);
  // A column alias list after a CTE name is rejected by the parser (rule 7), so a CTE's list is
  // always the one written where it was declared.
  const std::vector<std::string>& names = cte == nullptr ? item.columns : cte->columns;
  const SourceSpan span = cte == nullptr ? item.columns_span : cte->columns_span;
  ARROW_RETURN_NOT_OK(ApplyColumnNames(columns, names, /*is_cte=*/cte != nullptr, span,
                                       std::format("table \"{}\"", name)));
  sub_plans.push_back(std::move(bound.plan));
  return Binding::OfPlan(std::move(name), sub_plans.back().root, std::move(columns),
                         cte == nullptr ? std::string{} : cte->name);
}

// A type as a set operation's refusal names it: FLOAT for a DOUBLE that holds FLOAT values (D11).
std::string SetTypeName(LogicalType type, bool stored_as_float) {
  return stored_as_float ? std::string("FLOAT") : ToString(type);
}

// The first leaf of a compound's tree, in written order.
const sql::SetTree& FirstLeaf(const sql::SetTree& tree) {
  const sql::SetTree* first = &tree;
  while (first->leaf == nullptr) {
    first = &first->operands.front();
  }
  return *first;
}

// The term of a run of `op` other than UNION ALL, which stays a UnionAllNode (ADR 0039).
SetTermKind TermKind(sql::SetOp op, bool all) {
  switch (op) {
    case sql::SetOp::kUnion:
      ANTB1_CHECK(!all);
      return SetTermKind::kUnion;
    case sql::SetOp::kIntersect:
      return all ? SetTermKind::kIntersectAll : SetTermKind::kIntersect;
    case sql::SetOp::kExcept:
      return all ? SetTermKind::kExceptAll : SetTermKind::kExcept;
  }
  return SetTermKind::kUnion;
}

// A compound (ADR 0036, ADR 0039): its tree (sql::SetOperationTree) bound in four passes.
// - Bind: each leaf as a block of its own, in written order, from the one id source, in the
//   compound's CTE frame and against its scope -- so its WITH list is every leaf's, and a name that
//   only an enclosing FROM item has is a lateral reference, as in a derived table's block. A run's
//   column counts are checked as DuckDB checks them, a bind error at the operator before the first
//   operand that differs: a run that DuckDB splices (UNION, ALL or not) after all its operands, any
//   other run after each operand, as its binary nodes are.
// - Type: each column folds along the tree, a run's operands in written order (UnionAllType), and
//   every edge must widen exactly, the one cast the executor runs (CastExpr); a refusal points at
//   the first select item in the query that fails and names the run's operator. A NULL item is the
//   fold's identity (ADR 0037's NL3), and a column of NULL items only is refused.
// - Cast: each leaf whose column is of another type is cast once, straight to the root's type, a
//   NULL item computed there as a NULL of that type: exact widenings compose and keep equality, so
//   every inner node holds the root's types too.
// - Build: a run of UNION ALL is a UnionAllNode, and a maximal region of the other operators one
//   SetOperationNode, whose inputs are the region's leaves and UNION ALL subtrees in written order
//   and whose formula is the region's runs in postfix. Every node's ids are new, since no input
//   defines its rows. The names are the first leaf's, and the FLOAT flag the AND over the leaves:
//   FLOAT and DOUBLE values make a DOUBLE in DuckDB, whose literals do not fold at FLOAT precision.
class SetOperationBinder {
 public:
  // `outer_encloses` and `outer_visible` as BindBlock takes them: a subquery's set operation binds
  // each arm as a subquery's block, so that an arm that reads an enclosing column binds as
  // correlated and the caller refuses it (ADR 0041's decision 7); a derived table's or a CTE's
  // binds them as its own blocks, where such a name is a lateral reference.
  SetOperationBinder(const Catalog& catalog, const BindOptions& options, ColumnIdSource& ids,
                     RowEstimates& estimates, const CteFrame& own, const Scope* outer,
                     bool outer_encloses, Visibility outer_visible, bool capture_order)
      : catalog_(catalog),
        options_(options),
        ids_(ids),
        estimates_(estimates),
        own_(own),
        outer_(outer),
        outer_encloses_(outer_encloses),
        outer_visible_(outer_visible),
        capture_order_(capture_order) {}

  arrow::Result<BoundBlock> Bind(const sql::SetTree& tree) {
    ANTB1_CHECK(tree.leaf == nullptr);
    ARROW_ASSIGN_OR_RAISE(const std::size_t width, BindLeaves(tree));
    std::vector<Column> columns;
    columns.reserve(width);
    for (std::size_t i = 0; i < width; ++i) {
      Column column = Fold(tree, i);
      if (!column.failed && !column.type.has_value()) {
        // NULL in every leaf: DuckDB's NULL type, which no column of antb1 holds.
        Refuse(0, i, "all_null",
               std::format("a {} column whose values are all NULL is not supported",
                           SetOperatorName(tree.op, tree.all)));
      }
      columns.push_back(column);
    }
    if (first_.has_value()) {
      return Reject(Rejection{.span = leaves_[first_->leaf].spans[first_->column],
                              .message = std::move(first_->message)});
    }
    for (std::size_t i = 0; i < leaves_.size(); ++i) {
      Cast(i, columns);
    }
    Built root = Build(tree);
    std::vector<OutputColumn> output;
    output.reserve(width);
    for (std::size_t i = 0; i < width; ++i) {
      output.push_back(OutputColumn{.name = leaves_.front().plan.output[i].name,
                                    .type = root.columns[i].type,
                                    .id = root.columns[i].id,
                                    .stored_as_float = columns[i].stored_as_float});
    }
    BoundBlock bound =
        BoundBlockOf(LogicalPlan{.root = std::move(root.node), .output = std::move(output)});
    bound.spans = std::move(leaves_.front().spans);
    if (capture_order_) {
      auto& names = bound.compound_order_names;
      for (auto& leaf : leaves_) {
        auto& arm = leaf.order_names;
        names.sources.merge(arm.sources);
        names.selected_sources.merge(arm.selected_sources);
        names.output_names.merge(arm.output_names);
      }
    }
    return bound;
  }

  static arrow::Status BindSlice(const sql::SelectStatement& stmt, BoundBlock& bound) {
    SortNode sort{.input = bound.plan.root, .span = stmt.order_by_span};
    for (const auto& item : stmt.order_by) {
      ARROW_ASSIGN_OR_RAISE(const auto position, OrderColumn(item, bound));
      const auto& column = bound.plan.output.at(position);
      if (!std::ranges::contains(sort.keys, column.id,
                                 [](const SortKey& key) { return key.column.id; })) {
        sort.keys.push_back({.column = {.id = column.id, .name = column.name, .type = column.type},
                             .descending = item.descending,
                             .nulls_first = item.nulls == sql::NullsOrder::kFirst});
      }
    }
    if (!sort.keys.empty() && HasRowSlice(stmt)) {
      bound.plan.root = Make(std::move(sort));
    }
    bound.plan.root = ApplyRowSlice(stmt, bound.plan.root);
    return arrow::Status::OK();
  }

 private:
  static arrow::Result<std::size_t> OrderColumn(const sql::OrderItem& item,
                                                const BoundBlock& bound) {
    const std::size_t width = bound.columns.size();
    if (const auto* literal = std::get_if<sql::Literal>(&item.expr)) {
      ARROW_ASSIGN_OR_RAISE(const auto position, PositionOf(*literal, width, "ORDER BY"));
      if (position) {
        return *position;
      }
    }
    if (const auto* name = std::get_if<sql::ColumnRef>(&item.expr);
        name != nullptr && name->qualifier.empty()) {
      const auto wanted = AsciiLower(name->name);
      const auto& names = bound.compound_order_names;
      // Preserve the first arm's position even when the name comes
      // from an operand of a nested compound.
      if (const auto output = names.output_names.find(wanted); output != names.output_names.end()) {
        return output->second;
      }
      // DuckDB resolves a bare name against the first arm that exposes
      // it, then looks for that qualified reference in the selected items.
      std::string qualifier;
      if (const auto source = names.sources.find(wanted); source != names.sources.end()) {
        const auto& source_qualifier = source->second;
        if (!source_qualifier) {
          return BindError(std::format("ambiguous ORDER BY column '{}'", name->name), name->span);
        }
        qualifier = *source_qualifier;
      }
      if (!names.selected_sources.contains({wanted, qualifier})) {
        return BindError(std::format("could not ORDER BY column '{}'", name->name), name->span);
      }
    }
    return UnsupportedError(
        "ORDER BY in a correlated set slice requires an output name or position", item.expr.span());
  }

  struct Leaf {
    LogicalPlan plan;
    CompoundOrderNames order_names;
    std::vector<SourceSpan> spans;  // per column, what a refusal points at
    SourceSpan span;                // the leaf's query
    LogicalNodePtr input;           // the plan, cast to the root's types (Cast)
    std::vector<BoundColumn> reads;
  };
  struct Column {
    ValueType type;  // std::nullopt: NULL so far, the fold's identity (ADR 0037's NL3)
    bool stored_as_float = true;
    bool failed = false;  // refused below: no further refusal of this column above it
  };
  struct Refusal {
    std::size_t leaf = 0;
    std::size_t column = 0;
    std::string message;
  };
  struct Built {
    LogicalNodePtr node;
    std::vector<BoundColumn> columns;
  };

  // The leaves of `tree` bound in written order, and its column count.
  arrow::Result<std::size_t> BindLeaves(const sql::SetTree& tree) {
    if (tree.leaf != nullptr) {
      // An arm expands its stars, even the arm of an EXISTS's set operation: the set operation
      // types every column.
      ARROW_ASSIGN_OR_RAISE(BoundBlock bound,
                            BindBlock(*tree.leaf, catalog_, options_, ids_, estimates_, &own_,
                                      outer_, outer_encloses_, /*exists=*/nullptr, outer_visible_,
                                      /*has_preceding_scope=*/false, capture_order_));
      ANTB1_CHECK(bound.spans.size() == bound.plan.output.size());
      const std::size_t width = bound.plan.output.size();
      index_.emplace(&tree, leaves_.size());
      leaves_.push_back(Leaf{.plan = std::move(bound.plan),
                             .order_names = std::move(bound.compound_order_names),
                             .spans = std::move(bound.spans),
                             .span = tree.leaf->span});
      return width;
    }
    const bool spliced = tree.op == sql::SetOp::kUnion;
    std::vector<std::size_t> widths;
    widths.reserve(tree.operands.size());
    const auto check = [&](std::size_t k) -> arrow::Status {
      if (widths[k] != widths.front()) {
        if (options_.trace != nullptr) {
          options_.trace->Decision(
              "binding", "set_column", TraceOutcome::kRejected, "width_mismatch",
              {{"operand", k}, {"expected", widths.front()}, {"columns", widths[k]}});
        }
        return BindError(
            "Set operations can only apply to expressions with the same number of result columns",
            FirstLeaf(tree.operands[k]).op_span);
      }
      return arrow::Status::OK();
    };
    for (const sql::SetTree& operand : tree.operands) {
      ARROW_ASSIGN_OR_RAISE(const std::size_t width, BindLeaves(operand));
      widths.push_back(width);
      if (!spliced) {
        ARROW_RETURN_NOT_OK(check(widths.size() - 1));
      }
    }
    for (std::size_t k = 1; spliced && k < widths.size(); ++k) {
      ARROW_RETURN_NOT_OK(check(k));
    }
    return widths.front();
  }

  std::size_t LeafIndex(const sql::SetTree& tree) const { return index_.at(&FirstLeaf(tree)); }

  void Refuse(std::size_t leaf, std::size_t column, std::string_view reason, std::string message) {
    if (options_.trace != nullptr) {
      options_.trace->Decision("binding", "set_column", TraceOutcome::kRejected, reason,
                               {{"leaf_index", leaf}, {"column_index", column}});
    }
    if (!first_.has_value() || std::pair(leaf, column) < std::pair(first_->leaf, first_->column)) {
      first_ = Refusal{.leaf = leaf, .column = column, .message = std::move(message)};
    }
  }

  // Column i of `tree`, folded along it; refusals go to first_.
  Column Fold(const sql::SetTree& tree, std::size_t i) {
    if (tree.leaf != nullptr) {
      const OutputColumn& out = leaves_[index_.at(&tree)].plan.output[i];
      if (out.null_item) {
        return Column{};
      }
      return Column{.type = out.type, .stored_as_float = out.stored_as_float};
    }
    // The operands in written order, each folded into the run's type as soon as it is known, so
    // the first item in the query that fails is refused: a later operand is not folded once an
    // earlier one fails, nor is the run once an operand's own fold failed below it. A run DuckDB
    // does not splice (INTERSECT, EXCEPT) is its binary nodes, ((A op B) op C): each step's two
    // sides must widen exactly to that step's type, as the whole run's operands must to its type
    // below.
    const std::string name = SetOperatorName(tree.op, tree.all);
    const bool binary = tree.op != sql::SetOp::kUnion;
    const auto not_exact = [&](std::size_t leaf, LogicalType from, LogicalType to) {
      Refuse(
          leaf, i, "lossy_conversion",
          std::format("{} of {} and {} values is not supported ({} does not widen exactly to {})",
                      name, ToString(to), ToString(from), ToString(from), ToString(to)));
      return Column{.failed = true};
    };
    std::vector<Column> parts;
    parts.reserve(tree.operands.size());
    Column column;
    const sql::SetTree* typed = nullptr;  // the operand that first gave `column` a type
    for (const sql::SetTree& operand : tree.operands) {
      parts.push_back(Fold(operand, i));
      const Column& next = parts.back();
      if (next.failed) {
        return Column{.failed = true};
      }
      if (!next.type.has_value()) {
        continue;
      }
      if (!column.type.has_value()) {
        column = next;
        typed = &operand;
        continue;
      }
      const std::optional<LogicalType> type =
          UnionAllType(*column.type, *next.type, options_.trace);
      if (!type.has_value()) {
        // DuckDB makes a FLOAT of FLOAT and integer or DECIMAL values, which antb1 reads as DOUBLE.
        const auto exact_number = [](LogicalType t) {
          return IsInteger(t) || t == LogicalType::kDecimal;
        };
        const bool d11 = (column.stored_as_float && exact_number(*next.type)) ||
                         (next.stored_as_float && exact_number(*column.type));
        Refuse(LeafIndex(operand), i, d11 ? "float_precision" : "incompatible_types",
               std::format("{} of {} and {} values is not supported{}", name,
                           SetTypeName(*column.type, column.stored_as_float),
                           SetTypeName(*next.type, next.stored_as_float),
                           d11 ? " (antb1 reads FLOAT as DOUBLE, divergence D11)" : ""));
        return Column{.failed = true};
      }
      if (binary && !IsExactWidening(*column.type, *type)) {
        // The left side folded so far: refused at its first typed operand, past NULL items.
        return not_exact(LeafIndex(*typed), *column.type, *type);
      }
      if (binary && !IsExactWidening(*next.type, *type)) {
        return not_exact(LeafIndex(operand), *next.type, *type);
      }
      column.type = *type;
      column.stored_as_float = column.stored_as_float && next.stored_as_float;
    }
    if (!column.type.has_value()) {
      return column;  // NULL in every leaf below: the identity, up to the parent
    }
    const LogicalType to = column.type.value_or(LogicalType::kInteger);  // has a value here
    for (std::size_t k = 0; k < parts.size(); ++k) {
      if (!parts[k].type.has_value()) {
        continue;
      }
      const LogicalType from = parts[k].type.value_or(to);  // has a value here
      if (!IsExactWidening(from, to)) {
        return not_exact(LeafIndex(tree.operands[k]), from, to);
      }
    }
    return column;
  }

  // The leaf's plan, its columns of another type cast below the compound to the root's.
  void Cast(std::size_t index, const std::vector<Column>& columns) {
    auto& leaf = leaves_[index];
    std::vector<ExprPtr> casts;
    std::vector<ColumnId> cast_ids;
    for (std::size_t i = 0; i < columns.size(); ++i) {
      const OutputColumn& out = leaf.plan.output[i];
      // Every column has a type here: one of NULL items only was refused.
      const LogicalType type = columns[i].type.value_or(LogicalType::kInteger);
      ColumnId id = out.id;
      if (out.null_item) {
        // A NULL of the column's type, computed below the compound; the leaf's own NULL column,
        // typed INTEGER, is not read.
        casts.push_back(std::make_shared<const Expr>(
            Expr{.node = ConstantExpr{.value = Constant{.type = type, .value = std::monostate{}}},
                 .type = type,
                 .name = out.name}));
        id = ids_.Next();
        cast_ids.push_back(id);
      } else if (out.type != type) {
        casts.push_back(
            WidenTo(std::make_shared<const Expr>(
                        Expr{.node = ColumnExpr{.id = out.id}, .type = out.type, .name = out.name}),
                    type));
        id = ids_.Next();
        cast_ids.push_back(id);
      }
      if (options_.trace != nullptr && (out.null_item || out.type != type)) {
        options_.trace->Decision("binding", "set_column", TraceOutcome::kApplied,
                                 out.null_item ? "type_null" : "exact_widening",
                                 {{"leaf_index", index},
                                  {"column_index", i},
                                  {"from_type", std::to_underlying(out.type.id())},
                                  {"to_type", std::to_underlying(type.id())},
                                  {"width", type.width()},
                                  {"scale", type.scale()}});
      }
      // The leaf's own name: the first leaf's are the compound's, which EXPLAIN shows.
      leaf.reads.push_back(BoundColumn{.id = id, .name = out.name, .type = type});
    }
    leaf.input = std::move(leaf.plan.root);
    if (!casts.empty()) {
      leaf.input = Make(ComputeNode{.input = std::move(leaf.input),
                                    .exprs = std::move(casts),
                                    .ids = std::move(cast_ids),
                                    .span = leaf.span});
    }
  }

  // The plan of `tree`, with the columns it outputs.
  Built Build(const sql::SetTree& tree) {
    if (tree.leaf != nullptr) {
      Leaf& leaf = leaves_[index_.at(&tree)];
      return Built{.node = std::move(leaf.input), .columns = std::move(leaf.reads)};
    }
    if (tree.op == sql::SetOp::kUnion && tree.all) {
      UnionAllNode union_all{.span = tree.op_span};
      for (const sql::SetTree& operand : tree.operands) {
        Built input = Build(operand);
        union_all.inputs.push_back(std::move(input.node));
        union_all.columns.push_back(std::move(input.columns));
      }
      if (options_.trace != nullptr) {
        options_.trace->Decision("binding", "set_operation", TraceOutcome::kApplied, "union_all",
                                 {{"inputs", union_all.inputs.size()}});
      }
      return Finish(std::move(union_all));
    }
    SetOperationNode set{.span = tree.op_span};
    Region(tree, set);
    if (options_.trace != nullptr) {
      options_.trace->Decision("binding", "set_operation", TraceOutcome::kApplied, "set_region",
                               {{"inputs", set.inputs.size()},
                                {"terms", set.formula.size()},
                                {"root_operator", std::to_underlying(tree.op)},
                                {"all", tree.all}});
    }
    return Finish(std::move(set));
  }

  // The runs of a region under `tree` into `node`: its inputs and its formula in postfix.
  void Region(const sql::SetTree& tree, SetOperationNode& node) {
    if (tree.op_span.offset < node.span.offset) {
      node.span = tree.op_span;  // the region's first operator
    }
    for (const sql::SetTree& operand : tree.operands) {
      if (operand.leaf == nullptr && (operand.op != sql::SetOp::kUnion || !operand.all)) {
        Region(operand, node);
        continue;
      }
      Built input = Build(operand);
      node.formula.push_back(
          SetTerm{.kind = SetTermKind::kInput, .input = node.inputs.size(), .operands = 0});
      node.inputs.push_back(std::move(input.node));
      node.columns.push_back(std::move(input.columns));
    }
    node.formula.push_back(
        SetTerm{.kind = TermKind(tree.op, tree.all), .input = 0, .operands = tree.operands.size()});
  }

  // A node over its inputs, with new ids named as its first input names them.
  template <typename Node>
  Built Finish(Node node) {
    Built built;
    for (const BoundColumn& column : node.columns.front()) {
      node.ids.push_back(ids_.Next());
      built.columns.push_back(
          BoundColumn{.id = node.ids.back(), .name = column.name, .type = column.type});
    }
    built.node = Make(std::move(node));
    return built;
  }

  const Catalog& catalog_;
  const BindOptions& options_;
  ColumnIdSource& ids_;
  RowEstimates& estimates_;
  const CteFrame& own_;
  const Scope* outer_;
  bool outer_encloses_;
  Visibility outer_visible_;
  bool capture_order_;
  std::vector<Leaf> leaves_;  // in written order
  std::unordered_map<const sql::SetTree*, std::size_t> index_;
  std::optional<Refusal> first_;  // the first item in the query whose type fails
};

arrow::Result<BoundBlock> BindSetOperation(const sql::SelectStatement& stmt, const Catalog& catalog,
                                           const BindOptions& options, ColumnIdSource& ids,
                                           RowEstimates& estimates, const CteFrame& own,
                                           const Scope* outer, bool outer_encloses,
                                           Visibility outer_visible, bool capture_compound_order) {
  static_assert(sql::kSelectStatementFields == 21, "revisit this walk");
  ANTB1_CHECK(stmt.set_operation.size() >= 2);
  const auto tail = RejectCompoundTail(stmt);
  if (tail && (!outer_encloses || (!stmt.limit && !stmt.offset))) {
    return Reject(*tail);
  }
  const sql::SetTree tree = sql::SetOperationTree(stmt);
  const bool capture_order =
      capture_compound_order ||
      (tail && std::ranges::any_of(stmt.order_by, [](const sql::OrderItem& item) {
         const auto* name = std::get_if<sql::ColumnRef>(&item.expr);
         return name != nullptr && name->qualifier.empty();
       }));
  SetOperationBinder binder(catalog, options, ids, estimates, own, outer, outer_encloses,
                            outer_visible, capture_order);
  ARROW_ASSIGN_OR_RAISE(auto bound, binder.Bind(tree));
  if (tail) {
    if (FreeVariables(*bound.plan.root).empty()) {
      return Reject(*tail);
    }
    ARROW_RETURN_NOT_OK(CheckSliceBounds(stmt));
    ARROW_RETURN_NOT_OK(SetOperationBinder::BindSlice(stmt, bound));
  }
  return bound;
}

// A bound block's columns: its root's, each with its FLOAT flag.
BoundBlock BoundBlockOf(LogicalPlan plan) {
  std::vector<BindingColumn> columns;
  columns.reserve(plan.output.size());
  for (const OutputColumn& out : plan.output) {
    columns.push_back(BindingColumn{.name = out.name,
                                    .id = out.id,
                                    .type = out.type,
                                    .unsupported_type = {},
                                    .stored_as_float = out.stored_as_float});
  }
  return BoundBlock{.plan = std::move(plan), .columns = std::move(columns)};
}

arrow::Result<BoundBlock> BindBlockContents(const sql::SelectStatement& stmt,
                                            const Catalog& catalog, const BindOptions& options,
                                            ColumnIdSource& ids, RowEstimates& estimates,
                                            const CteFrame* ctes, const Scope* outer,
                                            bool outer_encloses, const SubqueryContext* exists,
                                            Visibility outer_visible, bool has_preceding_scope,
                                            bool capture_compound_order) {
  static_assert(sql::kSelectStatementFields == 21, "revisit this walk");
  // The frames of this block: one per CTE holding the CTEs before it, then the block's own.
  std::deque<CteFrame> frames;
  std::vector<const sql::CommonTableExpr*> visible;
  visible.reserve(stmt.with.size());
  for (const sql::CommonTableExpr& cte : stmt.with) {
    frames.push_back(CteFrame{.visible = visible, .outer = ctes, .scope = outer});
    visible.push_back(&cte);
  }
  frames.push_back(CteFrame{.visible = visible, .outer = ctes, .scope = outer});
  // Which frame each CTE of this list binds its body in, on every frame of this block and not only
  // on its own: a CTE body's chain starts at that CTE's frame, whose outer is the enclosing
  // block's, so the block's own frame is not on it. Without the map there, a CTE referenced from
  // inside another CTE's body would bind with no CTE frame at all and read a catalog table of its
  // name.
  std::unordered_map<const sql::CommonTableExpr*, const CteFrame*> declared;
  declared.reserve(stmt.with.size());
  for (std::size_t i = 0; i < stmt.with.size(); ++i) {
    declared.emplace(&stmt.with[i], &frames[i]);
  }
  for (CteFrame& frame : frames) {
    frame.declared = declared;
  }
  const CteFrame& own = frames.back();
  if (!stmt.set_operation.empty()) {
    // The query of a scalar subquery or an EXISTS may be a set operation (ADR 0041's decision 7),
    // an IN's not yet (RejectSubqueryConjunct). Its arms bind as the subquery's blocks would, so an
    // arm that reads an enclosing column makes the set operation correlated, which the subquery's
    // binder refuses.
    return BindSetOperation(stmt, catalog, options, ids, estimates, own, outer, outer_encloses,
                            outer_visible, capture_compound_order);
  }

  // One binding per FROM item, in FROM order and from one id source, so that a relation's index is
  // its binding's and its FROM item's: the invariant OnVisibility, OrderJoins and Scope::Find
  // share. A sub-plan binds against the bindings before it, so a lateral reference is found.
  std::vector<Binding> bindings;
  std::vector<LogicalPlan> sub_plans;
  sub_plans.reserve(stmt.from.size());
  std::size_t unnamed = 0;
  const std::optional<Visibility> binding_visibility =
      outer_encloses && HasBindingInputs(stmt, /*scalar=*/exists == nullptr)
          ? std::optional<Visibility>{outer_visible}
          : std::nullopt;
  for (const sql::FromItem& item : stmt.from) {
    ARROW_ASSIGN_OR_RAISE(Binding binding,
                          BindFromItem(item, catalog, options, ids, estimates, own, bindings, outer,
                                       unnamed, sub_plans, binding_visibility));
    bindings.push_back(std::move(binding));
  }
  // A subquery's query is a block of its own: it binds in this block's CTE frame, as its relation
  // count is taken there, and against this block's scope, which the binder passes.
  const BindBlockFn bind_sub =
      [&](const sql::SelectStatement& block, const Scope* scope, Visibility scope_visible,
          const SubqueryContext* exists_block) -> arrow::Result<BoundBlock> {
    // A subquery expression's block is the one case whose enclosing scope is a query block's, so
    // an outer reference in it may be answered (ADR 0023). A derived table and a CTE get the scope
    // of the preceding FROM items or of the declaring block instead, where a reference out is a
    // lateral one, which ADR 0022 refuses.
    return BindBlock(block, catalog, options, ids, estimates, scope->cte_frame(), scope,
                     /*outer_encloses=*/true, exists_block, scope_visible);
  };
  const auto finish = [&](const Binder& binder,
                          arrow::Result<LogicalPlan> result) -> arrow::Result<BoundBlock> {
    ARROW_ASSIGN_OR_RAISE(LogicalPlan plan, std::move(result));
    BoundBlock bound = BoundBlockOf(std::move(plan));
    bound.spans = binder.OutputSpans();
    bound.global_aggregate = binder.GlobalAggregate();
    if (capture_compound_order) {
      auto& names = bound.compound_order_names;
      for (const auto& binding : binder.Bindings()) {
        const auto qualifier = AsciiLower(binding.name());
        for (const auto& column : binding.columns()) {
          const auto name = AsciiLower(column.name);
          const auto [source, inserted] = names.sources.try_emplace(name, qualifier);
          if (!inserted) {
            source->second.reset();
          }
        }
      }
      for (const auto& item : stmt.items) {
        const auto* expr = item.expr();
        const auto* column = expr == nullptr ? nullptr : std::get_if<sql::ColumnRef>(expr);
        if (column != nullptr) {
          const auto name = AsciiLower(column->name);
          const auto source = names.sources.find(name);
          const auto qualifier = column->qualifier.empty() && source != names.sources.end()
                                     ? source->second.value_or("")
                                     : AsciiLower(column->qualifier);
          names.selected_sources.emplace(name, qualifier);
        }
      }
      for (std::size_t i = 0; i < bound.columns.size(); ++i) {
        names.output_names.try_emplace(AsciiLower(bound.columns[i].name), i);
      }
    }
    return bound;
  };
  Binder binder(stmt, std::move(bindings), ids, options, estimates, outer, &bind_sub,
                outer_encloses, exists, outer_visible, has_preceding_scope, &own);
  auto result = binder.Bind();
  if (binder.NeedsGlobalRebind()) {
    if (options.trace != nullptr) {
      options.trace->Decision("binding", "rebind_block", TraceOutcome::kApplied, "implicit_global");
    }
    Binder global(stmt, binder.Bindings(), ids, options, estimates, outer, &bind_sub,
                  outer_encloses, exists, outer_visible, has_preceding_scope, &own,
                  /*implicit_global=*/true);
    return finish(global, global.Bind());
  }
  return finish(binder, std::move(result));
}

arrow::Result<BoundBlock> BindBlock(const sql::SelectStatement& stmt, const Catalog& catalog,
                                    const BindOptions& options, ColumnIdSource& ids,
                                    RowEstimates& estimates, const CteFrame* ctes,
                                    const Scope* outer, bool outer_encloses,
                                    const SubqueryContext* exists, Visibility outer_visible,
                                    bool has_preceding_scope, bool capture_compound_order) {
  auto* trace =
      options.trace != nullptr && options.trace->WantsDecisions() ? options.trace : nullptr;
  const auto parent = trace != nullptr ? trace->BeginBlock() : 0;
  auto result =
      BindBlockContents(stmt, catalog, options, ids, estimates, ctes, outer, outer_encloses, exists,
                        outer_visible, has_preceding_scope, capture_compound_order);
  if (trace != nullptr && trace->WantsDecision("bind_block")) {
    if (result.ok()) {
      std::string_view shape = "projection";
      if (!stmt.set_operation.empty()) {
        shape = "set_operation";
      } else if (result->global_aggregate) {
        shape = "global_aggregate";
      } else if (HasGroupBy(stmt)) {
        shape = "grouped";
      }
      trace->Decision("binding", "bind_block", TraceOutcome::kApplied, shape,
                      {{"parent_block", parent},
                       {"inputs", stmt.from.size()},
                       {"outputs", result->columns.size()},
                       {"node_id", trace->NodeId(result->plan.root)}});
    } else {
      const auto detail = GetSqlError(result.status());
      trace->Decision("binding", "bind_block", TraceOutcome::kFailed,
                      detail && detail->kind() == SqlErrorDetail::Kind::kUnsupported
                          ? "unsupported"
                          : "bind_error");
    }
  }
  if (trace != nullptr) {
    trace->EndBlock(parent);
  }
  return result;
}

arrow::Result<LogicalPlan> BindFolded(const sql::SelectStatement& folded, const Catalog& catalog,
                                      const BindOptions& options, RowEstimates& estimates) {
  ColumnIdSource ids;  // one per query: every block's columns are minted from it
  ARROW_ASSIGN_OR_RAISE(BoundBlock bound,
                        BindBlock(folded, catalog, options, ids, estimates, /*ctes=*/nullptr,
                                  /*outer=*/nullptr));
  return ResolvePositions(bound.plan);  // the binder refers to columns by id (ADR 0022)
}

}  // namespace

arrow::Result<LogicalPlan> Bind(const sql::SelectStatement& stmt, const Catalog& catalog,
                                const BindOptions& options) {
  const auto folded = FoldDateCasts(stmt, options.trace);
  ARROW_RETURN_NOT_OK(CheckSupported(folded, options.trace));
  RowEstimates estimates(options.trace);
  return BindFolded(folded, catalog, options, estimates);
}

arrow::Result<LogicalPlan> BindAndOptimize(const sql::SelectStatement& stmt, const Catalog& catalog,
                                           const BindOptions& options,
                                           LogicalPlan* memory_fallback) {
  if (memory_fallback != nullptr) {
    *memory_fallback = {};
  }
  JoinSearchStats local;
  auto& stats = options.join_search_stats != nullptr ? *options.join_search_stats : local;
  stats = {};
  std::optional<JoinSearchDetails> trace_details;
  auto* details = options.join_search_details;
  if (details != nullptr) {
    *details = {};
  } else if (options.trace != nullptr && options.trace->WantsDecisions()) {
    details = &trace_details.emplace();
  }
  const auto folded = FoldDateCasts(stmt, options.trace);
  const bool sliced = UsesDPhyp(options.join_order) && HasRowSlice(folded);
  bool bind_final = false;
  const auto supported = CheckSupported(folded, options.trace, sliced ? &bind_final : nullptr);
  if (options.trace != nullptr) {
    options.trace->Summary("binding", "check_supported",
                           supported.ok() ? TraceOutcome::kApplied : TraceOutcome::kFailed,
                           supported.ok() ? "supported" : "unsupported");
    if (supported.ok()) {
      std::string_view policy = options.join_order == JoinOrderSearch::kGreedy ? "greedy" : "dpccp";
      if (UsesDPhyp(options.join_order)) {
        policy = bind_final ? "limit_barrier" : "post_unnesting";
      }
      options.trace->Decision("binding", "order_policy", TraceOutcome::kApplied, policy);
    }
  }
  ARROW_RETURN_NOT_OK(supported);
  RowEstimates estimates(options.trace);
  auto mode = options;
  mode.join_search_details = details;
  using Clock = std::chrono::steady_clock;
  const auto elapsed = [&](Clock::time_point start) {
    return std::chrono::duration_cast<std::chrono::nanoseconds>(PlannerTrace::Now(options.trace) -
                                                                start)
        .count();
  };
  const auto final_bind = [&] -> arrow::Result<LogicalPlan> {
    ARROW_ASSIGN_OR_RAISE(auto bound, BindFolded(folded, catalog, mode, estimates));
    ARROW_RETURN_NOT_OK(RefuseWindowExecution(stmt, options.trace));
    return OptimizeBoundPlan(bound, mode, memory_fallback, estimates);
  };
  if (UsesDPhyp(mode.join_order)) {
    const auto start = details != nullptr ? PlannerTrace::Now(options.trace) : Clock::time_point{};
    mode.join_search_stats = &stats;
    // The outermost slice stays above every join. Bind with the final order
    // once, including nested blocks. A slice in a subquery alone cannot
    // establish this for its siblings.
    if (bind_final) {
      mode.join_order = JoinOrderSearch::kDPccp;
    }
    ARROW_ASSIGN_OR_RAISE(auto bound, BindFolded(folded, catalog, mode, estimates));
    ARROW_RETURN_NOT_OK(RefuseWindowExecution(stmt, options.trace));
    if (bind_final) {
      // A bounded key read would itself have required the legacy path.
      // Otherwise let the optimizer check which components survive pruning.
      mode.join_order = options.join_order;
      const auto order = estimates.overlap_reserved() ? SliceOrder::kRefined : SliceOrder::kBound;
      auto result = OptimizeBoundPlan(bound, mode, memory_fallback, estimates, order);
      if (result.ok() && details != nullptr && details->direct_reason == JoinSearchReason::kNone) {
        details->provisional_ns = elapsed(start);
      }
      return result;
    }
    // Close build decisions depend on a bounded read of the selected
    // dimension. Leave that budget intact for the order it will refine.
    if (estimates.overlap_deferred()) {
      stats.unproved_order = true;
      if (details != nullptr) {
        details->fallback_stage = "binding";
        details->fallback_reason = JoinSearchReason::kOverlapScanDeferred;
      }
    } else {
      auto result = OptimizeBoundPlan(bound, mode, memory_fallback, estimates,
                                      sliced ? SliceOrder::kProvisional : SliceOrder::kNone);
      // A stop after an unsuccessful search must also suppress its pending
      // fallback, even when the statistics already require a legacy plan.
      if (result.status().IsCancelled()) {
        return result.status();
      }
      if (!stats.NeedsLegacyPlan()) {
        if (result.ok()) {
          if (details != nullptr && details->direct_reason == JoinSearchReason::kNone) {
            details->provisional_ns = elapsed(start);
          }
          return result;
        }
        // Unnesting may encounter two refusals in a different order.
        // Match the legacy span, without retrying internal errors.
        const auto detail = GetSqlError(result.status());
        if (!detail || detail->kind() != SqlErrorDetail::Kind::kUnsupported ||
            !HasDeferredOrder(bound.root)) {
          return result.status();
        }
        if (details != nullptr) {
          details->fallback_stage = "unnesting";
          details->fallback_reason = JoinSearchReason::kUnnestingRefusal;
        }
      }
    }
    // Discard all regions together. Rebind with fresh IDs, keeping the
    // statement's footer estimates, key scan budget and attempt diagnostics.
    if (options.trace != nullptr) {
      const auto rebind_reason =
          details == nullptr || details->fallback_reason == JoinSearchReason::kNone
              ? "unproved_order"
              : JoinSearchReasonName(details->fallback_reason);
      options.trace->Summary("binding", "rebind_dpccp", TraceOutcome::kApplied, rebind_reason,
                             {{"discarded_changes", stats.changed}});
      if (details != nullptr && options.trace->WantsDecisions()) {
        options.trace->Decision("binding", "discard_attempt", TraceOutcome::kApplied,
                                details->fallback_stage,
                                {{"trials", details->trials},
                                 {"unproved_order", stats.unproved_order},
                                 {"no_plan", stats.no_plan},
                                 {"vertex_limit", stats.vertex_limit},
                                 {"work_limit", stats.work_limit},
                                 {"memo_limit", stats.memo_limit}});
      }
      options.trace->BeginAttempt();
    }
    if (mode.knobs != nullptr) {
      ++mode.knobs->attempt;
    }
    stats.legacy_fallback = true;
    stats.changed = 0;
    mode.join_order = JoinOrderSearch::kDPccp;
    mode.join_search_stats = nullptr;
    mode.join_search_details = nullptr;
    if (details != nullptr) {
      details->provisional_ns = elapsed(start);
      const auto rebind = PlannerTrace::Now(options.trace);
      auto result = final_bind();
      details->replan_ns = elapsed(rebind);
      return result;
    }
  }
  return final_bind();
}

arrow::Status RefuseWindowExecution(const sql::SelectStatement& statement, PlannerTrace* trace) {
  // Unlike CheckSupported, this walk also visits unreachable syntax. An unused
  // CTE has neither a reachable block index nor a binding scope.
  const auto refusal = [trace](std::string_view reason, arrow::Status status) {
    if (trace != nullptr) {
      trace->Decision("binding", "window_execution", TraceOutcome::kFailed, reason);
    }
    return status;
  };
  if (!statement.windows.empty()) {
    return refusal("named_window",
                   UnsupportedError("W7: named WINDOW definitions are not supported",
                                    statement.windows.front().span));
  }
  for (const auto& cte : statement.with) {
    ARROW_RETURN_NOT_OK(RefuseWindowExecution(*cte.query, trace));
  }
  for (const auto& branch : statement.set_operation) {
    ARROW_RETURN_NOT_OK(RefuseWindowExecution(*branch.query, trace));
  }
  for (const auto& item : statement.from) {
    if (const auto* derived = std::get_if<sql::DerivedTable>(&item.source)) {
      ARROW_RETURN_NOT_OK(RefuseWindowExecution(*derived->query, trace));
    }
  }
  const auto refuse = [trace, &refusal](this const auto& self,
                                        const sql::Expr& expr) -> arrow::Status {
    if (std::holds_alternative<sql::WindowCall>(expr)) {
      // Unused CTE bodies have not been bound. Apply the syntax-based capability
      // checks without resolving their names.
      if (auto deferred = FirstUnsupported(expr, /*values=*/true)) {
        return refusal("deferred_window", Reject(*deferred));
      }
    }
    if (const auto* sub = std::get_if<sql::SubqueryExpr>(&expr)) {
      ARROW_RETURN_NOT_OK(RefuseWindowExecution(*sub->query, trace));
    }
    for (const sql::Expr* child : sql::ChildExpressions(expr)) {
      ARROW_RETURN_NOT_OK(self(*child));
    }
    return arrow::Status::OK();
  };
  for (const sql::Expr* expr : sql::BlockExpressions(statement)) {
    ARROW_RETURN_NOT_OK(refuse(*expr));
  }
  return arrow::Status::OK();
}

}  // namespace antb1::plan
