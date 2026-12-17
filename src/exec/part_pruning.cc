#include "part_pruning.h"

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <string_view>
#include <utility>
#include <variant>
#include <vector>

#include "antb1/common/int128.h"
#include "antb1/exec/profile.h"
#include "antb1/plan/logical_plan.h"
#include "antb1/plan/table.h"
#include "antb1/plan/types.h"

namespace antb1::exec {
namespace {

// A constant as the number the statistics of `column` can be compared with: integers, USMALLINT
// and DATE by value, and a DECIMAL by its unscaled value.
//
// The DECIMAL case needs the column's type and the integer cases do not, which is the whole reason
// this takes one. An integer's value means the same thing whatever the column's type is, but a
// decimal's unscaled value means nothing without a scale: 150 is 1.50 at scale 2 and 0.150 at
// scale 3. part_stats reports the column's own unscaled min and max, so the two are comparable
// only when the constant carries that same scale -- and the same precision, since the type is what
// the binder folded the constant to (ADR 0021's part-statistics item).
std::optional<Int128> ComparableWith(const plan::Constant& constant, plan::LogicalType column) {
  const plan::LogicalType type = constant.type;
  if (!plan::HasComparableStatistics(type)) {
    return std::nullopt;
  }
  // The scale check plan::HasComparableStatistics cannot make, because it sees one type at a time.
  if (type == plan::LogicalType::kDecimal && type != column) {
    return std::nullopt;
  }
  if (const auto* value = std::get_if<Int128>(&constant.value)) {
    return *value;
  }
  return std::nullopt;
}

// Whether `predicate` is false for every row of a part with these statistics of its column.
bool NeverTrue(const plan::Predicate& predicate, const plan::PartStats& stats) {
  using Kind = plan::Predicate::Kind;
  const plan::LogicalType column =
      predicate.column.has_value() ? predicate.column->type : plan::LogicalType::kVarchar;
  if (stats.rows <= 0) {
    return false;
  }
  const bool all_null = stats.null_count >= stats.rows;
  switch (predicate.kind) {
    case Kind::kCompare: {
      if (all_null) {
        return true;  // a comparison with NULL is never true
      }
      const auto c = ComparableWith(predicate.constant, column);
      if (!c.has_value() || !stats.min.has_value() || !stats.max.has_value()) {
        return false;
      }
      const Int128 lo = *stats.min;
      const Int128 hi = *stats.max;
      switch (predicate.op) {
        case plan::CompareOp::kEq:
          return *c < lo || *c > hi;
        case plan::CompareOp::kNe:
          return lo == *c && hi == *c;  // every non-NULL value is c; NULL fails too
        case plan::CompareOp::kLt:
          return lo >= *c;
        case plan::CompareOp::kLe:
          return lo > *c;
        case plan::CompareOp::kGt:
          return hi <= *c;
        case plan::CompareOp::kGe:
          return hi < *c;
      }
      return false;
    }
    case Kind::kIn: {
      if (all_null) {
        return true;
      }
      if (!stats.min.has_value() || !stats.max.has_value()) {
        return false;
      }
      // Every value outside [min, max]; a value that may match (or is not a number) keeps it.
      return std::ranges::all_of(predicate.values, [&](const plan::Constant& value) {
        const auto v = ComparableWith(value, column);
        return v.has_value() && (*v < *stats.min || *v > *stats.max);
      });
    }
    case Kind::kIsNotNull:
      return all_null;
    default:
      return false;  // NOT IN, LIKE, columns, conditions: never skip
  }
}

}  // namespace

bool PartMayMatch(const plan::Table& table, int64_t part, const std::vector<int>& fields,
                  const std::vector<plan::Predicate>& predicates, ProfileNode* profile) {
  for (std::size_t i = 0; i < predicates.size(); ++i) {
    const auto& predicate = predicates[i];
    const auto report = [&](bool skip, std::string_view reason, int field = -1) {
      TraceChoice(profile, "physical", "part_predicate",
                  skip ? plan::TraceOutcome::kApplied : plan::TraceOutcome::kSkipped, reason,
                  {{"part", part},
                   {"predicate", i},
                   {"field", field},
                   {"kind", std::to_underlying(predicate.kind)},
                   {"op", std::to_underlying(predicate.op)}});
    };
    if (predicate.kind == plan::Predicate::Kind::kFalse) {
      report(true, "constant_false");
      return false;
    }
    if (!predicate.column.has_value() || predicate.column->index < 0 ||
        static_cast<std::size_t>(predicate.column->index) >= fields.size()) {
      report(false, "no_scan_field");
      continue;
    }
    const int field = fields[static_cast<std::size_t>(predicate.column->index)];
    const auto stats = table.part_stats(part, field);
    if (!stats) {
      report(false, "no_statistics", field);
      continue;
    }
    const bool skip = NeverTrue(predicate, *stats);
    if (profile != nullptr && profile->choices() != nullptr) {
      const bool all_null = stats->null_count >= stats->rows;
      const std::string_view cause = all_null ? "all_null" : "excluded_by_statistics";
      report(skip, skip ? cause : "may_match", field);
    }
    if (skip) {
      return false;
    }
  }
  return true;
}

bool PartMayBeat(const plan::PartStats& stats, const plan::SortKey& key, const Int128& bound,
                 ProfileNode* profile) {
  const auto decide = [&](bool keep, std::string_view reason) {
    TraceChoice(profile, "runtime", "top_n_pruning",
                keep ? plan::TraceOutcome::kRejected : plan::TraceOutcome::kApplied, reason,
                {{"descending", key.descending},
                 {"nulls_first", key.nulls_first},
                 {"has_nulls", stats.null_count > 0},
                 {"keep", keep}});
    return keep;
  };
  // A NULL sorts before every value with NULLS FIRST, so a part that holds one always beats a bound
  // taken from a row whose key is not NULL -- which is the only bound there is (ThresholdKey has no
  // value for a NULL).
  if (key.nulls_first && stats.null_count > 0) {
    return decide(true, "nulls_first");
  }
  // No min or max: every value is NULL (part_stats keeps the counts either way), or the part is
  // empty. Its NULLs sorting first is the only way it could beat the bound, and that is the case
  // above, so what is left cannot.
  if (!stats.min.has_value() || !stats.max.has_value()) {
    return decide(false, "no_values");
  }
  // The part's best value in the key's direction, against the worst row the top-N keeps -- and not
  // strictly: a row whose first key equals the bound can still come before that row on a later key,
  // so only a part strictly worse on the first key holds nothing.
  const Int128 best = key.descending ? *stats.max : *stats.min;
  if (best == bound) {
    return decide(true, "tie");
  }
  const bool keep = key.descending ? best > bound : best < bound;
  return decide(keep, keep ? "better" : "worse");
}

std::vector<int64_t> KeptParts(const plan::Table& table, const std::vector<int>& fields,
                               const std::vector<plan::Predicate>& predicates,
                               ProfileNode* profile) {
  std::vector<int64_t> kept;
  const int64_t parts = table.num_parts();
  kept.reserve(static_cast<std::size_t>(parts));
  for (int64_t part = 0; part < parts; ++part) {
    if (predicates.empty() || PartMayMatch(table, part, fields, predicates, profile)) {
      kept.push_back(part);
    }
  }
  return kept;
}

}  // namespace antb1::exec
