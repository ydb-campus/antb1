#include <algorithm>
#include <cstddef>
#include <filesystem>
#include <regex>
#include <sstream>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include <arrow/api.h>
#include <arrow/io/file.h>
#include <gtest/gtest.h>
#include <parquet/arrow/writer.h>

#include "antb1/engine/format.h"
#include "antb1/engine/session.h"

#include "../debug_history.h"
#include "../workspace.h"

namespace antb1::cli::tui {
namespace {
class PlanViewTest : public ::testing::Test {
 protected:
  void SetUp() override {
    path_ =
        std::filesystem::path(::testing::TempDir()) /
        (std::string(::testing::UnitTest::GetInstance()->current_test_info()->name()) + ".parquet");
    arrow::Int32Builder amounts;
    ASSERT_TRUE(amounts.AppendValues({1, 3, 0, 7}).ok());
    auto table = arrow::Table::Make(arrow::schema({arrow::field("amount", arrow::int32())}),
                                    {amounts.Finish().ValueOrDie()});
    auto file = arrow::io::FileOutputStream::Open(path_.string()).ValueOrDie();
    ASSERT_TRUE(parquet::arrow::WriteTable(*table, arrow::default_memory_pool(), file, 2).ok());
    ASSERT_TRUE(file->Close().ok());
  }

  void TearDown() override { std::filesystem::remove(path_); }

