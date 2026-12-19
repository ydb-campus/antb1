#pragma once

#include <cstdint>
#include <expected>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace antb1 {

// ADR 0031. A local auto restores the normal policy under a global off. Neither value can
// force an optimization past its safety checks.
enum class KnobId : std::uint8_t { kProbeRowFilter, kMetadataCount, kSharedSubplans, kCount };
enum class KnobValue : std::uint8_t { kAuto, kOff };
enum class KnobType : std::uint8_t { kSwitch };
enum class KnobPhase : std::uint8_t { kExecution, kPlanner };
enum class KnobScope : std::uint8_t { kGlobalOrJoin, kGlobalOrAggregate, kGlobal };

struct KnobDescriptor {
  KnobId id;
  std::string_view name;
  KnobType type;
  std::span<const KnobValue> domain;
  KnobValue default_value;
  KnobPhase phase;
  KnobScope scope;
  std::string_view site;
};

// The descriptors, names and domains have static lifetime.
std::span<const KnobDescriptor> KnobRegistry();
// KnobInfo requires a registered ID. KnobName returns an empty view for unknown IDs.
const KnobDescriptor& KnobInfo(KnobId id);
std::string_view KnobName(KnobId id);

struct KnobSetting {
  KnobId id = KnobId::kProbeRowFilter;
  std::string selector;  // Empty for the global setting.
  KnobValue value = KnobValue::kAuto;
};

// Parse name[@selector]=value in request order. Reject duplicate spellings here. Determining
// whether distinct selectors bind to the same occurrence requires the decision's input tree.
// Errors omit private arguments, including selector IDs.
std::expected<std::vector<KnobSetting>, std::string> ParseKnobs(
    std::span<const std::string> settings);

}  // namespace antb1
