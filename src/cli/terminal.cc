#include "terminal.h"

#include <array>
#include <atomic>
#include <cerrno>
#include <csignal>
#include <utility>

#include "antb1/common/narrow.h"

#include <poll.h>
#include <sys/ioctl.h>
#include <termios.h>
#include <unistd.h>

namespace antb1::cli::tui {
namespace {
constexpr std::string_view kEnter = "\033[?1049h\033[?2004h\033[?25l";
constexpr std::string_view kLeave = "\033[0m\033[?2004l\033[?25h\033[?1049l";
constexpr std::array kSignals{SIGINT, SIGTERM, SIGHUP, SIGQUIT};

bool WriteAll(int fd, std::string_view bytes) {
  while (!bytes.empty()) {
    const auto count = write(fd, bytes.data(), bytes.size());
    if (count < 0 && errno == EINTR) {
      continue;
    }
    const auto written = TryNarrow<std::size_t>(count);
    if (!written || *written == 0) {
      return false;
    }
    bytes.remove_prefix(*written);
  }
  return true;
}

arrow::Result<Size> Dimensions(int fd) {
  winsize window{};
  if (ioctl(fd, TIOCGWINSZ, &window) != 0 || window.ws_row == 0 || window.ws_col == 0) {
    return arrow::Status::IOError("cannot determine terminal size");
  }
  return Size{.rows = window.ws_row, .columns = window.ws_col};
}
}  // namespace

struct Terminal::State {
  int input;
  int output;
  termios saved{};
  std::array<struct sigaction, kSignals.size()> previous{};
  std::size_t installed = 0;
  bool entered = false;

  // Publish only the immutable fds and original attributes to the handler. There can be only
  // one foreground workspace. The owner outlives every thread that could receive a signal.
  static inline std::atomic<State*> active = nullptr;
  static_assert(decltype(active)::is_always_lock_free);

  static void Interrupt(int signal) {
    // No allocation, streams, locking or unwinding, even if a query is in progress.
    if (const auto* state = active.load()) {
      tcflush(state->input, TCIFLUSH);
      tcsetattr(state->input, TCSANOW, &state->saved);
      static_cast<void>(write(state->output, kLeave.data(), kLeave.size()));
    }
    _exit(128 + signal);
  }
};

Terminal::Terminal(int input, int output) : state_(std::make_unique<State>(input, output)) {}

Terminal::~Terminal() {
  if (!Restore()) {
    WriteAll(STDERR_FILENO, "antb1: cannot restore terminal\n");
  }
}

arrow::Result<std::unique_ptr<Terminal>> Terminal::Open(int input, int output) {
  auto terminal = std::unique_ptr<Terminal>(new Terminal(input, output));
  auto& state = *terminal->state_;
  ARROW_ASSIGN_OR_RAISE(terminal->size_, Dimensions(output));
  if (tcgetattr(input, &state.saved) != 0) {
    return arrow::Status::IOError("cannot read terminal attributes");
  }
  State* expected = nullptr;
  if (!State::active.compare_exchange_strong(expected, &state)) {
    return arrow::Status::Invalid("terminal already active");
  }
  struct sigaction action{};
  action.sa_handler = State::Interrupt;
  sigfillset(&action.sa_mask);
  for (int signal : kSignals) {
    if (sigaction(signal, &action, &state.previous[state.installed]) != 0) {
      return arrow::Status::IOError("cannot install terminal signal handler");
    }
    ++state.installed;
  }
  auto raw = state.saved;
  cfmakeraw(&raw);
  // Keep the kernel's interrupt key live during synchronous engine calls. Disable suspend
  // and quit chords so they cannot strand the shell in raw mode.
  raw.c_lflag |= ISIG;
  raw.c_cc[VINTR] = 3;
  raw.c_cc[VSUSP] = _POSIX_VDISABLE;
  raw.c_cc[VQUIT] = _POSIX_VDISABLE;
#ifdef VDSUSP
  raw.c_cc[VDSUSP] = _POSIX_VDISABLE;
#endif
  raw.c_cc[VMIN] = 1;
  raw.c_cc[VTIME] = 0;
  if (tcsetattr(input, TCSANOW, &raw) != 0) {
    return arrow::Status::IOError("cannot enter terminal raw mode");
  }
  state.entered = true;
  if (!WriteAll(output, kEnter)) {
    return arrow::Status::IOError("cannot enter alternate screen");
  }
  return terminal;
}

bool Terminal::Restore() noexcept {
  if (State::active.load() != state_.get()) {
    return true;
  }
  auto& state = *state_;
  bool ok = true;
  if (state.entered) {
    // Do not replay pending keystrokes into the shell. TCSAFLUSH also waits for output to
    // drain, which could block cleanup indefinitely when the terminal stops reading.
    ok = tcflush(state.input, TCIFLUSH) == 0;
    ok = tcsetattr(state.input, TCSANOW, &state.saved) == 0 && ok;
    ok = WriteAll(state.output, kLeave) && ok;
  }
  while (state.installed > 0) {
    const auto index = --state.installed;
    ok = sigaction(kSignals[index], &state.previous[index], nullptr) == 0 && ok;
  }
  State::active.store(nullptr);
  return ok;
}

arrow::Status Terminal::Close() {
  return Restore() ? arrow::Status::OK() : arrow::Status::IOError("cannot restore terminal");
}

arrow::Status Terminal::Draw(const Frame& frame, std::optional<Position> cursor) const {
  if (State::active.load() != state_.get() || !WriteAll(state_->output, frame.Render(cursor))) {
    return arrow::Status::IOError("cannot draw terminal frame");
  }
  return arrow::Status::OK();
}

arrow::Result<Event> Terminal::Read() {
  while (State::active.load() == state_.get()) {
    ARROW_ASSIGN_OR_RAISE(const auto current, Dimensions(state_->output));
    if (current != size_) {
      size_ = current;
      return Event{.key = Key::kResize};
    }
    if (auto event = decoder_.Next()) {
      return std::move(*event);
    }
    // A bounded poll also detects resize without a process-wide SIGWINCH handler.
    pollfd input{.fd = state_->input, .events = POLLIN, .revents = 0};
    const int ready = poll(&input, 1, decoder_.waiting_for_escape() ? 40 : 100);
    if (ready == 0) {
      if (auto event = decoder_.Next(true)) {
        return std::move(*event);
      }
      continue;
    }
    if (ready < 0 && errno == EINTR) {
      continue;
    }
    constexpr unsigned kErrors = POLLERR | POLLNVAL;
    if (ready < 0 || (static_cast<unsigned>(input.revents) & kErrors) != 0) {
      return arrow::Status::IOError("cannot poll terminal");
    }
    std::array<char, 4096> bytes;
    const auto count = read(input.fd, bytes.data(), bytes.size());
    if (count == 0) {
      return Event{.key = Key::kEndOfInput};
    }
    if (count > 0) {
      decoder_.Feed({bytes.data(), Narrow<std::size_t>(count)});
    } else if (errno != EINTR) {
      return arrow::Status::IOError("cannot read terminal");
    }
  }
  return arrow::Status::IOError("terminal is closed");
}

}  // namespace antb1::cli::tui
