#pragma once

#include <cstddef>
#include <cstdint>
#include <initializer_list>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include <arrow/result.h>
#include <arrow/status.h>

namespace antb1::cli::tui {

struct Size {
  int rows;
  int columns;
  bool operator==(const Size&) const = default;
};

struct Position {
  int row;
  int column;
};

enum class Key {
  kText,
  kPaste,
  kEscape,
  kEnter,
  kTab,
  kBackTab,
  kBackspace,
  kDelete,
  kUp,
  kDown,
  kLeft,
  kRight,
  kHome,
  kEnd,
  kPageUp,
  kPageDown,
  kF1,
  kF2,
  kF3,
  kF4,
  kF5,
  kF6,
  kF7,
  kF8,
  kF9,
  kF10,
  kControl,
  kMouse,
  kResize,
  kEndOfInput,
  kUnknown
};

enum class MouseAction { kPress, kRelease, kDrag, kWheelUp, kWheelDown };
inline constexpr int kWheelLines = 3;

struct Event {
  Key key;
  std::string text;  // One character, a complete paste, or the letter of a control chord.
  bool shift = false;
  bool control = false;
  MouseAction action = MouseAction::kPress;
  Position position{};  // Zero-based screen coordinates for mouse events.
};

// Reads can split UTF-8, control sequences and paste delimiters at any byte.
class Decoder {
 public:
  void Feed(std::string_view bytes);
  // Expire a pending Escape after a short input gap. Never time out a paste.
  std::optional<Event> Next(bool expire_escape = false);
  bool waiting_for_escape() const;

 private:
  std::string bytes_;
  std::size_t offset_ = 0;
  bool discarding_sequence_ = false;
  bool pasting_ = false;
  std::string paste_;
};

struct Label {
  std::string text;
  int columns = 0;
  std::size_t bytes = 0;  // Consumed input bytes, before escaping.
};

// Snap a byte position inside a valid UTF-8 scalar back to its start. Malformed bytes stand alone.
std::size_t CursorBoundary(std::string_view text, std::size_t cut);

// Measure and clip in terminal columns, escaping unsafe bytes before they reach the terminal.
Label Clip(std::string_view text, int columns, bool escape_detached = false);

// As Clip, but indicate truncated labels with an ellipsis.
Label Fit(std::string_view text, int width);

// Short labels for space-constrained table rows and profile headings.
std::string CompactCount(int64_t rows);
std::string CompactBytes(int64_t bytes);
std::string CompactDuration(int64_t ns);

// A viewport can start inside a wide character or an escaped byte. Skip the whole
// item and pad the remaining cells so that all lines keep the same horizontal origin.
struct ScrollOffset {
  std::size_t bytes;
  int padding;
};
ScrollOffset SkipColumns(std::string_view text, int columns);

enum class Style {
  kPlain,
  kFocus,
  kMuted,
  kAccent,
  kLiteral,
  kIdentifier,
  kOperator,
  kStats,
  kAdded,
  kRemoved,
  kMoved,
  kChanged
};

struct Shortcut {
  constexpr Shortcut(std::string_view caption, Key code, std::string_view input = {})
      : label(caption), key(code), text(input) {}
  std::string_view label;
  Key key;
  std::string_view text;
};

struct Button {
  int left;
  int right;
  Event event;
};

// Scroll the viewport, keeping the selection when it is still visible.
void ScrollList(Key direction, std::size_t count, std::size_t page, std::size_t& top,
                std::size_t& selected);

// A frame starts blank. All positions are zero-based. Only this adapter constructs ANSI output.
class Frame {
 public:
  explicit Frame(Size size, bool color = true);
  bool color() const { return color_; }
  void Put(Position at, std::string_view text, Style style = Style::kPlain);
  void Footer(std::initializer_list<Shortcut> shortcuts);
  std::vector<Button> TakeButtons();
  std::string Render(std::optional<Position> cursor = {}) const;

 private:
  bool Contains(Position at) const;
  Size size_;
  bool color_;
  std::string output_;
  std::vector<Button> buttons_;
};

// Borrow both fds. Open once on the main thread, before starting session workers. Destroy after
// joining them. The scoped owner restores the original tty even on early return or exception.
class Terminal {
 public:
  static arrow::Result<std::unique_ptr<Terminal>> Open(int input, int output);
  ~Terminal();
  Terminal(const Terminal&) = delete;
  Terminal& operator=(const Terminal&) = delete;

  Size size() const { return size_; }
  // Opt in after opening the terminal. Close and interruption undo the request.
  arrow::Status EnableMouse();
  arrow::Result<Event> Read();
  arrow::Status Draw(const Frame& frame, std::optional<Position> cursor = {}) const;
  arrow::Status Close();

 private:
  Terminal(int input, int output);
  bool Restore() noexcept;
  struct State;
  std::unique_ptr<State> state_;
  Size size_{};
  Decoder decoder_;
};

}  // namespace antb1::cli::tui
