#include "aggregate_placement.h"

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <memory>
#include <optional>
#include <ranges>
#include <string_view>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <variant>
#include <vector>

#include "antb1/common/int128.h"
#include "antb1/common/narrow.h"
#include "antb1/plan/logical_plan.h"
#include "antb1/plan/optimizer.h"
#include "antb1/plan/planner_trace.h"

#include "arithmetic_rewrite.h"
#include "compute_safety.h"
#include "join_region.h"
#include "join_statistics.h"
#include "logical_plan_internal.h"
#include "predicate_domain.h"
#include "strictness.h"

namespace antb1::plan {
namespace {

using IdSet = std::unordered_set<ColumnId>;

// The ids of a node's output, as a set.
IdSet OutputSet(const LogicalNode& node) {
  const std::vector<ColumnId> ids = OutputIds(node);
  return {ids.begin(), ids.end()};
}

// What sits between a grouped aggregate and the join it reads: the join itself, and the expression
// each Compute on the way appends, so that an aggregate over a computed column can be resolved to
// the columns that computed it.
struct Below {
  LogicalNodePtr node;             // the join, to name in a placement
  const JoinNode* join = nullptr;  // the same node, read
  std::unordered_map<ColumnId, const Expr*> computed;
  // The nodes from the aggregate's input down to `node`, outermost first and `node` last. One
  // element is the shape ADR 0032 shipped; more is the chain this walks. The rewrite rebuilds them
  // over the join it has spliced a partial into, which is why they are kept and not just counted.
  std::vector<LogicalNodePtr> path;
  std::size_t joins = 0;  // joins on the path, `node` included: 1 is the join the aggregate reads
};

// Every join a grouped aggregate could be computed below, nearest first: the one it reads, then the
// one that join's aggregated side reads, and so on. Descends through Computes, collecting what each
// appends, so that an aggregate over a computed column resolves to the columns that computed it.
//
// `aggregated` says which input to descend into, and only the caller can answer it -- the side is
// the one carrying every aggregate call's argument, which is decided per join. So this yields a
// candidate and is asked where to go next.
template <class F>
void EachBelowAggregate(const LogicalNodePtr& aggregate, bool after_search, const F& candidate,
                        PlannerTrace* trace = nullptr) {
  Below out;
  LogicalNodePtr node = std::get<GroupAggregateNode>(*aggregate).input;
  const bool observe = trace != nullptr && trace->WantsDecision("partial_path");
  const auto path = [&](TraceOutcome outcome, std::string_view reason) {
    if (observe) {
      trace->Decision("placement", "partial_path", outcome, reason,
                      {{"node_id", trace->NodeId(node)},
                       {"aggregate_id", trace->NodeId(aggregate)},
                       {"operator", node->index()},
                       {"joins_down", out.joins},
                       {"after_search", after_search}});
    }
  };
  while (node != nullptr) {
    if (const auto* join = std::get_if<JoinNode>(node.get())) {
      ++out.joins;
      if (after_search && GuardedJoin(*join)) {
        path(TraceOutcome::kRejected, "guarded_join");
        return;
      }
      out.node = node;
      out.join = join;
      out.path.push_back(node);
      const std::optional<bool> left = candidate(out);
      if (!left.has_value() || join->left == nullptr || join->right == nullptr) {
        path(TraceOutcome::kRejected, "illegal_join");
        return;  // the candidate was refused, and a deeper one reads through it
      }
      path(TraceOutcome::kApplied, *left ? "descend_left" : "descend_right");
      node = *left ? join->left : join->right;
      continue;
    }
    // A search winner can restore the old column order with a projection.
    // Everything on this path reads by ID. Only a projection that defines
    // no new IDs or constants can disappear with the partial's old inputs.
    if (const auto* project = DirectProject(node);
        after_search && project != nullptr &&
        std::ranges::equal(project->columns, project->ids, {}, &BoundColumn::id)) {
      path(TraceOutcome::kApplied, "id_projection");
      out.path.push_back(node);
      node = project->input;
      continue;
    }
    const auto* compute = std::get_if<ComputeNode>(node.get());
    if (compute == nullptr) {
      if (observe) {
        if (std::holds_alternative<FilterNode>(*node)) {
          path(TraceOutcome::kRejected, "filter");
        } else if (std::holds_alternative<ProjectNode>(*node)) {
          path(TraceOutcome::kRejected, "projection");
        } else {
          // A terminal input or a boundary such as UNION ALL. NodeName is a fixed label.
          path(TraceOutcome::kSkipped, NodeName(*node));
        }
      }
      return;  // a Filter removes rows, a Project moves ids: neither travels yet
    }
    path(TraceOutcome::kApplied, "compute");
    for (std::size_t i = 0; i < compute->ids.size() && i < compute->exprs.size(); ++i) {
      out.computed.emplace(compute->ids[i], compute->exprs[i].get());
    }
    out.path.push_back(node);
    node = compute->input;
  }
}

// Which side of the join a column belongs to, resolving a computed column to the columns it reads.
//
// kLeft or kRight when every one of them is on that side. **kAbove when none of them is on
// either**, which a column introduced above this join is -- the chain of candidates reaches joins
// that a grouping column of the aggregate is not below at all, and such a column is simply not
// pre-grouped by. nullopt when the column reads both sides, or is computed from an expression this
// cannot resolve: those separate rows no pre-grouping of one input can.
enum class Side : std::uint8_t { kLeft, kRight, kAbove };

// The columns of the join's output that `id` reads: itself, or -- where a Compute between the two
// positions defines it -- the columns its expression reads. Empty when nothing is resolvable, which
// a constant expression and a column of a second Compute layer both are.
std::vector<ColumnId> Reads(ColumnId id, const Below& below) {
  std::vector<ColumnId> out;
  if (const auto found = below.computed.find(id); found != below.computed.end()) {
    CollectColumnIds(*found->second, out);
    return out;
  }
  out.push_back(id);
  return out;
}

struct ColumnSides {
  bool left = false;
  bool right = false;
  bool above = false;

