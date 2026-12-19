#pragma once

#include <cstdint>
#include <expected>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include "antb1/common/knobs.h"
#include "antb1/common/source_span.h"

// The engines antb1-slt runs records on (antb1 through engine::Session, DuckDB through its C API).
// Both return values as canonical text (canonical.h), so one formatter and one comparator serve
// both.

namespace antb1::slt {

// sqllogictest column classes: I integer, R real (compared with a tolerance), T text (dates too),
// D decimal (a DECIMAL(p,s) of any scale, compared exactly).
enum class ColumnClass : std::uint8_t { kInteger, kReal, kText, kDecimal };

char ClassLetter(ColumnClass c);

struct ResultSet {
  std::vector<ColumnClass> classes;
  // Engine type names (e.g. BIGINT, HUGEINT, DECIMAL(15,2)): the type line of an .slt record and
  // the diff, query-file and ClickBench comparisons require them to match.
  std::vector<std::string> type_names;
  // Canonical text of every value (canonical.h); std::nullopt is SQL NULL.
  std::vector<std::vector<std::optional<std::string>>> rows;
  // antb1 only, for the costs of the ratchets (--costs): the query's peak memory
  // (engine::QueryResult::peak_memory) and its own seconds (parsing, binding and execution).
  std::optional<int64_t> peak_memory;
  std::optional<double> engine_seconds;
  // antb1 only, for diff: settings read by the retained plan and successful execution.
  std::vector<KnobId> applied_knobs;
};

struct EngineError {
  // antb1: parse|bind|unsupported|io|execution|memory|internal; DuckDB: its error type
  std::string kind;
  std::string message;       // "<kind>: <message>"; `statement error <regex>` searches it
  bool unsupported = false;  // antb1 SqlErrorDetail{kUnsupported}: never an acceptable outcome
  bool internal = false;     // an engine or harness bug, never an acceptable `statement error`
  // antb1's parse, bind and Unsupported errors: their byte range in the SQL (the local refusal
  // report of the ratchets, RatchetOptions::refusals).
  std::optional<SourceSpan> span;
};

using ExecResult = std::expected<ResultSet, EngineError>;

// An assertion inside DuckDB ("INTERNAL Error"), or a database DuckDB invalidated after one ("FATAL
// Error"): a DuckDB bug, never the query's. DuckDbEngine's own "harness" errors are internal too,
// and are not DuckDB's.
inline bool IsDuckDbInternalError(const EngineError& error) {
  return error.internal && (error.kind == "INTERNAL Error" || error.kind == "FATAL Error");
}

class Engine {
 public:
  Engine() = default;
  Engine(const Engine&) = delete;
  Engine& operator=(const Engine&) = delete;
  Engine(Engine&&) = delete;
  Engine& operator=(Engine&&) = delete;
  virtual ~Engine() = default;

  // "antb1" or "duckdb": the names used by skipif/onlyif.
  [[nodiscard]] virtual std::string_view name() const = 0;
  virtual ExecResult Execute(const std::string& sql) = 0;
};

}  // namespace antb1::slt
