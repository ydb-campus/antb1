# 46. Distributed execution over shared Parquet files

Date: 2026-12-20

## Status

Proposed

## Context

One antb1 process currently parses, binds, optimizes and executes a statement. A large query can use many
threads but only one machine's CPU and memory. Several machines can already see the same Parquet files.
We want one invocation to use those machines together and return one answer.

[ADR 0013](0013-parallel-execution.md) gives us a unit of work, one nonempty row group, and an ordering
contract. It also gives us a useful test of the design. Splitting a table among machines and adding their
answers would count a distinct key once per machine, lose matches between join inputs on different machines
and change the rounding of DOUBLE sums. Sending every decoded row to the submitting process would concentrate
the largest joins and hash tables there.

The current logical tree contains live table handles and execution settings. The physical tree owns mutable
operators, factories and buffers. We need an explicit representation of work that can cross a process boundary,
including which rows each consumer must see and in what order.

## Decision

Use the existing CLI as a **dedicated, per-query controller** and long-lived instances of the same binary as
**workers**. The controller compiles the statement, assigns work, schedules dependencies and owns the outcome.
Workers read shared storage, execute fragments and exchange data directly. Any worker can run the final stage.
The controller receives the result and formats it using the existing output path.

For example, two workers can read different parts, exchange rows by key and merge results on the first worker.

```mermaid
flowchart TD
  C[CLI controller] -. fragments and tasks .-> A[Worker A]
  C -. fragments and tasks .-> B[Worker B]
  P[(Shared Parquet files)] -->|assigned parts| A
  P -->|assigned parts| B
  A <-->|hash exchange| B
  B -->|partial results| A
  A -->|final rows| C
```

### Invocation and membership

The proposed interface starts one worker on each machine. For example, on the first of three hosts run

```sh
antb1 worker --listen 10.0.0.11:9000 --source-root /mnt/data --threads 16 --memory-limit 32GB
```

From a machine with the same files mounted under `/data`, submit a statement with

```sh
antb1 query --source-root /data \
  --worker 10.0.0.11:9000 --worker 10.0.0.12:9000 --worker 10.0.0.13:9000 \
  --table 'sales=sales/*.parquet' \
  -c 'SELECT region, SUM(amount) FROM sales GROUP BY region ORDER BY 2 DESC LIMIT 10'
```

Use repeated `--worker` or `--workers-file` with one endpoint per line. Reject conflicting options, duplicate
workers and an empty explicit list. Without either option, leave local execution unchanged. Add optional cluster
settings to `engine::SessionOptions`. Keep `Session::Execute` and `QueryResult` as the application boundary.
Each process owns its thread and memory limits. The controller chooses the statement's batch size.

Use fixed, mutually reachable addresses on a trusted, isolated network. The first protocol has no authentication
or encryption. Anyone who can reach a worker could request work and read data under its root. Keep listeners
off public networks. Only the worker subcommand opens a listening socket.

Before dispatch, reserve every listed worker for the query. Verify distinct worker identities, a compatible
build, protocol and execution capabilities, and obtain resource limits. A worker accepts one active query
at a time. A busy or unreachable worker fails admission immediately or at the connection deadline. Release
all acquired reservations on failure. Never wait for another controller to release a partial reservation.

### Controller compilation and worker execution

Parse, bind and optimize on the controller. After logical optimization, plan the distribution of each
operator's inputs and outputs. Split the physical plan at exchanges into a directed acyclic graph.

| Unit | Contract |
| --- | --- |
| Query run | One physical execution of a chosen plan, with a fresh ID even on a retry |
| Stage | A fragment, its worker set, input dependencies and output partition assignment |
| Fragment | Typed operator tree between scan or exchange sources and an exchange or result sink |
| Task | One execution of a stage fragment for assigned parts or logical partitions |
| Exchange | Producer and consumer IDs, schemas, routing keys, ordering and stream completion rules |

Send each participating worker the fragment once per stage and assign tasks by ID. Include bound expressions,
typed constants, resolved field positions, source spans, operator choices, effective settings and output schemas.
Represent tables by manifest IDs and exchange inputs by stream IDs. Workers instantiate the selected operators
and run them on their local pool. SQL parsing, binding, join order and placement stay on the controller.
The existing controller retry boundary can choose a replacement plan for a new run.

