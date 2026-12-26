#pragma once

#include <algorithm>
#include <cstdint>
#include <memory>
#include <utility>

#include <arrow/buffer.h>
#include <arrow/io/interfaces.h>
#include <arrow/io/memory.h>
#include <parquet/column_page.h>
#include <parquet/column_reader.h>
#include <parquet/exception.h>
#include <parquet/file_reader.h>
#include <parquet/metadata.h>
#include <parquet/properties.h>
#include <parquet/schema.h>
#include <parquet/types.h>

#include "snappy.h"

namespace antb1::io {

// Keep Arrow's page parser and column decoders. Opening with UNCOMPRESSED leaves the
// checked page body intact, so only decompression of plain V1 pages changes here.
class SnappyPages final : public parquet::PageReader {
 public:
  SnappyPages(const std::shared_ptr<arrow::Buffer>& chunk, int64_t values,
              parquet::ReaderProperties properties, const parquet::ColumnDescriptor& column)
      : stream_(std::make_shared<arrow::io::BufferReader>(chunk)),
        remaining_(values),
        properties_(std::move(properties)),
        column_(column),
        pages_(PageReader::Open(stream_, remaining_, parquet::Compression::UNCOMPRESSED,
                                properties_, column_)) {}

  void set_max_page_header_size(uint32_t size) override {
    max_header_ = size;
    pages_->set_max_page_header_size(size);
  }

  std::shared_ptr<parquet::Page> NextPage() override {
    if (stream_ == nullptr) {
      return pages_->NextPage();
    }
    const auto start = stream_->Tell();
    PARQUET_THROW_NOT_OK(start.status());
    const auto page = pages_->NextPage();
    if (page == nullptr) {
      return nullptr;
    }
    if (page->type() == parquet::PageType::DATA_PAGE) {
      const auto& data = static_cast<const parquet::DataPageV1&>(*page);
      if (data.encoding() == parquet::Encoding::PLAIN && data.uncompressed_size() > 0) {
        remaining_ -= data.num_values();
        return Decode(data);
      }
    }

    // V2 can leave its levels uncompressed. DictionaryPage omits the original size.
    // Let Arrow handle this page and the rest, even if the footer didn't mention it.
    // Rewind only the in-memory chunk, with the values already returned subtracted.
    // Arrow still holds the preceding page while calling NextPage(). Release
    // its storage before the native reader reserves a decompression buffer.
    if (output_ != nullptr) {
      PARQUET_THROW_NOT_OK(output_->Resize(0, /*shrink_to_fit=*/true));
      output_.reset();
    }
    PARQUET_THROW_NOT_OK(stream_->Seek(*start));
    pages_ = PageReader::Open(std::move(stream_), remaining_, parquet::Compression::SNAPPY,
                              properties_, column_);
    pages_->set_max_page_header_size(max_header_);
    return pages_->NextPage();
  }

 private:
  std::shared_ptr<parquet::Page> Decode(const parquet::DataPageV1& page) {
    const int64_t bytes = page.uncompressed_size();
    // Even the densest Snappy copy produces only 64 bytes from three. Reject
    // impossible sizes before a damaged header can force a large allocation.
    if (3 * bytes > 64 * int64_t{page.size()}) {
      throw parquet::ParquetException("Invalid Snappy page size");
    }
    auto input = page.buffer()->span_as<std::uint8_t>();
    if (!ConsumeSnappyHeader(input, static_cast<std::size_t>(bytes))) {
      throw parquet::ParquetException("Corrupt snappy compressed data.");
    }
    // As with Arrow's PageReader, a page's contents live until the next NextPage().
    if (output_ == nullptr) {
      auto buffer = arrow::AllocateResizableBuffer(bytes, properties_.memory_pool());
      PARQUET_THROW_NOT_OK(buffer.status());
      output_ = std::move(*buffer);
    } else {
      PARQUET_THROW_NOT_OK(output_->Resize(bytes, /*shrink_to_fit=*/false));
    }
    if (!DecodeSnappyBody(input, output_->mutable_span_as<std::uint8_t>())) {
      throw parquet::ParquetException("Corrupt snappy compressed data.");
    }
    return std::make_shared<parquet::DataPageV1>(
        output_, page.num_values(), page.encoding(), page.definition_level_encoding(),
        page.repetition_level_encoding(), bytes, page.statistics(), page.first_row_index(),
        page.size_statistics());
  }

