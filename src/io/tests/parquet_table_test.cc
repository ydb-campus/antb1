#include "antb1/io/parquet_table.h"

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <memory>
#include <random>
#include <span>
#include <string>
#include <vector>

#include <arrow/api.h>
#include <arrow/io/file.h>
#include <arrow/util/compression.h>
#include <gtest/gtest.h>
#include <parquet/arrow/writer.h>
#include <parquet/properties.h>
#include <parquet/types.h>

#include "antb1/common/narrow.h"
#include "antb1/plan/types.h"

#include "../snappy.h"
#include "../unfit_annotation.h"
#include "trace_test_util.h"

namespace antb1::io {
namespace {

namespace fs = std::filesystem;

class ParquetTableTest : public ::testing::Test {
 protected:
  void SetUp() override {
    const auto* info = ::testing::UnitTest::GetInstance()->current_test_info();
    dir_ = fs::path(::testing::TempDir()) / "antb1_io" / info->name();
    fs::remove_all(dir_);
    fs::create_directories(dir_);
  }
  void TearDown() override { fs::remove_all(dir_); }

  std::string Write(const std::string& name, int16_t rows, bool with_extra = false) {
    arrow::Int16Builder a;
    arrow::UInt16Builder d;
    for (int16_t i = 0; i < rows; ++i) {
      EXPECT_TRUE(a.Append(i).ok());
      EXPECT_TRUE(d.Append(static_cast<uint16_t>(19000 + i)).ok());
    }
    arrow::FieldVector fields{arrow::field("AdvEngineID", arrow::int16()),
                              arrow::field("EventDate", arrow::uint16())};
    std::vector<std::shared_ptr<arrow::Array>> columns{a.Finish().ValueOrDie(),
                                                       d.Finish().ValueOrDie()};
    if (with_extra) {
      arrow::StringBuilder s;
      for (int16_t i = 0; i < rows; ++i) {
        EXPECT_TRUE(s.Append("x").ok());
      }
      fields.push_back(arrow::field("Title", arrow::utf8()));
      columns.push_back(s.Finish().ValueOrDie());
    }
    auto table = arrow::Table::Make(arrow::schema(fields), columns);
    const std::string path = (dir_ / name).string();
    auto out = arrow::io::FileOutputStream::Open(path).ValueOrDie();
    EXPECT_TRUE(parquet::arrow::WriteTable(*table, arrow::default_memory_pool(), out, 3).ok());
    EXPECT_TRUE(out->Close().ok());
    return path;
  }

