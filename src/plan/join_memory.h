#pragma once

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <optional>
#include <string_view>

#include <arrow/type.h>

#include "antb1/common/int128.h"
#include "antb1/plan/join_kind.h"
#include "antb1/plan/planner_trace.h"
#include "antb1/plan/types.h"

#include "join_graph.h"
#include "join_statistics.h"

namespace antb1::plan {

// Only priced alternatives have a region-local candidate ID. Zero identifies
// a calculation outside the frontier, e.g. repricing the executable winner.
struct JoinCostTrace {
  PlannerTrace* trace = nullptr;
  JoinMask left = 0;
  JoinMask right = 0;
  std::size_t candidate = 0;
  std::size_t other = 0;
};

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
                              BuildSide side, bool keyed, const JoinCostTrace& context = {}) {
  const Int128 held = rows.value_or(0);
  const Int128 marks = EmitsBuildRows(kind, side) ? ((held + 63) / 64) * 8 : 0;
  const auto bytes = rows ? SaturatedEstimate((held * (Int128{width} + (keyed ? 32 : 8))) + marks)
                          : std::numeric_limits<int64_t>::max();
  if (context.trace != nullptr) {
    const std::string_view storage = keyed ? "keyed" : "unkeyed";
    context.trace->Decision("cost", "build_memory", TraceOutcome::kApplied,
                            rows ? storage : "unknown_rows",
                            {{"left", context.left},
                             {"right", context.right},
                             {"candidate", context.candidate},
                             {"build_left", side == BuildSide::kLeft},
                             {"rows", rows.value_or(-1)},
                             {"width", width},
                             {"keyed", keyed},
                             {"payload_bytes", rows ? SaturatedEstimate(held * width) : -1},
                             {"reference_bytes", rows ? SaturatedEstimate(held * 8) : -1},
                             {"hash_bytes", rows ? SaturatedEstimate(held * (keyed ? 24 : 0)) : -1},
                             {"match_bytes", rows ? SaturatedEstimate(marks) : -1},
                             {"build_bytes", bytes}});
  }
  return bytes;
}

// Match state belongs to the probe rows. Pair slots and gathers follow
// output rows instead: even one probe can fill a whole batch. A preserved
// build can also emit its payload after the probe has ended.
inline int64_t JoinProbeBytes(std::optional<int64_t> rows, std::optional<int64_t> output,
                              int64_t width, JoinKind kind, BuildSide side, bool keyed,
                              int64_t batch_size, const JoinCostTrace& context = {}) {
  const auto batch = std::max<int64_t>(1, batch_size);
  const auto probes = std::min(batch, rows.value_or(batch));
  const auto emitted = std::min(batch, output.value_or(batch));
  const Int128 matches = keyed ? Int128{probes} * 8 : 0;
  const Int128 slots = Int128{emitted} * (Int128{width} + 8);
  const bool both = Traits(kind).outputs_right;
  const bool emit_build = EmitsBuildRows(kind, side);
  const auto separate = emit_build ? std::max(matches, slots) : matches;
  const auto bytes = SaturatedEstimate(both ? matches + slots : separate);
  if (context.trace != nullptr) {
    const std::string_view phase = emit_build ? "separate_phases" : "matches_only";
    context.trace->Decision("cost", "probe_memory", TraceOutcome::kApplied,
                            both ? "concurrent" : phase,
                            {{"left", context.left},
                             {"right", context.right},
                             {"candidate", context.candidate},
                             {"batch_size", batch},
                             {"probe_rows", rows.value_or(-1)},
                             {"output_rows", output.value_or(-1)},
                             {"probes", probes},
                             {"emitted", emitted},
                             {"match_bytes", SaturatedEstimate(matches)},
                             {"slot_bytes", both || emit_build ? SaturatedEstimate(slots) : 0},
                             {"window_bytes", bytes}});
  }
  return bytes;
}

