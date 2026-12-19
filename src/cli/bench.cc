// `antb1 bench`: runs a query file several times and writes ClickBench's result JSON
// (docs/benchmarks.md).

#include <cstddef>
#include <cstdint>
#include <format>
#include <fstream>
#include <ios>
#include <iterator>
#include <optional>
#include <ostream>
#include <string>
#include <string_view>
#include <thread>
#include <utility>
#include <vector>

#include <arrow/status.h>
#include <arrow/util/config.h>

#include "antb1/cli/cli.h"
#include "antb1/common/narrow.h"
#include "antb1/common/version.h"
#include "antb1/engine/session.h"
#include "antb1/plan/join_search_details.h"

#include "cli_internal.h"
#include "trace.h"
#include <sys/utsname.h>

namespace antb1::cli {
namespace {

std::string_view Trim(std::string_view s) {
  const auto first = s.find_first_not_of(" \t\r\n");
  if (first == std::string_view::npos) {
    return {};
  }
  return s.substr(first, s.find_last_not_of(" \t\r\n") - first + 1);
}

// Plain fixed-point seconds (never an exponent), as ClickBench's tables expect.
std::string Seconds(double seconds) { return std::format("{:.6f}", seconds); }

template <class T, class Encode>
std::string JsonArray(const std::vector<T>& values, Encode encode) {
  std::string out = "[";
  for (std::size_t i = 0; i < values.size(); ++i) {
    if (i != 0) {
      out += ", ";
    }
    out += encode(values[i]);
  }
  out += ']';
  return out;
}

std::string PathJson(const std::vector<std::size_t>& path) {
  return JsonArray(path, [](std::size_t index) { return std::to_string(index); });
}

std::string EstimateJson(std::optional<int64_t> value) {
  return value ? std::to_string(*value) : "null";
}

std::string RegionJson(const plan::JoinRegionStats& region) {
  return std::format(
      R"({{"id": {}, "trial": {}, "path": {}, "outcome": {}, "stage": {}, "reason": {}, )"
      R"("has_deferred_order": {}, "retained": {}, "caused_fallback": {}, )"
      R"("inputs": {}, "joins": {}, "hyperedges": {}, "work": {}, "pairs": {}, "entries": {}, )"
      R"("initial_cost": {}, "best_cost": {}, "initial_peak_bytes": {}, "best_peak_bytes": {}, )"
      R"("search_ns": {}}})",
      region.id, region.trial, PathJson(region.path), JsonString(region.outcome),
      JsonString(region.stage), JsonString(plan::JoinSearchReasonName(region.reason)),
      region.has_deferred_order, region.retained, region.caused_fallback, region.inputs,
      region.joins, region.hyperedges, region.work, region.pairs, region.entries,
      EstimateJson(region.initial_cost), EstimateJson(region.best_cost),
      EstimateJson(region.initial_peak_bytes), EstimateJson(region.best_peak_bytes),
      region.search_ns);
}

std::string BarrierJson(const plan::JoinBarrierStats& barrier) {
  return std::format(
      R"({{"trial": {}, "path": {}, "reason": {}, "has_deferred_order": {}, "caused_fallback": {}}})",
      barrier.trial, PathJson(barrier.path), JsonString(plan::JoinSearchReasonName(barrier.reason)),
      barrier.has_deferred_order, barrier.caused_fallback);
}

std::string JoinSearchDetailsJson(const plan::JoinSearchDetails& details) {
  return std::format(R"({{"fallback_stage": {}, "fallback_reason": {}, "direct_reason": {}, )"
                     R"("provisional_ns": {}, "replan_ns": {}, )"
                     R"("trials": {}, "regions": {}, "barriers": {}}})",
                     JsonString(details.fallback_stage),
                     JsonString(plan::JoinSearchReasonName(details.fallback_reason)),
                     JsonString(plan::JoinSearchReasonName(details.direct_reason)),
                     details.provisional_ns, details.replan_ns, details.trials,
                     JsonArray(details.regions, RegionJson),
                     JsonArray(details.barriers, BarrierJson));
}

// Keep this independent of EXPLAIN. Per-operator profiling changes execution
// time and can expose expressions, while these counters contain no query data.
std::string PlanStatsJson(const engine::QueryResult& result, const plan::JoinSearchStats& stats,
                          const plan::JoinSearchDetails* details) {
  auto out = std::format(
      R"({{"parse_ns": {}, "bind_ns": {}, "search_ns": {}, "execute_ns": {}, )"
      R"("peak_memory": {}, "retried": {}, "legacy_fallback": {}, "unproved_order": {}, )"
      R"("pairs": {}, "work": {}, "entries": {}, )"
      R"("completed": {}, "changed": {}, "declined": {}, "no_plan": {}, )"
      R"("vertex_limit": {}, "work_limit": {}, "memo_limit": {})",
      result.timings.parse.count(), result.timings.bind.count(), stats.search_ns,
      result.timings.execute.count(), result.peak_memory, result.retried, stats.legacy_fallback,
      stats.unproved_order, stats.pairs, stats.work, stats.entries, stats.completed, stats.changed,
      stats.declined, stats.no_plan, stats.vertex_limit, stats.work_limit, stats.memo_limit);
  if (details != nullptr) {
    out += R"(, "join_search_details": )";
    out += JoinSearchDetailsJson(*details);
  }
  out += '}';
  return out;
}

// Both arrays use the same query and try indices. A failure on any try
// invalidates that query's entire row, including any earlier successes.
void AppendTries(std::string& out, const BenchReport& report, bool stats) {
  out += '[';
  for (std::size_t q = 0; q < report.queries.size(); ++q) {
    const auto& query = report.queries[q];
    if (q != 0) {
      out += ',';
    }
    out += stats ? "\n      [" : "\n    [";
    for (std::size_t t = 0; t < query.seconds.size(); ++t) {
      out += t == 0 ? "" : ", ";
      const auto& seconds = query.seconds[t];
      if (!seconds) {
        out += "null";
      } else if (stats) {
        out += query.plan_stats[t];
      } else {
        out += Seconds(*seconds);
      }
    }
    out += ']';
  }
  if (!report.queries.empty()) {
    out += stats ? "\n    " : "\n  ";
  }
  out += "],\n";
}

// Queries that fail because they are outside the subset; any other failure is reported by the
// exit code.
bool OutOfSubset(const arrow::Status& status) {
  const std::string_view kind = ErrorKind(status);
  return kind == "unsupported" || kind == "parse" || kind == "bind";
}

arrow::Status WriteReport(const std::string& path, const std::string& json, std::ostream& out) {
  if (path == "-") {
    out << json;
    out.flush();
    return arrow::Status::OK();
  }
  std::ofstream file(path, std::ios::binary | std::ios::trunc);
  file << json;
  file.close();
  if (!file) {
    return arrow::Status::IOError("cannot write '", path, "'");
  }
  return arrow::Status::OK();
}

}  // namespace

std::vector<std::string> ReadBenchQueries(std::string_view text) {
  std::vector<std::string> queries;
  while (!text.empty()) {
    const std::size_t end = text.find('\n');
    const std::string_view line = Trim(text.substr(0, end));
    if (!line.empty()) {
      queries.emplace_back(line);
    }
    text = end == std::string_view::npos ? std::string_view() : text.substr(end + 1);
  }
  return queries;
}

std::string DefaultMachine() {
  utsname host{};
  const unsigned cpus = std::thread::hardware_concurrency();
  if (::uname(&host) != 0) {
    return std::format("unknown, {} CPUs", cpus);
  }
  return std::format("{} {}, {} CPUs", static_cast<const char*>(host.sysname),
                     static_cast<const char*>(host.machine), cpus);
}

std::string ClickBenchJson(const BenchReport& report) {
  std::string out = "{\n";
  out += "  \"system\": \"antb1\",\n";
  out += std::format("  \"date\": {},\n", JsonString(report.date));
  out += std::format("  \"machine\": {},\n", JsonString(report.machine));
  out += "  \"cluster_size\": 1,\n";
  out += "  \"proprietary\": \"no\",\n";
  out += "  \"hardware\": \"cpu\",\n";
  out += "  \"tuned\": \"no\",\n";
  out += "  \"tags\": [\"C++\", \"column-oriented\", \"embedded\", \"stateless\"],\n";
  out += std::format("  \"load_time\": {},\n", Seconds(report.load_time));
  out += std::format("  \"data_size\": {},\n", report.data_size);
  out += "  \"concurrent_qps\": null,\n";
  out += "  \"concurrent_error_ratio\": null,\n";
  out += "  \"result\": ";
  AppendTries(out, report, false);
  std::string failures;
  for (std::size_t q = 0; q < report.queries.size(); ++q) {
    const BenchQuery& query = report.queries[q];
    if (!query.error.ok()) {
      failures += std::format(R"({}{{"query": {}, "kind": {}}})", failures.empty() ? "" : ", ", q,
                              JsonString(ErrorKind(query.error)));
    }
  }
  out += "  \"antb1\": {\n";
  out += std::format("    \"version\": {},\n", JsonString(Version()));
  out += std::format("    \"git_sha\": {},\n",
                     report.git_sha.empty() ? "null" : JsonString(report.git_sha));
  out += std::format("    \"compiler\": {},\n", JsonString(CompilerVersion()));
  out += std::format("    \"arrow\": {},\n", JsonString(ARROW_VERSION_STRING));
  out += std::format("    \"build_type\": {},\n", JsonString(BuildType()));
  out += std::format("    \"flavor\": {},\n", JsonString(BuildFlavor()));
  out += std::format("    \"cpu_baseline\": {},\n",
                     CpuBaseline().empty() ? "null" : JsonString(CpuBaseline()));
  out += std::format("    \"cache\": \"{}\",\n", report.cold ? "cold" : "lukewarm");
  out += std::format("    \"tries\": {},\n", report.tries);
  out += std::format("    \"batch_size\": {},\n", report.batch_size);
  out += std::format("    \"threads\": {},\n", report.threads);
  out += std::format("    \"memory_limit\": {},\n", report.memory_limit.has_value()
                                                        ? std::to_string(*report.memory_limit)
                                                        : std::string("null"));
  if (!report.join_order.empty()) {
    out += std::format("    \"join_order\": {},\n", JsonString(report.join_order));
    out += "    \"plan_stats\": ";
    AppendTries(out, report, true);
  }
  out += std::format("    \"failed\": [{}]\n", failures);
  out += "  }\n}\n";
  return out;
}

int RunBench(engine::Session& session, const BenchSettings& settings, BenchReport report,
             const CliHooks& hooks, std::ostream& out, std::ostream& err, TraceOutput& output) {
  std::ifstream file(settings.queries_file, std::ios::binary);
  if (!file) {
    err << std::format("antb1: io error: cannot read the query file '{}'\n", settings.queries_file);
    return kExitIo;
  }
  const std::string text{std::istreambuf_iterator<char>(file), std::istreambuf_iterator<char>()};
  const std::vector<std::string> queries = ReadBenchQueries(text);
  report.tries = settings.tries;
  report.cold = settings.drop_caches;
  std::optional<arrow::Status> first_failure;
  plan::JoinSearchDetails details;
  auto* trace = settings.join_search_details ? &details : nullptr;
  for (std::size_t q = 0; q < queries.size(); ++q) {
    BenchQuery result;
    if (settings.drop_caches) {
      if (const arrow::Status dropped = hooks.drop_caches(); !dropped.ok()) {
        err << "antb1: io error: cannot drop the page cache: " << dropped.message() << '\n';
        return kExitIo;
      }
    }
    plan::JoinSearchStats stats;
    for (int t = 0; t < settings.tries && result.error.ok(); ++t) {
      auto recorder = output.Recorder(q + 1, Narrow<uint64_t>(t + 1));
      const double start = hooks.seconds();
      auto answer = session.Execute(queries[q], report.join_order.empty() ? nullptr : &stats, trace,
                                    recorder.get());
      const double elapsed = hooks.seconds() - start;
      const auto& knobs = session.knob_report();
      if (!knobs.evaluations.empty()) {
        err << KnobDiagnostics(knobs, false, std::format("Q{} try {}: ", q, t + 1));
      }
      if (knobs.usage_error || knobs.strict_failure) {
        // An invalid experiment must not publish a partial benchmark report.
        err << std::format("Q{} try {}: {} error\n", q, t + 1,
                           knobs.usage_error ? "usage" : "execution");
        if (!output.Close()) {
          err << "antb1: io error: cannot write planner trace\n";
        }
        if (knobs.strict_failure && first_failure) {
          return ExitCodeFor(*first_failure);
        }
        return knobs.usage_error ? kExitUsage : kExitQueryError;
      }
      if (answer.ok()) {
        result.seconds.emplace_back(elapsed);
        if (!report.join_order.empty()) {
          result.plan_stats.push_back(PlanStatsJson(*answer, stats, trace));
        }
      } else {
        result.error = answer.status();
      }
    }
    std::string line = std::format("Q{}:", q);
    if (result.error.ok()) {
      for (const auto& s : result.seconds) {
        line += " " + Seconds(s.value_or(0));
      }
    } else {
      result.seconds.assign(static_cast<std::size_t>(settings.tries), std::nullopt);
      result.plan_stats.clear();
      line += std::format(" {} error", ErrorKind(result.error));
      if (!first_failure.has_value() && !OutOfSubset(result.error)) {
        first_failure = result.error;
      }
    }
    err << line << '\n';
    report.queries.push_back(std::move(result));
  }
  const bool traced = output.Close();
  if (!traced) {
    err << "antb1: io error: cannot write planner trace\n";
  }
  if (const arrow::Status written = WriteReport(settings.out, ClickBenchJson(report), out);
      !written.ok()) {
    err << "antb1: io error: " << written.message() << '\n';
    return kExitIo;
  }
  std::size_t answered = 0;
  for (const BenchQuery& q : report.queries) {
    answered += q.error.ok() ? 1U : 0U;
  }
  err << std::format("bench: {} queries, {} answered, {} failed; {} ({})\n", queries.size(),
                     answered, queries.size() - answered,
                     settings.out == "-" ? "JSON on stdout" : "wrote " + settings.out,
                     report.cold ? "cold: page cache dropped before each query" : "lukewarm");
  if (first_failure.has_value()) {
    return ExitCodeFor(*first_failure);
  }
  return traced ? kExitOk : kExitIo;
}

}  // namespace antb1::cli
