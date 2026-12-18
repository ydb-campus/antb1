#include "../join_region.h"

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <optional>
#include <set>
#include <string_view>
#include <utility>
#include <variant>
#include <vector>

#include <gtest/gtest.h>

#include "antb1/common/narrow.h"
#include "antb1/plan/explain.h"
#include "antb1/plan/logical_plan.h"
#include "antb1/plan/planner_trace.h"

#include "../join_graph.h"
#include "../unnesting.h"
#include "plan_test_util.h"
#include "trace_test_util.h"

namespace antb1::plan {
namespace {

TEST(JoinRegionTest, DiagnosticNamesAreUniqueAndSafeForUnescapedJson) {
  std::set<std::string_view> names;
  for (int i = 0; std::cmp_less_equal(i, std::to_underlying(JoinSearchReason::kUnsupportedInput));
       ++i) {
    const auto name = JoinSearchReasonName(static_cast<JoinSearchReason>(i));
    EXPECT_FALSE(name.empty());
    EXPECT_EQ(name.find_first_not_of("abcdefghijklmnopqrstuvwxyz_"), std::string_view::npos);
    EXPECT_TRUE(names.insert(name).second) << name;
  }
}

void ExpectSamePlan(const LogicalPlan& original, const LogicalPlan& rebuilt) {
  ASSERT_NE(rebuilt.root, nullptr);
  EXPECT_EQ(OutputIds(*rebuilt.root), OutputIds(*original.root));
  ASSERT_EQ(rebuilt.output.size(), original.output.size());
  for (std::size_t i = 0; i < original.output.size(); ++i) {
    const auto& before = original.output[i];
    const auto& after = rebuilt.output[i];
    EXPECT_EQ(after.name, before.name);
    EXPECT_EQ(after.type, before.type);
    EXPECT_EQ(after.id, before.id);
    EXPECT_EQ(after.stored_as_float, before.stored_as_float);
    EXPECT_EQ(after.null_item, before.null_item);
  }
  ASSERT_EQ(PositionMismatch(rebuilt), std::nullopt);
  EXPECT_EQ(ResolvePositions(rebuilt).root, rebuilt.root);
  EXPECT_TRUE(FreeVariables(*rebuilt.root).empty());
  EXPECT_EQ(FirstDependentJoin(rebuilt.root), nullptr);
  EXPECT_EQ(Explain(rebuilt), Explain(original));
}

TEST(JoinRegionTest, FollowsRepeatedAliasesThroughTwoProjectsOverASelfJoin) {
  const auto bound = testing::BindSql(
      "SELECT q.y AS z, q.x AS again, q.y AS z, q.other_key, c.s "
      "FROM (SELECT p.k AS x, p.k AS y, p.k2 AS other_key "
      "      FROM (SELECT a.i16 AS k, b.i16 AS k2 FROM t a JOIN t b "
      "            ON a.i16 IS NOT DISTINCT FROM b.i16 AND a.i32 < b.i32) p) q "
      "JOIN ok c ON q.x = c.i16",
      testing::MakeCatalog());
  ASSERT_TRUE(bound.ok()) << bound.status();
  const auto region = ExtractJoinRegion(bound->root);
  if (!region) {
    FAIL() << Explain(*bound);
  }
  ASSERT_EQ(region->inputs.size(), 3U);
  ASSERT_EQ(region->joins.size(), 2U);
  const auto& columns = region->columns;
  const auto& a = columns.at(bound->output[0].id);
  const auto& b = columns.at(bound->output[3].id);
  const auto& c = columns.at(bound->output[4].id);
  EXPECT_NE(bound->output[0].id, bound->output[2].id);
  for (const std::size_t i : {1U, 2U}) {
    EXPECT_EQ(columns.at(bound->output[i].id).producer, a.producer);
    EXPECT_EQ(columns.at(bound->output[i].id).source, a.source);
  }
  EXPECT_NE(a.producer, b.producer);
  EXPECT_NE(a.source, b.source);
  const auto& first = std::get<ScanNode>(*region->inputs.at(a.producer));
  const auto& second = std::get<ScanNode>(*region->inputs.at(b.producer));
  EXPECT_EQ(first.table, second.table);
  EXPECT_TRUE(std::ranges::contains(first.ids, a.source));
  EXPECT_TRUE(std::ranges::contains(second.ids, b.source));
  const JoinMask ab = JoinVertex(a.producer) | JoinVertex(b.producer);
  const auto& inner = region->joins.front();
  const auto& outer = region->joins.back();
  EXPECT_EQ(inner.left | inner.right, ab);
  EXPECT_EQ(outer.left | outer.right, ab | JoinVertex(c.producer));
  ASSERT_EQ(inner.keys.size(), 1U);
  EXPECT_EQ(inner.keys.front().predicate(), JoinPredicateId{0});
  EXPECT_EQ(inner.keys.front().left(), inner.left);
  EXPECT_EQ(inner.keys.front().right(), inner.right);
  ASSERT_EQ(inner.residuals.size(), 1U);
  EXPECT_EQ(inner.residuals.front().predicate, JoinPredicateId{1});
  EXPECT_EQ(inner.residuals.front().inputs, ab);
  ASSERT_EQ(outer.keys.size(), 1U);
  const auto& key = outer.keys.front();
  EXPECT_EQ(key.predicate(), JoinPredicateId{2});
  EXPECT_EQ(key.left() | key.right(), JoinVertex(a.producer) | JoinVertex(c.producer));
  EXPECT_EQ(region->projections.at(ab).size(), 2U);

  const LogicalPlan rebuilt{.root = ResolveSubtreePositions(RebuildJoinRegion(*region)),
                            .output = bound->output};
  ExpectSamePlan(*bound, rebuilt);
  EXPECT_NE(testing::FirstJoin(rebuilt), testing::FirstJoin(*bound));
  const auto again = ExtractJoinRegion(rebuilt.root);
  if (!again) {
    FAIL() << Explain(rebuilt);
  }
  EXPECT_EQ(again->inputs, region->inputs);
  EXPECT_TRUE(std::get<JoinNode>(*again->joins.front().original).keys.at(0).null_equal);
  ExpectSamePlan(rebuilt, RebuildJoinRegions(rebuilt));
}

TEST(JoinRegionTest, ResolvesStaleProjectKeyAndResidualPositionsFromIds) {
  const auto bound =
      testing::BindSql("SELECT a.s, b.i64 FROM t a JOIN t b ON a.i16 = b.i16 AND a.i32 < b.i32",
                       testing::MakeCatalog());
  ASSERT_TRUE(bound.ok()) << bound.status();
  const auto plan = Optimized(*bound);
  auto project = std::get<ProjectNode>(*plan.root);
  auto join = std::get<JoinNode>(*project.input);
  project.columns.at(0).index = -1;
  join.keys.at(0).left.index = -1;
  join.residual.at(0) = MapColumns(join.residual.at(0), [](ColumnExpr column) {
    column.index = -1;
    return column;
  });
  project.input = std::make_shared<const LogicalNode>(std::move(join));
  const LogicalPlan stale{.root = std::make_shared<const LogicalNode>(std::move(project)),
                          .output = plan.output};
  ASSERT_TRUE(PositionMismatch(stale).has_value());
  const auto rebuilt = RebuildJoinRegions(stale);
  ExpectSamePlan(plan, rebuilt);
  const auto* original = testing::FirstJoin(plan);
  const auto* restored = testing::FirstJoin(rebuilt);
  ASSERT_NE(original, nullptr);
  ASSERT_NE(restored, nullptr);
  EXPECT_EQ(restored->needed_above, original->needed_above);
  EXPECT_EQ(restored->estimate, original->estimate);
  EXPECT_EQ(restored->span, original->span);
}

TEST(JoinRegionTest, KeepsComputedKeysAndGroupingOpaqueAndRebuildsBelowTheGroup) {
  const auto bound = testing::BindSql(
      "SELECT g.k, g.n, o.s FROM (SELECT a.i32 AS k, COUNT(*) AS n "
      "FROM t a JOIN t b ON a.i16 = b.i16 GROUP BY a.i32) g JOIN ok o ON g.k = o.i16",
      testing::MakeCatalog());
  ASSERT_TRUE(bound.ok()) << bound.status();
  const auto region = ExtractJoinRegion(bound->root);
  if (!region) {
    FAIL() << Explain(*bound);
  }
  ASSERT_EQ(region->joins.size(), 1U);
  ASSERT_EQ(region->inputs.size(), 2U);
  const auto& key = region->columns.at(bound->output[0].id);
  ASSERT_LT(key.producer, 2U);
  const auto& group = std::get<GroupAggregateNode>(*region->inputs[key.producer]);
  EXPECT_EQ(key.source, group.key_ids.at(0));
  EXPECT_TRUE(std::holds_alternative<ComputeNode>(*region->inputs[1 - key.producer]));
  ASSERT_TRUE(std::holds_alternative<JoinNode>(*group.input));
  for (const ColumnId id : OutputIds(*group.input)) {
    EXPECT_FALSE(region->columns.contains(id));
  }

  const auto rebuilt = RebuildJoinRegions(*bound);
  ExpectSamePlan(*bound, rebuilt);
  const auto again = ExtractJoinRegion(rebuilt.root);
  if (!again) {
    FAIL() << Explain(rebuilt);
  }
  const auto& restored = std::get<GroupAggregateNode>(*again->inputs.at(key.producer));
  EXPECT_NE(restored.input, group.input);
  EXPECT_EQ(OutputIds(*restored.input), OutputIds(*group.input));
}

TEST(JoinRegionTest, SeparatesCrossProductsButKeepsResidualJoins) {
  const auto bound = testing::BindSql(
      "SELECT x.k, c.i16 FROM (SELECT a.i16 AS k FROM t a JOIN t b ON a.i16 > b.i16) x "
      "CROSS JOIN ok c",
      testing::MakeCatalog());
  ASSERT_TRUE(bound.ok()) << bound.status();
  const auto* cross = testing::FirstJoin(*bound);
  ASSERT_NE(cross, nullptr);
  ASSERT_TRUE(cross->keys.empty() && cross->residual.empty()) << Explain(*bound);
  JoinSearchReason reason{};
  EXPECT_FALSE(ExtractJoinRegion(bound->root, JoinRegionMode::kInner, nullptr, &reason));
  EXPECT_EQ(reason, JoinSearchReason::kCrossProduct);
  const bool left = std::holds_alternative<ProjectNode>(*cross->left);
  const auto child = ExtractJoinRegion(left ? cross->left : cross->right, JoinRegionMode::kInner,
                                       nullptr, &reason);
  EXPECT_EQ(reason, JoinSearchReason::kNone);
  if (!child) {
    FAIL() << Explain(*bound);
  }
  ASSERT_EQ(child->joins.size(), 1U);
  EXPECT_TRUE(child->joins.front().keys.empty());
  EXPECT_EQ(child->joins.front().residuals.at(0).inputs, JoinVertex(0) | JoinVertex(1));
  const auto rebuilt = RebuildJoinRegions(*bound);
  ExpectSamePlan(*bound, rebuilt);
  const auto* restored = testing::FirstJoin(rebuilt);
  ASSERT_NE(restored, nullptr);
  EXPECT_EQ(restored->left != cross->left, left);
  EXPECT_EQ(restored->right != cross->right, !left);
}

TEST(JoinRegionTest, KeepsAConstantProjectionOpaqueAndRecordsAllResidualInputs) {
  const auto bound = testing::BindSql(
      "SELECT a.tag, b.i16, c.i16 FROM (SELECT 1 AS tag, i16 AS k FROM t) a "
      "JOIN t b ON a.k = b.i16 JOIN t c ON c.i16 = b.i16 AND a.k + b.i16 > c.i16",
      testing::MakeCatalog());
  ASSERT_TRUE(bound.ok()) << bound.status();
  testing::TraceRecorder events;
  PlannerTrace trace(events, {.rule = "extraction"});
  const auto region =
      ExtractJoinRegion(bound->root, JoinRegionMode::kInner, nullptr, nullptr, &trace);
  if (!region) {
    FAIL() << Explain(*bound);
  }
  ASSERT_EQ(region->inputs.size(), 3U);
  const auto tag = region->columns.at(bound->output[0].id);
  const auto& input = std::get<ProjectNode>(*region->inputs[tag.producer]);
  EXPECT_TRUE(input.constants.at(0).has_value());
  const auto* boundary = events.Find("extraction", "project_boundary");
  ASSERT_NE(boundary, nullptr);
  EXPECT_EQ(boundary->node_id, trace.NodeId(region->inputs[tag.producer]));
  EXPECT_EQ(testing::Fact(*boundary, "input"), Narrow<int64_t>(tag.producer));
  const auto* direct = events.Find("extraction", "direct_project");
  ASSERT_NE(direct, nullptr);
  EXPECT_EQ(direct->node_id, trace.NodeId(bound->root));
  EXPECT_EQ(testing::Fact(*direct, "inputs"), JoinVertex(0) | JoinVertex(1) | JoinVertex(2));
  EXPECT_EQ(events.Find("join_shape"), nullptr);
  EXPECT_EQ(tag.source, input.ids.at(0));
  const auto& residuals = region->joins.back().residuals;
  ASSERT_EQ(residuals.size(), 1U) << Explain(*bound);
  EXPECT_EQ(residuals.front().inputs, JoinVertex(0) | JoinVertex(1) | JoinVertex(2));
  ExpectSamePlan(*bound, RebuildJoinRegions(*bound));
}

TEST(JoinRegionTest, LeavesDependenciesAloneAndVisitsBelowTheDecorrelatedSemiJoin) {
  const auto bound = testing::BindSql(
      "SELECT a.i16 FROM t a JOIN t b ON a.i16 = b.i16 "
      "WHERE EXISTS (SELECT 1 FROM ok c WHERE c.i16 = a.i16)",
      testing::MakeCatalog());
  ASSERT_TRUE(bound.ok()) << bound.status();
  ASSERT_NE(FirstDependentJoin(bound->root), nullptr);
  JoinSearchReason reason{};
  EXPECT_FALSE(ExtractJoinRegion(bound->root, JoinRegionMode::kInner, nullptr, &reason));
  EXPECT_EQ(reason, JoinSearchReason::kDependentJoin);
  EXPECT_EQ(RebuildJoinRegions(*bound).root, bound->root);
  const auto plan = Optimized(*bound);
  const auto* semi = testing::FirstJoin(plan);
  ASSERT_NE(semi, nullptr);
  ASSERT_EQ(semi->kind, JoinKind::kSemi) << Explain(plan);
  EXPECT_FALSE(ExtractJoinRegion(plan.root));
  ASSERT_TRUE(ExtractJoinRegion(semi->left));
  const auto rebuilt = RebuildJoinRegions(plan);
  ExpectSamePlan(plan, rebuilt);
  const auto* restored = testing::FirstJoin(rebuilt);
  ASSERT_NE(restored, nullptr);
  EXPECT_NE(restored->left, semi->left);
  EXPECT_EQ(restored->right, semi->right);
}

LogicalNodePtr Node(LogicalNode node) {
  return std::make_shared<const LogicalNode>(std::move(node));
}

TEST(JoinRegionTest, ShapeTraceDistinguishesProofsBehindTheSameFallback) {
  const auto bound =
      testing::BindSql("SELECT a.i16 FROM t a JOIN t b ON a.i16 = b.i16", testing::MakeCatalog());
  ASSERT_TRUE(bound.ok()) << bound.status();
  const auto* inner = testing::FirstJoin(*bound);
  ASSERT_NE(inner, nullptr);
  const auto check = [](const JoinNode& join, std::string_view proof, JoinSearchReason expected) {
    SCOPED_TRACE(proof);
    constexpr auto kMode = JoinRegionMode::kDirected;
    const auto node = Node(join);
    testing::TraceRecorder events;
    PlannerTrace trace(events, {.rule = "join_shape"});
    JoinSearchReason reason{};
    const auto region = ExtractJoinRegion(node, kMode, nullptr, &reason, &trace);
    EXPECT_EQ(reason, expected);
    EXPECT_EQ(reason, JoinRegionRejection(join, kMode));
    EXPECT_EQ(region.has_value(), expected == JoinSearchReason::kNone);
    ASSERT_EQ(events.events.size(), 1U);
    const auto& event = events.events.front();
    EXPECT_EQ(event.phase, "dphyp");
    EXPECT_EQ(event.reason, proof);
    EXPECT_EQ(event.outcome, region ? TraceOutcome::kApplied : TraceOutcome::kRejected);
    EXPECT_EQ(event.node_id, trace.NodeId(node));
    EXPECT_EQ(testing::Fact(event, "keys"), Narrow<int64_t>(join.keys.size()));
    EXPECT_EQ(testing::Fact(event, "build_right"), join.build == BuildSide::kRight);
  };
  using enum JoinSearchReason;
  auto join = *inner;
  join.kind = JoinKind::kNullAwareAnti;
  check(join, "null_aware", kNone);
  join.build = BuildSide::kLeft;
  check(join, "null_aware_build", kUnsupportedJoinShape);
  join.build = BuildSide::kRight;
  join.keys.push_back(inner->keys.front());
  check(join, "null_aware_keys", kUnsupportedJoinShape);
  join.kind = JoinKind::kFull;
  check(join, "strict_full", kNone);
  join.keys.back().null_equal = true;
  check(join, "full_null_equal", kUnsupportedJoinShape);
  join.keys.clear();
  join.residual.push_back(std::make_shared<const Expr>(Expr{
      .node = ConstantExpr{.value = {.type = LogicalType::kBoolean, .value = std::monostate{}}},
      .type = LogicalType::kBoolean}));
  check(join, "full_residual", kUnsupportedJoinShape);
  join.residual.clear();
  check(join, "cross_product", kCrossProduct);
  join.build_row_limit = 10;
  check(join, "guarded_join", kGuardedJoin);
}

TEST(JoinRegionTest, ExtractionFollowsOnlyDirectCopiesOnTheScalarSide) {
  const auto bound =
      testing::BindSql("SELECT a.i16 FROM t a JOIN t b ON a.i16 = b.i16", testing::MakeCatalog());
  ASSERT_TRUE(bound.ok()) << bound.status();
  const auto* join = testing::FirstJoin(*bound);
  ASSERT_NE(join, nullptr);
  const auto read =
      std::make_shared<const Expr>(Expr{.node = ColumnExpr{.id = join->keys.front().right.id}});
  const auto sum = std::make_shared<const Expr>(
      Expr{.node = ArithExpr{.op = ArithOp::kAdd, .left = read, .right = read}});
  for (const bool copy : {true, false}) {
    const auto right = Node(ComputeNode{.input = join->right,
                                        .exprs = {read, copy ? read : sum},
                                        .ids = {ColumnId{101}, ColumnId{102}}});
    const auto root = Node(JoinNode{.kind = JoinKind::kOneRow, .left = join->left, .right = right});
    testing::TraceRecorder events;
    PlannerTrace trace(events);
    JoinSearchReason reason{};
    const auto region =
        ExtractJoinRegion(root, JoinRegionMode::kDirected, nullptr, &reason, &trace);
    EXPECT_EQ(region.has_value(), copy);
    EXPECT_EQ(reason, copy ? JoinSearchReason::kNone : JoinSearchReason::kComputedScalar);
    EXPECT_NE(events.Find("join_shape", "scalar_candidate"), nullptr);
    const auto* event = events.Find("extraction", copy ? "scalar_copy" : "computed_scalar");
    ASSERT_NE(event, nullptr);
    EXPECT_EQ(event->node_id, trace.NodeId(right));
    EXPECT_EQ(testing::Fact(*event, "inputs"), JoinVertex(1));
    EXPECT_EQ(testing::Fact(*event, copy ? "copies" : "slot"), copy ? 2 : 1);
  }
}

TEST(JoinRegionTest, KeepsAFilterBetweenTwoIndependentRegions) {
  const auto bound = testing::BindSql(
      "SELECT x.k, c.s FROM (SELECT a.i16 AS k FROM t a JOIN t b ON a.i16 = b.i16) x "
      "JOIN ok c ON x.k = c.i16",
      testing::MakeCatalog());
  ASSERT_TRUE(bound.ok()) << bound.status();
  auto project = std::get<ProjectNode>(*bound->root);
  auto join = std::get<JoinNode>(*project.input);
  // Insert the filter after binding so predicate pushdown cannot move it to a scan.
  const bool left = std::holds_alternative<ProjectNode>(*join.left);
  auto& branch = left ? join.left : join.right;
  const auto& key = left ? join.keys.front().left : join.keys.front().right;
  const auto below = branch;
  branch = Node(FilterNode{.input = below,
                           .predicates = {{.kind = Predicate::Kind::kIsNotNull, .column = key}},
                           .needed_above = std::vector{key.id}});
  project.input = Node(join);
  const LogicalPlan plan{.root = Node(project), .output = bound->output};
  const auto region = ExtractJoinRegion(plan.root);
  if (!region) {
    FAIL() << Explain(plan);
  }
  ASSERT_EQ(region->joins.size(), 1U);
  const auto& source = region->columns.at(key.id);
  EXPECT_EQ(source.source, key.id);
  EXPECT_EQ(region->inputs.at(source.producer), branch);
  EXPECT_FALSE(ExtractJoinRegion(branch));
  ASSERT_TRUE(ExtractJoinRegion(below));

  const auto rebuilt = RebuildJoinRegions(plan);
  ExpectSamePlan(plan, rebuilt);
  const auto again = ExtractJoinRegion(rebuilt.root);
  if (!again) {
    FAIL() << Explain(rebuilt);
  }
  const auto& filter = std::get<FilterNode>(*again->inputs.at(source.producer));
  EXPECT_NE(filter.input, below);
  EXPECT_EQ(filter.needed_above, std::vector{key.id});
}

TEST(JoinRegionTest, KeepsAColumnFreeResidualOnItsOriginalJoinExactlyOnce) {
  const auto bound =
      testing::BindSql("SELECT a.i16 FROM t a JOIN t b ON a.i16 = b.i16 JOIN ok c ON a.i16 = c.i16",
                       testing::MakeCatalog());
  ASSERT_TRUE(bound.ok()) << bound.status();
  auto project = std::get<ProjectNode>(*bound->root);
  auto join = std::get<JoinNode>(*project.input);
  // A Boolean NULL prevents every match even though it reads neither input.
  const auto unknown = std::make_shared<const Expr>(Expr{
      .node = ConstantExpr{.value = {.type = LogicalType::kBoolean, .value = std::monostate{}}},
      .type = LogicalType::kBoolean,
      .name = "NULL"});
  join.residual = {unknown};
  project.input = Node(join);
  const LogicalPlan plan{.root = Node(project), .output = bound->output};
  const auto region = ExtractJoinRegion(plan.root);
  if (!region) {
    FAIL() << Explain(plan);
  }
  ASSERT_EQ(region->joins.size(), 2U);
  EXPECT_TRUE(region->joins.front().residuals.empty());
  const auto& owner = region->joins.back();
  ASSERT_EQ(owner.residuals.size(), 1U);
  EXPECT_EQ(owner.residuals.front().inputs, 0U);
  EXPECT_EQ(owner.keys.size(), join.keys.size());
  const auto rebuilt = RebuildJoinRegions(plan);
  ExpectSamePlan(plan, rebuilt);
  const auto* restored = testing::FirstJoin(rebuilt);
  ASSERT_NE(restored, nullptr);
  EXPECT_EQ(restored->residual, join.residual);
}

TEST(JoinRegionDeathTest, RebuildRequiresTheRecordedJoinOperator) {
  const auto bound =
      testing::BindSql("SELECT a.i16 FROM t a JOIN t b ON a.i16 = b.i16", testing::MakeCatalog());
  ASSERT_TRUE(bound.ok()) << bound.status();
  auto region = ExtractJoinRegion(bound->root);
  if (!region) {
    FAIL() << Explain(*bound);
  }
  region->joins.front().original = region->inputs.front();
  EXPECT_DEATH((void)RebuildJoinRegion(*region), "join != nullptr");
}

TEST(JoinRegionTest, ReplaysBothBranchesOfABushyTreeWithTheirOriginalEstimates) {
  const auto bound = testing::BindSql(
      "SELECT r.k, l.k FROM (SELECT a.i16 AS k FROM t a JOIN t b ON a.i16 = b.i16) l "
      "JOIN (SELECT c.i16 AS k FROM t c JOIN t d ON c.i16 = d.i16) r ON l.k = r.k",
      testing::MakeCatalog());
  ASSERT_TRUE(bound.ok()) << bound.status();
  auto project = std::get<ProjectNode>(*bound->root);
  auto join = std::get<JoinNode>(*project.input);
  join.build = BuildSide::kLeft;
  join.left_input_estimate = 11;
  join.right_input_estimate = 17;
  project.input = Node(join);
  const LogicalPlan plan{.root = Node(project), .output = bound->output};
  const auto region = ExtractJoinRegion(plan.root);
  if (!region) {
    FAIL() << Explain(plan);
  }
  ASSERT_EQ(region->joins.size(), 3U);
  EXPECT_EQ(region->joins.back().left, JoinVertex(0) | JoinVertex(1));
  EXPECT_EQ(region->joins.back().right, JoinVertex(2) | JoinVertex(3));
  const auto rebuilt = RebuildJoinRegions(plan);
  ExpectSamePlan(plan, rebuilt);
  const auto* restored = testing::FirstJoin(rebuilt);
  ASSERT_NE(restored, nullptr);
  EXPECT_NE(restored->left, join.left);
  EXPECT_NE(restored->right, join.right);
  EXPECT_EQ(restored->build, join.build);
  EXPECT_EQ(restored->left_input_estimate, join.left_input_estimate);
  EXPECT_EQ(restored->right_input_estimate, join.right_input_estimate);
}

TEST(JoinRegionTest, GuardsProtectTheEntireSubtree) {
  const auto bound =
      testing::BindSql("SELECT a.i16 FROM t a JOIN t b ON a.i16 = b.i16 JOIN ok c ON a.i16 = c.i16",
                       testing::MakeCatalog());
  ASSERT_TRUE(bound.ok()) << bound.status();
  const auto* join = testing::FirstJoin(*bound);
  ASSERT_NE(join, nullptr);
  std::vector<JoinNode> guarded(5, *join);
  guarded[0].build_row_limit = 10;
  guarded[1].prepare_probe_build_first = true;
  guarded[2].shared_group_prefilter = true;
  guarded[3].routes_periods = true;
  guarded[4].verify_dimension_business_field = 0;
  for (const auto& op : guarded) {
    const auto root = WithInputs(*bound->root, {Node(op)});
    JoinSearchReason reason{};
    EXPECT_FALSE(ExtractJoinRegion(root, JoinRegionMode::kInner, nullptr, &reason));
    EXPECT_EQ(reason, JoinSearchReason::kGuardedJoin);
    const LogicalPlan plan{.root = root, .output = bound->output};
    EXPECT_EQ(RebuildJoinRegions(plan).root, root);
  }
}

TEST(JoinRegionTest, PassThroughProjectsPreserveOrderAndCannotHideAnUnboundRead) {
  const auto bound = testing::BindSql("SELECT a.i16, b.i16 FROM t a JOIN t b ON a.i16 = b.i16",
                                      testing::MakeCatalog());
  ASSERT_TRUE(bound.ok()) << bound.status();
  auto project = std::get<ProjectNode>(*bound->root);
  auto join = std::get<JoinNode>(*project.input);
  const auto key = join.keys.at(0).left;
  // A pass-through projection with a full vector of absent constants is direct.
  ProjectNode pass{
      .input = join.left, .columns = {key}, .constants = {std::nullopt}, .ids = {key.id}};
  join.left = Node(pass);
  project.input = Node(join);
  const auto plan = ResolvePositions({.root = Node(project), .output = bound->output});
  const auto region = ExtractJoinRegion(plan.root);
  if (!region) {
    FAIL() << Explain(plan);
  }
  EXPECT_EQ(region->projections.at(JoinVertex(0)).size(), 1U);
  EXPECT_EQ(region->columns.at(key.id).source, key.id);
  ExpectSamePlan(plan, RebuildJoinRegions(plan));

  // A passthrough of an enclosing id looks like a definition in FreeVariables.
  // Even below a region boundary it must not become a producer of its own.
  constexpr ColumnId kOuter{1000};
  pass.ids[0] = kOuter;
  pass.columns[0].id = kOuter;
  join.left = Node(LimitNode{.input = Node(pass), .limit = 1});
  join.keys.front().left.id = kOuter;
  project.input = Node(join);
  for (auto& column : project.columns) {
    if (column.id == key.id) {
      column.id = kOuter;
    }
  }
  const LogicalPlan open{.root = Node(project), .output = plan.output};
  JoinSearchReason reason{};
  EXPECT_FALSE(ExtractJoinRegion(open.root, JoinRegionMode::kInner, nullptr, &reason));
  EXPECT_EQ(reason, JoinSearchReason::kUnresolvedColumns);
  EXPECT_EQ(RebuildJoinRegions(open).root, open.root);
}

TEST(JoinRegionTest, MarkComesFromItsJoinAndCannotSupplyABooleanHashKey) {
  const auto table = std::make_shared<testing::FakeTable>(testing::AllTypesSchema(), 100);
  const auto scan = [&](ColumnId id, int field) {
    return Node(ScanNode{.table = table, .table_name = "t", .fields = {field}, .ids = {id}});
  };
  constexpr ColumnId kA{1};
  constexpr ColumnId kD{2};
  constexpr ColumnId kMark{3};
  constexpr ColumnId kFlag{4};
  const auto marked = Node(JoinNode{.kind = JoinKind::kMark,
                                    .left = scan(kA, 2),
                                    .right = scan(kD, 2),
                                    .keys = {{.left = {.id = kA}, .right = {.id = kD}}},
                                    .mark = kMark});
  constexpr auto kMode = JoinRegionMode::kDirected;
  const auto region = ExtractJoinRegion(marked, kMode);
  if (!region) {
    FAIL() << "Expected an ordinary mark region";
  }
  const auto& mark = region->SourceOf(kMark);
  ASSERT_TRUE(mark.is_mark);
  EXPECT_EQ(region->joins.at(mark.producer).node().mark, kMark);
  EXPECT_NE(mark.Visibility(), region->SourceOf(kD).Visibility());
  EXPECT_NE(mark.Visibility(), region->SourceOf(kA).Visibility());
  // BOOLEAN comparisons have to remain residuals on either side.
  const auto flags = scan(kFlag, 7);
  const BoundColumn a{.id = kMark, .type = LogicalType::kBoolean};
  const BoundColumn b{.id = kFlag, .type = LogicalType::kBoolean};
  testing::TraceRecorder events;
  PlannerTrace trace(events, {.rule = "mark_dependency"});
  const auto hash =
      Node(JoinNode{.left = marked, .right = flags, .keys = {{.left = a, .right = b}}});
  EXPECT_FALSE(ExtractJoinRegion(hash, kMode, nullptr, nullptr, &trace));
  const auto* rejected = events.Find("mark_dependency", "mark_key");
  ASSERT_NE(rejected, nullptr);
  EXPECT_EQ(rejected->node_id, trace.NodeId(hash));
  EXPECT_EQ(testing::Fact(*rejected, "left_mark"), mark.Visibility());
  EXPECT_EQ(testing::Fact(*rejected, "right_mark"), 0);
  EXPECT_FALSE(ExtractJoinRegion(
      Node(JoinNode{.left = flags, .right = marked, .keys = {{.left = b, .right = a}}}), kMode));

  // The mark reads one key, yet its consumer depends on both matching inputs.
  constexpr ColumnId kExtra{5};
  auto producer = std::get<JoinNode>(*marked);
  producer.right = Node(JoinNode{.left = producer.right,
                                 .right = scan(kExtra, 2),
                                 .keys = {{.left = {.id = kD}, .right = {.id = kExtra}}}});
  const auto read = std::make_shared<const Expr>(
      Expr{.node = ColumnExpr{.id = kMark}, .type = LogicalType::kBoolean});
  const auto consumer = Node(JoinNode{.left = Node(producer), .right = flags, .residual = {read}});
  const auto anchored = ExtractJoinRegion(consumer, kMode, nullptr, nullptr, &trace);
  if (!anchored) {
    FAIL() << "Expected the residual to consume the mark";
  }
  const auto* event = events.Find("mark_dependency", "residual_anchor");
  ASSERT_NE(event, nullptr);
  EXPECT_EQ(event->node_id, trace.NodeId(consumer));
  EXPECT_EQ(testing::Fact(*event, "operator"), 2);
  EXPECT_EQ(testing::Fact(*event, "producer"), 1);
  EXPECT_EQ(testing::Fact(*event, "mark"), MarkBit(1));
  EXPECT_EQ(testing::Fact(*event, "required"), JoinVertex(1) | JoinVertex(2));
  const auto& residual = anchored->joins.back().residuals.at(0);
  EXPECT_EQ(testing::Fact(*event, "predicate"), Narrow<int64_t>(residual.predicate.index));
  EXPECT_EQ(testing::Fact(*event, "required"), residual.inputs);
}

TEST(JoinRegionTest, OversizedRegionFallsBackAndItsBoundedChildStillRoundTrips) {
  const auto table = std::make_shared<testing::FakeTable>(testing::AllTypesSchema(), 100);
  const auto scan = [&](ColumnId id) {
    return Node(ScanNode{.table = table, .table_name = "t", .fields = {2}, .ids = {id}});
  };
  constexpr ColumnId kFirst{1};
  LogicalPlan plan{.root = scan(kFirst), .output = {{.name = "a", .id = kFirst}}};
  for (std::uint32_t i = 2; i <= kSearchRelations + 1; ++i) {
    const ColumnId id{i};
    plan.root = Node(JoinNode{.left = plan.root,
                              .right = scan(id),
                              .keys = {{.left = {.id = kFirst}, .right = {.id = id}}}});
    plan.output.push_back({.name = "x", .id = id});
  }
  ASSERT_FALSE(PositionMismatch(plan));
  bool oversized = false;
  JoinSearchReason reason{};
  testing::TraceRecorder events;
  PlannerTrace trace(events);
  EXPECT_FALSE(ExtractJoinRegion(plan.root, JoinRegionMode::kInner, &oversized, &reason, &trace));
  EXPECT_TRUE(oversized);
  EXPECT_EQ(reason, JoinSearchReason::kVertexLimit);
  const auto& top = std::get<JoinNode>(*plan.root);
  const auto* limit = events.Find("extraction", "vertex_limit");
  ASSERT_NE(limit, nullptr);
  EXPECT_EQ(limit->node_id, trace.NodeId(top.right));
  EXPECT_EQ(testing::Fact(*limit, "input"), Narrow<int64_t>(kSearchRelations));
  EXPECT_EQ(testing::Fact(*limit, "limit"), Narrow<int64_t>(kSearchRelations));
  const auto region = ExtractJoinRegion(top.left, JoinRegionMode::kInner, &oversized, &reason);
  EXPECT_FALSE(oversized);
  EXPECT_EQ(reason, JoinSearchReason::kNone);
  if (!region) {
    FAIL() << Explain(plan);
  }
  EXPECT_EQ(region->inputs.size(), kSearchRelations);
  const auto rebuilt = RebuildJoinRegions(plan);
  ExpectSamePlan(plan, rebuilt);
  EXPECT_NE(std::get<JoinNode>(*rebuilt.root).left, top.left);

  // The oversized left input must also decline its parent join and the projection
  // above it. Neither can use the partially numbered inputs of the failed region.
  constexpr ColumnId kExtra{14};
  const auto parent = Node(JoinNode{.left = plan.root,
                                    .right = scan(kExtra),
                                    .keys = {{.left = {.id = kFirst}, .right = {.id = kExtra}}}});
  const LogicalPlan projected{
      .root = Node(ProjectNode{.input = parent, .columns = {{.id = kFirst}}, .ids = {kFirst}}),
      .output = {plan.output.front()}};
  EXPECT_FALSE(ExtractJoinRegion(projected.root));
  ExpectSamePlan(projected, RebuildJoinRegions(projected));
}

}  // namespace
}  // namespace antb1::plan
