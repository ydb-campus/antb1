#include "join_region.h"

#include <algorithm>
#include <cstddef>
#include <map>
#include <memory>
#include <optional>
#include <utility>
#include <variant>
#include <vector>

#include "antb1/common/check.h"
#include "antb1/plan/logical_plan.h"

#include "join_graph.h"
#include "logical_plan_internal.h"
#include "unnesting.h"

namespace antb1::plan {

bool GuardedJoin(const JoinNode& join) {
  return join.verify_dimension_business_field.has_value() || join.prepare_probe_build_first ||
         join.shared_group_prefilter || join.routes_periods || join.build_row_limit.has_value();
}

JoinSearchReason JoinRegionRejection(const JoinNode& join, JoinRegionMode mode) {
  using enum JoinSearchReason;
  if (GuardedJoin(join)) {
    return kGuardedJoin;
  }
  // ONE-ROW is the only predicate-free placement. DescribeInnerInputs
  // must still prove totality and cardinality for either scalar kind.
  if (Traits(join.kind).one_row || Traits(join.kind).single_match) {
    return mode == JoinRegionMode::kDirected ? kNone : kUnsupportedJoinShape;
  }
  if (join.keys.empty() && join.residual.empty()) {
    return kCrossProduct;
  }
  if (join.kind == JoinKind::kInner) {
    return kNone;
  }
  if (mode != JoinRegionMode::kDirected) {
    return kUnsupportedJoinShape;
  }
  if (Traits(join.kind).null_aware) {
    // HasResolvableColumns already rejects NULL-equal keys and residuals.
    return join.build == BuildSide::kRight && join.keys.size() == 1 ? kNone : kUnsupportedJoinShape;
  }
  const bool directed = join.kind == JoinKind::kLeft || join.kind == JoinKind::kSemi ||
                        join.kind == JoinKind::kAnti || join.kind == JoinKind::kMark ||
                        IsStrictFullJoin(join);
  return directed ? kNone : kUnsupportedJoinShape;
}

namespace {

// HasResolvableColumns checks visibility at each read before this walk. The map
// here tracks provenance, including ids no longer visible after a projection.
class RegionBuilder {
 public:
  explicit RegionBuilder(JoinRegionMode mode = JoinRegionMode::kInner) : mode_(mode) {}

  [[nodiscard]] JoinSearchReason reason() const { return reason_; }

  std::optional<JoinRegion> Extract(const LogicalNodePtr& root) {
    auto top = root;
    while (const auto* project = DirectProject(top)) {
      top = project->input;
    }
    const auto* join = std::get_if<JoinNode>(top.get());
    reason_ = join == nullptr ? JoinSearchReason::kNotJoin : JoinRegionRejection(*join, mode_);
    if (reason_ != JoinSearchReason::kNone || Visit(root) == 0) {
      return std::nullopt;
    }
    region_.output = OutputIds(*root);
    return std::move(region_);
  }

 private:
  // Zero declines an oversized region before allocating a bit for its next input.
  JoinMask Visit(const LogicalNodePtr& node, bool scalar_build = false) {
    if (const auto* project = DirectProject(node)) {
      return Project(node, *project, scalar_build);
    }
    if (scalar_build) {
      // Unnesting can append a direct copy of the selected scalar value
      // alongside the correlation keys. Treat only such copies as aliases.
      if (const auto* compute = std::get_if<ComputeNode>(node.get())) {
        const JoinMask child = Visit(compute->input, true);
        if (child == 0) {
          return 0;
        }
        for (std::size_t i = 0; i < compute->exprs.size(); ++i) {
          const auto* read = std::get_if<ColumnExpr>(&compute->exprs[i]->node);
          if (read == nullptr) {
            reason_ = JoinSearchReason::kComputedScalar;
            return 0;
          }
          region_.columns.emplace(compute->ids[i], region_.SourceOf(read->id));
        }
        region_.projections[child].push_back(node);
        return child;
      }
    }
    if (const auto* join = std::get_if<JoinNode>(node.get());
        join != nullptr && JoinRegionRejection(*join, mode_) == JoinSearchReason::kNone) {
      return Join(node, *join);
    }
    const std::size_t input = region_.inputs.size();
    if (input == kSearchRelations) {
      reason_ = JoinSearchReason::kVertexLimit;
      return 0;
    }
    region_.inputs.push_back(node);
    for (const ColumnId id : OutputIds(*node)) {
      region_.columns.emplace(id, RegionColumn{.producer = input, .source = id});
    }
    return JoinVertex(input);
  }

  JoinMask Project(const LogicalNodePtr& node, const ProjectNode& project, bool scalar_build) {
    const JoinMask child = Visit(project.input, scalar_build);
    if (child == 0) {
      return 0;
    }
    for (std::size_t i = 0; i < project.ids.size(); ++i) {
      const ColumnId read = project.columns[i].id;
      const ColumnId id = project.ids[i];
      // Reordering projects pass ids through. An alias defines a new id even if
      // another slot in this very projection already reads the same column.
      if (id != read) {
        region_.columns.emplace(id, region_.SourceOf(read));
      }
    }
    region_.projections[child].push_back(node);
    return child;
  }

