#pragma once

#include <array>
#include <cstdint>
#include <memory>
#include <optional>
#include <span>
#include <utility>
#include <vector>

#include <arrow/result.h>
#include <arrow/type_fwd.h>

#include "antb1/common/int128.h"
#include "antb1/exec/memory_budget.h"

namespace antb1::exec {

// A Bloom filter over the key hashes of a hash join's build, for the scan of its probe side to
// reject rows that can match nothing (docs/adr/0029-dynamic-join-filters.md, D1). It answers one
// question -- "is this hash absent?" -- and it must never answer yes for a hash that is present:
// a false positive costs one row's work, a false negative would lose an answer.
//
// The layout is the split-block filter Parquet's own Bloom filters use: one 32-byte block a key,
// chosen by the hash's high bits, with one bit set in each of the block's eight words. Every insert
// and every test touches a single cache line, which is what makes testing hundreds of millions of
// probe rows worth doing at all.
//
// Filled once, on the thread that finished the build, and then only read; `MayContain` is const and
// any number of probe threads call it at once.
class KeyFilter {
 public:
  KeyFilter(const KeyFilter&) = delete;
  KeyFilter& operator=(const KeyFilter&) = delete;
  KeyFilter(KeyFilter&&) = delete;
  KeyFilter& operator=(KeyFilter&&) = delete;
  ~KeyFilter() = default;

  // The bits per key the size is chosen at, which fixes the false-positive rate (about 0.5% for a
  // filter this full, and lower for one the rounding up to whole blocks leaves emptier).
  static constexpr int64_t kBitsPerKey = 16;

  // The largest filter worth building. A filter is probed once a row with no locality at all, so it
  // pays only while it stays in cache: past that every probe row costs a memory round trip, and the
  // filter loses more than the rows it rejects save. Measured at SF 100 on the 22: filters of 6 to
  // 14 MB are worth 0.73x to 0.96x on their queries, and a 45 MB one cost 17% on a query whose
  // build holds a sixth of its probe's keys -- so the boundary is between them.
  //
  // **32 MiB, raised from 16 after re-measuring.** ADR 0032 refused the raise at 1.001x while a
  // scan with pushed predicates could not also take a key filter; ADR 0029's conjunction lifted
  // that, and two queries of the 22 then had a refused candidate. Measured at SF 100 with both
  // thread counts this project measures on, 7 repeats interleaved and rotated, spreads not
  // overlapping: those two go **0.795x and 0.921x on 4 threads, 0.843x and 0.931x on 14**, and the
  // 22 geomean 0.986x and 0.991x. 14 threads is the configuration the cap's own curve below was
  // measured at, and the one least favourable to a bigger filter.
  //
  // **The band's worst case is measured, not assumed.** A build at the top of the band whose keys
  // cover every key of a 200 M-row probe -- so the filter rejects nothing -- costs **1.070x where
  // the build is hashed and 1.533x where it is direct** (ADR 0029 carries the construction). The
  // first is this cap's own exposure and is in line with the curve above. The second is not: a
  // direct probe is two offset loads, so a filter cannot pay there at any rejection rate, and the
  // 16 MiB cap attached one to such builds already. Both queries that gain from this raise build
  // hashed, so refusing D1 for a direct build would close the 1.533x shape and keep both gains --
  // the next item here, and deliberately not bundled with a one-constant change.
  //
  // The bound is quantised, so it cannot interpolate into the measured-bad size: `bytes` rounds up
  // to a power-of-two block count, so this admits builds of 8,388,609 to 16,777,216 keys and the
  // next size is 64 MiB. The query the 17% was measured on builds 22,760,819 keys, sizes to 64 MiB,
  // and stays refused -- verified, not assumed.
  static constexpr int64_t kMaxBytes = int64_t{32} * 1024 * 1024;

  // The most keys published as values beside the bits (D2). A part's range is tested against them
  // with one binary search, which is free whether it prunes anything or not, so what has to be
  // bounded is the publication rather than the test: at this cap the sort is of the order of a
  // millisecond and the array a megabyte, against a build that has by then copied every column of
  // 65,536 rows. Above it only the interval is published, which costs nothing to collect.
  static constexpr int64_t kMaxPublishedKeys = int64_t{64} * 1024;

  // A filter sized for `num_keys` of them, every bit clear, charged to `budget` (nullptr: no
  // budget). Null -- not an error -- when `num_keys` is not positive or when the filter would not
  // fit the
  // budget: a filter that cannot be afforded is one the probe does without, exactly as it does
  // today, which is why this is not an OutOfMemory. OutOfMemory only if the reservation the size
  // test already approved then fails.
  // With range_only, keep the same publication limits but return a completed part filter.
  // Its Bloom test always passes and adding hashes has no effect on the published interval.
  static arrow::Result<std::shared_ptr<KeyFilter>> Make(
      int64_t num_keys, MemoryBudget* budget,
      std::optional<std::pair<int64_t, int64_t>> range_only = std::nullopt);

