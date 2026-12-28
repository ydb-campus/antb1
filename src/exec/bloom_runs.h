#pragma once

#include <algorithm>
#include <cstddef>
#include <span>

namespace antb1::exec {

inline constexpr std::size_t kBloomRunsPerTile = 1024;

// For a dense selection over a NULL-free integer column. Sample each quarter
// first so unclustered batches can go straight to the ordinary Bloom loop.
template <typename T>
bool UseBloomRuns(std::span<const T> keys) {
  constexpr std::size_t kSamples = 4;
  constexpr std::size_t kPairs = 64;
  if (keys.size() < 1024) {
    return false;
  }
  std::size_t equal = 0;
  for (std::size_t sample = 0; sample < kSamples; ++sample) {
    const auto start = sample * (keys.size() / kSamples);
    for (std::size_t i = start; i < start + kPairs; ++i) {
      equal += keys[i] == keys[i + 1] ? 1U : 0U;
    }
  }
  if (equal * 2 < kSamples * kPairs) {
    return false;
  }

  // Periodic repeats can cover every sample. Verify that one tile of runs
  // covers at least twice as many rows before collecting starts or clearing bits.
  const auto rows = std::min(keys.size(), 2 * kBloomRunsPerTile);
  std::size_t runs = 1;
  for (std::size_t i = 1; i < rows; ++i) {
    runs += keys[i] != keys[i - 1] ? 1U : 0U;
  }
  return runs <= rows / 2;
}

}  // namespace antb1::exec
