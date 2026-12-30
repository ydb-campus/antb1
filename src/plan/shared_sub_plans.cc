#include "antb1/plan/shared_sub_plans.h"

#include <algorithm>
#include <array>
#include <bitset>
#include <cstdint>
#include <format>
#include <functional>
#include <iterator>
#include <limits>
#include <map>
#include <optional>
#include <ranges>
#include <set>
#include <span>
#include <string>
#include <string_view>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <variant>
#include <vector>

#include <arrow/type.h>

#include "antb1/common/narrow.h"
#include "antb1/plan/logical_plan.h"
#include "antb1/plan/planner_trace.h"
#include "antb1/plan/types.h"

#include "compute_safety.h"
#include "join_region.h"
#include "join_statistics.h"
#include "logical_plan_internal.h"
#include "predicate_domain.h"

namespace antb1::plan {
namespace {

// Defined below, and used by Origins: a constant as its type and its text.
std::string ConstantKey(const Constant& constant);
class Origins;
std::string WindowKey(const WindowCall& call, const Origins& origins, const LogicalNode& at);

// A column's plan-wide ordinal: two columns get the same one exactly when they come from the same
// place. This is the whole trick of the pass. A ColumnId is minted per reference, so two references
// to one CTE never share one, and BoundColumn::index is a position, which a scan reading one field
// fewer shifts in every node above it -- so neither can match the two sides. Where a column *comes
// from* is the same on both sides, and that is what this interns.
//
// **"The same place" includes the way there.** A table's field is one origin wherever it is read,
// so the two sides of a self-join read columns of one origin, and so do the COUNT(*)s of two
// aggregations: an origin alone cannot tell `a.k` from `b.k`, and two sub-plans grouping one by
// `a.k` and the other by `b.k` once keyed as one and were answered from one result. So every
// reference -- in a node's key, and inside the origin of a column defined from it -- carries its
// path: the inputs it is read through, from the node that reads it down to the node that defines
// it. Equivalent sub-plans have one shape, so their references take the same paths; the two sides
// of a join take different ones.
class Origins {
 public:
  static constexpr int kUnknown = -1;

  // Defines an ordinal for every column the plan's nodes mint, and the path of every column each
  // node outputs, inputs first.
  void Walk(const LogicalNodePtr& node) {
    if (node == nullptr) {
      return;
    }
    for (const LogicalNodePtr& input : InputsOf(*node)) {
      Walk(input);
    }
    Trace(*node);
    std::visit([this, &node](const auto& n) { Define(n, *node); }, *node);
  }

  [[nodiscard]] int Of(ColumnId id) const {
    const auto it = of_.find(static_cast<std::uint32_t>(id));
    return it == of_.end() ? kUnknown : it->second;
  }
  [[nodiscard]] bool has_window() const { return has_window_; }

  // A column reference that `at` reads, as a key: its ordinal and its path, or its position when it
  // has no id (the executor's positional plans, which never reach here from the binder).
  [[nodiscard]] std::string Key(const BoundColumn& column, const LogicalNode& at,
                                bool include_layout = false) const {
    if (column.id == kNoColumnId) {
      return std::format("@{}", column.index);
    }
    const auto path = PathOf(column.id, at);
    if (include_layout) {
      return std::format("c{}{}@{}:{}", Of(column.id), path, column.index, ToString(column.type));
    }
    return std::format("c{}{}", Of(column.id), path);
  }
  [[nodiscard]] std::string Key(const std::optional<BoundColumn>& column, const LogicalNode& at,
                                bool include_layout = false) const {
    return column.has_value() ? Key(*column, at, include_layout) : "-";
  }

  // The path from `at` to the node that defines `id`, which `at` reads from one of its inputs: that
  // input's index, then the input's own path to it. "/?" for a column read from outside `at`'s
  // inputs, a free variable, which no plan the physical planner gets holds.
  [[nodiscard]] std::string PathOf(ColumnId id, const LogicalNode& at) const {
    const std::vector<LogicalNodePtr> inputs = InputsOf(at);
    for (std::size_t k = 0; k < inputs.size(); ++k) {
      if (const std::string* path = Within(inputs[k].get(), id); path != nullptr) {
        return std::format("/{}{}", k, *path);
      }
    }
    return "/?";
  }

  // The path of `id` inside `node`, which outputs it: empty where `node` defines it. Null where
  // `node` does not output it.
  [[nodiscard]] const std::string* Within(const LogicalNode* node, ColumnId id) const {
    const auto paths = paths_.find(node);
    if (paths == paths_.end()) {
      return nullptr;
    }
    const auto path = paths->second.find(static_cast<std::uint32_t>(id));
    return path == paths->second.end() ? nullptr : &path->second;
  }

 private:
  // The paths of `node`'s output columns: a column one of its inputs outputs passes through it --
  // that input's index, then its path there -- and any other is the node's own. None for a node
  // with an input missing, or with one missing anywhere below it: a malformed plan, which the
  // physical planner rejects after this pass, and whose output a walk could not even list. A read
  // through such a node has no path.
  void Trace(const LogicalNode& node) {
    const std::vector<LogicalNodePtr> inputs = InputsOf(node);
    for (const LogicalNodePtr& input : inputs) {
      if (input == nullptr || !paths_.contains(input.get())) {
        return;
      }
    }
    std::unordered_map<std::uint32_t, std::string>& own = paths_[&node];
    for (const ColumnId id : OutputIds(node)) {
      std::string path;
      for (std::size_t k = 0; k < inputs.size(); ++k) {
        if (const std::string* below = Within(inputs[k].get(), id); below != nullptr) {
          path = std::format("/{}{}", k, *below);
          break;
        }
      }
      own.emplace(static_cast<std::uint32_t>(id), std::move(path));
    }
  }

  int Intern(const std::string& origin) {
    const auto [it, added] = interned_.try_emplace(origin, static_cast<int>(interned_.size()));
    return it->second;
  }
  void Set(ColumnId id, const std::string& origin) {
    if (id != kNoColumnId) {
      of_[static_cast<std::uint32_t>(id)] = Intern(origin);
    }
  }

  // One overload per node type, so a new node type fails to compile. Only the nodes that *mint*
  // columns define anything: a Filter, a Sort, a Limit and a Join pass their inputs' columns
  // through, and ids survive a change of position (logical_plan.h). `at` is the node itself, from
  // which the paths of what it reads start.
  void Define(const ScanNode& node, const LogicalNode& /*at*/) {
    for (std::size_t i = 0; i < node.ids.size() && i < node.fields.size(); ++i) {
      Set(node.ids[i], std::format("{}#{}", node.table_name, node.fields[i]));
    }
  }
  void Define(const WindowNode& node, const LogicalNode& at) {
    has_window_ = true;
    for (const WindowCall& call : node.calls) {
      Set(call.id, WindowKey(call, *this, at));
    }
  }
  void Define(const ComputeNode& node, const LogicalNode& at);
  void Define(const ProjectNode& node, const LogicalNode& at) {
    for (std::size_t i = 0; i < node.ids.size(); ++i) {
      const std::optional<Constant>* constant =
          i < node.constants.size() ? &node.constants[i] : nullptr;
      if (constant != nullptr && constant->has_value()) {
        Set(node.ids[i], std::format("k{}", ConstantKey(**constant)));
      } else if (i < node.columns.size()) {
        Set(node.ids[i], std::format("={}", Key(node.columns[i], at)));
      }
    }
  }
  void Define(const AggregateNode& node, const LogicalNode& at) {
    for (const AggregateCall& call : node.aggregates) {
      Set(call.id, CallOrigin(call, at));
    }
  }
  void Define(const GroupAggregateNode& node, const LogicalNode& at) {
    for (std::size_t i = 0; i < node.key_ids.size() && i < node.keys.size(); ++i) {
      Set(node.key_ids[i], std::format("key({})", Key(node.keys[i], at)));
    }
    for (const AggregateCall& call : node.aggregates) {
      Set(call.id, CallOrigin(call, at));
    }
  }
  void Define(const GroupingSetsNode& node, const LogicalNode& at) {
    for (std::size_t i = 0; i < node.key_ids.size() && i < node.keys.size(); ++i) {
      Set(node.key_ids[i], std::format("gkey({})", Key(node.keys[i], at)));
    }
    for (const AggregateCall& call : node.aggregates) {
      Set(call.id, std::format("g{}", CallOrigin(call, at)));
    }
    // A GROUPING column by its arguments' keys and the sets: what decides its values.
    std::string sets;
    for (const std::vector<std::size_t>& set : node.sets) {
      for (const std::size_t k : set) {
        sets += k < node.keys.size() ? Key(node.keys[k], at) : std::string("-");
        sets += ',';
      }
      sets += ';';
    }
    for (const GroupingCall& call : node.grouping) {
      std::string origin = "grouping(";
      for (const std::size_t k : call.args) {
        origin += k < node.keys.size() ? Key(node.keys[k], at) : std::string("-");
        origin += ',';
      }
      Set(call.id, std::format("{}|{})", origin, sets));
    }
  }
  void Define(const RowCountNode& node, const LogicalNode& /*at*/) {
    Set(node.id, std::format("rowcount({})", node.table_name));
  }
  void Define(const DependentJoinNode& node, const LogicalNode& /*at*/) { Set(node.mark, "mark"); }
  // A union's column comes from the columns it reads at its position, one per input, in order, each
  // by its path through its own input.
  void Define(const UnionAllNode& node, const LogicalNode& at) {
    for (std::size_t i = 0; i < node.ids.size(); ++i) {
      std::string origin = "u(";
      for (const std::vector<BoundColumn>& input : node.columns) {
        origin += i < input.size() ? Key(input[i], at) : std::string("-");
        origin += ',';
      }
      Set(node.ids[i], origin + ')');
    }
  }
  // A set operation's column likewise, under a mark of its own: no union's column is one of it.
  void Define(const SetOperationNode& node, const LogicalNode& at) {
    for (std::size_t i = 0; i < node.ids.size(); ++i) {
      std::string origin = "s(";
      for (const std::vector<BoundColumn>& input : node.columns) {
        origin += i < input.size() ? Key(input[i], at) : std::string("-");
        origin += ',';
      }
      Set(node.ids[i], origin + ')');
    }
  }
  void Define(const FilterNode& /*node*/, const LogicalNode& /*at*/) {}
  void Define(const SortNode& /*node*/, const LogicalNode& /*at*/) {}
  void Define(const LimitNode& /*node*/, const LogicalNode& /*at*/) {}
  void Define(const JoinNode& node, const LogicalNode& at);

  // A call's origin: what it computes over which argument. COUNT(*) has none, so every COUNT(*) of
  // the plan has one origin whatever it counts -- and a read of one is told from a read of another
  // by its path, as two sides' columns of one table are.
  [[nodiscard]] std::string CallOrigin(const AggregateCall& call, const LogicalNode& at) const {
    return std::format("agg({},{},{})", static_cast<int>(call.kind), Key(call.arg, at),
                       ToString(call.type));
  }

