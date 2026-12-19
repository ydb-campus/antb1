#include "antb1/common/knobs.h"

#include <algorithm>
#include <array>
#include <charconv>
#include <cstddef>
#include <expected>
#include <set>
#include <span>
#include <string>
#include <string_view>
#include <system_error>
#include <utility>
#include <vector>

#include "antb1/common/check.h"

namespace antb1 {
namespace {

constexpr std::array kSwitchValues{KnobValue::kAuto, KnobValue::kOff};
constexpr std::array kRegistry{KnobDescriptor{.id = KnobId::kProbeRowFilter,
                                              .name = "probe_row_filter",
                                              .type = KnobType::kSwitch,
                                              .domain = kSwitchValues,
                                              .default_value = KnobValue::kAuto,
                                              .phase = KnobPhase::kExecution,
                                              .scope = KnobScope::kGlobalOrJoin,
                                              .site = "KeyScanOf"},
                               KnobDescriptor{.id = KnobId::kMetadataCount,
                                              .name = "metadata_count",
                                              .type = KnobType::kSwitch,
                                              .domain = kSwitchValues,
                                              .default_value = KnobValue::kAuto,
                                              .phase = KnobPhase::kPlanner,
                                              .scope = KnobScope::kGlobalOrAggregate,
                                              .site = "CountStarToRowCount"},
                               KnobDescriptor{.id = KnobId::kSharedSubplans,
                                              .name = "shared_subplans",
                                              .type = KnobType::kSwitch,
                                              .domain = kSwitchValues,
                                              .default_value = KnobValue::kAuto,
                                              .phase = KnobPhase::kExecution,
                                              .scope = KnobScope::kGlobal,
                                              .site = "MaterializableSubPlans"}};

static_assert(kRegistry.size() == std::to_underlying(KnobId::kCount));

const KnobDescriptor* FindKnob(KnobId id) {
  return std::ranges::find(kRegistry, id, &KnobDescriptor::id);
}

std::string_view ValueName(KnobValue value) {
  switch (value) {
    case KnobValue::kAuto:
      return "auto";
    case KnobValue::kOff:
      return "off";
  }
  std::unreachable();
}

// The case-sensitive selector vocabulary in ADR 0031. Matching the target kind to a decision
// site and resolving its input path are separate from validating the wire format here.
constexpr std::array<std::string_view, 15> kKinds{
    "Scan",      "RowCount",       "Filter",        "Compute",  "Project",
    "Aggregate", "GroupAggregate", "GroupingSets",  "Window",   "Sort",
    "Limit",     "Join",           "DependentJoin", "UnionAll", "SetOperation"};

bool ValidId(std::string_view id) {
  const auto tag = id.find(":v");
  if (tag == std::string_view::npos || !std::ranges::contains(kKinds, id.substr(0, tag))) {
    return false;
  }
  // Versions are opaque positive decimal strings. A well-formed future version is unresolved
  // at lookup, so the parser need not convert it to a machine integer.
  id.remove_prefix(tag + 2);
  const auto colon = id.find(':');
  if (colon == std::string_view::npos || colon == 0 || id.front() == '0' ||
      id.substr(0, colon).find_first_not_of("0123456789") != std::string_view::npos) {
    return false;
  }
  id.remove_prefix(colon + 1);
  return id.size() == 32 && id.find_first_not_of("0123456789abcdef") == std::string_view::npos;
}

bool ValidSelector(std::string_view selector) {
  const auto split = selector.find('~');
  if (!ValidId(selector.substr(0, split))) {
    return false;
  }
  if (split == std::string_view::npos) {
    return true;
  }
  selector.remove_prefix(split + 1);
  auto slash = selector.find('/');
  if (slash == std::string_view::npos || !ValidId(selector.substr(0, slash))) {
    return false;
  }
  do {
    selector.remove_prefix(slash + 1);
    slash = selector.find('/');
    const auto index = selector.substr(0, slash);
    if (index.empty() || (index.size() > 1 && index.front() == '0')) {
      return false;
    }
    std::size_t input = 0;
    const auto* begin = index.data();
    const auto* end = begin + index.size();
    const auto parsed = std::from_chars(begin, end, input);
    if (parsed.ec != std::errc{} || parsed.ptr != end) {
      return false;
    }
  } while (slash != std::string_view::npos);
  return true;
}

}  // namespace

std::span<const KnobDescriptor> KnobRegistry() { return kRegistry; }

const KnobDescriptor& KnobInfo(KnobId id) {
  const auto* const knob = FindKnob(id);
  ANTB1_CHECK(knob != kRegistry.end());
  return *knob;
}

std::string_view KnobName(KnobId id) {
  const auto* const knob = FindKnob(id);
  return knob == kRegistry.end() ? std::string_view{} : knob->name;
}

std::expected<std::vector<KnobSetting>, std::string> ParseKnobs(
    std::span<const std::string> settings) {
  std::set<std::pair<KnobId, std::string_view>> seen;
  std::vector<KnobSetting> result;
  result.reserve(settings.size());
  for (const std::string_view setting : settings) {
    const auto equals = setting.find('=');
    if (equals == std::string_view::npos ||
        setting.find('=', equals + 1) != std::string_view::npos) {
      return std::unexpected<std::string>("expected name[@selector]=value");
    }
    const auto target = setting.substr(0, equals);
    const auto at = target.find('@');
    const auto* const knob =
        std::ranges::find(kRegistry, target.substr(0, at), &KnobDescriptor::name);
    if (knob == kRegistry.end()) {
      return std::unexpected<std::string>("unknown knob name");
    }
    std::string_view selector;
    if (at != std::string_view::npos) {
      if (knob->scope == KnobScope::kGlobal) {
        return std::unexpected<std::string>("this knob only accepts a global setting");
      }
      selector = target.substr(at + 1);
      if (!ValidSelector(selector)) {
        return std::unexpected<std::string>("invalid knob selector");
      }
    }
    const auto value = std::ranges::find(knob->domain, setting.substr(equals + 1), ValueName);
    if (value == knob->domain.end()) {
      return std::unexpected<std::string>("invalid knob value (expected auto or off)");
    }
    if (!seen.emplace(knob->id, selector).second) {
      return std::unexpected<std::string>("duplicate knob setting");
    }
    result.push_back({.id = knob->id, .selector = std::string(selector), .value = *value});
  }
  return result;
}

}  // namespace antb1
