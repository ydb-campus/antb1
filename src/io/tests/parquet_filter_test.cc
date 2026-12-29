// ParquetTable::ScanPart with a plan::ScanFilter (docs/adr/0020-filter-pushdown.md): the rows of
// the part that pass the filter, as ScanPart without one returns them, in the same order.

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <format>
#include <fstream>
#include <functional>
#include <limits>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include <arrow/api.h>
#include <arrow/io/file.h>
#include <arrow/io/memory.h>
#include <arrow/util/bit_util.h>
#include <gtest/gtest.h>
#include <parquet/arrow/writer.h>
#include <parquet/column_page.h>
#include <parquet/column_reader.h>
#include <parquet/file_reader.h>
#include <parquet/page_index.h>
#include <parquet/properties.h>

#include "antb1/io/parquet_table.h"
#include "antb1/plan/sampled_scan_filter.h"
#include "antb1/plan/table.h"
#include "antb1/plan/types.h"

#include "../filtered_scan.h"
#include "../snappy_pages.h"
#include "trace_test_util.h"

namespace antb1::io {
namespace {

namespace fs = std::filesystem;

// A value of a row, as a filter in these tests sees it.
struct Value {
  bool null = true;
  int64_t integer = 0;    // integer and DATE columns
  double real = 0;        // DOUBLE columns
  std::string_view text;  // VARCHAR columns
};

using Predicate = std::function<bool(const Value&)>;

// One predicate per filtered column, applied as a table must apply a ScanFilter.
class TestFilter final : public plan::ScanFilter {
 public:
  TestFilter(std::vector<int> columns, std::vector<Predicate> predicates)
      : columns_(std::move(columns)), predicates_(std::move(predicates)) {}

  [[nodiscard]] const std::vector<int>& columns() const override { return columns_; }

  arrow::Status Apply(int column, const plan::ScanValues& values, int64_t offset,
                      std::uint8_t* selected) const override {
    if (column < 0 || static_cast<std::size_t>(column) >= predicates_.size()) {
      return arrow::Status::Invalid("no such filter column");
    }
    if (fail_) {
      return arrow::Status::Invalid("the filter failed");
    }
    if (values.array == nullptr) {
      // Record which shape the scan offered (ADR 0020). When the piece has both views and
      // dictionary indices, check that they agree.
      const bool views = std::cmp_equal(values.strings.size(), values.rows);
      if (!views) {
        // A nonempty dictionary no larger than the piece can answer the predicate. Even when
        // the batch returns this column, the scan can look up just the surviving values.
        saw_dictionary_only_ = true;
        EXPECT_FALSE(values.dictionary.empty()) << "no views and no dictionary is no values";
        EXPECT_LE(values.dictionary.size(), static_cast<std::size_t>(values.rows))
            << "a dictionary this big makes the engine's filter fall back to views";
      }
      if (values.dictionary.empty()) {
        saw_views_ = true;
      } else {
        saw_dictionary_ = true;
        EXPECT_EQ(values.indices.size(), static_cast<std::size_t>(values.rows));
        for (int64_t i = 0; i < values.rows; ++i) {
          if (values.validity != nullptr &&
              !arrow::bit_util::GetBit(values.validity, static_cast<std::uint64_t>(i))) {
            continue;
          }
          const auto index = static_cast<std::size_t>(values.indices[static_cast<std::size_t>(i)]);
          EXPECT_LT(index, values.dictionary.size());
          if (views && index < values.dictionary.size()) {
            EXPECT_EQ(values.dictionary[index], values.strings[static_cast<std::size_t>(i)])
                << "the dictionary index disagrees with the view at row " << i;
          }
        }
      }
    }
    for (int64_t i = 0; i < values.rows; ++i) {
      const auto bit = static_cast<std::uint64_t>(offset + i);
      if (!arrow::bit_util::GetBit(selected, bit)) {
        continue;
      }
      const Value v = values.array != nullptr ? ValueOf(*values.array, i) : StringOf(values, i);
      if (!predicates_[static_cast<std::size_t>(column)](v)) {
        arrow::bit_util::ClearBit(selected, offset + i);
      }
    }
    return arrow::Status::OK();
  }

  void Fail() { fail_ = true; }
  [[nodiscard]] bool saw_dictionary() const { return saw_dictionary_; }
  [[nodiscard]] bool saw_views() const { return saw_views_; }
  // At least one piece arrived with a dictionary and indices alone.
  [[nodiscard]] bool saw_dictionary_only() const { return saw_dictionary_only_; }

  static Value ValueOf(const arrow::Array& array, int64_t i) {
    Value v;
    if (array.IsNull(i)) {
      return v;
    }
    v.null = false;
    switch (array.type_id()) {
      case arrow::Type::INT16:
        v.integer = static_cast<const arrow::Int16Array&>(array).Value(i);
        break;
      case arrow::Type::UINT16:
        v.integer = static_cast<const arrow::UInt16Array&>(array).Value(i);
        break;
      case arrow::Type::INT32:
        v.integer = static_cast<const arrow::Int32Array&>(array).Value(i);
        break;
      case arrow::Type::DATE32:
        v.integer = static_cast<const arrow::Date32Array&>(array).Value(i);
        break;
      case arrow::Type::INT64:
        v.integer = static_cast<const arrow::Int64Array&>(array).Value(i);
        break;
      case arrow::Type::DOUBLE:
        v.real = static_cast<const arrow::DoubleArray&>(array).Value(i);
        break;
      case arrow::Type::BINARY:
        v.text = static_cast<const arrow::BinaryArray&>(array).GetView(i);
        break;
      default:
        break;
    }
    return v;
  }

 private:
  static Value StringOf(const plan::ScanValues& values, int64_t i) {
    Value v;
    if (values.validity != nullptr &&
        !arrow::bit_util::GetBit(values.validity, static_cast<std::uint64_t>(i))) {
      return v;
    }
    v.null = false;
    const auto row = static_cast<std::size_t>(i);
    v.text = std::cmp_equal(values.strings.size(), values.rows)
                 ? values.strings[row]
                 : values.dictionary[static_cast<std::size_t>(values.indices[row])];
    return v;
  }

  std::vector<int> columns_;
  std::vector<Predicate> predicates_;
  bool fail_ = false;
  mutable bool saw_dictionary_ = false;
  mutable bool saw_views_ = false;
  mutable bool saw_dictionary_only_ = false;
};

constexpr int64_t kRows = 3000;

// Columns of every type the filtered path reads, NULL every 7th row (shifted per column), with
// repeated, empty and long strings.
std::shared_ptr<arrow::Table> MakeTable() {
  arrow::Int16Builder i16;
  arrow::Int32Builder i32;
  arrow::UInt16Builder u16;
  arrow::Int64Builder i64;
  arrow::FloatBuilder f32;
  arrow::DoubleBuilder f64;
  arrow::StringBuilder utf8;
  arrow::BinaryBuilder bin;
  arrow::Date32Builder date;
  arrow::Int32Builder days;  // read as DATE by an override
  arrow::Int64Builder required_i64;
  arrow::StringBuilder required_s;
  arrow::UInt16Builder event_date;  // USMALLINT read as DATE (--clickbench's EventDate)
  for (int64_t r = 0; r < kRows; ++r) {
    const auto null = [&](int shift) { return (r + shift) % 7 == 0; };
    EXPECT_TRUE(
        (null(0) ? i16.AppendNull() : i16.Append(static_cast<int16_t>(((r * 37) % 30000) - 15000)))
            .ok());
    EXPECT_TRUE(
        (null(1) ? i32.AppendNull() : i32.Append(static_cast<int32_t>((r * 101) - 70000))).ok());
    EXPECT_TRUE(
        (null(2) ? u16.AppendNull() : u16.Append(static_cast<uint16_t>((r * 13) % 65000))).ok());
    EXPECT_TRUE((null(3) ? i64.AppendNull() : i64.Append((r * 1000003) - 9000000000LL)).ok());
    EXPECT_TRUE((null(4) ? f32.AppendNull() : f32.Append(static_cast<float>(r) / 3.0F)).ok());
    EXPECT_TRUE((null(5) ? f64.AppendNull() : f64.Append(static_cast<double>(r) * -0.5)).ok());
    std::string text = r % 5 == 0 ? std::string() : "row-" + std::to_string(r % 97);
    if (r % 11 == 0) {
      text += std::string(300, 'x');
    }
    EXPECT_TRUE((null(6) ? utf8.AppendNull() : utf8.Append(text)).ok());
    EXPECT_TRUE((null(0) ? bin.AppendNull() : bin.Append("b" + std::to_string(r % 13))).ok());
    EXPECT_TRUE(
        (null(1) ? date.AppendNull() : date.Append(static_cast<int32_t>(19000 + (r % 400)))).ok());
    EXPECT_TRUE((null(2) ? days.AppendNull() : days.Append(static_cast<int32_t>(18000 + r))).ok());
    EXPECT_TRUE(required_i64.Append((r * 7919) % 100003).ok());
    EXPECT_TRUE(
        required_s.Append(r % 9 == 0 ? std::string() : "req-" + std::to_string(r % 61)).ok());
    EXPECT_TRUE((null(3) ? event_date.AppendNull()
                         : event_date.Append(static_cast<uint16_t>(15000 + (r % 300))))
                    .ok());
  }
  const auto finish = [](auto& builder) { return builder.Finish().ValueOrDie(); };
  return arrow::Table::Make(
      arrow::schema({arrow::field("i16", arrow::int16()), arrow::field("i32", arrow::int32()),
                     arrow::field("u16", arrow::uint16()), arrow::field("i64", arrow::int64()),
                     arrow::field("f32", arrow::float32()), arrow::field("f64", arrow::float64()),
                     arrow::field("s", arrow::utf8()), arrow::field("b", arrow::binary()),
                     arrow::field("d", arrow::date32()), arrow::field("days", arrow::int32()),
                     arrow::field("ri64", arrow::int64(), /*nullable=*/false),
                     arrow::field("rs", arrow::utf8(), /*nullable=*/false),
                     arrow::field("ed", arrow::uint16())}),
      {finish(i16), finish(i32), finish(u16), finish(i64), finish(f32), finish(f64), finish(utf8),
       finish(bin), finish(date), finish(days), finish(required_i64), finish(required_s),
       finish(event_date)});
}

enum class Encoding : std::uint8_t { kDictionary, kPlain, kDictionaryFallback };

class ParquetFilterTest : public ::testing::TestWithParam<Encoding> {
 protected:
  void SetUp() override {
    const auto* info = ::testing::UnitTest::GetInstance()->current_test_info();
    std::string name = info->name();
    for (char& c : name) {
      if (c == '/') {
        c = '_';
      }
    }
    dir_ = fs::path(::testing::TempDir()) / "antb1_io_filter" / name;
    fs::remove_all(dir_);
    fs::create_directories(dir_);
  }
  void TearDown() override { fs::remove_all(dir_); }

  // The table in row groups of 1100 rows and data pages of about 1 KiB.
  std::string Write(Encoding encoding) {
    const std::string path = (dir_ / "t.parquet").string();
    auto out = arrow::io::FileOutputStream::Open(path).ValueOrDie();
    parquet::WriterProperties::Builder props;
    props.data_pagesize(1024)->write_batch_size(64);
    if (encoding == Encoding::kPlain) {
      props.disable_dictionary();
    } else if (encoding == Encoding::kDictionaryFallback) {
      props.dictionary_pagesize_limit(256);
    }
    EXPECT_TRUE(parquet::arrow::WriteTable(*MakeTable(), arrow::default_memory_pool(), out, 1100,
                                           props.build())
                    .ok());
    EXPECT_TRUE(out->Close().ok());
    return path;
  }

