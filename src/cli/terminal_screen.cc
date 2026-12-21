#include <algorithm>
#include <clocale>
#include <cwchar>
#include <format>

#include "antb1/common/utf8.h"

#include "terminal.h"
#ifdef __APPLE__
#include <xlocale.h>
#endif

namespace antb1::cli::tui {
namespace {

// The CLI otherwise uses the C locale. Never change the process locale under engine workers.
struct CharacterLocale {
#ifdef __APPLE__
  locale_t value = newlocale(LC_CTYPE_MASK, "en_US.UTF-8", nullptr);
#else
  locale_t value = newlocale(LC_CTYPE_MASK, "C.UTF-8", nullptr);
#endif
  ~CharacterLocale() {
    if (value != nullptr) {
      freelocale(value);
    }
  }
};

int Width(std::string_view character) {
  static const CharacterLocale locale;
  if (locale.value == nullptr) {
    return -1;
  }
  auto* const previous = uselocale(locale.value);
  if (previous == nullptr) {
    return -1;
  }
  // Utf8SequenceLength already validated this scalar and its length (2..4).
  unsigned scalar = static_cast<unsigned char>(character.front()) & (0x7FU >> character.size());
  for (char byte : character.substr(1)) {
    scalar = (scalar << 6U) | (static_cast<unsigned char>(byte) & 0x3FU);
  }
  const int width = wcwidth(static_cast<wchar_t>(scalar));
  uselocale(previous);
  return width;
}

std::string Move(Position at) { return std::format("\033[{};{}H", at.row + 1, at.column + 1); }
}  // namespace

std::size_t CursorBoundary(std::string_view text, std::size_t cut) {
  for (std::size_t back = 1; back < 4 && back <= cut; ++back) {
    if (Utf8SequenceLength(text, cut - back) > back) {
      return cut - back;
    }
  }
  return cut;
}

Label Clip(std::string_view text, int columns, bool escape_detached) {
  Label label;
  const auto size = text.size();
  while (!text.empty() && label.columns <= columns) {
    const auto byte = static_cast<unsigned char>(text.front());
    std::size_t length = 1;
    int width = -1;
    if (byte >= 32 && byte < 127) {
      width = 1;
    } else if (byte >= 128) {
      length = Utf8SequenceLength(text, 0);
      if (length != 0) {
        width = Width(text.substr(0, length));
      }
    }
    const int remaining = columns - label.columns;
    if (width < 0 || (escape_detached && width == 0 && label.columns == 0)) {
      if (remaining < 4) {
        break;
      }
      label.text += std::format("\\x{:02X}", byte);
      label.columns += 4;
      text.remove_prefix(1);
    } else {
      if (width > remaining) {
        break;
      }
      // A detached combining mark could change a neighboring field.
      if (width != 0 || label.columns != 0) {
        label.text.append(text.substr(0, length));
        label.columns += width;
      }
      text.remove_prefix(length);
    }
  }
  label.bytes = size - text.size();
  return label;
}

Label Fit(std::string_view text, int width) {
  auto label = Clip(text, width);
  if (label.bytes < text.size() && width >= 3) {
    label = Clip(text, width - 3);
    label.text += "...";
    label.columns += 3;
  }
  return label;
}

ScrollOffset SkipColumns(std::string_view text, int columns) {
  const auto hidden = Clip(text, columns);
  if (hidden.columns == columns || hidden.bytes == text.size()) {
    return {.bytes = hidden.bytes, .padding = 0};
  }
  const auto length = std::max<std::size_t>(1, Utf8SequenceLength(text, hidden.bytes));
  const auto item = Clip(text.substr(hidden.bytes, length), 4);
  return {.bytes = hidden.bytes + item.bytes, .padding = item.columns - (columns - hidden.columns)};
}

Frame::Frame(Size size, bool color)
    : size_(size), color_(color), output_("\033[?25l\033[0m\033[2J") {}

bool Frame::Contains(Position at) const {
  return at.row >= 0 && at.row < size_.rows && at.column >= 0 && at.column < size_.columns;
}

void Frame::Put(Position at, std::string_view text, Style style) {
  if (!Contains(at)) {
    return;
  }
  output_ += Move(at);
  switch (style) {
    case Style::kFocus:
      output_ += "\033[7m";
      break;
    case Style::kMuted:
      output_ += "\033[2m";
      break;
    case Style::kAccent:
      output_ += color_ ? "\033[36m" : "\033[1m";
      break;
    case Style::kLiteral:
      output_ += color_ ? "\033[33m" : "\033[4m";
      break;
    case Style::kIdentifier:
      output_ += color_ ? "\033[32m" : "\033[0m";
      break;
    case Style::kPlain:
      break;
  }
  output_ += Clip(text, size_.columns - at.column).text;
  if (style != Style::kPlain) {
    output_ += "\033[0m";
  }
}

std::string Frame::Render(std::optional<Position> cursor) const {
  if (cursor && Contains(*cursor)) {
    return output_ + Move(*cursor) + "\033[?25h";
  }
  return output_;
}
}  // namespace antb1::cli::tui
