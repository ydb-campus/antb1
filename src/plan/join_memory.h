#pragma once

#include <algorithm>
#include <cstdint>
#include <limits>
#include <optional>

#include <arrow/type.h>

#include "antb1/common/int128.h"
#include "antb1/plan/join_kind.h"
#include "antb1/plan/types.h"

#include "join_statistics.h"

namespace antb1::plan {

// Private estimates for one region (ADR 0044, J14). A streaming subtree can
// keep builds alive long after its own largest allocation has gone away.
struct JoinMemory {
  int64_t peak = 0;
  int64_t retained = 0;
};

inline int64_t JoinFieldBytes(LogicalType type) {
  const int64_t bits = ToArrow(type)->bit_width();
  return bits > 0 ? (bits + 7) / 8 : 32;
}

// A JoinRowRef takes eight bytes. Allow another 24 for the key slot and
// bucket index in a keyed table. Direct indexing and key filters can change
// that balance. A preserved build tracks matches in 64-bit words.
inline int64_t JoinBuildBytes(std::optional<int64_t> rows, int64_t width, JoinKind kind,
                              BuildSide side, bool keyed) {
  if (!rows) {
    return std::numeric_limits<int64_t>::max();
  }
  const Int128 held = *rows;
  const Int128 marks = EmitsBuildRows(kind, side) ? ((held + 63) / 64) * 8 : 0;
  return SaturatedEstimate((held * (Int128{width} + (keyed ? 32 : 8))) + marks);
}

// Match state belongs to the probe rows. Pair slots and gathers follow
// output rows instead: even one probe can fill a whole batch. A preserved
// build can also emit its payload after the probe has ended.
inline int64_t JoinProbeBytes(std::optional<int64_t> rows, std::optional<int64_t> output,
                              int64_t width, JoinKind kind, BuildSide side, bool keyed,
                              int64_t batch_size) {
  const auto batch = std::max<int64_t>(1, batch_size);
  const auto probes = std::min(batch, rows.value_or(batch));
  const auto emitted = std::min(batch, output.value_or(batch));
  const Int128 matches = keyed ? Int128{probes} * 8 : 0;
  const Int128 slots = Int128{emitted} * (Int128{width} + 8);
  if (Traits(kind).outputs_right) {
    return SaturatedEstimate(matches + slots);
  }
  return SaturatedEstimate(EmitsBuildRows(kind, side) ? std::max(matches, slots) : matches);
}

// The build child's tables coexist with the new table during construction,
// then retire. The completed table stays live through the probe's setup.
// Its own probe window overlaps the probe's steady state, not its setup peak.
inline JoinMemory CombineJoinMemory(JoinMemory build, JoinMemory probe, int64_t bytes,
                                    int64_t window = 0) {
  const auto retained = SaturatedEstimate(Int128{bytes} + window + probe.retained);
  const auto overlap = SaturatedEstimate(Int128{bytes} + std::max(build.retained, probe.peak));
  return {.peak = std::max({build.peak, overlap, retained}), .retained = retained};
}

inline bool FitsJoinMemory(int64_t peak, std::optional<int64_t> limit) {
  return !limit || peak <= *limit;
}

inline bool BetterJoinOrder(int64_t cost, int64_t peak, int64_t incumbent_cost,
                            int64_t incumbent_peak, std::optional<int64_t> limit) {
  const bool fits = FitsJoinMemory(peak, limit);
  return fits != FitsJoinMemory(incumbent_peak, limit) ? fits : cost < incumbent_cost;
}

// Only compare alternatives with the same logical and row properties.
// A child already over budget cannot fit in any ancestor. Otherwise a
// smaller retained set can still matter even when both children fit now.
inline bool DominatesJoinOrder(int64_t cost, JoinMemory memory, int64_t other_cost,
                               JoinMemory other, std::optional<int64_t> limit) {
  return cost <= other_cost && (!limit || other.peak > *limit ||
                                (memory.peak <= other.peak && memory.retained <= other.retained));
}

}  // namespace antb1::plan
