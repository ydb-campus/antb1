#pragma once

#include <cstddef>
#include <functional>
#include <memory>
#include <string>
#include <vector>

#include "antb1/common/knobs.h"
#include "antb1/engine/debug.h"

namespace antb1::cli::tui {

struct DebugNode {
  std::string path;
  std::string branch;
  std::string name;
  std::string attributes;
  bool operator==(const DebugNode&) const = default;
};

using DebugTree = std::vector<DebugNode>;

struct DebugStep {
  plan::TraceEvent event;
  std::shared_ptr<const DebugTree> tree;
  std::string evidence;
  bool changed = false;
  bool rejected = false;
  bool truncated = false;

  bool SamePass(const DebugStep& other) const;
  bool Equivalent(const DebugStep& other) const;
};

struct DebugTarget {
  KnobId id;
  std::string selector;
  std::string label;
};

enum class Change { kSame, kNew, kChanged, kMoved };

struct TreeChanges {
  std::vector<Change> marks;
  std::vector<std::string> removed;
};

TreeChanges CompareTrees(const DebugTree& before, const DebugTree& after);

// The next pause is independent of the trace event and retained detail budgets.
// The history owns display data only, never logical roots or engine buffers.
class DebugHistory final : public engine::DebugListener {
 public:
  explicit DebugHistory(std::size_t max_bytes = 16uz * 1024 * 1024) : remaining_(max_bytes) {}

  void OnEvent(const plan::TraceEvent& event) override;
  void OnSetting(const plan::KnobEvaluation& setting) override;
  bool OnStep(const plan::TraceEvent& step, const Json& document) override;
  std::function<bool()> pause;
  std::vector<DebugStep> steps;
  std::vector<DebugTarget> targets;
  bool truncated = false;

 private:
  std::size_t remaining_;
  std::string summary_;
  std::string pending_;
  bool dropped_ = false;
};

}  // namespace antb1::cli::tui
