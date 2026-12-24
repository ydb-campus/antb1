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
  event.phase = "logical";
  event.outcome = plan::TraceOutcome::kSkipped;
  ASSERT_TRUE(history.OnStep(event, document));
  ASSERT_EQ(history.steps.size(), 2U);
  EXPECT_TRUE(history.truncated);
  EXPECT_TRUE(history.steps[0].truncated);
  EXPECT_TRUE(history.steps[0].rejected);
  EXPECT_FALSE(history.steps[1].rejected);
  EXPECT_FALSE(history.steps[1].tree);
  EXPECT_FALSE(history.steps[1].changed);
}

TEST(DebugHistoryTest, TraceLimitMarksOnlyAffectedStepsAndPreservesRejectedAttempts) {
  DebugHistory history;
  const Json document = Json::Object{{"plan", Json{}}};
  plan::TraceEvent event;
  event.phase = "logical";
  event.attempt_id = 1;
  ASSERT_TRUE(history.OnStep(event, document));
  event.step = 1;
  event.evidence_truncated = true;
  ASSERT_TRUE(history.OnStep(event, document));
  EXPECT_TRUE(history.truncated);
  EXPECT_FALSE(history.steps.front().truncated);
  EXPECT_TRUE(history.steps.back().truncated);
  EXPECT_EQ(history.steps.back().Compare(history.steps.front()), StepComparison::kDifferent);

  event.phase = "planning";
  event.rule = "attempt";
  event.outcome = plan::TraceOutcome::kRejected;
  event.reason = "superseded";
  history.OnEvent(event);
  EXPECT_TRUE(history.steps.front().rejected);
  EXPECT_TRUE(history.steps.back().rejected);
}

TEST(DebugHistoryTest, CountsSelectorsAgainstDetailBudgetAndReleasesSupersededTargets) {
  const std::string address(1024, 'x');
  const auto document = [&](const std::string& name) -> Json {
    return Json::Object{
        {"plan",
         Json::Object{
             {"name", name}, {"detail", name}, {"address", address}, {"inputs", Json::Array{}}}}};
  };
  DebugHistory history(1800);
  plan::TraceEvent event;
  event.attempt_id = 1;
  event.phase = "logical";
  event.step = 4;
  ASSERT_TRUE(history.OnStep(event, document("Aggregate")));
  ASSERT_EQ(history.targets.size(), 1U);
  EXPECT_FALSE(history.truncated);
  event.phase = "physical";
  event.step = 1;
  ASSERT_TRUE(history.OnStep(event, document("Join")));
  ASSERT_EQ(history.targets.size(), 1U);
  EXPECT_TRUE(history.steps.back().truncated);
  EXPECT_NE(history.steps.back().tree, nullptr);
  EXPECT_EQ(history.steps.back().Compare(history.steps.back()), StepComparison::kTruncated);

  event.attempt_id = 2;
  event.phase = "logical";
  event.step = 0;
  ASSERT_TRUE(history.OnStep(event, Json::Object{{"plan", Json{}}}));
  EXPECT_TRUE(history.targets.empty());
  event.phase = "physical";
  event.step = 1;
  ASSERT_TRUE(history.OnStep(event, document("Join")));
  ASSERT_EQ(history.targets.size(), 1U);
  EXPECT_EQ(history.targets.front().id, KnobId::kProbeRowFilter);
  EXPECT_FALSE(history.steps.back().truncated);
}

