.bail on
SET VARIABLE trace_a = 'detailed.jsonl';
SET VARIABLE trace_b = 'changed.jsonl';
.read analysis.sql
CREATE TEMP MACRO verify(ok, msg) AS IF(ok, true, error(msg));

-- Both recordings contain one successful try of the same query. Check the
-- serialized order too, since sorting the events by ID would hide reordering.
SELECT verify(count(*) = 2 AND count(*) FILTER (completeness = 'complete' AND result = 'applied'
    AND attempts = 1 AND runs = 1 AND dropped = 0) = 2, 'successful tries') FROM trace_tries;
WITH ordered AS (
    SELECT *, row_number() OVER (PARTITION BY recording ORDER BY position) AS expected_id
    FROM (SELECT *, row_number() OVER () AS position FROM trace_events)
)
SELECT verify(count(*) = 0, 'event order, parent and unique evidence keys') FROM ordered
WHERE event_id IS DISTINCT FROM expected_id OR parent_id IS NULL
   OR parent_id NOT BETWEEN (event_id > 1)::INT AND event_id - 1
   OR len(json_keys(evidence)) IS DISTINCT FROM len(list_distinct(json_keys(evidence)));

WITH scopes AS (
    SELECT recording, trial_id FROM trace_events WHERE phase = 'sharing' AND rule = 'trial'
    GROUP BY ALL HAVING trial_id > 0 AND count(*) = 2
        AND list(reason ORDER BY event_id) = ['begin','retained']
)
SELECT verify(count(*) FILTER (trace_number(evidence, 'events') = event_id - 1
    AND trace_number(evidence, 'trials') > 0 AND trace_number(evidence, 'trials') =
        (SELECT count(*) FROM scopes s WHERE s.recording = e.recording)) = 2,
    'finish counters and trial boundaries')
FROM trace_events e WHERE phase = 'statement' AND rule = 'finish';

-- Snapshot definitions are shared between passes and emitted children first.
CREATE TEMP TABLE nodes AS
    SELECT recording, attempt_id, node_id, event_id, (node->'inputs')::BIGINT[] AS inputs
    FROM trace_events WHERE phase = 'snapshot' AND rule = 'node';
SELECT verify(count(*) = count(DISTINCT (recording, attempt_id, node_id))
    AND count(*) FILTER (node_id > 0 AND inputs IS NOT NULL) = count(*), 'unique definitions') FROM nodes;
WITH edges AS (SELECT *, unnest(inputs) AS child FROM nodes)
SELECT verify(count(*) > 0 AND count(*) FILTER (c.event_id < p.event_id) = count(*),
    'snapshot child references') FROM edges p
LEFT JOIN nodes c ON p.recording = c.recording AND p.attempt_id = c.attempt_id AND p.child = c.node_id;

-- Even when an unchanged root is omitted, the current root ID remains available.
WITH passes AS (
    SELECT *, lag(node_id, 1, 0) OVER w AS prior, row_number() OVER w - 1 AS ordinal
    FROM trace_events WHERE phase = 'logical'
    WINDOW w AS (PARTITION BY recording, attempt_id ORDER BY event_id)
), linked AS (
    SELECT p.*, n.event_id AS defined, recording = 'a' OR prior <> node_id OR ordinal = 29 AS capture
    FROM passes p LEFT JOIN nodes n USING (recording, attempt_id, node_id)
)
SELECT verify(count(*) = 60 AND count(*) FILTER (defined < event_id AND step = greatest(1, ordinal)
    AND (rule = 'initial') = (ordinal = 0) AND "before" = IF(capture, prior, 0)
    AND "after" = IF(capture, node_id, 0) AND (outcome <> 'skipped' OR duration_ns IS NULL)) = 60,
    'initial root and 29 ordered pass links in all and changed modes') FROM linked;

SELECT verify(count(*) = 2 AND count(DISTINCT (outcome, reason, inputs, work, pairs, entries,
    initial_cost, best_cost, initial_peak_bytes, best_peak_bytes)) = 1
    AND min(inputs) = 3 AND min(entries) > 0, 'same join search under both trace levels') FROM trace_regions;
SELECT verify(count(DISTINCT rule) = 3 AND count(*) FILTER (recording = 'b') = 0,
    'search detail only in search mode') FROM trace_events
WHERE phase = 'dphyp' AND rule IN ('vertex','hyperedge','memo');

-- All aliases of the registered source use one anonymous table, from binding through Drain.
SELECT verify(count(DISTINCT recording) FILTER (run_id = 0 AND rule = 'override') = 2
    AND count(DISTINCT recording) FILTER (run_id = 0 AND rule = 'range_stats') = 2
    AND count(DISTINCT recording) FILTER (run_id = 1 AND rule = 'projection') = 2
    AND count(DISTINCT recording) FILTER (run_id = 1 AND rule = 'validation' AND reason = 'final_footer') = 2
    AND count(*) FILTER (trace_number(evidence,'table_id') = 1
        AND trace_number(evidence,'occurrences') > 0) = count(*),
    'anonymous storage evidence spans planning and the completed scan')
FROM trace_events WHERE phase = 'storage';

