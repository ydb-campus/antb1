#include "filtered_scan.h"

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <exception>
#include <limits>
#include <memory>
#include <new>
#include <numeric>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <type_traits>
#include <utility>
#include <vector>

#include <arrow/api.h>
#include <arrow/util/bit_run_reader.h>
#include <arrow/util/bit_util.h>
#include <arrow/util/bitmap_ops.h>
#include <parquet/column_reader.h>
#include <parquet/exception.h>
#include <parquet/file_reader.h>
#include <parquet/properties.h>
#include <parquet/schema.h>
#include <parquet/types.h>

#include "antb1/common/narrow.h"
#include "antb1/plan/sampled_scan_filter.h"
#include "antb1/plan/storage_trace.h"

namespace antb1::io {

bool ShouldGatherRows(std::span<const int64_t> candidates, int64_t count) {
  // Later predicates only clear bits, so an unchanged count proves these are the final rows.
  if (count == 0 || !std::cmp_equal(candidates.size(), count)) {
    return false;
  }
  // A single run is cheaper to copy in bulk. For one row, gathering avoids a bitmap scan.
  return count == 1 || candidates.back() - candidates.front() != count - 1;
}

namespace {

using Physical = FilteredColumn::Physical;

bool BitAt(const std::uint8_t* bits, int64_t i) {
  return arrow::bit_util::GetBit(bits, static_cast<std::uint64_t>(i));
}
void SetBitAt(std::uint8_t* bits, int64_t i) { arrow::bit_util::SetBit(bits, i); }

// The bytes of one value of a fixed-width engine type.
int WidthOf(const arrow::DataType& type) { return type.bit_width() / 8; }

// A batch's rows of one column, decoded: definition levels (when the column has NULLs) and the
// values of its non-NULL rows, densely, in a buffer of the scan's pool that an array may take over
// (FixedArray).
template <class Value>
struct Decoded {
  std::vector<int16_t> levels;
  std::shared_ptr<arrow::ResizableBuffer> values;
  int64_t rows = 0;
  int64_t values_read = 0;
};

// Reads `rows` rows of a column, including any prefix already decoded for a sample.
template <class Reader, class Value>
arrow::Status ReadRows(Reader& reader, int16_t max_def, int64_t rows, Decoded<Value>& out,
                       arrow::MemoryPool* pool, bool append = false) {
  if (!append) {
    out.rows = 0;
    out.values_read = 0;
  }
  if (max_def > 0) {
    out.levels.resize(static_cast<std::size_t>(rows));
  }
  const int64_t bytes = rows * static_cast<int64_t>(sizeof(Value));
  if (out.values == nullptr || out.values.use_count() > 1) {  // the last batch's array holds it
    ARROW_ASSIGN_OR_RAISE(auto buffer, arrow::AllocateResizableBuffer(bytes, pool));
    if (out.values_read != 0) {
      std::memcpy(buffer->mutable_data(), out.values->data(),
                  Narrow<std::size_t>(out.values_read) * sizeof(Value));
    }
    out.values = std::move(buffer);
  } else {
    ARROW_RETURN_NOT_OK(out.values->Resize(bytes, /*shrink_to_fit=*/false));
  }
  auto* values = out.values->template mutable_data_as<Value>();
  while (out.rows < rows) {
    int64_t read = 0;
    const int64_t levels =
        reader.ReadBatch(rows - out.rows, max_def > 0 ? out.levels.data() + out.rows : nullptr,
                         nullptr, values + out.values_read, &read);
    if (levels <= 0) {
      return arrow::Status::IOError("a column chunk holds fewer rows than its row group");
    }
    out.rows += levels;
    out.values_read += read;
  }
  return arrow::Status::OK();
}

// Skips `rows` rows of a column.
template <class Reader>
arrow::Status SkipRows(Reader& reader, int64_t rows) {
  while (rows > 0) {
    const int64_t skipped = reader.Skip(rows);
    if (skipped <= 0) {
      return arrow::Status::IOError("a column chunk holds fewer rows than its row group");
    }
    rows -= skipped;
  }
  return arrow::Status::OK();
}

// Whether the engine type `id` stores a physical `Value` as it is.
template <class Value>
bool SameRepresentation(arrow::Type::type id) {
  if constexpr (std::is_same_v<Value, int32_t>) {
    return id == arrow::Type::INT32 || id == arrow::Type::DATE32;
  } else if constexpr (std::is_same_v<Value, int64_t>) {
    return id == arrow::Type::INT64;
  } else if constexpr (std::is_same_v<Value, double>) {
    return id == arrow::Type::DOUBLE;
  } else {
    return false;
  }
}

// A null selection pointer requests every row. Sparse batches may already have the exact
// row numbers in a returned string column. Borrow them only for the life of this batch.
struct Selection {
  const std::uint8_t* bits = nullptr;
  int64_t count = 0;
  std::span<const int64_t> rows;
};

// Stores the rows of `decoded` (all, or with `selected` only those whose bit is set) as `Out`
// values from `out` on; `valid` (nullptr: the column has no NULLs) gets their validity. Returns the
// number of NULLs stored.
template <class Out, class Value>
int64_t StoreRows(const Decoded<Value>& decoded, int16_t max_def, const Selection& selected,
                  Out* out, std::uint8_t* valid) {
  const auto* values = decoded.values->template data_as<Value>();
  if (max_def == 0 || decoded.values_read == decoded.rows) {  // no NULL: value i is row i
    if (selected.bits == nullptr) {
      for (int64_t row = 0; row < decoded.rows; ++row) {
        out[row] = static_cast<Out>(values[row]);
      }
    } else if (!selected.rows.empty()) {
      for (const int64_t row : selected.rows) {
        *out++ = static_cast<Out>(values[row]);
      }
    } else {
      int64_t at = 0;
      arrow::internal::VisitSetBitRunsVoid(selected.bits, 0, decoded.rows,
                                           [&](int64_t position, int64_t length) {
                                             for (int64_t i = 0; i < length; ++i) {
                                               out[at + i] = static_cast<Out>(values[position + i]);
                                             }
                                             at += length;
                                           });
    }
    return 0;
  }
  int64_t at = 0;
  int64_t next_value = 0;
  int64_t nulls = 0;
  for (int64_t row = 0; row < decoded.rows; ++row) {
    const bool present = decoded.levels[static_cast<std::size_t>(row)] == max_def;
    if (selected.bits == nullptr || BitAt(selected.bits, row)) {
      if (present) {
        out[at] = static_cast<Out>(values[next_value]);
        SetBitAt(valid, at);
      } else {
        out[at] = Out{};
        ++nulls;
      }
      ++at;
    }
    next_value += present ? 1 : 0;
  }
  return nulls;
}

// The engine array of `decoded` (every row, NULLs where the levels say so); with `selected`, only
// the rows whose bit is set (`count` of them).
template <class Value>
arrow::Result<std::shared_ptr<arrow::Array>> FixedArray(
    const Decoded<Value>& decoded, int16_t max_def, const std::shared_ptr<arrow::DataType>& type,
    const Selection& selected, arrow::MemoryPool* pool) {
  const int64_t length = selected.bits == nullptr ? decoded.rows : selected.count;
  const int width = WidthOf(*type);
  if (selected.bits == nullptr && (max_def == 0 || decoded.values_read == decoded.rows) &&
      SameRepresentation<Value>(type->id())) {
    // Every row, none NULL, stored as the engine stores it: the decoded values are the array.
    return arrow::MakeArray(arrow::ArrayData::Make(type, length, {nullptr, decoded.values}, 0));
  }
  ARROW_ASSIGN_OR_RAISE(std::shared_ptr<arrow::Buffer> values,
                        arrow::AllocateBuffer(length * width, pool));
  std::shared_ptr<arrow::Buffer> validity;
  std::uint8_t* valid = nullptr;
  if (max_def > 0 && decoded.values_read < decoded.rows) {
    ARROW_ASSIGN_OR_RAISE(validity, arrow::AllocateEmptyBitmap(length, pool));
    valid = validity->mutable_data();
  }
  int64_t nulls = 0;
  switch (type->id()) {
    case arrow::Type::INT16:
      nulls = StoreRows(decoded, max_def, selected, values->mutable_data_as<int16_t>(), valid);
      break;
    case arrow::Type::UINT16:
      nulls = StoreRows(decoded, max_def, selected, values->mutable_data_as<uint16_t>(), valid);
      break;
    case arrow::Type::INT32:
    case arrow::Type::DATE32:
      nulls = StoreRows(decoded, max_def, selected, values->mutable_data_as<int32_t>(), valid);
      break;
    case arrow::Type::INT64:
      nulls = StoreRows(decoded, max_def, selected, values->mutable_data_as<int64_t>(), valid);
      break;
    case arrow::Type::DOUBLE:
      nulls = StoreRows(decoded, max_def, selected, values->mutable_data_as<double>(), valid);
      break;
    case arrow::Type::DECIMAL64:
      // A decimal64's eight bytes ARE the unscaled integer Parquet stored, so there is no
      // conversion left at all -- the widening the arm below does is exactly what this item
      // removes (ADR 0021's decimal64 item). FilteredColumnOf admits only an INT32 or INT64
      // physical column for a DECIMAL, so the value always fits.
      if constexpr (std::is_integral_v<Value>) {
        nulls = StoreRows(decoded, max_def, selected, values->mutable_data_as<int64_t>(), valid);
      } else {
        return arrow::Status::Invalid("a filtered scan cannot store ", type->ToString(),
                                      " from a floating-point column");
      }
      break;
    case arrow::Type::DECIMAL128:
      // The decoded value is the unscaled integer Parquet stored, and the engine type carries the
      // same scale (FilteredColumnOf admits no other), so widening it to 128 bits is the whole
      // conversion -- no rescale. A NULL stores Decimal128{}, which is the zero every other type
      // stores too. Only an integer widens: FilteredColumnOf pairs a DECIMAL engine type with an
      // INT32 or INT64 physical one and nothing else, so this template's floating-point arms are
      // unreachable rather than lossy.
      if constexpr (std::is_integral_v<Value>) {
        nulls = StoreRows(decoded, max_def, selected, values->mutable_data_as<arrow::Decimal128>(),
                          valid);
      } else {
        return arrow::Status::Invalid("a filtered scan cannot store ", type->ToString(),
                                      " from a floating-point column");
      }
      break;
    default:
      return arrow::Status::Invalid("a filtered scan cannot store ", type->ToString());
  }
  if (nulls == 0) {
    validity = nullptr;
  }
  return arrow::MakeArray(arrow::ArrayData::Make(type, length, {validity, values}, nulls));
}

// A column being read: its reader, as the right typed reader.
struct ColumnState {
  FilteredColumn column;
  int16_t max_def = 0;
  bool dictionary = false;  // read as indices into the chunk's dictionary
  bool returned = true;     // whether the batches carry it, or it is read only to filter on
  std::shared_ptr<parquet::ColumnReader> reader;
  // The last batch read, of the column's physical type (kept: the next batch reuses its memory).
  Decoded<int32_t> int32s;
  Decoded<int64_t> int64s;
  Decoded<float> floats;
  Decoded<double> doubles;
};

class FilteredScanReader final : public arrow::RecordBatchReader {
 public:
  FilteredScanReader(Segment segment, std::vector<FilteredColumn> columns,
                     std::shared_ptr<arrow::Schema> schema, int64_t batch_size,
                     arrow::MemoryPool* pool, std::shared_ptr<const plan::ScanFilter> filter,
                     bool positions, int returned)
      : segment_(std::move(segment)),
        schema_(std::move(schema)),
        batch_size_(batch_size),
        pool_(pool),
        filter_(std::move(filter)),
        positions_(positions),
        returned_(returned) {
    for (FilteredColumn& column : columns) {
      // The batches carry the first `returned` columns; a later one is read to be filtered on.
      const bool carried = std::cmp_less(columns_.size(), returned_);
      columns_.push_back(ColumnState{.column = std::move(column),
                                     .max_def = 0,
                                     .returned = carried,
                                     .reader = nullptr,
                                     .int32s = {},
                                     .int64s = {},
                                     .floats = {},
                                     .doubles = {}});
    }
    filter_index_.assign(columns_.size(), -1);
    const std::vector<int>& filtered = filter_->columns();
    filter_count_ = filtered.size();
    for (std::size_t i = 0; i < filtered.size(); ++i) {
      filter_index_[static_cast<std::size_t>(filtered[i])] = static_cast<int>(i);
    }
  }

