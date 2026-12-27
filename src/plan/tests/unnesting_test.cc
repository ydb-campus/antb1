#include "../unnesting.h"

#include <array>
#include <cstddef>
#include <format>
#include <functional>
#include <limits>
#include <optional>
#include <string>
#include <string_view>
#include <tuple>
#include <utility>
#include <variant>
#include <vector>

#include <arrow/result.h>
#include <gtest/gtest.h>

#include "antb1/common/int128.h"
#include "antb1/plan/binder.h"
#include "antb1/plan/explain.h"
#include "antb1/plan/join_search_details.h"
#include "antb1/plan/logical_plan.h"
#include "antb1/plan/optimizer.h"
#include "antb1/plan/plan_options.h"
#include "antb1/plan/sql_status.h"
#include "antb1/sql/parser.h"

#include "../join_statistics.h"
#include "plan_test_util.h"
#include "trace_test_util.h"

namespace antb1::plan {
namespace {

using testing::BindSql;
using testing::MakeCatalog;

// The first dependent join of `node`, its right input rewritten by `f`, the rest as it was.
LogicalNodePtr WithRight(const LogicalNodePtr& node,
                         const std::function<LogicalNodePtr(const LogicalNodePtr&)>& f) {
  if (const auto* dependent = std::get_if<DependentJoinNode>(node.get())) {
    DependentJoinNode out = *dependent;
    out.right = f(out.right);
    return std::make_shared<const LogicalNode>(std::move(out));
  }
  std::vector<LogicalNodePtr> inputs = InputsOf(*node);
  for (LogicalNodePtr& input : inputs) {
    if (input != nullptr && FirstDependentJoin(input) != nullptr) {
      input = WithRight(input, f);
      return WithInputs(*node, std::move(inputs));
    }
  }
  return node;
}

// The first dependent join of `node`, its kind replaced, and its mark (none by default).
LogicalNodePtr WithKind(const LogicalNodePtr& node, JoinKind kind, ColumnId mark = kNoColumnId) {
  if (const auto* dependent = std::get_if<DependentJoinNode>(node.get())) {
    DependentJoinNode out = *dependent;
    out.kind = kind;
    out.mark = mark;
    return std::make_shared<const LogicalNode>(std::move(out));
  }
  std::vector<LogicalNodePtr> inputs = InputsOf(*node);
  for (LogicalNodePtr& input : inputs) {
    if (input != nullptr && FirstDependentJoin(input) != nullptr) {
      input = WithKind(input, kind, mark);
      return WithInputs(*node, std::move(inputs));
    }
  }
  return node;
}

// The first dependent join of `node` made a mark (ADR 0041's SQ8), under a fresh id: the dependent
// join the binder plants for a correlated EXISTS under OR, NOT or CASE.
LogicalNodePtr AsMark(const LogicalNodePtr& node) {
  return WithKind(node, JoinKind::kMark, ColumnId{std::to_underlying(MaxColumnId(*node)) + 1});
}

// `node`'s correlated filter -- the first Filter over a Compute -- rewritten by `f`.
LogicalNodePtr WithFilter(const LogicalNodePtr& node,
                          const std::function<FilterNode(const FilterNode&)>& f) {
  if (const auto* filter = std::get_if<FilterNode>(node.get());
      filter != nullptr && std::holds_alternative<ComputeNode>(*filter->input)) {
    return std::make_shared<const LogicalNode>(f(*filter));
  }
  std::vector<LogicalNodePtr> inputs = InputsOf(*node);
  if (inputs.size() != 1) {
    return node;
  }
  inputs.front() = WithFilter(inputs.front(), f);
  return WithInputs(*node, std::move(inputs));
}

// `node`'s static aggregate, each call rewritten by `f`.
LogicalNodePtr WithAggregate(const LogicalNodePtr& node,
                             const std::function<AggregateCall(const AggregateCall&)>& f) {
  if (const auto* aggregate = std::get_if<AggregateNode>(node.get())) {
    AggregateNode out = *aggregate;
    for (AggregateCall& call : out.aggregates) {
      call = f(call);
    }
    return std::make_shared<const LogicalNode>(std::move(out));
  }
  std::vector<LogicalNodePtr> inputs = InputsOf(*node);
  if (inputs.size() != 1) {
    return node;
  }
  inputs.front() = WithAggregate(inputs.front(), f);
  return WithInputs(*node, std::move(inputs));
}

// A subtree as EXPLAIN shows a plan's nodes: one line per node, inputs indented below it.
std::string TreeText(const LogicalNodePtr& node, std::size_t depth = 0) {
  if (node == nullptr) {
    return "";
  }
  std::string text = std::string(2 * depth, ' ') + ExplainNode(*node) + "\n";
  for (const LogicalNodePtr& input : InputsOf(*node)) {
    text += TreeText(input, depth + 1);
  }
  return text;
}

constexpr std::string_view kExists =
    "SELECT i16 FROM t WHERE EXISTS (SELECT 1 FROM u WHERE u.i16 = t.i16 AND u.i32 > 0)";
constexpr std::string_view kNotExists =
    "SELECT i16 FROM t WHERE NOT EXISTS (SELECT 1 FROM u WHERE u.i16 = t.i16)";
constexpr std::string_view kScalar =
    "SELECT i16 FROM t WHERE i32 > (SELECT MAX(u.i32) FROM u WHERE u.i64 = t.i64)";

// Exercise the same bound tree both ways, including the first error on a failed retry.
arrow::Result<LogicalNodePtr> UnnestWithParity(const LogicalNodePtr& root,
                                               testing::TraceRecorder& sink,
                                               UnnestReport* report = nullptr) {
  const auto plain = Unnest(root, kBuildSideRatio, report);
  UnnestReport traced_report;
  PlannerTrace trace(sink);
  trace.Start();
  const auto traced =
      Unnest(root, kBuildSideRatio, report != nullptr ? &traced_report : nullptr, &trace);
  trace.Finish(traced.ok());
  EXPECT_EQ(traced.status().ToString(), plain.status().ToString());
  if (traced.ok() && plain.ok()) {
    EXPECT_EQ(TreeText(*traced), TreeText(*plain));
  }
  if (report != nullptr) {
    EXPECT_EQ(traced_report.join_backs.size(), report->join_backs.size());
  }
  return plain;
}

// The refusal Unnest gives the bound `sql` with `change` applied to its plan, or "" where it
// answers.
std::string RefusalOf(std::string_view sql,
                      const std::function<LogicalNodePtr(const LogicalNodePtr&)>& change,
                      std::string_view reason = {}) {
  const Catalog catalog = MakeCatalog();
  auto plan = BindSql(sql, catalog);
  EXPECT_TRUE(plan.ok()) << sql << ": " << plan.status().ToString();
  if (!plan.ok()) {
    return "<bind error>";
  }
  testing::TraceRecorder sink;
  const auto out = UnnestWithParity(change(plan->root), sink);
  if (!reason.empty()) {
    EXPECT_NE(sink.Find("unnest_refusal", reason), nullptr) << sql << ": " << reason;
  }
  if (out.ok()) {
    return "";
  }
  EXPECT_NE(GetSqlError(out.status()), nullptr) << out.status().ToString();
  return out.status().message();
}

// ADR 0041's decision 16: a dependent join is unnested by its kind's traits. A semi, anti or mark
// join takes its correlated conjuncts (lift mode), a one-row join appends a static aggregate's row
// (value mode), and every other kind -- one whose join takes no residual, or that the binder never
// makes dependent -- keeps the one refusal it has always had.
TEST(UnnestingTest, OnlySupportedDependentKindsAreUnnested) {
  for (const JoinKind kind : {JoinKind::kInner, JoinKind::kLeft, JoinKind::kSemi, JoinKind::kAnti,
                              JoinKind::kNullAwareAnti, JoinKind::kOneRow, JoinKind::kFull,
                              JoinKind::kNullAwareMark, JoinKind::kMark, JoinKind::kSingle}) {
    SCOPED_TRACE(ToString(kind));
    const std::string refusal = RefusalOf(
        kind == JoinKind::kOneRow ? kScalar : kExists, [kind](const LogicalNodePtr& root) {
          return kind == JoinKind::kMark ? AsMark(root) : WithKind(root, kind);
        });
    switch (kind) {
      case JoinKind::kSemi:
      case JoinKind::kAnti:
      case JoinKind::kOneRow:
      case JoinKind::kSingle:
      case JoinKind::kMark:
        EXPECT_EQ(refusal, "");
        break;
      default:
        EXPECT_EQ(refusal, "a correlated subquery is not supported");
    }
  }
}

TEST(UnnestingTest, UnsupportedWindowInCorrelatedInputIsABarrier) {
  for (const std::string_view text : {kExists, kNotExists, kScalar}) {
    const std::string refusal = RefusalOf(text, [](const LogicalNodePtr& root) {
      return WithRight(root, [](const LogicalNodePtr& input) {
        return std::make_shared<const LogicalNode>(WindowNode{.input = input});
      });
    });
    EXPECT_NE(refusal.find("W11g/SQ17"), std::string::npos) << refusal;
  }
}

TEST(UnnestingTest, WindowAggregateReductionChecksCardinalityAndArguments) {
  const Catalog catalog = MakeCatalog();
  for (const auto& [sql, keep_window] : {
           std::pair{"SELECT (SELECT DISTINCT COUNT(*) FILTER (WHERE i.i16 < o.i16) OVER () "
                     "FROM t i) FROM u o",
                     false},
           std::pair{"SELECT (SELECT DISTINCT COUNT(*) FILTER (WHERE i.i16 < o.i16) OVER () "
                     "FROM u i) FROM t o",
                     true},
           std::pair{"SELECT (SELECT DISTINCT COUNT(*) FILTER (WHERE i.i16 < o.i16) OVER () "
                     "FROM t i) FROM ok o",
                     true},
           std::pair{"SELECT (SELECT DISTINCT COUNT(*) FILTER (WHERE i.i16 < (o.i16 % 3)) OVER () "
                     "FROM t i) FROM u o",
                     true},
           std::pair{"SELECT (SELECT DISTINCT SUM(i.i16) FILTER (WHERE i.i16 < o.i16) OVER () "
                     "FROM u i) FROM t o",
                     false},
           std::pair{"SELECT (SELECT DISTINCT MAX(o.i16) FILTER (WHERE i.i16 = o.i16) OVER () "
                     "FROM t i) FROM u o",
                     true},
           std::pair{"SELECT (SELECT DISTINCT COUNT(i.i32) FILTER (WHERE i.i16 = o.i16) OVER () "
                     "FROM t i) FROM u o",
                     true},
       }) {
    SCOPED_TRACE(sql);
    auto plan = BindSql(sql, catalog);
    ASSERT_TRUE(plan.ok()) << plan.status().ToString();
    UnnestReport report{.join_backs = {{}}};
    testing::TraceRecorder sink;
    PlannerTrace trace(sink);
    trace.Start();
    const auto out = Unnest(plan->root, kBuildSideRatio, &report, &trace);
    trace.Finish(out.ok());
    ASSERT_TRUE(out.ok()) << out.status().ToString();
    EXPECT_NE(sink.Find("window", keep_window ? "partition_by_binding" : "scalar_aggregate"),
              nullptr);
    const std::string tree = TreeText(*out);
    EXPECT_EQ(tree.contains("Window ["), keep_window) << tree;
    if (keep_window) {
      EXPECT_EQ(report.join_backs.size(), 1U);
    }
  }
}

// ADR 0041's SQ8: a dependent mark is lifted as a semi join is -- an `=` key, an IS NOT DISTINCT
// FROM key (NULL-equal), a residual over both sides and an outer-only one (a residual, never a
// filter on the outer rows, whose marks it would lose), the inner-only conjunct left below -- into
// a mark join building on its right input. It keeps the mark's id, so that what reads the mark
// above still finds it, and every left row: its estimate is the left input's.
TEST(UnnestingTest, ALiftedMarkKeepsItsIdKeysAndResiduals) {
  const Catalog catalog = MakeCatalog();
  auto plan = BindSql(
      "SELECT i16 FROM t WHERE EXISTS (SELECT 1 FROM u WHERE u.i16 = t.i16 AND "
      "u.i64 IS NOT DISTINCT FROM t.i64 AND u.i32 > t.i32 AND t.i32 > 0 AND u.i32 < 9)",
      catalog);
  ASSERT_TRUE(plan.ok()) << plan.status().ToString();
  const LogicalNodePtr marked = AsMark(plan->root);
  const ColumnId mark = FirstDependentJoin(marked)->mark;
  testing::TraceRecorder sink;
  PlannerTrace trace(sink);
  trace.Start();
  const arrow::Result<LogicalNodePtr> out = Unnest(marked, kBuildSideRatio, nullptr, &trace);
  trace.Finish(out.ok());
  ASSERT_TRUE(out.ok()) << out.status().ToString();
  EXPECT_NE(sink.Find("descent", "correlated_filter"), nullptr);
  EXPECT_NE(sink.Find("exists", "lift_predicates"), nullptr);
  for (const auto* reason :
       {"equality_key", "null_equal_key", "mixed_residual", "outer_residual"}) {
    const auto* decision = sink.Find("lift_conjunct", reason);
    ASSERT_NE(decision, nullptr) << reason;
    EXPECT_TRUE(testing::Fact(*decision, "predicate").has_value());
  }
  const auto* build = sink.Find("lift_build");
  ASSERT_NE(build, nullptr);
  EXPECT_EQ(testing::Fact(*build, "build_left"), 0);
  EXPECT_EQ(testing::Fact(*build, "keys"), 2);
  EXPECT_EQ(testing::Fact(*build, "residuals"), 2);
  EXPECT_EQ(TreeText(*out),
            "Project i16\n"
            "  Join MARK build=right keys=[\"t.i16\" = \"u.i16\", \"t.i64\" IS NOT DISTINCT FROM "
            "\"u.i64\"] residual=[(u.i32 > t.i32), (t.i32 > 0)]\n"
            "    Scan table=t source=fake columns=[i16, i32, i64, u16, h, d, s, dt, bad, \"Mixed "
            "Case\", from]\n"
            "    Filter i32 < 9\n"
            "      Scan table=u source=fake columns=[i16, i32, i64, u16, h, d, s, dt, bad, \"Mixed "
            "Case\", from]\n");
  const auto* project = std::get_if<ProjectNode>(out->get());
  ASSERT_NE(project, nullptr);
  const auto* join = std::get_if<JoinNode>(project->input.get());
  ASSERT_NE(join, nullptr);
  EXPECT_NE(mark, kNoColumnId);
  EXPECT_EQ(join->mark, mark);
  ASSERT_EQ(join->keys.size(), 2U);
  EXPECT_FALSE(join->keys[0].null_equal);
  EXPECT_TRUE(join->keys[1].null_equal);
  EXPECT_EQ(join->build, BuildSide::kRight);
  EXPECT_EQ(join->estimate, EstimateRows(*join->left));
  const std::vector<ColumnId> outputs = OutputIds(*project->input);
  EXPECT_EQ(outputs.back(), mark);
}

TEST(UnnestingTest, AMarkWithoutAKeyUsesItsResidual) {
  const auto plan = BindSql("SELECT i16 FROM t WHERE EXISTS (SELECT 1 FROM u WHERE u.i32 > t.i32)",
                            MakeCatalog());
  ASSERT_TRUE(plan.ok()) << plan.status();
  const auto out = Unnest(AsMark(plan->root), kBuildSideRatio);
  ASSERT_TRUE(out.ok()) << out.status();
  const auto& join = std::get<JoinNode>(*std::get<ProjectNode>(**out).input);
  EXPECT_EQ(join.kind, JoinKind::kMark);
  EXPECT_TRUE(join.keys.empty());
  EXPECT_EQ(join.residual.size(), 1U);
  EXPECT_NE(join.mark, kNoColumnId);
}

// A dependent join whose mark disagrees with its kind is a binder bug, which the pass reports as an
// internal error (exit 70) rather than leave to ResolvePositions, which would abort the process: a
// mark without its id, and a semi join with one.
TEST(UnnestingTest, ADependentJoinWhoseMarkDisagreesWithItsKindIsAnInternalError) {
  const Catalog catalog = MakeCatalog();
  auto plan = BindSql(kExists, catalog);
  ASSERT_TRUE(plan.ok()) << plan.status().ToString();
  testing::TraceRecorder sink;
  const auto without = UnnestWithParity(WithKind(plan->root, JoinKind::kMark), sink);
  ASSERT_TRUE(without.status().IsNotImplemented()) << without.status().ToString();
  EXPECT_NE(sink.Find("unnest_proof", "inconsistent_mark"), nullptr);
  EXPECT_NE(sink.Find("dependent_join", "invariant_failed"), nullptr);
  EXPECT_EQ(GetSqlError(without.status()), nullptr);
  EXPECT_EQ(without.status().message(),
            "the unnesting pass met a MARK dependent join without a mark");
  const arrow::Result<LogicalNodePtr> with =
      Unnest(WithKind(plan->root, JoinKind::kSemi, FirstDependentJoin(AsMark(plan->root))->mark),
             kBuildSideRatio);
  ASSERT_TRUE(with.status().IsNotImplemented()) << with.status().ToString();
  EXPECT_EQ(with.status().message(), "the unnesting pass met a SEMI dependent join with a mark");
}

// Decision 17: the descent has a rule per node type, and each mode declines the nodes it has no
// rule for yet with its shape message, whatever the node: one the binder never puts on the way
// (a LIMIT, a grouping, grouping sets, a join, a union, a set operation, a second dependent join,
// a bare leaf), or a mode's own misfit (an aggregate under EXISTS, a sort over a scalar's
// aggregate). Each node stands directly under the dependent join, above the block.
TEST(UnnestingTest, EachModeRefusesTheNodesItHasNoRuleFor) {
  const auto over = [](const std::function<LogicalNode(const LogicalNodePtr&)>& make) {
    return [make](const LogicalNodePtr& root) {
      return WithRight(root, [&make](const LogicalNodePtr& right) {
        return std::make_shared<const LogicalNode>(make(right));
      });
    };
  };
  const std::vector<std::pair<std::string, std::function<LogicalNode(const LogicalNodePtr&)>>>
      nodes = {
          {"a Limit",
           [](const LogicalNodePtr& in) {
             return LogicalNode(LimitNode{.input = in, .limit = 1, .offset = 0, .span = {}});
           }},
          {"a Sort",
           [](const LogicalNodePtr& in) {
             return LogicalNode(SortNode{.input = in, .keys = {}, .span = {}});
           }},
          {"an Aggregate",
           [](const LogicalNodePtr& in) {
             return LogicalNode(AggregateNode{.input = in, .aggregates = {}, .span = {}});
           }},
          {"a GroupAggregate",
           [](const LogicalNodePtr& in) {
             return LogicalNode(GroupAggregateNode{
                 .input = in, .keys = {}, .key_ids = {}, .aggregates = {}, .span = {}});
           }},
          {"a GroupingSets",
           [](const LogicalNodePtr& in) {
             return LogicalNode(GroupingSetsNode{.input = in,
                                                 .keys = {},
                                                 .key_ids = {},
                                                 .sets = {{}},
                                                 .aggregates = {},
                                                 .grouping = {},
                                                 .span = {}});
           }},
          {"a Join",
           [](const LogicalNodePtr& in) {
             ColumnId last = MaxColumnId(*in);
             return LogicalNode(JoinNode{.kind = JoinKind::kInner,
                                         .left = in,
                                         .right = CloneWithFreshIds(in, last),
                                         .keys = {},
                                         .residual = {},
                                         .build = BuildSide::kRight,
                                         .span = {}});
           }},
          {"a second DependentJoin",
           [](const LogicalNodePtr& in) {
             ColumnId last = MaxColumnId(*in);
             return LogicalNode(DependentJoinNode{.kind = JoinKind::kSemi,
                                                  .left = in,
                                                  .right = CloneWithFreshIds(in, last),
                                                  .span = {}});
           }},
          {"a SetOperation",
           [](const LogicalNodePtr& in) {
             ColumnId last = MaxColumnId(*in);
             return LogicalNode(SetOperationNode{.inputs = {in, CloneWithFreshIds(in, last)},
                                                 .columns = {},
                                                 .ids = {},
                                                 .formula = {},
                                                 .span = {}});
           }},
          {"a UnionAll",
           [](const LogicalNodePtr& in) {
             return LogicalNode(UnionAllNode{.inputs = {in}, .columns = {}, .ids = {}, .span = {}});
           }},
  };
  constexpr std::string_view kLift = "over a block that is not a plain FROM and WHERE";
  constexpr std::string_view kValue =
      "over a block that is not an ungrouped aggregate over its correlation";
  for (const auto& [name, make] : nodes) {
    SCOPED_TRACE(name);
    // SQ8b answers LIMIT and grouped EXISTS. SQ10 answers this join because the clone
    // carries the same binding keys. SQ14 also answers a scalar LIMIT.
    const std::string exists = RefusalOf(kExists, over(make));
    const std::string not_exists = RefusalOf(kNotExists, over(make));
    if (name == "a Sort" || name == "a Limit" || name == "a GroupAggregate" || name == "a Join" ||
        name == "a second DependentJoin") {
      EXPECT_EQ(exists, "");
      EXPECT_EQ(not_exists, "");
    } else {
      EXPECT_EQ(exists, std::format("a correlated EXISTS {} is not supported", kLift));
      EXPECT_EQ(not_exists, std::format("a correlated NOT EXISTS {} is not supported", kLift));
    }
    const auto scalar = RefusalOf(kScalar, over(make));
    if (name == "a second DependentJoin" || name == "a Limit") {
      EXPECT_EQ(scalar, "");
    } else {
      EXPECT_EQ(scalar, std::format("a correlated scalar subquery {} is not supported", kValue));
    }
  }
  // A leaf in place of the block, and a join or a union over it: no correlated filter on the way.
  const Catalog catalog = MakeCatalog();
  auto leaf = BindSql("SELECT i16 FROM ok", catalog);
  ASSERT_TRUE(leaf.ok()) << leaf.status().ToString();
  const auto replaced = [&leaf](const LogicalNodePtr& root) {
    return WithRight(root, [&leaf](const LogicalNodePtr& right) {
      ColumnId last = MaxColumnId(*right);
      return CloneWithFreshIds(leaf->root, last);
    });
  };
  EXPECT_EQ(RefusalOf(kExists, replaced),
            std::format("a correlated EXISTS {} is not supported", kLift));
  EXPECT_EQ(RefusalOf(kScalar, replaced),
            std::format("a correlated scalar subquery {} is not supported", kValue));
  const auto counted = [](const LogicalNodePtr& root) {
    return WithRight(root, [](const LogicalNodePtr& /*right*/) {
      return std::make_shared<const LogicalNode>(
          RowCountNode{.table = nullptr, .table_name = "t", .id = ColumnId{900}, .span = {}});
    });
  };
  EXPECT_EQ(RefusalOf(kExists, counted),
            std::format("a correlated EXISTS {} is not supported", kLift));
  EXPECT_EQ(RefusalOf(kScalar, counted),
            std::format("a correlated scalar subquery {} is not supported", kValue));
}

// Decision 17's first row: each conjunct of the correlated filter is a kIsTrue over a column its
// Compute defines; any other is refused in each mode's words.
TEST(UnnestingTest, AConjunctTheFilterRuleDoesNotRecognizeIsRefused) {
  const auto unrecognized = [](const LogicalNodePtr& root) {
    return WithRight(root, [](const LogicalNodePtr& right) {
      return WithFilter(right, [](const FilterNode& filter) {
        FilterNode out = filter;
        out.predicates.front().kind = Predicate::Kind::kIsNotNull;
        return out;
      });
    });
  };
  EXPECT_EQ(RefusalOf(kExists, unrecognized),
            "a correlated EXISTS whose correlated conjunct the pass does not recognize is not "
            "supported");
  EXPECT_EQ(RefusalOf(kScalar, unrecognized),
            "a correlated scalar subquery whose correlated conjunct the pass does not recognize is "
            "not supported");
  // Two defects: the checks keep their order, the aggregate's calls before the conjuncts, so the
  // refusal is the calls'. The single value is the one call the rule refuses, and only a plan built
  // by hand puts one under a dependent join.
  const auto single_value = [&unrecognized](const LogicalNodePtr& root) {
    return WithRight(unrecognized(root), [](const LogicalNodePtr& right) {
      return WithAggregate(right, [](AggregateCall call) {
        call.kind = AggKind::kSingleValue;
        return call;
      });
    });
  };
  EXPECT_EQ(RefusalOf(kScalar, single_value),
            "a correlated scalar subquery whose aggregate is a single value is not supported");
}

// Decision 19: a static aggregate's empty values. COUNT in each spelling, and a sum of counts, is
// 0; every other call NULL; each of the call's type.
TEST(UnnestingTest, EmptyValuesFollowDecisionNineteen) {
  for (const AggKind kind :
       {AggKind::kCountStar, AggKind::kCount, AggKind::kSum, AggKind::kAvg, AggKind::kMin,
        AggKind::kMax, AggKind::kCountDistinct, AggKind::kSumCounts, AggKind::kStddevSamp,
        AggKind::kStddevPop, AggKind::kVarSamp, AggKind::kVarPop, AggKind::kSingleValue}) {
    const LogicalType type = kind == AggKind::kAvg ? LogicalType::kDouble : LogicalType::kBigInt;
    const EmptyValue value = EmptyValueOf(AggregateCall{.kind = kind, .arg = {}, .type = type});
    const Constant* constant = value.has_value() ? &*value : nullptr;
    ASSERT_NE(constant, nullptr);
    EXPECT_EQ(constant->type, type);
    const bool count = kind == AggKind::kCountStar || kind == AggKind::kCount ||
                       kind == AggKind::kCountDistinct || kind == AggKind::kSumCounts;
    if (count) {
      EXPECT_EQ(std::get<Int128>(constant->value), Int128{0});
    } else {
      EXPECT_TRUE(std::holds_alternative<std::monostate>(constant->value));
    }
  }
}

// ---- decision 20: the consumer proof ----

constexpr ColumnId kValue{50};  // the column the dependent join appends
constexpr ColumnId kOuter{51};  // an outer column

BoundColumn Bigint(ColumnId id) {
  return BoundColumn{.id = id, .name = "c", .type = LogicalType::kBigInt};
}

LogicalNode FilterOf(std::vector<Predicate> predicates) {
  return FilterNode{.input = nullptr, .predicates = std::move(predicates), .span = {}};
}

Predicate Compare(ColumnId column, CompareOp op, int64_t constant) {
  return Predicate{.kind = Predicate::Kind::kCompare,
                   .column = Bigint(column),
                   .op = op,
                   .constant = Constant{.type = LogicalType::kBigInt, .value = Int128{constant}}};
}

Predicate CompareColumns(ColumnId column, CompareOp op, ColumnId other) {
  return Predicate{.kind = Predicate::Kind::kCompareColumns,
                   .column = Bigint(column),
                   .other = Bigint(other),
                   .op = op};
}

// A node on the proof's way and the input of it the walk came up from (0: its left).
struct Above {
  LogicalNode node;
  std::size_t input = 0;
};

JoinBack Proof(const std::vector<Above>& above_root_first, EmptyValue value) {
  std::vector<Ancestor> above;
  above.reserve(above_root_first.size());
  for (const Above& step : above_root_first) {
    above.push_back(Ancestor{.node = &step.node, .input = step.input});
  }
  return ProveJoinBack(above, {{kValue, std::move(value)}});
}

JoinBack Proof(const std::vector<LogicalNode>& above_root_first, EmptyValue value) {
  std::vector<Above> above;
  above.reserve(above_root_first.size());
  for (const LogicalNode& node : above_root_first) {
    above.push_back(Above{.node = node, .input = 0});
  }
  return Proof(above, std::move(value));
}

// A join of `kind` with nothing but its kind set; `key` reads the value where it is set.
LogicalNode JoinOf(JoinKind kind, bool key_reads_value = false) {
  JoinNode join;
  join.kind = kind;
  if (key_reads_value) {
    join.keys.push_back(JoinKey{.left = Bigint(kValue), .right = Bigint(kOuter)});
  }
  return join;
}

EmptyValue NullValue() { return Constant{.type = LogicalType::kBigInt, .value = std::monostate{}}; }

// A comparison of the value is true for no row where the value is NULL, whatever its other side:
// the INNER join back loses no row SQL keeps.
TEST(UnnestingTest, TheProofAcceptsAComparisonOverAnEmptyValueOfNull) {
  EXPECT_EQ(Proof({FilterOf({CompareColumns(kOuter, CompareOp::kGt, kValue)})}, NullValue()),
            JoinBack::kInner);
  EXPECT_EQ(Proof({FilterOf({Compare(kValue, CompareOp::kLt, 3)})}, NullValue()), JoinBack::kInner);
  // Through a strict Compute: 2 * v is NULL where v is.
  const ExprPtr v = std::make_shared<const Expr>(
      Expr{.node = ColumnExpr{.id = kValue}, .type = LogicalType::kBigInt, .name = "v"});
  const ExprPtr two_v = std::make_shared<const Expr>(Expr{
      .node = ArithExpr{.op = ArithOp::kMultiply,
                        .left = std::make_shared<const Expr>(Expr{
                            .node = ConstantExpr{.value = Constant{.type = LogicalType::kBigInt,
                                                                   .value = Int128{2}}},
                            .type = LogicalType::kBigInt,
                            .name = "2"}),
                        .right = v},
      .type = LogicalType::kBigInt,
      .name = "2 * v"});
  constexpr ColumnId kTwoV{52};
  EXPECT_EQ(Proof({FilterOf({CompareColumns(kTwoV, CompareOp::kGt, kOuter)}),
                   ComputeNode{.input = nullptr, .exprs = {two_v}, .ids = {kTwoV}, .span = {}}},
                  NullValue()),
            JoinBack::kInner);
}

// What can pass the empty value leaves the join back LEFT: IS NULL and the DISTINCT FROM pair, a
// Compute that is not strict, a node on the way that hides the value (a Project), and nothing above
// at all.
TEST(UnnestingTest, TheProofRefusesWhatCanPassTheEmptyValue) {
  EXPECT_EQ(
      Proof({FilterOf({Predicate{.kind = Predicate::Kind::kIsNull, .column = Bigint(kValue)}})},
            NullValue()),
      JoinBack::kLeft);
  for (const Predicate::Kind kind :
       {Predicate::Kind::kIsDistinct, Predicate::Kind::kIsNotDistinct}) {
    EXPECT_EQ(Proof({FilterOf({Predicate{
                        .kind = kind, .column = Bigint(kValue), .other = Bigint(kOuter)}})},
                    NullValue()),
              JoinBack::kLeft);
  }
  const ExprPtr v = std::make_shared<const Expr>(
      Expr{.node = ColumnExpr{.id = kValue}, .type = LogicalType::kBigInt, .name = "v"});
  const ExprPtr coalesce = std::make_shared<const Expr>(
      Expr{.node = CaseExpr{.whens = {nullptr}, .thens = {v}, .otherwise = v},
           .type = LogicalType::kBigInt,
           .name = "COALESCE(v, v)"});
  constexpr ColumnId kCoalesced{52};
  EXPECT_EQ(
      Proof({FilterOf({Compare(kCoalesced, CompareOp::kGt, 0)}),
             ComputeNode{.input = nullptr, .exprs = {coalesce}, .ids = {kCoalesced}, .span = {}}},
            NullValue()),
      JoinBack::kLeft);
  EXPECT_EQ(
      Proof({FilterOf({Compare(kValue, CompareOp::kGt, 0)}),
             ProjectNode{.input = nullptr, .columns = {}, .constants = {}, .ids = {}, .span = {}}},
            NullValue()),
      JoinBack::kLeft);
  EXPECT_EQ(Proof(std::vector<LogicalNode>{}, NullValue()), JoinBack::kLeft);
}

// ADR 0041's SQ5: a Filter none of whose conjuncts rejects the empty value only drops rows, so the
// walk passes it on to a later Filter that does -- one that reads no value (which SQ0 read as a
// refusal), and one that reads it without deciding. The first Filter that decides is the one.
TEST(UnnestingTest, TheProofPassesAFilterThatDecidesNothing) {
  const EmptyValue zero = Constant{.type = LogicalType::kBigInt, .value = Int128{0}};
  EXPECT_EQ(Proof({FilterOf({Compare(kValue, CompareOp::kGt, 0)}),
                   FilterOf({Compare(kOuter, CompareOp::kGt, 0)})},
                  NullValue()),
            JoinBack::kInner);
  EXPECT_EQ(Proof({FilterOf({Compare(kValue, CompareOp::kGt, 0)}),
                   FilterOf({Compare(kValue, CompareOp::kGe, 0)})},
                  zero),
            JoinBack::kInner);
  EXPECT_EQ(Proof({FilterOf({Compare(kValue, CompareOp::kGe, 0)}),
                   FilterOf({Compare(kValue, CompareOp::kGt, 0)})},
                  zero),
            JoinBack::kInner);
  EXPECT_EQ(Proof({FilterOf({Compare(kValue, CompareOp::kGe, 0)}),
                   FilterOf({Compare(kValue, CompareOp::kEq, 0)})},
                  zero),
            JoinBack::kLeft);
  // The accepted divergence of D24: a condition that fails only over the empty value stands below
  // the one that rejects it, so an INNER join back never computes it.
  constexpr ColumnId kCast{53};
  EXPECT_EQ(Proof({FilterOf({Compare(kValue, CompareOp::kGt, 0)}),
                   FilterOf({Compare(kCast, CompareOp::kGe, 0)}),
                   ComputeNode{.input = nullptr,
                               .exprs = {std::make_shared<const Expr>(
                                   Expr{.node = CastExpr{.operand = std::make_shared<const Expr>(
                                                             Expr{.node = ColumnExpr{.id = kValue},
                                                                  .type = LogicalType::kBigInt,
                                                                  .name = "v"})},
                                        .type = LogicalType::kUSmallInt,
                                        .name = "CAST(v AS USMALLINT)"})},
                               .ids = {kCast},
                               .span = {}}},
                  zero),
            JoinBack::kInner);
}

// A join reached from its left input that pads no left row decides each left row by that row and
// its right input alone, and keeps the row's columns: the walk passes it, also where its key reads
// the value. From its right input, or where it pads its left (FULL), it stops.
TEST(UnnestingTest, TheProofPassesAJoinReachedFromItsLeft) {
  for (const JoinKind kind :
       {JoinKind::kInner, JoinKind::kLeft, JoinKind::kSemi, JoinKind::kAnti,
        JoinKind::kNullAwareAnti, JoinKind::kOneRow, JoinKind::kNullAwareMark, JoinKind::kMark}) {
    SCOPED_TRACE(ToString(kind));
    for (const bool key : {false, true}) {
      EXPECT_EQ(Proof(std::vector<Above>{{.node = FilterOf({Compare(kValue, CompareOp::kGt, 0)}),
                                          .input = 0},
                                         {.node = JoinOf(kind, key), .input = 0}},
                      NullValue()),
                JoinBack::kInner);
      EXPECT_EQ(Proof(std::vector<Above>{{.node = FilterOf({Compare(kValue, CompareOp::kGt, 0)}),
                                          .input = 0},
                                         {.node = JoinOf(kind, key), .input = 1}},
                      NullValue()),
                JoinBack::kLeft);
    }
  }
  for (const std::size_t input : {std::size_t{0}, std::size_t{1}}) {
    EXPECT_EQ(Proof(std::vector<Above>{{.node = FilterOf({Compare(kValue, CompareOp::kGt, 0)}),
                                        .input = 0},
                                       {.node = JoinOf(JoinKind::kFull), .input = input}},
                    NullValue()),
              JoinBack::kLeft);
  }
}

// Every node that is no Compute, Filter or join reached from its left stops the walk: its rows
// depend on other rows (an aggregation, a sort, a limit, a set operation) or it hides the value.
TEST(UnnestingTest, TheProofStopsAtEveryOtherNode) {
  const std::vector<LogicalNode> stops = {
      ProjectNode{}, AggregateNode{}, GroupAggregateNode{}, GroupingSetsNode{}, SortNode{},
      LimitNode{},   UnionAllNode{},  SetOperationNode{},   DependentJoinNode{}};
  for (const LogicalNode& stop : stops) {
    for (const std::size_t input : {std::size_t{0}, std::size_t{1}}) {
      EXPECT_EQ(Proof(std::vector<Above>{{.node = FilterOf({Compare(kValue, CompareOp::kGt, 0)}),
                                          .input = 0},
                                         {.node = stop, .input = input}},
                      NullValue()),
                JoinBack::kLeft)
          << ExplainNode(stop);
    }
  }
}

// What the walk meets from where a value outside a condition stands (ADR 0041's SQ5b): a select
// item's comparison over the value is a Compute, which rejects nothing, so the Project above
// decides LEFT; and an aggregate's argument over the value stops at the aggregation, below any
// Filter over the aggregation that reads the value's column.
TEST(UnnestingTest, TheProofLeavesAValueOutsideAConditionLeft) {
  const ExprPtr v = std::make_shared<const Expr>(
      Expr{.node = ColumnExpr{.id = kValue}, .type = LogicalType::kBigInt, .name = "v"});
  const ExprPtr positive = std::make_shared<const Expr>(
      Expr{.node = PredicateExpr{.predicate = Compare(kValue, CompareOp::kGt, 0), .operands = {v}},
           .type = LogicalType::kBoolean,
           .name = "(v > 0)"});
  constexpr ColumnId kPositive{52};
  EXPECT_EQ(
      Proof({ProjectNode{.input = nullptr, .columns = {}, .constants = {}, .ids = {}, .span = {}},
             ComputeNode{.input = nullptr, .exprs = {positive}, .ids = {kPositive}, .span = {}}},
            NullValue()),
      JoinBack::kLeft);
  const ExprPtr product = std::make_shared<const Expr>(Expr{
      .node = ArithExpr{.op = ArithOp::kMultiply,
                        .left = std::make_shared<const Expr>(Expr{.node = ColumnExpr{.id = kOuter},
                                                                  .type = LogicalType::kBigInt,
                                                                  .name = "o"}),
                        .right = v},
      .type = LogicalType::kBigInt,
      .name = "o * v"});
  constexpr ColumnId kProduct{53};
  EXPECT_EQ(
      Proof({FilterOf({Compare(kValue, CompareOp::kGt, 0)}), GroupAggregateNode{},
             ComputeNode{.input = nullptr, .exprs = {product}, .ids = {kProduct}, .span = {}}},
            NullValue()),
      JoinBack::kLeft);
}

// What a Compute below a passed node derives from the value is tracked across it: 2 * v is NULL
// where v is, through an inner join and a Filter that decides nothing; COALESCE(v, v) is not known.
TEST(UnnestingTest, TheProofTracksComputesAcrossPassedNodes) {
  const ExprPtr v = std::make_shared<const Expr>(
      Expr{.node = ColumnExpr{.id = kValue}, .type = LogicalType::kBigInt, .name = "v"});
  const ExprPtr two_v = std::make_shared<const Expr>(Expr{
      .node = ArithExpr{.op = ArithOp::kMultiply,
                        .left = std::make_shared<const Expr>(Expr{
                            .node = ConstantExpr{.value = Constant{.type = LogicalType::kBigInt,
                                                                   .value = Int128{2}}},
                            .type = LogicalType::kBigInt,
                            .name = "2"}),
                        .right = v},
      .type = LogicalType::kBigInt,
      .name = "2 * v"});
  const ExprPtr coalesce = std::make_shared<const Expr>(
      Expr{.node = CaseExpr{.whens = {nullptr}, .thens = {v}, .otherwise = v},
           .type = LogicalType::kBigInt,
           .name = "COALESCE(v, v)"});
  constexpr ColumnId kDerived{52};
  EXPECT_EQ(
      Proof(
          std::vector<Above>{
              {.node = FilterOf({CompareColumns(kDerived, CompareOp::kGt, kOuter)}), .input = 0},
              {.node = JoinOf(JoinKind::kInner), .input = 0},
              {.node = FilterOf({Compare(kOuter, CompareOp::kGt, 0)}), .input = 0},
              {.node =
                   ComputeNode{.input = nullptr, .exprs = {two_v}, .ids = {kDerived}, .span = {}},
               .input = 0}},
          NullValue()),
      JoinBack::kInner);
  EXPECT_EQ(Proof(
                std::vector<Above>{
                    {.node = FilterOf({Compare(kDerived, CompareOp::kGt, 0)}), .input = 0},
                    {.node = JoinOf(JoinKind::kOneRow), .input = 0},
                    {.node =
                         ComputeNode{
                             .input = nullptr, .exprs = {coalesce}, .ids = {kDerived}, .span = {}},
                     .input = 0}},
                NullValue()),
            JoinBack::kLeft);
}

// An empty value that is no NULL -- COUNT's 0, which SQ6 answers -- is decided by the comparison
// over it: `v > 0` is false for 0, `v >= 0` true, and `v > o.x` depends on the outer row.
TEST(UnnestingTest, TheProofReadsAConstantEmptyValue) {
  const EmptyValue zero = Constant{.type = LogicalType::kBigInt, .value = Int128{0}};
  EXPECT_EQ(Proof({FilterOf({Compare(kValue, CompareOp::kGt, 0)})}, zero), JoinBack::kInner);
  EXPECT_EQ(Proof({FilterOf({Compare(kValue, CompareOp::kGe, 0)})}, zero), JoinBack::kLeft);
  EXPECT_EQ(Proof({FilterOf({CompareColumns(kValue, CompareOp::kGt, kOuter)})}, zero),
            JoinBack::kLeft);
}

// Every correlated scalar subquery of SUM, AVG, MIN or MAX under a comparison that rejects NULL
// proves its INNER join back, nested and stacked ones too; a dependent join with nothing above it
// -- a plan only a test builds -- does not.
TEST(UnnestingTest, EveryAnsweredCorrelatedScalarPassesTheProof) {
  const Catalog catalog = MakeCatalog();
  for (const std::string_view sql : {
           kScalar,
           std::string_view("SELECT i16 FROM t WHERE i32 > (SELECT SUM(u.i32) * 2 FROM u WHERE "
                            "u.i64 = t.i64)"),
           std::string_view("SELECT i16 FROM t WHERE i32 > (SELECT MAX(u.i32) FROM u WHERE u.i64 = "
                            "t.i64) AND i16 < (SELECT MIN(u.i16) FROM u WHERE u.i32 = t.i32)"),
           std::string_view("SELECT i16 FROM t WHERE EXISTS (SELECT 1 FROM u WHERE u.i16 = t.i16 "
                            "AND u.i32 > (SELECT MAX(ok.i16) FROM ok WHERE ok.i16 = u.i16))"),
           std::string_view("SELECT i16 FROM t WHERE i32 > (SELECT MAX(u.i32) FROM u WHERE u.i64 = "
                            "t.i64 AND EXISTS (SELECT 1 FROM ok WHERE ok.i16 = u.i16))"),
       }) {
    SCOPED_TRACE(sql);
    auto plan = BindSql(sql, catalog);
    ASSERT_TRUE(plan.ok()) << plan.status().ToString();
    UnnestReport report;
    const arrow::Result<LogicalNodePtr> out = Unnest(plan->root, kBuildSideRatio, &report);
    ASSERT_TRUE(out.ok()) << out.status().ToString();
    EXPECT_FALSE(report.join_backs.empty());
    for (const UnnestReport::Entry& entry : report.join_backs) {
      EXPECT_EQ(entry.join_back, JoinBack::kInner);
    }
  }
  // The dependent join alone, no consumer above it: the proof fails, and the join back is LEFT.
  auto plan = BindSql(kScalar, catalog);
  ASSERT_TRUE(plan.ok()) << plan.status().ToString();
  LogicalNodePtr alone = plan->root;
  while (!std::holds_alternative<DependentJoinNode>(*alone)) {
    alone = InputsOf(*alone).front();
  }
  UnnestReport report;
  const arrow::Result<LogicalNodePtr> out = Unnest(alone, kBuildSideRatio, &report);
  ASSERT_TRUE(out.ok()) << out.status().ToString();
  ASSERT_EQ(report.join_backs.size(), 1U);
  EXPECT_EQ(report.join_backs.front().join_back, JoinBack::kLeft);
  EXPECT_NE(TreeText(*out).find("Join LEFT build=right"), std::string::npos) << TreeText(*out);
}

// The Walker tells a join's inputs apart: the same correlated COUNT under `> 0` proves INNER
// through an inner join it is the left input of, and stays LEFT as its right input. Both in one
// plan, the walk goes left first and resets the input between them.
TEST(UnnestingTest, TheWalkerTellsTheInputsOfAJoinApart) {
  const Catalog catalog = MakeCatalog();
  auto plan =
      BindSql("SELECT i16 FROM t WHERE (SELECT COUNT(*) FROM u WHERE u.i64 = t.i64) >= 0", catalog);
  ASSERT_TRUE(plan.ok()) << plan.status().ToString();
  LogicalNodePtr dependent = plan->root;
  while (!std::holds_alternative<DependentJoinNode>(*dependent)) {
    dependent = InputsOf(*dependent).front();
  }
  ColumnId last_id = MaxColumnId(*plan->root);
  const LogicalNodePtr other = CloneWithFreshIds(dependent, last_id);
  const auto value_of = [](const LogicalNodePtr& node) {
    return OutputIds(*std::get<DependentJoinNode>(*node).right).front();
  };
  const auto rejects = [](ColumnId value) {
    return Predicate{.kind = Predicate::Kind::kCompare,
                     .column = Bigint(value),
                     .op = CompareOp::kGt,
                     .constant = Constant{.type = LogicalType::kBigInt, .value = Int128{0}}};
  };
  const auto verdicts = [](const LogicalNodePtr& root) {
    UnnestReport report;
    const arrow::Result<LogicalNodePtr> out = Unnest(root, kBuildSideRatio, &report);
    EXPECT_TRUE(out.ok()) << out.status().ToString();
    std::vector<JoinBack> found;
    found.reserve(report.join_backs.size());
    for (const UnnestReport::Entry& entry : report.join_backs) {
      found.push_back(entry.join_back);
    }
    return found;
  };
  const auto over = [](LogicalNodePtr left, LogicalNodePtr right, std::vector<Predicate> filter) {
    JoinNode join;
    join.kind = JoinKind::kInner;
    join.left = std::move(left);
    join.right = std::move(right);
    join.build = BuildSide::kRight;
    return std::make_shared<const LogicalNode>(
        FilterNode{.input = std::make_shared<const LogicalNode>(std::move(join)),
                   .predicates = std::move(filter),
                   .span = {}});
  };
  const LogicalNodePtr scan = std::get<DependentJoinNode>(*other).left;  // fresh ids too
  EXPECT_EQ(verdicts(over(dependent, scan, {rejects(value_of(dependent))})),
            std::vector<JoinBack>{JoinBack::kInner});
  EXPECT_EQ(verdicts(over(scan, dependent, {rejects(value_of(dependent))})),
            std::vector<JoinBack>{JoinBack::kLeft});
  EXPECT_EQ(
      verdicts(over(dependent, other, {rejects(value_of(dependent)), rejects(value_of(other))})),
      (std::vector<JoinBack>{JoinBack::kInner, JoinBack::kLeft}));
}

// The plan Unnest makes of `sql`, as EXPLAIN shows it, and the verdict of each join back.
struct Unnested {
  std::string text;
  std::vector<JoinBack> join_backs;
  testing::TraceRecorder decisions;
};
Unnested UnnestedOf(std::string_view sql) {
  const Catalog catalog = MakeCatalog();
  auto plan = BindSql(sql, catalog);
  EXPECT_TRUE(plan.ok()) << sql << ": " << plan.status().ToString();
  if (!plan.ok()) {
    return {};
  }
  UnnestReport report;
  Unnested unnested;
  const auto out = UnnestWithParity(plan->root, unnested.decisions, &report);
  EXPECT_TRUE(out.ok()) << sql << ": " << out.status().ToString();
  if (!out.ok()) {
    return {};
  }
  unnested.text = TreeText(*out);
  for (const UnnestReport::Entry& entry : report.join_backs) {
    unnested.join_backs.push_back(entry.join_back);
  }
  return unnested;
}

TEST(UnnestingTest, KeyedDomainDeduplicatesFullBindingsAndRetainsEqualitySemantics) {
  for (const std::string_view op : {"=", "IS NOT DISTINCT FROM"}) {
    const auto plan = UnnestedOf(std::string("SELECT t.i16, (SELECT COUNT(*) FROM u WHERE u.i16 ") +
                                 std::string(op) + " t.i16 AND u.i32 > t.i32) FROM t");
    EXPECT_NE(plan.text.find("GroupAggregate keys=[\"t.i16\", \"t.i32\"]\n"), std::string::npos)
        << plan.text;
    EXPECT_NE(plan.text.find(std::string("keys=[\"u.i16\" ") + std::string(op) + " \"t.i16\"]"),
              std::string::npos)
        << plan.text;
    EXPECT_NE(plan.text.find("keys=[\"t.i16\" IS NOT DISTINCT FROM \"t.i16\", "
                             "\"t.i32\" IS NOT DISTINCT FROM \"t.i32\"]"),
              std::string::npos)
        << plan.text;
    EXPECT_EQ(plan.join_backs, std::vector{JoinBack::kLeft});
  }
}

TEST(UnnestingTest, ScalarDomainRequiresARepeatableSourceAndAScalarConsumer) {
  const auto unchanged = [](const LogicalNodePtr& root) { return root; };
  for (const std::string_view query :
       {"SELECT (SELECT MIN(u.i16) FROM u WHERE u.i32 > o.i32) FROM (SELECT i32 FROM t LIMIT 3) o",
        "SELECT (SELECT MIN(u.i16) FROM u WHERE u.i16 = o.i16 AND u.i32 > o.i32) "
        "FROM (SELECT i16, i32 FROM t LIMIT 3) o",
        "SELECT (SELECT COUNT(*) FROM u WHERE u.i16 = o.k AND u.i32 <= o.cutoff) "
        "FROM (SELECT t.i16 AS k, (SELECT MAX(u.i32) FROM u WHERE u.i16 = t.i16) + 1 AS cutoff "
        "FROM t) o",
        "SELECT i16 FROM t WHERE EXISTS (SELECT COUNT(*) FROM u WHERE u.i16 = t.i16 "
        "AND u.i32 < t.i32 HAVING COUNT(*) > 0)",
        "SELECT i32 FROM t WHERE t.i32 IN (SELECT MAX(u.i32) FROM u WHERE u.i16 = t.i16 "
        "AND u.i32 <= t.i32)"}) {
    EXPECT_NE(RefusalOf(query, unchanged).find("no inner equivalent"), std::string::npos) << query;
  }
  const auto fast = UnnestedOf("SELECT (SELECT MIN(u.i32) FROM u WHERE u.i16 = t.i16) FROM t");
  EXPECT_EQ(fast.text.find("Join INNER"), std::string::npos) << fast.text;
  EXPECT_NE(fast.text.find("keys=[\"t.i16\" = \"u.i16\"]"), std::string::npos) << fast.text;
}

TEST(UnnestingTest, KeylessScalarDomainKeepsTheEnclosingAggregateType) {
  const auto plan =
      UnnestedOf("SELECT (SELECT COUNT(*) FROM u WHERE u.i16 < SUM(t.i32)) FROM t GROUP BY t.i16");
  EXPECT_TRUE(plan.text.contains("Join INNER")) << plan.text;
  EXPECT_TRUE(plan.text.contains("IS NOT DISTINCT FROM")) << plan.text;
  EXPECT_FALSE(plan.text.contains("CAST(")) << plan.text;
}

TEST(UnnestingTest, KeylessScalarDomainExplainsGuardedRefusals) {
  constexpr std::string_view kUnsafeSource =
      "SELECT (SELECT COUNT(*) FROM u WHERE u.i32 < o.cutoff) "
      "FROM (SELECT i32, CAST(i32 + 26768 AS SMALLINT) AS cutoff FROM t) o "
      "WHERE o.i32 < 4 LIMIT 1";
  constexpr std::string_view kUnsafeInner =
      "SELECT (SELECT MAX(i.v) FROM (SELECT i16, CAST(i64 AS SMALLINT) AS v FROM u) i "
      "WHERE i.i16 < t.i32) FROM t WHERE t.i16 = 2";
  constexpr std::string_view kOrderSensitive =
      "SELECT SUM(t.d), (SELECT COUNT(*) FROM u WHERE u.i16 < COUNT(t.i32)) FROM t";
  constexpr std::string_view kMixedWithAnchor =
      "SELECT (SELECT COUNT(*) FROM u WHERE u.i16 = t.i16 AND u.i16 < t.i32) FROM t";
  constexpr std::string_view kComputedWithAnchor =
      "SELECT (SELECT COUNT(*) FROM u WHERE u.i32 = t.i32 AND strlen(lower(u.s)) < t.i16) FROM t";
  constexpr std::string_view kPlainScalar =
      "SELECT (SELECT u.i16 FROM u WHERE u.i16 < t.i32) FROM t";
  const auto unchanged = [](const LogicalNodePtr& root) { return root; };

  for (const std::string_view sql : {kUnsafeSource, kUnsafeInner}) {
    EXPECT_TRUE(RefusalOf(sql, unchanged, "unsafe_binding_or_inner_input")
                    .contains("potentially failing binding source or inner input"))
        << sql;
  }
  for (const std::string_view sql : {kMixedWithAnchor, kComputedWithAnchor}) {
    EXPECT_TRUE(RefusalOf(sql, unchanged, "mixed_comparison_with_anchor")
                    .contains("both an equality anchor and a mixed-width or computed comparison"))
        << sql;
  }
  EXPECT_TRUE(RefusalOf(kOrderSensitive, unchanged, "order_sensitive_binding")
                  .contains("order-sensitive aggregate in the binding source"));
  EXPECT_TRUE(RefusalOf(kPlainScalar, unchanged, "mixed_comparison")
                  .contains("outside a scalar aggregate"));
}

TEST(UnnestingTest, DPhypPreservesTheFirstUnsupportedScalarSpanAcrossJoinOrders) {
  // Both derived tables bind. Each scalar fails the mixed-width comparison
  // check during unnesting. Greedy starts with t (100 rows), while DPccp
  // visits the first derived table (dec, 10 rows) before t.
  constexpr auto kQuery =
      "SELECT a.x, b.y FROM "
      "(SELECT p.s16 AS k, (SELECT COUNT(*) FROM u WHERE u.i16 = p.s16 AND u.i16 < p.i) "
      "AS x FROM dec p) a JOIN (SELECT q.i16 AS k, (SELECT COUNT(*) FROM u "
      "WHERE u.i16 = q.i16 AND u.i16 < q.i32) AS y FROM t q) b "
      "ON a.k = b.k JOIN ok c ON a.k = c.i16";
  const auto stmt = sql::Parse(kQuery);
  ASSERT_TRUE(stmt.has_value()) << stmt.error().message;
  const auto catalog = MakeCatalog();
  const auto seed = Bind(*stmt, catalog, {.join_order = JoinOrderSearch::kDPhyp});
  ASSERT_TRUE(seed.ok()) << seed.status();
  const auto first = Unnest(seed->root, kBuildSideRatio);
  const auto legacy = BindAndOptimize(*stmt, catalog, {.join_order = JoinOrderSearch::kDPccp});
  const auto initial = GetSqlError(first.status());
  const auto expected = GetSqlError(legacy.status());
  ASSERT_NE(initial, nullptr) << first.status() << Explain(*seed);
  ASSERT_NE(expected, nullptr) << legacy.status();
  ASSERT_EQ(initial->kind(), SqlErrorDetail::Kind::kUnsupported);
  ASSERT_EQ(expected->kind(), SqlErrorDetail::Kind::kUnsupported);
  ASSERT_LT(expected->span().offset, initial->span().offset);

  JoinSearchStats stats;
  JoinSearchDetails details;
  const auto result = BindAndOptimize(*stmt, catalog,
                                      {.join_order = JoinOrderSearch::kDPhyp,
                                       .join_search_stats = &stats,
                                       .join_search_details = &details});
  const auto actual = GetSqlError(result.status());
  ASSERT_NE(actual, nullptr) << result.status();
  EXPECT_EQ(details.fallback_reason, JoinSearchReason::kUnnestingRefusal);
  EXPECT_EQ(details.fallback_stage, "unnesting");
  EXPECT_TRUE(details.regions.empty());
  EXPECT_TRUE(stats.legacy_fallback);
  EXPECT_EQ(actual->kind(), expected->kind());
  EXPECT_EQ(actual->span(), expected->span());
  EXPECT_EQ(result.status().message(), legacy.status().message());

  // The trace must retain both failures without the benchmark details sink.
  testing::TraceRecorder sink;
  PlannerTrace trace(sink);
  trace.Start();
  const auto traced = BindAndOptimize(*stmt, catalog, {.trace = &trace});
  trace.Finish(traced.ok());
  ASSERT_FALSE(traced.ok());
  EXPECT_EQ(traced.status().message(), legacy.status().message());
  EXPECT_NE(sink.Find("rebind_dpccp", "unnesting_refusal", 1), nullptr);
  EXPECT_NE(sink.Find("unnest_refusal", {}, 1), nullptr);
  EXPECT_NE(sink.Find("unnest_refusal", {}, 2), nullptr);
  EXPECT_NE(sink.Find("initial_order", "deferred", 1), nullptr);
  EXPECT_NE(sink.Find("initial_order", "dpccp", 2), nullptr);

  // A sliced statement binds in final order, but the refusal happens
  // before the optimizer can select the aggregate placement phases.
  const auto limited = sql::Parse(std::string{kQuery} + " LIMIT 1");
  ASSERT_TRUE(limited.has_value());
  const auto direct = BindAndOptimize(*limited, catalog,
                                      {.join_order = JoinOrderSearch::kDPhyp,
                                       .join_search_stats = &stats,
                                       .join_search_details = &details});
  const auto refusal = GetSqlError(direct.status());
  ASSERT_NE(refusal, nullptr) << direct.status();
  EXPECT_EQ(refusal->kind(), expected->kind());
  EXPECT_EQ(refusal->span(), expected->span());
  EXPECT_EQ(direct.status().message(), legacy.status().message());
  EXPECT_EQ(details.direct_reason, JoinSearchReason::kNone);
  EXPECT_EQ(details.fallback_reason, JoinSearchReason::kNone);
  EXPECT_FALSE(stats.legacy_fallback);
  EXPECT_EQ(details.trials, 0U);
  EXPECT_EQ(details.provisional_ns, 0);
  EXPECT_EQ(details.replan_ns, 0);
}

TEST(UnnestingTest, KeylessScalarDomainAcceptsSafeComputedInequalities) {
  constexpr std::string_view kScaled =
      "SELECT (SELECT COUNT(*) FROM u WHERE CAST(u.i16 AS INTEGER) * 100 < COUNT(t.i16)) "
      "FROM t GROUP BY t.i16";
  constexpr std::string_view kWideCast =
      "SELECT (SELECT COUNT(*) FROM u WHERE CAST(t.i16 AS BIGINT) < "
      "CAST(u.i16 AS BIGINT) * 100) FROM t";
  constexpr std::string_view kDirectArgument =
      "SELECT (SELECT MAX(u.i16) FROM u WHERE strlen(lower(u.s)) < t.i32) FROM t";
  constexpr std::string_view kComputedArgument =
      "SELECT (SELECT MAX(CAST(u.i16 AS BIGINT) * 100) FROM u "
      "WHERE strlen(lower(u.s)) < t.i32) FROM t";
  for (const auto sql : {kScaled, kWideCast, kDirectArgument, kComputedArgument}) {
    const auto plan = UnnestedOf(sql);
    EXPECT_TRUE(plan.text.contains("Join INNER")) << plan.text;
    EXPECT_TRUE(plan.text.contains("IS NOT DISTINCT FROM")) << plan.text;
  }
}

TEST(UnnestingTest, KeylessScalarDomainUsesBoundedEnclosingArithmetic) {
  constexpr std::string_view kSql =
      "SELECT (SELECT COUNT(*) FROM u WHERE u.i32 < {}) FROM t GROUP BY ROLLUP(t.i16)";
  for (const std::string_view bound :
       {"CAST(MAX(t.i16) AS INTEGER) * 800", "CAST(MIN(t.i16) AS INTEGER) - 800",
        "CAST(MIN(t.i16) AS INTEGER) + MAX(t.i16)",
        "COALESCE(CAST(MAX(t.i16) AS INTEGER), 0) * 800"}) {
    const auto plan = UnnestedOf(std::format(kSql, bound));
    EXPECT_TRUE(plan.text.contains("Join INNER")) << plan.text;
    EXPECT_TRUE(plan.text.contains("IS NOT DISTINCT FROM")) << plan.text;
  }
}

TEST(UnnestingTest, KeylessScalarDomainChecksExactExtremaAtTheArithmeticLimits) {
  constexpr std::string_view kSql =
      "SELECT (SELECT COUNT(*) FROM u WHERE u.i32 < {}) FROM bounded t GROUP BY t.i16";
  constexpr auto kMax64 = std::numeric_limits<int64_t>::max();
  struct Boundary {
    std::string_view expression;
    int field;
    Int128 value;
    bool supported;
  };
  constexpr auto kBoundaries = std::to_array<Boundary>({
      {.expression = "CAST(MAX(t.i16) AS INTEGER) * 65537",
       .field = 0,
       .value = 32767,
       .supported = true},
      {.expression = "CAST(MAX(t.i16) AS INTEGER) * 65537",
       .field = 0,
       .value = -32768,
       .supported = false},
      {.expression = "CAST(MIN(t.i16) AS INTEGER) * -65537",
       .field = 0,
       .value = 32767,
       .supported = true},
      {.expression = "CAST(MIN(t.i16) AS INTEGER) * -65537",
       .field = 0,
       .value = -32768,
       .supported = false},
      {.expression = "MAX(t.i32) + 2147483646", .field = 1, .value = 1, .supported = true},
      {.expression = "MAX(t.i32) + 2147483646", .field = 1, .value = 2, .supported = false},
      {.expression = "MIN(t.i32) - 2147483647", .field = 1, .value = -1, .supported = true},
      {.expression = "MIN(t.i32) - 2147483647", .field = 1, .value = -2, .supported = false},
      {.expression = "MAX(t.i64) + CAST(1 AS BIGINT)",
       .field = 2,
       .value = kMax64 - 1,
       .supported = true},
      {.expression = "MAX(t.i64) + CAST(1 AS BIGINT)",
       .field = 2,
       .value = kMax64,
       .supported = false},
      {.expression = "CAST(MAX(t.u16) AS INTEGER) * 32768",
       .field = 3,
       .value = 65535,
       .supported = true},
      {.expression = "CAST(MAX(t.u16) AS INTEGER) * 32769",
       .field = 3,
       .value = 65535,
       .supported = false},
  });
  for (const Boundary& boundary : kBoundaries) {
    SCOPED_TRACE(boundary.expression);
    SCOPED_TRACE(Int128ToString(boundary.value));
    Catalog catalog = MakeCatalog();
    auto table = std::make_shared<testing::FakeTable>(testing::AllTypesSchema(), 1);
    table->WithStats(0, boundary.field, {.min = boundary.value, .max = boundary.value, .rows = 1});
    ASSERT_TRUE(catalog.Register("bounded", std::move(table)).ok());
    const auto plan = BindSql(std::format(kSql, boundary.expression), catalog);
    ASSERT_TRUE(plan.ok()) << plan.status();
    const auto result = Unnest(plan->root, kBuildSideRatio);
    EXPECT_EQ(result.ok(), boundary.supported) << result.status();
    if (result.ok()) {
      EXPECT_TRUE(TreeText(*result).contains("Join INNER build=right keys=[]"))
          << TreeText(*result);
    } else {
      EXPECT_TRUE(result.status().message().contains("no inner equivalent")) << result.status();
    }
  }
}

TEST(UnnestingTest, KeylessScalarDomainSharesFooterBoundsAcrossConjuncts) {
  constexpr std::string_view kSql =
      "SELECT (SELECT COUNT(*) FROM u WHERE u.i32 < MAX(t.i32) * 800 "
      "AND u.i32 > MIN(t.i32) * -800) FROM bounded t GROUP BY t.i16";
  Catalog catalog = MakeCatalog();
  auto table = std::make_shared<testing::FakeTable>(testing::AllTypesSchema(), 1);
  table->WithStats(0, 1, {.min = -1, .max = 1, .rows = 1});
  ASSERT_TRUE(catalog.Register("bounded", table).ok());
  const auto plan = BindSql(kSql, catalog);
  ASSERT_TRUE(plan.ok()) << plan.status();
  const auto result = Unnest(plan->root, kBuildSideRatio);
  ASSERT_TRUE(result.ok()) << result.status();
  EXPECT_EQ(table->stats_reads(), 1);
}

TEST(UnnestingTest, KeylessScalarDomainKeepsDivisionOnTheIntegerBinding) {
  constexpr std::string_view kSql =
      "SELECT (SELECT COUNT(*) FROM u WHERE SUM(t.i32) / {} > u.i16) FROM t GROUP BY t.i16";
  for (const std::string_view divisor : {"1", "40", "9223372036854775808"}) {
    const auto plan = UnnestedOf(std::format(kSql, divisor));
    EXPECT_TRUE(plan.text.contains("Join INNER")) << plan.text;
    EXPECT_TRUE(plan.text.contains(std::format("residual=[((sum(t.i32) / {}) > u.i16)]", divisor)))
        << plan.text;
    EXPECT_TRUE(plan.text.contains(R"key("sum(t.i32)" IS NOT DISTINCT FROM "sum(t.i32)")key"))
        << plan.text;
  }
}

TEST(UnnestingTest, KeylessScalarDomainRejectsCheckedOrMixedOperands) {
  constexpr std::string_view kInnerOnlyDisjunct =
      "SELECT (SELECT COUNT(*) FROM u WHERE strlen(lower(u.s)) < u.i16 "
      "OR u.i32 < t.i32) FROM t";
  const auto unchanged = [](const LogicalNodePtr& root) { return root; };
  constexpr auto kQueries = std::to_array<std::string_view>(
      {"SELECT (SELECT COUNT(*) FROM u WHERE u.i32 * 1000 < COUNT(t.i16)) FROM t GROUP BY t.i16",
       "SELECT (SELECT COUNT(*) FROM u WHERE u.i16 + t.i16 < t.i32) FROM t",
       "SELECT (SELECT COUNT(*) FROM u WHERE u.i32 < t.i32 % 2) FROM t",
       "SELECT (SELECT COUNT(*) FROM u WHERE u.i32 < MAX(t.i32) * 800) FROM t GROUP BY t.i16",
       "SELECT (SELECT COUNT(*) FROM u WHERE u.i32 < t.i16 / 0) FROM t",
       "SELECT (SELECT COUNT(*) FROM u WHERE u.i32 < t.i16 / -1) FROM t",
       "SELECT (SELECT COUNT(*) FROM u WHERE u.i32 < t.i16 / -2) FROM t",
       "SELECT (SELECT COUNT(*) FROM u WHERE u.i32 < t.i16 / 0.1) FROM t",
       "SELECT (SELECT COUNT(*) FROM u WHERE u.i32 < t.i16 / t.i32) FROM t",
       "SELECT (SELECT COUNT(*) FROM u WHERE u.i32 < t.d / 2) FROM t",
       "SELECT (SELECT COUNT(*) FROM u WHERE u.i32 < (t.i32 + 1) / 2) FROM t",
       "SELECT (SELECT COUNT(*) FROM u WHERE u.i32 < t.i32 * CAST(2 AS DOUBLE)) FROM t",
       "SELECT (SELECT COUNT(*) FROM u WHERE u.d < t.i16 / 2) FROM t",
       "SELECT (SELECT COUNT(*) FROM u WHERE strlen(lower(u.s)) = t.i16 / 2) FROM t",
       kInnerOnlyDisjunct, "SELECT (SELECT COUNT(*) FROM u WHERE 3 < t.i16 / 2) FROM t"});
  for (const std::string_view sql : kQueries) {
    const auto refusal = RefusalOf(sql, unchanged);
    EXPECT_TRUE(refusal.contains("no inner equivalent")) << sql << ": " << refusal;
  }
}

TEST(UnnestingTest, KeylessScalarDomainSharesAComputedInnerOperandAcrossResiduals) {
  const auto plan = UnnestedOf(
      "SELECT (SELECT COUNT(*) FROM u WHERE strlen(lower(u.s)) < t.i32 "
      "OR t.i64 < strlen(lower(u.s)) OR u.i16 > t.i16) FROM t");
  EXPECT_TRUE(plan.text.contains("Compute strlen(lower(u.s))\n")) << plan.text;
}

TEST(UnnestingTest, KeylessScalarDomainKeepsDirectLengthInTheResidual) {
  const auto plan = UnnestedOf("SELECT (SELECT COUNT(*) FROM u WHERE strlen(u.s) < t.i32) FROM t");
  EXPECT_TRUE(plan.text.contains("strlen(u.s)")) << plan.text;
  EXPECT_FALSE(plan.text.contains("Compute strlen(u.s)")) << plan.text;
}

TEST(UnnestingTest, NestedGroupedScalarsRejectPotentiallyFailingBuilds) {
  constexpr std::string_view kSql =
      "SELECT (SELECT COUNT(*) FROM u WHERE u.i16 = t.i16 GROUP BY u.i16 "
      "HAVING (SELECT {} FROM ok WHERE ok.i16 = u.i16) > 0) FROM t GROUP BY t.i16";
  const auto unchanged = [](const LogicalNodePtr& root) { return root; };
  const auto refusal =
      RefusalOf(std::format(kSql, "MAX(CAST(ok.i16 + 40000 AS SMALLINT))"), unchanged);
  EXPECT_TRUE(refusal.contains("potentially failing or order-sensitive nested evaluation"))
      << refusal;

  const auto exact = UnnestedOf(std::format(kSql, "ok.i16"));
  EXPECT_TRUE(exact.text.contains("Join SEMI")) << exact.text;
  EXPECT_TRUE(exact.text.contains("Join SINGLE")) << exact.text;
}

TEST(UnnestingTest, NestedGroupedScalarsRejectOrderSensitiveAggregates) {
  constexpr std::string_view kSql =
      "SELECT (SELECT {} FROM u WHERE u.i16 = t.i16 GROUP BY u.i16 "
      "HAVING (SELECT {} FROM t v WHERE v.i16 = u.i16) > 0) FROM t GROUP BY t.i16";
  for (const auto& [middle, child] :
       {std::pair{"SUM(u.d)", "COUNT(*)"}, std::pair{"COUNT(*)", "SUM(v.d)"}}) {
    const auto refusal = RefusalOf(std::format(kSql, middle, child),
                                   [](const LogicalNodePtr& root) { return root; });
    EXPECT_TRUE(refusal.contains("potentially failing or order-sensitive nested evaluation"))
        << middle << ", " << child << ": " << refusal;
  }
}

TEST(UnnestingTest, NestedScalarChecksNeedAConsumedBindingDomain) {
  const auto refusal = RefusalOf(
      "SELECT (SELECT COUNT(*) FROM u WHERE u.i16 = t.i16 GROUP BY u.i16 "
      "HAVING (SELECT ok.i16 FROM ok WHERE ok.i16 = u.i16) > 0) FROM t GROUP BY t.i16 LIMIT 1",
      [](const LogicalNodePtr& root) { return root; });
  EXPECT_TRUE(refusal.contains("exact outer binding domain")) << refusal;
}

TEST(UnnestingTest, AverageDomainKeepsTheGroupingKeyThroughAnOuterFilter) {
  const auto plan = UnnestedOf(
      "SELECT t.i16 FROM t GROUP BY t.i16 HAVING SUM(t.i32) > 0 AND "
      "(SELECT COUNT(*) FROM u WHERE AVG(t.i32) > u.d) >= 1");
  EXPECT_TRUE(plan.text.contains("keys=[i16 IS NOT DISTINCT FROM i16]")) << plan.text;
  EXPECT_TRUE(plan.text.contains("residual=[IS NOT DISTINCT FROM]")) << plan.text;
}

TEST(UnnestingTest, BindingOnlyExistenceCountsIndependentRowsOnce) {
  constexpr std::string_view kSql =
      "SELECT t.i16 FROM t GROUP BY t.i16 HAVING (SELECT {} FROM u "
      "WHERE EXISTS (SELECT 1 FROM ok WHERE ok.i16 < SUM(t.i32))) > 0";
  const auto count_all = UnnestedOf(std::format(kSql, "COUNT(*)"));
  EXPECT_TRUE(count_all.text.contains("Aggregate COUNT(*)\n")) << count_all.text;
  EXPECT_TRUE(count_all.text.contains("MAX(\"count_star()\")\n")) << count_all.text;

  const auto count_non_null = UnnestedOf(std::format(kSql, "COUNT(u.i16)"));
  EXPECT_FALSE(count_non_null.text.contains("Aggregate COUNT(*)\n")) << count_non_null.text;
  EXPECT_TRUE(count_non_null.text.contains("COUNT(i16)\n")) << count_non_null.text;
}

TEST(UnnestingTest, BindingOnlyFilterAggregatesIndependentRowsOnce) {
  for (const std::string_view predicate :
       {"o.i32 > 0", "NOT (o.i32 < 1)", "o.i32 BETWEEN 1 AND 10", "o.i32 > 0 OR o.i16 IS NULL"}) {
    const auto plan = UnnestedOf(
        std::format("SELECT (SELECT SUM(i.i16) FILTER (WHERE {}) FROM u i) FROM t o", predicate));
    EXPECT_TRUE(plan.text.contains("Aggregate SUM(")) << plan.text;
    EXPECT_NE(plan.decisions.Find("unnest_strategy", "independent_filtered_aggregate"), nullptr);
    EXPECT_TRUE(plan.text.contains("Join ONE-ROW")) << plan.text;
    EXPECT_FALSE(plan.text.contains("GroupAggregate")) << plan.text;
  }
}

TEST(UnnestingTest, BindingOnlyFilterKeepsCheckedAndOrderSensitiveAggregatesMasked) {
  for (const char* sql : {"SELECT (SELECT SUM(CASE WHEN o.i32 > 0 THEN d.v END) "
                          "FROM (SELECT CAST(i.i16 AS HUGEINT) AS v FROM u i) d) FROM t o",
                          "SELECT (SELECT SUM(i.d) FILTER (WHERE o.i32 > 0) FROM u i) FROM t o"}) {
    const auto plan = UnnestedOf(sql);
    EXPECT_TRUE(plan.text.contains("GroupAggregate")) << plan.text;
    EXPECT_FALSE(plan.text.contains("Join ONE-ROW")) << plan.text;
  }
}

TEST(UnnestingTest, DistantBindingKeepsAMiddleEqualityBelowTheChildMark) {
  const auto plan = UnnestedOf(
      "SELECT o.i16 FROM t o WHERE EXISTS (SELECT 1 FROM u m WHERE m.i32 = o.i32 "
      "AND (m.i64 < o.i64 OR EXISTS (SELECT 1 FROM ok i WHERE i.i16 = m.i16 "
      "AND i.i16 IS NOT DISTINCT FROM o.i16)))");
  EXPECT_TRUE(plan.text.contains("Join MARK")) << plan.text;
  EXPECT_TRUE(plan.text.contains("keys=[\"o.i32\" = \"m.i32\"]")) << plan.text;
}

TEST(UnnestingTest, ArgumentBindingDomainRefusesACheckedDerivedInput) {
  for (const std::string_view predicate : {"", "WHERE d.i16 < o.i16"}) {
    const auto refusal = RefusalOf(
        std::format("SELECT (SELECT SUM(d.v + o.i16) FROM "
                    "(SELECT i.i16, CAST(i.i64 AS SMALLINT) AS v FROM t i) d {}) FROM ok o",
                    predicate),
        [](const LogicalNodePtr& root) { return root; });
    EXPECT_TRUE(refusal.contains("potentially failing or order-sensitive input")) << refusal;
  }
}

TEST(UnnestingTest, EmptyGroupingSetSuppliesAnUnconditionalExistenceWitness) {
  const auto plan = UnnestedOf(
      "SELECT t.i16 FROM t WHERE EXISTS "
      "(SELECT 1 FROM u WHERE u.i16 < t.i16 GROUP BY ROLLUP(u.i32) LIMIT 1)");
  EXPECT_FALSE(plan.text.contains("Scan table=u")) << plan.text;
  EXPECT_NE(plan.decisions.Find("domain", "guaranteed_group"), nullptr);
  EXPECT_FALSE(plan.text.contains("GroupingSets")) << plan.text;
}

TEST(UnnestingTest, MixedGroupingExistenceRequiresSafeInputs) {
  const auto refusal = RefusalOf(
      "SELECT t.i16 FROM t WHERE EXISTS "
      "(SELECT 1 FROM u WHERE u.i16 = t.i16 AND CAST(u.i64 AS SMALLINT) > 0 "
      "GROUP BY ROLLUP(u.i32) HAVING COUNT(*) = 0)",
      [](const LogicalNodePtr& root) { return root; });
  EXPECT_TRUE(refusal.contains("potentially failing")) << refusal;
}

TEST(UnnestingTest, MixedGroupingExistenceCountsOffsetWithoutSorting) {
  const auto plan = UnnestedOf(
      "SELECT t.i16 FROM t WHERE EXISTS (SELECT COUNT(*) FROM u WHERE u.i16 = t.i16 "
      "GROUP BY ROLLUP(u.i32) HAVING COUNT(*) > 0 ORDER BY CAST(COUNT(*) AS HUGEINT) OFFSET 1)");
  EXPECT_TRUE(plan.text.contains("exists_count")) << plan.text;
  EXPECT_FALSE(plan.text.contains("Sort")) << plan.text;
}

TEST(UnnestingTest, IndependentRollupKeepsTheOrdinaryExistenceJoin) {
  const auto plan = UnnestedOf(
      "SELECT t.i32 FROM t WHERE EXISTS "
      "(SELECT 1 FROM (SELECT u.i32 AS k FROM u GROUP BY ROLLUP(u.i32)) d WHERE d.k = t.i32)");
  const auto scan = plan.text.find("Scan table=t");
  ASSERT_NE(scan, std::string::npos) << plan.text;
  EXPECT_EQ(plan.text.find("Scan table=t", scan + 1), std::string::npos) << plan.text;
  EXPECT_TRUE(plan.text.contains("GroupingSets")) << plan.text;
}

TEST(UnnestingTest, MixedGroupingScalarChecksCardinalityAfterHaving) {
  const auto plan = UnnestedOf(
      "SELECT (SELECT COUNT(*) FROM u WHERE u.i16 = t.i16 "
      "GROUP BY ROLLUP(u.i32) HAVING COUNT(*) > 0 ORDER BY COUNT(*)) FROM t");
  EXPECT_TRUE(plan.text.contains("Join SINGLE")) << plan.text;
  EXPECT_TRUE(plan.text.contains("GroupingSets")) << plan.text;
  EXPECT_FALSE(plan.text.contains("Sort")) << plan.text;
}

TEST(UnnestingTest, MixedGroupingMembershipKeepsItsItem) {
  const auto plan = UnnestedOf(
      "SELECT t.i16 FROM t WHERE t.i32 IN "
      "(SELECT u.i32 FROM u WHERE u.i16 = t.i16 GROUP BY ROLLUP(u.i32) ORDER BY u.i32)");
  EXPECT_TRUE(plan.text.contains("Join SEMI")) << plan.text;
  EXPECT_TRUE(plan.text.contains("GroupingSets")) << plan.text;
  EXPECT_FALSE(plan.text.contains("Sort")) << plan.text;
}

TEST(UnnestingTest, MixedGroupingDetailMembershipUsesTheSelectedMaskKey) {
  for (const auto& [test, join] :
       {std::pair{"t.i32 IN", "Join SEMI"}, std::pair{"t.i32 NOT IN", "Join ANTI"},
        std::pair{"t.i16 < 0 OR t.i32 IN", "Join MARK"}}) {
    const auto plan =
        UnnestedOf(std::format("SELECT t.i16 FROM t WHERE {} "
                               "(SELECT u.i32 FROM u WHERE u.i16 = t.i16 "
                               "GROUP BY CUBE(u.i16, u.i32) HAVING GROUPING(u.i16, u.i32) = 0)",
                               test));
    EXPECT_TRUE(plan.text.contains(join)) << plan.text;
    EXPECT_NE(plan.decisions.Find("domain", "lift_group_detail"), nullptr);
    EXPECT_FALSE(plan.text.contains("GroupingSets")) << plan.text;
  }
}

TEST(UnnestingTest, MixedGroupingMembershipKeepsAComputedItemOrExtraHaving) {
  for (const std::string_view sql : {
           "SELECT t.i16 FROM t WHERE t.i32 IN "
           "(SELECT CAST(u.i16 AS INTEGER) + 1 FROM u WHERE u.i16 = t.i16 "
           "GROUP BY ROLLUP(u.i16) HAVING GROUPING(u.i16) = 0)",
           "SELECT t.i16 FROM t WHERE t.i32 IN (SELECT u.i32 FROM u WHERE u.i16 = t.i16 "
           "GROUP BY ROLLUP(u.i32) HAVING GROUPING(u.i32) = 0 AND COUNT(*) > 1)",
       }) {
    const auto plan = UnnestedOf(sql);
    EXPECT_TRUE(plan.text.contains("GroupingSets")) << plan.text;
  }
}

TEST(UnnestingTest, UnionExistenceBoundsTheIndependentArmAfterHaving) {
  const auto plan = UnnestedOf(
      "SELECT t.i16 FROM t WHERE EXISTS (SELECT COUNT(*) FROM ok HAVING COUNT(*) > 2 "
      "UNION ALL SELECT u.i32 FROM u WHERE u.i16 = t.i16)");
  const std::string_view text = plan.text;
  const auto witness = text.find("Limit 1\n");
  ASSERT_NE(witness, std::string_view::npos) << text;
  const auto child = text.substr(witness + std::string_view("Limit 1\n").size());
  EXPECT_TRUE(child.substr(0, child.find('\n')).contains("Filter")) << text;
  EXPECT_TRUE(plan.text.contains("UnionAll")) << plan.text;
}

TEST(UnnestingTest, DomainSliceRefusesBooleanSortKeys) {
  const auto replace_order = [](const LogicalNodePtr& root) {
    return WithRight(root, [](const LogicalNodePtr& right) {
      auto limit = std::get<LimitNode>(*right);
      auto project = std::get<ProjectNode>(*limit.input);
      auto sort = std::get<SortNode>(*project.input);
      sort.keys.front().column.type = LogicalType::kBoolean;
      project.input = std::make_shared<const LogicalNode>(std::move(sort));
      limit.input = std::make_shared<const LogicalNode>(std::move(project));
      return std::make_shared<const LogicalNode>(std::move(limit));
    });
  };
  const auto refusal = RefusalOf(
      "SELECT (SELECT COUNT(*) FROM u WHERE u.i64 <= t.i64 GROUP BY u.i16 "
      "ORDER BY u.i16 LIMIT 1) FROM t",
      replace_order);
  EXPECT_TRUE(refusal.contains("with a BOOLEAN per-binding ordering key")) << refusal;
}

TEST(UnnestingTest, CorrelatedUnionRefusesUnsupportedBindingInputs) {
  const auto unchanged = [](const LogicalNodePtr& root) { return root; };
  constexpr std::string_view kPrefix = "SELECT t.i16 FROM t WHERE EXISTS ";
  for (const auto& [subquery, message] :
       {std::pair{"(SELECT u.i16 FROM u WHERE u.d < t.d UNION SELECT i16 FROM ok)",
                  "unsupported binding type"},
        std::pair{"(SELECT u.i16 FROM u WHERE u.i16 = t.i16 "
                  "UNION SELECT CAST(u.i64 AS SMALLINT) FROM u)",
                  "potentially failing or order-sensitive set-operation input"}}) {
    const auto refusal = RefusalOf(std::format("{}{}", kPrefix, subquery), unchanged);
    EXPECT_TRUE(refusal.contains(message)) << subquery << ": " << refusal;
  }
}

TEST(UnnestingTest, CorrelatedSetOperationsUseExistenceOfIndependentRightRows) {
  for (const auto& [operation, join] :
       {std::pair{"EXCEPT", "Join ANTI build="}, std::pair{"INTERSECT", "Join SEMI build="},
        std::pair{"INTERSECT ALL", "Join SEMI build="}}) {
    SCOPED_TRACE(operation);
    const auto plan = UnnestedOf(
        std::format("SELECT t.i16 FROM t WHERE EXISTS (SELECT u.i16 FROM u WHERE u.i16 = t.i16 "
                    "{} SELECT ok.i16 FROM ok)",
                    operation));
    EXPECT_TRUE(plan.text.contains("SetOperation inputs=1")) << "deduplicated left\n" << plan.text;
    EXPECT_TRUE(plan.text.contains(join)) << "payload join\n" << plan.text;
    EXPECT_TRUE(plan.text.contains("IS NOT DISTINCT FROM")) << "NULL-equal keys\n" << plan.text;
    EXPECT_FALSE(plan.text.contains("Limit 1")) << "all payload values retained\n" << plan.text;
    const auto once = [&](std::string_view needle) {
      const auto first = plan.text.find(needle);
      return first != std::string::npos && plan.text.find(needle, first + 1) == std::string::npos;
    };
    EXPECT_TRUE(once("Scan table=ok ")) << "one right scan\n" << plan.text;
    EXPECT_TRUE(once("GroupAggregate")) << "one binding domain\n" << plan.text;
  }
}

TEST(UnnestingTest, CorrelatedSetOperationsKeepTheirFormulaWhenPresenceJoinsAreIneligible) {
  for (const auto& [subquery, inputs] :
       {std::pair{"SELECT u.i16 FROM u WHERE u.i16 = t.i16 EXCEPT "
                  "SELECT ok.i16 FROM ok WHERE ok.i16 = t.i16",
                  2},
        std::pair{"SELECT u.d FROM u WHERE u.i16 = t.i16 INTERSECT SELECT v.d FROM u v", 2},
        std::pair{"SELECT u.i16 FROM u WHERE u.i16 = t.i16 EXCEPT "
                  "(SELECT ok.i16 FROM ok INTERSECT SELECT v.i16 FROM t v)",
                  3}}) {
    SCOPED_TRACE(subquery);
    const auto plan = UnnestedOf(std::format("SELECT t.i16 FROM t WHERE EXISTS ({})", subquery));
    EXPECT_TRUE(plan.text.contains(std::format("SetOperation inputs={}", inputs))) << plan.text;
    EXPECT_FALSE(plan.text.contains("Limit 1")) << plan.text;
  }
}

TEST(UnnestingTest, NestedGroupedScalarsSkipTheBuildForAKnownEmptyProbe) {
  Catalog catalog = MakeCatalog();
  ASSERT_TRUE(
      catalog.Register("empty", std::make_shared<testing::FakeTable>(testing::AllTypesSchema(), 0))
          .ok());
  constexpr std::string_view kSql =
      "SELECT (SELECT COUNT(*) FROM u WHERE u.i16 = e.i16 GROUP BY u.i16 "
      "HAVING (SELECT COUNT(*) FROM ok WHERE ok.i16 = u.i16) > 0) FROM empty e";
  for (const auto& [grouping, empty] :
       {std::pair{"", true}, std::pair{" GROUP BY e.i16", true},
        std::pair{" GROUP BY GROUPING SETS ((e.i16), (e.i16, e.i32))", true},
        std::pair{" GROUP BY ROLLUP(e.i16)", false}}) {
    const auto bound = BindSql(std::format("{}{}", kSql, grouping), catalog);
    ASSERT_TRUE(bound.ok()) << bound.status();
    testing::TraceRecorder sink;
    const auto unnested = UnnestWithParity(bound->root, sink);
    ASSERT_TRUE(unnested.ok()) << unnested.status();
    EXPECT_EQ(sink.Find("suppress_build", "empty_probe") != nullptr, empty);
    const auto text = TreeText(*unnested);
    EXPECT_EQ(text.contains("Limit 0"), empty) << text;
  }
}

TEST(UnnestingTest, NestedGroupedScalarsReuseTheSmallBindingSource) {
  Catalog catalog = MakeCatalog();
  ASSERT_TRUE(
      catalog
          .Register("many", std::make_shared<testing::FakeTable>(testing::AllTypesSchema(), 10000))
          .ok());
  constexpr std::string_view kSql =
      "SELECT (SELECT COUNT(*) % 2 FROM many u WHERE u.i16 {0} t.i16 GROUP BY u.i16 "
      "HAVING (SELECT COUNT(*) FROM many v WHERE v.i16 {0} u.i16 GROUP BY v.i16 "
      "HAVING (SELECT COUNT(*) FROM many w WHERE w.i16 {1} v.i16) > 0) > 0) FROM t";
  const auto count_semi_joins = [](this const auto& count, const LogicalNode& node) -> int {
    const auto* join = std::get_if<JoinNode>(&node);
    int total = join != nullptr && join->kind == JoinKind::kSemi ? 1 : 0;
    for (const auto& input : InputsOf(node)) {
      total += count(*input);
    }
    return total;
  };
  for (const auto& [parent, child] : {std::pair{"=", "="}, std::pair{"IS NOT DISTINCT FROM", "="},
                                      std::pair{"IS NOT DISTINCT FROM", "IS NOT DISTINCT FROM"}}) {
    const auto bound = BindSql(std::format(kSql, parent, child), catalog);
    ASSERT_TRUE(bound.ok()) << bound.status();
    const auto unnested = Unnest(bound->root, kBuildSideRatio);
    ASSERT_TRUE(unnested.ok()) << unnested.status();
    EXPECT_EQ(count_semi_joins(**unnested), 3) << TreeText(*unnested);
  }
}

TEST(UnnestingTest, NestedGroupedScalarsDoNotReuseUnrelatedBindingKeys) {
  Catalog catalog = MakeCatalog();
  ASSERT_TRUE(
      catalog
          .Register("many", std::make_shared<testing::FakeTable>(testing::AllTypesSchema(), 10000))
          .ok());
  constexpr std::string_view kSql =
      "SELECT (SELECT COUNT(*) FROM many u WHERE u.i16 = t.i16 {} GROUP BY u.i32 "
      "HAVING (SELECT COUNT(*) FROM many v WHERE v.i32 = u.i32) > 0) FROM t";
  for (const std::string_view extra_key : {"", "AND u.i32 = t.i32"}) {
    const auto bound = BindSql(std::format(kSql, extra_key), catalog);
    ASSERT_TRUE(bound.ok()) << bound.status();
    const auto unnested = Unnest(bound->root, kBuildSideRatio);
    ASSERT_TRUE(unnested.ok()) << unnested.status();
    const auto text = TreeText(*unnested);
    EXPECT_TRUE(text.contains("Join SEMI build=right keys=[\"u.i16\" = \"t.i16\"")) << text;
    EXPECT_FALSE(text.contains("Join SEMI build=right keys=[\"v.i32\"")) << text;
  }
}

TEST(UnnestingTest, NestedGroupedScalarsOnlyCloneRepeatableOuterBindings) {
  Catalog catalog = MakeCatalog();
  ASSERT_TRUE(
      catalog
          .Register("many", std::make_shared<testing::FakeTable>(testing::AllTypesSchema(), 10000))
          .ok());
  constexpr std::string_view kSql =
      "SELECT {}(SELECT COUNT(*) FROM many u WHERE u.i16 = p.i16 GROUP BY u.i16 "
      "HAVING (SELECT COUNT(*) FROM ok v WHERE v.i16 = u.i16) > 0) FROM {}";
  for (const auto& [prefix, outer] :
       {std::pair{"", "(SELECT i16 FROM t LIMIT 1) p"},
        std::pair{"SUM(p.d), ", "t p GROUP BY p.i16"}, std::pair{"", "t p CROSS JOIN ok"}}) {
    const auto bound = BindSql(std::format(kSql, prefix, outer), catalog);
    ASSERT_TRUE(bound.ok()) << bound.status();
    const auto unnested = Unnest(bound->root, kBuildSideRatio);
    ASSERT_TRUE(unnested.ok()) << unnested.status();
    const auto text = TreeText(*unnested);
    EXPECT_FALSE(text.contains("Join SEMI")) << text;
  }
}

TEST(UnnestingTest, NestedGroupedScalarsPreserveTheSiblingBindingRestriction) {
  Catalog catalog = MakeCatalog();
  ASSERT_TRUE(
      catalog
          .Register("many", std::make_shared<testing::FakeTable>(testing::AllTypesSchema(), 10000))
          .ok());
  constexpr std::string_view kSibling = "(SELECT COUNT(*) FROM many o WHERE o.i16 = t.i16)";
  constexpr std::string_view kNested =
      "(SELECT COUNT(*) FROM many u WHERE u.i16 = t.i16 GROUP BY u.i16 "
      "HAVING (SELECT COUNT(*) FROM ok v WHERE v.i16 = u.i16) > 0)";
  for (const auto& [first, second] : {std::pair{kSibling, kNested}, std::pair{kNested, kSibling}}) {
    const auto bound = BindSql(std::format("SELECT {}, {} FROM t", first, second), catalog);
    ASSERT_TRUE(bound.ok()) << bound.status();
    const auto unnested = Unnest(bound->root, kBuildSideRatio);
    ASSERT_TRUE(unnested.ok()) << unnested.status();
    const auto text = TreeText(*unnested);
    EXPECT_TRUE(text.contains("Join SEMI build=right keys=[\"o.i16\" = \"t.i16\"]")) << text;
  }
}

TEST(UnnestingTest, NestedGroupedScalarsCanRestrictAChildOverASmallMiddleScan) {
  Catalog catalog = MakeCatalog();
  ASSERT_TRUE(
      catalog
          .Register("many", std::make_shared<testing::FakeTable>(testing::AllTypesSchema(), 10000))
          .ok());
  constexpr std::string_view kSql =
      "SELECT (SELECT (SELECT COUNT(*) FROM many z WHERE z.i32 = u.i32) "
      "FROM {0} u WHERE u.i32 = t.i32 {1} GROUP BY u.i32) FROM t";
  for (const auto& [middle, filter] :
       {std::pair{"t", ""}, std::pair{"t", "AND u.i32 < 3"},
        std::pair{"(SELECT CAST(i16 AS INTEGER) AS i32 FROM ok)", ""}}) {
    const auto bound = BindSql(std::format(kSql, middle, filter), catalog);
    ASSERT_TRUE(bound.ok()) << bound.status();
    const auto unnested = Unnest(bound->root, kBuildSideRatio);
    ASSERT_TRUE(unnested.ok()) << unnested.status();
    const auto text = TreeText(*unnested);
    EXPECT_TRUE(text.contains("Join SEMI build=right keys=[\"z.i32\" = \"u.i32\"]")) << text;
  }
}

TEST(UnnestingTest, StackedDomainAggregatesCloneTheOuterScanOncePerDomain) {
  for (const std::string_view anchor : {"u.i16 = t.i16 AND ", ""}) {
    std::string sql = "SELECT i16";
    for (int n = 1; n <= 4; ++n) {
      sql += ", (SELECT COUNT(*) FROM u WHERE " + std::string(anchor) +
             "u.i32 < t.i32 AND u.i64 > " + std::to_string(n) + ")";
      const auto plan = UnnestedOf(sql + " FROM t");
      const std::string_view scan = "Scan table=t ";
      int scans = 0;
      for (auto pos = plan.text.find(scan); pos != std::string::npos;
           pos = plan.text.find(scan, pos + scan.size())) {
        ++scans;
      }
      EXPECT_EQ(scans, n + 1) << plan.text;
    }
  }
}

TEST(UnnestingTest, ProjectedKeyedDomainDoesNotCloneTheEarlierScalar) {
  const auto plan = UnnestedOf(
      "SELECT o.n, (SELECT COUNT(*) FROM u WHERE u.i16 = o.k AND u.i32 <= o.cutoff) "
      "FROM (SELECT t.i16 AS k, t.i32 AS cutoff, "
      "(SELECT MAX(ok.i16) FROM ok WHERE ok.i16 = t.i16) AS n FROM t) o");
  const std::string_view scan = "Scan table=ok ";
  const auto first = plan.text.find(scan);
  ASSERT_NE(first, std::string::npos) << plan.text;
  EXPECT_EQ(plan.text.find(scan, first + scan.size()), std::string::npos) << plan.text;
}

// Decision 20's proof decides the join back (ADR 0041's SQ6): INNER only where the comparison
// rejects the subquery's empty value. COUNT's 0 passes `= 0` and fails `> 0`; a strict combination
// of MAX keeps its NULL. The proof folds no constants, so `COUNT(*) + 1 > 1`, which rejects the 1
// the empty row gives, still joins back LEFT, as COALESCE and CASE items do: correct, only slower.
TEST(UnnestingTest, TheProofDecidesTheJoinBack) {
  struct Case {
    std::string_view sql;
    JoinBack join_back;
  };
  for (const Case& c : {
           Case{.sql = "SELECT i16 FROM t WHERE (SELECT COUNT(*) FROM u WHERE u.i64 = t.i64) > 0",
                .join_back = JoinBack::kInner},
           Case{.sql = "SELECT i16 FROM t WHERE (SELECT COUNT(*) FROM u WHERE u.i64 = t.i64) = 0",
                .join_back = JoinBack::kLeft},
           Case{.sql = "SELECT i16 FROM t WHERE i32 > (SELECT MAX(u.i32) * 2 FROM u WHERE u.i64 = "
                       "t.i64)",
                .join_back = JoinBack::kInner},
           Case{.sql =
                    "SELECT i16 FROM t WHERE (SELECT COUNT(*) + 1 FROM u WHERE u.i64 = t.i64) > 1",
                .join_back = JoinBack::kLeft},
           Case{.sql = "SELECT i16 FROM t WHERE (SELECT COALESCE(SUM(u.i32), 0) FROM u WHERE u.i64 "
                       "= t.i64) > 0",
                .join_back = JoinBack::kLeft},
           Case{.sql = "SELECT i16 FROM t WHERE (SELECT CASE WHEN MAX(u.i32) > 0 THEN 1 ELSE 2 END "
                       "FROM u WHERE u.i64 = t.i64) = 1",
                .join_back = JoinBack::kLeft},
       }) {
    SCOPED_TRACE(c.sql);
    const Unnested unnested = UnnestedOf(c.sql);
    ASSERT_EQ(unnested.join_backs.size(), 1U) << unnested.text;
    EXPECT_EQ(unnested.join_backs.front(), c.join_back) << unnested.text;
    EXPECT_NE(unnested.text.find(c.join_back == JoinBack::kInner ? "Join INNER" : "Join LEFT"),
              std::string::npos)
        << unnested.text;
  }
}

// ADR 0041's SQ5a: a correlated value anywhere in a condition. The proof passes Computes, Filters
// that decide nothing and joins reached from their left to the condition that rejects the empty
// value: a strict combination of a SUM is NULL there, a COUNT's 0 is not, an OR or a CASE decides
// nothing, and a second value's join, an IN's semi join or an inner ON's filter stands between.
TEST(UnnestingTest, TheProofDecidesTheJoinBackOfAValueInACondition) {
  constexpr std::string_view kSum = "(SELECT SUM(u.i32) FROM u WHERE u.i64 = t.i64)";
  constexpr std::string_view kCount = "(SELECT COUNT(*) FROM u WHERE u.i64 = t.i64)";
  constexpr std::string_view kOtherSum = "(SELECT SUM(ok.i16) FROM ok WHERE ok.i16 = t.i16)";
  constexpr std::string_view kOtherCount = "(SELECT COUNT(*) FROM ok WHERE ok.i16 = t.i16)";
  struct Case {
    std::string sql;
    std::vector<JoinBack> join_backs;
  };
  for (const Case& c : {
           Case{.sql = std::format("SELECT i16 FROM t WHERE i32 > 2 * {}", kSum),
                .join_backs = {JoinBack::kInner}},
           Case{.sql = std::format("SELECT i16 FROM t WHERE i32 > 2 * {}", kCount),
                .join_backs = {JoinBack::kLeft}},
           Case{.sql = std::format("SELECT i16 FROM t WHERE {} > 0 OR i16 = 1", kCount),
                .join_backs = {JoinBack::kLeft}},
           Case{.sql =
                    std::format("SELECT i16 FROM t WHERE CAST({} - 1 AS USMALLINT) >= 0 AND {} > 0",
                                kCount, kCount),
                .join_backs = {JoinBack::kInner}},
           Case{.sql = std::format("SELECT i16 FROM t WHERE {} + {} > 3", kSum, kOtherSum),
                .join_backs = {JoinBack::kInner, JoinBack::kInner}},
           Case{.sql = std::format("SELECT i16 FROM t WHERE {} > {}", kCount, kOtherCount),
                .join_backs = {JoinBack::kLeft, JoinBack::kLeft}},
           Case{.sql = std::format("SELECT i16 FROM t WHERE {} + 0 >= 0 AND i16 IN (SELECT ok.i16 "
                                   "FROM ok) AND {} > 0",
                                   kCount, kCount),
                .join_backs = {JoinBack::kInner}},
           Case{.sql = std::format("SELECT t.i16 FROM t JOIN ok ON ok.i16 = t.i16 AND {} + 0 >= 0 "
                                   "WHERE {} > 0",
                                   kCount, kCount),
                .join_backs = {JoinBack::kInner}},
           Case{.sql = std::format("SELECT i16 FROM t WHERE {} >= 0 AND (SELECT MAX(u.i32) FROM u) "
                                   "> 0",
                                   kCount),
                .join_backs = {JoinBack::kLeft}},
       }) {
    SCOPED_TRACE(c.sql);
    const Unnested unnested = UnnestedOf(c.sql);
    EXPECT_EQ(unnested.join_backs, c.join_backs) << unnested.text;
  }
}

// ADR 0041's SQ5b: a correlated value outside a condition. Its join back meets the block's
// aggregation, Sort or Project before any Filter that rejects its empty value, so it is LEFT: a
// select item (alone, in a CASE, under LIMIT or DISTINCT), an ORDER BY item, a GROUP BY key (next
// to ROLLUP too), an aggregate's argument (also in HAVING), a value in a correlated block's item.
// Where a condition of WHERE or an inner ON that rejects it reads the value too, the value stands
// below that condition, which decides it INNER; under OR, or as an IN probe, it stays LEFT.
TEST(UnnestingTest, TheProofDecidesTheJoinBackOfAValueOutsideConditions) {
  constexpr std::string_view kSum = "(SELECT SUM(u.i32) FROM u WHERE u.i64 = t.i64)";
  constexpr std::string_view kCount = "(SELECT COUNT(*) FROM u WHERE u.i64 = t.i64)";
  constexpr std::string_view kOtherSum = "(SELECT SUM(ok.i16) FROM ok WHERE ok.i16 = t.i16)";
  constexpr JoinBack kLeft = JoinBack::kLeft;
  constexpr JoinBack kInner = JoinBack::kInner;
  struct Case {
    std::string sql;
    std::vector<JoinBack> join_backs;
  };
  for (const Case& c : {
           Case{.sql = std::format("SELECT i16, {} FROM t", kCount), .join_backs = {kLeft}},
           Case{.sql = std::format("SELECT i16, {} FROM t", kSum), .join_backs = {kLeft}},
           Case{.sql = std::format("SELECT CASE WHEN {} > 0 THEN 1 ELSE 0 END FROM t", kSum),
                .join_backs = {kLeft}},
           Case{.sql = std::format("SELECT i16, {} FROM t LIMIT 2", kSum), .join_backs = {kLeft}},
           Case{.sql = std::format("SELECT DISTINCT {} FROM t", kSum), .join_backs = {kLeft}},
           Case{.sql = std::format("SELECT i16 FROM t ORDER BY {}", kSum), .join_backs = {kLeft}},
           Case{.sql = std::format("SELECT {} AS k, COUNT(*) FROM t GROUP BY 1", kSum),
                .join_backs = {kLeft}},
           Case{.sql = std::format("SELECT {0} AS k, i16 % 2 AS p, COUNT(*) FROM t GROUP BY {0}, "
                                   "ROLLUP (i16 % 2)",
                                   kSum),
                .join_backs = {kLeft}},
           Case{.sql = std::format("SELECT SUM(i32 * {}) FROM t", kSum), .join_backs = {kLeft}},
           Case{.sql = std::format("SELECT i16 FROM t GROUP BY i16 HAVING SUM(i32 * {}) > 0", kSum),
                .join_backs = {kLeft}},
           Case{.sql = std::format("SELECT {}, {} FROM t", kSum, kOtherSum),
                .join_backs = {kLeft, kLeft}},
           Case{.sql = std::format("SELECT i16, {0} FROM t WHERE {0} > 0", kSum),
                .join_backs = {kInner}},
           Case{.sql = std::format("SELECT i16, {0} FROM t WHERE {0} > 0 OR i16 = 1", kSum),
                .join_backs = {kLeft}},
           Case{.sql = std::format("SELECT t.i16, {0} FROM t JOIN ok ON ok.i16 = t.i16 AND {0} > 0",
                                   kSum),
                .join_backs = {kInner}},
           Case{.sql =
                    std::format("SELECT {0} AS k, COUNT(*) FROM t WHERE {0} > 0 GROUP BY 1", kSum),
                .join_backs = {kInner}},
           Case{
               .sql = std::format("SELECT i16, {0} FROM t WHERE {0} IN (SELECT i16 FROM ok)", kSum),
               .join_backs = {kLeft}},
           Case{.sql = std::format("SELECT i16, {} FROM t WHERE {} > 0", kSum, kOtherSum),
                .join_backs = {kLeft, kInner}},
           // The outer value in WHERE, and the value in its block's aggregate argument.
           Case{.sql = "SELECT i16 FROM t WHERE (SELECT MAX(u.i32 + (SELECT COUNT(*) FROM ok WHERE "
                       "ok.i16 = u.i16)) FROM u WHERE u.i64 = t.i64) > 5",
                .join_backs = {kInner, kLeft}},
           Case{.sql = "SELECT i16, (SELECT SUM(u.i32 * (SELECT COUNT(*) FROM ok WHERE ok.i16 = "
                       "u.i16)) FROM u WHERE u.i64 = t.i64) FROM t",
                .join_backs = {kLeft, kLeft}},
       }) {
    SCOPED_TRACE(c.sql);
    const Unnested unnested = UnnestedOf(c.sql);
    EXPECT_EQ(unnested.join_backs, c.join_backs) << unnested.text;
  }
}

// On a LEFT join back a count is computed under a fresh id and read above the join through
// COALESCE(fresh, 0) under its own, so the comparison above reads 0 for an outer row with no group;
// the join builds the aggregate, which it pads.
TEST(UnnestingTest, TheLeftJoinBackReadsACountThroughCoalesce) {
  const Unnested unnested =
      UnnestedOf("SELECT i16 FROM t WHERE (SELECT COUNT(*) FROM u WHERE u.i64 = t.i64) = 0");
  const std::string& text = unnested.text;
  const std::size_t coalesce = text.find("Compute COALESCE(count_star(), 0)");
  const std::size_t join = text.find("Join LEFT build=right");
  const std::size_t group = text.find("GroupAggregate");
  ASSERT_NE(coalesce, std::string::npos) << text;
  ASSERT_NE(join, std::string::npos) << text;
  ASSERT_NE(group, std::string::npos) << text;
  EXPECT_LT(coalesce, join) << "above the join: " << text;
  EXPECT_LT(join, group) << text;
}

// The select list moves above a LEFT join back, so a padded row computes it over the empty values:
// a constant item keeps its constant (1 over ORDER BY COUNT(*)), which the comparison then passes.
TEST(UnnestingTest, TheSelectItemMovesAboveALeftJoinBack) {
  const Unnested unnested = UnnestedOf(
      "SELECT i16 FROM t WHERE 1 = (SELECT 1 FROM u WHERE u.i64 = t.i64 ORDER BY COUNT(*))");
  const std::string& text = unnested.text;
  ASSERT_EQ(unnested.join_backs, std::vector<JoinBack>{JoinBack::kLeft}) << text;
  const std::size_t item = text.find("Compute 1");
  const std::size_t join = text.find("Join LEFT build=right");
  ASSERT_NE(item, std::string::npos) << text;
  ASSERT_NE(join, std::string::npos) << text;
  EXPECT_LT(item, join) << "the constant is computed above the join: " << text;
}

// A HAVING inside the block decides its value over the empty row too (decision 19): NULL where it
// rejects that row, the item where it keeps it, and not known otherwise. So COUNT(*) > 1 makes the
// value NULL there and `= 0` rejects it, INNER; COUNT(*) < 5 keeps the count's 0, which `= 0`
// passes, LEFT; a computed condition is not known, LEFT. Either way the HAVING is a CASE over the
// value, never a filter: a binding whose group it rejects still reads NULL (decision 17), so the
// condition's column stands above the group on both join backs. A HAVING folded to FALSE reads no
// column and rejects every row.
TEST(UnnestingTest, AHavingIsACaseOnBothJoinBacks) {
  struct Case {
    std::string_view having;
    JoinBack join_back;
  };
  for (const Case& c : {
           Case{.having = "COUNT(*) > 1", .join_back = JoinBack::kInner},
           Case{.having = "COUNT(*) < 5", .join_back = JoinBack::kLeft},
           Case{.having = "COUNT(*) % 2 = 0", .join_back = JoinBack::kLeft},
           Case{.having = "MAX(u.i16) > 100000", .join_back = JoinBack::kInner},
       }) {
    const std::string sql = std::format(
        "SELECT i16 FROM t WHERE (SELECT COUNT(*) FROM u WHERE u.i64 = t.i64 HAVING {}) = 0",
        c.having);
    SCOPED_TRACE(sql);
    const Unnested unnested = UnnestedOf(sql);
    ASSERT_EQ(unnested.join_backs, std::vector<JoinBack>{c.join_back}) << unnested.text;
    const std::size_t having = unnested.text.find("Compute HAVING");
    const std::size_t join =
        unnested.text.find(c.join_back == JoinBack::kInner ? "Join INNER" : "Join LEFT");
    const std::size_t group = unnested.text.find("GroupAggregate");
    ASSERT_NE(having, std::string::npos) << unnested.text;
    ASSERT_NE(join, std::string::npos) << unnested.text;
    ASSERT_NE(group, std::string::npos) << unnested.text;
    EXPECT_EQ(unnested.text.find("Filter \"count_star()\" >"), std::string::npos)
        << "no filter over the group: " << unnested.text;
    if (c.join_back == JoinBack::kInner) {
      EXPECT_LT(join, having) << "over the group, below the join: " << unnested.text;
    } else {
      EXPECT_LT(having, join) << "above the join: " << unnested.text;
    }
    EXPECT_LT(having, group) << unnested.text;
  }
}

// An uncorrelated value over the block's aggregate, from the slot after the aggregation, is a
// one-row join that moves up with the maps (decision 21): over the group below an INNER join back,
// above a LEFT one, where a binding without rows combines the empty value with it -- in a select
// item and in a HAVING alike.
TEST(UnnestingTest, AnUncorrelatedOneRowJoinMovesUpWithTheItem) {
  struct Case {
    std::string_view sql;
    JoinBack join_back;
  };
  for (const Case& c : {
           Case{.sql = "SELECT i16 FROM t WHERE i32 > (SELECT SUM(u.i32) + (SELECT MIN(i16) FROM "
                       "ok) FROM u WHERE u.i64 = t.i64)",
                .join_back = JoinBack::kInner},
           Case{.sql = "SELECT i16 FROM t WHERE i32 < (SELECT SUM(u.i32) FROM u WHERE u.i64 = "
                       "t.i64 HAVING SUM(u.i32) > (SELECT MIN(i16) FROM ok))",
                .join_back = JoinBack::kInner},
           Case{.sql = "SELECT i16 FROM t WHERE (SELECT COUNT(*) + (SELECT MIN(i16) FROM ok) FROM "
                       "u WHERE u.i64 = t.i64) = 1",
                .join_back = JoinBack::kLeft},
       }) {
    SCOPED_TRACE(c.sql);
    const Unnested unnested = UnnestedOf(c.sql);
    ASSERT_EQ(unnested.join_backs, std::vector<JoinBack>{c.join_back}) << unnested.text;
    const std::size_t one_row = unnested.text.find("Join ONE-ROW");
    const std::size_t join =
        unnested.text.find(c.join_back == JoinBack::kInner ? "Join INNER" : "Join LEFT");
    const std::size_t group = unnested.text.find("GroupAggregate");
    ASSERT_NE(one_row, std::string::npos) << unnested.text;
    ASSERT_NE(join, std::string::npos) << unnested.text;
    ASSERT_NE(group, std::string::npos) << unnested.text;
    if (c.join_back == JoinBack::kInner) {
      EXPECT_LT(join, one_row) << "over the group, below the join: " << unnested.text;
    } else {
      EXPECT_LT(one_row, join) << "above the join: " << unnested.text;
    }
    EXPECT_LT(one_row, group) << unnested.text;
  }
  // An IN or NOT IN conjunct of the block's HAVING is a semi or null-aware anti join over the
  // aggregate, which filters its one row: no rule takes it. The binder bound it in full first.
  const auto identity = [](const LogicalNodePtr& root) { return root; };
  for (const std::string_view in : {"IN", "NOT IN"}) {
    EXPECT_EQ(RefusalOf(std::format("SELECT i16 FROM t WHERE i32 = (SELECT COUNT(*) FROM u WHERE "
                                    "u.i64 = t.i64 HAVING COUNT(*) {} (SELECT i16 FROM ok))",
                                    in),
                        identity),
              "a correlated scalar subquery whose HAVING holds an IN subquery is not supported")
        << in;
  }
  // A one-row join whose right input reads an outer column has no rule: it would need unnesting on
  // both inputs (SQ8, SQ10).
  const auto correlated_one_row = [](const LogicalNodePtr& root) {
    return WithRight(root, [](const LogicalNodePtr& right) {
      return std::make_shared<const LogicalNode>(JoinNode{.kind = JoinKind::kOneRow,
                                                          .left = right,
                                                          .right = right,
                                                          .keys = {},
                                                          .residual = {},
                                                          .build = BuildSide::kRight,
                                                          .estimate = std::nullopt,
                                                          .span = {}});
    });
  };
  EXPECT_EQ(RefusalOf(kScalar, correlated_one_row),
            "a correlated scalar subquery over a block that is not an ungrouped aggregate over its "
            "correlation is not supported");
}

TEST(UnnestingTest, TraceDistinguishesARequiredSliceRetryFromItsFailure) {
  for (const bool replayable : {true, false}) {
    const auto* probe = replayable ? "t.i32" : "(SELECT MAX(s.i32) FROM u s WHERE s.i16=t.i16)";
    const auto plan =
        BindSql(std::format("SELECT CASE WHEN {} IN (SELECT u.i32 FROM u WHERE u.i16 <= t.i16 "
                            "ORDER BY u.i16 LIMIT 1) THEN 1 ELSE 0 END FROM t",
                            probe),
                MakeCatalog());
    ASSERT_TRUE(plan.ok()) << plan.status();
    testing::TraceRecorder sink;
    const auto result = UnnestWithParity(plan->root, sink);
    EXPECT_EQ(result.ok(), replayable) << result.status();
    const auto* rollback = sink.Find("rollback", "ordinary_refusal");
    const auto* domain = sink.Find("unnest_strategy", "slice_domain");
    const auto* retry =
        sink.Find("retry", replayable ? "domain_succeeded" : "slice_requires_domain");
    ASSERT_NE(rollback, nullptr);
    ASSERT_NE(domain, nullptr);
    ASSERT_NE(retry, nullptr);
    EXPECT_EQ(rollback->node_id, domain->node_id);
    EXPECT_EQ(domain->node_id, retry->node_id);
    EXPECT_LT(rollback->event_id, domain->event_id);
    EXPECT_LT(domain->event_id, retry->event_id);
    EXPECT_EQ(retry->outcome, replayable ? TraceOutcome::kApplied : TraceOutcome::kFailed);
    EXPECT_NE(sink.Find("mark", "single_slice_stream"), nullptr);
    EXPECT_EQ(sink.Find("unnest_refusal", "inexact_probe") == nullptr, replayable);
  }
}

TEST(UnnestingTest, TraceDistinguishesSafeAndUnsafeIndependentNotIn) {
  for (const bool safe : {false, true}) {
    const auto plan = UnnestedOf(
        std::format("SELECT t.i16 FROM t WHERE t.i32 NOT IN (SELECT u.i32 FROM u WHERE {})",
                    safe ? "t.i16 % 2 = 0 AND t.i16 IS NOT NULL" : "CAST(t.i32 AS SMALLINT) > 0"));
    EXPECT_NE(plan.decisions.Find("membership_key", "null_semantics"), nullptr);
    const auto* choice = plan.decisions.Find(
        "membership", safe ? "independent_not_in" : "unsafe_or_dependent_inputs");
    ASSERT_NE(choice, nullptr);
    EXPECT_EQ(choice->outcome, safe ? TraceOutcome::kApplied : TraceOutcome::kRejected);
  }
}

TEST(UnnestingTest, TraceExplainsWhenNestedLookupsPayForTwoBuilds) {
  for (const int keys : {2, 8192}) {
    auto catalog = MakeCatalog();
    auto table = std::make_shared<testing::FakeTable>(testing::AllTypesSchema(), 8192);
    table->WithStats(0, 0, {.min = 0, .max = keys - 1, .null_count = 0, .rows = 8192});
    ASSERT_TRUE(catalog.Register("probes", table).ok());
    const auto plan = BindSql(
        "SELECT g.i32 FROM probes g WHERE g.i32 NOT IN "
        "(SELECT m.i32 FROM probes m WHERE m.i16=g.i16 AND "
        "EXISTS (SELECT 1 FROM ok i WHERE i.i16=g.i16))",
        catalog);
    ASSERT_TRUE(plan.ok()) << plan.status();
    testing::TraceRecorder sink;
    const auto result = UnnestWithParity(plan->root, sink);
    ASSERT_TRUE(result.ok()) << result.status();
    const bool repeat = keys == 2;
    const auto* cost = sink.Find("nested_cost", repeat ? "repeat_probes" : "few_candidate_pairs");
    ASSERT_NE(cost, nullptr);
    EXPECT_EQ(testing::Fact(*cost, "probes"), 8192);
    EXPECT_EQ(testing::Fact(*cost, "pairs").value_or(-1) >=
                  testing::Fact(*cost, "threshold").value_or(-1),
              repeat);
    EXPECT_EQ(sink.Find("membership", "nested_lookups") != nullptr, repeat);
  }
}

TEST(UnnestingTest, TraceExplainsSetWitnessesAndIndependentPresence) {
  const auto catalog = MakeCatalog();
  for (const auto* op : {"UNION ALL", "INTERSECT"}) {
    SCOPED_TRACE(op);
    const auto plan = BindSql(
        std::format("SELECT t.i16 FROM t WHERE EXISTS (SELECT u.i16 FROM u WHERE u.i16 = t.i16 "
                    "{} SELECT ok.i16 FROM ok)",
                    op),
        catalog);
    ASSERT_TRUE(plan.ok()) << plan.status();
    testing::TraceRecorder sink;
    PlannerTrace trace(sink);
    trace.Start();
    const auto result = Unnest(plan->root, kBuildSideRatio, nullptr, &trace);
    trace.Finish(result.ok());
    ASSERT_TRUE(result.ok()) << result.status();
    EXPECT_NE(sink.Find("grouping", "set_domain"), nullptr);
    const auto* domain = sink.Find("domain", "outer_input");
    ASSERT_NE(domain, nullptr);
    EXPECT_EQ(testing::Fact(*domain, "bindings"), 1);
    if (std::string_view(op) == "UNION ALL") {
      const auto* arm = sink.Find("domain_operation", "bind_set_arm");
      ASSERT_NE(arm, nullptr);
      EXPECT_EQ(testing::Fact(*arm, "witness_limit"), 1);
      EXPECT_NE(sink.Find("domain_operation", "one_witness"), nullptr);
    } else {
      EXPECT_NE(sink.Find("domain_operation", "independent_presence"), nullptr);
      EXPECT_EQ(sink.Find("domain_operation", "bind_set_arm"), nullptr);
    }
    const auto plain = Unnest(plan->root, kBuildSideRatio);
    ASSERT_TRUE(plain.ok()) << plain.status();
    EXPECT_EQ(TreeText(*result), TreeText(*plain));
  }
}

TEST(UnnestingTest, TraceExplainsUnsafeGroupingDomainRefusal) {
  const auto plan = BindSql(
      "SELECT t.i16 FROM t WHERE EXISTS "
      "(SELECT 1 FROM u WHERE u.i16 = t.i16 AND CAST(u.i64 AS SMALLINT) > 0 "
      "GROUP BY ROLLUP(u.i32) HAVING COUNT(*) = 0)",
      MakeCatalog());
  ASSERT_TRUE(plan.ok()) << plan.status();
  testing::TraceRecorder sink;
  const auto result = UnnestWithParity(plan->root, sink);
  ASSERT_FALSE(result.ok());
  const auto* grouping = sink.Find("grouping", "correlated_grouping_sets");
  ASSERT_NE(grouping, nullptr);
  const auto* refused = sink.Find("unnest_refusal", "unsafe_binding_input");
  ASSERT_NE(refused, nullptr);
  EXPECT_EQ(refused->outcome, TraceOutcome::kRejected);
  EXPECT_EQ(refused->node_id, grouping->node_id);
  EXPECT_EQ(sink.Find("unnest_proof", "closed_input_and_preserved_outputs"), nullptr);
}

TEST(UnnestingTest, TraceShowsTheOuterKeyRestrictionBoundary) {
  for (const int rows : {399, 400}) {
    auto catalog = MakeCatalog();
    ASSERT_TRUE(
        catalog
            .Register("many", std::make_shared<testing::FakeTable>(testing::AllTypesSchema(), rows))
            .ok());
    const auto plan =
        BindSql("SELECT (SELECT MAX(m.i32) FROM many m WHERE m.i64 = t.i64) FROM t", catalog);
    ASSERT_TRUE(plan.ok()) << plan.status();
    testing::TraceRecorder sink;
    PlannerTrace trace(sink);
    trace.Start();
    const auto result = Unnest(plan->root, kBuildSideRatio, nullptr, &trace);
    trace.Finish(result.ok());
    ASSERT_TRUE(result.ok()) << result.status();
    const auto* event =
        sink.Find("key_restriction", rows == 400 ? "clone_outer" : "insufficient_reduction");
    ASSERT_NE(event, nullptr);
    EXPECT_EQ(event->outcome, rows == 400 ? TraceOutcome::kApplied : TraceOutcome::kRejected);
    EXPECT_EQ(testing::Fact(*event, "inner_rows"), rows);
    EXPECT_EQ(testing::Fact(*event, "outer_rows"), 100);
    EXPECT_EQ(testing::Fact(*event, "min_ratio"), 4);
    EXPECT_EQ(TreeText(*result).contains("Join SEMI"), rows == 400);
  }
}

// The exact clone must remain available if the smaller membership scan admits
// more groups than estimated. Exercise both the traced and untraced optimizer.
arrow::Result<LogicalNodePtr> OptimizeRestriction(const LogicalPlan& bound,
                                                  testing::TraceRecorder& sink) {
  BindOptions options{.join_order = JoinOrderSearch::kDPccp, .memory_limit = 3'000'000};
  LogicalPlan original;
  ARROW_ASSIGN_OR_RAISE(auto plain, Optimize(bound, options, &original));
  PlannerTrace trace(sink);
  trace.Start();
  options.trace = &trace;
  LogicalPlan retry;
  const auto traced = Optimize(bound, options, &retry);
  trace.Finish(traced.ok());
  ARROW_RETURN_NOT_OK(traced.status());
  EXPECT_EQ(TreeText(traced->root), TreeText(plain.root));
  if (sink.Find("key_restriction", "cheaper_domain") != nullptr) {
    EXPECT_NE(original.root, nullptr);
    EXPECT_NE(retry.root, nullptr);
    if (original.root && retry.root) {
      EXPECT_EQ(TreeText(original.root), TreeText(retry.root));
      EXPECT_NE(TreeText(original.root), TreeText(plain.root));
    }
  }
  return plain.root;
}

TEST(UnnestingTest, RestrictsGroupsWithTheSmallerEquivalentKeyThroughAProjection) {
  auto catalog = MakeCatalog();
  ASSERT_TRUE(
      catalog
          .Register("many", std::make_shared<testing::FakeTable>(testing::AllTypesSchema(), 10000))
          .ok());
  // The key comes from many, but every outer row also has a matching key in t.
  // Extra groups can overflow a checked sum, and a formerly empty build
  // can expose a checked argument on its previously skipped probe. A distinct
  // count would have to retain every new key/value pair.
  for (const auto* inputs : {"many a JOIN t", "t JOIN many a"}) {
    for (const auto& [aggregate, equality, cheaper] :
         {std::tuple{"MAX(m.i32)", "=", true}, std::tuple{"SUM(m.h)", "=", false},
          std::tuple{"MAX(ABS(m.i64))", "=", false},
          std::tuple{"COUNT(DISTINCT m.i32)", "=", false},
          std::tuple{"MAX(m.i32)", "IS NOT DISTINCT FROM", false}}) {
      const auto sql = std::format(
          "SELECT x.k FROM (SELECT a.i16 AS k FROM {} ON a.i16=t.i16) x "
          "WHERE (SELECT {} FROM many m JOIN many n ON m.i32=n.i32 WHERE m.i16 {} x.k) > 0",
          inputs, aggregate, equality);
      SCOPED_TRACE(sql);
      const auto plan = BindSql(sql, catalog, {.join_order = JoinOrderSearch::kDPccp});
      ASSERT_TRUE(plan.ok()) << plan.status();
      testing::TraceRecorder sink;
      const auto result = OptimizeRestriction(*plan, sink);
      ASSERT_TRUE(result.ok()) << result.status();
      const auto* join = testing::FirstJoin(LogicalPlan{.root = *result});
      ASSERT_NE(join, nullptr);
      ASSERT_EQ(join->kind, JoinKind::kInner);
      const auto* restriction = testing::FirstJoin(LogicalPlan{.root = join->right});
      ASSERT_NE(restriction, nullptr);
      ASSERT_EQ(restriction->kind, JoinKind::kSemi) << TreeText(*result);
      EXPECT_EQ(sink.Find("key_restriction", "cheaper_domain") != nullptr, cheaper);
      EXPECT_EQ(testing::ScannedTable(*restriction->right), cheaper ? "t" : "")
          << TreeText(*result);
    }
  }
}

TEST(UnnestingTest, ChecksDecimalWideningThroughoutTheMembershipProbe) {
  auto catalog = MakeCatalog();
  const auto schema = arrow::schema(
      {arrow::field("k", arrow::int16()), arrow::field("v", arrow::decimal128(4, 2))});
  ASSERT_TRUE(catalog.Register("many", std::make_shared<testing::FakeTable>(schema, 10000)).ok());
  // An empty exact membership set can skip the entire probe, including join residuals
  // and conversions in aggregate arguments. The catalog has no physical decimal bounds.
  // Comparing the average with a decimal column, however, converts in DOUBLE.
  for (const auto& [aggregate, residual, threshold, cheaper] :
       {std::tuple{"MAX(m.v)", "", "0", true}, std::tuple{"AVG(m.v)", "", "a.v", true},
        std::tuple{"MAX(CAST(m.v AS DECIMAL(5,3)))", "", "0", false},
        std::tuple{"MAX(m.v)", " AND CAST(m.v AS DECIMAL(5,3)) > CAST(n.v AS DECIMAL(5,3))", "0",
                   false}}) {
    const auto sql = std::format(
        "SELECT a.k FROM many a JOIN t ON a.k = t.i16 WHERE "
        "(SELECT {} FROM many m JOIN many n ON m.k = n.k{} WHERE m.k = a.k) > {}",
        aggregate, residual, threshold);
    SCOPED_TRACE(sql);
    const auto plan = BindSql(sql, catalog, {.join_order = JoinOrderSearch::kDPccp});
    ASSERT_TRUE(plan.ok()) << plan.status();
    testing::TraceRecorder sink;
    const auto result = OptimizeRestriction(*plan, sink);
    ASSERT_TRUE(result.ok()) << result.status();
    EXPECT_EQ(sink.Find("key_restriction", "cheaper_domain") != nullptr, cheaper)
        << TreeText(*result);
  }
}

TEST(UnnestingTest, ARestrictionMustFindTheWholeTupleInOneScan) {
  auto catalog = MakeCatalog();
  ASSERT_TRUE(
      catalog
          .Register("many", std::make_shared<testing::FakeTable>(testing::AllTypesSchema(), 10000))
          .ok());
  for (const bool split : {false, true}) {
    // a.i16 is available on t through the join. The two payloads have no
    // equivalent columns on the opposite side.
    const auto sql = std::format(
        "SELECT a.i16 FROM many a JOIN t ON a.i16 = t.i16 WHERE a.i32 > "
        "(SELECT MAX(m.i32) FROM many m JOIN many n ON m.i32 = n.i32 "
        "WHERE m.i64 = t.i64 AND {})",
        split ? "m.i32 = a.i32" : "m.i16 = a.i16");
    SCOPED_TRACE(sql);
    const auto plan = BindSql(sql, catalog, {.join_order = JoinOrderSearch::kDPccp});
    ASSERT_TRUE(plan.ok()) << plan.status();
    testing::TraceRecorder sink;
    const auto result = OptimizeRestriction(*plan, sink);
    ASSERT_TRUE(result.ok()) << result.status();
    EXPECT_EQ(sink.Find("key_restriction", "cheaper_domain") != nullptr, !split);
    const auto* event = sink.Find("key_restriction", split ? "clone_outer" : "cheaper_domain");
    ASSERT_NE(event, nullptr) << TreeText(*result);
    EXPECT_EQ(testing::Fact(*event, "keys"), 2);
  }
}

TEST(UnnestingTest, PricesFilteredMembershipButCapsTheWholeScan) {
  const auto scan = [](ColumnId id, std::optional<int64_t> rows,
                       std::optional<int64_t> distinct = {}) {
    auto table = std::make_shared<testing::FakeTable>(testing::AllTypesSchema(), rows);
    if (rows) {
      table->WithDistinctCount(0, /*field=*/2, distinct.value_or(*rows));
    }
    return std::make_shared<const LogicalNode>(
        ScanNode{.table = table, .fields = {2}, .ids = {id}});
  };
  constexpr ColumnId kLookup{52};
  const auto filtered = std::make_shared<const LogicalNode>(
      FilterNode{.input = scan(kLookup, 100), .predicates = {Compare(kLookup, CompareOp::kEq, 1)}});
  JoinNode outer{.left = scan(kOuter, 1000),
                 .right = filtered,
                 .keys = {{.left = Bigint(kOuter), .right = Bigint(kLookup)}},
                 .estimate = 10};
  JoinNode semi{.kind = JoinKind::kSemi,
                .left = scan(kValue, 400),
                .right = std::make_shared<const LogicalNode>(outer),
                .keys = {{.left = Bigint(kValue), .right = Bigint(kOuter)}},
                .estimate = 400};
  // An explicit membership test needs all the predicates of the original join.
  EXPECT_EQ(CheaperKeyRestriction(semi), nullptr);
  semi.outer_key_restriction = JoinNode::Restriction::kGuarded;
  EXPECT_EQ(CheaperKeyRestriction(semi), nullptr);
  semi.outer_key_restriction = JoinNode::Restriction::kExact;
  EXPECT_EQ(CheaperKeyRestriction(semi, nullptr, std::array{filtered}), nullptr);
  semi.outer_key_restriction = JoinNode::Restriction::kSafe;
  const auto cheaper = CheaperKeyRestriction(semi);
  ASSERT_NE(cheaper, nullptr);
  const auto& reduced = std::get<JoinNode>(*cheaper);
  EXPECT_EQ(reduced.right, filtered);
  EXPECT_EQ(reduced.keys.front().right.id, kLookup);
  EXPECT_EQ(reduced.outer_key_restriction, JoinNode::Restriction::kNone);
  semi.estimate = 399;
  EXPECT_EQ(CheaperKeyRestriction(semi), nullptr);
  semi.estimate = 400;
  outer.kind = JoinKind::kLeft;
  semi.right = std::make_shared<const LogicalNode>(outer);
  EXPECT_EQ(CheaperKeyRestriction(semi), nullptr);
  outer.kind = JoinKind::kInner;
  outer.right = WithInputs(*filtered, {scan(kLookup, std::nullopt)});
  semi.right = std::make_shared<const LogicalNode>(outer);
  EXPECT_EQ(CheaperKeyRestriction(semi), nullptr);

  // The larger scan is too big to build but still constrains the number of groups.
  // Both traversal orders must reject a smaller scan with many more distinct keys.
  outer.estimate = 1000;
  for (const bool reverse : {false, true}) {
    SCOPED_TRACE(reverse);
    outer.left = reverse ? scan(kOuter, 100, 100) : scan(kOuter, 1000, 3);
    outer.right = reverse ? scan(kLookup, 1000, 3) : scan(kLookup, 100, 100);
    semi.right = std::make_shared<const LogicalNode>(outer);
    EXPECT_EQ(CheaperKeyRestriction(semi), nullptr);
  }
  outer.left = scan(kOuter, 100, 3);
  semi.right = std::make_shared<const LogicalNode>(outer);
  EXPECT_NE(CheaperKeyRestriction(semi), nullptr);
}

TEST(UnnestingTest, CountsARepeatedLookupFieldOnceWhenPricingTupleKeys) {
  // (x, y) joined on x = k AND y = k is bounded by the distinct values of k,
  // even though the complete tuple maps to (k, k) on the larger scan.
  constexpr ColumnId kLookup{52};
  constexpr ColumnId kSecond{53};
  constexpr ColumnId kOther{54};
  const auto pairs = [](ColumnId x, ColumnId y, int64_t rows) {
    auto schema =
        arrow::schema({arrow::field("x", arrow::int64()), arrow::field("y", arrow::int64())});
    auto table = std::make_shared<testing::FakeTable>(schema, rows);
    table->WithDistinctCount(0, 0, 10).WithDistinctCount(0, 1, 10);
    return std::make_shared<const LogicalNode>(
        ScanNode{.table = table, .fields = {0, 1}, .ids = {x, y}});
  };
  auto lookup = std::make_shared<testing::FakeTable>(testing::AllTypesSchema(), 500);
  lookup->WithDistinctCount(0, 2, 10);
  JoinNode outer{.left = pairs(kOuter, kSecond, 100),
                 .right = std::make_shared<const LogicalNode>(
                     ScanNode{.table = lookup, .fields = {2}, .ids = {kLookup}}),
                 .keys = {{.left = Bigint(kOuter), .right = Bigint(kLookup)},
                          {.left = Bigint(kSecond), .right = Bigint(kLookup)}},
                 .estimate = 1000};
  JoinNode semi{.kind = JoinKind::kSemi,
                .left = pairs(kValue, kOther, 4000),
                .right = std::make_shared<const LogicalNode>(outer),
                .keys = {{.left = Bigint(kValue), .right = Bigint(kOuter)},
                         {.left = Bigint(kOther), .right = Bigint(kSecond)}},
                .estimate = 4000,
                .outer_key_restriction = JoinNode::Restriction::kSafe};
  const auto cheaper = CheaperKeyRestriction(semi);
  ASSERT_NE(cheaper, nullptr);
  const auto& reduced = std::get<JoinNode>(*cheaper);
  EXPECT_EQ(reduced.right, outer.right);
  ASSERT_EQ(reduced.keys.size(), 2U);
  EXPECT_EQ(reduced.keys[0].right.id, kLookup);
  EXPECT_EQ(reduced.keys[1].right.id, kLookup);
  semi.estimate = 400;
  EXPECT_EQ(CheaperKeyRestriction(semi), nullptr);
}

TEST(UnnestingTest, TraceLinksScalarProofToTheOriginalDependentJoin) {
  const auto catalog = MakeCatalog();
  const auto bound = BindSql(kScalar, catalog);
  ASSERT_TRUE(bound.ok()) << bound.status();
  LogicalNodePtr alone = bound->root;
  while (!std::holds_alternative<DependentJoinNode>(*alone)) {
    alone = InputsOf(*alone).front();
  }
  for (const auto& root : {bound->root, alone}) {
    testing::TraceRecorder sink;
    PlannerTrace trace(sink);
    trace.Start();
    const auto source = trace.NodeId(alone);
    const auto unnested = Unnest(root, kBuildSideRatio, nullptr, &trace);
    trace.Finish(unnested.ok());
    ASSERT_TRUE(unnested.ok()) << unnested.status();
    const bool inner = root != alone;
    const auto* empty =
        sink.Find("empty_proof", inner ? "rejecting_predicate" : "no_rejecting_filter");
    ASSERT_NE(empty, nullptr);
    EXPECT_EQ(empty->node_id, source);
    EXPECT_EQ(empty->outcome, inner ? TraceOutcome::kApplied : TraceOutcome::kRejected);
    EXPECT_NE(sink.Find("scalar_key", "equivalence_class"), nullptr);
    EXPECT_NE(sink.Find("key_restriction", inner ? "single_scan_key" : "missing_estimate"),
              nullptr);
    const auto* proof =
        sink.Find("join_back", inner ? "rejects_empty_value" : "preserve_empty_value");
    ASSERT_NE(proof, nullptr);
    EXPECT_EQ(proof->node_id, source);
    EXPECT_EQ(testing::Fact(*proof, "inner"), inner ? 1 : 0);
    EXPECT_NE(sink.Find("unnest_strategy", "scalar_value"), nullptr);
    EXPECT_NE(sink.Find("unnest_proof", "closed_input_and_preserved_outputs"), nullptr);
    const auto* applied = sink.Find("dependent_join", "decorrelated");
    ASSERT_NE(applied, nullptr);
    EXPECT_EQ(applied->node_id, source);
    EXPECT_GT(testing::Fact(*applied, "result_id").value_or(0), 0);
  }
}

}  // namespace
}  // namespace antb1::plan
