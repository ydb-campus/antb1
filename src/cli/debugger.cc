#include "debugger.h"

#include <algorithm>
#include <array>
#include <format>
#include <string_view>
#include <utility>

#include "antb1/common/narrow.h"

namespace antb1::cli::tui {
namespace {
struct RestartChoice {
  Restart mode;
  std::string_view label;
  std::string_view hint;
};
constexpr std::array kRestarts{
    RestartChoice{
        .mode = Restart::kBeginning, .label = "Beginning", .hint = "Stop at the bound plan"},
    RestartChoice{.mode = Restart::kSelected,
                  .label = "Selected pass",
                  .hint = "Find this pass in the new plan"},
    RestartChoice{.mode = Restart::kDivergence,
                  .label = "First divergence",
                  .hint = "Compare all saved passes"}};
constexpr int kFirstChoice = 2;

bool Typed(const Event& event, std::string_view keys) {
  return event.key == Key::kText && event.text.size() == 1 && keys.contains(event.text[0]);
}

bool Forward(const Event& event) {
  return Typed(event, "]") || (event.key == Key::kControl && event.text == "y");
}

struct Lines {
  std::string text;
  std::vector<TextSpan> spans;
  void Add(std::string_view content, Style style) {
    if (!content.empty()) {
      spans.push_back({.begin = text.size(), .end = text.size() + content.size(), .style = style});
      text += content;
    }
  }
  void Apply(TextView& view) { view.SetText(std::move(text), std::move(spans)); }
};

std::string Pass(const plan::TraceEvent& event) {
  return std::format("{}{} {}", event.phase == "physical" ? 'P' : 'L', event.step, event.rule);
}
}  // namespace

bool Debugger::Visible(std::size_t index) const {
  const auto& record = history_.steps[index];
  const auto& event = record.event;
  // Physical choices such as an admitted guard can change the eventual
  // operator tree while preserving the logical tree displayed at this step.
  const bool physical =
      event.phase == "physical" && event.step >= 2 && event.outcome == plan::TraceOutcome::kApplied;
  return all_ || restart_stop_ == index || record.changed || physical ||
         event.outcome == plan::TraceOutcome::kFailed ||
         (!failure_.empty() && index + 1 == history_.steps.size());
}

std::size_t Debugger::Next() const {
  auto i = selected_ + 1;
  while (i < history_.steps.size() && !Visible(i)) {
    ++i;
  }
  return i;
}

arrow::Status Debugger::Run(engine::Session& session, std::string_view sql,
                            const std::function<bool()>& turn) {
  RestartTarget target(restart_.value_or(Restart::kBeginning), std::move(history_.steps),
                       selected_);
  restart_.reset();
  restart_stop_.reset();
  history_ = DebugHistory{};
  selected_ = 0;
  stale_ = complete_ = finish_ = false;
  live_ = true;
  message_.clear();
  failure_.clear();
  history_.pause = [&] {
    const auto index = history_.steps.size() - 1;
    if (target.seeking()) {
      message_ = target.Visit(history_.steps.back());
      if (message_.empty()) {
        return true;
      }
      // A changed setting can turn the requested stop into an unchanged pass.
      // Keep that stop reachable when browsing the new history in changes-only mode.
      restart_stop_ = index;
    } else if (finish_ || !Visible(index)) {
      return true;
    }
    Show(index);
    resume_ = false;
    while (!resume_) {
      if (!turn() || restart_requested() || save_requested()) {
        return false;
      }
    }
    return true;
  };

  auto status = session.DebugPlan(sql, history_);
  history_.pause = {};
  live_ = false;
  if (status.IsCancelled()) {
    return arrow::Status::OK();
  }
  complete_ = true;
  if (empty()) {
    return status;
  }
  if (!status.ok()) {
    failure_ = status.ToString();
  }
  if (target.seeking()) {
    restart_stop_ = history_.steps.size() - 1;
    message_ = "Planning ended before the requested step";
    Show(*restart_stop_);
  } else if (finish_ || !status.ok()) {
    ShowLast();
  }
  return arrow::Status::OK();
}

void Debugger::ShowLast() {
  auto index = history_.steps.size() - 1;
  while (index > 0 && !Visible(index)) {
    --index;
  }
  Show(index);
}

void Debugger::OpenKnobs(const engine::SessionOptions& options) {
  knobs_.emplace(options.knobs, options.knobs_strict, history_.targets);
}

bool Debugger::Save(engine::Session& session) {
  if (!knobs_ || !knobs_->Save(session)) {
    return false;
  }
  knobs_.reset();
  message_ = "Settings saved";
  return true;
}

void Debugger::Move(bool forward) {
  message_.clear();
  if (!forward) {
    for (auto i = selected_; i > 0; --i) {
      if (Visible(i - 1)) {
        Show(i - 1);
        break;
      }
    }
    return;
  }
  const auto index = Next();
  if (index < history_.steps.size()) {
    Show(index);
  } else if (live_ && !stale_) {
    resume_ = true;
  } else if (!complete_) {
    message_ = "R Restart to continue";
  }
}

bool Debugger::advancing(const Event& event) const {
  return live_ && !stale_ &&
         (event.key == Key::kEnd || (Forward(event) && Next() >= history_.steps.size()));
}

bool Debugger::HandleRestart(const Event& event) {
  if (!menu_) {
    return false;
  }
  if (event.key == Key::kEscape) {
    menu_.reset();
  } else if (event.key == Key::kEnter) {
    restart_ = kRestarts[*menu_].mode;
    menu_.reset();
  } else if (event.key == Key::kDown || event.action == MouseAction::kWheelDown) {
    *menu_ = std::min(*menu_ + 1, kRestarts.size() - 1);
  } else if (event.key == Key::kUp || event.action == MouseAction::kWheelUp) {
    if (*menu_ > 0) {
      --*menu_;
    }
  } else if (event.key == Key::kMouse && event.action == MouseAction::kPress &&
             event.position.row >= kFirstChoice &&
             event.position.row < kFirstChoice + Narrow<int>(kRestarts.size())) {
    menu_ = Narrow<std::size_t>(event.position.row - kFirstChoice);
  }
  return true;
}

bool Debugger::Handle(const Event& event) {
  if (knobs_) {
    if (!knobs_->Handle(event)) {
      knobs_.reset();
    }
    return true;
  }
  if (HandleRestart(event)) {
    return true;
  }
  if (view().searching()) {
    view().Handle(event);
    return true;
  }
  if (empty()) {
    return true;
  }
  if (Typed(event, "rR")) {
    menu_ = 1;  // Selected pass.
  } else if (Forward(event)) {
    Move(true);
  } else if (Typed(event, "[") || (event.key == Key::kControl && event.text == "z")) {
    Move(false);
  } else if (event.key == Key::kHome) {
    message_.clear();
    Show(0);
  } else if (event.key == Key::kEnd) {
    message_.clear();
    if (live_ && !stale_) {
      resume_ = finish_ = true;
    } else {
      ShowLast();
    }
  } else if (Typed(event, "aA")) {
    all_ = !all_;
    if (!Visible(selected_)) {
      Move(false);
    }
  } else if (Typed(event, "eE")) {
    evidence_focus_ = !evidence_focus_;
  } else if (event.key == Key::kMouse) {
    const auto at = event.position;
    if (at.row >= origin_.row && at.row < origin_.row + area_.rows && at.column >= origin_.column &&
        at.column < origin_.column + area_.columns) {
      const bool evidence = divider_ > 0 ? at.column > divider_ : evidence_focus_;
      if (event.action == MouseAction::kPress) {
        evidence_focus_ = evidence;
      } else if (event.action == MouseAction::kWheelUp || event.action == MouseAction::kWheelDown) {
        auto& hovered = evidence ? evidence_ : plan_;
        const auto key = event.action == MouseAction::kWheelUp ? Key::kUp : Key::kDown;
        for (int i = 0; i < kWheelLines; ++i) {
          hovered.Handle({.key = key});
        }
      }
    }
  } else {
    view().Handle(event);
  }
  return true;
}

std::optional<Position> Debugger::DrawEditor(Frame& frame, Size size) {
  if (knobs_) {
    knobs_->Draw(frame, size);
  } else if (menu_) {
    frame.Put({.row = 0, .column = 1}, "Restart planning", Style::kAccent);
    for (std::size_t i = 0; i < kRestarts.size(); ++i) {
      frame.Put({.row = kFirstChoice + Narrow<int>(i), .column = 2}, kRestarts[i].label,
                i == *menu_ ? Style::kFocus : Style::kPlain);
    }
    frame.Put({.row = 6, .column = 1}, kRestarts[*menu_].hint, Style::kAccent);
    frame.Put({.row = 7, .column = 1}, "Restart replaces saved steps", Style::kMuted);
    frame.Footer({{"Enter Restart", Key::kEnter}, {"Esc Cancel", Key::kEscape}});
  } else {
    return view().DrawSearch(frame, size);
  }
  return {};
}

void Debugger::Show(std::size_t index) {
  selected_ = index;
  const auto& record = history_.steps[index];
  const auto& event = record.event;
  Lines plan;
  Lines evidence;
  if (!failure_.empty() && index + 1 == history_.steps.size()) {
    evidence.Add(failure_ + "\n", Style::kRemoved);
  }
  evidence.Add(std::format("{}  {}\n", plan::ToString(event.outcome), event.reason),
               Style::kAccent);
  evidence.Add(std::format("Attempt {}  Trial {}\n", event.attempt_id, event.trial_id),
               Style::kMuted);
  if (event.duration_ns) {
    evidence.Add(std::format("Planning {}\n", CompactDuration(*event.duration_ns)), Style::kStats);
  }
  if (!record.tree) {
    plan.Add("Plan detail truncated", Style::kRemoved);
  } else {
    const auto* previous = index > 0 ? history_.steps[index - 1].tree.get() : nullptr;
    TreeChanges diff;
    if (previous != nullptr) {
      diff = CompareTrees(*previous, *record.tree);
    }
    for (std::size_t i = 0; i < record.tree->size(); ++i) {
      const auto& node = (*record.tree)[i];
      const auto mark = previous != nullptr ? diff.marks[i] : Change::kSame;
      switch (mark) {
        case Change::kNew:
          plan.Add("+ ", Style::kAdded);
          break;
        case Change::kChanged:
          plan.Add("~ ", Style::kChanged);
          break;
        case Change::kMoved:
          plan.Add("↕ ", Style::kMoved);
          break;
        case Change::kSame:
          plan.text += "  ";
          break;
      }
      plan.Add(node.branch, Style::kMuted);
      plan.Add(node.name, mark == Change::kNew ? Style::kAdded : Style::kOperator);
      plan.text += ' ';
      plan.Add(node.attributes, mark == Change::kChanged ? Style::kChanged : Style::kPlain);
      plan.text += '\n';
    }
    for (const auto& removed : diff.removed) {
      evidence.Add("- " + removed + "\n", Style::kRemoved);
    }
  }
  evidence.text += record.evidence;
  if (record.truncated) {
    evidence.Add("Evidence truncated\n", Style::kRemoved);
  }
  plan.Apply(plan_);
  evidence.Apply(evidence_);
}

std::string Debugger::Title(int width) const {
  if (history_.steps.empty()) {
    return "Debug";
  }
  const auto& step = history_.steps[selected_];
  std::string title = stale_ ? "Debug* R Restart" : "Debug";
  if (step.rejected) {
    title += "  rejected";
  }
  title += "  " + Pass(step.event);
  if (history_.truncated) {
    title += "  truncated";
  }
  const auto* state = complete_ ? "done" : "saved";
  title += std::format("  {}/{}  {}  {}", selected_ + 1, history_.steps.size(),
                       all_ ? "all" : "changes", live_ ? "live" : state);
  return Fit(title, width).text;
}

void Debugger::Draw(Frame& frame, Position origin, Size area, bool focused) {
  if (area.rows <= 0 || area.columns <= 0) {
    return;
  }
  const auto& record = history_.steps[selected_];
  const auto& event = record.event;
  if (area.rows > 1) {
    const std::string detail =
        std::format("{}  {}  {}  attempt {}  trial {}", plan::ToString(event.outcome), event.reason,
                    event.duration_ns ? CompactDuration(*event.duration_ns) : "—", event.attempt_id,
                    event.trial_id);
    if (message_.empty() && !failure_.empty() && selected_ + 1 == history_.steps.size()) {
      frame.Put(origin, Fit(failure_, area.columns).text, Style::kRemoved);
    } else {
      const auto& label = !message_.empty() ? message_ : detail;
      frame.Put(origin, Fit(label, area.columns).text,
                message_.empty() ? Style::kStats : Style::kAccent);
    }
    ++origin.row;
    --area.rows;
  }
  origin_ = origin;
  area_ = area;
  divider_ = 0;
  if (area.columns < 78) {
    view().Draw(frame, origin, area);
    return;
  }
  const int width =
      evidence_focus_ ? area.columns / 2 : area.columns - std::max(32, area.columns / 3);
  divider_ = origin.column + width;
  plan_.Draw(frame, origin, {.rows = area.rows, .columns = width});
  for (int i = 0; i < area.rows; ++i) {
    frame.Put({.row = origin.row + i, .column = divider_}, "│",
              focused && evidence_focus_ ? Style::kAccent : Style::kMuted);
  }
  evidence_.Draw(frame, {.row = origin.row, .column = divider_ + 1},
                 {.rows = area.rows, .columns = area.columns - width - 1});
}

}  // namespace antb1::cli::tui
