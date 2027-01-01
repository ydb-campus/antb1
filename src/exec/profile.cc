#include "antb1/exec/profile.h"

#include <algorithm>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <ctime>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace antb1::exec {
namespace {

constinit thread_local CpuScope* active_cpu = nullptr;

}  // namespace

std::optional<int64_t> ThreadCpuTime() noexcept {
  timespec ts{};
  if (clock_gettime(CLOCK_THREAD_CPUTIME_ID, &ts) != 0) {
    return std::nullopt;
  }
  return (std::chrono::seconds(ts.tv_sec) + std::chrono::nanoseconds(ts.tv_nsec)).count();
}

ProfileNode* CpuScope::Current() noexcept {
  return active_cpu == nullptr ? nullptr : active_cpu->node_;
}

CpuScope::CpuScope(ProfileNode* node) noexcept {
  if (node == nullptr || node->cpu_clock() == nullptr || node == Current()) {
    return;
  }
  node_ = node;
  previous_ = active_cpu;
  start_ = node_->cpu_clock()();
  // Use one sample on each transition, even when a part runs inline on its consumer.
  if (previous_ != nullptr) {
    previous_->Charge(start_);
  }
  active_cpu = this;
}

void CpuScope::Charge(std::optional<int64_t> end) const noexcept {
  if (start_ && end && *end >= *start_) {
    node_->AddSelfCpuTime(std::chrono::nanoseconds(*end - *start_));
  } else {
    node_->InvalidateCpuTime();
  }
}

CpuScope::~CpuScope() {
  if (node_ == nullptr) {
    return;
  }
  const auto end = node_->cpu_clock()();
  Charge(end);
  active_cpu = previous_;
  if (previous_ != nullptr) {
    previous_->start_ = end;
  }
}

void ProfileNode::RecordChoice(std::string_view phase, std::string_view rule,
                               plan::TraceOutcome outcome, std::string_view reason,
                               plan::PlannerTrace::Facts facts) noexcept {
  if (choices_) {
    choices_->Record(phase, rule, outcome, reason, facts);
  }
}

std::unique_ptr<ProfileNode> ProfileNode::NewProfile() const {
  auto node = std::make_unique<ProfileNode>(
      choices_ != nullptr, choices_ ? choices_->selected_rule : std::string_view{});
  node->set_cpu_clock(cpu_clock_);
  return node;
}

ProfileNode* ProfileNode::Child(std::size_t index) {
  const std::scoped_lock lock(mutex_);
  while (children_.size() <= index) {
    children_.push_back(NewProfile());
  }
  return children_[index].get();
}

ProfileNode* ProfileNode::Park() {
  const std::scoped_lock lock(mutex_);
  parked_.push_back(NewProfile());
  return parked_.back().get();
}

ProfileNode* ProfileNode::Adopt(std::unique_ptr<ProfileNode> node) {
  const std::scoped_lock lock(mutex_);
  parked_.push_back(std::move(node));
  return parked_.back().get();
}

ProfileMetric& ProfileNode::Find(std::string_view name, MetricUnit unit) {
  for (ProfileMetric& metric : metrics_) {
    if (metric.name == name) {
      return metric;
    }
  }
  metrics_.push_back(ProfileMetric{.name = std::string(name), .unit = unit, .value = 0});
  return metrics_.back();
}

void ProfileNode::Add(std::string_view name, MetricUnit unit, int64_t value) {
  const std::scoped_lock lock(mutex_);
  Find(name, unit).value += value;
}

void ProfileNode::AddNoThrow(std::string_view name, MetricUnit unit, int64_t value) noexcept {
  try {
    Add(name, unit, value);
  } catch (...) {  // std::bad_alloc, or std::system_error from the lock
    lost_.fetch_add(1, std::memory_order_relaxed);
  }
}

void ProfileNode::Max(std::string_view name, MetricUnit unit, int64_t value) {
  const std::scoped_lock lock(mutex_);
  ProfileMetric& metric = Find(name, unit);
  metric.value = std::max(metric.value, value);
}

std::vector<ProfileMetric> ProfileNode::metrics() const {
  const std::scoped_lock lock(mutex_);
  return metrics_;
}

std::vector<const ProfileNode*> ProfileNode::children() const {
  const std::scoped_lock lock(mutex_);
  std::vector<const ProfileNode*> out;
  out.reserve(children_.size());
  for (const auto& child : children_) {
    out.push_back(child.get());
  }
  return out;
}

}  // namespace antb1::exec
