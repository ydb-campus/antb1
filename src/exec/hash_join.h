#pragma once

#include <array>
#include <atomic>
#include <cstdint>
#include <functional>
#include <memory>
#include <optional>
#include <span>
#include <utility>
#include <vector>

#include <arrow/array.h>
#include <arrow/record_batch.h>
#include <arrow/result.h>
#include <arrow/status.h>
#include <arrow/type_fwd.h>

#include "antb1/exec/join_table.h"
#include "antb1/exec/memory_budget.h"
#include "antb1/exec/operator.h"
#include "antb1/plan/logical_plan.h"

#include "gather.h"
#include "part_operators.h"

// The hash joins (docs/adr/0022-joins-and-query-blocks.md, "Execution"): inner, left, semi, anti,
// null-aware anti, one-row, full and mark joins. A join's build side (JoinBuild, a JoinTable of its
// input), the operator that prepares a probe pipeline's builds before any part of the pipeline runs
// (BuildsFirstOperator), and the probe (HashJoinOperator), a streaming operator of the probe side's
// part pipeline or one over a serial input.
//
// Builds are prepared on the consumer thread only, never from a part task (a worker that waits for
// tasks of its own pool can deadlock it), by the operator that runs their probe pipeline, when it
// is first pulled (not in its Open): an unpulled query (LIMIT 0) runs no build. A build whose input
// probes builds of its own prepares those first (post-order). A probe whose build empties its join
// (EmptiesJoin) never opens its input, and the builds below it are not prepared (PrepareBuilds): no
// row could come out of it. Builds stay pinned until their probe pipeline's parts are done
// (PartSink::set_parts_done), or until it is closed.

namespace antb1::exec {

struct EncodedLookupCache;
class ProfileNode;
struct PeriodRoutes;

// The build row of a one-row join as constant columns, one per column of the build input, each of
// `rows` rows (at most ExecContext::batch_size, fewer when the row's VARCHAR values are long: the
// columns repeat each value once per row): made once by its build, then sliced by the probes of
// every part. Immutable.
struct OneRowValues {
  arrow::ArrayVector columns;
  int64_t rows = 0;
};

// A join table's columns, each chunk's array of each field of its build schema, taken once per
// build (ChunkColumns) for every gather of build rows: the probes' (HashJoinOperator) and those of
// a join that emits its build rows (PartRightJoinOperator). A gather over the table's chunks would
// ask every chunk for its column on every call, and each ask locks the chunk's batch. It holds the
// table, whose chunks own the arrays, and charges its own vector to the build's budget while it
// lives. Immutable.
struct JoinColumns {
  std::shared_ptr<const JoinTable> table;
  ChunkColumns arrays;
  MemoryReservation memory;
  // Verified once per build, shared by every part of the tuple ID collector.
  std::optional<int> tuple_id_field;
};

// The build side of a hash join: the JoinTable of its input, prepared by the operator that runs its
// probe pipeline and read by the probes of every part of that pipeline. Its join's kind decides
// what its probes do (HashJoinOperator) and whether its table empties the join (EmptiesJoin).
//
// Input: a part pipeline, whose parts run on ExecContext::executor through a PartScheduler (its
// window and memory pressure; a part that runs out of memory next to others runs again alone), or
// any other operator, drained on the consumer thread, whose batches are then the parts. Either way
// the parts reach a JoinTableBuilder in part order: the table depends on the input's rows only,
// never on the number of threads. A pipeline input that probes builds of its own (`builds`, in
// preparation order) prepares them first, and releases them once its table is built.
//
// Errors follow the serial order: the builds its input probes, then the input's first failing part
// in part order (a part whose merge failed comes before any later part's failure); a drained
// input's own error (its Open, then Next, then Close). std::bad_alloc is OutOfMemory. A failed
// Prepare holds nothing: no table, no part, no batch of a drained input, no table of the builds its
// input probes.
//
// Thread safety: Prepare and Release on the consumer thread only; table(), columns() and values()
// from any thread between a successful Prepare and the next Release.
//
// A one-row join's build (a keyless spec) must hold exactly one row: any other count is a bare
// NotImplemented, an internal error (exit 70), from Prepare, before any probe part runs (a planner
// bug: SQL never sees it). Its values are then
// made once (OneRowValues), from ExecContext::pool. A nested loop's keyless build (ADR 0040) may
// hold any number of rows.
//
// Profile (`profile`, nullptr: none): each Prepare's time and instance, the rows the table holds
// (one batch per chunk of the table), and the metrics parts, part_time, wait, lanes_tail, finish
// (the table, its columns and a one-row join's values), null_keys, unique and direct (1 for a table
// of unique keys, of the direct layout).
class JoinBuild {
 public:
  // A build for a join of `kind` of the `num_parts` parts of `pipeline`, whose batches have
  // `spec`'s schema, which probes `builds`.
  JoinBuild(std::shared_ptr<const JoinBuildSpec> spec, PartPipeline pipeline, int64_t num_parts,
            std::vector<std::shared_ptr<JoinBuild>> builds, ProfileNode* profile,
            plan::JoinKind kind, std::optional<int> verify_dimension_business_field = {});
  // A build for a join of `kind` of the batches of `input`, whose schema is `spec`'s.
  JoinBuild(std::shared_ptr<const JoinBuildSpec> spec, std::unique_ptr<Operator> input,
            ProfileNode* profile, plan::JoinKind kind,
            std::optional<int> verify_dimension_business_field = {});
  // A right-built SEMI that tests membership in an enclosing join's already prepared table.
  // Its own Prepare and Release only acquire and drop references for the probe pipeline.
  JoinBuild(std::shared_ptr<const JoinBuild> membership_source, ProfileNode* consumer);
  JoinBuild(const JoinBuild&) = delete;
  JoinBuild& operator=(const JoinBuild&) = delete;
  JoinBuild(JoinBuild&&) = delete;
  JoinBuild& operator=(JoinBuild&&) = delete;
  ~JoinBuild();

  // Builds the table, releasing the one it holds first. Errors: the input's (in the serial order
  // above), OutOfMemory past the memory limit, Invalid for what a correct physical plan never sends
  // (JoinTableBuilder's checks), NotImplemented for a one-row join's build of another row count
  // than one.
  arrow::Status Prepare(ExecContext& ctx);
  // Releases the table, a one-row join's values and the tables of the builds its input probes.
  void Release();

  // Allocates the marks of the table's rows (JoinMarks), every bit clear: the join that emits its
  // build rows (EmitsBuildRows) calls this once, after a successful Prepare and before any part of
  // its probe pipeline runs, so that every part's probe finds them. OutOfMemory past the memory
  // limit, Invalid without a table. Consumer thread only; released with the table.
  arrow::Status PrepareMarks(ExecContext& ctx);