Use a versioned binary fragment format with exhaustive handling of executable nodes. Reject unknown versions,
invalid references, cyclic dependencies, inconsistent types and out-of-range fields before opening operators.
Keep pointers, process-local IDs, callbacks, atomic flags and native object layouts out of the protocol.
Carry logical types alongside Arrow schemas since HUGEINT and DECIMAL(38,0) share a physical representation.

### Shared input and part scheduling

1. Resolve registered tables and SQL file references against the controller's source root. Expand globs once.
   Preserve argument order, sorted matches within a glob and repeated file occurrences. Controller binding
   can still inspect metadata and perform bounded sampling.
2. Freeze a manifest per table with root-relative literal paths, sizes, footer identities, schema, applied
   overrides and a map from global part to file occurrence, physical row group and row count. Give each scan
   occurrence its own identity so a self-join can read the same part twice.
3. Prune with the existing statistics. Retain the original part ID and its ordinal among surviving parts.
   For each demanded scan, give every worker a part before giving any worker a second one when enough remain.
   Assign further parts as capacity becomes available. A metadata answer, empty scan, early stop or shortage
   of parts can leave workers idle.
4. Open only assigned files under the worker's own root. Reject escaping paths, including symlinks that escape
   the root, on both sides. Verify file size, footer identity, schema and row-group mapping before use.
   Keep original row positions for late reads. Finish each participating scan context after its readers close.

Require the same immutable dataset throughout a query. Size and footer checks can catch many mismatches but
cannot detect every change to page contents. Snapshot isolation remains the storage provider's responsibility.

### Exchanges and placement

Every executable operator can run on a worker. For each operator consider a single-worker placement and
parallel alternatives that preserve its semantics. All available workers participate in sufficiently large
scans. Later stages may use fewer workers. A single-worker stage can consume the output of many producers.
The controller only handles planning, coordination, metadata answers and result collection.

| Exchange | Use |
| --- | --- |
| Gather | Deliver all partitions to one worker or the final answer to the controller |
| Ordered gather | Concatenate in logical order or merge sorted streams with stable ties |
| Broadcast | Deliver a complete input to every consumer |
| Hash partition | Route equal keys to one owner using a common partition map |
| Range partition | Split ordered keys at shared boundaries for parallel sorting |
| Round robin | Balance rows when neither grouping nor input order constrains the consumer |

Separate logical partition numbers from machines. Specify a versioned hash over canonical typed keys, including
composite boundaries, binary strings, decimals, NULLs, signed zero and NaNs. Compare actual keys after routing.
Keep the original values and provenance when the first representation matters. Reuse an existing distribution
only when the keys, equality rules and partition mapping satisfy the consumer.

For the example above, all workers scan and build partial sums. They send each region's partials directly
to its hash owner. Owners merge the sums and each sends at most ten candidates to a final worker. That worker
merges the candidates and sends the answer to the controller. With few regions the optimizer may gather
partials to one worker and avoid the hash exchange entirely.

| Operator | Parallel alternative and correctness condition |
| --- | --- |
| Scan, filter, compute, project | Run a pipeline per part. Preserve selection, row positions and evaluation order where observable. |
| Scalar and grouped aggregates | Merge typed partial states globally or by group owner. Finalize once and preserve empty-input defaults. |
| DISTINCT aggregates | Deduplicate complete group and argument keys across producers before counting. Keep groups with only NULL arguments. |
| Grouping sets and ROLLUP | Include the grouping-set occurrence in routing and preserve empty sets, repeated sets and grouping bits. |
| Equijoins | Co-partition both inputs or broadcast a complete build when safe. Preserve multiplicity, residuals and NULL equality. Emit unmatched rows once per preserved input row. |
| Semi, anti and mark joins | Own each probe once. For NULL-aware membership distribute global empty and NULL facts for the relevant set before deciding a miss. |
| Scalar and one-row joins | Enforce cardinality across all contributors for each binding before publishing a value. |
| Nested-loop joins | Broadcast a complete side when ownership permits, otherwise gather to one worker. |
| Sort and top-N | Sort ranges or merge sorted runs. Keep up to offset plus limit candidates per input for a bounded top-N. |
| LIMIT and OFFSET | Apply the global skip and cap once in input order. Stop upstream work when the result is determined. |
| Windows | Co-locate each complete window partition, order its rows and attach results by row identity. Gather a global window when required. |
| UNION ALL | Concatenate in written branch order and retain lazy evaluation of later branches. |
| Set operations | Route by the complete row, retaining per-input counts, representative rows and the existing set formula. |
| Shared subplans | Execute a shared producer once and retain its output until all readers finish when sharing fits the budget. |

