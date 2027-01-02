#include "antb1/engine/session.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <format>
#include <limits>
#include <map>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <thread>
#include <tuple>
#include <utility>
#include <variant>
#include <vector>

#include <arrow/api.h>
#include <arrow/io/file.h>
#include <gtest/gtest.h>
#include <parquet/arrow/writer.h>

#include "antb1/common/knobs.h"
#include "antb1/engine/debug.h"
#include "antb1/engine/format.h"
#include "antb1/exec/memory_budget.h"
#include "antb1/exec/physical_planner.h"
#include "antb1/exec/profile.h"
#include "antb1/plan/binder.h"
#include "antb1/plan/explain.h"
#include "antb1/plan/join_search_details.h"
#include "antb1/plan/knob_bindings.h"
#include "antb1/plan/logical_plan.h"
#include "antb1/plan/planner_trace.h"
#include "antb1/plan/sql_status.h"
#include "antb1/plan/stable_id.h"
#include "antb1/plan/storage_trace.h"
#include "antb1/plan/types.h"
#include "antb1/sql/parser.h"

#include "../knobs.h"
#include "../memory_fallback.h"
#include "../operator_trace.h"

namespace antb1::engine {
namespace {

namespace fs = std::filesystem;

class SessionTrace final : public plan::PlannerTraceSink {
 public:
  const std::thread::id caller = std::this_thread::get_id();
  void OnEvent(const plan::TraceEvent& event) override {
    ASSERT_EQ(std::this_thread::get_id(), caller);
    events.push_back(event);
  }

  [[nodiscard]] bool Has(std::string_view phase, std::string_view rule,
                         std::string_view reason) const {
    return std::ranges::any_of(events, [&](const auto& event) {
      return event.phase == phase && event.rule == rule && event.reason == reason;
    });
  }

  const plan::TraceNode* SnapshotNode(uint64_t id) const {
    for (const auto& event : events) {
      if (event.node_id == id && event.node.has_value()) {
        return &*event.node;
      }
    }
    return nullptr;
  }

  const plan::TraceNode* StepInput(int step, uint64_t attempt = 1) const {
    const auto found = std::ranges::find_if(events, [&](const auto& event) {
      return event.phase == "logical" && event.step == step && event.attempt_id == attempt &&
             event.before != 0;
    });
    return found == events.end() ? nullptr : SnapshotNode(found->before);
  }

  std::vector<plan::TraceEvent> events;
};

int64_t TraceValue(const plan::TraceEvent& event, std::string_view key) {
  const auto found = std::ranges::find(event.evidence, key, &plan::TraceNumber::key);
  return found == event.evidence.end() ? -1 : found->value;
}

TEST(MemoryFallbackTest, TraceSeparatesSpeculationAndLogicalRetries) {
  SessionTrace sink;
  plan::PlannerTrace trace(sink);
  trace.Start();
  trace.BeginAttempt();
  plan::LogicalPlan logical;
  logical.root = std::make_shared<const plan::LogicalNode>(plan::RowCountNode{});
  plan::LogicalPlan saved;
  saved.root = std::make_shared<const plan::LogicalNode>(plan::RowCountNode{});
  const auto run = [&](const plan::LogicalPlan& chosen,
                       MemoryRetryFlags flags) -> arrow::Result<int> {
    auto* const used = flags.speculative;
    if (&chosen == &saved) {
      return 1;
    }
    if (used != nullptr) {
      used->store(true);
    }
    return arrow::Status::OutOfMemory("private error detail");
  };
  const auto replan = [&trace] -> arrow::Result<plan::LogicalPlan> {
    trace.BeginAttempt();
    return arrow::Status::IOError("private path");
  };
  const auto result = RunWithMemoryFallback(logical, saved, run, replan, &trace);
  trace.Finish(result.ok());
  ASSERT_TRUE(result.ok()) << result.status();
  EXPECT_TRUE(sink.Has("execution", "retry", "disable_speculation"));
  EXPECT_TRUE(sink.Has("execution", "replan", "replan_error"));
  EXPECT_TRUE(sink.Has("execution", "retry", "saved_plan"));
  std::vector<uint64_t> runs;
  for (const auto& event : sink.events) {
    EXPECT_FALSE(event.reason.contains("private"));
    if (event.phase == "execution" && event.rule == "run" && event.reason != "begin") {
      EXPECT_EQ(event.attempt_id, 1U);
      runs.push_back(event.run_id);
      EXPECT_EQ(event.outcome,
                event.run_id == 3 ? plan::TraceOutcome::kApplied : plan::TraceOutcome::kFailed);
    }
  }
  EXPECT_EQ(runs, (std::vector<uint64_t>{1, 2, 3}));
  const auto rejected = std::ranges::find(sink.events, "superseded", &plan::TraceEvent::reason);
  ASSERT_NE(rejected, sink.events.end());
  EXPECT_EQ(rejected->attempt_id, 2U);
  EXPECT_EQ(rejected->run_id, 0U);
  EXPECT_EQ(sink.events.back().attempt_id, 1U);
  EXPECT_EQ(TraceValue(sink.events.back(), "attempts"), 2);
}

TEST(MemoryFallbackTest, UnionRangeRetryKeepsOtherChoicesAndResetsTheirFlags) {
  const plan::LogicalPlan logical;
  int runs = 0;
  const auto run = [&](const plan::LogicalPlan&, MemoryRetryFlags flags) -> arrow::Result<int> {
    ++runs;
    EXPECT_EQ(flags.union_range_filter != nullptr, runs == 1);
    for (auto* flag : {flags.unused_key_filter, flags.hashed_bitmap, flags.speculative}) {
      EXPECT_NE(flag, nullptr);
      if (flag != nullptr) {
        EXPECT_FALSE(flag->load());
        flag->store(runs == 1);
      }
    }
    if (flags.union_range_filter != nullptr) {
      flags.union_range_filter->store(true);
    }
    return arrow::Status::OutOfMemory("probe allocation");
  };
  const auto result = RunWithMemoryFallback(logical, {}, run);
  EXPECT_TRUE(result.status().IsOutOfMemory());
  EXPECT_EQ(runs, 2);
}

TEST(MemoryFallbackTest, RestoresUnusedFiltersBeforeDisablingBitmapOrRangePruning) {
  SessionTrace sink;
  plan::PlannerTrace trace(sink);
  trace.Start();
  trace.BeginAttempt();
  plan::LogicalPlan logical;
  logical.root = std::make_shared<const plan::LogicalNode>(plan::RowCountNode{});
  int runs = 0;
  const auto run = [&](const plan::LogicalPlan& chosen,
                       MemoryRetryFlags flags) -> arrow::Result<int> {
    EXPECT_EQ(&chosen, &logical);
    ++runs;
    EXPECT_EQ(flags.unused_key_filter != nullptr, runs == 1);
    EXPECT_NE(flags.hashed_bitmap, nullptr);
    EXPECT_NE(flags.speculative, nullptr);
    if (flags.unused_key_filter != nullptr && flags.hashed_bitmap != nullptr &&
        flags.speculative != nullptr) {
      flags.unused_key_filter->store(true);
      flags.hashed_bitmap->store(true);
      flags.speculative->store(true);
      return arrow::Status::OutOfMemory("retained exact keys");
    }
    // A failure unrelated to speculation on the second run must not inherit either flag.
    if (flags.hashed_bitmap != nullptr && flags.speculative != nullptr) {
      EXPECT_FALSE(flags.hashed_bitmap->load());
      EXPECT_FALSE(flags.speculative->load());
    }
    return arrow::Status::OutOfMemory("unrelated allocation");
  };
  const auto result = RunWithMemoryFallback(logical, {}, run, nullptr, &trace);
  trace.Finish(result.ok());
  EXPECT_TRUE(result.status().IsOutOfMemory());
  EXPECT_EQ(runs, 2);
  EXPECT_TRUE(sink.Has("execution", "retry", "restore_unused_key_filter"));
  EXPECT_FALSE(sink.Has("execution", "retry", "disable_hashed_bitmap"));
  EXPECT_FALSE(sink.Has("execution", "retry", "disable_speculation"));
}

TEST(MemoryFallbackTest, DropsHashedBitmapBeforeOtherSpeculation) {
  for (const bool needs_conservative : {false, true}) {
    SessionTrace sink;
    plan::PlannerTrace trace(sink);
    trace.Start();
    trace.BeginAttempt();
    plan::LogicalPlan logical;
    logical.root = std::make_shared<const plan::LogicalNode>(plan::RowCountNode{});
    int runs = 0;
    const auto run = [&](const plan::LogicalPlan& chosen,
                         MemoryRetryFlags flags) -> arrow::Result<int> {
      EXPECT_EQ(&chosen, &logical);
      ++runs;
      EXPECT_EQ(flags.hashed_bitmap != nullptr, runs == 1);
      EXPECT_EQ(flags.speculative != nullptr, runs <= 2);
      if (flags.speculative != nullptr) {
        EXPECT_FALSE(flags.speculative->load());
        flags.speculative->store(true);
      }
      if (flags.hashed_bitmap != nullptr) {
        flags.hashed_bitmap->store(true);
        return arrow::Status::OutOfMemory("bitmap retained");
      }
      if (needs_conservative && flags.speculative != nullptr) {
        return arrow::Status::OutOfMemory("other speculation retained");
      }
      return runs;
    };
    const auto result = RunWithMemoryFallback(logical, {}, run, nullptr, &trace);
    trace.Finish(result.ok());
    ASSERT_TRUE(result.ok()) << result.status();
    EXPECT_EQ(*result, needs_conservative ? 3 : 2);
    EXPECT_TRUE(sink.Has("execution", "retry", "disable_hashed_bitmap"));
    EXPECT_EQ(sink.Has("execution", "retry", "disable_speculation"), needs_conservative);
  }
}

TEST(MemoryFallbackTest, BitmapRetryDoesNotReuseSpeculationFromTheFailedRun) {
  const plan::LogicalPlan logical;
  int runs = 0;
  const auto run = [&](const plan::LogicalPlan&, MemoryRetryFlags flags) -> arrow::Result<int> {
    ++runs;
    if (flags.hashed_bitmap != nullptr && flags.speculative != nullptr) {
      flags.hashed_bitmap->store(true);
      flags.speculative->store(true);
    }
    return arrow::Status::OutOfMemory("unrelated allocation");
  };
  const auto result = RunWithMemoryFallback(logical, {}, run);
  EXPECT_TRUE(result.status().IsOutOfMemory());
  EXPECT_EQ(runs, 2);
}

TEST(MemoryFallbackTest, ReleasesPendingProbeOutputBeforeRetryingAParentAllocation) {
  constexpr int64_t kLimit = 128;
  exec::MemoryBudget backend(kLimit);
  exec::MemoryBudget budget(std::nullopt, &backend);
  plan::LogicalPlan logical;
  plan::LogicalPlan fallback;
  fallback.root = std::make_shared<const plan::LogicalNode>(plan::RowCountNode{});
  std::vector<bool> lookahead;
  auto run = [&](const plan::LogicalPlan& chosen,
                 MemoryRetryFlags flags) -> arrow::Result<std::unique_ptr<arrow::Buffer>> {
    auto* const used = flags.speculative;
    EXPECT_EQ(&chosen, &logical);
    EXPECT_EQ(budget.bytes_allocated(), 0);
    lookahead.push_back(used != nullptr);
    std::unique_ptr<arrow::Buffer> queued;
    if (used != nullptr) {
      EXPECT_FALSE(used->load());
      ARROW_ASSIGN_OR_RAISE(queued, arrow::AllocateBuffer(kLimit / 2, &budget));
      used->store(true);
    }
    // The backend refuses the parent buffer until the previous attempt's queued output goes.
    return arrow::AllocateBuffer(kLimit, &budget);
  };
  const auto result = RunWithMemoryFallback(logical, fallback, run);
  ASSERT_TRUE(result.ok()) << result.status();
  EXPECT_EQ((*result)->size(), kLimit);
  EXPECT_EQ(lookahead, (std::vector<bool>{true, false}));
}

TEST(MemoryFallbackTest, OnlyRetriesUsedProbeLookaheadOnAnAllocationFailure) {
  const plan::LogicalPlan logical;
  const plan::LogicalPlan fallback;
  for (bool used_wave : {true, false}) {
    int attempts = 0;
    const auto error = used_wave ? arrow::Status::Invalid("bad input")
                                 : arrow::Status::OutOfMemory("input does not fit");
    auto run = [&](const plan::LogicalPlan&, MemoryRetryFlags flags) -> arrow::Result<int> {
      auto* const used = flags.speculative;
      ++attempts;
      if (used != nullptr) {
        used->store(used_wave);
      }
      return error;
    };
    const auto result = RunWithMemoryFallback(logical, fallback, run);
    EXPECT_EQ(result.status(), error);
    EXPECT_EQ(attempts, 1);
  }
}

TEST(MemoryFallbackTest, RunsThePlanFallbackWhenTheSerialProbeAlsoExceedsTheBudget) {
  const plan::LogicalPlan logical;
  plan::LogicalPlan fallback;
  fallback.root = std::make_shared<const plan::LogicalNode>(plan::RowCountNode{});
  std::vector<bool> primary_attempts;
  std::vector<bool> fallback_attempts;
  auto run = [&](const plan::LogicalPlan& chosen, MemoryRetryFlags flags) -> arrow::Result<int> {
    auto* const used = flags.speculative;
    const bool primary = &chosen == &logical;
    (primary ? primary_attempts : fallback_attempts).push_back(used != nullptr);
    if (used != nullptr) {
      used->store(true);
    }
    if (primary || used != nullptr) {
      return arrow::Status::OutOfMemory("insufficient budget");
    }
    return 1;
  };
  const auto result = RunWithMemoryFallback(logical, fallback, run);
  ASSERT_TRUE(result.ok()) << result.status();
  EXPECT_EQ(*result, 1);
  EXPECT_EQ(primary_attempts, (std::vector<bool>{true, false}));
  EXPECT_EQ(fallback_attempts, (std::vector<bool>{true, false}));
}

TEST(MemoryFallbackTest, FailedReplanPreservesTheSavedRetryOrOriginalFailure) {
  const plan::LogicalPlan logical;
  const auto oom = arrow::Status::OutOfMemory("the execution exceeded its budget");
  const auto replan = [] -> arrow::Result<plan::LogicalPlan> {
    return arrow::Status::IOError("could not reopen the input");
  };
  for (const bool saved : {false, true}) {
    plan::LogicalPlan fallback;
    if (saved) {
      fallback.root = std::make_shared<const plan::LogicalNode>(plan::RowCountNode{});
    }
    int attempts = 0;
    const auto run = [&](const plan::LogicalPlan& chosen, MemoryRetryFlags) -> arrow::Result<int> {
      ++attempts;
      if (&chosen == &fallback) {
        return 1;
      }
      return oom;
    };
    const auto result = RunWithMemoryFallback(logical, fallback, run, replan);
    if (saved) {
      ASSERT_TRUE(result.ok()) << result.status();
      EXPECT_EQ(*result, 1);
    } else {
      EXPECT_EQ(result.status(), oom);
    }
    EXPECT_EQ(attempts, saved ? 2 : 1);

    // A user stop during the rebind must supersede both the OOM and any saved retry.
    attempts = 0;
    const auto cancel = [] -> arrow::Result<plan::LogicalPlan> {
      return arrow::Status::Cancelled("planning stopped");
    };
    const auto stopped = RunWithMemoryFallback(logical, fallback, run, cancel);
    EXPECT_TRUE(stopped.status().IsCancelled()) << stopped.status();
    EXPECT_EQ(attempts, 1);
  }
}

class SessionTest : public ::testing::Test {
 protected:
  void SetUp() override {
    dir_ = fs::path(::testing::TempDir()) / "antb1_engine" /
           ::testing::UnitTest::GetInstance()->current_test_info()->name();
    fs::remove_all(dir_);
    fs::create_directories(dir_);
    path_ = (dir_ / "t.parquet").string();
    arrow::Int16Builder a;
    arrow::UInt16Builder d;
    for (int16_t i = 0; i < 10; ++i) {
      ASSERT_TRUE(a.Append(i).ok());
      ASSERT_TRUE(d.Append(19000).ok());
    }
    auto table = arrow::Table::Make(arrow::schema({arrow::field("AdvEngineID", arrow::int16()),
                                                   arrow::field("EventDate", arrow::uint16())}),
                                    {a.Finish().ValueOrDie(), d.Finish().ValueOrDie()});
    auto out = arrow::io::FileOutputStream::Open(path_).ValueOrDie();
    ASSERT_TRUE(parquet::arrow::WriteTable(*table, arrow::default_memory_pool(), out, 4).ok());
    ASSERT_TRUE(out->Close().ok());
  }
  void TearDown() override { fs::remove_all(dir_); }

  fs::path dir_;
  std::string path_;
};

class PreviewLog final : public DebugListener {
 public:
  bool OnStep(const plan::TraceEvent& step, const Json& document) override {
    if (step.phase == "logical" && step.step == 0) {
      initial_event = last_event;
    }
    if (step.phase == "physical") {
      physical.push_back(step.step);
      if (step.step == 6) {
        operators = document.Dump();
      }
      return step.step != stop;
    }
    return true;
  }
  void OnEvent(const plan::TraceEvent& event) override {
    last_event = event.rule;
    if (event.run_id != 0) {
      ran = true;
    }
  }
  void OnSetting(const KnobEvaluation& setting) override {
    if (setting.run != 0 && setting.outcome == KnobOutcome::kUnread) {
      pending = true;
    }
  }

  int stop = -1;
  bool ran = false;
  bool pending = false;
  std::string_view last_event;
  std::string_view initial_event;
  std::vector<int> physical;
  std::string operators;
};

TEST_F(SessionTest, DebugStopsAtPhysicalConstructionAndLeavesSessionUsable) {
  const auto session = Session::Make().ValueOrDie();
  ASSERT_TRUE(session->RegisterParquet("t", {path_}).ok());
  constexpr std::string_view kSql = "SELECT AdvEngineID FROM t";
  for (const int step : {1, 6, 7}) {
    PreviewLog preview;
    preview.stop = step;
    EXPECT_TRUE(session->DebugPlan(kSql, preview).IsCancelled());
    ASSERT_FALSE(preview.physical.empty());
    EXPECT_EQ(preview.physical.back(), step);
    EXPECT_FALSE(preview.ran);
  }
  PreviewLog preview;
  ASSERT_TRUE(session->DebugPlan(kSql, preview).ok());
  EXPECT_EQ(preview.physical, (std::vector<int>{1, 2, 3, 4, 5, 6, 7}));
  EXPECT_FALSE(preview.ran);
  EXPECT_EQ(preview.operators,
            session->ExplainJson(kSql, ExplainMode::kPhysical).ValueOrDie().Dump());
  EXPECT_EQ(session->Execute(kSql).ValueOrDie().table->num_rows(), 10);
}

class ProbeRowFilterTest : public SessionTest {
 protected:
  static constexpr std::string_view kCount = "SELECT COUNT(*) FROM probe";
  static constexpr std::string_view kOne = "SELECT p.k FROM probe p JOIN dim d ON p.k = d.k";
  static constexpr std::string_view kPair =
      "SELECT p.k FROM probe p JOIN dim d ON p.k = d.k UNION ALL "
      "SELECT q.k FROM probe q JOIN dim x ON q.k = x.k";

