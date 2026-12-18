#pragma once

#include <cstddef>
#include <span>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

#include "antb1/plan/logical_plan.h"

namespace antb1::plan {

// Private structural addresses for replay, independent of trace ordinals. Keep the root alive
// while using the result. Nodes without a portable source or complete binding are absent.
using StableIds = std::unordered_map<const LogicalNode*, std::string>;
StableIds ComputeStableIds(const LogicalNodePtr& root);

enum class AddressStatus { kUnresolved, kAmbiguous, kResolved };

struct AddressMatch {
  AddressStatus status = AddressStatus::kUnresolved;
  const LogicalNode* node = nullptr;
  // Absolute path from this root. Different occurrences in a DAG can reach the same node.
  std::vector<std::size_t> path;
};

// Index a single immutable decision input. The index retains its root. Rebuild the index when a
// rewrite or a retry replaces the tree. Never interpret a digest as a proof of equivalence.
class PlanAddresses {
 public:
  explicit PlanAddresses(const LogicalNodePtr& root);
  [[nodiscard]] const StableIds& ids() const { return ids_; }
  // An empty string means the occurrence cannot be addressed unambiguously.
  [[nodiscard]] std::string Selector(std::span<const std::size_t> path) const;
  // Bare ID or <id>~<unique-ancestor-id>/<input>/... (zero-based). Never fall back to a
  // different occurrence if a qualified target has disappeared.
  [[nodiscard]] AddressMatch Resolve(std::string_view selector) const;

 private:
  struct Parent {
    const LogicalNode* node;
    std::size_t input;
    bool repeated = false;
  };
  void Index(const LogicalNode* node, Parent parent);
  LogicalNodePtr root_;
  StableIds ids_;
  std::unordered_map<const LogicalNode*, Parent> parents_;
  // A null value means two or more paths, including paths to the same shared object.
  std::unordered_map<std::string, const LogicalNode*> unique_;
};

}  // namespace antb1::plan
