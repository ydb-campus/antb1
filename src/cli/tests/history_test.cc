#include "../history.h"

#include <format>
#include <string>

#include <gtest/gtest.h>

#include "../editor.h"

namespace antb1::cli::tui {
namespace {
constexpr Size kSmall{.rows = 10, .columns = 36};

std::string Draw(History& history, Size size = kSmall) {
  Frame frame(size, false);
  history.Draw(frame, size);
  return frame.Render();
}

TEST(History, EmptyAndCancelledRecallReturnNothing) {
  History history;
  EXPECT_FALSE(history.active());
  history.Open();
  EXPECT_TRUE(Draw(history).contains("No submissions yet"));
  EXPECT_FALSE(history.Handle(Key::kEnter));
  EXPECT_TRUE(history.active());
  EXPECT_FALSE(history.Handle(Key::kEscape));
  EXPECT_FALSE(history.active());
  history.Record("SELECT 1");
  history.Open();
  EXPECT_FALSE(history.Handle(Key::kEscape));
  EXPECT_FALSE(history.Handle(Key::kEnter));
}

TEST(History, EmptySubmissionsDoNotAddBlankEntries) {
  History history;
  history.Record("");
  history.Record(" \t\n");
  history.Open();
  EXPECT_TRUE(Draw(history).contains("No submissions yet"));
  EXPECT_FALSE(history.Handle(Key::kEnter));
  history.Handle(Key::kEscape);
  history.Record("SELECT 1");
  history.Record("");
  history.Record(" \t\n");
  history.Open();
  EXPECT_TRUE(Draw(history).contains("1 / 1"));
  EXPECT_EQ(history.Handle(Key::kEnter), "SELECT 1");
}

TEST(History, KeepsTheLastHundredDistinctSubmissionsInRecencyOrder) {
  History history;
  for (int i = 0; i < 100; ++i) {
    history.Record(std::format("SELECT {}", i));
  }
  history.Record("SELECT 0");
  history.Record("SELECT 100");
  history.Open();
  history.Handle(Key::kEnd);
  history.Handle(Key::kDown);
  EXPECT_EQ(history.Handle(Key::kEnter), "SELECT 2");
  EXPECT_FALSE(history.active());
  history.Open();
  history.Handle(Key::kDown);
  EXPECT_EQ(history.Handle(Key::kEnter), "SELECT 0");
  history.Open();
  history.Handle(Key::kEnd);
  history.Handle(Key::kHome);
  history.Handle(Key::kUp);
  EXPECT_EQ(history.Handle(Key::kEnter), "SELECT 100");
}

TEST(History, SelectionStaysVisibleAcrossPagesAndResizes) {
  History history;
  for (int i = 0; i < 12; ++i) {
    history.Record(std::format("SELECT {}", i));
  }
  history.Open();
  EXPECT_TRUE(Draw(history).contains("1 / 12"));
  history.Handle(Key::kPageDown);
  EXPECT_TRUE(Draw(history).contains("\033[7mSELECT 4\033[0m"));
  history.Handle(Key::kPageDown);
  EXPECT_FALSE(Draw(history).contains("SELECT 11"));
  EXPECT_TRUE(Draw(history, {.rows = 24, .columns = 80}).contains("SELECT 11"));
  EXPECT_TRUE(Draw(history).contains("\033[7mSELECT 0\033[0m"));
  history.Handle(Key::kPageUp);
  history.Handle(Key::kUp);
  EXPECT_EQ(history.Handle(Key::kEnter), "SELECT 8");
}

TEST(History, OneLinePreviewEscapesControlBytesAndPreservesSubmittedText) {
  History history;
  const std::string sql = "SELECT\n'界'\t-- \033[2J" + std::string(100, 'x');
  history.Record(sql);
  history.Open();
  EXPECT_FALSE(history.Handle(Key::kF5));
  EXPECT_TRUE(Draw(history).contains("SELECT '界' -- \\x1B[2J"));
  EXPECT_EQ(history.Handle(Key::kEnter), sql);
}

TEST(Editor, RecallIsOneEditAndUndoRestoresTheOriginalSelection) {
  Editor editor("working draft");
  editor.Handle({.key = Key::kEnd});
  editor.Handle({.key = Key::kLeft, .shift = true});
  const auto before = editor.selection();
  EXPECT_EQ(editor.revision(), 0U);
  editor.Load("SELECT\n1");
  EXPECT_EQ(editor.text(), "SELECT\n1");
  EXPECT_TRUE(editor.selected().empty());
  EXPECT_EQ(editor.revision(), 1U);
  editor.Handle({.key = Key::kControl, .text = "z", .control = true});
  EXPECT_EQ(editor.text(), "working draft");
  EXPECT_EQ(editor.selection().anchor, before.anchor);
  EXPECT_EQ(editor.selection().cursor, before.cursor);
  EXPECT_EQ(editor.revision(), 2U);
  editor.Handle({.key = Key::kControl, .text = "y", .control = true});
  EXPECT_EQ(editor.text(), "SELECT\n1");
  EXPECT_EQ(editor.revision(), 3U);
}

TEST(Editor, IdenticalRecallClearsSelectionWithoutEditingOrLosingUndoAndRedo) {
  Editor editor("SELECT ");
  editor.Handle({.key = Key::kEnd});
  editor.Handle({.key = Key::kText, .text = "1"});
  editor.Handle({.key = Key::kLeft, .shift = true});
  ASSERT_EQ(editor.selected(), "1");
  const auto cursor = editor.selection().cursor;
  editor.Load("SELECT 1");
  EXPECT_TRUE(editor.selected().empty());
  EXPECT_EQ(editor.selection().cursor, cursor);
  EXPECT_EQ(editor.revision(), 1U);
  editor.Handle({.key = Key::kControl, .text = "z", .control = true});
  EXPECT_EQ(editor.text(), "SELECT ");
  editor.Load("SELECT ");
  EXPECT_EQ(editor.revision(), 2U);
  editor.Handle({.key = Key::kControl, .text = "y", .control = true});
  EXPECT_EQ(editor.text(), "SELECT 1");
}
}  // namespace
}  // namespace antb1::cli::tui