  std::unordered_map<std::uint32_t, int> of_;
  std::unordered_map<std::string, int> interned_;
  // Per node, the path of each column it outputs (Trace).
  std::unordered_map<const LogicalNode*, std::unordered_map<std::uint32_t, std::string>> paths_;
  bool has_window_ = false;
};

std::string WindowKey(const WindowCall& call, const Origins& origins, const LogicalNode& at) {
  std::string key = std::format(
      "window({},{},{},{},{})", std::to_underlying(call.kind), std::to_underlying(call.aggregate),
      call.frame ? static_cast<int>(*call.frame) : -1, call.frame_omitted, ToString(call.type));
  for (const auto& arg : call.arguments) {
    key += std::format("a{};", origins.Key(arg, at));
  }
  for (const auto& part : call.partition_by) {
    key += std::format("p{};", origins.Key(part, at));
  }
  for (const auto& order : call.order_by) {
    key += std::format("o{},{},{};", origins.Key(order.column, at), order.descending,
                       order.nulls_first);
  }
  return key;
}

bool NarrowSummand(LogicalType type) {
  return (IsInteger(type) && type != LogicalType::kHugeInt) ||
         (type == LogicalType::kDecimal && type.width() <= LogicalType::kMaxNarrowDecimalWidth);
}

bool SumOfNarrowValues(const LogicalNode& node, ColumnId id) {
  if (const auto* group = std::get_if<GroupAggregateNode>(&node)) {
    const auto at = std::ranges::find(group->aggregates, id, &AggregateCall::id);
    return at != group->aggregates.end() && at->kind == AggKind::kSum && at->arg &&
           NarrowSummand(at->arg->type);
  }
  if (const auto* project = std::get_if<ProjectNode>(&node)) {
    const auto at = std::ranges::find(project->ids, id);
    if (at == project->ids.end()) {
      return false;
    }
    const auto i = Narrow<std::size_t>(at - project->ids.begin());
    return i < project->columns.size() &&
           (i >= project->constants.size() || !project->constants[i]) &&
           SumOfNarrowValues(*project->input, project->columns[i].id);
  }
  if (const auto* compute = std::get_if<ComputeNode>(&node)) {
    return SumOfNarrowValues(*compute->input, id);
  }
  return false;
}

bool ShareableWindow(const WindowNode& window, std::size_t index, const LogicalNodePtr& node,
                     PlannerTrace* trace) {
  const auto& call = window.calls[index];
  const auto decide = [&](bool eligible, std::string_view reason) {
    if (trace != nullptr && trace->WantsDecision("window_eligibility")) {
      trace->Decision(
          "sharing", "window_eligibility",
          eligible ? TraceOutcome::kApplied : TraceOutcome::kRejected, reason,
          {{"node_id", trace->NodeId(node)},
           {"input_node_id", trace->NodeId(window.input)},
           {"call", index},
           {"kind", std::to_underlying(call.kind)},
           {"aggregate",
            call.kind == WindowCall::Kind::kAggregate ? static_cast<int>(call.aggregate) : -1},
           {"frame", call.frame ? static_cast<int>(*call.frame) : -1},
           {"frame_omitted", call.frame_omitted},
           {"arguments", call.arguments.size()},
           {"partition_keys", call.partition_by.size()},
           {"order_keys", call.order_by.size()}});
    }
    return eligible;
  };
  if (call.kind == WindowCall::Kind::kRank) {
    const bool eligible = call.frame_omitted && !call.frame;
    return decide(eligible, eligible ? "rank" : "rank_frame");
  }
  // Whole partitions do not depend on peer order. Reject accumulations that could round
  // or overflow in one traversal order only.
  if (!call.frame_omitted || call.frame != WindowCall::Frame::kWholePartition) {
    return decide(false, "requires_implicit_partition");
  }
  if (!call.order_by.empty()) {
    return decide(false, "ordered_partition");
  }
  switch (call.aggregate) {
    case AggKind::kCountStar:
    case AggKind::kCount:
      return decide(true, "count");
    case AggKind::kMin:
    case AggKind::kMax:
      if (call.arguments.size() != 1) {
        return decide(false, "argument_count");
      }
      if (call.arguments.front().type == LogicalType::kDouble) {
        return decide(false, "floating_extremum");
      }
      return call.type == LogicalType::kVarchar ? decide(false, "string_extremum")
                                                : decide(true, "extremum");
    case AggKind::kSum:
    case AggKind::kAvg: {
      if (call.arguments.size() != 1) {
        return decide(false, "argument_count");
      }
      const auto& arg = call.arguments.front();
      if (NarrowSummand(arg.type)) {
        return decide(true, "narrow_summand");
      }
      // Disjoint grouped sums of narrow values still contribute each original value
      // once, even though the intermediate SUM result is a wide type.
      return SumOfNarrowValues(*window.input, arg.id) ? decide(true, "grouped_narrow_sum")
                                                      : decide(false, "unsafe_accumulation");
    }
    default:
      return decide(false, "unsupported_aggregate");
  }
}

// A constant as a key: **its type and its text**, never the text alone. ToString is a display
// format, which renders 1 the same whatever integer type it has and says nothing about a DECIMAL's
// precision -- and a constant's type is part of what it means. On a DECIMAL column a predicate's
// constant is the column's type or DOUBLE, and those two compare differently (ADR 0021 rule 11); a
// Project's constant decides its output column's type outright. Keying on the text alone would let
// two sub-plans that compute different values be grouped, which is the one mistake this pass must
// not make -- and it would be the same error as hanging identity on a display format, which the
// column keys above deliberately avoid.
std::string ConstantKey(const Constant& constant) {
  return std::format("{}:{}", ToString(constant.type), ToString(constant));
}

// `p`, read by `at`, as a key. With `local`, its columns are the operand-local ones of a
// PredicateExpr (index 0 and 1 into the operands) rather than columns of a node's input, so they
// are keyed by position.
std::string PredicateKey(const Predicate& p, const Origins& origins, bool local,
                         const LogicalNode& at, bool include_layout = false) {
  const auto column = [&](const std::optional<BoundColumn>& c) {
    if (!c.has_value()) {
      return std::string("-");
    }
    if (local) {
      return include_layout ? std::format("@{}:{}", c->index, ToString(c->type))
                            : std::format("@{}", c->index);
    }
    return origins.Key(*c, at, include_layout);
  };
  std::string key = std::format("P{},{},{},{},{}", static_cast<int>(p.kind), column(p.column),
                                column(p.other), static_cast<int>(p.op), ConstantKey(p.constant));
  for (const Constant& value : p.values) {
    key += ',';
    key += ConstantKey(value);
  }
  return key;
}

// An expression that `at` computes, as a key: its structure and type with every column reference by
// origin and path, and without its display name (which SameExpr ignores too, for the same reason).
std::string ExprKey(const ExprPtr& expr, const Origins& origins, const LogicalNode& at,
                    bool include_layout = false) {
  if (expr == nullptr) {
    return "_";
  }
  const auto child = [&](const ExprPtr& input) {
    return ExprKey(input, origins, at, include_layout);
  };
  const auto args = [&child](const std::vector<ExprPtr>& list) {
    std::string out;
    for (const ExprPtr& arg : list) {
      out += child(arg);
      out += ',';
    }
    return out;
  };
  const std::string node = std::visit(
      [&](const auto& e) -> std::string {
        using T = std::decay_t<decltype(e)>;
        if constexpr (std::is_same_v<T, ColumnExpr>) {
          if (e.id == kNoColumnId) {
            return std::format("@{}", e.index);
          }
          const auto path = origins.PathOf(e.id, at);
          return include_layout ? std::format("c{}{}@{}", origins.Of(e.id), path, e.index)
                                : std::format("c{}{}", origins.Of(e.id), path);
        } else if constexpr (std::is_same_v<T, ConstantExpr>) {
          return std::format("k{}", ConstantKey(e.value));
        } else if constexpr (std::is_same_v<T, ArithExpr>) {
          return std::format("A{}({},{})", static_cast<int>(e.op), child(e.left), child(e.right));
        } else if constexpr (std::is_same_v<T, NegateExpr>) {
          return std::format("N({})", child(e.operand));
        } else if constexpr (std::is_same_v<T, FunctionExpr>) {
          return std::format("F{}({})", static_cast<int>(e.function), args(e.args));
        } else if constexpr (std::is_same_v<T, PredicateExpr>) {
          return std::format("E{}({})",
                             PredicateKey(e.predicate, origins, /*local=*/true, at, include_layout),
                             args(e.operands));
        } else if constexpr (std::is_same_v<T, BoolExpr>) {
          return std::format("B{}({})", static_cast<int>(e.op), args(e.args));
        } else if constexpr (std::is_same_v<T, CaseExpr>) {
          return std::format("W({}|{}|{})", args(e.whens), args(e.thens), child(e.otherwise));
        } else if constexpr (std::is_same_v<T, CastExpr>) {
          return std::format("X({})", child(e.operand));
        } else {
          static_assert(false, "an expression type without a key");
        }
      },
      expr->node);
  return std::format("{}:{}", node, ToString(expr->type));
}

void Origins::Define(const ComputeNode& node, const LogicalNode& at) {
  for (std::size_t i = 0; i < node.ids.size() && i < node.exprs.size(); ++i) {
    Set(node.ids[i], std::format("e{}", ExprKey(node.exprs[i], *this, at)));
  }
}

// A join passes its inputs' columns through; a mark join also mints its mark, which depends on its
// kind (a null-aware mark is three-valued, the other two-valued), its probe keys and its set's keys
// (ADR 0041's decision 13), and a mark's residuals (its SQ8), so that two marks of one subtree over
// other kinds, keys or conditions stay apart. Their subtrees' keys tell them apart already; this
// keeps the mark's own origin from resting on that.
void Origins::Define(const JoinNode& node, const LogicalNode& at) {
  std::string origin = std::format("mark({},", static_cast<int>(node.kind));
  for (const JoinKey& key : node.keys) {
    origin += Key(key.left, at) + (key.null_equal ? "<=>" : "=") + Key(key.right, at) + ',';
  }
  origin += ';';
  for (const ExprPtr& expr : node.residual) {
    origin += ExprKey(expr, *this, at);
    origin += ';';
  }
  Set(node.mark, origin + ')');
}

// One node's own content as a key, or none when a sub-plan holding it is not shareable.
//
// A Scan's fields are deliberately absent: selecting fields does not change which rows a scan
// returns, so two scans of one table differing only there compute the same rows and the shared
// sub-plan reads the union. A Join's build side and estimate are absent too -- both are choices
// about *how* to run it, and neither changes the rows or their order.
std::optional<std::string> NodeKey(const LogicalNodePtr& source, const Origins& origins,
                                   const Predicate* partition, PlannerTrace* trace) {
  const auto& node = *source;
  // This verdict concerns this operator alone. The key contains private data, so report
  // only which properties participate. SubtreeKey checks its ordered inputs separately.
  const auto record = [&](TraceOutcome outcome, std::string_view reason, std::size_t terms = 0) {
    if (trace != nullptr && trace->WantsDecision("equivalence")) {
      trace->Decision("sharing", "equivalence", outcome, reason,
                      {{"node_id", trace->NodeId(source)},
                       {"operator", node.index()},
                       {"partition", partition != nullptr},
                       {"terms", terms}});
    }
  };
  return std::visit(
      [&](const auto& n) -> std::optional<std::string> {
        using T = std::decay_t<decltype(n)>;
        if constexpr (std::is_same_v<T, ScanNode>) {
          if (n.table == nullptr) {
            record(TraceOutcome::kRejected, "missing_table");
            return std::nullopt;  // sharing a valid member must not mask a malformed scan
          }
          if (partition == nullptr) {
            record(TraceOutcome::kApplied, "scan_rows");
            return std::format("scan({})", n.table_name);
          }
          // The combined producer must decode every field an individual reader would visit.
          record(TraceOutcome::kApplied, "scan_layout", n.fields.size());
          std::string key =
              std::format("scan({},{},", n.table_name, static_cast<const void*>(n.table.get()));
          for (const int field : n.fields) {
            key += std::format("{},", field);
          }
          return key + ')';
        } else if constexpr (std::is_same_v<T, FilterNode>) {
          record(TraceOutcome::kApplied, "predicate_origins", n.predicates.size());
          std::string key = "filter(";
          for (const Predicate& p : n.predicates) {
            key += &p == partition
                       ? std::format("partition({})", origins.Key(p.column, node, true))
                       : PredicateKey(p, origins, /*local=*/false, node, partition != nullptr);
            key += ';';
          }
          return key + ')';
        } else if constexpr (std::is_same_v<T, ComputeNode>) {
          record(TraceOutcome::kApplied, "expression_origins", n.exprs.size());
          std::string key = "compute(";
          for (const ExprPtr& expr : n.exprs) {
            key += ExprKey(expr, origins, node, partition != nullptr);
            key += ';';
          }
          return key + ')';
        } else if constexpr (std::is_same_v<T, ProjectNode>) {
          record(TraceOutcome::kApplied, "projection_origins", n.columns.size());
          std::string key = "project(";
          for (std::size_t i = 0; i < n.columns.size(); ++i) {
            if (i < n.constants.size() && n.constants[i].has_value()) {
              key += std::format("k{};", ConstantKey(*n.constants[i]));
            } else {
              key += std::format("{};", origins.Key(n.columns[i], node));
            }
          }
          return key + ')';
        } else if constexpr (std::is_same_v<T, AggregateNode>) {
          record(TraceOutcome::kApplied, "aggregate_origins", n.aggregates.size());
          std::string key = "aggregate(";
          for (const AggregateCall& call : n.aggregates) {
            key +=
                std::format("{},{},{};", static_cast<int>(call.kind),
                            origins.Key(call.arg, node, partition != nullptr), ToString(call.type));
          }
          return key + ')';
        } else if constexpr (std::is_same_v<T, GroupAggregateNode>) {
          record(TraceOutcome::kApplied, "group_origins", n.keys.size() + n.aggregates.size());
          std::string key = "group(";
          for (const BoundColumn& k : n.keys) {
            key += origins.Key(k, node, partition != nullptr);
            key += ',';
          }
          key += ';';
          for (const AggregateCall& call : n.aggregates) {
            key +=
                std::format("{},{},{};", static_cast<int>(call.kind),
                            origins.Key(call.arg, node, partition != nullptr), ToString(call.type));
          }
          return key + ')';
        } else if constexpr (std::is_same_v<T, WindowNode>) {
          if (partition != nullptr || n.input == nullptr) {
            record(TraceOutcome::kRejected,
                   partition != nullptr ? "partition_window" : "missing_window_input");
            return std::nullopt;
          }
          for (std::size_t i = 0; i < n.calls.size(); ++i) {
            if (!ShareableWindow(n, i, source, trace)) {
              record(TraceOutcome::kRejected, "ineligible_window", n.calls.size());
              return std::nullopt;
            }
          }
          record(TraceOutcome::kApplied, "window_origins", n.calls.size());
          std::string key = "windows(";
          for (const WindowCall& call : n.calls) {
            key += WindowKey(call, origins, node);
            key += '|';
          }
          return key + ')';
        } else if constexpr (std::is_same_v<T, JoinNode>) {
          record(TraceOutcome::kApplied, "join_origins", n.keys.size() + n.residual.size());
          std::string key = std::format("join({},", static_cast<int>(n.kind));
          if (partition != nullptr) {
            key += std::format("build{},", static_cast<int>(n.build));
          }
          for (const JoinKey& k : n.keys) {
            key += std::format("{}{}{},", origins.Key(k.left, node, partition != nullptr),
                               k.null_equal ? "<=>" : "=",
                               origins.Key(k.right, node, partition != nullptr));
          }
          key += ';';
          for (const ExprPtr& expr : n.residual) {
            key += ExprKey(expr, origins, node, partition != nullptr);
            key += ';';
          }
          return key + ')';
        } else if constexpr (std::is_same_v<T, UnionAllNode> ||
                             std::is_same_v<T, SetOperationNode>) {
          // A shared producer may remap a filter through every branch. Leave malformed maps
          // to the physical planner, which reports the missing list or incorrect width.
          if (n.columns.size() != n.inputs.size() ||
              std::ranges::any_of(n.columns,
                                  [&](const auto& cols) { return cols.size() != n.ids.size(); })) {
            record(TraceOutcome::kRejected, "invalid_column_map");
            return std::nullopt;
          }
          // SubtreeKey appends the inputs in order. A distinct set operation also needs its
          // formula.
          std::string key;
          if constexpr (std::is_same_v<T, SetOperationNode>) {
            record(TraceOutcome::kApplied, "set_formula", n.formula.size());
            key = "setop(";
            for (const SetTerm& term : n.formula) {
              key += std::format("{}:{}:{},", std::to_underlying(term.kind), term.input,
                                 term.operands);
            }
            key += ';';
          } else {
            record(TraceOutcome::kApplied, "union_columns", n.ids.size());
            key = "union(";
          }
          for (const std::vector<BoundColumn>& input : n.columns) {
            for (const BoundColumn& column : input) {
              key += origins.Key(column, node);
              key += ',';
            }
            key += ';';
          }
          return key + ')';
        } else {
          // Not shareable, so no sub-plan holding one is a candidate (shared_sub_plans.h).
          if constexpr (std::is_same_v<T, SortNode>) {
            record(TraceOutcome::kRejected, "ordered_output");
          } else if constexpr (std::is_same_v<T, LimitNode>) {
            record(TraceOutcome::kRejected, "limited_output");
          } else if constexpr (std::is_same_v<T, RowCountNode>) {
            record(TraceOutcome::kRejected, "metadata_count");
          } else if constexpr (std::is_same_v<T, DependentJoinNode>) {
            record(TraceOutcome::kRejected, "dependent_join");
          } else if constexpr (std::is_same_v<T, GroupingSetsNode>) {
            record(TraceOutcome::kRejected, "grouping_sets");
          } else {
            static_assert(false, "a node type without a key");
          }
          return std::nullopt;
        }
      },
      node);
}

// The key of a whole sub-tree, memoised by node pointer: two references to one CTE are distinct
// pointers, so the memo never conflates them.
using KeyMemo = std::unordered_map<const LogicalNode*, std::optional<std::string>>;

void ExcludeWindows(const LogicalNodePtr& node, KeyMemo& memo, PlannerTrace* trace) {
  if (node == nullptr) {
    return;
  }
  const bool excluded = std::holds_alternative<WindowNode>(*node) &&
                        memo.try_emplace(node.get(), std::nullopt).second;
  if (excluded && trace != nullptr && trace->WantsDecision("window_eligibility")) {
    trace->Decision("sharing", "window_eligibility", TraceOutcome::kSkipped, "windows_disabled",
                    {{"node_id", trace->NodeId(node)}});
  }
  for (const auto& input : InputsOf(*node)) {
    ExcludeWindows(input, memo, trace);
  }
}

bool ContainsWindow(const LogicalNode& node) {
  return std::holds_alternative<WindowNode>(node) ||
         std::ranges::any_of(InputsOf(node), [](const auto& input) {
           return input != nullptr && ContainsWindow(*input);
         });
}

const std::optional<std::string>& SubtreeKey(const LogicalNodePtr& node, const Origins& origins,
                                             KeyMemo& memo, const Predicate* partition = nullptr,
                                             PlannerTrace* trace = nullptr) {
  if (node == nullptr) {
    // Keyed by nullptr rather than returning a reference to a static: a missing input is not
    // shareable, which is what an empty key says.
    return memo.try_emplace(nullptr, std::nullopt).first->second;
  }
  const auto found = memo.find(node.get());
  if (found != memo.end()) {
    return found->second;
  }
  std::optional<std::string> key = NodeKey(node, origins, partition, trace);
  if (key.has_value()) {
    for (const LogicalNodePtr& input : InputsOf(*node)) {
      const std::optional<std::string>& child = SubtreeKey(input, origins, memo, partition, trace);
      if (!child.has_value()) {
        if (trace != nullptr && trace->WantsDecision("equivalence")) {
          trace->Decision(
              "sharing", "equivalence", TraceOutcome::kRejected,
              input == nullptr ? "missing_input" : "ineligible_input",
              {{"node_id", trace->NodeId(node)}, {"input_node_id", trace->NodeId(input)}});
        }
        key.reset();
        break;
      }
      *key += '[';
      *key += *child;
      *key += ']';
    }
  }
  return memo.emplace(node.get(), std::move(key)).first->second;
}

// The fields the one shared sub-plan would read: per scan, the union over `members`. Their keys are
// equal, so their shapes are, and a lockstep walk meets the same scan in each.
int64_t FieldUnion(const std::vector<LogicalNodePtr>& members) {
  if (members.empty() || members.front() == nullptr) {
    return 0;
  }
  if (const auto* scan = std::get_if<ScanNode>(members.front().get()); scan != nullptr) {
    std::set<int> fields;
    for (const LogicalNodePtr& member : members) {
      if (const auto* other = std::get_if<ScanNode>(member.get()); other != nullptr) {
        fields.insert(other->fields.begin(), other->fields.end());
      }
    }
    return static_cast<int64_t>(fields.size());
  }
  int64_t total = 0;
  const std::vector<LogicalNodePtr> inputs = InputsOf(*members.front());
  for (std::size_t i = 0; i < inputs.size(); ++i) {
    std::vector<LogicalNodePtr> nth;
    nth.reserve(members.size());
    for (const LogicalNodePtr& member : members) {
      const std::vector<LogicalNodePtr> theirs = InputsOf(*member);
      if (i < theirs.size()) {
        nth.push_back(theirs[i]);
      }
    }
    total += FieldUnion(nth);
  }
  return total;
}

// ADR 0030: minimum input work to avoid to justify materializing a shared result.
constexpr int64_t kMinSharedRows = 10'000'000;
// Fixed-width IN evaluates one comparison per value. The scan selectivity heuristic expects
// ten equality values to cover the domain; avoid adding that work below a group.
constexpr std::size_t kMaxSharedFilterValues = 9;

std::optional<int64_t> InputRows(const LogicalNode& node) {
  if (const auto* scan = std::get_if<ScanNode>(&node)) {
    return scan->table == nullptr ? std::nullopt : scan->table->exact_row_count();
  }
  int64_t rows = 0;
  for (const LogicalNodePtr& input : InputsOf(node)) {
    const auto child = input == nullptr ? std::nullopt : InputRows(*input);
    if (!child.has_value()) {
      return std::nullopt;
    }
    rows += std::clamp(*child, int64_t{0}, std::numeric_limits<int64_t>::max() - rows);
  }
  return rows;
}

int64_t FixedBytes(LogicalType type) {
  const int64_t bits = ToArrow(type)->bit_width();
  return bits > 0 ? (bits + 7) / 8 : 0;  // VARCHAR reports no fixed width.
}

struct AggregateSize {
  const GroupAggregateNode* grouped = nullptr;  // a global aggregate has one output row
  int64_t fixed_row_bytes = 0;
  bool window = false;
};

// Only aggregate results qualify here. Account for row-preserving projects, computes and windows.
std::optional<AggregateSize> SharedAggregateSize(const LogicalNodePtr& node) {
  if (const auto* project = std::get_if<ProjectNode>(node.get())) {
    auto size = SharedAggregateSize(project->input);
    if (size.has_value()) {
      size->fixed_row_bytes = 0;
      for (std::size_t i = 0; i < project->columns.size(); ++i) {
        LogicalType type = project->columns[i].type;
        if (i < project->constants.size()) {
          if (const auto& constant = project->constants[i]; constant.has_value()) {
            type = constant->type;
          }
        }
        size->fixed_row_bytes += FixedBytes(type);
      }
    }
    return size;
  }
  if (const auto* compute = std::get_if<ComputeNode>(node.get())) {
    auto size = SharedAggregateSize(compute->input);
    if (size.has_value()) {
      for (const ExprPtr& expr : compute->exprs) {
        size->fixed_row_bytes += FixedBytes(expr->type);
      }
    }
    return size;
  }
  if (const auto* window = std::get_if<WindowNode>(node.get())) {
    auto size = SharedAggregateSize(window->input);
    if (size.has_value()) {
      for (const auto& call : window->calls) {
        size->fixed_row_bytes += FixedBytes(call.type);
      }
      if (std::ranges::any_of(window->calls, [](const auto& call) {
            return call.kind == WindowCall::Kind::kRank && !call.order_by.empty();
          })) {
        // A shared ordered rank can retain a permutation, its inverse and partition starts.
        size->fixed_row_bytes +=
            Narrow<int64_t>((2 * sizeof(std::uint32_t)) + sizeof(std::uint8_t));
      }
      size->window = true;
    }
    return size;
  }
  AggregateSize size;
  const std::vector<AggregateCall>* calls = nullptr;
  if (const auto* group = std::get_if<GroupAggregateNode>(node.get())) {
    size.grouped = group;
    for (const BoundColumn& key : group->keys) {
      size.fixed_row_bytes += FixedBytes(key.type);
    }
    calls = &group->aggregates;
  } else if (const auto* global = std::get_if<AggregateNode>(node.get())) {
    calls = &global->aggregates;
  } else {
    return std::nullopt;
  }
  for (const AggregateCall& call : *calls) {
    size.fixed_row_bytes += FixedBytes(call.type);
  }
  return size;
}

// Every tuple from this scan belongs to a row in one part. Bound it by the table rows,
// the product of the table-wide domains, or the per-part product times the number of
// parts. The latter counts the parts once even when several keys come from the same scan.
int64_t AfterScan(const ScanNode& scan, std::span<const ScanKeyDomain> sources, int64_t limit) {
  const auto divide = [](int64_t value, std::optional<int64_t> bound) -> int64_t {
    return bound.has_value() ? value / std::max<int64_t>(*bound, 1) : 0;
  };
  int64_t by_table = limit;
  int64_t by_part = divide(limit, scan.table->num_parts());
  for (const auto& source : sources) {
    if (source.scan == &scan) {
      by_table = divide(by_table, source.max_values);
      by_part = divide(
          by_part, source.max_part_values.has_value() ? source.max_part_values : source.max_values);
    }
  }
  return std::max({by_table, by_part, divide(limit, scan.table->exact_row_count())});
}

// A filter on one scan can bound several of that scan's grouping keys together. Keys from
// other scans need a table-wide bound. Compare by division so a product cannot overflow.
struct GroupSizeLimit {
  std::span<const ColumnId> keys;
  std::span<const ScanKeyDomain> sources;
  int64_t max_groups;
  int& remaining;
  PlannerTrace* trace;

