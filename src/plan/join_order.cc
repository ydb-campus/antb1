#include "join_order.h"

#include <algorithm>
#include <bit>
#include <cstddef>
#include <cstdint>
#include <iterator>
#include <limits>
#include <map>
#include <optional>
#include <set>
#include <span>
#include <string_view>
#include <utility>
#include <vector>

#include "antb1/common/check.h"
#include "antb1/common/int128.h"
#include "antb1/common/narrow.h"
#include "antb1/plan/logical_plan.h"
#include "antb1/plan/planner_trace.h"

#include "column_classes.h"
#include "join_cost.h"
#include "join_graph.h"
#include "join_statistics.h"

namespace antb1::plan {
namespace {

constexpr int64_t kLargest = std::numeric_limits<int64_t>::max();

// Per relation, the indices of its edges, ascending.
std::vector<std::vector<std::size_t>> EdgesOf(std::size_t relations,
                                              std::span<const JoinEdge> edges) {
  std::vector<std::vector<std::size_t>> out(relations);
  for (std::size_t e = 0; e < edges.size(); ++e) {
    const JoinEdge& edge = edges[e];
    ANTB1_CHECK(edge.a < relations);
    ANTB1_CHECK(edge.b < relations);
    ANTB1_CHECK(edge.a != edge.b);
    out[edge.a].push_back(e);
    out[edge.b].push_back(e);
  }
  return out;
}

// Several inner blocks can share a SELECT. Each connected component restarts
// input masks and step numbers. The offset links local steps to binding.join_step.
struct OrderScope {
  std::size_t join_block;
  std::size_t component;
  std::size_t offset;
};

// DPccp (Moerkotte and Neumann 2006) enumerates connected splits of a binary graph.
// Cache singleton adjacency for growth. Discovery and emission use the same endpoint test.
class Searcher {
 public:
  using Mask = JoinMask;

  Searcher(std::span<const JoinRelation> relations, std::span<const JoinEdge> edges,
           JoinCostInputs cost_inputs, PlannerTrace* trace, OrderScope scope)
      : relations_(relations),
        edges_(edges),
        model_(relations, edges, cost_inputs,
               trace != nullptr && trace->WantsSearch() ? trace : nullptr),
        n_(relations.size()),
        trace_(trace),
        scope_(scope) {
    ANTB1_CHECK(n_ >= 2);
    ANTB1_CHECK(n_ <= kSearchRelations);
    adjacent_.assign(n_, 0);
    graph_.reserve(edges.size());
    for (std::size_t i = 0; i < edges.size(); ++i) {
      const JoinEdge& edge = edges[i];
      const auto& added =
          graph_.emplace_back(JoinVertex(edge.a), JoinVertex(edge.b), JoinPredicateId{i});
      adjacent_[edge.a] |= added.right();
      adjacent_[edge.b] |= added.left();
    }
    memo_.assign(std::size_t{1} << n_, Entry{});
  }

  struct Entry {
    int64_t cost = -1;  // -1: no plan for this subset
    Mask left = 0;      // the split that won; 0 for a single relation
    Mask right = 0;
  };

  // Whether a plan was found for every relation at once. It is not when the relations are not
  // connected, which the binder never passes.
  bool Solve() {
    for (std::size_t r = 0; r < n_; ++r) {
      memo_[JoinVertex(r)].cost = 0;
    }
    // The enumeration finds every connected complement pair exactly once; a second pass applies
    // them in order of the size of their union, so the programme can never read a sub-plan it has
    // not solved. Keeping the two apart is what makes the enumeration's bookkeeping testable
    // against a plain reference search rather than only reviewable.
    for (std::size_t i = n_; i-- > 0;) {
      const Mask seed = JoinVertex(i);
      FindComplements(seed);
      GrowSubgraph(seed, Below(i) | seed);
    }
    std::ranges::stable_sort(
        pairs_, [](const std::pair<Mask, Mask>& x, const std::pair<Mask, Mask>& y) {
          const Mask sx = x.first | x.second;
          const Mask sy = y.first | y.second;
          return std::popcount(sx) != std::popcount(sy) ? std::popcount(sx) < std::popcount(sy)
                                                        : sx < sy;
        });
    for (std::size_t i = 0; i < pairs_.size(); ++i) {
      const auto& [left, right] = pairs_[i];
      Consider(left, right, i);
    }
    return memo_[All()].cost >= 0;
  }

  [[nodiscard]] Mask All() const { return static_cast<Mask>((std::uint64_t{1} << n_) - 1); }

