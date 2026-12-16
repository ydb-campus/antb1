#pragma once

#include <cstdint>
#include <string_view>
#include <utility>

namespace antb1::plan {

// Stable, data-free diagnostics. The same reason can decline one region or
// trigger a statement rebind if the decline leaves an unverified order.
enum class JoinSearchReason : std::uint8_t {
  kNone,
  kOverlapScanDeferred,
  kUnnestingRefusal,
  kAggregatePlacement,
  kLimitBarrier,
  kWindowBarrier,
  kSetOperationBarrier,
  kOtherBarrier,
  kUnsafeFilter,
  kUnsafeCompute,
  kVolatileExpression,
  kOrderSensitiveAggregate,
  kOverflowSensitiveAggregate,
  kFloatingPointAggregate,
  kProtectedSharedInput,
  kPreservedBuild,
  kGuardedJoin,
  kScalarBarrier,
  kUnsafeResidual,
  kDeclinedParent,
  kSingleInner,
  kVertexLimit,
  kWorkLimit,
  kMemoLimit,
  kNoPlan,
  kEqualCost,
  kInitialPlanCheaper,
  kCheaperPlanFound,
  kBetterMemoryFit,
  kEarlierFallback,
  kAncestorBarrier,
  kNotJoin,
  kDependentJoin,
  kUnresolvedColumns,
  kUnsupportedJoinShape,
  kCrossProduct,
  kComputedScalar,
  kMarkKey,
  kInvalidScan,
  kUnsupportedColumn,
  kUnprovedScalarCardinality,
  kUnsafeScalarAggregate,
  kUnsupportedKey,
  kAggregateInput,
  kNestedJoinInput,
  kUnsupportedInput,
};

constexpr std::string_view JoinSearchReasonName(JoinSearchReason reason) {
  using enum JoinSearchReason;
  switch (reason) {
    case kNone:
      return "none";
    case kOverlapScanDeferred:
      return "overlap_scan_deferred";
    case kUnnestingRefusal:
      return "unnesting_refusal";
    case kAggregatePlacement:
      return "aggregate_placement";
    case kLimitBarrier:
      return "limit_barrier";
    case kWindowBarrier:
      return "window_barrier";
    case kSetOperationBarrier:
      return "set_operation_barrier";
    case kOtherBarrier:
      return "other_barrier";
    case kUnsafeFilter:
      return "unsafe_filter";
    case kUnsafeCompute:
      return "unsafe_compute";
    case kVolatileExpression:
      return "volatile_expression";
    case kOrderSensitiveAggregate:
      return "order_sensitive_aggregate";
    case kOverflowSensitiveAggregate:
      return "overflow_sensitive_aggregate";
    case kFloatingPointAggregate:
      return "floating_point_aggregate";
    case kProtectedSharedInput:
      return "protected_shared_input";
    case kPreservedBuild:
      return "preserved_build";
    case kGuardedJoin:
      return "guarded_join";
    case kScalarBarrier:
      return "scalar_barrier";
    case kUnsafeResidual:
      return "unsafe_residual";
    case kDeclinedParent:
      return "declined_parent";
    case kSingleInner:
      return "single_inner";
    case kVertexLimit:
      return "vertex_limit";
    case kWorkLimit:
      return "work_limit";
    case kMemoLimit:
      return "memo_limit";
    case kNoPlan:
      return "no_plan";
    case kEqualCost:
      return "equal_cost";
    case kInitialPlanCheaper:
      return "initial_plan_cheaper";
    case kCheaperPlanFound:
      return "cheaper_plan_found";
    case kBetterMemoryFit:
      return "better_memory_fit";
    case kEarlierFallback:
      return "earlier_fallback";
    case kAncestorBarrier:
      return "ancestor_barrier";
    case kNotJoin:
      return "not_join";
    case kDependentJoin:
      return "dependent_join";
    case kUnresolvedColumns:
      return "unresolved_columns";
    case kUnsupportedJoinShape:
      return "unsupported_join_shape";
    case kCrossProduct:
      return "cross_product";
    case kComputedScalar:
      return "computed_scalar";
    case kMarkKey:
      return "mark_key";
    case kInvalidScan:
      return "invalid_scan";
    case kUnsupportedColumn:
      return "unsupported_column";
    case kUnprovedScalarCardinality:
      return "unproved_scalar_cardinality";
    case kUnsafeScalarAggregate:
      return "unsafe_scalar_aggregate";
    case kUnsupportedKey:
      return "unsupported_key";
    case kAggregateInput:
      return "aggregate_input";
    case kNestedJoinInput:
      return "nested_join_input";
    case kUnsupportedInput:
      return "unsupported_input";
  }
  std::unreachable();
}

}  // namespace antb1::plan