  std::shared_ptr<arrow::io::BufferReader> stream_;
  int64_t remaining_;
  parquet::ReaderProperties properties_;
  const parquet::ColumnDescriptor& column_;  // Owned by the file's schema, not its row group.
  std::unique_ptr<parquet::PageReader> pages_;
  uint32_t max_header_ = parquet::kDefaultMaxPageHeaderSize;
  std::shared_ptr<arrow::ResizableBuffer> output_;
};

// Both scans use this reader without pre-buffering. Arrow's range and pre-buffer APIs
// require its own file implementation, so only the original reader may use them.
class SnappyFileContents final : public parquet::ParquetFileReader::Contents {
 public:
  SnappyFileContents(std::shared_ptr<arrow::io::RandomAccessFile> file, arrow::MemoryPool* pool,
                     const std::shared_ptr<parquet::FileMetaData>& metadata)
      : file_(std::move(file)),
        properties_(pool),
        reader_(parquet::ParquetFileReader::Open(file_, properties_, metadata)) {}

  void Close() override { reader_->Close(); }
  std::shared_ptr<parquet::FileMetaData> metadata() const override { return reader_->metadata(); }
  std::shared_ptr<parquet::PageIndexReader> GetPageIndexReader() override {
    return reader_->GetPageIndexReader();
  }
  parquet::BloomFilterReader& GetBloomFilterReader() override {
    return reader_->GetBloomFilterReader();
  }

  std::shared_ptr<parquet::RowGroupReader> GetRowGroup(int i) override {
    auto group = reader_->RowGroup(i);
    // The ordinary scan requests a row group per leaf. Avoid allocating
    // wrappers if even the entire group falls below the chunk threshold.
    // Older writers may compress V2 pages even when the header says otherwise.
    if (group->metadata()->total_byte_size() < kMinChunkBytes ||
        metadata()->writer_version().VersionLt(
            parquet::ApplicationVersion::PARQUET_CPP_10353_FIXED_VERSION())) {
      return group;
    }
    return std::make_shared<parquet::RowGroupReader>(
        std::make_unique<RowGroup>(*this, i, std::move(group)));
  }

 private:
  static constexpr int64_t kMinChunkBytes = int64_t{64} * 1024;

  class RowGroup final : public parquet::RowGroupReader::Contents {
   public:
    RowGroup(SnappyFileContents& file, int index, std::shared_ptr<parquet::RowGroupReader> group)
        : file_(file), index_(index), group_(std::move(group)) {}

    const parquet::RowGroupMetaData* metadata() const override { return group_->metadata(); }
    const parquet::ReaderProperties* properties() const override { return &file_.properties_; }

    std::unique_ptr<parquet::PageReader> GetColumnPageReader(int i) override {
      const auto& column = *metadata()->schema()->Column(i);
      if (column.physical_type() != parquet::Type::INT64 || column.max_repetition_level() != 0 ||
          column.max_definition_level() > 1) {
        return group_->GetColumnPageReader(i);
      }
      const auto chunk = metadata()->ColumnChunk(i);
      if (!CanDecode(*chunk)) {
        return group_->GetColumnPageReader(i);
      }
      // Use the same validated chunk range and exact, pool-backed read as Arrow.
      const auto ranges = file_.reader_->GetReadRanges({index_}, {i});
      PARQUET_THROW_NOT_OK(ranges.status());
      if (ranges->size() != 1) {
        return group_->GetColumnPageReader(i);
      }
      const auto& range = ranges->front();
      const auto data = file_.file_->ReadAt(range.offset, range.length, /*allow_short_read=*/false);
      PARQUET_THROW_NOT_OK(data.status());
      return std::make_unique<SnappyPages>(*data, chunk->num_values(), *properties(), column);
    }

   private:
    static bool CanDecode(const parquet::ColumnChunkMetaData& chunk) {
      if (chunk.compression() != parquet::Compression::SNAPPY || chunk.has_dictionary_page() ||
          chunk.total_uncompressed_size() < kMinChunkBytes ||
          chunk.total_compressed_size() >= chunk.total_uncompressed_size() ||
          chunk.crypto_metadata() != nullptr) {
        return false;
      }
      // RLE and BIT_PACKED may encode levels alongside the plain values.
      const auto& encodings = chunk.encodings();
      return std::ranges::contains(encodings, parquet::Encoding::PLAIN) &&
             std::ranges::all_of(encodings, [](parquet::Encoding::type encoding) {
               return encoding == parquet::Encoding::PLAIN || encoding == parquet::Encoding::RLE ||
                      encoding == parquet::Encoding::BIT_PACKED;
             });
    }

    SnappyFileContents& file_;
    int index_;
    std::shared_ptr<parquet::RowGroupReader> group_;
  };

  std::shared_ptr<arrow::io::RandomAccessFile> file_;
  parquet::ReaderProperties properties_;
  std::unique_ptr<parquet::ParquetFileReader> reader_;
};

}  // namespace antb1::io
