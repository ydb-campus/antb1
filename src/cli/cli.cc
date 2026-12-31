#include "antb1/cli/cli.h"

#include <algorithm>
#include <array>
#include <cerrno>
#include <chrono>
#include <cmath>
#include <csignal>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <format>
#include <fstream>
#include <istream>
#include <iterator>
#include <memory>
#include <optional>
#include <ostream>
#include <span>
#include <sstream>
#include <string>
#include <string_view>
#include <system_error>
#include <thread>
#include <utility>
#include <vector>

#include <CLI/CLI.hpp>
#include <arrow/api.h>
#include <arrow/config.h>
#include <arrow/util/compression.h>
#include <arrow/util/config.h>

#include "antb1/common/knobs.h"
#include "antb1/common/narrow.h"
#include "antb1/common/source_span.h"
#include "antb1/common/version.h"
#include "antb1/engine/format.h"
#include "antb1/engine/session.h"
#include "antb1/plan/plan_options.h"
#include "antb1/plan/sql_status.h"
#include "antb1/plan/types.h"

#include "allocator.h"
#include "cli_internal.h"
#include "memory_size.h"
#include "trace.h"
#include "workspace.h"
#include <spawn.h>
#include <sys/types.h>
#include <sys/wait.h>

namespace antb1::cli {

namespace {

// What `antb1 version --verbose` prints after the version line, one "<key>: <value>" line each:
// commit, build type, compiler, flavor, CPU baseline, target, Arrow's build (GetBuildInfo) and SIMD
// levels, the availability of the five Parquet codecs, the memory pool and the mimalloc purge delay
// in effect (docs/adr/0033).
std::string VersionDetails() {
#if defined(__linux__) && defined(__x86_64__)
  constexpr std::string_view kTarget = "linux-x86_64";
#elif defined(__linux__) && defined(__aarch64__)
  constexpr std::string_view kTarget = "linux-aarch64";
#elif defined(__APPLE__) && defined(__aarch64__)
  constexpr std::string_view kTarget = "darwin-arm64";
#else
  constexpr std::string_view kTarget = "unknown";
#endif
  const arrow::BuildInfo& arrow_build = arrow::GetBuildInfo();
  const arrow::RuntimeInfo runtime = arrow::GetRuntimeInfo();
  std::string codecs;
  for (const auto& [name, codec] :
       {std::pair{"snappy", arrow::Compression::SNAPPY},
        std::pair{"gzip", arrow::Compression::GZIP},
        std::pair{"brotli", arrow::Compression::BROTLI},
        std::pair{"zstd", arrow::Compression::ZSTD}, std::pair{"lz4", arrow::Compression::LZ4}}) {
    codecs += std::format("{}{} {}", codecs.empty() ? "" : ", ", name,
                          arrow::util::Codec::IsAvailable(codec) ? "yes" : "no");
  }
  const char* purge_delay = PurgeDelaySetting();  // the restart sets -1 (allocator.h)
  std::string out;
  out += std::format("commit: {}\n", GitSha().empty() ? "unknown" : GitSha());
  out += std::format("build type: {}\n", BuildType());
  out += std::format("compiler: {}\n", CompilerVersion());
  out += std::format("flavor: {}\n", BuildFlavor());
  out +=
      std::format("cpu baseline: {}\n", CpuBaseline().empty() ? "compiler default" : CpuBaseline());
  out += std::format("target: {}\n", kTarget);
  out += std::format(
      "arrow: {} (headers {}, {}, git {}, {} {})\n", arrow_build.version_string,
      ARROW_VERSION_STRING,
      arrow_build.package_kind.empty() ? "no package kind" : arrow_build.package_kind,
      arrow_build.git_id.substr(0, 12), arrow_build.compiler_id, arrow_build.compiler_version);
  out += std::format("arrow simd: {} in use, {} detected\n", runtime.simd_level,
                     runtime.detected_simd_level);
  out += std::format("codecs: {}\n", codecs);
  out += std::format("memory pool: {}\n", arrow::default_memory_pool()->backend_name());
  out +=
      std::format("mimalloc purge delay: {}\n", purge_delay == nullptr ? "default" : purge_delay);
  return out;
}

}  // namespace

double MonotonicSeconds() {
  return std::chrono::duration<double>(std::chrono::steady_clock::now().time_since_epoch()).count();
}

std::string_view ErrorKind(const arrow::Status& status) {
  if (auto detail = plan::GetSqlError(status)) {
    switch (detail->kind()) {
      case plan::SqlErrorDetail::Kind::kParse:
        return "parse";
      case plan::SqlErrorDetail::Kind::kUnsupported:
        return "unsupported";
      case plan::SqlErrorDetail::Kind::kBind:
        return "bind";
    }
  }
  if (status.IsIOError()) {
    return "io";
  }
  if (status.IsExecutionError() || status.IsInvalid()) {
    return "execution";
  }
  if (status.IsOutOfMemory()) {
    return "memory";
  }
  return "internal";
}

std::string JsonString(std::string_view s) { return "\"" + engine::JsonEscape(s) + "\""; }

std::string KnobDiagnostics(const engine::KnobReport& report, bool json, std::string_view prefix) {
  std::string out;
  for (const auto& evaluation : report.evaluations) {
    const auto name = KnobName(evaluation.id);
    const std::string_view scope = evaluation.local ? "local" : "global";
    const auto outcome = engine::KnobOutcomeName(evaluation.outcome);
    const std::string_view disposition = evaluation.retained ? "retained" : "discarded";
    const bool warning = evaluation.retained &&
                         evaluation.outcome != engine::KnobOutcome::kApplied &&
                         !report.strict_failure && !report.usage_error;
    if (json) {
      out += out.empty() ? R"("knobs":[)" : ",";
      out += std::format(R"({{"setting":{},"knob":{},"scope":{},"outcome":{},"disposition":{},)"
                         R"("site":{},"attempt":{},"trial":{},"run":{},"warning":{}}})",
                         evaluation.setting + 1, JsonString(name), JsonString(scope),
                         JsonString(outcome), JsonString(disposition), JsonString(evaluation.site),
                         evaluation.attempt, evaluation.trial, evaluation.run, warning);
    } else {
      out += std::format(
          "antb1: {}{}setting={} knob={} scope={} outcome={} disposition={} "
          "site={} attempt={} trial={} run={}\n",
          prefix, warning ? "warning: " : "", evaluation.setting + 1, name, scope, outcome,
          disposition, evaluation.site, evaluation.attempt, evaluation.trial, evaluation.run);
    }
  }
  if (json && !out.empty()) {
    out += ']';
  }
  return out;
}

namespace {

struct Inputs {
  std::vector<std::string> tables;        // NAME=PATH[,PATH...]
  std::vector<std::string> column_types;  // COLUMN=DATE
  std::string command;                    // -c
  std::string file;                       // -f
  std::string format;                     // --format defaults to table (query) or text (explain).
  int64_t batch_size = engine::SessionOptions{}.batch_size;
  // --memory-limit (query and bench); std::nullopt for commands that run no query.
  std::optional<std::string> memory_limit;
  double build_side_ratio = static_cast<double>(plan::kBuildSideRatio) /
                            100.0;  // --build-side-ratio (query, explain and bench)
  std::string join_order = "cost";  // --join-order (query, explain and bench)
  std::vector<std::string> knobs;
  BenchSettings bench;
  TraceSettings trace;
  int threads = 1;  // --threads (query and bench)
  bool clickbench = false;
  bool interactive = false;
  bool timing = false;
  bool analyze = false;    // explain --analyze
  bool physical = false;   // explain --physical
  bool addresses = false;  // explain --addresses
  bool knobs_strict = false;
  bool verbose = false;  // version --verbose
};

// The default of --threads: the machine's hardware threads, as DuckDB's `threads` setting.
int DefaultThreads() {
  const auto hardware = static_cast<int64_t>(std::thread::hardware_concurrency());
  return Narrow<int>(std::clamp<int64_t>(hardware, 1, engine::Session::kMaxThreads));
}

// --memory-limit, 80% of physical memory by default, as DuckDB's `memory_limit`.
void AddMemoryLimitOption(CLI::App* cmd, Inputs& in) {
  auto* option = cmd->add_option(
      "--memory-limit", in.memory_limit,
      "Memory a query may use, e.g. 4GB, 512MiB or 50% (default: 80% of physical memory); a "
      "query that needs more fails with a memory error");
  if (PhysicalMemory().has_value()) {  // else no limit by default
    option->default_val("80%");
  }
  option->type_name("SIZE")->check([](const std::string& value) -> std::string {
    return ParseMemorySize(value, PhysicalMemory()).has_value()
               ? std::string()
               : "expects a size such as 4GB, 512MiB or 50%, got '" + value + "'";
  });
}

// --build-side-ratio (ADR 0026): how decisively a join's build side must be the larger one before
// the join builds on the side that probes it instead. 1 is ADR 0022's rule, the smaller side
// always.
void AddBuildSideRatioOption(CLI::App* cmd, Inputs& in) {
  cmd->add_option("--build-side-ratio", in.build_side_ratio,
                  "How many times larger a join's build side must be than the side probing it "
                  "before the join builds on the probe side instead (default: 1; 1 always builds "
                  "on the smaller side). Changes the plan, never the answer")
      ->default_val(in.build_side_ratio)
      ->check(CLI::Range(1.0, 1'000'000.0));
}

// The same modes are available in the differential runner (ADR 0044).
void AddJoinOrderOption(CLI::App* cmd, Inputs& in) {
  cmd->add_option("--join-order", in.join_order,
                  "cost and dphyp search after unnesting with a dpccp fallback. "
                  "dpccp searches during binding. greedy chooses one join at a time")
      ->default_val("cost")
      ->check(CLI::IsMember(plan::kJoinOrderNames));
}

void AddKnobOptions(CLI::App* cmd, Inputs& in) {
  std::string help =
      "Set metadata_count (global or aggregate), probe_row_filter (global or join) "
      "or shared_subplans (global only) to auto or off (repeatable)";
  if (cmd->get_name() == "explain") {
    help += ". probe_row_filter and shared_subplans require --analyze";
  }
  // One raw setting per flag. Pass missing values to the same parser as malformed settings,
  // so CLI11 neither consumes the next flag nor bypasses the JSON usage error.
  cmd->add_option_function<std::string>(
         "--set", [&in](const std::string& value) { in.knobs.push_back(value); }, std::move(help))
      ->expected(0, 1)
      ->trigger_on_parse()
      ->type_name("NAME[@SELECTOR]=VALUE");
  cmd->add_flag("--knobs-strict", in.knobs_strict, "Fail if a requested setting was not applied");
}

// Reject execution settings before opening tables or creating trace files for a dry run.
arrow::Status ValidateExplainKnobs(const Inputs& in) {
  const auto settings = ParseKnobs(in.knobs);
  if (!settings) {
    return arrow::Status::Invalid("--set: ", settings.error());
  }
  if (settings->empty()) {
    return arrow::Status::Invalid("--knobs-strict requires --set or explain --analyze");
  }
  if (std::ranges::any_of(*settings, [](const KnobSetting& setting) {
        return KnobInfo(setting.id).phase != KnobPhase::kPlanner;
      })) {
    return arrow::Status::Invalid("execution settings require explain --analyze");
  }
  return arrow::Status::OK();
}

void AddTraceOptions(CLI::App* cmd, Inputs& in, bool workload = false) {
  auto& config = in.trace;
  auto* level = cmd->add_option("--trace", config.level,
                                "Trace planner decisions to stderr or a new JSONL file");
  if (workload) {
    level->check(CLI::IsMember({"summary", "decisions"}));
  } else {
    level->check(CLI::IsMember({"summary", "decisions", "search"}));
  }
  auto* file = cmd->add_option("--trace-out", config.path, "Create a new private JSONL trace file")
                   ->needs(level)
                   ->check([](const std::string& path) -> std::string {
                     return path.empty() ? "trace path must not be empty" : "";
                   })
                   ->check(CLI::NonexistentPath);
  cmd->add_option("--trace-rule", config.options.rule, "Include detail for this rule")
      ->needs(level);
  cmd->add_option("--trace-attempt", config.options.attempt_id,
                  "Include detail for this logical attempt (from 1)")
      ->check(CLI::PositiveNumber)
      ->needs(level);
  cmd->add_option("--trace-trial", config.options.trial_id,
                  "Include detail for this sharing trial (from 1)")
      ->check(CLI::PositiveNumber)
      ->needs(level);
  cmd->add_option("--trace-region", config.options.region_id,
                  "Include detail for this region (from 1)")
      ->check(CLI::PositiveNumber)
      ->needs(level);
  cmd->add_option("--trace-limit", config.options.max_events,
                  "Event limit per try, excluding finish (default 100000)")
      ->check(CLI::PositiveNumber)
      ->needs(level);
  if (workload) {
    level->needs(file);
    cmd->add_option("--trace-try", config.attempt, "Select a repetition (from 1)")
        ->check(CLI::PositiveNumber)
        ->needs(level);
    cmd->add_option("--trace-query", config.query, "Select one query by ordinal (from 1)")
        ->check(CLI::PositiveNumber)
        ->needs(level);
  } else {
    cmd->add_option("--trace-plans", config.plans, "Record logical plan snapshots")
        ->needs(level)
        ->check(CLI::IsMember({"none", "changed", "all"}));
    cmd->add_flag("--trace-full", config.options.full,
                  "Include private EXPLAIN labels and stable IDs in plan snapshots")
        ->needs(level);
  }
}

void AddThreadsOption(CLI::App* cmd, Inputs& in) {
  cmd->add_option("--threads", in.threads,
                  "Threads that run the row groups of a query (default: the hardware threads)")
      ->default_val(DefaultThreads())
      ->check(CLI::Range(1, engine::Session::kMaxThreads));
}

void AddBatchSizeOption(CLI::App* cmd, Inputs& in) {
  cmd->add_option("--batch-size", in.batch_size, "Maximum rows per execution batch")
      ->default_val(in.batch_size)
      ->check(CLI::Range(int64_t{1}, engine::Session::kMaxBatchSize));
}

void AddSessionOptions(CLI::App* cmd, Inputs& in) {
  AddThreadsOption(cmd, in);
  AddBatchSizeOption(cmd, in);
  AddMemoryLimitOption(cmd, in);
  AddBuildSideRatioOption(cmd, in);
  AddJoinOrderOption(cmd, in);
  AddKnobOptions(cmd, in);
}

// The real implementations of the hooks that `hooks` leaves empty.
CliHooks WithDefaults(CliHooks hooks) {
  if (!hooks.seconds) {
    hooks.seconds = MonotonicSeconds;
  }
  if (!hooks.today) {
    hooks.today = [] {
      const auto today = std::chrono::floor<std::chrono::days>(std::chrono::system_clock::now());
      return std::format("{:%F}", std::chrono::year_month_day(today));
    };
  }
  if (!hooks.drop_caches) {
    hooks.drop_caches = [] {
      return RunCommand({"sudo", "-n", "sh", "-c", "sync && echo 3 > /proc/sys/vm/drop_caches"});
    };
  }
  return hooks;
}

// kind_override replaces the status-derived kind (used for command-line errors: "usage").
void ReportError(const arrow::Status& status, std::string_view sql, bool json, std::ostream& err,
                 std::string_view kind_override = {}, const engine::KnobReport* report = nullptr) {
  const auto detail = plan::GetSqlError(status);
  const std::string& message = status.message();
  const std::string_view kind = kind_override.empty() ? ErrorKind(status) : kind_override;
  if (json) {
    std::string obj =
        std::format(R"({{"error":{{"kind":"{}","message":{})", kind, JsonString(message));
    if (detail) {
      const auto lc = ToLineColumn(sql, detail->span());
      obj += std::format(R"(,"offset":{},"length":{},"line":{},"column":{})", detail->span().offset,
                         detail->span().length, lc.line, lc.column);
    }
    err << obj << '}';
    if (report != nullptr && !report->evaluations.empty()) {
      err << ',' << KnobDiagnostics(*report, true);
    }
    err << "}\n";
    return;
  }
  err << "antb1: " << kind << " error: " << message << '\n';
  if (detail) {
    const auto lc = ToLineColumn(sql, detail->span());
    std::size_t line_start = detail->span().offset;
    while (line_start > 0 && sql[line_start - 1] != '\n') {
      --line_start;
    }
    std::size_t line_end = sql.find('\n', line_start);
    if (line_end == std::string_view::npos) {
      line_end = sql.size();
    }
    err << std::format("  at line {}, column {}\n", lc.line, lc.column);
    err << "  " << sql.substr(line_start, line_end - line_start) << '\n';
    err << "  " << std::string(lc.column - 1, ' ')
        << std::string(std::max<std::size_t>(detail->span().length, 1), '^') << '\n';
  }
  if (report != nullptr && !report->evaluations.empty()) {
    err << KnobDiagnostics(*report, false);
  }
}

void ReportSuccess(const engine::KnobReport& report, const Inputs& in, std::ostream& err,
                   std::optional<double> elapsed = {}) {
  if (!report.evaluations.empty()) {
    if (in.format == "json") {
      err << '{' << KnobDiagnostics(report, true);
      if (elapsed) {
        err << std::format(R"(,"timing_seconds":{:.6f})", *elapsed);
      }
      err << "}\n";
      return;
    }
    err << KnobDiagnostics(report, false);
  }
  if (elapsed) {
    err << std::format("{:.6f}\n", *elapsed);  // plain fixed-point (ClickBench)
  }
}

arrow::Result<std::string> ReadSqlFile(const std::string& path) {
  std::ifstream file(path, std::ios::binary);
  if (!file) {
    return arrow::Status::IOError("cannot read SQL file '", path, "'");
  }
  return std::string(std::istreambuf_iterator<char>(file), {});
}

enum class SqlSource { kNone, kCommand, kFile, kConflict };

// An explicitly empty option still counts as a supplied source.
SqlSource Source(const CLI::App& command) {
  const bool file = command.count("--file") != 0;
  if (command.count("--command") != 0) {
    return file ? SqlSource::kConflict : SqlSource::kCommand;
  }
  return file ? SqlSource::kFile : SqlSource::kNone;
}

bool HasSingleSqlSource(const Inputs& in, SqlSource source) {
  return source != SqlSource::kConflict && (!in.command.empty() || !in.file.empty());
}

arrow::Result<std::string> ReadSql(const Inputs& in, SqlSource source, std::istream& stdin_stream) {
  if (!HasSingleSqlSource(in, source)) {
    return arrow::Status::Invalid("pass exactly one of -c SQL, -c - (stdin) or -f FILE");
  }
  if (in.command == "-") {
    return std::string(std::istreambuf_iterator<char>(stdin_stream), {});
  }
  if (!in.command.empty()) {
    return in.command;
  }
  return ReadSqlFile(in.file);
}

arrow::Result<engine::SessionOptions> SessionSettings(const Inputs& in) {
  engine::SessionOptions options;
  options.threads = in.threads;
  options.batch_size = in.batch_size;
  if (in.memory_limit.has_value()) {
    options.memory_limit = ParseMemorySize(*in.memory_limit, PhysicalMemory());
  }
  // In hundredths, rounded: the join order is integer arithmetic, so that a plan depends on the
  // metadata alone and is the same on every host (ADR 0022).
  options.build_side_ratio = static_cast<int64_t>(std::llround(in.build_side_ratio * 100.0));
  options.join_order = plan::ParseJoinOrder(in.join_order);
  options.knobs = in.knobs;
  options.knobs_strict = in.knobs_strict;
  if (in.clickbench) {
    options.default_overrides.emplace_back("EventDate", plan::LogicalType::kDate);
  }
  for (const auto& spec : in.column_types) {
    const auto eq = spec.find('=');
    if (eq == std::string::npos || eq == 0 || spec.substr(eq + 1) != "DATE") {
      return arrow::Status::Invalid("--column-type expects COLUMN=DATE, got '", spec, "'");
    }
    options.default_overrides.emplace_back(spec.substr(0, eq), plan::LogicalType::kDate);
  }
  return options;
}

arrow::Result<std::size_t> TableSeparator(const std::string& spec) {
  const auto eq = spec.find('=');
  if (eq == std::string::npos || eq == 0 || eq + 1 == spec.size()) {
    return arrow::Status::Invalid("--table expects NAME=PATH[,PATH...], got '", spec, "'");
  }
  if (spec.find_first_not_of(',', eq + 1) == std::string::npos) {
    return arrow::Status::Invalid("a Parquet table needs at least one file");
  }
  return eq;
}

// Reject bad arguments before switching terminal modes. Opening files and creating
// the worker pool must wait until the terminal interrupt handler is installed.
arrow::Result<engine::SessionOptions> WorkspaceSettings(const Inputs& in) {
  for (const auto& spec : in.tables) {
    ARROW_RETURN_NOT_OK(TableSeparator(spec).status());
  }
  if (const auto knobs = ParseKnobs(in.knobs); !knobs) {
    return arrow::Status::Invalid("--set: ", knobs.error());
  }
  return SessionSettings(in);
}

arrow::Result<std::unique_ptr<engine::Session>> MakeSession(const Inputs& in) {
  ARROW_ASSIGN_OR_RAISE(auto options, SessionSettings(in));
  ARROW_ASSIGN_OR_RAISE(auto session, engine::Session::Make(std::move(options)));
  for (const auto& spec : in.tables) {
    ARROW_RETURN_NOT_OK(RegisterTable(*session, spec).status());
  }
  return session;
}

void AddTableOptions(CLI::App* cmd, Inputs& in) {
  cmd->add_option("--table", in.tables, "Register NAME=PATH[,PATH|GLOB...] (Parquet)")
      ->type_name("SPEC");
  cmd->add_option("--column-type", in.column_types, "Read COLUMN as another type (COLUMN=DATE)")
      ->type_name("SPEC");
  cmd->add_flag("--clickbench", in.clickbench, "ClickBench conventions (EventDate is a DATE)");
}

void AddSqlOptions(CLI::App* cmd, Inputs& in) {
  cmd->add_option("-c,--command", in.command, "SQL text, or - to read it from stdin");
  cmd->add_option("-f,--file", in.file, "File with the SQL text (use it for SQL with quotes)");
  cmd->add_flag("-i,--interactive", in.interactive,
                "Load -c or -f into the editor without running SQL (stdin is reserved for keys)");
}

int Fail(const arrow::Status& status, std::string_view sql, const Inputs& in, std::ostream& err,
         const engine::KnobReport* report = nullptr) {
  const bool usage = report != nullptr && report->usage_error;
  ReportError(status, sql, in.format == "json", err, usage ? "usage" : "", report);
  return usage ? kExitUsage : ExitCodeFor(status);
}

// `antb1 bench` once the tables are registered (in load_time seconds).
int Bench(engine::Session& session, const Inputs& in, TraceOutput& output, double load_time,
          const CliHooks& hooks, std::ostream& out, std::ostream& err) {
#ifndef __linux__
  if (in.bench.drop_caches) {
    err << "antb1: usage error: --drop-caches is only supported on Linux\n";
    return kExitUsage;
  }
#endif
  BenchReport report{.date = hooks.today(),
                     .machine = in.bench.machine.empty() ? DefaultMachine() : in.bench.machine,
                     .git_sha = in.bench.git_sha.empty() ? std::string(GitSha()) : in.bench.git_sha,
                     .join_order = in.bench.plan_stats ? in.join_order : "",
                     .batch_size = session.options().batch_size,
                     .threads = in.threads,
                     .memory_limit = session.options().memory_limit,
                     .load_time = load_time};
  for (const auto& spec : in.tables) {
    const auto table = session.catalog().Find(spec.substr(0, spec.find('=')));
    report.data_size += table == nullptr ? 0 : table->data_size().value_or(0);
  }
  return RunBench(session, in.bench, std::move(report), hooks, out, err, output);
}

}  // namespace

arrow::Result<std::string> RegisterTable(engine::Session& session, const std::string& spec) {
  ARROW_ASSIGN_OR_RAISE(auto eq, TableSeparator(spec));
  std::vector<std::string> paths;
  std::stringstream list(spec.substr(eq + 1));
  for (std::string p; std::getline(list, p, ',');) {
    if (!p.empty()) {
      paths.push_back(p);
    }
  }
  auto name = spec.substr(0, eq);
  ARROW_RETURN_NOT_OK(session.RegisterParquet(name, paths));
  return name;
}

std::vector<tui::Column> DescribeTable(const engine::Session& session, const std::string& name) {
  const auto table = session.catalog().Find(name);
  std::vector<tui::Column> columns;
  for (const auto& field : table->schema()->fields()) {
    auto logical = plan::FromArrow(*field->type());
    columns.push_back({.name = field->name(),
                       .type = logical.ok() ? plan::ToString(*logical)
                                            : "unsupported(" + field->type()->ToString() + ")"});
  }
  return columns;
}

int ExitCodeFor(const arrow::Status& status) {
  if (status.ok()) {
    return kExitOk;
  }
  if (auto detail = plan::GetSqlError(status)) {
    return detail->kind() == plan::SqlErrorDetail::Kind::kUnsupported ? kExitUnsupported
                                                                      : kExitQueryError;
  }
  if (status.IsIOError()) {
    return kExitIo;
  }
  if (status.IsExecutionError() || status.IsInvalid() || status.IsOutOfMemory()) {
    return kExitQueryError;
  }
  return kExitInternal;
}

int RunCli(std::span<const std::string> args, std::istream& in_stream, std::ostream& out,
           std::ostream& err, const CliHooks& hooks) {
  const CliHooks h = WithDefaults(hooks);
  CLI::App app{
      "antb1: experimental SQL engine over Parquet files. Run without arguments in a "
      "terminal to open the SQL workspace.",
      "antb1"};
  const bool bare =
      h.workspace &&
      (args.size() == 1 ||
       (args.size() == 2 && (args[1] == "--no-mouse" || args[1].starts_with("--no-mouse="))));
  if (!bare) {
    app.require_subcommand(1);
  }
  Inputs in;

  auto* workspace = app.add_subcommand(
      "tui", "Open the SQL workspace (F1 help, Ctrl+P commands, F5 run, Ctrl+Q quit)");
  workspace->footer(
      "F6 shows the logical plan, F8 the physical plan. F7 runs with profiling. "
      "Ctrl+Left/Right switches cached tabs. Initial SQL is never run automatically.");
  auto* command = workspace->add_option("-c,--command", in.command,
                                        "Initial SQL text (stdin is reserved for keys)");
  workspace->add_option("-f,--file", in.file, "Load SQL from a file without modifying it")
      ->excludes(command);

  AddTableOptions(workspace, in);
  AddSessionOptions(workspace, in);
  workspace->add_flag("--addresses", in.addresses,
                      "Show private operator addresses on logical plans");

  auto* query = app.add_subcommand("query", "Run a query and print the result");
  query->footer(
      "In a terminal, omit both -c and -f to open the workspace on Results. "
      "Output format, timing and trace options require one-shot execution.");
  AddSqlOptions(query, in);
  AddTableOptions(query, in);
  query->add_option("--format", in.format, "Output format")
      ->check(CLI::IsMember({"table", "csv", "json"}));
  query->add_flag("--timing", in.timing, "Print elapsed seconds as the last stderr line");
  AddSessionOptions(query, in);
  AddTraceOptions(query, in);

  auto* explain = app.add_subcommand(
      "explain",
      "Print the logical plan of a query; with --physical, the physical plan it would run; with "
      "--analyze, run it and print its profiled physical plan");
  AddSqlOptions(explain, in);
  explain->footer(
      "In a terminal, omit both -c and -f to open the corresponding plan tab. "
      "Output format and trace options require one-shot execution.");
  AddTableOptions(explain, in);
  auto* analyze = explain->add_flag(
      "--analyze", in.analyze,
      "Run the query (dropping its rows) and print every physical operator with its rows, times "
      "and metrics");
  auto* physical = explain->add_flag(
      "--physical", in.physical,
      "Print the physical plan without running the query: part pipelines, the builds "
      "of its joins, pushed predicates and key filter candidates");
  physical->excludes(analyze);
  explain
      ->add_flag("--addresses", in.addresses, "Show private operator addresses on the logical plan")
      ->excludes(physical)
      ->excludes(analyze);
  explain->add_option("--format", in.format, "Plan or profile format (default: text)")
      ->check(CLI::IsMember({"text", "json"}));
  AddSessionOptions(explain, in);
  AddTraceOptions(explain, in);

  auto* schema = app.add_subcommand("schema", "Print the columns of the registered tables");
  schema->footer("In a terminal, omit --table to open the workspace registration form.");
  AddTableOptions(schema, in);
  bool no_mouse = false;
  const std::array entries{&app, workspace, query, explain, schema};
  for (auto* entry : entries) {
    entry->add_flag("--no-mouse", no_mouse,
                    "Leave mouse selection to the terminal in interactive mode");
  }

  auto* bench = app.add_subcommand(
      "bench", "Run a query file (one query per line) and write ClickBench's result JSON");
  bench->add_option("--queries", in.bench.queries_file, "Query file: one query per line")
      ->required()
      ->type_name("FILE");
  AddTableOptions(bench, in);
  bench->add_option("--tries", in.bench.tries, "Runs of every query")
      ->default_val(3)
      ->check(CLI::Range(1, 1000));
  bench->add_option("--out", in.bench.out, "Result JSON file, - for stdout")
      ->required()
      ->type_name("FILE");
  bench->add_option("--machine", in.bench.machine, "Machine description (default: this host)");
  bench->add_option(
      "--git-sha", in.bench.git_sha,
      "Commit of the build, recorded in the JSON (default: the one built in, if any)");
  bench->add_flag("--drop-caches", in.bench.drop_caches,
                  "Drop the page cache (sudo -n) before the first try of every query (Linux)");
  bench->add_flag(
      "--plan-stats", in.bench.plan_stats,
      "Include per-try planning, execution and memory statistics in the benchmark JSON");
  bench->add_flag(
      "--join-search-details", in.bench.join_search_details,
      "Include per-region join search decisions and fallback reasons (requires --plan-stats)");
  AddSessionOptions(bench, in);
  AddTraceOptions(bench, in, true);

  auto* version = app.add_subcommand("version", "Print version information");
  version->add_flag("--verbose", in.verbose,
                    "Also print how this binary was built: commit, flavor, compiler, CPU baseline, "
                    "Arrow's build and codecs, the memory pool");

  std::vector<const char*> argv;
  argv.reserve(args.size());
  for (const auto& a : args) {
    argv.push_back(a.c_str());
  }
  try {
    app.parse(static_cast<int>(argv.size()), argv.data());
  } catch (const CLI::ParseError& e) {
    // CLI11 includes unconsumed arguments verbatim. A missing second --set or a space in
    // a selector can put private addresses there. Keep help and ordinary errors unchanged.
    if (e.get_exit_code() != 0 && std::ranges::any_of(args, [](std::string_view arg) {
          return arg == "--set" || arg.starts_with("--set=");
        })) {
      err << "antb1: usage error: invalid arguments, pass one name[@selector]=value per --set\n";
      return kExitUsage;
    }
    const int code = app.exit(e, out, err);
    return code == 0 ? kExitOk : kExitUsage;
  }

  const auto* sql_cmd = explain->parsed() ? explain : query;
  const auto source = Source(workspace->parsed() ? *workspace : *sql_cmd);
  const bool missing_sql = (query->parsed() || explain->parsed()) && source == SqlSource::kNone;
  const bool interactive_sql = in.interactive || (h.workspace && missing_sql);
  // Reject one-shot options before interpreting --format for any setting diagnostics.
  // All trace options require --trace. Explicit defaults such as --timing=false count too.
  if (interactive_sql && (sql_cmd->count("--format") != 0 || query->count("--timing") != 0 ||
                          sql_cmd->count("--trace") != 0)) {
    err << "antb1: usage error: format, timing and trace options "
        << (in.interactive ? "conflict with --interactive\n" : "require -c or -f\n");
    return kExitUsage;
  }
  if (explain->parsed() && !in.analyze &&
      (!in.knobs.empty() || explain->count("--knobs-strict") != 0)) {
    if (const auto status = ValidateExplainKnobs(in); !status.ok()) {
      ReportError(status, "", in.format == "json", err, "usage");
      return kExitUsage;
    }
  }

  const bool missing_tables = schema->parsed() && schema->count("--table") == 0;
  if (workspace->parsed() || bare || interactive_sql || (h.workspace && missing_tables)) {
    if ((!bare && app.get_subcommands().size() != 1) || in.command == "-") {
      err << "antb1: usage error: the workspace requires a single command and reserves stdin "
             "for keys\n";
      return kExitUsage;
    }
    if (in.interactive && !missing_sql && !HasSingleSqlSource(in, source)) {
      err << "antb1: usage error: pass either -c SQL or -f FILE to preload the editor\n";
      return kExitUsage;
    }
    if (!h.workspace) {
      err << "antb1: usage error: the workspace requires an interactive terminal on stdin and "
             "stdout and a usable TERM\n";
      return kExitUsage;
    }
    std::string initial = std::move(in.command);
    if (source == SqlSource::kFile) {
      std::error_code error;
      if (std::filesystem::is_directory(in.file, error)) {
        err << "antb1: io error: expected a SQL file, got a directory\n";
        return kExitIo;
      }
      auto sql = ReadSqlFile(in.file);
      if (!sql.ok()) {
        return Fail(sql.status(), "", in, err);
      }
      initial = std::move(*sql);
    }
    auto settings = WorkspaceSettings(in);
    if (!settings.ok()) {
      ReportError(settings.status(), "", false, err, "usage");
      return kExitUsage;
    }
    tui::InitialView view{.addresses = in.addresses, .schema = missing_tables, .mouse = !no_mouse};
    if (explain->parsed()) {
      view.tab = tui::Tab::kExplain;
      if (in.analyze) {
        view.tab = tui::Tab::kAnalyze;
      } else if (in.physical) {
        view.tab = tui::Tab::kPhysical;
      }
    }
    const auto status = h.workspace([&] -> arrow::Result<std::unique_ptr<tui::Workspace>> {
      ARROW_ASSIGN_OR_RAISE(auto session, engine::Session::Make(std::move(*settings)));
      auto ui =
          std::make_unique<tui::Workspace>(std::move(initial), std::move(session), h.seconds, view);
      for (const auto& spec : in.tables) {
        ARROW_RETURN_NOT_OK(ui->Register(spec));
      }
      return ui;
    });
    if (status.IsInvalid() || status.IsAlreadyExists()) {
      ReportError(status, "", false, err, "usage");
      return kExitUsage;
    }
    return status.ok() ? kExitOk : Fail(status, "", in, err);
  }

  if (std::ranges::any_of(entries,
                          [](const auto* entry) { return entry->count("--no-mouse") != 0; })) {
    err << "antb1: usage error: --no-mouse requires an interactive workspace\n";
    return kExitUsage;
  }
  // CLI11 needs() checks presence only, which also accepts --plan-stats=false.
  if (in.bench.join_search_details && !in.bench.plan_stats) {
    err << "antb1: usage error: --join-search-details requires --plan-stats\n";
    return kExitUsage;
  }
  in.trace.options.workload = bench->parsed();
  if (in.format == "json" && !in.trace.level.empty() && in.trace.path.empty()) {
    ReportError(arrow::Status::Invalid("--format json with --trace requires --trace-out"), "", true,
                err, "usage");
    return kExitUsage;
  }
  if (in.trace.options.full && (in.trace.plans.empty() || in.trace.plans == "none")) {
    ReportError(arrow::Status::Invalid("--trace-full needs --trace-plans changed or all"), "",
                in.format == "json", err, "usage");
    return kExitUsage;
  }
  if (bench->parsed() && !in.trace.path.empty() && in.bench.out != "-") {
    std::error_code error;
    const auto path = std::filesystem::weakly_canonical(in.trace.path, error);
    if (error || path == std::filesystem::weakly_canonical(in.bench.out, error) || error) {
      err << "antb1: usage error: --trace-out and --out need different paths\n";
      return kExitUsage;
    }
  }

  if (version->parsed()) {
    out << std::format("antb1 {} (Apache Arrow {})\n", Version(), ARROW_VERSION_STRING);
    if (in.verbose) {
      out << VersionDetails();
    }
    return kExitOk;
  }

  const double start = h.seconds();
  std::string sql;
  if (!schema->parsed() && !bench->parsed()) {
    auto text = ReadSql(in, source, in_stream);
    if (!text.ok()) {
      const bool io = text.status().IsIOError();
      ReportError(text.status(), "", in.format == "json", err, io ? "io" : "usage");
      return io ? kExitIo : kExitUsage;
    }
    sql = std::move(*text);
  }
  auto session = MakeSession(in);
  if (!session.ok()) {
    const bool io = session.status().IsIOError();
    ReportError(session.status(), "", in.format == "json", err, io ? "io" : "usage");
    return io ? kExitIo : kExitUsage;
  }

  TraceOutput trace(err);
  if (!in.trace.level.empty()) {
    std::error_code file_error;
    if (bench->parsed() && !std::filesystem::exists(in.bench.queries_file, file_error)) {
      return Fail(arrow::Status::IOError("cannot read the query file"), "", in, err);
    }
    if (!trace.Open(in.trace)) {
      return Fail(arrow::Status::IOError("cannot create new trace file"), "", in, err);
    }
    if (bench->parsed() && in.bench.out != "-") {
      std::error_code error;
      if (std::filesystem::equivalent(in.trace.path, in.bench.out, error)) {
        err << "antb1: usage error: --trace-out and --out need different paths\n";
        return kExitUsage;
      }
    }
  }
  if (bench->parsed()) {
    return Bench(**session, in, trace, h.seconds() - start, h, out, err);
  }

  if (schema->parsed()) {
    for (const auto& spec : in.tables) {
      const std::string name = spec.substr(0, spec.find('='));
      out << name << '\n';
      for (const auto& column : DescribeTable(**session, name)) {
        out << "  " << column.name << '\t' << column.type << '\n';
      }
    }
    return kExitOk;
  }

  if (explain->parsed()) {
    auto mode = engine::ExplainMode::kLogical;
    if (in.analyze) {
      mode = engine::ExplainMode::kAnalyze;
    } else if (in.physical) {
      mode = engine::ExplainMode::kPhysical;
    }
    auto recorder = trace.Recorder(1, 1);
    auto document = (*session)->ExplainJson(sql, mode, recorder.get(), in.addresses);
    const auto& report = (*session)->knob_report();
    if (!trace.Close() && document.ok()) {
      return Fail(arrow::Status::IOError("cannot write planner trace"), "", in, err, &report);
    }
    if (!document.ok()) {
      return Fail(document.status(), sql, in, err, &report);
    }
    const auto format =
        in.format == "json" ? engine::ProfileFormat::kJson : engine::ProfileFormat::kText;
    out << engine::FormatPlan(*document, format);
    ReportSuccess(report, in, err);
    return kExitOk;
  }

  auto recorder = trace.Recorder(1, 1);
  auto result = (*session)->Execute(sql, nullptr, nullptr, recorder.get());
  const auto& report = (*session)->knob_report();
  if (!trace.Close() && result.ok()) {
    return Fail(arrow::Status::IOError("cannot write planner trace"), "", in, err, &report);
  }
  if (!result.ok()) {
    return Fail(result.status(), sql, in, err, &report);
  }
  auto format = engine::OutputFormat::kTable;
  if (in.format == "csv") {
    format = engine::OutputFormat::kCsv;
  } else if (in.format == "json") {
    format = engine::OutputFormat::kJson;
  }
  auto text = engine::FormatResult(*result, format);
  if (!text.ok()) {
    return Fail(text.status(), sql, in, err, &report);
  }
  out << *text;
  out.flush();
  ReportSuccess(report, in, err, in.timing ? std::optional(h.seconds() - start) : std::nullopt);
  return kExitOk;
}

arrow::Status RunCommand(const std::vector<std::string>& argv) {
  if (argv.empty()) {
    return arrow::Status::Invalid("no command to run");
  }
  std::vector<std::string> storage = argv;  // posix_spawnp takes mutable strings
  std::vector<char*> args;
  args.reserve(storage.size() + 1);
  for (std::string& a : storage) {
    args.push_back(a.data());
  }
  args.push_back(nullptr);
  std::vector<char*> no_environment = {nullptr};
  pid_t pid = 0;
  const int spawned =
      ::posix_spawnp(&pid, args[0], nullptr, nullptr, args.data(), no_environment.data());
  if (spawned != 0) {
    return arrow::Status::IOError("cannot run '", argv[0],
                                  "': ", std::generic_category().message(spawned));
  }
  siginfo_t info{};
  while (::waitid(P_PID, static_cast<id_t>(pid), &info, WEXITED) != 0) {
    if (errno != EINTR) {
      return arrow::Status::IOError("cannot wait for '", argv[0], "'");
    }
  }
  if (info.si_code != CLD_EXITED) {
    return arrow::Status::IOError("'", argv[0], "' was killed");
  }
  if (info.si_status != 0) {
    return arrow::Status::IOError("'", argv[0], "' failed with exit code ", info.si_status);
  }
  return arrow::Status::OK();
}

}  // namespace antb1::cli