  FilteredScanReader(const FilteredScanReader&) = delete;
  FilteredScanReader& operator=(const FilteredScanReader&) = delete;
  FilteredScanReader(FilteredScanReader&&) = delete;
  FilteredScanReader& operator=(FilteredScanReader&&) = delete;
  // The column readers go before the file reader they read from.
  ~FilteredScanReader() override { static_cast<void>(Close()); }

  using arrow::RecordBatchReader::ReadNext;

  [[nodiscard]] std::shared_ptr<arrow::Schema> schema() const override { return schema_; }

  arrow::Status ReadNext(std::shared_ptr<arrow::RecordBatch>* batch) override {
    try {
      return FileError(ReadNextBatch(batch));
    } catch (const parquet::ParquetStatusException& e) {
      if (e.status().IsOutOfMemory()) {
        return e.status();
      }
      return arrow::Status::IOError("cannot read Parquet file '", segment_.path,
                                    "': ", e.status().message());
    } catch (const std::bad_alloc&) {
      return arrow::Status::OutOfMemory("out of memory reading '", segment_.path, "'");
    } catch (const parquet::ParquetException& e) {
      return arrow::Status::IOError("cannot read Parquet file '", segment_.path, "': ", e.what());
    } catch (const std::exception& e) {
      return arrow::Status::IOError("cannot read '", segment_.path, "': ", e.what());
    }
  }