  // The table: nullptr before Prepare, after a failed one and after Release.
  [[nodiscard]] const std::shared_ptr<const JoinTable>& table() const { return table_; }
  // Whether this run's input probed exactly one lookup with unique keys. Its table
  // is already released when a grouped probe starts reading the resulting rows.
  [[nodiscard]] bool input_lookup_unique() const { return input_lookup_unique_; }
  // The table's columns, for gathers of its rows (JoinColumns): nullptr whenever table() is.
  [[nodiscard]] const std::shared_ptr<const JoinColumns>& columns() const { return columns_; }
  // The filter over the build's key hashes, for the scan of its probe side to reject rows with
  // (ADR 0029's D1); nullptr when the keys are not one a scan can hash, when the filter did not fit
  // the budget, or before Prepare. Whether a probe scan may *use* it is the physical planner's
  // decision, not this one: a join that emits unmatched probe rows must not drop any.
  [[nodiscard]] const std::shared_ptr<const KeyFilter>& key_filter() const { return key_filter_; }
  // Probe scan positions in build key order, with bounds published during Prepare.
  struct CompositePruning {
    std::array<int, 2> columns;
    std::optional<JoinTable::KeyRanges> ranges;
  };
  void EnableCompositePruning(std::array<int, 2> columns) {
    composite_pruning_ = CompositePruning{.columns = columns, .ranges = std::nullopt};
  }
  [[nodiscard]] const auto& composite_pruning() const { return composite_pruning_; }
  // An INNER or SEMI join can reject rows on one integer equality alone. A negative
  // column means that component is absent or cannot safely reach the scan. PrepareBuilds
  // publishes at most one bitmap per pipeline, separate from key_filter() and part pruning.
  struct ComponentFilter {
    std::array<int, 2> columns;
    int64_t max_rows;
    int column = -1;
    std::shared_ptr<const KeyFilter> bitmap;
  };
  void EnableComponentFilter(std::array<int, 2> columns, int64_t max_rows) {
    component_filter_ = ComponentFilter{.columns = columns, .max_rows = max_rows, .bitmap = {}};
  }
  [[nodiscard]] const auto& component_filter() const { return component_filter_; }
  // Called on the consumer thread after all builds are ready, before any probe runs.
  [[nodiscard]] bool PrepareComponentFilter(const ExecContext& ctx);
  // A speculative build could admit parts its independent readers would prune.
  [[nodiscard]] bool needs_pruning_retry() const { return needs_pruning_retry_; }
  // The marks of the table's rows while it holds them, for the probes to mark into and for the
  // join to read once they are done; nullptr unless PrepareMarks made them.
  [[nodiscard]] JoinMarks* marks() const { return marks_.get(); }
  void SetRejectFields(std::pair<int, int> fields) { reject_fields_ = fields; }
  [[nodiscard]] const auto& reject_fields() const { return reject_fields_; }
  [[nodiscard]] JoinMarks* rejected() const { return rejected_.get(); }
  // The first phase is a semi join. Subsequent phases refine its survivor mask.
  int64_t FinishProbePhase(bool keep_matched);
  arrow::Status IndexActiveMarks(arrow::MemoryPool* pool);
  void PublishSurvivors();
  [[nodiscard]] const JoinMarks* active_marks() const { return active_marks_.get(); }
  // A one-row join's values, while it holds its table; nullptr for any other kind.
  [[nodiscard]] const std::shared_ptr<const OneRowValues>& values() const { return values_; }
  [[nodiscard]] const std::shared_ptr<const JoinBuildSpec>& spec() const { return spec_; }
  [[nodiscard]] plan::JoinKind kind() const { return kind_; }
  void SetProbeBuild(std::shared_ptr<JoinBuild> build) { probe_build_ = std::move(build); }
  void EnablePeriodRouting() { route_periods_ = true; }
  [[nodiscard]] ProfileNode* profile() const { return profile_; }
  void SetBuildRowLimit(std::optional<int64_t> limit) { build_row_limit_ = limit; }
  // A serial probe requests only what its scan pipelines can consume.
  enum class FilterUse : std::uint8_t { kNone, kDirectRange, kFull };
  void SetFilterUse(FilterUse use) { filter_use_ = use; }
  // Called by a probe part only after ruling out part pruning and checking selectivity.
  [[nodiscard]] bool TryUseUnionRangeFilter() const;
  // Only for a build used by a single scan pipeline. Larger builds cannot supply
  // a Bloom row filter to that scan but may still prune whole parts.
  void SetMaxBloomRows(int64_t rows) { max_bloom_rows_ = rows; }
  // Only for the innermost build when the scan can reject exact nonmatches.
  void EnableHashedBitmap() { allow_bitmap_ = true; }
  // The limit on a later INNER build applies to every Bloom probe on this scan, even
  // when the innermost build (e.g. SEMI) could not omit its Bloom allocation.
  [[nodiscard]] bool CanPairWithBloom(const JoinTable& innermost) const {
    return max_bloom_rows_ && innermost.num_rows() <= *max_bloom_rows_;
  }
  // Only for a build dedicated to a distinct intersection. Its only reader collects
  // the dictionary ID at this build field and ignores all other join output columns.
  void UseTupleIds(int field) { tuple_id_field_ = field; }
  // Only for the inner joins over the same encoded scan in SharedSetLookupKeys.
  void ShareLookup(std::shared_ptr<EncodedLookupCache> cache, bool last) {
    lookup_cache_ = std::move(cache);
    last_lookup_ = last;
  }
  [[nodiscard]] const std::shared_ptr<const PeriodRoutes>& period_routes() const {
    return period_routes_;
  }
  [[nodiscard]] const JoinBuild* probe_build() const { return probe_build_.get(); }
  [[nodiscard]] bool ProbeBuildIsEmpty() const;

 private:
  arrow::Status PrepareLookup(ExecContext& ctx);
  arrow::Status BuildTable(ExecContext& ctx);
  // The batches of the drained input that have selected rows, their vector charged to `memory`.
  arrow::Result<std::vector<Batch>> DrainInput(ExecContext& ctx, MemoryReservation& memory,
                                               std::atomic<int64_t>* remaining);

