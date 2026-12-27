#include "join_statistics.h"

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <iterator>
#include <limits>
#include <map>
#include <memory>
#include <optional>
#include <ranges>
#include <set>
#include <span>
#include <string_view>
#include <tuple>
#include <unordered_map>
#include <utility>
#include <variant>
#include <vector>

#include <arrow/buffer.h>
#include <arrow/type.h>

#include "antb1/common/check.h"
#include "antb1/common/int128.h"
#include "antb1/common/narrow.h"
#include "antb1/plan/logical_plan.h"
#include "antb1/plan/planner_trace.h"
#include "antb1/plan/table.h"
#include "antb1/plan/types.h"

#include "join_memory.h"
#include "predicate_domain.h"
#include "scope.h"

namespace antb1::plan {
namespace {

constexpr int64_t kLargest = std::numeric_limits<int64_t>::max();

// The default factors PredicateRows takes where the footers say nothing: the textbook ones, out of
// `kDefaultScale`. They only have to order two relations, never to be right: ADR 0026 measured the
// build sides it must separate as differing by factors of 10 and more, and the ratio keeps every
// near-tie as it was, so a default that is off by two or three still decides correctly or not at
// all. They are deliberately coarse and deliberately not tuned to one workload.
constexpr int64_t kDefaultScale = 100;
constexpr int64_t kEqualDefault = 10;    // column = constant, with no domain to divide by
constexpr int64_t kRangeDefault = 33;    // column < constant, with no range to compare against
constexpr int64_t kLikeDefault = 25;     // column LIKE pattern
constexpr int64_t kNotNullDefault = 90;  // column IS NOT NULL, with no null count
constexpr int64_t kOtherDefault = 50;    // two columns compared, or a computed BOOLEAN

std::optional<int64_t> GroupedRows(const GroupAggregateNode& node, std::optional<int64_t> rows,
                                   RowEstimates& estimates);

// One overload per node type: a node type without one fails to compile.
struct RowsOf {
  RowEstimates& estimates;
  const LogicalNodePtr* owner = nullptr;

  // A root passed by reference may have no shared owner. Its descendants do.
  std::optional<int64_t> Child(const LogicalNodePtr& input) const {
    return std::visit(RowsOf{.estimates = estimates, .owner = &input}, *input);
  }

  std::optional<int64_t> Report(std::string_view reason, std::optional<int64_t> rows,
                                std::size_t count = 0) const {
    if (auto* trace = estimates.trace();
        trace != nullptr && trace->WantsDecision("operator_rows")) {
      trace->Decision("statistics", "operator_rows",
                      rows ? TraceOutcome::kApplied : TraceOutcome::kSkipped, reason,
                      {{"node_id", owner == nullptr ? 0 : trace->NodeId(*owner)},
                       {"rows", rows.value_or(-1)},
                       {"count", count}});
    }
    return rows;
  }

  std::optional<int64_t> operator()(const ScanNode& node) const {
    return Report("scan", node.table->exact_row_count());
  }
  std::optional<int64_t> operator()(const FilterNode& node) const {
    return Report("filter_input", Child(node.input));
  }
  std::optional<int64_t> operator()(const WindowNode& node) const {
    return Report("window_input", Child(node.input));
  }
  std::optional<int64_t> operator()(const ComputeNode& node) const {
    return Report("compute_input", Child(node.input));
  }
  std::optional<int64_t> operator()(const ProjectNode& node) const {
    return Report("project_input", Child(node.input));
  }
  std::optional<int64_t> operator()(const AggregateNode& /*node*/) const {
    return Report("global_aggregate", 1);
  }
  std::optional<int64_t> operator()(const GroupAggregateNode& node) const {
    return Report("grouped", GroupedRows(node, Child(node.input), estimates), node.keys.size());
  }
  std::optional<int64_t> operator()(const SortNode& node) const {
    return Report("sort_input", Child(node.input));
  }
  std::optional<int64_t> operator()(const LimitNode& node) const {
    return Report("limit_input", Child(node.input));
  }
  std::optional<int64_t> operator()(const RowCountNode& /*node*/) const {
    return Report("row_count", 1);
  }
  // The join order's own estimate for this join, kept on the node (ADR 0026): the domains rule 3
  // divides by are not reachable from a plan node, so nothing here could recompute it.
  std::optional<int64_t> operator()(const JoinNode& node) const {
    return Report("stored_join_estimate", node.estimate);
  }
  // A dependent join outputs at most its left input's rows, for every kind the unnesting pass
  // admits: a semi or an anti join keeps a subset of them, and a one-row join pairs each with the
  // subquery's single row (ADR 0023 refuses every other kind). The pass rewrites top-down, so the
  // outer of two nested dependent joins is rewritten while its left input still holds the inner
  // one -- and reading that as unknown left the outer join building on its subquery however
  // lopsided it was (ADR 0026). Over-estimating a left input makes ChooseBuildSide flip less
  // readily, which is the safe direction.
  std::optional<int64_t> operator()(const DependentJoinNode& node) const {
    return Report("dependent_left", Child(node.left));
  }
  // Its inputs' rows added up, saturated; unknown where any input's is, since an unknown must never
  // read as small.
  std::optional<int64_t> operator()(const UnionAllNode& node) const {
    Int128 rows = 0;
    for (const LogicalNodePtr& input : node.inputs) {
      const std::optional<int64_t> input_rows = Child(input);
      if (!input_rows.has_value()) {
        return Report("unknown_union_input", std::nullopt, node.inputs.size());
      }
      rows += std::max<int64_t>(*input_rows, 0);
    }
    return Report("union_sum", SaturatedEstimate(rows), node.inputs.size());
  }

