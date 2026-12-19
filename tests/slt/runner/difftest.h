#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <optional>
#include <ranges>
#include <span>
#include <string>
#include <vector>

#include "antb1/common/knobs.h"

#include "engine.h"
#include "query_gen.h"
#include "supported_features.h"

// `antb1-slt diff`: the random differential test. Generated queries (query_gen.h) run on antb1
// and on the DuckDB oracle; the results are compared with the slt comparator (canonical.h:
// canonical text, R columns with a relative tolerance of 1e-9, rowsort for projections).
//
// Per query:
//   - antb1 Unsupported: a failure if the query uses only supported features; otherwise counted
//     (per feature outside the supported set) and not a failure;
//   - another antb1 query error (parse, bind, io, execution, memory) for a query outside the
//   supported
//     set: counted as "rejected" and listed, not a failure (the target grammar promises
//     Unsupported there; the sql unit tests own that contract);
//   - any other antb1 error (internal errors always), a DuckDB error, different column types
//     (the engine type names, e.g. HUGEINT vs BIGINT or DECIMAL(15,2) vs DECIMAL(16,2), not only
//     I/R/D/T) or different results: a failure. The generator only writes SQL that DuckDB
//     accepts, so the oracle runs every query, also those antb1 does not support (a DuckDB error
//     is a generator bug);
//   - but a DuckDB internal error ("INTERNAL Error", an assertion inside DuckDB) is a DuckDB bug:
//     the case asks the `oracle_retries` instead, in order, each running fewer of DuckDB's
//     optimizers (DuckDbEngine::Optimizers), and is compared with the first that answers, which
//     also answers the comparison's further queries. Such a case is counted and listed in a NOTE;
//     if no retry answers, it fails as a DuckDB bug, as any other DuckDB internal error does.
//   - with knob variants, a successful comparison also requires a byte-identical answer from
//     the selected antb1 variant. A replay error always fails, even outside the supported set.
// A failure prints the seed, the case index, the features, the SQL, at most 5 differing rows and
// the repro: `ANTB1_DIFF_SEED=<seed> ANTB1_DIFF_ONLY=<index> pixi run diff-random` over the tables
// of that task, and the command line with `--only <index>`. With `redact` it prints no SQL and no
// values: only features, column types, row counts, the first differing row and the sha256 of each
// side's canonical block.

namespace antb1::slt {

struct KnobVariant {
  std::vector<KnobId> disabled;
  std::unique_ptr<Engine> engine;
};

struct DiffOptions {
  uint64_t count = 0;
  std::optional<uint64_t> only;  // run just this query index (whatever the shard)
  // Run only the indexes i of 0..count-1 with i % shard_count == shard_index: one of shard_count
  // interleaved slices of the same queries, so that several tests share a seed's run (antb1-slt
  // diff --shard K/N) and each slice draws from every part of it.
  uint64_t shard_index = 0;
  uint64_t shard_count = 1;
  bool redact = false;
  // The tables are those of `pixi run diff-random` (tests/slt/tables.txt), which then reproduces
  // a case with ANTB1_DIFF_SEED and ANTB1_DIFF_ONLY.
  bool pixi_repro = true;
  // Arguments forwarded after `pixi run diff-random` to reproduce the generator and sessions.
  std::string pixi_args;
  std::string command;        // the antb1-slt command line without --redact and --only (repro)
  uint64_t max_reports = 10;  // failures reported in full; the rest are only counted
  // Replay each answer on one of these sessions, selected by seed and original case index.
  std::span<const KnobVariant> knob_variants;

  // Listing and execution must visit the same original indexes. Count offsets from
  // the first index so --only can select UINT64_MAX without computing its successor.
  [[nodiscard]] auto CaseIndices() const {
    uint64_t size = 1;
    if (!only) {
      size = shard_index < count ? 1 + ((count - 1 - shard_index) / shard_count) : 0;
    }
    return std::views::iota(uint64_t{0}, size) |
           std::views::transform([first = only.value_or(shard_index),
                                  step = shard_count](uint64_t i) { return first + (i * step); });
  }

  // Global switches individually and together. For a single case, prepare only
  // the set it would have drawn from the full run.
  [[nodiscard]] std::vector<std::vector<KnobId>> KnobSets(const QueryGenerator& generator) const;
};

struct DiffStats {
  uint64_t queries = 0;
  uint64_t supported = 0;         // queries that use only supported features
  uint64_t target = 0;            // queries drawn from the full target grammar
  uint64_t compared = 0;          // antb1 answered and was compared with DuckDB
  uint64_t unsupported = 0;       // antb1 Unsupported answers outside the supported set
  uint64_t answered_outside = 0;  // compared queries that use features outside the supported set
  uint64_t rejected = 0;          // antb1 query errors (not Unsupported) outside the supported set
  std::vector<uint64_t> rejected_cases;  // the first few indexes, for the summary
  uint64_t oracle_retried = 0;           // cases a retry answered, after a DuckDB internal error
  std::vector<uint64_t> oracle_retried_cases;  // the first few indexes, for the summary
  uint64_t failed = 0;
  uint64_t knob_replays = 0;
  struct KnobCounts {
    uint64_t requested = 0;
    uint64_t applied = 0;
    std::optional<uint64_t> first_applied;
  };
  std::array<KnobCounts, static_cast<std::size_t>(KnobId::kCount)> knobs{};
  // For every Unsupported answer: +1 for each of its features outside the supported set.
  std::array<uint64_t, kFeatureCount> unsupported_by_feature{};
};

// Runs the queries [0, options.count), or just options.only, and appends the report (failures and
// summary lines, ending with "DIFF: PASS|FAIL ...") to `out`. `oracle_retries` answer, in order, a
// case `oracle` fails with an internal error.
DiffStats RunDiff(const QueryGenerator& generator, Engine& antb1, Engine& oracle,
                  const DiffOptions& options, std::string& out,
                  std::span<Engine* const> oracle_retries = {});

}  // namespace antb1::slt