  std::shared_ptr<const JoinBuildSpec> spec_;
  std::shared_ptr<const PartPipeline> pipeline_;  // a pipeline input, of num_parts_ parts
  int64_t num_parts_ = 0;
  std::unique_ptr<Operator> input_;                 // a drained input
  std::vector<std::shared_ptr<JoinBuild>> builds_;  // the builds the pipeline input probes
  std::shared_ptr<JoinBuild> probe_build_;          // prepared first for a reassociated anti join
  ProfileNode* profile_;
  plan::JoinKind kind_;
  bool last_lookup_ = false;
  bool route_periods_ = false;
  bool needs_pruning_retry_ = false;
  bool input_lookup_unique_ = false;
  std::optional<std::pair<int, int>> reject_fields_;
  std::optional<int> verify_dimension_business_field_;
  std::optional<int64_t> build_row_limit_;
  std::optional<int> tuple_id_field_;
  std::shared_ptr<EncodedLookupCache> lookup_cache_;
  std::shared_ptr<const JoinBuild> membership_source_;
  std::shared_ptr<const JoinTable> table_;
  std::shared_ptr<const JoinColumns> columns_;
  std::shared_ptr<const OneRowValues> values_;
  std::unique_ptr<JoinMarks> marks_;
  std::unique_ptr<JoinMarks> rejected_;
  std::unique_ptr<JoinMarks> active_marks_;
  std::shared_ptr<const KeyFilter> key_filter_;
  FilterUse filter_use_ = FilterUse::kFull;
  // Borrowed from the current drain between Prepare and Release.
  std::atomic<bool>* union_range_filter_used_ = nullptr;
  bool allow_union_range_filter_ = false;
  std::optional<int64_t> max_bloom_rows_;
  bool allow_bitmap_ = false;
  std::shared_ptr<const PeriodRoutes> period_routes_;
  std::optional<CompositePruning> composite_pruning_;
  std::optional<ComponentFilter> component_filter_;
};

// Whether a join emits its build's rows, and whether the unmatched ones, are the join-kind table's
// (plan::EmitsBuildRows and plan::EmitsUnmatchedBuildRows in antb1/plan/join_kind.h): one place for
// the planner, the build and the probe, which must not disagree. Such a join marks the build rows
// its probe matches and emits the rows the marks select once no part of its probe pipeline runs any
// more, so it is the sink of that pipeline (PartRightJoinOperator) rather than a node inside it.

// Whether no row can come out of a join of `kind` whose build holds `table`, whatever its probe
// input holds: a kind whose empty build empties it (plan::EmptyBuildEmptiesJoin, an inner or a semi
// join) whose table holds no row. Every other kind reads its probe input: an anti join over no row
// keeps every selected row, a null-aware anti join over an empty input every selected row (NULL
// keys included), and one over an input with a NULL key none, but it reads every row, as DuckDB
// does.
bool EmptiesJoin(plan::JoinKind kind, const JoinTable& table);

// Prepares `builds` in order and stops after the first one that empties its join (EmptiesJoin):
// every later one belongs to a join below it in the probe pipeline, whose rows could not reach the
// output. On failure every build is released. Consumer thread only.
arrow::Status PrepareBuilds(std::span<const std::shared_ptr<JoinBuild>> builds, ExecContext& ctx);
// Releases every build of `builds`.
void ReleaseBuilds(std::span<const std::shared_ptr<JoinBuild>> builds);

// The sink of a part pipeline that probes `builds` (outermost join first: their preparation order).
// Open only records the context. The first Next prepares the builds (PrepareBuilds), then opens the
// sink: no part of the pipeline runs, and the sink's part scheduler does not exist, before the
// builds are done. The builds are released when the sink's parts are done (its parts-done callback)
// and at Close, after the sink's Close, which waits for its parts. Output: the sink's. Next before
// Open or after Close: Invalid.
class BuildsFirstOperator final : public Operator {
 public:
  BuildsFirstOperator(std::unique_ptr<PartSink> sink,
                      std::vector<std::shared_ptr<JoinBuild>> builds);
  ~BuildsFirstOperator() override;

  [[nodiscard]] const std::shared_ptr<arrow::Schema>& output_schema() const override {
    return sink_->output_schema();
  }
  const BatchPartition* RequestPartitioning(int column, PartitionRequest request) override {
    return sink_->RequestPartitioning(column, request);
  }
  [[nodiscard]] std::size_t ReadyBatches(std::size_t limit, int64_t min_rows,
                                         int64_t max_rows) const override {
    return sink_opened_ ? sink_->ReadyBatches(limit, min_rows, max_rows) : 0;
  }
  arrow::Status Open(ExecContext& ctx) override;
  arrow::Result<Batch> Next() override;
  arrow::Status Close() override;

 private:
  std::vector<std::shared_ptr<JoinBuild>> builds_;
  std::unique_ptr<PartSink> sink_;  // destroyed before the builds: it may still hold their probes
  ExecContext ctx_;                 // a copy: the context of the first Next
  bool opened_ = false;
  bool sink_opened_ = false;  // the builds are prepared and the sink opened
};

// The build rows a join emits once its probe is done (EmitsBuildRows): the rows its marks select
// -- or, for a join that emits its unmatched rows (EmitsUnmatchedBuildRows), those they do not,
// and then the build's retained NULL-key rows, which are unmatched by definition -- in
// JoinTable::rows() order, then the NULL-key batches' order, in batches of at most `batch_size`
// rows. The build columns start at `build_offset`; the rest of the schema is padded with NULLs.
// A build column that was not retained is also NULL. The cursor of the part sink and of a serial
// HashJoinOperator alike. Profile: gather and emitted (the rows it emits).
class BuildRowEmitter {
 public:
  BuildRowEmitter() = default;
  BuildRowEmitter(std::shared_ptr<arrow::Schema> schema, int build_offset, bool unmatched);

  // The serial probe has already charged this batch of row references to its budget.
  void TakeScratch(std::vector<JoinRowRef> rows) { rows_ = std::move(rows); }

  // Optional, once after the marks are final. Workers gather whole keyed batches in order.
  arrow::Status StartGather(const std::shared_ptr<JoinBuild>& build, const ExecContext& ctx,
                            ProfileNode* profile);
  // The next batch of `build`'s rows, or nullopt once every one is emitted. Every batch holds rows.
  arrow::Result<std::optional<Batch>> Next(JoinBuild& build, int64_t batch_size,
                                           arrow::MemoryPool* pool, ProfileNode* profile);
  // One keyed batch after all probes finish. Workers use independent cursors.
  static arrow::Result<Batch> MarkedBatch(JoinBuild& build, std::shared_ptr<arrow::Schema> schema,
                                          int64_t begin, int64_t end, const ExecContext& ctx,
                                          int build_offset = 0, bool unmatched = false);
  void Reset(int64_t position = 0);

 private:
  arrow::Result<std::optional<Batch>> NextNullKeyed(const JoinTable& table, int64_t batch_size,
                                                    arrow::MemoryPool* pool, ProfileNode* profile);

