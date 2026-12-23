#include "debug_knobs.h"

#include <algorithm>
#include <format>
#include <map>
#include <utility>

#include "antb1/common/check.h"
#include "antb1/common/narrow.h"
#include "antb1/engine/session.h"

namespace antb1::cli::tui {
namespace {
constexpr int kFirstRow = 2;

std::string_view Scope(KnobScope scope) {
  switch (scope) {
    case KnobScope::kGlobalOrJoin:
      return "global or join";
    case KnobScope::kGlobalOrAggregate:
      return "global or aggregate";
    case KnobScope::kGlobal:
      return "global only";
  }
  std::unreachable();
}

std::string_view Description(KnobId id) {
  switch (id) {
    case KnobId::kProbeRowFilter:
      return "Filter probe rows using join keys";
    case KnobId::kMetadataCount:
      return "Use file row counts for COUNT(*)";
    case KnobId::kSharedSubplans:
      return "Reuse repeated subplan results";
    case KnobId::kCount:
      break;
  }
  std::unreachable();
}
}  // namespace

DebugKnobs::DebugKnobs(const std::vector<std::string>& knobs, bool strict,
                       const std::vector<DebugTarget>& targets) {
  std::map<std::pair<KnobId, std::string>, std::size_t> index;
  const auto add = [&](KnobId id, const std::string& selector, std::string_view label) {
    const auto [it, inserted] = index.try_emplace({id, selector}, rows_.size());
    if (inserted) {
      const auto& knob = KnobInfo(id);
      rows_.push_back({.knob = &knob,
                       .selector = selector,
                       .label = selector.empty() ? std::string(knob.name)
                                                 : std::format("{} @ {}", knob.name, label)});
    }
    return it->second;
  };
  for (const auto& knob : KnobRegistry()) {
    add(knob.id, {}, {});
  }
  rows_.push_back({.label = "--knobs-strict", .choice = strict ? 1U : 0U});
  for (const auto& target : targets) {
    add(target.id, target.selector, target.label);
  }

  // Session options have already passed ParseKnobs. Keep even selectors that
  // are absent from this statement, including unqualified or ambiguous IDs.
  const auto settings = ParseKnobs(knobs);
  ANTB1_CHECK(settings.has_value());
  for (const auto& setting : *settings) {
    const auto i = add(setting.id, setting.selector, "saved selector");
    auto& row = rows_[i];
    const auto domain = row.knob->domain;
    row.choice = 1 + Narrow<std::size_t>(std::ranges::find(domain, setting.value) - domain.begin());
    order_.push_back(i);
  }
  for (std::size_t i = 0; i < rows_.size(); ++i) {
    rows_[i].initial = rows_[i].choice;
    if (rows_[i].knob != nullptr && rows_[i].choice == 0) {
      order_.push_back(i);
    }
  }
}

std::string_view DebugKnobs::Row::Value() const {
  if (knob == nullptr) {
    return choice == 0 ? "off" : "on";
  }
  if (choice == 0) {
    return "unset";
  }
  switch (knob->domain[choice - 1]) {
    case KnobValue::kAuto:
      return "auto";
    case KnobValue::kOff:
      return "off";
  }
  std::unreachable();
}

void DebugKnobs::Cycle(bool reverse) {
  auto& row = rows_[selected_];
  const auto last = row.knob == nullptr ? 1 : row.knob->domain.size();
  row.choice = (row.choice + (reverse ? last : 1)) % (last + 1);
  error_.clear();
}

void DebugKnobs::Mouse(const Event& event) {
  if (event.action == MouseAction::kWheelUp || event.action == MouseAction::kWheelDown) {
    ScrollList(event.action == MouseAction::kWheelUp ? Key::kUp : Key::kDown, rows_.size(), page_,
               top_, selected_);
  } else if (event.action == MouseAction::kPress && event.position.row >= kFirstRow) {
    const auto offset = Narrow<std::size_t>(event.position.row - kFirstRow);
    if (offset < page_ && top_ + offset < rows_.size()) {
      selected_ = top_ + offset;
      if (event.position.column >= value_column_) {
        Cycle(false);
      }
    }
  }
}

bool DebugKnobs::Handle(const Event& event) {
  const auto previous = selected_;
  switch (event.key) {
    case Key::kEscape:
      save_requested_ = false;
      return false;
    case Key::kEnter:
      // Inspecting settings must not end a live pause or invalidate cached output.
      save_requested_ =
          std::ranges::any_of(rows_, [](const Row& row) { return row.choice != row.initial; });
      return save_requested_;
    case Key::kUp:
    case Key::kPageUp:
      selected_ -= std::min(selected_, event.key == Key::kUp ? 1 : page_);
      break;
    case Key::kDown:
    case Key::kPageDown:
      selected_ = std::min(rows_.size() - 1, selected_ + (event.key == Key::kDown ? 1 : page_));
      break;
    case Key::kHome:
      selected_ = 0;
      break;
    case Key::kEnd:
      selected_ = rows_.size() - 1;
      break;
    case Key::kLeft:
    case Key::kRight:
      Cycle(event.key == Key::kLeft);
      break;
    case Key::kText:
      if (event.text == " ") {
        Cycle(false);
      }
      break;
    case Key::kTab:
      selector_offset_ += selector_page_;
      if (selector_offset_ >= rows_[selected_].selector.size()) {
        selector_offset_ = 0;
      }
      break;
    case Key::kMouse:
      Mouse(event);
      break;
    default:
      break;
  }
  if (selected_ != previous) {
    selector_offset_ = 0;
  }
  return true;
}

bool DebugKnobs::Save(engine::Session& session) {
  save_requested_ = false;
  std::vector<std::string> settings;
  for (const auto i : order_) {
    const auto& row = rows_[i];
    if (row.choice != 0) {
      settings.push_back(std::format("{}{}{}={}", row.knob->name, row.selector.empty() ? "" : "@",
                                     row.selector, row.Value()));
    }
  }
  const auto status =
      session.SetKnobs(std::move(settings), rows_[KnobRegistry().size()].choice != 0);
  if (!status.ok()) {
    error_ = status.message();
    return false;
  }
  return true;
}

void DebugKnobs::Draw(Frame& frame, Size size) {
  if (size.rows < 10 || size.columns < 36) {
    return;
  }
  const auto& selected = rows_[selected_];
  // Selectors are ASCII. Reserve independent rows so an arbitrarily long
  // operator label cannot hide the address. Tab pages through deep paths.
  const auto width = Narrow<std::size_t>(size.columns - 2);
  const auto length = selected.selector.size();
  const auto lines = std::min((length + width - 1) / width, Narrow<std::size_t>(size.rows - 7));
  if (selector_page_ != lines * width) {
    selector_page_ = lines * width;
    selector_offset_ = 0;
  }
  const int detail = size.rows - 4 - Narrow<int>(lines);
  page_ = std::min(rows_.size(), Narrow<std::size_t>(detail - kFirstRow));
  top_ = std::min({top_, selected_, rows_.size() - page_});
  if (selected_ >= top_ + page_) {
    top_ = selected_ + 1 - page_;
  }
  frame.Put({.row = 0, .column = 1},
            std::format("Session knobs   {} / {}", selected_ + 1, rows_.size()), Style::kAccent);
  frame.Put({.row = 1, .column = 1}, error_.empty() ? "Up/Down Move   Left/Right Change" : error_,
            error_.empty() ? Style::kMuted : Style::kLiteral);
  value_column_ = size.columns - 6;
  for (auto i = top_; i < top_ + page_; ++i) {
    const int row = kFirstRow + Narrow<int>(i - top_);
    if (i == selected_) {
      frame.Put({.row = row, .column = 0}, ">", Style::kAccent);
    }
    frame.Put({.row = row, .column = 2}, Fit(rows_[i].label, value_column_ - 3).text,
              i == selected_ ? Style::kFocus : Style::kPlain);
    frame.Put({.row = row, .column = value_column_}, rows_[i].Value(), Style::kAccent);
  }
  if (const auto* knob = selected.knob) {
    const auto* phase = knob->phase == KnobPhase::kPlanner ? "Planner" : "Execution";
    frame.Put({.row = detail, .column = 1}, std::format("{}  {}", phase, Scope(knob->scope)),
              Style::kMuted);
    frame.Put({.row = detail + 1, .column = 1}, knob->site, Style::kAccent);
    frame.Put({.row = detail + 2, .column = 1}, Description(knob->id));
  } else {
    frame.Put({.row = detail, .column = 1}, "Planner and execution  global", Style::kMuted);
    frame.Put({.row = detail + 1, .column = 1}, "--knobs-strict", Style::kAccent);
    frame.Put({.row = detail + 2, .column = 1}, "Fail if a setting was not applied");
  }
  auto rest = std::string_view(selected.selector).substr(selector_offset_);
  for (std::size_t line = 0; line < lines && !rest.empty(); ++line) {
    frame.Put({.row = detail + 3 + Narrow<int>(line), .column = 1}, rest.substr(0, width),
              Style::kIdentifier);
    rest.remove_prefix(std::min(rest.size(), width));
  }
  if (length > selector_page_) {
    frame.Footer(
        {{"Enter Save", Key::kEnter}, {"Esc Cancel", Key::kEscape}, {"Tab More", Key::kTab}});
  } else {
    frame.Footer({{"Enter Save", Key::kEnter},
                  {"Esc Cancel", Key::kEscape},
                  {"Space", Key::kText, " "},
                  {"PgUp", Key::kPageUp},
                  {"PgDn", Key::kPageDown}});
  }
}

}  // namespace antb1::cli::tui
