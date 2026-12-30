#pragma once

#include <cstddef>
#include <optional>
#include <set>
#include <span>

#include "antb1/plan/logical_plan.h"

namespace antb1::plan {

class PlannerTrace;

class RowEstimates;

// A value that can be computed before matching a scalar aggregate's correlation keys.
bool CanPrecomputeScalarKey(const Expr& expr, const LogicalNodePtr& input);

// Every site must prove implicit and explicit DECIMAL conversions safe.
// Only Compute admits the additional integer times decimal literal proof.
// Regrouping also requires fixed-width intermediates in the new batches.
enum class JoinExpression { kCompute, kResidual, kPartial, kRegroupedCompute };
// Pass the Compute's input, the JoinNode evaluating a residual or the input to a partial.
enum class ReorderProof { kTotal, kVolatile, kUnsafe };
ReorderProof CheckJoinExpression(const ExprPtr& expr, const LogicalNodePtr& input,
                                 JoinExpression site, PlannerTrace* trace,
                                 RowEstimates* estimates = nullptr);

// The first operand that may fail on an unmatched row, using one range cache.
std::optional<std::size_t> FirstUnsafeUnmatchedOperand(std::span<const Expr* const> operands,
                                                       const LogicalNodePtr& input);

// Total integer calculations on enclosing bindings, with one range cache for the domain.
bool CanEvaluateScalarDomainArithmetic(const std::set<const Expr*>& operands,
                                       const LogicalNodePtr& source);

// Also accepts an existing projection's integer cast when the input range fits the target.
bool CanEvaluateUnboundProjection(const Expr& expr, const LogicalNodePtr& input);

// Whether a membership item's integer remainder fits a narrowing cast.
bool CanEvaluateBoundedRemainderCast(const Expr& expr, const LogicalNodePtr& input);

// Whether forming a group can raise a value error, even with a plain column argument.
bool CanFailOnGroup(const AggregateCall& call);

}  // namespace antb1::plan
