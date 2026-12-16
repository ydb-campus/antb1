# antb1-slt: sqllogictest runner (tests/slt/README.md). The DuckDB oracle is linked only here, never into src/.
add_library(
  antb1_slt_lib
  STATIC
  runner/answers.cc
  runner/antb1_engine.cc
  runner/canonical.cc
  runner/clickbench.cc
  runner/difftest.cc
  runner/ordered_compare.cc
  runner/query_file.cc
  runner/query_gen.cc
  runner/ratchet.cc
  runner/result_diff.cc
  runner/runner.cc
  runner/sha256.cc
  runner/slt_file.cc
  runner/tables.cc
  runner/unordered_limit.cc
)
# SHA-256 hashes every fixture value (harness.fixtures.digest): optimize it in Debug builds too.
set_source_files_properties(runner/sha256.cc PROPERTIES COMPILE_OPTIONS "-O2")
# runner/ for the runner headers; tests/slt for supported_features.h (also used by tests/metamorphic).
target_include_directories(antb1_slt_lib PUBLIC "${CMAKE_CURRENT_SOURCE_DIR}/runner" "${CMAKE_CURRENT_SOURCE_DIR}")
target_link_libraries(
  antb1_slt_lib
  PUBLIC antb1::engine antb1::io antb1::plan antb1::common Arrow::arrow_${ANTB1_ARROW_LINKAGE}
  PRIVATE antb1::build_options Parquet::parquet_${ANTB1_ARROW_LINKAGE}
)
if(ANTB1_HAVE_DUCKDB)
  target_sources(antb1_slt_lib PRIVATE runner/duckdb_engine.cc)
  target_link_libraries(antb1_slt_lib PUBLIC antb1_ext_duckdb)
  target_compile_definitions(antb1_slt_lib PUBLIC ANTB1_SLT_HAVE_DUCKDB)
endif()

add_executable(antb1-slt runner/main.cc)
target_link_libraries(antb1-slt PRIVATE antb1_slt_lib CLI11::CLI11 antb1::build_options)

antb1_add_gtest(
  antb1_slt_tests
  LABEL harness
  PREFIX harness
  SOURCES
    tests/answers_test.cc
    tests/antb1_engine_test.cc
    tests/canonical_test.cc
    tests/clickbench_test.cc
    tests/ratchet_test.cc
    tests/comparator_test.cc
    tests/limit_compare_test.cc
    tests/ordered_compare_test.cc
    tests/difftest_test.cc
    tests/join_tables.cc
    tests/query_file_test.cc
    tests/query_gen_test.cc
    tests/runner_test.cc
    tests/slt_file_test.cc
    tests/supported_features_test.cc
    tests/tables_test.cc
  LIBS antb1_slt_lib Parquet::parquet_${ANTB1_ARROW_LINKAGE}
)
# fuzz/ for sql_parser_property.h: generated queries must keep the parser's round-trip property.
target_include_directories(antb1_slt_tests PRIVATE "${PROJECT_SOURCE_DIR}/fuzz")
if(ANTB1_HAVE_DUCKDB)
  # Against the DuckDB library: plan::DuckDbFloatOf on seeded random literals, long runs of ties, the
  # adapter's DECIMAL columns and memory limit, the keywords DuckDB reads as table aliases, DuckDB's
  # reading of generated joins, the distinct counts DuckDB writes into Parquet footers and the type
  # fold of CASE values and UNION ALL columns (plan::CommonValueType) and upper() and lower() of every
  # codepoint (exec::CaseConvertValue).
  target_sources(
    antb1_slt_tests
    PRIVATE
      tests/duckdb_engine_test.cc
      tests/case_mapping_oracle_test.cc
      tests/float_literal_oracle_test.cc
      tests/ordered_compare_oracle_test.cc
      tests/parquet_hints_oracle_test.cc
      tests/query_gen_oracle_test.cc
      tests/table_alias_oracle_test.cc
      tests/type_fold_oracle_test.cc
  )
  # exec: exec::CaseConvertValue, which case_mapping_oracle_test.cc checks on every codepoint.
  target_link_libraries(antb1_slt_tests PRIVATE antb1::exec)
endif()

# Test cases: tests/slt/cases/<area>/<file>.slt -> slt.<area>.<file> (+ oracle.<area>.<file>).
file(GLOB _areas CONFIGURE_DEPENDS LIST_DIRECTORIES true "${CMAKE_CURRENT_SOURCE_DIR}/cases/*")
foreach(area_dir IN LISTS _areas)
  if(IS_DIRECTORY "${area_dir}")
    antb1_add_slt_suite(DIR "${area_dir}")
  endif()
endforeach()

# Parallel execution (label parallel, docs/adr/0013-parallel-execution.md): every case file on 4 engine threads,
# with batches of 1000 rows so that parts span several batches. Every result must equal the 1-thread result
# byte for byte, before any sorting (antb1-slt --same-as-threads), and the expectations as usual.
set(
  _parallel_slt
  --threads
  4
  --same-as-threads
  1
  --batch-size
  1000
)
foreach(area_dir IN LISTS _areas)
  if(IS_DIRECTORY "${area_dir}")
    get_filename_component(_area "${area_dir}" NAME)
    file(GLOB _files CONFIGURE_DEPENDS "${area_dir}/*.slt")
    foreach(file IN LISTS _files)
      get_filename_component(_stem "${file}" NAME_WE)
      set(_name "parallel.${_area}.${_stem}")
      antb1_slt_args(_args ${_name} --engine antb1 ${_parallel_slt})
      add_test(NAME ${_name} COMMAND antb1-slt run ${_args} "${file}")
      set_tests_properties(
        ${_name}
        PROPERTIES LABELS parallel FIXTURES_REQUIRED antb1_fixtures TIMEOUT 300
      )
      # ADR 0044: cost exercises DPhyp. Repeat join, subquery and aggregate
      # placement cases (including D25) with DPccp under the same settings.
      if(
        _area STREQUAL "joins"
        OR _area STREQUAL "subqueries"
        OR (_area STREQUAL "aggregates" AND _stem STREQUAL "placement")
      )
        foreach(_label slt parallel)
          set(_name "${_label}.dpccp.${_area}.${_stem}")
          antb1_slt_args(_args ${_name} --engine antb1 --join-order dpccp)
          if(_label STREQUAL "parallel")
            list(APPEND _args ${_parallel_slt})
          endif()
          add_test(NAME ${_name} COMMAND antb1-slt run ${_args} "${file}")
          set_tests_properties(
            ${_name}
            PROPERTIES LABELS ${_label} FIXTURES_REQUIRED antb1_fixtures TIMEOUT 300
          )
        endforeach()
      endif()
    endforeach()
  endif()
endforeach()