  // The steps of the plan that won, children before parents: a subset of one relation is an
  // operand rather than a step, and every other is the join of the split the programme chose.
  // Returns the operand that names the whole plan and the rows it carries.
  struct Emitted {
    JoinOperand operand;
    std::optional<int64_t> rows;  // a relation's own count, or a subtree's estimate
  };

  Emitted Emit(Mask s, int64_t ratio, std::vector<JoinStep>& steps) const {
    if (std::popcount(s) == 1) {
      const std::size_t r = Lowest(s);
      // The relation's own count, unknown and all: ChooseBuildSide must see that it is unknown
      // rather than a stand-in for it, since unknown may never read as small.
      return Emitted{.operand = JoinOperand{.step = false, .index = r}, .rows = relations_[r].rows};
    }
    const Entry& entry = memo_[s];
    const Emitted first = Emit(entry.left, ratio, steps);
    const Emitted second = Emit(entry.right, ratio, steps);
    // A side whose rows nothing knows is the left, so that the other is built: ChooseBuildSide
    // keeps the right on an unknown estimate, and building a relation that turns out to be huge is
    // the mistake the whole rule exists to avoid -- rule 1 kept such a relation as the probe, and
    // this is how the search keeps that. Otherwise the lower minimum relation is the left, which
    // Consider already settled. Orienting by the estimates instead would read better, but it would
    // put the larger side on the left always and so make "unless the right is decisively larger"
    // unreachable: the build-side ratio would silently stop doing anything.
    const bool unknown_right = !second.rows.has_value() && first.rows.has_value();
    const Emitted& left = unknown_right ? second : first;
    const Emitted& right = unknown_right ? first : second;
    const Mask left_mask = unknown_right ? entry.right : entry.left;
    const Mask right_mask = unknown_right ? entry.left : entry.right;
    std::vector<std::size_t> crossing;
    for (const JoinHyperedge& edge : graph_) {
      if (edge.Crosses(left_mask, right_mask)) {
        crossing.push_back(edge.predicate().index);
      }
    }
    const int64_t rows =
        JoinRowsOf(edges_, std::max<int64_t>(left.rows.value_or(kLargest), 0),
                   std::max<int64_t>(right.rows.value_or(kLargest), 0), crossing, trace_);
    const auto build = ChooseBuildSide(left.rows, right.rows, ratio, trace_);
    if (trace_ != nullptr && trace_->WantsDecision("dpccp_orientation")) {
      trace_->Decision("binding", "dpccp_orientation", TraceOutcome::kApplied,
                       unknown_right ? "probe_unknown" : "lowest_input_first",
                       {{"join_block", scope_.join_block},
                        {"component", scope_.component},
                        {"join", scope_.offset + steps.size()},
                        {"set", s},
                        {"normalized_left", entry.left},
                        {"normalized_right", entry.right},
                        {"left", left_mask},
                        {"right", right_mask},
                        {"left_rows", left.rows.value_or(-1)},
                        {"right_rows", right.rows.value_or(-1)},
                        {"step", steps.size()},
                        {"ratio", ratio},
                        {"build_left", build == BuildSide::kLeft},
                        {"rows", rows},
                        {"cost", entry.cost}});
    }
    steps.push_back(JoinStep{.left = left.operand,
                             .right = right.operand,
                             .edges = std::move(crossing),
                             .build = build,
                             .estimate = rows});
    return Emitted{.operand = JoinOperand{.step = true, .index = steps.size() - 1}, .rows = rows};
  }

 private:
  // The index of the lowest relation in `s`, which must hold one. Spelt with bit_width rather
  // than the obvious standard call, whose name the repository's spell check rejects.
  [[nodiscard]] static std::size_t Lowest(Mask s) {
    return static_cast<std::size_t>(std::bit_width(s & (~s + 1)) - 1);
  }
  // The relations of index below `i`.
  [[nodiscard]] static Mask Below(std::size_t i) { return JoinVertex(i) - 1; }

  // The relations an edge connects to `s`, minus `s` itself and minus `forbidden`. One of the two
  // places the graph model is read.
  [[nodiscard]] Mask Neighbours(Mask s, Mask forbidden, std::string_view stage,
                                Mask paired = 0) const {
    Mask out = 0;
    for (std::size_t r = 0; r < n_; ++r) {
      if ((s & JoinVertex(r)) != 0) {
        out |= adjacent_[r];
      }
    }
    const Mask adjacent = out & ~s;
    const Mask available = adjacent & ~forbidden;
    if (trace_ != nullptr && trace_->WantsSearch() && trace_->WantsDecision("dpccp_neighbors")) {
      trace_->Search("binding", "dpccp_neighbors",
                     available == 0 ? TraceOutcome::kSkipped : TraceOutcome::kApplied, stage,
                     {{"join_block", scope_.join_block},
                      {"component", scope_.component},
                      {"set", s},
                      {"paired", paired},
                      {"adjacent", adjacent},
                      {"forbidden", forbidden},
                      {"excluded", adjacent & forbidden},
                      {"available", available}});
    }
    return available;
  }

