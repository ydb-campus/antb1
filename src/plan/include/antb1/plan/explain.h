#pragma once

#include <string>

#include "antb1/common/json.h"
#include "antb1/plan/logical_plan.h"

namespace antb1::plan {

// Intermediate trees must not run a fresh sharing and aggregate placement
// analysis. Its statistics reads would appear in the live pass's evidence.
enum class ExplainNotes { kInclude, kOmit };

// Owns the output line and a tree of nodes with name, detail, optional notes and ordered inputs.
// Each notes array holds plain strings in display order. The text renderer adds brackets.
// The plan field is null for a missing root. Requested addresses identify each occurrence or
// read "unavailable" when the occurrence has no selector.
Json ExplainJson(const LogicalPlan& plan, bool addresses = false,
                 ExplainNotes notes = ExplainNotes::kInclude);

// Render a document produced by ExplainJson, including the final newline.
std::string LogicalPlanText(const Json& document);

// Deterministic text rendering of a logical plan (`antb1 explain` and the EXPLAIN tests): an
// "Output:" line with the result columns, then one line per node, root first. Each input is the
// next line, linked by `├─` (or `└─` for the last input); the gutter under an earlier input is
// `│ ` and under the last input two spaces, so every input lines up under its parent, e.g.
//
//   Output: count_star():BIGINT sum(x):HUGEINT
//   Aggregate COUNT(*), SUM(x)
//   └─Filter x > 0 AND d >= DATE '2013-07-01'
//     └─Scan table=t source=parquet(files=1, rows=10) columns=[x, d]
//
// Column names that are not plain identifiers are double-quoted; strings and names show bytes
// outside printable ASCII as \xHH.
// Enable addresses to append a private, occurrence-specific selector when one is available.
std::string Explain(const LogicalPlan& plan, bool addresses = false);

// The line of one node (without its inputs), as Explain shows it.
std::string ExplainNode(const LogicalNode& node);
// The "Output:" line of a plan (without its newline), as Explain shows it.
std::string ExplainOutput(const LogicalPlan& plan);

}  // namespace antb1::plan