  // Following the formula (ADR 0039): a UNION its operands' rows added up, an INTERSECT the
  // smallest operand's, an EXCEPT its first operand's -- the ALL forms alike, a bound on the copies
  // -- unknown where an operand it reads is unknown, except that an INTERSECT is bounded by its
  // known operands.
  std::optional<int64_t> operator()(const SetOperationNode& node) const {
    if (CheckSetFormula(node.formula, node.inputs.size()).has_value()) {
      return Report("invalid_set_formula", std::nullopt);
    }
    std::vector<std::optional<int64_t>> stack;
    for (const SetTerm& term : node.formula) {
      if (term.kind == SetTermKind::kInput) {
        stack.push_back(Child(node.inputs.at(term.input)));
        continue;
      }
      const auto first = stack.end() - static_cast<std::ptrdiff_t>(term.operands);
      std::optional<int64_t> rows;
      switch (term.kind) {
        case SetTermKind::kUnion: {
          Int128 sum = 0;
          bool known = true;
          for (auto it = first; it != stack.end(); ++it) {
            known = known && it->has_value();
            sum += std::max<int64_t>(it->value_or(0), 0);
          }
          rows = known ? std::optional<int64_t>(SaturatedEstimate(sum)) : std::nullopt;
          break;
        }
        case SetTermKind::kIntersect:
        case SetTermKind::kIntersectAll:
          for (auto it = first; it != stack.end(); ++it) {
            if (it->has_value()) {
              const int64_t operand = it->value_or(0);
              rows = std::min(rows.value_or(operand), operand);
            }
          }
          break;
        case SetTermKind::kExcept:
        case SetTermKind::kExceptAll:
        case SetTermKind::kInput:
          rows = *first;
          break;
      }
      if (auto* trace = estimates.trace()) {
        std::string_view reason = "first_operand";
        if (term.kind == SetTermKind::kUnion) {
          reason = "union_sum";
        } else if (term.kind == SetTermKind::kIntersect ||
                   term.kind == SetTermKind::kIntersectAll) {
          reason = "minimum_known";
        }
        trace->Decision("statistics", "set_rows",
                        rows ? TraceOutcome::kApplied : TraceOutcome::kSkipped, reason,
                        {{"operation", std::to_underlying(term.kind)},
                         {"operands", term.operands},
                         {"rows", rows.value_or(-1)}});
      }
      stack.erase(first, stack.end());
      stack.push_back(rows);
    }
    return Report("set_formula", stack.back(), node.inputs.size());
  }

