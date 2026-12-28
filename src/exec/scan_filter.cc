#include "antb1/exec/scan_filter.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <bit>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <functional>
#include <limits>
#include <memory>
#include <numeric>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <variant>
#include <vector>

#include <arrow/api.h>
#include <arrow/util/bit_util.h>
#include <arrow/util/bitmap_ops.h>
#include <arrow/util/bitmap_reader.h>
#include <arrow/util/endian.h>
#include <arrow/util/ubsan.h>

#include "antb1/common/narrow.h"
#include "antb1/exec/filter.h"
#include "antb1/exec/join_table.h"
#include "antb1/exec/like.h"
#include "antb1/exec/profile.h"
#include "antb1/plan/logical_plan.h"
#include "antb1/plan/table.h"

#include "group_table.h"

namespace antb1::exec {
namespace {

using Kind = plan::Predicate::Kind;

bool BitAt(const std::uint8_t* bits, int64_t i) {
  return arrow::bit_util::GetBit(bits, static_cast<std::uint64_t>(i));
}

// Clears the bits of the selected rows of `values` that are NULL or fail `test`.
template <typename Test>
void KeepStrings(const plan::ScanValues& values, int64_t offset, std::uint8_t* selected,
                 const Test& test) {
  for (int64_t i = 0; i < values.rows; ++i) {
    if (!BitAt(selected, offset + i)) {
      continue;
    }
    if ((values.validity != nullptr && !BitAt(values.validity, i)) ||
        !test(values.strings[static_cast<std::size_t>(i)])) {
      arrow::bit_util::ClearBit(selected, offset + i);
    }
  }
}

// Intersect a selection with dictionary matches, one word at a time. A previous predicate can
// leave very few rows to test. Mask out NULLs first: their indices need not be valid.
void KeepMatchingIndices(const plan::ScanValues& values, int64_t offset, std::uint8_t* selected,
                         std::span<const std::uint8_t> matches) {
  const auto match = [&](int64_t row) {
    const auto index = values.indices[static_cast<std::size_t>(row)];
    return matches[static_cast<std::size_t>(index)];
  };
  const auto apply_one = [&](int64_t row) {
    if (BitAt(selected, offset + row) &&
        ((values.validity != nullptr && !BitAt(values.validity, row)) || match(row) == 0)) {
      arrow::bit_util::ClearBit(selected, offset + row);
    }
  };

  // Align stores to whole bytes of the selection. Validity starts at the piece's row zero,
  // so its reader may still need a bit offset.
  int64_t first = 0;
  while (first < values.rows && (offset + first) % 8 != 0) {
    apply_one(first++);
  }
  std::optional<arrow::internal::BitmapUInt64Reader> validity;
  if (values.validity != nullptr) {
    validity.emplace(values.validity, first, values.rows - first);
  }
  for (; first <= values.rows - 64; first += 64) {
    auto* bytes = selected + ((offset + first) / 8);
    auto word = arrow::bit_util::FromLittleEndian(arrow::util::SafeLoadAs<std::uint64_t>(bytes));
    if (validity) {
      word &= validity->NextWord();
    }
    std::uint64_t kept = 0;
    if (word == std::numeric_limits<std::uint64_t>::max()) {
      // The first predicate on a non-nullable column can read consecutive indices.
      for (unsigned bit = 0; bit < 64; ++bit) {
        kept |= static_cast<std::uint64_t>(match(first + bit)) << bit;
      }
    } else {
      // Each match is 0 or 1. Retain its bit without branching on the predicate outcome.
      while (word != 0) {
        const auto lowest = word & (~word + 1);
        kept |= lowest * match(first + std::bit_width(lowest) - 1);
        word ^= lowest;
      }
    }
    arrow::util::SafeStore(bytes, arrow::bit_util::ToLittleEndian(kept));
  }
  for (; first < values.rows; ++first) {
    apply_one(first);
  }
}

// Evaluate `test` once per distinct value of the chunk's dictionary and then read one index per
// selected row. Every predicate kind gets this and none of them knows about it: a dictionary
// says nothing about what is being asked of a value, only that the same value recurs (ADR 0020).
//
// Taken only when there are no more distinct values than rows in the piece. The dictionary belongs
// to the whole column chunk while a piece is at most a page of it, so a dictionary far larger than
// the piece would cost more evaluations than the rows it saves -- the one shape where asking per
// value is the slower question.
template <class Test>
bool KeepByDictionary(const plan::ScanValues& values, int64_t offset, std::uint8_t* selected,
                      const Test& test) {
  if (values.dictionary.empty() || values.indices.size() != static_cast<std::size_t>(values.rows) ||
      std::cmp_greater(values.dictionary.size(), values.rows)) {
    return false;
  }
  // A byte per distinct value keeps the lookup on each selected row to a single load.
  std::vector<std::uint8_t> matches(values.dictionary.size());
  for (std::size_t d = 0; d < values.dictionary.size(); ++d) {
    matches[d] = static_cast<std::uint8_t>(test(values.dictionary[d]) ? 1 : 0);
  }
  KeepMatchingIndices(values, offset, selected, matches);
  return true;
}

// One predicate on a VARCHAR column, evaluated on views.
class StringPredicate {
 public:
  static arrow::Result<StringPredicate> Make(const plan::Predicate& p) {
    StringPredicate out;
    out.kind_ = p.kind;
    out.op_ = p.op;
    const auto text = [](const plan::Constant& c) -> arrow::Result<std::string> {
      const auto* bytes = std::get_if<std::string>(&c.value);
      if (bytes == nullptr) {
        return arrow::Status::Invalid("a VARCHAR column compared with a non-VARCHAR constant");
      }
      return *bytes;
    };
    switch (p.kind) {
      case Kind::kCompare: {
        ARROW_ASSIGN_OR_RAISE(out.constant_, text(p.constant));
        break;
      }
      case Kind::kLike:
      case Kind::kNotLike: {
        ARROW_ASSIGN_OR_RAISE(const std::string pattern, text(p.constant));
        out.pattern_.emplace(pattern);
        break;
      }
      case Kind::kIn:
      case Kind::kNotIn:
        if (p.values.empty()) {
          return arrow::Status::Invalid("IN without values");
        }
        for (const plan::Constant& value : p.values) {
          ARROW_ASSIGN_OR_RAISE(std::string bytes, text(value));
          out.values_.push_back(std::move(bytes));
        }
        std::ranges::sort(out.values_);
        break;
      default:
        break;
    }
    return out;
  }

