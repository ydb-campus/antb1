#pragma once

#include <cstddef>
#include <cstdint>
#include <span>
#include <vector>

#include "join_cost.h"
#include "join_graph.h"

namespace antb1::plan {

// Private search over a single inner region (ADR 0044, J2). The complete graph determines
// connectivity. Only the binary equalities in keys contribute divisors to the cost model.
// The caller supplies both views and cost inputs with the same local numbering for the search.
struct DPhypProblem {
  std::span<const JoinRelation> relations;
  std::span<const JoinEdge> keys;
  std::span<const JoinHyperedge> graph;
  JoinCostInputs inputs = {};
};

struct DPhypLimits {
  std::size_t max_work = 1'000'000;
  std::size_t max_entries = 65'536;
};

struct DPhypSplit {
  JoinMask left = 0;
  JoinMask right = 0;
  bool operator==(const DPhypSplit&) const = default;
};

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
  std::size_t work = 0;     // Growth visits and attempted oriented combinations.
  std::size_t entries = 0;  // Solved masks, including leaves.
  // Present only on success. Index by mask, starting reconstruction at memo.back().
  std::vector<DPhypEntry> memo;
};

// No Cartesian products. An empty or disconnected input has no winner. The optional test
// trace records each buildable split once, lowest vertex on the left, before orientation.
// It includes connected components of a disconnected graph and is cleared on any limit.
[[nodiscard]] DPhypResult SearchDPhyp(const DPhypProblem& problem, DPhypLimits limits = {},
                                      std::vector<DPhypSplit>* splits = nullptr);

}  // namespace antb1::plan