  bool Fits(const FilterNode& filter, const ScanNode* scan) const {
    std::array<PredicateDomainKey, kMaxPredicateDomainKeys> local;
    std::size_t count = 0;
    int64_t limit = max_groups;
    for (std::size_t i = 0; i < keys.size(); ++i) {
      if (sources[i].scan == scan) {
        local[count++] = {.id = keys[i], .max_values = sources[i].max_values};
      } else if (sources[i].scan == nullptr) {
        return false;
      } else if (!std::ranges::contains(sources.first(i), sources[i].scan, &ScanKeyDomain::scan)) {
        limit = AfterScan(*sources[i].scan, sources, limit);
      }
    }
    const auto bound = PredicateTupleBound(filter, std::span(local).first(count), remaining, trace);
    return bound.has_value() && *bound <= limit;
  }
};

struct FilteredScan {
  const ScanNode* scan = nullptr;  // set only for a branch over a single scan
  bool eligible = false;
  bool fits = false;
};

FilteredScan CheckFilteredGroups(const LogicalNode& node, const GroupSizeLimit& limit) {
  if (limit.remaining == 0) {
    return {};
  }
  --limit.remaining;
  if (const auto* scan = std::get_if<ScanNode>(&node)) {
    return {.scan = scan, .eligible = true};
  }
  if (const auto* filter = std::get_if<FilterNode>(&node)) {
    auto child = CheckFilteredGroups(*filter->input, limit);
    if (child.scan != nullptr && !child.fits) {
      child.fits = limit.Fits(*filter, child.scan);
    }
    return child;
  }
  if (const auto* compute = std::get_if<ComputeNode>(&node)) {
    return CheckFilteredGroups(*compute->input, limit);
  }
  if (const auto* project = std::get_if<ProjectNode>(&node)) {
    return CheckFilteredGroups(*project->input, limit);
  }
  // An inner join can repeat a filtered tuple but cannot introduce a new one. A null-extending
  // join can introduce grouping values absent from the filtered branch.
  if (const auto* join = std::get_if<JoinNode>(&node);
      join != nullptr && join->kind == JoinKind::kInner) {
    const auto left = CheckFilteredGroups(*join->left, limit);
    if (left.eligible) {
      const auto right = CheckFilteredGroups(*join->right, limit);
      return {.eligible = right.eligible, .fits = right.eligible && (left.fits || right.fits)};
    }
  }
  return {};
}

// An inner equijoin can only emit build rows in the probe's key range. If the build key is
// unique, the overlap bounds the domain of any grouping column from the build scan.
bool FitsWithUniqueBuild(const LogicalNode& input, std::span<const ScanKeyDomain> sources,
                         int64_t limit) {
  const LogicalNode* node = &input;
  while (const auto* compute = std::get_if<ComputeNode>(node)) {
    node = compute->input.get();
  }
  const auto* join = std::get_if<JoinNode>(node);
  if (join == nullptr || join->kind != JoinKind::kInner || join->keys.size() != 1 ||
      !join->residual.empty() || join->keys.front().null_equal ||
      join->keys.front().left.type != LogicalType::kBigInt || sources.size() != 2) {
    return false;
  }
  const auto* probe = std::get_if<ScanNode>(join->left.get());
  const auto* build = std::get_if<ScanNode>(join->right.get());
  if (probe == nullptr || build == nullptr) {
    return false;
  }
  const BoundColumn* probe_key = &join->keys.front().left;
  const BoundColumn* build_key = &join->keys.front().right;
  if (join->build == BuildSide::kLeft) {
    std::swap(probe, build);
    std::swap(probe_key, build_key);
  }
  const std::size_t probe_index = sources.front().scan == probe ? 0 : 1;
  const auto& probe_source = sources[probe_index];
  if (probe_source.scan != probe || sources[1 - probe_index].scan != build ||
      !probe_source.max_values.has_value()) {
    return false;
  }
  const auto range = [](const ScanNode& scan, const BoundColumn& key) -> ColumnRange {
    return ColumnRangeOf(*scan.table, scan.fields[Narrow<std::size_t>(key.index)]);
  };
  const auto probe_range = range(*probe, *probe_key);
  const auto build_range = range(*build, *build_key);
  // ColumnRangeOf either supplies paired extrema or has no non-NULL range.
  if (!probe_range.min || !build_range.min) {
    return false;
  }
  const Int128 low = std::max(*probe_range.min, *build_range.min);
  constexpr int64_t kLargestKey = std::numeric_limits<int64_t>::max();
  const Int128 high =
      std::min(probe_range.max.value_or(kLargestKey), build_range.max.value_or(kLargestKey));
  // Both bounds are BIGINT, so the inclusive span fits in Int128.
  const Int128 overlap = std::max(Int128{0}, high - low + 1);
  return overlap <= limit / std::max<int64_t>(*probe_source.max_values, 1);
}

bool FitsSharedResult(const LogicalNodePtr& producer, const AggregateSize& size, int64_t columns,
                      int& remaining, bool* require_unique_build, PlannerTrace* trace) {
  const auto decide = [&](bool fits, std::string_view reason, std::optional<int64_t> groups = {},
                          int64_t limit = -1, int64_t refined_limit = -1) {
    if (trace != nullptr && trace->WantsDecision("bounds")) {
      trace->Decision("sharing", "bounds", fits ? TraceOutcome::kApplied : TraceOutcome::kRejected,
                      reason,
                      {{"node_id", trace->NodeId(producer)},
                       {"row_bytes", size.fixed_row_bytes},
                       {"columns", columns},
                       {"max_bytes", kMaxSharedResultBytes},
                       {"estimated_groups", groups.value_or(-1)},
                       {"max_groups", limit},
                       {"refined_max_groups", refined_limit},
                       {"remaining", remaining},
                       {"allow_unique_build", require_unique_build != nullptr}});
    }
    return fits;
  };
  if (size.grouped == nullptr) {
    return decide(size.fixed_row_bytes <= kMaxSharedResultBytes, "global_aggregate", 1);
  }
  if (size.fixed_row_bytes == 0) {
    return decide(true, "no_fixed_bytes");
  }
  const auto& group = *size.grouped;
  std::vector<ColumnId> keys;
  keys.reserve(group.keys.size());
  for (const auto& key : group.keys) {
    keys.push_back(key.id);
  }
  const int64_t limit = kMaxSharedResultBytes / size.fixed_row_bytes;
  if (remaining <= 0 || keys.size() > kMaxPredicateDomainKeys) {
    const auto groups = DistinctValues(*group.input, keys);
    if (groups.value_or(0) <= limit) {
      return decide(true, groups ? "direct_fit" : "unknown_groups", groups, limit);
    }
    return decide(false, remaining <= 0 ? "budget_exhausted" : "key_limit", groups, limit);
  }
  std::array<ScanKeyDomain, kMaxPredicateDomainKeys> storage;
  auto sources = std::span(storage).first(keys.size());
  const auto estimates = EachDistinctValues(*group.input, keys, sources);
  const auto groups = GroupCountFromDomains(*group.input, estimates);
  if (groups.value_or(0) <= limit) {
    return decide(true, groups ? "direct_fit" : "unknown_groups", groups, limit);
  }
  // Reversing the original refusal must leave room for validity buffers too. Each output
  // batch rounds each column's bitmap up to whole bytes: one byte per row and column
  // covers even a one-row batch, independently of which output columns turn out nullable.
  const int64_t refined_limit = kMaxSharedResultBytes / (size.fixed_row_bytes + columns);
  if (CheckFilteredGroups(*group.input, {.keys = keys,
                                         .sources = sources,
                                         .max_groups = refined_limit,
                                         .remaining = remaining,
                                         .trace = trace})
          .fits) {
    return decide(true, "filtered_groups", groups, limit, refined_limit);
  }
  if (require_unique_build != nullptr &&
      FitsWithUniqueBuild(*group.input, sources, refined_limit)) {
    *require_unique_build = true;
    return decide(true, "unique_build", groups, limit, refined_limit);
  }
  return decide(false, "result_too_large", groups, limit, refined_limit);
}

// The group of `members`, or none when their outputs do not nest -- when no member's output columns
// contain every other's, so that one result could not serve them all. Overlapping-but-not-nested
// outputs are possible in principle (two scans reading {0,1} and {1,2}) and are reported as nothing
// rather than as a group a consumer could not read.
std::optional<SharedSubPlan> GroupOf(std::vector<LogicalNodePtr> members, const Origins& origins,
                                     PlannerTrace* trace = nullptr) {
  const bool explain = trace != nullptr && trace->WantsDecision("group_mapping");
  if (members.size() < 2) {
    if (explain) {
      trace->Decision("sharing", "group_mapping", TraceOutcome::kRejected, "too_few_members",
                      {{"node_id", members.empty() ? 0 : trace->NodeId(members.front())},
                       {"members", members.size()}});
    }
    return std::nullopt;
  }
  // Each member's output columns as origin ordinals and paths inside the member: two columns match
  // when they come from the same place by the same way, which is the only sense in which the
  // members' outputs can be compared -- their ColumnIds are minted per reference and never equal,
  // and an ordinal alone would match a join's two sides' columns of one table to each other.
  std::vector<std::vector<std::string>> outputs;
  outputs.reserve(members.size());
  for (const LogicalNodePtr& member : members) {
    std::vector<std::string> columns;
    for (const ColumnId id : OutputIds(*member)) {
      const int ordinal = origins.Of(id);
      const std::string* path = origins.Within(member.get(), id);
      if (ordinal == Origins::kUnknown || path == nullptr) {
        if (explain) {
          trace->Decision("sharing", "group_mapping", TraceOutcome::kRejected,
                          ordinal == Origins::kUnknown ? "unknown_origin" : "missing_path",
                          {{"node_id", trace->NodeId(member)},
                           {"members", members.size()},
                           {"member", outputs.size()},
                           {"slot", columns.size()}});
        }
        return std::nullopt;  // a column of no known origin matches nothing
      }
      columns.push_back(std::format("{}{}", ordinal, *path));
    }
    outputs.push_back(std::move(columns));
  }
  // The widest is the candidate container; every other output must be found inside it.
  std::size_t widest = 0;
  for (std::size_t i = 1; i < outputs.size(); ++i) {
    if (outputs[i].size() > outputs[widest].size()) {
      widest = i;
    }
  }
  std::vector<std::vector<int>> columns;
  columns.reserve(members.size());
  for (const std::vector<std::string>& output : outputs) {
    std::vector<int> positions;
    positions.reserve(output.size());
    for (const std::string& column : output) {
      const auto at = std::ranges::find(outputs[widest], column);
      if (at == outputs[widest].end()) {
        if (explain) {
          trace->Decision("sharing", "group_mapping", TraceOutcome::kRejected, "missing_output",
                          {{"node_id", trace->NodeId(members[columns.size()])},
                           {"producer_node_id", trace->NodeId(members[widest])},
                           {"member", columns.size()},
                           {"widest", widest},
                           {"slot", positions.size()},
                           {"width", output.size()},
                           {"producer_width", outputs[widest].size()}});
        }
        return std::nullopt;  // not nested, so not one result's to serve
      }
      positions.push_back(static_cast<int>(at - outputs[widest].begin()));
    }
    columns.push_back(std::move(positions));
  }
  const int64_t fields = FieldUnion(members);  // before the move, which empties `members`
  if (explain) {
    const auto producer = trace->NodeId(members[widest]);
    trace->Decision("sharing", "group_mapping", TraceOutcome::kApplied, "widest",
                    {{"node_id", producer},
                     {"widest", widest},
                     {"members", members.size()},
                     {"width", columns[widest].size()},
                     {"fields", fields}});
    for (std::size_t i = 0; i < members.size(); ++i) {
      const auto member = trace->NodeId(members[i]);
      trace->Decision("sharing", "group_mapping", TraceOutcome::kApplied, "member",
                      {{"node_id", member},
                       {"producer_node_id", producer},
                       {"member", i},
                       {"width", columns[i].size()}});
      // The identity map is implicit. Record only slots whose positions change.
      for (std::size_t slot = 0; slot < columns[i].size(); ++slot) {
        if (!std::cmp_equal(slot, columns[i][slot])) {
          trace->Decision("sharing", "group_mapping", TraceOutcome::kApplied, "remapped_slot",
                          {{"node_id", member},
                           {"producer_node_id", producer},
                           {"slot", slot},
                           {"producer_slot", columns[i][slot]}});
        }
      }
    }
  }
  return SharedSubPlan{.members = std::move(members),
                       .widest = widest,
                       .columns = std::move(columns),
                       .fields = fields};
}

}  // namespace

SharedConsumerFilters::SharedConsumerFilters(const LogicalPlan& plan) : root_(plan.root) {
  const auto visit = [&](const auto& self, const LogicalNodePtr& node,
                         const LogicalNode* parent) -> void {
    if (node == nullptr) {
      return;
    }
    const auto [at, first] = parents_.emplace(node.get(), parent);
    if (!first) {
      at->second = nullptr;
      return;
    }
    for (const auto& input : InputsOf(*node)) {
      self(self, input, node.get());
    }
  };
  visit(visit, plan.root, nullptr);
}

bool SharedConsumerFilters::HasBoundedDomain(const Predicate& p) {
  if (IsIntegerOrDateEquality(p)) {
    return true;
  }
  return p.kind == Predicate::Kind::kIn && p.column &&
         (IsInteger(p.column->type) || p.column->type == LogicalType::kDate) && !p.values.empty() &&
         p.values.size() <= kMaxSharedFilterValues &&
         std::ranges::all_of(p.values, [&](const Constant& v) {
           return v.type == p.column->type && std::holds_alternative<Int128>(v.value);
         });
}

LogicalNodePtr SharedConsumerFilters::Producer(const SharedSubPlan& group, PlannerTrace* trace,
                                               const JoinNode* reduced) const {
  const bool explain = trace != nullptr && trace->WantsDecision("common_filter");
  if (group.combined_producer) {
    if (explain) {
      trace->Decision(
          "sharing", "common_filter", TraceOutcome::kSkipped, "combined_producer",
          {{"node_id", trace->NodeId(group.combined_producer)}, {"readers", group.members.size()}});
    }
    return group.combined_producer;
  }
  const auto& widest = group.members[group.widest];
  const auto ids = OutputIds(*widest);
  if (group.columns.size() != group.members.size()) {
    if (explain) {
      trace->Decision("sharing", "common_filter", TraceOutcome::kRejected, "map_count",
                      {{"node_id", trace->NodeId(widest)},
                       {"readers", group.members.size()},
                       {"maps", group.columns.size()}});
    }
    return widest;
  }
  std::vector<std::vector<Predicate>> readers;
  readers.reserve(group.members.size());
  for (std::size_t i = 0; i < group.members.size(); ++i) {
    const auto& member = group.members[i];
    const auto& mapping = group.columns[i];
    const auto width = OutputIds(*member).size();
    if (mapping.size() != width || std::ranges::any_of(mapping, [&](int pos) {
          return pos < 0 || std::cmp_greater_equal(pos, ids.size());
        })) {
      if (explain) {
        trace->Decision("sharing", "common_filter", TraceOutcome::kRejected,
                        mapping.size() != width ? "map_width" : "invalid_slot",
                        {{"node_id", trace->NodeId(member)},
                         {"reader", i},
                         {"width", width},
                         {"mapped", mapping.size()},
                         {"producer_width", ids.size()}});
      }
      return widest;
    }
    readers.push_back(ReaderPredicates(member, trace));
  }
  std::optional<Predicate> applied;
  auto producer = GroupKeyProducer(group, readers, applied, trace);
  producer = JoinKeyProducer(group, producer, trace, reduced);
  const auto size = SharedAggregateSize(producer);
  if (!size || size->grouped == nullptr || size->window) {
    if (explain) {
      trace->Decision("sharing", "common_filter", TraceOutcome::kRejected,
                      size && size->window ? "window" : "not_grouped",
                      {{"node_id", trace->NodeId(producer)}, {"readers", readers.size()}});
    }
    return producer;
  }

  // Apply identical comparisons after grouping, before retaining the result. Keep the reader
  // predicates in place: the fallback uses the original plan, and readers can have other filters.
  std::vector<Predicate> common;
  for (std::size_t i = 0; i < readers.size(); ++i) {
    std::vector<Predicate> mapped;
    const auto reader_ids = OutputIds(*group.members[i]);
    const auto record = [&](TraceOutcome outcome, std::string_view reason, int slot = -1,
                            int position = -1, const Predicate* comparison = nullptr) {
      if (explain) {
        trace->Decision("sharing", "common_filter", outcome, reason,
                        {{"node_id", trace->NodeId(group.members[i])},
                         {"producer_node_id", trace->NodeId(producer)},
                         {"reader", i},
                         {"predicates", readers[i].size()},
                         {"slot", slot},
                         {"producer_slot", position},
                         {"comparison", comparison ? static_cast<int>(comparison->op) : -1}});
      }
    };
    for (const auto& predicate : readers[i]) {
      if (predicate.kind != Predicate::Kind::kCompare || !predicate.column || predicate.other) {
        record(TraceOutcome::kSkipped, "not_literal_comparison");
        continue;
      }
      const auto slot = predicate.column->index;
      if (!ReadsSlot(*predicate.column, reader_ids)) {
        record(TraceOutcome::kRejected, "stale_slot", slot);
        continue;
      }
      if (predicate.column->type != predicate.constant.type ||
          !std::holds_alternative<Int128>(predicate.constant.value)) {
        record(TraceOutcome::kRejected, "incompatible_literal", slot);
        continue;
      }
      const int position = group.columns[i][static_cast<std::size_t>(slot)];
      const auto id = ids[static_cast<std::size_t>(position)];
      if (applied && applied->column && predicate.op == CompareOp::kEq &&
          applied->column->id == id && applied->column->index == position &&
          applied->values.size() == 1 &&
          applied->values.front().value == predicate.constant.value) {
        record(TraceOutcome::kSkipped, "already_pushed", slot, position, &predicate);
        continue;
      }
      record(TraceOutcome::kApplied, "mapped", slot, position, &predicate);
      Predicate comparison = predicate;
      comparison.column->index = position;
      comparison.column->id = id;
      mapped.push_back(std::move(comparison));
    }
    if (i == 0) {
      common = std::move(mapped);
    } else {
      std::erase_if(common, [&](const Predicate& p) {
        const bool matches = std::ranges::any_of(mapped, [&](const Predicate& q) {
          return p.column->index == q.column->index && p.column->type == q.column->type &&
                 p.op == q.op && p.constant.value == q.constant.value;
        });
        if (!matches) {
          record(TraceOutcome::kRejected, "comparison_not_shared", -1, p.column->index, &p);
        }
        return !matches;
      });
    }
    if (common.empty()) {
      record(TraceOutcome::kRejected,
             readers[i].empty() ? "no_reader_predicates" : "no_common_comparison");
      return producer;
    }
  }
  auto filtered = std::make_shared<const LogicalNode>(
      FilterNode{.input = std::move(producer), .predicates = std::move(common)});
  if (explain) {
    const auto& filter = std::get<FilterNode>(*filtered);
    trace->Decision("sharing", "common_filter", TraceOutcome::kApplied, "after_grouping",
                    {{"node_id", trace->NodeId(filtered)},
                     {"input_node_id", trace->NodeId(filter.input)},
                     {"readers", readers.size()},
                     {"predicates", filter.predicates.size()}});
  }
  return filtered;
}

LogicalNodePtr SharedConsumerFilters::GroupKeyProducer(
    const SharedSubPlan& group, const std::vector<std::vector<Predicate>>& readers,
    std::optional<Predicate>& applied, PlannerTrace* trace) {
  const auto& widest = group.members[group.widest];
  const bool explain = trace != nullptr && trace->WantsDecision("group_key_union");
  // Intersect the constrained output positions across readers, unioning their allowed values.
  // Map by origin-derived producer position: every reference has its own ids and projection.
  using Domains = std::map<int, std::set<Int128>>;
  Domains common;
  std::map<int, BoundColumn> producer_columns;
  for (std::size_t i = 0; i < group.members.size(); ++i) {
    const auto ids = OutputIds(*group.members[i]);
    Domains local;
    const auto record = [&](TraceOutcome outcome, std::string_view reason, int position = -1,
                            std::size_t count = 0, int slot = -1) {
      if (explain) {
        trace->Decision("sharing", "group_key_union", outcome, reason,
                        {{"node_id", trace->NodeId(group.members[i])},
                         {"producer_node_id", trace->NodeId(widest)},
                         {"reader", i},
                         {"slot", slot},
                         {"producer_slot", position},
                         {"distinct_values", count},
                         {"max_values", kMaxSharedFilterValues}});
      }
    };
    for (const Predicate& p : readers[i]) {
      if (!HasBoundedDomain(p) || !p.column) {
        record(TraceOutcome::kSkipped,
               p.op != CompareOp::kEq ? "not_equality" : "unsupported_domain");
        continue;
      }
      if (!ReadsSlot(*p.column, ids)) {
        record(TraceOutcome::kRejected, "stale_slot");
        continue;
      }
      const auto& column = *p.column;
      const int position = group.columns[i][static_cast<std::size_t>(column.index)];
      if (i == group.widest) {
        producer_columns.try_emplace(position, column);
      }
      if (p.kind == Predicate::Kind::kCompare) {
        local[position] = {std::get<Int128>(p.constant.value)};
        record(TraceOutcome::kApplied, "equality", position, 1, column.index);
      } else {
        auto& values = local[position];
        // All predicates of this reader are conjuncts, so its shortest list suffices.
        if (values.empty() || p.values.size() < values.size()) {
          values.clear();
          for (const auto& v : p.values) {
            values.insert(std::get<Int128>(v.value));
          }
          record(TraceOutcome::kApplied, "in_list", position, values.size(), column.index);
        } else {
          record(TraceOutcome::kSkipped, "shorter_or_equal_list", position, values.size(),
                 column.index);
        }
      }
    }
    if (i == 0) {
      common = std::move(local);
    } else {
      std::erase_if(common, [&](const auto& entry) {
        const bool absent = !local.contains(entry.first);
        if (absent) {
          record(TraceOutcome::kRejected, "unrestricted_slot", entry.first);
        }
        return absent;
      });
      for (auto& [pos, values] : common) {
        values.merge(local.at(pos));
      }
      std::erase_if(common, [&](const auto& entry) {
        const bool over_limit = entry.second.size() > kMaxSharedFilterValues;
        record(over_limit ? TraceOutcome::kRejected : TraceOutcome::kApplied,
               over_limit ? "too_many_values" : "merged", entry.first, entry.second.size());
        return over_limit;
      });
    }
    if (common.empty()) {
      record(TraceOutcome::kRejected,
             readers[i].empty() ? "no_reader_predicates" : "no_common_key");
      return widest;
    }
  }
  for (const auto& [pos, values] : common) {
    const auto& column = producer_columns.at(pos);
    Predicate combined{.kind = Predicate::Kind::kIn, .column = column};
    for (const Int128 v : values) {
      combined.values.push_back(Constant{.type = column.type, .value = v});
    }
    auto filtered = PushGroupKey(widest, combined, trace);
    if (explain) {
      const bool pushed = filtered != widest;
      trace->Decision("sharing", "group_key_union",
                      pushed ? TraceOutcome::kApplied : TraceOutcome::kRejected,
                      pushed ? "before_grouping" : "push_blocked",
                      {{"node_id", trace->NodeId(filtered)},
                       {"input_node_id", trace->NodeId(widest)},
                       {"readers", readers.size()},
                       {"producer_slot", pos},
                       {"distinct_values", values.size()},
                       {"max_values", kMaxSharedFilterValues}});
    }
    if (filtered != widest) {
      applied = std::move(combined);
      return filtered;
    }
  }
  return widest;
}

namespace {

bool WorthSharingResult(const SharedSubPlan& group, int& remaining, bool* require_unique_build,
                        bool* window_result, PlannerTrace* trace) {
  if (group.members.size() < 2 || group.widest >= group.members.size() ||
      group.columns.size() != group.members.size()) {
    if (trace != nullptr) {
      trace->Decision("sharing", "result", TraceOutcome::kRejected, "invalid_group",
                      {{"members", group.members.size()},
                       {"widest", group.widest},
                       {"column_maps", group.columns.size()}});
    }
    return false;
  }
  const LogicalNodePtr& widest = group.members[group.widest];
  const auto size = SharedAggregateSize(widest);
  if (window_result != nullptr && size.has_value()) {
    *window_result = size->window;
  }
  if (!size) {
    if (trace != nullptr && trace->WantsDecision("result")) {
      trace->Decision("sharing", "result", TraceOutcome::kRejected, "not_aggregate",
                      {{"node_id", trace->NodeId(widest)}, {"members", group.members.size()}});
    }
    return false;
  }
  // Sharing N copies of an aggregate avoids N - 1 executions. Keep the window cutoff unchanged
  // because its materialization can retain additional ordering state.
  const int64_t avoided = size->window ? 1 : std::ssize(group.members) - 1;
  const int64_t min_rows = 1 + ((kMinSharedRows - 1) / avoided);
  const auto rows = InputRows(*widest);
  const bool enough = rows.value_or(0) >= min_rows;
  const bool fits =
      enough && FitsSharedResult(widest, *size, std::ssize(group.columns[group.widest]), remaining,
                                 size->window ? nullptr : require_unique_build, trace);
  if (trace != nullptr && trace->WantsDecision("result")) {
    std::string_view reason = fits ? "fits" : "result_too_large";
    if (!enough) {
      reason = rows ? "small_input" : "unknown_input";
    }
    trace->Decision("sharing", "result", fits ? TraceOutcome::kApplied : TraceOutcome::kRejected,
                    reason,
                    {{"node_id", trace->NodeId(widest)},
                     {"members", group.members.size()},
                     {"window", size->window},
                     {"avoided", avoided},
                     {"input_rows", rows.value_or(-1)},
                     {"min_rows", min_rows},
                     {"row_bytes", size->fixed_row_bytes},
                     {"max_bytes", kMaxSharedResultBytes}});
  }
  return fits;
}

}  // namespace

bool WorthSharing(const SharedSubPlan& group, int& remaining, PlannerTrace* trace) {
  return WorthSharingResult(group, remaining, nullptr, nullptr, trace);
}

bool WorthSharing(const SharedSubPlan& group) {
  int remaining = kSharingEstimateBudget;
  return WorthSharing(group, remaining);
}

namespace {

// A DISTINCT set whose entire key is constrained by an inner join can match each scan row at
// most once. Bound the resulting dimension keys by the dimension's own row count.
std::optional<int64_t> SetJoinRows(const JoinNode& join, const LogicalNode& set_input,
                                   const LogicalNode& scan_input, bool set_on_left) {
  const auto* set = std::get_if<SetOperationNode>(&set_input);
  const auto* scan = std::get_if<ScanNode>(&scan_input);
  if (set == nullptr || scan == nullptr || scan->table == nullptr || set->formula.empty() ||
      set->formula.back().kind != SetTermKind::kIntersect || set->ids.size() != join.keys.size()) {
    return std::nullopt;
  }
  const bool covers_key = std::ranges::all_of(set->ids, [&](ColumnId id) {
    return std::ranges::any_of(join.keys, [&](const JoinKey& key) {
      return (set_on_left ? key.left.id : key.right.id) == id;
    });
  });
  return covers_key ? scan->table->exact_row_count() : std::nullopt;
}

std::optional<int64_t> CompoundRows(const LogicalNode& node) {
  if (const auto* project = std::get_if<ProjectNode>(&node)) {
    return CompoundRows(*project->input);
  }
  if (const auto* join = std::get_if<JoinNode>(&node);
      join != nullptr && join->kind == JoinKind::kInner) {
    auto rows = SetJoinRows(*join, *join->left, *join->right, /*set_on_left=*/true);
    return rows.has_value() ? rows
                            : SetJoinRows(*join, *join->right, *join->left, /*set_on_left=*/false);
  }
  if (std::holds_alternative<UnionAllNode>(node) ||
      std::holds_alternative<SetOperationNode>(node)) {
    return EstimateRows(node);
  }
  return std::nullopt;
}

std::span<const BoundColumn> CompoundOutput(const LogicalNode& node) {
  if (const auto* project = std::get_if<ProjectNode>(&node)) {
    return project->columns;
  }
  if (const auto* union_all = std::get_if<UnionAllNode>(&node);
      union_all != nullptr && !union_all->columns.empty()) {
    return union_all->columns.front();
  }
  if (const auto* set = std::get_if<SetOperationNode>(&node);
      set != nullptr && !set->columns.empty()) {
    return set->columns.front();
  }
  return {};
}

bool WorthSharingCompound(const LogicalNodePtr& node, PlannerTrace* trace) {
  const auto columns = CompoundOutput(*node);
  const auto decide = [&](bool fits, std::string_view reason, int64_t input_rows = -1,
                          int64_t rows = -1, int64_t width = -1) {
    if (trace != nullptr && trace->WantsDecision("compound")) {
      trace->Decision("sharing", "compound",
                      fits ? TraceOutcome::kApplied : TraceOutcome::kRejected, reason,
                      {{"node_id", trace->NodeId(node)},
                       {"columns", columns.size()},
                       {"input_rows", input_rows},
                       {"min_rows", kMinSharedRows},
                       {"rows", rows},
                       {"row_bytes", width},
                       {"max_bytes", kMaxSharedResultBytes},
                       {"max_rows", width > 0 ? kMaxSharedResultBytes / width : -1}});
    }
    return fits;
  };
  if (columns.empty()) {
    return decide(false, "no_output");
  }
  // InputRows also checks that each scan has a table before CompoundRows asks for its metadata.
  const auto input_rows = InputRows(*node);
  if (!input_rows || *input_rows < kMinSharedRows) {
    return decide(false, input_rows ? "small_input" : "unknown_input", input_rows.value_or(-1));
  }
  const auto rows = CompoundRows(*node);
  if (!rows || *rows >= *input_rows) {
    return decide(false, rows ? "no_reduction" : "unknown_rows", *input_rows, rows.value_or(-1));
  }
  int64_t width = 0;
  for (const BoundColumn& column : columns) {
    const int64_t bytes = FixedBytes(column.type);
    if (bytes == 0) {
      return decide(false, "variable_width", *input_rows, *rows);
    }
    width += bytes + 1;  // room for validity even in one-row batches
  }
  const bool fits = *rows <= kMaxSharedResultBytes / width;
  return decide(fits, fits ? "fits" : "result_too_large", *input_rows, *rows, width);
}

// A joined result erases the input's partition boundaries. Admit only aggregates whose
// result is independent of how their inputs are partitioned and merged.
bool CanReadSharedJoin(const AggregateCall& call) {
  switch (call.kind) {
    case AggKind::kCountStar:
    case AggKind::kCount:
      return true;
    case AggKind::kMin:
    case AggKind::kMax:
    case AggKind::kSum:
    case AggKind::kAvg:
      return call.arg && call.arg->type != LogicalType::kDouble && !CanFailOnGroup(call);
    default:
      return false;
  }
}

bool PlainMembershipKey(const JoinNode& join) {
  return !GuardedJoin(join) && !join.probe_row_filter && join.keys.size() == 1 &&
         !join.keys.front().null_equal && join.residual.empty() &&
         join.keys.front().left.type == join.keys.front().right.type;
}

// Groups without a matching build key disappear before the probe runs. Follow the key
// through aliases and only skip work on those groups when it cannot raise a value error.
const GroupAggregateNode* GroupedBuildProbe(LogicalNodePtr probe, const BoundColumn& key) {
  ColumnId id = key.id;
  for (;;) {
    if (const auto* project = DirectProject(probe)) {
      const auto at = std::ranges::find(project->ids, id);
      if (at == project->ids.end()) {
        return nullptr;
      }
      const auto& column = project->columns[Narrow<std::size_t>(at - project->ids.begin())];
      if (column.type != key.type) {
        return nullptr;
      }
      id = column.id;
      probe = project->input;
    } else if (const auto* compute = std::get_if<ComputeNode>(probe.get())) {
      if (std::ranges::contains(compute->ids, id) ||
          !std::ranges::all_of(compute->exprs, [&](const ExprPtr& expr) {
            return expr &&
                   CheckJoinExpression(expr, compute->input, JoinExpression::kRegroupedCompute,
                                       nullptr) == ReorderProof::kTotal;
          })) {
        return nullptr;
      }
      probe = compute->input;
    } else {
      const auto* group = std::get_if<GroupAggregateNode>(probe.get());
      // Output batches are bounded by key bytes. A string extremum can exceed
      // Arrow's binary offset limit when groups from different partitions meet.
      if (group == nullptr || group->keys.size() != 1 || group->key_ids.size() != 1 ||
          group->key_ids.front() != id || group->keys.front().type != key.type ||
          !std::ranges::all_of(group->aggregates, [](const auto& call) {
            return FixedBytes(call.type) > 0 && CanReadSharedJoin(call);
          })) {
        return nullptr;
      }
      return group;
    }
  }
}

// Match the two builds in lockstep. Each scan occurrence gets its own representatives,
// even in a self join. Only a direct alias or an equality proved on both paths can merge
// representatives. A cloned scan may have been pruned to fewer columns.
struct MembershipColumns {
  std::map<ColumnId, ColumnId> source;