  void Apply(const plan::ScanValues& values, int64_t offset, std::uint8_t* selected) const {
    const std::string_view c = constant_;
    const auto keep = [&](const auto& test) {
      if (!KeepByDictionary(values, offset, selected, test)) {
        KeepStrings(values, offset, selected, test);
      }
    };
    switch (kind_) {
      case Kind::kCompare:
        switch (op_) {
          case plan::CompareOp::kEq:
            keep([c](std::string_view v) { return v == c; });
            break;
          case plan::CompareOp::kNe:
            keep([c](std::string_view v) { return v != c; });
            break;
          case plan::CompareOp::kLt:
            keep([c](std::string_view v) { return v < c; });
            break;
          case plan::CompareOp::kLe:
            keep([c](std::string_view v) { return v <= c; });
            break;
          case plan::CompareOp::kGt:
            keep([c](std::string_view v) { return v > c; });
            break;
          case plan::CompareOp::kGe:
            keep([c](std::string_view v) { return v >= c; });
            break;
        }
        break;
      case Kind::kLike:
        keep([this](std::string_view v) { return pattern_->Matches(v); });
        break;
      case Kind::kNotLike:
        keep([this](std::string_view v) { return !pattern_->Matches(v); });
        break;
      case Kind::kIn:
        keep([this](std::string_view v) { return Holds(v); });
        break;
      case Kind::kNotIn:
        keep([this](std::string_view v) { return !Holds(v); });
        break;
      default:  // kIsNotNull: NULL fails
        keep([](std::string_view) { return true; });
        break;
    }
  }

 private:
  // Whether the IN list holds `v`. A short list is walked rather than searched: a binary search
  // calls std::less<> on string_views, which is an out-of-line memcmp, where a length test rejects
  // most candidates before any byte is read. Measured over a seven-value CHAR column, 20M rows:
  // 12.5 ns a row for the search against 5.6 for the walk. The search wins again once the list is
  // long enough for log2(n) comparisons to beat n length tests, so both are kept and the list's
  // size chooses -- and where the column's dictionary is available neither runs more than once per
  // distinct value (KeepByDictionary).
  [[nodiscard]] bool Holds(std::string_view v) const {
    if (values_.size() > kLinearValues) {
      return std::ranges::binary_search(values_, v, std::less<>());
    }
    return std::ranges::any_of(values_, [v](const std::string& candidate) {
      return candidate.size() == v.size() && std::memcmp(candidate.data(), v.data(), v.size()) == 0;
    });
  }

  static constexpr std::size_t kLinearValues = 8;

  Kind kind_ = Kind::kIsNotNull;
  plan::CompareOp op_ = plan::CompareOp::kEq;
  std::string constant_;                // kCompare
  std::optional<LikePattern> pattern_;  // kLike and kNotLike
  std::vector<std::string> values_;     // kIn and kNotIn, sorted bytewise
};

// The predicates of one scan column.
// Per-column cost, in units of a hundredth of a second over the measurement below, and measured
// end to end rather than guessed: one predicate on one column of 600 million rows at four threads,
// the column held constant so the decode is constant, wall seconds ->
//
//   a DATE column, one range bound        0.389   (two bounds: also 0.389)
//   a VARCHAR column, = one value         1.560
//   a VARCHAR column, IN two values       2.156
//   a VARCHAR column, LIKE a suffix       2.742
//
// What belongs in this weight is only the work a LATE position avoids, because that is the only
// work the order can move. A column's decode is not it: io reads every row of every one of the
// filter's columns whatever the selection says, and a fixed-width column's predicate is an Arrow
// kernel over the whole array (io::FilteredScanReader::FilterStrings and ReadFixed). What a late
// position does avoid is the per-row predicate work on a VARCHAR column, which skips the rows
// already rejected, and the copy of the values it keeps.
//
// So the 1.560 s above is mostly unavoidable and only its difference from 2.156 s is not: one value
// compared is 0.596 s. Taking a hundredth of a second as the unit,
//
//   one value compared, length and memcmp    60 units   (0.596 s)
//   one LIKE pattern matched                180 units   (2.742 s less the 0.964 s decode)
//   a fixed-width column's predicates         1 unit    (under the noise floor; see below)
//
// A fixed-width column gets 1 rather than 0 because two bounds on a DATE column cost what one bound
// does, 0.389 s either way, which puts its avoidable work under the ~0.005 s those repeats agree
// to -- under a single unit, not at zero. Zero would also break the comparator (see Order).
//
// Measured against the two orders this gets right and the old one got wrong: a fixed-width column
// removing a seventh of the rows, and a VARCHAR column with two predicates removing almost all of
// them, run 2.13 s with the fixed-width column first and 2.30 s with it last -- the fixed-width
// column should go first even though it removes far less, because its own work costs the same
// wherever it goes.
//
// A dictionary-encoded VARCHAR column is far cheaper than these weights (ADR 0020: 0.19 ns a row
// against 5.6), but whether Arrow will grant the dictionary is known only when the chunk is read,
// which is after this order is fixed. So the weights are the undiscounted ones, and a column that
// turns out to be dictionary-encoded is ordered more pessimistically than it deserves.
constexpr std::int64_t kFixedWidthCost = 1;
constexpr std::int64_t kStringCompareCost = 60;
constexpr std::int64_t kStringLikeCost = 180;

// The fraction of rows a predicate is assumed to keep, out of kAllSurvive, when nothing is known
// about the column's values. These mirror the no-statistics defaults of plan::PredicateRows
// (src/plan/join_order.cc) and are deliberately a separate, coarser statement: that one estimates
// a relation's rows for the join order and divides by a column's domain where the footers give
// one, while this one ranks columns within a scan and has no statistics at hand at all. Neither
// term dominates: what a column removes spans 10..100 of these, and nothing at all for the kinds
// assumed to keep every row, which is as wide a span as the weights above. So both halves of the
// rank decide real orders, and the next real improvement here is this column's own part
// statistics, which the scan could reach through plan::Table::part_stats.
constexpr std::int64_t kAllSurvive = 100;
constexpr std::int64_t kEqualSurvives = 10;
constexpr std::int64_t kRangeSurvives = 33;
constexpr std::int64_t kLikeSurvives = 25;

struct ColumnPredicates {
  bool strings = false;                     // VARCHAR: evaluated on views
  std::shared_ptr<arrow::Schema> schema;    // the column alone (fixed-width)
  std::vector<PredicateEvaluator> fixed;    // fixed-width, on the column alone
  std::vector<StringPredicate> on_strings;  // VARCHAR
  // What reading and filtering this column costs -- its read plus a term per predicate -- and what
  // fraction of rows survives it, for the order the scan applies the columns in (Order below). Both
  // are per column, because the unit the scan loops over is a column: it reads one, narrows the
  // selection, and only then reads the next.
  std::int64_t cost = 0;
  std::int64_t survives = kAllSurvive;  // out of kAllSurvive
};

class PredicateScanFilter final : public plan::ScanFilter {
 public:
  PredicateScanFilter(std::vector<int> columns, std::vector<ColumnPredicates> predicates,
                      arrow::MemoryPool* pool,
                      std::shared_ptr<std::atomic<int64_t>> dictionary_pieces,
                      std::shared_ptr<std::atomic<int64_t>> fixed_dropped)
      : columns_(std::move(columns)),
        predicates_(std::move(predicates)),
        pool_(pool),
        dictionary_pieces_(std::move(dictionary_pieces)),
        fixed_dropped_(std::move(fixed_dropped)) {}

