#pragma once

#include <cstdint>
#include <string>
#include <string_view>

#include <arrow/array.h>
#include <arrow/result.h>

#include "antb1/engine/session.h"
#include "antb1/plan/types.h"

namespace antb1::engine {

enum class OutputFormat { kTable, kCsv, kJson };

// Canonical text of one value: integers exactly, DECIMAL(p, s) with s fraction digits as DuckDB
// prints it (17.00, .500), doubles as the shortest round-trip form, dates as YYYY-MM-DD, VARCHAR
// as raw bytes, NULL as "NULL". Shared with the test oracle
// comparator.
std::string FormatValue(const arrow::Array& column, int64_t row, plan::LogicalType type);

// Renders a whole result: kTable (aligned, for humans), kCsv (RFC 4180, header row), kJson (array
// of objects; numbers as JSON numbers except HUGEINT and DECIMAL, which are strings to keep
// exactness).
arrow::Result<std::string> FormatResult(const QueryResult& result, OutputFormat format);

enum class ProfileFormat { kText, kJson };

// All EXPLAIN modes produce a self-contained document. FormatPlan renders its tree or dumps
// the document directly, with one trailing newline in either format.
Json PhysicalPlanJson(std::string_view output, const exec::ProfileNode& root);
Json ProfileJson(const QueryProfile& profile);
std::string FormatPlan(const Json& document, ProfileFormat format = ProfileFormat::kText);

// Renders a query profile (`antb1 explain --analyze`, docs/adr/0015-query-profiles.md). kText: the
// "Output:" line, a "Total:" line (wall time, CPU time, rows, peak memory, threads), then one
// line per physical operator, root first, linked as EXPLAIN links a logical plan (`├─` / `└─`,
// with `│ ` under an earlier input). Each line gives the name, the logical node's EXPLAIN text
// and, in brackets, rows, wall time, CPU time, runs (per part) and metrics. A HashBuild appears
// under its HashJoin, before the probe when the join builds on the left and after it when the
// join builds on the right. Only the first consumer in that order displays a shared producer.
// When sharing is dropped at runtime, the original plan replaces that shared plan wherever it sits,
// with the attempt's `shared` and `shared_fallbacks` metrics on the replacement. kJson: the same
// operators in the same order as one object, times in nanoseconds, memory in bytes. Wall self
// time excludes inputs timed on the same thread. CPU time adds the operator's own CPU across
// threads to the CPU of its displayed inputs. Total CPU is the root's inclusive CPU. Missing
// CPU measurements appear as null in JSON and n/a in text.
std::string FormatProfile(const QueryProfile& profile, ProfileFormat format);

// Renders a physical plan nobody ran (`antb1 explain --physical`, Session::ExplainPhysical): the
// "Output:" line, then one line per physical operator exactly as FormatProfile's kText writes it
// but without the brackets. What is in them -- rows, times, metrics -- is what a run measures, and
// the decisions the planner made are in the lines themselves: part pipelines, hoisted builds,
// pushed predicates (ADR 0020) and ADR 0029's key filter candidates.
std::string FormatPhysicalPlan(std::string_view output, const exec::ProfileNode& root);

// The body of a JSON string (without the quotes): quotes, backslashes and control characters
// escaped, and every byte of an ill-formed UTF-8 sequence written as the text \xHH, so the result
// is always valid UTF-8. Also used by the CLI's error object and bench report.
std::string JsonEscape(std::string_view s);

}  // namespace antb1::engine