  void SetUp() override {
    ASSERT_NO_FATAL_FAILURE(SessionTest::SetUp());
    const auto write = [&](const std::string& name, const std::vector<int64_t>& keys) {
      arrow::Int64Builder builder;
      ASSERT_TRUE(builder.AppendValues(keys).ok());
      const auto table = arrow::Table::Make(arrow::schema({arrow::field("k", arrow::int64())}),
                                            {builder.Finish().ValueOrDie()});
      const auto file = arrow::io::FileOutputStream::Open((dir_ / name).string()).ValueOrDie();
      ASSERT_TRUE(parquet::arrow::WriteTable(*table, arrow::default_memory_pool(), file, 256).ok());
      ASSERT_TRUE(file->Close().ok());
    };
    // The wide key span requires a hashed build. The first probe part has one match
    // and many misses for D1. The second lies outside the build interval for D2.
    std::vector<int64_t> probe;
    probe.reserve(512);
    for (int64_t row = 0; row < 512; ++row) {
      probe.push_back(row < 256 ? row : row + 2'000'000'000);
    }
    ASSERT_NO_FATAL_FAILURE(write("probe.parquet", probe));
    ASSERT_NO_FATAL_FAILURE(write("dim.parquet", {0, 1'000'000'000}));
  }

  std::unique_ptr<Session> Open(std::vector<std::string> knobs = {}, bool strict = false) const {
    return OpenWithOptions({.knobs = std::move(knobs), .knobs_strict = strict});
  }

  std::unique_ptr<Session> OpenWithOptions(SessionOptions options) const {
    auto session = Session::Make(std::move(options)).ValueOrDie();
    for (const std::string name : {"probe", "dim"}) {
      EXPECT_TRUE(session->RegisterParquet(name, {(dir_ / (name + ".parquet")).string()}).ok());
    }
    return session;
  }

  // Use exactly the selectors a caller can copy from EXPLAIN.
  static std::vector<std::string> Selectors(std::string_view text, std::string_view kind) {
    std::vector<std::string> result;
    constexpr std::string_view kPrefix = "[address=";
    const auto marker = std::format("{}{}:v1:", kPrefix, kind);
    for (auto at = text.find(marker); at != std::string_view::npos; at = text.find(marker)) {
      text.remove_prefix(at + kPrefix.size());
      result.emplace_back(text.substr(0, text.find(']')));
    }
    return result;
  }

  static int64_t Metric(const exec::ProfileNode& node, std::string_view name) {
    int64_t total = 0;
    for (const auto& metric : node.metrics()) {
      if (metric.name == name) {
        total += metric.value;
      }
    }
    for (const auto* input : node.children()) {
      total += Metric(*input, name);
    }
    return total;
  }

  static void CheckFilter(const exec::ProfileNode& input, bool enabled) {
    EXPECT_EQ(Metric(input, "key_filter"), enabled ? 1 : 0);
    EXPECT_EQ(Metric(input, "key_dropped") > 0, enabled);
    EXPECT_EQ(Metric(input, "key_exact_filter"), 0);
    EXPECT_EQ(Metric(input, "key_pruned"), 1);
  }

  void CheckMetadataCount(const KnobDescriptor& knob) const {
    const auto control = Open();
    SessionTrace initial;
    plan::PlannerTrace baseline(initial, {.plans = plan::TracePlans::kAll, .full = true});
    const auto result = control->Execute(kCount, nullptr, nullptr, &baseline);
    ASSERT_TRUE(result.ok()) << result.status();
    const auto answer = FormatResult(*result, OutputFormat::kJson).ValueOrDie();
    EXPECT_EQ(result->table->column(0)->GetScalar(0).ValueOrDie()->ToString(), "512");
    ASSERT_TRUE(initial.Has("rewrite", "metadata_count", "exact_count"));
    // The final tree has a RowCount, or an Aggregate over a pruned scan. Neither
    // is the Aggregate on which the rule makes its decision.
    const auto* input = initial.StepInput(5);
    ASSERT_NE(input, nullptr);
    ASSERT_TRUE(input->stable_id.starts_with("Aggregate:v1:"));
    const auto check = [&](const std::string& setting, bool enabled) {
      SCOPED_TRACE(setting);
      const auto session = Open({setting}, true);
      const auto verify = [&] {
        const auto& report = session->knob_report();
        EXPECT_FALSE(report.usage_error);
        EXPECT_FALSE(report.strict_failure);
        ASSERT_EQ(report.evaluations.size(), 1U);
        const auto& evaluation = report.evaluations.front();
        EXPECT_EQ(evaluation.id, knob.id);
        EXPECT_EQ(evaluation.site, "CountStarToRowCount");
        EXPECT_EQ(evaluation.setting, 0U);
        EXPECT_EQ(evaluation.run, 0U);
        EXPECT_EQ(evaluation.attempt, 1U);
        EXPECT_EQ(evaluation.trial, 0U);
        EXPECT_EQ(evaluation.local, setting.contains('@'));
        EXPECT_EQ(evaluation.outcome, KnobOutcome::kApplied);
        EXPECT_TRUE(evaluation.retained);
      };
      SessionTrace sink;
      plan::PlannerTrace trace(sink, {.plans = plan::TracePlans::kAll, .full = true});
      const auto logical = session->Explain(kCount, &trace, true);
      ASSERT_TRUE(logical.ok()) << logical.status();
      EXPECT_TRUE(logical->contains(enabled ? "RowCount table=probe" : "Aggregate COUNT(*)"));
      ASSERT_NE(sink.StepInput(5), nullptr);
      EXPECT_EQ(sink.StepInput(5)->stable_id, input->stable_id);
      EXPECT_EQ(sink.Has("rewrite", "metadata_count", "exact_count"), enabled);
      EXPECT_EQ(sink.Has("rewrite", "metadata_count", "knob_disabled"), !enabled);
      verify();
      const auto physical = session->ExplainPhysical(kCount);
      ASSERT_TRUE(physical.ok()) << physical.status();
      EXPECT_TRUE(physical->contains(enabled ? "RowCount" : "PartAggregate")) << *physical;
      verify();
      const auto actual = session->Execute(kCount);
      ASSERT_TRUE(actual.ok()) << actual.status();
      EXPECT_EQ(FormatResult(*actual, OutputFormat::kJson).ValueOrDie(), answer);
      verify();
      const auto profile = session->ExplainAnalyze(kCount);
      ASSERT_TRUE(profile.ok()) << profile.status();
      EXPECT_EQ(profile->root->name(), enabled ? "RowCount" : "PartAggregate");
      EXPECT_EQ(Metric(*profile->root, "parts"), enabled ? 0 : 2);
      verify();
    };
    const std::string name(knob.name);
    check(name + "=auto", true);
    check(name + "=off", false);
    check(name + "@" + input->stable_id + "=auto", true);
    check(name + "@" + input->stable_id + "=off", false);
  }

  void CheckSharedSubplans(const KnobDescriptor& knob) const {
    // Cross the real sharing threshold with a single repeated buffer. Part statistics
    // prune all but the last group, keeping the actual scan tiny even under sanitizers.
    constexpr int64_t kRows = 100'000;
    arrow::ArrayVector chunks(
        100, arrow::MakeArrayFromScalar(arrow::Int64Scalar(-1), kRows).ValueOrDie());
    chunks.push_back(arrow::MakeArrayFromScalar(arrow::Int64Scalar(7), 3).ValueOrDie());
    const auto table =
        arrow::Table::Make(arrow::schema({arrow::field("k", arrow::int64())}),
                           {std::make_shared<arrow::ChunkedArray>(std::move(chunks))});
    const auto path = (dir_ / "groups.parquet").string();
    const auto out = arrow::io::FileOutputStream::Open(path).ValueOrDie();
    ASSERT_TRUE(parquet::arrow::WriteTable(*table, arrow::default_memory_pool(), out, kRows).ok());
    ASSERT_TRUE(out->Close().ok());
    constexpr std::string_view kSql =
        "WITH g AS (SELECT k, COUNT(*) AS n FROM facts WHERE k>0 GROUP BY k) "
        "SELECT n FROM g UNION ALL SELECT n FROM g UNION ALL "
        "SELECT p.k FROM probe p JOIN dim d ON p.k=d.k";
    const auto control = Open();
    ASSERT_TRUE(control->RegisterParquet("facts", {path}).ok());
    const auto logical = control->Explain(kSql, nullptr, true).ValueOrDie();
    const auto baseline = control->Execute(kSql);
    ASSERT_TRUE(baseline.ok()) << baseline.status();
    const auto answer = FormatResult(*baseline, OutputFormat::kJson).ValueOrDie();
    const auto normal = control->ExplainAnalyze(kSql);
    ASSERT_TRUE(normal.ok()) << normal.status();
    EXPECT_EQ(Metric(*normal->root, "shared_rows"), 1);
    const auto single = Open({std::string(knob.name) + "=off"}, true);
    ASSERT_TRUE(single->RegisterParquet("facts", {path}).ok());
    PreviewLog preview;
    ASSERT_TRUE(single->DebugPlan(kSql, preview).ok());
    EXPECT_FALSE(preview.ran);
    EXPECT_NE(preview.operators,
              single->ExplainJson(kSql, ExplainMode::kPhysical).ValueOrDie().Dump());
    EXPECT_EQ(preview.operators.find("Shared"), std::string::npos);
    const auto independent = single->ExplainAnalyze(kSql);
    ASSERT_TRUE(independent.ok()) << independent.status();
    EXPECT_EQ(Metric(*independent->root, "shared_rows"), 0);
    const auto recomputed = single->Execute(kSql);
    ASSERT_TRUE(recomputed.ok()) << recomputed.status();
    EXPECT_EQ(FormatResult(*recomputed, OutputFormat::kJson).ValueOrDie(), answer);
    for (const bool share : {true, false}) {
      for (const bool filter : {true, false}) {
        SCOPED_TRACE(std::format("share={} filter={}", share, filter));
        auto session = Open({filter ? "probe_row_filter=auto" : "probe_row_filter=off",
                             std::string(knob.name) + (share ? "=auto" : "=off")},
                            true);
        ASSERT_TRUE(session->RegisterParquet("facts", {path}).ok());
        EXPECT_EQ(session->Explain(kSql, nullptr, true).ValueOrDie(), logical);
        const auto verify = [&] {
          const auto& report = session->knob_report();
          ASSERT_EQ(report.evaluations.size(), 2U);
          EXPECT_EQ(report.evaluations[0].id, knob.id);
          EXPECT_EQ(report.evaluations[0].setting, 1U);
          EXPECT_EQ(report.evaluations[1].id, KnobId::kProbeRowFilter);
          for (const auto& evaluation : report.evaluations) {
            EXPECT_EQ(evaluation.run, 1U);
            EXPECT_TRUE(evaluation.retained);
            EXPECT_EQ(evaluation.outcome, KnobOutcome::kApplied);
          }
        };
        const auto result = session->Execute(kSql);
        ASSERT_TRUE(result.ok()) << result.status();
        EXPECT_EQ(FormatResult(*result, OutputFormat::kJson).ValueOrDie(), answer);
        verify();
        SessionTrace sink;
        plan::PlannerTrace trace(sink);
        const auto profile = session->ExplainAnalyze(kSql, &trace);
        ASSERT_TRUE(profile.ok()) << profile.status();
        verify();
        EXPECT_EQ(Metric(*profile->root, "shared_rows"), share ? 1 : 0);
        EXPECT_EQ(Metric(*profile->root, "key_filter"), filter ? 1 : 0);
        EXPECT_EQ(sink.Has("physical", "materialize", "knob_disabled"), !share);
        // The next drain has the same settings but no viable producer.
        EXPECT_TRUE(session->Execute(kOne).status().IsInvalid());
        EXPECT_TRUE(session->knob_report().strict_failure);
        ASSERT_EQ(session->knob_report().evaluations.size(), 2U);
        EXPECT_EQ(session->knob_report().evaluations[0].outcome, KnobOutcome::kUnread);
      }
    }
  }
};

TEST_F(ProbeRowFilterTest, SerialProbeReportsAnUnusedFilterSeparatelyFromRangePruning) {
  const auto session = OpenWithOptions({.threads = 1, .memory_limit = 16 * 1024 * 1024});
  SessionTrace sink;
  plan::PlannerTrace trace(sink);
  const auto profile = session->ExplainAnalyze(
      "SELECT p.k FROM (SELECT k FROM probe UNION ALL SELECT k FROM probe) p "
      "JOIN dim d ON p.k = d.k",
      &trace);
  ASSERT_TRUE(profile.ok()) << profile.status();
  EXPECT_EQ(profile->rows, 2);
  EXPECT_TRUE(sink.Has("runtime", "key_filter_build", "no_consumer"));
  EXPECT_TRUE(sink.Has("runtime", "key_scan", "unpublished"));
  EXPECT_TRUE(std::ranges::any_of(sink.events, [](const auto& event) {
    return event.rule == "speculation" && TraceValue(event, "unused_key_filter") == 1 &&
           TraceValue(event, "union_range_filter") == 0 &&
           TraceValue(event, "range_only_filter") == 0;
  }));
  EXPECT_FALSE(FormatProfile(*profile, ProfileFormat::kJson).contains("key_filter_build_ns"));
}

TEST_F(ProbeRowFilterTest, SerialUnionReadsTheDirectIndexAndKeepsTheUnusedBloomRetry) {
  const auto session = OpenWithOptions({.threads = 1, .memory_limit = 16 * 1024 * 1024});
  SessionTrace sink;
  plan::PlannerTrace trace(sink);
  // Restrict the dimension to one key so the join builds a direct index.
  const auto profile = session->ExplainAnalyze(
      "SELECT p.k FROM (SELECT k FROM probe UNION ALL SELECT k FROM probe) p "
      "JOIN (SELECT k FROM dim WHERE k < 10) d ON p.k = d.k",
      &trace);
  ASSERT_TRUE(profile.ok()) << profile.status();
  EXPECT_EQ(profile->rows, 2);
  EXPECT_TRUE(sink.Has("runtime", "key_filter_build", "direct_range"));
  for (const auto* reason : {"dense_range", "skip_part"}) {
    EXPECT_EQ(std::ranges::count_if(sink.events,
                                    [&](const auto& event) {
                                      return event.phase == "runtime" && event.rule == "key_scan" &&
                                             event.reason == reason &&
                                             event.outcome == plan::TraceOutcome::kApplied &&
                                             TraceValue(event, "union_probe") == 1 &&
                                             TraceValue(event, "column") == 0 &&
                                             TraceValue(event, "occurrences") == 1;
                                    }),
              2)
        << reason;
  }
  EXPECT_FALSE(sink.Has("runtime", "key_scan", "unpublished"));
  EXPECT_TRUE(std::ranges::any_of(sink.events, [](const auto& event) {
    return event.rule == "speculation" && TraceValue(event, "unused_key_filter") == 1 &&
           TraceValue(event, "union_range_filter") == 1 &&
           TraceValue(event, "range_only_filter") == 0;
  }));
  EXPECT_FALSE(FormatProfile(*profile, ProfileFormat::kJson).contains("key_filter_build_ns"));
  EXPECT_EQ(Metric(*profile->root, "key_filter"), 2);
  EXPECT_EQ(Metric(*profile->root, "key_pruned"), 2);
}

TEST_F(ProbeRowFilterTest, EmptySerialBuildDoesNotArmAFilterRetry) {
  const auto session = OpenWithOptions({.threads = 1, .memory_limit = 16 * 1024 * 1024});
  SessionTrace sink;
  plan::PlannerTrace trace(sink);
  const auto profile = session->ExplainAnalyze(
      "SELECT p.k,d.k AS matched FROM (SELECT k FROM probe UNION ALL SELECT k FROM probe) p "
      "LEFT JOIN (SELECT k FROM dim WHERE k < 0) d ON p.k = d.k",
      &trace);
  ASSERT_TRUE(profile.ok()) << profile.status();
  EXPECT_EQ(profile->rows, 1024);
  EXPECT_TRUE(sink.Has("runtime", "key_filter_build", "no_consumer"));
  EXPECT_TRUE(std::ranges::any_of(sink.events, [](const auto& event) {
    return event.rule == "speculation" && TraceValue(event, "unused_key_filter") == 0;
  }));
}

TEST_F(ProbeRowFilterTest, PushedPredicateBlocksTheGroupedProbeFilter) {
  const auto session = Open();
  SessionTrace sink;
  plan::PlannerTrace trace(sink);
  const auto profile = session->ExplainAnalyze(
      "SELECT g.k,g.n FROM (SELECT k, COUNT(*) AS n FROM probe WHERE k < 128 GROUP BY k) g "
      "JOIN dim d ON g.k = d.k",
      &trace);
  ASSERT_TRUE(profile.ok()) << profile.status();
  EXPECT_EQ(profile->rows, 1);
  EXPECT_TRUE(sink.Has("physical", "group_filter", "pushed_predicates"));
  EXPECT_TRUE(sink.Has("runtime", "key_filter_build", "no_consumer"));
  EXPECT_FALSE(FormatProfile(*profile, ProfileFormat::kJson).contains("key_filter_build_ns"));
}

TEST_F(ProbeRowFilterTest, RollupFallbackCountAppearsOnTheRenderedPlan) {
  const auto session = Open();
  const auto stmt = sql::Parse(
      "SELECT d.topic,d.shade,AVG(p.k) FROM probe p JOIN "
      "(SELECT k,CASE WHEN k=0 THEN 'tree' ELSE 'sky' END AS topic,"
      "CASE WHEN k=0 THEN 'green' ELSE 'blue' END AS shade FROM dim) d ON p.k=d.k "
      "GROUP BY ROLLUP(d.topic,d.shade) ORDER BY d.topic,d.shade");
  ASSERT_TRUE(stmt.has_value());
  const auto bound = plan::Bind(*stmt, session->catalog(), {});
  ASSERT_TRUE(bound.ok()) << bound.status();
  exec::MemoryBudget budget(std::nullopt);
  QueryProfile profile{.root = std::make_shared<exec::ProfileNode>()};
  auto op = exec::BuildPhysicalPlan(*bound, profile.root.get());
  ASSERT_TRUE(op.ok()) << op.status();
  ASSERT_EQ(Metric(*profile.root, "tuple_group_key_columns"), 2);

  // A budget without a retry boundary selects the ordinary rollup. The renderer shows
  // that plan in place of the encoded one, so inspect the displayed metrics.
  const auto rows = exec::Drain(**op, {.pool = &budget, .budget = &budget});
  ASSERT_TRUE(rows.ok()) << rows.status();
  EXPECT_TRUE(FormatProfile(profile, ProfileFormat::kText).contains("tuple_group_key_fallbacks=1"));
  EXPECT_TRUE(
      FormatProfile(profile, ProfileFormat::kJson).contains(R"("tuple_group_key_fallbacks":1)"));
}

TEST_F(ProbeRowFilterTest, RenderingTheBoundTreeDoesNotEmitStorageEvidence) {
  const auto session = Open();
  PreviewLog preview;
  constexpr std::string_view kSql =
      "SELECT d.k, SUM(p.k) FROM probe p JOIN dim d ON p.k = d.k GROUP BY d.k";
  ASSERT_TRUE(session->DebugPlan(kSql, preview).ok());
  // EXPLAIN's extra placement analysis would read Parquet statistics between
  // the initial trace event and the first pause, before any pass has run.
  EXPECT_EQ(preview.initial_event, "initial");
}

TEST_F(ProbeRowFilterTest, PreviewLeavesRuntimeValidationPending) {
  const auto session = Open({"probe_row_filter=off"}, true);
  PreviewLog preview;
  ASSERT_TRUE(session->DebugPlan(kOne, preview).ok());
  EXPECT_TRUE(preview.pending);
  EXPECT_FALSE(preview.ran);
  EXPECT_NE(preview.operators.find("HashBuild"), std::string::npos);
  const auto& report = session->knob_report();
  ASSERT_EQ(report.evaluations.size(), 1U);
  EXPECT_FALSE(report.evaluations.front().retained);
  EXPECT_EQ(report.evaluations.front().outcome, KnobOutcome::kUnread);
}

TEST_F(ProbeRowFilterTest, ReplacingKnobsPreservesTheSessionAndCommitsOnlyValidSettings) {
  const auto session = Open();
  const auto first = session->Execute(kCount);
  ASSERT_TRUE(first.ok()) << first.status();
  const std::vector<std::string> settings{"metadata_count=off"};
  ASSERT_TRUE(session->SetKnobs(settings, true).ok());
  EXPECT_TRUE(session->Explain(kCount).ValueOrDie().contains("Aggregate COUNT(*)"));
  ASSERT_EQ(session->knob_report().evaluations.size(), 1U);

  const auto invalid = session->SetKnobs({"metadata_count=auto", "metadata_count=off"}, false);
  EXPECT_TRUE(invalid.IsInvalid());
  EXPECT_EQ(session->options().knobs, settings);
  EXPECT_TRUE(session->options().knobs_strict);
  ASSERT_EQ(session->knob_report().evaluations.size(), 1U);
  EXPECT_TRUE(session->Explain(kCount).ValueOrDie().contains("Aggregate COUNT(*)"));
  EXPECT_TRUE(session->Execute(kOne).status().IsInvalid());  // The strict setting is unused.

  ASSERT_TRUE(session->SetKnobs({}, false).ok());
  EXPECT_TRUE(session->knob_report().evaluations.empty());
  EXPECT_FALSE(session->knob_report().strict_failure);
  EXPECT_TRUE(session->Explain(kCount).ValueOrDie().contains("RowCount"));
  const auto last = session->Execute(kCount);
  ASSERT_TRUE(last.ok()) << last.status();
  EXPECT_EQ(first->memory, last->memory);
  EXPECT_TRUE(first->table->Equals(*last->table));
}

TEST_F(ProbeRowFilterTest, EachRegisteredKnobChangesWorkAndPreservesResultsAndSelectors) {
  const auto control = Open();
  const auto logical = control->Explain(kPair, nullptr, true).ValueOrDie();
  const auto joins = Selectors(logical, "Join");
  ASSERT_EQ(joins.size(), 2U) << logical;
  ASSERT_NE(joins[0], joins[1]);
  const auto split = joins[0].find('~');
  ASSERT_NE(split, std::string::npos);
  EXPECT_EQ(joins[0].substr(0, split), joins[1].substr(0, split));
  const auto baseline = control->Execute(kPair).ValueOrDie();
  ASSERT_EQ(baseline.table->num_rows(), 2);
  const auto answer = FormatResult(baseline, OutputFormat::kJson).ValueOrDie();
  SessionTrace sink;
  plan::PlannerTrace trace(sink);
  const auto measured = control->ExplainAnalyze(kPair, &trace);
  ASSERT_TRUE(measured.ok()) << measured.status();
  EXPECT_TRUE(sink.Has("runtime", "key_scan", "rows"));
  EXPECT_TRUE(sink.Has("runtime", "key_scan", "skip_part"));
  EXPECT_EQ(Metric(*measured->root, "key_filter"), 2);
  EXPECT_EQ(Metric(*measured->root, "key_pruned"), 2);

  ASSERT_FALSE(KnobRegistry().empty());
  for (const auto& knob : KnobRegistry()) {
    SCOPED_TRACE(knob.name);
    if (knob.id == KnobId::kMetadataCount) {
      CheckMetadataCount(knob);
      continue;
    }
    if (knob.id == KnobId::kSharedSubplans) {
      CheckSharedSubplans(knob);
      continue;
    }
    ASSERT_EQ(knob.id, KnobId::kProbeRowFilter) << "Add an execution witness for the new knob";
    const std::string name(KnobName(knob.id));
    const auto check = [&](const std::vector<std::string>& settings, bool first, bool second) {
      auto session = Open(settings, true);
      EXPECT_EQ(session->Explain(kPair, nullptr, true).ValueOrDie(), logical);
      const auto verify = [&] {
        const auto& report = session->knob_report();
        EXPECT_FALSE(report.usage_error);
        EXPECT_FALSE(report.strict_failure);
        ASSERT_EQ(report.evaluations.size(), settings.size());
        for (std::size_t i = 0; i < settings.size(); ++i) {
          const auto& evaluation = report.evaluations[i];
          EXPECT_EQ(evaluation.id, knob.id);
          EXPECT_EQ(evaluation.setting, i);
          EXPECT_EQ(evaluation.run, 1U);
          EXPECT_EQ(evaluation.local, settings[i].contains('@'));
          EXPECT_EQ(evaluation.outcome, KnobOutcome::kApplied);
          EXPECT_TRUE(evaluation.retained);
        }
      };
      // The unprofiled path must also consult and report each setting.
      const auto result = session->Execute(kPair);
      ASSERT_TRUE(result.ok()) << result.status();
      EXPECT_EQ(FormatResult(*result, OutputFormat::kJson).ValueOrDie(), answer);
      verify();
      const auto profile = session->ExplainAnalyze(kPair);
      ASSERT_TRUE(profile.ok()) << profile.status();
      verify();
      const auto branches = profile->root->children();
      ASSERT_EQ(branches.size(), 2U);
      CheckFilter(*branches[0], first);
      CheckFilter(*branches[1], second);
    };
    check({name + "=off"}, false, false);
    check({name + "@" + joins[0] + "=off"}, false, true);
    check({name + "=off", name + "@" + joins[0] + "=auto"}, true, false);
    check({name + "@" + joins[1] + "=off", name + "=auto"}, true, false);
  }
}

TEST_F(ProbeRowFilterTest, MetadataCountTargetsOneOccurrenceBeforeTheRewriteChangesItsSibling) {
  constexpr std::string_view kSql =
      "SELECT COUNT(*) FROM probe p UNION ALL SELECT COUNT(*) FROM probe q";
  SessionTrace sink;
  plan::PlannerTrace trace(sink, {.plans = plan::TracePlans::kAll, .full = true});
  const auto baseline = Open()->Execute(kSql, nullptr, nullptr, &trace);
  ASSERT_TRUE(baseline.ok()) << baseline.status();
  const auto answer = FormatResult(*baseline, OutputFormat::kJson).ValueOrDie();
  const auto* input = sink.StepInput(5);
  ASSERT_NE(input, nullptr);
  ASSERT_TRUE(input->stable_id.starts_with("UnionAll:v1:"));
  ASSERT_EQ(input->inputs.size(), 2U);
  const auto* left = sink.SnapshotNode(input->inputs[0]);
  const auto* right = sink.SnapshotNode(input->inputs[1]);
  ASSERT_NE(left, nullptr);
  ASSERT_NE(right, nullptr);
  ASSERT_TRUE(left->stable_id.starts_with("Aggregate:v1:"));
  ASSERT_EQ(left->stable_id, right->stable_id);
  const auto bare = "metadata_count@" + left->stable_id;
  const auto ambiguous = Open({bare + "=off"});
  const auto unchanged = ambiguous->ExplainAnalyze(kSql);
  ASSERT_TRUE(unchanged.ok()) << unchanged.status();
  EXPECT_EQ(Metric(*unchanged->root, "parts"), 0);
  ASSERT_EQ(ambiguous->knob_report().evaluations.size(), 1U);
  EXPECT_EQ(ambiguous->knob_report().evaluations[0].outcome, KnobOutcome::kAmbiguous);

  const auto check = [&](const std::vector<std::string>& settings, int first, int second) {
    const auto session = Open(settings, true);
    const auto result = session->Execute(kSql);
    ASSERT_TRUE(result.ok()) << result.status();
    EXPECT_EQ(FormatResult(*result, OutputFormat::kJson).ValueOrDie(), answer);
    const auto profile = session->ExplainAnalyze(kSql);
    ASSERT_TRUE(profile.ok()) << profile.status();
    const auto branches = profile->root->children();
    ASSERT_EQ(branches.size(), 2U);
    EXPECT_EQ(Metric(*branches[0], "parts"), first);
    EXPECT_EQ(Metric(*branches[1], "parts"), second);
    const auto& evaluations = session->knob_report().evaluations;
    ASSERT_EQ(evaluations.size(), settings.size());
    for (const auto& evaluation : evaluations) {
      EXPECT_EQ(evaluation.outcome, KnobOutcome::kApplied);
      EXPECT_TRUE(evaluation.retained);
    }
  };
  const auto qualified = bare + "~" + input->stable_id;
  check({qualified + "/1=off"}, 0, 2);
  check({"metadata_count=off", qualified + "/1=auto"}, 2, 0);
  check({qualified + "/0=auto", "metadata_count=off"}, 0, 2);

  // Only one occurrence survives in a standalone statement. Its local setting
  // shadows the global completely, so strict mode must flag the global.
  const auto strict = Open({"metadata_count=off", bare + "=auto"}, true);
  EXPECT_TRUE(strict->Explain(kCount).status().IsInvalid());
  const auto& report = strict->knob_report();
  EXPECT_TRUE(report.strict_failure);
  ASSERT_EQ(report.evaluations.size(), 2U);
  EXPECT_EQ(report.evaluations[0].outcome, KnobOutcome::kUnread);
  EXPECT_EQ(report.evaluations[1].outcome, KnobOutcome::kApplied);
}

TEST_F(ProbeRowFilterTest, MetadataCountCannotTargetAnArmRemovedBeforeStepFive) {
  constexpr std::string_view kSql =
      "SELECT n FROM (SELECT n, 1 AS tag FROM (SELECT COUNT(*) AS n FROM probe) p "
      "UNION ALL SELECT k, 2 AS tag FROM dim) u WHERE tag = 2";
  SessionTrace sink;
  plan::PlannerTrace trace(sink, {.plans = plan::TracePlans::kAll, .full = true});
  const auto baseline = Open()->Execute(kSql, nullptr, nullptr, &trace);
  ASSERT_TRUE(baseline.ok()) << baseline.status();
  ASSERT_TRUE(sink.Has("rewrite", "union_branch", "never_true"));
  ASSERT_NE(sink.StepInput(4), nullptr);
  ASSERT_NE(sink.StepInput(5), nullptr);
  EXPECT_NE(sink.StepInput(4)->stable_id, sink.StepInput(5)->stable_id);
  const auto removed = std::ranges::find_if(sink.events, [](const auto& event) {
    return event.node && event.node->stable_id.starts_with("Aggregate:v1:");
  });
  ASSERT_NE(removed, sink.events.end());
  const auto* aggregate = sink.SnapshotNode(removed->node_id);
  ASSERT_NE(aggregate, nullptr);
  const auto session = Open({"metadata_count@" + aggregate->stable_id + "=off"});
  const auto result = session->Execute(kSql);
  ASSERT_TRUE(result.ok()) << result.status();
  EXPECT_EQ(FormatResult(*result, OutputFormat::kJson).ValueOrDie(),
            FormatResult(*baseline, OutputFormat::kJson).ValueOrDie());
  const auto& report = session->knob_report();
  ASSERT_EQ(report.evaluations.size(), 1U);
  EXPECT_EQ(report.evaluations[0].outcome, KnobOutcome::kUnresolved);
  EXPECT_TRUE(report.evaluations[0].retained);
}

TEST_F(ProbeRowFilterTest, MetadataCountRemainsUnreadForAResolvedFilteredAggregate) {
  constexpr std::string_view kSql = "SELECT COUNT(*) FROM probe WHERE k = 1";
  SessionTrace sink;
  plan::PlannerTrace trace(sink, {.plans = plan::TracePlans::kAll, .full = true});
  const auto baseline = Open()->Explain(kSql, &trace);
  ASSERT_TRUE(baseline.ok()) << baseline.status();
  ASSERT_TRUE(sink.Has("rewrite", "metadata_count", "not_direct_scan"));
  const auto* input = sink.StepInput(5);
  ASSERT_NE(input, nullptr);
  ASSERT_TRUE(input->stable_id.starts_with("Aggregate:v1:"));
  const auto session = Open({"metadata_count@" + input->stable_id + "=auto"});
  const auto result = session->Execute(kSql);
  ASSERT_TRUE(result.ok()) << result.status();
  EXPECT_EQ(result->table->column(0)->GetScalar(0).ValueOrDie()->ToString(), "1");
  const auto& report = session->knob_report();
  ASSERT_EQ(report.evaluations.size(), 1U);
  EXPECT_EQ(report.evaluations[0].outcome, KnobOutcome::kUnread);
  EXPECT_TRUE(report.evaluations[0].retained);
}

TEST_F(ProbeRowFilterTest, StrictVerdictIncludesPlannerAndExecutionSettingsInOneReport) {
  constexpr std::string_view kSql =
      "SELECT COUNT(*) FROM probe UNION ALL SELECT p.k FROM probe p JOIN dim d ON p.k = d.k";
  const auto session = Open({"probe_row_filter=off", "metadata_count=off"}, true);
  const auto verify = [&](KnobOutcome filter, KnobOutcome count) {
    const auto& report = session->knob_report();
    EXPECT_EQ(report.strict_failure,
              filter != KnobOutcome::kApplied || count != KnobOutcome::kApplied);
    ASSERT_EQ(report.evaluations.size(), 2U);
    for (const auto& evaluation : report.evaluations) {
      const bool planner = evaluation.id == KnobId::kMetadataCount;
      EXPECT_EQ(evaluation.setting, planner ? 1U : 0U);
      EXPECT_EQ(evaluation.run, planner ? 0U : 1U);
      EXPECT_EQ(evaluation.attempt, 1U);
      EXPECT_EQ(evaluation.trial, 0U);
      EXPECT_EQ(evaluation.outcome, planner ? count : filter);
      EXPECT_TRUE(evaluation.retained);
    }
    EXPECT_NE(report.evaluations[0].id, report.evaluations[1].id);
  };
  const auto profile = session->ExplainAnalyze(kSql);
  ASSERT_TRUE(profile.ok()) << profile.status();
  verify(KnobOutcome::kApplied, KnobOutcome::kApplied);
  const auto branches = profile->root->children();
  ASSERT_EQ(branches.size(), 2U);
  EXPECT_EQ(Metric(*branches[0], "parts"), 2);
  CheckFilter(*branches[1], false);
  EXPECT_TRUE(session->Execute(kCount).status().IsInvalid());
  verify(KnobOutcome::kUnread, KnobOutcome::kApplied);
  EXPECT_TRUE(session->Execute(kOne).status().IsInvalid());
  verify(KnobOutcome::kApplied, KnobOutcome::kUnread);

  // Non-executing EXPLAIN considers only the planner settings.
  const auto physical = session->ExplainPhysical(kCount);
  ASSERT_TRUE(physical.ok()) << physical.status();
  ASSERT_EQ(session->knob_report().evaluations.size(), 1U);
  EXPECT_EQ(session->knob_report().evaluations[0].setting, 1U);
  EXPECT_FALSE(session->knob_report().strict_failure);
}

TEST_F(ProbeRowFilterTest, MetadataCountResolvesAgainOnTheRetainedDpccpBind) {
  // The nested LIMIT makes the DPhyp traversal fall back after step 5.
  constexpr std::string_view kSql =
      "SELECT COUNT(*) FROM probe UNION ALL "
      "SELECT d.k FROM (SELECT a.k FROM dim a JOIN dim b ON a.k = b.k "
      "JOIN dim c ON b.k = c.k LIMIT 1) d";
  SessionTrace initial;
  plan::PlannerTrace baseline(initial, {.plans = plan::TracePlans::kAll, .full = true});
  const auto expected = Open()->Execute(kSql, nullptr, nullptr, &baseline);
  ASSERT_TRUE(expected.ok()) << expected.status();
  const auto* input = initial.StepInput(5);
  ASSERT_NE(input, nullptr);
  ASSERT_EQ(input->inputs.size(), 2U);
  const auto* count = initial.SnapshotNode(input->inputs[0]);
  ASSERT_NE(count, nullptr);
  ASSERT_TRUE(count->stable_id.starts_with("Aggregate:v1:"));
  const auto session = Open({"metadata_count@" + count->stable_id + "=off"}, true);
  plan::JoinSearchStats stats;
  plan::JoinSearchDetails details;
  SessionTrace sink;
  plan::PlannerTrace trace(sink, {.plans = plan::TracePlans::kAll, .full = true});
  const auto result = session->Execute(kSql, &stats, &details, &trace);
  ASSERT_TRUE(result.ok()) << result.status();
  EXPECT_EQ(FormatResult(*result, OutputFormat::kJson).ValueOrDie(),
            FormatResult(*expected, OutputFormat::kJson).ValueOrDie());
  EXPECT_TRUE(stats.legacy_fallback);
  EXPECT_TRUE(sink.Has("binding", "rebind_dpccp", "limit_barrier"));
  EXPECT_TRUE(sink.Has("planning", "attempt", "superseded"));
  const auto& evaluations = session->knob_report().evaluations;
  ASSERT_EQ(evaluations.size(), 2U);
  for (std::size_t i = 0; i < evaluations.size(); ++i) {
    const auto& evaluation = evaluations[i];
    EXPECT_EQ(evaluation.setting, 0U);
    EXPECT_EQ(evaluation.attempt, i + 1);
    EXPECT_NE(sink.StepInput(5, evaluation.attempt), nullptr);
    EXPECT_EQ(evaluation.run, 0U);
    EXPECT_EQ(evaluation.trial, 0U);
    EXPECT_EQ(evaluation.outcome, KnobOutcome::kApplied);
    EXPECT_EQ(evaluation.retained, i == 1);
  }
}

TEST_F(ProbeRowFilterTest, KnobsKeepOnlyTheAttemptSupplyingTheSuccessfulRetry) {
  const auto session = Open();
  const std::vector<std::string> arguments{"probe_row_filter=auto", "metadata_count=off"};
  const auto settings = ParseKnobs(arguments);
  ASSERT_TRUE(settings);
  // A replan can decline after visiting the rule. In that case the saved plan still belongs
  // to the original attempt. Execution ordinals continue across both sets of planning entries.
  for (const bool use_replan : {false, true}) {
    KnobReport report;
    plan::KnobContext knobs{.settings = *settings, .report = report};
    const auto bind = [&](std::string_view query) {
      return plan::BindAndOptimize(*sql::Parse(query), session->catalog(), {.knobs = &knobs});
    };
    const auto logical = bind(kCount).ValueOrDie();
    // Give the saved drain a distinct plan object sharing the original input.
    const plan::LogicalPlan saved{.root = logical.root};
    const auto replan = [&] -> arrow::Result<plan::LogicalPlan> {
      ARROW_ASSIGN_OR_RAISE(auto retry, bind(kOne));
      if (!use_replan) {
        return arrow::Status::Invalid("discard this replan");
      }
      return retry;
    };
    const auto run = [&](const plan::LogicalPlan& chosen, MemoryRetryFlags) {
      return RunWithKnobs(chosen, *settings, knobs.attempt, report, nullptr,
                          [&](const plan::LogicalPlan&) -> arrow::Result<int> {
                            if (&chosen == &logical) {
                              return arrow::Status::OutOfMemory("retry");
                            }
                            EXPECT_EQ(&chosen == &saved, !use_replan);
                            return 42;
                          });
    };
    const auto result = RunWithMemoryFallback(logical, saved, run, replan, nullptr, &knobs);
    ASSERT_TRUE(result.ok()) << result.status();
    const auto& history = report.evaluations;
    ASSERT_EQ(history.size(), 4U);
    EXPECT_EQ(history[0].run, 0U);
    EXPECT_EQ(history[0].attempt, 1U);
    EXPECT_EQ(history[0].outcome, KnobOutcome::kApplied);
    EXPECT_EQ(history[0].retained, !use_replan);
    EXPECT_EQ(history[1].run, 1U);
    EXPECT_FALSE(history[1].retained);
    EXPECT_EQ(history[2].run, 0U);
    EXPECT_EQ(history[2].attempt, 2U);
    EXPECT_EQ(history[2].outcome, KnobOutcome::kUnread);
    EXPECT_EQ(history[2].retained, use_replan);
    EXPECT_EQ(history[3].run, 2U);
    EXPECT_EQ(history[3].attempt, use_replan ? 2U : 1U);
    EXPECT_TRUE(history[3].retained);
  }
}

TEST_F(ProbeRowFilterTest, KnobAliasCollisionOnReplanCannotFallBackToTheSavedTree) {
  const auto session = Open();
  const auto input =
      plan::Bind(*sql::Parse("SELECT COUNT(*) FROM probe LIMIT 1"), session->catalog())
          .ValueOrDie();
  const plan::PlanAddresses addresses(input.root);
  const auto target = addresses.Selector(std::array<std::size_t, 1>{0});
  ASSERT_TRUE(target.starts_with("Aggregate:"));
  const auto first = "metadata_count@" + target;
  const std::vector<std::string> arguments{first + "=off",
                                           first + "~" + addresses.Selector({}) + "/0=auto"};
  const auto settings = ParseKnobs(arguments);
  ASSERT_TRUE(settings);
  KnobReport report;
  plan::KnobContext knobs{.settings = *settings, .report = report};
  const auto logical =
      plan::BindAndOptimize(*sql::Parse(kOne), session->catalog(), {.knobs = &knobs}).ValueOrDie();
  const plan::LogicalPlan saved{.root = logical.root};
  const auto run = [&](const plan::LogicalPlan& chosen, MemoryRetryFlags) -> arrow::Result<int> {
    EXPECT_EQ(&chosen, &logical);
    return arrow::Status::OutOfMemory("retry");
  };
  const auto replan = [&] {
    return plan::BindAndOptimize(*sql::Parse("SELECT COUNT(*) FROM probe LIMIT 1"),
                                 session->catalog(), {.knobs = &knobs});
  };
  const auto result = RunWithMemoryFallback(logical, saved, run, replan, nullptr, &knobs);
  EXPECT_TRUE(result.status().IsInvalid()) << result.status();
  EXPECT_TRUE(report.usage_error);
  EXPECT_FALSE(report.strict_failure);
  ASSERT_EQ(report.evaluations.size(), 2U);
  for (const auto& evaluation : report.evaluations) {
    EXPECT_EQ(evaluation.outcome, KnobOutcome::kUnresolved);
    EXPECT_FALSE(evaluation.retained);
  }
}

TEST_F(ProbeRowFilterTest, EachStatementResolvesAgainstItsOwnTreeAndClearsPriorDiagnostics) {
  const auto logical = Open()->Explain(kOne, nullptr, true).ValueOrDie();
  const auto joins = Selectors(logical, "Join");
  ASSERT_EQ(joins.size(), 1U);
  const auto session = Open({"probe_row_filter@" + joins.front() + "=off"});
  const auto check = [&](KnobOutcome expected) {
    const auto& report = session->knob_report();
    ASSERT_EQ(report.evaluations.size(), 1U);
    EXPECT_EQ(report.evaluations.front().outcome, expected) << KnobOutcomeName(expected);
    EXPECT_TRUE(report.evaluations.front().retained);
    EXPECT_FALSE(report.strict_failure);
    EXPECT_FALSE(report.usage_error);
  };
  const auto single = session->ExplainAnalyze(kOne);
  ASSERT_TRUE(single.ok()) << single.status();
  check(KnobOutcome::kApplied);
  CheckFilter(*single->root, false);

  // Neither duplicate may inherit a setting resolved on the previous statement.
  const auto pair = session->ExplainAnalyze(kPair);
  ASSERT_TRUE(pair.ok()) << pair.status();
  check(KnobOutcome::kAmbiguous);
  EXPECT_EQ(Metric(*pair->root, "key_filter"), 2);

  ASSERT_TRUE(session->Execute("SELECT COUNT(*) FROM probe").ok());
  check(KnobOutcome::kUnresolved);
  const auto bad = session->Execute("SELECT missing FROM probe");
  ASSERT_FALSE(bad.ok());
  EXPECT_TRUE(session->knob_report().evaluations.empty());
  ASSERT_TRUE(session->Execute(kOne).ok());
  check(KnobOutcome::kApplied);
}

TEST_F(ProbeRowFilterTest, AResolvedScanCannotOverrideItsParentJoin) {
  const auto logical = Open()->Explain(kOne, nullptr, true).ValueOrDie();
  const auto scans = Selectors(logical, "Scan");
  ASSERT_EQ(scans.size(), 2U) << logical;
  const auto session = Open({"probe_row_filter@" + scans.front() + "=off"});
  const auto profile = session->ExplainAnalyze(kOne);
  ASSERT_TRUE(profile.ok()) << profile.status();
  CheckFilter(*profile->root, true);
  const auto& report = session->knob_report();
  ASSERT_EQ(report.evaluations.size(), 1U);
  EXPECT_EQ(report.evaluations.front().outcome, KnobOutcome::kUnresolved);
  EXPECT_TRUE(report.evaluations.front().retained);
  ASSERT_TRUE(session->Execute(kPair).ok());
  ASSERT_EQ(report.evaluations.size(), 1U);
  EXPECT_EQ(report.evaluations.front().outcome, KnobOutcome::kUnresolved);
}

TEST_F(ProbeRowFilterTest, StrictModeDetectsMissingAndShadowedSettingsWithoutMaskingSqlErrors) {
  const auto logical = Open()->Explain(kOne, nullptr, true).ValueOrDie();
  const auto joins = Selectors(logical, "Join");
  ASSERT_EQ(joins.size(), 1U);
  const auto local = "probe_row_filter@" + joins.front() + "=auto";
  auto session = Open({"probe_row_filter=off", local}, true);
  const auto rejected = session->Execute(kOne);
  ASSERT_TRUE(rejected.status().IsInvalid()) << rejected.status();
  const auto& report = session->knob_report();
  EXPECT_TRUE(report.strict_failure);
  EXPECT_FALSE(report.usage_error);
  ASSERT_EQ(report.evaluations.size(), 2U);
  EXPECT_EQ(report.evaluations[0].outcome, KnobOutcome::kUnread);
  EXPECT_EQ(report.evaluations[1].outcome, KnobOutcome::kApplied);
  const auto sql_error = session->Execute("SELECT missing FROM probe");
  ASSERT_FALSE(sql_error.ok());
  EXPECT_NE(plan::GetSqlError(sql_error.status()), nullptr);
  EXPECT_FALSE(session->knob_report().strict_failure);
  EXPECT_TRUE(session->knob_report().evaluations.empty());

  const auto stale = Open({"probe_row_filter@Join:v2:00000000000000000000000000000000=off"}, true);
  const auto missing = stale->ExplainAnalyze(kOne);
  ASSERT_TRUE(missing.status().IsInvalid()) << missing.status();
  EXPECT_TRUE(stale->knob_report().strict_failure);
  ASSERT_EQ(stale->knob_report().evaluations.size(), 1U);
  EXPECT_EQ(stale->knob_report().evaluations.front().outcome, KnobOutcome::kUnresolved);
}

TEST_F(ProbeRowFilterTest, RejectsTwoSelectorSpellingsForOneOccurrence) {
  const auto logical = Open()->Explain(kOne, nullptr, true).ValueOrDie();
  const auto joins = Selectors(logical, "Join");
  const auto projects = Selectors(logical, "Project");
  ASSERT_EQ(joins.size(), 1U) << logical;
  ASSERT_EQ(projects.size(), 1U) << logical;
  const auto local = "probe_row_filter@" + joins.front();
  const auto conflict = Open({local + "=auto", local + "~" + projects.front() + "/0=off"});
  PreviewLog preview;
  EXPECT_TRUE(conflict->DebugPlan(kOne, preview).IsInvalid());
  EXPECT_EQ(preview.physical, (std::vector<int>{1}));
  EXPECT_FALSE(preview.ran);
  const auto result = conflict->Execute(kOne);
  EXPECT_TRUE(result.status().IsInvalid()) << result.status();
  EXPECT_TRUE(conflict->knob_report().usage_error);
  EXPECT_FALSE(conflict->knob_report().strict_failure);
}

TEST_F(ProbeRowFilterTest, EachRetryResolvesAgainAndOnlyTheRetainedReadCounts) {
  const auto session = Open();
  const auto logical = plan::BindAndOptimize(*sql::Parse(kOne), session->catalog()).ValueOrDie();
  const auto address = Selectors(session->Explain(kOne, nullptr, true).ValueOrDie(), "Join");
  ASSERT_EQ(address.size(), 1U);
  const std::vector<std::string> arguments{"probe_row_filter@" + address[0] + "=off"};
  const auto settings = ParseKnobs(arguments);
  ASSERT_TRUE(settings);
  const auto join_of = [](const plan::LogicalPlan& tree) -> const plan::JoinNode& {
    return std::get<plan::JoinNode>(*std::get<plan::ProjectNode>(*tree.root).input);
  };

  for (const bool first_reads : {true, false}) {
    KnobReport report;
    std::shared_ptr<std::atomic<bool>> discarded;
    const auto run = [&](const plan::LogicalPlan& chosen, MemoryRetryFlags flags) {
      auto* const used = flags.speculative;
      return RunWithKnobs(chosen, *settings, 1, report, nullptr,
                          [&](const plan::LogicalPlan& bound) -> arrow::Result<int> {
                            const auto& binding = join_of(bound).probe_row_filter;
                            if (!binding || !binding->disabled || !binding->local) {
                              return arrow::Status::Invalid("local binding missing");
                            }
                            EXPECT_FALSE(binding->read->load());
                            EXPECT_FALSE(join_of(logical).probe_row_filter);
                            if (used != nullptr) {
                              used->store(true);
                              discarded = binding->read;
                              discarded->store(first_reads);
                              return arrow::Status::OutOfMemory("retry");
                            }
                            EXPECT_NE(binding->read, discarded);
                            binding->read->store(!first_reads);
                            return 42;
                          });
    };
    const auto result = RunWithMemoryFallback(logical, {}, run);
    ASSERT_TRUE(result.ok()) << result.status();
    ASSERT_EQ(report.evaluations.size(), 2U);
    EXPECT_EQ(report.evaluations[0].run, 1U);
    EXPECT_EQ(report.evaluations[1].run, 2U);
    EXPECT_FALSE(report.evaluations[0].retained);
    EXPECT_TRUE(report.evaluations[1].retained);
    EXPECT_EQ(report.evaluations[0].outcome,
              first_reads ? KnobOutcome::kApplied : KnobOutcome::kUnread);
    EXPECT_EQ(report.evaluations[1].outcome,
              first_reads ? KnobOutcome::kUnread : KnobOutcome::kApplied);
    EXPECT_EQ(CheckKnobs(report, true).IsInvalid(), first_reads);
    EXPECT_EQ(report.strict_failure, first_reads);
  }

  // A fresh bind can remove a target entirely. The original decision stays in the history.
  KnobReport report;
  const auto run = [&](const plan::LogicalPlan& chosen, MemoryRetryFlags) {
    return RunWithKnobs(chosen, *settings, &chosen == &logical ? 1U : 2U, report, nullptr,
                        [&](const plan::LogicalPlan& bound) -> arrow::Result<int> {
                          if (&chosen == &logical) {
                            join_of(bound).probe_row_filter->read->store(true);
                            return arrow::Status::OutOfMemory("replan");
                          }
                          EXPECT_EQ(bound.root, chosen.root);
                          return 42;
                        });
  };
  const auto replan = [&] {
    return plan::BindAndOptimize(*sql::Parse("SELECT k FROM probe"), session->catalog());
  };
  ASSERT_TRUE(RunWithMemoryFallback(logical, {}, run, replan).ok());
  ASSERT_EQ(report.evaluations.size(), 2U);
  EXPECT_EQ(report.evaluations[0].outcome, KnobOutcome::kApplied);
  EXPECT_FALSE(report.evaluations[0].retained);
  EXPECT_EQ(report.evaluations[1].outcome, KnobOutcome::kUnresolved);
  EXPECT_EQ(report.evaluations[1].attempt, 2U);
  EXPECT_TRUE(report.evaluations[1].retained);
  EXPECT_TRUE(CheckKnobs(report, true).IsInvalid());
}

TEST_F(ProbeRowFilterTest, QualifiedDagOccurrenceRetainsItsTraceIdentity) {
  const auto session = Open();
  auto logical = plan::BindAndOptimize(*sql::Parse(kPair), session->catalog()).ValueOrDie();
  auto pair = std::get<plan::UnionAllNode>(*logical.root);
  auto& branches = pair.inputs;
  ASSERT_EQ(branches.size(), 2U);
  branches[1] = branches[0];
  pair.columns[1] = pair.columns[0];
  logical.root = std::make_shared<const plan::LogicalNode>(pair);
  const plan::PlanAddresses addresses(logical.root);
  const std::array<std::size_t, 2> path{1, 0};
  const auto selector = addresses.Selector(path);
  ASSERT_TRUE(selector.starts_with("Join:")) << selector;
  const std::vector<std::string> arguments{"probe_row_filter@" + selector + "=auto",
                                           "probe_row_filter=off"};
  const auto settings = ParseKnobs(arguments);
  ASSERT_TRUE(settings);
  SessionTrace sink;
  plan::PlannerTrace trace(sink);
  trace.Start();
  const auto root_id = trace.NodeId(logical.root);
  const auto join_id = trace.NodeId(std::get<plan::ProjectNode>(*branches.front()).input);
  KnobReport report;
  RunKnobs knobs(report);
  const auto bound = knobs.Bind(logical, *settings, 1, &trace).ValueOrDie();
  const auto copies = plan::InputsOf(*bound.root);
  EXPECT_NE(copies[0], copies[1]);
  EXPECT_EQ(trace.NodeId(bound.root), root_id);
  for (std::size_t i = 0; i < copies.size(); ++i) {
    const auto& input = std::get<plan::ProjectNode>(*copies[i]).input;
    EXPECT_EQ(trace.NodeId(input), join_id);
    const auto& binding = std::get<plan::JoinNode>(*input).probe_row_filter;
    ASSERT_NE(binding, nullptr);
    EXPECT_EQ(binding->disabled, i == 0);
    EXPECT_EQ(binding->local, i == 1);
  }
  EXPECT_EQ(plan::PlanAddresses(bound.root).Selector(path), selector);
  trace.Finish(true);
}

TEST_F(SessionTest, TraceDefinesPrivateAddressesOnTheSelectedSavedPlan) {
  auto session = Session::Make().ValueOrDie();
  ASSERT_TRUE(session->RegisterParquet("t", {path_}).ok());
  const auto table = session->catalog().Find("t");
  ASSERT_NE(table, nullptr);
  const auto primary = std::make_shared<const plan::LogicalNode>(plan::RowCountNode{
      .table = table, .table_name = "t", .id = plan::ColumnId{1}, .registered_source = true});
  const auto backup =
      std::make_shared<const plan::LogicalNode>(plan::LimitNode{.input = primary, .limit = 1});
  const plan::LogicalPlan logical{.root = primary};
  const plan::LogicalPlan saved{.root = backup};
  const auto run = [&](const plan::LogicalPlan& chosen, MemoryRetryFlags) -> arrow::Result<int> {
    if (&chosen == &saved) {
      return 1;
    }
    return arrow::Status::OutOfMemory("retry");
  };
  SessionTrace sink;
  plan::PlannerTrace trace(sink, {.plans = plan::TracePlans::kAll, .full = true});
  trace.Start();
  trace.BeginAttempt();
  const auto result = RunWithMemoryFallback(logical, saved, run, nullptr, &trace);
  trace.Finish(result.ok());
  ASSERT_TRUE(result.ok()) << result.status();
  std::map<uint64_t, std::string> ids;
  std::vector<std::string> modes;
  for (const auto& event : sink.events) {
    if (event.node) {
      EXPECT_TRUE(ids.emplace(event.node_id, event.node->stable_id).second);
    }
    if (event.rule == "mode") {
      ASSERT_TRUE(ids.contains(event.node_id));
      modes.push_back(ids.at(event.node_id));
    }
  }
  ASSERT_EQ(modes.size(), 2U);
  EXPECT_TRUE(modes[0].starts_with("RowCount:v1:"));
  EXPECT_TRUE(modes[1].starts_with("Limit:v1:"));
  EXPECT_EQ(ids.size(), 2U);
}

TEST_F(SessionTest, TraceObservesOnlyRequestedPhasesAndNeverChangesThePlan) {
  auto session = Session::Make().ValueOrDie();
  ASSERT_TRUE(session->RegisterParquet("private_table", {path_}).ok());
  constexpr std::string_view kSql =
      "SELECT AdvEngineID, COUNT(*) FROM private_table WHERE AdvEngineID > 2 "
      "GROUP BY AdvEngineID ORDER BY AdvEngineID LIMIT 5";
  SessionTrace sink;
  plan::PlannerTrace trace(sink);
  auto logical = session->Explain(kSql, &trace);
  ASSERT_TRUE(logical.ok()) << logical.status();
  EXPECT_EQ(*logical, session->Explain(kSql).ValueOrDie());
  EXPECT_FALSE(sink.Has("physical", "build", "built"));
  sink.events.clear();
  auto physical = session->ExplainPhysical(kSql, &trace);
  ASSERT_TRUE(physical.ok()) << physical.status();
  EXPECT_EQ(*physical, session->ExplainPhysical(kSql).ValueOrDie());
  EXPECT_TRUE(sink.Has("physical", "operator", "PartGroupAggregate"));
  EXPECT_TRUE(sink.Has("physical", "scan_filters", "pushed"));
  EXPECT_TRUE(sink.Has("physical", "group_layout", "adaptive"));
  for (const auto& event : sink.events) {
    EXPECT_EQ(event.run_id, 0U);
    EXPECT_FALSE(event.reason.contains("private_table"));
  }
  sink.events.clear();
  const auto control = session->Execute(kSql);
  auto actual = session->Execute(kSql, nullptr, nullptr, &trace);
  ASSERT_TRUE(control.ok()) << control.status();
  ASSERT_TRUE(actual.ok()) << actual.status();
  EXPECT_TRUE(actual->table->Equals(*control->table));
  EXPECT_TRUE(sink.Has("execution", "run", "completed"));
  EXPECT_TRUE(sink.Has("runtime", "cardinality", "no_estimate"));
  EXPECT_TRUE(std::ranges::any_of(sink.events, [](const auto& event) {
    return event.rule == "cardinality" && TraceValue(event, "complete") == 1 &&
           TraceValue(event, "instances") == TraceValue(event, "exhausted");
  }));
  sink.events.clear();
  const auto invalid = session->Explain("SELECT )", &trace);
  EXPECT_EQ(invalid.status().ToString(), session->Explain("SELECT )").status().ToString());
  EXPECT_TRUE(sink.Has("parse", "statement", "parse_error"));
  ASSERT_FALSE(sink.events.empty());
  EXPECT_EQ(sink.events.back().outcome, plan::TraceOutcome::kFailed);
  EXPECT_EQ(sink.events.back().run_id, 0U);
}

TEST_F(SessionTest, PhysicalBuildAtTraceLimitCountsOnlySelectedOperators) {
  auto session = Session::Make().ValueOrDie();
  ASSERT_TRUE(session->RegisterParquet("t", {path_}).ok());
  constexpr std::string_view kSql = "SELECT AdvEngineID FROM t";
  SessionTrace baseline;
  plan::PlannerTrace full(baseline, {.rule = "operator"});
  const auto physical = session->ExplainPhysical(kSql, &full);
  ASSERT_TRUE(physical.ok()) << physical.status();
  const auto build = std::ranges::find(baseline.events, "build", &plan::TraceEvent::rule);
  ASSERT_NE(build, baseline.events.end());
  const auto operators = std::ranges::count(baseline.events, "operator", &plan::TraceEvent::rule);
  ASSERT_GT(operators, 0);

  // The build summary fills the last slot. Cardinality only applies during execution.
  for (const bool selected : {true, false}) {
    SessionTrace sink;
    plan::PlannerTrace trace(
        sink, {.max_events = build->event_id, .rule = selected ? "operator" : "cardinality"});
    const auto limited = session->ExplainPhysical(kSql, &trace);
    ASSERT_TRUE(limited.ok()) << limited.status();
    EXPECT_EQ(*limited, *physical);
    ASSERT_EQ(sink.events.size(), build->event_id + 1);
    EXPECT_EQ(sink.events[build->event_id - 1].rule, "build");
    const auto& finish = sink.events.back();
    EXPECT_EQ(finish.rule, "finish");
    EXPECT_EQ(finish.reason, selected ? "truncated" : "completed");
    EXPECT_EQ(TraceValue(finish, "dropped"), selected ? operators : 0);
  }
}

TEST_F(SessionTest, ExecutedTraceCountsSelectedDecisionsAfterLastSlot) {
  auto session = Session::Make().ValueOrDie();
  ASSERT_TRUE(session->RegisterParquet("t", {path_}).ok());
  constexpr std::string_view kSql = "SELECT AdvEngineID FROM t";
  for (const auto* rule : {"operator", "cardinality"}) {
    SessionTrace baseline;
    plan::PlannerTrace full(baseline, {.rule = rule});
    ASSERT_TRUE(session->ExplainAnalyze(kSql, &full).ok());
    const auto build = std::ranges::find(baseline.events, "build", &plan::TraceEvent::rule);
    ASSERT_NE(build, baseline.events.end());
    ASSERT_NE(std::ranges::find(baseline.events, rule, &plan::TraceEvent::rule),
              baseline.events.end());
    const auto omitted = std::ranges::count_if(baseline.events, [&](const auto& event) {
      return event.event_id > build->event_id && event.rule != "finish";
    });
    SessionTrace sink;
    plan::PlannerTrace trace(sink, {.max_events = build->event_id, .rule = rule});
    ASSERT_TRUE(session->ExplainAnalyze(kSql, &trace).ok());
    ASSERT_EQ(sink.events.size(), build->event_id + 1);
    EXPECT_EQ(sink.events.back().reason, "truncated");
    EXPECT_EQ(TraceValue(sink.events.back(), "dropped"), omitted);
  }
}

TEST_F(SessionTest, TracesOnlyReferencedTablesAndKeepsRegistrationOutsideTheStatement) {
  SessionOptions options;
  options.default_overrides = {{"eventdate", plan::LogicalType::kDate},
                               {"private_missing", plan::LogicalType::kDate}};
  auto session = Session::Make(options).ValueOrDie();
  ASSERT_TRUE(session->RegisterParquet("unused", {path_}).ok());
  ASSERT_TRUE(session->RegisterParquet("t", {path_}).ok());
  const auto original = session->catalog().Find("t");
  SessionTrace sink;
  plan::PlannerTrace trace(sink, {.rule = "override"});
  const auto sql = std::format(
      "SELECT a.EventDate FROM t a JOIN T b ON a.AdvEngineID = b.AdvEngineID "
      "JOIN '{}' c ON a.AdvEngineID = c.AdvEngineID",
      path_);
  const auto observed = session->Explain(sql, &trace);
  ASSERT_TRUE(observed.ok()) << observed.status();
  EXPECT_EQ(*observed, session->Explain(sql).ValueOrDie());
  EXPECT_EQ(session->catalog().Find("t"), original);
  std::vector<int64_t> ids;
  for (const auto& event : sink.events) {
    if (event.phase == "storage") {
      EXPECT_EQ(event.rule, "override");
      EXPECT_EQ(event.attempt_id, 1U);
      EXPECT_EQ(event.run_id, 0U);
      ids.push_back(TraceValue(event, "table_id"));
      if (TraceValue(event, "default_index") == 0) {
        EXPECT_EQ(event.reason, ids.back() == 1 ? "registered_match" : "reopen");
        EXPECT_EQ(TraceValue(event, "field"), 1);
      } else {
        EXPECT_EQ(event.reason, "missing_field");
        EXPECT_EQ(TraceValue(event, "field"), -1);
      }
    }
  }
  EXPECT_EQ(ids, (std::vector<int64_t>{1, 1, 2, 2}));
  for (const auto& settings : {plan::PlannerTraceOptions{.level = plan::TraceLevel::kSummary},
                               plan::PlannerTraceOptions{.workload = true}}) {
    sink.events.clear();
    plan::PlannerTrace restricted(sink, settings);
    ASSERT_TRUE(session->Execute("SELECT * FROM t", nullptr, nullptr, &restricted).ok());
    EXPECT_EQ(std::ranges::count(sink.events, "storage", &plan::TraceEvent::phase), 0);
  }
}

TEST_F(SessionTest, APathInARepeatedCteKeepsEachOpenIdentifiable) {
  auto session = Session::Make().ValueOrDie();
  const auto sql = std::format(
      "WITH source AS (SELECT AdvEngineID AS k FROM '{}') "
      "SELECT a.k FROM source a JOIN source b ON a.k = b.k",
      path_);
  SessionTrace sink;
  plan::PlannerTrace trace(sink);
  const auto profile = session->ExplainAnalyze(sql, &trace);
  ASSERT_TRUE(profile.ok()) << profile.status();
  EXPECT_EQ(profile->rows, 10);
  int64_t opened = 0;
  bool validated = false;
  for (const auto& event : sink.events) {
    if (event.phase != "storage") {
      continue;
    }
    const auto id = TraceValue(event, "table_id");
    if (event.rule == "override") {
      ++opened;
      EXPECT_EQ(id, opened);
    }
    EXPECT_GT(id, 0);
    EXPECT_LE(id, opened);
    validated |= event.rule == "validation" && event.reason == "final_footer";
  }
  EXPECT_TRUE(validated);
}

TEST_F(SessionTest, TracesEveryCaseInsensitiveMatchEvenWhenReopeningFails) {
  const auto file = (dir_ / "private.parquet").string();
  arrow::UInt16Builder days;
  arrow::StringBuilder text;
  ASSERT_TRUE(days.Append(5).ok());
  ASSERT_TRUE(text.Append("private").ok());
  const auto table = arrow::Table::Make(
      arrow::schema({arrow::field("d", arrow::uint16()), arrow::field("D", arrow::utf8())}),
      {days.Finish().ValueOrDie(), text.Finish().ValueOrDie()});
  auto out = arrow::io::FileOutputStream::Open(file).ValueOrDie();
  ASSERT_TRUE(parquet::arrow::WriteTable(*table, arrow::default_memory_pool(), out, 1).ok());
  ASSERT_TRUE(out->Close().ok());
  SessionOptions options;
  options.default_overrides.emplace_back("d", plan::LogicalType::kDate);
  auto session = Session::Make(options).ValueOrDie();
  SessionTrace sink;
  plan::PlannerTrace trace(sink, {.rule = "override"});
  const auto sql = std::format("SELECT COUNT(*) FROM '{}'", file);
  const auto result = session->Explain(sql, &trace);
  ASSERT_TRUE(result.status().IsInvalid());
  EXPECT_EQ(result.status(), session->Explain(sql).status());
  std::vector<int64_t> matches;
  for (const auto& event : sink.events) {
    if (event.rule == "override" && event.reason == "reopen") {
      matches.push_back(TraceValue(event, "field"));
    }
  }
  EXPECT_EQ(matches, (std::vector<int64_t>{0, 1}));
  EXPECT_TRUE(sink.Has("storage", "override", "reopen_failed"));
}

TEST_F(SessionTest, DeliversStorageFailuresBeforeTheRunEnds) {
  auto session = Session::Make().ValueOrDie();
  ASSERT_TRUE(session->RegisterParquet("t", {path_}).ok());
  ASSERT_TRUE(fs::remove(path_));
  SessionTrace sink;
  plan::PlannerTrace trace(sink, {.rule = "validation"});
  const auto result = session->Execute("SELECT * FROM t", nullptr, nullptr, &trace);
  ASSERT_TRUE(result.status().IsIOError()) << result.status();
  const auto failed = std::ranges::find(sink.events, "validation", &plan::TraceEvent::rule);
  ASSERT_NE(failed, sink.events.end());
  EXPECT_EQ(failed->reason, "open_file");
  EXPECT_EQ(failed->outcome, plan::TraceOutcome::kFailed);
  EXPECT_EQ(failed->run_id, 1U);
  EXPECT_EQ(sink.events.back().outcome, plan::TraceOutcome::kFailed);
}

TEST(StorageTraceTest, FiltersBeforeCollectionAndCountsPlanningEventsBeyondTheLimit) {
  SessionTrace sink;
  plan::PlannerTrace unrelated(sink, {.rule = "memo"});
  EXPECT_FALSE(unrelated.WantsStorage());
  plan::PlannerTrace trace(sink, {.max_events = 1, .rule = "range_stats"});
  trace.Start();
  plan::StorageTrace storage(trace, 1);
  storage.Decision("storage", "distinct_stats", plan::TraceOutcome::kSkipped, "no_statistics");
  storage.Decision("storage", "range_stats", plan::TraceOutcome::kSkipped, "no_statistics");
  trace.Finish(true);
  ASSERT_EQ(sink.events.size(), 2U);
  EXPECT_EQ(TraceValue(sink.events.back(), "dropped"), 1);
}

TEST(StorageTraceTest, DrainsCoalesceAfterFilteringAndReportOverflowAcrossRetries) {
  SessionTrace sink;
  plan::PlannerTrace trace(sink, {.rule = "projection"});
  trace.Start();
  trace.BeginAttempt();
  plan::StorageTrace storage(trace, 3);
  for (int run = 1; run <= 2; ++run) {
    trace.BeginRun();
    storage.BeginDrain();
    const auto before = sink.events.size();
    for (int part = 0; part < 130; ++part) {
      storage.Decision("storage", "validation", plan::TraceOutcome::kApplied, "first_footer",
                       {{"part", part}});
      storage.Decision("storage", "projection", plan::TraceOutcome::kApplied, "row_counts_only",
                       {{"part", part}});
    }
    storage.Decision("storage", "projection", plan::TraceOutcome::kApplied, "row_counts_only",
                     {{"part", 0}});
    EXPECT_EQ(sink.events.size(), before);
    storage.EndDrain(trace);
    ASSERT_EQ(sink.events.size(), before + 128);
    EXPECT_EQ(TraceValue(sink.events[before], "occurrences"), 2);
    EXPECT_EQ(TraceValue(sink.events[before], "table_id"), 3);
    EXPECT_EQ(sink.events[before].run_id, static_cast<uint64_t>(run));
    trace.EndRun();
  }
  trace.Finish(true);
  EXPECT_EQ(sink.events.back().reason, "truncated");
  EXPECT_EQ(TraceValue(sink.events.back(), "dropped"), 4);
}

TEST(OperatorTraceTest, TransientJoinKeepsItsIdAndBuildChoiceAfterPlanning) {
  SessionTrace sink;
  plan::PlannerTrace trace(sink);
  trace.Start();
  exec::ProfileNode profile(true);
  profile.set_name("HashJoin");
  auto* choices = profile.choices();
  auto transient = std::make_shared<const plan::LogicalNode>(plan::JoinNode{});
  const auto id = trace.NodeId(transient);
  choices->logical = transient;
  choices->build_side = "right";
  choices->keys = 1;
  transient.reset();
  ASSERT_TRUE(choices->logical.expired());
  OperatorTrace(trace).Planned(profile);
  const auto op = std::ranges::find(sink.events, "operator", &plan::TraceEvent::rule);
  ASSERT_NE(op, sink.events.end());
  EXPECT_EQ(op->node_id, id);
  const auto build = std::ranges::find(sink.events, "join_build", &plan::TraceEvent::rule);
  ASSERT_NE(build, sink.events.end());
  EXPECT_EQ(build->reason, "right");
  EXPECT_EQ(TraceValue(*build, "keys"), 1);
  EXPECT_EQ(trace.OwnerId({}), 0U);
  EXPECT_NE(trace.NodeId(std::make_shared<const plan::LogicalNode>(plan::JoinNode{})), id);
}

TEST(OperatorTraceTest, UnselectedOperatorsDoNotConsumeLogicalIds) {
  SessionTrace sink;
  plan::PlannerTrace trace(sink, {.rule = "join_build"});
  trace.Start();
  exec::ProfileNode profile(true, trace.selected_rule());
  profile.set_name("HashJoin");
  const auto join = std::make_shared<const plan::LogicalNode>(plan::JoinNode{});
  profile.choices()->logical = join;
  profile.choices()->build_side = "right";
  OperatorTrace(trace).Planned(profile);
  EXPECT_TRUE(sink.Has("physical", "join_build", "right"));
  EXPECT_EQ(trace.NodeId(std::make_shared<const plan::LogicalNode>(plan::RowCountNode{})), 1U);
}

TEST(OperatorTraceTest, CoalescesEqualDecisionsAndDeliversOnlyAfterWorkersFinish) {
  SessionTrace sink;
  plan::PlannerTrace trace(sink);
  trace.Start();
  trace.BeginRun();
  exec::ProfileNode profile(true);
  profile.set_name("Scan");
  OperatorTrace operators(trace);
  exec::TraceChoice(&profile, "physical", "part_predicate", plan::TraceOutcome::kSkipped,
                    "may_match", {{"part", 3}});
  operators.Planned(profile);
  EXPECT_TRUE(sink.Has("physical", "part_predicate", "may_match"));
  exec::TraceChoice(&profile, "physical", "part_predicate", plan::TraceOutcome::kSkipped,
                    "may_match", {{"part", 3}});
  for (const int before : {4, 4, 2}) {
    exec::TraceChoice(&profile, "runtime", "task_window", plan::TraceOutcome::kApplied, "pressure",
                      {{"before", before}, {"window", before / 2}});
  }
  EXPECT_FALSE(sink.Has("runtime", "task_window", "pressure"));
  profile.AddInstance();
  profile.AddRows(2);
  operators.Executed(profile);
  trace.EndRun();
  trace.Finish(true);
  EXPECT_EQ(std::ranges::count(sink.events, "part_predicate", &plan::TraceEvent::rule), 2);
  for (const auto& event : sink.events) {
    if (event.rule == "part_predicate") {
      EXPECT_EQ(TraceValue(event, "occurrences"), 1);
    }
  }
  EXPECT_EQ(std::ranges::count(sink.events, "task_window", &plan::TraceEvent::rule), 2);
  const auto item = std::ranges::find(sink.events, "task_window", &plan::TraceEvent::rule);
  ASSERT_NE(item, sink.events.end());
  EXPECT_EQ(TraceValue(*item, "operator_id"), 1);
  EXPECT_EQ(TraceValue(*item, "before"), 4);
  EXPECT_EQ(TraceValue(*item, "window"), 2);
  EXPECT_EQ(TraceValue(*item, "occurrences"), 2);
  EXPECT_EQ(item->run_id, 1U);
  const auto prefix = std::ranges::find(sink.events, "cardinality", &plan::TraceEvent::rule);
  ASSERT_NE(prefix, sink.events.end());
  EXPECT_EQ(TraceValue(*prefix, "complete"), 0);
}

TEST(OperatorTraceTest, BoundedOperatorEvidenceSignalsDropsAndHonorsSelection) {
  SessionTrace sink;
  plan::PlannerTrace trace(sink, {.rule = "part_predicate"});
  trace.Start();
  exec::ProfileNode root(true, trace.selected_rule());
  auto& profile = *root.Child(0);
  profile.set_name("Scan");
  // A rejected rule must neither consume a slot nor cause a truncated trace.
  for (int i = 0; i < 150; ++i) {
    exec::TraceChoice(&profile, "runtime", "scan_sample", plan::TraceOutcome::kSkipped, "empty",
                      {{"part", i}});
  }
  ASSERT_TRUE(profile.choices()->decisions.empty());
  EXPECT_EQ(profile.choices()->dropped.load(), 0U);
  for (int i = 0; i < 150; ++i) {
    exec::TraceChoice(&profile, "physical", "part_predicate", plan::TraceOutcome::kSkipped,
                      "may_match", {{"part", i}});
  }
  OperatorTrace operators(trace);
  operators.Planned(profile);
  operators.Executed(profile);
  trace.Finish(true);
  EXPECT_FALSE(sink.Has("physical", "operator", "Scan"));
  EXPECT_EQ(std::ranges::count(sink.events, "part_predicate", &plan::TraceEvent::rule), 128);
  ASSERT_FALSE(sink.events.empty());
  EXPECT_EQ(sink.events.back().reason, "truncated");
  EXPECT_EQ(TraceValue(sink.events.back(), "dropped"), 22);
}

TEST(OperatorTraceTest, SuccessfulIndependentReplayLinksTheReplacementAndMarksTheGuardIncomplete) {
  SessionTrace sink;
  plan::PlannerTrace trace(sink);
  trace.Start();
  trace.BeginRun();
  exec::ProfileNode profile(true);
  profile.set_name("DeferredDimensionJoin");
  auto* candidate = profile.Child(0);
  candidate->set_name("SharedBuilds");
  OperatorTrace operators(trace);
  operators.Planned(profile);
  auto* retry = candidate->Child(0);
  retry->set_name("PartGroupAggregate");
  profile.choices()->retry_plan = retry;
  profile.choices()->retry_reason = "independent_groups";
  for (auto* node : {&profile, retry}) {
    node->AddInstance();
    node->AddRows(1);
    node->choices()->exhausted.store(1);
  }
  operators.Executed(profile);
  trace.EndRun();
  trace.Finish(true);
  const auto link = std::ranges::find(sink.events, "local_retry", &plan::TraceEvent::rule);
  ASSERT_NE(link, sink.events.end());
  EXPECT_EQ(link->reason, "independent_groups");
  const auto guard_id = TraceValue(*link, "operator_id");
  const auto retry_id = TraceValue(*link, "replacement_id");
  ASSERT_NE(guard_id, retry_id);
  const auto complete = [&](int64_t id) {
    for (const auto& event : sink.events) {
      if (event.rule == "cardinality" && TraceValue(event, "operator_id") == id) {
        return TraceValue(event, "complete");
      }
    }
    return int64_t{-1};
  };
  EXPECT_EQ(complete(guard_id), 0);
  EXPECT_EQ(complete(retry_id), 1);
}

TEST(OperatorTraceTest, SharedReadersKeepOneProducerAndLinkTheRuntimeReplacement) {
  SessionTrace sink;
  plan::PlannerTrace trace(sink);
  trace.Start();
  trace.BeginAttempt();
  trace.BeginRun();
  exec::ProfileNode profile(true);
  profile.set_name("UnionAll");
  auto* producer = profile.Park();
  producer->set_name("PartGroupAggregate");
  for (std::size_t i = 0; i < 2; ++i) {
    auto* reader = profile.Child(i);
    reader->set_name("Scan");
    reader->set_shared_producer(producer);
  }
  OperatorTrace operators(trace);
  operators.Planned(profile);
  producer->AddRows(3);
  // A guard can add an operator only during execution. Preserve the previous
  // tree and give the replacement its own ID in the same run.
  auto* retry = profile.Park();
  retry->set_name("ScalarAggregate");
  retry->AddInstance();
  retry->AddRows(1);
  profile.set_fallback_plan(retry, "drop_sharing");
  operators.Executed(profile);
  int64_t producer_id = 0;
  int64_t replacement_id = 0;
  int64_t original_id = 0;
  for (const auto& event : sink.events) {
    if (event.rule == "operator") {
      const auto id = TraceValue(event, "operator_id");
      if (event.reason == "PartGroupAggregate") {
        EXPECT_EQ(producer_id, 0);
        producer_id = id;
      } else if (event.reason == "ScalarAggregate") {
        EXPECT_EQ(TraceValue(event, "rebuilt"), 1);
        replacement_id = id;
      } else if (event.reason == "UnionAll") {
        original_id = id;
      }
    }
  }
  ASSERT_GT(producer_id, 0);
  ASSERT_GT(replacement_id, 0);
  ASSERT_GT(original_id, 0);
  EXPECT_NE(replacement_id, original_id);
  EXPECT_EQ(std::ranges::count_if(sink.events,
                                  [&](const auto& event) {
                                    return event.rule == "shared_reader" &&
                                           TraceValue(event, "producer_id") == producer_id;
                                  }),
            2);
  EXPECT_EQ(std::ranges::count_if(sink.events,
                                  [&](const auto& event) {
                                    return event.rule == "cardinality" &&
                                           TraceValue(event, "operator_id") == producer_id &&
                                           TraceValue(event, "actual_rows") == 3;
                                  }),
            1);
  const auto replaced = std::ranges::find(sink.events, "local_retry", &plan::TraceEvent::rule);
  ASSERT_NE(replaced, sink.events.end());
  EXPECT_EQ(TraceValue(*replaced, "operator_id"), original_id);
  EXPECT_EQ(TraceValue(*replaced, "replacement_id"), replacement_id);
  EXPECT_EQ(replaced->reason, "drop_sharing");
  EXPECT_EQ(replaced->run_id, 1U);
}

TEST(OperatorTraceTest, DistinguishesCandidateCostFromGuardVerification) {
  for (const bool shared : {true, false}) {
    SessionTrace sink;
    plan::PlannerTrace trace(sink);
    trace.Start();
    exec::ProfileNode guard(true);
    guard.set_name("DeferredDimensionJoin");
    auto* probe = guard.Child(0);
    probe->set_name(shared ? "SharedCandidateJoin" : "RightJoin");
    const int64_t saved = shared ? 9 : 3;
    probe->Max("candidate_saved_inserts_estimate", exec::MetricUnit::kCount, saved);
    probe->Max("candidate_extra_work_estimate", exec::MetricUnit::kCount, 3);
    if (!shared) {
      guard.choices()->declined_guard = "combined_build_failed";
    }
    OperatorTrace operators(trace);
    operators.Planned(guard);
    guard.choices()->verification = shared ? "order_tie" : "verified";
    operators.Executed(guard);
    const auto cost = std::ranges::find(sink.events, "share_candidates", &plan::TraceEvent::rule);
    ASSERT_NE(cost, sink.events.end());
    EXPECT_EQ(cost->outcome, shared ? plan::TraceOutcome::kApplied : plan::TraceOutcome::kRejected);
    EXPECT_EQ(cost->reason, shared ? "saves_work" : "no_savings");
    EXPECT_EQ(TraceValue(*cost, "saved_inserts"), saved);
    EXPECT_EQ(TraceValue(*cost, "extra_work"), 3);
    EXPECT_EQ(sink.Has("physical", "guard", "combined_build_failed"), !shared);
    EXPECT_TRUE(sink.Has("runtime", "guard", shared ? "order_tie" : "verified"));
  }
}

TEST(OperatorTraceTest, UnknownOperatorWithNoChoicesDoesNotLeakItsLabel) {
  SessionTrace sink;
  plan::PlannerTrace trace(sink);
  trace.Start();
  exec::ProfileNode profile;
  profile.set_name("private_operator");
  profile.set_detail("private_identifier");
  OperatorTrace operators(trace);
  operators.Planned(profile);
  operators.Executed(profile);
  EXPECT_TRUE(sink.Has("physical", "operator", "unknown"));
  EXPECT_TRUE(sink.Has("runtime", "cardinality", "unobserved"));
  for (const auto& event : sink.events) {
    EXPECT_FALSE(event.reason.contains("private"));
    EXPECT_EQ(event.node_id, 0U);
  }
}

TEST_F(SessionTest, TraceKeepsTheOriginalExecutionErrorWithoutRetrying) {
  auto session = Session::Make().ValueOrDie();
  ASSERT_TRUE(session->RegisterParquet("t", {path_}).ok());
  constexpr std::string_view kSql = "SELECT CAST(AdvEngineID * 10000 AS SMALLINT) FROM t";
  const auto control = session->Execute(kSql);
  ASSERT_TRUE(control.status().IsExecutionError()) << control.status();
  SessionTrace sink;
  plan::PlannerTrace trace(sink);
  const auto profile = session->ExplainAnalyze(kSql, &trace);
  EXPECT_EQ(profile.status().ToString(), control.status().ToString());
  EXPECT_TRUE(sink.Has("execution", "run", "error"));
  EXPECT_EQ(std::ranges::count(sink.events, "retry", &plan::TraceEvent::rule), 0);
  ASSERT_FALSE(sink.events.empty());
  EXPECT_EQ(sink.events.back().outcome, plan::TraceOutcome::kFailed);
  EXPECT_EQ(TraceValue(sink.events.back(), "runs"), 1);
}

TEST_F(SessionTest, TraceRelatesOnlyCompleteJoinOperatorsToTheirEstimates) {
  auto session = Session::Make().ValueOrDie();
  ASSERT_TRUE(session->RegisterParquet("t", {path_}).ok());
  for (const bool full : {false, true}) {
    SessionTrace sink;
    plan::PlannerTrace trace(sink);
    const auto sql = std::format(
        "SELECT a.AdvEngineID, b.AdvEngineID FROM t a {} JOIN t b ON a.AdvEngineID=b.AdvEngineID",
        full ? "FULL" : "INNER");
    const auto profile = session->ExplainAnalyze(sql, &trace);
    ASSERT_TRUE(profile.ok()) << profile.status();
    int links = 0;
    for (const auto& event : sink.events) {
      if (event.phase == "runtime" && event.reason == "join_output") {
        ++links;
        EXPECT_EQ(TraceValue(event, "actual_rows"), 10);
        EXPECT_EQ(TraceValue(event, "estimated_rows"), full ? 30 : 10);
        EXPECT_EQ(event.run_id, 1U);
        const auto id = TraceValue(event, "operator_id");
        EXPECT_TRUE(std::ranges::any_of(sink.events, [&](const auto& planned) {
          return planned.phase == "physical" && planned.rule == "operator" &&
                 planned.reason == (full ? "RightJoin" : "HashJoin") &&
                 TraceValue(planned, "operator_id") == id && planned.node_id != 0;
        }));
      }
    }
    EXPECT_EQ(links, 1);
  }
}

TEST_F(SessionTest, CountsFullJoinKeyPresenceWithoutMaterializingRows) {
  using Key = std::pair<std::optional<int32_t>, std::optional<int32_t>>;
  const auto write = [](const std::string& path, const std::vector<Key>& input) -> arrow::Status {
    arrow::Int32Builder keys;
    arrow::Int32Builder subkeys;
    arrow::Int32Builder ids;
    int32_t id = 0;
    for (const auto& [key, subkey] : input) {
      ARROW_RETURN_NOT_OK(key ? keys.Append(*key) : keys.AppendNull());
      ARROW_RETURN_NOT_OK(subkey ? subkeys.Append(*subkey) : subkeys.AppendNull());
      ARROW_RETURN_NOT_OK(ids.Append(id++));
    }
    ARROW_ASSIGN_OR_RAISE(auto key, keys.Finish());
    ARROW_ASSIGN_OR_RAISE(auto subkey, subkeys.Finish());
    ARROW_ASSIGN_OR_RAISE(auto id_array, ids.Finish());
    const auto table = arrow::Table::Make(
        arrow::schema({arrow::field("k", arrow::int32()), arrow::field("subkey", arrow::int32()),
                       arrow::field("id", arrow::int32())}),
        {key, subkey, id_array});
    ARROW_ASSIGN_OR_RAISE(auto sink, arrow::io::FileOutputStream::Open(path));
    ARROW_RETURN_NOT_OK(parquet::arrow::WriteTable(*table, arrow::default_memory_pool(), sink, 2));
    return sink->Close();
  };
  const auto left = (dir_ / "left.parquet").string();
  const auto right = (dir_ / "right.parquet").string();
  const auto null = std::nullopt;
  ASSERT_TRUE(write(left, {{1, 5}, {1, 5}, {2, 6}, {4, null}, {null, 8}}).ok());
  ASSERT_TRUE(write(right, {{1, 5}, {1, 5}, {1, 5}, {3, 7}, {4, null}, {null, 8}}).ok());
  auto session = Session::Make({.batch_size = 1}).ValueOrDie();
  ASSERT_TRUE(session->RegisterParquet("a", {left}).ok());
  ASSERT_TRUE(session->RegisterParquet("b", {right}).ok());
  constexpr std::string_view kCounts =
      "SELECT SUM(CASE WHEN l.k IS NULL AND r.k IS NULL THEN 1 ELSE 0 END), "
      "SUM(CASE WHEN l.k IS NOT NULL AND r.k IS NULL THEN 1 ELSE 0 END), "
      "SUM(CASE WHEN r.k IS NOT NULL AND l.k IS NULL THEN 1 ELSE 0 END), "
      "SUM(CASE WHEN l.k IS NOT NULL AND r.k IS NOT NULL THEN 1 ELSE 0 END) ";
  for (const bool retain_duplicates : {false, true}) {
    for (const bool empty : {false, true}) {
      const auto input = [&](std::string_view name, std::string_view alias) {
        return std::format("(SELECT k, subkey FROM {} {} GROUP BY k, subkey{}) {}", name,
                           empty ? "WHERE id < 0" : "", retain_duplicates ? ", id" : "", alias);
      };
      const std::string sql =
          std::format("{}FROM {} FULL JOIN {} ON l.k = r.k AND l.subkey = r.subkey", kCounts,
                      input("a", "l"), input("b", "r"));
      const auto physical = session->ExplainPhysical(sql);
      ASSERT_TRUE(physical.ok()) << physical.status();
      EXPECT_TRUE(physical->contains("FullJoinCounts")) << *physical;
      EXPECT_EQ(physical->contains("GroupedFullJoinCounts"), !retain_duplicates) << *physical;
      const auto result = session->Execute(sql);
      ASSERT_TRUE(result.ok()) << result.status();
      ASSERT_EQ(result->table->num_rows(), 1);
      const std::array<std::string_view, 4> expected = {"2", "2", "2",
                                                        retain_duplicates ? "6" : "1"};
      for (int i = 0; i < result->table->num_columns(); ++i) {
        const auto value = result->table->column(i)->GetScalar(0).ValueOrDie();
        ASSERT_EQ(value->is_valid, !empty);
        if (!empty) {
          EXPECT_EQ(value->ToString(), expected[static_cast<std::size_t>(i)]);
        }
      }
    }
  }
}

TEST_F(SessionTest, CompositeFilterIsReleasedBeforeTheMemoryRetry) {
  constexpr int32_t kBuildRows = 30'000;
  constexpr int32_t kProbeRows = 350'000;
  const auto write = [](const std::string& path, int32_t rows) -> arrow::Status {
    arrow::Int32Builder key;
    arrow::Int32Builder tag;
    arrow::Int64Builder value;
    for (int32_t row = 0; row < rows; ++row) {
      ARROW_RETURN_NOT_OK(key.Append(row % kBuildRows));
      ARROW_RETURN_NOT_OK(tag.Append((row % kBuildRows) / 3));
      ARROW_RETURN_NOT_OK(value.Append(row));
    }
    ARROW_ASSIGN_OR_RAISE(auto keys, key.Finish());
    ARROW_ASSIGN_OR_RAISE(auto tags, tag.Finish());
    ARROW_ASSIGN_OR_RAISE(auto values, value.Finish());
    const auto table = arrow::Table::Make(
        arrow::schema({arrow::field("k", arrow::int32()), arrow::field("tag", arrow::int32()),
                       arrow::field("v", arrow::int64())}),
        {keys, tags, values});
    ARROW_ASSIGN_OR_RAISE(auto sink, arrow::io::FileOutputStream::Open(path));
    ARROW_RETURN_NOT_OK(
        parquet::arrow::WriteTable(*table, arrow::default_memory_pool(), sink, 122'880));
    return sink->Close();
  };
  const auto probe = (dir_ / "probe.parquet").string();
  const auto build = (dir_ / "build.parquet").string();
  ASSERT_TRUE(write(probe, kProbeRows).ok());
  ASSERT_TRUE(write(build, kBuildRows).ok());
  constexpr std::string_view kSql =
      "SELECT p.v, COUNT(*) FROM probe p JOIN build b ON p.k=b.k AND p.tag=b.tag GROUP BY p.v";
  const auto profile = [&](std::optional<int64_t> limit) -> arrow::Result<QueryProfile> {
    ARROW_ASSIGN_OR_RAISE(auto session, Session::Make({.threads = 1, .memory_limit = limit}));
    ARROW_RETURN_NOT_OK(session->RegisterParquet("probe", {probe}));
    ARROW_RETURN_NOT_OK(session->RegisterParquet("build", {build}));
    return session->ExplainAnalyze(kSql);
  };
  const auto filter_used = [](const auto& self, const exec::ProfileNode& node) -> bool {
    return std::ranges::any_of(node.metrics(),
                               [](const auto& metric) {
                                 return metric.name == "composite_filter_bypassed_batches";
                               }) ||
           std::ranges::any_of(node.children(),
                               [&](const auto* child) { return self(self, *child); });
  };
  const auto normal = profile(std::nullopt);
  ASSERT_TRUE(normal.ok()) << normal.status();
  EXPECT_TRUE(filter_used(filter_used, *normal->root));
  // The all-hit build reserves 64 KiB for the filter. Place the budget inside that margin.
  constexpr int64_t kHalfFilter = 32'768;
  ASSERT_GT(normal->peak_memory, kHalfFilter);
  const auto retried = profile(normal->peak_memory - kHalfFilter);
  ASSERT_TRUE(retried.ok()) << retried.status();
  EXPECT_EQ(retried->rows, kProbeRows);
  EXPECT_FALSE(filter_used(filter_used, *retried->root));
}

TEST_F(SessionTest, RangeOnlyFilterRetriesWithBloomBeforeChangingJoinOrder) {
  // The outer build saves 256 KiB by skipping its Bloom. That admits the inner
  // build's optional 1 MiB exact key list, leaving too little room for its table.
  constexpr int64_t kRows = 65'536;
  constexpr int64_t kProbeRows = 4 * kRows;
  auto session = Session::Make({.batch_size = 512, .memory_limit = 5'000'000}).ValueOrDie();
  const auto write = [&](const std::string& name, int64_t rows) {
    arrow::Int64Builder key;
    arrow::Int64Builder value;
    for (int64_t row = 0; row < rows; ++row) {
      ASSERT_TRUE(key.Append(rows == kProbeRows ? row % kRows : row).ok());
      ASSERT_TRUE(value.Append(rows == kProbeRows ? row % (kRows + 1) : 1).ok());
    }
    const auto table = arrow::Table::Make(
        arrow::schema({arrow::field("k", arrow::int64()), arrow::field("v", arrow::int64())}),
        {key.Finish().ValueOrDie(), value.Finish().ValueOrDie()});
    const auto path = (dir_ / (name + ".parquet")).string();
    const auto out = arrow::io::FileOutputStream::Open(path).ValueOrDie();
    ASSERT_TRUE(parquet::arrow::WriteTable(*table, arrow::default_memory_pool(), out, 2048).ok());
    ASSERT_TRUE(out->Close().ok());
    ASSERT_TRUE(session->RegisterParquet(name, {path}).ok());
  };
  ASSERT_NO_FATAL_FAILURE(write("probe", kProbeRows));
  ASSERT_NO_FATAL_FAILURE(write("small", kRows));
  ASSERT_NO_FATAL_FAILURE(write("big", kRows + 1));
  constexpr std::string_view kSql =
      "SELECT SUM(s.v + b.v) FROM probe p JOIN small s ON p.k=s.k JOIN big b ON p.v=b.k";
  {
    const auto result = session->Execute(kSql);
    ASSERT_TRUE(result.ok()) << result.status();
    EXPECT_EQ(result->table->column(0)->GetScalar(0).ValueOrDie()->ToString(),
              std::to_string(2 * kProbeRows));
  }
  SessionTrace sink;
  plan::PlannerTrace trace(sink);
  const auto profile = session->ExplainAnalyze(kSql, &trace);
  ASSERT_TRUE(profile.ok()) << profile.status();
  EXPECT_EQ(profile->rows, 1);
  EXPECT_TRUE(sink.Has("runtime", "key_filter_build", "range_only"));
  EXPECT_TRUE(sink.Has("execution", "retry", "disable_speculation"));
  EXPECT_FALSE(sink.Has("execution", "retry", "dpccp_replan"));
  EXPECT_TRUE(std::ranges::any_of(sink.events, [](const auto& event) {
    return event.rule == "speculation" && event.reason == "out_of_memory" &&
           TraceValue(event, "range_only_filter") == 1;
  }));
  EXPECT_TRUE(std::ranges::any_of(sink.events, [](const auto& event) {
    return event.run_id == 2 && event.rule == "key_filter_build" && event.reason == "bloom" &&
           TraceValue(event, "rows") == kRows + 1;
  }));
}

TEST_F(SessionTest, SharedCandidateJoinReleasesItsBuildBeforeMemoryRetry) {
  const auto write = [](const std::string& path, int64_t rows, int64_t start) -> arrow::Status {
    arrow::Int64Builder keys;
    for (int64_t row = 0; row < rows; ++row) {
      ARROW_RETURN_NOT_OK(keys.Append(start + row));
    }
    ARROW_ASSIGN_OR_RAISE(auto values, keys.Finish());
    const auto table =
        arrow::Table::Make(arrow::schema({arrow::field("k", arrow::int64(), false)}), {values});
    ARROW_ASSIGN_OR_RAISE(auto sink, arrow::io::FileOutputStream::Open(path));
    ARROW_RETURN_NOT_OK(
        parquet::arrow::WriteTable(*table, arrow::default_memory_pool(), sink, 128));
    return sink->Close();
  };
  constexpr int64_t kCandidates = 128;
  const auto candidate_path = (dir_ / "candidates.parquet").string();
  const auto probe_path = (dir_ / "probe.parquet").string();
  const auto reject_path = (dir_ / "reject.parquet").string();
  ASSERT_TRUE(write(candidate_path, kCandidates, 0).ok());
  ASSERT_TRUE(write(probe_path, 256, 0).ok());
  ASSERT_TRUE(write(reject_path, 256, kCandidates).ok());
  auto session = Session::Make({.threads = 1}).ValueOrDie();
  ASSERT_TRUE(session->RegisterParquet("c", {candidate_path}).ok());
  ASSERT_TRUE(session->RegisterParquet("p", {probe_path}).ok());
  ASSERT_TRUE(session->RegisterParquet("r", {reject_path}).ok());
  constexpr std::string_view kSql =
      "SELECT c.k FROM c WHERE EXISTS (SELECT 1 FROM p WHERE p.k = c.k) "
      "AND NOT EXISTS (SELECT 1 FROM r WHERE r.k = c.k)";
  const auto answer = session->Execute(kSql);
  ASSERT_TRUE(answer.ok()) << answer.status();
  EXPECT_EQ(answer->table->num_rows(), kCandidates);
  const auto stmt = sql::Parse(kSql);
  ASSERT_TRUE(stmt.has_value());
  // Inject the failure into the original SEMI / ANTI chain. Searching the
  // unnested joins can remove the shared candidate build altogether.
  const auto optimized = plan::BindAndOptimize(*stmt, session->catalog(),
                                               {.join_order = plan::JoinOrderSearch::kDPccp});
  ASSERT_TRUE(optimized.ok()) << optimized.status();
  auto parent = *optimized;
  constexpr auto kParentKey = plan::ColumnId{1'000'000};
  const auto make_node = [](auto node) {
    return std::make_shared<const plan::LogicalNode>(std::move(node));
  };
  parent.root = make_node(plan::JoinNode{
      .kind = plan::JoinKind::kSemi,
      .left = make_node(plan::ScanNode{.table = session->catalog().Find("p"),
                                       .table_name = "p",
                                       .fields = {0},
                                       .ids = {kParentKey}}),
      .right = optimized->root,
      .keys = {{.left = {.index = 0, .id = kParentKey, .type = plan::LogicalType::kBigInt},
                .right = {.index = 0,
                          .id = plan::OutputIds(*optimized->root).front(),
                          .type = plan::LogicalType::kBigInt}}},
      .build = plan::BuildSide::kRight});

  class PhaseFailingPool final : public arrow::ProxyMemoryPool {
   public:
    PhaseFailingPool() : arrow::ProxyMemoryPool(arrow::default_memory_pool()) {}
    arrow::Status Allocate(int64_t bytes, int64_t alignment, std::uint8_t** out) override {
      if (phase != nullptr && std::ranges::contains(phase->metrics(), "survivors_phase_1",
                                                    &exec::ProfileMetric::name)) {
        phase = nullptr;
        return arrow::Status::OutOfMemory("injected survivor index allocation failure");
      }
      return ProxyMemoryPool::Allocate(bytes, alignment, out);
    }

    const exec::ProfileNode* phase = nullptr;
  };
  const auto shared_node = [](const auto& self,
                              const exec::ProfileNode& node) -> const exec::ProfileNode* {
    if (node.name() == "SharedCandidateJoin") {
      return &node;
    }
    for (const auto* child : node.children()) {
      if (const auto* found = self(self, *child)) {
        return found;
      }
    }
    return nullptr;
  };
  constexpr int64_t kLimit = int64_t{8} * 1024 * 1024;
  PhaseFailingPool backend;
  exec::MemoryBudget budget(kLimit, &backend);
  std::vector<bool> attempts;
  const auto run = [&](const plan::LogicalPlan& chosen,
                       MemoryRetryFlags flags) -> arrow::Result<std::shared_ptr<arrow::Table>> {
    auto* const used = flags.speculative;
    EXPECT_EQ(budget.bytes_allocated(), 0);
    attempts.push_back(used != nullptr);
    exec::ProfileNode profile;
    ARROW_ASSIGN_OR_RAISE(auto op, exec::BuildPhysicalPlan(chosen, &profile));
    exec::ExecContext ctx{.pool = &budget, .budget = &budget, .shared_candidates_used = used};
    if (used != nullptr) {
      backend.phase = shared_node(shared_node, profile);
      EXPECT_NE(backend.phase, nullptr);
    }
    auto result = exec::Drain(*op, ctx);
    if (used != nullptr) {
      EXPECT_TRUE(used->load());
      EXPECT_TRUE(result.status().IsOutOfMemory()) << result.status();
      EXPECT_NE(result.status().message().find("injected survivor index"), std::string::npos);
      EXPECT_EQ(backend.phase, nullptr);
    }
    backend.phase = nullptr;
    return result;
  };
  const auto actual = RunWithMemoryFallback(parent, {}, run);
  ASSERT_TRUE(actual.ok()) << actual.status();
  EXPECT_EQ(attempts, (std::vector<bool>{true, false}));
  EXPECT_EQ((*actual)->num_rows(), kCandidates);
}

TEST_F(SessionTest, MultiPartGroupingRetriesPerPartUnderMemoryPressure) {
  constexpr int64_t kRowsPerPart = 1024;
  constexpr int64_t kParts = 133;
  arrow::Int64Builder keys;
  arrow::Int64Builder values;
  for (int64_t row = 0; row < kRowsPerPart * kParts; ++row) {
    ASSERT_TRUE(row % 7 == 0 ? keys.AppendNull().ok() : keys.Append(row % 5).ok());
    ASSERT_TRUE(values.Append(row - 2000).ok());
  }
  const auto table = arrow::Table::Make(
      arrow::schema({arrow::field("k", arrow::int64()), arrow::field("v", arrow::int64())}),
      {keys.Finish().ValueOrDie(), values.Finish().ValueOrDie()});
  const auto path = (dir_ / "groups.parquet").string();
  const auto sink = arrow::io::FileOutputStream::Open(path).ValueOrDie();
  ASSERT_TRUE(
      parquet::arrow::WriteTable(*table, arrow::default_memory_pool(), sink, kRowsPerPart).ok());
  ASSERT_TRUE(sink->Close().ok());
  auto session = Session::Make({.threads = 1}).ValueOrDie();
  ASSERT_TRUE(session->RegisterParquet("events", {path}).ok());

  constexpr std::string_view kSql = "SELECT k, SUM(v) FROM events GROUP BY k";
  const auto profile = session->ExplainAnalyze(kSql);
  ASSERT_TRUE(profile.ok()) << profile.status();
  const auto has_metric = [](const auto& self, const exec::ProfileNode& node, std::string_view name,
                             int64_t value) -> bool {
    return std::ranges::any_of(
               node.metrics(),
               [&](const auto& metric) { return metric.name == name && metric.value == value; }) ||
           std::ranges::any_of(node.children(),
                               [&](const auto* child) { return self(self, *child, name, value); });
  };
  ASSERT_NE(profile->root, nullptr);
  EXPECT_TRUE(has_metric(has_metric, *profile->root, "group_parts_per_task", 32));
  const auto mixed = session->ExplainAnalyze("SELECT k, SUM(v), COUNT(*) FROM events GROUP BY k");
  ASSERT_TRUE(mixed.ok()) << mixed.status();
  ASSERT_NE(mixed->root, nullptr);
  EXPECT_FALSE(has_metric(has_metric, *mixed->root, "group_parts_per_task", 32));
  const auto distinct = session->ExplainAnalyze("SELECT v, SUM(k) FROM events GROUP BY v");
  ASSERT_TRUE(distinct.ok()) << distinct.status();
  ASSERT_NE(distinct->root, nullptr);
  EXPECT_TRUE(has_metric(has_metric, *distinct->root, "group_sample_groups", 4096));
  EXPECT_FALSE(has_metric(has_metric, *distinct->root, "group_parts_per_task", 32));
  const auto expected = session->Execute(kSql);
  ASSERT_TRUE(expected.ok()) << expected.status();
  EXPECT_EQ(expected->table->num_rows(), 6);

  const auto stmt = sql::Parse(kSql);
  ASSERT_TRUE(stmt.has_value());
  const auto bound = plan::Bind(*stmt, session->catalog(), {});
  ASSERT_TRUE(bound.ok()) << bound.status();
  constexpr int64_t kLimit = int64_t{8} * 1024 * 1024;
  exec::MemoryBudget budget(kLimit);
  std::vector<bool> attempts;
  const auto run = [&](const plan::LogicalPlan& chosen,
                       MemoryRetryFlags flags) -> arrow::Result<std::shared_ptr<arrow::Table>> {
    auto* const used = flags.speculative;
    EXPECT_EQ(budget.bytes_allocated(), 0);
    attempts.push_back(used != nullptr);
    ARROW_ASSIGN_OR_RAISE(auto op, exec::BuildPhysicalPlan(chosen));
    exec::ExecContext ctx{.pool = &budget, .budget = &budget, .multi_part_grouping_used = used};
    ARROW_ASSIGN_OR_RAISE(auto result, exec::Drain(*op, ctx));
    if (used == nullptr) {
      return result;
    }
    EXPECT_TRUE(used->load());
    // Simulate a later allocation that cannot fit while the result is still held.
    auto allocation = arrow::AllocateBuffer(kLimit, &budget);
    EXPECT_TRUE(allocation.status().IsOutOfMemory()) << allocation.status();
    if (allocation.ok()) {
      return arrow::Status::Invalid("expected a budget refusal");
    }
    return allocation.status();
  };
  const auto actual = RunWithMemoryFallback(*bound, {}, run);
  ASSERT_TRUE(actual.ok()) << actual.status();
  EXPECT_EQ(attempts, (std::vector<bool>{true, false}));
  EXPECT_TRUE((*actual)->column(0)->Equals(*expected->table->column(0)));
  EXPECT_TRUE((*actual)->column(1)->Equals(*expected->table->column(1)));
}

TEST_F(SessionTest, RankingAndRegroupingReuseTheSameGroupingBuckets) {
  auto session = Session::Make().ValueOrDie();
  // More logical partitions than hash buckets, nullable keys and peers across input parts.
  arrow::Int64Builder tenants;
  arrow::Int64Builder items;
  for (int64_t i = 0; i < 768; ++i) {
    if (i % 9 == 0) {
      ASSERT_TRUE(tenants.AppendNull().ok());
    } else {
      ASSERT_TRUE(tenants.Append(i % 48).ok());
    }
    ASSERT_TRUE(items.Append(i % 11).ok());
  }
  const auto table = arrow::Table::Make(
      arrow::schema({arrow::field("tenant", arrow::int64()), arrow::field("item", arrow::int64())}),
      {tenants.Finish().ValueOrDie(), items.Finish().ValueOrDie()});
  const auto path = (dir_ / "ranked.parquet").string();
  const auto out = arrow::io::FileOutputStream::Open(path).ValueOrDie();
  ASSERT_TRUE(parquet::arrow::WriteTable(*table, arrow::default_memory_pool(), out, 64).ok());
  ASSERT_TRUE(out->Close().ok());
  ASSERT_TRUE(session->RegisterParquet("events", {path}).ok());

  for (const auto* grouping :
       {"GROUP BY item, tenant", "GROUP BY GROUPING SETS ((item,tenant),(tenant),(item),())"}) {
    for (const auto* value : {"COUNT(*)", "SUM(CAST(item AS DECIMAL(26,0)))"}) {
      const std::string grouped =
          std::format("SELECT item, tenant AS k, {} AS n FROM events {}", value, grouping);
      // Negation preserves partition equality over these small integers. Computing it puts
      // a boundary between the grouping and the window, giving an independent serial control.
      const auto ranked = [&](std::string_view key) {
        return std::format(
            "SELECT k,item,n,RANK() OVER (PARTITION BY {} ORDER BY n DESC) AS r "
            "FROM ({}) g",
            key, grouped);
      };
      const auto compare = [&](const std::string& query, const std::string& control) {
        const auto actual = session->Execute(query);
        const auto expected = session->Execute(control);
        ASSERT_TRUE(actual.ok()) << actual.status().ToString();
        ASSERT_TRUE(expected.ok()) << expected.status().ToString();
        EXPECT_TRUE(actual->table->Equals(*expected->table)) << query;
      };
      const auto query = ranked("k");
      const auto control = ranked("-k");
      const std::string ordered = " ORDER BY k,item,n,r";
      ASSERT_NO_FATAL_FAILURE(compare(query + ordered, control + ordered));
      const auto regroup = [](const std::string& input) {
        return "SELECT k,r,COUNT(*) FROM (" + input + ") w WHERE r <= 4 GROUP BY k,r ORDER BY k,r";
      };
      ASSERT_NO_FATAL_FAILURE(compare(regroup(query), regroup(control)));
      const auto profile = session->ExplainAnalyze(regroup(query));
      ASSERT_TRUE(profile.ok()) << profile.status().ToString();
      const auto text = FormatProfile(*profile, ProfileFormat::kJson);
      EXPECT_NE(text.find("\"rank_buckets\":"), std::string::npos);
      EXPECT_NE(text.find("\"group_buckets\":"), std::string::npos);
      if (std::string_view(grouping).contains("GROUPING SETS")) {
        // Only (tenant) is complete within root buckets. (item) and () span buckets.
        EXPECT_TRUE(text.contains("\"colocated_sets\":1")) << text;
      }
      const auto serial = session->ExplainAnalyze(control);
      ASSERT_TRUE(serial.ok()) << serial.status().ToString();
      EXPECT_EQ(FormatProfile(*serial, ProfileFormat::kJson).find("\"rank_buckets\":"),
                std::string::npos);
    }
  }
}

TEST_F(SessionTest, WideDecimalRollupUsesTheVerifiedJoinMultiplicity) {
  auto session = Session::Make().ValueOrDie();
  ASSERT_TRUE(session->RegisterParquet("events", {path_}).ok());
  // Ten input rows fit the DECIMAL(37,0) proof. The other join pairs every row with all ten.
  for (const bool unique : {true, false}) {
    const auto* field = unique ? "AdvEngineID" : "EventDate";
    const auto sql = std::format(
        "SELECT a.AdvEngineID AS k, SUM(CAST(b.AdvEngineID AS DECIMAL(37,0))) AS v "
        "FROM events a LEFT JOIN events b ON a.{} = b.{} GROUP BY ROLLUP(a.AdvEngineID) "
        "ORDER BY k NULLS LAST",
        field, field);
    const auto result = session->Execute(sql);
    ASSERT_TRUE(result.ok()) << result.status();
    ASSERT_EQ(result->types.back(), plan::LogicalType::Decimal(38, 0));
    ASSERT_EQ(result->table->num_rows(), 11);
    const auto& sums = result->table->column(1);
    for (int64_t i = 0; i < 10; ++i) {
      EXPECT_EQ(sums->GetScalar(i).ValueOrDie()->ToString(), std::to_string(unique ? i : 45));
    }
    EXPECT_EQ(sums->GetScalar(10).ValueOrDie()->ToString(), unique ? "45" : "450");
    const auto profile = session->ExplainAnalyze(sql);
    ASSERT_TRUE(profile.ok()) << profile.status();
    const auto json = FormatProfile(*profile, ProfileFormat::kJson);
    const auto visits = std::format("\"local_rows\":{}", unique ? 10 : 200);
    EXPECT_TRUE(json.contains(visits + ",") || json.contains(visits + "}")) << json;
  }
}

TEST_F(SessionTest, RollupChecksEveryWideDecimalCoalesceArm) {
  auto session = Session::Make().ValueOrDie();
  const auto type = arrow::decimal128(26, 0);
  arrow::Decimal128Builder amounts(type);
  arrow::Int64Builder keys;
  for (int i = 0; i < 8; ++i) {
    ASSERT_TRUE(keys.Append(i % 2).ok());
    ASSERT_TRUE(amounts.Append(arrow::Decimal128(i)).ok());
  }
  const auto schema = arrow::schema({arrow::field("k", arrow::int64()), arrow::field("raw", type)});
  const auto data =
      arrow::Table::Make(schema, {keys.Finish().ValueOrDie(), amounts.Finish().ValueOrDie()});
  const auto path = (dir_ / "decimal.parquet").string();
  const auto out = arrow::io::FileOutputStream::Open(path).ValueOrDie();
  ASSERT_TRUE(parquet::arrow::WriteTable(*data, arrow::default_memory_pool(), out, 8).ok());
  ASSERT_TRUE(out->Close().ok());
  ASSERT_TRUE(session->RegisterParquet("samples", {path}).ok());
  // The product and zero have proven bounds. A same-type cast of the file column does not.
  for (const bool checked : {true, false}) {
    const auto sql = std::format(
        "SELECT k, SUM(x) FROM (SELECT k, COALESCE(CAST(k AS DECIMAL(20,0)) * "
        "CAST(k AS DECIMAL(6,0)), {}) AS x FROM samples) s GROUP BY ROLLUP(k)",
        checked ? "0" : "CAST(raw AS DECIMAL(26,0))");
    const auto profile = session->ExplainAnalyze(sql);
    ASSERT_TRUE(profile.ok()) << profile.status();
    const auto json = FormatProfile(*profile, ProfileFormat::kJson);
    const auto visits = std::format("\"local_rows\":{}", checked ? 8 : 16);
    EXPECT_TRUE(json.contains(visits + ",") || json.contains(visits + "}")) << json;
  }
}

TEST_F(SessionTest, WideDecimalRollupKeepsIntermediateOverflowBeforeCancellation) {
  auto session = Session::Make().ValueOrDie();
  ASSERT_TRUE(session->RegisterParquet("events", {path_}).ok());
  // Individual fine groups fit. The grand total overflows on its second row before cancellation.
  const auto result = session->Execute(
      "SELECT k,SUM(v) FROM (SELECT AdvEngineID % 2 AS k, "
      "CASE WHEN AdvEngineID < 2 THEN CAST(90000000000000000000000000000000000000 "
      "AS DECIMAL(38,0)) ELSE CAST(-90000000000000000000000000000000000000 AS DECIMAL(38,0)) "
      "END AS v FROM events WHERE AdvEngineID < 3) t GROUP BY ROLLUP(k) LIMIT 1");
  EXPECT_FALSE(result.ok());
  EXPECT_TRUE(result.status().message().contains("SUM overflow")) << result.status();
}

TEST_F(SessionTest, CountStarFromRegisteredTable) {
  auto session = Session::Make().ValueOrDie();
  ASSERT_TRUE(session->RegisterParquet("events", {path_}).ok());
  auto result = session->Execute("SELECT COUNT(*) FROM events;");
  ASSERT_TRUE(result.ok()) << result.status().ToString();
  ASSERT_EQ(result->table->num_rows(), 1);
  auto col = std::static_pointer_cast<arrow::Int64Array>(result->table->column(0)->chunk(0));
  EXPECT_EQ(col->Value(0), 10);
  EXPECT_EQ(result->names, std::vector<std::string>{"count_star()"});
}

// A union whose first block the condition on it rules out (ADR 0036's X7a) names and types its
// columns as that first block does: the block left, which calls its column z, does not rename it.
TEST_F(SessionTest, AUnionPrunedOfItsFirstBlockKeepsItsNamesAndTypes) {
  auto session = Session::Make().ValueOrDie();
  ASSERT_TRUE(session->RegisterParquet("events", {path_}).ok());
  constexpr std::string_view kSql =
      "SELECT * FROM (SELECT 1 AS k FROM events UNION ALL SELECT 3000000000 AS z FROM events) AS v "
      "WHERE k > 5";
  const auto plan = session->Explain(kSql);
  ASSERT_TRUE(plan.ok()) << plan.status().ToString();
  EXPECT_NE(plan->find("UnionAll inputs=1 columns=[z]"), std::string::npos)
      << "the first block is ruled out:\n"
      << *plan;
  auto result = session->Execute(kSql);
  ASSERT_TRUE(result.ok()) << result.status().ToString();
  EXPECT_EQ(result->names, std::vector<std::string>{"k"});
  EXPECT_EQ(result->types, std::vector<plan::LogicalType>{plan::LogicalType::kBigInt});
  EXPECT_EQ(result->table->schema()->field(0)->name(), "k");
  EXPECT_EQ(result->table->num_rows(), 10) << "the second block's rows, all of them";
}

TEST_F(SessionTest, CountStarFromPath) {
  auto session = Session::Make().ValueOrDie();
  auto result = session->Execute("SELECT COUNT(*) FROM '" + path_ + "'");
  ASSERT_TRUE(result.ok()) << result.status().ToString();
  EXPECT_EQ(
      std::static_pointer_cast<arrow::Int64Array>(result->table->column(0)->chunk(0))->Value(0),
      10);
}

// Filtering a derived join/group must not suppress an error in a join residual evaluated before
// that filter. Integer multiplication overflows on the fixture's matches.
TEST_F(SessionTest, GroupKeyPushdownKeepsJoinResidualErrors) {
  auto session = Session::Make().ValueOrDie();
  ASSERT_TRUE(session->RegisterParquet("events", {path_}).ok());
  for (const char* kind : {"JOIN", "LEFT JOIN"}) {
    for (const bool grouped : {false, true}) {
      const std::string query = std::format(
          "SELECT k FROM (SELECT a.AdvEngineID AS k{} FROM events a {} events b "
          "ON a.EventDate = b.EventDate AND a.AdvEngineID * b.AdvEngineID * "
          "4611686018427387904 > b.AdvEngineID{}) g WHERE k = 0",
          grouped ? ", COUNT(*) AS n" : "", kind, grouped ? " GROUP BY a.AdvEngineID" : "");
      const auto result = session->Execute(query);
      EXPECT_TRUE(result.status().IsExecutionError()) << query << "\n"
                                                      << result.status().ToString();
    }
  }
}

TEST_F(SessionTest, NullRejectedLeftJoinKeepsPreservedInputErrors) {
  auto session = Session::Make().ValueOrDie();
  ASSERT_TRUE(session->RegisterParquet("events", {path_}).ok());
  // Pushing the WHERE filter to the build would make it empty and let an inner join skip a.value.
  const auto result = session->Execute(
      "SELECT a.value FROM "
      "(SELECT AdvEngineID AS k, AdvEngineID * 4611686018427387904 AS value FROM events) a "
      "LEFT JOIN events b ON a.k = b.AdvEngineID WHERE b.AdvEngineID > 10");
  EXPECT_TRUE(result.status().IsExecutionError()) << result.status();
}

TEST_F(SessionTest, NullRejectedLeftJoinKeepsRightInputErrorsWithAnEmptyLeft) {
  auto session = Session::Make().ValueOrDie();
  ASSERT_TRUE(session->RegisterParquet("events", {path_}).ok());
  const auto result = session->Execute(
      "SELECT b.value FROM events a LEFT JOIN "
      "(SELECT AdvEngineID AS k, AdvEngineID * 4611686018427387904 AS value FROM events) b "
      "ON a.AdvEngineID = b.k WHERE a.AdvEngineID < 0 AND b.k >= 0");
  EXPECT_TRUE(result.status().IsExecutionError()) << result.status();
}

TEST_F(SessionTest, RegroupingHasTheSameMatchesWithEitherJoinBuild) {
  const auto write = [&](std::string_view name, const std::shared_ptr<arrow::Table>& table,
                         int64_t part_rows) {
    const auto out = arrow::io::FileOutputStream::Open((dir_ / name).string()).ValueOrDie();
    ASSERT_TRUE(
        parquet::arrow::WriteTable(*table, arrow::default_memory_pool(), out, part_rows).ok());
    ASSERT_TRUE(out->Close().ok());
  };
  arrow::Int32Builder keys;
  arrow::Int64Builder a;
  arrow::Int64Builder b;
  // Two dimension matches for 2, none for 3, and an ordinary join ignores NULL on either side.
  for (const int k : {0, 1, 2, 2, 4, 5, 6, 7}) {
    ASSERT_TRUE(keys.Append(k).ok());
    ASSERT_TRUE(a.Append(k % 2).ok());
    ASSERT_TRUE(b.Append(k % 3).ok());
  }
  ASSERT_TRUE(keys.AppendNull().ok());
  ASSERT_TRUE(a.Append(0).ok());
  ASSERT_TRUE(b.Append(0).ok());
  ASSERT_NO_FATAL_FAILURE(
      write("labels.parquet",
            arrow::Table::Make(
                arrow::schema({arrow::field("k", arrow::int32()), arrow::field("a", arrow::int64()),
                               arrow::field("b", arrow::int64())}),
                {keys.Finish().ValueOrDie(), a.Finish().ValueOrDie(), b.Finish().ValueOrDie()}),
            3));
  arrow::Int32Builder bucket;
  arrow::DoubleBuilder value;
  for (int i = 0; i < 480; ++i) {
    ASSERT_TRUE((i % 19 == 0 ? keys.AppendNull() : keys.Append(i % 8)).ok());
    ASSERT_TRUE(bucket.Append(i % 3).ok());
    ASSERT_TRUE(value.Append(i % 5).ok());
  }
  ASSERT_NO_FATAL_FAILURE(write(
      "readings.parquet",
      arrow::Table::Make(
          arrow::schema({arrow::field("k", arrow::int32()), arrow::field("bucket", arrow::int32()),
                         arrow::field("v", arrow::float64())}),
          {keys.Finish().ValueOrDie(), bucket.Finish().ValueOrDie(), value.Finish().ValueOrDie()}),
      60));
  constexpr std::string_view kSql =
      "SELECT a,b,bucket,n FROM (SELECT a,b,bucket,SUM(v) AS n FROM readings JOIN labels "
      "ON readings.k=labels.k GROUP BY a,b,bucket) g WHERE bucket=2 ORDER BY a,b";
  QueryResult reference;
  // DPccp can exchange this DOUBLE aggregate and exercises both builds.
  // DPhyp keeps it above the join to preserve accumulation order.
  for (const auto search : {plan::JoinOrderSearch::kDPccp, plan::JoinOrderSearch::kCost}) {
    for (const int ratio : {200, 100}) {
      auto session = Session::Make({.build_side_ratio = ratio, .join_order = search}).ValueOrDie();
      ASSERT_TRUE(session->RegisterParquet("labels", {(dir_ / "labels.parquet").string()}).ok());
      ASSERT_TRUE(
          session->RegisterParquet("readings", {(dir_ / "readings.parquet").string()}).ok());
      const auto physical = session->ExplainPhysical(kSql);
      ASSERT_TRUE(physical.ok()) << physical.status();
      EXPECT_EQ(physical->contains("PartGroupAggregate GroupAggregate keys=[labels.a"),
                search == plan::JoinOrderSearch::kCost || ratio == 100)
          << *physical;
      const auto result = session->Execute(kSql);
      ASSERT_TRUE(result.ok()) << result.status();
      ASSERT_GT(result->table->num_rows(), 0);
      if (reference.table == nullptr) {
        reference = *result;
      } else {
        EXPECT_TRUE(reference.table->Equals(*result->table));
      }
    }
  }
}

TEST_F(SessionTest, LimitKeepsALeftJoinFromBufferingItsDuplicateMatches) {
  const auto schema =
      arrow::schema({arrow::field("k", arrow::int64()), arrow::field("v", arrow::int64())});
  const auto write = [&](const std::string& path, int64_t rows) {
    arrow::Int64Builder keys;
    arrow::Int64Builder payload;
    for (int64_t i = 0; i < rows; ++i) {
      ASSERT_TRUE(keys.Append(1).ok());
      ASSERT_TRUE(payload.Append(i).ok());
    }
    const auto table =
        arrow::Table::Make(schema, {keys.Finish().ValueOrDie(), payload.Finish().ValueOrDie()});
    auto file = arrow::io::FileOutputStream::Open(path).ValueOrDie();
    ASSERT_TRUE(parquet::arrow::WriteTable(*table, arrow::default_memory_pool(), file, rows).ok());
    ASSERT_TRUE(file->Close().ok());
  };
  const auto left = (dir_ / "left.parquet").string();
  const auto right = (dir_ / "right.parquet").string();
  ASSERT_NO_FATAL_FAILURE(write(left, 900));
  ASSERT_NO_FATAL_FAILURE(write(right, 2200));

  // Materializing one part's 1.98 million pairs exceeds the budget. A streaming join can
  // return the requested row while it is still probing its first part.
  auto session = Session::Make({.memory_limit = 16'000'000}).ValueOrDie();
  ASSERT_TRUE(session->RegisterParquet("a", {left}).ok());
  ASSERT_TRUE(session->RegisterParquet("b", {right}).ok());
  constexpr std::string_view kSql = "SELECT a.v, b.v FROM a LEFT JOIN b ON a.k = b.k LIMIT 1";
  const auto logical = session->Explain(kSql);
  ASSERT_TRUE(logical.ok()) << logical.status();
  EXPECT_TRUE(logical->contains("Join LEFT build=left")) << *logical;
  const auto physical = session->ExplainPhysical(kSql);
  ASSERT_TRUE(physical.ok()) << physical.status();
  EXPECT_TRUE(physical->contains("Join LEFT build=right")) << *physical;
  const auto result = session->Execute(kSql);
  ASSERT_TRUE(result.ok()) << result.status();
  EXPECT_EQ(result->table->num_rows(), 1);
}

TEST_F(SessionTest, GroupKeyFilterPreservesOverflowInDiscardedDecimalRows) {
  // The second row fits the physical INT32 but exceeds its declared precision. Doubling
  // it overflows DECIMAL(5,1), even though the consumer only wants the first group.
  auto session = Session::Make().ValueOrDie();
  const auto type = arrow::decimal128(4, 1);
  arrow::Decimal128Builder amounts(type);
  arrow::Int32Builder keys;
  ASSERT_TRUE(keys.AppendValues({1, 2}).ok());
  ASSERT_TRUE(amounts.Append(arrow::Decimal128(10)).ok());
  ASSERT_TRUE(amounts.Append(arrow::Decimal128(60000)).ok());
  const auto table = arrow::Table::Make(
      arrow::schema({arrow::field("k", arrow::int32()), arrow::field("v", type)}),
      {keys.Finish().ValueOrDie(), amounts.Finish().ValueOrDie()});
  const auto path = (dir_ / "amounts.parquet").string();
  const auto out = arrow::io::FileOutputStream::Open(path).ValueOrDie();
  parquet::WriterProperties::Builder props;
  props.enable_store_decimal_as_integer();
  ASSERT_TRUE(
      parquet::arrow::WriteTable(*table, arrow::default_memory_pool(), out, 1, props.build()).ok());
  ASSERT_TRUE(out->Close().ok());
  ASSERT_TRUE(session->RegisterParquet("samples", {path}).ok());
  const auto result = session->Execute(
      "SELECT n FROM (SELECT k, MAX((v + v) / 3) AS n FROM samples GROUP BY k) g WHERE k = 1");
  EXPECT_TRUE(result.status().IsExecutionError()) << result.status();
  EXPECT_NE(result.status().ToString().find("Overflow"), std::string::npos) << result.status();
}

TEST_F(SessionTest, GroupKeyInferenceDoesNotSkipFailingSourceComputations) {
  auto session = Session::Make().ValueOrDie();
  const auto write = [&](const std::string& name, int64_t key, int64_t rows) {
    arrow::Int64Builder k;
    arrow::Int64Builder j;
    for (int64_t i = 0; i < rows; ++i) {
      ASSERT_TRUE(k.Append(key).ok());
      ASSERT_TRUE(j.Append(0).ok());
    }
    const auto table = arrow::Table::Make(
        arrow::schema({arrow::field("k", arrow::int64()), arrow::field("j", arrow::int64())}),
        {k.Finish().ValueOrDie(), j.Finish().ValueOrDie()});
    const auto path = (dir_ / (name + ".parquet")).string();
    const auto out = arrow::io::FileOutputStream::Open(path).ValueOrDie();
    ASSERT_TRUE(parquet::arrow::WriteTable(*table, arrow::default_memory_pool(), out, 4).ok());
    ASSERT_TRUE(out->Close().ok());
    ASSERT_TRUE(session->RegisterParquet(name, {path}).ok());
  };
  ASSERT_NO_FATAL_FAILURE(write("a", 4, 2));
  ASSERT_NO_FATAL_FAILURE(write("b", 5, 1));
  // Two keys avoid the existing single-key aggregate runtime filter. Inferring b.k = 4 would
  // empty the right build and skip the overflowing computation on the left entirely.
  std::vector<std::string> queries = {
      "SELECT g.n FROM (SELECT k, j, COUNT(*) * 4611686018427387904 AS n FROM a "
      "WHERE k = 4 GROUP BY k, j) AS g JOIN b ON g.k = b.k AND g.j = b.j",
      "SELECT g.n FROM (SELECT k, j, MAX(k * 4611686018427387904) AS n FROM a "
      "GROUP BY k, j HAVING k = 4) AS g JOIN b ON g.k = b.k AND g.j = b.j",
      // Direct movement through a derived join must preserve the same source barriers, both
      // when inferring an empty build and when the moved predicate itself empties the build.
      "SELECT s.n FROM (SELECT c.k, c.j, c.n FROM "
      "(SELECT k, j, k * 4611686018427387904 AS n FROM a) c "
      "JOIN b ON c.k = b.k AND c.j = b.j) s WHERE s.k = 4",
      "SELECT s.n FROM (SELECT b.k, c.n FROM "
      "(SELECT k, j, k * 4611686018427387904 AS n FROM a) c "
      "JOIN b ON c.k = b.k AND c.j = b.j) s WHERE s.k = 4"};
  // A new fact above an argument computation, or a sibling of a join, must retain the barrier.
  for (const char* kind : {"JOIN", "LEFT JOIN"}) {
    queries.push_back(
        std::format("SELECT s.n FROM (SELECT g.k, g.j, c.n FROM "
                    "(SELECT k, j, COUNT(*) AS q FROM a WHERE k = 4 GROUP BY k, j) g {} "
                    "(SELECT k, j, k * 4611686018427387904 AS n FROM a) c "
                    "ON g.k = c.k AND g.j = c.j) s JOIN b ON s.k = b.k AND s.j = b.j",
                    kind));
  }
  for (const auto& query : queries) {
    const auto result = session->Execute(query);
    EXPECT_TRUE(result.status().IsExecutionError()) << query << "\n" << result.status().ToString();
  }
}

TEST_F(SessionTest, InferredJoinKeysPreserveCheckedAggregateErrorsOnEitherInput) {
  arrow::Int64Builder keys;
  arrow::Int64Builder tags;
  const auto type = arrow::decimal128(38, 0);
  arrow::Decimal128Builder values(type);
  ASSERT_TRUE(keys.AppendValues({1, 2, 2}).ok());
  ASSERT_TRUE(tags.AppendValues({0, 0, 0}).ok());
  ASSERT_TRUE(values.Append(arrow::Decimal128(1)).ok());
  const auto largest = arrow::Decimal128::GetMaxValue(38);
  ASSERT_TRUE(values.Append(largest).ok());
  ASSERT_TRUE(values.Append(largest).ok());
  const auto table = arrow::Table::Make(
      arrow::schema({arrow::field("k", arrow::int64()), arrow::field("j", arrow::int64()),
                     arrow::field("v", type)}),
      {keys.Finish().ValueOrDie(), tags.Finish().ValueOrDie(), values.Finish().ValueOrDie()});
  const auto path = (dir_ / "wide.parquet").string();
  const auto file = arrow::io::FileOutputStream::Open(path).ValueOrDie();
  ASSERT_TRUE(parquet::arrow::WriteTable(*table, arrow::default_memory_pool(), file, 4).ok());
  ASSERT_TRUE(file->Close().ok());

  SessionOptions options;
  options.build_side_ratio = 100'000;  // Build on the right; two keys avoid the runtime key filter.
  auto session = Session::Make(options).ValueOrDie();
  ASSERT_TRUE(session->RegisterParquet("t", {path}).ok());
  for (const char* query :
       {// Inferring k=2 on the right would empty the build and skip the overflowing probe.
        "SELECT a.n FROM (SELECT k, j, SUM(v) AS n FROM t WHERE k=2 GROUP BY k,j) a "
        "JOIN (SELECT k,j FROM t WHERE k=1) b ON a.k=b.k AND a.j=b.j",
        // Inferring k=1 below the right aggregate would exclude its overflowing group.
        "SELECT b.n FROM (SELECT k,j,COUNT(*) AS n FROM t WHERE k=1 GROUP BY k,j) a "
        "JOIN (SELECT k,j,SUM(v) AS n FROM t GROUP BY k,j) b ON a.k=b.k AND a.j=b.j"}) {
    SCOPED_TRACE(query);
    const auto result = session->Execute(query);
    EXPECT_TRUE(result.status().IsExecutionError()) << result.status().ToString();
    EXPECT_NE(result.status().ToString().find("overflow"), std::string::npos);
  }
  // A consumer's own grouping-key predicate may still exclude that group.
  const auto direct =
      session->Execute("SELECT n FROM (SELECT k, SUM(v) AS n FROM t GROUP BY k) g WHERE k=1");
  ASSERT_TRUE(direct.ok()) << direct.status().ToString();
  EXPECT_EQ(direct->table->num_rows(), 1);
}

TEST_F(SessionTest, ClickBenchOverrideAppliesOnlyWhenColumnExists) {
  SessionOptions options;
  options.default_overrides.emplace_back("eventdate",
                                         plan::LogicalType::kDate);  // case-insensitive
  auto session = Session::Make(options).ValueOrDie();
  ASSERT_TRUE(session->RegisterParquet("events", {path_}).ok());
  const auto table = session->catalog().Find("EVENTS");
  ASSERT_NE(table, nullptr);
  EXPECT_EQ(table->schema()->GetFieldByName("EventDate")->type()->id(), arrow::Type::DATE32);
}

TEST_F(SessionTest, ErrorsCarryKinds) {
  auto session = Session::Make().ValueOrDie();
  auto parse = session->Execute("SELEC 1");
  ASSERT_FALSE(parse.ok());
  ASSERT_NE(plan::GetSqlError(parse.status()), nullptr);

  auto missing_table = session->Execute("SELECT COUNT(*) FROM nope");
  EXPECT_EQ(plan::GetSqlError(missing_table.status())->kind(), plan::SqlErrorDetail::Kind::kBind);

  auto io = session->Execute("SELECT COUNT(*) FROM '/nonexistent/x.parquet'");
  EXPECT_TRUE(io.status().IsIOError());
  EXPECT_EQ(plan::GetSqlError(io.status()), nullptr);
}

TEST_F(SessionTest, ExplainJsonOwnsAllThreePlansBeyondTheSession) {
  auto session = Session::Make().ValueOrDie();
  ASSERT_TRUE(session->RegisterParquet("t", {path_}).ok());
  constexpr std::string_view kSql = "SELECT COUNT(*) FROM t WHERE AdvEngineID > 2";
  const auto logical = session->ExplainJson(kSql).ValueOrDie();
  const auto physical = session->ExplainJson(kSql, ExplainMode::kPhysical).ValueOrDie();
  const auto analyzed = session->ExplainJson(kSql, ExplainMode::kAnalyze).ValueOrDie();
  const auto logical_text = session->Explain(kSql).ValueOrDie();
  const auto physical_text = session->ExplainPhysical(kSql).ValueOrDie();
  session.reset();

  for (const auto* document : {&logical, &physical, &analyzed}) {
    EXPECT_EQ(document->at("output").text(), "Output: count_star():BIGINT");
    EXPECT_EQ(FormatPlan(*document, ProfileFormat::kJson), document->Dump() + '\n');
    EXPECT_EQ(document->at("plan").at("inputs").array().size(), 1U);
  }
  EXPECT_EQ(FormatPlan(logical), logical_text);
  EXPECT_EQ(FormatPlan(physical), physical_text);
  EXPECT_EQ(logical.at("plan").find("per_part"), nullptr);
  EXPECT_EQ(physical.at("plan").find("metrics"), nullptr);
  EXPECT_EQ(physical.at("plan").at("name").text(), analyzed.at("plan").at("name").text());
  EXPECT_EQ(analyzed.at("rows").integer(), 1);
  EXPECT_TRUE(FormatPlan(analyzed).contains("Total: time="));
}

TEST_F(SessionTest, ExplainShowsRowCount) {
  auto session = Session::Make().ValueOrDie();
  ASSERT_TRUE(session->RegisterParquet("t", {path_}).ok());
  auto text = session->Explain("SELECT COUNT(*) FROM t");
  ASSERT_TRUE(text.ok()) << text.status().ToString();
  EXPECT_EQ(*text,
            "Output: count_star():BIGINT\nRowCount table=t source=parquet(files=1, rows=10)\n");
}

// ExplainAnalyze runs the query (the rows of Execute, dropped) and profiles every physical
// operator: the text has the Output and Total lines, then one line per operator with its rows and
// time in brackets; the JSON is one object; errors are those of Execute. The same counts on 1 and
// 4 threads.
TEST_F(SessionTest, ExplainAnalyzeProfilesTheQuery) {
  const std::string sql =
      "SELECT AdvEngineID, COUNT(*) FROM t WHERE AdvEngineID > 2 GROUP BY AdvEngineID "
      "ORDER BY AdvEngineID LIMIT 5";
  std::string counts;
  for (const int threads : {1, 4}) {
    auto session = Session::Make({.threads = threads}).ValueOrDie();
    ASSERT_TRUE(session->RegisterParquet("t", {path_}).ok());
    const auto result = session->Execute(sql);
    ASSERT_TRUE(result.ok()) << result.status().ToString();
    const auto profile = session->ExplainAnalyze(sql);
    ASSERT_TRUE(profile.ok()) << profile.status().ToString();
    EXPECT_EQ(profile->rows, result->table->num_rows());
    EXPECT_EQ(profile->threads, threads);
    EXPECT_GT(profile->peak_memory, 0);
    EXPECT_EQ(profile->root->cpu_clock(), &exec::ThreadCpuTime);
    EXPECT_EQ(profile->output, "Output: AdvEngineID:SMALLINT count_star():BIGINT");

    const std::string text = FormatProfile(*profile, ProfileFormat::kText);
    std::vector<std::string> lines;
    for (std::size_t start = 0; start < text.size();) {
      const std::size_t end = text.find('\n', start);
      lines.push_back(text.substr(start, end - start));
      start = end + 1;
    }
    ASSERT_GE(lines.size(), 5U) << text;
    EXPECT_EQ(lines[0], profile->output);
    EXPECT_TRUE(lines[1].starts_with("Total: time=")) << lines[1];
    EXPECT_TRUE(lines[1].contains(" cpu=")) << lines[1];
    EXPECT_NE(lines[1].find(std::format(" rows=5 peak_memory=")), std::string::npos) << lines[1];
    std::string these;
    for (std::size_t i = 2; i < lines.size(); ++i) {
      EXPECT_NE(lines[i].find("  [rows="), std::string::npos) << lines[i];
      EXPECT_TRUE(lines[i].contains(" cpu=")) << lines[i];
      EXPECT_TRUE(lines[i].ends_with(']')) << lines[i];
      // The operator and its rows, which do not depend on the threads.
      const std::size_t rows = lines[i].find("[rows=");
      these += lines[i].substr(0, lines[i].find_first_not_of(' ')) +
               lines[i].substr(lines[i].find_first_not_of(' '),
                               lines[i].find(' ', lines[i].find_first_not_of(' ')) -
                                   lines[i].find_first_not_of(' ')) +
               " " + lines[i].substr(rows, lines[i].find(' ', rows) - rows) + "\n";
    }
    if (counts.empty()) {
      counts = these;
      EXPECT_NE(counts.find("PartGroupAggregate [rows=7"), std::string::npos) << counts;
    } else {
      EXPECT_EQ(these, counts);
    }

    const std::string json = FormatProfile(*profile, ProfileFormat::kJson);
    EXPECT_TRUE(json.starts_with(R"({"output":"Output: AdvEngineID:SMALLINT)")) << json;
    EXPECT_NE(json.find(std::format(R"("rows":5,"peak_memory_bytes":)")), std::string::npos);
    EXPECT_NE(json.find(std::format(R"("threads":{},"plan":{{"name":)", threads)),
              std::string::npos)
        << json;
    EXPECT_TRUE(json.ends_with("]}}\n")) << json;

    EXPECT_EQ(session->ExplainAnalyze("SELECT nope FROM t").status().ToString(),
              session->Execute("SELECT nope FROM t").status().ToString());
  }
}

TEST_F(SessionTest, JoinProfileJsonShowsOneEstimateAcrossAllParts) {
  auto session = Session::Make({.threads = 1}).ValueOrDie();
  ASSERT_TRUE(session->RegisterParquet("t", {path_}).ok());
  for (const bool full : {false, true}) {
    const auto sql = std::format(
        "SELECT a.AdvEngineID, b.AdvEngineID FROM t a {} JOIN t b ON a.AdvEngineID=b.AdvEngineID",
        full ? "FULL" : "INNER");
    const auto profile = session->ExplainAnalyze(sql);
    ASSERT_TRUE(profile.ok()) << profile.status();
    EXPECT_EQ(profile->rows, 10);
    // Both sides have ten unique keys spread across three parts. The FULL
    // estimate adds both input sizes to the estimated ten matching pairs.
    const auto json = FormatProfile(*profile, ProfileFormat::kJson);
    const auto estimate = json.find(R"("estimated_rows":)");
    ASSERT_NE(estimate, std::string::npos) << json;
    EXPECT_EQ(json.find(R"("estimated_rows":)", estimate + 1), std::string::npos);
    const auto owner = json.rfind(R"("name":)", estimate);
    ASSERT_NE(owner, std::string::npos);
    EXPECT_TRUE(
        json.substr(owner).starts_with(full ? R"("name":"RightJoin")" : R"("name":"HashJoin")"))
        << json;
    if (!full) {
      EXPECT_LT(json.find(R"("name":"PartUnion")"), owner) << json;
      EXPECT_TRUE(json.substr(owner, estimate - owner).contains(R"("per_part":true)")) << json;
    }
    EXPECT_EQ(json.substr(estimate, json.find_first_of(",}", estimate) - estimate),
              full ? R"("estimated_rows":30)" : R"("estimated_rows":10)")
        << json;
    EXPECT_FALSE(FormatProfile(*profile, ProfileFormat::kText).contains("estimated_rows"));
  }
}

// `explain --physical` is the plan `explain --analyze` profiles, without what only a run can
// measure: strip the brackets off the profile's text and the two are the same tree, line for line.
// It is the comparison that keeps the two renderings from drifting apart, and the query is one
// whose scan a run would have to open parts of.
TEST_F(SessionTest, ExplainPhysicalIsTheProfiledPlanWithoutTheCounters) {
  const std::string sql =
      "SELECT AdvEngineID, COUNT(*) FROM t WHERE AdvEngineID > 2 GROUP BY AdvEngineID "
      "ORDER BY AdvEngineID LIMIT 5";
  auto session = Session::Make({.threads = 4}).ValueOrDie();
  ASSERT_TRUE(session->RegisterParquet("t", {path_}).ok());
  const auto physical = session->ExplainPhysical(sql);
  ASSERT_TRUE(physical.ok()) << physical.status().ToString();
  // The planner's decisions are what the lines are for: this one pushes its predicate into the
  // scan, which the logical plan of Explain cannot show.
  EXPECT_NE(physical->find("pushed predicate"), std::string::npos) << *physical;

  SessionTrace sink;
  plan::PlannerTrace trace(sink, {.rule = "validation"});
  const auto profile = session->ExplainAnalyze(sql, &trace);
  ASSERT_TRUE(profile.ok()) << profile.status().ToString();
  EXPECT_TRUE(sink.Has("storage", "validation", "first_footer"));
  EXPECT_TRUE(sink.Has("storage", "validation", "reuse_version"));
  EXPECT_TRUE(sink.Has("storage", "validation", "final_footer"));
  for (const auto& event : sink.events) {
    if (event.phase == "storage") {
      EXPECT_EQ(event.rule, "validation");
      EXPECT_EQ(event.run_id, 1U);
      EXPECT_EQ(TraceValue(event, "table_id"), 1);
    }
  }
  std::string stripped;
  const std::string text = FormatProfile(*profile, ProfileFormat::kText);
  for (std::size_t start = 0; start < text.size();) {
    const std::size_t end = text.find('\n', start);
    const std::string line = text.substr(start, end - start);
    start = end == std::string::npos ? text.size() : end + 1;
    if (line.starts_with("Total: ")) {
      continue;  // a run's own line, which a plan has nothing to put in
    }
    const std::size_t counters = line.find("  [rows=");
    stripped += line.substr(0, counters == std::string::npos ? line.size() : counters) + '\n';
  }
  EXPECT_EQ(*physical, stripped);
}

// Explain shows the optimized plan of every bound query: pruned scans, folded literals.
TEST_F(SessionTest, ExplainShowsTheOptimizedPlan) {
  SessionOptions options;
  options.default_overrides.emplace_back("EventDate", plan::LogicalType::kDate);
  auto session = Session::Make(options).ValueOrDie();
  ASSERT_TRUE(session->RegisterParquet("t", {path_}).ok());
  auto text = session->Explain(
      "SELECT MIN(EventDate) AS first, SUM(advengineid) FROM t WHERE AdvEngineID > 0.5 AND "
      "EventDate < '2013-07-16'");
  ASSERT_TRUE(text.ok()) << text.status().ToString();
  EXPECT_EQ(*text,
            "Output: first:DATE sum(advengineid):HUGEINT\n"
            "Aggregate MIN(EventDate), SUM(AdvEngineID)\n"
            "└─Filter AdvEngineID >= 1 AND EventDate < DATE '2013-07-16'\n"
            "  └─Scan table=t source=parquet(files=1, rows=10) columns=[AdvEngineID, EventDate]\n");
}

// The rows of a result as canonical text (engine::FormatValue), one vector per row.
std::vector<std::vector<std::string>> Rows(const QueryResult& result) {
  const auto& table = *result.table;
  std::vector<std::vector<std::string>> rows(static_cast<std::size_t>(table.num_rows()));
  for (int c = 0; c < table.num_columns(); ++c) {
    std::size_t row = 0;
    for (const auto& chunk : table.column(c)->chunks()) {
      for (int64_t i = 0; i < chunk->length(); ++i, ++row) {
        rows.at(row).push_back(
            FormatValue(*chunk, i, result.types.at(static_cast<std::size_t>(c))));
      }
    }
  }
  return rows;
}

TEST_F(SessionTest, ScalarEqualityOnJoinBuildKeepsTheScalarCardinalityCheck) {
  auto session = Session::Make().ValueOrDie();
  ASSERT_TRUE(session->RegisterParquet("events", {path_}).ok());
  const auto query = [](std::string_view dimension, std::string_view scalar,
                        std::string_view other) {
    return std::format(
        "SELECT f.AdvEngineID FROM events f "
        "JOIN events d ON f.AdvEngineID = d.AdvEngineID "
        "JOIN events e ON f.AdvEngineID = e.AdvEngineID "
        "WHERE d.AdvEngineID < {} AND e.AdvEngineID < {} AND d.EventDate = "
        "(SELECT s.EventDate FROM events s WHERE {}) ORDER BY f.AdvEngineID",
        dimension, other, scalar);
  };
  const std::string one = query("3", "s.AdvEngineID = 1", "5");
  const auto plan = session->Explain(one);
  ASSERT_TRUE(plan.ok()) << plan.status();
  ASSERT_TRUE(plan->contains("Join INNER")) << *plan;
  ASSERT_TRUE(plan->contains("Join ONE-ROW")) << *plan;
  EXPECT_LT(plan->find("Join INNER"), plan->find("Join ONE-ROW")) << *plan;
  const auto selected = session->Execute(one);
  ASSERT_TRUE(selected.ok()) << selected.status();
  EXPECT_EQ(Rows(*selected), (std::vector<std::vector<std::string>>{{"0"}, {"1"}, {"2"}}));
  const auto empty = session->Execute(query("3", "s.AdvEngineID < 0", "5"));
  ASSERT_TRUE(empty.ok()) << empty.status();
  EXPECT_TRUE(Rows(*empty).empty());
  for (const auto& [dimension, other] :
       {std::pair{"0", "5"}, std::pair{"3", "0"}, std::pair{"3", "5"}}) {
    const auto invalid = session->Execute(query(dimension, "s.AdvEngineID < 2", other));
    EXPECT_TRUE(invalid.status().IsExecutionError()) << invalid.status();
    EXPECT_NE(invalid.status().message().find("More than one row"), std::string::npos)
        << invalid.status();
  }
}

TEST_F(SessionTest, RetriesOriginalJoinOrderWhenTheScalarBuildExceedsTheBudget) {
  constexpr int64_t kLimit = int64_t{4} * 1024 * 1024;
  constexpr int64_t kFactRows = 2'000'000;
  constexpr int64_t kDimensionRows = 250'000;
  constexpr int64_t kSiblingRows = 10'000;
  constexpr int64_t kRowsPerPart = 122'880;
  auto session =
      Session::Make({.memory_limit = kLimit, .join_order = plan::JoinOrderSearch::kGreedy})
          .ValueOrDie();
  const auto write = [&](std::string_view name,
                         const std::shared_ptr<arrow::Table>& table) -> arrow::Status {
    const auto path = (dir_ / std::format("{}.parquet", name)).string();
    ARROW_ASSIGN_OR_RAISE(const auto file, arrow::io::FileOutputStream::Open(path));
    ARROW_RETURN_NOT_OK(
        parquet::arrow::WriteTable(*table, arrow::default_memory_pool(), file, kRowsPerPart));
    ARROW_RETURN_NOT_OK(file->Close());
    return session->RegisterParquet(std::string(name), {path});
  };
  const auto constant = [](int64_t value, int64_t rows) {
    return arrow::MakeArrayFromScalar(arrow::Int64Scalar(value), rows).ValueOrDie();
  };
  const auto field = [](std::string name) { return arrow::field(std::move(name), arrow::int64()); };

  arrow::Int64Builder dimension_keys;
  arrow::Int64Builder sibling_keys;
  ASSERT_TRUE(dimension_keys.Reserve(kFactRows).ok());
  ASSERT_TRUE(sibling_keys.Reserve(kFactRows).ok());
  for (int64_t i = 0; i < kFactRows; ++i) {
    dimension_keys.UnsafeAppend(i);
    sibling_keys.UnsafeAppend(i % 10);
  }
  ASSERT_TRUE(write("fact", arrow::Table::Make(arrow::schema({field("dk"), field("sk")}),
                                               {dimension_keys.Finish().ValueOrDie(),
                                                sibling_keys.Finish().ValueOrDie()}))
                  .ok());
  ASSERT_TRUE(write("dimension",
                    arrow::Table::Make(arrow::schema({field("dk"), field("label")}),
                                       {constant(0, kDimensionRows), constant(1, kDimensionRows)}))
                  .ok());

  arrow::Int64Builder keys;
  arrow::Int64Builder markers;
  ASSERT_TRUE(keys.Reserve(kSiblingRows).ok());
  ASSERT_TRUE(markers.Reserve(kSiblingRows).ok());
  for (int64_t i = 0; i < kSiblingRows; ++i) {
    keys.UnsafeAppend(i % 10);
    markers.UnsafeAppend(2 * (i % 2));
  }
  ASSERT_TRUE(write("sibling",
                    arrow::Table::Make(arrow::schema({field("sk"), field("marker")}),
                                       {keys.Finish().ValueOrDie(), markers.Finish().ValueOrDie()}))
                  .ok());
  ASSERT_TRUE(
      write("setting", arrow::Table::Make(arrow::schema({field("label")}), {constant(1, 1)})).ok());

  constexpr std::string_view kSql =
      "SELECT COUNT(*) FROM fact f JOIN dimension d ON f.dk = d.dk "
      "JOIN sibling s ON f.sk = s.sk WHERE s.marker = 1 "
      "AND d.label = (SELECT MIN(label) FROM setting)";
  const auto planned = session->Explain(kSql);
  ASSERT_TRUE(planned.ok()) << planned.status();
  ASSERT_TRUE(planned->contains("Join ONE-ROW")) << *planned;
  EXPECT_LT(planned->find("Join INNER"), planned->find("Join ONE-ROW")) << *planned;

  // The sibling build is empty. The original plan reaches it before allocating the dimension.
  const auto result = session->Execute(kSql);
  ASSERT_TRUE(result.ok()) << result.status();
  EXPECT_EQ(Rows(*result), (std::vector<std::vector<std::string>>{{"0"}}));
  const auto profile = session->ExplainAnalyze(kSql);
  ASSERT_TRUE(profile.ok()) << profile.status();
  const auto executed = FormatProfile(*profile, ProfileFormat::kText);
  ASSERT_TRUE(executed.contains("ONE-ROW")) << executed;
  EXPECT_LT(executed.find("ONE-ROW"), executed.find("INNER")) << executed;
}

struct DecimalJoinInputs {
  fs::path directory;
  std::unique_ptr<Session> control =
      Session::Make({.join_order = plan::JoinOrderSearch::kDPccp}).ValueOrDie();
  std::unique_ptr<Session> search =
      Session::Make({.join_order = plan::JoinOrderSearch::kDPhyp}).ValueOrDie();

  void Write(const std::string& name, int rows, int first_key, int precision,
             int odd_amount = 10000) const {
    arrow::Int64Builder keys;
    arrow::Int64Builder values;
    arrow::Decimal128Builder amounts(arrow::decimal128(precision, 2));
    for (int i = 0; i < rows; ++i) {
      ASSERT_TRUE(keys.Append(first_key + (i % 2)).ok());
      ASSERT_TRUE(values.Append(i % 2).ok());
      // Fits the physical INT32 but rescaling to DECIMAL(5,3) fails.
      ASSERT_TRUE(amounts.Append(arrow::Decimal128(i % 2 == 0 ? 10000 : odd_amount)).ok());
    }
    const auto table = arrow::Table::Make(
        arrow::schema({arrow::field("k", arrow::int64()), arrow::field("v", arrow::int64()),
                       arrow::field("amount", amounts.type())}),
        {keys.Finish().ValueOrDie(), values.Finish().ValueOrDie(), amounts.Finish().ValueOrDie()});
    const auto path = (directory / (name + ".parquet")).string();
    const auto out = arrow::io::FileOutputStream::Open(path).ValueOrDie();
    parquet::WriterProperties::Builder props;
    props.enable_store_decimal_as_integer();
    ASSERT_TRUE(
        parquet::arrow::WriteTable(*table, arrow::default_memory_pool(), out, rows, props.build())
            .ok());
    ASSERT_TRUE(out->Close().ok());
    ASSERT_TRUE(control->RegisterParquet(name, {path}).ok());
    ASSERT_TRUE(search->RegisterParquet(name, {path}).ok());
  }
};

TEST_F(SessionTest, CorrelatedCountPreservesTheFirstDecimalCastError) {
  const DecimalJoinInputs inputs{.directory = dir_};
  // Both amounts exceed their declared precision. A preserved build would emit
  // the match for key 2 (110.00) before the unmatched first row (100.00).
  ASSERT_NO_FATAL_FAILURE(inputs.Write("bindings", 2, 1, 4, 11000));
  ASSERT_NO_FATAL_FAILURE(inputs.Write("details", 20, 2, 4));
  for (const auto* value :
       {"CAST(o.amount AS DECIMAL(5,3))", "CASE WHEN o.k > 0 THEN o.amount ELSE 1.234 END"}) {
    const auto sql = std::format(
        "SELECT {}, (SELECT COUNT(*) FROM details i WHERE i.k = o.k) FROM bindings o", value);
    SCOPED_TRACE(sql);
    for (auto* session : {inputs.control.get(), inputs.search.get()}) {
      const auto result = session->Execute(sql);
      ASSERT_TRUE(result.status().IsExecutionError()) << result.status();
      EXPECT_TRUE(
          result.status().message().contains("Casting value \"100.00\" to type DECIMAL(5,3)"))
          << result.status();
    }
  }
}

TEST_F(SessionTest, DPhypPreservesSkippedAndReachedDecimalCastErrors) {
  const DecimalJoinInputs inputs{.directory = dir_};
  // The grouped build estimates are 12 under DPccp and 13 under greedy.
  // The tie with d flips the build, exposing its cast even when a and b are disjoint.
  ASSERT_NO_FATAL_FAILURE(inputs.Write("a", 6, 0, 4));
  ASSERT_NO_FATAL_FAILURE(inputs.Write("b", 3, 2, 4));
  ASSERT_NO_FATAL_FAILURE(inputs.Write("c", 3, 0, 4));
  ASSERT_NO_FATAL_FAILURE(inputs.Write("d", 13, 0, 4));
  for (const bool empty : {true, false}) {
    const auto sql = std::format(
        "SELECT t.x FROM (SELECT a.k FROM a JOIN {} b ON a.k = b.k JOIN c ON b.v = c.k "
        "GROUP BY a.k, a.v, b.v) s JOIN (SELECT k, CAST(amount AS DECIMAL(5,3)) AS x FROM d) t "
        "ON s.k = t.k",
        empty ? "b" : "c");
    const auto baseline = inputs.control->Execute(sql);
    plan::JoinSearchStats stats;
    const auto actual = inputs.search->Execute(sql, &stats);
    if (empty) {
      ASSERT_TRUE(baseline.ok()) << baseline.status();
      ASSERT_TRUE(actual.ok()) << actual.status();
      EXPECT_EQ(actual->table->num_rows(), 0);
      EXPECT_TRUE(stats.legacy_fallback);
    } else {
      ASSERT_TRUE(baseline.status().IsExecutionError()) << baseline.status();
      EXPECT_EQ(actual.status().ToString(), baseline.status().ToString());
    }
  }
}

TEST_F(SessionTest, DPhypPreservesDecimalCastErrorsWhenPlacingPartialAggregates) {
  const DecimalJoinInputs inputs{.directory = dir_};
  // 100.00 fits DECIMAL(5,2) and exceeds the declared precision of DECIMAL(4,2).
  // Neither value fits DECIMAL(5,3). The dimension has either all keys or none.
  ASSERT_NO_FATAL_FAILURE(inputs.Write("valid", 6, 0, 5));
  ASSERT_NO_FATAL_FAILURE(inputs.Write("oversized", 6, 0, 4));
  ASSERT_NO_FATAL_FAILURE(inputs.Write("matches", 13, 0, 5));
  ASSERT_NO_FATAL_FAILURE(inputs.Write("disjoint", 13, 2, 5));
  for (const auto* facts : {"valid", "oversized"}) {
    for (const bool matched : {false, true}) {
      for (const bool blocked : {false, true}) {
        // The partial evaluates the cast even on discarded rows (D25).
        // COUNT(DISTINCT) keeps the computation above the join.
        const auto sql = std::format(
            "SELECT b.k, MIN(CAST(a.amount AS DECIMAL(5,3))) FROM {} a "
            "JOIN {} b ON a.k = b.k GROUP BY b.k{}",
            facts, matched ? "matches" : "disjoint",
            blocked ? " HAVING COUNT(DISTINCT a.k) > 0" : "");
        SCOPED_TRACE(sql);
        const auto baseline = inputs.control->Execute(sql);
        const auto actual = inputs.search->Execute(sql);
        if (blocked && !matched) {
          ASSERT_TRUE(baseline.ok()) << baseline.status();
          ASSERT_TRUE(actual.ok()) << actual.status();
          EXPECT_EQ(baseline->table->num_rows(), 0);
          EXPECT_EQ(actual->table->num_rows(), 0);
        } else {
          ASSERT_TRUE(baseline.status().IsExecutionError()) << baseline.status();
          EXPECT_TRUE(baseline.status().message().contains("out of range")) << baseline.status();
          EXPECT_EQ(actual.status().ToString(), baseline.status().ToString());
        }
      }
    }
  }
}

TEST_F(SessionTest, DPhypKeepsCheckedAggregateAndCastErrorsAboveAFanout) {
  auto control = Session::Make({.join_order = plan::JoinOrderSearch::kDPccp}).ValueOrDie();
  auto search = Session::Make({.join_order = plan::JoinOrderSearch::kDPhyp}).ValueOrDie();
  ASSERT_TRUE(control->RegisterParquet("t", {path_}).ok());
  ASSERT_TRUE(search->RegisterParquet("t", {path_}).ok());
  const std::string fanout =
      " FROM t a JOIN t b ON a.EventDate = b.EventDate "
      "WHERE EXISTS (SELECT 1 FROM t c WHERE c.AdvEngineID = a.AdvEngineID)";
  plan::JoinSearchStats stats;
  const auto sorted =
      "SELECT a.AdvEngineID, b.AdvEngineID" + fanout + " ORDER BY a.AdvEngineID, b.AdvEngineID";
  const auto expected = control->Execute(sorted);
  const auto actual = search->Execute(sorted, &stats);
  ASSERT_TRUE(expected.ok()) << expected.status();
  ASSERT_TRUE(actual.ok()) << actual.status();
  EXPECT_EQ(stats.changed, 1U);
  EXPECT_EQ(Rows(*actual), Rows(*expected));
  for (const auto* select :
       {"SELECT SUM(CASE WHEN a.AdvEngineID < 2 THEN "
        "CAST(90000000000000000000000000000000000000 AS DECIMAL(38,0)) ELSE NULL END)",
        "SELECT SUM(CAST(a.AdvEngineID * 10000 AS SMALLINT))"}) {
    const auto baseline = control->Execute(select + fanout);
    ASSERT_TRUE(baseline.status().IsExecutionError()) << baseline.status();
    const auto guarded = search->Execute(select + fanout, &stats);
    EXPECT_EQ(guarded.status().ToString(), baseline.status().ToString());
    EXPECT_EQ(stats.completed, 0U);
  }
}

TEST_F(SessionTest, DPhypPlansRowSlicesOnceAndPreservesCheckedErrors) {
  auto control = Session::Make({.join_order = plan::JoinOrderSearch::kDPccp}).ValueOrDie();
  auto search = Session::Make({.join_order = plan::JoinOrderSearch::kDPhyp}).ValueOrDie();
  ASSERT_TRUE(control->RegisterParquet("t", {path_}).ok());
  ASSERT_TRUE(search->RegisterParquet("t", {path_}).ok());
  const std::string joins =
      " FROM t a JOIN t b ON a.AdvEngineID = b.AdvEngineID "
      "JOIN t c ON b.AdvEngineID = c.AdvEngineID";
  plan::JoinSearchStats stats;
  plan::JoinSearchDetails details;
  const auto sliced = [&](const std::string& sql) {
    SCOPED_TRACE(sql);
    const auto expected = control->Execute(sql);
    auto actual = search->Execute(sql, &stats, &details);
    EXPECT_EQ(actual.status().ToString(), expected.status().ToString());
    if (expected.ok() && actual.ok()) {
      EXPECT_EQ(Rows(*actual), Rows(*expected));
      EXPECT_FALSE(actual->retried);
    }
    EXPECT_EQ(details.direct_reason, plan::JoinSearchReason::kLimitBarrier);
    EXPECT_EQ(details.provisional_ns, 0);
    EXPECT_EQ(details.replan_ns, 0);
    EXPECT_EQ(details.trials, 0U);
    EXPECT_FALSE(stats.legacy_fallback);
    return actual;
  };
  const auto ordered = "SELECT a.AdvEngineID" + joins + " ORDER BY a.AdvEngineID";
  const auto tail = sliced(ordered + " OFFSET 8");
  ASSERT_TRUE(tail.ok()) << tail.status();
  EXPECT_EQ(Rows(*tail), (std::vector<std::vector<std::string>>{{"8"}, {"9"}}));
  // All dates tie, so compare the actual row choices with DPccp.
  const auto tied = sliced("SELECT a.AdvEngineID" + joins + " ORDER BY b.EventDate LIMIT 2");
  ASSERT_TRUE(tied.ok()) << tied.status();
  EXPECT_EQ(tied->table->num_rows(), 2);

  // Every row would fail this cast. LIMIT 0 must skip it entirely.
  const auto checked = "SELECT CAST((a.AdvEngineID + 1) * 40000 AS SMALLINT)" + joins;
  const auto empty = sliced(checked + " LIMIT 0");
  ASSERT_TRUE(empty.ok()) << empty.status();
  EXPECT_TRUE(Rows(*empty).empty());
  const auto failed = sliced(checked + " LIMIT 1 OFFSET 4");
  EXPECT_TRUE(failed.status().IsExecutionError()) << failed.status();

  // OFFSET 0 leaves no barrier. Reusing the diagnostics must clear the direct decision.
  const auto all = search->Execute(ordered + " OFFSET 0", &stats, &details);
  ASSERT_TRUE(all.ok()) << all.status();
  EXPECT_EQ(details.direct_reason, plan::JoinSearchReason::kNone);
  EXPECT_EQ(stats.completed, 1U);
}

TEST_F(SessionTest, DPhypFitsTiedDenseJoinsWithoutAnExecutionRetry) {
  constexpr int64_t kRows = 64;
  arrow::Int64Builder keys;
  for (int64_t i = 0; i < kRows; ++i) {
    ASSERT_TRUE(keys.Append(i).ok());
  }
  const auto table = arrow::Table::Make(arrow::schema({arrow::field("k", arrow::int64(), false)}),
                                        {keys.Finish().ValueOrDie()});
  const auto path = (dir_ / "keys.parquet").string();
  const auto file = arrow::io::FileOutputStream::Open(path).ValueOrDie();
  ASSERT_TRUE(parquet::arrow::WriteTable(*table, arrow::default_memory_pool(), file, kRows).ok());
  ASSERT_TRUE(file->Close().ok());

  // Every join preserves all 64 rows. Only the overlap of live builds
  // distinguishes the two orders when the budget is tight.
  std::string sql = "SELECT COUNT(*) FROM t a0";
  for (int i = 1; i < 10; ++i) {
    sql += std::format(" JOIN t a{0} ON a0.k = a{0}.k", i);
  }
  constexpr int64_t kTight = int64_t{24} * 1024;
  constexpr int64_t kRoomy = int64_t{40} * 1024;
  for (const int64_t limit : {kTight, kRoomy, int64_t{128} * 1024}) {
    SCOPED_TRACE(limit);
    auto session =
        Session::Make(
            {.threads = 1, .memory_limit = limit, .join_order = plan::JoinOrderSearch::kDPhyp})
            .ValueOrDie();
    ASSERT_TRUE(session->RegisterParquet("t", {path}).ok());
    plan::JoinSearchStats stats;
    plan::JoinSearchDetails details;
    const auto result = session->Execute(sql, &stats, &details);
    ASSERT_TRUE(result.ok()) << result.status();
    EXPECT_EQ(Rows(*result), (std::vector<std::vector<std::string>>{{"64"}}));
    EXPECT_FALSE(result->retried);
    EXPECT_LE(result->peak_memory, limit);
    EXPECT_FALSE(stats.legacy_fallback);
    EXPECT_EQ(stats.completed, 1U);
    ASSERT_EQ(details.regions.size(), 1U);
    const auto& region = details.regions.front();
    ASSERT_TRUE(region.initial_cost.has_value());
    EXPECT_EQ(region.best_cost, region.initial_cost);
    ASSERT_TRUE(region.initial_peak_bytes.has_value());
    ASSERT_TRUE(region.best_peak_bytes.has_value());
    EXPECT_GT(region.initial_peak_bytes, kTight);
    EXPECT_LE(region.initial_peak_bytes, kRoomy);
    EXPECT_LE(region.best_peak_bytes, limit);
    const bool tight = limit == kTight;
    // The full probe path uses disjoint builds. Even at 40 KiB the
    // memory bound allows the one-entry search for all 1,023 subsets.
    if (!tight) {
      EXPECT_EQ(region.entries, 1023U);
    }
    EXPECT_EQ(stats.changed, tight ? 1U : 0U);
    EXPECT_EQ(region.retained, tight);
    EXPECT_EQ(region.reason, tight ? plan::JoinSearchReason::kBetterMemoryFit
                                   : plan::JoinSearchReason::kEqualCost);
  }
}

TEST_F(SessionTest, DPhypRetriesTheInitialJoinOrderWhenThePreservedBuildDoesNotFit) {
  constexpr int64_t kRows = 256;
  constexpr int64_t kBatch = 8;
  constexpr int64_t kLimit = int64_t{2} * 1024 * 1024;
  auto session = Session::Make({.batch_size = kBatch,
                                .memory_limit = kLimit,
                                .join_order = plan::JoinOrderSearch::kDPhyp})
                     .ValueOrDie();
  ASSERT_TRUE(session->RegisterParquet("t", {path_}).ok());
  const auto write = [&](const std::string& name,
                         const std::shared_ptr<arrow::Table>& table) -> arrow::Status {
    const auto path = (dir_ / (name + ".parquet")).string();
    ARROW_ASSIGN_OR_RAISE(const auto file, arrow::io::FileOutputStream::Open(path));
    ARROW_RETURN_NOT_OK(
        parquet::arrow::WriteTable(*table, arrow::default_memory_pool(), file, kBatch));
    ARROW_RETURN_NOT_OK(file->Close());
    return session->RegisterParquet(name, {path});
  };

  // Every row joins all ten rows of t, but only key zero survives the SEMI.
  // Moving the SEMI first builds its smaller preserved side, retaining nearly
  // 4 MiB of payload. The initial order streams those values in small batches.
  const std::string padding(16'384, 'x');
  arrow::Int64Builder keys;
  arrow::BinaryBuilder payloads;
  for (int64_t i = 0; i < kRows; ++i) {
    ASSERT_TRUE(keys.Append(i).ok());
    ASSERT_TRUE(payloads.Append(i == 0 ? "kept" : std::string_view{padding}).ok());
  }
  const auto dates = arrow::MakeArrayFromScalar(arrow::UInt16Scalar(19000), kRows).ValueOrDie();
  const auto wide = arrow::Table::Make(
      arrow::schema({arrow::field("dt", arrow::uint16()), arrow::field("k", arrow::int64()),
                     arrow::field("payload", arrow::binary())}),
      {dates, keys.Finish().ValueOrDie(), payloads.Finish().ValueOrDie()});
  ASSERT_TRUE(write("wide", wide).ok());
  const auto zeros = arrow::MakeArrayFromScalar(arrow::Int64Scalar(0), 2 * kRows).ValueOrDie();
  const auto visits =
      arrow::Table::Make(arrow::schema({arrow::field("k", arrow::int64())}), {zeros});
  ASSERT_TRUE(write("visits", visits).ok());

  plan::JoinSearchStats stats;
  const auto result = session->Execute(
      "SELECT a.payload FROM wide a JOIN t b ON a.dt = b.EventDate "
      "WHERE EXISTS (SELECT 1 FROM visits d WHERE d.k = a.k)",
      &stats);
  ASSERT_TRUE(result.ok()) << result.status();
  EXPECT_EQ(stats.changed, 1U);
  EXPECT_TRUE(result->retried);
  EXPECT_EQ(Rows(*result), (std::vector<std::vector<std::string>>(10, {"kept"})));
}

TEST_F(SessionTest, DPhypRetriesWithDPccpWhenTheTiedGreedyOrderExceedsTheBudget) {
  // Every alias has the same ten distinct keys. Every order costs the same,
  // but the greedy chain retains more simultaneous builds than the DPccp tree.
  std::string sql = "SELECT COUNT(*) FROM t a0";
  for (int i = 1; i < 10; ++i) {
    sql += std::format(" JOIN t a{0} ON a0.AdvEngineID = a{0}.AdvEngineID", i);
  }
  for (const bool changed_branch : {false, true}) {
    SCOPED_TRACE(changed_branch);
    if (changed_branch) {
      // The second branch supplies a pre-search retry, but that retry
      // still has the same high peak in the first branch.
      sql +=
          " UNION ALL SELECT COUNT(*) FROM t a JOIN t b ON a.EventDate = b.EventDate "
          "WHERE EXISTS (SELECT 1 FROM t c WHERE c.AdvEngineID = a.AdvEngineID)";
    }
    auto control = Session::Make({.join_order = plan::JoinOrderSearch::kDPccp}).ValueOrDie();
    ASSERT_TRUE(control->RegisterParquet("t", {path_}).ok());
    const auto baseline = control->ExplainAnalyze(sql);
    ASSERT_TRUE(baseline.ok()) << baseline.status();
    plan::JoinSearchStats control_stats;
    plan::JoinSearchDetails control_details;
    const auto expected = control->Execute(sql, &control_stats, &control_details);
    ASSERT_TRUE(expected.ok()) << expected.status();
    EXPECT_EQ(control_stats.completed, 0U);
    EXPECT_EQ(control_details.trials, 0U);
    EXPECT_FALSE(expected->retried);
    ASSERT_EQ(expected->table->num_rows(), changed_branch ? 2 : 1);
    const auto expected_rows = Rows(*expected);
    EXPECT_EQ(expected_rows.front().front(), "10");

    const auto limit = std::max(expected->peak_memory, baseline->peak_memory);
    // Both the session default and explicit cost must run DPhyp first and
    // be able to request a fresh DPccp order on an execution memory failure.
    constexpr std::array<std::optional<plan::JoinOrderSearch>, 3> kModes = {
        std::nullopt, plan::JoinOrderSearch::kCost, plan::JoinOrderSearch::kDPhyp};
    for (const auto mode : kModes) {
      SCOPED_TRACE(::testing::PrintToString(mode));
      auto session = Session::Make({.memory_limit = limit, .join_order = mode}).ValueOrDie();
      ASSERT_TRUE(session->RegisterParquet("t", {path_}).ok());
      {
        plan::JoinSearchStats stats;
        plan::JoinSearchDetails details;
        const auto result = session->Execute(sql, &stats, &details);
        ASSERT_TRUE(result.ok()) << result.status();
        EXPECT_EQ(stats.completed, changed_branch ? 2U : 1U);
        EXPECT_EQ(stats.changed, changed_branch ? 1U : 0U);
        EXPECT_FALSE(stats.legacy_fallback);
        EXPECT_TRUE(result->retried);
        // The execution retry must not overwrite the original planning decisions.
        ASSERT_EQ(details.regions.size(), stats.completed);
        EXPECT_EQ(details.regions.front().reason, plan::JoinSearchReason::kEqualCost);
        EXPECT_EQ(details.fallback_reason, plan::JoinSearchReason::kNone);
        EXPECT_EQ(details.replan_ns, 0);
        EXPECT_EQ(Rows(*result), expected_rows);
      }  // Release the result so the profiled run gets the same budget.
      const auto profile = session->ExplainAnalyze(sql);
      ASSERT_TRUE(profile.ok()) << profile.status();
      EXPECT_EQ(profile->rows, baseline->rows);
      EXPECT_EQ(FormatPhysicalPlan(profile->output, *profile->root),
                FormatPhysicalPlan(baseline->output, *baseline->root));
    }
  }
}

// Every query shape of the grammar runs; results carry the output names (also as the table's
// field names) and types.
TEST_F(SessionTest, ExecutesAggregatesProjectionsFiltersAndLimits) {
  SessionOptions options;
  options.default_overrides.emplace_back("EventDate", plan::LogicalType::kDate);
  options.batch_size = 3;
  auto session = Session::Make(options).ValueOrDie();
  ASSERT_TRUE(session->RegisterParquet("t", {path_}).ok());

  auto aggregates = session->Execute(
      "SELECT COUNT(*), SUM(AdvEngineID) AS s, AVG(AdvEngineID), MIN(EventDate), "
      "MAX(AdvEngineID), COUNT(EventDate) FROM t WHERE AdvEngineID >= 2");
  ASSERT_TRUE(aggregates.ok()) << aggregates.status().ToString();
  EXPECT_EQ(aggregates->names,
            (std::vector<std::string>{"count_star()", "s", "avg(AdvEngineID)", "min(EventDate)",
                                      "max(AdvEngineID)", "count(EventDate)"}));
  EXPECT_EQ(aggregates->types, (std::vector<plan::LogicalType>{
                                   plan::LogicalType::kBigInt, plan::LogicalType::kHugeInt,
                                   plan::LogicalType::kDouble, plan::LogicalType::kDate,
                                   plan::LogicalType::kSmallInt, plan::LogicalType::kBigInt}));
  EXPECT_EQ(aggregates->table->schema()->field(1)->name(), "s");
  EXPECT_EQ(Rows(*aggregates),
            (std::vector<std::vector<std::string>>{{"8", "44", "5.5", "2022-01-08", "9", "8"}}));

  auto projection = session->Execute(
      "SELECT AdvEngineID, EventDate AS d FROM t WHERE AdvEngineID <> 1 AND 5 > AdvEngineID "
      "LIMIT 3");
  ASSERT_TRUE(projection.ok()) << projection.status().ToString();
  EXPECT_EQ(Rows(*projection), (std::vector<std::vector<std::string>>{
                                   {"0", "2022-01-08"}, {"2", "2022-01-08"}, {"3", "2022-01-08"}}));

  auto star = session->Execute("SELECT * FROM t WHERE AdvEngineID > 8.5");
  ASSERT_TRUE(star.ok()) << star.status().ToString();
  EXPECT_EQ(Rows(*star), (std::vector<std::vector<std::string>>{{"9", "2022-01-08"}}));

  // No row passes: COUNT is 0, the other aggregates are NULL; a projection has no rows.
  auto none = session->Execute(
      "SELECT COUNT(*), COUNT(AdvEngineID), SUM(AdvEngineID), MAX(EventDate) FROM t "
      "WHERE AdvEngineID > 100000");
  ASSERT_TRUE(none.ok()) << none.status().ToString();
  EXPECT_EQ(Rows(*none), (std::vector<std::vector<std::string>>{{"0", "0", "NULL", "NULL"}}));
  auto empty = session->Execute("SELECT AdvEngineID FROM t WHERE AdvEngineID = 1.5");
  ASSERT_TRUE(empty.ok()) << empty.status().ToString();
  EXPECT_EQ(empty->table->num_rows(), 0);
  EXPECT_EQ(empty->names, std::vector<std::string>{"AdvEngineID"});
}

// Writes `values` to a Parquet file as `d` (DOUBLE) and `f` (FLOAT, widened to DOUBLE on read),
// with `k` (SMALLINT) numbering the rows from `first_k`, in row groups of 2 rows.
void WriteDoubles(const std::string& path, const std::vector<double>& values, int16_t first_k) {
  arrow::Int16Builder k;
  arrow::DoubleBuilder d;
  arrow::FloatBuilder f;
  int16_t next = first_k;
  for (const double v : values) {
    ASSERT_TRUE(k.Append(next++).ok());
    ASSERT_TRUE(d.Append(v).ok());
    ASSERT_TRUE(f.Append(static_cast<float>(v)).ok());
  }
  auto table = arrow::Table::Make(
      arrow::schema({arrow::field("k", arrow::int16()), arrow::field("d", arrow::float64()),
                     arrow::field("f", arrow::float32())}),
      {k.Finish().ValueOrDie(), d.Finish().ValueOrDie(), f.Finish().ValueOrDie()});
  auto out = arrow::io::FileOutputStream::Open(path).ValueOrDie();
  ASSERT_TRUE(parquet::arrow::WriteTable(*table, arrow::default_memory_pool(), out, 2).ok());
  ASSERT_TRUE(out->Close().ok());
}

// D10: MIN and MAX ignore NaN and are NaN only when every selected value is NaN, whatever the
// batch size, the file order and the rows WHERE keeps (FLOAT too, read as DOUBLE).
TEST_F(SessionTest, MinMaxIgnoreNaNAcrossBatchesAndFiles) {
  constexpr double kNaN = std::numeric_limits<double>::quiet_NaN();
  const std::string a = (dir_ / "a.parquet").string();
  const std::string b = (dir_ / "b.parquet").string();
  const std::string c = (dir_ / "c.parquet").string();
  ASSERT_NO_FATAL_FAILURE(WriteDoubles(a, {kNaN, kNaN, kNaN, 5}, 0));  // k 0 to 3
  ASSERT_NO_FATAL_FAILURE(WriteDoubles(b, {2, kNaN}, 4));              // k 4 and 5
  ASSERT_NO_FATAL_FAILURE(WriteDoubles(c, {kNaN, kNaN}, 6));           // k 6 and 7
  const std::vector<std::pair<std::string, std::vector<std::string>>> queries = {
      {"", {"2", "5", "2", "5"}},
      {" WHERE k <> 4", {"5", "5", "5", "5"}},  // keeps only the NaN of b
      {" WHERE k <> 3 AND k <> 4", {"nan", "nan", "nan", "nan"}},
  };
  for (const int64_t batch_size : {1, 2, 3, 64 * 1024}) {
    for (const auto& files :
         std::vector<std::vector<std::string>>{{a, b, c}, {c, b, a}, {b, c, a}}) {
      SessionOptions options;
      options.batch_size = batch_size;
      auto session = Session::Make(options).ValueOrDie();
      ASSERT_TRUE(session->RegisterParquet("t", files).ok());
      for (const auto& [where, expected] : queries) {
        auto result = session->Execute("SELECT MIN(d), MAX(d), MIN(f), MAX(f) FROM t" + where);
        ASSERT_TRUE(result.ok()) << result.status().ToString();
        EXPECT_EQ(Rows(*result), std::vector<std::vector<std::string>>{expected})
            << "batch size " << batch_size << ", files from " << files.front() << where;
      }
    }
  }
}

// A FLOAT column is widened exactly to DOUBLE, but WHERE compares it like DuckDB: an integer or
// DECIMAL literal becomes the FLOAT DuckDB casts it to (0.1F = 0.1 and 16777216F = 16777217 hold);
// a number DuckDB types as DOUBLE (1e-1) compares in DOUBLE. A DOUBLE column holding the same
// values still compares with the nearest double. Results stay DOUBLE (divergence D11).
TEST_F(SessionTest, FloatColumnsCompareLikeDuckDb) {
  const std::string path = (dir_ / "floats.parquet").string();
  arrow::FloatBuilder f;
  arrow::DoubleBuilder d;
  for (const float v : {0.1F, 0.2F, 16777216.0F}) {
    ASSERT_TRUE(f.Append(v).ok());
    ASSERT_TRUE(d.Append(static_cast<double>(v)).ok());
  }
  ASSERT_TRUE(f.AppendNull().ok());
  ASSERT_TRUE(d.AppendNull().ok());
  const auto table = arrow::Table::Make(
      arrow::schema({arrow::field("f", arrow::float32()), arrow::field("d", arrow::float64())}),
      {f.Finish().ValueOrDie(), d.Finish().ValueOrDie()});
  auto out = arrow::io::FileOutputStream::Open(path).ValueOrDie();
  ASSERT_TRUE(parquet::arrow::WriteTable(*table, arrow::default_memory_pool(), out, 4).ok());
  ASSERT_TRUE(out->Close().ok());

  auto session = Session::Make().ValueOrDie();
  ASSERT_TRUE(session->RegisterParquet("floats", {path}).ok());
  auto count = [&session](const std::string& where) {
    auto result = session->Execute("SELECT COUNT(*) FROM floats WHERE " + where);
    return result.ok() ? Rows(*result).at(0).at(0) : result.status().ToString();
  };
  // DuckDB's answers.
  EXPECT_EQ(count("f > 0.1"), "2");
  EXPECT_EQ(count("f = 0.1"), "1");
  EXPECT_EQ(count("0.1 >= f"), "1");
  EXPECT_EQ(count("f = 16777217"), "1");
  EXPECT_EQ(count("f < 16777217"), "2");
  EXPECT_EQ(count("f > 1e-1"), "3");
  EXPECT_EQ(count("f < 16777217e0"), "3");
  // The DOUBLE column: the nearest double, as before.
  EXPECT_EQ(count("d = 0.1"), "0");
  EXPECT_EQ(count("d > 0.1"), "3");
  EXPECT_EQ(count("d = 16777217"), "0");

  auto values = session->Execute("SELECT f FROM floats WHERE f < 1");
  ASSERT_TRUE(values.ok()) << values.status().ToString();
  EXPECT_EQ(values->types, std::vector<plan::LogicalType>{plan::LogicalType::kDouble});
  EXPECT_EQ(Rows(*values), (std::vector<std::vector<std::string>>{{"0.10000000149011612"},
                                                                  {"0.20000000298023224"}}));

  // Arithmetic on FLOAT columns would compute in DOUBLE, not in FLOAT as DuckDB does: unsupported
  // (divergence D11), and so is comparing them with another expression. MIN and MAX keep FLOAT,
  // so a HAVING alias of one compares in FLOAT.
  for (const char* sql : {"SELECT f + 1 FROM floats", "SELECT -f FROM floats",
                          "SELECT COUNT(*) FROM floats WHERE f < d",
                          "SELECT CASE WHEN f > 0 THEN f END FROM floats"}) {
    auto result = session->Execute(sql);
    const auto detail = plan::GetSqlError(result.status());
    ASSERT_NE(detail, nullptr) << sql << ": " << result.status().ToString();
    EXPECT_EQ(detail->kind(), plan::SqlErrorDetail::Kind::kUnsupported) << sql;
  }
  auto having = session->Execute("SELECT MAX(f) AS m FROM floats HAVING m = 0.2");
  ASSERT_TRUE(having.ok()) << having.status().ToString();
  EXPECT_EQ(Rows(*having), (std::vector<std::vector<std::string>>{}));
  auto grouped = session->Execute("SELECT f, COUNT(*) FROM floats GROUP BY f HAVING f = 0.1");
  ASSERT_TRUE(grouped.ok()) << grouped.status().ToString();
  EXPECT_EQ(Rows(*grouped).size(), 1U);
}

TEST_F(SessionTest, UnsupportedAndBindErrorsKeepTheirKinds) {
  constexpr auto kRecursive =
      "WITH RECURSIVE countdown(n) AS (SELECT COUNT(*) FROM (SELECT * FROM t LIMIT 3) AS seed "
      "UNION ALL SELECT n - 1 FROM countdown WHERE n > 0) SELECT COUNT(*) FROM countdown";
  auto session = Session::Make().ValueOrDie();
  ASSERT_TRUE(session->RegisterParquet("t", {path_}).ok());
  // Column nope does not exist (SUM(nope) below is a bind error), but unsupported SQL is
  // rejected before any name is resolved, and so are the join kinds that still parse and wait
  // (table nope is not registered either; a LEFT JOIN is answered from roadmap PR J6 on).
  for (const char* sql : {kRecursive, "SELECT AdvEngineID FROM t ORDER BY md5(AdvEngineID)",
                          "SELECT SUM(DISTINCT AdvEngineID) FROM t",
                          "SELECT DISTINCT ON (AdvEngineID) AdvEngineID FROM t",
                          "SELECT COUNT(*) FROM t semi JOIN nope ON t.AdvEngineID = nope.x",
                          "SELECT COUNT(*) FROM (SELECT md5(AdvEngineID) FROM t)"}) {
    auto result = session->Execute(sql);
    const auto detail = plan::GetSqlError(result.status());
    ASSERT_NE(detail, nullptr) << sql << ": " << result.status().ToString();
    EXPECT_EQ(detail->kind(), plan::SqlErrorDetail::Kind::kUnsupported) << sql;
    EXPECT_TRUE(result.status().IsNotImplemented()) << sql;
  }
  // An inner join and a comma join bind, so their tables resolve: a missing one is a bind error,
  // not an unsupported query.
  for (const char* sql :
       {"SELECT nope FROM t, nope", "SELECT COUNT(*) FROM t JOIN nope ON t.AdvEngineID = nope.x"}) {
    auto result = session->Execute(sql);
    const auto detail = plan::GetSqlError(result.status());
    ASSERT_NE(detail, nullptr) << sql << ": " << result.status().ToString();
    EXPECT_EQ(detail->kind(), plan::SqlErrorDetail::Kind::kBind) << sql;
    EXPECT_EQ(result.status().message(), "table 'nope' does not exist") << sql;
  }
  // A sub-plan binds from J4 on, so a missing column inside one is that block's bind error.
  {
    auto result = session->Execute("SELECT COUNT(*) FROM (SELECT nope FROM t)");
    const auto detail = plan::GetSqlError(result.status());
    ASSERT_NE(detail, nullptr) << result.status().ToString();
    EXPECT_EQ(detail->kind(), plan::SqlErrorDetail::Kind::kBind);
    EXPECT_EQ(result.status().message(), "column 'nope' does not exist");
  }
  // An unreferenced CTE is never bound, as DuckDB never binds one, so a broken body answers.
  {
    auto result = session->Execute("WITH c AS (SELECT nope FROM nope) SELECT COUNT(*) FROM t");
    ASSERT_TRUE(result.ok()) << result.status().ToString();
    EXPECT_EQ(Rows(*result), (std::vector<std::vector<std::string>>{{"10"}}));
  }
  // A table alias and a qualified name answer from J2b-2 on, so they are no longer rejected: an
  // explicit alias, an implicit one, and a qualifier of the table's own name.
  for (const char* sql : {"SELECT COUNT(*) FROM t AS a", "SELECT COUNT(*) FROM t over",
                          "SELECT COUNT(*) FROM t AS a WHERE a.AdvEngineID = a.AdvEngineID"}) {
    auto result = session->Execute(sql);
    ASSERT_TRUE(result.ok()) << sql << ": " << result.status().ToString();
    EXPECT_EQ(Rows(*result), (std::vector<std::vector<std::string>>{{"10"}})) << sql;
  }
  auto qualified = session->Execute("SELECT t.AdvEngineID FROM t");
  ASSERT_TRUE(qualified.ok()) << qualified.status().ToString();
  EXPECT_EQ(qualified->names, std::vector<std::string>{"AdvEngineID"});
  EXPECT_EQ(Rows(*qualified).size(), 10U);
  auto bind = session->Execute("SELECT SUM(nope) FROM t");
  const auto detail = plan::GetSqlError(bind.status());
  ASSERT_NE(detail, nullptr) << bind.status().ToString();
  EXPECT_EQ(detail->kind(), plan::SqlErrorDetail::Kind::kBind);
  // COUNT(*) with an alias is still answered from the footers.
  auto count = session->Execute("SELECT COUNT(*) AS n FROM t");
  ASSERT_TRUE(count.ok()) << count.status().ToString();
  EXPECT_EQ(count->names, std::vector<std::string>{"n"});
  EXPECT_EQ(Rows(*count), (std::vector<std::vector<std::string>>{{"10"}}));
}

// An unsupported correlation exits 4 from every entry point, not 1 and not 70 (ADR 0023's U1).
// Before Optimize could fail, only Execute rejected what the optimizer rejects; now `explain` and
// `explain --analyze` reject exactly what `query` does, since all three bind and optimize through
// one path.
TEST_F(SessionTest, CorrelatedSubqueriesAreUnsupportedInEveryEntryPoint) {
  auto session = Session::Make().ValueOrDie();
  ASSERT_TRUE(session->RegisterParquet("t", {path_}).ok());
  ASSERT_TRUE(session->RegisterParquet("u", {path_}).ok());
  for (const char* sql : {
           // The binding source contains a LIMIT: computing it twice could pick different rows.
           "SELECT COUNT(*) FROM (SELECT AdvEngineID FROM t LIMIT 3) o WHERE AdvEngineID = "
           "(SELECT MIN(u.AdvEngineID) FROM u WHERE u.AdvEngineID < o.AdvEngineID)",
           // A membership mark cannot skip a potentially failing correlation predicate.
           "SELECT COUNT(*) FROM t WHERE AdvEngineID > 0 OR AdvEngineID IN "
           "(SELECT u.AdvEngineID FROM u WHERE CAST(u.AdvEngineID * 10000 AS SMALLINT) < "
           "t.AdvEngineID)",
           // The shapes the binder itself rejects, each with its own rule.
           "SELECT COUNT(*) FROM t WHERE AdvEngineID IN (SELECT t.AdvEngineID FROM u)",
           // A lateral reference: the derived table's enclosing scope is the FROM items before it,
           // not a query block's, so ADR 0022 refuses it (nothing pinned this before).
           "SELECT COUNT(*) FROM t, (SELECT u.AdvEngineID FROM u "
           "WHERE u.AdvEngineID = t.AdvEngineID) AS d",
       }) {
    const auto statuses = {session->Execute(sql).status(), session->Explain(sql).status(),
                           session->ExplainPhysical(sql).status(),
                           session->ExplainAnalyze(sql).status()};
    for (const arrow::Status& status : statuses) {
      const auto detail = plan::GetSqlError(status);
      ASSERT_NE(detail, nullptr) << sql << ": " << status.ToString();
      EXPECT_EQ(detail->kind(), plan::SqlErrorDetail::Kind::kUnsupported) << sql;
      EXPECT_TRUE(status.IsNotImplemented()) << sql << ": " << status.ToString();
    }
  }
  // An uncorrelated scalar subquery still answers, and so do the correlated forms the unnesting
  // pass now rewrites (roadmap ids U2 and U3; a correlated COUNT joined back LEFT, ADR 0041's SQ6),
  // through all three entry points.
  for (const char* answered :
       {"SELECT COUNT(*) FROM t WHERE AdvEngineID = (SELECT MIN(u.AdvEngineID) FROM u)",
        "SELECT COUNT(*) FROM t WHERE 0 = "
        "(SELECT COUNT(*) FROM u WHERE u.AdvEngineID = t.AdvEngineID)",
        "SELECT COUNT(*) FROM t WHERE AdvEngineID = "
        "(SELECT MIN(u.AdvEngineID) FROM u WHERE u.AdvEngineID = t.AdvEngineID)",
        "SELECT COUNT(*) FROM t WHERE AdvEngineID = "
        "(SELECT MIN(u.AdvEngineID) FROM u WHERE u.AdvEngineID < t.AdvEngineID)",
        "SELECT COUNT(*) FROM t WHERE AdvEngineID IN "
        "(SELECT u.AdvEngineID FROM u WHERE u.AdvEngineID = t.AdvEngineID)",
        "SELECT COUNT(*) FROM t WHERE AdvEngineID NOT IN "
        "(SELECT u.AdvEngineID FROM u WHERE u.AdvEngineID = t.AdvEngineID)",
        "SELECT COUNT(*) FROM t WHERE AdvEngineID > 0 OR AdvEngineID IN "
        "(SELECT u.AdvEngineID FROM u WHERE u.AdvEngineID = t.AdvEngineID)",
        "SELECT COUNT(*) FROM t WHERE AdvEngineID > 0 OR AdvEngineID IN "
        "(SELECT u.AdvEngineID FROM u WHERE u.AdvEngineID < t.AdvEngineID)",
        "SELECT COUNT(*) FROM t WHERE EXISTS "
        "(SELECT * FROM u WHERE u.AdvEngineID = t.AdvEngineID)"}) {
    EXPECT_TRUE(session->Execute(answered).ok()) << answered;
    EXPECT_TRUE(session->Explain(answered).ok()) << answered;
    EXPECT_TRUE(session->ExplainPhysical(answered).ok()) << answered;
    EXPECT_TRUE(session->ExplainAnalyze(answered).ok()) << answered;
  }
}

// The build-side ratio is checked, and it reaches the join order: the same query gets a different
// build side at a different ratio, and the same answer at every one of them (ADR 0026). Three
// bindings of the 10-row table join on one key, and the equality on `a` leaves the relations joined
// so far estimated at one row, so the relation added last is decisively larger than them.
TEST_F(SessionTest, TheBuildSideRatioReachesTheJoinOrderAndKeepsEveryAnswer) {
  for (const int64_t ratio : {int64_t{99}, int64_t{0}, int64_t{-1}}) {
    SessionOptions options;
    options.build_side_ratio = ratio;
    const auto made = Session::Make(options);
    ASSERT_TRUE(made.status().IsInvalid()) << ratio;
    EXPECT_NE(made.status().message().find("build-side ratio"), std::string::npos) << ratio;
  }
  const std::string sql =
      "SELECT COUNT(*) FROM t a, t b, t c "
      "WHERE a.AdvEngineID = b.AdvEngineID AND b.AdvEngineID = c.AdvEngineID "
      "AND a.AdvEngineID = 5";
  const auto lefts = [](const std::string& plan) {
    std::size_t n = 0;
    for (std::size_t at = plan.find("build=left"); at != std::string::npos;
         at = plan.find("build=left", at + 1)) {
      ++n;
    }
    return n;
  };
  std::optional<std::vector<std::vector<std::string>>> expected;
  std::map<int64_t, std::size_t> left_builds;
  for (const int64_t ratio : {int64_t{100}, int64_t{400}, int64_t{1'000'000}}) {
    SessionOptions options;
    options.build_side_ratio = ratio;
    auto session = Session::Make(options);
    ASSERT_TRUE(session.ok()) << ratio << ": " << session.status().ToString();
    ASSERT_TRUE((*session)->RegisterParquet("t", {path_}).ok());
    auto plan = (*session)->Explain(sql);
    ASSERT_TRUE(plan.ok()) << ratio << ": " << plan.status().ToString();
    left_builds[ratio] = lefts(*plan);
    auto result = (*session)->Execute(sql);
    ASSERT_TRUE(result.ok()) << ratio << ": " << result.status().ToString();
    if (!expected.has_value()) {
      expected = Rows(*result);
    } else {
      EXPECT_EQ(Rows(*result), *expected) << "ratio " << ratio;  // the answer never moves
    }
  }
  // Building on the smaller side always finds one here; trusting the estimates only beyond a
  // millionfold finds none. That difference is the whole chain -- SessionOptions to BindOptions to
  // OrderJoins -- so stubbing any link of it out fails this.
  EXPECT_GT(left_builds[100], 0U);
  EXPECT_EQ(left_builds[1'000'000], 0U);
  auto implicit = Session::Make();
  ASSERT_TRUE(implicit.ok()) << implicit.status().ToString();
  ASSERT_TRUE((*implicit)->RegisterParquet("t", {path_}).ok());
  const auto default_plan = (*implicit)->Explain(sql);
  ASSERT_TRUE(default_plan.ok()) << default_plan.status().ToString();
  EXPECT_EQ(lefts(*default_plan), left_builds[100]);
  const auto default_result = (*implicit)->Execute(sql);
  ASSERT_TRUE(default_result.ok()) << default_result.status().ToString();
  if (expected.has_value()) {
    EXPECT_EQ(Rows(*default_result), *expected);
  } else {
    FAIL() << "No expected result was collected from the explicit-ratio sessions";
  }
}

TEST_F(SessionTest, AnInSubqueryKeepsDuplicateRowsAndNullSemanticsWithEitherBuildSide) {
  const auto left_path = dir_ / "left.parquet";
  const auto right_path = dir_ / "right.parquet";
  arrow::Int32Builder left_keys;
  arrow::Int64Builder payload;
  ASSERT_TRUE(left_keys.AppendValues({1, 1, 2, 4}).ok());
  ASSERT_TRUE(left_keys.AppendNull().ok());
  ASSERT_TRUE(payload.AppendValues({10, 11, 20, 40, 50}).ok());
  const auto left = arrow::Table::Make(
      arrow::schema({arrow::field("k", arrow::int32()), arrow::field("v", arrow::int64())}),
      {left_keys.Finish().ValueOrDie(), payload.Finish().ValueOrDie()});
  arrow::Int64Builder right_keys;
  ASSERT_TRUE(right_keys.AppendValues({1, 1, 3}).ok());
  for (int64_t key = 10; key < 40; ++key) {
    ASSERT_TRUE(right_keys.Append(key).ok());
  }
  ASSERT_TRUE(right_keys.AppendNull().ok());
  const auto right = arrow::Table::Make(arrow::schema({arrow::field("k", arrow::int64())}),
                                        {right_keys.Finish().ValueOrDie()});
  for (const auto& [path, table] : {std::pair{left_path, left}, std::pair{right_path, right}}) {
    const auto output = arrow::io::FileOutputStream::Open(path.string()).ValueOrDie();
    ASSERT_TRUE(parquet::arrow::WriteTable(*table, arrow::default_memory_pool(), output, 2).ok());
    ASSERT_TRUE(output->Close().ok());
  }
  constexpr std::string_view kIn =
      "SELECT a.v FROM a WHERE a.k IN (SELECT b.k FROM b) ORDER BY a.v";
  for (const int64_t ratio : {int64_t{100}, int64_t{1'000'000}}) {
    auto session = Session::Make({.build_side_ratio = ratio});
    ASSERT_TRUE(session.ok()) << session.status().ToString();
    ASSERT_TRUE((*session)->RegisterParquet("a", {left_path.string()}).ok());
    ASSERT_TRUE((*session)->RegisterParquet("b", {right_path.string()}).ok());
    const auto plan = (*session)->Explain(kIn);
    ASSERT_TRUE(plan.ok()) << plan.status().ToString();
    EXPECT_EQ(plan->contains("SEMI build=left"), ratio == 100);
    for (const std::string_view sql : std::vector<std::string_view>{
             kIn,
             "SELECT a.v FROM a WHERE a.k + 0 IN (SELECT b.k FROM b) ORDER BY a.v",
             "SELECT a.v FROM a WHERE a.k = ANY (SELECT b.k FROM b) ORDER BY a.v",
         }) {
      const auto result = (*session)->Execute(sql);
      ASSERT_TRUE(result.ok()) << result.status().ToString();
      EXPECT_EQ(Rows(*result), (std::vector<std::vector<std::string>>{{"10"}, {"11"}}));
    }
    for (const std::string_view sql : {
             "SELECT a.v FROM a WHERE a.k IN (SELECT b.k FROM b WHERE b.k < 0)",
             "SELECT a.v FROM a WHERE a.k NOT IN (SELECT b.k FROM b)",
         }) {
      const auto result = (*session)->Execute(sql);
      ASSERT_TRUE(result.ok()) << result.status().ToString();
      EXPECT_TRUE(Rows(*result).empty());
    }
    const auto result = (*session)->Execute(
        "SELECT a.v FROM a WHERE a.k NOT IN (SELECT b.k FROM b WHERE b.k < 0) ORDER BY a.v");
    ASSERT_TRUE(result.ok()) << result.status().ToString();
    EXPECT_EQ(Rows(*result),
              (std::vector<std::vector<std::string>>{{"10"}, {"11"}, {"20"}, {"40"}, {"50"}}));
  }
}

void RegisterOverlapTables(const fs::path& dir, Session& session) {
  using Rows = std::vector<std::pair<int64_t, std::optional<int64_t>>>;
  const auto write = [&](const char* name, const char* first, const char* second, const Rows& rows,
                         int64_t part_rows) {
    arrow::Int64Builder keys;
    arrow::Int64Builder values;
    for (const auto& [key, value] : rows) {
      ASSERT_TRUE(keys.Append(key).ok());
      ASSERT_TRUE((value ? values.Append(*value) : values.AppendNull()).ok());
    }
    const auto table = arrow::Table::Make(
        arrow::schema({arrow::field(first, arrow::int64()), arrow::field(second, arrow::int64())}),
        {keys.Finish().ValueOrDie(), values.Finish().ValueOrDie()});
    const auto out = arrow::io::FileOutputStream::Open((dir / name).string()).ValueOrDie();
    ASSERT_TRUE(
        parquet::arrow::WriteTable(*table, arrow::default_memory_pool(), out, part_rows).ok());
    ASSERT_TRUE(out->Close().ok());
  };
  constexpr int64_t kRegionBase = std::numeric_limits<int64_t>::min() + 1'000;
  Rows sales;
  sales.reserve(10'000);
  for (int64_t row = 0; row < 10'000; ++row) {
    sales.emplace_back(kRegionBase + (row < 1'000 ? 1 : 51) + (row % 50), 1 + (row % 1'100));
  }
  Rows regions;
  regions.reserve(1'000);
  for (int64_t id = 1; id <= 1'000; ++id) {
    regions.emplace_back(kRegionBase + id,
                         id <= 100 ? 1 + ((id - 1) / 50) : 3 + ((id - 101) / 113));
  }
  Rows products;
  products.reserve(1'100);
  products.emplace_back(1, std::nullopt);
  for (int64_t id = 2; id <= 1'100; ++id) {
    products.emplace_back(id, id);
  }
  ASSERT_NO_FATAL_FAILURE(write("sales.parquet", "region_key", "product_key", sales, 1'000));
  ASSERT_NO_FATAL_FAILURE(write("regions.parquet", "id", "zone", regions, 500));
  ASSERT_NO_FATAL_FAILURE(write("products.parquet", "id", "label", products, 1'100));

  for (const char* table : {"sales", "regions", "products"}) {
    ASSERT_TRUE(
        session.RegisterParquet(table, {(dir / std::format("{}.parquet", table)).string()}).ok());
  }
}

TEST_F(SessionTest, BindOverlapReadsRealParquetWithinTheQueryBudget) {
  auto session = Session::Make().ValueOrDie();
  ASSERT_NO_FATAL_FAILURE(RegisterOverlapTables(dir_, *session));
  constexpr auto kSql =
      "SELECT COUNT(*) FROM sales JOIN regions ON sales.region_key = regions.id "
      "JOIN products ON sales.product_key = products.id WHERE regions.zone = 2";
  const auto statement = sql::Parse(kSql);
  ASSERT_TRUE(statement.has_value());
  exec::MemoryBudget normal(std::nullopt);
  exec::MemoryBudget limited(1);
  // Only the final binder order can spend the overlap-read budget.
  const auto refined =
      plan::Bind(*statement, session->catalog(),
                 {.join_order = plan::JoinOrderSearch::kDPccp, .bind_pool = &normal});
  const auto fallback =
      plan::Bind(*statement, session->catalog(),
                 {.join_order = plan::JoinOrderSearch::kDPccp, .bind_pool = &limited});
  ASSERT_TRUE(refined.ok()) << refined.status();
  ASSERT_TRUE(fallback.ok()) << fallback.status();
  EXPECT_GT(normal.max_memory(), 0);
  EXPECT_EQ(normal.bytes_allocated(), 0);
  EXPECT_EQ(limited.max_memory(), 0);
  EXPECT_NE(plan::Explain(*refined), plan::Explain(*fallback));
  plan::JoinSearchStats stats;
  plan::JoinSearchDetails details;
  const auto answer = session->Execute(kSql, &stats, &details);
  ASSERT_TRUE(answer.ok()) << answer.status();
  EXPECT_TRUE(stats.legacy_fallback);
  EXPECT_EQ(details.fallback_reason, plan::JoinSearchReason::kOverlapScanDeferred);
  EXPECT_EQ(answer->table->column(0)->GetScalar(0).ValueOrDie()->ToString(), "9000");
}

TEST_F(SessionTest, PrecomputedLookupPreservesNullAndShortCircuitEvaluation) {
  auto session = Session::Make().ValueOrDie();
  ASSERT_NO_FATAL_FAILURE(RegisterOverlapTables(dir_, *session));
  // The lookup flag is NULL for product 1, so the probe can still admit it. Product 2
  // matches on the build alone and must never evaluate the out-of-range substring.
  constexpr auto kResidual =
      "SELECT sales.product_key, COUNT(*) FROM sales JOIN regions ON sales.region_key = regions.id "
      "JOIN products ON sales.product_key = products.id WHERE regions.zone = 2 AND "
      "(products.label = 2 OR sales.product_key = 1 OR "
      "(sales.product_key = 2 AND substring('abc', sales.region_key, 1) = 'z')) "
      "GROUP BY sales.product_key ORDER BY sales.product_key";
  const auto text = session->Explain(kResidual);
  ASSERT_TRUE(text.ok()) << text.status();
  EXPECT_NE(text->find("lookup_match"), std::string::npos) << *text;
  const auto matches = session->Execute(kResidual);
  ASSERT_TRUE(matches.ok()) << matches.status();
  ASSERT_EQ(matches->table->num_rows(), 2);
  for (int64_t row = 0; row < 2; ++row) {
    EXPECT_EQ(matches->table->column(0)->GetScalar(row).ValueOrDie()->ToString(),
              std::to_string(row + 1));
    EXPECT_EQ(matches->table->column(1)->GetScalar(row).ValueOrDie()->ToString(), "9");
  }
}

TEST_F(SessionTest, RetriesLookupWithoutPrecomputationBeforeTheOriginalBuild) {
  auto session = Session::Make().ValueOrDie();
  ASSERT_NO_FATAL_FAILURE(RegisterOverlapTables(dir_, *session));
  constexpr auto kSql =
      "SELECT sales.product_key, COUNT(*) FROM sales JOIN regions ON sales.region_key = regions.id "
      "JOIN products ON sales.product_key = products.id WHERE regions.zone = 2 AND "
      "(products.label = 2 OR sales.product_key = 1) "
      "GROUP BY sales.product_key ORDER BY sales.product_key LIMIT 2";
  const auto stmt = sql::Parse(kSql);
  ASSERT_TRUE(stmt.has_value());
  constexpr int64_t kLimit = int64_t{64} * 1024 * 1024;
  plan::LogicalPlan saved;
  const auto optimized =
      plan::BindAndOptimize(*stmt, session->catalog(), {.memory_limit = kLimit}, &saved);
  ASSERT_TRUE(optimized.ok()) << optimized.status();
  ASSERT_NE(saved.root, nullptr);
  ASSERT_TRUE(plan::Explain(*optimized).contains("lookup_match")) << plan::Explain(*optimized);
  const auto control = session->Execute(kSql);
  ASSERT_TRUE(control.ok()) << control.status();

  // Refuse the first build, then both builds. Exercise each successful retry through
  // the physical planner without relying on a particular allocator's buffer sizes.
  for (const int failures : {1, 2}) {
    SessionTrace sink;
    plan::PlannerTrace trace(sink);
    trace.Start();
    trace.BeginAttempt();
    exec::MemoryBudget budget(kLimit);
    int runs = 0;
    const auto run = [&](const plan::LogicalPlan& chosen,
                         MemoryRetryFlags) -> arrow::Result<std::shared_ptr<arrow::Table>> {
      ++runs;
      EXPECT_EQ(&chosen == &*optimized, runs == 1);
      EXPECT_EQ(&chosen == &saved, runs == 3);
      EXPECT_EQ(plan::Explain(chosen).contains("lookup_match"), runs == 1);
      if (runs <= failures) {
        return arrow::Status::OutOfMemory("lookup exceeded its budget");
      }
      ARROW_ASSIGN_OR_RAISE(auto op, exec::BuildPhysicalPlan(chosen));
      return exec::Drain(*op, {.pool = &budget, .budget = &budget});
    };
    const auto actual = RunWithMemoryFallback(*optimized, saved, run, nullptr, &trace);
    trace.Finish(actual.ok());
    ASSERT_TRUE(actual.ok()) << actual.status();
    EXPECT_EQ(runs, failures + 1);
    EXPECT_TRUE(sink.Has("execution", "retry", "without_lookup_prefix"));
    EXPECT_EQ(sink.Has("execution", "retry", "saved_plan"), failures == 2);
    EXPECT_TRUE((*actual)->column(0)->Equals(*control->table->column(0)));
    EXPECT_TRUE((*actual)->column(1)->Equals(*control->table->column(1)));
  }
}

TEST_F(SessionTest, ChecksBatchSize) {
  for (const int64_t rows : {int64_t{-1}, int64_t{0}, Session::kMaxBatchSize + 1}) {
    EXPECT_TRUE(Session::Make({.batch_size = rows}).status().IsInvalid()) << rows;
  }
  EXPECT_TRUE(Session::Make({.batch_size = Session::kMaxBatchSize}).ok());
}

// The thread count is checked; the row groups of a query run on the session's threads, and the
// result is the same for any number of them.
TEST_F(SessionTest, ThreadsDoNotChangeResults) {
  for (const int threads : {0, -1, Session::kMaxThreads + 1}) {
    SessionOptions options;
    options.threads = threads;
    EXPECT_TRUE(Session::Make(options).status().IsInvalid()) << threads;
  }
  const std::vector<std::string> queries = {
      "SELECT COUNT(*), SUM(AdvEngineID), AVG(AdvEngineID) FROM t WHERE AdvEngineID > 1",
      "SELECT AdvEngineID, AdvEngineID * 2 FROM t WHERE AdvEngineID <> 5",
      "SELECT AdvEngineID FROM t LIMIT 3 OFFSET 4",
      "SELECT AdvEngineID % 3 AS k, COUNT(*) FROM t GROUP BY k",
      "SELECT AdvEngineID FROM t ORDER BY AdvEngineID DESC LIMIT 4",
  };
  std::vector<std::vector<std::vector<std::string>>> expected;
  for (const int threads : {1, 4}) {
    SessionOptions options;
    options.threads = threads;
    options.batch_size = 3;
    auto session = Session::Make(options).ValueOrDie();
    ASSERT_TRUE(session->RegisterParquet("t", {path_}).ok());
    for (std::size_t i = 0; i < queries.size(); ++i) {
      auto result = session->Execute(queries[i]);
      ASSERT_TRUE(result.ok()) << queries[i] << ": " << result.status().ToString();
      if (threads == 1) {
        expected.push_back(Rows(*result));
      } else {
        EXPECT_EQ(Rows(*result), expected[i]) << queries[i];
      }
    }
  }
  EXPECT_EQ(expected[2], (std::vector<std::vector<std::string>>{{"4"}, {"5"}, {"6"}}));
}

void CheckConditionalPreaggregationRetry(const fs::path& directory, const std::string& labels,
                                         bool tied_order) {
  const auto facts = (directory / "facts.parquet").string();
  arrow::Int16Builder keys;
  arrow::Int64Builder amounts;
  for (int i = 0; i < 32768; ++i) {
    ASSERT_TRUE(keys.Append(static_cast<int16_t>(i % 1024)).ok());
    ASSERT_TRUE(amounts.Append(i % 5).ok());
  }
  const auto table =
      arrow::Table::Make(arrow::schema({arrow::field("keycol", arrow::int16()),
                                        arrow::field("amount", arrow::int64())}),
                         {keys.Finish().ValueOrDie(), amounts.Finish().ValueOrDie()});
  const auto file = arrow::io::FileOutputStream::Open(facts).ValueOrDie();
  ASSERT_TRUE(parquet::arrow::WriteTable(*table, arrow::default_memory_pool(), file, 4096).ok());
  ASSERT_TRUE(file->Close().ok());
  constexpr int64_t kLimit = int64_t{16} * 1024 * 1024;
  SessionOptions options{.batch_size = 256, .memory_limit = kLimit};
  if (tied_order) {
    options.join_order = plan::JoinOrderSearch::kDPhyp;
  }
  auto session = Session::Make(options).ValueOrDie();
  ASSERT_TRUE(session->RegisterParquet("labels", {labels}).ok());
  ASSERT_TRUE(session->RegisterParquet("facts", {facts}).ok());

  const auto query = [tied_order](std::string_view measure) {
    auto sql = std::format(
        "SELECT d.EventDate, SUM(CASE WHEN d.AdvEngineID>0 THEN {} END) AS total "
        "FROM (SELECT keycol,amount FROM facts UNION ALL SELECT keycol,amount "
        "FROM facts) f JOIN labels d ON d.AdvEngineID=f.keycol GROUP BY d.EventDate",
        measure);
    if (tied_order) {
      // The three aliases have identical key domains. The tie keeps a provisional
      // order in the saved plan, so OOM in the first arm triggers a DPccp replan.
      sql +=
          " UNION ALL SELECT MIN(a.EventDate), SUM(b.AdvEngineID) "
          "FROM labels a JOIN labels b ON a.AdvEngineID = b.AdvEngineID "
          "JOIN labels c ON a.AdvEngineID = c.AdvEngineID";
    }
    return sql;
  };
  // Negating twice on this small fixture computes the same answer and keeps the original plan.
  const auto control = session->Execute(query("-(-f.amount)"));
  ASSERT_TRUE(control.ok()) << control.status();
  EXPECT_FALSE(control->retried);
  const auto optimized = session->ExplainAnalyze(query("f.amount"));
  ASSERT_TRUE(optimized.ok()) << optimized.status();
  constexpr int64_t kSlack = 8192;
  ASSERT_GT(optimized->peak_memory,
            control->peak_memory + kSlack + control->memory->bytes_allocated());
  // The planner sees the session limit. Outstanding Arrow buffers reduce the headroom to that
  // of the original plan. Execute and ExplainAnalyze must both succeed on their second attempt.
  const int64_t hold = kLimit - control->memory->bytes_allocated() - control->peak_memory - kSlack;
  ASSERT_GT(hold, 0);
  const auto held = arrow::AllocateBuffer(hold, control->memory.get());
  ASSERT_TRUE(held.ok()) << held.status();
  {
    plan::JoinSearchStats stats;
    const auto actual = session->Execute(query("f.amount"), &stats);
    ASSERT_TRUE(actual.ok()) << actual.status();
    if (tied_order) {
      EXPECT_EQ(stats.completed, 1U);
      EXPECT_EQ(stats.changed, 0U);
      EXPECT_FALSE(stats.legacy_fallback);
      EXPECT_EQ(actual->table->num_rows(), 2);
    }
    EXPECT_TRUE(actual->retried);
    EXPECT_TRUE(actual->table->Equals(*control->table));
  }
  SessionTrace sink;
  plan::PlannerTrace trace(sink);
  const auto profile = session->ExplainAnalyze(query("f.amount"), &trace);
  ASSERT_TRUE(profile.ok()) << profile.status();
  EXPECT_EQ(profile->rows, control->table->num_rows());
  EXPECT_TRUE(sink.Has("execution", "run", "out_of_memory"));
  EXPECT_TRUE(sink.Has("execution", "retry", tied_order ? "dpccp_replan" : "saved_plan"));
  EXPECT_TRUE(sink.Has("execution", "speculation", "out_of_memory"));
  EXPECT_TRUE(
      sink.Has("execution", "replan_policy", tied_order ? "deferred_order" : "no_deferred_order"));
  if (tied_order) {
    EXPECT_TRUE(sink.Has("execution", "replan_tree", "original") ||
                sink.Has("execution", "replan_tree", "rewritten"));
  }
  // The first drain fails after scanning. Each run must publish its own storage evidence
  // before the terminal run event, including the failed attempt before a DPccp replan.
  std::map<uint64_t, bool> scanned;
  for (const auto& event : sink.events) {
    if (event.phase == "storage" && event.rule == "validation") {
      scanned[event.run_id] = true;
    }
    if (event.phase == "execution" && event.rule == "run" &&
        (event.reason == "out_of_memory" || event.reason == "completed")) {
      EXPECT_TRUE(scanned[event.run_id]) << event.run_id;
    }
  }
  EXPECT_TRUE(sink.Has("execution", "run", "completed"));
}

TEST_F(SessionTest, ConditionalPreaggregationRetriesWithLessAvailableMemory) {
  CheckConditionalPreaggregationRetry(dir_, path_, /*tied_order=*/false);
}

TEST_F(SessionTest, DPhypMemoryRetryDropsTheConditionalPreaggregationInAnotherArm) {
  CheckConditionalPreaggregationRetry(dir_, path_, /*tied_order=*/true);
}

// The memory limit: a query that needs more fails with OutOfMemory; one that fits gives the same
// result as without a limit; a result keeps its memory valid after the session is gone.
TEST_F(SessionTest, MemoryLimit) {
  for (const int64_t limit : {int64_t{0}, int64_t{-5}}) {
    SessionOptions options;
    options.memory_limit = limit;
    EXPECT_TRUE(Session::Make(options).status().IsInvalid()) << limit;
  }
  const std::string sql = "SELECT AdvEngineID % 3 AS k, COUNT(*) FROM t GROUP BY k ORDER BY k";
  const auto run = [&](std::optional<int64_t> limit) {
    SessionOptions options;
    options.memory_limit = limit;
    options.threads = 2;
    auto session = Session::Make(options).ValueOrDie();
    EXPECT_TRUE(session->RegisterParquet("t", {path_}).ok());
    return session->Execute(sql);  // the session is destroyed before the result
  };
  const auto unlimited = run(std::nullopt);
  ASSERT_TRUE(unlimited.ok()) << unlimited.status().ToString();
  EXPECT_EQ(Rows(*unlimited),
            (std::vector<std::vector<std::string>>{{"0", "4"}, {"1", "3"}, {"2", "3"}}));
  const auto fits = run(int64_t{1024} * 1024 * 1024);
  ASSERT_TRUE(fits.ok()) << fits.status().ToString();
  EXPECT_EQ(Rows(*fits), Rows(*unlimited));
  ASSERT_NE(fits->memory, nullptr);
  EXPECT_GT(fits->memory->bytes_allocated(), 0);  // the result's buffers
  const auto tiny = run(64);
  EXPECT_TRUE(tiny.status().IsOutOfMemory()) << tiny.status().ToString();
  EXPECT_NE(tiny.status().message().find("memory limit of 64 bytes"), std::string::npos);
}

TEST_F(SessionTest, KeylessMembershipMarkBatchesNullCandidatesUnderMemoryLimit) {
  constexpr int kRowsPerSide = 1024;
  arrow::Int32Builder keys;
  arrow::Int32Builder items;
  for (int i = 0; i < 2 * kRowsPerSide; ++i) {
    ASSERT_TRUE(keys.Append(i).ok());
    ASSERT_TRUE((i % 17 == 0 ? items.AppendNull() : items.Append(i)).ok());
  }
  const auto data = arrow::Table::Make(
      arrow::schema({arrow::field("k", arrow::int32()), arrow::field("v", arrow::int32())}),
      {keys.Finish().ValueOrDie(), items.Finish().ValueOrDie()});
  const auto path = (dir_ / "mark-input.parquet").string();
  const auto stream = arrow::io::FileOutputStream::Open(path).ValueOrDie();
  ASSERT_TRUE(parquet::arrow::WriteTable(*data, arrow::default_memory_pool(), stream, 512).ok());
  ASSERT_TRUE(stream->Close().ok());

  constexpr int64_t kLimit = int64_t{512} * 1024;
  auto session = Session::Make({.threads = 1, .memory_limit = kLimit}).ValueOrDie();
  ASSERT_TRUE(session->RegisterParquet("mark_input", {path}).ok());
  const auto profile = session->ExplainAnalyze(
      "SELECT o.k FROM mark_input o WHERE o.k >= 1024 AND "
      "(o.v IN (SELECT i.v FROM mark_input i WHERE i.k < 1024 AND i.k > o.k) OR o.k < 0)");
  ASSERT_TRUE(profile.ok()) << profile.status();
  EXPECT_EQ(profile->rows, 0);
  EXPECT_LE(profile->peak_memory, kLimit);

  const auto first_witness = session->ExplainAnalyze(
      "SELECT o.k FROM (SELECT k, CASE WHEN k >= 0 THEN NULL ELSE v END AS p FROM mark_input) o "
      "WHERE o.k >= 1024 AND "
      "(o.p NOT IN (SELECT i.k FROM mark_input i WHERE i.k < 1024 AND i.k < o.k) OR o.k < 0)");
  ASSERT_TRUE(first_witness.ok()) << first_witness.status();
  EXPECT_EQ(first_witness->rows, 0);
  const auto report = FormatProfile(*first_witness, ProfileFormat::kText);
  EXPECT_TRUE(report.contains(" pairs=1024]")) << report;
}

// QueryResult::peak_memory: each Execute starts its peak from the bytes held at the time. With one
// thread and no earlier result alive, that is the query's own peak, the same on every run and
// within the limit; a result the caller still holds adds its bytes to the next query's peak.
TEST_F(SessionTest, ExecuteReportsThePeakMemoryOfTheQuery) {
  SessionOptions options;
  options.memory_limit = int64_t{1024} * 1024 * 1024;
  auto session = Session::Make(options).ValueOrDie();
  ASSERT_TRUE(session->RegisterParquet("t", {path_}).ok());
  const std::string sorted = "SELECT AdvEngineID, EventDate FROM t ORDER BY AdvEngineID DESC";
  const std::string count = "SELECT COUNT(*) FROM t";  // the row count of the file's metadata
  const auto peak = [&](const std::string& sql) {      // the result is dropped on return
    const auto result = session->Execute(sql);
    EXPECT_TRUE(result.ok()) << result.status().ToString();
    return result.ok() ? result->peak_memory : -1;
  };
  const int64_t sorted_peak = peak(sorted);
  EXPECT_GT(sorted_peak, 0);
  EXPECT_LE(sorted_peak, *options.memory_limit);
  EXPECT_EQ(peak(sorted), sorted_peak);
  const auto profile = session->ExplainAnalyze(sorted);  // the same count, no pool allocations
  ASSERT_TRUE(profile.ok()) << profile.status().ToString();
  EXPECT_EQ(profile->peak_memory, sorted_peak);
  const int64_t count_peak = peak(count);
  EXPECT_GT(count_peak, 0);  // its builder's capacity
  EXPECT_LT(count_peak, sorted_peak);

  const auto held = session->Execute(sorted);
  ASSERT_TRUE(held.ok()) << held.status().ToString();
  const int64_t held_bytes = held->memory->bytes_allocated();
  EXPECT_GT(held_bytes, 0);
  // The peak, not the bytes still held at the end: the sort's input and buffers came first.
  EXPECT_GT(sorted_peak, held_bytes);
  const auto next = session->Execute(count);
  ASSERT_TRUE(next.ok()) << next.status().ToString();
  EXPECT_EQ(next->peak_memory, held_bytes + count_peak);
}

// A query that fails in its first row group while later ones hold buffers of the session's
// memory on the pool's threads: destroying the session right away must wait for those threads
// before the memory goes (ASan checks the frees).
TEST_F(SessionTest, DestroyedRightAfterAFailedParallelQuery) {
  for (int i = 0; i < 20; ++i) {
    SessionOptions options;
    options.threads = 4;
    options.memory_limit = int64_t{1024} * 1024 * 1024;
    auto session = Session::Make(options).ValueOrDie();
    ASSERT_TRUE(session->RegisterParquet("t", {path_}).ok());
    // 2 * 2^62 overflows BIGINT in the first row group (AdvEngineID 0..3).
    const auto failed = session->Execute("SELECT AdvEngineID * 4611686018427387904 FROM t");
    EXPECT_TRUE(failed.status().IsExecutionError()) << failed.status().ToString();
  }
}

// Row groups ruled out by their statistics are skipped without changing any answer: a file sorted
// by id in row groups of 100 rows, with a NULL-only row group in `v`.
TEST_F(SessionTest, SkippedRowGroupsDoNotChangeAnswers) {
  const std::string sorted = (dir_ / "sorted.parquet").string();
  {
    arrow::Int64Builder id;
    arrow::Int64Builder v;
    for (int64_t i = 0; i < 1000; ++i) {
      ASSERT_TRUE(id.Append(i).ok());
      ASSERT_TRUE((i >= 300 && i < 400 ? v.AppendNull() : v.Append(i % 7)).ok());
    }
    auto table = arrow::Table::Make(
        arrow::schema({arrow::field("id", arrow::int64()), arrow::field("v", arrow::int64())}),
        {id.Finish().ValueOrDie(), v.Finish().ValueOrDie()});
    auto out = arrow::io::FileOutputStream::Open(sorted).ValueOrDie();
    ASSERT_TRUE(parquet::arrow::WriteTable(*table, arrow::default_memory_pool(), out, 100).ok());
    ASSERT_TRUE(out->Close().ok());
  }
  for (const int threads : {1, 4}) {
    SessionOptions options;
    options.threads = threads;
    auto session = Session::Make(options).ValueOrDie();
    ASSERT_TRUE(session->RegisterParquet("s", {sorted}).ok());
    const auto rows = [&](const std::string& sql) {
      auto result = session->Execute(sql);
      EXPECT_TRUE(result.ok()) << sql << ": " << result.status().ToString();
      return result.ok() ? Rows(*result) : std::vector<std::vector<std::string>>{};
    };
    using R = std::vector<std::vector<std::string>>;
    EXPECT_EQ(rows("SELECT COUNT(*), MIN(id), MAX(id) FROM s WHERE id >= 250 AND id < 260"),
              (R{{"10", "250", "259"}}));
    EXPECT_EQ(rows("SELECT id FROM s WHERE id IN (5, 777, 5000) ORDER BY id"), (R{{"5"}, {"777"}}));
    EXPECT_EQ(rows("SELECT COUNT(*) FROM s WHERE id > 999"), (R{{"0"}}));
    EXPECT_EQ(rows("SELECT COUNT(*) FROM s WHERE v = 3 AND id >= 300 AND id < 400"), (R{{"0"}}));
    EXPECT_EQ(rows("SELECT COUNT(*), SUM(id) FROM s WHERE v >= 0"), (R{{"900", "464550"}}));
    EXPECT_EQ(rows("SELECT id FROM s WHERE id <> 0 ORDER BY id LIMIT 2"), (R{{"1"}, {"2"}}));
    // GROUP BY, top-N and COUNT(DISTINCT) over kept parts only, and over none.
    EXPECT_EQ(
        rows("SELECT v, COUNT(*) FROM s WHERE id >= 250 AND id < 260 GROUP BY v ORDER BY v"),
        (R{{"0", "2"}, {"1", "1"}, {"2", "1"}, {"3", "1"}, {"4", "1"}, {"5", "2"}, {"6", "2"}}));
    EXPECT_EQ(rows("SELECT id FROM s WHERE id >= 850 ORDER BY id DESC LIMIT 2"),
              (R{{"999"}, {"998"}}));
    EXPECT_EQ(rows("SELECT COUNT(DISTINCT v) FROM s WHERE id >= 850"), (R{{"7"}}));
    EXPECT_EQ(rows("SELECT v, COUNT(*) FROM s WHERE id > 999 GROUP BY v"), R{});
    EXPECT_EQ(rows("SELECT id FROM s WHERE id > 999 ORDER BY id LIMIT 3"), R{});
    EXPECT_EQ(rows("SELECT COUNT(DISTINCT v) FROM s WHERE id > 999"), (R{{"0"}}));
    // Filters on v alone (table field 1 is the scan's column 0) and next to a computed condition.
    EXPECT_EQ(rows("SELECT COUNT(*) FROM s WHERE v = 3"), (R{{"129"}}));
    EXPECT_EQ(rows("SELECT COUNT(*) FROM s WHERE v >= 7"), (R{{"0"}}));
    EXPECT_EQ(rows("SELECT COUNT(*) FROM s WHERE id + v > 5 AND id < 50"), (R{{"47"}}));
  }
}

TEST_F(SessionTest, DerivesScalarSumFromAllGroupsBeforeHaving) {
  auto session = Session::Make().ValueOrDie();
  ASSERT_TRUE(session->RegisterParquet("tags", {path_}).ok());
  arrow::Int64Builder buckets;
  arrow::Int16Builder factors;
  arrow::Decimal128Builder rates(arrow::decimal128(6, 2));
  using Row = std::tuple<std::optional<int64_t>, int16_t, std::optional<int64_t>>;
  for (const auto& [bucket, factor, rate] :
       {Row{1, 1, 155}, Row{2, 3, 100}, Row{1, 2, 115},
        Row{std::numeric_limits<int64_t>::max(), 1, std::nullopt}, Row{std::nullopt, 4, -50},
        Row{4, 5, 1000}, Row{1, 3, std::nullopt}}) {
    ASSERT_TRUE((bucket ? buckets.Append(*bucket) : buckets.AppendNull()).ok());
    ASSERT_TRUE(factors.Append(factor).ok());
    ASSERT_TRUE((rate ? rates.Append(arrow::Decimal128(*rate)) : rates.AppendNull()).ok());
  }
  const auto data = arrow::Table::Make(
      arrow::schema({arrow::field("bucket", buckets.type()), arrow::field("factor", factors.type()),
                     arrow::field("rate", rates.type())}),
      {buckets.Finish().ValueOrDie(), factors.Finish().ValueOrDie(), rates.Finish().ValueOrDie()});
  const auto path = (dir_ / "readings.parquet").string();
  const auto stream = arrow::io::FileOutputStream::Open(path).ValueOrDie();
  ASSERT_TRUE(parquet::arrow::WriteTable(*data, arrow::default_memory_pool(), stream, 2).ok());
  ASSERT_TRUE(stream->Close().ok());
  ASSERT_TRUE(session->RegisterParquet("readings", {path}).ok());

  const auto check = [&](std::string_view sql, bool reuse,
                         const std::vector<std::vector<std::string>>& expected) {
    const auto plan = session->Explain(sql);
    ASSERT_TRUE(plan.ok()) << plan.status();
    EXPECT_EQ(plan->contains("Window"), reuse) << *plan;
    const auto first = plan->find("Scan table=readings");
    ASSERT_NE(first, std::string::npos) << *plan;
    EXPECT_EQ(first == plan->rfind("Scan table=readings"), reuse) << *plan;
    const auto result = session->Execute(sql);
    ASSERT_TRUE(result.ok()) << result.status();
    EXPECT_EQ(Rows(*result), expected);
  };
  // The NULL bucket contributes -2.00 to the total of 4.85. Omitting it before
  // computing the threshold would wrongly discard the second group.
  const auto joined = [](int limit) {
    return std::format(
        "SELECT a.bucket, SUM(a.rate * a.factor) FROM readings a JOIN tags t "
        "ON a.factor = t.AdvEngineID WHERE t.AdvEngineID < 5 GROUP BY a.bucket "
        "HAVING SUM(a.rate * a.factor) > (SELECT SUM(b.rate * b.factor) * 0.5 "
        "FROM readings b JOIN tags u ON b.factor = u.AdvEngineID WHERE u.AdvEngineID < {}) "
        "ORDER BY a.bucket",
        limit);
  };
  check(joined(5), true, {{"1", "3.85"}, {"2", "3.00"}});
  check(joined(6), false, {});  // Only the scalar now includes another 50.00.
  // The first subtotal exceeds BIGINT. The subtotal for factor 4 stays NULL.
  check(
      "SELECT factor, SUM(bucket) FROM readings GROUP BY factor "
      "HAVING SUM(bucket) < (SELECT SUM(bucket) FROM readings) ORDER BY factor",
      true, {{"1", "9223372036854775808"}, {"2", "1"}, {"3", "3"}, {"5", "4"}});
  // An all-NULL total never passes a comparison. No input makes no groups.
  for (const int factor : {4, 6}) {
    check(std::format("SELECT factor, SUM(bucket) FROM readings WHERE factor={0} "
                      "GROUP BY factor HAVING SUM(bucket) = "
                      "(SELECT SUM(bucket) FROM readings WHERE factor={0})",
                      factor),
          true, {});
  }
  // Only the sum is replaced. Its multiplier still checks DECIMAL overflow.
  constexpr auto kOverflow =
      "SELECT bucket,SUM(rate) FROM readings GROUP BY bucket HAVING SUM(rate) < "
      "(SELECT SUM(rate) * 10000000000000000000000000000000000.0 FROM readings)";
  const auto plan = session->Explain(kOverflow);
  ASSERT_TRUE(plan.ok()) << plan.status();
  ASSERT_TRUE(plan->contains("Window")) << *plan;
  const auto result = session->Execute(kOverflow);
  ASSERT_FALSE(result.ok());
  EXPECT_TRUE(result.status().message().contains("Overflow")) << result.status();
}

TEST_F(SessionTest, ReplacesJoinToAverageOfRepeatedGroupsWithPartitionWindow) {
  auto session = Session::Make().ValueOrDie();
  const auto type = arrow::decimal128(9, 0);
  arrow::Int64Builder keys;
  arrow::Int32Builder items;
  arrow::Decimal128Builder amounts(type);
  using Row = std::tuple<std::optional<int64_t>, int32_t, std::optional<int64_t>>;
  for (const auto& [key, item, amount] :
       {Row{1, 1, 1}, Row{1, 1, 3}, Row{1, 2, 14}, Row{2, 1, std::nullopt}, Row{std::nullopt, 1, 1},
        Row{std::nullopt, 2, 11}}) {
    ASSERT_TRUE((key ? keys.Append(*key) : keys.AppendNull()).ok());
    ASSERT_TRUE(items.Append(item).ok());
    ASSERT_TRUE((amount ? amounts.Append(arrow::Decimal128(*amount)) : amounts.AppendNull()).ok());
  }
  const auto data = arrow::Table::Make(
      arrow::schema({arrow::field("k", arrow::int64()), arrow::field("item", arrow::int32()),
                     arrow::field("amount", type)}),
      {keys.Finish().ValueOrDie(), items.Finish().ValueOrDie(), amounts.Finish().ValueOrDie()});
  const auto path = (dir_ / "amounts.parquet").string();
  const auto stream = arrow::io::FileOutputStream::Open(path).ValueOrDie();
  ASSERT_TRUE(parquet::arrow::WriteTable(*data, arrow::default_memory_pool(), stream, 2).ok());
  ASSERT_TRUE(stream->Close().ok());
  ASSERT_TRUE(session->RegisterParquet("amounts", {path}).ok());

  for (const auto* equality : {"=", "IS NOT DISTINCT FROM"}) {
    const auto sql = std::format(
        "WITH line AS (SELECT k, item, SUM(amount) AS total FROM amounts GROUP BY k, item) "
        "SELECT a.k, a.item, b.mean FROM line a JOIN "
        "(SELECT k, AVG(total) AS mean FROM line GROUP BY k) b "
        "ON a.k {} b.k AND a.total < b.mean ORDER BY a.k NULLS LAST, a.item",
        equality);
    const auto physical = session->ExplainPhysical(sql);
    ASSERT_TRUE(physical.ok()) << physical.status();
    EXPECT_TRUE(physical->contains("Window")) << *physical;
    EXPECT_FALSE(physical->contains("HashJoin")) << *physical;
    const auto result = session->Execute(sql);
    ASSERT_TRUE(result.ok()) << result.status();
    const bool include_null = std::string_view(equality) != "=";
    ASSERT_EQ(result->table->num_rows(), include_null ? 2 : 1);
    EXPECT_EQ(result->table->column(0)->GetScalar(0).ValueOrDie()->ToString(), "1");
    EXPECT_EQ(result->table->column(1)->GetScalar(0).ValueOrDie()->ToString(), "1");
    EXPECT_EQ(result->table->column(2)->GetScalar(0).ValueOrDie()->ToString(), "9");
    if (include_null) {
      EXPECT_FALSE(result->table->column(0)->GetScalar(1).ValueOrDie()->is_valid);
      EXPECT_EQ(result->table->column(2)->GetScalar(1).ValueOrDie()->ToString(), "6");
    }
  }

  // An otherwise matching detail branch filtered before grouping can have a different average.
  const auto different = session->ExplainPhysical(
      "WITH line AS (SELECT k, item, SUM(amount) AS total FROM amounts GROUP BY k, item) "
      "SELECT a.item, b.mean FROM line a JOIN "
      "(SELECT k, AVG(total) AS mean FROM (SELECT k, item, SUM(amount) AS total FROM amounts "
      "WHERE amount > 2 GROUP BY k, item) pruned GROUP BY k) b "
      "ON a.k = b.k AND a.total < b.mean ORDER BY a.item");
  ASSERT_TRUE(different.ok()) << different.status();
  EXPECT_FALSE(different->contains("Window")) << *different;
}

TEST_F(SessionTest, RetriesTheOriginalJoinWhenTheAggregateWindowExceedsTheBudget) {
  constexpr int64_t kLimit = int64_t{8} * 1024 * 1024;
  auto session = Session::Make({.memory_limit = kLimit}).ValueOrDie();
  const auto type = arrow::decimal128(9, 2);
  arrow::Int16Builder keys;
  arrow::Int16Builder items;
  arrow::Decimal128Builder amounts(type);
  for (int16_t item = 0; item < 12; ++item) {
    ASSERT_TRUE(keys.Append(1).ok());
    ASSERT_TRUE(items.Append(item).ok());
    ASSERT_TRUE(amounts.Append(arrow::Decimal128(item % 17)).ok());
  }
  const auto data = arrow::Table::Make(
      arrow::schema({arrow::field("k", arrow::int16()), arrow::field("item", arrow::int16()),
                     arrow::field("amount", type)}),
      {keys.Finish().ValueOrDie(), items.Finish().ValueOrDie(), amounts.Finish().ValueOrDie()});
  const auto path = (dir_ / "amounts.parquet").string();
  const auto stream = arrow::io::FileOutputStream::Open(path).ValueOrDie();
  ASSERT_TRUE(parquet::arrow::WriteTable(*data, arrow::default_memory_pool(), stream, 2048).ok());
  ASSERT_TRUE(stream->Close().ok());
  ASSERT_TRUE(session->RegisterParquet("amounts", {path}).ok());

  constexpr std::string_view kSql =
      "WITH d AS (SELECT k, item, SUM(amount) AS total FROM amounts GROUP BY k, item) "
      "SELECT COUNT(*) FROM d a JOIN (SELECT k, AVG(total) AS m FROM d GROUP BY k) b "
      "ON a.k = b.k AND a.total < b.m";
  const auto stmt = sql::Parse(kSql);
  ASSERT_TRUE(stmt.has_value());
  const plan::BindOptions options{.memory_limit = kLimit};
  plan::LogicalPlan fallback;
  const auto optimized = plan::BindAndOptimize(*stmt, session->catalog(), options, &fallback);
  ASSERT_TRUE(optimized.ok()) << optimized.status();
  ASSERT_NE(fallback.root, nullptr);
  EXPECT_TRUE(plan::Explain(*optimized).contains("Window"));
  EXPECT_TRUE(plan::Explain(fallback).contains("Join INNER"));
  EXPECT_FALSE(plan::Explain(fallback).contains("Window"));
  const auto control = session->Execute(kSql);
  ASSERT_TRUE(control.ok()) << control.status();
  exec::MemoryBudget budget(kLimit);
  std::vector<bool> attempts;
  const auto run = [&](const plan::LogicalPlan& chosen,
                       MemoryRetryFlags flags) -> arrow::Result<std::shared_ptr<arrow::Table>> {
    auto* const ready = flags.speculative;
    EXPECT_EQ(budget.bytes_allocated(), 0);
    const bool first = &chosen == &*optimized;
    attempts.push_back(first);
    // Refuse actual allocations during the first execution. The transient reservation
    // is released when the attempt exits, so the same budget can serve the retry.
    exec::MemoryReservation held;
    held.Reset(&budget);
    ARROW_RETURN_NOT_OK(held.Resize(first ? kLimit : 0));
    ARROW_ASSIGN_OR_RAISE(auto op, exec::BuildPhysicalPlan(chosen));
    auto result = exec::Drain(*op, {.pool = &budget, .budget = &budget, .ready_probe_used = ready});
    if (first) {
      EXPECT_TRUE(result.status().IsOutOfMemory()) << result.status();
    }
    return result;
  };
  const auto actual = RunWithMemoryFallback(*optimized, fallback, run);
  ASSERT_TRUE(actual.ok()) << actual.status();
  EXPECT_EQ(attempts, (std::vector<bool>{true, false}));
  EXPECT_TRUE((*actual)->column(0)->Equals(*control->table->column(0)));
}

TEST_F(SessionTest, SupportedWindowsAcrossSessionEntryPoints) {
  auto session = Session::Make().ValueOrDie();
  ASSERT_TRUE(session->RegisterParquet("t", {path_}).ok());
  constexpr const char* kRowsPrefixExists =
      "SELECT AdvEngineID FROM t WHERE EXISTS (SELECT COUNT(*) OVER (ROWS UNBOUNDED PRECEDING) "
      "FROM t)";
  constexpr const char* kUnusedRowsPrefix =
      "WITH unused AS (SELECT COUNT(*) OVER (ROWS UNBOUNDED PRECEDING) FROM no_such_table) "
      "SELECT COUNT(*) FROM t";
  for (const char* text :
       {"SELECT SUM(AdvEngineID) OVER (ROWS UNBOUNDED PRECEDING) FROM t WHERE AdvEngineID < 0",
        "SELECT COUNT(*) OVER (ROWS UNBOUNDED PRECEDING) FROM t LIMIT 0",
        "SELECT COUNT(*) FROM t ORDER BY SUM(COUNT(*)) OVER (ROWS UNBOUNDED PRECEDING)",
        kRowsPrefixExists,
        kUnusedRowsPrefix,
        "SELECT RANK() OVER () FROM t LIMIT 0",
        "SELECT COUNT(*) FROM t ORDER BY RANK() OVER ()",
        "SELECT RANK() OVER (ORDER BY AdvEngineID DESC NULLS FIRST) FROM t",
        "SELECT COUNT(*) FROM (SELECT RANK() OVER () AS x FROM t) AS q",
        "SELECT AdvEngineID FROM t WHERE EXISTS (SELECT RANK() OVER () FROM t)",
        "SELECT CASE WHEN AdvEngineID > 0 THEN 1 ELSE RANK() OVER () END FROM t",
        "WITH unused AS (SELECT RANK() OVER () FROM no_such_table) SELECT COUNT(*) FROM t",
        "SELECT COUNT(*) FROM t UNION ALL SELECT RANK() OVER () FROM t",
        "SELECT COUNT(*) OVER () FROM t",
        "SELECT COUNT(*) FROM t ORDER BY COUNT(*) OVER () LIMIT 0",
        "SELECT COUNT(*) FROM t ORDER BY SUM(COUNT(*)) OVER ()",
        "SELECT COUNT(*) FROM (SELECT COUNT(*) OVER () AS n FROM t) AS q",
        "SELECT AdvEngineID FROM t WHERE EXISTS (SELECT COUNT(*) OVER () FROM t)",
        "SELECT COUNT(*) FROM t UNION ALL SELECT COUNT(*) OVER () FROM t",
        "WITH unused AS (SELECT COUNT(*) OVER () FROM t) SELECT COUNT(*) FROM t"}) {
    SCOPED_TRACE(text);
    EXPECT_TRUE(session->Execute(text).ok());
    EXPECT_TRUE(session->Explain(text).ok());
    EXPECT_TRUE(session->ExplainPhysical(text).ok());
    EXPECT_TRUE(session->ExplainAnalyze(text).ok());
  }
  const auto output = session->Execute("SELECT COUNT(*) FROM t ORDER BY SUM(COUNT(*)) OVER ()");
  ASSERT_TRUE(output.ok()) << output.status();
  EXPECT_EQ(output->table->num_columns(), 1);
  EXPECT_EQ(output->table->num_rows(), 1);
  const auto physical = session->ExplainPhysical("SELECT COUNT(*) OVER () FROM t");
  ASSERT_TRUE(physical.ok()) << physical.status();
  EXPECT_NE(physical->find("Window"), std::string::npos);
}

TEST_F(SessionTest, WindowExecutionBoundaryCoversAllEntryPoints) {
  constexpr auto kUnusedDeferred =
      "WITH unused AS (SELECT SUM(AdvEngineID) OVER (ORDER BY AdvEngineID) FROM t) SELECT "
      "COUNT(*) FROM t";
  auto session = Session::Make().ValueOrDie();
  ASSERT_TRUE(session->RegisterParquet("t", {path_}).ok());
  for (const char* text :
       {"SELECT DENSE_RANK() OVER () FROM t LIMIT 0",
        "SELECT COUNT(*) FROM t ORDER BY DENSE_RANK() OVER ()",
        "SELECT SUM(AdvEngineID) OVER (ROWS 1 PRECEDING) FROM t WHERE AdvEngineID < 0",
        "SELECT COUNT(*) FROM (SELECT DENSE_RANK() OVER () AS x FROM t) AS q",
        "SELECT AdvEngineID FROM t WHERE EXISTS (SELECT DENSE_RANK() OVER () FROM t)",
        "SELECT CASE WHEN AdvEngineID > 0 THEN 1 ELSE DENSE_RANK() OVER () END FROM t",
        "WITH unused AS (SELECT DENSE_RANK() OVER () FROM no_such_table) SELECT COUNT(*) FROM t",
        kUnusedDeferred,
        "WITH unused AS (SELECT AdvEngineID FROM t WINDOW w AS ()) SELECT COUNT(*) FROM t",
        "SELECT COUNT(*) FROM t UNION ALL SELECT DENSE_RANK() OVER () FROM t"}) {
    SCOPED_TRACE(text);
    for (const arrow::Status& status :
         {session->Execute(text).status(), session->Explain(text).status(),
          session->ExplainPhysical(text).status(), session->ExplainAnalyze(text).status()}) {
      ASSERT_FALSE(status.ok());
      const auto detail = plan::GetSqlError(status);
      ASSERT_NE(detail, nullptr) << status;
      EXPECT_EQ(detail->kind(), plan::SqlErrorDetail::Kind::kUnsupported) << status;
      EXPECT_NE(status.message().find('W'), std::string::npos) << status;
    }
  }
}

TEST_F(SessionTest, DeferredWindowOperandsInUnusedCtesStayUnsupported) {
  auto session = Session::Make().ValueOrDie();
  ASSERT_TRUE(session->RegisterParquet("t", {path_}).ok());
  const std::vector<std::pair<std::string, std::string>> operands{
      {"COUNT(AdvEngineID = 1) OVER ()", "W11b"},
      {"COUNT(*) OVER (PARTITION BY AdvEngineID = 1)", "W11b"},
      {"SUM(sin(AdvEngineID)) OVER ()", "W11e"},
      {"RANK() OVER (PARTITION BY AdvEngineID = 1)", "W11b"},
      {"RANK() OVER (ORDER BY AdvEngineID = 1)", "W11b"},
      {"RANK() OVER (ORDER BY sin(AdvEngineID))", "W11e"}};
  for (const auto& [expression, owner] : operands) {
    const std::string text =
        "WITH unused AS (SELECT " + expression + " FROM no_such_table) SELECT COUNT(*) FROM t";
    SCOPED_TRACE(text);
    for (const arrow::Status& status :
         {session->Execute(text).status(), session->Explain(text).status(),
          session->ExplainPhysical(text).status(), session->ExplainAnalyze(text).status()}) {
      ASSERT_FALSE(status.ok());
      const auto detail = plan::GetSqlError(status);
      ASSERT_NE(detail, nullptr) << status;
      EXPECT_EQ(detail->kind(), plan::SqlErrorDetail::Kind::kUnsupported) << status;
      EXPECT_NE(status.message().find(owner), std::string::npos) << status;
    }
  }
}

}  // namespace
}  // namespace antb1::engine
