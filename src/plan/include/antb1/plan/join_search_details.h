#pragma once

#include <cstddef>
#include <cstdint>
#include <optional>
#include <string_view>
#include <vector>

#include "antb1/plan/join_search_reason.h"

namespace antb1::plan {

// Paths name occurrences in the immutable input to join search. Child indices
// start at zero. Sharing can visit the same path again in another trial.
struct JoinRegionStats {
  std::size_t id = 0;
  std::size_t trial = 0;
  std::vector<std::size_t> path;
  std::string_view outcome = "declined";
  std::string_view stage = "extraction";
  JoinSearchReason reason = JoinSearchReason::kNone;
  bool has_deferred_order = false;
  bool retained = false;  // a replacement survived sharing and statement planning
  bool caused_fallback = false;
  std::size_t inputs = 0;
  std::size_t joins = 0;
  std::size_t hyperedges = 0;
  std::size_t work = 0;
  std::size_t pairs = 0;
  std::size_t entries = 0;
  std::optional<int64_t> initial_cost;
  std::optional<int64_t> best_cost;
  // Estimated overlapping builds in this region, independent of the
  // session's observed peak for the whole statement.
  std::optional<int64_t> initial_peak_bytes;
  std::optional<int64_t> best_peak_bytes;
  int64_t search_ns = 0;
};

struct JoinBarrierStats {
  std::size_t trial = 0;
  std::vector<std::size_t> path;
  JoinSearchReason reason = JoinSearchReason::kNone;
  bool has_deferred_order = false;
  bool caused_fallback = false;
};

// Opt-in, per execution. Stage and outcome are fixed literals. Never include
// SQL, identifiers, predicate contents, plans or results in these records.
struct JoinSearchDetails {
  std::string_view fallback_stage = "none";
  JoinSearchReason fallback_reason = JoinSearchReason::kNone;
  // The optimizer chose the DPccp phases after unnesting a final binder
  // order. No provisional plan was discarded.
  JoinSearchReason direct_reason = JoinSearchReason::kNone;
  int64_t provisional_ns = 0;
  int64_t replan_ns = 0;
  std::size_t trials = 0;
  std::vector<JoinRegionStats> regions;
  std::vector<JoinBarrierStats> barriers;
};

}  // namespace antb1::plan