  [[nodiscard]] const std::vector<int>& columns() const override { return columns_; }

  arrow::Status Apply(int column, const plan::ScanValues& values, int64_t offset,
                      std::uint8_t* selected) const override {
    if (column < 0 || std::cmp_greater_equal(column, predicates_.size())) {
      return arrow::Status::Invalid("scan filter: no column ", column);
    }
    const ColumnPredicates& c = predicates_[static_cast<std::size_t>(column)];
    if (c.strings) {
      // Either shape plan::ScanValues documents: one view per row, or a dictionary and one index
      // per row with no views at all. Even a returned column can defer gathering strings until
      // after filtering. The second shape requires KeepByDictionary to take it, since the per-row
      // fallback would otherwise read missing views. Check the same condition as the table.
      if (values.array != nullptr) {
        return arrow::Status::Invalid("scan filter: a VARCHAR column is not an array");
      }
      const bool views = std::cmp_equal(values.strings.size(), values.rows);
      const bool by_dictionary = !values.dictionary.empty() &&
                                 values.indices.size() == static_cast<std::size_t>(values.rows) &&
                                 std::cmp_less_equal(values.dictionary.size(), values.rows);
      if (!views && !by_dictionary) {
        return arrow::Status::Invalid(
            "scan filter: a VARCHAR column needs one view per row, or a dictionary no larger than "
            "the piece with one index per row");
      }
      // Counted here because nothing above the scan can see it: whether a predicate was asked once
      // a distinct value or once a row is decided per piece, by the encoding of the chunk it came
      // from, and a scan that silently stops asking the cheap question looks exactly like one that
      // still asks it. One add a piece, not a row, and atomic because a ScanFilter is applied by
      // several parts at once.
      if (by_dictionary && dictionary_pieces_ != nullptr) {
        dictionary_pieces_->fetch_add(1, std::memory_order_relaxed);
      }
      for (const StringPredicate& p : c.on_strings) {
        p.Apply(values, offset, selected);
      }
      return arrow::Status::OK();
    }
    if (values.array == nullptr || values.array->length() != values.rows ||
        !values.array->type()->Equals(*c.schema->field(0)->type())) {
      return arrow::Status::Invalid("scan filter: values of another type than the column's");
    }
    const int64_t before = fixed_dropped_ == nullptr
                               ? 0
                               : arrow::internal::CountSetBits(selected, offset, values.rows);
    const auto batch = arrow::RecordBatch::Make(c.schema, values.rows, {values.array});
    for (const PredicateEvaluator& evaluator : c.fixed) {
      ARROW_ASSIGN_OR_RAISE(const arrow::Datum result,
                            evaluator.Evaluate(*batch, pool_, /*kleene=*/false));
      ARROW_ASSIGN_OR_RAISE(const auto passed,
                            result.is_array()
                                ? arrow::Result<std::shared_ptr<arrow::Array>>(result.make_array())
                                : arrow::MakeArrayFromScalar(*result.scalar(), values.rows, pool_));
      // selected &= value, and &= validity where the result has NULLs (NULL fails).
      const arrow::ArrayData& mask = *passed->data();
      ARROW_ASSIGN_OR_RAISE(auto kept, arrow::AllocateEmptyBitmap(values.rows, pool_));
      arrow::internal::BitmapAnd(selected, offset, mask.buffers[1]->data(), mask.offset,
                                 values.rows, 0, kept->mutable_data());
      if (passed->null_count() > 0) {
        ARROW_ASSIGN_OR_RAISE(auto valid, arrow::AllocateEmptyBitmap(values.rows, pool_));
        arrow::internal::BitmapAnd(kept->data(), 0, mask.buffers[0]->data(), mask.offset,
                                   values.rows, 0, valid->mutable_data());
        kept = std::move(valid);
      }
      arrow::internal::CopyBitmap(kept->data(), 0, values.rows, selected, offset);
    }
    if (fixed_dropped_ != nullptr) {
      fixed_dropped_->fetch_add(
          before - arrow::internal::CountSetBits(selected, offset, values.rows),
          std::memory_order_relaxed);
    }
    return arrow::Status::OK();
  }

 private:
  std::vector<int> columns_;
  std::vector<ColumnPredicates> predicates_;  // per position of columns_
  arrow::MemoryPool* pool_;
  // How many (column, piece) pairs took the dictionary rather than one compare a row; nullptr:
  // not counted.
  std::shared_ptr<std::atomic<int64_t>> dictionary_pieces_;
  std::shared_ptr<std::atomic<int64_t>> fixed_dropped_;
};

// A hash join's key filter as a scan filter: one column, and a hash per row computed with the very
// function the build hashed its keys with, so the two cannot disagree. Immutable once made, and
// Apply is const, so every part of a query applies the one object concurrently.
class KeyScanFilter final : public plan::ScanFilter {
 public:
  KeyScanFilter(std::shared_ptr<const KeyFilter> filter, int column,
                std::shared_ptr<std::atomic<int64_t>> dropped, bool use_dense_range)
      : filter_(std::move(filter)),
        columns_{column},
        dropped_(std::move(dropped)),
        use_dense_range_(use_dense_range) {}

