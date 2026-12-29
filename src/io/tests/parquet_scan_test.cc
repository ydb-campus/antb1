// ParquetTable::Scan: batches of the engine view (plan::Table::schema()) over every file, row
// group and batch in order; ParquetTable::ScanPart: the same for one row group.

#include <algorithm>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <format>
#include <fstream>
#include <memory>
#include <numeric>
#include <optional>
#include <string>
#include <string_view>
#include <tuple>
#include <utility>
#include <vector>

#include <arrow/api.h>
#include <arrow/io/file.h>
#include <gtest/gtest.h>
#include <parquet/arrow/writer.h>
#include <parquet/column_writer.h>
#include <parquet/file_reader.h>
#include <parquet/file_writer.h>
#include <parquet/properties.h>
#include <parquet/schema.h>
#include <parquet/types.h>

#include "antb1/common/int128.h"
#include "antb1/io/parquet_table.h"
#include "antb1/plan/types.h"

#include "trace_test_util.h"

namespace antb1::io {
namespace {

namespace fs = std::filesystem;

template <class Builder, class T>
std::shared_ptr<arrow::Array> Build(const std::vector<std::optional<T>>& values) {
  Builder builder;
  for (const auto& v : values) {
    const arrow::Status st = v.has_value() ? builder.Append(*v) : builder.AppendNull();
    EXPECT_TRUE(st.ok()) << st.ToString();
  }
  std::shared_ptr<arrow::Array> out;
  EXPECT_TRUE(builder.Finish(&out).ok());
  return out;
}

template <class Builder, class T>
std::shared_ptr<arrow::Array> Build(const std::vector<T>& values) {
  std::vector<std::optional<T>> optional(values.begin(), values.end());
  return Build<Builder, T>(optional);
}

std::vector<int64_t> Sequence(int64_t first, int64_t count) {
  std::vector<int64_t> out(static_cast<std::size_t>(count));
  std::ranges::iota(out, first);
  return out;
}

// Everything a scan returned, and how.
struct Scanned {
  std::shared_ptr<arrow::Schema> schema;
  std::vector<int64_t> batch_rows;
  std::shared_ptr<arrow::Table> table;  // the batches, chunks combined
};

class ParquetScanTest : public ::testing::Test {
 protected:
  void SetUp() override {
    const auto* info = ::testing::UnitTest::GetInstance()->current_test_info();
    dir_ = fs::path(::testing::TempDir()) / "antb1_io_scan" / info->name();
    fs::remove_all(dir_);
    fs::create_directories(dir_);
  }
  void TearDown() override { fs::remove_all(dir_); }

  std::string Write(const std::string& name, const std::shared_ptr<arrow::Table>& table,
                    int64_t row_group_rows, bool store_schema = false,
                    bool decimals_as_integers = false) {
    const std::string path = (dir_ / name).string();
    auto out = arrow::io::FileOutputStream::Open(path);
    EXPECT_TRUE(out.ok()) << out.status().ToString();
    parquet::ArrowWriterProperties::Builder arrow_props;
    if (store_schema) {
      arrow_props.store_schema();
    }
    parquet::WriterProperties::Builder props;
    if (decimals_as_integers) {
      props.enable_store_decimal_as_integer();  // INT32 up to 9 digits, INT64 up to 18
    }
    const arrow::Status st =
        parquet::arrow::WriteTable(*table, arrow::default_memory_pool(), *out, row_group_rows,
                                   props.build(), arrow_props.build());
    EXPECT_TRUE(st.ok()) << st.ToString();
    EXPECT_TRUE((*out)->Close().ok());
    return path;
  }

  // Rows [first, first + count) of a two-column table: a INT64 = row, b INT32 = -row (NULL every
  // fifth row).
  std::string WriteNumbers(const std::string& name, int64_t first, int64_t count,
                           int64_t row_group_rows) {
    std::vector<std::optional<int32_t>> b;
    for (const int64_t v : Sequence(first, count)) {
      b.push_back(v % 5 == 0 ? std::nullopt : std::optional(static_cast<int32_t>(-v)));
    }
    auto table = arrow::Table::Make(
        arrow::schema({arrow::field("a", arrow::int64()), arrow::field("b", arrow::int32())}),
        {Build<arrow::Int64Builder, int64_t>(Sequence(first, count)),
         Build<arrow::Int32Builder, int32_t>(b)});
    return Write(name, table, row_group_rows);
  }

  // Equal row counts produce equal file sizes even when values and footer statistics differ.
  std::string WritePlainNumbers(const std::string& name, int64_t first) {
    const std::string path = (dir_ / name).string();
    auto out = arrow::io::FileOutputStream::Open(path);
    EXPECT_TRUE(out.ok()) << out.status().ToString();
    const auto properties = parquet::WriterProperties::Builder()
                                .disable_dictionary()
                                ->compression(parquet::Compression::UNCOMPRESSED)
                                ->build();
    auto data = arrow::Table::Make(arrow::schema({arrow::field("a", arrow::int64())}),
                                   {Build<arrow::Int64Builder, int64_t>(Sequence(first, 100))});
    EXPECT_TRUE(
        parquet::arrow::WriteTable(*data, arrow::default_memory_pool(), *out, 50, properties).ok());
    EXPECT_TRUE((*out)->Close().ok());
    return path;
  }

  static int64_t CountRows(arrow::RecordBatchReader& reader) {
    int64_t rows = 0;
    while (true) {
      std::shared_ptr<arrow::RecordBatch> batch;
      const arrow::Status status = reader.ReadNext(&batch);
      EXPECT_TRUE(status.ok()) << status.ToString();
      if (!status.ok() || batch == nullptr) {
        break;
      }
      rows += batch->num_rows();
    }
    return rows;
  }

  static Scanned Scan(const plan::Table& table, const std::vector<int>& fields,
                      int64_t batch_size) {
    Scanned out;
    auto reader = table.Scan(fields, batch_size);
    EXPECT_TRUE(reader.ok()) << reader.status().ToString();
    if (!reader.ok()) {
      return out;
    }
    out.schema = (*reader)->schema();
    std::vector<std::shared_ptr<arrow::RecordBatch>> batches;
    while (true) {
      std::shared_ptr<arrow::RecordBatch> batch;
      const arrow::Status st = (*reader)->ReadNext(&batch);
      EXPECT_TRUE(st.ok()) << st.ToString();
      if (!st.ok() || batch == nullptr) {
        break;
      }
      EXPECT_TRUE(batch->schema()->Equals(*out.schema));
      EXPECT_TRUE(batch->ValidateFull().ok());
      out.batch_rows.push_back(batch->num_rows());
      batches.push_back(std::move(batch));
    }
    auto combined = arrow::Table::FromRecordBatches(out.schema, batches);
    EXPECT_TRUE(combined.ok()) << combined.status().ToString();
    if (combined.ok()) {
      auto chunks = (*combined)->CombineChunks();
      EXPECT_TRUE(chunks.ok());
      out.table = chunks.ok() ? *chunks : nullptr;
    }
    return out;
  }

  // Every part scanned in order, as one Scanned (batch_rows of all parts).
  static Scanned ScanParts(const plan::Table& table, const std::vector<int>& fields,
                           int64_t batch_size) {
    Scanned out;
    std::vector<std::shared_ptr<arrow::RecordBatch>> batches;
    for (int64_t part = 0; part < table.num_parts(); ++part) {
      auto reader = table.ScanPart(part, fields, batch_size);
      EXPECT_TRUE(reader.ok()) << part << ": " << reader.status().ToString();
      if (!reader.ok()) {
        return out;
      }
      out.schema = (*reader)->schema();
      int64_t rows = 0;
      while (true) {
        std::shared_ptr<arrow::RecordBatch> batch;
        const arrow::Status st = (*reader)->ReadNext(&batch);
        EXPECT_TRUE(st.ok()) << st.ToString();
        if (!st.ok() || batch == nullptr) {
          break;
        }
        EXPECT_TRUE(batch->ValidateFull().ok());
        EXPECT_LE(batch->num_rows(), batch_size);
        rows += batch->num_rows();
        out.batch_rows.push_back(batch->num_rows());
        batches.push_back(std::move(batch));
      }
      EXPECT_EQ(rows, table.part_rows(part)) << part;
    }
    if (out.schema == nullptr) {
      return out;
    }
    auto combined = arrow::Table::FromRecordBatches(out.schema, batches);
    EXPECT_TRUE(combined.ok()) << combined.status().ToString();
    if (combined.ok()) {
      auto chunks = (*combined)->CombineChunks();
      EXPECT_TRUE(chunks.ok());
      out.table = chunks.ok() ? *chunks : nullptr;
    }
    return out;
  }

