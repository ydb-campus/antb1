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

ProfileNode* ProfileNode::Child(std::size_t index) {
  const std::scoped_lock lock(mutex_);
  while (children_.size() <= index) {
    children_.push_back(std::make_unique<ProfileNode>(choices_ != nullptr));
  }
  return children_[index].get();
}

ProfileNode* ProfileNode::Park() {
  const std::scoped_lock lock(mutex_);
  parked_.push_back(std::make_unique<ProfileNode>(choices_ != nullptr));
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
