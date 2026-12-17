// Exact literal folding for integer columns (docs/sql-subset.md, "Literals"): the folded predicate
// must accept exactly the column values that the exact comparison accepts, for every operator, at
// and around every type boundary.

#include <array>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <optional>
#include <string>
#include <string_view>
#include <variant>
#include <vector>

#include <gtest/gtest.h>

#include "antb1/common/int128.h"
#include "antb1/plan/explain.h"
#include "antb1/plan/literal.h"
#include "antb1/plan/logical_plan.h"

#include "plan_test_util.h"
#include "trace_test_util.h"

namespace antb1::plan {
namespace {

using testing::BindSql;
using testing::MakeCatalog;
using testing::Nth;

// Tracing must preserve both the chosen plan and the binder's first error.
testing::TraceRecorder TraceBinding(std::string_view sql, bool accepted = true) {
  const auto catalog = MakeCatalog();
  const auto plain = BindSql(sql, catalog);
  testing::TraceRecorder sink;
  PlannerTrace trace(sink);
  trace.Start();
  const auto result = BindSql(sql, catalog, {.trace = &trace});
  trace.Finish(result.ok());
  EXPECT_EQ(result.ok(), accepted) << sql << " " << result.status();
  EXPECT_EQ(result.ok(), plain.ok());
  if (plain.ok() && result.ok()) {
    EXPECT_EQ(Explain(*result), Explain(*plain));
  } else if (!plain.ok() && !result.ok()) {
    EXPECT_EQ(result.status().message(), plain.status().message());
    EXPECT_EQ(testing::SpanText(sql, result.status()), testing::SpanText(sql, plain.status()));
  }
  return sink;
}

TEST(BindingTrace, ExplainsRangeReductionsAndRounding) {
  const auto rounded = TraceBinding("SELECT i32 FROM t WHERE i32 > 17.5 AND i16 < -6.5");
  EXPECT_NE(rounded.Find("number_kind", "exact_decimal"), nullptr);
  EXPECT_NE(rounded.Find("integer_range", "ceiling"), nullptr);
  EXPECT_NE(rounded.Find("integer_range", "floor"), nullptr);
  const auto reduced = TraceBinding("SELECT i32 FROM t WHERE i16 = 40000 AND i32 <> 2.5");
  const auto* impossible = reduced.Find("integer_range", "always_false");
  ASSERT_NE(impossible, nullptr);
  EXPECT_EQ(testing::Fact(*impossible, "outside"), 1);
  const auto* non_null = reduced.Find("integer_range", "non_null_only");
  ASSERT_NE(non_null, nullptr);
  EXPECT_EQ(testing::Fact(*non_null, "fractional"), 1);
  const auto approx = TraceBinding("SELECT i32 FROM t WHERE i32 = 1e1");
  EXPECT_NE(approx.Find("number_kind", "approximate"), nullptr);
}

TEST(BindingTrace, DistinguishesFoldedValuesFromOverflow) {
  const auto folded = TraceBinding("SELECT i32 FROM t WHERE i32 IN (1, 2 + 3) AND i32 + 1 = 2 + 4");
  const auto* item = folded.Find("fold_constant", "in_list");
  ASSERT_NE(item, nullptr);
  EXPECT_EQ(testing::Fact(*item, "item_index"), 1);
  EXPECT_NE(folded.Find("fold_constant", "comparison"), nullptr);
  EXPECT_NE(folded.Find("move_constants", "simplified_operand"), nullptr);
  const auto list = TraceBinding("SELECT i32 FROM t WHERE i32 IN (1, 2147483647 + 1)", false);
  const auto* failed = list.Find("fold_constant", "in_list_overflow");
  ASSERT_NE(failed, nullptr);
  EXPECT_EQ(failed->outcome, TraceOutcome::kFailed);
  EXPECT_EQ(testing::Fact(*failed, "item_index"), 1);
  const auto comparison = TraceBinding("SELECT i32 FROM t WHERE i32 > 2147483647 + 1", false);
  EXPECT_NE(comparison.Find("fold_constant", "comparison_overflow"), nullptr);
}

TEST(BindingTrace, ExplainsArithmeticAndCastGuards) {
  const auto moves = TraceBinding(
      "SELECT i32 FROM t WHERE i32 * 2 > 5 AND CAST(i32 AS SMALLINT) > 3 "
      "AND i32 + i16 = 7");
  EXPECT_NE(moves.Find("move_guard", "non_integral_quotient"), nullptr);
  EXPECT_NE(moves.Find("move_guard", "lossy_cast"), nullptr);
  EXPECT_NE(moves.Find("move_guard", "no_constant"), nullptr);
  EXPECT_NE(moves.Find("fold_cast", "runtime_evaluation"), nullptr);
  const auto cast = TraceBinding("SELECT CAST(1 AS BIGINT) FROM t");
  EXPECT_NE(cast.Find("fold_cast", "constant"), nullptr);
  const auto rejected = TraceBinding("SELECT CAST(i16 AS VARCHAR) FROM t", false);
  EXPECT_NE(rejected.Find("fold_cast", "unsupported_conversion"), nullptr);
  const auto invalid = TraceBinding("SELECT CAST(i16 AS DECIMAL(2, 3)) FROM t", false);
  EXPECT_NE(invalid.Find("fold_cast", "invalid_decimal_type"), nullptr);
}

TEST(BindingTrace, SeparatesNoninvertibleMovesFromImpossibleEqualities) {
  const auto guards = TraceBinding(
      "SELECT i16 FROM t WHERE i16 + 1 > 1e0 AND i16 + 1 > 0.5 AND i16 + 1 > -32768 "
      "AND i16 + 1 > 40000 AND d + 1 > 2 AND i32 // 2 = 4 AND CAST(i16 AS INTEGER) = 40000");
  for (const auto* reason : {"approximate_literal", "non_integral_decimal", "result_out_of_range",
                             "constant_out_of_range", "non_integer_operand",
                             "unsupported_arithmetic", "constant_out_of_cast_range"}) {
    EXPECT_NE(guards.Find("move_guard", reason), nullptr) << reason;
  }
  const auto impossible = TraceBinding("SELECT i32 FROM t WHERE i32 * 2 = 3");
  EXPECT_NE(impossible.Find("move_constants", "always_false"), nullptr);
  const auto non_null = TraceBinding("SELECT i32 FROM t WHERE i32 * 2 <> 3");
  EXPECT_NE(non_null.Find("move_constants", "not_null"), nullptr);
  const auto distinct = TraceBinding("SELECT i32 FROM t WHERE i32 * 2 IS DISTINCT FROM 3");
  const auto* blocked = distinct.Find("move_guard", "non_integral_quotient");
  ASSERT_NE(blocked, nullptr);
  EXPECT_EQ(testing::Fact(*blocked, "distinct"), 1);
}

TEST(BindingTrace, SeparatesUnsupportedCastsFromBindingErrors) {
  const auto unknown = TraceBinding("SELECT CAST(nope AS FLOAT) FROM t", false);
  const auto* gate = unknown.Find("check_block", "select_value");
  ASSERT_NE(gate, nullptr);
  EXPECT_EQ(gate->outcome, TraceOutcome::kFailed);
  EXPECT_EQ(unknown.Find("fold_cast"), nullptr);
  const auto exponent = TraceBinding("SELECT CAST(1e3 AS DOUBLE) FROM t", false);
  EXPECT_NE(exponent.Find("fold_cast", "double_literal"), nullptr);
  const auto invalid = TraceBinding("SELECT CAST('2020-02-30' AS DATE) FROM t", false);
  EXPECT_NE(invalid.Find("fold_date_cast", "string_literal"), nullptr);
  EXPECT_NE(invalid.Find("bind_block", "bind_error"), nullptr);
  const auto expression = TraceBinding("SELECT CAST(1 + 1 AS INTEGER) FROM t");
  EXPECT_NE(expression.Find("fold_cast", "preserve_arithmetic"), nullptr);
}

TEST(BindingTrace, SeparatesImpliedListsAndErrorCheckingFromFactoring) {
  const auto derived = TraceBinding("SELECT i16 FROM t WHERE i16 = 1 OR i16 = 2");
  EXPECT_EQ(derived.Find("factor_or", "shared_conjuncts"), nullptr);
  EXPECT_NE(derived.Find("implied_list", "all_branches"), nullptr);
  const auto unbounded = TraceBinding("SELECT i16 FROM t WHERE i16 = 1 OR i32 = 2");
  EXPECT_NE(unbounded.Find("implied_list", "missing_bound"), nullptr);
  const auto redundant =
      TraceBinding("SELECT i16 FROM t WHERE i16 IN (1, 2) AND (i16 = 1 OR i16 = 2)");
  EXPECT_NE(redundant.Find("implied_list", "already_present"), nullptr);
  const auto* implied = derived.Find("factor_or", "implied_lists");
  ASSERT_NE(implied, nullptr);
  EXPECT_EQ(testing::Fact(*implied, "implied_lists"), 1);
  const auto shared =
      TraceBinding("SELECT i16 FROM t WHERE i16 = 1 AND i32 = 2 OR i16 = 1 AND i32 = 3");
  EXPECT_NE(shared.Find("factor_or", "shared_conjuncts"), nullptr);
  const auto dropped =
      TraceBinding("SELECT i16 FROM t WHERE i16 = 1 OR i16 = 1 AND nope > 1", false);
  const auto* checked = dropped.Find("factor_or", "bind_only");
  ASSERT_NE(checked, nullptr);
  EXPECT_EQ(checked->outcome, TraceOutcome::kFailed);
}

TEST(BindingTrace, PreservesPaddedGroupKeysAndExplainsOrderChoices) {
  const auto rollup =
      TraceBinding("SELECT i32 AS k FROM t GROUP BY ROLLUP(1, k) HAVING k + 0 = 42 ORDER BY 1");
  EXPECT_NE(rollup.Find("group_key", "position"), nullptr);
  const auto* alias = rollup.Find("group_key", "alias");
  ASSERT_NE(alias, nullptr);
  EXPECT_EQ(testing::Fact(*alias, "duplicate_slot"), 1);
  const auto* padded = rollup.Find("grouping_sets", "padded");
  ASSERT_NE(padded, nullptr);
  EXPECT_EQ(testing::Fact(*padded, "sets"), 3);
  EXPECT_NE(rollup.Find("fold_constant", "padded_literal"), nullptr);
  EXPECT_NE(rollup.Find("order_key", "select_item"), nullptr);
  const auto sorted = TraceBinding("SELECT i16 FROM t ORDER BY i32 + 1, 1, 1");
  EXPECT_NE(sorted.Find("order_key", "extra_expression"), nullptr);
  EXPECT_NE(sorted.Find("order_key", "repeated"), nullptr);
  const auto distinct = TraceBinding("SELECT DISTINCT i16 FROM t ORDER BY i32", false);
  EXPECT_NE(distinct.Find("order_key", "outside_distinct_list"), nullptr);
}

TEST(BindingTrace, ExplainsOwnershipAndGlobalSumRewrite) {
  const auto forwarded = TraceBinding("SELECT (SELECT MAX(t.i32) FROM u) FROM t");
  const auto* owner = forwarded.Find("aggregate_owner", "enclosing_block");
  ASSERT_NE(owner, nullptr);
  EXPECT_EQ(testing::Fact(*owner, "distance"), 1);
  EXPECT_NE(forwarded.Find("forward_aggregate", "eligible"), nullptr);
  EXPECT_NE(forwarded.Find("rebind_block", "implicit_global"), nullptr);
  const auto sum = TraceBinding("SELECT SUM(i32 + 2) FROM t ORDER BY 1");
  EXPECT_NE(sum.Find("rewrite_sum", "sum_plus_scaled_count"), nullptr);
  EXPECT_NE(sum.Find("order_key", "single_row"), nullptr);
  const auto grouped = TraceBinding("SELECT SUM(i32 + 2) FROM t GROUP BY i16");
  EXPECT_NE(grouped.Find("rewrite_sum", "grouping_keys"), nullptr);
  const auto filtered =
      TraceBinding("SELECT SUM(i32 + 2) FILTER (WHERE i32 > 1 AND i16 > 2) FROM t");
  EXPECT_NE(filtered.Find("rewrite_sum", "filter"), nullptr);
  const auto* mask = filtered.Find("aggregate_filter", "mask_argument");
  ASSERT_NE(mask, nullptr);
  EXPECT_EQ(testing::Fact(*mask, "eager_boolean"), 1);
  EXPECT_NE(filtered.Find("filtered_count_join", "requires_single_enclosed_aggregate"), nullptr);
}

TEST(BindingTrace, SeparatesFartherReferencesFromLocalCountFilters) {
  const auto semi = TraceBinding(
      "SELECT (SELECT COUNT(*) FILTER (WHERE EXISTS "
      "(SELECT 1 FROM u j WHERE j.i16 = o.i16)) FROM u i) FROM t o");
  EXPECT_NE(semi.Find("filtered_count_join", "semi"), nullptr);
  const auto anti = TraceBinding(
      "SELECT (SELECT COUNT(*) FILTER (WHERE NOT EXISTS "
      "(SELECT 1 FROM u j WHERE j.i16 = o.i16)) FROM u i) FROM t o");
  EXPECT_NE(anti.Find("filtered_count_join", "anti"), nullptr);
  const auto local = TraceBinding(
      "SELECT (SELECT COUNT(*) FILTER (WHERE EXISTS "
      "(SELECT 1 FROM u j WHERE j.i16 = i.i16)) FROM u i) FROM t o");
  EXPECT_NE(local.Find("filtered_count_join", "reads_local_input"), nullptr);
}

TEST(BindingTrace, ExplainsReusedWindowsAndKeysThatMustStillRun) {
  const auto window = TraceBinding(
      "SELECT RANK() OVER (), RANK() OVER (), "
      "COUNT(*) FILTER (WHERE FALSE) OVER (PARTITION BY i16) FROM t");
  EXPECT_NE(window.Find("window", "reuse"), nullptr);
  EXPECT_NE(window.Find("window", "constant_zero"), nullptr);
  const auto retain = TraceBinding(
      "SELECT COUNT(*) FILTER (WHERE NULL) OVER (PARTITION BY CAST(i32 AS SMALLINT)) FROM t");
  EXPECT_NE(retain.Find("window", "retain_filtered_count"), nullptr);
  const auto scalar = TraceBinding("SELECT RANK() OVER (ORDER BY (SELECT MAX(i16) FROM u)) FROM t");
  EXPECT_NE(scalar.Find("window", "independent_scalar_order"), nullptr);
}

TEST(BindingTrace, ExplainsSetBoundariesAndWidening) {
  const auto set =
      TraceBinding("SELECT i16 FROM t UNION ALL SELECT i32 FROM u EXCEPT SELECT i32 FROM t");
  EXPECT_NE(set.Find("set_operation", "union_all"), nullptr);
  EXPECT_NE(set.Find("set_operation", "set_region"), nullptr);
  const auto* cast = set.Find("set_column", "exact_widening");
  ASSERT_NE(cast, nullptr);
  EXPECT_EQ(testing::Fact(*cast, "leaf_index"), 0);
  EXPECT_EQ(testing::Fact(*cast, "column_index"), 0);
  const auto nulls = TraceBinding("SELECT NULL FROM t UNION ALL SELECT NULL FROM u", false);
  EXPECT_NE(nulls.Find("set_column", "all_null"), nullptr);
  const auto widths = TraceBinding("SELECT i16 FROM t UNION ALL SELECT i16, i32 FROM u", false);
  EXPECT_NE(widths.Find("set_column", "width_mismatch"), nullptr);
}

TEST(BindingTrace, IdentifiesTheFirstLossySetColumnAndTheLeafThatRequiresIt) {
  const auto failed =
      TraceBinding("SELECT SUM(i32), MIN(i32) FROM t UNION ALL SELECT p, 'x' FROM dec", false);
  const auto* loss = failed.Find("set_column", "lossy_conversion");
  const auto* mismatch = failed.Find("set_column", "incompatible_types");
  ASSERT_NE(loss, nullptr);
  ASSERT_NE(mismatch, nullptr);
  EXPECT_EQ(testing::Fact(*loss, "leaf_index"), 0);
  EXPECT_EQ(testing::Fact(*loss, "column_index"), 0);
  EXPECT_EQ(testing::Fact(*mismatch, "leaf_index"), 1);
  EXPECT_EQ(testing::Fact(*mismatch, "column_index"), 1);
  const auto ok = TraceBinding("SELECT i32, NULL FROM t UNION ALL SELECT i32, s FROM u");
  const auto* inferred = ok.Find("set_column", "type_null");
  ASSERT_NE(inferred, nullptr);
  EXPECT_EQ(testing::Fact(*inferred, "leaf_index"), 0);
  EXPECT_EQ(testing::Fact(*inferred, "column_index"), 1);
}

constexpr std::array<CompareOp, 6> kOps = {CompareOp::kEq, CompareOp::kNe, CompareOp::kLt,
                                           CompareOp::kLe, CompareOp::kGt, CompareOp::kGe};

// A test literal: value = numerator / 10^scale exactly, or a huge value (beyond Int128) with a
// sign.
struct TestLiteral {
  std::string text;  // without the sign
  bool negative = false;
  Int128 numerator = 0;  // signed
  int scale = 0;
  bool huge = false;
};

Int128 Pow10(int n) {
  Int128 v = 1;
  for (int i = 0; i < n; ++i) {
    v *= 10;
  }
  return v;
}

// A literal written as an integer (or with a zero fraction) or as n + 1/2, n - 1/2 ...
TestLiteral Integer(Int128 value) {
  return TestLiteral{.text = Int128ToString(value < 0 ? -value : value),
                     .negative = value < 0,
                     .numerator = value,
                     .scale = 0};
}

TestLiteral WithFraction(Int128 value, std::string_view fraction) {
  // value.fraction, e.g. (-3, "5") is -3.5.
  const int scale = static_cast<int>(fraction.size());
  Int128 frac = 0;
  for (const char c : fraction) {
    frac = (frac * 10) + (c - '0');
  }
  const Int128 magnitude = ((value < 0 ? -value : value) * Pow10(scale)) + frac;
  return TestLiteral{
      .text = Int128ToString(value < 0 ? -value : value) + "." + std::string(fraction),
      .negative = value < 0,
      .numerator = value < 0 ? -magnitude : magnitude,
      .scale = scale};
}

// Exact three-way comparison of an integer with a literal.
int Compare(Int128 v, const TestLiteral& lit) {
  if (lit.huge) {
    return lit.negative ? 1 : -1;
  }
  const Int128 scaled = v * Pow10(lit.scale);  // |v| < 2^64, scale <= 20: no overflow
  if (scaled < lit.numerator) {
    return -1;
  }
  return scaled > lit.numerator ? 1 : 0;
}

bool Holds(CompareOp op, int cmp) {
  switch (op) {
    case CompareOp::kEq:
      return cmp == 0;
    case CompareOp::kNe:
      return cmp != 0;
    case CompareOp::kLt:
      return cmp < 0;
    case CompareOp::kLe:
      return cmp <= 0;
    case CompareOp::kGt:
      return cmp > 0;
    case CompareOp::kGe:
      return cmp >= 0;
  }
  return false;
}

bool Accepts(const FoldedComparison& folded, Int128 v) {
  switch (folded.kind) {
    case Predicate::Kind::kFalse:
      return false;
    case Predicate::Kind::kIsNotNull:
      return true;
    case Predicate::Kind::kLike:  // integer folding never produces LIKE, IN, IS NULL or two columns
    case Predicate::Kind::kNotLike:
    case Predicate::Kind::kIsNull:
    case Predicate::Kind::kCompareColumns:
    case Predicate::Kind::kIsDistinct:
    case Predicate::Kind::kIsNotDistinct:
    case Predicate::Kind::kIn:
    case Predicate::Kind::kNotIn:
    case Predicate::Kind::kIsTrue:
      return false;
    case Predicate::Kind::kCompare: {
      int cmp = 0;
      if (v < folded.value) {
        cmp = -1;
      } else if (v > folded.value) {
        cmp = 1;
      }
      return Holds(folded.op, cmp);
    }
  }
  return false;
}

// Boundary literals of a range: lo - 1, lo, lo + 1, hi - 1, hi, hi + 1, the halves around them,
// zero, +-1, +-0.5, and values beyond every type.
std::vector<TestLiteral> BoundaryLiterals(IntegerRange range) {
  std::vector<TestLiteral> out;
  for (const Int128 v : {range.min - 1, range.min, range.min + 1, range.max - 1, range.max,
                         range.max + 1, Int128{0}, Int128{1}, Int128{-1}, Int128{7}}) {
    out.push_back(Integer(v));
    out.push_back(WithFraction(v, "5"));
    out.push_back(WithFraction(v, "25"));
    out.push_back(WithFraction(v, "0"));
    out.push_back(WithFraction(v, "999999999999"));
  }
  out.push_back(TestLiteral{.text = "0.5", .numerator = 5, .scale = 1});
  out.push_back(TestLiteral{.text = "0.5", .negative = true, .numerator = -5, .scale = 1});
  out.push_back(TestLiteral{.text = "0.0", .negative = true, .numerator = 0, .scale = 1});
  out.push_back(TestLiteral{.text = "1" + std::string(40, '0'), .huge = true});
  out.push_back(TestLiteral{.text = "1" + std::string(40, '0'), .negative = true, .huge = true});
  out.push_back(TestLiteral{.text = "1e300", .huge = true});
  out.push_back(TestLiteral{.text = "2.5e300", .negative = true, .huge = true});
  return out;
}

void CheckValues(LogicalType type, const std::vector<Int128>& values) {
  const IntegerRange range = RangeOf(type);
  for (const TestLiteral& lit : BoundaryLiterals(range)) {
    const auto exact = ParseExactNumber(lit.text, lit.negative);
    if (!exact.has_value()) {
      ADD_FAILURE() << "not a number: " << lit.text;
      continue;
    }
    for (const CompareOp op : kOps) {
      const FoldedComparison folded = FoldIntegerComparison(op, *exact, range);
      if (folded.kind == Predicate::Kind::kCompare) {
        EXPECT_GE(folded.value, range.min) << lit.text;
        EXPECT_LE(folded.value, range.max) << lit.text;
      }
      for (const Int128 v : values) {
        ASSERT_EQ(Accepts(folded, v), Holds(op, Compare(v, lit)))
            << ToString(type) << " value " << Int128ToString(v) << " " << ToString(op) << " "
            << (lit.negative ? "-" : "") << lit.text;
      }
    }
  }
}

// Every value of the 16-bit types.
TEST(FoldingTest, SmallIntAllValues) {
  std::vector<Int128> values;
  for (int v = std::numeric_limits<int16_t>::min(); v <= std::numeric_limits<int16_t>::max(); ++v) {
    values.push_back(v);
  }
  CheckValues(LogicalType::kSmallInt, values);
}

TEST(FoldingTest, USmallIntAllValues) {
  std::vector<Int128> values;
  for (int v = 0; v <= int{std::numeric_limits<uint16_t>::max()}; ++v) {
    values.push_back(v);
  }
  CheckValues(LogicalType::kUSmallInt, values);
}

// Values around the boundaries and around zero for the wide types.
std::vector<Int128> ValuesNearBoundaries(IntegerRange range) {
  std::vector<Int128> values;
  for (Int128 d = 0; d < 20; ++d) {
    values.push_back(range.min + d);
    values.push_back(range.max - d);
    values.push_back(d - 10);
  }
  return values;
}

TEST(FoldingTest, IntegerNearBoundaries) {
  CheckValues(LogicalType::kInteger, ValuesNearBoundaries(RangeOf(LogicalType::kInteger)));
}

TEST(FoldingTest, BigIntNearBoundaries) {
  CheckValues(LogicalType::kBigInt, ValuesNearBoundaries(RangeOf(LogicalType::kBigInt)));
}

TEST(FoldingTest, Ranges) {
  EXPECT_EQ(RangeOf(LogicalType::kSmallInt).min, -32768);
  EXPECT_EQ(RangeOf(LogicalType::kSmallInt).max, 32767);
  EXPECT_EQ(RangeOf(LogicalType::kUSmallInt).min, 0);
  EXPECT_EQ(RangeOf(LogicalType::kUSmallInt).max, 65535);
  EXPECT_EQ(RangeOf(LogicalType::kInteger).min, std::numeric_limits<int32_t>::min());
  EXPECT_EQ(RangeOf(LogicalType::kInteger).max, std::numeric_limits<int32_t>::max());
  EXPECT_EQ(RangeOf(LogicalType::kBigInt).min, std::numeric_limits<int64_t>::min());
  EXPECT_EQ(RangeOf(LogicalType::kBigInt).max, std::numeric_limits<int64_t>::max());
  EXPECT_EQ(Int128ToString(RangeOf(LogicalType::kHugeInt).max), std::string(38, '9'));
  EXPECT_EQ(Int128ToString(RangeOf(LogicalType::kHugeInt).min), "-" + std::string(38, '9'));
}

// The folding table through the binder: SQL text in, the predicate the plan holds out.
struct FoldCase {
  std::string_view where;
  Predicate::Kind kind;
  CompareOp op = CompareOp::kEq;
  Int128 value = 0;
};

void PrintTo(const FoldCase& c, std::ostream* os) { *os << c.where; }

class FoldThroughBinderTest : public ::testing::TestWithParam<FoldCase> {};
class FoldDecimalTest : public ::testing::TestWithParam<FoldCase> {};
class FoldHavingTest : public ::testing::TestWithParam<FoldCase> {};

TEST_P(FoldThroughBinderTest, Folds) {
  const FoldCase& c = GetParam();
  const Catalog catalog = MakeCatalog();
  const std::string sql = "SELECT COUNT(*) FROM t WHERE " + std::string(c.where);
  auto plan = BindSql(sql, catalog);
  ASSERT_TRUE(plan.ok()) << sql << ": " << plan.status().ToString();
  const Predicate& p = std::get<FilterNode>(Nth(*plan, 1)).predicates.at(0);
  EXPECT_EQ(p.kind, c.kind);
  EXPECT_EQ(p.column.has_value(), c.kind != Predicate::Kind::kFalse);
  if (c.kind == Predicate::Kind::kCompare) {
    EXPECT_EQ(p.op, c.op);
    EXPECT_EQ(Int128ToString(std::get<Int128>(p.constant.value)), Int128ToString(c.value));
  }
}

using enum Predicate::Kind;

constexpr Int128 kI64Max = std::numeric_limits<int64_t>::max();
constexpr Int128 kI64Min = std::numeric_limits<int64_t>::min();

INSTANTIATE_TEST_SUITE_P(
    Binder, FoldThroughBinderTest,
    ::testing::Values(
        // SMALLINT boundaries.
        FoldCase{"i16 = 32767", kCompare, CompareOp::kEq, 32767}, FoldCase{"i16 = 32768", kFalse},
        FoldCase{"i16 <> 32768", kIsNotNull}, FoldCase{"i16 < 32768", kIsNotNull},
        FoldCase{"i16 <= 32768", kIsNotNull}, FoldCase{"i16 > 32768", kFalse},
        FoldCase{"i16 >= 32768", kFalse},
        FoldCase{"i16 >= -32768", kCompare, CompareOp::kGe, -32768},
        FoldCase{"i16 > -32769", kIsNotNull}, FoldCase{"i16 < -32769", kFalse},
        FoldCase{"-32769 < i16", kIsNotNull}, FoldCase{"-32769 = i16", kFalse},
        FoldCase{"i16 > 32767.5", kFalse},
        FoldCase{"i16 < 32767.5", kCompare, CompareOp::kLe, 32767},
        FoldCase{"i16 >= -32768.5", kCompare, CompareOp::kGe, -32768},
        FoldCase{"i16 <= -32768.5", kFalse},
        // USMALLINT: negative literals are below the range.
        FoldCase{"u16 >= 0", kCompare, CompareOp::kGe, 0}, FoldCase{"u16 >= -1", kIsNotNull},
        FoldCase{"u16 < 0", kCompare, CompareOp::kLt, 0}, FoldCase{"u16 < -0.5", kFalse},
        FoldCase{"u16 > -0.5", kCompare, CompareOp::kGe, 0},
        FoldCase{"u16 = -0.0", kCompare, CompareOp::kEq, 0},
        FoldCase{"u16 <= 65535", kCompare, CompareOp::kLe, 65535},
        FoldCase{"u16 <= 65536", kIsNotNull}, FoldCase{"u16 = 65536", kFalse},
        // INTEGER.
        FoldCase{"i32 > 2147483647", kCompare, CompareOp::kGt, 2147483647},
        FoldCase{"i32 > 2147483648", kFalse}, FoldCase{"i32 <= 2147483648", kIsNotNull},
        FoldCase{"i32 >= -2147483648", kCompare, CompareOp::kGe, -2147483648LL},
        FoldCase{"i32 < -2147483648.5", kFalse},
        // BIGINT: literals beyond int64 compare exactly (DuckDB widens to HUGEINT).
        FoldCase{"i64 = 9223372036854775807", kCompare, CompareOp::kEq, kI64Max},
        FoldCase{"i64 = 9223372036854775808", kFalse},
        FoldCase{"i64 < 9223372036854775808", kIsNotNull},
        FoldCase{"i64 >= -9223372036854775808", kCompare, CompareOp::kGe, kI64Min},
        FoldCase{"i64 > -9223372036854775809", kIsNotNull},
        FoldCase{"i64 > 9223372036854775807.5", kFalse},
        FoldCase{"i64 < 9223372036854775806.5", kCompare, CompareOp::kLe, kI64Max - 1},
        FoldCase{"i64 < 99999999999999999999999999999999999999999999", kIsNotNull},
        FoldCase{"i64 = -99999999999999999999999999999999999999999999.5", kFalse},
        // Decimal literals against integer columns: the nearest integer on the kept side.
        FoldCase{"i64 > 1.5", kCompare, CompareOp::kGe, 2},
        FoldCase{"i64 >= 1.5", kCompare, CompareOp::kGe, 2},
        FoldCase{"i64 < 1.5", kCompare, CompareOp::kLe, 1},
        FoldCase{"i64 <= 1.5", kCompare, CompareOp::kLe, 1}, FoldCase{"i64 = 1.5", kFalse},
        FoldCase{"i64 <> 1.5", kIsNotNull}, FoldCase{"i64 > -1.5", kCompare, CompareOp::kGe, -1},
        FoldCase{"i64 < -1.5", kCompare, CompareOp::kLe, -2},
        FoldCase{"i64 > 0.001", kCompare, CompareOp::kGe, 1},
        FoldCase{"i64 < -0.001", kCompare, CompareOp::kLe, -1},
        FoldCase{"i64 = 2.000", kCompare, CompareOp::kEq, 2}, FoldCase{"i64 = 25e-1", kFalse},
        FoldCase{"i64 = 250e-2", kFalse}, FoldCase{"i64 = 2500e-3", kFalse},
        FoldCase{"i64 = 2000e-3", kCompare, CompareOp::kEq, 2},
        FoldCase{"i64 > 1e3", kCompare, CompareOp::kGt, 1000},
        FoldCase{"i64 > 1.5e1", kCompare, CompareOp::kGt, 15},
        FoldCase{"i64 > 1.55e1", kCompare, CompareOp::kGe, 16}, FoldCase{"i64 < 1e19", kIsNotNull},
        FoldCase{"i64 > -1e19", kIsNotNull}, FoldCase{"i64 < 1e-5", kCompare, CompareOp::kLe, 0},
        FoldCase{"1.5 < i64", kCompare, CompareOp::kGe, 2},
        // DECIMAL(38,0): +-(10^38 - 1); a fraction is folded like into an integer column.
        FoldCase{"h = 99999999999999999999999999999999999999", kCompare, CompareOp::kEq,
                 RangeOf(LogicalType::Decimal(38, 0)).max},
        FoldCase{"h <= -99999999999999999999999999999999999999", kCompare, CompareOp::kLe,
                 RangeOf(LogicalType::Decimal(38, 0)).min},
        FoldCase{"h < 1.5", kCompare, CompareOp::kLe, 1}, FoldCase{"h = 1.5", kFalse}));

// A literal folds exactly into a DECIMAL column's scale, as its unscaled value (ADR 0021 rule 11):
// a fraction beyond the scale gives the nearest value on the kept side, and a literal beyond the
// precision makes the comparison a constant (divergence D14).
TEST_P(FoldDecimalTest, Folds) {
  const FoldCase& c = GetParam();
  const Catalog catalog = MakeCatalog();
  const std::string sql = "SELECT COUNT(*) FROM dec WHERE " + std::string(c.where);
  auto plan = BindSql(sql, catalog);
  ASSERT_TRUE(plan.ok()) << sql << ": " << plan.status().ToString();
  // The Filter is below the Aggregate, and below a Compute for a computed operand.
  int depth = 1;
  while (!std::holds_alternative<FilterNode>(Nth(*plan, depth))) {
    ++depth;
  }
  const Predicate& p = std::get<FilterNode>(Nth(*plan, depth)).predicates.at(0);
  EXPECT_EQ(p.kind, c.kind);
  EXPECT_EQ(p.column.has_value(), c.kind != Predicate::Kind::kFalse);
  if (c.kind == Predicate::Kind::kCompare) {
    EXPECT_EQ(p.op, c.op);
    EXPECT_EQ(Int128ToString(std::get<Int128>(p.constant.value)), Int128ToString(c.value));
    ASSERT_TRUE(p.column.has_value());
    if (p.column.has_value()) {
      EXPECT_EQ(p.constant.type, p.column->type);
    }
  }
}

INSTANTIATE_TEST_SUITE_P(
    Binder, FoldDecimalTest,
    ::testing::Values(
        // DECIMAL(15,2): the unscaled value is the number times 100.
        FoldCase{"p = 1.5", kCompare, CompareOp::kEq, 150},
        FoldCase{"p = 1.50", kCompare, CompareOp::kEq, 150},
        FoldCase{"p < 2", kCompare, CompareOp::kLt, 200},
        FoldCase{"p > -0.07", kCompare, CompareOp::kGt, -7},
        FoldCase{"p <= 12.345", kCompare, CompareOp::kLe, 1234},
        FoldCase{"p < 12.345", kCompare, CompareOp::kLe, 1234},
        FoldCase{"p >= 12.345", kCompare, CompareOp::kGe, 1235},
        FoldCase{"p > 12.345", kCompare, CompareOp::kGe, 1235},
        FoldCase{"p > -12.345", kCompare, CompareOp::kGe, -1234}, FoldCase{"p = 12.345", kFalse},
        FoldCase{"p <> 12.345", kIsNotNull}, FoldCase{"p = 0.001", kFalse},
        FoldCase{"p > 0.001", kCompare, CompareOp::kGe, 1},
        FoldCase{"12.345 < p", kCompare, CompareOp::kGe, 1235},
        // The precision bounds the unscaled value: +-(10^15 - 1) for DECIMAL(15,2).
        FoldCase{"p <= 9999999999999.99", kCompare, CompareOp::kLe, 999999999999999},
        FoldCase{"p < 10000000000000", kIsNotNull}, FoldCase{"p > 10000000000000", kFalse},
        FoldCase{"p = 9999999999999.995", kFalse},
        FoldCase{"p < 9999999999999.995", kCompare, CompareOp::kLe, 999999999999999},
        FoldCase{"p > -10000000000000", kIsNotNull},
        // DECIMAL(9,4) and DECIMAL(38,10).
        FoldCase{"r = 0.0001", kCompare, CompareOp::kEq, 1},
        FoldCase{"r < 99999.99995", kCompare, CompareOp::kLe, 999999999},
        FoldCase{"r < 100000", kIsNotNull},
        FoldCase{"z = 1234567890123456789012345678.0123456789", kCompare, CompareOp::kEq,
                 (Int128{1234567890123456789} * Int128{1'000'000'000'000'000'000} * 10) +
                     Int128{123456780123456789}},
        FoldCase{"z > 10000000000000000000000000000", kFalse},
        // Computed operands fold into their own type: p * q is DECIMAL(18,4), -p DECIMAL(15,2).
        FoldCase{"p * q > 100", kCompare, CompareOp::kGt, 1000000},
        FoldCase{"p * q <= 0.00001", kCompare, CompareOp::kLe, 0},
        FoldCase{"-p < -1.5", kCompare, CompareOp::kLt, -150},
        FoldCase{"p + i >= 99999999999999.995", kFalse},
        // An integer literal of more than 38 - s digits folds as well, where DuckDB fails to cast
        // it to its capped common type DECIMAL(38,s) (divergence D13).
        FoldCase{"p < 100000000000000000000000000000000000000", kIsNotNull},
        FoldCase{"p = 170141183460469231731687303715884105728", kFalse},
        FoldCase{"z > -170141183460469231731687303715884105728", kIsNotNull},
        FoldCase{"p <> 99999999999999999999999999999999999999", kIsNotNull}));

// Numbers that DuckDB reads as DOUBLE (an exponent, or a decimal of more than 38 digits) are
// rounded to the nearest double first, then folded exactly (divergence D7).
INSTANTIATE_TEST_SUITE_P(
    ApproximateNumbers, FoldThroughBinderTest,
    ::testing::Values(
        FoldCase{"i16 = 1.0000000000000000000001e0", kCompare, CompareOp::kEq, 1},
        FoldCase{"i16 = 1.00000000000000000000000000000000000000001", kCompare, CompareOp::kEq, 1},
        FoldCase{"i16 < 1.00000000000000000000000000000000000000001", kCompare, CompareOp::kLt, 1},
        FoldCase{"i16 <= 0.99999999999999999999999999999999999999999", kCompare, CompareOp::kLe, 1},
        FoldCase{"i16 > -0.99999999999999999999999999999999999999999", kCompare, CompareOp::kGt,
                 -1},
        FoldCase{"i16 > 1.5e0", kCompare, CompareOp::kGe, 2}, FoldCase{"i16 = 1.5e0", kFalse},
        FoldCase{"u16 < 65535.9999999999999999999999999999999999999", kIsNotNull},  // < 65536
        FoldCase{"i64 = 1e3", kCompare, CompareOp::kEq, 1000},
        FoldCase{"i64 > 9007199254740993e0", kCompare, CompareOp::kGt, 9007199254740992},
        FoldCase{"i64 >= 9223372036854775808e0", kFalse}, FoldCase{"i64 < 1e400", kIsNotNull},
        FoldCase{"i64 > -1e400", kIsNotNull}, FoldCase{"i64 = 1e-400", kCompare, CompareOp::kEq, 0},
        // At most 38 digits: an exact DECIMAL, as in DuckDB.
        FoldCase{"i16 = 1.0000000000000000000000000000000000001", kFalse},
        FoldCase{"i16 < 1.0000000000000000000000000000000000001", kCompare, CompareOp::kLe, 1}));

// A date cast of a string literal is the DATE literal (days since 1970-01-01), in either spelling
// and on either side.
INSTANTIATE_TEST_SUITE_P(
    DateCasts, FoldThroughBinderTest,
    ::testing::Values(FoldCase{"dt = DATE '2013-07-01'", kCompare, CompareOp::kEq, 15887},
                      FoldCase{"dt = CAST('2013-07-01' AS DATE)", kCompare, CompareOp::kEq, 15887},
                      FoldCase{"dt = '2013-07-01'::DATE", kCompare, CompareOp::kEq, 15887},
                      FoldCase{"dt >= cast('1970-01-01' as Date)", kCompare, CompareOp::kGe, 0},
                      FoldCase{"dt < '1969-12-31' :: date", kCompare, CompareOp::kLt, -1},
                      FoldCase{"CAST('2024-01-31' AS DATE) < dt", kCompare, CompareOp::kGt, 19753},
                      FoldCase{"'2020-01-02'::DATE >= dt", kCompare, CompareOp::kLe, 18263},
                      FoldCase{"dt <> ('2020-01-02')::DATE", kCompare, CompareOp::kNe, 18263},
                      FoldCase{"(('2020-01-02'::DATE)) = dt", kCompare, CompareOp::kEq, 18263}));

// HAVING folds into the aggregate's type the same way: an integer SUM is HUGEINT, with the range
// +-(10^38 - 1), and MIN and MAX of a DECIMAL keep the column's (p,s).
TEST_P(FoldHavingTest, Folds) {
  const FoldCase& c = GetParam();
  const Catalog catalog = MakeCatalog();
  const std::string sql = "SELECT COUNT(*) FROM dec HAVING " + std::string(c.where);
  auto plan = BindSql(sql, catalog);
  ASSERT_TRUE(plan.ok()) << sql << ": " << plan.status().ToString();
  const Predicate& p = std::get<FilterNode>(Nth(*plan, 1)).predicates.at(0);
  EXPECT_EQ(p.kind, c.kind);
  EXPECT_EQ(p.column.has_value(), c.kind != Predicate::Kind::kFalse);
  if (c.kind == Predicate::Kind::kCompare) {
    EXPECT_EQ(p.op, c.op);
    EXPECT_EQ(Int128ToString(std::get<Int128>(p.constant.value)), Int128ToString(c.value));
    ASSERT_TRUE(p.column.has_value());
    if (p.column.has_value()) {
      EXPECT_EQ(p.constant.type, p.column->type);
    }
  }
}

INSTANTIATE_TEST_SUITE_P(
    Binder, FoldHavingTest,
    ::testing::Values(
        // HUGEINT (an integer SUM): +-(10^38 - 1).
        FoldCase{"SUM(i) = 99999999999999999999999999999999999999", kCompare, CompareOp::kEq,
                 RangeOf(LogicalType::kHugeInt).max},
        FoldCase{"SUM(i) < 100000000000000000000000000000000000000", kIsNotNull},
        FoldCase{"SUM(i) > -100000000000000000000000000000000000000", kIsNotNull},
        // 1e38 is a DOUBLE (below 10^38): SUM(i) >= 99999999999999997748809823456034029568.
        FoldCase{"SUM(i) >= 1e38", kCompare, CompareOp::kGe, static_cast<Int128>(1e38)},
        FoldCase{"SUM(i) >= 1.0000000000000001e38", kFalse},
        // MIN and MAX of DECIMAL(15,2) and DECIMAL(38,10): the column's scale.
        FoldCase{"MAX(p) < 12.345", kCompare, CompareOp::kLe, 1234},
        FoldCase{"MIN(p) >= -12.345", kCompare, CompareOp::kGe, -1234},
        FoldCase{"MIN(p) <> 0.001", kIsNotNull}, FoldCase{"MAX(z) = 0.00000000001", kFalse},
        FoldCase{"MAX(z) > 0.00000000001", kCompare, CompareOp::kGe, 1},
        // SUM of a DECIMAL(p,s) is DECIMAL(38,s).
        FoldCase{"SUM(p) > 1.5", kCompare, CompareOp::kGt, 150},
        FoldCase{"SUM(p) <= 12.345", kCompare, CompareOp::kLe, 1234},
        FoldCase{"SUM(r) = 0.00005", kFalse},
        FoldCase{"SUM(p) < 1000000000000000000000000000000000000", kIsNotNull},
        FoldCase{"SUM(p) > 170141183460469231731687303715884105727", kFalse},
        FoldCase{"MIN(z) >= -100000000000000000000000000000000000000", kIsNotNull}));

}  // namespace
}  // namespace antb1::plan
