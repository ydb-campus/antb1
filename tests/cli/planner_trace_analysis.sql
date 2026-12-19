.bail on
-- The runner supplies an isolated directory and the production analysis.sql.
CREATE TEMP MACRO verify(ok, msg) AS IF(ok, true, error(msg));
CREATE TEMP TABLE events (
    version INTEGER DEFAULT 1, query_id INTEGER DEFAULT 1, try_id INTEGER DEFAULT 1,
    event_id INTEGER, attempt_id INTEGER DEFAULT 1, trial_id INTEGER DEFAULT 0,
    region_id INTEGER DEFAULT 0, run_id INTEGER DEFAULT 0, node_id INTEGER DEFAULT 0,
    phase VARCHAR, rule VARCHAR, outcome VARCHAR DEFAULT 'applied', reason VARCHAR,
    step INTEGER DEFAULT 0, duration_ns INTEGER, "after" INTEGER DEFAULT 0,
    evidence JSON DEFAULT '{}', node JSON
);

-- A lost trial, a superseded attempt and a retry that reuses operator IDs.
INSERT INTO events (event_id, attempt_id, trial_id, region_id, run_id, node_id,
                    phase, rule, outcome, reason, evidence) VALUES
    (1, 0,0,0,0,0, 'statement','start','applied','requested','{}'),
    (2, 1,1,1,0,0, 'dphyp','region','applied','cheaper','{"fallback":0}'),
    (3, 1,1,0,0,0, 'sharing','trial','rejected','lost_consumer','{}'),
    (4, 1,2,2,0,0, 'dphyp','region','rejected','budget','{"fallback":1,"initial_cost":-1}'),
    (5, 1,2,0,0,0, 'sharing','trial','applied','retained','{}'),
    (6, 1,0,0,0,0, 'planning','attempt','rejected','superseded','{}'),
    (7, 2,3,1,0,0, 'dphyp','region','applied','cheaper',
        '{"fallback":0,"inputs":3,"initial_cost":80,"best_cost":40,"best_peak_bytes":400}'),
    (8, 2,3,0,0,0, 'sharing','trial','applied','retained','{}'),
    (9, 2,0,0,1,7, 'physical','operator','applied','HashJoin','{"operator_id":1}'),
    (10,2,0,0,1,0, 'runtime','cardinality','applied','join_output',
        '{"operator_id":1,"estimated_rows":10,"actual_rows":2,"complete":0}'),
    (11,2,0,0,1,0, 'execution','run','failed','memory','{}'),
    (12,2,0,0,2,8, 'physical','operator','applied','RightJoin','{"operator_id":1}'),
    (13,2,0,0,2,0, 'runtime','join_layout','applied','direct','{"operator_id":1,"occurrences":6}'),
    (14,2,0,0,2,0, 'runtime','cardinality','applied','join_output',
        '{"operator_id":1,"estimated_rows":10,"actual_rows":15,"complete":1}'),
    (15,2,0,0,2,0, 'runtime','cardinality','skipped','unobserved',
        '{"operator_id":2,"estimated_rows":-1,"complete":0}'),
    (16,2,0,0,2,0, 'runtime','cardinality','applied','join_output',
        '{"operator_id":3,"estimated_rows":0,"actual_rows":0}'),
    (17,2,0,0,0,0, 'statement','finish','applied','completed','{"attempts":2,"runs":2,"dropped":0}');

-- A failed statement can be fully recorded. Other tries have lost events,
-- a missing terminal record, an unknown schema or a gap in the sequence.
INSERT INTO events (try_id, version, event_id, phase, rule, outcome, reason, evidence) VALUES
    (2,1,1,'statement','start','applied','requested','{}'),
    (2,1,2,'statement','finish','failed','failed','{}'),
    (3,1,1,'statement','start','applied','requested','{}'),
    (3,1,2,'statement','finish','applied','truncated','{"dropped":4,"attempts":5,"runs":3}'),
    (4,1,1,'statement','start','applied','requested','{}'),
    (5,2,1,'statement','start','applied','requested','{}'),
    (5,2,2,'statement','finish','applied','completed','{}'),
    (6,1,1,'statement','start','applied','requested','{}'),
    (6,1,3,'statement','finish','applied','completed','{}');