  // At most every input row's group in every set, and the empty set's row over no input.
  std::optional<int64_t> operator()(const GroupingSetsNode& node) const {
    const std::optional<int64_t> rows = Child(node.input);
    if (!rows.has_value()) {
      return Report("grouping_sets", std::nullopt, node.sets.size());
    }
    return Report(
        "grouping_sets",
        SaturatedEstimate(Int128{std::max<int64_t>(*rows, 1)} * Int128{std::ssize(node.sets)}),
        node.sets.size());
  }
};

}  // namespace

RowEstimates::RowEstimates(PlannerTrace* trace)
    : trace_(trace != nullptr && trace->WantsDecisions() ? trace : nullptr) {}

OverlapSelection::ProbeEstimate OverlapSelection::Estimate(const std::shared_ptr<Table>& table,
                                                           int field, int64_t parts) {
  const auto [it, inserted] = probes_[table].try_emplace(field);
  auto& result = it->second;
  if (!inserted) {
    return result;
  }
  const auto sorted = keys_->span_as<int64_t>();
  Int128 estimated = 0;
  for (int64_t part = 0; part < parts; ++part) {
    const auto stats = table->part_stats(part, field);
    if (!stats.has_value() || stats->null_count < 0 || stats->rows < stats->null_count) {
      result.rejection = "invalid_probe_statistics";
      return result;
    }
    if (stats->rows == stats->null_count) {
      continue;
    }
    const auto min = stats->min.and_then(Int128ToInt64);
    const auto max = stats->max.and_then(Int128ToInt64);
    if (!min.has_value() || !max.has_value() || *max < *min) {
      result.rejection = "invalid_probe_range";
      return result;
    }
    const auto first = std::ranges::lower_bound(sorted, *min);
    const auto last = std::ranges::upper_bound(first, sorted.end(), *max);
    estimated +=
        Int128{stats->rows - stats->null_count} * (last - first) / (Int128{*max} - *min + 1);
  }
  result.rows = Int128ToInt64(estimated);
  return result;
}

OverlapSelection* RowEstimates::FindOverlap(const OverlapLookup& lookup) {
  for (auto& [request, selection] : overlaps_) {
    if (request == lookup) {
      return &selection;
    }
  }
  return nullptr;
}

OverlapSelection* RowEstimates::CacheOverlap(OverlapLookup lookup,
                                             std::shared_ptr<arrow::Buffer> keys) {
  return &overlaps_.emplace_back(std::move(lookup), std::move(keys)).second;
}

RowEstimates::OverlapScan RowEstimates::ReserveOverlapScan(int64_t rows, int64_t parts,
                                                           bool defer) {
  const auto decide = [&](OverlapScan result, std::string_view reason) {
    if (trace_ != nullptr) {
      auto outcome = TraceOutcome::kRejected;
      if (result == OverlapScan::kReserved) {
        outcome = TraceOutcome::kApplied;
      } else if (result == OverlapScan::kDeferred) {
        outcome = TraceOutcome::kSkipped;
      }
      trace_->Decision("statistics", "overlap_scan", outcome, reason,
                       {{"rows", rows},
                        {"parts", parts},
                        {"defer", defer},
                        {"rows_left", overlap_rows_left_},
                        {"parts_left", overlap_parts_left_}});
    }
    return result;
  };
  if (rows <= 0 || parts <= 0) {
    return decide(OverlapScan::kUnavailable, "invalid_size");
  }
  if (rows > overlap_rows_left_ || parts > overlap_parts_left_) {
    return decide(OverlapScan::kUnavailable,
                  rows > overlap_rows_left_ ? "row_budget" : "part_budget");
  }
  if (defer) {
    overlap_deferred_ = true;
    return decide(OverlapScan::kDeferred, "provisional_order");
  }
  overlap_rows_left_ -= rows;
  overlap_parts_left_ -= parts;
  return decide(OverlapScan::kReserved, "reserved");
}

std::optional<int64_t> ColumnDomain(const Table& table, int field, const ColumnRange& range,
                                    PlannerTrace* trace) {
  const auto result = [&](std::string_view reason, std::optional<int64_t> domain,
                          int64_t part = -1) {
    if (trace != nullptr) {
      trace->Decision("statistics", "column_domain",
                      domain ? TraceOutcome::kApplied : TraceOutcome::kSkipped, reason,
                      {{"field", field},
                       {"domain", domain.value_or(-1)},
                       {"part", part},
                       {"non_null", range.exact ? range.non_null : -1}});
    }
    return domain;
  };
  if (table.num_parts() <= 0) {
    return result("empty_table", 0);
  }
  // 1. The integer range over the parts, capped at the non-NULL values, when every part has a
  // range (its min at most its max, as in every valid footer) or only NULLs.
  if (range.exact) {
    if (!range.min.has_value() || !range.max.has_value()) {
      return result("all_null", 0);
    }
    // max - min + 1, saturated: the range of 128-bit values (HUGEINT) can exceed an Int128.
    Int128 span = kInt128Max;
    if (Int128 difference = 0; !__builtin_sub_overflow(*range.max, *range.min, &difference)) {
      span = CheckedAdd(difference, 1).value_or(kInt128Max);
    }
    return result(span > range.non_null ? "non_null_cap" : "integer_span",
                  SaturatedEstimate(std::min(span, Int128{range.non_null})));
  }
  // 2. The largest hint, when every part has one. Only this rule needs the parts again.
  int64_t largest = 0;
  for (int64_t part = 0; part < table.num_parts(); ++part) {
    const std::optional<int64_t> hint = table.part_distinct_count(part, field);
    if (!hint.has_value()) {
      return result("missing_hint", std::nullopt, part);
    }
    largest = std::max(largest, *hint);
  }
  return result("largest_hint", largest);
}

std::optional<int64_t> KeyDomain(const Table& table, int field, PlannerTrace* trace) {
  return ColumnDomain(table, field, ColumnRangeOf(table, field, trace), trace);
}

ColumnRange ColumnRangeOf(const Table& table, int field, PlannerTrace* trace) {
  const int64_t parts = table.num_parts();
  const auto result = [&](ColumnRange range, std::string_view reason, int64_t part = -1) {
    if (trace != nullptr) {
      trace->Decision("statistics", "column_range",
                      range.exact ? TraceOutcome::kApplied : TraceOutcome::kSkipped, reason,
                      {{"field", field},
                       {"parts", parts},
                       {"part", part},
                       {"non_null", range.exact ? range.non_null : -1}});
    }
    return range;
  };
  ColumnRange out;
  if (parts <= 0) {
    return result(
        {},
        "empty_table");  // nothing to read: not exact, so every predicate takes its default factor
  }
  Int128 non_null = 0;
  for (int64_t part = 0; part < parts; ++part) {
    const std::optional<PartStats> stats = table.part_stats(part, field);
    if (!stats.has_value()) {
      return result({}, "missing_statistics", part);
    }
    if (stats->null_count >= stats->rows) {
      continue;  // only NULLs: no value of the part counts, and the part is still exact
    }
    if (!stats->min.has_value() || !stats->max.has_value() || *stats->min > *stats->max) {
      return result({}, "invalid_range", part);
    }
    non_null += std::max<int64_t>(stats->rows - std::max<int64_t>(stats->null_count, 0), 0);
    out.min = out.min.has_value() ? std::min(*out.min, *stats->min) : *stats->min;
    out.max = out.max.has_value() ? std::max(*out.max, *stats->max) : *stats->max;
  }
  out.non_null = SaturatedEstimate(non_null);
  out.exact = true;
  return result(out, "exact");
}

int64_t PredicateRows(int64_t rows, const Predicate& predicate, const ColumnRange& range,
                      std::optional<int64_t> domain, PlannerTrace* trace) {
  ANTB1_CHECK(rows >= 0);
  // Only counts leave the estimator. Do not copy literal values or range endpoints.
  const auto result = [&](std::string_view reason, int64_t kept, int64_t percent = -1,
                          int64_t matching = -1) {
    if (trace != nullptr) {
      trace->Decision("statistics", "selectivity", TraceOutcome::kApplied, reason,
                      {{"kind", std::to_underlying(predicate.kind)},
                       {"op", std::to_underlying(predicate.op)},
                       {"column", predicate.column ? std::to_underlying(predicate.column->id) : 0},
                       {"rows", rows},
                       {"kept", kept},
                       {"domain", domain.value_or(-1)},
                       {"non_null", range.exact ? range.non_null : -1},
                       {"default_percent", percent},
                       {"matching", matching},
                       {"excluded", matching < 0 ? -1 : std::ssize(predicate.values) - matching}});
    }
    return kept;
  };
  // `rows` of a relation that has any, never estimated at none: a relation estimated at no row is
  // ordered first and makes every estimate after it 0 too, so a predicate that keeps few rows must
  // not be rounded down to keeping none.
  const auto at_least_one = [rows](Int128 kept) {
    return std::clamp<int64_t>(SaturatedEstimate(kept), rows == 0 ? 0 : 1, rows);
  };
  // `rows` times `numerator` over `denominator`, rounded down but never to no row at all unless the
  // numerator is 0.
  bool overflow = false;
  const auto scaled = [rows, &at_least_one, &overflow](Int128 numerator, Int128 denominator) {
    if (numerator <= 0) {
      return int64_t{0};
    }
    // `rows` times a numerator that a 128-bit column's range can make very large overflows before
    // the division brings it back. Every caller passes a numerator no larger than its denominator,
    // so the true quotient is at most `rows`: keeping every row is the answer that errs toward the
    // plan this relation already had.
    Int128 product = 0;
    if (__builtin_mul_overflow(Int128{rows}, numerator, &product)) {
      overflow = true;
      return rows;
    }
    return at_least_one(product / std::max<Int128>(denominator, 1));
  };
  const auto fallback = [&](std::string_view reason, int64_t percent, int64_t matching = -1) {
    return result(reason, scaled(percent, kDefaultScale), percent, matching);
  };
  // What a predicate's complement keeps: the rest of the rows, and never none of them. A column of
  // one distinct value would otherwise estimate `col <> that value` at exactly 0.
  const auto complement = [rows, &at_least_one](int64_t matched) {
    return at_least_one(Int128{rows} - Int128{matched});
  };
  // The values of the column, when the footers give them exactly: its range, and one value's share.
  // The span is guarded like KeyDomain's: the range of 128-bit values can exceed an Int128.
  bool ranged = range.exact && range.min.has_value() && range.max.has_value();
  Int128 span = 0;
  if (ranged) {
    Int128 difference = 0;
    if (__builtin_sub_overflow(*range.max, *range.min, &difference)) {
      ranged = false;
    } else {
      const std::optional<Int128> widened = CheckedAdd(difference, 1);
      ranged = widened.has_value();
      span = widened.value_or(0);
    }
  }
  const auto* constant = std::get_if<Int128>(&predicate.constant.value);
  // Whether the column's range provably excludes a value, so that no row can equal it. Only an
  // integer-valued constant can be placed against the range; anything else may match for all the
  // footers say.
  const auto outside = [&range, ranged](const Constant& value) {
    const auto* integer = std::get_if<Int128>(&value.value);
    return ranged && integer != nullptr && (*integer < *range.min || *integer > *range.max);
  };

  switch (predicate.kind) {
    case Predicate::Kind::kFalse:
      return result("always_false", 0);
    case Predicate::Kind::kIsNotNull:
      return range.exact ? result("non_null_count", std::min(rows, range.non_null))
                         : fallback("null_default", kNotNullDefault);
    case Predicate::Kind::kIsNull:
      // The complement of IS NOT NULL, never none: `rows` may already be cut by other conjuncts,
      // while the null count is the whole table's.
      return range.exact ? result("null_complement", complement(std::min(rows, range.non_null)))
                         : fallback("null_default", kDefaultScale - kNotNullDefault);
    case Predicate::Kind::kCompare: {
      switch (predicate.op) {
        case CompareOp::kEq:
          // A constant the column's range excludes matches no row, as a range comparison outside
          // the range admits none.
          if (outside(predicate.constant)) {
            return result("outside_range", 0);
          }
          return domain.has_value() ? result("one_value", scaled(1, *domain))
                                    : fallback("equality_default", kEqualDefault);
        case CompareOp::kNe:
          // The mirror: a constant the range excludes excludes no row, so every row passes. Without
          // this the complement of a column of one value estimates a relation at almost none of its
          // rows, which would order it first and build on the wrong side of its joins.
          if (outside(predicate.constant)) {
            return result("outside_range", rows);
          }
          return domain.has_value() ? result("one_value_complement", complement(scaled(1, *domain)))
                                    : fallback("equality_default", kDefaultScale - kEqualDefault);
        case CompareOp::kLt:
        case CompareOp::kLe:
        case CompareOp::kGt:
        case CompareOp::kGe: {
          if (!ranged || constant == nullptr) {
            return fallback("range_default", kRangeDefault);
          }
          // How many of the column's values the comparison admits, clamped to its range: over
          // [min, max] and a constant c, "< c" admits [min, c - 1], "<= c" admits [min, c], "> c"
          // admits [c + 1, max] and ">= c" admits [c, max]. A constant outside the range admits
          // all of them or none. Guarded like `span` is: a column whose range spans the 128-bit
          // values can put the two ends far enough apart that the subtraction overflows, which is
          // undefined rather than merely wrong, and an overflow leaves the predicate to its default
          // factor. No Parquet column reaches that today -- `part_stats` has no DECIMAL and so no
          // 128-bit column -- so this is the same defensive arithmetic KeyDomain already carries,
          // not a live case.
          const bool below = predicate.op == CompareOp::kLt || predicate.op == CompareOp::kLe;
          const bool closed = predicate.op == CompareOp::kLe || predicate.op == CompareOp::kGe;
          Int128 admitted = 0;
          if (__builtin_sub_overflow(below ? *constant : *range.max, below ? *range.min : *constant,
                                     &admitted)) {
            return fallback("range_overflow", kRangeDefault);
          }
          if (closed) {
            const std::optional<Int128> inclusive = CheckedAdd(admitted, 1);
            if (!inclusive.has_value()) {
              return fallback("range_overflow", kRangeDefault);
            }
            admitted = *inclusive;
          }
          const auto kept = scaled(std::clamp<Int128>(admitted, 0, span), span);
          return result(overflow ? "scale_overflow" : "range_fraction", kept);
        }
      }
      return fallback("range_default", kRangeDefault);
    }
    case Predicate::Kind::kIn:
    case Predicate::Kind::kNotIn: {
      // Only a value the column's range admits can match, so a list of values it all excludes
      // matches no row.
      const bool exclude = predicate.kind == Predicate::Kind::kNotIn;
      const int64_t matching = std::ranges::count_if(
          predicate.values, [&outside](const Constant& value) { return !outside(value); });
      if (matching == 0) {
        return result("list_outside_range", exclude ? rows : 0, -1, matching);
      }
      if (!domain.has_value()) {
        return fallback("list_default", exclude ? kDefaultScale - kEqualDefault : kEqualDefault,
                        matching);
      }
      const auto matches = scaled(matching, *domain);
      return result(exclude ? "list_complement" : "list_domain",
                    exclude ? complement(matches) : matches, -1, matching);
    }
    case Predicate::Kind::kLike:
      return fallback("pattern_default", kLikeDefault);
    case Predicate::Kind::kNotLike:
      return fallback("pattern_default", kDefaultScale - kLikeDefault);
    case Predicate::Kind::kCompareColumns:
    case Predicate::Kind::kIsDistinct:
    case Predicate::Kind::kIsNotDistinct:
    case Predicate::Kind::kIsTrue:
      return fallback("other_default", kOtherDefault);
  }
  return rows;
}

int64_t RowEstimates::FilteredScanRows(const LogicalNode& node, int64_t rows, ScanFilterMode mode) {
  const auto result = [&](std::string_view reason, int64_t kept, std::size_t domains = 0) {
    if (trace_ != nullptr) {
      trace_->Decision("statistics", "filter_rows", TraceOutcome::kApplied, reason,
                       {{"rows", rows},
                        {"kept", kept},
                        {"domains", domains},
                        {"combine", mode == ScanFilterMode::kDistinctDomains}});
    }
    return kept;
  };
  const LogicalNode* input = &node;
  while (const auto* filter = std::get_if<FilterNode>(input)) {
    input = filter->input.get();
  }
  const auto* scan = std::get_if<ScanNode>(input);
  if (scan == nullptr || scan->table == nullptr || scan->ids.size() != scan->fields.size()) {
    return result("no_scan_fields", rows);
  }
  int64_t kept = rows;
  // Every predicate caps the estimate. For discrete restrictions, also combine
  // distinct domains. Treat fields with indistinguishable bounds and domain
  // size as potentially correlated, even if they have different column ids.
  using Domain = std::tuple<std::optional<Int128>, std::optional<Int128>, int64_t>;
  struct Factor {
    int64_t count;
    ColumnId first;
  };
  std::map<Domain, Factor> factors;
  for (const LogicalNode* current = &node; current != input;) {
    const auto& filter = std::get<FilterNode>(*current);
    for (const Predicate& predicate : filter.predicates) {
      const auto record = [&](std::string_view reason, int64_t count = -1,
                              ColumnId first = kNoColumnId, int64_t strongest = -1) {
        if (trace_ != nullptr) {
          trace_->Decision(
              "statistics", "filter_factor",
              count < 0 ? TraceOutcome::kSkipped : TraceOutcome::kApplied, reason,
              {{"column", predicate.column ? std::to_underlying(predicate.column->id) : 0},
               {"count", count},
               {"kept", kept},
               {"first_column", std::to_underlying(first)},
               {"strongest", strongest}});
        }
      };
      if (predicate.kind == Predicate::Kind::kFalse) {
        return result("always_false", 0);
      }
      if (!predicate.column) {
        record("no_column");
        continue;
      }
      const auto at = std::ranges::find(scan->ids, predicate.column->id);
      if (at == scan->ids.end()) {
        record("unknown_column");
        continue;
      }
      const int field = scan->fields[Narrow<std::size_t>(at - scan->ids.begin())];
      const auto& [range, domain] = Column(scan->table, field);
      const auto count = PredicateRows(rows, predicate, range, domain, trace_);
      kept = std::min(kept, count);
      const auto size = domain.value_or(0);
      if (mode == ScanFilterMode::kDistinctDomains && size > 0 &&
          (predicate.kind == Predicate::Kind::kIn ||
           (predicate.kind == Predicate::Kind::kCompare && predicate.op == CompareOp::kEq))) {
        auto [it, inserted] =
            factors.try_emplace(Domain{range.min, range.max, size},
                                Factor{.count = rows, .first = predicate.column->id});
        auto& factor = it->second;
        factor.count = std::min(factor.count, count);
        record(inserted ? "new_domain" : "correlated_domain", count, factor.first, factor.count);
      } else {
        record("cap_only", count);
      }
    }
    current = filter.input.get();
  }
  // Domain order fixes rounding across predicate order, aliases and
  // filter stacks. A positive estimate must not round down to an empty scan.
  if (kept > 0 && factors.size() > 1) {
    int64_t combined = rows;
    for (const auto& [domain, factor] : factors) {
      const auto before = combined;
      combined = std::max<int64_t>(1, SaturatedEstimate((Int128{combined} * factor.count) / rows));
      if (trace_ != nullptr) {
        trace_->Decision("statistics", "filter_factor", TraceOutcome::kApplied, "multiply",
                         {{"first_column", std::to_underlying(factor.first)},
                          {"rows", rows},
                          {"before", before},
                          {"strongest", factor.count},
                          {"combined", combined}});
      }
    }
    return result(combined < kept ? "combined_domains" : "strongest", std::min(kept, combined),
                  factors.size());
  }
  return result("strongest", kept, factors.size());
}

RowEstimates::CachedColumn& RowEstimates::Lookup(const std::shared_ptr<Table>& table, int field) {
  auto [entry, inserted] = columns_[table].try_emplace(field);
  if (inserted) {
    entry->second.estimate.range = ColumnRangeOf(*table, field, trace_);
  }
  return entry->second;
}

ColumnRange RowEstimates::Range(const std::shared_ptr<Table>& table, int field) {
  return Lookup(table, field).estimate.range;
}

const ColumnEstimate& RowEstimates::Column(const std::shared_ptr<Table>& table, int field) {
  auto& column = Lookup(table, field);
  if (!column.domain_read) {
    column.estimate.domain = ColumnDomain(*table, field, column.estimate.range, trace_);
    column.domain_read = true;
  }
  return column.estimate;
}

std::optional<int64_t> RowEstimates::Rows(const Binding& binding) {
  if (const auto* table = std::get_if<TableSource>(&binding.source())) {
    return RowsOf{.estimates = *this}.Report("bound_table", table->table->exact_row_count());
  }
  return RowsOf{.estimates = *this}.Child(std::get<PlanSource>(binding.source()).root);
}

std::optional<int64_t> RowEstimates::Rows(const LogicalNode& node) {
  return std::visit(RowsOf{.estimates = *this}, node);
}

std::optional<int64_t> EstimateRows(const LogicalNode& node, PlannerTrace* trace) {
  return RowEstimates{trace}.Rows(node);
}

bool MatchesDistinctIntersection(const LogicalNode& input, std::span<const JoinKey> keys,
                                 bool left) {
  // An INTERSECT row is unique on its whole tuple, including NULLs. Both ordinary
  // and NULL-equal comparisons can match at most one such row. A projection can
  // rename or reorder those keys, but a computed replacement can merge values.
  const LogicalNode* node = &input;
  std::vector<const ProjectNode*> projects;
  for (;;) {
    if (const auto* project = std::get_if<ProjectNode>(node)) {
      projects.push_back(project);
      node = project->input.get();
    } else if (const auto* filter = std::get_if<FilterNode>(node)) {
      node = filter->input.get();
    } else if (const auto* compute = std::get_if<ComputeNode>(node)) {
      // Compound filters append a computed predicate. Follow only unchanged
      // column IDs through this layer, never an expression back to its inputs.
      node = compute->input.get();
    } else {
      break;
    }
  }
  const auto* set = std::get_if<SetOperationNode>(node);
  if (set == nullptr || set->formula.empty() ||
      set->formula.back().kind != SetTermKind::kIntersect || set->ids.empty() ||
      set->ids.size() > keys.size() || set->columns.empty() ||
      set->columns.front().size() != set->ids.size()) {
    return false;
  }

  // Follow the compared ids back to the set. Counting comparisons would let two
  // aliases of the same column stand in for a missing key.
  std::unordered_map<ColumnId, LogicalType> compared;
  for (const JoinKey& key : keys) {
    if (key.left.type == key.right.type) {
      const auto& column = left ? key.left : key.right;
      compared.emplace(column.id, column.type);
    }
  }
  for (const ProjectNode* project : projects) {
    std::unordered_map<ColumnId, LogicalType> sources;
    for (std::size_t i = 0; i < project->ids.size(); ++i) {
      const auto match = compared.find(project->ids[i]);
      const auto& column = project->columns[i];
      if (match != compared.end() && match->second == column.type && column.id != kNoColumnId) {
        sources.emplace(column.id, column.type);
      }
    }
    compared = std::move(sources);
  }
  for (std::size_t i = 0; i < set->ids.size(); ++i) {
    const auto match = compared.find(set->ids[i]);
    if (match == compared.end() || match->second != set->columns.front()[i].type) {
      return false;
    }
  }
  return true;
}

namespace {

using ScanColumns = std::unordered_map<ColumnId, std::pair<const ScanNode*, int>>;
using RepeatedScans = std::unordered_map<const ScanNode*, bool>;

// Every column a Scan below `node` defines, as its table and field: the only columns whose domain
// the footers can give. Collected rather than looked up one at a time because one walk answers for
// every column of a pre-grouping.
void ScannedColumns(const LogicalNode& node, ScanColumns& out, RepeatedScans* repeated = nullptr) {
  if (const auto* scan = std::get_if<ScanNode>(&node)) {
    if (repeated != nullptr && !repeated->try_emplace(scan, false).second) {
      repeated->at(scan) = true;
    }
    for (std::size_t i = 0; i < scan->ids.size() && i < scan->fields.size(); ++i) {
      if (scan->ids[i] != kNoColumnId && scan->table != nullptr) {
        out.emplace(scan->ids[i], std::pair(scan, scan->fields[i]));
      }
    }
    return;
  }
  for (const LogicalNodePtr& input : InputsOf(node)) {
    if (input != nullptr) {
      ScannedColumns(*input, out, repeated);
    }
  }
  if (repeated == nullptr) {
    return;
  }
  const auto map = [&](std::span<const ColumnId> ids, std::span<const BoundColumn> columns) {
    for (std::size_t i = 0; i < std::min(ids.size(), columns.size()); ++i) {
      const auto source = out.find(columns[i].id);
      if (ids[i] != kNoColumnId && source != out.end()) {
        out.emplace(ids[i], source->second);
      }
    }
  };
  if (const auto* project = std::get_if<ProjectNode>(&node)) {
    map(project->ids, project->columns);
  } else if (const auto* group = std::get_if<GroupAggregateNode>(&node)) {
    map(group->key_ids, group->keys);
  }
}

std::optional<int64_t> GroupedRows(const GroupAggregateNode& node, std::optional<int64_t> rows,
                                   RowEstimates& estimates) {
  auto* trace = estimates.trace();
  const auto result = [&](std::string_view reason, std::optional<int64_t> groups,
                          ColumnId key = kNoColumnId) {
    if (trace != nullptr) {
      trace->Decision("statistics", "group_rows",
                      groups ? TraceOutcome::kApplied : TraceOutcome::kSkipped, reason,
                      {{"rows", rows.value_or(-1)},
                       {"groups", groups.value_or(-1)},
                       {"keys", node.keys.size()},
                       {"column", std::to_underlying(key)}});
    }
    return groups;
  };
  if (!rows) {
    return result("unknown_input", rows);
  }
  if (*rows <= 1 || node.keys.empty()) {
    return result(node.keys.empty() ? "no_keys" : "at_most_one_row", rows);
  }
  ScanColumns scanned;
  RepeatedScans repeated;
  ScannedColumns(*node.input, scanned, &repeated);

  std::unordered_map<const ScanNode*, std::set<int>> counted;
  int64_t groups = 1;
  for (const BoundColumn& key : node.keys) {
    const auto source = scanned.find(key.id);
    if (source == scanned.end()) {
      return result("missing_source", rows, key.id);
    }
    const auto& [scan, field] = source->second;
    // Two aliases of the same field from the same scan occurrence have the same value.
    // A reused scan node can execute independently down different branches.
    const bool reused = repeated.at(scan);
    if (!reused && !counted[scan].insert(field).second) {
      if (trace != nullptr) {
        trace->Decision(
            "statistics", "group_key", TraceOutcome::kSkipped, "same_field",
            {{"column", std::to_underlying(key.id)}, {"field", field}, {"groups", groups}});
      }
      continue;
    }
    const ColumnRange range = estimates.Range(scan->table, field);
    if (!range.exact) {
      return result("inexact_range", rows, key.id);
    }
    const int64_t non_null = ColumnDomain(*scan->table, field, range, trace).value_or(kLargest);
    const auto before = groups;
    // Allow one NULL group, including NULLs introduced above the scan by an outer join.
    groups = std::min(*rows, SaturatedEstimate(Int128{groups} * (Int128{non_null} + 1)));
    if (trace != nullptr) {
      trace->Decision("statistics", "group_key", TraceOutcome::kApplied,
                      reused ? "reused_scan" : "source_field",
                      {{"column", std::to_underlying(key.id)},
                       {"field", field},
                       {"before", before},
                       {"domain", non_null},
                       {"null_groups", 1},
                       {"groups", groups}});
    }
    if (groups == *rows) {
      return result("input_cap", rows, key.id);
    }
  }
  return result("group_product", groups);
}

}  // namespace

std::optional<CountBuildSize> EstimateCountBuild(const JoinNode& join, RowEstimates& estimates) {
  const auto rows = estimates.Rows(*join.left);
  if (!rows) {
    return std::nullopt;
  }
  const auto& key = join.keys.front();
  const LogicalNode parent(join);
  ScanColumns sources;
  RepeatedScans repeated;
  ScannedColumns(parent, sources, &repeated);

  // Match MakeJoinBuild's retention rule. An absent or stale demand set means
  // every column is live. A filter below the join may read a string we never keep.
  const auto outputs = OutputIds(parent);
  const bool all =
      join.needed_above.empty() || !std::ranges::all_of(join.needed_above, [&](ColumnId id) {
        return std::ranges::contains(outputs, id);
      });
  int64_t width = JoinFieldBytes(key.left.type);
  for (const auto id : OutputIds(*join.left)) {
    if (id == key.left.id || (!all && !std::ranges::binary_search(join.needed_above, id))) {
      continue;
    }
    const auto source = sources.find(id);
    if (source == sources.end()) {
      return std::nullopt;
    }
    const auto& [scan, field] = source->second;
    const auto schema = scan->table->schema();
    if (!schema || field < 0 || field >= schema->num_fields()) {
      return std::nullopt;
    }
    const auto type = FromArrow(*schema->field(field)->type());
    // Gathering across parts can exceed Arrow's 32-bit binary offset limit
    // even when each original part fits. A mean string size cannot rule it out.
    if (!type.ok() || *type == LogicalType::kVarchar) {
      return std::nullopt;
    }
    width += JoinFieldBytes(*type);
  }

  // Only outer filters reduce the number of rows the LEFT join must retain.
  const LogicalNode* input = join.left.get();
  while (const auto* project = std::get_if<ProjectNode>(input)) {
    input = project->input.get();
  }
  const auto kept = estimates.FilteredScanRows(*input, *rows);
  // The exact SEMI admits keys present on both sides. A missing domain
  // supplies no reduction. Follow aliases, including the grouping key.
  int64_t groups = kept;
  for (const auto id : {key.left.id, key.right.id}) {
    if (const auto source = sources.find(id); source != sources.end()) {
      const auto& [scan, field] = source->second;
      groups = std::min(groups, estimates.Column(scan->table, field).domain.value_or(groups));
    }
  }
  // An equality on either side can keep many duplicate rows but at most
  // one group. Follow the key through aliases using the verified positions.
  int budget = kPredicateDomainNodeBudget;
  const auto apply_filters = [&](const LogicalNode& side, const BoundColumn& lookup) {
    const auto* node = &side;
    const auto* column = &lookup;
    while (budget > 0) {
      if (const auto* filter = std::get_if<FilterNode>(node)) {
        const PredicateDomainKey target{.id = column->id, .max_values = groups};
        groups = PredicateTupleBound(*filter, std::span(&target, 1), budget, estimates.trace())
                     .value_or(groups);
        node = filter->input.get();
      } else if (const auto* project = std::get_if<ProjectNode>(node)) {
        const auto slot = Narrow<std::size_t>(column->index);
        if (slot < project->constants.size() && project->constants[slot]) {
          break;  // A projected constant has no source column.
        }
        column = &project->columns[slot];
        node = project->input.get();
      } else if (const auto* compute = std::get_if<ComputeNode>(node);
                 compute != nullptr && !std::ranges::contains(compute->ids, column->id)) {
        node = compute->input.get();
      } else {
        break;
      }
    }
  };
  const auto& group = std::get<GroupAggregateNode>(*join.right);
  const auto& semi = std::get<JoinNode>(*group.input);
  apply_filters(*join.left, key.left);
  apply_filters(*semi.left, semi.keys.front().left);
  return CountBuildSize{.rows = kept, .width = width, .groups = groups};
}

std::vector<std::optional<int64_t>> EachDistinctValues(const LogicalNode& node,
                                                       std::span<const ColumnId> columns,
                                                       std::span<ScanKeyDomain> sources,
                                                       PlannerTrace* trace) {
  if (!sources.empty()) {
    ANTB1_CHECK(sources.size() == columns.size());
  }
  std::vector<std::optional<int64_t>> out;
  out.reserve(columns.size());
  if (columns.empty()) {
    return out;
  }
  ScanColumns scanned;
  ScannedColumns(node, scanned);  // once, however many columns are asked about
  for (const ColumnId column : columns) {
    if (!sources.empty()) {
      sources[out.size()] = {};
    }
    const auto found = scanned.find(column);
    if (found == scanned.end()) {
      out.emplace_back(std::nullopt);  // computed, or from no Scan of this subtree
      continue;
    }
    const auto& [scan, field] = found->second;
    const Table& table = *scan->table;
    const ColumnRange range = ColumnRangeOf(table, field, trace);
    const auto estimate = ColumnDomain(table, field, range, trace);
    if (!sources.empty()) {
      auto& source = sources[out.size()];
      source.scan = scan;
      if (range.exact && estimate.has_value()) {
        const bool may_have_null = table.exact_row_count() != range.non_null;
        source.max_values = SaturatedEstimate(Int128{*estimate} + (may_have_null ? 1 : 0));
      } else {
        source.max_values = table.exact_row_count();
        if (estimate.has_value()) {
          // ColumnDomain has a distinct count for every part here. Even disjoint parts
          // contribute at most this many non-NULL values apiece, plus one shared NULL group.
          const int64_t bound = SaturatedEstimate((Int128{table.num_parts()} * *estimate) + 1);
          source.max_values = std::min(source.max_values.value_or(kLargest), bound);
          source.max_part_values = SaturatedEstimate(Int128{*estimate} + 1);
        }
      }
    }
    out.push_back(estimate);
  }
  return out;
}

std::optional<int64_t> DistinctValues(const LogicalNode& node, std::span<const ColumnId> columns,
                                      PlannerTrace* trace) {
  return GroupCountFromDomains(node, EachDistinctValues(node, columns, {}, trace), trace);
}

std::optional<int64_t> GroupCountFromDomains(const LogicalNode& node,
                                             std::span<const std::optional<int64_t>> domains,
                                             PlannerTrace* trace) {
  return GroupCountFromDomains(domains, EstimateRows(node, trace), trace);
}

std::optional<int64_t> GroupCountFromDomains(std::span<const std::optional<int64_t>> domains,
                                             std::optional<int64_t> rows, PlannerTrace* trace) {
  const auto result = [&](std::string_view reason, std::optional<int64_t> groups) {
    if (trace != nullptr) {
      trace->Decision(
          "statistics", "group_rows", groups ? TraceOutcome::kApplied : TraceOutcome::kSkipped,
          reason,
          {{"rows", rows.value_or(-1)}, {"groups", groups.value_or(-1)}, {"keys", domains.size()}});
    }
    return groups;
  };
  if (domains.empty()) {
    return result("no_domains", std::nullopt);
  }
  Int128 product = 1;
  for (const std::optional<int64_t>& domain : domains) {
    if (!domain.has_value()) {
      return result("unknown_domain", std::nullopt);
    }
    const auto factor = std::max<int64_t>(*domain, 1);
    product = MultiplyEstimate(product, factor);
    if (trace != nullptr) {
      trace->Decision(
          "statistics", "group_key", TraceOutcome::kApplied, "estimated_domain",
          {{"domain", *domain}, {"factor", factor}, {"groups", SaturatedEstimate(product)}});
    }
  }
  const int64_t groups = SaturatedEstimate(product);
  const int64_t capped = rows.has_value() ? std::min(groups, std::max<int64_t>(*rows, 1)) : groups;
  return result(capped < groups ? "domain_product_cap" : "domain_product", capped);
}

}  // namespace antb1::plan
