#include "dphyp.h"

#include <algorithm>
#include <bit>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <span>
#include <string_view>
#include <utility>
#include <vector>

#include "antb1/common/check.h"
#include "antb1/common/int128.h"
#include "antb1/common/narrow.h"
#include "antb1/plan/planner_trace.h"

#include "dphyp_trace.h"
#include "join_cost.h"
#include "join_graph.h"
#include "join_statistics.h"

namespace antb1::plan {
namespace {

// The smallest numbered vertex, as a singleton mask. All callers have a nonempty set.
JoinMask First(JoinMask set) { return set & (~set + 1U); }

// Minimal far endpoints of hyperedges leaving a set. An endpoint contained in another
// makes the larger one redundant for growth, even with exclusions. Whenever the larger
// endpoint is disjoint from the forbidden set, the smaller one is too. Cache this reduction
// by source mask. All predicates remain in the original graph.
std::vector<JoinMask> Destinations(JoinMask set, std::span<const JoinHyperedge> graph,
                                   PlannerTrace* trace) {
  std::vector<JoinMask> out;
  const auto add = [&](JoinMask from, JoinMask to, JoinPredicateId predicate) {
    if ((from & set) != from || (to & set) != 0) {
      return;
    }
    const auto record = [&](TraceOutcome outcome, std::string_view reason, JoinMask other) {
      if (trace != nullptr) {
        trace->Search("dphyp", "destination", outcome, reason,
                      {{"set", set},
                       {"predicate", predicate.index},
                       {"from", from},
                       {"to", to},
                       {"other", other}});
      }
    };
    // Keep an antichain even while building the cache. Many predicates can share endpoints.
    const auto smaller =
        std::ranges::find_if(out, [to](JoinMask prior) { return (prior & to) == prior; });
    if (smaller != out.end()) {
      record(TraceOutcome::kRejected, *smaller == to ? "duplicate" : "subsumed", *smaller);
      return;
    }
    std::erase_if(out, [&](JoinMask prior) {
      if ((prior & to) != to) {
        return false;
      }
      record(TraceOutcome::kApplied, "remove_superset", prior);
      return true;
    });
    out.push_back(to);
    record(TraceOutcome::kApplied, "minimal", 0);
  };
  for (const JoinHyperedge& edge : graph) {
    add(edge.left(), edge.right(), edge.predicate());
    add(edge.right(), edge.left(), edge.predicate());
  }
  return out;
}

class PairDiscovery {
 public:
  PairDiscovery(std::size_t vertices, std::span<const JoinHyperedge> graph, std::size_t max_work,
                PlannerTrace* trace)
      : graph_(graph),
        max_work_(max_work),
        destinations_(std::size_t{1} << vertices),
        trace_(trace != nullptr && trace->WantsSearch() ? trace : nullptr) {}

  DPhypPairs Run(std::size_t vertices) {
    for (std::size_t i = vertices; i-- > 0;) {
      const JoinMask seed = JoinVertex(i);
      // Only the minimum vertex of a union may start its left side.
      if (!Grow(seed, seed - 1, [this](JoinMask left) { return Complements(left); })) {
        return std::move(pairs_);
      }
    }
    pairs_.complete = true;
    return std::move(pairs_);
  }

 private:
  bool Wants(std::string_view rule) const {
    return trace_ != nullptr && trace_->WantsDecision(rule);
  }

  std::span<const JoinMask> FarEndpoints(JoinMask set) {
    auto& destinations = destinations_[set];
    if (!destinations) {
      destinations = Destinations(set, graph_, Wants("destination") ? trace_ : nullptr);
    }
    return *destinations;
  }

  JoinMask Neighbours(JoinMask set, JoinMask forbidden, JoinMask left) {
    JoinMask seeds = 0;
    const bool observe = Wants("neighbor");
    for (const JoinMask to : FarEndpoints(set)) {
      const auto seed = First(to);
      const bool allowed = (to & forbidden) == 0;
      if (observe) {
        const bool fresh = (seed & seeds) == 0;
        const auto outcome = fresh ? TraceOutcome::kApplied : TraceOutcome::kSkipped;
        const std::string_view reason = fresh ? "seed" : "repeated_seed";
        trace_->Search(
            "dphyp", "neighbor", allowed ? outcome : TraceOutcome::kRejected,
            allowed ? reason : "forbidden",
            {{"set", set}, {"left", left}, {"forbidden", forbidden}, {"to", to}, {"seed", seed}});
      }
      if (allowed) {
        seeds |= seed;
      }
    }
    return seeds;
  }