-- Three copies of a plan whose pruned scans have the same kind and width.
INSERT INTO events (query_id, try_id, event_id, phase, rule, step, outcome, duration_ns,
                    node_id, "after", node, evidence)
SELECT 2, t, e.* FROM (VALUES (1),(2),(3)) tries(t) CROSS JOIN (VALUES
    (1,'statement','start',0,'applied',NULL,0,0,NULL,'{}'),
    (2,'snapshot','node',1,'applied',NULL,1,0,'{"kind":"Scan","inputs":[],"columns":[11,12]}','{}'),
    (3,'snapshot','node',1,'applied',NULL,2,0,'{"kind":"Scan","inputs":[],"columns":[21,22]}','{}'),
    (4,'snapshot','node',1,'applied',NULL,3,0,'{"kind":"Join","inputs":[1,2],"columns":[11,12,21,22]}','{}'),
    (5,'logical','initial',1,'applied',NULL,3,3,NULL,'{}'),
    (6,'logical','unnest',1,'unchanged',90,3,3,NULL,'{}'),
    (7,'logical','prune',2,'skipped',NULL,3,3,NULL,'{}'),
    (8,'snapshot','node',3,'applied',NULL,4,0,'{"kind":"Scan","inputs":[],"columns":[12]}','{}'),
    (9,'snapshot','node',3,'applied',NULL,5,0,'{"kind":"Scan","inputs":[],"columns":[21]}','{}'),
    (10,'snapshot','node',3,'applied',NULL,6,0,'{"kind":"Join","inputs":[4,5],"columns":[12,21]}','{}'),
    (11,'logical','prune',3,'applied',40,6,6,NULL,'{}'),
    (12,'cost','inner_step',0,'applied',NULL,0,0,NULL,'{"step_cost":60,"cost":100}'),
    (13,'statement','finish',0,'applied',1000,0,0,NULL,'{}')
) e;
-- No original column survives in this scan, so its occurrence is unknown.
UPDATE events SET node = '{"kind":"Scan","inputs":[],"columns":[]}'
WHERE query_id = 2 AND try_id = 3 AND event_id = 8;

COPY (SELECT * FROM events ORDER BY query_id, try_id, event_id) TO 'baseline.jsonl' (FORMAT JSON);
SET VARIABLE trace_a = 'baseline.jsonl';
.read analysis.sql

SELECT verify(count(*) = 9 AND min(recording) = 'a' AND max(recording) = 'a', 'one recording')
FROM trace_tries;
SELECT verify(count(*) = 0, 'one recording has no pairs') FROM trace_first_difference;
SELECT verify(count(*) = 0, 'anonymous traces have no stable IDs') FROM trace_stable_ids;
SELECT verify(list(completeness ORDER BY try_id) =
    ['complete','complete','truncated','incomplete','unsupported','incomplete']
    AND count(*) FILTER (try_id = 2 AND result = 'failed') = 1
    AND count(*) FILTER (try_id = 3 AND dropped = 4 AND attempts = 5 AND runs = 3) = 1,
    'completeness and terminal metadata') FROM trace_tries WHERE query_id = 1;
SELECT verify(count(*) FILTER (lost_trial) = 1 AND count(*) FILTER (superseded) = 2,
    'separate trial and attempt scopes') FROM trace_decisions WHERE phase = 'dphyp';
SELECT verify(count(*) = 3 AND count(*) FILTER (discarded) = 2
    AND count(*) FILTER (fallback AND discarded AND initial_cost IS NULL) = 1
    AND count(*) FILTER (NOT discarded AND inputs = 3 AND initial_cost = 80 AND best_cost = 40
                         AND best_peak_bytes = 400) = 1, 'regional decisions') FROM trace_regions;