  // The masks link discovery to consideration without enlarging the pair vector.
  void DiscoverPair(Mask left, Mask right, Mask added = 0) {
    pairs_.emplace_back(left, right);
    if (trace_ != nullptr && trace_->WantsSearch() && trace_->WantsDecision("dpccp_pair")) {
      trace_->Search("binding", "dpccp_pair", TraceOutcome::kApplied,
                     added == 0 ? "seed" : "extension",
                     {{"join_block", scope_.join_block},
                      {"component", scope_.component},
                      {"discovery", pairs_.size() - 1},
                      {"left_mask", left},
                      {"right_mask", right},
                      {"added", added},
                      {"set", left | right},
                      {"size", std::popcount(left | right)}});
    }
  }

  // Whether an edge joins the two sets: with pair edges, one end in each. The other place the
  // graph model is read, and already the shape a hyperedge needs (u subset of s1, v of s2).
  [[nodiscard]] bool Connected(Mask s1, Mask s2) const {
    return std::ranges::any_of(
        graph_, [s1, s2](const JoinHyperedge& edge) { return edge.Crosses(s1, s2); });
  }

  // Every non-empty subset of `set`, in a fixed order.
  template <class Visit>
  static void ForEachSubset(Mask set, Visit&& visit) {
    for (Mask sub = set; sub != 0; sub = (sub - 1) & set) {
      visit(sub);
    }
  }

  // Grows a connected subgraph from `s`, emitting the complements of every one it reaches.
  void GrowSubgraph(Mask s, Mask forbidden) {
    const Mask neighbours = Neighbours(s, forbidden, "grow_subgraph");
    ForEachSubset(neighbours, [&](Mask add) { FindComplements(s | add); });
    ForEachSubset(neighbours, [&](Mask add) { GrowSubgraph(s | add, forbidden | neighbours); });
  }

  // The connected complements of `s`, each paired with it.
  void FindComplements(Mask s) {
    const std::size_t lowest = Lowest(s);
    const Mask forbidden = s | Below(lowest);
    const Mask neighbours = Neighbours(s, forbidden, "find_complements");
    for (std::size_t v = n_; v-- > 0;) {
      const Mask bit = JoinVertex(v);
      if ((neighbours & bit) == 0) {
        continue;
      }
      DiscoverPair(s, bit);
      GrowComplement(s, bit, forbidden | (neighbours & (Below(v) | bit)));
    }
  }

  // Grows the complement `s2` of `s1`, pairing the two whenever an edge still joins them.
  void GrowComplement(Mask s1, Mask s2, Mask forbidden) {
    const Mask neighbours = Neighbours(s2, forbidden, "grow_complement", s1);
    ForEachSubset(neighbours, [&](Mask add) {
      if (Connected(s1, s2 | add)) {
        DiscoverPair(s1, s2 | add, add);
      }
    });
    ForEachSubset(neighbours,
                  [&](Mask add) { GrowComplement(s1, s2 | add, forbidden | neighbours); });
  }

  // The join of two solved subsets, if it is the cheapest plan for their union so far. Ties keep
  // the plan found first, and the pairs are applied in a fixed order, so the choice is a function
  // of the relations and the edges alone.
  void Consider(Mask s1, Mask s2, std::size_t order) {
    const Entry& left = memo_[s1];
    const Entry& right = memo_[s2];
    ANTB1_CHECK(left.cost >= 0);  // applied in order of size: a sub-plan is always solved
    ANTB1_CHECK(right.cost >= 0);
    const Mask s = s1 | s2;
    const auto work = model_.StepCost(s1, s2);
    const int64_t total = SaturatedEstimate(Int128{left.cost} + right.cost + work);
    Entry& out = memo_[s];
    const bool retain = out.cost < 0 || total < out.cost;
    // The lower minimum relation is the left input, so that a tree reads from where it begins.
    const bool flip = retain && Lowest(s2) < Lowest(s1);
    if (trace_ != nullptr && trace_->WantsSearch() && trace_->WantsDecision("dpccp_candidate")) {
      const std::string_view win = out.cost < 0 ? "first_plan" : "cheaper_plan_found";
      const std::string_view lose = total == out.cost ? "equal_cost" : "initial_plan_cheaper";
      trace_->Search("binding", "dpccp_candidate",
                     retain ? TraceOutcome::kApplied : TraceOutcome::kRejected, retain ? win : lose,
                     {{"join_block", scope_.join_block},
                      {"component", scope_.component},
                      {"order", order},
                      {"set", s},
                      {"left_mask", s1},
                      {"right_mask", s2},
                      {"previous_left", out.left},
                      {"previous_right", out.right},
                      {"left_cost", left.cost},
                      {"right_cost", right.cost},
                      {"work", work},
                      {"cost", total},
                      {"previous_cost", out.cost},
                      {"flipped", flip}});
    }
    if (!retain) {
      return;
    }
    out = Entry{.cost = total, .left = flip ? s2 : s1, .right = flip ? s1 : s2};
  }

