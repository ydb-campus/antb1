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

TEST_F(PlanViewTest, DebugPaletteUsesSelectionAndPreservesGridUntilAnotherSubmission) {
  constexpr Size kSize{.rows = 30, .columns = 140};
  const std::string sql = "SELECT amount FROM sales";
  Workspace ui(sql + "\nunfinished draft");
  ASSERT_TRUE(ui.Register("sales=" + path_.string()).ok());
  const auto draw = [&] { return ui.Draw(kSize, false).frame.Render(); };
  ASSERT_TRUE(ui.Handle({.key = Key::kEnd, .shift = true}, kSize));
  ASSERT_TRUE(ui.Handle({.key = Key::kF5}, kSize));
  ASSERT_TRUE(ui.Handle({.key = Key::kTab}, kSize));
  ASSERT_TRUE(ui.Handle({.key = Key::kDown}, kSize));
  EXPECT_TRUE(draw().contains("Row 2/4"));
  ASSERT_TRUE(ui.Handle({.key = Key::kControl, .text = "p"}, kSize));
  ASSERT_TRUE(ui.Handle({.key = Key::kPaste, .text = "debug optimizations"}, kSize));
  EXPECT_EQ(ui.BusyMessage(Key::kEnter, kSize), "Debugging optimizations...");
  ASSERT_TRUE(ui.Handle({.key = Key::kEnter}, kSize));

  bool paused = false;
  ASSERT_TRUE(ui.RunPending([&] {
    if (std::exchange(paused, true)) {
      ADD_FAILURE() << "expected the queued statement to leave the optimizer";
      return false;
    }
    const auto first = draw();
    EXPECT_TRUE(first.contains("[F10 Debug]"));
    EXPECT_TRUE(first.contains("] Next"));
    EXPECT_TRUE(ui.Handle({.key = Key::kRight, .control = true}, kSize));
    EXPECT_TRUE(draw().contains("Row 2/4"));
    EXPECT_TRUE(ui.Handle({.key = Key::kLeft, .control = true}, kSize));
    EXPECT_EQ(draw(), first);
    EXPECT_TRUE(ui.Handle({.key = Key::kF4}, kSize));
    EXPECT_FALSE(draw().contains("Schema"));
    EXPECT_TRUE(ui.Handle({.key = Key::kF4}, kSize));
    EXPECT_TRUE(ui.Handle({.key = Key::kF6}, kSize));
    EXPECT_TRUE(draw().contains("[F10 Debug]"));  // Still in the pause callback.
    return true;
  }));
  EXPECT_TRUE(paused);
  EXPECT_TRUE(draw().contains("[F6 Explain]"));
  EXPECT_TRUE(draw().contains("Output:"));
  EXPECT_EQ(ui.editor().selected(), sql);
  ASSERT_TRUE(ui.Handle({.key = Key::kLeft, .control = true}, kSize));
  EXPECT_TRUE(draw().contains("Row 2/4"));
  ASSERT_TRUE(ui.Handle({.key = Key::kF9}, kSize));
  EXPECT_TRUE(draw().contains("1 / 1"));
}

TEST_F(PlanViewTest, PausedRegistrationAndRestartWaitForTheSessionAndQuitUnwinds) {
  constexpr Size kSize{.rows = 24, .columns = 100};
  Workspace ui("SELECT COUNT(*) FROM sales");
  ASSERT_TRUE(ui.Register("sales=" + path_.string()).ok());
  ASSERT_TRUE(ui.Handle({.key = Key::kF10}, kSize));
  int turns = 0;
  ASSERT_TRUE(ui.RunPending([&] {
    if (++turns > 1) {
      ADD_FAILURE() << "registration must end the current planning call";
      return false;
    }
    EXPECT_TRUE(ui.Handle({.key = Key::kF3}, kSize));
    EXPECT_TRUE(ui.Handle({.key = Key::kPaste, .text = "more=" + path_.string()}, kSize));
    EXPECT_EQ(ui.BusyMessage(Key::kEnter, kSize), "Opening Parquet tables...");
    EXPECT_TRUE(ui.Handle({.key = Key::kEnter}, kSize));
    EXPECT_TRUE(ui.registering());
    return true;
  }));
  ASSERT_EQ(turns, 1);
  EXPECT_FALSE(ui.registering());
  EXPECT_TRUE(ui.Draw(kSize, false).frame.Render().contains("- more"));
  ASSERT_TRUE(ui.Handle({.key = Key::kF10}, kSize));
  ASSERT_FALSE(ui.RunPending([&] {
    if (++turns == 2) {
      return ui.Handle({.key = Key::kF10}, kSize);
    }
    return ui.Handle({.key = Key::kControl, .text = "q"}, kSize);
  }));
  EXPECT_EQ(turns, 3);
}