SELECT verify(count(*) FILTER (rule = 'region' AND reason = 'cheaper'
                               AND occurrences = 2 AND discarded = 1) = 1
    AND count(*) FILTER (rule = 'join_layout' AND occurrences = 6 AND discarded = 0) = 1,
    'count coalesced observations and discarded decisions') FROM trace_reasons;
SELECT verify(count(*) = 4
    AND count(*) FILTER (failed_run AND NOT complete AND logical_node = 7 AND actual_rows = 2) = 1
    AND count(*) FILTER (NOT failed_run AND complete AND logical_node = 8 AND operator_kind = 'RightJoin'
                         AND actual_over_estimate = 1.5) = 1
    AND count(*) FILTER (operator_id = 2 AND actual_rows IS NULL AND estimated_rows IS NULL
                         AND logical_node IS NULL) = 1
    AND count(*) FILTER (operator_id = 3 AND actual_rows = 0 AND actual_over_estimate IS NULL
                         AND complete IS NULL) = 1, 'run-local operator links, prefixes and missing evidence')
FROM trace_cardinality;
SELECT verify(count(*) = 3 AND sum(invocations) = 3 AND sum(total_ns) = 130
    AND sum(unchanged_ns) = 90 AND sum(skips) = 1, 'timed, skipped and repeated passes')
FROM trace_passes WHERE query_id = 2 AND try_id = 1;
SELECT verify(count(*) = 3 AND list(ambiguous ORDER BY try_id) = [false,false,true],
    'anonymous scan correspondence') FROM trace_plan_signatures WHERE query_id = 2 AND event_id = 11;

-- Timings and transient root IDs change everywhere. Only try 2 reverses
-- the pruned join inputs. Both 2 and 3 change a later cost component.
UPDATE events SET duration_ns = duration_ns + 17;
UPDATE events SET node_id = 60 WHERE query_id = 2 AND node_id = 6;
UPDATE events SET "after" = 60 WHERE query_id = 2 AND "after" = 6;
UPDATE events SET node = '{"kind":"Join","inputs":[5,4],"columns":[12,21]}'
WHERE query_id = 2 AND try_id = 2 AND event_id = 10;
UPDATE events SET evidence = '{"step_cost":70,"cost":100}'
WHERE query_id = 2 AND try_id IN (2,3) AND rule = 'inner_step';
UPDATE events SET evidence = '{"operator_id":1,"estimated_rows":10,"actual_rows":15,"complete":0}'
WHERE query_id = 1 AND try_id = 1 AND event_id = 14;
UPDATE events SET outcome = 'failed' WHERE query_id = 1 AND try_id >= 3;
COPY (SELECT * FROM events ORDER BY query_id, try_id, event_id) TO 'candidate.jsonl' (FORMAT JSON);
SET VARIABLE trace_b = 'candidate.jsonl';
.read analysis.sql

SELECT verify(count(*) = 18, 'reload both recordings') FROM trace_tries;
SELECT verify(count(*) = 3
    AND count(*) FILTER (query_id = 1 AND try_id = 1 AND a_event = 14 AND a_rule = 'cardinality') = 1
    AND count(*) FILTER (query_id = 2 AND try_id = 2 AND a_event = 11 AND b_event = 11
                         AND a_plan <> b_plan AND NOT ambiguous) = 1
    AND count(*) FILTER (query_id = 2 AND try_id = 3 AND a_event = 12 AND a_rule = 'inner_step') = 1,
    'first difference by complete pair, excluding timing and transient IDs')
FROM trace_first_difference;

