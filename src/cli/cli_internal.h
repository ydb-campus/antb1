#pragma once

#include <cstdint>
#include <iosfwd>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include <arrow/status.h>

#include "antb1/cli/cli.h"
#include "antb1/engine/session.h"

// Private to the cli module: shared command and workspace helpers.

namespace antb1::cli {

class TraceOutput;
double MonotonicSeconds();
namespace tui {
struct Column;
}

// One path from CLI and interactive registration to the session catalog.
arrow::Result<std::string> RegisterTable(engine::Session& session, const std::string& spec);
std::vector<tui::Column> DescribeTable(const engine::Session& session, const std::string& name);

// The error kind of a failed status: parse, unsupported, bind, io, execution, memory or internal
// (the kinds of the error report and of `bench`).
std::string_view ErrorKind(const arrow::Status& status);

// A JSON string literal, escaped like `--format json` values (engine::JsonEscape): always valid
// UTF-8, whatever the bytes of an identifier, a path or a --machine name.
std::string JsonString(std::string_view s);

// Only public knob names and outcomes, never selectors or values. One line per evaluation
// (prefix identifies a bench try), or a JSON member to include in a single stderr object.
std::string KnobDiagnostics(const engine::KnobReport& report, bool json,
                            std::string_view prefix = {});

// ---- antb1 bench: ClickBench-format runs (docs/benchmarks.md) ----

struct BenchSettings {
  std::string queries_file;
  int tries = 3;
  bool drop_caches = false;  // before the first try of every query (else the run is lukewarm)
  bool plan_stats = false;
  bool join_search_details = false;
  std::string machine;  // empty: this host (DefaultMachine())
  std::string git_sha;  // empty: unknown (null in the JSON)
  std::string out;      // the JSON file, or "-" for stdout
};

struct BenchQuery {
  std::vector<std::optional<double>> seconds;  // one per try; all std::nullopt when it failed
  arrow::Status error;                         // why it failed (OK when it ran)
  std::vector<std::string> plan_stats;  // with --plan-stats, redacted JSON per successful try
};

struct BenchReport {
  std::string date;
  std::string machine;
  std::string git_sha;
  std::string join_order;  // set only with --plan-stats
  bool cold = false;       // page cache dropped before every query's first try
  int tries = 0;
  int64_t batch_size = 0;
  int threads = 0;
  std::optional<int64_t> memory_limit;  // std::nullopt: none
  double load_time = 0;
  int64_t data_size = 0;
  std::vector<BenchQuery> queries;
};

// The queries of a ClickBench query file: one per line; empty and blank lines are skipped.
std::vector<std::string> ReadBenchQueries(std::string_view text);

// "<OS> <architecture>, <n> CPUs" of this host.
std::string DefaultMachine();

// ClickBench's result JSON: system, date, machine, cluster_size, proprietary, hardware, tuned,
// tags, load_time, data_size, concurrent_qps, concurrent_error_ratio, result (one array of tries
// per query, null for every try of a query that failed) and an "antb1" object with the build, the
// cache state and the failures.
std::string ClickBenchJson(const BenchReport& report);

// Runs `antb1 bench` on a session whose tables are registered (load_time and data_size already in
// `report`): every query `tries` times, timing Session::Execute. Progress lines go to `err` (query
// numbers, timings, knob outcomes and error kinds only: never query text or results). Returns 0
// when every query ran or failed as out of the subset (parse, bind or unsupported), else the exit
// code of the first other failure. Knob usage and strict failures abort without writing a report.
int RunBench(engine::Session& session, const BenchSettings& settings, BenchReport report,
             const CliHooks& hooks, std::ostream& out, std::ostream& err, TraceOutput& output);

}  // namespace antb1::cli