// The build child's tables coexist with the new table during construction,
// then retire. The completed table stays live through the probe's setup.
// Its own probe window overlaps the probe's steady state, not its setup peak.
inline JoinMemory CombineJoinMemory(JoinMemory build, JoinMemory probe, int64_t bytes,
                                    int64_t window = 0, const JoinCostTrace& context = {}) {
  const auto retained = SaturatedEstimate(Int128{bytes} + window + probe.retained);
  const auto overlap = SaturatedEstimate(Int128{bytes} + std::max(build.retained, probe.peak));
  const auto peak = std::max({build.peak, overlap, retained});
  if (context.trace != nullptr) {
    std::string_view stage = "build_child";
    if (peak != build.peak) {
      stage = build.retained >= probe.peak ? "build_overlap" : "probe_setup";
      if (peak > overlap) {
        stage = "steady_probe";
      }
    }
    context.trace->Decision("cost", "peak_memory", TraceOutcome::kApplied, stage,
                            {{"left", context.left},
                             {"right", context.right},
                             {"candidate", context.candidate},
                             {"build_bytes", bytes},
                             {"window_bytes", window},
                             {"build_peak", build.peak},
                             {"build_retained", build.retained},
                             {"probe_peak", probe.peak},
                             {"probe_retained", probe.retained},
                             {"overlap_bytes", overlap},
                             {"retained_bytes", retained},
                             {"peak_bytes", peak}});
  }
  return {.peak = peak, .retained = retained};
}

inline bool FitsJoinMemory(int64_t peak, std::optional<int64_t> limit) {
  return !limit || peak <= *limit;
}

inline bool BetterJoinOrder(int64_t cost, int64_t peak, int64_t incumbent_cost,
                            int64_t incumbent_peak, std::optional<int64_t> limit,
                            const JoinCostTrace& context = {}) {
  const bool fits = FitsJoinMemory(peak, limit);
  const bool incumbent_fits = FitsJoinMemory(incumbent_peak, limit);
  const bool better = fits != incumbent_fits ? fits : cost < incumbent_cost;
  if (context.trace != nullptr) {
    std::string_view reason = "equal_cost";
    if (fits != incumbent_fits) {
      reason = fits ? "only_candidate_fits" : "only_incumbent_fits";
    } else if (cost != incumbent_cost) {
      reason = better ? "lower_work" : "higher_work";
    }
    context.trace->Decision("cost", "preference",
                            better ? TraceOutcome::kApplied : TraceOutcome::kRejected, reason,
                            {{"candidate", context.candidate},
                             {"incumbent", context.other},
                             {"cost", cost},
                             {"incumbent_cost", incumbent_cost},
                             {"peak_bytes", peak},
                             {"incumbent_peak", incumbent_peak},
                             {"limit", limit.value_or(-1)},
                             {"fits", fits},
                             {"incumbent_fits", incumbent_fits}});
  }
  return better;
}

// Only compare alternatives with the same logical and row properties.
// A child already over budget cannot fit in any ancestor. Otherwise a
// smaller retained set can still matter even when both children fit now.
inline bool DominatesJoinOrder(int64_t cost, JoinMemory memory, int64_t other_cost,
                               JoinMemory other, std::optional<int64_t> limit,
                               const JoinCostTrace& context = {}) {
  const bool dominates =
      cost <= other_cost && (!limit || other.peak > *limit ||
                             (memory.peak <= other.peak && memory.retained <= other.retained));
  if (context.trace != nullptr) {
    std::string_view reason = "no_worse";
    if (cost > other_cost) {
      reason = "higher_work";
    } else if (!limit) {
      reason = "work_only";
    } else if (other.peak > *limit) {
      reason = "other_over_limit";
    } else if (!dominates) {
      reason = memory.peak > other.peak ? "higher_peak" : "higher_retained";
    }
    context.trace->Search("cost", "memory_dominance",
                          dominates ? TraceOutcome::kApplied : TraceOutcome::kRejected, reason,
                          {{"candidate", context.candidate},
                           {"other", context.other},
                           {"cost", cost},
                           {"other_cost", other_cost},
                           {"peak_bytes", memory.peak},
                           {"other_peak", other.peak},
                           {"retained_bytes", memory.retained},
                           {"other_retained", other.retained},
                           {"limit", limit.value_or(-1)}});
  }
  return dominates;
}

}  // namespace antb1::plan