  bool Same(const BoundColumn& a, const BoundColumn& b) const {
    return a.type == b.type && source.at(a.id) == source.at(b.id);
  }

  bool SameFilter(const Predicate& a, const Predicate& b) const {
    const auto column = [&](const auto& x, const auto& y) {
      return x && y ? Same(*x, *y) : !x && !y;
    };
    const auto literal = [](const Constant& x, const Constant& y) {
      return x.type == y.type && x.value == y.value;
    };
    return CanSkipPredicate(a) && CanSkipPredicate(b) && a.kind == b.kind && a.op == b.op &&
           column(a.column, b.column) && column(a.other, b.other) &&
           literal(a.constant, b.constant) && std::ranges::equal(a.values, b.values, literal);
  }

  void Aliases(const ProjectNode& project) {
    for (std::size_t i = 0; i < project.ids.size(); ++i) {
      source.emplace(project.ids[i], source.at(project.columns[i].id));
    }
  }

  bool Match(const LogicalNodePtr& build, const LogicalNodePtr& clone) {
    const auto* a = DirectProject(build);
    const auto* b = DirectProject(clone);
    if (a != nullptr || b != nullptr) {
      if (!Match(a != nullptr ? a->input : build, b != nullptr ? b->input : clone)) {
        return false;
      }
      if (a != nullptr) {
        Aliases(*a);
      }
      if (b != nullptr) {
        Aliases(*b);
      }
      return true;
    }
    if (const auto* scan = std::get_if<ScanNode>(build.get())) {
      const auto* copy = std::get_if<ScanNode>(clone.get());
      if (copy == nullptr || !scan->table || scan->table != copy->table) {
        return false;
      }
      for (const ColumnId id : scan->ids) {
        source.emplace(id, id);
      }
      for (std::size_t i = 0; i < copy->fields.size(); ++i) {
        const auto at = std::ranges::find(scan->fields, copy->fields[i]);
        if (at == scan->fields.end()) {
          return false;
        }
        source.emplace(copy->ids[i], scan->ids[Narrow<std::size_t>(at - scan->fields.begin())]);
      }
      return true;
    }
    if (const auto* filter = std::get_if<FilterNode>(build.get())) {
      const auto* copy = std::get_if<FilterNode>(clone.get());
      return copy != nullptr && Match(filter->input, copy->input) &&
             std::ranges::equal(filter->predicates, copy->predicates,
                                [&](const auto& x, const auto& y) { return SameFilter(x, y); });
    }
    const auto* join = std::get_if<JoinNode>(build.get());
    const auto* copy = std::get_if<JoinNode>(clone.get());
    if (join == nullptr || copy == nullptr || join->kind != JoinKind::kInner ||
        copy->kind != JoinKind::kInner || join->build != copy->build ||
        !PlainMembershipKey(*join) || !PlainMembershipKey(*copy) ||
        !Match(join->left, copy->left) || !Match(join->right, copy->right)) {
      return false;
    }
    const auto& key = join->keys.front();
    if (!Same(key.left, copy->keys.front().left) || !Same(key.right, copy->keys.front().right)) {
      return false;
    }
    const auto left = source.at(key.left.id);
    const auto right = source.at(key.right.id);
    std::ranges::replace(source | std::views::values, right, left);
    return true;
  }
};

const LogicalNode* ThroughProjects(const LogicalNode* node) {
  while (const auto* project = std::get_if<ProjectNode>(node)) {
    node = project->input.get();
  }
  return node;
}

void MapSortColumns(const ProjectNode& project, std::span<ColumnId> keys) {
  for (ColumnId& id : keys) {
    const auto it = std::ranges::find(project.ids, id);
    const auto index = Narrow<std::size_t>(it - project.ids.begin());
    id = it != project.ids.end() && index < project.columns.size() ? project.columns[index].id
                                                                   : kNoColumnId;
  }
}

// Top-N drains each UNION ALL input and can be replayed before releasing any rows. Within a
// branch its sort keys must distinguish different groups, even if several branches tie.
std::unordered_set<const LogicalNode*> JoinedAggregateInputs(const LogicalPlan& plan) {
  const auto* limit = std::get_if<LimitNode>(ThroughProjects(plan.root.get()));
  if (limit == nullptr || !limit->limit || *limit->limit <= 0) {
    return {};
  }
  const auto* sort = std::get_if<SortNode>(limit->input.get());
  const auto* union_node = sort == nullptr ? nullptr : ThroughProjects(sort->input.get());
  const auto* union_all = std::get_if<UnionAllNode>(union_node);
  if (union_all == nullptr || union_all->columns.size() != union_all->inputs.size()) {
    return {};
  }
  std::vector<ColumnId> sorted;
  sorted.reserve(sort->keys.size());
  for (const SortKey& key : sort->keys) {
    sorted.push_back(key.column.id);
  }
  for (const LogicalNode* node = sort->input.get(); node != union_node;) {
    const auto& project = std::get<ProjectNode>(*node);
    MapSortColumns(project, sorted);
    node = project.input.get();
  }

  std::unordered_set<const LogicalNode*> joins;
  for (std::size_t i = 0; i < union_all->inputs.size(); ++i) {
    const auto& columns = union_all->columns[i];
    if (columns.size() != union_all->ids.size()) {
      return {};
    }
    std::vector<ColumnId> keys;
    keys.reserve(sorted.size());
    for (std::size_t j = 0; j < columns.size(); ++j) {
      if (std::ranges::contains(sorted, union_all->ids[j])) {
        keys.push_back(columns[j].id);
      }
    }
    const LogicalNode* node = union_all->inputs[i].get();
    while (node != nullptr) {
      if (const auto* project = std::get_if<ProjectNode>(node)) {
        MapSortColumns(*project, keys);
        node = project->input.get();
      } else if (const auto* compute = std::get_if<ComputeNode>(node)) {
        node = compute->input.get();
      } else {
        break;
      }
    }
    const LogicalNodePtr* input = nullptr;
    if (const auto* group = std::get_if<GroupAggregateNode>(node);
        group != nullptr && group->keys.size() == group->key_ids.size() &&
        std::ranges::none_of(group->keys,
                             [](const auto& key) { return key.type == LogicalType::kDouble; }) &&
        std::ranges::all_of(
            group->key_ids,
            [&](ColumnId id) { return id != kNoColumnId && std::ranges::contains(keys, id); }) &&
        std::ranges::all_of(group->aggregates, CanReadSharedJoin)) {
      input = &group->input;
    } else if (const auto* global = std::get_if<AggregateNode>(node);
               global != nullptr && std::ranges::all_of(global->aggregates, CanReadSharedJoin)) {
      input = &global->input;
    }
    if (input != nullptr) {
      const auto* join = ThroughProjects(input->get());
      if (std::get_if<JoinNode>(join) != nullptr) {
        joins.insert(join);
      }
    }
  }
  return joins;
}

int64_t EstimatedSharedColumnBytes(LogicalType type) {
  // Strings have no fixed width. Execution measures the real retained buffers before accepting
  // the materialization, so this estimate only decides which producers to attempt.
  return 1 + (type == LogicalType::kVarchar ? 32 : FixedBytes(type));
}

// Check the physical properties omitted by the structural fingerprint, and estimate the
// number of bytes in the widest member's output. The producer is a tree of plain lookup joins.
std::optional<int64_t> SharedJoinWidth(const LogicalNode& widest, const LogicalNode& member,
                                       std::span<const LogicalNodePtr> shared_input = {}) {
  if (widest.index() != member.index()) {
    return std::nullopt;
  }
  if (const auto* project = std::get_if<ProjectNode>(&widest);
      project != nullptr && std::ranges::contains(shared_input, &widest, &LogicalNodePtr::get) &&
      std::ranges::contains(shared_input, &member, &LogicalNodePtr::get)) {
    int64_t width = 0;
    for (const auto& column : project->columns) {
      width += EstimatedSharedColumnBytes(column.type);
    }
    return width;
  }
  if (const auto* scan = std::get_if<ScanNode>(&widest)) {
    if (scan->table != std::get<ScanNode>(member).table) {
      return std::nullopt;
    }
    int64_t width = 0;
    for (int field : scan->fields) {
      if (field < 0 || field >= scan->table->schema()->num_fields()) {
        return std::nullopt;
      }
      const auto type = FromArrow(*scan->table->schema()->field(field)->type());
      if (!type.ok()) {
        return std::nullopt;
      }
      width += EstimatedSharedColumnBytes(*type);
    }
    return width;
  }
  if (const auto* join = std::get_if<JoinNode>(&widest);
      join != nullptr && (join->kind != JoinKind::kInner || join->keys.empty() ||
                          !join->residual.empty() || join->verify_dimension_business_field ||
                          std::get<JoinNode>(member).verify_dimension_business_field ||
                          join->build != std::get<JoinNode>(member).build)) {
    return std::nullopt;
  }
  if (const auto* filter = std::get_if<FilterNode>(&widest);
      filter != nullptr && !std::ranges::all_of(filter->predicates, CanSkipPredicate)) {
    return std::nullopt;
  }
  if (!std::holds_alternative<JoinNode>(widest) && !std::holds_alternative<FilterNode>(widest)) {
    return std::nullopt;
  }
  const auto inputs = InputsOf(widest);
  const auto other = InputsOf(member);
  int64_t width = 0;
  for (std::size_t i = 0; i < inputs.size(); ++i) {
    const auto bytes = SharedJoinWidth(*inputs[i], *other[i], shared_input);
    if (!bytes) {
      return std::nullopt;
    }
    width += *bytes;
  }
  return width;
}

bool FitsSharedJoin(const SharedSubPlan& group, std::span<const LogicalNodePtr> shared_input,
                    PlannerTrace* trace) {
  const auto& widest = group.members[group.widest];
  const auto rows = EstimateRows(*widest);
  const auto input_rows = InputRows(*widest);
  constexpr int64_t kReduction = 8;
  const auto decide = [&](bool fits, std::string_view reason, int64_t width = -1,
                          const LogicalNodePtr* rejected = nullptr) {
    if (trace != nullptr && trace->WantsDecision("join")) {
      trace->Decision("sharing", "join", fits ? TraceOutcome::kApplied : TraceOutcome::kRejected,
                      reason,
                      {{"node_id", trace->NodeId(widest)},
                       {"members", group.members.size()},
                       {"rejected_node", rejected == nullptr ? 0 : trace->NodeId(*rejected)},
                       {"input_rows", input_rows.value_or(-1)},
                       {"min_rows", kMinSharedRows},
                       {"rows", rows.value_or(-1)},
                       {"reduction_limit", input_rows ? *input_rows / kReduction : -1},
                       {"row_bytes", width},
                       {"max_bytes", kMaxSharedResultBytes},
                       {"max_rows", width > 0 ? kMaxSharedResultBytes / width : -1}});
    }
    return fits;
  };
  if (!rows || !input_rows) {
    return decide(false, !rows ? "unknown_rows" : "unknown_input");
  }
  if (*input_rows < kMinSharedRows) {
    return decide(false, "small_input");
  }
  if (*rows > *input_rows / kReduction) {
    return decide(false, "insufficient_reduction");
  }
  // Every compatible reader uses the widest member's output.
  std::optional<int64_t> width;
  for (const auto& member : group.members) {
    width = SharedJoinWidth(*widest, *member, shared_input);
    if (!width || *width <= 0) {
      return decide(false, width ? "empty_output" : "incompatible_member", width.value_or(-1),
                    &member);
    }
    if (*rows > kMaxSharedResultBytes / *width) {
      return decide(false, "result_too_large", *width, &member);
    }
  }
  return decide(true, "fits", width.value_or(-1));
}

// The semi join preserves its probe columns and can only discard rows. Nonfloating aggregates
// can merge the probe's new parts if every wide summand fits in 64 bits.
std::optional<std::vector<int>> ParallelAggregateColumns(const GroupAggregateNode& aggregate,
                                                         const SharedSubPlan& dependency,
                                                         std::size_t reader) {
  // Two occurrences feed the shared join's builds. The third feeds the semi join's probe,
  // whose only consumer is the aggregate checked here. Extra readers may be order-sensitive.
  constexpr std::size_t kCheckedReaders = 3;
  if (dependency.members.size() != kCheckedReaders ||
      std::ranges::any_of(aggregate.keys,
                          [](const auto& key) { return key.type == LogicalType::kDouble; })) {
    return std::nullopt;
  }
  const auto ids = OutputIds(*dependency.members[reader]);
  std::vector<int> checked_columns;
  for (const auto& call : aggregate.aggregates) {
    if (CanReadSharedJoin(call)) {
      continue;
    }
    if ((call.kind != AggKind::kSum && call.kind != AggKind::kAvg) || !call.arg ||
        call.arg->type != LogicalType::kDecimal) {
      return std::nullopt;
    }
    const auto at = std::ranges::find(ids, call.arg->id);
    if (at == ids.end()) {
      return std::nullopt;
    }
    const int column = dependency.columns[reader][Narrow<std::size_t>(at - ids.begin())];
    if (!std::ranges::contains(checked_columns, column)) {
      checked_columns.push_back(column);
    }
  }
  return checked_columns;
}

// The semi join and the ordered inner join can both read the shared aggregate in
// parallel. When both build on the repeated relation, they can also share the join.
std::optional<SharedSubPlan> SharedTopNBuild(const LogicalPlan& plan, const Origins& origins,
                                             KeyMemo& memo, std::span<SharedSubPlan> groups,
                                             PlannerTrace* trace) {
  const auto report = [&](TraceOutcome outcome, std::string_view reason,
                          const SharedSubPlan* dependency = nullptr) {
    if (trace != nullptr && trace->WantsDecision("topn_build")) {
      trace->Decision(
          "sharing", "topn_build", outcome, reason,
          {{"node_id", trace->NodeId(plan.root)},
           {"groups", groups.size()},
           {"dependency", dependency ? trace->NodeId(dependency->members[dependency->widest]) : 0},
           {"readers", dependency ? dependency->members.size() : 0},
           {"parallel", dependency && dependency->parallel_decimal_columns.has_value()}});
    }
  };
  const auto reject = [&](std::string_view reason) {
    report(TraceOutcome::kRejected, reason);
    return std::nullopt;
  };
  const auto* output = std::get_if<ProjectNode>(plan.root.get());
  const auto* limit = output == nullptr ? nullptr : std::get_if<LimitNode>(output->input.get());
  const auto* sort = FullyOrderedJoin(plan, /*allow_filters=*/true);
  if (limit == nullptr || !limit->limit || *limit->limit <= 0) {
    return reject("no_positive_limit");
  }
  if (sort == nullptr) {
    return reject("incomplete_order");
  }
  if (!FitsSharedOrderedOutput(plan, trace)) {
    return reject("output_budget");
  }
  const LogicalNode* input = sort->input.get();
  while (const auto* filter = std::get_if<FilterNode>(input)) {
    input = filter->input.get();
  }
  const auto& inner = std::get<JoinNode>(*input);
  if (inner.kind != JoinKind::kInner || inner.keys.empty()) {
    return reject("not_keyed_inner");
  }
  const auto& probe = inner.build == BuildSide::kLeft ? inner.right : inner.left;
  const auto& inner_build = inner.build == BuildSide::kLeft ? inner.left : inner.right;
  const bool grouped_build = std::get_if<JoinNode>(ThroughProjects(probe.get())) != nullptr;
  input = ThroughProjects((grouped_build ? inner_build : probe).get());
  while (const auto* compute = std::get_if<ComputeNode>(input)) {
    input = ThroughProjects(compute->input.get());
  }
  const auto* aggregate = std::get_if<GroupAggregateNode>(input);
  if (aggregate == nullptr) {
    return reject(grouped_build ? "build_not_grouped" : "probe_not_grouped");
  }
  const auto* semi = std::get_if<JoinNode>(aggregate->input.get());
  if (semi == nullptr || semi->kind != JoinKind::kSemi) {
    return reject("missing_semi");
  }
  if (semi->build != BuildSide::kRight) {
    return reject("semi_build_side");
  }
  if (semi->keys.empty() || !semi->residual.empty()) {
    return reject(semi->keys.empty() ? "missing_semi_keys" : "semi_residual");
  }
  const auto join_below_projects = [](LogicalNodePtr node) {
    while (const auto* project = std::get_if<ProjectNode>(node.get())) {
      node = project->input;
    }
    return node;
  };
  const auto joined = join_below_projects(grouped_build ? probe : inner_build);
  const auto membership = join_below_projects(semi->right);
  if (joined == membership || std::get_if<JoinNode>(joined.get()) == nullptr) {
    return reject(joined == membership ? "same_node" : "build_not_join");
  }
  const auto key = SubtreeKey(joined, origins, memo, nullptr, trace);
  if (!key || key != SubtreeKey(membership, origins, memo, nullptr, trace)) {
    return reject(key ? "different_membership" : "unshareable_build");
  }
  auto group = GroupOf({joined, membership}, origins, trace);
  if (!group) {
    return reject("incompatible_columns");
  }
  for (auto& dependency : groups) {
    const auto reader = std::ranges::find(dependency.members, semi->left);
    if (dependency.members.size() < 3 || reader == dependency.members.end()) {
      report(TraceOutcome::kSkipped,
             dependency.members.size() < 3 ? "too_few_readers" : "missing_probe", &dependency);
      continue;
    }
    if (!std::ranges::all_of(dependency.members, [](const auto& member) {
          const auto* project = std::get_if<ProjectNode>(member.get());
          return project != nullptr && std::holds_alternative<GroupAggregateNode>(*project->input);
        })) {
      report(TraceOutcome::kSkipped, "dependency_not_grouped", &dependency);
      continue;
    }
    if (FitsSharedJoin(*group, dependency.members, trace)) {
      dependency.parallel_decimal_columns = ParallelAggregateColumns(
          *aggregate, dependency, Narrow<std::size_t>(reader - dependency.members.begin()));
      if (grouped_build) {
        // Keep the final probe partitioned on its original scan. Once the
        // three readers match, an optional membership build can be reduced.
        if (!dependency.parallel_decimal_columns) {
          return reject("unsafe_parallel_merge");
        }
        if (semi->outer_key_restriction == JoinNode::Restriction::kSafe ||
            semi->outer_key_restriction == JoinNode::Restriction::kGuarded) {
          dependency.parallel_restriction = aggregate->input;
        }
        report(TraceOutcome::kApplied, "parallel_readers", &dependency);
        return std::nullopt;
      }
      group->joined_input = true;
      report(TraceOutcome::kApplied, "reuse_build", &dependency);
      return group;
    }
    report(TraceOutcome::kRejected, "join_budget", &dependency);
  }
  return reject("no_eligible_dependency");
}

void Cover(const LogicalNodePtr& node, std::unordered_set<const LogicalNode*>& covered) {
  if (node != nullptr && covered.insert(node.get()).second) {
    for (const LogicalNodePtr& input : InputsOf(*node)) {
      Cover(input, covered);
    }
  }
}

bool Overlaps(const LogicalNodePtr& node, const std::unordered_set<const LogicalNode*>& covered) {
  return node != nullptr && (covered.contains(node.get()) ||
                             std::ranges::any_of(InputsOf(*node), [&](const auto& input) {
                               return Overlaps(input, covered);
                             }));
}

struct GroupPartition {
  LogicalNodePtr member;
  const Predicate* equality;
  std::size_t key;
  std::bitset<kMaxPredicateDomainKeys> fixed_keys;
  bool prunes_only_scan = false;
};

bool PrunesScanParts(const FilterNode& filter) {
  const auto* input = filter.input.get();
  while (const auto* next = std::get_if<FilterNode>(input)) {
    input = next->input.get();
  }
  return std::get_if<ScanNode>(input) != nullptr;
}

// A retained input key preserves its equality through row-wise nodes and inner joins. An
// aggregate, a compound input, or a null-extending join would need a different proof.
std::vector<GroupPartition> PartitionsOf(const LogicalNodePtr& member,
                                         const GroupAggregateNode& group,
                                         PlannerTrace* trace = nullptr) {
  std::vector<GroupPartition> partitions;
  std::bitset<kMaxPredicateDomainKeys> fixed_keys;
  bool joined = false;
  const auto visit = [&](const auto& self, const LogicalNodePtr& node) -> bool {
    if (const auto* filter = std::get_if<FilterNode>(node.get())) {
      const auto ids = OutputIds(*filter->input);
      for (const auto& p : filter->predicates) {
        if (!IsIntegerOrDateEquality(p) || !ReadsSlot(*p.column, ids)) {
          continue;
        }
        const auto key = std::ranges::find(group.keys, p.column->id, &BoundColumn::id);
        if (key != group.keys.end() && key->type == p.column->type) {
          // Bound alternative fingerprints per group. One filter reached twice is two
          // occurrences in the fingerprint, so changing just one would not reproduce it.
          if (partitions.size() == kMaxPredicateDomainKeys ||
              std::ranges::contains(partitions, &p, &GroupPartition::equality)) {
            return false;
          }
          const auto index = Narrow<std::size_t>(key - group.keys.begin());
          fixed_keys.set(index);
          partitions.push_back({.member = member,
                                .equality = &p,
                                .key = index,
                                .fixed_keys = {},
                                .prunes_only_scan = PrunesScanParts(*filter)});
        }
      }
    } else if (const auto* join = std::get_if<JoinNode>(node.get())) {
      // Several joins can offer different dynamic filters on the same scan after widening.
      if (joined || join->kind != JoinKind::kInner || join->verify_dimension_business_field) {
        return false;
      }
      joined = true;
    } else if (std::get_if<ComputeNode>(node.get()) == nullptr &&
               std::get_if<ScanNode>(node.get()) == nullptr) {
      return false;
    }
    return std::ranges::all_of(InputsOf(*node),
                               [&](const auto& input) { return self(self, input); });
  };
  const auto input_ids = OutputIds(*group.input);
  if (!std::ranges::all_of(group.keys,
                           [&](const auto& key) { return ReadsSlot(key, input_ids); }) ||
      !visit(visit, group.input)) {
    return {};
  }
  for (auto& partition : partitions) {
    partition.fixed_keys = fixed_keys;
    partition.prunes_only_scan = partition.prunes_only_scan && !joined;
    if (trace != nullptr && trace->WantsDecision("partition_pruning")) {
      const std::string_view reason = joined ? "joined_input" : "indirect_scan";
      trace->Decision("sharing", "partition_pruning",
                      partition.prunes_only_scan ? TraceOutcome::kApplied : TraceOutcome::kSkipped,
                      partition.prunes_only_scan ? "direct_scan" : reason,
                      {{"node_id", trace->NodeId(member)}, {"key", partition.key}});
    }
  }
  return partitions;
}

using PartitionReaders = std::map<Int128, std::size_t>;

// Missing or unusable statistics leave a part eligible for every value. A known all-NULL
// part cannot satisfy an equality.
bool AnyPartMayMatch(const Table& table, int field, const auto& range_matches) {
  for (int64_t part = 0; part < table.num_parts(); ++part) {
    const auto stats = table.part_stats(part, field);
    if (!stats || stats->rows <= 0) {
      return true;
    }
    if (stats->null_count >= stats->rows) {
      continue;
    }
    if (!stats->min || !stats->max || *stats->min > *stats->max) {
      return true;
    }
    if (range_matches(*stats->min, *stats->max)) {
      return true;
    }
  }
  return false;
}

// A direct scan saves a read only if two readers may visit the same part. A shared lookup
// can save a fact scan across disjoint lookup parts, but its inner join needs both values.
bool HasReaderParts(const Table& table, int field, const PartitionReaders& readers, bool lookup,
                    const GroupPartition& partition, PlannerTrace* trace) {
  const auto possible = [&](const auto& reader) {
    return AnyPartMayMatch(table, field, [&](Int128 lo, Int128 hi) {
      return lo <= reader.first && reader.first <= hi;
    });
  };
  const auto overlap = [&](Int128 lo, Int128 hi) {
    const auto first = readers.lower_bound(lo);
    const auto end = readers.upper_bound(hi);
    return first != end && (first->second > 1 || std::next(first) != end);
  };
  const bool eligible =
      lookup ? std::ranges::all_of(readers, possible) : AnyPartMayMatch(table, field, overlap);
  if (trace != nullptr && trace->WantsDecision("reader_parts")) {
    const std::string_view direct = eligible ? "possible_overlap" : "disjoint_parts";
    const std::string_view joined = eligible ? "all_readers_possible" : "missing_reader";
    trace->Decision("sharing", "reader_parts",
                    eligible ? TraceOutcome::kApplied : TraceOutcome::kRejected,
                    lookup ? joined : direct,
                    {{"node_id", trace->NodeId(partition.member)},
                     {"key", partition.key},
                     {"distinct_values", readers.size()},
                     {"lookup", lookup}});
  }
  return eligible;
}

// Unlike the cost estimate for an exact match, widening an input needs a bound for the whole
// producer. The varying key passes the IN list and the other equalities are the same in
// every reader. Neither admits NULL. Unconstrained bounds include NULL and cover disjoint parts.
bool WorthSharingPartitions(const GroupPartition& partition, const PartitionReaders& readers,
                            bool split_lookup, PlannerTrace* trace) {
  const auto& group = std::get<GroupAggregateNode>(*partition.member);
  std::vector<ColumnId> keys;
  int64_t width = 0;
  for (const auto& column : group.keys) {
    width += FixedBytes(column.type) + 1;
    keys.push_back(column.id);
  }
  for (const auto& call : group.aggregates) {
    width += FixedBytes(call.type) + 1;
  }
  std::vector<ScanKeyDomain> sources(keys.size());
  EachDistinctValues(*group.input, keys, sources);
  for (std::size_t i = 0; i < sources.size(); ++i) {
    if (partition.fixed_keys.test(i)) {
      const int64_t bound = i == partition.key ? std::ssize(readers) : 1;
      auto& source = sources[i];
      source.max_values = std::min(source.max_values.value_or(bound), bound);
      if (source.max_part_values) {
        source.max_part_values = std::min(*source.max_part_values, bound);
      }
    }
  }
  int64_t limit = kMaxSharedResultBytes / width;
  const auto decide = [&](bool fits, std::string_view reason, std::size_t key) {
    if (trace != nullptr && trace->WantsDecision("partition_budget")) {
      trace->Decision("sharing", "partition_budget",
                      fits ? TraceOutcome::kApplied : TraceOutcome::kRejected, reason,
                      {{"node_id", trace->NodeId(partition.member)},
                       {"key", key},
                       {"row_bytes", width},
                       {"max_bytes", kMaxSharedResultBytes},
                       {"remaining_groups", limit}});
    }
    return fits;
  };
  for (std::size_t i = 0; i < sources.size(); ++i) {
    const auto* scan = sources[i].scan;
    if (scan == nullptr || scan->ids.size() != scan->fields.size() || !scan->table->schema()) {
      return decide(false, "missing_scan_key", i);
    }
    const auto pos =
        std::ranges::find(scan->ids, keys[i]);  // EachDistinctValues found this id here
    const int field = scan->fields[Narrow<std::size_t>(pos - scan->ids.begin())];
    if (field < 0 || field >= scan->table->schema()->num_fields()) {
      return decide(false, "invalid_field", i);
    }
    const auto type = FromArrow(*scan->table->schema()->field(field)->type());
    if (!type.ok() || *type != group.keys[i].type) {
      return decide(false, "key_type_mismatch", i);
    }
    if (i == partition.key && (partition.prunes_only_scan || split_lookup) &&
        HasComparableStatistics(*type) &&
        !HasReaderParts(*scan->table, field, readers, split_lookup, partition, trace)) {
      return decide(false, "reader_parts", i);
    }
    if (!std::ranges::contains(std::span(sources).first(i), scan, &ScanKeyDomain::scan)) {
      const auto before = limit;
      limit = AfterScan(*scan, sources, limit);
      if (trace != nullptr && trace->WantsDecision("partition_scan")) {
        trace->Decision("sharing", "partition_scan",
                        limit > 0 ? TraceOutcome::kApplied : TraceOutcome::kRejected,
                        limit > 0 ? "within_budget" : "exhausted",
                        {{"node_id", trace->NodeId(partition.member)},
                         {"first_key", i},
                         {"available_groups", before},
                         {"remaining_groups", limit}});
      }
    }
  }
  return decide(limit > 0, limit > 0 ? "fits" : "result_too_large", partition.key);
}

LogicalNodePtr WithPartitions(const LogicalNodePtr& node, const Predicate* equality,
                              const PartitionReaders& values, bool& widens_join_build) {
  if (const auto* filter = std::get_if<FilterNode>(node.get())) {
    for (std::size_t i = 0; i < filter->predicates.size(); ++i) {
      if (&filter->predicates[i] == equality) {
        FilterNode copy = *filter;
        Predicate combined{
            .kind = Predicate::Kind::kIn, .column = equality->column, .span = equality->span};
        for (const auto& entry : values) {
          combined.values.push_back({.type = equality->constant.type, .value = entry.first});
        }
        copy.predicates[i] = std::move(combined);
        return std::make_shared<LogicalNode>(std::move(copy));
      }
    }
  }
  auto inputs = InputsOf(*node);
  for (auto& input : inputs) {
    auto next = WithPartitions(input, equality, values, widens_join_build);
    if (next != input) {
      if (const auto* join = std::get_if<JoinNode>(node.get())) {
        widens_join_build = input == (join->build == BuildSide::kLeft ? join->left : join->right);
      }
      input = std::move(next);
      return WithInputs(*node, std::move(inputs));
    }
  }
  return node;
}

// Widen only the lookup side of an equijoin over one large fact scan. The part executor
// reads each matching fact part once and preserves both readers' original summation orders.
bool CanSeparateStates(const LogicalNodePtr& member, const GroupAggregateNode& group,
                       PlannerTrace* trace) {
  const auto decide = [&](bool eligible, std::string_view reason, int64_t rows = -1) {
    if (trace != nullptr && trace->WantsDecision("separate_states")) {
      trace->Decision("sharing", "separate_states",
                      eligible ? TraceOutcome::kApplied : TraceOutcome::kRejected, reason,
                      {{"node_id", trace->NodeId(member)},
                       {"keys", group.keys.size()},
                       {"aggregates", group.aggregates.size()},
                       {"fact_rows", rows},
                       {"min_rows", kMinSharedRows}});
    }
    return eligible;
  };
  if (group.keys.size() != 2 || group.aggregates.size() != 1) {
    return decide(false, "group_shape");
  }
  const auto& sum = group.aggregates.front();
  if (sum.kind != AggKind::kSum || sum.type != LogicalType::kDouble || !sum.arg ||
      sum.arg->type != LogicalType::kDouble) {
    return decide(false, "requires_double_sum");
  }
  const auto* input = group.input.get();
  if (const auto* compute = std::get_if<ComputeNode>(input)) {
    input = compute->input.get();
  }
  const auto* join = std::get_if<JoinNode>(input);
  if (join == nullptr || join->kind != JoinKind::kInner || join->keys.size() != 1 ||
      join->keys.front().null_equal || !join->residual.empty()) {
    return decide(false, "requires_single_equality");
  }
  const bool left_build = join->build == BuildSide::kLeft;
  const auto* fact = std::get_if<ScanNode>((left_build ? join->right : join->left).get());
  const auto* lookup = std::get_if<FilterNode>((left_build ? join->left : join->right).get());
  if (fact == nullptr || !fact->table) {
    return decide(false, "missing_fact_scan");
  }
  const auto rows = fact->table->exact_row_count().value_or(-1);
  if (rows < kMinSharedRows) {
    return decide(false, "insufficient_fact_rows", rows);
  }
  const bool eligible = lookup != nullptr && lookup->predicates.size() == 1 &&
                        IsIntegerOrDateEquality(lookup->predicates.front()) &&
                        std::get_if<ScanNode>(lookup->input.get()) != nullptr;
  return decide(eligible, eligible ? "independent_sums" : "lookup_equality_required", rows);
}

// An exact partial can group the widened lookup in one set of states. Keep its grouping
// narrow and the lookup path simple enough to continue using the existing pruning guard.
bool CanCombineExactPartitions(const LogicalNodePtr& member, const GroupAggregateNode& group,
                               PlannerTrace* trace) {
  const auto decide = [&](bool eligible, std::string_view reason) {
    if (trace != nullptr && trace->WantsDecision("exact_partitions")) {
      trace->Decision("sharing", "exact_partitions",
                      eligible ? TraceOutcome::kApplied : TraceOutcome::kRejected, reason,
                      {{"node_id", trace->NodeId(member)},
                       {"keys", group.keys.size()},
                       {"aggregates", group.aggregates.size()}});
    }
    return eligible;
  };
  if (group.keys.size() != 2 || group.aggregates.empty()) {
    return decide(false, "group_shape");
  }
  if (!std::ranges::all_of(group.aggregates, [](const auto& call) {
        return FixedBytes(call.type) > 0 && CanReadSharedJoin(call);
      })) {
    return decide(false, "unsafe_aggregate");
  }
  const auto* join = std::get_if<JoinNode>(group.input.get());
  if (join == nullptr || join->kind != JoinKind::kInner || join->keys.size() != 1 ||
      join->keys.front().null_equal || !join->residual.empty() ||
      join->verify_dimension_business_field) {
    return decide(false, "requires_unguarded_equality");
  }
  const bool left_build = join->build == BuildSide::kLeft;
  const auto* fact = std::get_if<ScanNode>((left_build ? join->right : join->left).get());
  const auto* lookup = std::get_if<FilterNode>((left_build ? join->left : join->right).get());
  if (fact == nullptr || !fact->table || lookup == nullptr ||
      std::get_if<ScanNode>(lookup->input.get()) == nullptr) {
    return decide(false, "requires_fact_and_lookup_scans");
  }
  const bool eligible = std::ranges::all_of(lookup->predicates, CanSkipPredicate);
  return decide(eligible, eligible ? "exact_states" : "unsafe_lookup_filter");
}

// Bound the absolute value of a rollup's SUM, even before its final group is complete.
// Grouped inputs only reduce the number of rows. Their sums still represent the original
// rows, so count the unreduced cross product, including any duplicates from the lookups.
std::optional<Int128> CrossProductRows(const LogicalNode& node) {
  if (const auto* scan = std::get_if<ScanNode>(&node)) {
    if (scan->table != nullptr) {
      const auto rows = scan->table->exact_row_count();
      if (rows && *rows >= 0) {
        return *rows;
      }
    }
    return std::nullopt;
  }
  if (const auto* join = std::get_if<JoinNode>(&node);
      join != nullptr && (join->kind != JoinKind::kInner || !join->residual.empty())) {
    return std::nullopt;
  }
  if (!std::holds_alternative<JoinNode>(node) && !std::holds_alternative<FilterNode>(node) &&
      !std::holds_alternative<GroupAggregateNode>(node)) {
    return std::nullopt;
  }
  Int128 rows = 1;
  for (const auto& input : InputsOf(node)) {
    const auto n = input == nullptr ? std::nullopt : CrossProductRows(*input);
    if (!n || __builtin_mul_overflow(rows, *n, &rows)) {
      return std::nullopt;
    }
  }
  return rows;
}

Int128 DecimalMagnitude(int precision) {
  Int128 magnitude = 1;
  for (int digit = 0; digit < precision; ++digit) {
    magnitude *= 10;
  }
  return magnitude - 1;
}

bool CanDiscoverBelowRollup(const LogicalNodePtr& node, const GroupAggregateNode& group,
                            PlannerTrace* trace) {
  const auto decide = [&](bool descend, std::string_view reason) {
    if (trace != nullptr && trace->WantsDecision("rollup")) {
      trace->Decision("sharing", "rollup",
                      descend ? TraceOutcome::kApplied : TraceOutcome::kRejected, reason,
                      {{"node_id", trace->NodeId(node)},
                       {"keys", group.keys.size()},
                       {"aggregates", group.aggregates.size()}});
    }
    return descend;
  };
  if (std::ranges::any_of(group.keys,
                          [](const auto& key) { return key.type == LogicalType::kDouble; })) {
    return decide(false, "floating_key");
  }
  if (std::ranges::all_of(group.aggregates, CanReadSharedJoin)) {
    return decide(true, "safe_aggregates");
  }
  const auto* join = std::get_if<JoinNode>(group.input.get());
  if (join == nullptr || join->kind != JoinKind::kInner || !join->residual.empty()) {
    return decide(false, "requires_inner_join");
  }
  const auto rows = CrossProductRows(*group.input);
  if (!rows) {
    return decide(false, "unbounded_rows");
  }
  const bool bounded = std::ranges::all_of(group.aggregates, [&](const AggregateCall& call) {
    if (CanReadSharedJoin(call)) {
      return true;
    }
    if (call.kind != AggKind::kSum || !call.arg || call.type != LogicalType::kDecimal ||
        call.type.width() <= 0 || call.type.width() > LogicalType::kMaxDecimalWidth) {
      return decide(false, "unsupported_aggregate");
    }
    for (const auto& input : {join->left, join->right}) {
      const auto* partial = std::get_if<GroupAggregateNode>(input.get());
      if (partial == nullptr) {
        continue;
      }
      const auto sum = std::ranges::find(partial->aggregates, call.arg->id, &AggregateCall::id);
      if (sum == partial->aggregates.end() || sum->kind != AggKind::kSum || !sum->arg ||
          sum->arg->type != LogicalType::kDecimal || CanFailOnGroup(*sum)) {
        continue;
      }
      const int precision = sum->arg->type.width();
      Int128 bound = 0;
      if (precision <= 0 || __builtin_mul_overflow(*rows, DecimalMagnitude(precision), &bound) ||
          bound > DecimalMagnitude(call.type.width())) {
        return decide(false, "sum_may_overflow");
      }
      return true;
    }
    return decide(false, "missing_partial_sum");
  });
  return bounded && decide(true, "bounded_decimal_sum");
}

// A row from the sorted result proves these inputs were actually used. A preserved outer
// input, an empty global aggregate, or a sibling UNION ALL branch cannot prove that.
bool NonemptyRequiresInputs(const LogicalNode& node) {
  if (const auto* join = std::get_if<JoinNode>(&node)) {
    return join->kind == JoinKind::kInner && !join->keys.empty();
  }
  if (const auto* group = std::get_if<GroupAggregateNode>(&node)) {
    return !group->keys.empty();
  }
  if (const auto* u = std::get_if<UnionAllNode>(&node)) {
    return u->inputs.size() == 1;
  }
  return std::holds_alternative<FilterNode>(node) || std::holds_alternative<ProjectNode>(node) ||
         std::holds_alternative<ComputeNode>(node);
}

// Upper bound, capped at ceiling, for rows matching one tuple of the given keys. Each left
// row of an equijoin fixes the right join keys. In particular, probing a grouped input on
// all its grouping keys can add at most one row, irrespective of the size of its fact table.
int64_t OrderedRows(const LogicalNodePtr& node, std::span<const ColumnId> fixed, int64_t ceiling,
                    PlannerTrace* trace) {
  const auto product = [ceiling](int64_t a, int64_t b) {
    return a > 0 && b > ceiling / a ? ceiling : a * b;
  };
  const auto mapped = [&](std::span<const ColumnId> ids, std::span<const BoundColumn> columns,
                          std::span<const std::optional<Constant>> constants = {}) {
    std::vector<ColumnId> keys;
    for (std::size_t i = 0; i < ids.size(); ++i) {
      if ((i >= constants.size() || !constants[i]) && std::ranges::contains(fixed, ids[i])) {
        keys.push_back(columns[i].id);
      }
    }
    return keys;
  };
  if (const auto* join = std::get_if<JoinNode>(node.get());
      join != nullptr && join->kind == JoinKind::kInner) {
    std::vector<ColumnId> right(fixed.begin(), fixed.end());
    for (const auto& key : join->keys) {
      right.push_back(key.right.id);
    }
    const auto left = OrderedRows(join->left, fixed, ceiling, trace);
    return product(left, OrderedRows(join->right, right, ceiling, trace));
  }
  if (const auto* group = std::get_if<GroupAggregateNode>(node.get())) {
    if (group->keys.size() > kMaxPredicateDomainKeys) {
      return ceiling;
    }
    // Each reader still has its original lookup equality. Along the verified inner-join
    // path that key admits only one value, even if the lookup spans many periods.
    const auto partitions = PartitionsOf(node, *group, trace);
    std::vector<ColumnId> keys;
    for (std::size_t i = 0; i < group->keys.size(); ++i) {
      if ((partitions.empty() || !partitions.front().fixed_keys.test(i)) &&
          !std::ranges::contains(fixed, group->key_ids[i])) {
        keys.push_back(group->keys[i].id);
      }
    }
    std::vector<ScanKeyDomain> sources(keys.size());
    EachDistinctValues(*group->input, keys, sources);
    int64_t rows = 1;
    for (const auto& source : sources) {
      // An outer join in the group's input can supply NULL even for a non-nullable scan key.
      const auto values = source.max_values.value_or(ceiling);
      rows = product(rows, values >= 0 && values < ceiling ? values + 1 : ceiling);
    }
    return rows;
  }
  if (const auto* project = std::get_if<ProjectNode>(node.get())) {
    return OrderedRows(project->input, mapped(project->ids, project->columns, project->constants),
                       ceiling, trace);
  }
  if (const auto* filter = std::get_if<FilterNode>(node.get())) {
    return OrderedRows(filter->input, fixed, ceiling, trace);
  }
  if (const auto* compute = std::get_if<ComputeNode>(node.get())) {
    return OrderedRows(compute->input, fixed, ceiling, trace);
  }
  if (const auto* compound = std::get_if<UnionAllNode>(node.get())) {
    int64_t rows = 0;
    for (std::size_t i = 0; i < compound->inputs.size() && rows < ceiling; ++i) {
      rows += std::min(ceiling - rows,
                       OrderedRows(compound->inputs[i], mapped(compound->ids, compound->columns[i]),
                                   ceiling, trace));
    }
    return rows;
  }
  if (const auto* scan = std::get_if<ScanNode>(node.get()); scan != nullptr && scan->table) {
    const auto rows = scan->table->exact_row_count();
    return rows && *rows >= 0 ? std::min(ceiling, *rows) : ceiling;
  }
  return ceiling;
}

}  // namespace

// The guard retains the final projection as well as the producers. A finite LIMIT bounds its
// rows directly. Without one, require a bounded fixed-width result. Variable data in a top-N
// and the allocator's actual buffers still have to pass the runtime cap.
bool FitsSharedOrderedOutput(const LogicalPlan& plan, PlannerTrace* trace) {
  const auto& output = std::get<ProjectNode>(*plan.root);
  const auto* limit = std::get_if<LimitNode>(output.input.get());
  const auto limit_rows = limit != nullptr ? limit->limit : std::nullopt;
  const std::optional<Constant> no_constant;
  int64_t width = sizeof(std::shared_ptr<arrow::RecordBatch>);  // at most one batch per row
  const auto verdict = [&](bool fits, std::string_view reason, int64_t rows = -1) {
    if (trace != nullptr && trace->WantsDecision("ordered_output")) {
      trace->Decision("sharing", "ordered_output",
                      fits ? TraceOutcome::kApplied : TraceOutcome::kRejected, reason,
                      {{"node_id", trace->NodeId(plan.root)},
                       {"limited", limit_rows.has_value()},
                       {"width", width},
                       {"byte_cap", kMaxSharedResultBytes},
                       {"row_cap", kMaxSharedResultBytes / width},
                       {"bounded_rows", rows}});
    }
    return fits;
  };
  for (std::size_t i = 0; i < output.columns.size(); ++i) {
    const auto& constant = output.constants.empty() ? no_constant : output.constants[i];
    auto bytes = FixedBytes(constant.has_value() ? constant->type : output.columns[i].type);
    if (bytes == 0) {
      if (!constant.has_value() && !limit_rows.has_value()) {
        return verdict(false, "unbounded_variable_width");
      }
      const auto* text =
          constant.has_value() ? std::get_if<std::string>(&constant->value) : nullptr;
      bytes = 2 * sizeof(int32_t);  // even a one-row string array stores both offsets
      if (text != nullptr) {
        bytes += std::ssize(*text);
      }
    }
    width += bytes + 1;  // validity
    if (width > kMaxSharedResultBytes) {
      return verdict(false, "row_too_wide");
    }
  }
  const auto max_rows = kMaxSharedResultBytes / width;
  if (limit_rows && *limit_rows <= max_rows) {
    return verdict(true, "limit_fits");
  }
  const auto& sort = std::get<SortNode>(*(limit != nullptr ? limit->input : output.input));
  const auto rows = OrderedRows(sort.input, {}, max_rows + 1, trace);
  return verdict(rows <= max_rows, rows <= max_rows ? "bound_fits" : "row_budget", rows);
}

namespace {

class FilteredGroups {
 public:
  FilteredGroups(const LogicalPlan* ordered_join, bool exact, PlannerTrace* trace)
      : ordered_join_(ordered_join), exact_(exact), trace_(trace) {}

