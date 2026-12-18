#include <algorithm>
#include <charconv>
#include <cstddef>
#include <span>
#include <string>
#include <string_view>
#include <system_error>
#include <utility>
#include <variant>
#include <vector>

#include "antb1/plan/stable_id.h"

namespace antb1::plan {
namespace {

const LogicalNode* Child(const LogicalNode& node, std::size_t position) {
  // Borrow wide set inputs. Looking up every selector in a UNION should stay linear
  // in the number of branches.
  const auto pick = [position](const auto& inputs) {
    return position < inputs.size() ? inputs[position].get() : nullptr;
  };
  if (const auto* op = std::get_if<UnionAllNode>(&node)) {
    return pick(op->inputs);
  }
  if (const auto* op = std::get_if<SetOperationNode>(&node)) {
    return pick(op->inputs);
  }
  return pick(InputsOf(node));
}

}  // namespace

PlanAddresses::PlanAddresses(const LogicalNodePtr& root)
    : root_(root), ids_(ComputeStableIds(root)) {
  Index(root_.get(), {.node = nullptr, .input = 0});
}

void PlanAddresses::Index(const LogicalNode* node, Parent parent) {
  if (node == nullptr) {
    return;
  }
  auto [it, first] = parents_.try_emplace(node, parent);
  // A second visit makes every descendant ambiguous too. A third adds no information.
  if (!first && std::exchange(it->second.repeated, true)) {
    return;
  }
  const auto id = ids_.find(node);
  if (id != ids_.end()) {
    auto [entry, unique] = unique_.try_emplace(id->second, node);
    if (!unique) {
      entry->second = nullptr;
    }
  }
  const auto inputs = InputsOf(*node);
  for (std::size_t i = 0; i < inputs.size(); ++i) {
    Index(inputs[i].get(), {.node = node, .input = i});
  }
}

std::string PlanAddresses::Selector(std::span<const std::size_t> path) const {
  const auto* node = root_.get();
  const std::string* anchor = nullptr;
  std::size_t depth = 0;
  for (std::size_t i = 0; i < path.size(); ++i) {
    if (node == nullptr) {
      return {};
    }
    const auto id = ids_.find(node);
    if (id != ids_.end() && unique_.at(id->second) != nullptr) {
      anchor = &id->second;
      depth = i;
    }
    node = Child(*node, path[i]);
  }
  const auto id = ids_.find(node);
  if (id == ids_.end()) {
    return {};
  }
  if (unique_.at(id->second) != nullptr) {
    return id->second;
  }
  if (anchor == nullptr) {
    return {};
  }
  auto selector = id->second + "~" + *anchor;
  for (const auto i : path.subspan(depth)) {
    selector += '/';
    selector += std::to_string(i);
  }
  return selector;
}

AddressMatch PlanAddresses::Resolve(std::string_view selector) const {
  const auto split = selector.find('~');
  const auto target = selector.substr(0, split);
  auto suffix = split == std::string_view::npos ? std::string_view{} : selector.substr(split + 1);
  const auto slash = suffix.find('/');
  if (target.empty() || (split != std::string_view::npos && slash == std::string_view::npos)) {
    return {};
  }
  const auto anchor = suffix.empty() ? target : suffix.substr(0, slash);
  const auto match = unique_.find(std::string(anchor));
  if (match == unique_.end() || !unique_.contains(std::string(target))) {
    return {};
  }
  const auto* node = match->second;

  std::vector<std::size_t> path;
  for (const auto* at = node; at != nullptr && at != root_.get();) {
    const Parent parent = parents_.at(at);
    path.push_back(parent.input);
    at = parent.node;
  }
  std::ranges::reverse(path);
  if (!suffix.empty()) {
    suffix.remove_prefix(slash);
  }
  while (!suffix.empty()) {
    suffix.remove_prefix(1);
    const auto part = suffix.substr(0, suffix.find('/'));
    if (part.empty() || (part.size() > 1 && part.front() == '0')) {
      return {};
    }
    std::size_t input = 0;
    const auto parsed = std::from_chars(part.data(), part.data() + part.size(), input);
    if (parsed.ec != std::errc{} || parsed.ptr != part.data() + part.size()) {
      return {};
    }
    if (node != nullptr) {
      node = Child(*node, input);
      if (node == nullptr) {
        return {};
      }
      path.push_back(input);
    }
    suffix.remove_prefix(part.size());
  }
  if (node == nullptr) {
    return {.status = AddressStatus::kAmbiguous};
  }
  const auto actual = ids_.find(node);
  if (actual == ids_.end() || actual->second != target) {
    return {};
  }
  return {.status = AddressStatus::kResolved, .node = node, .path = std::move(path)};
}

}  // namespace antb1::plan
