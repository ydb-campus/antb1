#pragma once

#include <functional>
#include <iosfwd>
#include <memory>
#include <span>
#include <string>
#include <vector>

#include <arrow/result.h>
#include <arrow/status.h>

namespace antb1::cli {

// Process exit codes of the `antb1` binary (docs/sql-subset.md, AGENTS.md).
enum ExitCode : int {
  kExitOk = 0,
  kExitQueryError = 1,   // parse / bind / execution error in the query
  kExitUsage = 2,        // bad command line
  kExitIo = 3,           // file missing, unreadable, not Parquet, schema mismatch
  kExitUnsupported = 4,  // valid SQL outside the supported subset
  kExitInternal = 70,    // bug: any other error
};

// Exit code for a failed query/registration status.
int ExitCodeFor(const arrow::Status& status);

namespace tui {
class Workspace;
}  // namespace tui

// Invoke once, inside the terminal lifetime so session workers stop before tty restoration.
using WorkspaceFactory = std::function<arrow::Result<std::unique_ptr<tui::Workspace>>()>;

// The environment RunCli touches besides its streams; tests replace it. Empty members use the
// real implementation except for the opt-in workspace.
struct CliHooks {
  // Seconds on a monotonic clock (query timings, `bench` load and query times).
  std::function<double()> seconds;
  // Today's date as YYYY-MM-DD in UTC (`bench`).
  std::function<std::string()> today;
  // Drops the operating system's page cache (`bench --drop-caches`): runs `sudo -n sh -c 'sync &&
  // echo 3 > /proc/sys/vm/drop_caches'` (Linux only).
  std::function<arrow::Status()> drop_caches;
  // Empty when the caller cannot supply an interactive terminal.
  std::function<arrow::Status(const WorkspaceFactory&)> workspace;
};

// Runs the CLI with argv (argv[0] is the program name). `in` feeds `-c -`.
int RunCli(std::span<const std::string> args, std::istream& in, std::ostream& out,
           std::ostream& err, const CliHooks& hooks = {});

// Runs a program (looked up in PATH) with an empty environment and waits for it. IOError if it
// cannot be started, is killed or exits with a non-zero code.
arrow::Status RunCommand(const std::vector<std::string>& argv);

}  // namespace antb1::cli
