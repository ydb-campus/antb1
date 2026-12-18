#pragma once

#include <arrow/result.h>

#include "antb1/plan/catalog.h"
#include "antb1/plan/logical_plan.h"
#include "antb1/plan/plan_options.h"
#include "antb1/sql/ast.h"

namespace antb1::plan {

// Resolves names and types against the catalog and builds the logical plan (its shape is in
// logical_plan.h) with every WHERE literal folded exactly into the type of its column
// (docs/sql-subset.md). One Scan of every field per FROM item, named by rule 1 of ADR 0022 (its
// alias, else a table's name as written, else a path's file name), joined as inner joins in the
// order the footer statistics choose; each item's own conjuncts filter its own branch, a
// cross-relation equality of one key type is a join key and anything else over two relations is a
// join's residual. The binder refers to columns by their ids, and plan::ResolvePositions sets every
// position at the end (ADR 0022). With the default cost search this can be a provisional order.
// Use BindAndOptimize for a complete statement including any required rebind. Errors carry
// a SqlErrorDetail with the span of the offending AST node: kBind for SQL that is wrong for the
// tables (unknown or ambiguous column, a qualifier no FROM item is named by, `*` over two items of
// one name sharing a column name, a `t.*` that names no FROM item of its own block or two of them,
// aggregates mixed with columns, SUM/AVG of a non-number, a literal of the wrong type),
// kUnsupported for a column of an unsupported type, FROM 'path' without a path opener, more than
// 256 relations, a `t.*` over a STRUCT column, an ORDER BY position over an EXISTS block's star,
// and an ORDER BY name only the select list makes unambiguous.
arrow::Result<LogicalPlan> Bind(const sql::SelectStatement& stmt, const Catalog& catalog,
                                const BindOptions& options = {});

// Plan a complete statement, including window refusals and optimization.
// Only this entry point has the original AST for a single legacy replan
// when post-unnesting search cannot finish or validate the initial order.
arrow::Result<LogicalPlan> BindAndOptimize(const sql::SelectStatement& stmt, const Catalog& catalog,
                                           const BindOptions& options = {},
                                           LogicalPlan* memory_fallback = nullptr);

// Refuse deferred window forms in the original AST, including unused CTE bodies, after Bind
// and before Optimize. W2 whole-partition aggregates, W3 RANK and W4 ROWS prefixes execute;
// no option enables deferred forms.
arrow::Status RefuseWindowExecution(const sql::SelectStatement& statement,
                                    PlannerTrace* trace = nullptr);

}  // namespace antb1::plan
