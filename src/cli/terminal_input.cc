#include <algorithm>
#include <array>
#include <string_view>
#include <utility>

#include "antb1/common/utf8.h"

#include "terminal.h"

namespace antb1::cli::tui {
namespace {
constexpr std::string_view kPasteStart = "\033[200~";
constexpr std::string_view kPasteEnd = "\033[201~";

constexpr auto kKeys = std::to_array<std::pair<std::string_view, Key>>({
    {"A", Key::kUp},      {"B", Key::kDown}, {"C", Key::kRight},   {"D", Key::kLeft},
    {"H", Key::kHome},    {"F", Key::kEnd},  {"Z", Key::kBackTab}, {"1~", Key::kHome},
    {"3~", Key::kDelete}, {"4~", Key::kEnd}, {"5~", Key::kPageUp}, {"6~", Key::kPageDown},
    {"P", Key::kF1},      {"Q", Key::kF2},   {"R", Key::kF3},      {"S", Key::kF4},
    {"11~", Key::kF1},    {"12~", Key::kF2}, {"13~", Key::kF3},    {"14~", Key::kF4},
    {"15~", Key::kF5},    {"17~", Key::kF6}, {"18~", Key::kF7},    {"19~", Key::kF8},
    {"20~", Key::kF9},
});

Event Special(std::string_view code) {
  const bool shift = code.starts_with("1;2") || code.starts_with("1;6");
  const bool control = code.starts_with("1;5") || code.starts_with("1;6");
  if ((shift || control) && code.size() == 4) {
    code.remove_prefix(3);
  }
  for (const auto& [bytes, key] : kKeys) {
    if (code == bytes) {
      return {.key = key, .shift = shift, .control = control};
    }
  }
  return {.key = Key::kUnknown};
}

Event Single(char byte) {
  switch (byte) {
    case '\r':
    case '\n':
      return {.key = Key::kEnter};
    case '\t':
      return {.key = Key::kTab};
    case '\b':
    case '\x7f':
      return {.key = Key::kBackspace};
    default:
      if (byte >= 1 && byte <= 26) {
        return {.key = Key::kControl, .text = {static_cast<char>('a' + byte - 1)}, .control = true};
      }
      return {.key = byte < ' ' ? Key::kUnknown : Key::kText, .text = {byte}};
  }
}
}  // namespace

void Decoder::Feed(std::string_view bytes) {
  bytes_.erase(0, offset_);
  offset_ = 0;
  bytes_.append(bytes);
}

bool Decoder::waiting_for_escape() const {
  return !pasting_ && offset_ < bytes_.size() && bytes_[offset_] == '\033';
}

std::optional<Event> Decoder::Next(bool expire_escape) {
  auto data = std::string_view(bytes_).substr(offset_);
  if (!pasting_ && data.starts_with(kPasteStart)) {
    offset_ += kPasteStart.size();
    data.remove_prefix(kPasteStart.size());
    pasting_ = true;
  }
  if (pasting_) {
    const auto end = data.find(kPasteEnd);
    if (end == std::string_view::npos) {
      // Keep just enough for a split delimiter. Each byte is scanned a bounded number of times.
      const auto count = data.size() - std::min(data.size(), kPasteEnd.size() - 1);
      paste_.append(data.substr(0, count));
      offset_ += count;
      return {};
    }
    paste_.append(data.substr(0, end));
    offset_ += end + kPasteEnd.size();
    pasting_ = false;
    Event event{.key = Key::kPaste};
    event.text.swap(paste_);
    return event;
  }
  if (data.empty()) {
    return {};
  }
  if (data.front() == '\033') {
    if (data.starts_with("\033[") || data.starts_with("\033O")) {
      std::size_t i = 2;
      while (i < data.size() && i < 32 && data[i] >= ' ' && data[i] <= '?') {
        ++i;
      }
      if (i == data.size() && !expire_escape && i < 32) {
        return {};
      }
      if (i < data.size() && data[i] >= '@' && data[i] <= '~') {
        offset_ += i + 1;
        return Special(data.substr(2, i - 1));
      }
      offset_ += i;
      return Event{.key = Key::kUnknown};
    }
    if (data.size() == 1 && !expire_escape) {
      return {};
    }
    ++offset_;
    return Event{.key = Key::kEscape};
  }
  const auto lead = static_cast<unsigned char>(data.front());
  if (lead < 128) {
    ++offset_;
    return Single(data.front());
  }
  const auto length = Utf8SequenceLength(data, 0);
  if (length == 0) {
    const std::size_t needed = 2U + (lead >= 0xE0 ? 1U : 0U) + (lead >= 0xF0 ? 1U : 0U);
    if (lead >= 0xC2 && lead <= 0xF4 && data.size() < needed &&
        std::ranges::all_of(data.substr(1), [](char c) {
          return (static_cast<unsigned char>(c) & 0xC0U) == 0x80U;
        })) {
      return {};
    }
    ++offset_;
    return Event{.key = Key::kUnknown};
  }
  offset_ += length;
  return Event{.key = Key::kText, .text = std::string(data.substr(0, length))};
}

}  // namespace antb1::cli::tui
