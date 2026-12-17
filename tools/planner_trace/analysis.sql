-- In a local DuckDB session, set paths before loading this file with .read.
-- SET VARIABLE trace_a = 'baseline.jsonl';
-- SET VARIABLE trace_b = 'candidate.jsonl';  -- optional, RESET VARIABLE trace_b for one file
-- .read tools/planner_trace/analysis.sql
-- SELECT * FROM trace_tries ORDER BY recording, query_id, try_id;
-- SELECT * FROM trace_passes ORDER BY unchanged_ns DESC;
-- SELECT * FROM trace_reasons WHERE outcome = 'rejected' ORDER BY occurrences DESC;
-- SELECT * FROM trace_regions WHERE fallback OR discarded;
-- SELECT * FROM trace_cardinality WHERE estimated_rows IS NOT NULL;
-- SELECT * FROM trace_first_difference ORDER BY query_id, try_id;
--
-- Use one export per file. Compare the same workload, query numbering, trace filters,
-- level and snapshot policy. Temporary tables avoid rereading files on each query.
-- Malformed JSON fails the import. Missing terminal records and explicit truncation are
-- reported separately. A failed statement can still have a complete trace.

CREATE OR REPLACE TEMP TABLE trace_events AS
WITH raw AS (
    SELECT 'a' AS recording, json AS doc
    FROM read_json_objects(getvariable('trace_a'), format = 'newline_delimited')
    UNION ALL
    SELECT 'b', json
    FROM read_json_objects(coalesce(getvariable('trace_b'), getvariable('trace_a')),
                           format = 'newline_delimited')
    WHERE getvariable('trace_b') IS NOT NULL
), parsed AS (
    SELECT recording, json_transform(doc, '{
        "version":"INTEGER","query_id":"BIGINT","try_id":"BIGINT","attempt_id":"BIGINT",
        "event_id":"BIGINT","parent_id":"BIGINT","block_id":"BIGINT","trial_id":"BIGINT",
        "run_id":"BIGINT","region_id":"BIGINT","step":"INTEGER","node_id":"BIGINT",
        "phase":"VARCHAR","rule":"VARCHAR","outcome":"VARCHAR","reason":"VARCHAR",
        "before":"BIGINT","after":"BIGINT","duration_ns":"BIGINT","evidence":"JSON","node":"JSON"
    }') AS e
    FROM raw
)
SELECT recording, e.* FROM parsed;

CREATE OR REPLACE TEMP MACRO trace_number(obj, field_name) AS
    try_cast(json_extract_string(obj, field_name) AS BIGINT);

CREATE OR REPLACE TEMP VIEW trace_tries AS
SELECT recording, query_id, try_id, count(*) AS events,
       -- The reserved terminal event still counts work beyond the recording limit.
       coalesce(max(trace_number(evidence, 'attempts')) FILTER (phase = 'statement' AND rule = 'finish'),
                max(attempt_id)) AS attempts,
       coalesce(max(trace_number(evidence, 'runs')) FILTER (phase = 'statement' AND rule = 'finish'),
                max(run_id)) AS runs,
       max(outcome) FILTER (phase = 'statement' AND rule = 'finish') AS result,
       max(trace_number(evidence, 'dropped')) FILTER (phase = 'statement' AND rule = 'finish') AS dropped,
       CASE WHEN bool_or(version IS DISTINCT FROM 1) THEN 'unsupported'
            WHEN min(event_id) IS DISTINCT FROM 1 OR max(event_id) IS DISTINCT FROM count(*)
              OR count(DISTINCT event_id) <> count(*)
              OR count(*) FILTER (phase = 'statement' AND rule = 'start' AND event_id = 1) <> 1
              OR count(*) FILTER (phase = 'statement' AND rule = 'finish') <> 1
              OR max(event_id) FILTER (phase = 'statement' AND rule = 'finish') <> max(event_id)
              THEN 'incomplete'
            WHEN bool_or(phase = 'statement' AND reason = 'truncated') OR dropped > 0 THEN 'truncated'
            ELSE 'complete' END AS completeness
FROM trace_events GROUP BY recording, query_id, try_id;

-- These flags describe explicit abandonment. A kept trial can still belong to a superseded
-- attempt. A saved-plan retry preserves the earlier passes, so examine its execution.mode root.
CREATE OR REPLACE TEMP VIEW trace_decisions AS
SELECT *,
       bool_or(phase = 'planning' AND rule = 'attempt' AND reason = 'superseded')
           OVER (PARTITION BY recording, query_id, try_id, attempt_id) AS superseded,
       bool_or(phase = 'sharing' AND rule = 'trial' AND outcome = 'rejected')
           OVER (PARTITION BY recording, query_id, try_id, attempt_id, trial_id) AS lost_trial,
       bool_or(phase = 'execution' AND rule = 'run' AND outcome = 'failed')
           OVER (PARTITION BY recording, query_id, try_id, run_id) AS failed_run