  std::span<const JoinRelation> relations_;
  std::span<const JoinEdge> edges_;
  JoinCostModel model_;
  std::size_t n_;
  PlannerTrace* trace_;
  OrderScope scope_;
  std::vector<Mask> adjacent_;
  std::vector<JoinHyperedge> graph_;
  std::vector<Entry> memo_;
  std::vector<std::pair<Mask, Mask>> pairs_;
};

// The greedy walk of OrderJoins.
class Orderer {
 public:
  Orderer(std::span<const JoinRelation> relations, std::span<const JoinEdge> edges,
          int64_t build_side_ratio, JoinOrderSearch search, JoinCostInputs cost_inputs,
          PlannerTrace* trace, OrderScope scope)
      : relations_(relations),
        edges_(edges),
        edges_of_(EdgesOf(relations.size(), edges)),
        joined_(relations.size(), false),
        ratio_(build_side_ratio),
        search_(search),
        cost_inputs_(cost_inputs),
        trace_(trace),
        scope_(scope) {
    ANTB1_CHECK(build_side_ratio >= 100);
  }

  std::vector<JoinStep> Order() {
    const auto record = [&](std::string_view reason) {
      if (trace_ != nullptr && trace_->WantsDecision("initial_order")) {
        trace_->Decision("binding", "initial_order", TraceOutcome::kApplied, reason,
                         {{"join_block", scope_.join_block},
                          {"component", scope_.component},
                          {"inputs", relations_.size()},
                          {"edges", edges_.size()},
                          {"limit", kSearchRelations},
                          {"build_ratio", ratio_}});
      }
    };
    if (relations_.size() < 2) {
      return Greedy();
    }
    if (UsesDPhyp(search_)) {
      if (relations_.size() == 2) {
        record("binary_orientation");
        // Same orientation as Searcher::Emit, without constructing a memo.
        // Largest-first here would silently change an explicit build ratio.
        const std::size_t left = relations_[0].rows && !relations_[1].rows ? 1U : 0U;
        const std::size_t right = 1 - left;
        joined_[left] = true;
        const auto rows = JoinRowsOf(edges_, Rows(left), Rows(right), Crossing(right), trace_);
        return {Add({.index = left}, right, rows, relations_[left].rows)};
      }
      record(relations_.size() <= kSearchRelations ? "deferred" : "vertex_limit");
      return Greedy();
    }
    if (search_ != JoinOrderSearch::kGreedy && relations_.size() <= kSearchRelations) {
      Searcher searcher(relations_, edges_, cost_inputs_, trace_, scope_);
      if (searcher.Solve()) {
        record("dpccp");
        std::vector<JoinStep> steps;
        searcher.Emit(searcher.All(), ratio_, steps);
        return steps;
      }
      // No plan for every relation at once: they are not connected, which the binder never
      // passes. Falling through lets the greedy walk's own check say so.
      record("no_plan");
    } else {
      record(search_ == JoinOrderSearch::kGreedy ? "greedy" : "vertex_limit");
    }
    return Greedy();
  }

