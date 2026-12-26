#include "gather.h"

#include <cstddef>
#include <cstdint>
#include <memory>
#include <optional>
#include <span>
#include <type_traits>
#include <vector>

#include <arrow/api.h>
#include <arrow/array/data.h>

#include "antb1/common/check.h"
#include "antb1/common/narrow.h"
#include "antb1/exec/join_table.h"
#include "antb1/exec/sort.h"

namespace antb1::exec {

ChunkColumns::ChunkColumns(const std::vector<std::shared_ptr<arrow::RecordBatch>>& chunks,
                           int num_columns)
    : chunks_(chunks.size()) {
  const auto fields = Narrow<std::size_t>(num_columns);
  arrays_.resize(chunks_ * fields);
  for (std::size_t k = 0; k < chunks_; ++k) {
    // The batch's own vector: it boxes each column once and keeps it while the batch lives.
    const arrow::ArrayVector& columns = chunks[k]->columns();
    ANTB1_CHECK(fields <= columns.size());
    for (std::size_t c = 0; c < fields; ++c) {
      arrays_[(c * chunks_) + k] = columns[c].get();
    }
  }
}

int64_t ChunkColumns::MemoryUsage(std::size_t num_chunks, int num_columns) {
  return Narrow<int64_t>(num_chunks * Narrow<std::size_t>(num_columns) *
                         sizeof(const arrow::Array*));
}

std::span<const arrow::Array* const> ChunkColumns::column(int column) const {
  const auto first = Narrow<std::size_t>(column) * chunks_;
  ANTB1_CHECK(first + chunks_ <= arrays_.size());
  const std::span<const arrow::Array* const> out =
      std::span<const arrow::Array* const>(arrays_).subspan(first, chunks_);
  // A column a join build did not retain is a NullArray here (JoinBuildSpec's `retain`), and
  // gathering it would put NULLs in an answer. `plan::ToArrow` maps no engine type to `null`, so
  // the marker is unambiguous and this aborts on it. **It is a backstop, not the safety net:**
  // every caller that gathers a build's output asks `retains()` first and so never reaches here for
  // a dropped column. What this catches is a future reader that forgets to ask -- not a wrong
  // `needed_above`, which `retain_of` must reject before it is used, since a column wrongly dropped
  // is a NULL no gather can tell from a real one. The first chunk settles it, every chunk of a
  // column being dropped or kept together.
  if (!out.empty() && out.front() != nullptr) {
    ANTB1_CHECK(out.front()->type_id() != arrow::Type::NA);
  }
  return out;
}

namespace {

// Whether `ref` names no row (only a gather with NULLs has such refs).
template <bool kWithNulls, class Ref>
bool NoRow(const Ref& ref) {
  if constexpr (kWithNulls) {
    return ref.chunk == kNoChunk;
  } else {
    return false;
  }
}

// The rows `refs` of `arrays` (one array per chunk), appended to a builder of their type.
template <class ArrayType, class BuilderType, bool kWithNulls, class Ptr, class Ref>
arrow::Status GatherTyped(std::span<const Ptr> arrays, std::span<const Ref> refs,
                          arrow::ArrayBuilder& out) {
  auto& builder = static_cast<BuilderType&>(out);
  ARROW_RETURN_NOT_OK(builder.Reserve(static_cast<int64_t>(refs.size())));
  if constexpr (std::is_same_v<ArrayType, arrow::BinaryArray>) {
    int64_t bytes = 0;
    for (const Ref& ref : refs) {
      if (!NoRow<kWithNulls>(ref)) {
        bytes += static_cast<const ArrayType&>(*arrays[ref.chunk]).value_length(ref.row);
      }
    }
    ARROW_RETURN_NOT_OK(builder.ReserveData(bytes));
  }
  for (const Ref& ref : refs) {
    if (NoRow<kWithNulls>(ref)) {
      builder.UnsafeAppendNull();
      continue;
    }
    const auto& array = static_cast<const ArrayType&>(*arrays[ref.chunk]);
    if (array.IsNull(ref.row)) {
      builder.UnsafeAppendNull();
    } else if constexpr (std::is_same_v<ArrayType, arrow::BinaryArray>) {
      builder.UnsafeAppend(array.GetView(ref.row));
    } else if constexpr (std::is_same_v<ArrayType, arrow::Decimal128Array>) {
      builder.UnsafeAppend(arrow::Decimal128(array.GetValue(ref.row)));
    } else if constexpr (std::is_same_v<ArrayType, arrow::Decimal64Array>) {
      builder.UnsafeAppend(arrow::Decimal64(array.GetValue(ref.row)));
    } else {
      builder.UnsafeAppend(array.Value(ref.row));
    }
  }
  return arrow::Status::OK();
}

// Any other type: one slice per run of consecutive rows of a chunk (and one run of NULLs per run
// of refs without a row).
template <bool kWithNulls, class Ref, class SpanOf>
arrow::Status GatherSlices(std::span<const Ref> refs, arrow::ArrayBuilder& builder,
                           const SpanOf& span_of) {
  ARROW_RETURN_NOT_OK(builder.Reserve(static_cast<int64_t>(refs.size())));
  for (std::size_t i = 0; i < refs.size();) {
    const Ref first = refs[i];
    std::size_t length = 1;
    if (NoRow<kWithNulls>(first)) {
      while (i + length < refs.size() && NoRow<kWithNulls>(refs[i + length])) {
        ++length;
      }
      ARROW_RETURN_NOT_OK(builder.AppendNulls(static_cast<int64_t>(length)));
      i += length;
      continue;
    }
    while (i + length < refs.size() && refs[i + length].chunk == first.chunk &&
           refs[i + length].row == first.row + length) {
      ++length;
    }
    ARROW_RETURN_NOT_OK(
        builder.AppendArraySlice(span_of(first.chunk), first.row, static_cast<int64_t>(length)));
    i += length;
  }
  return arrow::Status::OK();
}

template <bool kWithNulls, class Ref>
arrow::Status GatherOther(std::span<const arrow::Array* const> arrays, std::span<const Ref> refs,
                          arrow::ArrayBuilder& builder) {
  // Sorts and joins repeatedly revisit chunks in arbitrary order.
  std::vector<std::optional<arrow::ArraySpan>> spans(arrays.size());
  return GatherSlices<kWithNulls>(refs, builder, [&](std::uint32_t chunk) -> const auto& {
    auto& span = spans[chunk];
    if (!span.has_value()) {
      span.emplace(*arrays[chunk]->data());
    }
    return *span;
  });
}

template <bool kWithNulls>
arrow::Status GatherOther(std::span<const std::shared_ptr<arrow::Array>> arrays,
                          std::span<const GroupKeyRow> refs, arrow::ArrayBuilder& builder) {
  static_assert(!kWithNulls);  // every reference names a group, including groups with NULL keys
  // A group merge may select a handful of rows from a source with many first-key chunks.
  return GatherSlices<false>(
      refs, builder, [&](std::uint32_t chunk) { return arrow::ArraySpan(*arrays[chunk]->data()); });
}

template <bool kWithNulls, class Ptr, class Ref>
arrow::Status Gather(std::span<const Ptr> arrays, std::span<const Ref> refs,
                     arrow::ArrayBuilder& builder) {
  switch (builder.type()->id()) {
    case arrow::Type::BOOL:
      return GatherTyped<arrow::BooleanArray, arrow::BooleanBuilder, kWithNulls>(arrays, refs,
                                                                                 builder);
    case arrow::Type::INT16:
      return GatherTyped<arrow::Int16Array, arrow::Int16Builder, kWithNulls>(arrays, refs, builder);
    case arrow::Type::INT32:
      return GatherTyped<arrow::Int32Array, arrow::Int32Builder, kWithNulls>(arrays, refs, builder);
    case arrow::Type::INT64:
      return GatherTyped<arrow::Int64Array, arrow::Int64Builder, kWithNulls>(arrays, refs, builder);
    case arrow::Type::UINT16:
      return GatherTyped<arrow::UInt16Array, arrow::UInt16Builder, kWithNulls>(arrays, refs,
                                                                               builder);
    case arrow::Type::DATE32:
      return GatherTyped<arrow::Date32Array, arrow::Date32Builder, kWithNulls>(arrays, refs,
                                                                               builder);
    case arrow::Type::TIMESTAMP:
      return GatherTyped<arrow::TimestampArray, arrow::TimestampBuilder, kWithNulls>(arrays, refs,
                                                                                     builder);
    case arrow::Type::DOUBLE:
      return GatherTyped<arrow::DoubleArray, arrow::DoubleBuilder, kWithNulls>(arrays, refs,
                                                                               builder);
    case arrow::Type::DECIMAL64:
      // Without this a narrow decimal column would fall to the slice path below, which is correct
      // and slower (ADR 0021's decimal64 item).
      return GatherTyped<arrow::Decimal64Array, arrow::Decimal64Builder, kWithNulls>(arrays, refs,
                                                                                     builder);
    case arrow::Type::DECIMAL128:
      return GatherTyped<arrow::Decimal128Array, arrow::Decimal128Builder, kWithNulls>(arrays, refs,
                                                                                       builder);
    case arrow::Type::BINARY:
      return GatherTyped<arrow::BinaryArray, arrow::BinaryBuilder, kWithNulls>(arrays, refs,
                                                                               builder);
    default:
      return GatherOther<kWithNulls>(arrays, refs, builder);
  }
}

}  // namespace

template <bool kWithNulls, class Ref>
arrow::Status GatherRows(std::span<const arrow::Array* const> arrays, std::span<const Ref> refs,
                         arrow::ArrayBuilder& builder) {
  return Gather<kWithNulls>(arrays, refs, builder);
}

arrow::Result<std::shared_ptr<arrow::Array>> GatherGroupKeys(const arrow::ArrayVector& chunks,
                                                             std::span<const GroupKeyRow> refs,
                                                             arrow::MemoryPool* pool) {
  ANTB1_DCHECK(!refs.empty());
  ARROW_ASSIGN_OR_RAISE(auto builder, arrow::MakeBuilder(chunks[refs.front().chunk]->type(), pool));
  ARROW_RETURN_NOT_OK(Gather<false>(std::span(chunks), refs, *builder));
  return builder->Finish();
}

template arrow::Status GatherRows<false, SortBuffer::RowRef>(
    std::span<const arrow::Array* const> arrays, std::span<const SortBuffer::RowRef> refs,
    arrow::ArrayBuilder& builder);
template arrow::Status GatherRows<false, JoinRowRef>(std::span<const arrow::Array* const> arrays,
                                                     std::span<const JoinRowRef> refs,
                                                     arrow::ArrayBuilder& builder);
template arrow::Status GatherRows<true, JoinRowRef>(std::span<const arrow::Array* const> arrays,
                                                    std::span<const JoinRowRef> refs,
                                                    arrow::ArrayBuilder& builder);

}  // namespace antb1::exec