  void Collect(const LogicalNodePtr& node, const Origins& origins) {
    const auto* group = std::get_if<GroupAggregateNode>(node.get());
    if (group == nullptr || group->keys.empty() || group->keys.size() > kMaxPredicateDomainKeys ||
        group->key_ids.size() != group->keys.size() || candidates_.contains(node.get()) ||
        !std::ranges::all_of(group->keys, [](const auto& key) {
          return key.id != kNoColumnId && FixedBytes(key.type) > 0 &&
                 key.type != LogicalType::kDouble;
        })) {
      if (group != nullptr && trace_ != nullptr) {
        Candidate(node, false,
                  candidates_.contains(node.get()) ? "already_seen" : "unsupported_keys");
      }
      return;
    }
    if (!SupportsStates(node, *group)) {
      Candidate(node, false, "unsupported_states");
      return;
    }
    const auto partitions = PartitionsOf(node, *group, trace_);
    if (trace_ != nullptr && partitions.empty()) {
      Candidate(node, false, "no_eligible_partition");
    }
    for (const auto& partition : partitions) {
      // Elide exactly one literal, preserving its type, column origin and path, predicate order,
      // every other filter, and every expression in the input and aggregate.
      KeyMemo memo;
      const auto& key = SubtreeKey(node, origins, memo, partition.equality, trace_);
      if (key.has_value()) {
        auto& bucket = by_key_[*key];
        bucket.push_back(partition);
        candidates_[node.get()].push_back(&bucket);
      }
    }
  }

