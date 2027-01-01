#pragma once

#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include "antb1/plan/logical_plan.h"
#include "antb1/plan/planner_trace.h"

// Query profiles (`antb1 explain --analyze`, docs/adr/0015-query-profiles.md): one ProfileNode per
// physical operator, filled in while the query runs. Profiling is off unless the physical plan is
// built with a profile root (BuildPhysicalPlan); then every operator is timed and counted by a
// wrapper, and operators add their own metrics (parts, waits, merge phases, groups) through
// Operator::profile(). The operators of a part pipeline run once per part, on several threads,
// and add up into the same nodes. Counts do not depend on the number of threads when every part is
// read once, which holds but for two cases: a LIMIT stops the parts it no longer needs, some of
// them already started, and a part that ran out of memory next to others runs again alone. Times
// are wall time on each thread, summed over the parts. ANALYZE also records exclusive thread
// CPU time, including worker tasks. The renderer sums it over each displayed subtree.

namespace antb1::exec {

class ProfileNode;

// Nanoseconds of user and system CPU consumed by the calling thread, if available.
using CpuClock = std::optional<int64_t> (*)() noexcept;
std::optional<int64_t> ThreadCpuTime() noexcept;

enum class MetricUnit { kCount, kNanos, kBytes };

struct ProfileMetric {
  std::string name;
  MetricUnit unit = MetricUnit::kCount;
  int64_t value = 0;
};

// Static labels and numeric evidence only. A worker records choices on its shared
// profile. Only the session thread delivers them, before Open and after Close.
using OperatorDecision = plan::RecordedDecision;

// Populated by the plan-time build of an operator and, for root guards, by the
// coordinator during execution. The logical node can disappear (e.g. a synthetic
// producer). Never keep a plan or a caller's sink alive
// via the profile, which can outlive both and is also shared by worker threads.
struct OperatorChoices : plan::TraceChoices {
  std::weak_ptr<const plan::LogicalNode> logical;
  std::string_view build_side;
  std::size_t keys = 0;
  std::size_t residuals = 0;
  std::size_t pushed_predicates = 0;
  std::size_t key_candidates = 0;
  std::string_view group_layout;
  std::string_view late_materialization;
  std::string_view declined_guard;
  std::string_view verification;
  // A verified guard keeps both attempts visible in EXPLAIN. Its replacement
  // is a child in this tree, separate from the EXPLAIN fallback override.
  const ProfileNode* retry_plan = nullptr;
  std::string_view retry_reason;
  bool partition_top_n = false;
  bool bound = false;
  std::atomic<int64_t> exhausted{0};
  std::atomic<int64_t> failed{0};
};

class ProfileNode {
 public:
  ProfileNode() = default;
  explicit ProfileNode(bool trace, std::string_view selected_rule = {}) {
    if (trace) {
      choices_ = std::make_unique<OperatorChoices>();
      choices_->selected_rule = selected_rule;
    }
  }
  [[nodiscard]] OperatorChoices* choices() { return choices_.get(); }
  [[nodiscard]] const OperatorChoices* choices() const { return choices_.get(); }
  void RecordChoice(std::string_view phase, std::string_view rule, plan::TraceOutcome outcome,
                    std::string_view reason, plan::PlannerTrace::Facts facts) noexcept;
  ProfileNode(const ProfileNode&) = delete;
  ProfileNode& operator=(const ProfileNode&) = delete;
  ProfileNode(ProfileNode&&) = delete;
  ProfileNode& operator=(ProfileNode&&) = delete;
  ~ProfileNode() = default;

  // Set by the first build of the plan, before the query runs (the other builds of a part
  // pipeline, on worker threads while it runs, only read them).
  void set_name(std::string name) { name_ = std::move(name); }
  void set_detail(std::string detail) { detail_ = std::move(detail); }
  void set_per_part(bool per_part) { per_part_ = per_part; }
  // Enable on the root before building the plan. Trace-only profiles leave this disabled.
  void set_cpu_clock(CpuClock clock) { cpu_clock_ = clock; }
  [[nodiscard]] CpuClock cpu_clock() const { return cpu_clock_; }
  // Input `index` (created when missing; the nodes of a part pipeline are created by its first
  // build and found again by the builds of the other parts). Thread-safe.
  ProfileNode* Child(std::size_t index);
  // Create a detached producer with the same trace selection as this tree.
  [[nodiscard]] std::unique_ptr<ProfileNode> NewProfile() const;
  // A shared producer's profile. Owned here, and not an input: EXPLAIN draws it under the first
  // consumer and leaves the others as scans of the retained result. Plan time only.
  ProfileNode* Park();
  // Takes ownership of a node built aside, so a declined producer never touches this profile.
  ProfileNode* Adopt(std::unique_ptr<ProfileNode> node);
  // The producer parked for a scan of a shared result. Plan time, on the first build of that scan.
  void set_shared_producer(const ProfileNode* producer) { shared_producer_ = producer; }
  [[nodiscard]] const ProfileNode* shared_producer() const { return shared_producer_; }
  // Set when sharing was dropped and the original plan ran. EXPLAIN shows that plan.
  void set_fallback_plan(const ProfileNode* plan, std::string_view reason = {}) {
    fallback_plan_ = plan;
    if (choices_) {
      choices_->retry_reason = reason;
    }
  }
  [[nodiscard]] const ProfileNode* fallback_plan() const { return fallback_plan_; }