  std::shared_ptr<arrow::Schema> schema_;
  int build_offset_ = 0;
  bool unmatched_ = false;
  int64_t position_ = 0;          // the next build row to consider emitting
  std::size_t null_chunk_ = 0;    // and the retained NULL-key batch the tail reaches afterwards
  int64_t null_row_ = 0;          // and the row of it
  std::vector<JoinRowRef> rows_;  // the refs of a batch's selected keyed rows
  std::shared_ptr<arrow::Int64Array> starts_;
  int64_t next_gather_ = 0;
  std::unique_ptr<PartScheduler<Batch>> gathers_;
};

struct JoinQuantityProbe {
  std::shared_ptr<JoinBuild> build;
  std::vector<int> keys;
  int quantity;
};
using JoinQuantityProbes = std::array<JoinQuantityProbe, 2>;

// The probe of a hash join of its build's kind: for each batch of its input (the probe side),
// JoinTable::Find of the selected rows, then the join's rows in batches of at most
// max(ExecContext::batch_size, 1) rows, resuming inside a probe batch: rows keep the probe order,
// and a probe row's matches keep the build's (part, row) order.
//
// An inner, left or full join over a keyless build is a nested loop (ADR 0040): nothing is hashed
// or looked up, and each selected probe row's candidates are every build row
// (JoinTable::FindEvery), which its residuals then decide as a hash join's decide its key's rows.
// Every path below runs on those candidates as it runs on a key's.
//
// - Inner. Output: the left input's columns, then the right input's (whichever side builds); the
//   build's columns are nullable.
//   - A build of unique keys (the 1:1 path): fully matched windows keep the probe slice.
//     A chain feeding live-column compaction can also keep densely matched windows as probe
//     slices with selections, gathering NULL build slots for misses. Otherwise, gather the
//     matching rows into a compact batch. A window without a match is skipped.
//   - Otherwise (1:N): the probe columns are taken (Take) and the build columns gathered for each
//     (probe row, match) pair; no selection.
//   - Residuals (BOOLEAN expressions over the output columns, in order): each is evaluated on the
//     rows that passed the ones before it, never on others (the selected rows are taken first),
//     and a row passes when every one is true (NULL is not): a later residual never sees a row an
//     earlier one dropped, as in a WHERE.
// - Semi and anti building on their left input, the side they preserve (EmitsBuildRows; ADR
//   0026's C2b and C2c). Output: the build's own schema object (semi) or a copy of it whose key
//   fields are nullable (anti, whose sink also emits the build rows with a NULL key), and no row at
//   all from this operator -- every batch it returns holds none. It marks the build rows that
//   matched (JoinMarks, the build's, shared by every part of the probe pipeline) and the join's
//   sink emits the marked rows (semi) or the others (anti) once no part runs any more
//   (PartRightJoinOperator). With residuals only the pairs that pass every one mark, the same
//   pairs the join building on its right would have counted as matches, so the two directions keep
//   the same rows; with alike candidates (below) a row's one pair marks its key's whole range when
//   it passes, the bits its pairs would have marked one by one. Without residuals every build row
//   of a matching key marks.
// - Semi, anti and null-aware anti (building on the right). Output: the probe's own schema object;
//   each window of at most batch_size rows of a probe batch is a slice of it, selected where it
//   keeps a row, without a selection when it keeps every row, skipped when it keeps none. Semi
//   keeps the rows with a match (each once), anti the selected rows without one, null-aware anti
//   the selected rows without one and with a non-NULL key. Over a build without rows, anti keeps
//   every selected row; over an empty build input, null-aware anti keeps every selected row, NULL
//   keys included; over a build input with a NULL key, null-aware anti keeps none, but reads its
//   whole input. In these three cases nothing is looked up.
// - Left (building on the right). Output: the probe's columns, then the build's (nullable): each
//   selected probe row with each of its matches, or once with NULL in every build column (padded)
//   when it has none, a NULL key included.
//   - Without residuals, over a build of unique keys (the 1:1 path): each window of at most
//     batch_size rows of a probe batch is a slice of it with its selection, the build's columns
//     gathered by match and NULL elsewhere; a window without a selected row is skipped.
//   - Otherwise: batches of at most batch_size slots, each a (probe row, match) pair or a padded
//     row, the probe's columns taken (Take) and the build's gathered; no selection.
// - Left (building on the left). The probe emits every passing pair and marks its build row.
//   The build tail emits the rows no probe matched, including retained NULL-key rows, with
//   NULL right columns. Both phases output the left columns first.
// - Residuals of semi, anti and left joins (BOOLEAN expressions in left-then-right column order):
//   they decide which candidates (the build rows of a probe row's key) are matches. The
//   candidate pairs go through them in chunks of at most batch_size pairs, with EvaluateExpr, each
//   chunk with only the columns the residuals read: each residual in order, on the pairs the ones
//   before it passed (NULL is false). Every pair is evaluated, with no early stop once a row has a
//   match, so whether an error comes does not depend on batch_size (unless a Limit above stops the
//   probe before it reads every row). One case skips pairs and still keeps that promise: a semi or
//   anti join with alike candidates (candidates_alike_: residuals that read the probe's columns and
//   the build's keys alone), whose rows meet only their first candidate. Every candidate of a row
//   holds its key's bytes, so its other pairs would give the residuals the same values, and the
//   first pair's outcome, an error included, is theirs (ADR 0022's E2c). A row without candidates
//   never meets a residual: anti keeps it, left pads it. Semi and anti evaluate a probe batch's
//   pairs before its first window, and a row matched when one of its pairs passed every residual.
//   Left evaluates each batch of slots before it emits it: the pairs that pass, and one padded row
//   right after the last candidate of a row none of whose candidates passed (whether one passed
//   carries over to the next batch of slots).
// - Mark (ADR 0041's decisions 12 and 13; on a right build only). Output: the probe's columns, then
//   one nullable BOOLEAN, its mark; each window of a probe batch is a slice of it with its
//   selection. The null-aware mark (an IN under OR, NOT or CASE) is TRUE on a match; else FALSE
//   over an empty build input, a NULL key's too; else NULL where the row's key is NULL or the build
//   holds a NULL key; else FALSE; it has one key and no residual. The mark (kMark, a correlated
//   EXISTS) is two-valued, never NULL: TRUE when a candidate passes every residual (they are
//   evaluated as a semi join's, alike candidates included), else FALSE, and FALSE for every row
//   over a build that holds no row.
// - One-row (a keyless build of one row, on the right). Output: the probe's columns, then the
//   build row's values (nullable); each window of a probe batch is a slice of it with its
//   selection, the values sliced from the build's OneRowValues, so a window has at most their
//   rows; a window without a selected row is skipped. Nothing is looked up.
// - Full (ADR 0037's OJ2; on a right build only). Output: the left input's columns, then the right
//   input's, every one nullable. It probes as a left join does, both paths, and marks the build row
//   of every pair it emits (every candidate without residuals, those that pass with them) in the
//   build's JoinMarks; the build rows no mark selects, then the NULL-key ones, come out after the
//   whole probe with NULL probe columns (BuildRowEmitter): from the PartRightJoinOperator sink when
//   its probe is a part pipeline, or from this operator once its input ends when it prepares its
//   own build, whose marks it then makes too.
// - A build that empties its join (EmptiesJoin): the input is never opened, and Next returns the
//   end.
//
// In a part pipeline (prepares = false), Open takes the table prepared by the operator that runs
// the pipeline (a BuildsFirstOperator, or the JoinBuild whose input the pipeline is; Invalid if
// none) and opens the input unless the table empties the join. Over a serial input (prepares =
// true), Open only records the context; the first Next prepares the build, then opens the input
// unless the table empties the join; the input's end and Close release the build -- for a FULL
// join, only once it has emitted its unmatched build rows after that end.
//
// Memory: its own vectors are charged to ExecContext::budget, its Arrow buffers come from
// ExecContext::pool. Profile: the metrics find (whenever it looks keys up), gather (the rows'
// columns: the build columns an inner or left join gathers, the probe rows it takes on a path
// other than 1:1, and the columns of candidate pairs that residuals read; the slices of a one-row
// join's values), residual, pairs (a join with residuals: the candidate pairs
// they met, an inner join's on its 1:1 and pairs paths alike, which alike candidates bring down to
// a pair per row) and, on the 1:1 path of an inner or left join, window_rows (the rows of the
// windows its build columns were gathered for, against the rows it emits).
class HashJoinOperator final : public Operator {
 public:
  struct FullJoinCounts {
    int probe_key = -1;
    int build_key = -1;
    // Bits select the four combinations of non-NULL keys: neither, probe, build, both.
    std::vector<unsigned> masks;
  };