  arrow::Status Close() override {
    for (ColumnState& state : columns_) {
      state.reader.reset();
      state.int32s = {};  // the decoded buffers go back to the pool
      state.int64s = {};
      state.floats = {};
      state.doubles = {};
    }
    row_group_.reset();
    file_reader_.reset();
    rows_left_ = 0;
    closed_ = true;
    return arrow::Status::OK();
  }

 private:
  arrow::Status Open() {
    ARROW_ASSIGN_OR_RAISE(file_reader_, OpenSegmentReader(segment_, pool_));
    const int group = segment_.row_groups.at(0);
    row_group_ = file_reader_->RowGroup(group);
    rows_left_ = segment_.metadata->RowGroup(group)->num_rows();
    for (ColumnState& state : columns_) {
      // A string column is opened asking for its dictionary, so a pushed predicate can be asked
      // once per distinct value rather than once per row (ADR 0020). Nothing else gains: a
      // fixed-width column's predicate is already one compare a value.
      //
      // Arrow decides whether to grant it from the OPTIONAL encoding_stats and declines whenever
      // that is absent, which no writer is obliged to emit and DuckDB does not -- so every file
      // this project benchmarks took the plain path, and the dictionary read had never run on one.
      // Where Arrow declines we decide from the REQUIRED `encodings` instead
      // (EveryDataPageIsDictionary above, which says why that is a different question rather than
      // a second opinion on the same one).
      const bool string_column = state.column.physical == Physical::kByteArray;
      state.reader = string_column ? row_group_->ColumnWithExposeEncoding(
                                         state.column.leaf, parquet::ExposedEncoding::DICTIONARY)
                                   : row_group_->Column(state.column.leaf);
      const bool exposed = string_column && state.reader->GetExposedEncoding() ==
                                                parquet::ExposedEncoding::DICTIONARY;
      state.dictionary =
          exposed ||
          (string_column &&
           EveryDataPageIsDictionary(*row_group_->metadata()->ColumnChunk(state.column.leaf)));
      if (segment_.trace && segment_.trace->WantsDecision("dictionary")) {
        auto outcome = plan::TraceOutcome::kApplied;
        std::string_view reason = exposed ? "arrow_exposed" : "metadata_proof";
        if (!string_column) {
          outcome = plan::TraceOutcome::kSkipped;
          reason = "fixed_width";
        } else if (!state.dictionary) {
          outcome = plan::TraceOutcome::kRejected;
          reason = "plain_required";
        }
        segment_.trace->Decision("storage", "dictionary", outcome, reason,
                                 {{"part", segment_.part},
                                  {"file", segment_.file},
                                  {"leaf", state.column.leaf},
                                  {"returned", state.returned}});
      }
      state.max_def =
          segment_.metadata->schema()->Column(state.column.leaf)->max_definition_level();
    }
    opened_ = true;
    return arrow::Status::OK();
  }

  arrow::Status ReadNextBatch(std::shared_ptr<arrow::RecordBatch>* out) {
    *out = nullptr;
    if (closed_) {
      return arrow::Status::OK();
    }
    if (!opened_) {
      ARROW_RETURN_NOT_OK(Open());
    }
    while (rows_left_ > 0) {
      const int64_t rows = std::min(batch_size_, rows_left_);
      rows_left_ -= rows;
      const int64_t first = next_row_;
      next_row_ += rows;
      ARROW_ASSIGN_OR_RAISE(*out, ReadBatch(rows, first));
      if (*out != nullptr) {
        return arrow::Status::OK();
      }
    }
    return arrow::Status::OK();
  }

  // Only returned columns outside the filter are payload. A batch that loses all rows skips
  // those columns, even when the caller requested positions or mapped values.
  void TraceReadStrategy(std::span<const int> filtered, bool empty, bool mapped) const {
    const auto payload =
        returned_ - std::ranges::count_if(filtered, [this](int slot) { return slot < returned_; });
    std::string_view reason = "predicate_first";
    if (empty) {
      reason = payload > 0 ? "skip_payload" : "no_matches";
    } else if (positions_) {
      reason = "emit_positions";
    } else if (mapped) {
      reason = "map_values";
    }
    segment_.trace->Decision("storage", "read_strategy", plan::TraceOutcome::kApplied, reason,
                             {{"part", segment_.part},
                              {"file", segment_.file},
                              {"filter_columns", filtered.size()},
                              {"returned_columns", returned_},
                              {"payload_columns", payload},
                              {"positions", positions_},
                              {"mapped", mapped}});
  }