# Harness self-tests: selftest/mutate.slt passes as is (slt.selftest.mutate), and every corruption of the
# antb1 results must make the runner fail with exit code 1 and a FAIL line.
antb1_add_slt_suite(DIR selftest)
set(_mutate_file "${CMAKE_CURRENT_SOURCE_DIR}/selftest/mutate.slt")
set(
  _mutations
  value
  null
  drop-row
  extra-row
  extra-column
  type-name
  error
  unsupported
  succeed
  canary
) # runner.h: Mutation
foreach(kind IN LISTS _mutations)
  set(_name harness.slt.mutate.${kind})
  antb1_slt_args(_args ${_name} --engine antb1 --mutate ${kind})
  set(_require "FAIL .*mutate\\.slt:[0-9]+: " "SLT: FAIL ")
  if(kind STREQUAL "unsupported")
    list(APPEND _require "antb1 reports Unsupported" "unsupported=[1-9]")
  endif()
  antb1_add_expect_test(
    ${_name}
    LABELS harness
    FIXTURES_REQUIRED antb1_fixtures
    REQUIRE ${_require}
    COMMAND $<TARGET_FILE:antb1-slt> run ${_args} "${_mutate_file}"
  )
endforeach()

# Redaction canary: a mismatch reported with --redact must not print the SQL text or any value (the
# expected 10000, the mutated 100001), only ids, types, row counts and hashes.
set(_name harness.slt.redact)
set(
  _options
  --engine
  antb1
  --mutate
  value
  --redact
)
antb1_slt_args(_args ${_name} ${_options})
antb1_add_expect_test(
  ${_name}
  LABELS harness
  FIXTURES_REQUIRED antb1_fixtures
  REQUIRE "FAIL .*redact_canary\\.slt:[0-9]+: query I nosort \\[antb1\\]: result mismatch" "sha256: expected [0-9a-f]+"
  FORBID "SELECT" "COUNT" "hits_like_required" "(^|[^0-9a-f])10000" "100001"
  COMMAND $<TARGET_FILE:antb1-slt> run ${_args} "${CMAKE_CURRENT_SOURCE_DIR}/selftest/redact_canary.slt"
)

# Redaction canary with sentinels: canary/redact_sentinels.slt fails in every record, and a redacted
# report must not print any sentinel (SQL, expected and actual values, error messages, regexes).
set(_canary_regex "[aA][nN][tT][bB]1_[cC][aA][nN][aA][rR][yY]") # ANTB1_CANARY_*, antb1_canary_*
set(_name harness.slt.redact_sentinels)
antb1_slt_args(
  _args
  ${_name}
  --engine
  antb1
  --redact
  --mutate
  canary
)
antb1_add_expect_test(
  ${_name}
  LABELS harness
  FIXTURES_REQUIRED antb1_fixtures
  REQUIRE "FAIL .*redact_sentinels\\.slt:[0-9]+: query I nosort \\[antb1\\]: result mismatch" "SLT: FAIL .* failed=4 "
  FORBID "${_canary_regex}" "[sS][eE][lL][eE][cC][tT]"
  COMMAND $<TARGET_FILE:antb1-slt> run ${_args} "${CMAKE_CURRENT_SOURCE_DIR}/canary/redact_sentinels.slt"
)