TEST_F(PlanViewTest, LiveForwardCachedBackwardAndAllPassesReachPhysicalWithoutRunning) {
  constexpr Size kSize{.rows = 32, .columns = 154};
  Workspace ui("SELECT COUNT(*) FROM sales");
  ASSERT_TRUE(ui.Register("sales=" + path_.string()).ok());
  const auto draw = [&] { return ui.Draw(kSize, false).frame.Render(); };
  const auto key = [&](Key code, std::string text = "") {
    return ui.Handle({.key = code, .text = std::move(text)}, kSize);
  };
  ASSERT_TRUE(key(Key::kF10));
  int turn = 0;
  ASSERT_TRUE(ui.RunPending([&] {
    const auto screen = draw();
    switch (++turn) {
      case 1:
        EXPECT_TRUE(screen.contains("L0 initial"));
        EXPECT_TRUE(screen.contains("1/1"));
        EXPECT_TRUE(screen.contains("Aggregate"));
        EXPECT_FALSE(ui.BusyMessage({.key = Key::kText, .text = "]"}, kSize).empty());
        return key(Key::kText, "]");
      case 2:
        EXPECT_TRUE(screen.contains("L5 metadata_count")) << screen;
        EXPECT_TRUE(screen.contains("RowCount"));
        EXPECT_TRUE(screen.contains("+ "));
        EXPECT_TRUE(screen.contains("- Aggregate"));
        EXPECT_TRUE(ui.Draw(kSize, true).frame.Render().contains("\033[1;32m"));
        return key(Key::kControl, "z");
      case 3:
        EXPECT_TRUE(screen.contains("L0 initial"));
        EXPECT_TRUE(ui.BusyMessage({.key = Key::kControl, .text = "y"}, kSize).empty());
        return key(Key::kControl, "y");
      case 4:
        EXPECT_TRUE(screen.contains("L5 metadata_count"));
        return key(Key::kText, "a");
      case 5:
        return key(Key::kText, "[");
      case 6:
        EXPECT_TRUE(screen.contains("L4 filter_union"));
        return key(Key::kHome);
      case 7:
        EXPECT_TRUE(screen.contains("L0 initial"));
        return key(Key::kEnd);
      default:
        ADD_FAILURE() << "End should run to completion";
        return false;
    }
  }));
  EXPECT_EQ(turn, 7);
  EXPECT_TRUE(draw().contains("P7 validate"));
  EXPECT_TRUE(draw().contains("before_execution"));
  EXPECT_TRUE(key(Key::kText, "["));
  EXPECT_TRUE(draw().contains("P6 operators"));
  EXPECT_TRUE(key(Key::kText, "e"));
  EXPECT_TRUE(ui.Draw({.rows = 10, .columns = 36}, false).frame.Render().contains("Planning"));
  EXPECT_TRUE(key(Key::kText, "e"));
  EXPECT_TRUE(key(Key::kText, "/"));
  EXPECT_TRUE(key(Key::kPaste, "Count"));
  EXPECT_TRUE(key(Key::kEnter));
  EXPECT_TRUE(key(Key::kText, "k"));
  EXPECT_TRUE(draw().contains("metadata_count @ Aggregate"));
  EXPECT_TRUE(key(Key::kEscape));
}