  // The next `rows` rows, from row `first` of the row group on: the filter's columns first, then
  // the rows that pass of every column; nullptr when none passes.
  arrow::Result<std::shared_ptr<arrow::RecordBatch>> ReadBatch(int64_t rows, int64_t first) {
    ARROW_ASSIGN_OR_RAISE(std::shared_ptr<arrow::Buffer> selection,
                          arrow::AllocateBitmap(rows, pool_));
    std::uint8_t* selected = selection->mutable_data();
    arrow::bit_util::SetBitsTo(selected, 0, rows, true);
    std::vector<std::shared_ptr<arrow::Array>> arrays(static_cast<std::size_t>(returned_));
    // The filter's columns: fixed-width ones whole, strings piece by piece (the views of a piece
    // live until the next read), keeping the values of the rows still selected.
    std::vector<std::unique_ptr<Candidates>> candidates(columns_.size());
    std::vector<std::shared_ptr<arrow::Array>> whole(columns_.size());
    std::shared_ptr<arrow::Array> mapped;
    // Sample only the optional trailing key. On a miss keep its decoded prefix for
    // the payload pass and let all later batches skip or gather the key as usual.
    int sampled = -1;
    int64_t prefix = 0;
    if (first == 0 && filter_count_ > 1) {
      const auto* sample = dynamic_cast<const plan::SampledScanFilter*>(filter_.get());
      const int last = filter_->columns().back();
      auto& key = columns_[Narrow<std::size_t>(last)];
      const auto id = key.column.engine->id();
      if (sample != nullptr && sample->sample_rows() > 0 && key.returned &&
          (id == arrow::Type::INT32 || id == arrow::Type::INT64)) {
        sampled = last;
        prefix = std::min(rows, sample->sample_rows());
        ARROW_ASSIGN_OR_RAISE(const auto values, ReadFixed(key, prefix, {}));
        if (!sample->UseLastColumn(*values)) {
          --filter_count_;
          filter_index_[Narrow<std::size_t>(last)] = -1;
        }
      }
    }
    const auto filtered = std::span(filter_->columns()).first(filter_count_);
    for (const int position : filtered) {
      const auto p = static_cast<std::size_t>(position);
      ColumnState& state = columns_[p];
      const int index = filter_index_[p];
      if (state.column.physical == Physical::kByteArray) {
        candidates[p] = std::make_unique<Candidates>(pool_, state.returned);
        ARROW_RETURN_NOT_OK(candidates[p]->Reserve(rows));
        ARROW_RETURN_NOT_OK(FilterStrings(state, index, rows, selected, *candidates[p]));
      } else {
        ARROW_ASSIGN_OR_RAISE(whole[p], ReadFixed(state, rows, {}, position == sampled));
        const plan::ScanValues values{.array = whole[p], .rows = rows};
        if (schema_->num_fields() > returned_ && !positions_) {
          ARROW_ASSIGN_OR_RAISE(mapped, filter_->Map(values, selected, pool_));
        } else {
          ARROW_RETURN_NOT_OK(filter_->Apply(index, values, 0, selected));
        }
      }
    }
    const int64_t count = arrow::internal::CountSetBits(selected, 0, rows);
    if (schema_->num_fields() > returned_ && !positions_ &&
        (mapped == nullptr || mapped->length() != count ||
         !mapped->type()->Equals(schema_->fields().back()->type()))) {
      return arrow::Status::Invalid("a mapped scan filter returned the wrong array");
    }
    if (segment_.trace && segment_.trace->WantsDecision("read_strategy")) {
      TraceReadStrategy(filtered, count == 0, mapped != nullptr);
    }
    Selection fixed{.bits = selected, .count = count, .rows = {}};
    // Dense batches use the bitmap to copy runs of adjacent rows.
    if (count > 0 && count <= rows / 8) {
      for (const auto& kept : candidates) {
        if (kept && ShouldGatherRows(kept->rows, count)) {
          fixed.rows = kept->rows;
          break;
        }
      }
    }
    for (std::size_t p = 0; p < columns_.size(); ++p) {
      ColumnState& state = columns_[p];
      if (!state.returned) {
        continue;  // read and filtered on above; no batch carries it
      }
      if (filter_index_[p] >= 0) {
        if (count == 0) {
          continue;
        }
        if (state.column.physical == Physical::kByteArray) {
          ARROW_ASSIGN_OR_RAISE(arrays[p], candidates[p]->Finish(selected, count, pool_));
        } else {
          ARROW_ASSIGN_OR_RAISE(arrays[p], Compact(*whole[p], state, fixed));
        }
        continue;
      }
      const bool append = std::cmp_equal(p, sampled);
      if (count == 0) {
        ARROW_RETURN_NOT_OK(Skip(state, append ? rows - prefix : rows));
        continue;
      }
      if (state.column.physical == Physical::kByteArray) {
        ARROW_ASSIGN_OR_RAISE(arrays[p], ReadStrings(state, rows, selected, count));
      } else {
        ARROW_ASSIGN_OR_RAISE(arrays[p], ReadFixed(state, rows, fixed, append));
      }
    }
    if (count == 0) {
      return nullptr;
    }
    if (positions_) {
      ARROW_ASSIGN_OR_RAISE(auto position, Positions(selected, rows, count, first));
      arrays.push_back(std::move(position));
    }
    if (mapped != nullptr) {
      arrays.push_back(std::move(mapped));
    }
    return arrow::RecordBatch::Make(schema_, count, std::move(arrays));
  }

  // The positions in the row group of the `count` selected rows of a batch of `rows` rows whose
  // first row is at `first`.
  arrow::Result<std::shared_ptr<arrow::Array>> Positions(const std::uint8_t* selected, int64_t rows,
                                                         int64_t count, int64_t first) const {
    ARROW_ASSIGN_OR_RAISE(
        std::shared_ptr<arrow::Buffer> values,
        arrow::AllocateBuffer(count * static_cast<int64_t>(sizeof(int64_t)), pool_));
    auto* out = values->mutable_data_as<int64_t>();
    int64_t at = 0;
    arrow::internal::VisitSetBitRunsVoid(selected, 0, rows, [&](int64_t row, int64_t length) {
      for (int64_t i = 0; i < length; ++i) {
        out[at++] = first + row + i;
      }
    });
    return arrow::MakeArray(
        arrow::ArrayData::Make(arrow::int64(), count, {nullptr, std::move(values)}, 0));
  }

  // The values a filter's string column kept for the rows still selected after its own
  // predicates: the rows (in order) and their values.
  struct Candidates {
    Candidates(arrow::MemoryPool* pool, bool keep) : values(pool), keep_values(keep) {}

    // Room for `rows` values.
    arrow::Status Reserve(int64_t count) {
      if (!keep_values) {
        return arrow::Status::OK();  // neither the values nor the rows are read
      }
      rows.reserve(static_cast<std::size_t>(count));
      return values.Reserve(count);
    }

    std::vector<int64_t> rows;
    arrow::BinaryBuilder values;  // in the query's pool, so that the budget sees the bytes
    // Whether the values are kept at all. A column no batch carries is read to be compared and
    // for nothing else, so its bytes are never appended here -- on a VARCHAR column that copy is
    // the greater part of what the scan does with it.
    bool keep_values = true;

    // Collect the batch-relative row numbers once. Until the next read, both the dictionary
    // and the per-row views (if present) can supply the bytes for just these rows.
    arrow::Status Append(const plan::ScanValues& piece, const std::uint8_t* selected,
                         int64_t first) {
      const auto present = [&](int64_t row) {
        return piece.validity == nullptr || BitAt(piece.validity, row);
      };
      const auto value = [&](int64_t row) {
        const auto i = static_cast<std::size_t>(row);
        return piece.strings.empty() ? piece.dictionary[static_cast<std::size_t>(piece.indices[i])]
                                     : piece.strings[i];
      };
      const auto start = rows.size();
      int64_t bytes = 0;
      arrow::internal::VisitSetBitRunsVoid(
          selected, first, piece.rows, [&](int64_t position, int64_t length) {
            for (int64_t row = position; row < position + length; ++row) {
              rows.push_back(first + row);
              if (present(row)) {
                bytes += static_cast<int64_t>(value(row).size());
              }
            }
          });
      ARROW_RETURN_NOT_OK(values.ReserveData(bytes));
      for (std::size_t i = start; i < rows.size(); ++i) {
        const int64_t row = rows[i] - first;
        if (present(row)) {
          values.UnsafeAppend(value(row));
        } else {
          values.UnsafeAppendNull();
        }
      }
      return arrow::Status::OK();
    }

    // The values of the rows selected in the end.
    arrow::Result<std::shared_ptr<arrow::Array>> Finish(const std::uint8_t* selected, int64_t count,
                                                        arrow::MemoryPool* pool) {
      ARROW_ASSIGN_OR_RAISE(std::shared_ptr<arrow::Array> kept, values.Finish());
      if (std::cmp_equal(rows.size(), count)) {
        return kept;  // no later column rejected any of them
      }
      const auto& strings = static_cast<const arrow::BinaryArray&>(*kept);
      arrow::BinaryBuilder builder(pool);
      ARROW_RETURN_NOT_OK(builder.Reserve(count));
      for (std::size_t i = 0; i < rows.size(); ++i) {
        if (!BitAt(selected, rows[i])) {
          continue;
        }
        const auto at = static_cast<int64_t>(i);
        ARROW_RETURN_NOT_OK(strings.IsNull(at) ? builder.AppendNull()
                                               : builder.Append(strings.GetView(at)));
      }
      return builder.Finish();
    }
  };

