#include "../grid.h"

#include <cstdint>
#include <filesystem>
#include <memory>
#include <sstream>
#include <string>
#include <utility>
#include <vector>

#include <arrow/api.h>
#include <arrow/io/file.h>
#include <gtest/gtest.h>
#include <parquet/arrow/writer.h>

#include "../workspace.h"

namespace antb1::cli::tui {
namespace {
class GridTest : public ::testing::Test {
 protected:
  void SetUp() override {
    path_ =
        std::filesystem::path(::testing::TempDir()) /
        (std::string(::testing::UnitTest::GetInstance()->current_test_info()->name()) + ".parquet");
    arrow::Int32Builder ids;
    for (int id = 7101; id <= 7106; ++id) {
      ASSERT_TRUE(ids.Append(id).ok());
    }
    // Two rows per group and batch. The null and its literal spelling straddle a boundary.
    arrow::StringBuilder notes;
    ASSERT_TRUE(notes.Append("first").ok());
    ASSERT_TRUE(notes.AppendNull().ok());
    ASSERT_TRUE(notes.Append("NULL").ok());
    ASSERT_TRUE(notes.Append("control\033[5m").ok());
    ASSERT_TRUE(notes.Append("fifth").ok());
    ASSERT_TRUE(notes.Append("start" + std::string(1200, 'x') + "finish").ok());
    auto schema = arrow::schema(
        {arrow::field("item_id", arrow::int32()), arrow::field("note", arrow::utf8())});
    auto table =
        arrow::Table::Make(schema, {ids.Finish().ValueOrDie(), notes.Finish().ValueOrDie()});
    auto file = arrow::io::FileOutputStream::Open(path_.string()).ValueOrDie();
    ASSERT_TRUE(parquet::arrow::WriteTable(*table, arrow::default_memory_pool(), file, 2).ok());
    ASSERT_TRUE(file->Close().ok());
  }

  void TearDown() override { std::filesystem::remove(path_); }

  void Query(const std::string& sql, const auto& inspect) const {
    constexpr Size kSize{.rows = 15, .columns = 60};
    CliHooks hooks;
    hooks.workspace = [&](const WorkspaceFactory& start) -> arrow::Status {
      ARROW_ASSIGN_OR_RAISE(auto ui, start());
      const auto press = [&](Key key, bool control = false) {
        EXPECT_TRUE(ui->Handle({.key = key, .control = control}, kSize));
        return ui->Draw(kSize, false).frame.Render();
      };
      press(Key::kF5);
      inspect(press, press(Key::kTab));
      return arrow::Status::OK();
    };
    const std::vector<std::string> args{"antb1",        "tui", "--threads", "1",
                                        "--batch-size", "2",   "--table",   "t=" + path_.string(),
                                        "-c",           sql};
    std::istringstream input;
    std::ostringstream out;
    std::ostringstream err;
    EXPECT_EQ(RunCli(args, input, out, err, hooks), kExitOk) << err.str();
  }