-- A private recording reuses one scan twice, retains an unchanged root and then
-- supersedes the attempt. The second attempt has an incomplete tree referencing
-- the first attempt's scan. Its final root has a fresh local ID in each recording.
INSERT INTO events (query_id, event_id, attempt_id, node_id, phase, rule, reason, step, "after", node, evidence)
VALUES
    (3,1,0,0,'statement','start','requested',0,0,NULL,'{"full":1}'),
    (3,2,1,1,'snapshot','node','defined',1,0,
     '{"kind":"Scan","inputs":[],"columns":[],"stable_id":"Scan:v1:11111111111111111111111111111111"}','{}'),
    (3,3,1,1,'logical','initial','bound',1,1,NULL,'{}'),
    (3,4,1,2,'snapshot','node','defined',1,0,
     '{"kind":"Join","inputs":[1,1],"columns":[],"stable_id":"Join:v1:22222222222222222222222222222222"}','{}'),
    (3,5,1,2,'logical','unnest','root_replaced',1,2,NULL,'{}'),
    (3,6,1,2,'logical','prune','same_root',11,0,NULL,'{}'),
    (3,7,1,0,'planning','attempt','superseded',0,0,NULL,'{}'),
    (3,8,2,3,'snapshot','node','defined',1,0,
     '{"kind":"Filter","inputs":[1],"columns":[],"stable_id":"Filter:v1:33333333333333333333333333333333"}','{}'),
    (3,9,2,3,'logical','initial','bound',1,3,NULL,'{}'),
    (3,10,2,4,'snapshot','node','defined',1,0,'{"kind":"Scan","inputs":[],"columns":[]}','{}'),
    (3,11,2,4,'logical','unnest','root_replaced',1,4,NULL,'{}'),
    (3,12,2,5,'snapshot','node','defined',29,0,
     '{"kind":"Scan","inputs":[],"columns":[],"stable_id":"Scan:v1:11111111111111111111111111111111"}','{}'),
    (3,13,2,5,'logical','resolve_positions','root_replaced',29,5,NULL,'{}'),
    (3,14,0,0,'statement','finish','completed',0,0,NULL,'{}');
COPY (SELECT * FROM events WHERE query_id = 3 ORDER BY event_id) TO 'full_a.jsonl' (FORMAT JSON);
UPDATE events SET node_id = 55, "after" = IF("after" = 5, 55, "after") WHERE query_id = 3 AND node_id = 5;
COPY (SELECT * FROM events WHERE query_id = 3 ORDER BY event_id) TO 'full_b.jsonl' (FORMAT JSON);
SET VARIABLE trace_a = 'full_a.jsonl';
SET VARIABLE trace_b = 'full_b.jsonl';
.read analysis.sql

SELECT verify(count(*) = 16 AND count(*) FILTER (discarded) = 14
    AND count(*) FILTER (event_id IN (9,11)) = 0
    AND count(*) FILTER (event_id = 3 AND NOT ambiguous AND occurrences = 1) = 2,
    'stable IDs require a complete tree scoped to one attempt') FROM trace_stable_ids;
SELECT verify(count(*) = 8 AND count(*) FILTER (ambiguous AND occurrences = 2) = 8
    AND count(*) FILTER (child_path = [0]) = 4 AND count(*) FILTER (child_path = [1]) = 4,
    'shared paths count separately for every pass including unchanged roots')
FROM trace_stable_ids WHERE event_id IN (5,6) AND kind = 'Scan';
SELECT verify(count(*) = 1 AND min(a.node_id) = 5 AND min(b.node_id) = 55,
    'unique stable ID matches across recordings with different local IDs')
FROM trace_stable_ids a JOIN trace_stable_ids b USING (query_id, try_id, step, rule, stable_id)
WHERE a.recording = 'a' AND b.recording = 'b' AND step = 29
    AND NOT a.ambiguous AND NOT b.ambiguous AND NOT a.discarded AND NOT b.discarded;