  // Reads `rows` rows of a string column piece by piece, applies the filter's predicates of the
  // column to each piece and keeps the values of the rows still selected.
  arrow::Status FilterStrings(ColumnState& state, int index, int64_t rows, std::uint8_t* selected,
                              Candidates& kept) {
    auto& reader = static_cast<parquet::ByteArrayReader&>(*state.reader);
    int64_t done = 0;
    while (done < rows) {
      if (state.dictionary) {
        ARROW_ASSIGN_OR_RAISE(const auto read,
                              ReadDictionaryIndices(reader, state.max_def, rows - done));
        ExpandDictionaryPiece(state.max_def, read, /*require_views=*/false);
      } else {
        ARROW_RETURN_NOT_OK(ReadStringPiece(reader, state.max_def, rows - done));
      }
      const plan::ScanValues piece{
          .array = nullptr,
          .strings = views_,
          .validity = piece_nulls_ ? piece_valid_.data() : nullptr,
          .rows = piece_rows_,
          .dictionary = state.dictionary ? std::span<const std::string_view>(dict_views_)
                                         : std::span<const std::string_view>(),
          .indices = state.dictionary ? std::span<const std::int32_t>(indices_)
                                      : std::span<const std::int32_t>()};
      ARROW_RETURN_NOT_OK(filter_->Apply(index, piece, done, selected));
      if (kept.keep_values) {
        ARROW_RETURN_NOT_OK(kept.Append(piece, selected, done));
      }
      done += piece.rows;
    }
    return arrow::Status::OK();
  }

  // A non-null, one-byte dictionary payload has known offsets. Gather the selected bytes
  // straight into the result, without building a string_view or appending a string per row.
  arrow::Result<std::shared_ptr<arrow::Array>> TrySingleByteArray(const std::uint8_t* selected,
                                                                  int64_t count) const {
    std::array<char, 256> bytes;
    if (dict_views_.empty() || dict_views_.size() > bytes.size() ||
        count >= std::numeric_limits<int32_t>::max()) {
      return nullptr;
    }
    for (std::size_t i = 0; i < dict_views_.size(); ++i) {
      if (dict_views_[i].size() != 1) {
        return nullptr;
      }
      bytes[i] = dict_views_[i].front();
    }
    ARROW_ASSIGN_OR_RAISE(std::shared_ptr<arrow::Buffer> offsets,
                          arrow::AllocateBuffer((count + 1) * int64_t{sizeof(int32_t)}, pool_));
    std::ranges::iota(offsets->mutable_span_as<int32_t>(), 0);
    ARROW_ASSIGN_OR_RAISE(std::shared_ptr<arrow::Buffer> data, arrow::AllocateBuffer(count, pool_));
    auto* out = data->mutable_data_as<char>();
    arrow::internal::VisitSetBitRunsVoid(
        selected, 0, piece_rows_, [&](int64_t first, int64_t length) {
          for (int64_t i = 0; i < length; ++i) {
            const auto index =
                static_cast<std::size_t>(indices_[static_cast<std::size_t>(first + i)]);
            *out++ = bytes[index];
          }
        });
    return std::make_shared<arrow::BinaryArray>(count, offsets, data, nullptr, 0);
  }

  // Reads the selected rows of `rows` rows of a string column (not one of the filter's).
  arrow::Result<std::shared_ptr<arrow::Array>> ReadStrings(ColumnState& state, int64_t rows,
                                                           const std::uint8_t* selected,
                                                           int64_t count) {
    auto& reader = static_cast<parquet::ByteArrayReader&>(*state.reader);
    arrow::BinaryBuilder builder(pool_);
    int64_t done = 0;
    while (done < rows) {
      if (state.dictionary) {
        ARROW_ASSIGN_OR_RAISE(const auto read,
                              ReadDictionaryIndices(reader, state.max_def, rows - done));
        // Only commit to fixed offsets when the first read covers the entire batch.
        // A later page could contain NULLs. Fall through with this same piece otherwise.
        if (piece_rows_ == rows && read == rows) {
          ARROW_ASSIGN_OR_RAISE(auto array, TrySingleByteArray(selected, count));
          if (array != nullptr) {
            return array;
          }
        }
        ExpandDictionaryPiece(state.max_def, read, /*require_views=*/true);
      } else {
        ARROW_RETURN_NOT_OK(ReadStringPiece(reader, state.max_def, rows - done));
      }
      if (done == 0) {
        ARROW_RETURN_NOT_OK(builder.Reserve(count));
      }
      const auto piece = static_cast<int64_t>(views_.size());
      ARROW_RETURN_NOT_OK(builder.ReserveData(SelectedBytes(selected, done)));
      for (int64_t i = 0; i < piece; ++i) {
        if (!BitAt(selected, done + i)) {
          continue;
        }
        if (piece_nulls_ && !BitAt(piece_valid_.data(), i)) {
          builder.UnsafeAppendNull();
        } else {
          builder.UnsafeAppend(views_[static_cast<std::size_t>(i)]);
        }
      }
      done += piece;
    }
    return builder.Finish();
  }

  // The bytes of the values of the piece in views_ whose rows (from `first` on) are selected.
  [[nodiscard]] int64_t SelectedBytes(const std::uint8_t* selected, int64_t first) const {
    int64_t bytes = 0;
    for (std::size_t i = 0; i < views_.size(); ++i) {
      if (BitAt(selected, first + static_cast<int64_t>(i))) {
        bytes += static_cast<int64_t>(views_[i].size());  // a NULL row's view is empty
      }
    }
    return bytes;
  }

  // Read the dictionary and the packed indices of the non-NULL rows (ADR 0020). Only called
  // when every data page is dictionary-encoded: ReadBatchWithDictionary throws otherwise.
  arrow::Result<int64_t> ReadDictionaryIndices(parquet::ByteArrayReader& reader, int16_t max_def,
                                               int64_t rows) {
    levels_.resize(static_cast<std::size_t>(rows));
    indices_.resize(static_cast<std::size_t>(rows));
    const parquet::ByteArray* dict = nullptr;
    std::int32_t dict_len = 0;
    int64_t indices_read = 0;
    const int64_t levels =
        reader.ReadBatchWithDictionary(rows, max_def > 0 ? levels_.data() : nullptr, nullptr,
                                       indices_.data(), &indices_read, &dict, &dict_len);
    if (levels <= 0) {
      return arrow::Status::IOError("a column chunk holds fewer rows than its row group");
    }
    // Validate the packed indices before either the filter or the gather uses them.
    // The unsigned maximum also catches negative indices.
    std::uint32_t largest = 0;
    for (int64_t i = 0; i < indices_read; ++i) {
      largest =
          std::max(largest, static_cast<std::uint32_t>(indices_[static_cast<std::size_t>(i)]));
    }
    if (indices_read > 0 && std::cmp_greater_equal(largest, dict_len)) {
      return arrow::Status::IOError("invalid Parquet dictionary index");
    }
    // Rebuilt every piece, and there is nothing here to cache. The pointer the reader hands back
    // is NOT stable across the pieces of one column chunk, which an ANTB1_CHECK of the opposite
    // established in one run -- so "the pointer is unchanged, keep the views" was never skipping
    // work in the first place, and comparing pointers to decide was unsound into the bargain: a
    // freed dictionary and its successor can share an address, and an equal pointer would then
    // mean different values in the same place, with the views reading whatever replaced them and
    // the filter answering from that. This costs what the comparison already cost and owes no
    // argument.
    dict_views_.resize(static_cast<std::size_t>(dict_len));
    for (std::int32_t d = 0; d < dict_len; ++d) {
      dict_views_[static_cast<std::size_t>(d)] =
          std::string_view(reinterpret_cast<const char*>(dict[d].ptr), dict[d].len);
    }
    piece_rows_ = levels;
    return indices_read;
  }