  [[nodiscard]] const std::vector<int>& columns() const override { return columns_; }

  arrow::Status Apply(int column, const plan::ScanValues& values, int64_t offset,
                      std::uint8_t* selected) const override {
    if (column != 0) {
      return arrow::Status::Invalid("no such filter column");
    }
    if (values.array == nullptr) {
      // A VARCHAR column, which MakeKeyScanFilter refuses: nothing to hash here.
      return arrow::Status::Invalid("a key scan filter needs a fixed-width column");
    }
    // The row count first, because the loop below runs to it while `hashes` is sized from the
    // array, and because a negative one would overflow the offset check's own subtraction. Then the
    // offset, the bit of the batch's first row, which plan::ScanFilter documents and every caller
    // gives: this is the one filter that does arithmetic on it, and `offset + row` is the bit
    // ClearBit writes, so a negative offset -- or one so large that the sum wraps -- would clear a
    // bit before the mask instead of in it.
    if (values.rows < 0 || values.array->length() != values.rows) {
      return arrow::Status::Invalid("a key scan filter was given ", values.rows, " rows of a ",
                                    values.array->length(), "-row column");
    }
    if (offset < 0 || offset > std::numeric_limits<int64_t>::max() - values.rows) {
      return arrow::Status::Invalid("a scan filter's offset is outside the selection: ", offset);
    }
    if (filter_->has_exact_bitmap()) {
      const auto contains = [&](int64_t key) { return filter_->ContainsExact(key); };
      switch (values.array->type_id()) {
        case arrow::Type::INT32:
          return ApplyInteger(static_cast<const arrow::Int32Array&>(*values.array), contains,
                              offset, selected);
        case arrow::Type::INT64:
          return ApplyInteger(static_cast<const arrow::Int64Array&>(*values.array), contains,
                              offset, selected);
        default:
          break;
      }
    }
    if (const auto range = filter_->dense_range(); use_dense_range_ && range) {
      const auto contains = [&](int64_t key) {
        return key >= range->first && key <= range->second;
      };
      switch (values.array->type_id()) {
        case arrow::Type::INT32:
          return ApplyInteger(static_cast<const arrow::Int32Array&>(*values.array), contains,
                              offset, selected);
        case arrow::Type::INT64:
          return ApplyInteger(static_cast<const arrow::Int64Array&>(*values.array), contains,
                              offset, selected);
        default:
          break;
      }
    }
    // All Bloom paths use the build's hash, including its treatment of NULLs.
    const arrow::compute::ExecBatch keys({values.array}, values.rows);
    const auto count = SelectionCount(selected, offset, values.rows);
    if (count && *count * 8 < values.rows) {
      if (*count == 0) {
        return SelectedGroupHashes(keys, {}, {});  // Still validate the key type.
      }
      return ApplySparse(keys, offset, selected);
    }
    // With fewer than half the rows selected, probing even fully masked runs
    // can cost more than looking up just the survivors.
    if (count && *count * 2 >= values.rows && values.rows >= 1024 &&
        values.array->null_count() == 0) {
      if (values.array->type_id() == arrow::Type::INT32) {
        const auto* data = static_cast<const arrow::Int32Array&>(*values.array).raw_values();
        if (RepeatedKeys(data, values.rows)) {
          return ApplyRuns(keys, data, offset, selected, *count);
        }
      } else if (values.array->type_id() == arrow::Type::INT64) {
        const auto* data = static_cast<const arrow::Int64Array&>(*values.array).raw_values();
        if (RepeatedKeys(data, values.rows)) {
          return ApplyRuns(keys, data, offset, selected, *count);
        }
      }
    }
    ARROW_ASSIGN_OR_RAISE(const std::vector<std::uint64_t> hashes, KeyHashes(keys));
    // How far ahead to warm the filter's cache lines. A probe row's read has no locality, so
    // without this every row waits on one; the distance has to cover the latency at the rate the
    // loop runs, which is why it is far longer than the eight rows ADR 0019's table uses -- that
    // one walks a table it has just built and this one an 8 MB filter. Measured on the 80 M-row
    // probe of Q16 at SF 100, scan time summed over parts: 1.443 s at 8 rows, 1.321 at 16, 1.228
    // at 32, 1.142 at 64, 1.125 at 128 and back up to 1.189 at 256, where the lines are evicted
    // before they are read.
    //
    // The dense loop prefetches for every row, including rows another filter has already cleared.
    // Where this filter shares a scan with pushed predicates
    // (MakeBothScanFilters) most bits are clear by the time the key column arrives, so the obvious
    // economy is to test the bit before issuing the prefetch. Measured, that is **1.010x over the
    // 22 and 1.028x on the query it was meant to help** (7 repeats, interleaved and rotated, the
    // guard the only change). A prefetch is a non-blocking hint whose line is evicted harmlessly if
    // nothing reads it; the bitmap read needed to avoid issuing one is not. The lookup below is
    // already behind the bit test, which is the half that pays.
    constexpr int64_t kPrefetch = 128;
    int64_t dropped = 0;
    for (int64_t row = 0; row < values.rows; ++row) {
      if (row + kPrefetch < values.rows) {
        filter_->Prefetch(hashes[static_cast<std::size_t>(row + kPrefetch)]);
      }
      // GetBit takes an unsigned index and ClearBit a signed one, so each gets its own.
      const int64_t bit = offset + row;
      if (arrow::bit_util::GetBit(selected, Narrow<std::uint64_t>(bit)) &&
          !filter_->MayContain(hashes[static_cast<std::size_t>(row)])) {
        arrow::bit_util::ClearBit(selected, bit);
        ++dropped;
      }
    }
    RecordDrops(dropped);
    return arrow::Status::OK();
  }

 private:
  // SelectedGroupHashes takes 32-bit batch-relative rows. Skip counting tiny batches.
  static std::optional<int64_t> SelectionCount(const std::uint8_t* selected, int64_t offset,
                                               int64_t rows) {
    if (rows >= 64 && std::in_range<std::uint32_t>(rows)) {
      return arrow::internal::CountSetBits(selected, offset, rows);
    }
    return std::nullopt;
  }