  // An exact row filter for one INT32 or INT64 column of a composite build. Returns null for
  // NULL keys, unsupported input, a wide or dense domain or insufficient memory. Only
  // ContainsExact can reject a key here. Hash and part tests always pass.
  [[nodiscard]] static std::shared_ptr<const KeyFilter> TryMakeComponentBitmap(
      std::span<const std::shared_ptr<arrow::RecordBatch>> chunks, int column,
      MemoryBudget* budget);

  // Adds `hash`. Not thread-safe: the build fills the filter on one thread before any probe reads
  // it.
  void Add(std::uint64_t hash);
  // Adds every hash of `hashes`.
  void Add(std::span<const std::uint64_t> hashes);

  // Whether `hash` may have been added: false means it certainly was not. Const and callable from
  // any number of threads at once, with no synchronisation of its own -- the build's completion
  // already orders every Add before the first probe (hash_join.cc's PrepareBuilds).
  //
  // Defined here, not in the .cc, because the probe calls it once a row from another translation
  // unit and the build has no link-time optimization: out of line it would cost a call and the
  // eight multiplications of the mask could not fold into the caller.
  [[nodiscard]] bool MayContain(std::uint64_t hash) const {
    const std::uint32_t* block = BlockOf(hash);
    for (std::size_t word = 0; word < kWordsPerBlock; ++word) {
      if ((block[word] & MaskWord(hash, word)) == 0) {
        return false;
      }
    }
    return true;
  }

  // Warms the cache line `MayContain(hash)` will read. A probe tests one row after another with no
  // locality at all, so the read is a cache miss whenever the filter outgrows the cache -- and the
  // caller knows every hash of its batch before it tests the first, so it can ask for the line of a
  // later row now. ADR 0019 measured the same hint on a hash bucket at 44.16 ns a row to 20.14.
  void Prefetch(std::uint64_t hash) const { __builtin_prefetch(BlockOf(hash)); }

  // Publishes the build's key *values*, which answer a coarser question than the bits do: not "can
  // this row match" but "can this part of the probe's scan hold anything that matches", asked
  // before a part is read at all (D2). `keys` must hold no NULL -- a NULL key matches nothing, so
  // the join drops such a row anyway, and a build whose NULL-equal key holds one, where it does
  // match, publishes no values (JoinTableBuilder::MakeKeyFilter) -- and need not be sorted; empty
  // with a `min` and `max` says there were more than kMaxPublishedKeys of them and leaves the
  // interval as the whole of what is published.
  //
  // The values are charged to the same reservation as the bits, to exactly what `keys` needs. The
  // charge is absolute, so a ReserveKeys of the same count beforehand costs nothing again here, and
  // without one this charges instead; either way a charge that cannot be afforded publishes the
  // interval alone -- a filter that skips fewer parts is slower, never wrong.
  //
  // Called once, on the thread that filled the bits, before any probe reads the filter.
  void PublishKeys(std::vector<Int128> keys, const Int128& min, const Int128& max);

  // Charges `count` key values, so that a caller collects them into memory the budget has already
  // approved instead of having them charged once they are already held. False when they cannot be
  // afforded, and then the caller should collect none: the interval alone is published.
  [[nodiscard]] bool ReserveKeys(int64_t count);

  // Whether a part whose key column runs from `min` to `max` may hold a published key. False means
  // it certainly holds none, so the part matches nothing and need not be read: no open, no decode,
  // no filtering (D2). True whenever nothing was published, which skips nothing.
  //
  // The published values answer this strictly more often than their interval does -- that is the
  // whole point of publishing them, since a build whose keys are scattered has an interval covering
  // every part -- so the interval is only consulted when the values are not there.
  [[nodiscard]] bool MayHoldAKeyIn(const Int128& min, const Int128& max) const;

  // Every integer in the closed interval is a published key. NULL-equal builds holding NULL
  // do not publish a range.
  [[nodiscard]] std::optional<std::pair<int64_t, int64_t>> dense_range() const {
    return dense_range_;
  }

  // Whether any part can be ruled out at all: whether PublishKeys was called with anything.
  [[nodiscard]] bool prunes_parts() const { return key_range_.has_value(); }
  [[nodiscard]] bool range_only() const {
    return prunes_parts() && words_.empty() && !has_exact_bitmap();
  }
  [[nodiscard]] bool has_exact_keys() const { return !key_values_.empty(); }
  // Called before publishing a completed direct join build to its probes.
  void TryBuildExactBitmap();