  void ExpandDictionaryPiece(int16_t max_def, int64_t indices_read, bool require_views) {
    const int64_t levels = piece_rows_;
    // A predicate can read indices alone exactly when it will use the dictionary. Even if
    // this column is returned, Candidates::Append can look up just the survivors afterwards.
    const bool views =
        require_views || dict_views_.empty() || std::cmp_greater(dict_views_.size(), levels);
    piece_nulls_ = indices_read < levels;
    indices_.resize(static_cast<std::size_t>(levels));
    if (views) {
      views_.resize(static_cast<std::size_t>(levels));
    } else {
      views_.clear();
      if (!piece_nulls_) {
        return;  // already one index per row
      }
    }
    if (piece_nulls_) {
      piece_valid_.assign(static_cast<std::size_t>(arrow::bit_util::BytesForBits(levels)), 0);
    }
    // The indices are packed over the non-NULL rows, as the values are on the plain path; this
    // spreads them so that indices_[row] belongs to that row, and a NULL row gets index 0 -- never
    // read, because validity decides such a row first.
    int64_t next = indices_read;
    for (int64_t i = levels - 1; i >= 0; --i) {
      const auto row = static_cast<std::size_t>(i);
      if (!piece_nulls_ || levels_[row] == max_def) {
        const std::int32_t index = indices_[static_cast<std::size_t>(--next)];
        indices_[row] = index;
        if (views) {
          views_[row] = dict_views_[static_cast<std::size_t>(index)];
        }
        if (piece_nulls_) {
          SetBitAt(piece_valid_.data(), i);
        }
      } else {
        indices_[row] = 0;
        if (views) {
          views_[row] = std::string_view();
        }
      }
    }
  }

  // Reads the next piece (at most `rows` rows, within one page) of a string column into views_,
  // one view per row, with piece_valid_ when some row is NULL.
  arrow::Status ReadStringPiece(parquet::ByteArrayReader& reader, int16_t max_def, int64_t rows) {
    levels_.resize(static_cast<std::size_t>(rows));
    values_.resize(static_cast<std::size_t>(rows));
    int64_t values_read = 0;
    const int64_t levels = reader.ReadBatch(rows, max_def > 0 ? levels_.data() : nullptr, nullptr,
                                            values_.data(), &values_read);
    if (levels <= 0) {
      return arrow::Status::IOError("a column chunk holds fewer rows than its row group");
    }
    views_.resize(static_cast<std::size_t>(levels));
    piece_rows_ = levels;  // without a dictionary the compare has nothing but the views
    piece_nulls_ = values_read < levels;
    if (piece_nulls_) {
      piece_valid_.assign(static_cast<std::size_t>(arrow::bit_util::BytesForBits(levels)), 0);
    }
    int64_t next = 0;
    for (int64_t i = 0; i < levels; ++i) {
      if (!piece_nulls_ || levels_[static_cast<std::size_t>(i)] == max_def) {
        const parquet::ByteArray& v = values_[static_cast<std::size_t>(next++)];
        views_[static_cast<std::size_t>(i)] =
            std::string_view(reinterpret_cast<const char*>(v.ptr), v.len);
        if (piece_nulls_) {
          SetBitAt(piece_valid_.data(), i);
        }
      } else {
        views_[static_cast<std::size_t>(i)] = std::string_view();
      }
    }
    return arrow::Status::OK();
  }

  // Reads `rows` rows of a fixed-width column as its engine array (with `selected`: only those).
  arrow::Result<std::shared_ptr<arrow::Array>> ReadFixed(ColumnState& state, int64_t rows,
                                                         const Selection& selected,
                                                         bool append = false) {
    const auto& type = state.column.engine;
    switch (state.column.physical) {
      case Physical::kInt32: {
        ARROW_RETURN_NOT_OK(ReadRows(static_cast<parquet::Int32Reader&>(*state.reader),
                                     state.max_def, rows, state.int32s, pool_, append));
        return FixedArray(state.int32s, state.max_def, type, selected, pool_);
      }
      case Physical::kInt64: {
        ARROW_RETURN_NOT_OK(ReadRows(static_cast<parquet::Int64Reader&>(*state.reader),
                                     state.max_def, rows, state.int64s, pool_, append));
        return FixedArray(state.int64s, state.max_def, type, selected, pool_);
      }
      case Physical::kFloat: {
        ARROW_RETURN_NOT_OK(ReadRows(static_cast<parquet::FloatReader&>(*state.reader),
                                     state.max_def, rows, state.floats, pool_));
        return FixedArray(state.floats, state.max_def, type, selected, pool_);
      }
      case Physical::kDouble: {
        ARROW_RETURN_NOT_OK(ReadRows(static_cast<parquet::DoubleReader&>(*state.reader),
                                     state.max_def, rows, state.doubles, pool_));
        return FixedArray(state.doubles, state.max_def, type, selected, pool_);
      }
      case Physical::kByteArray:
        break;
    }
    return arrow::Status::Invalid("not a fixed-width column");
  }