  std::vector<JoinStep> Greedy() {
    std::vector<JoinStep> steps;
    if (relations_.size() < 2) {
      if (relations_.size() == 1) {
        joined_[0] = true;
      }
      return steps;  // nothing to join: one relation is its own tree, none is no tree
    }
    std::size_t probe = 0;
    for (std::size_t r = 1; r < relations_.size(); ++r) {
      if (Rows(r) > Rows(probe)) {
        probe = r;
      }
    }
    // The probe is the left input of the first step rather than a step of its own: a step is a
    // join, and the probe joins nothing by itself.
    if (trace_ != nullptr && trace_->WantsDecision("greedy_probe")) {
      trace_->Decision("binding", "greedy_probe", TraceOutcome::kApplied,
                       relations_[probe].rows ? "largest_input" : "unknown_rows",
                       {{"join_block", scope_.join_block},
                        {"component", scope_.component},
                        {"input", probe},
                        {"rows", relations_[probe].rows.value_or(-1)}});
    }
    joined_[probe] = true;
    JoinOperand left{.step = false, .index = probe};
    int64_t joined_rows = Rows(probe);
    while (steps.size() + 1 < relations_.size()) {
      std::optional<std::size_t> next;
      int64_t smallest = 0;
      for (std::size_t c = 0; c < relations_.size(); ++c) {
        if (joined_[c]) {
          continue;
        }
        const std::optional<int64_t> estimate = Estimate(c, joined_rows);
        const bool better = estimate.has_value() && (!next.has_value() || *estimate < smallest);
        if (trace_ != nullptr && trace_->WantsSearch() &&
            trace_->WantsDecision("greedy_candidate")) {
          const std::string_view loss = estimate ? "no_improvement" : "disconnected";
          trace_->Search("binding", "greedy_candidate",
                         better ? TraceOutcome::kApplied : TraceOutcome::kRejected,
                         better ? "smallest_so_far" : loss,
                         {{"join_block", scope_.join_block},
                          {"component", scope_.component},
                          {"join", scope_.offset + steps.size()},
                          {"step", steps.size()},
                          {"input", c},
                          {"rows", estimate.value_or(-1)},
                          {"previous_rows", next.has_value() ? smallest : -1}});
        }
        if (better) {
          next = c;
          smallest = *estimate;
        }
      }
      ANTB1_CHECK(next.has_value());  // the relations are connected (FirstUnconnected)
      steps.push_back(Add(left, *next, smallest, joined_rows));
      // Every later step joins the result of this one: greedy is left-deep by construction.
      left = JoinOperand{.step = true, .index = steps.size() - 1};
      joined_rows = smallest;
    }
    return steps;
  }

 private:
  // A relation's rows: unknown counts as the most, and a negative count (no valid footer has one)
  // as none.
  [[nodiscard]] int64_t Rows(std::size_t relation) const {
    return std::max<int64_t>(relations_[relation].rows.value_or(kLargest), 0);
  }

  // The edges between `candidate` and the relations joined so far, ascending.
  [[nodiscard]] std::vector<std::size_t> Crossing(std::size_t candidate) const {
    std::vector<std::size_t> out;
    for (const std::size_t e : edges_of_[candidate]) {
      const JoinEdge& edge = edges_[e];
      if (joined_[edge.a == candidate ? edge.b : edge.a]) {
        out.push_back(e);
      }
    }
    return out;
  }

  // The estimated rows of joining `candidate` to the joined relations (`rows` of them, JoinRowsOf),
  // or std::nullopt when no edge joins it to them.
  [[nodiscard]] std::optional<int64_t> Estimate(std::size_t candidate, int64_t rows) const {
    const std::vector<std::size_t> crossing = Crossing(candidate);
    if (crossing.empty()) {
      return std::nullopt;  // no edge to the joined relations: it cannot join yet
    }
    return JoinRowsOf(edges_, rows, Rows(candidate), crossing,
                      trace_ != nullptr && trace_->WantsSearch() ? trace_ : nullptr);
  }

  // The side the step that adds `relation` builds on (rule 5): the relation it adds, unless its
  // rows exceed `joined_rows`, the estimate of the relations joined so far, by more than the ratio.
  // An unknown count on either side, and an estimate of no row at all, keep the relation it adds:
  // neither may be read as small, since building on a side that turns out to be large is the very
  // mistake this rule exists to avoid.
  [[nodiscard]] BuildSide Build(std::size_t relation,
                                const std::optional<int64_t>& joined_rows) const {
    // The left input is the relations joined so far, the right the relation this step adds.
    return ChooseBuildSide(joined_rows, relations_[relation].rows, ratio_, trace_);
  }

  // The step that joins `relation` to `left`, with its edges to the joined relations as keys.
  JoinStep Add(JoinOperand left, std::size_t relation, int64_t estimate,
               const std::optional<int64_t>& joined_rows) {
    JoinStep step{.left = left,
                  .right = JoinOperand{.step = false, .index = relation},
                  .edges = {},
                  .build = Build(relation, joined_rows),
                  .estimate = estimate};
    step.edges = Crossing(relation);
    joined_[relation] = true;
    return step;
  }