  void UseFullJoinCounts(FullJoinCounts counts, std::shared_ptr<arrow::Schema> schema);
  // Output of a marking join that only emits build rows. Anti joins include NULL-key rows.
  static std::shared_ptr<arrow::Schema> PreservedBuildSchema(const JoinBuildSpec& spec,
                                                             bool emits_unmatched);
  // The kind is the build's. Invalid without a probe or a build; for a kind other than inner, semi
  // or anti building on the left (not implemented); for an anti one over a keyed build that did not
  // keep its NULL keys; for a one-row join over a build with keys, or a kind other than one-row,
  // inner, left or full over a keyless one;
  // for a null-aware anti join of other than one key; for residuals on a null-aware anti or a
  // one-row join; for probe keys (columns of the probe's output, one per build key) outside the
  // probe's output or of another type than their build key; and for a residual that is not BOOLEAN
  // or reads a column outside the probe's and the build's columns.
  static arrow::Result<std::unique_ptr<HashJoinOperator>> Make(std::unique_ptr<Operator> probe,
                                                               std::shared_ptr<JoinBuild> build,
                                                               std::vector<int> probe_keys,
                                                               plan::BuildSide build_side,
                                                               std::vector<plan::ExprPtr> residual,
                                                               bool prepares);
  ~HashJoinOperator() override;

  // The only build column an immediate grouped aggregate reads. Such a consumer can use a
  // selection over the original probe columns instead of taking the matched rows into a batch.
  void UseGroupedLookup(int field) { grouped_lookup_ = field; }
  // The probe chain ends at a grouped compute that compacts only live input columns.
  void KeepDenseProbe() { keep_dense_probe_ = true; }
  // The planner verified that only probe columns are needed above this lookup.
  void AllowProbeMask() { allow_probe_mask_ = true; }

  // The next LEFT join prepares its build before this probe starts. Within a ready wave,
  // keep only probe rows with a positive quantity from either unique build.
  void UseJoinedQuantityFilter(std::shared_ptr<JoinBuild> other, std::vector<int> other_keys,
                               int quantity, int other_quantity) {
    quantity_filter_.emplace(JoinedQuantityFilter{.other = std::move(other),
                                                  .other_keys = std::move(other_keys),
                                                  .quantity = quantity,
                                                  .other_quantity = other_quantity});
  }

  // The two builds are prepared by joins above the aggregate this anti probe feeds.
  void UseEarlyQuantityFilter(std::shared_ptr<const JoinQuantityProbes> probes) {
    early_quantity_filter_ = std::move(probes);
  }

  [[nodiscard]] const std::shared_ptr<arrow::Schema>& output_schema() const override {
    return schema_;
  }
  void SetMayStopEarly() override {
    if (full_counts_) {
      return;
    }
    bounded_consumer_ = true;
    input_->SetMayStopEarly();  // The build is drained before probing.
  }
  [[nodiscard]] std::size_t ReadyBatches(std::size_t limit, int64_t min_rows,
                                         int64_t max_rows) const override;
  arrow::Status Open(ExecContext& ctx) override;
  arrow::Result<Batch> Next() override;
  arrow::Status Close() override;

 private:
  // The selected rows of a probe batch that a semi, anti, null-aware anti or one-row probe keeps,
  // decided per run from the build (Start): those with a match (semi), those without one (anti),
  // those without one and with a non-NULL key (null-aware anti), every one (one-row; anti over no
  // build row; null-aware anti over an empty build input) or none (null-aware anti over a build
  // input with a NULL key). An inner or a left probe looks up as kMatched does.
  enum class Keep : std::uint8_t { kMatched, kUnmatched, kUnmatchedNotNull, kAll, kNone };
  // What a mark join marks every row with, decided per run from the build (Start, ADR 0041's
  // decision 12). Null-aware: FALSE over an empty build input, a NULL key included; NULL over a
  // build input of NULL keys alone; else a lookup: TRUE on a match, else NULL where the row's key
  // is NULL or the build holds a NULL key, else FALSE. Two-valued (kMark): FALSE over a build that
  // holds no row; else a lookup: TRUE on a match that passes every residual, else FALSE.
  enum class MarkMode : std::uint8_t { kFalse, kNull, kLookup };

  HashJoinOperator(std::unique_ptr<Operator> probe, std::shared_ptr<JoinBuild> build,
                   std::vector<int> probe_keys, plan::BuildSide build_side,
                   std::vector<plan::ExprPtr> residual, bool prepares,
                   std::shared_ptr<arrow::Schema> schema);

