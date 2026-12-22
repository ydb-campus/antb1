#pragma once

#include <cstddef>
#include <functional>
#include <optional>
#include <string>
#include <string_view>

#include "antb1/engine/session.h"

#include "debug_history.h"
#include "debug_knobs.h"
#include "text_view.h"

namespace antb1::cli::tui {

class Debugger {
 public:
  // Failures before the first step use the workspace's normal SQL diagnostics.
  arrow::Status Run(engine::Session& session, std::string_view sql,
                    const std::function<bool()>& turn);
  bool Handle(const Event& event);
  void Draw(Frame& frame, Position origin, Size area, bool focused);
  std::optional<Position> DrawEditor(Frame& frame, Size size);
  std::string Title(int width) const;
  bool searching() const { return plan_.searching() || evidence_.searching(); }
  bool restarting() const { return menu_.has_value(); }
  bool restart_requested() const { return restart_.has_value(); }
  bool editing() const { return knobs_ || menu_ || searching(); }
  void MarkStale() { stale_ = true; }
  bool stale() const { return stale_; }
  bool empty() const { return history_.steps.empty(); }
  void OpenKnobs(const engine::SessionOptions& options);
  bool save_requested() const { return knobs_ && knobs_->save_requested(); }
  bool Save(engine::Session& session);
  bool advancing(const Event& event) const;

 private:
  bool Visible(std::size_t index) const;
  std::size_t Next() const;
  void Show(std::size_t index);
  void ShowLast();
  void RestartInput(const Event& event, int& choice);
  void Move(bool forward);
  TextView& view() { return evidence_focus_ ? evidence_ : plan_; }

  DebugHistory history_;
  std::size_t selected_ = 0;
  bool live_ = false;
  bool complete_ = false;
  bool stale_ = false;
  bool all_ = false;
  bool resume_ = false;
  bool finish_ = false;
  bool evidence_focus_ = false;
  std::string message_;
  std::string failure_;
  TextView plan_;
  TextView evidence_;
  Position origin_{};
  Size area_{};
  int divider_ = 0;
  std::optional<Restart> restart_;
  std::optional<std::size_t> restart_stop_;
  std::optional<int> menu_;
  std::optional<DebugKnobs> knobs_;
};
}  // namespace antb1::cli::tui
