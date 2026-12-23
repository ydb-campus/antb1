#include <string>

#include <gtest/gtest.h>

#include "../workspace.h"

namespace antb1::cli::tui {
namespace {
constexpr Size kWide{.rows = 24, .columns = 96};
constexpr Size kSmall{.rows = 10, .columns = 36};

Event Pointer(int row, int column, MouseAction action = MouseAction::kPress) {
  return {.key = Key::kMouse, .action = action, .position = {.row = row, .column = column}};
}

TEST(Mouse, TabsReadCachedViewsAndClicksFocusPanes) {
  Workspace ui("unfinished");
  const auto draw = [&] { return ui.Draw(kWide, false).frame.Render(); };
  EXPECT_TRUE(draw().contains("> SQL"));
  EXPECT_TRUE(ui.BusyMessage(Pointer(0, 46), kWide).empty());
  ASSERT_TRUE(ui.Handle(Pointer(0, 46), kWide));
  EXPECT_TRUE(draw().contains("F7 Run SQL and show profile"));
  EXPECT_TRUE(draw().contains("> Analyze"));
  ASSERT_TRUE(ui.Handle(Pointer(0, 25), kWide));
  EXPECT_TRUE(draw().contains("F6 Show logical plan"));
  ASSERT_TRUE(ui.Handle(Pointer(0, 37), kWide));
  EXPECT_TRUE(draw().contains("F8 Show physical plan"));
  ASSERT_TRUE(ui.Handle(Pointer(0, 9), kWide));
  EXPECT_TRUE(draw().contains("F5 Run SQL or selection"));
  ASSERT_TRUE(ui.Handle(Pointer(3, 5), kWide));
  EXPECT_TRUE(draw().contains("> Schema"));
  ASSERT_TRUE(ui.Handle(Pointer(2, 30), kWide));
  EXPECT_TRUE(draw().contains("> SQL"));
  ASSERT_TRUE(ui.Handle(Pointer(19, 30), kWide));
  EXPECT_TRUE(draw().contains("> Results"));
  EXPECT_EQ(ui.editor().text(), "unfinished");
}

TEST(Mouse, DebugTabIsPassiveAndNarrowFooterStartsPlanning) {
  Workspace ui("unfinished");
  EXPECT_TRUE(ui.Draw(kWide, false).frame.Render().contains("F10 Debug"));
  EXPECT_TRUE(ui.BusyMessage(Pointer(0, 57), kWide).empty());
  ASSERT_TRUE(ui.Handle(Pointer(0, 57), kWide));
  const auto wide = ui.Draw(kWide, false).frame.Render();
  EXPECT_TRUE(wide.contains("[F10 Debug]"));
  EXPECT_TRUE(wide.contains("F10 Debug optimizations"));
  const auto narrow = ui.Draw(kSmall, false).frame.Render();
  EXPECT_TRUE(narrow.contains("[Debug]"));
  EXPECT_TRUE(ui.BusyMessage(Pointer(0, 27), kSmall).empty());
  EXPECT_EQ(ui.BusyMessage(Pointer(9, 2), kSmall), "Debugging optimizations...");
  ASSERT_TRUE(ui.Handle(Pointer(9, 2), kSmall));
  ASSERT_TRUE(ui.RunPending([] { return false; }));  // A parse error has no optimizer steps.
  EXPECT_FALSE(ui.Draw(kSmall, false).frame.Render().contains("F10 Debug optimizations"));
  EXPECT_EQ(ui.editor().text(), "unfinished");
}

TEST(Mouse, DividersResizeBothAxesWithinBoundsAndReleaseStopsDrag) {
  Workspace ui("sql");
  const auto draw = [&] { return ui.Draw(kWide, false); };
  EXPECT_EQ(draw().cursor.value_or(Position{}).column, 29);
  const auto initial = draw().frame.Render();
  EXPECT_TRUE(initial.contains("────"));
  EXPECT_TRUE(initial.contains("\033[2;24H\033[2m┬"));
  EXPECT_TRUE(initial.contains("\033[3;24H\033[2m│"));
  EXPECT_TRUE(initial.contains("\033[17;24H\033[2m├"));
  ASSERT_TRUE(ui.Handle(Pointer(5, 23), kWide));
  ASSERT_TRUE(ui.Handle(Pointer(5, 30, MouseAction::kDrag), kWide));
  EXPECT_EQ(draw().cursor.value_or(Position{}).column, 36);
  ASSERT_TRUE(ui.Handle(Pointer(5, 95, MouseAction::kDrag), kWide));
  EXPECT_EQ(draw().cursor.value_or(Position{}).column, 65);
  ASSERT_TRUE(ui.Handle(Pointer(5, 95, MouseAction::kRelease), kWide));
  ASSERT_TRUE(ui.Handle(Pointer(5, 0, MouseAction::kDrag), kWide));
  EXPECT_EQ(draw().cursor.value_or(Position{}).column, 65);
  ASSERT_TRUE(ui.Handle(Pointer(16, 80), kWide));
  ASSERT_TRUE(ui.Handle(Pointer(6, 80, MouseAction::kDrag), kWide));
  EXPECT_TRUE(draw().frame.Render().contains("\033[8;62H"));
  EXPECT_TRUE(draw().frame.Render().contains("\033[7;60H\033[2m├"));
  ASSERT_TRUE(ui.Handle(Pointer(0, 80, MouseAction::kDrag), kWide));
  EXPECT_TRUE(draw().frame.Render().contains("\033[5;62H"));
  ASSERT_TRUE(ui.Handle({.key = Key::kResize}, kSmall));
  ASSERT_TRUE(ui.Handle(Pointer(9, 35, MouseAction::kDrag), kSmall));
  EXPECT_TRUE(ui.Draw(kSmall, false).frame.Render().contains("\033[5;2H"));
  EXPECT_FALSE(ui.Draw(kSmall, false).frame.Render().contains("┬"));
  EXPECT_TRUE(draw().frame.Render().contains("\033[5;62H"));
}

TEST(Mouse, FooterUsesRenderedButtonBoundsAndBusyMessages) {
  Workspace ui("SELECT * FROM absent");
  const auto draw = [&] { return ui.Draw(kSmall, false).frame.Render(); };
  EXPECT_TRUE(draw().contains("F5 Run"));
  const auto run = Pointer(9, 20);
  EXPECT_EQ(ui.BusyMessage(run, kSmall), "Running SQL...");
  EXPECT_TRUE(ui.BusyMessage(Pointer(9, 20, MouseAction::kRelease), kSmall).empty());
  ASSERT_TRUE(ui.Handle(Pointer(9, 17), kSmall));  // Between menu and run.
  EXPECT_TRUE(draw().contains("F5 Run SQL or selection"));
  ASSERT_TRUE(ui.Handle(run, kSmall));
  EXPECT_TRUE(draw().contains("bind error"));
  ASSERT_TRUE(ui.Handle(Pointer(9, 2), kSmall));
  EXPECT_TRUE(draw().contains("Shortcuts"));
  ASSERT_TRUE(ui.Handle(Pointer(5, 8, MouseAction::kWheelDown), kSmall));
  EXPECT_FALSE(draw().contains("Run SQL"));
  ASSERT_TRUE(ui.Handle(Pointer(9, 15), kSmall));
  EXPECT_TRUE(draw().contains("bind error"));
  ASSERT_TRUE(ui.Handle(Pointer(9, 12), kSmall));
  EXPECT_TRUE(draw().contains("Command palette"));
  ASSERT_TRUE(ui.Handle(Pointer(9, 35), kSmall));
  EXPECT_EQ(ui.BusyMessage(Key::kEnter, kSmall), "Running SQL...");
  ASSERT_TRUE(ui.Handle(Pointer(4, 8), kSmall));
  EXPECT_TRUE(draw().contains("Command palette"));
  EXPECT_EQ(ui.BusyMessage(Pointer(9, 15), kSmall), "Planning SQL...");
  ASSERT_TRUE(ui.Handle(Pointer(9, 15), kSmall));
  EXPECT_TRUE(draw().contains("bind error"));
  EXPECT_FALSE(ui.Handle(Pointer(9, 31), kSmall));
}

TEST(Mouse, OverlaysAndResizePreventClicksOnUnderlyingCommands) {
  Workspace ui("SELECT * FROM absent");
  const auto draw = [&] { return ui.Draw(kWide, false).frame.Render(); };
  EXPECT_TRUE(draw().contains("F3 Add"));
  ASSERT_TRUE(ui.Handle(Pointer(23, 31), kWide));
  EXPECT_TRUE(draw().contains("Add Parquet table"));
  ASSERT_TRUE(ui.Handle(Pointer(0, 25), kWide));
  EXPECT_TRUE(ui.registering());
  EXPECT_EQ(ui.BusyMessage(Pointer(23, 4), kWide), "Opening Parquet tables...");
  ASSERT_TRUE(ui.Handle(Pointer(23, 14), kWide));
  EXPECT_TRUE(draw().contains("F5 Run SQL or selection"));
  ASSERT_TRUE(ui.Handle({.key = Key::kResize}, kSmall));
  EXPECT_TRUE(ui.BusyMessage(Pointer(23, 49), kWide).empty());
  ASSERT_TRUE(ui.Handle(Pointer(23, 66), kWide));
  ASSERT_TRUE(ui.Handle(Pointer(9, 31), kSmall));
  EXPECT_TRUE(ui.Draw(kSmall, false).frame.Render().contains("F5 Run SQL or selection"));
  ASSERT_TRUE(ui.Handle(Pointer(9, 36), kSmall));
  ASSERT_TRUE(ui.Handle(Pointer(-1, -1), kSmall));
  EXPECT_EQ(ui.editor().text(), "SELECT * FROM absent");
}

TEST(Mouse, BrowserScrollUsesVisibleRowsAndTogglesTables) {
  SchemaBrowser browser;
  browser.Add("t", {{.name = "a", .type = "INT"},
                    {.name = "b", .type = "INT"},
                    {.name = "c", .type = "INT"},
                    {.name = "d", .type = "INT"}});
  browser.Scroll(Key::kDown, 2);
  EXPECT_TRUE(browser.Click(2));
  EXPECT_EQ(browser.Handle(Key::kEnter), "\"c\"");
  browser.Scroll(Key::kUp, 2);
  EXPECT_FALSE(browser.Click(2));
  EXPECT_FALSE(browser.Click(3));
  EXPECT_FALSE(browser.Click(2));
  EXPECT_TRUE(browser.Click(3));
  EXPECT_EQ(browser.Handle(Key::kEnter), "\"a\"");
}

TEST(Mouse, WheelAndRowSelectionStayInsideHistoryUntilRecall) {
  Workspace ui("");
  for (int i = 0; i < 10; ++i) {
    ASSERT_TRUE(ui.Handle({.key = Key::kControl, .text = "a"}, kSmall));
    ASSERT_TRUE(ui.Handle({.key = Key::kPaste, .text = "draft" + std::to_string(i)}, kSmall));
    ASSERT_TRUE(ui.Handle({.key = Key::kF5}, kSmall));
  }
  ASSERT_TRUE(ui.Handle({.key = Key::kF9}, kSmall));
  const auto draw = [&] { return ui.Draw(kSmall, false).frame.Render(); };
  EXPECT_TRUE(draw().contains("draft9"));
  ASSERT_TRUE(ui.Handle(Pointer(6, 8, MouseAction::kWheelDown), kSmall));
  EXPECT_FALSE(draw().contains("draft9"));
  ASSERT_TRUE(ui.Handle(Pointer(4, 8), kSmall));
  EXPECT_TRUE(draw().contains("6 / 10"));
  EXPECT_EQ(ui.editor().text(), "draft9");
  ASSERT_TRUE(ui.Handle(Pointer(9, 6), kSmall));
  EXPECT_EQ(ui.editor().text(), "draft4");
  EXPECT_TRUE(draw().contains("[stale]"));
}

TEST(Mouse, WideFooterPlansAreExplicitAndTabsArePassive) {
  Workspace ui("SELECT * FROM absent");
  constexpr Size kLarge{.rows = 27, .columns = 120};
  EXPECT_TRUE(ui.Draw(kLarge, false).frame.Render().contains("F7 Analyze"));
  EXPECT_EQ(ui.BusyMessage(Pointer(26, 56), kLarge), "Planning SQL...");
  EXPECT_EQ(ui.BusyMessage(Pointer(26, 69), kLarge), "Building physical plan...");
  EXPECT_EQ(ui.BusyMessage(Pointer(26, 81), kLarge), "Running SQL with profiling...");
  EXPECT_TRUE(ui.BusyMessage(Pointer(0, 47), kLarge).empty());
  ASSERT_TRUE(ui.Handle(Pointer(26, 56), kLarge));
  EXPECT_TRUE(ui.Draw(kLarge, false).frame.Render().contains("bind error"));
}
}  // namespace
}  // namespace antb1::cli::tui
