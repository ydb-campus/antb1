#pragma once

#include <expected>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include <arrow/result.h>

#include "antb1/common/knobs.h"
#include "antb1/engine/session.h"

#include "engine.h"
#include "tables.h"

namespace antb1::slt {

// The rows of an antb1 result as canonical text (engine::FormatValue), NULL as std::nullopt.
// Handles columns of any chunk layout.
arrow::Result<ResultSet> ToResultSet(const engine::QueryResult& result);

// antb1 through engine::Session. Values are formatted with engine::FormatValue (the canonical
// text). Session-wide column overrides are the only mechanism the engine offers today, so the
// `clickbench` option applies to every table that has an EventDate column: all such tables must
// agree on it. `options` sets everything else (e.g. batch_size for the metamorphic tests).
// For differential replays, `disabled` switches off the chosen global knobs in this session.
class Antb1Engine final : public Engine {
 public:
  static std::expected<std::unique_ptr<Antb1Engine>, std::string> Make(
      const std::vector<TableDef>& tables, engine::SessionOptions options = {},
      std::span<const KnobId> disabled = {});

  [[nodiscard]] std::string_view name() const override { return "antb1"; }
  [[nodiscard]] const std::vector<std::string>& knobs() const { return session_->options().knobs; }
  ExecResult Execute(const std::string& sql) override;

 private:
  explicit Antb1Engine(std::unique_ptr<engine::Session> session) : session_(std::move(session)) {}

  std::unique_ptr<engine::Session> session_;
};

// Compare two antb1 runs before any sorting or tolerance. Exclude costs and diagnostics.
// The difference, if any, names no value.
std::optional<std::string> ExactDifference(const ExecResult& actual, const ExecResult& reference);

// Runs every query on `engine` and on `reference`, the same engine with another number of threads
// (antb1-slt --same-as-threads), and returns engine's result. A query whose results or errors
// differ in any byte, before any sorting, is an internal error: answers must not depend on the
// thread count (docs/adr/0013-parallel-execution.md). The message names no value.
std::unique_ptr<Engine> MakeSameResultEngine(std::unique_ptr<Engine> engine,
                                             std::unique_ptr<Engine> reference,
                                             std::string reference_name);

}  // namespace antb1::slt
