#pragma once

#include <algorithm>
#include <bit>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <span>

namespace antb1::io {
namespace snappy_detail {

// In plain INT64 pages the changing low bytes are often a short literal followed
// by a copy of the rest of the word. Decode both tags from one unaligned load.
// The caller guarantees eight bytes of input and output. Return zero to retry
// the same tag in the general decoder (including overlapping or invalid copies).
inline std::size_t DecodeWord(const std::uint8_t* src, std::uint8_t* dst, std::size_t written) {
  // Eight-byte copy tags. COPY_1 stores length - 4 in three bits and the
  // high three bits of the offset above it. COPY_2 stores length - 1 in six bits.
  constexpr unsigned kCopy1 = ((8U - 4U) << 2U) | 1U;
  constexpr unsigned kCopy2 = ((8U - 1U) << 2U) | 2U;
  std::uint64_t block;
  std::memcpy(&block, src, sizeof(block));
  const auto tag = static_cast<unsigned>(block & 0xffU);
  if ((tag & 0xf3U) != 0) {  // Anything except a one- to four-byte literal.
    if ((tag & 31U) != kCopy1 && tag != kCopy2) {
      return 0;
    }
    const bool wide = tag == kCopy2;
    const unsigned high = wide ? src[2] : (tag >> 5U);
    const unsigned offset = (high << 8U) + src[1];
    if (offset < 8 || offset > written) {
      return 0;
    }
    std::memcpy(dst, dst - offset, 8);
    return 2U + static_cast<unsigned>(wide);
  }
  const unsigned length = (tag >> 2U) + 1U;
  const auto next = static_cast<unsigned>(block >> (8U * (1U + length)));
  // The copy must complete exactly one word. Select its offset without a
  // branch on the frequently alternating one- and two-byte representations.
  const bool wide = (next & 2U) != 0;
  const unsigned expected = (wide ? kCopy2 : kCopy1) - (length << 2U);
  const unsigned high = wide ? ((next >> 16U) & 255U) : ((next >> 5U) & 7U);
  const unsigned offset = (high << 8U) + ((next >> 8U) & 255U);
  if ((next & (wide ? 255U : 31U)) != expected || offset < 8 || offset > written) {
    return 0;
  }
  // Read only a complete, already decoded word. The copy starts after the
  // literal, so its bytes occupy the same positions in both words.
  std::uint64_t prior;
  std::memcpy(&prior, dst - offset, sizeof(prior));
  const auto mask = (std::uint64_t{1} << (8U * length)) - 1;
  const auto value = (prior & ~mask) | ((block >> 8U) & mask);
  std::memcpy(dst, &value, sizeof(value));
  return 3U + length + static_cast<unsigned>(wide);
}

inline std::size_t ReadLittleEndian(const std::uint8_t* src, unsigned bytes) {
  std::size_t value = 0;
  for (unsigned i = 0; i < bytes; ++i) {
    value |= static_cast<std::size_t>(src[i]) << (8U * i);
  }
  return value;
}

}  // namespace snappy_detail

// Validate the raw block's varint32 against the page header before reserving
// any output space. On success the remaining input starts at the first tag.
[[nodiscard]] inline bool ConsumeSnappyHeader(std::span<const std::uint8_t>& input,
                                              std::size_t expected_size) {
  std::size_t in = 0;
  std::uint32_t size = 0;
  for (unsigned shift = 0;; shift += 7) {
    if (in == input.size()) {
      return false;
    }
    const unsigned byte = input[in++];
    if (shift == 28 && byte > 15) {
      return false;
    }
    size |= (byte & 127U) << shift;
    if (byte < 128) {
      break;
    }
  }
  if (size != expected_size) {
    return false;
  }
  input = input.subspan(in);
  return true;
}

// Decode the remaining tags into a disjoint buffer. Both sizes are exact.
// No padding on either side is required.
[[nodiscard]] inline bool DecodeSnappyBody(std::span<const std::uint8_t> input,
                                           std::span<std::uint8_t> output) {
  std::size_t in = 0;
  std::size_t out = 0;
  while (in < input.size()) {
    if constexpr (std::endian::native == std::endian::little) {
      if (input.size() - in >= 8 && output.size() - out >= 8) {
        const auto consumed =
            snappy_detail::DecodeWord(input.data() + in, output.data() + out, out);
        if (consumed != 0) {
          in += consumed;
          out += 8;
          continue;
        }
      }
    }

    const unsigned tag = input[in++];
    const unsigned kind = tag & 3U;
    const unsigned code = tag >> 2U;
    std::size_t length = code + 1U;
    if (kind == 0) {
      if (code >= 60) {
        const unsigned bytes = code - 59;
        if (bytes > input.size() - in) {
          return false;
        }
        const auto encoded = snappy_detail::ReadLittleEndian(input.data() + in, bytes);
        if (encoded >= output.size() - out) {
          return false;
        }
        length = encoded + 1;
        in += bytes;
      }
      if (length > input.size() - in || length > output.size() - out) {
        return false;
      }
      std::memcpy(output.data() + out, input.data() + in, length);
      in += length;
      out += length;
      continue;
    }

    const unsigned bytes = 1U << (kind - 1U);
    if (bytes > input.size() - in) {
      return false;
    }
    auto offset = snappy_detail::ReadLittleEndian(input.data() + in, bytes);
    in += bytes;
    if (kind == 1) {
      offset += (tag & 0xe0U) << 3U;
      length = (code & 7U) + 4U;
    }
    if (offset == 0 || offset > out || length > output.size() - out) {
      return false;
    }
    if (offset == 1) {
      // Uniform bytes, especially runs of zeroes, need only one fill.
      std::memset(output.data() + out, output[out - 1], length);
      out += length;
      continue;
    }
    if (offset == 8 && length % 8 == 0) {
      // Repeated values are a single copy of up to eight words.
      std::uint64_t word;
      std::memcpy(&word, output.data() + out - 8, 8);
      for (std::size_t i = 0; i < length; i += 8) {
        std::memcpy(output.data() + out + i, &word, 8);
      }
      out += length;
      continue;
    }
    // A copy may repeat its own prefix. Each step doubles the available prefix
    // while keeping the source and destination of each memcpy disjoint.
    while (length != 0) {
      const auto count = std::min(length, offset);
      std::memcpy(output.data() + out, output.data() + out - offset, count);
      out += count;
      length -= count;
      offset += count;
    }
  }
  return out == output.size();
}

}  // namespace antb1::io