  // Takes the table (prepared first when prepares_) and opens the input unless the table empties
  // the join.
  arrow::Status Start();
  // The next probe batch with selected rows and its matches (none when nothing is looked up), or
  // the end of the input.
  arrow::Status Pull();
  // Moves first into an ordered wave when the input has already materialized eligible
  // successors. On the serial path the caller retains first and the input cursor stays put.
  arrow::Status StartReadyProbes(Batch& first);
  arrow::Result<Batch> ProbeReady(const Batch& input) const;
  arrow::Result<Batch> ProbeQuantityFilter(const Batch& input, std::span<const JoinMatches> matches,
                                           const JoinColumns& other,
                                           MemoryReservation& memory) const;
  arrow::Status FilterProbeQuantities(Batch& input);
  arrow::Result<std::shared_ptr<arrow::BooleanArray>> QuantitySelection(const Batch& input) const;
  arrow::Status FindMatches(const Batch& in, arrow::ArrayVector& keys,
                            std::vector<JoinMatches>& matches, MemoryReservation& memory) const;
  arrow::Result<Batch> LeftWindow(const Batch& input, int64_t begin,
                                  std::span<const JoinMatches> matches,
                                  std::vector<JoinRowRef>& refs, MemoryReservation& memory,
                                  std::shared_ptr<arrow::BooleanArray> selection) const;
  // The next output of the current probe batch, by the join's kind: on the 1:1 path or the 1:N
  // path of an inner join, on the 1:1 path (NextLeftWindow) or the other one (NextPadded) of a
  // left join, of a semi, anti or null-aware anti join (NextSelected, after EvaluatePairs when it
  // has residuals), of a mark join (NextMarked, after EvaluatePairs for a kMark with residuals) or
  // of a one-row join: a batch, or nothing (no row came out of a window, a batch of slots or the
  // residuals; batch_ is cleared at its end).
  arrow::Result<std::optional<Batch>> NextOutput();
  std::array<std::uint64_t, 3> CountFullProbe(int probe_key, const Batch& input,
                                              std::span<const JoinMatches> matches) const;
  arrow::Result<Batch> NextFullJoinCounts(const FullJoinCounts& count_plan);
  arrow::Result<std::optional<Batch>> NextWindow();
  // A unique direct table can emit a probe selection or dense tuple IDs in one pass.
  [[nodiscard]] bool CanUseDirectLookup() const;
  arrow::Result<std::optional<Batch>> NextDirectWindow();
  arrow::Result<std::optional<Batch>> TupleIdWindow(int field, int64_t begin, int64_t rows,
                                                    const arrow::BooleanArray* selection);
  // The matched rows of a window with enough misses to justify copying the probe: NextWindow's
  // other half, which gathers the build for the whole window and masks the rest off (ADR 0026's
  // C8).
  arrow::Result<std::optional<Batch>> CompactWindow(int64_t begin,
                                                    std::span<const JoinMatches> matches,
                                                    int64_t matched,
                                                    std::span<const JoinRowRef> table_rows);
  arrow::Result<std::optional<Batch>> NextPairs();
  arrow::Result<std::optional<Batch>> NextSelected();
  // Whether row `row` of the current probe batch matched: one of its pairs passed every residual
  // where EvaluatePairs ran (passed_), else it has a candidate (matches_).
  [[nodiscard]] bool Matched(int64_t row) const {
    if (evaluated_) {
      return passed_[static_cast<std::size_t>(row)] != 0;
    }
    const JoinMatches& m = matches_[static_cast<std::size_t>(row)];
    return m.end > m.begin;
  }
  arrow::Result<std::optional<Batch>> NextOneRow();
  // A mark join's window (null-aware or not): the probe's columns and selection, then the mark.
  arrow::Result<std::optional<Batch>> NextMarked();
  // A join that emits its build rows: marks the build rows the current probe batch matched, the
  // whole batch at once, and returns no batch. With residuals it walks the batch's candidate pairs
  // as EvaluatePairs does and marks the build row of each pair that passes (an alike row's one
  // pair marks its whole range); without them it marks every candidate of every row, which Find
  // left empty for a row that is not selected.
  arrow::Result<std::optional<Batch>> MarkMatches();
  arrow::Result<std::optional<Batch>> NextLeftWindow();
  arrow::Result<std::optional<Batch>> NextPadded();
  // The next window of at most `limit` rows of the current probe batch, from window_ on: its first
  // row and its rows; nullopt (batch_ cleared) at the batch's end.
  std::optional<std::pair<int64_t, int64_t>> NextRange(int64_t limit);
  // The probe batch's selection of rows [begin, begin + rows): nullptr when it selects every one,
  // nullopt when it selects none.
  [[nodiscard]] arrow::Result<std::optional<std::shared_ptr<arrow::BooleanArray>>> SelectionOf(
      int64_t begin, int64_t rows) const;
  // Whether row `row` of the current probe batch is selected (a NULL selection value is not).
  [[nodiscard]] bool Selected(int64_t row) const;
  // The next slots of the current probe batch, from (row_, taken_) on, at most batch_size_ (and
  // 2^32 - 1) of them, in probe_rows_ and build_rows_: one per candidate pair (a probe row and a
  // build row of its key; with alike candidates, a row's first only) and, for a left join, one for
  // each selected row without a candidate (a
  // padded row: its build row's chunk is kNoChunk); for a left join with residuals, last_ marks
  // the slot of each row's last candidate. Their number: 0 at the batch's end.
  // A shared-candidate marking probe passes its finalized survivor bitmap as `active`.
  arrow::Result<int64_t> NextSlots(std::span<const std::uint8_t> already_matched = {},
                                   bool first_only = false, const JoinMarks* active = nullptr);
  // The pairs among slots [0, count) that pass every residual: their number, and their slots, in
  // order, at the front of pair_slots_. The residuals read batches of pairs (PairBatch), each
  // narrowed to the pairs that passed the ones before. A left join's padded slots are no pairs, so
  // the vectors of pairs hold room for the candidates among the slots only.
  arrow::Result<int64_t> PassingSlots(int64_t count);
  // The batch (pair_schema_) of the pairs pair_rows_ and pair_builds_ [0, pairs): the probe's
  // columns that the residuals read, taken, then the build's, gathered.
  arrow::Result<std::shared_ptr<arrow::RecordBatch>> PairBatch(int64_t pairs);
  // A semi, anti or mark join with residuals: passed_ of the current probe batch, from all its
  // pairs (one per row with alike candidates, or until a match if later tests cannot fail).
  arrow::Status EvaluatePairs();
  // A left join with residuals: slots [0, count) without the pairs that failed, but for the last
  // candidate of a row none of whose pairs passed, which becomes a padded row; `passing` passing
  // slots (PassingSlots); `continues`: the first slot's row had candidates in the slots before.
  // The slots kept, at the front of probe_rows_ and build_rows_.
  arrow::Result<int64_t> KeepPassingOrPadded(int64_t count, int64_t passing, bool continues);
  // The probe batch's columns of rows `rows` (a Take).
  arrow::Result<arrow::ArrayVector> TakeProbe(std::span<const std::uint32_t> rows);
  enum class GroupedLookupMode { kOrdinary, kWindow, kDirect };
  [[nodiscard]] GroupedLookupMode ChooseGroupedLookup() const;
  arrow::Result<Batch> GroupedWindow(int field, int64_t begin, std::span<const JoinMatches> matches,
                                     int64_t matched);
  arrow::Result<std::optional<Batch>> NextGroupedValues();
  arrow::Result<Batch> AssembleGroupedValues(int field, int64_t begin, int64_t rows,
                                             int64_t matched,
                                             const std::shared_ptr<arrow::Buffer>& values,
                                             const std::shared_ptr<arrow::Buffer>& mask);
  arrow::Result<arrow::ArrayVector> LookupColumns(int field, std::shared_ptr<arrow::Array> values);
  // The build's columns of build_rows_[0, rows).
  template <bool kWithNulls>
  arrow::Result<arrow::ArrayVector> GatherBuild(int64_t rows) const {
    return GatherBuild<kWithNulls>(std::span(build_rows_).first(static_cast<std::size_t>(rows)));
  }
  // Pass the probe columns only when aligned with refs, one row per match with no padding.
  template <bool kWithNulls>
  arrow::Result<arrow::ArrayVector> GatherBuild(
      std::span<const JoinRowRef> refs,
      std::span<const std::shared_ptr<arrow::Array>> matched_probe = {}) const;
  // The output batch of these probe and build columns.
  std::shared_ptr<arrow::RecordBatch> Assemble(const arrow::ArrayVector& probe,
                                               const arrow::ArrayVector& build, int64_t rows) const;
  // `out` after the residuals: its rows that pass every one, without a selection; nothing when
  // none passes.
  arrow::Result<std::optional<Batch>> ApplyResiduals(Batch out);
  // The input ended, or the build holds no row: what the run holds goes.
  void End();

