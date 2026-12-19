#pragma once

#include <string>

#include "antb1/plan/logical_plan.h"

namespace antb1::plan {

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
