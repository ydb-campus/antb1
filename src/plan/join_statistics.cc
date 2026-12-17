#include "join_statistics.h"

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <iterator>
#include <limits>
#include <map>
#include <memory>
#include <optional>
#include <set>
#include <span>
#include <tuple>
#include <unordered_map>
#include <utility>
#include <variant>
#include <vector>

#include "antb1/common/check.h"
#include "antb1/common/int128.h"
#include "antb1/common/narrow.h"
#include "antb1/plan/logical_plan.h"
#include "antb1/plan/table.h"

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

  std::optional<int64_t> operator()(const ScanNode& node) const {
    return node.table->exact_row_count();
  }
  std::optional<int64_t> operator()(const FilterNode& node) const { return Input(node); }
  std::optional<int64_t> operator()(const WindowNode& node) const { return Input(node); }
  std::optional<int64_t> operator()(const ComputeNode& node) const { return Input(node); }
  std::optional<int64_t> operator()(const ProjectNode& node) const { return Input(node); }
  std::optional<int64_t> operator()(const AggregateNode& /*node*/) const { return 1; }
  std::optional<int64_t> operator()(const GroupAggregateNode& node) const {
    return GroupedRows(node, Input(node), estimates);
  }
  std::optional<int64_t> operator()(const SortNode& node) const { return Input(node); }
  std::optional<int64_t> operator()(const LimitNode& node) const { return Input(node); }
  std::optional<int64_t> operator()(const RowCountNode& /*node*/) const { return 1; }
  // The join order's own estimate for this join, kept on the node (ADR 0026): the domains rule 3
  // divides by are not reachable from a plan node, so nothing here could recompute it.
  std::optional<int64_t> operator()(const JoinNode& node) const { return node.estimate; }
  // A dependent join outputs at most its left input's rows, for every kind the unnesting pass
  // admits: a semi or an anti join keeps a subset of them, and a one-row join pairs each with the
  // subquery's single row (ADR 0023 refuses every other kind). The pass rewrites top-down, so the
  // outer of two nested dependent joins is rewritten while its left input still holds the inner
  // one -- and reading that as unknown left the outer join building on its subquery however
  // lopsided it was (ADR 0026). Over-estimating a left input makes ChooseBuildSide flip less
  // readily, which is the safe direction.
  std::optional<int64_t> operator()(const DependentJoinNode& node) const {
    return estimates.Rows(*node.left);
  }
  // Its inputs' rows added up, saturated; unknown where any input's is, since an unknown must never
  // read as small.
  std::optional<int64_t> operator()(const UnionAllNode& node) const {
    Int128 rows = 0;
    for (const LogicalNodePtr& input : node.inputs) {
      const std::optional<int64_t> input_rows = estimates.Rows(*input);
      if (!input_rows.has_value()) {
        return std::nullopt;
      }
      rows += std::max<int64_t>(*input_rows, 0);
    }
    return SaturatedEstimate(rows);
  }

  // Following the formula (ADR 0039): a UNION its operands' rows added up, an INTERSECT the
  // smallest operand's, an EXCEPT its first operand's -- the ALL forms alike, a bound on the copies
  // -- unknown where an operand it reads is unknown, except that an INTERSECT is bounded by its
  // known operands.
  std::optional<int64_t> operator()(const SetOperationNode& node) const {
    if (CheckSetFormula(node.formula, node.inputs.size()).has_value()) {
      return std::nullopt;
    }
    std::vector<std::optional<int64_t>> stack;
    for (const SetTerm& term : node.formula) {
      if (term.kind == SetTermKind::kInput) {
        stack.push_back(estimates.Rows(*node.inputs.at(term.input)));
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
      stack.erase(first, stack.end());
      stack.push_back(rows);
    }
    return stack.back();
  }

  // At most every input row's group in every set, and the empty set's row over no input.
  std::optional<int64_t> operator()(const GroupingSetsNode& node) const {
    const std::optional<int64_t> rows = Input(node);
    if (!rows.has_value()) {
      return std::nullopt;
    }
    return SaturatedEstimate(Int128{std::max<int64_t>(*rows, 1)} * Int128{std::ssize(node.sets)});
  }

  template <class Node>
  std::optional<int64_t> Input(const Node& node) const {
    return estimates.Rows(*node.input);
  }
};

}  // namespace

RowEstimates::OverlapScan RowEstimates::ReserveOverlapScan(int64_t rows, int64_t parts,
                                                           bool defer) {
  if (rows <= 0 || parts <= 0 || rows > overlap_rows_left_ || parts > overlap_parts_left_) {
    return OverlapScan::kUnavailable;
  }
  if (defer) {
    overlap_deferred_ = true;
    return OverlapScan::kDeferred;
  }
  overlap_rows_left_ -= rows;
  overlap_parts_left_ -= parts;
  return OverlapScan::kReserved;
}

