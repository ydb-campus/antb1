#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <string_view>
#include <utility>

#include <arrow/memory_pool.h>

#include "antb1/plan/logical_plan.h"

namespace antb1::plan {

struct JoinSearchDetails;
struct KnobContext;
class PlannerTrace;

// What a caller may tell the planner about the plan it should choose, as opposed to what the query
// means. Both passes take it -- plan::Bind chooses the initial order and build sides,
// plan::Optimize can reorder joins after unnesting -- so it
// lives here rather than in either header, which keeps the two passes siblings instead of making
// the optimizer depend on the binder's API. Every field has a default that holds for every query,
// so a caller with no opinion passes none and gets the plan the engine would choose for itself.
//
// Named for binding because that is where it started (ADR 0026's C1); it governs planning as a
// whole.
// Join ordering for the statement (ADRs 0026 and 0044).
enum class JoinOrderSearch : std::uint8_t {
  // The default cost search. Preserve the requested spelling in benchmark metadata.
  kCost,
  // ADR 0022's rule throughout: the largest relation probes, then the neighbour whose own join is
  // smallest. One join at a time, with no account of what the order costs as a whole.
  kGreedy,
  // ADR 0044. DPccp retains the binder search. DPhyp starts with a cheap
  // initial order and searches after decorrelation and predicate pushdown.
  kDPccp,
  kDPhyp,
};

// Keep binding, post-unnesting search and the execution retry on the same policy.
constexpr bool UsesDPhyp(JoinOrderSearch search) {
  return search == JoinOrderSearch::kCost || search == JoinOrderSearch::kDPhyp;
}

inline constexpr std::array<std::pair<std::string_view, JoinOrderSearch>, 4> kJoinOrderNames{{
    {"cost", JoinOrderSearch::kCost},
    {"greedy", JoinOrderSearch::kGreedy},
    {"dpccp", JoinOrderSearch::kDPccp},
    {"dphyp", JoinOrderSearch::kDPhyp},
}};

constexpr std::optional<JoinOrderSearch> ParseJoinOrder(std::string_view name) {
  for (const auto& [label, mode] : kJoinOrderNames) {
    if (name == label) {
      return mode;
    }
  }
  return std::nullopt;
}

// Statement totals for the optional benchmark diagnostics. Work includes
// discarded trials. Changed counts only replacements retained after sharing.
struct JoinSearchStats {
  int64_t search_ns = 0;
  std::size_t pairs = 0;
  std::size_t work = 0;
  std::size_t entries = 0;
  std::size_t completed = 0;
  std::size_t changed = 0;
  std::size_t declined = 0;
  std::size_t no_plan = 0;
  std::size_t vertex_limit = 0;
  std::size_t work_limit = 0;
  std::size_t memo_limit = 0;
  bool unproved_order = false;
  bool legacy_fallback = false;

  [[nodiscard]] bool NeedsLegacyPlan() const {
    return unproved_order || no_plan != 0 || vertex_limit != 0 || work_limit != 0 ||
           memo_limit != 0;
  }
};

struct BindOptions {
  // How much larger a join's build side must be than the side that probes it before the join builds
  // on the probe side instead (docs/adr/0026-join-performance.md), in hundredths of a factor: 100,
  // the default, builds on the smaller estimated side. Ties and unknown estimates keep the right.
  // Below 100 is invalid.
  int64_t build_side_ratio = kBuildSideRatio;
  // Default to DPhyp with a DPccp rebind when a provisional order is unsafe.
  JoinOrderSearch join_order = JoinOrderSearch::kCost;
  // Execution resources for costing alternative aggregate placements above UNION ALL.
  // DPhyp also uses the batch size and memory limit to price overlapping builds.
  int threads = 1;
  int64_t batch_size = int64_t{64} * 1024;
  std::optional<int64_t> memory_limit;
  // Pool for bounded table reads during binding. It must outlive the bind.
  arrow::MemoryPool* bind_pool = arrow::default_memory_pool();
  // Optional caller-owned counters for the duration of planning.
  JoinSearchStats* join_search_stats = nullptr;
  // Optional per-attempt diagnostics, independent of the statement counters.
  JoinSearchDetails* join_search_details = nullptr;
  PlannerTrace* trace = nullptr;
  // Parsed settings and evaluation history for this statement, independent of tracing.
  KnobContext* knobs = nullptr;
};

}  // namespace antb1::plan