For integer SUM and AVG exchange checked `Int128` subtotals and non-NULL counts. For DOUBLE SUM and AVG
preserve the existing row-group reduction boundaries and merge order. A worker subtotal across unrelated
parts would lose that information. Where a partial state cannot preserve semantics, send the ordered input
to the owner and run the existing operator there.

Extend the [join planner's estimates](0044-dphyp-join-order.md) with row widths, partitioning and ordering.
Compare legal alternatives by estimated critical-path CPU and scan cost, network bytes and startup, skew,
available parallelism and per-worker peak memory including overlapping builds and exchange buffers.
Prefer a fitting plan, account for each broadcast copy and avoid redistribution when inputs already match.
Use deterministic tie-breaking. With unknown build size prefer repartitioning over an unbounded broadcast.
Record placement decisions and estimates in the [planner trace](0045-planner-tracing.md).

### Transport, progress and completion

Use framed TCP control messages and Arrow IPC record batches. The
[standalone build](0033-standalone-static-binary.md) already enables IPC and disables Arrow Flight.
Keep control traffic independent of data flow. The controller installs routes and starts receivers before
producers. Workers connect directly for intermediate streams, including when a single worker owns a merge.
Use an in-process channel for colocated tasks with the same ordering and accounting rules.

- Identify each stream by query, run, stage, producer task, exchange and destination partition. Number batches
  and require explicit end markers from every expected producer, including empty streams. Reject gaps and
  duplicates. Discard messages from retired runs. A closed socket never implies successful completion.
- Bound frame sizes before allocation. Charge IPC buffers, queues, operator state and retained results to
  each process's memory budget. Receivers grant byte credits as capacity becomes available. Keep network
  progress and cancellation independent of blocked compute tasks. Reserve receive capacity for the next
  required ordered input so later parts cannot consume the entire window.
- Schedule build inputs before dependent probes. Allow streaming consumers to drain while producers run.
  If a required blocking state cannot fit, report a memory error. No disk spill or durable exchange store.
- Use connection deadlines, heartbeats and inactivity deadlines. A worker losing its controller cancels the
  query, closes streams and releases its reservation. Controller cancellation propagates to all workers.

Preserve [part and error order](0013-parallel-execution.md). An earlier required part's error wins even if
a later one arrives first. Ignore speculative evaluation errors beyond a satisfied limit. Keep a single ordered
consumer where parallel evaluation could change which rows or errors the query observes.

On worker loss, protocol failure or input mismatch, fail the query and cancel all outstanding tasks. Never
silently continue with fewer workers. A local part may retry alone on memory pressure only while all of its
output is private. Once it sends a batch, replaying the part could count rows twice. A memory or guarded-plan
retry at that point requires discarding the entire run on every worker and starting a fresh run. Never replay
a task after worker loss. Buffer the result until all required streams complete and all participating
workers acknowledge final scan validation and cleanup.
Preserve [ADR 0005](0005-error-boundary.md) error categories and source spans. Transport failures are I/O errors.

### Module boundaries

Keep `plan` responsible for distribution properties, placement and the typed plan description. Keep `exec`
responsible for operators, partial states and abstract exchange interfaces. Put manifest creation and file
validation in `io`. Add a `distributed` module depending on `common`, `plan`, `io`, `exec` and Arrow for
the codec, transport, scheduler and worker runtime. Let `engine` depend on it and expose both roles to `cli`.
Keep sockets out of `exec` and preserve its independence from `io`.

### Proposed PR roadmap

Each row proposes one PR with its own tests. The D numbers are stable references for discussion and commit
messages. Keep them if work moves between milestones. The Requires column lists direct prerequisites.
Independent rows can proceed in parallel. Update the module allow-list, architecture table and CLI reference
with their implementations, subject to repository approvals.

D08 runs a fragment on one remote worker. D12 is the first multi-worker scan. D18 and D21 distribute grouped
aggregation and joins respectively. Use explicit legal placements to test each algorithm before D30 chooses
among them by cost. Extend the fragment codec and its round-trip tests with each operator as it lands.
Until a plan has a complete remote implementation, reject it before task dispatch with an execution error
identifying the missing operator. Keep local execution available by omitting the worker options.

#### D01–D04. Execution contracts and serialization

| PR | Requires | Change and completion criterion |
| --- | --- | --- |
| D01 | This record | Define stages, fragments, tasks, exchanges and their identities in `plan`. Validate a branching graph and reject cycles, missing producers and mismatched input schemas. |
| D02 | D01 | Introduce `distributed` and the versioned codec for scan, filter, compute and project fragments. Round-trip bound expressions, spans and logical types including HUGEINT and DECIMAL(38,0). Reject malformed lengths and invalid field positions. |
| D03 | D01 | Add exchange sources and sinks to `exec` with an in-process channel. Preserve batch order, selections and row counts with zero columns. Close both ends on cancellation. |
| D04 | D02, D03 | Lower a bound pipeline on the controller and run the decoded fragment in a deterministic worker simulator. Match local rows and errors without a second parse or bind. |

#### D05–D08. Network transport and worker lifecycle

| PR | Requires | Change and completion criterion |
| --- | --- | --- |
| D05 | D02 | Frame control messages and Arrow IPC batches over TCP. Test fragmented reads, bounded allocation, version mismatch, repeated sequence numbers and disconnect before an end marker. |
| D06 | D05 | Add persistent worker admission, identity and resource negotiation. Exercise busy workers, duplicate identities and rollback of a partially acquired cluster. |
| D07 | D06 | Implement heartbeats, deadlines, cancellation and reservation cleanup. Simulate loss of either endpoint and admit the next query without retaining the previous run's resources. |
| D08 | D04, D07 | Dispatch one fragment over a bounded stream using an in-memory fixture. Propagate source spans and withhold results on missing completion. Fail the run on memory pressure after publication until D33 can restart it safely. |

#### D09–D12. Distributed scans

| PR | Requires | Change and completion criterion |
| --- | --- | --- |
| D09 | D01 | Build root-relative manifests in `io` for registered tables and SQL paths. Check sorted globs, repeated files, physical row-group numbers, overrides and attempts to escape the root. |
| D10 | D08, D09 | Open assigned parts under the worker's root and finish scan validation before success. Match results across different mount points and reject changed footers, schema mismatches and escaping symlinks. |
| D11 | D06, D09 | Schedule pruned parts across worker slots. Prove one assignment per demanded part per scan, initial coverage of available workers and correct ordinals for late reads, including self-joins. |
| D12 | D10, D11 | Expose the worker and query CLI options. Gather parts in order on a final worker with bounded buffering and global LIMIT and OFFSET. Check participation, empty scans, metadata answers, early stop, error order and unchanged local invocation. |

#### D13–D16. Exchanges and backpressure

| PR | Requires | Change and completion criterion |
| --- | --- | --- |
| D13 | D12 | Generalize the scan gather to multiple producers and consumers with receiver credits. Verify progress with a slow first part and tiny budgets, including empty streams and cancellation while blocked. |
| D14 | D13 | Add broadcast and round-robin routing. Check one copy per receiver for broadcast and exactly one destination per input row for round robin. Account for local deliveries and network copies. |
| D15 | D13 | Add hash routing and logical partition maps. Check portable routing vectors for composite keys, NULLs, binary strings, decimals, signed zeros and NaNs. Verify equal keys stay together after worker reassignment between runs. |
| D16 | D13 | Add range routing and ordered merging of sorted streams. Check shared boundaries, empty ranges, ties across senders and ascending and descending NULL placement. |

#### D17–D20. Distributed aggregation

| PR | Requires | Change and completion criterion |
| --- | --- | --- |
| D17 | D12 | Exchange per-part scalar aggregate states and finalize on one worker. Match empty inputs, checked integer SUM and AVG, overflow and DOUBLE rounding under reordered delivery. Measure bytes against gathering rows. |
| D18 | D15, D17 | Repartition partial groups by key and merge at their owners. Compare with a single merge worker under skew, duplicate keys and different first-seen representations. |
| D19 | D18 | Deduplicate complete group and DISTINCT argument keys across producers. Check multiple DISTINCT calls alongside ordinary aggregates and preserve groups containing only NULL arguments. |
| D20 | D18 | Distribute grouping sets and ROLLUP by set occurrence and key. Check repeated sets, empty input, grouping bits and the distinction between stored and padded NULLs. |

#### D21–D24. Distributed joins

| PR | Requires | Change and completion criterion |
| --- | --- | --- |
| D21 | D14, D15 | Implement broadcast and co-partitioned inner equijoins. Match duplicates, composite and NULL-safe keys and residuals with matching rows on different workers. Verify build completion before probing. |
| D22 | D21 | Extend to LEFT and FULL joins. Verify exactly one padded row per unmatched preserved row, including empty partitions and rejected residual matches where supported. Rule out broadcasts that duplicate unmatched rows. |
| D23 | D21 | Distribute semi, anti and mark joins. Check empty and NULL-containing membership sets when decisive rows reside on another worker, including facts scoped to a correlated binding. |
| D24 | D21 | Handle scalar, one-row and nested-loop joins. Detect a second match on another producer, preserve empty scalar results and compare a broadcast nested loop with a single-worker execution. |

#### D25–D28. Remaining operators

| PR | Requires | Change and completion criterion |
| --- | --- | --- |
| D25 | D16 | Distribute sort and top-N. Compare bounded local candidates with a full sort, apply OFFSET once and check stable ties and late reads. Record rows and bytes saved. |
| D26 | D15, D16 | Distribute windows by complete partition and gather global windows when necessary. Verify ranks, row numbers and running frames across batches and restore input row identity for different window specifications. |
| D27 | D15 | Implement ordered UNION ALL and hash-partitioned set operations. Match branch laziness, first errors, ALL multiplicities and first-seen representatives across workers. |
| D28 | D13 | Share a producer across multiple readers. Verify one execution, bounded retention, early reader cancellation and release after the last reader closes. |

#### D29–D32. Placement and profiling

| PR | Requires | Change and completion criterion |
| --- | --- | --- |
| D29 | D14, D15, D16 | Track output distribution, key equivalence, order and legal worker counts. Reuse matching partitions and require an exchange for incompatible hashes, maps or ordering. |
| D30 | D19, D20, D22–D29 | Cost legal placements using scan work, transfer, skew and per-worker peak memory. Demonstrate deterministic choices between one and many workers, broadcast and repartition, including an unknown build size and a tight budget. |
| D31 | D30 | Expose stages, workers and exchanges in `explain --physical` and placement decisions in planner traces. Verify estimates and rejection reasons without starting execution. |
| D32 | D31 | Add per-stage and per-worker rows, bytes, timings, waits and peak memory to `explain --analyze`. Reconcile sent and received bytes and distinguish local transfers and discarded runs. |

#### D33–D35. Fault testing and performance

| PR | Requires | Change and completion criterion |
| --- | --- | --- |
| D33 | D30 | Coordinate memory and guarded-plan retries across exchanges. Inject failure before and after the first published batch. Verify private part retry, whole-run restart, stale message rejection and no duplicate output. |
| D34 | D33 | Exercise real processes on loopback after test approval. Disconnect a worker mid-transfer, lose the controller and change an input before final validation. Check failure without partial output and successful reuse of surviving workers. |
| D35 | D32, D34 | Compare one, two, four and eight workers on identical inputs for scans, grouping and joins. Report elapsed time, speedup, worker utilization, storage throughput, transfer volume, skew and peak memory. Identify the limiting resource for each workload. |

### Verification across milestones

Test each increment with a deterministic in-process cluster using the real codec, one, two and four simulated
workers, reordered deliveries and injected failures. Compare answers and errors with local execution. Cover
empty and pruned parts, repeated files, changed metadata, early stop, skew, ties, NULLs, numeric boundaries,
stale runs, truncated streams, memory pressure and cleanup before a subsequent query. Verify actual task
assignments and network routes as well as answers. Obtain maintainer approval before adding network or threads
to tests under [ADR 0006](0006-test-strategy-and-data-policy.md). Then exercise real processes on loopback,
including worker loss, on Linux and macOS with shared and static Arrow builds.

## Consequences

- Large scans can use multiple hosts. Repartitioned joins and grouped reductions can divide state among
  workers. Shared storage bandwidth, a hot key or one large final result can still dominate execution.
- The controller remains a single point of failure and must hold the final result. A failed query must be
  resubmitted. Fixed membership and one query per worker simplify admission but limit concurrent use.
- Direct exchange avoids routing all intermediate bytes through the controller. It requires peer connectivity,
  bounded buffering and explicit coordination of stream lifetime across the cluster.
- A new executable operator needs a fragment representation, placement rules and remote correctness tests.
  The protocol is internal to a compatible cluster. Rolling upgrades, untrusted networks, dynamic discovery
  and durable fault recovery require further decisions.