  fs::path dir_;
};

// Each value of a column as Arrow's scalar text ("null" for NULL).
std::vector<std::string> Texts(const arrow::Table& table, int column) {
  std::vector<std::string> out;
  out.reserve(static_cast<std::size_t>(table.num_rows()));
  for (int64_t r = 0; r < table.num_rows(); ++r) {
    out.push_back(table.column(column)->GetScalar(r).ValueOrDie()->ToString());
  }
  return out;
}

std::vector<std::optional<int64_t>> Int64s(const arrow::Table& table, int column) {
  std::vector<std::optional<int64_t>> out;
  if (table.num_rows() == 0) {
    return out;
  }
  const auto& chunk = *table.column(column)->chunk(0);
  for (int64_t i = 0; i < chunk.length(); ++i) {
    if (chunk.IsNull(i)) {
      out.emplace_back(std::nullopt);
      continue;
    }
    switch (chunk.type_id()) {
      case arrow::Type::INT64:
        out.emplace_back(static_cast<const arrow::Int64Array&>(chunk).Value(i));
        break;
      case arrow::Type::INT32:
        out.emplace_back(static_cast<const arrow::Int32Array&>(chunk).Value(i));
        break;
      case arrow::Type::DATE32:
        out.emplace_back(static_cast<const arrow::Date32Array&>(chunk).Value(i));
        break;
      case arrow::Type::INT16:
        out.emplace_back(static_cast<const arrow::Int16Array&>(chunk).Value(i));
        break;
      case arrow::Type::UINT16:
        out.emplace_back(static_cast<const arrow::UInt16Array&>(chunk).Value(i));
        break;
      default:
        ADD_FAILURE() << "not an integer column: " << chunk.type()->ToString();
        return out;
    }
  }
  return out;
}

std::vector<std::optional<std::string>> Bytes(const arrow::Table& table, int column) {
  std::vector<std::optional<std::string>> out;
  const auto& chunk = static_cast<const arrow::BinaryArray&>(*table.column(column)->chunk(0));
  out.reserve(static_cast<std::size_t>(chunk.length()));
  for (int64_t i = 0; i < chunk.length(); ++i) {
    out.push_back(chunk.IsNull(i) ? std::nullopt : std::optional(std::string(chunk.GetView(i))));
  }
  return out;
}

std::vector<std::optional<int64_t>> NumbersA(int64_t first, int64_t count) {
  std::vector<std::optional<int64_t>> out;
  for (const int64_t v : Sequence(first, count)) {
    out.emplace_back(v);
  }
  return out;
}

std::vector<std::optional<int64_t>> NumbersB(int64_t first, int64_t count) {
  std::vector<std::optional<int64_t>> out;
  for (const int64_t v : Sequence(first, count)) {
    out.push_back(v % 5 == 0 ? std::nullopt : std::optional(-v));
  }
  return out;
}

TEST_F(ParquetScanTest, ReadsEveryRowGroupInOrder) {
  auto table = ParquetTable::Open({WriteNumbers("a.parquet", 0, 10, 3)});
  ASSERT_TRUE(table.ok()) << table.status().ToString();
  const Scanned s = Scan(**table, {0, 1}, 64);
  ASSERT_NE(s.table, nullptr);
  EXPECT_TRUE(s.schema->Equals(*(*table)->schema()));
  EXPECT_EQ(s.table->num_rows(), 10);
  EXPECT_EQ(Int64s(*s.table, 0), NumbersA(0, 10));
  EXPECT_EQ(Int64s(*s.table, 1), NumbersB(0, 10));
}

TEST_F(ParquetScanTest, BatchesHoldAtMostBatchSizeRows) {
  auto table = ParquetTable::Open({WriteNumbers("a.parquet", 0, 1000, 300)});
  ASSERT_TRUE(table.ok()) << table.status().ToString();
  for (const int64_t batch_size : {int64_t{1}, int64_t{7}, int64_t{300}, int64_t{65536}}) {
    const Scanned s = Scan(**table, {0}, batch_size);
    ASSERT_NE(s.table, nullptr);
    int64_t total = 0;
    for (const int64_t rows : s.batch_rows) {
      EXPECT_GT(rows, 0) << batch_size;
      EXPECT_LE(rows, batch_size);
      total += rows;
    }
    EXPECT_EQ(total, 1000) << batch_size;
    EXPECT_EQ(Int64s(*s.table, 0), NumbersA(0, 1000)) << batch_size;
  }
}

// A scan holds the data of about one row group at a time, whatever the size of the file. Parquet
// pre-buffering would read coalesced ranges of up to 32 MiB (here: the whole file) and keep every
// column chunk it has read until the file is closed. Everything is allocated from the scan's pool
// (the query's memory budget), which therefore sees it all.
TEST_F(ParquetScanTest, HoldsAboutOneRowGroupAtATime) {
  constexpr int64_t kRowGroups = 32;
  constexpr int64_t kRowsPerGroup = 64;
  constexpr std::size_t kValueBytes = 1024;  // distinct values: about 64 KiB per column chunk
  std::string path;
  {
    arrow::BinaryBuilder builder;
    for (int64_t row = 0; row < kRowGroups * kRowsPerGroup; ++row) {
      std::string value(kValueBytes, static_cast<char>('a' + (row % 26)));
      value.replace(0, 20, std::to_string(row));
      ASSERT_TRUE(builder.Append(value).ok());
    }
    const auto data = arrow::Table::Make(arrow::schema({arrow::field("v", arrow::binary())}),
                                         {builder.Finish().ValueOrDie()});
    path = Write("wide.parquet", data, kRowsPerGroup);
  }
  const auto file_bytes = static_cast<int64_t>(fs::file_size(path));
  auto table = ParquetTable::Open({path});
  ASSERT_TRUE(table.ok()) << table.status().ToString();

  arrow::ProxyMemoryPool pool(arrow::default_memory_pool());
  const int64_t before = pool.bytes_allocated();
  int64_t most = before;
  int64_t batches = 0;
  {
    auto reader = (*table)->Scan({0}, kRowsPerGroup, &pool);
    ASSERT_TRUE(reader.ok()) << reader.status().ToString();
    while (true) {
      std::shared_ptr<arrow::RecordBatch> batch;
      ASSERT_TRUE((*reader)->ReadNext(&batch).ok());
      most = std::max(most, pool.bytes_allocated());
      if (batch == nullptr) {
        break;
      }
      ++batches;
    }
  }
  EXPECT_EQ(batches, kRowGroups);
  EXPECT_GT(pool.max_memory(), kRowsPerGroup * int64_t{kValueBytes});  // a row group's values
  EXPECT_EQ(pool.bytes_allocated(), 0);
  EXPECT_LT(most - before, file_bytes / 4)
      << "the scan held " << (most - before) << " bytes of a " << file_bytes << "-byte file";
}

TEST_F(ParquetScanTest, FilesInSortedOrder) {
  WriteNumbers("part-2.parquet", 30, 5, 2);
  WriteNumbers("part-0.parquet", 0, 10, 4);
  WriteNumbers("part-1.parquet", 10, 20, 7);
  auto table = ParquetTable::Open({(dir_ / "part-*.parquet").string()});
  ASSERT_TRUE(table.ok()) << table.status().ToString();
  const Scanned s = Scan(**table, {1, 0}, 3);
  ASSERT_NE(s.table, nullptr);
  EXPECT_EQ(s.table->num_rows(), 35);
  EXPECT_EQ(Int64s(*s.table, 1), NumbersA(0, 35));
  EXPECT_EQ(Int64s(*s.table, 0), NumbersB(0, 35));
}

TEST_F(ParquetScanTest, ProjectionOrderIsTheRequestedOrder) {
  auto table = ParquetTable::Open({WriteNumbers("a.parquet", 3, 4, 10)});
  ASSERT_TRUE(table.ok()) << table.status().ToString();
  const Scanned b_then_a = Scan(**table, {1, 0}, 64);
  ASSERT_NE(b_then_a.table, nullptr);
  ASSERT_EQ(b_then_a.schema->num_fields(), 2);
  EXPECT_EQ(b_then_a.schema->field(0)->name(), "b");
  EXPECT_EQ(b_then_a.schema->field(1)->name(), "a");
  EXPECT_EQ(Int64s(*b_then_a.table, 0), NumbersB(3, 4));
  EXPECT_EQ(Int64s(*b_then_a.table, 1), NumbersA(3, 4));
  const Scanned only_b = Scan(**table, {1}, 64);
  ASSERT_NE(only_b.table, nullptr);
  ASSERT_EQ(only_b.schema->num_fields(), 1);
  EXPECT_EQ(Int64s(*only_b.table, 0), NumbersB(3, 4));
}

TEST_F(ParquetScanTest, NoFieldsGivesRowCountsOnly) {
  WriteNumbers("a.parquet", 0, 7, 3);
  WriteNumbers("b.parquet", 7, 2, 3);
  auto table = ParquetTable::Open({(dir_ / "*.parquet").string()});
  ASSERT_TRUE(table.ok()) << table.status().ToString();
  const Scanned s = Scan(**table, {}, 4);
  ASSERT_NE(s.table, nullptr);
  EXPECT_EQ(s.schema->num_fields(), 0);
  EXPECT_EQ(s.table->num_rows(), 9);
  for (const int64_t rows : s.batch_rows) {
    EXPECT_LE(rows, 4);
  }
}

TEST_F(ParquetScanTest, FilterSupportRequiresCompatibleStorageInEveryFile) {
  const auto decimal = arrow::decimal128(15, 2);
  arrow::Decimal128Builder cost(decimal);
  ASSERT_TRUE(cost.Append(arrow::Decimal128(-123)).ok());
  const auto data = arrow::Table::Make(
      arrow::schema({arrow::field("k", arrow::int32()), arrow::field("cost", decimal)}),
      {Build<arrow::Int32Builder, int32_t>(std::vector<int32_t>{1}), cost.Finish().ValueOrDie()});
  const auto integer = Write("integer.parquet", data, 1, /*store_schema=*/false,
                             /*decimals_as_integers=*/true);
  const auto bytes = Write("bytes.parquet", data, 1);
  const auto supported = ParquetTable::Open({integer});
  ASSERT_TRUE(supported.ok()) << supported.status();
  EXPECT_TRUE((*supported)->supports_scan_filter({0, 1}));

  for (const bool integer_first : {true, false}) {
    SCOPED_TRACE(integer_first);
    const auto table =
        integer_first ? ParquetTable::Open({integer, bytes}) : ParquetTable::Open({bytes, integer});
    ASSERT_TRUE(table.ok()) << table.status();
    TraceRecorder sink;
    plan::PlannerTrace trace(sink, {.rule = "filtered_reader"});
    trace.Start();
    const auto traced = (*table)->WithTrace(std::make_shared<plan::StorageTrace>(trace, 1));
    EXPECT_TRUE(traced->supports_scan_filter({0}));
    EXPECT_FALSE(traced->supports_scan_filter({0, 1}));
    trace.Finish(true);
    const auto* blocked = sink.Find("filtered_reader", "decimal_non_integer");
    ASSERT_NE(blocked, nullptr);
    EXPECT_EQ(Fact(*blocked, "field"), 1);
    EXPECT_EQ(Fact(*blocked, "physical_type"), parquet::Type::FIXED_LEN_BYTE_ARRAY);

    const Scanned result = ScanParts(**table, {0, 1}, 1);
    ASSERT_NE(result.table, nullptr);
    EXPECT_EQ(Texts(*result.table, 1), (std::vector<std::string>{"-1.23", "-1.23"}));
  }
}

TEST_F(ParquetScanTest, TracesLeafProjectionAndFirstIncompatibleFilterField) {
  const auto x = Build<arrow::Int32Builder, int32_t>(std::vector<int32_t>{1, 2});
  const auto nested = arrow::StructArray::Make({x, x}, std::vector<std::string>{"x", "y"});
  ASSERT_TRUE(nested.ok());
  const auto f = Build<arrow::FloatBuilder, float>(std::vector<float>{1.5F, 2.5F});
  const auto decimal = arrow::decimal128(38, 0);
  arrow::Decimal128Builder d(decimal);
  ASSERT_TRUE(d.Append(arrow::Decimal128(42)).ok());
  ASSERT_TRUE(d.AppendNull().ok());
  const auto data = arrow::Table::Make(
      arrow::schema({arrow::field("st", (*nested)->type()), arrow::field("f", arrow::float32()),
                     arrow::field("wide", decimal)}),
      {*nested, f, d.Finish().ValueOrDie()});
  const auto table = ParquetTable::Open({Write("nested.parquet", data, 1)});
  ASSERT_TRUE(table.ok()) << table.status();
  TraceRecorder sink;
  plan::PlannerTrace trace(sink);
  trace.Start();
  const auto traced = (*table)->WithTrace(std::make_shared<plan::StorageTrace>(trace, 1));
  EXPECT_TRUE(traced->supports_scan_filter({1}));
  EXPECT_FALSE(traced->supports_scan_filter({1, 0, 2}));
  EXPECT_EQ(sink.Find("filtered_reader", "decimal_non_integer"), nullptr);
  EXPECT_FALSE(traced->supports_scan_filter({2}));
  EXPECT_FALSE(traced->supports_scan_filter({-1}));
  const Scanned projected = Scan(*traced, {1, 0}, 1);
  ASSERT_NE(projected.table, nullptr);
  EXPECT_EQ(projected.table->num_rows(), 2);
  auto counts = traced->ScanPart(1, {}, 1, arrow::default_memory_pool());
  ASSERT_TRUE(counts.ok());
  EXPECT_EQ(CountRows(**counts), 1);
  trace.Finish(true);

  EXPECT_NE(sink.Find("filtered_reader", "supported"), nullptr);
  EXPECT_NE(sink.Find("filtered_reader", "invalid_field"), nullptr);
  const auto* blocked = sink.Find("filtered_reader", "no_flat_leaf");
  ASSERT_NE(blocked, nullptr);
  EXPECT_EQ(blocked->outcome, plan::TraceOutcome::kRejected);
  EXPECT_EQ(Fact(*blocked, "field"), 0);
  EXPECT_EQ(Fact(*blocked, "leaf"), -1);
  const auto* encoded = sink.Find("filtered_reader", "decimal_non_integer");
  ASSERT_NE(encoded, nullptr);
  EXPECT_EQ(Fact(*encoded, "leaf"), 3);
  EXPECT_EQ(Fact(*encoded, "physical_type"), parquet::Type::FIXED_LEN_BYTE_ARRAY);
  const auto* widened = sink.Find("projection", "float_to_double");
  ASSERT_NE(widened, nullptr);
  EXPECT_EQ(Fact(*widened, "field"), 1);
  EXPECT_EQ(Fact(*widened, "slot"), 0);
  EXPECT_EQ(Fact(*widened, "leaf"), 2);
  EXPECT_EQ(Fact(*widened, "storage_type"), arrow::Type::FLOAT);
  EXPECT_EQ(Fact(*widened, "engine_type"), arrow::Type::DOUBLE);
  std::vector<int64_t> leaves;
  for (const auto& event : sink.events) {
    if (event.rule == "projection" && event.reason == "direct") {
      EXPECT_EQ(Fact(event, "slot"), 1);
      EXPECT_EQ(Fact(event, "leaf_count"), 2);
      leaves.push_back(Fact(event, "leaf").value_or(-1));
    }
  }
  EXPECT_EQ(leaves, (std::vector<int64_t>{0, 1}));
  const auto* rows = sink.Find("projection", "row_counts_only");
  ASSERT_NE(rows, nullptr);
  EXPECT_EQ(Fact(*rows, "part"), 1);
}

// Top-level field indices are not Parquet leaf column indices: a struct before a column shifts
// the column's leaf index.
TEST_F(ParquetScanTest, NestedFieldsShiftLeafIndices) {
  const auto x = Build<arrow::Int32Builder, int32_t>(std::vector<int32_t>{1, 2, 3});
  const auto y = Build<arrow::Int32Builder, int32_t>(std::vector<int32_t>{4, 5, 6});
  auto st = arrow::StructArray::Make({x, y}, std::vector<std::string>{"x", "y"});
  ASSERT_TRUE(st.ok());
  const auto z = Build<arrow::Int64Builder, int64_t>(std::vector<int64_t>{7, 8, 9});
  auto data = arrow::Table::Make(
      arrow::schema({arrow::field("st", (*st)->type()), arrow::field("z", arrow::int64())}),
      {*st, z});
  auto table = ParquetTable::Open({Write("nested.parquet", data, 2)});
  ASSERT_TRUE(table.ok()) << table.status().ToString();
  EXPECT_TRUE(plan::FromArrow(*(*table)->schema()->field(0)->type()).status().IsNotImplemented());
  const Scanned z_only = Scan(**table, {1}, 64);
  ASSERT_NE(z_only.table, nullptr);
  EXPECT_EQ(Int64s(*z_only.table, 0), (std::vector<std::optional<int64_t>>{7, 8, 9}));
  // An unsupported column still scans in its storage type (every leaf of it).
  const Scanned both = Scan(**table, {1, 0}, 64);
  ASSERT_NE(both.table, nullptr);
  EXPECT_EQ(both.schema->field(1)->type()->id(), arrow::Type::STRUCT);
  EXPECT_EQ(Int64s(*both.table, 0), (std::vector<std::optional<int64_t>>{7, 8, 9}));
  // Statistics come from z's own leaf (leaf 2), not from leaf 1 (st.y); the struct has none.
  for (const auto& [part, min, max] :
       std::vector<std::tuple<int64_t, int64_t, int64_t>>{{0, 7, 8}, {1, 9, 9}}) {
    const auto stats = (*table)->part_stats(part, 1);
    ASSERT_TRUE(stats.has_value()) << part;
    const plan::PartStats got = stats.value_or(plan::PartStats{});
    EXPECT_EQ(got.min, std::optional<Int128>(min)) << part;
    EXPECT_EQ(got.max, std::optional<Int128>(max)) << part;
    EXPECT_FALSE((*table)->part_stats(part, 0).has_value()) << part;
  }
}

// Storage types become the engine view: strings -> binary (never validated as UTF-8), FLOAT ->
// DOUBLE, USMALLINT/INTEGER -> DATE with an override; NULLs survive every conversion.
TEST_F(ParquetScanTest, ConvertsToTheEngineView) {
  const std::vector<std::optional<std::string>> strings = {"a", std::nullopt, "", "\xff\xfe",
                                                           "Привет"};
  const std::vector<std::optional<uint16_t>> days16 = {15887, 0, std::nullopt, 65535, 1};
  const std::vector<std::optional<int32_t>> days32 = {-1, std::nullopt, 0, 2932896, -719528};
  const std::vector<std::optional<float>> floats = {1.5F, std::nullopt, -0.25F, 0.1F, 3e38F};
  const std::vector<std::optional<int16_t>> smalls = {-32768, 32767, std::nullopt, 0, -1};
  auto data = arrow::Table::Make(
      arrow::schema({
          arrow::field("utf8", arrow::utf8()),
          arrow::field("large_utf8", arrow::large_utf8()),
          arrow::field("large_binary", arrow::large_binary()),
          arrow::field("u16", arrow::uint16()),
          arrow::field("i32", arrow::int32()),
          arrow::field("f", arrow::float32()),
          arrow::field("i16", arrow::int16()),
          arrow::field("dt", arrow::date32()),
      }),
      {Build<arrow::StringBuilder, std::string>(strings),
       Build<arrow::LargeStringBuilder, std::string>(strings),
       Build<arrow::LargeBinaryBuilder, std::string>(strings),
       Build<arrow::UInt16Builder, uint16_t>(days16), Build<arrow::Int32Builder, int32_t>(days32),
       Build<arrow::FloatBuilder, float>(floats), Build<arrow::Int16Builder, int16_t>(smalls),
       Build<arrow::Date32Builder, int32_t>(days32)});
  // ARROW:schema keeps the large types (a Parquet reader gives binary/utf8 by default).
  const std::string path = Write("types.parquet", data, 2, /*store_schema=*/true);
  auto table = ParquetTable::Open(
      {path}, ParquetTableOptions{.overrides = {{.column = "U16"}, {.column = "i32"}}});
  ASSERT_TRUE(table.ok()) << table.status().ToString();
  const auto& schema = *(*table)->schema();
  const std::vector<std::shared_ptr<arrow::DataType>> engine_types = {
      arrow::binary(), arrow::binary(),  arrow::binary(), arrow::date32(),
      arrow::date32(), arrow::float64(), arrow::int16(),  arrow::date32()};
  ASSERT_EQ(schema.num_fields(), 8);
  for (int i = 0; i < schema.num_fields(); ++i) {
    EXPECT_TRUE(schema.field(i)->type()->Equals(*engine_types[static_cast<std::size_t>(i)]))
        << i << ": " << schema.field(i)->type()->ToString();
  }
  // Field order and output slots differ. Large strings need new offsets and both day
  // columns reach DATE, but only the unsigned one requires a value conversion.
  TraceRecorder sink;
  plan::PlannerTrace trace(sink, {.rule = "projection"});
  trace.Start();
  const auto traced = (*table)->WithTrace(std::make_shared<plan::StorageTrace>(trace, 1));
  const auto projection = Scan(*traced, {3, 4, 1, 2}, 1);
  ASSERT_NE(projection.table, nullptr);
  trace.Finish(true);
  std::vector<std::string_view> conversions;
  for (const auto& event : sink.events) {
    if (event.rule == "projection") {
      EXPECT_EQ(Fact(event, "slot"), conversions.size());
      conversions.push_back(event.reason);
    }
  }
  EXPECT_EQ(conversions, (std::vector<std::string_view>{"uint16_to_date32", "view",
                                                        "large_to_binary", "large_to_binary"}));
  EXPECT_EQ(Bytes(*projection.table, 2), strings);
  EXPECT_EQ(Bytes(*projection.table, 3), strings);
  for (const int64_t batch_size : {int64_t{1}, int64_t{3}, int64_t{64}}) {
    const Scanned s = Scan(**table, {0, 1, 2, 3, 4, 5, 6, 7}, batch_size);
    ASSERT_NE(s.table, nullptr);
    EXPECT_TRUE(s.schema->Equals(schema));
    EXPECT_EQ(Bytes(*s.table, 0), strings) << batch_size;
    EXPECT_EQ(Bytes(*s.table, 1), strings) << batch_size;
    EXPECT_EQ(Bytes(*s.table, 2), strings) << batch_size;
    EXPECT_EQ(Int64s(*s.table, 3),
              (std::vector<std::optional<int64_t>>{15887, 0, std::nullopt, 65535, 1}));
    EXPECT_EQ(Int64s(*s.table, 4),
              (std::vector<std::optional<int64_t>>{-1, std::nullopt, 0, 2932896, -719528}));
    const auto& d = static_cast<const arrow::DoubleArray&>(*s.table->column(5)->chunk(0));
    EXPECT_EQ(d.Value(0), 1.5);
    EXPECT_TRUE(d.IsNull(1));
    EXPECT_EQ(d.Value(2), -0.25);
    EXPECT_EQ(d.Value(3), static_cast<double>(0.1F));
    EXPECT_EQ(d.Value(4), static_cast<double>(3e38F));
    EXPECT_EQ(Int64s(*s.table, 6),
              (std::vector<std::optional<int64_t>>{-32768, 32767, std::nullopt, 0, -1}));
    EXPECT_EQ(Int64s(*s.table, 7),
              (std::vector<std::optional<int64_t>>{-1, std::nullopt, 0, 2932896, -719528}));
  }
}

// A DECIMAL column of at most 38 digits reads as decimal128(p, s) whatever its Parquet storage
// (INT32, INT64 or FIXED_LEN_BYTE_ARRAY) and whatever an ARROW:schema restores (decimal32,
// decimal64, decimal128 or decimal256): the engine's DECIMAL(p, s) (ADR 0021). Wider decimals stay
// unsupported.

TEST_F(ParquetScanTest, ReadsEveryDecimalStorage) {
  arrow::Decimal32Builder d9(arrow::decimal32(9, 2));
  arrow::Decimal64Builder d18(arrow::decimal64(18, 4));
  arrow::Decimal128Builder d38(arrow::decimal128(38, 10));
  arrow::Decimal256Builder d256(arrow::decimal256(38, 0));
  arrow::Decimal128Builder d15(arrow::decimal128(15, 2));
  arrow::Decimal256Builder wide(arrow::decimal256(40, 0));
  const auto ok = [](const arrow::Status& st) { ASSERT_TRUE(st.ok()) << st.ToString(); };
  const std::string nines38(38, '9');
  ok(d9.Append(arrow::Decimal32(999999999)));
  ok(d9.AppendNull());
  ok(d9.Append(arrow::Decimal32(-999999999)));
  ok(d9.Append(arrow::Decimal32(-5)));
  ok(d18.Append(arrow::Decimal64(999999999999999999)));
  ok(d18.Append(arrow::Decimal64(-1)));
  ok(d18.AppendNull());
  ok(d18.Append(arrow::Decimal64(-999999999999999999)));
  ok(d38.Append(arrow::Decimal128(nines38)));
  ok(d38.Append(arrow::Decimal128("-" + nines38)));
  ok(d38.Append(arrow::Decimal128(0)));
  ok(d38.AppendNull());
  ok(d256.AppendNull());
  ok(d256.Append(arrow::Decimal256("-" + nines38)));
  ok(d256.Append(arrow::Decimal256(nines38)));
  ok(d256.Append(arrow::Decimal256(7)));
  ok(d15.Append(arrow::Decimal128(-12345)));
  ok(d15.Append(arrow::Decimal128(999999999999999)));
  ok(d15.Append(arrow::Decimal128(0)));
  ok(d15.AppendNull());
  for (int i = 0; i < 4; ++i) {
    ok(wide.Append(arrow::Decimal256(i)));
  }
  const auto data = arrow::Table::Make(
      arrow::schema({arrow::field("d9", arrow::decimal32(9, 2)),
                     arrow::field("d18", arrow::decimal64(18, 4)),
                     arrow::field("d38", arrow::decimal128(38, 10)),
                     arrow::field("d256", arrow::decimal256(38, 0)),
                     arrow::field("d15", arrow::decimal128(15, 2)),
                     arrow::field("wide", arrow::decimal256(40, 0))}),
      {d9.Finish().ValueOrDie(), d18.Finish().ValueOrDie(), d38.Finish().ValueOrDie(),
       d256.Finish().ValueOrDie(), d15.Finish().ValueOrDie(), wide.Finish().ValueOrDie()});
  // A DECIMAL of at most 18 digits is decimal64 whatever width the file stored it as, and a wider
  // one is decimal128: the engine type follows plan::ToArrow and nothing else, which is the
  // invariant plan::Table::schema() states (ADR 0021's decimal64 item).
  const std::vector<std::shared_ptr<arrow::DataType>> engine_types = {
      arrow::decimal64(9, 2), arrow::decimal64(18, 4), arrow::decimal128(38, 10),
      arrow::decimal128(38, 0), arrow::decimal64(15, 2)};
  const std::vector<std::vector<std::string>> expected = {
      {"9999999.99", "null", "-9999999.99", "-0.05"},
      {"99999999999999.9999", "-0.0001", "null", "-99999999999999.9999"},
      {"9999999999999999999999999999.9999999999", "-9999999999999999999999999999.9999999999",
       "0E-10", "null"},
      {"null", "-" + nines38, nines38, "7"},
      {"-123.45", "9999999999999.99", "0.00", "null"}};
  {
    for (const bool store_schema : {false, true}) {
      for (const bool as_integers : {false, true}) {
        SCOPED_TRACE(std::format("ARROW:schema {}, integer storage {}", store_schema, as_integers));
        const std::string path =
            Write(std::format("decimals_{}_{}.parquet", store_schema, as_integers), data, 2,
                  store_schema, as_integers);
        auto table = ParquetTable::Open({path}, ParquetTableOptions{});
        ASSERT_TRUE(table.ok()) << table.status().ToString();
        const auto& schema = *(*table)->schema();
        for (std::size_t i = 0; i < engine_types.size(); ++i) {
          EXPECT_TRUE(schema.field(static_cast<int>(i))->type()->Equals(*engine_types[i]))
              << i << ": " << schema.field(static_cast<int>(i))->type()->ToString();
        }
        EXPECT_FALSE(plan::FromArrow(*schema.field(5)->type()).ok())
            << "a 40-digit decimal stays unsupported";
        TraceRecorder sink;
        plan::PlannerTrace trace(sink, {.rule = "projection"});
        trace.Start();
        const auto traced = (*table)->WithTrace(std::make_shared<plan::StorageTrace>(trace, 1));
        const auto projection = Scan(*traced, {0, 3, 4}, 2);
        ASSERT_NE(projection.table, nullptr);
        trace.Finish(true);
        EXPECT_EQ(Texts(*projection.table, 0), expected[0]);
        EXPECT_EQ(Texts(*projection.table, 1), expected[3]);
        EXPECT_EQ(Texts(*projection.table, 2), expected[4]);
        const auto* narrow = sink.Find("projection", "to_decimal64");
        ASSERT_NE(narrow, nullptr);
        EXPECT_EQ(Fact(*narrow, "engine_type"), arrow::Type::DECIMAL64);
        if (store_schema) {
          const auto* wide_result = sink.Find("projection", "to_decimal128");
          ASSERT_NE(wide_result, nullptr);
          EXPECT_EQ(Fact(*wide_result, "storage_type"), arrow::Type::DECIMAL256);
          EXPECT_EQ(Fact(*wide_result, "engine_type"), arrow::Type::DECIMAL128);
        }
        for (const int64_t batch_size : {int64_t{1}, int64_t{3}}) {
          const Scanned s = Scan(**table, {0, 1, 2, 3, 4}, batch_size);
          ASSERT_NE(s.table, nullptr);
          for (int c = 0; c < 5; ++c) {
            EXPECT_EQ(Texts(*s.table, c), expected[static_cast<std::size_t>(c)])
                << c << " " << batch_size;
          }
        }
      }
    }
  }
}

TEST_F(ParquetScanTest, EmptyFiles) {
  const std::string empty = WriteNumbers("a.parquet", 0, 0, 10);
  auto table = ParquetTable::Open({empty});
  ASSERT_TRUE(table.ok()) << table.status().ToString();
  EXPECT_EQ((*table)->exact_row_count(), 0);
  for (const std::vector<int>& fields : {std::vector<int>{0, 1}, std::vector<int>{}}) {
    const Scanned s = Scan(**table, fields, 8);
    ASSERT_NE(s.table, nullptr);
    EXPECT_TRUE(s.batch_rows.empty());
    EXPECT_EQ(s.table->num_rows(), 0);
  }
  // Between non-empty files.
  WriteNumbers("b.parquet", 0, 3, 10);
  WriteNumbers("c.parquet", 3, 2, 10);
  auto mixed = ParquetTable::Open({(dir_ / "*.parquet").string()});
  ASSERT_TRUE(mixed.ok()) << mixed.status().ToString();
  const Scanned s = Scan(**mixed, {0}, 8);
  ASSERT_NE(s.table, nullptr);
  EXPECT_EQ(Int64s(*s.table, 0), NumbersA(0, 5));
}

TEST_F(ParquetScanTest, InvalidRequests) {
  auto table = ParquetTable::Open({WriteNumbers("a.parquet", 0, 3, 10)});
  ASSERT_TRUE(table.ok()) << table.status().ToString();
  EXPECT_TRUE((*table)->Scan({2}, 8).status().IsInvalid());
  EXPECT_TRUE((*table)->Scan({-1}, 8).status().IsInvalid());
  EXPECT_TRUE((*table)->Scan({0, 1, 0}, 8).status().IsInvalid());
  EXPECT_TRUE((*table)->Scan({0}, 0).status().IsInvalid());
  EXPECT_TRUE((*table)->Scan({0}, -5).status().IsInvalid());
}

TEST_F(ParquetScanTest, CloseEndsTheScan) {
  auto table = ParquetTable::Open({WriteNumbers("a.parquet", 0, 10, 2)});
  ASSERT_TRUE(table.ok()) << table.status().ToString();
  auto reader = (*table)->Scan({0}, 2);
  ASSERT_TRUE(reader.ok()) << reader.status().ToString();
  std::shared_ptr<arrow::RecordBatch> batch;
  ASSERT_TRUE((*reader)->ReadNext(&batch).ok());
  ASSERT_NE(batch, nullptr);
  ASSERT_TRUE((*reader)->Close().ok());
  ASSERT_TRUE((*reader)->ReadNext(&batch).ok());
  EXPECT_EQ(batch, nullptr);
}

// Files that change or break after Open are I/O errors naming the file, never exceptions.
TEST_F(ParquetScanTest, BrokenFilesAreIOErrors) {
  const std::string a = WriteNumbers("a.parquet", 0, 4, 2);
  const std::string b = WriteNumbers("b.parquet", 4, 4, 2);
  auto table = ParquetTable::Open({a, b});
  ASSERT_TRUE(table.ok()) << table.status().ToString();
  const auto scan_error = [&](const std::vector<int>& fields) {
    auto reader = (*table)->Scan(fields, 3);
    EXPECT_TRUE(reader.ok()) << reader.status().ToString();
    arrow::Status st;
    while (reader.ok() && st.ok()) {
      std::shared_ptr<arrow::RecordBatch> batch;
      st = (*reader)->ReadNext(&batch);
      if (st.ok() && batch == nullptr) {
        break;
      }
    }
    return st;
  };
  // b.parquet is no longer a Parquet file.
  std::ofstream(b, std::ios::trunc) << "this is not a parquet file";
  arrow::Status st = scan_error({0, 1});
  EXPECT_TRUE(st.IsIOError()) << st.ToString();
  EXPECT_NE(st.message().find("b.parquet"), std::string::npos) << st.ToString();
  // b.parquet holds other types now.
  auto other = arrow::Table::Make(
      arrow::schema({arrow::field("a", arrow::utf8()), arrow::field("b", arrow::int32())}),
      {Build<arrow::StringBuilder, std::string>(std::vector<std::string>{"x"}),
       Build<arrow::Int32Builder, int32_t>(std::vector<int32_t>{1})});
  Write("b.parquet", other, 10);
  st = scan_error({0});
  EXPECT_TRUE(st.IsIOError()) << st.ToString();
  EXPECT_NE(st.message().find("changed"), std::string::npos) << st.ToString();
  // b.parquet has fewer fields now.
  auto narrower = arrow::Table::Make(arrow::schema({arrow::field("a", arrow::int64())}),
                                     {Build<arrow::Int64Builder, int64_t>(Sequence(0, 2))});
  Write("b.parquet", narrower, 10);
  st = scan_error({1});
  EXPECT_TRUE(st.IsIOError()) << st.ToString();
  // b.parquet is gone.
  fs::remove(b);
  st = scan_error({0});
  EXPECT_TRUE(st.IsIOError()) << st.ToString();
  // And a scan of NO fields, which carries only row counts and is as much a read as any other: its
  // error names the file and says so rather than naming a column it never asked for.
  st = scan_error({});
  EXPECT_TRUE(st.IsIOError()) << st.ToString();
  EXPECT_NE(st.message().find("no columns"), std::string::npos) << st.ToString();
}

// Corrupt data pages behind an intact footer: Open succeeds, the scan fails with an IOError that
// names the file.
TEST_F(ParquetScanTest, CorruptDataPagesAreIOErrors) {
  const std::string path = WriteNumbers("a.parquet", 0, 1000, 1000);
  auto table = ParquetTable::Open({path});
  ASSERT_TRUE(table.ok()) << table.status().ToString();
  {
    // The first column chunk starts right after the 4-byte magic "PAR1".
    std::fstream file(path, std::ios::in | std::ios::out | std::ios::binary);
    file.seekp(4);
    const std::string garbage(64, '\xFF');
    file.write(garbage.data(), static_cast<std::streamsize>(garbage.size()));
  }
  auto reader = (*table)->Scan({0, 1}, 100);
  ASSERT_TRUE(reader.ok()) << reader.status().ToString();
  arrow::Status st;
  std::shared_ptr<arrow::RecordBatch> batch;
  do {
    st = (*reader)->ReadNext(&batch);
  } while (st.ok() && batch != nullptr);
  EXPECT_TRUE(st.IsIOError()) << st.ToString();
  EXPECT_NE(st.message().find("a.parquet"), std::string::npos) << st.ToString();
}

// Column type overrides: DATE only, on USMALLINT, INTEGER or DATE columns.
TEST_F(ParquetScanTest, ColumnOverridesAreChecked) {
  const auto x = Build<arrow::Int32Builder, int32_t>(std::vector<int32_t>{1, 2});
  auto st = arrow::StructArray::Make({x}, std::vector<std::string>{"x"});
  ASSERT_TRUE(st.ok());
  auto data = arrow::Table::Make(
      arrow::schema({arrow::field("day", arrow::date32()), arrow::field("n", arrow::uint16()),
                     arrow::field("st", (*st)->type())}),
      {Build<arrow::Date32Builder, int32_t>(std::vector<int32_t>{15887, 15888}),
       Build<arrow::UInt16Builder, uint16_t>(std::vector<uint16_t>{1, 2}), *st});
  const std::string path = Write("types.parquet", data, 10);
  // A DATE column read as DATE: nothing to convert.
  auto dated = ParquetTable::Open({path}, ParquetTableOptions{.overrides = {{.column = "DAY"}}});
  ASSERT_TRUE(dated.ok()) << dated.status().ToString();
  EXPECT_EQ((*dated)->schema()->field(0)->type()->id(), arrow::Type::DATE32);
  const Scanned s = Scan(**dated, {0}, 8);
  ASSERT_NE(s.table, nullptr);
  EXPECT_EQ(Int64s(*s.table, 0), (std::vector<std::optional<int64_t>>{15887, 15888}));
  // Only DATE is an override target, and only integer day numbers can be read as dates.
  EXPECT_TRUE(ParquetTable::Open(
                  {path}, ParquetTableOptions{.overrides = {{.column = "n",
                                                             .type = plan::LogicalType::kBigInt}}})
                  .status()
                  .IsInvalid());
  EXPECT_TRUE(ParquetTable::Open({path}, ParquetTableOptions{.overrides = {{.column = "st"}}})
                  .status()
                  .IsInvalid());
}

// ---- parts: one per row group with rows, scanned one at a time ----

std::vector<std::optional<int64_t>> PartRows(const plan::Table& table) {
  std::vector<std::optional<int64_t>> out;
  out.reserve(static_cast<std::size_t>(table.num_parts()));
  for (int64_t part = 0; part < table.num_parts(); ++part) {
    out.push_back(table.part_rows(part));
  }
  return out;
}

TEST_F(ParquetScanTest, PartsAreRowGroupsInFileOrder) {
  WriteNumbers("part-0.parquet", 0, 10, 3);
  WriteNumbers("part-1.parquet", 10, 0, 3);  // no rows: no part
  WriteNumbers("part-2.parquet", 10, 7, 7);
  WriteNumbers("part-3.parquet", 17, 5, 2);
  auto table = ParquetTable::Open({(dir_ / "part-*.parquet").string()});
  ASSERT_TRUE(table.ok()) << table.status().ToString();
  EXPECT_EQ((*table)->num_parts(), 8);
  EXPECT_EQ(PartRows(**table), (std::vector<std::optional<int64_t>>{3, 3, 3, 1, 7, 2, 2, 1}));
  EXPECT_EQ((*table)->exact_row_count(), 22);
  for (const std::vector<int>& fields :
       {std::vector<int>{0, 1}, std::vector<int>{1}, std::vector<int>{}}) {
    for (const int64_t batch_size : {int64_t{1}, int64_t{2}, int64_t{64}}) {
      const Scanned whole = Scan(**table, fields, batch_size);
      const Scanned parts = ScanParts(**table, fields, batch_size);
      ASSERT_NE(whole.table, nullptr);
      ASSERT_NE(parts.table, nullptr);
      EXPECT_TRUE(parts.schema->Equals(*whole.schema));
      EXPECT_EQ(parts.table->num_rows(), 22);
      EXPECT_TRUE(parts.table->Equals(*whole.table)) << batch_size;
    }
  }
}

// With no projected columns, the only Arrow-buffer read is footer validation. Its allocation
// volume must depend on files and scan contexts, rather than the number of row-group readers.
TEST_F(ParquetScanTest, ScanContextValidatesEachFileOnce) {
  WriteNumbers("a.parquet", 0, 16, 2);
  WriteNumbers("b.parquet", 16, 10, 2);
  auto table = ParquetTable::Open({(dir_ / "*.parquet").string()});
  ASSERT_TRUE(table.ok()) << table.status().ToString();
  ASSERT_EQ((*table)->num_parts(), 13);

  arrow::ProxyMemoryPool baseline(arrow::default_memory_pool());
  {
    auto reader = (*table)->Scan({}, 2, &baseline);
    ASSERT_TRUE(reader.ok()) << reader.status().ToString();
    EXPECT_EQ(CountRows(**reader), 26);
  }
  const int64_t footer_bytes = baseline.total_bytes_allocated();
  ASSERT_GT(footer_bytes, 0);
  EXPECT_EQ(baseline.bytes_allocated(), 0);

  arrow::ProxyMemoryPool pool(arrow::default_memory_pool());
  auto context = std::make_shared<plan::ScanContext>();
  const auto scan_parts = [&](const std::shared_ptr<plan::ScanContext>& scan_context) {
    int64_t rows = 0;
    for (int64_t part = 0; part < (*table)->num_parts(); ++part) {
      auto reader = (*table)->ScanPart(part, {}, 2, &pool, scan_context);
      ASSERT_TRUE(reader.ok()) << reader.status().ToString();
      rows += CountRows(**reader);
    }
    EXPECT_EQ(rows, 26);
  };
  scan_parts(context);
  EXPECT_EQ(pool.total_bytes_allocated(), footer_bytes);
  scan_parts(context);
  EXPECT_EQ(pool.total_bytes_allocated(), footer_bytes);
  scan_parts(std::make_shared<plan::ScanContext>());
  EXPECT_EQ(pool.total_bytes_allocated(), 2 * footer_bytes);
  EXPECT_EQ(pool.bytes_allocated(), 0);
}

TEST_F(ParquetScanTest, ScanContextFinishesOnlyUsedFilesWithTheCurrentPool) {
  const std::string first = WriteNumbers("a.parquet", 0, 8, 2);
  const std::string second = WriteNumbers("b.parquet", 8, 10, 2);
  const std::string unused = WriteNumbers("unused.parquet", 18, 8, 2);
  auto table = ParquetTable::Open({first, second, unused});
  ASSERT_TRUE(table.ok()) << table.status().ToString();
  auto context = std::make_shared<plan::ScanContext>();
  auto scan_pool = std::make_unique<arrow::ProxyMemoryPool>(arrow::default_memory_pool());
  int64_t rows = 0;
  for (int64_t part = 0; part < 9; ++part) {
    auto reader = (*table)->ScanPart(part, {}, 2, scan_pool.get(), context);
    ASSERT_TRUE(reader.ok()) << reader.status().ToString();
    rows += CountRows(**reader);
  }
  EXPECT_EQ(rows, 18);
  const int64_t footer_bytes = scan_pool->total_bytes_allocated();
  ASSERT_GT(footer_bytes, 0);
  EXPECT_EQ(scan_pool->bytes_allocated(), 0);
  scan_pool.reset();

  // A file with no scanned part must not be opened by the final check. All used files are
  // checked again even with unchanged timestamps, allocating through the final check's pool.
  ASSERT_TRUE(fs::remove(unused));
  arrow::ProxyMemoryPool finish_pool(arrow::default_memory_pool());
  const arrow::Status status = context->Finish(&finish_pool);
  ASSERT_TRUE(status.ok()) << status.ToString();
  EXPECT_EQ(finish_pool.total_bytes_allocated(), footer_bytes);
  EXPECT_EQ(finish_pool.bytes_allocated(), 0);
}

TEST_F(ParquetScanTest, FailedFinalOpenIsSeparateFromAFirstOpenAndAnUnusedFile) {
  const auto used = WriteNumbers("used.parquet", 0, 4, 2);
  const auto unused = WriteNumbers("unused.parquet", 0, 2, 2);
  TraceRecorder sink;
  plan::PlannerTrace trace(sink, {.rule = "validation"});
  trace.Start();
  auto source = ParquetTable::Open({unused, used});
  ASSERT_TRUE(source.ok()) << source.status();
  const auto table = (*source)->WithTrace(std::make_shared<plan::StorageTrace>(trace, 1));
  auto context = std::make_shared<plan::ScanContext>();
  auto* pool = arrow::default_memory_pool();
  {
    auto part = table->ScanPart(1, {}, 2, pool, context);
    ASSERT_TRUE(part.ok()) << part.status();
    EXPECT_EQ(CountRows(**part), 2);
  }
  ASSERT_TRUE(fs::remove(used));
  ASSERT_TRUE(fs::remove(unused));
  EXPECT_TRUE(context->Finish(pool).IsIOError());
  auto all = table->Scan({}, 2, pool);
  ASSERT_TRUE(all.ok()) << all.status();
  std::shared_ptr<arrow::RecordBatch> batch;
  EXPECT_TRUE((*all)->ReadNext(&batch).IsIOError());
  trace.Finish(false);
  const auto* skip = sink.Find("validation", "unused_file");
  ASSERT_NE(skip, nullptr);
  EXPECT_EQ(skip->outcome, plan::TraceOutcome::kSkipped);
  EXPECT_EQ(Fact(*skip, "file"), 0);
  const auto* final_open = sink.Find("validation", "final_open_file");
  ASSERT_NE(final_open, nullptr);
  EXPECT_EQ(final_open->outcome, plan::TraceOutcome::kFailed);
  EXPECT_EQ(Fact(*final_open, "file"), 1);
  EXPECT_EQ(Fact(*final_open, "part"), -1);
  const auto* initial = sink.Find("validation", "open_file");
  ASSERT_NE(initial, nullptr);
  EXPECT_EQ(initial->outcome, plan::TraceOutcome::kFailed);
  EXPECT_EQ(Fact(*initial, "file"), 0);
  EXPECT_EQ(Fact(*initial, "part"), -1);
}

TEST_F(ParquetScanTest, ScanContextFinishPartsValidateIndividualFiles) {
  const std::string first = WriteNumbers("a.parquet", 0, 4, 2);
  const std::string second = WriteNumbers("b.parquet", 4, 4, 2);
  auto table = ParquetTable::Open({first, second});
  ASSERT_TRUE(table.ok()) << table.status().ToString();
  ASSERT_EQ((*table)->num_parts(), 4);
  auto context = std::make_shared<plan::ScanContext>();
  {
    auto reader = (*table)->Scan({}, 2, arrow::default_memory_pool(), context);
    ASSERT_TRUE(reader.ok()) << reader.status().ToString();
    EXPECT_EQ(CountRows(**reader), 8);
  }
  auto state = context->Get(**table);
  ASSERT_TRUE(state.ok()) << state.status().ToString();
  ASSERT_NE(*state, nullptr);
  EXPECT_EQ((*state)->num_finish_parts(), 2);  // Final pieces are files, not row groups.
  {
    std::ofstream append(second, std::ios::app | std::ios::binary);
    append << "changed";
    ASSERT_TRUE(append.good());
  }
  arrow::ProxyMemoryPool pool(arrow::default_memory_pool());
  EXPECT_TRUE((*state)->FinishPart(-1, &pool).IsInvalid());
  EXPECT_TRUE((*state)->FinishPart(2, &pool).IsInvalid());
  EXPECT_EQ(pool.total_bytes_allocated(), 0);
  const arrow::Status unchanged = (*state)->FinishPart(0, &pool);
  EXPECT_TRUE(unchanged.ok()) << unchanged.ToString();
  EXPECT_GT(pool.total_bytes_allocated(), 0);
  const arrow::Status changed = (*state)->FinishPart(1, &pool);
  EXPECT_TRUE(changed.IsIOError()) << changed.ToString();
  EXPECT_NE(changed.message().find("b.parquet"), std::string::npos) << changed.ToString();
  EXPECT_EQ(pool.bytes_allocated(), 0);
}

TEST_F(ParquetScanTest, ScanContextDoesNotRetainQueryPool) {
  auto table = ParquetTable::Open({WriteNumbers("a.parquet", 0, 12, 4)});
  ASSERT_TRUE(table.ok()) << table.status().ToString();
  auto context = std::make_shared<plan::ScanContext>();
  auto first_pool = std::make_unique<arrow::ProxyMemoryPool>(arrow::default_memory_pool());
  {
    auto reader = (*table)->ScanPart(0, {0}, 2, first_pool.get(), context);
    ASSERT_TRUE(reader.ok()) << reader.status().ToString();
    EXPECT_EQ(CountRows(**reader), 4);
  }
  EXPECT_EQ(first_pool->bytes_allocated(), 0);
  const int64_t first_bytes = first_pool->total_bytes_allocated();
  ASSERT_GT(first_bytes, 0);
  arrow::ProxyMemoryPool second_pool(arrow::default_memory_pool());
  {
    auto reader = (*table)->ScanPart(1, {0}, 2, &second_pool, context);
    ASSERT_TRUE(reader.ok()) << reader.status().ToString();
    EXPECT_EQ(CountRows(**reader), 4);
  }
  EXPECT_GT(second_pool.total_bytes_allocated(), 0);
  EXPECT_EQ(second_pool.bytes_allocated(), 0);
  EXPECT_EQ(first_pool->total_bytes_allocated(), first_bytes);
  first_pool.reset();
  {
    auto reader = (*table)->Scan({0}, 2, &second_pool, context);
    ASSERT_TRUE(reader.ok()) << reader.status().ToString();
    context.reset();  // the reader also keeps its validation state alive independently
    EXPECT_EQ(CountRows(**reader), 12);
  }
  EXPECT_EQ(second_pool.bytes_allocated(), 0);
}

TEST_F(ParquetScanTest, ScanContextRevalidatesAnUnchangedFooterAfterStampChange) {
  const std::string path = WriteNumbers("a.parquet", 0, 8, 2);
  auto table = ParquetTable::Open({path});
  ASSERT_TRUE(table.ok()) << table.status().ToString();
  TraceRecorder sink;
  plan::PlannerTrace trace(sink, {.rule = "validation"});
  trace.Start();
  *table = (*table)->WithTrace(std::make_shared<plan::StorageTrace>(trace, 1));
  auto context = std::make_shared<plan::ScanContext>();
  arrow::ProxyMemoryPool pool(arrow::default_memory_pool());
  const auto scan_part = [&](int64_t part) {
    auto reader = (*table)->ScanPart(part, {}, 2, &pool, context);
    ASSERT_TRUE(reader.ok()) << reader.status().ToString();
    EXPECT_EQ(CountRows(**reader), 2);
  };
  scan_part(0);
  const int64_t footer_bytes = pool.total_bytes_allocated();
  ASSERT_GT(footer_bytes, 0);
  scan_part(1);
  EXPECT_EQ(pool.total_bytes_allocated(), footer_bytes);
  fs::last_write_time(path, fs::last_write_time(path) - std::chrono::hours(24));
  scan_part(2);
  EXPECT_EQ(pool.total_bytes_allocated(), 2 * footer_bytes);
  scan_part(3);
  EXPECT_EQ(pool.total_bytes_allocated(), 2 * footer_bytes);
  EXPECT_EQ(pool.bytes_allocated(), 0);
  ASSERT_TRUE(context->Finish(&pool).ok());
  trace.Finish(true);
  ASSERT_EQ(sink.events.size(), 7U);
  EXPECT_EQ(sink.events[1].reason, "first_footer");
  EXPECT_EQ(sink.events[2].reason, "reuse_version");
  EXPECT_EQ(sink.events[3].reason, "changed_version");
  EXPECT_EQ(Fact(sink.events[3], "part"), 2);
  EXPECT_EQ(sink.events[4].reason, "reuse_version");
  EXPECT_EQ(sink.events[5].reason, "final_footer");
  EXPECT_EQ(Fact(sink.events[5], "file"), 0);
}

// A part converts its columns to the engine view exactly as the scan of the whole table does.
TEST_F(ParquetScanTest, PartsConvertToTheEngineView) {
  const std::vector<std::optional<std::string>> strings = {"a", std::nullopt, "", "\xff", "bc"};
  const std::vector<std::optional<uint16_t>> days = {15887, 0, std::nullopt, 65535, 1};
  const std::vector<std::optional<float>> floats = {1.5F, std::nullopt, -0.25F, 0.1F, 3e38F};
  auto data = arrow::Table::Make(
      arrow::schema({arrow::field("s", arrow::utf8()), arrow::field("l", arrow::large_binary()),
                     arrow::field("day", arrow::uint16()), arrow::field("f", arrow::float32())}),
      {Build<arrow::StringBuilder, std::string>(strings),
       Build<arrow::LargeBinaryBuilder, std::string>(strings),
       Build<arrow::UInt16Builder, uint16_t>(days), Build<arrow::FloatBuilder, float>(floats)});
  const std::string path = Write("types.parquet", data, 2, /*store_schema=*/true);
  auto table = ParquetTable::Open({path}, ParquetTableOptions{.overrides = {{.column = "day"}}});
  ASSERT_TRUE(table.ok()) << table.status().ToString();
  EXPECT_EQ(PartRows(**table), (std::vector<std::optional<int64_t>>{2, 2, 1}));
  for (const int64_t batch_size : {int64_t{1}, int64_t{64}}) {
    const Scanned whole = Scan(**table, {3, 2, 1, 0}, batch_size);
    const Scanned parts = ScanParts(**table, {3, 2, 1, 0}, batch_size);
    ASSERT_NE(parts.table, nullptr);
    EXPECT_TRUE(parts.schema->Equals(*whole.schema));
    EXPECT_EQ(parts.schema->field(0)->type()->id(), arrow::Type::DOUBLE);
    EXPECT_EQ(parts.schema->field(1)->type()->id(), arrow::Type::DATE32);
    EXPECT_TRUE(parts.table->Equals(*whole.table)) << batch_size;
    EXPECT_EQ(Bytes(*parts.table, 3), strings);
  }
}

TEST_F(ParquetScanTest, TableWithoutRowsHasNoParts) {
  WriteNumbers("a.parquet", 0, 0, 4);
  WriteNumbers("b.parquet", 0, 0, 4);
  auto table = ParquetTable::Open({(dir_ / "*.parquet").string()});
  ASSERT_TRUE(table.ok()) << table.status().ToString();
  EXPECT_EQ((*table)->num_parts(), 0);
  EXPECT_EQ((*table)->part_rows(0), std::nullopt);
  EXPECT_TRUE((*table)->ScanPart(0, {0}, 8).status().IsInvalid());
}

TEST_F(ParquetScanTest, InvalidPartRequests) {
  auto table = ParquetTable::Open({WriteNumbers("a.parquet", 0, 5, 2)});
  ASSERT_TRUE(table.ok()) << table.status().ToString();
  ASSERT_EQ((*table)->num_parts(), 3);
  EXPECT_EQ((*table)->part_rows(-1), std::nullopt);
  EXPECT_EQ((*table)->part_rows(3), std::nullopt);
  EXPECT_TRUE((*table)->ScanPart(-1, {0}, 8).status().IsInvalid());
  EXPECT_TRUE((*table)->ScanPart(3, {0}, 8).status().IsInvalid());
  EXPECT_TRUE((*table)->ScanPart(1, {2}, 8).status().IsInvalid());
  EXPECT_TRUE((*table)->ScanPart(1, {0, 0}, 8).status().IsInvalid());
  EXPECT_TRUE((*table)->ScanPart(1, {0}, 0).status().IsInvalid());
}

// A scan reads a file with the footer read at Open: a file rewritten since then is an I/O error
// naming the file, for a part as for the whole table.
TEST_F(ParquetScanTest, FileChangedAfterOpenIsIOErrorForParts) {
  const std::string a = WriteNumbers("a.parquet", 0, 4, 2);
  const std::string b = WriteNumbers("b.parquet", 4, 4, 2);
  auto table = ParquetTable::Open({a, b});
  ASSERT_TRUE(table.ok()) << table.status().ToString();
  ASSERT_EQ((*table)->num_parts(), 4);
  auto context = std::make_shared<plan::ScanContext>();
  {
    auto reader = (*table)->Scan({0}, 8, arrow::default_memory_pool(), context);
    ASSERT_TRUE(reader.ok()) << reader.status().ToString();
    EXPECT_EQ(CountRows(**reader), 8);
  }
  WriteNumbers("b.parquet", 100, 50, 10);
  // Parts of a.parquet still read.
  auto reader = (*table)->ScanPart(1, {0}, 8, arrow::default_memory_pool(), context);
  ASSERT_TRUE(reader.ok()) << reader.status().ToString();
  std::shared_ptr<arrow::RecordBatch> batch;
  ASSERT_TRUE((*reader)->ReadNext(&batch).ok());
  ASSERT_NE(batch, nullptr);
  EXPECT_EQ(batch->num_rows(), 2);
  // Parts of b.parquet do not.
  reader = (*table)->ScanPart(2, {0}, 8, arrow::default_memory_pool(), context);
  ASSERT_TRUE(reader.ok()) << reader.status().ToString();
  const arrow::Status st = (*reader)->ReadNext(&batch);
  EXPECT_TRUE(st.IsIOError()) << st.ToString();
  EXPECT_NE(st.message().find("b.parquet"), std::string::npos) << st.ToString();
  EXPECT_NE(st.message().find("changed"), std::string::npos) << st.ToString();
}

// A file rewritten with the same size but other values (and so other statistics in its footer)
// is not decoded with the footer read at Open.
TEST_F(ParquetScanTest, SameSizeRewriteIsIOError) {
  const std::string path = WritePlainNumbers("a.parquet", 0);
  const std::string other = WritePlainNumbers("other.parquet", 1000);
  ASSERT_EQ(fs::file_size(path), fs::file_size(other));
  auto table = ParquetTable::Open({path});
  ASSERT_TRUE(table.ok()) << table.status().ToString();
  auto context = std::make_shared<plan::ScanContext>();
  {
    auto reader = (*table)->Scan({0}, 8, arrow::default_memory_pool(), context);
    ASSERT_TRUE(reader.ok()) << reader.status().ToString();
    EXPECT_EQ(CountRows(**reader), 100);
  }
  const auto original_time = fs::last_write_time(path);
  fs::copy_file(other, path, fs::copy_options::overwrite_existing);
  // Force a distinct stamp without sleeps or relying on the filesystem's timestamp resolution.
  fs::last_write_time(path, original_time - std::chrono::hours(24));
  for (const auto& scan_context :
       {context, std::make_shared<plan::ScanContext>(), std::shared_ptr<plan::ScanContext>{}}) {
    for (int64_t part = -1; part < (*table)->num_parts(); ++part) {
      auto reader =
          part < 0 ? (*table)->Scan({0}, 8, arrow::default_memory_pool(), scan_context)
                   : (*table)->ScanPart(part, {0}, 8, arrow::default_memory_pool(), scan_context);
      ASSERT_TRUE(reader.ok()) << reader.status().ToString();
      std::shared_ptr<arrow::RecordBatch> batch;
      const arrow::Status st = (*reader)->ReadNext(&batch);
      EXPECT_TRUE(st.IsIOError()) << part << ": " << st.ToString();
      EXPECT_NE(st.message().find("footer differs"), std::string::npos) << st.ToString();
      EXPECT_NE(st.message().find("a.parquet"), std::string::npos) << st.ToString();
    }
  }
}

TEST_F(ParquetScanTest, ScanContextDetectsSameSizeReplacement) {
  const std::string path = WritePlainNumbers("a.parquet", 0);
  const std::string replacement = WritePlainNumbers("replacement.parquet", 1000);
  ASSERT_EQ(fs::file_size(path), fs::file_size(replacement));
  fs::last_write_time(replacement, fs::last_write_time(path));
  auto table = ParquetTable::Open({path});
  ASSERT_TRUE(table.ok()) << table.status().ToString();
  auto context = std::make_shared<plan::ScanContext>();
  {
    auto reader = (*table)->ScanPart(0, {0}, 8, arrow::default_memory_pool(), context);
    ASSERT_TRUE(reader.ok()) << reader.status().ToString();
    EXPECT_EQ(CountRows(**reader), 50);
  }
  fs::rename(replacement, path);
  for (int64_t part = 0; part < (*table)->num_parts(); ++part) {
    auto reader = (*table)->ScanPart(part, {0}, 8, arrow::default_memory_pool(), context);
    ASSERT_TRUE(reader.ok()) << reader.status().ToString();
    std::shared_ptr<arrow::RecordBatch> batch;
    const arrow::Status st = (*reader)->ReadNext(&batch);
    EXPECT_TRUE(st.IsIOError()) << part << ": " << st.ToString();
    EXPECT_NE(st.message().find("footer differs"), std::string::npos) << st.ToString();
    EXPECT_NE(st.message().find("a.parquet"), std::string::npos) << st.ToString();
  }
}

TEST_F(ParquetScanTest, ScanContextFinishRejectsSameSizeRewriteAfterLastRead) {
  const std::string path = WritePlainNumbers("a.parquet", 0);
  const std::string replacement = WritePlainNumbers("replacement.parquet", 1000);
  ASSERT_EQ(fs::file_size(path), fs::file_size(replacement));
  auto table = ParquetTable::Open({path});
  ASSERT_TRUE(table.ok()) << table.status().ToString();
  auto context = std::make_shared<plan::ScanContext>();
  {
    auto reader = (*table)->ScanPart(0, {0}, 8, arrow::default_memory_pool(), context);
    ASSERT_TRUE(reader.ok()) << reader.status().ToString();
    EXPECT_EQ(CountRows(**reader), 50);
  }
  const auto original_time = fs::last_write_time(path);
  fs::copy_file(replacement, path, fs::copy_options::overwrite_existing);
  fs::last_write_time(path, original_time);
  // No reader opens after this rewrite. Finishing must compare the complete footer, without
  // relying on another part or a changed mtime to discover it.
  arrow::ProxyMemoryPool pool(arrow::default_memory_pool());
  const arrow::Status status = context->Finish(&pool);
  EXPECT_TRUE(status.IsIOError()) << status.ToString();
  EXPECT_NE(status.message().find("footer differs"), std::string::npos) << status.ToString();
  EXPECT_NE(status.message().find("a.parquet"), std::string::npos) << status.ToString();
  EXPECT_GT(pool.total_bytes_allocated(), 0);
  EXPECT_EQ(pool.bytes_allocated(), 0);
}

// The narrowing conversion's own cases (ADR 0021's decimal64 item). A BYTE_ARRAY decimal's length
// is not fixed, so this is the one storage that can carry more bytes than its precision implies --
// every other is sized to the precision and so cannot. That makes it the only way to reach the
// range check, and the reason the check exists.
//
// The same file also covers what else the conversion has to get right: a negative value, whose
// high bytes are the sign extension rather than zero; a NULL row, whose value bytes are not
// guaranteed to be anything; and a batch size below the row group, which hands the conversion a
// sliced offset.
TEST_F(ParquetScanTest, NarrowingAByteArrayDecimal) {
  using parquet::schema::GroupNode;
  using parquet::schema::PrimitiveNode;
  const auto column_of = [this](const std::string& name,
                                const std::vector<std::vector<uint8_t>>& rows) {
    const auto node =
        PrimitiveNode::Make("d", parquet::Repetition::OPTIONAL,
                            parquet::LogicalType::Decimal(15, 2), parquet::Type::BYTE_ARRAY);
    const auto schema = std::static_pointer_cast<GroupNode>(
        GroupNode::Make("schema", parquet::Repetition::REQUIRED, {node}));
    const std::string path = (dir_ / name).string();
    auto out = arrow::io::FileOutputStream::Open(path).ValueOrDie();
    auto writer = parquet::ParquetFileWriter::Open(out, schema);
    auto* values_out =
        static_cast<parquet::ByteArrayWriter*>(writer->AppendRowGroup()->NextColumn());
    std::vector<parquet::ByteArray> values;
    values.reserve(rows.size());
    for (const auto& row : rows) {
      values.emplace_back(static_cast<uint32_t>(row.size()), row.data());
    }
    // One NULL, written as definition level 0 after the values.
    std::vector<int16_t> definition(rows.size(), 1);
    definition.push_back(0);
    values_out->WriteBatch(static_cast<int64_t>(definition.size()), definition.data(), nullptr,
                           values.data());
    writer->Close();
    EXPECT_TRUE(out->Close().ok());
    return path;
  };

  {  // in range: a positive, a negative, and a NULL, over a sliced batch
    const std::string path =
        column_of("byte_array_ok.parquet", {{0x30, 0x39}, {0xFB}, {0x05, 0xF5, 0xE0, 0xFF}});
    {
      auto table = ParquetTable::Open({path}, ParquetTableOptions{});
      ASSERT_TRUE(table.ok()) << table.status().ToString();
      EXPECT_EQ((*table)->schema()->field(0)->type()->id(), arrow::Type::DECIMAL64);
      for (const int64_t batch_size : {int64_t{1}, int64_t{2}, int64_t{64}}) {
        const Scanned s = Scan(**table, {0}, batch_size);
        ASSERT_NE(s.table, nullptr) << batch_size;
        EXPECT_EQ(Texts(*s.table, 0),
                  (std::vector<std::string>{"123.45", "-0.05", "999999.99", "null"}))
            << batch_size;
      }
    }
  }
  {  // nine bytes: 2^64, which decimal128 holds and no int64 does
    const std::string path = column_of("byte_array_wide.parquet",
                                       {{0x01, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00}});
    // No wide arm here. A value past the column's declared precision makes an array Arrow's own
    // ValidateFull rejects, whatever width it is read at, so "this file reads today" is not a
    // claim worth making: it is malformed by Arrow's standard and not only by this engine's. What
    // the narrow arm has to do is name it rather than truncate it.
    auto table = ParquetTable::Open({path}, ParquetTableOptions{});
    ASSERT_TRUE(table.ok()) << table.status().ToString();
    // Drained by hand: the Scan helper asserts every read succeeds, which is the opposite of what
    // this half is about.
    auto reader = (*table)->Scan({0}, 8);
    ASSERT_TRUE(reader.ok()) << reader.status().ToString();
    std::shared_ptr<arrow::RecordBatch> batch;
    const arrow::Status st = (*reader)->ReadNext(&batch);
    EXPECT_FALSE(st.ok()) << "a value no int64 holds was read as one";
    EXPECT_NE(st.message().find("'d'"), std::string::npos) << st.ToString();
    // **An IOError, which is a kind and therefore a CLI exit code.** This used to be an `Invalid`
    // from io's own narrowing pass and is now the reader's own failure wrapped by `FileError`; the
    // header's contract is that every Parquet read failure leaves this module as an IOError, so the
    // new kind is the stated one and the old one was the exception. Asserted because the exit code
    // a malformed file produces is not something to discover from a diff.
    EXPECT_TRUE(st.IsIOError()) << st.ToString();
  }
}

// The column names in that message, which is all a reader of such a file has to go on: Arrow's own
// text names the decimal width it could not decode a value into and never the column it came from,
// so io adds the columns the read was asked for. Bounded, because a `SELECT *` over a wide table
// would otherwise put a schema in an error: four names and a count of the rest.
//
// **It pins the narrow decode target as well, and that is worth knowing rather than discovering.**
// This text is io wrapping the *reader's* failure, which is the path a value too wide for its
// target takes only because `ReaderProperties` asks for the smallest decimal (parquet_table.cc):
// with the wider target the reader accepts nine bytes and io's own narrowing pass answers instead,
// in its own words. So this case fails if that option is ever turned off -- which is the only
// signature that option has outside a measurement, every engine type and value being identical
// either way.
TEST_F(ParquetScanTest, AFailedReadNamesTheColumnsItWasAskedFor) {
  using parquet::schema::GroupNode;
  using parquet::schema::PrimitiveNode;
  // Six BYTE_ARRAY decimal columns, every one of them carrying the same nine bytes -- 2^64, which
  // no int64 holds, so the read of any of them fails. Nine bytes is a real file's shape: a writer
  // that stores a decimal as bytes is free to use more of them than the precision needs.
  parquet::schema::NodeVector nodes;
  for (int c = 0; c < 6; ++c) {
    nodes.push_back(PrimitiveNode::Make(std::format("c{}", c), parquet::Repetition::OPTIONAL,
                                        parquet::LogicalType::Decimal(15, 2),
                                        parquet::Type::BYTE_ARRAY));
  }
  const auto schema = std::static_pointer_cast<GroupNode>(
      GroupNode::Make("schema", parquet::Repetition::REQUIRED, nodes));
  const std::string path = (dir_ / "wide_byte_array.parquet").string();
  auto out = arrow::io::FileOutputStream::Open(path).ValueOrDie();
  auto writer = parquet::ParquetFileWriter::Open(out, schema);
  auto* group = writer->AppendRowGroup();
  const std::vector<std::uint8_t> nine = {0x01, 0, 0, 0, 0, 0, 0, 0, 0};
  for (int c = 0; c < 6; ++c) {
    auto* values_out = static_cast<parquet::ByteArrayWriter*>(group->NextColumn());
    const parquet::ByteArray value(static_cast<std::uint32_t>(nine.size()), nine.data());
    const std::int16_t definition = 1;
    values_out->WriteBatch(1, &definition, nullptr, &value);
  }
  writer->Close();
  ASSERT_TRUE(out->Close().ok());

  auto table = ParquetTable::Open({path}, ParquetTableOptions{});
  ASSERT_TRUE(table.ok()) << table.status().ToString();
  const auto fail = [&](const std::vector<int>& fields) {
    auto reader = (*table)->Scan(fields, 8);
    EXPECT_TRUE(reader.ok()) << reader.status().ToString();
    std::shared_ptr<arrow::RecordBatch> batch;
    return reader.ok() ? (*reader)->ReadNext(&batch).message() : std::string{};
  };
  {  // one column: singular, and the name
    const std::string message = fail({2});
    EXPECT_NE(message.find("column 'c2'"), std::string::npos) << message;
    EXPECT_EQ(message.find("columns"), std::string::npos) << message;
  }
  {  // three: plural, every one named, and no count
    const std::string message = fail({0, 1, 2});
    EXPECT_NE(message.find("columns 'c0', 'c1', 'c2'"), std::string::npos) << message;
    EXPECT_EQ(message.find("more"), std::string::npos) << message;
  }
  {  // four: the cap itself, every name and still no count
    const std::string message = fail({0, 1, 2, 3});
    EXPECT_NE(message.find("columns 'c0', 'c1', 'c2', 'c3'"), std::string::npos) << message;
    EXPECT_EQ(message.find("more"), std::string::npos) << message;
  }
  {  // five: one past it, so the count appears and is singular in number if not in words
    const std::string message = fail({0, 1, 2, 3, 4});
    EXPECT_NE(message.find("columns 'c0', 'c1', 'c2', 'c3' and 1 more"), std::string::npos)
        << message;
  }
  {  // six: four names and a count of the rest, so the message stays bounded
    const std::string message = fail({0, 1, 2, 3, 4, 5});
    EXPECT_NE(message.find("columns 'c0', 'c1', 'c2', 'c3' and 2 more"), std::string::npos)
        << message;
    EXPECT_EQ(message.find("'c4'"), std::string::npos) << message;
  }
  // Every one of them an IOError: the kind is what the CLI turns into an exit code.
  {
    auto reader = (*table)->Scan({0}, 8);
    ASSERT_TRUE(reader.ok()) << reader.status().ToString();
    std::shared_ptr<arrow::RecordBatch> batch;
    EXPECT_TRUE((*reader)->ReadNext(&batch).IsIOError());
  }
}

// A DECIMAL stored as BYTE_ARRAY (big-endian two's complement of any length, which other writers
// than Arrow's produce) reads as decimal128(p, s) too.
TEST_F(ParquetScanTest, ReadsByteArrayDecimals) {
  using parquet::schema::GroupNode;
  using parquet::schema::PrimitiveNode;
  const auto node =
      PrimitiveNode::Make("d", parquet::Repetition::OPTIONAL, parquet::LogicalType::Decimal(9, 2),
                          parquet::Type::BYTE_ARRAY);
  const auto schema = std::static_pointer_cast<GroupNode>(
      GroupNode::Make("schema", parquet::Repetition::REQUIRED, {node}));
  const std::string path = (dir_ / "byte_array_decimals.parquet").string();
  {
    auto out = arrow::io::FileOutputStream::Open(path).ValueOrDie();
    auto writer = parquet::ParquetFileWriter::Open(out, schema);
    auto* column = static_cast<parquet::ByteArrayWriter*>(writer->AppendRowGroup()->NextColumn());
    const std::vector<uint8_t> a = {0x30, 0x39};              // 12345
    const std::vector<uint8_t> b = {0xFB};                    // -5
    const std::vector<uint8_t> c = {0x05, 0xF5, 0xE0, 0xFF};  // 99999999
    const std::vector<parquet::ByteArray> values = {
        parquet::ByteArray(static_cast<uint32_t>(a.size()), a.data()),
        parquet::ByteArray(static_cast<uint32_t>(b.size()), b.data()),
        parquet::ByteArray(static_cast<uint32_t>(c.size()), c.data())};
    const std::vector<int16_t> definition = {1, 1, 0, 1};
    column->WriteBatch(4, definition.data(), nullptr, values.data());
    writer->Close();
    ASSERT_TRUE(out->Close().ok());
  }
  auto table = ParquetTable::Open({path}, ParquetTableOptions{});
  ASSERT_TRUE(table.ok()) << table.status().ToString();
  // Nine digits, so decimal64: the engine type follows plan::ToArrow and not the storage, which is
  // a BYTE_ARRAY here (ADR 0021's decimal64 item).
  EXPECT_TRUE((*table)->schema()->field(0)->type()->Equals(*arrow::decimal64(9, 2)))
      << (*table)->schema()->field(0)->type()->ToString();
  const Scanned s = Scan(**table, {0}, 3);
  ASSERT_NE(s.table, nullptr);
  EXPECT_EQ(Texts(*s.table, 0), (std::vector<std::string>{"123.45", "-0.05", "null", "999999.99"}));
}

// Statistics of a part (a row group) for skipping it: exact min, max and NULL count for
// integer-valued columns, in the engine view (a USMALLINT day number read as DATE keeps its value);
// nothing for other types, for a file written without statistics, or out of range.
TEST_F(ParquetScanTest, PartStatisticsOfIntegerColumns) {
  std::vector<std::optional<int64_t>> id;
  std::vector<std::optional<uint16_t>> day;
  std::vector<std::optional<int64_t>> sparse;  // NULL in the whole second row group
  std::vector<std::optional<double>> real;
  std::vector<std::optional<std::string>> text;
  std::vector<std::optional<int32_t>> days;  // INTEGER day numbers, read as DATE
  arrow::Decimal128Builder huge(arrow::decimal128(38, 0));
  arrow::Decimal128Builder small(arrow::decimal128(9, 2));  // stored as INT32
  arrow::Decimal128Builder mid(arrow::decimal128(15, 2));   // stored as INT64
  for (int64_t i = 0; i < 9; ++i) {
    days.emplace_back(static_cast<int32_t>(-3 + i));
    ASSERT_TRUE(huge.Append(arrow::Decimal128(-(i + 1))).ok());
    ASSERT_TRUE(small.Append(arrow::Decimal128(i * 125)).ok());
    ASSERT_TRUE(mid.Append(arrow::Decimal128(-i * 1999)).ok());
    id.emplace_back(100 + i);
    day.emplace_back(static_cast<uint16_t>(15000 + (i * 2)));
    sparse.push_back(i >= 3 && i < 6 ? std::nullopt : std::optional<int64_t>(-i));
    real.emplace_back(static_cast<double>(i) / 2);
    text.emplace_back(std::string(1, static_cast<char>('a' + i)));
  }
  const auto data = arrow::Table::Make(
      arrow::schema({arrow::field("id", arrow::int64()), arrow::field("day", arrow::uint16()),
                     arrow::field("sparse", arrow::int64()), arrow::field("real", arrow::float64()),
                     arrow::field("text", arrow::utf8()), arrow::field("days", arrow::int32()),
                     arrow::field("huge", arrow::decimal128(38, 0)),
                     arrow::field("small", arrow::decimal128(9, 2)),
                     arrow::field("mid", arrow::decimal128(15, 2))}),
      {Build<arrow::Int64Builder, int64_t>(id), Build<arrow::UInt16Builder, uint16_t>(day),
       Build<arrow::Int64Builder, int64_t>(sparse), Build<arrow::DoubleBuilder, double>(real),
       Build<arrow::StringBuilder, std::string>(text), Build<arrow::Int32Builder, int32_t>(days),
       huge.Finish().ValueOrDie(), small.Finish().ValueOrDie(), mid.Finish().ValueOrDie()});
  const std::string path = Write("stats.parquet", data, 3, /*store_schema=*/false,
                                 /*decimals_as_integers=*/true);
  auto table = ParquetTable::Open(
      {path}, ParquetTableOptions{.overrides = {{.column = "day"}, {.column = "days"}}});
  ASSERT_TRUE(table.ok()) << table.status().ToString();
  ASSERT_EQ((*table)->num_parts(), 3);
  const auto stats = [&](int64_t part, int field) { return (*table)->part_stats(part, field); };
  const auto expect = [&](int64_t part, int field, std::optional<int64_t> min,
                          std::optional<int64_t> max, int64_t nulls) {
    const auto got = stats(part, field);
    ASSERT_TRUE(got.has_value()) << part << " " << field;
    const plan::PartStats& s = got.value();
    EXPECT_EQ(s.min, min.has_value() ? std::optional<Int128>(*min) : std::nullopt);
    EXPECT_EQ(s.max, max.has_value() ? std::optional<Int128>(*max) : std::nullopt);
    EXPECT_EQ(s.null_count, nulls);
    EXPECT_EQ(s.rows, 3);
  };
  expect(1, 0, 103, 105, 0);
  expect(2, 1, 15012, 15016, 0);  // DATE read from USMALLINT day numbers
  expect(0, 5, -3, -1, 0);        // DATE read from INTEGER day numbers, before 1970
  expect(0, 2, -2, 0, 0);
  expect(1, 2, std::nullopt, std::nullopt, 3);  // every value NULL
  // A DECIMAL stored as INT32 or INT64 reports its unscaled min and max, which is what a predicate
  // or a sort bound on that column compares against (ADR 0021's part-statistics item). `small` is
  // i * 125 and `mid` is -i * 1999 over nine rows in three parts, so each part is its own window
  // and the two directions are both covered.
  expect(0, 7, 0, 250, 0);  // DECIMAL(9,2) as INT32, ascending
  expect(2, 7, 750, 1000, 0);
  expect(0, 8, -3998, 0, 0);  // DECIMAL(15,2) as INT64, descending
  expect(2, 8, -15992, -11994, 0);
  // Not from a FIXED_LEN_BYTE_ARRAY one, whatever its precision: its min and max are big-endian
  // two's complement that must be ordered as signed, and a writer that ordered them as unsigned
  // byte strings put the negatives at the wrong end -- which this reader cannot detect, because
  // either ordering is a valid byte string. 38 digits cannot be stored any other way.
  EXPECT_FALSE(stats(0, 6).has_value()) << "DECIMAL(38,0), a FIXED_LEN_BYTE_ARRAY";
  EXPECT_FALSE(stats(0, 3).has_value()) << "DOUBLE: NaN may be missing from min/max";
  EXPECT_FALSE(stats(0, 4).has_value()) << "VARCHAR: min/max may be truncated";
  EXPECT_FALSE(stats(3, 0).has_value());
  EXPECT_FALSE(stats(-1, 0).has_value());
  EXPECT_FALSE(stats(0, 9).has_value());

  // A file written without statistics never skips.
  const std::string bare = (dir_ / "bare.parquet").string();
  {
    auto out = arrow::io::FileOutputStream::Open(bare);
    ASSERT_TRUE(out.ok());
    const auto properties = parquet::WriterProperties::Builder().disable_statistics()->build();
    ASSERT_TRUE(
        parquet::arrow::WriteTable(*data, arrow::default_memory_pool(), *out, 3, properties).ok());
    ASSERT_TRUE((*out)->Close().ok());
  }
  auto plain = ParquetTable::Open({bare});
  ASSERT_TRUE(plain.ok()) << plain.status().ToString();
  EXPECT_FALSE((*plain)->part_stats(0, 0).has_value());
}

// parquet-cpp stores no distinct counts, not even for the dictionary-encoded chunks it writes by
// default, so its files give no distinct-count hints; nor do a nested field, a file without
// statistics, or a part or field out of range. The hints DuckDB writes are compared with DuckDB
// itself (harness.ParquetDistinctCountOracle).
TEST_F(ParquetScanTest, NoDistinctCountHints) {
  std::vector<std::optional<int64_t>> keys;
  std::vector<std::optional<std::string>> labels;
  for (int64_t i = 0; i < 10; ++i) {
    keys.emplace_back(i % 3);
    labels.push_back(i % 4 == 0 ? std::nullopt : std::optional("v" + std::to_string(i % 5)));
  }
  const auto x = Build<arrow::Int32Builder, int32_t>(std::vector<int32_t>(10, 7));
  auto nested = arrow::StructArray::Make({x}, std::vector<std::string>{"x"});
  ASSERT_TRUE(nested.ok()) << nested.status().ToString();
  const auto data = arrow::Table::Make(
      arrow::schema({arrow::field("st", (*nested)->type()), arrow::field("k", arrow::int64()),
                     arrow::field("label", arrow::utf8())}),
      {*nested, Build<arrow::Int64Builder, int64_t>(keys),
       Build<arrow::StringBuilder, std::string>(labels)});
  const std::string path = Write("hints.parquet", data, 4);
  const std::string bare = (dir_ / "bare.parquet").string();
  {
    auto out = arrow::io::FileOutputStream::Open(bare);
    ASSERT_TRUE(out.ok());
    const auto properties = parquet::WriterProperties::Builder().disable_statistics()->build();
    ASSERT_TRUE(
        parquet::arrow::WriteTable(*data, arrow::default_memory_pool(), *out, 4, properties).ok());
    ASSERT_TRUE((*out)->Close().ok());
  }
  for (const std::string& file : {path, bare}) {
    auto table = ParquetTable::Open({file});
    ASSERT_TRUE(table.ok()) << table.status().ToString();
    ASSERT_EQ((*table)->num_parts(), 3);
    for (int64_t part = -1; part <= 3; ++part) {
      for (int field = -1; field <= 3; ++field) {
        EXPECT_EQ((*table)->part_distinct_count(part, field), std::nullopt)
            << file << ": part " << part << ", field " << field;
      }
    }
  }
  // The file does have statistics: the hints are missing, not the statistics.
  auto table = ParquetTable::Open({path});
  ASSERT_TRUE(table.ok()) << table.status().ToString();
  EXPECT_TRUE((*table)->part_stats(0, 1).has_value());
}

}  // namespace
}  // namespace antb1::io
