#pragma once

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <vector>

#include "antb1/common/narrow.h"
#include "antb1/plan/logical_plan.h"

#include "pool_vector.h"

namespace antb1::exec {

struct RankNeighborKeys {
  plan::ColumnId rank_id;
  int rank_field;
  std::vector<int> partition_fields;
};

// The sorted permutation and its inverse, both using the materialized producer's
// original row ordinals. Batch boundaries can change between the window and its readers.
struct RankNeighborLayout {
  RankNeighborLayout(plan::ColumnId id, arrow::MemoryPool* pool)
      : rank_id(id), order(pool), positions(pool), starts(pool) {}

  [[nodiscard]] int64_t bytes() const {
    return order.memory_usage() + positions.memory_usage() + starts.memory_usage();
  }

  [[nodiscard]] std::optional<std::uint32_t> Neighbor(std::size_t row, int distance) const {
    const auto position = static_cast<int64_t>(positions[row]);
    const int64_t target = position + distance;
    if (target < 0 || target >= Narrow<int64_t>(order.size())) {
      return std::nullopt;
    }
    const auto begin = std::min(position, target);
    const auto end = std::max(position, target);
    for (int64_t i = begin + 1; i <= end; ++i) {
      if (starts[Narrow<std::size_t>(i)] != 0) {
        return std::nullopt;
      }
    }
    return order[Narrow<std::size_t>(target)];
  }

  plan::ColumnId rank_id;
  PoolVector<std::uint32_t> order;
  PoolVector<std::uint32_t> positions;
  PoolVector<std::uint8_t> starts;
  bool ready = false;
};

struct RankNeighborField {
  int source;      // field of the shared result
  int distance;    // rank displacement relative to the probe reader
  int rank_shift;  // for the original reader's rank +/- 1 computation
};

}  // namespace antb1::exec