TEST_F(PlanViewTest, DebugWheelPreservesFocusAndEditingEndsThePause) {
  constexpr Size kWide{.rows = 30, .columns = 140};
  constexpr Size kSmall{.rows = 10, .columns = 36};
  Workspace ui("SELECT COUNT(*) FROM sales");
  ASSERT_TRUE(ui.Register("sales=" + path_.string()).ok());
  ASSERT_TRUE(ui.Handle({.key = Key::kF10}, kWide));
  int turns = 0;
  ASSERT_TRUE(ui.RunPending([&] {
    if (++turns > 1) {
      return false;
    }
    const auto draw = [&](Size size) { return ui.Draw(size, false).frame.Render(); };
    const auto mouse = [&](MouseAction action) {
      EXPECT_TRUE(ui.Handle(
          {.key = Key::kMouse, .action = action, .position = {.row = 24, .column = 126}}, kWide));
    };
    EXPECT_TRUE(draw(kWide).contains("Aggregate"));
    mouse(MouseAction::kWheelDown);
    EXPECT_TRUE(draw(kSmall).contains("Aggregate"));
    EXPECT_TRUE(draw(kWide).contains("Aggregate"));
    mouse(MouseAction::kPress);
    mouse(MouseAction::kWheelUp);
    EXPECT_TRUE(draw(kSmall).contains("Attempt"));
    EXPECT_TRUE(ui.Handle({.key = Key::kEscape}, kSmall));
    return ui.Handle({.key = Key::kText, .text = " "}, kSmall);
  }));
  EXPECT_EQ(turns, 1);
  const auto stale = ui.Draw(kWide, false).frame.Render();
  EXPECT_TRUE(stale.contains("Debug* R Restart"));
  EXPECT_TRUE(stale.contains("saved"));
}

TEST_F(PlanViewTest, FailedValidationRemainsSearchableAfterSteppingBackAndForward) {
  constexpr Size kSize{.rows = 30, .columns = 140};
  auto session = engine::Session::Make({.knobs = {"metadata_count=off"}, .knobs_strict = true});
  ASSERT_TRUE(session.ok()) << session.status();
  Workspace ui("SELECT amount FROM sales", std::move(*session), [] { return 0.0; });
  ASSERT_TRUE(ui.Register("sales=" + path_.string()).ok());
  const auto draw = [&] { return ui.Draw(kSize, false).frame.Render(); };
  const auto type = [&](std::string text) {
    EXPECT_TRUE(ui.Handle({.key = Key::kText, .text = std::move(text)}, kSize));
  };
  ASSERT_TRUE(ui.Handle({.key = Key::kF10}, kSize));
  ASSERT_TRUE(ui.RunPending([&] { return ui.Handle({.key = Key::kEnd}, kSize); }));
  EXPECT_TRUE(draw().contains("P7 validate"));
  EXPECT_TRUE(draw().contains("--knobs-strict"));
  type("[");
  EXPECT_FALSE(draw().contains("--knobs-strict"));
  type("]");
  EXPECT_TRUE(draw().contains("--knobs-strict"));
  type("e");
  type("/");
  ASSERT_TRUE(ui.Handle({.key = Key::kPaste, .text = "--knobs-strict"}, kSize));
  ASSERT_TRUE(ui.Handle({.key = Key::kEnter}, kSize));
  EXPECT_TRUE(draw().contains("Match 1/1"));
  type("k");
  ASSERT_TRUE(ui.Handle({.key = Key::kEnd}, kSize));  // No local targets for this scan.
  ASSERT_TRUE(ui.Handle({.key = Key::kLeft}, kSize));
  ASSERT_TRUE(ui.Handle({.key = Key::kEnter}, kSize));
  ASSERT_TRUE(ui.RunPending([] { return false; }));
  EXPECT_TRUE(draw().contains("Settings saved"));
  EXPECT_TRUE(draw().contains("P7 validate"));
  EXPECT_TRUE(draw().contains("Match 1/1"));  // Evidence still describes the old preview.
  ASSERT_TRUE(ui.Handle({.key = Key::kF6}, kSize));
  EXPECT_TRUE(draw().contains("Output:"));
}

