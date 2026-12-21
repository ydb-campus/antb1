#include "../cell_view.h"

#include <format>
#include <optional>
#include <string>
#include <utility>

#include <gtest/gtest.h>

namespace antb1::cli::tui {
namespace {
constexpr Size kSmall{.rows = 10, .columns = 36};

std::string Draw(CellView& view, Size size = kSmall) {
  Frame frame(size, false);
  view.Draw(frame, size);
  return frame.Render();
}

TEST(CellView, IgnoresScrollingBeforeTheFirstUsableDraw) {
  CellView view("value", "headtail");
  view.Handle(Key::kEnd);
  for (const auto size : {Size{.rows = 4, .columns = 5}, Size{.rows = 3, .columns = 6}}) {
    EXPECT_EQ(Draw(view, size), Frame(size, false).Render());
    view.Handle(Key::kPageDown);
  }
  constexpr Size kMinimum{.rows = 4, .columns = 6};
  EXPECT_TRUE(Draw(view, kMinimum).contains("head"));
  view.Handle(Key::kPageDown);
  EXPECT_TRUE(Draw(view, kMinimum).contains("tail"));
}

TEST(CellView, DistinguishesSqlNullEmptyStringAndLiteralMarker) {
  CellView null("column", std::nullopt);
  EXPECT_TRUE(Draw(null).contains("SQL NULL"));
  EXPECT_TRUE(Draw(null).contains("<NULL>"));
  CellView empty("column", "");
  EXPECT_TRUE(Draw(empty).contains("0 bytes"));
  EXPECT_FALSE(Draw(empty).contains("<NULL>"));
  CellView literal("column", "<NULL>");
  EXPECT_TRUE(Draw(literal).contains("Bytes 1-6 / 6"));
  EXPECT_TRUE(Draw(literal).contains("<NULL>"));
  EXPECT_FALSE(Draw(literal).contains("SQL NULL"));
}

TEST(CellView, WrapsWideCharactersAndEscapesUnsafeBytesAtRowBoundaries) {
  CellView detached("column", "\u0301");
  EXPECT_TRUE(Draw(detached).contains("\\xCC\\x81"));
  CellView attached("column", "e\u0301");
  EXPECT_TRUE(Draw(attached).contains("e\u0301"));
  const std::string first(33, 'a');
  const auto second = "界" + std::string(29, 'b');
  CellView view("row 1\033[5m", first + second + "\n" + '\0' + "\033[5m\xFF");
  const auto output = Draw(view);
  EXPECT_TRUE(output.contains("row 1\\x1B[5m"));
  EXPECT_FALSE(output.contains("\033[5m"));
  EXPECT_TRUE(output.contains(first + "\033[4;2H" + second + "\033[5;2H\\x0A\\x00\\x1B[5m\\xFF"));
  EXPECT_TRUE(output.contains("Esc Back"));
}

TEST(CellView, ScrollsByLineAndPageAndKeepsTheFirstByteInViewOnResize) {
  std::string text;
  for (int i = 0; i < 80; ++i) {
    text += std::format("row{:02}{}", i, std::string(29, '.'));
  }
  CellView view("column", std::move(text));
  // Seven body rows of 34 cells each.
  EXPECT_TRUE(Draw(view).contains("row06"));
  EXPECT_FALSE(Draw(view).contains("row07"));
  view.Handle(Key::kDown);
  EXPECT_FALSE(Draw(view).contains("row00"));
  EXPECT_TRUE(Draw(view).contains("row07"));
  view.Handle(Key::kUp);
  view.Handle(Key::kPageDown);
  EXPECT_TRUE(Draw(view).contains("row07"));
  EXPECT_TRUE(Draw(view).contains("row13"));
  EXPECT_FALSE(Draw(view).contains("row14"));
  view.Handle(Key::kPageUp);
  EXPECT_TRUE(Draw(view).contains("row00"));
  view.Handle(Key::kEnd);
  view.Handle(Key::kDown);
  EXPECT_TRUE(Draw(view).contains("row73"));
  EXPECT_TRUE(Draw(view).contains("row79"));
  EXPECT_TRUE(Draw(view, {.rows = 10, .columns = 70}).contains("row73"));
  view.Handle(Key::kHome);
  EXPECT_TRUE(Draw(view).contains("row00"));
}

TEST(CellView, ReachesTheTailOfALargeCellAndReturnsHome) {
  CellView view("value", "begin" + std::string(200'000, 'x') + "end");
  EXPECT_TRUE(Draw(view).contains("begin"));
  EXPECT_FALSE(Draw(view).contains("end"));
  view.Handle(Key::kEnd);
  EXPECT_TRUE(Draw(view).contains("end"));
  view.Handle(Key::kHome);
  EXPECT_TRUE(Draw(view).contains("begin"));
}
}  // namespace
}  // namespace antb1::cli::tui