  // The selected rows of a fixed-width engine array.
  arrow::Result<std::shared_ptr<arrow::Array>> Compact(const arrow::Array& array,
                                                       const ColumnState& state,
                                                       const Selection& selected) const {
    const int64_t count = selected.count;
    const int width = WidthOf(*state.column.engine);
    ARROW_ASSIGN_OR_RAISE(std::shared_ptr<arrow::Buffer> values,
                          arrow::AllocateBuffer(count * width, pool_));
    std::shared_ptr<arrow::Buffer> validity;
    if (array.null_count() > 0) {
      ARROW_ASSIGN_OR_RAISE(validity, arrow::AllocateEmptyBitmap(count, pool_));
    }
    const arrow::ArrayData& data = *array.data();
    const std::uint8_t* in = data.buffers[1]->data() + (data.offset * width);
    const std::uint8_t* in_valid = data.buffers[0] == nullptr ? nullptr : data.buffers[0]->data();
    if (validity == nullptr && !selected.rows.empty()) {
      auto* out = values->mutable_data();
      for (const int64_t row : selected.rows) {
        std::memcpy(out, in + (row * width), static_cast<std::size_t>(width));
        out += width;
      }
      return arrow::MakeArray(
          arrow::ArrayData::Make(state.column.engine, count, {nullptr, values}, 0));
    }
    int64_t at = 0;
    // Runs of selected rows: one copy each, of the values and of their validity.
    arrow::internal::VisitSetBitRunsVoid(
        selected.bits, 0, array.length(), [&](int64_t row, int64_t length) {
          std::memcpy(values->mutable_data() + (at * width), in + (row * width),
                      static_cast<std::size_t>(length * width));
          if (validity != nullptr) {
            arrow::internal::CopyBitmap(in_valid, data.offset + row, length,
                                        validity->mutable_data(), at);
          }
          at += length;
        });
    const int64_t null_count =
        validity == nullptr ? 0 : count - arrow::internal::CountSetBits(validity->data(), 0, count);
    if (null_count == 0) {
      validity = nullptr;
    }
    return arrow::MakeArray(arrow::ArrayData::Make(state.column.engine, /*length=*/count,
                                                   {validity, values}, null_count));
  }

  static arrow::Status Skip(ColumnState& state, int64_t rows) {
    switch (state.column.physical) {
      case Physical::kInt32:
        return SkipRows(static_cast<parquet::Int32Reader&>(*state.reader), rows);
      case Physical::kInt64:
        return SkipRows(static_cast<parquet::Int64Reader&>(*state.reader), rows);
      case Physical::kFloat:
        return SkipRows(static_cast<parquet::FloatReader&>(*state.reader), rows);
      case Physical::kDouble:
        return SkipRows(static_cast<parquet::DoubleReader&>(*state.reader), rows);
      case Physical::kByteArray:
        return SkipRows(static_cast<parquet::ByteArrayReader&>(*state.reader), rows);
    }
    return arrow::Status::Invalid("unknown column");
  }

  // A failure while reading the file is an I/O error naming it (exit code 3), except running out
  // of the query's memory; the filter's own errors pass through unchanged.
  arrow::Status FileError(const arrow::Status& status) const {
    if (!status.IsIOError() || status.message().contains(segment_.path)) {
      return status;
    }
    return arrow::Status::IOError("cannot read Parquet file '", segment_.path,
                                  "': ", status.message());
  }