std::optional<int64_t> ColumnDomain(const Table& table, int field, const ColumnRange& range) {
  if (table.num_parts() <= 0) {
    return 0;  // a table without parts has no value
  }
  // 1. The integer range over the parts, capped at the non-NULL values, when every part has a
  // range (its min at most its max, as in every valid footer) or only NULLs.
  if (range.exact) {
    if (!range.min.has_value() || !range.max.has_value()) {
      return 0;  // every value is NULL
    }
    // max - min + 1, saturated: the range of 128-bit values (HUGEINT) can exceed an Int128.
    Int128 span = kInt128Max;
    if (Int128 difference = 0; !__builtin_sub_overflow(*range.max, *range.min, &difference)) {
      span = CheckedAdd(difference, 1).value_or(kInt128Max);
    }
    return SaturatedEstimate(std::min(span, Int128{range.non_null}));
  }
  // 2. The largest hint, when every part has one. Only this rule needs the parts again.
  int64_t largest = 0;
  for (int64_t part = 0; part < table.num_parts(); ++part) {
    const std::optional<int64_t> hint = table.part_distinct_count(part, field);
    if (!hint.has_value()) {
      return std::nullopt;
    }
    largest = std::max(largest, *hint);
  }
  return largest;
}

std::optional<int64_t> KeyDomain(const Table& table, int field) {
  return ColumnDomain(table, field, ColumnRangeOf(table, field));
}

ColumnRange ColumnRangeOf(const Table& table, int field) {
  const int64_t parts = table.num_parts();
  ColumnRange out;
  if (parts <= 0) {
    return out;  // nothing to read: not exact, so every predicate takes its default factor
  }
  Int128 non_null = 0;
  for (int64_t part = 0; part < parts; ++part) {
    const std::optional<PartStats> stats = table.part_stats(part, field);
    if (!stats.has_value()) {
      return {};  // a column whose type has no statistics (ADR 0021), or a part without them
    }
    if (stats->null_count >= stats->rows) {
      continue;  // only NULLs: no value of the part counts, and the part is still exact
    }
    if (!stats->min.has_value() || !stats->max.has_value() || *stats->min > *stats->max) {
      return {};
    }
    non_null += std::max<int64_t>(stats->rows - std::max<int64_t>(stats->null_count, 0), 0);
    out.min = out.min.has_value() ? std::min(*out.min, *stats->min) : *stats->min;
    out.max = out.max.has_value() ? std::max(*out.max, *stats->max) : *stats->max;
  }
  out.non_null = SaturatedEstimate(non_null);
  out.exact = true;
  return out;
}

