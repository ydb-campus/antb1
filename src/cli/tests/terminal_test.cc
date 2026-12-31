#include "../terminal.h"

#include <array>
#include <csignal>
#include <cstdlib>
#include <filesystem>
#include <memory>
#include <sstream>
#include <string>
#include <string_view>
#include <vector>

#include <arrow/api.h>
#include <arrow/io/file.h>
#include <gtest/gtest.h>
#include <parquet/arrow/writer.h>

#include "antb1/common/narrow.h"

#include "../workspace.h"
#include <fcntl.h>
#include <sys/ioctl.h>
#include <termios.h>
#include <unistd.h>

namespace antb1::cli::tui {
namespace {
using namespace std::string_view_literals;
constexpr auto kMouseOn = "\033[?1006h\033[?1002h"sv;
constexpr auto kMouseOff = "\033[?1002l\033[?1006l"sv;

Event RequireEvent(Decoder& decoder, bool expire_escape = false) {
  const auto event = decoder.Next(expire_escape);
  if (!event) {
    ADD_FAILURE() << "expected a complete terminal event";
    return {.key = Key::kUnknown};
  }
  return *event;
}

TEST(TerminalInput, SplitKeys) {
  Decoder decoder;
  for (const auto& [bytes, key] : std::initializer_list<std::pair<std::string_view, Key>>{
           {"\033OP", Key::kF1},      {"\033OQ", Key::kF2},        {"\033OR", Key::kF3},
           {"\033OS", Key::kF4},      {"\033[15~", Key::kF5},      {"\033[17~", Key::kF6},
           {"\033[18~", Key::kF7},    {"\033[19~", Key::kF8},      {"\033[20~", Key::kF9},
           {"\033[21~", Key::kF10},   {"\033[Z", Key::kBackTab},   {"\033[A", Key::kUp},
           {"\033[B", Key::kDown},    {"\033[C", Key::kRight},     {"\033[D", Key::kLeft},
           {"\033[H", Key::kHome},    {"\033[F", Key::kEnd},       {"\033[3~", Key::kDelete},
           {"\033[5~", Key::kPageUp}, {"\033[6~", Key::kPageDown}, {"\033[99~", Key::kUnknown},
           {"\r", Key::kEnter},       {"\n", Key::kEnter},         {"\t", Key::kTab},
           {"\b", Key::kBackspace},   {"\x7f", Key::kBackspace},   {"x", Key::kText},
           {"界", Key::kText},        {"é", Key::kText},           {"😄", Key::kText}}) {
    for (char byte : bytes) {
      ASSERT_FALSE(decoder.Next());
      decoder.Feed({&byte, 1});
    }
    const auto event = RequireEvent(decoder);
    EXPECT_EQ(event.key, key);
    if (key == Key::kText) {
      EXPECT_EQ(event.text, bytes);
    }
  }
}

TEST(TerminalInput, SplitMouseReportsAndModifiers) {
  Decoder decoder;
  for (const char byte : "\033[<20;123;45M"sv) {
    ASSERT_FALSE(decoder.Next());
    decoder.Feed({&byte, 1});
  }
  const auto press = RequireEvent(decoder);
  EXPECT_EQ(press.key, Key::kMouse);
  EXPECT_EQ(press.action, MouseAction::kPress);
  EXPECT_TRUE(press.shift && press.control);
  EXPECT_EQ(press.position.column, 122);
  EXPECT_EQ(press.position.row, 44);
  decoder.Feed("\033[<36;3;2M\033[<0;1;1m\033[<64;5;4M\033[<81;5;4Mx");
  const auto drag = RequireEvent(decoder);
  EXPECT_EQ(drag.action, MouseAction::kDrag);
  EXPECT_TRUE(drag.shift);
  EXPECT_FALSE(drag.control);
  const auto release = RequireEvent(decoder);
  EXPECT_EQ(release.action, MouseAction::kRelease);
  EXPECT_EQ(release.position.column, 0);
  EXPECT_EQ(release.position.row, 0);
  EXPECT_EQ(RequireEvent(decoder).action, MouseAction::kWheelUp);
  const auto down = RequireEvent(decoder);
  EXPECT_EQ(down.action, MouseAction::kWheelDown);
  EXPECT_TRUE(down.control);
  EXPECT_FALSE(down.shift);
  EXPECT_EQ(RequireEvent(decoder).text, "x");
}

TEST(TerminalInput, UnsupportedAndMalformedMouseReportsNeverBecomeText) {
  Decoder decoder;
  for (const auto* report :
       {"1;1;1M", "2;1;1M", "2;1;1m", "34;1;1M", "35;2;3M", "64;3;3m", "66;3;3M", "128;1;1M",
        "0;0;1M", "0;1;0M", "0;-1;1M", "0;;1M", "0;1M", "0;1;1;1M", "0;2147483648;1M", "0;1;1~"}) {
    SCOPED_TRACE(report);
    decoder.Feed("\033[<");
    decoder.Feed(report);
    decoder.Feed("x");
    EXPECT_EQ(RequireEvent(decoder).key, Key::kUnknown);
    EXPECT_EQ(RequireEvent(decoder).text, "x");
  }
  decoder.Feed("\033[<0;" + std::string(4096, '9'));
  EXPECT_FALSE(decoder.Next());
  EXPECT_TRUE(decoder.waiting_for_escape());
  decoder.Feed("99;7M\033[15~");
  EXPECT_EQ(RequireEvent(decoder).key, Key::kUnknown);
  EXPECT_EQ(RequireEvent(decoder).key, Key::kF5);
  decoder.Feed("\033[<0;2");
  EXPECT_EQ(RequireEvent(decoder, true).key, Key::kUnknown);
  decoder.Feed("\033[200~\033[<0;5;5M\033[201~");
  const auto paste = RequireEvent(decoder);
  EXPECT_EQ(paste.key, Key::kPaste);
  EXPECT_EQ(paste.text, "\033[<0;5;5M");
}

TEST(TerminalInput, LegacyMousePayloadIsDiscardedAcrossReads) {
  Decoder decoder;
  decoder.Feed("\033[M ");
  EXPECT_FALSE(decoder.Next());
  decoder.Feed("!!x\033[M \033[A\033[M");
  EXPECT_EQ(RequireEvent(decoder).key, Key::kUnknown);
  EXPECT_EQ(RequireEvent(decoder).text, "x");
  EXPECT_EQ(RequireEvent(decoder).key, Key::kUnknown);
  EXPECT_EQ(RequireEvent(decoder).key, Key::kUp);
  EXPECT_EQ(RequireEvent(decoder, true).key, Key::kUnknown);
  EXPECT_FALSE(decoder.Next());
}

TEST(TerminalInput, EscapeTimeoutChordsAndMalformedInput) {
  Decoder decoder;
  decoder.Feed("\033");
  EXPECT_FALSE(decoder.Next());
  EXPECT_TRUE(decoder.waiting_for_escape());
  EXPECT_EQ(RequireEvent(decoder, true).key, Key::kEscape);
  decoder.Feed("\033[1;5D\033[1;2A\033[1;6C\020\021\033x\xff\xe2x\0\033["sv);
  const auto left = RequireEvent(decoder);
  EXPECT_EQ(left.key, Key::kLeft);
  EXPECT_TRUE(left.control);
  EXPECT_FALSE(left.shift);
  EXPECT_TRUE(RequireEvent(decoder).shift);
  const auto right = RequireEvent(decoder);
  EXPECT_TRUE(right.control && right.shift);
  EXPECT_EQ(RequireEvent(decoder).text, "p");
  EXPECT_EQ(RequireEvent(decoder).text, "q");
  EXPECT_EQ(RequireEvent(decoder).key, Key::kEscape);
  EXPECT_EQ(RequireEvent(decoder).text, "x");
  EXPECT_EQ(RequireEvent(decoder).key, Key::kUnknown);
  EXPECT_EQ(RequireEvent(decoder).key, Key::kUnknown);
  EXPECT_EQ(RequireEvent(decoder).text, "x");
  EXPECT_EQ(RequireEvent(decoder).key, Key::kUnknown);
  EXPECT_EQ(RequireEvent(decoder, true).key, Key::kUnknown);
  EXPECT_FALSE(decoder.Next());
}

TEST(TerminalInput, PasteIsOneEventEvenAcrossDelimitersAndEmbeddedKeys) {
  Decoder decoder;
  for (char byte : "\033[200~a\r\n\033[15~\021\033[201"sv) {
    decoder.Feed({&byte, 1});
    ASSERT_FALSE(decoder.Next());
  }
  EXPECT_FALSE(decoder.waiting_for_escape());
  EXPECT_FALSE(decoder.Next(true));
  decoder.Feed("~b\033[200~\033[201~");
  const auto paste = RequireEvent(decoder);
  EXPECT_EQ(paste.key, Key::kPaste);
  EXPECT_EQ(paste.text, "a\r\n\033[15~\021");
  EXPECT_EQ(RequireEvent(decoder).text, "b");
  EXPECT_TRUE(RequireEvent(decoder).text.empty());
  EXPECT_FALSE(decoder.Next());
}

TEST(TerminalScreen, ClipsWholeScalarsAndEscapesUnsafeBytes) {
  EXPECT_EQ(Clip("a界b", 2).text, "a");
  EXPECT_EQ(Clip("a界b", 3).text, "a界");
  EXPECT_EQ(Clip("a界b", 4).columns, 4);
  EXPECT_EQ(Clip("e\u0301x", 1).text, "e\u0301");
  EXPECT_EQ(Clip("\u0301x", 1).text, "x");
  EXPECT_EQ(Clip("\033[2J\0\xff\x7f\xc2\x9b"sv, 80).text, "\\x1B[2J\\x00\\xFF\\x7F\\xC2\\x9B");
  EXPECT_TRUE(Clip("\n", 3).text.empty());
  EXPECT_TRUE(Clip("x", 0).text.empty());
  EXPECT_TRUE(Clip("x", -1).text.empty());
}

TEST(TerminalScreen, BoundsStylesAndCursor) {
  Frame frame({.rows = 2, .columns = 4}, false);
  frame.Put({.row = -1, .column = 0}, "bad");
  frame.Put({.row = 0, .column = -1}, "bad");
  frame.Put({.row = 2, .column = 0}, "bad");
  frame.Put({.row = 0, .column = 4}, "bad");
  frame.Put({.row = 0, .column = 0}, "abcdef");
  frame.Put({.row = 1, .column = 2}, "xy", Style::kAccent);
  EXPECT_EQ(frame.Render(Position{.row = 2, .column = 1}),
            "\033[?25l\033[0m\033[2J\033[1;1Habcd\033[2;3H\033[1mxy\033[0m");
  EXPECT_TRUE(frame.Render(Position{.row = 1, .column = 0}).ends_with("\033[2;1H\033[?25h"));
  Frame color({.rows = 1, .columns = 3});
  color.Put({.row = 0, .column = 0}, "x", Style::kFocus);
  color.Put({.row = 0, .column = 1}, "y", Style::kMuted);
  color.Put({.row = 0, .column = 2}, "z", Style::kAccent);
  EXPECT_TRUE(color.Render().ends_with(
      "\033[1;1H\033[7mx\033[0m\033[1;2H\033[2my\033[0m\033[1;3H\033[36mz\033[0m"));
}

// A private tty exercises the real kernel modes without capturing the developer's terminal.
class TerminalTest : public testing::Test {
 protected:
  void SetUp() override {
    master_ = posix_openpt(O_RDWR | O_NOCTTY);
    ASSERT_GE(master_, 0);
    ASSERT_EQ(grantpt(master_), 0);
    ASSERT_EQ(unlockpt(master_), 0);
#ifdef __APPLE__
    ASSERT_EQ(ioctl(master_, TIOCPTYGNAME, path_.data()), 0);
#else
    ASSERT_EQ(ptsname_r(master_, path_.data(), path_.size()), 0);
#endif
    slave_ = open(path_.data(), O_RDWR | O_NOCTTY);
    ASSERT_GE(slave_, 0);
    ASSERT_EQ(tcgetattr(slave_, &saved_), 0);
    SetSize(24, 80);
  }
  void SetSize(unsigned short rows, unsigned short columns) const {
    winsize size{};
    size.ws_row = rows;
    size.ws_col = columns;
    ASSERT_EQ(ioctl(slave_, TIOCSWINSZ, &size), 0);
  }
  void CheckRestored() const {
    // Let the line discipline process pending input (PENDIN on macOS) as the shell would.
    int pending = -1;
    ASSERT_EQ(ioctl(slave_, FIONREAD, &pending), 0);
    EXPECT_EQ(pending, 0);
    termios restored{};
    ASSERT_EQ(tcgetattr(slave_, &restored), 0);
    EXPECT_EQ(restored.c_lflag, saved_.c_lflag);
    EXPECT_EQ(restored.c_iflag, saved_.c_iflag);
    EXPECT_EQ(restored.c_oflag, saved_.c_oflag);
    EXPECT_EQ(restored.c_cc[VINTR], saved_.c_cc[VINTR]);
  }
  void ReadScreens(std::string& output, std::string_view until = "\033[?1049l") const {
    std::array<char, 1024> buffer{};
    while (!output.ends_with(until)) {
      const auto count = read(master_, buffer.data(), buffer.size());
      ASSERT_GT(count, 0);
      output.append(buffer.data(), Narrow<std::size_t>(count));
    }
  }
  // Two frames with UTF-8 borders can fill a macOS PTY. Drain the initial
  // editor screen and process the first key before running the rest of the loop.
  void FirstKey(Terminal& tty, Workspace& workspace) const {
    ASSERT_TRUE(tty.EnableMouse().ok());
    const auto screen = workspace.Draw(tty.size(), false);
    ASSERT_TRUE(tty.Draw(screen.frame, screen.cursor).ok());
    std::string output;
    ReadScreens(output, screen.frame.Render(screen.cursor));
    ASSERT_TRUE(output.contains("> SQL"));
    ASSERT_TRUE(output.contains("────"));
    ASSERT_TRUE(workspace.Handle(tty.Read().ValueOrDie(), tty.size()));
  }
  CliHooks ConsoleWithKeys(std::string_view keys, std::string_view paste = {}) const {
    auto hooks = Console(slave_, slave_, "xterm", false);
    hooks.workspace = [this, keys, paste, launch = hooks.workspace](const WorkspaceFactory& start) {
      return launch([&] -> arrow::Result<std::unique_ptr<Workspace>> {
        ARROW_ASSIGN_OR_RAISE(auto ui, start());
        // Only one full frame fits in the macOS PTY while the test waits for RunCli.
        // Seed the editor before that draw and let Read detect any resize before the keys.
        SetSize(10, 36);
        if (!paste.empty()) {
          EXPECT_TRUE(ui->Handle({.key = Key::kPaste, .text = std::string(paste)},
                                 {.rows = 10, .columns = 36}));
        }
        if (write(master_, keys.data(), keys.size()) != Narrow<ssize_t>(keys.size())) {
          return arrow::Status::IOError("cannot queue workspace keys");
        }
        return ui;
      });
    };
    return hooks;
  }
  void CheckF5Interrupt(const std::vector<std::string>& args, std::string_view paste = {}) const {
    SetSize(10, 36);
    // Ctrl+Q prevents a stalled test if F5 is ignored.
    auto hooks = ConsoleWithKeys("\033[15~\021", paste);
    // Interrupt when Execute returns the bind error, before control returns to the event loop.
    hooks.seconds = [calls = 0] mutable {
      if (++calls == 2) {
        std::raise(SIGINT);
      }
      return 0.0;
    };
    std::istringstream in;
    std::ostringstream out;
    std::ostringstream err;
    ASSERT_EXIT(_exit(RunCli(args, in, out, err, hooks)), testing::ExitedWithCode(130), "");
    CheckRestored();
    std::string output;
    ReadScreens(output);
    const auto busy = output.find("Running SQL...");
    ASSERT_NE(busy, std::string::npos);
    EXPECT_LT(output.find("missing"), busy);
    EXPECT_LT(output.find(kMouseOn), busy);
    EXPECT_LT(busy, output.find(kMouseOff));
    EXPECT_LT(output.find(kMouseOff), output.find("\033[?1049l"));
  }
  void TearDown() override {
    if (slave_ >= 0) {
      close(slave_);
    }
    if (master_ >= 0) {
      close(master_);
    }
  }

