#include "antb1/engine/session.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <format>
#include <map>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include <arrow/api.h>
#include <arrow/compute/api.h>
#include <arrow/util/thread_pool.h>

#include "antb1/engine/debug.h"
#include "antb1/engine/format.h"
#include "antb1/exec/memory_budget.h"
#include "antb1/exec/operator.h"
#include "antb1/exec/physical_planner.h"
#include "antb1/exec/profile.h"
#include "antb1/io/parquet_table.h"
#include "antb1/plan/binder.h"
#include "antb1/plan/catalog.h"
#include "antb1/plan/explain.h"
#include "antb1/plan/join_search_details.h"
#include "antb1/plan/knob_bindings.h"
#include "antb1/plan/optimizer.h"
#include "antb1/plan/planner_trace.h"
#include "antb1/plan/sql_status.h"
#include "antb1/plan/storage_trace.h"
#include "antb1/sql/parser.h"

#include "knobs.h"
#include "memory_fallback.h"
#include "operator_trace.h"

namespace antb1::engine {
namespace {

using Clock = std::chrono::steady_clock;
using plan::TraceOutcome;

arrow::Result<std::vector<KnobSetting>> SessionKnobs(const std::vector<std::string>& settings) {
  auto parsed = ParseKnobs(settings);
  if (!parsed) {
    return arrow::Status::Invalid("--set: ", parsed.error());
  }
  return std::move(*parsed);
}

io::ParquetTableOptions TableOptions(const SessionOptions& options, const io::ParquetTable& probe,
                                     plan::StorageTrace* trace = nullptr, bool registered = false) {
  io::ParquetTableOptions table_options;
  const bool report = trace != nullptr && trace->WantsDecision("override");
  if (report && options.default_overrides.empty()) {
    trace->Decision("storage", "override", TraceOutcome::kSkipped, "no_defaults");
  }
  const auto& fields = probe.schema()->fields();
  for (std::size_t i = 0; i < options.default_overrides.size(); ++i) {
    // One default can match several fields. Reopen once and apply it to every match.
    const auto& [column, type] = options.default_overrides[i];
    const std::string wanted = plan::AsciiLower(column);
    bool present = false;
    for (std::size_t field = 0; field < fields.size(); ++field) {
      if (plan::AsciiLower(fields[field]->name()) != wanted) {
        continue;
      }
      present = true;
      if (!report) {
        break;
      }
      trace->Decision(
          "storage", "override", TraceOutcome::kApplied, registered ? "registered_match" : "reopen",
          {{"default_index", i}, {"field", field}, {"target_type", std::to_underlying(type.id())}});
    }
    if (report && !present) {
      trace->Decision(
          "storage", "override", TraceOutcome::kSkipped, "missing_field",
          {{"default_index", i}, {"field", -1}, {"target_type", std::to_underlying(type.id())}});
    }
    if (present) {
      table_options.overrides.push_back(io::ColumnOverride{.column = column, .type = type});
    }
  }
  return table_options;
}

arrow::Result<std::shared_ptr<io::ParquetTable>> OpenParquet(const SessionOptions& options,
                                                             const std::vector<std::string>& paths,
                                                             plan::StorageTrace* trace = nullptr) {
  ARROW_ASSIGN_OR_RAISE(auto probe, io::ParquetTable::Open(paths));
  auto table_options = TableOptions(options, *probe, trace);
  if (table_options.overrides.empty()) {
    return probe;
  }
  auto reopened = io::ParquetTable::Open(paths, table_options);
  if (!reopened.ok() && trace != nullptr) {
    trace->Decision("storage", "override", TraceOutcome::kFailed, "reopen_failed",
                    {{"status", static_cast<int>(reopened.status().code())}});
  }
  return reopened;
}

// Only wrap a table on its first lookup. Preserve identity across aliases and replans without
// attaching a caller's trace to the session catalog. Path references keep their usual fresh Open.
class StorageTables {
 public:
  explicit StorageTables(plan::PlannerTrace& trace) : trace_(trace) {}