TEST_F(PlanViewTest, SettingsSaveUnwindsPlanningAndPreservesTheSelectedStepAndGrid) {
  constexpr Size kSize{.rows = 32, .columns = 154};
  auto session = engine::Session::Make().ValueOrDie();
  const auto* current = session.get();
  Workspace ui("SELECT COUNT(*) FROM sales", std::move(session), [] { return 0.0; });
  ASSERT_TRUE(ui.Register("sales=" + path_.string()).ok());
  const auto draw = [&] { return ui.Draw(kSize, false).frame.Render(); };
  const auto key = [&](Key code, std::string text = "") {
    return ui.Handle({.key = code, .text = std::move(text)}, kSize);
  };
  ASSERT_TRUE(key(Key::kF5));
  ASSERT_TRUE(key(Key::kF10));
  int turns = 0;
  ASSERT_TRUE(ui.RunPending([&] {
    if (++turns == 1) {
      const auto initial = draw();
      EXPECT_TRUE(initial.contains("L0 initial"));
      EXPECT_TRUE(key(Key::kText, "K"));
      EXPECT_TRUE(key(Key::kEnd));
      EXPECT_TRUE(key(Key::kLeft));
      EXPECT_TRUE(key(Key::kRight));
      EXPECT_TRUE(ui.BusyMessage(Key::kF5, kSize).empty());
      EXPECT_TRUE(key(Key::kF5));
      EXPECT_TRUE(key(Key::kEnter));  // No change. Stay paused.
      EXPECT_EQ(draw(), initial);
      return key(Key::kText, "]");
    }
    if (turns != 2) {
      ADD_FAILURE() << "saving must leave the live optimizer";
      return false;
    }
    EXPECT_TRUE(draw().contains("L5 metadata_count"));
    EXPECT_TRUE(key(Key::kText, "k"));
    EXPECT_TRUE(key(Key::kDown));
    EXPECT_TRUE(key(Key::kLeft));  // metadata_count=off
    EXPECT_TRUE(key(Key::kEnter));
    EXPECT_TRUE(current->options().knobs.empty());  // Still in the pause callback.
    return true;
  }));
  ASSERT_EQ(turns, 2);
  EXPECT_EQ(current->options().knobs, std::vector<std::string>{"metadata_count=off"});
  const auto saved = draw();
  EXPECT_TRUE(saved.contains("Debug* R Restart"));
  EXPECT_TRUE(saved.contains("L5 metadata_count"));
  EXPECT_TRUE(saved.contains("RowCount"));
  ASSERT_TRUE(ui.Handle({.key = Key::kRight, .control = true}, kSize));
  EXPECT_TRUE(draw().contains("Results [stale]"));
  EXPECT_TRUE(draw().contains("Row 1/1"));
  ASSERT_TRUE(key(Key::kF6));
  EXPECT_TRUE(draw().contains("Aggregate"));
  EXPECT_FALSE(draw().contains("RowCount table=sales"));

  // The aggregate selector captured at L4 still works after metadata replacement.
  ASSERT_TRUE(ui.Handle({.key = Key::kLeft, .control = true}, kSize));
  ASSERT_TRUE(ui.Handle({.key = Key::kLeft, .control = true}, kSize));
  ASSERT_TRUE(key(Key::kText, "k"));
  ASSERT_TRUE(key(Key::kEnd));
  EXPECT_TRUE(draw().contains("metadata_count @ Aggregate"));
  ASSERT_TRUE(key(Key::kRight));  // local auto overrides global off
  ASSERT_TRUE(key(Key::kEnter));
  ASSERT_TRUE(ui.RunPending([] { return false; }));
  ASSERT_EQ(current->options().knobs.size(), 2U);
  EXPECT_TRUE(current->options().knobs.back().starts_with("metadata_count@Aggregate:v1:"));
  ASSERT_TRUE(key(Key::kF6));
  EXPECT_TRUE(draw().contains("RowCount table=sales"));
}

