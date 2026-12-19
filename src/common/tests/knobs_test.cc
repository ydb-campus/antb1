#include "antb1/common/knobs.h"

#include <algorithm>
#include <array>
#include <cstddef>
#include <format>
#include <initializer_list>
#include <limits>
#include <string>
#include <string_view>
#include <vector>

#include <gtest/gtest.h>

namespace antb1 {
namespace {

constexpr std::string_view kDigest = "0123456789abcdef0123456789abcdef";
constexpr std::string_view kJoin = "Join:v1:0123456789abcdef0123456789abcdef";
constexpr std::string_view kAnchor = "Project:v1:fedcba9876543210fedcba9876543210";

std::string Local(std::string_view selector, std::string_view value = "auto") {
  return std::format("probe_row_filter@{}={}", selector, value);
}

auto Parse(std::initializer_list<std::string> settings) { return ParseKnobs(settings); }

void ExpectRejected(std::initializer_list<std::string> settings) {
  const auto result = ParseKnobs(settings);
  ASSERT_FALSE(result.has_value());
  EXPECT_FALSE(result.error().empty());
  EXPECT_FALSE(result.error().contains("private"));
  EXPECT_FALSE(result.error().contains(kDigest));
  EXPECT_FALSE(result.error().contains(kAnchor));
}

TEST(KnobsTest, RegistryDescribesEachSwitchAndItsDecisionSite) {
  ASSERT_EQ(KnobRegistry().size(), 3U);
  const auto& probe = KnobInfo(KnobId::kProbeRowFilter);
  EXPECT_EQ(probe.name, "probe_row_filter");
  EXPECT_EQ(probe.phase, KnobPhase::kExecution);
  EXPECT_EQ(probe.scope, KnobScope::kGlobalOrJoin);
  EXPECT_EQ(probe.site, "KeyScanOf");

  const auto& metadata = KnobInfo(KnobId::kMetadataCount);
  EXPECT_EQ(metadata.name, "metadata_count");
  EXPECT_EQ(metadata.phase, KnobPhase::kPlanner);
  EXPECT_EQ(metadata.scope, KnobScope::kGlobalOrAggregate);
  EXPECT_EQ(metadata.site, "CountStarToRowCount");

  const auto& shared = KnobInfo(KnobId::kSharedSubplans);
  EXPECT_EQ(shared.name, "shared_subplans");
  EXPECT_EQ(shared.phase, KnobPhase::kExecution);
  EXPECT_EQ(shared.scope, KnobScope::kGlobal);
  EXPECT_EQ(shared.site, "MaterializableSubPlans");

  for (const auto& descriptor : KnobRegistry()) {
    EXPECT_EQ(&KnobInfo(descriptor.id), &descriptor);
    EXPECT_EQ(KnobName(descriptor.id), descriptor.name);
    EXPECT_EQ(descriptor.type, KnobType::kSwitch);
    EXPECT_EQ(descriptor.default_value, KnobValue::kAuto);
    EXPECT_TRUE(
        std::ranges::equal(descriptor.domain, std::array{KnobValue::kAuto, KnobValue::kOff}));
    for (const auto value : descriptor.domain) {
      const std::string_view spelling = value == KnobValue::kAuto ? "auto" : "off";
      const auto parsed = Parse({std::format("{}={}", descriptor.name, spelling)});
      ASSERT_TRUE(parsed.has_value()) << parsed.error();
      ASSERT_EQ(parsed->size(), 1U);
      EXPECT_EQ(parsed->front().id, descriptor.id);
      EXPECT_EQ(parsed->front().value, value);
      EXPECT_TRUE(parsed->front().selector.empty());
    }
  }
  EXPECT_TRUE(KnobName(KnobId::kCount).empty());
}

TEST(KnobsDeathTest, DescriptorLookupRequiresARegisteredId) {
  EXPECT_DEATH(KnobInfo(KnobId::kCount), "check failed");
}

TEST(KnobsTest, SharedSubplansOnlyAcceptsOneGlobalSwitch) {
  ExpectRejected({std::format("shared_subplans@{}=off", kJoin)});
  ExpectRejected({std::format("shared_subplans@{}~{}/0=auto", kJoin, kAnchor)});
  ExpectRejected({"shared_subplans@private=off"});
  ExpectRejected({"shared_subplans=off", "shared_subplans=auto"});
  ExpectRejected({"shared_subplans=on"});
}

TEST(KnobsTest, ParsesMixedPhasesAndChecksDuplicatesPerKnob) {
  const auto selector = std::format("Aggregate:v1:{}~{}/0", kDigest, kAnchor);
  const auto local = std::format("metadata_count@{}=auto", selector);
  const auto parsed = Parse({"metadata_count=off", "probe_row_filter=off", local, Local(selector)});
  ASSERT_TRUE(parsed.has_value()) << parsed.error();
  ASSERT_EQ(parsed->size(), 4U);
  EXPECT_EQ((*parsed)[0].id, KnobId::kMetadataCount);
  EXPECT_TRUE((*parsed)[0].selector.empty());
  EXPECT_EQ((*parsed)[0].value, KnobValue::kOff);
  EXPECT_EQ((*parsed)[1].id, KnobId::kProbeRowFilter);
  EXPECT_EQ((*parsed)[2].id, KnobId::kMetadataCount);
  EXPECT_EQ((*parsed)[2].selector, selector);
  EXPECT_EQ((*parsed)[2].value, KnobValue::kAuto);
  // Target kind compatibility is checked by the resolver at the relevant decision site.
  EXPECT_EQ((*parsed)[3].id, KnobId::kProbeRowFilter);
  EXPECT_EQ((*parsed)[3].selector, selector);
  ExpectRejected({"metadata_count=off", "probe_row_filter=auto", "metadata_count=auto"});
  ExpectRejected({local, std::format("metadata_count@{}=off", selector)});
  ExpectRejected({"metadata_count=private"});
  ExpectRejected({"metadata_count@private=off"});
}

TEST(KnobsTest, PreservesRequestOrderAndOwnsSelectorsWithoutResolvingThem) {
  const auto empty = Parse({});
  ASSERT_TRUE(empty.has_value());
  EXPECT_TRUE(empty->empty());

  // Bare and qualified selectors might resolve to the same target. Only a plan can tell.
  const auto first = std::format("{}~{}/0/0", kJoin, kAnchor);
  const auto second = std::format("{}~{}/1/0", kJoin, kAnchor);
  const auto parsed =
      Parse({Local(first), "probe_row_filter=off", Local(kJoin), Local(second, "off")});
  ASSERT_TRUE(parsed.has_value()) << parsed.error();
  ASSERT_EQ(parsed->size(), 4U);
  EXPECT_EQ((*parsed)[0].selector, first);
  EXPECT_EQ((*parsed)[0].value, KnobValue::kAuto);
  EXPECT_TRUE((*parsed)[1].selector.empty());
  EXPECT_EQ((*parsed)[1].value, KnobValue::kOff);
  EXPECT_EQ((*parsed)[2].selector, kJoin);
  EXPECT_EQ((*parsed)[2].value, KnobValue::kAuto);
  EXPECT_EQ((*parsed)[3].selector, second);
  EXPECT_EQ((*parsed)[3].value, KnobValue::kOff);
}

TEST(KnobsTest, AcceptsAllFrozenKindsAndWellFormedFutureVersions) {
  for (const auto* kind : {"Scan", "RowCount", "Filter", "Compute", "Project", "Aggregate",
                           "GroupAggregate", "GroupingSets", "Window", "Sort", "Limit", "Join",
                           "DependentJoin", "UnionAll", "SetOperation"}) {
    SCOPED_TRACE(kind);
    const auto target = std::format("{}:v2:{}", kind, kDigest);
    const auto qualified = std::format("{}~{}:v123:{}/0/{}", kJoin, kind, kDigest,
                                       std::numeric_limits<std::size_t>::max());
    const auto parsed = Parse({Local(target), Local(qualified)});
    ASSERT_TRUE(parsed.has_value()) << parsed.error();
    ASSERT_EQ(parsed->size(), 2U);
    EXPECT_EQ((*parsed)[0].selector, target);
    EXPECT_EQ((*parsed)[1].selector, qualified);
  }
}

TEST(KnobsTest, RejectsInvalidSettingsWithoutEchoingPrivateArguments) {
  for (const auto* setting :
       {"", "private", "private=off", "=off", "probe_row_filter", "Probe_row_filter=off",
        " probe_row_filter=off", "probe_row_filter =off",
        "probe_row_filter=", "probe_row_filter=private", "probe_row_filter=on",
        "probe_row_filter=OFF", "probe_row_filter= off", "probe_row_filter=off ",
        "probe_row_filter=0", "probe_row_filter=auto=private", "probe_row_filter@=off"}) {
    SCOPED_TRACE(setting);
    ExpectRejected({setting});
  }
  ExpectRejected({Local(kJoin, "private")});
  ExpectRejected({Local(kJoin, "auto=private")});
  ExpectRejected({Local(std::format("@{}", kJoin))});
  ExpectRejected({Local(std::format("{}@{}", kJoin, kAnchor))});
  ExpectRejected({std::string("probe_row_filter=off") + '\0' + "private"});
}

TEST(KnobsTest, ChecksTargetAndAnchorSyntaxIdentically) {
  const std::vector<std::string> invalid{
      "",
      "Join",
      "join:v1:0123456789abcdef0123456789abcdef",
      "Unknown:v1:0123456789abcdef0123456789abcdef",
      "Join:v1:",
      "Join:v1:0123456789abcdef0123456789abcde",
      "Join:v1:0123456789abcdef0123456789abcdef0",
      "Join:v1:0123456789abcdef0123456789abcdeF",
      "Join:v1:0123456789abcdef0123456789abcdeg",
      std::string("Join:v1:0123456789abcdef0123456789abcde") + '\0',
      std::format(":v1:{}", kDigest),
      std::format("Join:{}", kDigest),
      std::format("Join:v1{}", kDigest),
      std::format("Join:v1::{}", kDigest)};
  const auto reject = [](std::string_view id) {
    SCOPED_TRACE(id);
    ExpectRejected({Local(id)});
    ExpectRejected({Local(std::format("{}~{}/1", kJoin, id))});
  };
  for (const auto& id : invalid) {
    reject(id);
  }
  for (const auto* version :
       {"", "1", "V1", "v", "v0", "v01", "v-1", "v+1", "v 1", "v1.0", "v2x"}) {
    reject(std::format("Join:{}:{}", version, kDigest));
  }
}

TEST(KnobsTest, RequiresOneAnchorAndCanonicalInRangeInputIndices) {
  const auto prefix = std::format("{}~{}", kJoin, kAnchor);
  ExpectRejected({Local(std::format("{}/1", kJoin))});
  ExpectRejected({Local(std::format("{}~{}/1", prefix, kAnchor))});
  for (const auto* suffix :
       {"", "/", "//", "//1", "/0/", "/1//2", "/00", "/01", "/1/00", "/+1", "/-1", "/1x", "/0/1.0",
        "/ 2", "/1 ", "/1/2~3", "/18446744073709551616"}) {
    SCOPED_TRACE(suffix);
    ExpectRejected({Local(prefix + suffix)});
  }
}

TEST(KnobsTest, RejectsRepeatedScopesEvenWithIdenticalValues) {
  const auto selector = std::format("{}~{}/0/2", kJoin, kAnchor);
  ExpectRejected({"probe_row_filter=auto", "probe_row_filter=auto"});
  ExpectRejected({"probe_row_filter=auto", Local(kJoin), "probe_row_filter=off"});
  ExpectRejected({Local(kJoin), Local(kJoin)});
  ExpectRejected({Local(selector), "probe_row_filter=off", Local(selector, "off")});
}

}  // namespace
}  // namespace antb1