  // A nonzero left identifies the fixed side while growing its complement. Record
  // the visit before recursion so work is the exact charge, even on a failed visit.
  template <class Visit>
  bool Grow(JoinMask set, JoinMask forbidden, const Visit& visit, JoinMask left = 0,
            JoinMask parent = 0) {
    if (pairs_.work == max_work_) {
      if (Wants("work_limit")) {
        trace_->Search("dphyp", "work_limit", TraceOutcome::kRejected,
                       left == 0 ? "left_growth" : "complement_growth",
                       {{"left", left},
                        {"set", set},
                        {"parent", parent},
                        {"added", set ^ parent},
                        {"forbidden", forbidden},
                        {"work", pairs_.work},
                        {"max_work", max_work_}});
      }
      return false;
    }
    ++pairs_.work;
    if (Wants("grow")) {
      trace_->Search("dphyp", "grow", TraceOutcome::kApplied, left == 0 ? "left" : "complement",
                     {{"left", left},
                      {"set", set},
                      {"parent", parent},
                      {"added", set ^ parent},
                      {"forbidden", forbidden},
                      {"work", pairs_.work},
                      {"max_work", max_work_}});
    }
    if (!visit(set)) {
      return false;
    }
    const JoinMask seeds = Neighbours(set, forbidden, left);
    // Every descendant has already made its choice about all seeds at this level.
    for (JoinMask add = seeds; add != 0; add = (add - 1) & seeds) {
      if (!Grow(set | add, forbidden | seeds, visit, left, set)) {
        return false;
      }
    }
    return true;
  }

  bool Complements(JoinMask left) {
    const JoinMask forbidden = left | (First(left) - 1);
    // A crossing requires a complete far endpoint. A discarded superset cannot be the
    // only witness, so the cached list also answers this test without rescanning all edges.
    const auto endpoints = FarEndpoints(left);
    const auto record = [&](JoinMask right) {
      const auto crossing =
          std::ranges::find_if(endpoints, [right](JoinMask to) { return (right & to) == to; });
      if (crossing != endpoints.end()) {
        const auto size = Narrow<std::size_t>(std::popcount(left | right));
        if (Wants("pair")) {
          trace_->Search("dphyp", "pair", TraceOutcome::kApplied, "crossing",
                         {{"left", left},
                          {"right", right},
                          {"endpoint", *crossing},
                          {"bucket", size},
                          {"position", pairs_.buckets[size].size()},
                          {"work", pairs_.work}});
        }
        pairs_.buckets[size].push_back({.left = left, .right = right});
      } else if (Wants("pair")) {
        trace_->Search("dphyp", "pair", TraceOutcome::kSkipped, "incomplete_endpoint",
                       {{"left", left}, {"right", right}, {"work", pairs_.work}});
      }
      return true;  // An incomplete endpoint can grow into a complete one.
    };
    JoinMask pending = Neighbours(left, forbidden, left);
    while (pending != 0) {
      const JoinMask seed = std::bit_floor(pending);
      pending ^= seed;  // Exclude lower seeds so only one seed can produce each complement.
      if (!Grow(seed, forbidden | pending, record, left)) {
        return false;
      }
    }
    return true;
  }

  std::span<const JoinHyperedge> graph_;
  std::size_t max_work_;
  std::vector<std::optional<std::vector<JoinMask>>> destinations_;
  PlannerTrace* trace_;
  DPhypPairs pairs_;
};

class DPhypEnumerator {
 public:
  DPhypEnumerator(const DPhypProblem& problem, DPhypLimits limits, PlannerTrace* trace)
      : graph_(problem.graph),
        trace_(trace),
        limits_(limits),
        fixed_build_(problem.fixed_build),
        model_(problem.relations, problem.keys, problem.inputs,
               trace != nullptr && trace->WantsSearch() ? trace : nullptr),
        memo_(std::size_t{1} << problem.relations.size()) {}

  DPhypResult Solve(std::size_t vertices, std::vector<DPhypSplit>* splits) {
    for (std::size_t i = vertices; i-- > 0;) {
      const JoinMask seed = JoinVertex(i);
      if (!Retain(seed, 0, {})) {
        return std::move(result_);
      }
    }
    const auto pairs = DiscoverDPhypPairs(vertices, graph_, limits_.max_work, trace_);
    result_.work = pairs.work;
    if (!pairs.complete) {
      result_.status = DPhypStatus::kWorkLimit;
      return std::move(result_);
    }
    // Stable discovery order within each size. A representative can grow into a set
    // whose own plan is impossible, so require two solved children before using a split.
    for (const auto& bucket : pairs.buckets) {
      for (const auto& [left, right] : bucket) {
        if (memo_[left].cost < 0 || memo_[right].cost < 0) {
          TraceMissingChild(trace_, left, right, memo_[left].cost < 0, memo_[right].cost < 0);
          continue;
        }
        ++result_.pairs;
        if (!Consider(left, right) || !Consider(right, left)) {
          if (splits != nullptr) {
            splits->clear();
          }
          return std::move(result_);
        }
        if (splits != nullptr) {
          splits->push_back({.left = left, .right = right});
        }
      }
    }
    if (memo_.back().cost >= 0) {
      if (trace_ != nullptr) {
        const auto& best = memo_.back();
        trace_->Search("dphyp", "winner", TraceOutcome::kApplied, "best_memo_entry",
                       {{"set", memo_.size() - 1},
                        {"left", best.split.left},
                        {"right", best.split.right},
                        {"cost", best.cost}});
      }
      result_.status = DPhypStatus::kComplete;
      result_.memo = std::move(memo_);
    }
    return std::move(result_);
  }