TEST_F(PlanViewTest, LocalJoinSettingAffectsRunAndAnalyzeAndLeavesPhysicalPlannerOnly) {
  constexpr Size kSize{.rows = 32, .columns = 154};
  auto session = engine::Session::Make().ValueOrDie();
  const auto* current = session.get();
  Workspace ui("SELECT a.amount FROM sales a JOIN sales b ON a.amount=b.amount", std::move(session),
               [] { return 0.0; });
  ASSERT_TRUE(ui.Register("sales=" + path_.string()).ok());
  const auto press = [&](Key key) { return ui.Handle({.key = key}, kSize); };
  ASSERT_TRUE(press(Key::kF10));
  ASSERT_TRUE(ui.RunPending([&] { return press(Key::kEnd); }));
  ASSERT_TRUE(ui.Handle({.key = Key::kText, .text = "k"}, kSize));
  ASSERT_TRUE(press(Key::kEnd));
  EXPECT_TRUE(ui.Draw(kSize, false).frame.Render().contains("probe_row_filter @ Join"));
  ASSERT_TRUE(press(Key::kLeft));
  ASSERT_TRUE(press(Key::kEnter));
  ASSERT_TRUE(ui.RunPending([] { return false; }));
  ASSERT_EQ(current->options().knobs.size(), 1U);
  EXPECT_TRUE(current->options().knobs.front().starts_with("probe_row_filter@Join:v1:"));
  ASSERT_TRUE(press(Key::kF8));
  EXPECT_TRUE(current->knob_report().evaluations.empty());
  for (const auto key : {Key::kF5, Key::kF7}) {
    ASSERT_TRUE(press(key));
    const auto& evaluations = current->knob_report().evaluations;
    ASSERT_EQ(evaluations.size(), 1U);
    EXPECT_TRUE(evaluations.front().local);
    EXPECT_TRUE(evaluations.front().retained);
    EXPECT_NE(evaluations.front().outcome, engine::KnobOutcome::kUnresolved);
    EXPECT_NE(evaluations.front().outcome, engine::KnobOutcome::kAmbiguous);
  }
}

TEST_F(PlanViewTest, KnobEditKeepsSelectedTreeAndRestartsAtFirstDivergence) {
  constexpr Size kSize{.rows = 30, .columns = 144};
  auto session = engine::Session::Make().ValueOrDie();
  const auto* current = session.get();
  Workspace ui("SELECT COUNT(*) FROM sales", std::move(session), [] { return 0.; });
  ASSERT_TRUE(ui.Register("sales=" + path_.string()).ok());
  const auto draw = [&] { return ui.Draw(kSize, false).frame.Render(); };
  const auto key = [&](Key code, std::string text = "") {
    return ui.Handle({.key = code, .text = std::move(text)}, kSize);
  };
  ASSERT_TRUE(key(Key::kF6));
  ASSERT_TRUE(key(Key::kF10));
  int turn = 0;
  ASSERT_TRUE(ui.RunPending([&] {
    if (++turn == 1) {
      return key(Key::kText, "]");
    }
    if (turn != 2) {
      ADD_FAILURE() << "Saving knobs must unwind the live call";
      return false;
    }
    EXPECT_TRUE(draw().contains("L5 metadata_count"));
    EXPECT_TRUE(key(Key::kText, "k"));
    EXPECT_TRUE(draw().contains("Session knobs"));
    EXPECT_TRUE(key(Key::kDown));
    EXPECT_TRUE(key(Key::kLeft));
    return key(Key::kEnter);
  }));
  EXPECT_EQ(current->options().knobs, std::vector<std::string>{"metadata_count=off"});
  EXPECT_TRUE(draw().contains("Debug* R Restart"));
  EXPECT_TRUE(draw().contains("RowCount table=sales"));
  ASSERT_TRUE(key(Key::kText, "r"));
  EXPECT_TRUE(draw().contains("First divergence"));
  ASSERT_TRUE(key(Key::kDown));
  ASSERT_TRUE(key(Key::kEnter));
  turn = 0;
  ASSERT_TRUE(ui.RunPending([&] {
    if (++turn != 1) {
      ADD_FAILURE() << "unexpected extra pause";
      return false;
    }
    const auto screen = draw();
    EXPECT_TRUE(screen.contains("L5 metadata_count")) << screen;
    EXPECT_TRUE(screen.contains("First divergence"));
    EXPECT_TRUE(screen.contains("Aggregate"));
    EXPECT_FALSE(screen.contains("RowCount table=sales"));
    // The disabled rule now leaves the tree unchanged. Keep this explicit stop in the replay.
    EXPECT_TRUE(key(Key::kText, "["));
    EXPECT_TRUE(draw().contains("L0 initial"));
    EXPECT_TRUE(ui.BusyMessage({.key = Key::kText, .text = "]"}, kSize).empty());
    EXPECT_TRUE(key(Key::kText, "]"));
    EXPECT_TRUE(draw().contains("L5 metadata_count"));
    return key(Key::kEnd);
  }));
  EXPECT_EQ(turn, 1);
  ASSERT_TRUE(ui.Handle({.key = Key::kRight, .control = true}, kSize));
  ASSERT_TRUE(ui.Handle({.key = Key::kRight, .control = true}, kSize));
  EXPECT_TRUE(draw().contains("Explain [stale]"));
  ASSERT_TRUE(key(Key::kF6));
  EXPECT_TRUE(draw().contains("Aggregate"));
  EXPECT_FALSE(draw().contains("RowCount table=sales"));
}