  static std::shared_ptr<ParquetTable> Open(const std::string& path) {
    ParquetTableOptions options;
    options.overrides.push_back({.column = "days", .type = plan::LogicalType::kDate});
    options.overrides.push_back({.column = "ed", .type = plan::LogicalType::kDate});
    auto table = ParquetTable::Open({path}, options);
    EXPECT_TRUE(table.ok()) << table.status().ToString();
    return *table;
  }

  // Every batch of a reader, combined; the batches' sizes checked against `batch_size`.
  static std::shared_ptr<arrow::Table> Drain(arrow::RecordBatchReader& reader, int64_t batch_size) {
    arrow::RecordBatchVector batches;
    while (true) {
      std::shared_ptr<arrow::RecordBatch> batch;
      const arrow::Status status = reader.ReadNext(&batch);
      EXPECT_TRUE(status.ok()) << status.ToString();
      if (!status.ok() || batch == nullptr) {
        break;
      }
      EXPECT_GT(batch->num_rows(), 0);
      EXPECT_LE(batch->num_rows(), batch_size);
      batches.push_back(std::move(batch));
    }
    return arrow::Table::FromRecordBatches(reader.schema(), batches).ValueOrDie();
  }

  fs::path dir_;
};

// The rows of `all` (an unfiltered scan) that pass `predicates` on `columns`.
std::shared_ptr<arrow::Table> Expected(const arrow::Table& all, const std::vector<int>& columns,
                                       const std::vector<Predicate>& predicates) {
  const auto combined = all.CombineChunksToBatch().ValueOrDie();
  arrow::BooleanBuilder mask;
  for (int64_t r = 0; r < combined->num_rows(); ++r) {
    bool pass = true;
    for (std::size_t k = 0; k < columns.size(); ++k) {
      pass = pass && predicates[k](TestFilter::ValueOf(*combined->column(columns[k]), r));
    }
    EXPECT_TRUE(mask.Append(pass).ok());
  }
  const auto filter = mask.Finish().ValueOrDie();
  arrow::ArrayVector arrays;
  int64_t rows = 0;
  for (const auto& column : combined->columns()) {
    // A filter by hand: the rows whose mask is true.
    std::vector<int64_t> keep;
    const auto& m = static_cast<const arrow::BooleanArray&>(*filter);
    for (int64_t r = 0; r < m.length(); ++r) {
      if (m.Value(r)) {
        keep.push_back(r);
      }
    }
    rows = static_cast<int64_t>(keep.size());
    std::unique_ptr<arrow::ArrayBuilder> builder;
    EXPECT_TRUE(arrow::MakeBuilder(arrow::default_memory_pool(), column->type(), &builder).ok());
    for (const int64_t r : keep) {
      EXPECT_TRUE(builder->AppendArraySlice(*column->data(), r, 1).ok());
    }
    arrays.push_back(builder->Finish().ValueOrDie());
  }
  return arrow::Table::Make(all.schema(), arrays, rows);
}

// `all` with one more column, `position`: 0, 1, ... (the rows' positions in the part).
std::shared_ptr<arrow::Table> WithPositions(const arrow::Table& all) {
  arrow::Int64Builder positions;
  for (int64_t r = 0; r < all.num_rows(); ++r) {
    EXPECT_TRUE(positions.Append(r).ok());
  }
  return all
      .AddColumn(all.num_columns(), arrow::field("position", arrow::int64(), /*nullable=*/false),
                 std::make_shared<arrow::ChunkedArray>(positions.Finish().ValueOrDie()))
      .ValueOrDie();
}

struct Case {
  std::string name;
  std::vector<int> columns;  // positions in the scanned fields
  std::vector<Predicate> predicates;
};

std::vector<Case> Cases() {
  const auto not_null = [](const Value& v) { return !v.null; };
  const auto contains = [](std::string_view needle) {
    return [needle](const Value& v) { return !v.null && v.text.contains(needle); };
  };
  return {
      {.name = "keep_all", .columns = {0}, .predicates = {[](const Value&) { return true; }}},
      {.name = "keep_none", .columns = {6}, .predicates = {[](const Value&) { return false; }}},
      {.name = "string_contains", .columns = {6}, .predicates = {contains("-1")}},
      {.name = "string_null", .columns = {6}, .predicates = {[](const Value& v) {
                                                return v.null;
                                              }}},
      {.name = "long_strings", .columns = {6}, .predicates = {[](const Value& v) {
                                                 return !v.null && v.text.size() > 100;
                                               }}},
      {.name = "empty_strings", .columns = {6}, .predicates = {[](const Value& v) {
                                                  return !v.null && v.text.empty();
                                                }}},
      {.name = "integer_mod", .columns = {1}, .predicates = {[](const Value& v) {
                                                return !v.null && v.integer % 3 == 0;
                                              }}},
      {.name = "int16_and_binary",
       .columns = {0, 7},
       .predicates = {[](const Value& v) { return !v.null && v.integer > 0; },
                      [](const Value& v) { return !v.null && v.text == "b5"; }}},
      {.name = "two_strings",
       .columns = {6, 7},
       .predicates = {[](const Value& v) { return !v.null && v.text.starts_with("row-1"); },
                      not_null}},
      {.name = "date_and_double",
       .columns = {8, 5},
       .predicates = {[](const Value& v) { return !v.null && v.integer % 2 == 0; },
                      [](const Value& v) { return !v.null && v.real < -100; }}},
      {.name = "float_widened", .columns = {4}, .predicates = {[](const Value& v) {
                                                  return !v.null && v.real > 500.25;
                                                }}},
      {.name = "uint16_and_override",
       .columns = {2, 9},
       .predicates = {[](const Value& v) { return !v.null && v.integer > 30000; }, not_null}},
      {.name = "int64", .columns = {3}, .predicates = {[](const Value& v) {
                                          return !v.null && v.integer % 7 == 1;
                                        }}},
      {.name = "required_int64", .columns = {10}, .predicates = {[](const Value& v) {
                                                    return !v.null && v.integer % 5 == 2;
                                                  }}},
      {.name = "required_string", .columns = {11}, .predicates = {[](const Value& v) {
                                                     return !v.null && v.text.ends_with('1');
                                                   }}},
      {.name = "required_and_nullable",
       .columns = {11, 6},
       .predicates = {[](const Value& v) { return !v.null && !v.text.empty(); }, not_null}},
      {.name = "usmallint_as_date", .columns = {12}, .predicates = {[](const Value& v) {
                                                       return !v.null && v.integer % 3 == 0;
                                                     }}},
  };
}

TEST_P(ParquetFilterTest, ReturnsTheRowsThatPassAsAScanWithoutAFilter) {
  const auto table = Open(Write(GetParam()));
  const std::vector<int> fields = {0, 1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12};
  ASSERT_TRUE(table->supports_scan_filter(fields));
  ASSERT_GE(table->num_parts(), 3);
  for (const Case& c : Cases()) {
    for (const int64_t batch_size : {int64_t{1}, int64_t{7}, int64_t{1000}, int64_t{65536}}) {
      if (batch_size == 1 && c.name != "string_contains" && c.name != "date_and_double") {
        continue;  // one row a batch is slow: a few cases are enough
      }
      for (int64_t part = 0; part < table->num_parts(); ++part) {
        auto plain = table->ScanPart(part, fields, batch_size);
        ASSERT_TRUE(plain.ok()) << plain.status().ToString();
        const auto all = Drain(**plain, batch_size);
        auto filter = std::make_shared<TestFilter>(c.columns, c.predicates);
        auto filtered =
            table->ScanPart(part, fields, batch_size, arrow::default_memory_pool(), filter);
        ASSERT_TRUE(filtered.ok()) << filtered.status().ToString();
        const auto got = Drain(**filtered, batch_size);
        const auto expected = Expected(*all, c.columns, c.predicates);
        ASSERT_TRUE(got->schema()->Equals(*all->schema()));
        EXPECT_TRUE(got->Equals(*expected))
            << c.name << " batch " << batch_size << " part " << part << ": " << got->num_rows()
            << " rows, expected " << expected->num_rows();
        // With positions: the same rows, and each one's position in the part.
        auto positioned = table->ScanPart(part, fields, batch_size, arrow::default_memory_pool(),
                                          filter, /*positions=*/true);
        ASSERT_TRUE(positioned.ok()) << positioned.status().ToString();
        const auto got_positions = Drain(**positioned, batch_size);
        const auto numbered = WithPositions(*all);
        const auto expected_positions = Expected(*numbered, c.columns, c.predicates);
        ASSERT_TRUE(got_positions->schema()->Equals(*numbered->schema()))
            << got_positions->schema()->ToString();
        EXPECT_TRUE(got_positions->Equals(*expected_positions))
            << c.name << " with positions, batch " << batch_size << " part " << part;
      }
    }
  }
}

TEST_P(ParquetFilterTest, DeclinedSampleReturnsTheKeyAsPayloadAcrossEmptyBatches) {
  class SampleFilter final : public plan::SampledScanFilter {
   public:
    SampleFilter(std::shared_ptr<arrow::Array> prefix, bool accept,
                 std::vector<Predicate> predicates)
        : prefix_(std::move(prefix)), accept_(accept), filter_({2, 0}, std::move(predicates)) {}

    const std::vector<int>& columns() const override { return filter_.columns(); }
    int64_t sample_rows() const override { return prefix_->length(); }
    bool UseLastColumn(const arrow::Array& sample) const override {
      ++samples_;
      EXPECT_TRUE(sample.Equals(*prefix_));
      return accept_;
    }
    int samples() const { return samples_.load(); }
    arrow::Status Apply(int column, const plan::ScanValues& values, int64_t offset,
                        std::uint8_t* selected) const override {
      if (column == 1 && !accept_) {
        return arrow::Status::Invalid("a declined key must be read as payload");
      }
      return filter_.Apply(column, values, offset, selected);
    }

   private:
    std::shared_ptr<arrow::Array> prefix_;
    bool accept_;
    TestFilter filter_;
    mutable std::atomic<int> samples_{0};
  };

  // The date predicate selects rows on both sides of the sample boundary, skips several
  // batches, then selects again. In part 1 the very first batch is empty, so the reader
  // must skip just the remainder of the sampled key. Both key widths have NULLs.
  constexpr int64_t kBatch = 64;
  const Predicate date = [](const Value& v) { return !v.null && v.integer < 19025; };
  const Predicate key = [](const Value& v) { return !v.null && v.integer % 2 == 0; };
  const auto table = Open(Write(GetParam()));
  for (const int field : {1, 3}) {
    const std::vector<int> fields{field, 7, 8};
    for (int64_t part = 0; part < table->num_parts(); ++part) {
      auto plain = table->ScanPart(part, fields, kBatch).ValueOrDie();
      const auto all = Drain(*plain, kBatch);
      const auto prefix = all->column(0)->chunk(0)->Slice(0, 9);
      for (const bool accept : {false, true}) {
        SCOPED_TRACE(std::format("key field {}, part {}, accept {}", field, part, accept));
        auto filter =
            std::make_shared<SampleFilter>(prefix, accept, std::vector<Predicate>{date, key});
        auto reader = table->ScanPart(part, fields, kBatch, arrow::default_memory_pool(), filter);
        ASSERT_TRUE(reader.ok()) << reader.status();
        const auto got = Drain(**reader, kBatch);
        EXPECT_EQ(filter->samples(), 1);
        const auto expected =
            accept ? Expected(*all, {2, 0}, {date, key}) : Expected(*all, {2}, {date});
        EXPECT_TRUE(got->Equals(*expected));
      }
    }
  }
}

TEST_P(ParquetFilterTest, AppendsMappedValuesInSelectedRowOrder) {
  class Mapper final : public plan::ScanFilter {
   public:
    const std::vector<int>& columns() const override { return columns_; }
    std::shared_ptr<arrow::Field> mapped_field() const override {
      return arrow::field("mapped", arrow::int64(), false);
    }
    arrow::Status Apply(int /*column*/, const plan::ScanValues& /*values*/, int64_t /*offset*/,
                        std::uint8_t* /*selected*/) const override {
      return arrow::Status::Invalid("expected the mapped path");
    }
    arrow::Result<std::shared_ptr<arrow::Array>> Map(const plan::ScanValues& values,
                                                     std::uint8_t* selected,
                                                     arrow::MemoryPool* pool) const override {
      const auto& keys = static_cast<const arrow::Int64Array&>(*values.array);
      arrow::Int64Builder mapped(pool);
      for (int64_t row = 0; row < keys.length(); ++row) {
        if (keys.IsNull(row) || keys.Value(row) % 3 != 0) {
          arrow::bit_util::ClearBit(selected, row);
        } else {
          ARROW_RETURN_NOT_OK(mapped.Append(keys.Value(row) / 3));
        }
      }
      return mapped.Finish();
    }

   private:
    std::vector<int> columns_{1};
  };
  const auto table = Open(Write(GetParam()));
  const std::vector<int> fields{7, 3};
  constexpr int64_t kBatchSize = 7;
  auto plain = table->ScanPart(0, fields, kBatchSize);
  ASSERT_TRUE(plain.ok()) << plain.status();
  const auto expected =
      Expected(*Drain(**plain, kBatchSize), {1},
               {[](const Value& value) { return !value.null && value.integer % 3 == 0; }});
  ASSERT_GT(expected->num_rows(), 0);
  TraceRecorder sink;
  plan::PlannerTrace trace(sink, {.rule = "read_strategy"});
  trace.Start();
  const auto traced = table->WithTrace(std::make_shared<plan::StorageTrace>(trace, 1));
  auto routed = traced->ScanPart(0, fields, kBatchSize, arrow::default_memory_pool(),
                                 std::make_shared<Mapper>(), false, 1);
  ASSERT_TRUE(routed.ok()) << routed.status();
  const auto got = Drain(**routed, kBatchSize);
  trace.Finish(true);
  const auto* strategy = sink.Find("read_strategy", "map_values");
  ASSERT_NE(strategy, nullptr);
  EXPECT_EQ(Fact(*strategy, "mapped"), 1);
  EXPECT_EQ(Fact(*strategy, "payload_columns"), 1);
  EXPECT_EQ(sink.Find("dictionary"), nullptr);
  ASSERT_EQ(got->num_columns(), 2);
  EXPECT_TRUE(got->column(0)->Equals(*expected->column(0)));
  arrow::Int64Builder values;
  for (const auto& chunk : expected->column(1)->chunks()) {
    const auto& keys = static_cast<const arrow::Int64Array&>(*chunk);
    for (int64_t i = 0; i < keys.length(); ++i) {
      ASSERT_TRUE(values.Append(keys.Value(i) / 3).ok());
    }
  }
  EXPECT_TRUE(got->column(1)->Equals(arrow::ChunkedArray(values.Finish().ValueOrDie())));
}

TEST_P(ParquetFilterTest, TracesDictionaryAndPredicateFirstBatches) {
  TraceRecorder sink;
  plan::PlannerTrace trace(sink);
  trace.Start();
  const auto table =
      Open(Write(GetParam()))->WithTrace(std::make_shared<plan::StorageTrace>(trace, 1));
  // The increasing integer column is negative through the first batch. Only the second batch
  // reads the string payload and emits positions. The integer column never reaches the output.
  constexpr int64_t kBatchSize = 550;
  const auto positive = [](const Value& v) { return !v.null && v.integer > 0; };
  auto filter = std::make_shared<TestFilter>(std::vector<int>{1}, std::vector<Predicate>{positive});
  auto reader = table->ScanPart(0, {6, 1}, kBatchSize, arrow::default_memory_pool(), filter,
                                /*positions=*/true, /*returned=*/1);
  ASSERT_TRUE(reader.ok()) << reader.status();
  const auto rows = Drain(**reader, kBatchSize);
  EXPECT_GT(rows->num_rows(), 0);
  EXPECT_EQ(rows->num_columns(), 2);
  // A filter alone has no payload to skip when the first batch loses all its rows.
  filter = std::make_shared<TestFilter>(std::vector<int>{0}, std::vector<Predicate>{positive});
  auto only = table->ScanPart(0, {1}, kBatchSize, arrow::default_memory_pool(), filter);
  ASSERT_TRUE(only.ok()) << only.status();
  EXPECT_EQ(Drain(**only, kBatchSize)->num_rows(), rows->num_rows());
  trace.Finish(true);

  const bool dictionary = GetParam() == Encoding::kDictionary;
  const auto* choice = sink.Find("dictionary", dictionary ? "arrow_exposed" : "plain_required");
  ASSERT_NE(choice, nullptr);
  EXPECT_EQ(choice->outcome,
            dictionary ? plan::TraceOutcome::kApplied : plan::TraceOutcome::kRejected);
  EXPECT_EQ(Fact(*choice, "leaf"), 6);
  EXPECT_EQ(Fact(*choice, "part"), 0);
  EXPECT_NE(sink.Find("dictionary", "fixed_width"), nullptr);
  const auto* output = sink.Find("projection", "filtered_output");
  const auto* hidden = sink.Find("projection", "predicate_only");
  ASSERT_NE(output, nullptr);
  ASSERT_NE(hidden, nullptr);
  EXPECT_EQ(Fact(*output, "field"), 6);
  EXPECT_EQ(Fact(*hidden, "field"), 1);
  const auto* skipped = sink.Find("read_strategy", "skip_payload");
  ASSERT_NE(skipped, nullptr);
  EXPECT_EQ(Fact(*skipped, "filter_columns"), 1);
  EXPECT_EQ(Fact(*skipped, "returned_columns"), 1);
  EXPECT_EQ(Fact(*skipped, "payload_columns"), 1);
  EXPECT_EQ(Fact(*skipped, "positions"), 1);
  EXPECT_NE(sink.Find("read_strategy", "emit_positions"), nullptr);
  const auto* empty = sink.Find("read_strategy", "no_matches");
  ASSERT_NE(empty, nullptr);
  EXPECT_EQ(Fact(*empty, "payload_columns"), 0);
  EXPECT_NE(sink.Find("read_strategy", "predicate_first"), nullptr);
}

// Which read a string column takes, per encoding (ADR 0020). The three cases above compare the
// filtered scan against the unfiltered one for every encoding, so the dictionary read is already
// checked to ANSWER the same; what this adds is that it happens at all -- without it the read
// could stop being taken and every case would still pass, just slower.
//
// Arrow grants the dictionary only for a chunk it can prove is fully dictionary-encoded, from the
// optional encoding_stats metadata: so a dictionary-encoded file written by Arrow gets it, a
// plain-encoded one does not, and one whose writer fell back to plain partway does not either --
// which is the case that would otherwise throw, since ReadBatchWithDictionary refuses a plain page
// rather than degrading.
TEST_P(ParquetFilterTest, AStringColumnTakesTheDictionaryReadWhenArrowGrantsIt) {
  const auto table = Open(Write(GetParam()));
  const std::vector<int> fields = {0, 1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12};
  // Column 6 of the scan is the VARCHAR one the string cases read.
  const std::vector<Case> cases = Cases();  // held: find_if over a temporary dangles
  const auto found =
      std::ranges::find_if(cases, [](const Case& c) { return c.name == "string_contains"; });
  ASSERT_NE(found, cases.end());
  const Case& text = *found;
  auto filter = std::make_shared<TestFilter>(text.columns, text.predicates);
  auto filtered = table->ScanPart(0, fields, 1000, arrow::default_memory_pool(), filter);
  ASSERT_TRUE(filtered.ok()) << filtered.status().ToString();
  const auto rows = Drain(**filtered, 1000);
  ASSERT_NE(rows, nullptr);
  EXPECT_TRUE(filter->saw_dictionary() || filter->saw_views()) << "the filter saw no string column";
  if (GetParam() == Encoding::kDictionary) {
    EXPECT_TRUE(filter->saw_dictionary())
        << "a fully dictionary-encoded chunk was read as values, so the predicate is being asked "
           "once a row rather than once a distinct value";
    EXPECT_TRUE(filter->saw_dictionary_only());
    EXPECT_FALSE(filter->saw_views());
  } else {
    EXPECT_FALSE(filter->saw_dictionary())
        << "Arrow exposed a dictionary for a chunk with a plain data page, which "
           "ReadBatchWithDictionary cannot read";
    EXPECT_TRUE(filter->saw_views());
  }
}

// A projection in another order, a filter on a column not output first, and no column at all
// but the filter's (rows counted only through a filter column).
TEST_P(ParquetFilterTest, AnyProjection) {
  const auto table = Open(Write(GetParam()));
  const std::vector<int> fields = {7, 3, 6};
  ASSERT_TRUE(table->supports_scan_filter(fields));
  const std::vector<Predicate> predicates = {
      [](const Value& v) { return !v.null && v.text.contains('1'); }};
  for (int64_t part = 0; part < table->num_parts(); ++part) {
    const auto all = Drain(**table->ScanPart(part, fields, 500), 500);
    auto filter = std::make_shared<TestFilter>(std::vector<int>{2}, predicates);
    const auto got =
        Drain(**table->ScanPart(part, fields, 500, arrow::default_memory_pool(), filter), 500);
    EXPECT_TRUE(got->Equals(*Expected(*all, {2}, predicates)));
  }
}

INSTANTIATE_TEST_SUITE_P(Encodings, ParquetFilterTest,
                         ::testing::Values(Encoding::kDictionary, Encoding::kPlain,
                                           Encoding::kDictionaryFallback));

TEST(FilteredScanSelectionTest, CopiesContiguousMatchesAsOneRun) {
  const std::vector<int64_t> contiguous{23, 24, 25, 26};
  const std::vector<int64_t> scattered{23, 24, 26, 27};
  EXPECT_FALSE(ShouldGatherRows(contiguous, 4));
  EXPECT_TRUE(ShouldGatherRows(scattered, 4));
  EXPECT_FALSE(ShouldGatherRows(scattered, 3));  // a later filter rejected a row
  EXPECT_TRUE(ShouldGatherRows(std::vector<int64_t>{23}, 1));
  EXPECT_FALSE(ShouldGatherRows({}, 0));
}

class DictionaryPayloadTest : public ParquetFilterTest {
 protected:
  static void WriteSmallPages(const arrow::Table& source, const std::string& path) {
    auto out = arrow::io::FileOutputStream::Open(path).ValueOrDie();
    const auto props = parquet::WriterProperties::Builder()
                           .version(parquet::ParquetVersion::PARQUET_1_0)
                           ->data_pagesize(64)
                           ->write_batch_size(37)
                           ->build();
    ASSERT_TRUE(parquet::arrow::WriteTable(source, arrow::default_memory_pool(), out,
                                           source.num_rows(), props)
                    .ok());
    ASSERT_TRUE(out->Close().ok());
  }
};

TEST_F(DictionaryPayloadTest, SelectsSingleBytesAcrossPagesAndFallsBackForNullsAndOtherWidths) {
  arrow::Int32Builder key;
  arrow::BinaryBuilder bytes;
  arrow::BinaryBuilder nullable;
  arrow::BinaryBuilder mixed;
  constexpr std::string_view kBytes("a\0\xff\x80xyz", 7);
  for (int32_t row = 0; row < kRows; ++row) {
    const auto byte = kBytes.substr(static_cast<std::size_t>(row) % kBytes.size(), 1);
    ASSERT_TRUE(key.Append(row).ok());
    ASSERT_TRUE(bytes.Append(byte).ok());
    // A NULL after several all-valid pieces, followed by more all-valid pieces in the same batch.
    ASSERT_TRUE((row == 1501 ? nullable.AppendNull() : nullable.Append(byte)).ok());
    const std::string_view other = row % 2 == 0 ? "" : "ab";
    ASSERT_TRUE(mixed.Append(row % 5 == 0 ? other : byte).ok());
  }
  const auto source =
      arrow::Table::Make(arrow::schema({arrow::field("key", arrow::int32()),
                                        arrow::field("bytes", arrow::binary(), /*nullable=*/false),
                                        arrow::field("nullable", arrow::binary()),
                                        arrow::field("mixed", arrow::binary())}),
                         {key.Finish().ValueOrDie(), bytes.Finish().ValueOrDie(),
                          nullable.Finish().ValueOrDie(), mixed.Finish().ValueOrDie()});
  const auto path = (dir_ / "bytes.parquet").string();
  ASSERT_NO_FATAL_FAILURE(WriteSmallPages(*source, path));
  const auto metadata = parquet::ParquetFileReader::OpenFile(path)->metadata();
  for (const int leaf : {1, 2, 3}) {
    ASSERT_TRUE(EveryDataPageIsDictionary(*metadata->RowGroup(0)->ColumnChunk(leaf)));
  }

  // Keep whole runs, skip others, and select scattered rows including the NULL. With odd batch
  // sizes a page break can land in the middle of a selection byte.
  const std::vector<Predicate> predicates = {
      [](const Value& v) { return v.integer < 200 || (v.integer >= 1000 && v.integer % 3 != 0); }};
  const auto expected = Expected(*source, {0}, predicates);
  const auto table = ParquetTable::Open({path}).ValueOrDie();
  for (const int64_t batch : {int64_t{17}, int64_t{1009}, kRows}) {
    auto filter = std::make_shared<TestFilter>(std::vector<int>{0}, predicates);
    auto reader =
        table->ScanPart(0, {0, 1, 2, 3}, batch, arrow::default_memory_pool(), filter).ValueOrDie();
    const auto got = Drain(*reader, batch);
    ASSERT_TRUE(got->ValidateFull().ok());
    EXPECT_TRUE(got->Equals(*expected)) << "batch " << batch;
  }
}

TEST_F(DictionaryPayloadTest, RejectsInvalidDictionaryIndexBeforeFiltering) {
  arrow::BinaryBuilder tag;
  ASSERT_TRUE(tag.AppendValues({"a", "b", "c", "a", "a", "b", "c", "a"}).ok());
  const auto source =
      arrow::Table::Make(arrow::schema({arrow::field("tag", arrow::binary(), /*nullable=*/false)}),
                         {tag.Finish().ValueOrDie()});
  const auto path = (dir_ / "bad_index.parquet").string();
  ASSERT_NO_FATAL_FAILURE(WriteSmallPages(*source, path));
  {
    // Eight values in one bit-packed group. The last byte contains four two-bit indices.
    // Set them to 3, just past the three dictionary entries, leaving the page header intact.
    const auto metadata = parquet::ParquetFileReader::OpenFile(path)->metadata();
    const auto group = metadata->RowGroup(0);
    const auto chunk = group->ColumnChunk(0);
    ASSERT_TRUE(EveryDataPageIsDictionary(*chunk));
    ASSERT_EQ(chunk->compression(), parquet::Compression::UNCOMPRESSED);
    std::fstream file(path, std::ios::in | std::ios::out | std::ios::binary);
    file.seekp(chunk->dictionary_page_offset() + chunk->total_compressed_size() - 1);
    file.put('\xFF');
    file.close();
    ASSERT_TRUE(file.good());
  }
  const auto table = ParquetTable::Open({path}).ValueOrDie();
  auto filter = std::make_shared<TestFilter>(
      std::vector<int>{0}, std::vector<Predicate>{[](const Value&) { return true; }});
  filter->Fail();  // If the invalid index reaches the predicate, it returns Invalid instead.
  auto reader = table->ScanPart(0, {0}, 8, arrow::default_memory_pool(), filter).ValueOrDie();
  std::shared_ptr<arrow::RecordBatch> batch;
  const auto status = reader->ReadNext(&batch);
  EXPECT_TRUE(status.IsIOError()) << status;
}

TEST_F(DictionaryPayloadTest, ReturnsSparseDictionaryMatchesAcrossPagesAndLaterPredicates) {
  arrow::Date32Builder day;
  arrow::BinaryBuilder tag;
  arrow::Int64Builder id;
  for (int32_t row = 0; row < kRows; ++row) {
    ASSERT_TRUE(day.Append(19000 + row).ok());  // optional, all present
    ASSERT_TRUE(id.Append(10000000000LL + row).ok());
    const std::string text = row % 67 == 0 ? "" : "tag-" + std::to_string(row % 29);
    ASSERT_TRUE((row == 1501 ? tag.AppendNull() : tag.Append(text)).ok());
  }
  const auto source = arrow::Table::Make(
      arrow::schema({arrow::field("day", arrow::date32()), arrow::field("tag", arrow::binary()),
                     arrow::field("id", arrow::int64(), /*nullable=*/false)}),
      {day.Finish().ValueOrDie(), tag.Finish().ValueOrDie(), id.Finish().ValueOrDie()});
  const auto path = (dir_ / "tags.parquet").string();
  ASSERT_NO_FATAL_FAILURE(WriteSmallPages(*source, path));
  const auto table = ParquetTable::Open({path}).ValueOrDie();
  const auto numbered = WithPositions(*source);
  const auto odd = [](const Value& v) { return v.integer % 2 == 1; };
  const auto match = [](const Value& v) { return v.null || v.text.empty() || v.text == "tag-3"; };
  const auto range = [](const Value& v) { return v.integer >= 19400 && v.integer < 19520; };
  // With the string predicate last, its survivors also select the fixed-width columns.
  // With it first, the later predicate removes some of those rows, including on later pages.
  const std::vector<Case> cases = {
      {.name = "contiguous",
       .columns = {0, 1},
       .predicates = {range, [](const Value&) { return true; }}},
      {.name = "day_then_tag", .columns = {0, 1}, .predicates = {odd, match}},
      {.name = "id_then_tag", .columns = {2, 1}, .predicates = {odd, match}},
      {.name = "tag_then_day", .columns = {1, 0}, .predicates = {match, odd}}};
  for (const Case& c : cases) {
    SCOPED_TRACE(c.name);
    const auto expected = Expected(*numbered, c.columns, c.predicates);
    for (const int64_t batch : {int64_t{1009}, kRows}) {
      auto filter = std::make_shared<TestFilter>(c.columns, c.predicates);
      auto reader = table->ScanPart(0, {0, 1, 2}, batch, arrow::default_memory_pool(), filter,
                                    /*positions=*/true);
      ASSERT_TRUE(reader.ok()) << reader.status();
      const auto got = Drain(**reader, batch);
      EXPECT_TRUE(filter->saw_dictionary_only());
      ASSERT_TRUE(got->ValidateFull().ok());
      EXPECT_TRUE(got->Equals(*expected)) << "batch " << batch;
    }
  }
}

class SnappyScanTest : public ParquetFilterTest {
 protected:
  // Both chunks exceed 64 KiB and span multiple pages. Keep the source arrays as the oracle
  // so a decoder error shared by the two scan paths cannot pass unnoticed.
  static std::shared_ptr<arrow::Table> WriteNumbers(const std::string& path,
                                                    parquet::ParquetDataPageVersion version) {
    arrow::Int64Builder key;
    arrow::Int64Builder payload;
    for (int32_t row = 0; row < 32789; ++row) {
      EXPECT_TRUE(key.Append(row).ok());
      EXPECT_TRUE((row % 7 == 0 ? payload.AppendNull() : payload.Append(-row)).ok());
    }
    const auto source =
        arrow::Table::Make(arrow::schema({arrow::field("key", arrow::int64(), /*nullable=*/false),
                                          arrow::field("payload", arrow::int64())}),
                           {key.Finish().ValueOrDie(), payload.Finish().ValueOrDie()});
    const auto props = parquet::WriterProperties::Builder()
                           .disable_dictionary()
                           ->compression(parquet::Compression::SNAPPY)
                           ->data_page_version(version)
                           ->enable_write_page_index()
                           ->data_pagesize(int64_t{64} * 1024)
                           ->build();
    auto out = arrow::io::FileOutputStream::Open(path).ValueOrDie();
    const auto status = parquet::arrow::WriteTable(*source, arrow::default_memory_pool(), out,
                                                   source->num_rows(), props);
    EXPECT_TRUE(status.ok()) << status.ToString();
    EXPECT_TRUE(out->Close().ok());
    return source;
  }
};

TEST_F(SnappyScanTest, ReadsAcrossPagesAndSkipsRejectedBatches) {
  // The initial empty batches force payload skips. Neither page breaks nor the first match
  // line up with a batch boundary. V2 stores definition levels outside the compressed values.
  constexpr int64_t kBatch = 1009;
  const std::vector<Predicate> predicates = {
      [](const Value& v) { return v.integer >= 20000 && v.integer % 3 == 0; }};
  for (const auto version :
       {parquet::ParquetDataPageVersion::V1, parquet::ParquetDataPageVersion::V2}) {
    SCOPED_TRACE(version == parquet::ParquetDataPageVersion::V1 ? "V1" : "V2");
    const auto path = (dir_ / "numbers.parquet").string();
    const auto source = WriteNumbers(path, version);
    const auto table = ParquetTable::Open({path}).ValueOrDie();
    auto plain = table->ScanPart(0, {0, 1}, kBatch).ValueOrDie();
    EXPECT_TRUE(Drain(*plain, kBatch)->Equals(*source));
    auto filter = std::make_shared<TestFilter>(std::vector<int>{0}, predicates);
    auto filtered =
        table->ScanPart(0, {0, 1}, kBatch, arrow::default_memory_pool(), filter).ValueOrDie();
    EXPECT_TRUE(Drain(*filtered, kBatch)->Equals(*Expected(*source, {0}, predicates)));
  }
}

TEST_F(SnappyScanTest, RejectsInconsistentUncompressedLength) {
  const auto path = (dir_ / "corrupt.parquet").string();
  WriteNumbers(path, parquet::ParquetDataPageVersion::V1);
  {
    // Let Parquet consume the header but return the raw Snappy block. Change only the block's
    // length prefix, leaving the Parquet header, file size and footer intact.
    const auto metadata = parquet::ParquetFileReader::OpenFile(path)->metadata();
    const auto group = metadata->RowGroup(0);
    const auto chunk = group->ColumnChunk(0);
    ASSERT_EQ(chunk->compression(), parquet::Compression::SNAPPY);
    ASSERT_FALSE(chunk->has_dictionary_page());
    const auto start = chunk->data_page_offset();
    parquet::ReaderProperties props;
    auto stream = props.GetStream(arrow::io::ReadableFile::Open(path).ValueOrDie(), start,
                                  chunk->total_compressed_size());
    auto pages =
        parquet::PageReader::Open(stream, chunk->num_values(), parquet::Compression::UNCOMPRESSED,
                                  props, *metadata->schema()->Column(0));
    const auto page = pages->NextPage();
    ASSERT_NE(page, nullptr);
    ASSERT_GT(page->size(), 0);
    const auto end = stream->Tell().ValueOrDie();
    ASSERT_LT(end, chunk->total_compressed_size());
    std::fstream file(path, std::ios::in | std::ios::out | std::ios::binary);
    file.seekp(start + end - page->size());
    file.put(static_cast<char>(page->data()[0] ^ 1U));
    file.close();
    ASSERT_TRUE(file.good());

    // The block and page already disagree. Reject the page before charging
    // the query pool for a buffer of the size claimed by the page header.
    const auto input = arrow::io::ReadableFile::Open(path).ValueOrDie();
    const auto bytes = input->ReadAt(start, chunk->total_compressed_size()).ValueOrDie();
    arrow::ProxyMemoryPool pool(arrow::default_memory_pool());
    SnappyPages corrupt(bytes, chunk->num_values(), parquet::ReaderProperties(&pool),
                        *metadata->schema()->Column(0));
    EXPECT_THROW(corrupt.NextPage(), parquet::ParquetException);
    EXPECT_EQ(pool.total_bytes_allocated(), 0);
  }
  const auto table = ParquetTable::Open({path}).ValueOrDie();
  auto filter = std::make_shared<TestFilter>(
      std::vector<int>{0}, std::vector<Predicate>{[](const Value&) { return true; }});
  for (const bool filtered : {false, true}) {
    auto reader =
        table->ScanPart(0, {0}, 1009, arrow::default_memory_pool(), filtered ? filter : nullptr)
            .ValueOrDie();
    std::shared_ptr<arrow::RecordBatch> batch;
    const auto status = reader->ReadNext(&batch);
    EXPECT_TRUE(status.IsIOError()) << status.ToString();
    EXPECT_TRUE(status.message().contains("Corrupt snappy compressed data")) << status.ToString();
    EXPECT_TRUE(status.message().contains("corrupt.parquet")) << status.ToString();
  }
}

class ParquetFilterErrorsTest : public ParquetFilterTest {};

TEST_F(ParquetFilterErrorsTest, UnsupportedColumnsAndBadRequests) {
  // A BOOLEAN and a TIMESTAMP column: not read by the filtered path.
  const std::string path = (dir_ / "other.parquet").string();
  arrow::BooleanBuilder flag;
  arrow::TimestampBuilder ts(arrow::timestamp(arrow::TimeUnit::MICRO),
                             arrow::default_memory_pool());
  arrow::Int64Builder n;
  for (int i = 0; i < 10; ++i) {
    ASSERT_TRUE(flag.Append(i % 2 == 0).ok());
    ASSERT_TRUE(ts.Append(i).ok());
    ASSERT_TRUE(n.Append(i).ok());
  }
  const auto t = arrow::Table::Make(
      arrow::schema({arrow::field("flag", arrow::boolean()),
                     arrow::field("ts", arrow::timestamp(arrow::TimeUnit::MICRO)),
                     arrow::field("n", arrow::int64())}),
      {flag.Finish().ValueOrDie(), ts.Finish().ValueOrDie(), n.Finish().ValueOrDie()});
  auto out = arrow::io::FileOutputStream::Open(path).ValueOrDie();
  ASSERT_TRUE(parquet::arrow::WriteTable(*t, arrow::default_memory_pool(), out, 10).ok());
  ASSERT_TRUE(out->Close().ok());
  auto table = ParquetTable::Open({path});
  ASSERT_TRUE(table.ok());
  EXPECT_FALSE((*table)->supports_scan_filter({0}));
  EXPECT_FALSE((*table)->supports_scan_filter({1}));
  EXPECT_TRUE((*table)->supports_scan_filter({2}));
  EXPECT_FALSE((*table)->supports_scan_filter({2, 7}));
  auto filter = std::make_shared<TestFilter>(
      std::vector<int>{0}, std::vector<Predicate>{[](const Value&) { return true; }});
  EXPECT_TRUE((*table)
                  ->ScanPart(0, {0}, 10, arrow::default_memory_pool(), filter)
                  .status()
                  .IsNotImplemented());
  EXPECT_TRUE(
      (*table)->ScanPart(5, {2}, 10, arrow::default_memory_pool(), filter).status().IsInvalid());
  EXPECT_TRUE(
      (*table)->ScanPart(0, {2}, 0, arrow::default_memory_pool(), filter).status().IsInvalid());
  EXPECT_TRUE((*table)
                  ->ScanPart(0, {2}, 10, arrow::default_memory_pool(), nullptr, /*positions=*/true)
                  .status()
                  .IsInvalid())
      << "positions without a filter";
  auto beyond = std::make_shared<TestFilter>(
      std::vector<int>{3}, std::vector<Predicate>{[](const Value&) { return true; }});
  EXPECT_TRUE(
      (*table)->ScanPart(0, {2}, 10, arrow::default_memory_pool(), beyond).status().IsInvalid());
}

// The proof that lets a chunk be read as dictionary indices where Arrow's own door declines
// (ADR 0020). It reads the REQUIRED `encodings`, and only a v1 dictionary page proves anything --
// the four writer shapes below are the whole of the reasoning, and three of them must decline.
//
// The point of the two doors is that they do not overlap, so each case asserts BOTH: what Arrow
// grants from the optional `encoding_stats` and what the metadata proves without it.
TEST_F(ParquetFilterErrorsTest, EveryDataPageIsDictionaryProvesWhatArrowsDoorCannot) {
  // Two tables: one whose column has four distinct values, so its dictionary never outgrows a
  // page, and one whose every value is distinct, which forces a writer to fall back to plain
  // pages once the dictionary fills. Which table a case uses is what makes it that case.
  const auto table_of = [](bool distinct) {
    arrow::StringBuilder s;
    arrow::Int64Builder n;
    for (int i = 0; i < 2000; ++i) {
      EXPECT_TRUE(
          s.Append(distinct ? "value-" + std::to_string(i) : "v" + std::to_string(i % 4)).ok());
      EXPECT_TRUE(n.Append(i).ok());
    }
    return arrow::Table::Make(
        arrow::schema({arrow::field("s", arrow::utf8()), arrow::field("n", arrow::int64())}),
        {s.Finish().ValueOrDie(), n.Finish().ValueOrDie()});
  };
  // Each shape with the one writer property that produces it, and what each door says.
  struct Shape {
    std::string name;
    bool v1 = false;
    bool dictionary = true;
    bool distinct = false;      // every value distinct, so the dictionary fills and falls back
    bool proof = false;         // EveryDataPageIsDictionary
    bool arrow_grants = false;  // ColumnWithExposeEncoding
  };
  const std::vector<Shape> shapes = {
      // v1 marks the dictionary page and its data pages alike, so nothing else is listed.
      {.name = "v1 dictionary", .v1 = true, .proof = true, .arrow_grants = true},
      // v2 marks the dictionary page PLAIN, which a fallback page is also marked: ambiguous, so
      // this declines and leaves it to Arrow, which has encoding_stats and grants it.
      {.name = "v2 dictionary", .proof = false, .arrow_grants = true},
      // More distinct values than a dictionary page holds: real plain data pages, and neither door
      // grants it. This is the case that makes the proof a proof rather than a guess.
      {.name = "v1 fallback", .v1 = true, .distinct = true, .proof = false},
      // No dictionary at all.
      {.name = "plain", .dictionary = false, .proof = false},
  };
  for (const Shape& c : shapes) {
    SCOPED_TRACE(c.name);
    const std::string path = (dir_ / (c.name + ".parquet")).string();
    parquet::WriterProperties::Builder props;
    props.data_pagesize(1024)->write_batch_size(64);
    if (c.v1) {
      props.version(parquet::ParquetVersion::PARQUET_1_0);
    }
    if (!c.dictionary) {
      props.disable_dictionary();
    }
    if (c.distinct) {
      props.dictionary_pagesize_limit(64);
    }
    auto out = arrow::io::FileOutputStream::Open(path).ValueOrDie();
    ASSERT_TRUE(parquet::arrow::WriteTable(*table_of(c.distinct), arrow::default_memory_pool(), out,
                                           1000, props.build())
                    .ok());
    ASSERT_TRUE(out->Close().ok());
    auto reader = parquet::ParquetFileReader::OpenFile(path, /*memory_map=*/false);
    ASSERT_GT(reader->metadata()->num_row_groups(), 0);
    auto group = reader->RowGroup(0);
    EXPECT_EQ(EveryDataPageIsDictionary(*group->metadata()->ColumnChunk(0)), c.proof)
        << "the string column";
    EXPECT_EQ(group->ColumnWithExposeEncoding(0, parquet::ExposedEncoding::DICTIONARY)
                      ->GetExposedEncoding() == parquet::ExposedEncoding::DICTIONARY,
              c.arrow_grants)
        << "Arrow's own door";
    // Between them the two doors reach every dictionary-encoded shape this writer produces, which
    // is the claim that makes deciding it ourselves worth the code.
    EXPECT_EQ(c.proof || c.arrow_grants, c.dictionary && !c.distinct);
    // The proof knows nothing about types -- a numeric chunk can satisfy it too. What keeps this
    // off a numeric column is the caller, which asks only for a BYTE_ARRAY one.
  }
}

// A VARCHAR chunk whose every value is NULL still gets a dictionary page -- of no entries -- and
// both doors grant it. So a filter-only column can arrive with an EMPTY dictionary, which the
// filter will not use (it has nothing to test) and which therefore needs its views after all. The
// size comparison that decides this does not cover that case on its own: 0 is not greater than the
// piece's rows, so without naming it the scan would write no views, the filter would find neither
// shape, and a query that answered correctly before would fail.
TEST_F(ParquetFilterErrorsTest, AFilterOnlyColumnWhoseChunkHasAnEmptyDictionary) {
  const std::string path = (dir_ / "all_null.parquet").string();
  arrow::StringBuilder s;
  arrow::Int64Builder n;
  for (int i = 0; i < 2000; ++i) {
    ASSERT_TRUE(s.AppendNull().ok());  // every value NULL: a dictionary page of no entries
    ASSERT_TRUE(n.Append(i).ok());
  }
  const auto table = arrow::Table::Make(
      arrow::schema({arrow::field("s", arrow::utf8()), arrow::field("n", arrow::int64())}),
      {s.Finish().ValueOrDie(), n.Finish().ValueOrDie()});
  auto out = arrow::io::FileOutputStream::Open(path).ValueOrDie();
  parquet::WriterProperties::Builder props;
  props.data_pagesize(1024)->write_batch_size(64)->version(parquet::ParquetVersion::PARQUET_1_0);
  ASSERT_TRUE(
      parquet::arrow::WriteTable(*table, arrow::default_memory_pool(), out, 1000, props.build())
          .ok());
  ASSERT_TRUE(out->Close().ok());
  {
    auto reader = parquet::ParquetFileReader::OpenFile(path, /*memory_map=*/false);
    auto group = reader->RowGroup(0);
    EXPECT_TRUE(EveryDataPageIsDictionary(*group->metadata()->ColumnChunk(0)))
        << "a page of no entries is still a dictionary page";
  }

  auto table_of = ParquetTable::Open({path});
  ASSERT_TRUE(table_of.ok()) << table_of.status().ToString();
  // `s` is read for the predicate and no batch carries it; `n` is returned. Every row is NULL, so
  // the predicate keeps none of them -- the answer is no rows, not an error.
  // The returned fields come first, so `n` leads and `s` is the one a `returned` of 1 drops --
  // which is the order TableScanOperator builds for exactly this reason.
  const std::vector<int> fields = {1, 0};
  ASSERT_TRUE((*table_of)->supports_scan_filter(fields));
  for (const int returned : {2, 1}) {
    SCOPED_TRACE(returned == 2 ? "every field returned" : "s read only to filter on");
    // IS NOT NULL over the string column, which is position 1 of `fields`: every row fails it.
    auto filter = std::make_shared<TestFilter>(
        std::vector<int>{1}, std::vector<Predicate>{[](const Value& v) { return !v.null; }});
    auto reader = (*table_of)->ScanPart(0, fields, 64, arrow::default_memory_pool(), filter,
                                        /*positions=*/false, returned);
    ASSERT_TRUE(reader.ok()) << reader.status().ToString();
    int64_t rows = 0;
    while (true) {
      std::shared_ptr<arrow::RecordBatch> batch;
      const arrow::Status status = (*reader)->ReadNext(&batch);
      ASSERT_TRUE(status.ok()) << status.ToString();
      if (batch == nullptr) {
        break;
      }
      rows += batch->num_rows();
      EXPECT_EQ(batch->num_columns(), returned);
    }
    EXPECT_EQ(rows, 0) << "IS NOT NULL keeps no row of an all-NULL column";
    // Which shape the piece arrived in, which is the whole of what the condition decides.
    EXPECT_TRUE(filter->saw_views()) << "an empty dictionary cannot answer a predicate";
    EXPECT_FALSE(filter->saw_dictionary_only());
  }
}

// The refusals of the `returned` contract (plan::Table::ScanPart and MakeFilteredScan): a request
// a planner could only make by mistake is Invalid, never a silently narrowed scan.
TEST_F(ParquetFilterErrorsTest, ReturnedFewerFieldsThanReadIsCheckedBothWays) {
  const std::string path = Write(Encoding::kDictionary);
  auto table = Open(path);
  const std::vector<int> fields = {0, 3};
  auto filter = std::make_shared<TestFilter>(
      std::vector<int>{1}, std::vector<Predicate>{[](const Value&) { return true; }});
  auto* pool = arrow::default_memory_pool();
  // More returned than read, and a negative count.
  EXPECT_TRUE(table->ScanPart(0, fields, 64, pool, filter, false, 3).status().IsInvalid());
  EXPECT_TRUE(table->ScanPart(0, fields, 64, pool, filter, false, -1).status().IsInvalid());
  // Reading a field only to filter on it needs a filter to filter with.
  EXPECT_TRUE(table->ScanPart(0, fields, 64, pool, nullptr, false, 1).status().IsInvalid());
  // Every field returned, with or without saying so, is the ordinary scan.
  EXPECT_TRUE(table->ScanPart(0, fields, 64, pool, filter, false, 2).ok());
  EXPECT_TRUE(table->ScanPart(0, fields, 64, pool, filter).ok());
  // And MakeFilteredScan refuses a schema that does not match the count, which is the one way a
  // caller inside io could get this wrong.
  auto reader = parquet::ParquetFileReader::OpenFile(path, /*memory_map=*/false);
  std::vector<FilteredColumn> columns;
  for (const int leaf : {0, 3}) {
    const auto column =
        FilteredColumnOf(*reader->metadata(), leaf, *table->schema()->field(leaf)->type(),
                         *table->schema()->field(leaf)->type());
    ASSERT_TRUE(column.has_value());
    columns.push_back(column.value_or(FilteredColumn{}));
  }
  const auto two = arrow::schema({table->schema()->field(0), table->schema()->field(3)});
  auto bad = MakeFilteredScan(Segment{.path = path,
                                      .metadata = reader->metadata(),
                                      .bytes = 0,
                                      .footer = nullptr,
                                      .row_groups = std::vector<int>{0}},
                              columns, two, 64, pool, filter, /*positions=*/false, /*returned=*/1);
  EXPECT_TRUE(bad.status().IsInvalid()) << "two fields of schema for one returned column";
}

TEST_F(ParquetFilterErrorsTest, FilterErrorsAndChangedFiles) {
  const std::string path = Write(Encoding::kDictionary);
  const auto table = Open(path);
  auto filter = std::make_shared<TestFilter>(
      std::vector<int>{0}, std::vector<Predicate>{[](const Value&) { return true; }});
  filter->Fail();
  auto reader = table->ScanPart(0, {6}, 100, arrow::default_memory_pool(), filter);
  ASSERT_TRUE(reader.ok());
  std::shared_ptr<arrow::RecordBatch> batch;
  const arrow::Status failed = (*reader)->ReadNext(&batch);
  EXPECT_TRUE(failed.IsInvalid()) << failed.ToString();
  EXPECT_EQ(failed.message(), "the filter failed");
  // The file rewritten after Open: an I/O error naming it.
  {
    std::ofstream append(path, std::ios::app | std::ios::binary);
    append << "junk";
  }
  auto ok_filter = std::make_shared<TestFilter>(
      std::vector<int>{0}, std::vector<Predicate>{[](const Value&) { return true; }});
  auto changed = table->ScanPart(0, {6}, 100, arrow::default_memory_pool(), ok_filter);
  ASSERT_TRUE(changed.ok());
  const arrow::Status io = (*changed)->ReadNext(&batch);
  EXPECT_TRUE(io.IsIOError()) << io.ToString();
  EXPECT_NE(io.message().find("t.parquet"), std::string::npos) << io.ToString();
}

TEST_F(ParquetFilterErrorsTest, ScanContextRevalidatesChangedFooter) {
  const std::string path = Write(Encoding::kPlain);
  const auto table = Open(path);
  auto context = std::make_shared<plan::ScanContext>();
  auto filter = std::make_shared<TestFilter>(
      std::vector<int>{0}, std::vector<Predicate>{[](const Value&) { return true; }});
  {
    auto reader = table->ScanPart(0, {6}, 100, arrow::default_memory_pool(), filter,
                                  /*positions=*/false, std::nullopt, context);
    ASSERT_TRUE(reader.ok()) << reader.status().ToString();
    EXPECT_EQ(Drain(**reader, 100)->num_rows(), table->part_rows(0));
  }
  const auto bytes = fs::file_size(path);
  const auto original_time = fs::last_write_time(path);
  {
    // Damage only the final magic byte: the already parsed footer could still decode the pages
    // if a successful validation incorrectly kept this file trusted forever.
    std::fstream file(path, std::ios::in | std::ios::out | std::ios::binary);
    ASSERT_TRUE(file.is_open());
    file.seekp(-1, std::ios::end);
    file.put('X');
    ASSERT_TRUE(file.good());
  }
  ASSERT_EQ(fs::file_size(path), bytes);
  fs::last_write_time(path, original_time - std::chrono::hours(24));
  for (const auto& scan_context :
       {context, std::make_shared<plan::ScanContext>(), std::shared_ptr<plan::ScanContext>{}}) {
    auto reader = table->ScanPart(1, {6}, 100, arrow::default_memory_pool(), filter,
                                  /*positions=*/false, std::nullopt, scan_context);
    ASSERT_TRUE(reader.ok()) << reader.status().ToString();
    std::shared_ptr<arrow::RecordBatch> batch;
    const arrow::Status status = (*reader)->ReadNext(&batch);
    EXPECT_TRUE(status.IsIOError()) << status.ToString();
    EXPECT_NE(status.message().find("footer differs"), std::string::npos) << status.ToString();
    EXPECT_NE(status.message().find("t.parquet"), std::string::npos) << status.ToString();
  }
}

// A corrupt data page (the file's size and footer unchanged): an I/O error naming the file, from a
// filter's column and from another column.
TEST_F(ParquetFilterErrorsTest, CorruptPagesAreIOErrors) {
  const std::string path = Write(Encoding::kPlain);
  const auto table = Open(path);
  {
    // The first column chunk starts right after the 4-byte magic "PAR1".
    std::fstream file(path, std::ios::in | std::ios::out | std::ios::binary);
    file.seekp(4);
    const std::string garbage(64, '\xFF');
    file.write(garbage.data(), static_cast<std::streamsize>(garbage.size()));
  }
  const auto keep = std::vector<Predicate>{[](const Value&) { return true; }};
  // Field 0 (i16, the first chunk) as the filter's column, then as another column.
  for (const auto& [fields, column] :
       {std::pair{std::vector<int>{0, 6}, 0}, std::pair{std::vector<int>{6, 0}, 0}}) {
    auto filter = std::make_shared<TestFilter>(std::vector<int>{column}, keep);
    auto reader = table->ScanPart(0, fields, 100, arrow::default_memory_pool(), filter);
    ASSERT_TRUE(reader.ok()) << reader.status().ToString();
    arrow::Status st;
    std::shared_ptr<arrow::RecordBatch> batch;
    do {
      st = (*reader)->ReadNext(&batch);
    } while (st.ok() && batch != nullptr);
    EXPECT_TRUE(st.IsIOError()) << st.ToString();
    EXPECT_NE(st.message().find("t.parquet"), std::string::npos) << st.ToString();
  }
}

// Parts of a second file: each read with its own file's footer.
TEST_F(ParquetFilterErrorsTest, PartsOfEveryFile) {
  const std::string first = Write(Encoding::kDictionary);
  const std::string second = (dir_ / "u.parquet").string();
  fs::copy_file(first, second);
  ParquetTableOptions options;
  options.overrides.push_back({.column = "days", .type = plan::LogicalType::kDate});
  options.overrides.push_back({.column = "ed", .type = plan::LogicalType::kDate});
  auto table = ParquetTable::Open({first, second}, options);
  ASSERT_TRUE(table.ok()) << table.status().ToString();
  const std::vector<int> fields = {6, 3, 12};
  const std::vector<Predicate> predicates = {
      [](const Value& v) { return !v.null && v.text.contains('3'); }};
  int64_t rows = 0;
  for (int64_t part = 0; part < (*table)->num_parts(); ++part) {
    const auto all = Drain(**(*table)->ScanPart(part, fields, 256), 256);
    auto filter = std::make_shared<TestFilter>(std::vector<int>{0}, predicates);
    const auto got =
        Drain(**(*table)->ScanPart(part, fields, 256, arrow::default_memory_pool(), filter), 256);
    EXPECT_TRUE(got->Equals(*Expected(*all, {0}, predicates))) << part;
    rows += got->num_rows();
  }
  EXPECT_GT(rows, 0);
}

TEST_F(ParquetFilterErrorsTest, ScanContextSharesValidationAcrossFilteredParts) {
  const std::string first = Write(Encoding::kDictionary);
  const std::string second = (dir_ / "u.parquet").string();
  fs::copy_file(first, second);
  auto table = ParquetTable::Open({first, second});
  ASSERT_TRUE(table.ok()) << table.status().ToString();
  ASSERT_GT((*table)->num_parts(), 2);

  // No columns means the ordinary reader allocates only the two validation buffers. The
  // filtered reader additionally allocates a selection bitmap per batch, identical each pass.
  arrow::ProxyMemoryPool baseline(arrow::default_memory_pool());
  {
    auto reader = (*table)->Scan({}, 400, &baseline);
    ASSERT_TRUE(reader.ok()) << reader.status().ToString();
    EXPECT_EQ(Drain(**reader, 400)->num_rows(), 2 * kRows);
  }
  const int64_t footer_bytes = baseline.total_bytes_allocated();
  ASSERT_GT(footer_bytes, 0);
  EXPECT_EQ(baseline.bytes_allocated(), 0);

  arrow::ProxyMemoryPool pool(arrow::default_memory_pool());
  auto context = std::make_shared<plan::ScanContext>();
  auto filter = std::make_shared<TestFilter>(std::vector<int>{}, std::vector<Predicate>{});
  const auto scan_parts = [&](const std::shared_ptr<plan::ScanContext>& scan_context) {
    int64_t rows = 0;
    for (int64_t part = 0; part < (*table)->num_parts(); ++part) {
      auto reader = (*table)->ScanPart(part, {}, 400, &pool, filter, /*positions=*/false,
                                       /*returned=*/0, scan_context);
      ASSERT_TRUE(reader.ok()) << reader.status().ToString();
      rows += Drain(**reader, 400)->num_rows();
    }
    EXPECT_EQ(rows, 2 * kRows);
  };
  scan_parts(context);
  const int64_t first_bytes = pool.total_bytes_allocated();
  scan_parts(context);
  const int64_t repeat_bytes = pool.total_bytes_allocated() - first_bytes;
  EXPECT_GT(repeat_bytes, 0);  // the repeated scan still allocates its selection bitmaps
  EXPECT_EQ(first_bytes - repeat_bytes, footer_bytes);
  const int64_t before_fresh = pool.total_bytes_allocated();
  scan_parts(std::make_shared<plan::ScanContext>());
  EXPECT_EQ(pool.total_bytes_allocated() - before_fresh, first_bytes);
  const int64_t before_finish = pool.total_bytes_allocated();
  const arrow::Status finished = context->Finish(&pool);
  ASSERT_TRUE(finished.ok()) << finished.ToString();
  EXPECT_EQ(pool.total_bytes_allocated() - before_finish, footer_bytes);
  EXPECT_EQ(pool.bytes_allocated(), 0);
}

// A pool that fails every allocation that would take it past `cap` bytes in use.
class CappedPool final : public arrow::MemoryPool {
 public:
  explicit CappedPool(int64_t cap) : cap_(cap) {}
  arrow::Status Allocate(int64_t size, int64_t alignment, uint8_t** out) override {
    if (used_ + size > cap_) {
      return arrow::Status::OutOfMemory("capped at ", cap_);
    }
    ARROW_RETURN_NOT_OK(backend_->Allocate(size, alignment, out));
    used_ += size;
    return arrow::Status::OK();
  }
  arrow::Status Reallocate(int64_t old_size, int64_t new_size, int64_t alignment,
                           uint8_t** ptr) override {
    if (used_ - old_size + new_size > cap_) {
      return arrow::Status::OutOfMemory("capped at ", cap_);
    }
    ARROW_RETURN_NOT_OK(backend_->Reallocate(old_size, new_size, alignment, ptr));
    used_ += new_size - old_size;
    return arrow::Status::OK();
  }
  void Free(uint8_t* buffer, int64_t size, int64_t alignment) override {
    backend_->Free(buffer, size, alignment);
    used_ -= size;
  }
  [[nodiscard]] int64_t bytes_allocated() const override { return used_; }
  [[nodiscard]] int64_t total_bytes_allocated() const override { return used_; }
  [[nodiscard]] int64_t num_allocations() const override { return 0; }
  [[nodiscard]] std::string backend_name() const override { return "capped"; }

