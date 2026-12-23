#include "../debug_knobs.h"

#include <algorithm>
#include <format>
#include <string>
#include <string_view>
#include <vector>

#include <gtest/gtest.h>

#include "antb1/common/knobs.h"
#include "antb1/engine/session.h"

namespace antb1::cli::tui {
namespace {
constexpr Size kSmall{.rows = 10, .columns = 36};
constexpr Size kWide{.rows = 18, .columns = 180};
constexpr std::string_view kJoin = "Join:v1:0123456789abcdef0123456789abcdef";
constexpr std::string_view kAnchor = "~UnionAll:v1:abcdef0123456789abcdef0123456789";

std::string Draw(DebugKnobs& dialog, Size size = kSmall) {
  Frame frame(size, false);
  dialog.Draw(frame, size);
  return frame.Render();
}

TEST(DebugKnobs, GlobalControlsCycleIndependentlyAndCommitTogetherWithStrictMode) {
  auto session = engine::Session::Make().ValueOrDie();
  DebugKnobs dialog({}, false, {});
  std::vector<std::string> expected;
  for (const auto& knob : KnobRegistry()) {
    const auto text = Draw(dialog);
    EXPECT_TRUE(text.contains(knob.name));
    EXPECT_TRUE(text.contains(knob.site));
    EXPECT_TRUE(text.contains(knob.phase == KnobPhase::kPlanner ? "Planner" : "Execution"));
    EXPECT_TRUE(dialog.Handle({.key = Key::kText, .text = " "}));
    EXPECT_TRUE(Draw(dialog).contains("auto"));
    dialog.Handle({.key = Key::kRight});
    dialog.Handle({.key = Key::kRight});
    dialog.Handle({.key = Key::kLeft});
    expected.push_back(std::format("{}=off", knob.name));
    dialog.Handle({.key = Key::kDown});
  }
  EXPECT_TRUE(Draw(dialog).contains("Fail if a setting"));
  dialog.Handle({.key = Key::kText, .text = " "});
  EXPECT_TRUE(dialog.Handle({.key = Key::kEnter}));
  EXPECT_TRUE(dialog.save_requested());
  EXPECT_TRUE(session->options().knobs.empty());
  EXPECT_FALSE(session->options().knobs_strict);
  ASSERT_TRUE(dialog.Save(*session));
  EXPECT_EQ(session->options().knobs, expected);
  EXPECT_TRUE(session->options().knobs_strict);
}

TEST(DebugKnobs, PreservesRequestOrderAndBothUnqualifiedAndAnchoredSelectors) {
  const auto selector = std::format("{}{}/1", kJoin, kAnchor);
  const std::vector<std::string> settings{std::format("probe_row_filter@{}=auto", kJoin),
                                          "shared_subplans=off",
                                          std::format("probe_row_filter@{}=off", selector)};
  auto session = engine::Session::Make({.knobs = settings}).ValueOrDie();
  const DebugTarget target{.id = KnobId::kProbeRowFilter,
                           .selector = selector,
                           .label = "Join/1 \033[2J" + std::string(300, 'x')};
  DebugKnobs dialog(settings, false, {target, target});
  dialog.Handle({.key = Key::kEnd});
  const auto saved = Draw(dialog, kWide);
  EXPECT_TRUE(saved.contains("6 / 6"));
  EXPECT_TRUE(saved.contains("saved selector"));
  EXPECT_TRUE(saved.contains(kJoin));
  dialog.Handle({.key = Key::kUp});
  const auto current = Draw(dialog, kWide);
  EXPECT_TRUE(current.contains("Join/1 \\x1B[2J"));
  EXPECT_TRUE(current.contains(selector));
  EXPECT_TRUE(current.contains("global or join"));
  dialog.Handle({.key = Key::kUp});  // Change only strict mode.
  dialog.Handle({.key = Key::kRight});
  ASSERT_TRUE(dialog.Handle({.key = Key::kEnter}));
  ASSERT_TRUE(dialog.Save(*session));
  EXPECT_EQ(session->options().knobs, settings);
  EXPECT_TRUE(session->options().knobs_strict);
  dialog.Handle({.key = Key::kDown});
  dialog.Handle({.key = Key::kRight});  // off -> unset
  dialog.Handle({.key = Key::kEnd});
  dialog.Handle({.key = Key::kLeft});  // auto -> unset
  dialog.Handle({.key = Key::kEnter});
  ASSERT_TRUE(dialog.Save(*session));
  EXPECT_EQ(session->options().knobs, std::vector<std::string>{"shared_subplans=off"});
}

TEST(DebugKnobs, LongSelectorCanBeReadAcrossPagesAndSavedAfterResizing) {
  auto selector = std::format("{}{}", kJoin, kAnchor);
  for (int i = 0; i < 20; ++i) {
    selector += "/0";
  }
  selector += "/123";
  auto session = engine::Session::Make().ValueOrDie();
  DebugKnobs dialog(
      {}, false,
      {{.id = KnobId::kProbeRowFilter, .selector = selector, .label = std::string(200, 'a')}});
  dialog.Handle({.key = Key::kEnd});
  const auto first = Draw(dialog);
  EXPECT_TRUE(first.contains(selector.substr(0, 34)));
  EXPECT_TRUE(first.contains("Tab More"));
  EXPECT_FALSE(first.contains("/123"));
  dialog.Handle({.key = Key::kTab});
  EXPECT_TRUE(Draw(dialog).contains("/123"));
  EXPECT_TRUE(Draw(dialog, kWide).contains(selector));
  dialog.Handle({.key = Key::kLeft});
  dialog.Handle({.key = Key::kEnter});
  ASSERT_TRUE(dialog.Save(*session));
  EXPECT_EQ(session->options().knobs,
            std::vector<std::string>{"probe_row_filter@" + selector + "=off"});
}

TEST(DebugKnobs, MouseControlsPageAndCycleValuesAndEscapeDiscardsTheDraft) {
  auto session = engine::Session::Make().ValueOrDie();
  DebugKnobs dialog(
      {}, false,
      {{.id = KnobId::kProbeRowFilter, .selector = std::string(kJoin), .label = "Join"}});
  Frame frame(kSmall, false);
  dialog.Draw(frame, kSmall);
  const auto buttons = frame.TakeButtons();
  ASSERT_GE(buttons.size(), 2U);
  EXPECT_EQ(buttons[0].event.key, Key::kEnter);
  EXPECT_EQ(buttons[1].event.key, Key::kEscape);
  dialog.Handle({.key = Key::kMouse, .action = MouseAction::kWheelDown});
  EXPECT_TRUE(Draw(dialog).contains("2 / 5"));
  dialog.Handle({.key = Key::kMouse, .position = {.row = 2, .column = 2}});
  EXPECT_FALSE(Draw(dialog).contains("auto"));
  dialog.Handle({.key = Key::kMouse, .position = {.row = 2, .column = 30}});
  EXPECT_TRUE(Draw(dialog).contains("auto"));
  dialog.Handle({.key = Key::kPageDown});
  EXPECT_TRUE(Draw(dialog).contains("5 / 5"));
  dialog.Handle({.key = Key::kHome});
  EXPECT_TRUE(Draw(dialog).contains("1 / 5"));
  EXPECT_FALSE(dialog.Handle(buttons[1].event));
  EXPECT_FALSE(dialog.save_requested());
  EXPECT_TRUE(session->options().knobs.empty());
}

TEST(DebugKnobs, InvalidTargetKeepsTheOriginalOptionsAndAllowsRepair) {
  const std::vector<std::string> settings{"metadata_count=off"};
  auto session = engine::Session::Make({.knobs = settings, .knobs_strict = true}).ValueOrDie();
  DebugKnobs dialog(settings, true,
                    {{.id = KnobId::kProbeRowFilter, .selector = "bad", .label = "Join"}});
  dialog.Handle({.key = Key::kEnd});
  dialog.Handle({.key = Key::kRight});
  dialog.Handle({.key = Key::kEnter});
  EXPECT_FALSE(dialog.Save(*session));
  EXPECT_FALSE(dialog.save_requested());
  EXPECT_TRUE(Draw(dialog).contains("invalid knob selector"));
  EXPECT_EQ(session->options().knobs, settings);
  EXPECT_TRUE(session->options().knobs_strict);
  dialog.Handle({.key = Key::kLeft});
  EXPECT_FALSE(Draw(dialog).contains("invalid knob selector"));
  dialog.Handle({.key = Key::kHome});
  dialog.Handle({.key = Key::kRight});
  ASSERT_TRUE(dialog.Handle({.key = Key::kEnter}));
  EXPECT_TRUE(dialog.Save(*session));
  EXPECT_EQ(session->options().knobs,
            (std::vector<std::string>{"metadata_count=off", "probe_row_filter=auto"}));
}
}  // namespace
}  // namespace antb1::cli::tui
