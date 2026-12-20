#include <exception>
#include <iostream>
#include <string>
#include <string_view>
#include <vector>

#include "antb1/cli/cli.h"

#include "allocator.h"
#include "workspace.h"
#include <unistd.h>

#ifdef __APPLE__
// Unlike glibc, Darwin's unistd.h does not declare environ.
extern char** environ;
#endif

namespace {
antb1::cli::CliHooks ConsoleHooks() {
  std::string_view term;
  bool color = true;
  for (char* const* entry = environ; entry != nullptr && *entry != nullptr; ++entry) {
    const std::string_view value(*entry);
    if (value.starts_with("TERM=")) {
      term = value.substr(5);
    } else if (antb1::cli::tui::DisablesColor(value)) {
      color = false;
    }
  }
  return antb1::cli::tui::Console(STDIN_FILENO, STDOUT_FILENO, term, color);
}
}  // namespace

int main(int argc, char** argv) {
  antb1::cli::RestartForAllocator(argv);  // returns unless the process restarts
  try {
    const std::vector<std::string> args(argv, argv + argc);
    return antb1::cli::RunCli(args, std::cin, std::cout, std::cerr, ConsoleHooks());
  } catch (const std::exception& e) {
    std::cerr << "antb1: internal error: " << e.what() << '\n';
  } catch (...) {
    std::cerr << "antb1: internal error: unknown exception\n";
  }
  return antb1::cli::kExitInternal;
}