  // Constants name no side. A mix of sides or of a side and a column from above
  // cannot be separated by pre-grouping just one input.
  [[nodiscard]] std::optional<Side> Resolve() const {
    if (above && !left && !right) {
      return Side::kAbove;
    }
    if (above || left == right) {
      return std::nullopt;
    }
    return left ? Side::kLeft : Side::kRight;
  }
};

ColumnSides SidesOf(ColumnId id, const Below& below, const IdSet& left, const IdSet& right) {
  ColumnSides sides;
  for (const ColumnId read : Reads(id, below)) {
    // A computed column may read another computed column, which this does not follow: it resolves
    // one layer, which is what an aggregate over an arithmetic expression of table columns needs.
    if (left.contains(read)) {
      sides.left = true;
    } else if (right.contains(read)) {
      sides.right = true;
    } else {
      sides.above = true;
    }
  }
  return sides;
}

// Whether the exchange can split this call into a partial and a final (ADR 0032's condition 2).
// The same classification ADR 0014's two-level aggregation already makes for its merge, and for the
// same reason: a call that cannot be merged out of order cannot be computed in two places either.
bool Decomposable(AggKind kind) {
  switch (kind) {
    case AggKind::kCountStar:
    case AggKind::kCount:
    case AggKind::kSum:
    case AggKind::kMin:
    case AggKind::kMax:
    case AggKind::kAvg:        // as a (SUM, COUNT) pair, divided above the join
    case AggKind::kSumCounts:  // a sum of counts is itself one, being associative
      return true;
    case AggKind::kCountDistinct:
    // The variance family's merge (Chan's combine) is order-dependent DOUBLE arithmetic, and a
    // partial of it would have to carry three values (ADR 0037's AG2).
    case AggKind::kStddevSamp:
    case AggKind::kStddevPop:
    case AggKind::kVarSamp:
    case AggKind::kVarPop:
    // A partial below a join would collapse or multiply the very rows it must count; and it is
    // never grouped anyway.
    case AggKind::kSingleValue:
      return false;
  }
  return false;
}

// A join whose output holds both inputs' columns and whose keys the exchange can group by.
bool Exchangeable(const JoinNode& join) {
  if (join.keys.empty()) {
    return false;
  }
  // A residual decides which pairs match on something other than the keys, and the pre-grouping
  // destroys exactly what it reads: a partial would aggregate the rows the residual rejects, over
  // columns no longer there to reject them by, and no final step can take that back. ADR 0032's
  // condition 4 asks for an equi-join on the grouped columns and this is the rest of that ask. A
  // residual reading only the side that is NOT aggregated would be safe, since it then filters the
  // other input's rows and the partials it matches are whole; admitting that wants its own test.
  if (!join.residual.empty()) {
    return false;
  }
  // Both inputs' columns, so an aggregate can read either side (inner and left joins). A filter of
  // the left input is refused, and the reason is conservatism rather than illegality: the right
  // input's columns are not output, so no aggregate can read that side -- but a placement on the
  // LEFT side would be sound, since every row of a group shares the join key, so a group matches
  // entirely or not at all. Neither query ADR 0032 measures has this shape, and admitting it would
  // widen what the gate of item G2 has to classify before anything has asked for it. A one-row join
  // has no keys to group by, and a join that pads its left input is refused until a kind that does
  // exists and is measured (ADR 0037's OJ2).
  const JoinKindTraits traits = Traits(join.kind);
  return traits.outputs_right && !traits.one_row && !traits.pads_left && !traits.single_match;
}

// The per-row cost of grouping by one column, coarsely: what a hash table hashes, compares and
// stores for it. A VARCHAR costs far more than the pointer and length a row holds -- hashing reads
// its bytes, a collision memcmps them, and the table copies them -- so it is costed well above the
// widest fixed-width type rather than at its handle's size.
constexpr int64_t kVarcharCost = 32;

int64_t GroupingCost(LogicalType type) {
  switch (type.id()) {
    case LogicalType::kBoolean:
      return 1;
    case LogicalType::kSmallInt:
    case LogicalType::kUSmallInt:
      return 2;
    case LogicalType::kInteger:
    case LogicalType::kDate:
      return 4;
    case LogicalType::kBigInt:
    case LogicalType::kDouble:
    case LogicalType::kTimestamp:
      return 8;
    case LogicalType::kHugeInt:
      return 16;
    case LogicalType::kDecimal:  // as ToArrow splits them: decimal64 up to the narrow width
      return type.width() <= LogicalType::kMaxNarrowDecimalWidth ? 8 : 16;
    case LogicalType::kVarchar:
      return kVarcharCost;
  }
  return kVarcharCost;  // an id this does not know, costed as the most expensive one it does
}

// Charge each grouping key once, with enough context to reconcile the two totals in partial_cost.
void TraceGroupingCost(PlannerTrace* trace, const AggregatePlacement& placement, ColumnId column,
                       const LogicalType* type, bool partial, int64_t charge) {
  if (trace == nullptr || !trace->WantsDecision("grouping_width")) {
    return;
  }
  std::string_view reason = partial ? "partial_key" : "final_key";
  if (type == nullptr) {
    reason = "unknown_type";
  }
  trace->Decision("placement", "grouping_width",
                  type == nullptr ? TraceOutcome::kSkipped : TraceOutcome::kApplied, reason,
                  {{"node_id", trace->NodeId(placement.aggregate)},
                   {"join_id", trace->NodeId(placement.join)},
                   {"column", std::to_underlying(column)},
                   {"type", type == nullptr ? -1 : std::to_underlying(type->id())},
                   {"width", type == nullptr ? 0 : type->width()},
                   {"charge", charge}});
}

// The cost of grouping by a set of columns, or std::nullopt where any column's type is not among
// `types` -- which a column computed above the candidate join is. A placement is admitted on this
// quantity, so an unknown must withhold it rather than guess at it.
std::optional<int64_t> GroupingCostOf(const AggregatePlacement& placement,
                                      const std::unordered_map<ColumnId, LogicalType>& types,
                                      PlannerTrace* trace) {
  int64_t total = 0;
  for (const ColumnId column : placement.pre_grouping) {
    const auto found = types.find(column);
    if (found == types.end()) {
      TraceGroupingCost(trace, placement, column, nullptr, true, -1);
      return std::nullopt;
    }
    const auto charge = GroupingCost(found->second);
    TraceGroupingCost(trace, placement, column, &found->second, true, charge);
    total += charge;
  }
  return total;
}

// The gate's thresholds. Deliberately coarse: the quantities they compare are footer estimates,
// and ADR 0032's survey separates its two worthwhile queries from its refusals by an order of
// magnitude on each, not by a few percent.
constexpr int64_t kLargestRows = std::numeric_limits<int64_t>::max();
constexpr int64_t kLeastReduction = 3;     // rows per group, below which the grouping is overhead
constexpr int64_t kLeastKeptPercent = 90;  // of the groups built, surviving the joins above
// Times cheaper per row the pre-grouping must be than the grouping it feeds, for that to carry a
// placement on its own. Between the two placements measured on the query this was added for: the
// one that pays groups by a single BIGINT where the aggregate groups by seven columns including
// three wide strings (23x), and the one above it groups by all but one of those seven (1.2x).
constexpr int64_t kLeastNarrowing = 8;

// Whether the pre-grouping is far cheaper per row than the aggregate's own grouping.
bool MuchNarrower(const AggregatePlacement& placement) {
  return placement.pre_grouping_cost.has_value() && *placement.pre_grouping_cost > 0 &&
         placement.grouping_cost >= *placement.pre_grouping_cost * kLeastNarrowing;
}

// The rows a join outputs: the estimate the binder keeps on the node (the joins its order search
// ranked, and a LEFT JOIN unit's by ADR 0022's rule 3), else one computed the same way rule 3 does:
// the inputs multiplied over the larger of the two key domains, and never below the preserved side
// for an outer join.
std::optional<int64_t> JoinRows(const JoinNode& join, PlannerTrace* trace) {
  if (join.estimate.has_value()) {
    return join.estimate;
  }
  const std::optional<int64_t> left = EstimateRows(*join.left, trace);
  const std::optional<int64_t> right = EstimateRows(*join.right, trace);
  if (!left.has_value() || !right.has_value()) {
    return std::nullopt;
  }
  // The largest domain of any key column, over both inputs: two walks of the plan rather than two
  // a key, which is what asking column by column would cost.
  std::vector<ColumnId> on_left;
  std::vector<ColumnId> on_right;
  on_left.reserve(join.keys.size());
  on_right.reserve(join.keys.size());
  for (const JoinKey& key : join.keys) {
    on_left.push_back(key.left.id);
    on_right.push_back(key.right.id);
  }
  int64_t divisor = 1;
  for (const auto& [node, ids] :
       {std::pair(join.left.get(), &on_left), std::pair(join.right.get(), &on_right)}) {
    for (const std::optional<int64_t>& domain : EachDistinctValues(*node, *ids, {}, trace)) {
      if (domain.has_value()) {
        divisor = std::max(divisor, *domain);
      }
    }
  }
  const int64_t rows =
      Int128ToInt64(Int128{*left} * Int128{*right} / divisor).value_or(kLargestRows);
  return PaddedJoinRows(join.kind, rows, *left, *right);
}

// The candidate partial can sit above a small filtered lookup, with one of its grouping
// columns fixed by that lookup. Price the surviving lookup keys against the fact's key domain
// when that domain is contained in a larger lookup range whose width equals its row count. This
// is consistent with dense, unique keys, but does not prove uniqueness. For costing, assume
// the selected lookup keys all fall within the fact range. Neither assumption proves legality.
struct LookupSlice {
  ColumnId fixed_key;
  int64_t estimated_rows;
};

std::optional<LookupSlice> EstimateLookupSlice(const LogicalNode& input,
                                               const AggregatePlacement& placement,
                                               PlannerTrace* trace) {
  const auto reject = [&](std::string_view reason, std::optional<bool> fact_left = std::nullopt,
                          int64_t lookup_rows = -1, int64_t fact_rows = -1) {
    if (trace != nullptr && trace->WantsDecision("lookup_slice")) {
      trace->Decision("placement", "lookup_slice", TraceOutcome::kRejected, reason,
                      {{"node_id", trace->NodeId(placement.aggregate)},
                       {"join_id", trace->NodeId(placement.join)},
                       {"fact_left", fact_left ? static_cast<int>(*fact_left) : -1},
                       {"lookup_rows", lookup_rows},
                       {"fact_rows", fact_rows}});
    }
    return std::nullopt;
  };
  const auto* join = std::get_if<JoinNode>(&input);
  if (join == nullptr || join->kind != JoinKind::kInner) {
    return reject("requires_inner_join");
  }
  if (join->keys.size() != 1 || !join->residual.empty()) {
    return reject(join->keys.size() != 1 ? "key_count" : "residual");
  }
  if (join->keys.front().null_equal) {
    return reject("null_equal");
  }
  const auto& key = join->keys.front();
  const auto field = [](const ScanNode* scan, ColumnId id) -> std::optional<int> {
    if (scan == nullptr || scan->table == nullptr || id == kNoColumnId ||
        scan->ids.size() != scan->fields.size()) {
      return std::nullopt;
    }
    const auto it = std::ranges::find(scan->ids, id);
    return it == scan->ids.end()
               ? std::nullopt
               : std::optional(scan->fields[Narrow<std::size_t>(it - scan->ids.begin())]);
  };
  for (const bool fact_left : {true, false}) {
    const auto* fact = std::get_if<ScanNode>((fact_left ? join->left : join->right).get());
    const auto* filter = std::get_if<FilterNode>((fact_left ? join->right : join->left).get());
    if (fact == nullptr || filter == nullptr) {
      continue;
    }
    // A scan opposite a filter fixes the orientation. The reverse cannot also match.
    const auto fixed = std::ranges::find_if(filter->predicates, IsIntegerOrDateEquality);
    if (fixed == filter->predicates.end()) {
      return reject("no_fixed_key", fact_left);
    }
    const Predicate& predicate = *fixed;
    const auto& column = predicate.column;
    if (!column || !std::ranges::contains(placement.pre_grouping, column->id)) {
      return reject("fixed_key_not_grouped", fact_left);
    }
    const ColumnId fixed_key = column->id;
    // A broader IN pushed into the producer can sit beside the reader's exact equality.
    if (!std::ranges::all_of(filter->predicates, [&](const Predicate& p) {
          return &p == &predicate ||
                 (p.kind == Predicate::Kind::kIn && p.column && p.column->id == fixed_key &&
                  std::ranges::any_of(p.values, [&](const Constant& value) {
                    return value.type == predicate.constant.type &&
                           value.value == predicate.constant.value;
                  }));
        })) {
      return reject("other_predicates", fact_left);
    }
    const auto* lookup = std::get_if<ScanNode>(filter->input.get());
    const auto& fact_key = fact_left ? key.left : key.right;
    const auto& lookup_key = fact_left ? key.right : key.left;
    const auto fact_field = field(fact, fact_key.id);
    const auto lookup_field = field(lookup, lookup_key.id);
    const auto filter_field = field(lookup, fixed_key);
    if (!fact_field || !lookup_field || !filter_field) {
      return reject("unknown_field", fact_left);
    }
    if (fact_key.type != lookup_key.type ||
        (!IsInteger(fact_key.type) && fact_key.type != LogicalType::kDate) ||
        fact_key.type == LogicalType::kHugeInt) {
      return reject("unsupported_key_type", fact_left);
    }
    const auto lookup_rows = lookup->table->exact_row_count();
    const auto fact_rows = fact->table->exact_row_count();
    if (!lookup_rows || !fact_rows) {
      return reject("unknown_rows", fact_left, lookup_rows.value_or(-1), fact_rows.value_or(-1));
    }
    if (*lookup_rows <= 0 || *lookup_rows >= *fact_rows) {
      return reject("lookup_size", fact_left, *lookup_rows, *fact_rows);
    }
    const auto lookup_range = ColumnRangeOf(*lookup->table, *lookup_field, trace);
    if (!lookup_range.exact || !lookup_range.min || !lookup_range.max) {
      return reject("unknown_lookup_range", fact_left);
    }
    if (lookup_range.non_null != *lookup_rows) {
      return reject("nullable_lookup", fact_left);
    }
    if (*lookup_range.min < std::numeric_limits<int64_t>::min() ||
        *lookup_range.max > std::numeric_limits<int64_t>::max() ||
        *lookup_range.max - *lookup_range.min + 1 != Int128{*lookup_rows}) {
      return reject("lookup_not_dense", fact_left, *lookup_rows, *fact_rows);
    }
    const auto fact_range = ColumnRangeOf(*fact->table, *fact_field, trace);
    if (!fact_range.exact || !fact_range.min || !fact_range.max) {
      return reject("unknown_fact_range", fact_left);
    }
    if (*fact_range.min < *lookup_range.min || *fact_range.max > *lookup_range.max) {
      return reject("fact_outside_lookup", fact_left);
    }
    const Int128 fact_span = *fact_range.max - *fact_range.min + 1;
    if (fact_span >= Int128{*lookup_rows}) {
      return reject("fact_not_narrower", fact_left, *lookup_rows, *fact_rows);
    }
    const auto filter_range = ColumnRangeOf(*lookup->table, *filter_field, trace);
    const auto domain = ColumnDomain(*lookup->table, *filter_field, filter_range, trace);
    if (!filter_range.exact || !domain) {
      return reject("unknown_filter_domain", fact_left);
    }
    const int64_t selected = PredicateRows(*lookup_rows, predicate, filter_range, domain, trace);
    if (selected <= 0 || Int128{selected} >= fact_span) {
      return reject(selected <= 0 ? "nothing_selected" : "selection_not_narrower", fact_left);
    }
    const auto rows =
        Int128ToInt64(Int128{fact_range.non_null} * selected / fact_span).value_or(kLargestRows);
    if (trace != nullptr && trace->WantsDecision("lookup_slice")) {
      const auto before = placement.rows_below.value_or(-1);
      trace->Decision("placement", "lookup_slice",
                      rows > before ? TraceOutcome::kApplied : TraceOutcome::kRejected,
                      rows > before ? "selected_fraction" : "no_increase",
                      {{"node_id", trace->NodeId(placement.aggregate)},
                       {"join_id", trace->NodeId(placement.join)},
                       {"fact_left", fact_left},
                       {"fixed_key", std::to_underlying(fixed_key)},
                       {"fact_rows", *fact_rows},
                       {"lookup_rows", *lookup_rows},
                       {"fact_non_null", fact_range.non_null},
                       {"fact_span", SaturatedEstimate(fact_span)},
                       {"selected", selected},
                       {"before", before},
                       {"rows", rows}});
    }
    return LookupSlice{.fixed_key = fixed_key, .estimated_rows = rows};
  }
  return reject("requires_scan_and_filter");
}

// Whether the gate admits a placement: both of the two arguments for one, and nothing else. Asked
// by the finder's choice of candidate and by the rewrite, which must not drift apart.
bool Admitted(AggregatePlacement::Verdict verdict) {
  return verdict == AggregatePlacement::Verdict::kWorth ||
         verdict == AggregatePlacement::Verdict::kWorthNarrower;
}

// What the gate makes of a legal placement, from the estimates a plan node can reach.
AggregatePlacement::Verdict Judge(const AggregatePlacement& placement) {
  using Verdict = AggregatePlacement::Verdict;
  if (!placement.rows_now.has_value() || !placement.rows_below.has_value() ||
      !placement.groups.has_value()) {
    return Verdict::kUnknown;
  }
  const int64_t now = *placement.rows_now;
  const int64_t below = *placement.rows_below;
  const int64_t groups = std::max<int64_t>(*placement.groups, 1);
  // Condition 3: the aggregate must not end up reading more rows than it reads today. A filter
  // between the two positions is the usual way that happens, and a reduction ratio hides it.
  if (below > now) {
    return Verdict::kBelowAFilter;
  }
  // Conditions 2 and 5: the pre-grouping has to reduce. A pre-grouping key that is a key of its
  // own side makes one group per row, which is the dominant shape of this schema and the reason
  // most legal placements are not worth taking.
  //
  // Unless the pre-grouping is far cheaper per row than the grouping it feeds. The reduction test
  // weighs the rows removed against a partial costed as if it grouped by what the aggregate groups
  // by, so it asks for three rows a group however narrow the partial is. Where the partial groups
  // by one fixed-width column and the aggregate by many wide ones, the work removed costs many
  // times the work added, and a reduction too small for this test -- or, as on the query this was
  // added for, one the footers cannot see at all -- still pays.
  //
  // **This is the gate's one condition not founded on an estimate**, and it is a heuristic: where
  // the reduction is genuinely absent the partial is pure overhead. It is bounded rather than
  // argued -- `kLeastNarrowing` is large, conditions 3 and 4 still refuse, and a placement that
  // reduces keeps the verdict it has today, so nothing already admitted moves.
  const bool reduces = below / groups >= kLeastReduction;
  const bool narrower = MuchNarrower(placement);
  if (!reduces && !narrower) {
    return Verdict::kNoReduction;
  }
  // Condition 4: the joins above must keep most of the groups, or the pre-aggregation builds them
  // to have them thrown away. `now` is what the join above actually emits, so the share of the
  // aggregated side's rows that survive it stands in for the share of its groups that do.
  if (Int128{now} * 100 < Int128{below} * kLeastKeptPercent) {
    return Verdict::kJoinDiscards;
  }
  return reduces ? Verdict::kWorth : Verdict::kWorthNarrower;
}

void Add(std::vector<ColumnId>& out, ColumnId id) {
  if (id != kNoColumnId && std::ranges::find(out, id) == out.end()) {
    out.push_back(id);
  }
}

struct UnsafePartial {
  int64_t call = -1;
  int64_t key = -1;
  ColumnId column = kNoColumnId;
  bool checked_group = false;  // otherwise the argument or grouping key is DOUBLE
};

// A partial can see groups the join would discard, and the final aggregate
// combines partials in a different order. COUNT only observes NULLs.
std::optional<UnsafePartial> PartialRisk(const GroupAggregateNode& group) {
  for (std::size_t i = 0; i < group.aggregates.size(); ++i) {
    const auto& call = group.aggregates[i];
    const bool checked = CanFailOnGroup(call);
    if (checked ||
        (call.kind != AggKind::kCount && call.arg && call.arg->type == LogicalType::kDouble)) {
      return UnsafePartial{.call = Narrow<int64_t>(i),
                           .column = call.arg ? call.arg->id : kNoColumnId,
                           .checked_group = checked};
    }
  }
  for (std::size_t i = 0; i < group.keys.size(); ++i) {
    if (group.keys[i].type == LogicalType::kDouble) {
      return UnsafePartial{.key = Narrow<int64_t>(i), .column = group.keys[i].id};
    }
  }
  return std::nullopt;
}

// Only report a failed expression proof when the path actually reaches a join
// that could expose it. The normalized expression itself is never retained.
struct PlacementExposure {
  LogicalNodePtr join;
  LogicalNodePtr compute;
  std::size_t expression = 0;
  ReorderProof proof = ReorderProof::kTotal;

