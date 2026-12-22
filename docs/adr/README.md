# Architecture decision records

This directory records the architecturally significant decisions of antb1 in Michael Nygard's format
([ADR 0001](0001-record-architecture-decisions.md)). Add a new record as `<NNNN>-<short-title>.md` with the next number,
in the same PR as the change it justifies, and list it below; `pixi run lint` checks that this index is complete.

The one exception, from ADR 0001's update of 2026-10-02: a design ADR that the maintainer asks for ahead of the code
may land first, in a docs-only PR (0013, 0019, 0021-0025).

| ADR | Title | Status |
| --- | --- | --- |
| [0001](0001-record-architecture-decisions.md) | Record architecture decisions | Accepted |
| [0002](0002-toolchain-pixi-conda-forge.md) | Toolchain: pixi and conda-forge, Clang 23 primary, GCC 15 compatibility leg | Accepted |
| [0003](0003-engine-architecture.md) | Engine architecture | Proposed |
| [0004](0004-types-null-overflow-semantics.md) | Types, NULL and overflow semantics | Accepted |
| [0005](0005-error-boundary.md) | Error boundary and exit codes | Accepted |
| [0006](0006-test-strategy-and-data-policy.md) | Test strategy and data policy | Accepted |
| [0007](0007-ai-agents.md) | AI coding agents | Accepted |
| [0008](0008-parser-and-unparser.md) | Hand-written parser with an unparser and a round-trip property | Accepted |
| [0009](0009-ci-and-governance.md) | CI and repository governance | Accepted |
| [0010](0010-grouped-aggregation.md) | Grouped aggregation | Accepted |
| [0011](0011-sorting-and-top-n.md) | Sorting and top-N | Accepted |
| [0012](0012-scalar-expressions.md) | Scalar expressions | Accepted |
| [0013](0013-parallel-execution.md) | Parallel execution over row groups | Accepted |
| [0014](0014-two-level-aggregation.md) | Two-level aggregation with skew-aware partitioning | Proposed |
| [0015](0015-query-profiles.md) | Query profiles and `explain --analyze` | Proposed |
| [0016](0016-late-materialization.md) | Late materialization of top-N columns | Proposed |
| [0017](0017-allocator-keeps-memory.md) | The allocator keeps the memory a query frees | Proposed |
| [0018](0018-dependent-group-keys.md) | GROUP BY keys that are functions of other keys | Proposed |
| [0019](0019-own-aggregation-hash-table.md) | An aggregation hash table of our own | Proposed |
| [0020](0020-filter-pushdown.md) | Filter pushdown into the scan | Proposed |
| [0021](0021-decimal-semantics.md) | DECIMAL semantics as in DuckDB | Accepted |
| [0022](0022-joins-and-query-blocks.md) | Joins, query blocks and uncorrelated subqueries | Accepted |
| [0023](0023-unnesting.md) | Correlated subqueries as dependent joins, unnested by the optimizer | Accepted |
| [0024](0024-several-errors-per-query.md) | Several errors per query, scheduled for later | Proposed (deferred) |
| [0025](0025-values-table-constructor.md) | The VALUES table constructor, postponed | Postponed |
| [0026](0026-join-performance.md) | Join performance: build sides, right-sided joins and cost-based order | Accepted |
| [0027](0027-string-views.md) | Short strings inline: the view layout for VARCHAR | Proposed (deferred) |
| [0028](0028-dictionary-group-keys.md) | Grouping a Parquet dictionary instead of its rows | Rejected |
| [0029](0029-dynamic-join-filters.md) | Dynamic join filters: the build side's keys at the probe's scan | Accepted |
| [0030](0030-shared-sub-plans.md) | Shared sub-plans: computing an identical sub-plan once | Accepted |
| [0031](0031-runtime-knobs.md) | Runtime knobs: a decision switchable without a rebuild, globally and per operator | Proposed |
| [0032](0032-aggregate-placement.md) | Aggregate placement: computing a grouped aggregate below the join that reads it | Accepted |
| [0033](0033-standalone-static-binary.md) | A standalone static binary for releases and performance work | Proposed |
| [0034](0034-licence-and-static-sources.md) | The project licence and the sources of the static binary | Proposed |
| [0035](0035-github-releases.md) | Tagged GitHub releases of the standalone binary | Proposed |
| [0036](0036-union-all.md) | UNION ALL: compound queries and an n-ary plan node | Accepted |
| [0037](0037-tpcds-roadmap.md) | A roadmap to the 99 queries derived from TPC-DS | Proposed |
| [0038](0038-grouping-sets.md) | Grouping sets: ROLLUP, CUBE and GROUPING SETS in two levels | Accepted |
| [0039](0039-set-operations.md) | Set operations: UNION, INTERSECT and EXCEPT in one n-ary node | Proposed |
| [0040](0040-nested-loop-joins.md) | Nested-loop joins and cross products | Accepted |
| [0041](0041-subqueries-and-decorrelation.md) | Subqueries and full decorrelation | Proposed |
| [0042](0042-arrow-26.md) | Apache Arrow 26 | Proposed |
| [0043](0043-window-functions.md) | Window functions: phase 9 and the remaining standard SQL syntax | Proposed |
| [0044](0044-dphyp-join-order.md) | Cost-based join ordering after unnesting with DPhyp | Proposed |
| [0045](0045-planner-tracing.md) | Trace planner decisions and plan history | Proposed |
| [0046](0046-distributed-execution.md) | Distributed execution over shared Parquet files | Proposed |
| [0047](0047-interactive-sql-workspace.md) | Interactive SQL workspace for Parquet exploration | Proposed |
| [0048](0048-interactive-optimizer-debugger.md) | Interactive optimizer debugger | Proposed |