  // The reader handles unaligned offsets and masks the final word. Consume the word
  // before visiting any row so the visitor can clear bits of the selection in place.
  template <typename Visit>
  static void VisitSelectedWord(arrow::internal::BitmapUInt64Reader& reader, const Visit& visit) {
    const auto start = reader.position();
    auto word = reader.NextWord();
    while (word != 0) {
      const auto lowest = word & (~word + 1);
      visit(start + std::bit_width(lowest) - 1);
      word ^= lowest;
    }
  }

  // Only count rows cleared by this filter, excluding prior rejections (D3).
  void RecordDrops(int64_t dropped) const {
    if (dropped_ != nullptr && dropped > 0) {
      dropped_->fetch_add(dropped, std::memory_order_relaxed);
    }
  }

  // Sample 64 adjacent pairs in each quarter of a batch of at least 1024 rows.
  // Require enough repetition to at least halve the expected lookup count.
  template <typename T>
  static bool RepeatedKeys(const T* data, int64_t rows) {
    constexpr int64_t kSamples = 4;
    constexpr int64_t kPairs = 64;
    int64_t equal = 0;
    for (int64_t sample = 0; sample < kSamples; ++sample) {
      const auto* start = data + (sample * (rows / kSamples));
      for (int64_t i = 0; i < kPairs; ++i) {
        equal += start[i] == start[i + 1] ? 1 : 0;
      }
    }
    return equal * 2 >= kSamples * kPairs;
  }

  // Hash and probe once per run, even if an earlier predicate cleared its first row.
  // A hit leaves the selection unchanged. Clear successive misses as one range.
  template <typename T>
  arrow::Status ApplyRuns(const arrow::compute::ExecBatch& keys, const T* data, int64_t offset,
                          std::uint8_t* selected, int64_t before) const {
    constexpr std::size_t kTile = 1024;
    constexpr std::size_t kPrefetch = 64;
    std::array<std::uint32_t, kTile + 1> starts;
    std::array<std::uint64_t, kTile> hashes;
    const auto rows = Narrow<std::uint32_t>(keys.length);
    std::uint32_t first = 0;
    std::uint32_t pending = 0;  // First row after the last hit, even across tiles.
    while (first < rows) {
      starts[0] = first;
      std::size_t count = 1;
      // Overwrite a tentative boundary on equal keys instead of branching per row.
      auto end = first + 1;
      for (; end < rows; ++end) {
        starts[count] = end;
        count += data[end] != data[end - 1] ? 1U : 0U;
        if (count > kTile) {
          count = kTile;
          break;
        }
      }
      starts[count] = end;
      ARROW_RETURN_NOT_OK(SelectedGroupHashes(keys, std::span(starts).first(count),
                                              std::span(hashes).first(count)));
      for (std::size_t i = 0; i < count; ++i) {
        if (i + kPrefetch < count) {
          filter_->Prefetch(hashes[i + kPrefetch]);
        }
        if (filter_->MayContain(hashes[i])) {
          if (pending < starts[i]) {
            arrow::bit_util::ClearBitmap(selected, offset + pending, starts[i] - pending);
          }
          pending = starts[i + 1];
        }
      }
      first = end;
    }
    if (pending < rows) {
      arrow::bit_util::ClearBitmap(selected, offset + pending, rows - pending);
    }
    if (dropped_ != nullptr) {
      RecordDrops(before - arrow::internal::CountSetBits(selected, offset, keys.length));
    }
    return arrow::Status::OK();
  }

  arrow::Status ApplySparse(const arrow::compute::ExecBatch& keys, int64_t offset,
                            std::uint8_t* selected) const {
    // Keep scratch bounded even when survivors cluster. Leave room for an entire bitmap word
    // before reading it, so the inner loop only visits set bits.
    constexpr std::size_t kTile = 1024;
    constexpr std::size_t kPrefetch = 64;
    std::array<std::uint32_t, kTile> rows;
    std::array<std::uint64_t, kTile> hashes;
    arrow::internal::BitmapUInt64Reader reader(selected, offset, keys.length);
    int64_t dropped = 0;
    while (reader.position() < keys.length) {
      std::size_t count = 0;
      while (count <= kTile - 64 && reader.position() < keys.length) {
        VisitSelectedWord(reader, [&](int64_t row) { rows[count++] = Narrow<std::uint32_t>(row); });
      }
      ARROW_RETURN_NOT_OK(
          SelectedGroupHashes(keys, std::span(rows).first(count), std::span(hashes).first(count)));
      for (std::size_t i = 0; i < count; ++i) {
        if (i + kPrefetch < count) {
          filter_->Prefetch(hashes[i + kPrefetch]);
        }
        if (!filter_->MayContain(hashes[i])) {
          arrow::bit_util::ClearBit(selected, offset + rows[i]);
          ++dropped;
        }
      }
    }
    RecordDrops(dropped);
    return arrow::Status::OK();
  }

  template <typename Array, typename Contains>
  arrow::Status ApplyInteger(const Array& array, const Contains& contains, int64_t offset,
                             std::uint8_t* selected) const {
    const auto* values = array.raw_values();
    const auto* validity = array.null_bitmap_data();
    int64_t dropped = 0;
    constexpr int64_t kRowsPerByte = 8;
    int64_t row = 0;
    const auto keep_row = [&](int64_t i) {
      return (validity == nullptr || BitAt(validity, array.offset() + i)) && contains(values[i]);
    };
    const auto apply_selected = [&](int64_t i) {
      if (!keep_row(i)) {
        ++dropped;
        arrow::bit_util::ClearBit(selected, offset + i);
      }
    };
    // A large exact bitmap can cost a random load per row. Avoid those loads for
    // rows already rejected by a pushed predicate or a second join filter.
    if (filter_->has_exact_bitmap()) {
      const auto count = SelectionCount(selected, offset, array.length());
      if (count && *count * 8 < array.length()) {
        if (*count == 0) {
          return arrow::Status::OK();
        }
        arrow::internal::BitmapUInt64Reader reader(selected, offset, array.length());
        while (reader.position() < array.length()) {
          VisitSelectedWord(reader, apply_selected);
        }
        RecordDrops(dropped);
        return arrow::Status::OK();
      }
    }
    const auto apply_one = [&](int64_t i) {
      if (BitAt(selected, offset + i)) {
        apply_selected(i);
      }
    };
    while (row < array.length() && (offset + row) % kRowsPerByte != 0) {
      apply_one(row);
      ++row;
    }
    for (; row <= array.length() - kRowsPerByte; row += kRowsPerByte) {
      unsigned mask = 0;
      for (unsigned i = 0; i < kRowsPerByte; ++i) {
        mask |= static_cast<unsigned>(keep_row(row + i)) << i;
      }
      auto& byte = selected[(offset + row) / kRowsPerByte];
      const unsigned before = byte;
      dropped += std::popcount(before & ~mask);
      byte = static_cast<std::uint8_t>(before & mask);
    }
    for (; row < array.length(); ++row) {
      apply_one(row);
    }
    RecordDrops(dropped);
    return arrow::Status::OK();
  }