  void Report(PlannerTrace& trace, const LogicalNodePtr& root, const auto checked) const {
    const auto& group = std::get<GroupAggregateNode>(*root);
    const auto& calls = group.aggregates;
    auto affected = checked;
    auto key = group.keys.end();
    ColumnId column = kNoColumnId;
    if (compute != nullptr) {
      const auto& ids = std::get<ComputeNode>(*compute).ids;
      if (expression < ids.size()) {
        column = ids[expression];
        // A Compute can feed a grouping key, a call or another Compute.
        affected = std::ranges::find_if(calls, [column](const AggregateCall& item) {
          return item.arg && item.arg->id == column;
        });
        key = std::ranges::find(group.keys, column, &BoundColumn::id);
      }
    } else if (checked != calls.end()) {
      const auto& argument = checked->arg;
      if (argument) {
        column = argument->id;
      }
    }
    trace.Decision("placement", "defer_partial", TraceOutcome::kRejected, "may_expose_error",
                   {{"node_id", trace.NodeId(root)},
                    {"join_id", trace.NodeId(join)},
                    {"compute_id", trace.NodeId(compute)},
                    {"call", affected == calls.end() ? -1 : affected - calls.begin()},
                    {"key", key == group.keys.end() ? -1 : key - group.keys.begin()},
                    {"column", std::to_underlying(column)},
                    {"expression", compute ? Narrow<int64_t>(expression) : -1},
                    {"checked_group", checked != calls.end()},
                    {"volatile_expression", proof == ReorderProof::kVolatile},
                    {"may_fail", proof == ReorderProof::kUnsafe}});
  }
};

// Follow the same Compute and join paths as the early exchange. A different
// binder order can change both the aggregated side and the cost verdict, so
// neither choice on a provisional plan can rule out an observable error.
bool MayExposeError(const LogicalNodePtr& node, bool can_fail, RowEstimates& estimates,
                    PlannerTrace* trace, PlacementExposure* exposure) {
  if (const auto* compute = std::get_if<ComputeNode>(node.get())) {
    // Nothing moves across a scan or a boundary such as a filter or Project.
    const auto* input = compute->input.get();
    if (std::get_if<JoinNode>(input) == nullptr && std::get_if<ComputeNode>(input) == nullptr) {
      return false;
    }
    for (std::size_t i = 0; !can_fail && i < compute->exprs.size(); ++i) {
      const auto proof = CheckJoinExpression(RewriteArithmetic(compute->exprs[i]), compute->input,
                                             JoinExpression::kPartial, trace, &estimates);
      can_fail = proof != ReorderProof::kTotal;
      if (can_fail && exposure != nullptr) {
        exposure->compute = node;
        exposure->expression = i;
        exposure->proof = proof;
      }
    }
    return MayExposeError(compute->input, can_fail, estimates, trace, exposure);
  }
  const auto* join = std::get_if<JoinNode>(node.get());
  if (join == nullptr ||
      (join->order_source != JoinOrderSource::kDeferred && !Exchangeable(*join))) {
    return false;
  }
  if (can_fail) {
    if (exposure != nullptr) {
      exposure->join = node;
    }
    return true;
  }
  return MayExposeError(join->left, false, estimates, trace, exposure) ||
         MayExposeError(join->right, false, estimates, trace, exposure);
}

// Keep the event vocabulary independent of the human-readable EXPLAIN annotations.
std::string_view VerdictReason(AggregatePlacement::Verdict verdict) {
  using enum AggregatePlacement::Verdict;
  switch (verdict) {
    case kWorth:
      return "reduction";
    case kWorthNarrower:
      return "narrower_grouping";
    case kNoReduction:
      return "no_reduction";
    case kBelowAFilter:
      return "below_filter";
    case kJoinDiscards:
      return "join_discards";
    case kUnknown:
      return "unknown_estimate";
  }
  std::unreachable();
}

// The placement at one candidate join, or none where any of ADR 0032's legality conditions fails
// there. `aggregate` is the node `below` was walked from.
std::optional<AggregatePlacement> PlacementAt(const LogicalNodePtr& node,
                                              const GroupAggregateNode& aggregate_node,
                                              const Below& below_at,
                                              PlannerTrace* trace = nullptr) {
  struct Blocker {
    int64_t call = -1;
    int64_t key = -1;
    ColumnId column = kNoColumnId;
    ColumnSides reads;
    LogicalNodePtr path_node;
  };
  std::optional<Side> aggregated;
  const auto refuse = [&](std::string_view reason, const Blocker& why = {}) {
    if (trace != nullptr && trace->WantsDecision("partial_legality")) {
      const auto& join = *below_at.join;
      trace->Decision("placement", "partial_legality", TraceOutcome::kRejected, reason,
                      {{"node_id", trace->NodeId(node)},
                       {"join_id", trace->NodeId(below_at.node)},
                       {"joins_down", below_at.joins},
                       {"kind", std::to_underlying(join.kind)},
                       {"join_keys", join.keys.size()},
                       {"residuals", join.residual.size()},
                       {"missing_left", !join.left},
                       {"missing_right", !join.right},
                       {"path_node", trace->NodeId(why.path_node)},
                       {"call", why.call},
                       {"key", why.key},
                       {"column", std::to_underlying(why.column)},
                       {"reads_left", why.reads.left},
                       {"reads_right", why.reads.right},
                       {"reads_above", why.reads.above},
                       {"selected_left", aggregated ? *aggregated == Side::kLeft : -1}});
    }
    return std::nullopt;
  };
  const GroupAggregateNode* aggregate = &aggregate_node;
  const Below* below = &below_at;
  if (!Exchangeable(*below->join)) {
    if (below->join->keys.empty()) {
      return refuse("keyless_join");
    }
    return refuse(!below->join->residual.empty() ? "residual" : "join_kind");
  }
  const JoinNode& join = *below->join;
  if (join.left == nullptr || join.right == nullptr) {
    return refuse("missing_input");  // only a plan built by hand reaches this
  }
  // An outer join between the aggregate and the candidate pads rows the candidate's partials never
  // saw, which `needs_identity` does not describe -- it describes the candidate's own padding, not
  // one applied above it. Refused rather than reasoned about: no query this was measured on has
  // the shape, so admitting it would widen what the gate must classify before anything asks.
  for (const LogicalNodePtr& above : below->path) {
    if (above == below->node) {
      continue;
    }
    const auto* join_above = std::get_if<JoinNode>(above.get());
    if (join_above != nullptr && !OutputsMatchesOnly(join_above->kind)) {
      return refuse("padded_path", {.path_node = above});
    }
  }
  const IdSet left = OutputSet(*join.left);
  const IdSet right = OutputSet(*join.right);

  // The side every aggregate reads, and only that side (condition 1). A call naming no column --
  // COUNT(*) -- constrains nothing, so the side comes from the calls that do name one.
  for (std::size_t i = 0; i < aggregate->aggregates.size(); ++i) {
    const auto& call = aggregate->aggregates[i];
    if (!Decomposable(call.kind)) {
      return refuse("non_decomposable",
                    {.call = Narrow<int64_t>(i), .column = call.arg ? call.arg->id : kNoColumnId});
    }
    if (!call.arg.has_value()) {
      continue;
    }
    const auto reads = SidesOf(call.arg->id, *below, left, right);
    const auto side = reads.Resolve();
    // kAbove is a refusal here where it is merely "not pre-grouped by" for a grouping column: an
    // argument the candidate's inputs do not carry is one no partial below it can aggregate.
    if (!side.has_value() || *side == Side::kAbove ||
        (aggregated.has_value() && *aggregated != *side)) {
      return refuse("mixed_or_missing_argument",
                    {.call = Narrow<int64_t>(i), .column = call.arg->id, .reads = reads});
    }
    aggregated = side;
  }
  if (!aggregated.has_value()) {
    return refuse("no_side");  // every call is COUNT(*): both sides are legal and nothing chooses
  }

  // Condition 3: the aggregated side's join columns, then every grouping column that comes from it.
  const bool left_aggregated = *aggregated == Side::kLeft;
  AggregatePlacement out{.aggregate = node,
                         .join = below->node,
                         .left_is_aggregated = left_aggregated,
                         .pre_grouping = {},
                         .grouping_from_aggregated_side = 0,
                         // the aggregated side is the one the join pads
                         .needs_identity = left_aggregated ? Traits(join.kind).pads_left
                                                           : Traits(join.kind).pads_right};
  // A key names a column of its own input by construction (JoinKey), and where the two key types
  // differ the widening is a Compute on that input's branch -- so the widened column is below the
  // join too, and grouping by it is grouping by a function of the column it widened.
  for (const JoinKey& key : join.keys) {
    Add(out.pre_grouping, left_aggregated ? key.left.id : key.right.id);
  }
  if (out.pre_grouping.empty()) {
    return refuse("unknown_join_key", {.key = 0});  // every key on this side is unnamed
  }
  for (std::size_t i = 0; i < aggregate->keys.size(); ++i) {
    const auto& grouping = aggregate->keys[i];
    const auto reads = SidesOf(grouping.id, *below, left, right);
    const auto side = reads.Resolve();
    if (!side.has_value()) {
      return refuse("mixed_grouping",
                    {.key = Narrow<int64_t>(i), .column = grouping.id, .reads = reads});
    }
    if (*side == *aggregated) {
      // What the aggregated side must group by, and not what the grouping set calls it: a column a
      // Compute above the join defines does not exist below it, so the pre-grouping names the
      // columns that computed it. Grouping finer than the outer set keeps the answer, because the
      // final step groups again.
      const std::size_t before = out.pre_grouping.size();
      for (const ColumnId read : Reads(grouping.id, *below)) {
        Add(out.pre_grouping, read);
      }
      if (out.pre_grouping.size() != before) {
        ++out.grouping_from_aggregated_side;
      }
    }
  }
  // What each grouping costs per row. The types come from the BoundColumns the two nodes already
  // carry: a join key names a column of its own input, and the aggregate's keys name its own. A
  // pre-grouping column from neither -- one a Compute above the join defined, reached through
  // Reads -- leaves the cost unknown, and MuchNarrower then declines to argue from it.
  std::unordered_map<ColumnId, LogicalType> types;
  for (const JoinKey& key : join.keys) {
    types.emplace(key.left.id, key.left.type);
    types.emplace(key.right.id, key.right.type);
  }
  for (const BoundColumn& grouping : aggregate->keys) {
    types.emplace(grouping.id, grouping.type);
    const auto charge = GroupingCost(grouping.type);
    TraceGroupingCost(trace, out, grouping.id, &grouping.type, false, charge);
    out.grouping_cost += charge;
  }
  out.pre_grouping_cost = GroupingCostOf(out, types, trace);
  // The estimates the gate judges on, and then the verdict.
  const LogicalNodePtr& aggregated_side = left_aggregated ? join.left : join.right;
  out.rows_now = JoinRows(join, trace);
  // The partial runs after the input's filters. Use the same filtered count that the binder
  // used for the join output, since EstimateRows reads through filters.
  if (!left_aggregated && join.estimate.has_value()) {
    out.rows_below = join.right_input_estimate;
  }
  if (!out.rows_below.has_value()) {
    out.rows_below = EstimateRows(*aggregated_side, trace);
  }
  out.groups = DistinctValues(*aggregated_side, out.pre_grouping, trace);
  if (Judge(out) == AggregatePlacement::Verdict::kNoReduction && join.kind == JoinKind::kInner &&
      out.rows_below && *out.rows_below > 0 && out.rows_now) {
    if (const auto risk = PartialRisk(*aggregate)) {
      if (trace != nullptr && trace->WantsDecision("lookup_slice")) {
        trace->Decision("placement", "lookup_slice", TraceOutcome::kRejected, "unsafe_partial",
                        {{"node_id", trace->NodeId(node)},
                         {"join_id", trace->NodeId(out.join)},
                         {"call", risk->call},
                         {"key", risk->key},
                         {"column", std::to_underlying(risk->column)},
                         {"checked_group", risk->checked_group}});
      }
    } else if (const auto slice = EstimateLookupSlice(*aggregated_side, out, trace);
               slice && slice->estimated_rows > *out.rows_below) {
      auto domains = EachDistinctValues(*aggregated_side, out.pre_grouping, {}, trace);
      const auto at = std::ranges::find(out.pre_grouping, slice->fixed_key);
      domains[Narrow<std::size_t>(at - out.pre_grouping.begin())] = 1;
      out.rows_now = Int128ToInt64(Int128{*out.rows_now} * slice->estimated_rows / *out.rows_below)
                         .value_or(kLargestRows);
      out.rows_below = slice->estimated_rows;
      out.filtered_lookup = true;
      out.groups = GroupCountFromDomains(domains, out.rows_below, trace);
    }
  }
  out.verdict = Judge(out);
  out.joins_down = below->joins;
  if (trace != nullptr && trace->WantsDecision("partial_cost")) {
    trace->Decision("placement", "partial_cost",
                    Admitted(out.verdict) ? TraceOutcome::kApplied : TraceOutcome::kRejected,
                    VerdictReason(out.verdict),
                    {{"node_id", trace->NodeId(node)},
                     {"join_id", trace->NodeId(out.join)},
                     {"joins_down", out.joins_down},
                     {"left", out.left_is_aggregated},
                     {"filtered_lookup", out.filtered_lookup},
                     {"rows_now", out.rows_now.value_or(-1)},
                     {"rows_below", out.rows_below.value_or(-1)},
                     {"groups", out.groups.value_or(-1)},
                     {"min_reduction", kLeastReduction},
                     {"min_kept_percent", kLeastKeptPercent},
                     {"min_narrowing", kLeastNarrowing},
                     {"grouping_cost", out.grouping_cost},
                     {"partial_cost", out.pre_grouping_cost.value_or(-1)}});
  }
  out.path = below->path;
  return out;
}

// The placement to report for one grouped aggregate: **the deepest candidate the gate admits**, and
// where it admits none, the nearest -- so that EXPLAIN still says what was considered and why
// nothing was worth doing. One per aggregate, because explain.cc keys its note by the aggregate and
// appends, so several would stack several notes on one line.
std::optional<AggregatePlacement> PlacementOf(const LogicalNodePtr& node) {
  const auto* aggregate = std::get_if<GroupAggregateNode>(node.get());
  if (aggregate == nullptr || aggregate->aggregates.empty()) {
    return std::nullopt;  // SELECT DISTINCT: a grouping with no call has nothing to move
  }
  std::optional<AggregatePlacement> nearest;
  std::optional<AggregatePlacement> best;
  EachBelowAggregate(node, /*after_search=*/false, [&](const Below& below) -> std::optional<bool> {
    std::optional<AggregatePlacement> here = PlacementAt(node, *aggregate, below);
    if (!here.has_value()) {
      return std::nullopt;  // refused here, and a deeper partial would have to pass through
                            // this
    }
    if (!nearest.has_value()) {
      nearest = here;
    }
    if (Admitted(here->verdict)) {
      best = here;  // the deepest so far: the walk only ever goes down
    }
    return here->left_is_aggregated;
  });
  return best.has_value() ? best : nearest;
}

// Every placement of one aggregate the gate admits, deepest first. `PlacementOf` reports one for
// EXPLAIN, because the note is keyed by the aggregate node and appends; the rewrite wants the
// others as fallbacks, since the deepest can be admitted and still decline to build -- and then
// leaving the plan alone would lose a nearer rewrite that was both admitted and buildable.
std::vector<AggregatePlacement> AdmittedPlacements(const LogicalNodePtr& node, bool after_search,
                                                   PlannerTrace* trace) {
  std::vector<AggregatePlacement> out;
  const auto* aggregate = std::get_if<GroupAggregateNode>(node.get());
  if (aggregate == nullptr) {
    return out;
  }
  const auto risk =
      after_search && !aggregate->aggregates.empty() ? PartialRisk(*aggregate) : std::nullopt;
  if (aggregate->aggregates.empty() || risk) {
    if (trace != nullptr && trace->WantsDecision("partial_legality")) {
      const auto why = risk.value_or(UnsafePartial{});
      trace->Decision("placement", "partial_legality", TraceOutcome::kRejected,
                      aggregate->aggregates.empty() ? "no_aggregate" : "unsafe_partial",
                      {{"node_id", trace->NodeId(node)},
                       {"call", why.call},
                       {"key", why.key},
                       {"column", std::to_underlying(why.column)},
                       {"checked_group", why.checked_group}});
    }
    return out;
  }
  EachBelowAggregate(
      node, after_search,
      [&](const Below& below) -> std::optional<bool> {
        std::optional<AggregatePlacement> here = PlacementAt(node, *aggregate, below, trace);
        if (!here.has_value()) {
          return std::nullopt;
        }
        if (Admitted(here->verdict)) {
          out.push_back(*here);
        }
        return here->left_is_aggregated;
      },
      trace);
  std::ranges::reverse(out);  // deepest first: the walk only ever goes down
  // Record the whole order before the first attempt. A successful build ends the loop early.
  if (trace != nullptr && trace->WantsDecision("partial_candidate")) {
    for (std::size_t rank = 0; rank < out.size(); ++rank) {
      const auto& placement = out[rank];
      trace->Decision("placement", "partial_candidate", TraceOutcome::kApplied, "deepest_first",
                      {{"node_id", trace->NodeId(node)},
                       {"join_id", trace->NodeId(placement.join)},
                       {"joins_down", placement.joins_down},
                       {"rank", rank},
                       {"candidates", out.size()},
                       {"left", placement.left_is_aggregated},
                       {"filtered_lookup", placement.filtered_lookup}});
    }
  }
  return out;
}

void Walk(const LogicalNodePtr& node, std::vector<AggregatePlacement>& out) {
  if (node == nullptr) {
    return;
  }
  if (std::optional<AggregatePlacement> placement = PlacementOf(node); placement.has_value()) {
    out.push_back(std::move(*placement));
  }
  for (const LogicalNodePtr& input : InputsOf(*node)) {
    Walk(input, out);
  }
}

}  // namespace

std::string_view ToString(AggregatePlacement::Verdict verdict) {
  switch (verdict) {
    case AggregatePlacement::Verdict::kWorth:
      return "worth";
    case AggregatePlacement::Verdict::kWorthNarrower:
      return "worth, a narrower pre-grouping";
    case AggregatePlacement::Verdict::kNoReduction:
      return "no reduction";
    case AggregatePlacement::Verdict::kBelowAFilter:
      return "below a filter";
    case AggregatePlacement::Verdict::kJoinDiscards:
      return "the join discards";
    case AggregatePlacement::Verdict::kUnknown:
      return "unknown";
  }
  return "unknown";
}

namespace {

ColumnId Mint(ColumnId& last_id) {
  last_id = ColumnId{std::to_underlying(last_id) + 1};
  return last_id;
}

// Every kind this exchange performs computes the same call on both sides: a partial SUM is summed,
// a partial MIN is minimised. A count is the one that differs -- a count below, a SUM of counts
// above -- and since a count is refused here until a kind exists that can merge one (ADR 0032's
// G2c), there is no mapping left to write. The full table is in that ADR's Decision.
// A BoundColumn for `id`, from the columns of the plan that already name it.
struct Columns {
  std::unordered_map<ColumnId, BoundColumn> by_id;