TEST_F(PlanViewTest, RestartsAtSavedPassWithoutReplayingLaterSteps) {
  constexpr Size kSize{.rows = 32, .columns = 156};
  Workspace ui("SELECT a.amount FROM sales a JOIN sales b ON a.amount=b.amount");
  ASSERT_TRUE(ui.Register("sales=" + path_.string()).ok());
  const auto draw = [&] { return ui.Draw(kSize, false).frame.Render(); };
  const auto key = [&](Key code, std::string text = "") {
    return ui.Handle({.key = code, .text = std::move(text)}, kSize);
  };
  ASSERT_TRUE(key(Key::kF10));
  ASSERT_TRUE(ui.RunPending([&] { return key(Key::kEnd); }));
  EXPECT_TRUE(draw().contains("HashBuild"));
  ASSERT_TRUE(key(Key::kText, "k"));
  EXPECT_TRUE(draw().contains("probe_row_filter @ Join"));
  ASSERT_TRUE(key(Key::kEscape));
  ASSERT_TRUE(key(Key::kText, "a"));
  ASSERT_TRUE(key(Key::kHome));
  ASSERT_TRUE(key(Key::kText, "]"));
  EXPECT_TRUE(draw().contains("L1 unnest"));
  ASSERT_TRUE(key(Key::kText, "r"));
  ASSERT_TRUE(key(Key::kEnter));
  int turns = 0;
  ASSERT_TRUE(ui.RunPending([&] {
    if (++turns > 1) {
      return false;
    }
    const auto screen = draw();
    EXPECT_TRUE(screen.contains("Selected pass"));
    EXPECT_TRUE(screen.contains("L1 unnest"));
    EXPECT_TRUE(screen.contains("2/2"));
    return key(Key::kEnd);
  }));
  EXPECT_EQ(turns, 1);
  EXPECT_TRUE(draw().contains("P7 validate"));
}