  std::shared_ptr<const KeyFilter> filter_;
  std::vector<int> columns_;
  std::shared_ptr<std::atomic<int64_t>> dropped_;  // nullptr: the scan is not counting
  bool use_dense_range_;
};

constexpr int64_t kMissingPeriod = std::numeric_limits<int64_t>::min();

bool RouteInteger(const arrow::DataType& type) {
  return type.id() == arrow::Type::INT32 || type.id() == arrow::Type::INT64;
}

int64_t RouteIntegerAt(const arrow::Array& array, int64_t row) {
  return array.type_id() == arrow::Type::INT32
             ? static_cast<const arrow::Int32Array&>(array).Value(row)
             : static_cast<const arrow::Int64Array&>(array).Value(row);
}

class PeriodScanFilter final : public plan::ScanFilter {
 public:
  PeriodScanFilter(std::shared_ptr<const PeriodRoutes> routes, int column)
      : routes_(std::move(routes)), columns_{column} {}

  [[nodiscard]] const std::vector<int>& columns() const override { return columns_; }
  [[nodiscard]] std::shared_ptr<arrow::Field> mapped_field() const override {
    return routes_->field;
  }
  arrow::Status Apply(int /*column*/, const plan::ScanValues& /*values*/, int64_t /*offset*/,
                      std::uint8_t* /*selected*/) const override {
    return arrow::Status::Invalid("a period scan filter must return its mapped values");
  }
  arrow::Result<std::shared_ptr<arrow::Array>> Map(const plan::ScanValues& values,
                                                   std::uint8_t* selected,
                                                   arrow::MemoryPool* pool) const override {
    if (!values.array || !RouteInteger(*values.array->type()) ||
        values.rows != values.array->length()) {
      return arrow::Status::Invalid("a period scan filter needs a fixed-width integer key");
    }
    if (values.array->type_id() == arrow::Type::INT32) {
      return MapValues(static_cast<const arrow::Int32Array&>(*values.array), selected, pool);
    }
    return MapValues(static_cast<const arrow::Int64Array&>(*values.array), selected, pool);
  }

 private:
  template <typename Array>
  arrow::Result<std::shared_ptr<arrow::Array>> MapValues(const Array& keys, std::uint8_t* selected,
                                                         arrow::MemoryPool* pool) const {
    if (routes_->field->type()->id() == arrow::Type::INT32) {
      arrow::Int32Builder out(pool);
      return MapInto(keys, selected, out);
    }
    arrow::Int64Builder out(pool);
    return MapInto(keys, selected, out);
  }

  template <typename Array, typename Builder>
  arrow::Result<std::shared_ptr<arrow::Array>> MapInto(const Array& keys, std::uint8_t* selected,
                                                       Builder& out) const {
    ARROW_RETURN_NOT_OK(out.Reserve(keys.length()));
    const auto* values = routes_->values->data_as<int64_t>();
    const auto span =
        static_cast<std::uint64_t>(routes_->values->size() / int64_t{sizeof(int64_t)});
    const auto first = static_cast<std::uint64_t>(routes_->first);
    const bool nullable = keys.null_count() != 0;
    for (int64_t row = 0; row < keys.length(); ++row) {
      if (!BitAt(selected, row)) {
        continue;
      }
      const auto slot =
          nullable && keys.IsNull(row) ? span : static_cast<std::uint64_t>(keys.Value(row)) - first;
      if (slot >= span || values[slot] == kMissingPeriod) {
        arrow::bit_util::ClearBit(selected, row);
      } else {
        out.UnsafeAppend(static_cast<Builder::value_type>(values[slot]));
      }
    }
    return out.Finish();
  }