  std::optional<SharedSubPlan> Select(const LogicalNodePtr& node, const Origins& origins,
                                      const std::unordered_set<const LogicalNode*>& covered) {
    const auto found = candidates_.find(node.get());
    if (found == candidates_.end() || !safe_root_.value_or(true)) {
      return std::nullopt;
    }
    const bool separate = SeparateStates(std::get<GroupAggregateNode>(*node));
    const bool lookup_pair = ordered_join_ != nullptr || separate;
    for (auto* bucket : found->second) {
      auto partitions = std::exchange(*bucket, {});  // try each candidate only once
      if (!covered.empty()) {
        std::erase_if(partitions, [&](const auto& part) { return Overlaps(part.member, covered); });
      }
      if (partitions.size() < 2 || (lookup_pair && partitions.size() != 2)) {
        if (trace_ != nullptr && !partitions.empty()) {
          Candidate(node, false, "reader_count", partitions.size());
        }
        continue;
      }
      PartitionReaders values;
      std::vector<LogicalNodePtr> members;
      for (const auto& part : partitions) {
        ++values[std::get<Int128>(part.equality->constant.value)];
        if (values.size() > kMaxSharedFilterValues) {
          break;
        }
        members.push_back(part.member);
      }
      if (values.size() < 2 || values.size() > kMaxSharedFilterValues) {
        Candidate(node, false, "value_count", partitions.size(), values.size());
        continue;
      }
      const auto rows = InputRows(*members.front()).value_or(-1);
      if (rows < kMinSharedRows) {
        Candidate(node, false, "insufficient_rows", partitions.size(), values.size(), rows);
        continue;
      }
      auto group = GroupOf(std::move(members), origins, trace_);
      if (!group) {
        continue;
      }
      const auto& widest = partitions[group->widest];
      if (!WorthSharingPartitions(widest, values, lookup_pair, trace_)) {
        continue;
      }
      if (ordered_join_ != nullptr) {
        // A hand-built plan can carry stale slots or malformed maps. Verify all reader paths
        // once, after finding a pair whose scan is actually worth sharing.
        if (!safe_root_.has_value()) {
          safe_root_ =
              !PositionMismatch(*ordered_join_) && FitsSharedOrderedOutput(*ordered_join_, trace_);
        }
        if (!*safe_root_) {
          Candidate(node, false, "unsafe_ordered_output", partitions.size(), values.size(), rows);
          return std::nullopt;
        }
      }
      group->separate_partition_states = separate;
      group->combined_producer =
          WithPartitions(widest.member, widest.equality, values, group->widens_join_build);
      for (const auto& part : partitions) {
        const auto& aggregate = std::get<GroupAggregateNode>(*part.member);
        Predicate reader = *part.equality;
        reader.column = aggregate.keys[part.key];
        reader.column->id = aggregate.key_ids[part.key];
        reader.column->index = Narrow<int>(part.key);
        group->reader_predicates.push_back(std::move(reader));
      }
      Candidate(widest.member, true, "combined", partitions.size(), values.size(), rows);
      return group;
    }
    return std::nullopt;
  }