TEST_F(PlanViewTest, RestartDialogKeepsTheOriginalSqlRangeAndCanCancelWhilePaused) {
  constexpr Size kSize{.rows = 10, .columns = 36};
  Workspace ui("SELECT COUNT(*) FROM sales\nunfinished draft");
  ASSERT_TRUE(ui.Register("sales=" + path_.string()).ok());
  const auto draw = [&] { return ui.Draw(kSize, false).frame.Render(); };
  const auto click = [](int row, int column) {
    return Event{.key = Key::kMouse, .position = {.row = row, .column = column}};
  };
  ASSERT_TRUE(ui.Handle({.key = Key::kEnd, .shift = true}, kSize));
  ASSERT_TRUE(ui.Handle({.key = Key::kF10}, kSize));
  int turns = 0;
  ASSERT_TRUE(ui.RunPending([&] {
    if (++turns == 1) {
      return ui.Handle({.key = Key::kText, .text = "]"}, kSize);
    }
    if (turns == 2) {
      EXPECT_TRUE(ui.Handle({.key = Key::kEscape}, kSize));
      EXPECT_TRUE(ui.Handle({.key = Key::kLeft}, kSize));
      EXPECT_TRUE(ui.editor().selected().empty());
      EXPECT_TRUE(ui.Handle({.key = Key::kTab}, kSize));
      const auto paused = draw();
      EXPECT_TRUE(paused.contains("L5 metadata_count"));
      EXPECT_TRUE(paused.contains("R Restart"));
      EXPECT_TRUE(ui.Handle(click(9, 30), kSize));
      EXPECT_TRUE(draw().contains("Restart planning"));
      EXPECT_TRUE(ui.BusyMessage(Key::kF5, kSize).empty());
      EXPECT_TRUE(ui.Handle({.key = Key::kF5}, kSize));
      EXPECT_TRUE(ui.Handle({.key = Key::kEscape}, {.rows = 3, .columns = 8}));
      EXPECT_EQ(draw(), paused);
      EXPECT_TRUE(ui.Handle(click(9, 30), kSize));
      EXPECT_TRUE(draw().contains("Selected pass"));
      EXPECT_TRUE(ui.Handle(click(2, 4), kSize));
      EXPECT_TRUE(draw().contains("Stop at the bound plan"));
      EXPECT_EQ(ui.BusyMessage(click(9, 3), kSize), "Debugging optimizations...");
      return ui.Handle(click(9, 3), kSize);
    }
    EXPECT_TRUE(draw().contains("L0 initial"));
    return turns == 3 && ui.Handle({.key = Key::kEnd}, kSize);
  }));
  EXPECT_EQ(turns, 3);
  EXPECT_TRUE(draw().contains("P6 operators"));
  EXPECT_TRUE(ui.Draw({.rows = 24, .columns = 120}, false).frame.Render().contains("done"));
}

TEST_F(PlanViewTest, RestartComparesTheWholeHistoryAndUsesEditedSql) {
  constexpr Size kSize{.rows = 32, .columns = 156};
  Workspace ui("SELECT COUNT(*) FROM sales");
  ASSERT_TRUE(ui.Register("sales=" + path_.string()).ok());
  const auto draw = [&] { return ui.Draw(kSize, false).frame.Render(); };
  const auto key = [&](Key code, std::string text = "") {
    return ui.Handle({.key = code, .text = std::move(text)}, kSize);
  };
  ASSERT_TRUE(key(Key::kF10));
  ASSERT_TRUE(ui.RunPending([&] { return key(Key::kEnd); }));
  ASSERT_TRUE(key(Key::kHome));
  ASSERT_TRUE(key(Key::kControl, "p"));
  ASSERT_TRUE(key(Key::kPaste, "restart debugger"));
  ASSERT_TRUE(key(Key::kEnter));
  ASSERT_TRUE(key(Key::kDown));
  ASSERT_TRUE(key(Key::kEnter));
  int turns = 0;
  ASSERT_TRUE(ui.RunPending([&] {
    EXPECT_TRUE(draw().contains("No divergence in saved steps"));
    EXPECT_TRUE(draw().contains("P7 validate"));
    return ++turns == 1 && key(Key::kEnd);
  }));
  EXPECT_EQ(turns, 1);
  ASSERT_TRUE(key(Key::kEscape));
  ASSERT_TRUE(key(Key::kControl, "a"));
  ASSERT_TRUE(key(Key::kPaste, "SELECT amount FROM sales"));
  ASSERT_TRUE(key(Key::kTab));
  ASSERT_TRUE(key(Key::kText, "R"));
  ASSERT_TRUE(key(Key::kDown));
  ASSERT_TRUE(key(Key::kEnter));
  ASSERT_TRUE(ui.RunPending([&] {
    EXPECT_TRUE(draw().contains("First divergence"));
    EXPECT_TRUE(draw().contains("L0 initial"));
    EXPECT_FALSE(draw().contains("Aggregate"));
    return ++turns == 2 && key(Key::kEnd);
  }));
  EXPECT_EQ(turns, 2);
}