-- A path and its parent have explicit null IDs. The other branch remains addressable, with
-- duplicate scans. A missing ID in an older snapshot, in contrast, invalidates the whole pass.
INSERT INTO events (query_id, event_id, phase, rule, node_id, node, evidence) VALUES
    (4,1,'statement','start',0,NULL,'{"full":1}'),
    (4,2,'snapshot','node',2,'{"kind":"Scan","inputs":[],"columns":[],"stable_id":"Scan:v1:11111111111111111111111111111111"}','{}'),
    (4,3,'snapshot','node',3,'{"kind":"Scan","inputs":[],"columns":[],"stable_id":null}','{}'),
    (4,4,'snapshot','node',4,'{"kind":"Join","inputs":[2,2],"columns":[],"stable_id":"Join:v1:22222222222222222222222222222222"}','{}'),
    (4,5,'snapshot','node',5,'{"kind":"Join","inputs":[3,4],"columns":[],"stable_id":null}','{}'),
    (4,6,'logical','initial',5,NULL,'{}'),
    (4,8,'logical','prune',7,NULL,'{}'),
    (4,9,'snapshot','node',9,'{"kind":"Project","inputs":[7],"columns":[],"stable_id":"Project:v1:33333333333333333333333333333333"}','{}'),
    (4,10,'logical','prune',9,NULL,'{}'),
    (4,12,'logical','prune',11,NULL,'{}'),
    (4,25,'logical','prune',24,NULL,'{}'),
    (4,26,'snapshot','node',26,'{"kind":"Scan","inputs":[],"columns":[]}','{}'),
    (4,27,'snapshot','node',27,'{"kind":"Join","inputs":[2,26],"columns":[],"stable_id":null}','{}'),
    (4,28,'logical','prune',27,NULL,'{}'),
    (4,29,'statement','finish',0,NULL,'{}');
-- Exactly 500 occurrences, 501 via a wrapper, 501 via fan-out, then a small DAG with 8,191 paths.
INSERT INTO events (query_id, event_id, phase, rule, node_id, node)
SELECT 4, id, 'snapshot', 'node', id,
       json_object('kind', 'UnionAll', 'inputs', list_transform(range(n), lambda i: 2), 'columns', [],
                   'stable_id', 'UnionAll:v1:' || lpad(id::VARCHAR, 32, '0'))
FROM (VALUES (7,499), (11,500)) wide(id,n);
INSERT INTO events (query_id, event_id, phase, rule, node_id, node)
SELECT 4, id, 'snapshot', 'node', id,
       json_object('kind', 'Join', 'inputs', [child, child], 'columns', [],
                   'stable_id', 'Join:v1:' || lpad(id::VARCHAR, 32, '0'))
FROM (SELECT id, IF(id = 13, 2, id - 1) AS child FROM range(13,25) levels(id));
COPY (SELECT * FROM events WHERE query_id = 4 ORDER BY event_id) TO 'mixed.jsonl' (FORMAT JSON);
SET VARIABLE trace_a = 'mixed.jsonl';
RESET VARIABLE trace_b;
.read analysis.sql

SELECT verify(count(*) = 3 AND count(*) FILTER (child_path = [1] AND NOT ambiguous) = 1
    AND count(*) FILTER (child_path IN ([1,0], [1,1]) AND ambiguous AND occurrences = 2) = 2,
    'explicit unavailable IDs preserve independent branches and their occurrence paths')
FROM trace_stable_ids WHERE event_id = 6;
SELECT verify(count(*) = 500 AND count(*) FILTER (ambiguous AND occurrences = 499) = 499,
    'the occurrence cap includes the root') FROM trace_stable_ids WHERE event_id = 8;
SELECT verify(count(*) = 0, 'oversized or incomplete trees never return a partial match')
FROM trace_stable_ids WHERE event_id IN (10,12,25,28);

-- Retaining the IDs alone must not opt an anonymous recording into private comparisons.
UPDATE trace_events SET evidence = '{"full":0}' WHERE event_id = 1;
SELECT verify(count(*) = 0, 'stable IDs require explicit full detail') FROM trace_stable_ids;