FROM trace_events WHERE version = 1 AND phase <> 'snapshot';

CREATE OR REPLACE TEMP VIEW trace_reasons AS
-- Operator profiles coalesce identical observations before publishing them.
WITH counted AS (
    SELECT *, coalesce(trace_number(evidence, 'occurrences'), 1) AS observations
    FROM trace_decisions
)
SELECT recording, query_id, try_id, phase, rule, outcome, reason, sum(observations) AS occurrences,
       sum(CASE WHEN superseded OR lost_trial THEN observations ELSE 0 END) AS discarded
FROM counted GROUP BY ALL;

CREATE OR REPLACE TEMP VIEW trace_passes AS
SELECT recording, query_id, try_id, step, rule, count(*) AS invocations,
       sum(duration_ns) AS total_ns,
       sum(CASE WHEN outcome = 'unchanged' THEN duration_ns ELSE 0 END) AS unchanged_ns,
       count(*) FILTER (outcome = 'skipped') AS skips
FROM trace_decisions
WHERE phase = 'logical' AND step > 0 AND rule <> 'initial'
GROUP BY ALL;

CREATE OR REPLACE TEMP VIEW trace_regions AS
SELECT recording, query_id, try_id, attempt_id, trial_id, region_id, event_id,
       rule, outcome, reason, superseded OR lost_trial AS discarded,
       trace_number(evidence, 'fallback') = 1 AS fallback,
       trace_number(evidence, 'inputs') AS inputs, trace_number(evidence, 'work') AS work,
       trace_number(evidence, 'pairs') AS pairs, trace_number(evidence, 'entries') AS entries,
       nullif(trace_number(evidence, 'initial_cost'), -1) AS initial_cost,
       nullif(trace_number(evidence, 'best_cost'), -1) AS best_cost,
       nullif(trace_number(evidence, 'initial_peak_bytes'), -1) AS initial_peak_bytes,
       nullif(trace_number(evidence, 'best_peak_bytes'), -1) AS best_peak_bytes
FROM trace_decisions WHERE phase = 'dphyp' AND rule IN ('region', 'barrier');

-- Operator IDs are local to a run. Keep missing links NULL. Observed output may be a prefix
-- under a LIMIT, on a failed run or when a local guard discards a candidate.
CREATE OR REPLACE TEMP VIEW trace_cardinality AS
WITH measured AS (
    SELECT recording, query_id, try_id, attempt_id, run_id, failed_run,
           trace_number(evidence, 'operator_id') AS operator_id,
           nullif(trace_number(evidence, 'estimated_rows'), -1) AS estimated_rows,
           trace_number(evidence, 'actual_rows') AS actual_rows,
           trace_number(evidence, 'complete') = 1 AS complete
    FROM trace_decisions WHERE phase = 'runtime' AND rule = 'cardinality'
), planned AS (
    SELECT recording, query_id, try_id, attempt_id, run_id, reason AS operator_kind,
           trace_number(evidence, 'operator_id') AS operator_id, nullif(node_id, 0) AS logical_node
    FROM trace_decisions WHERE phase = 'physical' AND rule = 'operator'
)
SELECT *, actual_rows / nullif(estimated_rows, 0) AS actual_over_estimate
FROM measured LEFT JOIN planned USING (recording, query_id, try_id, attempt_id, run_id, operator_id);