  std::shared_ptr<const PeriodRoutes> routes_;
  std::vector<int> columns_;
};

// What `p` adds to its column's cost. A predicate on a fixed-width column adds nothing a late
// position would avoid: its kernel runs over the whole array wherever the column is placed.
std::int64_t CostOf(const ColumnPredicates& c, const plan::Predicate& p) {
  if (!c.strings) {
    return 0;
  }
  switch (p.kind) {
    case Kind::kLike:
    case Kind::kNotLike:
      return kStringLikeCost;
    case Kind::kIn:
    case Kind::kNotIn:
      // One length test and memcmp per value of the list. Linear is right over the range where
      // this term can decide anything: a list of ten values or more is assumed below to keep every
      // row, which sends the column last on selectivity alone whatever its cost, and under ten is
      // also where StringPredicate walks the values instead of searching them.
      return kStringCompareCost * std::max<std::int64_t>(1, Narrow<std::int64_t>(p.values.size()));
    default:
      return kStringCompareCost;
  }
}

// The fraction of rows `p` is assumed to keep, out of kAllSurvive.
std::int64_t SurvivesOf(const plan::Predicate& p) {
  switch (p.kind) {
    case Kind::kCompare:
      switch (p.op) {
        case plan::CompareOp::kEq:
          return kEqualSurvives;
        case plan::CompareOp::kNe:
          return kAllSurvive - kEqualSurvives;
        default:
          return kRangeSurvives;
      }
    case Kind::kIn:
      return std::min(kAllSurvive, kEqualSurvives * Narrow<std::int64_t>(p.values.size()));
    case Kind::kNotIn:
      return kAllSurvive -
             std::min(kAllSurvive, kEqualSurvives * Narrow<std::int64_t>(p.values.size()));
    case Kind::kLike:
      return kLikeSurvives;
    case Kind::kNotLike:
      return kAllSurvive - kLikeSurvives;
    default:  // kIsNotNull and anything else: assume it keeps everything
      return kAllSurvive;
  }
}

// Orders the columns the scan applies, cheapest work per row removed first.
//
// The scan reads one column, narrows the selection, then reads the next, so a column placed early
// pays its cost over every row while the columns after it pay theirs only over the rows it left.
// The order that minimises the total is by ascending `cost / (1 - survives)` -- Hellerstein and
// Stonebraker's rank ordering for a conjunction, and the choke point Dreseler et al. call predicate
// positioning (PVLDB 13(8); ADR 0020, "ordering the columns a scan filters"). Compared as a cross
// product, so no division and no floating point enters a planning decision, and stable, so columns
// of equal rank keep the order the query wrote them in: std::sort would leave their order to the
// standard library and so to the platform, and an EXPLAIN must not depend on that.
//
// A column that removes nothing needs no case of its own: its rank is a division by zero, and the
// cross product sends it last on its own, because every cost is positive.
//
// That a cost is positive is also what makes this comparator a strict weak ordering, which
// stable_sort requires and does not check: with it, the comparison is exactly `cost / removed`
// compared over the rationals extended by the infinity at removed == 0, and a comparison of keys
// drawn from an ordered set is a strict weak ordering by construction. A cost of zero would break
// it -- a (0, 0) column would compare equivalent both to every other zero-cost column and to a
// column of positive cost that those compare strictly before, and an intransitive equivalence in
// stable_sort is undefined behaviour. Hence the assertion below rather than a remark here: a cost
// is a sum of the weights above, so those being positive is the whole condition.
//
// No order changes an answer, so this is worth only time -- and it is worth 2.28x of it: the same
// filter, two bounds on a DATE column and a two-value IN on a VARCHAR one over 600 million rows at
// four threads, read 1.102 s written dates-first and 2.507 s written the other way round, because
// the order was the order of the WHERE clause. Both spellings now read 1.103 s.
//
// The products cannot overflow: a column's cost would have to exceed 9.2e16 for `cost * removed` to
// leave int64, and a cost is bounded by the length of the query's IN lists.
static_assert(kFixedWidthCost > 0 && kStringCompareCost > 0 && kStringLikeCost > 0);

void Order(std::vector<int>& columns, std::vector<ColumnPredicates>& per_column,
           ProfileNode* profile) {
  std::vector<std::size_t> by_rank(columns.size());
  std::ranges::iota(by_rank, std::size_t{0});
  std::ranges::stable_sort(by_rank, [&](std::size_t a, std::size_t b) {
    const std::int64_t removed_a = kAllSurvive - per_column[a].survives;
    const std::int64_t removed_b = kAllSurvive - per_column[b].survives;
    return per_column[a].cost * removed_b < per_column[b].cost * removed_a;
  });
  std::vector<int> ordered_columns;
  std::vector<ColumnPredicates> ordered;
  ordered_columns.reserve(columns.size());
  ordered.reserve(per_column.size());
  for (const std::size_t at : by_rank) {
    if (profile != nullptr && profile->choices() != nullptr) {
      TraceChoice(profile, "runtime", "filter_order", plan::TraceOutcome::kApplied,
                  "rejection_per_cost",
                  {{"column", columns[at]},
                   {"original", at},
                   {"rank", ordered_columns.size()},
                   {"cost", per_column[at].cost},
                   {"removed", kAllSurvive - per_column[at].survives},
                   {"scale", kAllSurvive}});
    }
    ordered_columns.push_back(columns[at]);
    ordered.push_back(std::move(per_column[at]));
  }
  columns = std::move(ordered_columns);
  per_column = std::move(ordered);
}

// Both filters over one mask (MakeBothScanFilters).
//
// Its column list is the **union** of theirs and not the concatenation, because a ScanFilter names
// each column it reads once (plan::ScanFilter, enforced by io's filtered scan) and the two may well
// read the same one -- a predicate on a column that is also the join's key is the ordinary case,
// and concatenating made every such scan fail. So each column of the union carries the position it
// has in each child's own list, or none, and Apply drives whichever of the two reads it: both for a
// shared column, which is sound because each only clears bits of the mask it is handed.
class BothScanFilters : public plan::ScanFilter {
 public:
  BothScanFilters(std::shared_ptr<const plan::ScanFilter> first,
                  std::shared_ptr<const plan::ScanFilter> second)
      : first_(std::move(first)), second_(std::move(second)) {
    const auto place = [this](const std::vector<int>& theirs, bool is_first) {
      for (std::size_t i = 0; i < theirs.size(); ++i) {
        const auto at = std::ranges::find(columns_, theirs[i]);
        if (at == columns_.end()) {
          columns_.push_back(theirs[i]);
          in_first_.push_back(-1);
          in_second_.push_back(-1);
        }
        const auto k =
            Narrow<std::size_t>(std::ranges::find(columns_, theirs[i]) - columns_.begin());
        (is_first ? in_first_ : in_second_)[k] = Narrow<int>(i);
      }
    };
    place(first_->columns(), true);
    place(second_->columns(), false);
  }

  [[nodiscard]] const std::vector<int>& columns() const override { return columns_; }

  arrow::Status Apply(int column, const plan::ScanValues& values, int64_t offset,
                      std::uint8_t* selected) const override {
    if (column < 0 || std::cmp_greater_equal(column, columns_.size())) {
      return arrow::Status::Invalid("a conjunction of scan filters has no column ", column);
    }
    const auto k = Narrow<std::size_t>(column);
    // Each index is a position in that child's own column list, by construction. Both bounds are
    // checked rather than asserted so that the position a child is handed is provably one of its
    // own -- which is what its own Apply documents taking, and what a reader of either side can
    // rely on without following the constructor.
    ARROW_RETURN_NOT_OK(Dispatch(*first_, in_first_[k], values, offset, selected));
    return Dispatch(*second_, in_second_[k], values, offset, selected);
  }

 private:
  // `filter` applied for its own column `at`, or nothing where `at` is -1: this filter's column is
  // not one that filter reads.
  static arrow::Status Dispatch(const plan::ScanFilter& filter, int at,
                                const plan::ScanValues& values, int64_t offset,
                                std::uint8_t* selected) {
    if (at < 0) {
      return arrow::Status::OK();
    }
    if (std::cmp_greater_equal(at, filter.columns().size())) {
      return arrow::Status::Invalid("a conjunction of scan filters names column ", at,
                                    " of a filter that reads ", filter.columns().size());
    }
    return filter.Apply(at, values, offset, selected);
  }

