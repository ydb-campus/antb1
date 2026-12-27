#pragma once

#include <cstdint>
#include <limits>
#include <memory>
#include <optional>
#include <span>
#include <string_view>
#include <unordered_map>
#include <utility>
#include <vector>

#include "antb1/common/int128.h"
#include "antb1/plan/logical_plan.h"
#include "antb1/plan/table.h"

#include "scope.h"

namespace antb1::plan {

class PlannerTrace;

// Shared by cardinality estimation and costing. Inputs are nonnegative.
inline int64_t SaturatedEstimate(Int128 count) {
  return Int128ToInt64(count).value_or(std::numeric_limits<int64_t>::max());
}

// `a * b`, saturated: a subset of a dozen relations can multiply past 128 bits before any domain
// divides it back down, and an estimate that large only has to stay large and stay deterministic.
inline Int128 MultiplyEstimate(Int128 a, int64_t b) {
  Int128 out = 0;
  return __builtin_mul_overflow(a, Int128{b}, &out) ? kInt128Max : out;
}

// The domain of top-level field `field` of `table` (the number of its distinct non-NULL values,
// estimated), from the parts' footer statistics:
//   1. when every part has exact statistics (Table::part_stats; a part with values needs its min
//      and max, the min at most the max), its integer range capped at its non-NULL values,
//      min(max - min + 1, non-NULL rows), saturated at INT64_MAX, so that a sparse key (few values
//      spread over a wide range) does not shrink every estimate to 1; 0 when every value is NULL;
//   2. else, when every part has a distinct-count hint (Table::part_distinct_count), the largest
//      of them, a lower bound of the column's count;
//   3. else std::nullopt: unknown, which divides nothing in a join estimate (join_cost.cc's
//      DivisorOf) and gives a predicate its default factor.
// A table without parts has no value: 0.
std::optional<int64_t> KeyDomain(const Table& table, int field, PlannerTrace* trace = nullptr);

// What the parts' footers say about one top-level column over the whole table, as the estimates of
// ADR 0026 read them: the range of its non-NULL values and how many of its rows are not NULL.
struct ColumnRange {
  std::optional<Int128> min;  // over the non-NULL values of every part; empty when all are NULL
  std::optional<Int128> max;
  int64_t non_null = 0;  // rows that are not NULL, summed over the parts; only when `exact`
  bool exact = false;    // every part had statistics with its min at most its max, or only NULLs
};

// The footer statistics of top-level field `field` of `table` (Table::part_stats). A column whose
// type has no statistics -- DECIMAL, VARCHAR, DOUBLE (ADR 0021) -- is not exact.
ColumnRange ColumnRangeOf(const Table& table, int field, PlannerTrace* trace = nullptr);

// KeyDomain's answer for a column whose range has already been read, so that an estimate needing
// both pays for one walk of the parts rather than two: rule 1 comes from `range` alone, and only a
// column without exact statistics is walked again for rule 2's distinct-count hints.
std::optional<int64_t> ColumnDomain(const Table& table, int field, const ColumnRange& range,
                                    PlannerTrace* trace = nullptr);

// The rows of `rows` that `predicate` keeps, estimated (ADR 0026): from `range` and `domain`
// (KeyDomain) where the footers have them, and from a documented default factor for every shape
// they do not cover -- a pattern match, a comparison of two columns, a computed BOOLEAN, and any
// column whose type has no statistics. Integer arithmetic throughout, as join-order rule 3 is, so
// that the estimate depends on the metadata alone and is the same on every host. Never below 0, and
// never above `rows`; `rows` must not be negative.
int64_t PredicateRows(int64_t rows, const Predicate& predicate, const ColumnRange& range,
                      std::optional<int64_t> domain, PlannerTrace* trace = nullptr);

enum class ScanFilterMode { kStrongest, kDistinctDomains };

struct ColumnEstimate {
  ColumnRange range;
  std::optional<int64_t> domain;
};

// The same physical lookup may occur under different aliases or in different join blocks.
// Equalities are sorted by physical field and value. No occurrence-specific column IDs.
struct OverlapLookup {
  std::shared_ptr<Table> table;
  int key;
  std::vector<std::pair<int, Int128>> equalities;
  bool operator==(const OverlapLookup&) const = default;
};

// Sorted, unique dimension keys. Each physical fact column needs one walk of its
// footer ranges, including when those ranges turn out to be unusable.
class OverlapSelection {
 public:
  explicit OverlapSelection(std::shared_ptr<arrow::Buffer> keys) : keys_(std::move(keys)) {}

  struct ProbeEstimate {
    std::optional<int64_t> rows;
    std::string_view rejection;
  };
  [[nodiscard]] ProbeEstimate Estimate(const std::shared_ptr<Table>& table, int field,
                                       int64_t parts);

 private:
  std::shared_ptr<arrow::Buffer> keys_;
  std::unordered_map<std::shared_ptr<Table>, std::unordered_map<int, ProbeEstimate>> probes_;
};

// Reuse physical column statistics across aliases, binding and join search.
class RowEstimates {
 public:
  explicit RowEstimates(PlannerTrace* trace = nullptr);
  [[nodiscard]] PlannerTrace* trace() const { return trace_; }