-- The initial scan traversal numbers input occurrences. Match a pruned scan by surviving
-- output IDs within its own bind. The signature itself contains no IDs or private labels.
-- A newly introduced scan or a scan without surviving columns can be ambiguous. A matching
-- signature then proves only matching anonymous shape, never semantic equivalence.
CREATE OR REPLACE TEMP VIEW trace_plan_signatures AS
WITH RECURSIVE nodes AS (
    SELECT recording, query_id, try_id, attempt_id, event_id, node_id,
           node->>'kind' AS kind, node->>'join' AS join_kind, node->>'build' AS build_side,
           try_cast((node->'inputs') AS BIGINT[]) AS children,
           try_cast((node->'columns') AS BIGINT[]) AS cols
    FROM trace_events WHERE version = 1 AND phase = 'snapshot' AND rule = 'node'
), scans AS (
    SELECT recording, query_id, try_id, attempt_id, cols,
           row_number() OVER (PARTITION BY recording, query_id, try_id, attempt_id ORDER BY n.event_id) AS occurrence
    FROM nodes n JOIN (
        SELECT recording, query_id, try_id, attempt_id, min(event_id) AS initial_event
        FROM trace_events WHERE phase = 'logical' AND rule = 'initial' GROUP BY ALL
    ) roots USING (recording, query_id, try_id, attempt_id)
    WHERE n.kind = 'Scan' AND n.event_id < roots.initial_event
), tree AS (
    SELECT recording, query_id, try_id, attempt_id, event_id AS pass_event,
           "after" AS node_id, []::BIGINT[] AS child_path
    FROM trace_events WHERE version = 1 AND phase = 'logical' AND "after" > 0
    UNION ALL
    SELECT t.recording, t.query_id, t.try_id, t.attempt_id, t.pass_event,
           u.child, list_append(t.child_path, u.ordinal)
    FROM tree t JOIN nodes n USING (recording, query_id, try_id, attempt_id, node_id)
    CROSS JOIN unnest(n.children) WITH ORDINALITY AS u(child, ordinal)
), items AS (
    SELECT t.recording, t.query_id, t.try_id, t.pass_event, t.child_path, n.kind, n.join_kind,
           n.build_side, len(n.cols) AS width, min(s.occurrence) AS source_occurrence,
           n.kind = 'Scan' AND count(s.occurrence) <> 1 AS ambiguous
    FROM tree t JOIN nodes n USING (recording, query_id, try_id, attempt_id, node_id)
    LEFT JOIN scans s ON n.kind = 'Scan' AND t.recording = s.recording AND t.query_id = s.query_id
        AND t.try_id = s.try_id AND t.attempt_id = s.attempt_id AND list_has_any(n.cols, s.cols)
    GROUP BY t.recording, t.query_id, t.try_id, t.pass_event, t.child_path, n.kind, n.join_kind, n.build_side, n.cols
)
SELECT recording, query_id, try_id, pass_event AS event_id, bool_or(ambiguous) AS ambiguous,
       md5(string_agg(to_json([child_path::VARCHAR, kind, join_kind, build_side,
                               width::VARCHAR, source_occurrence::VARCHAR])::VARCHAR,
                      '' ORDER BY child_path)) AS signature
FROM items GROUP BY recording, query_id, try_id, pass_event;

-- Match by non-snapshot event order. Timing, volatile IDs and raw labels are excluded.
-- Only compare complete pairs. An insertion/deletion is a difference at that position.
CREATE OR REPLACE TEMP VIEW trace_first_difference AS
WITH ordered AS (
    SELECT e.recording, e.query_id, e.try_id, e.event_id,
           row_number() OVER (PARTITION BY e.recording, e.query_id, e.try_id ORDER BY e.event_id) AS seq,
           e.phase, e.step, e.rule, e.outcome, e.reason, s.signature, s.ambiguous,
           json_extract(e.evidence, ['rows', 'cost', 'initial_cost', 'best_cost', 'peak_bytes',
                                     'initial_peak_bytes', 'best_peak_bytes', 'build_left', 'inputs',
                                     'left', 'right', 'work', 'estimated_rows', 'actual_rows',
                                     'fallback', 'input', 'relation', 'left_mask', 'right_mask',
                                     'left_rows', 'right_rows', 'build_ratio', 'keys', 'residuals',
                                     'kind', 'operator', 'trigger', 'required', 'null_equal',
                                     'rows_now', 'rows_below', 'groups', 'partial_cost', 'grouping_cost',
                                     'probes_before', 'probes_after', 'build_rows', 'reduced_rows', 'build_limit',
                                     'step_cost', 'complete', 'occurrences']) AS facts
    FROM trace_decisions e
    JOIN trace_tries q USING (recording, query_id, try_id)
    LEFT JOIN trace_plan_signatures s USING (recording, query_id, try_id, event_id)
    -- Only finish records the caller-visible result after all retries.
    WHERE q.completeness = 'complete' AND (e.phase <> 'statement' OR e.rule = 'finish')
), paired AS (
    SELECT query_id, try_id FROM trace_tries WHERE completeness = 'complete'
    GROUP BY query_id, try_id HAVING count(DISTINCT recording) = 2
)
SELECT query_id, try_id, seq, a.event_id AS a_event, b.event_id AS b_event,
       a.phase AS a_phase, b.phase AS b_phase, a.rule AS a_rule, b.rule AS b_rule,
       a.reason AS a_reason, b.reason AS b_reason, a.outcome AS a_outcome, b.outcome AS b_outcome,
       a.signature AS a_plan, b.signature AS b_plan, a.ambiguous OR b.ambiguous AS ambiguous
FROM (SELECT * FROM ordered WHERE recording = 'a') a
FULL JOIN (SELECT * FROM ordered WHERE recording = 'b') b USING (query_id, try_id, seq)
JOIN paired USING (query_id, try_id)
WHERE (a.phase, a.step, a.rule, a.outcome, a.reason, a.signature, a.facts)
    IS DISTINCT FROM (b.phase, b.step, b.rule, b.outcome, b.reason, b.signature, b.facts)
QUALIFY row_number() OVER (PARTITION BY query_id, try_id ORDER BY seq) = 1;
