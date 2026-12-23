#pragma once

#include <atomic>
#include <chrono>
#include <concepts>
#include <cstddef>
#include <cstdint>
#include <initializer_list>
#include <limits>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <type_traits>
#include <vector>

#include "antb1/common/narrow.h"
#include "antb1/plan/logical_plan.h"

namespace antb1::plan {

// ADR 0045. Pass nullptr for the normal, uninstrumented path. A session uses
// the supplied recorder for one call at a time, synchronously on the caller.
enum class TraceLevel : std::uint8_t { kSummary, kDecisions, kSearch };
enum class TracePlans : std::uint8_t { kNone, kChanged, kAll };
enum class TraceOutcome : std::uint8_t { kApplied, kRejected, kSkipped, kUnchanged, kFailed };
std::string_view ToString(TraceOutcome outcome);

struct PlannerTraceOptions {
  TraceLevel level = TraceLevel::kDecisions;
  TracePlans plans = TracePlans::kNone;
  bool full = false;  // include private EXPLAIN labels and names in snapshots
  std::size_t max_events = 100'000;
  uint64_t query_id = 1;
  uint64_t try_id = 1;
  uint64_t attempt_id = 0;
  uint64_t trial_id = 0;
  uint64_t region_id = 0;  // zero selects all regions
  std::string rule;        // empty selects all decisions
  bool workload = false;   // fixed labels only, no plans, operator trees or cost evidence
};

// Evidence is data-free. Only use static labels and non-sensitive measurements.
// Large unsigned counters saturate. Missing optional estimates use -1.
struct TraceNumber {
  std::string_view key;
  int64_t value = 0;
  template <std::integral T>
  TraceNumber(std::string_view name, T number) : key(name) {
    if constexpr (std::same_as<T, bool>) {
      value = number ? 1 : 0;
    } else {
      value = TryNarrow<int64_t>(number).value_or(std::numeric_limits<int64_t>::max());
    }
  }
};

struct TraceColumn {
  ColumnId id = kNoColumnId;
  std::string type;               // SQL type or UNSUPPORTED, never a raw Arrow type
  std::string name;               // only with explicit full detail
  std::vector<ColumnId> sources;  // direct input references, in first-use order
};

struct TraceNode {
  std::string_view kind;
  std::vector<uint64_t> inputs;
  std::vector<ColumnId> columns;  // ordered logical outputs, including forwarded columns
  std::string_view join;
  std::string_view build;
  std::optional<int64_t> estimate;
  std::string detail;                    // only with explicit full detail
  std::vector<TraceColumn> definitions;  // only columns created here
  std::string relation;                  // only with explicit full detail
  std::string stable_id;  // private structural address, only when resolvable in full detail
  std::optional<std::vector<ColumnId>> needed_above;  // verified pruning metadata, if known
};

// IDs are scoped to one (query_id, try_id). Zero means absent. All views
// refer to static labels. Consumers may copy an event to retain it.
struct TraceEvent {
  uint64_t query_id = 0;
  uint64_t try_id = 0;
  uint64_t event_id = 0;
  uint64_t parent_id = 0;
  uint64_t attempt_id = 0;
  uint64_t block_id = 0;
  uint64_t trial_id = 0;
  uint64_t region_id = 0;
  uint64_t run_id = 0;
  uint64_t node_id = 0;
  int step = 0;
  std::string_view phase;
  std::string_view rule;
  TraceOutcome outcome = TraceOutcome::kUnchanged;
  std::string_view reason;
  std::vector<TraceNumber> evidence;
  uint64_t before = 0;
  uint64_t after = 0;
  std::optional<int64_t> duration_ns;
  std::optional<TraceNode> node;
  bool evidence_truncated = false;  // Live checkpoint only. Not part of the file trace.
};

class PlannerTraceSink {
 public:
  virtual ~PlannerTraceSink() = default;
  // Do not throw or reenter the session. Report output errors separately.
  virtual void OnEvent(const TraceEvent& event) = 0;
};

// A synchronous, in-process view of the current planning step. The root and
// step are borrowed for the call. Return false to stop planning. Never throw
// or reenter the session from Pause.
class PlanningObserver {
 public:
  virtual ~PlanningObserver() = default;
  virtual bool Pause(const TraceEvent& step, const LogicalNodePtr& root) = 0;
  // Preserve trial and attempt dispositions and final cost summaries when
  // the file event budget is exhausted. These events have no file event ID.
  virtual void OnOmittedSummary(const TraceEvent& /*event*/) {}
};

class PlannerTrace {
 public:
  using Facts = std::initializer_list<TraceNumber>;
  explicit PlannerTrace(PlannerTraceSink& sink, PlannerTraceOptions options = {},
                        PlanningObserver* observer = nullptr);
  void Start();
  void Finish(bool ok);
  [[nodiscard]] bool debugging() const { return observer_ != nullptr; }
  [[nodiscard]] bool stopped() const { return stopped_; }
  // Independent of the trace event budget, filters and snapshot settings.
  bool Checkpoint(std::string_view phase, int step, std::string_view rule,
                  const LogicalNodePtr& root, TraceOutcome outcome, std::string_view reason,
                  std::optional<int64_t> duration_ns = {});
  // For intervals that span one or more pauses on the planning thread.
  static std::chrono::steady_clock::time_point Now(const PlannerTrace* trace);
  void BeginAttempt();
  void BeginReplan();
  void EndReplan(bool accepted);
  void BeginRun();
  void EndRun();
  uint64_t BeginBlock();
  void EndBlock(uint64_t previous);
  void BeginTrial();
  void EndTrial(bool retained, const LogicalNodePtr& rejected = {});
  void SetRegion(uint64_t id) { scope_.region_id = id; }
  [[nodiscard]] bool WantsDecisions() const { return options_.level != TraceLevel::kSummary; }
  [[nodiscard]] bool WantsStorage() const;
  // Check filters before looking up identities or building optional decision evidence.
  [[nodiscard]] bool WantsDecision(std::string_view rule) const {
    return WantsDecisions() && Selected(rule);
  }
  [[nodiscard]] bool WantsSearch() const {
    return options_.level == TraceLevel::kSearch &&
           (options_.region_id == 0 || scope_.region_id == options_.region_id);
  }
  [[nodiscard]] std::string_view selected_rule() const { return options_.rule; }
  [[nodiscard]] bool WantsOperators() const {
    return WantsDecisions() && !options_.workload && events_ < options_.max_events &&
           options_.region_id == 0 && options_.trial_id == 0 &&
           (options_.attempt_id == 0 || scope_.attempt_id == options_.attempt_id);
  }
  uint64_t NodeId(const LogicalNodePtr& node);
  // An execution-only annotation does not create a new logical node in a snapshot.
  void LinkExecutionCopy(const LogicalNodePtr& original, const LogicalNodePtr& copy);
  // A rejected candidate is absent from both pass roots. Capture it only for selected decisions.
  uint64_t CandidateSnapshot(std::string_view rule, const LogicalNodePtr& candidate) {
    return WantsDecision(rule) ? Snapshot(candidate) : 0;
  }
  // A retry can select a saved tree which was never the output of a logical pass.
  uint64_t RunRootId(const LogicalNodePtr& root) {
    return options_.full && options_.plans != TracePlans::kNone ? Snapshot(root) : NodeId(root);
  }
  // A transient physical rewrite can die before the session reads its profile.
  uint64_t OwnerId(const std::weak_ptr<const LogicalNode>& node);

