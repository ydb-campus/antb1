#include "inner_join_inputs.h"

#include <cstddef>
#include <memory>
#include <optional>
#include <set>
#include <utility>
#include <variant>
#include <vector>

#include <arrow/type.h>

#include "antb1/common/check.h"
#include "antb1/plan/logical_plan.h"
#include "antb1/plan/optimizer.h"
#include "antb1/plan/types.h"

#include "join_region.h"
#include "join_statistics.h"
#include "key_type.h"
#include "logical_plan_internal.h"

namespace antb1::plan {
namespace {

// Only a direct copy or an exact widening preserves both the domain and NULLs.
const ColumnExpr* DomainSource(const Expr* expr) {
  while (const auto* cast = std::get_if<CastExpr>(&expr->node)) {
    if (!IsExactWidening(cast->operand->type, expr->type)) {
      return nullptr;
    }
    expr = cast->operand.get();
  }
  return std::get_if<ColumnExpr>(&expr->node);
}

struct InputBuilder {
  RowEstimates& estimates;
  InnerInputs out;
  std::set<ColumnId> keys;
  std::vector<ColumnId> reads;

  bool Scan(const ScanNode& scan, const LogicalNode& filtered) {
    if (!scan.table || scan.fields.size() != scan.ids.size()) {
      return false;
    }
    const auto& schema = scan.table->schema();
    const auto rows = scan.table->exact_row_count();
    for (std::size_t i = 0; i < scan.ids.size(); ++i) {
      const int field = scan.fields[i];
      if (field < 0 || field >= schema->num_fields()) {
        return false;
      }
      const auto& physical = schema->field(field);
      const auto type = FromArrow(*physical->type());
      if (!type.ok()) {
        continue;  // Before pruning, a scan can include unsupported, unused fields.
      }
      const ColumnId id = scan.ids[i];
      auto& info = out.columns[id];
      info.column = {
          .id = id, .name = physical->name(), .type = *type, .qualifier = scan.table_name};
      if (keys.contains(id)) {
        const auto range = estimates.Range(scan.table, field);
        info.domain = ColumnDomain(*scan.table, field, range);
        info.non_null = range.exact && rows == range.non_null;
        if (range.exact && rows && range.non_null < *rows) {
          info.nullable_scan = NullableKey{.non_null = range.non_null, .rows = *rows};
        }
      }
    }
    auto& relation = out.relations.emplace_back();
    if (rows) {
      relation.rows = estimates.FilteredScanRows(filtered, *rows);
    }
    return true;
  }

