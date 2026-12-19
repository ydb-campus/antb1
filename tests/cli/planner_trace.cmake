# Each test has its own directory in this build. DuckDB sees only relative file names and
# the production analysis script from this checkout.
cmake_minimum_required(VERSION 3.28)
set(WORK "${CMAKE_CURRENT_BINARY_DIR}/harness.planner_trace.${CASE}")
set(ENV{TEST_TMPDIR} "${WORK}")
file(MAKE_DIRECTORY "${WORK}")
file(COPY_FILE "${ANALYSIS}" "${WORK}/analysis.sql")

function(run_cli name)
  # A sidecar is created exclusively. Remove only this test's previous recording.
  set(trace_args "")
  if(NOT name STREQUAL "plain")
    file(REMOVE "${WORK}/${name}.jsonl")
    set(trace_args --trace-out "${name}.jsonl")
  endif()
  execute_process(
    COMMAND "${CLI}" ${ARGN} --threads 1 --table "private_source=${EDGE}" ${trace_args}
    WORKING_DIRECTORY "${WORK}"
    RESULT_VARIABLE status
    OUTPUT_VARIABLE rows
    ERROR_VARIABLE err
  )
  if(NOT status STREQUAL "0")
    message(FATAL_ERROR "${name} exited with ${status}: ${err}")
  endif()
  if(name STREQUAL "plain")
    if(rows STREQUAL "" OR NOT rows MATCHES "private_output")
      message(FATAL_ERROR "The synthetic query must produce rows")
    endif()
    set(expected "${rows}" PARENT_SCOPE)
    file(WRITE "${WORK}/answer.json" "${rows}")
  elseif(NOT name STREQUAL "workload" AND NOT rows STREQUAL expected)
    message(FATAL_ERROR "Tracing changed JSON output for ${name}")
  endif()
endfunction()

if(CASE STREQUAL "consistency")
  set(
    query
    "SELECT a.i32 AS private_output FROM private_source a JOIN private_source b ON a.i16=b.i16 WHERE a.i32 > 121617 AND EXISTS (SELECT 1 FROM private_source c WHERE a.i32=c.i32) ORDER BY a.i32"
  )
  run_cli(plain query --format json -c "${query}")
  run_cli(detailed query --format json -c "${query}" --trace search --trace-plans all)
  run_cli(changed query --format json -c "${query}" --trace decisions --trace-plans changed)
  run_cli(addresses query --format json -c "${query}" --trace decisions --trace-plans all --trace-full)
  run_cli(selected query --format json -c "${query}" --trace decisions --trace-rule part_predicate)
  run_cli(capped query --format json -c "${query}" --trace search --trace-plans all --trace-limit 18)
  file(WRITE "${WORK}/queries.sql" "${query}\nSELECT private_missing FROM private_source\n")
  run_cli(workload bench --queries queries.sql --tries 2 --out - --trace decisions)
endif()

file(READ "${CMAKE_CURRENT_LIST_DIR}/planner_trace_${CASE}.sql" checks)
file(
  WRITE "${WORK}/checks.sql"
  [=[
SET threads = 1;
SET autoinstall_known_extensions = false;
SET autoload_known_extensions = false;
SET enable_progress_bar = false;
]=]
  "${checks}\n"
)
execute_process(
  COMMAND "${DUCKDB}" -no-init -batch -noheader -list -bail -f checks.sql
  WORKING_DIRECTORY "${WORK}"
  RESULT_VARIABLE status
  OUTPUT_VARIABLE out
  ERROR_VARIABLE err
)
if(NOT status STREQUAL "0")
  message(FATAL_ERROR "Planner trace ${CASE} failed (${status}): ${err}\n${out}")
endif()
