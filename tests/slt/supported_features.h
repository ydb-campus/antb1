#pragma once

#include <bitset>
#include <cstddef>
#include <cstdint>
#include <initializer_list>
#include <string>
#include <string_view>

// The SQL feature vocabulary of the test harness, and THE declaration of what antb1 answers today.
//
// kSupportedFeatures is the single source of truth for
//   - `antb1-slt diff` (random differential test vs DuckDB, runner/difftest.h): most queries are
//     generated from the supported features only; the rest sample the full target grammar
//     (docs/sql-subset.md) to count antb1 Unsupported answers. An Unsupported answer to a query
//     that uses only supported features is a failure;
//   - tests/metamorphic: a relation whose features are all supported must hold; any other relation
//     is pending and must still get at least one Unsupported answer.
//
// A slice PR that implements a feature adds it to kSupportedFeatures in the same PR. New grammar
// gets a new Feature (above the out-of-scope marker), a name in FeatureName() and generator support
// in runner/query_gen.cc, or, while a later PR teaches the generator, a place in
// kGeneratorPending.

namespace antb1::slt {

enum class Feature : std::uint8_t {
  // SELECT list
  kCountStar,         // COUNT(*)
  kCountColumn,       // COUNT(col)
  kSum,               // SUM(numeric col)
  kAvg,               // AVG(numeric col)
  kMin,               // MIN(col)
  kMax,               // MAX(col)
  kCountDistinct,     // COUNT(DISTINCT col)
  kVariance,          // STDDEV_SAMP, STDDEV, STDDEV_POP, VAR_SAMP, VARIANCE or VAR_POP(numeric col)
  kSelectDistinct,    // SELECT DISTINCT
  kRollup,            // GROUP BY ROLLUP (...) (ADR 0038)
  kCube,              // GROUP BY CUBE (...)
  kGroupingSets,      // GROUP BY GROUPING SETS (...), a composite (a, b) or the empty set ()
  kGroupingFunction,  // GROUPING(...) and GROUPING_ID(...)
  kColumns,           // plain column references (a projection)
  kStar,              // SELECT *
  kMultipleItems,     // more than one select item
  kAlias,             // <item> [AS] alias
  kConstant,          // a literal select item (an integer, a string or a DATE)
  kArithmetic,        // + - * / // % and unary - of a column and a constant
  kStringFunctions,   // strlen(varchar) and regexp_replace(varchar, 'pattern', 'replacement')
  kSubstring,         // substring(varchar, start[, length]), in the comma and standard spellings
  kCase,              // CASE WHEN <condition> THEN .. [ELSE ..] END
  kBooleanExpressions,  // OR, NOT and parenthesized AND in conditions (WHERE, an inner ON, HAVING,
                        // CASE WHEN)
  kTimestamps,          // toDateTime(integer), EXTRACT(field FROM ..) and date_trunc('unit', ..)
  // Column types a query reads (select list, WHERE or an inner ON); SELECT * reads every column
  kIntegerColumns,  // SMALLINT, INTEGER, BIGINT, USMALLINT
  kDoubleColumns,   // DOUBLE
  kVarcharColumns,  // VARCHAR (Parquet BYTE_ARRAY, with or without UTF8)
  kDateColumns,     // DATE (EventDate with the clickbench option)
  kDecimalColumns,  // DECIMAL(p,s), p <= 38: literals, keys, MIN, MAX, COUNT, SUM, AVG, + - * / //
                    // % by integer and decimal literals, comparisons with other numbers
  // FROM
  kTableName,      // a registered table
  kTablePath,      // '<file or glob>'
  kCommaJoin,      // FROM a, b and FROM a CROSS JOIN b (connected by equalities in WHERE or an ON)
  kJoinOn,         // FROM a [INNER] JOIN b ON ...
  kLeftJoin,       // FROM a LEFT [OUTER] JOIN b ON ...
  kFullJoin,       // FROM a FULL [OUTER] JOIN b ON ...
  kCrossJoin,      // FROM a, b with no join key between them: a nested loop (ADR 0040)
  kTableAlias,     // FROM t [AS] a
  kQualifiedName,  // t.x
  // WHERE
  kWhere,            // WHERE column <op> literal (=, <>, !=, <, <=, >, >=); also in an inner ON
  kWhereAnd,         // several comparisons joined by AND
  kLike,             // VARCHAR column [NOT] LIKE 'pattern' in WHERE or an inner ON
  kIn,               // column [NOT] IN (literal or constant integer expression, ...) in WHERE or ON
  kBetween,          // column [NOT] BETWEEN literal AND literal in WHERE or an inner ON
  kCompareColumns,   // column <op> column in WHERE or an inner ON (a DECIMAL against numbers)
  kLiteralFirst,     // literal <op> column
  kIntegerLiteral,   // 42
  kDecimalLiteral,   // 4.25
  kNegativeLiteral,  // -42, -4.25
  kStringLiteral,    // 'text' (also a date as 'YYYY-MM-DD' compared with a DATE column)
  kDateLiteral,      // DATE 'YYYY-MM-DD'
  kCastDate,  // CAST('YYYY-MM-DD' AS DATE) and 'YYYY-MM-DD'::DATE, wherever DATE 'YYYY-MM-DD' is
  // LIMIT
  kLimit,     // LIMIT n
  kGroupBy,   // GROUP BY on plain columns
  kPosition,  // GROUP BY or ORDER BY a position in the select list
  // ORDER BY
  kOrderBy,     // ORDER BY columns, aliases or aggregates, [ASC | DESC]
  kNullsOrder,  // NULLS FIRST / NULLS LAST
  kOffset,      // OFFSET m (with or without LIMIT)
  // HAVING
  kHaving,  // HAVING aggregate/key <op> literal [AND ...] (comparisons, LIKE, IN)
  // Lexical variants
  kKeywordCase,       // keywords in lower or mixed case
  kIdentifierCase,    // table and column names in another case than declared
  kQuotedIdentifier,  // "quoted" table and column names
  kLayout,            // newlines, tabs, -- and /* */ comments between tokens
  kSemicolon,         // a trailing ';'
  // Nested queries (ADR 0022: roadmap PR T2 generates them, J4 declares them supported)
  kDerivedTable,     // FROM (SELECT ...) [AS] s [(x, ...)]
  kCommonTableExpr,  // WITH c [(x, ...)] AS (SELECT ...) SELECT ...
  // Uncorrelated subqueries, only as a top-level conjunct of WHERE, HAVING or an inner ON (ADR
  // 0022's J5). The parser rejects both until roadmap PR S4b, so T2b generates them and J5
  // declares them.
  kInSubquery,      // column [NOT] IN (SELECT ...), and NOT (column IN (SELECT ...))
  kScalarSubquery,  // column <op> (SELECT <aggregate> ...), in either order
  // Correlated subqueries, only as a top-level conjunct of WHERE, correlated through one equality
  // between an inner and an outer column (ADR 0023). T3 generates them and U2 and U3 declare them,
  // one each: the two PRs run side by side, so neither may declare the other's shape. Until then a
  // generated one is answered by DuckDB and refused by antb1 with exit code 4, which the diff test
  // counts as unsupported rather than failing (difftest.cc) exactly because they are declared here
  // and absent from kSupportedFeatures.
  kCorrelatedExists,     // [NOT] EXISTS (SELECT * FROM inner WHERE inner.k = outer.k [AND ...])
  kCorrelatedAggregate,  // <lit> <op> (SELECT <aggregate> FROM inner WHERE inner.k = outer.k)
  // A compound (ADR 0036): blocks joined by UNION ALL, as a derived table's or a CTE's query; X2
  // parses and generates it, and X3 answers and declares it.
  kUnionAll,  // (SELECT ... UNION ALL SELECT ...) as a nested query
  // A compound's branch in parentheses (ADR 0039's X4a): a block, or a run of UNION ALL blocks.
  kSetOpParentheses,  // (SELECT ... UNION ALL (SELECT ...))
  // UNION [DISTINCT] among a compound's operators (ADR 0039's X4b), its copies then reading rows of
  // their own through a condition; every compound also records kUnionAll.
  kUnion,  // (SELECT ... WHERE c < 3 UNION SELECT ... WHERE c >= 5)
  // INTERSECT [DISTINCT] among a compound's operators (ADR 0039's X4c); the copies read rows of
  // their
  // own as for kUnion.
  kIntersect,  // (SELECT ... WHERE c < 3 INTERSECT SELECT ... WHERE c >= 1)
  // EXCEPT [DISTINCT] among a compound's operators (ADR 0039's X4d); the copies read rows of their
  // own as for kUnion.
  kExcept,  // (SELECT ... WHERE c < 3 EXCEPT SELECT ... WHERE c >= 1)
  // The ALL form of INTERSECT (X4c) and EXCEPT (X4d); recorded with the operator's feature.
  kSetOpAll,  // (SELECT ... INTERSECT ALL SELECT ...)
  // Stars among the select items (ADR 0022 rule 5); a star item also records kStar and
  // kMultipleItems, a qualified star kStar.
  kStarItems,      // a star next to another select item, or a second star: SELECT a, *
  kQualifiedStar,  // SELECT t.*
  // IS NOT DISTINCT FROM as a join's keys, or as a correlated subquery's key (ADR 0037's OJ5b): a
  // NULL-equal key, on which a NULL matches a NULL.
  kNullEqualKeys,  // FROM a JOIN b ON a.k IS NOT DISTINCT FROM b.k
  // An uncorrelated subquery of any shape as a top-level conjunct of WHERE (ADR 0041's SQ4a): a
  // scalar subquery of at most one row as a comparison's operand or as both bounds of a BETWEEN,
  // and [NOT] EXISTS over a block of any shape. The block's ORDER BY, LIMIT, OFFSET, GROUP BY and
  // HAVING belong to this feature and record none of their own; its aggregates, its inner table and
  // its set operators record theirs, as in the outer grammar (every compound kUnionAll).
  kUncorrelatedValue,  // x < (SELECT c FROM t ORDER BY c LIMIT 1), EXISTS (SELECT * FROM t)
  // An uncorrelated value inside a condition of WHERE (ADR 0041's SQ1): a value block of
  // kUncorrelatedValue's shapes under OR or NOT, in a CASE, in arithmetic, as both values of an IN
  // list or of a BETWEEN, or compared with another; and [NOT] EXISTS under OR or in a CASE. Its
  // blocks record their features as kUncorrelatedValue's do.
  kConditionValue,  // x = 1 OR x > (SELECT ...), x IN ((SELECT ...), (SELECT ...))
  // The same forms in HAVING (ADR 0041's SQ1b), over a GROUP BY key, as one more AND conjunct.
  kHavingValue,  // HAVING k = 1 OR k > (SELECT ...)
  // A value as one more select item of a projection (ADR 0041's SQ2a): a value block alone, or a
  // CASE WHEN over kConditionValue's conditions.
  kItemValue,  // SELECT x, (SELECT ...), CASE WHEN x > (SELECT ...) THEN 1 ELSE 0 END
  // One more select item of a block that aggregates (ADR 0041's SQ2b): a value block alone, or a
  // COUNT of a CASE WHEN over kConditionValue's conditions.
  kGroupValue,  // SELECT k, (SELECT ...), COUNT(CASE WHEN x > (SELECT ...) THEN x END)
  // An uncorrelated IN or NOT IN inside a condition (ADR 0041's SQ7a), a null-aware mark: under OR,
  // NOT or CASE WHEN in WHERE or HAVING (the probe a GROUP BY key or MIN or MAX of a column), or in
  // the CASE WHEN of a select item, of an aggregate's argument or of an ORDER BY item. Its set
  // block
  // reads one column of one table, of the probe's type family; its WHERE, IS [NOT] NULL, ORDER BY,
  // NULLS FIRST or LAST, LIMIT, OFFSET, DISTINCT and GROUP BY record no feature of their own.
  kInMark,  // x = 1 OR x IN (SELECT ...), CASE WHEN x NOT IN (SELECT ...) THEN 1 ELSE 0 END
  // SQ7b's IN forms (ADR 0041), as a top-level conjunct of WHERE or HAVING or in kInMark's places:
  // = ANY, = SOME, <> ALL and != ALL over a set; NOT NOT (x IN (...)) and NOT (x NOT IN (...)) as
  // a conjunct; a literal probe of the set's type family; a set that is a set operation of two or
  // three uncorrelated one-column arms of the set column's type. The set's own clauses record no
  // feature of their own, as kInMark's; its set operators and literals record theirs.
  kInForm,  // x = ANY (SELECT ...), 2 IN (SELECT a FROM t UNION SELECT b FROM u)
  // SQ6's empty values (ADR 0041): a correlated scalar subquery whose block aggregates over every
  // row, a direct operand of a comparison in a top-level WHERE conjunct, compared with a literal or
  // an outer column; the block holds any aggregate call (the variance family compared with 0
  // only), a call, COALESCE or a CASE over one, COUNT plus a constant, or a constant over ORDER BY
  // COUNT(*), and an optional HAVING over a COUNT. An outer row without a match reads the block's
  // value over no rows. Its ORDER BY, HAVING, COALESCE and constant record no feature of their own;
  // its calls, CASE, arithmetic, literals and IS NOT DISTINCT FROM record theirs.
  kCorrelatedEmptyValue,  // (SELECT COUNT(*) FROM i WHERE i.k = o.k) = 0
  // SQ5a's correlated values in conditions (ADR 0041): kCorrelatedEmptyValue's block as a value
  // inside one top-level WHERE conjunct: under OR or NOT, in a CASE WHEN, times 2 or 3 or plus an
  // outer column (integers whose type holds the result), in COALESCE (a call NULL over no rows),
  // IS [NOT] NULL, [NOT] BETWEEN two literals, an element of an outer column's [NOT] IN list, two
  // such blocks of one type compared, or one block twice, `(q) > k AND (q) < k`. A DOUBLE value is
  // compared with 0 alone. Its IS [NOT] NULL and COALESCE record no feature of their own; its OR,
  // NOT, CASE, arithmetic, BETWEEN, IN, AND and literals record theirs, its blocks as
  // kCorrelatedEmptyValue's do.
  kCorrelatedConditionValue,  // (SELECT COUNT(*) FROM i WHERE i.k = o.k) = 0 OR o.x > 2
  // SQ5b's correlated values outside conditions (ADR 0041): kCorrelatedEmptyValue's block as a
  // value in one more select item of a block that does not aggregate (alone, plus an outer
  // integer column whose type holds the sum, in a CASE WHEN, or in COALESCE over a call NULL over
  // no rows), in its ORDER BY (written there, or such an item ordered by its alias or position),
  // as a GROUP BY key (such an item grouped by its alias or position), or inside an aggregate's
  // argument beside an outer integer column, SUM(o.x * (q)), in the select list, HAVING or ORDER
  // BY. Its COALESCE, ASC, DESC and the outer columns that break an ORDER BY's ties record no
  // feature of their own; its CASE, arithmetic, alias, position, ORDER BY, NULLS order, GROUP BY,
  // HAVING, aggregates and literals record theirs, its block as kCorrelatedEmptyValue's does.
  kCorrelatedItemValue,  // SELECT o.x, (SELECT COUNT(*) FROM i WHERE i.k = o.k) FROM o
  // SQ8a's correlated EXISTS marks (ADR 0041): [NOT] EXISTS over a plain block (one named table, an
  // equality key of one type, `=` or IS NOT DISTINCT FROM, an optional comparison of an inner
  // column with a literal and an optional residual over an inner and an outer column of one type)
  // under OR, NOT or a CASE WHEN: in one more conjunct of WHERE or of an inner JOIN's ON, in a
  // select item or ORDER BY item of a block that does not aggregate, as a CASE that is a GROUP BY
  // key, or in an aggregate's argument beside an outer column; now and then next to a top-level
  // [NOT] EXISTS conjunct over such a block, which records no kCorrelatedExists. Its blocks' WHERE
  // and `*` record no feature of their own; its OR, NOT, CASE, literals, qualified columns, IS NOT
  // DISTINCT FROM, residual (kCompareColumns), alias, positions, ORDER BY, GROUP BY, HAVING and
  // aggregates record theirs.
  kCorrelatedExistsMark,  // WHERE o.x > 5 OR EXISTS (SELECT * FROM i WHERE i.k = o.k)
  // SQ8b: correlated EXISTS with grouping, DISTINCT, HAVING, static aggregates or limits.
  kCorrelatedExistsBlock,
  // SQ8c: keyed correlated IN and NOT IN conjuncts over a plain set.
  kCorrelatedIn,
  // SQ8c: a keyed nested EXISTS inside a conjunct that also reads the enclosing block.
  kNestedCorrelation,
  kMiddleEqualityExists,  // SQ10: nested EXISTS reads a key equated by an EXISTS or IN block
  kWindowWholePartition,  // W2: whole-partition aggregates over raw rows or grouped output
  kWindowRank,            // W3: RANK over raw rows or grouped output
  kWindowRowNumber,       // W5: ROW_NUMBER over a whole or partitioned input
  kWindowRowsPrefix,      // W4: running ROWS aggregates over raw rows or grouped output
  kWindowRanking,         // W5: parsed, execution and independent generator pending
  kWindowRangePrefix,     // W6: parsed, execution and independent generator pending
  kWindowNamed,           // W7: parsed, execution and independent generator pending
  kWindowRows,            // W8a: parsed, execution and independent generator pending
  kWindowRange,           // W8b: parsed, execution and independent generator pending
  kWindowGroups,          // W8c: parsed, execution and independent generator pending
  kWindowExclusion,       // W8d: parsed, execution and independent generator pending
  kWindowNavigation,      // W9a: parsed, execution and independent generator pending
  kWindowValue,           // W9b: parsed, execution and independent generator pending
  kWindowNullTreatment,   // W9c: parsed, execution and independent generator pending
  kWindowDirection,       // W9d: parsed, execution and independent generator pending
  kWindowQuantifier,      // W10a: parsed, execution and independent generator pending
  kWindowFilter,          // W10b: aggregate FILTER and supported window frames
  kWindowSubqueries,      // W11f: uncorrelated subqueries in window inputs
  kKeyedDomainAggregate,  // SQ9: a second outer column in a correlated aggregate inequality
  // SQ9: a scalar aggregate whose correlation has no equality key.
  kKeylessDomainAggregate,
  kCorrelatedSingle,       // SQ4b: zero or one row per binding, checked at probe time
  kWidenedScalarKey,       // SQ10: an aggregate correlation over two exact numeric types
  kComputedScalarKey,      // SQ10: side-local expressions in a scalar aggregate equality
  kScalarOuterCondition,   // SQ10: a keyed scalar aggregate with an enclosing-row WHERE conjunct
  kMixedMembershipItem,    // SQ10: a plain correlated IN/NOT IN item reads both rows
  kGroupedMembershipItem,  // SQ10: a correlated IN/NOT IN item reads an enclosing key after
                           // grouping
  kDerivedCorrelation,     // SQ10: an equality inside a sole derived-table or CTE input
  kJoinedCorrelation,      // SQ10: both projected inputs carry the same correlation bindings
  kKeylessExists,          // SQ11: existence correlated by a residual alone
  kKeylessMembership,      // SQ11: membership without an equality correlation
  kKeyedMembershipMark,    // SQ12: a three-valued membership mark over a plain keyed set
  // SQ12: a three-valued membership mark with a safe residual.
  kResidualMembershipMark,
  kGroupedMembershipMark,     // SQ12: a three-valued membership mark over a grouped set
  kDeferredMembershipMark,    // SQ12: a three-valued mark whose item may supply all correlation
  kEnclosingMembershipProbe,  // SQ12: a membership mark whose probe reads an enclosing block
  kComputedMembershipMark,    // SQ12: a computed equality key, optionally with a checked item
  kGroupedScalarValue,        // SQ13: a scalar subquery reads the enclosing grouping output
  kGroupedExistsMark,         // SQ13: an EXISTS condition reads the enclosing grouping output
  kGroupedMembership,         // SQ13: grouping output bindings and bounded HAVING probes
  kEnclosingAggregate,        // SQ13: enclosing aggregates and local aggregates of binding keys
  kEnclosingGroupedAlias,     // SQ13: a subquery reads a grouping alias, including after an ordinal
  kNestedGroupedScalar,       // SQ13: a scalar reads another grouped scalar stage
  kMixedWidthScalarDomain,    // SQ13: integer residuals keep each side's type in a keyless domain
  kComputedScalarDomain,    // SQ13: safe numeric operands on either side of a keyless scalar domain
  kNestedGroupedCondition,  // SQ13: correlated EXISTS or membership in a correlated scalar's HAVING
  kEnclosingAverageThreshold,  // SQ13: an enclosing integer AVG as a scalar correlation threshold
  kCorrelatedUnion,  // SQ15: covered by setops/correlated_union.slt; generator support is pending
  kCorrelatedSetOperations,    // SQ15: correlated EXCEPT, INTERSECT, and mixed set operations
  kExtendedBindingDomain,      // SQ9: arguments, distant bindings, and padded joins
  kMixedGroupingExists,        // SQ16: existence over grouping sets that include ()
  kMixedGroupingValues,        // SQ16: scalar and membership over grouping sets that include ()
  kOrderedScalarSlice,         // SQ14: ordered LIMIT or OFFSET in a correlated scalar projection
  kPerBindingSlice,            // SQ14: unordered, aggregate or membership per-binding slice
  kCorrelatedAggregateFilter,  // SQ17: correlated ordinary aggregate FILTER inputs
  kCorrelatedWindowInputs,     // SQ17/W11g: correlated subqueries consumed before a window
  kCorrelatedWindowConsumers,  // SQ17/W11g: correlated subqueries consumed after a window
  kEnclosingWindowFilter,      // SQ17/W11g: enclosing bindings in whole-partition window COUNT
  kCorrelatedScalarWindows,  // SQ17/W11g: scalar binding domains for ranking and window aggregates
  kCorrelatedWindowMembership,  // SQ17/W11g: existence and membership over window results
  // Out-of-scope marker, the last Feature (new ones go above it): never in kSupportedFeatures and
  // never generated. The harness self-tests tag their "pending" canary query with it, so that path
  // stays tested.
  kRecursiveCte,  // WITH RECURSIVE: permanently unsupported canary
};

// The number of features: the marker is the last one (checked below FeatureName()).
inline constexpr std::size_t kFeatureCount = static_cast<std::size_t>(Feature::kRecursiveCte) + 1;

constexpr std::string_view FeatureName(Feature feature) {
  switch (feature) {
    case Feature::kCountStar:
      return "count_star";
    case Feature::kCountColumn:
      return "count_column";
    case Feature::kSum:
      return "sum";
    case Feature::kAvg:
      return "avg";
    case Feature::kMin:
      return "min";
    case Feature::kMax:
      return "max";
    case Feature::kCountDistinct:
      return "count_distinct";
    case Feature::kVariance:
      return "variance";
    case Feature::kSelectDistinct:
      return "distinct";
    case Feature::kRollup:
      return "rollup";
    case Feature::kCube:
      return "cube";
    case Feature::kGroupingSets:
      return "grouping_sets";
    case Feature::kGroupingFunction:
      return "grouping_function";
    case Feature::kColumns:
      return "columns";
    case Feature::kStar:
      return "star";
    case Feature::kMultipleItems:
      return "multiple_items";
    case Feature::kAlias:
      return "alias";
    case Feature::kConstant:
      return "constant";
    case Feature::kArithmetic:
      return "arithmetic";
    case Feature::kSubstring:
      return "substring";
    case Feature::kStringFunctions:
      return "string_functions";
    case Feature::kCase:
      return "case";
    case Feature::kBooleanExpressions:
      return "boolean_expressions";
    case Feature::kTimestamps:
      return "timestamps";
    case Feature::kIntegerColumns:
      return "integer_columns";
    case Feature::kDoubleColumns:
      return "double_columns";
    case Feature::kVarcharColumns:
      return "varchar_columns";
    case Feature::kDateColumns:
      return "date_columns";
    case Feature::kDecimalColumns:
      return "decimal_columns";
    case Feature::kTableName:
      return "table_name";
    case Feature::kTablePath:
      return "table_path";
    case Feature::kCommaJoin:
      return "comma_join";
    case Feature::kJoinOn:
      return "join_on";
    case Feature::kLeftJoin:
      return "left_join";
    case Feature::kFullJoin:
      return "full_join";
    case Feature::kCrossJoin:
      return "cross_join";
    case Feature::kTableAlias:
      return "table_alias";
    case Feature::kQualifiedName:
      return "qualified_name";
    case Feature::kWhere:
      return "where";
    case Feature::kWhereAnd:
      return "where_and";
    case Feature::kLike:
      return "like";
    case Feature::kIn:
      return "in";
    case Feature::kLiteralFirst:
      return "literal_first";
    case Feature::kIntegerLiteral:
      return "integer_literal";
    case Feature::kBetween:
      return "between";
    case Feature::kCompareColumns:
      return "compare_columns";
    case Feature::kDecimalLiteral:
      return "decimal_literal";
    case Feature::kNegativeLiteral:
      return "negative_literal";
    case Feature::kStringLiteral:
      return "string_literal";
    case Feature::kDateLiteral:
      return "date_literal";
    case Feature::kCastDate:
      return "cast_date";
    case Feature::kLimit:
      return "limit";
    case Feature::kKeywordCase:
      return "keyword_case";
    case Feature::kIdentifierCase:
      return "identifier_case";
    case Feature::kQuotedIdentifier:
      return "quoted_identifier";
    case Feature::kLayout:
      return "layout";
    case Feature::kSemicolon:
      return "semicolon";
    case Feature::kGroupBy:
      return "group_by";
    case Feature::kPosition:
      return "position";
    case Feature::kOrderBy:
      return "order_by";
    case Feature::kNullsOrder:
      return "nulls_order";
    case Feature::kOffset:
      return "offset";
    case Feature::kHaving:
      return "having";
    case Feature::kDerivedTable:
      return "derived_table";
    case Feature::kCommonTableExpr:
      return "cte";
    case Feature::kInSubquery:
      return "in_subquery";
    case Feature::kScalarSubquery:
      return "scalar_subquery";
    case Feature::kCorrelatedExists:
      return "correlated_exists";
    case Feature::kCorrelatedAggregate:
      return "correlated_aggregate";
    case Feature::kUnionAll:
      return "union_all";
    case Feature::kSetOpParentheses:
      return "setop_parentheses";
    case Feature::kUnion:
      return "union";
    case Feature::kIntersect:
      return "intersect";
    case Feature::kExcept:
      return "except";
    case Feature::kSetOpAll:
      return "setop_all";
    case Feature::kStarItems:
      return "star_items";
    case Feature::kQualifiedStar:
      return "qualified_star";
    case Feature::kNullEqualKeys:
      return "null_equal_keys";
    case Feature::kUncorrelatedValue:
      return "uncorrelated_value";
    case Feature::kConditionValue:
      return "condition_value";
    case Feature::kHavingValue:
      return "having_value";
    case Feature::kItemValue:
      return "item_value";
    case Feature::kGroupValue:
      return "group_value";
    case Feature::kInMark:
      return "in_mark";
    case Feature::kInForm:
      return "in_form";
    case Feature::kCorrelatedEmptyValue:
      return "correlated_empty_value";
    case Feature::kCorrelatedConditionValue:
      return "correlated_condition_value";
    case Feature::kCorrelatedItemValue:
      return "correlated_item_value";
    case Feature::kCorrelatedExistsMark:
      return "correlated_exists_mark";
    case Feature::kCorrelatedExistsBlock:
      return "correlated_exists_block";
    case Feature::kCorrelatedIn:
      return "correlated_in";
    case Feature::kJoinedCorrelation:
      return "joined_correlation";
    case Feature::kKeylessExists:
      return "keyless_exists";
    case Feature::kKeylessMembership:
      return "keyless_membership";
    case Feature::kKeyedMembershipMark:
      return "keyed_membership_mark";
    case Feature::kResidualMembershipMark:
      return "residual_membership_mark";
    case Feature::kGroupedMembershipMark:
      return "grouped_membership_mark";
    case Feature::kDeferredMembershipMark:
      return "deferred_membership_mark";
    case Feature::kEnclosingMembershipProbe:
      return "enclosing_membership_probe";
    case Feature::kComputedMembershipMark:
      return "computed_membership_mark";
    case Feature::kGroupedScalarValue:
      return "grouped_scalar_value";
    case Feature::kGroupedExistsMark:
      return "grouped_exists_mark";
    case Feature::kGroupedMembership:
      return "grouped_membership";
    case Feature::kEnclosingAggregate:
      return "enclosing_aggregate";
    case Feature::kEnclosingGroupedAlias:
      return "enclosing_grouped_alias";
    case Feature::kNestedGroupedScalar:
      return "nested_grouped_scalar";
    case Feature::kMixedWidthScalarDomain:
      return "mixed_width_scalar_domain";
    case Feature::kComputedScalarDomain:
      return "computed_scalar_domain";
    case Feature::kNestedGroupedCondition:
      return "nested_grouped_condition";
    case Feature::kEnclosingAverageThreshold:
      return "enclosing_average_threshold";
    case Feature::kCorrelatedUnion:
      return "correlated_union";
    case Feature::kCorrelatedSetOperations:
      return "correlated_set_operations";
    case Feature::kExtendedBindingDomain:
      return "extended_binding_domain";
    case Feature::kMixedGroupingExists:
      return "mixed_grouping_exists";
    case Feature::kMixedGroupingValues:
      return "mixed_grouping_values";
    case Feature::kOrderedScalarSlice:
      return "ordered_scalar_slice";
    case Feature::kPerBindingSlice:
      return "per_binding_slice";
    case Feature::kCorrelatedAggregateFilter:
      return "correlated_aggregate_filter";
    case Feature::kCorrelatedWindowInputs:
      return "correlated_window_inputs";
    case Feature::kCorrelatedWindowConsumers:
      return "correlated_window_consumers";
    case Feature::kEnclosingWindowFilter:
      return "enclosing_window_filter";
    case Feature::kCorrelatedScalarWindows:
      return "correlated_scalar_windows";
    case Feature::kCorrelatedWindowMembership:
      return "correlated_window_membership";
    case Feature::kDerivedCorrelation:
      return "derived_correlation";
    case Feature::kMixedMembershipItem:
      return "mixed_membership_item";
    case Feature::kGroupedMembershipItem:
      return "grouped_membership_item";
    case Feature::kKeyedDomainAggregate:
      return "keyed_domain_aggregate";
    case Feature::kCorrelatedSingle:
      return "correlated_single";
    case Feature::kKeylessDomainAggregate:
      return "keyless_domain_aggregate";
    case Feature::kComputedScalarKey:
      return "computed_scalar_key";
    case Feature::kScalarOuterCondition:
      return "scalar_outer_condition";
    case Feature::kWidenedScalarKey:
      return "widened_scalar_key";
    case Feature::kNestedCorrelation:
      return "nested_correlation";
    case Feature::kMiddleEqualityExists:
      return "middle_equality_exists";
    case Feature::kWindowWholePartition:
      return "window_whole_partition";
    case Feature::kWindowRank:
      return "window_rank";
    case Feature::kWindowRowNumber:
      return "window_row_number";
    case Feature::kWindowRowsPrefix:
      return "window_rows_prefix";
    case Feature::kWindowRanking:
      return "window_ranking";
    case Feature::kWindowRangePrefix:
      return "window_range_prefix";
    case Feature::kWindowNamed:
      return "window_named";
    case Feature::kWindowRows:
      return "window_rows";
    case Feature::kWindowRange:
      return "window_range";
    case Feature::kWindowGroups:
      return "window_groups";
    case Feature::kWindowExclusion:
      return "window_exclusion";
    case Feature::kWindowNavigation:
      return "window_navigation";
    case Feature::kWindowValue:
      return "window_value";
    case Feature::kWindowNullTreatment:
      return "window_null_treatment";
    case Feature::kWindowDirection:
      return "window_direction";
    case Feature::kWindowQuantifier:
      return "window_quantifier";
    case Feature::kWindowFilter:
      return "window_filter";
    case Feature::kWindowSubqueries:
      return "window_subqueries";
    case Feature::kRecursiveCte:
      return "recursive_cte";
  }
  return "?";
}

// kFeatureCount counts every Feature: no enumerator follows the marker (the switch above names
// every enumerator, -Wswitch).
static_assert(FeatureName(static_cast<Feature>(kFeatureCount)) == "?",
              "a Feature follows kRecursiveCte: declare new features above the marker");

// A set of the values 0 .. N - 1 of the feature enum F, one bit each, for any N: FeatureSet below,
// and a wider enum in tests/supported_features_test.cc. Names() spells a member with
// FeatureName(F), found by argument-dependent lookup.
template <typename F, std::size_t N>
class BasicFeatureSet {
 public:
  constexpr BasicFeatureSet() = default;
  constexpr BasicFeatureSet(std::initializer_list<F> features) {
    for (const F f : features) {
      Add(f);
    }
  }