  std::unique_ptr<Operator> input_;
  std::shared_ptr<JoinBuild> build_;
  std::vector<int> probe_keys_;
  plan::BuildSide build_side_;
  std::vector<plan::ExprPtr> residual_;
  bool prepares_;
  struct JoinedQuantityFilter {
    std::shared_ptr<JoinBuild> other;
    std::vector<int> other_keys;
    int quantity;
    int other_quantity;
  };
  std::optional<JoinedQuantityFilter> quantity_filter_;
  std::shared_ptr<const JoinQuantityProbes> early_quantity_filter_;
  enum class EarlyQuantityMode : std::uint8_t { kSample, kFilter, kBypass };
  EarlyQuantityMode early_quantity_mode_ = EarlyQuantityMode::kSample;
  std::optional<int> grouped_lookup_;
  GroupedLookupMode grouped_mode_ = GroupedLookupMode::kOrdinary;
  arrow::ArrayVector lookup_placeholders_;
  std::shared_ptr<arrow::Schema> schema_;
  plan::JoinKind kind_;  // the build's
  // A semi, anti or left join with residuals: the columns they read, the probe's, then the build's,
  // each in order, are the columns of a batch of candidate pairs (pair_schema_), which
  // pair_residual_ (residual_ over those columns) reads. Empty, and nullptr, otherwise.
  // EmitsBuildRows: it marks the build rows it matches. A semi or anti join building on its left
  // emits no row of its own (its sink emits the marked build rows); a FULL join emits its pairs
  // and padded rows as a left join does (EmitsProbeAndBuildRows).
  bool emits_build_;
  // A FULL or preserved LEFT join that prepares its own build (a serial probe): it makes its own
  // marks and, once its input ends, emits the build rows no probe row matched through tail_rows_
  // before it releases the build (ADR 0037's OJ2).
  bool own_tail_ = false;
  bool keep_dense_probe_ = false;
  bool allow_probe_mask_ = false;
  bool direct_lookup_ = false;
  bool bounded_consumer_ = false;
  bool tailing_ = false;  // its input ended and tail_rows_ is emitting
  std::optional<FullJoinCounts> full_counts_;
  bool full_counts_emitted_ = false;
  BuildRowEmitter tail_rows_;
  std::vector<int> pair_probe_;  // columns of the probe's output
  std::vector<int> pair_build_;  // columns of the build's schema
  std::shared_ptr<arrow::Schema> pair_schema_;
  std::vector<plan::ExprPtr> pair_residual_;
  // A semi, anti or mark join whose residuals read no build column but its keys, over keys that
  // compare by bytes, with deterministic residuals (ADR 0022's E2c): a probe row's candidates are
  // the rows of its key, which hold its key bytes in every key column, and each pair carries the
  // row's own probe columns, so every pair gives the residuals the same values -- and the same
  // true, false, NULL or error -- as the first. NextSlots gives such a row one slot, its first
  // candidate; MarkMatches marks the row's whole range when that pair passes. A fact of the plan,
  // the same in every part's probe.
  bool candidates_alike_ = false;
  bool may_stop_at_match_ = false;