int64_t PredicateRows(int64_t rows, const Predicate& predicate, const ColumnRange& range,
                      std::optional<int64_t> domain) {
  ANTB1_CHECK(rows >= 0);
  // `rows` of a relation that has any, never estimated at none: a relation estimated at no row is
  // ordered first and makes every estimate after it 0 too, so a predicate that keeps few rows must
  // not be rounded down to keeping none.
  const auto at_least_one = [rows](Int128 kept) {
    return std::clamp<int64_t>(SaturatedEstimate(kept), rows == 0 ? 0 : 1, rows);
  };
  // `rows` times `numerator` over `denominator`, rounded down but never to no row at all unless the
  // numerator is 0.
  const auto scaled = [rows, &at_least_one](Int128 numerator, Int128 denominator) {
    if (numerator <= 0) {
      return int64_t{0};
    }
    // `rows` times a numerator that a 128-bit column's range can make very large overflows before
    // the division brings it back. Every caller passes a numerator no larger than its denominator,
    // so the true quotient is at most `rows`: keeping every row is the answer that errs toward the
    // plan this relation already had.
    Int128 product = 0;
    if (__builtin_mul_overflow(Int128{rows}, numerator, &product)) {
      return rows;
    }
    return at_least_one(product / std::max<Int128>(denominator, 1));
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
      return 0;
    case Predicate::Kind::kIsNotNull:
      return range.exact ? std::min(rows, range.non_null) : scaled(kNotNullDefault, kDefaultScale);
    case Predicate::Kind::kIsNull:
      // The complement of IS NOT NULL, never none: `rows` may already be cut by other conjuncts,
      // while the null count is the whole table's.
      return range.exact ? complement(std::min(rows, range.non_null))
                         : scaled(kDefaultScale - kNotNullDefault, kDefaultScale);
    case Predicate::Kind::kCompare: {
      switch (predicate.op) {
        case CompareOp::kEq:
          // A constant the column's range excludes matches no row, as a range comparison outside
          // the range admits none.
          if (outside(predicate.constant)) {
            return 0;
          }
          return domain.has_value() ? scaled(1, *domain) : scaled(kEqualDefault, kDefaultScale);
        case CompareOp::kNe:
          // The mirror: a constant the range excludes excludes no row, so every row passes. Without
          // this the complement of a column of one value estimates a relation at almost none of its
          // rows, which would order it first and build on the wrong side of its joins.
          if (outside(predicate.constant)) {
            return rows;
          }
          return domain.has_value() ? complement(scaled(1, *domain))
                                    : scaled(kDefaultScale - kEqualDefault, kDefaultScale);
        case CompareOp::kLt:
        case CompareOp::kLe:
        case CompareOp::kGt:
        case CompareOp::kGe: {
          if (!ranged || constant == nullptr) {
            return scaled(kRangeDefault, kDefaultScale);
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
            return scaled(kRangeDefault, kDefaultScale);
          }
          if (closed) {
            const std::optional<Int128> inclusive = CheckedAdd(admitted, 1);
            if (!inclusive.has_value()) {
              return scaled(kRangeDefault, kDefaultScale);
            }
            admitted = *inclusive;
          }
          return scaled(std::clamp<Int128>(admitted, 0, span), span);
        }
      }
      return scaled(kRangeDefault, kDefaultScale);
    }
    case Predicate::Kind::kIn: {
      // Only a value the column's range admits can match, so a list of values it all excludes
      // matches no row.
      const int64_t matching = std::ranges::count_if(
          predicate.values, [&outside](const Constant& value) { return !outside(value); });
      if (matching == 0) {
        return 0;
      }
      return domain.has_value() ? scaled(matching, *domain) : scaled(kEqualDefault, kDefaultScale);
    }
    case Predicate::Kind::kNotIn: {
      const int64_t matching = std::ranges::count_if(
          predicate.values, [&outside](const Constant& value) { return !outside(value); });
      if (matching == 0) {
        return rows;  // the mirror of kIn: nothing to exclude
      }
      return domain.has_value() ? complement(scaled(matching, *domain))
                                : scaled(kDefaultScale - kEqualDefault, kDefaultScale);
    }
    case Predicate::Kind::kLike:
      return scaled(kLikeDefault, kDefaultScale);
    case Predicate::Kind::kNotLike:
      return scaled(kDefaultScale - kLikeDefault, kDefaultScale);
    case Predicate::Kind::kCompareColumns:
    case Predicate::Kind::kIsDistinct:
    case Predicate::Kind::kIsNotDistinct:
    case Predicate::Kind::kIsTrue:
      return scaled(kOtherDefault, kDefaultScale);
  }
  return rows;
}

int64_t RowEstimates::FilteredScanRows(const LogicalNode& node, int64_t rows, ScanFilterMode mode) {
  const LogicalNode* input = &node;
  while (const auto* filter = std::get_if<FilterNode>(input)) {
    input = filter->input.get();
  }
  const auto* scan = std::get_if<ScanNode>(input);
  if (scan == nullptr || scan->table == nullptr || scan->ids.size() != scan->fields.size()) {
    return rows;
  }
  int64_t kept = rows;
  // Every predicate caps the estimate. For discrete restrictions, also combine
  // distinct domains. Treat fields with indistinguishable bounds and domain
  // size as potentially correlated, even if they have different column ids.
  using Domain = std::tuple<std::optional<Int128>, std::optional<Int128>, int64_t>;
  std::map<Domain, int64_t> factors;
  for (const LogicalNode* current = &node; current != input;) {
    const auto& filter = std::get<FilterNode>(*current);
    for (const Predicate& predicate : filter.predicates) {
      if (predicate.kind == Predicate::Kind::kFalse) {
        return 0;
      }
      if (!predicate.column) {
        continue;
      }
      const auto at = std::ranges::find(scan->ids, predicate.column->id);
      if (at == scan->ids.end()) {
        continue;
      }
      const int field = scan->fields[Narrow<std::size_t>(at - scan->ids.begin())];
      const auto& [range, domain] = Column(scan->table, field);
      const auto count = PredicateRows(rows, predicate, range, domain);
      kept = std::min(kept, count);
      const auto size = domain.value_or(0);
      if (mode == ScanFilterMode::kDistinctDomains && size > 0 &&
          (predicate.kind == Predicate::Kind::kIn ||
           (predicate.kind == Predicate::Kind::kCompare && predicate.op == CompareOp::kEq))) {
        auto& strongest =
            factors.try_emplace(Domain{range.min, range.max, size}, rows).first->second;
        strongest = std::min(strongest, count);
      }
    }
    current = filter.input.get();
  }
  // Domain order fixes rounding across predicate order, aliases and
  // filter stacks. A positive estimate must not round down to an empty scan.
  if (kept > 0 && factors.size() > 1) {
    int64_t combined = rows;
    for (const auto& [domain, count] : factors) {
      combined = std::max<int64_t>(1, SaturatedEstimate((Int128{combined} * count) / rows));
    }
    kept = std::min(kept, combined);
  }
  return kept;
}