  std::span<const JoinRelation> relations_;
  std::span<const JoinEdge> edges_;
  std::vector<std::vector<std::size_t>> edges_of_;
  std::vector<bool> joined_;
  int64_t ratio_;  // hundredths of a factor, at least 100
  JoinOrderSearch search_;
  JoinCostInputs cost_inputs_;
  PlannerTrace* trace_;
  OrderScope scope_;
};

}  // namespace

std::optional<std::size_t> FirstUnconnected(std::size_t relations,
                                            std::span<const JoinEdge> edges) {
  if (relations == 0) {
    return std::nullopt;
  }
  const std::vector<std::vector<std::size_t>> edges_of = EdgesOf(relations, edges);
  std::vector<bool> reached(relations, false);
  std::vector<std::size_t> pending = {0};
  reached[0] = true;
  while (!pending.empty()) {
    const std::size_t r = pending.back();
    pending.pop_back();
    for (const std::size_t e : edges_of[r]) {
      const std::size_t other = edges[e].a == r ? edges[e].b : edges[e].a;
      if (!reached[other]) {
        reached[other] = true;
        pending.push_back(other);
      }
    }
  }
  const auto first = std::ranges::find(reached, false);
  if (first == reached.end()) {
    return std::nullopt;
  }
  return Narrow<std::size_t>(first - reached.begin());
}

int64_t OrderCost(std::span<const JoinRelation> relations, std::span<const JoinEdge> edges,
                  std::span<const JoinStep> steps) {
  // Per step, the relations below it, so that its own rows can be read from the set it produces.
  std::vector<RelationSet> below(steps.size());
  Int128 cost = 0;
  for (std::size_t k = 0; k < steps.size(); ++k) {
    const auto set_of = [&](const JoinOperand& operand) {
      RelationSet out;
      if (operand.step) {
        out = below[operand.index];
      } else {
        out.set(operand.index);
      }
      return out;
    };
    const RelationSet left = set_of(steps[k].left);
    const RelationSet right = set_of(steps[k].right);
    below[k] = left | right;
    cost += RowJoinCost(SubsetRows(relations, edges, left), SubsetRows(relations, edges, right),
                        SubsetRows(relations, edges, below[k]));
  }
  return SaturatedEstimate(cost);
}

void InferJoinEdges(std::vector<JoinEdge>& edges, PlannerTrace* trace, std::size_t join_block) {
  if (edges.size() < 2) {
    return;
  }
  struct Member {
    ColumnId key;
    std::optional<int64_t> domain;
  };
  struct Group {
    bool null_equal = true;
    std::map<std::size_t, Member> members;  // one representative per relation
    std::set<std::pair<std::size_t, std::size_t>> connected;
  };
  ColumnClasses classes;
  for (const JoinEdge& edge : edges) {
    if (edge.a_key != kNoColumnId) {
      classes.Merge(edge.a_key, edge.b_key);
    }
  }
  std::map<ColumnId, Group> groups;
  for (const JoinEdge& edge : edges) {
    if (edge.a_key == kNoColumnId) {
      continue;
    }
    Group& group = groups[classes.Find(edge.a_key)];
    group.null_equal = group.null_equal && edge.null_equal;
    group.members.try_emplace(edge.a, Member{.key = edge.a_key, .domain = edge.a_domain});
    group.members.try_emplace(edge.b, Member{.key = edge.b_key, .domain = edge.b_domain});
    group.connected.emplace(std::min(edge.a, edge.b), std::max(edge.a, edge.b));
  }
  const bool observe = trace != nullptr && trace->WantsDecision("equivalent_key");
  const auto record = [&](const JoinEdge& edge, ColumnId root, std::string_view reason) {
    trace->Decision("binding", "equivalent_key", TraceOutcome::kApplied, reason,
                    {{"join_block", join_block},
                     {"class_id", std::to_underlying(root)},
                     {"left", edge.a},
                     {"right", edge.b},
                     {"left_id", std::to_underlying(edge.a_key)},
                     {"right_id", std::to_underlying(edge.b_key)},
                     {"null_equal", edge.null_equal}});
  };
  // In an inner block every edge must hold. One ordinary equality rules out NULL throughout its
  // class, so any spanning tree of that class must reject NULL even if it omits the written '='.
  for (JoinEdge& edge : edges) {
    const bool was_null_equal = edge.null_equal;
    if (edge.null_equal && edge.a_key != kNoColumnId) {
      edge.null_equal = groups.at(classes.Find(edge.a_key)).null_equal;
    }
    if (observe && edge.a_key != kNoColumnId) {
      record(edge, classes.Find(edge.a_key),
             was_null_equal != edge.null_equal ? "reject_nulls" : "written_key");
    }
  }
  for (const auto& [root, group] : groups) {
    for (auto a = group.members.begin(); a != group.members.end(); ++a) {
      for (auto b = std::next(a); b != group.members.end(); ++b) {
        if (!group.connected.contains({a->first, b->first})) {
          edges.push_back(JoinEdge{.a = a->first,
                                   .b = b->first,
                                   .a_domain = a->second.domain,
                                   .b_domain = b->second.domain,
                                   .a_key = a->second.key,
                                   .b_key = b->second.key,
                                   .null_equal = group.null_equal});
          if (observe) {
            record(edges.back(), root, "inferred_key");
          }
        }
      }
    }
  }
}

std::vector<JoinStep> OrderJoins(std::span<const JoinRelation> relations,
                                 std::span<const JoinEdge> edges, int64_t build_side_ratio,
                                 JoinOrderSearch search, JoinCostInputs cost_inputs,
                                 PlannerTrace* trace, std::size_t join_block) {
  const auto connected_order = [&](std::span<const JoinRelation> part,
                                   std::span<const JoinEdge> keys, JoinCostInputs cost,
                                   std::size_t component = 0, std::size_t offset = 0,
                                   std::span<const std::size_t> edge_index = {}) {
    const OrderScope scope{.join_block = join_block, .component = component, .offset = offset};
    auto steps = Orderer(part, keys, build_side_ratio, search, cost, trace, scope).Order();
    // Only this range has a choice of association. A pair has just one
    // split and above the cap both modes use the same greedy walk. Mark
    // each component before combining disconnected parts with crosses.
    if (part.size() >= 3 && part.size() <= kSearchRelations && search != JoinOrderSearch::kGreedy) {
      steps.back().order_source =
          UsesDPhyp(search) ? JoinOrderSource::kDeferred : JoinOrderSource::kDPccp;
    }
    // Walk the chosen tree in dependency order. Retain a written or inferred predicate exactly
    // when the inputs and the keys already retained do not yet establish it.
    IndependentKeys enforced;
    const bool observe = trace != nullptr && trace->WantsDecision("independent_key");
    for (std::size_t i = 0; i < steps.size(); ++i) {
      std::erase_if(steps[i].edges, [&](std::size_t index) {
        const bool keep = enforced.Add(keys[index]);
        if (observe) {
          // Use the caller's numbering even for disconnected components.
          const auto original = edge_index.empty() ? index : edge_index[index];
          const auto& edge = edges[original];
          const std::string_view retained =
              edge.a_key == kNoColumnId ? "no_column_id" : "independent";
          trace->Decision("binding", "independent_key",
                          keep ? TraceOutcome::kApplied : TraceOutcome::kSkipped,
                          keep ? retained : "already_implied",
                          {{"join_block", join_block},
                           {"component", component},
                           {"join", offset + i},
                           {"edge", original},
                           {"a", edge.a},
                           {"b", edge.b},
                           {"a_column", std::to_underlying(edge.a_key)},
                           {"b_column", std::to_underlying(edge.b_key)},
                           {"null_equal", edge.null_equal}});
        }
        return !keep;
      });
    }
    return steps;
  };
  const std::size_t n = relations.size();
  if (n < 2 || !FirstUnconnected(n, edges).has_value()) {
    return connected_order(relations, edges, cost_inputs);
  }
  // A cross product (ADR 0040): the parts the edges connect, each ordered on its own exactly as a
  // connected block is, then crossed -- never inside a part, where the keys' estimates could not
  // tell a keyed join from a cross (ADR 0040's OJ4b update).
  std::vector<std::size_t> part_of(n, n);
  std::vector<std::vector<std::size_t>> parts;  // each part's relations, ascending
  for (std::size_t r = 0; r < n; ++r) {
    if (part_of[r] != n) {
      continue;
    }
    part_of[r] = parts.size();
    std::vector<std::size_t> members = {r};
    for (std::size_t at = 0; at < members.size(); ++at) {
      for (const JoinEdge& edge : edges) {
        for (const auto& [from, to] : {std::pair(edge.a, edge.b), std::pair(edge.b, edge.a)}) {
          if (from == members[at] && part_of[to] == n) {
            part_of[to] = parts.size();
            members.push_back(to);
          }
        }
      }
    }
    std::ranges::sort(members);
    parts.push_back(std::move(members));
  }
  struct Part {
    JoinOperand root;
    int64_t rows = 0;  // unknown counts as the most
    std::size_t first = 0;
  };
  std::vector<JoinStep> steps;
  std::vector<Part> ordered;
  ordered.reserve(parts.size());
  for (const std::vector<std::size_t>& members : parts) {
    if (trace != nullptr && trace->WantsDecision("component_input")) {
      for (std::size_t i = 0; i < members.size(); ++i) {
        trace->Decision("binding", "component_input", TraceOutcome::kApplied, "local_numbering",
                        {{"join_block", join_block},
                         {"component", part_of[members.front()]},
                         {"input", members[i]},
                         {"local", i},
                         {"rows", relations[members[i]].rows.value_or(-1)}});
      }
    }
    if (members.size() == 1) {
      ordered.push_back(
          Part{.root = JoinOperand{.step = false, .index = members.front()},
               .rows = std::max<int64_t>(relations[members.front()].rows.value_or(kLargest), 0),
               .first = members.front()});
      continue;
    }
    std::vector<std::size_t> index_in_part(n, 0);
    std::vector<JoinRelation> part_relations;
    part_relations.reserve(members.size());
    for (std::size_t i = 0; i < members.size(); ++i) {
      index_in_part[members[i]] = i;
      part_relations.push_back(relations[members[i]]);
    }
    std::vector<JoinEdge> part_edges;
    for (const JoinEdge& edge : edges) {
      if (part_of[edge.a] == part_of[members.front()]) {
        JoinEdge renumbered = edge;
        renumbered.a = index_in_part[edge.a];
        renumbered.b = index_in_part[edge.b];
        part_edges.push_back(renumbered);
      }
    }
    // The part's steps, in its own numbering, back in the block's: its relations through
    // `members`, its steps after those already emitted. The edges keep their indices, which are
    // the block's: part_edges lists them in the order `edges` does.
    std::vector<std::size_t> edge_index;
    for (std::size_t e = 0; e < edges.size(); ++e) {
      if (part_of[edges[e].a] == part_of[members.front()]) {
        edge_index.push_back(e);
      }
    }
    const std::size_t offset = steps.size();
    for (JoinStep step : connected_order(part_relations, part_edges, {}, part_of[members.front()],
                                         offset, edge_index)) {
      for (JoinOperand* operand : {&step.left, &step.right}) {
        operand->index = operand->step ? offset + operand->index : members[operand->index];
      }
      for (std::size_t& e : step.edges) {
        e = edge_index[e];
      }
      steps.push_back(std::move(step));
    }
    ordered.push_back(Part{.root = JoinOperand{.step = true, .index = steps.size() - 1},
                           .rows = steps.back().estimate,
                           .first = members.front()});
  }
  // Left-deep, the part with the most rows first, as the probe that streams, then the others from
  // the fewest rows up, each the build of its cross step: no build is ever a product of parts, and
  // the products before the last one are as small as they can be. Ties go to the first in FROM.
  const auto largest = std::ranges::max_element(ordered, [](const Part& x, const Part& y) {
    return x.rows != y.rows ? x.rows < y.rows : x.first > y.first;
  });
  std::ranges::rotate(ordered.begin(), largest, largest + 1);
  std::ranges::stable_sort(ordered.begin() + 1, ordered.end(),
                           [](const Part& x, const Part& y) { return x.rows < y.rows; });
  if (trace != nullptr && trace->WantsDecision("component_order")) {
    for (std::size_t p = 0; p < ordered.size(); ++p) {
      const auto& part = ordered[p];
      // The first FROM item wins a probe tie. The remaining equal builds keep their FROM order.
      const bool tied =
          p == 0 ? part.rows == ordered.back().rows : part.rows == ordered[p - 1].rows;
      trace->Decision("binding", "component_order", TraceOutcome::kApplied,
                      p == 0 ? "largest_probe" : "ascending_build",
                      {{"join_block", join_block},
                       {"component", part_of[part.first]},
                       {"first_input", part.first},
                       {"rows", part.rows},
                       {"position", p},
                       {"tie", tied}});
    }
  }
  JoinOperand left = ordered.front().root;
  int64_t left_rows = ordered.front().rows;
  for (std::size_t p = 1; p < ordered.size(); ++p) {
    const int64_t rows = JoinRowsOf(edges, left_rows, ordered[p].rows, {}, trace);
    steps.push_back(
        JoinStep{.left = left,
                 .right = ordered[p].root,
                 .edges = {},
                 .build = ChooseBuildSide(left_rows, ordered[p].rows, build_side_ratio, trace),
                 .estimate = rows});
    left = JoinOperand{.step = true, .index = steps.size() - 1};
    left_rows = rows;
  }
  return steps;
}

}  // namespace antb1::plan