  int master_ = -1;
  int slave_ = -1;
  std::array<char, 256> path_{};
  termios saved_{};
};

TEST_F(TerminalTest, ReadsDrawsResizesAndClosesOnce) {
  auto opened = Terminal::Open(slave_, slave_);
  ASSERT_TRUE(opened.ok()) << opened.status();
  auto& tty = **opened;
  EXPECT_EQ(tty.size(), (Size{.rows = 24, .columns = 80}));
  EXPECT_TRUE(Terminal::Open(slave_, slave_).status().IsInvalid());
  termios raw{};
  ASSERT_EQ(tcgetattr(slave_, &raw), 0);
  constexpr tcflag_t kCooked = ICANON | ECHO;
  EXPECT_EQ(raw.c_lflag & kCooked, 0U);
  EXPECT_NE(raw.c_lflag & ISIG, 0U);
  ASSERT_EQ(write(master_, "xy", 2), 2);
  EXPECT_EQ(tty.Read().ValueOrDie().text, "x");
  SetSize(8, 20);
  EXPECT_EQ(tty.Read().ValueOrDie().key, Key::kResize);
  EXPECT_EQ(tty.size(), (Size{.rows = 8, .columns = 20}));
  EXPECT_EQ(tty.Read().ValueOrDie().text, "y");
  Frame frame(tty.size());
  frame.Put({.row = 0, .column = 0}, "hello");
  ASSERT_TRUE(tty.Draw(frame).ok());
  ASSERT_EQ(write(master_, "pending", 7), 7);
  ASSERT_TRUE(tty.Close().ok());
  EXPECT_TRUE(tty.Close().ok());
  EXPECT_FALSE(tty.Draw(frame).ok());
  EXPECT_FALSE(tty.Read().ok());
  CheckRestored();
  const std::string expected =
      "\033[?1049h\033[?2004h\033[?25l" + frame.Render() + "\033[0m\033[?2004l\033[?25h\033[?1049l";
  std::string output(expected.size(), '\0');
  std::size_t offset = 0;
  while (offset < expected.size()) {
    const auto count = read(master_, output.data() + offset, output.size() - offset);
    ASSERT_GT(count, 0);
    offset += Narrow<std::size_t>(count);
  }
  EXPECT_EQ(output, expected);
}

TEST_F(TerminalTest, ErrorsAndScopeExitRestoreTheTerminal) {
  EXPECT_FALSE(Terminal::Open(-1, slave_).ok());
  EXPECT_FALSE(Terminal::Open(slave_, -1).ok());
  SetSize(0, 0);
  EXPECT_FALSE(Terminal::Open(slave_, slave_).ok());
  SetSize(8, 40);
  const int read_only = open(path_.data(), O_RDONLY | O_NOCTTY);
  ASSERT_GE(read_only, 0);
  EXPECT_FALSE(Terminal::Open(slave_, read_only).ok());
  close(read_only);
  CheckRestored();
  {
    auto opened = Terminal::Open(slave_, slave_);
    ASSERT_TRUE(opened.ok());
    SetSize(0, 0);
    EXPECT_FALSE((*opened)->Read().ok());
  }
  CheckRestored();
}

TEST_F(TerminalTest, MouseReportingEndsOnCloseAndAfterReadFailure) {
  for (const bool fail : {false, true}) {
    {
      auto opened = Terminal::Open(slave_, slave_);
      ASSERT_TRUE(opened.ok()) << opened.status();
      auto& tty = **opened;
      ASSERT_TRUE(tty.EnableMouse().ok());
      EXPECT_TRUE(tty.EnableMouse().ok());
      if (fail) {
        SetSize(0, 0);
        EXPECT_TRUE(tty.Read().status().IsIOError());
      } else {
        constexpr auto kClick = "\033[<0;7;9M"sv;
        ASSERT_EQ(write(master_, kClick.data(), kClick.size()), Narrow<ssize_t>(kClick.size()));
        const auto click = tty.Read().ValueOrDie();
        EXPECT_EQ(click.key, Key::kMouse);
        EXPECT_EQ(click.position.column, 6);
        EXPECT_EQ(click.position.row, 8);
        ASSERT_TRUE(tty.Close().ok());
        EXPECT_FALSE(tty.EnableMouse().ok());
      }
    }
    CheckRestored();
    std::string output;
    ReadScreens(output);
    EXPECT_EQ(output,
              "\033[?1049h\033[?2004h\033[?25l\033[?1006h\033[?1002h"
              "\033[?1002l\033[?1006l\033[0m\033[?2004l\033[?25h\033[?1049l");
  }
}

TEST_F(TerminalTest, NoMouseLeavesTheTerminalMouseModesAlone) {
  SetSize(10, 36);
  const auto hooks = ConsoleWithKeys("\021");
  const std::vector<std::string> args{"antb1", "tui", "--threads", "1", "--no-mouse"};
  std::istringstream in;
  std::ostringstream out;
  std::ostringstream err;
  ASSERT_EQ(RunCli(args, in, out, err, hooks), kExitOk) << err.str();
  CheckRestored();
  std::string screens;
  ReadScreens(screens);
  EXPECT_TRUE(screens.contains("F5 Run SQL or selection"));
  EXPECT_FALSE(screens.contains("\033[?1002"));
  EXPECT_FALSE(screens.contains("\033[?1006"));
}

TEST_F(TerminalTest, WorkspaceRequiresTwoTerminalsAndRestoresAfterQuit) {
  EXPECT_FALSE(Console(-1, slave_, "xterm", true).workspace);
  EXPECT_FALSE(Console(slave_, -1, "xterm", true).workspace);
  EXPECT_FALSE(Console(slave_, slave_, "", true).workspace);
  EXPECT_FALSE(Console(slave_, slave_, "dumb", true).workspace);
  const auto hooks = Console(slave_, slave_, "xterm", false);
  ASSERT_TRUE(hooks.workspace);
  SetSize(0, 0);
  EXPECT_TRUE(hooks.workspace([] { return std::make_unique<Workspace>(""); }).IsIOError());
  SetSize(10, 40);
  {
    auto opened = Terminal::Open(slave_, slave_);
    ASSERT_TRUE(opened.ok());
    ASSERT_EQ(write(master_, "x\021", 2), 2);
    Workspace workspace("SELECT");
    ASSERT_NO_FATAL_FAILURE(FirstKey(**opened, workspace));
    EXPECT_TRUE(RunWorkspace(**opened, workspace, false).ok());
    EXPECT_EQ(workspace.editor().text(), "xSELECT");
  }
  CheckRestored();
}

TEST_F(TerminalTest, RedirectionAndUnusableTermPreserveNoninteractiveCommands) {
  std::array<int, 2> ends{};
  ASSERT_EQ(pipe(ends.data()), 0);
  const std::array consoles{
      Console(ends[0], slave_, "xterm", false), Console(slave_, ends[1], "xterm", false),
      Console(slave_, slave_, "", false), Console(slave_, slave_, "dumb", false)};
  close(ends[0]);
  close(ends[1]);
  for (const auto& hooks : consoles) {
    ASSERT_FALSE(hooks.workspace);
    const auto check = [&](const std::vector<std::string>& args, int code,
                           std::string_view diagnostic) {
      std::istringstream in("unused");
      std::ostringstream out;
      std::ostringstream err;
      EXPECT_EQ(RunCli(args, in, out, err, hooks), code) << err.str();
      EXPECT_TRUE(out.str().empty());
      EXPECT_EQ(in.peek(), 'u');
      if (diagnostic.empty()) {
        EXPECT_TRUE(err.str().empty());
      } else {
        EXPECT_TRUE(err.str().contains(diagnostic)) << err.str();
      }
    };
    check({"antb1"}, kExitUsage, "subcommand");
    check({"antb1", "query", "--threads", "1"}, kExitUsage, "pass exactly one of");
    check({"antb1", "explain", "--threads", "1"}, kExitUsage, "pass exactly one of");
    check({"antb1", "schema"}, kExitOk, "");
    check({"antb1", "tui", "--threads", "1"}, kExitUsage, "interactive terminal");
    check({"antb1", "query", "-i", "-c", "SELECT 1"}, kExitUsage, "interactive terminal");
    check({"antb1", "explain", "--interactive", "--analyze", "-c", "SELECT 1"}, kExitUsage,
          "interactive terminal");
  }
  CheckRestored();
}

TEST_F(TerminalTest, AutomaticPhysicalPlanSurvivesResizeAndRestoresOnQuit) {
  SetSize(5, 20);
  const auto hooks = ConsoleWithKeys("\021");
  const std::vector<std::string> args{"antb1", "explain", "--physical", "--threads", "1"};
  std::istringstream in;
  std::ostringstream out;
  std::ostringstream err;
  ASSERT_EQ(RunCli(args, in, out, err, hooks), kExitOk) << err.str();
  EXPECT_TRUE(out.str().empty());
  EXPECT_TRUE(err.str().empty());
  CheckRestored();
  std::string screens;
  ReadScreens(screens);
  const auto hint = screens.find("F8 Show physical plan");
  ASSERT_NE(hint, std::string::npos);
  EXPECT_LT(screens.find("Resize to 36 x 10"), hint);
  EXPECT_FALSE(screens.contains("Building physical plan..."));
}

TEST_F(TerminalTest, ShowsBusyScreenBeforeRegistrationError) {
  SetSize(10, 40);
  auto opened = Terminal::Open(slave_, slave_);
  ASSERT_TRUE(opened.ok()) << opened.status();
  constexpr auto kKeys = "\033OR\r\021"sv;  // F3, submit an empty form, quit.
  ASSERT_EQ(write(master_, kKeys.data(), kKeys.size()), Narrow<ssize_t>(kKeys.size()));
  Workspace workspace("");
  ASSERT_NO_FATAL_FAILURE(FirstKey(**opened, workspace));
  ASSERT_TRUE(workspace.registering());
  ASSERT_TRUE(RunWorkspace(**opened, workspace, false).ok());
  ASSERT_TRUE((*opened)->Close().ok());
  CheckRestored();

  std::string output;
  ReadScreens(output);
  const auto busy = output.find("Opening Parquet tables...");
  const auto error = output.find("--table expects");
  ASSERT_NE(error, std::string::npos);
  EXPECT_LT(output.find("Add Parquet table"), busy);
  EXPECT_LT(busy, error);
}

TEST_F(TerminalTest, InterruptDuringF5RestoresAfterBusyScreen) {
  CheckF5Interrupt({"antb1", "tui", "-c", "SELECT * FROM missing", "--threads", "1"});
}

TEST_F(TerminalTest, InterruptAtLivePlanningPauseRestoresMouseAndTerminal) {
  const auto path = std::filesystem::path(::testing::TempDir()) / "debug_interrupt.parquet";
  auto file = arrow::io::FileOutputStream::Open(path.string()).ValueOrDie();
  const auto schema = arrow::schema({arrow::field("amount", arrow::int32())});
  const auto table = arrow::Table::MakeEmpty(schema).ValueOrDie();
  ASSERT_TRUE(parquet::arrow::WriteTable(*table, arrow::default_memory_pool(), file, 1).ok());
  ASSERT_TRUE(file->Close().ok());
  Workspace workspace("SELECT amount FROM sales");
  ASSERT_TRUE(workspace.Register("sales=" + path.string()).ok());
  SetSize(10, 36);
  // Interrupt from the first live pause, before the next optimizer pass can run.
  ASSERT_EXIT(
      {
        auto tty = Terminal::Open(slave_, slave_);
        if (tty.ok() && (*tty)->EnableMouse().ok() &&
            workspace.Handle({.key = Key::kF10}, (*tty)->size())) {
          workspace.RunPending([&] {
            const auto screen = workspace.Draw((*tty)->size(), false);
            if ((*tty)->Draw(screen.frame, screen.cursor).ok()) {
              std::raise(SIGINT);
            }
            return false;
          });
        }
        _exit(1);
      },
      testing::ExitedWithCode(130), "");
  std::filesystem::remove(path);
  CheckRestored();
  std::string output;
  ReadScreens(output);
  const auto pause = output.find("L0 initial");
  ASSERT_NE(pause, std::string::npos);
  EXPECT_LT(output.find(kMouseOn), pause);
  EXPECT_LT(pause, output.find(kMouseOff));
  EXPECT_LT(output.find(kMouseOff), output.find("\033[?1049l"));
}

TEST_F(TerminalTest, AutomaticQueryAcceptsPastedSqlAndRestoresOnInterrupt) {
  CheckF5Interrupt({"antb1", "query", "--threads", "1"}, "SELECT * FROM missing");
}

TEST_F(TerminalTest, InterruptRestoresWithoutAnEventLoop) {
  ASSERT_EXIT(
      {
        auto opened = Terminal::Open(slave_, slave_);
        if (opened.ok()) {
          std::raise(SIGINT);
        }
        _exit(1);
      },
      testing::ExitedWithCode(130), "");
  CheckRestored();
  std::string output;
  ReadScreens(output);
  EXPECT_FALSE(output.contains("\033[?1002"));
  EXPECT_FALSE(output.contains("\033[?1006"));
}

}  // namespace
}  // namespace antb1::cli::tui