 private:
  // Deferred dimension joins can contain both exact and floating branches. Only the
  // latter need one accumulation and merge order per reader of the shared scan.
  bool SeparateStates(const GroupAggregateNode& group) const {
    if (ordered_join_ != nullptr) {
      return !exact_;
    }
    return std::ranges::any_of(group.aggregates,
                               [](const auto& call) { return call.type == LogicalType::kDouble; });
  }

  bool SupportsStates(const LogicalNodePtr& node, const GroupAggregateNode& group) const {
    if (SeparateStates(group)) {
      return CanSeparateStates(node, group, trace_);
    }
    if (ordered_join_ != nullptr) {
      return CanCombineExactPartitions(node, group, trace_);
    }
    return std::ranges::all_of(group.aggregates, [](const auto& call) {
      return FixedBytes(call.type) > 0 &&
             (call.kind == AggKind::kCountStar || call.kind == AggKind::kCount ||
              call.kind == AggKind::kSum || call.kind == AggKind::kMin ||
              call.kind == AggKind::kMax);
    });
  }

  void Candidate(const LogicalNodePtr& node, bool accepted, std::string_view reason,
                 std::size_t readers = 0, std::size_t values = 0, int64_t rows = -1) const {
    if (trace_ != nullptr && trace_->WantsDecision("partition_candidate")) {
      trace_->Decision("sharing", "partition_candidate",
                       accepted ? TraceOutcome::kApplied : TraceOutcome::kRejected, reason,
                       {{"node_id", trace_->NodeId(node)},
                        {"readers", readers},
                        {"observed_values", values},
                        {"max_values", kMaxSharedFilterValues},
                        {"input_rows", rows},
                        {"min_rows", kMinSharedRows},
                        {"ordered", ordered_join_ != nullptr},
                        {"exact", exact_}});
    }
  }