TEST(DebugHistoryTest, IgnoresRecorderIdentitiesButPreservesReaderPositions) {
  DebugHistory history;
  plan::TraceEvent event;
  for (const int id : {1, 2, 3}) {
    event.phase = "sharing";
    event.rule = "protect_consumer";
    event.evidence = {{"producer", id}, {"other_producer", id}};
    history.OnEvent(event);
    event.rule = "fact_filter";
    event.evidence = {{"lookup", id}, {"result", id}};
    history.OnEvent(event);
    event.rule = "lookup_keys";
    event.evidence = {{"reader", id}};
    history.OnEvent(event);
    event.rule = "compact_periods";
    event.evidence = {{"reader", id == 3 ? 1 : 0}};
    history.OnEvent(event);
    event.phase = "dphyp";
    event.rule = "keep_parent";
    event.evidence = {{"failed_input", id}};
    history.OnEvent(event);
    ASSERT_TRUE(history.OnStep(event, Json::Object{{"plan", Json{}}}));
    EXPECT_TRUE(history.steps.back().event.evidence.empty());
  }
  EXPECT_EQ(history.steps[0].Compare(history.steps[1]), StepComparison::kSame);
  EXPECT_EQ(history.steps[1].Compare(history.steps[2]), StepComparison::kDifferent);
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
  EXPECT_EQ(history.steps[0].Compare(history.steps[1]), StepComparison::kSame);
  EXPECT_EQ(history.steps[1].Compare(history.steps[2]), StepComparison::kDifferent);
  EXPECT_TRUE(history.steps[0].evidence.contains("rows = —"));
  EXPECT_EQ(history.steps[0].tree, history.steps[1].tree);
  EXPECT_FALSE(history.steps[1].changed);

  RestartTarget restart(Restart::kDivergence, history.steps, 0);
  EXPECT_TRUE(restart.Visit(history.steps[1]).empty());
  EXPECT_EQ(restart.Visit(history.steps[2]), "First divergence");
  EXPECT_FALSE(restart.seeking());
}

TEST(DebugHistoryTest, SelectedPassMatchesOccurrenceWithinAttemptAndTrial) {
  DebugStep pass;
  pass.event.phase = "logical";
  pass.event.rule = "unnest";
  pass.event.step = 1;
  auto other_trial = pass;
  ++other_trial.event.trial_id;
  auto retry = pass;
  ++retry.event.attempt_id;
  RestartTarget restart(Restart::kSelected, {pass, other_trial, retry, pass, pass}, 3);
  EXPECT_TRUE(restart.Visit(other_trial).empty());
  EXPECT_TRUE(restart.Visit(pass).empty());
  EXPECT_TRUE(restart.Visit(retry).empty());
  EXPECT_TRUE(restart.seeking());
  pass.event.outcome = plan::TraceOutcome::kSkipped;
  EXPECT_EQ(restart.Visit(pass), "Selected pass");
  EXPECT_FALSE(restart.seeking());
}

TEST(DebugHistoryTest, KnownDifferencesTakePrecedenceOverTruncation) {
  DebugHistory history;
  ASSERT_TRUE(history.OnStep({}, Json::Object{{"plan", Json{}}}));
  const auto& full = history.steps.front();
  const auto check = [&](const DebugStep& partial) {
    RestartTarget old_limit(Restart::kDivergence, {partial}, 0);
    EXPECT_EQ(old_limit.Visit(full), "First divergence");
    RestartTarget new_limit(Restart::kDivergence, {full}, 0);
    EXPECT_EQ(new_limit.Visit(partial), "First divergence");
  };
  auto partial = full;
  partial.truncated = true;
  partial.tree.reset();
  partial.event.rule = "different";
  check(partial);
  partial.event = full.event;
  partial.event.outcome = plan::TraceOutcome::kSkipped;
  check(partial);
  partial.event = full.event;
  partial.event.reason = "disabled";
  check(partial);

  plan::TraceEvent event;
  event.evidence_truncated = true;
  DebugHistory changed;
  ASSERT_TRUE(
      changed.OnStep(event, Json::Object{{"plan", Json::Object{{"name", "Scan"},
                                                               {"detail", "Scan t"},
                                                               {"inputs", Json::Array{}}}}}));
  check(changed.steps.front());
}

TEST(DebugHistoryTest, IncompleteEvidenceCannotProveADivergenceOrMatch) {
  DebugHistory history;
  ASSERT_TRUE(history.OnStep({}, Json::Object{{"plan", Json{}}}));
  const auto& full = history.steps.front();
  auto partial = full;
  partial.truncated = true;
  partial.evidence = "incomplete";
  RestartTarget old_limit(Restart::kDivergence, {partial}, 0);
  EXPECT_EQ(old_limit.Visit(full), "Comparison stopped at truncated evidence");
  RestartTarget new_limit(Restart::kDivergence, {full}, 0);
  EXPECT_EQ(new_limit.Visit(partial), "Comparison stopped at truncated evidence");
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