  Segment segment_;
  std::vector<ColumnState> columns_;
  std::shared_ptr<arrow::Schema> schema_;
  int64_t batch_size_;
  arrow::MemoryPool* pool_;
  std::shared_ptr<const plan::ScanFilter> filter_;
  // The dictionary of the piece just read, as views, and one index per row of it: filled only by
  // the dictionary read, and rebuilt each time so that no view outlives the bytes it points at.
  std::vector<std::string_view> dict_views_;
  std::vector<std::int32_t> indices_;
  // A last column with the rows' positions in the row group.
  bool positions_ = false;
  // The columns the batches carry, the first of columns_; a later one is read to be filtered on.
  int returned_ = 0;
  std::size_t filter_count_ = 0;   // active prefix of filter_->columns() for this part
  std::vector<int> filter_index_;  // per column: its position in filter_->columns(), or -1
  // The reader of the file outlives its row group's and columns' readers (Close, the destructor).
  std::unique_ptr<parquet::ParquetFileReader> file_reader_;
  std::shared_ptr<parquet::RowGroupReader> row_group_;
  int64_t rows_left_ = 0;
  int64_t next_row_ = 0;  // the position in the row group of the next batch's first row
  bool opened_ = false;
  bool closed_ = false;
  // The current piece of a string column.
  std::vector<int16_t> levels_;
  std::vector<parquet::ByteArray> values_;
  std::vector<std::string_view> views_;
  std::vector<std::uint8_t> piece_valid_;
  bool piece_nulls_ = false;
  int64_t piece_rows_ = 0;  // the rows of the current piece, whether or not views_ holds them
};

}  // namespace

std::optional<FilteredColumn> FilteredColumnOf(const parquet::FileMetaData& metadata, int leaf,
                                               const arrow::DataType& storage,
                                               const arrow::DataType& engine,
                                               std::string_view* rejection) {
  const auto reject = [rejection](std::string_view reason) {
    if (rejection != nullptr) {
      *rejection = reason;
    }
    return std::nullopt;
  };
  if (leaf < 0 || leaf >= metadata.num_columns()) {
    return reject("no_flat_leaf");
  }
  const parquet::ColumnDescriptor* descr = metadata.schema()->Column(leaf);
  if (descr->max_repetition_level() != 0 || descr->max_definition_level() > 1) {
    return reject("nested_or_repeated");
  }
  const parquet::Type::type physical = descr->physical_type();
  const auto of = [&](Physical p) {
    return FilteredColumn{.leaf = leaf, .physical = p, .engine = engine.GetSharedPtr()};
  };
  const arrow::Type::type s = storage.id();
  switch (engine.id()) {
    case arrow::Type::INT16:
    case arrow::Type::INT32:
    case arrow::Type::UINT16:
      if (s == engine.id() && physical == parquet::Type::INT32) {
        return of(Physical::kInt32);
      }
      break;
    case arrow::Type::DATE32:
      if ((s == arrow::Type::DATE32 || s == arrow::Type::INT32 || s == arrow::Type::UINT16) &&
          physical == parquet::Type::INT32) {
        return of(Physical::kInt32);
      }
      break;
    case arrow::Type::INT64:
      if (s == arrow::Type::INT64 && physical == parquet::Type::INT64) {
        return of(Physical::kInt64);
      }
      break;
    case arrow::Type::DOUBLE:
      if (s == arrow::Type::FLOAT && physical == parquet::Type::FLOAT) {
        return of(Physical::kFloat);
      }
      if (s == arrow::Type::DOUBLE && physical == parquet::Type::DOUBLE) {
        return of(Physical::kDouble);
      }
      break;
    case arrow::Type::BINARY:
      if ((s == arrow::Type::BINARY || s == arrow::Type::STRING) &&
          physical == parquet::Type::BYTE_ARRAY) {
        return of(Physical::kByteArray);
      }
      break;
    case arrow::Type::DECIMAL64: {
      // ADR 0021's decimal64 item. **Every decimal width of the same precision and scale is
      // admitted here**, because this path reads the Parquet column's own integer and writes the
      // engine's width: the storage type tells it the precision and scale to agree on and nothing
      // about how the value travels. All three widths really occur -- decimal64 for 10 to 18
      // digits and decimal32 for 9 or fewer are what `ReaderProperties`'s smallest decimal
      // produces (parquet_table.cc), and decimal128 is what a file's own ARROW:schema can restore
      // -- and a column of nine digits or fewer reaching this case is why decimal32 is here:
      // without it that column would quietly lose the filtered path, which is the pushdown ADR
      // 0021 records losing once already. What stays required is an integer physical column, the
      // restriction this path already made.
      const auto& want = static_cast<const arrow::DecimalType&>(engine);
      if (s != arrow::Type::DECIMAL128 && s != arrow::Type::DECIMAL64 &&
          s != arrow::Type::DECIMAL32) {
        return reject("decimal_storage");
      }
      const auto& have = static_cast<const arrow::DecimalType&>(storage);
      if (have.precision() != want.precision() || have.scale() != want.scale()) {
        return reject("decimal_precision_or_scale");
      }
      if (physical == parquet::Type::INT32) {
        return of(Physical::kInt32);
      }
      if (physical == parquet::Type::INT64) {
        return of(Physical::kInt64);
      }
      return reject("decimal_non_integer");
    }
    case arrow::Type::DECIMAL128: {
      // A DECIMAL Parquet stores as an integer: the decoded unscaled value widens to decimal128 in
      // FixedArray, which is the only conversion needed as long as the storage carries the engine's
      // precision and scale -- a different scale would need a rescale this path does not do. The
      // engine reads every DECIMAL as decimal128(p, s) (ADR 0021), and a FIXED_LEN_BYTE_ARRAY or
      // BYTE_ARRAY decimal is no integer to widen, so both stay unreadable here rather than wrong.
      // The storage must be decimal128 as well, not merely a decimal of the same precision and
      // scale: the engine reads every DECIMAL as decimal128 (ADR 0021), and the narrower and wider
      // storages an embedded Arrow schema can restore are what the unfiltered path's
      // kDecimal32To128, kDecimal64To128 and kDecimal256To128 conversions exist for. An INT32- or
      // INT64-backed value of those would in fact widen the same way, but leaving them to the
      // unfiltered path costs only the filtered path's speed and keeps one rule to state.
      const auto& want = static_cast<const arrow::Decimal128Type&>(engine);
      if (s != arrow::Type::DECIMAL128) {
        return reject("decimal_storage");
      }
      const auto& have = static_cast<const arrow::Decimal128Type&>(storage);
      if (have.precision() != want.precision() || have.scale() != want.scale()) {
        return reject("decimal_precision_or_scale");
      }
      if (physical == parquet::Type::INT32) {
        return of(Physical::kInt32);
      }
      if (physical == parquet::Type::INT64) {
        return of(Physical::kInt64);
      }
      return reject("decimal_non_integer");
    }
    default:
      return reject("unsupported_type");
  }
  return reject("incompatible_encoding");
}

// Whether every DATA page of this column chunk is dictionary-encoded, so that the chunk can be
// read as indices into one dictionary (ADR 0020). A writer falls back to plain encoding once its
// dictionary outgrows its page limit, and parquet::TypedColumnReader::ReadBatchWithDictionary
// THROWS on the first such page rather than degrading -- so this is decided from the metadata
// before any page is read, never caught after.
//
// This reads `encodings`, which Parquet REQUIRES of every column chunk, where Arrow's own door
// (parquet::RowGroupReader::ColumnWithExposeEncoding) reads the OPTIONAL `encoding_stats` and
// declines whenever that is absent. **The two are not the same question**, which is what makes
// this worth deciding rather than a second opinion on Arrow's: `encoding_stats` gates only
// Arrow's ExposedEncoding flag, which the reader sets, returns and acts on nowhere, while what
// governs the throw is the encoding of the data page in hand. A chunk whose `encodings` name no
// value encoding but the v1 dictionary one has no page that could throw.
//
// **Only a v1 dictionary page is proof.** v1 marks the dictionary page and the data pages that
// index it alike, PLAIN_DICTIONARY, so a chunk listing that and nothing else cannot hold a plain
// data page. v2 marks the dictionary page PLAIN and the data pages RLE_DICTIONARY, which leaves
// `{PLAIN, RLE_DICTIONARY}` ambiguous -- that PLAIN is either the dictionary page or a page the
// writer fell back to, and the metadata cannot say which. Those files are left to Arrow's door,
// which grants them: a writer that emits v2 pages emits `encoding_stats` too, this repository's
// own fixtures among them. So the two paths do not overlap and neither is dead.
bool EveryDataPageIsDictionary(const parquet::ColumnChunkMetaData& chunk) {
  bool dictionary = false;
  for (const parquet::Encoding::type encoding : chunk.encodings()) {
    switch (encoding) {
      case parquet::Encoding::PLAIN_DICTIONARY:
        dictionary = true;
        break;
      case parquet::Encoding::RLE:
      case parquet::Encoding::BIT_PACKED:
        break;  // a level encoding, not a value one
      default:
        return false;  // a value encoding that is not the v1 dictionary: a page may be plain
    }
  }
  return dictionary;
}

arrow::Result<std::unique_ptr<arrow::RecordBatchReader>> MakeFilteredScan(
    Segment segment, std::vector<FilteredColumn> columns, std::shared_ptr<arrow::Schema> schema,
    int64_t batch_size, arrow::MemoryPool* pool, std::shared_ptr<const plan::ScanFilter> filter,
    bool positions, int returned) {
  if (batch_size < 1) {
    return arrow::Status::Invalid("the scan batch size must be positive, not ", batch_size);
  }
  if (segment.row_groups.size() != 1) {
    return arrow::Status::Invalid("a filtered scan reads one row group");
  }
  if (returned < 0) {
    returned = static_cast<int>(columns.size());
  }
  if (std::cmp_greater(returned, columns.size())) {
    return arrow::Status::Invalid("a filtered scan returns ", returned, " of ", columns.size(),
                                  " columns");
  }
  if (std::cmp_not_equal(returned, schema->num_fields())) {
    return arrow::Status::Invalid("a filtered scan's schema has ", schema->num_fields(),
                                  " fields for ", returned, " returned columns");
  }
  std::vector<bool> seen(columns.size(), false);
  for (const int column : filter->columns()) {
    if (column < 0 || std::cmp_greater_equal(column, columns.size()) ||
        seen[static_cast<std::size_t>(column)]) {
      return arrow::Status::Invalid("a scan filter's column ", column, " is not a scanned field");
    }
    seen[static_cast<std::size_t>(column)] = true;
  }
  if (positions) {
    ARROW_ASSIGN_OR_RAISE(
        schema, schema->AddField(schema->num_fields(),
                                 arrow::field("position", arrow::int64(), /*nullable=*/false)));
  } else if (auto field = filter->mapped_field()) {
    if (filter->columns().size() != 1 ||
        columns[static_cast<std::size_t>(filter->columns().front())].physical ==
            Physical::kByteArray) {
      return arrow::Status::Invalid("a mapped scan needs one fixed-width filter column");
    }
    ARROW_ASSIGN_OR_RAISE(schema, schema->AddField(schema->num_fields(), field));
  }
  return std::make_unique<FilteredScanReader>(std::move(segment), std::move(columns),
                                              std::move(schema), batch_size, pool,
                                              std::move(filter), positions, returned);
}

}  // namespace antb1::io