-- Check physical parentage and the owner of every operator-scoped observation.
CREATE TEMP TABLE ops AS
    SELECT recording, attempt_id, run_id, event_id, node_id,
           trace_number(evidence,'operator_id') AS operator_id,
           trace_number(evidence,'parent_operator_id') AS parent
    FROM trace_events WHERE phase = 'physical' AND rule = 'operator';
SELECT verify(count(*) = count(DISTINCT (recording, attempt_id, run_id, operator_id))
    AND count(*) FILTER (parent = 0) = 2 AND count(*) FILTER (parent = 0 OR EXISTS (
        SELECT 1 FROM ops p WHERE p.recording = o.recording AND p.attempt_id = o.attempt_id
        AND p.run_id = o.run_id AND p.operator_id = o.parent AND p.event_id < o.event_id)) = count(*),
    'unique operators with previously defined parents') FROM ops o;
WITH facts AS (
    SELECT *, trace_number(evidence,'operator_id') AS operator_id FROM trace_events
    WHERE phase IN ('physical','runtime') AND rule <> 'operator'
)
SELECT verify(count(*) > 0 AND count(*) FILTER (o.event_id < f.event_id) = count(*),
    'operator evidence follows the definition') FROM facts f
LEFT JOIN ops o USING (recording, attempt_id, run_id, operator_id) WHERE f.operator_id IS NOT NULL;
WITH final_plans AS (
    SELECT recording, attempt_id, "after" AS final_root FROM trace_events
    WHERE phase = 'logical' AND rule = 'resolve_positions'
)
SELECT verify(count(*) = (SELECT count(*) FROM ops) AND count(DISTINCT (recording, operator_id)) = count(*)
    AND count(*) FILTER (operator_kind IS NOT NULL AND complete IS NOT NULL AND NOT failed_run) = count(*)
    AND count(DISTINCT recording) FILTER (parent = 0 AND complete AND logical_node = final_root
        AND actual_rows = (SELECT json_array_length(content::JSON) FROM read_text('answer.json'))) = 2,
    'one measurement per operator, final logical root and untraced row count')
FROM trace_cardinality FULL JOIN ops USING (recording, attempt_id, run_id, operator_id)
LEFT JOIN final_plans USING (recording, attempt_id);

SET VARIABLE trace_a = 'selected.jsonl';
SET VARIABLE trace_b = 'capped.jsonl';
.read analysis.sql
SELECT verify(count(*) FILTER (recording = 'a' AND completeness = 'complete' AND dropped = 0) = 1
    AND count(*) FILTER (recording = 'b' AND completeness = 'truncated' AND events = 19
                         AND dropped > 0 AND runs = 1) = 1, 'filtering versus truncation') FROM trace_tries;
SELECT verify(count(*) FILTER (rule = 'part_predicate' AND reason = 'excluded_by_statistics') > 0
    AND count(*) FILTER (rule = 'search_join_regions') = 1
    AND count(*) FILTER (phase IN ('snapshot','cost','dphyp','storage') OR rule IN ('operator','cardinality')) = 0,
    'selected decisions retain pass context') FROM trace_events WHERE recording = 'a';
SELECT verify(count(*) = 0, 'no comparison against a truncated trace') FROM trace_first_difference;

-- Two successful tries, then a bind failure. Workload exports omit detailed evidence.
SET VARIABLE trace_a = 'workload.jsonl';
RESET VARIABLE trace_b;
.read analysis.sql
SELECT verify(list((query_id, try_id, result) ORDER BY query_id, try_id) =
    [(1,1,'applied'), (1,2,'applied'), (2,1,'failed')] AND count(*) FILTER (completeness = 'complete') = 3,
    'workload try numbering and failure') FROM trace_tries;
SELECT verify(count(*) = count(*) FILTER (phase <> 'storage' AND node IS NULL AND node_id = 0 AND block_id = 0
    AND "before" = 0 AND "after" = 0 AND (phase = 'statement' OR
        len(list_filter(json_keys(evidence), lambda k: k <> 'fallback')) = 0)),
    'workload redaction') FROM trace_events;
SELECT verify(count(*) = 5 AND count(*) FILTER (
    regexp_matches(content, 'private_source|private_output|private_missing|edge[.]parquet|SELECT |stable_id|:v1:', 'i')) = 0,
    'anonymous traces omit SQL, identifiers, paths and error text')
FROM read_text(['detailed.jsonl','changed.jsonl','capped.jsonl','selected.jsonl','workload.jsonl']);

-- Cross-check a real private bind, its correlated input and the physical owner's final address.
SET VARIABLE trace_a = 'addresses.jsonl';
RESET VARIABLE trace_b;
.read analysis.sql
SELECT verify(count(*) > 0 AND count(*) FILTER ((node->>'stable_id') IS NULL) = 0,
    'every named node including correlated and intermediate snapshots has a stable ID')
FROM trace_events WHERE phase = 'snapshot';
SELECT verify(count(*) FILTER (kind = 'DependentJoin' AND rule = 'initial') > 0
    AND count(*) FILTER (step = 29 AND len(child_path) = 0 AND NOT ambiguous) = 1,
    'full trace links initial and final trees') FROM trace_stable_ids;
SELECT verify(count(*) > 0, 'physical owner points at an addressable logical root')
FROM trace_cardinality c JOIN trace_stable_ids s ON c.attempt_id = s.attempt_id AND c.logical_node = s.node_id
WHERE s.step = 29 AND len(s.child_path) = 0;