  JoinMask Join(const LogicalNodePtr& node, const JoinNode& join) {
    const JoinMask left = Visit(join.left);
    if (left == 0) {
      return 0;
    }
    const auto traits = Traits(join.kind);
    const JoinMask right = Visit(join.right, traits.single_match || traits.one_row);
    if (right == 0) {
      return 0;
    }
    RegionJoin op{.left = left, .right = right, .original = node};
    for (const JoinKey& key : join.keys) {
      const auto& a = region_.SourceOf(key.left.id);
      const auto& b = region_.SourceOf(key.right.id);
      if (a.is_mark || b.is_mark) {
        reason_ = JoinSearchReason::kMarkKey;
        return 0;  // The executor cannot hash a BOOLEAN key.
      }
      op.keys.emplace_back(JoinVertex(a.producer), JoinVertex(b.producer),
                           JoinPredicateId{next_predicate_++});
    }
    for (const ExprPtr& expr : join.residual) {
      std::vector<ColumnId> reads;
      CollectColumnIds(*expr, reads);
      RegionResidual residual{.predicate = JoinPredicateId{next_predicate_++}};
      for (const ColumnId id : reads) {
        const auto& column = region_.SourceOf(id);
        residual.reads |= column.Visibility();
        // Anchor a mark consumer to its producer's complete matching input.
        // The visibility check also requires the operator itself to have fired.
        residual.inputs |=
            column.is_mark ? region_.joins[column.producer].right : JoinVertex(column.producer);
      }
      op.residuals.push_back(residual);
    }
    if (Traits(join.kind).appends_mark) {
      region_.columns.emplace(
          join.mark,
          RegionColumn{.producer = region_.joins.size(), .source = join.mark, .is_mark = true});
    }
    region_.joins.push_back(std::move(op));
    return left | right;
  }

  JoinRegionMode mode_;
  JoinSearchReason reason_ = JoinSearchReason::kNone;
  JoinRegion region_;
  std::size_t next_predicate_ = 0;
};

// Replay keeps both inputs equivalent. WithInputs normally invalidates a join's
// right input estimate on a pointer change, even for an exact copy of that input.
LogicalNodePtr Replay(const JoinNode& original, LogicalNodePtr left, LogicalNodePtr right) {
  JoinNode join = original;
  join.left = std::move(left);
  join.right = std::move(right);
  return std::make_shared<const LogicalNode>(std::move(join));
}

LogicalNodePtr RebuildBelow(const LogicalNodePtr& node) {
  if (auto region = RegionBuilder{}.Extract(node)) {
    for (auto& input : region->inputs) {
      input = RebuildBelow(input);
    }
    return RebuildJoinRegion(*region);
  }
  const auto* join = std::get_if<JoinNode>(node.get());
  if (join != nullptr && GuardedJoin(*join)) {
    return node;
  }
  auto children = InputsOf(*node);
  bool changed = false;
  for (auto& child : children) {
    if (child) {
      auto rebuilt = RebuildBelow(child);
      changed = changed || rebuilt != child;
      child = std::move(rebuilt);
    }
  }
  if (!changed) {
    return node;
  }
  if (join != nullptr) {
    return Replay(*join, std::move(children[0]), std::move(children[1]));
  }
  return WithInputs(*node, std::move(children));
}

}  // namespace

bool IsStrictFullJoin(const JoinNode& join) {
  return join.kind == JoinKind::kFull && !join.keys.empty() && join.residual.empty() &&
         std::ranges::none_of(join.keys, &JoinKey::null_equal);
}

const JoinNode& RegionJoin::node() const {
  const auto* join = std::get_if<JoinNode>(original.get());
  ANTB1_CHECK(join != nullptr);
  return *join;
}

const RegionColumn& JoinRegion::SourceOf(ColumnId id) const {
  const auto source = columns.find(id);
  // Every visible read was checked before extraction. A missing producer here
  // means the region walk lost a definition.
  ANTB1_CHECK(source != columns.end());
  return source->second;
}

std::optional<JoinRegion> ExtractJoinRegion(const LogicalNodePtr& root, JoinRegionMode mode,
                                            bool* oversized, JoinSearchReason* reason) {
  const bool dependent = FirstDependentJoin(root) != nullptr;
  if (oversized != nullptr) {
    *oversized = false;
  }
  if (dependent || !HasResolvableColumns(root)) {
    if (reason != nullptr) {
      *reason = dependent ? JoinSearchReason::kDependentJoin : JoinSearchReason::kUnresolvedColumns;
    }
    return std::nullopt;
  }
  RegionBuilder builder(mode);
  auto region = builder.Extract(root);
  if (reason != nullptr) {
    *reason = builder.reason();
  }
  if (oversized != nullptr && builder.reason() == JoinSearchReason::kVertexLimit) {
    *oversized = true;
  }
  return region;
}

LogicalNodePtr RebuildJoinRegion(const JoinRegion& region) {
  std::map<JoinMask, LogicalNodePtr> plans;
  const auto put = [&](JoinMask mask, LogicalNodePtr tree) {
    const auto projects = region.projections.find(mask);
    if (projects != region.projections.end()) {
      for (const auto& project : projects->second) {
        tree = WithInputs(*project, {tree});
      }
    }
    ANTB1_CHECK(plans.emplace(mask, std::move(tree)).second);
  };
  const auto take = [&](JoinMask mask) {
    auto plan = plans.extract(mask);
    ANTB1_CHECK(!plan.empty());
    return std::move(plan.mapped());
  };
  for (std::size_t i = 0; i < region.inputs.size(); ++i) {
    put(JoinVertex(i), region.inputs[i]);
  }
  for (const RegionJoin& op : region.joins) {
    put(op.left | op.right, Replay(op.node(), take(op.left), take(op.right)));
  }
  ANTB1_CHECK(plans.size() == 1);
  auto root = std::move(plans.begin()->second);
  ANTB1_CHECK(OutputIds(*root) == region.output);
  return root;
}

LogicalPlan RebuildJoinRegions(const LogicalPlan& plan) {
  if (FirstDependentJoin(plan.root) != nullptr || !HasResolvableColumns(plan.root, &plan.output)) {
    return plan;
  }
  return ResolvePositions({.root = RebuildBelow(plan.root), .output = plan.output});
}

}  // namespace antb1::plan