  fs::path dir_;
};

TEST_F(ParquetTableTest, OpensSingleFileWithRowCount) {
  auto table = ParquetTable::Open({Write("a.parquet", 7)});
  ASSERT_TRUE(table.ok()) << table.status().ToString();
  EXPECT_EQ((*table)->exact_row_count(), 7);
  EXPECT_EQ((*table)->schema()->num_fields(), 2);
  EXPECT_EQ((*table)->schema()->field(1)->type()->id(), arrow::Type::UINT16);
}

TEST_F(ParquetTableTest, TracesRangeAndDistinctDecisionsIndependently) {
  const auto table = ParquetTable::Open({Write("private.parquet", 5, /*with_extra=*/true)});
  ASSERT_TRUE(table.ok()) << table.status().ToString();
  TraceRecorder sink;
  plan::PlannerTrace trace(sink);
  trace.Start();
  const auto traced = (*table)->WithTrace(std::make_shared<plan::StorageTrace>(trace, 7));
  EXPECT_TRUE(traced->part_stats(1, 0).has_value());
  EXPECT_FALSE(traced->part_stats(1, 2).has_value());
  EXPECT_FALSE(traced->part_stats(2, 0).has_value());
  // parquet-cpp writes bounds but omits distinct counts.
  EXPECT_FALSE(traced->part_distinct_count(1, 0).has_value());
  EXPECT_FALSE(traced->part_distinct_count(1, -1).has_value());
  trace.Finish(true);

  const auto* bounds = sink.Find("range_stats", "valid_bounds");
  ASSERT_NE(bounds, nullptr);
  EXPECT_EQ(bounds->outcome, plan::TraceOutcome::kApplied);
  EXPECT_EQ(Fact(*bounds, "table_id"), 7);
  EXPECT_EQ(Fact(*bounds, "part"), 1);
  EXPECT_EQ(Fact(*bounds, "field"), 0);
  EXPECT_FALSE(Fact(*bounds, "min").has_value());
  EXPECT_FALSE(Fact(*bounds, "max").has_value());
  EXPECT_NE(sink.Find("range_stats", "incomparable_type"), nullptr);
  EXPECT_NE(sink.Find("range_stats", "invalid_coordinate"), nullptr);
  const auto* missing = sink.Find("distinct_stats", "missing_distinct_count");
  ASSERT_NE(missing, nullptr);
  EXPECT_EQ(missing->outcome, plan::TraceOutcome::kSkipped);
  EXPECT_EQ(Fact(*missing, "leaf"), 0);
  EXPECT_NE(sink.Find("distinct_stats", "invalid_coordinate"), nullptr);
}

TEST_F(ParquetTableTest, DistinguishesAllNullUnsafeDecimalAndMissingStatistics) {
  arrow::Int64Builder empty;
  arrow::Decimal128Builder decimal(arrow::decimal128(38, 0));
  ASSERT_TRUE(empty.AppendNull().ok());
  ASSERT_TRUE(decimal.Append(arrow::Decimal128(-123)).ok());
  const auto data =
      arrow::Table::Make(arrow::schema({arrow::field("a", arrow::int64()),
                                        arrow::field("b", arrow::decimal128(38, 0))}),
                         {empty.Finish().ValueOrDie(), decimal.Finish().ValueOrDie()});
  TraceRecorder sink;
  plan::PlannerTrace trace(sink);
  trace.Start();
  for (const bool with_stats : {true, false}) {
    const auto path = (dir_ / (with_stats ? "stats.parquet" : "bare.parquet")).string();
    const auto out = arrow::io::FileOutputStream::Open(path).ValueOrDie();
    parquet::WriterProperties::Builder properties;
    if (!with_stats) {
      properties.disable_statistics();
    }
    ASSERT_TRUE(
        parquet::arrow::WriteTable(*data, arrow::default_memory_pool(), out, 1, properties.build())
            .ok());
    ASSERT_TRUE(out->Close().ok());
    const auto table = ParquetTable::Open({path});
    ASSERT_TRUE(table.ok()) << table.status().ToString();
    const auto traced =
        (*table)->WithTrace(std::make_shared<plan::StorageTrace>(trace, with_stats ? 1 : 2));
    EXPECT_EQ(traced->part_stats(0, 0).has_value(), with_stats);
    EXPECT_FALSE(traced->part_stats(0, 1).has_value());
    EXPECT_FALSE(traced->part_distinct_count(0, 0).has_value());
  }
  trace.Finish(true);
  EXPECT_NE(sink.Find("range_stats", "all_null"), nullptr);
  const auto* decimal_skip = sink.Find("range_stats", "unsafe_decimal_storage");
  ASSERT_NE(decimal_skip, nullptr);
  EXPECT_EQ(Fact(*decimal_skip, "decimal_physical"),
            static_cast<int>(parquet::Type::FIXED_LEN_BYTE_ARRAY));
  EXPECT_NE(sink.Find("range_stats", "no_statistics"), nullptr);
  EXPECT_NE(sink.Find("distinct_stats", "no_statistics"), nullptr);
}

TEST_F(ParquetTableTest, GlobSumsRowsInSortedOrder) {
  Write("b.parquet", 2);
  Write("a.parquet", 5);
  auto table = ParquetTable::Open({(dir_ / "*.parquet").string()});
  ASSERT_TRUE(table.ok()) << table.status().ToString();
  EXPECT_EQ((*table)->exact_row_count(), 7);
  ASSERT_EQ((*table)->files().size(), 2U);
  EXPECT_LT((*table)->files()[0], (*table)->files()[1]);
  // data_size is the sum of the file sizes (ClickBench's data_size in `antb1 bench`).
  const auto bytes = fs::file_size((*table)->files()[0]) + fs::file_size((*table)->files()[1]);
  EXPECT_EQ((*table)->total_bytes(), static_cast<int64_t>(bytes));
  EXPECT_EQ((*table)->data_size(), (*table)->total_bytes());
}

TEST_F(ParquetTableTest, DateOverrideChangesEngineType) {
  auto table = ParquetTable::Open({Write("a.parquet", 3)},
                                  ParquetTableOptions{.overrides = {{.column = "eventdate"}}});
  ASSERT_TRUE(table.ok()) << table.status().ToString();
  EXPECT_EQ((*table)->schema()->field(1)->type()->id(), arrow::Type::DATE32);
}

TEST_F(ParquetTableTest, InvalidOverrideIsRejected) {
  const auto path = Write("a.parquet", 3, /*with_extra=*/true);
  EXPECT_TRUE(ParquetTable::Open({path}, ParquetTableOptions{.overrides = {{.column = "Title"}}})
                  .status()
                  .IsInvalid());
  EXPECT_TRUE(ParquetTable::Open({path}, ParquetTableOptions{.overrides = {{.column = "nope"}}})
                  .status()
                  .IsInvalid());
}

// An override applies to every column its name matches case-insensitively, so each of them must be
// readable as the new type (not only the first).
TEST_F(ParquetTableTest, OverrideIsCheckedAgainstEveryMatchingColumn) {
  arrow::UInt16Builder days;
  arrow::StringBuilder text;
  ASSERT_TRUE(days.Append(15'901).ok());
  ASSERT_TRUE(text.Append("x").ok());
  const auto table = arrow::Table::Make(
      arrow::schema({arrow::field("d", arrow::uint16()), arrow::field("D", arrow::utf8())}),
      {days.Finish().ValueOrDie(), text.Finish().ValueOrDie()});
  const std::string path = (dir_ / "cases.parquet").string();
  auto out = arrow::io::FileOutputStream::Open(path).ValueOrDie();
  ASSERT_TRUE(parquet::arrow::WriteTable(*table, arrow::default_memory_pool(), out, 1).ok());
  ASSERT_TRUE(out->Close().ok());

  const auto opened =
      ParquetTable::Open({path}, ParquetTableOptions{.overrides = {{.column = "d"}}});
  ASSERT_TRUE(opened.status().IsInvalid()) << opened.status().ToString();
  EXPECT_NE(opened.status().message().find("'D'"), std::string::npos) << opened.status().message();
}

TEST_F(ParquetTableTest, SchemaMismatchIsIOError) {
  const auto a = Write("a.parquet", 3);
  const auto b = Write("b.parquet", 3, /*with_extra=*/true);
  EXPECT_TRUE(ParquetTable::Open({a, b}).status().IsIOError());
}

TEST_F(ParquetTableTest, MissingAndCorruptFilesAreIOErrors) {
  EXPECT_TRUE(ParquetTable::Open({(dir_ / "missing.parquet").string()}).status().IsIOError());
  EXPECT_TRUE(ParquetTable::Open({(dir_ / "*.nomatch").string()}).status().IsIOError());
  const auto bad = (dir_ / "bad.parquet").string();
  std::ofstream(bad) << "this is not a parquet file";
  EXPECT_TRUE(ParquetTable::Open({bad}).status().IsIOError());
  EXPECT_TRUE(ParquetTable::Open({}).status().IsInvalid());
}

// The engine type of a column whose Parquet logical type does not fit its physical type
// (ParquetTable marks such a column unsupported; tests/integration's ParquetErrors registers such a
// file): an extension type over the physical type, equal only to itself over the same storage, kept
// by its serialization, that names the reason and that no engine type takes.
TEST(UnfitAnnotationTypeTest, IsAnExtensionTypeThatNoEngineTypeTakes) {
  const auto type = std::make_shared<UnfitAnnotationType>(arrow::int32());
  EXPECT_TRUE(type->Equals(UnfitAnnotationType(arrow::int32())));
  EXPECT_FALSE(type->Equals(UnfitAnnotationType(arrow::int64())));
  EXPECT_FALSE(type->Equals(*arrow::int32()));
  const auto back = type->Deserialize(arrow::int32(), type->Serialize());
  ASSERT_TRUE(back.ok()) << back.status().ToString();
  EXPECT_TRUE((*back)->Equals(*type));
  EXPECT_EQ(type->ToString(/*show_metadata=*/false),
            "int32 under a Parquet logical type that does not fit it");
  EXPECT_FALSE(plan::FromArrow(*type).ok());
  const auto empty = type->MakeArray(arrow::ArrayData::Make(type, 0, {nullptr, nullptr}));
  ASSERT_NE(empty, nullptr);
  EXPECT_EQ(empty->length(), 0);
  EXPECT_TRUE(empty->type()->Equals(*type));
}

using SnappyBytes = std::vector<std::uint8_t>;

bool DecodeSnappy(std::span<const std::uint8_t> input, std::span<std::uint8_t> output) {
  return ConsumeSnappyHeader(input, output.size()) && DecodeSnappyBody(input, output);
}

// A page can start at an unaligned address after its levels. Check the bytes on both sides.
void CheckSnappy(const SnappyBytes& input, const SnappyBytes& expected) {
  constexpr std::uint8_t kGuard = 0xa5;
  SnappyBytes storage(expected.size() + 33, kGuard);
  const auto output = std::span(storage).subspan(1, expected.size());
  ASSERT_TRUE(DecodeSnappy(input, output));
  EXPECT_TRUE(std::ranges::equal(output, expected));
  EXPECT_EQ(storage.front(), kGuard);
  EXPECT_TRUE(std::ranges::all_of(std::span(storage).last(32),
                                  [](std::uint8_t value) { return value == kGuard; }));
}

TEST(SnappyTest, OverlappingCopiesReadTheBytesTheyJustWrote) {
  CheckSnappy({0}, {});
  // Long runs of zeroes and sign bits use a single-byte back-reference.
  CheckSnappy({65, 0, 0, 254, 1, 0}, SnappyBytes(65, 0));
  CheckSnappy({65, 0, 255, 254, 1, 0}, SnappyBytes(65, 255));
  // Three literals followed by COPY_1 and COPY_2 at distance three, then COPY_4 at distance one.
  SnappyBytes expected;
  for (int i = 0; i < 26; ++i) {
    expected.insert(expected.end(), {'a', 'b', 'c'});
  }
  expected.insert(expected.end(), 10, 'c');
  CheckSnappy({88, 8, 'a', 'b', 'c', 29, 3, 254, 3, 0, 39, 1, 0, 0, 0}, expected);

  // Distance nine becomes valid only after the new literal. The following
  // COPY_4 then repeats the resulting eight-byte word twice.
  const std::string words = "abcdefghiabcdefgiabcdefgiabcdefg";
  CheckSnappy({32, 28, 'a', 'b', 'c', 'd', 'e', 'f', 'g', 'h', 0, 'i', 13, 9, 63, 8, 0, 0, 0},
              SnappyBytes(words.begin(), words.end()));
}

TEST(SnappyTest, LongLiteralAndHighOffsetBits) {
  // 65,537 literal bytes, four copied from the very start, then eleven at distance 1,024.
  SnappyBytes input{0x90, 0x80, 4, 0xf8, 0, 0, 1};
  SnappyBytes literal(65'537);
  for (std::size_t i = 0; i < literal.size(); ++i) {
    literal[i] = Narrow<std::uint8_t>(i % 251);
  }
  input.insert(input.end(), literal.begin(), literal.end());
  input.insert(input.end(), {15, 1, 0, 1, 0, 0x9d, 0});
  auto expected = literal;
  expected.insert(expected.end(), literal.begin(), literal.begin() + 4);
  const auto from = literal.end() - (1024 - 4);
  expected.insert(expected.end(), from, from + 11);
  CheckSnappy(input, expected);
}

TEST(SnappyTest, WholeWordsAndShortLiteralsWithBothCopyWidths) {
  // Start with a literal, then cover zero to four new bytes per word. Switch to
  // an unaligned source far enough back to need the high offset bits.
  SnappyBytes expected{1, 2, 3, 4, 5, 6, 7, 8};
  SnappyBytes input{0x80, 0x20, 28};  // 4,096 bytes, starting with an eight-byte literal
  input.insert(input.end(), expected.begin(), expected.end());
  std::size_t copy_offset = 0;
  for (int i = 1; i < 512; ++i) {
    const int count = i % 5;
    if (count != 0) {
      input.push_back(Narrow<std::uint8_t>((count - 1) * 4));
      for (int j = 0; j < count; ++j) {
        const auto byte = Narrow<std::uint8_t>((i + j) % 256);
        input.push_back(byte);
        expected.push_back(byte);
      }
    }
    const std::size_t offset = i < 64 ? 8 : 263;
    const auto low = Narrow<std::uint8_t>(offset % 256);
    const auto high = Narrow<std::uint8_t>(offset / 256);
    if (i % 2 == 0) {
      input.push_back(Narrow<std::uint8_t>(((7 - count) * 4) + 2));
      if (i == 128) {
        copy_offset = input.size();
      }
      input.insert(input.end(), {low, high});
    } else {
      input.push_back(Narrow<std::uint8_t>((high * 32) + ((4 - count) * 4) + 1));
      input.push_back(low);
    }
    for (int j = count; j < 8; ++j) {
      expected.push_back(expected[expected.size() - offset]);
    }
  }
  CheckSnappy(input, expected);
  SnappyBytes output(expected.size());
  EXPECT_FALSE(DecodeSnappy(std::span(input).first(input.size() - 1), output));
  input[copy_offset] = 0;
  input[copy_offset + 1] = 0;
  EXPECT_FALSE(DecodeSnappy(input, output));
  input[copy_offset + 1] = 0xff;
  EXPECT_FALSE(DecodeSnappy(input, output));
}

TEST(SnappyTest, RejectsInvalidLengthsTruncationAndOutOfBoundsCopies) {
  struct Invalid {
    SnappyBytes input;
    std::size_t size;
  };
  const std::vector<Invalid> cases{
      {.input = {}, .size = 0},
      {.input = {0x80}, .size = 0},
      {.input = {0x80, 0x80, 0x80, 0x80, 0x10}, .size = 0},  // varint32 overflow
      {.input = {0, 0}, .size = 0},
      {.input = {1, 0, 'x'}, .size = 0},
      {.input = {1, 0, 'x'}, .size = 2},  // trailing input or wrong output size
      {.input = {2, 0, 'x'}, .size = 2},
      {.input = {2, 4, 'x'}, .size = 2},
      {.input = {1, 4, 'x', 'y'}, .size = 1},  // short or excess literal
      {.input = {1, 0xf0}, .size = 1},
      {.input = {1, 0xfc, 0xff, 0xff, 0xff, 0xff}, .size = 1},  // missing or overflowing length
      {.input = {5, 0, 'x', 1}, .size = 5},
      {.input = {5, 0, 'x', 14, 1}, .size = 5},
      {.input = {5, 0, 'x', 15, 1, 0, 0}, .size = 5},
      {.input = {5, 0, 'x', 1, 0}, .size = 5},
      {.input = {5, 0, 'x', 14, 2, 0}, .size = 5},        // zero or before start
      {.input = {4, 0, 'x', 15, 1, 0, 0, 0}, .size = 4},  // copy past output
  };
  for (const auto& [input, size] : cases) {
    SCOPED_TRACE(::testing::PrintToString(input));
    SnappyBytes output(size);
    EXPECT_FALSE(DecodeSnappy(input, output)) << size;
  }
}

TEST(SnappyTest, DecodesArrowCompressedIntegerSeriesAndRandomBytes) {
  const auto codec = arrow::util::Codec::Create(arrow::Compression::SNAPPY);
  ASSERT_TRUE(codec.ok()) << codec.status();
  SnappyBytes integers;
  for (std::uint64_t i = 0; i < 32'768; ++i) {
    const auto value = i / 3;
    for (unsigned shift = 0; shift < 64; shift += 8) {
      integers.push_back(Narrow<std::uint8_t>((value >> shift) & 0xffU));
    }
  }
  std::seed_seq seed{137, 71, 3};
  std::mt19937 random(seed);
  SnappyBytes noise(integers.size());
  std::ranges::generate(noise, [&] { return Narrow<std::uint8_t>(random() & 0xffU); });
  for (const auto* bytes : {&integers, &noise}) {
    const auto size = Narrow<int64_t>(bytes->size());
    const auto capacity = (*codec)->MaxCompressedLen(size, bytes->data());
    SnappyBytes compressed(Narrow<std::size_t>(capacity));
    const auto length = (*codec)->Compress(size, bytes->data(), capacity, compressed.data());
    ASSERT_TRUE(length.ok()) << length.status();
    compressed.resize(Narrow<std::size_t>(*length));
    CheckSnappy(compressed, *bytes);
  }
}

}  // namespace
}  // namespace antb1::io