 private:
  bool Retain(JoinMask set, int64_t cost, DPhypSplit split, int64_t work = 0) {
    DPhypEntry& entry = memo_[set];
    const auto observe = [&](TraceOutcome outcome, std::string_view reason) {
      if (trace_ != nullptr) {
        trace_->Search("dphyp", "memo", outcome, reason,
                       {{"set", set},
                        {"left", split.left},
                        {"right", split.right},
                        {"left_cost", split.left == 0 ? 0 : memo_[split.left].cost},
                        {"right_cost", split.right == 0 ? 0 : memo_[split.right].cost},
                        {"work", work},
                        {"cost", cost},
                        {"previous_cost", entry.cost}});
      }
    };
    if (entry.cost < 0) {
      if (result_.entries == limits_.max_entries) {
        result_.status = DPhypStatus::kMemoLimit;
        observe(TraceOutcome::kRejected, "memo_limit");
        return false;
      }
      ++result_.entries;
    } else if (entry.cost <= cost) {
      observe(TraceOutcome::kRejected, entry.cost == cost ? "equal_cost" : "more_expensive");
      return true;  // A tie keeps the first orientation of the first winning split.
    }
    observe(TraceOutcome::kApplied, entry.cost < 0 ? "insert" : "cheaper_plan_found");
    entry = {.cost = cost, .split = split};
    return true;
  }

  bool Consider(JoinMask left, JoinMask right) {
    if (result_.work == limits_.max_work) {
      result_.status = DPhypStatus::kWorkLimit;
      if (trace_ != nullptr && trace_->WantsSearch() && trace_->WantsDecision("work_limit")) {
        trace_->Search("dphyp", "work_limit", TraceOutcome::kRejected, "orientation",
                       {{"left", left},
                        {"right", right},
                        {"work", result_.work},
                        {"max_work", limits_.max_work}});
      }
      return false;
    }
    ++result_.work;
    const Int128 children = Int128{memo_[left].cost} + memo_[right].cost;
    const auto work = model_.StepCost(left, right, fixed_build_);
    const int64_t total = SaturatedEstimate(children + work);
    return Retain(left | right, total, {.left = left, .right = right}, work);
  }

  std::span<const JoinHyperedge> graph_;
  PlannerTrace* trace_;
  DPhypLimits limits_;
  std::optional<BuildSide> fixed_build_;
  JoinCostModel model_;
  std::vector<DPhypEntry> memo_;
  DPhypResult result_;
};

}  // namespace

DPhypPairs DiscoverDPhypPairs(std::size_t vertices, std::span<const JoinHyperedge> graph,
                              std::size_t max_work, PlannerTrace* trace) {
  ANTB1_CHECK(vertices <= kSearchRelations);
  const JoinMask all = (JoinMask{1} << vertices) - 1;
  for (const JoinHyperedge& edge : graph) {
    ANTB1_CHECK(((edge.left() | edge.right()) & ~all) == 0);
  }
  return PairDiscovery(vertices, graph, max_work, trace).Run(vertices);
}

DPhypResult SearchDPhyp(const DPhypProblem& problem, DPhypLimits limits,
                        std::vector<DPhypSplit>* splits, PlannerTrace* trace) {
  if (splits != nullptr) {
    splits->clear();
  }
  const std::size_t n = problem.relations.size();
  if (n > kSearchRelations) {
    return {.status = DPhypStatus::kVertexLimit};
  }
  const JoinMask all = (JoinMask{1} << n) - 1;
  for (const JoinEdge& key : problem.keys) {
    ANTB1_CHECK(key.a < n);
    ANTB1_CHECK(key.b < n);
    ANTB1_CHECK(key.a != key.b);
  }
  const RelationSet outside = ~RelationSet{all};
  for (const RelationSet& comparison : problem.inputs.comparisons) {
    ANTB1_CHECK((comparison & outside).none());
  }
  for (const JoinCostColumn& column : problem.inputs.columns) {
    ANTB1_CHECK(column.relation < n);
    for (const RelationSet& use : column.uses) {
      ANTB1_CHECK((use & outside).none());
    }
  }
  return DPhypEnumerator(problem, limits, trace).Solve(n, splits);
}

}  // namespace antb1::plan