  void Note(const BoundColumn& column) {
    if (column.id != kNoColumnId) {
      by_id.emplace(column.id, column);
    }
  }
  [[nodiscard]] std::optional<BoundColumn> Of(ColumnId id) const {
    const auto found = by_id.find(id);
    return found == by_id.end() ? std::nullopt : std::optional<BoundColumn>(found->second);
  }
};

// One placement performed, or nullopt where this declines to build it.
std::optional<LogicalNodePtr> Exchange(const AggregatePlacement& placement, ColumnId& last_id,
                                       bool after_search, PlannerTrace* trace) {
  struct Blocker {
    LogicalNodePtr path_node;
    int64_t call = -1;
    int64_t key = -1;
    int64_t expression = -1;
    ColumnId column = kNoColumnId;
    bool volatile_expression = false;
  };
  const auto refuse = [&](std::string_view reason, const Blocker& why = {}) {
    if (trace != nullptr && trace->WantsDecision("exchange_aggregates")) {
      trace->Decision("placement", "exchange_aggregates", TraceOutcome::kRejected, reason,
                      {{"node_id", trace->NodeId(placement.aggregate)},
                       {"join_id", trace->NodeId(placement.join)},
                       {"joins_down", placement.joins_down},
                       {"path_node", trace->NodeId(why.path_node)},
                       {"call", why.call},
                       {"key", why.key},
                       {"expression", why.expression},
                       {"column", std::to_underlying(why.column)},
                       {"volatile_expression", why.volatile_expression}});
    }
    return std::nullopt;
  };
  const auto& aggregate = std::get<GroupAggregateNode>(*placement.aggregate);
  const auto* join = std::get_if<JoinNode>(placement.join.get());
  if (join == nullptr || placement.path.empty() || placement.path.back() != placement.join) {
    return refuse("invalid_path");  // only a placement this module did not produce reaches this
  }
  // The finder refuses a residual before this runs; re-checked because it is the one assumption
  // whose future relaxation would reach the builder, where the pre-grouping destroys exactly the
  // per-row values a residual reads.
  if (!join->residual.empty()) {
    return refuse("residual");
  }
  // What is still refused, and why:
  //
  //   - kAvg, whose partial is a (SUM, COUNT) pair and whose final divides, so the exchange would
  //     change the node's output arity.
  //   - COUNT(*) where the grouped side can go missing. A count merges through kSumCounts, which
  //     reads a missing partial as having counted nothing -- which is exactly what COUNT(col)
  //     answered for a row the join found no match for, so that case needs nothing. COUNT(*)
  //     answered 1 there, having counted the padded row itself, so it needs a value supplied
  //     rather than a zero assumed, and that mapping is not built.
  for (std::size_t i = 0; i < aggregate.aggregates.size(); ++i) {
    const auto& call = aggregate.aggregates[i];
    if (call.kind == AggKind::kAvg) {
      return refuse("avg_requires_pair",
                    {.call = Narrow<int64_t>(i), .column = call.arg ? call.arg->id : kNoColumnId});
    }
    if (call.kind == AggKind::kCountStar && placement.needs_identity) {
      return refuse("count_padded_row", {.call = Narrow<int64_t>(i)});
    }
  }
  // Every column the pre-grouping names, as the plan already describes it.
  Columns known;
  for (const JoinKey& key : join->keys) {
    known.Note(key.left);
    known.Note(key.right);
  }
  for (const BoundColumn& key : aggregate.keys) {
    known.Note(key);
  }
  const LogicalNodePtr& aggregated_side = placement.left_is_aggregated ? join->left : join->right;

  // ---- Everything that can refuse comes first, so that a declined placement mints no id. The
  // caller falls back to a nearer placement when this declines, and ids burned on the way would be
  // gaps in a counter the next pass keeps extending.
  IdSet pre_grouped;
  std::vector<BoundColumn> pre_grouping;  // resolved once here, used by the minting below
  pre_grouping.reserve(placement.pre_grouping.size());
  for (std::size_t i = 0; i < placement.pre_grouping.size(); ++i) {
    const ColumnId id = placement.pre_grouping[i];
    const std::optional<BoundColumn> column = known.Of(id);
    if (!column.has_value()) {
      return refuse("unavailable_key", {.key = Narrow<int64_t>(i), .column = id});
    }
    pre_grouped.insert(id);
    pre_grouping.push_back(*column);
  }

  // A partial outputs its keys and its calls and nothing else, so every other column of the
  // aggregated side is gone above it. A node on the path that reads one -- a join key or a residual
  // -- would then read an id its input does not carry, which ResolvePositions aborts on rather than
  // answers wrongly. Condition 3 covers the candidate's own keys and the grouping set; this covers
  // the rest of the path, and refuses what it cannot rename.
  const IdSet aggregated_ids = OutputSet(*aggregated_side);
  for (const LogicalNodePtr& above : placement.path) {
    const auto* join_above = std::get_if<JoinNode>(above.get());
    if (join_above == nullptr || above == placement.join) {
      continue;
    }
    std::vector<ColumnId> reads;
    for (const JoinKey& key : join_above->keys) {
      reads.push_back(key.left.id);
      reads.push_back(key.right.id);
    }
    for (const ExprPtr& expr : join_above->residual) {
      CollectColumnIds(*expr, reads);
    }
    for (const ColumnId id : reads) {
      if (aggregated_ids.contains(id) && !pre_grouped.contains(id)) {
        return refuse("column_needed_above", {.path_node = above, .column = id});
      }
    }
  }

  // Ids the rebuilt path and the final grouping still read. A path join's RESIDUAL is not collected
  // because every join the walk descended past passed `Exchangeable`, which refuses one -- so if
  // that refusal is ever relaxed (its own comment contemplates the safe case), residual ids must be
  // added here.
  IdSet read_above;
  for (const BoundColumn& key : aggregate.keys) {
    read_above.insert(key.id);
  }
  for (const LogicalNodePtr& above : placement.path) {
    if (const auto* join_above = std::get_if<JoinNode>(above.get())) {
      for (const JoinKey& key : join_above->keys) {
        read_above.insert(key.left.id);
        read_above.insert(key.right.id);
      }
    }
  }
  // The Computes of the path, innermost first, each checked against what is available below it: a
  // Compute travels DOWN with the partial, because the call argument may be its output and a
  // partial cannot aggregate a column that does not exist below it.
  std::vector<const ComputeNode*> moving;
  {
    IdSet available = aggregated_ids;
    for (const LogicalNodePtr& above : std::ranges::reverse_view(placement.path)) {
      const auto* compute = std::get_if<ComputeNode>(above.get());
      if (compute == nullptr) {
        continue;
      }
      for (std::size_t i = 0; i < compute->ids.size(); ++i) {
        const auto id = compute->ids[i];
        if (read_above.contains(id)) {
          // Read above the partial as well as by a call. This is also what refuses a grouping
          // column computed two Compute layers deep, whose inner id `Reads` cannot resolve and so
          // reads as kAbove: such a column IS a function of the aggregated side and must not be
          // dropped from the pre-grouping, and it is refused here rather than reasoned about.
          return refuse("compute_needed_above",
                        {.path_node = above, .expression = Narrow<int64_t>(i), .column = id});
        }
      }
      const auto expression = [&](std::size_t i) {
        return Blocker{.path_node = above,
                       .expression = Narrow<int64_t>(i),
                       .column = i < compute->ids.size() ? compute->ids[i] : kNoColumnId};
      };
      std::vector<ColumnId> reads;
      std::optional<Blocker> missing;
      for (std::size_t i = 0; i < compute->exprs.size(); ++i) {
        const auto& expr = compute->exprs[i];
        // A join estimate cannot prove that every input row matches. Check
        // the expression actually evaluated after arithmetic normalization.
        if (after_search) {
          const auto proof =
              CheckJoinExpression(expr, aggregated_side, JoinExpression::kPartial, trace);
          if (proof != ReorderProof::kTotal) {
            auto why = expression(i);
            why.volatile_expression = proof == ReorderProof::kVolatile;
            return refuse("unsafe_argument", why);
          }
        } else if (placement.filtered_lookup) {
          const bool stable = IsDeterministic(expr);
          if (!stable || !CanEvaluateOnUnmatchedRow(*expr, aggregated_side)) {
            auto why = expression(i);
            why.volatile_expression = !stable;
            return refuse("unsafe_lookup_argument", why);
          }
        }
        // Keep the first missing input, but give safety failures in later expressions priority.
        if (!missing) {
          reads.clear();
          CollectColumnIds(*expr, reads);
          for (const auto id : reads) {
            if (!available.contains(id)) {
              missing = Blocker{.path_node = above, .expression = Narrow<int64_t>(i), .column = id};
              break;
            }
          }
        }
      }
      if (missing) {
        return refuse("missing_input_column", *missing);
      }
      // Over a padded side the join makes rows whose aggregated-side columns are all NULL, and the
      // Compute above it computed its value over those NULLs. Below the join the padded row has no
      // input, so it gets the partial's NULL instead: the same only for an expression that is NULL
      // wherever every column it reads is. COALESCE(x, 0) is 0 there, and a literal keeps its
      // value.
      if (placement.needs_identity) {
        for (std::size_t i = 0; i < compute->exprs.size(); ++i) {
          if (!PropagatesNull(*compute->exprs[i])) {
            return refuse("null_padding", expression(i));
          }
        }
      }
      for (const ColumnId id : compute->ids) {
        available.insert(id);
      }
      moving.push_back(compute);
    }
  }

  // ---- Nothing below this point declines, so minting starts here.
  GroupAggregateNode partial{.input = aggregated_side,
                             .keys = {},
                             .key_ids = {},
                             .aggregates = {},
                             .span = aggregate.span};
  // A grouped aggregate DEFINES its key outputs, so each takes a fresh id and everything above the
  // join that read the old one is pointed at the new. Only the join's own key on this side and the
  // final aggregate's keys can read one -- by condition 3 those are the only aggregated-side
  // columns it groups by -- since its calls read the partials instead.
  std::unordered_map<ColumnId, ColumnId> renamed;
  for (BoundColumn& column : pre_grouping) {
    const ColumnId id = column.id;
    partial.keys.push_back(std::move(column));
    partial.key_ids.push_back(Mint(last_id));
    renamed.emplace(id, partial.key_ids.back());
  }
  const auto rename = [&renamed](BoundColumn& column) {
    if (const auto found = renamed.find(column.id); found != renamed.end()) {
      column.id = found->second;
    }
  };
  // The partial calls, each with an id of its own, and the finals that read them.
  std::vector<AggregateCall> finals;
  finals.reserve(aggregate.aggregates.size());
  for (const AggregateCall& call : aggregate.aggregates) {
    AggregateCall below = call;
    below.id = Mint(last_id);
    partial.aggregates.push_back(below);
    AggregateCall above = call;  // keeps the original id, so nothing above this changes
    if (call.kind == AggKind::kCountStar || call.kind == AggKind::kCount) {
      above.kind = AggKind::kSumCounts;  // a count below, a sum of those counts above
    }
    above.arg =
        BoundColumn{.index = 0,
                    .id = below.id,
                    .name = call.arg.has_value() ? call.arg->name : std::string("count_star()"),
                    .type = below.type};
    finals.push_back(above);
  }
  // The path, rebuilt: the Computes on it travel down onto the aggregated side and the joins are
  // rebuilt above the partial, each renaming whatever pre-grouping column its keys read.
  // The Computes travel down, innermost first, so each wraps the one below it as it did in the
  // written plan. Which ones move and whether moving them is sound was decided above.
  LogicalNodePtr moved_over = partial.input;
  for (const ComputeNode* compute : moving) {
    ComputeNode moved = *compute;
    moved.input = moved_over;
    moved_over = std::make_shared<const LogicalNode>(std::move(moved));
  }
  partial.input = std::move(moved_over);

  JoinNode candidate = *join;
  for (JoinKey& key : candidate.keys) {
    rename(placement.left_is_aggregated ? key.left : key.right);
  }
  (placement.left_is_aggregated ? candidate.left : candidate.right) =
      std::make_shared<const LogicalNode>(std::move(partial));
  if (!placement.left_is_aggregated) {
    candidate.right_input_estimate.reset();
  }
  LogicalNodePtr input = std::make_shared<const LogicalNode>(std::move(candidate));
  // Up the path, each node standing in for the one it replaced -- a Compute that moved down stands
  // in too, since whatever read it above now reads the rebuilt join in its place. Matching the
  // child against that node rather than assuming a side is what keeps this honest about the shape
  // the finder walked: a path that is not a chain of single children declines here.
  LogicalNodePtr replaced = placement.path.back();
  for (std::size_t i = placement.path.size() - 1; i-- > 0;) {
    const LogicalNodePtr& above = placement.path[i];
    if (std::holds_alternative<ComputeNode>(*above) ||
        std::holds_alternative<ProjectNode>(*above)) {
      replaced = above;
      continue;
    }
    const auto* join_above = std::get_if<JoinNode>(above.get());
    if (join_above == nullptr) {
      return refuse("invalid_ancestor", {.path_node = above});
    }
    JoinNode over = *join_above;
    for (JoinKey& key : over.keys) {
      rename(key.left);  // a no-op on the side that is not aggregated: its ids are disjoint
      rename(key.right);
    }
    if (over.left == replaced) {
      over.left = input;
    } else if (over.right == replaced) {
      over.right = input;
    } else {
      return refuse("broken_path", {.path_node = above});
    }
    input = std::make_shared<const LogicalNode>(std::move(over));
    replaced = above;
  }

  // No padding is built, and none is needed for any kind that reaches here. `needs_identity` says a
  // preserved row may find no partial at all, and the value the written query gave such a row is:
  //
  //   NULL for SUM, MIN and MAX   -- already what an aggregate of a missing partial answers
  //   0    for COUNT(col)         -- and kSumCounts reads a missing partial as having counted
  //                                  nothing, so that is already what it answers too
  //   1    for COUNT(*)           -- it counted the padded row, so this one does want a value
  //                                  supplied, which is why it is refused above
  //
  // So the mapping ADR 0032's condition 5 asks for is, for every spelling this performs, a property
  // of the kind rather than something to build.
  GroupAggregateNode final = aggregate;
  final.input = std::move(input);
  final.aggregates = std::move(finals);
  for (BoundColumn& key : final.keys) {
    rename(key);
  }
  return std::make_shared<const LogicalNode>(std::move(final));
}

}  // namespace

bool NeedsOriginalPlacement(const LogicalNodePtr& root, RowEstimates& estimates,
                            PlannerTrace* trace) {
  if (const auto* group = std::get_if<GroupAggregateNode>(root.get())) {
    // At least one argument has to select an input. An AVG or a call
    // without a merge rule prevents placement of the entire group.
    const auto& calls = group->aggregates;
    const auto movable = [](const AggregateCall& call) {
      return call.kind != AggKind::kAvg && Decomposable(call.kind);
    };
    const bool observe = trace != nullptr && trace->WantsDecision("defer_partial");
    const auto blocked = [&](std::string_view reason, auto call) {
      if (observe) {
        trace->Decision(
            "placement", "defer_partial", TraceOutcome::kSkipped, reason,
            {{"node_id", trace->NodeId(root)},
             {"call", call == calls.end() ? -1 : call - calls.begin()},
             {"column",
              call != calls.end() && call->arg ? std::to_underlying(call->arg->id) : 0U}});
      }
    };
    if (std::ranges::none_of(calls,
                             [](const AggregateCall& call) { return call.arg.has_value(); })) {
      blocked("no_argument", calls.end());
    } else if (const auto call = std::ranges::find_if_not(calls, movable); call != calls.end()) {
      blocked(call->kind == AggKind::kAvg ? "avg_requires_pair" : "non_decomposable", call);
    } else {
      const auto checked = std::ranges::find_if(calls, CanFailOnGroup);
      PlacementExposure exposure;
      const bool early = MayExposeError(group->input, checked != calls.end(), estimates, trace,
                                        observe ? &exposure : nullptr);
      if (early) {
        if (observe) {
          exposure.Report(*trace, root, checked);
        }
        return true;
      }
      if (observe) {
        trace->Decision("placement", "defer_partial", TraceOutcome::kApplied, "safe_to_defer",
                        {{"node_id", trace->NodeId(root)}});
      }
    }
  }
  return root && std::ranges::any_of(InputsOf(*root), [&](const LogicalNodePtr& input) {
           return NeedsOriginalPlacement(input, estimates, trace);
         });
}

LogicalNodePtr ExchangeAggregates(const LogicalNodePtr& root, ColumnId& last_id,
                                  const std::set<const LogicalNode*>& preserve, ExchangeMode mode,
                                  PlannerTrace* trace) {
  if (root == nullptr || preserve.contains(root.get())) {
    if (trace != nullptr && root != nullptr && trace->WantsDecision("exchange_aggregates")) {
      trace->Decision("placement", "exchange_aggregates", TraceOutcome::kSkipped,
                      "protected_shared_input", {{"node_id", trace->NodeId(root)}});
    }
    return root;
  }
  std::vector<LogicalNodePtr> inputs = InputsOf(*root);
  bool changed = false;
  for (LogicalNodePtr& input : inputs) {
    LogicalNodePtr rewritten = ExchangeAggregates(input, last_id, preserve, mode, trace);
    changed = changed || rewritten != input;
    input = std::move(rewritten);
  }
  LogicalNodePtr here = changed ? WithInputs(*root, std::move(inputs)) : root;
  // Deepest first, falling back to a nearer one: the gate admitting a placement does not mean the
  // rewrite can build it, and the nearer candidate may be both.
  const bool after_search = mode == ExchangeMode::kAfterSearch;
  for (const AggregatePlacement& placement : AdmittedPlacements(here, after_search, trace)) {
    if (mode == ExchangeMode::kFilteredLookups && !placement.filtered_lookup) {
      if (trace != nullptr && trace->WantsDecision("exchange_aggregates")) {
        trace->Decision(
            "placement", "exchange_aggregates", TraceOutcome::kSkipped, "not_filtered_lookup",
            {{"node_id", trace->NodeId(here)}, {"join_id", trace->NodeId(placement.join)}});
      }
      continue;
    }
    if (std::optional<LogicalNodePtr> exchanged = Exchange(placement, last_id, after_search, trace);
        exchanged.has_value()) {
      if (trace != nullptr && trace->WantsDecision("exchange_aggregates")) {
        trace->Decision("placement", "exchange_aggregates", TraceOutcome::kApplied,
                        VerdictReason(placement.verdict),
                        {{"node_id", trace->NodeId(here)},
                         {"join_id", trace->NodeId(placement.join)},
                         {"result_id", trace->NodeId(*exchanged)},
                         {"joins_down", placement.joins_down}});
      }
      return *exchanged;
    }
  }
  return here;
}

std::vector<AggregatePlacement> AggregatePlacements(const LogicalPlan& plan) {
  std::vector<AggregatePlacement> out;
  Walk(plan.root, out);
  return out;
}

}  // namespace antb1::plan