  const LogicalPlan* ordered_join_;
  bool exact_;
  PlannerTrace* trace_;
  std::optional<bool> safe_root_;
  using Bucket = std::vector<GroupPartition>;
  // Bucket addresses survive rehashing, and a member need not store another copy of the
  // whole subtree fingerprint for each possible partition.
  std::unordered_map<std::string, Bucket> by_key_;
  std::unordered_map<const LogicalNode*, std::vector<Bucket*>> candidates_;
};

enum class SharingMode { kStructural, kIndependent, kSeparateStates, kDeferredDimension };

std::vector<SharedSubPlan> FindSharedSubPlans(
    const LogicalPlan& plan, SharingMode mode,
    std::span<const LogicalNodePtr> accepted_members = {}, bool share_windows = true,
    std::vector<SharedSubPlan>* deferred_windows = nullptr, PlannerTrace* trace = nullptr) {
  if (plan.root == nullptr) {
    return {};
  }
  Origins origins;
  origins.Walk(plan.root);
  KeyMemo memo;
  const bool executable = mode != SharingMode::kStructural;
  if (origins.has_window() && (!executable || !share_windows)) {
    ExcludeWindows(plan.root, memo, trace);
  }
  const bool share_filtered_groups = mode == SharingMode::kDeferredDimension;
  const auto* fully_ordered =
      mode == SharingMode::kSeparateStates ? FullyOrderedJoin(plan) : nullptr;
  const bool exact_partitions = mode == SharingMode::kSeparateStates && fully_ordered == nullptr &&
                                SharedPartitionTopN(plan, trace).has_value();
  const auto* order = fully_ordered;
  if (exact_partitions) {
    const auto& project = std::get<ProjectNode>(*plan.root);
    const auto& limit = std::get<LimitNode>(*project.input);
    order = std::get_if<SortNode>(limit.input.get());
  }
  FilteredGroups filtered(order != nullptr ? &plan : nullptr, exact_partitions, trace);
  const auto joined_inputs = mode == SharingMode::kSeparateStates
                                 ? JoinedAggregateInputs(plan)
                                 : std::unordered_set<const LogicalNode*>{};
  // A representative is local to this traversal. Never export the canonical key:
  // it contains expressions and private literal values.
  const bool collecting = trace != nullptr && trace->WantsDecision("collect");
  const auto record = [&](const LogicalNodePtr& node, TraceOutcome outcome, std::string_view reason,
                          const LogicalNodePtr& representative = {}, std::size_t members = 0) {
    if (collecting) {
      trace->Decision("sharing", "collect", outcome, reason,
                      {{"node_id", trace->NodeId(node)},
                       {"mode", std::to_underlying(mode)},
                       {"representative", trace->NodeId(representative)},
                       {"members", members}});
    }
  };
  if (trace != nullptr && trace->WantsDecision("discovery")) {
    trace->Decision("sharing", "discovery", TraceOutcome::kApplied, "begin",
                    {{"node_id", trace->NodeId(plan.root)},
                     {"mode", std::to_underlying(mode)},
                     {"windows", executable && share_windows},
                     {"accepted", accepted_members.size()},
                     {"ordered", fully_ordered != nullptr},
                     {"exact", exact_partitions}});
  }
  std::unordered_set<const LogicalNode*> covered;
  for (const auto& member : accepted_members) {
    record(member, TraceOutcome::kSkipped, "already_selected");
    Cover(member, covered);
  }

  // Every candidate sub-tree by key, in the order a walk from the root meets it. A node that
  // appears twice as the same pointer is already shared and is counted once.
  std::unordered_map<std::string, std::vector<LogicalNodePtr>> by_key;
  const auto collect = [&](const auto& self, const LogicalNodePtr& node,
                           bool discover_partitions) -> void {
    if (node == nullptr) {
      return;
    }
    if (const auto* limit = std::get_if<LimitNode>(node.get());
        executable && limit != nullptr && limit->limit.has_value() &&
        (*limit->limit == 0 || std::get_if<SortNode>(limit->input.get()) == nullptr)) {
      // A streaming LIMIT can omit whole UNION ALL branches or stop between their batches.
      // Preparing a producer here would open scans the limit may skip. Replacing it with a
      // scan could also make a consumer evaluate a whole part before yielding its first batch.
      // A positive LIMIT on a Sort consumes its input for top-N; OFFSET alone drains its input.
      record(node, TraceOutcome::kSkipped, *limit->limit == 0 ? "zero_limit" : "streaming_limit");
      Cover(node, covered);
      return;
    }
    discover_partitions |= order != nullptr && node == order->input;
    if (const std::optional<std::string>& key = SubtreeKey(node, origins, memo, nullptr, trace);
        key.has_value()) {
      if (discover_partitions) {
        filtered.Collect(node, origins);
      }
      std::vector<LogicalNodePtr>& members = by_key[*key];
      if (std::ranges::none_of(
              members, [&node](const LogicalNodePtr& m) { return m.get() == node.get(); })) {
        members.push_back(node);
        if (collecting) {
          record(node, TraceOutcome::kApplied, members.size() == 1 ? "first" : "equivalent",
                 members.front(), members.size());
        }
      } else {
        record(node, TraceOutcome::kSkipped, "same_node", members.front(), members.size());
      }
    }
    // Keep the structural report's compound boundary. Physical planning can share an eligible
    // branch now that a shared build can fall back to recomputation (ADR 0037, PF5).
    if (!executable && (std::holds_alternative<UnionAllNode>(*node) ||
                        std::holds_alternative<SetOperationNode>(*node))) {
      record(node, TraceOutcome::kSkipped, "compound_boundary");
      return;
    }
    // The first grouped node in each deferred dimension branch is its verified fact partial.
    // Deeper groups can feed an order-sensitive computation even when the final sort is complete.
    const auto* grouped = std::get_if<GroupAggregateNode>(node.get());
    const bool descend =
        discover_partitions &&
        (order != nullptr ? NonemptyRequiresInputs(*node) : grouped == nullptr) &&
        (!exact_partitions || grouped == nullptr || CanDiscoverBelowRollup(node, *grouped, trace));
    if (collecting && discover_partitions && !descend) {
      record(node, TraceOutcome::kSkipped,
             order == nullptr ? "fact_partial" : "partition_boundary");
    }
    for (const LogicalNodePtr& input : InputsOf(*node)) {
      self(self, input, descend);
    }
  };
  collect(collect, plan.root, share_filtered_groups);

  // Maximal groups only: where a sub-tree repeats so does everything inside it, and the outermost
  // is the one a later item would materialise. A pre-order walk that stops descending at a member
  // reports exactly those, in the order the plan meets them.
  std::vector<SharedSubPlan> out;
  std::set<std::string> reported;
  int remaining = kSharingEstimateBudget;
  const auto selection = [&](const LogicalNodePtr& node, TraceOutcome outcome,
                             std::string_view reason, const SharedSubPlan* group = nullptr) {
    if (trace != nullptr && trace->WantsDecision("select_producer")) {
      const auto producer = group == nullptr ? 0
                                             : trace->NodeId(group->combined_producer
                                                                 ? group->combined_producer
                                                                 : group->members[group->widest]);
      trace->Decision("sharing", "select_producer", outcome, reason,
                      {{"node_id", trace->NodeId(node)},
                       {"mode", std::to_underlying(mode)},
                       {"producer", producer},
                       {"members", group ? group->members.size() : 0},
                       {"combined", group && group->combined_producer != nullptr},
                       {"remaining", remaining}});
    }
  };
  const std::function<void(const LogicalNodePtr&)> emit = [&](const LogicalNodePtr& node) {
    if (node == nullptr) {
      return;
    }
    if (covered.contains(node.get())) {
      record(node, TraceOutcome::kSkipped, "covered");
      return;
    }
    if (share_filtered_groups || order != nullptr) {
      if (auto group = filtered.Select(node, origins, covered)) {
        selection(node, TraceOutcome::kApplied, "combined_partitions", &*group);
        for (const auto& member : group->members) {
          Cover(member, covered);
        }
        out.push_back(std::move(*group));
        return;
      }
    }
    const std::optional<std::string>& key = SubtreeKey(node, origins, memo, nullptr, trace);
    if (key.has_value() && by_key[*key].size() > 1) {
      if (reported.insert(*key).second) {
        auto members = by_key[*key];
        if (executable && !covered.empty()) {
          std::erase_if(members, [&](const auto& member) {
            const bool overlaps = Overlaps(member, covered);
            if (overlaps) {
              record(member, TraceOutcome::kRejected, "overlap");
            }
            return overlaps;
          });
        }
        auto group = GroupOf(std::move(members), origins, trace);
        if (group.has_value()) {
          group->joined_input = !joined_inputs.empty() &&
                                std::ranges::all_of(group->members,
                                                    [&](const auto& member) {
                                                      return joined_inputs.contains(member.get());
                                                    }) &&
                                FitsSharedJoin(*group, {}, trace);
        }
        const auto eligible = [&] {
          if (!group) {
            selection(node, TraceOutcome::kRejected, "no_mapping");
            return false;
          }
          if (!executable) {
            selection(node, TraceOutcome::kApplied, "structural", &*group);
            return true;
          }
          const bool fits = WorthSharingResult(
              *group, remaining,
              mode == SharingMode::kSeparateStates ? &group->require_unique_join_build : nullptr,
              &group->window_result, trace);
          if (group->window_result) {
            if (!fits && deferred_windows != nullptr && std::holds_alternative<WindowNode>(*node)) {
              const auto& widest = group->members[group->widest];
              if (InputRows(*widest).value_or(0) >= kMinSharedRows) {
                group->window_bytes_per_row = SharedAggregateSize(widest)->fixed_row_bytes;
                deferred_windows->push_back(*group);
                selection(node, TraceOutcome::kSkipped, "deferred_window", &*group);
                return false;
              }
            }
            selection(node, fits ? TraceOutcome::kApplied : TraceOutcome::kRejected,
                      fits ? "window" : "window_budget", &*group);
            return fits;
          }
          const auto& widest = group->members[group->widest];
          if (origins.has_window() && ContainsWindow(*widest)) {
            selection(node, TraceOutcome::kRejected, "nested_window", &*group);
            return false;
          }
          if (fits) {
            selection(node, TraceOutcome::kApplied, "aggregate", &*group);
            return true;
          }
          if (WorthSharingCompound(widest, trace)) {
            selection(node, TraceOutcome::kApplied, "compound", &*group);
            return true;
          }
          selection(node, group->joined_input ? TraceOutcome::kApplied : TraceOutcome::kRejected,
                    group->joined_input ? "joined_input" : "no_strategy", &*group);
          return group->joined_input;
        };
        if (eligible()) {
          if (executable) {
            for (const LogicalNodePtr& member : group->members) {
              Cover(member, covered);
            }
          }
          out.push_back(std::move(*group));
        }
      }
      // This occurrence might contain a previously selected member. Other occurrences of the
      // same key can still form a group, while its own uncovered children remain candidates.
      if (!executable || covered.contains(node.get())) {
        return;
      }
    }
    if (key && collecting && by_key[*key].size() == 1) {
      record(node, TraceOutcome::kSkipped, "no_match", node, 1);
    }
    // Match the structural report's discovery boundary.
    if (!executable && (std::holds_alternative<UnionAllNode>(*node) ||
                        std::holds_alternative<SetOperationNode>(*node))) {
      return;
    }
    for (const LogicalNodePtr& input : InputsOf(*node)) {
      emit(input);
    }
  };
  emit(plan.root);
  if (mode == SharingMode::kSeparateStates && !out.empty() &&
      std::ranges::none_of(out, [](const auto& group) {
        return group.combined_producer != nullptr || group.joined_input;
      })) {
    if (auto group = SharedTopNBuild(plan, origins, memo, out, trace)) {
      selection(plan.root, TraceOutcome::kApplied, "topn_build", &*group);
      out.push_back(std::move(*group));
    }
  } else if (mode == SharingMode::kSeparateStates && trace != nullptr &&
             trace->WantsDecision("topn_build")) {
    trace->Decision("sharing", "topn_build", TraceOutcome::kSkipped,
                    out.empty() ? "no_dependency" : "existing_guard",
                    {{"node_id", trace->NodeId(plan.root)}, {"groups", out.size()}});
  }
  if (trace != nullptr && trace->WantsDecision("discovery")) {
    trace->Decision("sharing", "discovery", TraceOutcome::kApplied, "complete",
                    {{"node_id", trace->NodeId(plan.root)},
                     {"mode", std::to_underlying(mode)},
                     {"keys", by_key.size()},
                     {"groups", out.size()},
                     {"remaining", remaining}});
  }
  return out;
}

}  // namespace

std::optional<std::vector<int>> GroupedBuildColumns(const JoinNode& parent,
                                                    std::span<const AggregateCall> scalar) {
  // The hash build stores batches in join partition order. A consumer that sees
  // group order could produce a different answer on a memory retry.
  if (scalar.empty() || !std::ranges::all_of(scalar, CanReadSharedJoin)) {
    return std::nullopt;
  }
  const bool left = parent.build == BuildSide::kLeft;
  const auto* lookup = std::get_if<JoinNode>((left ? parent.left : parent.right).get());
  const auto plain = [](const JoinNode& join) {
    return join.kind == JoinKind::kInner && PlainMembershipKey(join) &&
           join.outer_key_restriction == JoinNode::Restriction::kNone;
  };
  if (lookup == nullptr || lookup->build != BuildSide::kRight || !plain(parent) ||
      !plain(*lookup)) {
    return std::nullopt;
  }
  const auto& key = parent.keys.front();
  const auto& build = left ? key.left : key.right;
  const auto& restriction = lookup->keys.front();
  const auto* fact = std::get_if<ScanNode>(lookup->left.get());
  if (fact == nullptr || !fact->table || !IsInteger(build.type) ||
      build.type == LogicalType::kHugeInt || build.type != restriction.left.type ||
      (build.id != restriction.left.id && build.id != restriction.right.id)) {
    return std::nullopt;
  }
  const auto* group =
      GroupedBuildProbe(left ? parent.right : parent.left, left ? key.right : key.left);
  const auto* scan = group == nullptr ? nullptr : std::get_if<ScanNode>(group->input.get());
  if (scan == nullptr || scan->table != fact->table ||
      !HasResolvedPositions(std::make_shared<const LogicalNode>(parent))) {
    return std::nullopt;
  }

  // An ordinary inner lookup with unique build keys keeps every row of a matching group
  // exactly once. Either equal key may survive pruning. All other fields must come from
  // the same scan occurrence, even if the lookup itself is a self join.
  std::vector<int> columns;
  columns.reserve(scan->fields.size());
  for (std::size_t i = 0; i < scan->fields.size(); ++i) {
    const auto at = std::ranges::find(fact->fields, scan->fields[i]);
    if (at == fact->fields.end()) {
      return std::nullopt;
    }
    const int position = Narrow<int>(at - fact->fields.begin());
    if (scan->ids[i] == group->keys.front().id) {
      if (position != restriction.left.index) {
        return std::nullopt;
      }
      columns.push_back(build.index);
    } else {
      columns.push_back(position);
    }
  }
  return columns;
}

bool CanReuseMembershipBuild(const JoinNode& parent) {
  const bool left = parent.build == BuildSide::kLeft;
  const auto& build = left ? parent.left : parent.right;
  const auto& probe = left ? parent.right : parent.left;
  const auto* group = std::get_if<GroupAggregateNode>(probe.get());
  const bool preserved = left && parent.kind == JoinKind::kLeft;
  if (group == nullptr || (!preserved && parent.kind != JoinKind::kInner) ||
      !PlainMembershipKey(parent)) {
    return false;
  }
  const auto* semi = std::get_if<JoinNode>(group->input.get());
  if (semi == nullptr || semi->kind != JoinKind::kSemi || semi->build != BuildSide::kRight ||
      !PlainMembershipKey(*semi) || group->keys.size() != 1 || group->key_ids.size() != 1) {
    return false;
  }
  using Restriction = JoinNode::Restriction;
  if (preserved) {
    if (semi->outer_key_restriction != Restriction::kExact || group->aggregates.empty() ||
        !std::ranges::all_of(group->aggregates, IsPlainCount)) {
      return false;
    }
  } else if ((semi->outer_key_restriction != Restriction::kSafe &&
              semi->outer_key_restriction != Restriction::kGuarded) ||
             !std::ranges::all_of(group->aggregates, CanReadSharedJoin)) {
    return false;
  }
  const auto& key = parent.keys.front();
  const auto& lookup = left ? key.left : key.right;
  const auto& grouped = left ? key.right : key.left;
  const auto& restriction = semi->keys.front();
  if (!IsInteger(lookup.type) || grouped.id != group->key_ids.front() ||
      grouped.type != group->keys.front().type || group->keys.front().id != restriction.left.id ||
      grouped.type != restriction.left.type) {
    return false;
  }
  // The matcher uses column IDs, while the actual hash tables use positions.
  // Require them to agree before following aliases or comparing the builds.
  if (!HasResolvedPositions(std::make_shared<const LogicalNode>(parent))) {
    return false;
  }
  MembershipColumns columns;
  return columns.Match(build, semi->right) && columns.Same(lookup, restriction.right);
}

std::optional<SharedPartitionOrder> SharedPartitionTopN(const LogicalPlan& plan,
                                                        PlannerTrace* trace) {
  const auto* output = std::get_if<ProjectNode>(plan.root.get());
  const auto* limit = output == nullptr ? nullptr : std::get_if<LimitNode>(output->input.get());
  const auto reject = [&](std::string_view reason, std::size_t checked = 0) {
    if (trace != nullptr && trace->WantsDecision("partition_order")) {
      trace->Decision("sharing", "partition_order", TraceOutcome::kRejected, reason,
                      {{"node_id", trace->NodeId(plan.root)}, {"checked_keys", checked}});
    }
    return std::nullopt;
  };
  if (limit == nullptr || !limit->limit || *limit->limit <= 0) {
    return reject("no_positive_limit");
  }
  if (*limit->limit >= std::numeric_limits<int64_t>::max() || limit->offset != 0) {
    return reject(limit->offset != 0 ? "offset" : "no_extra_row");
  }
  const auto* sort = std::get_if<SortNode>(limit->input.get());
  if (sort == nullptr || sort->keys.empty()) {
    return reject("missing_sort_keys");
  }
  if (std::get_if<JoinNode>(sort->input.get()) == nullptr) {
    return reject("not_join");
  }
  if (!output->constants.empty() && output->constants.size() != output->columns.size()) {
    return reject("constant_layout");
  }
  SharedPartitionOrder order{.limit = *limit->limit, .keys = {}};
  for (const auto& key : sort->keys) {
    // Scalar equality agrees with sort equality on the supported types, including NULL peers.
    if (!IsInteger(key.column.type) && key.column.type != LogicalType::kVarchar &&
        key.column.type != LogicalType::kDate) {
      return reject("unsupported_key_type", order.keys.size());
    }
    const auto column = std::ranges::find(output->columns, key.column.id, &BoundColumn::id);
    if (column == output->columns.end() || key.column.id == kNoColumnId) {
      return reject("key_not_projected", order.keys.size());
    }
    const auto index = Narrow<std::size_t>(column - output->columns.begin());
    if (column->type != key.column.type ||
        (!output->constants.empty() && output->constants[index])) {
      return reject("key_not_preserved", order.keys.size());
    }
    order.keys.push_back(Narrow<int>(index));
  }
  if (trace != nullptr && trace->WantsDecision("partition_order")) {
    trace->Decision("sharing", "partition_order", TraceOutcome::kApplied, "verify_boundary",
                    {{"node_id", trace->NodeId(plan.root)}, {"checked_keys", order.keys.size()}});
  }
  return order;
}

std::vector<SharedSubPlan> SharedSubPlans(const LogicalPlan& plan, PlannerTrace* trace) {
  return FindSharedSubPlans(plan, SharingMode::kStructural, {}, false, nullptr, trace);
}

std::vector<SharedSubPlan> MaterializableSubPlans(const LogicalPlan& plan,
                                                  bool share_filtered_groups,
                                                  std::vector<SharedSubPlan>* deferred_windows,
                                                  PlannerTrace* trace) {
  return FindSharedSubPlans(
      plan, share_filtered_groups ? SharingMode::kDeferredDimension : SharingMode::kSeparateStates,
      {}, true, deferred_windows, trace);
}

std::vector<SharedSubPlan> MaterializableIndependentSubPlans(
    const LogicalPlan& plan, std::span<const LogicalNodePtr> accepted_members, bool share_windows,
    PlannerTrace* trace) {
  return FindSharedSubPlans(plan, SharingMode::kIndependent, accepted_members, share_windows,
                            nullptr, trace);
}

}  // namespace antb1::plan