 private:
  arrow::MemoryPool* backend_ = arrow::default_memory_pool();
  int64_t cap_;
  int64_t used_ = 0;
};

TEST_F(SnappyScanTest, SwitchingToV2FitsInOneDecompressionBuffer) {
  // Splice the first V1 and second V2 key pages, including their original headers.
  constexpr int64_t kPageBytes = int64_t{64} * 1024;
  constexpr int64_t kRowsPerPage = kPageBytes / 8;
  arrow::BufferVector pages;
  std::shared_ptr<parquet::FileMetaData> metadata;
  for (const auto version :
       {parquet::ParquetDataPageVersion::V1, parquet::ParquetDataPageVersion::V2}) {
    const bool second = version == parquet::ParquetDataPageVersion::V2;
    const auto path = (dir_ / (second ? "v2.parquet" : "v1.parquet")).string();
    WriteNumbers(path, version);
    auto file = arrow::io::ReadableFile::Open(path).ValueOrDie();
    const auto reader = parquet::ParquetFileReader::Open(file);
    metadata = reader->metadata();
    const auto page_index = reader->GetPageIndexReader();
    ASSERT_NE(page_index, nullptr);
    const auto group = page_index->RowGroup(0);
    ASSERT_NE(group, nullptr);
    const auto index = group->GetOffsetIndex(0);
    ASSERT_NE(index, nullptr);
    const auto& page = index->page_locations().at(second ? 1U : 0U);
    ASSERT_LT(page.compressed_page_size, kPageBytes);
    pages.push_back(file->ReadAt(page.offset, page.compressed_page_size).ValueOrDie());
  }
  const auto mixed = arrow::ConcatenateBuffers(pages).ValueOrDie();
  const auto* column = metadata->schema()->Column(0);
  CappedPool pool(kPageBytes);
  const parquet::ReaderProperties props(&pool);
  const auto check = [&](std::unique_ptr<parquet::PageReader> reader) {
    // Arrow's column reader holds the old page while it asks for the next one.
    auto decoded = parquet::ColumnReader::Make(column, std::move(reader), &pool);
    auto& keys = static_cast<parquet::Int64Reader&>(*decoded);
    std::vector<int64_t> values(kRowsPerPage);
    for (int64_t first = 0; first < 2 * kRowsPerPage; first += kRowsPerPage) {
      int64_t read = 0;
      ASSERT_EQ(keys.ReadBatch(kRowsPerPage, nullptr, nullptr, values.data(), &read), kRowsPerPage);
      ASSERT_EQ(read, kRowsPerPage);
      EXPECT_EQ(pool.bytes_allocated(), kPageBytes);
      for (int64_t i = 0; i < read; ++i) {
        ASSERT_EQ(values[static_cast<std::size_t>(i)], first + i);
      }
    }
    EXPECT_FALSE(keys.HasNext());
  };
  check(parquet::PageReader::Open(std::make_shared<arrow::io::BufferReader>(mixed),
                                  2 * kRowsPerPage, parquet::Compression::SNAPPY, props, *column));
  EXPECT_EQ(pool.bytes_allocated(), 0);
  check(std::make_unique<SnappyPages>(mixed, 2 * kRowsPerPage, props, *column));
  EXPECT_EQ(pool.bytes_allocated(), 0);
}

TEST_F(ParquetFilterErrorsTest, ScanContextFinishOutOfMemoryCanBeRetried) {
  const auto table = Open(Write(Encoding::kDictionary));
  auto context = std::make_shared<plan::ScanContext>();
  auto filter = std::make_shared<TestFilter>(
      std::vector<int>{0}, std::vector<Predicate>{[](const Value&) { return true; }});
  {
    auto reader = table->ScanPart(0, {6}, 100, arrow::default_memory_pool(), filter,
                                  /*positions=*/false, std::nullopt, context);
    ASSERT_TRUE(reader.ok()) << reader.status().ToString();
    EXPECT_EQ(Drain(**reader, 100)->num_rows(), table->part_rows(0));
  }
  CappedPool capped(0);
  const arrow::Status failed = context->Finish(&capped);
  EXPECT_TRUE(failed.IsOutOfMemory()) << failed.ToString();
  EXPECT_EQ(capped.bytes_allocated(), 0);

  arrow::ProxyMemoryPool retry_pool(arrow::default_memory_pool());
  const arrow::Status retried = context->Finish(&retry_pool);
  EXPECT_TRUE(retried.ok()) << retried.ToString();
  EXPECT_GT(retry_pool.total_bytes_allocated(), 0);
  EXPECT_EQ(retry_pool.bytes_allocated(), 0);
}

// Out of memory anywhere in a filtered scan (pages, decoded values, the filter's kept strings,
// the output, the rows' positions): an OutOfMemory status, never a crash, and every byte given
// back; with enough memory the rows are those of the unlimited scan.
TEST_F(ParquetFilterErrorsTest, OutOfMemoryAnywhere) {
  const auto table = Open(Write(Encoding::kDictionaryFallback));
  const std::vector<int> fields = {6, 3, 11, 12, 5};
  const std::vector<Predicate> predicates = {
      [](const Value& v) { return !v.null && v.text.contains('1'); },
      [](const Value& v) { return !v.null && v.integer % 2 == 0; }};
  const auto full =
      Drain(**table->ScanPart(0, fields, 200, arrow::default_memory_pool(),
                              std::make_shared<TestFilter>(std::vector<int>{0, 1}, predicates),
                              /*positions=*/true),
            200);
  bool succeeded = false;
  int failures = 0;
  for (int64_t cap = 0; cap < int64_t{8} * 1024 * 1024 && !succeeded; cap = (cap * 3 / 2) + 1024) {
    CappedPool pool(cap);
    {
      auto reader = table->ScanPart(
          0, fields, 200, &pool, std::make_shared<TestFilter>(std::vector<int>{0, 1}, predicates),
          /*positions=*/true);
      ASSERT_TRUE(reader.ok()) << reader.status().ToString();
      arrow::RecordBatchVector batches;
      arrow::Status st;
      while (true) {
        std::shared_ptr<arrow::RecordBatch> batch;
        st = (*reader)->ReadNext(&batch);
        if (!st.ok() || batch == nullptr) {
          break;
        }
        batches.push_back(std::move(batch));
      }
      if (st.ok()) {
        succeeded = true;
        const auto got = arrow::Table::FromRecordBatches((*reader)->schema(), batches).ValueOrDie();
        EXPECT_TRUE(got->Equals(*full)) << cap;
      } else {
        ++failures;
        EXPECT_TRUE(st.IsOutOfMemory() || st.IsIOError()) << cap << ": " << st.ToString();
      }
    }
    EXPECT_EQ(pool.bytes_allocated(), 0) << cap;
  }
  EXPECT_TRUE(succeeded);
  EXPECT_GT(failures, 3);
}

// A filter's failure on a fixed-width column; Close, then the stream has ended.
TEST_F(ParquetFilterErrorsTest, FixedWidthFilterErrorsAndClose) {
  const auto table = Open(Write(Encoding::kPlain));
  auto failing = std::make_shared<TestFilter>(
      std::vector<int>{1}, std::vector<Predicate>{[](const Value&) { return true; }});
  failing->Fail();
  auto reader = table->ScanPart(0, {6, 3}, 100, arrow::default_memory_pool(), failing);
  ASSERT_TRUE(reader.ok());
  std::shared_ptr<arrow::RecordBatch> batch;
  EXPECT_TRUE((*reader)->ReadNext(&batch).IsInvalid());
  auto keep = std::make_shared<TestFilter>(
      std::vector<int>{1}, std::vector<Predicate>{[](const Value&) { return true; }});
  auto closed = table->ScanPart(0, {6, 3}, 100, arrow::default_memory_pool(), keep);
  ASSERT_TRUE(closed.ok());
  ASSERT_TRUE((*closed)->ReadNext(&batch).ok());
  EXPECT_NE(batch, nullptr);
  ASSERT_TRUE((*closed)->Close().ok());
  ASSERT_TRUE((*closed)->ReadNext(&batch).ok());
  EXPECT_EQ(batch, nullptr);
}

// Which leaves the filtered path reads (FilteredColumnOf), and MakeFilteredScan's checks.
// A DECIMAL column Parquet stores as an integer is carried through the filtered path, which is
// what lets a scan reading one be filtered at all (its predicate still runs above the scan). The
// values are the gate: read with a filter on another column, the decimals must be exactly what the
// unfiltered scan returns for the same rows, NULLs included, for an INT32- and an INT64-backed
// column and whatever the batch size. ADR 0029's D1 is what needs this.

TEST_F(ParquetFilterErrorsTest, DecimalColumnsReadAsTheUnfilteredScanReadsThem) {
  arrow::Int64Builder key;
  arrow::Decimal128Builder small(arrow::decimal128(9, 2));   // stored as INT32
  arrow::Decimal128Builder large(arrow::decimal128(15, 2));  // stored as INT64
  constexpr int64_t kDecimalRows = 2600;
  for (int64_t r = 0; r < kDecimalRows; ++r) {
    ASSERT_TRUE(key.Append(r).ok());
    // Negative, zero and positive unscaled values, and a NULL every seventh and eleventh row, so
    // the definition-level path and the value-compaction path both run.
    ASSERT_TRUE((r % 7 == 0 ? small.AppendNull()
                            : small.Append(arrow::Decimal128(((r * 37) % 20000) - 10000)))
                    .ok());
    ASSERT_TRUE((r % 11 == 0
                     ? large.AppendNull()
                     : large.Append(arrow::Decimal128((r % 2 == 0 ? 1 : -1) * ((r * 1000) + 7))))
                    .ok());
  }
  const auto table = arrow::Table::Make(
      arrow::schema({arrow::field("key", arrow::int64()),
                     arrow::field("small", arrow::decimal128(9, 2)),
                     arrow::field("large", arrow::decimal128(15, 2))}),
      {key.Finish().ValueOrDie(), small.Finish().ValueOrDie(), large.Finish().ValueOrDie()});
  const std::string path = (dir_ / "decimals.parquet").string();
  {
    auto out = arrow::io::FileOutputStream::Open(path).ValueOrDie();
    parquet::WriterProperties::Builder props;
    // Without this the writer stores a decimal as FIXED_LEN_BYTE_ARRAY, which this path does not
    // read -- and then the test would pass while proving nothing.
    props.data_pagesize(1024)->enable_store_decimal_as_integer();
    ASSERT_TRUE(
        parquet::arrow::WriteTable(*table, arrow::default_memory_pool(), out, 1100, props.build())
            .ok());
    ASSERT_TRUE(out->Close().ok());
  }
  {  // the columns really are integers in the file, or the rest of this test is vacuous
    const auto metadata = parquet::ParquetFileReader::OpenFile(path)->metadata();
    EXPECT_EQ(metadata->schema()->Column(1)->physical_type(), parquet::Type::INT32);
    EXPECT_EQ(metadata->schema()->Column(2)->physical_type(), parquet::Type::INT64);
  }
  {
    // The engine schema is fixed at Open, and the assertion that the filtered and unfiltered scans
    // agree on it is what catches a filtered path that narrowed differently from the other one
    // (ADR 0021's decimal64 item).
    auto opened = ParquetTable::Open({path}, ParquetTableOptions{});
    ASSERT_TRUE(opened.ok()) << opened.status().ToString();
    const auto& scanned = *opened;
    EXPECT_EQ(scanned->schema()->field(1)->type()->id(), arrow::Type::DECIMAL64);
    const std::vector<int> fields = {0, 1, 2};
    ASSERT_TRUE(scanned->supports_scan_filter(fields));  // the point of the change
    // A predicate on the key, not on a decimal: a decimal predicate is not pushed (PushableToScan).
    const std::vector<Predicate> predicates = {
        [](const Value& v) { return !v.null && v.integer < 1700; }};
    for (const int64_t batch_size : {int64_t{7}, int64_t{1000}, int64_t{65536}}) {
      for (int64_t part = 0; part < scanned->num_parts(); ++part) {
        auto plain = scanned->ScanPart(part, fields, batch_size);
        ASSERT_TRUE(plain.ok()) << plain.status().ToString();
        const auto all = Drain(**plain, batch_size);
        auto filter = std::make_shared<TestFilter>(std::vector<int>{0}, predicates);
        auto filtered =
            scanned->ScanPart(part, fields, batch_size, arrow::default_memory_pool(), filter);
        ASSERT_TRUE(filtered.ok()) << filtered.status().ToString();
        const auto got = Drain(**filtered, batch_size);
        const auto expected = Expected(*all, {0}, predicates);
        ASSERT_TRUE(got->schema()->Equals(*all->schema())) << got->schema()->ToString();
        EXPECT_TRUE(got->Equals(*expected))
            << "batch " << batch_size << " part " << part << ": " << got->num_rows()
            << " rows, expected " << expected->num_rows();
      }
    }
  }
}

TEST_F(ParquetFilterErrorsTest, ReadableLeavesAndRequests) {
  // Leaves: 0 i32 (INT32), 1 l64 (INT64), 2 f (FLOAT), 3 d (DOUBLE), 4 s (BYTE_ARRAY),
  // 5 the list's element (repeated), 6 the struct's field (definition level 2).
  arrow::Int32Builder i32;
  arrow::Int64Builder l64;
  arrow::FloatBuilder f;
  arrow::DoubleBuilder d;
  arrow::StringBuilder text;
  for (int i = 0; i < 4; ++i) {
    ASSERT_TRUE(i32.Append(i).ok());
    ASSERT_TRUE(l64.Append(i).ok());
    ASSERT_TRUE(f.Append(static_cast<float>(i)).ok());
    ASSERT_TRUE(d.Append(i).ok());
    ASSERT_TRUE(text.Append("x").ok());
  }
  const auto int32s = [](const std::vector<int32_t>& v) {
    arrow::Int32Builder b;
    EXPECT_TRUE(b.AppendValues(v).ok());
    return std::static_pointer_cast<arrow::Int32Array>(b.Finish().ValueOrDie());
  };
  auto values = int32s({1, 2, 3, 4});
  auto list = arrow::ListArray::FromArrays(*int32s({0, 1, 2, 3, 4}), *values).ValueOrDie();
  auto inner = int32s({5, 6, 7, 8});
  auto structs =
      arrow::StructArray::Make({inner}, {arrow::field("v", arrow::int32())}).ValueOrDie();
  const auto t = arrow::Table::Make(
      arrow::schema({arrow::field("i32", arrow::int32()), arrow::field("l64", arrow::int64()),
                     arrow::field("f", arrow::float32()), arrow::field("d", arrow::float64()),
                     arrow::field("s", arrow::utf8()), arrow::field("l", list->type()),
                     arrow::field("st", structs->type())}),
      {i32.Finish().ValueOrDie(), l64.Finish().ValueOrDie(), f.Finish().ValueOrDie(),
       d.Finish().ValueOrDie(), text.Finish().ValueOrDie(), list, structs});
  const std::string path = (dir_ / "leaves.parquet").string();
  {
    auto out = arrow::io::FileOutputStream::Open(path).ValueOrDie();
    ASSERT_TRUE(parquet::arrow::WriteTable(*t, arrow::default_memory_pool(), out, 4).ok());
    ASSERT_TRUE(out->Close().ok());
  }
  const auto metadata = parquet::ParquetFileReader::OpenFile(path)->metadata();
  const auto ok = [&](int leaf, const auto& storage, const auto& engine) {
    return FilteredColumnOf(*metadata, leaf, *storage, *engine).has_value();
  };
  EXPECT_TRUE(ok(0, arrow::int32(), arrow::int32()));
  EXPECT_TRUE(ok(0, arrow::int32(), arrow::date32()));
  EXPECT_FALSE(ok(0, arrow::int16(), arrow::int32()));   // storage and engine differ
  EXPECT_FALSE(ok(1, arrow::int32(), arrow::int32()));   // physical INT64
  EXPECT_FALSE(ok(1, arrow::int64(), arrow::date32()));  // DATE from INT64
  EXPECT_TRUE(ok(1, arrow::int64(), arrow::int64()));
  EXPECT_FALSE(ok(0, arrow::int64(), arrow::int64()));  // physical INT32
  // A DECIMAL this path can read is one Parquet stores as an integer of the engine's own scale: its
  // unscaled value widens to decimal128 and nothing is rescaled. Readable is not filterable -- a
  // predicate on such a column still runs above the scan (exec's PushableToScan).
  EXPECT_TRUE(ok(0, arrow::decimal128(9, 2), arrow::decimal128(9, 2)));     // physical INT32
  EXPECT_TRUE(ok(1, arrow::decimal128(15, 2), arrow::decimal128(15, 2)));   // physical INT64
  EXPECT_FALSE(ok(0, arrow::decimal128(9, 2), arrow::decimal128(9, 3)));    // a rescale
  EXPECT_FALSE(ok(0, arrow::decimal128(9, 2), arrow::decimal128(10, 2)));   // another precision
  EXPECT_FALSE(ok(2, arrow::decimal128(9, 2), arrow::decimal128(9, 2)));    // physical FLOAT
  EXPECT_FALSE(ok(4, arrow::decimal128(9, 2), arrow::decimal128(9, 2)));    // stored as bytes
  EXPECT_FALSE(ok(0, arrow::int32(), arrow::decimal128(9, 2)));             // no storage decimal
  EXPECT_FALSE(ok(1, arrow::decimal256(15, 2), arrow::decimal128(15, 2)));  // decimal256 storage
  EXPECT_TRUE(ok(2, arrow::float32(), arrow::float64()));
  EXPECT_FALSE(ok(3, arrow::float32(), arrow::float64()));  // physical DOUBLE
  EXPECT_TRUE(ok(3, arrow::float64(), arrow::float64()));
  EXPECT_FALSE(ok(2, arrow::float64(), arrow::float64()));  // physical FLOAT
  EXPECT_TRUE(ok(4, arrow::utf8(), arrow::binary()));
  EXPECT_FALSE(ok(0, arrow::binary(), arrow::binary()));  // physical INT32
  EXPECT_FALSE(ok(4, arrow::large_utf8(), arrow::binary()));
  EXPECT_FALSE(ok(4, arrow::utf8(), arrow::boolean()));
  EXPECT_FALSE(ok(5, arrow::int32(), arrow::int32()));  // repeated
  EXPECT_FALSE(ok(6, arrow::int32(), arrow::int32()));  // nested: definition level 2
  EXPECT_FALSE(ok(-1, arrow::int32(), arrow::int32()));
  EXPECT_FALSE(ok(metadata->num_columns(), arrow::int32(), arrow::int32()));

  // Identify precisely which decimal property prevents decoding without rescaling.
  const auto rejection = [&](int leaf, const auto& storage, const auto& engine) {
    std::string_view reason;
    EXPECT_FALSE(FilteredColumnOf(*metadata, leaf, *storage, *engine, &reason).has_value());
    return reason;
  };
  EXPECT_EQ(rejection(0, arrow::int32(), arrow::decimal64(9, 2)), "decimal_storage");
  EXPECT_EQ(rejection(0, arrow::decimal32(9, 2), arrow::decimal64(9, 3)),
            "decimal_precision_or_scale");
  EXPECT_EQ(rejection(4, arrow::decimal128(9, 2), arrow::decimal64(9, 2)), "decimal_non_integer");
  EXPECT_EQ(rejection(5, arrow::int32(), arrow::int32()), "nested_or_repeated");
  EXPECT_EQ(rejection(1, arrow::int32(), arrow::int32()), "incompatible_encoding");

  // MakeFilteredScan: one row group, filter columns among the scanned fields, each once.
  const auto keep = std::vector<Predicate>{[](const Value&) { return true; }};
  const std::optional<FilteredColumn> readable =
      FilteredColumnOf(*metadata, 0, *arrow::int32(), *arrow::int32());
  ASSERT_TRUE(readable.has_value());
  if (!readable.has_value()) {
    return;
  }
  const FilteredColumn& column = *readable;
  const auto schema = arrow::schema({arrow::field("i32", arrow::int32())});
  const auto make = [&](std::vector<int> row_groups, std::vector<int> filtered, int64_t batch) {
    return MakeFilteredScan(
               Segment{.path = path,
                       .metadata = metadata,
                       .bytes = 0,
                       .footer = nullptr,
                       .row_groups = std::move(row_groups)},
               {column}, schema, batch, arrow::default_memory_pool(),
               std::make_shared<TestFilter>(std::move(filtered),
                                            std::vector<Predicate>(filtered.size(), keep[0])))
        .status();
  };
  EXPECT_TRUE(make({0, 0}, {0}, 10).IsInvalid());
  EXPECT_TRUE(make({0}, {1}, 10).IsInvalid());
  EXPECT_TRUE(make({0}, {-1}, 10).IsInvalid());
  EXPECT_TRUE(make({0}, {0, 0}, 10).IsInvalid());
  EXPECT_TRUE(make({0}, {0}, 0).IsInvalid());
  EXPECT_TRUE(make({0}, {0}, 10).ok());
}

}  // namespace
}  // namespace antb1::io
