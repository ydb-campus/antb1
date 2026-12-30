#include "antb1/plan/optimizer.h"

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <format>
#include <functional>
#include <iterator>
#include <limits>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <tuple>
#include <utility>
#include <variant>
#include <vector>

#include <gtest/gtest.h>

#include "antb1/common/knobs.h"
#include "antb1/plan/explain.h"
#include "antb1/plan/knob_bindings.h"
#include "antb1/plan/literal.h"
#include "antb1/plan/logical_plan.h"
#include "antb1/plan/shared_sub_plans.h"
#include "antb1/plan/stable_id.h"

#include "../compute_safety.h"
#include "plan_test_util.h"
#include "trace_test_util.h"

namespace antb1::plan {
namespace {

using testing::BindSql;
using testing::MakeCatalog;
using testing::Nth;

LogicalNodePtr Node(LogicalNode node);
LogicalPlan PlanOver(LogicalNodePtr root);

// Isolate a rewrite whose exact input or output tree the subsequent DPhyp
// search can change. Keep the same mode when checking a second optimization.
BindOptions DPccp() { return {.join_order = JoinOrderSearch::kDPccp}; }

LogicalPlan Optimized(std::string_view sql, const BindOptions& options = {}) {
  static const Catalog catalog = MakeCatalog();
  auto plan = BindSql(sql, catalog, options);
  EXPECT_TRUE(plan.ok()) << sql << ": " << plan.status().ToString();
  return plan.ok() ? Optimized(*plan, options) : LogicalPlan{};
}

TEST(OptimizerTest, RemovesRepeatedSelfJoinFromAnExistingMembershipTest) {
  auto catalog = MakeCatalog();
  const auto add = [&](std::string_view name, int64_t rows) {
    EXPECT_TRUE(catalog
                    .Register(std::string(name),
                              std::make_shared<testing::FakeTable>(testing::AllTypesSchema(), rows))
                    .ok());
  };
  add("picked", 1);
  add("events", 100'000);
  add("flags", 1'000);
  add("other_events", 100'000);
  struct Case {
    std::string_view name;
    std::string_view condition;
    std::string_view right_column = "c.i32";
    std::string_view left_input = "events c";
    std::string_view right_input = "events d";
    std::string_view selected = "f.i32";
    std::string_view outer_key = "p.i32";
    std::string_view self_operator = "JOIN";
    std::string_view wrapper_operator = "JOIN";
    std::string_view wrapper_condition = "f.i32 = variants.k";
    std::string_view first_condition = "a.i32 = b.i32 AND a.i16 <> b.i16";
    int remaining_event_scans = 4;
  };
  const std::vector<Case> cases = {
      {.name = "same test",
       .condition = "c.i32 = d.i32 AND c.i16 <> d.i16",
       .remaining_event_scans = 2},
      {.name = "opposite operand order",
       .condition = "c.i32 = d.i32 AND d.i16 <> c.i16",
       .right_column = "d.i32",
       .remaining_event_scans = 2},
      {.name = "different field", .condition = "c.i32 = d.i32 AND c.i64 <> d.i64"},
      {.name = "different residual", .condition = "c.i32 = d.i32 AND c.i16 < d.i16"},
      {.name = "additional residual",
       .condition = "c.i32 = d.i32 AND c.i16 <> d.i16 AND c.i64 < d.i64"},
      {.name = "additional equality",
       .condition = "c.i32 = d.i32 AND c.i16 = d.i16 AND c.i64 <> d.i64"},
      {.name = "ordinary equality required",
       .condition = "c.i32 IS NOT DISTINCT FROM d.i32 AND c.i16 <> d.i16"},
      {.name = "different relations",
       .condition = "c.i32 = d.i32 AND c.i16 <> d.i16",
       .right_input = "other_events d",
       .remaining_event_scans = 3},
      {.name = "different self join",
       .condition = "c.i32 = d.i32 AND c.i16 <> d.i16",
       .left_input = "other_events c",
       .right_input = "other_events d",
       .remaining_event_scans = 2},
      {.name = "different equality key on the same relation",
       .condition = R"(c."Mixed Case" = d."Mixed Case" AND c.i16 <> d.i16)",
       .right_column = R"(c."Mixed Case")"},
      {.name = "filtered left input",
       .condition = "c.i32 = d.i32 AND c.i16 <> d.i16",
       .left_input = "(SELECT i32, i16 FROM events WHERE i16 > 0) c"},
      {.name = "filtered right input",
       .condition = "c.i32 = d.i32 AND c.i16 <> d.i16",
       .right_input = "(SELECT i32, i16 FROM events WHERE i16 > 0) d"},
      {.name = "different membership key", .condition = "c.i16 = d.i16 AND c.i64 <> d.i64"},
      {.name = "different projected field",
       .condition = "c.i32 = d.i32 AND c.i16 <> d.i16",
       .selected = "f.i64",
       .outer_key = "p.i64"},
      {.name = "projected constant",
       .condition = "c.i32 = d.i32 AND c.i16 <> d.i16",
       .selected = "CAST(1 AS INTEGER)"},
      {.name = "wrapper projects the other side",
       .condition = "c.i32 = d.i32 AND c.i16 <> d.i16",
       .selected = "variants.k"},
      {.name = "outer wrapper",
       .condition = "c.i32 = d.i32 AND c.i16 <> d.i16",
       .wrapper_operator = "LEFT JOIN"},
      {.name = "wrapper does not use ordinary equality",
       .condition = "c.i32 = d.i32 AND c.i16 <> d.i16",
       .wrapper_condition = "f.i32 IS NOT DISTINCT FROM variants.k"},
      {.name = "filtered wrapper",
       .condition = "c.i32 = d.i32 AND c.i16 <> d.i16",
       .wrapper_condition = "f.i32 = variants.k AND f.i16 > variants.k"},
      {.name = "first membership does not prove variation",
       .condition = "c.i32 = d.i32 AND c.i16 <> d.i16",
       .first_condition = "a.i32 = b.i32"},
      {.name = "first membership uses a different equality",
       .condition = "c.i32 = d.i32 AND c.i16 <> d.i16",
       .first_condition = "a.i64 = b.i64 AND a.i16 <> b.i16"},
      {.name = "different equality fields within one self join",
       .condition = "c.i32 = d.i64 AND c.i16 <> d.i16"},
      {.name = "different fields of the same equality type",
       .condition = R"(c.i32 = d."Mixed Case" AND c.i16 <> d.i16)"},
      {.name = "different fields of the same inequality type",
       .condition = R"(c.i32 = d.i32 AND c.i32 <> d."Mixed Case")"},
      {.name = "outer self join",
       .condition = "c.i32 = d.i32 AND c.i16 <> d.i16",
       .self_operator = "LEFT JOIN"},
      {.name = "different inequality fields within one self join",
       .condition = "c.i32 = d.i32 AND c.i16 <> d.u16"},
      {.name = "same-side comparison", .condition = "c.i32 = d.i32 AND c.i16 <> c.u16"},
      {.name = "fallible residual",
       .condition = "c.i32 = d.i32 AND CAST(c.i64 AS SMALLINT) <> d.i16"},
      {.name = "boolean residual",
       .condition = "c.i32 = d.i32 AND (c.i16 <> d.i16 OR c.i64 <> d.i64)"},
  };
  for (const Case& c : cases) {
    SCOPED_TRACE(c.name);
    const auto bound = BindSql(
        std::format("SELECT p.i32 FROM picked p WHERE p.i32 IN "
                    "(SELECT a.i32 FROM events a JOIN events b "
                    "ON {}) "
                    "AND {} IN (SELECT {} FROM flags f {} "
                    "(SELECT {} AS k FROM {} {} {} ON {}) variants ON {})",
                    c.first_condition, c.outer_key, c.selected, c.wrapper_operator, c.right_column,
                    c.left_input, c.self_operator, c.right_input, c.condition, c.wrapper_condition),
        catalog);
    ASSERT_TRUE(bound.ok()) << bound.status();
    const auto plan = Optimized(*bound);
    const auto count_events = [](this const auto& self, const LogicalNode& node) -> int {
      if (const auto* scan = std::get_if<ScanNode>(&node)) {
        return static_cast<int>(scan->table_name == "events");
      }
      int total = 0;
      for (const auto& input : InputsOf(node)) {
        total += self(*input);
      }
      return total;
    };
    EXPECT_EQ(count_events(*plan.root), c.remaining_event_scans) << Explain(plan);
    if (c.name == "same test" || c.name == "opposite operand order") {
      const auto* second = testing::FirstJoin(plan);
      ASSERT_NE(second, nullptr);
      ASSERT_EQ(second->kind, JoinKind::kSemi);
      const auto* scan = std::get_if<ScanNode>(second->right.get());
      ASSERT_NE(scan, nullptr);
      EXPECT_EQ(scan->table_name, "flags");
    }
    EXPECT_EQ(PositionMismatch(plan), std::nullopt);
    EXPECT_EQ(Explain(Optimized(plan)), Explain(plan));
  }
}

TEST(OptimizerTest, RejectsIncompleteOrMixedTypePredicatesWhenSkippingRows) {
  using enum Predicate::Kind;
  const BoundColumn number{.type = LogicalType::kInteger};
  const BoundColumn text{.type = LogicalType::kVarchar};
  const Constant integer{.type = LogicalType::kInteger, .value = Int128{1}};
  const Constant pattern{.type = LogicalType::kVarchar, .value = std::string("tag%")};
  const Constant null_pattern{.type = LogicalType::kVarchar};
  EXPECT_FALSE(CanSkipPredicate({.kind = kCompare, .constant = integer}));
  EXPECT_FALSE(CanSkipPredicate({.kind = kCompare, .column = text, .constant = integer}));
  EXPECT_TRUE(CanSkipPredicate({.kind = kLike, .column = text, .constant = pattern}));
  EXPECT_FALSE(CanSkipPredicate({.kind = kLike, .column = number, .constant = pattern}));
  EXPECT_FALSE(CanSkipPredicate({.kind = kLike, .column = text, .constant = integer}));
  EXPECT_FALSE(CanSkipPredicate({.kind = kNotLike, .column = text, .constant = null_pattern}));
  EXPECT_FALSE(CanSkipPredicate({.kind = kCompareColumns, .column = text}));
  EXPECT_FALSE(CanSkipPredicate({.kind = kCompareColumns, .column = text, .other = number}));
  EXPECT_TRUE(CanSkipPredicate({.kind = kCompareColumns, .column = text, .other = text}));
}

TEST(OptimizerTest, BuiltinScalarFunctionsAreDeterministicOverDeterministicOperands) {
  const auto operand = std::make_shared<const Expr>(Expr{.node = ColumnExpr{}});
  for (const Function function :
       {Function::kRegexpReplace, Function::kEpochMs, Function::kExtract, Function::kDateTrunc,
        Function::kRound, Function::kStrlen, Function::kAbs, Function::kSubstring, Function::kUpper,
        Function::kLower, Function::kConcat}) {
    SCOPED_TRACE(static_cast<int>(function));
    EXPECT_TRUE(IsDeterministic(std::make_shared<const Expr>(
        Expr{.node = FunctionExpr{.function = function, .args = {operand}}})));
  }
}

TEST(OptimizerTest, UnknownScalarFunctionPreventsMovingItsWholeExpression) {
  const auto node = [](auto value) {
    return std::make_shared<const Expr>(Expr{.node = std::move(value)});
  };
  const auto column = node(ColumnExpr{});
  // An unclassified function must stay in place even when it appears inside a larger expression.
  const auto unknown =
      node(FunctionExpr{.function = static_cast<Function>(std::numeric_limits<std::uint8_t>::max()),
                        .args = {column}});
  EXPECT_FALSE(IsDeterministic(unknown));
  testing::TraceRecorder sink;
  PlannerTrace trace(sink);
  trace.Start();
  EXPECT_EQ(CheckJoinExpression(unknown, nullptr, JoinExpression::kResidual, &trace),
            ReorderProof::kVolatile);
  EXPECT_EQ(CheckJoinExpression(column, nullptr, JoinExpression::kCompute, &trace),
            ReorderProof::kTotal);
  trace.Finish(true);
  EXPECT_NE(sink.Find("join_expression", "volatile_expression"), nullptr);
  EXPECT_NE(sink.Find("join_expression", "deterministic_and_total"), nullptr);
  const auto call = node(FunctionExpr{.function = Function::kAbs, .args = {unknown}});
  EXPECT_FALSE(IsDeterministic(call));
  EXPECT_FALSE(IsDeterministic(node(ArithExpr{.left = unknown, .right = column})));
  EXPECT_FALSE(IsDeterministic(node(ArithExpr{.left = column, .right = unknown})));
  EXPECT_FALSE(IsDeterministic(node(CaseExpr{.whens = {unknown}, .thens = {column}})));
  EXPECT_FALSE(IsDeterministic(node(CaseExpr{.whens = {column}, .thens = {unknown}})));
  EXPECT_FALSE(
      IsDeterministic(node(CaseExpr{.whens = {column}, .thens = {column}, .otherwise = unknown})));
}

TEST(OptimizerTest, ReplacesLeftJoinNullKeyFilterWithAntiJoin) {
  const auto plan = Optimized(
      "SELECT a.i32 FROM t a LEFT JOIN t b ON a.i16 = b.i16, ok d "
      "WHERE b.i16 IS NULL AND a.i16 = d.i16",
      DPccp());
  const auto* inner = testing::FirstJoin(plan);
  ASSERT_NE(inner, nullptr) << Explain(plan);
  ASSERT_EQ(inner->kind, JoinKind::kInner);
  const auto* anti = std::get_if<JoinNode>(inner->left.get());
  if (anti == nullptr) {
    anti = std::get_if<JoinNode>(inner->right.get());
  }
  ASSERT_NE(anti, nullptr) << Explain(plan);
  EXPECT_EQ(anti->kind, JoinKind::kAnti);
  EXPECT_EQ(OutputIds(LogicalNode(*anti)), OutputIds(*anti->left));
  EXPECT_EQ(PositionMismatch(plan), std::nullopt);
  EXPECT_EQ(Explain(Optimized(plan, DPccp())), Explain(plan));
}

TEST(OptimizerTest, KeepsLeftJoinWhenNullTestDoesNotProveAnUnusedUnmatchedRow) {
  for (const std::string_view sql : {
           "SELECT b.i32 FROM t a LEFT JOIN t b ON a.i16 = b.i16 WHERE b.i16 IS NULL",
           "SELECT a.i32 FROM t a LEFT JOIN t b ON a.i16 = b.i16 WHERE b.i32 IS NULL",
           "SELECT a.i32 FROM t a LEFT JOIN t b ON a.i16 = b.i16 WHERE a.i16 IS NULL",
           "SELECT a.i32 FROM t a LEFT JOIN t b ON a.i16 IS NOT DISTINCT FROM b.i16 "
           "WHERE b.i16 IS NULL",
           "SELECT a.i32 FROM t a LEFT JOIN t b ON a.i16 = b.i16 AND a.i32 < b.i32 "
           "WHERE b.i16 IS NULL",
       }) {
    SCOPED_TRACE(sql);
    const auto plan = Optimized(sql);
    const auto* join = testing::FirstJoin(plan);
    ASSERT_NE(join, nullptr);
    EXPECT_EQ(join->kind, JoinKind::kLeft) << Explain(plan);
  }
}

TEST(OptimizerTest, SimplifiesLeftJoinWhenWhereRejectsPadding) {
  for (const std::string_view predicate :
       {"b.i32 > 2", "b.i32 IS NOT NULL", "a.i32 < b.i32", "b.i32 < b.\"Mixed Case\"",
        "b.i32 NOT IN (2, 3)", "b.s NOT LIKE 'x%'", "b.i32 > 2 AND b.i64 IS NULL"}) {
    SCOPED_TRACE(predicate);
    const auto plan = Optimized(std::format(
        "SELECT a.i32, b.i32 FROM t a LEFT JOIN t b ON a.i16 = b.i16 WHERE {}", predicate));
    const auto* join = testing::FirstJoin(plan);
    ASSERT_NE(join, nullptr);
    EXPECT_EQ(join->kind, JoinKind::kInner) << Explain(plan);
    EXPECT_EQ(std::holds_alternative<FilterNode>(*join->right), predicate != "a.i32 < b.i32");
    EXPECT_EQ(PositionMismatch(plan), std::nullopt);
    EXPECT_EQ(Explain(Optimized(plan)), Explain(plan));
  }
}

TEST(OptimizerTest, KeepsLeftJoinWithoutADirectNullRejectionProof) {
  for (const std::string_view suffix :
       {"AND b.i32 > 2", "WHERE a.i32 > 2", "WHERE b.i32 IS NULL", "WHERE b.i32 > 2 OR a.i32 > 2",
        "WHERE b.i32 IS DISTINCT FROM a.i32", "WHERE b.i32 IS NOT DISTINCT FROM a.i32",
        "AND a.i32 < b.i32 WHERE b.i32 > 2", "WHERE CAST(b.i32 AS SMALLINT) = 2 AND b.i64 > 2"}) {
    SCOPED_TRACE(suffix);
    const auto plan = Optimized(
        std::format("SELECT a.i32, b.i32 FROM t a LEFT JOIN t b ON a.i16 = b.i16 {}", suffix));
    const auto* join = testing::FirstJoin(plan);
    ASSERT_NE(join, nullptr);
    EXPECT_EQ(join->kind, JoinKind::kLeft) << Explain(plan);
  }
}

TEST(OptimizerTest, KeepsLeftJoinUnderAFilterWithANonSkippableAtom) {
  const auto bound =
      BindSql("SELECT b.i32 FROM t a LEFT JOIN t b ON a.i16 = b.i16 WHERE b.i32 > 2 AND b.i64 > 2",
              MakeCatalog());
  ASSERT_TRUE(bound.ok()) << bound.status();
  const auto* project = std::get_if<ProjectNode>(bound->root.get());
  ASSERT_NE(project, nullptr);
  const auto* where = std::get_if<FilterNode>(project->input.get());
  ASSERT_NE(where, nullptr);
  ASSERT_TRUE(std::holds_alternative<JoinNode>(*where->input));
  ASSERT_EQ(where->predicates.size(), 2U);
  FilterNode filter = *where;
  auto& comparison = filter.predicates.front();
  ASSERT_EQ(comparison.kind, Predicate::Kind::kCompare);
  ASSERT_TRUE(CanSkipPredicate(comparison));
  comparison.constant.type = comparison.constant.type == LogicalType::kBigInt
                                 ? LogicalType::kInteger
                                 : LogicalType::kBigInt;
  ASSERT_FALSE(CanSkipPredicate(comparison));
  const auto plan = Optimized(PlanOver(Node(std::move(filter))));
  const auto* join = testing::FirstJoin(plan);
  ASSERT_NE(join, nullptr);
  EXPECT_EQ(join->kind, JoinKind::kLeft) << Explain(plan);
}

TEST(OptimizerTest, KeepsNullRejectedLeftJoinOverANonTotalRightInput) {
  const auto bound = BindSql(
      "SELECT b.value FROM t a LEFT JOIN "
      "(SELECT i16 AS k, i32 AS n, CAST(i32 AS SMALLINT) AS value FROM t) b ON a.i16 = b.k "
      "WHERE b.n > 2",
      MakeCatalog());
  ASSERT_TRUE(bound.ok()) << bound.status();
  const auto* project = std::get_if<ProjectNode>(bound->root.get());
  ASSERT_NE(project, nullptr);
  const auto* filter = std::get_if<FilterNode>(project->input.get());
  ASSERT_NE(filter, nullptr);
  ASSERT_TRUE(std::holds_alternative<JoinNode>(*filter->input));
  const auto plan = Optimized(*bound);
  const auto* join = testing::FirstJoin(plan);
  ASSERT_NE(join, nullptr);
  EXPECT_EQ(join->kind, JoinKind::kLeft) << Explain(plan);
}

TEST(OptimizerTest, PricesWhereWithAnExistingRightInputFilter) {
  auto catalog = MakeCatalog();
  ASSERT_TRUE(
      catalog.Register("many", std::make_shared<testing::FakeTable>(testing::AllTypesSchema(), 800))
          .ok());
  const auto bound = BindSql(
      "SELECT a.i32, b.i32 FROM t a LEFT JOIN many b ON a.i16 = b.i16 AND b.i64 > 0 "
      "WHERE b.i32 = 2",
      catalog);
  ASSERT_TRUE(bound.ok()) << bound.status();
  const auto* before = testing::FirstJoin(*bound);
  ASSERT_NE(before, nullptr);
  ASSERT_GT(before->right_input_estimate, 100);
  EXPECT_EQ(before->build, BuildSide::kLeft);
  EXPECT_TRUE(std::holds_alternative<FilterNode>(*before->right));
  const auto plan = Optimized(*bound);
  const auto* join = testing::FirstJoin(plan);
  ASSERT_NE(join, nullptr);
  EXPECT_EQ(join->kind, JoinKind::kInner);
  EXPECT_EQ(join->build, BuildSide::kRight);
}

TEST(OptimizerTest, ASelectiveWhereDoesNotMakeAnUnrestrictedDimensionJoinSelective) {
  const auto bound = BindSql(
      "SELECT a.i32, b.i32, d.i16 FROM t a LEFT JOIN t b ON a.i16 = b.i16 "
      "JOIN t d ON a.i16 = d.i16 WHERE b.i32 = 2",
      MakeCatalog(), DPccp());
  ASSERT_TRUE(bound.ok()) << bound.status();
  const auto* before = testing::FirstJoin(*bound);
  ASSERT_NE(before, nullptr);
  EXPECT_EQ(before->estimate, 100);
  const auto plan = Optimized(*bound, DPccp());
  const auto* join = testing::FirstJoin(plan);
  ASSERT_NE(join, nullptr);
  ASSERT_EQ(join->kind, JoinKind::kInner);
  EXPECT_NE(std::get_if<JoinNode>(join->left.get()), nullptr) << Explain(plan);
  EXPECT_EQ(testing::ScannedTable(*join->right), "t") << Explain(plan);
}

TEST(OptimizerTest, ReordersAndRebuildsLeftJoinRejectedByWhere) {
  auto catalog = MakeCatalog();
  ASSERT_TRUE(
      catalog.Register("many", std::make_shared<testing::FakeTable>(testing::AllTypesSchema(), 800))
          .ok());
  const auto bound = BindSql(
      "SELECT a.i32, b.i32, d.i16 FROM t a LEFT JOIN many b ON a.i16 = b.i16 "
      "JOIN ok d ON a.i16 = d.i16 WHERE b.i32 > 2",
      catalog);
  ASSERT_TRUE(bound.ok()) << bound.status();
  const auto* original = testing::FirstJoin(*bound);
  ASSERT_NE(original, nullptr);
  EXPECT_EQ(original->estimate, 56);
  const auto plan = Optimized(*bound);
  const auto* join = testing::FirstJoin(plan);
  ASSERT_NE(join, nullptr);
  ASSERT_EQ(join->kind, JoinKind::kInner);
  EXPECT_EQ(join->build, BuildSide::kLeft) << Explain(plan);
  const auto* below = std::get_if<JoinNode>(join->left.get());
  ASSERT_NE(below, nullptr) << Explain(plan);
  EXPECT_EQ(below->kind, JoinKind::kInner);
  EXPECT_EQ(below->estimate, 7);
  const bool dimension_on_left = testing::ScannedTable(*below->left) == "ok";
  EXPECT_EQ(testing::ScannedTable(*(dimension_on_left ? below->left : below->right)), "ok");
  EXPECT_EQ(below->build, dimension_on_left ? BuildSide::kLeft : BuildSide::kRight);
  EXPECT_TRUE(std::holds_alternative<FilterNode>(*join->right));
  EXPECT_EQ(PositionMismatch(plan), std::nullopt);
  EXPECT_EQ(Explain(Optimized(plan)), Explain(plan));
}

TEST(OptimizerTest, PushesDateSideFilterPastInnerJoinWithSafeAntiProbe) {
  for (const auto& [on, where, should_push] :
       {std::tuple{"", "", true}, std::tuple{" AND CAST(b.i32 AS SMALLINT) = 1", "", false},
        std::tuple{"", " AND CAST(a.i32 AS SMALLINT) = 1", false}}) {
    const auto sql = std::format(
        "SELECT k, n FROM (SELECT d.i32 AS k, COUNT(*) AS n "
        "FROM t a LEFT JOIN t b ON a.i16 = b.i16{}, t d "
        "WHERE b.i16 IS NULL AND a.i16 = d.i16{} GROUP BY d.i32) g WHERE k = 4",
        on, where);
    SCOPED_TRACE(sql);
    const auto plan = Optimized(sql, DPccp());
    const auto* inner = testing::FirstJoin(plan);
    ASSERT_NE(inner, nullptr);
    ASSERT_EQ(inner->kind, JoinKind::kInner);
    const bool date_on_right = testing::ScannedTable(*inner->right) == "t";
    const auto& date = date_on_right ? inner->right : inner->left;
    const auto& probe = date_on_right ? inner->left : inner->right;
    const auto* anti = std::get_if<JoinNode>(probe.get());
    ASSERT_NE(anti, nullptr) << Explain(plan);
    ASSERT_EQ(anti->kind, JoinKind::kAnti) << Explain(plan);
    EXPECT_EQ(std::holds_alternative<FilterNode>(*date), should_push) << Explain(plan);
    EXPECT_EQ(PositionMismatch(plan), std::nullopt);
  }
}

TEST(OptimizerTest, MovesSelectiveInnerJoinBelowAntiAfterFilterPushdown) {
  auto catalog = MakeCatalog();
  const auto dimension = std::make_shared<testing::FakeTable>(testing::AllTypesSchema(), 20);
  dimension->WithStats(0, 0, {.min = 1, .max = 20, .rows = 20})
      .WithStats(0, 1, {.min = 1, .max = 10, .rows = 20});
  ASSERT_TRUE(catalog.Register("dim", dimension).ok());
  const auto fanout = std::make_shared<testing::FakeTable>(testing::AllTypesSchema(), 20);
  fanout->WithStats(0, 0, {.min = 1, .max = 10, .rows = 20})
      .WithStats(0, 1, {.min = 1, .max = 10, .rows = 20});
  ASSERT_TRUE(catalog.Register("fanout", fanout).ok());
  const auto flat = std::make_shared<testing::FakeTable>(testing::AllTypesSchema(), 20);
  flat->WithStats(0, 0, {.min = 1, .max = 20, .rows = 20})
      .WithStats(0, 1, {.min = 4, .max = 4, .rows = 20});
  ASSERT_TRUE(catalog.Register("flat", flat).ok());
  const auto large_dim = std::make_shared<testing::FakeTable>(testing::AllTypesSchema(), 200);
  large_dim->WithStats(0, 0, {.min = 1, .max = 200, .rows = 200})
      .WithStats(0, 1, {.min = 1, .max = 10, .rows = 200});
  ASSERT_TRUE(catalog.Register("large_dim", large_dim).ok());
  ASSERT_TRUE(catalog
                  .Register("no_stats",
                            std::make_shared<testing::FakeTable>(testing::AllTypesSchema(), 100))
                  .ok());
  ASSERT_TRUE(catalog
                  .Register("almost_full",
                            std::make_shared<testing::FakeTable>(testing::AllTypesSchema(), 95))
                  .ok());
  for (const auto& [from, filter, extra, moves, dimension_side] :
       {std::tuple{"t a LEFT JOIN ok b ON a.i16 = b.i16, dim d", " WHERE k = 4", "", true,
                   BuildSide::kRight},
        std::tuple{"dim d, t a LEFT JOIN ok b ON a.i16 = b.i16", " WHERE k = 4", "", true,
                   BuildSide::kLeft},
        std::tuple{"t a LEFT JOIN ok b ON a.i16 = b.i16, dim d", "", "", false, BuildSide::kRight},
        std::tuple{"t a LEFT JOIN ok b ON a.i16 = b.i16, dim d", " WHERE k = 11", "", false,
                   BuildSide::kRight},
        std::tuple{"t a LEFT JOIN ok b ON a.i16 = b.i16, fanout d", " WHERE k = 4", "", false,
                   BuildSide::kRight},
        std::tuple{"t a LEFT JOIN ok b ON a.i16 = b.i16, flat d", " WHERE k = 4", "", false,
                   BuildSide::kRight},
        std::tuple{"t a LEFT JOIN ok b ON a.i16 = b.i16, large_dim d", " WHERE k = 4", "", false,
                   BuildSide::kRight},
        std::tuple{"t a LEFT JOIN ok b ON a.i16 = b.i16, no_stats d", " WHERE k = 4", "", false,
                   BuildSide::kRight},
        std::tuple{"no_stats a LEFT JOIN ok b ON a.i16 = b.i16, dim d", " WHERE k = 4", "", false,
                   BuildSide::kRight},
        std::tuple{"t a LEFT JOIN u b ON a.i16 = b.i16, dim d", " WHERE k = 4", "", false,
                   BuildSide::kRight},
        std::tuple{"t a LEFT JOIN almost_full b ON a.i16 = b.i16, dim d", " WHERE k = 4", "", false,
                   BuildSide::kRight},
        std::tuple{"t a LEFT JOIN t b ON a.i16 = b.i16, dim d", " WHERE k = 4", "", false,
                   BuildSide::kRight},
        std::tuple{"t a LEFT JOIN ok b ON a.i16 = b.i16, dim d", " WHERE k = 4",
                   " AND a.i32 = d.i32", false, BuildSide::kRight},
        std::tuple{"t a LEFT JOIN t b ON a.i16 = b.i16 AND CAST(b.i32 AS SMALLINT) = 1, dim d", "",
                   " AND d.i32 = 4", false, BuildSide::kRight},
        std::tuple{"t a LEFT JOIN ok b ON a.i16 = b.i16, dim d", "",
                   " AND d.i32 = 4 AND CAST(a.i32 AS SMALLINT) = 1", false, BuildSide::kRight}}) {
    const auto sql = std::format(
        "SELECT k, n FROM (SELECT d.i32 AS k, COUNT(*) AS n FROM {} "
        "WHERE b.i16 IS NULL AND a.i16 = d.i16{} GROUP BY d.i32) g{}",
        from, extra, filter);
    SCOPED_TRACE(sql);
    auto options = DPccp();
    options.memory_limit = 1'000'000;
    const auto bound = BindSql(sql, catalog, options);
    ASSERT_TRUE(bound.ok()) << bound.status();
    LogicalPlan fallback;
    const auto plan = Optimize(*bound, options, &fallback);
    ASSERT_TRUE(plan.ok()) << plan.status();
    const auto* top = testing::FirstJoin(*plan);
    ASSERT_NE(top, nullptr);
    EXPECT_EQ(top->kind, moves ? JoinKind::kAnti : JoinKind::kInner) << Explain(*plan);
    EXPECT_EQ(OutputIds(*plan->root), OutputIds(*bound->root));
    EXPECT_EQ(PositionMismatch(*plan), std::nullopt);
    if (moves) {
      const auto* inner = std::get_if<JoinNode>(top->left.get());
      ASSERT_NE(inner, nullptr);
      EXPECT_EQ(inner->kind, JoinKind::kInner);
      EXPECT_EQ(inner->estimate, 10);
      EXPECT_EQ(inner->build, dimension_side);
      EXPECT_TRUE(top->prepare_probe_build_first);
      ASSERT_NE(testing::FirstJoin(fallback), nullptr);
      EXPECT_EQ(testing::FirstJoin(fallback)->kind, JoinKind::kInner);
      EXPECT_EQ(Explain(Optimized(*plan, options)), Explain(*plan));

      testing::TraceRecorder sink;
      PlannerTrace trace(sink);
      options.trace = &trace;
      trace.Start();
      const auto traced = Optimize(*bound, options, &fallback);
      trace.Finish(traced.ok());
      ASSERT_TRUE(traced.ok()) << traced.status();
      EXPECT_EQ(Explain(*traced), Explain(*plan));
      const auto* event = sink.Find("reassociate_anti", "fewer_probes");
      ASSERT_NE(event, nullptr);
      EXPECT_EQ(event->phase, "rewrite");
      EXPECT_EQ(event->step, 26);
      EXPECT_EQ(event->outcome, TraceOutcome::kApplied);
    }
  }
}

TEST(OptimizerTest, MovesSelectiveInnerJoinToPreservedInput) {
  static const Catalog catalog = MakeCatalog();
  const auto bound = BindSql(
      "SELECT a.i32, b.i32, d.i16 FROM t AS a LEFT JOIN t AS b ON a.i16 = b.i16, ok AS d "
      "WHERE a.i16 = d.i16",
      catalog, DPccp());
  ASSERT_TRUE(bound.ok()) << bound.status().ToString();
  const auto* before = testing::FirstJoin(*bound);
  ASSERT_NE(before, nullptr);
  ASSERT_EQ(before->kind, JoinKind::kInner);
  const auto* before_outer = std::get_if<JoinNode>(before->left.get());
  if (before_outer == nullptr) {
    before_outer = std::get_if<JoinNode>(before->right.get());
  }
  ASSERT_NE(before_outer, nullptr);
  ASSERT_EQ(before_outer->kind, JoinKind::kLeft);

  const auto plan = Optimized(*bound, DPccp());
  const auto* outer = testing::FirstJoin(plan);
  ASSERT_NE(outer, nullptr);
  ASSERT_EQ(outer->kind, JoinKind::kLeft) << Explain(plan);
  const auto* inner = std::get_if<JoinNode>(outer->left.get());
  ASSERT_NE(inner, nullptr);
  EXPECT_EQ(inner->kind, JoinKind::kInner);
  const bool preserved_on_left = before_outer == std::get_if<JoinNode>(before->left.get());
  const auto& preserved = preserved_on_left ? inner->left : inner->right;
  const auto& dimension = preserved_on_left ? inner->right : inner->left;
  const auto original_ids = OutputIds(*before_outer->left);
  const auto preserved_ids = OutputIds(*preserved);
  EXPECT_FALSE(preserved_ids.empty());
  EXPECT_TRUE(std::ranges::all_of(
      preserved_ids, [&](ColumnId id) { return std::ranges::contains(original_ids, id); }));
  EXPECT_EQ(testing::ScannedTable(*dimension), "ok");
  EXPECT_EQ(inner->build, before->build);
  EXPECT_EQ(before_outer->build, BuildSide::kRight);
  EXPECT_EQ(outer->build, BuildSide::kLeft);
  EXPECT_EQ(inner->estimate, before->estimate);
  EXPECT_EQ(outer->left_input_estimate, inner->estimate);
  ASSERT_EQ(outer->keys.size(), 1U);
  ASSERT_EQ(before_outer->keys.size(), 1U);
  EXPECT_EQ(outer->keys.front().left.id, before_outer->keys.front().left.id);
  EXPECT_EQ(outer->keys.front().right.id, before_outer->keys.front().right.id);
  EXPECT_EQ(OutputIds(*plan.root), OutputIds(*bound->root));
  EXPECT_EQ(PositionMismatch(plan), std::nullopt);
  EXPECT_EQ(Explain(Optimized(plan, DPccp())), Explain(plan));
}

TEST(OptimizerTest, ReassociationPricesTheLeftJoinAfterBothReductions) {
  // Each dimension selects a fifth of the preserved rows. Even when 20 rows
  // already warrant a left build, the second dimension must still move below it.
  for (const auto& [right_rows, ratio, expected] :
       {std::tuple{100, 100, BuildSide::kLeft}, std::tuple{8, 100, BuildSide::kRight},
        std::tuple{9, 100, BuildSide::kLeft}, std::tuple{9, 300, BuildSide::kRight}}) {
    SCOPED_TRACE(std::format("right rows {}, ratio {}", right_rows, ratio));
    auto catalog = MakeCatalog();
    const auto facts = std::make_shared<testing::FakeTable>(testing::AllTypesSchema(), 100);
    facts->WithDistinctCount(0, 0, 100).WithDistinctCount(0, 1, 100).WithDistinctCount(0, 2, 100);
    const auto dim = std::make_shared<testing::FakeTable>(testing::AllTypesSchema(), 20);
    const auto details =
        std::make_shared<testing::FakeTable>(testing::AllTypesSchema(), right_rows);
    ASSERT_TRUE(catalog.Register("facts", facts).ok());
    ASSERT_TRUE(catalog.Register("dim", dim).ok());
    ASSERT_TRUE(catalog.Register("details", details).ok());
    auto options = DPccp();
    options.build_side_ratio = ratio;
    const auto bound = BindSql(
        "SELECT a.i16, b.i32, d.i32, e.i64 FROM facts a LEFT JOIN details b ON a.i16 = b.i16 "
        "JOIN dim d ON a.i32 = d.i32 JOIN dim e ON a.i64 = e.i64",
        catalog, options);
    ASSERT_TRUE(bound.ok()) << bound.status();
    testing::TraceRecorder sink;
    PlannerTrace trace(sink);
    options.trace = &trace;
    trace.Start();
    const auto plan = Optimized(*bound, options);
    trace.Finish(true);
    options.trace = nullptr;
    // Pruning can clear the right estimate. Inspect both inputs at the decision itself.
    const auto* decision = sink.Find("build_side");
    ASSERT_NE(decision, nullptr);
    EXPECT_EQ(decision->step, 2);
    EXPECT_EQ(testing::Fact(*decision, "left_rows"), 4);
    EXPECT_EQ(testing::Fact(*decision, "right_rows"), right_rows);
    const auto* outer = testing::FirstJoin(plan);
    ASSERT_NE(outer, nullptr);
    ASSERT_EQ(outer->kind, JoinKind::kLeft) << Explain(plan);
    EXPECT_EQ(outer->left_input_estimate, 4);
    EXPECT_EQ(outer->build, expected);
    EXPECT_EQ(OutputIds(*plan.root), OutputIds(*bound->root));
    EXPECT_EQ(PositionMismatch(plan), std::nullopt);
    EXPECT_EQ(Explain(Optimized(plan, options)), Explain(plan));
  }
}

TEST(OptimizerTest, ReassociationKeepsRootOutputOrder) {
  static const Catalog catalog = MakeCatalog();
  const auto bound = BindSql(
      "SELECT a.i32, b.i32, d.i16 FROM t AS a LEFT JOIN t AS b ON a.i16 = b.i16 "
      "JOIN ok AS d ON a.i16 = d.i16",
      catalog);
  ASSERT_TRUE(bound.ok()) << bound.status();
  const auto* top = testing::FirstJoin(*bound);
  ASSERT_NE(top, nullptr);
  ASSERT_TRUE(std::holds_alternative<JoinNode>(*top->left));

  const auto left_first = PlanOver(Node(*top));
  const auto kept = Optimized(left_first);
  for (const auto capture : {TracePlans::kNone, TracePlans::kChanged, TracePlans::kAll}) {
    testing::TraceRecorder sink;
    PlannerTrace trace(sink, {.plans = capture, .rule = "preserve_output"});
    trace.Start();
    const auto traced = Optimized(left_first, {.trace = &trace});
    trace.Finish(true);
    EXPECT_EQ(Explain(traced), Explain(kept));
    const auto* discarded = sink.Find("preserve_output", "output_order_changed");
    ASSERT_NE(discarded, nullptr);
    EXPECT_EQ(discarded->step, 2);
    const auto id = testing::Fact(*discarded, "candidate_id").value_or(-1);
    ASSERT_GE(id, 0);
    if (capture == TracePlans::kNone) {
      EXPECT_EQ(id, 0);
    } else {
      EXPECT_GT(id, 0);
      EXPECT_TRUE(std::ranges::any_of(sink.events, [&](const TraceEvent& e) {
        return e.node && std::cmp_equal(e.node_id, id) && e.event_id < discarded->event_id &&
               e.node_id != discarded->node_id;
      }));
    }
  }
  ASSERT_NE(testing::FirstJoin(kept), nullptr);
  EXPECT_EQ(testing::FirstJoin(kept)->kind, JoinKind::kInner);
  EXPECT_EQ(OutputIds(*kept.root), OutputIds(*left_first.root));

  JoinNode reversed = *top;
  std::swap(reversed.left, reversed.right);
  for (auto& key : reversed.keys) {
    std::swap(key.left, key.right);
  }
  reversed.build = reversed.build == BuildSide::kLeft ? BuildSide::kRight : BuildSide::kLeft;
  const auto right_first = PlanOver(Node(std::move(reversed)));
  const auto moved = Optimized(right_first);
  const auto* outer = testing::FirstJoin(moved);
  ASSERT_NE(outer, nullptr);
  ASSERT_EQ(outer->kind, JoinKind::kLeft) << Explain(moved);
  const auto* inner = std::get_if<JoinNode>(outer->left.get());
  ASSERT_NE(inner, nullptr);
  EXPECT_EQ(testing::ScannedTable(*inner->left), "ok");
  EXPECT_EQ(OutputIds(*moved.root), OutputIds(*right_first.root));
  EXPECT_EQ(PositionMismatch(moved), std::nullopt);
}

TEST(OptimizerTest, LeavesIneligibleInnerJoinsAboveLeftJoin) {
  for (const std::string_view sql : {
           // Reassociation on the preserved input cannot supply a key from the padded input.
           "SELECT a.i32, b.i32 FROM t AS a LEFT JOIN t AS b ON a.i16 = b.i16, ok AS d "
           "WHERE b.i16 = d.i16",
           // The inner join needs columns from both sides of the left join.
           "SELECT a.i32, b.i32 FROM t AS a LEFT JOIN t AS b ON a.i16 = b.i16, ok AS d "
           "WHERE a.i16 = d.i16 AND b.i16 = d.i16",
           // The outer join also evaluates a residual.
           "SELECT a.i32, b.i32 FROM t AS a LEFT JOIN t AS b ON a.i16 = b.i16 AND a.i32 > b.i32, "
           "ok AS d WHERE a.i16 = d.i16",
           // The upper join is estimated to retain every preserved row.
           "SELECT a.i32, b.i32 FROM t AS a LEFT JOIN t AS b ON a.i16 = b.i16, t AS d "
           "WHERE a.i16 = d.i16",
       }) {
    SCOPED_TRACE(sql);
    static const Catalog catalog = MakeCatalog();
    const auto bound = BindSql(sql, catalog, DPccp());
    ASSERT_TRUE(bound.ok()) << bound.status();
    const auto* before = testing::FirstJoin(*bound);
    ASSERT_NE(before, nullptr);
    const auto* original_left_join = std::get_if<JoinNode>(before->left.get());
    const bool on_left =
        original_left_join != nullptr && original_left_join->kind == JoinKind::kLeft;
    if (!on_left) {
      original_left_join = std::get_if<JoinNode>(before->right.get());
    }
    ASSERT_NE(original_left_join, nullptr);
    ASSERT_EQ(original_left_join->kind, JoinKind::kLeft);
    const auto plan = Optimized(*bound, DPccp());
    const auto* join = testing::FirstJoin(plan);
    ASSERT_NE(join, nullptr);
    EXPECT_EQ(join->kind, JoinKind::kInner) << Explain(plan);
    const auto* left_join = std::get_if<JoinNode>((on_left ? join->left : join->right).get());
    ASSERT_NE(left_join, nullptr);
    EXPECT_EQ(left_join->kind, JoinKind::kLeft);
    EXPECT_EQ(PositionMismatch(plan), std::nullopt);
  }
}

TEST(OptimizerTest, ReassociationRequiresOrdinaryKeysAndKnownProbeReduction) {
  static const Catalog catalog = MakeCatalog();
  const auto bound = BindSql(
      "SELECT a.i32, b.i32, d.i16 FROM t AS a LEFT JOIN t AS b ON a.i16 = b.i16 "
      "JOIN ok AS d ON a.i16 = d.i16",
      catalog, DPccp());
  ASSERT_TRUE(bound.ok()) << bound.status();
  const auto* top = testing::FirstJoin(*bound);
  ASSERT_NE(top, nullptr);
  const auto* left_join = std::get_if<JoinNode>(top->left.get());
  ASSERT_NE(left_join, nullptr);
  ASSERT_EQ(left_join->kind, JoinKind::kLeft);
  const auto inputs = InputsOf(*bound->root);
  ASSERT_EQ(inputs.size(), 1U);
  ASSERT_EQ(std::get_if<JoinNode>(inputs.front().get()), top);
  for (const std::string_view gate :
       {"inner null-equal", "outer null-equal", "unknown output", "more probes", "unknown probe",
        "saturated probe", "key on nullable side", "fallible comparison", "preserved build"}) {
    SCOPED_TRACE(gate);
    JoinNode higher = *top;
    JoinNode lower = *left_join;
    if (gate == "inner null-equal") {
      higher.keys.front().null_equal = true;
    } else if (gate == "outer null-equal") {
      lower.keys.front().null_equal = true;
    } else if (gate == "unknown output") {
      higher.estimate.reset();
    } else if (gate == "more probes") {
      higher.estimate = 101;
    } else if (gate == "unknown probe") {
      lower.left_input_estimate.reset();
    } else if (gate == "saturated probe") {
      lower.left_input_estimate = std::numeric_limits<int64_t>::max();
    } else if (gate == "key on nullable side") {
      higher.keys.push_back(
          JoinKey{.left = lower.keys.front().right, .right = higher.keys.front().right});
    } else if (gate == "fallible comparison") {
      BoundColumn other = lower.keys.front().left;
      other.id = OutputIds(*lower.left)[1];
      other.type = LogicalType::kInteger;
      lower.left =
          Node(FilterNode{.input = lower.left,
                          .predicates = {Predicate{.kind = Predicate::Kind::kCompareColumns,
                                                   .column = lower.keys.front().left,
                                                   .other = other}}});
    } else {
      lower.build = BuildSide::kLeft;
    }
    higher.left = Node(std::move(lower));
    LogicalPlan trial = *bound;
    trial.root = WithInputs(*bound->root, {Node(std::move(higher))});
    testing::TraceRecorder sink;
    PlannerTrace trace(sink);
    auto options = DPccp();
    options.trace = &trace;
    trace.Start();
    const auto plan = Optimized(trial, options);
    trace.Finish(true);
    if (gate == "more probes" || gate == "unknown output") {
      const auto* refused = sink.Find("reassociate_left",
                                      gate == "more probes" ? "no_reduction" : "unknown_estimate");
      ASSERT_NE(refused, nullptr);
      EXPECT_EQ(refused->outcome, TraceOutcome::kRejected);
      EXPECT_EQ(testing::Fact(*refused, "probes_before"), 100);
      EXPECT_EQ(testing::Fact(*refused, "probes_after"), gate == "more probes" ? 101 : -1);
    }
    const auto* outermost = testing::FirstJoin(plan);
    ASSERT_NE(outermost, nullptr);
    ASSERT_EQ(outermost->kind, JoinKind::kInner) << Explain(plan);
    const auto* kept = std::get_if<JoinNode>(outermost->left.get());
    ASSERT_NE(kept, nullptr);
    EXPECT_EQ(kept->kind, JoinKind::kLeft);
    EXPECT_EQ(kept->build, gate == "preserved build" ? BuildSide::kLeft : BuildSide::kRight);
    EXPECT_EQ(PositionMismatch(plan), std::nullopt);
  }
}

TEST(OptimizerTest, ReassociationUsesFilteredPreservedRows) {
  auto catalog = MakeCatalog();
  const auto facts = std::make_shared<testing::FakeTable>(testing::AllTypesSchema(), 1000);
  facts->WithStats(0, 0, {.min = 1, .max = 1000, .rows = 1000})
      .WithDistinctCount(0, 0, 1000)
      .WithDistinctCount(0, 1, 100);
  ASSERT_TRUE(catalog.Register("facts", facts).ok());
  // Five preserved rows, then an estimated ten dimension matches per row. The dimension
  // join's output is smaller than the raw scan but larger than the original left join's probe.
  const auto bound = BindSql(
      "SELECT a.i32, b.i32 FROM facts AS a LEFT JOIN t AS b ON a.i16 = b.i16, facts AS d "
      "WHERE a.i32 = d.i32 AND a.i16 BETWEEN 1 AND 5",
      catalog);
  ASSERT_TRUE(bound.ok()) << bound.status();
  const auto* inner = testing::FirstJoin(*bound);
  ASSERT_NE(inner, nullptr);
  ASSERT_EQ(inner->kind, JoinKind::kInner);
  EXPECT_EQ(inner->estimate, 50);
  testing::TraceRecorder sink;
  PlannerTrace trace(sink);
  trace.Start();
  const auto plan = Optimized(*bound, {.trace = &trace});
  trace.Finish(true);
  // The five surviving rows now build the join. The orientation check fires before the probe
  // comparison.
  const auto* refused = sink.Find("reassociate_left", "outer_build_orientation");
  ASSERT_NE(refused, nullptr);
  EXPECT_EQ(refused->outcome, TraceOutcome::kRejected);
  EXPECT_EQ(testing::Fact(*refused, "probes_after"), std::nullopt);
  inner = testing::FirstJoin(plan);
  ASSERT_NE(inner, nullptr);
  ASSERT_EQ(inner->kind, JoinKind::kInner) << Explain(plan);
  const auto* left_join = std::get_if<JoinNode>(inner->left.get());
  if (left_join == nullptr) {
    left_join = std::get_if<JoinNode>(inner->right.get());
  }
  ASSERT_NE(left_join, nullptr);
  EXPECT_EQ(left_join->kind, JoinKind::kLeft);
  EXPECT_EQ(left_join->left_input_estimate, 5);
  EXPECT_EQ(PositionMismatch(plan), std::nullopt);
}

// Conditions on a union that the optimizer moves into its branches (ADR 0036's X7a): one branch
// left with a condition, none left, a condition on every branch, a comparison of two columns, a
// CTE referenced twice.
std::vector<std::string> UnionConditionQueries() {
  constexpr std::string_view kTagged =
      "SELECT x FROM (SELECT i16 AS x, 'a' AS tag FROM t UNION ALL SELECT i32 AS x, 'b' AS tag "
      "FROM u) AS v WHERE ";
  constexpr std::string_view kTwoColumns =
      "SELECT x FROM (SELECT i16 AS x, i32 AS y FROM t UNION ALL SELECT i32 AS x, i16 AS y FROM u) "
      "AS v WHERE x > y";
  constexpr std::string_view kTwoReferences =
      "WITH v AS (SELECT i16 AS x, 'a' AS tag FROM t UNION ALL SELECT i16 AS x, 'b' AS tag FROM "
      "u) SELECT COUNT(*) FROM v AS p, v AS q WHERE p.x = q.x AND p.tag = 'a' AND q.tag = 'b'";
  return {std::string(kTagged) + "tag = 'a' AND x > 3", std::string(kTagged) + "tag = 'c'",
          std::string(kTagged) + "tag LIKE 'a%'", std::string(kTwoColumns),
          std::string(kTwoReferences)};
}

// Count grouped inputs whose key restriction reached the base scan. The synthetic queries
// exercise ids remapped by both the aggregate and the derived-table projection.
int FilteredGroupScans(const LogicalNodePtr& node) {
  int count = 0;
  if (const auto* group = std::get_if<GroupAggregateNode>(node.get())) {
    const auto* filter = std::get_if<FilterNode>(group->input.get());
    if (filter != nullptr && std::holds_alternative<ScanNode>(*filter->input)) {
      count = static_cast<int>(std::ranges::count_if(filter->predicates, [](const Predicate& p) {
        return p.kind == Predicate::Kind::kCompare && p.op == CompareOp::kEq;
      }));
    }
  }
  for (const auto& input : InputsOf(*node)) {
    count += FilteredGroupScans(input);
  }
  return count;
}

TEST(OptimizerTest, FiltersGroupingKeysBeforeAggregationThroughAliases) {
  const auto plan = Optimized(
      "SELECT bucket, n FROM "
      "(SELECT i64 AS bucket, COUNT(*) AS n FROM t GROUP BY i64) AS g "
      "WHERE bucket = 4");
  EXPECT_EQ(FilteredGroupScans(plan.root), 1) << Explain(plan);
  const auto again = Optimize(plan);
  ASSERT_TRUE(again.ok()) << again.status().ToString();
  EXPECT_EQ(Explain(*again), Explain(plan));
  EXPECT_EQ(Explain(ResolvePositions(*again)), Explain(*again));
}

TEST(OptimizerTest, CarriesGroupedKeyEqualitiesToInnerAndLeftJoinInputs) {
  for (const char* kind : {"JOIN", "LEFT JOIN"}) {
    const auto plan = Optimized(
        std::format("WITH g AS (SELECT i64 AS k, COUNT(*) AS n FROM t GROUP BY i64) "
                    "SELECT a.k, a.n, b.n FROM g AS a {} g AS b ON a.k = b.k WHERE a.k = 4",
                    kind));
    EXPECT_EQ(FilteredGroupScans(plan.root), 2) << Explain(plan);
    const auto again = Optimize(plan);
    ASSERT_TRUE(again.ok()) << again.status().ToString();
    EXPECT_EQ(Explain(*again), Explain(plan));
    EXPECT_EQ(Explain(ResolvePositions(*again)), Explain(*again));
  }
}

TEST(OptimizerTest, PreservesSharedGroupingAcrossConsumerFilters) {
  auto catalog = MakeCatalog();
  auto large = std::make_shared<testing::FakeTable>(testing::AllTypesSchema(), 20'000'000);
  ASSERT_TRUE(catalog.Register("large_t", std::move(large)).ok());
  // Both consumers join on the aggregate result. Their key filters are independent. If those
  // filters split the shared group, the distinct union beneath it must be computed twice.
  constexpr std::string_view kQuery =
      "WITH g AS (SELECT k, SUM(v) AS n FROM "
      "(SELECT i64 AS k, i32 AS v FROM large_t UNION SELECT i64, i32 FROM t) AS u GROUP BY k) "
      "SELECT a.k, b.k FROM g AS a JOIN g AS b ON a.n = b.n "
      "JOIN (SELECT i64 AS z, COUNT(*) AS m FROM u GROUP BY i64) AS c ON a.n = c.m "
      "WHERE a.k = 4 AND c.z = 6";
  for (const auto& [restriction, pushed] :
       {std::pair{" AND b.k = 5", false}, std::pair{"", false}, std::pair{" AND b.k = 4", true}}) {
    SCOPED_TRACE(restriction);
    const auto result = testing::PlanSql(std::string(kQuery) + restriction, catalog);
    ASSERT_TRUE(result.ok()) << result.status().ToString();
    const auto& plan = *result;
    EXPECT_EQ(FilteredGroupScans(plan.root), 1) << "the unrelated group still filters its scan";
    const auto shared = SharedSubPlans(plan);
    ASSERT_EQ(shared.size(), 1U) << Explain(plan);
    ASSERT_EQ(shared.front().members.size(), 2U) << Explain(plan);
    for (const auto& member : shared.front().members) {
      const LogicalNode* node = member.get();
      while (const auto* project = std::get_if<ProjectNode>(node)) {
        node = project->input.get();
      }
      const auto* group = std::get_if<GroupAggregateNode>(node);
      ASSERT_NE(group, nullptr) << Explain(plan);
      if (pushed) {
        const auto* filter = std::get_if<FilterNode>(group->input.get());
        ASSERT_NE(filter, nullptr) << Explain(plan);
        EXPECT_TRUE(std::holds_alternative<SetOperationNode>(*filter->input)) << Explain(plan);
      } else {
        EXPECT_TRUE(std::holds_alternative<SetOperationNode>(*group->input)) << Explain(plan);
      }
    }
    EXPECT_EQ(PositionMismatch(plan), std::nullopt);
    EXPECT_EQ(Explain(Optimized(plan)), Explain(plan));
  }
}

TEST(OptimizerTest, SharingTrialIdentifiesTheReaderThatLeftTheGroup) {
  Catalog catalog;
  ASSERT_TRUE(catalog
                  .Register("facts", std::make_shared<testing::FakeTable>(testing::AllTypesSchema(),
                                                                          20'000'000))
                  .ok());
  constexpr std::string_view kQuery =
      "WITH g AS (SELECT i16 AS k, COUNT(*) AS n FROM facts GROUP BY i16) "
      "SELECT a.k, b.k, c.k FROM g a JOIN g b ON a.n=b.n JOIN g c ON b.n=c.n "
      "WHERE a.k=4 AND b.k=4 AND c.k=5";
  const auto baseline = testing::PlanSql(kQuery, catalog, DPccp());
  ASSERT_TRUE(baseline.ok()) << baseline.status();
  struct Trials final : PlanningObserver {
    bool stop = false;
    std::vector<TraceEvent> steps;
    std::vector<int> filters;

    bool Pause(const TraceEvent& step, const LogicalNodePtr& root) override {
      if (step.step != 12) {
        return true;
      }
      steps.push_back(step);
      filters.push_back(FilteredGroupScans(root));
      return !stop;
    }
  } observer;
  testing::TraceRecorder events;
  PlannerTrace trace(events, {}, &observer);
  trace.Start();
  trace.BeginAttempt();
  auto options = DPccp();
  options.trace = &trace;
  const auto result = testing::PlanSql(kQuery, catalog, options);
  trace.Finish(result.ok());
  ASSERT_TRUE(result.ok()) << result.status();
  EXPECT_EQ(Explain(*result), Explain(*baseline));

  // The first two readers still match after the trial. The third needs a different
  // restriction. The optimizer protects all three to keep the original sharing.
  const auto* retry = events.Find("protect", "retry");
  ASSERT_NE(retry, nullptr);
  EXPECT_EQ(retry->step, 12);
  EXPECT_EQ(testing::Fact(*retry, "protected"), 3);
  ASSERT_EQ(observer.steps.size(), 2U);
  EXPECT_EQ(observer.steps.front().trial_id, retry->trial_id);
  EXPECT_EQ(observer.steps.front().outcome, TraceOutcome::kRejected);
  EXPECT_EQ(observer.steps.front().reason, "lost_consumer");
  EXPECT_EQ(observer.steps.back().trial_id, retry->trial_id + 1);
  EXPECT_EQ(observer.filters, (std::vector<int>{3, 0}));
  EXPECT_EQ(std::ranges::count(events.events, "push_group_filters", &TraceEvent::rule), 1);
  const auto* missing = events.Find("protect_consumer", "no_reuse");
  ASSERT_NE(missing, nullptr);
  EXPECT_EQ(missing->trial_id, retry->trial_id);
  EXPECT_EQ(testing::Fact(*missing, "other_producer"), 0);
  EXPECT_EQ(std::ranges::count_if(
                events.events,
                [&](const TraceEvent& e) {
                  return e.trial_id == retry->trial_id && e.rule == "protect_consumer" &&
                         e.reason == "split_group" && e.node_id != missing->node_id &&
                         testing::Fact(e, "producer") == testing::Fact(*missing, "producer") &&
                         testing::Fact(e, "other_producer").value_or(0) > 0;
                }),
            2);

  // The rejected tree is still live. Stopping here prevents the protected retry.
  events.events.clear();
  observer.stop = true;
  observer.steps.clear();
  trace.Start();
  trace.BeginAttempt();
  trace.BeginReplan();
  const auto stopped = testing::PlanSql(kQuery, catalog, options);
  trace.EndReplan(false);
  trace.Finish(stopped.ok());
  EXPECT_TRUE(stopped.status().IsCancelled()) << stopped.status();
  ASSERT_EQ(observer.steps.size(), 1U);
  EXPECT_EQ(observer.steps.front().outcome, TraceOutcome::kRejected);
  const auto* cancelled = events.Find("trial", "cancelled");
  ASSERT_NE(cancelled, nullptr);
  EXPECT_EQ(cancelled->step, 12);
  EXPECT_EQ(events.Find("push_group_filters"), nullptr);
  // Only the cancelled trial belongs to pass 12. The retry and statement end outside it.
  const auto* attempt = events.Find("attempt", "superseded", cancelled->attempt_id);
  ASSERT_NE(attempt, nullptr);
  EXPECT_EQ(attempt->step, 0);
  const auto* finish = events.Find("finish");
  ASSERT_NE(finish, nullptr);
  EXPECT_EQ(finish->step, 0);
}

TEST(OptimizerTest, PushesDifferentKeyFiltersWhenRepeatedAggregationIsTooSmallToShare) {
  const auto plan = Optimized(
      "WITH g AS (SELECT i64 AS k, COUNT(*) AS n FROM t GROUP BY i64) "
      "SELECT a.k, b.k FROM g AS a JOIN g AS b ON a.n = b.n WHERE a.k = 4 AND b.k = 5");
  EXPECT_EQ(FilteredGroupScans(plan.root), 2) << Explain(plan);
}

TEST(OptimizerTest, KeepsPushdownWhenConsumersStillShareThePartialAggregate) {
  auto catalog = MakeCatalog();
  auto facts = std::make_shared<testing::FakeTable>(testing::AllTypesSchema(), 20'000'000);
  facts->WithDistinctCount(0, /*field=*/0, 100);
  ASSERT_TRUE(catalog.Register("facts", std::move(facts)).ok());
  // The fact side can be grouped once by its join key. Each consumer then restricts a
  // different dimension label, so its final grouping has its own input.
  const auto bound = BindSql(
      "WITH g AS (SELECT t.i32 AS label, COUNT(facts.i32) AS n FROM facts "
      "JOIN t ON facts.i16 = t.i16 GROUP BY t.i32) "
      "SELECT a.n, b.n FROM g AS a JOIN g AS b ON a.n = b.n "
      "WHERE a.label = 4 AND b.label = 5",
      catalog, DPccp());
  ASSERT_TRUE(bound.ok()) << bound.status().ToString();
  const auto plan = Optimized(*bound, DPccp());
  auto shared = SharedSubPlans(plan);
  std::erase_if(shared, [](const SharedSubPlan& group) { return !WorthSharing(group); });
  ASSERT_EQ(shared.size(), 1U) << Explain(plan);
  ASSERT_EQ(shared.front().members.size(), 2U) << Explain(plan);
  for (const auto& member : shared.front().members) {
    const auto* partial = std::get_if<GroupAggregateNode>(member.get());
    ASSERT_NE(partial, nullptr) << Explain(plan);
    ASSERT_TRUE(std::holds_alternative<ScanNode>(*partial->input)) << Explain(plan);
    EXPECT_EQ(std::get<ScanNode>(*partial->input).table_name, "facts");
  }
  EXPECT_EQ(Explain(Optimized(plan, DPccp())), Explain(plan));
}

TEST(OptimizerTest, GroupKeyEqualitiesComposeWithoutRepeatedRewrites) {
  for (const auto& [query, filters] : std::vector<std::pair<std::string_view, int>>{
           {"SELECT k FROM (SELECT i64 AS k, i32 AS j, COUNT(*) AS n FROM t "
            "GROUP BY i64, i32) AS g WHERE k = 4 AND j = 2 AND n > 0",
            2},
           {"WITH g AS (SELECT i64 AS k, COUNT(*) AS n FROM t GROUP BY i64) "
            "SELECT a.k FROM g AS a LEFT JOIN g AS b ON a.k = b.k "
            "LEFT JOIN g AS c ON a.k = c.k WHERE a.k = 4",
            3},
           {"SELECT k FROM (SELECT dt AS k, COUNT(*) AS n FROM t GROUP BY dt) AS g "
            "WHERE k = DATE '2013-07-01'",
            1},
           {"SELECT k FROM (SELECT i64 AS k, i64 + 0 AS j, COUNT(*) AS n FROM t "
            "GROUP BY i64) AS g WHERE k = 4",
            1},
           {"SELECT k FROM (SELECT i64 AS k, i64 + 1 AS j, COUNT(*) AS n FROM t "
            "GROUP BY i64) AS g WHERE k = 4",
            0}}) {
    const auto plan = Optimized(query);
    EXPECT_EQ(FilteredGroupScans(plan.root), filters) << query << "\n" << Explain(plan);
    const auto again = Optimize(plan);
    ASSERT_TRUE(again.ok()) << again.status().ToString();
    EXPECT_EQ(Explain(*again), Explain(plan));
  }
}

TEST(OptimizerTest, GroupKeyPushdownKeepsNullableOutputsAndStageBarriers) {
  for (const char* query :
       {"WITH g AS (SELECT i64 AS k, COUNT(*) AS n FROM t GROUP BY i64) "
        "SELECT a.k FROM g AS a LEFT JOIN g AS b ON a.k = b.k WHERE b.k = 4",
        "SELECT k FROM (SELECT i64 AS k, COUNT(*) AS n FROM t GROUP BY i64 LIMIT 2) AS g "
        "WHERE k = 4",
        "SELECT k FROM (SELECT i64 AS k, RANK() OVER (ORDER BY i64) AS r "
        "FROM t GROUP BY i64) AS g WHERE k = 4",
        "SELECT k FROM (SELECT d AS k, COUNT(*) AS n FROM t GROUP BY d) AS g WHERE k = 4",
        "SELECT k FROM (SELECT i64 AS k, COUNT(*) AS n FROM t GROUP BY i64) AS g "
        "WHERE n = 4",
        "SELECT k FROM (SELECT i64 AS k, COUNT(*) AS n FROM t GROUP BY ROLLUP(i64)) AS g "
        "WHERE k = 4",
        "WITH g AS (SELECT i64 AS k, COUNT(*) AS n FROM t GROUP BY i64) "
        "SELECT a.k FROM g AS a FULL JOIN g AS b ON a.k = b.k WHERE a.k = 4",
        "SELECT k FROM (SELECT a.i32 AS k FROM t AS a JOIN u AS b "
        "ON a.i64 = b.i64 AND a.i32 + b.i32 > 0) AS g WHERE k = 4"}) {
    const auto plan = Optimized(query);
    EXPECT_EQ(FilteredGroupScans(plan.root), 0) << query << "\n" << Explain(plan);
    const auto again = Optimize(plan);
    ASSERT_TRUE(again.ok()) << again.status().ToString();
    EXPECT_EQ(Explain(*again), Explain(plan));
  }
}

TEST(OptimizerTest, GroupKeyPushdownSettlesNewUnionFiltersInOnePass) {
  const auto plan = Optimized(
      "SELECT k FROM (SELECT k, COUNT(*) AS n FROM "
      "(SELECT i64 AS k FROM t UNION ALL SELECT i64 AS k FROM u) AS v GROUP BY k) AS g "
      "WHERE k = 4");
  const auto again = Optimize(plan);
  ASSERT_TRUE(again.ok()) << again.status().ToString();
  EXPECT_EQ(Explain(*again), Explain(plan));
  const auto text = Explain(plan);
  const auto first = text.find("Filter i64 = 4");
  ASSERT_NE(first, std::string::npos) << text;
  EXPECT_NE(text.find("Filter i64 = 4", first + 1), std::string::npos) << text;
}

TEST(OptimizerTest, CountStarWithoutWhereBecomesRowCount) {
  for (const auto& [sql, table] :
       {std::pair{"SELECT COUNT(*) FROM t", "t"}, std::pair{"SELECT count(*) AS n FROM T;", "T"}}) {
    const LogicalPlan plan = Optimized(sql);
    ASSERT_NE(plan.root, nullptr);
    const auto* rows = std::get_if<RowCountNode>(plan.root.get());
    ASSERT_NE(rows, nullptr) << sql << "\n" << Explain(plan);
    EXPECT_EQ(rows->table_name, table);
    EXPECT_EQ(rows->table->exact_row_count(), 100);
    ASSERT_EQ(plan.output.size(), 1U);
    EXPECT_EQ(plan.output[0].type, LogicalType::kBigInt);
  }
  // Under a LIMIT too.
  const LogicalPlan limited = Optimized("SELECT COUNT(*) FROM t LIMIT 1");
  EXPECT_TRUE(std::holds_alternative<RowCountNode>(Nth(limited, 1))) << Explain(limited);
}

TEST(OptimizerTest, RowCountNeedsASingleCountStarWithoutWhereAndAKnownRowCount) {
  for (const char* sql :
       {"SELECT COUNT(*) FROM u", "SELECT COUNT(*), COUNT(*) FROM t", "SELECT COUNT(i16) FROM t",
        "SELECT COUNT(*) FROM t WHERE i16 > 0", "SELECT COUNT(*) FROM t WHERE i16 < 40000",
        "SELECT COUNT(*) FROM t WHERE i16 = 40000"}) {
    const LogicalPlan plan = Optimized(sql);
    ASSERT_NE(plan.root, nullptr);
    EXPECT_TRUE(std::holds_alternative<AggregateNode>(*plan.root)) << sql << "\n" << Explain(plan);
  }
}

TEST(OptimizerTest, MetadataCountAutoNeverBypassesEligibility) {
  const std::vector<std::string> arguments{"metadata_count=auto"};
  const auto settings = ParseKnobs(arguments);
  ASSERT_TRUE(settings);
  for (const auto* sql :
       {"SELECT COUNT(*) FROM u", "SELECT COUNT(i16) FROM t", "SELECT COUNT(*), COUNT(*) FROM t"}) {
    SCOPED_TRACE(sql);
    KnobReport report;
    KnobContext knobs{.settings = *settings, .report = report};
    const auto normal = Optimized(sql);
    const auto configured = Optimized(sql, {.knobs = &knobs});
    EXPECT_EQ(Explain(configured), Explain(normal));
    EXPECT_TRUE(std::holds_alternative<AggregateNode>(*configured.root));
    ASSERT_EQ(report.evaluations.size(), 1U);
    EXPECT_EQ(report.evaluations.front().outcome, KnobOutcome::kUnread);
  }
}

TEST(OptimizerTest, MetadataCountDistinguishesVisitsToASharedAggregate) {
  const auto catalog = MakeCatalog();
  const auto plan =
      BindSql("SELECT COUNT(*) FROM ok UNION ALL SELECT COUNT(*) FROM ok", catalog).ValueOrDie();
  auto pair = std::get<UnionAllNode>(*plan.root);
  ASSERT_EQ(pair.inputs.size(), 2U);
  pair.inputs[1] = pair.inputs.front();
  pair.columns[1] = pair.columns.front();
  // Address resolution accepts a DAG, while Optimize requires each column ID to be
  // defined once. Verify the two visits here, then apply the same selector to the
  // equivalent bound tree whose two input aggregates have independent column IDs.
  const auto shared = Node(pair);
  const PlanAddresses addresses(shared);
  const auto target = addresses.Selector(std::array<std::size_t, 1>{1});
  ASSERT_TRUE(target.contains('~'));
  const std::vector<std::string> arguments{"metadata_count@" + target + "=off"};
  const auto settings = ParseKnobs(arguments);
  ASSERT_TRUE(settings);
  KnobReport shared_report;
  const auto matches = ResolveKnobs(shared, KnobId::kMetadataCount,
                                    {.settings = *settings, .report = shared_report}, 0);
  ASSERT_TRUE(matches.ok()) << matches.status();
  EXPECT_EQ(matches->root.Child(0), nullptr);
  ASSERT_NE(matches->root.Child(1), nullptr);
  EXPECT_EQ(matches->root.Child(1)->local, 0U);
  EXPECT_EQ(PlanAddresses(plan.root).Selector(std::array<std::size_t, 1>{1}), target);

  KnobReport report;
  KnobContext knobs{.settings = *settings, .report = report};
  const auto output = Optimize(plan, {.knobs = &knobs});
  ASSERT_TRUE(output.ok()) << output.status();
  const auto& rewritten = std::get<UnionAllNode>(*output->root);
  EXPECT_TRUE(std::holds_alternative<RowCountNode>(*rewritten.inputs[0]));
  EXPECT_TRUE(std::holds_alternative<AggregateNode>(*rewritten.inputs[1]));
  EXPECT_EQ(PlanAddresses(plan.root).Selector(std::array<std::size_t, 1>{1}), target);
  ASSERT_EQ(report.evaluations.size(), 1U);
  EXPECT_EQ(report.evaluations.front().outcome, KnobOutcome::kApplied);
}

TEST(OptimizerTest, TraceExplainsProofsAndBarriersWithoutChangingPlans) {
  const auto catalog = MakeCatalog();
  struct Case {
    std::string_view sql;
    std::string_view rule;
    std::string_view reason;
  };
  for (const auto& test :
       {Case{.sql = "SELECT b.i32 FROM t a LEFT JOIN t b ON a.i16=b.i16 WHERE b.i16 IS NULL",
             .rule = "anti_join",
             .reason = "right_output_required"},
        Case{.sql = "SELECT a.i32 FROM t a LEFT JOIN t b ON a.i16=b.i16 WHERE b.i32 IS NULL",
             .rule = "anti_join",
             .reason = "match_may_be_null"},
        Case{.sql = "SELECT a.i32 FROM t a LEFT JOIN t b ON a.i16=b.i16 WHERE b.i16 IS NULL",
             .rule = "anti_join",
             .reason = "unmatched_only"},
        Case{.sql = "SELECT a.i32 FROM t a LEFT JOIN t b ON a.i16=b.i16 WHERE b.i32 > 2",
             .rule = "padding_proof",
             .reason = "predicate_rejects_null"},
        Case{.sql = "SELECT b.v FROM t a LEFT JOIN "
                    "(SELECT i16 AS k, i32 AS n, CAST(i32 AS SMALLINT) AS v FROM t) b "
                    "ON a.i16 = b.k WHERE b.n > 2",
             .rule = "left_to_inner",
             .reason = "unsafe_input"},
        Case{.sql = "SELECT a.i32 FROM t a LEFT JOIN t b ON a.i16=b.i16",
             .rule = "propagate_key",
             .reason = "nullable_to_preserved"},
        Case{.sql = "SELECT i32 + 1, COUNT(*) FROM t GROUP BY i32 + 1",
             .rule = "dependency_proof",
             .reason = "non_key_input"},
        Case{.sql = "SELECT i32, i32 + 1, COUNT(*) FROM t GROUP BY i32, i32 + 1",
             .rule = "dependency_proof",
             .reason = "key_inputs_only"},
        Case{.sql = "SELECT i16 FROM t LIMIT 3",
             .rule = "limit_barrier",
             .reason = "operator_boundary"},
        Case{.sql = "SELECT i16 FROM t WHERE i16 = 3",
             .rule = "column_demand",
             .reason = "filter_predicates"},
        Case{.sql = "SELECT bucket,n FROM (SELECT i64 AS bucket, COUNT(*) AS n FROM t GROUP BY "
                    "i64) g WHERE bucket=4",
             .rule = "key_safety",
             .reason = "group_key"},
        Case{.sql = "SELECT k FROM (SELECT i64 AS k, COUNT(*) AS n FROM t GROUP BY i64 LIMIT 2) g "
                    "WHERE k=4",
             .rule = "key_safety",
             .reason = "operator_barrier"},
        Case{.sql = "SELECT k FROM (SELECT i64 AS k, COUNT(*) AS n FROM t GROUP BY i64) g "
                    "WHERE n=4",
             .rule = "key_safety",
             .reason = "not_group_key"},
        Case{.sql = "WITH g AS (SELECT i64 AS k, COUNT(*) AS n FROM t GROUP BY i64) "
                    "SELECT a.k, a.n, b.n FROM g a LEFT JOIN g b ON a.k=b.k WHERE a.k=4",
             .rule = "propagate_key",
             .reason = "left_to_right"},
        Case{.sql = "WITH g AS (SELECT i64 AS k, COUNT(*) AS n FROM t GROUP BY i64) "
                    "SELECT a.k, a.n, b.n FROM g a JOIN g b ON a.k=b.k WHERE b.k=4",
             .rule = "propagate_key",
             .reason = "right_to_left"},
        Case{.sql = "SELECT bucket,n FROM (SELECT i64 AS bucket, COUNT(*) AS n FROM t GROUP BY "
                    "i64) g WHERE bucket=4 AND n>2",
             .rule = "group_predicate",
             .reason = "not_key_equality"}}) {
    SCOPED_TRACE(test.sql);
    const auto original = Explain(Optimized(test.sql));
    for (const auto level : {TraceLevel::kSummary, TraceLevel::kDecisions}) {
      testing::TraceRecorder sink;
      PlannerTrace trace(sink, {.level = level});
      trace.Start();
      const auto plan = testing::PlanSql(test.sql, catalog, {.trace = &trace});
      trace.Finish(plan.ok());
      ASSERT_TRUE(plan.ok()) << plan.status();
      EXPECT_EQ(Explain(*plan), original);
      if (level == TraceLevel::kSummary) {
        EXPECT_EQ(sink.Find(test.rule), nullptr);
      } else {
        EXPECT_NE(sink.Find(test.rule, test.reason), nullptr) << test.reason;
      }
    }
  }
}

TEST(OptimizerTest, FilteredUnionRewritesDoNotTruncateAShortTrace) {
  // More branch roots than the identity budget. Only the enclosing pass roots
  // and a single unnesting verdict are relevant to this recording.
  std::string sql = "SELECT COUNT(*) FROM (SELECT i32 FROM t";
  for (int i = 0; i < 64; ++i) {
    sql += " UNION ALL SELECT i32 FROM t";
  }
  sql += ") u WHERE i32 > 0";
  const auto catalog = MakeCatalog();
  const auto bound = BindSql(sql, catalog);
  ASSERT_TRUE(bound.ok()) << bound.status();
  testing::TraceRecorder sink;
  PlannerTrace trace(sink, {.max_events = 64, .rule = "dependent_join"});
  trace.Start();
  const auto result = Optimize(*bound, {.trace = &trace});
  trace.Finish(result.ok());
  ASSERT_TRUE(result.ok()) << result.status();
  EXPECT_NE(sink.Find("dependent_join", "no_dependency"), nullptr);
  EXPECT_EQ(testing::Fact(sink.events.back(), "dropped"), 0);
  EXPECT_EQ(sink.events.back().reason, "completed");
}

TEST(OptimizerTest, TraceNumbersIndividualExpressionsWithinOneComputation) {
  testing::TraceRecorder sink;
  PlannerTrace trace(sink);
  trace.Start();
  const auto plan =
      testing::PlanSql("SELECT i32 + 0, i64 * 0 FROM t", MakeCatalog(), {.trace = &trace});
  trace.Finish(plan.ok());
  ASSERT_TRUE(plan.ok()) << plan.status();
  const auto* first = sink.Find("arithmetic", "normalized");
  ASSERT_NE(first, nullptr);
  EXPECT_EQ(first->step, 10);
  EXPECT_EQ(testing::Fact(*first, "expression"), 0);
  EXPECT_TRUE(std::ranges::any_of(sink.events, [&](const TraceEvent& event) {
    return event.rule == "arithmetic" && event.node_id == first->node_id &&
           testing::Fact(event, "expression") == 1;
  }));
  const auto* identity = sink.Find("identity", "zero_preserves_null");
  ASSERT_NE(identity, nullptr);
  EXPECT_EQ(identity->phase, "arithmetic");
  EXPECT_EQ(identity->step, 10);
}

TEST(OptimizerTest, TraceExplainsMetadataCountsDependentKeysAndLimitMovement) {
  const auto catalog = MakeCatalog();
  struct Case {
    std::string_view sql;
    int step;
    std::string_view rule;
    std::string_view reason;
    TraceOutcome outcome;
  };
  for (const auto& test :
       {Case{.sql = "SELECT COUNT(*) FROM t",
             .step = 5,
             .rule = "metadata_count",
             .reason = "exact_count",
             .outcome = TraceOutcome::kApplied},
        Case{.sql = "SELECT COUNT(*) FROM u",
             .step = 5,
             .rule = "metadata_count",
             .reason = "unknown_count",
             .outcome = TraceOutcome::kRejected},
        Case{.sql = "SELECT i32, i32 + 1, COUNT(*) FROM t GROUP BY i32, i32 + 1",
             .step = 6,
             .rule = "dependent_keys",
             .reason = "determined_by_other_keys",
             .outcome = TraceOutcome::kApplied},
        Case{.sql = "SELECT i32, i32 + 1, COUNT(*) FROM t GROUP BY i32, i32 + 1 LIMIT 1",
             .step = 6,
             .rule = "dependent_keys",
             .reason = "early_stop",
             .outcome = TraceOutcome::kRejected},
        Case{.sql = "SELECT i16 FROM t LIMIT 3",
             .step = 7,
             .rule = "limit_below_project",
             .reason = "row_preserving_project",
             .outcome = TraceOutcome::kApplied}}) {
    SCOPED_TRACE(test.sql);
    testing::TraceRecorder sink;
    PlannerTrace trace(sink);
    trace.Start();
    const auto plan = testing::PlanSql(test.sql, catalog, {.trace = &trace});
    trace.Finish(plan.ok());
    ASSERT_TRUE(plan.ok()) << plan.status();
    EXPECT_EQ(Explain(*plan), Explain(Optimized(test.sql)));
    const auto* event = sink.Find(test.rule, test.reason);
    ASSERT_NE(event, nullptr);
    EXPECT_EQ(event->phase, "rewrite");
    EXPECT_EQ(event->step, test.step);
    EXPECT_EQ(event->outcome, test.outcome);
  }
}

TEST(OptimizerTest, ScansReadOnlyReferencedFields) {
  // Fields of t: i16 0, i32 1, i64 2, u16 3, h 4, d 5, s 6, dt 7, bad 8, "Mixed Case" 9, from 10.
  const LogicalPlan plan =
      Optimized("SELECT s, i16, s AS again FROM t WHERE dt > '2013-07-01' AND i16 < 5 LIMIT 3");
  const auto& project = std::get<ProjectNode>(Nth(plan, 0));
  EXPECT_EQ(std::get<LimitNode>(Nth(plan, 1)).limit, 3);  // moved below the Project
  const auto& filter = std::get<FilterNode>(Nth(plan, 2));
  const auto& scan = std::get<ScanNode>(Nth(plan, 3));
  EXPECT_EQ(scan.fields, (std::vector<int>{0, 6, 7}));  // table order
  ASSERT_EQ(project.columns.size(), 3U);
  EXPECT_EQ(project.columns[0].index, 1);  // s
  EXPECT_EQ(project.columns[1].index, 0);  // i16
  EXPECT_EQ(project.columns[2].index, 1);  // s
  ASSERT_EQ(filter.predicates.size(), 2U);
  EXPECT_EQ(filter.predicates[0].column.value_or(BoundColumn{}).index, 2);  // dt
  EXPECT_EQ(filter.predicates[1].column.value_or(BoundColumn{}).index, 0);  // i16
  EXPECT_EQ(plan.output.size(), 3U);
  EXPECT_EQ(plan.output[2].name, "again");
}

TEST(OptimizerTest, AggregatesReadOnlyTheirArguments) {
  const LogicalPlan plan = Optimized("SELECT MAX(\"from\"), COUNT(*), SUM(d), MIN(d) FROM u");
  const auto& agg = std::get<AggregateNode>(Nth(plan, 0));
  const auto& scan = std::get<ScanNode>(Nth(plan, 1));
  EXPECT_EQ(scan.fields, (std::vector<int>{5, 10}));
  ASSERT_EQ(agg.aggregates.size(), 4U);
  EXPECT_EQ(agg.aggregates[0].arg.value_or(BoundColumn{}).index, 1);
  EXPECT_FALSE(agg.aggregates[1].arg.has_value());
  EXPECT_EQ(agg.aggregates[2].arg.value_or(BoundColumn{}).index, 0);
  EXPECT_EQ(agg.aggregates[3].arg.value_or(BoundColumn{}).index, 0);
}

TEST(OptimizerTest, CountStarWithWhereReadsOnlyTheFilteredColumns) {
  // A folded never-true comparison needs no column; the other one keeps its column.
  const LogicalPlan plan = Optimized("SELECT COUNT(*) FROM t WHERE u16 = -1 AND i64 <> 1.5");
  const auto& filter = std::get<FilterNode>(Nth(plan, 1));
  const auto& scan = std::get<ScanNode>(Nth(plan, 2));
  EXPECT_EQ(scan.fields, (std::vector<int>{2}));
  EXPECT_FALSE(filter.predicates.at(0).column.has_value());
  EXPECT_EQ(filter.predicates.at(1).column.value_or(BoundColumn{}).index, 0);
  // Without any column reference the scan reads no field at all (row counts only).
  const LogicalPlan none = Optimized("SELECT COUNT(*) FROM u");
  EXPECT_TRUE(std::get<ScanNode>(Nth(none, 1)).fields.empty());
}

// A Compute reads only the columns its kept expressions use; an expression nothing above uses is
// dropped, and a Compute left with none disappears.
TEST(OptimizerTest, ComputeKeepsOnlyWhatIsUsed) {
  const LogicalPlan plan = Optimized("SELECT i16 + 1 FROM t WHERE i32 // 2 > 0");
  EXPECT_EQ(Explain(plan),
            "Output: (i16 + 1):SMALLINT\n"
            "Project \"(i16 + 1)\"\n"
            "└─Compute (i16 + 1)\n"
            "  └─Filter \"(i32 // 2)\" > 0\n"
            "    └─Compute (i32 // 2)\n"
            "      └─Scan table=t source=fake columns=[i16, i32]\n");
  // The input: Scan(i16, i32) <- Compute(i16 + 1, i32 + 2); only i16 and i16 + 1 are used above.
  const auto catalog = testing::MakeCatalog();
  auto bound = BindSql("SELECT i16, i16 + 1 FROM t", catalog);
  ASSERT_TRUE(bound.ok());
  const auto& project = std::get<ProjectNode>(*bound->root);
  const auto& compute = std::get<ComputeNode>(*project.input);
  ComputeNode wider = compute;
  wider.exprs.push_back(std::make_shared<const Expr>(
      Expr{.node = ColumnExpr{.index = 2, .id = std::get<ScanNode>(*compute.input).ids.at(2)},
           .type = LogicalType::kInteger,
           .name = "unused"}));
  // A new column: an id above every id of the plan (the Project's are the last minted).
  wider.ids.push_back(ColumnId{std::to_underlying(std::ranges::max(OutputIds(project))) + 1});
  ProjectNode top = project;
  top.input = std::make_shared<const LogicalNode>(std::move(wider));
  const LogicalPlan expanded{.root = std::make_shared<const LogicalNode>(std::move(top)),
                             .output = bound->output};
  const LogicalPlan pruned = Optimized(expanded);
  for (const auto level : {TraceLevel::kSummary, TraceLevel::kDecisions}) {
    testing::TraceRecorder sink;
    PlannerTrace trace(sink, {.level = level});
    trace.Start();
    const auto traced = Optimized(expanded, {.trace = &trace});
    trace.Finish(true);
    EXPECT_EQ(Explain(traced), Explain(pruned));
    const auto* unused = sink.Find("prune_compute", "unused_expression");
    if (level == TraceLevel::kSummary) {
      EXPECT_EQ(unused, nullptr);
    } else {
      ASSERT_NE(unused, nullptr);
      EXPECT_EQ(testing::Fact(*unused, "expression"), 1);
      EXPECT_NE(sink.Find("prune_compute", "keep_compute"), nullptr);
    }
  }
  EXPECT_EQ(Explain(pruned),
            "Output: i16:SMALLINT (i16 + 1):SMALLINT\n"
            "Project i16, \"(i16 + 1)\"\n"
            "└─Compute (i16 + 1)\n"
            "  └─Scan table=t source=fake columns=[i16]\n");
  ProjectNode columns_only = project;
  columns_only.columns.pop_back();
  columns_only.ids.pop_back();
  const LogicalPlan dropped =
      Optimized(LogicalPlan{.root = std::make_shared<const LogicalNode>(std::move(columns_only)),
                            .output = {bound->output[0]}});
  EXPECT_EQ(Explain(dropped),
            "Output: i16:SMALLINT\n"
            "Project i16\n"
            "└─Scan table=t source=fake columns=[i16]\n");
}

// A Limit moves below a Compute too: only the rows kept are computed.
TEST(OptimizerTest, LimitMovesBelowCompute) {
  const LogicalPlan plan = Optimized("SELECT i32 * 2 FROM t ORDER BY i32 LIMIT 3");
  EXPECT_EQ(Explain(plan),
            "Output: (i32 * 2):INTEGER\n"
            "Project \"(i32 * 2)\"\n"
            "└─Limit 3\n"
            "  └─Sort i32 ASC NULLS LAST\n"
            "    └─Compute (i32 * 2)\n"
            "      └─Scan table=t source=fake columns=[i32]\n");
  const LogicalPlan unordered = Optimized("SELECT i32 * 2 FROM t LIMIT 3");
  EXPECT_EQ(Explain(unordered),
            "Output: (i32 * 2):INTEGER\n"
            "Project \"(i32 * 2)\"\n"
            "└─Compute (i32 * 2)\n"
            "  └─Limit 3\n"
            "    └─Scan table=t source=fake columns=[i32]\n");
}

TEST(OptimizerTest, SelectStarKeepsEveryField) {
  const LogicalPlan plan = Optimized("SELECT * FROM ok");
  EXPECT_EQ(std::get<ScanNode>(Nth(plan, 1)).fields, (std::vector<int>{0, 1}));
}

TEST(OptimizerTest, IsIdempotentAndKeepsTheOutput) {
  constexpr const char* kUnion =
      "SELECT x, COUNT(*) FROM (SELECT i16 AS x FROM t WHERE i32 > 1 UNION ALL SELECT i32 FROM u) "
      "AS v GROUP BY x";
  for (const char* sql :
       {"SELECT COUNT(*) FROM t", "SELECT * FROM ok WHERE s = 'x' LIMIT 2",
        "SELECT AVG(i32), MAX(dt) FROM t WHERE dt >= DATE '2013-07-01' AND d < 0.5",
        "SELECT i64, dt FROM u WHERE i64 > 9223372036854775807",
        "SELECT i32 - 1, COUNT(*) AS c FROM t GROUP BY i32, i32 - 1 ORDER BY c DESC LIMIT 3",
        "SELECT i32, i32 + 1, COUNT(*) FROM t GROUP BY i32, i32 + 1 LIMIT 1", kUnion}) {
    const LogicalPlan once = Optimized(sql);
    const LogicalPlan twice = Optimized(once);
    EXPECT_EQ(Explain(twice), Explain(once)) << sql;
  }
  for (const std::string& sql : UnionConditionQueries()) {
    const LogicalPlan once = Optimized(sql);
    EXPECT_EQ(Explain(Optimized(once)), Explain(once)) << sql;
  }
}

// A GROUP BY key computed only from other keys is dropped from the GroupAggregate and computed
// once per group above it (docs/adr/0018-dependent-group-keys.md); the output is unchanged.
TEST(OptimizerTest, GroupsByTheKeysThatDetermineTheOthers) {
  const LogicalPlan plan =
      Optimized("SELECT i32, i32 - 1, i32 * 2, COUNT(*) FROM t GROUP BY i32, i32 - 1, i32 * 2");
  EXPECT_EQ(Explain(plan),
            "Output: i32:INTEGER (i32 - 1):INTEGER (i32 * 2):INTEGER count_star():BIGINT\n"
            "Project i32, \"(i32 - 1)\", \"(i32 * 2)\", \"count_star()\"\n"
            "└─Project i32, \"(i32 - 1)\", \"(i32 * 2)\", \"COUNT(*)\"\n"
            "  └─Compute (i32 - 1), (i32 * 2)\n"
            "    └─GroupAggregate keys=[i32] COUNT(*)\n"
            "      └─Scan table=t source=fake columns=[i32]\n");
  // Under ORDER BY ... LIMIT the Limit stays right above the Sort (top-N).
  const LogicalPlan top = Optimized(
      "SELECT i32 - 1, COUNT(*) AS c FROM t GROUP BY i32, i32 - 1 ORDER BY c DESC LIMIT 3");
  EXPECT_EQ(Explain(top),
            "Output: (i32 - 1):INTEGER c:BIGINT\n"
            "Project \"(i32 - 1)\", c\n"
            "└─Limit 3\n"
            "  └─Sort c DESC NULLS LAST\n"
            "    └─Project i32, \"(i32 - 1)\", \"COUNT(*)\"\n"
            "      └─Compute (i32 - 1)\n"
            "        └─GroupAggregate keys=[i32] COUNT(*)\n"
            "          └─Scan table=t source=fake columns=[i32]\n");
  // A VARCHAR key, HAVING on the dependent key, and a key that is not the first one.
  const LogicalPlan having =
      Optimized("SELECT s, strlen(s), SUM(i16) FROM t GROUP BY s, strlen(s) HAVING strlen(s) > 1");
  EXPECT_EQ(Explain(having),
            "Output: s:VARCHAR strlen(s):BIGINT sum(i16):HUGEINT\n"
            "Project s, \"strlen(s)\", \"sum(i16)\"\n"
            "└─Filter \"strlen(s)\" > 1\n"
            "  └─Project s, \"strlen(s)\", \"SUM(i16)\"\n"
            "    └─Compute strlen(s)\n"
            "      └─GroupAggregate keys=[s] SUM(i16)\n"
            "        └─Scan table=t source=fake columns=[i16, s]\n");
  const LogicalPlan second =
      Optimized("SELECT i32, i16 + 1, COUNT(*) FROM t GROUP BY i32, i16, i16 + 1");
  EXPECT_EQ(Explain(second),
            "Output: i32:INTEGER (i16 + 1):SMALLINT count_star():BIGINT\n"
            "Project i32, \"(i16 + 1)\", \"count_star()\"\n"
            "└─Project i32, i16, \"(i16 + 1)\", \"COUNT(*)\"\n"
            "  └─Compute (i16 + 1)\n"
            "    └─GroupAggregate keys=[i32, i16] COUNT(*)\n"
            "      └─Scan table=t source=fake columns=[i16, i32]\n");
}

// Every rule keeps the column ids (ADR 0022): those of the output, those that the nodes above a
// rewritten node read, and those of the fields that a pruned Scan keeps.
TEST(OptimizerTest, KeepsTheColumnIds) {
  static const Catalog catalog = MakeCatalog();
  constexpr const char* kUnionJoin =
      "SELECT a.x FROM (SELECT i16 AS x FROM t UNION ALL SELECT i16 FROM u) AS a JOIN ok ON a.x = "
      "ok.i16";
  std::vector<std::string> queries = {
      "SELECT i16 + 1 FROM t WHERE i32 // 2 > 0",
      "SELECT COUNT(*) FROM t HAVING COUNT(*) > 1",
      "SELECT i32, i32 + 1, SUM(i32 + 1) FROM t GROUP BY i32, i32 + 1",
      "SELECT s, strlen(s), SUM(i16) FROM t GROUP BY s, strlen(s) HAVING strlen(s) > 1",
      "SELECT i32 * 2 FROM t ORDER BY i32 LIMIT 3",
      "SELECT * FROM ok WHERE s = 'x' LIMIT 2",
      "SELECT i16, s FROM t UNION ALL SELECT i32, s FROM u WHERE i64 > 3",
      kUnionJoin};
  std::ranges::copy(UnionConditionQueries(), std::back_inserter(queries));
  for (const std::string& sql : queries) {
    auto bound = BindSql(sql, catalog);
    ASSERT_TRUE(bound.ok()) << sql;
    const LogicalPlan optimized = Optimized(*bound);
    EXPECT_EQ(PositionMismatch(optimized), std::nullopt) << sql;
    EXPECT_EQ(OutputIds(*optimized.root), OutputIds(*bound->root)) << sql;
  }

  auto field = BindSql("SELECT i32 FROM t", catalog);
  ASSERT_TRUE(field.ok());
  const LogicalPlan pruned = Optimized(*field);
  const auto& scan = std::get<ScanNode>(Nth(pruned, 1));
  EXPECT_EQ(scan.fields, (std::vector<int>{1}));
  EXPECT_EQ(scan.ids, (std::vector<ColumnId>{std::get<ScanNode>(Nth(*field, 1)).ids.at(1)}));

  // RowCount is the COUNT(*) column it replaces: HAVING above it still reads it.
  auto counted = BindSql("SELECT COUNT(*) FROM t HAVING COUNT(*) > 1", catalog);
  ASSERT_TRUE(counted.ok());
  const LogicalPlan rows = Optimized(*counted);
  const auto& having = std::get<FilterNode>(*rows.root);
  const auto& count = std::get<RowCountNode>(*having.input);
  EXPECT_EQ(count.id, std::get<AggregateNode>(Nth(*counted, 1)).aggregates.at(0).id);
  EXPECT_EQ(having.predicates.at(0).column.value_or(BoundColumn{}).id, count.id);

  // The dependent key keeps its column, computed above the GroupAggregate, and the Project that
  // restores the order passes the GroupAggregate's columns through.
  auto grouped = BindSql("SELECT i32, i32 - 1, COUNT(*) FROM t GROUP BY i32, i32 - 1", catalog);
  ASSERT_TRUE(grouped.ok());
  const std::vector<ColumnId> group_ids = OutputIds(Nth(*grouped, 1));
  ASSERT_EQ(group_ids.size(), 3U);
  const LogicalPlan reduced = Optimized(*grouped);
  EXPECT_EQ(std::get<ProjectNode>(Nth(reduced, 1)).ids, group_ids);
  EXPECT_EQ(std::get<ComputeNode>(Nth(reduced, 2)).ids, (std::vector<ColumnId>{group_ids[1]}));
  EXPECT_EQ(std::get<GroupAggregateNode>(Nth(reduced, 3)).key_ids,
            (std::vector<ColumnId>{group_ids[0]}));
}

// Under a LIMIT without ORDER BY the nodes above stop reading early: a key computed above the
// GroupAggregate would skip the other groups, and so their errors. It stays a key.
TEST(OptimizerTest, KeepsDependentKeysUnderALimitWithoutASort) {
  for (const char* sql : {"SELECT i32, i32 + 1, COUNT(*) FROM t GROUP BY i32, i32 + 1 LIMIT 1",
                          "SELECT i32 + 1, COUNT(*) AS c FROM t GROUP BY i32, i32 + 1 HAVING c > 1 "
                          "LIMIT 2 OFFSET 1"}) {
    const LogicalPlan plan = Optimized(sql);
    ASSERT_NE(plan.root, nullptr);
    bool found = false;
    for (LogicalNodePtr node = plan.root; node != nullptr;) {
      if (const auto* group = std::get_if<GroupAggregateNode>(node.get())) {
        EXPECT_EQ(group->keys.size(), 2U) << sql << "\n" << Explain(plan);
        found = true;
        break;
      }
      const std::vector<LogicalNodePtr> inputs = InputsOf(*node);
      node = inputs.empty() ? nullptr : inputs[0];
    }
    EXPECT_TRUE(found) << sql << "\n" << Explain(plan);
  }
}

TEST(OptimizerTest, KeepsKeysThatOtherKeysDoNotDetermine) {
  // Over a DOUBLE key (-0.0 and 0.0 are one group; a function of them may differ); over a column
  // that is not a key; plain columns only; an expression of a column that is not a key.
  for (const auto& [sql, keys] :
       {std::pair{"SELECT d, d + 1, COUNT(*) FROM t GROUP BY d, d + 1", 2U},
        std::pair{"SELECT i32 + i16, COUNT(*) FROM t GROUP BY i32, i32 + i16", 2U},
        std::pair{"SELECT i32, i16, COUNT(*) FROM t GROUP BY i32, i16", 2U},
        std::pair{"SELECT i32 + 1, COUNT(*) FROM t GROUP BY i32 + 1", 1U}}) {
    const LogicalPlan plan = Optimized(sql);
    ASSERT_NE(plan.root, nullptr);
    const auto& project = std::get<ProjectNode>(*plan.root);
    const auto* group = std::get_if<GroupAggregateNode>(project.input.get());
    ASSERT_NE(group, nullptr) << sql << "\n" << Explain(plan);
    EXPECT_EQ(group->keys.size(), keys) << sql << "\n" << Explain(plan);
  }
}

// The plan with every column reference that has an id at position f(id, position): Project
// constants and the operand-local columns of a PredicateExpr (no ids) stay as they are.
struct MapReferences {
  const std::function<int(ColumnId, int)>& f;

  [[nodiscard]] LogicalNodePtr Map(const LogicalNodePtr& node) const {
    return std::visit(*this, *node);
  }
  void Column(BoundColumn& column) const {
    if (column.id != kNoColumnId) {
      column.index = f(column.id, column.index);
    }
  }
  void Column(std::optional<BoundColumn>& column) const {
    if (column.has_value()) {
      Column(*column);
    }
  }
  [[nodiscard]] ExprPtr Expression(const ExprPtr& expr) const {
    return MapColumns(expr, [this](ColumnExpr column) {
      if (column.id != kNoColumnId) {
        column.index = f(column.id, column.index);
      }
      return column;
    });
  }
  template <class Node>
  [[nodiscard]] LogicalNodePtr Over(Node node) const {
    node.input = Map(node.input);
    return std::make_shared<const LogicalNode>(std::move(node));
  }

  LogicalNodePtr operator()(const ScanNode& node) const {
    return std::make_shared<const LogicalNode>(node);
  }
  LogicalNodePtr operator()(FilterNode node) const {
    for (Predicate& p : node.predicates) {
      Column(p.column);
      Column(p.other);
    }
    return Over(std::move(node));
  }
  LogicalNodePtr operator()(WindowNode node) const {
    for (WindowCall& call : node.calls) {
      for (BoundColumn& arg : call.arguments) {
        arg.index = -1;
      }
      for (BoundColumn& key : call.partition_by) {
        key.index = -1;
      }
      for (SortKey& key : call.order_by) {
        key.column.index = -1;
      }
    }
    return Over(std::move(node));
  }
  LogicalNodePtr operator()(ComputeNode node) const {
    for (ExprPtr& expr : node.exprs) {
      expr = Expression(expr);
    }
    return Over(std::move(node));
  }
  LogicalNodePtr operator()(ProjectNode node) const {
    for (BoundColumn& column : node.columns) {
      Column(column);
    }
    return Over(std::move(node));
  }
  LogicalNodePtr operator()(AggregateNode node) const {
    for (AggregateCall& call : node.aggregates) {
      Column(call.arg);
    }
    return Over(std::move(node));
  }
  LogicalNodePtr operator()(GroupAggregateNode node) const {
    for (BoundColumn& key : node.keys) {
      Column(key);
    }
    for (AggregateCall& call : node.aggregates) {
      Column(call.arg);
    }
    return Over(std::move(node));
  }
  LogicalNodePtr operator()(SortNode node) const {
    for (SortKey& key : node.keys) {
      Column(key.column);
    }
    return Over(std::move(node));
  }
  LogicalNodePtr operator()(LimitNode node) const { return Over(std::move(node)); }
  LogicalNodePtr operator()(const RowCountNode& node) const {
    return std::make_shared<const LogicalNode>(node);
  }
  LogicalNodePtr operator()(JoinNode node) const {
    for (JoinKey& key : node.keys) {
      Column(key.left);
      Column(key.right);
    }
    for (ExprPtr& conjunct : node.residual) {
      conjunct = Expression(conjunct);
    }
    node.left = Map(node.left);
    node.right = Map(node.right);
    return std::make_shared<const LogicalNode>(std::move(node));
  }
  LogicalNodePtr operator()(DependentJoinNode node) const {
    if (node.membership.has_value()) {
      Column(node.membership->left);
      Column(node.membership->right);
    }
    node.left = Map(node.left);
    node.right = Map(node.right);
    return std::make_shared<const LogicalNode>(std::move(node));
  }
  LogicalNodePtr operator()(UnionAllNode node) const {
    for (std::vector<BoundColumn>& input : node.columns) {
      for (BoundColumn& column : input) {
        Column(column);
      }
    }
    for (LogicalNodePtr& input : node.inputs) {
      input = Map(input);
    }
    return std::make_shared<const LogicalNode>(std::move(node));
  }
  LogicalNodePtr operator()(SetOperationNode node) const {
    for (std::vector<BoundColumn>& input : node.columns) {
      for (BoundColumn& column : input) {
        Column(column);
      }
    }
    for (LogicalNodePtr& input : node.inputs) {
      input = Map(input);
    }
    return std::make_shared<const LogicalNode>(std::move(node));
  }
  LogicalNodePtr operator()(GroupingSetsNode node) const {
    for (BoundColumn& key : node.keys) {
      Column(key);
    }
    for (AggregateCall& call : node.aggregates) {
      Column(call.arg);
    }
    return Over(std::move(node));
  }
};

// The id and the position of every column reference that has an id, from the root down.
std::vector<std::pair<ColumnId, int>> References(const LogicalPlan& plan) {
  std::vector<std::pair<ColumnId, int>> out;
  const std::function<int(ColumnId, int)> record = [&out](ColumnId id, int index) {
    out.emplace_back(id, index);
    return index;
  };
  (void)MapReferences{.f = record}.Map(plan.root);
  return out;
}

// The rules find columns by their ids and never read a position (ADR 0022): with every position of
// the bound plan wrong, Optimize gives the same plan, positions included.
TEST(OptimizerTest, RulesReadColumnIdsNotPositions) {
  static const Catalog catalog = MakeCatalog();
  constexpr const char* kHavingAlias =
      "SELECT i16, CASE WHEN COUNT(*) > 1 THEN 'many' END AS size FROM t GROUP BY i16 "
      "HAVING size = 'many' OR size = 'few'";
  constexpr const char* kUnionWhere =
      "SELECT x, COUNT(*) FROM (SELECT i16 AS x, s FROM t UNION ALL SELECT i32, s FROM u) AS v "
      "WHERE s = 'a' GROUP BY x";
  std::vector<std::string> queries = {
      "SELECT COUNT(*) FROM t HAVING COUNT(*) > 1",
      "SELECT s, i16, s AS again FROM t WHERE dt > '2013-07-01' AND i16 < 5 LIMIT 3",
      "SELECT i16 + 1 FROM t WHERE i32 // 2 > 0",
      "SELECT i32 * 2 FROM t LIMIT 3",
      "SELECT i32, i32 - 1, i32 * 2, COUNT(*) FROM t GROUP BY i32, i32 - 1, i32 * 2",
      "SELECT i32 - 1, COUNT(*) AS c FROM t GROUP BY i32, i32 - 1 ORDER BY c DESC LIMIT 3",
      "SELECT s, strlen(s), SUM(i16) FROM t GROUP BY s, strlen(s) HAVING strlen(s) > 1",
      "SELECT i32, i16 + 1, COUNT(*) FROM t GROUP BY i32, i16, i16 + 1",
      "SELECT i32, i32 + 1, SUM(i32 + 1) FROM t GROUP BY i32, i32 + 1",
      "SELECT i32, i32 + 1, COUNT(*) FROM t GROUP BY i32, i32 + 1 LIMIT 1",
      "SELECT MAX(\"from\"), COUNT(*), SUM(d), MIN(d) FROM u",
      "SELECT i16, 42, 'x' AS c, i16 * 2 FROM t WHERE i16 > 0 OR i32 < 5 ORDER BY 4",
      "SELECT CASE WHEN i16 > 0 THEN s ELSE 'neg' END AS c FROM t ORDER BY c LIMIT 5",
      "SELECT SUM(i32) + 1, COUNT(*) FROM t HAVING SUM(i32) > 5 OR COUNT(*) < 2",
      kHavingAlias,
      kUnionWhere,
  };
  std::ranges::copy(UnionConditionQueries(), std::back_inserter(queries));
  for (const std::string& sql : queries) {
    auto bound = BindSql(sql, catalog);
    ASSERT_TRUE(bound.ok()) << sql << ": " << bound.status().ToString();
    const LogicalPlan expected = Optimized(*bound);
    for (const int position : {0, 999}) {
      const std::function<int(ColumnId, int)> scramble = [position](ColumnId, int) {
        return position;
      };
      const LogicalPlan scrambled{.root = MapReferences{.f = scramble}.Map(bound->root),
                                  .output = bound->output};
      if (position == 999) {  // no plan here has that many columns
        ASSERT_NE(References(scrambled), References(*bound)) << sql;
      }
      const LogicalPlan optimized = Optimized(scrambled);
      EXPECT_EQ(Explain(optimized), Explain(expected)) << sql;
      EXPECT_EQ(References(optimized), References(expected)) << sql;
      EXPECT_EQ(PositionMismatch(optimized), std::nullopt) << sql;
    }
  }
}

// ---- conditions into a union's branches (ADR 0036's X7a) ----

// A union of two blocks over t and u, each tagged with a constant, the first one's x cast to the
// union's INTEGER; and a condition on it.
std::string Tagged(std::string_view where) {
  return "SELECT x FROM (SELECT i16 AS x, 'a' AS tag FROM t UNION ALL SELECT i32 AS x, 'b' AS tag "
         "FROM u) AS v WHERE " +
         std::string(where);
}

// The conditions on a union go into its branches: a branch whose constants make one never true is
// gone, one they make always true is dropped there, and any other is a Filter on top of the
// branch, reading the branch's own column of the union's type. A union left one branch is a union
// of one input.
TEST(OptimizerTest, AConditionOnAUnionGoesIntoItsBranchesAndDropsTheOnesItRulesOut) {
  constexpr std::string_view kFirst =
      "Output: x:INTEGER\n"
      "Project x\n"
      "└─UnionAll inputs=1 columns=[x, tag]\n"
      "  └─Compute CAST(x AS INTEGER)\n"
      "    └─Project i16, 'a'\n"
      "      └─Scan table=t source=fake columns=[i16]\n";
  for (const std::string_view where : {"tag = 'a'", "tag IN ('a', 'c')", "tag < 'b'"}) {
    EXPECT_EQ(Explain(Optimized(Tagged(where))), kFirst) << where;
  }
  EXPECT_EQ(Explain(Optimized(Tagged("tag = 'a' AND x > 3"))),
            "Output: x:INTEGER\n"
            "Project x\n"
            "└─UnionAll inputs=1 columns=[x, tag]\n"
            "  └─Filter x > 3\n"
            "    └─Compute CAST(x AS INTEGER)\n"
            "      └─Project i16, 'a'\n"
            "        └─Scan table=t source=fake columns=[i16]\n");
  EXPECT_EQ(Explain(Optimized(Tagged("tag NOT IN ('a', 'c')"))),
            "Output: x:INTEGER\n"
            "Project x\n"
            "└─UnionAll inputs=1 columns=[x, tag]\n"
            "  └─Project i32, 'b'\n"
            "    └─Scan table=u source=fake columns=[i32]\n");
}

// Conditions the constants make always true are dropped from every branch, and the union keeps
// them all.
TEST(OptimizerTest, AConditionTheConstantsOfEveryBranchMeetIsDropped) {
  for (const std::string_view where : {"tag <> 'c'", "tag IN ('a', 'b')", "tag >= 'a'"}) {
    EXPECT_EQ(Explain(Optimized(Tagged(where))),
              "Output: x:INTEGER\n"
              "Project x\n"
              "└─UnionAll inputs=2 columns=[x, tag]\n"
              "  ├─Compute CAST(x AS INTEGER)\n"
              "  │ └─Project i16, 'a'\n"
              "  │   └─Scan table=t source=fake columns=[i16]\n"
              "  └─Project i32, 'b'\n"
              "    └─Scan table=u source=fake columns=[i32]\n")
        << where;
  }
}

// A union none of whose branches is left becomes FALSE over a union of its first branch: above the
// union, which ends every part pipeline, it reads nothing.
TEST(OptimizerTest, AUnionWhoseEveryBranchIsRuledOutKeepsItsFirstUnderFalse) {
  for (const std::string_view where : {"tag = 'c'", "x > 3 AND tag > 'b'"}) {
    EXPECT_EQ(Explain(Optimized(Tagged(where))),
              "Output: x:INTEGER\n"
              "Project x\n"
              "└─Filter FALSE\n"
              "  └─UnionAll inputs=1 columns=[x, tag]\n"
              "    └─Compute CAST(x AS INTEGER)\n"
              "      └─Project i16, 'a'\n"
              "        └─Scan table=t source=fake columns=[i16]\n")
        << where;
  }
}

// A condition the binder folded to FALSE already reads nothing above the union: it stays there.
TEST(OptimizerTest, AFalseConditionAboveAUnionStaysAsItIs) {
  EXPECT_EQ(Explain(Optimized(Tagged("x = 1.5"))),
            "Output: x:INTEGER\n"
            "Project x\n"
            "└─Filter FALSE\n"
            "  └─UnionAll inputs=2 columns=[x, tag]\n"
            "    ├─Compute CAST(x AS INTEGER)\n"
            "    │ └─Project i16, 'a'\n"
            "    │   └─Scan table=t source=fake columns=[i16]\n"
            "    └─Project i32, 'b'\n"
            "      └─Scan table=u source=fake columns=[i32]\n");
}

// A condition above a UNION stays above its set operation (divergence D27's extension, ADR 0039),
// even one that its inputs' constants decide, until PF15 moves it into every input.
TEST(OptimizerTest, AConditionAboveAUnionStaysAboveItsSetOperation) {
  const std::string sql =
      "SELECT x FROM (SELECT i16 AS x, 'a' AS tag FROM t UNION SELECT i32 AS x, 'b' AS tag FROM u) "
      "AS v WHERE tag = 'a'";
  const std::string explain = Explain(Optimized(sql));
  EXPECT_TRUE(explain.contains("Filter tag = 'a'\n  └─SetOperation inputs=2")) << explain;
  EXPECT_TRUE(explain.contains("Scan table=u")) << "no input ruled out\n" << explain;
}

// A branch's constant is read through the binder's widening cast below the union, and compared in
// the union's type: an integer as a BIGINT or a DECIMAL, a DECIMAL at a larger scale.
TEST(OptimizerTest, UnionBranchesDecideThroughTheirWideningCasts) {
  constexpr std::string_view kWide =
      "SELECT x FROM (SELECT 1 AS x FROM t UNION ALL SELECT 3000000000 AS x FROM u) AS v WHERE ";
  EXPECT_EQ(Explain(Optimized(std::string(kWide) + "x = 1")),
            "Output: x:BIGINT\n"
            "Project x\n"
            "└─UnionAll inputs=1 columns=[x]\n"
            "  └─Compute CAST(x AS BIGINT)\n"
            "    └─Project 1\n"
            "      └─Scan table=t source=fake columns=[]\n");
  EXPECT_EQ(Explain(Optimized(std::string(kWide) + "x = 3000000000")),
            "Output: x:BIGINT\n"
            "Project x\n"
            "└─UnionAll inputs=1 columns=[x]\n"
            "  └─Project 3000000000\n"
            "    └─Scan table=u source=fake columns=[]\n");
  EXPECT_EQ(Explain(Optimized("SELECT x FROM (SELECT 1 AS x FROM t UNION ALL SELECT 1.50 AS x "
                              "FROM u) AS v WHERE x = 1")),
            "Output: x:DECIMAL(12,2)\n"
            "Project x\n"
            "└─UnionAll inputs=1 columns=[x]\n"
            "  └─Compute CAST(x AS DECIMAL(12,2))\n"
            "    └─Project 1\n"
            "      └─Scan table=t source=fake columns=[]\n");
  EXPECT_EQ(Explain(Optimized("SELECT x FROM (SELECT 1.5 AS x FROM t UNION ALL SELECT 2.25 AS x "
                              "FROM u) AS v WHERE x < 2")),
            "Output: x:DECIMAL(3,2)\n"
            "Project x\n"
            "└─UnionAll inputs=1 columns=[x]\n"
            "  └─Compute CAST(x AS DECIMAL(3,2))\n"
            "    └─Project 1.5\n"
            "      └─Scan table=t source=fake columns=[]\n");
}

// A comparison of two columns that are both constants in a branch is decided there, an INTEGER
// with a DECIMAL by value.
TEST(OptimizerTest, UnionBranchesCompareTwoConstantColumns) {
  EXPECT_EQ(Explain(Optimized("SELECT x FROM (SELECT 1 AS x, 1.5 AS y FROM t UNION ALL SELECT 2 AS "
                              "x, 1.5 AS y FROM u) AS v WHERE x < y")),
            "Output: x:INTEGER\n"
            "Project x\n"
            "└─UnionAll inputs=1 columns=[x, y]\n"
            "  └─Project 1, 1.5\n"
            "    └─Scan table=t source=fake columns=[]\n");
}

// What a branch's constants cannot decide exactly goes on top of the branch: a column that is not
// a constant there, LIKE (exec's matcher decides it), a DOUBLE constant on a DECIMAL column.
TEST(OptimizerTest, UnionBranchesPushWhatTheirConstantsCannotDecide) {
  EXPECT_EQ(Explain(Optimized(Tagged("x > 3"))),
            "Output: x:INTEGER\n"
            "Project x\n"
            "└─UnionAll inputs=2 columns=[x, tag]\n"
            "  ├─Filter x > 3\n"
            "  │ └─Compute CAST(x AS INTEGER)\n"
            "  │   └─Project i16, 'a'\n"
            "  │     └─Scan table=t source=fake columns=[i16]\n"
            "  └─Filter x > 3\n"
            "    └─Project i32, 'b'\n"
            "      └─Scan table=u source=fake columns=[i32]\n");
  EXPECT_EQ(Explain(Optimized(Tagged("tag LIKE 'a%'"))),
            "Output: x:INTEGER\n"
            "Project x\n"
            "└─UnionAll inputs=2 columns=[x, tag]\n"
            "  ├─Filter tag LIKE 'a%'\n"
            "  │ └─Compute CAST(x AS INTEGER)\n"
            "  │   └─Project i16, 'a'\n"
            "  │     └─Scan table=t source=fake columns=[i16]\n"
            "  └─Filter tag LIKE 'a%'\n"
            "    └─Project i32, 'b'\n"
            "      └─Scan table=u source=fake columns=[i32]\n");
  EXPECT_EQ(Explain(Optimized("SELECT x FROM (SELECT i16 AS x, i32 AS y FROM t UNION ALL SELECT "
                              "i32 AS x, i16 AS y FROM u) AS v WHERE x > y")),
            "Output: x:INTEGER\n"
            "Project x\n"
            "└─UnionAll inputs=2 columns=[x, y]\n"
            "  ├─Filter x > y\n"
            "  │ └─Compute CAST(x AS INTEGER)\n"
            "  │   └─Project i16, i32\n"
            "  │     └─Scan table=t source=fake columns=[i16, i32]\n"
            "  └─Filter x > y\n"
            "    └─Compute CAST(y AS INTEGER)\n"
            "      └─Project i32, i16\n"
            "        └─Scan table=u source=fake columns=[i16, i32]\n");
  EXPECT_EQ(Explain(Optimized("SELECT p FROM (SELECT 1.5 AS p FROM t UNION ALL SELECT 2.5 AS p "
                              "FROM u) AS v WHERE p = 1.5e0")),
            "Output: p:DECIMAL(2,1)\n"
            "Project p\n"
            "└─UnionAll inputs=2 columns=[p]\n"
            "  ├─Filter CAST(p AS DOUBLE) = 1.5\n"
            "  │ └─Project 1.5\n"
            "  │   └─Scan table=t source=fake columns=[]\n"
            "  └─Filter CAST(p AS DOUBLE) = 1.5\n"
            "    └─Project 2.5\n"
            "      └─Scan table=u source=fake columns=[]\n");
}

// Each reference of a CTE is bound on its own, so each keeps the branch its own conditions leave.
TEST(OptimizerTest, EachReferenceOfAUnionCteKeepsTheBranchItsConditionsLeave) {
  EXPECT_EQ(Explain(Optimized("WITH v AS (SELECT i16 AS x, 'a' AS tag FROM t UNION ALL SELECT i16 "
                              "AS x, 'b' AS tag FROM u) SELECT COUNT(*) FROM v AS p, v AS q WHERE "
                              "p.x = q.x AND p.tag = 'a' AND q.tag = 'b'")),
            "Output: count_star():BIGINT\n"
            "Aggregate COUNT(*)\n"
            "└─Join INNER build=right keys=[p.x = q.x]\n"
            "  ├─UnionAll inputs=1 columns=[x, tag]\n"
            "  │ └─Project i16, 'a'\n"
            "  │   └─Scan table=t source=fake columns=[i16]\n"
            "  └─UnionAll inputs=1 columns=[x, tag]\n"
            "    └─Project i16, 'b'\n"
            "      └─Scan table=u source=fake columns=[i16]\n");
}

// ---- joins (hand-built plans: kinds and shapes no query makes) ----

LogicalNodePtr Node(LogicalNode node) {
  return std::make_shared<const LogicalNode>(std::move(node));
}

// A Scan of fields 0-3 of AllTypesSchema (i16, i32, i64, u16) as columns first .. first + 3.
LogicalNodePtr FourFieldsRows(std::uint32_t first, int64_t rows) {
  return Node(ScanNode{
      .table = std::make_shared<testing::FakeTable>(testing::AllTypesSchema(), rows),
      .table_name = "t" + std::to_string(first),
      .fields = {0, 1, 2, 3},
      .ids = {ColumnId{first}, ColumnId{first + 1}, ColumnId{first + 2}, ColumnId{first + 3}},
      .span = {}});
}

LogicalNodePtr FourFields(std::uint32_t first) {
  return Node(ScanNode{
      .table = std::make_shared<testing::FakeTable>(testing::AllTypesSchema(), 10),
      .table_name = "t" + std::to_string(first),
      .fields = {0, 1, 2, 3},
      .ids = {ColumnId{first}, ColumnId{first + 1}, ColumnId{first + 2}, ColumnId{first + 3}},
      .span = {}});
}

// Field `field` of FourFields(first).
BoundColumn FieldOf(std::uint32_t first, int field) {
  const std::vector<std::pair<std::string, LogicalType>> fields = {
      {"i16", LogicalType::kSmallInt},
      {"i32", LogicalType::kInteger},
      {"i64", LogicalType::kBigInt},
      {"u16", LogicalType::kUSmallInt}};
  const auto& [name, type] = fields.at(static_cast<std::size_t>(field));
  return BoundColumn{.index = 0,
                     .id = ColumnId{first + static_cast<std::uint32_t>(field)},
                     .name = name,
                     .type = type,
                     .qualifier = "t" + std::to_string(first)};
}

ExprPtr Ref(const BoundColumn& column) {
  return std::make_shared<const Expr>(Expr{.node = ColumnExpr{.index = 0, .id = column.id},
                                           .type = column.type,
                                           .name = column.qualifier + "." + column.name});
}

// a < b over two INTEGER columns, as a BOOLEAN residual.
ExprPtr Less(const BoundColumn& a, const BoundColumn& b) {
  return std::make_shared<const Expr>(Expr{
      .node =
          PredicateExpr{.predicate = Predicate{.kind = Predicate::Kind::kCompareColumns,
                                               .column = BoundColumn{.index = 0, .type = a.type},
                                               .other = BoundColumn{.index = 1, .type = b.type},
                                               .op = CompareOp::kLt},
                        .operands = {Ref(a), Ref(b)}},
      .type = LogicalType::kBoolean,
      .name = "(" + a.qualifier + "." + a.name + " < " + b.qualifier + "." + b.name + ")"});
}

LogicalPlan PlanOver(LogicalNodePtr root) {
  std::vector<OutputColumn> output;
  for (const ColumnId id : OutputIds(*root)) {
    output.push_back(OutputColumn{.name = "c", .type = LogicalType::kBigInt, .id = id});
  }
  return LogicalPlan{.root = std::move(root), .output = std::move(output)};
}

TraceNode SnapshotOf(const LogicalNodePtr& root, bool full = false) {
  testing::TraceRecorder sink;
  PlannerTrace trace(sink, {.plans = TracePlans::kAll, .full = full});
  trace.Start();
  const auto id = trace.CandidateSnapshot("test", root);
  trace.Finish(true);
  for (const auto& event : sink.events) {
    if (event.node && event.node_id == id) {
      return *event.node;
    }
  }
  ADD_FAILURE() << "missing snapshot";
  return {};
}

TEST(OptimizerTest, PrivateSnapshotsGainAnAddressAfterPruningUnsupportedFields) {
  // The unpruned catalog entry for t includes an unsupported LIST column.
  const auto catalog = MakeCatalog();
  constexpr auto kSql = "SELECT i16 FROM t";
  const auto bound = BindSql(kSql, catalog);
  const auto optimized = testing::PlanSql(kSql, catalog);
  ASSERT_TRUE(bound.ok()) << bound.status();
  ASSERT_TRUE(optimized.ok()) << optimized.status();
  EXPECT_TRUE(SnapshotOf(bound->root, true).stable_id.empty());
  EXPECT_FALSE(SnapshotOf(optimized->root, true).stable_id.empty());
  EXPECT_TRUE(SnapshotOf(optimized->root, false).stable_id.empty());
}

TEST(OptimizerTest, PrivateSnapshotsDistinguishOuterBindingsOfSharedNodes) {
  const auto plan = BindSql(
      "SELECT a.p FROM dec a WHERE EXISTS (SELECT 1 FROM dec b WHERE b.p=a.p)", MakeCatalog());
  ASSERT_TRUE(plan.ok()) << plan.status();
  const auto* join = std::get_if<DependentJoinNode>(&Nth(*plan, 1));
  ASSERT_NE(join, nullptr);
  auto changed = *join;
  changed.left = Node(LimitNode{.input = join->left, .limit = 2});
  const auto a = Node(*join);
  const auto b = Node(changed);
  const auto* right = join->right.get();
  const auto original = ComputeStableIds(a).at(right);
  const auto rebound = ComputeStableIds(b).at(right);
  ASSERT_NE(original, rebound);

  testing::TraceRecorder sink;
  PlannerTrace trace(sink, {.plans = TracePlans::kAll, .full = true});
  trace.Start();
  const auto detached = trace.CandidateSnapshot("test", join->right);
  const auto first = trace.CandidateSnapshot("test", a);
  const auto second = trace.CandidateSnapshot("test", b);
  const auto recorded = sink.events.size();
  EXPECT_EQ(trace.CandidateSnapshot("test", b), second);
  EXPECT_EQ(trace.CandidateSnapshot("test", a), first);
  EXPECT_EQ(sink.events.size(), recorded);
  trace.Finish(true);
  const auto definition = [&](uint64_t id) -> TraceNode {
    for (const auto& event : sink.events) {
      if (event.node && event.node_id == id) {
        return *event.node;
      }
    }
    ADD_FAILURE() << "missing child " << id;
    return {};
  };
  EXPECT_TRUE(definition(detached).stable_id.empty());
  const auto before = definition(first).inputs;
  const auto after = definition(second).inputs;
  ASSERT_EQ(before.size(), 2U);
  ASSERT_EQ(after.size(), 2U);
  EXPECT_NE(before[1], after[1]);
  EXPECT_EQ(definition(before[1]).stable_id, original);
  EXPECT_EQ(definition(after[1]).stable_id, rebound);
}

TEST(OptimizerTest, SnapshotsNameOnlyTheScannedFieldsAndOnlyInFullDetail) {
  // An unsupported STRUCT can contain private field names in its Arrow type.
  auto schema = arrow::schema(
      {arrow::field("unused", arrow::int16()),
       arrow::field("nested", arrow::struct_({arrow::field("private", arrow::int32())})),
       arrow::field("price", arrow::decimal128(15, 2))});
  const auto scan = Node(ScanNode{.table = std::make_shared<testing::FakeTable>(schema, 10),
                                  .table_name = "sales",
                                  .fields = {2, 1},
                                  .ids = {ColumnId{3}, ColumnId{2}}});
  for (const bool full : {false, true}) {
    const TraceNode snapshot = SnapshotOf(scan, full);
    EXPECT_EQ(snapshot.columns, OutputIds(*scan));
    EXPECT_EQ(snapshot.relation, full ? "sales" : "");
    ASSERT_EQ(snapshot.definitions.size(), 2U);
    EXPECT_EQ(snapshot.definitions[0].id, ColumnId{3});
    EXPECT_EQ(snapshot.definitions[0].type, "DECIMAL(15,2)");
    EXPECT_EQ(snapshot.definitions[0].name, full ? "price" : "");
    EXPECT_TRUE(snapshot.definitions[0].sources.empty());
    EXPECT_EQ(snapshot.definitions[1].type, "UNSUPPORTED");
    EXPECT_EQ(snapshot.definitions[1].name, full ? "nested" : "");
  }
}

TEST(OptimizerTest, SnapshotDefinitionsDistinguishForwardedComputedAndConstantColumns) {
  const auto expr = Less(FieldOf(1, 1), FieldOf(1, 1));
  const auto compute =
      Node(ComputeNode{.input = FourFields(1), .exprs = {expr}, .ids = {ColumnId{5}}});
  for (const bool full : {false, true}) {
    const TraceNode snapshot = SnapshotOf(compute, full);
    EXPECT_EQ(snapshot.columns.size(), 5U);
    ASSERT_EQ(snapshot.definitions.size(), 1U);
    EXPECT_EQ(snapshot.definitions[0].id, ColumnId{5});
    EXPECT_EQ(snapshot.definitions[0].type, "BOOLEAN");
    EXPECT_EQ(snapshot.definitions[0].name, full ? expr->name : "");
    EXPECT_EQ(snapshot.definitions[0].sources, std::vector{ColumnId{2}});
  }
  const TraceNode project = SnapshotOf(
      Node(ProjectNode{.input = compute,
                       .columns = {FieldOf(1, 2), FieldOf(1, 1), BoundColumn{.index = -1}},
                       .constants = {std::nullopt, std::nullopt, Constant{}},
                       .ids = {ColumnId{3}, ColumnId{6}, ColumnId{7}}}));
  EXPECT_EQ(project.columns.size(), 3U);
  ASSERT_EQ(project.definitions.size(), 2U);
  EXPECT_EQ(project.definitions[0].id, ColumnId{6});
  EXPECT_EQ(project.definitions[0].sources, std::vector{ColumnId{2}});
  EXPECT_EQ(project.definitions[1].id, ColumnId{7});
  EXPECT_TRUE(project.definitions[1].sources.empty());
}

TEST(OptimizerTest, SnapshotSourcesAreDirectInputsAcrossGroupsWindowsAndSetBranches) {
  const auto group = SnapshotOf(
      Node(GroupingSetsNode{
          .input = FourFields(1),
          .keys = {FieldOf(1, 1)},
          .key_ids = {ColumnId{5}},
          .sets = {{0}, {}},
          .aggregates = {{.kind = AggKind::kMin, .arg = FieldOf(1, 2), .id = ColumnId{6}},
                         {.id = ColumnId{7}}},
          .grouping = {{.args = {0}, .id = ColumnId{8}}}}),
      true);
  ASSERT_EQ(group.definitions.size(), 4U);
  EXPECT_EQ(group.definitions[0].sources, std::vector{ColumnId{2}});
  EXPECT_EQ(group.definitions[1].sources, std::vector{ColumnId{3}});
  EXPECT_EQ(group.definitions[1].name, "MIN(i64)");
  EXPECT_TRUE(group.definitions[2].sources.empty());
  EXPECT_EQ(group.definitions[3].sources, std::vector{ColumnId{2}});

  const auto window = SnapshotOf(Node(WindowNode{.input = FourFields(1),
                                                 .calls = {{.aggregate = AggKind::kMin,
                                                            .arguments = {FieldOf(1, 2)},
                                                            .partition_by = {FieldOf(1, 1)},
                                                            .order_by = {{.column = FieldOf(1, 0)}},
                                                            .id = ColumnId{5}}}}));
  ASSERT_EQ(window.definitions.size(), 1U);
  EXPECT_EQ(window.definitions[0].sources, (std::vector{ColumnId{3}, ColumnId{2}, ColumnId{1}}));

  const auto branches = SnapshotOf(Node(UnionAllNode{.inputs = {FourFields(11), FourFields(1)},
                                                     .columns = {{FieldOf(11, 0)}, {FieldOf(1, 0)}},
                                                     .ids = {ColumnId{21}}}));
  ASSERT_EQ(branches.definitions.size(), 1U);
  EXPECT_EQ(branches.definitions[0].sources, (std::vector{ColumnId{11}, ColumnId{1}}));
}

TEST(OptimizerTest, SnapshotsKeepPruningDemandSeparateFromOutputsAndRejectStaleIds) {
  FilterNode filter{.input = FourFields(1)};
  EXPECT_FALSE(SnapshotOf(Node(filter)).needed_above.has_value());
  filter.needed_above.emplace();
  const auto known = SnapshotOf(Node(filter));
  EXPECT_EQ(known.needed_above, std::optional{std::vector<ColumnId>{}});
  EXPECT_EQ(known.columns.size(), 4U);
  EXPECT_TRUE(known.definitions.empty());
  filter.needed_above = std::vector{ColumnId{1}, ColumnId{11}};
  EXPECT_FALSE(SnapshotOf(Node(filter)).needed_above.has_value());

  JoinNode join{.kind = JoinKind::kMark,
                .left = FourFields(1),
                .right = FourFields(11),
                .keys = {{.left = FieldOf(1, 1), .right = FieldOf(11, 1)}},
                .residual = {Less(FieldOf(1, 2), FieldOf(11, 2))},
                .mark = ColumnId{21}};
  EXPECT_FALSE(SnapshotOf(Node(join)).needed_above.has_value());
  join.needed_above = {ColumnId{21}};
  const auto snapshot = SnapshotOf(Node(join));
  EXPECT_EQ(snapshot.columns.size(), 5U);
  EXPECT_EQ(snapshot.needed_above, std::optional{join.needed_above});
  ASSERT_EQ(snapshot.definitions.size(), 1U);
  EXPECT_EQ(snapshot.definitions[0].id, join.mark);
  EXPECT_EQ(snapshot.definitions[0].sources,
            (std::vector{ColumnId{2}, ColumnId{12}, ColumnId{3}, ColumnId{13}}));
  join.needed_above.push_back(ColumnId{12});  // key from the right, absent from mark join outputs
  EXPECT_FALSE(SnapshotOf(Node(join)).needed_above.has_value());
}

TEST(OptimizerTest, MembershipEliminationPreservesJoinPreconditions) {
  enum class Variation : std::uint8_t {
    kBuildRight,
    kFirstBuildRight,
    kBareFirst,
    kBareSecond,
    kNullAwareSecond,
    kMultipleWrapperKeys,
    kCheckedBuild,
    kCheckedWrapper,
    kRangedWrapper,
    kFilteredWitness,
    kSameSideResidual,
    kConstantOperand,
    kDistinctResidual,
    kConstantProjection,
  };
  const auto event_scan = FourFieldsRows(11, 100'000);
  const auto table = std::get<ScanNode>(*event_scan).table;
  const auto self_join = [&](std::uint32_t first, std::uint32_t second, Variation v) {
    auto left = std::get<ScanNode>(*FourFields(first));
    auto right = std::get<ScanNode>(*FourFields(second));
    left.table = table;
    right.table = table;
    auto residual = *Less(FieldOf(first, 0), FieldOf(second, 0));
    auto& comparison = std::get<PredicateExpr>(residual.node);
    comparison.predicate.op = CompareOp::kNe;
    if (v == Variation::kSameSideResidual) {
      comparison.operands[1] = Ref(FieldOf(first, 0));
    }
    if (v == Variation::kConstantOperand) {
      comparison.operands[1] = std::make_shared<const Expr>(Expr{
          .node =
              ConstantExpr{.value = Constant{.type = LogicalType::kSmallInt, .value = Int128{1}}},
          .type = LogicalType::kSmallInt});
    }
    if (v == Variation::kDistinctResidual) {
      comparison.predicate.kind = Predicate::Kind::kIsDistinct;
    }
    return Node(JoinNode{.left = Node(std::move(left)),
                         .right = Node(std::move(right)),
                         .keys = {{.left = FieldOf(first, 1), .right = FieldOf(second, 1)}},
                         .residual = {std::make_shared<const Expr>(std::move(residual))},
                         .verify_dimension_business_field =
                             v == Variation::kCheckedBuild ? std::optional(1) : std::nullopt});
  };
  constexpr auto kLeft = BuildSide::kLeft;
  constexpr auto kRight = BuildSide::kRight;
  for (const auto v :
       {Variation::kBuildRight, Variation::kFirstBuildRight, Variation::kBareFirst,
        Variation::kBareSecond, Variation::kNullAwareSecond, Variation::kMultipleWrapperKeys,
        Variation::kCheckedBuild, Variation::kCheckedWrapper, Variation::kRangedWrapper,
        Variation::kFilteredWitness, Variation::kSameSideResidual, Variation::kConstantOperand,
        Variation::kDistinctResidual, Variation::kConstantProjection}) {
    SCOPED_TRACE(static_cast<int>(v));
    JoinNode first{.kind = JoinKind::kSemi,
                   .left = FourFieldsRows(1, 1),
                   .right = self_join(11, 21, Variation::kBuildRight),
                   .keys = {{.left = FieldOf(1, 1), .right = FieldOf(11, 1)}},
                   .build = v == Variation::kFirstBuildRight ? kRight : kLeft};
    if (v == Variation::kBareFirst) {
      first.right = event_scan;
    }
    const auto witness = FourFieldsRows(31, 1'000);
    auto build_input = witness;
    if (v == Variation::kFilteredWitness) {
      FilterNode filter{.input = witness};
      const Predicate not_null{.kind = Predicate::Kind::kIsNotNull, .column = FieldOf(31, 1)};
      filter.predicates.push_back(not_null);
      build_input = Node(std::move(filter));
    }
    JoinNode wrapper{.left = build_input,
                     .right = self_join(41, 51, v),
                     .keys = {{.left = FieldOf(31, 1), .right = FieldOf(41, 1)}},
                     .build = kLeft};
    if (v == Variation::kBuildRight) {
      std::swap(wrapper.left, wrapper.right);
      std::swap(wrapper.keys.front().left, wrapper.keys.front().right);
      wrapper.build = kRight;
    }
    if (v == Variation::kCheckedWrapper) {
      wrapper.verify_dimension_business_field = 1;
    }
    if (v == Variation::kMultipleWrapperKeys) {
      wrapper.keys.push_back({.left = FieldOf(31, 2), .right = FieldOf(41, 2)});
    }
    if (v == Variation::kRangedWrapper) {
      wrapper.residual.push_back(Less(FieldOf(31, 1), FieldOf(41, 1)));
    }
    JoinNode second{
        .kind = v == Variation::kNullAwareSecond ? JoinKind::kNullAwareAnti : JoinKind::kSemi,
        .left = Node(std::move(first)),
        .right = v == Variation::kBareSecond ? witness : Node(std::move(wrapper)),
        .keys = {{.left = FieldOf(1, 1), .right = FieldOf(31, 1)}},
        .build = v == Variation::kNullAwareSecond ? kRight : kLeft};
    if (v == Variation::kConstantProjection) {
      const ColumnId constant_id{61};
      second.right = Node(
          ProjectNode{.input = second.right,
                      .columns = {{.index = -1, .id = kNoColumnId, .type = LogicalType::kInteger}},
                      .constants = {Constant{.type = LogicalType::kInteger, .value = Int128{1}}},
                      .ids = {constant_id}});
      second.keys.front().right.id = constant_id;
    }
    testing::TraceRecorder sink;
    PlannerTrace trace(sink);
    trace.Start();
    const auto plan = Optimized(PlanOver(Node(std::move(second))), {.trace = &trace});
    trace.Finish(true);
    if (v == Variation::kBareSecond) {
      EXPECT_NE(sink.Find("remove_self_membership", "inner_build_shape"), nullptr);
    }
    if (v == Variation::kBuildRight) {
      EXPECT_NE(sink.Find("remove_self_membership", "membership_proved"), nullptr);
    }
    const auto* result = testing::FirstJoin(plan);
    ASSERT_NE(result, nullptr);
    EXPECT_EQ(std::holds_alternative<ScanNode>(*result->right),
              v == Variation::kBuildRight || v == Variation::kBareSecond)
        << Explain(plan);
  }
}

TEST(OptimizerTest, PlacesScalarEqualityOnTheFirstBuild) {
  enum class InterveningJoin : std::uint8_t { kIndependent, kDependsOnDimension, kHasResidual };
  const auto fact_key = FieldOf(1, 0);
  const auto dimension_key = FieldOf(11, 0);
  const auto dimension_value = FieldOf(11, 1);
  const auto other_key = FieldOf(21, 0);
  const auto scalar_value = FieldOf(51, 1);
  for (const auto build_side : {BuildSide::kLeft, BuildSide::kRight}) {
    JoinNode dimension{.left = FourFields(1),
                       .right = FourFields(11),
                       .keys = {JoinKey{.left = fact_key, .right = dimension_key}}};
    dimension.build = build_side;
    if (build_side == BuildSide::kLeft) {
      std::swap(dimension.left, dimension.right);
      std::swap(dimension.keys.front().left, dimension.keys.front().right);
    }
    for (const auto intervening :
         {InterveningJoin::kIndependent, InterveningJoin::kDependsOnDimension,
          InterveningJoin::kHasResidual}) {
      const auto& intervening_key =
          intervening == InterveningJoin::kDependsOnDimension ? dimension_key : fact_key;
      std::vector<ExprPtr> residual;
      if (intervening == InterveningJoin::kHasResidual) {
        residual.push_back(Less(FieldOf(1, 1), FieldOf(21, 1)));
      }
      const auto joined =
          Node(JoinNode{.left = Node(dimension),
                        .right = FourFields(21),
                        .keys = {JoinKey{.left = intervening_key, .right = other_key}},
                        .residual = std::move(residual)});
      const auto scalar =
          Node(AggregateNode{.input = FourFields(31),
                             .aggregates = {AggregateCall{.kind = AggKind::kSingleValue,
                                                          .arg = FieldOf(31, 1),
                                                          .type = scalar_value.type,
                                                          .id = scalar_value.id}}});
      const auto filtered = Node(FilterNode{
          .input = Node(JoinNode{.kind = JoinKind::kOneRow, .left = joined, .right = scalar}),
          .predicates = {Predicate{
              .kind = Predicate::Kind::kCompareColumns,
              .column = build_side == BuildSide::kLeft ? scalar_value : dimension_value,
              .other = build_side == BuildSide::kLeft ? dimension_value : scalar_value}}});
      const auto input = PlanOver(Node(ProjectNode{.input = filtered,
                                                   .columns = {fact_key, other_key},
                                                   .ids = {ColumnId{41}, ColumnId{42}}}));
      testing::TraceRecorder sink;
      PlannerTrace trace(sink);
      trace.Start();
      const auto plan = Optimized(input, {.trace = &trace});
      trace.Finish(true);
      const std::string_view refusal =
          intervening == InterveningJoin::kHasResidual ? "unsafe_input" : "no_matching_build";
      EXPECT_NE(sink.Find("scalar_on_build", intervening == InterveningJoin::kIndependent
                                                 ? "preserve_scalar_check"
                                                 : refusal),
                nullptr);
      const auto* top = testing::FirstJoin(plan);
      ASSERT_NE(top, nullptr);
      EXPECT_EQ(PositionMismatch(plan), std::nullopt);
      EXPECT_EQ(OutputIds(*plan.root), OutputIds(*input.root));
      EXPECT_EQ(Explain(Optimized(plan)), Explain(plan));
      if (intervening != InterveningJoin::kIndependent) {
        EXPECT_EQ(top->kind, JoinKind::kOneRow) << Explain(plan);
        continue;
      }
      ASSERT_EQ(top->kind, JoinKind::kInner) << Explain(plan);
      EXPECT_EQ(top->build, build_side);
      const auto& build = build_side == BuildSide::kLeft ? top->left : top->right;
      const auto& probe = build_side == BuildSide::kLeft ? top->right : top->left;
      const auto* selection = std::get_if<FilterNode>(build.get());
      ASSERT_NE(selection, nullptr) << Explain(plan);
      const auto* one_row = std::get_if<JoinNode>(selection->input.get());
      ASSERT_NE(one_row, nullptr);
      EXPECT_EQ(one_row->kind, JoinKind::kOneRow);
      EXPECT_EQ(testing::ScannedTable(*one_row->left), "t11");
      EXPECT_EQ(testing::ScannedTable(*one_row->right), "t31");
      const auto* remaining = std::get_if<JoinNode>(probe.get());
      ASSERT_NE(remaining, nullptr);
      EXPECT_EQ(testing::ScannedTable(*remaining->left), "t1");
      EXPECT_EQ(testing::ScannedTable(*remaining->right), "t21");
    }
  }
}

// A Project of `columns` over a join of FourFields(1) and FourFields(11) on t1.i32 = t11.i32.
LogicalPlan ProjectOverJoin(JoinKind kind, const std::vector<BoundColumn>& columns,
                            std::vector<ExprPtr> residual = {}) {
  ProjectNode project{
      .input = Node(JoinNode{.kind = kind,
                             .left = FourFields(1),
                             .right = FourFields(11),
                             .keys = {JoinKey{.left = FieldOf(1, 1), .right = FieldOf(11, 1)}},
                             .residual = std::move(residual),
                             .build = BuildSide::kRight,
                             .span = {}}),
      .columns = columns,
      .constants = {},
      .ids = {},
      .span = {}};
  for (std::size_t i = 0; i < columns.size(); ++i) {
    project.ids.push_back(ColumnId{100 + static_cast<std::uint32_t>(i)});
  }
  return PlanOver(Node(std::move(project)));
}

// The first node of type T, depth first (left input before right).
template <class T>
const T* Find(const LogicalNodePtr& node) {
  if (node == nullptr) {
    return nullptr;
  }
  if (const auto* found = std::get_if<T>(node.get())) {
    return found;
  }
  for (const LogicalNodePtr& input : InputsOf(*node)) {
    if (const T* found = Find<T>(input)) {
      return found;
    }
  }
  return nullptr;
}

TEST(OptimizerTest, AggregateWindowRequiresIdenticalScanTables) {
  auto catalog = MakeCatalog();
  ASSERT_TRUE(catalog
                  .Register("other",
                            std::make_shared<testing::FakeTable>(catalog.Find("dec")->schema(), 10))
                  .ok());
  const auto bound = BindSql(
      "WITH d AS (SELECT i,b,SUM(p) AS v FROM dec GROUP BY i,b),"
      " e AS (SELECT i,b,SUM(p) AS v FROM other GROUP BY i,b)"
      " SELECT a.i,a.b,m.mean FROM e a JOIN (SELECT i,AVG(v) AS mean FROM d GROUP BY i) m"
      " ON a.i=m.i AND a.v < m.mean ORDER BY a.i,a.b",
      catalog);
  ASSERT_TRUE(bound.ok()) << bound.status();
  const auto rename = [](this const auto& self, const LogicalNodePtr& node) -> LogicalNodePtr {
    if (const auto* scan = std::get_if<ScanNode>(node.get()); scan && scan->table_name == "other") {
      auto copy = *scan;
      copy.table_name = "dec";
      return Node(std::move(copy));
    }
    auto inputs = InputsOf(*node);
    for (auto& input : inputs) {
      input = self(input);
    }
    return WithInputs(*node, std::move(inputs));
  };
  auto plan = *bound;
  plan.root = rename(plan.root);
  const auto optimized = Optimized(plan);
  EXPECT_EQ(Find<WindowNode>(optimized.root), nullptr) << Explain(optimized);
  EXPECT_NE(Find<JoinNode>(optimized.root), nullptr);
}

TEST(OptimizerTest, AggregateWindowFiltersNullKeysBeforeAveragingForOrdinaryEquality) {
  for (const bool null_equal : {false, true}) {
    const auto plan = Optimized(std::format(
        "WITH d AS (SELECT i,b,SUM(p) AS v FROM dec GROUP BY i,b)"
        " SELECT a.i,a.b,m.mean FROM d a JOIN (SELECT i,AVG(v) AS mean FROM d GROUP BY i) m"
        " ON a.i {} m.i AND a.v < m.mean ORDER BY a.i,a.b",
        null_equal ? "IS NOT DISTINCT FROM" : "="));
    const auto* window = Find<WindowNode>(plan.root);
    ASSERT_NE(window, nullptr) << Explain(plan);
    const auto* filter = std::get_if<FilterNode>(window->input.get());
    if (null_equal) {
      EXPECT_EQ(filter, nullptr) << Explain(plan);
    } else {
      ASSERT_NE(filter, nullptr) << Explain(plan);
      ASSERT_EQ(filter->predicates.size(), 1U);
      const auto& predicate = filter->predicates.front();
      EXPECT_EQ(predicate.kind, Predicate::Kind::kIsNotNull);
      EXPECT_EQ(predicate.column.value_or(BoundColumn{}).id,
                window->calls.front().partition_by.front().id);
    }
  }
}

TEST(OptimizerTest, AggregateWindowRewritesIndependentJoinsInOnePass) {
  auto catalog = MakeCatalog();
  ASSERT_TRUE(catalog
                  .Register("other",
                            std::make_shared<testing::FakeTable>(catalog.Find("dec")->schema(), 10))
                  .ok());
  const auto bound = BindSql(
      "WITH d AS (SELECT i,b,SUM(p) AS v FROM dec GROUP BY i,b),"
      " e AS (SELECT i,b,SUM(p) AS v FROM other GROUP BY i,b),"
      " x AS (SELECT a.i,a.b FROM d a JOIN (SELECT i,AVG(v) AS mean FROM d GROUP BY i) m"
      " ON a.i=m.i AND a.v < m.mean),"
      " y AS (SELECT a.i,a.b FROM e a JOIN (SELECT i,AVG(v) AS mean FROM e GROUP BY i) m"
      " ON a.i=m.i AND a.v < m.mean)"
      " SELECT x.i,x.b FROM x JOIN y ON x.i=y.i ORDER BY x.i,x.b",
      catalog);
  ASSERT_TRUE(bound.ok()) << bound.status();
  const auto plan = Optimized(*bound);
  const auto* join = Find<JoinNode>(plan.root);
  ASSERT_NE(join, nullptr) << Explain(plan);
  EXPECT_NE(Find<WindowNode>(join->left), nullptr) << Explain(plan);
  EXPECT_NE(Find<WindowNode>(join->right), nullptr) << Explain(plan);
  EXPECT_EQ(PositionMismatch(plan), std::nullopt);
  EXPECT_EQ(Explain(Optimized(plan)), Explain(plan));
}

TEST(OptimizerTest, AggregateWindowFindsTheSummaryOnEitherBuildSide) {
  const auto bound = BindSql(
      "WITH d AS (SELECT i,b,SUM(p) AS v FROM dec GROUP BY i,b)"
      " SELECT a.i,a.b,m.mean FROM d a JOIN (SELECT i,AVG(v) AS mean FROM d GROUP BY i) m"
      " ON a.i=m.i AND m.mean>a.v ORDER BY a.i,a.b",
      MakeCatalog());
  ASSERT_TRUE(bound.ok()) << bound.status();
  for (const auto build : {BuildSide::kLeft, BuildSide::kRight}) {
    const auto set_build = [&](this const auto& self,
                               const LogicalNodePtr& node) -> LogicalNodePtr {
      if (const auto* join = std::get_if<JoinNode>(node.get())) {
        auto copy = *join;
        copy.build = build;
        return Node(std::move(copy));
      }
      auto inputs = InputsOf(*node);
      for (auto& input : inputs) {
        input = self(input);
      }
      return WithInputs(*node, std::move(inputs));
    };
    auto plan = *bound;
    plan.root = set_build(plan.root);
    const auto optimized = Optimized(plan);
    EXPECT_NE(Find<WindowNode>(optimized.root), nullptr) << Explain(optimized);
    EXPECT_EQ(Find<JoinNode>(optimized.root), nullptr) << Explain(optimized);
    EXPECT_EQ(PositionMismatch(optimized), std::nullopt);
  }
  const auto without_residual = Optimized(
      "WITH d AS (SELECT i,b,SUM(p) AS v FROM dec GROUP BY i,b)"
      " SELECT a.i,a.b,m.mean FROM d a JOIN (SELECT i,AVG(v) AS mean FROM d GROUP BY i) m"
      " ON a.i=m.i ORDER BY a.i,a.b");
  EXPECT_NE(Find<WindowNode>(without_residual.root), nullptr) << Explain(without_residual);
}

TEST(OptimizerTest, AggregateWindowKeepsJoinsWithoutASafeWindowEquivalent) {
  auto catalog = MakeCatalog();
  const auto schema = catalog.Find("dec")->schema();
  ASSERT_TRUE(
      catalog.Register("unknown_rows", std::make_shared<testing::FakeTable>(schema, std::nullopt))
          .ok());
  ASSERT_TRUE(
      catalog
          .Register("large", std::make_shared<testing::FakeTable>(schema, int64_t{4'000'000'000}))
          .ok());
  const auto paired =
      arrow::schema({arrow::field("i", arrow::int32()), arrow::field("b", arrow::int32()),
                     arrow::field("p", arrow::decimal128(15, 2))});
  ASSERT_TRUE(catalog.Register("paired", std::make_shared<testing::FakeTable>(paired, 10)).ok());
  static constexpr std::string_view kDetail = "SELECT i,b,SUM(p) AS v FROM dec GROUP BY i,b";
  static constexpr std::string_view kSummary = "SELECT i,AVG(v) AS mean FROM d GROUP BY i";
  static constexpr std::string_view kOn = "a.i=m.i AND a.v<m.mean";
  struct Case {
    std::string_view detail = kDetail;
    std::string_view summary = kSummary;
    std::string_view on = kOn;
    std::string_view refusal;
  };
  for (const auto& test : std::vector<Case>{
           // The summary must be grouped by exactly the integer join key.
           {.summary = "SELECT i,b,AVG(v) AS mean FROM d GROUP BY i,b",
            .on = "a.i=m.i AND a.b=m.b AND a.v<m.mean"},
           {.detail = "SELECT r AS i,b,SUM(p) AS v FROM dec GROUP BY r,b"},
           {.summary = "SELECT i,AVG(v) AS mean,COUNT(*) AS n FROM d GROUP BY i"},
           {.summary = "SELECT i,AVG(v) AS mean,1 AS n FROM d GROUP BY i"},
           {.summary = "SELECT b AS i,AVG(v) AS mean FROM d GROUP BY b"},
           {.summary = "SELECT i,MIN(v) AS mean FROM d GROUP BY i"},
           {.summary = "SELECT i,AVG(b) AS mean FROM d GROUP BY i"},
           // Each participating detail row has one narrow, exact SUM.
           {.detail = "SELECT i,r AS b,SUM(p) AS v FROM dec GROUP BY i,r"},
           {.detail = "SELECT i,b,SUM(z) AS v FROM dec GROUP BY i,b"},
           {.detail = "SELECT i,b,SUM(f) AS v FROM dec GROUP BY i,b"},
           {.detail = "SELECT i,b,MAX(p) AS v FROM dec GROUP BY i,b",
            .refusal = "inexact_argument"},
           {.detail = "SELECT i,b,SUM(p) AS v,COUNT(*) AS n FROM dec GROUP BY i,b"},
           {.detail = "SELECT i,b,SUM(p) AS v FROM unknown_rows GROUP BY i,b",
            .refusal = "unknown_row_bound"},
           {.detail = "SELECT i,b,SUM(p) AS v FROM dec WHERE p<r GROUP BY i,b"},
           {.detail = "SELECT i,b+1 AS b,SUM(p) AS v FROM dec GROUP BY i,b+1"},
           {.detail = "SELECT i,b,SUM(p) AS v FROM paired GROUP BY i,b",
            .on = "a.b=m.i AND a.v<m.mean"},
           {.detail = "SELECT l.i,l.b,SUM(l.p) AS v FROM large l JOIN large r ON l.i=r.i "
                      "GROUP BY l.i,l.b"},
           {.detail = "SELECT l.i,l.b,SUM(l.p) AS v FROM dec l JOIN unknown_rows r ON l.i=r.i "
                      "GROUP BY l.i,l.b"},
           {.detail = "SELECT l.i,l.b,SUM(l.p) AS v FROM unknown_rows l JOIN dec r ON l.i=r.i "
                      "GROUP BY l.i,l.b"},
           {.detail = "SELECT l.i,l.b,SUM(l.p) AS v FROM dec l JOIN dec r ON l.i=r.i AND l.p<r.p "
                      "GROUP BY l.i,l.b"},
           {.detail = "SELECT l.i,l.b,SUM(l.p) AS v FROM dec l LEFT JOIN dec r ON l.i=r.i "
                      "GROUP BY l.i,l.b"},
           // Extra conjuncts and conversions in the residual stay on the join.
           {.on = "a.i=m.i AND a.v<m.mean AND a.b>m.mean", .refusal = "unsafe_residual"},
           {.on = "a.i=m.i AND a.v<m.i"},
           {.on = "a.i=m.i AND a.v IS DISTINCT FROM m.mean"},
           {.on = "a.i=m.i AND (a.v<m.mean OR a.b<m.mean)"},
           {.on = "a.i=m.i AND a.v<(CAST(m.mean AS SMALLINT)*1e0)"}}) {
    const auto query =
        std::format("WITH d AS ({}) SELECT a.*,m.* FROM d a JOIN ({}) m ON {} ORDER BY a.i,a.b",
                    test.detail, test.summary, test.on);
    SCOPED_TRACE(query);
    const auto bound = BindSql(query, catalog);
    ASSERT_TRUE(bound.ok()) << bound.status();
    const auto plan = Optimized(*bound);
    EXPECT_EQ(Find<WindowNode>(plan.root), nullptr) << Explain(plan);
    EXPECT_NE(Find<JoinNode>(plan.root), nullptr) << Explain(plan);
    if (!test.refusal.empty()) {
      testing::TraceRecorder sink;
      PlannerTrace trace(sink);
      trace.Start();
      const auto traced = Optimized(*bound, {.trace = &trace});
      trace.Finish(true);
      EXPECT_EQ(Explain(traced), Explain(plan));
      EXPECT_NE(sink.Find("window_proof", test.refusal), nullptr) << test.refusal;
    }
  }
}

TEST(OptimizerTest, ScalarSumWindowChecksEveryProductEndpointAndKeepsAMemoryRetry) {
  const auto schema =
      arrow::schema({arrow::field("region", arrow::int32()), arrow::field("units", arrow::int64()),
                     arrow::field("rate", arrow::decimal128(12, 2))});
  // The declared product is wide. In the last part even two negative
  // endpoints can produce a positive value one past INT64_MAX.
  constexpr int64_t kHalf = (std::numeric_limits<int64_t>::max() / 2) + 1;
  for (const auto& [last, fits] : std::vector<std::pair<std::optional<PartStats>, bool>>{
           {PartStats{.min = -kHalf + 1, .max = kHalf, .rows = 2}, true},
           {PartStats{.null_count = 2, .rows = 2}, true},
           {PartStats{.min = -kHalf, .max = 0, .rows = 2}, false},
           {std::nullopt, false}}) {
    auto table = std::make_shared<testing::FakeTable>(schema, 4);
    table->WithParts({2, 2})
        .WithStats(0, 1, {.min = -4, .max = 5, .rows = 2})
        .WithStats(0, 2, {.min = -2, .max = 1, .rows = 2})
        .WithStats(1, 2, {.min = -1, .max = 1, .rows = 2});
    if (last) {
      table->WithStats(1, 1, *last);
    }
    Catalog catalog;
    ASSERT_TRUE(catalog.Register("sales", table).ok());
    const auto bound = BindSql(
        "SELECT region, SUM(rate*units) FROM sales GROUP BY region "
        "HAVING SUM(rate*units) < (SELECT 0.75*SUM(rate*units) FROM sales)",
        catalog);
    ASSERT_TRUE(bound.ok()) << bound.status();
    testing::TraceRecorder sink;
    PlannerTrace trace(sink);
    trace.Start();
    LogicalPlan fallback;
    BindOptions options;
    options.trace = &trace;
    options.memory_limit = 1'000'000;
    const auto plan = Optimize(*bound, options, &fallback);
    trace.Finish(true);
    ASSERT_TRUE(plan.ok()) << plan.status();
    EXPECT_EQ(Find<JoinNode>(plan->root) == nullptr, fits) << Explain(*plan);
    EXPECT_EQ(Find<WindowNode>(plan->root) != nullptr, fits) << Explain(*plan);
    if (fits) {
      EXPECT_NE(sink.Find("aggregate_window", "scalar_sum"), nullptr);
      ASSERT_NE(fallback.root, nullptr);
      EXPECT_NE(Find<AggregateNode>(fallback.root), nullptr);
      EXPECT_EQ(Find<WindowNode>(fallback.root), nullptr);
      EXPECT_EQ(OutputIds(*plan->root), OutputIds(*fallback.root));
      EXPECT_EQ(Explain(Optimized(*plan)), Explain(*plan));
    } else {
      EXPECT_NE(sink.Find("window_proof", "wide_summand"), nullptr);
    }
  }
}

TEST(OptimizerTest, ScalarSumWindowAvoidsBufferingNearlyUniqueScanKeys) {
  constexpr int64_t kRows = 2'000'000;
  const auto schema =
      arrow::schema({arrow::field("k", arrow::int64()), arrow::field("category", arrow::int32()),
                     arrow::field("x", arrow::int32())});
  auto events = std::make_shared<testing::FakeTable>(schema, kRows);
  events->WithParts({kRows})
      .WithStats(0, 0, {.min = 1, .max = kRows, .rows = kRows})
      .WithStats(0, 1, {.min = 1, .max = 100, .rows = kRows});
  Catalog catalog;
  ASSERT_TRUE(catalog.Register("events", events).ok());
  ASSERT_TRUE(catalog.Register("labels", std::make_shared<testing::FakeTable>(schema, 100)).ok());
  const auto check = [&](std::string_view key, std::string_view term, std::string_view source,
                         std::string_view scale, bool reuse) {
    const auto sql = std::format(
        "SELECT {0},SUM({1}) FROM {2} GROUP BY {0} HAVING SUM({1}) > (SELECT SUM({1}){3} FROM {2})",
        key, term, source, scale);
    SCOPED_TRACE(sql);
    const auto bound = BindSql(sql, catalog);
    ASSERT_TRUE(bound.ok()) << bound.status();
    testing::TraceRecorder sink;
    PlannerTrace trace(sink);
    trace.Start();
    const auto plan = Optimized(*bound, {.trace = &trace});
    trace.Finish(true);
    EXPECT_EQ(Find<WindowNode>(plan.root) != nullptr, reuse) << Explain(plan);
    EXPECT_EQ(Find<AggregateNode>(plan.root) == nullptr, reuse) << Explain(plan);
    EXPECT_EQ(sink.Find("window_proof", "insufficient_reduction") == nullptr, reuse);
  };
  check("k", "x", "events", "", false);
  check("k", "x*2", "events WHERE category > 1", "*0.125", false);
  check("x", "k", "events", "", false);  // No range to establish a reduction.
  check("category", "x", "events", "", true);
  check("a.k", "a.x", "events a JOIN labels b ON a.category=b.category", "", true);
}

TEST(OptimizerTest, ScalarSumWindowRequiresTheSameExactArgumentAndRows) {
  constexpr std::string_view kOtherSide =
      "SELECT a.i,SUM(a.p) FROM dec a JOIN dec b ON a.i=b.b GROUP BY a.i "
      "HAVING SUM(a.p) > (SELECT SUM(y.p) FROM dec x JOIN dec y ON x.i=y.b)";
  constexpr auto kCases = std::to_array<std::string_view>(
      {"SELECT i,SUM(p) FROM dec GROUP BY i HAVING SUM(p) > (SELECT SUM(q) FROM dec)",
       "SELECT i,SUM(p) FROM dec GROUP BY i HAVING SUM(p) > (SELECT SUM(p) FROM dec WHERE i>2)",
       "SELECT i,SUM(f) FROM dec GROUP BY i HAVING SUM(f) > (SELECT SUM(f) FROM dec)",
       "SELECT i,SUM(z) FROM dec GROUP BY i HAVING SUM(z) > (SELECT SUM(z) FROM dec)",
       "SELECT i,SUM(p) FROM dec GROUP BY i HAVING SUM(p) > (SELECT MAX(p) FROM dec)",
       "SELECT i,SUM(p) FROM dec GROUP BY i HAVING SUM(p) > (SELECT ABS(SUM(p)) FROM dec)",
       "SELECT i,SUM(p) FROM dec GROUP BY i HAVING SUM(p) > (SELECT SUM(p) FROM dec) LIMIT 1",
       "SELECT i16,SUM(i32) FROM u GROUP BY i16 HAVING SUM(i32) > (SELECT SUM(i32) FROM u)",
       kOtherSide});
  for (const auto sql : kCases) {
    SCOPED_TRACE(sql);
    const auto plan = Optimized(sql);
    EXPECT_EQ(Find<WindowNode>(plan.root), nullptr) << Explain(plan);
    EXPECT_NE(Find<AggregateNode>(plan.root), nullptr) << Explain(plan);
  }
}

TEST(OptimizerTest, FiltersCompletedScalarSumAndCountBeforeProbingTheJoin) {
  auto catalog = MakeCatalog();
  auto events = std::make_shared<testing::FakeTable>(
      arrow::schema(
          {arrow::field("k", arrow::int32()), arrow::field("fee", arrow::decimal128(15, 2))}),
      100'000);
  ASSERT_TRUE(catalog.Register("events", std::move(events)).ok());
  for (const auto& [expression, kind] :
       {std::pair{"SUM(fee)", AggKind::kSum}, std::pair{"COUNT(*)", AggKind::kCountStar}}) {
    const auto bound =
        BindSql(std::format("SELECT i16 FROM t WHERE (SELECT {} FROM events WHERE k=t.i32) > {}",
                            expression, kind == AggKind::kSum ? "80.25" : "3"),
                catalog);
    ASSERT_TRUE(bound.ok()) << bound.status();
    const auto plan = Optimized(*bound);
    const auto* join = Find<JoinNode>(plan.root);
    ASSERT_NE(join, nullptr) << Explain(plan);
    ASSERT_EQ(join->kind, JoinKind::kInner);
    ASSERT_EQ(join->build, BuildSide::kLeft);
    const auto* filter = std::get_if<FilterNode>(join->right.get());
    ASSERT_NE(filter, nullptr) << Explain(plan);
    const auto* group = std::get_if<GroupAggregateNode>(filter->input.get());
    ASSERT_NE(group, nullptr);
    ASSERT_EQ(group->aggregates.size(), 1U);
    ASSERT_EQ(filter->predicates.size(), 1U);
    const auto& predicate = filter->predicates.front();
    const ColumnId aggregate_id = group->aggregates.front().id;
    EXPECT_EQ(group->aggregates.front().kind, kind);
    EXPECT_EQ(predicate.column.value_or(BoundColumn{}).id, aggregate_id);
    EXPECT_EQ(predicate.op, CompareOp::kGt);
    EXPECT_FALSE(std::ranges::contains(join->needed_above, aggregate_id));
    EXPECT_EQ(PositionMismatch(plan), std::nullopt);
    EXPECT_EQ(Explain(Optimized(plan)), Explain(plan));
  }
}

TEST(OptimizerTest, KeepsProbeBatchesForACheckedCastBeforeALimit) {
  auto catalog = MakeCatalog();
  ASSERT_TRUE(catalog
                  .Register("events", std::make_shared<testing::FakeTable>(
                                          testing::AllTypesSchema(), 100'000))
                  .ok());
  // The join can gather qualifying rows from a later window into its first output batch.
  // Under LIMIT that can expose an overflowing cast on a later row.
  const std::string query =
      "WITH p AS (SELECT a.i16 AS k, a.i64 AS v FROM t AS a "
      "WHERE (SELECT COUNT(*) FROM events AS e WHERE e.i32=a.i32)>3) "
      "SELECT k FROM p WHERE CAST(v AS SMALLINT)>0 ";
  for (const auto& [tail, pushed] :
       {std::pair{"LIMIT 1", false}, std::pair{"ORDER BY k LIMIT 1", true}}) {
    const auto bound = BindSql(query + tail, catalog);
    ASSERT_TRUE(bound.ok()) << bound.status();
    const auto plan = Optimized(*bound);
    const auto* join = Find<JoinNode>(plan.root);
    ASSERT_NE(join, nullptr) << Explain(plan);
    EXPECT_EQ(std::holds_alternative<FilterNode>(*join->right), pushed) << Explain(plan);
    EXPECT_EQ(std::holds_alternative<GroupAggregateNode>(*join->right), !pushed) << Explain(plan);
  }
}

TEST(OptimizerTest, ScalarAggregateHidesInputBatchesFromAnOuterLimit) {
  auto catalog = MakeCatalog();
  ASSERT_TRUE(catalog
                  .Register("events", std::make_shared<testing::FakeTable>(
                                          testing::AllTypesSchema(), 100'000))
                  .ok());
  constexpr std::string_view kGroups =
      "WITH p AS (SELECT a.i16 AS k, a.i64 AS v FROM t AS a "
      "WHERE (SELECT COUNT(*) FROM events AS e WHERE e.i32=a.i32)=3) ";
  // The outer count always consumes its whole input. A separate limit inside that input
  // can still stop before a later batch reaches a checked cast.
  for (const auto& [input, pushed] :
       {std::pair{"p", true},
        std::pair{"(SELECT k FROM p WHERE CAST(v AS SMALLINT)>0 LIMIT 1) q", false}}) {
    const auto bound =
        BindSql(std::format("{}SELECT COUNT(*) FROM {} LIMIT 1", kGroups, input), catalog);
    ASSERT_TRUE(bound.ok()) << bound.status();
    const auto plan = Optimized(*bound);
    ASSERT_NE(Find<AggregateNode>(plan.root), nullptr) << Explain(plan);
    const auto* join = Find<JoinNode>(plan.root);
    ASSERT_NE(join, nullptr) << Explain(plan);
    ASSERT_EQ(join->build, BuildSide::kLeft);
    EXPECT_EQ(std::holds_alternative<FilterNode>(*join->right), pushed) << Explain(plan);
    EXPECT_EQ(std::holds_alternative<GroupAggregateNode>(*join->right), !pushed) << Explain(plan);
  }
}

TEST(OptimizerTest, KeepsAggregateComparisonsInOrderAndObservesAdjacentFilters) {
  const ColumnId count_id{21};
  const auto group =
      Node(GroupAggregateNode{.input = FourFields(1),
                              .keys = {FieldOf(1, 1)},
                              .key_ids = {ColumnId{20}},
                              .aggregates = {{.kind = AggKind::kCountStar, .id = count_id}}});
  auto key = FieldOf(1, 1);
  key.id = ColumnId{20};
  const auto join = Node(JoinNode{.kind = JoinKind::kInner,
                                  .left = group,
                                  .right = FourFields(11),
                                  .keys = {{.left = key, .right = FieldOf(11, 1)}},
                                  .build = BuildSide::kRight});
  const BoundColumn count{.id = count_id, .name = "n"};
  const Constant three{.type = count.type, .value = Int128{3}};
  std::vector<Predicate> bounds;
  for (const auto op : {CompareOp::kGe, CompareOp::kGt, CompareOp::kEq}) {
    bounds.push_back({.column = count, .op = op, .constant = three});
  }
  const auto lower = Node(FilterNode{.input = join, .predicates = bounds});
  const auto pushed = Optimized(PlanOver(lower));
  const auto* placed = std::get_if<JoinNode>(pushed.root.get());
  ASSERT_NE(placed, nullptr) << Explain(pushed);
  const auto* filter = std::get_if<FilterNode>(placed->left.get());
  ASSERT_NE(filter, nullptr);
  ASSERT_EQ(filter->predicates.size(), bounds.size());
  for (std::size_t i = 0; i < bounds.size(); ++i) {
    EXPECT_EQ(filter->predicates[i].op, bounds[i].op);
  }
  // When the aggregate result itself is the join key, only its exact equality propagates.
  auto count_join = std::get<JoinNode>(*join);
  count_join.keys = {{.left = count, .right = FieldOf(11, 2)}};
  const auto linked = Optimized(
      PlanOver(Node(FilterNode{.input = Node(std::move(count_join)), .predicates = bounds})));
  const auto* linked_join = std::get_if<JoinNode>(linked.root.get());
  ASSERT_NE(linked_join, nullptr) << Explain(linked);
  const auto* inferred = std::get_if<FilterNode>(linked_join->right.get());
  ASSERT_NE(inferred, nullptr);
  ASSERT_EQ(inferred->predicates.size(), 1U);
  EXPECT_EQ(inferred->predicates.front().op, CompareOp::kEq);
  EXPECT_EQ(Explain(Optimized(linked)), Explain(linked));
  // A total comparison on the build doesn't prevent the existing equality pushdown.
  const auto build = FieldOf(11, 1);
  const Predicate build_range{
      .column = build, .op = CompareOp::kGt, .constant = {.type = build.type, .value = Int128{0}}};
  const auto split = Optimized(
      PlanOver(Node(FilterNode{.input = join, .predicates = {bounds.back(), build_range}})));
  const auto* above = std::get_if<FilterNode>(split.root.get());
  ASSERT_NE(above, nullptr) << Explain(split);
  ASSERT_EQ(above->predicates.size(), 1U);
  EXPECT_EQ(above->predicates.front().op, CompareOp::kGt);
  const auto* split_join = std::get_if<JoinNode>(above->input.get());
  ASSERT_NE(split_join, nullptr);
  EXPECT_TRUE(std::holds_alternative<FilterNode>(*split_join->left));
  EXPECT_EQ(Explain(Optimized(split)), Explain(split));
  // A neighboring filter can still evaluate a row rejected by the lower filter's mask.
  const Predicate mixed{.kind = Predicate::Kind::kCompareColumns,
                        .column = count,
                        .other = FieldOf(11, 1),
                        .op = CompareOp::kLt};
  const auto adjacent =
      Optimized(PlanOver(Node(FilterNode{.input = lower, .predicates = {mixed}})));
  ASSERT_TRUE(std::holds_alternative<FilterNode>(Nth(adjacent, 1))) << Explain(adjacent);
  EXPECT_TRUE(std::holds_alternative<JoinNode>(Nth(adjacent, 2))) << Explain(adjacent);
  const auto limited = Node(LimitNode{.input = lower, .limit = 10});
  const auto through_limit =
      Optimized(PlanOver(Node(FilterNode{.input = limited, .predicates = {mixed}})));
  ASSERT_TRUE(std::holds_alternative<LimitNode>(Nth(through_limit, 1))) << Explain(through_limit);
  ASSERT_TRUE(std::holds_alternative<FilterNode>(Nth(through_limit, 2))) << Explain(through_limit);
  EXPECT_TRUE(std::holds_alternative<JoinNode>(Nth(through_limit, 3))) << Explain(through_limit);
  // With no upper filter reading its mask, LIMIT can pull already-filtered probe groups.
  const auto root_limit = Optimized(PlanOver(limited));
  EXPECT_TRUE(std::holds_alternative<JoinNode>(Nth(root_limit, 1))) << Explain(root_limit);
  // After a projection materializes the lower selection, a second filter can still produce
  // partial batches. Keep their boundaries for the value-dependent comparison above it.
  const auto projected =
      Node(ProjectNode{.input = lower, .columns = {count, build}, .ids = {count.id, build.id}});
  const auto masked = Node(FilterNode{.input = projected, .predicates = {bounds.front()}});
  const auto observed =
      Optimized(PlanOver(Node(FilterNode{.input = masked, .predicates = {mixed}})));
  const auto* guarded_join = Find<JoinNode>(observed.root);
  ASSERT_NE(guarded_join, nullptr);
  EXPECT_TRUE(std::holds_alternative<GroupAggregateNode>(*guarded_join->left)) << Explain(observed);
  bounds.push_back(mixed);
  const auto together = Optimized(PlanOver(Node(FilterNode{.input = join, .predicates = bounds})));
  EXPECT_TRUE(std::holds_alternative<JoinNode>(Nth(together, 1))) << Explain(together);
  const auto* kept = std::get_if<FilterNode>(together.root.get());
  ASSERT_NE(kept, nullptr);
  EXPECT_EQ(kept->predicates.size(), bounds.size());
}

TEST(OptimizerTest, ADecimalComparedInDoubleKeepsTheGroupingKeyRestriction) {
  // Compare the completed decimal MIN with a DOUBLE and fix the integer grouping key in the
  // same filter. Only the key can reach the rows that feed the aggregation.
  const BoundColumn key{.id = ColumnId{20}, .name = "i", .type = LogicalType::kInteger};
  const auto decimal = LogicalType::Decimal(15, 2);
  const BoundColumn result{.id = ColumnId{21}, .name = "minimum", .type = decimal};
  const auto group = Node(GroupAggregateNode{
      .input = Node(ScanNode{.table = MakeCatalog().Find("dec"),
                             .table_name = "dec",
                             .fields = {0, 4},
                             .ids = {ColumnId{1}, ColumnId{2}}}),
      .keys = {{.id = ColumnId{2}, .name = "i", .type = key.type}},
      .key_ids = {key.id},
      .aggregates = {{.kind = AggKind::kMin,
                      .arg = BoundColumn{.id = ColumnId{1}, .name = "p", .type = decimal},
                      .type = decimal,
                      .id = result.id}}});
  const auto join = Node(JoinNode{.kind = JoinKind::kInner,
                                  .left = group,
                                  .right = FourFields(11),
                                  .keys = {{.left = key, .right = FieldOf(11, 1)}},
                                  .build = BuildSide::kRight});
  const auto plan = Optimized(PlanOver(Node(FilterNode{
      .input = join,
      .predicates = {{.column = result,
                      .op = CompareOp::kGt,
                      .constant = {.type = LogicalType::kDouble, .value = 80.25}},
                     {.column = key, .constant = {.type = key.type, .value = Int128{7}}}}})));
  const auto* placed = std::get_if<JoinNode>(plan.root.get());
  ASSERT_NE(placed, nullptr) << Explain(plan);
  const auto* upper = std::get_if<FilterNode>(placed->left.get());
  ASSERT_NE(upper, nullptr);
  ASSERT_EQ(upper->predicates.size(), 1U);
  EXPECT_EQ(upper->predicates.front().op, CompareOp::kGt);
  const auto* grouped = std::get_if<GroupAggregateNode>(upper->input.get());
  ASSERT_NE(grouped, nullptr);
  const auto* lower = std::get_if<FilterNode>(grouped->input.get());
  ASSERT_NE(lower, nullptr);
  ASSERT_EQ(lower->predicates.size(), 1U);
  ASSERT_TRUE(IsIntegerOrDateEquality(lower->predicates.front()));
  EXPECT_EQ(std::get<Int128>(lower->predicates.front().constant.value), Int128{7});
  EXPECT_EQ(Explain(Optimized(plan)), Explain(plan));
}

TEST(OptimizerTest, GroupKeyCrossesDecimalComputeOnlyWithBoundsForEveryPart) {
  const auto schema =
      arrow::schema({arrow::field("k", arrow::int16()), arrow::field("x", arrow::decimal128(4, 1)),
                     arrow::field("y", arrow::decimal128(5, 2))});
  const PartStats bounded{.min = -9999, .max = 9999, .null_count = 0, .rows = 2};
  const PartStats nulls{.min = std::nullopt, .max = std::nullopt, .null_count = 2, .rows = 2};
  const std::vector<std::pair<std::optional<PartStats>, bool>> cases{
      {bounded, true},
      {nulls, true},
      {std::nullopt, false},
      {PartStats{.min = -10000, .max = 1, .rows = 2}, false},
      {PartStats{.min = 0, .max = 10000, .rows = 2}, false}};
  for (const auto& [last, proven] : cases) {
    auto catalog = MakeCatalog();
    auto table = std::make_shared<testing::FakeTable>(schema, 4);
    table->WithParts({2, 2}).WithStats(0, 1, bounded).WithStats(0, 2, bounded);
    table->WithStats(1, 2, nulls);
    if (last.has_value()) {
      table->WithStats(1, 1, *last);
    }
    ASSERT_TRUE(catalog.Register("samples", table).ok());
    const auto bound = BindSql(
        "SELECT v FROM (SELECT t.i32 AS bucket, SUM(((x - y) + x) / 3) AS v "
        "FROM samples JOIN t ON samples.k = t.i16 GROUP BY t.i32) g WHERE bucket = 5",
        catalog);
    ASSERT_TRUE(bound.ok()) << bound.status();
    testing::TraceRecorder sink;
    PlannerTrace trace(sink);
    trace.Start();
    const auto plan = Optimized(*bound, {.trace = &trace});
    trace.Finish(true);
    EXPECT_NE(sink.Find("compute_domain", "decimal_carry"), nullptr);
    EXPECT_NE(sink.Find("key_safety", proven ? "total_compute" : "unsafe_compute"), nullptr);
    // The equality on the dimension is distinct from the join key. It can reach its scan
    // only by crossing the computed aggregate argument and the join.
    const auto* filter = Find<FilterNode>(plan.root);
    ASSERT_NE(filter, nullptr) << Explain(plan);
    const auto* scan = std::get_if<ScanNode>(filter->input.get());
    EXPECT_EQ(scan != nullptr, proven) << Explain(plan);
    if (scan != nullptr) {
      EXPECT_EQ(scan->table_name, "t");
    }
    EXPECT_EQ(PositionMismatch(plan), std::nullopt);
    EXPECT_EQ(Explain(Optimized(plan)), Explain(plan));
  }
}

TEST(OptimizerTest, GroupKeyStaysAboveCappedDecimalAndRemainder) {
  auto catalog = MakeCatalog();
  const auto schema = arrow::schema(
      {arrow::field("k", arrow::int16()), arrow::field("x", arrow::decimal128(38, 1))});
  auto table = std::make_shared<testing::FakeTable>(schema, 2);
  table->WithStats(0, 1, {.min = 0, .max = RangeOf(LogicalType::Decimal(38, 1)).max, .rows = 2});
  ASSERT_TRUE(catalog.Register("samples", table).ok());
  for (const char* expression : {"(x + x) / 3", "(x % x) / 3"}) {
    SCOPED_TRACE(expression);
    const auto bound = BindSql(
        std::format("SELECT v FROM (SELECT k, MAX({}) AS v FROM samples GROUP BY k) g WHERE k = 5",
                    expression),
        catalog);
    ASSERT_TRUE(bound.ok()) << bound.status();
    const auto plan = Optimized(*bound);
    const auto* filter = Find<FilterNode>(plan.root);
    ASSERT_NE(filter, nullptr) << Explain(plan);
    EXPECT_TRUE(std::holds_alternative<ComputeNode>(*filter->input)) << Explain(plan);
  }
}

TEST(OptimizerTest, SharedKeyReachesEachUnionScanOnlyPastSafeArithmetic) {
  for (const auto last : std::vector<std::optional<int32_t>>{std::nullopt, 0, INT32_MIN}) {
    SCOPED_TRACE(::testing::PrintToString(last));
    Catalog catalog;
    auto facts = std::make_shared<testing::FakeTable>(
        arrow::schema({arrow::field("k", arrow::int32()), arrow::field("v", arrow::int32())}),
        20'000'000);
    auto adjustments = std::make_shared<testing::FakeTable>(
        arrow::schema({arrow::field("k", arrow::int32()), arrow::field("delta", arrow::int32())}),
        2);
    facts->WithStats(0, 1, {.min = 1, .max = 12, .rows = 20'000'000});
    adjustments->WithParts({1, 1}).WithStats(0, 1, {.min = -3, .max = 3, .rows = 1});
    if (last.has_value()) {
      adjustments->WithStats(1, 1, {.min = *last, .max = *last, .rows = 1});
    }
    ASSERT_TRUE(catalog.Register("facts", facts).ok());
    ASSERT_TRUE(catalog.Register("adj", adjustments).ok());
    const auto bound = BindSql(
        "WITH g AS (SELECT k, MAX(x) AS n FROM "
        "(SELECT f.k, f.v-COALESCE(adj.delta,0) AS x FROM facts f LEFT JOIN adj ON f.k=adj.k "
        "UNION SELECT k,v AS x FROM facts) u GROUP BY k) "
        "SELECT a.k,b.k FROM g a JOIN g b ON a.n=b.n WHERE a.k IN (1,3) AND b.k IN (3,8)",
        catalog);
    ASSERT_TRUE(bound.ok()) << bound.status();
    const auto plan = Optimized(*bound);
    const auto groups = SharedSubPlans(plan);
    ASSERT_FALSE(groups.empty());
    testing::TraceRecorder sink;
    PlannerTrace trace(sink, {.rule = "group_key_union"});
    trace.Start();
    const auto producer = SharedConsumerFilters(plan).Producer(groups.front(), &trace);
    const auto id = trace.NodeId(producer);
    trace.Finish(true);
    const auto* pushed = sink.Find("group_key_union", "before_grouping");
    ASSERT_NE(pushed, nullptr);
    EXPECT_EQ(pushed->node_id, id);
    EXPECT_EQ(testing::Fact(*pushed, "readers"), 2);
    EXPECT_EQ(testing::Fact(*pushed, "distinct_values"), 3);
    EXPECT_EQ(sink.Find("common_filter"), nullptr);
    testing::TraceRecorder arithmetic;
    PlannerTrace proofs(arithmetic, {.rule = "compute_domain"});
    proofs.Start();
    const auto checked = SharedConsumerFilters(plan).Producer(groups.front(), &proofs);
    proofs.Finish(true);
    ASSERT_NE(checked, nullptr);
    const auto* proof = arithmetic.Find("compute_domain", last ? "sum_bounds" : "missing_bounds");
    ASSERT_NE(proof, nullptr);
    EXPECT_EQ(proof->outcome, last == 0 ? TraceOutcome::kApplied : TraceOutcome::kRejected);
    EXPECT_EQ(arithmetic.Find("group_key_union"), nullptr);
    const auto* set = Find<SetOperationNode>(producer);
    ASSERT_NE(set, nullptr);
    ASSERT_EQ(set->inputs.size(), 2U);
    for (std::size_t i = 0; i < set->inputs.size(); ++i) {
      const auto* filter = Find<FilterNode>(set->inputs[i]);
      ASSERT_NE(filter, nullptr);
      EXPECT_EQ(std::holds_alternative<ScanNode>(*filter->input), i == 1 || last == 0);
      ASSERT_EQ(filter->predicates.size(), 1U);
      const auto& combined = filter->predicates.front();
      ASSERT_EQ(combined.kind, Predicate::Kind::kIn);
      ASSERT_EQ(combined.values.size(), 3U);
      EXPECT_EQ(std::get<Int128>(combined.values[0].value), 1);
      EXPECT_EQ(std::get<Int128>(combined.values[1].value), 3);
      EXPECT_EQ(std::get<Int128>(combined.values[2].value), 8);
    }
  }
}

TEST(OptimizerTest, KeepsSharedDomainsAboveUncheckedProducerFiltersAndTheirJoins) {
  auto catalog = MakeCatalog();
  ASSERT_TRUE(catalog
                  .Register("facts", std::make_shared<testing::FakeTable>(testing::AllTypesSchema(),
                                                                          20'000'000))
                  .ok());
  for (const bool joined : {false, true}) {
    const std::string source = joined ? "facts f JOIN t other ON f.i64=other.i64" : "facts f";
    // With a lookup, the predicate is on the opposite side of the key being pushed.
    // An empty restricted build could skip evaluation of that input altogether.
    const std::string side = joined ? "other." : "f.";
    for (const bool checked : {false, true}) {
      const auto condition = checked ? side + "i32 > 0" : std::format("{0}i64 > {0}d", side);
      SCOPED_TRACE(std::format("{} WHERE {}", source, condition));
      const auto bound =
          BindSql(std::format("WITH g AS (SELECT f.i64 AS k, MAX(f.i32) AS v FROM {} WHERE {} "
                              "GROUP BY f.i64) SELECT a.k,b.k FROM g a JOIN g b ON a.v=b.v "
                              "WHERE a.k IN (1,2) AND b.k IN (2,3)",
                              source, condition),
                  catalog);
      ASSERT_TRUE(bound.ok()) << bound.status().ToString();
      const auto plan = Optimized(*bound);
      const auto groups = MaterializableSubPlans(plan);
      ASSERT_EQ(groups.size(), 1U);
      const auto producer = SharedConsumerFilters(plan).Producer(groups.front());
      const auto* group = Find<GroupAggregateNode>(producer);
      ASSERT_NE(group, nullptr);
      const auto* placed = std::get_if<FilterNode>(group->input.get());
      if (!checked) {
        ASSERT_NE(placed, nullptr);
        ASSERT_EQ(placed->predicates.size(), 1U);
        EXPECT_EQ(placed->predicates.front().kind, Predicate::Kind::kIn);
        EXPECT_EQ(std::holds_alternative<JoinNode>(*placed->input), joined);
        const auto* original = Find<FilterNode>(placed->input);
        ASSERT_NE(original, nullptr);
        ASSERT_EQ(original->predicates.size(), 1U);
        EXPECT_EQ(original->predicates.front().kind, Predicate::Kind::kCompareColumns);
      } else if (joined) {
        const auto* join = std::get_if<JoinNode>(group->input.get());
        ASSERT_NE(join, nullptr);
        for (const auto& input : {join->left, join->right}) {
          const auto* filter = Find<FilterNode>(input);
          ASSERT_NE(filter, nullptr);
          EXPECT_TRUE(std::holds_alternative<ScanNode>(*filter->input));
          EXPECT_TRUE(
              std::ranges::contains(filter->predicates, Predicate::Kind::kIn, &Predicate::kind));
        }
      } else {
        ASSERT_NE(placed, nullptr);
        EXPECT_TRUE(std::holds_alternative<ScanNode>(*placed->input));
        EXPECT_EQ(placed->predicates.size(), 2U);
        EXPECT_TRUE(
            std::ranges::contains(placed->predicates, Predicate::Kind::kIn, &Predicate::kind));
      }
    }
  }
}

TEST(OptimizerTest, ReordersLeftJoinWhenInnerJoinRejectsPaddedRows) {
  const auto with_fallback = [](const LogicalPlan& plan) {
    LogicalPlan fallback;
    const auto optimized = Optimize(plan, {}, &fallback);
    EXPECT_TRUE(optimized.ok()) << optimized.status();
    return optimized.ok() ? *optimized : LogicalPlan{};
  };
  const auto table = [](int64_t rows, int64_t max_key) {
    auto result = std::make_shared<testing::FakeTable>(
        arrow::schema({arrow::field("k", arrow::int32()), arrow::field("tag", arrow::int32())}),
        rows);
    result->WithStats(0, 1, {.min = 1, .max = max_key, .rows = rows});
    return result;
  };
  Catalog catalog;
  ASSERT_TRUE(catalog.Register("records", table(100'000, 100)).ok());
  ASSERT_TRUE(catalog.Register("details", table(10'000, 100)).ok());
  ASSERT_TRUE(catalog.Register("tags", table(2, 2)).ok());
  ASSERT_TRUE(catalog.Register("many_tags", table(70, 70)).ok());
  ASSERT_TRUE(catalog.Register("dense_tags", table(100, 100)).ok());
  ASSERT_TRUE(catalog
                  .Register("unstatted", std::make_shared<testing::FakeTable>(
                                             table(10'000, 100)->schema(), 10'000))
                  .ok());
  for (const bool null_equal : {false, true}) {
    const auto bound =
        BindSql(std::format("SELECT a.k,b.tag,c.k FROM records a LEFT JOIN details b ON a.k=b.k "
                            "JOIN tags c ON b.tag {} c.tag",
                            null_equal ? "IS NOT DISTINCT FROM" : "="),
                catalog);
    ASSERT_TRUE(bound.ok()) << bound.status();
    LogicalPlan fallback;
    const auto optimized = Optimize(*bound, {}, &fallback);
    ASSERT_TRUE(optimized.ok()) << optimized.status();
    const auto* join = Find<JoinNode>(optimized->root);
    ASSERT_NE(join, nullptr);
    const auto* build_join = std::get_if<JoinNode>(join->right.get());
    if (null_equal) {
      EXPECT_TRUE(Explain(*optimized).contains("Join LEFT"));
    } else {
      ASSERT_NE(build_join, nullptr) << Explain(*optimized);
      EXPECT_EQ(build_join->kind, JoinKind::kInner);
      EXPECT_EQ(build_join->build, BuildSide::kRight);
      EXPECT_EQ(build_join->estimate, 200);
      EXPECT_EQ(join->build, BuildSide::kRight);
      EXPECT_EQ(join->build_row_limit, 5'000);
      EXPECT_FALSE(Explain(*optimized).contains("Join LEFT"));
      ASSERT_NE(fallback.root, nullptr);
      EXPECT_TRUE(Explain(fallback).contains("Join LEFT"));
    }
    EXPECT_EQ(PositionMismatch(*optimized), std::nullopt);
  }
  for (const auto& [suffix, rewritten] : std::to_array<std::pair<std::string_view, bool>>({
           {"details b ON a.k=b.k JOIN dense_tags c ON b.tag=c.tag WHERE c.tag=1", true},
           {"details b ON a.k=b.k JOIN dense_tags c ON b.tag=c.tag WHERE c.tag>=1", false},
           {"details b ON a.k=b.k JOIN tags c ON b.tag=c.tag AND b.k=c.k", false},
           {"unstatted b ON a.k=b.k JOIN tags c ON b.tag=c.tag", false},
       })) {
    SCOPED_TRACE(suffix);
    const auto bound =
        BindSql(std::format("SELECT a.k,b.tag,c.k FROM records a LEFT JOIN {}", suffix), catalog);
    ASSERT_TRUE(bound.ok()) << bound.status();
    const auto plan = with_fallback(*bound);
    EXPECT_EQ(Explain(plan).contains("Join LEFT"), !rewritten);
    EXPECT_EQ(PositionMismatch(plan), std::nullopt);
  }

  const auto bound = BindSql(
      "SELECT a.k,b.tag,c.k FROM records a LEFT JOIN details b ON a.k=b.k "
      "JOIN tags c ON b.tag=c.tag",
      catalog);
  ASSERT_TRUE(bound.ok()) << bound.status();
  // Both dimensions shrink the estimated build, but only one fits the guarded retry limit.
  for (const auto& [dimension, rows] : {std::pair{"tags", 200}, std::pair{"many_tags", 7'000}}) {
    SCOPED_TRACE(dimension);
    const auto trial =
        BindSql(std::format("SELECT a.k,b.tag,c.k FROM records a LEFT JOIN details b ON a.k=b.k "
                            "JOIN {} c ON b.tag=c.tag",
                            dimension),
                catalog);
    ASSERT_TRUE(trial.ok()) << trial.status();
    const auto original = with_fallback(*trial);
    for (const auto level : {TraceLevel::kSummary, TraceLevel::kDecisions}) {
      testing::TraceRecorder sink;
      PlannerTrace trace(sink, {.level = level});
      trace.Start();
      LogicalPlan fallback;
      const auto traced = Optimize(*trial, {.trace = &trace}, &fallback);
      trace.Finish(traced.ok());
      ASSERT_TRUE(traced.ok()) << traced.status();
      EXPECT_EQ(Explain(*traced), Explain(original));
      const bool accepted = rows <= 5'000;
      EXPECT_EQ(fallback.root != nullptr, accepted);
      const auto* decision =
          sink.Find("reassociate_null_rejected_left", accepted ? "smaller_build" : "build_guard");
      if (level == TraceLevel::kSummary) {
        EXPECT_EQ(decision, nullptr);
        const auto* pass = sink.Find("reassociate_null_rejected_left");
        ASSERT_NE(pass, nullptr);
        EXPECT_EQ(pass->phase, "logical");
        continue;
      }
      ASSERT_NE(decision, nullptr);
      EXPECT_EQ(decision->phase, "rewrite");
      EXPECT_EQ(decision->step, 25);
      EXPECT_EQ(testing::Fact(*decision, "build_rows"), 10'000);
      EXPECT_EQ(testing::Fact(*decision, "reduced_rows"), rows);
      EXPECT_EQ(testing::Fact(*decision, "build_limit"), 5'000);
      EXPECT_EQ(sink.Find("memory_fallback", "guarded_build") != nullptr, accepted);
    }
  }
  const auto* original = testing::FirstJoin(*bound);
  ASSERT_NE(original, nullptr);
  JoinNode reversed = *original;
  std::swap(reversed.left, reversed.right);
  std::swap(reversed.keys.front().left, reversed.keys.front().right);
  const auto reversed_join = Node(std::move(reversed));
  const auto bare = with_fallback(PlanOver(reversed_join));
  EXPECT_EQ(OutputIds(*bare.root), OutputIds(*reversed_join));
  EXPECT_TRUE(Explain(bare).contains("Join LEFT"));

  ASSERT_TRUE(std::holds_alternative<ProjectNode>(*bound->root));
  const auto wrapped =
      with_fallback({.root = WithInputs(*bound->root, {reversed_join}), .output = bound->output});
  const auto* top = testing::FirstJoin(wrapped);
  ASSERT_NE(top, nullptr);
  const auto* nested = std::get_if<JoinNode>(top->right.get());
  ASSERT_NE(nested, nullptr) << Explain(wrapped);
  EXPECT_EQ(nested->build, BuildSide::kLeft);
  EXPECT_EQ(nested->estimate, 200);
  EXPECT_EQ(OutputIds(*wrapped.root), OutputIds(*bound->root));
  EXPECT_EQ(PositionMismatch(wrapped), std::nullopt);
}

TEST(OptimizerTest, ReconsidersFilteredGroupsForAParallelJoinProbe) {
  constexpr int64_t kLabels = 4096;
  constexpr int64_t kPart = kLabels / 2;
  constexpr int64_t kReadings = 4 * kLabels;
  struct Scenario {
    bool multipart = true;
    bool complete = true;
    int64_t fact_max = kLabels - 1;
    int threads = 4;
    int64_t ratio = 100;
    std::string_view restriction = " WHERE bucket=2";
    bool wide_sum = false;
    int64_t fact_min = 0;
    bool known_fact_range = true;
    bool all_null_facts = false;
    bool all_null_labels = false;
    bool compact_labels = false;
    bool variable_width_group = false;
    bool date_key = false;
  };
  const auto run = [&](Scenario sample, bool expect_flip) {
    SCOPED_TRACE(std::format("parts={} complete={} max={} threads={} ratio={} filtered={} wide={}",
                             sample.multipart, sample.complete, sample.fact_max, sample.threads,
                             sample.ratio, sample.restriction, sample.wide_sum));
    SCOPED_TRACE(std::format(
        "min={} known={} null_facts={} null_labels={} compact={} variable={} date={}",
        sample.fact_min, sample.known_fact_range, sample.all_null_facts, sample.all_null_labels,
        sample.compact_labels, sample.variable_width_group, sample.date_key));
    Catalog catalog;
    const auto key_type = sample.date_key ? arrow::date32() : arrow::int32();
    const auto numeric_value_type = sample.wide_sum ? arrow::decimal128(26, 2) : arrow::float64();
    const auto value_type = sample.variable_width_group ? arrow::binary() : numeric_value_type;
    auto readings = std::make_shared<testing::FakeTable>(
        arrow::schema({arrow::field("k", key_type), arrow::field("bucket", arrow::int32()),
                       arrow::field("v", value_type)}),
        kReadings);
    if (sample.all_null_facts) {
      readings->WithStats(0, 0, {.null_count = kReadings, .rows = kReadings});
    } else if (sample.known_fact_range) {
      readings->WithStats(
          0, 0,
          {.min = sample.fact_min, .max = sample.fact_max, .null_count = 1, .rows = kReadings});
    }
    readings->WithStats(0, 1, {.min = 0, .max = 6, .rows = kReadings});
    auto labels = std::make_shared<testing::FakeTable>(
        arrow::schema({arrow::field("k", key_type), arrow::field("a", arrow::binary()),
                       arrow::field("b", arrow::binary()), arrow::field("c", arrow::binary()),
                       arrow::field("d", arrow::binary())}),
        kLabels);
    if (sample.all_null_labels) {
      labels->WithParts({kPart, kPart})
          .WithStats(0, 0, {.null_count = kPart, .rows = kPart})
          .WithStats(1, 0, {.null_count = kPart, .rows = kPart});
    } else if (sample.multipart) {
      labels->WithParts({kPart, kPart})
          .WithStats(0, 0, {.min = 0, .max = kPart - 1, .rows = kPart});
      if (sample.complete) {
        labels->WithStats(1, 0, {.min = kPart, .max = kLabels - 1, .rows = kPart});
      }
    } else {
      labels->WithStats(0, 0, {.min = 0, .max = kLabels - 1, .rows = kLabels});
    }
    ASSERT_TRUE(catalog.Register("readings", readings).ok());
    ASSERT_TRUE(catalog.Register("labels", labels).ok());
    const std::string_view labels_used = sample.compact_labels ? "a,b,c" : "a,b,c,d";
    const auto sql = std::format(
        "SELECT {0},bucket,n FROM (SELECT {0},bucket,{1}(v) AS n "
        "FROM readings JOIN labels ON readings.k=labels.k "
        "GROUP BY {0},bucket) g",
        labels_used, sample.variable_width_group ? "MAX" : "SUM");
    const auto bound = BindSql(sql + std::string(sample.restriction), catalog, DPccp());
    ASSERT_TRUE(bound.ok()) << bound.status();
    const BindOptions options{.build_side_ratio = sample.ratio,
                              .join_order = JoinOrderSearch::kDPccp,
                              .threads = sample.threads,
                              .memory_limit = 64 * 1024 * 1024};
    LogicalPlan fallback;
    const auto result = Optimize(*bound, options, &fallback);
    ASSERT_TRUE(result.ok()) << result.status();
    const auto* join = Find<JoinNode>(result->root);
    ASSERT_NE(join, nullptr) << Explain(*result);
    const auto& build = join->build == BuildSide::kLeft ? join->left : join->right;
    EXPECT_EQ(std::holds_alternative<GroupAggregateNode>(*build), expect_flip) << Explain(*result);
    EXPECT_EQ(fallback.root != nullptr, expect_flip);
    if (expect_flip || sample.compact_labels || !sample.complete) {
      testing::TraceRecorder sink;
      PlannerTrace trace(sink);
      auto traced_options = options;
      traced_options.trace = &trace;
      LogicalPlan traced_fallback;
      trace.Start();
      const auto traced = Optimize(*bound, traced_options, &traced_fallback);
      trace.Finish(traced.ok());
      ASSERT_TRUE(traced.ok()) << traced.status();
      EXPECT_EQ(Explain(*traced), Explain(*result));
      const std::string_view refusal = sample.compact_labels ? "not_narrower" : "range_unproved";
      EXPECT_NE(sink.Find("prefer_grouped_build", expect_flip ? "unique_group_keys" : refusal),
                nullptr);
    }
    EXPECT_EQ(PositionMismatch(*result), std::nullopt);
    if (fallback.root != nullptr) {
      const auto* previous = Find<JoinNode>(fallback.root);
      ASSERT_NE(previous, nullptr);
      const auto& old_build =
          previous->build == BuildSide::kLeft ? previous->left : previous->right;
      EXPECT_TRUE(std::holds_alternative<ScanNode>(*old_build)) << Explain(fallback);
      EXPECT_EQ(PositionMismatch(fallback), std::nullopt);
    }
    const auto again = Optimize(*result, options);
    ASSERT_TRUE(again.ok()) << again.status();
    EXPECT_EQ(Explain(*again), Explain(*result));
  };
  run({}, true);              // one matchable group per scan key
  run({.threads = 1}, true);  // preserve probe and accumulation order
  run({.multipart = false}, false);
  run({.complete = false}, false);    // missing bounds in one scan part
  run({.fact_max = kLabels}, false);  // the old scan build can prune a grouped key
  run({.fact_min = -1}, false);
  run({.known_fact_range = false}, false);
  run({.all_null_facts = true}, false);
  run({.all_null_labels = true}, false);
  run({.compact_labels = true}, false);
  run({.variable_width_group = true}, false);
  run({.date_key = true}, true);
  run({.ratio = 200}, false);
  run({.restriction = ""}, false);                 // another grouping key still varies
  run({.restriction = " WHERE bucket>2"}, false);  // multiple buckets can survive for each join key
  run({.wide_sum = true}, false);  // changing accumulation order could hide overflow
}

const JoinNode& JoinBelowProject(const LogicalPlan& plan) {
  return std::get<JoinNode>(*std::get<ProjectNode>(*plan.root).input);
}

// What `needed_above` records, which is the set no other pass computes: the join's own output ids
// that something above it reads. Here the Project reads two columns and the join's keys and
// residual read four more, so the keys and residual columns are carried past the join unread --
// which is the opportunity it exists to name, and the set a consumer would prune a build by.
//
// **It is recorded as ids and must be verified by whoever drops on it.** A column missing from the
// list reads as unneeded, and `CloneWithFreshIds` mints ids no earlier pass can know, so the only
// safe consumer is one that fails loudly when it finds a dropped column is read after all.
TEST(OptimizerTest, AJoinRecordsWhatIsReadAboveIt) {
  const LogicalPlan plan = Optimized(ProjectOverJoin(
      JoinKind::kInner, {FieldOf(11, 3), FieldOf(1, 0)}, {Less(FieldOf(1, 2), FieldOf(11, 2))}));
  const JoinNode& join = JoinBelowProject(plan);
  const std::vector<ColumnId> out = OutputIds(LogicalNode(join));
  // Sorted, so that the plan a pass produces does not depend on a hash order.
  EXPECT_TRUE(std::ranges::is_sorted(join.needed_above));
  // Exactly the Project's two columns, and every one of them an output of this join.
  const auto& project = std::get<ProjectNode>(*plan.root);
  std::vector<ColumnId> read;
  read.reserve(project.columns.size());
  for (const BoundColumn& column : project.columns) {
    read.push_back(column.id);
  }
  std::ranges::sort(read);
  EXPECT_EQ(join.needed_above, read);
  for (const ColumnId id : join.needed_above) {
    EXPECT_NE(std::ranges::find(out, id), out.end()) << "an id this join does not output";
  }
  // And the rest of its output is carried unread: the keys and the residual's columns.
  EXPECT_EQ(out.size() - join.needed_above.size(), 4U);
}

// The same set at a **nested** join, which is where it is worth anything and where it was wrong.
// `Prune` carries one demand set down both branches of every join, so by the time it reaches a join
// in the left input of another it also holds the ids of that other join's right input. Those are
// not this join's columns, and a consumer that verifies the set -- which it must, since a missing
// id reads as unneeded -- cannot tell a foreign id from one a later pass re-minted, so it refuses
// the whole set and drops nothing. The flat case above cannot catch that: there, the two sets
// coincide.
TEST(OptimizerTest, ANestedJoinRecordsOnlyItsOwnColumns) {
  // Project [t1.i16, t21.i16] over Join(Join(t1, t11) on i32, t21) on t1.i64 = t21.i64: the top
  // join reads a column of t21, so t21's ids are in the demand the nested join is pruned under.
  const LogicalNodePtr inner =
      Node(JoinNode{.kind = JoinKind::kInner,
                    .left = FourFields(1),
                    .right = FourFields(11),
                    .keys = {JoinKey{.left = FieldOf(1, 1), .right = FieldOf(11, 1)}},
                    .residual = {},
                    .build = BuildSide::kRight,
                    .span = {}});
  ProjectNode project{
      .input = Node(JoinNode{.kind = JoinKind::kInner,
                             .left = inner,
                             .right = FourFields(21),
                             .keys = {JoinKey{.left = FieldOf(1, 2), .right = FieldOf(21, 2)}},
                             .residual = {},
                             .build = BuildSide::kRight,
                             .span = {}}),
      .columns = {FieldOf(1, 0), FieldOf(21, 0)},
      .constants = {},
      .ids = {ColumnId{100}, ColumnId{101}},
      .span = {}};
  const LogicalPlan plan = Optimized(PlanOver(Node(std::move(project))));
  EXPECT_EQ(PositionMismatch(plan), std::nullopt);
  const auto& top = std::get<JoinNode>(*std::get<ProjectNode>(*plan.root).input);
  const auto& nested = std::get<JoinNode>(*top.left);
  // Every id of either set is an output of the join that holds it. Nothing of t21 is in the nested
  // join's, though the demand it was pruned under held two of t21's columns.
  for (const JoinNode* join : {&top, &nested}) {
    const std::vector<ColumnId> out = OutputIds(LogicalNode(*join));
    EXPECT_TRUE(std::ranges::is_sorted(join->needed_above));
    for (const ColumnId id : join->needed_above) {
      EXPECT_NE(std::ranges::find(out, id), out.end()) << "an id this join does not output";
    }
  }
  // And it is not empty, which is what an over-eager intersection would leave: the top join reads
  // t1.i16 above and t1.i64 as its own key, both of which the nested join must carry.
  EXPECT_EQ(nested.needed_above.size(), 2U);
  // Pruning an already-pruned plan records the same set, not a longer one: `Prune` copies the node
  // it rewrites, so a pass that appended would leave every id twice. Nothing reads the field by
  // position, so that answers the same -- and `Explain` prints only what is *not* in the set, so
  // the idempotence assertions elsewhere in this file cannot see it either.
  const LogicalPlan again = Optimized(plan);
  const auto& top_again = std::get<JoinNode>(*std::get<ProjectNode>(*again.root).input);
  EXPECT_EQ(top_again.needed_above, top.needed_above);
  EXPECT_EQ(std::get<JoinNode>(*top_again.left).needed_above, nested.needed_above);
}

// Each input keeps the columns needed above, the keys and the residual's columns, in field order.
TEST(OptimizerTest, PrunesThroughBothInputsOfAJoin) {
  const LogicalPlan plan = Optimized(ProjectOverJoin(
      JoinKind::kInner, {FieldOf(11, 3), FieldOf(1, 0)}, {Less(FieldOf(1, 2), FieldOf(11, 2))}));
  EXPECT_EQ(PositionMismatch(plan), std::nullopt);
  const JoinNode& join = JoinBelowProject(plan);
  EXPECT_EQ(std::get<ScanNode>(*join.left).fields, (std::vector<int>{0, 1, 2}));
  EXPECT_EQ(std::get<ScanNode>(*join.right).fields, (std::vector<int>{1, 2, 3}));
  // Positions after pruning: the keys in their own input, the residual over both.
  EXPECT_EQ(join.keys[0].left.index, 1);
  EXPECT_EQ(join.keys[0].right.index, 0);
  const auto& residual = std::get<PredicateExpr>(join.residual[0]->node);
  EXPECT_EQ(std::get<ColumnExpr>(residual.operands[0]->node).index, 2);
  EXPECT_EQ(std::get<ColumnExpr>(residual.operands[1]->node).index, 4);
  const auto& project = std::get<ProjectNode>(*plan.root);
  EXPECT_EQ(project.columns[0].index, 5) << "t11.u16, after the 3 left columns";
  EXPECT_EQ(project.columns[1].index, 0);
  EXPECT_EQ(Explain(Optimized(plan)), Explain(plan)) << "idempotent";

  // A semi join outputs its left input only: the right input keeps just its key.
  const LogicalPlan semi = Optimized(ProjectOverJoin(JoinKind::kSemi, {FieldOf(1, 3)}));
  EXPECT_EQ(PositionMismatch(semi), std::nullopt);
  EXPECT_EQ(std::get<ScanNode>(*JoinBelowProject(semi).left).fields, (std::vector<int>{1, 3}));
  EXPECT_EQ(std::get<ScanNode>(*JoinBelowProject(semi).right).fields, (std::vector<int>{1}));
}

// What `FilterNode::needed_above` records, which is what lets a scan read a column to compare it
// and never copy it (ADR 0020). Three properties, each of which was a review finding on
// JoinNode::needed_above before it was one here.
// A recorded needed_above, for comparing the whole optional at once: whether Prune set it and what
// it holds are one question, and an optional compared as a whole answers both without a
// dereference to justify.
std::optional<std::vector<ColumnId>> Ids(std::vector<ColumnId> ids) { return ids; }

TEST(OptimizerTest, AFilterRecordsWhatIsReadAboveIt) {
  // Project [t1.i16] over Filter(t1.i32 > 0) over Scan t1: i32 is read by the predicate and by
  // nothing above, i16 only above.
  const auto plan_of = [](const std::vector<BoundColumn>& columns) {
    return PlanOver(Node(ProjectNode{
        .input = Node(FilterNode{
            .input = FourFields(1),
            .predicates = {Predicate{
                .kind = Predicate::Kind::kCompare,
                .column = FieldOf(1, 1),
                .op = CompareOp::kGt,
                .constant = Constant{.type = LogicalType::kInteger, .value = Int128{0}}}},
            .span = {}}),
        .columns = columns,
        .constants = {},
        .ids = {ColumnId{100}},
        .span = {}}));
  };
  const LogicalPlan plan = Optimized(plan_of({FieldOf(1, 0)}));
  const auto& filter = std::get<FilterNode>(*std::get<ProjectNode>(*plan.root).input);
  // The whole optional at once: that Prune recorded it, and what it recorded.
  EXPECT_EQ(filter.needed_above, Ids({FieldOf(1, 0).id}))
      << "the Project's column, and not the predicate's";
  EXPECT_TRUE(std::ranges::is_sorted(filter.needed_above.value_or(std::vector<ColumnId>{})));
  // Recording it twice records the same set, not a longer one: Prune rewrites a copy of the node,
  // so a pass that appended would leave every id twice and answer the same.
  const LogicalPlan again = Optimized(plan);
  EXPECT_EQ(std::get<FilterNode>(*std::get<ProjectNode>(*again.root).input).needed_above,
            filter.needed_above);
}

// **An empty set is not an absent one**, and it is the valuable case: a query that reads nothing
// above its Filter -- COUNT(*) with a WHERE -- leaves every column of the scan read to be compared
// and for nothing else. JoinNode::needed_above cannot tell the two apart, which is why this one is
// an optional.
TEST(OptimizerTest, AFilterNothingReadsAboveRecordsAnEmptySet) {
  const LogicalPlan plan = Optimized(PlanOver(Node(AggregateNode{
      .input = Node(
          FilterNode{.input = FourFieldsRows(1, 10),
                     .predicates = {Predicate{
                         .kind = Predicate::Kind::kCompare,
                         .column = FieldOf(1, 1),
                         .op = CompareOp::kGt,
                         .constant = Constant{.type = LogicalType::kInteger, .value = Int128{0}}}},
                     .span = {}}),
      .aggregates = {AggregateCall{.kind = AggKind::kCountStar, .id = ColumnId{20}}},
      .span = {}})));
  const auto* filter = Find<FilterNode>(std::get<AggregateNode>(*plan.root).input);
  ASSERT_NE(filter, nullptr);
  EXPECT_EQ(filter->needed_above, Ids({}))
      << "set and empty, which is not the same as unset: COUNT(*) reads no column of the Filter";
}

// The same set at a Filter under one branch of a join, which is where a plain vector went wrong on
// JoinNode::needed_above: Prune carries one demand set down both branches, so without the
// intersection this Filter would hold the ids of the join's other input and a consumer that
// verifies the set would refuse it -- silently, since nothing else reads the field.
TEST(OptimizerTest, AFilterUnderAJoinRecordsOnlyItsOwnColumns) {
  const LogicalNodePtr filtered =
      Node(FilterNode{.input = FourFields(1),
                      .predicates = {Predicate{
                          .kind = Predicate::Kind::kCompare,
                          .column = FieldOf(1, 1),
                          .op = CompareOp::kGt,
                          .constant = Constant{.type = LogicalType::kInteger, .value = Int128{0}}}},
                      .span = {}});
  const LogicalPlan plan = Optimized(PlanOver(Node(ProjectNode{
      .input = Node(JoinNode{.kind = JoinKind::kInner,
                             .left = filtered,
                             .right = FourFields(11),
                             .keys = {JoinKey{.left = FieldOf(1, 2), .right = FieldOf(11, 2)}},
                             .residual = {},
                             .build = BuildSide::kRight,
                             .span = {}}),
      .columns = {FieldOf(1, 0), FieldOf(11, 0)},
      .constants = {},
      .ids = {ColumnId{100}, ColumnId{101}},
      .span = {}})));
  EXPECT_EQ(PositionMismatch(plan), std::nullopt);
  const auto& join = std::get<JoinNode>(*std::get<ProjectNode>(*plan.root).input);
  const auto* filter = Find<FilterNode>(join.left);
  ASSERT_NE(filter, nullptr);
  ASSERT_TRUE(filter->needed_above.has_value());
  const std::vector<ColumnId> outputs = OutputIds(LogicalNode(*filter));
  for (const ColumnId id : filter->needed_above.value_or(std::vector<ColumnId>{})) {
    EXPECT_NE(std::ranges::find(outputs, id), outputs.end()) << "an id this Filter does not output";
  }
  // t1.i16 is read above and t1.i64 is the join's key, which this Filter must also carry; nothing
  // of t11 belongs here though the demand it was pruned under held two of t11's columns.
  EXPECT_EQ(filter->needed_above.value_or(std::vector<ColumnId>{}).size(), 2U);
}

// COUNT(*) of a whole table inside a join input still becomes RowCount; above a join it does not.
TEST(OptimizerTest, CountStarInsideAJoinInputBecomesRowCount) {
  const LogicalNodePtr count = Node(
      AggregateNode{.input = FourFields(11),
                    .aggregates = {AggregateCall{.kind = AggKind::kCountStar, .id = ColumnId{20}}},
                    .span = {}});
  const LogicalPlan plan = Optimized(PlanOver(Node(JoinNode{.kind = JoinKind::kOneRow,
                                                            .left = FourFields(1),
                                                            .right = count,
                                                            .keys = {},
                                                            .residual = {},
                                                            .build = BuildSide::kRight,
                                                            .span = {}})));
  EXPECT_EQ(PositionMismatch(plan), std::nullopt);
  const auto& join = std::get<JoinNode>(*plan.root);
  EXPECT_TRUE(std::holds_alternative<RowCountNode>(*join.right)) << Explain(plan);
  EXPECT_EQ(std::get<ScanNode>(*join.left).fields, (std::vector<int>{0, 1, 2, 3}));

  const LogicalPlan above = Optimized(PlanOver(Node(AggregateNode{
      .input = std::get<ProjectNode>(*ProjectOverJoin(JoinKind::kInner, {}).root).input,
      .aggregates = {AggregateCall{.kind = AggKind::kCountStar, .id = ColumnId{30}}},
      .span = {}})));
  EXPECT_TRUE(std::holds_alternative<AggregateNode>(*above.root)) << Explain(above);
  const auto* join_below = Find<JoinNode>(above.root);
  ASSERT_NE(join_below, nullptr);
  EXPECT_EQ(std::get<ScanNode>(*join_below->left).fields, (std::vector<int>{1})) << "the key";
  EXPECT_EQ(std::get<ScanNode>(*join_below->right).fields, (std::vector<int>{1}));
}

// The rules reach a join's inputs: dependent GROUP BY keys inside the right input are rewritten,
// but not under a Limit above the join (conservative: a probe may stop early), and a Limit moves
// below a Project down to the join, never through it.
TEST(OptimizerTest, RulesReachBothInputsOfAJoin) {
  static const Catalog catalog = MakeCatalog();
  auto grouped = BindSql("SELECT i16, i16 + 1, COUNT(*) FROM t GROUP BY i16, i16 + 1", catalog);
  ASSERT_TRUE(grouped.ok()) << grouped.status().ToString();
  ASSERT_LT(std::to_underlying(OutputIds(*grouped->root).back()), 100U) << "ids below 100";
  BoundColumn right_key = FieldOf(1, 0);  // i16 SMALLINT, like the subplan's first column
  right_key.id = OutputIds(*grouped->root).front();
  right_key.qualifier.clear();
  const LogicalNodePtr join =
      Node(JoinNode{.kind = JoinKind::kSemi,
                    .left = FourFields(101),
                    .right = grouped->root,
                    .keys = {JoinKey{.left = FieldOf(101, 0), .right = right_key}},
                    .residual = {},
                    .build = BuildSide::kRight,
                    .span = {}});
  const LogicalPlan plain = Optimized(PlanOver(join));
  EXPECT_EQ(PositionMismatch(plain), std::nullopt);
  const auto* group = Find<GroupAggregateNode>(plain.root);
  ASSERT_NE(group, nullptr);
  EXPECT_EQ(group->keys.size(), 1U) << Explain(plain);

  const LogicalPlan limited =
      Optimized(PlanOver(Node(LimitNode{.input = join, .limit = 3, .offset = 0, .span = {}})));
  EXPECT_EQ(PositionMismatch(limited), std::nullopt);
  group = Find<GroupAggregateNode>(limited.root);
  ASSERT_NE(group, nullptr);
  EXPECT_EQ(group->keys.size(), 2U) << Explain(limited);

  // Limit(Project(Join)): the Limit moves below the Project and stays above the Join.
  const LogicalPlan project = ProjectOverJoin(JoinKind::kInner, {FieldOf(1, 0)});
  const LogicalPlan moved = Optimized(
      PlanOver(Node(LimitNode{.input = project.root, .limit = 2, .offset = 0, .span = {}})));
  EXPECT_EQ(PositionMismatch(moved), std::nullopt);
  const auto& above = std::get<ProjectNode>(*moved.root);
  const auto& limit = std::get<LimitNode>(*above.input);
  EXPECT_TRUE(std::holds_alternative<JoinNode>(*limit.input)) << Explain(moved);

  // Inside an input: Limit(Project(Scan)) of the right input becomes Project(Limit(Scan)).
  auto limited_right = BindSql("SELECT i16 FROM t LIMIT 3", catalog);
  ASSERT_TRUE(limited_right.ok()) << limited_right.status().ToString();
  right_key.id = OutputIds(*limited_right->root).front();
  const LogicalPlan inner = Optimized(
      PlanOver(Node(JoinNode{.kind = JoinKind::kInner,
                             .left = FourFields(101),
                             .right = limited_right->root,
                             .keys = {JoinKey{.left = FieldOf(101, 0), .right = right_key}},
                             .residual = {},
                             .build = BuildSide::kLeft,
                             .span = {}})));
  EXPECT_EQ(PositionMismatch(inner), std::nullopt);
  const auto& right = std::get<ProjectNode>(*std::get<JoinNode>(*inner.root).right);
  EXPECT_TRUE(std::holds_alternative<LimitNode>(*right.input)) << Explain(inner);
}

// As RulesReadColumnIdsNotPositions, over a join: every position wrong, the same plan.
TEST(OptimizerTest, JoinRulesReadColumnIdsNotPositions) {
  const LogicalPlan bound = ProjectOverJoin(JoinKind::kInner, {FieldOf(11, 3), FieldOf(1, 0)},
                                            {Less(FieldOf(1, 2), FieldOf(11, 2))});
  const LogicalPlan expected = Optimized(bound);
  for (const int position : {0, 999}) {
    const std::function<int(ColumnId, int)> scramble = [position](ColumnId, int) {
      return position;
    };
    const LogicalPlan scrambled{.root = MapReferences{.f = scramble}.Map(bound.root),
                                .output = bound.output};
    const LogicalPlan optimized = Optimized(scrambled);
    EXPECT_EQ(Explain(optimized), Explain(expected));
    EXPECT_EQ(References(optimized), References(expected));
  }
}

TEST(OptimizerTest, EmptyPlanStaysEmpty) {
  const LogicalPlan plan = Optimized(LogicalPlan{});
  EXPECT_EQ(plan.root, nullptr);
  EXPECT_TRUE(plan.output.empty());
}

// The unnesting pass, the first and only fallible step (ADR 0023). It rejects every dependent join
// that neither path fits: kUnsupported at the subquery's span, which the CLI turns into exit code
// 4, never a bind error (1) or an internal error (70). No other rule runs on a rejected plan.
TEST(OptimizerTest, TheUnnestingPassRejectsWhatNeitherPathFits) {
  const SourceSpan span{.offset = 13, .length = 5};
  // Path 2 takes a one-row dependent join, and declines a right input that is not the ungrouped
  // aggregate over a correlation it knows: a bare Scan is not one.
  const auto one_row = Optimize(PlanOver(Node(DependentJoinNode{.kind = JoinKind::kOneRow,
                                                                .left = FourFields(1),
                                                                .right = FourFields(11),
                                                                .span = span})))
                           .status();
  ASSERT_NE(GetSqlError(one_row), nullptr) << one_row.ToString();
  EXPECT_EQ(GetSqlError(one_row)->kind(), SqlErrorDetail::Kind::kUnsupported);
  EXPECT_EQ(GetSqlError(one_row)->span(), span) << "the subquery, not the whole query";
  EXPECT_EQ(one_row.message(),
            "a correlated scalar subquery over a block that is not an ungrouped aggregate over "
            "its correlation is not supported");

  // Path 1 takes a semi, anti or mark one, and declines a right input that is not a block it
  // knows: a bare Scan has no filter of correlated conjuncts. A mark's refusal is an EXISTS's.
  for (const JoinKind kind : {JoinKind::kSemi, JoinKind::kAnti, JoinKind::kMark}) {
    const auto status = Optimize(PlanOver(Node(DependentJoinNode{
                                     .kind = kind,
                                     .left = FourFields(1),
                                     .right = FourFields(11),
                                     .mark = kind == JoinKind::kMark ? ColumnId{90} : kNoColumnId,
                                     .span = span})))
                            .status();
    ASSERT_NE(GetSqlError(status), nullptr) << ToString(kind) << ": " << status.ToString();
    EXPECT_EQ(GetSqlError(status)->kind(), SqlErrorDetail::Kind::kUnsupported);
    EXPECT_EQ(GetSqlError(status)->span(), span);
    EXPECT_EQ(status.message(),
              std::format("a correlated {} over a block that is not a plain FROM and WHERE is not "
                          "supported",
                          kind == JoinKind::kAnti ? "NOT EXISTS" : "EXISTS"));
  }
}

// ---- ADR 0023's Path 1 (roadmap id U2) ----

// A correlated subquery's block as the binder leaves it: the inner Scan under a Compute that
// evaluates the correlated conjuncts and a Filter that tests them, which is where the pass looks.
// `conjuncts` are the PredicateExprs, one per correlated conjunct.
LogicalNodePtr CorrelatedBlockOver(LogicalNodePtr inner, std::vector<ExprPtr> conjuncts,
                                   std::uint32_t first_id) {
  std::vector<ColumnId> ids;
  std::vector<Predicate> predicates;
  for (std::size_t i = 0; i < conjuncts.size(); ++i) {
    ids.push_back(ColumnId{first_id + static_cast<std::uint32_t>(i)});
    predicates.push_back(Predicate{
        .kind = Predicate::Kind::kIsTrue,
        .column = BoundColumn{.id = ids.back(), .name = "c", .type = LogicalType::kBoolean}});
  }
  return Node(FilterNode{
      .input = Node(ComputeNode{
          .input = std::move(inner), .exprs = std::move(conjuncts), .ids = std::move(ids)}),
      .predicates = std::move(predicates)});
}

LogicalNodePtr CorrelatedBlock(std::vector<ExprPtr> conjuncts, std::uint32_t first_id) {
  return CorrelatedBlockOver(FourFields(11), std::move(conjuncts), first_id);
}

// `left <op> right` as the binder writes a correlated conjunct: a PredicateExpr whose operands
// carry the ids and whose own column is operand-local.
ExprPtr Compare(const BoundColumn& left, const BoundColumn& right, CompareOp op,
                Predicate::Kind kind = Predicate::Kind::kCompareColumns) {
  const auto leaf = [](const BoundColumn& c) {
    return std::make_shared<const Expr>(
        Expr{.node = ColumnExpr{.id = c.id}, .type = c.type, .name = c.name});
  };
  return std::make_shared<const Expr>(
      Expr{.node = PredicateExpr{.predicate = Predicate{.kind = kind,
                                                        .column = BoundColumn{},
                                                        .other = BoundColumn{},
                                                        .op = op},
                                 .operands = {leaf(left), leaf(right)}},
           .type = LogicalType::kBoolean,
           .name = "cmp"});
}

// left IS NOT DISTINCT FROM right, as the binder binds it between two columns (ADR 0037's OJ5b).
ExprPtr NotDistinct(const BoundColumn& left, const BoundColumn& right) {
  return Compare(left, right, CompareOp::kEq, Predicate::Kind::kIsNotDistinct);
}

// ADR 0026's C2b and C3: a semi join may build on the side it preserves, the outer one, when the
// subquery's side is estimated at more than `build_side_ratio` hundredths times it -- the shape a
// correlated EXISTS over a large table has. An anti join cannot emit its build rows yet (C2c), so
// it keeps building on the subquery whatever the estimates say.
// The pass rewrites top-down, so the OUTER of two nested dependent joins is rewritten while its
// left input still holds the inner one. Reading a dependent join's rows as unknown therefore left
// that outer join building on its subquery however lopsided it was, and only the inner one ever
// moved -- which is why a query with two correlated subqueries at one level kept the larger of the
// two builds. An estimate now reads through a dependent join to its left input (ADR 0026).
TEST(OptimizerTest, Path1ChoosesASideForTheOuterOfTwoNestedDependentJoins) {
  // 10 outer rows, and a subquery of `inner` rows on each level.
  const auto sides = [](int64_t inner) {
    const LogicalNodePtr nested = Node(DependentJoinNode{
        .kind = JoinKind::kSemi,
        .left = FourFields(1),
        .right = CorrelatedBlockOver(FourFieldsRows(11, inner),
                                     {Compare(FieldOf(11, 1), FieldOf(1, 1), CompareOp::kEq)}, 50),
        .span = {}});
    const arrow::Result<LogicalPlan> plan = Optimize(PlanOver(Node(DependentJoinNode{
        .kind = JoinKind::kSemi,
        .left = nested,
        .right = CorrelatedBlockOver(FourFieldsRows(21, inner),
                                     {Compare(FieldOf(21, 1), FieldOf(1, 1), CompareOp::kEq)}, 60),
        .span = {}})));
    EXPECT_TRUE(plan.ok()) << plan.status().ToString();
    std::vector<BuildSide> out;
    if (!plan.ok()) {
      return out;
    }
    // Outer first, then the inner one it stands on.
    const auto* outer = std::get_if<JoinNode>(plan->root.get());
    EXPECT_NE(outer, nullptr) << Explain(*plan);
    if (outer == nullptr) {
      return out;
    }
    out.push_back(outer->build);
    const auto* inner_join = std::get_if<JoinNode>(outer->left.get());
    EXPECT_NE(inner_join, nullptr) << Explain(*plan);
    if (inner_join != nullptr) {
      out.push_back(inner_join->build);
      // The outer join's own estimate is its left input's, so a join above it would read one too.
      EXPECT_EQ(outer->estimate, std::optional<int64_t>(10)) << Explain(*plan);
    }
    return out;
  };
  // Both levels are lopsided the same way, so both move. Before this, only the inner one did.
  EXPECT_EQ(sides(4000), (std::vector<BuildSide>{BuildSide::kLeft, BuildSide::kLeft}));
  // And neither moves when neither subquery is decisively larger.
  EXPECT_EQ(sides(10), (std::vector<BuildSide>{BuildSide::kRight, BuildSide::kRight}));
}

TEST(OptimizerTest, Path1BuildsOnTheOuterSideOfASemiJoinOverAMuchLargerSubquery) {
  // The outer side is 10 rows; `inner` is the subquery's.
  const auto side = [](JoinKind kind, int64_t inner, int64_t ratio) {
    const arrow::Result<LogicalPlan> plan =
        Optimize(PlanOver(Node(DependentJoinNode{
                     .kind = kind,
                     .left = FourFields(1),
                     .right = CorrelatedBlockOver(
                         FourFieldsRows(11, inner),
                         {Compare(FieldOf(11, 1), FieldOf(1, 1), CompareOp::kEq)}, 50),
                     .mark = kind == JoinKind::kMark ? ColumnId{90} : kNoColumnId,
                     .span = {}})),
                 BindOptions{.build_side_ratio = ratio});
    EXPECT_TRUE(plan.ok()) << plan.status().ToString();
    if (!plan.ok()) {
      return BuildSide::kRight;
    }
    const auto* join = std::get_if<JoinNode>(plan->root.get());
    EXPECT_NE(join, nullptr) << Explain(*plan);
    return join == nullptr ? BuildSide::kRight : join->build;
  };
  // Exactly the ratio is not more than it, so the boundary keeps the side every join had before.
  EXPECT_EQ(side(JoinKind::kSemi, 40, 400), BuildSide::kRight);
  EXPECT_EQ(side(JoinKind::kSemi, 41, 400), BuildSide::kLeft);
  EXPECT_EQ(side(JoinKind::kSemi, 4000, kBuildSideRatio), BuildSide::kLeft);
  // A ratio of 1 builds on the smaller side whenever it is smaller at all (ADR 0022's rule).
  EXPECT_EQ(side(JoinKind::kSemi, 11, 100), BuildSide::kLeft);
  EXPECT_EQ(side(JoinKind::kSemi, 10, 100), BuildSide::kRight) << "a tie keeps the subquery";
  // The subquery being smaller never moves the build: there is nothing to win.
  EXPECT_EQ(side(JoinKind::kSemi, 1, kBuildSideRatio), BuildSide::kRight);
  // An anti join moves by the same rule (ADR 0026's C2c): a correlated NOT EXISTS over a much
  // larger subquery built the whole of it to probe it with far fewer rows, exactly as EXISTS did.
  EXPECT_EQ(side(JoinKind::kAnti, 40, 400), BuildSide::kRight);
  EXPECT_EQ(side(JoinKind::kAnti, 41, 400), BuildSide::kLeft);
  EXPECT_EQ(side(JoinKind::kAnti, 4000, kBuildSideRatio), BuildSide::kLeft);
  EXPECT_EQ(side(JoinKind::kAnti, 1, kBuildSideRatio), BuildSide::kRight);
  // A mark never moves (ADR 0041's decision 13): it marks every outer row, so it probes them.
  EXPECT_EQ(side(JoinKind::kMark, 4000, kBuildSideRatio), BuildSide::kRight);
  EXPECT_EQ(side(JoinKind::kMark, 11, 100), BuildSide::kRight);
  // A null-aware anti join never reaches this rule at all: the pass admits only semi, anti, mark
  // and one-row kinds and refuses a correlated NOT IN outright, so where it still may not build on
  // its left input is HashJoinOperator::Make (exec.HashJoinTest.MisuseIsInvalid).
}

// The pull-up: the block's conjunct becomes the join's key, the dependent join becomes a semi,
// anti or mark join building on the subquery, and the block's own nodes below the filter are kept.
// A mark keeps its id.
TEST(OptimizerTest, Path1PullsACorrelatedEqualityIntoTheJoinKey) {
  for (const JoinKind kind : {JoinKind::kSemi, JoinKind::kAnti, JoinKind::kMark}) {
    const ColumnId mark = kind == JoinKind::kMark ? ColumnId{90} : kNoColumnId;
    // t11.i32 = t1.i32: one type on both sides, so the key needs no cast.
    const LogicalPlan plan = Optimized(PlanOver(Node(DependentJoinNode{
        .kind = kind,
        .left = FourFields(1),
        .right = CorrelatedBlock({Compare(FieldOf(11, 1), FieldOf(1, 1), CompareOp::kEq)}, 50),
        .mark = mark,
        .span = {}})));
    const auto* join = std::get_if<JoinNode>(plan.root.get());
    ASSERT_NE(join, nullptr) << Explain(plan);
    EXPECT_EQ(join->kind, kind);
    EXPECT_EQ(join->mark, mark);
    EXPECT_EQ(join->build, BuildSide::kRight) << "the subquery builds (ADR 0022)";
    ASSERT_EQ(join->keys.size(), 1U) << Explain(plan);
    EXPECT_EQ(join->keys[0].left.id, FieldOf(1, 1).id) << "the outer side";
    EXPECT_EQ(join->keys[0].right.id, FieldOf(11, 1).id) << "the inner side";
    EXPECT_TRUE(join->residual.empty()) << Explain(plan);
    // The block's filter and compute are gone; its scan is the join's right input.
    EXPECT_TRUE(std::holds_alternative<ScanNode>(*join->right)) << Explain(plan);
    EXPECT_EQ(PositionMismatch(plan), std::nullopt) << Explain(plan);
  }
}

TEST(OptimizerTest, CorrelatedMembershipHashesValuesAndSeparatesNullSemantics) {
  for (const JoinKind kind : {JoinKind::kSemi, JoinKind::kAnti}) {
    const JoinKey pair{.left = FieldOf(1, 0), .right = FieldOf(11, 0)};
    const LogicalPlan plan = Optimized(PlanOver(Node(DependentJoinNode{
        .kind = kind,
        .left = FourFields(1),
        .right = CorrelatedBlock({NotDistinct(FieldOf(11, 1), FieldOf(1, 1))}, 50),
        .membership = pair})));
    const auto* join = std::get_if<JoinNode>(plan.root.get());
    ASSERT_NE(join, nullptr) << Explain(plan);
    EXPECT_EQ(join->kind, kind);
    ASSERT_EQ(join->keys.size(), 2U);
    EXPECT_TRUE(join->keys.front().null_equal);
    EXPECT_FALSE(join->keys.back().null_equal);
    EXPECT_TRUE(join->residual.empty());
    if (kind == JoinKind::kAnti) {
      const auto* nulls = std::get_if<JoinNode>(join->left.get());
      ASSERT_NE(nulls, nullptr) << Explain(plan);
      EXPECT_EQ(nulls->kind, JoinKind::kAnti);
      EXPECT_EQ(nulls->keys.size(), 1U);
      EXPECT_EQ(nulls->residual.size(), 1U);
      const auto* groups = std::get_if<GroupAggregateNode>(nulls->right.get());
      ASSERT_NE(groups, nullptr) << Explain(plan);
      EXPECT_EQ(groups->keys.size(), 1U);
      ASSERT_EQ(groups->aggregates.size(), 2U);
      EXPECT_EQ(groups->aggregates[0].kind, AggKind::kCountStar);
      EXPECT_EQ(groups->aggregates[1].kind, AggKind::kCount);
    }
    EXPECT_TRUE(FreeVariables(*plan.root).empty());
    EXPECT_EQ(PositionMismatch(plan), std::nullopt);
  }
}

TEST(OptimizerTest, CorrelatedMembershipKeepsResidualCorrelations) {
  const JoinKey pair{.left = FieldOf(1, 0), .right = FieldOf(11, 0)};
  const LogicalPlan plan = Optimized(PlanOver(Node(DependentJoinNode{
      .kind = JoinKind::kAnti,
      .left = FourFields(1),
      .right = CorrelatedBlock({NotDistinct(FieldOf(11, 1), FieldOf(1, 1)),
                                Compare(FieldOf(11, 2), FieldOf(1, 2), CompareOp::kLt)},
                               50),
      .membership = pair})));
  const auto* join = std::get_if<JoinNode>(plan.root.get());
  ASSERT_NE(join, nullptr) << Explain(plan);
  EXPECT_EQ(join->keys.size(), 1U);
  ASSERT_EQ(join->residual.size(), 2U);
  const auto* membership = std::get_if<BoolExpr>(&join->residual.back()->node);
  ASSERT_NE(membership, nullptr);
  EXPECT_EQ(membership->op, BoolOp::kOr);
  EXPECT_EQ(membership->args.size(), 3U);
  EXPECT_EQ(PositionMismatch(plan), std::nullopt);
}

TEST(OptimizerTest, CorrelatedMembershipRefusesUnimplementedShapes) {
  const Catalog catalog = MakeCatalog();
  for (const char* sql : {"SELECT i16 FROM t WHERE i32 IN (SELECT t.i64 FROM u)",
                          "SELECT i16 FROM t WHERE i32 NOT IN (SELECT i16 FROM u WHERE u.i64 < "
                          "t.i64 GROUP BY i16)"}) {
    SCOPED_TRACE(sql);
    auto bound = BindSql(sql, catalog);
    ASSERT_TRUE(bound.ok()) << bound.status();
    auto optimized = Optimize(*bound);
    ASSERT_FALSE(optimized.ok());
    const auto detail = GetSqlError(optimized.status());
    ASSERT_NE(detail, nullptr) << optimized.status();
    EXPECT_EQ(detail->kind(), SqlErrorDetail::Kind::kUnsupported);
    EXPECT_FALSE(testing::SpanText(sql, optimized.status()).empty());
  }
}

TEST(OptimizerTest, RiskyMembershipRequiresAnExactBoundedDomain) {
  const Catalog catalog = MakeCatalog();
  for (const std::string_view outer :
       {"FROM t WHERE EXISTS (SELECT 1 FROM ok WHERE ok.i16 = t.i16) AND ",
        "FROM (SELECT i16, i32 FROM t LIMIT 1) t WHERE "}) {
    for (const bool grouped : {false, true}) {
      for (const bool risky : {false, true}) {
        const std::string_view risky_item =
            grouped ? "CAST(MAX(u.i64) AS SMALLINT)" : "MAX(CAST(u.i64 AS SMALLINT))";
        const std::string sql = std::format(
            "SELECT t.i16 {} t.i32 IN (SELECT {} FROM u WHERE u.i16 = t.i16 {})", outer,
            risky ? risky_item : "MAX(CAST(u.i16 AS BIGINT))", grouped ? "GROUP BY u.i16" : "");
        SCOPED_TRACE(sql);
        const auto bound = BindSql(sql, catalog);
        ASSERT_TRUE(bound.ok()) << bound.status();
        const auto optimized = Optimize(*bound);
        if (!risky) {
          ASSERT_TRUE(optimized.ok()) << optimized.status();
          EXPECT_EQ(PositionMismatch(*optimized), std::nullopt);
          continue;
        }
        ASSERT_FALSE(optimized.ok());
        const auto detail = GetSqlError(optimized.status());
        ASSERT_NE(detail, nullptr) << optimized.status();
        EXPECT_EQ(detail->kind(), SqlErrorDetail::Kind::kUnsupported);
        EXPECT_EQ(testing::SpanText(sql, optimized.status()), "IN");
        EXPECT_TRUE(optimized.status().message().contains("exact outer domain"));
      }
    }
  }
}

// A correlated IS NOT DISTINCT FROM is a key too, NULL-equal (ADR 0037's OJ5b): an outer row whose
// column is NULL has the inner rows whose column is NULL. Next to an `=` correlation each key keeps
// its own comparison; IS DISTINCT FROM is a residual.
TEST(OptimizerTest, Path1KeysANullEqualCorrelationNullEqual) {
  for (const JoinKind kind : {JoinKind::kSemi, JoinKind::kAnti, JoinKind::kMark}) {
    const LogicalPlan plan = Optimized(PlanOver(Node(DependentJoinNode{
        .kind = kind,
        .left = FourFields(1),
        .right = CorrelatedBlock(
            {NotDistinct(FieldOf(11, 1), FieldOf(1, 1)),
             Compare(FieldOf(11, 2), FieldOf(1, 2), CompareOp::kEq),
             Compare(FieldOf(11, 0), FieldOf(1, 0), CompareOp::kEq, Predicate::Kind::kIsDistinct)},
            50),
        .mark = kind == JoinKind::kMark ? ColumnId{90} : kNoColumnId,
        .span = {}})));
    const auto* join = std::get_if<JoinNode>(plan.root.get());
    ASSERT_NE(join, nullptr) << Explain(plan);
    ASSERT_EQ(join->keys.size(), 2U) << Explain(plan);
    EXPECT_EQ(join->keys[0].left.id, FieldOf(1, 1).id);
    EXPECT_TRUE(join->keys[0].null_equal) << Explain(plan);
    EXPECT_EQ(join->keys[1].left.id, FieldOf(1, 2).id);
    EXPECT_FALSE(join->keys[1].null_equal) << Explain(plan);
    EXPECT_EQ(join->residual.size(), 1U) << "IS DISTINCT FROM: " << Explain(plan);
    EXPECT_TRUE(Explain(plan).contains("IS NOT DISTINCT FROM")) << Explain(plan);
    EXPECT_EQ(PositionMismatch(plan), std::nullopt) << Explain(plan);
  }
}

// A conjunct that reads both sides and is no key becomes a residual, evaluated over the candidate
// pairs. With a hash key, the residual only sees the pairs matched by it.
TEST(OptimizerTest, Path1MakesANonEqualityAResidual) {
  const LogicalPlan plan = Optimized(PlanOver(Node(DependentJoinNode{
      .kind = JoinKind::kSemi,
      .left = FourFields(1),
      .right = CorrelatedBlock({Compare(FieldOf(11, 1), FieldOf(1, 1), CompareOp::kEq),
                                Compare(FieldOf(11, 2), FieldOf(1, 2), CompareOp::kLt)},
                               50),
      .span = {}})));
  const auto* join = std::get_if<JoinNode>(plan.root.get());
  ASSERT_NE(join, nullptr) << Explain(plan);
  EXPECT_EQ(join->keys.size(), 1U);
  EXPECT_EQ(join->residual.size(), 1U) << Explain(plan);
  EXPECT_EQ(PositionMismatch(plan), std::nullopt) << Explain(plan);
}

// Sides of two types are cast to their common one, each on its own side of the join, as ADR 0022's
// keys are: ResolvePositions requires a key's two sides to have one type.
TEST(OptimizerTest, Path1CastsAKeyOfTwoTypes) {
  // t11.i16 is SMALLINT and t1.i32 is INTEGER, so both become INTEGER.
  const LogicalPlan plan = Optimized(PlanOver(Node(DependentJoinNode{
      .kind = JoinKind::kSemi,
      .left = FourFields(1),
      .right = CorrelatedBlock({Compare(FieldOf(11, 0), FieldOf(1, 1), CompareOp::kEq)}, 50),
      .span = {}})));
  const auto* join = std::get_if<JoinNode>(plan.root.get());
  ASSERT_NE(join, nullptr) << Explain(plan);
  ASSERT_EQ(join->keys.size(), 1U) << Explain(plan);
  EXPECT_EQ(join->keys[0].left.type, join->keys[0].right.type) << "one type on both sides";
  EXPECT_EQ(join->keys[0].right.type, LogicalType::kInteger);
  // The cast is computed on the inner side, above the scan.
  EXPECT_TRUE(std::holds_alternative<ComputeNode>(*join->right)) << Explain(plan);
  EXPECT_EQ(PositionMismatch(plan), std::nullopt) << Explain(plan);
}

// An outer-only conjunct is a residual, in every polarity. For an anti join that is required:
// where the conjunct is false or NULL the subquery has no row, so NOT EXISTS must keep the outer
// row, which a filter on the outer rows would drop; a mark (ADR 0041's SQ8) must keep that row too,
// marked FALSE. For a semi join a residual gives the same answer as the filter ADR 0023 suggests,
// and keeps the join's output columns, which a computed probe-side column would widen.
TEST(OptimizerTest, Path1MakesAnOuterOnlyConjunctAResidual) {
  for (const JoinKind kind : {JoinKind::kSemi, JoinKind::kAnti, JoinKind::kMark}) {
    const bool mark = kind == JoinKind::kMark;
    const LogicalPlan plan = Optimized(PlanOver(Node(DependentJoinNode{
        .kind = kind,
        .left = FourFields(1),
        .right = CorrelatedBlock({Compare(FieldOf(11, 1), FieldOf(1, 1), CompareOp::kEq),
                                  Compare(FieldOf(1, 2), FieldOf(1, 3), CompareOp::kLt)},
                                 50),
        .mark = mark ? ColumnId{90} : kNoColumnId,
        .span = {}})));
    const auto* join = std::get_if<JoinNode>(plan.root.get());
    ASSERT_NE(join, nullptr) << Explain(plan);
    EXPECT_EQ(join->keys.size(), 1U) << Explain(plan);
    EXPECT_EQ(join->residual.size(), 1U) << ToString(kind) << ": " << Explain(plan);
    EXPECT_TRUE(std::holds_alternative<ScanNode>(*join->left))
        << "no filter and no compute on the outer side: " << Explain(plan);
    EXPECT_EQ(PositionMismatch(plan), std::nullopt) << Explain(plan);
    // The pass keeps the plan's output columns, which a probe-side computed column would widen: a
    // mark's are the outer ones and the mark.
    EXPECT_EQ(OutputIds(*plan.root).size(), mark ? 5U : 4U) << Explain(plan);
  }
}

TEST(OptimizerTest, Path1UsesANestedLoopForExistenceWithoutAKey) {
  for (const JoinKind kind : {JoinKind::kSemi, JoinKind::kAnti, JoinKind::kMark}) {
    const LogicalPlan plan = Optimized(PlanOver(Node(DependentJoinNode{
        .kind = kind,
        .left = FourFields(1),
        .right = CorrelatedBlock({Compare(FieldOf(11, 1), FieldOf(1, 1), CompareOp::kLt)}, 50),
        .mark = kind == JoinKind::kMark ? ColumnId{90} : kNoColumnId,
        .span = {}})));
    const auto* join = std::get_if<JoinNode>(plan.root.get());
    ASSERT_NE(join, nullptr) << Explain(plan);
    EXPECT_EQ(join->kind, kind);
    EXPECT_TRUE(join->keys.empty());
    EXPECT_EQ(join->residual.size(), 1U);
    EXPECT_EQ(PositionMismatch(plan), std::nullopt);
  }
}

// ---- ADR 0023's Path 2 (roadmap id U3) ----

// An ungrouped-aggregate block over the correlated filter, as the binder leaves it.
LogicalNodePtr ScalarBlock(std::vector<ExprPtr> conjuncts, AggKind kind, std::uint32_t first_id) {
  const ColumnId value{first_id + 90};
  return Node(AggregateNode{
      .input = CorrelatedBlock(std::move(conjuncts), first_id),
      .aggregates = {AggregateCall{
          .kind = kind, .arg = FieldOf(11, 2), .type = LogicalType::kBigInt, .id = value}}});
}

// A plan over a dependent join as a real query has it: a Project of the outer columns on top, so
// the plan's output does not change when Path 2 adds the group's key columns to the join's own.
// Over a one-row dependent join, `consumer` puts the comparison a scalar subquery stands in above
// it, `value <op> 0`. Its default, `value > 0`, rejects the NULL a SUM, AVG, MIN or MAX has over no
// rows: decision 20's proof then joins back INNER, as for the SQL these plans stand for. Without a
// consumer nothing reads the value and the join back is LEFT (ADR 0041's SQ6).
LogicalPlan PlanOverJoin(LogicalNodePtr join, std::uint32_t outer_first,
                         std::optional<CompareOp> consumer = CompareOp::kGt) {
  if (const auto* dependent = std::get_if<DependentJoinNode>(join.get());
      consumer.has_value() && dependent != nullptr && Traits(dependent->kind).one_row) {
    const std::vector<ColumnId> values = OutputIds(*dependent->right);
    if (!values.empty()) {
      join = Node(FilterNode{
          .input = std::move(join),
          .predicates = {Predicate{
              .kind = Predicate::Kind::kCompare,
              .column =
                  BoundColumn{.id = values.front(), .name = "v", .type = LogicalType::kBigInt},
              .op = *consumer,
              .constant = Constant{.type = LogicalType::kBigInt, .value = Int128{0}}}},
          .span = {}});
    }
  }
  ProjectNode project{.input = std::move(join), .columns = {}, .constants = {}, .ids = {}};
  for (int field = 0; field < 4; ++field) {
    BoundColumn column = FieldOf(outer_first, field);
    project.ids.push_back(column.id);
    project.columns.push_back(std::move(column));
  }
  return PlanOver(Node(std::move(project)));
}

// The join below the plan's Project: below the consumer Filter PlanOverJoin puts there, and below
// the Computes a LEFT join back defines its values in.
const JoinNode* JoinUnder(const LogicalPlan& plan) {
  const auto* project = std::get_if<ProjectNode>(plan.root.get());
  if (project == nullptr) {
    return nullptr;
  }
  const LogicalNode* node = project->input.get();
  while (std::holds_alternative<FilterNode>(*node) || std::holds_alternative<ComputeNode>(*node)) {
    node = InputsOf(*node).front().get();
  }
  return std::get_if<JoinNode>(node);
}

// The rewrite: the aggregation groups by the inner equivalent, the dependent join becomes an inner
// join keyed on it, and the block's correlated filter is gone.
TEST(OptimizerTest, Path2GroupsByTheInnerEquivalent) {
  const LogicalPlan plan = Optimized(PlanOverJoin(
      Node(DependentJoinNode{
          .kind = JoinKind::kOneRow,
          .left = FourFields(1),
          .right = ScalarBlock({Compare(FieldOf(11, 1), FieldOf(1, 1), CompareOp::kEq)},
                               AggKind::kMin, 50),
          .span = {}}),
      1));
  const auto* join = JoinUnder(plan);
  ASSERT_NE(join, nullptr) << Explain(plan);
  EXPECT_EQ(join->kind, JoinKind::kInner);
  EXPECT_EQ(join->build, BuildSide::kRight);
  ASSERT_EQ(join->keys.size(), 1U) << Explain(plan);
  EXPECT_EQ(join->keys[0].left.id, FieldOf(1, 1).id) << "the outer column";
  const auto* grouped = std::get_if<GroupAggregateNode>(join->right.get());
  ASSERT_NE(grouped, nullptr) << Explain(plan);
  ASSERT_EQ(grouped->keys.size(), 1U);
  EXPECT_EQ(grouped->keys[0].id, FieldOf(11, 1).id) << "the inner equivalent";
  EXPECT_EQ(join->keys[0].right.id, grouped->key_ids[0]) << "the group's output, not its input";
  EXPECT_TRUE(std::holds_alternative<ScanNode>(*grouped->input))
      << "the correlated filter is gone: " << Explain(plan);
  EXPECT_EQ(PositionMismatch(plan), std::nullopt) << Explain(plan);
}

// ---- ADR 0023's semi-join reduction ----

// A scalar block whose inner relation holds `rows`, so that the gate's ratio can be set: it fires
// only where the aggregation's own input is at least kLeastRestriction times the outer side.
LogicalNodePtr ScalarBlockRows(std::vector<ExprPtr> conjuncts, std::uint32_t first_id,
                               std::optional<int64_t> rows, std::uint32_t inner_first = 11) {
  const ColumnId value{first_id + 90};
  return Node(AggregateNode{
      .input = CorrelatedBlockOver(
          Node(ScanNode{
              .table = std::make_shared<testing::FakeTable>(testing::AllTypesSchema(), rows),
              .table_name = "t" + std::to_string(inner_first),
              .fields = {0, 1, 2, 3},
              .ids = {ColumnId{inner_first}, ColumnId{inner_first + 1}, ColumnId{inner_first + 2},
                      ColumnId{inner_first + 3}},
              .span = {}}),
          std::move(conjuncts), first_id),
      .aggregates = {AggregateCall{.kind = AggKind::kMin,
                                   .arg = FieldOf(inner_first, 2),
                                   .type = LogicalType::kBigInt,
                                   .id = value}}});
}

// The nodes of a plan, counted: what an unbounded clone shows up in.
std::size_t NodeCount(const LogicalNodePtr& node) {
  if (node == nullptr) {
    return 0;
  }
  std::size_t count = 1;
  for (const LogicalNodePtr& input : InputsOf(*node)) {
    count += NodeCount(input);
  }
  return count;
}

// Path 2's plan with an outer side of `outer` rows and an inner one of `inner`.
LogicalPlan Path2Plan(std::vector<ExprPtr> conjuncts, int64_t outer, std::optional<int64_t> inner) {
  return Optimized(
      PlanOverJoin(Node(DependentJoinNode{.kind = JoinKind::kOneRow,
                                          .left = FourFieldsRows(1, outer),
                                          .right = ScalarBlockRows(std::move(conjuncts), 50, inner),
                                          .span = {}}),
                   1));
}

// Path 2 groups its right input. When it probes those groups, the join may read them
// through the consumer's comparison on the aggregate result.
const GroupAggregateNode* ScalarGroupUnder(const LogicalPlan& plan) {
  const auto* join = JoinUnder(plan);
  if (join == nullptr) {
    return nullptr;
  }
  const auto* filter = std::get_if<FilterNode>(join->right.get());
  const auto* group =
      std::get_if<GroupAggregateNode>(filter != nullptr ? filter->input.get() : join->right.get());
  if (group != nullptr && filter != nullptr) {
    EXPECT_EQ(join->kind, JoinKind::kInner);
    EXPECT_EQ(join->build, BuildSide::kLeft);
    EXPECT_EQ(filter->predicates.size(), 1U);
    for (const auto& p : filter->predicates) {
      EXPECT_TRUE(p.kind == Predicate::Kind::kCompare && p.column &&
                  std::ranges::contains(group->aggregates, p.column->id, &AggregateCall::id))
          << Explain(plan);
    }
  }
  return group;
}

// The restriction below the group aggregate, or nullptr where the gate refused.
const JoinNode* RestrictionUnder(const LogicalPlan& plan) {
  const auto* group = ScalarGroupUnder(plan);
  return group == nullptr ? nullptr : std::get_if<JoinNode>(group->input.get());
}

// The reduction the ADR defers under its own name: the aggregation's input restricted to the rows
// whose correlated keys the outer side binds. A semi join, which cannot multiply its probe's rows,
// building on its right input (ADR 0022) so that the outer side is the build whatever the
// estimates say, and with one key per correlated column so that no correlation is dropped.
TEST(OptimizerTest, TheSemiJoinReductionRestrictsTheAggregatesInput) {
  const LogicalPlan plan = Path2Plan({Compare(FieldOf(11, 1), FieldOf(1, 1), CompareOp::kEq),
                                      Compare(FieldOf(11, 2), FieldOf(1, 2), CompareOp::kEq)},
                                     10, 1000);
  const auto* restriction = RestrictionUnder(plan);
  ASSERT_NE(restriction, nullptr) << Explain(plan);
  EXPECT_EQ(restriction->kind, JoinKind::kSemi);
  EXPECT_EQ(restriction->build, BuildSide::kRight) << "the outer side is the build";
  ASSERT_EQ(restriction->keys.size(), 2U) << Explain(plan);
  EXPECT_EQ(restriction->keys[0].left.id, FieldOf(11, 1).id) << "the inner column it groups by";
  EXPECT_EQ(restriction->keys[1].left.id, FieldOf(11, 2).id);
  EXPECT_TRUE(std::holds_alternative<ScanNode>(*restriction->left))
      << "its probe is the aggregation's own input: " << Explain(plan);

  // The domain is a clone, so its keys are columns of neither the outer side nor the inner one: the
  // same node under both the join and the restriction would be a column defined twice.
  const std::vector<ColumnId> outer = OutputIds(*FourFieldsRows(1, 10));
  for (const JoinKey& key : restriction->keys) {
    EXPECT_EQ(std::ranges::find(outer, key.right.id), outer.end())
        << "the restriction keys on the clone, not on the outer side itself";
  }
  EXPECT_EQ(PositionMismatch(plan), std::nullopt) << Explain(plan);
}

TEST(OptimizerTest, BuildsOnThePreservedSideForCorrelatedCountsAndKeepsTheOriginalForRetry) {
  // The seven outer rows restrict a grouped scan of 100 rows. A left build emits
  // unmatched rows last, which LIMIT can observe even after a sort with ties.
  const auto catalog = MakeCatalog();
  for (const auto& [sql, reuse] : {
           std::pair{"SELECT (SELECT COUNT(m.i32) FROM t m WHERE m.i16=o.i16) FROM ok o "
                     "ORDER BY o.i16",
                     true},
           std::pair{"SELECT (SELECT COUNT(m.i32) FROM t m WHERE m.i16=o.i16) FROM ok o "
                     "ORDER BY o.s",
                     false},
           std::pair{"SELECT (SELECT COUNT(m.s) FROM t m WHERE m.i16=o.i16) FROM ok o", true},
           std::pair{"SELECT 'tag', (SELECT COUNT(*) FROM t m WHERE m.i16=o.i16) FROM ok o", false},
           std::pair{"SELECT CASE WHEN o.i16=7 THEN 'a' ELSE 'b' END, "
                     "(SELECT COUNT(*) FROM t m WHERE m.i16=o.i16) FROM ok o",
                     false},
           std::pair{"SELECT COUNT(*) FROM ok o WHERE "
                     "(SELECT COUNT(*) FROM t m WHERE m.i16=o.i16) = 0",
                     true},
           std::pair{"SELECT COUNT(*) FROM ok o WHERE o.i16 < "
                     "(SELECT COUNT(*) FROM t m WHERE m.i16=o.i16)",
                     true},
           std::pair{"SELECT (SELECT COUNT(*) FROM t m WHERE m.i16=o.i16) FROM ok o LIMIT 1",
                     false},
           std::pair{"SELECT (SELECT COUNT(m.i32) FROM t m WHERE m.i16=o.i16) FROM ok o "
                     "ORDER BY o.i16 LIMIT 1 OFFSET 1",
                     false},
           std::pair{"SELECT (SELECT MAX(m.i32) FROM t m WHERE m.i16=o.i16) FROM ok o", false},
           std::pair{"SELECT (SELECT COUNT(DISTINCT m.i32) FROM t m WHERE m.i16=o.i16) "
                     "FROM ok o",
                     false},
       }) {
    SCOPED_TRACE(sql);
    auto options = DPccp();
    options.memory_limit = 1'000'000;
    const auto bound = BindSql(sql, catalog, options);
    ASSERT_TRUE(bound.ok()) << bound.status();
    LogicalPlan fallback;
    testing::TraceRecorder events;
    PlannerTrace trace(events);
    options.trace = &trace;
    trace.Start();
    const auto plan = Optimize(*bound, options, &fallback);
    trace.Finish(plan.ok());
    ASSERT_TRUE(plan.ok()) << plan.status();
    const auto* join = testing::FirstJoin(*plan);
    ASSERT_NE(join, nullptr) << Explain(*plan);
    EXPECT_EQ(join->kind, JoinKind::kLeft);
    EXPECT_EQ(join->build, reuse ? BuildSide::kLeft : BuildSide::kRight) << Explain(*plan);
    EXPECT_EQ(CanReuseMembershipBuild(*join), reuse);
    EXPECT_EQ(events.Find("membership_build", "preserved_count") != nullptr, reuse);
    EXPECT_EQ(PositionMismatch(*plan), std::nullopt);
    if (reuse) {
      const auto* retry = testing::FirstJoin(fallback);
      ASSERT_NE(retry, nullptr);
      EXPECT_EQ(retry->kind, JoinKind::kLeft);
      EXPECT_EQ(retry->build, BuildSide::kRight);
      EXPECT_EQ(OutputIds(*fallback.root), OutputIds(*plan->root));
      EXPECT_EQ(PositionMismatch(fallback), std::nullopt);
    }
  }
}

TEST(OptimizerTest, PricesCorrelatedCountBuildsByRetainedWidthAndDistinctKeys) {
  // The key appears through an alias. With one group per key, an eight-byte
  // payload replaces a BIGINT count. Extra columns or repeated rows cost more.
  // The narrow build takes 100 * (10 + 32) bytes and two 64-bit match words.
  for (const auto& [payload, outer_keys, inner_keys, limit, reason] :
       {std::tuple{"o.i64", 100, 500, 4216, "preserved_count"},
        std::tuple{"o.i64", 100, 500, 4215, "over_budget"},
        std::tuple{"o.i64, o.i32", 100, 500, 10000, "larger_payload"},
        std::tuple{"o.i64", 2, 500, 10000, "larger_payload"},
        std::tuple{"o.i64", 100, 2, 10000, "larger_payload"}}) {
    SCOPED_TRACE(std::format("{} outer keys {}, inner keys {}, limit {}", payload, outer_keys,
                             inner_keys, limit));
    auto catalog = MakeCatalog();
    const auto outer = std::make_shared<testing::FakeTable>(testing::AllTypesSchema(), 100);
    const auto inner = std::make_shared<testing::FakeTable>(testing::AllTypesSchema(), 500);
    outer->WithDistinctCount(0, 0, outer_keys);
    inner->WithDistinctCount(0, 0, inner_keys);
    ASSERT_TRUE(catalog.Register("bindings", outer).ok());
    ASSERT_TRUE(catalog.Register("details", inner).ok());
    const auto bound =
        BindSql(std::format("SELECT {}, (SELECT COUNT(*) FROM details d WHERE d.i16=o.k) "
                            "FROM (SELECT i16 AS k, i32, i64 FROM bindings) o",
                            payload),
                catalog);
    ASSERT_TRUE(bound.ok()) << bound.status();
    testing::TraceRecorder events;
    PlannerTrace trace(events);
    BindOptions options;
    options.trace = &trace;
    options.memory_limit = limit;
    trace.Start();
    const auto plan = Optimized(*bound, options);
    trace.Finish(true);
    const auto* join = testing::FirstJoin(plan);
    ASSERT_NE(join, nullptr) << Explain(plan);
    EXPECT_EQ(join->kind, JoinKind::kLeft);
    const bool reuse = std::string_view(reason) == "preserved_count";
    EXPECT_EQ(join->build, reuse ? BuildSide::kLeft : BuildSide::kRight) << Explain(plan);
    const auto* event = events.Find("membership_build", reason);
    ASSERT_NE(event, nullptr);
    EXPECT_EQ(testing::Fact(*event, "groups"), std::min(outer_keys, inner_keys));
    EXPECT_EQ(PositionMismatch(plan), std::nullopt);
  }
}

TEST(OptimizerTest, PricesCorrelatedCountGroupsAfterKeyFilters) {
  auto catalog = MakeCatalog();
  const auto outer = std::make_shared<testing::FakeTable>(testing::AllTypesSchema(), 10000);
  outer->WithDistinctCount(0, 0, 100);
  ASSERT_TRUE(catalog.Register("bindings", outer).ok());
  ASSERT_TRUE(catalog
                  .Register("details",
                            std::make_shared<testing::FakeTable>(testing::AllTypesSchema(), 50000))
                  .ok());
  for (const auto& [filter, groups] : {std::pair{"= 7", 1}, std::pair{"IN (7, 9)", 2}}) {
    SCOPED_TRACE(filter);
    const auto bound =
        BindSql(std::format("SELECT o.i64, (SELECT COUNT(*) FROM details d WHERE d.i16=o.k) "
                            "FROM (SELECT i16 AS k, i64 FROM bindings WHERE i16 {}) o",
                            filter),
                catalog);
    ASSERT_TRUE(bound.ok()) << bound.status();
    testing::TraceRecorder events;
    PlannerTrace trace(events);
    trace.Start();
    const auto plan = Optimized(*bound, {.trace = &trace});
    trace.Finish(true);
    const auto* join = testing::FirstJoin(plan);
    ASSERT_NE(join, nullptr);
    EXPECT_EQ(join->build, BuildSide::kRight) << Explain(plan);
    const auto* event = events.Find("membership_build", "larger_payload");
    ASSERT_NE(event, nullptr);
    EXPECT_EQ(testing::Fact(*event, "groups"), groups);
    EXPECT_EQ(testing::Fact(*event, "rows"), groups * 100);
  }
}

TEST(OptimizerTest, InnerKeyFiltersCapCorrelatedCountGroupsWithoutReducingOuterRows) {
  auto catalog = MakeCatalog();
  const auto details = std::make_shared<testing::FakeTable>(testing::AllTypesSchema(), 500);
  details->WithDistinctCount(0, 0, 500);
  ASSERT_TRUE(catalog.Register("details", details).ok());
  // All 100 bindings must survive. Only a predicate on the grouping key
  // bounds the number of counts available to match them.
  for (const auto& [subquery, groups] : {
           std::pair{"SELECT COUNT(*) FROM details d WHERE d.i16=o.i16 AND d.i16=7", 1},
           std::pair{"SELECT COUNT(d.v) FROM (SELECT i32+1 AS v, i16 AS k FROM details "
                     "WHERE i16 IN (7,9)) d WHERE d.k=o.i16",
                     2},
           std::pair{"SELECT COUNT(*) FROM details d WHERE d.i16=o.i16 AND d.i32=7", 100},
       }) {
    SCOPED_TRACE(subquery);
    const auto bound = BindSql(std::format("SELECT o.i64, ({}) FROM t o", subquery), catalog);
    ASSERT_TRUE(bound.ok()) << bound.status();
    testing::TraceRecorder events;
    PlannerTrace trace(events);
    trace.Start();
    const auto plan = Optimized(*bound, {.trace = &trace});
    trace.Finish(true);
    const auto* join = testing::FirstJoin(plan);
    ASSERT_NE(join, nullptr);
    const bool reuse = groups == 100;
    EXPECT_EQ(join->build, reuse ? BuildSide::kLeft : BuildSide::kRight) << Explain(plan);
    const auto* event =
        events.Find("membership_build", reuse ? "preserved_count" : "larger_payload");
    ASSERT_NE(event, nullptr) << Explain(plan);
    EXPECT_EQ(testing::Fact(*event, "groups"), groups);
    EXPECT_EQ(testing::Fact(*event, "rows"), 100);
    EXPECT_EQ(PositionMismatch(plan), std::nullopt);
  }
}

// **Stacked rewrites may not multiply the plan.** The pass is top-down, so a dependent join still
// in this one's left input is one the rewrite has not reached; cloning it would duplicate a rewrite
// that clones in turn, and k stacked correlated subqueries would cost 2^k nodes. Measured before
// the condition that forbids it, on a query of k conjuncts over one correlation: 1,533 plan lines
// at k=8 and 24,573 at k=12, where planning alone took 1.3 s.
//
// So each rewrite of a stack clones the base below it, which holds no dependent join (ADR 0041's
// SQ6): every join of the chain is restricted, and the plan grows by a constant per rewrite.
TEST(OptimizerTest, TheSemiJoinReductionClonesTheBaseBelowAStack) {
  const auto two_keys = [](std::uint32_t inner) {
    return std::vector<ExprPtr>{Compare(FieldOf(inner, 1), FieldOf(1, 1), CompareOp::kEq),
                                Compare(FieldOf(inner, 2), FieldOf(1, 2), CompareOp::kEq)};
  };
  // k one-row dependent joins stacked on the same outer side, each over a block of its own.
  const auto stack = [&two_keys](std::uint32_t k) {
    LogicalNodePtr node = FourFieldsRows(1, 10);
    for (std::uint32_t i = 0; i < k; ++i) {
      node = Node(DependentJoinNode{
          .kind = JoinKind::kOneRow,
          .left = node,
          .right = ScalarBlockRows(two_keys(11 + (10 * i)), 50 + (100 * i), 1000, 11 + (10 * i)),
          .span = {}});
    }
    return Optimized(PlanOverJoin(node, 1));
  };
  const auto semi_joins = [](const LogicalNodePtr& node) {
    std::size_t found = 0;
    const auto walk = [&found](const LogicalNodePtr& n, const auto& self) -> void {
      if (n == nullptr) {
        return;
      }
      if (const auto* join = std::get_if<JoinNode>(n.get());
          join != nullptr && join->kind == JoinKind::kSemi) {
        ++found;
      }
      for (const LogicalNodePtr& input : InputsOf(*n)) {
        self(input, self);
      }
    };
    walk(node, walk);
    return found;
  };
  const LogicalPlan one = stack(1);
  const LogicalPlan two = stack(2);
  const LogicalPlan eight = stack(8);
  for (const LogicalPlan* plan : {&one, &two, &eight}) {
    EXPECT_EQ(PositionMismatch(*plan), std::nullopt) << Explain(*plan);
  }
  // One restriction per rewrite, each over a clone of the base alone.
  EXPECT_EQ(semi_joins(one.root), 1U) << Explain(one);
  EXPECT_EQ(semi_joins(two.root), 2U) << Explain(two);
  EXPECT_EQ(semi_joins(eight.root), 8U) << Explain(eight);
  EXPECT_LT(NodeCount(eight.root), NodeCount(one.root) * 8 * 2)
      << "a stacked rewrite costs a constant, not a factor: " << Explain(eight);
}

TEST(OptimizerTest, TheSemiJoinReductionReplaysAWidenedOuterKeyBelowAStack) {
  auto catalog = MakeCatalog();
  auto facts = std::make_shared<testing::FakeTable>(testing::AllTypesSchema(), 250'000);
  ASSERT_TRUE(catalog.Register("facts", std::move(facts)).ok());
  const auto bound = BindSql(
      "SELECT o.i16, (SELECT COUNT(*) FROM t AS a WHERE a.i16 = o.i16), "
      "(SELECT COUNT(*) FROM facts AS b WHERE b.i32 IS NOT DISTINCT FROM o.i16) FROM t AS o",
      catalog);
  ASSERT_TRUE(bound.ok()) << bound.status().ToString();
  const LogicalPlan plan = Optimized(*bound);
  const auto* restriction = RestrictionUnder(plan);
  ASSERT_NE(restriction, nullptr) << Explain(plan);
  ASSERT_EQ(restriction->kind, JoinKind::kSemi);
  ASSERT_EQ(restriction->keys.size(), 1U);
  EXPECT_TRUE(restriction->keys.front().null_equal);
  const auto* domain = std::get_if<ComputeNode>(restriction->right.get());
  ASSERT_NE(domain, nullptr) << Explain(plan);
  ASSERT_EQ(domain->ids.size(), 1U);
  EXPECT_EQ(domain->ids.front(), restriction->keys.front().right.id);
  EXPECT_TRUE(std::holds_alternative<ScanNode>(*domain->input)) << Explain(plan);
  EXPECT_EQ(PositionMismatch(plan), std::nullopt);
}

// Exercise the scalar rewrite through binding, including which combinations must report
// an unsupported correlation before an expression can run on an unmatched row.
void CheckScalarRewrite(const Catalog& catalog, std::string_view sql, bool accepted) {
  SCOPED_TRACE(sql);
  const auto bound = BindSql(sql, catalog);
  ASSERT_TRUE(bound.ok()) << bound.status();
  const auto plan = Optimize(*bound);
  if (accepted) {
    ASSERT_TRUE(plan.ok()) << plan.status();
    EXPECT_EQ(PositionMismatch(*plan), std::nullopt);
    EXPECT_EQ(Explain(*plan).find("DependentJoin"), std::string::npos);
  } else {
    ASSERT_FALSE(plan.ok()) << Explain(*plan);
    const auto error = GetSqlError(plan.status());
    ASSERT_NE(error, nullptr) << plan.status();
    EXPECT_EQ(error->kind(), SqlErrorDetail::Kind::kUnsupported);
  }
}

TEST(OptimizerTest, OuterScalarConditionFiltersOnlyAnEmptyRejectingConsumer) {
  const auto catalog = MakeCatalog();
  const std::string scalar = "(SELECT COUNT(*) FROM u WHERE u.i32 = t.i32 AND t.i16 > 0)";
  for (const auto& [consumer, expected] :
       {std::pair{" > 0", JoinKind::kInner}, std::pair{" = 0", JoinKind::kLeft}}) {
    const auto bound =
        BindSql(std::format("SELECT t.i64 FROM t WHERE {}{}", scalar, consumer), catalog);
    ASSERT_TRUE(bound.ok()) << bound.status();
    const auto plan = Optimize(*bound);
    ASSERT_TRUE(plan.ok()) << plan.status();
    const auto* join = Find<JoinNode>(plan->root);
    ASSERT_NE(join, nullptr) << Explain(*plan);
    EXPECT_EQ(join->kind, expected) << Explain(*plan);
    EXPECT_EQ(Find<FilterNode>(join->left) != nullptr, expected == JoinKind::kInner);
    const auto* group = Find<GroupAggregateNode>(join->right);
    ASSERT_NE(group, nullptr) << Explain(*plan);
    EXPECT_EQ(group->keys.size(), 1U);
    EXPECT_EQ(PositionMismatch(*plan), std::nullopt);
  }
}

TEST(OptimizerTest, RestrictsLargeScalarGroupsOnlyForSelectiveOuterGuards) {
  auto catalog = MakeCatalog();
  constexpr int64_t kRows = 8000;
  auto table = std::make_shared<testing::FakeTable>(testing::AllTypesSchema(), kRows);
  constexpr int64_t kPart = kRows / 2;
  table->WithParts({kPart, kPart});
  for (int part = 0; part < 2; ++part) {
    table->WithStats(part, 0, {.min = 1, .max = 50, .rows = kPart})
        .WithStats(part, 1, {.min = (part * kPart) + 1, .max = (part + 1) * kPart, .rows = kPart})
        .WithStats(part, 3, {.min = 1, .max = 60000, .rows = kPart})
        .WithStats(part, 7, {.min = 1, .max = kRows, .rows = kPart});
  }
  ASSERT_TRUE(catalog.Register("r", std::move(table)).ok());
  for (const auto& [key, guard, restrict] :
       {std::tuple{"i32", "o.i16 = 1", true},
        std::tuple{"i32", "o.i16 = 1 AND o.i64 IS NULL", true},
        std::tuple{"i32", "o.i16 > 0", false}, std::tuple{"i32", "o.u16 = 1", false},
        std::tuple{"u16", "o.i16 = 1", false}, std::tuple{"dt", "o.i16 = 1", false},
        std::tuple{"i32", "o.i64 = 1", false}, std::tuple{"i32", "o.i16 = 1 OR o.i16 = 2", true},
        std::tuple{"i32", "o.i16 = 1 OR o.i64 IS NULL", false},
        std::tuple{"i16", "o.i32 = 1", false}}) {
    SCOPED_TRACE(std::format("key={}, guard={}", key, guard));
    const auto bound = BindSql(
        std::format("SELECT (SELECT MAX(i.i64) FROM r i WHERE i.{} = o.{} AND ({})) FROM r o", key,
                    key, guard),
        catalog);
    ASSERT_TRUE(bound.ok()) << bound.status();
    const auto plan = Optimize(*bound);
    ASSERT_TRUE(plan.ok()) << plan.status();
    const auto* group = Find<GroupAggregateNode>(plan->root);
    ASSERT_NE(group, nullptr) << Explain(*plan);
    EXPECT_EQ(Find<JoinNode>(group->input) != nullptr, restrict) << Explain(*plan);
    EXPECT_EQ(PositionMismatch(*plan), std::nullopt);
  }
}

TEST(OptimizerTest, GuardedScalarArgumentsRequireAnExactSetOfEnabledKeys) {
  const auto catalog = MakeCatalog();
  constexpr std::string_view kCount = "SELECT COUNT(*) FROM u WHERE u.i32 = t.i32 AND ";
  for (const auto& [guard, accepted] : {std::pair{"t.i16 IS NULL OR t.s = 'x'", true},
                                        std::pair{"t.i16 > 0 AND t.i64 IS NOT NULL", true},
                                        std::pair{"CAST(t.i64 AS SMALLINT) > 0", false},
                                        std::pair{"t.i16 > 0 AND u.i64 + t.i16 > 2", false}}) {
    CheckScalarRewrite(catalog, std::format("SELECT ({}({})) FROM t", kCount, guard), accepted);
  }
  constexpr std::string_view kChecked =
      "(SELECT MAX(CAST(u.i64 AS SMALLINT)) FROM u WHERE u.i32 = t.i32 AND t.i16 > 0)";
  CheckScalarRewrite(catalog, std::format("SELECT {} FROM t", kChecked), true);
  CheckScalarRewrite(catalog, std::format("SELECT {} FROM t LIMIT 1", kChecked), false);
  CheckScalarRewrite(catalog, std::format("SELECT t.i64 FROM t WHERE {} > 0", kChecked), true);
  CheckScalarRewrite(
      catalog, "SELECT (SELECT AVG(u.dt) FROM u WHERE u.i32 = t.i32 AND t.i16 > 0) FROM t", true);
  const auto derived = BindSql(
      "SELECT (SELECT MAX(i.v) FROM (SELECT i32 AS k, CAST(i64 AS SMALLINT) AS v FROM u) i "
      "WHERE i.k = t.i32 AND t.i16 > 0) FROM t",
      catalog);
  ASSERT_TRUE(derived.ok()) << derived.status();
  const auto refused = Optimize(*derived);
  ASSERT_FALSE(refused.ok());
  const auto error = GetSqlError(refused.status());
  ASSERT_NE(error, nullptr);
  EXPECT_EQ(error->kind(), SqlErrorDetail::Kind::kUnsupported);
  EXPECT_TRUE(refused.status().message().contains(
      "a correlated scalar subquery with a potentially failing derived input is not supported"));
}

TEST(OptimizerTest, ComputedScalarKeysRequireSafeSideLocalOperands) {
  const auto catalog = MakeCatalog();
  struct Example {
    std::string_view key;
    bool accepted;
  };
  for (const auto& [key, accepted] : {
           Example{.key = "lower(u.s) = upper(t.s)", .accepted = true},
           Example{.key = "strlen(upper(u.s)) = t.i64", .accepted = true},
           Example{.key = "strlen(substring(u.s, 1, 2)) = t.i64", .accepted = false},
           Example{.key = "u.i32 // 3 = t.i32", .accepted = true},
           Example{.key = "u.i32 % u.i16 = t.i32", .accepted = false},
           Example{.key = "(u.i32 + 1) % 3 = t.i32", .accepted = false},
           Example{.key = "COALESCE(u.i32, 0) = t.i32", .accepted = true},
           Example{.key = "COALESCE(u.i32, CAST(u.i64 AS INTEGER)) = t.i32", .accepted = false},
           Example{.key = "CASE WHEN u.i32 > 0 AND u.i16 < 3 THEN u.i32 END = t.i32",
                   .accepted = true},
           Example{
               .key =
                   "CASE WHEN CAST(u.i64 AS SMALLINT) > u.i16 OR u.i16 < 3 THEN u.i32 END = t.i32",
               .accepted = false},
           Example{.key = "CASE WHEN u.i32 > 0 THEN u.i32 ELSE u.i32 + 1 END = t.i32",
                   .accepted = false},
           Example{.key = "CASE WHEN u.i32 > 0 THEN CAST(u.i64 AS INTEGER) ELSE u.i32 END = t.i32",
                   .accepted = false},
           Example{.key = "CASE WHEN u.i32 > 0 THEN u.i16 ELSE u.i64 END = t.i64",
                   .accepted = true},
           Example{.key = "u.i32 % 7 = t.d", .accepted = false},
           Example{.key = "u.i32 % 7 = t.i16 + u.i16", .accepted = false},
           Example{.key = "u.i32 = 3 AND u.i32 % 7 = t.i32", .accepted = true},
           Example{.key = "u.i32 % 7 = u.i16 AND u.i32 % 3 = t.i32", .accepted = true},
           Example{.key = "CAST(u.i16 AS BIGINT) + t.i16 = t.i32 % 7", .accepted = false},
       }) {
    CheckScalarRewrite(catalog, std::format("SELECT (SELECT COUNT(*) FROM u WHERE {}) FROM t", key),
                       accepted);
  }
}

TEST(OptimizerTest, ComputedScalarProductsCheckBothExtremesOfTheInputRange) {
  struct Example {
    PartStats stats;
    bool accepted;
  };
  // Both signs matter: a negative factor makes the minimum determine the upper bound.
  for (const auto& [stats, accepted] : {
           Example{.stats = {.min = -1'073'741'823, .max = 1'073'741'824, .rows = 2},
                   .accepted = true},
           Example{.stats = {.min = -1'073'741'824, .max = 0, .rows = 2}, .accepted = false},
           Example{.stats = {.min = 0, .max = 1'073'741'825, .rows = 2}, .accepted = false},
           Example{.stats = {.null_count = 2, .rows = 2}, .accepted = true},
           Example{.stats = {.rows = 2}, .accepted = false},
       }) {
    auto catalog = MakeCatalog();
    auto bounds = std::make_shared<testing::FakeTable>(testing::AllTypesSchema(), 2);
    bounds->WithStats(0, /*field=*/1, stats);
    ASSERT_TRUE(catalog.Register("bounds", std::move(bounds)).ok());
    CheckScalarRewrite(catalog,
                       "SELECT (SELECT COUNT(*) FROM bounds b WHERE b.i32 * -2 = t.i32) FROM t",
                       accepted);
  }
}

TEST(OptimizerTest, ComputedScalarProjectionUsesExactNarrowingBounds) {
  struct Example {
    PartStats stats;
    bool fits;
  };
  // LIMIT leaves some bindings unread. A cast below the inner projection may run on all
  // rows only when every part fits, including the exact SMALLINT boundaries.
  for (const auto& [stats, fits] : {
           Example{.stats = {.min = -32768, .max = 32767, .rows = 2}, .fits = true},
           Example{.stats = {.min = -32769, .max = 0, .rows = 2}, .fits = false},
           Example{.stats = {.min = 0, .max = 32768, .rows = 2}, .fits = false},
           Example{.stats = {.null_count = 2, .rows = 2}, .fits = true},
           Example{.stats = {.rows = 2}, .fits = false},
       }) {
    auto catalog = MakeCatalog();
    auto bounds = std::make_shared<testing::FakeTable>(testing::AllTypesSchema(), 4);
    bounds->WithParts({2, 2})
        .WithStats(0, /*field=*/2, {.min = 10, .max = 20, .rows = 2})
        .WithStats(1, /*field=*/2, stats);
    ASSERT_TRUE(catalog.Register("bounds", std::move(bounds)).ok());
    CheckScalarRewrite(
        catalog,
        "SELECT (SELECT MAX(i.v) FROM (SELECT i32 AS k, CAST(i64 AS SMALLINT) AS v FROM bounds) i "
        "WHERE i.k = t.i32 % 13) FROM t LIMIT 1",
        fits);
  }
}

TEST(OptimizerTest, RemainderBoundsProveCheckedArithmeticOnlyWhenItFits) {
  struct Example {
    int64_t min;
    int64_t max;
    std::optional<int64_t> divisor;
    ArithOp op;
    int64_t constant;
    bool safe;
  };
  const auto small = LogicalType::kSmallInt;
  const auto literal = [](int64_t value, LogicalType type) {
    return std::make_shared<const Expr>(
        Expr{.node = ConstantExpr{.value = {.type = type, .value = Int128{value}}}, .type = type});
  };
  const auto col = FieldOf(1, 0);
  for (const auto& [min, max, divisor, op, constant, safe] : {
           Example{.min = -100,
                   .max = -80,
                   .divisor = 32767,
                   .op = ArithOp::kAdd,
                   .constant = 32767,
                   .safe = true},
           Example{.min = -100,
                   .max = 100,
                   .divisor = 32767,
                   .op = ArithOp::kAdd,
                   .constant = 32700,
                   .safe = false},
           Example{.min = -100,
                   .max = -80,
                   .divisor = 32767,
                   .op = ArithOp::kSubtract,
                   .constant = 32700,
                   .safe = false},
           Example{.min = 1,
                   .max = 100,
                   .divisor = 32767,
                   .op = ArithOp::kSubtract,
                   .constant = -32600,
                   .safe = true},
           Example{.min = -32768,
                   .max = 32767,
                   .divisor = 1,
                   .op = ArithOp::kAdd,
                   .constant = 32767,
                   .safe = true},
           Example{.min = -3,
                   .max = 3,
                   .divisor = 5,
                   .op = ArithOp::kMultiply,
                   .constant = 100,
                   .safe = true},
           Example{.min = -32768,
                   .max = 32767,
                   .divisor = 32767,
                   .op = ArithOp::kMultiply,
                   .constant = 32767,
                   .safe = false},
           Example{.min = -3,
                   .max = 3,
                   .divisor = 0,
                   .op = ArithOp::kAdd,
                   .constant = 1,
                   .safe = false},
           Example{.min = -3,
                   .max = 3,
                   .divisor = -5,
                   .op = ArithOp::kAdd,
                   .constant = 1,
                   .safe = false},
           Example{.min = -3,
                   .max = 3,
                   .divisor = 32768,
                   .op = ArithOp::kAdd,
                   .constant = 1,
                   .safe = false},
           Example{.min = -3,
                   .max = 3,
                   .divisor = std::nullopt,
                   .op = ArithOp::kAdd,
                   .constant = 1,
                   .safe = false},
       }) {
    auto table = std::make_shared<testing::FakeTable>(testing::AllTypesSchema(), 2);
    table->WithStats(0, /*field=*/0, {.min = min, .max = max, .rows = 2});
    const auto input = Node(ScanNode{.table = std::move(table), .fields = {0}, .ids = {col.id}});
    const auto right =
        divisor ? literal(*divisor, *divisor > 32767 ? LogicalType::kInteger : small) : Ref(col);
    const auto remainder = std::make_shared<const Expr>(
        Expr{.node = ArithExpr{.op = ArithOp::kModulo, .left = Ref(col), .right = right},
             .type = small});
    const Expr key{
        .node = ArithExpr{.op = op, .left = remainder, .right = literal(constant, small)},
        .type = small};
    EXPECT_EQ(CanPrecomputeScalarKey(key, input), safe)
        << min << ", " << max << ", divisor " << divisor.value_or(-999) << ", " << ToString(op)
        << " " << constant;
  }
  CheckScalarRewrite(MakeCatalog(),
                     "SELECT (SELECT COUNT(*) FROM u WHERE u.i32 = t.i32 % 5 + 1) FROM t", true);
}

TEST(OptimizerTest, UnmatchedOperandProofChecksBothSidesOfFloatingArithmetic) {
  const auto floating =
      Ref(BoundColumn{.id = ColumnId{7}, .name = "d", .type = LogicalType::kDouble});
  const auto operation = [](ArithOp op, ExprPtr left, ExprPtr right) {
    return Expr{.node = ArithExpr{.op = op, .left = std::move(left), .right = std::move(right)},
                .type = LogicalType::kDouble};
  };
  const auto unsigned_small = operation(ArithOp::kDivide, floating, Ref(FieldOf(1, 3)));
  const auto integer = operation(ArithOp::kMultiply, Ref(FieldOf(1, 1)), floating);
  const auto wide_left = operation(ArithOp::kAdd, Ref(FieldOf(1, 2)), floating);
  const auto wide_right = operation(ArithOp::kSubtract, floating, Ref(FieldOf(1, 2)));
  const std::array<const Expr*, 3> left_failure{&unsigned_small, &integer, &wide_left};
  const std::array<const Expr*, 3> right_failure{&integer, &unsigned_small, &wide_right};
  const std::array<const Expr*, 2> all_safe{&unsigned_small, &integer};
  EXPECT_EQ(FirstUnsafeUnmatchedOperand(all_safe, nullptr), std::nullopt);
  EXPECT_EQ(FirstUnsafeUnmatchedOperand(left_failure, nullptr), 2U);
  EXPECT_EQ(FirstUnsafeUnmatchedOperand(right_failure, nullptr), 2U);
}

TEST(OptimizerTest, UnmatchedDecimalOperandsRequireExactRangesOnBothSides) {
  const auto decimal = LogicalType::Decimal(18, 2);
  const auto total = LogicalType::Decimal(19, 2);
  const BoundColumn left{.id = ColumnId{1}, .type = decimal};
  const BoundColumn right{.id = ColumnId{2}, .type = decimal};
  const auto sum = [&](const ExprPtr& lhs, const ExprPtr& rhs) {
    return Expr{.node = ArithExpr{.op = ArithOp::kAdd, .left = lhs, .right = rhs}, .type = total};
  };
  const auto sum_columns = sum(Ref(left), Ref(right));
  const BoundColumn finer_scale{.id = right.id, .type = LogicalType::Decimal(18, 3)};
  const auto lossy_rescale = sum(Ref(left), Ref(finer_scale));
  const std::array<const Expr*, 1> operands{&sum_columns};
  const std::array<const Expr*, 2> checked_scale{&sum_columns, &lossy_rescale};
  const auto schema = arrow::schema({arrow::field("lhs", arrow::decimal128(18, 2)),
                                     arrow::field("rhs", arrow::decimal128(18, 2))});
  auto table = std::make_shared<testing::FakeTable>(schema, 2);
  table->WithStats(0, 0, {.min = -1, .max = 1, .rows = 2});
  const auto left_only = Node(ScanNode{.table = table, .fields = {0}, .ids = {left.id}});
  EXPECT_EQ(FirstUnsafeUnmatchedOperand(operands, left_only), 0U);
  const auto input = Node(ScanNode{.table = table, .fields = {0, 1}, .ids = {left.id, right.id}});
  EXPECT_EQ(FirstUnsafeUnmatchedOperand(operands, input), 0U);
  table->WithStats(0, 1, {.null_count = 2, .rows = 2});
  EXPECT_EQ(FirstUnsafeUnmatchedOperand(operands, input), std::nullopt);
  EXPECT_EQ(FirstUnsafeUnmatchedOperand(checked_scale, input), 1U);
}

TEST(OptimizerTest, UnboundProjectionProofChecksTheCastAndItsSourceType) {
  const auto integer = Ref(FieldOf(1, 2));
  const auto floating =
      Ref(BoundColumn{.id = ColumnId{7}, .name = "d", .type = LogicalType::kDouble});
  const auto small = LogicalType::kSmallInt;
  const Expr remainder{.node = ArithExpr{.op = ArithOp::kModulo, .left = integer, .right = integer},
                       .type = LogicalType::kBigInt};
  const Expr float_to_small{.node = CastExpr{.operand = floating}, .type = small};
  const Expr int_to_text{.node = CastExpr{.operand = integer}, .type = LogicalType::kVarchar};
  EXPECT_FALSE(CanEvaluateUnboundProjection(remainder, nullptr));
  EXPECT_FALSE(CanEvaluateUnboundProjection(float_to_small, nullptr));
  EXPECT_FALSE(CanEvaluateUnboundProjection(int_to_text, nullptr));
}

TEST(OptimizerTest, BoundedRemainderCastRequiresASafeIntegerRemainder) {
  const auto col = FieldOf(1, 2);
  const auto input =
      Node(ScanNode{.table = std::make_shared<testing::FakeTable>(testing::AllTypesSchema(), 2),
                    .fields = {2},
                    .ids = {col.id}});
  const auto literal = [](int64_t value) {
    return std::make_shared<const Expr>(
        Expr{.node = ConstantExpr{.value = {.type = LogicalType::kBigInt, .value = Int128{value}}},
             .type = LogicalType::kBigInt});
  };
  const auto arith = [](ArithOp op, ExprPtr left, ExprPtr right) {
    return std::make_shared<const Expr>(
        Expr{.node = ArithExpr{.op = op, .left = std::move(left), .right = std::move(right)},
             .type = LogicalType::kBigInt});
  };
  const auto cast = [](ExprPtr operand, LogicalType type = LogicalType::kSmallInt) {
    return Expr{.node = CastExpr{.operand = std::move(operand)}, .type = type};
  };
  const auto bounded = arith(ArithOp::kModulo, Ref(col), literal(32768));
  EXPECT_TRUE(CanEvaluateBoundedRemainderCast(cast(bounded), input));
  EXPECT_FALSE(CanEvaluateBoundedRemainderCast(*bounded, input));
  EXPECT_FALSE(CanEvaluateBoundedRemainderCast(cast(bounded, LogicalType::kDouble), input));
  const auto floating = std::make_shared<const Expr>(cast(Ref(col), LogicalType::kDouble));
  EXPECT_FALSE(CanEvaluateBoundedRemainderCast(cast(floating), input));
  EXPECT_FALSE(CanEvaluateBoundedRemainderCast(cast(Ref(col)), input));
  const auto checked_add = arith(ArithOp::kAdd, Ref(col), literal(1));
  EXPECT_FALSE(CanEvaluateBoundedRemainderCast(cast(checked_add), input));
  EXPECT_FALSE(CanEvaluateBoundedRemainderCast(
      cast(arith(ArithOp::kModulo, checked_add, literal(5))), input));
  EXPECT_FALSE(
      CanEvaluateBoundedRemainderCast(cast(arith(ArithOp::kModulo, Ref(col), Ref(col))), input));
  for (const auto& [dividend, fits] :
       {std::pair{-32769, false}, {-32768, true}, {32767, true}, {32768, false}}) {
    EXPECT_EQ(CanEvaluateBoundedRemainderCast(
                  cast(arith(ArithOp::kModulo, literal(dividend), literal(32770))), input),
              fits)
        << dividend;
  }
}

TEST(OptimizerTest, CheckedScalarProjectionsRequireAllMatchingBindings) {
  const auto catalog = MakeCatalog();
  struct Example {
    std::string_view inner;
    std::string_view outer;
    bool accepted;
  };
  constexpr std::string_view kChecked = "SELECT i32 AS k, CAST(i64 AS SMALLINT) AS v FROM u";
  // A restriction can pass through aliases but cannot move below an inner LIMIT or GROUP BY,
  // nor use a key that the checked projection itself must first compute.
  for (const auto& [inner, outer, accepted] : {
           Example{.inner = kChecked, .outer = "t", .accepted = true},
           Example{.inner = kChecked, .outer = "(SELECT i32 FROM t LIMIT 5) t", .accepted = false},
           Example{.inner = "SELECT i32 AS k, CAST(i64 AS SMALLINT) AS v FROM u LIMIT 5",
                   .outer = "t",
                   .accepted = false},
           Example{.inner = "SELECT i32 % 7 AS k, CAST(i64 AS SMALLINT) AS v FROM u",
                   .outer = "t",
                   .accepted = false},
           Example{.inner = "SELECT i32 AS k, MAX(i64) AS v FROM u GROUP BY i32",
                   .outer = "t",
                   .accepted = true},
           Example{.inner = "SELECT i32 AS k, AVG(dt) AS v FROM u GROUP BY i32",
                   .outer = "t",
                   .accepted = false},
           Example{.inner = "SELECT i32 AS k, SUM(h) AS v FROM u GROUP BY i32",
                   .outer = "t",
                   .accepted = false},
       }) {
    CheckScalarRewrite(catalog,
                       std::format("SELECT (SELECT MAX(i.v) FROM ({}) i WHERE i.k = t.i32 % 7) "
                                   "FROM {}",
                                   inner, outer),
                       accepted);
  }
}

TEST(OptimizerTest, ScalarProjectionOnlyInfersNarrowingFromTheSourceColumn) {
  auto catalog = MakeCatalog();
  auto bounds = std::make_shared<testing::FakeTable>(testing::AllTypesSchema(), 2);
  bounds->WithStats(0, /*field=*/2, {.null_count = 2, .rows = 2});
  ASSERT_TRUE(catalog.Register("bounds", std::move(bounds)).ok());
  for (const auto& [value, accepted] : {
           std::pair{"CAST(i64 AS SMALLINT)", true},
           std::pair{"CAST(COALESCE(i64, 40000) AS SMALLINT)", false},
           std::pair{"CAST(d AS SMALLINT)", false},
           std::pair{"CAST(i64 AS DECIMAL(3,1))", false},
       }) {
    CheckScalarRewrite(catalog,
                       std::format("SELECT (SELECT MAX(i.v) FROM "
                                   "(SELECT i32 AS k, {} AS v FROM bounds) i "
                                   "WHERE i.k = t.i32 % 7) FROM t LIMIT 1",
                                   value),
                       accepted);
  }
}

// An earlier scalar or mark join preserves the outer column's values. A later checked cast
// can still rely on its exact footer bounds. An ordinary join may carry the bounded column
// from either input, including a nullable right side.
TEST(OptimizerTest, ScalarProjectionFollowsTheBoundedColumnThroughJoins) {
  const auto scan = [](const BoundColumn& column, int value) {
    auto table = std::make_shared<testing::FakeTable>(testing::AllTypesSchema(), 1);
    table->WithStats(0, /*field=*/1, {.min = value, .max = value, .rows = 1});
    return Node(ScanNode{.table = std::move(table),
                         .table_name = column.qualifier,
                         .fields = {1},
                         .ids = {column.id}});
  };
  const BoundColumn lhs = FieldOf(1, 1);
  const BoundColumn rhs = FieldOf(11, 1);
  const auto fits = [](const BoundColumn& column, const LogicalNodePtr& input) {
    return CanEvaluateUnboundProjection(
        Expr{.node = CastExpr{.operand = Ref(column)}, .type = LogicalType::kSmallInt}, input);
  };
  for (const auto kind : {JoinKind::kOneRow, JoinKind::kSingle, JoinKind::kMark, JoinKind::kInner,
                          JoinKind::kLeft, JoinKind::kFull}) {
    SCOPED_TRACE(ToString(kind));
    JoinNode join{.kind = kind,
                  .left = scan(lhs, kind == JoinKind::kFull ? 40000 : 3),
                  .right = scan(rhs, 40000)};
    if (!Traits(kind).one_row) {
      join.keys.push_back(JoinKey{.left = lhs, .right = rhs});
    }
    if (Traits(kind).appends_mark) {
      join.mark = ColumnId{20};
    }
    const auto input = Node(join);
    EXPECT_EQ(fits(lhs, input), kind != JoinKind::kFull);
    if (kind == JoinKind::kInner || kind == JoinKind::kLeft) {
      EXPECT_FALSE(fits(rhs, input));
      join.right = scan(rhs, 3);
      EXPECT_TRUE(fits(rhs, Node(std::move(join))));
    }
  }
}

TEST(OptimizerTest, ComputedScalarCountsBuildAnEmptyOuterInputThroughSortAndLimit) {
  for (const int rows : {0, 100}) {
    auto catalog = MakeCatalog();
    auto outer = std::make_shared<testing::FakeTable>(testing::AllTypesSchema(), rows);
    ASSERT_TRUE(catalog.Register("bindings", std::move(outer)).ok());
    const auto bound = BindSql(
        "SELECT (SELECT COUNT(*) FROM u WHERE u.i32 = o.k % 7) "
        "FROM (SELECT i32 AS k FROM bindings WHERE i16 > 0 ORDER BY i32 LIMIT 5) o",
        catalog);
    ASSERT_TRUE(bound.ok()) << bound.status();
    const auto plan = Optimize(*bound);
    ASSERT_TRUE(plan.ok()) << plan.status();
    const auto* join = Find<JoinNode>(plan->root);
    ASSERT_NE(join, nullptr) << Explain(*plan);
    EXPECT_EQ(join->kind, rows == 0 ? JoinKind::kInner : JoinKind::kLeft) << Explain(*plan);
    EXPECT_EQ(join->build, rows == 0 ? BuildSide::kLeft : BuildSide::kRight) << Explain(*plan);
    EXPECT_EQ(PositionMismatch(*plan), std::nullopt);
  }
}

TEST(OptimizerTest, TheSemiJoinReductionReplaysAComputedBindingBelowAStack) {
  auto catalog = MakeCatalog();
  auto facts = std::make_shared<testing::FakeTable>(testing::AllTypesSchema(), 250'000);
  ASSERT_TRUE(catalog.Register("facts", std::move(facts)).ok());
  const auto bound = BindSql(
      "SELECT (SELECT COUNT(*) FROM t a WHERE a.i16 = o.i16), "
      "(SELECT COUNT(*) FROM facts b WHERE b.i32 IS NOT DISTINCT FROM o.i16 % 7) FROM t o",
      catalog);
  ASSERT_TRUE(bound.ok()) << bound.status();
  const auto plan = Optimized(*bound);
  const auto* restriction = RestrictionUnder(plan);
  ASSERT_NE(restriction, nullptr) << Explain(plan);
  EXPECT_EQ(restriction->kind, JoinKind::kSemi);
  const auto* domain = std::get_if<ComputeNode>(restriction->right.get());
  ASSERT_NE(domain, nullptr) << Explain(plan);
  EXPECT_TRUE(std::holds_alternative<ScanNode>(*domain->input));
  EXPECT_EQ(PositionMismatch(plan), std::nullopt);
}

// What the base below a stack may not be. A key computed above it -- here a Compute over the lower
// rewrite defines the upper one's outer column -- is a column no clone of the base carries, so the
// upper rewrite declines and only the lower one restricts. A base that holds a Limit declines too:
// its clone would be computed a second time and could keep other rows among ties.
TEST(OptimizerTest, TheSemiJoinReductionDeclinesABaseItCannotClone) {
  const auto semi_joins = [](const LogicalPlan& plan) {
    const std::string text = Explain(plan);
    std::size_t found = 0;
    for (std::size_t at = text.find("Join SEMI"); at != std::string::npos;
         at = text.find("Join SEMI", at + 1)) {
      ++found;
    }
    return found;
  };
  const BoundColumn computed{
      .index = 0, .id = ColumnId{5}, .name = "k", .type = LogicalType::kSmallInt};
  const LogicalNodePtr lower = Node(DependentJoinNode{
      .kind = JoinKind::kOneRow,
      .left = FourFieldsRows(1, 10),
      .right = ScalarBlockRows({Compare(FieldOf(11, 1), FieldOf(1, 1), CompareOp::kEq),
                                Compare(FieldOf(11, 2), FieldOf(1, 2), CompareOp::kEq)},
                               50, 1000, 11),
      .span = {}});
  const LogicalNodePtr keyed = Node(
      ComputeNode{.input = lower, .exprs = {Ref(FieldOf(1, 0))}, .ids = {computed.id}, .span = {}});
  const LogicalPlan above = Optimized(PlanOverJoin(
      Node(DependentJoinNode{
          .kind = JoinKind::kOneRow,
          .left = keyed,
          .right = ScalarBlockRows({Compare(FieldOf(21, 0), computed, CompareOp::kEq),
                                    Compare(FieldOf(21, 2), FieldOf(1, 2), CompareOp::kEq)},
                                   150, 1000, 21),
          .span = {}}),
      1));
  EXPECT_EQ(PositionMismatch(above), std::nullopt) << Explain(above);
  EXPECT_EQ(semi_joins(above), 1U) << "the lower rewrite's only: " << Explain(above);

  // The base is reached through the left input of a join that outputs every left row unpadded,
  // never through a FULL JOIN's: its rows of the right input carry NULL left keys, which a
  // NULL-equal correlation would read as the inner NULL group, and a clone of the left input
  // alone has none. So over a LEFT JOIN both rewrites restrict, and over a FULL JOIN only the
  // lower one, inside its right input.
  for (const JoinKind kind : {JoinKind::kLeft, JoinKind::kFull}) {
    const LogicalNodePtr right = Node(DependentJoinNode{
        .kind = JoinKind::kOneRow,
        .left = FourFieldsRows(31, 10),
        .right = ScalarBlockRows({Compare(FieldOf(41, 1), FieldOf(31, 1), CompareOp::kEq),
                                  Compare(FieldOf(41, 2), FieldOf(31, 2), CompareOp::kEq)},
                                 250, 1000, 41),
        .span = {}});
    const LogicalNodePtr outer =
        Node(JoinNode{.kind = kind,
                      .left = FourFieldsRows(1, 10),
                      .right = right,
                      .keys = {JoinKey{.left = FieldOf(1, 1), .right = FieldOf(31, 1)}},
                      .residual = {},
                      .build = BuildSide::kRight,
                      .estimate = 10,
                      .span = {}});
    const LogicalPlan plan = Optimized(PlanOverJoin(
        Node(DependentJoinNode{
            .kind = JoinKind::kOneRow,
            .left = outer,
            .right = ScalarBlockRows({Compare(FieldOf(21, 1), FieldOf(1, 1), CompareOp::kEq),
                                      Compare(FieldOf(21, 2), FieldOf(1, 2), CompareOp::kEq)},
                                     150, 1000, 21),
            .span = {}}),
        1));
    EXPECT_EQ(PositionMismatch(plan), std::nullopt) << Explain(plan);
    EXPECT_EQ(semi_joins(plan), kind == JoinKind::kLeft ? 2U : 1U) << Explain(plan);
  }

  const LogicalPlan limited = Optimized(PlanOverJoin(
      Node(DependentJoinNode{
          .kind = JoinKind::kOneRow,
          .left =
              Node(LimitNode{.input = FourFieldsRows(1, 10), .limit = 5, .offset = 0, .span = {}}),
          .right = ScalarBlockRows({Compare(FieldOf(11, 1), FieldOf(1, 1), CompareOp::kEq),
                                    Compare(FieldOf(11, 2), FieldOf(1, 2), CompareOp::kEq)},
                                   50, 1000, 11),
          .span = {}}),
      1));
  EXPECT_EQ(PositionMismatch(limited), std::nullopt) << Explain(limited);
  EXPECT_EQ(semi_joins(limited), 0U) << Explain(limited);
}

TEST(OptimizerTest, TheSemiJoinReductionRestrictsAWidenedInnerKey) {
  const auto key = Compare(FieldOf(11, 1), FieldOf(1, 2), CompareOp::kEq);
  const LogicalPlan plan = Path2Plan({key}, 10, 4096);
  const auto* restriction = RestrictionUnder(plan);
  ASSERT_NE(restriction, nullptr) << Explain(plan);
  ASSERT_EQ(restriction->kind, JoinKind::kSemi);
  ASSERT_EQ(restriction->keys.size(), 1U);
  const auto* compute = std::get_if<ComputeNode>(restriction->left.get());
  ASSERT_NE(compute, nullptr) << Explain(plan);
  ASSERT_EQ(compute->ids.size(), 1U);
  EXPECT_EQ(restriction->keys.front().left.id, compute->ids.front());
  EXPECT_EQ(PositionMismatch(plan), std::nullopt);

  const LogicalPlan small = Path2Plan({key}, 10, 4095);
  EXPECT_EQ(RestrictionUnder(small), nullptr) << Explain(small);
}

// D5 can filter this single column at its scan. An additional semi join would repeat that work.
TEST(OptimizerTest, TheSemiJoinReductionLeavesOneKeyToTheDynamicFilter) {
  const LogicalPlan plan =
      Path2Plan({Compare(FieldOf(11, 1), FieldOf(1, 1), CompareOp::kEq)}, 10, 1000);
  EXPECT_EQ(RestrictionUnder(plan), nullptr) << Explain(plan);
  const auto* grouped = ScalarGroupUnder(plan);
  ASSERT_NE(grouped, nullptr) << Explain(plan);
  EXPECT_TRUE(std::holds_alternative<ScanNode>(*grouped->input)) << Explain(plan);
}

// **A join below the aggregation is the other case D5 cannot reach**, whatever the key count: the
// physical planner's offer does not survive a join on its way down, so a single correlated key has
// nowhere to attach and this rewrite is what restricts it. Measured at 0.931x with a peak of
// 483 MiB against 1,011 on the query of the 22 shaped that way.
//
// The pair of tests is the point: the same one key restricts over a join and does not over a scan,
// so the structural fact and not the key count alone is what the gate reads.
TEST(OptimizerTest, TheSemiJoinReductionRestrictsOneKeyOverAJoin) {
  const std::vector<ExprPtr> one = {Compare(FieldOf(11, 1), FieldOf(1, 1), CompareOp::kEq)};
  const LogicalNodePtr joined =
      Node(JoinNode{.kind = JoinKind::kInner,
                    .left = FourFieldsRows(11, 1000),
                    .right = FourFieldsRows(31, 1000),
                    .keys = {JoinKey{.left = FieldOf(11, 2), .right = FieldOf(31, 2)}},
                    .residual = {},
                    .build = BuildSide::kRight,
                    .estimate = 1000,
                    .span = {}});
  const LogicalPlan plan = Optimized(
      PlanOverJoin(
          Node(DependentJoinNode{
              .kind = JoinKind::kOneRow,
              .left = FourFieldsRows(1, 10),
              .right = Node(AggregateNode{.input = CorrelatedBlockOver(joined, one, 50),
                                          .aggregates = {AggregateCall{.kind = AggKind::kMin,
                                                                       .arg = FieldOf(11, 2),
                                                                       .type = LogicalType::kBigInt,
                                                                       .id = ColumnId{140}}}}),
              .span = {}}),
          1),
      DPccp());
  // The block's own join is also directly under the aggregate in this shape, so the assertions have
  // to name what distinguishes the restriction from it: its kind, its build side, and a probe that
  // is the block's join rather than a scan.
  const auto* restriction = RestrictionUnder(plan);
  ASSERT_NE(restriction, nullptr) << Explain(plan);
  EXPECT_EQ(restriction->kind, JoinKind::kSemi) << Explain(plan);
  EXPECT_EQ(restriction->build, BuildSide::kRight) << Explain(plan);
  EXPECT_TRUE(std::holds_alternative<JoinNode>(*restriction->left))
      << "its probe is the block's own join: " << Explain(plan);
  ASSERT_EQ(restriction->keys.size(), 1U) << Explain(plan);
  EXPECT_EQ(restriction->keys[0].left.id, FieldOf(11, 1).id);
  EXPECT_EQ(PositionMismatch(plan), std::nullopt) << Explain(plan);
}

// A union of FourFieldsRows(11, rows) and FourFieldsRows(31, rows) whose four columns are #71 to
// #74, named and typed as FieldOf(71, field) says (ADR 0036).
LogicalNodePtr FourFieldsUnion(int64_t rows) {
  UnionAllNode node{.inputs = {FourFieldsRows(11, rows), FourFieldsRows(31, rows)},
                    .columns = {{}, {}},
                    .ids = {},
                    .span = {}};
  for (int field = 0; field < 4; ++field) {
    node.columns[0].push_back(FieldOf(11, field));
    node.columns[1].push_back(FieldOf(31, field));
    node.ids.push_back(FieldOf(71, field).id);
  }
  return Node(std::move(node));
}

// **A union below the aggregation stops the offer too**: its inputs are pipelines of their own and
// its arm forwards nothing into them (ADR 0036), so a single correlated key over a union has
// nowhere to attach either, and this rewrite is what restricts it -- as over a join, and unlike
// over a scan.
TEST(OptimizerTest, TheSemiJoinReductionRestrictsOneKeyOverAUnion) {
  const std::vector<ExprPtr> one = {Compare(FieldOf(71, 1), FieldOf(1, 1), CompareOp::kEq)};
  const LogicalPlan plan = Optimized(PlanOverJoin(
      Node(DependentJoinNode{
          .kind = JoinKind::kOneRow,
          .left = FourFieldsRows(1, 10),
          .right = Node(AggregateNode{.input = CorrelatedBlockOver(FourFieldsUnion(1000), one, 50),
                                      .aggregates = {AggregateCall{.kind = AggKind::kMin,
                                                                   .arg = FieldOf(71, 2),
                                                                   .type = LogicalType::kBigInt,
                                                                   .id = ColumnId{140}}}}),
          .span = {}}),
      1));
  const auto* restriction = RestrictionUnder(plan);
  ASSERT_NE(restriction, nullptr) << Explain(plan);
  EXPECT_EQ(restriction->kind, JoinKind::kSemi) << Explain(plan);
  EXPECT_EQ(restriction->build, BuildSide::kRight) << Explain(plan);
  EXPECT_TRUE(std::holds_alternative<UnionAllNode>(*restriction->left))
      << "its probe is the union: " << Explain(plan);
  ASSERT_EQ(restriction->keys.size(), 1U) << Explain(plan);
  EXPECT_EQ(restriction->keys[0].left.id, FieldOf(71, 1).id);
  EXPECT_EQ(PositionMismatch(plan), std::nullopt) << Explain(plan);
}

// A set operation of FourFieldsRows(11, rows) and FourFieldsRows(31, rows), UNION, whose four
// columns are #71 to #74, as FourFieldsUnion's (ADR 0039).
LogicalNodePtr FourFieldsSetOperation(int64_t rows) {
  SetOperationNode node{.inputs = {FourFieldsRows(11, rows), FourFieldsRows(31, rows)},
                        .columns = {{}, {}},
                        .ids = {},
                        .formula = {SetTerm{.kind = SetTermKind::kInput, .input = 0},
                                    SetTerm{.kind = SetTermKind::kInput, .input = 1},
                                    SetTerm{.kind = SetTermKind::kUnion, .operands = 2}},
                        .span = {}};
  for (int field = 0; field < 4; ++field) {
    node.columns[0].push_back(FieldOf(11, field));
    node.columns[1].push_back(FieldOf(31, field));
    node.ids.push_back(FieldOf(71, field).id);
  }
  return Node(std::move(node));
}

// A set operation below the aggregation stops the offer as a union does (ADR
// 0039): its arm drops it, so the reduction restricts the key over it.
TEST(OptimizerTest, TheSemiJoinReductionRestrictsOneKeyOverASetOperation) {
  const std::vector<ExprPtr> one = {Compare(FieldOf(71, 1), FieldOf(1, 1), CompareOp::kEq)};
  const LogicalPlan plan = Optimized(
      PlanOverJoin(Node(DependentJoinNode{
                       .kind = JoinKind::kOneRow,
                       .left = FourFieldsRows(1, 10),
                       .right = Node(AggregateNode{
                           .input = CorrelatedBlockOver(FourFieldsSetOperation(1000), one, 50),
                           .aggregates = {AggregateCall{.kind = AggKind::kMin,
                                                        .arg = FieldOf(71, 2),
                                                        .type = LogicalType::kBigInt,
                                                        .id = ColumnId{140}}}}),
                       .span = {}}),
                   1));
  const auto* restriction = RestrictionUnder(plan);
  ASSERT_NE(restriction, nullptr) << Explain(plan);
  EXPECT_EQ(restriction->kind, JoinKind::kSemi) << Explain(plan);
  EXPECT_TRUE(std::holds_alternative<SetOperationNode>(*restriction->left))
      << "its probe is the set operation: " << Explain(plan);
  EXPECT_EQ(PositionMismatch(plan), std::nullopt) << Explain(plan);
}

// A set operation reads every input in full, as a GROUP BY does, so a LIMIT above it limits no
// GroupAggregate below it: ADR 0018's rewrite of dependent keys runs there, where under a union it
// does not.
TEST(OptimizerTest, ASetOperationReadsItsInputsInFull) {
  static const Catalog catalog = MakeCatalog();
  const auto keys_below = [](bool set_operation) {
    auto bound = BindSql("SELECT i32, i32 + 1 FROM t GROUP BY i32, i32 + 1", catalog);
    EXPECT_TRUE(bound.ok()) << bound.status().ToString();
    ColumnId last = MaxColumnId(*bound->root);
    const LogicalNodePtr second = CloneWithFreshIds(bound->root, last);
    std::vector<std::vector<BoundColumn>> columns(2);
    std::vector<ColumnId> ids;
    const std::vector<ColumnId> second_ids = OutputIds(*second);
    for (std::size_t i = 0; i < bound->output.size(); ++i) {
      const OutputColumn& out = bound->output[i];
      columns[0].push_back(BoundColumn{.id = out.id, .name = out.name, .type = out.type});
      columns[1].push_back(BoundColumn{.id = second_ids[i], .name = out.name, .type = out.type});
      last = ColumnId{std::to_underlying(last) + 1};
      ids.push_back(last);
    }
    const LogicalNodePtr below =
        set_operation
            ? Node(SetOperationNode{.inputs = {bound->root, second},
                                    .columns = columns,
                                    .ids = ids,
                                    .formula = {SetTerm{.kind = SetTermKind::kInput, .input = 0},
                                                SetTerm{.kind = SetTermKind::kInput, .input = 1},
                                                SetTerm{.kind = SetTermKind::kUnion}},
                                    .span = {}})
            : Node(UnionAllNode{
                  .inputs = {bound->root, second}, .columns = columns, .ids = ids, .span = {}});
    const LogicalPlan plan = Optimized(ResolvePositions(
        PlanOver(Node(LimitNode{.input = below, .limit = 1, .offset = 0, .span = {}}))));
    std::vector<std::size_t> keys;
    const std::function<void(const LogicalNodePtr&)> walk = [&](const LogicalNodePtr& node) {
      if (const auto* group = std::get_if<GroupAggregateNode>(node.get())) {
        keys.push_back(group->keys.size());
      }
      for (const LogicalNodePtr& input : InputsOf(*node)) {
        walk(input);
      }
    };
    walk(plan.root);
    return keys;
  };
  EXPECT_EQ(keys_below(true), (std::vector<std::size_t>{1, 1})) << "rewritten below the node";
  EXPECT_EQ(keys_below(false), (std::vector<std::size_t>{2, 2}))
      << "a union keeps the Limit's hold";
}

// A union keeps every column, as a Project does, and asks each input for the columns it reads of
// it and nothing more: a scan below it reads only the fields some position of the union maps.
TEST(OptimizerTest, PruningKeepsAUnionsColumnsAndNarrowsItsInputs) {
  const LogicalNodePtr union_all = Node(
      UnionAllNode{.inputs = {FourFieldsRows(11, 10), FourFieldsRows(31, 10)},
                   .columns = {{FieldOf(11, 2), FieldOf(11, 0)}, {FieldOf(31, 2), FieldOf(31, 0)}},
                   .ids = {ColumnId{71}, ColumnId{72}},
                   .span = {}});
  const LogicalPlan plan = Optimized(PlanOver(Node(ProjectNode{
      .input = union_all,
      .columns = {BoundColumn{.id = ColumnId{72}, .name = "i16", .type = LogicalType::kSmallInt}},
      .constants = {},
      .ids = {ColumnId{80}},
      .span = {}})));
  const auto& project = std::get<ProjectNode>(*plan.root);
  const auto& pruned = std::get<UnionAllNode>(*project.input);
  EXPECT_EQ(pruned.ids, (std::vector<ColumnId>{ColumnId{71}, ColumnId{72}}))
      << "a column nothing above reads is kept: " << Explain(plan);
  ASSERT_EQ(pruned.inputs.size(), 2U);
  for (const LogicalNodePtr& input : pruned.inputs) {
    EXPECT_EQ(std::get<ScanNode>(*input).fields, (std::vector<int>{0, 2})) << Explain(plan);
  }
  EXPECT_EQ(PositionMismatch(plan), std::nullopt) << Explain(plan);
  EXPECT_EQ(Explain(Optimized(plan)), Explain(plan)) << "Optimize is idempotent";
}

// The gate: an outer side the aggregation's input does not dwarf buys a build and a probe for
// nothing, and an outer side nothing estimated cannot be shown to be small at all. Both leave
// Path 2's plan exactly as it was, which is correct and is what shipped before this.
TEST(OptimizerTest, TheSemiJoinReductionRefusesWhatItCannotShowIsWorthIt) {
  const std::vector<ExprPtr> two = {Compare(FieldOf(11, 1), FieldOf(1, 1), CompareOp::kEq),
                                    Compare(FieldOf(11, 2), FieldOf(1, 2), CompareOp::kEq)};
  const auto refuses = [&two](int64_t outer, std::optional<int64_t> inner) {
    const LogicalPlan plan = Path2Plan(two, outer, inner);
    EXPECT_EQ(RestrictionUnder(plan), nullptr) << Explain(plan);
    const auto* grouped = ScalarGroupUnder(plan);
    ASSERT_NE(grouped, nullptr) << Explain(plan);
    EXPECT_TRUE(std::holds_alternative<ScanNode>(*grouped->input)) << Explain(plan);
    EXPECT_EQ(PositionMismatch(plan), std::nullopt) << Explain(plan);
  };
  refuses(1000, 1000);        // the same size: the restriction removes little
  refuses(1000, 3999);        // just under the ratio
  refuses(10, std::nullopt);  // an inner side nothing estimated
  refuses(0, 1000);           // an outer side of no rows, which may not read as small

  // Just over the ratio it fires, so the boundary is the gate's and not an accident of the shape.
  const LogicalPlan fires = Path2Plan(two, 1000, 4000);
  EXPECT_NE(RestrictionUnder(fires), nullptr) << Explain(fires);
}

// One key per OUTER column. Two correlations give two keys and two group keys; the case where two
// outer columns share one inner equivalent, where a key per CLASS would drop the second column's
// constraint and keep rows SQL rejects, needs two outer columns of one type and is pinned against
// the oracle in tests/slt/cases/subqueries/scalar.slt.
TEST(OptimizerTest, Path2KeysEveryOuterColumn) {
  const LogicalPlan plan = Optimized(PlanOverJoin(
      Node(DependentJoinNode{
          .kind = JoinKind::kOneRow,
          .left = FourFields(1),
          .right = ScalarBlock({Compare(FieldOf(11, 1), FieldOf(1, 1), CompareOp::kEq),
                                Compare(FieldOf(11, 2), FieldOf(1, 2), CompareOp::kEq)},
                               AggKind::kMax, 50),
          .span = {}}),
      1));
  const auto* join = JoinUnder(plan);
  ASSERT_NE(join, nullptr) << Explain(plan);
  ASSERT_EQ(join->keys.size(), 2U) << "one per outer column: " << Explain(plan);
  EXPECT_NE(join->keys[0].left.id, join->keys[1].left.id);
  const auto* grouped = std::get_if<GroupAggregateNode>(join->right.get());
  ASSERT_NE(grouped, nullptr) << Explain(plan);
  EXPECT_EQ(grouped->keys.size(), 2U) << Explain(plan);
  EXPECT_EQ(PositionMismatch(plan), std::nullopt) << Explain(plan);
}

// The COUNT bug (R. A. Ganski and H. K. T. Wong, SIGMOD 1987): COUNT is 0 over no rows, so an
// outer row with no group passes a comparison an inner join drops it from. Where nothing proves
// the comparison rejects that 0, the join back is LEFT and the count is read through COALESCE(c, 0)
// above it (ADR 0041's SQ6): the GroupAggregate counts under a fresh id, the call's own id is the
// COALESCE's. A scalar subquery's single value (ADR 0041's decision 4) never reaches here, which
// the binder keeps from it; if it did, its row check would be lost per binding, so it is refused.
TEST(OptimizerTest, Path2AnswersEveryCountKindAndRefusesTheSingleValue) {
  for (const AggKind kind : {AggKind::kCountStar, AggKind::kCount, AggKind::kCountDistinct}) {
    const auto plan_of = [kind](CompareOp consumer) {
      return Optimized(PlanOverJoin(
          Node(DependentJoinNode{
              .kind = JoinKind::kOneRow,
              .left = FourFields(1),
              .right =
                  ScalarBlock({Compare(FieldOf(11, 1), FieldOf(1, 1), CompareOp::kEq)}, kind, 50),
              .span = {}}),
          1, consumer));
    };
    // `value > 0` is false over the count's 0, so it drops what an inner join drops; `value <= 0`
    // keeps it.
    const LogicalPlan inner = plan_of(CompareOp::kGt);
    ASSERT_NE(JoinUnder(inner), nullptr) << Explain(inner);
    EXPECT_EQ(JoinUnder(inner)->kind, JoinKind::kInner) << Explain(inner);
    const LogicalPlan plan = plan_of(CompareOp::kLe);
    const auto* join = JoinUnder(plan);
    ASSERT_NE(join, nullptr) << Explain(plan);
    EXPECT_EQ(join->kind, JoinKind::kLeft) << "the comparison passes the count's 0";
    EXPECT_EQ(join->build, BuildSide::kRight) << "a LEFT join pads its build";
    const auto* grouped = std::get_if<GroupAggregateNode>(join->right.get());
    ASSERT_NE(grouped, nullptr) << Explain(plan);
    ASSERT_EQ(grouped->aggregates.size(), 1U);
    EXPECT_NE(grouped->aggregates[0].id, ColumnId{140}) << "counted under a fresh id";
    const std::string text = Explain(plan);
    EXPECT_NE(text.find("Compute COALESCE("), std::string::npos) << text;
    EXPECT_EQ(PositionMismatch(plan), std::nullopt) << text;
  }
  const auto status =
      Optimize(PlanOverJoin(Node(DependentJoinNode{
                                .kind = JoinKind::kOneRow,
                                .left = FourFields(1),
                                .right = ScalarBlock(
                                    {Compare(FieldOf(11, 1), FieldOf(1, 1), CompareOp::kEq)},
                                    AggKind::kSingleValue, 50),
                                .span = {}}),
                            1))
          .status();
  ASSERT_NE(GetSqlError(status), nullptr) << status.ToString();
  EXPECT_EQ(GetSqlError(status)->kind(), SqlErrorDetail::Kind::kUnsupported);
  EXPECT_EQ(status.message(),
            "a correlated scalar subquery whose aggregate is a single value is not supported");
}

// Without a consumer nothing proves the join back may drop an outer row, so it is LEFT even over a
// MIN, whose empty value is NULL: the rows it pads read NULL, as the subquery gives them. It builds
// on its right, and the one correlated key over a bare scan is restricted by the semi-join
// reduction, since D5 does not reach a LEFT join (twin of the INNER plans above and below).
TEST(OptimizerTest, Path2JoinsBackLeftWithoutAConsumer) {
  const LogicalPlan plan = Optimized(PlanOverJoin(
      Node(DependentJoinNode{
          .kind = JoinKind::kOneRow,
          .left = FourFieldsRows(1, 10),
          .right =
              ScalarBlockRows({Compare(FieldOf(11, 1), FieldOf(1, 1), CompareOp::kEq)}, 50, 1000),
          .span = {}}),
      1, /*consumer=*/std::nullopt));
  const auto* join = JoinUnder(plan);
  ASSERT_NE(join, nullptr) << Explain(plan);
  EXPECT_EQ(join->kind, JoinKind::kLeft);
  EXPECT_EQ(join->build, BuildSide::kRight);
  const auto* grouped = std::get_if<GroupAggregateNode>(join->right.get());
  ASSERT_NE(grouped, nullptr) << Explain(plan);
  EXPECT_EQ(grouped->aggregates[0].id, ColumnId{140}) << "MIN keeps its id: NULL over no rows";
  const auto* restriction = std::get_if<JoinNode>(grouped->input.get());
  ASSERT_NE(restriction, nullptr) << "one key over a scan is restricted for LEFT: "
                                  << Explain(plan);
  EXPECT_EQ(restriction->kind, JoinKind::kSemi);
  EXPECT_EQ(PositionMismatch(plan), std::nullopt) << Explain(plan);
}

// A correlated IS NOT DISTINCT FROM gives its outer column an inner equivalent where no `=` does
// (ADR 0037's OJ5b): the aggregation groups by it, NULL one group, and the join back keys on it
// NULL-equal, so an outer NULL reads the NULL group. Where an `=` gives the column its equivalent,
// the key is the `=`'s and the IS NOT DISTINCT FROM stays an inner condition, substituted. The
// semi-join reduction keys as the join back does.
TEST(OptimizerTest, Path2KeysANullEqualCorrelationNullEqual) {
  {
    const LogicalPlan plan = Optimized(PlanOverJoin(
        Node(DependentJoinNode{
            .kind = JoinKind::kOneRow,
            .left = FourFields(1),
            .right = ScalarBlock({NotDistinct(FieldOf(11, 1), FieldOf(1, 1))}, AggKind::kMin, 50),
            .span = {}}),
        1));
    const auto* join = JoinUnder(plan);
    ASSERT_NE(join, nullptr) << Explain(plan);
    ASSERT_EQ(join->keys.size(), 1U) << Explain(plan);
    EXPECT_EQ(join->keys[0].left.id, FieldOf(1, 1).id);
    EXPECT_TRUE(join->keys[0].null_equal) << Explain(plan);
    const auto* grouped = std::get_if<GroupAggregateNode>(join->right.get());
    ASSERT_NE(grouped, nullptr) << Explain(plan);
    EXPECT_EQ(grouped->keys[0].id, FieldOf(11, 1).id) << "the inner equivalent";
    EXPECT_TRUE(std::holds_alternative<ScanNode>(*grouped->input))
        << "the correlated filter is gone: " << Explain(plan);
    EXPECT_EQ(PositionMismatch(plan), std::nullopt) << Explain(plan);
  }
  {
    const LogicalPlan plan = Optimized(PlanOverJoin(
        Node(DependentJoinNode{
            .kind = JoinKind::kOneRow,
            .left = FourFields(1),
            .right = ScalarBlock({NotDistinct(FieldOf(11, 2), FieldOf(1, 1)),
                                  Compare(FieldOf(11, 1), FieldOf(1, 1), CompareOp::kEq)},
                                 AggKind::kMin, 50),
            .span = {}}),
        1));
    const auto* join = JoinUnder(plan);
    ASSERT_NE(join, nullptr) << Explain(plan);
    ASSERT_EQ(join->keys.size(), 1U) << Explain(plan);
    EXPECT_FALSE(join->keys[0].null_equal) << "the `=` gives the equivalent: " << Explain(plan);
    const auto* grouped = std::get_if<GroupAggregateNode>(join->right.get());
    ASSERT_NE(grouped, nullptr) << Explain(plan);
    EXPECT_EQ(grouped->keys[0].id, FieldOf(11, 1).id);
    EXPECT_TRUE(std::holds_alternative<FilterNode>(*grouped->input))
        << "IS NOT DISTINCT FROM between the two inner columns is kept: " << Explain(plan);
    EXPECT_EQ(PositionMismatch(plan), std::nullopt) << Explain(plan);
  }
  {
    const LogicalPlan plan = Path2Plan({NotDistinct(FieldOf(11, 1), FieldOf(1, 1)),
                                        Compare(FieldOf(11, 2), FieldOf(1, 2), CompareOp::kEq)},
                                       10, 1000);
    const auto* join = JoinUnder(plan);
    ASSERT_NE(join, nullptr) << Explain(plan);
    ASSERT_EQ(join->keys.size(), 2U) << Explain(plan);
    EXPECT_TRUE(join->keys[0].null_equal) << Explain(plan);
    EXPECT_FALSE(join->keys[1].null_equal) << Explain(plan);
    const auto* restriction = RestrictionUnder(plan);
    ASSERT_NE(restriction, nullptr) << Explain(plan);
    ASSERT_EQ(restriction->keys.size(), 2U) << Explain(plan);
    EXPECT_TRUE(restriction->keys[0].null_equal) << "a NULL group is read: " << Explain(plan);
    EXPECT_FALSE(restriction->keys[1].null_equal) << Explain(plan);
    EXPECT_EQ(PositionMismatch(plan), std::nullopt) << Explain(plan);
  }
}

// The substitution turns an equality over outer columns into c = c, which is dropped where every
// key on c is `=`: such a key never matches the NULL group. A NULL-equal key does, so over an outer
// column that only IS NOT DISTINCT FROM gives an equivalent the equality is kept, as c = c, which
// leaves c's NULL rows out of the aggregation: in SQL `o.x = o.x` is NULL for a NULL o.x, and the
// subquery sees no row there (NK15 p. 395 drops the selection only for a column that cannot be
// NULL).
TEST(OptimizerTest, Path2KeepsAnEqualityOverAnOuterColumnKeyedNullEqual) {
  const auto plan_with = [](ExprPtr key) {
    return Optimized(PlanOverJoin(
        Node(DependentJoinNode{
            .kind = JoinKind::kOneRow,
            .left = FourFields(1),
            .right =
                ScalarBlock({std::move(key), Compare(FieldOf(1, 1), FieldOf(1, 1), CompareOp::kEq)},
                            AggKind::kMin, 50),
            .span = {}}),
        1));
  };
  const LogicalPlan linked = plan_with(NotDistinct(FieldOf(11, 1), FieldOf(1, 1)));
  const auto* join = JoinUnder(linked);
  ASSERT_NE(join, nullptr) << Explain(linked);
  ASSERT_EQ(join->keys.size(), 1U) << Explain(linked);
  EXPECT_TRUE(join->keys[0].null_equal) << Explain(linked);
  const auto* grouped = std::get_if<GroupAggregateNode>(join->right.get());
  ASSERT_NE(grouped, nullptr) << Explain(linked);
  EXPECT_TRUE(std::holds_alternative<FilterNode>(*grouped->input))
      << "the equality is kept below the aggregation: " << Explain(linked);
  EXPECT_EQ(PositionMismatch(linked), std::nullopt) << Explain(linked);

  // Beside an `=` key it says nothing the key does not, and is dropped.
  const LogicalPlan equal = plan_with(Compare(FieldOf(11, 1), FieldOf(1, 1), CompareOp::kEq));
  const auto* equal_join = JoinUnder(equal);
  ASSERT_NE(equal_join, nullptr) << Explain(equal);
  const auto* equal_grouped = std::get_if<GroupAggregateNode>(equal_join->right.get());
  ASSERT_NE(equal_grouped, nullptr) << Explain(equal);
  EXPECT_TRUE(std::holds_alternative<ScanNode>(*equal_grouped->input)) << Explain(equal);
}

// Large estimates do not refuse the product. Its residual reads both inputs and the join
// back to the grouped result identifies the original binding, including NULL.
TEST(OptimizerTest, ScalarDomainResolvesKeylessResidualAgainstBothInputs) {
  const LogicalPlan plan =
      Path2Plan({Compare(FieldOf(11, 1), FieldOf(1, 1), CompareOp::kLt)}, 1'000'000, 1'000'000);
  const auto* join = JoinUnder(plan);
  ASSERT_NE(join, nullptr) << Explain(plan);
  ASSERT_EQ(join->keys.size(), 1U);
  EXPECT_TRUE(join->keys.front().null_equal);
  const auto* product = RestrictionUnder(plan);
  ASSERT_NE(product, nullptr) << Explain(plan);
  EXPECT_EQ(product->kind, JoinKind::kInner);
  EXPECT_TRUE(product->keys.empty());
  EXPECT_EQ(product->residual.size(), 1U);
  EXPECT_EQ(PositionMismatch(plan), std::nullopt) << Explain(plan);
}

TEST(OptimizerTest, KeylessScalarDomainBuildsAKnownEmptyInnerInput) {
  for (const std::optional<int64_t> rows :
       {std::optional<int64_t>{0}, std::optional<int64_t>{1}, std::optional<int64_t>{}}) {
    const LogicalPlan plan =
        Path2Plan({Compare(FieldOf(11, 1), FieldOf(1, 1), CompareOp::kLt)}, 7'488, rows);
    const auto* product = RestrictionUnder(plan);
    ASSERT_NE(product, nullptr) << Explain(plan);
    EXPECT_EQ(product->build, rows == 0 ? BuildSide::kLeft : BuildSide::kRight) << Explain(plan);
    EXPECT_EQ(PositionMismatch(plan), std::nullopt) << Explain(plan);
  }
}

TEST(OptimizerTest, KeylessExistenceLimitsAnOuterOnlyCorrelationToOneSafeBuildRow) {
  for (const auto& [kind, condition] : {std::pair{JoinKind::kSemi, "EXISTS"},
                                        {JoinKind::kAnti, "NOT EXISTS"},
                                        {JoinKind::kMark, "ok.i16 = 0 OR EXISTS"}}) {
    const LogicalPlan safe = Optimized(std::format(
        "SELECT i16 FROM ok WHERE {} (SELECT 1 FROM t WHERE ok.i16 % 2 < 1)", condition));
    const auto* join = JoinUnder(safe);
    ASSERT_NE(join, nullptr) << Explain(safe);
    EXPECT_EQ(join->kind, kind);
    EXPECT_EQ(join->build, BuildSide::kRight);
    EXPECT_TRUE(join->keys.empty());
    const auto* limit = std::get_if<LimitNode>(join->right.get());
    ASSERT_NE(limit, nullptr) << Explain(safe);
    EXPECT_EQ(limit->limit, 1);
  }

  const LogicalPlan checked = Optimized(
      "SELECT i16 FROM t WHERE EXISTS (SELECT 1 FROM u WHERE t.i16 > 0 "
      "AND CAST(u.i64 AS SMALLINT) <> 50000)");
  const auto* full = JoinUnder(checked);
  ASSERT_NE(full, nullptr) << Explain(checked);
  EXPECT_FALSE(std::holds_alternative<LimitNode>(*full->right)) << Explain(checked);
}

TEST(OptimizerTest, KeylessExistenceNeedsNoSafeBuildForAProvenEmptyOuterInput) {
  for (const JoinKind kind : {JoinKind::kSemi, JoinKind::kAnti, JoinKind::kMark}) {
    const LogicalPlan plan = Optimized(PlanOver(Node(DependentJoinNode{
        .kind = kind,
        .left = FourFieldsRows(1, 0),
        .right = CorrelatedBlock({Compare(FieldOf(11, 1), FieldOf(1, 1), CompareOp::kLt)}, 50),
        .mark = kind == JoinKind::kMark ? ColumnId{90} : kNoColumnId,
        .span = {}})));
    const auto* join = std::get_if<JoinNode>(plan.root.get());
    ASSERT_NE(join, nullptr) << Explain(plan);
    const auto* limit = std::get_if<LimitNode>(join->right.get());
    ASSERT_NE(limit, nullptr) << Explain(plan);
    EXPECT_EQ(limit->limit, 0);
  }

  const LogicalPlan plan = Optimized(
      "SELECT o.i16 FROM (SELECT i16 FROM t LIMIT 0) o WHERE "
      "o.i16 = 0 OR EXISTS (SELECT 1 FROM u WHERE u.i16 < o.i16)");
  const auto* mark = JoinUnder(plan);
  ASSERT_NE(mark, nullptr) << Explain(plan);
  EXPECT_EQ(mark->kind, JoinKind::kMark);
  const auto* limit = std::get_if<LimitNode>(mark->right.get());
  ASSERT_NE(limit, nullptr) << Explain(plan);
  EXPECT_EQ(limit->limit, 0);
}

// A plan with no dependent join is unaffected: the pass is an identity and the other rules run.
TEST(OptimizerTest, TheUnnestingPassLeavesAnOrdinaryPlanAlone) {
  const LogicalPlan plan = Optimized("SELECT COUNT(*) FROM t");
  EXPECT_TRUE(std::holds_alternative<RowCountNode>(*plan.root)) << Explain(plan);
}

// ---- ADR 0041's SQ5b: the passes over a correlated value outside a condition ----

// A LIMIT without ORDER BY moves below the maps above a LEFT join back (LimitBelowProject crosses
// Projects and Computes): the subquery's own item, COALESCE and the select item are computed only
// for the rows kept, which is D24's member (DuckDB computes the subquery's item for every binding).
// It never crosses a join -- the join back, nor the one-row join of an uncorrelated value that the
// item holds -- so the outer row count it limits is the join's own; with ORDER BY it stays above
// the Sort.
TEST(OptimizerTest, ALimitMovesBelowTheItemsOverALeftJoinBack) {
  EXPECT_EQ(
      Explain(Optimized("SELECT i16, (SELECT COUNT(*) - 1 FROM u WHERE u.i64 = t.i64) - 1 "
                        "FROM t LIMIT 2")),
      "Output: i16:SMALLINT ((SELECT COUNT(*) - 1 FROM u WHERE u.i64 = t.i64) - 1):BIGINT\n"
      "Project i16, \"((SELECT COUNT(*) - 1 FROM u WHERE u.i64 = t.i64) - 1)\"\n"
      "└─Compute ((count_star() - 1) - 1)\n"
      "  └─Compute (count_star() - 1)\n"
      "    └─Compute (count_star() - 1)\n"
      "      └─Compute COALESCE(count_star(), 0)\n"
      "        └─Limit 2\n"
      "          └─Join LEFT build=right keys=[\"t.i64\" = \"u.i64\"] carries 2 of 4 unread above\n"
      "            ├─Scan table=t source=fake columns=[i16, i64]\n"
      "            └─GroupAggregate keys=[\"u.i64\"] COUNT(*)\n"
      "              └─Scan table=u source=fake columns=[i64]\n");
  EXPECT_EQ(
      Explain(Optimized("SELECT i16, (SELECT COUNT(*) - 1 FROM u WHERE u.i64 = t.i64) FROM t "
                        "ORDER BY 2 LIMIT 2")),
      "Output: i16:SMALLINT (SELECT COUNT(*) - 1 FROM u WHERE u.i64 = t.i64):BIGINT\n"
      "Project i16, \"(SELECT COUNT(*) - 1 FROM u WHERE u.i64 = t.i64)\"\n"
      "└─Limit 2\n"
      "  └─Sort \"(SELECT COUNT(*) - 1 FROM u WHERE u.i64 = t.i64)\" ASC NULLS LAST\n"
      "    └─Compute (count_star() - 1)\n"
      "      └─Compute (count_star() - 1)\n"
      "        └─Compute COALESCE(count_star(), 0)\n"
      "          └─Join LEFT build=right keys=[\"t.i64\" = \"u.i64\"] carries 2 of 4 unread above\n"
      "            ├─Scan table=t source=fake columns=[i16, i64]\n"
      "            └─GroupAggregate keys=[\"u.i64\"] COUNT(*)\n"
      "              └─Scan table=u source=fake columns=[i64]\n");
  const std::string one_row = Explain(Optimized(
      "SELECT i16, (SELECT COUNT(*) + (SELECT MIN(i16) FROM ok) FROM u WHERE u.i64 = t.i64) FROM t "
      "LIMIT 2"));
  const std::size_t limit = one_row.find("Limit 2");
  const std::size_t join = one_row.find("Join ONE-ROW");
  ASSERT_NE(limit, std::string::npos) << one_row;
  ASSERT_NE(join, std::string::npos) << one_row;
  EXPECT_LT(limit, join) << one_row;
  EXPECT_EQ(one_row.find('\n', limit) + 1, one_row.rfind('\n', join) + 1) << "directly above it\n"
                                                                          << one_row;
}

// DependentKeys over a join back's value: a key computed from another key moves above the
// aggregation, (q) + 1 over (q), but not under a LIMIT without ORDER BY (ADR 0018), and an outer
// column next to the value stays a key of its own.
TEST(OptimizerTest, DependentKeysOverAJoinBack) {
  constexpr std::string_view kCount = "(SELECT COUNT(*) FROM u WHERE u.i64 = t.i64)";
  const auto keys = [](const LogicalPlan& plan) -> std::size_t {
    for (LogicalNodePtr node = plan.root; node != nullptr;) {
      if (const auto* group = std::get_if<GroupAggregateNode>(node.get())) {
        return group->keys.size();
      }
      const std::vector<LogicalNodePtr> inputs = InputsOf(*node);
      node = inputs.empty() ? nullptr : inputs[0];
    }
    return 0;
  };
  const LogicalPlan dependent = Optimized(
      std::format("SELECT {0} AS k, {0} + 1 AS k1, COUNT(*) FROM t GROUP BY 1, 2", kCount));
  EXPECT_EQ(keys(dependent), 1U) << Explain(dependent);
  EXPECT_NE(Explain(dependent).find("Compute (count_star() + 1)\n    └─GroupAggregate"),
            std::string::npos)
      << Explain(dependent);
  const LogicalPlan limited = Optimized(
      std::format("SELECT {0} AS k, {0} + 1 AS k1, COUNT(*) FROM t GROUP BY 1, 2 LIMIT 1", kCount));
  EXPECT_EQ(keys(limited), 2U) << Explain(limited);
  for (const std::string_view limit : {"", " LIMIT 1"}) {
    const LogicalPlan outer = Optimized(
        std::format("SELECT i16, {} AS k, COUNT(*) FROM t GROUP BY 1, 2{}", kCount, limit));
    EXPECT_EQ(keys(outer), 2U) << Explain(outer);
  }
}

// A join back stands above the block's own joins, which join ordering arranges among FROM's
// relations alone (ADR 0040): the LEFT join's left input is the inner join of t and ok.
TEST(OptimizerTest, AJoinBackStandsAboveTheBlocksJoins) {
  const LogicalPlan plan = Optimized(
      "SELECT t.i16, (SELECT COUNT(*) FROM u WHERE u.i64 = t.i64) FROM t JOIN ok ON ok.i16 = "
      "t.i16");
  const auto* join = JoinUnder(plan);
  ASSERT_NE(join, nullptr) << Explain(plan);
  EXPECT_EQ(join->kind, JoinKind::kLeft) << Explain(plan);
  const auto* below = std::get_if<JoinNode>(join->left.get());
  ASSERT_NE(below, nullptr) << Explain(plan);
  EXPECT_EQ(below->kind, JoinKind::kInner) << Explain(plan);
  EXPECT_EQ(PositionMismatch(plan), std::nullopt) << Explain(plan);
}

// The semi-join reduction under a select item's LEFT join back clones the outer side below it,
// WHERE's filters included, so the aggregation computes only the keys WHERE keeps; below a stack,
// where WHERE holds a correlated value of its own, it clones the base under that value's join.
TEST(OptimizerTest, ATailValuesReductionClonesWhatWhereKeeps) {
  const std::string filtered = Explain(Optimized(
      "SELECT ok.i16, (SELECT COUNT(*) FROM t WHERE t.i16 = ok.i16) FROM ok WHERE ok.i16 > 0"));
  EXPECT_NE(filtered.find("    └─GroupAggregate keys=[\"t.i16\"] COUNT(*)\n"
                          "      └─Join SEMI build=right keys=[\"t.i16\" = \"ok.i16\"]\n"
                          "        ├─Scan table=t source=fake columns=[i16]\n"
                          "        └─Filter i16 > 0"),
            std::string::npos)
      << filtered;
  const std::string stacked = Explain(Optimized(
      "SELECT ok.i16, (SELECT COUNT(*) FROM t WHERE t.i16 = ok.i16) FROM ok WHERE (SELECT COUNT(*) "
      "FROM st WHERE st.i16 = ok.i16) > 0"));
  EXPECT_NE(stacked.find("GroupAggregate keys=[\"t.i16\"] COUNT(*)\n"), std::string::npos)
      << stacked;
  const std::size_t semi = stacked.find(R"(Join SEMI build=right keys=["t.i16" = "ok.i16"])");
  ASSERT_NE(semi, std::string::npos) << stacked;
  // The clone, its build: the bare scan of ok.
  const std::size_t clone = stacked.find("Scan table=ok", semi);
  ASSERT_NE(clone, std::string::npos) << stacked;
  EXPECT_EQ(stacked.find("Join", semi + 1), std::string::npos) << stacked;
}

}  // namespace
}  // namespace antb1::plan
