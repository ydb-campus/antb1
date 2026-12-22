#include <algorithm>

#include "workspace.h"

namespace antb1::cli::tui {

Workspace::Layout Workspace::Panes(Size size) const {
  // Keep the editor at least as wide as on the smallest supported terminal.
  const int left = !maximized_ && Sidebar(size)
                       ? std::clamp(sidebar_width_.value_or(std::max(24, size.columns / 4)), 16,
                                    size.columns - 36)
                       : 0;
  // Keep one editable row and room for the output heading, data and summary.
  const int bottom = size.rows - (output().empty() ? 4 : 6);
  const int split =
      maximized_ ? size.rows - 1 : std::clamp(split_row_.value_or(size.rows * 2 / 3), 3, bottom);
  return {.left = left, .split = split};
}

Pane Workspace::PaneAt(Position at, Layout layout) const {
  if (maximized_) {
    return focus_;
  }
  if (at.column < layout.left) {
    return Pane::kSchema;
  }
  return at.row < layout.split ? Pane::kSql : Pane::kOutput;
}

const Event* Workspace::ButtonEvent(const Event& event, Size size) const {
  if (!mouse_ || event.action != MouseAction::kPress || size != drawn_size_ ||
      event.position.row != size.rows - 1) {
    return nullptr;
  }
  for (const auto& button : buttons_) {
    if (event.position.column >= button.left && event.position.column < button.right) {
      return &button.event;
    }
  }
  return nullptr;
}

std::string_view Workspace::BusyMessage(const Event& event, Size size) const {
  if (event.key == Key::kMouse) {
    const auto* button = ButtonEvent(event, size);
    return button == nullptr ? std::string_view{} : BusyMessage(button->key, size);
  }
  return BusyMessage(event.key, size);
}

void Workspace::Wheel(Position at, Key direction, Size size) {
  if (menu_) {
    menu_->Scroll(direction);
  } else if (history_.active()) {
    history_.Scroll(direction);
  } else if (cell_) {
    for (int i = 0; i < kWheelLines; ++i) {
      cell_->Handle(direction);
    }
  } else if (!registration_ && !output().searching() && at.row > 0 && at.row < size.rows - 1) {
    switch (PaneAt(at, Panes(size))) {
      case Pane::kSql:
        ScrollEditor(direction);
        break;
      case Pane::kSchema:
        browser_.Scroll(direction, size.rows - 3);
        break;
      case Pane::kOutput:
        output().Scroll(direction);
        break;
    }
  }
}

void Workspace::DragTo(Position at) {
  switch (drag_) {
    case Drag::kNone:
      break;
    case Drag::kEditor:
      PlaceCaret(at, true);
      break;
    case Drag::kSidebar:
      sidebar_width_ = at.column + 1;
      break;
    case Drag::kSplit:
      split_row_ = at.row;
      break;
  }
}

bool Workspace::DoubleClick(Position at) {
  constexpr double kInterval = 0.4;
  const double now = seconds_();
  if (previous_click_ && previous_click_->at.row == at.row &&
      previous_click_->at.column == at.column && now - previous_click_->time <= kInterval) {
    previous_click_.reset();
    return true;
  }
  previous_click_ = Click{.at = at, .time = now};
  return false;
}

bool Workspace::Press(Position at, bool shift, Size size) {
  if (at.row == 0) {
    for (std::size_t i = 0; i < tab_labels_.size(); ++i) {
      if (at.column >= tab_labels_[i].left && at.column < tab_labels_[i].right) {
        active_ = i;  // A tab label never dispatches its function key.
        focus_ = Pane::kOutput;
        break;
      }
    }
  } else if (at.row < size.rows - 1) {
    const auto layout = Panes(size);
    if (at.column == layout.left - 1) {
      drag_ = Drag::kSidebar;
    } else if (!maximized_ && at.column >= layout.left && at.row == layout.split) {
      focus_ = Pane::kOutput;
      drag_ = Drag::kSplit;
    } else {
      focus_ = PaneAt(at, layout);
      if (focus_ == Pane::kSql && at.row >= 2) {
        PlaceCaret(at, shift);
        drag_ = Drag::kEditor;
      } else if ((focus_ == Pane::kSchema && browser_.Click(at.row)) ||
                 (focus_ == Pane::kOutput && output().SelectCell(at))) {
        return !DoubleClick(at) || Handle({.key = Key::kEnter}, size);
      }
    }
  }
  previous_click_.reset();
  return true;
}

bool Workspace::HandleMouse(const Event& event, Size size) {
  const auto at = event.position;
  if (!mouse_ || size != drawn_size_ || at.row < 0 || at.row >= size.rows || at.column < 0 ||
      at.column >= size.columns) {
    drag_ = Drag::kNone;
    previous_click_.reset();
    return true;
  }
  if (event.action == MouseAction::kDrag) {
    previous_click_.reset();
    DragTo(at);
    return true;
  }
  drag_ = Drag::kNone;
  if (event.action == MouseAction::kRelease) {
    return true;
  }
  if (event.action == MouseAction::kWheelUp || event.action == MouseAction::kWheelDown) {
    previous_click_.reset();
    Wheel(at, event.action == MouseAction::kWheelUp ? Key::kUp : Key::kDown, size);
    return true;
  }
  if (at.row == size.rows - 1) {
    previous_click_.reset();
    const auto* button = ButtonEvent(event, size);
    return button == nullptr || Handle(*button, size);
  }
  // A dialog owns the entire screen. Select a row first, leaving execution to Enter.
  if (menu_) {
    menu_->Click(at.row);
  } else if (history_.active()) {
    history_.Click(at.row);
  } else if (!cell_ && !registration_ && !output().searching()) {
    return Press(at, event.shift, size);
  }
  return true;
}
}  // namespace antb1::cli::tui