  std::shared_ptr<const plan::ScanFilter> first_;
  std::shared_ptr<const plan::ScanFilter> second_;
  std::vector<int> columns_;    // the union, each position once
  std::vector<int> in_first_;   // where each is in first_->columns(), or -1
  std::vector<int> in_second_;  // and in second_->columns()
};

}  // namespace

arrow::Result<std::shared_ptr<const PeriodRoutes>> MakePeriodRoutes(const JoinTable& table,
                                                                    arrow::MemoryPool* pool) {
  constexpr int64_t kMaxRouteSpan = 65'536;
  const auto& spec = table.spec();
  const auto& schema = *spec.schema();
  const int64_t span = table.key_span();
  if (!table.unique() || span <= 0 || span > kMaxRouteSpan || spec.keys().size() != 1 ||
      spec.keys().front().index != 0 || schema.num_fields() != 2 ||
      !RouteInteger(*schema.field(0)->type()) || !RouteInteger(*schema.field(1)->type()) ||
      !spec.retains(1)) {
    return nullptr;
  }
  const auto& chunks = table.chunks();
  int64_t first = std::numeric_limits<int64_t>::max();
  for (const auto& ref : table.rows()) {
    first = std::min(first, RouteIntegerAt(*chunks[ref.chunk]->column(0), ref.row));
  }
  ARROW_ASSIGN_OR_RAISE(std::shared_ptr<arrow::Buffer> values,
                        arrow::AllocateBuffer(span * int64_t{sizeof(int64_t)}, pool));
  auto* slots = values->mutable_data_as<int64_t>();
  std::fill_n(slots, span, kMissingPeriod);
  for (const auto& ref : table.rows()) {
    const auto& batch = *chunks[ref.chunk];
    const auto& period = *batch.column(1);
    if (period.IsNull(ref.row)) {
      return nullptr;
    }
    const int64_t value = RouteIntegerAt(period, ref.row);
    if (value == kMissingPeriod) {
      return nullptr;
    }
    slots[RouteIntegerAt(*batch.column(0), ref.row) - first] = value;
  }
  return std::make_shared<const PeriodRoutes>(
      PeriodRoutes{.first = first, .values = std::move(values), .field = schema.field(1)});
}

std::shared_ptr<const plan::ScanFilter> MakePeriodScanFilter(
    std::shared_ptr<const PeriodRoutes> routes, int column) {
  return std::make_shared<PeriodScanFilter>(std::move(routes), column);
}

bool PushableToScan(const plan::Predicate& predicate) {
  switch (predicate.kind) {
    case Kind::kCompare:
    case Kind::kIn:
    case Kind::kNotIn:
    case Kind::kLike:
    case Kind::kNotLike:
    case Kind::kIsNotNull:
      return predicate.column.has_value();
    case Kind::kCompareColumns:
    case Kind::kIsDistinct:  // two columns, and true for NULLs, which the scan's filters drop
    case Kind::kIsNotDistinct:
    case Kind::kFalse:
    case Kind::kIsTrue:
    case Kind::kIsNull:  // the scan's per-column filters drop NULL rows; a FilterOperator keeps
                         // them
      return false;
  }
  return false;
}

arrow::Result<std::shared_ptr<const plan::ScanFilter>> MakeKeyScanFilter(
    std::shared_ptr<const KeyFilter> filter, int column,
    std::shared_ptr<std::atomic<int64_t>> dropped, bool use_dense_range) {
  if (filter == nullptr) {
    return arrow::Status::Invalid("a key scan filter without a filter");
  }
  if (column < 0) {
    return arrow::Status::Invalid("a key scan filter on a column outside the scan");
  }
  return std::make_shared<KeyScanFilter>(std::move(filter), column, std::move(dropped),
                                         use_dense_range);
}

arrow::Result<std::shared_ptr<const plan::ScanFilter>> MakeScanFilter(
    const std::vector<plan::Predicate>& predicates, const arrow::Schema& schema,
    arrow::MemoryPool* pool, std::shared_ptr<std::atomic<int64_t>> dictionary_pieces,
    std::shared_ptr<std::atomic<int64_t>> fixed_dropped, ProfileNode* profile) {
  std::vector<int> columns;
  std::vector<ColumnPredicates> per_column;
  for (const plan::Predicate& p : predicates) {
    if (!PushableToScan(p) || !p.column.has_value()) {
      return arrow::Status::Invalid("a predicate the scan cannot apply");
    }
    const int index = p.column->index;
    if (index < 0 || index >= schema.num_fields()) {
      return arrow::Status::Invalid("scan filter on a column outside the scan");
    }
    const auto found = std::ranges::find(columns, index);
    const auto position = static_cast<std::size_t>(found - columns.begin());
    if (found == columns.end()) {
      columns.push_back(index);
      ColumnPredicates c;
      c.strings = schema.field(index)->type()->id() == arrow::Type::BINARY;
      c.cost = c.strings ? 0 : kFixedWidthCost;
      c.schema = arrow::schema({schema.field(index)});
      per_column.push_back(std::move(c));
    }
    ColumnPredicates& c = per_column[position];
    c.cost += CostOf(c, p);
    c.survives = (c.survives * SurvivesOf(p)) / kAllSurvive;
    if (c.strings) {
      // Same checks and errors as the Filter operator's.
      ARROW_RETURN_NOT_OK(PredicateEvaluator::Make(p, schema).status());
      ARROW_ASSIGN_OR_RAISE(StringPredicate string, StringPredicate::Make(p));
      c.on_strings.push_back(std::move(string));
    } else {
      plan::Predicate alone = p;  // over the column alone
      alone.column = plan::BoundColumn{.index = 0, .name = p.column->name, .type = p.column->type};
      ARROW_ASSIGN_OR_RAISE(PredicateEvaluator evaluator,
                            PredicateEvaluator::Make(alone, *c.schema));
      c.fixed.push_back(std::move(evaluator));
    }
  }
  Order(columns, per_column, profile);
  return std::make_shared<const PredicateScanFilter>(std::move(columns), std::move(per_column),
                                                     pool, std::move(dictionary_pieces),
                                                     std::move(fixed_dropped));
}

arrow::Result<std::shared_ptr<const plan::ScanFilter>> MakeBothScanFilters(
    std::shared_ptr<const plan::ScanFilter> first, std::shared_ptr<const plan::ScanFilter> second) {
  if (first == nullptr || second == nullptr) {
    return arrow::Status::Invalid("a conjunction of scan filters without both of them");
  }
  return std::make_shared<const BothScanFilters>(std::move(first), std::move(second));
}

}  // namespace antb1::exec