  bool Input(const LogicalNode& root) {
    const LogicalNode* node = &root;
    while (const auto* filter = std::get_if<FilterNode>(node)) {
      for (const Predicate& predicate : filter->predicates) {
        if (!CanSkipPredicate(predicate)) {
          return false;
        }
        if (predicate.column) {
          reads.push_back(predicate.column->id);
        }
        if (predicate.other) {
          reads.push_back(predicate.other->id);
        }
      }
      node = filter->input.get();
    }
    if (const auto* scan = std::get_if<ScanNode>(node)) {
      return Scan(*scan, root);  // Only filters directly over a scan have field estimates.
    }
    const auto* compute = std::get_if<ComputeNode>(node);
    if (compute == nullptr) {
      return false;
    }
    // Pass key demand down to the scan, then copy its statistics back up.
    std::vector<std::pair<ColumnId, ColumnId>> copies;
    for (std::size_t i = 0; i < compute->exprs.size(); ++i) {
      const auto& expr = compute->exprs[i];
      if (!IsDeterministic(expr) || !CanEvaluateOnUnmatchedRow(*expr, compute->input)) {
        return false;
      }
      CollectColumnIds(*expr, reads);
      const ColumnId id = compute->ids[i];
      out.columns[id].column = {.id = id, .name = expr->name, .type = expr->type};
      if (const auto* source = DomainSource(expr.get()); source != nullptr && keys.contains(id)) {
        keys.insert(source->id);
        copies.emplace_back(id, source->id);
      }
    }
    if (!Input(*compute->input)) {
      return false;
    }
    for (const auto& [id, source] : copies) {
      const auto from = out.columns.find(source);
      if (from == out.columns.end()) {
        return false;
      }
      auto& to = out.columns[id];
      to.domain = from->second.domain;
      to.non_null = from->second.non_null;
    }
    return true;
  }
};

}  // namespace

const InnerColumn& InnerInputs::Column(ColumnId source) const {
  const auto it = columns.find(source);
  ANTB1_CHECK(it != columns.end());
  return it->second;
}

std::optional<JoinEdge> InnerInputs::Key(const JoinRegion& region, const JoinKey& key) const {
  const auto& a = region.SourceOf(key.left.id);
  const auto& b = region.SourceOf(key.right.id);
  const auto type = Column(a.source).column.type;
  if (type != Column(b.source).column.type || type != key.left.type || type != key.right.type ||
      !KeyType(type, type)) {
    return std::nullopt;
  }
  return JoinEdge{.a = a.producer,
                  .b = b.producer,
                  .a_key = a.source,
                  .b_key = b.source,
                  .null_equal = key.null_equal};
}

void InnerInputs::SetDomains(JoinEdge& key) const {
  const auto& a = Column(key.a_key);
  const auto& b = Column(key.b_key);
  // Non-NULL domains alone cannot rule out matches between two NULLs.
  if (!key.null_equal || a.non_null || b.non_null) {
    key.a_domain = a.domain;
    key.b_domain = b.domain;
  }
}

LogicalNodePtr InnerInputs::Restore(const JoinRegion& region, const LogicalNodePtr& original,
                                    LogicalNodePtr root) const {
  if (OutputIds(*root) != region.output) {
    const auto* top = DirectProject(original);
    ProjectNode project{.input = std::move(root), .ids = region.output, .span = SpanOf(*original)};
    for (std::size_t i = 0; i < project.ids.size(); ++i) {
      const auto source = region.SourceOf(project.ids[i]).source;
      auto column = top != nullptr ? top->columns[i] : Column(source).column;
      column.id = source;
      project.columns.push_back(std::move(column));
    }
    root = std::make_shared<const LogicalNode>(std::move(project));
  }
  ANTB1_CHECK(OutputIds(*root) == region.output);
  ANTB1_CHECK(HasResolvableColumns(root));
  return PruneForMaterialization(root);
}

std::optional<InnerInputs> DescribeInnerInputs(const JoinRegion& region, RowEstimates& estimates) {
  InputBuilder builder{.estimates = estimates, .reads = region.output};
  for (const auto& op : region.joins) {
    const auto& join = op.node();
    if (Traits(join.kind).appends_mark) {
      builder.out.columns[join.mark].column = {
          .id = join.mark, .name = "mark", .type = LogicalType::kBoolean};
    }
    for (const auto& key : join.keys) {
      builder.keys.insert(region.SourceOf(key.left.id).source);
      builder.keys.insert(region.SourceOf(key.right.id).source);
    }
    for (const auto& expr : join.residual) {
      CollectColumnIds(*expr, builder.reads);
    }
  }
  for (const auto& input : region.inputs) {
    if (!builder.Input(*input)) {
      return std::nullopt;
    }
  }
  for (const ColumnId id : builder.reads) {
    if (!builder.out.columns.contains(region.SourceOf(id).source)) {
      return std::nullopt;
    }
  }
  for (const ColumnId id : builder.keys) {
    if (!builder.out.columns.contains(id)) {
      return std::nullopt;
    }
  }
  // A scan carries the table name. Direct key reads retain the binding name
  // needed to distinguish the occurrences of a self join in EXPLAIN.
  for (const auto& op : region.joins) {
    for (const auto& key : op.node().keys) {
      for (const auto* read : {&key.left, &key.right}) {
        if (read->id == region.SourceOf(read->id).source) {
          auto& column = builder.out.columns[read->id].column;
          column.name = read->name;
          column.qualifier = read->qualifier;
        }
      }
    }
  }
  return std::move(builder.out);
}

}  // namespace antb1::plan