TEST_F(PlanViewTest, MissingRestartTargetShowsLastPassAndItsFailure) {
  constexpr Size kSize{.rows = 32, .columns = 200};
  const std::string sql = "SELECT a.amount FROM sales a JOIN sales b ON a.amount=b.amount";
  auto session = engine::Session::Make().ValueOrDie();
  auto* current = session.get();
  Workspace ui(sql, std::move(session), [] { return 0.; });
  ASSERT_TRUE(ui.Register("sales=" + path_.string()).ok());
  const auto draw = [&] { return ui.Draw(kSize, false).frame.Render(); };
  ASSERT_TRUE(ui.Handle({.key = Key::kF10}, kSize));
  ASSERT_TRUE(ui.RunPending([&] { return ui.Handle({.key = Key::kEnd}, kSize); }));
  ASSERT_TRUE(draw().contains("P6 operators"));

  // Two different selectors for the same join make the new preview stop at P1.
  const auto document = current->ExplainJson(sql, engine::ExplainMode::kLogical, nullptr, true);
  ASSERT_TRUE(document.ok()) << document.status();
  const auto& root = document->at("plan");
  ASSERT_EQ(root.at("name").text(), "Project");
  ASSERT_EQ(root.at("inputs").array().size(), 1U);
  const auto& join = root.at("inputs").array().front();
  ASSERT_EQ(join.at("name").text(), "Join");
  const auto local = "probe_row_filter@" + join.at("address").text();
  ASSERT_TRUE(
      current
          ->SetKnobs({local + "=auto", local + "~" + root.at("address").text() + "/0=off"}, false)
          .ok());
  ASSERT_TRUE(ui.Handle({.key = Key::kText, .text = "r"}, kSize));
  ASSERT_TRUE(ui.Handle({.key = Key::kEnter}, kSize));
  ASSERT_TRUE(ui.RunPending([] { return false; }));
  EXPECT_TRUE(draw().contains("Planning ended before the requested step"));
  EXPECT_TRUE(draw().contains("P1 bind_settings"));
  EXPECT_TRUE(draw().contains("duplicate settings"));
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
  EXPECT_TRUE(wide.contains(" cpu="));
  EXPECT_TRUE(wide.contains(" rows=4 peak_memory="));
  EXPECT_TRUE(wide.contains(" threads="));
  const auto compact = draw(100);
  EXPECT_TRUE(compact.contains("Analyze  Total:"));
  EXPECT_TRUE(compact.contains("  CPU "));
  EXPECT_TRUE(compact.contains("Rows discarded. F5 runs for results"));
  const auto medium = draw(80);
  EXPECT_TRUE(medium.contains("Analyze  Total:"));
  EXPECT_TRUE(medium.contains("Rows discarded. F5  CPU "));
  EXPECT_TRUE(medium.contains("  4 rows  peak "));
  EXPECT_TRUE(medium.contains(" thread"));
  const auto narrow = draw(45);
  EXPECT_TRUE(narrow.contains("Analyze  Total:"));
  EXPECT_TRUE(narrow.contains("Rows discarded. F5  CPU "));
  EXPECT_TRUE(narrow.contains(" 4r "));
  const auto small = draw(36);
  EXPECT_TRUE(small.contains("Analyze  Total:"));
  EXPECT_TRUE(small.contains("Rows discarded. F5  CPU "));
  EXPECT_TRUE(small.contains(" 4r "));
  EXPECT_TRUE(std::regex_search(small, std::regex(R"(B [0-9]+t)")));
  EXPECT_EQ(wide, draw(160));
  ASSERT_TRUE(ui.Handle({.key = Key::kText, .text = " "}, kWide));
  EXPECT_TRUE(draw(160).contains("Analyze [stale]  Total: time="));
  const auto stale = draw(36);
  EXPECT_TRUE(stale.contains("Analyze* Σ "));
  EXPECT_TRUE(stale.contains("Rows discarded. F5  CPU "));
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
    EXPECT_EQ(saved.steps[i].Compare(replay.steps[i]), StepComparison::kSame)
        << saved.steps[i].event.rule;
  }
}
}  // namespace
}  // namespace antb1::cli::tui
