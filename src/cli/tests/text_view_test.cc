#include "../text_view.h"

#include <string>
#include <string_view>
#include <type_traits>

#include <gtest/gtest.h>

namespace antb1::cli::tui {
namespace {
static_assert(std::is_nothrow_move_constructible_v<TextView>);
static_assert(std::is_nothrow_move_assignable_v<TextView>);
constexpr Size kArea{.rows = 3, .columns = 20};

std::string Draw(TextView& view, Size area = kArea, bool color = false) {
  Frame frame(area, color);
  view.Draw(frame, {}, area);
  return frame.Render();
}

std::string Painted(Position at, std::string_view text, Style style = Style::kFocus,
                    bool color = false) {
  Frame frame(kArea, color);
  const auto prefix = frame.Render().size();
  frame.Put(at, text, style);
  return frame.Render().substr(prefix);
}

void Search(TextView& view, std::string_view query) {
  view.Handle({.key = Key::kText, .text = "/"});
  ASSERT_TRUE(view.searching());
  view.Handle({.key = Key::kPaste, .text = std::string(query)});
  view.Handle({.key = Key::kEnter});
  EXPECT_FALSE(view.searching());
}

TEST(TextView, ScrollsTextByLinesPagesAndColumnsAndClampsAfterResize) {
  TextView view;
  EXPECT_TRUE(view.empty());
  view.Handle({.key = Key::kText, .text = "/"});
  EXPECT_FALSE(view.searching());
  view.SetText("head................tail\nsecond\nthird\nfourth\nfifth\nlast\n");
  EXPECT_TRUE(Draw(view).contains("head"));
  EXPECT_FALSE(Draw(view).contains("tail"));
  view.Handle({.key = Key::kRight});
  EXPECT_TRUE(Draw(view).contains("tail"));
  view.Handle({.key = Key::kLeft});
  EXPECT_TRUE(Draw(view).contains("head"));
  view.Handle({.key = Key::kDown});
  EXPECT_TRUE(Draw(view).contains("fourth"));
  view.Handle({.key = Key::kUp});
  view.Handle({.key = Key::kPageDown});
  EXPECT_TRUE(Draw(view).contains("last"));
  view.Handle({.key = Key::kPageUp});
  EXPECT_TRUE(Draw(view).contains("head"));
  view.Handle({.key = Key::kEnd});
  EXPECT_FALSE(Draw(view).contains("third"));
  EXPECT_TRUE(Draw(view, {.rows = 8, .columns = 20}).contains("head"));
}

TEST(TextView, ColorsVisibleLinesOnlyAndLeavesMonochromeTextIntact) {
  const std::string text = "head\nScan x\nJoin y\nlast";
  TextView plain;
  plain.SetText(text);
  TextView view;
  view.SetText(text, {{.begin = 5, .end = 9, .style = Style::kAccent},
                      {.begin = 10, .end = 11, .style = Style::kIdentifier},
                      {.begin = 19, .end = 23, .style = Style::kLiteral}});
  EXPECT_EQ(Draw(view), Draw(plain));
  const auto first = Draw(view, kArea, true);
  EXPECT_TRUE(first.contains(Painted({.row = 1, .column = 0}, "Scan", Style::kAccent, true)));
  EXPECT_TRUE(first.contains(Painted({.row = 1, .column = 5}, "x", Style::kIdentifier, true)));
  EXPECT_FALSE(first.contains("last"));
  view.Handle({.key = Key::kDown});
  const auto next = Draw(view, kArea, true);
  EXPECT_TRUE(next.contains(Painted({}, "Scan", Style::kAccent, true)));
  EXPECT_TRUE(next.contains(Painted({.row = 2, .column = 0}, "last", Style::kLiteral, true)));
  view.SetText(text);
  EXPECT_EQ(Draw(view, kArea, true), Draw(plain, kArea, true));
}

TEST(TextView, ClipsSpanBytesAtBothEdgesAndKeepsDisplayColumns) {
  TextView view;
  view.SetText("abc界\033target", {{.begin = 1, .end = 7, .style = Style::kLiteral},
                                   {.begin = 7, .end = 13, .style = Style::kIdentifier}});
  constexpr Size kNarrow{.rows = 1, .columns = 8};
  constexpr Position kPadded{.row = 0, .column = 1};
  const auto first = Draw(view, kNarrow, true);
  EXPECT_TRUE(first.contains(Painted(kPadded, "bc界", Style::kLiteral, true)));
  EXPECT_FALSE(first.contains("\\x1B"));
  view.Handle({.key = Key::kRight});  // Left edge cuts through the wide character.
  const auto middle = Draw(view, kNarrow, true);
  EXPECT_TRUE(middle.contains(Painted(kPadded, "\\x1B", Style::kLiteral, true)));
  EXPECT_TRUE(middle.contains(Painted({.row = 0, .column = 5}, "tar", Style::kIdentifier, true)));
  view.Handle({.key = Key::kRight});  // Left edge cuts through the escaped byte.
  const auto last = Draw(view, kNarrow, true);
  EXPECT_FALSE(last.contains("\\x1B"));
  EXPECT_TRUE(last.contains(Painted(kPadded, "target", Style::kIdentifier, true)));
}

TEST(TextView, SearchRepaintsAcrossSpansAndKeepsCombiningMarksWithTheirBase) {
  TextView view;
  view.SetText("xe\u0301 yz", {{.begin = 2, .end = 4, .style = Style::kLiteral},
                               {.begin = 5, .end = 7, .style = Style::kIdentifier}});
  constexpr Position kStart{.row = 0, .column = 1};
  const auto first = Draw(view, kArea, true);
  EXPECT_TRUE(first.contains(Painted(kStart, "e\u0301", Style::kLiteral, true)));
  EXPECT_TRUE(first.contains(Painted({.row = 0, .column = 3}, "yz", Style::kIdentifier, true)));
  Search(view, "e\u0301 y");
  EXPECT_TRUE(Draw(view, kArea, true).ends_with(Painted(kStart, "e\u0301 y", Style::kFocus, true)));
  EXPECT_TRUE(Draw(view).ends_with(Painted(kStart, "e\u0301 y")));
  Search(view, "");
  EXPECT_EQ(Draw(view, kArea, true), first);
}

TEST(TextView, LiteralMatchesHighlightAndWrapInBothDirections) {
  TextView view;
  view.SetText("A.* a.* A.*\nline two\nline three\nlast A.*");
  Search(view, "A.*");
  const auto first = Draw(view);
  EXPECT_TRUE(first.contains("Match 1/3"));
  EXPECT_TRUE(first.contains(Painted({}, "A.*")));
  EXPECT_TRUE(first.contains(Painted({.row = 0, .column = 8}, "A.*", Style::kAccent)));
  view.Handle({.key = Key::kText, .text = "N"});
  const auto last = Draw(view);
  EXPECT_TRUE(last.contains("Match 3/3"));
  EXPECT_TRUE(last.contains(Painted({.row = 1, .column = 5}, "A.*")));
  view.Handle({.key = Key::kText, .text = "n"});
  EXPECT_EQ(Draw(view), first);
  view.Handle({.key = Key::kText, .text = "n"});
  EXPECT_TRUE(Draw(view).contains(Painted({.row = 0, .column = 8}, "A.*")));
}

TEST(TextView, EscapeRetainsSearchAndEmptyCommitClearsIt) {
  TextView view;
  view.SetText("scan\nmerge\njoin");
  Search(view, "missing");
  const auto output = Draw(view);
  EXPECT_TRUE(output.contains("No matches"));
  view.Handle({.key = Key::kText, .text = "/"});
  view.Handle({.key = Key::kText, .text = "m"});
  view.Handle({.key = Key::kEscape});
  EXPECT_FALSE(view.searching());
  EXPECT_EQ(Draw(view), output);
  Search(view, "");
  EXPECT_FALSE(Draw(view).contains("No matches"));
  EXPECT_TRUE(Draw(view).contains("join"));
  Search(view, "scan");
  view.Handle({.key = Key::kText, .text = "/"});
  view.SetText("other");
  EXPECT_FALSE(view.searching());
  EXPECT_FALSE(Draw(view).contains("Match"));
}

TEST(TextView, RevealsHitsAcrossWideAndEscapedBytesAndAllowsManualScrolling) {
  TextView view;
  view.SetText("abc界\033 token\nline\nlast");
  Search(view, "token");
  const auto wide = Draw(view);
  EXPECT_TRUE(wide.contains(Painted({.row = 0, .column = 10}, "token")));
  EXPECT_TRUE(wide.contains("界\\x1B"));
  constexpr Size kNarrow{.rows = 2, .columns = 6};
  EXPECT_TRUE(Draw(view, kNarrow).contains(Painted({}, "token")));
  view.Handle({.key = Key::kHome});
  EXPECT_FALSE(Draw(view, kNarrow).contains("token"));
  view.Handle({.key = Key::kText, .text = "n"});
  EXPECT_TRUE(Draw(view, kNarrow).contains(Painted({}, "token")));
  view.Handle({.key = Key::kLeft});
  EXPECT_TRUE(Draw(view, kNarrow).contains(Painted({.row = 0, .column = 4}, "to")));
}

TEST(TextView, PromptScrollsEscapesAndAcceptsOnlyTheFirstPastedLine) {
  TextView view;
  view.SetText("target");
  view.Handle({.key = Key::kText, .text = "/"});
  view.Handle({.key = Key::kPaste, .text = "abcdefghij界\033"});
  view.Handle({.key = Key::kControl, .text = "a", .control = true});
  constexpr Size kSize{.rows = 3, .columns = 12};
  Frame frame(kSize, false);
  const auto cursor = view.DrawSearch(frame, kSize);
  EXPECT_EQ(cursor.row, 2);
  EXPECT_EQ(cursor.column, 11);
  EXPECT_TRUE(frame.Render().contains("Find /"));
  EXPECT_TRUE(frame.Render().contains(Painted({.row = 2, .column = 7}, "\\x1B")));
  view.Handle({.key = Key::kPaste, .text = "target\r\nignore"});
  view.Handle({.key = Key::kEnter});
  EXPECT_TRUE(Draw(view).contains("Match 1/1"));
}

TEST(TextView, HighlightPreservesCombiningMarksAndTheirBase) {
  TextView view;
  view.SetText("abc界e\u0301");
  for (const auto* query : {"e", "\u0301"}) {
    Search(view, query);
    EXPECT_TRUE(Draw(view).contains(Painted({.row = 0, .column = 5}, "e\u0301")));
    EXPECT_TRUE(Draw(view, {.rows = 2, .columns = 5}).contains(Painted({}, "e\u0301")));
    view.Handle({.key = Key::kHome});
  }
}

TEST(TextView, MalformedByteSearchDoesNotSplitAValidScalar) {
  TextView view;
  view.SetText("é \xA9");
  Search(view, "\xA9");
  const auto output = Draw(view);
  EXPECT_TRUE(output.contains("Match 1/1"));
  EXPECT_TRUE(output.contains(Painted({.row = 0, .column = 2}, "\\xA9")));
}
}  // namespace
}  // namespace antb1::cli::tui
