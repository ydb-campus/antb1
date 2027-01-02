// The hash joins (docs/adr/0022-joins-and-query-blocks.md, "Execution"): the build (JoinBuild)
// from a part pipeline or a drained input, PrepareBuilds, the operator that prepares a probe
// pipeline's builds (BuildsFirstOperator) over every part sink, and the probe (HashJoinOperator):
// an inner join on its 1:1 and 1:N paths, with residuals, NULL and multi-column keys, empty
// builds, nested builds and chains, errors in the serial order, memory and profiles; semi, anti,
// null-aware anti and one-row joins, their NULL keys, empty builds, one-row windows and values,
// chains and profiles; on one thread and on a 4-thread pool (HashJoinTest). Then joins planned by
// the physical planner against a nested-loop reference, through every sink and the hidden physical
// rules (HashJoinPlanTest).

#include "../hash_join.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <format>
#include <functional>
#include <initializer_list>
#include <limits>
#include <map>
#include <memory>
#include <mutex>
#include <new>
#include <numeric>
#include <optional>
#include <random>
#include <set>
#include <span>
#include <string>
#include <tuple>
#include <utility>
#include <vector>

#include <arrow/api.h>
#include <arrow/compute/exec.h>
#include <arrow/util/thread_pool.h>
#include <gtest/gtest.h>

#include "antb1/exec/filter.h"
#include "antb1/exec/group_aggregate.h"
#include "antb1/exec/join_table.h"
#include "antb1/exec/key_filter.h"
#include "antb1/exec/memory_budget.h"
#include "antb1/exec/operator.h"
#include "antb1/exec/physical_planner.h"
#include "antb1/exec/profile.h"
#include "antb1/exec/scalar_aggregate.h"
#include "antb1/exec/table_scan.h"
#include "antb1/plan/binder.h"
#include "antb1/plan/catalog.h"
#include "antb1/plan/explain.h"
#include "antb1/plan/logical_plan.h"
#include "antb1/plan/sql_status.h"
#include "antb1/plan/table.h"
#include "antb1/sql/parser.h"

#include "../gather.h"
#include "../group_table.h"
#include "../part_operators.h"
#include "exec_test_util.h"
#include "runtime_choice.h"

namespace antb1::exec {
namespace {

using plan::BuildSide;
using plan::LogicalType;
using testing::Bools;
using testing::Column;
using testing::Dates;
using testing::Int32s;
using testing::Int64Column;
using testing::Int64s;
using testing::MemoryTable;
using testing::ScriptedSource;
using testing::Strings;
using testing::WorkerFailingPool;

bool HasChoice(const ProfileNode& profile, std::string_view rule, std::string_view reason = {}) {
  const auto* choices = profile.choices();
  return choices != nullptr && std::ranges::any_of(choices->decisions, [&](const auto& event) {
           return event.rule == rule && (reason.empty() || event.reason == reason);
         });
}

constexpr int kThreads = 4;

class HashJoinTest : public testing::ExecTest {};

std::shared_ptr<arrow::internal::ThreadPool> MakeThreadPool() {
  auto pool = arrow::internal::ThreadPool::Make(kThreads);
  EXPECT_TRUE(pool.ok()) << pool.status().ToString();
  return *pool;
}

// No executor (the calling thread), then the pool.
std::vector<arrow::internal::Executor*> Executors(arrow::internal::ThreadPool* pool) {
  return {nullptr, pool};
}

ExecContext ContextOf(arrow::internal::Executor* executor, int64_t batch_size = 3,
                      MemoryBudget* budget = nullptr) {
  return ExecContext{.pool = budget != nullptr ? static_cast<arrow::MemoryPool*>(budget)
                                               : arrow::default_memory_pool(),
                     .batch_size = batch_size,
                     .executor = executor,
                     .threads = executor == nullptr ? 1 : kThreads,
                     .budget = budget};
}

std::shared_ptr<arrow::RecordBatch> BatchOf(const std::shared_ptr<arrow::Schema>& schema,
                                            arrow::ArrayVector columns) {
  const int64_t rows = columns.front()->length();
  return arrow::RecordBatch::Make(schema, rows, std::move(columns));
}

std::shared_ptr<arrow::Schema> Int64Schema(const std::vector<std::string>& names) {
  arrow::FieldVector fields;
  fields.reserve(names.size());
  for (const std::string& name : names) {
    fields.push_back(arrow::field(name, arrow::int64()));
  }
  return arrow::schema(fields);
}

// ---- rows as text, and the nested-loop reference ----

// A table's rows, each cell as text: "null" for NULL, a VARCHAR in quotes, anything else as Arrow
// prints its scalar.
using Rows = std::vector<std::vector<std::string>>;

std::string CellOf(const arrow::ChunkedArray& column, int64_t row) {
  auto scalar = column.GetScalar(row);
  EXPECT_TRUE(scalar.ok()) << scalar.status().ToString();
  if (!(*scalar)->is_valid) {
    return "null";
  }
  if ((*scalar)->type->id() == arrow::Type::BINARY) {
    return "'" + static_cast<const arrow::BinaryScalar&>(**scalar).value->ToString() + "'";
  }
  return (*scalar)->ToString();
}

Rows RowsOf(const arrow::Table& table) {
  Rows rows(static_cast<std::size_t>(table.num_rows()));
  for (int c = 0; c < table.num_columns(); ++c) {
    for (int64_t r = 0; r < table.num_rows(); ++r) {
      rows[static_cast<std::size_t>(r)].push_back(CellOf(*table.column(c), r));
    }
  }
  return rows;
}

Rows RowsOf(const std::shared_ptr<arrow::RecordBatch>& batch) {
  auto table = arrow::Table::FromRecordBatches({batch});
  EXPECT_TRUE(table.ok()) << table.status().ToString();
  return RowsOf(**table);
}

// The selected rows of `batches`.
Rows RowsOf(const std::shared_ptr<arrow::Schema>& schema, const std::vector<Batch>& batches) {
  arrow::RecordBatchVector selected;
  for (const Batch& batch : batches) {
    auto rows = Materialize(batch, arrow::default_memory_pool());
    EXPECT_TRUE(rows.ok()) << rows.status().ToString();
    selected.push_back(*rows);
  }
  auto table = arrow::Table::FromRecordBatches(schema, selected);
  EXPECT_TRUE(table.ok()) << table.status().ToString();
  return RowsOf(**table);
}

// The rows of every part of `table`, in part order.
Rows RowsOf(const plan::Table& table) {
  std::vector<int> fields(static_cast<std::size_t>(table.schema()->num_fields()));
  std::ranges::iota(fields, 0);
  auto reader = table.Scan(fields, 1024, arrow::default_memory_pool());
  EXPECT_TRUE(reader.ok()) << reader.status().ToString();
  auto read = (*reader)->ToTable();
  EXPECT_TRUE(read.ok()) << read.status().ToString();
  return RowsOf(**read);
}

// Whether the key cells of probe row `p` equal those of build row `b`: NULL never matching, except
// under a key `null_equal` marks (empty: none), where it matches a NULL (ADR 0037's OJ5).
bool KeysMatch(const std::vector<std::string>& p, const std::vector<std::string>& b,
               const std::vector<int>& probe_keys, const std::vector<int>& build_keys,
               const std::vector<bool>& null_equal = {}) {
  for (std::size_t k = 0; k < probe_keys.size(); ++k) {
    const std::string& x = p[static_cast<std::size_t>(probe_keys[k])];
    const std::string& y = b[static_cast<std::size_t>(build_keys[k])];
    if (k < null_equal.size() && null_equal[k] && x == "null" && y == "null") {
      continue;
    }
    if (x == "null" || y == "null" || x != y) {
      return false;
    }
  }
  return true;
}

// Whether some key cell of `row` is NULL.
bool NullKey(const std::vector<std::string>& row, const std::vector<int>& keys) {
  return std::ranges::any_of(
      keys, [&row](int key) { return row[static_cast<std::size_t>(key)] == "null"; });
}

// The inner join of `probe` and `build` on these key columns (equal cells, NULL never matching):
// every probe row in order, each with its matches in build order; a row is the left input's cells,
// then the right input's.
Rows ReferenceJoin(const Rows& probe, const Rows& build, const std::vector<int>& probe_keys,
                   const std::vector<int>& build_keys, BuildSide build_side = BuildSide::kRight) {
  Rows out;
  for (const std::vector<std::string>& p : probe) {
    for (const std::vector<std::string>& b : build) {
      if (!KeysMatch(p, b, probe_keys, build_keys)) {
        continue;
      }
      std::vector<std::string> row = build_side == BuildSide::kLeft ? b : p;
      const std::vector<std::string>& right = build_side == BuildSide::kLeft ? p : b;
      row.insert(row.end(), right.begin(), right.end());
      out.push_back(std::move(row));
    }
  }
  return out;
}

// The rows of `probe` that a semi, anti or null-aware anti join with `build` on these key columns
// keeps, in order: semi those with a match (once), anti those without one; null-aware anti every
// row when `build` is empty, none when a build row has a NULL key, else those without a match and
// without a NULL key.
Rows ReferenceFilter(plan::JoinKind kind, const Rows& probe, const Rows& build,
                     const std::vector<int>& probe_keys, const std::vector<int>& build_keys) {
  const bool null_in_build = std::ranges::any_of(
      build, [&](const std::vector<std::string>& b) { return NullKey(b, build_keys); });
  Rows out;
  for (const std::vector<std::string>& p : probe) {
    const bool matched = std::ranges::any_of(build, [&](const std::vector<std::string>& b) {
      return KeysMatch(p, b, probe_keys, build_keys);
    });
    bool keep = false;
    if (kind == plan::JoinKind::kSemi) {
      keep = matched;
    } else if (kind == plan::JoinKind::kAnti) {
      keep = !matched;
    } else {
      keep = build.empty() || (!null_in_build && !matched && !NullKey(p, probe_keys));
    }
    if (keep) {
      out.push_back(p);
    }
  }
  return out;
}

// Every row of `probe` followed by its null-aware mark over `build` on one key (ADR 0041's decision
// 13): "true" on a match; "false" over an empty build; else "null" where the probe's key is NULL or
// the build holds a NULL key; else "false".
Rows ReferenceMark(const Rows& probe, const Rows& build, int probe_key, int build_key) {
  const bool null_in_build = std::ranges::any_of(
      build, [&](const std::vector<std::string>& b) { return NullKey(b, {build_key}); });
  Rows out;
  for (const std::vector<std::string>& p : probe) {
    const bool matched = std::ranges::any_of(build, [&](const std::vector<std::string>& b) {
      return KeysMatch(p, b, {probe_key}, {build_key});
    });
    std::string mark = "false";
    if (matched) {
      mark = "true";
    } else if (!build.empty() && (null_in_build || NullKey(p, {probe_key}))) {
      mark = "null";
    }
    std::vector<std::string> row = p;
    row.push_back(std::move(mark));
    out.push_back(std::move(row));
  }
  return out;
}

// Every row of `probe` followed by the cells of `row` (the build row of a one-row join).
Rows ReferenceOneRow(const Rows& probe, const std::vector<std::string>& row) {
  Rows out = probe;
  for (std::vector<std::string>& p : out) {
    p.insert(p.end(), row.begin(), row.end());
  }
  return out;
}

// Whether a join's residuals hold for a probe row and a build row: true, false or NULL (nullopt).
using Residual = std::function<std::optional<bool>(const std::vector<std::string>& probe,
                                                   const std::vector<std::string>& build)>;

// The inner, left, semi, anti or mark join of `probe` and `build` (rows of `build_width` cells) on
// these key columns (equal cells, NULL never matching), where a pair matches when `residual` (none:
// always) is true, NULL is not: every probe row in order. Inner and left give each match, the
// probe's cells then the build's, in build order, and left a row without one once with "null"
// build cells; semi gives each row with a match, anti each row without one, and mark each row once
// followed by "true" with a match, else "false" -- never "null" (ADR 0041's SQ8).
Rows ReferenceOf(plan::JoinKind kind, const Rows& probe, const Rows& build,
                 const std::vector<int>& probe_keys, const std::vector<int>& build_keys,
                 std::size_t build_width, const Residual& residual = {},
                 const std::vector<bool>& null_equal = {}) {
  Rows out;
  for (const std::vector<std::string>& p : probe) {
    bool matched = false;
    for (const std::vector<std::string>& b : build) {
      if (!KeysMatch(p, b, probe_keys, build_keys, null_equal) ||
          (residual && residual(p, b) != true)) {
        continue;
      }
      matched = true;
      if (kind == plan::JoinKind::kInner || kind == plan::JoinKind::kLeft) {
        std::vector<std::string> row = p;
        row.insert(row.end(), b.begin(), b.end());
        out.push_back(std::move(row));
      }
    }
    if (kind == plan::JoinKind::kLeft && !matched) {
      std::vector<std::string> row = p;
      row.resize(p.size() + build_width, "null");
      out.push_back(std::move(row));
    }
    if ((kind == plan::JoinKind::kSemi && matched) || (kind == plan::JoinKind::kAnti && !matched)) {
      out.push_back(p);
    }
    if (kind == plan::JoinKind::kMark) {
      std::vector<std::string> row = p;
      row.emplace_back(matched ? "true" : "false");
      out.push_back(std::move(row));
    }
  }
  return out;
}

// The rows of `rows` whose cell `column` is "true".
Rows WhereTrue(const Rows& rows, std::size_t column) {
  Rows out;
  for (const std::vector<std::string>& row : rows) {
    if (row[column] == "true") {
      out.push_back(row);
    }
  }
  return out;
}

// ---- tables, builds and probes ----

// A table of `parts` parts (a batch each, of `rows` rows) with the BIGINT columns <prefix>k
// (key(i)) and <prefix>id (i), where i numbers the rows in part order.
std::shared_ptr<MemoryTable> KeyTable(const std::string& prefix, int64_t parts, int64_t rows,
                                      const std::function<std::optional<int64_t>(int64_t)>& key) {
  const auto schema = Int64Schema({prefix + "k", prefix + "id"});
  arrow::RecordBatchVector batches;
  for (int64_t part = 0; part < parts; ++part) {
    std::vector<std::optional<int64_t>> keys;
    std::vector<std::optional<int64_t>> ids;
    for (int64_t r = 0; r < rows; ++r) {
      const int64_t i = (part * rows) + r;
      keys.push_back(key(i));
      ids.emplace_back(i);
    }
    batches.push_back(BatchOf(schema, {Int64s(keys), Int64s(ids)}));
  }
  return std::make_shared<MemoryTable>(schema, std::move(batches), /*split=*/true);
}

std::shared_ptr<const JoinBuildSpec> SpecOf(std::shared_ptr<arrow::Schema> schema,
                                            std::vector<plan::BoundColumn> keys,
                                            bool keep_null_keys = false,
                                            std::vector<bool> retain = {}) {
  auto spec =
      JoinBuildSpec::Make(std::move(schema), std::move(keys), keep_null_keys, std::move(retain));
  EXPECT_TRUE(spec.ok()) << spec.status().ToString();
  return *spec;
}

std::vector<int> AllFields(const plan::Table& table) {
  std::vector<int> fields(static_cast<std::size_t>(table.schema()->num_fields()));
  std::ranges::iota(fields, 0);
  return fields;
}

// The parts of `table`, scanned.
PartPipeline ScanPipeline(const std::shared_ptr<MemoryTable>& table) {
  return [table,
          fields = AllFields(*table)](int64_t part) -> arrow::Result<std::unique_ptr<Operator>> {
    return std::make_unique<TableScanOperator>(table, fields, part);
  };
}

// The spec of a build of `schema` on these BIGINT keys; keyless for a one-row join and without
// keys (a nested loop, ADR 0040).
std::shared_ptr<const JoinBuildSpec> SpecOf(plan::JoinKind kind,
                                            const std::shared_ptr<arrow::Schema>& schema,
                                            const std::vector<int>& keys) {
  if (kind == plan::JoinKind::kOneRow || keys.empty()) {
    auto spec = JoinBuildSpec::Keyless(schema);
    EXPECT_TRUE(spec.ok()) << spec.status().ToString();
    return *spec;
  }
  std::vector<plan::BoundColumn> columns;
  columns.reserve(keys.size());
  for (const int key : keys) {
    columns.push_back(Column(key, schema->field(key)->name(), LogicalType::kBigInt));
  }
  // A FULL join's build keeps its NULL-key rows, which it emits padded (a right build is the only
  // one that may need to: EmitsUnmatchedBuildRows).
  return SpecOf(schema, std::move(columns), plan::EmitsUnmatchedBuildRows(kind, BuildSide::kRight));
}

// The build of a join of `kind` of `table`'s parts on these keys (BIGINT columns of the table).
std::shared_ptr<JoinBuild> ScanBuild(plan::JoinKind kind, const std::shared_ptr<MemoryTable>& table,
                                     const std::vector<int>& keys, ProfileNode* profile = nullptr) {
  return std::make_shared<JoinBuild>(SpecOf(kind, table->schema(), keys), ScanPipeline(table),
                                     table->num_parts(), std::vector<std::shared_ptr<JoinBuild>>{},
                                     profile, kind);
}

// An inner join's build of `table`'s parts on these keys.
std::shared_ptr<JoinBuild> ScanBuild(const std::shared_ptr<MemoryTable>& table,
                                     const std::vector<int>& keys, ProfileNode* profile = nullptr) {
  return ScanBuild(plan::JoinKind::kInner, table, keys, profile);
}

// The build of a join of `kind` of what `source` returns, on these BIGINT keys.
std::shared_ptr<JoinBuild> DrainedBuild(plan::JoinKind kind, std::unique_ptr<Operator> source,
                                        const std::vector<int>& keys,
                                        ProfileNode* profile = nullptr) {
  auto spec = SpecOf(kind, source->output_schema(), keys);
  return std::make_shared<JoinBuild>(std::move(spec), std::move(source), profile, kind);
}

// An inner join's build of what `source` returns, holding only the columns of `retain` (and its
// keys, which the spec forces). The physical planner derives that set from the plan's column ids;
// a test hands it over directly, since the plans this file builds carry no ids at all.
std::shared_ptr<JoinBuild> PrunedDrainedBuild(std::unique_ptr<Operator> source,
                                              const std::vector<int>& keys,
                                              std::vector<bool> retain,
                                              ProfileNode* profile = nullptr) {
  std::vector<plan::BoundColumn> columns;
  columns.reserve(keys.size());
  for (const int key : keys) {
    columns.push_back(
        Column(key, source->output_schema()->field(key)->name(), LogicalType::kBigInt));
  }
  auto spec = SpecOf(source->output_schema(), std::move(columns), /*keep_null_keys=*/false,
                     std::move(retain));
  return std::make_shared<JoinBuild>(std::move(spec), std::move(source), profile,
                                     plan::JoinKind::kInner);
}

// An inner join's build of what `source` returns, on these BIGINT keys.
std::shared_ptr<JoinBuild> DrainedBuild(std::unique_ptr<Operator> source,
                                        const std::vector<int>& keys,
                                        ProfileNode* profile = nullptr) {
  return DrainedBuild(plan::JoinKind::kInner, std::move(source), keys, profile);
}

std::unique_ptr<HashJoinOperator> MakeJoin(std::unique_ptr<Operator> probe,
                                           std::shared_ptr<JoinBuild> build, std::vector<int> keys,
                                           bool prepares, BuildSide build_side = BuildSide::kRight,
                                           std::vector<plan::ExprPtr> residual = {}) {
  auto join = HashJoinOperator::Make(std::move(probe), std::move(build), std::move(keys),
                                     build_side, std::move(residual), prepares);
  EXPECT_TRUE(join.ok()) << join.status().ToString();
  return join.ok() ? *std::move(join) : nullptr;
}

// The parts of `table`, each scanned and probing `build` on `keys` (columns of the table).
PartPipeline ProbePipeline(const std::shared_ptr<MemoryTable>& table,
                           const std::shared_ptr<JoinBuild>& build, const std::vector<int>& keys,
                           BuildSide build_side = BuildSide::kRight,
                           const std::vector<plan::ExprPtr>& residual = {}) {
  // Init-captures of the const references: non-const copies, which moving the closure moves.
  return [table, fields = AllFields(*table), build, probe_keys = keys, build_side,
          conditions = residual](int64_t part) -> arrow::Result<std::unique_ptr<Operator>> {
    ARROW_ASSIGN_OR_RAISE(
        std::unique_ptr<HashJoinOperator> join,
        HashJoinOperator::Make(std::make_unique<TableScanOperator>(table, fields, part), build,
                               probe_keys, build_side, conditions, /*prepares=*/false));
    return join;
  };
}

// The output schema of `pipeline`'s parts (from a pipeline built, never opened).
std::shared_ptr<arrow::Schema> SchemaOf(const PartPipeline& pipeline) {
  auto sample = pipeline(0);
  EXPECT_TRUE(sample.ok()) << sample.status().ToString();
  return (*sample)->output_schema();
}

// The rows the probe pipeline gives in part order (a part union), with `builds` prepared first.
arrow::Result<std::shared_ptr<arrow::Table>> RunUnion(
    const PartPipeline& pipeline, int64_t parts, std::vector<std::shared_ptr<JoinBuild>> builds,
    const ExecContext& ctx) {
  BuildsFirstOperator op(
      std::make_unique<PartUnionOperator>(pipeline, parts, SchemaOf(pipeline), std::nullopt),
      std::move(builds));
  return Drain(op, ctx);
}

// Every batch of `op` until the end, opened and closed with `ctx`.
arrow::Result<std::vector<Batch>> Batches(Operator& op, ExecContext ctx) {
  ARROW_RETURN_NOT_OK(op.Open(ctx));
  std::vector<Batch> batches;
  while (true) {
    ARROW_ASSIGN_OR_RAISE(Batch batch, op.Next());
    if (batch.end()) {
      break;
    }
    batches.push_back(std::move(batch));
  }
  ARROW_RETURN_NOT_OK(op.Close());
  return batches;
}

// A source over one batch of these columns.
std::unique_ptr<ScriptedSource> SourceOf(const std::shared_ptr<arrow::Schema>& schema,
                                         arrow::ArrayVector columns,
                                         std::shared_ptr<arrow::BooleanArray> selection = nullptr) {
  return std::make_unique<ScriptedSource>(
      schema, std::vector<Batch>{Batch{.data = BatchOf(schema, std::move(columns)),
                                       .selection = std::move(selection)}});
}

// A materialized probe with one possible host-allocation failure, as when a column projection
// constructs the next RecordBatch. Its buffers themselves never need to be materialized again.
class ReadyProbeSource final : public Operator {
 public:
  ReadyProbeSource(std::shared_ptr<arrow::RecordBatch> batch, bool fail_successor)
      : batch_(std::move(batch)), fail_successor_(fail_successor) {}
  const std::shared_ptr<arrow::Schema>& output_schema() const override { return batch_->schema(); }
  std::size_t ReadyBatches(std::size_t limit, int64_t min_rows, int64_t max_rows) const override {
    return batch_->num_rows() >= min_rows && batch_->num_rows() <= max_rows
               ? std::min(limit, kBatches - next_)
               : 0;
  }
  arrow::Status Open(ExecContext& /*ctx*/) override {
    next_ = 0;
    return arrow::Status::OK();
  }
  arrow::Result<Batch> Next() override {
    if (next_ == kBatches) {
      return Batch{};
    }
    if (next_++ == 1 && std::exchange(fail_successor_, false)) {
      throw std::bad_alloc();
    }
    return Batch{.data = batch_, .selection = {}};
  }
  arrow::Status Close() override { return arrow::Status::OK(); }

 private:
  static constexpr std::size_t kBatches = 4;
  std::shared_ptr<arrow::RecordBatch> batch_;
  bool fail_successor_;
  std::size_t next_ = 0;
};

void CheckReadyProbeAllocationFailures(arrow::internal::ThreadPool* pool, plan::JoinKind kind) {
  const auto schema = Int64Schema({"k"});
  constexpr int64_t kRows = 512;
  const auto batch = BatchOf(schema, {Int64s(std::vector<std::optional<int64_t>>(kRows, 1))});
  const auto make_join = [&](bool fail_successor) {
    auto build = DrainedBuild(kind, SourceOf(schema, {Int64s({1})}), {0});
    return MakeJoin(std::make_unique<ReadyProbeSource>(batch, fail_successor), std::move(build),
                    {0}, /*prepares=*/true);
  };

  constexpr int64_t kLimit = int64_t{1024} * 1024;
  std::atomic<bool> used = false;
  MemoryBudget budget(kLimit);
  auto ctx = ContextOf(pool, kRows, &budget);
  ctx.ready_probe_used = &used;
  auto join = make_join(true);
  const auto failed = Drain(*join, ctx);
  ASSERT_TRUE(failed.status().IsOutOfMemory()) << failed.status();
  EXPECT_TRUE(used.load());  // the second input failed before any worker was dispatched
  EXPECT_EQ(budget.bytes_allocated(), 0);
  ctx.ready_probe_used = nullptr;
  const auto recovered = Drain(*join, ctx);
  ASSERT_TRUE(recovered.ok()) << recovered.status();
  EXPECT_EQ((*recovered)->num_rows(), 4 * kRows);

  // No query limit: the backend can still refuse the parent's allocation while output from
  // later batches is live. Calibrate the request to the space available after one serial batch.
  MemoryBudget backend(kLimit);
  MemoryBudget unlimited(std::nullopt, &backend);
  auto parent_ctx = ContextOf(pool, kRows, &unlimited);
  int64_t parent_bytes = 0;
  const auto parent = [&](std::atomic<bool>* token) -> arrow::Status {
    parent_ctx.ready_probe_used = token;
    auto probe = make_join(false);
    ARROW_RETURN_NOT_OK(probe->Open(parent_ctx));
    ARROW_ASSIGN_OR_RAISE(auto first, probe->Next());
    EXPECT_EQ(first.selected_rows(), kRows);
    pool->WaitForIdle();
    if (parent_bytes == 0) {
      parent_bytes = kLimit - backend.bytes_allocated();
    }
    const auto allocated = arrow::AllocateBuffer(parent_bytes, &unlimited);
    ARROW_RETURN_NOT_OK(probe->Close());
    return allocated.status();
  };
  ASSERT_TRUE(parent(nullptr).ok());
  used.store(false);
  EXPECT_TRUE(parent(&used).IsOutOfMemory());
  EXPECT_TRUE(used.load());
  EXPECT_EQ(backend.bytes_allocated(), 0);
  EXPECT_TRUE(parent(nullptr).ok());
}

std::optional<int64_t> MetricOf(const ProfileNode& node, const std::string& name) {
  for (const ProfileMetric& metric : node.metrics()) {
    if (metric.name == name) {
      return metric.value;
    }
  }
  return std::nullopt;
}

int64_t SumMetric(const ProfileNode& node, const std::string& name) {
  int64_t found = MetricOf(node, name).value_or(0);
  for (const auto* child : node.children()) {
    found += SumMetric(*child, name);
  }
  return found;
}

// ---- expressions ----

plan::ExprPtr ColumnAt(int index, LogicalType type) {
  return std::make_shared<const plan::Expr>(
      plan::Expr{.node = plan::ColumnExpr{.index = index}, .type = type, .name = "c"});
}

plan::ExprPtr ConstantOf(int64_t value) {
  return std::make_shared<const plan::Expr>(plan::Expr{
      .node = plan::ConstantExpr{.value = testing::BigInt(value)}, .type = LogicalType::kBigInt});
}

plan::ExprPtr TextOf(std::string value) {
  return std::make_shared<const plan::Expr>(
      plan::Expr{.node = plan::ConstantExpr{.value = plan::Constant{.type = LogicalType::kVarchar,
                                                                    .value = std::move(value)}},
                 .type = LogicalType::kVarchar});
}

plan::ExprPtr Times(plan::ExprPtr left, plan::ExprPtr right) {
  return std::make_shared<const plan::Expr>(plan::Expr{
      .node =
          plan::ArithExpr{
              .op = plan::ArithOp::kMultiply, .left = std::move(left), .right = std::move(right)},
      .type = LogicalType::kBigInt});
}

plan::ExprPtr Minus(plan::ExprPtr left, plan::ExprPtr right) {
  return std::make_shared<const plan::Expr>(plan::Expr{
      .node =
          plan::ArithExpr{
              .op = plan::ArithOp::kSubtract, .left = std::move(left), .right = std::move(right)},
      .type = LogicalType::kBigInt});
}

// `left <op> right` (two operands of `type`), as a WHERE comparison of two columns inside an
// expression.
plan::ExprPtr Comparison(plan::CompareOp op, plan::ExprPtr left, plan::ExprPtr right,
                         LogicalType type = LogicalType::kBigInt) {
  return std::make_shared<const plan::Expr>(plan::Expr{
      .node =
          plan::PredicateExpr{
              .predicate = plan::Predicate{.kind = plan::Predicate::Kind::kCompareColumns,
                                           .column = Column(0, "l", type),
                                           .other = Column(1, "r", type),
                                           .op = op},
              .operands = {std::move(left), std::move(right)}},
      .type = LogicalType::kBoolean});
}

// `operand <op> value` (BIGINT), as a WHERE condition inside an expression.
plan::ExprPtr Condition(plan::CompareOp op, int64_t value, plan::ExprPtr operand) {
  plan::Predicate predicate =
      testing::Compare(Column(0, "o", LogicalType::kBigInt), op, testing::BigInt(value));
  return std::make_shared<const plan::Expr>(plan::Expr{
      .node =
          plan::PredicateExpr{.predicate = std::move(predicate), .operands = {std::move(operand)}},
      .type = LogicalType::kBoolean});
}

// ---- the 1:1 and 1:N paths ----

// A window most of whose rows match nothing gathers only the rows that matched (ADR 0026's C8): the
// batch is as long as its matches, holds no selection, and its probe columns are a copy rather than
// the input's buffers -- which is what the window path above them does not do. The same probe and
// build down both paths answer the same, which is the point of the second batch size: at one row a
// window is all matches or skipped, so it never compacts.
TEST_F(HashJoinTest, AWindowOfMostlyMissesGathersOnlyTheRowsThatMatched) {
  const auto build_schema = arrow::schema(
      {arrow::field("k", arrow::int64()), arrow::field("v", arrow::int64(), /*nullable=*/false)});
  const std::vector<Batch> build_batches = {Batch{
      .data = BatchOf(build_schema, {Int64s({0, 1, 2, 3, 4}), Int64s({100, 101, 102, 103, 104})}),
      .selection = nullptr}};
  const auto probe_schema = arrow::schema(
      {arrow::field("a", arrow::int64()), arrow::field("b", arrow::int64(), /*nullable=*/false)});
  // Sixteen rows, two of which match: a sparse window.
  std::vector<std::optional<int64_t>> probe_keys(16, 50);
  probe_keys[3] = 1;
  probe_keys[11] = 4;
  std::vector<std::optional<int64_t>> probe_values(16);
  for (std::size_t i = 0; i < probe_values.size(); ++i) {
    probe_values[i] = static_cast<int64_t>(i);
  }
  const auto probe = BatchOf(probe_schema, {Int64s(probe_keys), Int64s(probe_values)});
  Rows both;
  for (const int64_t batch_size : {64, 1}) {
    SCOPED_TRACE(batch_size);
    auto join =
        MakeJoin(std::make_unique<ScriptedSource>(
                     probe_schema, std::vector<Batch>{Batch{.data = probe, .selection = nullptr}}),
                 DrainedBuild(std::make_unique<ScriptedSource>(build_schema, build_batches), {0}),
                 {0}, /*prepares=*/true);
    ASSERT_NE(join, nullptr);
    auto batches = Batches(*join, ContextOf(nullptr, batch_size));
    ASSERT_TRUE(batches.ok()) << batches.status().ToString();
    if (batch_size == 64) {  // one window of 16 rows with 2 matches: compacted
      ASSERT_EQ(batches->size(), 1U);
      const Batch& out = batches->front();
      EXPECT_EQ(out.data->num_rows(), 2);  // the matches alone, not the window
      EXPECT_EQ(out.selection, nullptr);   // nothing left to mask off
      EXPECT_NE(out.data->column(0)->data()->buffers[1]->data(),
                probe->column(0)->data()->buffers[1]->data());  // taken, not sliced
    } else {  // a window of one row is wholly matched or skipped, so the window path runs
      ASSERT_EQ(batches->size(), 2U);
      for (const Batch& out : *batches) {
        EXPECT_EQ(out.data->num_rows(), 1);
        EXPECT_EQ(out.selection, nullptr);
      }
    }
    const Rows rows = RowsOf(join->output_schema(), *batches);
    EXPECT_EQ(rows, (Rows{{"1", "3", "1", "101"}, {"4", "11", "4", "104"}}));
    if (both.empty()) {
      both = rows;
    } else {
      EXPECT_EQ(rows, both);  // the two paths answer the same, in the same order
    }
  }
}

TEST_F(HashJoinTest, AnInnerJoinReusesTheAlignedIntegerKeyOnlyForMatchedRows) {
  ProfileNode profile;
  const auto keys = Int64s({1, 2, 1, 9, 2, 1, 2, 1,  // one miss, kept under a mask
                            2, 1, 1, 2, 1, 2, 2, 1,  // all matched, sliced at offset 8
                            1, std::nullopt, 2});    // compacted
  auto build = DrainedBuild(
      SourceOf(Int64Schema({"value", "key"}), {Int64s({20, 10}), Int64s({2, 1})}), {1});
  auto join = MakeJoin(SourceOf(Int64Schema({"probe"}), {keys}), std::move(build), {0},
                       /*prepares=*/true);
  ASSERT_NE(join, nullptr);
  join->set_profile(&profile);
  join->KeepDenseProbe();
  auto batches = Batches(*join, ContextOf(nullptr, 8));
  ASSERT_TRUE(batches.ok()) << batches.status().ToString();
  ASSERT_EQ(batches->size(), 3U);
  EXPECT_EQ(MetricOf(profile, "reused_key_rows"), 10);
  const auto& masked = batches->front();
  ASSERT_EQ(masked.data->num_rows(), 8);
  ASSERT_NE(masked.selection, nullptr);
  EXPECT_FALSE(masked.selection->Value(3));
  EXPECT_FALSE(masked.data->column(0)->IsNull(3));
  EXPECT_TRUE(masked.data->column(2)->IsNull(3));

  for (const Batch& out : std::span(*batches).subspan(1)) {
    EXPECT_EQ(out.selection, nullptr);
    EXPECT_EQ(out.data->column(0)->data()->buffers[1], out.data->column(2)->data()->buffers[1]);
    EXPECT_EQ(out.data->column(0)->offset(), out.data->column(2)->offset());
  }
  EXPECT_EQ((*batches)[1].data->column(2)->offset(), 8);
  EXPECT_TRUE((*batches)[1].data->column(1)->Equals(Int64s({20, 10, 10, 20, 10, 20, 20, 10})));
  EXPECT_EQ(RowsOf(batches->back().data), (Rows{{"1", "10", "1"}, {"2", "20", "2"}}));
}

TEST_F(HashJoinTest, ALeftBuildReusesOnlyOrdinaryIntegerEqualityKeys) {
  const auto schema = Int64Schema({"key"});
  for (const bool null_equal : {false, true}) {
    SCOPED_TRACE(null_equal);
    auto spec = JoinBuildSpec::Make(schema, {Column(0, "key", LogicalType::kBigInt)},
                                    /*keep_null_keys=*/false, {}, {null_equal});
    ASSERT_TRUE(spec.ok()) << spec.status();
    // A wide key range forces the hashed layout. The probe key is its second column.
    auto build =
        std::make_shared<JoinBuild>(*spec, SourceOf(schema, {Int64s({2000, std::nullopt, -5})}),
                                    nullptr, plan::JoinKind::kInner);
    auto probe = SourceOf(Int64Schema({"value", "key"}),
                          {Int64s({1, 2, 3}), Int64s({-5, std::nullopt, 2000})});
    ProfileNode profile;
    auto join =
        MakeJoin(std::move(probe), std::move(build), {1}, /*prepares=*/true, BuildSide::kLeft);
    ASSERT_NE(join, nullptr);
    join->set_profile(&profile);
    auto batches = Batches(*join, ContextOf(nullptr, 8));
    ASSERT_TRUE(batches.ok()) << batches.status();
    ASSERT_EQ(batches->size(), 1U);
    const auto& batch = batches->front().data;
    EXPECT_TRUE(batch->column(0)->Equals(batch->column(2)));
    if (null_equal) {
      EXPECT_TRUE(batch->column(0)->Equals(Int64s({-5, std::nullopt, 2000})));
      EXPECT_FALSE(MetricOf(profile, "reused_key_rows"));
    } else {
      EXPECT_TRUE(batch->column(0)->Equals(Int64s({-5, 2000})));
      EXPECT_EQ(MetricOf(profile, "reused_key_rows"), 2);
    }
  }
}

TEST_F(HashJoinTest, GroupedLookupRejectsAShortProbeKeyBeforeSlicing) {
  auto probe = SourceOf(Int64Schema({"id", "key"}), {Int64s({0, 1}), Int64s({1})});
  auto build =
      DrainedBuild(SourceOf(Int64Schema({"key", "band"}), {Int64s({1, 2}), Int64s({7, 9})}), {0});
  auto join = MakeJoin(std::move(probe), std::move(build), {1}, /*prepares=*/true);
  ASSERT_NE(join, nullptr);
  join->UseGroupedLookup(1);
  auto ctx = ContextOf(nullptr);
  ASSERT_TRUE(join->Open(ctx).ok());
  EXPECT_TRUE(join->Next().status().IsInvalid());
  EXPECT_TRUE(join->Close().ok());
}

TEST_F(HashJoinTest, AProbeMaskCountsIncomingHolesAndCompactsSparseWindows) {
  // Skip the first key. Four-row windows then have four, two, one and zero matches
  // before the short final window. The selection alone makes the third window sparse.
  const auto keys =
      Int64s({99, 1, 2, 1, 2, 2, 1, 9, 1, 1, 2, 1, 2, 9, 9, 9, 9, 1, std::nullopt, 2});
  const auto selected = Bools({true, true, true, true, true, false, true, true, false, true, false,
                               false, true, true, true, true, true, true, true});
  const auto probe = [&] {
    return SourceOf(Int64Schema({"id", "key"}),
                    {Int64s({0, 1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15, 16, 17, 18}),
                     keys->Slice(1, 19)},
                    selected);
  };
  const auto build = [] {
    return PrunedDrainedBuild(
        SourceOf(Int64Schema({"unused", "key"}), {Int64s({10, 20}), Int64s({1, 2})}), {1},
        {false, true});
  };
  ProfileNode profile;
  auto join = MakeJoin(probe(), build(), {1}, /*prepares=*/true);
  ASSERT_NE(join, nullptr);
  join->AllowProbeMask();
  join->set_profile(&profile);
  auto batches = Batches(*join, ContextOf(nullptr, 4));
  ASSERT_TRUE(batches.ok()) << batches.status();
  ASSERT_EQ(batches->size(), 4U);
  EXPECT_EQ(MetricOf(profile, "probe_mask_rows"), 8);
  EXPECT_EQ(MetricOf(profile, "probe_compact_rows"), 1);
  EXPECT_EQ(batches->front().selection, nullptr);
  EXPECT_EQ(batches->front().data->column(1), batches->front().data->column(3));
  const auto& half = (*batches)[1];
  ASSERT_NE(half.selection, nullptr);
  EXPECT_TRUE(half.selection->Equals(Bools({true, false, false, true})));
  EXPECT_TRUE(half.data->column(3)->Equals(Int64s({2, std::nullopt, std::nullopt, 1})));
  EXPECT_EQ(half.data->column(1)->offset(), 5);
  EXPECT_EQ(half.data->column(3)->null_bitmap(), half.selection->values());
  EXPECT_EQ(static_cast<const arrow::Int64Array&>(*half.data->column(3)).raw_values(),
            static_cast<const arrow::Int64Array&>(*half.data->column(1)).raw_values());
  const auto& sparse = (*batches)[2];
  EXPECT_EQ(sparse.selection, nullptr);
  EXPECT_EQ(RowsOf(sparse.data), (Rows{{"9", "2", "null", "2"}}));
  const auto& tail = batches->back();
  ASSERT_NE(tail.selection, nullptr);
  EXPECT_TRUE(tail.selection->Equals(Bools({true, false, true})));
  EXPECT_TRUE(tail.data->column(3)->Equals(Int64s({1, std::nullopt, 2})));
  auto ordinary = MakeJoin(probe(), build(), {1}, /*prepares=*/true);
  ASSERT_NE(ordinary, nullptr);
  auto reference = Batches(*ordinary, ContextOf(nullptr, 4));
  ASSERT_TRUE(reference.ok()) << reference.status();
  EXPECT_EQ(RowsOf(join->output_schema(), *batches), RowsOf(ordinary->output_schema(), *reference));
}

TEST_F(HashJoinTest, AProbeMaskHandlesSignedGapsAcrossBytesAndFallsBackForHashedKeys) {
  const auto schema = arrow::schema({arrow::field("k", arrow::int32())});
  // The run after the first NULL spans two partial bytes and a whole byte. Zero lies
  // inside the direct index but has no entry. Both extremes lie outside it.
  constexpr auto kMin = std::numeric_limits<int32_t>::min();
  constexpr auto kMax = std::numeric_limits<int32_t>::max();
  const auto keys = Int32s({-1, std::nullopt, 1, 0, -1, 1, kMin, 1, 1, -1, -1, 1, 0, 1, -1, 1, kMax,
                            -1, std::nullopt, 1});
  const auto selected = Bools({true, false, true,  false, true, true, false, true, true,  true,
                               true, true,  false, true,  true, true, false, true, false, true});
  for (const bool direct : {true, false}) {
    SCOPED_TRACE(direct);
    auto build =
        std::make_shared<JoinBuild>(SpecOf(schema, {Column(0, "k", LogicalType::kInteger)}),
                                    SourceOf(schema, {Int32s({-1, 1, direct ? 2 : 1'000'000'000})}),
                                    nullptr, plan::JoinKind::kInner);
    ProfileNode profile;
    auto join = MakeJoin(SourceOf(schema, {keys}), std::move(build), {0}, /*prepares=*/true);
    ASSERT_NE(join, nullptr);
    join->AllowProbeMask();
    join->set_profile(&profile);
    auto batches = Batches(*join, ContextOf(nullptr, 32));
    ASSERT_TRUE(batches.ok()) << batches.status();
    ASSERT_EQ(batches->size(), 1U);
    if (direct) {
      EXPECT_EQ(MetricOf(profile, "probe_mask_rows"), selected->true_count());
      ASSERT_NE(batches->front().selection, nullptr);
      EXPECT_TRUE(batches->front().selection->Equals(selected));
    } else {
      EXPECT_FALSE(MetricOf(profile, "probe_mask_rows").has_value());
    }
    const auto output = join->output_schema();
    const auto reference = Batch{.data = BatchOf(output, {keys, keys}), .selection = selected};
    EXPECT_EQ(RowsOf(output, *batches), RowsOf(output, {reference}));
  }
}

TEST_F(HashJoinTest, TupleIdsAreDenseInSelectedProbeOrder) {
  const auto schema =
      arrow::schema({arrow::field("id", arrow::int32()), arrow::field("key", arrow::int32())});
  auto build =
      std::make_shared<JoinBuild>(SpecOf(schema, {Column(1, "key", LogicalType::kInteger)}),
                                  SourceOf(schema, {Int32s({4, 0, 9, 4}), Int32s({-2, 0, 1, 3})}),
                                  nullptr, plan::JoinKind::kInner);
  build->UseTupleIds(0);
  // Skip the leading key. Two empty windows (all masked, then all misses) precede the tail.
  const auto keys = Int32s(
      {99, 1, 3, -2, 0, 1, 2, std::nullopt, -9, 3, 0, -2, 1, 99, -10, std::nullopt, 2, 3, -2, 1});
  const auto selected = Bools({true, false, true, true, true, true, true, false, false, false,
                               false, false, true, true, true, true, true, true, true});
  auto probe = SourceOf(arrow::schema({schema->field(1)}), {keys->Slice(1, 19)}, selected);
  ProfileNode profile;
  auto join = MakeJoin(std::move(probe), std::move(build), {0}, /*prepares=*/true);
  ASSERT_NE(join, nullptr);
  join->set_profile(&profile);
  auto batches = Batches(*join, ContextOf(nullptr, 4));
  ASSERT_TRUE(batches.ok()) << batches.status();
  ASSERT_EQ(batches->size(), 3U);
  EXPECT_EQ(MetricOf(profile, "set_id_rows"), 7);
  for (const Batch& batch : *batches) {
    EXPECT_EQ(batch.selection, nullptr);
    EXPECT_TRUE(batch.data->ValidateFull().ok());
    EXPECT_EQ(batch.data->column(0)->data()->buffers[1], keys->data()->buffers[1]);
    EXPECT_EQ(batch.data->column(2)->type_id(), arrow::Type::INT32);
    EXPECT_EQ(batch.data->column(2)->null_count(), batch.data->num_rows());
  }
  EXPECT_TRUE(batches->front().data->column(1)->Equals(Int32s({9, 4, 0})));
  EXPECT_TRUE((*batches)[1].data->column(1)->Equals(Int32s({9})));
  EXPECT_TRUE(batches->back().data->column(1)->Equals(Int32s({4, 4, 9})));
}

TEST_F(HashJoinTest, TupleIdLookupFallsBackToTheFullJoinOutput) {
  const auto schema =
      arrow::schema({arrow::field("key", arrow::int64()), arrow::field("id", arrow::int32())});
  const auto check = [&](const arrow::ArrayVector& columns, const Rows& expected,
                         bool null_equal = false) {
    auto spec = JoinBuildSpec::Make(schema, {Column(0, "key", LogicalType::kBigInt)},
                                    /*keep_null_keys=*/false, {}, {null_equal});
    ASSERT_TRUE(spec.ok()) << spec.status();
    auto build = std::make_shared<JoinBuild>(*spec, SourceOf(schema, columns), nullptr,
                                             plan::JoinKind::kInner);
    build->UseTupleIds(1);
    ProfileNode profile;
    auto join = MakeJoin(SourceOf(Int64Schema({"probe"}), {Int64s({2, 1})}), std::move(build), {0},
                         /*prepares=*/true);
    ASSERT_NE(join, nullptr);
    join->set_profile(&profile);
    auto batches = Batches(*join, ContextOf(nullptr));
    ASSERT_TRUE(batches.ok()) << batches.status();
    EXPECT_FALSE(MetricOf(profile, "set_id_rows").has_value());
    EXPECT_EQ(RowsOf(join->output_schema(), *batches), expected);
  };
  check({Int64s({2, 2}), Int32s({7, 5})}, {{"2", "2", "7"}, {"2", "2", "5"}});
  check({Int64s({2, 1'000'000}), Int32s({7, 5})}, {{"2", "2", "7"}});
  check({Int64s({2, 1}), Int32s({std::nullopt, 5})}, {{"2", "2", "null"}, {"1", "1", "5"}});
  check({Int64s({2, 1}), Int32s({7, 5})}, {{"2", "2", "7"}, {"1", "1", "5"}},
        /*null_equal=*/true);
}

TEST_F(HashJoinTest, AnInnerJoinChainCarriesDenseProbeSelections) {
  const auto schema =
      arrow::schema({arrow::field("k", arrow::int64()), arrow::field("v", arrow::int64())});
  constexpr int64_t kRows = 32;
  std::vector<std::optional<int64_t>> keys;
  std::vector<std::optional<int64_t>> values;
  std::vector<std::optional<bool>> selected;
  for (int64_t i = 0; i < kRows; ++i) {
    keys.push_back(i == 7 ? std::nullopt : std::optional<int64_t>(i));
    values.emplace_back(i + 100);
    selected.emplace_back(i != 4);
  }
  auto probe = std::make_unique<ScriptedSource>(
      schema, std::vector<Batch>{Batch{.data = BatchOf(schema, {Int64s(keys), Int64s(values)}),
                                       .selection = Bools(selected)}});
  const auto build = [&](int64_t missing, int64_t base) {
    std::vector<std::optional<int64_t>> build_keys;
    std::vector<std::optional<int64_t>> build_values;
    for (int64_t i = 0; i < kRows; ++i) {
      if (i != missing) {
        build_keys.emplace_back(i);
        build_values.emplace_back(i + base);
      }
    }
    return DrainedBuild(SourceOf(schema, {Int64s(build_keys), Int64s(build_values)}), {0});
  };
  ProfileNode first_profile;
  auto first = MakeJoin(std::move(probe), build(9, 200), {0}, /*prepares=*/true);
  ASSERT_NE(first, nullptr);
  first->KeepDenseProbe();
  first->set_profile(&first_profile);
  auto second = MakeJoin(std::move(first), build(20, 300), {0}, /*prepares=*/true);
  ASSERT_NE(second, nullptr);
  auto batches = Batches(*second, ContextOf(nullptr, kRows));
  ASSERT_TRUE(batches.ok()) << batches.status().ToString();
  EXPECT_EQ(MetricOf(first_profile, "masked_window_rows"), kRows);

  Rows expected;
  for (int64_t i = 0; i < kRows; ++i) {
    if (i == 4 || i == 7 || i == 9 || i == 20) {
      continue;
    }
    const std::string key = std::to_string(i);
    expected.push_back(
        {key, std::to_string(i + 100), key, std::to_string(i + 200), key, std::to_string(i + 300)});
  }
  EXPECT_EQ(RowsOf(second->output_schema(), *batches), expected);
}

TEST_F(HashJoinTest, DimensionIndexAllocationFailureRetriesOnlyTheUniquenessCheck) {
  // In this serial build verification runs between finishing the table and gathering its
  // columns. Refuse either the column pointers or the slots, then allow the general check.
  class RefuseIndex final : public arrow::ProxyMemoryPool {
   public:
    RefuseIndex(MemoryBudget& budget, const JoinBuild& build, int fail_at, bool throws)
        : arrow::ProxyMemoryPool(&budget), build_(build), fail_at_(fail_at), throws_(throws) {}

    arrow::Status Allocate(int64_t bytes, int64_t alignment, std::uint8_t** out) override {
      ARROW_RETURN_NOT_OK(Check(bytes));
      return ProxyMemoryPool::Allocate(bytes, alignment, out);
    }

    arrow::Status Reallocate(int64_t old_size, int64_t new_size, int64_t alignment,
                             std::uint8_t** ptr) override {
      ARROW_RETURN_NOT_OK(Check(new_size));
      return ProxyMemoryPool::Reallocate(old_size, new_size, alignment, ptr);
    }

    [[nodiscard]] bool refused() const { return attempts_ >= fail_at_; }

   private:
    arrow::Status Check(int64_t bytes) {
      if (bytes > 0 && build_.table() && !build_.columns() && ++attempts_ == fail_at_) {
        if (throws_) {
          throw std::bad_alloc();
        }
        return arrow::Status::OutOfMemory("dimension index allocation");
      }
      return arrow::Status::OK();
    }

    const JoinBuild& build_;
    int fail_at_;
    bool throws_;
    int attempts_ = 0;
  };

  const auto schema =
      arrow::schema({arrow::field("id", arrow::int64()), arrow::field("code", arrow::binary())});
  const auto spec = SpecOf(plan::JoinKind::kInner, schema, {0});
  for (const int fail_at : {1, 2}) {
    for (const bool throws : {false, true}) {
      for (const bool duplicate : {false, true}) {
        SCOPED_TRACE(
            std::format("allocation {}, throws {}, duplicate {}", fail_at, throws, duplicate));
        MemoryBudget budget(std::nullopt);
        ProfileNode profile(true);
        auto source = SourceOf(schema, {Int64s({1, 2}), Strings({"a", duplicate ? "a" : "b"})});
        JoinBuild build(spec, std::move(source), &profile, plan::JoinKind::kInner,
                        /*verify_dimension_business_field=*/1);
        RefuseIndex pool(budget, build, fail_at, throws);
        ExecContext ctx{.pool = &pool, .budget = &budget};
        const auto status = build.Prepare(ctx);
        EXPECT_TRUE(pool.refused());
        EXPECT_TRUE(HasChoice(profile, "key_table"));
        EXPECT_FALSE(MetricOf(profile, "dimension_key_index").has_value());
        EXPECT_TRUE(duplicate ? status.IsInvalid() : status.ok()) << status;
        EXPECT_EQ(build.table() != nullptr, !duplicate);
        build.Release();
        EXPECT_EQ(pool.bytes_allocated(), 0);
        EXPECT_EQ(budget.bytes_allocated(), 0);
      }
    }
  }
}

// A build of unique keys: each window of at most batch_size rows of a probe batch comes out as long
// as its matches and without a selection, the build's column never NULL (a row the probe batch does
// not select matches nothing, and a window without a match is skipped). A window every row of which
// matched is a slice of the probe -- its buffers, at an offset; one with a miss in it is compacted
// instead, so its probe columns are a copy of the rows that matched (ADR 0026's C8).
// The columns the builds below a node did not have to hold, summed: `hash_join.cc` records
// `cols_dropped` on each HashBuild node.
int64_t DroppedColumnsIn(const ProfileNode& node) {
  int64_t found = 0;
  for (const ProfileMetric& metric : node.metrics()) {
    if (metric.name == "cols_dropped") {
      found += metric.value;
    }
  }
  for (const ProfileNode* child : node.children()) {
    found += DroppedColumnsIn(*child);
  }
  return found;
}

// A build holds only the columns something above the join reads (ADR 0026's C8a). The set comes
// from the plan -- `JoinNode::needed_above`, which Prune records -- but it reaches the build as a
// per-field flag on the spec, so this drives it directly and needs no column ids.
//
// What this covers that the `.slt` cases cannot: that the dropped column is a NullArray in the
// retained chunk rather than absent, that the key beside it still gathers, and that the join's
// output presents the dropped field with its declared type. A sliced input batch too, since the
// narrowed branch indexes the batch itself where the whole-batch branch let `Take` do it.
TEST_F(HashJoinTest, APrunedBuildHoldsNullsForWhatNothingReadsAndGathersTheRest) {
  const auto build_schema =
      arrow::schema({arrow::field("k", arrow::int64()), arrow::field("kept", arrow::int64()),
                     arrow::field("dropped", arrow::int64())});
  // Two batches, the second sliced, so both the whole and the offset case run.
  const auto whole =
      BatchOf(build_schema, {Int64s({0, 1, 2}), Int64s({10, 11, 12}), Int64s({90, 91, 92})});
  const auto sliced = BatchOf(
      build_schema, {Int64s({7, 3, 4, 5}), Int64s({17, 13, 14, 15}), Int64s({97, 93, 94, 95})});
  const std::vector<Batch> build_batches = {Batch{.data = whole, .selection = nullptr},
                                            Batch{.data = sliced->Slice(1), .selection = nullptr}};
  const auto probe_schema = arrow::schema({arrow::field("a", arrow::int64())});
  const auto probe = BatchOf(probe_schema, {Int64s({0, 1, 2, 3, 4, 5, 99})});
  const std::vector<bool> retain = {true, true, false};  // k, kept; not `dropped`
  ProfileNode profile;
  auto join =
      MakeJoin(std::make_unique<ScriptedSource>(
                   probe_schema, std::vector<Batch>{Batch{.data = probe, .selection = nullptr}}),
               PrunedDrainedBuild(std::make_unique<ScriptedSource>(build_schema, build_batches),
                                  {0}, retain, &profile),
               {0}, /*prepares=*/true);
  ASSERT_NE(join, nullptr);
  auto batches = Batches(*join, ContextOf(nullptr, 64));
  ASSERT_TRUE(batches.ok()) << batches.status().ToString();
  EXPECT_EQ(DroppedColumnsIn(profile), 1) << "one column the build did not have to hold";
  // The output keeps the field and its type: the join's contract is unchanged, and nothing above
  // reads it, which is the whole reason NULLs there are sound.
  ASSERT_EQ(join->output_schema()->num_fields(), 4);
  EXPECT_TRUE(join->output_schema()->field(3)->type()->Equals(arrow::int64()));
  int64_t rows = 0;
  for (const Batch& batch : *batches) {
    rows += batch.data->num_rows();
    const auto& kept = static_cast<const arrow::Int64Array&>(*batch.data->column(2));
    const auto& dropped = static_cast<const arrow::Int64Array&>(*batch.data->column(3));
    const auto& key = static_cast<const arrow::Int64Array&>(*batch.data->column(1));
    for (int64_t r = 0; r < batch.data->num_rows(); ++r) {
      // The key and the retained column still carry their values, paired as they were.
      ASSERT_FALSE(key.IsNull(r));
      ASSERT_FALSE(kept.IsNull(r)) << "a retained column must still gather";
      EXPECT_EQ(kept.Value(r), key.Value(r) + 10);
      EXPECT_TRUE(dropped.IsNull(r)) << "a dropped column gathers as NULL";
    }
  }
  EXPECT_EQ(rows, 6) << "probe keys 0 to 5 match; 99 does not";
}

// A nested loop's keyless build (ADR 0040) drops what nothing reads too, as a keyed build does:
// every probe row meets every build row, the retained columns gathered and the dropped one NULL.
// Its batches go in without hashes: one whose rows are all selected as it is (a slice here, at an
// offset), one with a selection taken.
TEST_F(HashJoinTest, ANestedLoopsBuildHoldsOnlyWhatIsRead) {
  const auto build_schema =
      arrow::schema({arrow::field("k", arrow::int64()), arrow::field("kept", arrow::int64()),
                     arrow::field("dropped", arrow::int64())});
  const auto whole =
      BatchOf(build_schema, {Int64s({7, 0, 1}), Int64s({17, 10, 11}), Int64s({97, 90, 91})});
  const auto selected = BatchOf(build_schema, {Int64s({2, 8}), Int64s({12, 18}), Int64s({92, 98})});
  const std::vector<Batch> build_batches = {
      Batch{.data = whole->Slice(1), .selection = nullptr},
      Batch{.data = selected, .selection = Bools({true, false})}};
  const auto probe_schema = arrow::schema({arrow::field("a", arrow::int64())});
  const auto probe = BatchOf(probe_schema, {Int64s({5, 6, std::nullopt, 8})});
  auto spec = JoinBuildSpec::Keyless(build_schema, {true, true, false});
  ASSERT_TRUE(spec.ok()) << spec.status().ToString();
  for (const int64_t batch_size : {1, 5, 64}) {
    SCOPED_TRACE(batch_size);
    ProfileNode profile;
    auto build = std::make_shared<JoinBuild>(
        *spec, std::make_unique<ScriptedSource>(build_schema, build_batches), &profile,
        plan::JoinKind::kInner);
    auto join =
        MakeJoin(std::make_unique<ScriptedSource>(
                     probe_schema, std::vector<Batch>{Batch{.data = probe, .selection = nullptr}}),
                 build, {}, /*prepares=*/true);
    ASSERT_NE(join, nullptr);
    ExecContext ctx = ContextOf(nullptr, batch_size);
    auto result = Drain(*join, ctx);
    ASSERT_TRUE(result.ok()) << result.status().ToString();
    const Rows rows = RowsOf(**result);
    ASSERT_EQ(rows.size(), 12U) << "every probe row with every build row, a NULL one included";
    for (const std::vector<std::string>& row : rows) {
      EXPECT_LT(std::stoll(row.at(1)), 3) << "a row the slice or the selection leaves out";
      EXPECT_EQ(std::stoll(row.at(2)), std::stoll(row.at(1)) + 10) << "a retained column gathers";
      EXPECT_EQ(row.at(3), "null") << "a dropped column gathers as NULL";
    }
    EXPECT_EQ(DroppedColumnsIn(profile), 1) << "one column the build did not have to hold";
  }
}

TEST_F(HashJoinTest, OneToOnePathKeepsTheProbeColumnsOfAWhollyMatchedWindow) {
  // The build's and the probe's second columns are not nullable: the join's build column is.
  const auto build_schema = arrow::schema(
      {arrow::field("k", arrow::int64()), arrow::field("v", arrow::int64(), /*nullable=*/false)});
  const std::vector<Batch> build_batches = {
      Batch{.data =
                BatchOf(build_schema, {Int64s({0, 1, 2, 3, 4}), Int64s({100, 101, 102, 103, 104})}),
            .selection = nullptr},
      Batch{.data =
                BatchOf(build_schema, {Int64s({5, 6, 7, 8, 9}), Int64s({105, 106, 107, 108, 109})}),
            .selection = nullptr}};
  const auto probe_schema = arrow::schema(
      {arrow::field("a", arrow::int64()), arrow::field("b", arrow::int64(), /*nullable=*/false)});
  const std::vector<std::optional<int64_t>> probe_keys = {1, 20, 3, std::nullopt, 5, 6, 30, 7};
  const auto probe = BatchOf(probe_schema, {Int64s(probe_keys), Int64s({0, 1, 2, 3, 4, 5, 6, 7})});
  const auto selection = Bools({true, true, false, true, true, true, true, true});
  const std::vector<bool> matched = {true, false, false, false, true, true, false, true};
  for (const int64_t batch_size : {1, 3, 64}) {
    SCOPED_TRACE(batch_size);
    auto join = MakeJoin(
        std::make_unique<ScriptedSource>(
            probe_schema, std::vector<Batch>{Batch{.data = probe, .selection = selection}}),
        DrainedBuild(std::make_unique<ScriptedSource>(build_schema, build_batches), {0}), {0},
        /*prepares=*/true);
    ASSERT_NE(join, nullptr);
    EXPECT_FALSE(join->output_schema()->field(1)->nullable());  // the probe's, as it is
    EXPECT_TRUE(join->output_schema()->field(3)->nullable());   // the build's
    auto batches = Batches(*join, ContextOf(nullptr, batch_size));
    ASSERT_TRUE(batches.ok()) << batches.status().ToString();
    std::size_t next = 0;
    for (int64_t begin = 0; begin < probe->num_rows(); begin += batch_size) {
      const int64_t rows = std::min(batch_size, probe->num_rows() - begin);
      int64_t hits = 0;
      for (int64_t i = begin; i < begin + rows; ++i) {
        hits += matched[static_cast<std::size_t>(i)] ? 1 : 0;
      }
      if (hits == 0) {
        continue;  // skipped
      }
      ASSERT_LT(next, batches->size());
      const Batch& out = (*batches)[next++];
      // The probe rows of this window that matched, in order: what the output holds, either way.
      std::vector<std::size_t> kept;
      for (int64_t i = begin; i < begin + rows; ++i) {
        if (matched[static_cast<std::size_t>(i)]) {
          kept.push_back(static_cast<std::size_t>(i));
        }
      }
      ASSERT_EQ(out.data->num_rows(), static_cast<int64_t>(kept.size()));
      EXPECT_EQ(out.selection, nullptr);  // as long as its matches: nothing to mask off
      for (int c = 0; c < 2; ++c) {
        const bool sliced = out.data->column(c)->data()->buffers[1]->data() ==
                            probe->column(c)->data()->buffers[1]->data();
        EXPECT_EQ(sliced, hits == rows) << c;  // the probe's own buffers only when none missed
        if (sliced) {
          EXPECT_EQ(out.data->column(c)->offset(), begin) << c;
        }
      }
      const auto& row_of = static_cast<const arrow::Int64Array&>(*out.data->column(1));
      const auto& values = static_cast<const arrow::Int64Array&>(*out.data->column(3));
      for (std::size_t i = 0; i < kept.size(); ++i) {
        const auto at = static_cast<int64_t>(i);
        EXPECT_EQ(row_of.Value(at), static_cast<int64_t>(kept[i])) << i;
        EXPECT_FALSE(values.IsNull(at)) << i;
        EXPECT_EQ(values.Value(at), 100 + probe_keys[kept[i]].value_or(-1000)) << i;
      }
    }
    EXPECT_EQ(next, batches->size());
  }
}

// A key repeated 10 times across two build parts: a probe row's matches fan out across output
// batches of at most batch_size rows, in probe order, each row's matches in the build's (part,
// row) order; without a selection. The same on one thread and on the pool.
TEST_F(HashJoinTest, FanOutContinuesAcrossBatches) {
  const auto pool = MakeThreadPool();
  // Key 7 for rows 0-6 and 8-10 (6 in part 0, 4 in part 1), 8 for row 7, 9 for row 11.
  const auto build_table = KeyTable("b", 2, 6, [](int64_t i) -> std::optional<int64_t> {
    if (i == 7) {
      return 8;
    }
    return i == 11 ? 9 : 7;
  });
  const auto probe_schema = Int64Schema({"pk", "pid"});
  const arrow::ArrayVector probe_columns = {Int64s({7, std::nullopt, 8, 7}), Int64s({0, 1, 2, 3})};
  const Rows expected =
      ReferenceJoin(RowsOf(BatchOf(probe_schema, probe_columns)), RowsOf(*build_table), {0}, {0});
  ASSERT_EQ(expected.size(), 21U);
  for (arrow::internal::Executor* executor : Executors(pool.get())) {
    ProfileNode profile;
    auto join = MakeJoin(SourceOf(probe_schema, probe_columns), ScanBuild(build_table, {0}), {0},
                         /*prepares=*/true);
    ASSERT_NE(join, nullptr);
    join->set_profile(&profile);
    auto batches = Batches(*join, ContextOf(executor, 3));
    ASSERT_TRUE(batches.ok()) << batches.status().ToString();
    EXPECT_EQ(MetricOf(profile, "reused_key_rows"), 21);
    for (const Batch& batch : *batches) {
      EXPECT_LE(batch.data->num_rows(), 3);
      EXPECT_EQ(batch.selection, nullptr);
      EXPECT_EQ(batch.data->column(0)->data()->buffers[1],
                batch.data->column(2)->data()->buffers[1]);
    }
    EXPECT_EQ(batches->size(), 7U);
    EXPECT_EQ(RowsOf(join->output_schema(), *batches), expected);
  }
}

TEST_F(HashJoinTest, ALeftBuildReusesTheExpandedProbeKeyForDuplicateMatches) {
  const auto schema = Int64Schema({"key", "value"});
  for (const bool null_equal : {false, true}) {
    SCOPED_TRACE(null_equal);
    auto spec = JoinBuildSpec::Make(schema, {Column(0, "key", LogicalType::kBigInt)},
                                    /*keep_null_keys=*/false, {}, {null_equal});
    ASSERT_TRUE(spec.ok()) << spec.status();
    auto build = std::make_shared<JoinBuild>(
        *spec, SourceOf(schema, {Int64s({2000, -5, 2000, std::nullopt}), Int64s({10, 11, 12, 13})}),
        nullptr, plan::JoinKind::kInner);
    auto probe = SourceOf(Int64Schema({"id", "key"}),
                          {Int64s({1, 2, 3, 4, 5}), Int64s({2000, -5, std::nullopt, 0, 2000})});
    ProfileNode profile;
    auto join =
        MakeJoin(std::move(probe), std::move(build), {1}, /*prepares=*/true, BuildSide::kLeft);
    ASSERT_NE(join, nullptr);
    join->set_profile(&profile);
    // With ordinary equality the last probe row's matches straddle the batch boundary.
    auto batches = Batches(*join, ContextOf(nullptr, 4));
    ASSERT_TRUE(batches.ok()) << batches.status();
    ASSERT_EQ(batches->size(), 2U);
    Rows expected = {
        {"2000", "10", "1", "2000"}, {"2000", "12", "1", "2000"}, {"-5", "11", "2", "-5"}};
    if (null_equal) {
      expected.push_back({"null", "13", "3", "null"});
      EXPECT_FALSE(MetricOf(profile, "reused_key_rows"));
    } else {
      EXPECT_EQ(MetricOf(profile, "reused_key_rows"), 5);
      for (const Batch& batch : *batches) {
        EXPECT_EQ(batch.data->column(0)->data()->buffers[1],
                  batch.data->column(3)->data()->buffers[1]);
      }
    }
    expected.push_back({"2000", "10", "5", "2000"});
    expected.push_back({"2000", "12", "5", "2000"});
    EXPECT_EQ(RowsOf(join->output_schema(), *batches), expected);
  }
}

// A NULL in either key column, on either side, never matches, on both paths. A build whose rows all
// have a NULL key holds no row (counted in null_keys): its probe input is never opened.
TEST_F(HashJoinTest, NullKeysNeverMatch) {
  const auto build_schema = Int64Schema({"k1", "k2", "id"});
  const auto probe_schema = Int64Schema({"a1", "a2", "pid"});
  const std::optional<int64_t> null;
  const arrow::ArrayVector probe = {Int64s({1, 1, null, null, 2}), Int64s({1, null, 1, null, 2}),
                                    Int64s({0, 1, 2, 3, 4})};
  for (const bool repeated : {false, true}) {
    SCOPED_TRACE(repeated ? "1:N" : "1:1");
    arrow::ArrayVector build = {Int64s({1, 1, null, null, 2}), Int64s({1, null, 1, null, 2}),
                                Int64s({10, 11, 12, 13, 14})};
    if (repeated) {
      build = {Int64s({1, 1, null, null, 2, 2}), Int64s({1, null, 1, null, 2, 2}),
               Int64s({10, 11, 12, 13, 14, 15})};
    }
    const Rows expected = ReferenceJoin(RowsOf(BatchOf(probe_schema, probe)),
                                        RowsOf(BatchOf(build_schema, build)), {0, 1}, {0, 1});
    ASSERT_EQ(expected.size(), repeated ? 3U : 2U);
    auto join = MakeJoin(SourceOf(probe_schema, probe),
                         DrainedBuild(SourceOf(build_schema, build), {0, 1}), {0, 1},
                         /*prepares=*/true);
    ASSERT_NE(join, nullptr);
    ExecContext ctx = ContextOf(nullptr);
    auto result = Drain(*join, ctx);
    ASSERT_TRUE(result.ok()) << result.status().ToString();
    EXPECT_EQ(RowsOf(**result), expected);
  }
  // Only NULL keys.
  ProfileNode profile;
  auto build = DrainedBuild(SourceOf(build_schema, {Int64s({1, null, null}),
                                                    Int64s({null, 2, null}), Int64s({10, 11, 12})}),
                            {0, 1}, &profile);
  auto source = SourceOf(probe_schema, probe);
  const ScriptedSource& probed = *source;
  auto join = MakeJoin(std::move(source), build, {0, 1}, /*prepares=*/true);
  ASSERT_NE(join, nullptr);
  ExecContext ctx = ContextOf(nullptr);
  auto result = Drain(*join, ctx);
  ASSERT_TRUE(result.ok()) << result.status().ToString();
  EXPECT_EQ((*result)->num_rows(), 0);
  EXPECT_EQ(probed.opens(), 0);
  EXPECT_EQ(MetricOf(profile, "null_keys"), 3);
  EXPECT_EQ(profile.rows(), 0);
}

// Keys of two columns: (BIGINT, VARCHAR), where '' is not NULL and 'XL ' is not 'XL', and
// (INTEGER, DATE), with unique and repeated keys.
TEST_F(HashJoinTest, MultiColumnKeys) {
  const std::optional<std::string> no_text;
  {
    const auto build_schema =
        arrow::schema({arrow::field("k", arrow::int64()), arrow::field("s", arrow::binary()),
                       arrow::field("id", arrow::int64())});
    const auto probe_schema =
        arrow::schema({arrow::field("a", arrow::int64()), arrow::field("t", arrow::binary()),
                       arrow::field("pid", arrow::int64())});
    const arrow::ArrayVector build = {Int64s({1, 1, 1, 2, 2}),
                                      Strings({"XL", "", no_text, "XL ", "XL"}),
                                      Int64s({10, 11, 12, 13, 14})};
    const arrow::ArrayVector probe = {Int64s({1, 1, 1, 2, 2, 3}),
                                      Strings({"XL", "", no_text, "XL", "XL ", "XL"}),
                                      Int64s({0, 1, 2, 3, 4, 5})};
    const Rows expected = ReferenceJoin(RowsOf(BatchOf(probe_schema, probe)),
                                        RowsOf(BatchOf(build_schema, build)), {0, 1}, {0, 1});
    ASSERT_EQ(expected.size(), 4U);
    auto spec = SpecOf(build_schema, {Column(0, "k", LogicalType::kBigInt),
                                      Column(1, "s", LogicalType::kVarchar)});
    auto join = MakeJoin(SourceOf(probe_schema, probe),
                         std::make_shared<JoinBuild>(spec, SourceOf(build_schema, build), nullptr,
                                                     plan::JoinKind::kInner),
                         {0, 1}, /*prepares=*/true);
    ASSERT_NE(join, nullptr);
    ExecContext ctx = ContextOf(nullptr);
    auto result = Drain(*join, ctx);
    ASSERT_TRUE(result.ok()) << result.status().ToString();
    EXPECT_EQ(RowsOf(**result), expected);
  }
  {
    const auto build_schema =
        arrow::schema({arrow::field("k", arrow::int32()), arrow::field("d", arrow::date32()),
                       arrow::field("id", arrow::int64())});
    const auto probe_schema =
        arrow::schema({arrow::field("a", arrow::int32()), arrow::field("e", arrow::date32()),
                       arrow::field("pid", arrow::int64())});
    const arrow::ArrayVector build = {Int32s({1, 1, 2, 2}), Dates({19000, 19001, 19000, 19000}),
                                      Int64s({10, 11, 12, 13})};
    const arrow::ArrayVector probe = {Int32s({1, 2, 2, std::nullopt}),
                                      Dates({19001, 19000, 19001, 19000}), Int64s({0, 1, 2, 3})};
    const Rows expected = ReferenceJoin(RowsOf(BatchOf(probe_schema, probe)),
                                        RowsOf(BatchOf(build_schema, build)), {0, 1}, {0, 1});
    ASSERT_EQ(expected.size(), 3U);
    auto spec = SpecOf(build_schema,
                       {Column(0, "k", LogicalType::kInteger), Column(1, "d", LogicalType::kDate)});
    auto join = MakeJoin(SourceOf(probe_schema, probe),
                         std::make_shared<JoinBuild>(spec, SourceOf(build_schema, build), nullptr,
                                                     plan::JoinKind::kInner),
                         {0, 1}, /*prepares=*/true);
    ASSERT_NE(join, nullptr);
    ExecContext ctx = ContextOf(nullptr);
    auto result = Drain(*join, ctx);
    ASSERT_TRUE(result.ok()) << result.status().ToString();
    EXPECT_EQ(RowsOf(**result), expected);
  }
}

// A BOOLEAN build column on the 1:1 path, where an inner join emits the rows that matched
// and a left join pads the rest with NULL, and on the 1:N path. A NULL in the build's own
// data survives either way.
TEST_F(HashJoinTest, BooleanPayloadOnBothPaths) {
  const auto build_schema =
      arrow::schema({arrow::field("k", arrow::int64()), arrow::field("flag", arrow::boolean())});
  const auto probe_schema = Int64Schema({"a"});
  const std::optional<bool> no_flag;
  const arrow::ArrayVector flagged = {Int64s({1, 2, 3, 4}), Bools({true, no_flag, false, true})};
  for (const plan::JoinKind kind : {plan::JoinKind::kInner, plan::JoinKind::kLeft}) {
    SCOPED_TRACE(plan::ToString(kind));
    auto join = MakeJoin(SourceOf(probe_schema, {Int64s({1, 9, 2, 3, 9, 9, 4})}),
                         DrainedBuild(kind, SourceOf(build_schema, flagged), {0}), {0},
                         /*prepares=*/true);
    ASSERT_NE(join, nullptr);
    ExecContext ctx = ContextOf(nullptr, 64);
    auto result = Drain(*join, ctx);
    ASSERT_TRUE(result.ok()) << result.status().ToString();
    // Keys 1, 2, 3 and 4 match; the three 9s do not. The inner join drops them, the left join keeps
    // them with a NULL build side. Key 2's flag is NULL in the build itself.
    const Rows matched_rows = {
        {"1", "1", "true"}, {"2", "2", "null"}, {"3", "3", "false"}, {"4", "4", "true"}};
    Rows expected;
    if (kind == plan::JoinKind::kInner) {
      expected = matched_rows;
    } else {
      expected = {{"1", "1", "true"},  {"9", "null", "null"}, {"2", "2", "null"},
                  {"3", "3", "false"}, {"9", "null", "null"}, {"9", "null", "null"},
                  {"4", "4", "true"}};
    }
    EXPECT_EQ(RowsOf(**result), expected);
  }
  {
    const arrow::ArrayVector build = {Int64s({1, 1, 2, 1, 2}),
                                      Bools({true, no_flag, false, false, true})};
    const arrow::ArrayVector probe = {Int64s({2, 1, 3})};
    const Rows expected = ReferenceJoin(RowsOf(BatchOf(probe_schema, probe)),
                                        RowsOf(BatchOf(build_schema, build)), {0}, {0});
    auto join = MakeJoin(SourceOf(probe_schema, probe),
                         DrainedBuild(SourceOf(build_schema, build), {0}), {0}, /*prepares=*/true);
    ASSERT_NE(join, nullptr);
    ExecContext ctx = ContextOf(nullptr, 2);
    auto result = Drain(*join, ctx);
    ASSERT_TRUE(result.ok()) << result.status().ToString();
    EXPECT_EQ(RowsOf(**result), expected);
  }
}

// A build on the left: its columns come first, and residuals read the join's output in that
// order.
TEST_F(HashJoinTest, BuildOnTheLeftPutsItsColumnsFirst) {
  const auto probe_table = KeyTable("p", 4, 3, [](int64_t i) { return i % 7; });
  // Repeated build keys (the 1:N path), then unique ones (the 1:1 path).
  for (const bool unique : {false, true}) {
    SCOPED_TRACE(unique ? "1:1" : "1:N");
    const auto build_table =
        KeyTable("b", 3, 4, [unique](int64_t i) { return unique ? i : i % 5; });
    const Rows all =
        ReferenceJoin(RowsOf(*probe_table), RowsOf(*build_table), {0}, {0}, BuildSide::kLeft);
    // The build's id (column 1) below 6.
    Rows expected;
    for (const std::vector<std::string>& row : all) {
      if (std::stoll(row[1]) < 6) {
        expected.push_back(row);
      }
    }
    ASSERT_FALSE(expected.empty());
    ASSERT_LT(expected.size(), all.size());
    const auto build = ScanBuild(build_table, {0});
    for (const bool residual : {false, true}) {
      const PartPipeline pipeline =
          ProbePipeline(probe_table, build, {0}, BuildSide::kLeft,
                        residual ? std::vector<plan::ExprPtr>{Condition(
                                       plan::CompareOp::kLt, 6, ColumnAt(1, LogicalType::kBigInt))}
                                 : std::vector<plan::ExprPtr>{});
      const auto schema = SchemaOf(pipeline);
      EXPECT_EQ(schema->field(0)->name(), "bk");
      EXPECT_EQ(schema->field(2)->name(), "pk");
      EXPECT_TRUE(schema->field(0)->nullable());
      auto result = RunUnion(pipeline, probe_table->num_parts(), {build}, ContextOf(nullptr));
      ASSERT_TRUE(result.ok()) << result.status().ToString();
      EXPECT_EQ(RowsOf(**result), residual ? expected : all);
    }
  }
}

// ---- residuals ----

// Residuals keep the rows where every one is true (FALSE and NULL drop a row), on both paths. Each
// is evaluated only on the rows the ones before it kept: an overflow after a narrowing condition
// raises nothing, as in DuckDB; it is an error when no condition comes first. A probe row without a
// match never meets a residual.
TEST_F(HashJoinTest, ResidualsKeepRowsWhereEveryConditionIsTrue) {
  const auto build_schema = Int64Schema({"k", "v"});
  const auto probe_schema =
      arrow::schema({arrow::field("a", arrow::int64()), arrow::field("b", arrow::int64()),
                     arrow::field("p", arrow::boolean())});
  const std::optional<bool> unknown;
  // Rows 6 and 7 match nothing; their b overflows b * 2^62.
  const arrow::ArrayVector probe = {Int64s({1, 2, 3, 4, 5, 6, 99, 98}),
                                    Int64s({0, 1, 5, 1, 0, 9, 7, 8}),
                                    Bools({true, false, unknown, true, true, unknown, true, true})};
  const Rows probe_rows = RowsOf(BatchOf(probe_schema, probe));
  constexpr int64_t kTwoTo62 = 4611686018427387904;
  for (const bool repeated : {false, true}) {
    SCOPED_TRACE(repeated ? "1:N" : "1:1");
    const arrow::ArrayVector build =
        repeated ? arrow::ArrayVector{Int64s({1, 1, 2, 3, 4, 4, 5, 6}),
                                      Int64s({10, 11, 20, 30, 40, 41, 50, 60})}
                 : arrow::ArrayVector{Int64s({1, 2, 3, 4, 5, 6}), Int64s({10, 20, 30, 40, 50, 60})};
    const Rows joined = ReferenceJoin(probe_rows, RowsOf(BatchOf(build_schema, build)), {0}, {0});
    const auto run = [&](std::vector<plan::ExprPtr> residual) {
      auto join = MakeJoin(SourceOf(probe_schema, probe),
                           DrainedBuild(SourceOf(build_schema, build), {0}), {0},
                           /*prepares=*/true, BuildSide::kRight, std::move(residual));
      EXPECT_NE(join, nullptr);
      ExecContext ctx = ContextOf(nullptr, 3);
      return Drain(*join, ctx);
    };
    // p: TRUE keeps, FALSE and NULL drop.
    auto flagged = run({ColumnAt(2, LogicalType::kBoolean)});
    ASSERT_TRUE(flagged.ok()) << flagged.status().ToString();
    EXPECT_EQ(RowsOf(**flagged), WhereTrue(joined, 2));
    // b < 2, then b * 2^62 > 0: only b = 1 passes, and b = 5 or 9 never reaches the product.
    const plan::ExprPtr narrow =
        Condition(plan::CompareOp::kLt, 2, ColumnAt(1, LogicalType::kBigInt));
    const plan::ExprPtr product = Condition(
        plan::CompareOp::kGt, 0, Times(ColumnAt(1, LogicalType::kBigInt), ConstantOf(kTwoTo62)));
    auto ordered = run({narrow, product});
    ASSERT_TRUE(ordered.ok()) << ordered.status().ToString();
    Rows expected;
    for (const std::vector<std::string>& row : joined) {
      if (row[1] == "1") {
        expected.push_back(row);
      }
    }
    ASSERT_FALSE(expected.empty());
    EXPECT_EQ(RowsOf(**ordered), expected);
    auto reversed = run({product, narrow});
    EXPECT_TRUE(reversed.status().IsExecutionError()) << reversed.status().ToString();
    // Without the overflowing matched rows (b = 5 and 9), the product alone raises nothing: the
    // probe rows without a match (b = 7 and 8) never meet it.
    const arrow::ArrayVector small_build =
        repeated ? arrow::ArrayVector{Int64s({1, 1, 2, 4, 4, 5}), Int64s({10, 11, 20, 40, 41, 50})}
                 : arrow::ArrayVector{Int64s({1, 2, 4, 5}), Int64s({10, 20, 40, 50})};
    auto join = MakeJoin(SourceOf(probe_schema, probe),
                         DrainedBuild(SourceOf(build_schema, small_build), {0}), {0},
                         /*prepares=*/true, BuildSide::kRight, {product});
    ASSERT_NE(join, nullptr);
    ExecContext ctx = ContextOf(nullptr, 3);
    auto alone = Drain(*join, ctx);
    ASSERT_TRUE(alone.ok()) << alone.status().ToString();
    EXPECT_EQ((*alone)->num_rows(), repeated ? 3 : 2);  // the matched rows with b = 1
  }
}

// ---- empty builds ----

// A build that holds no row (no part, every row filtered out, only NULL keys): the probe never
// opens its input, over a serial input or in a part pipeline, where the sink still answers (a
// COUNT(*) of 0); in a chain, the builds below it are not prepared.
TEST_F(HashJoinTest, EmptyBuildOpensNoProbeInput) {
  const auto pool = MakeThreadPool();
  const auto key = [](int64_t i) -> std::optional<int64_t> { return i % 4; };
  const std::vector<plan::AggregateCall> count_star = {
      {.kind = plan::AggKind::kCountStar, .arg = {}, .type = LogicalType::kBigInt}};
  // The empty builds.
  const auto no_part = [&] { return ScanBuild(KeyTable("b", 0, 3, key), {0}); };
  const auto filtered = [&] {
    const auto table = KeyTable("b", 3, 4, key);
    PartPipeline pipeline = [table](int64_t part) -> arrow::Result<std::unique_ptr<Operator>> {
      return std::make_unique<FilterOperator>(
          std::make_unique<TableScanOperator>(table, std::vector<int>{0, 1}, part),
          std::vector<plan::Predicate>{testing::Compare(
              Column(0, "bk", LogicalType::kBigInt), plan::CompareOp::kGt, testing::BigInt(1000))});
    };
    return std::make_shared<JoinBuild>(
        SpecOf(table->schema(), {Column(0, "bk", LogicalType::kBigInt)}), std::move(pipeline),
        table->num_parts(), std::vector<std::shared_ptr<JoinBuild>>{}, nullptr,
        plan::JoinKind::kInner);
  };
  const auto null_keys = [&] {
    return ScanBuild(
        KeyTable("b", 2, 3, [](int64_t) -> std::optional<int64_t> { return std::nullopt; }), {0});
  };
  for (arrow::internal::Executor* executor : Executors(pool.get())) {
    SCOPED_TRACE(executor == nullptr ? "one thread" : "pool");
    const ExecContext ctx = ContextOf(executor);
    for (const auto& empty : {std::function<std::shared_ptr<JoinBuild>()>(no_part),
                              std::function<std::shared_ptr<JoinBuild>()>(filtered),
                              std::function<std::shared_ptr<JoinBuild>()>(null_keys)}) {
      {  // over a serial input
        auto source = SourceOf(Int64Schema({"pk", "pid"}), {Int64s({0, 1, 2}), Int64s({0, 1, 2})});
        const ScriptedSource& probed = *source;
        auto join = MakeJoin(std::move(source), empty(), {0}, /*prepares=*/true);
        ASSERT_NE(join, nullptr);
        auto result = Drain(*join, ctx);
        ASSERT_TRUE(result.ok()) << result.status().ToString();
        EXPECT_EQ((*result)->num_rows(), 0);
        EXPECT_EQ(probed.opens(), 0);
        EXPECT_EQ(probed.closes(), 0);
      }
      {  // in a part pipeline, under an aggregate
        const auto probe_table = KeyTable("p", 4, 5, key);
        const auto build = empty();
        BuildsFirstOperator op(
            std::make_unique<PartAggregateOperator>(ProbePipeline(probe_table, build, {0}),
                                                    probe_table->num_parts(), 4, count_star),
            {build});
        auto result = Drain(op, ctx);
        ASSERT_TRUE(result.ok()) << result.status().ToString();
        EXPECT_EQ(testing::SingleInt64(**result), 0);
        EXPECT_TRUE(probe_table->scanned_parts().empty());
      }
    }
    // A chain: the probe joins `inner`, then the empty `outer`; `inner` is never prepared.
    const auto probe_table = KeyTable("p", 4, 5, key);
    const auto inner_table = KeyTable("c", 2, 3, key);
    const auto inner = ScanBuild(inner_table, {0});
    const auto outer = null_keys();
    PartPipeline chain = [probe_table, inner,
                          outer](int64_t part) -> arrow::Result<std::unique_ptr<Operator>> {
      ARROW_ASSIGN_OR_RAISE(std::unique_ptr<HashJoinOperator> first,
                            HashJoinOperator::Make(std::make_unique<TableScanOperator>(
                                                       probe_table, std::vector<int>{0, 1}, part),
                                                   inner, {0}, BuildSide::kRight, {}, false));
      ARROW_ASSIGN_OR_RAISE(
          std::unique_ptr<HashJoinOperator> second,
          HashJoinOperator::Make(std::move(first), outer, {2}, BuildSide::kRight, {}, false));
      return second;
    };
    auto result = RunUnion(chain, probe_table->num_parts(), {outer, inner}, ctx);
    ASSERT_TRUE(result.ok()) << result.status().ToString();
    EXPECT_EQ((*result)->num_rows(), 0);
    EXPECT_TRUE(inner_table->scanned_parts().empty());
    EXPECT_TRUE(probe_table->scanned_parts().empty());
    EXPECT_EQ(inner->table(), nullptr);
  }
}

// ---- drained builds ----

// A build of any operator's batches, drained on the calling thread (the selected rows only, a
// batch without one skipped), its batches then the parts: the same rows on one thread and on the
// pool. A failing input's error comes out, the input is closed, and the build holds nothing.
TEST_F(HashJoinTest, DrainedBuildInput) {
  const auto pool = MakeThreadPool();
  const auto build_schema = Int64Schema({"k", "id"});
  const std::optional<int64_t> null;
  const std::vector<Batch> build_batches = {
      Batch{.data = BatchOf(build_schema, {Int64s({1, 2, 3, 4}), Int64s({0, 1, 2, 3})}),
            .selection = Bools({true, false, true, true})},
      Batch{.data = BatchOf(build_schema, {Int64s({2, 5, null, 6}), Int64s({4, 5, 6, 7})}),
            .selection = nullptr},
      Batch{.data = BatchOf(build_schema, {Int64s({7, 8}), Int64s({8, 9})}),
            .selection = Bools({false, false})},
      Batch{.data = BatchOf(build_schema, {Int64s({1, 3}), Int64s({10, 11})}),
            .selection = nullptr}};
  const Rows build_rows = RowsOf(build_schema, build_batches);
  const auto probe_schema = Int64Schema({"a", "pid"});
  const arrow::ArrayVector probe = {Int64s({1, 2, 3, 4, 5, 6, 7, 8, null}),
                                    Int64s({0, 1, 2, 3, 4, 5, 6, 7, 8})};
  const Rows expected = ReferenceJoin(RowsOf(BatchOf(probe_schema, probe)), build_rows, {0}, {0});
  for (arrow::internal::Executor* executor : Executors(pool.get())) {
    SCOPED_TRACE(executor == nullptr ? "one thread" : "pool");
    ProfileNode profile;
    auto source = std::make_unique<ScriptedSource>(build_schema, build_batches);
    const ScriptedSource& drained = *source;
    auto join = MakeJoin(SourceOf(probe_schema, probe),
                         DrainedBuild(std::move(source), {0}, &profile), {0}, /*prepares=*/true);
    ASSERT_NE(join, nullptr);
    ExecContext ctx = ContextOf(executor, 2);
    auto result = Drain(*join, ctx);
    ASSERT_TRUE(result.ok()) << result.status().ToString();
    EXPECT_EQ(RowsOf(**result), expected);
    EXPECT_EQ(drained.opens(), 1);
    EXPECT_EQ(drained.closes(), 1);
    EXPECT_EQ(MetricOf(profile, "parts"), 3);  // the batch without a selected row is no part
    EXPECT_EQ(MetricOf(profile, "null_keys"), 1);
    EXPECT_EQ(profile.rows(), 8);
  }
  // A failing input: closed, its error out, nothing held.
  auto failing = std::make_unique<ScriptedSource>(build_schema, build_batches);
  failing->FailAt(1);
  const ScriptedSource& broken = *failing;
  const auto build = DrainedBuild(std::move(failing), {0});
  ExecContext ctx = ContextOf(nullptr);
  const arrow::Status prepared = build->Prepare(ctx);
  EXPECT_TRUE(prepared.IsIOError()) << prepared.ToString();
  EXPECT_EQ(broken.closes(), 1);
  EXPECT_EQ(build->table(), nullptr);
  auto join = MakeJoin(SourceOf(probe_schema, probe), build, {0}, /*prepares=*/true);
  ASSERT_NE(join, nullptr);
  ASSERT_TRUE(join->Open(ctx).ok());
  EXPECT_TRUE(join->Next().status().IsIOError());
  EXPECT_TRUE(join->Close().ok());
  EXPECT_EQ(broken.closes(), 2);
}

// ---- builds and sinks ----

// A probe pipeline under every part sink, its build from another table's parts: one thread and the
// pool give the same rows, and a part union gives the nested-loop reference, in its order.
TEST_F(HashJoinTest, EverySinkGivesTheSameRowsOnAnyNumberOfThreads) {
  const auto pool = MakeThreadPool();
  // Build keys 0..9 then 0..4 again (repeats); probe keys i % 13, NULL every 11th row.
  const auto build_table = KeyTable("b", 3, 5, [](int64_t i) { return i % 10; });
  const auto probe_table = KeyTable("p", 6, 7, [](int64_t i) -> std::optional<int64_t> {
    if (i % 11 == 5) {
      return std::nullopt;
    }
    return i % 13;
  });
  const Rows expected = ReferenceJoin(RowsOf(*probe_table), RowsOf(*build_table), {0}, {0});
  const auto bk = Column(2, "bk", LogicalType::kBigInt);
  const auto pid = Column(1, "pid", LogicalType::kBigInt);
  const auto bid = Column(3, "bid", LogicalType::kBigInt);
  const std::vector<plan::AggregateCall> calls = {
      {.kind = plan::AggKind::kCountStar, .arg = {}, .type = LogicalType::kBigInt},
      {.kind = plan::AggKind::kMin, .arg = bid, .type = LogicalType::kBigInt},
      {.kind = plan::AggKind::kMax, .arg = pid, .type = LogicalType::kBigInt}};
  const std::vector<plan::AggregateCall> two_level = {
      {.kind = plan::AggKind::kCountDistinct, .arg = pid, .type = LogicalType::kBigInt},
      {.kind = plan::AggKind::kCountStar, .arg = {}, .type = LogicalType::kBigInt}};
  const int64_t parts = probe_table->num_parts();
  // The sinks over the probe pipeline of `build`.
  const auto sinks = [&](const std::shared_ptr<JoinBuild>& build) {
    const PartPipeline pipeline = ProbePipeline(probe_table, build, {0});
    const auto schema = SchemaOf(pipeline);
    std::vector<std::unique_ptr<PartSink>> made;
    made.push_back(std::make_unique<PartUnionOperator>(pipeline, parts, schema, std::nullopt));
    made.push_back(std::make_unique<PartAggregateOperator>(pipeline, parts, 4, calls));
    const GroupAggregateOperator grouped(pipeline(0).ValueOrDie(), {bk}, calls);
    made.push_back(std::make_unique<PartGroupAggregateOperator>(
        pipeline, parts, 4, std::vector<plan::BoundColumn>{bk}, calls, grouped.output_schema()));
    const ScalarAggregateOperator global(pipeline(0).ValueOrDie(), two_level);
    made.push_back(std::make_unique<PartTwoLevelAggregateOperator>(
        pipeline, parts, 2, 4, std::vector<plan::BoundColumn>{}, two_level, global.output_schema(),
        /*global=*/true));
    made.push_back(std::make_unique<PartTopNOperator>(
        pipeline, parts, schema,
        std::vector<plan::SortKey>{{.column = pid, .descending = true},
                                   {.column = bid, .descending = true}},
        7, 0));
    return made;
  };
  std::vector<std::shared_ptr<arrow::Table>> serial;
  for (arrow::internal::Executor* executor : Executors(pool.get())) {
    SCOPED_TRACE(executor == nullptr ? "one thread" : "pool");
    const auto build = ScanBuild(build_table, {0});
    auto made = sinks(build);
    for (std::size_t i = 0; i < made.size(); ++i) {
      BuildsFirstOperator op(std::move(made[i]), {build});
      ExecContext ctx = ContextOf(executor, 4);
      auto result = Drain(op, ctx);
      ASSERT_TRUE(result.ok()) << i << ": " << result.status().ToString();
      if (executor == nullptr) {
        serial.push_back(*result);
      } else {
        EXPECT_TRUE((*result)->Equals(*serial[i])) << i;
      }
      if (i == 0) {
        EXPECT_EQ(RowsOf(**result), expected);
      }
      if (i == 1) {
        EXPECT_EQ(Int64Column(**result, 0),
                  (std::vector<std::optional<int64_t>>{static_cast<int64_t>(expected.size())}));
      }
      EXPECT_EQ(build->table(), nullptr) << i << ": released";
    }
  }
}

// A build whose input probes a build of its own prepares that one first (post-order) and releases
// it once its own table is built; joins chain in one probe pipeline, outermost build first. Both
// give the nested-loop reference.
TEST_F(HashJoinTest, NestedBuildsAndChains) {
  const auto pool = MakeThreadPool();
  const auto t1 = KeyTable("a", 4, 5, [](int64_t i) { return i % 6; });
  const auto t2 = KeyTable("b", 3, 4, [](int64_t i) { return i % 7; });
  const auto t3 = KeyTable("c", 2, 3, [](int64_t i) { return i % 5; });
  for (arrow::internal::Executor* executor : Executors(pool.get())) {
    SCOPED_TRACE(executor == nullptr ? "one thread" : "pool");
    {
      // t1 joins (t2 joins t3 on bid = ck) on ak = bk.
      std::mutex mu;
      std::vector<std::string> log;  // the tables whose parts were built, in order
      const auto logged = [&](const std::string& name, PartPipeline parts) -> PartPipeline {
        // libc++ only, a false positive: the analyzer loses the heap storage of a std::function
        // moved into a closure.
        // NOLINTNEXTLINE(clang-analyzer-cplusplus.NewDeleteLeaks)
        return [&mu, &log, table_name = name, built = std::move(parts)](int64_t part) {
          {
            const std::scoped_lock lock(mu);
            log.push_back(table_name);
          }
          return built(part);
        };
      };
      const auto inner = std::make_shared<JoinBuild>(
          SpecOf(t3->schema(), {Column(0, "ck", LogicalType::kBigInt)}),
          logged("c", ScanPipeline(t3)), t3->num_parts(), std::vector<std::shared_ptr<JoinBuild>>{},
          nullptr, plan::JoinKind::kInner);
      const PartPipeline middle = ProbePipeline(t2, inner, {1});
      const auto outer = std::make_shared<JoinBuild>(
          SpecOf(SchemaOf(middle), {Column(0, "bk", LogicalType::kBigInt)}), logged("b", middle),
          t2->num_parts(), std::vector<std::shared_ptr<JoinBuild>>{inner}, nullptr,
          plan::JoinKind::kInner);
      const Rows build_rows = ReferenceJoin(RowsOf(*t2), RowsOf(*t3), {1}, {0});
      const Rows expected = ReferenceJoin(RowsOf(*t1), build_rows, {0}, {0});
      ASSERT_FALSE(expected.empty());
      ExecContext ctx = ContextOf(executor);
      ASSERT_TRUE(outer->Prepare(ctx).ok());
      EXPECT_EQ(inner->table(), nullptr) << "released once the outer table is built";
      ASSERT_NE(outer->table(), nullptr);
      ASSERT_EQ(log.size(), 5U);
      EXPECT_EQ(log, (std::vector<std::string>{"c", "c", "b", "b", "b"}));
      outer->Release();
      auto result = RunUnion(ProbePipeline(t1, outer, {0}), t1->num_parts(), {outer}, ctx);
      ASSERT_TRUE(result.ok()) << result.status().ToString();
      EXPECT_EQ(RowsOf(**result), expected);
      EXPECT_EQ(outer->table(), nullptr);
    }
    {
      // t1 joins t2 on ak = bk, then t3 on aid = cid.
      const auto first = ScanBuild(t2, {0});
      const auto second = ScanBuild(t3, {1});
      PartPipeline chain = [t1, first,
                            second](int64_t part) -> arrow::Result<std::unique_ptr<Operator>> {
        ARROW_ASSIGN_OR_RAISE(std::unique_ptr<HashJoinOperator> join,
                              HashJoinOperator::Make(std::make_unique<TableScanOperator>(
                                                         t1, std::vector<int>{0, 1}, part),
                                                     first, {0}, BuildSide::kRight, {}, false));
        ARROW_ASSIGN_OR_RAISE(
            std::unique_ptr<HashJoinOperator> next,
            HashJoinOperator::Make(std::move(join), second, {1}, BuildSide::kRight, {}, false));
        return next;
      };
      const Rows expected =
          ReferenceJoin(ReferenceJoin(RowsOf(*t1), RowsOf(*t2), {0}, {0}), RowsOf(*t3), {1}, {1});
      ASSERT_FALSE(expected.empty());
      ExecContext ctx = ContextOf(executor);
      auto result = RunUnion(chain, t1->num_parts(), {second, first}, ctx);
      ASSERT_TRUE(result.ok()) << result.status().ToString();
      EXPECT_EQ(RowsOf(**result), expected);
    }
  }
}

// ---- errors ----

// A build's first failing part in part order decides its error, on one thread and on the pool; a
// build's error comes before any probe part runs; in a chain the outer build, prepared first,
// decides, and a failed PrepareBuilds holds no build.
TEST_F(HashJoinTest, FirstBuildErrorInPartOrderWins) {
  const auto pool = MakeThreadPool();
  const auto key = [](int64_t i) -> std::optional<int64_t> { return i % 3; };
  for (arrow::internal::Executor* executor : Executors(pool.get())) {
    SCOPED_TRACE(executor == nullptr ? "one thread" : "pool");
    ExecContext ctx = ContextOf(executor);
    const auto build_table = KeyTable("b", 6, 2, key);
    build_table->FailPart(2);
    build_table->FailPart(1);
    const auto build = ScanBuild(build_table, {0});
    const arrow::Status prepared = build->Prepare(ctx);
    EXPECT_TRUE(prepared.IsIOError()) << prepared.ToString();
    EXPECT_EQ(prepared.message(), "part 1 is broken");
    EXPECT_EQ(build->table(), nullptr);
    // The build fails before the probe's broken part is read.
    const auto probe_table = KeyTable("p", 3, 2, key);
    probe_table->FailPart(0);
    auto result = RunUnion(ProbePipeline(probe_table, build, {0}), 3, {build}, ctx);
    EXPECT_EQ(result.status().message(), "part 1 is broken");
    EXPECT_TRUE(probe_table->scanned_parts().empty());
    // A chain of two failing builds: the outer one's error.
    const auto outer_table = KeyTable("o", 4, 2, key);
    outer_table->FailPart(3);
    const auto outer = ScanBuild(outer_table, {0});
    const auto inner_table = KeyTable("i", 2, 2, key);
    inner_table->FailPart(0);
    const auto inner = ScanBuild(inner_table, {0});
    const std::vector<std::shared_ptr<JoinBuild>> chain = {outer, inner};
    EXPECT_EQ(PrepareBuilds(chain, ctx).message(), "part 3 is broken");
    EXPECT_TRUE(inner_table->scanned_parts().empty());
    // The outer one built, the inner one failing: neither is held.
    const auto good = ScanBuild(KeyTable("g", 2, 2, key), {0});
    const std::vector<std::shared_ptr<JoinBuild>> half = {good, inner};
    EXPECT_EQ(PrepareBuilds(half, ctx).message(), "part 0 is broken");
    EXPECT_EQ(good->table(), nullptr);
  }
}

// Every build part runs out of memory on a worker (as many parts at once might): each runs again
// alone on the calling thread, and the join's rows are those of a run without failures; a drained
// build's parts too.
TEST_F(HashJoinTest, ABuildPartRunsAgainAloneAfterOutOfMemory) {
  const auto pool = MakeThreadPool();
  const auto build_table = KeyTable("b", 6, 20, [](int64_t i) { return i % 37; });
  const auto probe_schema = Int64Schema({"pk", "pid"});
  std::vector<std::optional<int64_t>> keys;
  std::vector<std::optional<int64_t>> ids;
  for (int64_t i = 0; i < 50; ++i) {
    keys.emplace_back(i);
    ids.emplace_back(i);
  }
  const arrow::ArrayVector probe = {Int64s(keys), Int64s(ids)};
  const Rows expected =
      ReferenceJoin(RowsOf(BatchOf(probe_schema, probe)), RowsOf(*build_table), {0}, {0});
  // The build's batches, for a drained build.
  std::vector<Batch> batches;
  {
    auto reader = build_table->Scan({0, 1}, 20, arrow::default_memory_pool());
    ASSERT_TRUE(reader.ok());
    while (true) {
      std::shared_ptr<arrow::RecordBatch> batch;
      ASSERT_TRUE((*reader)->ReadNext(&batch).ok());
      if (batch == nullptr) {
        break;
      }
      batches.push_back(Batch{.data = batch, .selection = nullptr});
    }
  }
  for (const bool drained : {false, true}) {
    SCOPED_TRACE(drained ? "drained" : "pipeline");
    MemoryBudget budget(std::nullopt);
    WorkerFailingPool failing(&budget);
    {
      auto build =
          drained
              ? DrainedBuild(std::make_unique<ScriptedSource>(build_table->schema(), batches), {0})
              : ScanBuild(build_table, {0});
      auto join = MakeJoin(SourceOf(probe_schema, probe), build, {0}, /*prepares=*/true);
      ASSERT_NE(join, nullptr);
      ExecContext ctx{.pool = &failing,
                      .batch_size = 16,
                      .executor = pool.get(),
                      .threads = kThreads,
                      .budget = &budget};
      auto result = Drain(*join, ctx);
      ASSERT_TRUE(result.ok()) << result.status().ToString();
      EXPECT_EQ(RowsOf(**result), expected);
    }
    EXPECT_GE(failing.failures(), 6);  // every part failed on a worker first
    EXPECT_EQ(budget.bytes_allocated(), 0);
  }
}

// What the planner must not send is Invalid: probe keys of another count, outside the probe or of
// another type than their build key, residuals that are not BOOLEAN or read outside the join, a
// build whose kind does not fit (building on the left, keys or none, residuals of a null-aware
// anti or a one-row join), a probe without its build prepared, and Next before Open or after
// Close.
TEST_F(HashJoinTest, MarkedRangesReturnTheSerialBatchesEvenWhenGatheredInReverse) {
  const auto input = KeyTable("b", 4, 50, [](int64_t i) { return i; });
  const auto build = ScanBuild(plan::JoinKind::kSemi, input, {0});
  ExecContext ctx = ContextOf(nullptr, 7);
  ASSERT_TRUE(build->Prepare(ctx).ok());
  ASSERT_TRUE(build->PrepareMarks(ctx).ok());
  for (std::uint32_t i = 0; i < 200; ++i) {
    if (i % 5 == 0 || i > 175) {
      build->marks()->Mark(i);
    }
  }
  auto starts = build->marks()->MarkedBatchStarts(ctx.batch_size, ctx.pool);
  ASSERT_TRUE(starts.ok());
  ASSERT_GT((*starts)->length(), 2);
  BuildRowEmitter serial(input->schema(), 0, false);
  std::vector<Batch> expected;
  while (true) {
    auto batch = serial.Next(*build, ctx.batch_size, ctx.pool, nullptr);
    ASSERT_TRUE(batch.ok()) << batch.status().ToString();
    const auto& next = *batch;
    if (!next.has_value()) {
      break;
    }
    expected.push_back(*next);
  }
  ASSERT_EQ(expected.size(), (*starts)->length());
  int64_t end = build->table()->num_rows();
  for (int64_t i = (*starts)->length(); i > 0; --i) {
    const int64_t begin = (*starts)->Value(i - 1);
    auto batch = BuildRowEmitter::MarkedBatch(*build, input->schema(), begin, end, ctx);
    ASSERT_TRUE(batch.ok()) << batch.status().ToString();
    EXPECT_TRUE(batch->data->Equals(*expected[static_cast<std::size_t>(i - 1)].data));
    end = begin;
  }
}

// The guards around the marks a right-direction semi join needs (ADR 0026's C2b). The planner
// makes them between preparing the build and running the first part, and a probe that finds none
// would mark nothing and make the join emit no row at all -- so it fails instead of answering.
TEST_F(HashJoinTest, AJoinThatEmitsItsBuildRowsNeedsItsMarks) {
  const auto build_schema = Int64Schema({"k", "v"});
  const auto probe_schema = Int64Schema({"a", "b"});
  const auto make_build = [&] {
    return DrainedBuild(plan::JoinKind::kSemi, SourceOf(build_schema, {Int64s({1}), Int64s({2})}),
                        {0});
  };
  ExecContext ctx{.pool = arrow::default_memory_pool()};

  // Marks before the build is prepared: Invalid, and it makes none.
  const std::shared_ptr<JoinBuild> unprepared = make_build();
  EXPECT_TRUE(unprepared->PrepareMarks(ctx).IsInvalid());
  EXPECT_EQ(unprepared->marks(), nullptr);

  // Prepared, so the marks can be made: one bit per row the table holds, all clear.
  ASSERT_TRUE(unprepared->Prepare(ctx).ok());
  ASSERT_TRUE(unprepared->PrepareMarks(ctx).ok());
  ASSERT_NE(unprepared->marks(), nullptr);
  EXPECT_EQ(unprepared->marks()->num_rows(), unprepared->table()->num_rows());
  // Releasing the table releases them with it: they address its rows and nothing else.
  unprepared->Release();
  EXPECT_EQ(unprepared->marks(), nullptr);

  // A probe that builds on its left over a build whose marks were never made: Invalid from the
  // first Next, which is where it takes the table.
  const std::shared_ptr<JoinBuild> without = make_build();
  auto probe = HashJoinOperator::Make(SourceOf(probe_schema, {Int64s({1}), Int64s({2})}), without,
                                      {0}, BuildSide::kLeft, {}, /*prepares=*/true);
  ASSERT_TRUE(probe.ok()) << probe.status().ToString();
  // Its output is the build's schema, not the probe's: the sink emits the build's rows.
  EXPECT_TRUE((*probe)->output_schema()->Equals(*build_schema));
  ASSERT_TRUE((*probe)->Open(ctx).ok());
  const arrow::Result<Batch> next = (*probe)->Next();
  EXPECT_TRUE(next.status().IsInvalid()) << next.status().ToString();
  EXPECT_TRUE((*probe)->Close().ok());
}

// The sink of such a join: Next before Open, and after Close, is Invalid rather than undefined.
TEST_F(HashJoinTest, ARightJoinSinkRejectsNextBeforeOpen) {
  const auto schema = Int64Schema({"k", "v"});
  PartRightJoinOperator sink(
      [](int64_t) -> arrow::Result<std::unique_ptr<Operator>> {
        return arrow::Status::Invalid("no part should be built");
      },
      /*num_parts=*/1, schema,
      DrainedBuild(plan::JoinKind::kSemi, SourceOf(schema, {Int64s({1}), Int64s({2})}), {0}),
      BuildSide::kLeft);
  EXPECT_TRUE(sink.output_schema()->Equals(*schema));
  EXPECT_TRUE(sink.Next().status().IsInvalid());
  EXPECT_TRUE(sink.Close().ok());
  EXPECT_TRUE(sink.Next().status().IsInvalid());
}

TEST_F(HashJoinTest, MisuseIsInvalid) {
  const auto build_schema = Int64Schema({"k", "v"});
  const auto build = [&] {
    return DrainedBuild(SourceOf(build_schema, {Int64s({1}), Int64s({2})}), {0});
  };
  const auto probe_schema =
      arrow::schema({arrow::field("a", arrow::int64()), arrow::field("s", arrow::binary())});
  const auto probe = [&] { return SourceOf(probe_schema, {Int64s({1}), Strings({"x"})}); };
  const auto make = [&](std::unique_ptr<Operator> input, std::shared_ptr<JoinBuild> side,
                        std::vector<int> keys, std::vector<plan::ExprPtr> residual) {
    return HashJoinOperator::Make(std::move(input), std::move(side), std::move(keys),
                                  BuildSide::kRight, std::move(residual), true)
        .status();
  };
  EXPECT_TRUE(make(nullptr, build(), {0}, {}).IsInvalid());
  EXPECT_TRUE(make(probe(), nullptr, {0}, {}).IsInvalid());
  EXPECT_TRUE(make(probe(), build(), {0, 0}, {}).IsInvalid());
  EXPECT_TRUE(make(probe(), build(), {2}, {}).IsInvalid());
  EXPECT_TRUE(make(probe(), build(), {-1}, {}).IsInvalid());
  EXPECT_TRUE(make(probe(), build(), {1}, {}).IsInvalid());  // VARCHAR for BIGINT
  EXPECT_TRUE(make(probe(), build(), {0}, {nullptr}).IsInvalid());
  EXPECT_TRUE(make(probe(), build(), {0}, {ColumnAt(0, LogicalType::kBigInt)}).IsInvalid());
  EXPECT_TRUE(make(probe(), build(), {0}, {ColumnAt(4, LogicalType::kBoolean)}).IsInvalid());
  EXPECT_TRUE(make(probe(), build(), {0}, {ColumnAt(-1, LogicalType::kBoolean)}).IsInvalid());
  EXPECT_TRUE(make(probe(), build(), {0},
                   {Condition(plan::CompareOp::kLt, 1, ColumnAt(3, LogicalType::kBigInt))})
                  .ok());
  // The other kinds (the build's): a kind but inner building on the left; a one-row join over a
  // build with keys, and a semi, left or mark join over one without; a null-aware anti join of two
  // keys (a mark join may have two); residuals on a null-aware anti or a one-row join, or outside
  // the join of another kind.
  const auto build_of = [&](plan::JoinKind kind, const std::shared_ptr<const JoinBuildSpec>& spec) {
    return std::make_shared<JoinBuild>(spec, SourceOf(build_schema, {Int64s({1}), Int64s({2})}),
                                       nullptr, kind);
  };
  const auto keyed = SpecOf(build_schema, {Column(0, "k", LogicalType::kBigInt)});
  const auto keyless = SpecOf(plan::JoinKind::kOneRow, build_schema, {});
  const auto two_keys = SpecOf(
      build_schema, {Column(0, "k", LogicalType::kBigInt), Column(1, "v", LogicalType::kBigInt)});
  const plan::ExprPtr residual =
      Condition(plan::CompareOp::kLt, 1, ColumnAt(3, LogicalType::kBigInt));
  // Building on the left input: a null-aware anti join would have to suppress every row once any
  // probe key is NULL, and a left outer join emits matched pairs during the probe as well as padded
  // rows after it -- neither of which this operator does. A mark join marks every row it probes.
  for (const plan::JoinKind kind : {plan::JoinKind::kNullAwareAnti, plan::JoinKind::kLeft,
                                    plan::JoinKind::kNullAwareMark, plan::JoinKind::kMark}) {
    EXPECT_TRUE(
        HashJoinOperator::Make(probe(), build_of(kind, keyed), {0}, BuildSide::kLeft, {}, true)
            .status()
            .IsInvalid())
        << plan::ToString(kind);
  }
  // Nor a one-row join, whose right input is the single row by definition (no `may_build_left`).
  EXPECT_TRUE(HashJoinOperator::Make(probe(), build_of(plan::JoinKind::kOneRow, keyless), {},
                                     BuildSide::kLeft, {}, true)
                  .status()
                  .IsInvalid());
  // A semi join runs over this build (ADR 0026's C2b): it emits only matched rows, and a row whose
  // key is NULL is never one, so it needs none of them kept.
  EXPECT_TRUE(HashJoinOperator::Make(probe(), build_of(plan::JoinKind::kSemi, keyed), {0},
                                     BuildSide::kLeft, {}, true)
                  .ok());
  // An anti join must emit the rows that did not match, and a NULL key never matches, so it needs a
  // build that kept them (its C2c). Over one that did not, it is Invalid rather than short of rows.
  EXPECT_TRUE(HashJoinOperator::Make(probe(), build_of(plan::JoinKind::kAnti, keyed), {0},
                                     BuildSide::kLeft, {}, true)
                  .status()
                  .IsInvalid());
  {
    const auto kept_nulls = SpecOf(build_schema, {Column(0, "k", LogicalType::kBigInt)},
                                   /*keep_null_keys=*/true);
    EXPECT_TRUE(HashJoinOperator::Make(probe(), build_of(plan::JoinKind::kAnti, kept_nulls), {0},
                                       BuildSide::kLeft, {}, true)
                    .ok());
  }
  // A keyless build belongs to a one-row or nested-loop join. Null-aware joins still need a key.
  for (const plan::JoinKind kind :
       {plan::JoinKind::kNullAwareAnti, plan::JoinKind::kNullAwareMark}) {
    EXPECT_TRUE(make(probe(), build_of(kind, keyless), {}, {}).IsInvalid());
  }
  for (const plan::JoinKind kind :
       {plan::JoinKind::kInner, plan::JoinKind::kLeft, plan::JoinKind::kFull, plan::JoinKind::kSemi,
        plan::JoinKind::kAnti, plan::JoinKind::kMark}) {
    EXPECT_TRUE(make(probe(), build_of(kind, keyless), {}, {}).ok()) << plan::ToString(kind);
    EXPECT_TRUE(make(probe(), build_of(kind, keyless), {}, {residual}).ok());
    EXPECT_TRUE(make(probe(), build_of(kind, keyless), {0}, {}).IsInvalid()) << "a probe key";
  }
  EXPECT_TRUE(make(probe(), build_of(plan::JoinKind::kOneRow, keyed), {0}, {}).IsInvalid());
  EXPECT_TRUE(
      make(probe(), build_of(plan::JoinKind::kNullAwareAnti, two_keys), {0, 0}, {}).IsInvalid());
  for (const plan::JoinKind kind : {plan::JoinKind::kSemi, plan::JoinKind::kAnti,
                                    plan::JoinKind::kLeft, plan::JoinKind::kMark}) {
    EXPECT_TRUE(make(probe(), build_of(kind, keyed), {0}, {residual}).ok());
    EXPECT_TRUE(make(probe(), build_of(kind, keyed), {0}, {}).ok());
    EXPECT_TRUE(make(probe(), build_of(kind, keyed), {0}, {ColumnAt(4, LogicalType::kBoolean)})
                    .IsInvalid());
  }
  EXPECT_TRUE(
      make(probe(), build_of(plan::JoinKind::kNullAwareAnti, keyed), {0}, {residual}).IsInvalid());
  EXPECT_TRUE(make(probe(), build_of(plan::JoinKind::kNullAwareAnti, keyed), {0}, {}).ok());
  EXPECT_TRUE(
      make(probe(), build_of(plan::JoinKind::kOneRow, keyless), {}, {residual}).IsInvalid());
  EXPECT_TRUE(make(probe(), build_of(plan::JoinKind::kOneRow, keyless), {}, {}).ok());
  EXPECT_TRUE(make(probe(), build_of(plan::JoinKind::kSemi, two_keys), {0, 0}, {}).ok());
  EXPECT_TRUE(make(probe(), build_of(plan::JoinKind::kMark, two_keys), {0, 0}, {}).ok());
  EXPECT_TRUE(
      make(probe(), build_of(plan::JoinKind::kNullAwareMark, two_keys), {0, 0}, {}).IsInvalid());

  ExecContext ctx = ContextOf(nullptr);
  // A probe in a pipeline whose build is not prepared.
  auto unprepared = HashJoinOperator::Make(probe(), build(), {0}, BuildSide::kRight, {}, false);
  ASSERT_TRUE(unprepared.ok()) << unprepared.status().ToString();
  EXPECT_TRUE((*unprepared)->Open(ctx).IsInvalid());
  EXPECT_TRUE((*unprepared)->Close().ok());
  // Next before Open and after Close.
  auto join = HashJoinOperator::Make(probe(), build(), {0}, BuildSide::kRight, {}, true);
  ASSERT_TRUE(join.ok()) << join.status().ToString();
  EXPECT_TRUE((*join)->Next().status().IsInvalid());
  ASSERT_TRUE((*join)->Open(ctx).ok());
  auto first = (*join)->Next();
  ASSERT_TRUE(first.ok()) << first.status().ToString();
  EXPECT_EQ(first->selected_rows(), 1);
  ASSERT_TRUE((*join)->Close().ok());
  EXPECT_TRUE((*join)->Next().status().IsInvalid());
  const auto table = KeyTable("p", 2, 2, [](int64_t i) { return i; });
  const auto scanned = ScanBuild(table, {0});
  BuildsFirstOperator op(
      std::make_unique<PartUnionOperator>(ScanPipeline(table), 2, table->schema(), std::nullopt),
      {scanned});
  EXPECT_TRUE(op.Next().status().IsInvalid());
  ASSERT_TRUE(op.Open(ctx).ok());
  ASSERT_TRUE(op.Next().ok());
  ASSERT_TRUE(op.Close().ok());
  EXPECT_TRUE(op.Next().status().IsInvalid());
}

// ---- lifecycle ----

// Builds are prepared when the operator that runs their probe pipeline is first pulled, not in its
// Open: an unpulled run (LIMIT 0) prepares nothing. A probe over a serial input prepares its build
// at its first Next and only then opens its input. A rerun builds again.
TEST_F(HashJoinTest, BuildsArePreparedAtTheFirstNext) {
  const auto key = [](int64_t i) -> std::optional<int64_t> { return i % 4; };
  ExecContext ctx = ContextOf(nullptr);
  {
    const auto build_table = KeyTable("b", 3, 2, key);
    const auto probe_table = KeyTable("p", 2, 3, key);
    const auto build = ScanBuild(build_table, {0});
    const PartPipeline pipeline = ProbePipeline(probe_table, build, {0});
    BuildsFirstOperator op(
        std::make_unique<PartUnionOperator>(pipeline, 2, SchemaOf(pipeline), std::nullopt),
        {build});
    ASSERT_TRUE(op.Open(ctx).ok());
    ASSERT_TRUE(op.Close().ok());
    EXPECT_TRUE(build_table->scanned_parts().empty());
    EXPECT_TRUE(probe_table->scanned_parts().empty());
    // Two runs: each builds.
    std::optional<Rows> first;
    for (int run = 1; run <= 2; ++run) {
      auto result = Drain(op, ctx);
      ASSERT_TRUE(result.ok()) << result.status().ToString();
      if (first.has_value()) {
        EXPECT_EQ(RowsOf(**result), *first);
      } else {
        first = RowsOf(**result);
      }
      EXPECT_EQ(build_table->scanned_parts().size(), static_cast<std::size_t>(3 * run));
    }
  }
  {
    // The probe's input opens after the build is prepared.
    const auto build_schema = Int64Schema({"k", "v"});
    auto build_source = SourceOf(build_schema, {Int64s({1, 2}), Int64s({10, 20})});
    const ScriptedSource& built = *build_source;
    const auto build = DrainedBuild(std::move(build_source), {0});
    std::vector<bool> prepared_at_open;
    class OnOpen final : public Operator {
     public:
      OnOpen(std::unique_ptr<Operator> input, std::function<void()> on_open)
          : input_(std::move(input)), on_open_(std::move(on_open)) {}
      [[nodiscard]] const std::shared_ptr<arrow::Schema>& output_schema() const override {
        return input_->output_schema();
      }
      arrow::Status Open(ExecContext& context) override {
        on_open_();
        return input_->Open(context);
      }
      arrow::Result<Batch> Next() override { return input_->Next(); }
      arrow::Status Close() override { return input_->Close(); }

     private:
      std::unique_ptr<Operator> input_;
      std::function<void()> on_open_;
    };
    auto probe = std::make_unique<OnOpen>(SourceOf(Int64Schema({"a"}), {Int64s({2, 3})}), [&] {
      prepared_at_open.push_back(build->table() != nullptr);
    });
    auto join = MakeJoin(std::move(probe), build, {0}, /*prepares=*/true);
    ASSERT_NE(join, nullptr);
    ASSERT_TRUE(join->Open(ctx).ok());
    EXPECT_EQ(built.opens(), 0);
    EXPECT_TRUE(prepared_at_open.empty());
    auto batch = join->Next();
    ASSERT_TRUE(batch.ok()) << batch.status().ToString();
    EXPECT_EQ(batch->selected_rows(), 1);
    EXPECT_EQ(built.opens(), 1);
    EXPECT_EQ(prepared_at_open, std::vector<bool>{true});
    auto end = join->Next();
    ASSERT_TRUE(end.ok() && end->end());
    EXPECT_EQ(build->table(), nullptr) << "released at the input's end";
    ASSERT_TRUE(join->Close().ok());
    // A rerun builds again.
    auto rerun = Drain(*join, ctx);
    ASSERT_TRUE(rerun.ok()) << rerun.status().ToString();
    EXPECT_EQ((*rerun)->num_rows(), 1);
    EXPECT_EQ(built.opens(), 2);
  }
}

// The builds are held while the probe pipeline's parts may run, released once the sink's parts
// are done (while the operator still exists, before its Close), and released at Close after a run
// that fails or stops early. A failed Prepare holds nothing while its build exists, not even the
// batches of a drained input.
TEST_F(HashJoinTest, BuildsHoldNothingOnceTheirPartsAreDone) {
  const auto pool = MakeThreadPool();
  const auto key = [](int64_t i) -> std::optional<int64_t> { return i % 5; };
  const std::vector<plan::AggregateCall> count_star = {
      {.kind = plan::AggKind::kCountStar, .arg = {}, .type = LogicalType::kBigInt}};
  for (arrow::internal::Executor* executor : Executors(pool.get())) {
    SCOPED_TRACE(executor == nullptr ? "one thread" : "pool");
    MemoryBudget budget(std::nullopt);
    ExecContext ctx = ContextOf(executor, 3, &budget);
    const auto build_table = KeyTable("b", 3, 4, key);
    const auto probe_table = KeyTable("p", 5, 4, key);
    {
      // An aggregate: its parts are done before it returns its row.
      const auto build = ScanBuild(build_table, {0});
      BuildsFirstOperator op(std::make_unique<PartAggregateOperator>(
                                 ProbePipeline(probe_table, build, {0}), 5, 4, count_star),
                             {build});
      ASSERT_TRUE(op.Open(ctx).ok());
      auto row = op.Next();
      ASSERT_TRUE(row.ok()) << row.status().ToString();
      EXPECT_EQ(build->table(), nullptr);
      EXPECT_TRUE(op.Close().ok());
    }
    {
      // A union: held while it hands on parts' batches, released at its end, before Close.
      const auto build = ScanBuild(build_table, {0});
      const PartPipeline pipeline = ProbePipeline(probe_table, build, {0});
      BuildsFirstOperator op(
          std::make_unique<PartUnionOperator>(pipeline, 5, SchemaOf(pipeline), std::nullopt),
          {build});
      ASSERT_TRUE(op.Open(ctx).ok());
      auto first = op.Next();
      ASSERT_TRUE(first.ok() && !first->end());
      EXPECT_NE(build->table(), nullptr);
      while (true) {
        auto batch = op.Next();
        ASSERT_TRUE(batch.ok()) << batch.status().ToString();
        if (batch->end()) {
          break;
        }
      }
      EXPECT_EQ(build->table(), nullptr);
      EXPECT_TRUE(op.Close().ok());
      // Stopped early: held until Close.
      ASSERT_TRUE(op.Open(ctx).ok());
      ASSERT_TRUE(op.Next().ok());
      EXPECT_NE(build->table(), nullptr);
      EXPECT_TRUE(op.Close().ok());
      EXPECT_EQ(build->table(), nullptr);
    }
    {
      // A failing probe part: held until Close.
      const auto broken = KeyTable("p", 5, 4, key);
      broken->FailPart(3);
      const auto build = ScanBuild(build_table, {0});
      const PartPipeline pipeline = ProbePipeline(broken, build, {0});
      BuildsFirstOperator op(
          std::make_unique<PartUnionOperator>(pipeline, 5, SchemaOf(pipeline), std::nullopt),
          {build});
      ASSERT_TRUE(op.Open(ctx).ok());
      arrow::Status failure;
      while (failure.ok()) {
        auto batch = op.Next();
        ASSERT_TRUE(!batch.ok() || !batch->end());
        failure = batch.status();
      }
      EXPECT_TRUE(failure.IsIOError()) << failure.ToString();
      EXPECT_NE(build->table(), nullptr);
      EXPECT_TRUE(op.Close().ok());
      EXPECT_EQ(build->table(), nullptr);
    }
    EXPECT_EQ(budget.bytes_allocated(), 0);
    // A failed Prepare: nothing held while the build exists, its nested build's table neither.
    MemoryBudget tiny(2048);
    ExecContext small = ContextOf(executor, 16, &tiny);
    const auto big_table = KeyTable("b", 4, 50, key);
    for (const bool drained : {false, true}) {
      std::shared_ptr<JoinBuild> build;
      if (drained) {
        std::vector<Batch> batches;
        for (int64_t part = 0; part < 4; ++part) {
          auto reader = big_table->ScanPart(part, {0, 1}, 50, arrow::default_memory_pool());
          ASSERT_TRUE(reader.ok());
          std::shared_ptr<arrow::RecordBatch> batch;
          ASSERT_TRUE((*reader)->ReadNext(&batch).ok());
          batches.push_back(Batch{.data = batch, .selection = nullptr});
        }
        build = DrainedBuild(std::make_unique<ScriptedSource>(big_table->schema(), batches), {0});
      } else {
        build = ScanBuild(big_table, {0});
      }
      const arrow::Status status = build->Prepare(small);
      EXPECT_TRUE(status.IsOutOfMemory()) << status.ToString();
      EXPECT_EQ(build->table(), nullptr);
      EXPECT_EQ(tiny.bytes_allocated(), 0) << (drained ? "drained" : "pipeline");
    }
    // A build whose input fails once its nested build is prepared: neither holds anything.
    const auto broken_input = KeyTable("b", 4, 5, key);
    broken_input->FailPart(1);
    const auto inner = ScanBuild(KeyTable("c", 1, 2, key), {0});
    const PartPipeline middle = ProbePipeline(broken_input, inner, {0});
    const auto outer = std::make_shared<JoinBuild>(
        SpecOf(SchemaOf(middle), {Column(1, "bid", LogicalType::kBigInt)}), middle,
        broken_input->num_parts(), std::vector<std::shared_ptr<JoinBuild>>{inner}, nullptr,
        plan::JoinKind::kInner);
    MemoryBudget counted(std::nullopt);
    ExecContext counting = ContextOf(executor, 3, &counted);
    const arrow::Status status = outer->Prepare(counting);
    EXPECT_TRUE(status.IsIOError()) << status.ToString();
    EXPECT_EQ(inner->table(), nullptr);
    EXPECT_EQ(counted.bytes_allocated(), 0);
    // A drained input whose batches come from the budget's pool (as a GROUP BY's would), its part
    // 3 failing: once Prepare returns, the budget holds none of its batches, also where the parts
    // ran on workers (no task owns a batch: a worker may destroy a task after Prepare returned).
    MemoryBudget pooled(std::nullopt);
    const auto drained_schema = Int64Schema({"k", "id"});
    std::vector<Batch> pooled_batches;
    for (int64_t b = 0; b < 6; ++b) {
      arrow::Int64Builder keys(&pooled);
      arrow::Int64Builder ids(&pooled);
      for (int64_t r = 0; r < 10; ++r) {
        ASSERT_TRUE(keys.Append(((b * 10) + r) % 7).ok());
        ASSERT_TRUE(ids.Append((b * 10) + r).ok());
      }
      auto key_column = keys.Finish();
      auto id_column = ids.Finish();
      ASSERT_TRUE(key_column.ok() && id_column.ok());
      // Part 3's batch has a schema the build does not take: its part fails (Invalid).
      pooled_batches.push_back(
          Batch{.data = BatchOf(b == 3 ? Int64Schema({"k", "other"}) : drained_schema,
                                {*key_column, *id_column}),
                .selection = nullptr});
    }
    {
      auto source = std::make_unique<ScriptedSource>(drained_schema, std::move(pooled_batches));
      source->HandOver();
      const auto pooled_build = DrainedBuild(std::move(source), {0});
      ExecContext pooling = ContextOf(executor, 3, &pooled);
      const arrow::Status failed = pooled_build->Prepare(pooling);
      EXPECT_TRUE(failed.IsInvalid()) << failed.ToString();
      EXPECT_EQ(pooled_build->table(), nullptr);
      EXPECT_EQ(pooled.bytes_allocated(), 0);
    }
  }
}

TEST_F(HashJoinTest, MembershipSharesOnlyThePreparedTableAndReleasesItsOwnReferences) {
  MemoryBudget budget(std::nullopt);
  ExecContext ctx = ContextOf(nullptr, 3, &budget);
  const auto table = KeyTable("b", 3, 4, [](int64_t i) { return i % 5; });
  const auto owner = ScanBuild(table, {0});
  ProfileNode profile;
  JoinBuild membership(owner, &profile);
  EXPECT_TRUE(membership.Prepare(ctx).IsInvalid());
  EXPECT_FALSE(MetricOf(profile, "reused_membership_build").has_value());
  ASSERT_TRUE(owner->Prepare(ctx).ok());
  const auto bytes = budget.bytes_allocated();
  ASSERT_GT(bytes, 0);
  ASSERT_TRUE(membership.Prepare(ctx).ok());
  EXPECT_EQ(membership.table(), owner->table());
  EXPECT_EQ(membership.columns(), owner->columns());
  EXPECT_EQ(membership.key_filter(), owner->key_filter());
  EXPECT_EQ(MetricOf(profile, "reused_membership_build"), 1);
  EXPECT_EQ(budget.bytes_allocated(), bytes);

  membership.Release();
  EXPECT_EQ(membership.table(), nullptr);
  EXPECT_EQ(membership.columns(), nullptr);
  EXPECT_EQ(membership.key_filter(), nullptr);
  EXPECT_NE(owner->table(), nullptr);
  EXPECT_EQ(budget.bytes_allocated(), bytes);
  owner->Release();
  EXPECT_EQ(budget.bytes_allocated(), 0);
  EXPECT_TRUE(membership.Prepare(ctx).IsInvalid());
}

// A build's columns (JoinColumns) follow its table: none before Prepare; after it every chunk's
// array of every field, the very arrays the table's chunks keep, held with the table, their vector
// charged to the budget; none after Release, while whoever took them (a probe, until its End)
// keeps them and the table, and the budget gets everything back when the last holder lets go. A
// rerun takes the new table's.
TEST_F(HashJoinTest, BuildColumnsFollowTheTable) {
  MemoryBudget budget(std::nullopt);
  ExecContext ctx = ContextOf(nullptr, 3, &budget);
  const auto table = KeyTable("b", 3, 4, [](int64_t i) -> std::optional<int64_t> { return i % 5; });
  const int fields = table->schema()->num_fields();
  const auto build = ScanBuild(table, {0});
  EXPECT_EQ(build->columns(), nullptr);
  ASSERT_TRUE(build->Prepare(ctx).ok());
  std::shared_ptr<const JoinColumns> columns = build->columns();
  ASSERT_NE(columns, nullptr);
  ASSERT_NE(build->table(), nullptr);
  EXPECT_EQ(columns->table, build->table());
  const std::vector<std::shared_ptr<arrow::RecordBatch>>& chunks = columns->table->chunks();
  ASSERT_FALSE(chunks.empty());
  for (int c = 0; c < fields; ++c) {
    const std::span<const arrow::Array* const> arrays = columns->arrays.column(c);
    ASSERT_EQ(arrays.size(), chunks.size());
    for (std::size_t k = 0; k < chunks.size(); ++k) {
      EXPECT_EQ(arrays[k], chunks[k]->column(c).get()) << "column " << c << ", chunk " << k;
    }
  }
  // One pointer per chunk and column, counted here rather than by ChunkColumns::MemoryUsage.
  const int64_t pointers = std::ssize(chunks) * int64_t{fields} * int64_t{sizeof(arrow::Array*)};
  EXPECT_EQ(columns->memory.bytes(), pointers);
  build->Release();
  EXPECT_EQ(build->table(), nullptr);
  EXPECT_EQ(build->columns(), nullptr);
  // The holder keeps the table, whose chunks own the arrays, and the vector's charge: exactly its
  // bytes come back when the columns go, and the table's when the table does.
  std::shared_ptr<const JoinTable> held = columns->table;
  EXPECT_EQ(columns->arrays.column(1).back(), held->chunks().back()->column(1).get());
  const int64_t before = budget.bytes_allocated();
  columns.reset();
  EXPECT_EQ(before - budget.bytes_allocated(), pointers);
  held.reset();
  EXPECT_EQ(budget.bytes_allocated(), 0);
  ASSERT_TRUE(build->Prepare(ctx).ok());
  ASSERT_NE(build->columns(), nullptr);
  EXPECT_EQ(build->columns()->table, build->table());
  build->Release();
  EXPECT_EQ(budget.bytes_allocated(), 0);
}

// Taking the columns is an inner build's last charge, and over enough chunks of enough columns it
// is its peak: 256 chunks (one part of 256 rows, scanned a row at a time) of 128 BIGINT columns
// take 256 KiB of array pointers, more than Finish frees (the rows pass from the parts to the
// table; the pieces' containers of about 300 bytes per chunk, their hashes and the segments do
// not). That premise is checked, without a limit, first. A limit one byte under the peak then
// fails Prepare there -- past the parts, inside `finish` -- with OutOfMemory, and the build holds
// nothing: no table, no columns, no byte. The peak itself fits.
TEST_F(HashJoinTest, BuildColumnsThatDoNotFitFailThePrepare) {
  constexpr int kFields = 128;
  constexpr int64_t kRows = 256;
  std::vector<std::string> names;
  names.reserve(static_cast<std::size_t>(kFields));
  for (int c = 0; c < kFields; ++c) {
    names.push_back("c" + std::to_string(c));
  }
  const auto schema = Int64Schema(names);
  std::vector<std::optional<int64_t>> keys;
  keys.reserve(static_cast<std::size_t>(kRows));
  for (int64_t row = 0; row < kRows; ++row) {
    keys.emplace_back(row);
  }
  const arrow::ArrayVector columns(static_cast<std::size_t>(kFields), Int64s(keys));
  const auto table = std::make_shared<MemoryTable>(
      schema, arrow::RecordBatchVector{BatchOf(schema, columns)}, /*split=*/true);
  MemoryBudget unlimited(std::nullopt);
  ExecContext ctx = ContextOf(nullptr, /*batch_size=*/1, &unlimited);
  const auto build = ScanBuild(table, {0});
  ASSERT_TRUE(build->Prepare(ctx).ok());
  ASSERT_NE(build->columns(), nullptr);
  ASSERT_EQ(build->table()->chunks().size(), static_cast<std::size_t>(kRows));
  ASSERT_EQ(build->columns()->memory.bytes(), kRows * kFields * int64_t{sizeof(arrow::Array*)});
  const int64_t peak = unlimited.max_memory();
  // Nothing is given back after the columns' charge: the build ends at its peak only if that
  // charge made it.
  ASSERT_EQ(unlimited.bytes_allocated(), peak) << "the columns' charge is not the build's peak";
  build->Release();
  EXPECT_EQ(unlimited.bytes_allocated(), 0);

  ProfileNode profile;
  MemoryBudget tight(peak - 1);
  ExecContext small = ContextOf(nullptr, 1, &tight);
  const auto failing = ScanBuild(table, {0}, &profile);
  const arrow::Status status = failing->Prepare(small);
  EXPECT_TRUE(status.IsOutOfMemory()) << status.ToString();
  EXPECT_TRUE(MetricOf(profile, "finish").has_value()) << "failed before the table was finished";
  EXPECT_EQ(failing->table(), nullptr);
  EXPECT_EQ(failing->columns(), nullptr);
  EXPECT_EQ(tight.bytes_allocated(), 0);

  MemoryBudget exact(peak);
  ExecContext enough = ContextOf(nullptr, 1, &exact);
  ASSERT_TRUE(failing->Prepare(enough).ok());
  EXPECT_NE(failing->columns(), nullptr);
  failing->Release();
  EXPECT_EQ(exact.bytes_allocated(), 0);
}

// ---- profiles ----

// A build's profile node gets its time, the rows it holds (a batch per chunk) and its metrics; a
// probe's gets find, gather, residual and, on the 1:1 path, the rows of its windows.
TEST_F(HashJoinTest, ProfilesCountBuildsAndProbes) {
  const auto pool = MakeThreadPool();
  for (arrow::internal::Executor* executor : Executors(pool.get())) {
    SCOPED_TRACE(executor == nullptr ? "one thread" : "pool");
    // Unique keys 0..11, 1013 and 1014 (too sparse for the direct layout, which allows 32 slots a
    // row); a NULL key in row 12.
    const auto build_table = KeyTable("b", 3, 5, [](int64_t i) -> std::optional<int64_t> {
      if (i == 12) {
        return std::nullopt;
      }
      return i < 12 ? i : i + 1000;
    });
    ProfileNode build_node;
    const auto build = ScanBuild(build_table, {0}, &build_node);
    ExecContext ctx = ContextOf(executor);
    ASSERT_TRUE(build->Prepare(ctx).ok());
    EXPECT_EQ(build_node.instances(), 1);
    EXPECT_EQ(build_node.rows(), 14);
    EXPECT_EQ(build_node.batches(), static_cast<int64_t>(build->table()->chunks().size()));
    EXPECT_EQ(MetricOf(build_node, "parts"), 3);
    EXPECT_EQ(MetricOf(build_node, "null_keys"), 1);
    EXPECT_EQ(MetricOf(build_node, "unique"), 1);
    EXPECT_EQ(MetricOf(build_node, "direct"), 0);  // 1013 and 1014 make the range sparse
    for (const char* name : {"part_time", "wait", "lanes_tail", "finish"}) {
      EXPECT_TRUE(MetricOf(build_node, name).has_value()) << name;
    }
    // A probe of 8 rows in windows of 3, 3 of them matching (keys 0, 1 and 2), one residual.
    ProfileNode probe_node;
    const auto probe_schema = Int64Schema({"a"});
    auto join =
        MakeJoin(SourceOf(probe_schema, {Int64s({0, 50, 51, 1, 52, 53, 54, 2})}), build, {0},
                 /*prepares=*/false, BuildSide::kRight,
                 {Condition(plan::CompareOp::kGe, 0, ColumnAt(1, LogicalType::kBigInt))});
    ASSERT_NE(join, nullptr);
    join->set_profile(&probe_node);
    auto result = Drain(*join, ctx);
    ASSERT_TRUE(result.ok()) << result.status().ToString();
    EXPECT_EQ((*result)->num_rows(), 3);
    EXPECT_EQ(MetricOf(probe_node, "window_rows"), 8);  // windows [0, 3), [3, 6) and [6, 8)
    for (const char* name : {"find", "gather", "residual"}) {
      EXPECT_TRUE(MetricOf(probe_node, name).has_value()) << name;
    }
  }
}

// ---- semi, anti, null-aware anti and one-row joins ----

// Semi, anti and null-aware anti joins pass the probe's batches on: each window of at most
// batch_size rows is a slice of the probe batch (its buffers, at an offset), selected where the
// join keeps a row, without a selection where it keeps every row, and skipped where it keeps none;
// a row the probe batch does not select is never kept. Their output schema is the probe's own
// schema object. The same over a build of unique keys and one of repeated keys, for any batch size.
TEST_F(HashJoinTest, SelectionKindsPassProbeBatchesThrough) {
  const auto build_schema = Int64Schema({"k", "v"});
  const auto probe_schema = arrow::schema(
      {arrow::field("a", arrow::int64()), arrow::field("b", arrow::int64(), /*nullable=*/false)});
  const std::optional<int64_t> null;
  // In windows of 3 rows: keys that match, keys that do not (a NULL among them), a match and a
  // miss beside a row that is not selected, and so on.
  const auto probe =
      BatchOf(probe_schema, {Int64s({1, 2, 3, 7, 8, null, 1, 9, 2, null, 4, 5, 10, 11, 12}),
                             Int64s({0, 1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14})});
  const auto selection = Bools(
      {true, true, true, true, true, true, false, true, true, false, true, true, true, true, true});
  // The rows each kind keeps, by build keys 1, 2 and 3.
  const std::vector<std::pair<plan::JoinKind, std::set<int64_t>>> kept = {
      {plan::JoinKind::kSemi, {0, 1, 2, 8}},
      {plan::JoinKind::kAnti, {3, 4, 5, 7, 10, 11, 12, 13, 14}},
      {plan::JoinKind::kNullAwareAnti, {3, 4, 7, 10, 11, 12, 13, 14}}};
  for (const bool repeated : {false, true}) {
    const arrow::ArrayVector build =
        repeated ? arrow::ArrayVector{Int64s({1, 1, 2, 3, 3}), Int64s({10, 11, 20, 30, 31})}
                 : arrow::ArrayVector{Int64s({1, 2, 3}), Int64s({10, 20, 30})};
    for (const auto& [kind, rows_kept] : kept) {
      for (const int64_t batch_size : {1, 3, 64}) {
        SCOPED_TRACE(std::string(plan::ToString(kind)) + (repeated ? ", repeated" : ", unique") +
                     ", batch size " + std::to_string(batch_size));
        auto join = MakeJoin(
            std::make_unique<ScriptedSource>(
                probe_schema, std::vector<Batch>{Batch{.data = probe, .selection = selection}}),
            DrainedBuild(kind, SourceOf(build_schema, build), {0}), {0}, /*prepares=*/true);
        ASSERT_NE(join, nullptr);
        EXPECT_EQ(join->output_schema().get(), probe_schema.get());
        auto batches = Batches(*join, ContextOf(nullptr, batch_size));
        ASSERT_TRUE(batches.ok()) << batches.status().ToString();
        std::size_t next = 0;
        for (int64_t begin = 0; begin < probe->num_rows(); begin += batch_size) {
          const int64_t rows = std::min(batch_size, probe->num_rows() - begin);
          int64_t hits = 0;
          for (int64_t i = begin; i < begin + rows; ++i) {
            hits += rows_kept.contains(i) ? 1 : 0;
          }
          if (hits == 0) {
            continue;  // skipped
          }
          ASSERT_LT(next, batches->size());
          const Batch& out = (*batches)[next++];
          ASSERT_EQ(out.data->num_rows(), rows);
          for (int c = 0; c < 2; ++c) {  // the probe's buffers, sliced
            EXPECT_EQ(out.data->column(c)->data()->buffers[1]->data(),
                      probe->column(c)->data()->buffers[1]->data());
            EXPECT_EQ(out.data->column(c)->offset(), begin);
          }
          if (hits == rows) {
            EXPECT_EQ(out.selection, nullptr);
            continue;
          }
          ASSERT_NE(out.selection, nullptr);
          for (int64_t i = 0; i < rows; ++i) {
            EXPECT_EQ(out.selection->Value(i), rows_kept.contains(begin + i)) << begin + i;
          }
        }
        EXPECT_EQ(next, batches->size());
      }
    }
  }
}

// The NULL keys of every kind. A probe row with a NULL key matches nothing: inner and semi joins
// drop it, an anti join keeps it, a left join pads it, a mark join marks it FALSE. A null-aware
// anti join keeps no row when its build input has a NULL key (a row the build input does not select
// is none of its rows), drops the NULL-key row over a build with rows, and keeps every row over an
// empty build input; a null-aware mark join marks NULL where the key is NULL or the build input
// holds a NULL key, unless it is empty (FALSE), and a mark join is never NULL. A row the probe does
// not select is never kept. Inner and semi joins over a build without rows never open their probe
// input; every other join reads it to its end, also one that keeps no row: an error of its last
// batch is the join's.
TEST_F(HashJoinTest, NullKeyMatrixOfEveryKind) {
  const auto schema = Int64Schema({"k", "id"});
  const std::optional<int64_t> null;
  // Probe ids 0 to 4 in two batches, keys 1, NULL and 2, then 3 and 2, the last one not selected.
  const std::vector<Batch> probe = {
      Batch{.data = BatchOf(schema, {Int64s({1, null, 2}), Int64s({0, 1, 2})}),
            .selection = nullptr},
      Batch{.data = BatchOf(schema, {Int64s({3, 2}), Int64s({3, 4})}),
            .selection = Bools({true, false})}};
  const auto batch = [&](const std::vector<std::optional<int64_t>>& keys,
                         std::shared_ptr<arrow::BooleanArray> selection = nullptr) {
    const std::vector<std::optional<int64_t>> ids(keys.size(), 100);
    return Batch{.data = BatchOf(schema, {Int64s(keys), Int64s(ids)}),
                 .selection = std::move(selection)};
  };
  const std::vector<std::pair<std::string, std::vector<Batch>>> builds = {
      {"2, 2, 3", {batch({2, 2, 3})}},
      {"2, NULL", {batch({2, null})}},
      {"NULL, NULL", {batch({null, null})}},
      {"empty", {}},
      {"2, 3, an unselected NULL", {batch({2, 3, null}, Bools({true, true, false}))}}};
  struct Expected {
    std::vector<std::optional<int64_t>> ids;  // the probe ids of the output rows
    int opens = 1;                            // of the probe input
    std::vector<std::string> marks;           // a mark join's, by output row
  };
  const std::array<plan::JoinKind, 7> kinds = {
      plan::JoinKind::kInner,         plan::JoinKind::kSemi, plan::JoinKind::kAnti,
      plan::JoinKind::kNullAwareAnti, plan::JoinKind::kLeft, plan::JoinKind::kNullAwareMark,
      plan::JoinKind::kMark};
  const std::vector<std::optional<int64_t>> every = {0, 1, 2, 3};  // a mark join's rows
  const std::vector<std::string> no_match = {"false", "false", "false", "false"};
  // Per build, per kind in the order of `kinds`.
  const std::vector<std::array<Expected, 7>> expected = {
      {{{.ids = {2, 2, 3}},
        {.ids = {2, 3}},
        {.ids = {0, 1}},
        {.ids = {0}},
        {.ids = {0, 1, 2, 2, 3}},
        {.ids = every, .marks = {"false", "null", "true", "true"}},
        {.ids = every, .marks = {"false", "false", "true", "true"}}}},
      {{{.ids = {2}},
        {.ids = {2}},
        {.ids = {0, 1, 3}},
        {.ids = {}},
        {.ids = {0, 1, 2, 3}},
        {.ids = every, .marks = {"null", "null", "true", "null"}},
        {.ids = every, .marks = {"false", "false", "true", "false"}}}},
      {{{.ids = {}, .opens = 0},
        {.ids = {}, .opens = 0},
        {.ids = {0, 1, 2, 3}},
        {.ids = {}},
        {.ids = {0, 1, 2, 3}},
        {.ids = every, .marks = {"null", "null", "null", "null"}},
        {.ids = every, .marks = no_match}}},
      {{{.ids = {}, .opens = 0},
        {.ids = {}, .opens = 0},
        {.ids = {0, 1, 2, 3}},
        {.ids = {0, 1, 2, 3}},
        {.ids = {0, 1, 2, 3}},
        {.ids = every, .marks = no_match},
        {.ids = every, .marks = no_match}}},
      {{{.ids = {2, 3}},
        {.ids = {2, 3}},
        {.ids = {0, 1}},
        {.ids = {0}},
        {.ids = {0, 1, 2, 3}},
        {.ids = every, .marks = {"false", "null", "true", "true"}},
        {.ids = every, .marks = {"false", "false", "true", "true"}}}}};
  for (std::size_t b = 0; b < builds.size(); ++b) {
    for (std::size_t k = 0; k < kinds.size(); ++k) {
      // Then with the probe's second batch failing.
      for (const bool failing : {false, true}) {
        SCOPED_TRACE(std::string(plan::ToString(kinds[k])) + " over " + builds[b].first +
                     (failing ? ", the probe failing" : ""));
        auto source = std::make_unique<ScriptedSource>(schema, probe);
        if (failing) {
          source->FailAt(1);
        }
        const ScriptedSource& probed = *source;
        auto join = MakeJoin(
            std::move(source),
            DrainedBuild(kinds[k], std::make_unique<ScriptedSource>(schema, builds[b].second), {0}),
            {0}, /*prepares=*/true);
        ASSERT_NE(join, nullptr);
        ExecContext ctx = ContextOf(nullptr, 2);
        auto result = Drain(*join, ctx);
        const int opens = expected[b][k].opens;
        EXPECT_EQ(probed.opens(), opens);
        if (failing && opens == 1) {
          EXPECT_TRUE(result.status().IsIOError()) << result.status().ToString();
          EXPECT_EQ(probed.pulls(), 2);
          continue;
        }
        ASSERT_TRUE(result.ok()) << result.status().ToString();
        EXPECT_EQ(Int64Column(**result, 1), expected[b][k].ids);
        if (plan::Traits(kinds[k]).appends_mark) {
          std::vector<std::string> marks;
          for (const std::vector<std::string>& row : RowsOf(**result)) {
            marks.push_back(row.at(2));
          }
          EXPECT_EQ(marks, expected[b][k].marks);
        }
        EXPECT_EQ(probed.pulls(), opens * 3);  // both batches and the end, or nothing
      }
    }
  }
  // The unselected NULL key is no NULL of the build input.
  const auto build = DrainedBuild(plan::JoinKind::kNullAwareAnti,
                                  std::make_unique<ScriptedSource>(schema, builds[4].second), {0});
  ExecContext ctx = ContextOf(nullptr);
  ASSERT_TRUE(build->Prepare(ctx).ok());
  EXPECT_FALSE(build->table()->has_null());
  EXPECT_EQ(build->table()->input_rows(), 2);
  build->Release();
}

TEST_F(HashJoinTest, RecordsReassociationRowGuardAtAndAboveTheLimit) {
  const auto schema = Int64Schema({"k"});
  auto ctx = ContextOf(nullptr);
  for (const int64_t limit : {2, 3}) {
    ProfileNode profile(true);
    const auto build = DrainedBuild(SourceOf(schema, {Int64s({1, 2, 3})}), {0}, &profile);
    build->SetBuildRowLimit(limit);
    const auto status = build->Prepare(ctx);
    EXPECT_EQ(status.IsCapacityError(), limit == 2);
    EXPECT_EQ(status.ok(), limit == 3);
    testing::ExpectRuntimeChoice(
        profile, "build_guard", limit == 2 ? "row_limit" : "within_limit",
        limit == 2 ? plan::TraceOutcome::kRejected : plan::TraceOutcome::kApplied,
        {{"limit", limit}, {"rows", 3}});
    build->Release();
  }
}

// A join whose build empties it, an inner or a semi join over a build without rows, ends the chain
// below it: the inner join's build below it is never prepared, and the probe table is never
// scanned. Any other kind reads on, its build prepared first: an anti join over no build row and a
// null-aware anti join over an empty build input keep every row of the join below, and a null-aware
// anti join over a build input with a NULL key keeps none, but reads them all. A mark join marks
// every row of the join below FALSE over either build; a null-aware one, NULL over the NULL key.
TEST_F(HashJoinTest, EmptyBuildsDecidePerKind) {
  const auto pool = MakeThreadPool();
  const auto key = [](int64_t i) -> std::optional<int64_t> { return i % 4; };
  const auto schema = Int64Schema({"k", "id"});
  const std::optional<int64_t> null;
  struct Case {
    plan::JoinKind kind;
    std::vector<std::optional<int64_t>> keys;  // of the build input; none: no batch
    bool empties = false;                      // the join's build empties it
    bool keeps_all = false;                    // else: every row of the join below, or none
    std::string mark;                          // a mark join's, on every row of the join below
  };
  const std::vector<Case> cases = {
      {.kind = plan::JoinKind::kInner, .keys = {}, .empties = true},
      {.kind = plan::JoinKind::kInner, .keys = {null}, .empties = true},
      {.kind = plan::JoinKind::kSemi, .keys = {}, .empties = true},
      {.kind = plan::JoinKind::kSemi, .keys = {null}, .empties = true},
      {.kind = plan::JoinKind::kAnti, .keys = {}, .keeps_all = true},
      {.kind = plan::JoinKind::kAnti, .keys = {null}, .keeps_all = true},
      {.kind = plan::JoinKind::kNullAwareAnti, .keys = {}, .keeps_all = true},
      {.kind = plan::JoinKind::kNullAwareAnti, .keys = {null}},
      {.kind = plan::JoinKind::kNullAwareMark, .keys = {}, .mark = "false"},
      {.kind = plan::JoinKind::kNullAwareMark, .keys = {null}, .mark = "null"},
      {.kind = plan::JoinKind::kMark, .keys = {}, .mark = "false"},
      {.kind = plan::JoinKind::kMark, .keys = {null}, .mark = "false"},
  };
  for (arrow::internal::Executor* executor : Executors(pool.get())) {
    for (const Case& c : cases) {
      SCOPED_TRACE(std::string(plan::ToString(c.kind)) +
                   (c.keys.empty() ? " over no input" : " over NULL") +
                   (executor == nullptr ? ", one thread" : ", pool"));
      const auto probe_table = KeyTable("p", 4, 5, key);
      const auto inner_table = KeyTable("c", 2, 3, key);
      const auto inner = ScanBuild(inner_table, {0});
      std::vector<Batch> batches;
      if (!c.keys.empty()) {
        batches.push_back(
            Batch{.data = BatchOf(schema, {Int64s(c.keys), Int64s({0})}), .selection = nullptr});
      }
      ProfileNode profile(true);
      const auto outer = DrainedBuild(
          c.kind, std::make_unique<ScriptedSource>(schema, std::move(batches)), {0}, &profile);
      // The probe joins `inner` on pk = ck, then `outer` on ck.
      const PartPipeline chain = [probe_table, inner,
                                  outer](int64_t part) -> arrow::Result<std::unique_ptr<Operator>> {
        ARROW_ASSIGN_OR_RAISE(std::unique_ptr<HashJoinOperator> first,
                              HashJoinOperator::Make(std::make_unique<TableScanOperator>(
                                                         probe_table, std::vector<int>{0, 1}, part),
                                                     inner, {0}, BuildSide::kRight, {}, false));
        ARROW_ASSIGN_OR_RAISE(
            std::unique_ptr<HashJoinOperator> second,
            HashJoinOperator::Make(std::move(first), outer, {2}, BuildSide::kRight, {}, false));
        return second;
      };
      auto result = RunUnion(chain, probe_table->num_parts(), {outer, inner}, ContextOf(executor));
      ASSERT_TRUE(result.ok()) << result.status().ToString();
      EXPECT_EQ(inner->table(), nullptr);  // released
      if (c.empties) {
        testing::ExpectRuntimeChoice(profile, "empty_join", "empty_build",
                                     plan::TraceOutcome::kApplied,
                                     {{"rows", 0}, {"skipped_builds", 1}});
        EXPECT_EQ((*result)->num_rows(), 0);
        EXPECT_TRUE(inner_table->scanned_parts().empty());
        EXPECT_TRUE(probe_table->scanned_parts().empty());
        continue;
      }
      EXPECT_EQ(inner_table->scanned_parts(), (std::vector<int64_t>{0, 1}));
      EXPECT_EQ(probe_table->scanned_parts(), (std::vector<int64_t>{0, 1, 2, 3}));
      const Rows below = ReferenceJoin(RowsOf(*probe_table), RowsOf(*inner_table), {0}, {0});
      ASSERT_FALSE(below.empty());
      if (!c.mark.empty()) {
        Rows marked = below;
        for (std::vector<std::string>& row : marked) {
          row.push_back(c.mark);
        }
        EXPECT_EQ(RowsOf(**result), marked);
        continue;
      }
      EXPECT_EQ(RowsOf(**result), c.keeps_all ? below : Rows{});
    }
  }
}

// A one-row join appends its build's single row to every probe row: here an aggregate over an
// empty input, whose SUM of an INTEGER is a NULL HUGEINT, SUM of a DECIMAL(5,2) a NULL
// DECIMAL(38,2), AVG a NULL DOUBLE, MIN of a VARCHAR and MAX of a DATE NULL of their types, and
// COUNT(*) 0, in nullable fields. The probe's columns are slices of its batches, and its selection
// is kept. Over a serial probe input and in a part pipeline, on one thread and on the pool, the
// build's input is drained once.
TEST_F(HashJoinTest, OneRowJoinAppendsAnAggregateOverEmptyInput) {
  const auto pool = MakeThreadPool();
  const auto input_schema =
      arrow::schema({arrow::field("i", arrow::int32()), arrow::field("d", arrow::decimal128(5, 2)),
                     arrow::field("s", arrow::binary()), arrow::field("t", arrow::date32())});
  const auto i = Column(0, "i", LogicalType::kInteger);
  const std::vector<plan::AggregateCall> calls = {
      {.kind = plan::AggKind::kSum, .arg = i, .type = LogicalType::kHugeInt},
      {.kind = plan::AggKind::kSum,
       .arg = Column(1, "d", LogicalType::Decimal(5, 2)),
       .type = LogicalType::Decimal(38, 2)},
      {.kind = plan::AggKind::kAvg, .arg = i, .type = LogicalType::kDouble},
      {.kind = plan::AggKind::kMin,
       .arg = Column(2, "s", LogicalType::kVarchar),
       .type = LogicalType::kVarchar},
      {.kind = plan::AggKind::kMax,
       .arg = Column(3, "t", LogicalType::kDate),
       .type = LogicalType::kDate},
      {.kind = plan::AggKind::kCountStar, .arg = {}, .type = LogicalType::kBigInt}};
  const arrow::DataTypeVector types = {arrow::decimal128(38, 0), arrow::decimal128(38, 2),
                                       arrow::float64(),         arrow::binary(),
                                       arrow::date32(),          arrow::int64()};
  const std::vector<std::string> values = {"null", "null", "null", "null", "null", "0"};
  // The build of the aggregate of an empty input; `drained` is the input.
  const auto build_of = [&](const ScriptedSource** drained) {
    auto empty = std::make_unique<ScriptedSource>(input_schema, std::vector<Batch>{});
    *drained = empty.get();
    return DrainedBuild(plan::JoinKind::kOneRow,
                        std::make_unique<ScalarAggregateOperator>(std::move(empty), calls), {});
  };
  const auto expect_types = [&](const arrow::Schema& schema) {
    ASSERT_EQ(schema.num_fields(), 8);
    for (std::size_t c = 0; c < types.size(); ++c) {
      const auto& field = schema.field(2 + static_cast<int>(c));
      EXPECT_TRUE(field->type()->Equals(*types[c])) << field->type()->ToString();
      EXPECT_TRUE(field->nullable());
    }
  };
  {
    // Over a serial input, in windows of 2 rows: rows 0 and 1, 2 and 3, then 4, which is skipped.
    const auto probe_schema = Int64Schema({"a", "b"});
    const auto probe =
        BatchOf(probe_schema, {Int64s({1, 2, 3, 4, 5}), Int64s({10, 20, 30, 40, 50})});
    const ScriptedSource* drained = nullptr;
    auto join =
        MakeJoin(std::make_unique<ScriptedSource>(
                     probe_schema,
                     std::vector<Batch>{Batch{
                         .data = probe, .selection = Bools({true, false, true, true, false})}}),
                 build_of(&drained), {}, /*prepares=*/true);
    ASSERT_NE(join, nullptr);
    expect_types(*join->output_schema());
    auto batches = Batches(*join, ContextOf(nullptr, 2));
    ASSERT_TRUE(batches.ok()) << batches.status().ToString();
    ASSERT_EQ(batches->size(), 2U);
    for (std::size_t w = 0; w < 2; ++w) {
      const Batch& out = (*batches)[w];
      EXPECT_EQ(out.data->column(0)->data()->buffers[1]->data(),
                probe->column(0)->data()->buffers[1]->data());
      EXPECT_EQ(out.data->column(0)->offset(), static_cast<int64_t>(2 * w));
    }
    ASSERT_NE((*batches)[0].selection, nullptr);
    EXPECT_TRUE((*batches)[0].selection->Value(0));
    EXPECT_FALSE((*batches)[0].selection->Value(1));
    EXPECT_EQ((*batches)[1].selection, nullptr);
    EXPECT_EQ(RowsOf(join->output_schema(), *batches),
              ReferenceOneRow(Rows{{"1", "10"}, {"3", "30"}, {"4", "40"}}, values));
    EXPECT_EQ(drained->opens(), 1);
  }
  for (arrow::internal::Executor* executor : Executors(pool.get())) {
    SCOPED_TRACE(executor == nullptr ? "one thread" : "pool");
    // In a part pipeline over a Filter (a selection) of 3 parts: pk > 2.
    const auto table =
        KeyTable("p", 3, 4, [](int64_t row) -> std::optional<int64_t> { return row; });
    const ScriptedSource* drained = nullptr;
    const auto build = build_of(&drained);
    const PartPipeline pipeline =
        [table, build](int64_t part) -> arrow::Result<std::unique_ptr<Operator>> {
      ARROW_ASSIGN_OR_RAISE(
          std::unique_ptr<HashJoinOperator> join,
          HashJoinOperator::Make(
              std::make_unique<FilterOperator>(
                  std::make_unique<TableScanOperator>(table, std::vector<int>{0, 1}, part),
                  std::vector<plan::Predicate>{
                      testing::Compare(Column(0, "pk", LogicalType::kBigInt), plan::CompareOp::kGt,
                                       testing::BigInt(2))}),
              build, {}, BuildSide::kRight, {}, false));
      return join;
    };
    expect_types(*SchemaOf(pipeline));
    auto result = RunUnion(pipeline, table->num_parts(), {build}, ContextOf(executor, 3));
    ASSERT_TRUE(result.ok()) << result.status().ToString();
    EXPECT_EQ(build->table(), nullptr);  // released, its values with it
    EXPECT_EQ(build->values(), nullptr);
    Rows probe_rows;
    for (const std::vector<std::string>& row : RowsOf(*table)) {
      if (std::stoll(row[0]) > 2) {
        probe_rows.push_back(row);
      }
    }
    EXPECT_EQ(RowsOf(**result), ReferenceOneRow(probe_rows, values));
    EXPECT_EQ(drained->opens(), 1);
  }
}

// A one-row join's build of no row or of two rows is a bare NotImplemented, a planner bug (SQL
// plans only an aggregate without groups there) that exits 70 as an internal error, with no
// SqlErrorDetail, from Prepare: before any probe part runs or any probe input opens, for a drained
// build input and one of parts. The build then holds nothing.
TEST_F(HashJoinTest, OneRowBuildOfAnotherCountIsAnInternalError) {
  const auto schema = Int64Schema({"x", "y"});
  const auto row = [](int64_t i) -> std::optional<int64_t> { return i; };
  for (const int64_t rows : {0, 2}) {
    SCOPED_TRACE(rows);
    // Drained, under the probes of a part pipeline.
    std::vector<Batch> batches;
    if (rows > 0) {
      batches.push_back(
          Batch{.data = BatchOf(schema, {Int64s({7, 8}), Int64s({70, 80})}), .selection = nullptr});
    }
    const auto probe_table = KeyTable("p", 3, 2, row);
    const auto drained = DrainedBuild(plan::JoinKind::kOneRow,
                                      std::make_unique<ScriptedSource>(schema, batches), {});
    auto result = RunUnion(ProbePipeline(probe_table, drained, {}), probe_table->num_parts(),
                           {drained}, ContextOf(nullptr));
    EXPECT_TRUE(result.status().IsNotImplemented()) << result.status().ToString();
    EXPECT_EQ(plan::GetSqlError(result.status()), nullptr);
    EXPECT_TRUE(probe_table->scanned_parts().empty());
    EXPECT_EQ(drained->table(), nullptr);
    EXPECT_EQ(drained->columns(), nullptr);
    EXPECT_EQ(drained->values(), nullptr);
    // From the parts of a table (rows parts of one row), under a probe over a serial input.
    auto source = SourceOf(schema, {Int64s({1}), Int64s({2})});
    const ScriptedSource& probed = *source;
    const auto scanned = ScanBuild(plan::JoinKind::kOneRow, KeyTable("b", rows, 1, row), {});
    auto join = MakeJoin(std::move(source), scanned, {}, /*prepares=*/true);
    ASSERT_NE(join, nullptr);
    ExecContext ctx = ContextOf(nullptr);
    auto serial = Drain(*join, ctx);
    EXPECT_TRUE(serial.status().IsNotImplemented()) << serial.status().ToString();
    EXPECT_EQ(probed.opens(), 0);
    EXPECT_EQ(scanned->table(), nullptr);
    EXPECT_EQ(scanned->columns(), nullptr);
  }
}

// A one-row join whose VARCHAR values are long appends them to windows of fewer rows than
// batch_size (OneRowValues::rows: at most 1 MiB of values per window, the bytes of every VARCHAR
// column counted, one row at least). Every batch out is valid: its value columns are as long as
// its probe columns, slices of the one buffer the build made. With a probe selection and without,
// every selected probe row comes out once, in order, with the values.
TEST_F(HashJoinTest, OneRowWindowsOfLongValuesHoldFewerRows) {
  const auto probe_schema = Int64Schema({"a", "b"});
  const std::optional<int64_t> null;
  const auto probe = BatchOf(probe_schema, {Int64s({0, 1, 2, 3, 4, 5, 6, 7, 8, 9}),
                                            Int64s({10, 11, 12, 13, 14, 15, 16, 17, 18, 19})});
  // In windows of 3 rows: rows 0 and 2, none, all three, none.
  const auto selection = Bools({true, false, true, false, false, false, true, true, true, false});
  struct Case {
    std::size_t bytes;             // of each VARCHAR value
    int values;                    // the VARCHAR columns, before a NULL BIGINT one
    int64_t rows;                  // of a window at batch_size 8
    std::size_t windows;           // the batches out without a selection
    std::size_t selected_windows;  // and with it
  };
  // 1 MiB holds one value of 300 KiB 3 times, two of them once, and one of 1.5 MiB not once (a
  // window still has a row).
  for (const Case& c : {Case{.bytes = std::size_t{300} * 1024,
                             .values = 1,
                             .rows = 3,
                             .windows = 4,
                             .selected_windows = 2},
                        Case{.bytes = std::size_t{300} * 1024,
                             .values = 2,
                             .rows = 1,
                             .windows = 10,
                             .selected_windows = 5},
                        Case{.bytes = std::size_t{1536} * 1024,
                             .values = 1,
                             .rows = 1,
                             .windows = 10,
                             .selected_windows = 5}}) {
    const std::string value(c.bytes, 'v');
    arrow::FieldVector build_fields;
    arrow::ArrayVector build_columns;
    for (int v = 0; v < c.values; ++v) {
      build_fields.push_back(arrow::field("l" + std::to_string(v), arrow::binary()));
      build_columns.push_back(Strings({value}));
    }
    build_fields.push_back(arrow::field("n", arrow::int64()));
    build_columns.push_back(Int64s({null}));
    const auto build_schema = arrow::schema(build_fields);
    for (const bool selected : {false, true}) {
      SCOPED_TRACE(std::to_string(c.values) + " values of " + std::to_string(c.bytes) + " bytes" +
                   (selected ? ", selected" : ""));
      auto join = MakeJoin(
          std::make_unique<ScriptedSource>(
              probe_schema, std::vector<Batch>{Batch{.data = probe,
                                                     .selection = selected ? selection : nullptr}}),
          DrainedBuild(plan::JoinKind::kOneRow, SourceOf(build_schema, build_columns), {}), {},
          /*prepares=*/true);
      ASSERT_NE(join, nullptr);
      auto batches = Batches(*join, ContextOf(nullptr, 8));
      ASSERT_TRUE(batches.ok()) << batches.status().ToString();
      ASSERT_EQ(batches->size(), selected ? c.selected_windows : c.windows);
      std::vector<int64_t> ids;  // the probe's a of the rows out
      for (const Batch& out : *batches) {
        const arrow::Status valid = out.data->ValidateFull();
        ASSERT_TRUE(valid.ok()) << valid.ToString();
        EXPECT_LE(out.data->num_rows(), c.rows);
        for (int v = 2; v < 2 + c.values; ++v) {
          EXPECT_EQ(out.data->column(v)->data()->buffers[2]->data(),
                    batches->front().data->column(v)->data()->buffers[2]->data());
        }
        auto rows = Materialize(out, arrow::default_memory_pool());
        ASSERT_TRUE(rows.ok()) << rows.status().ToString();
        const auto& a = static_cast<const arrow::Int64Array&>(*(*rows)->column(0));
        for (int64_t r = 0; r < (*rows)->num_rows(); ++r) {
          ids.push_back(a.Value(r));
          for (int v = 2; v < 2 + c.values; ++v) {
            EXPECT_TRUE(static_cast<const arrow::BinaryArray&>(*(*rows)->column(v)).GetView(r) ==
                        value)
                << a.Value(r);
          }
          EXPECT_TRUE((*rows)->column(2 + c.values)->IsNull(r)) << a.Value(r);
        }
      }
      const std::vector<int64_t> expected =
          selected ? std::vector<int64_t>{0, 2, 6, 7, 8}
                   : std::vector<int64_t>{0, 1, 2, 3, 4, 5, 6, 7, 8, 9};
      EXPECT_EQ(ids, expected);
    }
  }
}

// A one-row join's values, from the budget's pool, are held while its probes run, and go with its
// build's table: once the sink's parts are done (a part pipeline), or at the end of the input of a
// probe that prepares its build, which lets go of them too; both before Close. Every batch out is
// dropped as it comes, so nothing else holds the values. On one thread and on the pool.
TEST_F(HashJoinTest, OneRowValuesGoWithTheirBuild) {
  const auto pool = MakeThreadPool();
  const auto build_schema =
      arrow::schema({arrow::field("s", arrow::binary()), arrow::field("n", arrow::int64())});
  const auto table = KeyTable("p", 3, 4, [](int64_t i) -> std::optional<int64_t> { return i; });
  // Pulls `op` to its end, dropping every batch: the rows they selected.
  const auto rest = [](Operator& op) -> arrow::Result<int64_t> {
    int64_t rows = 0;
    while (true) {
      ARROW_ASSIGN_OR_RAISE(const Batch batch, op.Next());
      if (batch.end()) {
        return rows;
      }
      rows += batch.selected_rows();
    }
  };
  for (arrow::internal::Executor* executor : Executors(pool.get())) {
    for (const bool in_parts : {true, false}) {
      SCOPED_TRACE(std::string(in_parts ? "part pipeline" : "serial probe") +
                   (executor == nullptr ? ", one thread" : ", pool"));
      MemoryBudget budget(std::nullopt);
      ExecContext ctx = ContextOf(executor, 3, &budget);
      const auto build = DrainedBuild(
          plan::JoinKind::kOneRow, SourceOf(build_schema, {Strings({"value"}), Int64s({7})}), {});
      std::unique_ptr<Operator> op;
      if (in_parts) {
        const PartPipeline pipeline = ProbePipeline(table, build, {});
        op = std::make_unique<BuildsFirstOperator>(
            std::make_unique<PartUnionOperator>(pipeline, table->num_parts(), SchemaOf(pipeline),
                                                std::nullopt),
            std::vector<std::shared_ptr<JoinBuild>>{build});
      } else {
        op = MakeJoin(SourceOf(Int64Schema({"a"}), {Int64s({1, 2, 3, 4, 5})}), build, {},
                      /*prepares=*/true);
      }
      ASSERT_NE(op, nullptr);
      ASSERT_TRUE(op->Open(ctx).ok());
      int64_t rows = 0;
      {
        auto first = op->Next();
        ASSERT_TRUE(first.ok() && !first->end());
        rows += first->selected_rows();
        EXPECT_NE(build->values(), nullptr);
      }
      auto more = rest(*op);
      ASSERT_TRUE(more.ok()) << more.status().ToString();
      EXPECT_EQ(rows + *more, in_parts ? 12 : 5);
      EXPECT_EQ(build->values(), nullptr);
      EXPECT_EQ(budget.bytes_allocated(), 0);
      EXPECT_TRUE(op->Close().ok());
    }
  }
}

// Joins of every kind chain in one probe pipeline (the outermost build prepared first), and a semi
// join's pipeline is the input of an inner join's build, which takes its batches (they keep the
// probe's schema): both give the nested-loop reference, on one thread and on the pool.
TEST_F(HashJoinTest, NestedBuildsAndChainsOfEveryKind) {
  const auto pool = MakeThreadPool();
  const auto t1 = KeyTable("a", 4, 5, [](int64_t i) { return i % 6; });
  const auto t2 = KeyTable("b", 3, 4, [](int64_t i) { return i % 7; });
  const auto t3 = KeyTable("c", 2, 3, [](int64_t i) { return i % 5; });
  const std::vector<plan::AggregateCall> count_star = {
      {.kind = plan::AggKind::kCountStar, .arg = {}, .type = LogicalType::kBigInt}};
  for (arrow::internal::Executor* executor : Executors(pool.get())) {
    SCOPED_TRACE(executor == nullptr ? "one thread" : "pool");
    ExecContext ctx = ContextOf(executor);
    {
      // t1 semi t2 on ak = bk, anti t3 on aid = ck, then the row of COUNT(*) over t3.
      const auto semi = ScanBuild(plan::JoinKind::kSemi, t2, {0});
      const auto anti = ScanBuild(plan::JoinKind::kAnti, t3, {0});
      const auto one_row = DrainedBuild(
          plan::JoinKind::kOneRow,
          std::make_unique<ScalarAggregateOperator>(
              std::make_unique<TableScanOperator>(t3, std::vector<int>{0, 1}, std::nullopt),
              count_star),
          {});
      const PartPipeline chain =
          [t1, semi, anti, one_row](int64_t part) -> arrow::Result<std::unique_ptr<Operator>> {
        ARROW_ASSIGN_OR_RAISE(std::unique_ptr<HashJoinOperator> first,
                              HashJoinOperator::Make(std::make_unique<TableScanOperator>(
                                                         t1, std::vector<int>{0, 1}, part),
                                                     semi, {0}, BuildSide::kRight, {}, false));
        ARROW_ASSIGN_OR_RAISE(
            std::unique_ptr<HashJoinOperator> second,
            HashJoinOperator::Make(std::move(first), anti, {1}, BuildSide::kRight, {}, false));
        ARROW_ASSIGN_OR_RAISE(
            std::unique_ptr<HashJoinOperator> third,
            HashJoinOperator::Make(std::move(second), one_row, {}, BuildSide::kRight, {}, false));
        return third;
      };
      const Rows expected = ReferenceOneRow(
          ReferenceFilter(
              plan::JoinKind::kAnti,
              ReferenceFilter(plan::JoinKind::kSemi, RowsOf(*t1), RowsOf(*t2), {0}, {0}),
              RowsOf(*t3), {1}, {0}),
          {"6"});
      ASSERT_FALSE(expected.empty());
      auto result = RunUnion(chain, t1->num_parts(), {one_row, anti, semi}, ctx);
      ASSERT_TRUE(result.ok()) << result.status().ToString();
      EXPECT_EQ(RowsOf(**result), expected);
    }
    {
      // t1 joins (t2 semi t3 on bid = ck) on ak = bk.
      const auto semi = ScanBuild(plan::JoinKind::kSemi, t3, {0});
      const PartPipeline middle = ProbePipeline(t2, semi, {1});
      const auto outer = std::make_shared<JoinBuild>(
          SpecOf(SchemaOf(middle), {Column(0, "bk", LogicalType::kBigInt)}), middle,
          t2->num_parts(), std::vector<std::shared_ptr<JoinBuild>>{semi}, nullptr,
          plan::JoinKind::kInner);
      const Rows expected = ReferenceJoin(
          RowsOf(*t1), ReferenceFilter(plan::JoinKind::kSemi, RowsOf(*t2), RowsOf(*t3), {1}, {0}),
          {0}, {0});
      ASSERT_FALSE(expected.empty());
      auto result = RunUnion(ProbePipeline(t1, outer, {0}), t1->num_parts(), {outer}, ctx);
      ASSERT_TRUE(result.ok()) << result.status().ToString();
      EXPECT_EQ(RowsOf(**result), expected);
      EXPECT_EQ(semi->table(), nullptr);
    }
  }
}

// A semi, anti or null-aware anti probe adds find when it looks keys up, and nothing else; when it
// keeps every row or none without a lookup (an anti join over no build row, a null-aware anti join
// over an empty build input or one with a NULL key), not even find. With residuals (v < 9) a semi
// or anti probe adds gather (its candidate pairs) and residual. A left probe adds find and gather,
// window_rows on its 1:1 path, and residual with residuals. A one-row probe adds gather, never
// find, and its build's finish makes its values. A mark probe marks every row: it adds find, and
// with residuals gather and residual, as a semi probe does; over a build of NULL keys alone, which
// holds no row, nothing.
TEST_F(HashJoinTest, ProfilesOfEveryKind) {
  const auto schema = Int64Schema({"k", "v"});
  const std::optional<int64_t> null;
  struct Case {
    plan::JoinKind kind;
    std::vector<std::optional<int64_t>> build;  // the keys of the build input
    bool residual = false;
    bool find = false;
    bool gather = false;
    bool window_rows = false;
    int64_t rows = 0;  // of the probe's 4
  };
  const std::vector<Case> cases = {
      {.kind = plan::JoinKind::kSemi, .build = {1, 2}, .find = true, .rows = 2},
      {.kind = plan::JoinKind::kAnti, .build = {1, 2}, .find = true, .rows = 2},
      {.kind = plan::JoinKind::kAnti, .build = {null}, .rows = 4},
      {.kind = plan::JoinKind::kNullAwareAnti, .build = {1, 2}, .find = true, .rows = 1},
      {.kind = plan::JoinKind::kNullAwareAnti, .build = {}, .rows = 4},
      {.kind = plan::JoinKind::kNullAwareAnti, .build = {1, null}, .rows = 0},
      {.kind = plan::JoinKind::kOneRow, .build = {5}, .gather = true, .rows = 4},
      {.kind = plan::JoinKind::kSemi,
       .build = {1, 2},
       .residual = true,
       .find = true,
       .gather = true,
       .rows = 2},
      {.kind = plan::JoinKind::kAnti,
       .build = {1, 2},
       .residual = true,
       .find = true,
       .gather = true,
       .rows = 2},
      {.kind = plan::JoinKind::kLeft,
       .build = {1, 2},
       .find = true,
       .gather = true,
       .window_rows = true,
       .rows = 4},
      {.kind = plan::JoinKind::kLeft, .build = {1, 1, 2}, .find = true, .gather = true, .rows = 5},
      {.kind = plan::JoinKind::kLeft,
       .build = {1, 2},
       .residual = true,
       .find = true,
       .gather = true,
       .rows = 4},
      {.kind = plan::JoinKind::kMark, .build = {1, 2}, .find = true, .rows = 4},
      {.kind = plan::JoinKind::kMark, .build = {null}, .rows = 4},
      {.kind = plan::JoinKind::kMark,
       .build = {1, 2},
       .residual = true,
       .find = true,
       .gather = true,
       .rows = 4},
  };
  for (const Case& c : cases) {
    SCOPED_TRACE(std::string(plan::ToString(c.kind)) + " over " + std::to_string(c.build.size()) +
                 " rows" + (c.residual ? ", a residual" : ""));
    const bool one_row = c.kind == plan::JoinKind::kOneRow;
    std::vector<Batch> batches;
    if (!c.build.empty()) {
      const std::vector<std::optional<int64_t>> values(c.build.size(), 7);
      batches.push_back(
          Batch{.data = BatchOf(schema, {Int64s(c.build), Int64s(values)}), .selection = nullptr});
    }
    ProfileNode build_node;
    ProfileNode probe_node;
    const std::vector<int> keys = one_row ? std::vector<int>{} : std::vector<int>{0};
    std::vector<plan::ExprPtr> residual;
    if (c.residual) {
      residual.push_back(Condition(plan::CompareOp::kLt, 9, ColumnAt(3, LogicalType::kBigInt)));
    }
    auto join = MakeJoin(
        SourceOf(schema, {Int64s({1, 2, 3, null}), Int64s({0, 1, 2, 3})}),
        DrainedBuild(c.kind, std::make_unique<ScriptedSource>(schema, batches), keys, &build_node),
        keys, /*prepares=*/true, BuildSide::kRight, std::move(residual));
    ASSERT_NE(join, nullptr);
    join->set_profile(&probe_node);
    ExecContext ctx = ContextOf(nullptr);
    auto result = Drain(*join, ctx);
    ASSERT_TRUE(result.ok()) << result.status().ToString();
    EXPECT_EQ((*result)->num_rows(), c.rows);
    EXPECT_EQ(MetricOf(probe_node, "find").has_value(), c.find);
    EXPECT_EQ(MetricOf(probe_node, "gather").has_value(), c.gather);
    EXPECT_EQ(MetricOf(probe_node, "window_rows").has_value(), c.window_rows);
    EXPECT_EQ(MetricOf(probe_node, "residual").has_value(), c.residual);
    // The candidate pairs the residual (over the build's v, no key) meets: one for each of keys 1
    // and 2.
    EXPECT_EQ(MetricOf(probe_node, "pairs"), c.residual ? std::optional<int64_t>(2) : std::nullopt);
    EXPECT_TRUE(MetricOf(build_node, "finish").has_value());
    if (one_row) {
      EXPECT_EQ(build_node.rows(), 1);
    }
  }
}

// ---- residuals over candidate pairs, and left joins ----

// The residuals of a semi, anti, mark or left join decide which candidates (the build rows of a
// probe row's key) are matches: here b.v > p.a over key 1's build rows across two parts (v 10, 20,
// NULL and 30; NULL is false). Semi keeps each row with a passing pair, anti each selected row
// without one, mark marks each selected row, TRUE with a passing pair and else FALSE, left gives
// every passing pair and pads each row without one once; inner, the control, gives every passing
// pair. A row without candidates (key 4, a NULL key) never meets the residual,
// and the row the probe does not select never comes out. Batches of 1, 2 or 3 pairs split a row's
// candidates; on one thread and on the pool.
TEST_F(HashJoinTest, ResidualsOverCandidatePairsWithDuplicateKeys) {
  const auto pool = MakeThreadPool();
  const std::optional<int64_t> null;
  const auto build_schema = Int64Schema({"bk", "v"});
  const auto build_table = std::make_shared<MemoryTable>(
      build_schema,
      arrow::RecordBatchVector{
          BatchOf(build_schema, {Int64s({1, 2, 1}), Int64s({10, 5, 20})}),
          BatchOf(build_schema, {Int64s({1, 3, 2, 1}), Int64s({null, null, 7, 30})})},
      /*split=*/true);
  const auto probe_schema = Int64Schema({"pk", "a"});
  const auto probe = BatchOf(probe_schema, {Int64s({1, 1, 2, 3, 4, null, 1, 1, 1}),
                                            Int64s({15, 35, 6, 0, 0, 0, null, 5, 0})});
  const auto selection = Bools({true, true, true, true, true, true, true, true, false});
  Rows probe_rows = RowsOf(probe);
  probe_rows.pop_back();  // the row not selected
  // Over a pair: the probe's pk and a, then the build's bk and v.
  const plan::ExprPtr above = Comparison(plan::CompareOp::kGt, ColumnAt(3, LogicalType::kBigInt),
                                         ColumnAt(1, LogicalType::kBigInt));
  const Residual holds = [](const std::vector<std::string>& p,
                            const std::vector<std::string>& b) -> std::optional<bool> {
    if (p[1] == "null" || b[1] == "null") {
      return std::nullopt;
    }
    return std::stoll(b[1]) > std::stoll(p[1]);
  };
  // 6 pairs pass, of the probe rows 0, 2 and 7; rows 1, 3 and 6 have candidates, none passing.
  const std::vector<std::pair<plan::JoinKind, std::size_t>> kinds = {{plan::JoinKind::kInner, 6},
                                                                     {plan::JoinKind::kSemi, 3},
                                                                     {plan::JoinKind::kAnti, 5},
                                                                     {plan::JoinKind::kMark, 8},
                                                                     {plan::JoinKind::kLeft, 11}};
  for (arrow::internal::Executor* executor : Executors(pool.get())) {
    for (const auto& [kind, size] : kinds) {
      const Rows expected = ReferenceOf(kind, probe_rows, RowsOf(*build_table), {0}, {0}, 2, holds);
      ASSERT_EQ(expected.size(), size);
      for (const int64_t batch_size : {1, 2, 3, 64}) {
        SCOPED_TRACE(std::string(plan::ToString(kind)) + ", batch size " +
                     std::to_string(batch_size) +
                     (executor == nullptr ? ", one thread" : ", pool"));
        auto join = MakeJoin(
            std::make_unique<ScriptedSource>(
                probe_schema, std::vector<Batch>{Batch{.data = probe, .selection = selection}}),
            ScanBuild(kind, build_table, {0}), {0}, /*prepares=*/true, BuildSide::kRight, {above});
        ASSERT_NE(join, nullptr);
        auto batches = Batches(*join, ContextOf(executor, batch_size));
        ASSERT_TRUE(batches.ok()) << batches.status().ToString();
        for (const Batch& batch : *batches) {
          EXPECT_LE(batch.data->num_rows(), batch_size);
        }
        EXPECT_EQ(RowsOf(join->output_schema(), *batches), expected);
      }
    }
  }
}

// Every candidate pair meets the residuals, with no early stop once a row has a match: over the
// probe row (k 1, v 2) and the build rows (1, 1) and (1, 2^62), in either order, w * v > 0 raises
// the overflow of the second pair in semi, anti, mark, left and inner joins alike, at any batch
// size, as DuckDB 1.5.6 does. A residual meets only the pairs the ones before it passed: w - v < 0
// first leaves the pair of w 1, so the product raises nothing (semi keeps the row, anti drops it,
// mark marks it TRUE, left and inner give that pair, as in DuckDB); the product first raises the
// overflow.
TEST_F(HashJoinTest, ResidualErrorsDoNotDependOnTheBatchSize) {
  constexpr int64_t kTwoTo62 = 4611686018427387904;
  const auto probe_schema = Int64Schema({"k", "v"});
  const auto build_schema = Int64Schema({"bk", "w"});
  // Over a pair: the probe's k and v, then the build's bk and w.
  const plan::ExprPtr product =
      Condition(plan::CompareOp::kGt, 0,
                Times(ColumnAt(3, LogicalType::kBigInt), ColumnAt(1, LogicalType::kBigInt)));
  const plan::ExprPtr difference =
      Condition(plan::CompareOp::kLt, 0,
                Minus(ColumnAt(3, LogicalType::kBigInt), ColumnAt(1, LogicalType::kBigInt)));
  for (const bool reversed : {false, true}) {
    const std::vector<std::optional<int64_t>> w =
        reversed ? std::vector<std::optional<int64_t>>{kTwoTo62, 1}
                 : std::vector<std::optional<int64_t>>{1, kTwoTo62};
    for (const plan::JoinKind kind :
         {plan::JoinKind::kInner, plan::JoinKind::kSemi, plan::JoinKind::kAnti,
          plan::JoinKind::kMark, plan::JoinKind::kLeft}) {
      for (const int64_t batch_size : {1, 2, 64}) {
        SCOPED_TRACE(std::string(plan::ToString(kind)) + (reversed ? ", 2^62 first" : "") +
                     ", batch size " + std::to_string(batch_size));
        const auto run = [&](std::vector<plan::ExprPtr> residual) {
          auto join = MakeJoin(
              SourceOf(probe_schema, {Int64s({1}), Int64s({2})}),
              DrainedBuild(kind, SourceOf(build_schema, {Int64s({1, 1}), Int64s(w)}), {0}), {0},
              /*prepares=*/true, BuildSide::kRight, std::move(residual));
          EXPECT_NE(join, nullptr);
          ExecContext ctx = ContextOf(nullptr, batch_size);
          return Drain(*join, ctx);
        };
        const auto overflow = run({product});
        EXPECT_TRUE(overflow.status().IsExecutionError()) << overflow.status().ToString();
        EXPECT_TRUE(run({product, difference}).status().IsExecutionError());
        const auto narrowed = run({difference, product});
        ASSERT_TRUE(narrowed.ok()) << narrowed.status().ToString();
        Rows expected;
        if (kind == plan::JoinKind::kSemi) {
          expected = {{"1", "2"}};
        } else if (kind == plan::JoinKind::kMark) {
          expected = {{"1", "2", "true"}};
        } else if (kind != plan::JoinKind::kAnti) {
          expected = {{"1", "2", "1", "1"}};
        }
        EXPECT_EQ(RowsOf(**narrowed), expected);
      }
    }
  }
}

// Residuals that read no build column but its keys meet one candidate pair per probe row in a semi,
// anti or mark join, a pair that stands for the row's others (ADR 0022's E2c): every candidate
// holds the row's key, so each pair gives the residuals the same values. The build has 2 parts: 40
// rows of key 1, 20 in each, 3 of key 2, 1 of key 3 and a NULL key. The probe rows of keys 1, 2 and
// 3 and the one of a NULL v have candidates; those of key 4 and a NULL key, and the row the probe
// does not select, have none. These residuals give the reference's rows with `pairs` 5, at every
// batch size, on one thread and on the pool:
// - all pass (bk >= pk), none pass (bk > pk);
// - mixed arithmetic with a NULL operand (bk * 10 > v);
// - the probe's columns alone (v > 2);
// - two residuals in order (v > 0, then bk < v).
// w > v reads w, a build column that is no key: the control meets every candidate, 124 pairs, as
// left joins do; at every batch size but the largest, some row's 40 candidates span two chunks or
// more. The key stays small because every run of the control and of the left join walks all its
// pairs: with 1,000 rows of key 1 the test outran its timeout under ASan.
TEST_F(HashJoinTest, ResidualsOverTheBuildKeysMeetOneCandidatePerRow) {
  const auto pool = MakeThreadPool();
  const std::optional<int64_t> null;
  const auto build_schema = Int64Schema({"bk", "w"});
  std::vector<std::optional<int64_t>> keys0(20, 1);
  std::vector<std::optional<int64_t>> w0(20);
  std::ranges::iota(w0, int64_t{0});
  keys0.insert(keys0.end(), {2, 2, null});
  w0.insert(w0.end(), {7, 8, 0});
  std::vector<std::optional<int64_t>> keys1(20, 1);
  std::vector<std::optional<int64_t>> w1(20);
  std::ranges::iota(w1, int64_t{20});
  keys1.insert(keys1.end(), {2, 3});
  w1.insert(w1.end(), {9, 5});
  const auto build_table = std::make_shared<MemoryTable>(
      build_schema,
      arrow::RecordBatchVector{BatchOf(build_schema, {Int64s(keys0), Int64s(w0)}),
                               BatchOf(build_schema, {Int64s(keys1), Int64s(w1)})},
      /*split=*/true);
  const auto probe_schema = Int64Schema({"pk", "v"});
  const auto probe = BatchOf(
      probe_schema, {Int64s({1, 1, 2, 3, 4, null, 1, 1}), Int64s({0, 5, 1, 40, 0, 0, 0, null})});
  const auto selection = Bools({true, true, true, true, true, true, false, true});
  Rows probe_rows = RowsOf(probe);
  probe_rows.erase(probe_rows.begin() + 6);  // the row not selected
  // Over a pair: the probe's pk and v, then the build's bk and w.
  const auto pk = [] { return ColumnAt(0, LogicalType::kBigInt); };
  const auto v = [] { return ColumnAt(1, LogicalType::kBigInt); };
  const auto bk = [] { return ColumnAt(2, LogicalType::kBigInt); };
  const auto w = [] { return ColumnAt(3, LogicalType::kBigInt); };
  // A cell as a number; NULL as std::nullopt.
  const auto number = [](const std::string& cell) -> std::optional<int64_t> {
    return cell == "null" ? std::nullopt : std::optional(std::stoll(cell));
  };
  struct Run {
    std::string name;
    std::vector<plan::ExprPtr> residual;
    Residual holds;
    bool alike = true;
  };
  const std::vector<Run> runs = {
      {.name = "bk >= pk",
       .residual = {Comparison(plan::CompareOp::kGe, bk(), pk())},
       .holds = [&number](const std::vector<std::string>& p, const std::vector<std::string>& b)
           -> std::optional<bool> { return *number(b[0]) >= *number(p[0]); }},
      {.name = "bk > pk",
       .residual = {Comparison(plan::CompareOp::kGt, bk(), pk())},
       .holds = [&number](const std::vector<std::string>& p, const std::vector<std::string>& b)
           -> std::optional<bool> { return *number(b[0]) > *number(p[0]); }},
      {.name = "bk * 10 > v",
       .residual = {Comparison(plan::CompareOp::kGt, Times(bk(), ConstantOf(10)), v())},
       .holds = [&number](const std::vector<std::string>& p,
                          const std::vector<std::string>& b) -> std::optional<bool> {
         if (!number(p[1]).has_value()) {
           return std::nullopt;
         }
         return *number(b[0]) * 10 > *number(p[1]);
       }},
      {.name = "v > 2",
       .residual = {Condition(plan::CompareOp::kGt, 2, v())},
       .holds = [&number](const std::vector<std::string>& p,
                          const std::vector<std::string>& /*b*/) -> std::optional<bool> {
         if (!number(p[1]).has_value()) {
           return std::nullopt;
         }
         return *number(p[1]) > 2;
       }},
      {.name = "v > 0, then bk < v",
       .residual = {Condition(plan::CompareOp::kGt, 0, v()),
                    Comparison(plan::CompareOp::kLt, bk(), v())},
       .holds = [&number](const std::vector<std::string>& p,
                          const std::vector<std::string>& b) -> std::optional<bool> {
         if (!number(p[1]).has_value()) {
           return std::nullopt;
         }
         return *number(p[1]) > 0 && *number(b[0]) < *number(p[1]);
       }},
      {.name = "w > v (control)",
       .residual = {Comparison(plan::CompareOp::kGt, w(), v())},
       .holds = [&number](const std::vector<std::string>& p,
                          const std::vector<std::string>& b) -> std::optional<bool> {
         if (!number(p[1]).has_value()) {
           return std::nullopt;
         }
         return *number(b[1]) > *number(p[1]);
       },
       .alike = false},
  };
  for (arrow::internal::Executor* executor : Executors(pool.get())) {
    for (const Run& run : runs) {
      for (const plan::JoinKind kind :
           {plan::JoinKind::kSemi, plan::JoinKind::kAnti, plan::JoinKind::kMark,
            plan::JoinKind::kLeft, plan::JoinKind::kInner}) {
        const Rows expected =
            ReferenceOf(kind, probe_rows, RowsOf(*build_table), {0}, {0}, 2, run.holds);
        const bool one_pair =
            run.alike && (kind == plan::JoinKind::kSemi || kind == plan::JoinKind::kAnti ||
                          kind == plan::JoinKind::kMark);
        for (const int64_t batch_size : {1, 2, 3, 7, 64, 65536}) {
          SCOPED_TRACE(run.name + ", " + std::string(plan::ToString(kind)) + ", batch size " +
                       std::to_string(batch_size) +
                       (executor == nullptr ? ", one thread" : ", pool"));
          ProfileNode profile;
          auto join = MakeJoin(
              std::make_unique<ScriptedSource>(
                  probe_schema, std::vector<Batch>{Batch{.data = probe, .selection = selection}}),
              ScanBuild(kind, build_table, {0}), {0}, /*prepares=*/true, BuildSide::kRight,
              run.residual);
          ASSERT_NE(join, nullptr);
          join->set_profile(&profile);
          auto batches = Batches(*join, ContextOf(executor, batch_size));
          ASSERT_TRUE(batches.ok()) << batches.status().ToString();
          EXPECT_EQ(RowsOf(join->output_schema(), *batches), expected);
          const auto pairs = MetricOf(profile, "pairs");
          if (kind == plan::JoinKind::kMark && !one_pair) {
            // A total residual can stop at a witness. Batch size controls the speculative window.
            EXPECT_LT(pairs, 124);
          } else {
            EXPECT_EQ(pairs, one_pair ? 5 : 124);
          }
        }
      }
    }
  }
}

// An alike row takes one slot. The data is CandidatePairsCountAgainstTheLimit's: 64 probe rows and
// 1,000 build rows of key 1, under a limit of 128 KiB, where 64,000 pairs would not fit. bk <= v
// reads only the build's key: at a batch size of 65,536, semi keeps the 63 rows of v 1 to 63, anti
// the row of v 0, and mark marks all 64. A left join with the same residual meets every pair and
// still runs out of memory.
TEST_F(HashJoinTest, AlikeCandidatesTakeOneSlotPerRow) {
  constexpr int64_t kLimit = int64_t{128} * 1024;
  const auto build_schema = Int64Schema({"bk", "w"});
  std::vector<std::optional<int64_t>> w(1000);
  std::ranges::iota(w, int64_t{0});
  const arrow::ArrayVector build = {Int64s(std::vector<std::optional<int64_t>>(1000, 1)),
                                    Int64s(w)};
  const auto probe_schema = Int64Schema({"k", "v"});
  std::vector<std::optional<int64_t>> v(64);
  std::ranges::iota(v, int64_t{0});
  const arrow::ArrayVector probe = {Int64s(std::vector<std::optional<int64_t>>(64, 1)), Int64s(v)};
  // Over a pair: the probe's k and v, then the build's bk and w.
  const plan::ExprPtr up_to = Comparison(plan::CompareOp::kLe, ColumnAt(2, LogicalType::kBigInt),
                                         ColumnAt(1, LogicalType::kBigInt));
  for (const auto& [kind, rows] :
       {std::pair{plan::JoinKind::kSemi, 63}, std::pair{plan::JoinKind::kAnti, 1},
        std::pair{plan::JoinKind::kMark, 64}, std::pair{plan::JoinKind::kLeft, -1}}) {
    SCOPED_TRACE(std::string(plan::ToString(kind)));
    MemoryBudget budget(kLimit);
    auto source = SourceOf(probe_schema, probe);
    const ScriptedSource& input = *source;
    auto join =
        MakeJoin(std::move(source), DrainedBuild(kind, SourceOf(build_schema, build), {0}), {0},
                 /*prepares=*/true, BuildSide::kRight, {up_to});
    ASSERT_NE(join, nullptr);
    ExecContext ctx = ContextOf(nullptr, 65536, &budget);
    ASSERT_TRUE(join->Open(ctx).ok());
    arrow::Status status;
    int64_t selected = 0;
    while (true) {
      arrow::Result<Batch> batch = join->Next();
      if (!batch.ok()) {
        status = batch.status();
        break;
      }
      if (batch->end()) {
        break;
      }
      selected += batch->selected_rows();
    }
    EXPECT_EQ(input.opens(), 1);
    if (rows >= 0) {
      ASSERT_TRUE(status.ok()) << status.ToString();
      EXPECT_EQ(selected, rows);
      EXPECT_EQ(budget.bytes_allocated(), 0);  // at the input's end, before Close
    } else {
      EXPECT_TRUE(status.IsOutOfMemory()) << status.ToString();
    }
    EXPECT_TRUE(join->Close().ok());
    EXPECT_EQ(budget.bytes_allocated(), 0);
  }
}

// Alike candidates keep E2b's errors. The build is three rows of key 2; the probe rows are (2, 1),
// (2, 2^62) and (5, 2^62).
// - bk * v > 0 overflows on the second row, whose one pair stands for its three, at any batch size:
//   the first row's pass hides nothing, and the row of key 5 has no candidate to meet.
// - v < 2 first leaves only the first row to the product, so no error comes: semi keeps (2, 1),
//   anti keeps the other two, and mark marks (2, 1) TRUE and the other two FALSE.
TEST_F(HashJoinTest, AlikeResidualErrorsDoNotDependOnTheBatchSize) {
  constexpr int64_t kTwoTo62 = 4611686018427387904;
  const auto probe_schema = Int64Schema({"k", "v"});
  const auto build_schema = Int64Schema({"bk"});
  // Over a pair: the probe's k and v, then the build's bk.
  const plan::ExprPtr product =
      Condition(plan::CompareOp::kGt, 0,
                Times(ColumnAt(2, LogicalType::kBigInt), ColumnAt(1, LogicalType::kBigInt)));
  const plan::ExprPtr small = Condition(plan::CompareOp::kLt, 2, ColumnAt(1, LogicalType::kBigInt));
  for (const plan::JoinKind kind :
       {plan::JoinKind::kSemi, plan::JoinKind::kAnti, plan::JoinKind::kMark}) {
    for (const int64_t batch_size : {1, 2, 64}) {
      SCOPED_TRACE(std::string(plan::ToString(kind)) + ", batch size " +
                   std::to_string(batch_size));
      const auto run = [&](std::vector<plan::ExprPtr> residual) {
        auto join =
            MakeJoin(SourceOf(probe_schema, {Int64s({2, 2, 5}), Int64s({1, kTwoTo62, kTwoTo62})}),
                     DrainedBuild(kind, SourceOf(build_schema, {Int64s({2, 2, 2})}), {0}), {0},
                     /*prepares=*/true, BuildSide::kRight, std::move(residual));
        EXPECT_NE(join, nullptr);
        ExecContext ctx = ContextOf(nullptr, batch_size);
        return Drain(*join, ctx);
      };
      const auto overflow = run({product});
      EXPECT_TRUE(overflow.status().IsExecutionError()) << overflow.status().ToString();
      const auto narrowed = run({small, product});
      ASSERT_TRUE(narrowed.ok()) << narrowed.status().ToString();
      const std::string big = std::to_string(kTwoTo62);
      Rows expected = {{"2", big}, {"5", big}};
      if (kind == plan::JoinKind::kSemi) {
        expected = {{"2", "1"}};
      } else if (kind == plan::JoinKind::kMark) {
        expected = {{"2", "1", "true"}, {"2", big, "false"}, {"5", big, "false"}};
      }
      EXPECT_EQ(RowsOf(**narrowed), expected);
    }
  }
}

// A probe row without candidates never meets a residual: p.v * p.m > 0 would overflow on the probe
// row of key 1 (v 2^62), which no build row matches, so no error comes; anti keeps that row, left
// pads it and mark marks it FALSE, as any row without candidates. The row of key 2 has a candidate
// and passes: semi keeps it, anti drops it, left matches it, mark marks it TRUE. (DuckDB 1.5.6
// gives the same LEFT rows; its EXISTS and NOT EXISTS raise the overflow, a divergence that roadmap
// PR U2 registers or avoids.)
TEST_F(HashJoinTest, AntiAndLeftResidualsSkipRowsWithoutCandidates) {
  constexpr int64_t kTwoTo62 = 4611686018427387904;
  const auto probe_schema = Int64Schema({"k", "v", "m"});
  const auto build_schema = Int64Schema({"bk"});
  const plan::ExprPtr product =
      Condition(plan::CompareOp::kGt, 0,
                Times(ColumnAt(1, LogicalType::kBigInt), ColumnAt(2, LogicalType::kBigInt)));
  const std::string big = std::to_string(kTwoTo62);
  for (const auto& [kind, rows] :
       {std::pair{plan::JoinKind::kSemi, Rows{{"2", "1", "2"}}},
        std::pair{plan::JoinKind::kAnti, Rows{{"1", big, "2"}}},
        std::pair{plan::JoinKind::kMark, Rows{{"1", big, "2", "false"}, {"2", "1", "2", "true"}}},
        std::pair{plan::JoinKind::kLeft, Rows{{"1", big, "2", "null"}, {"2", "1", "2", "2"}}}}) {
    for (const int64_t batch_size : {1, 64}) {
      SCOPED_TRACE(std::string(plan::ToString(kind)) + ", batch size " +
                   std::to_string(batch_size));
      auto join =
          MakeJoin(SourceOf(probe_schema, {Int64s({1, 2}), Int64s({kTwoTo62, 1}), Int64s({2, 2})}),
                   DrainedBuild(kind, SourceOf(build_schema, {Int64s({2})}), {0}), {0},
                   /*prepares=*/true, BuildSide::kRight, {product});
      ASSERT_NE(join, nullptr);
      ExecContext ctx = ContextOf(nullptr, batch_size);
      auto result = Drain(*join, ctx);
      ASSERT_TRUE(result.ok()) << result.status().ToString();
      EXPECT_EQ(RowsOf(**result), rows);
    }
  }
}

// An anti or a mark join whose build holds no row -- an empty input, or one of NULL keys alone --
// keeps every row (anti), or marks every row FALSE (mark), without ever meeting its residuals: it
// keeps all (Keep::kAll), so it looks no key up and sizes no matches, and the residual v * v > 0,
// which would overflow on the row of key 1 (v 2^62), never runs. Evaluating it there would read the
// matches the probe never sized.
TEST_F(HashJoinTest, AntiAndMarkResidualsNeverRunOverABuildWithoutRows) {
  constexpr int64_t kTwoTo62 = 4611686018427387904;
  const auto probe_schema = Int64Schema({"k", "v"});
  const auto build_schema = Int64Schema({"bk"});
  const std::optional<int64_t> null;
  const plan::ExprPtr square =
      Condition(plan::CompareOp::kGt, 0,
                Times(ColumnAt(1, LogicalType::kBigInt), ColumnAt(1, LogicalType::kBigInt)));
  const std::string big = std::to_string(kTwoTo62);
  for (const plan::JoinKind kind : {plan::JoinKind::kAnti, plan::JoinKind::kMark}) {
    const Rows kept = kind == plan::JoinKind::kMark ? Rows{{"1", big, "false"}, {"2", "1", "false"}}
                                                    : Rows{{"1", big}, {"2", "1"}};
    for (const bool null_keys : {false, true}) {
      for (const int64_t batch_size : {1, 64}) {
        SCOPED_TRACE(std::format("{} over {}, batch size {}", plan::ToString(kind),
                                 null_keys ? "NULL keys" : "no input", batch_size));
        std::vector<Batch> batches;
        if (null_keys) {
          batches.push_back(
              Batch{.data = BatchOf(build_schema, {Int64s({null, null})}), .selection = nullptr});
        }
        auto join = MakeJoin(
            SourceOf(probe_schema, {Int64s({1, 2}), Int64s({kTwoTo62, 1})}),
            DrainedBuild(kind, std::make_unique<ScriptedSource>(build_schema, std::move(batches)),
                         {0}),
            {0}, /*prepares=*/true, BuildSide::kRight, {square});
        ASSERT_NE(join, nullptr);
        ExecContext ctx = ContextOf(nullptr, batch_size);
        auto result = Drain(*join, ctx);
        ASSERT_TRUE(result.ok()) << result.status().ToString();
        EXPECT_EQ(RowsOf(**result), kept);
      }
    }
  }
}

// A left join pads with NULLs of the build's types, of every type: SMALLINT, INTEGER, BIGINT,
// USMALLINT, HUGEINT, DECIMAL(5,3), DOUBLE, VARCHAR, DATE, TIMESTAMP and BOOLEAN, in nullable
// fields (also where the build's field is not); on the 1:1 path, the other one (a repeated key),
// over a build without rows, and through residuals: pid > 0, which the matched row fails (every
// row padded), and pid < 1, which it passes (its matches, as without residuals). The probe's keys:
// 1 (matched, pid 0), 5 and NULL (padded).
TEST_F(HashJoinTest, LeftJoinPadsEveryType) {
  const auto build_schema = arrow::schema(
      {arrow::field("k", arrow::int64()), arrow::field("i16", arrow::int16(), /*nullable=*/false),
       arrow::field("i32", arrow::int32()), arrow::field("u16", arrow::uint16()),
       arrow::field("huge", arrow::decimal128(38, 0)),
       // Through plan::ToArrow, like the column testing::Decimals builds below: a schema that
       // names a width the array does not have is a table no plan could produce, and the only
       // thing it would test is the mismatch (ADR 0021's decimal64 item).
       arrow::field("dec", plan::ToArrow(plan::LogicalType::Decimal(5, 3))),
       arrow::field("dbl", arrow::float64()), arrow::field("str", arrow::binary()),
       arrow::field("day", arrow::date32()),
       arrow::field("ts", arrow::timestamp(arrow::TimeUnit::MICRO)),
       arrow::field("flag", arrow::boolean())});
  // `n` build rows of key 1.
  const auto build_columns = [](std::size_t n) -> arrow::ArrayVector {
    return {Int64s(std::vector<std::optional<int64_t>>(n, 1)),
            testing::Int16s(std::vector<std::optional<int16_t>>(n, -7)),
            Int32s(std::vector<std::optional<int32_t>>(n, 70000)),
            testing::UInt16s(std::vector<std::optional<uint16_t>>(n, 65000)),
            testing::Decimals(38, 0,
                              std::vector<std::optional<std::string>>(n, "123456789012345678901")),
            testing::Decimals(5, 3, std::vector<std::optional<std::string>>(n, "12345")),
            testing::ArrayOf<arrow::DoubleBuilder>(arrow::float64(),
                                                   std::vector<std::optional<double>>(n, 2.5)),
            Strings(std::vector<std::optional<std::string>>(n, "xl")),
            Dates(std::vector<std::optional<int32_t>>(n, 19000)),
            testing::Timestamps(std::vector<std::optional<int64_t>>(n, 1700000000000000)),
            Bools(std::vector<std::optional<bool>>(n, true))};
  };
  const auto probe_schema = Int64Schema({"pk", "pid"});
  const arrow::ArrayVector probe = {Int64s({1, 5, std::nullopt}), Int64s({0, 1, 2})};
  // Over a pair: the probe's pk and pid, then the build's columns.
  const plan::ExprPtr pid = ColumnAt(1, LogicalType::kBigInt);
  const std::vector<std::tuple<std::string, std::vector<plan::ExprPtr>, Residual>> residuals = {
      {"no residual", {}, Residual()},
      {"pid > 0",
       {Condition(plan::CompareOp::kGt, 0, pid)},
       [](const std::vector<std::string>& p, const std::vector<std::string>& /*b*/)
           -> std::optional<bool> { return std::stoll(p[1]) > 0; }},
      {"pid < 1",
       {Condition(plan::CompareOp::kLt, 1, pid)},
       [](const std::vector<std::string>& p, const std::vector<std::string>& /*b*/)
           -> std::optional<bool> { return std::stoll(p[1]) < 1; }}};
  for (const std::size_t n : {std::size_t{1}, std::size_t{2}, std::size_t{0}}) {
    const arrow::ArrayVector build = build_columns(n);
    for (const auto& [name, residual, holds] : residuals) {
      const Rows expected =
          ReferenceOf(plan::JoinKind::kLeft, RowsOf(BatchOf(probe_schema, probe)),
                      RowsOf(BatchOf(build_schema, build)), {0}, {0},
                      static_cast<std::size_t>(build_schema->num_fields()), holds);
      ASSERT_EQ(expected.size(), n == 2 && name != "pid > 0" ? 4U : 3U);
      for (const int64_t batch_size : {1, 64}) {
        SCOPED_TRACE(std::to_string(n) + " build rows, " + name + ", batch size " +
                     std::to_string(batch_size));
        std::vector<Batch> batches;
        if (n > 0) {
          batches.push_back(Batch{.data = BatchOf(build_schema, build), .selection = nullptr});
        }
        auto join =
            MakeJoin(SourceOf(probe_schema, probe),
                     DrainedBuild(plan::JoinKind::kLeft,
                                  std::make_unique<ScriptedSource>(build_schema, batches), {0}),
                     {0}, /*prepares=*/true, BuildSide::kRight, residual);
        ASSERT_NE(join, nullptr);
        const arrow::Schema& schema = *join->output_schema();
        ASSERT_EQ(schema.num_fields(), 2 + build_schema->num_fields());
        for (int c = 0; c < build_schema->num_fields(); ++c) {
          EXPECT_TRUE(schema.field(2 + c)->type()->Equals(*build_schema->field(c)->type()))
              << schema.field(2 + c)->ToString();
          EXPECT_TRUE(schema.field(2 + c)->nullable()) << schema.field(2 + c)->ToString();
        }
        ExecContext ctx = ContextOf(nullptr, batch_size);
        auto result = Drain(*join, ctx);
        ASSERT_TRUE(result.ok()) << result.status().ToString();
        // Every chunk of a column has the schema's type, padded or not.
        const arrow::Status valid = (*result)->ValidateFull();
        EXPECT_TRUE(valid.ok()) << valid.ToString();
        EXPECT_EQ(RowsOf(**result), expected);
      }
    }
  }
}

// A left join over a build of unique keys, without residuals (the 1:1 path): each window of at
// most batch_size rows of a probe batch is a slice of it (its buffers, at an offset) with the
// probe's selection (none where the window's rows are all selected), the build's columns where a
// row matched and NULL elsewhere (padded). Only a window without a selected row is skipped, also
// one whose rows all match; one where no row matches is not.
TEST_F(HashJoinTest, LeftJoinKeepsTheProbeSelectionOnTheOneToOnePath) {
  const auto build_schema = Int64Schema({"k", "v"});
  const arrow::ArrayVector build = {Int64s({0, 1, 2, 3, 4, 5, 6, 7, 8, 9}),
                                    Int64s({100, 101, 102, 103, 104, 105, 106, 107, 108, 109})};
  const auto probe_schema = arrow::schema(
      {arrow::field("a", arrow::int64()), arrow::field("b", arrow::int64(), /*nullable=*/false)});
  // In windows of 3: matches and a miss, one row not selected; only misses (a NULL key among them),
  // every row selected; only matches, no row selected; matches, every row selected.
  const std::vector<std::optional<int64_t>> keys = {1, 20, 3, 21, std::nullopt, 22, 5, 6, 7, 8, 9};
  const std::vector<bool> selected = {true,  true,  false, true, true, true,
                                      false, false, false, true, true};
  const auto probe =
      BatchOf(probe_schema, {Int64s(keys), Int64s({0, 1, 2, 3, 4, 5, 6, 7, 8, 9, 10})});
  std::vector<std::optional<bool>> bits(selected.begin(), selected.end());
  const auto selection = Bools(bits);
  for (const int64_t batch_size : {1, 3, 64}) {
    SCOPED_TRACE(batch_size);
    auto join = MakeJoin(
        std::make_unique<ScriptedSource>(
            probe_schema, std::vector<Batch>{Batch{.data = probe, .selection = selection}}),
        DrainedBuild(plan::JoinKind::kLeft, SourceOf(build_schema, build), {0}), {0},
        /*prepares=*/true);
    ASSERT_NE(join, nullptr);
    EXPECT_FALSE(join->output_schema()->field(1)->nullable());  // the probe's, as it is
    EXPECT_TRUE(join->output_schema()->field(3)->nullable());   // the build's
    auto batches = Batches(*join, ContextOf(nullptr, batch_size));
    ASSERT_TRUE(batches.ok()) << batches.status().ToString();
    std::size_t next = 0;
    for (int64_t begin = 0; begin < probe->num_rows(); begin += batch_size) {
      const int64_t rows = std::min(batch_size, probe->num_rows() - begin);
      const auto first = selected.begin() + begin;
      const auto hits = std::count(first, first + rows, true);
      if (hits == 0) {
        continue;  // skipped
      }
      ASSERT_LT(next, batches->size());
      const Batch& out = (*batches)[next++];
      ASSERT_EQ(out.data->num_rows(), rows);
      for (int c = 0; c < 2; ++c) {  // the probe's columns: its buffers, sliced
        EXPECT_EQ(out.data->column(c)->data()->buffers[1]->data(),
                  probe->column(c)->data()->buffers[1]->data());
        EXPECT_EQ(out.data->column(c)->offset(), begin);
      }
      if (hits == rows) {
        EXPECT_EQ(out.selection, nullptr);
      } else {
        ASSERT_NE(out.selection, nullptr);
      }
      const auto& values = static_cast<const arrow::Int64Array&>(*out.data->column(3));
      for (int64_t i = 0; i < rows; ++i) {
        const auto row = static_cast<std::size_t>(begin + i);
        if (out.selection != nullptr) {
          EXPECT_EQ(out.selection->Value(i), selected[row]) << row;
        }
        if (!selected[row]) {
          continue;
        }
        const int64_t key = keys[row].value_or(-1);  // the build has keys 0 to 9
        if (key >= 0 && key < 10) {
          EXPECT_EQ(values.Value(i), 100 + key) << row;
        } else {
          EXPECT_TRUE(values.IsNull(i)) << row;  // padded
        }
      }
    }
    EXPECT_EQ(next, batches->size());
  }
}

// A left join with residuals gives a row's passing pairs in the build's order, and pads a row none
// of whose candidates passes once, right after its last candidate, wherever the batches of pairs
// split its candidates: whether one of them passed carries over from batch to batch. Key 1 has five
// candidates (v 1 to 5, across two parts). With b.v = p.a, row 0 passes at v 3, row 3 at its last
// v 5, row 5 at its first v 1, and row 1 never (padded). A residual that reads only the probe's
// columns (p.c > 0) pads the rows that fail it, whatever their candidates, and drops none. Row 4
// has no candidates (padded). Batch sizes 1 to 7 put the boundaries everywhere.
TEST_F(HashJoinTest, LeftJoinResidualsPadAfterTheLastCandidate) {
  const auto build_schema = Int64Schema({"bk", "v"});
  const auto build_table = std::make_shared<MemoryTable>(
      build_schema,
      arrow::RecordBatchVector{BatchOf(build_schema, {Int64s({1, 1, 2}), Int64s({1, 2, 9})}),
                               BatchOf(build_schema, {Int64s({1, 1, 1}), Int64s({3, 4, 5})})},
      /*split=*/true);
  const auto probe_schema = Int64Schema({"pk", "a", "c"});
  const arrow::ArrayVector probe = {Int64s({1, 1, 2, 1, 3, 1}), Int64s({3, 0, 9, 5, 0, 1}),
                                    Int64s({1, 0, 1, 1, 1, 0})};
  const Rows probe_rows = RowsOf(BatchOf(probe_schema, probe));
  // Over a pair: the probe's pk, a and c, then the build's bk and v.
  const plan::ExprPtr equal = Comparison(plan::CompareOp::kEq, ColumnAt(4, LogicalType::kBigInt),
                                         ColumnAt(1, LogicalType::kBigInt));
  const plan::ExprPtr positive =
      Condition(plan::CompareOp::kGt, 0, ColumnAt(2, LogicalType::kBigInt));
  const Residual equal_holds = [](const std::vector<std::string>& p,
                                  const std::vector<std::string>& b) -> std::optional<bool> {
    return b[1] == p[1];
  };
  const Residual positive_holds = [](const std::vector<std::string>& p,
                                     const std::vector<std::string>& /*b*/) -> std::optional<bool> {
    return std::stoll(p[2]) > 0;
  };
  for (const auto& [residual, holds, size] :
       {std::tuple{equal, equal_holds, std::size_t{6}},
        std::tuple{positive, positive_holds, std::size_t{14}}}) {
    const Rows expected =
        ReferenceOf(plan::JoinKind::kLeft, probe_rows, RowsOf(*build_table), {0}, {0}, 2, holds);
    ASSERT_EQ(expected.size(), size);
    for (const int64_t batch_size : {1, 2, 3, 4, 5, 6, 7, 64}) {
      SCOPED_TRACE(std::to_string(size) + " rows, batch size " + std::to_string(batch_size));
      auto join = MakeJoin(SourceOf(probe_schema, probe),
                           ScanBuild(plan::JoinKind::kLeft, build_table, {0}), {0},
                           /*prepares=*/true, BuildSide::kRight, {residual});
      ASSERT_NE(join, nullptr);
      auto batches = Batches(*join, ContextOf(nullptr, batch_size));
      ASSERT_TRUE(batches.ok()) << batches.status().ToString();
      EXPECT_EQ(RowsOf(join->output_schema(), *batches), expected);

      auto single = MakeJoin(SourceOf(probe_schema, probe),
                             ScanBuild(plan::JoinKind::kSingle, build_table, {0}), {0},
                             /*prepares=*/true, BuildSide::kRight, {residual});
      ASSERT_NE(single, nullptr);
      auto ctx = ContextOf(nullptr, batch_size);
      if (residual == positive) {
        // The first probe has five passing partners. Even at batch size one its first
        // Next must report the duplicate before a LIMIT can take the first match.
        ASSERT_TRUE(single->Open(ctx).ok());
        EXPECT_TRUE(single->Next().status().IsExecutionError());
        ASSERT_TRUE(single->Close().ok());
      } else {
        auto scalar_batches = Batches(*single, ctx);
        ASSERT_TRUE(scalar_batches.ok()) << scalar_batches.status();
        EXPECT_EQ(RowsOf(single->output_schema(), *scalar_batches), expected);
      }
    }
  }
}

TEST_F(HashJoinTest, KeylessSingleFindsTheSecondRowUnderAMemoryLimit) {
  const auto schema = Int64Schema({"k"});
  std::vector<std::optional<int64_t>> build_keys(1024);
  std::ranges::iota(build_keys, int64_t{0});
  const auto table = std::make_shared<MemoryTable>(
      schema, arrow::RecordBatchVector{BatchOf(schema, {Int64s(build_keys)})}, false);
  const auto less = Comparison(plan::CompareOp::kLt, ColumnAt(1, LogicalType::kBigInt),
                               ColumnAt(0, LogicalType::kBigInt));
  MemoryBudget budget(4 * 1024 * 1024);
  auto ctx = ContextOf(nullptr, 65'536);
  ctx.pool = &budget;
  ctx.budget = &budget;
  auto join =
      MakeJoin(SourceOf(schema, {Int64s(std::vector<std::optional<int64_t>>(128, 1024))}),
               ScanBuild(plan::JoinKind::kSingle, table, {}), {}, true, BuildSide::kRight, {less});
  ASSERT_NE(join, nullptr);
  ASSERT_TRUE(join->Open(ctx).ok());
  const auto failed = join->Next();
  ASSERT_TRUE(failed.status().IsExecutionError()) << failed.status();
  EXPECT_NE(failed.status().message().find("More than one row"), std::string::npos);
  EXPECT_TRUE(join->Close().ok());
}

// A batch of candidate pairs holds only the columns the residuals read, whichever they are, and
// the joins give the nested-loop reference: residuals that read no column (1 > 0, which every
// pair passes, and 1 < 0, which none does), only the build's VARCHAR (bs <> 'x'), only a probe
// column (pv > 2), or columns of both sides, the later ones first (bs = pt, then bw > pv). Semi,
// anti, mark and left joins, and an inner one as the control; batch sizes 1, 2 and 64.
TEST_F(HashJoinTest, PairsHoldOnlyTheColumnsTheirResidualsRead) {
  const std::optional<int64_t> null;
  const auto probe_schema =
      arrow::schema({arrow::field("pk", arrow::int64()), arrow::field("pv", arrow::int64()),
                     arrow::field("pt", arrow::binary())});
  const auto build_schema =
      arrow::schema({arrow::field("bk", arrow::int64()), arrow::field("bw", arrow::int64()),
                     arrow::field("bs", arrow::binary())});
  const arrow::ArrayVector probe = {Int64s({1, 1, 2, 3, null, 1}), Int64s({5, 0, 7, 1, 2, 3}),
                                    Strings({"a", "b", "c", "a", "d", std::nullopt})};
  const auto build_table = std::make_shared<MemoryTable>(
      build_schema,
      arrow::RecordBatchVector{
          BatchOf(build_schema, {Int64s({1, 1, 2}), Int64s({4, 6, 7}), Strings({"a", "b", "x"})}),
          BatchOf(build_schema, {Int64s({1, 2}), Int64s({1, null}), Strings({std::nullopt, "c"})})},
      /*split=*/true);
  const Rows probe_rows = RowsOf(BatchOf(probe_schema, probe));
  const Rows build_rows = RowsOf(*build_table);
  // Over a pair: the probe's pk, pv and pt, then the build's bk, bw and bs.
  const auto bigint = [](int index) { return ColumnAt(index, LogicalType::kBigInt); };
  const auto varchar = [](int index) { return ColumnAt(index, LogicalType::kVarchar); };
  using Cells = std::vector<std::string>;
  const std::vector<std::tuple<std::string, std::vector<plan::ExprPtr>, Residual>> cases = {
      {"1 > 0",
       {Condition(plan::CompareOp::kGt, 0, ConstantOf(1))},
       [](const Cells& /*p*/, const Cells& /*b*/) -> std::optional<bool> { return true; }},
      {"1 < 0",
       {Condition(plan::CompareOp::kLt, 0, ConstantOf(1))},
       [](const Cells& /*p*/, const Cells& /*b*/) -> std::optional<bool> { return false; }},
      {"bs <> 'x'",
       {Comparison(plan::CompareOp::kNe, varchar(5), TextOf("x"), LogicalType::kVarchar)},
       [](const Cells& /*p*/, const Cells& b) -> std::optional<bool> {
         if (b[2] == "null") {
           return std::nullopt;
         }
         return b[2] != "'x'";
       }},
      {"pv > 2",
       {Condition(plan::CompareOp::kGt, 2, bigint(1))},
       [](const Cells& p, const Cells& /*b*/) -> std::optional<bool> {
         return std::stoll(p[1]) > 2;
       }},
      {"bs = pt, then bw > pv",
       {Comparison(plan::CompareOp::kEq, varchar(5), varchar(2), LogicalType::kVarchar),
        Comparison(plan::CompareOp::kGt, bigint(4), bigint(1))},
       [](const Cells& p, const Cells& b) -> std::optional<bool> {
         if (p[2] == "null" || b[2] == "null" || b[1] == "null") {
           return std::nullopt;
         }
         return p[2] == b[2] && std::stoll(b[1]) > std::stoll(p[1]);
       }}};
  for (const auto& [name, residual, holds] : cases) {
    for (const plan::JoinKind kind :
         {plan::JoinKind::kInner, plan::JoinKind::kSemi, plan::JoinKind::kAnti,
          plan::JoinKind::kMark, plan::JoinKind::kLeft}) {
      const Rows expected = ReferenceOf(kind, probe_rows, build_rows, {0}, {0}, 3, holds);
      for (const int64_t batch_size : {1, 2, 64}) {
        SCOPED_TRACE(name + ", " + std::string(plan::ToString(kind)) + ", batch size " +
                     std::to_string(batch_size));
        auto join = MakeJoin(SourceOf(probe_schema, probe), ScanBuild(kind, build_table, {0}), {0},
                             /*prepares=*/true, BuildSide::kRight, residual);
        ASSERT_NE(join, nullptr);
        auto batches = Batches(*join, ContextOf(nullptr, batch_size));
        ASSERT_TRUE(batches.ok()) << batches.status().ToString();
        EXPECT_EQ(RowsOf(join->output_schema(), *batches), expected);
      }
    }
  }
}

// A batch of candidate pairs copies only the columns the residuals read: over a build whose four
// rows of key 1 hold a VARCHAR value of 256 KiB each (bs), which the residual bw > pv does not
// read, 64 probe rows of key 1 meet their 256 candidates in batches of 64 pairs, and the run's
// peak stays below 4 MiB, where each batch of pairs with bs would take 16 MiB. The residual fails
// on every pair: a semi join keeps no row, an anti join every row, a left join pads every row.
TEST_F(HashJoinTest, PairsCopyNoColumnTheResidualsDoNotRead) {
  const std::string value(std::size_t{256} * 1024, 'q');
  const auto build_schema =
      arrow::schema({arrow::field("bk", arrow::int64()), arrow::field("bw", arrow::int64()),
                     arrow::field("bs", arrow::binary())});
  const arrow::ArrayVector build = {Int64s({1, 1, 1, 1}), Int64s({1, 2, 3, 4}),
                                    Strings({value, value, value, value})};
  const auto probe_schema = Int64Schema({"pk", "pv"});
  const arrow::ArrayVector probe = {Int64s(std::vector<std::optional<int64_t>>(64, 1)),
                                    Int64s(std::vector<std::optional<int64_t>>(64, 10))};
  // Over a pair: the probe's pk and pv, then the build's bk, bw and bs.
  const plan::ExprPtr above = Comparison(plan::CompareOp::kGt, ColumnAt(3, LogicalType::kBigInt),
                                         ColumnAt(1, LogicalType::kBigInt));
  for (const auto& [kind, rows] :
       {std::pair{plan::JoinKind::kSemi, 0}, std::pair{plan::JoinKind::kAnti, 64},
        std::pair{plan::JoinKind::kLeft, 64}}) {
    SCOPED_TRACE(plan::ToString(kind));
    MemoryBudget budget(std::nullopt);
    auto join = MakeJoin(SourceOf(probe_schema, probe),
                         DrainedBuild(kind, SourceOf(build_schema, build), {0}), {0},
                         /*prepares=*/true, BuildSide::kRight, {above});
    ASSERT_NE(join, nullptr);
    {
      ExecContext ctx = ContextOf(nullptr, 64, &budget);
      auto result = Drain(*join, ctx);
      ASSERT_TRUE(result.ok()) << result.status().ToString();
      EXPECT_EQ((*result)->num_rows(), rows);
      if (kind == plan::JoinKind::kLeft) {
        EXPECT_EQ((*result)->column(4)->null_count(), rows);  // bs, padded
      }
    }
    EXPECT_LT(budget.max_memory(), int64_t{4} * 1024 * 1024);
  }
}

// The vectors of candidate pairs count against the limit, and a probe gives every byte back at
// its input's end, before its Close, its build's too (it prepared it): semi, anti and left joins
// with the residual w < v over a build of 1,000 rows of key 1 (w 0 to 999), whose 64 probe rows
// (v 0 to 63) meet 1,000 candidates each, in batches of 64 pairs within a limit of 128 KiB. At a
// batch size of 65,536 one batch holds all 64,000 pairs, whose probe rows alone take 256,000
// bytes: reserving them fails with OutOfMemory once the build is prepared (the probe opened its
// input), before any pair batch is made, and the probe holds nothing after its Close.
TEST_F(HashJoinTest, CandidatePairsCountAgainstTheLimit) {
  constexpr int64_t kLimit = int64_t{128} * 1024;
  const auto build_schema = Int64Schema({"bk", "w"});
  std::vector<std::optional<int64_t>> w(1000);
  std::ranges::iota(w, int64_t{0});
  const arrow::ArrayVector build = {Int64s(std::vector<std::optional<int64_t>>(1000, 1)),
                                    Int64s(w)};
  const auto probe_schema = Int64Schema({"k", "v"});
  std::vector<std::optional<int64_t>> v(64);
  std::ranges::iota(v, int64_t{0});
  const arrow::ArrayVector probe = {Int64s(std::vector<std::optional<int64_t>>(64, 1)), Int64s(v)};
  // Over a pair: the probe's k and v, then the build's bk and w.
  const plan::ExprPtr below = Comparison(plan::CompareOp::kLt, ColumnAt(3, LogicalType::kBigInt),
                                         ColumnAt(1, LogicalType::kBigInt));
  // Semi keeps the rows of v 1 to 63, anti the row of v 0; left gives v pairs for each v (2,016)
  // and pads the row of v 0.
  for (const auto& [kind, rows] :
       {std::pair{plan::JoinKind::kSemi, 63}, std::pair{plan::JoinKind::kAnti, 1},
        std::pair{plan::JoinKind::kLeft, 2017}}) {
    for (const int64_t batch_size : {64, 65536}) {
      SCOPED_TRACE(std::string(plan::ToString(kind)) + ", batch size " +
                   std::to_string(batch_size));
      MemoryBudget budget(kLimit);
      auto source = SourceOf(probe_schema, probe);
      const ScriptedSource& input = *source;
      auto join =
          MakeJoin(std::move(source), DrainedBuild(kind, SourceOf(build_schema, build), {0}), {0},
                   /*prepares=*/true, BuildSide::kRight, {below});
      ASSERT_NE(join, nullptr);
      ExecContext ctx = ContextOf(nullptr, batch_size, &budget);
      ASSERT_TRUE(join->Open(ctx).ok());
      arrow::Status status;
      int64_t selected = 0;
      while (true) {
        arrow::Result<Batch> batch = join->Next();
        if (!batch.ok()) {
          status = batch.status();
          break;
        }
        if (batch->end()) {
          break;
        }
        selected += batch->selected_rows();
      }
      EXPECT_EQ(input.opens(), 1);  // the build fits
      if (batch_size == 64) {
        ASSERT_TRUE(status.ok()) << status.ToString();
        EXPECT_EQ(selected, rows);
        EXPECT_EQ(budget.bytes_allocated(), 0);  // at the input's end, before Close
      } else {
        EXPECT_TRUE(status.IsOutOfMemory()) << status.ToString();
      }
      EXPECT_TRUE(join->Close().ok());
      EXPECT_EQ(budget.bytes_allocated(), 0);
    }
  }
}

// A left join's padded slots take no room in the vectors of candidate pairs: 4,096 probe rows of
// key 1 meet no row of a build of two rows of key 7 (whose key repeats, so the probe takes the
// slots path with the residual bw > pv and without it), so every slot is a padded row and no pair
// is ever made. The two runs make the same output from the same build, so their peaks differ by the
// byte a slot takes for its row's last candidate only, not by the 16 a pair would take.
TEST_F(HashJoinTest, PaddedSlotsTakeNoPairMemory) {
  constexpr int64_t kRows = 4096;
  const auto build_schema = Int64Schema({"bk", "bw"});
  const arrow::ArrayVector build = {Int64s({7, 7}), Int64s({1, 2})};
  const auto probe_schema = Int64Schema({"pk", "pv"});
  const auto column = [](int64_t value) {
    return Int64s(std::vector<std::optional<int64_t>>(static_cast<std::size_t>(kRows), value));
  };
  const arrow::ArrayVector probe = {column(1), column(10)};
  // Over a pair: the probe's pk and pv, then the build's bk and bw.
  const plan::ExprPtr above = Comparison(plan::CompareOp::kGt, ColumnAt(3, LogicalType::kBigInt),
                                         ColumnAt(1, LogicalType::kBigInt));
  std::vector<int64_t> peaks;
  for (const bool residual : {false, true}) {
    SCOPED_TRACE(residual ? "with the residual" : "without it");
    MemoryBudget budget(std::nullopt);
    auto join =
        MakeJoin(SourceOf(probe_schema, probe),
                 DrainedBuild(plan::JoinKind::kLeft, SourceOf(build_schema, build), {0}), {0},
                 /*prepares=*/true, BuildSide::kRight,
                 residual ? std::vector<plan::ExprPtr>{above} : std::vector<plan::ExprPtr>{});
    ASSERT_NE(join, nullptr);
    ExecContext ctx = ContextOf(nullptr, kRows, &budget);
    {
      auto result = Drain(*join, ctx);  // its table holds the output's buffers
      ASSERT_TRUE(result.ok()) << result.status().ToString();
      EXPECT_EQ((*result)->num_rows(), kRows);               // every row padded, either way
      EXPECT_EQ((*result)->column(3)->null_count(), kRows);  // bw, padded
    }
    peaks.push_back(budget.max_memory());
    EXPECT_EQ(budget.bytes_allocated(), 0);  // the output gone, the probe's vectors given back
  }
  EXPECT_GT(peaks[0], int64_t{16} * kRows);            // the slots, not the build, decide the peak
  EXPECT_LT(peaks[1] - peaks[0], int64_t{4} * kRows);  // `last_`: 16 more a slot would be the pairs
}

// ---- plans (HashJoinPlanTest): joins through the physical planner ----

class HashJoinPlanTest : public testing::ExecTest {};

plan::LogicalNodePtr Node(plan::LogicalNode node) {
  return std::make_shared<const plan::LogicalNode>(std::move(node));
}

// A table of `parts` parts (a batch each, of `rows` rows), i numbering the rows in part order:
// <prefix>k BIGINT key(i), <prefix>s VARCHAR (NULL if i % 9 == 4, else "x", "" or "y" by i % 3)
// and <prefix>id BIGINT i.
std::shared_ptr<MemoryTable> MixedTable(const std::string& prefix, int64_t parts, int64_t rows,
                                        const std::function<std::optional<int64_t>(int64_t)>& key) {
  static constexpr std::array<const char*, 3> kTexts = {"x", "", "y"};
  const auto schema = arrow::schema({arrow::field(prefix + "k", arrow::int64()),
                                     arrow::field(prefix + "s", arrow::binary()),
                                     arrow::field(prefix + "id", arrow::int64())});
  arrow::RecordBatchVector batches;
  for (int64_t part = 0; part < parts; ++part) {
    std::vector<std::optional<int64_t>> keys;
    std::vector<std::optional<std::string>> texts;
    std::vector<std::optional<int64_t>> ids;
    for (int64_t r = 0; r < rows; ++r) {
      const int64_t i = (part * rows) + r;
      keys.push_back(key(i));
      texts.push_back(i % 9 == 4
                          ? std::nullopt
                          : std::optional<std::string>(kTexts[static_cast<std::size_t>(i % 3)]));
      ids.emplace_back(i);
    }
    batches.push_back(BatchOf(schema, {Int64s(keys), Strings(texts), Int64s(ids)}));
  }
  return std::make_shared<MemoryTable>(schema, std::move(batches), /*split=*/true);
}

// Column `index` of a MixedTable's rows read at `offset` in a join's output: <prefix>k and
// <prefix>id BIGINT, <prefix>s VARCHAR.
plan::BoundColumn MixedColumn(const std::string& prefix, int index, int offset = 0) {
  static constexpr std::array<const char*, 3> kNames = {"k", "s", "id"};
  return Column(offset + index, prefix + kNames[static_cast<std::size_t>(index)],
                index == 1 ? LogicalType::kVarchar : LogicalType::kBigInt);
}

// The probe keys i % 13, NULL where i % 11 == 5.
std::optional<int64_t> ProbeKey(int64_t i) {
  if (i % 11 == 5) {
    return std::nullopt;
  }
  return i % 13;
}

// `first_id` names the columns `first_id`, `first_id + 1` and so on, as the ids a bound plan
// carries; none by default, for the plans below that have no need of them. Ids must be unique
// across a plan, so two scans of one plan take ranges that do not meet, and none may be
// `kNoColumnId` -- which is zero, so a range starts at one.
plan::LogicalNodePtr ScanOf(const std::shared_ptr<plan::Table>& table, const std::string& name,
                            std::optional<std::uint32_t> first_id = std::nullopt) {
  plan::ScanNode scan{.table = table, .table_name = name, .fields = AllFields(*table)};
  if (first_id.has_value()) {
    EXPECT_GT(*first_id, 0U) << "zero is kNoColumnId, which names no column";
    for (std::size_t i = 0; i < scan.fields.size(); ++i) {
      scan.ids.push_back(static_cast<plan::ColumnId>(*first_id + i));
    }
  }
  return Node(std::move(scan));
}

// The inner join of `probe` and `build` where probe_keys[k] (a column of the probe's output) equals
// build_keys[k] (of the build's), building on `build_side`: the build is the left input with kLeft.
plan::LogicalNodePtr JoinOf(const plan::LogicalNodePtr& probe, const plan::LogicalNodePtr& build,
                            const std::vector<plan::BoundColumn>& probe_keys,
                            const std::vector<plan::BoundColumn>& build_keys,
                            BuildSide build_side = BuildSide::kRight,
                            std::vector<plan::ExprPtr> residual = {}) {
  const bool left = build_side == BuildSide::kLeft;
  plan::JoinNode join{.kind = plan::JoinKind::kInner,
                      .left = left ? build : probe,
                      .right = left ? probe : build,
                      .keys = {},
                      .residual = std::move(residual),
                      .build = build_side,
                      .span = {}};
  for (std::size_t k = 0; k < probe_keys.size(); ++k) {
    join.keys.push_back(plan::JoinKey{.left = left ? build_keys[k] : probe_keys[k],
                                      .right = left ? probe_keys[k] : build_keys[k]});
  }
  return Node(std::move(join));
}

// The join of `kind` of `probe` (left) and `build` (right) where probe_keys[k] (a column of the
// probe's output) equals build_keys[k] (of the build's); no keys for a one-row join.
plan::LogicalNodePtr JoinOf(plan::JoinKind kind, const plan::LogicalNodePtr& probe,
                            const plan::LogicalNodePtr& build,
                            const std::vector<plan::BoundColumn>& probe_keys,
                            const std::vector<plan::BoundColumn>& build_keys,
                            std::vector<plan::ExprPtr> residual = {}) {
  plan::JoinNode join{.kind = kind,
                      .left = probe,
                      .right = build,
                      .keys = {},
                      .residual = std::move(residual),
                      .build = BuildSide::kRight,
                      .span = {}};
  for (std::size_t k = 0; k < probe_keys.size(); ++k) {
    join.keys.push_back(plan::JoinKey{.left = probe_keys[k], .right = build_keys[k]});
  }
  return Node(std::move(join));
}

// A plan of `root`, whose output has `width` columns.
plan::LogicalPlan PlanOf(plan::LogicalNodePtr root, std::size_t width) {
  plan::LogicalPlan plan{.root = std::move(root), .output = {}};
  for (std::size_t i = 0; i < width; ++i) {
    plan.output.push_back({.name = "c" + std::to_string(i), .type = LogicalType::kBigInt});
  }
  return plan;
}

// The rows of `plan`, run with `ctx` and profiled into `profile` (nullptr: not profiled).
arrow::Result<std::shared_ptr<arrow::Table>> RunPlan(const plan::LogicalPlan& plan,
                                                     const ExecContext& ctx,
                                                     ProfileNode* profile = nullptr) {
  ARROW_ASSIGN_OR_RAISE(std::unique_ptr<Operator> op, BuildPhysicalPlan(plan, profile));
  return Drain(*op, ctx);
}

TEST_F(HashJoinPlanTest, FullJoinCountsMatchesMaterializedCompositeJoin) {
  const auto left = KeyTable("l", 2, 6, [](int64_t row) -> std::optional<int64_t> {
    return row == 0 ? std::nullopt : std::optional(row % 3);
  });
  const auto right = KeyTable("r", 3, 5, [](int64_t row) -> std::optional<int64_t> {
    return row == 1 ? std::nullopt : std::optional(row % 4);
  });
  plan::Catalog catalog;
  ASSERT_TRUE(catalog.Register("a", left).ok());
  ASSERT_TRUE(catalog.Register("b", right).ok());
  const auto prepare = [&](const std::string& sql) -> arrow::Result<plan::LogicalPlan> {
    const auto parsed = sql::Parse(sql);
    if (!parsed) {
      return arrow::Status::Invalid("failed to parse test query: ", sql);
    }
    return plan::BindAndOptimize(*parsed, catalog);
  };
  const auto run = [&](const std::string& sql,
                       ProfileNode* profile) -> arrow::Result<std::shared_ptr<arrow::Table>> {
    ARROW_ASSIGN_OR_RAISE(const auto optimized, prepare(sql));
    return RunPlan(optimized, ContextOf(nullptr), profile);
  };
  constexpr std::string_view kFrom =
      " FROM (SELECT lk, lid FROM a GROUP BY lid, lk) l "
      "FULL JOIN (SELECT rk, rid FROM b GROUP BY {}) r ON l.lid = r.rid AND l.lk = r.rk";
  struct Case {
    std::string_view expression;
    std::string_view right_keys;
    std::string_view physical;
  };
  const std::array cases{
      Case{.expression = "CASE WHEN NOT (l.lk IS NULL OR r.rk IS NULL) THEN 1 ELSE 0 END",
           .right_keys = "rid, rk",
           .physical = "GroupedFullJoinCounts"},
      Case{.expression = "CASE WHEN l.lk IS NULL AND r.rk IS NOT NULL THEN 1 ELSE 0 END",
           .right_keys = "rk, rid",
           .physical = "FullJoinCounts"},
      Case{.expression = "CASE WHEN l.lk IS NULL OR l.lid IS NULL THEN 1 ELSE 0 END",
           .right_keys = "rid, rk",
           .physical = "ScalarAggregate"},
      Case{.expression = "CASE WHEN l.lk IS NULL THEN 1 END",
           .right_keys = "rid, rk",
           .physical = "ScalarAggregate"},
      Case{.expression = "CASE WHEN l.lk IS NULL THEN 2 ELSE 0 END",
           .right_keys = "rid, rk",
           .physical = "ScalarAggregate"},
  };
  for (const auto& test : cases) {
    SCOPED_TRACE(test.expression);
    const auto from = std::format(kFrom, test.right_keys);
    ProfileNode profile(true);
    const auto actual = run(std::format("SELECT SUM({}){}", test.expression, from), &profile);
    ASSERT_TRUE(actual.ok()) << actual.status();
    EXPECT_EQ(profile.name(), test.physical);
    if (test.physical == "ScalarAggregate") {
      EXPECT_TRUE(HasChoice(profile, "full_counts", "key_presence") ||
                  HasChoice(profile, "full_counts", "indicator_case"));
    } else {
      EXPECT_TRUE(HasChoice(profile, "full_counts", "presence_mask"));
      EXPECT_TRUE(HasChoice(profile, "full_counts", "count_matches"));
      EXPECT_TRUE(
          HasChoice(profile, "full_count_groups",
                    test.physical == "GroupedFullJoinCounts" ? "matching_keys" : "position"));
    }
    ProfileNode reference_profile;
    const auto reference =
        run(std::format("SELECT SUM({}), COUNT(*){}", test.expression, from), &reference_profile);
    ASSERT_TRUE(reference.ok()) << reference.status();
    EXPECT_EQ(reference_profile.name(), "ScalarAggregate");
    EXPECT_TRUE((*actual)->column(0)->Equals((*reference)->column(0)));
  }
  // These grouped inputs still support counting, but cannot hand integer group tables
  // directly from part pipelines to the join.
  ASSERT_TRUE(
      catalog.Register("mixed", MixedTable("l", 2, 6, [](int64_t i) { return i % 3; })).ok());
  const auto check_input = [&](std::string_view input, std::string_view reason) {
    ProfileNode profile(true);
    const auto actual =
        run(std::format(
                "SELECT SUM({}) FROM ({}) l FULL JOIN (SELECT rk, rid FROM b GROUP BY rid, rk) r "
                "ON l.lid = r.rid AND l.lk = r.rk",
                cases.front().expression, input),
            &profile);
    ASSERT_TRUE(actual.ok()) << actual.status();
    EXPECT_EQ(profile.name(), "FullJoinCounts");
    EXPECT_TRUE(HasChoice(profile, "full_count_groups", reason));
  };
  check_input("SELECT lk, lid FROM mixed GROUP BY lid, lk, ls", "non_integer");
  check_input("SELECT lk, lid FROM (SELECT lk, lid FROM a LIMIT 8) x GROUP BY lid, lk",
              "no_pipeline");

  const auto& grouped = cases.front();
  auto unsupported = prepare(
      std::format("SELECT SUM({}){}", grouped.expression, std::format(kFrom, grouped.right_keys)));
  ASSERT_TRUE(unsupported.ok()) << unsupported.status();
  auto aggregate = std::get<plan::AggregateNode>(*unsupported->root);
  auto compute = std::get<plan::ComputeNode>(*aggregate.input);
  auto join = std::get<plan::JoinNode>(*compute.input);
  join.build = BuildSide::kLeft;
  compute.input = Node(std::move(join));
  aggregate.input = Node(std::move(compute));
  unsupported->root = Node(std::move(aggregate));
  ProfileNode rejected_profile(true);
  const auto rejected = BuildPhysicalPlan(*unsupported, &rejected_profile);
  EXPECT_TRUE(HasChoice(rejected_profile, "keep_build", "fixed_side"));
  ASSERT_FALSE(rejected.ok());
  EXPECT_TRUE(rejected.status().message().contains("FULL hash join that builds on its left input"));
}

// The pair's two presence tests refer to different key positions even when lookup reverses.
constexpr std::string_view kPairJoin =
    "FROM (SELECT x,y FROM a GROUP BY x,y) l FULL JOIN "
    "(SELECT x,y FROM b GROUP BY x,y) r ON l.x=r.x AND l.y=r.y";

arrow::Result<plan::LogicalPlan> GroupedFullCountPlan(const plan::Catalog& catalog,
                                                      std::string_view from = kPairJoin,
                                                      std::string_view extra = {}) {
  const auto parsed = sql::Parse(
      std::format("SELECT SUM(CASE WHEN l.x IS NULL THEN 1 ELSE 0 END), "
                  "SUM(CASE WHEN r.y IS NULL THEN 1 ELSE 0 END), "
                  "SUM(CASE WHEN l.x IS NOT NULL AND r.y IS NOT NULL THEN 1 ELSE 0 END){} {}",
                  extra, from));
  if (!parsed) {
    return arrow::Status::Invalid("failed to parse grouped full join");
  }
  return plan::BindAndOptimize(*parsed, catalog);
}

void CheckGroupedFullCounts(const plan::Catalog& catalog, const ExecContext& ctx,
                            ProfileNode& profile, std::string_view from = kPairJoin) {
  const auto plan = GroupedFullCountPlan(catalog, from);
  ASSERT_TRUE(plan.ok()) << plan.status();
  const auto actual = RunPlan(*plan, ctx, &profile);
  ASSERT_TRUE(actual.ok()) << actual.status();
  EXPECT_EQ(profile.name(), "GroupedFullJoinCounts");
  EXPECT_EQ(profile.fallback_plan(), nullptr);
  const auto unprofiled = RunPlan(*plan, ctx);
  ASSERT_TRUE(unprofiled.ok()) << unprofiled.status();
  EXPECT_TRUE((*actual)->Equals(**unprofiled));
  ProfileNode control;
  const auto materialized = GroupedFullCountPlan(catalog, from, ", COUNT(*)");
  ASSERT_TRUE(materialized.ok()) << materialized.status();
  const auto reference = RunPlan(*materialized, ContextOf(nullptr, ctx.batch_size), &control);
  ASSERT_TRUE(reference.ok()) << reference.status();
  EXPECT_EQ(control.name(), "ScalarAggregate");
  for (int i = 0; i < 3; ++i) {
    EXPECT_TRUE((*actual)->column(i)->Equals((*reference)->column(i))) << i;
  }
}

TEST_F(HashJoinPlanTest, GroupedFullJoinCountsSkipsPackedLookupForColumnAndEmptyInputs) {
  const auto schema = Int64Schema({"x", "y", "z"});
  const auto ids = Int64s({std::nullopt, 0, 1, 1, 1});
  const auto batch = BatchOf(schema, {ids, ids, Int64s({0, 0, 1, std::nullopt, 1})});
  const auto table = [&](bool empty) {
    const auto rows = empty ? batch->Slice(0, 0) : batch;
    return std::make_shared<MemoryTable>(schema, arrow::RecordBatchVector{rows, rows}, true);
  };
  plan::Catalog catalog;
  ASSERT_TRUE(catalog.Register("a", table(false)).ok());
  ASSERT_TRUE(catalog.Register("b", table(false)).ok());
  ASSERT_TRUE(catalog.Register("c", table(true)).ok());
  const auto ctx = ContextOf(nullptr);

  // Both sides have the same three groups. The single-key NULL counts as a lookup row
  // but must neither match the other NULL nor share its key with zero.
  ProfileNode single;
  ASSERT_NO_FATAL_FAILURE(CheckGroupedFullCounts(catalog, ctx, single,
                                                 "FROM (SELECT x FROM a GROUP BY x) l FULL JOIN "
                                                 "(SELECT y FROM b GROUP BY y) r ON l.x=r.y"));
  EXPECT_EQ(MetricOf(single, "group_lookup_rows"), 3);
  EXPECT_EQ(MetricOf(single, "packed_lookup_rows"), 3);

  // Three integer keys use column storage. The NULL in z splits the last group.
  ProfileNode columns;
  ASSERT_NO_FATAL_FAILURE(
      CheckGroupedFullCounts(catalog, ctx, columns,
                             "FROM (SELECT x,y,z FROM a GROUP BY x,y,z) l FULL JOIN "
                             "(SELECT x,y,z FROM b GROUP BY x,y,z) r "
                             "ON l.x=r.x AND l.y=r.y AND l.z=r.z"));
  EXPECT_EQ(MetricOf(columns, "group_lookup_rows"), 4);
  EXPECT_FALSE(MetricOf(columns, "packed_lookup_rows").has_value());

  ProfileNode empty;
  ASSERT_NO_FATAL_FAILURE(CheckGroupedFullCounts(catalog, ctx, empty,
                                                 "FROM (SELECT x FROM a GROUP BY x) l FULL JOIN "
                                                 "(SELECT y FROM c GROUP BY y) r ON l.x=r.y"));
  EXPECT_FALSE(MetricOf(empty, "packed_lookup_rows").has_value());
}

TEST_F(HashJoinPlanTest, GroupedFullJoinCountsLooksUpTheSmallerSideOfEachPartition) {
  using Sizes = std::array<int64_t, GroupTable::kPartitions>;
  const auto table = [](int64_t first, Sizes& sizes) {
    std::vector<std::optional<int64_t>> x;
    std::vector<std::optional<int64_t>> y;
    for (int64_t i = first; i < first + 96; ++i) {
      x.push_back(i % 8 == 0 ? std::nullopt : std::optional(i));
      y.push_back(i % 8 == 1 || i % 8 == 2 ? std::nullopt : std::optional(i));
    }
    // The pairs in one batch are distinct. Repeat the batch in another part so the
    // lookup count measures merged groups, including the ones with a NULL in either key.
    const auto schema = Int64Schema({"x", "y"});
    const auto batch = BatchOf(schema, {Int64s(x), Int64s(y)});
    const auto hashes = KeyHashes(arrow::compute::ExecBatch(*batch)).ValueOrDie();
    for (const auto hash : hashes) {
      ++sizes[hash & (GroupTable::kPartitions - 1)];
    }
    return std::make_shared<MemoryTable>(schema, arrow::RecordBatchVector{batch, batch}, true);
  };
  Sizes left{};
  Sizes right{};
  plan::Catalog catalog;
  ASSERT_TRUE(catalog.Register("a", table(0, left)).ok());
  ASSERT_TRUE(catalog.Register("b", table(32, right)).ok());
  int64_t expected = 0;
  int64_t left_in_shared = 0;
  int64_t right_in_shared = 0;
  for (std::size_t i = 0; i < left.size(); ++i) {
    if (left[i] > 0 && right[i] > 0) {
      expected += std::min(left[i], right[i]);
      left_in_shared += left[i];
      right_in_shared += right[i];
    }
  }
  ASSERT_LT(expected, left_in_shared);
  ASSERT_LT(expected, right_in_shared);

  ProfileNode profile;
  ASSERT_NO_FATAL_FAILURE(CheckGroupedFullCounts(catalog, ContextOf(nullptr), profile));
  EXPECT_EQ(MetricOf(profile, "group_lookup_rows"), expected);
  EXPECT_EQ(MetricOf(profile, "packed_lookup_rows"), expected);
}

void CheckDeferredFullJoin(plan::Catalog& catalog, arrow::internal::Executor* executor) {
  constexpr int64_t kBlock = 4096;
  constexpr int64_t kRows = 4 * kBlock;
  const auto table = [](bool repetitive) {
    std::vector<std::optional<int64_t>> x;
    std::vector<std::optional<int64_t>> y;
    x.reserve(kRows);
    y.reserve(kRows);
    for (int64_t i = 0; i < kRows; ++i) {
      int64_t key = i;
      if (repetitive) {
        // Eight keys each from deferred rows, local groups and outside the left input.
        key = ((i % 3) * (2 * kBlock)) + (i % 8);
      } else if (i >= 3 * kBlock) {
        // High uniqueness resumes. Overlap both earlier deferred rows and local groups.
        key = i - (3 * kBlock / 2);
      } else if (i >= 2 * kBlock) {
        key = (2 * kBlock) + ((i % kBlock) / 2);  // repeated pairs stay local
      }
      // The first local pair also appears in the final deferred block and on the right.
      // It groups once per side as (NULL, NULL) and cannot match across the join.
      const bool both_null = key == 2 * kBlock;
      x.push_back(both_null || key % 8 == 0 ? std::nullopt : std::optional(key));
      y.push_back(both_null || key % 8 == 1 || key % 8 == 2 ? std::nullopt : std::optional(key));
    }
    const auto schema = Int64Schema({"x", "y"});
    const auto batch = BatchOf(schema, {Int64s(x), Int64s(y)});
    return std::make_shared<MemoryTable>(schema, arrow::RecordBatchVector{batch, batch}, true);
  };
  ASSERT_TRUE(catalog.Register("a", table(false)).ok());
  ASSERT_TRUE(catalog.Register("b", table(true)).ok());
  ProfileNode profile(true, "merge_backlog");
  ASSERT_NO_FATAL_FAILURE(
      CheckGroupedFullCounts(catalog, ContextOf(executor, kBlock / 2), profile));
  ASSERT_GT(MetricOf(profile, "group_lookup_rows").value_or(0), 0);
  EXPECT_EQ(MetricOf(profile, "packed_lookup_rows"), MetricOf(profile, "group_lookup_rows"));
  const auto inputs = profile.children();
  ASSERT_EQ(inputs.size(), 2U);
  for (const auto* input : inputs) {
    EXPECT_EQ(input->name(), "PartGroupAggregate");
  }
  EXPECT_TRUE(HasChoice(*inputs[0], "merge_backlog", executor == nullptr ? "inline" : "queued"));
  EXPECT_EQ(MetricOf(*inputs[0], "raw_parts"), 2);
  EXPECT_EQ(MetricOf(*inputs[0], "raw_rows"), 2 * (kRows - kBlock));
  EXPECT_EQ(MetricOf(*inputs[0], "local_rows"), 2 * kBlock);
  EXPECT_EQ(MetricOf(*inputs[0], "groups"), (2 * kBlock) + (kBlock / 2));
  const auto presized = MetricOf(*inputs[0], "merge_presized_partitions").value_or(0);
  EXPECT_GT(presized, 0);
  EXPECT_LE(presized, Narrow<int64_t>(GroupTable::kPartitions));
  EXPECT_FALSE(MetricOf(*inputs[1], "merge_presized_partitions").has_value());
  EXPECT_FALSE(MetricOf(*inputs[1], "raw_parts").has_value());
  EXPECT_FALSE(MetricOf(*inputs[1], "raw_rows").has_value());
  EXPECT_EQ(MetricOf(*inputs[1], "local_rows"), 2 * kRows);
  EXPECT_EQ(MetricOf(*inputs[1], "groups"), 24);
}

TEST_F(HashJoinPlanTest, GroupedFullJoinCountsPresizesFromTheFirstTwoOfNineParts) {
  constexpr int64_t kBatch = 1024;
  std::vector<std::optional<int64_t>> keys((2 * kBatch) + 1, 0);
  std::iota(keys.begin(), keys.begin() + kBatch, int64_t{0});
  const auto schema = Int64Schema({"x", "y"});
  const auto values = Int64s(keys);
  const auto batch = BatchOf(schema, {values, values});
  const auto table = [&](int64_t second_rows) {
    // Both sides end with the same seven fully deferred parts. Only the first two
    // parts inform the reservation, even when they are empty.
    arrow::RecordBatchVector parts(9, batch->Slice(0, kBatch));
    parts[0] = batch->Slice(0, 0);
    parts[1] = batch->Slice(0, second_rows);
    return std::make_shared<MemoryTable>(schema, std::move(parts), true);
  };
  for (const int64_t extra : {0, 1}) {
    SCOPED_TRACE(extra);
    // On the left, the second part defers one batch of distinct keys and groups
    // the repeated zeros locally. One extra zero puts it below half deferred.
    plan::Catalog catalog;
    ASSERT_TRUE(catalog.Register("a", table((2 * kBatch) + extra)).ok());
    ASSERT_TRUE(catalog.Register("b", table(0)).ok());
    ProfileNode profile;
    ASSERT_NO_FATAL_FAILURE(CheckGroupedFullCounts(catalog, ContextOf(nullptr, kBatch), profile));
    const auto inputs = profile.children();
    ASSERT_EQ(inputs.size(), 2U);
    EXPECT_EQ(MetricOf(*inputs[0], "raw_rows"), 8 * kBatch);
    EXPECT_EQ(MetricOf(*inputs[0], "local_rows"), kBatch + extra);
    EXPECT_EQ(MetricOf(*inputs[1], "raw_rows"), 7 * kBatch);
    const auto presized = MetricOf(*inputs[0], "merge_presized_partitions");
    if (extra == 0) {
      EXPECT_GT(presized.value_or(0), 0);
    } else {
      EXPECT_FALSE(presized.has_value());
    }
    EXPECT_FALSE(MetricOf(*inputs[1], "merge_presized_partitions").has_value());
  }
}

TEST_F(HashJoinPlanTest, GroupedFullJoinCountsSharesReservationSpaceAcrossPartitions) {
  constexpr int64_t kRows = 32768;
  std::vector<std::optional<int64_t>> keys(kRows);
  std::ranges::iota(keys, int64_t{0});
  const auto schema = Int64Schema({"x", "y"});
  const auto values = Int64s(keys);
  const auto batch = BatchOf(schema, {values, values});
  // A distinct prefix overpredicts when the remaining parts contain only duplicates.
  arrow::RecordBatchVector parts(8, batch->Slice(0, 1));
  parts.front() = batch;
  plan::Catalog catalog;
  ASSERT_TRUE(catalog.Register("a", std::make_shared<MemoryTable>(schema, parts, true)).ok());
  ASSERT_TRUE(catalog
                  .Register("b", std::make_shared<MemoryTable>(
                                     schema, arrow::RecordBatchVector{batch->Slice(0, 1)}, true))
                  .ok());
  for (const int64_t mib : {8, 128}) {
    SCOPED_TRACE(mib);
    MemoryBudget budget(mib * 1024 * 1024);
    ProfileNode profile;
    ASSERT_NO_FATAL_FAILURE(
        CheckGroupedFullCounts(catalog, ContextOf(nullptr, kRows, &budget), profile));
    EXPECT_EQ(profile.fallback_plan(), nullptr);
    const auto inputs = profile.children();
    ASSERT_EQ(inputs.size(), 2U);
    EXPECT_EQ(MetricOf(*inputs[0], "raw_rows"), kRows);
    EXPECT_EQ(MetricOf(*inputs[0], "merge_presized_partitions").has_value(), mib == 128);
  }
}

TEST_F(HashJoinPlanTest, GroupedFullJoinCountsDefersOnlyTheHighCardinalityInput) {
  plan::Catalog catalog;
  ASSERT_NO_FATAL_FAILURE(CheckDeferredFullJoin(catalog, nullptr));

  // Use a non-power-of-two batch so the packed BIGINT pair buffer (two words and a
  // padded NULL mask) has a distinct allocation size. Fail with one buffer already held.
  constexpr int64_t kBatchRows = 1032;
  class FailSecondPack final : public arrow::ProxyMemoryPool {
   public:
    FailSecondPack() : arrow::ProxyMemoryPool(arrow::default_memory_pool()) {}

    arrow::Status Allocate(int64_t bytes, int64_t alignment, std::uint8_t** out) override {
      if (bytes == 24 * kBatchRows && ++packs_ == 2) {
        return arrow::Status::OutOfMemory("staging deferred keys");
      }
      return ProxyMemoryPool::Allocate(bytes, alignment, out);
    }

    [[nodiscard]] bool failed() const { return packs_ >= 2; }

   private:
    int packs_ = 0;
  };
  const auto plan = GroupedFullCountPlan(catalog);
  ASSERT_TRUE(plan.ok()) << plan.status();
  const auto reference = RunPlan(*plan, ContextOf(nullptr, kBatchRows));
  ASSERT_TRUE(reference.ok()) << reference.status();
  FailSecondPack pool;
  MemoryBudget budget(std::nullopt, &pool);
  {
    ProfileNode retry;
    const auto result = RunPlan(*plan, ContextOf(nullptr, kBatchRows, &budget), &retry);
    ASSERT_TRUE(result.ok()) << result.status();
    ASSERT_TRUE(pool.failed());
    ASSERT_NE(retry.fallback_plan(), nullptr);
    EXPECT_EQ(retry.fallback_plan()->name(), "FullJoinCounts");
    EXPECT_TRUE((*result)->Equals(**reference));
  }
  EXPECT_EQ(budget.bytes_allocated(), 0);
  EXPECT_EQ(pool.bytes_allocated(), 0);
}

TEST_F(HashJoinPlanTest, GroupedFullJoinCountsRetriesAfterBuildingItsGroups) {
  const auto left = KeyTable("l", 2, 6, [](int64_t row) -> std::optional<int64_t> {
    return row == 0 ? std::nullopt : std::optional(row);
  });
  const auto right = KeyTable("r", 3, 5, [](int64_t row) -> std::optional<int64_t> {
    return row == 0 ? std::nullopt : std::optional(row % 9);
  });
  plan::Catalog catalog;
  ASSERT_TRUE(catalog.Register("a", left).ok());
  ASSERT_TRUE(catalog.Register("b", right).ok());
  class FailingAfterBuild final : public arrow::ProxyMemoryPool {
   public:
    explicit FailingAfterBuild(const ProfileNode& profile)
        : arrow::ProxyMemoryPool(arrow::default_memory_pool()), profile_(profile) {}

    arrow::Status Allocate(int64_t bytes, int64_t alignment, std::uint8_t** out) override {
      const auto children = profile_.children();
      if (!failed_ && children.size() == 2 &&
          std::ranges::contains(children[1]->metrics(), "groups", &ProfileMetric::name)) {
        failed_ = true;
        return arrow::Status::OutOfMemory("could not allocate probe grouping tables");
      }
      return ProxyMemoryPool::Allocate(bytes, alignment, out);
    }

    [[nodiscard]] bool failed() const { return failed_; }

   private:
    const ProfileNode& profile_;
    bool failed_ = false;
  };
  for (const std::string_view predicate :
       {"l.lk IS NOT NULL", "r.rk IS NOT NULL", "l.lk IS NULL OR r.rk IS NULL"}) {
    const auto parsed = sql::Parse(std::format(
        "SELECT SUM(CASE WHEN {} THEN 1 ELSE 0 END) "
        "FROM (SELECT lk FROM a GROUP BY lk) l FULL JOIN (SELECT rk FROM b GROUP BY rk) r "
        "ON l.lk = r.rk",
        predicate));
    ASSERT_TRUE(parsed) << predicate;
    const auto plan = plan::BindAndOptimize(*parsed, catalog);
    ASSERT_TRUE(plan.ok()) << plan.status();
    const auto reference = RunPlan(*plan, ContextOf(nullptr));
    ASSERT_TRUE(reference.ok()) << reference.status();

    ProfileNode profile;
    FailingAfterBuild pool(profile);
    auto ctx = ContextOf(nullptr);
    ctx.pool = &pool;
    {
      const auto result = RunPlan(*plan, ctx, &profile);
      ASSERT_TRUE(result.ok()) << result.status();
      ASSERT_TRUE(pool.failed()) << predicate;
      ASSERT_NE(profile.fallback_plan(), nullptr);
      EXPECT_EQ(profile.fallback_plan()->name(), "FullJoinCounts");
      EXPECT_TRUE((*result)->Equals(**reference));
    }
    EXPECT_EQ(pool.bytes_allocated(), 0);
  }

  constexpr std::string_view kJoin =
      " FROM (SELECT lk FROM a GROUP BY lk) l FULL JOIN (SELECT rk FROM b GROUP BY rk) r";
  const auto null_equal = sql::Parse(
      std::format("SELECT SUM(CASE WHEN l.lk IS NULL AND r.rk IS NULL THEN 1 ELSE 0 END){} "
                  "ON l.lk IS NOT DISTINCT FROM r.rk",
                  kJoin));
  ASSERT_TRUE(null_equal);
  const auto optimized = plan::BindAndOptimize(*null_equal, catalog);
  ASSERT_TRUE(optimized.ok()) << optimized.status();
  ProfileNode null_profile;
  const auto matched = RunPlan(*optimized, ContextOf(nullptr), &null_profile);
  ASSERT_TRUE(matched.ok()) << matched.status();
  EXPECT_EQ(null_profile.name(), "ScalarAggregate");
  EXPECT_EQ((*matched)->column(0)->GetScalar(0).ValueOrDie()->ToString(), "1");

  const auto all_nulls = sql::Parse(
      std::format("SELECT SUM(CASE WHEN l.lk IS NULL THEN NULL END){} ON l.lk = r.rk", kJoin));
  ASSERT_TRUE(all_nulls);
  EXPECT_FALSE(plan::Bind(*all_nulls, catalog).ok());

  for (const std::string_view value :
       {"CAST(1 AS DECIMAL(2, 2))", "CAST(-1 AS DECIMAL(2, 2))",
        "CAST(99999999999999999999999999999999999999 AS DECIMAL(38, 1))", "CAST('x' AS BIGINT)",
        "CAST(1.25 AS DOUBLE)", "CAST(9007199254740993 AS DOUBLE)",
        "CAST(-9007199254740993 AS DOUBLE)"}) {
    const auto parsed =
        sql::Parse(std::format("SELECT SUM(CASE WHEN l.lk IS NOT NULL THEN {} ELSE 0 END){} "
                               "ON l.lk = r.rk",
                               value, kJoin));
    ASSERT_TRUE(parsed);
    const auto out_of_range = plan::Bind(*parsed, catalog);
    ASSERT_FALSE(out_of_range.ok());
    const auto detail = plan::GetSqlError(out_of_range.status());
    ASSERT_NE(detail, nullptr);
    EXPECT_EQ(detail->kind(), plan::SqlErrorDetail::Kind::kUnsupported);
  }

  const auto overflow = sql::Parse(std::format(
      "SELECT SUM(CASE WHEN l.lk IS NOT NULL THEN CAST(2147483647 + 1 AS BIGINT) ELSE 0 END){} "
      "ON l.lk = r.rk",
      kJoin));
  ASSERT_TRUE(overflow);
  const auto overflow_plan = plan::BindAndOptimize(*overflow, catalog);
  ASSERT_TRUE(overflow_plan.ok()) << overflow_plan.status();
  ProfileNode overflow_profile;
  const auto rejected = RunPlan(*overflow_plan, ContextOf(nullptr), &overflow_profile);
  EXPECT_FALSE(rejected.ok());
  EXPECT_TRUE(rejected.status().message().contains("Overflow in addition"));
  EXPECT_EQ(overflow_profile.name(), "ScalarAggregate");
}

// How many scans of the profile applied a key filter (ADR 0029's D1), summed: a scan reports it
// whether or not it also pushed predicates of its own, so this tells the two arms of a filter test
// apart.
// The builds' chosen layouts, summed: `hash_join.cc` records `direct` on each HashBuild node. The
// tests below assert it because their own premise is which layout a fixture produces, and that is
// arithmetic over two constants of `join_table.cc` -- a comment saying "span 160 over 5 rows, so
// hashed" stops being true the moment either constant moves, and nothing would fail.

int64_t DirectBuildsIn(const ProfileNode& node) {
  int64_t found = 0;
  for (const ProfileMetric& metric : node.metrics()) {
    if (metric.name == "direct") {
      found += metric.value;
    }
  }
  for (const ProfileNode* child : node.children()) {
    found += DirectBuildsIn(*child);
  }
  return found;
}

bool HasChoiceIn(const ProfileNode& node, std::string_view rule, std::string_view reason) {
  return HasChoice(node, rule, reason) ||
         std::ranges::any_of(node.children(), [rule, reason](const ProfileNode* child) {
           return HasChoiceIn(*child, rule, reason);
         });
}

int64_t KeyFiltersIn(const ProfileNode& node) {
  int64_t found = 0;
  for (const ProfileMetric& metric : node.metrics()) {
    if (metric.name == "key_filter") {
      found += metric.value;
    }
  }
  for (const ProfileNode* child : node.children()) {
    found += KeyFiltersIn(*child);
  }
  return found;
}

// The names of the tables whose parts were scanned, in scan order (from any thread).
class ScanLog {
 public:
  void Add(const std::string& name) {
    const std::scoped_lock lock(mutex_);
    names_.push_back(name);
  }
  [[nodiscard]] std::vector<std::string> names() const {
    const std::scoped_lock lock(mutex_);
    return names_;
  }
  void Clear() {
    const std::scoped_lock lock(mutex_);
    names_.clear();
  }

 private:
  mutable std::mutex mutex_;
  std::vector<std::string> names_;
};

// A MemoryTable that logs its name at every part scanned: the order in which a plan reads the
// parts of several tables.
class LoggedTable final : public plan::Table {
 public:
  LoggedTable(std::shared_ptr<MemoryTable> table, std::string name, std::shared_ptr<ScanLog> log)
      : table_(std::move(table)), name_(std::move(name)), log_(std::move(log)) {}

  const std::shared_ptr<arrow::Schema>& schema() const override { return table_->schema(); }
  std::optional<int64_t> exact_row_count() const override { return table_->exact_row_count(); }
  int64_t num_parts() const override { return table_->num_parts(); }
  std::optional<int64_t> part_rows(int64_t part) const override { return table_->part_rows(part); }
  std::string Describe() const override { return "logged"; }

 protected:
  arrow::Result<std::unique_ptr<arrow::RecordBatchReader>> DoScan(
      const std::vector<int>& fields, int64_t batch_size, arrow::MemoryPool* pool,
      const std::shared_ptr<plan::ScanContext>& context) const override {
    return table_->Scan(fields, batch_size, pool, context);
  }
  arrow::Result<std::unique_ptr<arrow::RecordBatchReader>> DoScanPart(
      int64_t part, const std::vector<int>& fields, int64_t batch_size, arrow::MemoryPool* pool,
      const std::shared_ptr<plan::ScanContext>& context) const override {
    log_->Add(name_);
    return table_->ScanPart(part, fields, batch_size, pool, context);
  }

 private:
  std::shared_ptr<MemoryTable> table_;
  std::string name_;
  std::shared_ptr<ScanLog> log_;
};

// `name` repeated `count` times.
std::vector<std::string> Repeated(const std::string& name, std::size_t count) {
  std::vector<std::string> out(count, name);
  return out;
}

std::vector<std::string> Concat(std::vector<std::vector<std::string>> parts) {
  std::vector<std::string> out;
  for (std::vector<std::string>& part : parts) {
    out.insert(out.end(), part.begin(), part.end());
  }
  return out;
}

// The rows of `rows` whose cell `column` is a number of at least `value`.
Rows WhereAtLeast(const Rows& rows, std::size_t column, int64_t value) {
  Rows out;
  for (const std::vector<std::string>& row : rows) {
    if (row[column] != "null" && std::stoll(row[column]) >= value) {
      out.push_back(row);
    }
  }
  return out;
}

// Through the physical planner, an inner join gives the nested-loop reference in its order: the
// probe's rows in part order, each with its matches in the build's (part, row) order. A build on
// either side, of repeated or unique keys (the 1:N and 1:1 paths), on a BIGINT, a VARCHAR ('' is
// no NULL) or a two-column key, for any batch size.
TEST_F(HashJoinPlanTest, MatchesTheNestedLoopReference) {
  const auto probe_table = MixedTable("p", 6, 7, ProbeKey);
  const Rows probe_rows = RowsOf(*probe_table);
  const std::vector<std::vector<int>> keys = {{0}, {1}, {0, 1}};
  for (const bool unique : {false, true}) {
    const auto build_table =
        unique ? MixedTable("b", 2, 6, [](int64_t i) -> std::optional<int64_t> { return i; })
               : MixedTable("b", 3, 5, [](int64_t i) -> std::optional<int64_t> { return i % 10; });
    const Rows build_rows = RowsOf(*build_table);
    for (const std::vector<int>& columns : keys) {
      std::vector<plan::BoundColumn> probe_keys;
      std::vector<plan::BoundColumn> build_keys;
      for (const int c : columns) {
        probe_keys.push_back(MixedColumn("p", c));
        build_keys.push_back(MixedColumn("b", c));
      }
      for (const BuildSide side : {BuildSide::kRight, BuildSide::kLeft}) {
        const Rows expected = ReferenceJoin(probe_rows, build_rows, columns, columns, side);
        ASSERT_FALSE(expected.empty());
        const auto plan = PlanOf(JoinOf(ScanOf(probe_table, "p"), ScanOf(build_table, "b"),
                                        probe_keys, build_keys, side),
                                 6);
        for (const int64_t batch_size : {1, 3, 64}) {
          SCOPED_TRACE(std::to_string(columns.size()) + " key(s) from column " +
                       std::to_string(columns[0]) + (unique ? ", 1:1" : ", 1:N") +
                       (side == BuildSide::kLeft ? ", build left" : ", build right") +
                       ", batch size " + std::to_string(batch_size));
          auto result = RunPlan(plan, ContextOf(nullptr, batch_size));
          ASSERT_TRUE(result.ok()) << result.status().ToString();
          EXPECT_EQ(RowsOf(**result), expected);
        }
      }
    }
  }
}

// Every shape through which a join's rows reach a result gives the same rows on one thread and on
// four: the part union at the root, a Filter and a Project above the probe, every part sink (an
// aggregate, a GROUP BY, two levels with keys and without, the COUNT(DISTINCT) rewrite, a top-N),
// a Limit, a Sort, the partition top-N, a probe over a serial input, a drained build, a chain of
// two joins in one pipeline and a build whose input probes a build of its own. The joins and the
// aggregation in two levels without keys give the nested-loop reference.
TEST_F(HashJoinPlanTest, SameResultsOnOneAndFourThreads) {
  const auto pool = MakeThreadPool();
  // Exercise concurrent lane merges over the same deferred buffers.
  plan::Catalog catalog;
  ASSERT_NO_FATAL_FAILURE(CheckDeferredFullJoin(catalog, pool.get()));

  const auto p = MixedTable("p", 6, 7, ProbeKey);
  const auto b = MixedTable("b", 3, 5, [](int64_t i) -> std::optional<int64_t> { return i % 10; });
  const auto d = MixedTable("d", 2, 6, [](int64_t i) -> std::optional<int64_t> { return i; });
  const auto pk = MixedColumn("p", 0);
  const auto bk = MixedColumn("b", 0);
  const auto bid = MixedColumn("b", 2);
  const auto dk = MixedColumn("d", 0);
  const auto join = JoinOf(ScanOf(p, "p"), ScanOf(b, "b"), {pk}, {bk});
  // The join's output: p's k, s, id, then b's.
  const auto out_pk = MixedColumn("p", 0);
  const auto out_pid = MixedColumn("p", 2);
  const auto out_bk = MixedColumn("b", 0, 3);
  const auto out_bid = MixedColumn("b", 2, 3);
  const plan::AggregateCall count{
      .kind = plan::AggKind::kCountStar, .arg = {}, .type = LogicalType::kBigInt};
  const plan::AggregateCall min_bid{
      .kind = plan::AggKind::kMin, .arg = out_bid, .type = LogicalType::kBigInt};
  const plan::AggregateCall max_pid{
      .kind = plan::AggKind::kMax, .arg = out_pid, .type = LogicalType::kBigInt};
  const plan::AggregateCall distinct_pid{
      .kind = plan::AggKind::kCountDistinct, .arg = out_pid, .type = LogicalType::kBigInt};
  const auto sorted = Node(plan::SortNode{
      .input = join,
      .keys = {{.column = out_pid, .descending = true}, {.column = out_bid, .descending = true}}});
  const auto grouped =
      Node(plan::GroupAggregateNode{.input = join, .keys = {out_bk}, .aggregates = {count}});
  // A probe input that is no part pipeline (p's keys, grouped), and a build input that is none.
  const auto probe_groups =
      Node(plan::GroupAggregateNode{.input = ScanOf(p, "p"), .keys = {pk}, .aggregates = {count}});
  const plan::AggregateCall min_of_bid{
      .kind = plan::AggKind::kMin, .arg = bid, .type = LogicalType::kBigInt};
  const auto build_groups = Node(
      plan::GroupAggregateNode{.input = ScanOf(b, "b"), .keys = {bk}, .aggregates = {min_of_bid}});
  // p joins b, then d on pid = dk; p joins (b joins d on bid = dk) on pk = bk.
  const auto chain = JoinOf(join, ScanOf(d, "d"), {out_pid}, {dk});
  const auto nested =
      JoinOf(ScanOf(p, "p"), JoinOf(ScanOf(b, "b"), ScanOf(d, "d"), {bid}, {dk}), {pk}, {bk});
  const std::vector<std::pair<std::string, plan::LogicalPlan>> shapes = {
      {"join", PlanOf(join, 6)},
      {"project, filter",
       PlanOf(Node(plan::ProjectNode{.input = Node(plan::FilterNode{
                                         .input = join,
                                         .predicates = {testing::Compare(
                                             out_pid, plan::CompareOp::kLt, testing::BigInt(30))}}),
                                     .columns = {out_bid, out_pid}}),
              2)},
      {"aggregate",
       PlanOf(Node(plan::AggregateNode{.input = join, .aggregates = {count, min_bid, max_pid}}),
              3)},
      {"group by", PlanOf(Node(plan::GroupAggregateNode{
                              .input = join, .keys = {out_bk}, .aggregates = {count, min_bid}}),
                          3)},
      {"two levels",
       PlanOf(Node(plan::GroupAggregateNode{
                  .input = join, .keys = {out_bk}, .aggregates = {distinct_pid, count}}),
              3)},
      // COUNT(DISTINCT) next to another call, without keys: a global aggregation in two levels.
      {"global two levels",
       PlanOf(Node(plan::AggregateNode{.input = join, .aggregates = {distinct_pid, count}}), 2)},
      {"count distinct",
       PlanOf(Node(plan::AggregateNode{.input = join, .aggregates = {distinct_pid}}), 1)},
      {"top-N", PlanOf(Node(plan::LimitNode{.input = sorted, .limit = 5}), 6)},
      {"limit", PlanOf(Node(plan::LimitNode{.input = join, .limit = 7}), 6)},
      {"sort", PlanOf(sorted, 6)},
      {"partition top-N",
       PlanOf(
           Node(plan::LimitNode{.input = Node(plan::SortNode{
                                    .input = grouped,
                                    .keys = {{.column = Column(1, "count", LogicalType::kBigInt),
                                              .descending = true},
                                             {.column = Column(0, "bk", LogicalType::kBigInt)}}}),
                                .limit = 3}),
           2)},
      {"serial probe",
       PlanOf(JoinOf(probe_groups, ScanOf(b, "b"), {Column(0, "pk", LogicalType::kBigInt)}, {bk}),
              5)},
      {"drained build",
       PlanOf(JoinOf(ScanOf(p, "p"), build_groups, {pk}, {Column(0, "bk", LogicalType::kBigInt)}),
              5)},
      {"chain", PlanOf(chain, 9)},
      {"nested build", PlanOf(nested, 9)},
  };
  for (const auto& [name, plan] : shapes) {
    SCOPED_TRACE(name);
    auto serial = RunPlan(plan, ContextOf(nullptr, 4));
    ASSERT_TRUE(serial.ok()) << serial.status().ToString();
    EXPECT_GT((*serial)->num_rows(), 0);
    auto parallel = RunPlan(plan, ContextOf(pool.get(), 4));
    ASSERT_TRUE(parallel.ok()) << parallel.status().ToString();
    EXPECT_TRUE((*parallel)->Equals(**serial));
    if (name == "join") {
      EXPECT_EQ(RowsOf(**serial), ReferenceJoin(RowsOf(*p), RowsOf(*b), {0}, {0}));
    } else if (name == "global two levels") {
      const Rows rows = ReferenceJoin(RowsOf(*p), RowsOf(*b), {0}, {0});
      std::set<std::string> ids;
      for (const std::vector<std::string>& row : rows) {
        ids.insert(row[2]);
      }
      EXPECT_EQ(RowsOf(**serial),
                (Rows{{std::to_string(ids.size()), std::to_string(rows.size())}}));
    } else if (name == "chain") {
      EXPECT_EQ(RowsOf(**serial), ReferenceJoin(ReferenceJoin(RowsOf(*p), RowsOf(*b), {0}, {0}),
                                                RowsOf(*d), {2}, {0}));
    } else if (name == "nested build") {
      EXPECT_EQ(
          RowsOf(**serial),
          ReferenceJoin(RowsOf(*p), ReferenceJoin(RowsOf(*b), RowsOf(*d), {2}, {0}), {0}, {0}));
    }
  }
}

// Through the physical planner, a semi, anti or null-aware anti join gives the nested-loop
// reference, the probe's rows in part order: on a BIGINT, a VARCHAR ('' is no NULL) or a
// two-column key (a null-aware anti join on one key, over the build table and over its rows
// without a NULL key), on unique or repeated build keys, for any batch size. So does a left join,
// each probe row with its matches in the build's order or padded, a mark join, each probe row with
// its two-valued mark, and semi, anti, mark and left joins with residuals (bid * 3 >= pid, then
// bs <> ps, NULL where either is NULL). A one-row join appends the row of an aggregate over the
// build table to every probe row.
TEST_F(HashJoinPlanTest, EveryKindMatchesTheNestedLoopReference) {
  const auto probe_table = MixedTable("p", 6, 7, ProbeKey);
  const Rows probe_rows = RowsOf(*probe_table);
  const std::vector<std::vector<int>> keys = {{0}, {1}, {0, 1}};
  // Over a pair: the probe's k, s and id, then the build's.
  const std::vector<plan::ExprPtr> residual = {
      Comparison(plan::CompareOp::kGe, Times(ColumnAt(5, LogicalType::kBigInt), ConstantOf(3)),
                 ColumnAt(2, LogicalType::kBigInt)),
      Comparison(plan::CompareOp::kNe, ColumnAt(4, LogicalType::kVarchar),
                 ColumnAt(1, LogicalType::kVarchar), LogicalType::kVarchar)};
  const Residual holds = [](const std::vector<std::string>& p,
                            const std::vector<std::string>& b) -> std::optional<bool> {
    if (std::stoll(b[2]) * 3 < std::stoll(p[2])) {
      return false;
    }
    if (p[1] == "null" || b[1] == "null") {
      return std::nullopt;
    }
    return p[1] != b[1];
  };
  // The same over the build's k and s, which are its keys in the two-column joins: there the
  // candidates are alike (ADR 0022's E2c), one pair standing for a row's others, b.s = p.s holds
  // for every one, and b.k * 3 >= p.id passes some rows and fails others. With one key column they
  // are not alike, so both paths meet the reference.
  const std::vector<plan::ExprPtr> residual_over_keys = {
      Comparison(plan::CompareOp::kGe, Times(ColumnAt(3, LogicalType::kBigInt), ConstantOf(3)),
                 ColumnAt(2, LogicalType::kBigInt)),
      Comparison(plan::CompareOp::kEq, ColumnAt(4, LogicalType::kVarchar),
                 ColumnAt(1, LogicalType::kVarchar), LogicalType::kVarchar)};
  const Residual holds_over_keys = [](const std::vector<std::string>& p,
                                      const std::vector<std::string>& b) -> std::optional<bool> {
    if (b[0] == "null") {
      return std::nullopt;
    }
    if (std::stoll(b[0]) * 3 < std::stoll(p[2])) {
      return false;
    }
    if (p[1] == "null" || b[1] == "null") {
      return std::nullopt;
    }
    return p[1] == b[1];
  };
  // Unique keys, keys repeated about 1.5 times, and about 7 times.
  for (const int64_t repeats : {1, 10, 2}) {
    const bool unique = repeats == 1;
    const auto build_table =
        unique ? MixedTable("b", 2, 6, [](int64_t i) -> std::optional<int64_t> { return i; })
               : MixedTable("b", 3, 5,
                            [repeats](int64_t i) -> std::optional<int64_t> { return i % repeats; });
    const Rows build_rows = RowsOf(*build_table);
    for (const plan::JoinKind kind :
         {plan::JoinKind::kSemi, plan::JoinKind::kAnti, plan::JoinKind::kNullAwareAnti}) {
      for (const std::vector<int>& columns : keys) {
        if (kind == plan::JoinKind::kNullAwareAnti && columns.size() > 1) {
          continue;
        }
        std::vector<plan::BoundColumn> probe_keys;
        std::vector<plan::BoundColumn> build_keys;
        std::vector<plan::Predicate> not_null;
        for (const int c : columns) {
          probe_keys.push_back(MixedColumn("p", c));
          build_keys.push_back(MixedColumn("b", c));
          not_null.push_back(plan::Predicate{.kind = plan::Predicate::Kind::kIsNotNull,
                                             .column = MixedColumn("b", c)});
        }
        for (const bool filtered : {false, true}) {
          if (filtered && kind != plan::JoinKind::kNullAwareAnti) {
            continue;
          }
          Rows build = build_rows;
          plan::LogicalNodePtr build_input = ScanOf(build_table, "b");
          if (filtered) {
            std::erase_if(
                build, [&](const std::vector<std::string>& row) { return NullKey(row, columns); });
            build_input = Node(plan::FilterNode{.input = build_input, .predicates = not_null});
          }
          const Rows expected = ReferenceFilter(kind, probe_rows, build, columns, columns);
          const auto plan = PlanOf(
              JoinOf(kind, ScanOf(probe_table, "p"), build_input, probe_keys, build_keys), 3);
          for (const int64_t batch_size : {1, 3, 64}) {
            SCOPED_TRACE(
                std::string(plan::ToString(kind)) + " on " + std::to_string(columns.size()) +
                " key(s) from column " + std::to_string(columns[0]) +
                (unique ? ", unique" : ", repeated, key i % " + std::to_string(repeats)) +
                (filtered ? ", no NULL key" : "") + ", batch size " + std::to_string(batch_size));
            auto result = RunPlan(plan, ContextOf(nullptr, batch_size));
            ASSERT_TRUE(result.ok()) << result.status().ToString();
            EXPECT_EQ(RowsOf(**result), expected);
          }
        }
      }
    }
    // The residuals of each run: none, over a build column that is no key (residual), or over the
    // build's keys (residual_over_keys).
    struct Conditions {
      const std::vector<plan::ExprPtr>* exprs = nullptr;
      const Residual* holds = nullptr;
      std::string_view label;
    };
    const Conditions none{};
    const Conditions general{.exprs = &residual, .holds = &holds, .label = " with residuals"};
    const Conditions over_keys{.exprs = &residual_over_keys,
                               .holds = &holds_over_keys,
                               .label = " with residuals over the keys"};
    for (const auto& [kind, conditions] :
         {std::pair{plan::JoinKind::kLeft, none}, std::pair{plan::JoinKind::kMark, none},
          std::pair{plan::JoinKind::kSemi, general}, std::pair{plan::JoinKind::kAnti, general},
          std::pair{plan::JoinKind::kMark, general}, std::pair{plan::JoinKind::kLeft, general},
          std::pair{plan::JoinKind::kSemi, over_keys}, std::pair{plan::JoinKind::kAnti, over_keys},
          std::pair{plan::JoinKind::kMark, over_keys}}) {
      for (const std::vector<int>& columns : keys) {
        std::vector<plan::BoundColumn> probe_keys;
        std::vector<plan::BoundColumn> build_keys;
        for (const int c : columns) {
          probe_keys.push_back(MixedColumn("p", c));
          build_keys.push_back(MixedColumn("b", c));
        }
        // The probe's columns, then the build's (left) or the mark.
        std::size_t width = 3;
        if (kind == plan::JoinKind::kLeft) {
          width = 6;
        } else if (kind == plan::JoinKind::kMark) {
          width = 4;
        }
        const Rows expected =
            ReferenceOf(kind, probe_rows, build_rows, columns, columns, 3,
                        conditions.holds != nullptr ? *conditions.holds : Residual());
        if (conditions.exprs == &residual_over_keys && columns.size() == 2) {
          // The alike runs: the residuals pass some rows and fail others, so the one pair a row
          // meets decides it either way.
          EXPECT_FALSE(expected.empty());
          EXPECT_NE(expected,
                    ReferenceOf(kind, probe_rows, build_rows, columns, columns, 3, Residual()));
        }
        const auto plan = PlanOf(
            JoinOf(kind, ScanOf(probe_table, "p"), ScanOf(build_table, "b"), probe_keys, build_keys,
                   conditions.exprs != nullptr ? *conditions.exprs : std::vector<plan::ExprPtr>{}),
            width);
        for (const int64_t batch_size : {1, 3, 64}) {
          SCOPED_TRACE(std::string(plan::ToString(kind)) + std::string(conditions.label) + " on " +
                       std::to_string(columns.size()) + " key(s) from column " +
                       std::to_string(columns[0]) +
                       (unique ? ", unique" : ", repeated, key i % " + std::to_string(repeats)) +
                       ", batch size " + std::to_string(batch_size));
          auto result = RunPlan(plan, ContextOf(nullptr, batch_size));
          ASSERT_TRUE(result.ok()) << result.status().ToString();
          EXPECT_EQ(RowsOf(**result), expected);
        }
      }
    }
    // MIN(bk), COUNT(*) and MAX(bs) of the build table, appended to every probe row.
    const plan::LogicalNodePtr row = Node(plan::AggregateNode{
        .input = ScanOf(build_table, "b"),
        .aggregates = {
            {.kind = plan::AggKind::kMin, .arg = MixedColumn("b", 0), .type = LogicalType::kBigInt},
            {.kind = plan::AggKind::kCountStar, .arg = {}, .type = LogicalType::kBigInt},
            {.kind = plan::AggKind::kMax,
             .arg = MixedColumn("b", 1),
             .type = LogicalType::kVarchar}}});
    const auto plan =
        PlanOf(JoinOf(plan::JoinKind::kOneRow, ScanOf(probe_table, "p"), row, {}, {}), 6);
    for (const int64_t batch_size : {1, 3, 64}) {
      SCOPED_TRACE("one-row, batch size " + std::to_string(batch_size));
      auto result = RunPlan(plan, ContextOf(nullptr, batch_size));
      ASSERT_TRUE(result.ok()) << result.status().ToString();
      EXPECT_EQ(RowsOf(**result),
                ReferenceOneRow(probe_rows, {"0", std::to_string(build_rows.size()), "'y'"}));
    }
  }
}

// The shapes of SameResultsOnOneAndFourThreads where a join's kind matters give the same rows on
// one thread and on four, for every kind but inner: the part union at the root, an aggregate above
// the join, a probe over a serial input, a drained build, a chain with another join in one
// pipeline and a build whose input probes a join of the kind; for semi, anti, mark and left joins
// with residuals too. A one-row join's build input is an aggregate (drained), or one row of a part
// pipeline.
TEST_F(HashJoinPlanTest, EveryKindGivesTheSameResultsOnOneAndFourThreads) {
  const auto pool = MakeThreadPool();
  const auto p = MixedTable("p", 6, 7, ProbeKey);
  const auto b = MixedTable("b", 3, 5, [](int64_t i) -> std::optional<int64_t> { return i % 10; });
  const auto d = MixedTable("d", 2, 6, [](int64_t i) -> std::optional<int64_t> { return i; });
  const auto pk = MixedColumn("p", 0);
  const auto pid = MixedColumn("p", 2);
  const auto bk = MixedColumn("b", 0);
  const auto bid = MixedColumn("b", 2);
  const auto dk = MixedColumn("d", 0);
  const auto did = MixedColumn("d", 2);
  const plan::AggregateCall count{
      .kind = plan::AggKind::kCountStar, .arg = {}, .type = LogicalType::kBigInt};
  const plan::AggregateCall max_pid{
      .kind = plan::AggKind::kMax, .arg = pid, .type = LogicalType::kBigInt};
  // A probe input that is no part pipeline (p's keys, grouped), and a build input that is none.
  const auto probe_groups =
      Node(plan::GroupAggregateNode{.input = ScanOf(p, "p"), .keys = {pk}, .aggregates = {count}});
  const auto build_groups = Node(plan::GroupAggregateNode{
      .input = ScanOf(b, "b"),
      .keys = {bk},
      .aggregates = {{.kind = plan::AggKind::kMin, .arg = bid, .type = LogicalType::kBigInt}}});
  // The one row of MIN(id), COUNT(*) over `input`.
  const auto row_of = [&](const plan::LogicalNodePtr& input, const plan::BoundColumn& id) {
    return Node(plan::AggregateNode{
        .input = input,
        .aggregates = {{.kind = plan::AggKind::kMin, .arg = id, .type = LogicalType::kBigInt},
                       count}});
  };
  std::vector<std::pair<std::string, plan::LogicalPlan>> shapes;
  // Residuals over a pair of two of the tables' rows (each k, s and id): the build's id * 3 is at
  // least the probe's; or, over the build's key alone (alike candidates, ADR 0022's E2c), its k * 3
  // is at least the probe's id.
  const std::vector<plan::ExprPtr> residual = {
      Comparison(plan::CompareOp::kGe, Times(ColumnAt(5, LogicalType::kBigInt), ConstantOf(3)),
                 ColumnAt(2, LogicalType::kBigInt))};
  const std::vector<plan::ExprPtr> residual_over_key = {
      Comparison(plan::CompareOp::kGe, Times(ColumnAt(3, LogicalType::kBigInt), ConstantOf(3)),
                 ColumnAt(2, LogicalType::kBigInt))};
  struct Variant {
    plan::JoinKind kind;
    const std::vector<plan::ExprPtr>* residual = nullptr;  // none
    std::string_view label;
  };
  for (const Variant& variant : std::vector<Variant>{
           {.kind = plan::JoinKind::kSemi},
           {.kind = plan::JoinKind::kAnti},
           {.kind = plan::JoinKind::kNullAwareAnti},
           {.kind = plan::JoinKind::kNullAwareMark},
           {.kind = plan::JoinKind::kMark},
           {.kind = plan::JoinKind::kLeft},
           {.kind = plan::JoinKind::kSemi, .residual = &residual, .label = " with residuals"},
           {.kind = plan::JoinKind::kAnti, .residual = &residual, .label = " with residuals"},
           {.kind = plan::JoinKind::kMark, .residual = &residual, .label = " with residuals"},
           {.kind = plan::JoinKind::kLeft, .residual = &residual, .label = " with residuals"},
           {.kind = plan::JoinKind::kSemi,
            .residual = &residual_over_key,
            .label = " with residuals over the key"},
           {.kind = plan::JoinKind::kAnti,
            .residual = &residual_over_key,
            .label = " with residuals over the key"},
           {.kind = plan::JoinKind::kMark,
            .residual = &residual_over_key,
            .label = " with residuals over the key"},
       }) {
    const plan::JoinKind kind = variant.kind;
    const bool with_residual = variant.residual != nullptr;
    const std::string name = std::string(plan::ToString(kind)) + std::string(variant.label);
    const std::vector<plan::ExprPtr> conditions =
        with_residual ? *variant.residual : std::vector<plan::ExprPtr>{};
    // The width of the join of a probe and a build of these widths: a left join's has both, a
    // mark join's its probe's and the mark.
    const auto width = [kind](std::size_t probe, std::size_t build) {
      if (plan::Traits(kind).appends_mark) {
        return probe + 1;
      }
      return kind == plan::JoinKind::kLeft ? probe + build : probe;
    };
    const auto join = JoinOf(kind, ScanOf(p, "p"), ScanOf(b, "b"), {pk}, {bk}, conditions);
    shapes.emplace_back(name + " join", PlanOf(join, width(3, 3)));
    shapes.emplace_back(
        name + " aggregate",
        PlanOf(Node(plan::AggregateNode{.input = join, .aggregates = {count, max_pid}}), 2));
    if (!with_residual) {  // the residuals read two tables' rows
      shapes.emplace_back(name + " serial probe",
                          PlanOf(JoinOf(kind, probe_groups, ScanOf(b, "b"),
                                        {Column(0, "pk", LogicalType::kBigInt)}, {bk}),
                                 width(2, 3)));
      shapes.emplace_back(name + " drained build",
                          PlanOf(JoinOf(kind, ScanOf(p, "p"), build_groups, {pk},
                                        {Column(0, "bk", LogicalType::kBigInt)}),
                                 width(3, 2)));
    }
    shapes.emplace_back(
        name + " chain",
        PlanOf(JoinOf(plan::JoinKind::kInner, join, ScanOf(d, "d"), {pid}, {dk}), width(3, 3) + 3));
    shapes.emplace_back(
        name + " nested build",
        PlanOf(JoinOf(plan::JoinKind::kInner, ScanOf(p, "p"),
                      JoinOf(kind, ScanOf(b, "b"), ScanOf(d, "d"), {bid}, {dk}, conditions), {pk},
                      {bk}),
               3 + width(3, 3)));
  }
  // One-row: p's columns, then MIN(bid) and COUNT(*) over b.
  const auto one_row =
      JoinOf(plan::JoinKind::kOneRow, ScanOf(p, "p"), row_of(ScanOf(b, "b"), bid), {}, {});
  shapes.emplace_back("ONE-ROW join", PlanOf(one_row, 5));
  shapes.emplace_back(
      "ONE-ROW aggregate",
      PlanOf(Node(plan::AggregateNode{.input = one_row,
                                      .aggregates = {count,
                                                     max_pid,
                                                     {.kind = plan::AggKind::kMin,
                                                      .arg = Column(3, "min", LogicalType::kBigInt),
                                                      .type = LogicalType::kBigInt}}}),
             3));
  shapes.emplace_back("ONE-ROW serial probe", PlanOf(JoinOf(plan::JoinKind::kOneRow, probe_groups,
                                                            row_of(ScanOf(b, "b"), bid), {}, {}),
                                                     4));
  shapes.emplace_back(
      "ONE-ROW pipeline build",
      PlanOf(JoinOf(plan::JoinKind::kOneRow, ScanOf(p, "p"),
                    Node(plan::FilterNode{.input = ScanOf(d, "d"),
                                          .predicates = {testing::Compare(did, plan::CompareOp::kEq,
                                                                          testing::BigInt(3))}}),
                    {}, {}),
             6));
  shapes.emplace_back(
      "ONE-ROW chain",
      PlanOf(JoinOf(plan::JoinKind::kOneRow,
                    JoinOf(plan::JoinKind::kSemi, ScanOf(p, "p"), ScanOf(b, "b"), {pk}, {bk}),
                    row_of(ScanOf(d, "d"), did), {}, {}),
             5));
  shapes.emplace_back("ONE-ROW nested build",
                      PlanOf(JoinOf(plan::JoinKind::kInner, ScanOf(p, "p"),
                                    JoinOf(plan::JoinKind::kOneRow, ScanOf(b, "b"),
                                           row_of(ScanOf(d, "d"), did), {}, {}),
                                    {pk}, {bk}),
                             8));
  for (const auto& [name, plan] : shapes) {
    SCOPED_TRACE(name);
    auto serial = RunPlan(plan, ContextOf(nullptr, 4));
    ASSERT_TRUE(serial.ok()) << serial.status().ToString();
    EXPECT_GT((*serial)->num_rows(), 0);
    auto parallel = RunPlan(plan, ContextOf(pool.get(), 4));
    ASSERT_TRUE(parallel.ok()) << parallel.status().ToString();
    EXPECT_TRUE((*parallel)->Equals(**serial));
  }
}

// Filter pushdown (ADR 0020) stays with a Filter right on a scan, on either side of a join, each
// scan in its own parts: the probe's 6 parts and the build's 2 apply their own predicates while
// they read (no probe part number reaches the build, which has no part 5). A Filter above the join
// reads the join's columns and pushes nothing. The rows are the same either way.
// A join whose build is small against its probe has its key filter pushed into the probe's scan
// (ADR 0029's D1): the scan drops the rows whose key the build cannot hold, so the join never sees
// them. Two things have to hold. The answer must be the one the join alone gives -- the filter may
// only remove rows the join removes anyway -- and a join that emits an unmatched probe row must not
// be filtered at all, since there the dropped rows are the answer.
//
// The control runs the same join with an always-true predicate pushed into the probe's scan, so
// that both arms decode through a filter and read the same rows, and with a probe that claims too
// few rows for the share gate to admit the key filter -- which is what makes the arms differ in the
// key filter and nothing else.
//
// **The claimed rows are what the control rests on, and that is deliberate.** It used to rest on
// the predicate taking the scan's one filter slot; once a scan could apply both, the control
// silently began running the key filter too, and this test compared two filtered arms -- a filter
// that dropped rows the join must keep would have dropped them in both and stayed green. The metric
// assertions below are what would have caught that, so they are not decoration.
TEST_F(HashJoinPlanTest, AKeyFilterDropsProbeRowsAndKeepsTheAnswer) {
  const auto pool = MakeThreadPool();
  const auto pk = MixedColumn("p", 0);
  const auto bk = MixedColumn("b", 0);
  const auto always = testing::Compare(MixedColumn("p", 2), plan::CompareOp::kGe,
                                       testing::BigInt(0));  // p_id >= 0: every row
  const auto probe_keys = [](int64_t i) -> std::optional<int64_t> {
    return i % 37 == 11 ? std::optional<int64_t>{} : std::optional<int64_t>(i % 60);
  };
  // Spread 40 apart so that **both** builds below come out HASHED, which D1 now requires: a direct
  // build takes no per-row filter whatever it would reject, so at `i * 7` the small build's span of
  // 28 over 5 rows made it direct and this case stopped exercising D1 at all, while the large one
  // below would have been refused by the layout instead of by the share gate it is here to pin.
  // At 40: spans 160 over 5 rows and 19,160 over 480, both at or above 32 slots a row.
  const auto build_keys = [](int64_t i) -> std::optional<int64_t> { return i * 40; };
  for (arrow::internal::Executor* executor : Executors(pool.get())) {
    SCOPED_TRACE(executor == nullptr ? "one thread" : "pool");
    // 480 probe rows against 5 build rows: 480 / kFilterBuildShare is 30, well above 5, so the
    // filter is taken. The build's keys are 0, 40, 80, 120 and 160 against probe keys 0 to 59, so
    // most probe rows cannot match and two keys can.
    const auto build = MixedTable("b", 1, 5, build_keys);
    for (const plan::JoinKind kind :
         {plan::JoinKind::kInner, plan::JoinKind::kSemi, plan::JoinKind::kAnti,
          plan::JoinKind::kNullAwareMark, plan::JoinKind::kMark}) {
      SCOPED_TRACE(static_cast<int>(kind));
      const bool mark = plan::Traits(kind).appends_mark;
      // An inner join emits both sides' columns; a semi or anti join its probe's alone, and a mark
      // join its probe's and the mark.
      std::size_t columns = kind == plan::JoinKind::kInner ? 6U : 3U;
      if (mark) {
        columns = 4U;
      }
      // An anti join of this orientation emits the probe rows that found no match, so the rows a
      // filter would drop are exactly the rows it must keep: it must not be filtered. Nor must a
      // mark join, either kind, which emits every probe row (ADR 0041's decision 13).
      const bool filtered = kind != plan::JoinKind::kAnti && !mark;
      const auto one = MixedTable("p", 6, 80, probe_keys);
      ProfileNode got_profile;
      auto got =
          RunPlan(PlanOf(JoinOf(kind, ScanOf(one, "p"), ScanOf(build, "b"), {pk}, {bk}), columns),
                  ContextOf(executor), &got_profile);
      ASSERT_TRUE(got.ok()) << got.status().ToString();
      EXPECT_EQ(one->filtered_scans(), filtered ? 6 : 0);
      const auto two = MixedTable("p", 6, 80, probe_keys);
      two->set_claimed_rows(16);  // 16 / kFilterBuildShare is 1, under the 5 build rows: refused
      ProfileNode control_profile;
      auto control = RunPlan(
          PlanOf(JoinOf(kind,
                        Node(plan::FilterNode{.input = ScanOf(two, "p"), .predicates = {always}}),
                        ScanOf(build, "b"), {pk}, {bk}),
                 columns),
          ContextOf(executor), &control_profile);
      ASSERT_TRUE(control.ok()) << control.status().ToString();
      EXPECT_EQ(two->filtered_scans(), 6) << "the control's own predicate should be pushed";
      EXPECT_EQ(KeyFiltersIn(control_profile), 0) << "the control must not filter on the keys";
      EXPECT_EQ(KeyFiltersIn(got_profile), filtered ? 1 : 0);
      // The premise, from the profile and not from the comment above: D1 is refused for a direct
      // build, so this build must be hashed or the case tests nothing.
      EXPECT_EQ(DirectBuildsIn(got_profile), 0) << "the build must be hashed for D1 to apply";
      EXPECT_EQ(RowsOf(**got), RowsOf(**control));
      EXPECT_FALSE(RowsOf(**got).empty());
    }
    // A build as large as what it would filter rejects too little to pay for the hash of every
    // probe row, so it is refused: 480 rows against 480 is far past kFilterBuildShare. Its span is
    // 19,160 over 480 rows, so it is hashed and the share gate is what refuses it -- the layout
    // test would otherwise refuse it first and this case would pin nothing.
    const auto wide = MixedTable("p", 6, 80, probe_keys);
    const auto big = MixedTable("b", 6, 80, build_keys);
    ProfileNode large_profile;
    auto large = RunPlan(
        PlanOf(JoinOf(plan::JoinKind::kInner, ScanOf(wide, "p"), ScanOf(big, "b"), {pk}, {bk}), 6),
        ContextOf(executor), &large_profile);
    ASSERT_TRUE(large.ok()) << large.status().ToString();
    EXPECT_EQ(wide->filtered_scans(), 0) << "a build this size must not be filtered with";
    // `filtered_scans() == 0` cannot say WHICH gate refused, so the premise is asserted too: this
    // build must be hashed, or the layout test refuses it first and the share gate is untested.
    EXPECT_EQ(DirectBuildsIn(large_profile), 0) << "the share gate must be what refuses it";
  }
}

TEST_F(HashJoinPlanTest, ExplainsWhyAnUnrequestedBuildPayloadIsRetained) {
  const auto probe = KeyTable("p", 1, 2, [](int64_t i) { return i; });
  const auto build = KeyTable("b", 1, 2, [](int64_t i) { return i; });
  for (const std::string_view reason : {"width_mismatch", "foreign_id", "verify_dimension"}) {
    SCOPED_TRACE(reason);
    auto join = std::get<plan::JoinNode>(*JoinOf(ScanOf(probe, "p", 1), ScanOf(build, "b", 3),
                                                 {MixedColumn("p", 0)}, {MixedColumn("b", 0)}));
    join.needed_above = {plan::ColumnId{1}};
    if (reason == "width_mismatch") {
      join.right = ScanOf(build, "b");  // No IDs for the build fields.
    } else if (reason == "foreign_id") {
      join.needed_above = {plan::ColumnId{99}};
    } else {
      join.verify_dimension_business_field = 1;
    }
    ProfileNode profile(true);
    auto result = RunPlan(PlanOf(Node(std::move(join)), 4), ContextOf(nullptr), &profile);
    ASSERT_TRUE(result.ok()) << result.status();
    EXPECT_TRUE(HasChoiceIn(profile, "build_payload", reason));
    EXPECT_EQ(RowsOf(**result), (Rows{{"0", "0", "0", "0"}, {"1", "1", "1", "1"}}));
  }
}

TEST_F(HashJoinPlanTest, SharedCandidateCostSelectsFusionAndKeepsOrderedSurvivors) {
  const auto schema = arrow::schema({arrow::field("k", arrow::int64())});
  const auto scan =
      [&](const char* name, std::uint32_t id,
          std::initializer_list<std::initializer_list<std::optional<int64_t>>> parts) {
        arrow::RecordBatchVector batches;
        for (const auto& keys : parts) {
          batches.push_back(BatchOf(schema, {Int64s(keys)}));
        }
        return ScanOf(std::make_shared<MemoryTable>(schema, std::move(batches), /*split=*/true),
                      name, id);
      };
  const auto key = [](std::uint32_t id) {
    auto column = Column(0, "k", LogicalType::kBigInt);
    column.id = plan::ColumnId{id};
    return column;
  };
  const auto chain = [&](std::optional<int64_t> estimate, bool empty_first) {
    const auto candidates = scan("candidates", 1, {{1, 2, 2, 3}, {4, 5, std::nullopt}});
    const auto approved =
        empty_first ? scan("approved", 2, {{9}}) : scan("approved", 2, {{1, 2}, {3, 5}});
    const auto blocked = scan("blocked", 3, {{1}, {8, std::nullopt}});
    const auto checked = scan("checked", 4, {{2}, {4, 5}, {5}});
    const auto first = Node(plan::JoinNode{.kind = plan::JoinKind::kSemi,
                                           .left = candidates,
                                           .right = approved,
                                           .keys = {{.left = key(1), .right = key(2)}},
                                           .build = BuildSide::kLeft,
                                           .estimate = estimate});
    const auto second = Node(plan::JoinNode{.kind = plan::JoinKind::kAnti,
                                            .left = first,
                                            .right = blocked,
                                            .keys = {{.left = key(1), .right = key(3)}},
                                            .build = BuildSide::kLeft,
                                            .estimate = estimate});
    return PlanOf(Node(plan::JoinNode{.kind = plan::JoinKind::kSemi,
                                      .left = second,
                                      .right = checked,
                                      .keys = {{.left = key(1), .right = key(4)}},
                                      .build = BuildSide::kLeft,
                                      .estimate = estimate}),
                  1);
  };
  const Rows expected{{"2"}, {"2"}, {"5"}};
  std::atomic<bool> used{false};
  auto ctx = ContextOf(nullptr, 1);
  ctx.shared_candidates_used = &used;
  ProfileNode fused(true);
  auto result = RunPlan(chain(7, false), ctx, &fused);
  ASSERT_TRUE(result.ok()) << result.status();
  EXPECT_EQ(fused.name(), "SharedCandidateJoin");
  EXPECT_TRUE(HasChoice(fused, "candidate_chain", "eligible"));
  EXPECT_TRUE(HasChoice(fused, "shared_retention", "shared_candidates"));
  EXPECT_TRUE(used.load());
  EXPECT_EQ(RowsOf(**result), expected);

  ctx.shared_candidates_used = nullptr;
  ProfileNode fallback(true);
  auto separate = RunPlan(chain(7, false), ctx, &fallback);
  ASSERT_TRUE(separate.ok()) << separate.status();
  ASSERT_NE(fallback.fallback_plan(), nullptr);
  EXPECT_EQ(fallback.fallback_plan()->name(), "RightJoin");
  EXPECT_TRUE(HasChoice(fallback, "shared_retention", "independent_candidates"));
  ASSERT_NE(fallback.choices(), nullptr);
  EXPECT_EQ(fallback.choices()->retry_reason, "separate_candidates");
  EXPECT_EQ(RowsOf(**separate), expected);

  ctx.shared_candidates_used = &used;
  for (const auto estimate : {std::optional<int64_t>{}, std::optional<int64_t>{1}}) {
    used.store(false);
    ProfileNode declined(true);
    auto rows = RunPlan(chain(estimate, false), ctx, &declined);
    ASSERT_TRUE(rows.ok()) << rows.status();
    EXPECT_EQ(declined.name(), "RightJoin");
    EXPECT_EQ(HasChoice(declined, "candidate_chain", "unknown_candidates"), !estimate);
    EXPECT_FALSE(used.load());
    EXPECT_EQ(RowsOf(**rows), expected);
  }

  // Both variants preserve the matches. A guard or an unestimated probe join
  // prevents the outer semi join from sharing the candidate table.
  for (const bool guarded : {false, true}) {
    auto outer = std::get<plan::JoinNode>(*chain(7, false).root);
    if (guarded) {
      outer.build_row_limit = 7;
    } else {
      outer.right = JoinOf(outer.right, scan("valid", 5, {{2, 4, 5}}), {key(4)}, {key(5)});
    }
    ProfileNode declined(true);
    auto rows = RunPlan(PlanOf(Node(std::move(outer)), 1), ctx, &declined);
    ASSERT_TRUE(rows.ok()) << rows.status();
    EXPECT_TRUE(HasChoice(declined, "candidate_chain", guarded ? "guarded" : "unknown_probe_rows"));
    EXPECT_EQ(RowsOf(**rows), expected);
  }

  ProfileNode empty;
  auto rows = RunPlan(chain(7, true), ctx, &empty);
  ASSERT_TRUE(rows.ok()) << rows.status();
  EXPECT_EQ(empty.name(), "SharedCandidateJoin");
  EXPECT_TRUE(RowsOf(**rows).empty());
  const auto metrics = empty.metrics();
  EXPECT_FALSE(std::ranges::contains(metrics, "survivors_phase_2", &ProfileMetric::name));
}

TEST_F(HashJoinPlanTest, SharedCandidateEmptySeedSkipsOnlySemiAuxiliaryBuilds) {
  const auto schema = arrow::schema({arrow::field("k", arrow::int64())});
  const auto log = std::make_shared<ScanLog>();
  const auto scan = [&](const char* name, std::uint32_t id,
                        const std::vector<std::optional<int64_t>>& keys) {
    auto table = std::make_shared<MemoryTable>(
        schema, arrow::RecordBatchVector{BatchOf(schema, {Int64s(keys)})}, /*split=*/true);
    return ScanOf(std::make_shared<LoggedTable>(std::move(table), name, log), name, id);
  };
  const auto key = [](std::uint32_t id) {
    auto bound = Column(0, "k", LogicalType::kBigInt);
    bound.id = plan::ColumnId{id};
    return bound;
  };
  const auto probe = [&](const char* auxiliary, std::uint32_t id) {
    auto joined = std::get<plan::JoinNode>(
        *JoinOf(scan("probe", id, {1}), scan(auxiliary, id + 1, {1}), {key(id)}, {key(id + 1)}));
    joined.estimate = 1;
    return Node(std::move(joined));
  };
  const auto first = Node(plan::JoinNode{.kind = plan::JoinKind::kSemi,
                                         .left = scan("seed", 1, {}),
                                         .right = probe("first_auxiliary", 2),
                                         .keys = {{.left = key(1), .right = key(2)}},
                                         .build = BuildSide::kLeft,
                                         .estimate = 16});
  const auto root = PlanOf(Node(plan::JoinNode{.kind = plan::JoinKind::kAnti,
                                               .left = first,
                                               .right = probe("second_auxiliary", 4),
                                               .keys = {{.left = key(1), .right = key(4)}},
                                               .build = BuildSide::kLeft,
                                               .estimate = 16}),
                           1);
  auto ctx = ContextOf(nullptr);
  std::atomic<bool> used{false};
  ctx.shared_candidates_used = &used;
  auto result = RunPlan(root, ctx);
  ASSERT_TRUE(result.ok()) << result.status();
  EXPECT_TRUE(used.load());
  EXPECT_EQ((*result)->num_rows(), 0);
  const auto scans = log->names();
  EXPECT_FALSE(std::ranges::contains(scans, "first_auxiliary"));
  EXPECT_TRUE(std::ranges::contains(scans, "second_auxiliary"));
}

TEST_F(HashJoinPlanTest, SharedCandidateProbeSkipsInactiveDuplicatePairs) {
  const auto schema = arrow::schema({arrow::field("k", arrow::int64(), false),
                                     arrow::field("score", arrow::int64(), false),
                                     arrow::field("spare", arrow::int64(), false)});
  const auto scan = [&](const char* name, std::uint32_t id,
                        const std::vector<std::optional<int64_t>>& scores) {
    auto table = std::make_shared<MemoryTable>(
        schema,
        arrow::RecordBatchVector{BatchOf(
            schema, {Int64s(std::vector<std::optional<int64_t>>(scores.size(), 1)), Int64s(scores),
                     Int64s(std::vector<std::optional<int64_t>>(scores.size(), 9))})},
        /*split=*/true);
    return ScanOf(table, name, id);
  };
  const auto key = [](std::uint32_t id) {
    auto bound = Column(0, "k", LogicalType::kBigInt);
    bound.id = plan::ColumnId{id};
    return bound;
  };
  const auto score = [](int pos, std::uint32_t id) {
    return std::make_shared<const plan::Expr>(
        plan::Expr{.node = plan::ColumnExpr{.index = pos, .id = plan::ColumnId{id}},
                   .type = LogicalType::kBigInt});
  };
  std::vector<std::optional<int64_t>> scores(130, 2);
  scores[129] = 0;
  const auto stage = [&](plan::JoinKind kind, const plan::LogicalNodePtr& left,
                         const plan::LogicalNodePtr& right, std::uint32_t id) {
    return Node(plan::JoinNode{
        .kind = kind,
        .left = left,
        .right = right,
        .keys = {{.left = key(1), .right = key(id)}},
        .residual = {Comparison(plan::CompareOp::kLt, score(1, 2), score(4, id + 1))},
        .build = BuildSide::kLeft,
        .estimate = 130});
  };
  const auto first =
      stage(plan::JoinKind::kSemi, scan("seed", 1, scores), scan("approve", 3, {1}), 3);
  const auto last = stage(plan::JoinKind::kAnti, first, scan("reject", 7, {-1, -1, -1, -1, -1}), 7);
  auto ctx = ContextOf(nullptr, 2);
  std::atomic<bool> used{false};
  ctx.shared_candidates_used = &used;
  ProfileNode fused;
  auto result = RunPlan(PlanOf(last, 3), ctx, &fused);
  ASSERT_TRUE(result.ok()) << result.status();
  EXPECT_TRUE(used.load());
  EXPECT_EQ(RowsOf(**result), (Rows{{"1", "0", "9"}}));
  ASSERT_EQ(fused.name(), "SharedCandidateJoin");
  EXPECT_TRUE((*result)->schema()->field(0)->nullable());
  const auto children = fused.children();
  ASSERT_EQ(children.size(), 3U);
  const auto metrics = children[2]->children().front()->metrics();
  EXPECT_TRUE(std::ranges::any_of(metrics, [](const ProfileMetric& metric) {
    return metric.name == "pairs" && metric.value == 5;
  }));
  const auto parent =
      PlanOf(JoinOf(plan::JoinKind::kSemi, scan("parent", 10, {1}), last, {key(10)}, {key(1)}), 3);
  used.store(false);
  auto parent_fused = RunPlan(parent, ctx);
  ASSERT_TRUE(parent_fused.ok()) << parent_fused.status();
  EXPECT_TRUE(used.load());
  EXPECT_EQ(RowsOf(**parent_fused), (Rows{{"1", "1", "9"}}));
  ctx.shared_candidates_used = nullptr;
  auto parent_separate = RunPlan(parent, ctx);
  ASSERT_TRUE(parent_separate.ok()) << parent_separate.status();
  EXPECT_EQ(RowsOf(**parent_separate), RowsOf(**parent_fused));

  used.store(false);
  ctx.shared_candidates_used = &used;
  const auto wide = scan("reject", 7, std::vector<std::optional<int64_t>>(130, -1));
  auto declined = RunPlan(PlanOf(stage(plan::JoinKind::kAnti, first, wide, 7), 3), ctx);
  ASSERT_TRUE(declined.ok()) << declined.status();
  EXPECT_FALSE(used.load());
  EXPECT_EQ(RowsOf(**declined), RowsOf(**result));

  const auto metric_is = [](const ProfileNode& node, std::string_view name, int64_t value) {
    return std::ranges::any_of(node.metrics(), [&](const ProfileMetric& metric) {
      return metric.name == name && metric.value == value;
    });
  };
  EXPECT_TRUE(metric_is(fused, "candidate_rows_estimate", 130));
  EXPECT_TRUE(metric_is(fused, "candidate_later_probe_rows_estimate", 5));
  EXPECT_TRUE(metric_is(fused, "candidate_saved_inserts_estimate", 65));
  EXPECT_TRUE(metric_is(fused, "candidate_extra_work_estimate", 14));
  // The first comparison uses only the key. Retain the non-key score solely because the second
  // comparison reads it. The spare column proves that retaining score does not disable pruning.
  auto only_key = std::get<plan::JoinNode>(*first);
  only_key.right = scan("approve_all", 4, {2});
  only_key.keys.front().right = key(4);
  only_key.residual = {Comparison(plan::CompareOp::kLt, score(0, 1), score(4, 5))};
  for (const bool unbound_residual : {false, true}) {
    auto prune = std::get<plan::JoinNode>(*last);
    prune.left = Node(only_key);
    prune.right = scan("reject_one", 7, {1});
    prune.needed_above = {plan::ColumnId{1}};
    if (unbound_residual) {
      // The separate hash build also needs a conservative schema for a positional residual.
      only_key.needed_above.clear();
      prune.left = Node(only_key);
      prune.residual = {Comparison(plan::CompareOp::kLt, score(1, 0), score(4, 8))};
    }
    const auto plan = PlanOf(Node(std::move(prune)), 3);
    ProfileNode retention;
    auto rows = RunPlan(plan, ctx, &retention);
    ASSERT_TRUE(rows.ok()) << rows.status();
    ASSERT_EQ(retention.name(), "SharedCandidateJoin");
    EXPECT_EQ((*rows)->num_rows(), 129);
    EXPECT_TRUE(metric_is(*retention.children().front(), "cols_dropped", unbound_residual ? 0 : 1));
    if (!unbound_residual) {
      auto separate = RunPlan(plan, ContextOf(nullptr, 2));
      ASSERT_TRUE(separate.ok()) << separate.status();
      EXPECT_TRUE((*rows)->column(0)->Equals(*(*separate)->column(0)));
    }
  }

  // Keep enough duplicates to resume within a key range at every tested batch size.
  std::fill_n(scores.begin(), 69, 0);
  const auto many =
      stage(plan::JoinKind::kSemi, scan("seed", 1, scores), scan("approve", 4, {1}), 4);
  for (const bool alike : {false, true}) {
    auto reject = std::get<plan::JoinNode>(*last);
    reject.left = many;
    if (alike) {
      reject.residual = {Comparison(plan::CompareOp::kLt, score(0, 1), score(4, 8))};
    }
    const auto plan = PlanOf(Node(std::move(reject)), 3);
    for (const int64_t batch_size : {1, 2, 3, 64, 65}) {
      ctx.batch_size = batch_size;
      ProfileNode profile;
      auto rows = RunPlan(plan, ctx, &profile);
      ASSERT_TRUE(rows.ok()) << rows.status();
      ASSERT_EQ(profile.name(), "SharedCandidateJoin");
      EXPECT_TRUE(metric_is(profile, "survivors_phase_2", 70));
      const auto* probe = profile.children()[2]->children().front();
      EXPECT_TRUE(metric_is(*probe, "pairs", alike ? 5 : 350));
      auto separate = RunPlan(plan, ContextOf(nullptr, batch_size));
      ASSERT_TRUE(separate.ok()) << separate.status();
      EXPECT_EQ(RowsOf(**rows), RowsOf(**separate));
    }
  }
}

TEST_F(HashJoinPlanTest, FusedSemiAntiKeepsAnExistsMatchUntilARestrictedMatchRejectsIt) {
  const auto candidates_schema = arrow::schema(
      {arrow::field("ticket", arrow::int64()), arrow::field("owner", arrow::int64())});
  const auto activity_schema =
      arrow::schema({arrow::field("ticket", arrow::int64()), arrow::field("owner", arrow::int64()),
                     arrow::field("done", arrow::date32()), arrow::field("due", arrow::date32()),
                     arrow::field("category", arrow::int32())});
  const auto candidates = std::make_shared<MemoryTable>(
      candidates_schema,
      arrow::RecordBatchVector{BatchOf(
          candidates_schema,
          {Int64s({1, 2, 2, 3, 4, std::nullopt}), Int64s({10, 10, 10, 10, std::nullopt, 10})})},
      /*split=*/true);
  const auto activity = std::make_shared<MemoryTable>(
      activity_schema,
      arrow::RecordBatchVector{
          BatchOf(activity_schema,
                  {Int64s({1, 2, 3}), Int64s({20, 20, 10}), Dates({1, std::nullopt, 2}),
                   Dates({1, 1, 1}), Int32s({20, 20, 10})}),
          BatchOf(activity_schema,
                  {Int64s({1, 2, 4, std::nullopt}), Int64s({20, 10, 20, 20}), Dates({2, 2, 1, 2}),
                   Dates({1, 1, 1, 1}), Int32s({20, 10, 20, 20})})},
      /*split=*/true);
  const auto column = [](int pos, std::uint32_t id, const char* name, LogicalType type) {
    auto result = Column(pos, name, type);
    result.id = plan::ColumnId{id};
    return result;
  };
  const auto owner = [](int pos, std::uint32_t id) {
    return std::make_shared<const plan::Expr>(
        plan::Expr{.node = plan::ColumnExpr{.index = pos, .id = plan::ColumnId{id}},
                   .type = LogicalType::kBigInt});
  };
  const auto ticket = column(0, 1, "ticket", LogicalType::kBigInt);
  const auto all = ScanOf(activity, "all_activity", 3);
  const auto restricted =
      Node(plan::FilterNode{.input = ScanOf(activity, "restricted_activity", 17),
                            .predicates = {{.kind = plan::Predicate::Kind::kCompareColumns,
                                            .column = column(2, 19, "done", LogicalType::kDate),
                                            .other = column(3, 20, "due", LogicalType::kDate),
                                            .op = plan::CompareOp::kGt}}});
  const auto semi = Node(plan::JoinNode{
      .kind = plan::JoinKind::kSemi,
      .left = ScanOf(candidates, "candidates", 1),
      .right = all,
      .keys = {{.left = ticket, .right = column(0, 3, "ticket", LogicalType::kBigInt)}},
      .residual = {Comparison(plan::CompareOp::kNe, owner(1, 2), owner(3, 4))},
      .build = BuildSide::kLeft});
  plan::JoinNode anti{
      .kind = plan::JoinKind::kAnti,
      .left = semi,
      .right = restricted,
      .keys = {{.left = ticket, .right = column(0, 17, "ticket", LogicalType::kBigInt)}},
      .residual = {Comparison(plan::CompareOp::kNe, owner(1, 2), owner(3, 18))},
      .build = BuildSide::kLeft};
  const auto pool = MakeThreadPool();
  for (auto* executor : Executors(pool.get())) {
    ProfileNode fused(true);
    auto result = RunPlan(PlanOf(Node(anti), 2), ContextOf(executor, 1), &fused);
    ASSERT_TRUE(result.ok()) << result.status();
    EXPECT_EQ(fused.name(), "FusedSemiAntiJoin");
    EXPECT_TRUE(HasChoice(fused, "fusion", "same_probe"));
    EXPECT_NE(fused.detail().find("done > due"), std::string::npos);
    EXPECT_EQ(RowsOf(**result), (Rows{{"2", "10"}, {"2", "10"}}));
  }
  // A later semi join must leave the existing fused probe intact.
  auto outer = std::get<plan::JoinNode>(*semi);
  outer.left = Node(anti);
  outer.right = ScanOf(activity, "confirm", 23);
  outer.keys.front().right = column(0, 23, "ticket", LogicalType::kBigInt);
  outer.residual.clear();
  ProfileNode nested(true);
  auto confirmed = RunPlan(PlanOf(Node(std::move(outer)), 2), ContextOf(nullptr), &nested);
  ASSERT_TRUE(confirmed.ok()) << confirmed.status();
  EXPECT_TRUE(HasChoice(nested, "candidate_chain", "prefer_fusion"));
  EXPECT_EQ(RowsOf(**confirmed), (Rows{{"2", "10"}, {"2", "10"}}));

  const auto check_declined = [](const plan::JoinNode& join) {
    ProfileNode profile(true);
    auto rows = RunPlan(PlanOf(Node(join), 2), ContextOf(nullptr, 1), &profile);
    ASSERT_TRUE(rows.ok()) << rows.status();
    EXPECT_EQ(profile.name(), "RightJoin");
    EXPECT_TRUE(HasChoice(profile, "fusion"));
    EXPECT_FALSE(HasChoice(profile, "fusion", "same_probe"));
  };
  auto guarded = anti;
  auto probe_filter = std::get<plan::FilterNode>(*restricted);
  for (auto op : {plan::CompareOp::kLt, plan::CompareOp::kGe}) {
    probe_filter.predicates.front().op = op;
    guarded.right = Node(probe_filter);
    check_declined(guarded);
  }
  probe_filter = std::get<plan::FilterNode>(*restricted);
  probe_filter.input =
      ScanOf(std::make_shared<LoggedTable>(activity, "different", std::make_shared<ScanLog>()),
             "different_activity", 17);
  guarded.right = Node(probe_filter);
  check_declined(guarded);
  probe_filter = std::get<plan::FilterNode>(*restricted);
  const auto date_filter = probe_filter.predicates.front();
  probe_filter.predicates.push_back(date_filter);
  guarded.right = Node(probe_filter);
  check_declined(guarded);
  probe_filter.predicates = {{.kind = plan::Predicate::Kind::kCompareColumns,
                              .column = column(0, 17, "ticket", LogicalType::kBigInt),
                              .other = column(1, 18, "owner", LogicalType::kBigInt),
                              .op = plan::CompareOp::kGt}};
  guarded.right = Node(probe_filter);
  check_declined(guarded);
  guarded = anti;
  guarded.keys.front().null_equal = true;
  check_declined(guarded);
  guarded = anti;
  guarded.residual = {std::make_shared<const plan::Expr>(plan::Expr{
      .node =
          plan::PredicateExpr{.predicate = {.kind = plan::Predicate::Kind::kCompareColumns,
                                            .column = Column(0, "owner", LogicalType::kBigInt),
                                            .other = Column(1, "category", LogicalType::kInteger),
                                            .op = plan::CompareOp::kNe},
                              .operands = {owner(1, 2),
                                           std::make_shared<const plan::Expr>(plan::Expr{
                                               .node = plan::ColumnExpr{.index = 6,
                                                                        .id = plan::ColumnId{21}},
                                               .type = LogicalType::kInteger})}},
      .type = LogicalType::kBoolean})};
  check_declined(guarded);

  anti.residual = {Comparison(plan::CompareOp::kEq, owner(1, 2), owner(3, 18))};
  ProfileNode separate;
  auto distinct_predicates = RunPlan(PlanOf(Node(anti), 2), ContextOf(nullptr, 1), &separate);
  ASSERT_TRUE(distinct_predicates.ok()) << distinct_predicates.status();
  EXPECT_EQ(separate.name(), "RightJoin");
  EXPECT_EQ(RowsOf(**distinct_predicates), (Rows{{"1", "10"}}));
}

void ExpectBitmapBuildTiming(const ProfileNode& profile) {
  const auto inputs = profile.children();
  ASSERT_GE(inputs.size(), 2U);
  const auto& build = *inputs[1];
  ASSERT_EQ(build.name(), "HashBuild");
  const auto filter = MetricOf(build, "key_filter_build");
  const auto table = MetricOf(build, "table_build");
  const auto finish = MetricOf(build, "finish");
  if (!filter || !table || !finish) {
    FAIL() << "Missing key_filter_build, table_build or finish duration";
  }
  EXPECT_LE(*filter + *table, *finish);
  EXPECT_LE(*finish, build.time().count());
}

TEST_F(HashJoinPlanTest, SparseDirectBuildFiltersPayloadAtTheScan) {
  const auto probe = MixedTable("p", 2, 120, [](int64_t i) { return i % 80; });
  const auto build = MixedTable("b", 1, 5, [](int64_t i) { return i * 16; });
  ProfileNode profile(true);
  const auto plan = PlanOf(
      JoinOf(ScanOf(probe, "p"), ScanOf(build, "b"), {MixedColumn("p", 0)}, {MixedColumn("b", 0)}),
      6);
  auto op = BuildPhysicalPlan(plan, &profile);
  ASSERT_TRUE(op.ok()) << op.status();
  // Building the schema sample cannot yet tell whether a filter will be published.
  EXPECT_TRUE(HasChoiceIn(profile, "scan_candidate", "row_filter_or_part_skip"));
  EXPECT_FALSE(HasChoiceIn(profile, "key_scan", {}));
  auto result = Drain(**op, ContextOf(nullptr));
  ASSERT_TRUE(result.ok()) << result.status();
  EXPECT_TRUE(HasChoiceIn(profile, "key_scan", "sample_exact"));
  EXPECT_FALSE(HasChoiceIn(profile, "key_scan", "unpublished"));
  EXPECT_FALSE(HasChoiceIn(profile, "key_scan", "no_row_filter"));
  EXPECT_EQ(DirectBuildsIn(profile), 1);
  EXPECT_TRUE(HasChoiceIn(profile, "join_layout", "affordable"));
  EXPECT_TRUE(HasChoiceIn(profile, "scan_sample", "selective"));
  ExpectBitmapBuildTiming(profile);
  EXPECT_EQ(KeyFiltersIn(profile), 1);
  EXPECT_EQ(RowsOf(**result),
            ReferenceJoin(RowsOf(*probe), RowsOf(*build), {0}, {0}, BuildSide::kRight));
}

int CountBitmapChoiceNodes(const ProfileNode& node, std::string_view rule,
                           std::string_view reason) {
  int count = HasChoice(node, rule, reason) ? 1 : 0;
  for (const ProfileNode* child : node.children()) {
    count += CountBitmapChoiceNodes(*child, rule, reason);
  }
  return count;
}

enum class BitmapScenario { kControl, kPressure, kMultiple, kFallback, kPruned, kEmpty };

void CheckComponentBitmapUse(BitmapScenario scenario) {
  // Two values span the maximum 4 MiB bitmap.
  constexpr int64_t kMiB = int64_t{1024} * 1024;
  constexpr int64_t kMax = (32 * kMiB) - 1;
  const auto schema = Int64Schema({"id", "slot"});
  const bool fallback = scenario == BitmapScenario::kFallback;
  const auto build = std::make_shared<MemoryTable>(
      schema,
      arrow::RecordBatchVector{BatchOf(schema, {Int64s({1, 2}), Int64s({0, fallback ? 1 : kMax})})},
      true);
  const auto probe = std::make_shared<MemoryTable>(
      schema,
      arrow::RecordBatchVector{BatchOf(schema, {Int64s({1, 1, 1, 1}), Int64s({0, 3, 5, 6})}),
                               BatchOf(schema, {Int64s({2, 2, 2}), Int64s({kMax, 7, 9})})},
      true);
  // Use the ordinary sizing gate. The pruning case excludes the second part by ID.
  probe->set_claimed_rows(int64_t{16} * 1024 * 1024);
  const plan::BoundColumn id{.index = 0, .id = plan::ColumnId{1}, .name = "id"};
  const plan::BoundColumn slot{.index = 1, .id = plan::ColumnId{2}, .name = "slot"};
  const plan::BoundColumn lookup_id{.index = 0, .id = plan::ColumnId{3}, .name = "lk"};
  const plan::BoundColumn build_id{.index = 0, .id = plan::ColumnId{5}, .name = "id"};
  const plan::BoundColumn build_slot{.index = 1, .id = plan::ColumnId{6}, .name = "slot"};
  const bool empty = scenario == BitmapScenario::kEmpty;
  const auto lookup = KeyTable("l", 1, empty ? 0 : 3, [](int64_t i) { return i + 1; });
  auto scan = ScanOf(probe, "p", 1);
  if (scenario == BitmapScenario::kPruned) {
    scan = Node(plan::FilterNode{
        .input = scan,
        .predicates = {testing::Compare(id, plan::CompareOp::kEq, testing::BigInt(1))}});
  }
  const auto inner =
      JoinOf(plan::JoinKind::kInner, scan, ScanOf(lookup, "l", 3), {id}, {lookup_id});
  auto top = JoinOf(plan::JoinKind::kInner, inner, ScanOf(build, "b", 5), {id, slot},
                    {build_id, build_slot});
  const bool multiple = scenario == BitmapScenario::kMultiple || fallback;
  if (multiple) {
    // Both builds can offer a bitmap, but only the inner one rejects any sample keys.
    // When the inner keys are dense, the outer build must get its turn instead.
    const auto outer = std::make_shared<MemoryTable>(
        schema,
        arrow::RecordBatchVector{
            BatchOf(schema, {Int64s({1, 2, 1, 1, 1, 2, 2}), Int64s({0, kMax, 3, 5, 6, 7, 9})})},
        true);
    const plan::BoundColumn extra_id{.index = 0, .id = plan::ColumnId{7}, .name = "id"};
    const plan::BoundColumn extra_slot{.index = 1, .id = plan::ColumnId{8}, .name = "slot"};
    top = JoinOf(plan::JoinKind::kInner, top, ScanOf(outer, "c", 7), {id, slot},
                 {extra_id, extra_slot});
  }
  MemoryBudget budget((scenario == BitmapScenario::kPressure ? 6 : 64) * kMiB);
  std::atomic<bool> used = false;
  auto ctx = ContextOf(nullptr, 3, &budget);
  ctx.composite_filter_used = &used;
  ProfileNode profile(true);
  const auto result = RunPlan(PlanOf(top, multiple ? 8U : 6U), ctx, &profile);
  ASSERT_TRUE(result.ok()) << result.status();
  const auto allocated = CountBitmapChoiceNodes(profile, "composite_filter", "component_bitmap");
  const auto candidates = CountBitmapChoiceNodes(profile, "key_scan", "component_candidate");
  if (empty) {
    EXPECT_EQ((*result)->num_rows(), 0);
    EXPECT_TRUE(probe->scanned_parts().empty());
    EXPECT_EQ(allocated, 0);
    return;
  }
  const bool pruned = scenario == BitmapScenario::kPruned;
  ASSERT_EQ((*result)->num_rows(), pruned || fallback ? 1 : 2);
  if (scenario == BitmapScenario::kPressure || pruned) {
    EXPECT_EQ(allocated, 0);
    EXPECT_EQ(candidates, 0);
    EXPECT_LT(budget.max_memory(), 4 * kMiB);
    EXPECT_EQ(KeyFiltersIn(profile), 0);
    EXPECT_FALSE(HasChoiceIn(profile, "scan_sample", "pressure"));
    if (pruned) {
      EXPECT_FALSE(std::ranges::contains(probe->scanned_parts(), int64_t{1}));
    } else {
      EXPECT_EQ(probe->filtered_scans(), 0);
    }
    return;
  }
  EXPECT_EQ(allocated, 1);
  EXPECT_EQ(candidates, 1);
  EXPECT_LT(budget.max_memory(), 8 * kMiB);
  EXPECT_EQ(probe->filtered_scans(), fallback ? 0 : 2);
  EXPECT_EQ(HasChoiceIn(profile, "scan_sample", "low_rejection"), fallback);
}

TEST_F(HashJoinPlanTest, SparseBitmapControlFiltersBothParts) {
  CheckComponentBitmapUse(BitmapScenario::kControl);
}
TEST_F(HashJoinPlanTest, SparseBitmapDoesNotCausePressure) {
  CheckComponentBitmapUse(BitmapScenario::kPressure);
}
TEST_F(HashJoinPlanTest, SparseBitmapOnlyBuildsTheSelectedCandidate) {
  CheckComponentBitmapUse(BitmapScenario::kMultiple);
}
TEST_F(HashJoinPlanTest, SparseBitmapTriesOuterBuildAfterDenseKeys) {
  CheckComponentBitmapUse(BitmapScenario::kFallback);
}
TEST_F(HashJoinPlanTest, SparseBitmapUsesTheRemainingProbeRows) {
  CheckComponentBitmapUse(BitmapScenario::kPruned);
}
TEST_F(HashJoinPlanTest, SparseBitmapSkipsAnEmptyProbePipeline) {
  CheckComponentBitmapUse(BitmapScenario::kEmpty);
}

TEST_F(HashJoinPlanTest, SparseCompositeKeyFiltersOnlySafeSelectiveProbeParts) {
  const auto schema = Int64Schema({"id", "slot"});
  const auto build = std::make_shared<MemoryTable>(
      schema,
      arrow::RecordBatchVector{
          BatchOf(schema, {Int64s({1, 1, 2, 1}), Int64s({-17, -17, 65, std::nullopt})})},
      /*split=*/true);
  const plan::BoundColumn id{.index = 0, .id = plan::ColumnId{1}, .name = "id"};
  const plan::BoundColumn slot{.index = 1, .id = plan::ColumnId{2}, .name = "slot"};
  const plan::BoundColumn lookup_id{.index = 0, .id = plan::ColumnId{3}, .name = "lk"};
  const plan::BoundColumn build_id{.index = 0, .id = plan::ColumnId{5}, .name = "id"};
  const plan::BoundColumn build_slot{.index = 1, .id = plan::ColumnId{6}, .name = "slot"};
  enum class Case : std::uint8_t {
    kSecond,
    kFirst,
    kSmallProbe,
    kRetry,
    kDisabled,
    kNullEqual,
    kLeft,
    kSingle
  };
  using enum Case;
  for (const Case which :
       {kSecond, kFirst, kSmallProbe, kRetry, kDisabled, kNullEqual, kLeft, kSingle}) {
    SCOPED_TRACE(static_cast<int>(which));
    // Most slots miss in part 0. In part 1 every slot hits, but (1, 65) still fails the full
    // comparison. The duplicate (1, -17) must produce both matches.
    const auto probe = std::make_shared<MemoryTable>(
        schema,
        arrow::RecordBatchVector{BatchOf(schema, {Int64s({1, 2, 1, 1, 1, 3}),
                                                  Int64s({-17, -17, 0, 1, std::nullopt, 42})}),
                                 BatchOf(schema, {Int64s({2, 1}), Int64s({65, 65})})},
        /*split=*/true);
    constexpr int64_t kMinProbeRows = int64_t{16} * 1024 * 1024;
    probe->set_claimed_rows(which == kSmallProbe ? kMinProbeRows - 1 : kMinProbeRows);
    // Only the row with slot 42 violates scalar cardinality. Filtering before SINGLE would
    // silently discard that error.
    const auto lookup = KeyTable("l", 1, which == kSingle ? 4 : 3,
                                 [](int64_t i) { return std::min<int64_t>(i + 1, 3); });
    const auto inner = JoinOf(which == kSingle ? plan::JoinKind::kSingle : plan::JoinKind::kInner,
                              ScanOf(probe, "p", 1), ScanOf(lookup, "l", 3), {id}, {lookup_id});
    const auto kind = which == kLeft ? plan::JoinKind::kLeft : plan::JoinKind::kInner;
    auto join = std::get<plan::JoinNode>(
        *JoinOf(kind, inner, ScanOf(build, "b", 5), {id, slot}, {build_id, build_slot}));
    if (which == kFirst) {
      std::ranges::reverse(join.keys);
    } else if (which == kNullEqual) {
      join.keys[1].null_equal = true;
    } else if (which == kDisabled) {
      join.probe_row_filter = std::make_shared<const plan::ProbeRowFilterBinding>(
          plan::ProbeRowFilterBinding{.disabled = true, .local = true});
    }
    std::atomic<bool> used = false;
    auto ctx = ContextOf(nullptr);
    ctx.composite_filter_used = which == kRetry ? nullptr : &used;
    ProfileNode profile(true);
    const auto result = RunPlan(PlanOf(Node(std::move(join)), 6), ctx, &profile);
    const bool filtered = which == kSecond || which == kFirst;
    EXPECT_EQ(probe->filtered_scans(), filtered ? 1 : 0);
    EXPECT_EQ(KeyFiltersIn(profile), filtered ? 1 : 0);
    if (filtered) {
      EXPECT_TRUE(used.load());
      EXPECT_TRUE(HasChoiceIn(profile, "composite_filter", "component_bitmap"));
      ExpectBitmapBuildTiming(profile);
      EXPECT_EQ(HasChoiceIn(profile, "composite_filter", "component_unavailable"),
                which == kSecond);
      EXPECT_TRUE(HasChoiceIn(profile, "scan_sample", "selective"));
      EXPECT_TRUE(HasChoiceIn(profile, "scan_sample", "low_rejection"));
    } else if (which == kRetry) {
      EXPECT_TRUE(HasChoiceIn(profile, "composite_filter", "component_disabled"));
      ASSERT_GE(profile.children().size(), 2U);
      EXPECT_FALSE(MetricOf(*profile.children()[1], "key_filter_build").has_value());
    }
    if (which == kSingle) {
      ASSERT_TRUE(result.status().IsExecutionError()) << result.status();
      EXPECT_TRUE(result.status().message().contains("More than one row returned by a subquery"));
      continue;
    }
    ASSERT_TRUE(result.ok()) << result.status();
    const auto pairs = ReferenceJoin(RowsOf(*probe), RowsOf(*lookup), {0}, {0});
    EXPECT_EQ(RowsOf(**result), ReferenceOf(kind, pairs, RowsOf(*build), {0, 1}, {0, 1}, 2, {},
                                            {false, which == kNullEqual}));
  }
}

TEST_F(HashJoinPlanTest, SingleCompositeJoinSamplesOneComponentAndChecksBothKeys) {
  const auto schema =
      arrow::schema({arrow::field("id", arrow::int64()), arrow::field("slot", arrow::int32())});
  const auto id = Column(0, "id", LogicalType::kBigInt);
  const auto slot = Column(1, "slot", LogicalType::kInteger);
  enum class Case : std::uint8_t {
    kSemi,
    kPredicate,
    kDecline,
    kInner,
    kDense,
    kSmall,
    kRetry,
    kNullEqual,
    kAnti,
    kBarrier,
    kBuildLeft
  };
  using enum Case;
  for (const Case which : {kSemi, kPredicate, kDecline, kInner, kDense, kSmall, kRetry, kNullEqual,
                           kAnti, kBarrier, kBuildLeft}) {
    SCOPED_TRACE(static_cast<int>(which));
    // The first component is dense. Only part 0 benefits from filtering on slot, and (2, -9)
    // still misses the pair. The duplicate build key produces one SEMI row and two INNER rows.
    const int32_t high = which == kDense ? -8 : 80;
    const auto build = std::make_shared<MemoryTable>(
        schema, arrow::RecordBatchVector{
                    BatchOf(schema, {Int64s({1, 1, 2, 1}), Int32s({-9, -9, high, std::nullopt})})});
    const auto probe = std::make_shared<MemoryTable>(
        schema,
        arrow::RecordBatchVector{
            BatchOf(schema, {Int64s({1, 2, 1, 2, 1, 1}), Int32s({-9, -9, 0, 7, std::nullopt, 3})}),
            BatchOf(schema, {Int64s({2, 1}), Int32s({high, high})})},
        /*split=*/true);
    constexpr int64_t kMinProbe = int64_t{16} * 1024 * 1024;
    probe->set_claimed_rows(which == kSmall ? kMinProbe - 1 : kMinProbe);
    auto input = ScanOf(probe, "p");
    auto rows = RowsOf(*probe);
    const bool pushed = which == kPredicate || which == kDecline;
    if (pushed) {
      input = Node(plan::FilterNode{
          .input = input,
          .predicates = {testing::Compare(id, plan::CompareOp::kEq, testing::BigInt(1))}});
      std::erase_if(rows, [](const auto& row) { return row[0] != "1"; });
    } else if (which == kBarrier) {
      // This mixed-width comparison holds on every matching pair but cannot be skipped.
      input = Node(plan::FilterNode{.input = input,
                                    .predicates = {{.kind = plan::Predicate::Kind::kCompareColumns,
                                                    .column = id,
                                                    .other = slot,
                                                    .op = plan::CompareOp::kNe}}});
    }
    const bool inner = which == kInner || which == kBuildLeft;
    const auto membership = which == kAnti ? plan::JoinKind::kAnti : plan::JoinKind::kSemi;
    const auto kind = inner ? plan::JoinKind::kInner : membership;
    auto join =
        std::get<plan::JoinNode>(*JoinOf(kind, input, ScanOf(build, "b"), {id, slot}, {id, slot}));
    join.keys[1].null_equal = which == kNullEqual;
    if (which == kBuildLeft) {
      std::swap(join.left, join.right);
      join.build = BuildSide::kLeft;
    }
    std::atomic<bool> used = false;
    // Both parts start with two hits. A declined first batch must stay declined on later misses.
    auto ctx = ContextOf(nullptr, /*batch_size=*/which == kDecline ? 2 : 5);
    ctx.composite_filter_used = which == kRetry ? nullptr : &used;
    ProfileNode profile(true);
    const auto result = RunPlan(PlanOf(Node(std::move(join)), inner ? 4U : 2U), ctx, &profile);
    ASSERT_TRUE(result.ok()) << result.status();
    EXPECT_EQ(RowsOf(**result), ReferenceOf(kind, rows, RowsOf(*build), {0, 1}, {0, 1}, 2, {},
                                            {false, which == kNullEqual}));
    const bool bitmap = which == kSemi || pushed || which == kInner;
    EXPECT_EQ(HasChoiceIn(profile, "composite_filter", "component_bitmap"), bitmap);
    EXPECT_EQ(HasChoiceIn(profile, "composite_filter", "component_disabled"), which == kRetry);
    EXPECT_EQ(KeyFiltersIn(profile), bitmap && which != kDecline ? 1 : 0);
    if (pushed) {
      // The pushed predicate already needs filtered decoding. Sample in that same read.
      EXPECT_EQ(probe->scanned_parts(), (std::vector<int64_t>{0, 1}));
      const ProfileNode* scan = &profile;
      while (scan->name() != "Scan") {
        ASSERT_FALSE(scan->children().empty());
        scan = scan->children().front();
      }
      EXPECT_EQ(MetricOf(*scan, "key_dropped"),
                which == kDecline ? std::nullopt : std::optional{3});
    }
    if (bitmap) {
      EXPECT_TRUE(used.load());
      EXPECT_EQ(HasChoiceIn(profile, "scan_sample", "selective"), which != kDecline);
      EXPECT_TRUE(HasChoiceIn(profile, "scan_sample", "low_rejection"));
    }
  }
}

TEST_F(HashJoinPlanTest, RoutedPeriodScanOnlyUsesThePartPruningHint) {
  const auto probe = KeyTable("p", 2, 120, [](int64_t i) { return i % 80; });
  const auto build = KeyTable("b", 1, 5, [](int64_t i) { return i * 16; });
  auto join = std::get<plan::JoinNode>(*JoinOf(ScanOf(probe, "p"), ScanOf(build, "b"),
                                               {MixedColumn("p", 0)}, {MixedColumn("b", 0)}));
  join.routes_periods = true;
  ProfileNode profile(true);
  auto result = RunPlan(PlanOf(Node(std::move(join)), 4), ContextOf(nullptr), &profile);
  ASSERT_TRUE(result.ok()) << result.status();
  EXPECT_EQ((*result)->num_rows(), 15);
  EXPECT_EQ(probe->mapped_scans(), 2);
  EXPECT_TRUE(HasChoiceIn(profile, "key_scan", "period_route"));
  EXPECT_FALSE(HasChoiceIn(profile, "key_scan", "sample_exact"));
}

TEST_F(HashJoinPlanTest, SparseDirectBuildKeepsOrdinaryScanWhenTheProbeMatches) {
  const auto probe = MixedTable("p", 2, 120, [](int64_t i) { return (i % 5) * 16; });
  const auto build = MixedTable("b", 1, 5, [](int64_t i) { return i * 16; });
  ProfileNode profile(true);
  const auto plan = PlanOf(
      JoinOf(ScanOf(probe, "p"), ScanOf(build, "b"), {MixedColumn("p", 0)}, {MixedColumn("b", 0)}),
      6);
  auto result = RunPlan(plan, ContextOf(nullptr), &profile);
  ASSERT_TRUE(result.ok()) << result.status();
  EXPECT_EQ(DirectBuildsIn(profile), 1);
  EXPECT_TRUE(HasChoiceIn(profile, "join_layout", "affordable"));
  EXPECT_TRUE(HasChoiceIn(profile, "scan_sample", "low_rejection"));
  EXPECT_EQ(KeyFiltersIn(profile), 0);
  EXPECT_EQ(probe->filtered_scans(), 0);
  EXPECT_EQ((*result)->num_rows(), 240);
}

// The direct layout's prefix sum is handed to the executor above a span threshold, and every other
// fixture in this file is orders of magnitude below it -- so without this case **the parallel path
// is reached by no hermetic test at all**, only by a benchmark. Measured, not assumed: asserting
// that the serial path is always taken passed all 2882 tests before this was added, and fails here.
//
// That, and not the blocking algebra, is what this case is for: the algebra is already covered,
// since 64 blocks over even a tiny span leave several of them non-empty, and four existing cases
// fail if a block's total is wrong. What only a real executor can expose is a race between the
// blocks, so both arms are run and compared. The per-pair key check is cheap and pins the symptom
// a bad offset produces -- a key's row refs landing in another key's range -- rather than leaving
// the failure to show up as a row count.
TEST_F(HashJoinPlanTest, TheDirectLayoutsBlockedPrefixSumAgreesWithTheSerialOne) {
  const auto pool = MakeThreadPool();
  const auto pk = MixedColumn("p", 0);
  const auto bk = MixedColumn("b", 0);
  // 50,000 build rows 25 apart: a span of 1,249,975, which is under 32 slots a row (so the layout
  // is direct) and over the million entries above which the scan is handed to the executor.
  const auto build_keys = [](int64_t i) -> std::optional<int64_t> { return i * 25; };
  // Every probe key is a build key, so each probe row matches exactly one build row.
  const auto probe_keys = [](int64_t i) -> std::optional<int64_t> { return (i * 25) % 1250000; };
  const auto build = MixedTable("b", 10, 5000, build_keys);
  Rows serial;
  Rows parallel;
  for (arrow::internal::Executor* executor : Executors(pool.get())) {
    const auto probe = MixedTable("p", 4, 500, probe_keys);
    ProfileNode profile;
    auto got = RunPlan(
        PlanOf(JoinOf(plan::JoinKind::kInner, ScanOf(probe, "p"), ScanOf(build, "b"), {pk}, {bk}),
               6),
        ContextOf(executor), &profile);
    ASSERT_TRUE(got.ok()) << got.status().ToString();
    EXPECT_EQ(DirectBuildsIn(profile), 1) << "the fixture must produce a direct build";
    Rows rows = RowsOf(**got);
    EXPECT_EQ(rows.size(), 2000U) << "every probe row matches one build row";
    // Columns are the probe's three then the build's three, so cell 0 is the probe key and cell 3
    // the build key. A prefix sum that placed the refs wrongly pairs a probe row with another
    // key's rows.
    for (const auto& row : rows) {
      ASSERT_GE(row.size(), 4U);
      EXPECT_EQ(row[0], row[3]) << "a pair whose keys differ means the row refs went to the wrong "
                                   "range";
    }
    std::ranges::sort(rows);
    (executor == nullptr ? serial : parallel) = std::move(rows);
  }
  EXPECT_EQ(serial, parallel) << "the blocked scan must not depend on how it was scheduled";
  EXPECT_FALSE(serial.empty());
}

// A pipeline of two joins whose INNERMOST build can publish nothing -- its key is a VARCHAR, which
// no build hashes the way a scan would (CanPublishKeyFilter) -- takes the filter of the join above
// it instead. Before this, the scan asked the innermost join alone and so ran unfiltered through
// every row the second join was about to reject.
//
// Two arms, and the second is the premise rather than a comment: the same plan without the outer
// join must filter nothing at all, or the filter the first arm counts could be the string join's
// and this case would be testing the behaviour it already had. The control is the same two-join
// plan over a probe that claims too few rows for D1's share gate, so its answer comes out of an
// unfiltered scan: a filter that dropped a row the joins must keep shows up as a difference.
TEST_F(HashJoinPlanTest, AFilterComesFromTheJoinAboveWhenTheInnermostPublishesNone) {
  const auto pool = MakeThreadPool();
  const auto ps = MixedColumn("p", 1);  // p_s VARCHAR: the innermost join's key, never filtered on
  const auto bs = MixedColumn("b", 1);
  const auto pk = MixedColumn("p", 0);  // p_k BIGINT, at 0 of the string join's output too
  const auto ck = MixedColumn("c", 0);
  const auto probe_keys = [](int64_t i) -> std::optional<int64_t> {
    return i % 37 == 11 ? std::optional<int64_t>{} : std::optional<int64_t>(i % 60);
  };
  // Five keys inside a span of 51, so the build is DIRECT (under 32 slots a row) and covers 5 of
  // 51 slots -- under the eighth kFilterKeySpanShare allows, so the filter is read. The keys are
  // 0, 10, 20, 30 and 50 against probe keys 0 to 59: most probe rows cannot match.
  const auto sparse = [](int64_t i) -> std::optional<int64_t> {
    constexpr std::array<int64_t, 5> kKeys = {0, 10, 20, 30, 50};
    return kKeys[static_cast<std::size_t>(i % 5)];
  };
  for (arrow::internal::Executor* executor : Executors(pool.get())) {
    SCOPED_TRACE(executor == nullptr ? "one thread" : "pool");
    const auto strings = MixedTable("b", 1, 5, probe_keys);
    const auto keyed = MixedTable("c", 1, 5, sparse);
    const auto one = MixedTable("p", 6, 80, probe_keys);
    ProfileNode got_profile;
    auto got = RunPlan(PlanOf(JoinOf(plan::JoinKind::kInner,
                                     JoinOf(plan::JoinKind::kInner, ScanOf(one, "p"),
                                            ScanOf(strings, "b"), {ps}, {bs}),
                                     ScanOf(keyed, "c"), {pk}, {ck}),
                              9),
                       ContextOf(executor), &got_profile);
    ASSERT_TRUE(got.ok()) << got.status().ToString();
    EXPECT_EQ(KeyFiltersIn(got_profile), 1) << "the outer join's build must filter the scan";
    EXPECT_EQ(one->filtered_scans(), 6);
    EXPECT_GE(DirectBuildsIn(got_profile), 1) << "the fixture must produce the direct build";
    // The premise: the innermost join on its own filters nothing, so the filter above is new.
    const auto alone = MixedTable("p", 6, 80, probe_keys);
    ProfileNode alone_profile;
    auto inner = RunPlan(
        PlanOf(JoinOf(plan::JoinKind::kInner, ScanOf(alone, "p"), ScanOf(strings, "b"), {ps}, {bs}),
               6),
        ContextOf(executor), &alone_profile);
    ASSERT_TRUE(inner.ok()) << inner.status().ToString();
    EXPECT_EQ(KeyFiltersIn(alone_profile), 0) << "a VARCHAR key can publish no filter";
    EXPECT_EQ(alone->filtered_scans(), 0);
    // The answer, from a plan whose share gate refuses the filter.
    const auto two = MixedTable("p", 6, 80, probe_keys);
    two->set_claimed_rows(16);  // 16 / kFilterBuildShare is 1, under the 5 build rows: refused
    ProfileNode control_profile;
    auto control = RunPlan(PlanOf(JoinOf(plan::JoinKind::kInner,
                                         JoinOf(plan::JoinKind::kInner, ScanOf(two, "p"),
                                                ScanOf(strings, "b"), {ps}, {bs}),
                                         ScanOf(keyed, "c"), {pk}, {ck}),
                                  9),
                           ContextOf(executor), &control_profile);
    ASSERT_TRUE(control.ok()) << control.status().ToString();
    EXPECT_EQ(KeyFiltersIn(control_profile), 0) << "the control must not filter on the keys";
    EXPECT_EQ(RowsOf(**got), RowsOf(**control));
    EXPECT_FALSE(RowsOf(**got).empty());
  }
}

// The key's position comes from the join that publishes the filter, where it is a position in that
// join's probe input and not in the scan: a join below that the pipeline runs through the RIGHT
// input of -- a build=left join, ADR 0026's C2b shape -- puts the scan's columns behind its build's
// and shifts every position by that width. The walk takes it off again.
//
// Mutation-checked, because an index is the one thing here that fails quietly: with the subtraction
// gone the position lands past this scan's three fields and no filter is attached at all, so the
// count below falls to 0. The answer comparison is what would catch a position that is wrong but
// still in range -- a filter built from one column and read against another drops rows that match.
TEST_F(HashJoinPlanTest, AFilterFromAboveAJoinThatProbesItsRightInputFindsTheKeyAnyway) {
  const auto pool = MakeThreadPool();
  const auto bs = MixedColumn("b", 1);  // the innermost join's keys, each in its own input
  const auto ps = MixedColumn("p", 1);
  // p_k BIGINT at 3 of the join below's output, which puts its build's three columns first.
  const auto pk = MixedColumn("p", 0, 3);
  const auto ck = MixedColumn("c", 0);
  const auto probe_keys = [](int64_t i) -> std::optional<int64_t> {
    return i % 37 == 11 ? std::optional<int64_t>{} : std::optional<int64_t>(i % 60);
  };
  const auto sparse = [](int64_t i) -> std::optional<int64_t> {
    constexpr std::array<int64_t, 5> kKeys = {0, 10, 20, 30, 50};
    return kKeys[static_cast<std::size_t>(i % 5)];
  };
  for (arrow::internal::Executor* executor : Executors(pool.get())) {
    SCOPED_TRACE(executor == nullptr ? "one thread" : "pool");
    const auto strings = MixedTable("b", 1, 5, probe_keys);
    const auto keyed = MixedTable("c", 1, 5, sparse);
    const auto one = MixedTable("p", 6, 80, probe_keys);
    ProfileNode got_profile;
    auto got = RunPlan(PlanOf(JoinOf(plan::JoinKind::kInner,
                                     JoinOf(ScanOf(one, "p", 1), ScanOf(strings, "b", 11), {ps},
                                            {bs}, BuildSide::kLeft),
                                     ScanOf(keyed, "c", 21), {pk}, {ck}),
                              9),
                       ContextOf(executor), &got_profile);
    ASSERT_TRUE(got.ok()) << got.status().ToString();
    EXPECT_EQ(KeyFiltersIn(got_profile), 1) << "the key is at 3 above and at 0 in the scan";
    EXPECT_EQ(one->filtered_scans(), 6);
    const auto two = MixedTable("p", 6, 80, probe_keys);
    two->set_claimed_rows(16);  // under D1's share gate: the same answer, unfiltered
    ProfileNode control_profile;
    auto control = RunPlan(PlanOf(JoinOf(plan::JoinKind::kInner,
                                         JoinOf(ScanOf(two, "p", 1), ScanOf(strings, "b", 11), {ps},
                                                {bs}, BuildSide::kLeft),
                                         ScanOf(keyed, "c", 21), {pk}, {ck}),
                                  9),
                           ContextOf(executor), &control_profile);
    ASSERT_TRUE(control.ok()) << control.status().ToString();
    EXPECT_EQ(KeyFiltersIn(control_profile), 0);
    EXPECT_EQ(RowsOf(**got), RowsOf(**control));
    EXPECT_FALSE(RowsOf(**got).empty());
  }
}

// The outer join can prune parts and offer a per-row filter when the innermost join publishes no
// filter. The control reports no statistics, so it scans every part and must give the same answer.
TEST_F(HashJoinPlanTest, APartHoldingNoKeyOfTheJoinAboveIsNotScannedEither) {
  const auto pool = MakeThreadPool();
  const auto ps = MixedColumn("p", 1);
  const auto bs = MixedColumn("b", 1);
  const auto pk = MixedColumn("p", 0);
  const auto ck = MixedColumn("c", 0);
  // The higher key is the original choice for this pipeline. It can still prune across a
  // lower residual when the innermost join has no key filter.
  const auto residual = Condition(plan::CompareOp::kGe, 0, ConstantOf(0));
  // The probe's 6 parts tile the key domain 80 at a time: part 0 holds 0..79, part 1 80..159 and
  // so on, which is the shape a sorted Parquet column has.
  const auto probe_keys = [](int64_t i) -> std::optional<int64_t> { return i; };
  // Five keys inside part 0, spread so the build is direct and covers 5 of 51 slots: parts 1 to 5
  // hold nothing this join can match, and the per-row filter is read as well.
  const auto sparse = [](int64_t i) -> std::optional<int64_t> {
    constexpr std::array<int64_t, 5> kKeys = {0, 10, 20, 30, 50};
    return kKeys[static_cast<std::size_t>(i % 5)];
  };
  for (arrow::internal::Executor* executor : Executors(pool.get())) {
    SCOPED_TRACE(executor == nullptr ? "one thread" : "pool");
    const auto strings = MixedTable("b", 1, 5, probe_keys);
    const auto keyed = MixedTable("c", 1, 5, sparse);
    const auto one = MixedTable("p", 6, 80, probe_keys);
    ProfileNode got_profile;
    auto got = RunPlan(PlanOf(JoinOf(plan::JoinKind::kInner,
                                     JoinOf(plan::JoinKind::kInner, ScanOf(one, "p"),
                                            ScanOf(strings, "b"), {ps}, {bs}, {residual}),
                                     ScanOf(keyed, "c"), {pk}, {ck}),
                              9),
                       ContextOf(executor), &got_profile);
    ASSERT_TRUE(got.ok()) << got.status().ToString();
    EXPECT_EQ(one->scanned_parts(), (std::vector<int64_t>{0})) << "only part 0 holds a build key";
    EXPECT_EQ(KeyFiltersIn(got_profile), 1) << "and the rows of that part are filtered too";
    // The answer, from a table whose statistics prune nothing: a part wrongly skipped loses rows.
    const auto two = MixedTable("p", 6, 80, probe_keys);
    two->set_stats(false);
    auto control = RunPlan(PlanOf(JoinOf(plan::JoinKind::kInner,
                                         JoinOf(plan::JoinKind::kInner, ScanOf(two, "p"),
                                                ScanOf(strings, "b"), {ps}, {bs}, {residual}),
                                         ScanOf(keyed, "c"), {pk}, {ck}),
                                  9),
                           ContextOf(executor));
    ASSERT_TRUE(control.ok()) << control.status().ToString();
    EXPECT_EQ(two->scanned_parts(), (std::vector<int64_t>{0, 1, 2, 3, 4, 5}));
    EXPECT_EQ(RowsOf(**got), RowsOf(**control));
    EXPECT_FALSE(RowsOf(**got).empty());
  }
}

TEST_F(HashJoinPlanTest, TwoJoinsPruneDifferentPartsWithAtMostOneRowFilter) {
  constexpr int64_t kRowsPerPart = 80;
  const auto upper = MixedTable("c", 1, 2, [](int64_t i) { return i * 2 * kRowsPerPart; });
  for (const int64_t stride : {int64_t{1}, int64_t{1000}}) {
    SCOPED_TRACE(stride);
    // The innermost key is constant within each part. Its build misses part 2, while the upper
    // build on the row id misses part 1. Only part 0 can satisfy both joins.
    const auto first = MixedTable("b", 1, 2, [stride](int64_t i) { return i * stride; });
    const auto fact = [stride] {
      return MixedTable("p", 3, kRowsPerPart,
                        [stride](int64_t i) { return (i / kRowsPerPart) * stride; });
    };
    const auto plan = [&](const std::shared_ptr<MemoryTable>& probe) {
      // A residual on the publishing join cannot run for a probe key with no match.
      const auto residual = Condition(plan::CompareOp::kGe, 0, ConstantOf(0));
      return PlanOf(
          JoinOf(plan::JoinKind::kInner,
                 JoinOf(plan::JoinKind::kInner, ScanOf(probe, "p"), ScanOf(first, "b"),
                        {MixedColumn("p", 0)}, {MixedColumn("b", 0)}),
                 ScanOf(upper, "c"), {MixedColumn("p", 2)}, {MixedColumn("c", 0)}, {residual}),
          9);
    };
    const auto probe = fact();
    ProfileNode profile;
    auto got = RunPlan(plan(probe), ContextOf(nullptr), &profile);
    ASSERT_TRUE(got.ok()) << got.status().ToString();
    EXPECT_EQ(probe->scanned_parts(), (std::vector<int64_t>{0}));
    // A dense first build leaves the row-filter slot to the higher join. With either layout
    // only one filter is attached to the part that survives both builds' pruning.
    const bool direct = stride == 1;
    EXPECT_EQ(DirectBuildsIn(profile), direct ? 1 : 0);
    EXPECT_EQ(KeyFiltersIn(profile), 1);
    EXPECT_EQ(probe->filtered_scans(), 1);

    const auto control = fact();
    control->set_stats(false);
    auto expected = RunPlan(plan(control), ContextOf(nullptr));
    ASSERT_TRUE(expected.ok()) << expected.status().ToString();
    EXPECT_EQ(control->scanned_parts(), (std::vector<int64_t>{0, 1, 2}));
    EXPECT_EQ((*got)->num_rows(), 1);
    EXPECT_EQ(RowsOf(**got), RowsOf(**expected));
  }
}

TEST_F(HashJoinPlanTest, NarrowDirectBuildFiltersWidePartsThroughAnEarlierJoin) {
  // The four-key lookup can use an interval at 4x its span. At 8x the existing
  // general-purpose filter can also run. A 24-key part exercises only the interval.
  for (const int64_t rows_per_part : {24, 80}) {
    SCOPED_TRACE(rows_per_part);
    const auto first = MixedTable("b", 1, rows_per_part, [](int64_t i) { return i; });
    const auto upper = MixedTable("c", 1, 4, [](int64_t i) { return i + 10; });
    const auto fact = [rows_per_part] {
      const auto part_size = rows_per_part + 1;
      return MixedTable("p", 6, part_size,
                        [rows_per_part, part_size](int64_t i) -> std::optional<int64_t> {
                          const auto key = i % part_size;
                          return key == rows_per_part ? std::nullopt : std::optional(key);
                        });
    };
    const auto plan = [&](const std::shared_ptr<MemoryTable>& probe) {
      const auto key = MixedColumn("p", 0);
      const auto inner =
          JoinOf(ScanOf(probe, "p"), ScanOf(first, "b"), {key}, {MixedColumn("b", 0)});
      return PlanOf(JoinOf(inner, ScanOf(upper, "c"), {key}, {MixedColumn("c", 0)}), 9);
    };

    const auto probe = fact();
    ProfileNode profile(true);
    const auto got = RunPlan(plan(probe), ContextOf(nullptr), &profile);
    ASSERT_TRUE(got.ok()) << got.status();
    EXPECT_EQ(DirectBuildsIn(profile), 2);
    EXPECT_EQ(KeyFiltersIn(profile), 1);
    EXPECT_TRUE(HasChoiceIn(profile, "key_scan", rows_per_part == 24 ? "dense_range" : "narrow"));
    EXPECT_EQ(probe->filtered_scans(), 6);

    const auto control = fact();
    control->set_stats(false);
    const auto expected = RunPlan(plan(control), ContextOf(nullptr));
    ASSERT_TRUE(expected.ok()) << expected.status();
    EXPECT_EQ(control->filtered_scans(), 0);
    EXPECT_EQ((*got)->num_rows(), 24);
    EXPECT_EQ(RowsOf(**got), RowsOf(**expected));
  }
}

TEST_F(HashJoinPlanTest, DenseRangeFromAHigherJoinKeepsEarlierJoinErrorsInTheSamePart) {
  constexpr int64_t kRowsPerPart = 24;
  const auto first = MixedTable("b", 1, kRowsPerPart, [](int64_t i) { return i; });
  const auto upper = MixedTable("d", 1, 4, [](int64_t i) { return i; });
  const auto key = MixedColumn("p", 0);
  for (const bool single : {false, true}) {
    SCOPED_TRACE(single);
    const auto probe = MixedTable("p", 6, kRowsPerPart, [](int64_t i) { return i % kRowsPerPart; });
    const auto guarded = MixedTable("c", 1, kRowsPerPart + (single ? 1 : 0),
                                    [](int64_t i) { return std::min(i, kRowsPerPart - 1); });
    const auto inner = JoinOf(ScanOf(probe, "p"), ScanOf(first, "b"), {key}, {MixedColumn("b", 0)});
    // The later interval would retain keys 0 through 3. On the other keys in the same part,
    // the residual overflows, or the scalar join finds a duplicate for key 23.
    const auto residual = Condition(plan::CompareOp::kGe, 0,
                                    Times(ColumnAt(0, LogicalType::kBigInt),
                                          ConstantOf(std::numeric_limits<int64_t>::max() / 3)));
    const auto middle = JoinOf(single ? plan::JoinKind::kSingle : plan::JoinKind::kInner, inner,
                               ScanOf(guarded, "c"), {key}, {MixedColumn("c", 0)},
                               single ? std::vector<plan::ExprPtr>{} : std::vector{residual});
    const auto outer = JoinOf(middle, ScanOf(upper, "d"), {key}, {MixedColumn("d", 0)});
    ProfileNode profile(true);
    const auto result = RunPlan(PlanOf(outer, 12), ContextOf(nullptr), &profile);
    EXPECT_TRUE(HasChoiceIn(profile, "key_scan", "error_barrier"));
    EXPECT_TRUE(result.status().IsExecutionError()) << result.status();
    if (single) {
      EXPECT_TRUE(result.status().message().contains("More than one row returned by a subquery"));
    }
    EXPECT_EQ(probe->filtered_scans(), 0);
  }
}

TEST_F(HashJoinPlanTest, AdditionalPruningKeepsAnEarlierJoinResidualError) {
  constexpr int64_t kRowsPerPart = 80;
  const auto probe =
      MixedTable("p", 2, kRowsPerPart, [](int64_t i) { return 2 * (i / kRowsPerPart); });
  const auto first = MixedTable("b", 1, 2, [](int64_t i) { return 2 * i; });
  const auto upper = MixedTable("c", 1, 1, [](int64_t) { return 0; });
  // The first join finds matches in both parts. Its residual overflows only in part 1, which
  // the upper join's filter would otherwise prune.
  const auto residual = Condition(
      plan::CompareOp::kGe, 0,
      Times(ColumnAt(0, LogicalType::kBigInt), ConstantOf(std::numeric_limits<int64_t>::max())));
  const auto inner = JoinOf(plan::JoinKind::kInner, ScanOf(probe, "p"), ScanOf(first, "b"),
                            {MixedColumn("p", 0)}, {MixedColumn("b", 0)}, {residual});
  const auto outer = JoinOf(plan::JoinKind::kInner, inner, ScanOf(upper, "c"),
                            {MixedColumn("p", 2)}, {MixedColumn("c", 0)});
  const auto result = RunPlan(PlanOf(outer, 9), ContextOf(nullptr));
  EXPECT_TRUE(result.status().IsExecutionError()) << result.status();
  EXPECT_EQ(probe->scanned_parts(), (std::vector<int64_t>{0, 1}));
}

TEST_F(HashJoinPlanTest, HigherRowFilterKeepsAnEarlierJoinResidualError) {
  const auto probe = MixedTable("p", 3, 80, [](int64_t i) { return i == 1 ? 2 : 0; });
  const auto first = MixedTable("b", 1, 3, [](int64_t i) { return i; });
  const auto upper = MixedTable("c", 1, 2, [](int64_t i) { return i * 80; });
  const auto residual = Condition(
      plan::CompareOp::kGe, 0,
      Times(ColumnAt(0, LogicalType::kBigInt), ConstantOf(std::numeric_limits<int64_t>::max())));
  const auto inner = JoinOf(plan::JoinKind::kInner, ScanOf(probe, "p"), ScanOf(first, "b"),
                            {MixedColumn("p", 0)}, {MixedColumn("b", 0)}, {residual});
  const auto outer =
      JoinOf(inner, ScanOf(upper, "c"), {MixedColumn("p", 2)}, {MixedColumn("c", 0)});
  const auto result = RunPlan(PlanOf(outer, 9), ContextOf(nullptr));
  EXPECT_TRUE(result.status().IsExecutionError()) << result.status();
  EXPECT_EQ(probe->filtered_scans(), 0);
}

TEST_F(HashJoinPlanTest, AdditionalPruningKeepsScalarCardinalityErrors) {
  const auto probe = MixedTable("p", 2, 1, [](int64_t i) { return i; });
  const auto first = MixedTable("b", 1, 3, [](int64_t i) { return std::min<int64_t>(i, 1); });
  const auto upper = MixedTable("c", 1, 1, [](int64_t) { return 0; });
  // The scalar join finds two matches in part 1 even without a residual. The upper join's
  // dense direct build cannot filter rows but would rule out that part by its row-id range.
  const auto single = JoinOf(plan::JoinKind::kSingle, ScanOf(probe, "p"), ScanOf(first, "b"),
                             {MixedColumn("p", 0)}, {MixedColumn("b", 0)});
  const auto outer = JoinOf(plan::JoinKind::kInner, single, ScanOf(upper, "c"),
                            {MixedColumn("p", 2)}, {MixedColumn("c", 0)});
  const auto result = RunPlan(PlanOf(outer, 9), ContextOf(nullptr));
  ASSERT_TRUE(result.status().IsExecutionError()) << result.status();
  EXPECT_TRUE(result.status().message().contains("More than one row returned by a subquery"));
  EXPECT_EQ(probe->scanned_parts(), (std::vector<int64_t>{0, 1}));
}

TEST_F(HashJoinPlanTest, ProbeFilterOverrideCannotChangeScalarCardinalityChecks) {
  // SINGLE offers no filter, so the upper hashed build still owns the original row filter.
  // Both parts contain key 0. Only the last row in part 1 has key 1, which that filter drops.
  // Disabling it would expose the scalar duplicate on that row before the INNER join.
  for (const bool duplicate_survives : {false, true}) {
    SCOPED_TRACE(duplicate_survives);
    const auto probe = MixedTable("p", 2, 80, [](int64_t i) { return i == 159 ? 1 : 0; });
    const auto scalar = MixedTable(
        "b", 1, 2, [duplicate_survives](int64_t) { return duplicate_survives ? 158 : 159; });
    const auto upper = MixedTable("c", 1, 2, [](int64_t i) { return i * 1'000'000'000; });
    const auto single = JoinOf(plan::JoinKind::kSingle, ScanOf(probe, "p"), ScanOf(scalar, "b"),
                               {MixedColumn("p", 2)}, {MixedColumn("b", 0)});
    const auto outer =
        JoinOf(single, ScanOf(upper, "c"), {MixedColumn("p", 0)}, {MixedColumn("c", 0)});
    const auto baseline = RunPlan(PlanOf(outer, 9), ContextOf(nullptr));
    if (duplicate_survives) {
      ASSERT_TRUE(baseline.status().IsExecutionError()) << baseline.status();
      EXPECT_TRUE(baseline.status().message().contains("More than one row returned by a subquery"));
    } else {
      ASSERT_TRUE(baseline.ok()) << baseline.status();
      EXPECT_EQ((*baseline)->num_rows(), 159);
    }

    auto bound = std::get<plan::JoinNode>(*outer);
    const auto read = std::make_shared<std::atomic<bool>>(false);
    bound.probe_row_filter = std::make_shared<const plan::ProbeRowFilterBinding>(
        plan::ProbeRowFilterBinding{.disabled = true, .local = true, .read = read});
    ProfileNode profile(true);
    const auto actual = RunPlan(PlanOf(Node(std::move(bound)), 9), ContextOf(nullptr), &profile);
    EXPECT_TRUE(HasChoiceIn(profile, "key_scan", "rows"));
    EXPECT_EQ(KeyFiltersIn(profile), 1);
    EXPECT_FALSE(read->load());
    ASSERT_TRUE(actual.status().Equals(baseline.status())) << actual.status();
    if (baseline.ok()) {
      EXPECT_TRUE((*actual)->Equals(**baseline));
    }
  }
}

TEST_F(HashJoinPlanTest, AdditionalPruningRequiresSkippableProbeFilters) {
  const auto schema =
      arrow::schema({arrow::field("pk", arrow::int64()), arrow::field("pid", arrow::int32())});
  const auto first = MixedTable("b", 1, 2, [](int64_t i) { return i; });
  const auto upper = MixedTable("c", 1, 1, [](int64_t) { return 0; });
  for (bool mixed_types : {false, true}) {
    SCOPED_TRACE(mixed_types);
    const auto probe = std::make_shared<MemoryTable>(
        schema,
        arrow::RecordBatchVector{BatchOf(schema, {Int64s({0}), Int32s({0})}),
                                 BatchOf(schema, {Int64s({1}), Int32s({1})})},
        /*split=*/true);
    const auto key = MixedColumn("p", 0);
    const auto id = Column(1, "pid", LogicalType::kInteger);
    const plan::Predicate predicate{.kind = plan::Predicate::Kind::kCompareColumns,
                                    .column = mixed_types ? key : id,
                                    .other = id,
                                    .op = plan::CompareOp::kEq};
    const auto filtered =
        Node(plan::FilterNode{.input = ScanOf(probe, "p"), .predicates = {predicate}});
    // The first build admits both parts and owns the original pruning slot. The higher build
    // misses part 1, which can be skipped only if the probe filter is safe to bypass.
    const auto inner =
        JoinOf(plan::JoinKind::kInner, filtered, ScanOf(first, "b"), {key}, {MixedColumn("b", 0)});
    const auto outer =
        JoinOf(plan::JoinKind::kInner, inner, ScanOf(upper, "c"), {key}, {MixedColumn("c", 0)});
    auto got = RunPlan(PlanOf(outer, 8), ContextOf(nullptr));
    ASSERT_TRUE(got.ok()) << got.status();
    EXPECT_EQ((*got)->num_rows(), 1);
    const auto parts = mixed_types ? std::vector<int64_t>{0, 1} : std::vector<int64_t>{0};
    EXPECT_EQ(probe->scanned_parts(), parts);
  }
}

// A key of the join above that names a column of the join BELOW's build side is not this scan's at
// all, and the walk's two bounds are what refuse it: the position lands past the scan's fields, or
// under zero where a prefix came off. Both arms here, because a position that got through would
// filter one column with a filter built from another and drop rows that match -- and the bounds are
// the whole argument that it cannot, so neither may go untested.
TEST_F(HashJoinPlanTest, AKeyNamingABuildColumnOfTheJoinBelowIsNoCandidate) {
  const auto pool = MakeThreadPool();
  const auto ps = MixedColumn("p", 1);
  const auto bs = MixedColumn("b", 1);
  const auto ck = MixedColumn("c", 0);
  const auto probe_keys = [](int64_t i) -> std::optional<int64_t> {
    return i % 37 == 11 ? std::optional<int64_t>{} : std::optional<int64_t>(i % 60);
  };
  const auto sparse = [](int64_t i) -> std::optional<int64_t> {
    constexpr std::array<int64_t, 5> kKeys = {0, 10, 20, 30, 50};
    return kKeys[static_cast<std::size_t>(i % 5)];
  };
  for (arrow::internal::Executor* executor : Executors(pool.get())) {
    SCOPED_TRACE(executor == nullptr ? "one thread" : "pool");
    for (const BuildSide below : {BuildSide::kRight, BuildSide::kLeft}) {
      SCOPED_TRACE(below == BuildSide::kLeft ? "the join below builds left" : "builds right");
      // The outer join's key is `b_k`, the inner join's BUILD table's own key column. Where the
      // join below builds on its right the position is 3 -- past this scan's three fields -- and
      // where it builds on its left it is 0, which the prefix takes under zero.
      const auto bk = MixedColumn("b", 0, below == BuildSide::kLeft ? 0 : 3);
      const auto strings = MixedTable("b", 1, 5, probe_keys);
      const auto keyed = MixedTable("c", 1, 5, sparse);
      const auto one = MixedTable("p", 6, 80, probe_keys);
      ProfileNode got_profile;
      auto got = RunPlan(
          PlanOf(JoinOf(plan::JoinKind::kInner,
                        JoinOf(ScanOf(one, "p", 1), ScanOf(strings, "b", 11), {ps}, {bs}, below),
                        ScanOf(keyed, "c", 21), {bk}, {ck}),
                 9),
          ContextOf(executor), &got_profile);
      ASSERT_TRUE(got.ok()) << got.status().ToString();
      EXPECT_EQ(KeyFiltersIn(got_profile), 0) << "the key is no column of this scan";
      EXPECT_EQ(one->filtered_scans(), 0);
      // And the answer is the one an unfiltered run gives, which is what a wrong position would
      // break rather than merely a count.
      const auto two = MixedTable("p", 6, 80, probe_keys);
      two->set_claimed_rows(16);
      auto control = RunPlan(
          PlanOf(JoinOf(plan::JoinKind::kInner,
                        JoinOf(ScanOf(two, "p", 1), ScanOf(strings, "b", 11), {ps}, {bs}, below),
                        ScanOf(keyed, "c", 21), {bk}, {ck}),
                 9),
          ContextOf(executor));
      ASSERT_TRUE(control.ok()) << control.status().ToString();
      EXPECT_EQ(RowsOf(**got), RowsOf(**control));
      EXPECT_FALSE(RowsOf(**got).empty());
    }
  }
}

// The same pipeline, with a direct build that covers its whole key range instead of an eighth of
// it: refused. What the filter costs is paid on every probe row and what it saves scales with the
// keys it rejects, so a build holding every key of its own span is the shape that pays the cost for
// nothing -- the 6% ADR 0029's D1 records. The answer is the same either way, which is what says
// the refusal costs correctness nothing.
TEST_F(HashJoinPlanTest, ADirectBuildCoveringItsKeyRangeTakesNoFilterFromAboveEither) {
  const auto pool = MakeThreadPool();
  const auto ps = MixedColumn("p", 1);
  const auto bs = MixedColumn("b", 1);
  const auto pk = MixedColumn("p", 0);
  const auto ck = MixedColumn("c", 0);
  const auto probe_keys = [](int64_t i) -> std::optional<int64_t> {
    return i % 37 == 11 ? std::optional<int64_t>{} : std::optional<int64_t>(i % 60);
  };
  // Five keys 0 to 4: a span of 5 slots holding 5 keys, so the filter would reject none of its own
  // range. Direct, as the sparse fixture above is, so the layout is not what separates them.
  const auto dense = [](int64_t i) -> std::optional<int64_t> { return i % 5; };
  for (arrow::internal::Executor* executor : Executors(pool.get())) {
    SCOPED_TRACE(executor == nullptr ? "one thread" : "pool");
    const auto strings = MixedTable("b", 1, 5, probe_keys);
    const auto keyed = MixedTable("c", 1, 5, dense);
    const auto one = MixedTable("p", 6, 80, probe_keys);
    ProfileNode got_profile;
    auto got = RunPlan(PlanOf(JoinOf(plan::JoinKind::kInner,
                                     JoinOf(plan::JoinKind::kInner, ScanOf(one, "p"),
                                            ScanOf(strings, "b"), {ps}, {bs}),
                                     ScanOf(keyed, "c"), {pk}, {ck}),
                              9),
                       ContextOf(executor), &got_profile);
    ASSERT_TRUE(got.ok()) << got.status().ToString();
    EXPECT_GE(DirectBuildsIn(got_profile), 1) << "the fixture must produce the direct build";
    EXPECT_EQ(KeyFiltersIn(got_profile), 0) << "a build covering its own span is not read";
    EXPECT_EQ(one->filtered_scans(), 0);
    // The answer, against the same plan over a table that reports no statistics and so prunes
    // nothing either: the refusal must not have changed what the joins answer.
    const auto two = MixedTable("p", 6, 80, probe_keys);
    two->set_stats(false);
    auto control = RunPlan(PlanOf(JoinOf(plan::JoinKind::kInner,
                                         JoinOf(plan::JoinKind::kInner, ScanOf(two, "p"),
                                                ScanOf(strings, "b"), {ps}, {bs}),
                                         ScanOf(keyed, "c"), {pk}, {ck}),
                                  9),
                           ContextOf(executor));
    ASSERT_TRUE(control.ok()) << control.status().ToString();
    EXPECT_EQ(RowsOf(**got), RowsOf(**control));
    EXPECT_FALSE(RowsOf(**got).empty());
  }
}

// D1 is refused for a direct-layout build, and D2 is NOT. The two live on one object -- a build
// publishes one `KeyFilter` carrying both the per-row bits and the key interval the part test reads
// -- so the obvious way to decline the per-row half, not publishing at all, would silently take
// part pruning with it. Declining inside `CanFilterRows` is what keeps them apart, and this is the
// case that says so: no per-row filter, every part without a build key still skipped, same answer.
TEST_F(HashJoinPlanTest, ADirectBuildTakesNoRowFilterAndStillPrunesParts) {
  const auto pool = MakeThreadPool();
  const auto pk = MixedColumn("p", 0);
  const auto bk = MixedColumn("b", 0);
  // The probe tiles its key domain 80 to a part, as in the part test above.
  const auto probe_keys = [](int64_t i) -> std::optional<int64_t> { return i; };
  // Five keys inside a span of 35, so `span < kDirectSlotsPerRow * rows` holds and the build is
  // DIRECT -- the layout whose probe is two offset loads and so cannot pay for a filter. They all
  // fall in part 0, so parts 1 to 5 hold nothing the join can match.
  const auto build_keys = [](int64_t i) -> std::optional<int64_t> {
    constexpr std::array<int64_t, 5> kKeys = {0, 10, 20, 30, 35};
    return kKeys[static_cast<std::size_t>(i % 5)];
  };
  for (arrow::internal::Executor* executor : Executors(pool.get())) {
    SCOPED_TRACE(executor == nullptr ? "one thread" : "pool");
    const auto build = MixedTable("b", 1, 5, build_keys);
    const auto one = MixedTable("p", 6, 80, probe_keys);
    ProfileNode profile;
    auto got = RunPlan(
        PlanOf(JoinOf(plan::JoinKind::kInner, ScanOf(one, "p"), ScanOf(build, "b"), {pk}, {bk}), 6),
        ContextOf(executor), &profile);
    ASSERT_TRUE(got.ok()) << got.status().ToString();
    // The halves, in opposite directions.
    EXPECT_EQ(DirectBuildsIn(profile), 1) << "the fixture must actually produce a direct build";
    EXPECT_EQ(KeyFiltersIn(profile), 0) << "a direct build must publish no per-row filter";
    EXPECT_EQ(one->filtered_scans(), 0) << "and so no part is scanned through a filter";
    EXPECT_EQ(one->scanned_parts(), (std::vector<int64_t>{0})) << "but the parts are still pruned";
    // The answer, against a table that reports no statistics and so prunes nothing.
    const auto two = MixedTable("p", 6, 80, probe_keys);
    two->set_stats(false);
    auto control = RunPlan(
        PlanOf(JoinOf(plan::JoinKind::kInner, ScanOf(two, "p"), ScanOf(build, "b"), {pk}, {bk}), 6),
        ContextOf(executor));
    ASSERT_TRUE(control.ok()) << control.status().ToString();
    EXPECT_EQ(two->scanned_parts(), (std::vector<int64_t>{0, 1, 2, 3, 4, 5}));
    EXPECT_EQ(RowsOf(**got), RowsOf(**control));
    EXPECT_FALSE(RowsOf(**got).empty());
  }
}

TEST_F(HashJoinTest, SparseBitmapRequiresAnEligiblePrimaryBloom) {
  // A SEMI build can publish a Bloom even when it exceeds this probe's row-filter limit.
  constexpr int64_t kRows = KeyFilter::kMaxPublishedKeys + 1;
  const auto primary = ScanBuild(
      plan::JoinKind::kSemi, KeyTable("s", 1, kRows + 1, [](int64_t i) { return i * 128; }), {0});
  const auto later = ScanBuild(KeyTable("b", 1, kRows, [](int64_t i) { return i * 12; }), {0});
  later->EnableComponentFilter({1, -1}, kRows);
  const std::array builds{later, primary};
  for (const int64_t limit : {kRows, kRows + 1}) {
    SCOPED_TRACE(limit);
    later->SetMaxBloomRows(limit);
    std::atomic<bool> used = false;
    auto ctx = ContextOf(nullptr, 4096);
    ctx.composite_filter_used = &used;
    ASSERT_TRUE(PrepareBuilds(builds, ctx).ok());
    ASSERT_EQ(primary->table()->layout(), JoinTable::Layout::kHashed);
    ASSERT_NE(primary->key_filter(), nullptr);
    EXPECT_FALSE(primary->key_filter()->range_only());
    const bool eligible = primary->table()->num_rows() <= limit;
    if (const auto& candidate = later->component_filter(); candidate.has_value()) {
      EXPECT_EQ(candidate->bitmap != nullptr, eligible);
    } else {
      FAIL() << "Missing scan filter candidate";
    }
    EXPECT_EQ(used.load(), eligible);
    ReleaseBuilds(builds);
  }
}

TEST_F(HashJoinTest, HashedBitmapRetryMustKeepTheOtherBuildsRangeOnlyFilter) {
  // Set the planner's row limit directly to keep both builds small. The primary build can
  // replace a 256 KiB Bloom with a roughly 512 KiB bitmap. The later build just exceeds the limit
  // and saves another 256 KiB by publishing its range alone.
  constexpr int64_t kRows = KeyFilter::kMaxPublishedKeys + 1;
  const auto primary = ScanBuild(KeyTable("s", 1, kRows, [](int64_t i) { return 64 * i; }), {0});
  const auto later = ScanBuild(KeyTable("d", 1, kRows + 1, [](int64_t) { return 0; }), {0});
  primary->SetMaxBloomRows(kRows);
  primary->EnableHashedBitmap();
  later->SetMaxBloomRows(kRows);

  // Each probe row matches the whole later build. Materializing those matches puts the peak
  // after both filters have been built, with plenty of room at the bitmap's admission check.
  constexpr int64_t kProbeRows = 6;
  const auto probe = KeyTable("p", 1, kProbeRows, [](int64_t) { return 0; });
  const auto first = ProbePipeline(probe, primary, {0});
  const PartPipeline chain = [&](int64_t part) -> arrow::Result<std::unique_ptr<Operator>> {
    ARROW_ASSIGN_OR_RAISE(auto input, first(part));
    ARROW_ASSIGN_OR_RAISE(
        auto joined, HashJoinOperator::Make(std::move(input), later, {0}, BuildSide::kRight, {},
                                            /*prepares=*/false));
    return joined;
  };
  // Without a limit the range needs no retry flag. Measure the peak with the primary Bloom
  // and leave less headroom than either the larger bitmap or the later Bloom would cost.
  MemoryBudget baseline(std::nullopt);
  {
    const auto result = RunUnion(chain, 1, {later, primary}, ContextOf(nullptr, 4096, &baseline));
    ASSERT_TRUE(result.ok()) << result.status();
  }
  const int64_t limit = baseline.max_memory() + (int64_t{128} * 1024);
  enum class Attempt : std::uint8_t { kInitial, kWithoutBitmap, kConservative };
  for (const auto attempt : {Attempt::kInitial, Attempt::kWithoutBitmap, Attempt::kConservative}) {
    SCOPED_TRACE(static_cast<int>(attempt));
    MemoryBudget budget(limit);
    auto ctx = ContextOf(nullptr, 4096, &budget);
    std::atomic<bool> bitmap = false;
    std::atomic<bool> range = false;
    std::atomic<bool> composite = false;
    if (attempt != Attempt::kConservative) {
      ctx.range_only_filter_used = &range;
      ctx.composite_filter_used = &composite;
    }
    if (attempt == Attempt::kInitial) {
      ctx.hashed_bitmap_used = &bitmap;
    }
    {
      auto result = RunUnion(chain, 1, {later, primary}, ctx);
      EXPECT_EQ(bitmap.load(), attempt == Attempt::kInitial);
      EXPECT_EQ(range.load(), attempt != Attempt::kConservative);
      EXPECT_FALSE(composite.load());
      if (attempt == Attempt::kWithoutBitmap) {
        ASSERT_TRUE(result.ok()) << result.status();
        EXPECT_EQ((*result)->num_rows(), kProbeRows * (kRows + 1));
      } else {
        EXPECT_TRUE(result.status().IsOutOfMemory()) << result.status();
      }
    }
    EXPECT_EQ(budget.bytes_allocated(), 0);
  }
}

TEST_F(HashJoinPlanTest, HashedBitmapReplacesBloomOnlyForAnEligibleProbe) {
  constexpr int64_t kRows = KeyFilter::kMaxPublishedKeys + 1;
  constexpr int64_t kMinProbe = int64_t{16} * 1024 * 1024;
  const auto build = KeyTable("b", 1, kRows, [](int64_t i) { return 40 * i; });
  const auto schema =
      arrow::schema({arrow::field("pk", arrow::int64()), arrow::field("pid", arrow::int32())});
  enum class Case : std::uint8_t { kEligible, kRetry, kSmall, kBarrier };
  for (const auto which : {Case::kEligible, Case::kRetry, Case::kSmall, Case::kBarrier}) {
    SCOPED_TRACE(static_cast<int>(which));
    const auto probe = std::make_shared<MemoryTable>(
        schema,
        arrow::RecordBatchVector{
            BatchOf(schema, {Int64s({-2, -1}), Int32s({-2, -1})}),
            BatchOf(schema, {Int64s({0, 1, std::nullopt, 40}), Int32s({0, 1, 2, 40})})},
        /*split=*/true);
    probe->set_claimed_rows(which == Case::kSmall ? kMinProbe - 1 : kMinProbe);
    const auto key = MixedColumn("p", 0);
    auto input = ScanOf(probe, "p");
    if (which == Case::kBarrier) {
      // The mixed-type predicate cannot be skipped on a Bloom false positive.
      input =
          Node(plan::FilterNode{.input = input,
                                .predicates = {{.kind = plan::Predicate::Kind::kCompareColumns,
                                                .column = key,
                                                .other = Column(1, "pid", LogicalType::kInteger),
                                                .op = plan::CompareOp::kEq}}});
    }
    const auto join = JoinOf(input, ScanOf(build, "b"), {key}, {MixedColumn("b", 0)});
    std::atomic<bool> used = false;
    auto ctx = ContextOf(nullptr, 4096);
    ctx.hashed_bitmap_used = which == Case::kRetry ? nullptr : &used;
    ProfileNode profile(true);
    const auto result = RunPlan(PlanOf(join, 4), ctx, &profile);
    ASSERT_TRUE(result.ok()) << result.status();
    ASSERT_EQ(profile.children().size(), 2U);
    const bool bitmap = which == Case::kEligible;
    const auto& upper = *profile.children()[1];
    EXPECT_EQ(used.load(), bitmap);
    EXPECT_EQ(MetricOf(upper, "hashed_bitmap").has_value(), bitmap);
    testing::ExpectRuntimeChoice(upper, "key_filter_build", bitmap ? "hashed_bitmap" : "bloom",
                                 plan::TraceOutcome::kApplied, {{"rows", kRows}});
    EXPECT_EQ(probe->scanned_parts(), (std::vector<int64_t>{1}));
    EXPECT_EQ(probe->filtered_scans(), 1);
    EXPECT_EQ(RowsOf(**result), (Rows{{"0", "0", "0", "0"}, {"40", "40", "40", "1"}}));
    if (bitmap) {
      const ProfileNode* scan = &profile;
      while (scan->name() != "Scan") {
        ASSERT_FALSE(scan->children().empty());
        scan = scan->children().front();
      }
      EXPECT_EQ(MetricOf(*scan, "key_dropped"), 2);
    }
  }
}

TEST_F(HashJoinPlanTest, SparseDirectBitmapCombinesWithAnEarlierBloomFilter) {
  // The outlier keeps the first build hashed and its span too wide for a bitmap.
  // The later build is direct, but too large to publish its individual keys.
  const auto lower = KeyTable("l", 1, 5, [](int64_t i) { return i == 4 ? 8'388'608 : i * 2; });
  // The same matches with a bounded outlier. Retaining the key list for part pruning
  // must not prevent this hashed bitmap from pairing with the later direct bitmap.
  const auto small = KeyTable("l", 1, 5, [](int64_t i) { return i == 4 ? 4095 : i * 2; });
  const auto direct = KeyTable("l", 1, 4, [](int64_t i) { return i * 2; });
  constexpr int64_t kRows = KeyFilter::kMaxPublishedKeys + 1;
  constexpr int64_t kHigh = (kRows - 2) * 12;
  constexpr std::array<std::optional<int64_t>, 8> kKeys{-12, 0, std::nullopt, 1, kHigh, 0, 1, 1};
  const auto build = KeyTable("b", 1, kRows, [](int64_t i) { return (i - 1) * 12; });
  const auto hashed = KeyTable("l", 1, kRows, [](int64_t i) { return i < 4 ? i * 2 : i * 40; });
  const auto id = Column(1, "pid", LogicalType::kBigInt);
  const auto high = std::to_string(kHigh);
  const Rows expected{{"-12", "0", "0", "0", "-12", "0"},
                      {high, "4", "4", "2", high, std::to_string(kRows - 1)}};
  enum class Case : std::uint8_t {
    kBoth,
    kTwoBitmaps,
    kSmallList,
    kPushed,
    kSmallProbe,
    kRetry,
    kDisabled,
    kResidual,
    kSameKey,
    kDirect
  };
  using enum Case;
  for (const Case which : {kBoth, kTwoBitmaps, kSmallList, kPushed, kSmallProbe, kRetry, kDisabled,
                           kResidual, kSameKey, kDirect}) {
    SCOPED_TRACE(static_cast<int>(which));
    // Both parts overlap both builds. The bitmap rejects NULL and holes in the span,
    // the Bloom filter can reject ids 1 and 5, and both endpoints must survive.
    const auto probe =
        KeyTable("p", 2, 4, [&kKeys](int64_t i) { return kKeys[static_cast<std::size_t>(i)]; });
    constexpr int64_t kMinProbeRows = int64_t{16} * 1024 * 1024;
    probe->set_claimed_rows(which == kSmallProbe ? kMinProbeRows - 1 : kMinProbeRows);
    auto input = ScanOf(probe, "p");
    if (which == kPushed) {
      // Reading the Bloom key for a predicate must not make it hash ids 3 and 7 before
      // the bitmap has a chance to reject them.
      input = Node(plan::FilterNode{
          .input = input,
          .predicates = {testing::Compare(id, plan::CompareOp::kGe, testing::BigInt(0))}});
    }
    const auto& wide = which == kDirect ? direct : lower;
    const auto& primary = which == kSmallList ? small : wide;
    auto inner = std::get<plan::JoinNode>(*JoinOf(
        input, ScanOf(which == kTwoBitmaps ? hashed : primary, "l"), {id}, {MixedColumn("l", 0)}));
    if (which == kDisabled) {
      inner.probe_row_filter = std::make_shared<const plan::ProbeRowFilterBinding>(
          plan::ProbeRowFilterBinding{.disabled = true, .local = true});
    } else if (which == kResidual) {
      // Only id 6 overflows. Applying the later bitmap before this join would hide it.
      const auto large = ConstantOf(std::numeric_limits<int64_t>::max() / 5);
      inner.residual.push_back(
          Condition(plan::CompareOp::kGe, 0, Times(ColumnAt(1, LogicalType::kBigInt), large)));
    }
    const auto outer =
        JoinOf(Node(std::move(inner)), ScanOf(build, "b"),
               {which == kSameKey ? id : MixedColumn("p", 0)}, {MixedColumn("b", 0)});
    std::atomic<bool> used = false;
    std::atomic<bool> hashed_used = false;
    auto ctx = ContextOf(nullptr, 4096);
    ctx.composite_filter_used = which == kRetry ? nullptr : &used;
    ctx.hashed_bitmap_used = which == kRetry ? nullptr : &hashed_used;
    ProfileNode profile(true);
    const auto result = RunPlan(PlanOf(outer, 6), ctx, &profile);
    if (which == kResidual) {
      EXPECT_TRUE(result.status().IsExecutionError()) << result.status();
      EXPECT_FALSE(used.load());
      continue;
    }
    ASSERT_TRUE(result.ok()) << result.status();
    const Rows same_key{{"-12", "0", "0", "0", "0", "1"}};
    EXPECT_EQ(RowsOf(**result), which == kSameKey ? same_key : expected);
    EXPECT_EQ(DirectBuildsIn(profile), which == kDirect ? 2 : 1);
    const ProfileNode* scan = &profile;
    while (scan->name() != "Scan") {
      ASSERT_FALSE(scan->children().empty());
      scan = scan->children().front();
    }
    EXPECT_EQ(MetricOf(*scan, "key_filter").value_or(0), which == kDisabled ? 0 : 1);
    // The override only clears the ordinary filter. Additional exact filters are independent.
    const bool hashed_bitmap = which == kTwoBitmaps || which == kSmallList;
    const bool bitmap = which == kBoth || hashed_bitmap || which == kPushed || which == kDisabled;
    EXPECT_EQ(hashed_used.load(), hashed_bitmap);
    EXPECT_EQ(HasChoiceIn(profile, "key_filter_build", "hashed_bitmap"), hashed_bitmap);
    if (which == kSmallList) {
      // Only the bits are reported, even though the key list is charged as well.
      EXPECT_EQ(SumMetric(profile, "hashed_bitmap"), 512);
    }
    EXPECT_EQ(MetricOf(*scan, "key_exact_filter").value_or(0), bitmap ? 1 : 0);
    const auto exact = MetricOf(*scan, "key_exact_dropped").value_or(0);
    const auto bloom = MetricOf(*scan, "key_dropped").value_or(0);
    EXPECT_EQ(exact, bitmap ? 4 : 0);
    EXPECT_EQ(bloom + exact + scan->rows(), 8);
    EXPECT_EQ(used.load(), bitmap);
    if (which == kBoth) {
      EXPECT_GT(bloom, 0);
    }
  }
}

TEST_F(HashJoinPlanTest, LargeBuildKeepsPartPruningAcrossTheRowFilterShareThreshold) {
  // The upper build spans two parts, with a duplicate negative minimum. Its sparse
  // direct index can filter rows through the lower join when the scan is large enough.
  constexpr int64_t kRows = KeyFilter::kMaxPublishedKeys + 2;
  constexpr int64_t kHigh = (kRows - 1) * 12;
  const auto build = KeyTable("b", 2, kRows / 2, [](int64_t i) { return i < 2 ? -1 : i * 12; });
  const auto lower = KeyTable("l", 1, 8, [](int64_t i) { return i; });
  const auto id = Column(1, "pid", LogicalType::kBigInt);
  const auto high = std::to_string(kHigh);
  const Rows expected{{"-1", "2", "2", "2", "-1", "0"},
                      {"-1", "2", "2", "2", "-1", "1"},
                      {high, "5", "5", "5", high, std::to_string(kRows - 1)}};
  for (const bool filter_rows : {false, true}) {
    SCOPED_TRACE(filter_rows);
    const auto probe =
        KeyTable("p", 4, 2, [](int64_t i) { return i < 5 ? i - 3 : kHigh + (i - 5); });
    // At exactly one sixteenth the row filter is still eligible. One fewer
    // reported probe row rules it out, leaving only the range for part pruning.
    probe->set_claimed_rows((kRows * 16) - (filter_rows ? 0 : 1));
    const auto inner = JoinOf(ScanOf(probe, "p"), ScanOf(lower, "l"), {id}, {MixedColumn("l", 0)});
    const auto outer =
        JoinOf(inner, ScanOf(build, "b"), {MixedColumn("p", 0)}, {MixedColumn("b", 0)});
    ProfileNode profile(true);
    const auto result = RunPlan(PlanOf(outer, 6), ContextOf(nullptr, 4096), &profile);
    ASSERT_TRUE(result.ok()) << result.status();
    ASSERT_EQ(profile.children().size(), 3U);
    const auto& upper = *profile.children()[1];
    ASSERT_EQ(upper.name(), "HashBuild");
    EXPECT_EQ(MetricOf(upper, "direct"), 1);
    EXPECT_EQ(MetricOf(upper, "range_only_filter").value_or(0), filter_rows ? 0 : 1);
    EXPECT_TRUE(MetricOf(upper, "key_filter_build").has_value());
    EXPECT_TRUE(MetricOf(upper, "table_build").has_value());
    testing::ExpectRuntimeChoice(
        upper, "key_filter_build", filter_rows ? "bloom" : "range_only",
        plan::TraceOutcome::kApplied,
        {{"rows", kRows}, {"max_bloom_rows", filter_rows ? kRows : kRows - 1}});
    EXPECT_EQ(KeyFiltersIn(profile), filter_rows ? 1 : 0);
    EXPECT_EQ(probe->filtered_scans(), filter_rows ? 2 : 0);
    EXPECT_EQ(probe->scanned_parts(), (std::vector<int64_t>{1, 2}));
    EXPECT_EQ(RowsOf(**result), expected);
  }
}

TEST_F(HashJoinPlanTest, KeepsExactPartPruningAtTheNonNullPublicationLimit) {
  // The input exceeds the publication limit, but the join drops its NULL key.
  // Only an exact filter can skip the part holding the gap between 0 and 2.
  const auto build =
      KeyTable("b", 1, KeyFilter::kMaxPublishedKeys + 1, [](int64_t i) -> std::optional<int64_t> {
        return i == 0 ? std::nullopt : std::optional((i - 1) * 2);
      });
  const auto probe = KeyTable("p", 3, 1, [](int64_t i) { return i; });
  const auto join = JoinOf(ScanOf(probe, "p"), ScanOf(build, "b"), {MixedColumn("p", 0)},
                           {MixedColumn("b", 0)}, BuildSide::kLeft);
  ProfileNode profile;
  const auto result = RunPlan(PlanOf(join, 4), ContextOf(nullptr, 4096), &profile);
  ASSERT_TRUE(result.ok()) << result.status();
  ASSERT_EQ(profile.children().size(), 2U);
  EXPECT_EQ(MetricOf(*profile.children()[1], "range_only_filter").value_or(0), 0);
  EXPECT_EQ(probe->scanned_parts(), (std::vector<int64_t>{0, 2}));
  EXPECT_EQ(RowsOf(**result), (Rows{{"0", "1", "0", "0"}, {"2", "2", "2", "2"}}));
}

TEST_F(HashJoinPlanTest, CombinedDomainsRequireExactPartPruningBeforeTheProbeOpens) {
  // The two domains match a row in the first and last probe parts. Each has an exact key
  // filter by itself, but their union exceeds the limit and its min/max spans the middle part.
  constexpr int64_t kRows = (KeyFilter::kMaxPublishedKeys / 2) + 1;
  constexpr int64_t kGap = 100'000;
  const auto keys = [](int64_t i) { return i < kRows ? i : (2 * kGap) + i - kRows; };
  const auto run = [&](int64_t first, int64_t rows, CombinedJoinFilter join_filter,
                       const std::vector<int64_t>& expected_parts) {
    const auto probe = MixedTable("p", 3, 1, [](int64_t i) { return i * kGap; });
    const auto build = MixedTable("b", 1, rows, [&](int64_t i) { return keys(first + i); });
    const auto plan = PlanOf(JoinOf(plan::JoinKind::kInner, ScanOf(probe, "p"), ScanOf(build, "b"),
                                    {MixedColumn("p", 0)}, {MixedColumn("b", 0)}),
                             6);
    const auto result = RunPlan(plan, {.join_filter = join_filter});
    if (expected_parts.empty()) {
      EXPECT_TRUE(result.status().IsInvalid()) << result.status();
      EXPECT_TRUE(result.status().message().contains("preserve part pruning")) << result.status();
    } else {
      ASSERT_TRUE(result.ok()) << result.status();
      EXPECT_EQ((*result)->num_rows(), rows > KeyFilter::kMaxPublishedKeys ? 2 : 1);
    }
    EXPECT_EQ(probe->scanned_parts(), expected_parts);
  };
  run(0, 2 * kRows, CombinedJoinFilter::kWidenedBuild, {});
  run(0, kRows, CombinedJoinFilter::kOrdinary, {0});
  run(kRows, kRows, CombinedJoinFilter::kOrdinary, {2});
  run(kRows - 1, 2, CombinedJoinFilter::kWidenedBuild, {2});  // exact keys skip the gap
  // Widening the probe's predicates also visits the middle part in both independent joins.
  run(0, 2 * kRows, CombinedJoinFilter::kUnchangedBuild, {0, 1, 2});
}

TEST_F(HashJoinPlanTest, CombinedDomainsAcceptARangeWhenTheProbeKeyIsComputed) {
  const auto probe = MixedTable("p", 2, 1, [](int64_t i) { return i; });
  const auto build =
      MixedTable("b", 1, KeyFilter::kMaxPublishedKeys + 1, [](int64_t i) { return i; });
  // The pipeline cannot pass the build's filter through a Compute. The probe reads both parts
  // for each independent reader too, irrespective of the range the combined build publishes.
  const auto key = std::make_shared<plan::Expr>(plan::Expr{.node = plan::ColumnExpr{.index = 0}});
  const auto input = Node(plan::ComputeNode{.input = ScanOf(probe, "p"), .exprs = {key}});
  const auto plan = PlanOf(JoinOf(plan::JoinKind::kInner, input, ScanOf(build, "b"),
                                  {Column(3, "k", LogicalType::kBigInt)}, {MixedColumn("b", 0)}),
                           7);
  const auto result = RunPlan(plan, {.join_filter = CombinedJoinFilter::kWidenedBuild});
  ASSERT_TRUE(result.ok()) << result.status();
  EXPECT_EQ((*result)->num_rows(), 2);
  EXPECT_EQ(probe->scanned_parts(), (std::vector<int64_t>{0, 1}));
}

// ADR 0029's D2: a part of the probe's scan whose key column spans no key the build published is
// not read at all. The control is the same plan over a table that reports no statistics, so it
// scans every part -- and the answers must be identical either way, because a part wrongly skipped
// loses rows and nothing but a comparison would show it.
TEST_F(HashJoinPlanTest, APartHoldingNoBuildKeyIsNotScanned) {
  const auto pool = MakeThreadPool();
  const auto pk = MixedColumn("p", 0);
  const auto bk = MixedColumn("b", 0);
  const auto always = testing::Compare(MixedColumn("p", 2), plan::CompareOp::kGe,
                                       testing::BigInt(0));  // p_id >= 0: every row
  // The probe's 6 parts tile the key domain 80 keys at a time -- part 0 holds 0..79, part 1
  // 80..159, part 2 160..239 and so on -- which is the shape a sorted Parquet column has, and the
  // shape that makes a row-group test worth anything at all.
  const auto probe_keys = [](int64_t i) -> std::optional<int64_t> { return i; };
  // Five build keys, all of them inside parts 0 and 2. So parts 1, 3, 4 and 5 hold nothing the
  // join can match, and the interval [0, 200] alone would rule out none of them: the gap between
  // 40 and 180 is only visible in the key values, which is this item's whole argument.
  const auto build_keys = [](int64_t i) -> std::optional<int64_t> {
    constexpr std::array<int64_t, 5> kKeys = {0, 20, 40, 180, 200};
    return kKeys[static_cast<std::size_t>(i % 5)];
  };
  const std::vector<int64_t> every_part = {0, 1, 2, 3, 4, 5};
  const std::vector<int64_t> with_a_key = {0, 2};
  for (arrow::internal::Executor* executor : Executors(pool.get())) {
    SCOPED_TRACE(executor == nullptr ? "one thread" : "pool");
    const auto build = MixedTable("b", 1, 5, build_keys);
    for (const plan::JoinKind kind :
         {plan::JoinKind::kInner, plan::JoinKind::kSemi, plan::JoinKind::kAnti,
          plan::JoinKind::kNullAwareMark, plan::JoinKind::kMark}) {
      SCOPED_TRACE(static_cast<int>(kind));
      const bool mark = plan::Traits(kind).appends_mark;
      std::size_t columns = kind == plan::JoinKind::kInner ? 6U : 3U;
      if (mark) {
        columns = 4U;
      }
      // An anti join of this orientation emits the probe rows that found no match, so a part with
      // no build key in it is precisely a part of the answer: it must be read like any other. So is
      // every part of a mark join's probe, which marks each of its rows.
      const bool pruned = kind != plan::JoinKind::kAnti && !mark;
      const auto one = MixedTable("p", 6, 80, probe_keys);
      auto got =
          RunPlan(PlanOf(JoinOf(kind, ScanOf(one, "p"), ScanOf(build, "b"), {pk}, {bk}), columns),
                  ContextOf(executor));
      ASSERT_TRUE(got.ok()) << got.status().ToString();
      EXPECT_EQ(one->scanned_parts(), pruned ? with_a_key : every_part);
      // The same plan over a table that reports nothing: every part read, and the same answer.
      const auto two = MixedTable("p", 6, 80, probe_keys);
      two->set_stats(false);
      auto control =
          RunPlan(PlanOf(JoinOf(kind, ScanOf(two, "p"), ScanOf(build, "b"), {pk}, {bk}), columns),
                  ContextOf(executor));
      ASSERT_TRUE(control.ok()) << control.status().ToString();
      EXPECT_EQ(two->scanned_parts(), every_part) << "statistics it does not have must not prune";
      EXPECT_EQ(RowsOf(**got), RowsOf(**control));
      EXPECT_FALSE(RowsOf(**got).empty());
    }
    // A scan that already pushes a predicate of its own still skips the parts. It takes the per-row
    // filter too now, as the conjunction of the two, which is what the arms above measure; the part
    // test never needed a filter of any kind and so never depended on that.
    const auto pushed = MixedTable("p", 6, 80, probe_keys);
    auto with_predicate = RunPlan(
        PlanOf(JoinOf(plan::JoinKind::kInner,
                      Node(plan::FilterNode{.input = ScanOf(pushed, "p"), .predicates = {always}}),
                      ScanOf(build, "b"), {pk}, {bk}),
               6),
        ContextOf(executor));
    ASSERT_TRUE(with_predicate.ok()) << with_predicate.status().ToString();
    EXPECT_EQ(pushed->scanned_parts(), with_a_key);
    EXPECT_EQ(pushed->filtered_scans(), 2) << "its own predicate is pushed into the parts it reads";
  }
}

// ADR 0029's D3: what a dynamic join filter did is visible in the profile, both halves of it. The
// rows are counted inside the filter because the operators above the scan are handed the survivors
// alone, so without this a filter that rejects everything and one that is never applied read the
// same.
TEST_F(HashJoinPlanTest, TheProfileReportsWhatTheDynamicFilterPruned) {
  const auto pk = MixedColumn("p", 0);
  const auto bk = MixedColumn("b", 0);
  const auto probe_keys = [](int64_t i) -> std::optional<int64_t> { return i; };
  const auto build_keys = [](int64_t i) -> std::optional<int64_t> {
    constexpr std::array<int64_t, 5> kKeys = {0, 20, 40, 180, 200};
    return kKeys[static_cast<std::size_t>(i % 5)];
  };
  // The first node named `name`, depth first: the profile of a part pipeline nests a child a level.
  const auto find = [](const ProfileNode& root, std::string_view name) -> const ProfileNode* {
    const auto walk = [&name](const ProfileNode& node, const auto& self) -> const ProfileNode* {
      if (node.name() == name) {
        return &node;
      }
      for (const ProfileNode* child : node.children()) {
        if (const ProfileNode* found = self(*child, self); found != nullptr) {
          return found;
        }
      }
      return nullptr;
    };
    return walk(root, walk);
  };
  const auto probe = MixedTable("p", 6, 80, probe_keys);
  const auto build = MixedTable("b", 1, 5, build_keys);
  ProfileNode profile;
  auto got = RunPlan(
      PlanOf(JoinOf(plan::JoinKind::kInner, ScanOf(probe, "p"), ScanOf(build, "b"), {pk}, {bk}), 6),
      ContextOf(nullptr), &profile);
  ASSERT_TRUE(got.ok()) << got.status().ToString();
  const ProfileNode* scan = find(profile, "Scan");
  ASSERT_NE(scan, nullptr);
  EXPECT_EQ(MetricOf(*scan, "key_filter"), 1);
  // Four of the six parts hold no build key, and the filter is what rejects the rest of the rows:
  // parts 0 and 2 hold 160 rows between them and only 5 keys can match.
  EXPECT_EQ(MetricOf(*scan, "key_pruned"), 4);
  EXPECT_EQ(MetricOf(*scan, "key_dropped"), 155);
  EXPECT_EQ(RowsOf(**got).size(), 5U) << "and the rows it kept are the answer";
}

// A DATE key, which is a different arm of the published-values dispatch from a BIGINT one and the
// shape a date-partitioned table has. The values and the statistics must agree on the domain --
// both are days -- or parts holding matching rows would be skipped and rows lost in silence.
TEST_F(HashJoinPlanTest, APartIsSkippedOnADateKeyToo) {
  // Parts of ten rows each, the key a DATE: part 0 holds days 0..9, part 1 10..19, part 2 20..29.
  const auto days = [](const std::string& prefix, int64_t parts,
                       const std::function<int32_t(int32_t)>& day) {
    const auto schema = arrow::schema(
        {arrow::field(prefix + "d", arrow::date32()), arrow::field(prefix + "n", arrow::int64())});
    arrow::RecordBatchVector batches;
    for (int64_t part = 0; part < parts; ++part) {
      std::vector<std::optional<int32_t>> ds;
      std::vector<std::optional<int64_t>> ns;
      for (int32_t r = 0; r < 10; ++r) {
        const auto i = static_cast<int32_t>(part * 10) + r;
        ds.emplace_back(day(i));
        ns.emplace_back(i);
      }
      batches.push_back(BatchOf(schema, {Dates(ds), Int64s(ns)}));
    }
    return std::make_shared<MemoryTable>(schema, std::move(batches), /*split=*/true);
  };
  const plan::BoundColumn probe_key = Column(0, "pd", LogicalType::kDate);
  const plan::BoundColumn build_key = Column(0, "bd", LogicalType::kDate);
  // The build holds days 2 and 5 only, both in part 0, so parts 1 and 2 can be ruled out.
  const auto build = days("b", 1, [](int32_t i) { return i % 2 == 0 ? 2 : 5; });
  const auto probe = days("p", 3, [](int32_t i) { return i; });
  auto got = RunPlan(PlanOf(JoinOf(plan::JoinKind::kInner, ScanOf(probe, "p"), ScanOf(build, "b"),
                                   {probe_key}, {build_key}),
                            4),
                     ContextOf(nullptr));
  ASSERT_TRUE(got.ok()) << got.status().ToString();
  EXPECT_EQ(probe->scanned_parts(), (std::vector<int64_t>{0}));
  const auto control = days("p", 3, [](int32_t i) { return i; });
  control->set_stats(false);
  auto reference = RunPlan(PlanOf(JoinOf(plan::JoinKind::kInner, ScanOf(control, "p"),
                                         ScanOf(build, "b"), {probe_key}, {build_key}),
                                  4),
                           ContextOf(nullptr));
  ASSERT_TRUE(reference.ok()) << reference.status().ToString();
  EXPECT_EQ(control->scanned_parts(), (std::vector<int64_t>{0, 1, 2}));
  EXPECT_EQ(RowsOf(**got), RowsOf(**reference));
  EXPECT_FALSE(RowsOf(**got).empty());
}

// A part whose key column is entirely NULL holds nothing any join can match, so it is skipped too:
// the build publishes no NULL key, and a probe row with one matches nothing in any case.
TEST_F(HashJoinPlanTest, APartOfNullKeysIsNotScanned) {
  const auto pool = MakeThreadPool();
  const auto pk = MixedColumn("p", 0);
  const auto bk = MixedColumn("b", 0);
  // Parts 0 and 2 hold keys 0..79 and 160..239; part 1's keys are all NULL.
  const auto probe_keys = [](int64_t i) -> std::optional<int64_t> {
    return (i / 80) == 1 ? std::optional<int64_t>{} : std::optional<int64_t>(i);
  };
  const auto build_keys = [](int64_t i) -> std::optional<int64_t> { return i * 60; };
  for (arrow::internal::Executor* executor : Executors(pool.get())) {
    SCOPED_TRACE(executor == nullptr ? "one thread" : "pool");
    const auto build = MixedTable("b", 1, 4, build_keys);  // 0, 60, 120, 180
    const auto one = MixedTable("p", 3, 80, probe_keys);
    auto got = RunPlan(
        PlanOf(JoinOf(plan::JoinKind::kInner, ScanOf(one, "p"), ScanOf(build, "b"), {pk}, {bk}), 6),
        ContextOf(executor));
    ASSERT_TRUE(got.ok()) << got.status().ToString();
    EXPECT_EQ(one->scanned_parts(), (std::vector<int64_t>{0, 2}));
    const auto two = MixedTable("p", 3, 80, probe_keys);
    two->set_stats(false);
    auto control = RunPlan(
        PlanOf(JoinOf(plan::JoinKind::kInner, ScanOf(two, "p"), ScanOf(build, "b"), {pk}, {bk}), 6),
        ContextOf(executor));
    ASSERT_TRUE(control.ok()) << control.status().ToString();
    EXPECT_EQ(RowsOf(**got), RowsOf(**control));
    EXPECT_FALSE(RowsOf(**got).empty());
  }
}

TEST_F(HashJoinPlanTest, FilterPushdownReachesEachSideWithItsOwnParts) {
  const auto pool = MakeThreadPool();
  const auto pk = MixedColumn("p", 0);
  const auto bk = MixedColumn("b", 0);
  const auto at_least_2 = testing::Compare(pk, plan::CompareOp::kGe, testing::BigInt(2));
  const auto at_most_6 = testing::Compare(bk, plan::CompareOp::kLe, testing::BigInt(6));
  for (arrow::internal::Executor* executor : Executors(pool.get())) {
    SCOPED_TRACE(executor == nullptr ? "one thread" : "pool");
    const auto key = [](int64_t i) -> std::optional<int64_t> { return i % 10; };
    const auto p = MixedTable("p", 6, 7, ProbeKey);
    const auto b = MixedTable("b", 2, 6, key);
    const auto below = JoinOf(
        Node(plan::FilterNode{.input = ScanOf(p, "p"), .predicates = {at_least_2}}),
        Node(plan::FilterNode{.input = ScanOf(b, "b"), .predicates = {at_most_6}}), {pk}, {bk});
    ProfileNode profile;
    auto pushed = RunPlan(PlanOf(below, 6), ContextOf(executor), &profile);
    ASSERT_TRUE(pushed.ok()) << pushed.status().ToString();
    EXPECT_EQ(p->filtered_scans(), 6);
    EXPECT_EQ(b->filtered_scans(), 2);
    ASSERT_EQ(profile.children().size(), 2U);
    for (const ProfileNode* side : profile.children()) {
      const ProfileNode& filter = *side->children()[0];
      EXPECT_EQ(filter.name(), "Filter");
      const std::string detail = filter.children()[0]->detail();
      // Besides its pushed predicate, the probe's scan carries what ADR 0029's part test could do
      // with this join's keys, which is what `explain --physical` reports. The build's own pipeline
      // has no join above it and so has no candidate to name.
      const bool probe = detail.starts_with("Scan table=p ");
      EXPECT_TRUE(detail.ends_with(probe ? ", 1 pushed predicate, key filter candidate on pk"
                                         : ", 1 pushed predicate"))
          << detail;
    }
    const auto q = MixedTable("p", 6, 7, ProbeKey);
    const auto c = MixedTable("b", 2, 6, key);
    const auto above = Node(plan::FilterNode{
        .input = JoinOf(ScanOf(q, "p"), ScanOf(c, "b"), {pk}, {bk}),
        .predicates = {at_least_2, testing::Compare(MixedColumn("b", 0, 3), plan::CompareOp::kLe,
                                                    testing::BigInt(6))}});
    auto kept = RunPlan(PlanOf(above, 6), ContextOf(executor));
    ASSERT_TRUE(kept.ok()) << kept.status().ToString();
    // No static predicate reaches either scan -- the Filter above the join reads the join's
    // columns -- and the join's own key filter (ADR 0029's D1) is refused here too: this probe has
    // 42 rows against a 12-row build, far too few for a filter to pay for the hash of every probe
    // row. ASemiJoinKeyFilterDropsRowsAndKeepsTheAnswer covers the shape where it is taken.
    EXPECT_EQ(q->filtered_scans(), 0);
    EXPECT_EQ(c->filtered_scans(), 0);
    EXPECT_EQ(RowsOf(**kept), RowsOf(**pushed));
    EXPECT_FALSE(RowsOf(**kept).empty());
  }
}

// Parts are skipped by the statistics of the Filters right on each side's scan, each side in its
// own parts (`skipped` on the operator that consumes them: the probe's sink, the build). A Filter
// above a join never skips a part: its columns are the join's, and the build's columns come first
// on a build on the left, so its predicate on the build's id (column 2) must not be read as one on
// the probe scan's column 2 (the probe's id), which would skip the probe's part 0.
TEST_F(HashJoinPlanTest, PartPruningReadsOnlyTheScansOwnFilters) {
  const auto pk = MixedColumn("p", 0);
  const auto pid = MixedColumn("p", 2);
  const auto bk = MixedColumn("b", 0);
  const auto bid = MixedColumn("b", 2);
  const auto key = [](int64_t i) -> std::optional<int64_t> { return i % 10; };
  {
    // pid >= 28 on the probe's scan: its parts 0 to 3 (pid 0 to 27) are skipped.
    const auto p = MixedTable("p", 6, 7, ProbeKey);
    const auto b = MixedTable("b", 3, 5, key);
    ProfileNode profile(true);
    auto result = RunPlan(
        PlanOf(JoinOf(Node(plan::FilterNode{.input = ScanOf(p, "p"),
                                            .predicates = {testing::Compare(
                                                pid, plan::CompareOp::kGe, testing::BigInt(28))}}),
                      ScanOf(b, "b"), {pk}, {bk}),
               6),
        ContextOf(nullptr), &profile);
    ASSERT_TRUE(result.ok()) << result.status().ToString();
    EXPECT_TRUE(HasChoiceIn(profile, "part_predicate", "excluded_by_statistics"));
    EXPECT_TRUE(HasChoiceIn(profile, "part_predicate", "may_match"));
    EXPECT_EQ(MetricOf(profile, "skipped"), 4);
    EXPECT_EQ(MetricOf(*profile.children()[1], "skipped"), 0);
    EXPECT_EQ(p->scanned_parts(), (std::vector<int64_t>{4, 5}));
    Rows probe_rows;
    for (const std::vector<std::string>& row : RowsOf(*p)) {
      if (std::stoll(row[2]) >= 28) {
        probe_rows.push_back(row);
      }
    }
    EXPECT_EQ(RowsOf(**result), ReferenceJoin(probe_rows, RowsOf(*b), {0}, {0}));
  }
  {
    // bid >= 12 above a join that builds on the left: no part skipped on either side.
    const auto p = MixedTable("p", 6, 7, ProbeKey);
    const auto b = MixedTable("b", 3, 5, key);
    ProfileNode profile;
    auto result = RunPlan(
        PlanOf(
            Node(plan::FilterNode{
                .input = JoinOf(ScanOf(p, "p"), ScanOf(b, "b"), {pk}, {bk}, BuildSide::kLeft),
                .predicates = {testing::Compare(bid, plan::CompareOp::kGe, testing::BigInt(12))}}),
            6),
        ContextOf(nullptr), &profile);
    ASSERT_TRUE(result.ok()) << result.status().ToString();
    EXPECT_EQ(profile.name(), "PartUnion");  // the Filter runs in the probe pipeline
    EXPECT_EQ(MetricOf(profile, "skipped"), 0);
    EXPECT_EQ(p->scanned_parts(), (std::vector<int64_t>{0, 1, 2, 3, 4, 5}));
    const Rows expected =
        WhereAtLeast(ReferenceJoin(RowsOf(*p), RowsOf(*b), {0}, {0}, BuildSide::kLeft), 2, 12);
    ASSERT_FALSE(expected.empty());
    EXPECT_EQ(RowsOf(**result), expected);
  }
  {
    // bid >= 10 on the build's scan: its parts 0 and 1 are skipped.
    const auto p = MixedTable("p", 6, 7, ProbeKey);
    const auto b = MixedTable("b", 3, 5, key);
    ProfileNode profile;
    auto result = RunPlan(
        PlanOf(JoinOf(ScanOf(p, "p"),
                      Node(plan::FilterNode{.input = ScanOf(b, "b"),
                                            .predicates = {testing::Compare(
                                                bid, plan::CompareOp::kGe, testing::BigInt(10))}}),
                      {pk}, {bk}),
               6),
        ContextOf(nullptr), &profile);
    ASSERT_TRUE(result.ok()) << result.status().ToString();
    EXPECT_EQ(MetricOf(profile, "skipped"), 0);
    const ProfileNode& build = *profile.children()[1];
    EXPECT_EQ(build.name(), "HashBuild");
    EXPECT_EQ(MetricOf(build, "skipped"), 2);
    EXPECT_EQ(b->scanned_parts(), (std::vector<int64_t>{2}));
    EXPECT_EQ(RowsOf(**result),
              ReferenceJoin(RowsOf(*p), WhereAtLeast(RowsOf(*b), 2, 10), {0}, {0}));
  }
}

// Late materialization (ADR 0016) declines over a join: a top-N over a probe pipeline reads every
// column, where the same scan without the join reads its unused columns late (the positive
// control). The rows are those of the plain top-N.
TEST_F(HashJoinPlanTest, LateMaterializationDeclinesOverAJoin) {
  const auto p = MixedTable("p", 6, 7, ProbeKey);
  const auto b = MixedTable("b", 3, 5, [](int64_t i) -> std::optional<int64_t> { return i % 10; });
  const auto detail = [](const plan::LogicalPlan& plan) {
    ProfileNode root;
    EXPECT_TRUE(BuildPhysicalPlan(plan, &root).ok());
    return root.detail();
  };
  const auto pid = MixedColumn("p", 2);
  const auto alone =
      PlanOf(Node(plan::LimitNode{
                 .input = Node(plan::SortNode{.input = ScanOf(p, "p"),
                                              .keys = {{.column = pid, .descending = true}}}),
                 .limit = 2}),
             3);
  EXPECT_EQ(detail(alone), "Sort pid DESC NULLS LAST Limit 2 late=2 columns");
  const auto joined = PlanOf(
      Node(plan::LimitNode{.input = Node(plan::SortNode{
                               .input = JoinOf(ScanOf(p, "p"), ScanOf(b, "b"),
                                               {MixedColumn("p", 0)}, {MixedColumn("b", 0)}),
                               .keys = {{.column = pid, .descending = true},
                                        {.column = MixedColumn("b", 2, 3), .descending = true}}}),
                           .limit = 2}),
      6);
  EXPECT_EQ(detail(joined), "Sort pid DESC NULLS LAST, bid DESC NULLS LAST Limit 2");
  auto result = RunPlan(joined, ContextOf(nullptr));
  ASSERT_TRUE(result.ok()) << result.status().ToString();
  const Rows joined_rows = ReferenceJoin(RowsOf(*p), RowsOf(*b), {0}, {0});
  // The two rows with the largest (pid, bid), found by sorting their keys rather than the rows.
  std::vector<std::pair<std::pair<int64_t, int64_t>, std::size_t>> order;
  order.reserve(joined_rows.size());
  for (std::size_t i = 0; i < joined_rows.size(); ++i) {
    order.emplace_back(std::pair(std::stoll(joined_rows[i][2]), std::stoll(joined_rows[i][5])), i);
  }
  std::ranges::sort(order, std::greater<>());
  ASSERT_GE(order.size(), 2U);
  const Rows expected = {joined_rows[order[0].second], joined_rows[order[1].second]};
  EXPECT_EQ(RowsOf(**result), expected);
}

// A COUNT(DISTINCT) of one column alone over a join is the GROUP BY of that column over the join's
// pipeline (its build prepared first), then counted: a scalar aggregate over a partitioned GROUP BY
// whose parts probe the build.
TEST_F(HashJoinPlanTest, CountDistinctRewriteRunsOverAJoin) {
  const auto pool = MakeThreadPool();
  const auto p = MixedTable("p", 6, 7, ProbeKey);
  const auto b = MixedTable("b", 3, 5, [](int64_t i) -> std::optional<int64_t> { return i % 10; });
  const auto plan =
      PlanOf(Node(plan::AggregateNode{.input = JoinOf(ScanOf(p, "p"), ScanOf(b, "b"),
                                                      {MixedColumn("p", 0)}, {MixedColumn("b", 0)}),
                                      .aggregates = {{.kind = plan::AggKind::kCountDistinct,
                                                      .arg = MixedColumn("b", 2, 3),
                                                      .type = LogicalType::kBigInt}}}),
             1);
  std::set<std::string> ids;
  for (const std::vector<std::string>& row : ReferenceJoin(RowsOf(*p), RowsOf(*b), {0}, {0})) {
    ids.insert(row[5]);
  }
  for (arrow::internal::Executor* executor : Executors(pool.get())) {
    SCOPED_TRACE(executor == nullptr ? "one thread" : "pool");
    ProfileNode root;
    auto result = RunPlan(plan, ContextOf(executor), &root);
    ASSERT_TRUE(result.ok()) << result.status().ToString();
    EXPECT_EQ(testing::SingleInt64(**result), static_cast<int64_t>(ids.size()));
    EXPECT_EQ(root.name(), "ScalarAggregate");
    ASSERT_EQ(root.children().size(), 1U);
    const ProfileNode& groups = *root.children()[0];
    EXPECT_EQ(groups.name(), "PartGroupAggregate");
    ASSERT_EQ(groups.children().size(), 2U);
    EXPECT_EQ(groups.children()[0]->name(), "HashJoin");
    EXPECT_TRUE(groups.children()[0]->per_part());
    EXPECT_EQ(groups.children()[1]->name(), "HashBuild");
  }
}

// A top-N right above a GROUP BY over a join keeps each partition's first rows (PartitionTopN,
// ADR 0011) in the GROUP BY over the join's pipeline: the rows of the full sort.
TEST_F(HashJoinPlanTest, PartitionTopNRunsOverAJoin) {
  const auto pool = MakeThreadPool();
  const auto p = MixedTable("p", 6, 7, ProbeKey);
  const auto b = MixedTable("b", 3, 5, [](int64_t i) -> std::optional<int64_t> { return i % 10; });
  const auto grouped = Node(plan::GroupAggregateNode{
      .input = JoinOf(ScanOf(p, "p"), ScanOf(b, "b"), {MixedColumn("p", 0)}, {MixedColumn("b", 0)}),
      .keys = {MixedColumn("p", 0)},
      .aggregates = {
          {.kind = plan::AggKind::kCountStar, .arg = {}, .type = LogicalType::kBigInt}}});
  const auto plan = PlanOf(
      Node(plan::LimitNode{
          .input = Node(plan::SortNode{
              .input = grouped,
              .keys = {{.column = Column(1, "count", LogicalType::kBigInt), .descending = true},
                       {.column = Column(0, "pk", LogicalType::kBigInt)}}}),
          .limit = 3}),
      2);
  // The reference: the matches of each probe key, most first, then by key.
  std::map<int64_t, int64_t> matches;
  for (const std::vector<std::string>& row : ReferenceJoin(RowsOf(*p), RowsOf(*b), {0}, {0})) {
    ++matches[std::stoll(row[0])];
  }
  std::vector<std::pair<int64_t, int64_t>> order;  // (-count, key)
  order.reserve(matches.size());
  for (const auto& [k, n] : matches) {
    order.emplace_back(-n, k);
  }
  std::ranges::sort(order);
  Rows expected;
  for (std::size_t i = 0; i < 3; ++i) {
    expected.push_back({std::to_string(order[i].second), std::to_string(-order[i].first)});
  }
  for (arrow::internal::Executor* executor : Executors(pool.get())) {
    SCOPED_TRACE(executor == nullptr ? "one thread" : "pool");
    ProfileNode root;
    auto result = RunPlan(plan, ContextOf(executor), &root);
    ASSERT_TRUE(result.ok()) << result.status().ToString();
    EXPECT_EQ(RowsOf(**result), expected);
    EXPECT_EQ(root.name(), "TopN");
    ASSERT_EQ(root.children().size(), 1U);
    EXPECT_EQ(root.children()[0]->name(), "PartGroupAggregate");
    EXPECT_EQ(root.children()[0]->detail(),
              "GroupAggregate keys=[pk] COUNT(*) top-N per partition keep=3");
  }
}

// A LIMIT over a join builds first, then stops the probe's parts once it has its rows: every build
// part is read, and the probe's parts only up to the window of parts in flight (the first one
// alone on one thread). LIMIT 0 reads neither table: the operator that runs the probe pipeline is
// never pulled, so no build runs (as in DuckDB).
TEST_F(HashJoinPlanTest, LimitOverAJoinBuildsFirstThenStopsProbeParts) {
  const auto pool = MakeThreadPool();
  const auto pk = MixedColumn("p", 0);
  const auto bk = MixedColumn("b", 0);
  const auto every = [](int64_t i) -> std::optional<int64_t> { return i % 5; };
  const auto key = [](int64_t i) -> std::optional<int64_t> { return i % 10; };
  for (arrow::internal::Executor* executor : Executors(pool.get())) {
    SCOPED_TRACE(executor == nullptr ? "one thread" : "pool");
    const auto p = MixedTable("p", 20, 7, every);
    const auto b = MixedTable("b", 3, 5, key);
    const auto join = JoinOf(ScanOf(p, "p"), ScanOf(b, "b"), {pk}, {bk});
    auto result =
        RunPlan(PlanOf(Node(plan::LimitNode{.input = join, .limit = 3}), 6), ContextOf(executor));
    ASSERT_TRUE(result.ok()) << result.status().ToString();
    EXPECT_EQ((*result)->num_rows(), 3);
    EXPECT_EQ(b->scanned_parts(), (std::vector<int64_t>{0, 1, 2}));
    if (executor == nullptr) {
      EXPECT_EQ(p->scanned_parts(), std::vector<int64_t>{0});
    } else {
      EXPECT_LE(p->scanned_parts().size(), static_cast<std::size_t>((2 * kThreads) + 1));
    }
    // LIMIT 0, over the join and over a sort of it.
    for (const bool sorted : {false, true}) {
      const auto q = MixedTable("p", 20, 7, every);
      const auto c = MixedTable("b", 3, 5, key);
      plan::LogicalNodePtr input = JoinOf(ScanOf(q, "p"), ScanOf(c, "b"), {pk}, {bk});
      if (sorted) {
        input = Node(plan::SortNode{.input = input, .keys = {{.column = pk}}});
      }
      auto none = RunPlan(PlanOf(Node(plan::LimitNode{.input = input, .limit = 0}), 6),
                          ContextOf(executor));
      ASSERT_TRUE(none.ok()) << none.status().ToString();
      EXPECT_EQ((*none)->num_rows(), 0);
      EXPECT_TRUE(q->scanned_parts().empty()) << sorted;
      EXPECT_TRUE(c->scanned_parts().empty()) << sorted;
    }
  }
}

// A build's error is that of its first failing part in part order, on one thread and on four; it
// comes before any probe part runs, so it beats the probe's own error. In a chain the outer join's
// build, prepared first, decides, and the inner one is never read.
TEST_F(HashJoinPlanTest, FirstBuildErrorInPartOrderWins) {
  const auto pool = MakeThreadPool();
  const auto key = [](int64_t i) -> std::optional<int64_t> { return i % 3; };
  const auto pk = MixedColumn("p", 0);
  for (arrow::internal::Executor* executor : Executors(pool.get())) {
    SCOPED_TRACE(executor == nullptr ? "one thread" : "pool");
    const auto b = MixedTable("b", 6, 2, key);
    b->FailPart(2);
    b->FailPart(1);
    const auto p = MixedTable("p", 3, 2, key);
    p->FailPart(0);
    auto result =
        RunPlan(PlanOf(JoinOf(ScanOf(p, "p"), ScanOf(b, "b"), {pk}, {MixedColumn("b", 0)}), 6),
                ContextOf(executor));
    EXPECT_TRUE(result.status().IsIOError()) << result.status().ToString();
    EXPECT_EQ(result.status().message(), "part 1 is broken");
    EXPECT_TRUE(p->scanned_parts().empty());
    // p joins i, then o: o's build comes first.
    const auto o = MixedTable("o", 4, 2, key);
    o->FailPart(3);
    const auto i = MixedTable("i", 2, 2, key);
    i->FailPart(0);
    const auto q = MixedTable("p", 3, 2, key);
    auto chain =
        RunPlan(PlanOf(JoinOf(JoinOf(ScanOf(q, "p"), ScanOf(i, "i"), {pk}, {MixedColumn("i", 0)}),
                              ScanOf(o, "o"), {pk}, {MixedColumn("o", 0)}),
                       9),
                ContextOf(executor));
    EXPECT_EQ(chain.status().message(), "part 3 is broken");
    EXPECT_TRUE(i->scanned_parts().empty());
    EXPECT_TRUE(q->scanned_parts().empty());
  }
}

// Every build part runs out of memory on a worker (as many parts at once might): each runs again
// alone, on the calling thread, and the rows are those of a run without failures; a drained build's
// parts too. The probe reads a serial input (a Limit over its scan, whose parts take nothing from
// the pool) on the calling thread, so every failure on a worker is a build part's.
TEST_F(HashJoinPlanTest, ABuildPartRunsAgainAloneAfterOutOfMemory) {
  const auto pool = MakeThreadPool();
  const auto p = KeyTable("p", 5, 10, [](int64_t i) { return i; });
  const auto probe = Node(plan::LimitNode{.input = ScanOf(p, "p"), .limit = std::nullopt});
  const auto pk = Column(0, "pk", LogicalType::kBigInt);
  const auto bk = Column(0, "bk", LogicalType::kBigInt);
  for (const bool drained : {false, true}) {
    SCOPED_TRACE(drained ? "drained" : "pipeline");
    const auto b = KeyTable("b", 6, 20, [](int64_t i) { return i % 37; });
    const Rows expected = ReferenceJoin(RowsOf(*p), RowsOf(*b), {0}, {0});
    const auto build = drained
                           ? Node(plan::LimitNode{.input = ScanOf(b, "b"), .limit = std::nullopt})
                           : ScanOf(b, "b");
    MemoryBudget budget(std::nullopt);
    WorkerFailingPool failing(&budget);
    {
      ExecContext ctx{.pool = &failing,
                      .batch_size = 16,
                      .executor = pool.get(),
                      .threads = kThreads,
                      .budget = &budget};
      auto result = RunPlan(PlanOf(JoinOf(probe, build, {pk}, {bk}), 4), ctx);
      ASSERT_TRUE(result.ok()) << result.status().ToString();
      EXPECT_EQ(RowsOf(**result), expected);
    }
    // At least one failure per build part: the drained build's parts are its 12 batches of at
    // most 16 rows. A part of the pipeline build is read on a worker, then again alone.
    EXPECT_GE(failing.failures(), drained ? 12 : 6);
    if (!drained) {
      const std::vector<int64_t> scanned = b->scanned_parts();
      for (int64_t part = 0; part < 6; ++part) {
        EXPECT_GE(std::ranges::count(scanned, part), 2) << part;
      }
    }
    EXPECT_EQ(budget.bytes_allocated(), 0);
  }
}

// A join's residuals are evaluated by its probe, in order, each on the rows the ones before it
// kept, in a part pipeline and over a serial probe input, a build on either side: bid < 2, then
// bid * 2^62 > 0 keeps the matches with bid 1, and never meets a larger bid, whose product
// overflows; the other order fails.
TEST_F(HashJoinPlanTest, TheProbeEvaluatesTheResidualsInOrder) {
  const auto p = MixedTable("p", 6, 7, ProbeKey);
  const auto b = MixedTable("b", 3, 5, [](int64_t i) -> std::optional<int64_t> { return i % 10; });
  constexpr int64_t kTwoTo62 = 4611686018427387904;
  for (const BuildSide side : {BuildSide::kRight, BuildSide::kLeft}) {
    const int bid = side == BuildSide::kRight ? 5 : 2;  // the build's id in the join's output
    const plan::ExprPtr narrow =
        Condition(plan::CompareOp::kLt, 2, ColumnAt(bid, LogicalType::kBigInt));
    const plan::ExprPtr product = Condition(
        plan::CompareOp::kGt, 0, Times(ColumnAt(bid, LogicalType::kBigInt), ConstantOf(kTwoTo62)));
    Rows expected;
    for (const std::vector<std::string>& row :
         ReferenceJoin(RowsOf(*p), RowsOf(*b), {0}, {0}, side)) {
      if (row[static_cast<std::size_t>(bid)] == "1") {
        expected.push_back(row);
      }
    }
    ASSERT_FALSE(expected.empty());
    for (const bool serial : {false, true}) {
      SCOPED_TRACE(std::string(serial ? "serial probe" : "part pipeline") +
                   (side == BuildSide::kLeft ? ", build left" : ", build right"));
      const plan::LogicalNodePtr probe =
          serial ? Node(plan::LimitNode{.input = ScanOf(p, "p"), .limit = std::nullopt})
                 : ScanOf(p, "p");
      const auto run = [&](std::vector<plan::ExprPtr> residual) {
        return RunPlan(PlanOf(JoinOf(probe, ScanOf(b, "b"), {MixedColumn("p", 0)},
                                     {MixedColumn("b", 0)}, side, std::move(residual)),
                              6),
                       ContextOf(nullptr));
      };
      auto kept = run({narrow, product});
      ASSERT_TRUE(kept.ok()) << kept.status().ToString();
      EXPECT_EQ(RowsOf(**kept), expected);
      EXPECT_TRUE(run({product, narrow}).status().IsExecutionError());
    }
  }
}

// The builds of one probe pipeline are prepared outermost first, all before any probe part runs,
// and a build whose input probes a build of its own prepares that one first (post-order); each is
// profiled under the operator that prepares it. The same order on one thread and on four.
TEST_F(HashJoinPlanTest, BuildsArePreparedOutermostFirstAndInPostOrder) {
  const auto pool = MakeThreadPool();
  const auto log = std::make_shared<ScanLog>();
  const auto key = [](int64_t i) -> std::optional<int64_t> { return i % 6; };
  const auto logged = [&](const std::string& name, int64_t parts) {
    return std::make_shared<LoggedTable>(MixedTable(name, parts, 4, key), name, log);
  };
  const auto p = logged("p", 5);
  const auto b = logged("b", 3);
  const auto c = logged("c", 2);
  const auto pk = MixedColumn("p", 0);
  const auto pid = MixedColumn("p", 2);
  const auto bk = MixedColumn("b", 0);
  const auto bid = MixedColumn("b", 2);
  const auto ck = MixedColumn("c", 0);
  // p joins b on pk = bk, then c on pid = ck: one pipeline over p, c's build first.
  const auto inner = JoinOf(ScanOf(p, "p"), ScanOf(b, "b"), {pk}, {bk});
  const auto chain = JoinOf(inner, ScanOf(c, "c"), {pid}, {ck});
  // p joins (b joins c on bid = ck) on pk = bk: b's build probes c's.
  const auto nested_build = JoinOf(ScanOf(b, "b"), ScanOf(c, "c"), {bid}, {ck});
  const auto nested = JoinOf(ScanOf(p, "p"), nested_build, {pk}, {bk});
  for (arrow::internal::Executor* executor : Executors(pool.get())) {
    SCOPED_TRACE(executor == nullptr ? "one thread" : "pool");
    {
      log->Clear();
      ProfileNode root;
      auto result = RunPlan(PlanOf(chain, 9), ContextOf(executor), &root);
      ASSERT_TRUE(result.ok()) << result.status().ToString();
      EXPECT_EQ(log->names(), Concat({Repeated("c", 2), Repeated("b", 3), Repeated("p", 5)}));
      ASSERT_EQ(root.children().size(), 3U);
      EXPECT_EQ(root.children()[0]->name(), "HashJoin");
      EXPECT_EQ(root.children()[0]->children()[0]->name(), "HashJoin");
      EXPECT_EQ(root.children()[1]->name(), "HashBuild");
      EXPECT_EQ(root.children()[1]->detail(), plan::ExplainNode(*chain));
      EXPECT_EQ(root.children()[2]->name(), "HashBuild");
      EXPECT_EQ(root.children()[2]->detail(), plan::ExplainNode(*inner));
    }
    {
      log->Clear();
      ProfileNode root;
      auto result = RunPlan(PlanOf(nested, 9), ContextOf(executor), &root);
      ASSERT_TRUE(result.ok()) << result.status().ToString();
      EXPECT_EQ(log->names(), Concat({Repeated("c", 2), Repeated("b", 3), Repeated("p", 5)}));
      ASSERT_EQ(root.children().size(), 2U);
      const ProfileNode& build = *root.children()[1];
      EXPECT_EQ(build.name(), "HashBuild");
      EXPECT_EQ(build.detail(), plan::ExplainNode(*nested));
      ASSERT_EQ(build.children().size(), 2U);
      EXPECT_EQ(build.children()[0]->name(), "HashJoin");
      EXPECT_TRUE(build.children()[0]->per_part());
      EXPECT_EQ(build.children()[1]->name(), "HashBuild");
      EXPECT_EQ(build.children()[1]->detail(), plan::ExplainNode(*nested_build));
    }
  }
}

// A sink on both sides, which ADR 0022's J4 is the first to produce: a derived table or a CTE
// reference joined with another. Each half is covered on its own -- a drained build
// (MakeJoinBuild's fallback) and a probe over a serial input -- but never composed, and the keyless
// one-row join is a different path. The build's rows are read first, then the probe's, and the
// answer is the one the same keys give over the tables.
TEST_F(HashJoinPlanTest, AJoinOfTwoSinksDrainsTheBuildThenProbes) {
  const auto pool = MakeThreadPool();
  const auto log = std::make_shared<ScanLog>();
  const auto key = [](int64_t i) -> std::optional<int64_t> { return i % 6; };
  const auto p = std::make_shared<LoggedTable>(MixedTable("p", 5, 4, key), "p", log);
  const auto b = std::make_shared<LoggedTable>(MixedTable("b", 3, 4, key), "b", log);
  const auto grouped = [](const std::shared_ptr<plan::Table>& table, const std::string& name) {
    return Node(plan::GroupAggregateNode{
        .input = ScanOf(table, name),
        .keys = {MixedColumn(name, 0)},
        .aggregates = {
            {.kind = plan::AggKind::kCountStar, .arg = {}, .type = LogicalType::kBigInt}}});
  };
  const auto plan =
      PlanOf(JoinOf(grouped(p, "p"), grouped(b, "b"), {Column(0, "pk", LogicalType::kBigInt)},
                    {Column(0, "bk", LogicalType::kBigInt)}),
             4);  // each side groups to a key and a count
  for (arrow::internal::Executor* executor : Executors(pool.get())) {
    SCOPED_TRACE(executor == nullptr ? "one thread" : "pool");
    log->Clear();
    auto op = BuildPhysicalPlan(plan);
    ASSERT_TRUE(op.ok()) << op.status().ToString();
    EXPECT_NE(dynamic_cast<const HashJoinOperator*>(op->get()), nullptr);
    ExecContext ctx = ContextOf(executor);
    auto rows = RunPlan(plan, ctx);
    ASSERT_TRUE(rows.ok()) << rows.status().ToString();
    // Both sides group to one row per key, and the keys are i % 6 on either side, so the join
    // keeps one row per key both have.
    EXPECT_EQ(RowsOf(**rows).size(), 6U) << "one row per shared key";
    EXPECT_EQ(log->names(), Concat({Repeated("b", 3), Repeated("p", 5)}))
        << "the build is drained before the probe runs";
  }
}

plan::BoundColumn UnionProbeColumn(int index, std::uint32_t id) {
  return {.index = index, .id = plan::ColumnId{id}, .name = "c"};
}

TEST_F(HashJoinPlanTest, UnionProbeRemapsDenseFiltersAndPrunesParts) {
  // The key moves from slot 0 to slot 1 in the union. The second branch
  // renames it and widens a literal for its payload. The first branch's
  // matching rows have IDs outside the build interval, so position alone
  // would discard them. Duplicate build keys must still emit in build order.
  for (const auto kind : {plan::JoinKind::kInner, plan::JoinKind::kLeft}) {
    SCOPED_TRACE(static_cast<int>(kind));
    const auto first = KeyTable("a", 3, 64, [](int64_t i) -> std::optional<int64_t> {
      if (i < 64 || i == 70) {
        return std::nullopt;
      }
      return i - 64;
    });
    const auto second = KeyTable("b", 2, 64, [](int64_t i) { return i; });
    const auto build = KeyTable("d", 1, 3, [](int64_t i) { return i == 2 ? 8 : 7; });
    const auto project = Node(plan::ProjectNode{
        .input = ScanOf(second, "b", 3),
        .columns = {Column(-1, "n", LogicalType::kInteger), UnionProbeColumn(0, 3)},
        .constants = {plan::Constant{.type = LogicalType::kInteger, .value = Int128{43}},
                      std::nullopt},
        .ids = {plan::ColumnId{5}, plan::ColumnId{6}}});
    const auto literal = std::make_shared<const plan::Expr>(
        plan::Expr{.node = plan::ColumnExpr{.index = 0, .id = plan::ColumnId{5}},
                   .type = LogicalType::kInteger});
    const auto widened = std::make_shared<const plan::Expr>(
        plan::Expr{.node = plan::CastExpr{.operand = literal}, .type = LogicalType::kBigInt});
    const auto computed =
        Node(plan::ComputeNode{.input = project, .exprs = {widened}, .ids = {plan::ColumnId{7}}});
    const auto probe =
        Node(plan::UnionAllNode{.inputs = {ScanOf(first, "a", 1), computed},
                                .columns = {{UnionProbeColumn(1, 2), UnionProbeColumn(0, 1)},
                                            {UnionProbeColumn(2, 7), UnionProbeColumn(1, 6)}},
                                .ids = {plan::ColumnId{8}, plan::ColumnId{9}}});
    const auto join = JoinOf(kind, probe, ScanOf(build, "d", 10), {UnionProbeColumn(1, 9)},
                             {UnionProbeColumn(0, 10)});
    ProfileNode profile;
    const auto result = RunPlan(PlanOf(join, 4), ContextOf(nullptr, 64), &profile);
    ASSERT_TRUE(result.ok()) << result.status();
    const bool inner = kind == plan::JoinKind::kInner;
    EXPECT_EQ(KeyFiltersIn(profile), inner ? 2 : 0);
    EXPECT_EQ(SumMetric(profile, "key_pruned"), inner ? 3 : 0);
    EXPECT_EQ(SumMetric(profile, "key_filter_build"), 0);
    EXPECT_EQ(first->filtered_scans(), inner ? 1 : 0);
    EXPECT_EQ(second->filtered_scans(), inner ? 1 : 0);
    if (inner) {
      EXPECT_EQ(first->scanned_parts(), (std::vector<int64_t>{1}));
      EXPECT_EQ(second->scanned_parts(), (std::vector<int64_t>{0}));
    }
    Rows expected_probe;
    for (const auto& row : RowsOf(*first)) {
      expected_probe.push_back({row[1], row[0]});
    }
    for (const auto& row : RowsOf(*second)) {
      expected_probe.push_back({"43", row[0]});
    }
    EXPECT_EQ(RowsOf(**result), ReferenceOf(kind, expected_probe, RowsOf(*build), {1}, {0}, 2));
  }
}

TEST_F(HashJoinPlanTest, UnionProbeKeepsLimitsAndComputedKeysLocalToTheirBranches) {
  const auto facts = KeyTable("f", 2, 64, [](int64_t i) { return i; });
  const auto build = KeyTable("d", 1, 1, [](int64_t) { return 7; });
  // Filtering below the limit would replace key 0 with key 7. Filtering
  // the constant branch on its source key would lose all but one row.
  const auto limited = Node(plan::LimitNode{.input = ScanOf(facts, "f", 1), .limit = 1});
  const auto fixed = Node(plan::ComputeNode{
      .input = ScanOf(facts, "f", 3), .exprs = {ConstantOf(7)}, .ids = {plan::ColumnId{5}}});
  const auto probe =
      Node(plan::UnionAllNode{.inputs = {limited, fixed},
                              .columns = {{UnionProbeColumn(0, 1)}, {UnionProbeColumn(2, 5)}},
                              .ids = {plan::ColumnId{6}}});
  const auto join =
      JoinOf(probe, ScanOf(build, "d", 7), {UnionProbeColumn(0, 6)}, {UnionProbeColumn(0, 7)});
  ProfileNode profile;
  const auto result = RunPlan(PlanOf(join, 3), ContextOf(nullptr, 64), &profile);
  ASSERT_TRUE(result.ok()) << result.status();
  EXPECT_EQ(KeyFiltersIn(profile), 0);
  EXPECT_EQ(SumMetric(profile, "key_pruned"), 0);
  EXPECT_EQ(RowsOf(**result), Rows(128, {"7", "7", "0"}));
}

TEST_F(HashJoinPlanTest, UnionProbeDoesNotHideOverflowOnUnmatchedRows) {
  const auto facts = KeyTable("f", 2, 64, [](int64_t i) { return i; });
  const auto build = KeyTable("d", 1, 2, [](int64_t i) { return i; });
  // Only the two matching keys can be multiplied without overflow.
  const auto product =
      Times(ColumnAt(0, LogicalType::kBigInt), ConstantOf(std::numeric_limits<int64_t>::max()));
  const auto unsafe = Node(plan::ComputeNode{
      .input = ScanOf(facts, "f", 1), .exprs = {product}, .ids = {plan::ColumnId{3}}});
  const auto probe =
      Node(plan::UnionAllNode{.inputs = {unsafe, ScanOf(facts, "g", 4)},
                              .columns = {{UnionProbeColumn(0, 1), UnionProbeColumn(2, 3)},
                                          {UnionProbeColumn(0, 4), UnionProbeColumn(1, 5)}},
                              .ids = {plan::ColumnId{6}, plan::ColumnId{7}}});
  const auto join =
      JoinOf(probe, ScanOf(build, "d", 8), {UnionProbeColumn(0, 6)}, {UnionProbeColumn(0, 8)});
  const auto result = RunPlan(PlanOf(join, 4), ContextOf(nullptr, 64));
  ASSERT_TRUE(result.status().IsExecutionError()) << result.status();
  EXPECT_TRUE(result.status().message().contains("Overflow in multiplication"));
}

// The upper join's filter stops at the lower join. The lower join's offer travels through
// Project and Filter to a grouped scan. The union is not a direct probe here.
TEST_F(HashJoinPlanTest, SerialJoinsBuildKeyFiltersOnlyForConsumers) {
  const auto key = [](std::uint32_t id) {
    auto column = Column(0, "k", LogicalType::kBigInt);
    column.id = plan::ColumnId{id};
    return column;
  };
  const auto facts = KeyTable("", 2, 32, [](int64_t i) { return i; });
  const auto first = KeyTable("", 1, 3, [](int64_t i) { return i; });
  const auto second = KeyTable("", 1, 3, [](int64_t i) { return i == 2 ? 3 : i; });
  const auto groups = Node(plan::GroupAggregateNode{
      .input = ScanOf(facts, "f", 1), .keys = {key(1)}, .key_ids = {plan::ColumnId{5}}});
  const auto branches =
      Node(plan::UnionAllNode{.inputs = {ScanOf(facts, "f", 1), ScanOf(facts, "g", 3)},
                              .columns = {{key(1)}, {key(3)}},
                              .ids = {plan::ColumnId{5}}});
  for (const bool grouped : {false, true}) {
    SCOPED_TRACE(grouped ? "grouped scan" : "union");
    const auto filtered = Node(plan::FilterNode{
        .input = grouped ? groups : branches,
        .predicates = {testing::Compare(key(5), plan::CompareOp::kGt, testing::BigInt(0))}});
    const auto probe =
        Node(plan::ProjectNode{.input = filtered, .columns = {key(5)}, .ids = {plan::ColumnId{6}}});
    const auto lower = JoinOf(probe, ScanOf(first, "a", 7), {key(6)}, {key(7)});
    const auto plan = PlanOf(JoinOf(lower, ScanOf(second, "b", 9), {key(6)}, {key(9)}), 5);
    enum class Mode { kOrdinary, kBounded, kRetry, kCombined };
    using enum Mode;
    for (const Mode mode : {kOrdinary, kBounded, kRetry, kCombined}) {
      SCOPED_TRACE(static_cast<int>(mode));
      MemoryBudget budget(16 * 1024 * 1024);
      auto ctx = ContextOf(nullptr, 64, mode == kOrdinary ? nullptr : &budget);
      std::atomic<bool> omitted{false};
      if (mode == kBounded || mode == kCombined) {
        ctx.unused_key_filter_used = &omitted;
      }
      if (mode == kCombined) {
        ctx.join_filter = CombinedJoinFilter::kUnchangedBuild;
      }
      ProfileNode profile(true);
      auto rows = RunPlan(plan, ctx, &profile);
      ASSERT_TRUE(rows.ok()) << rows.status();
      EXPECT_EQ(RowsOf(**rows), Rows(grouped ? 1U : 2U, {"1", "1", "1", "1", "1"}));
      EXPECT_EQ(KeyFiltersIn(profile), grouped ? 1 : 0);
      const auto check = [](const ProfileNode& join, bool skip) {
        ASSERT_EQ(join.name(), "HashJoin");
        ASSERT_EQ(join.children().size(), 2U);
        const auto& build = *join.children()[1];
        ASSERT_EQ(build.name(), "HashBuild");
        EXPECT_TRUE(MetricOf(build, "table_build").has_value());
        EXPECT_EQ(MetricOf(build, "key_filter_build").has_value(), !skip);
        if (skip) {
          testing::ExpectRuntimeChoice(build, "key_filter_build", "no_consumer",
                                       plan::TraceOutcome::kSkipped);
        }
      };
      const bool skip = mode == kOrdinary || mode == kBounded;
      ASSERT_NO_FATAL_FAILURE(check(profile, skip));
      check(*profile.children()[0], skip && !grouped);
      EXPECT_EQ(omitted.load(), mode == kBounded);
    }
  }
}

// A probe over a serial input (here a GROUP BY's rows) prepares its build at its first Next, not in
// Open, and only then opens its input: the build's parts are read first, the probe's after.
TEST_F(HashJoinPlanTest, ProbeOverASerialInputBuildsAtItsFirstNext) {
  const auto pool = MakeThreadPool();
  const auto log = std::make_shared<ScanLog>();
  const auto key = [](int64_t i) -> std::optional<int64_t> { return i % 6; };
  const auto p = std::make_shared<LoggedTable>(MixedTable("p", 5, 4, key), "p", log);
  const auto b = std::make_shared<LoggedTable>(MixedTable("b", 3, 4, key), "b", log);
  const auto grouped = Node(plan::GroupAggregateNode{
      .input = ScanOf(p, "p"),
      .keys = {MixedColumn("p", 0)},
      .aggregates = {
          {.kind = plan::AggKind::kCountStar, .arg = {}, .type = LogicalType::kBigInt}}});
  const auto plan = PlanOf(JoinOf(grouped, ScanOf(b, "b"), {Column(0, "pk", LogicalType::kBigInt)},
                                  {MixedColumn("b", 0)}),
                           5);
  for (arrow::internal::Executor* executor : Executors(pool.get())) {
    SCOPED_TRACE(executor == nullptr ? "one thread" : "pool");
    log->Clear();
    auto op = BuildPhysicalPlan(plan);
    ASSERT_TRUE(op.ok()) << op.status().ToString();
    EXPECT_NE(dynamic_cast<const HashJoinOperator*>(op->get()), nullptr);
    ExecContext ctx = ContextOf(executor);
    ASSERT_TRUE((*op)->Open(ctx).ok());
    EXPECT_TRUE(log->names().empty());
    auto first = (*op)->Next();
    ASSERT_TRUE(first.ok()) << first.status().ToString();
    EXPECT_FALSE(first->end());
    EXPECT_EQ(log->names(), Concat({Repeated("b", 3), Repeated("p", 5)}));
    ASSERT_TRUE((*op)->Close().ok());
  }
}

// The join-kind table (plan::JoinKindTraits, ADR 0037's OJ1) describes what the operator does:
// for every kind, over random inputs with repeated and NULL keys and over an empty build, the
// output's width and rows obey the kind's row of the table. A table that drifted from the operator
// -- or an operator from the table -- fails here, where the rules that read the table would
// otherwise decide on a property the join does not have. A kind that may be a nested loop (ADR
// 0040) runs keyless too, where every build row is a candidate of every probe row.
TEST_F(HashJoinTest, EveryKindDoesWhatItsTraitsSay) {
  const auto probe_schema = Int64Schema({"k", "pid"});
  const auto build_schema = Int64Schema({"bk", "bid"});
  for (const plan::JoinKind kind :
       {plan::JoinKind::kInner, plan::JoinKind::kLeft, plan::JoinKind::kSemi, plan::JoinKind::kAnti,
        plan::JoinKind::kNullAwareAnti, plan::JoinKind::kOneRow, plan::JoinKind::kFull,
        plan::JoinKind::kNullAwareMark, plan::JoinKind::kMark}) {
    const plan::JoinKindTraits traits = plan::Traits(kind);
    for (const bool keyless : {false, true}) {
      if (keyless != traits.one_row && (!keyless || !traits.nested_loop)) {
        continue;  // a one-row join is keyless; only a nested loop may be either
      }
      for (const uint64_t seed : {1U, 2U, 3U, 4U, 5U, 6U, 7U, 8U}) {
        for (const bool empty_build : {false, true}) {
          if (traits.one_row && empty_build) {
            continue;  // the right input of a one-row join has exactly one row
          }
          SCOPED_TRACE(std::format("{}{} seed {}{}", plan::ToString(kind),
                                   keyless ? " keyless" : "", seed,
                                   empty_build ? " empty build" : ""));
          std::mt19937_64 rng(seed);
          const auto key = [&rng] -> std::optional<int64_t> {
            const auto draw = static_cast<int64_t>(rng() % 5);
            return draw == 4 ? std::nullopt : std::optional<int64_t>(draw);
          };
          std::vector<std::optional<int64_t>> probe_keys;
          std::vector<std::optional<int64_t>> pids;
          for (int64_t i = 0; i < 12; ++i) {
            probe_keys.push_back(key());
            pids.emplace_back(i);
          }
          std::vector<std::optional<int64_t>> build_keys;
          std::vector<std::optional<int64_t>> bids;
          int64_t build_rows = empty_build ? 0 : 6;
          if (traits.one_row) {
            build_rows = 1;
          }
          for (int64_t i = 0; i < build_rows; ++i) {
            build_keys.push_back(key());
            bids.emplace_back(100 + i);
          }
          // A probe row is matched when some build row has its (non-NULL) key; a keyless join
          // matches every row with every build row (a one-row join's single row).
          const auto matched = [&](std::size_t row) {
            if (keyless) {
              return build_rows > 0;
            }
            return probe_keys[row].has_value() &&
                   std::ranges::any_of(build_keys, [&](const std::optional<int64_t>& b) {
                     return b == probe_keys[row];
                   });
          };
          const std::vector<int> keys = keyless ? std::vector<int>{} : std::vector<int>{0};
          auto join = MakeJoin(
              SourceOf(probe_schema, {Int64s(probe_keys), Int64s(pids)}),
              DrainedBuild(kind, SourceOf(build_schema, {Int64s(build_keys), Int64s(bids)}), keys),
              keys, /*prepares=*/true);
          ASSERT_NE(join, nullptr);
          ExecContext ctx = ContextOf(nullptr);
          auto result = Drain(*join, ctx);
          ASSERT_TRUE(result.ok()) << result.status().ToString();
          const arrow::Table& table = **result;
          EXPECT_EQ(table.num_columns(), traits.outputs_right  ? 4
                                         : traits.appends_mark ? 3
                                                               : 2)
              << "outputs_right, appends_mark";
          const Rows rows = RowsOf(table);
          std::vector<int> times(pids.size(), 0);        // how often each probe row comes out
          std::vector<int> build_times(bids.size(), 0);  // and each build row, where it does
          for (const std::vector<std::string>& row : rows) {
            if (traits.outputs_right && row.at(3) != "null") {
              const auto bid = static_cast<std::size_t>(std::stoll(row.at(3)) - 100);
              ASSERT_LT(bid, bids.size());
              ++build_times[bid];
            }
            if (row.at(1) == "null") {
              EXPECT_TRUE(traits.pads_left) << "pads_left: a row without the probe's columns";
              continue;
            }
            const auto pid = static_cast<std::size_t>(std::stoll(row.at(1)));
            ASSERT_LT(pid, pids.size());
            ++times[pid];
            if (traits.drops_unmatched_left) {
              EXPECT_TRUE(matched(pid)) << "drops_unmatched_left: probe row " << pid;
            }
            if (kind == plan::JoinKind::kMark) {  // two-valued: never NULL
              EXPECT_EQ(row.at(2), matched(pid) ? "true" : "false") << "mark of probe row " << pid;
            }
          }
          for (std::size_t pid = 0; pid < pids.size(); ++pid) {
            if (traits.filters_left) {
              EXPECT_LE(times[pid], 1) << "filters_left: probe row " << pid;
            }
            if (traits.pads_right || traits.one_row) {
              EXPECT_GE(times[pid], 1) << "every probe row comes out: " << pid;
            }
            if (traits.appends_mark) {
              EXPECT_EQ(times[pid], 1) << "appends_mark: every probe row once: " << pid;
            }
          }
          for (std::size_t bid = 0; bid < bids.size(); ++bid) {
            if (traits.pads_left) {
              EXPECT_GE(build_times[bid], 1) << "pads_left: every build row comes out: " << bid;
            }
          }
          if (empty_build && plan::EmptyBuildEmptiesJoin(kind)) {
            EXPECT_EQ(rows.size(), 0U) << "EmptyBuildEmptiesJoin";
          }
          if (keyless && traits.nested_loop && traits.outputs_right) {
            const auto pairs = static_cast<std::size_t>(build_rows) * pids.size();
            EXPECT_EQ(rows.size(), build_rows == 0 && traits.pads_right ? pids.size() : pairs);
          } else if (keyless && traits.filters_left) {
            const bool keeps = traits.drops_unmatched_left == (build_rows > 0);
            EXPECT_EQ(rows.size(), keeps ? pids.size() : 0U);
          }
        }
      }
    }
  }
}

// A null-aware mark join (ADR 0041's decision 12) marks every probe row exactly once, three-valued:
// TRUE on a match; else FALSE over an empty build input, a NULL key included; else NULL where the
// key is NULL or the build holds a NULL key; else FALSE. At batch sizes 1, 2 and the default, so
// that windows cut the probe batch.
TEST_F(HashJoinTest, ANullAwareMarkMarksEveryRowThreeValued) {
  const auto probe_schema = Int64Schema({"k", "pid"});
  const auto build_schema = Int64Schema({"bk", "bid"});
  const std::optional<int64_t> null;
  const std::vector<std::optional<int64_t>> probe_keys = {1, 3, null, 2};
  struct Case {
    std::string name;
    std::vector<std::optional<int64_t>> build;
    std::vector<std::string> marks;  // per probe row
  };
  const std::vector<Case> cases = {
      {.name = "empty", .build = {}, .marks = {"false", "false", "false", "false"}},
      {.name = "{1, 2}", .build = {1, 2}, .marks = {"true", "false", "null", "true"}},
      {.name = "{1, NULL}", .build = {1, null}, .marks = {"true", "null", "null", "null"}},
      {.name = "{NULL, NULL}", .build = {null, null}, .marks = {"null", "null", "null", "null"}},
  };
  for (const Case& c : cases) {
    for (const int64_t batch_size : {int64_t{1}, int64_t{2}, int64_t{1024}}) {
      SCOPED_TRACE(std::format("{}, batch size {}", c.name, batch_size));
      std::vector<std::optional<int64_t>> bids;
      bids.reserve(c.build.size());
      for (std::size_t i = 0; i < c.build.size(); ++i) {
        bids.emplace_back(100 + static_cast<int64_t>(i));
      }
      auto join =
          MakeJoin(SourceOf(probe_schema, {Int64s(probe_keys), Int64s({0, 1, 2, 3})}),
                   DrainedBuild(plan::JoinKind::kNullAwareMark,
                                SourceOf(build_schema, {Int64s(c.build), Int64s(bids)}), {0}),
                   {0}, /*prepares=*/true);
      ASSERT_NE(join, nullptr);
      ASSERT_EQ(join->output_schema()->num_fields(), 3);
      EXPECT_TRUE(join->output_schema()->field(2)->type()->Equals(arrow::boolean()));
      EXPECT_TRUE(join->output_schema()->field(2)->nullable());
      ExecContext ctx = ContextOf(nullptr, batch_size);
      auto result = Drain(*join, ctx);
      ASSERT_TRUE(result.ok()) << result.status().ToString();
      // Each probe row once, in any order: its mark by its pid.
      const Rows rows = RowsOf(**result);
      ASSERT_EQ(rows.size(), 4U);
      std::vector<std::string> marks(rows.size());
      for (const std::vector<std::string>& row : rows) {
        marks.at(static_cast<std::size_t>(std::stoi(row.at(1)))) = row.at(2);
      }
      EXPECT_EQ(marks, c.marks);
    }
  }
}

// A mark join (ADR 0041's decision 12, SQ8) marks every probe row exactly once, two-valued: TRUE
// when some build row matches its keys and passes every residual, else FALSE -- never NULL. So
// FALSE over an empty build input and over NULL keys alone, for a NULL probe key under `=`, and
// where every candidate's residual is FALSE or NULL; under a NULL-equal key a NULL probe key
// matches a NULL build key. At batch sizes 1, 2 and the default, so that windows cut the probe
// batch.
TEST_F(HashJoinTest, AMarkMarksEveryRowTwoValued) {
  const auto probe_schema = Int64Schema({"k", "pid"});
  const auto build_schema = Int64Schema({"bk", "w"});
  const std::optional<int64_t> null;
  // The probe rows (k, pid): (1, 0), (3, 1), (NULL, 2) and (2, 3).
  const std::vector<std::optional<int64_t>> probe_keys = {1, 3, null, 2};
  // Over a pair: the probe's k and pid, then the build's bk and w.
  const plan::ExprPtr above = Comparison(plan::CompareOp::kGt, ColumnAt(3, LogicalType::kBigInt),
                                         ColumnAt(1, LogicalType::kBigInt));  // w > pid
  const std::vector<std::string> none = {"false", "false", "false", "false"};
  struct Case {
    std::string name;
    std::vector<std::optional<int64_t>> keys;  // the build's (bk); w is its own list
    std::vector<std::optional<int64_t>> w;
    bool null_equal = false;
    bool residual = false;           // w > pid
    std::vector<std::string> marks;  // per probe row
  };
  const std::vector<Case> cases = {
      {.name = "empty", .keys = {}, .w = {}, .marks = none},
      {.name = "{1, 2}", .keys = {1, 2}, .w = {0, 0}, .marks = {"true", "false", "false", "true"}},
      {.name = "{1, NULL}",
       .keys = {1, null},
       .w = {0, 0},
       .marks = {"true", "false", "false", "false"}},
      {.name = "{NULL, NULL}", .keys = {null, null}, .w = {0, 0}, .marks = none},
      {.name = "empty, NULL-equal", .keys = {}, .w = {}, .null_equal = true, .marks = none},
      {.name = "{1, NULL}, NULL-equal",
       .keys = {1, null},
       .w = {0, 0},
       .null_equal = true,
       .marks = {"true", "false", "true", "false"}},
      {.name = "{NULL, NULL}, NULL-equal",
       .keys = {null, null},
       .w = {0, 0},
       .null_equal = true,
       .marks = {"false", "false", "true", "false"}},
      // Key 1's candidates: NULL and TRUE; key 3's: NULL alone; key 2's: FALSE twice (0 and 3 are
      // not above pid 3).
      {.name = "w > pid",
       .keys = {1, 1, 3, 2, 2},
       .w = {null, 5, null, 0, 3},
       .residual = true,
       .marks = {"true", "false", "false", "false"}},
      // Key 1's candidate fails (0 > 0); the NULL key's passes (5 > 2), as does key 2's (9 > 3).
      {.name = "w > pid, NULL-equal",
       .keys = {1, null, 2},
       .w = {0, 5, 9},
       .null_equal = true,
       .residual = true,
       .marks = {"false", "false", "true", "true"}},
  };
  for (const Case& c : cases) {
    for (const int64_t batch_size : {int64_t{1}, int64_t{2}, int64_t{1024}}) {
      SCOPED_TRACE(std::format("{}, batch size {}", c.name, batch_size));
      auto spec = JoinBuildSpec::Make(build_schema, {Column(0, "bk", LogicalType::kBigInt)},
                                      /*keep_null_keys=*/false, /*retain=*/{},
                                      /*null_equal=*/{c.null_equal});
      ASSERT_TRUE(spec.ok()) << spec.status().ToString();
      auto join = MakeJoin(
          SourceOf(probe_schema, {Int64s(probe_keys), Int64s({0, 1, 2, 3})}),
          std::make_shared<JoinBuild>(*spec, SourceOf(build_schema, {Int64s(c.keys), Int64s(c.w)}),
                                      nullptr, plan::JoinKind::kMark),
          {0}, /*prepares=*/true, BuildSide::kRight,
          c.residual ? std::vector<plan::ExprPtr>{above} : std::vector<plan::ExprPtr>{});
      ASSERT_NE(join, nullptr);
      // The mark's field is nullable, as every mark's; its values never are NULL.
      ASSERT_EQ(join->output_schema()->num_fields(), 3);
      EXPECT_TRUE(join->output_schema()->field(2)->type()->Equals(arrow::boolean()));
      EXPECT_TRUE(join->output_schema()->field(2)->nullable());
      ExecContext ctx = ContextOf(nullptr, batch_size);
      auto result = Drain(*join, ctx);
      ASSERT_TRUE(result.ok()) << result.status().ToString();
      // Each probe row once, in any order: its mark by its pid.
      const Rows rows = RowsOf(**result);
      ASSERT_EQ(rows.size(), 4U);
      std::vector<std::string> marks(rows.size());
      for (const std::vector<std::string>& row : rows) {
        marks.at(static_cast<std::size_t>(std::stoi(row.at(1)))) = row.at(2);
      }
      EXPECT_EQ(marks, c.marks);
    }
  }
}

// A mark join is its semi and anti joins side by side: over random keys with NULLs, with and
// without a residual that is TRUE, FALSE or NULL, on an `=` or a NULL-equal key, the rows it marks
// TRUE are the semi join's and those it marks FALSE the anti join's, no mark is NULL, and the rows
// are the nested-loop reference's, at batch sizes 1, 3 and 1024.
TEST_F(HashJoinTest, AMarkIsItsSemiAndAntiJoins) {
  const auto probe_schema = Int64Schema({"k", "v"});
  const auto build_schema = Int64Schema({"bk", "w"});
  // Over a pair: the probe's k and v, then the build's bk and w.
  const plan::ExprPtr above = Comparison(plan::CompareOp::kGt, ColumnAt(3, LogicalType::kBigInt),
                                         ColumnAt(1, LogicalType::kBigInt));  // w > v
  const Residual holds = [](const std::vector<std::string>& p,
                            const std::vector<std::string>& b) -> std::optional<bool> {
    if (p[1] == "null" || b[1] == "null") {
      return std::nullopt;
    }
    return std::stoll(b[1]) > std::stoll(p[1]);
  };
  for (const uint64_t seed : {1U, 2U, 3U, 4U, 5U, 6U, 7U, 8U}) {
    std::mt19937_64 rng(seed);
    // 0 to values - 1, or NULL.
    const auto draw = [&rng](uint64_t values) -> std::optional<int64_t> {
      const uint64_t x = rng() % (values + 1);
      return x == values ? std::nullopt : std::optional<int64_t>(static_cast<int64_t>(x));
    };
    std::vector<std::optional<int64_t>> pk;
    std::vector<std::optional<int64_t>> pv;
    for (int i = 0; i < 40; ++i) {
      pk.push_back(draw(6));
      pv.push_back(draw(10));
    }
    std::vector<std::optional<int64_t>> bk;
    std::vector<std::optional<int64_t>> bw;
    for (int i = 0; i < 25; ++i) {
      bk.push_back(draw(6));
      bw.push_back(draw(10));
    }
    const Rows probe_rows = RowsOf(BatchOf(probe_schema, {Int64s(pk), Int64s(pv)}));
    const Rows build_rows = RowsOf(BatchOf(build_schema, {Int64s(bk), Int64s(bw)}));
    for (const bool null_equal : {false, true}) {
      for (const bool residual : {false, true}) {
        for (const int64_t batch_size : {int64_t{1}, int64_t{3}, int64_t{1024}}) {
          SCOPED_TRACE(std::format("seed {}{}{}, batch size {}", seed,
                                   null_equal ? ", NULL-equal" : "", residual ? ", w > v" : "",
                                   batch_size));
          const auto run = [&](plan::JoinKind kind) -> Rows {
            auto spec = JoinBuildSpec::Make(build_schema, {Column(0, "bk", LogicalType::kBigInt)},
                                            /*keep_null_keys=*/false, /*retain=*/{},
                                            /*null_equal=*/{null_equal});
            EXPECT_TRUE(spec.ok()) << spec.status().ToString();
            auto join = MakeJoin(
                SourceOf(probe_schema, {Int64s(pk), Int64s(pv)}),
                std::make_shared<JoinBuild>(*spec, SourceOf(build_schema, {Int64s(bk), Int64s(bw)}),
                                            nullptr, kind),
                {0}, /*prepares=*/true, BuildSide::kRight,
                residual ? std::vector<plan::ExprPtr>{above} : std::vector<plan::ExprPtr>{});
            EXPECT_NE(join, nullptr);
            ExecContext ctx = ContextOf(nullptr, batch_size);
            auto result = Drain(*join, ctx);
            EXPECT_TRUE(result.ok()) << result.status().ToString();
            return result.ok() ? RowsOf(**result) : Rows{};
          };
          const Rows marked = run(plan::JoinKind::kMark);
          ASSERT_EQ(marked.size(), probe_rows.size());
          Rows matched;
          Rows unmatched;
          for (const std::vector<std::string>& row : marked) {
            ASSERT_NE(row.at(2), "null");
            (row.at(2) == "true" ? matched : unmatched).push_back({row.at(0), row.at(1)});
          }
          EXPECT_EQ(matched, run(plan::JoinKind::kSemi));
          EXPECT_EQ(unmatched, run(plan::JoinKind::kAnti));
          EXPECT_EQ(marked, ReferenceOf(plan::JoinKind::kMark, probe_rows, build_rows, {0}, {0}, 2,
                                        residual ? holds : Residual(), {null_equal}));
        }
      }
    }
  }
}

// Through the physical planner, a mark join of either kind gives the nested-loop reference, every
// probe row once in part order with its mark (three-valued for a null-aware one, two-valued for
// the other): on a BIGINT or a VARCHAR key ('' is no NULL), over builds with unique keys, repeated
// keys, a NULL key now and then, NULL keys alone and no row at all, for batch sizes up to more rows
// than the probe has, on one thread and on four.
TEST_F(HashJoinPlanTest, AMarkJoinMatchesTheNestedLoopReference) {
  const auto pool = MakeThreadPool();
  const auto probe_table = MixedTable("p", 6, 7, ProbeKey);
  const Rows probe_rows = RowsOf(*probe_table);
  struct Build {
    std::string name;
    int64_t parts = 0;
    int64_t rows = 0;
    std::function<std::optional<int64_t>(int64_t)> key;
  };
  const std::vector<Build> builds = {
      {.name = "unique", .parts = 2, .rows = 6, .key = [](int64_t i) { return i; }},
      {.name = "repeated", .parts = 3, .rows = 5, .key = [](int64_t i) { return i % 4; }},
      {.name = "a NULL now and then",
       .parts = 2,
       .rows = 6,
       .key = [](int64_t i) -> std::optional<int64_t> {
         if (i % 4 == 3) {
           return std::nullopt;
         }
         return i;
       }},
      {.name = "NULLs alone",
       .parts = 1,
       .rows = 3,
       .key = [](int64_t /*i*/) -> std::optional<int64_t> { return std::nullopt; }},
      {.name = "no row", .parts = 1, .rows = 0, .key = [](int64_t i) { return i; }},
  };
  for (const Build& build : builds) {
    const auto build_table = MixedTable("b", build.parts, build.rows, build.key);
    const Rows build_rows = RowsOf(*build_table);
    for (const plan::JoinKind kind : {plan::JoinKind::kNullAwareMark, plan::JoinKind::kMark}) {
      for (const int column : {0, 1}) {
        const Rows expected = kind == plan::JoinKind::kMark
                                  ? ReferenceOf(kind, probe_rows, build_rows, {column}, {column}, 3)
                                  : ReferenceMark(probe_rows, build_rows, column, column);
        const auto plan = PlanOf(JoinOf(kind, ScanOf(probe_table, "p"), ScanOf(build_table, "b"),
                                        {MixedColumn("p", column)}, {MixedColumn("b", column)}),
                                 4);
        for (const bool parallel : {false, true}) {
          for (const int64_t batch_size : {1, 3, 64, 65536}) {
            SCOPED_TRACE(std::format("{}, build {}, key column {}, {} thread(s), batch size {}",
                                     plan::ToString(kind), build.name, column, parallel ? 4 : 1,
                                     batch_size));
            auto result = RunPlan(plan, ContextOf(parallel ? pool.get() : nullptr, batch_size));
            ASSERT_TRUE(result.ok()) << result.status().ToString();
            EXPECT_EQ(RowsOf(**result), expected);
          }
        }
      }
    }
  }
}

// A mark join of either kind keeps its probe batch's selection: a row that is not selected stays
// unselected and comes out of no window, and each selected row is marked by its own key, at any
// window size; the NULL key's mark is NULL in a null-aware mark join, FALSE in the other.
TEST_F(HashJoinTest, AMarkJoinKeepsItsProbesSelection) {
  const auto probe_schema = Int64Schema({"k", "pid"});
  const auto build_schema = Int64Schema({"bk", "bid"});
  const std::optional<int64_t> null;
  const auto probe = BatchOf(probe_schema, {Int64s({1, 3, null, 2, 5}), Int64s({0, 1, 2, 3, 4})});
  const auto selection = Bools({true, false, true, true, true});
  for (const plan::JoinKind kind : {plan::JoinKind::kNullAwareMark, plan::JoinKind::kMark}) {
    const std::string null_mark = kind == plan::JoinKind::kMark ? "false" : "null";
    for (const int64_t batch_size : {int64_t{1}, int64_t{2}, int64_t{64}}) {
      SCOPED_TRACE(std::format("{}, batch size {}", plan::ToString(kind), batch_size));
      auto join = MakeJoin(
          std::make_unique<ScriptedSource>(
              probe_schema, std::vector<Batch>{Batch{.data = probe, .selection = selection}}),
          DrainedBuild(kind, SourceOf(build_schema, {Int64s({1, 2}), Int64s({10, 20})}), {0}), {0},
          /*prepares=*/true);
      ASSERT_NE(join, nullptr);
      ExecContext ctx = ContextOf(nullptr, batch_size);
      auto result = Drain(*join, ctx);
      ASSERT_TRUE(result.ok()) << result.status().ToString();
      EXPECT_EQ(RowsOf(**result), (Rows{{"1", "0", "true"},
                                        {"null", "2", null_mark},
                                        {"2", "3", "true"},
                                        {"5", "4", "false"}}));
    }
  }
}

// The FULL join of `probe` and `build` (ADR 0037's OJ2): the left join's rows, then each build row
// that no probe row matched -- a NULL key never matches, so its row is one of them, except under a
// key `null_equal` marks -- with `probe_width` NULL cells first. Order is the operator's to choose;
// callers compare sorted rows.
Rows ReferenceFull(const Rows& probe, const Rows& build, const std::vector<int>& probe_keys,
                   const std::vector<int>& build_keys, std::size_t probe_width,
                   std::size_t build_width, const Residual& residual = {},
                   const std::vector<bool>& null_equal = {}) {
  Rows out = ReferenceOf(plan::JoinKind::kLeft, probe, build, probe_keys, build_keys, build_width,
                         residual, null_equal);
  for (const std::vector<std::string>& b : build) {
    const bool matched = std::ranges::any_of(probe, [&](const std::vector<std::string>& p) {
      return KeysMatch(p, b, probe_keys, build_keys, null_equal) &&
             (!residual || residual(p, b) == true);
    });
    if (!matched) {
      std::vector<std::string> row(probe_width, "null");
      row.insert(row.end(), b.begin(), b.end());
      out.push_back(std::move(row));
    }
  }
  return out;
}

// The candidate pairs the residuals of the joins below `node` met, summed (`pairs`).
int64_t PairsIn(const ProfileNode& node) {
  int64_t found = MetricOf(node, "pairs").value_or(0);
  for (const ProfileNode* child : node.children()) {
    found += PairsIn(*child);
  }
  return found;
}

TEST_F(HashJoinPlanTest, KeylessExistenceTestsAWitnessBeforeExpandingCandidateWindows) {
  const auto probe = MixedTable("p", 1, 256, [](int64_t) { return 10'000; });
  const auto build = MixedTable("b", 1, 256, [](int64_t i) { return i; });
  const auto outer = ColumnAt(0, LogicalType::kBigInt);
  const auto inner = ColumnAt(5, LogicalType::kBigInt);
  for (const auto kind : {plan::JoinKind::kSemi, plan::JoinKind::kAnti, plan::JoinKind::kMark}) {
    SCOPED_TRACE(plan::ToString(kind));
    MemoryBudget budget(1024 * 1024);
    const auto run = [&](const plan::ExprPtr& predicate, ProfileNode* profile) {
      const auto join = JoinOf(kind, ScanOf(probe, "p"), ScanOf(build, "b"), {}, {}, {predicate});
      return RunPlan(PlanOf(join, kind == plan::JoinKind::kMark ? 4U : 3U),
                     ContextOf(nullptr, 65'536, &budget), profile);
    };
    for (const bool has_match : {false, true}) {
      ProfileNode profile;
      const auto op = has_match ? plan::CompareOp::kLt : plan::CompareOp::kGt;
      const auto result = run(Comparison(op, inner, outer), &profile);
      ASSERT_TRUE(result.ok()) << result.status();
      const bool keeps =
          kind == plan::JoinKind::kMark || (kind == plan::JoinKind::kSemi) == has_match;
      EXPECT_EQ((*result)->num_rows(), keeps ? 256 : 0);
      EXPECT_EQ(PairsIn(profile), has_match ? 256 : 256 * 256);
    }
    // The first pair matches, but a later checked multiplication must still fail.
    const auto checked =
        run(Comparison(plan::CompareOp::kLt,
                       Times(inner, ConstantOf(std::numeric_limits<int64_t>::max())), outer),
            nullptr);
    EXPECT_FALSE(checked.ok());
    EXPECT_NE(checked.status().message().find("Overflow in multiplication"), std::string::npos);
  }
}

// A join without keys is a nested loop (ADR 0040): every build row is a candidate of every probe
// row, and the residuals alone decide which pairs match. Inner (building on either input), left
// and full joins over builds of no row, one row and fifteen, with no condition (a cross product),
// one inequality, and two residuals one of which is NULL now and then, against the nested-loop
// reference, in batches of 1, 3 and 64 rows, on one thread and on four.
TEST_F(HashJoinPlanTest, NestedLoopsMatchTheReference) {
  const auto pool = MakeThreadPool();
  const auto probe_table = MixedTable("p", 6, 7, ProbeKey);
  const Rows probe_rows = RowsOf(*probe_table);
  // Over a pair whose probe columns start at `p` and build columns at `b`: b.id * 3 >= p.id, then
  // b.s <> p.s (NULL when either is).
  const auto inequality = [](int p, int b) {
    return Comparison(plan::CompareOp::kGe,
                      Times(ColumnAt(b + 2, LogicalType::kBigInt), ConstantOf(3)),
                      ColumnAt(p + 2, LogicalType::kBigInt));
  };
  const auto both = [&](int p, int b) {
    return std::vector<plan::ExprPtr>{
        inequality(p, b),
        Comparison(plan::CompareOp::kNe, ColumnAt(b + 1, LogicalType::kVarchar),
                   ColumnAt(p + 1, LogicalType::kVarchar), LogicalType::kVarchar)};
  };
  const Residual holds_inequality = [](const std::vector<std::string>& p,
                                       const std::vector<std::string>& b) -> std::optional<bool> {
    return std::stoll(b[2]) * 3 >= std::stoll(p[2]);
  };
  const Residual holds_both = [](const std::vector<std::string>& p,
                                 const std::vector<std::string>& b) -> std::optional<bool> {
    if (std::stoll(b[2]) * 3 < std::stoll(p[2])) {
      return false;
    }
    if (p[1] == "null" || b[1] == "null") {
      return std::nullopt;
    }
    return p[1] != b[1];
  };
  const auto sorted = [](Rows rows) {
    std::ranges::sort(rows);
    return rows;
  };
  for (const auto& [parts, rows] : {std::pair<int64_t, int64_t>{1, 0}, {1, 1}, {3, 5}}) {
    const auto build_table =
        MixedTable("b", parts, rows, [](int64_t i) -> std::optional<int64_t> { return i % 4; });
    const Rows build_rows = RowsOf(*build_table);
    for (const int conditions : {0, 1, 2}) {
      Residual holds;
      if (conditions == 1) {
        holds = holds_inequality;
      } else if (conditions == 2) {
        holds = holds_both;
      }
      const auto residual_of = [&](int p, int b) {
        if (conditions == 0) {
          return std::vector<plan::ExprPtr>{};
        }
        return conditions == 1 ? std::vector<plan::ExprPtr>{inequality(p, b)} : both(p, b);
      };
      struct Case {
        std::string label;
        plan::LogicalNodePtr root;
        Rows expected;
        std::size_t width = 6;
      };
      std::vector<Case> cases;
      cases.push_back(Case{.label = "inner",
                           .root = JoinOf(plan::JoinKind::kInner, ScanOf(probe_table, "p"),
                                          ScanOf(build_table, "b"), {}, {}, residual_of(0, 3)),
                           .expected = ReferenceOf(plan::JoinKind::kInner, probe_rows, build_rows,
                                                   {}, {}, 3, holds)});
      // Building on its left input, the inner join's output is the build's columns first.
      Rows flipped;
      for (const std::vector<std::string>& row :
           ReferenceOf(plan::JoinKind::kInner, probe_rows, build_rows, {}, {}, 3, holds)) {
        std::vector<std::string> out(row.begin() + 3, row.end());
        out.insert(out.end(), row.begin(), row.begin() + 3);
        flipped.push_back(std::move(out));
      }
      cases.push_back(Case{.label = "inner building on its left input",
                           .root = JoinOf(ScanOf(probe_table, "p"), ScanOf(build_table, "b"), {},
                                          {}, BuildSide::kLeft, residual_of(3, 0)),
                           .expected = std::move(flipped)});
      cases.push_back(Case{.label = "left",
                           .root = JoinOf(plan::JoinKind::kLeft, ScanOf(probe_table, "p"),
                                          ScanOf(build_table, "b"), {}, {}, residual_of(0, 3)),
                           .expected = ReferenceOf(plan::JoinKind::kLeft, probe_rows, build_rows,
                                                   {}, {}, 3, holds)});
      cases.push_back(Case{.label = "full",
                           .root = JoinOf(plan::JoinKind::kFull, ScanOf(probe_table, "p"),
                                          ScanOf(build_table, "b"), {}, {}, residual_of(0, 3)),
                           .expected = ReferenceFull(probe_rows, build_rows, {}, {}, 3, 3, holds)});
      for (const auto kind :
           {plan::JoinKind::kSemi, plan::JoinKind::kAnti, plan::JoinKind::kMark}) {
        const auto expected = ReferenceOf(kind, probe_rows, build_rows, {}, {}, 3, holds);
        for (const auto side : {BuildSide::kRight, BuildSide::kLeft}) {
          if (side == BuildSide::kLeft && !plan::Traits(kind).may_build_left) {
            continue;
          }
          cases.push_back(Case{.label = std::format("{} building on its {}", plan::ToString(kind),
                                                    plan::ToString(side)),
                               .root = Node(plan::JoinNode{.kind = kind,
                                                           .left = ScanOf(probe_table, "p"),
                                                           .right = ScanOf(build_table, "b"),
                                                           .residual = residual_of(0, 3),
                                                           .build = side}),
                               .expected = expected,
                               .width = plan::Traits(kind).appends_mark ? 4U : 3U});
        }
      }
      for (const Case& c : cases) {
        const auto plan = PlanOf(c.root, c.width);
        const Rows expected = sorted(c.expected);
        if (conditions == 0 && rows > 0 && c.label == "inner") {
          EXPECT_EQ(expected.size(), probe_rows.size() * build_rows.size()) << "a cross product";
        }
        for (arrow::internal::Executor* executor : Executors(pool.get())) {
          for (const int64_t batch_size : {1, 3, 64}) {
            SCOPED_TRACE(std::format("{} over {} build rows, {} conditions, batch size {}{}",
                                     c.label, build_rows.size(), conditions, batch_size,
                                     executor == nullptr ? "" : ", four threads"));
            ProfileNode profile;
            auto result = RunPlan(plan, ContextOf(executor, batch_size), &profile);
            ASSERT_TRUE(result.ok()) << result.status().ToString();
            EXPECT_EQ(sorted(RowsOf(**result)), expected);
            if (conditions != 0 && c.label.starts_with("inner")) {
              // The residuals meet every pair: each probe row with each build row.
              EXPECT_EQ(PairsIn(profile), std::ssize(probe_rows) * std::ssize(build_rows));
            }
          }
        }
      }
    }
  }
}

Rows Sorted(Rows rows) {
  std::ranges::sort(rows);
  return rows;
}

TEST_F(HashJoinPlanTest, LeftBuildPrunesProbePartsDisjointOnEitherIntegerKey) {
  const auto left_schema =
      arrow::schema({arrow::field("lx", arrow::int32()), arrow::field("ly", arrow::int64())});
  const auto right_schema =
      arrow::schema({arrow::field("ry", arrow::int64()), arrow::field("rx", arrow::int32())});
  // The indexed pairs span [-3, 4] and [100, 200]. The retained (7, NULL) cannot widen either
  // interval. The two scans carry the keys in opposite orders.
  const auto left = std::make_shared<MemoryTable>(
      left_schema,
      arrow::RecordBatchVector{
          BatchOf(left_schema, {Int32s({-3, -3, 2}), Int64s({100, 100, 180})}),
          BatchOf(left_schema, {Int32s({4, std::nullopt, 7}), Int64s({200, 145, std::nullopt})})},
      /*split=*/true);
  const arrow::RecordBatchVector parts{
      BatchOf(right_schema, {Int64s({145}), Int32s({6})}),             // only x disjoint
      BatchOf(right_schema, {Int64s({99}), Int32s({2})}),              // only y disjoint
      BatchOf(right_schema, {Int64s({145}), Int32s({std::nullopt})}),  // all x NULL
      BatchOf(right_schema, {Int64s({100, 100}), Int32s({-3, -3})}),   // repeated lower endpoint
      BatchOf(right_schema, {Int64s({200}), Int32s({4})}),             // upper endpoint
      BatchOf(right_schema, {Int64s({200}), Int32s({-3})})};           // in range, no such pair
  for (const bool stats : {true, false}) {
    for (const bool null_equal : {false, true}) {
      SCOPED_TRACE(std::format("stats {}, NULL equal {}", stats, null_equal));
      const auto right = std::make_shared<MemoryTable>(right_schema, parts, /*split=*/true);
      right->set_stats(stats);
      const plan::JoinNode join{.kind = plan::JoinKind::kLeft,
                                .left = ScanOf(left, "l"),
                                .right = ScanOf(right, "r"),
                                .keys = {{.left = Column(0, "lx", LogicalType::kInteger),
                                          .right = Column(1, "rx", LogicalType::kInteger),
                                          .null_equal = null_equal},
                                         {.left = Column(1, "ly", LogicalType::kBigInt),
                                          .right = Column(0, "ry", LogicalType::kBigInt)}},
                                .build = BuildSide::kLeft};
      ProfileNode profile(true);
      const auto actual = RunPlan(PlanOf(Node(join), 4), ContextOf(nullptr), &profile);
      ASSERT_TRUE(actual.ok()) << actual.status();
      const auto expected = ReferenceOf(plan::JoinKind::kLeft, RowsOf(*left), RowsOf(*right),
                                        {0, 1}, {1, 0}, 2, {}, {null_equal, false});
      EXPECT_EQ(Sorted(RowsOf(**actual)), Sorted(expected));
      const bool prune = stats && !null_equal;
      EXPECT_EQ(right->scanned_parts(),
                prune ? (std::vector<int64_t>{3, 4, 5}) : (std::vector<int64_t>{0, 1, 2, 3, 4, 5}));
      EXPECT_EQ(right->filtered_scans(), 0);
      ASSERT_FALSE(profile.children().empty());
      ASSERT_FALSE(profile.children()[0]->children().empty());
      const auto& scan = *profile.children()[0]->children()[0];
      ASSERT_EQ(scan.name(), "Scan");
      EXPECT_EQ(MetricOf(scan, "key_pruned").value_or(0), prune ? 3 : 0);
      EXPECT_EQ(HasChoice(scan, "scan_candidate", "part_skip_only"), !null_equal);
      if (!null_equal) {
        EXPECT_TRUE(scan.detail().ends_with(", part skip candidate on rx or ry")) << scan.detail();
      }
    }
  }
}

TEST_F(HashJoinPlanTest, LeftJoinKeepsDisjointProbePartsWhenBuildingRight) {
  const auto left = KeyTable("l", 3, 2, [](int64_t i) { return i; });
  const auto right = KeyTable("r", 1, 2, [](int64_t i) { return i; });
  const auto join =
      JoinOf(plan::JoinKind::kLeft, ScanOf(left, "l"), ScanOf(right, "r"),
             {Column(0, "lk", LogicalType::kBigInt), Column(1, "lid", LogicalType::kBigInt)},
             {Column(0, "rk", LogicalType::kBigInt), Column(1, "rid", LogicalType::kBigInt)});
  ProfileNode profile(true);
  const auto actual = RunPlan(PlanOf(join, 4), ContextOf(nullptr), &profile);
  ASSERT_TRUE(actual.ok()) << actual.status();
  EXPECT_EQ(RowsOf(**actual),
            ReferenceOf(plan::JoinKind::kLeft, RowsOf(*left), RowsOf(*right), {0, 1}, {0, 1}, 2));
  EXPECT_EQ(left->scanned_parts(), (std::vector<int64_t>{0, 1, 2}));
  EXPECT_FALSE(HasChoiceIn(profile, "scan_candidate", "part_skip_only"));
}

TEST_F(HashJoinTest, PreservedLeftBuildKeepsMatchesAndPadsItsUnmatchedRows) {
  const auto pool = MakeThreadPool();
  const auto unique = KeyTable("u", 3, 5, [](int64_t i) -> std::optional<int64_t> {
    return i == 2 ? std::nullopt : std::optional(i);
  });
  const auto repeated = KeyTable("l", 3, 5, [](int64_t i) -> std::optional<int64_t> {
    return i % 7 == 2 ? std::nullopt : std::optional(i % 5);
  });
  const auto right = KeyTable("r", 8, 7, [](int64_t i) -> std::optional<int64_t> {
    return i % 9 == 0 ? std::nullopt : std::optional(i % 8);
  });
  const auto all_null =
      KeyTable("n", 2, 5, [](int64_t) -> std::optional<int64_t> { return std::nullopt; });
  const auto no_rows = [](const plan::LogicalNodePtr& input) {
    return Node(
        plan::FilterNode{.input = input, .predicates = {{.kind = plan::Predicate::Kind::kFalse}}});
  };
  const auto left_key = Column(0, "lk", LogicalType::kBigInt);
  const auto right_key = Column(0, "rk", LogicalType::kBigInt);
  const auto left_id = ColumnAt(1, LogicalType::kBigInt);
  const std::vector<plan::ExprPtr> residuals = {
      Condition(plan::CompareOp::kLt, 9, left_id),
      Comparison(plan::CompareOp::kLt, left_id, ColumnAt(3, LogicalType::kBigInt))};
  for (const auto& left : {unique, repeated, all_null}) {
    for (const bool null_equal : {false, true}) {
      for (const bool with_residual : {false, true}) {
        for (const int empty_side : {-1, 0, 1}) {
          SCOPED_TRACE(std::format("NULL equal {}, residual {}, empty side {}", null_equal,
                                   with_residual, empty_side));
          auto left_scan = ScanOf(left, "l");
          auto right_scan = ScanOf(right, "r");
          plan::JoinNode join{
              .kind = plan::JoinKind::kLeft,
              .left = empty_side == 0 ? no_rows(left_scan) : left_scan,
              .right = empty_side == 1 ? no_rows(right_scan) : right_scan,
              .keys = {{.left = left_key, .right = right_key, .null_equal = null_equal}},
              .residual = with_residual ? residuals : std::vector<plan::ExprPtr>{},
              .build = BuildSide::kLeft};
          const auto plan = PlanOf(Node(join), 4);
          join.build = BuildSide::kRight;
          const auto reference = RunPlan(PlanOf(Node(join), 4), ContextOf(nullptr, 3));
          ASSERT_TRUE(reference.ok()) << reference.status();
          const auto serial = RunPlan(plan, ContextOf(nullptr, 3));
          ASSERT_TRUE(serial.ok()) << serial.status();
          EXPECT_EQ(Sorted(RowsOf(**serial)), Sorted(RowsOf(**reference)));
          ProfileNode profile;
          const auto parallel = RunPlan(plan, ContextOf(pool.get(), 3), &profile);
          ASSERT_TRUE(parallel.ok()) << parallel.status();
          EXPECT_TRUE((*parallel)->Equals(**serial));
          EXPECT_EQ(profile.name(), "RightJoin");
          EXPECT_TRUE(profile.detail().contains("Join LEFT build=left"));
        }
      }
    }
  }

  const auto sorted =
      Node(plan::SortNode{.input = ScanOf(right, "r"), .keys = {{.column = right_key}}});
  const plan::JoinNode join{.kind = plan::JoinKind::kLeft,
                            .left = ScanOf(repeated, "l"),
                            .right = sorted,
                            .keys = {{.left = left_key, .right = right_key}},
                            .build = BuildSide::kLeft};
  ProfileNode profile(true);
  const auto fallback = RunPlan(PlanOf(Node(join), 4), ContextOf(pool.get(), 3), &profile);
  ASSERT_TRUE(fallback.ok()) << fallback.status();
  EXPECT_TRUE(HasChoice(profile, "build_right", "no_probe_pipeline"));
  EXPECT_EQ(profile.name(), "PartUnion");
  const auto children = profile.children();
  ASSERT_FALSE(children.empty());
  EXPECT_TRUE(children.front()->detail().contains("Join LEFT build=right"))
      << children.front()->detail();
  auto right_build = join;
  right_build.build = BuildSide::kRight;
  const auto reference = RunPlan(PlanOf(Node(right_build), 4), ContextOf(nullptr, 3));
  ASSERT_TRUE(reference.ok()) << reference.status();
  EXPECT_TRUE((*fallback)->Equals(**reference));

  auto keyless = join;
  keyless.right = ScanOf(right, "r");
  keyless.keys.clear();
  ProfileNode keyless_profile(true);
  const auto nested_loop =
      RunPlan(PlanOf(Node(keyless), 4), ContextOf(nullptr, 3), &keyless_profile);
  ASSERT_TRUE(nested_loop.ok()) << nested_loop.status();
  EXPECT_TRUE(HasChoice(keyless_profile, "build_right", "keyless_left"));
  EXPECT_EQ((*nested_loop)->num_rows(), 15 * 56);
  EXPECT_EQ(keyless_profile.name(), "PartUnion");
}

TEST_F(HashJoinTest, SerialPreservedBuildEmitsTheEntireNullKeyTail) {
  const auto schema = arrow::schema(
      {arrow::field("k", arrow::int64(), false), arrow::field("v", arrow::int64(), false)});
  const auto key = Column(0, "k", LogicalType::kBigInt);
  const auto spec = SpecOf(schema, {key}, /*keep_null_keys=*/true, {true, false});
  auto build = std::make_shared<JoinBuild>(
      spec, SourceOf(schema, {Int64s({std::nullopt, std::nullopt}), Int64s({1, 2})}), nullptr,
      plan::JoinKind::kLeft);
  auto join = MakeJoin(SourceOf(schema, {Int64s({1}), Int64s({3})}), std::move(build), {0},
                       /*prepares=*/true, BuildSide::kLeft);
  ASSERT_NE(join, nullptr);
  const auto result = Drain(*join, ContextOf(nullptr, 1));
  ASSERT_TRUE(result.ok()) << result.status();
  EXPECT_TRUE((*result)->schema()->field(0)->nullable());
  EXPECT_TRUE((*result)->schema()->field(1)->nullable());
  EXPECT_TRUE((*result)->ValidateFull().ok());
  EXPECT_EQ(RowsOf(**result),
            (Rows{{"null", "null", "null", "null"}, {"null", "null", "null", "null"}}));
}

TEST_F(HashJoinTest, SerialPreservedBuildChargesTheUnmatchedBatchAndReleasesItOnClose) {
  const auto schema = Int64Schema({"k"});
  const auto spec = SpecOf(schema, {Column(0, "k", LogicalType::kBigInt)}, /*keep_null_keys=*/true);
  MemoryBudget budget(std::nullopt);
  auto build = std::make_shared<JoinBuild>(spec, SourceOf(schema, {Int64s({1, 2, 3, 4})}), nullptr,
                                           plan::JoinKind::kLeft);
  auto join = MakeJoin(std::make_unique<ScriptedSource>(schema, std::vector<Batch>{}),
                       std::move(build), {0}, /*prepares=*/true, BuildSide::kLeft);
  ASSERT_NE(join, nullptr);
  std::vector<int64_t> bytes;
  for (const int64_t size : {1, 4, 1}) {
    auto ctx = ContextOf(nullptr, size);
    ctx.budget = &budget;  // Count the join's own storage independently of Arrow buffers.
    ASSERT_TRUE(join->Open(ctx).ok());
    const auto batch = join->Next();
    ASSERT_TRUE(batch.ok()) << batch.status();
    EXPECT_EQ(batch->selected_rows(), size);
    bytes.push_back(budget.bytes_allocated());
    ASSERT_TRUE(join->Close().ok());
    EXPECT_EQ(budget.bytes_allocated(), 0);
  }
  EXPECT_EQ(bytes[1] - bytes[0], 3 * static_cast<int64_t>(sizeof(JoinRowRef)));
  EXPECT_EQ(bytes.front(), bytes.back());
}

TEST_F(HashJoinTest, SerialPreservedBuildSplitsDuplicateMatchesAndEmitsItsTail) {
  const auto schema = Int64Schema({"k", "v"});
  const auto key = Column(0, "k", LogicalType::kBigInt);
  const auto spec = SpecOf(schema, {key}, /*keep_null_keys=*/true);
  const std::optional<int64_t> null;
  auto build = std::make_shared<JoinBuild>(
      spec, SourceOf(schema, {Int64s({1, 1, 1, 2, null}), Int64s({1, 2, 3, 4, 5})}), nullptr,
      plan::JoinKind::kLeft);
  auto probe = std::make_unique<ScriptedSource>(
      schema, std::vector<Batch>{{.data = BatchOf(schema, {Int64s({1, 99}), Int64s({3, 9})})},
                                 {.data = BatchOf(schema, {Int64s({1, 2}), Int64s({4, 4})})}});
  auto join = MakeJoin(std::move(probe), std::move(build), {0}, /*prepares=*/true, BuildSide::kLeft,
                       {Comparison(plan::CompareOp::kLt, ColumnAt(1, LogicalType::kBigInt),
                                   ColumnAt(3, LogicalType::kBigInt))});
  ASSERT_NE(join, nullptr);
  const auto result = Drain(*join, ContextOf(nullptr, 1));
  ASSERT_TRUE(result.ok()) << result.status();
  EXPECT_EQ(Sorted(RowsOf(**result)), (Rows{{"1", "1", "1", "3"},
                                            {"1", "1", "1", "4"},
                                            {"1", "2", "1", "3"},
                                            {"1", "2", "1", "4"},
                                            {"1", "3", "1", "4"},
                                            {"2", "4", "null", "null"},
                                            {"null", "5", "null", "null"}}));
}

// A FULL join on a serial probe that prepares its own build makes its own marks and emits the
// build rows no probe row matched once its input ends: the reference's rows, over unique build
// keys (the 1:1 window path) and repeated ones, NULL keys on both sides, with and without a
// residual, over an empty build and an empty probe, at one row a batch and seven. Its output's
// fields are all nullable: either side's unmatched rows are padded.
TEST_F(HashJoinTest, AFullJoinEmitsItsUnmatchedBuildRowsAfterItsProbe) {
  const auto probe_schema = arrow::schema(
      {arrow::field("k", arrow::int64(), false), arrow::field("pid", arrow::int64(), false)});
  const auto build_schema = arrow::schema(
      {arrow::field("bk", arrow::int64(), true), arrow::field("bid", arrow::int64(), false)});
  const std::optional<int64_t> null;
  struct Case {
    std::string_view name;
    std::vector<std::optional<int64_t>> probe_keys;
    std::vector<std::optional<int64_t>> build_keys;
  };
  const std::vector<Case> cases = {
      {.name = "unique", .probe_keys = {1, 2, 3, 3, 9}, .build_keys = {3, 1, 4, 7}},
      {.name = "repeated", .probe_keys = {1, 2, 3, 3, 9}, .build_keys = {3, 1, 3, 4, 1}},
      {.name = "NULL keys", .probe_keys = {1, 5, 3, 3, 9}, .build_keys = {null, 3, null, 5, 8}},
      {.name = "empty build", .probe_keys = {1, 2, 3}, .build_keys = {}},
      {.name = "empty probe", .probe_keys = {}, .build_keys = {2, null, 2}},
  };
  // bid < 102 (the build's second column, the join's fourth)
  const plan::ExprPtr residual =
      Condition(plan::CompareOp::kLt, 102, ColumnAt(3, LogicalType::kBigInt));
  const Residual holds = [](const std::vector<std::string>&, const std::vector<std::string>& b) {
    return std::optional<bool>(std::stoll(b[1]) < 102);
  };
  for (const Case& c : cases) {
    for (const bool with_residual : {false, true}) {
      for (const int64_t batch_size : {1, 7}) {
        SCOPED_TRACE(
            std::format("{}{} batch {}", c.name, with_residual ? " residual" : "", batch_size));
        std::vector<std::optional<int64_t>> pids;
        pids.reserve(c.probe_keys.size());
        for (std::size_t i = 0; i < c.probe_keys.size(); ++i) {
          pids.emplace_back(static_cast<int64_t>(i));
        }
        std::vector<std::optional<int64_t>> bids;
        bids.reserve(c.build_keys.size());
        for (std::size_t i = 0; i < c.build_keys.size(); ++i) {
          bids.emplace_back(100 + static_cast<int64_t>(i));
        }
        const arrow::ArrayVector probe = {Int64s(c.probe_keys), Int64s(pids)};
        const arrow::ArrayVector build = {Int64s(c.build_keys), Int64s(bids)};
        const Rows expected = ReferenceFull(RowsOf(BatchOf(probe_schema, probe)),
                                            RowsOf(BatchOf(build_schema, build)), {0}, {0}, 2, 2,
                                            with_residual ? holds : Residual{});
        auto join = MakeJoin(
            SourceOf(probe_schema, probe),
            DrainedBuild(plan::JoinKind::kFull, SourceOf(build_schema, build), {0}), {0},
            /*prepares=*/true, BuildSide::kRight,
            with_residual ? std::vector<plan::ExprPtr>{residual} : std::vector<plan::ExprPtr>{});
        ASSERT_NE(join, nullptr);
        for (const std::shared_ptr<arrow::Field>& field : join->output_schema()->fields()) {
          EXPECT_TRUE(field->nullable()) << field->name();
        }
        // Drained twice: a re-run makes its marks afresh and emits its tail from the first row.
        for (int run = 0; run < 2; ++run) {
          ExecContext ctx = ContextOf(nullptr, batch_size);
          auto result = Drain(*join, ctx);
          ASSERT_TRUE(result.ok()) << result.status().ToString();
          EXPECT_EQ(Sorted(RowsOf(**result)), Sorted(expected)) << "run " << run;
        }
      }
    }
  }
  // Closed in the middle of its tail, then run again: Close releases the build it prepared, and
  // the next run emits every unmatched build row again.
  const arrow::ArrayVector probe = {Int64s({1, 2}), Int64s({0, 1})};
  const arrow::ArrayVector build = {Int64s({7, null, 8, 1}), Int64s({100, 101, 102, 103})};
  const Rows expected = ReferenceFull(RowsOf(BatchOf(probe_schema, probe)),
                                      RowsOf(BatchOf(build_schema, build)), {0}, {0}, 2, 2);
  const auto drained = DrainedBuild(plan::JoinKind::kFull, SourceOf(build_schema, build), {0});
  auto join = MakeJoin(SourceOf(probe_schema, probe), drained, {0}, /*prepares=*/true);
  ASSERT_NE(join, nullptr);
  ExecContext ctx = ContextOf(nullptr, /*batch_size=*/1);
  ASSERT_TRUE(join->Open(ctx).ok());
  int64_t tail_rows = 0;
  while (tail_rows == 0) {  // the probe's two rows, then the first tail row
    auto batch = join->Next();
    ASSERT_TRUE(batch.ok()) << batch.status().ToString();
    ASSERT_FALSE(batch->end());
    tail_rows += RowsOf(batch->data).front()[1] == "null" ? 1 : 0;
  }
  EXPECT_TRUE(join->Close().ok());
  EXPECT_EQ(drained->table(), nullptr) << "Close released the build mid-tail";
  auto again = Drain(*join, ctx);
  ASSERT_TRUE(again.ok()) << again.status().ToString();
  EXPECT_EQ(Sorted(RowsOf(**again)), Sorted(expected));
}

// A streaming LIMIT can finish in the middle of its second batch. A LIMIT on a count still
// needs the entire join, so the two-worker probe can use both batches of each group wave.
void CheckLimitedGroupedProbe(const plan::LogicalPlan& plan, ExecContext ctx,
                              const arrow::Table& reference) {
  const auto project = Node(
      plan::ProjectNode{.input = plan.root, .columns = {Column(1, "pid", LogicalType::kBigInt)}});
  const auto limited =
      PlanOf(Node(plan::LimitNode{.input = project, .limit = 900, .offset = 150}), 1);
  ProfileNode bounded;
  const auto rows = RunPlan(limited, ctx, &bounded);
  ASSERT_TRUE(rows.ok()) << rows.status();
  const auto expected = reference.Slice(150, 900)->SelectColumns({1});
  ASSERT_TRUE(expected.ok()) << expected.status();
  EXPECT_TRUE((*rows)->Equals(**expected));
  const auto* join = bounded.Child(0)->Child(0);
  ASSERT_EQ(join->name(), "HashJoin");
  ASSERT_EQ(join->batches(), 2);
  EXPECT_EQ(join->children().at(0)->batches(), join->batches());

  const auto count = Node(plan::AggregateNode{
      .input = plan.root,
      .aggregates = {
          {.kind = plan::AggKind::kCountStar, .arg = {}, .type = LogicalType::kBigInt}}});
  ProfileNode blocking;
  ctx.threads = 2;
  const auto total =
      RunPlan(PlanOf(Node(plan::LimitNode{.input = count, .limit = 1}), 1), ctx, &blocking);
  ASSERT_TRUE(total.ok()) << total.status();
  EXPECT_EQ(testing::SingleInt64(**total), reference.num_rows());
  const auto* counted_join = blocking.Child(0)->Child(0);
  ASSERT_EQ(counted_join->name(), "HashJoin");
  EXPECT_GT(MetricOf(*counted_join, "parallel_probe_batches").value_or(0), 1);
}

void CheckFullJoinCountsOverGroupedBatches(arrow::internal::ThreadPool* pool,
                                           const std::shared_ptr<MemoryTable>& probe,
                                           const std::shared_ptr<MemoryTable>& build) {
  plan::Catalog catalog;
  ASSERT_TRUE(catalog.Register("probe", probe).ok());
  ASSERT_TRUE(catalog.Register("build", build).ok());
  constexpr std::string_view kSums =
      "SELECT SUM(CASE WHEN pk IS NULL AND bk IS NULL THEN 1 ELSE 0 END), "
      "SUM(CASE WHEN pk IS NOT NULL AND bk IS NULL THEN 1 ELSE 0 END), "
      "SUM(CASE WHEN pk IS NULL AND bk IS NOT NULL THEN 1 ELSE 0 END), "
      "SUM(CASE WHEN pk IS NOT NULL AND bk IS NOT NULL THEN 1 ELSE 0 END)";
  // The probe keys are at most 40, so the build-only bucket is nonzero.
  constexpr std::string_view kFrom =
      " FROM (SELECT pk, pid FROM probe GROUP BY pid, pk) p FULL JOIN build b ON p.pk = b.bk";
  const auto run = [&](std::string_view extra, const ExecContext& ctx,
                       ProfileNode& profile) -> arrow::Result<std::shared_ptr<arrow::Table>> {
    const auto parsed = sql::Parse(std::format("{}{}{}", kSums, extra, kFrom));
    if (!parsed) {
      return arrow::Status::Invalid("failed to parse full join count fixture");
    }
    ARROW_ASSIGN_OR_RAISE(const auto optimized, plan::BindAndOptimize(*parsed, catalog));
    return RunPlan(optimized, ctx, &profile);
  };
  ProfileNode reference_profile;
  const auto reference = run(", COUNT(*)", ContextOf(nullptr, 2048), reference_profile);
  ASSERT_TRUE(reference.ok()) << reference.status();
  EXPECT_EQ(reference_profile.name(), "ScalarAggregate");
  std::atomic<bool> used = false;
  auto ctx = ContextOf(pool, 2048);
  ctx.ready_probe_used = &used;
  ProfileNode profile(true);
  const auto actual = run("", ctx, profile);
  ASSERT_TRUE(actual.ok()) << actual.status();
  EXPECT_EQ(profile.name(), "FullJoinCounts");
  EXPECT_TRUE(used.load());
  testing::ExpectRuntimeChoice(profile, "ready_probes", "dispatch", plan::TraceOutcome::kApplied,
                               {{"min_rows", 512}});
  EXPECT_GT(MetricOf(profile, "parallel_probe_batches").value_or(0), 1);
  for (int i = 0; i < (*actual)->num_columns(); ++i) {
    EXPECT_TRUE((*actual)->column(i)->Equals((*reference)->column(i)));
  }
}

// A grouped probe supplies finished batches in group order. Exercise lookup, output gathering,
// repeated marks on the same build row and the unmatched tail, then close a partially consumed
// join and reuse it. The same executor used for the scan-backed FULL join drives this case.
void CheckFullJoinOverGroupedBatches(arrow::internal::ThreadPool* pool) {
  const auto probe_key = [](int64_t i) -> std::optional<int64_t> {
    if (i % 11 == 0) {
      return std::nullopt;
    }
    return i % 41;
  };
  const auto probe = KeyTable("p", 4, 6144, probe_key);
  const auto build = KeyTable("b", 3, 15, [](int64_t i) -> std::optional<int64_t> {
    if (i == 0) {
      return std::nullopt;
    }
    return i + 3;
  });
  const auto pk = Column(0, "pk", LogicalType::kBigInt);
  const auto pid = Column(1, "pid", LogicalType::kBigInt);
  const auto bk = Column(0, "bk", LogicalType::kBigInt);
  const auto plan_for = [&](const std::shared_ptr<MemoryTable>& probe_table) {
    const auto grouped = Node(plan::GroupAggregateNode{
        .input = ScanOf(probe_table, "p"), .keys = {pid, pk}, .aggregates = {}});
    const auto projected =
        Node(plan::ProjectNode{.input = grouped,
                               .columns = {Column(1, "pk", LogicalType::kBigInt),
                                           Column(0, "pid", LogicalType::kBigInt)}});
    return PlanOf(JoinOf(plan::JoinKind::kFull, projected, ScanOf(build, "b"), {pk}, {bk}), 4);
  };
  const auto plan = plan_for(probe);
  const Rows expected = Sorted(ReferenceFull(RowsOf(*probe), RowsOf(*build), {0}, {0}, 2, 2, {}));
  ProfileNode serial_profile;
  const auto serial = RunPlan(plan, ContextOf(nullptr, 2048), &serial_profile);
  ASSERT_TRUE(serial.ok()) << serial.status().ToString();
  EXPECT_EQ(Sorted(RowsOf(**serial)), expected);
  EXPECT_EQ(MetricOf(serial_profile, "parallel_probe_batches").value_or(0), 0);
  EXPECT_FALSE(MetricOf(serial_profile, "ready_probe_wait").has_value());
  EXPECT_TRUE(MetricOf(serial_profile, "emit_wall").has_value());

  MemoryBudget budget(64 * 1024 * 1024);
  ExecContext ctx = ContextOf(pool, 2048, &budget);
  {
    ProfileNode without_retry;
    const auto result = RunPlan(plan, ctx, &without_retry);
    ASSERT_TRUE(result.ok()) << result.status().ToString();
    EXPECT_TRUE((*result)->Equals(**serial));
    EXPECT_EQ(MetricOf(without_retry, "parallel_probe_batches").value_or(0), 0);
  }
  std::atomic<bool> used = false;
  ctx.ready_probe_used = &used;
  ASSERT_NO_FATAL_FAILURE(CheckLimitedGroupedProbe(plan, ctx, **serial));
  used = false;
  const auto small = KeyTable("p", 4, 64, probe_key);
  {
    ProfileNode tiny_batches;
    const auto result = RunPlan(plan_for(small), ctx, &tiny_batches);
    ASSERT_TRUE(result.ok()) << result.status();
    EXPECT_EQ(Sorted(RowsOf(**result)),
              Sorted(ReferenceFull(RowsOf(*small), RowsOf(*build), {0}, {0}, 2, 2, {})));
    EXPECT_FALSE(used.load());
    EXPECT_EQ(MetricOf(tiny_batches, "parallel_probe_batches").value_or(0), 0);
  }
  ProfileNode profile;
  auto op = BuildPhysicalPlan(plan, &profile);
  ASSERT_TRUE(op.ok()) << op.status().ToString();
  ASSERT_TRUE((*op)->Open(ctx).ok());
  while (MetricOf(profile, "parallel_probe_batches").value_or(0) == 0) {
    const auto batch = (*op)->Next();
    ASSERT_TRUE(batch.ok()) << batch.status().ToString();
    ASSERT_FALSE(batch->end());
  }
  ASSERT_TRUE((*op)->Close().ok());
  EXPECT_TRUE(used.load());
  EXPECT_EQ(budget.bytes_allocated(), 0);
  const auto parallel = Drain(**op, ctx);
  ASSERT_TRUE(parallel.ok()) << parallel.status().ToString();
  EXPECT_TRUE((*parallel)->Equals(**serial));
  EXPECT_GT(MetricOf(profile, "parallel_probe_batches").value_or(0), 1);
  EXPECT_TRUE(MetricOf(profile, "ready_probe_wait").has_value());
  ASSERT_NO_FATAL_FAILURE(CheckFullJoinCountsOverGroupedBatches(pool, probe, build));
}

// Four 64K chunks enable direct window output. Each of the 64 partitions counts from 1
// to 4096. The even build keys match half the counts and leave 2049 rows for the tail.
void CheckFullJoinOverWindowBatches(arrow::internal::ThreadPool* pool) {
  constexpr int64_t kRows = int64_t{4} * 65'536;
  constexpr int64_t kBatch = 1024;
  const auto probe = KeyTable("p", 1, kRows, [](int64_t i) { return i % 64; });
  const auto build = KeyTable("b", 1, 4097, [](int64_t i) { return 2 * (i + 1); });
  const plan::WindowCall count{.aggregate = plan::AggKind::kCountStar,
                               .partition_by = {Column(0, "pk", LogicalType::kBigInt)},
                               .order_by = {{.column = Column(1, "pid", LogicalType::kBigInt)}},
                               .frame = plan::WindowCall::Frame::kRowsPrefix,
                               .frame_omitted = false,
                               .name = "n"};
  const auto window = Node(plan::WindowNode{.input = ScanOf(probe, "p"), .calls = {count}});
  const auto join =
      JoinOf(plan::JoinKind::kFull, window, ScanOf(build, "b"),
             {Column(2, "n", LogicalType::kBigInt)}, {Column(0, "bk", LogicalType::kBigInt)});
  const auto plan = PlanOf(join, 5);
  const auto serial = RunPlan(plan, ContextOf(nullptr, kBatch));
  ASSERT_TRUE(serial.ok()) << serial.status();
  ASSERT_EQ((*serial)->num_rows(), kRows + 2049);

  std::atomic<bool> used = false;
  auto ctx = ContextOf(pool, kBatch);
  ctx.ready_probe_used = &used;
  ProfileNode profile;
  const auto parallel = RunPlan(plan, ctx, &profile);
  ASSERT_TRUE(parallel.ok()) << parallel.status();
  EXPECT_EQ(MetricOf(*profile.Child(0), "direct_prefix_columns"), 1);
  EXPECT_GT(MetricOf(profile, "parallel_probe_batches").value_or(0), 1);
  EXPECT_GT(MetricOf(profile, "parallel_emit_batches").value_or(0), 1);
  EXPECT_TRUE((*parallel)->Equals(**serial));
}

// One probe batch cannot dispatch ready probes. Only the tail can set the retry flag.
void CheckFullJoinTail(arrow::internal::ThreadPool* pool) {
  constexpr int64_t kBatch = 512;
  constexpr int64_t kPart = kBatch + 3;
  const auto table = KeyTable("b", 3, kPart, [](int64_t i) -> std::optional<int64_t> {
    if (i % kPart == 0) {
      return std::nullopt;
    }
    return i;
  });
  const auto build = ScanBuild(plan::JoinKind::kFull, table, {0});
  std::vector<std::optional<int64_t>> keys(kBatch);
  std::ranges::iota(keys, int64_t{0});
  auto join = MakeJoin(SourceOf(Int64Schema({"p"}), {Int64s(keys)}), build, {0},
                       /*prepares=*/true);
  ASSERT_NE(join, nullptr);
  const auto serial = Batches(*join, ContextOf(nullptr, kBatch));
  ASSERT_TRUE(serial.ok()) << serial.status();
  // Matches 1..511 leave two full keyed batches and seven more rows before the NULL keys.
  ASSERT_GT(serial->size(), 4U);
  EXPECT_EQ(serial->at(3).data->num_rows(), 7);
  EXPECT_EQ(serial->back().data->column(1)->null_count(), serial->back().data->num_rows());

  constexpr int64_t kLimit = int64_t{64} * 1024 * 1024;
  MemoryBudget budget(kLimit);
  std::atomic<bool> used = false;
  auto ctx = ContextOf(pool, kBatch, &budget);
  const auto check = [&](bool parallel) {
    ProfileNode profile;
    join->set_profile(&profile);
    used = false;
    const auto actual = Batches(*join, ctx);
    join->set_profile(nullptr);
    ASSERT_TRUE(actual.ok()) << actual.status();
    ASSERT_EQ(actual->size(), serial->size());
    for (std::size_t i = 0; i < serial->size(); ++i) {
      EXPECT_TRUE(actual->at(i).data->Equals(*serial->at(i).data)) << i;
    }
    EXPECT_EQ(used.load(), parallel);
    EXPECT_TRUE(MetricOf(profile, "emit_wall").has_value());
    EXPECT_EQ(MetricOf(profile, "parallel_emit_batches").value_or(0), parallel ? 3 : 0);
    EXPECT_EQ(MetricOf(profile, "emitted"), (3 * kPart) - (kBatch - 1));
  };
  ASSERT_NO_FATAL_FAILURE(check(false));  // no retry boundary
  ctx.ready_probe_used = &used;
  ProfileNode early;
  join->set_profile(&early);
  ASSERT_TRUE(join->Open(ctx).ok());
  while (MetricOf(early, "parallel_emit_batches").value_or(0) == 0) {
    const auto batch = join->Next();
    ASSERT_TRUE(batch.ok()) << batch.status();
    ASSERT_FALSE(batch->end());
  }
  ASSERT_TRUE(join->Close().ok());
  EXPECT_EQ(build->table(), nullptr);
  EXPECT_EQ(budget.bytes_allocated(), 0);
  ASSERT_NO_FATAL_FAILURE(check(true));  // reopen after stopping mid-tail
  MemoryReservation pressure;
  pressure.Reset(&budget);
  ASSERT_TRUE(pressure.Resize((kLimit / 2) + 1).ok());
  ASSERT_NO_FATAL_FAILURE(check(false));
  pressure.Release();
  join->SetMayStopEarly();
  ASSERT_NO_FATAL_FAILURE(check(false));
  EXPECT_EQ(budget.bytes_allocated(), 0);

  // With two slots the fourth submission refills after taking the second result. An OOM
  // drops that result, so the serial cursor must resume at the second batch, not the third.
  ASSERT_TRUE(build->Prepare(ctx).ok());
  ASSERT_TRUE(build->PrepareMarks(ctx).ok());
  testing::RefusingExecutor refuse(pool, 3, arrow::Status::OutOfMemory("gather refill"));
  ctx.executor = &refuse;
  ctx.threads = 2;
  ProfileNode fallback;
  BuildRowEmitter expected(table->schema(), 0, true);
  BuildRowEmitter resumed(table->schema(), 0, true);
  ASSERT_TRUE(resumed.StartGather(build, ctx, &fallback).ok());
  while (true) {
    auto want = expected.Next(*build, kBatch, ctx.pool, nullptr);
    auto got = resumed.Next(*build, kBatch, ctx.pool, &fallback);
    ASSERT_TRUE(want.ok()) << want.status();
    ASSERT_TRUE(got.ok()) << got.status();
    const auto& serial_batch = *want;
    const auto& resumed_batch = *got;
    if (!serial_batch.has_value() || !resumed_batch.has_value()) {
      EXPECT_EQ(serial_batch.has_value(), resumed_batch.has_value());
      break;
    }
    EXPECT_TRUE(serial_batch->data->Equals(*resumed_batch->data));
  }
  EXPECT_EQ(MetricOf(fallback, "parallel_emit_batches"), 1);
  build->Release();
  EXPECT_EQ(budget.bytes_allocated(), 0);
}

// A left join returns an entire ready wave to the next left join in probe order.
void CheckGroupedLeftJoinChain(arrow::internal::ThreadPool* pool) {
  const auto probe = KeyTable("p", 4, 6144, [](int64_t row) -> std::optional<int64_t> {
    return row % 11 == 0 ? std::nullopt : std::optional(row % 41);
  });
  const auto web = KeyTable("w", 2, 12, [](int64_t row) -> std::optional<int64_t> {
    return row == 0 ? std::nullopt : std::optional(row * 2);
  });
  const auto catalog = KeyTable("c", 2, 12, [](int64_t row) { return (row * 2) + 1; });
  const auto key = Column(0, "k", LogicalType::kBigInt);
  const auto row = Column(1, "id", LogicalType::kBigInt);
  const auto grouped =
      Node(plan::GroupAggregateNode{.input = ScanOf(probe, "p"), .keys = {key, row}});
  const auto inner = JoinOf(plan::JoinKind::kLeft, grouped, ScanOf(web, "w"), {key}, {key});
  const auto plan =
      PlanOf(JoinOf(plan::JoinKind::kLeft, inner, ScanOf(catalog, "c"), {key}, {key}), 6);
  const auto reference = RunPlan(plan, ContextOf(nullptr, 2048));
  ASSERT_TRUE(reference.ok()) << reference.status();
  EXPECT_EQ((*reference)->num_rows(), 4 * 6144);

  MemoryBudget budget(64 * 1024 * 1024);
  std::atomic<bool> used = false;
  auto ctx = ContextOf(pool, 2048, &budget);
  ctx.ready_probe_used = &used;
  ProfileNode bounded;
  const auto limited = PlanOf(Node(plan::LimitNode{.input = plan.root, .limit = 1}), 6);
  {
    const auto result = RunPlan(limited, ctx, &bounded);
    ASSERT_TRUE(result.ok()) << result.status();
    EXPECT_TRUE((*result)->Equals(*(*reference)->Slice(0, 1)));
    EXPECT_FALSE(used.load());
  }

  ProfileNode profile;
  const auto op = BuildPhysicalPlan(plan, &profile);
  ASSERT_TRUE(op.ok()) << op.status();
  {
    ASSERT_TRUE((*op)->Open(ctx).ok());
    const auto first = (*op)->Next();
    ASSERT_TRUE(first.ok()) << first.status();
    ASSERT_FALSE(first->end());
    ASSERT_TRUE((*op)->Close().ok());
  }
  EXPECT_EQ(budget.bytes_allocated(), 0);
  {
    const auto parallel = Drain(**op, ctx);
    ASSERT_TRUE(parallel.ok()) << parallel.status();
    EXPECT_TRUE((*parallel)->Equals(**reference));
    EXPECT_TRUE(used.load());
    EXPECT_GT(MetricOf(profile, "parallel_probe_batches").value_or(0), 1);
    EXPECT_GT(MetricOf(*profile.Child(0), "parallel_probe_batches").value_or(0), 1);
  }
  EXPECT_EQ(budget.bytes_allocated(), 0);

  const auto left_build = PlanOf(Node(plan::JoinNode{.kind = plan::JoinKind::kLeft,
                                                     .left = ScanOf(web, "w"),
                                                     .right = grouped,
                                                     .keys = {{.left = key, .right = key}},
                                                     .build = BuildSide::kLeft}),
                                 4);
  const auto expected = RunPlan(left_build, ContextOf(nullptr, 2048));
  ASSERT_TRUE(expected.ok()) << expected.status();
  ProfileNode left_build_profile;
  const auto result = RunPlan(left_build, ctx, &left_build_profile);
  ASSERT_TRUE(result.ok()) << result.status();
  EXPECT_TRUE((*result)->Equals(**expected));
  EXPECT_EQ(MetricOf(left_build_profile, "parallel_probe_batches").value_or(0), 0);
}

// Pre-gather qualification keeps the payload of the other join, including a matching negative
// quantity, and preserves NULL padding when only one build matches.
void CheckGroupedLeftJoinQuantityFilter(arrow::internal::ThreadPool* pool) {
  const auto probe = KeyTable("p", 4, 6144, [](int64_t row) -> std::optional<int64_t> {
    return row % 11 == 0 ? std::nullopt : std::optional(row % 41);
  });
  const auto build_table = [](const std::string& prefix,
                              const std::vector<std::optional<int64_t>>& keys,
                              const std::vector<std::optional<int64_t>>& qty) {
    const auto schema = Int64Schema({prefix + "k", prefix + "qty"});
    const auto batch = BatchOf(schema, {Int64s(keys), Int64s(qty)});
    return std::make_shared<MemoryTable>(schema, arrow::RecordBatchVector{batch}, /*split=*/true);
  };
  const auto a = build_table("a", {0, 1, 2, 3, 4}, {-4, 3, std::nullopt, 0, -5});
  const auto b = build_table("b", {0, 2, 3, 4, 5}, {7, 4, std::nullopt, -1, 6});
  const auto scan = [](const auto& table, const std::string& name, std::uint32_t first) {
    auto node = std::get<plan::ScanNode>(*ScanOf(table, name));
    node.ids = {plan::ColumnId(first), plan::ColumnId(first + 1)};
    return Node(std::move(node));
  };
  const auto key = Column(0, "k", LogicalType::kBigInt);
  const auto id = Column(1, "id", LogicalType::kBigInt);
  const auto positive = [](int column) {
    const auto coalesce = std::make_shared<const plan::Expr>(
        plan::Expr{.node = plan::CaseExpr{.whens = {nullptr},
                                          .thens = {ColumnAt(column, LogicalType::kBigInt)},
                                          .otherwise = ConstantOf(0)},
                   .type = LogicalType::kBigInt});
    return Condition(plan::CompareOp::kGt, 0, coalesce);
  };
  struct QuantityPlan {
    plan::LogicalNodePtr input;
    std::vector<plan::AggregateCall> aggregates;
    std::shared_ptr<MemoryTable> upper;
    bool reorder = false;
    bool constant_key = false;
    bool upper_uses_lower_key = false;
    bool drop_quantity = false;
  };
  const auto make_plan = [&](QuantityPlan test) {
    const int group_width = 2 + Narrow<int>(test.aggregates.size());
    const auto key_id = plan::ColumnId(3);
    const auto row_id = plan::ColumnId(4);
    auto grouped = Node(plan::GroupAggregateNode{.input = std::move(test.input),
                                                 .keys = {key, id},
                                                 .key_ids = {key_id, row_id},
                                                 .aggregates = test.aggregates});
    auto probe_key = key;
    if (test.reorder || test.constant_key) {
      auto columns =
          std::vector{Column(1, "id", LogicalType::kBigInt), Column(0, "k", LogicalType::kBigInt)};
      std::vector<std::optional<plan::Constant>> constants;
      if (test.constant_key) {
        constants.resize(Narrow<std::size_t>(group_width));
        constants[1] = testing::BigInt(1);
      }
      std::vector ids = {row_id, key_id};
      for (std::size_t i = 0; i < test.aggregates.size(); ++i) {
        columns.push_back(Column(2 + Narrow<int>(i), "value", test.aggregates[i].type));
        ids.push_back(test.aggregates[i].id);
      }
      grouped = Node(plan::ProjectNode{.input = std::move(grouped),
                                       .columns = std::move(columns),
                                       .constants = std::move(constants),
                                       .ids = std::move(ids)});
      probe_key.index = 1;
    }
    const auto lower = JoinOf(plan::JoinKind::kLeft, grouped, scan(a, "a", 5), {probe_key}, {key});
    if (test.upper_uses_lower_key) {
      probe_key.index = group_width;
    }
    auto upper = JoinOf(plan::JoinKind::kLeft, lower, scan(test.upper, "b", 7), {probe_key}, {key});
    if (test.drop_quantity) {
      auto pruned = std::get<plan::JoinNode>(*upper);
      pruned.needed_above = {plan::ColumnId(7)};
      upper = Node(std::move(pruned));
    }
    const auto disjunction = std::make_shared<const plan::Expr>(plan::Expr{
        .node = plan::BoolExpr{.op = plan::BoolOp::kOr,
                               .args = {positive(group_width + 1), positive(group_width + 3)}},
        .type = LogicalType::kBoolean});
    const auto computed =
        Node(plan::ComputeNode{.input = upper, .exprs = {disjunction}, .ids = {plan::ColumnId(9)}});
    const auto predicate =
        plan::Predicate{.kind = plan::Predicate::Kind::kIsTrue,
                        .column = Column(group_width + 4, "qualifies", LogicalType::kBoolean)};
    return PlanOf(Node(plan::FilterNode{.input = computed, .predicates = {predicate}}),
                  Narrow<std::size_t>(group_width + 5));
  };
  const auto plan = make_plan({.input = scan(probe, "p", 1), .upper = b});
  const auto serial = RunPlan(plan, ContextOf(nullptr, 2048));
  ASSERT_TRUE(serial.ok()) << serial.status();
  ASSERT_GT((*serial)->num_rows(), 0);

  MemoryBudget budget(64 * 1024 * 1024);
  std::atomic<bool> used = false;
  auto ctx = ContextOf(pool, 2048, &budget);
  ctx.ready_probe_used = &used;
  ProfileNode profile(true);
  const auto result = RunPlan(plan, ctx, &profile);
  ASSERT_TRUE(result.ok()) << result.status();
  EXPECT_TRUE((*result)->Equals(**serial));
  EXPECT_TRUE(HasChoice(*profile.Child(0), "quantity_filter", "joined_payloads"));
  EXPECT_TRUE(HasChoice(*profile.Child(0), "quantity_group", "anti_shape"));
  const auto& lower_profile = *profile.Child(0)->Child(0)->Child(0);
  EXPECT_EQ(MetricOf(lower_profile, "quantity_filter_rows").value_or(0), 4 * 6144);
  EXPECT_EQ(MetricOf(lower_profile, "quantity_filter_kept").value_or(0), (*serial)->num_rows());

  const auto returned = build_table("r", {1, 41, 84}, {0, 0, 0});
  const auto anti =
      JoinOf(plan::JoinKind::kAnti, scan(probe, "p", 1), scan(returned, "r", 10), {id}, {key});
  const plan::AggregateCall sum{.kind = plan::AggKind::kSum,
                                .arg = id,
                                .type = LogicalType::kHugeInt,
                                .id = plan::ColumnId(12)};
  std::atomic<bool> early_used = false;
  ctx.composite_filter_used = &early_used;
  const auto check = [&](const QuantityPlan& plan_options, bool filters, bool bypasses = false) {
    const auto query = make_plan(plan_options);
    const auto expected = RunPlan(query, ContextOf(nullptr, 2048));
    ASSERT_TRUE(expected.ok()) << expected.status();
    ASSERT_GT((*expected)->num_rows(), 0);
    ProfileNode early_profile(true);
    const auto actual = RunPlan(query, ctx, &early_profile);
    ASSERT_TRUE(actual.ok()) << actual.status();
    if (filters) {
      EXPECT_TRUE(HasChoice(*early_profile.Child(0), "quantity_group", "group_keys"));
    }
    if (plan_options.upper_uses_lower_key) {
      EXPECT_TRUE(HasChoice(*early_profile.Child(0), "quantity_filter", "upper_probe_keys"));
    }
    // Rejecting whole groups can change the aggregate's unordered output order.
    auto actual_rows = RowsOf(**actual);
    auto expected_rows = RowsOf(**expected);
    std::ranges::sort(actual_rows);
    std::ranges::sort(expected_rows);
    EXPECT_EQ(actual_rows, expected_rows);
    EXPECT_EQ(SumMetric(early_profile, "early_quantity_tested"), filters ? 4 * 6144 : 0);
    EXPECT_EQ(SumMetric(early_profile, "early_quantity_bypassed_parts"), bypasses ? 4 : 0);
    if (filters) {
      EXPECT_EQ(SumMetric(early_profile, "early_quantity_kept"), (*serial)->num_rows());
    }
  };

  const auto count =
      plan::AggregateCall{.kind = plan::AggKind::kCountStar, .id = plan::ColumnId(12)};
  {
    SCOPED_TRACE("reordered group keys");
    ASSERT_NO_FATAL_FAILURE(
        check({.input = anti, .aggregates = {sum}, .upper = b, .reorder = true}, true));
    EXPECT_TRUE(early_used.load());
  }
  {
    SCOPED_TRACE("aggregate outside the allow-list");
    ASSERT_NO_FATAL_FAILURE(check({.input = anti, .aggregates = {count}, .upper = b}, false));
  }
  {
    SCOPED_TRACE("constant projected join key");
    ASSERT_NO_FATAL_FAILURE(
        check({.input = anti, .aggregates = {sum}, .upper = b, .constant_key = true}, false));
  }
  {
    SCOPED_TRACE("upper key from the lower build");
    ASSERT_NO_FATAL_FAILURE(check(
        {.input = anti, .aggregates = {sum}, .upper = b, .upper_uses_lower_key = true}, false));
  }
  {
    SCOPED_TRACE("nonunique upper build");
    const auto duplicates = build_table("b", {0, 0, 5}, {0, 7, 6});
    ASSERT_NO_FATAL_FAILURE(
        check({.input = anti, .aggregates = {sum}, .upper = duplicates}, false));
  }
  {
    SCOPED_TRACE("upper build without a retained quantity");
    ASSERT_NO_FATAL_FAILURE(
        check({.input = anti, .aggregates = {sum}, .upper = b, .drop_quantity = true}, false));
  }
  {
    SCOPED_TRACE("dense positive matches");
    const auto dense = KeyTable("b", 1, 41, [](int64_t row) { return row; });
    ASSERT_NO_FATAL_FAILURE(
        check({.input = anti, .aggregates = {sum}, .upper = dense}, false, true));
  }
}

// Use the binder's COALESCE lowering and its actual physical plan. SUM of BIGINT produces
// HUGEINT quantities and the base also exercises the checked DECIMAL(18,2) SUM path.
void CheckBoundQuantityFilter(arrow::internal::ThreadPool* pool) {
  constexpr int64_t kParts = 4;
  constexpr int64_t kPartRows = 6144;
  const auto fact_schema = arrow::schema(
      {arrow::field("k", arrow::int64()), arrow::field("id", arrow::int64()),
       arrow::field("day", arrow::date32()), arrow::field("amount", arrow::decimal64(18, 2)),
       arrow::field("wide", arrow::decimal128(19, 2))});
  const auto lookup_schema =
      arrow::schema({arrow::field("k", arrow::int64()), arrow::field("day", arrow::date32()),
                     arrow::field("qty", arrow::int64())});
  arrow::RecordBatchVector parts;
  for (int64_t p = 0; p < kParts; ++p) {
    std::vector<std::optional<int64_t>> keys;
    std::vector<std::optional<int64_t>> ids;
    std::vector<std::optional<int32_t>> dates;
    for (int64_t r = 0; r < kPartRows; ++r) {
      const auto key = r % 41;
      keys.emplace_back(key);
      ids.emplace_back((p * kPartRows) + r);
      dates.emplace_back(Narrow<int32_t>(key));
    }
    const std::vector<std::optional<std::string>> amounts(keys.size(), "123");
    parts.push_back(BatchOf(
        fact_schema, {Int64s(keys), Int64s(ids), Dates(dates), testing::Decimals(18, 2, amounts),
                      testing::Decimals(19, 2, amounts)}));
  }
  const auto fact = std::make_shared<MemoryTable>(fact_schema, std::move(parts), /*split=*/true);
  const auto lookup = [&](const std::vector<std::optional<int64_t>>& quantities) {
    const auto batch = BatchOf(
        lookup_schema, {Int64s({0, 1, 2, 3, 5}), Dates({0, 1, 2, 3, 5}), Int64s(quantities)});
    return std::make_shared<MemoryTable>(lookup_schema, arrow::RecordBatchVector{batch},
                                         /*split=*/true);
  };
  plan::Catalog catalog;
  ASSERT_TRUE(catalog.Register("facts", fact).ok());
  ASSERT_TRUE(
      catalog.Register("discarded", KeyTable("r", 1, 4, [](int64_t row) { return row + 1; })).ok());
  ASSERT_TRUE(catalog.Register("first_channel", lookup({7, -4, std::nullopt, 0, -1})).ok());
  ASSERT_TRUE(catalog.Register("second_channel", lookup({-6, 4, std::nullopt, 0, 3})).ok());

  const auto check = [&](std::string_view key, std::string_view aggregate, bool anti,
                         bool expect_early, bool expect_pregather) {
    const std::string_view restriction =
        anti ? "WHERE NOT EXISTS (SELECT 1 FROM discarded r WHERE r.rk = f.id)" : "";
    const auto sql = std::format(
        "WITH grouped AS (SELECT f.id, f.{0} AS gkey, {1} AS total "
        "FROM facts f {2} GROUP BY f.id, f.{0}), "
        "a AS (SELECT {0} AS akey, SUM(qty) AS volume FROM first_channel GROUP BY {0}), "
        "b AS (SELECT {0} AS bkey, SUM(qty) AS volume FROM second_channel GROUP BY {0}) "
        "SELECT g.id, g.gkey, g.total, a.volume, b.volume FROM grouped g "
        "LEFT JOIN a ON g.gkey = a.akey LEFT JOIN b ON g.gkey = b.bkey "
        "WHERE COALESCE(a.volume, 0) > 0 OR COALESCE(b.volume, 0) > 0 ORDER BY g.id",
        key, aggregate, restriction);
    SCOPED_TRACE(sql);
    const auto parsed = sql::Parse(sql);
    ASSERT_TRUE(parsed.has_value());
    const auto optimized = plan::BindAndOptimize(*parsed, catalog);
    ASSERT_TRUE(optimized.ok()) << optimized.status();

    const auto expected = RunPlan(*optimized, ContextOf(nullptr, 2048));
    ASSERT_TRUE(expected.ok()) << expected.status();
    ASSERT_GT((*expected)->num_rows(), 0);
    std::atomic<bool> used = false;
    auto ctx = ContextOf(pool, 2048);
    ctx.ready_probe_used = &used;
    ctx.composite_filter_used = &used;
    ProfileNode profile;
    const auto actual = RunPlan(*optimized, ctx, &profile);
    ASSERT_TRUE(actual.ok()) << actual.status();
    EXPECT_TRUE((*actual)->Equals(**expected));
    EXPECT_EQ(SumMetric(profile, "early_quantity_tested") > 0, expect_early);
    if (expect_pregather) {
      EXPECT_GT(SumMetric(profile, "quantity_filter_rows"), 0);
    }
  };

  ASSERT_NO_FATAL_FAILURE(check("k", "SUM(f.amount)", true, true, false));
  ASSERT_NO_FATAL_FAILURE(check("k", "SUM(f.amount)", false, false, true));
  ASSERT_NO_FATAL_FAILURE(check("day", "SUM(f.amount)", true, false, false));
  ASSERT_NO_FATAL_FAILURE(check("k", "SUM(f.wide)", true, false, false));

  // Defaults of unsupported types must be rejected even when an earlier literal is non-NULL.
  const auto invalid_defaults = sql::Parse(
      "SELECT COALESCE(0, 'first', 'second', SUM(CAST(qty AS DECIMAL(18,2)))) "
      "FROM first_channel");
  ASSERT_TRUE(invalid_defaults.has_value());
  const auto rejected = plan::Bind(*invalid_defaults, catalog);
  ASSERT_FALSE(rejected.ok());
  const auto detail = plan::GetSqlError(rejected.status());
  ASSERT_NE(detail, nullptr);
  EXPECT_EQ(detail->kind(), plan::SqlErrorDetail::Kind::kUnsupported);
  EXPECT_TRUE(rejected.status().message().contains("a string literal as a COALESCE argument"))
      << rejected.status();
}

// A FULL join whose probe is a part pipeline ends it (it emits its build rows): the sink hands on
// every part's pairs and padded rows in part order, then the build rows no part's probe marked.
// One thread and the pool give the same rows in the same order, the reference's; a second run of
// the same sink gives them again, and one stopped after its first batch releases what it holds.
TEST_F(HashJoinTest, AFullJoinOverPartsGivesTheSameRowsOnAnyNumberOfThreads) {
  const auto pool = MakeThreadPool();
  ASSERT_NO_FATAL_FAILURE(CheckFullJoinOverGroupedBatches(pool.get()));
  ASSERT_NO_FATAL_FAILURE(CheckFullJoinOverWindowBatches(pool.get()));
  ASSERT_NO_FATAL_FAILURE(CheckFullJoinTail(pool.get()));
  ASSERT_NO_FATAL_FAILURE(CheckReadyProbeAllocationFailures(pool.get(), plan::JoinKind::kFull));
  ASSERT_NO_FATAL_FAILURE(CheckReadyProbeAllocationFailures(pool.get(), plan::JoinKind::kLeft));
  ASSERT_NO_FATAL_FAILURE(CheckGroupedLeftJoinChain(pool.get()));
  ASSERT_NO_FATAL_FAILURE(CheckGroupedLeftJoinQuantityFilter(pool.get()));
  ASSERT_NO_FATAL_FAILURE(CheckBoundQuantityFilter(pool.get()));
  // Build keys 0..9 then 0..4 again, NULL every 7th row; probe keys i % 13, NULL every 11th row:
  // some rows of each side match nothing.
  const auto build_table = KeyTable("b", 3, 5, [](int64_t i) -> std::optional<int64_t> {
    if (i % 7 == 3) {
      return std::nullopt;
    }
    return i % 10;
  });
  const auto probe_table = KeyTable("p", 6, 7, [](int64_t i) -> std::optional<int64_t> {
    if (i % 11 == 5) {
      return std::nullopt;
    }
    return i % 13;
  });
  // Unique build keys too (0..14, NULL every 7th), whose probe takes the 1:1 window path.
  const auto unique_table = KeyTable("u", 3, 5, [](int64_t i) -> std::optional<int64_t> {
    if (i % 7 == 3) {
      return std::nullopt;
    }
    return i;
  });
  const auto probe_width = static_cast<std::size_t>(probe_table->schema()->num_fields());
  const auto build_width = static_cast<std::size_t>(build_table->schema()->num_fields());
  // A residual, the build row's id (its fourth column of the join's) below an odd bound: pairs
  // that match on the key and fail it leave both rows unmatched, unless another pair of each
  // passes.
  const auto build_id = static_cast<int>(probe_width) + 1;
  const plan::ExprPtr residual =
      Condition(plan::CompareOp::kLt, 9, ColumnAt(build_id, LogicalType::kBigInt));
  const Residual holds = [](const std::vector<std::string>&, const std::vector<std::string>& b) {
    return std::optional<bool>(std::stoll(b[1]) < 9);
  };
  struct Variant {
    std::string_view name;
    std::shared_ptr<MemoryTable> build;
    bool with_residual;
  };
  for (const Variant& v :
       {Variant{.name = "repeated", .build = build_table, .with_residual = false},
        Variant{.name = "unique", .build = unique_table, .with_residual = false},
        Variant{.name = "residual", .build = build_table, .with_residual = true}}) {
    SCOPED_TRACE(v.name);
    const Rows expected =
        ReferenceFull(RowsOf(*probe_table), RowsOf(*v.build), {0}, {0}, probe_width, build_width,
                      v.with_residual ? holds : Residual{});
    const std::vector<plan::ExprPtr> residuals =
        v.with_residual ? std::vector<plan::ExprPtr>{residual} : std::vector<plan::ExprPtr>{};
    std::shared_ptr<arrow::Table> serial;
    for (arrow::internal::Executor* executor : Executors(pool.get())) {
      SCOPED_TRACE(executor == nullptr ? "one thread" : "pool");
      const auto build = ScanBuild(plan::JoinKind::kFull, v.build, {0});
      const PartPipeline pipeline =
          ProbePipeline(probe_table, build, {0}, BuildSide::kRight, residuals);
      BuildsFirstOperator op(
          std::make_unique<PartRightJoinOperator>(pipeline, probe_table->num_parts(),
                                                  SchemaOf(pipeline), build, BuildSide::kRight),
          {build});
      for (int run = 0; run < 2; ++run) {
        ExecContext ctx = ContextOf(executor, 4);
        auto result = Drain(op, ctx);
        ASSERT_TRUE(result.ok()) << result.status().ToString();
        EXPECT_EQ(Sorted(RowsOf(**result)), Sorted(expected)) << run;
        if (serial == nullptr) {
          serial = *result;
        } else {
          EXPECT_TRUE((*result)->Equals(*serial)) << "the same rows in the same order " << run;
        }
        EXPECT_EQ(build->table(), nullptr) << "released";
      }
      // Stopped after its first batch: Close stops the parts and releases the build.
      ExecContext ctx = ContextOf(executor, 4);
      ASSERT_TRUE(op.Open(ctx).ok());
      auto first = op.Next();
      ASSERT_TRUE(first.ok()) << first.status().ToString();
      EXPECT_FALSE(first->end());
      EXPECT_TRUE(op.Close().ok());
      EXPECT_EQ(build->table(), nullptr) << "released by Close";
    }
  }
}

// ---- NULL-equal keys (ADR 0037's OJ5) ----

// The join of `kind` of `probe` (left) and `build` (right), building on `build_side`, where
// probe_keys[k] equals build_keys[k], NULL matching NULL where null_equal[k].
plan::LogicalNodePtr NullEqualJoinOf(plan::JoinKind kind, const plan::LogicalNodePtr& probe,
                                     const plan::LogicalNodePtr& build,
                                     const std::vector<plan::BoundColumn>& probe_keys,
                                     const std::vector<plan::BoundColumn>& build_keys,
                                     const std::vector<bool>& null_equal, BuildSide build_side,
                                     std::vector<plan::ExprPtr> residual = {}) {
  plan::JoinNode join{.kind = kind,
                      .left = probe,
                      .right = build,
                      .keys = {},
                      .residual = std::move(residual),
                      .build = build_side,
                      .span = {}};
  for (std::size_t k = 0; k < probe_keys.size(); ++k) {
    join.keys.push_back(
        plan::JoinKey{.left = probe_keys[k], .right = build_keys[k], .null_equal = null_equal[k]});
  }
  return Node(std::move(join));
}

// A NULL-equal key matches a NULL to a NULL and to no value, for every kind that takes one: inner
// and semi and anti joins building on either input, left, full and mark joins, with and without
// residuals, on a BIGINT, a VARCHAR and two-column keys of which one, the other or both are
// NULL-equal, against the nested-loop reference. Builds with NULL keys once and repeated, with
// none (where the table is the table of `=` keys) and with nothing but NULLs; in batches of 1 and
// 64 rows on one thread and of 3 on four.
TEST_F(HashJoinPlanTest, NullEqualKeysMatchTheNestedLoopReference) {
  const auto pool = MakeThreadPool();
  const auto probe_table = MixedTable("p", 6, 7, ProbeKey);
  const Rows probe_rows = RowsOf(*probe_table);
  struct BuildCase {
    std::string label;
    std::shared_ptr<MemoryTable> table;
  };
  const std::vector<BuildCase> builds = {
      {.label = "unique keys and NULLs",
       .table = MixedTable("b", 2, 6,
                           [](int64_t i) -> std::optional<int64_t> {
                             if (i % 4 == 3) {
                               return std::nullopt;
                             }
                             return i;
                           })},
      {.label = "repeated keys and NULLs",
       .table = MixedTable("b", 3, 5,
                           [](int64_t i) -> std::optional<int64_t> {
                             if (i % 5 == 2) {
                               return std::nullopt;
                             }
                             return i % 3;
                           })},
      {.label = "no NULL key",
       .table = MixedTable("b", 2, 6, [](int64_t i) -> std::optional<int64_t> { return i; })},
      {.label = "NULL keys only",
       .table = MixedTable("b", 2, 3,
                           [](int64_t /*i*/) -> std::optional<int64_t> { return std::nullopt; })},
  };
  struct KeyCase {
    std::vector<int> columns;
    std::vector<bool> null_equal;
  };
  const std::vector<KeyCase> key_cases = {{.columns = {0}, .null_equal = {true}},
                                          {.columns = {1}, .null_equal = {true}},
                                          {.columns = {0, 1}, .null_equal = {true, true}},
                                          {.columns = {0, 1}, .null_equal = {false, true}},
                                          {.columns = {0, 1}, .null_equal = {true, false}}};
  // Over a pair: the probe's k, s and id, then the build's.
  const std::vector<plan::ExprPtr> residual = {
      Comparison(plan::CompareOp::kGe, Times(ColumnAt(5, LogicalType::kBigInt), ConstantOf(3)),
                 ColumnAt(2, LogicalType::kBigInt))};
  const Residual holds = [](const std::vector<std::string>& p,
                            const std::vector<std::string>& b) -> std::optional<bool> {
    return std::stoll(b[2]) * 3 >= std::stoll(p[2]);
  };
  struct KindCase {
    plan::JoinKind kind;
    BuildSide side;
  };
  const std::vector<KindCase> kinds = {{.kind = plan::JoinKind::kInner, .side = BuildSide::kRight},
                                       {.kind = plan::JoinKind::kInner, .side = BuildSide::kLeft},
                                       {.kind = plan::JoinKind::kSemi, .side = BuildSide::kRight},
                                       {.kind = plan::JoinKind::kSemi, .side = BuildSide::kLeft},
                                       {.kind = plan::JoinKind::kAnti, .side = BuildSide::kRight},
                                       {.kind = plan::JoinKind::kAnti, .side = BuildSide::kLeft},
                                       {.kind = plan::JoinKind::kLeft, .side = BuildSide::kRight},
                                       {.kind = plan::JoinKind::kFull, .side = BuildSide::kRight},
                                       {.kind = plan::JoinKind::kMark, .side = BuildSide::kRight}};
  // Whether some run met a NULL-to-NULL match that `=` keys would not have, so that the case is
  // not passing for want of one.
  bool null_matched = false;
  for (const BuildCase& build : builds) {
    const Rows build_rows = RowsOf(*build.table);
    for (const KeyCase& keys : key_cases) {
      std::vector<plan::BoundColumn> probe_keys;
      std::vector<plan::BoundColumn> build_keys;
      for (const int c : keys.columns) {
        probe_keys.push_back(MixedColumn("p", c));
        build_keys.push_back(MixedColumn("b", c));
      }
      for (const KindCase& kind : kinds) {
        const plan::JoinKindTraits traits = plan::Traits(kind.kind);
        for (const bool with_residual : {false, true}) {
          const Residual conditions = with_residual ? holds : Residual();
          const Rows expected = kind.kind == plan::JoinKind::kFull
                                    ? ReferenceFull(probe_rows, build_rows, keys.columns,
                                                    keys.columns, 3, 3, conditions, keys.null_equal)
                                    : ReferenceOf(kind.kind, probe_rows, build_rows, keys.columns,
                                                  keys.columns, 3, conditions, keys.null_equal);
          const Rows strict = kind.kind == plan::JoinKind::kFull
                                  ? ReferenceFull(probe_rows, build_rows, keys.columns,
                                                  keys.columns, 3, 3, conditions)
                                  : ReferenceOf(kind.kind, probe_rows, build_rows, keys.columns,
                                                keys.columns, 3, conditions);
          null_matched = null_matched || expected != strict;
          const auto plan =
              PlanOf(NullEqualJoinOf(kind.kind, ScanOf(probe_table, "p"), ScanOf(build.table, "b"),
                                     probe_keys, build_keys, keys.null_equal, kind.side,
                                     with_residual ? residual : std::vector<plan::ExprPtr>{}),
                     traits.outputs_right ? 6 : 3 + (traits.appends_mark ? 1 : 0));
          // A build on the left, and a FULL join's unmatched build rows, come in an order of the
          // operator's own.
          const bool sorted = kind.side == BuildSide::kLeft || kind.kind == plan::JoinKind::kFull;
          std::string key_label;
          for (std::size_t k = 0; k < keys.columns.size(); ++k) {
            key_label += std::format("{}{}", k == 0 ? "" : ", ", keys.columns[k]) +
                         (keys.null_equal[k] ? " NULL-equal" : " =");
          }
          // Batches of 1 and 64 rows on one thread, of 3 on four: every case meets both a batch
          // boundary inside a key's matches and the pool's part order, at a cost CI's ASan affords.
          for (const auto& [executor, batch_size] :
               {std::pair<arrow::internal::Executor*, int64_t>{nullptr, 1},
                std::pair<arrow::internal::Executor*, int64_t>{nullptr, 64},
                std::pair<arrow::internal::Executor*, int64_t>{pool.get(), 3}}) {
            SCOPED_TRACE(std::format("{} building {} on [{}] over {}{}, batch size {}, {}",
                                     plan::ToString(kind.kind),
                                     kind.side == BuildSide::kLeft ? "left" : "right", key_label,
                                     build.label, with_residual ? ", with a residual" : "",
                                     batch_size, executor == nullptr ? "one thread" : "pool"));
            auto result = RunPlan(plan, ContextOf(executor, batch_size));
            ASSERT_TRUE(result.ok()) << result.status().ToString();
            if (sorted) {
              EXPECT_EQ(Sorted(RowsOf(**result)), Sorted(expected));
            } else {
              EXPECT_EQ(RowsOf(**result), expected);
            }
          }
        }
      }
    }
  }
  EXPECT_TRUE(null_matched);
}

// A build whose NULL-equal key holds a NULL is hashed, whatever its span: the bytes under a NULL
// are no value to index. One whose NULL-equal key holds none is the build of an `=` key, direct
// where that one is; so is one whose NULL is in an `=` key, which leaves the row out.
TEST_F(HashJoinPlanTest, ANullEqualBuildHoldingANullIsHashed) {
  const auto pk = MixedColumn("p", 0);
  const auto bk = MixedColumn("b", 0);
  const auto probe = MixedTable("p", 2, 10, ProbeKey);
  const Rows probe_rows = RowsOf(*probe);
  for (const bool null_in_build : {false, true}) {
    // Keys 0 to 7, dense; the fourth NULL when asked.
    const auto build = MixedTable("b", 1, 8, [null_in_build](int64_t i) -> std::optional<int64_t> {
      if (null_in_build && i == 3) {
        return std::nullopt;
      }
      return i;
    });
    const Rows build_rows = RowsOf(*build);
    for (const bool null_equal : {false, true}) {
      SCOPED_TRACE(std::format("{} key, {} NULL in the build",
                               null_equal ? "a NULL-equal" : "an =", null_in_build ? "a" : "no"));
      ProfileNode profile;
      auto result = RunPlan(
          PlanOf(NullEqualJoinOf(plan::JoinKind::kInner, ScanOf(probe, "p"), ScanOf(build, "b"),
                                 {pk}, {bk}, {null_equal}, BuildSide::kRight),
                 6),
          ContextOf(nullptr), &profile);
      ASSERT_TRUE(result.ok()) << result.status().ToString();
      EXPECT_EQ(DirectBuildsIn(profile), null_equal && null_in_build ? 0 : 1);
      EXPECT_EQ(RowsOf(**result), ReferenceOf(plan::JoinKind::kInner, probe_rows, build_rows, {0},
                                              {0}, 3, {}, {null_equal}));
    }
  }
}

// ADR 0029's dynamic filters over a NULL-equal key. A build holding a NULL there puts the NULL hash
// in its row filter (D1), so a probe row with a NULL key passes it and meets its match; and it
// publishes no key values (D2), so a part whose keys are all NULL is scanned. A build without a
// NULL there filters and prunes as an `=` key does.
TEST_F(HashJoinPlanTest, DynamicFiltersKeepTheNullsANullEqualBuildMatches) {
  const auto pool = MakeThreadPool();
  const auto pk = MixedColumn("p", 0);
  const auto bk = MixedColumn("b", 0);
  // Parts 0 and 2 hold keys 0..79 and 160..239; part 1's keys are all NULL.
  const auto probe_keys = [](int64_t i) -> std::optional<int64_t> {
    return (i / 80) == 1 ? std::optional<int64_t>{} : std::optional<int64_t>(i);
  };
  for (arrow::internal::Executor* executor : Executors(pool.get())) {
    for (const bool null_in_build : {false, true}) {
      SCOPED_TRACE(std::format("{}, {} NULL in the build",
                               executor == nullptr ? "one thread" : "pool",
                               null_in_build ? "a" : "no"));
      // 0, 60, 120, 180 (hashed: a span of 180 over 4 or 5 rows), then a NULL when asked.
      const auto build =
          MixedTable("b", 1, null_in_build ? 5 : 4, [](int64_t i) -> std::optional<int64_t> {
            if (i == 4) {
              return std::nullopt;
            }
            return i * 60;
          });
      const auto one = MixedTable("p", 3, 80, probe_keys);
      ProfileNode profile;
      auto got =
          RunPlan(PlanOf(NullEqualJoinOf(plan::JoinKind::kInner, ScanOf(one, "p"),
                                         ScanOf(build, "b"), {pk}, {bk}, {true}, BuildSide::kRight),
                         6),
                  ContextOf(executor), &profile);
      ASSERT_TRUE(got.ok()) << got.status().ToString();
      EXPECT_EQ(DirectBuildsIn(profile), 0) << "the build must be hashed for D1 to apply";
      EXPECT_EQ(KeyFiltersIn(profile), 1);
      EXPECT_EQ(one->scanned_parts(),
                null_in_build ? (std::vector<int64_t>{0, 1, 2}) : (std::vector<int64_t>{0, 2}));
      const Rows expected = ReferenceOf(plan::JoinKind::kInner, RowsOf(*one), RowsOf(*build), {0},
                                        {0}, 3, {}, {true});
      EXPECT_EQ(RowsOf(**got), expected);
      // Part 1's 80 NULLs each meet the build's NULL.
      EXPECT_EQ(expected.size(), null_in_build ? 83U : 3U);
    }
  }
}

// NOT IN's NULL rules are those of `=`, so a null-aware anti join takes no NULL-equal key: the
// physical planner and the operator both refuse one as a planner bug.
TEST_F(HashJoinTest, ANullAwareAntiJoinTakesNoNullEqualKey) {
  const auto probe = MixedTable("p", 1, 4, ProbeKey);
  const auto build = MixedTable("b", 1, 4, ProbeKey);
  auto planned = RunPlan(PlanOf(NullEqualJoinOf(plan::JoinKind::kNullAwareAnti, ScanOf(probe, "p"),
                                                ScanOf(build, "b"), {MixedColumn("p", 0)},
                                                {MixedColumn("b", 0)}, {true}, BuildSide::kRight),
                                3),
                         ContextOf(nullptr));
  ASSERT_TRUE(planned.status().IsInvalid()) << planned.status().ToString();
  // The physical planner's own refusal (ShapeOf), before any operator is made: the operator's reads
  // "hash join".
  EXPECT_NE(planned.status().message().find("NULL-AWARE ANTI join with a NULL-equal key"),
            std::string::npos)
      << planned.status().ToString();
  auto spec = JoinBuildSpec::Make(build->schema(), {MixedColumn("b", 0)},
                                  /*keep_null_keys=*/false, /*retain=*/{}, /*null_equal=*/{true});
  ASSERT_TRUE(spec.ok()) << spec.status().ToString();
  auto join = HashJoinOperator::Make(
      std::make_unique<TableScanOperator>(probe, AllFields(*probe), 0),
      std::make_shared<JoinBuild>(*spec, ScanPipeline(build), build->num_parts(),
                                  std::vector<std::shared_ptr<JoinBuild>>{}, nullptr,
                                  plan::JoinKind::kNullAwareAnti),
      {0}, BuildSide::kRight, {}, /*prepares=*/true);
  ASSERT_TRUE(join.status().IsInvalid()) << join.status().ToString();
  EXPECT_NE(join.status().message().find("NULL-AWARE ANTI hash join with a NULL-equal key"),
            std::string::npos)
      << join.status().ToString();
}

}  // namespace
}  // namespace antb1::exec