  // While the query runs; thread-safe.
  void AddRows(int64_t rows) {
    rows_.fetch_add(rows, std::memory_order_relaxed);
    batches_.fetch_add(1, std::memory_order_relaxed);
  }
  void AddTime(std::chrono::nanoseconds time) {
    time_ns_.fetch_add(time.count(), std::memory_order_relaxed);
  }
  void AddSelfCpuTime(std::chrono::nanoseconds time) noexcept {
    self_cpu_ns_.fetch_add(time.count(), std::memory_order_relaxed);
  }
  void InvalidateCpuTime() noexcept { cpu_failed_.store(true, std::memory_order_relaxed); }
  void AddInstance() { instances_.fetch_add(1, std::memory_order_relaxed); }
  // Adds `value` to metric `name` (created with this unit at its first use).
  void Add(std::string_view name, MetricUnit unit, int64_t value);
  // Add, for a destructor (ProfileTimer's): it never throws. A metric it cannot record, because an
  // allocation or the lock failed, is dropped and counted in lost(); a profile describes a query,
  // so it never ends one.
  void AddNoThrow(std::string_view name, MetricUnit unit, int64_t value) noexcept;
  // Keeps the largest `value` of metric `name`.
  void Max(std::string_view name, MetricUnit unit, int64_t value);

  // After the query.
  [[nodiscard]] const std::string& name() const { return name_; }
  [[nodiscard]] const std::string& detail() const { return detail_; }
  [[nodiscard]] bool per_part() const { return per_part_; }
  [[nodiscard]] int64_t rows() const { return rows_.load(std::memory_order_relaxed); }
  [[nodiscard]] int64_t batches() const { return batches_.load(std::memory_order_relaxed); }
  // The metrics AddNoThrow dropped.
  [[nodiscard]] int64_t lost() const { return lost_.load(std::memory_order_relaxed); }
  [[nodiscard]] std::chrono::nanoseconds time() const {
    return std::chrono::nanoseconds(time_ns_.load(std::memory_order_relaxed));
  }
  [[nodiscard]] std::optional<std::chrono::nanoseconds> self_cpu_time() const {
    if (cpu_failed_.load(std::memory_order_relaxed)) {
      return std::nullopt;
    }
    return std::chrono::nanoseconds(self_cpu_ns_.load(std::memory_order_relaxed));
  }
  [[nodiscard]] int64_t instances() const { return instances_.load(std::memory_order_relaxed); }
  // In the order of their first use.
  [[nodiscard]] std::vector<ProfileMetric> metrics() const;
  [[nodiscard]] std::vector<const ProfileNode*> children() const;

 private:
  ProfileMetric& Find(std::string_view name, MetricUnit unit);  // under mutex_

  std::unique_ptr<OperatorChoices> choices_;
  std::string name_;
  std::string detail_;
  bool per_part_ = false;
  std::atomic<int64_t> rows_{0};
  std::atomic<int64_t> batches_{0};
  std::atomic<int64_t> time_ns_{0};
  CpuClock cpu_clock_ = nullptr;
  std::atomic<int64_t> self_cpu_ns_{0};
  std::atomic<bool> cpu_failed_{false};
  std::atomic<int64_t> instances_{0};
  std::atomic<int64_t> lost_{0};
  mutable std::mutex mutex_;
  std::vector<ProfileMetric> metrics_;
  std::vector<std::unique_ptr<ProfileNode>> children_;
  std::vector<std::unique_ptr<ProfileNode>> parked_;
  const ProfileNode* shared_producer_ = nullptr;
  const ProfileNode* fallback_plan_ = nullptr;
};

// Only the innermost scope owns the current thread's CPU. Pass Current() to a submitted
// task and enter a fresh scope there. Never transfer a clock reading between threads.
class CpuScope {
 public:
  explicit CpuScope(ProfileNode* node) noexcept;
  CpuScope(const CpuScope&) = delete;
  CpuScope& operator=(const CpuScope&) = delete;
  CpuScope(CpuScope&&) = delete;
  CpuScope& operator=(CpuScope&&) = delete;
  ~CpuScope();

  [[nodiscard]] static ProfileNode* Current() noexcept;

 private:
  void Charge(std::optional<int64_t> end) const noexcept;

  ProfileNode* node_ = nullptr;
  CpuScope* previous_ = nullptr;
  std::optional<int64_t> start_;
};

// Only opted-in profiles allocate decision storage. The normal profile and its
// metrics remain independent of tracing.
inline void TraceChoice(ProfileNode* slot, std::string_view phase, std::string_view rule,
                        plan::TraceOutcome outcome, std::string_view reason,
                        plan::PlannerTrace::Facts facts = {}) noexcept {
  if (slot != nullptr && slot->choices() != nullptr) {
    slot->RecordChoice(phase, rule, outcome, reason, facts);
  }
}

// Adds the time from its construction to its destruction to duration metric `name` of `node`;
// nothing without a node.
class ProfileTimer {
 public:
  ProfileTimer(ProfileNode* node, std::string_view name)
      : node_(node),
        name_(name),
        start_(node == nullptr ? std::chrono::steady_clock::time_point{}
                               : std::chrono::steady_clock::now()) {}
  ProfileTimer(const ProfileTimer&) = delete;
  ProfileTimer& operator=(const ProfileTimer&) = delete;
  ProfileTimer(ProfileTimer&&) = delete;
  ProfileTimer& operator=(ProfileTimer&&) = delete;
  ~ProfileTimer() {
    if (node_ != nullptr) {
      node_->AddNoThrow(name_, MetricUnit::kNanos,
                        std::chrono::duration_cast<std::chrono::nanoseconds>(
                            std::chrono::steady_clock::now() - start_)
                            .count());
    }
  }

 private:
  ProfileNode* node_;
  std::string_view name_;
  std::chrono::steady_clock::time_point start_;
};

}  // namespace antb1::exec
