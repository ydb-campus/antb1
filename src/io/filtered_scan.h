#pragma once

#include <cstdint>
#include <memory>
#include <optional>
#include <span>
#include <string_view>
#include <vector>

#include <arrow/memory_pool.h>
#include <arrow/record_batch.h>
#include <arrow/result.h>
#include <arrow/type_fwd.h>
#include <parquet/metadata.h>

#include "antb1/plan/table.h"

#include "scan_segment.h"

// Private to io: a scan of one row group that applies a plan::ScanFilter while it decodes
// (docs/adr/0020-filter-pushdown.md).

namespace antb1::io {

// How one column is read on the filtered path: its Parquet physical type and the engine type it
// becomes.
struct FilteredColumn {
  enum class Physical : std::uint8_t { kInt32, kInt64, kFloat, kDouble, kByteArray };
  int leaf = 0;  // the Parquet leaf column
  Physical physical = Physical::kInt32;
  std::shared_ptr<arrow::DataType> engine;  // the engine type it is read as
};

// The filtered path's reading of a top-level field whose storage type (as Arrow reads it) is
// `storage` and engine type `engine`, at Parquet leaf `leaf` of `metadata`: flat INT16, INT32,
// UINT16 and DATE32 (from INT32), INT64, FLOAT and DOUBLE (as DOUBLE), BINARY and STRING (as
// BINARY), and DECIMAL(p, s) where Parquet stores it as an INT32 or INT64 of the same scale (its
// unscaled value widens to decimal128); std::nullopt for anything else (nested, repeated, a decimal
// of another scale or stored as bytes, other types), which the filtered path does not read.
// On rejection, provide a static diagnostic label when requested.
std::optional<FilteredColumn> FilteredColumnOf(const parquet::FileMetaData& metadata, int leaf,
                                               const arrow::DataType& storage,
                                               const arrow::DataType& engine,
                                               std::string_view* rejection = nullptr);

// Whether every DATA page of `chunk` is dictionary-encoded, from the chunk's REQUIRED `encodings`
// rather than the optional `encoding_stats` Arrow's own door needs (ADR 0020). Only a v1
// dictionary page proves it; filtered_scan.cc says why, and why the two doors do not overlap.
// Here rather than in the .cc so that the proof itself can be tested over a file's metadata,
// which is the only way to reach the shapes a writer produces.
bool EveryDataPageIsDictionary(const parquet::ColumnChunkMetaData& chunk);

// Whether a sparse batch should gather fixed-width values using the sorted, unique row
// numbers kept by a string predicate, given the final number of selected rows.
bool ShouldGatherRows(std::span<const int64_t> candidates, int64_t count);

// Reads row group `segment.row_groups[0]` of `columns` (the scan's fields, in order) in batches
// of at most `batch_size` rows and returns only the rows that pass `filter`: for every batch, the
// filter's columns are decoded first and the filter applied to them as they are decoded (strings
// as views into the decoded pages, not copied); then only the rows that pass are copied into the
// batch, for every column. A batch that loses every row is not returned. Batches have `schema`,
// and with `positions` one more column, `position` (INT64, not null): each row's position in the
// row group (plan::Table::ScanPart).
//
// `returned` is how many of `columns`, from the first, the batches carry, and `schema` has exactly
// those fields; -1 means all of them. A later column is read and filtered on and never copied,
// which is what a column only a predicate reads costs nothing for (ADR 0020).
arrow::Result<std::unique_ptr<arrow::RecordBatchReader>> MakeFilteredScan(
    Segment segment, std::vector<FilteredColumn> columns, std::shared_ptr<arrow::Schema> schema,
    int64_t batch_size, arrow::MemoryPool* pool, std::shared_ptr<const plan::ScanFilter> filter,
    bool positions = false, int returned = -1);

}  // namespace antb1::io