  // A bounded integer span with every key represented in the bitmap.
  [[nodiscard]] bool has_exact_bitmap() const { return !exact_bits_.empty(); }
  [[nodiscard]] bool ContainsExact(int64_t key) const {
    const auto index = static_cast<std::uint64_t>(key) - exact_base_;
    return index / 64 < exact_bits_.size() &&
           (exact_bits_[index / 64] & (std::uint64_t{1} << (index % 64))) != 0;
  }
  [[nodiscard]] std::span<const Int128> published_keys() const { return key_values_; }

  // The key count used for Bloom sizing, or the distinct values in a standalone bitmap.
  [[nodiscard]] int64_t keys() const { return keys_; }
  [[nodiscard]] int64_t bytes() const { return memory_.bytes(); }

 private:
  friend class JoinTable;
  friend class JoinTableBuilder;
  KeyFilter();
  static int64_t BloomBytes(int64_t num_keys, const MemoryBudget* budget);
  // An ordinary hashed build can replace its Bloom bits with exact bits over the
  // merged integer bounds. The builder inserts every kept key before publication.
  static std::shared_ptr<KeyFilter> TryMakeJoinBitmap(int64_t rows, int64_t low, int64_t high,
                                                      MemoryBudget* budget);
  void AddExact(int64_t key) {
    const auto index = static_cast<std::uint64_t>(key) - exact_base_;
    exact_bits_[index / 64] |= std::uint64_t{1} << (index % 64);
  }
  // A standalone exact bitmap has no hash or part filter. Its caller handles std::bad_alloc.
  static std::shared_ptr<KeyFilter> AllocateBitmap(int64_t low, int64_t span, MemoryBudget* budget);
  static std::shared_ptr<const KeyFilter> TryMakeOffsetBitmap(
      int64_t low, std::span<const std::uint32_t> offsets, MemoryBudget* budget);

  // One block a cache line, eight 32-bit words of it.
  static constexpr std::size_t kWordsPerBlock = 8;

  // The salts of Parquet's split-block Bloom filter, one a word: multiplying the hash by each and
  // taking the top five bits of the product picks one bit of that word, so a key sets eight bits
  // spread over its block and no two words are picked the same way.
  static constexpr std::array<std::uint32_t, kWordsPerBlock> kSalt = {
      0x47b6137bU, 0x44974d91U, 0x8824ad5bU, 0xa2b7289dU,
      0x705495c7U, 0x2df1424bU, 0x9efc4947U, 0x5c6bfb31U};

  // The one bit `hash` sets in word `word` of its block.
  static std::uint32_t MaskWord(std::uint64_t hash, std::size_t word) {
    return std::uint32_t{1} << ((static_cast<std::uint32_t>(hash) * kSalt[word]) >> 27U);
  }
  // Where the hash's block starts in `words_`. The high bits choose it, because the low ones
  // already chose the bits within it; a mask rather than a modulo, so the count need not be a
  // prime.
  [[nodiscard]] std::size_t BlockAt(std::uint64_t hash) const {
    // No cast: the masked hash is a uint64_t, which *is* size_t on linux-64, so GCC reads a cast
    // here as useless and -Werror stops the build. Both are 64-bit unsigned on every platform this
    // builds for, so the implicit conversion changes no value and warns nowhere.
    return ((hash >> 32U) & block_mask_) * kWordsPerBlock;
  }
  [[nodiscard]] const std::uint32_t* BlockOf(std::uint64_t hash) const {
    return blocks_ + BlockAt(hash);
  }

  std::vector<std::uint32_t> words_;  // kWordsPerBlock per block, a power of two of blocks
  // Points to words_ or a shared pass-through block for filters without Bloom bits.
  const std::uint32_t* blocks_ = nullptr;
  std::uint64_t block_mask_ = 0;  // blocks - 1
  int64_t keys_ = 0;
  MemoryReservation memory_;
  // The bits' own bytes, so that a charge for the values is absolute and therefore idempotent:
  // reserving them and then publishing them must not charge twice.
  int64_t bits_bytes_ = 0;

  // The interval over the published keys. One optional and not two, so that holding it is one
  // question with one answer: empty says PublishKeys was never called, which is a filter that rules
  // out no part.
  struct KeyRange {
    Int128 min;
    Int128 max;
  };
  std::optional<KeyRange> key_range_;
  // The published key values, sorted; empty when there were too many to publish or no room for
  // them, and then the interval is all a part is tested against.
  std::vector<Int128> key_values_;
  std::vector<std::uint64_t> exact_bits_;
  std::uint64_t exact_base_ = 0;
  std::optional<std::pair<int64_t, int64_t>> dense_range_;
};

}  // namespace antb1::exec