  std::filesystem::path path_;
};

TEST_F(GridTest, DoubleClickInspectsOnlyTheSameCellAndInsertsQuotedColumns) {
  double now = 0;
  Workspace ui("SELECT * FROM t", engine::Session::Make().ValueOrDie(), [&] { return now; });
  ASSERT_TRUE(ui.Register("t=" + path_.string()).ok());
  constexpr Size kSize{.rows = 24, .columns = 96};
  const auto draw = [&] { return ui.Draw(kSize, false).frame.Render(); };
  const auto click = [&](int row, int column) {
    const Position at{.row = row, .column = column};
    EXPECT_TRUE(ui.Handle({.key = Key::kMouse, .position = at}, kSize));
    EXPECT_TRUE(
        ui.Handle({.key = Key::kMouse, .action = MouseAction::kRelease, .position = at}, kSize));
    return draw();
  };
  ASSERT_TRUE(ui.Handle({.key = Key::kF5}, kSize));
  EXPECT_TRUE(draw().contains("item_id"));
  EXPECT_TRUE(click(18, 31).contains("Row 1/6"));
  EXPECT_TRUE(click(19, 31).contains("Row 2/6"));
  now += 1.0;
  EXPECT_TRUE(click(19, 31).contains("Row 2/6"));
  now += 0.1;
  EXPECT_TRUE(click(19, 31).contains("Row 2  Col 1"));
  EXPECT_TRUE(click(23, 3).contains("Row 2/6"));
  EXPECT_FALSE(click(2, 4).contains("- t"));
  EXPECT_TRUE(click(2, 4).contains("- t"));
  ASSERT_TRUE(ui.Handle({.key = Key::kEscape}, kSize));
  ASSERT_TRUE(ui.Handle({.key = Key::kControl, .text = "a"}, kSize));
  draw();
  EXPECT_TRUE(click(3, 5).contains("> Schema"));
  EXPECT_EQ(ui.editor().text(), "SELECT * FROM t");
  now += 0.2;
  const auto inserted = click(3, 5);
  EXPECT_TRUE(inserted.contains("> SQL"));
  EXPECT_TRUE(inserted.contains("[stale]"));
  EXPECT_EQ(ui.editor().text(), "\"item_id\"");
}

TEST_F(GridTest, PagesMoveTheViewportAndKeepHeaders) {
  Query("SELECT * FROM t", [](const auto& press, const std::string& first) {
    EXPECT_TRUE(first.contains("Results  SELECT * FROM t"));
    EXPECT_TRUE(first.contains("\033[2m│\033[0m"));
    EXPECT_TRUE(first.contains("7101"));
    EXPECT_TRUE(first.contains("7102"));
    const auto next = press(Key::kPageDown);
    EXPECT_TRUE(next.contains("item_id"));
    EXPECT_TRUE(next.contains("Row 3/6"));
    EXPECT_FALSE(next.contains("7102"));
    EXPECT_TRUE(next.contains("7103"));
    EXPECT_TRUE(next.contains("7104"));
    EXPECT_EQ(press(Key::kPageUp), first);
  });
}

TEST_F(GridTest, WheelScrollsRowsAndClicksResolveTheLastPaintedCells) {
  auto session = engine::Session::Make({.batch_size = 2}).ValueOrDie();
  ASSERT_TRUE(session->RegisterParquet("t", {path_.string()}).ok());
  Results results("SELECT * FROM t", false);
  ASSERT_TRUE(results.Execute(*session, Tab::kResults, [] { return 0.0; }, false).ok());
  const auto draw = [&](int rows, int columns) {
    Frame frame({.rows = 12, .columns = 120}, false);
    results.Draw(frame, {.row = 3, .column = 7}, {.rows = rows, .columns = columns}, true);
    return frame.Render();
  };
  // The three data rows start at row 4, with fields at [12, 28) and [31, 47).
  EXPECT_FALSE(results.SelectCell({.row = 4, .column = 12}));
  EXPECT_TRUE(draw(5, 40).contains("7101"));
  EXPECT_TRUE(results.SelectCell({.row = 5, .column = 31}));
  EXPECT_FALSE(results.SelectCell({.row = 3, .column = 31}));  // Header
  EXPECT_FALSE(results.SelectCell({.row = 7, .column = 31}));  // Summary
  for (const int x : {7, 11, 28, 29, 30, 47}) {
    EXPECT_FALSE(results.SelectCell({.row = 4, .column = x})) << x;
  }
  EXPECT_EQ(results.SelectionLabel(), "Row 2/6  Col 2/2");
  results.Scroll(Key::kDown);
  const auto next = draw(5, 40);
  EXPECT_TRUE(next.contains("item_id"));
  EXPECT_FALSE(next.contains("7103"));
  EXPECT_TRUE(next.contains("7104"));
  EXPECT_TRUE(next.contains("7106"));
  EXPECT_EQ(results.SelectionLabel(), "Row 4/6  Col 2/2");
  EXPECT_TRUE(results.SelectCell({.row = 5, .column = 46}));
  const auto selected = draw(5, 40);
  EXPECT_TRUE(results.SelectCell({.row = 5, .column = 46}));
  EXPECT_EQ(draw(5, 40), selected);
  auto cell = results.Handle({.key = Key::kEnter});
  if (!cell) {
    FAIL() << "Expected to open the clicked cell";
  }
  constexpr Size kSize{.rows = 10, .columns = 60};
  Frame detail(kSize, false);
  cell->Draw(detail, kSize);
  EXPECT_TRUE(detail.Render().contains("fifth"));

  // A taller page still contains row 5 after scrolling up. Keep it selected.
  draw(7, 40);
  results.Scroll(Key::kUp);
  EXPECT_TRUE(draw(7, 40).contains("7101"));
  EXPECT_EQ(results.SelectionLabel(), "Row 5/6  Col 2/2");
  // On a narrow display only the second column fits, starting at x = 12.
  draw(7, 23);
  EXPECT_FALSE(results.SelectCell({.row = 4, .column = 31}));
  EXPECT_TRUE(results.SelectCell({.row = 4, .column = 12}));
  EXPECT_EQ(results.SelectionLabel(), "Row 1/6  Col 2/2");
  draw(1, 23);
  EXPECT_FALSE(results.SelectCell({.row = 4, .column = 12}));
}

TEST(Grid, WheelScrollsTextWithoutSelectingCells) {
  Results output;
  output.Fail(arrow::Status::IOError("first\nsecond\nthird\nfourth"), "", 0, nullptr);
  const auto draw = [&] {
    constexpr Size kSize{.rows = 2, .columns = 40};
    Frame frame(kSize, false);
    output.Draw(frame, {}, kSize);
    return frame.Render();
  };
  const auto first = draw();
  EXPECT_TRUE(first.contains("io error"));
  output.Scroll(Key::kDown);
  EXPECT_TRUE(draw().contains("third"));
  EXPECT_TRUE(draw().contains("fourth"));
  EXPECT_FALSE(output.SelectCell({.row = 1, .column = 6}));
  output.Scroll(Key::kUp);
  EXPECT_EQ(draw(), first);
}

TEST_F(GridTest, DistinguishesNullAndLiteralAcrossBatches) {
  Query("SELECT * FROM t", [](const auto& press, const std::string& grid) {
    EXPECT_TRUE(grid.contains("7101"));
    EXPECT_FALSE(grid.contains("7106"));
    press(Key::kRight);
    EXPECT_TRUE(press(Key::kDown).contains("<NULL>"));
    const auto missing = press(Key::kEnter);
    EXPECT_TRUE(missing.contains("Row 2  Col 2  VARCHAR  note"));
    EXPECT_TRUE(missing.contains("<NULL>"));
    EXPECT_TRUE(press(Key::kEscape).contains("> Results"));
    press(Key::kDown);
    const auto literal = press(Key::kEnter);
    EXPECT_TRUE(literal.contains("Row 3  Col 2  VARCHAR  note"));
    EXPECT_TRUE(literal.contains("NULL"));
    EXPECT_FALSE(literal.contains("<NULL>"));
    press(Key::kEscape);
    press(Key::kDown);
    const auto escaped = press(Key::kEnter);
    EXPECT_TRUE(escaped.contains("control\\x1B[5m"));
    EXPECT_FALSE(escaped.contains("\033[5m"));
    press(Key::kEscape);
    EXPECT_TRUE(press(Key::kDown).contains("fifth"));
  });
}

TEST_F(GridTest, KeepsHeadersAndRestoresSelectionAfterInspectingLongCell) {
  Query("SELECT * FROM t", [](const auto& press, const std::string&) {
    press(Key::kRight);
    const auto last = press(Key::kEnd);
    EXPECT_TRUE(last.contains("item_id"));
    EXPECT_TRUE(last.contains("note"));
    EXPECT_TRUE(last.contains("7106"));
    EXPECT_FALSE(last.contains("7101"));
    EXPECT_FALSE(last.contains("finish"));
    const auto full = press(Key::kEnter);
    EXPECT_TRUE(full.contains("Row 6  Col 2  VARCHAR  note"));
    EXPECT_TRUE(full.contains("start"));
    EXPECT_FALSE(full.contains("finish"));
    EXPECT_TRUE(press(Key::kEnd).contains("finish"));
    EXPECT_EQ(press(Key::kEscape), last);
    press(Key::kHome);
    EXPECT_TRUE(press(Key::kEnter).contains("Row 1  Col 2  VARCHAR  note"));
  });
}

TEST_F(GridTest, MovesAcrossWideResultAndJumpsToCornerCells) {
  Query(
      "SELECT item_id, item_id AS second_id, item_id AS third_id, item_id AS fourth_id, "
      "item_id AS fifth_id, item_id AS sixth_id, note AS last_note FROM t",
      [](const auto& press, const std::string& first) {
        EXPECT_FALSE(first.contains("last_note"));
        const auto last = press(Key::kEnd, true);
        EXPECT_TRUE(last.contains("last_note"));
        EXPECT_TRUE(last.contains("start"));
        press(Key::kLeft);
        const auto previous = press(Key::kEnter);
        EXPECT_TRUE(previous.contains("Row 6  Col 6  INTEGER  sixth_id"));
        EXPECT_TRUE(previous.contains("7106"));
        press(Key::kEscape);
        press(Key::kHome, true);
        EXPECT_TRUE(press(Key::kEnter).contains("Row 1  Col 1  INTEGER  item_id"));
      });
}

TEST_F(GridTest, EmptyResultHasHeadersAndNoInspectableCell) {
  Query("SELECT * FROM t WHERE item_id < 0", [](const auto& press, const std::string& empty) {
    EXPECT_TRUE(empty.contains("note"));
    EXPECT_TRUE(empty.contains("No rows"));
    EXPECT_TRUE(empty.contains("0 rows"));
    EXPECT_EQ(press(Key::kDown), empty);
    const auto last = press(Key::kEnd, true);
    EXPECT_TRUE(last.contains("Col 2/2"));
    EXPECT_EQ(press(Key::kEnter), last);
  });
}

engine::QueryResult TwoColumns(arrow::ArrayVector numbers, arrow::ArrayVector labels) {
  engine::QueryResult result;
  result.names = {"id", "label"};
  result.types = {plan::LogicalType::kInteger, plan::LogicalType::kVarchar};
  result.table = arrow::Table::Make(
      arrow::schema({arrow::field("id", arrow::int32()), arrow::field("label", arrow::binary())}),
      {std::make_shared<arrow::ChunkedArray>(std::move(numbers), arrow::int32()),
       std::make_shared<arrow::ChunkedArray>(std::move(labels), arrow::binary())});
  return result;
}

TEST(Grid, ResolvesIndependentSlicedChunksAndRightAlignsNumbers) {
  arrow::Int32Builder numbers;
  ASSERT_TRUE(numbers.AppendValues({0, 7, -15, 1234}).ok());
  const auto ids = numbers.Finish().ValueOrDie();
  arrow::BinaryBuilder strings;
  for (const auto* label : {"skip", "first", "second", "third"}) {
    ASSERT_TRUE(strings.Append(label).ok());
  }
  const auto labels = strings.Finish().ValueOrDie();
  const auto empty = ids->Slice(0, 0);
  auto grid = Grid::Make(TwoColumns({empty, ids->Slice(1, 2), empty, ids->Slice(3), empty},
                                    {labels->Slice(1, 1), labels->Slice(0, 0), labels->Slice(2)}))
                  .ValueOrDie();
  const auto draw = [&](Size size) {
    Frame frame(size, false);
    grid->Draw(frame, {}, size, false);
    return frame.Render();
  };
  // Two 16-cell fields with a three-cell separator and a five-cell row gutter.
  const auto output = draw({.rows = 4, .columns = 40});
  EXPECT_TRUE(output.contains(std::string(15, ' ') + "7"));
  EXPECT_TRUE(output.contains(std::string(13, ' ') + "-15"));
  EXPECT_TRUE(output.contains(std::string(12, ' ') + "1234"));
  EXPECT_TRUE(output.contains("first" + std::string(11, ' ')));
  EXPECT_TRUE(output.contains("second" + std::string(10, ' ')));
  EXPECT_TRUE(output.contains("third" + std::string(11, ' ')));
  EXPECT_FALSE(output.contains("skip"));
  grid->Handle({.key = Key::kEnd, .control = true});
  const auto small = draw({.rows = 2, .columns = 23});
  EXPECT_TRUE(small.contains("third"));
  EXPECT_FALSE(small.contains("1234"));
  const auto wide = draw({.rows = 2, .columns = 40});
  EXPECT_TRUE(wide.contains("1234"));
  EXPECT_TRUE(wide.contains("third"));
  EXPECT_TRUE(grid->SelectCell({.row = 1, .column = 20}));
  EXPECT_EQ(grid->SelectionLabel(), "Row 3/3  Col 1/2");
  grid->Handle({.key = Key::kHome, .control = true});
  const auto first = draw({.rows = 2, .columns = 40});
  EXPECT_TRUE(first.contains("first"));
  EXPECT_FALSE(first.contains("third"));
}

TEST(Grid, RightAlignsDecimalsAndClipsWideTextByDisplayWidth) {
  const auto type = arrow::decimal64(9, 2);
  arrow::Decimal64Builder amounts(type);
  ASSERT_TRUE(amounts.Append(arrow::Decimal64(-1250)).ok());
  arrow::BinaryBuilder labels;
  ASSERT_TRUE(labels.Append("abcdefghij界界tail").ok());
  engine::QueryResult result;
  result.names = {"amount", "label"};
  result.types = {plan::LogicalType::Decimal(9, 2), plan::LogicalType::kVarchar};
  result.table = arrow::Table::Make(
      arrow::schema({arrow::field("amount", type), arrow::field("label", arrow::binary())}),
      {amounts.Finish().ValueOrDie(), labels.Finish().ValueOrDie()});
  auto grid = Grid::Make(std::move(result)).ValueOrDie();

  // Each field gets 16 columns. Reserving three for the ellipsis leaves room
  // for the first wide character and only one column of the second.
  constexpr Size kSize{.rows = 2, .columns = 40};
  Frame frame(kSize, false);
  grid->Draw(frame, {}, kSize, false);
  const auto output = frame.Render();
  EXPECT_TRUE(output.contains(std::string(10, ' ') + "-12.50"));
  EXPECT_TRUE(output.contains("abcdefghij界... "));
  EXPECT_FALSE(output.contains("tail"));

  constexpr Size kWide{.rows = 2, .columns = 44};
  Frame wide(kWide, false);
  grid->Draw(wide, {}, kWide, false);
  EXPECT_TRUE(wide.Render().contains("abcdefghij界界tail"));
}

TEST(Grid, HandlesNoColumnsAndViewportsWithoutRoomForData) {
  constexpr Size kSize{.rows = 3, .columns = 40};
  Frame frame(kSize, false);
  const auto blank = frame.Render();
  engine::QueryResult result;
  result.table = arrow::Table::Make(arrow::schema({}), arrow::ArrayVector{}, 0);
  auto empty = Grid::Make(std::move(result)).ValueOrDie();
  empty->Handle({.key = Key::kEnd, .control = true});
  empty->Draw(frame, {}, kSize, true);
  EXPECT_EQ(frame.Render(), blank);
  EXPECT_EQ(empty->SelectionLabel(), "Row 0/0  Col 0/0");
  EXPECT_FALSE(empty->Inspect());

  arrow::Int32Builder numbers;
  ASSERT_TRUE(numbers.Append(1234).ok());
  arrow::BinaryBuilder labels;
  ASSERT_TRUE(labels.Append("first").ok());
  auto grid =
      Grid::Make(TwoColumns({numbers.Finish().ValueOrDie()}, {labels.Finish().ValueOrDie()}))
          .ValueOrDie();
  grid->Draw(frame, {}, {.rows = 0, .columns = kSize.columns}, false);
  EXPECT_EQ(frame.Render(), blank);
  grid->Draw(frame, {}, {.rows = kSize.rows, .columns = 5}, false);
  EXPECT_EQ(frame.Render(), blank);
  grid->Draw(frame, {}, {.rows = 1, .columns = kSize.columns}, false);
  EXPECT_TRUE(frame.Render().contains("label"));
  EXPECT_FALSE(frame.Render().contains("first"));
  EXPECT_FALSE(frame.Render().contains("1234"));
  EXPECT_FALSE(grid->SelectCell({.row = 1, .column = 5}));
  grid->Draw(frame, {}, kSize, false);
  EXPECT_TRUE(grid->SelectCell({.row = 1, .column = 5}));
  EXPECT_FALSE(grid->SelectCell({.row = 2, .column = 5}));  // Blank row below the data
  grid->Draw(frame, {}, {.rows = kSize.rows, .columns = 5}, false);
  EXPECT_FALSE(grid->SelectCell({.row = 1, .column = 5}));
}

TEST(Grid, JumpsPastInt32RowsWithoutMaterializingText) {
  // A NullArray needs no per-row allocation, even for this many rows.
  constexpr int64_t kRows = 4'294'967'296;
  engine::QueryResult result;
  result.names = {"missing"};
  result.types = {plan::LogicalType::kVarchar};
  result.table = arrow::Table::Make(arrow::schema({arrow::field("missing", arrow::null())}),
                                    {std::make_shared<arrow::NullArray>(kRows)});
  auto grid = Grid::Make(std::move(result)).ValueOrDie();
  grid->Handle({.key = Key::kEnd});
  constexpr Size kSize{.rows = 3, .columns = 40};
  Frame frame(kSize);
  grid->Draw(frame, {}, kSize, true);
  EXPECT_TRUE(frame.Render().contains("4294967296"));
  EXPECT_TRUE(frame.Render().contains("4294967295"));
  EXPECT_TRUE(frame.Render().contains("<NULL>"));
  EXPECT_TRUE(grid->SelectCell({.row = 1, .column = 13}));
  EXPECT_EQ(grid->SelectionLabel(), "Row 4294967295/4294967296  Col 1/1");
  EXPECT_TRUE(grid->Inspect());
}

TEST(Grid, RejectsInconsistentMetadataAndHandlesZeroChunks) {
  EXPECT_TRUE(Grid::Make({}).status().IsInvalid());
  auto invalid = TwoColumns({}, {});
  invalid.types.pop_back();
  EXPECT_TRUE(Grid::Make(std::move(invalid)).status().IsInvalid());
  arrow::Int32Builder numbers;
  ASSERT_TRUE(numbers.Append(1).ok());
  EXPECT_TRUE(Grid::Make(TwoColumns({numbers.Finish().ValueOrDie()}, {})).status().IsInvalid());
  auto empty = Grid::Make(TwoColumns({}, {})).ValueOrDie();
  constexpr Size kSize{.rows = 3, .columns = 50};
  Frame frame(kSize);
  empty->Draw(frame, {}, kSize, true);
  EXPECT_TRUE(frame.Render().contains("No rows"));
  empty->Scroll(Key::kDown);
  EXPECT_FALSE(empty->SelectCell({.row = 1, .column = 8}));
  EXPECT_FALSE(empty->Inspect());
}
}  // namespace
}  // namespace antb1::cli::tui