# Random differential test (label diff): antb1 vs DuckDB on generated queries (runner/difftest.h),
# with a fixed seed. `pixi run diff-random` runs more (ANTB1_DIFF_SEED, ANTB1_DIFF_COUNT) over every table.
# diff.random names its tables (a table added to tables.txt would change every query of the seed);
# diff.decimal covers the DECIMAL columns of decimals.parquet with its own seed, and diff.star the first eight
# tables of the star schema of the join tests (tools/fixturegen/star.h) with another; it names them, so the
# tables added since (ADR 0037's PF1) do not change its queries. A new seed must pass `pixi run asan` first:
# DuckDB itself leaks on the queries of some seeds (docs/testing.md).
set(
  _diff_tables
  --table
  hits_like
  --table
  hits_like_nulls
  --table
  hits_like_split
  --table
  hits_like_required
  --table
  edge
  --table
  floats
  --table
  empty
)
set(
  _star_tables
  --table
  trips
  --table
  riders
  --table
  drivers
  --table
  zones
  --table
  cities
  --table
  shifts
  --table
  tariffs
  --table
  promos
)
if(ANTB1_HAVE_DUCKDB)
  function(antb1_add_random_diff name)
    antb1_slt_args(_args ${name} ${ARGN})
    add_test(
      NAME ${name}
      COMMAND antb1-slt diff ${_args} ${_diff_tables} --seed 20260925 --count 300
    )
    set_tests_properties(
      ${name}
      PROPERTIES LABELS diff FIXTURES_REQUIRED antb1_fixtures TIMEOUT 300
    )
  endfunction()
  antb1_add_random_diff(diff.random)
  antb1_add_random_diff(diff.dpccp.random --join-order dpccp)
  antb1_slt_args(_args diff.decimal)
  add_test(
    NAME diff.decimal
    COMMAND antb1-slt diff ${_args} --table decimals --seed 20261003 --count 300
  )
  set_tests_properties(
    diff.decimal
    PROPERTIES LABELS diff FIXTURES_REQUIRED antb1_fixtures TIMEOUT 300
  )
  # The same queries (seed) on 4 threads with 700-row batches: DuckDB's answers, and the 1-thread results byte for
  # byte. (Seed 20260929 makes DuckDB itself leak under ASan: MIN of VARCHAR with GROUP BY and LIMIT.) In two
  # interleaved halves of the 300 queries (--shard), since the whole took 200 to 300 seconds under ASan against the
  # 300-second timeout: together they run every query diff.random runs.
  foreach(_half 1 2)
    antb1_slt_args(
      _args
      parallel.diff.random.${_half}of2
      --threads
      4
      --same-as-threads
      1
      --batch-size
      700
    )
    add_test(
      NAME parallel.diff.random.${_half}of2
      COMMAND antb1-slt diff ${_args} ${_diff_tables} --seed 20260925 --count 300 --shard ${_half}/2
    )
    set_tests_properties(
      parallel.diff.random.${_half}of2
      PROPERTIES LABELS parallel FIXTURES_REQUIRED antb1_fixtures TIMEOUT 300
    )
  endforeach()
  # Same star queries on both searches. The parallel run uses 97-row batches,
  # fewer than the rows of every part of trips and shifts, so a part spans several batches.
  function(antb1_add_star_diff name label)
    antb1_slt_args(_args ${name} ${ARGN})
    add_test(
      NAME ${name}
      COMMAND antb1-slt diff ${_args} ${_star_tables} --seed 20261005 --count 300
    )
    set_tests_properties(
      ${name}
      PROPERTIES LABELS ${label} FIXTURES_REQUIRED antb1_fixtures TIMEOUT 300
    )
  endfunction()
  set(
    _parallel_star
    --threads
    4
    --same-as-threads
    1
    --batch-size
    97
  )
  antb1_add_star_diff(diff.star diff)
  antb1_add_star_diff(diff.dpccp.star diff --join-order dpccp)
  antb1_add_star_diff(parallel.diff.star parallel ${_parallel_star})
  antb1_add_star_diff(parallel.dpccp.diff.star parallel ${_parallel_star} --join-order dpccp)

  # Self-tests: the differential test must catch every corruption of antb1's results. They run over the 16
  # tables tables.txt held before ADR 0037's PF1, in its order: the generator draws over the tables it is
  # given, so a table added to tables.txt would change their 12 queries.
  set(
    _mutate_tables
    --table
    hits_like
    --table
    hits_like_nulls
    --table
    hits_like_split
    --table
    hits_like_required
    --table
    edge
    --table
    floats
    --table
    decimals
    --table
    empty
    --table
    trips
    --table
    riders
    --table
    drivers
    --table
    zones
    --table
    cities
    --table
    shifts
    --table
    tariffs
    --table
    promos
  )
  foreach(
    kind
    IN
    ITEMS value null drop-row extra-row extra-column type-name error unsupported canary
  )
    set(_name harness.diff.mutate.${kind})
    antb1_slt_args(
      _args
      ${_name}
      --seed
      1
      --count
      12
      --mutate
      ${kind}
      ${_mutate_tables}
    )
    set(
      _require
      "FAIL diff case [0-9]+ \\(seed 1, "
      "ANTB1_DIFF_SEED=1 ANTB1_DIFF_ONLY=[0-9]+ pixi run diff-random"
      "DIFF: FAIL "
    )
    if(kind STREQUAL "unsupported")
      list(APPEND _require "antb1 reports Unsupported for a query that uses only supported features")
    endif()
    antb1_add_expect_test(
      ${_name}
      LABELS harness
      FIXTURES_REQUIRED antb1_fixtures
      REQUIRE ${_require}
      COMMAND $<TARGET_FILE:antb1-slt> diff ${_args}
    )
  endforeach()

  # Keep the explicit selection in the replay even when it matches the default.
  foreach(_mode dpccp dphyp)
    set(_name harness.diff.${_mode}_repro)
    antb1_slt_args(
      _args
      ${_name}
      --seed
      1
      --count
      12
      --mutate
      value
      --join-order
      ${_mode}
      ${_mutate_tables}
    )
    antb1_add_expect_test(
      ${_name}
      LABELS harness
      FIXTURES_REQUIRED antb1_fixtures
      REQUIRE "ANTB1_DIFF_SEED=1 ANTB1_DIFF_ONLY=[0-9]+ pixi run diff-random --join-order ${_mode}"
      COMMAND $<TARGET_FILE:antb1-slt> diff ${_args}
    )
  endforeach()

  # Redaction canary: the only table is named after a sentinel (it appears in the SQL only) and antb1's
  # first value becomes a sentinel; a redacted report prints neither, nor any SQL.
  set(_name harness.diff.redact)
  antb1_slt_args(
    _args
    ${_name}
    TABLES "${CMAKE_CURRENT_SOURCE_DIR}/canary/tables.txt"
    --seed
    1
    --count
    12
    --redact
    --mutate
    canary
  )
  antb1_add_expect_test(
    ${_name}
    LABELS harness
    FIXTURES_REQUIRED antb1_fixtures
    REQUIRE
      "FAIL diff case [0-9]+ \\(seed 1, supported features\\): result mismatch"
      "sha256: DuckDB [0-9a-f]+"
      "DIFF: FAIL "
    FORBID "${_canary_regex}" "[sS][eE][lL][eE][cC][tT]"
    COMMAND $<TARGET_FILE:antb1-slt> diff ${_args}
  )

  # `antb1-slt queries` and `antb1-slt clickbench` (the ClickBench data tests, tests/data) on the canary query
  # file: a correct run passes, corrupted answers and ratchet differences fail, and a redacted report prints
  # neither the SQL (it names the sentinel table) nor a value.
  set(_queries "${CMAKE_CURRENT_SOURCE_DIR}/canary/canary_queries.sql")
  set(_canary_tables TABLES "${CMAKE_CURRENT_SOURCE_DIR}/canary/tables.txt")
  set(_redacted_forbid FORBID "${_canary_regex}" "[sS][eE][lL][eE][cC][tT]")
  set(_cases pass mutate.value mutate.unsupported redact)
  set(_opts_pass "")
  set(_exit_pass 0)
  set(_require_pass "QUERIES: PASS .* queries=2 compared=1 pending=1 rejected=0 failed=0")
  set(_opts_mutate.value --mutate value)
  set(_exit_mutate.value 1)
  set(_require_mutate.value "FAIL .*canary_queries\\.sql:[0-9]+: result mismatch" "QUERIES: FAIL ")
  set(_opts_mutate.unsupported --mutate unsupported)
  set(_exit_mutate.unsupported 1)
  set(_require_mutate.unsupported "antb1 reports Unsupported for a query that uses only supported features")
  set(_opts_redact --redact --mutate canary)
  set(_exit_redact 1)
  set(_require_redact "FAIL .*canary_queries\\.sql:[0-9]+: result mismatch" "sha256: DuckDB [0-9a-f]+" "QUERIES: FAIL ")
  foreach(case IN LISTS _cases)
    set(_name harness.queries.${case})
    antb1_slt_args(_args ${_name} ${_canary_tables} ${_opts_${case}})
    set(_forbid "")
    if(case STREQUAL "redact")
      set(_forbid ${_redacted_forbid})
    endif()
    antb1_add_expect_test(
      ${_name}
      LABELS harness
      FIXTURES_REQUIRED antb1_fixtures
      EXIT_CODE ${_exit_${case}}
      REQUIRE ${_require_${case}} ${_forbid}
      COMMAND $<TARGET_FILE:antb1-slt> queries ${_args} "${_queries}"
    )
  endforeach()

  # clickbench: the ratchet (canary/status_pass_*.json) must equal the passing queries exactly.
  set(_cases pass unexpected_pass unexpected_fail redact)
  set(_status_pass q0)
  set(_exit_pass 0)
  set(_require_pass "Q0: pass" "Q1: unsupported" "CLICKBENCH: PASS queries=2 pass=\\[0\\]")
  set(_status_unexpected_pass none)
  set(_exit_unexpected_pass 1)
  set(_require_unexpected_pass "FAIL Q0: unexpected pass" "CLICKBENCH: FAIL ")
  set(_status_unexpected_fail q0_q1)
  set(_exit_unexpected_fail 1)
  set(_require_unexpected_fail "FAIL Q1: unexpected fail" "CLICKBENCH: FAIL ")
  set(_status_redact q0)
  set(_opts_redact --redact --mutate canary)
  set(_exit_redact 1)
  set(_require_redact "FAIL Q0: result mismatch" "sha256: DuckDB [0-9a-f]+" "CLICKBENCH: FAIL ")
  set(_opts_pass "")
  set(_opts_unexpected_pass "")
  set(_opts_unexpected_fail "")
  foreach(case IN LISTS _cases)
    set(_name harness.clickbench.${case})
    set(_status "${CMAKE_CURRENT_SOURCE_DIR}/canary/status_pass_${_status_${case}}.json")
    antb1_slt_args(_args ${_name} ${_canary_tables} --status "${_status}" ${_opts_${case}})
    set(_forbid "")
    if(case STREQUAL "redact")
      set(_forbid ${_redacted_forbid})
    endif()
    antb1_add_expect_test(
      ${_name}
      LABELS harness
      FIXTURES_REQUIRED antb1_fixtures
      EXIT_CODE ${_exit_${case}}
      REQUIRE ${_require_${case}} ${_forbid}
      COMMAND $<TARGET_FILE:antb1-slt> clickbench ${_args} "${_queries}"
    )
  endforeach()

  # `antb1-slt answers` (runner/answers.h) on our own queries over the canary table and their answers, written
  # into the build tree (lint R009 keeps files named like q01.sql out of the repository). Each answer is spelled
  # as a check must accept it: a DECIMAL without its trailing zeros (Q2), rows in another order (Q3), NULL as an
  # empty field (Q4). The run passes; with --mutate canary every query fails, and the report, redacted without
  # --redact, prints no SQL and no value. --show-values prints them (here our own canary values, so the test unsets
  # GITHUB_ACTIONS) and is refused on GitHub Actions.
  set(_answers_dir "${CMAKE_CURRENT_BINARY_DIR}/answers-canary")
  file(WRITE "${_answers_dir}/queries/q01.sql" "SELECT COUNT(*) /* ANTB1_CANARY_SQL */ FROM antb1_canary_table;\n")
  file(WRITE "${_answers_dir}/answers/q01.csv" "count_star()\n12\n")
  file(
    WRITE "${_answers_dir}/queries/q02.sql"
    "SELECT SUM(CAST(id AS DECIMAL(15,2))) AS total FROM antb1_canary_table;\n"
  )
  file(WRITE "${_answers_dir}/answers/q02.csv" "total\n66\n")
  file(
    WRITE "${_answers_dir}/queries/q03.sql"
    "SELECT id, 'antb1_canary_text' AS t FROM antb1_canary_table WHERE id < 3;\n"
  )
  file(WRITE "${_answers_dir}/answers/q03.csv" "id|t\n2|antb1_canary_text\n1|antb1_canary_text\n0|antb1_canary_text\n")
  file(
    WRITE "${_answers_dir}/queries/q04.sql"
    "SELECT CAST(NULL AS INTEGER) AS n FROM antb1_canary_table WHERE id = 0;\n"
  )
  file(WRITE "${_answers_dir}/answers/q04.csv" "n\n\n")
  set(_answers_args --queries "${_answers_dir}/queries" --answers "${_answers_dir}/answers")
  set(_cases pass redact show_values show_values_on_ci)
  set(_opts_pass "")
  set(_exit_pass 0)
  set(
    _require_pass
    "Q1: pass\n"
    "Q2: pass\n"
    "Q3: pass \\(rows in another order\\)\n"
    "Q4: pass\n"
    "ANSWERS: PASS queries=4 passed=4 reordered=1 failed=0"
  )
  set(_opts_redact --mutate canary)
  set(_exit_redact 1)
  set(
    _require_redact
    "FAIL Q1: result mismatch: values differ"
    "sha256: answer [0-9a-f]+"
    "--show-values --only 1\n"
    "ANSWERS: FAIL queries=4 passed=0 reordered=0 failed=4"
  )
  set(
    _opts_show_values
    --mutate
    canary
    --show-values
    --only
    1
  )
  set(_exit_show_values 1)
  set(
    _require_show_values
    "FAIL Q1: result mismatch: values differ\n  SQL:\n    SELECT COUNT\\(\\*\\) /\\* ANTB1_CANARY_SQL \\*/ FROM antb1_canary_table\n"
    "row 0: answer 12\n +DuckDB ANTB1_CANARY_VALUE\n"
    "  repro:\n.* --show-values --only 1\n"
  )
  set(_opts_show_values_on_ci --show-values)
  set(_exit_show_values_on_ci 2)
  set(_require_show_values_on_ci "--show-values .*refused when GITHUB_ACTIONS=true")
  foreach(case IN LISTS _cases)
    set(_name harness.answers.${case})
    antb1_slt_args(_args ${_name} ${_canary_tables} ${_answers_args} ${_opts_${case}})
    set(_forbid ${_redacted_forbid})
    if(case STREQUAL "show_values")
      set(_forbid "")
    endif()
    antb1_add_expect_test(
      ${_name}
      LABELS harness
      FIXTURES_REQUIRED antb1_fixtures
      EXIT_CODE ${_exit_${case}}
      REQUIRE ${_require_${case}} ${_forbid}
      COMMAND $<TARGET_FILE:antb1-slt> answers ${_args}
    )
  endforeach()
  set_tests_properties(harness.answers.show_values PROPERTIES ENVIRONMENT_MODIFICATION "GITHUB_ACTIONS=unset:")
  set_tests_properties(harness.answers.show_values_on_ci PROPERTIES ENVIRONMENT "GITHUB_ACTIONS=true")

  # `antb1-slt tpch` (runner/ratchet.h; the ratchet of the queries derived from TPC-H, tests/tpch) on our own numbered
  # queries over the canary table marked `redact`, written into the build tree (lint R009). Each case is a directory
  # of queries and a ratchet: a recursive CTE is the standard unsupported query, so all-unsupported passes; and an
  # unexpected pass, an unexpected fail, a wrong answer (--mutate canary), and a parse, bind or execution error (only
  # Unsupported is a clean failure for this workload) each fail with a redacted report.
  set(_tpch_selftest "${CMAKE_CURRENT_BINARY_DIR}/tpch-selftest")
  set(
    _unsupported
    "WITH RECURSIVE countdown(n) AS (SELECT COUNT(*) FROM (SELECT * FROM antb1_canary_table LIMIT 3) AS seed UNION ALL SELECT n - 1 FROM countdown WHERE n > 0) SELECT COUNT(*) FROM countdown;\n"
  )
  set(_answered "SELECT COUNT(*) FROM antb1_canary_table;\n")
  set(_q1_pass "${_unsupported}")
  set(_q1_unexpected_pass "${_answered}")
  set(_q1_unexpected_fail "${_unsupported}")
  set(_q1_wrong_answer "${_answered}")
  set(_q1_parse_error "SELECT FROM antb1_canary_table WHERE;\n")
  set(_q1_bind_error "SELECT antb1_no_such_column FROM antb1_canary_table;\n")
  set(_q1_execution_error "SELECT id * 9223372036854775807 FROM antb1_canary_table;\n")
  set(
    _cases
    pass
    unexpected_pass
    unexpected_fail
    wrong_answer
    parse_error
    bind_error
    execution_error
  )
  set(
    _require_pass
    "Q1: running\nQ1: unsupported\nQ2: running\nQ2: unsupported\n"
    "TPCH: PASS queries=2 pass=\\[\\] unsupported=2 rejected=0 failed=0 ratchet=\\[\\]\n"
  )
  set(_require_unexpected_pass "FAIL Q1: unexpected pass: antb1 answers Q1 and equals DuckDB")
  set(_require_unexpected_fail "FAIL Q1: unexpected fail: the ratchet .* lists Q1, but it no longer passes")
  set(_require_wrong_answer "FAIL Q1: result mismatch" "sha256: DuckDB [0-9a-f]+")
  set(_require_parse_error "FAIL Q1: antb1 fails with a parse error; a query derived from TPC-H")
  set(_require_bind_error "FAIL Q1: antb1 fails with a bind error; a query derived from TPC-H")
  set(_require_execution_error "FAIL Q1: antb1 fails with an execution error; a query derived from TPC-H")
  foreach(case IN LISTS _cases)
    set(_name harness.tpch.status.${case})
    set(_dir "${_tpch_selftest}/${case}")
    file(WRITE "${_dir}/queries/q01.sql" "${_q1_${case}}")
    file(WRITE "${_dir}/queries/q02.sql" "${_unsupported}")
    set(_pass "")
    if(case MATCHES "^(unexpected_fail|wrong_answer)$")
      set(_pass 1)
    endif()
    file(WRITE "${_dir}/status.json" "{\"pass\": [${_pass}]}\n")
    set(_exit 1)
    set(_options "")
    if(case STREQUAL "pass")
      set(_exit 0)
    elseif(case STREQUAL "wrong_answer")
      set(_options --mutate canary)
    endif()
    antb1_slt_args(
      _args
      ${_name}
      TABLES "${CMAKE_CURRENT_SOURCE_DIR}/canary/tables_redact.txt"
      --queries
      "${_dir}/queries"
      --status
      "${_dir}/status.json"
      --memory-limit
      1GiB
      ${_options}
    )
    set(_require ${_require_${case}})
    if(NOT case STREQUAL "pass")
      list(APPEND _require "TPCH: FAIL queries=2 ")
    endif()
    if(NOT case MATCHES "^(pass|unexpected_pass)$")
      list(APPEND _require "--show-values --only 1\n")
    endif()
    antb1_add_expect_test(
      ${_name}
      LABELS harness
      FIXTURES_REQUIRED antb1_fixtures
      EXIT_CODE ${_exit}
      REQUIRE ${_require} ${_redacted_forbid}
      COMMAND $<TARGET_FILE:antb1-slt> tpch ${_args}
    )
  endforeach()
  # `antb1-slt tpcds` runs the same ratchet with the workload of the queries derived from TPC-DS (tests/tpcds): its
  # own summary and clean-failure rule, over the pass and parse_error cases above.
  foreach(case IN ITEMS pass parse_error)
    set(_name harness.tpcds.status.${case})
    set(_dir "${_tpch_selftest}/${case}")
    antb1_slt_args(
      _args
      ${_name}
      TABLES "${CMAKE_CURRENT_SOURCE_DIR}/canary/tables_redact.txt"
      --queries
      "${_dir}/queries"
      --status
      "${_dir}/status.json"
      --memory-limit
      1GiB
    )
    if(case STREQUAL "pass")
      set(_exit 0)
      set(_require "TPCDS: PASS queries=2 pass=\\[\\] unsupported=2 rejected=0 failed=0 ratchet=\\[\\]\n")
    else()
      set(_exit 1)
      set(
        _require
        "FAIL Q1: antb1 fails with a parse error; a query derived from TPC-DS that antb1 does not answer must fail "
        "TPCDS: FAIL queries=2 "
      )
    endif()
    antb1_add_expect_test(
      ${_name}
      LABELS harness
      FIXTURES_REQUIRED antb1_fixtures
      EXIT_CODE ${_exit}
      REQUIRE ${_require} ${_redacted_forbid}
      COMMAND $<TARGET_FILE:antb1-slt> tpcds ${_args}
    )
  endforeach()
  # --costs (runner/ratchet.h, RatchetCosts): each outcome line gets the query's seconds, and antb1's own seconds and
  # peak memory where antb1 answered; the workload's disclaimer comes first and after the summary; the file holds one
  # JSON record per line and never a query's text; a repro line leaves --costs out, so that it cannot overwrite the
  # run's file; a query over the memory limit is a memory error, an unclean failure with the outcome "memory error"
  # that tools/ci/tpc_costs.py knows; and a costs file that cannot be written is a setup error.
  # print_file_after.cmake prints the file after the run, for the REQUIRE and FORBID regexes.
  set(_costs_dir "${_tpch_selftest}/costs")
  file(WRITE "${_costs_dir}/queries/q01.sql" "${_answered}")
  file(WRITE "${_costs_dir}/queries/q02.sql" "${_unsupported}")
  file(WRITE "${_costs_dir}/status.json" "{\"pass\": [1]}\n")
  set(_seconds "[0-9]+\\.[0-9][0-9][0-9] s")
  set(_number "[0-9]+\\.[0-9]+")
  foreach(case IN ITEMS tpch tpch_repro tpch_memory tpcds)
    set(_name harness.${case}.status.costs)
    set(_workload ${case})
    set(_dir "${_costs_dir}")
    set(_exit 0)
    set(_limit 1GiB)
    set(_limit_bytes 1073741824)
    set(_summary "PASS queries=2 pass=\\[1\\] unsupported=1 rejected=0 failed=0 ratchet=\\[1\\] geomean=${_number}s\n")
    if(case STREQUAL "tpch_repro")
      set(_name harness.tpch.status.costs_repro)
      set(_workload tpch)
      set(_dir "${_tpch_selftest}/unexpected_fail")
      set(_exit 1)
      set(_summary "FAIL queries=2 pass=\\[\\] unsupported=2 rejected=0 failed=1 ratchet=\\[1\\] geomean=n/a\n")
    elseif(case STREQUAL "tpch_memory")
      set(_name harness.tpch.status.costs_memory)
      set(_workload tpch)
      set(_exit 1)
      set(_limit 64)
      set(_limit_bytes 64)
      set(_summary "FAIL queries=2 pass=\\[\\] unsupported=1 rejected=0 failed=1 ratchet=\\[1\\] geomean=n/a\n")
    endif()
    set(_file "${_tpch_selftest}/${case}.costs.jsonl")
    antb1_slt_args(
      _args
      ${_name}
      TABLES "${CMAKE_CURRENT_SOURCE_DIR}/canary/tables_redact.txt"
      --queries
      "${_dir}/queries"
      --status
      "${_dir}/status.json"
      --memory-limit
      ${_limit}
      --costs
      "${_file}"
    )
    if(_workload STREQUAL "tpch")
      set(_bench TPC-H)
    else()
      set(_bench TPC-DS)
    endif()
    string(
      CONCAT _disclaimer
      "This workload is derived from the ${_bench} Benchmark and is not comparable to published ${_bench} Benchmark "
      "results, as this implementation does not comply with all requirements of the ${_bench} Benchmark\\.\n"
    )
    set(
      _require
      "^${_disclaimer}Q1: running\n"
      "${_summary}${_disclaimer}"
      "{\"record\": \"run\", \"workload\": \"${_workload}\", \"test\": \"${_name}\", \"shard\": \"1/1\", "
      "\"threads\": 1, \"same_as_threads\": null, \"memory_limit_bytes\": ${_limit_bytes}}\n"
      "{\"record\": \"running\", \"query\": 2}\n{\"record\": \"query\", \"query\": 2, \"outcome\": "
      "\"unsupported\", \"ratchet\": \"ok\", \"seconds\": ${_number}, \"antb1_seconds\": null, "
      "\"peak_memory_bytes\": null}\n"
    )
    if(case STREQUAL "tpch_repro")
      list(
        APPEND _require
        "Q1: unsupported \\(${_seconds}\\)\n"
        "\"query\": 1, \"outcome\": \"unsupported\", \"ratchet\": \"unexpected fail\""
        "--show-values --only 1\n"
        "{\"record\": \"end\", \"queries\": 2, \"passed\": 0, \"failed\": 1, \"wall_seconds\": ${_number}}\n"
      )
    elseif(case STREQUAL "tpch_memory")
      list(
        APPEND _require
        "Q1: memory error \\(${_seconds}\\)\n"
        "FAIL Q1: antb1 fails with a memory error; a query derived from TPC-H"
        "{\"record\": \"query\", \"query\": 1, \"outcome\": \"memory error\", \"ratchet\": \"fail\", \"seconds\": "
        "${_number}, \"antb1_seconds\": null, \"peak_memory_bytes\": null}\n"
        "{\"record\": \"end\", \"queries\": 2, \"passed\": 0, \"failed\": 1, \"wall_seconds\": ${_number}}\n"
      )
    else()
      list(
        APPEND _require
        "Q1: pass \\(${_seconds}, antb1 ${_seconds}, peak [0-9]+\\.[0-9] MiB\\)\nQ2: running\nQ2: unsupported "
        "\\(${_seconds}\\)\n"
        "{\"record\": \"query\", \"query\": 1, \"outcome\": \"pass\", \"ratchet\": \"ok\", \"seconds\": "
        "${_number}, \"antb1_seconds\": ${_number}, \"peak_memory_bytes\": [1-9][0-9]*}\n"
        "{\"record\": \"end\", \"queries\": 2, \"passed\": 1, \"failed\": 0, \"wall_seconds\": ${_number}}\n"
      )
    endif()
    antb1_add_expect_test(
      ${_name}
      LABELS harness
      FIXTURES_REQUIRED antb1_fixtures
      EXIT_CODE ${_exit}
      REQUIRE ${_require} ${_redacted_forbid} "--costs"
      COMMAND
        ${CMAKE_COMMAND}
        "-DFILE=${_file}"
        -P
        "${CMAKE_CURRENT_SOURCE_DIR}/print_file_after.cmake"
        --
        $<TARGET_FILE:antb1-slt>
        ${_workload}
        ${_args}
    )
  endforeach()
  set(_name harness.tpch.status.costs_unwritable)
  antb1_slt_args(
    _args
    ${_name}
    TABLES "${CMAKE_CURRENT_SOURCE_DIR}/canary/tables_redact.txt"
    --queries
    "${_costs_dir}/queries"
    --status
    "${_costs_dir}/status.json"
    --memory-limit
    1GiB
    --costs
    "${_costs_dir}/status.json/costs.jsonl"
  )
  antb1_add_expect_test(
    ${_name}
    LABELS harness
    FIXTURES_REQUIRED antb1_fixtures
    EXIT_CODE 3
    REQUIRE "antb1-slt: cannot write the costs file " ${_redacted_forbid}
    COMMAND $<TARGET_FILE:antb1-slt> tpch ${_args}
  )
  # --oracle-memory-limit caps the DuckDB oracle's memory (DuckDbEngine::Make), and every TPC ratchet registration
  # passes 1GiB: beyond it DuckDB spills to the temp dir, and a query that still does not fit fails with an
  # out-of-memory error, whose kind is all that a redacted log shows. Under 1 KiB, DuckDB cannot run the canary query
  # that antb1 answers, and the repro line keeps the cap; a size the option does not take is a usage error.
  foreach(case IN ITEMS oracle_memory oracle_memory_invalid)
    set(_name harness.tpch.status.${case})
    if(case STREQUAL "oracle_memory")
      set(_limit 1KiB)
      set(_exit 1)
      set(
        _require
        "Q1: DuckDB error\nFAIL Q1: antb1 answers, but DuckDB fails\n  error kind: Out of Memory Error\n"
        "--oracle-memory-limit 1KiB [^\n]*--show-values --only 1\n"
        "TPCH: FAIL queries=2 pass=\\[\\] unsupported=1 rejected=0 failed=1 ratchet=\\[1\\]\n"
      )
    else()
      set(_limit 0)
      set(_exit 2)
      set(_require "--oracle-memory-limit: expects a size such as 2GiB or 512MiB, got '0'")
    endif()
    antb1_slt_args(
      _args
      ${_name}
      TABLES "${CMAKE_CURRENT_SOURCE_DIR}/canary/tables_redact.txt"
      --queries
      "${_costs_dir}/queries"
      --status
      "${_costs_dir}/status.json"
      --memory-limit
      1GiB
      --oracle-memory-limit
      ${_limit}
    )
    antb1_add_expect_test(
      ${_name}
      LABELS harness
      FIXTURES_REQUIRED antb1_fixtures
      EXIT_CODE ${_exit}
      REQUIRE ${_require} ${_redacted_forbid}
      COMMAND $<TARGET_FILE:antb1-slt> tpch ${_args}
    )
  endforeach()
  # --shard-map (RatchetShard, ParseShardMap): the slices of --shard as a file. A slice runs the queries the map lists
  # for it; a map that does not split the queries into --shard's slices, each query in one, and --shard-map without
  # --shard are usage errors, and a map that cannot be read is a setup error.
  set(_map_dir "${_tpch_selftest}/shard_map")
  file(WRITE "${_map_dir}/map.json" "{\"shards\": [[2], [1]]}\n")
  file(WRITE "${_map_dir}/partial.json" "{\"shards\": [[1]]}\n")
  foreach(
    case
    IN
    ITEMS slice missing_query slices slices_more alone unreadable
  )
    set(_name harness.tpch.status.shard_map_${case})
    set(_exit 2)
    if(case STREQUAL "slice")
      set(_exit 0)
      set(_options --shard 1/2 --shard-map "${_map_dir}/map.json")
      set(_require "^Q2: running\nQ2: unsupported\nTPCH: PASS queries=1 pass=\\[\\] unsupported=1 ")
    elseif(case STREQUAL "missing_query")
      set(_options --shard 1/1 --shard-map "${_map_dir}/partial.json")
      set(_require "partial\\.json: Q2 is in no shard")
    elseif(case STREQUAL "slices")
      set(_options --shard 1/3 --shard-map "${_map_dir}/map.json")
      set(_require "map\\.json: slice count 2, but --shard 1/3 needs 3")
    elseif(case STREQUAL "slices_more")
      set(_options --shard 1/1 --shard-map "${_map_dir}/map.json")
      set(_require "map\\.json: slice count 2, but --shard 1/1 needs 1")
    elseif(case STREQUAL "alone")
      set(_options --shard-map "${_map_dir}/map.json")
      set(_require "--shard-map needs --shard K/N")
    else()
      set(_exit 3)
      set(_options --shard 1/2 --shard-map "${_map_dir}/no_such_map.json")
      set(_require "cannot read '[^\n]*no_such_map\\.json'")
    endif()
    antb1_slt_args(
      _args
      ${_name}
      TABLES "${CMAKE_CURRENT_SOURCE_DIR}/canary/tables_redact.txt"
      --queries
      "${_costs_dir}/queries"
      --status
      "${_costs_dir}/status.json"
      --memory-limit
      1GiB
      ${_options}
    )
    antb1_add_expect_test(
      ${_name}
      LABELS harness
      FIXTURES_REQUIRED antb1_fixtures
      EXIT_CODE ${_exit}
      REQUIRE ${_require} ${_redacted_forbid}
      COMMAND $<TARGET_FILE:antb1-slt> tpch ${_args}
    )
  endforeach()

  # The local report of the refused queries (RatchetOptions::refusals): antb1's messages quote the query, so the
  # reasons go only to <temp dir>/refusals.txt, never to the log, and not at all on GitHub Actions, where an earlier
  # run's file is removed too. The canary query is refused with a message that quotes a sentinel, from line 3 of its
  # file, which is where the report places it; check_refusals.cmake checks the file without printing it. Unredacted
  # (--show-values, a local repro), the log shows the message and its place.
  set(_refusals_dir "${_tpch_selftest}/refusals")
  set(_sentinel antb1_canary_unit)
  file(
    WRITE "${_refusals_dir}/queries/q01.sql"
    "\n-- the statement starts on line 3\nSELECT date_trunc('${_sentinel}', id) FROM antb1_canary_table;\n"
  )
  file(WRITE "${_refusals_dir}/status.json" "{\"pass\": []}\n")
  file(WRITE "${_refusals_dir}/status_unsorted.json" "{\"pass\": [2, 1]}\n")
  foreach(
    case
    IN
    ITEMS local actions shown only setup unwritable
  )
    set(_name harness.tpch.status.refusals_${case})
    set(_status "${_refusals_dir}/status.json")
    set(_costs "${CMAKE_BINARY_DIR}/slt-tmp/${_name}/costs.jsonl")
    set(_extra "")
    if(case STREQUAL "local")
      set(_extra --costs "${_costs}")
    elseif(case STREQUAL "only")
      set(_extra --only 1)
    elseif(case STREQUAL "setup")
      set(_status "${_refusals_dir}/status_unsorted.json")
    endif()
    antb1_slt_args(
      _args
      ${_name}
      TABLES "${CMAKE_CURRENT_SOURCE_DIR}/canary/tables_redact.txt"
      --queries
      "${_refusals_dir}/queries"
      --status
      "${_status}"
      --memory-limit
      1GiB
      ${_extra}
    )
    if(case STREQUAL "shown")
      antb1_add_expect_test(
        ${_name}
        LABELS harness
        FIXTURES_REQUIRED antb1_fixtures
        EXIT_CODE 0
        REQUIRE
          "Q1: unsupported\n  date_trunc\\(\\) with the unit '${_sentinel}' is not supported [^\n]*\\(line 3, column 19\\)\n"
          "refusals: [^\n]*/refusals\\.txt\n"
        COMMAND $<TARGET_FILE:antb1-slt> tpch ${_args} --show-values
      )
      set_tests_properties(${_name} PROPERTIES ENVIRONMENT_MODIFICATION "GITHUB_ACTIONS=unset:")
      continue()
    endif()
    set(_check "-DFILE=${CMAKE_BINARY_DIR}/slt-tmp/${_name}/refusals.txt" "-DSENTINEL=${_sentinel}")
    set(_exit 0)
    set(_require "TPCH: PASS queries=1 ")
    if(case STREQUAL "local")
      list(APPEND _check -DEXPECT=present "-DLINE=\nQ1\t3:19\t[^\n]*'${_sentinel}'" "-DCOSTS=${_costs}")
      list(
        APPEND _require
        "refusals: [^\n]*/refusals\\.txt\n"
        "refusals file: holds the sentinel at its place; costs file: no sentinel"
      )
    elseif(case STREQUAL "actions")
      list(APPEND _check -DEXPECT=absent -DPLANT=1)
      list(APPEND _require "refusals: not written on GitHub Actions\n" "refusals file: none")
    elseif(case STREQUAL "only")
      list(APPEND _check -DEXPECT=absent -DPLANT=1)
      list(APPEND _require "refusals: not written for --only\n" "refusals file: none")
    elseif(case STREQUAL "setup")
      # A run that fails in its setup (an unsorted ratchet, exit code 2) leaves no earlier run's report.
      list(APPEND _check -DEXPECT=absent -DPLANT=1)
      set(_require "refusals file: none")
      set(_exit 2)
    else()
      # A report the run can neither remove nor write (a directory in its place) is a setup error.
      list(APPEND _check -DEXPECT=unchecked -DPLANT_DIR=1)
      set(_require "antb1-slt: cannot write the refusals file ")
      set(_exit 3)
    endif()
    antb1_add_expect_test(
      ${_name}
      LABELS harness
      FIXTURES_REQUIRED antb1_fixtures
      EXIT_CODE ${_exit}
      REQUIRE ${_require} ${_redacted_forbid}
      COMMAND
        ${CMAKE_COMMAND}
        ${_check}
        -P
        "${CMAKE_CURRENT_SOURCE_DIR}/check_refusals.cmake"
        --
        $<TARGET_FILE:antb1-slt>
        tpch
        ${_args}
    )
    if(case STREQUAL "actions")
      set_tests_properties(${_name} PROPERTIES ENVIRONMENT "GITHUB_ACTIONS=true")
    else()
      set_tests_properties(${_name} PROPERTIES ENVIRONMENT_MODIFICATION "GITHUB_ACTIONS=unset:")
    endif()
  endforeach()

  # The `redact` option of a tables file (runner/tables.h): canary/tables_redact.txt marks the canary table, so every
  # report is redacted without --redact and its repro adds --show-values; an explicit --redact wins over
  # --show-values; `diff --list` (also with --redact over any tables) and `complete` are refused.
  set(_redact_tables TABLES "${CMAKE_CURRENT_SOURCE_DIR}/canary/tables_redact.txt")
  set(_name harness.slt.redact_table)
  antb1_slt_args(
    _args
    ${_name}
    ${_redact_tables}
    --engine
    antb1
    --mutate
    canary
  )
  antb1_add_expect_test(
    ${_name}
    LABELS harness
    FIXTURES_REQUIRED antb1_fixtures
    REQUIRE
      "FAIL .*redact_table\\.slt:[0-9]+: query I nosort \\[antb1\\]: result mismatch"
      "sha256: expected [0-9a-f]+"
      "--show-values\n"
      "SLT: FAIL "
      ${_redacted_forbid}
    COMMAND $<TARGET_FILE:antb1-slt> run ${_args} "${CMAKE_CURRENT_SOURCE_DIR}/canary/redact_table.slt"
  )
  set(_name harness.clickbench.redact_table)
  antb1_slt_args(
    _args
    ${_name}
    ${_redact_tables}
    --status
    "${CMAKE_CURRENT_SOURCE_DIR}/canary/status_pass_q0.json"
    --mutate
    canary
  )
  antb1_add_expect_test(
    ${_name}
    LABELS harness
    FIXTURES_REQUIRED antb1_fixtures
    REQUIRE
      "FAIL Q0: result mismatch"
      "sha256: DuckDB [0-9a-f]+"
      "--show-values --only 0\n"
      "CLICKBENCH: FAIL "
      ${_redacted_forbid}
    COMMAND $<TARGET_FILE:antb1-slt> clickbench ${_args} "${_queries}"
  )
  set(_name harness.queries.redact_wins)
  antb1_slt_args(
    _args
    ${_name}
    ${_redact_tables}
    --redact
    --show-values
    --mutate
    canary
  )
  antb1_add_expect_test(
    ${_name}
    LABELS harness
    FIXTURES_REQUIRED antb1_fixtures
    REQUIRE
      "FAIL .*canary_queries\\.sql:[0-9]+: result mismatch"
      "sha256: DuckDB [0-9a-f]+"
      "QUERIES: FAIL "
      ${_redacted_forbid}
    COMMAND $<TARGET_FILE:antb1-slt> queries ${_args} "${_queries}"
  )
  set_tests_properties(${_name} PROPERTIES ENVIRONMENT_MODIFICATION "GITHUB_ACTIONS=unset:")
  set(_name harness.diff.redact.list)
  antb1_slt_args(
    _args
    ${_name}
    --seed
    1
    --count
    12
    --redact
    --list
  )
  antb1_add_expect_test(
    ${_name}
    LABELS harness
    FIXTURES_REQUIRED antb1_fixtures
    EXIT_CODE 2
    REQUIRE "diff --list prints the generated SQL" ${_redacted_forbid}
    COMMAND $<TARGET_FILE:antb1-slt> diff ${_args}
  )
  set(_name harness.diff.redact_table)
  antb1_slt_args(
    _args
    ${_name}
    ${_redact_tables}
    --seed
    1
    --count
    12
    --mutate
    canary
  )
  antb1_add_expect_test(
    ${_name}
    LABELS harness
    FIXTURES_REQUIRED antb1_fixtures
    REQUIRE
      "FAIL diff case [0-9]+ \\(seed 1, supported features\\): result mismatch"
      "sha256: DuckDB [0-9a-f]+"
      "--show-values --only [0-9]+\n"
      "DIFF: FAIL "
    FORBID "${_canary_regex}" "[sS][eE][lL][eE][cC][tT]" "pixi run diff-random"
    COMMAND $<TARGET_FILE:antb1-slt> diff ${_args}
  )
  set(_name harness.diff.redact_table.list)
  antb1_slt_args(
    _args
    ${_name}
    ${_redact_tables}
    --seed
    1
    --count
    12
    --list
  )
  antb1_add_expect_test(
    ${_name}
    LABELS harness
    FIXTURES_REQUIRED antb1_fixtures
    EXIT_CODE 2
    REQUIRE "diff --list prints the generated SQL" ${_redacted_forbid}
    COMMAND $<TARGET_FILE:antb1-slt> diff ${_args}
  )
  set(_name harness.queries.redact_table)
  antb1_slt_args(_args ${_name} ${_redact_tables} --mutate canary)
  antb1_add_expect_test(
    ${_name}
    LABELS harness
    FIXTURES_REQUIRED antb1_fixtures
    REQUIRE
      "FAIL .*canary_queries\\.sql:[0-9]+: result mismatch"
      "sha256: DuckDB [0-9a-f]+"
      "QUERIES: FAIL "
      ${_redacted_forbid}
    COMMAND $<TARGET_FILE:antb1-slt> queries ${_args} "${_queries}"
  )
  # On a copy in the build tree: a regression must not rewrite a source file.
  set(_complete_file "${CMAKE_CURRENT_BINARY_DIR}/redact-table-complete.slt")
  configure_file(selftest/redact_canary.slt "${_complete_file}" COPYONLY)
  set(_name harness.complete.redact_table)
  antb1_slt_args(_args ${_name} ${_redact_tables})
  antb1_add_expect_test(
    ${_name}
    LABELS harness
    FIXTURES_REQUIRED antb1_fixtures
    EXIT_CODE 2
    REQUIRE "complete writes values into .slt files; it is refused for tables marked `redact`"
    COMMAND $<TARGET_FILE:antb1-slt> complete ${_args} "${_complete_file}"
  )