  ExecContext ctx_;  // a copy: the context of the first Next of a probe that prepares its build
  int64_t batch_size_ = 1;
  bool opened_ = false;
  bool started_ = false;       // Start succeeded
  bool input_opened_ = false;  // its Open was called: Close closes it
  bool done_ = false;          // the input ended, or the build empties the join
  Keep keep_ = Keep::kMatched;
  MarkMode mark_mode_ = MarkMode::kLookup;  // a null-aware mark join's
  std::shared_ptr<const JoinTable> table_;
  std::shared_ptr<const JoinColumns> columns_;       // the table's, for PairBatch and GatherBuild
  std::shared_ptr<const OneRowValues> values_;       // a one-row join's
  Batch batch_;                                      // the probe batch being joined (no data: none)
  std::vector<std::shared_ptr<arrow::Array>> keys_;  // batch_'s key columns
  std::vector<JoinMatches> matches_;  // the matches of batch_'s rows (with residuals: candidates)
  int64_t row_ = 0;                   // 1:N and slots: the next probe row,
  std::uint32_t taken_ = 0;           // and how many of its matches were emitted
  int64_t window_ = 0;  // 1:1, semi, anti, null-aware anti, one-row: the next window's first row
  bool evaluated_ = false;   // a semi, anti or mark join: passed_ holds batch_'s rows
  JoinRowRef single_row_{};  // first passing candidate, retained until this probe row is complete
  bool row_passed_ = false;  // a left join with residuals: a pair of row_ passed in earlier slots
  std::vector<std::uint32_t> probe_rows_;  // an output batch's probe rows, or the slots'
  std::vector<JoinRowRef> build_rows_;     // and build rows
  std::vector<std::uint8_t> last_;         // per slot: its row's last candidate
  std::vector<std::uint8_t> passed_;       // per row of batch_: one of its pairs passed
  // Per slot, its build row's position in JoinTable::rows(), which is what a mark addresses:
  // build_rows_ holds the JoinRowRef that position resolved to and no reverse map exists, so a
  // join that emits its build rows keeps the position too. Empty for every other join.
  std::vector<std::uint32_t> build_positions_;
  JoinMarks* marks_ = nullptr;  // the build's, while it holds its table; only when emits_build_
  // A marking probe's return value: no row, of its output schema, made once per run. It returns one
  // per probe batch rather than draining the part in a single Next, so that RunPart gets to look at
  // the part's stop flag between batches -- an early stop and the scheduler's out-of-memory retry
  // both wait for whatever is in flight, and a row group of the side such a join probes is large.
  std::shared_ptr<arrow::RecordBatch> empty_;
  std::vector<std::uint32_t> pair_rows_;   // a batch of pairs' probe rows,
  std::vector<JoinRowRef> pair_builds_;    // build rows
  std::vector<std::uint32_t> pair_slots_;  // and slots (after PassingSlots: those that passed)
  MemoryReservation memory_;               // matches_ and the vectors from probe_rows_ on
  MemoryReservation ready_memory_;         // the bounded array of batch references
  // Inputs while workers are in flight. LEFT joins consume the whole wave into these same
  // slots before exposing its output as ready input for another join.
  std::vector<Batch> ready_batches_;
  std::size_t next_ready_ = 0;
  std::unique_ptr<PartScheduler<Batch>> ready_probes_;  // joined before the inputs or build go
};

class GroupedFullJoinCountsOperator final : public Operator {
 public:
  using Handoff = PartGroupAggregateOperator::TableHandoff;
  using MakeFallback = std::function<arrow::Result<std::unique_ptr<Operator>>(ProfileNode*)>;
  GroupedFullJoinCountsOperator(std::unique_ptr<Operator> probe, std::unique_ptr<Operator> build,
                                std::unique_ptr<Handoff> probe_tables,
                                std::unique_ptr<Handoff> build_tables,
                                HashJoinOperator::FullJoinCounts counts,
                                std::shared_ptr<arrow::Schema> schema, MakeFallback make_fallback);
  [[nodiscard]] const std::shared_ptr<arrow::Schema>& output_schema() const override {
    return schema_;
  }
  arrow::Status Open(ExecContext& ctx) override;
  arrow::Result<Batch> Next() override;
  arrow::Status Close() override;

 private:
  arrow::Result<Batch> CountGroups();
  std::unique_ptr<Handoff> probe_tables_;
  std::unique_ptr<Handoff> build_tables_;
  std::unique_ptr<Operator> probe_;
  std::unique_ptr<Operator> build_;
  HashJoinOperator::FullJoinCounts counts_;
  std::shared_ptr<arrow::Schema> schema_;
  MakeFallback make_fallback_;
  std::unique_ptr<Operator> fallback_;
  ExecContext* ctx_ = nullptr;
  bool probe_opened_ = false;
  bool build_opened_ = false;
  bool emitted_ = false;
};

// A join that emits its build rows (EmitsBuildRows; ADR 0026's C2b) as the sink of its own probe
// pipeline: the join is where that pipeline ends, so whatever is above it is serial, as above every
// other PartSink. Parts run ahead on ExecContext::executor, at most 2 * threads of them at a time;
// each part's probe marks the build rows it matched. A semi or an anti join building on its left
// input emits no row of its own, so this hands nothing on while the parts run; a FULL join's parts
// emit their pairs and padded rows (EmitsProbeAndBuildRows, ADR 0037's OJ2), which this hands on in
// part order, as PartUnionOperator does. Once every part is in, the marks are final and this emits
// the build rows they select (BuildRowEmitter), in JoinTable::rows() order -- part order within a
// partition, so the same rows in the same order for any number of threads -- in batches of at most
// max(ExecContext::batch_size, 1) rows. Output: the probe operator's schema (the build's for a
// semi or anti join; the probe's then the build's, every field nullable, for a FULL join).
//
// Its parts are done only once it has emitted the last of those rows, not when its scheduler
// drains: the marks and the rows it reads belong to the build, which its parts-done callback
// releases (BuildsFirstOperator). A failed run does not call it.
//
// Memory: the marks, the table and its columns are the build's; the gathered batches come from
// ExecContext::pool, and a FULL join's parts' batches are held until handed on, within the window.
// Profile: the metrics part_time and wait, as the other sinks', and gather and emitted (the build
// rows it emits after the probe).
class PartRightJoinOperator final : public PartSink {
 public:
  // `pipeline` is the join's own probe pipeline of `num_parts` parts, whose top is the join's probe
  // operator; `schema` its output schema; `build` the join's build, on `build_side`, which the
  // operator above prepares (BuildsFirstOperator) before this one opens.
  PartRightJoinOperator(PartPipeline pipeline, int64_t num_parts,
                        std::shared_ptr<arrow::Schema> schema, std::shared_ptr<JoinBuild> build,
                        plan::BuildSide build_side);
  struct ProbePhase {
    std::shared_ptr<const PartPipeline> pipeline;
    int64_t parts = 0;
    std::vector<std::shared_ptr<JoinBuild>> auxiliary_builds;
    bool keep_matched = false;
  };
  void SetProbeChain(std::vector<std::shared_ptr<JoinBuild>> first_builds,
                     std::vector<ProbePhase> probes) {
    first_builds_ = std::move(first_builds);
    probes_ = std::move(probes);
  }
  ~PartRightJoinOperator() override;

  [[nodiscard]] const std::shared_ptr<arrow::Schema>& output_schema() const override {
    return schema_;
  }
  arrow::Status Open(ExecContext& ctx) override;
  arrow::Result<Batch> Next() override;
  arrow::Status Close() override;

 private:
  using PartBatches = std::shared_ptr<std::vector<Batch>>;

  std::shared_ptr<const PartPipeline> pipeline_;
  int64_t num_parts_;
  std::shared_ptr<arrow::Schema> schema_;
  std::shared_ptr<JoinBuild> build_;
  // Parts of a FULL join or a LEFT join building on the left can hand on their own rows.
  // Those rows are collected per part and handed on
  // in part order before the build rows; otherwise a part that hands one on is an error.
  bool hands_on_ = false;
  void StartProbe(const std::shared_ptr<const PartPipeline>& pipeline, int64_t count);
  arrow::Status FinishProbePhase();
  std::vector<std::shared_ptr<JoinBuild>> first_builds_;
  std::vector<ProbePhase> probes_;
  std::size_t phases_started_ = 0;
  BuildRowEmitter emitter_;
  ExecContext context_;
  PartBatches current_;   // the batches of the part being handed on
  std::size_t next_ = 0;  // and the next of them
  bool probed_ = false;   // every part is in: the marks are final and emitting has begun
  bool ended_ = false;    // the last row was handed on (or the run failed)
  std::unique_ptr<PartScheduler<PartBatches>> scheduler_;
};

}  // namespace antb1::exec
