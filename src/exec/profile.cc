#include "antb1/exec/profile.h"

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <mutex>
#include <string>
#include <string_view>
#include <vector>

namespace antb1::exec {

void ProfileNode::RecordChoice(std::string_view phase, std::string_view rule,
                               plan::TraceOutcome outcome, std::string_view reason,
                               plan::PlannerTrace::Facts facts) noexcept {
  // A plan may open thousands of identical part operators. Group equal measurements
  // and bound distinct observations without retaining a worker's input or sink.
  constexpr std::size_t kMaxChoices = 128;
  if (!choices_ || (!choices_->selected_rule.empty() && choices_->selected_rule != rule)) {
    return;
  }
  try {
    const std::scoped_lock lock(mutex_);
    auto& records = choices_->decisions;
    for (auto& record : records) {
      if (record.rule == rule && record.phase == phase && record.reason == reason &&
          record.outcome == outcome &&
          std::ranges::equal(record.evidence, facts, [](const auto& a, const auto& b) {
            return a.key == b.key && a.value == b.value;
          })) {
        ++record.occurrences;
        return;
      }
    }
    if (records.size() == kMaxChoices) {
      choices_->dropped.fetch_add(1, std::memory_order_relaxed);
      return;
    }
    records.push_back(
        {.phase = phase, .rule = rule, .outcome = outcome, .reason = reason, .evidence = facts});
  } catch (...) {
    choices_->dropped.fetch_add(1, std::memory_order_relaxed);
  }
}

std::unique_ptr<ProfileNode> ProfileNode::NewProfile() const {
  if (choices_) {
    return std::make_unique<ProfileNode>(true, choices_->selected_rule);
  }
  return std::make_unique<ProfileNode>();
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
