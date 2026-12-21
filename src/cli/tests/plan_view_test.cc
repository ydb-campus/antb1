#include <filesystem>
#include <regex>
#include <sstream>
#include <string>
#include <utility>
#include <vector>

#include <arrow/api.h>
#include <arrow/io/file.h>
#include <gtest/gtest.h>
#include <parquet/arrow/writer.h>

#include "antb1/engine/format.h"
#include "antb1/engine/session.h"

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
  const auto analyzed = engine::FormatProfile(profile, engine::ProfileFormat::kText);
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
    EXPECT_EQ(explain.contains("[address="), addresses);
    EXPECT_TRUE(plan.contains(physical)) << physical;
    EXPECT_FALSE(plan.contains("[address="));
    EXPECT_FALSE(plan.contains("Total: time="));
    EXPECT_TRUE(NormalizeDurations(analyze).contains(NormalizeDurations(analyzed))) << analyzed;
    EXPECT_FALSE(analyze.contains("[address="));
  }
}
}  // namespace
}  // namespace antb1::cli::tui
