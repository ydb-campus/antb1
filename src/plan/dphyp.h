#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <span>
#include <vector>

#include "join_cost.h"
#include "join_graph.h"

namespace antb1::plan {

class PlannerTrace;

// Private search over a single inner region (ADR 0044, J2). The complete graph determines
// connectivity. Only the binary equalities in keys contribute divisors to the cost model.
// The caller supplies both views and cost inputs with the same local numbering for the search.
struct DPhypProblem {
  std::span<const JoinRelation> relations;
  std::span<const JoinEdge> keys;
  std::span<const JoinHyperedge> graph;
  JoinCostInputs inputs = {};
  // A caller that proves constant executable row counts can fix the
  // build side even when the work model predicts a different count.
  std::optional<BuildSide> fixed_build = std::nullopt;
};

struct DPhypLimits {
  std::size_t max_work = 1'000'000;
  std::size_t max_entries = 65'536;
  std::optional<int64_t> memory_limit;
  int64_t batch_size = int64_t{64} * 1024;
};

struct DPhypSplit {
  JoinMask left = 0;
  JoinMask right = 0;
  bool operator==(const DPhypSplit&) const = default;
};

// Undirected discovery is shared by the inner and directed planners. Buckets
// are in increasing union size. A pair still needs solved children and a legal
// operator. Work spent growing these sets counts against the same search budget.
struct DPhypPairs {
  std::array<std::vector<DPhypSplit>, kSearchRelations + 1> buckets;
  std::size_t work = 0;
  bool complete = false;
};

[[nodiscard]] DPhypPairs DiscoverDPhypPairs(std::size_t vertices,
                                            std::span<const JoinHyperedge> graph,
                                            std::size_t max_work, PlannerTrace* trace = nullptr);

struct DPhypEntry {
  int64_t cost = -1;  // A saturated cost is valid. Only -1 means no plan.
  DPhypSplit split;   // Oriented child masks, both zero for a leaf.
};

enum class DPhypStatus : std::uint8_t {
  kComplete,
  kNoPlan,  // No complete tree without cross joins. Even a connected hypergraph can lack one.
  kVertexLimit,
  kWorkLimit,
  kMemoLimit,
};

struct DPhypResult {
  DPhypStatus status = DPhypStatus::kNoPlan;
  std::size_t pairs = 0;    // Splits visited with both children solved, before orientation.
  std::size_t work = 0;     // Growth visits and attempted oriented combinations.
  std::size_t entries = 0;  // Retained entries, including leaves.
  // Present only on success. Index by mask, starting reconstruction at memo.back().
  std::vector<DPhypEntry> memo;
};

// No Cartesian products. An empty or disconnected input has no winner. The optional test
// trace records each buildable split once, lowest vertex on the left, before orientation.
// It includes connected components of a disconnected graph and is cleared on any limit.
[[nodiscard]] DPhypResult SearchDPhyp(const DPhypProblem& problem, DPhypLimits limits = {},
                                      std::vector<DPhypSplit>* splits = nullptr,
                                      PlannerTrace* trace = nullptr);

}  // namespace antb1::plan