  static constexpr BasicFeatureSet All() {
    BasicFeatureSet all;
    all.bits_.set();
    return all;
  }

  constexpr void Add(F f) { bits_.set(Index(f)); }
  constexpr void Add(BasicFeatureSet other) { bits_ |= other.bits_; }
  [[nodiscard]] constexpr bool Has(F f) const { return bits_.test(Index(f)); }
  // Whether every feature of `other` is in this set.
  [[nodiscard]] constexpr bool Contains(BasicFeatureSet other) const {
    return (other.bits_ & ~bits_).none();
  }
  [[nodiscard]] constexpr BasicFeatureSet Minus(BasicFeatureSet other) const {
    BasicFeatureSet out;
    out.bits_ = bits_ & ~other.bits_;
    return out;
  }
  [[nodiscard]] constexpr bool empty() const { return bits_.none(); }
  [[nodiscard]] constexpr std::size_t size() const { return bits_.count(); }
  friend constexpr bool operator==(BasicFeatureSet, BasicFeatureSet) = default;

  // "count_star, table_name" (declaration order); "none" for the empty set.
  [[nodiscard]] std::string Names() const {
    std::string out;
    for (std::size_t i = 0; i < N; ++i) {
      if (bits_.test(i)) {
        out += out.empty() ? "" : ", ";
        out += FeatureName(static_cast<F>(i));
      }
    }
    return out.empty() ? "none" : out;
  }