  plan::Catalog View(const Session& session) {
    return plan::Catalog(
        [this, &session](const std::string& path) -> arrow::Result<std::shared_ptr<plan::Table>> {
          const auto storage = NewTrace();
          ARROW_ASSIGN_OR_RAISE(auto table, OpenParquet(session.options(), {path}, storage.get()));
          return table->WithTrace(storage);
        },
        [this, &session](std::string_view name) -> std::shared_ptr<plan::Table> {
          // Session registers only Parquet tables.
          const auto original =
              std::static_pointer_cast<io::ParquetTable>(session.catalog().Find(name));
          if (!original) {
            return nullptr;
          }
          auto& view = views_[original.get()];
          if (!view) {
            const auto storage = NewTrace();
            // Registration preceded the statement. Replay just the name matches against
            // the unchanged field names, without opening a file or reading its footer.
            if (storage->WantsDecision("override")) {
              TableOptions(session.options(), *original, storage.get(), /*registered=*/true);
            }
            view = original->WithTrace(storage);
          }
          return view;
        });
  }

  void BeginDrain() {
    for (const auto& table : tables_) {
      table->BeginDrain();
    }
  }
  void EndDrain() {
    for (const auto& table : tables_) {
      table->EndDrain(trace_);
    }
  }

 private:
  std::shared_ptr<plan::StorageTrace> NewTrace() {
    return tables_.emplace_back(std::make_shared<plan::StorageTrace>(trace_, tables_.size() + 1));
  }

  plan::PlannerTrace& trace_;
  std::vector<std::shared_ptr<plan::StorageTrace>> tables_;
  std::map<const io::ParquetTable*, std::shared_ptr<io::ParquetTable>> views_;
};

struct Statement {
  const plan::Catalog& catalog;
  StorageTables* tables = nullptr;
};

// The top-level boundary owns the trace across early Arrow returns, replanning and retries.
// Error statuses remain the caller's. Trace failures carry only stable codes.
template <class Run>
auto Traced(const Session& session, plan::PlannerTrace* trace, Run run) {
  if (trace == nullptr) {
    return run(Statement{.catalog = session.catalog()});
  }
  trace->Start();
  const auto observe = [&] {
    if (!trace->WantsStorage()) {
      return run(Statement{.catalog = session.catalog()});
    }
    StorageTables tables(*trace);
    const auto catalog = tables.View(session);
    return run(Statement{.catalog = catalog, .tables = &tables});
  };
  auto result = observe();
  trace->Finish(result.ok());
  return result;
}

// Adapt live pass roots to the same owning documents used by EXPLAIN. Capture
// selectors only at the two decision inputs where local settings can bind.
class Preview final : public plan::PlanningObserver {
 public:
  explicit Preview(DebugListener& listener) : listener_(listener) {}

  void OnOmittedSummary(const plan::TraceEvent& event) override { listener_.OnEvent(event); }

  bool Pause(const plan::TraceEvent& step, const plan::LogicalNodePtr& root) override {
    if (step.phase == "physical" && step.step >= 6) {
      return listener_.OnStep(step, physical);
    }
    const bool addresses =
        (step.phase == "logical" && step.step == 4) || (step.phase == "physical" && step.step == 1);
    const plan::LogicalPlan logical{.root = root, .output = {}};
    return listener_.OnStep(step, plan::ExplainJson(logical, addresses, plan::ExplainNotes::kOmit));
  }

  Json physical;