  // Range-only callers do not need a second walk for distinct-count hints.
  [[nodiscard]] ColumnRange Range(const std::shared_ptr<Table>& table, int field);
  [[nodiscard]] const ColumnEstimate& Column(const std::shared_ptr<Table>& table, int field);
  [[nodiscard]] std::optional<int64_t> Rows(const Binding& binding);
  [[nodiscard]] std::optional<int64_t> Rows(const LogicalNode& node);
  // Rows looks through filters. For filters immediately over a scan, a caller can instead
  // apply the strongest restriction. Multi-way inner DPhyp also combines
  // equality and IN restrictions on distinct known domains.
  [[nodiscard]] int64_t FilteredScanRows(const LogicalNode& node, int64_t rows,
                                         ScanFilterMode mode = ScanFilterMode::kStrongest);
  // Only the final order may spend the statement's bounded read budget.
  // The result describes this request. overlap_deferred() remains true across later attempts.
  enum class OverlapScan { kReserved, kDeferred, kUnavailable };
  [[nodiscard]] OverlapScan ReserveOverlapScan(int64_t rows, int64_t parts, bool defer = false);
  [[nodiscard]] bool overlap_deferred() const { return overlap_deferred_; }
  [[nodiscard]] bool overlap_reserved() const { return overlap_parts_left_ < kOverlapParts; }
  // Pointers to a selection remain valid until the next insertion.
  [[nodiscard]] OverlapSelection* FindOverlap(const OverlapLookup& lookup);
  [[nodiscard]] OverlapSelection* CacheOverlap(OverlapLookup lookup,
                                               std::shared_ptr<arrow::Buffer> keys);

 private:
  PlannerTrace* trace_;
  struct CachedColumn {
    ColumnEstimate estimate;
    bool domain_read = false;  // A missing hint is also a result.
  };
  CachedColumn& Lookup(const std::shared_ptr<Table>& table, int field);
  // Own the table handles so a released table's address cannot be reused as a cache key.
  std::unordered_map<std::shared_ptr<Table>, std::unordered_map<int, CachedColumn>> columns_;
  int64_t overlap_rows_left_ = 100'000;
  static constexpr int64_t kOverlapParts = 4;
  int64_t overlap_parts_left_ = kOverlapParts;
  bool overlap_deferred_ = false;
  // At most kOverlapParts successful reads. Keep the budgeted buffer alive only for this bind.
  std::vector<std::pair<OverlapLookup, OverlapSelection>> overlaps_;
};

// A LEFT join already matched by CanReuseMembershipBuild. Only fixed-width
// outer rows can be gathered into a single batch across part boundaries.
struct CountBuildSize {
  int64_t rows;
  int64_t width;
  int64_t groups;
};

std::optional<CountBuildSize> EstimateCountBuild(const JoinNode& join, RowEstimates& estimates);

// The distinct values a grouping of `columns` over `node` would produce -- the groups a
// pre-aggregation there would build (docs/adr/0032-aggregate-placement.md's gate). The product of
// each column's KeyDomain, saturated, capped at the node's own estimated rows, since a grouping
// cannot make more groups than it reads rows.
//
// **std::nullopt where any column's domain is unknown, and a caller must read that as "no reduction
// known" and not as a small number.** This quantity sits where a *small* value argues for a
// rewrite, so the direction an unknown must not take is the favourable one -- the mirror of
// the treatment of unknown divisors in join_cost.cc. Any computed column is unknown too.
//
// The product assumes the columns vary independently, which over-states the groups of a correlated
// pair; over-stating argues *against* a rewrite, so it errs the safe way for this caller. The cap
// is what keeps it from arguing against one absurdly.
std::optional<int64_t> DistinctValues(const LogicalNode& node, std::span<const ColumnId> columns,
                                      PlannerTrace* trace = nullptr);

// The same product and input-row cap, when the caller already has the individual estimates.
std::optional<int64_t> GroupCountFromDomains(const LogicalNode& node,
                                             std::span<const std::optional<int64_t>> domains,
                                             PlannerTrace* trace = nullptr);
std::optional<int64_t> GroupCountFromDomains(std::span<const std::optional<int64_t>> domains,
                                             std::optional<int64_t> rows,
                                             PlannerTrace* trace = nullptr);

struct ScanKeyDomain {
  const ScanNode* scan = nullptr;
  // Table-wide upper bound including NULL, from an exact range, the table row count, or
  // a distinct-count bound covering every part.
  std::optional<int64_t> max_values;
  // Tighter bound within any one part, when all parts report distinct counts.
  std::optional<int64_t> max_part_values;
};

// The distinct values of each of `columns` on its own, in their order, std::nullopt where the
// footers give none. One walk of the subtree answers for all of them, where asking DistinctValues
// once a column costs a walk each. If supplied, sources has one entry per column and receives
// the scan and grouping bound from the same footer read.
std::vector<std::optional<int64_t>> EachDistinctValues(const LogicalNode& node,
                                                       std::span<const ColumnId> columns,
                                                       std::span<ScanKeyDomain> sources = {},
                                                       PlannerTrace* trace = nullptr);

// Whether the equality keys cover an entire distinct intersection on the indicated side.
bool MatchesDistinctIntersection(const LogicalNode& input, std::span<const JoinKey> keys,
                                 bool left);

// The rows a plan's node outputs, estimated from footer row counts: a Scan's table's, one for an
// ungrouped Aggregate and a RowCount, its input's for any other single-input node (an upper bound),
// and a Join's own `estimate`, which the binder kept there because the domains rule 3 divides by
// are not reachable from a plan node (unknown where nothing estimated it). A DependentJoin reads
// through to its left input, which bounds it for every kind the unnesting pass admits: the outer of
// two nested dependent joins is rewritten while its left input still holds the inner one, so
// without that it could not choose a build side at all (ADR 0026). A UnionAll's is the sum of its
// inputs', saturated at INT64_MAX, and unknown where any input's is.
std::optional<int64_t> EstimateRows(const LogicalNode& node, PlannerTrace* trace = nullptr);

}  // namespace antb1::plan
