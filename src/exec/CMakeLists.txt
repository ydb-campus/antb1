antb1_add_module(
  exec
  SOURCES
    operator.cc
    memory_budget.cc
    row_mask.cc
    double_key.cc
    aggregate_state.cc
    table_scan.cc
    filter.cc
    decimal.cc
    variance.cc
    scan_filter.cc
    compute.cc
    parallel_compute.cc
    like.cc
    case_mapping.cc
    project.cc
    scalar_aggregate.cc
    aggregate_set.cc
    ordered_sum.cc
    part_operators.cc
    part_pruning.cc
    partition_lanes.cc
    work_splits.cc
    profile.cc
    profiled_operator.cc
    heavy_hitters.cc
    outer_groups.cc
    key_table.cc
    fixed_key_table.cc
    column_key_table.cc
    group_table.cc
    group_table_program.cc
    group_table_dispatch.cc
    grouped_aggregate_state.cc
    group_aggregate.cc
    window.cc
    window_prefix.cc
    grouping_sets_shape.cc
    grouping_sets.cc
    join_table.cc
    key_filter.cc
    materialized_table.cc
    shared_builds.cc
    deferred_dimension_join.cc
    limit.cc
    set_operation.cc
    union_distinct.cc
    union_all.cc
    gather.cc
    hash_join.cc
    sort.cc
    row_count.cc
    physical_planner.cc
  PUBLIC_DEPS common plan
  PUBLIC_LIBS Arrow::arrow_${ANTB1_ARROW_LINKAGE}
  PRIVATE_LIBS ArrowCompute::arrow_compute_${ANTB1_ARROW_LINKAGE}
)

if(ANTB1_BUILD_TESTS)
  antb1_add_module_tests(
    exec
    SOURCES
      tests/aggregate_state_test.cc
      tests/operators_test.cc
      tests/compute_test.cc
      tests/decimal_test.cc
      tests/branch_truth_test.cc
      tests/parallel_compute_test.cc
      tests/row_count_test.cc
      tests/physical_planner_test.cc
      tests/grouped_aggregate_test.cc
      tests/group_table_program_test.cc
      tests/window_test.cc
      tests/grouped_sum_alias_test.cc
      tests/grouping_sets_test.cc
      tests/sort_test.cc
      tests/like_test.cc
      tests/scan_filter_test.cc
      tests/aggregate_filter_test.cc
      tests/plan_report_test.cc
      tests/shared_builds_test.cc
      tests/parallel_test.cc
      tests/heavy_hitters_test.cc
      tests/join_table_test.cc
      tests/key_filter_test.cc
      tests/partition_lanes_test.cc
      tests/row_mask_test.cc
      tests/profile_test.cc
      tests/memory_test.cc
      tests/gather_test.cc
      tests/hash_join_test.cc
      tests/pool_vector_test.cc
      tests/key_table_test.cc
      tests/fixed_key_table_test.cc
      tests/set_operation_test.cc
      tests/union_all_test.cc
      tests/union_aggregate_test.cc
      tests/deferred_dimension_join_test.cc
      tests/deferred_dimension_guard_test.cc
    LIBS ArrowCompute::arrow_compute_${ANTB1_ARROW_LINKAGE}
  )
  # Replaces the global operator new and delete (an allocation-failure hook), so it is an executable of its own.
  # ThreadSanitizer's runtime defines them too: this one links without the sanitizer's C++ part, and the
  # sanitizer still sees every allocation, through malloc and free.
  antb1_add_gtest(
    antb1_exec_bad_alloc_tests
    LABEL unit
    PREFIX exec
    SOURCES tests/bad_alloc_test.cc
    LIBS antb1::exec ArrowCompute::arrow_compute_${ANTB1_ARROW_LINKAGE}
  )
  if("thread" IN_LIST ANTB1_SANITIZE)
    target_link_options(antb1_exec_bad_alloc_tests PRIVATE -fno-sanitize-link-c++-runtime)
  endif()
endif()
