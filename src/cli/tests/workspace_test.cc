#include "../workspace.h"

#include <string>
#include <string_view>

#include <gtest/gtest.h>

namespace antb1::cli::tui {
namespace {
constexpr Size kWide{.rows = 24, .columns = 96};
constexpr Size kSmall{.rows = 10, .columns = 36};

Event Ctrl(std::string_view key) {
  return {.key = Key::kControl, .text = std::string(key), .control = true};
}

Event Mouse(MouseAction action, int row, int column, bool shift = false) {
  return {.key = Key::kMouse,
          .shift = shift,
          .action = action,
          .position = {.row = row, .column = column}};
}

TEST(Editor, UndoRestoresSelectionAndRedoIsInvalidatedByEditing) {
  Editor editor("ab界");
  editor.Handle({.key = Key::kEnd});
  editor.Handle({.key = Key::kLeft, .shift = true});
  EXPECT_EQ(editor.selected(), "界");
  editor.Handle({.key = Key::kPaste, .text = "x\r\ny\rz"});
  EXPECT_EQ(editor.text(), "abx\ny\nz");
  editor.Handle(Ctrl("z"));
  EXPECT_EQ(editor.text(), "ab界");
  EXPECT_EQ(editor.selected(), "界");
  editor.Handle(Ctrl("y"));
  EXPECT_EQ(editor.text(), "abx\ny\nz");
  editor.Handle(Ctrl("z"));
  editor.Handle({.key = Key::kText, .text = "Q"});
  editor.Handle(Ctrl("y"));
  EXPECT_EQ(editor.text(), "abQ");
  editor.Handle(Ctrl("a"));
  editor.Handle({.key = Key::kDelete});
  EXPECT_TRUE(editor.text().empty());
  editor.Handle(Ctrl("z"));
  EXPECT_EQ(editor.selected(), "abQ");
  editor.Handle({.key = Key::kLeft});
  EXPECT_EQ(editor.selection().cursor, 0U);
  editor.Handle({.key = Key::kRight, .shift = true});
  editor.Handle({.key = Key::kRight});
  EXPECT_EQ(editor.selection().cursor, 1U);
  EXPECT_TRUE(editor.selected().empty());
}

TEST(Editor, BoundariesIndentationAndMultibyteDeletion) {
  Editor editor("  界é😄\r\nx");
  editor.Handle({.key = Key::kBackspace});
  editor.Handle({.key = Key::kLeft});
  editor.Handle({.key = Key::kUp});
  EXPECT_EQ(editor.selection().cursor, 0U);
  editor.Handle({.key = Key::kEnd});
  editor.Handle({.key = Key::kBackspace});
  editor.Handle({.key = Key::kBackspace});
  editor.Handle({.key = Key::kLeft});
  editor.Handle({.key = Key::kDelete});
  EXPECT_EQ(editor.text(), "  \nx");
  editor.Handle({.key = Key::kText, .text = "t"});
  editor.Handle({.key = Key::kEnter});
  EXPECT_EQ(editor.text(), "  t\n  \nx");
  editor.Handle(Ctrl("t"));
  EXPECT_EQ(editor.Column(), 4);
  editor.Handle({.key = Key::kHome});
  EXPECT_EQ(editor.Column(), 0);
  editor.Handle({.key = Key::kBackspace});
  EXPECT_EQ(editor.text(), "  t    \nx");
  editor.Handle({.key = Key::kEnd, .control = true});
  editor.Handle({.key = Key::kDelete});
  editor.Handle({.key = Key::kRight});
  editor.Handle({.key = Key::kDown});
  EXPECT_EQ(editor.selection().cursor, editor.text().size());
  editor.Handle({.key = Key::kHome, .shift = true, .control = true});
  EXPECT_EQ(editor.selected(), editor.text());
  editor.Handle({.key = Key::kEscape});
  EXPECT_TRUE(editor.selected().empty());
}

TEST(Editor, VerticalMovementUsesDisplayCellsAndRemembersTheGoal) {
  Editor editor("a界\nx\nabcde");
  editor.Handle({.key = Key::kEnd});
  EXPECT_EQ(editor.Column(), 3);
  editor.Handle({.key = Key::kDown});
  EXPECT_EQ(editor.Column(), 1);
  editor.Handle({.key = Key::kDown, .shift = true});
  EXPECT_EQ(editor.selected(), "\nabc");
  editor.Handle({.key = Key::kUp});
  editor.Handle({.key = Key::kUp});
  EXPECT_EQ(editor.Column(), 3);
  editor.Handle({.key = Key::kLeft});
  editor.Handle({.key = Key::kDown});
  editor.Handle({.key = Key::kDown});
  EXPECT_EQ(editor.Column(), 1);
}

TEST(Editor, VerticalMovementNeverSplitsAnEscapedScalar) {
  // U+0080 is one character displayed as two four-column byte escapes.
  Editor editor("12345\na\u0080b\n123456789");
  editor.Handle({.key = Key::kEnd});
  editor.Handle({.key = Key::kDown});
  EXPECT_EQ(editor.Column(), 1);
  editor.Handle({.key = Key::kText, .text = "x"});
  EXPECT_EQ(editor.text(), "12345\nax\u0080b\n123456789");
  editor.Handle(Ctrl("z"));
  editor.Handle({.key = Key::kBackspace});
  EXPECT_EQ(editor.text(), "12345\n\u0080b\n123456789");
  editor.Handle(Ctrl("z"));
  editor.Handle({.key = Key::kEnd, .control = true});
  editor.Handle({.key = Key::kUp, .shift = true});
  EXPECT_EQ(editor.selected(), "b\n123456789");
}

TEST(Editor, UndoHistoryIsBounded) {
  Editor editor("");
  for (int i = 0; i < 101; ++i) {
    editor.Handle({.key = Key::kText, .text = "x"});
  }
  for (int i = 0; i < 101; ++i) {
    editor.Handle(Ctrl("z"));
  }
  EXPECT_EQ(editor.text(), "x");
}

TEST(Workspace, PaneTitlesKeepTheirColumnsWhenFocusMoves) {
  Workspace workspace("");
  const auto draw = [&] { return workspace.Draw(kWide, false).frame.Render(); };
  const auto sql = draw();
  EXPECT_TRUE(sql.contains("\033[2;26H\033[7m> SQL "));
  EXPECT_TRUE(sql.contains("\033[17;26H\033[1m  Results "));
  ASSERT_TRUE(workspace.Handle({.key = Key::kTab}, kWide));
  const auto results = draw();
  EXPECT_TRUE(results.contains("\033[2;26H\033[1m  SQL "));
  EXPECT_TRUE(results.contains("\033[17;26H\033[7m> Results "));
  EXPECT_TRUE(results.contains("\033[2;2H\033[1m  Schema "));
  ASSERT_TRUE(workspace.Handle({.key = Key::kTab}, kWide));
  EXPECT_TRUE(draw().contains("\033[2;2H\033[7m> Schema "));
}

TEST(Workspace, HelpFocusAndMaximizationKeepTheBuffer) {
  Workspace workspace("select");
  const auto draw = [&] { return workspace.Draw(kWide, true).frame.Render(); };
  const auto key = [&](Key code) { EXPECT_TRUE(workspace.Handle({.key = code}, kWide)); };
  EXPECT_TRUE(draw().contains("> SQL"));
  EXPECT_TRUE(draw().contains("Schema"));
  key(Key::kF1);
  EXPECT_TRUE(draw().contains("Shortcuts"));
  EXPECT_TRUE(workspace.Handle({.key = Key::kText, .text = "x"}, kWide));
  key(Key::kEscape);
  key(Key::kTab);
  EXPECT_TRUE(draw().contains("> Results"));
  EXPECT_FALSE(workspace.Draw(kWide, true).cursor);
  key(Key::kEnter);
  key(Key::kF4);
  EXPECT_FALSE(draw().contains("No tables"));
  key(Key::kTab);
  EXPECT_TRUE(draw().contains("> Schema"));
  EXPECT_FALSE(draw().contains("Results"));
  key(Key::kTab);
  EXPECT_FALSE(draw().contains("Results"));
  key(Key::kF4);
  key(Key::kBackTab);
  key(Key::kBackTab);
  EXPECT_TRUE(draw().contains("> Results"));
  key(Key::kBackTab);
  EXPECT_TRUE(draw().contains("> SQL"));
  key(Key::kBackTab);
  key(Key::kF2);
  EXPECT_FALSE(draw().contains("No tables"));
  EXPECT_TRUE(draw().contains("> SQL"));
  key(Key::kF2);
  key(Key::kBackTab);
  EXPECT_TRUE(workspace.Handle({.key = Key::kResize}, kSmall));
  EXPECT_TRUE(workspace.Draw(kSmall, true).cursor);
  key(Key::kEscape);
  EXPECT_EQ(workspace.editor().text(), "select");
  EXPECT_FALSE(workspace.Handle(Ctrl("q"), kWide));
  EXPECT_FALSE(workspace.Handle({.key = Key::kEndOfInput}, kWide));
}

TEST(Workspace, NarrowLayoutAndScrollKeepTheCaretVisible) {
  Workspace workspace("a\nb\nc\nd\n界" + std::string(29, 'x'));
  EXPECT_TRUE(workspace.Handle({.key = Key::kEnd, .control = true}, kSmall));
  const auto small = workspace.Draw(kSmall, false);
  ASSERT_TRUE(small.cursor.has_value());
  const auto cursor = small.cursor.value_or(Position{});
  EXPECT_EQ(cursor.column, kSmall.columns - 1);
  EXPECT_EQ(cursor.row, 5);
  EXPECT_FALSE(small.frame.Render().contains("Schema"));
  EXPECT_FALSE(small.frame.Render().contains("界"));
  EXPECT_TRUE(workspace.Handle({.key = Key::kTab}, kSmall));
  EXPECT_TRUE(workspace.Handle({.key = Key::kTab}, kSmall));
  EXPECT_TRUE(workspace.Draw(kSmall, true).cursor);
  EXPECT_TRUE(workspace.Handle({.key = Key::kHome, .control = true}, kSmall));
  EXPECT_TRUE(workspace.Draw(kSmall, true).frame.Render().contains("Ln 1  Col 1"));
  constexpr Size kTiny{.rows = 4, .columns = 24};
  EXPECT_TRUE(workspace.Handle({.key = Key::kText, .text = "!"}, kTiny));
  EXPECT_TRUE(workspace.Draw(kTiny, true).frame.Render().contains("Resize"));
  EXPECT_TRUE(workspace.editor().text().starts_with('a'));
  EXPECT_FALSE(workspace.Handle(Ctrl("q"), kTiny));
}

TEST(Workspace, ScrollInsideFirstEscapeKeepsSecondEscapeAndFollowingTextAligned) {
  // 32 columns of SQL in 31 cells scrolls by two to leave room for the caret.
  Workspace workspace("a\u0080b" + std::string(22, 'x'));
  ASSERT_TRUE(workspace.Handle({.key = Key::kEnd}, kSmall));
  const auto screen = workspace.Draw(kSmall, true);
  const auto output = screen.frame.Render();
  EXPECT_FALSE(output.contains("\\xC2"));
  EXPECT_TRUE(output.contains("\033[3;9H\\x80"));
  EXPECT_TRUE(output.contains("\033[3;13H\033[32mb"));
  ASSERT_TRUE(screen.cursor.has_value());
  EXPECT_EQ(screen.cursor.value_or(Position{}).column, kSmall.columns - 1);
}

TEST(Workspace, SqlClickAndShiftClickUseDisplayCellsAfterSidebarAndGutter) {
  Workspace workspace("a界é\nsecond");
  const auto screen = workspace.Draw(kWide, false);
  ASSERT_TRUE(screen.cursor);
  const int left = screen.cursor.value_or(Position{}).column;
  ASSERT_TRUE(workspace.Handle(Mouse(MouseAction::kPress, 2, left + 2), kWide));
  EXPECT_EQ(workspace.editor().selection().cursor, 1U);
  ASSERT_TRUE(workspace.Handle(Mouse(MouseAction::kRelease, 2, left + 2), kWide));
  ASSERT_TRUE(workspace.Handle(Mouse(MouseAction::kPress, 2, left + 3, true), kWide));
  EXPECT_EQ(workspace.editor().selected(), "界");
  ASSERT_TRUE(workspace.Handle(Mouse(MouseAction::kRelease, 2, left + 3), kWide));
  ASSERT_TRUE(workspace.Handle(Mouse(MouseAction::kPress, 5, left), kWide));
  EXPECT_TRUE(workspace.editor().selected().empty());
  EXPECT_EQ(workspace.editor().selection().cursor, workspace.editor().text().size());
}

TEST(Workspace, SqlMouseRespectsHorizontalScrollAndEscapedScalarBoundaries) {
  Workspace workspace("a\u0080b" + std::string(22, 'x'));
  ASSERT_TRUE(workspace.Handle({.key = Key::kEnd}, kSmall));
  ASSERT_TRUE(workspace.Draw(kSmall, false).cursor);
  // Two cells are scrolled off the left. The second byte escape starts at column 8, b at 12.
  ASSERT_TRUE(workspace.Handle(Mouse(MouseAction::kPress, 2, 12), kSmall));
  EXPECT_EQ(workspace.editor().selection().cursor, 3U);
  ASSERT_TRUE(workspace.Handle(Mouse(MouseAction::kDrag, 2, 8), kSmall));
  EXPECT_EQ(workspace.editor().selected(), "\u0080");
  ASSERT_TRUE(workspace.Handle({.key = Key::kText, .text = "!"}, kSmall));
  EXPECT_TRUE(workspace.editor().text().starts_with("a!b"));
}

TEST(Workspace, SqlDragClampsToViewportAndStopsOnRelease) {
  Workspace workspace("top\nabcdef\nghi\nlast\nmore");
  ASSERT_TRUE(workspace.Draw(kSmall, false).cursor);
  ASSERT_TRUE(workspace.Handle(Mouse(MouseAction::kPress, 3, 8), kSmall));
  ASSERT_TRUE(workspace.Handle(Mouse(MouseAction::kDrag, 0, 0), kSmall));
  EXPECT_EQ(workspace.editor().selected(), "top\nabc");
  ASSERT_TRUE(workspace.Handle(Mouse(MouseAction::kDrag, 8, 35), kSmall));
  EXPECT_EQ(workspace.editor().selected(), "def\nghi\nlast");
  ASSERT_TRUE(workspace.Handle(Mouse(MouseAction::kRelease, 8, 35), kSmall));
  ASSERT_TRUE(workspace.Handle(Mouse(MouseAction::kDrag, 2, 5), kSmall));
  EXPECT_EQ(workspace.editor().selected(), "def\nghi\nlast");
  EXPECT_EQ(workspace.editor().revision(), 0U);
}

TEST(Workspace, SqlWheelLeavesSelectionAndKeyboardRestoresCaret) {
  Workspace workspace("zero\none\ntwo\nthree\nfour\nfive\nsix\nseven");
  ASSERT_TRUE(workspace.Handle({.key = Key::kRight, .shift = true}, kSmall));
  ASSERT_TRUE(workspace.Draw(kSmall, false).cursor);
  const auto wheel = [&](MouseAction action) {
    EXPECT_TRUE(workspace.Handle(Mouse(action, 2, 6), kSmall));
    const auto screen = workspace.Draw(kSmall, false);
    EXPECT_FALSE(screen.cursor);
    EXPECT_EQ(workspace.editor().selected(), "z");
    return screen.frame.Render();
  };
  const auto first = wheel(MouseAction::kWheelDown);
  EXPECT_TRUE(first.contains("three"));
  EXPECT_TRUE(first.contains("six"));
  EXPECT_FALSE(first.contains("seven"));
  ASSERT_TRUE(workspace.Handle({.key = Key::kUnknown}, kSmall));
  EXPECT_EQ(workspace.Draw(kSmall, false).frame.Render(), first);
  EXPECT_TRUE(wheel(MouseAction::kWheelDown).contains("seven"));
  EXPECT_TRUE(wheel(MouseAction::kWheelUp).contains("one"));
  ASSERT_TRUE(workspace.Handle({.key = Key::kRight}, kSmall));
  const auto screen = workspace.Draw(kSmall, false);
  ASSERT_TRUE(screen.cursor);
  EXPECT_EQ(screen.cursor.value_or(Position{}).row, 2);
  EXPECT_EQ(workspace.editor().selection().cursor, 1U);
  ASSERT_TRUE(workspace.Handle(Mouse(MouseAction::kWheelDown, 2, 6), kSmall));
  EXPECT_FALSE(workspace.Draw(kSmall, false).cursor);
  EXPECT_TRUE(workspace.Draw(kWide, false).cursor);
  ASSERT_TRUE(workspace.Draw(kSmall, false).cursor);
  ASSERT_TRUE(workspace.Handle(Mouse(MouseAction::kWheelDown, 2, 6), kSmall));
  EXPECT_FALSE(workspace.Draw(kSmall, false).cursor);
  ASSERT_TRUE(workspace.Handle(Mouse(MouseAction::kPress, 3, 7), kSmall));
  EXPECT_EQ(workspace.editor().selection().cursor, workspace.editor().text().find("four") + 2);
}

TEST(Workspace, F2RevealsSchemaFromMaximizedSqlAndResults) {
  Workspace workspace("");
  const auto key = [&](Key code) { EXPECT_TRUE(workspace.Handle({.key = code}, kWide)); };
  const auto draw = [&] { return workspace.Draw(kWide, false).frame.Render(); };
  for (const auto* heading : {"> SQL", "> Results"}) {
    key(Key::kF4);
    EXPECT_FALSE(draw().contains("No tables"));
    key(Key::kF2);
    EXPECT_TRUE(draw().contains("No tables"));
    EXPECT_TRUE(draw().contains(heading));
    key(Key::kTab);
  }
}

TEST(Workspace, SchemaScrollsAndQuotesIdentifiers) {
  SchemaBrowser browser;
  EXPECT_FALSE(browser.Handle(Key::kEnter));
  browser.Add("order \"lines\"",
              {{.name = "a.b", .type = "DECIMAL(9,2)"}, {.name = "select", .type = "DATE"}});
  browser.Add("other", {});
  constexpr Size kArea{.rows = 2, .columns = 20};
  const auto draw = [&] {
    Frame frame(kSmall, false);
    browser.Draw(frame, kArea, true);
    return frame.Render();
  };
  EXPECT_TRUE(draw().contains("other"));
  browser.Handle(Key::kUp);
  EXPECT_EQ(browser.Handle(Key::kEnter), "\"select\"");
  browser.Handle(Key::kLeft);
  EXPECT_EQ(browser.Handle(Key::kEnter), "\"order \"\"lines\"\"\"");
  EXPECT_TRUE(draw().contains("a.b"));
  EXPECT_TRUE(draw().contains("DECIMAL(9,2)"));
  browser.Handle(Key::kLeft);
  EXPECT_FALSE(draw().contains("a.b"));
  browser.Handle(Key::kRight);
  browser.Handle(Key::kDown);
  EXPECT_EQ(browser.Handle(Key::kEnter), "\"a.b\"");
  browser.Handle(Key::kEnd);
  EXPECT_EQ(browser.Handle(Key::kEnter), "\"other\"");
}

TEST(Workspace, SchemaTotalsStayOnTheTableRowAndColumnsIndentTwoCells) {
  SchemaBrowser browser;
  browser.Add("events", {{.name = "day", .type = "DATE"}}, 1'234'567, 42'000'000);
  const auto draw = [&](int width) {
    Frame frame(kSmall, false);
    browser.Draw(frame, {.rows = 2, .columns = width}, false);
    return frame.Render();
  };
  Frame expected(kSmall, false);
  expected.Put({.row = 2, .column = 9}, "1.2M rows 42MB", Style::kMuted);
  expected.Put({.row = 2, .column = 0}, "- events", Style::kAccent);
  expected.Put({.row = 3, .column = 4}, "day");
  expected.Put({.row = 3, .column = 19}, "DATE", Style::kMuted);
  EXPECT_EQ(draw(23), expected.Render());
  EXPECT_TRUE(draw(15).contains("1.2M 42MB"));
  EXPECT_EQ(browser.Handle(Key::kEnter), "\"events\"");
  EXPECT_TRUE(browser.Click(3));
  EXPECT_EQ(browser.Handle(Key::kEnter), "\"day\"");
  EXPECT_FALSE(browser.Click(2));
  EXPECT_TRUE(draw(23).contains("+ events"));
  EXPECT_TRUE(draw(23).contains("1.2M rows 42MB"));
  EXPECT_FALSE(draw(23).contains("day"));
  browser.Add("events_week", {}, 1'234'567, 42'000'000);
  EXPECT_TRUE(draw(23).contains("- events_week"));
  EXPECT_TRUE(draw(23).contains("1.2M 42MB"));
}

TEST(Workspace, SchemaTotalsHandleEmptyTablesSingularRowsAndRoundedUnits) {
  SchemaBrowser browser;
  browser.Add("empty", {}, 0, 360);
  browser.Add("one", {}, 1, 1'500);
  browser.Add("large", {}, 999'999, 2'000'000'000);
  Frame frame(kSmall);
  browser.Draw(frame, {.rows = 3, .columns = 25}, true);
  const auto output = frame.Render();
  EXPECT_TRUE(output.contains("0 rows 360B"));
  EXPECT_TRUE(output.contains("1 row 1.5kB"));
  EXPECT_TRUE(output.contains("1M rows 2GB"));
}

TEST(Workspace, NarrowRegistrationKeepsFailedInputAndCanBeCancelled) {
  Workspace workspace("unfinished");
  const auto key = [&](Key code) { EXPECT_TRUE(workspace.Handle({.key = code}, kSmall)); };
  const auto draw = [&] { return workspace.Draw(kSmall, false).frame.Render(); };
  key(Key::kF2);
  key(Key::kResize);
  EXPECT_TRUE(draw().contains("> Schema"));
  key(Key::kF2);
  EXPECT_TRUE(draw().contains("> SQL"));
  key(Key::kF3);
  EXPECT_TRUE(workspace.Handle({.key = Key::kPaste, .text = "a=b\nc=d"}, kSmall));
  EXPECT_TRUE(draw().contains("one line"));
  EXPECT_TRUE(
      workspace.Handle({.key = Key::kPaste, .text = std::string(80, 'a') + "suffix"}, kSmall));
  key(Key::kEnter);
  EXPECT_TRUE(draw().contains("expects NAME"));
  EXPECT_TRUE(draw().contains("suffix"));
  EXPECT_TRUE(workspace.Handle(Ctrl("a"), kSmall));
  EXPECT_TRUE(draw().contains("suffix"));
  key(Key::kEscape);
  EXPECT_FALSE(workspace.registering());
  EXPECT_EQ(workspace.editor().text(), "unfinished");
  key(Key::kF3);
  EXPECT_FALSE(draw().contains("suffix"));
  EXPECT_FALSE(workspace.Handle(Ctrl("q"), kSmall));
}

TEST(Workspace, SelectedErrorUsesBufferByteOffsetsAndDisplayCellCarets) {
  Workspace workspace("draft\n界 SELECT * FROM absent\nunfinished");
  const auto key = [&](Key code) { EXPECT_TRUE(workspace.Handle({.key = code}, kWide)); };
  const auto draw = [&] { return workspace.Draw(kWide, false).frame.Render(); };
  key(Key::kDown);
  key(Key::kRight);
  key(Key::kRight);
  ASSERT_TRUE(workspace.Handle({.key = Key::kEnd, .shift = true}, kWide));
  ASSERT_EQ(workspace.editor().selected(), "SELECT * FROM absent");
  key(Key::kF5);
  const auto output = draw();
  EXPECT_TRUE(output.contains("bind error at line 2, column 19")) << output;
  EXPECT_TRUE(output.contains("Selection  SELECT * FROM absent"));
  EXPECT_TRUE(output.contains(std::string(17, ' ') + "^^^^^^"));
  EXPECT_TRUE(output.contains("\033[4m!\033[0m"));
  key(Key::kEscape);
  EXPECT_FALSE(draw().contains("[stale]"));
  key(Key::kBackspace);
  EXPECT_TRUE(draw().contains("[stale]"));
  EXPECT_FALSE(draw().contains("\033[4m!\033[0m"));
  key(Key::kF9);
  EXPECT_TRUE(draw().contains("SQL history"));
  key(Key::kEnter);
  EXPECT_EQ(workspace.editor().text(), "SELECT * FROM absent");
  EXPECT_TRUE(draw().contains("[stale]"));
  key(Key::kF5);
  EXPECT_TRUE(draw().contains("bind error at line 1, column 15"));
  EXPECT_FALSE(draw().contains("[stale]"));
}

TEST(Workspace, ScrolledDiagnosticKeepsCaretAlignedAcrossPartialWideCharacter) {
  Workspace workspace("abc界SELECT * FROM absent -- a long comment");
  const auto key = [&](Key code) { EXPECT_TRUE(workspace.Handle({.key = code}, kSmall)); };
  for (int i = 0; i < 4; ++i) {
    key(Key::kRight);
  }
  ASSERT_TRUE(workspace.Handle({.key = Key::kEnd, .shift = true}, kSmall));
  key(Key::kF5);
  key(Key::kTab);
  const auto draw = [&] { return workspace.Draw(kSmall, false).frame.Render(); };
  EXPECT_TRUE(draw().contains("bind error"));
  key(Key::kRight);
  // Four cells scrolled off the left, leaving one cell of 界 before the query.
  const auto output = draw();
  EXPECT_TRUE(output.contains("\033[8;3H\033[4mSELECT * FROM absent")) << output;
  EXPECT_TRUE(output.contains("\033[9;2H\033[4m" + std::string(15, ' ') + "^^^^^^"));
}

TEST(Workspace, ResultsIgnoreEmptyViewportsAndResumeDrawing) {
  Results results;
  Frame frame(kSmall, false);
  const auto blank = frame.Render();
  results.Draw(frame, {}, {.rows = 0, .columns = 36});
  EXPECT_EQ(frame.Render(), blank);
  results.Fail(arrow::Status::Invalid("bad input"), "", 0, nullptr);
  results.Draw(frame, {}, {.rows = 1, .columns = 0});
  results.Draw(frame, {}, {.rows = -1, .columns = 36});
  EXPECT_EQ(frame.Render(), blank);
  results.Draw(frame, {}, kSmall);
  EXPECT_TRUE(frame.Render().contains("bad input"));
}

TEST(Workspace, EmptyTabsShowTheirActionsAndSwitchWithoutSubmitting) {
  Workspace workspace("unfinished");
  const auto press = [&](Key key, bool control = false) {
    EXPECT_TRUE(workspace.Handle({.key = key, .control = control}, kSmall));
    return workspace.Draw(kSmall, false).frame.Render();
  };
  press(Key::kF4);
  EXPECT_TRUE(press(Key::kLeft, true).contains("F10 Debug optimizations"));
  EXPECT_TRUE(press(Key::kLeft, true).contains("F7 Run SQL and show profile"));
  EXPECT_TRUE(press(Key::kLeft, true).contains("F8 Show physical plan"));
  EXPECT_TRUE(press(Key::kLeft, true).contains("F6 Show logical plan"));
  EXPECT_TRUE(press(Key::kLeft, true).contains("F5 Run SQL or selection"));
  EXPECT_EQ(workspace.editor().selection().cursor, 0U);
  EXPECT_TRUE(press(Key::kF9).contains("No submissions yet"));
}

TEST(Workspace, PlanErrorsAndSearchRespectSelectionAndModalInput) {
  Workspace ui("draft\nSELECT * FROM absent");
  const auto key = [&](Key code) { EXPECT_TRUE(ui.Handle({.key = code}, kWide)); };
  const auto draw = [&] { return ui.Draw(kWide, false).frame.Render(); };
  key(Key::kDown);
  ASSERT_TRUE(ui.Handle({.key = Key::kEnd, .shift = true}, kWide));
  for (const auto action : {Key::kF6, Key::kF7, Key::kF8}) {
    EXPECT_FALSE(ui.BusyMessage(action, kWide).empty());
    key(action);
    EXPECT_TRUE(draw().contains("bind error at line 2, column 15"));
    EXPECT_TRUE(draw().contains("Selection"));
    EXPECT_FALSE(draw().contains("Selection  SELECT"));
  }
  key(Key::kTab);
  const auto physical = draw();
  EXPECT_TRUE(physical.contains("> Physical"));
  EXPECT_TRUE(ui.Handle({.key = Key::kText, .text = "/"}, kWide));
  for (const auto action : {Key::kF5, Key::kF6, Key::kF7, Key::kF8}) {
    EXPECT_TRUE(ui.BusyMessage(action, kWide).empty());
    key(action);
  }
  EXPECT_TRUE(ui.Handle({.key = Key::kRight, .control = true}, kWide));
  const auto prompt = ui.Draw(kWide, false);
  EXPECT_TRUE(prompt.frame.Render().contains("Find /"));
  ASSERT_TRUE(prompt.cursor.has_value());
  EXPECT_EQ(prompt.cursor.value_or(Position{}).row, kWide.rows - 1);
  key(Key::kEscape);
  EXPECT_EQ(draw(), physical);
  EXPECT_EQ(ui.editor().selected(), "SELECT * FROM absent");
  EXPECT_TRUE(ui.Handle({.key = Key::kRight, .control = true}, kWide));
  EXPECT_TRUE(draw().contains("> Analyze"));
  EXPECT_TRUE(ui.Handle({.key = Key::kRight, .control = true}, kWide));
  EXPECT_TRUE(draw().contains("> Debug"));
  EXPECT_TRUE(ui.Handle({.key = Key::kRight, .control = true}, kWide));
  EXPECT_FALSE(draw().contains("\033[4m!\033[0m"));
}

TEST(Workspace, SessionSettingsAreAvailableBeforePlanningAndAfterAnError) {
  Workspace ui("unfinished");
  const auto draw = [&] { return ui.Draw(kSmall, false).frame.Render(); };
  const auto press = [&](Key key) { return ui.Handle({.key = key}, kSmall); };
  ASSERT_TRUE(ui.Handle({.key = Key::kLeft, .control = true}, kSmall));
  ASSERT_TRUE(press(Key::kTab));
  EXPECT_TRUE(draw().contains("K Knobs"));
  ASSERT_TRUE(ui.Handle(Mouse(MouseAction::kPress, 9, 13), kSmall));
  EXPECT_TRUE(draw().contains("Session knobs"));
  ASSERT_TRUE(ui.Handle(Mouse(MouseAction::kPress, 2, 31), kSmall));
  EXPECT_TRUE(draw().contains("auto"));
  ASSERT_TRUE(ui.Handle(Mouse(MouseAction::kPress, 9, 2), kSmall));
  ASSERT_TRUE(ui.RunPending([] { return false; }));
  EXPECT_TRUE(draw().contains("F10 Debug optimizations"));
  ASSERT_TRUE(press(Key::kF9));
  EXPECT_TRUE(draw().contains("No submissions yet"));
  ASSERT_TRUE(press(Key::kEscape));
  ASSERT_TRUE(press(Key::kF10));
  ASSERT_TRUE(ui.RunPending([] { return false; }));
  const auto diagnostic = draw();
  EXPECT_TRUE(diagnostic.contains("error"));
  EXPECT_TRUE(diagnostic.contains("K Knobs"));
  ASSERT_TRUE(ui.Handle(Ctrl("p"), kSmall));
  ASSERT_TRUE(ui.Handle({.key = Key::kPaste, .text = "restart"}, kSmall));
  EXPECT_TRUE(draw().contains("No matching commands"));
  ASSERT_TRUE(press(Key::kEscape));
  ASSERT_TRUE(ui.Handle(Ctrl("p"), kSmall));
  ASSERT_TRUE(ui.Handle({.key = Key::kPaste, .text = "edit knobs"}, kSmall));
  ASSERT_TRUE(press(Key::kEnter));
  EXPECT_TRUE(draw().contains("Session knobs"));
  EXPECT_TRUE(draw().contains("auto"));
  ASSERT_TRUE(press(Key::kRight));
  ASSERT_TRUE(press(Key::kEscape));
  EXPECT_EQ(draw(), diagnostic);
}

TEST(Workspace, DebugKeepsSelectedSqlDiagnosticsSearchableUntilAnEdit) {
  Workspace ui("draft\nSELECT * FROM absent");
  const auto draw = [&] { return ui.Draw(kWide, false).frame.Render(); };
  ASSERT_TRUE(ui.Handle({.key = Key::kDown}, kWide));
  ASSERT_TRUE(ui.Handle({.key = Key::kEnd, .shift = true}, kWide));
  ASSERT_TRUE(ui.Handle({.key = Key::kF10}, kWide));
  ASSERT_TRUE(ui.RunPending([] { return false; }));
  EXPECT_TRUE(draw().contains("bind error at line 2, column 15"));
  EXPECT_TRUE(draw().contains("Debug  Selection"));
  EXPECT_TRUE(draw().contains("\033[4m!\033[0m"));
  ASSERT_TRUE(ui.Handle({.key = Key::kText, .text = "/"}, kWide));
  EXPECT_TRUE(draw().contains("Find /"));
  ASSERT_TRUE(ui.Handle({.key = Key::kEscape}, kWide));
  ASSERT_TRUE(ui.Handle({.key = Key::kEscape}, kWide));
  ASSERT_TRUE(ui.Handle({.key = Key::kText, .text = "x"}, kWide));
  EXPECT_TRUE(draw().contains("Debug [stale]"));
  EXPECT_FALSE(draw().contains("\033[4m!\033[0m"));
}

TEST(Workspace, PaletteFiltersNamesAndShortcutsAndDispatchesTheSelectedAction) {
  Workspace ui("SELECT * FROM absent");
  const auto key = [&](Key code) { EXPECT_TRUE(ui.Handle({.key = code}, kWide)); };
  const auto draw = [&] { return ui.Draw(kWide, false).frame.Render(); };
  const auto filter = [&](const std::string& value) {
    EXPECT_TRUE(ui.Handle({.key = Key::kPaste, .text = value}, kWide));
  };
  ASSERT_TRUE(ui.Handle(Ctrl("p"), kWide));
  EXPECT_TRUE(ui.Draw(kWide, false).cursor);
  EXPECT_TRUE(draw().contains("Command palette"));
  EXPECT_EQ(ui.BusyMessage(Key::kEnter, kWide), "Running SQL...");
  key(Key::kDown);
  EXPECT_EQ(ui.BusyMessage(Key::kEnter, kWide), "Planning SQL...");
  key(Key::kUp);
  filter("inspect cell");
  EXPECT_TRUE(draw().contains("No matching commands"));
  EXPECT_TRUE(ui.BusyMessage(Key::kEnter, kWide).empty());
  key(Key::kEnter);
  ASSERT_TRUE(ui.Handle(Ctrl("a"), kWide));
  filter("LoGiCaL\r\n");
  EXPECT_TRUE(draw().contains("Explain logical plan"));
  EXPECT_TRUE(ui.BusyMessage(Key::kF5, kWide).empty());
  key(Key::kF5);
  EXPECT_EQ(ui.BusyMessage(Key::kEnter, kWide), "Planning SQL...");
  key(Key::kEnter);
  EXPECT_TRUE(draw().contains("bind error"));
  ASSERT_TRUE(ui.Handle(Ctrl("p"), kWide));
  filter("search");
  key(Key::kEnter);
  EXPECT_TRUE(draw().contains("Find /"));
  key(Key::kEscape);
  ASSERT_TRUE(ui.Handle(Ctrl("p"), kWide));
  filter("ctrl+right");
  EXPECT_TRUE(ui.BusyMessage(Key::kEnter, kWide).empty());
  key(Key::kEnter);
  EXPECT_TRUE(draw().contains("F8 Show physical plan"));
  ASSERT_TRUE(ui.Handle(Ctrl("p"), kWide));
  filter("F1");
  EXPECT_TRUE(ui.BusyMessage(Key::kEnter, kWide).empty());
  key(Key::kEnter);
  EXPECT_TRUE(draw().contains("Shortcuts"));
  key(Key::kEscape);
  ASSERT_TRUE(ui.Handle(Ctrl("p"), kWide));
  filter("F10");
  EXPECT_EQ(ui.BusyMessage(Key::kEnter, kWide), "Debugging optimizations...");
  EXPECT_EQ(ui.editor().text(), "SELECT * FROM absent");
}

TEST(Workspace, HelpScrollsWithoutExecutingAndPaletteCanBeDismissedOrQuit) {
  Workspace ui("draft");
  const auto key = [&](Key code) { EXPECT_TRUE(ui.Handle({.key = code}, kSmall)); };
  const auto draw = [&] { return ui.Draw(kSmall, false).frame.Render(); };
  key(Key::kF1);
  EXPECT_TRUE(draw().contains("Run SQL"));
  EXPECT_FALSE(ui.Draw(kSmall, false).cursor);
  key(Key::kPageDown);
  EXPECT_TRUE(draw().contains("Maximize or restore"));
  key(Key::kPageUp);
  EXPECT_TRUE(draw().contains("Run SQL"));
  key(Key::kEnd);
  EXPECT_TRUE(draw().contains("Interrupt and exit"));
  key(Key::kEnter);
  EXPECT_TRUE(draw().contains("Shortcuts"));
  ASSERT_TRUE(ui.Handle(Ctrl("p"), kSmall));
  key(Key::kEnd);
  EXPECT_TRUE(draw().contains("Quit workspace"));
  key(Key::kHome);
  EXPECT_TRUE(draw().contains("Run SQL"));
  key(Key::kEscape);
  EXPECT_TRUE(draw().contains("F5 Run SQL or selection"));
  ASSERT_TRUE(ui.Handle(Ctrl("p"), kSmall));
  key(Key::kEnd);
  EXPECT_FALSE(ui.Handle({.key = Key::kEnter}, kSmall));
}

TEST(Workspace, BusyMessageRespectsModalsAndMinimumSize) {
  Workspace workspace("SELECT * FROM absent");
  constexpr Size kTiny{.rows = 8, .columns = 36};
  EXPECT_TRUE(workspace.BusyMessage(Key::kF5, kTiny).empty());
  EXPECT_TRUE(workspace.BusyMessage(Key::kF10, kTiny).empty());
  EXPECT_FALSE(workspace.BusyMessage(Key::kF5, kSmall).empty());
  for (auto dialog : {Key::kF1, Key::kF3, Key::kF9}) {
    ASSERT_TRUE(workspace.Handle({.key = dialog}, kSmall));
    EXPECT_TRUE(workspace.BusyMessage(Key::kF5, kSmall).empty());
    EXPECT_TRUE(workspace.BusyMessage(Key::kF10, kSmall).empty());
    EXPECT_TRUE(workspace.Handle({.key = Key::kF10}, kSmall));
    EXPECT_TRUE(workspace.Handle({.key = Key::kF5}, kSmall));
    EXPECT_TRUE(workspace.Handle({.key = Key::kEscape}, kSmall));
  }
  EXPECT_TRUE(workspace.Draw(kSmall, false).frame.Render().contains("F5 Run SQL or selection"));
  EXPECT_TRUE(workspace.Handle({.key = Key::kF4}, kSmall));
  EXPECT_TRUE(workspace.Handle({.key = Key::kF5}, kSmall));
  EXPECT_TRUE(workspace.Draw(kSmall, false).frame.Render().contains("bind error"));
}

TEST(Workspace, OnlyNonemptyNoColorDisablesColor) {
  EXPECT_FALSE(DisablesColor("TERM=xterm"));
  EXPECT_FALSE(DisablesColor("NO_COLOR="));
  EXPECT_TRUE(DisablesColor("NO_COLOR=0"));
  EXPECT_TRUE(DisablesColor("NO_COLOR=1"));
}

TEST(Workspace, ColorIncompleteSqlAndEscapeControlBytes) {
  Workspace workspace(
      "sElEcT \"a\", 'it''s', 1.2 -- note\n/* a /* b */\nc */ FROM long_identifier\n'open\033[2J");
  auto screen = workspace.Draw(kWide, true);
  const auto output = screen.frame.Render();
  EXPECT_TRUE(output.contains("\033[36msElEcT"));
  EXPECT_TRUE(output.contains("\033[32m\"a\""));
  EXPECT_TRUE(output.contains("\033[33m'it''s'"));
  EXPECT_TRUE(output.contains("\033[33m1.2"));
  EXPECT_TRUE(output.contains("\033[2m-- note"));
  EXPECT_TRUE(output.contains("\033[2mc */"));
  EXPECT_TRUE(output.contains("\033[32mlong_identifier"));
  EXPECT_TRUE(output.contains("\\x1B[2J"));
  const auto mono = workspace.Draw(kWide, false).frame.Render();
  EXPECT_FALSE(mono.contains("\033[36m"));
  EXPECT_FALSE(mono.contains("\033[32m"));
  EXPECT_TRUE(mono.contains("\033[4m'it''s'"));
  EXPECT_TRUE(workspace.Handle({.key = Key::kRight, .shift = true}, kWide));
  EXPECT_TRUE(workspace.Draw(kWide, true).frame.Render().contains("\033[7ms\033[0m"));
  EXPECT_TRUE(workspace.Handle(Ctrl("a"), kWide));
  EXPECT_TRUE(workspace.Draw(kWide, false).frame.Render().contains("\033[7msElEcT"));
}

}  // namespace
}  // namespace antb1::cli::tui