  void Summary(std::string_view phase, std::string_view rule, TraceOutcome outcome,
               std::string_view reason, Facts facts = {});
  void Decision(std::string_view phase, std::string_view rule, TraceOutcome outcome,
                std::string_view reason, Facts facts = {});
  void Search(std::string_view phase, std::string_view rule, TraceOutcome outcome,
              std::string_view reason, Facts facts = {});

  // Session-thread delivery of bounded decisions collected in an operator profile.
  void OperatorDecision(uint64_t id, std::string_view phase, std::string_view rule,
                        TraceOutcome outcome, std::string_view reason,
                        std::vector<TraceNumber> evidence, uint64_t occurrences);
  void DroppedDecisions(uint64_t count) { dropped_ += count; }

  // Begin before the operation. Record a terminal event even for a failed pass.
  void BeginStep(int step, const LogicalNodePtr& input);
  void EndStep(const LogicalNodePtr& output, std::string_view reason = {},
               std::optional<TraceOutcome> outcome = {});
  void Skip(int step, const LogicalNodePtr& root, std::string_view reason);

 private:
  friend class StorageTrace;
  using Clock = std::chrono::steady_clock;
  struct SnapshotContext;
  struct Definition {
    uint64_t id;
    std::string stable_id;
    std::vector<uint64_t> inputs;
  };
  struct Identity {
    uint64_t id = 0;
    bool emitted = false;
    // Private snapshots can see the same correlated node under different outer bindings.
    std::vector<Definition> definitions;
  };
  bool Pause(TraceEvent& event, const LogicalNodePtr& root);
  void Emit(TraceEvent& event, bool terminal = false);
  uint64_t Snapshot(const LogicalNodePtr& node);
  uint64_t SnapshotNode(const LogicalNodePtr& node, SnapshotContext* context);
  uint64_t AllocateId();
  bool Selected(std::string_view rule) const;
  PlannerTraceSink& sink_;
  PlannerTraceOptions options_;
  PlanningObserver* observer_;
  bool stopped_ = false;
  Clock::duration paused_{};
  TraceEvent scope_;
  uint64_t events_ = 0;
  uint64_t node_count_ = 0;
  uint64_t dropped_ = 0;
  uint64_t blocks_ = 0;
  uint64_t trials_ = 0;
  uint64_t retained_trial_ = 0;
  uint64_t statement_ = 0;
  uint64_t before_ = 0;
  uint64_t attempts_ = 0;
  uint64_t runs_ = 0;
  uint64_t run_parent_ = 0;
  std::weak_ptr<const LogicalNode> input_;
  // An optional execution rebind can fail and leave the old saved tree in use.
  struct Attempt {
    uint64_t id;
    uint64_t parent;
  };
  std::optional<Attempt> saved_;
  Clock::time_point start_;
  Clock::time_point step_start_;
  // Weak ownership distinguishes allocator address reuse without extending a
  // plan's lifetime. Snapshot records form a DAG keyed by these IDs.
  using WeakNode = std::weak_ptr<const LogicalNode>;
  WeakNode last_snapshot_;
  std::map<WeakNode, Identity, std::owner_less<>> nodes_;
};

// Workers retain only static labels and numeric observations. The owner reads the buffer
// on the session thread once all of the workers have finished.
struct RecordedDecision {
  std::string_view phase;
  std::string_view rule;
  TraceOutcome outcome;
  std::string_view reason;
  std::vector<TraceNumber> evidence;
  uint64_t occurrences = 1;
};

struct TraceChoices {
  std::string selected_rule;
  std::vector<RecordedDecision> decisions;
  std::atomic<uint64_t> dropped{0};
  void Record(std::string_view phase, std::string_view rule, TraceOutcome outcome,
              std::string_view reason, PlannerTrace::Facts facts) noexcept;

 private:
  std::mutex mutex_;
};

}  // namespace antb1::plan