  std::filesystem::path path_;
};

TEST_F(PlanViewTest, SearchAndScrollingStayWithThePlanThatProducedThem) {
  Workspace ui(
      "SELECT amount AS extremely_long_alias_that_pushes_the_match_offscreen "
      "FROM sales WHERE amount > 1 ORDER BY amount");
  ASSERT_TRUE(ui.Register("sales=" + path_.string()).ok());
  constexpr Size kSize{.rows = 10, .columns = 36};
  const auto press = [&](Key key, bool control = false) {
    EXPECT_TRUE(ui.Handle({.key = key, .control = control}, kSize));
    return ui.Draw(kSize, false).frame.Render();
  };
  const auto find = [&](std::string text) {
    EXPECT_TRUE(ui.Handle({.key = Key::kText, .text = "/"}, kSize));
    EXPECT_TRUE(ui.Handle({.key = Key::kPaste, .text = std::move(text)}, kSize));
    return press(Key::kEnter);
  };
  press(Key::kF6);
  EXPECT_TRUE(press(Key::kTab).contains("> Explain"));
  const auto found = find("offscreen");
  EXPECT_TRUE(found.contains("Match 1/")) << found;
  EXPECT_TRUE(found.contains("\033[7moffscreen\033[0m"));
  EXPECT_TRUE(press(Key::kF8).contains("> Physical"));
  EXPECT_TRUE(find("no_such_text").contains("No matches"));
  const auto scrolled = press(Key::kEnd);
  EXPECT_EQ(press(Key::kLeft, true), found);
  EXPECT_EQ(press(Key::kRight, true), scrolled);
  const auto replaced = press(Key::kF8);
  EXPECT_FALSE(replaced.contains("No matches"));
  EXPECT_TRUE(replaced.contains("Output:"));
  EXPECT_TRUE(press(Key::kF7).contains("Rows discarded. F5"));
  const auto last = press(Key::kEnd);
  EXPECT_TRUE(last.contains("Total:"));
  EXPECT_TRUE(find("Total:").contains("No matches"));
}

TEST_F(PlanViewTest, PlanColorsDistinguishTheTreeOperatorsDetailsAndMeasuredCounters) {
  Workspace ui("SELECT SUM(amount) AS \"  [rows=alias]\" FROM sales");
  ASSERT_TRUE(ui.Register("sales=" + path_.string()).ok());
  constexpr Size kSize{.rows = 48, .columns = 400};
  for (const auto key : {Key::kF6, Key::kF8, Key::kF7}) {
    ASSERT_TRUE(ui.Handle({.key = key}, kSize));
    const auto colored = ui.Draw(kSize, true).frame.Render();
    EXPECT_TRUE(colored.contains("\033[1;36mScan\033[0m"));
    EXPECT_TRUE(colored.contains("\033[2m└─\033[0m"));
    EXPECT_TRUE(colored.contains("\033[32mtable=sales"));
    EXPECT_EQ(colored.contains("\033[35m[rows="), key == Key::kF7);
    EXPECT_FALSE(colored.contains("\033[35m[rows=alias]"));
    const auto plain = ui.Draw(kSize, false).frame.Render();
    EXPECT_FALSE(plain.contains("\033[1;36m"));
    EXPECT_FALSE(plain.contains("\033[32m"));
    EXPECT_FALSE(plain.contains("\033[35m"));
    EXPECT_TRUE(plain.contains("└─Scan table=sales"));
  }
}

TEST_F(PlanViewTest, AnalyzeKeepsAllTotalsWhenResizedAndRestoresFullPrecision) {
  Workspace ui("SELECT amount FROM sales");
  ASSERT_TRUE(ui.Register("sales=" + path_.string()).ok());
  constexpr Size kWide{.rows = 24, .columns = 160};
  ASSERT_TRUE(ui.Handle({.key = Key::kF7}, kWide));
  const auto draw = [&](int width) {
    return ui.Draw({.rows = 24, .columns = width}, false).frame.Render();
  };
  const auto wide = draw(160);
  EXPECT_TRUE(wide.contains("Analyze  Total: time="));
  EXPECT_TRUE(wide.contains(" rows=4 peak_memory="));
  EXPECT_TRUE(wide.contains(" threads="));
  const auto medium = draw(80);
  EXPECT_TRUE(medium.contains("Analyze  Total:"));
  EXPECT_TRUE(medium.contains("  4 rows  peak "));
  EXPECT_TRUE(medium.contains(" thread"));
  const auto small = draw(36);
  EXPECT_TRUE(small.contains("Analyze  Total:"));
  EXPECT_TRUE(small.contains(" 4r "));
  EXPECT_TRUE(std::regex_search(small, std::regex(R"(B [0-9]+t)")));
  EXPECT_EQ(wide, draw(160));
  ASSERT_TRUE(ui.Handle({.key = Key::kText, .text = " "}, kWide));
  EXPECT_TRUE(draw(160).contains("Analyze [stale]  Total: time="));
  const auto stale = draw(36);
  EXPECT_TRUE(stale.contains("Analyze* Σ "));
  EXPECT_TRUE(stale.contains(" 4r "));
  EXPECT_TRUE(stale.contains("B 1t"));
}

// Each plan line is a separate draw. Collapse the cursor movements and styles between lines.
std::string Show(Workspace& ui, Key key) {
  constexpr Size kSize{.rows = 72, .columns = 640};
  EXPECT_TRUE(ui.Handle({.key = key}, kSize));
  const auto screen = ui.Draw(kSize, false).frame.Render();
  return std::regex_replace(screen, std::regex("(\033\\[[0-9;?]*[a-zA-Z])+"), "\n");
}

// Compare all counters, including peak memory, on a single thread. Only durations vary.
std::string NormalizeDurations(const std::string& text) {
  return std::regex_replace(text, std::regex(R"(=[0-9]+\.[0-9]{3}m?s)"), "=<duration>");
}

TEST_F(PlanViewTest, MatchesEngineOutputAndOnlyAddressesTheLogicalPlan) {
  const std::string sql = "SELECT SUM(amount) AS total FROM sales WHERE amount > 1";
  auto reference = engine::Session::Make().ValueOrDie();
  ASSERT_TRUE(reference->RegisterParquet("sales", {path_.string()}).ok());
  const auto physical = reference->ExplainPhysical(sql).ValueOrDie();
  const auto profile = reference->ExplainAnalyze(sql).ValueOrDie();
  auto analyzed = engine::FormatProfile(profile, engine::ProfileFormat::kText);
  const auto begin = analyzed.find("Total: time=");
  ASSERT_NE(begin, std::string::npos);
  const auto end = analyzed.find('\n', begin);
  const auto heading = "Analyze  " + analyzed.substr(begin, end - begin);
  analyzed.erase(begin, end - begin + 1);
  for (const bool addresses : {false, true}) {
    SCOPED_TRACE(addresses);
    const auto logical = reference->Explain(sql, nullptr, addresses).ValueOrDie();
    std::string explain;
    std::string plan;
    std::string analyze;
    CliHooks hooks;
    hooks.workspace = [&](const WorkspaceFactory& start) -> arrow::Status {
      ARROW_ASSIGN_OR_RAISE(auto ui, start());
      explain = Show(*ui, Key::kF6);
      plan = Show(*ui, Key::kF8);
      analyze = Show(*ui, Key::kF7);
      return arrow::Status::OK();
    };
    std::vector<std::string> args{
        "antb1", "tui", "--threads", "1", "--table", "sales=" + path_.string(), "-c", sql};
    if (addresses) {
      args.emplace_back("--addresses");
    }
    std::istringstream input;
    std::ostringstream out;
    std::ostringstream err;
    ASSERT_EQ(RunCli(args, input, out, err, hooks), kExitOk) << err.str();
    EXPECT_TRUE(out.str().empty());
    EXPECT_TRUE(err.str().empty());
    EXPECT_TRUE(explain.contains(logical)) << logical;
    EXPECT_FALSE(explain.contains("Explain  SELECT"));
    EXPECT_EQ(explain.contains("[address="), addresses);
    EXPECT_TRUE(plan.contains(physical)) << physical;
    EXPECT_FALSE(plan.contains("Physical  SELECT"));
    EXPECT_FALSE(plan.contains("[address="));
    EXPECT_FALSE(plan.contains("Total: time="));
    EXPECT_TRUE(NormalizeDurations(analyze).contains(NormalizeDurations(heading))) << heading;
    EXPECT_EQ(analyze.find("Total:"), analyze.rfind("Total:"));
    EXPECT_TRUE(NormalizeDurations(analyze).contains(NormalizeDurations(analyzed))) << analyzed;
    EXPECT_FALSE(analyze.contains("[address="));
  }
}

TEST_F(PlanViewTest, DebugHistoryRetainsTargetsAndPhysicalTreeAcrossReplay) {
  const auto session = engine::Session::Make().ValueOrDie();
  ASSERT_TRUE(session->RegisterParquet("sales", {path_.string()}).ok());
  constexpr std::string_view kSql =
      "SELECT COUNT(*) FROM sales UNION ALL "
      "SELECT CAST(a.amount AS BIGINT) FROM sales a JOIN sales b ON a.amount=b.amount";
  DebugHistory saved;
  saved.pause = [&] {
    const auto& event = saved.steps.back().event;
    if (event.phase == "logical" && event.step == 4) {
      EXPECT_EQ(saved.targets.size(), 1U);
    }
    return event.phase != "physical" || event.step != 6;
  };
  ASSERT_TRUE(session->DebugPlan(kSql, saved).IsCancelled());
  ASSERT_EQ(saved.targets.size(), 2U);
  EXPECT_EQ(saved.targets.front().id, KnobId::kMetadataCount);
  EXPECT_TRUE(saved.targets.front().selector.starts_with("Aggregate:v1:"));
  EXPECT_EQ(saved.targets.back().id, KnobId::kProbeRowFilter);
  EXPECT_TRUE(saved.targets.back().selector.starts_with("Join:v1:"));

  // The aggregate has been replaced, but its original selector is still available.
  ASSERT_FALSE(saved.steps.empty());
  ASSERT_NE(saved.steps.back().tree, nullptr);
  const auto& tree = *saved.steps.back().tree;
  EXPECT_TRUE(std::ranges::contains(tree, "RowCount", &DebugNode::name));
  const auto join = std::ranges::find(tree, "HashJoin", &DebugNode::name);
  const auto build = std::ranges::find(tree, "HashBuild", &DebugNode::name);
  ASSERT_NE(join, tree.end());
  ASSERT_NE(build, tree.end());
  EXPECT_EQ(build->path.substr(0, build->path.rfind('/')), join->path);

  DebugHistory replay;
  ASSERT_TRUE(session->DebugPlan(kSql, replay).ok());
  ASSERT_EQ(replay.steps.size(), saved.steps.size() + 1);
  for (std::size_t i = 0; i < saved.steps.size(); ++i) {
    EXPECT_TRUE(saved.steps[i].Equivalent(replay.steps[i])) << saved.steps[i].event.rule;
  }
}
}  // namespace
}  // namespace antb1::cli::tui