 private:
  DebugListener& listener_;
};

bool ProfileDecisions(const plan::PlannerTrace* trace) {
  return trace != nullptr && trace->WantsOperators();
}

arrow::Result<std::unique_ptr<exec::Operator>> PreparePhysical(const plan::LogicalPlan& logical,
                                                               exec::ProfileNode* profile,
                                                               plan::PlannerTrace* trace) {
  auto op = exec::BuildPhysicalPlan(logical, profile, trace);
  if (trace != nullptr) {
    trace->Summary("physical", "build", op.ok() ? TraceOutcome::kApplied : TraceOutcome::kFailed,
                   op.ok() ? "built" : "build_error",
                   {{"status", static_cast<int>(op.status().code())},
                    {"node_id", trace->NodeId(logical.root)}});
    // The build summary can consume the last slot. Publish decisions from any
    // profile that captured them, even if WantsOperators() has since become false.
    if (!op.ok() && profile != nullptr && profile->choices() != nullptr) {
      OperatorTrace(*trace).Planned(*profile);
    }
  }
  return op;
}

arrow::Result<std::shared_ptr<arrow::Table>> ExecutePhysical(const plan::LogicalPlan& logical,
                                                             const exec::ExecContext& ctx,
                                                             exec::ProfileNode* profile,
                                                             plan::PlannerTrace* trace,
                                                             StorageTables* tables) {
  ARROW_ASSIGN_OR_RAISE(auto op, PreparePhysical(logical, profile, trace));
  if (trace == nullptr) {
    return exec::Drain(*op, ctx);
  }
  std::optional<OperatorTrace> operators;
  if (profile != nullptr && profile->choices() != nullptr) {
    operators.emplace(*trace);
    operators->Planned(*profile);
  }
  const auto retries = ctx.budget->part_retries();
  const auto start = Clock::now();
  // All speculative allocations normally share the same retry flag. Keep the
  // flags separate while tracing, then restore their disjunction before retry.
  std::atomic<bool> probe{};
  std::atomic<bool> composite{};
  std::atomic<bool> range_only{};
  std::atomic<bool> window{};
  std::atomic<bool> sets{};
  std::atomic<bool> lookup{};
  std::atomic<bool> groups{};
  std::atomic<bool> candidates{};
  auto run = ctx;
  const bool track = operators.has_value() && ctx.ready_probe_used != nullptr;
  if (track) {
    run.ready_probe_used = &probe;
    run.composite_filter_used = &composite;
    run.range_only_filter_used = &range_only;
    run.shared_window_used = &window;
    run.partitioned_set_used = &sets;
    run.encoded_lookup_used = &lookup;
    run.multi_part_grouping_used = &groups;
    run.shared_candidates_used = &candidates;
  }
  if (tables != nullptr) {
    tables->BeginDrain();
  }
  auto result = exec::Drain(*op, run);
  const auto elapsed =
      std::chrono::duration_cast<std::chrono::nanoseconds>(Clock::now() - start).count();
  if (tables != nullptr) {
    tables->EndDrain();
  }
  if (track) {
    const bool any =
        probe || composite || range_only || window || sets || lookup || groups || candidates;
    if (any) {
      ctx.ready_probe_used->store(true, std::memory_order_relaxed);
    }
    trace->Decision("execution", "speculation",
                    any ? TraceOutcome::kApplied : TraceOutcome::kSkipped,
                    result.status().IsOutOfMemory() ? "out_of_memory" : "observed",
                    {{"ready_probe", probe.load()},
                     {"composite_filter", composite.load()},
                     {"range_only_filter", range_only.load()},
                     {"shared_window", window.load()},
                     {"partitioned_set", sets.load()},
                     {"encoded_lookup", lookup.load()},
                     {"multi_part_grouping", groups.load()},
                     {"shared_candidates", candidates.load()}});
  }
  const auto repeated = ctx.budget->part_retries() - retries;
  if (repeated != 0) {
    trace->Summary("runtime", "part_retry", TraceOutcome::kApplied, "out_of_memory_alone",
                   {{"parts", repeated}});
  }
  trace->Summary("runtime", "drain", result.ok() ? TraceOutcome::kApplied : TraceOutcome::kFailed,
                 result.ok() ? "completed" : "failed", {{"elapsed_ns", elapsed}});
  if (operators) {
    // Report the attempted tree even when it failed. A retry builds a fresh profile.
    operators->Executed(*profile, result.ok());
  }
  return result;
}

// What the session tells the binder about the plan to choose (ADR 0026). Session::Make validated
// it; an option the caller left unset keeps the planner's own default.
plan::BindOptions BindOptionsOf(const SessionOptions& options, arrow::MemoryPool* pool,
                                plan::PlannerTrace* trace, plan::KnobContext& knobs) {
  plan::BindOptions out;
  out.trace = trace;
  out.knobs = knobs.settings.empty() ? nullptr : &knobs;
  out.bind_pool = pool;
  out.threads = options.threads;
  out.batch_size = options.batch_size;
  out.memory_limit = options.memory_limit;
  if (options.build_side_ratio.has_value()) {
    out.build_side_ratio = *options.build_side_ratio;
  }
  if (options.join_order.has_value()) {
    out.join_order = *options.join_order;
  }
  return out;
}

arrow::Result<plan::LogicalPlan> ParseAndBind(std::string_view sql, const plan::Catalog& catalog,
                                              const plan::BindOptions& options,
                                              QueryTimings* timings,
                                              plan::LogicalPlan* memory_fallback = nullptr) {
  const auto t0 = plan::PlannerTrace::Now(options.trace);
  auto stmt = sql::Parse(sql);
  const auto t1 = plan::PlannerTrace::Now(options.trace);
  if (options.trace != nullptr) {
    options.trace->Summary("parse", "statement",
                           stmt ? TraceOutcome::kApplied : TraceOutcome::kFailed,
                           stmt ? "parsed" : "parse_error");
  }
  if (!stmt) {
    return plan::ToArrowStatus(stmt.error());
  }
  auto bound = plan::BindAndOptimize(*stmt, catalog, options, memory_fallback);
  if (timings != nullptr) {
    timings->parse = t1 - t0;
    timings->bind = plan::PlannerTrace::Now(options.trace) - t1;  // bind and optimize
  }
  return bound;
}

// A tied greedy order can retain more simultaneous builds than DPccp.
// Even a saved pre-search tree may contain this order in another branch.
// Replan only on OOM, after the failed drain has released its buffers.
template <class Run>
auto RunStatement(const plan::LogicalPlan& logical, const plan::LogicalPlan& fallback,
                  std::string_view sql, const plan::Catalog& catalog, plan::BindOptions options,
                  Run run) {
  return RunWithMemoryFallback(
      logical, fallback, run,
      [&] -> arrow::Result<plan::LogicalPlan> {
        const auto& source = fallback.root ? fallback.root : logical.root;
        const bool eligible = plan::UsesDPhyp(options.join_order);
        const bool deferred = options.memory_limit && eligible && plan::HasDeferredOrder(source);
        if (auto* trace = options.trace;
            trace != nullptr && trace->WantsDecision("replan_policy")) {
          std::string_view reason = deferred ? "deferred_order" : "no_deferred_order";
          if (!options.memory_limit) {
            reason = "unlimited";
          } else if (!eligible) {
            reason = "other_policy";
          }
          trace->Decision("execution", "replan_policy",
                          deferred ? TraceOutcome::kApplied : TraceOutcome::kSkipped, reason,
                          {{"node_id", trace->NodeId(source)},
                           {"saved", fallback.root != nullptr},
                           {"limit", options.memory_limit.value_or(-1)},
                           {"policy", std::to_underlying(options.join_order)}});
        }
        if (!deferred) {
          return plan::LogicalPlan{};
        }
        options.join_order = plan::JoinOrderSearch::kDPccp;
        options.join_search_stats = nullptr;
        options.join_search_details = nullptr;
        // The failed allocation may belong to a later rewrite in a different
        // branch. Keep DPccp's order without repeating those alternatives.
        plan::LogicalPlan original;
        ARROW_ASSIGN_OR_RAISE(auto retry, ParseAndBind(sql, catalog, options, nullptr, &original));
        if (auto* trace = options.trace; trace != nullptr && trace->WantsDecision("replan_tree")) {
          trace->Decision("execution", "replan_tree", TraceOutcome::kApplied,
                          original.root ? "original" : "rewritten",
                          {{"node_id", trace->NodeId(original.root ? original.root : retry.root)}});
        }
        return original.root ? std::move(original) : std::move(retry);
      },
      options.trace, options.knobs);
}

}  // namespace

Session::Session(SessionOptions options)
    : options_(std::move(options)),
      catalog_([opts = options_](const std::string& path) { return OpenParquet(opts, {path}); }) {}

Session::~Session() {
  if (pool_ != nullptr) {
    // Waits for the workers, which may still release buffers of the budget.
    static_cast<void>(pool_->Shutdown(/*wait=*/true));
    pool_.reset();
  }
}

arrow::Result<std::unique_ptr<Session>> Session::Make(SessionOptions options) {
  if (options.threads < 1 || options.threads > kMaxThreads) {
    return arrow::Status::Invalid("the number of threads must be between 1 and ", kMaxThreads,
                                  ", not ", options.threads);
  }
  if (options.batch_size < 1 || options.batch_size > kMaxBatchSize) {
    return arrow::Status::Invalid("the batch size must be between 1 and ", kMaxBatchSize, ", not ",
                                  options.batch_size);
  }
  if (options.memory_limit.has_value() && *options.memory_limit < 1) {
    return arrow::Status::Invalid("the memory limit must be positive, not ", *options.memory_limit);
  }
  if (options.build_side_ratio.has_value() && *options.build_side_ratio < 100) {
    // Hundredths as a multiple, which is how the option is documented and how the CLI takes it.
    // Formatted as one number rather than assembled from a quotient and a remainder, which would
    // read as "0.-1" for a negative value.
    return arrow::Status::Invalid(
        "the build-side ratio must be at least 1.00, not ",
        std::format("{:.2f}", static_cast<double>(*options.build_side_ratio) / 100.0));
  }
  ARROW_ASSIGN_OR_RAISE(auto knobs, SessionKnobs(options.knobs));
  ARROW_RETURN_NOT_OK(arrow::compute::Initialize());
  std::unique_ptr<Session> session(new Session(std::move(options)));
  session->knobs_ = std::move(knobs);
  session->memory_ = std::make_shared<exec::MemoryBudget>(session->options_.memory_limit);
  if (session->options_.threads > 1) {
    ARROW_ASSIGN_OR_RAISE(session->pool_,
                          arrow::internal::ThreadPool::Make(session->options_.threads));
  }
  return session;
}

arrow::Status Session::RegisterParquet(const std::string& name,
                                       const std::vector<std::string>& paths) {
  ARROW_ASSIGN_OR_RAISE(auto table, OpenParquet(options_, paths));
  return catalog_.Register(name, table);
}

arrow::Status Session::SetKnobs(std::vector<std::string> settings, bool strict) {
  ARROW_ASSIGN_OR_RAISE(auto parsed, SessionKnobs(settings));
  options_.knobs = std::move(settings);
  options_.knobs_strict = strict;
  knobs_ = std::move(parsed);
  knob_report_ = {};
  return arrow::Status::OK();
}

arrow::Result<QueryResult> Session::Execute(std::string_view sql,
                                            plan::JoinSearchStats* join_search_stats,
                                            plan::JoinSearchDetails* join_search_details,
                                            plan::PlannerTrace* trace) {
  knob_report_ = {};
  return Traced(*this, trace, [&](Statement statement) -> arrow::Result<QueryResult> {
    QueryResult result;
    memory_->ResetPeak();
    plan::LogicalPlan fallback;
    plan::KnobContext knobs{.settings = knobs_, .report = knob_report_};
    auto options = BindOptionsOf(options_, memory_.get(), trace, knobs);
    if (join_search_details != nullptr) {
      *join_search_details = {};
      options.join_search_details = join_search_details;
    }
    if (join_search_stats != nullptr) {
      *join_search_stats = {};
      options.join_search_stats = join_search_stats;
    }
    ARROW_ASSIGN_OR_RAISE(
        auto logical, ParseAndBind(sql, statement.catalog, options, &result.timings, &fallback));
    const auto t0 = plan::PlannerTrace::Now(trace);
    result.memory = memory_;
    auto run = [&](const plan::LogicalPlan& chosen, std::atomic<bool>* speculative_memory_used)
        -> arrow::Result<std::shared_ptr<arrow::Table>> {
      result.retried = &chosen != &logical;
      exec::ExecContext ctx{.pool = memory_.get(),
                            .batch_size = options_.batch_size,
                            .executor = pool_.get(),
                            .threads = options_.threads,
                            .budget = memory_.get(),
                            .ready_probe_used = speculative_memory_used,
                            .composite_filter_used = speculative_memory_used,
                            .range_only_filter_used = speculative_memory_used,
                            .shared_window_used = speculative_memory_used,
                            .partitioned_set_used = speculative_memory_used,
                            .encoded_lookup_used = speculative_memory_used,
                            .multi_part_grouping_used = speculative_memory_used,
                            .shared_candidates_used = speculative_memory_used};
      std::optional<exec::ProfileNode> profile;
      if (ProfileDecisions(trace)) {
        profile.emplace(true, trace->selected_rule());
      }
      return RunWithKnobs(chosen, knobs_, knobs.attempt, knob_report_, trace,
                          [&](const plan::LogicalPlan& bound) {
                            return ExecutePhysical(bound, ctx, profile ? &*profile : nullptr, trace,
                                                   statement.tables);
                          });
    };
    ARROW_ASSIGN_OR_RAISE(auto table,
                          RunStatement(logical, fallback, sql, statement.catalog, options, run));
    for (const auto& col : logical.output) {
      result.names.push_back(col.name);
      result.types.push_back(col.type);
    }
    ARROW_ASSIGN_OR_RAISE(result.table, table->RenameColumns(result.names));
    ARROW_RETURN_NOT_OK(CheckKnobs(knob_report_, options_.knobs_strict));
    result.timings.execute = plan::PlannerTrace::Now(trace) - t0;
    result.peak_memory = memory_->max_memory();
    return result;
  });
}

arrow::Result<std::string> Session::Explain(std::string_view sql, plan::PlannerTrace* trace,
                                            bool addresses) {
  ARROW_ASSIGN_OR_RAISE(auto document, ExplainJson(sql, ExplainMode::kLogical, trace, addresses));
  return FormatPlan(document);
}

arrow::Result<std::string> Session::ExplainPhysical(std::string_view sql,
                                                    plan::PlannerTrace* trace) {
  ARROW_ASSIGN_OR_RAISE(auto document, ExplainJson(sql, ExplainMode::kPhysical, trace));
  return FormatPlan(document);
}

arrow::Status Session::DebugPlan(std::string_view sql, DebugListener& listener) {
  Preview preview(listener);
  plan::PlannerTraceOptions settings;
  settings.level = plan::TraceLevel::kSearch;
  plan::PlannerTrace trace(listener, settings, &preview);
  knob_report_ = {};
  return Traced(*this, &trace, [&](Statement statement) -> arrow::Status {
    plan::LogicalPlan fallback;
    plan::KnobContext knobs{.settings = knobs_, .report = knob_report_};
    const auto options = BindOptionsOf(options_, memory_.get(), &trace, knobs);
    ARROW_ASSIGN_OR_RAISE(auto logical,
                          ParseAndBind(sql, statement.catalog, options, nullptr, &fallback));

    // Bind exactly the execution settings F5 would use on its first attempt.
    // No operator is opened and a preview is never a retained execution.
    auto start = plan::PlannerTrace::Now(&trace);
    const auto elapsed = [&] {
      return std::chrono::duration_cast<std::chrono::nanoseconds>(plan::PlannerTrace::Now(&trace) -
                                                                  start)
          .count();
    };
    RunKnobs run(knob_report_);
    auto result = run.Bind(logical, knobs_, knobs.attempt, &trace);
    if (!result.ok()) {
      if (!trace.Checkpoint("physical", 1, "bind_settings", logical.root, TraceOutcome::kFailed,
                            "invalid_settings", elapsed())) {
        return arrow::Status::Cancelled("planning stopped");
      }
      return result.status();
    }
    const auto& bound = *result;
    if (!trace.Checkpoint("physical", 1, "bind_settings", bound.root, TraceOutcome::kApplied,
                          "initial_attempt", elapsed())) {
      return arrow::Status::Cancelled("planning stopped");
    }
    start = plan::PlannerTrace::Now(&trace);
    exec::ProfileNode profile(ProfileDecisions(&trace), trace.selected_rule());
    ARROW_ASSIGN_OR_RAISE(const auto op, PreparePhysical(bound, &profile, &trace));
    const auto build_time = elapsed();
    if (profile.choices() != nullptr) {
      OperatorTrace(trace).Planned(profile);
    }
    preview.physical = PhysicalPlanJson(plan::ExplainOutput(bound), profile);
    if (!trace.Checkpoint("physical", 6, "operators", bound.root, TraceOutcome::kApplied,
                          "physical_build_total", build_time)) {
      return arrow::Status::Cancelled("planning stopped");
    }
    start = plan::PlannerTrace::Now(&trace);
    run.Finish(false);
    RetainPlanning(knob_report_, knobs.attempt);
    auto status = CheckKnobs(knob_report_, options_.knobs_strict);
    for (const auto& evaluation : knob_report_.evaluations) {
      if (evaluation.attempt == knobs.attempt) {
        listener.OnSetting(evaluation);
      }
    }
    if (!trace.Checkpoint("physical", 7, "validate", bound.root,
                          status.ok() ? TraceOutcome::kUnchanged : TraceOutcome::kFailed,
                          status.ok() ? "before_execution" : "strict_failure", elapsed())) {
      return arrow::Status::Cancelled("planning stopped");
    }
    return status;
  });
}

arrow::Result<Json> Session::ExplainJson(std::string_view sql, ExplainMode mode,
                                         plan::PlannerTrace* trace, bool addresses) {
  if (mode == ExplainMode::kAnalyze) {
    ARROW_ASSIGN_OR_RAISE(auto profile, ExplainAnalyze(sql, trace));
    return ProfileJson(profile);
  }
  knob_report_ = {};
  return Traced(*this, trace, [&](Statement statement) -> arrow::Result<Json> {
    plan::LogicalPlan fallback;
    plan::KnobContext knobs{.settings = knobs_, .report = knob_report_};
    const auto options = BindOptionsOf(options_, memory_.get(), trace, knobs);
    ARROW_ASSIGN_OR_RAISE(auto logical,
                          ParseAndBind(sql, statement.catalog, options, nullptr, &fallback));
    if (mode == ExplainMode::kLogical) {
      RetainPlanning(knob_report_, knobs.attempt);
      ARROW_RETURN_NOT_OK(CheckKnobs(knob_report_, options_.knobs_strict));
      return plan::ExplainJson(logical, addresses);
    }
    exec::ProfileNode root(ProfileDecisions(trace),
                           trace ? trace->selected_rule() : std::string_view{});
    // The operator tree is built and dropped: it is the plan-time build of the plan
    // that names every node and records what the planner decided
    // (physical_planner.cc's Builder), and nothing here opens a part or reserves a
    // buffer.
    ARROW_ASSIGN_OR_RAISE(const std::unique_ptr<exec::Operator> op,
                          PreparePhysical(logical, &root, trace));
    if (trace != nullptr && root.choices() != nullptr) {
      OperatorTrace(*trace).Planned(root);
    }
    RetainPlanning(knob_report_, knobs.attempt);
    ARROW_RETURN_NOT_OK(CheckKnobs(knob_report_, options_.knobs_strict));
    return PhysicalPlanJson(plan::ExplainOutput(logical), root);
  });
}

arrow::Result<QueryProfile> Session::ExplainAnalyze(std::string_view sql,
                                                    plan::PlannerTrace* trace) {
  knob_report_ = {};
  return Traced(*this, trace, [&](Statement statement) -> arrow::Result<QueryProfile> {
    memory_->ResetPeak();
    plan::LogicalPlan fallback;
    plan::KnobContext knobs{.settings = knobs_, .report = knob_report_};
    auto options = BindOptionsOf(options_, memory_.get(), trace, knobs);
    ARROW_ASSIGN_OR_RAISE(auto logical,
                          ParseAndBind(sql, statement.catalog, options, nullptr, &fallback));
    QueryProfile profile;
    profile.output = plan::ExplainOutput(logical);
    profile.threads = options_.threads;
    const auto t0 = plan::PlannerTrace::Now(trace);
    auto run = [&](const plan::LogicalPlan& chosen,
                   std::atomic<bool>* speculative_memory_used) -> arrow::Result<int64_t> {
      profile.root = std::make_shared<exec::ProfileNode>(
          ProfileDecisions(trace), trace ? trace->selected_rule() : std::string_view{});
      exec::ExecContext ctx{.pool = memory_.get(),
                            .batch_size = options_.batch_size,
                            .executor = pool_.get(),
                            .threads = options_.threads,
                            .budget = memory_.get(),
                            .ready_probe_used = speculative_memory_used,
                            .composite_filter_used = speculative_memory_used,
                            .range_only_filter_used = speculative_memory_used,
                            .shared_window_used = speculative_memory_used,
                            .partitioned_set_used = speculative_memory_used,
                            .encoded_lookup_used = speculative_memory_used,
                            .multi_part_grouping_used = speculative_memory_used,
                            .shared_candidates_used = speculative_memory_used};
      ARROW_ASSIGN_OR_RAISE(auto table, RunWithKnobs(chosen, knobs_, knobs.attempt, knob_report_,
                                                     trace, [&](const plan::LogicalPlan& bound) {
                                                       return ExecutePhysical(
                                                           bound, ctx, profile.root.get(), trace,
                                                           statement.tables);
                                                     }));
      return table->num_rows();
    };
    ARROW_ASSIGN_OR_RAISE(profile.rows,
                          RunStatement(logical, fallback, sql, statement.catalog, options, run));
    ARROW_RETURN_NOT_OK(CheckKnobs(knob_report_, options_.knobs_strict));
    profile.time = plan::PlannerTrace::Now(trace) - t0;
    profile.peak_memory = memory_->max_memory();
    return profile;
  });
}

}  // namespace antb1::engine
