#pragma once

#include <cstddef>
#include <optional>
#include <string_view>
#include <vector>

#include "editor.h"
#include "terminal.h"

namespace antb1::cli::tui {

class Results;
enum class Pane { kSql, kOutput, kSchema };

// A palette command dispatches the same event as its shortcut, optionally in
// a specific pane. Help also lists the keys used inside dialogs.
struct Command {
  std::string_view name;
  std::string_view shortcut;
  Event event;
  std::optional<Pane> target;
};

class CommandMenu {
 public:
  enum class Mode { kPalette, kHelp };
  enum class Debug { kNone, kSettings, kSteps };

  CommandMenu(Mode mode, const Results& output, bool has_tables, Debug debug);
  bool help() const { return mode_ == Mode::kHelp; }
  const Command* selected() const;
  void Click(int row);
  void Scroll(Key direction);
  void Handle(const Event& event);
  std::optional<Position> Draw(Frame& frame, Size size);

 private:
  void Filter();

  Mode mode_;
  std::vector<Command> commands_;
  Editor filter_{""};
  std::vector<std::size_t> visible_;
  std::size_t selected_ = 0;
  std::size_t top_ = 0;
  std::size_t page_ = 1;
};
}  // namespace antb1::cli::tui