RowEstimates::CachedColumn& RowEstimates::Lookup(const std::shared_ptr<Table>& table, int field) {
  auto [entry, inserted] = columns_[table].try_emplace(field);
  if (inserted) {
    entry->second.estimate.range = ColumnRangeOf(*table, field);
  }
  return entry->second;
}

ColumnRange RowEstimates::Range(const std::shared_ptr<Table>& table, int field) {
  return Lookup(table, field).estimate.range;
}

const ColumnEstimate& RowEstimates::Column(const std::shared_ptr<Table>& table, int field) {
  auto& column = Lookup(table, field);
  if (!column.domain_read) {
    column.estimate.domain = ColumnDomain(*table, field, column.estimate.range);
    column.domain_read = true;
  }
  return column.estimate;
}

std::optional<int64_t> RowEstimates::Rows(const Binding& binding) {
  if (const auto* table = std::get_if<TableSource>(&binding.source())) {
    return table->table->exact_row_count();
  }
  return Rows(*std::get<PlanSource>(binding.source()).root);
}

std::optional<int64_t> RowEstimates::Rows(const LogicalNode& node) {
  return std::visit(RowsOf{.estimates = *this}, node);
}

std::optional<int64_t> EstimateRows(const LogicalNode& node) { return RowEstimates{}.Rows(node); }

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
  if (!rows || *rows <= 1 || node.keys.empty()) {
    return rows;
  }
  ScanColumns scanned;
  RepeatedScans repeated;
  ScannedColumns(*node.input, scanned, &repeated);

  std::unordered_map<const ScanNode*, std::set<int>> counted;
  int64_t groups = 1;
  for (const BoundColumn& key : node.keys) {
    const auto source = scanned.find(key.id);
    if (source == scanned.end()) {
      return rows;
    }
    const auto& [scan, field] = source->second;
    // Two aliases of the same field from the same scan occurrence have the same value.
    // A reused scan node can execute independently down different branches.
    if (!repeated.at(scan) && !counted[scan].insert(field).second) {
      continue;
    }
    const ColumnRange range = estimates.Range(scan->table, field);
    if (!range.exact) {
      return rows;
    }
    const int64_t non_null = ColumnDomain(*scan->table, field, range).value_or(kLargest);
    // Allow one NULL group, including NULLs introduced above the scan by an outer join.
    groups = std::min(*rows, SaturatedEstimate(Int128{groups} * (Int128{non_null} + 1)));
    if (groups == *rows) {
      return rows;
    }
  }
  return groups;
}

}  // namespace

std::vector<std::optional<int64_t>> EachDistinctValues(const LogicalNode& node,
                                                       std::span<const ColumnId> columns,
                                                       std::span<ScanKeyDomain> sources) {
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
    const ColumnRange range = ColumnRangeOf(table, field);
    const auto estimate = ColumnDomain(table, field, range);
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

std::optional<int64_t> DistinctValues(const LogicalNode& node, std::span<const ColumnId> columns) {
  return GroupCountFromDomains(node, EachDistinctValues(node, columns));
}

std::optional<int64_t> GroupCountFromDomains(const LogicalNode& node,
                                             std::span<const std::optional<int64_t>> domains) {
  return GroupCountFromDomains(domains, EstimateRows(node));
}

std::optional<int64_t> GroupCountFromDomains(std::span<const std::optional<int64_t>> domains,
                                             std::optional<int64_t> rows) {
  if (domains.empty()) {
    return std::nullopt;
  }
  Int128 product = 1;
  for (const std::optional<int64_t>& domain : domains) {
    if (!domain.has_value()) {
      return std::nullopt;
    }
    product = MultiplyEstimate(product, std::max<int64_t>(*domain, 1));
  }
  const int64_t groups = SaturatedEstimate(product);
  return rows.has_value() ? std::min(groups, std::max<int64_t>(*rows, 1)) : groups;
}

}  // namespace antb1::plan