endif()

# The pending guard (tests/slt/README.md): slt.* and parallel.* skip a `pending <roadmap id>` record, which DuckDB
# runs as usual. harness.slt.pending runs the pending records of every registered file on antb1, and fails with
# "remove the guard (<id>)" when antb1 answers one with anything but Unsupported. Like slt-complete, it reads the
# registered files after the last antb1_add_slt_suite(), at the end of this file. Its self-tests make antb1 answer
# the pending records of selftest/pending.slt, or fail them with an execution error, and the check must fail.
get_property(_slt_files GLOBAL PROPERTY ANTB1_SLT_FILES)
antb1_slt_args(_args harness.slt.pending)
add_test(NAME harness.slt.pending COMMAND antb1-slt pending ${_args} ${_slt_files})
set_tests_properties(
  harness.slt.pending
  PROPERTIES LABELS harness FIXTURES_REQUIRED antb1_fixtures TIMEOUT 300
)
foreach(kind IN ITEMS succeed error)
  set(_name harness.slt.pending.mutate.${kind})
  antb1_slt_args(_args ${_name} --mutate ${kind})
  antb1_add_expect_test(
    ${_name}
    LABELS harness
    FIXTURES_REQUIRED antb1_fixtures
    REQUIRE
      "FAIL .*pending\\.slt:[0-9]+: query I nosort \\[antb1\\]: remove the guard \\(Z9\\): "
      "FAIL .*pending\\.slt:[0-9]+: statement error \\[antb1\\]: remove the guard \\(Z9\\): "
      "PENDING: FAIL files=1 with_pending=1 records=2 unsupported=0 failed=2 by id: Z9=2"
    COMMAND $<TARGET_FILE:antb1-slt> pending ${_args} "${CMAKE_CURRENT_SOURCE_DIR}/selftest/pending.slt"
  )
endforeach()

antb1_add_slt_complete_target()