 private:
  // std::bitset::set and test throw std::out_of_range for a value of N or more.
  static constexpr std::size_t Index(F f) { return static_cast<std::size_t>(f); }

  std::bitset<N> bits_;
};

using FeatureSet = BasicFeatureSet<Feature, kFeatureCount>;

// Out-of-scope markers, valid in `-- features:` tags and never generated (see the Feature enum).
inline constexpr FeatureSet kNeverGenerated = {Feature::kRecursiveCte};

// Grammar the random generator (runner/query_gen.cc) cannot write yet, which a later PR teaches it
// and then removes from this set. Valid in `-- features:` tags, and never in kSupportedFeatures
// while pending (checked below), so that no feature is declared supported before it is generated.
// ADR 0022's T2 took derived tables and WITH lists out of it, T2c LEFT JOIN and T2b the two
// uncorrelated subquery forms, and ADR 0023's S5 substring. A Feature added for grammar the
// generator cannot write yet goes in, and the PR that teaches it takes it out again -- in the same
// commit, since TargetSamplesCoverTheWholeGrammar asserts the generated set exactly. Stars among
// the select items and qualified stars waited here from the PR that answered them to the one that
// taught the generator (its ninth stream).
// ADR 0038's grammar (ADR 0037's RU1) waited here for the PRs that answered it, each teaching the
// generator its form: ROLLUP in RU3, GROUPING() in RU4, GROUPING SETS in RU5 and CUBE in RU6.
inline constexpr FeatureSet kGeneratorPending = {
    Feature::kWindowRanking,        // W5 supplies the independent random stream
    Feature::kWindowRangePrefix,    // W6 supplies the independent random stream
    Feature::kWindowNamed,          // W7 supplies the independent random stream
    Feature::kWindowRows,           // W8a supplies the independent random stream
    Feature::kWindowRange,          // W8b supplies the independent random stream
    Feature::kWindowGroups,         // W8c supplies the independent random stream
    Feature::kWindowExclusion,      // W8d supplies the independent random stream
    Feature::kWindowNavigation,     // W9a supplies the independent random stream
    Feature::kWindowValue,          // W9b supplies the independent random stream
    Feature::kWindowNullTreatment,  // W9c supplies the independent random stream
    Feature::kWindowDirection,      // W9d supplies the independent random stream
    Feature::kWindowQuantifier,     // W10a supplies the independent random stream
    Feature::kEnclosingAggregate,   // SQ13: covered by having_conditions.slt
    Feature::kGroupedExistsMark,    // SQ13: covered by exists_marks.slt
    Feature::kGroupedMembership,    // SQ13: covered by in_marks.slt and having_conditions.slt
    Feature::kGroupedScalarValue,   // SQ13: covered by grouped_correlation.slt

    Feature::kEnclosingGroupedAlias,
    Feature::kNestedGroupedScalar,
    Feature::kMixedWidthScalarDomain,
    Feature::kComputedScalarDomain,
    Feature::kNestedGroupedCondition,
    Feature::kEnclosingAverageThreshold,
    Feature::kCorrelatedUnion,
    Feature::kCorrelatedSetOperations,  // Covered by setops/correlated_set_operations.slt.
    Feature::kExtendedBindingDomain,    // Covered by subqueries/binding_domains.slt.
    Feature::kMixedGroupingExists,      // Covered by subqueries/mixed_grouping_exists.slt.
    Feature::kMixedGroupingValues,      // Covered by subqueries/mixed_grouping_values.slt.
};

// What antb1 answers today: the whole slice grammar of docs/sql-subset.md (global and grouped
// aggregates, projections, WHERE conjunctions of column <op> literal, ORDER BY, LIMIT and OFFSET)
// over every column type, in any case, quoting and layout. Listed feature by feature, so a Feature
// added to the vocabulary for new grammar stays unsupported until the PR that implements it
// declares it here.
inline constexpr FeatureSet kSupportedFeatures = {
    Feature::kWindowWholePartition,
    Feature::kWindowRank,
    Feature::kWindowRowNumber,
    Feature::kWindowRowsPrefix,
    Feature::kWindowFilter,
    Feature::kWindowSubqueries,
    Feature::kOrderedScalarSlice,
    Feature::kPerBindingSlice,
    Feature::kCorrelatedAggregateFilter,
    Feature::kCorrelatedWindowInputs,
    Feature::kCorrelatedWindowConsumers,
    Feature::kEnclosingWindowFilter,
    Feature::kCorrelatedScalarWindows,
    Feature::kCorrelatedWindowMembership,
    Feature::kCountStar,
    Feature::kCountColumn,
    Feature::kSum,
    Feature::kAvg,
    Feature::kMin,
    Feature::kMax,
    Feature::kCountDistinct,
    Feature::kVariance,
    Feature::kSelectDistinct,
    Feature::kRollup,
    Feature::kGroupingFunction,
    Feature::kGroupingSets,
    Feature::kCube,
    Feature::kColumns,
    Feature::kStar,
    Feature::kMultipleItems,
    Feature::kAlias,
    Feature::kConstant,
    Feature::kArithmetic,
    Feature::kStringFunctions,
    Feature::kSubstring,
    Feature::kCase,
    Feature::kBooleanExpressions,
    Feature::kTimestamps,
    Feature::kIntegerColumns,
    Feature::kDoubleColumns,
    Feature::kVarcharColumns,
    Feature::kDateColumns,
    Feature::kDecimalColumns,
    Feature::kTableName,
    Feature::kTablePath,
    Feature::kCommaJoin,
    Feature::kJoinOn,
    Feature::kLeftJoin,
    Feature::kFullJoin,
    Feature::kCrossJoin,
    Feature::kNullEqualKeys,
    Feature::kTableAlias,
    Feature::kQualifiedName,
    Feature::kWhere,
    Feature::kWhereAnd,
    Feature::kLike,
    Feature::kIn,
    Feature::kBetween,
    Feature::kCompareColumns,
    Feature::kLiteralFirst,
    Feature::kIntegerLiteral,
    Feature::kDecimalLiteral,
    Feature::kNegativeLiteral,
    Feature::kStringLiteral,
    Feature::kDateLiteral,
    Feature::kCastDate,
    Feature::kLimit,
    Feature::kGroupBy,
    Feature::kPosition,
    Feature::kOrderBy,
    Feature::kNullsOrder,
    Feature::kOffset,
    Feature::kHaving,
    Feature::kKeywordCase,
    Feature::kIdentifierCase,
    Feature::kQuotedIdentifier,
    Feature::kLayout,
    Feature::kSemicolon,
    Feature::kDerivedTable,
    Feature::kCommonTableExpr,
    Feature::kInSubquery,
    Feature::kScalarSubquery,
    Feature::kCorrelatedExists,
    Feature::kCorrelatedAggregate,
    Feature::kUncorrelatedValue,
    Feature::kConditionValue,
    Feature::kHavingValue,
    Feature::kItemValue,
    Feature::kGroupValue,
    Feature::kInMark,
    Feature::kInForm,
    Feature::kCorrelatedEmptyValue,
    Feature::kCorrelatedConditionValue,
    Feature::kCorrelatedItemValue,
    Feature::kCorrelatedExistsMark,
    Feature::kCorrelatedExistsBlock,
    Feature::kCorrelatedIn,
    Feature::kMixedMembershipItem,
    Feature::kGroupedMembershipItem,
    Feature::kDerivedCorrelation,
    Feature::kJoinedCorrelation,
    Feature::kKeylessExists,
    Feature::kKeylessMembership,
    Feature::kKeyedMembershipMark,
    Feature::kResidualMembershipMark,
    Feature::kGroupedMembershipMark,
    Feature::kDeferredMembershipMark,
    Feature::kEnclosingMembershipProbe,
    Feature::kComputedMembershipMark,
    Feature::kNestedCorrelation,
    Feature::kMiddleEqualityExists,
    Feature::kKeyedDomainAggregate,
    Feature::kKeylessDomainAggregate,
    Feature::kCorrelatedSingle,
    Feature::kWidenedScalarKey,
    Feature::kComputedScalarKey,
    Feature::kScalarOuterCondition,
    Feature::kUnionAll,
    Feature::kSetOpParentheses,
    Feature::kUnion,
    Feature::kIntersect,
    Feature::kExcept,
    Feature::kSetOpAll,
    Feature::kStarItems,
    Feature::kQualifiedStar,
};
static_assert(kSupportedFeatures.Minus(kNeverGenerated) == kSupportedFeatures,
              "kSupportedFeatures must not declare an out-of-scope marker (kNeverGenerated)");
static_assert(
    kSupportedFeatures.Minus(kGeneratorPending) == kSupportedFeatures,
    "kSupportedFeatures must not declare a feature the generator lacks (kGeneratorPending)");

}  // namespace antb1::slt
