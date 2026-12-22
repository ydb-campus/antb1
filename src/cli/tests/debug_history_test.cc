#include "../debug_history.h"

#include <string>
#include <vector>

#include <gtest/gtest.h>

namespace antb1::cli::tui {
namespace {
TEST(DebugHistoryTest, MatchesContentAndLocationWithoutMarkingRebuiltParents) {
  const DebugTree old{{.path = "", .branch = "", .name = "Join", .attributes = "x=y"},
                      {.path = "/0", .branch = "", .name = "Filter", .attributes = "x<3"},
                      {.path = "/0/0", .branch = "", .name = "Scan", .attributes = "left"},
                      {.path = "/1", .branch = "", .name = "Scan", .attributes = "right"},
                      {.path = "/2", .branch = "", .name = "Scan", .attributes = "duplicate"},
                      {.path = "/3", .branch = "", .name = "Scan", .attributes = "duplicate"}};
  const DebugTree current{{.path = "", .branch = "", .name = "Join", .attributes = "x=y"},
                          {.path = "/0", .branch = "", .name = "Filter", .attributes = "x<2"},
                          {.path = "/0/0", .branch = "", .name = "Scan", .attributes = "right"},
                          {.path = "/1", .branch = "", .name = "Scan", .attributes = "left"},
                          {.path = "/2", .branch = "", .name = "Limit", .attributes = "5"},
                          {.path = "/3", .branch = "", .name = "Scan", .attributes = "duplicate"}};
  const auto changes = CompareTrees(old, current);
  EXPECT_EQ(changes.marks, (std::vector{Change::kSame, Change::kChanged, Change::kMoved,
                                        Change::kMoved, Change::kNew, Change::kSame}));
  EXPECT_EQ(changes.removed, (std::vector<std::string>{"Scan duplicate"}));
}

TEST(DebugHistoryTest, BudgetDoesNotLosePassesOrRejectLabels) {
  DebugHistory history(1);
  const Json document = Json::Object{
      {"plan", Json::Object{{"name", "Scan"}, {"detail", "Scan t"}, {"inputs", Json::Array{}}}}};
  plan::TraceEvent event;
  event.phase = "logical";
  event.trial_id = 1;
  ASSERT_TRUE(history.OnStep(event, document));
  event.phase = "sharing";
  event.rule = "trial";
  event.outcome = plan::TraceOutcome::kRejected;
  history.OnEvent(event);
  event.trial_id = 2;
  ASSERT_TRUE(history.OnStep(event, document));
  ASSERT_EQ(history.steps.size(), 2U);
  EXPECT_TRUE(history.truncated);
  EXPECT_TRUE(history.steps[0].truncated);
  EXPECT_TRUE(history.steps[0].rejected);
  EXPECT_FALSE(history.steps[1].rejected);
  EXPECT_FALSE(history.steps[1].tree);
}

TEST(DebugHistoryTest, ComparesDecisionsWithoutTransientNumbers) {
  DebugHistory history;
  const Json document = Json::Object{{"plan", Json{}}};
  plan::TraceEvent event;
  event.phase = "search";
  event.rule = "candidate";
  for (const int cost : {5, 5, 8}) {
    ++event.event_id;
    event.evidence = {
        {"cost", cost}, {"rows", -1}, {"node_id", event.event_id}, {"duration_ns", event.event_id}};
    history.OnEvent(event);
    ASSERT_TRUE(history.OnStep(event, document));
  }
  EXPECT_TRUE(history.steps[0].Equivalent(history.steps[1]));
  EXPECT_FALSE(history.steps[1].Equivalent(history.steps[2]));
  EXPECT_TRUE(history.steps[0].evidence.contains("rows = —"));
  EXPECT_EQ(history.steps[0].tree, history.steps[1].tree);
  EXPECT_FALSE(history.steps[1].changed);
}

TEST(DebugHistoryTest, WinningCostSurvivesTruncationAndCancellationIsNotARejection) {
  DebugHistory history(4096);
  plan::TraceEvent event;
  event.phase = "dphyp";
  event.rule = "candidate";
  event.trial_id = 1;
  for (int i = 0; i < 200; ++i) {
    event.evidence = {{"cost", i}};
    history.OnEvent(event);
  }
  event.rule = "winner";
  event.evidence = {{"cost", 27}};
  history.OnEvent(event);
  ASSERT_TRUE(history.OnStep(event, Json::Object{{"plan", Json{}}}));
  EXPECT_TRUE(history.steps.front().truncated);
  EXPECT_TRUE(history.steps.front().evidence.starts_with("dphyp.winner"));
  EXPECT_TRUE(history.steps.front().evidence.contains("cost = 27"));
  event.rule = "trial";
  event.reason = "cancelled";
  event.outcome = plan::TraceOutcome::kRejected;
  history.OnEvent(event);
  EXPECT_FALSE(history.steps.front().rejected);
}

TEST(DebugHistoryTest, ValidationDistinguishesRuntimeAndPlannerSettings) {
  DebugHistory history;
  history.OnSetting({.run = 1, .local = true, .id = KnobId::kProbeRowFilter});
  history.OnSetting(
      {.setting = 1, .id = KnobId::kMetadataCount, .outcome = plan::KnobOutcome::kApplied});
  ASSERT_TRUE(history.OnStep({}, Json::Object{{"plan", Json{}}}));
  const auto& evidence = history.steps.front().evidence;
  EXPECT_TRUE(evidence.contains("probe_row_filter [1]  local  pending execution"));
  EXPECT_TRUE(evidence.contains("metadata_count [2]  global  applied"));
}

}  // namespace
}  // namespace antb1::cli::tui
