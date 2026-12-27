#pragma once

#include <atomic>
#include <cstdint>
#include <functional>
#include <memory>
#include <optional>
#include <source_location>
#include <string>
#include <string_view>
#include <variant>
#include <vector>

#include <arrow/result.h>
#include <arrow/type_fwd.h>

#include "antb1/common/int128.h"
#include "antb1/common/source_span.h"
#include "antb1/plan/join_kind.h"
#include "antb1/plan/table.h"
#include "antb1/plan/types.h"

// Logical plan: a tree of immutable nodes (docs/architecture.md). The binder builds
//
//   [Limit] <- [Project] <- [Sort] <- [Filter] <- [Compute] <- [Aggregate | GroupAggregate]
//     <- [Compute] <- <relations>
//
// where <relations> is one FROM item's own branch,
//
//   [Compute (key casts)] <- [Filter] <- [Compute] <- [Filter] <- Scan (every field)
//
// or, for several, those branches under inner Joins (ADR 0022, in ADR 0026's order). A relation may
// also be a sub-plan: a derived table's or a CTE's block, or a UnionAll of blocks (ADR 0036). A
// Join and a DependentJoin have two inputs and a UnionAll one or more (two or more as bound; one
// once the optimizer has ruled the others out), a SetOperation one or more (ADR 0039), and every
// walk of a plan visits every input of a
// node, in order (InputsOf). plan::Optimize rewrites it (WHERE conditions into a union's branches,
// COUNT(*)
// -> RowCount, GROUP BY keys that are functions of other keys, Limit below Project, projection
// pruning).
//
// Every column has a plan-unique ColumnId, defined once by the node that creates it (see
// OutputIds); a column reference (BoundColumn, ColumnExpr) names the column it reads by its id and
// by its `index`, the position in the input's output. The binder and the optimizer work on ids
// only, and plan::ResolvePositions, the last step of plan::Bind and plan::Optimize, computes every
// index from the ids (ADR 0022); the executor reads indices only.
// New operators are added as new node structs in the LogicalNode variant; every std::visit over it
// lists each node explicitly, so the physical planner and EXPLAIN fail to compile until they handle
// a new one.

namespace antb1::plan {

// The identity of a column in a plan: minted from 1 per query, in binding order. A column keeps
// its id when its position changes; Filter, Sort and Limit pass their input's ids through.
enum class ColumnId : std::uint32_t {};

// No column: the reference of a Project constant, the operand-local columns of a PredicateExpr,
// and the references of the executor's positional plans.
inline constexpr ColumnId kNoColumnId{};

struct OutputColumn {
  std::string name;
  LogicalType type = LogicalType::kBigInt;
  ColumnId id = kNoColumnId;  // the root's output column
  // The column holds FLOAT values, widened to DOUBLE (divergence D11): a comparison against a
  // literal folds at FLOAT precision. A sub-plan's binding carries it out, so the divergence
  // survives a derived table or a CTE (ADR 0022's J4 note).
  bool stored_as_float = false;
  // A NULL item of a UNION ALL branch (ADR 0037's NL3): DuckDB's NULL type, which the union's
  // fold takes as its identity; `type` (INTEGER) holds until the union types the column.
  bool null_item = false;
};

enum class CompareOp : std::uint8_t { kEq, kNe, kLt, kLe, kGt, kGe };

// "=", "<>", "<", "<=", ">", ">=".
std::string_view ToString(CompareOp op);

// kCountDistinct is COUNT(DISTINCT col): the number of distinct non-NULL values (a DOUBLE -0.0 is
// 0.0 and every NaN one value, as in DuckDB).
//
// kSumCounts is the one kind no query can write: the final half of a count computed in two places
// (docs/adr/0032-aggregate-placement.md's G2c). It sums BIGINT counts into a BIGINT, where kSum
// over an integer returns HUGEINT because a general integer sum can leave int64 -- a sum of counts
// cannot, being bounded by the rows counted, and COUNT's own result is BIGINT, which is the type
// the query asked for. Only plan::ExchangeAggregates makes one; the binder never does, and no
// parser reaches it.
enum class AggKind : std::uint8_t {
  kCountStar,
  kCount,
  kSum,
  kAvg,
  kMin,
  kMax,
  kCountDistinct,
  kSumCounts,
  // The variance family (ADR 0037's AG2), DOUBLE over any number, as DuckDB's STDDevBaseOperation
  // computes it: the sample and population standard deviation and variance (STDDEV and VARIANCE
  // bind to the sample forms).
  kStddevSamp,
  kStddevPop,
  kVarSamp,
  kVarPop,
  // The value of an uncorrelated scalar subquery of any shape (ADR 0041's decision 4), which no
  // query can write either: the binder wraps the subquery's plan in it. Over no row it is NULL,
  // over one row that row's value, and over two rows or more it fails with DuckDB's error. It is
  // the one aggregate that counts NULL values as rows; it is never grouped.
  kSingleValue,
};

// "COUNT", "SUM", "AVG", "MIN", "MAX" (COUNT for COUNT(*), COUNT(col) and COUNT(DISTINCT col)),
// "STDDEV_SAMP", "STDDEV_POP", "VAR_SAMP", "VAR_POP", "SINGLE_VALUE".
std::string_view ToString(AggKind kind);

// A constant of a column's logical type, folded exactly from a SQL literal by the binder.
struct Constant {
  LogicalType type = LogicalType::kBigInt;
  // Every integer type and DATE (days since 1970-01-01): Int128 inside the type's range.
  // DECIMAL(p, s): the unscaled value (12.34 in DECIMAL(4,2) is 1234). DOUBLE: double. VARCHAR:
  // the bytes. std::monostate: NULL of any type, only a NULL item of a UNION ALL branch (ADR
  // 0037's NL3), never a predicate's constant.
  std::variant<Int128, double, std::string, std::monostate> value;
};

// `text` with bytes outside printable ASCII and backslashes as \xHH and `quote` characters doubled
// ('\0': none), so that EXPLAIN output stays one line of ASCII whatever the data.
std::string EscapeText(std::string_view text, char quote);

// Deterministic text for EXPLAIN: 42, -1.5, 'it''s' (bytes outside printable ASCII as \xHH),
// DATE '2022-01-08'.
std::string ToString(const Constant& constant);

// The constant as an Arrow scalar of type ToArrow(constant.type).
arrow::Result<std::shared_ptr<arrow::Scalar>> ToArrowScalar(const Constant& constant);

enum class ArithOp : std::uint8_t {
  kAdd,
  kSubtract,
  kMultiply,
  kDivide,         // / : DOUBLE division
  kIntegerDivide,  // // : truncating integer division (on DOUBLE: division)
  kModulo,         // % : the remainder, with the sign of the dividend
};

// "+", "-", "*", "/", "//", "%".
std::string_view ToString(ArithOp op);

// A column of a node's input.
struct BoundColumn {
  int index = 0;              // position in the input's output columns (ResolvePositions: of `id`)
  ColumnId id = kNoColumnId;  // the column read
  std::string name;           // the table column's name as declared in the table schema
  LogicalType type = LogicalType::kBigInt;
  std::string qualifier;  // the name of the column's binding (EXPLAIN: qualifier.name); "": none
};

// One comparison of the WHERE conjunction after exact literal folding (docs/sql-subset.md).
struct Predicate {
  enum class Kind : std::uint8_t {
    kCompare,         // column <op> constant
    kCompareColumns,  // column <op> other (comparable types, compared as DuckDB compares them: a
                      // DECIMAL with a DECIMAL or an integer exactly by value, with a DOUBLE in
                      // DOUBLE after DuckDB's conversion)
    kLike,            // column LIKE constant (a VARCHAR column and pattern; docs/sql-subset.md)
    kNotLike,         // column NOT LIKE constant
    kIn,              // column IN (values): column = v1 OR column = v2 ... (Kleene)
    kNotIn,           // column NOT IN (values): NOT (column IN (values))
    kIsNotNull,       // folded: true for every non-NULL value (NULL still rejects the row), and
                      // a WHERE conjunct IS NOT NULL, which a filter evaluates alike
    kIsNull,          // column IS NULL: true for NULL, false otherwise, never NULL (NL4)
    kFalse,           // folded: true for no row (inside an expression: NULL for a NULL column)
    kIsTrue,          // a BOOLEAN column (a computed condition) is true
    kIsDistinct,      // column IS DISTINCT FROM other: they differ, a NULL equal to a NULL and to
                      // no value; never NULL. Compared as kCompareColumns compares (DuckDB's
                      // rules), but NaN equals NaN, as in DuckDB (ADR 0037's OJ5b)
    kIsNotDistinct,   // column IS NOT DISTINCT FROM other: NOT kIsDistinct
  };

  Kind kind = Kind::kCompare;
  std::optional<BoundColumn> column;  // empty for kFalse
  std::optional<BoundColumn> other;   // kCompareColumns, kIsDistinct and kIsNotDistinct
  CompareOp op = CompareOp::kEq;      // kCompare and kCompareColumns
  // kCompare, kLike and kNotLike: typed as the column, or DOUBLE on a DECIMAL column, which then
  // compares in DOUBLE with its values converted as DuckDB converts them (ADR 0021 rule 11).
  Constant constant;
  std::vector<Constant> values;  // kIn and kNotIn (not empty): all typed as `constant` would be
  SourceSpan span;               // the comparison in the query
};

// True if a row can be dropped before evaluating this bound predicate without hiding a value
// error.
bool CanSkipPredicate(const Predicate& predicate);

// An integer or DATE column compared for equality with a constant of its own type.
bool IsIntegerOrDateEquality(const Predicate& predicate);

struct Expr;
using ExprPtr = std::shared_ptr<const Expr>;

// A column of the input of the node that evaluates the expression.
struct ColumnExpr {
  int index = 0;              // position in that input (ResolvePositions: of `id`)
  ColumnId id = kNoColumnId;  // the column read
};

struct ConstantExpr {
  Constant value;  // of the expression's type
};

// left <op> right, both of the expression's type (the executor casts the operands to it), except
// kDivide, which computes in DOUBLE whatever the operand types, and a DECIMAL result, whose
// operands the executor rescales as DuckDB does (ADR 0021). A DOUBLE kModulo of operands that are
// no DOUBLE (DECIMALs beyond 38 digits) is NULL for a zero divisor, not NaN.
struct ArithExpr {
  ArithOp op = ArithOp::kAdd;
  ExprPtr left;
  ExprPtr right;
};

struct NegateExpr {
  ExprPtr operand;
};

enum class Function : std::uint8_t {
  kStrlen,         // strlen(varchar): its length in bytes, BIGINT
  kRegexpReplace,  // regexp_replace(varchar, pattern, replacement): the first match replaced (RE2)
  kEpochMs,    // epoch_ms(integer milliseconds): TIMESTAMP (toDateTime(x) is epoch_ms(x * 1000))
  kExtract,    // extract(field FROM timestamp or date): BIGINT; args: the value, the field
  kDateTrunc,  // date_trunc('unit', timestamp or date): TIMESTAMP; args: the value, the unit
  // substring(varchar, start[, length]): VARCHAR, counted in codepoints as DuckDB counts them
  // (where its strlen, and antb1's, count bytes: divergence D15). args: the value, the start, the
  // length, each evaluated -- the only function whose arguments after the first are no constants.
  kSubstring,
  // round(double[, precision]): DOUBLE, as DuckDB rounds a DOUBLE (ADR 0037's FN2): half away from
  // zero, at `precision` digits by round(x * 10^p) / 10^p in double, the value itself where that
  // is not finite. args: the value, then the precision (an INTEGER constant, at least 0), if any.
  kRound,
  // abs(number): its type, as DuckDB's abs keeps it (ADR 0037's FN3): fabs of a DOUBLE, the
  // magnitude of an integer or a DECIMAL; an integer type's minimum is DuckDB's overflow error.
  kAbs,
  // upper(varchar) and lower(varchar): VARCHAR, each codepoint mapped by Unicode's simple case
  // mapping as DuckDB maps it (ADR 0037's FN4); bytes that are no UTF-8 stay as they are (D15).
  kUpper,
  kLower,
  // concat(varchar, ...): VARCHAR, the values in order with each NULL skipped, so never NULL
  // (ADR 0037's FN5).
  kConcat,
};

// "strlen", "regexp_replace", "epoch_ms", "extract", "date_trunc", "substring", "round", "abs",
// "upper", "lower", "concat".
std::string_view ToString(Function function);

// A scalar function of the arguments (constants where the function needs them: the pattern and
// the replacement of regexp_replace).
struct FunctionExpr {
  Function function = Function::kStrlen;
  std::vector<ExprPtr> args;
};

// A condition of the binder's WHERE forms (a comparison, [NOT] LIKE, [NOT] IN, folded as in
// WHERE) inside a boolean expression: its column is operands[0] (index 0) and, for
// kCompareColumns, its other column operands[1] (index 1). BOOLEAN, with NULL where SQL's
// three-valued logic has it: a kFalse or kIsNotNull predicate is NULL for a NULL operand, and a
// kIsNull predicate is never NULL.
struct PredicateExpr {
  Predicate predicate;
  std::vector<ExprPtr> operands;
};

enum class BoolOp : std::uint8_t { kAnd, kOr, kNot };

// AND or OR of two or more BOOLEAN arguments, or NOT of one, in three-valued logic.
struct BoolExpr {
  BoolOp op = BoolOp::kAnd;
  std::vector<ExprPtr> args;
};

// CASE WHEN whens[0] THEN thens[0] ... ELSE otherwise END: the first branch whose condition is
// true (a NULL condition is not), else `otherwise` (NULL when it is null). The values keep their
// own types; the executor casts each to the expression's type on the rows that take it (to a
// DECIMAL as DuckDB casts, rounded half away from zero, ADR 0021 rule 10).
// A null condition is COALESCE's (ADR 0037's NL5): the branch takes the rows where its value is
// not NULL, computed once for the condition and the value.
struct CaseExpr {
  std::vector<ExprPtr> whens;  // BOOLEAN; null: the value IS NOT NULL
  std::vector<ExprPtr> thens;  // as many as whens; null: NULL (THEN NULL)
  ExprPtr otherwise;           // may be null: NULL
};

// The operand's values as the expression's type (IsExecutableCast): unchanged for an exact
// widening (IsExactWidening), which the binder makes of a join key side that is not of the key's
// type (ADR 0022) and of a CAST that changes no value (ADR 0037's CT1); rescaled as DuckDB casts
// for an integer or a DECIMAL cast to a DECIMAL (CT2), rounded half away from zero where the scale
// shrinks and failing on a value the DECIMAL cannot hold; as DuckDB casts for an integer, a DECIMAL
// or a DOUBLE cast to an integer type (CT3), a DECIMAL rounded half away from zero and a DOUBLE
// half to even, failing on a value the type cannot hold. Named CAST(<operand> AS <TYPE>). The
// executor evaluates no other cast.
struct CastExpr {
  ExprPtr operand;
};

// Whether every value of `from` is a value of `to`, so that a cast from one to the other keeps
// every value as it is: a type to itself; an integer type to one whose range holds its range
// (SMALLINT and USMALLINT to INTEGER, INTEGER to BIGINT, any of them to HUGEINT); an integer type
// or a DECIMAL to a DECIMAL with at least as many integer digits (an integer type has those of its
// largest value: 5, 10, 19 or 38 for HUGEINT) and, from a DECIMAL, at least its scale.
bool IsExactWidening(LogicalType from, LogicalType to);

// Whether the executor casts `from` to `to`: an exact widening; an integer type or a DECIMAL to any
// DECIMAL; an integer type or a DECIMAL to any integer type, a DOUBLE to one but HUGEINT (whose 38
// digits hold less than DuckDB's 2^127) (CastExpr, checked).
bool IsExecutableCast(LogicalType from, LogicalType to);

// A scalar expression, typed as DuckDB types it (docs/sql-subset.md). Integer arithmetic is exact
// in its type: an overflow is an execution error, as in DuckDB.
struct Expr {
  std::variant<ColumnExpr, ConstantExpr, ArithExpr, NegateExpr, FunctionExpr, PredicateExpr,
               BoolExpr, CaseExpr, CastExpr>
      node;
  LogicalType type = LogicalType::kBigInt;
  std::string name;  // DuckDB's result name of the expression, e.g. (a + 1)
};

// Whether two expressions compute the same values: the same structure, ignoring names. Columns are
// the same when they have the same id; only columns without ids (the executor's positional plans)
// compare by index.
bool SameExpr(const Expr& a, const Expr& b);

// The expression with every column replaced by f(column); the same pointer when no column changes.
// The operand-local columns of a PredicateExpr's predicate are no ColumnExpr and stay as they are.
ExprPtr MapColumns(const ExprPtr& expr, const std::function<ColumnExpr(const ColumnExpr&)>& f);

// Every input column the expression reads, by position (the executor's view).
void CollectColumns(const Expr& expr, std::vector<int>& out);

// Every input column the expression reads, by id (the binder's and the optimizer's view).
void CollectColumnIds(const Expr& expr, std::vector<ColumnId>& out);

struct AggregateCall {
  AggKind kind = AggKind::kCountStar;
  std::optional<BoundColumn> arg;           // empty for COUNT(*)
  LogicalType type = LogicalType::kBigInt;  // result type
  ColumnId id = kNoColumnId;                // the result column
  SourceSpan span;                          // the call in the query
};

struct ScanNode;
struct FilterNode;
struct ComputeNode;
struct ProjectNode;
struct AggregateNode;
struct GroupAggregateNode;
struct GroupingSetsNode;
struct SortNode;
struct LimitNode;
struct RowCountNode;
struct JoinNode;
struct DependentJoinNode;
struct UnionAllNode;
struct SetOperationNode;
struct WindowNode;

using LogicalNode =
    std::variant<ScanNode, FilterNode, ComputeNode, ProjectNode, AggregateNode, GroupAggregateNode,
                 SortNode, LimitNode, RowCountNode, JoinNode, DependentJoinNode, UnionAllNode,
                 GroupingSetsNode, SetOperationNode, WindowNode>;
using LogicalNodePtr = std::shared_ptr<const LogicalNode>;

// Reads top-level fields of a table. Output: the fields, in this order.
struct ScanNode {
  std::shared_ptr<Table> table;
  std::string table_name;          // the FROM reference: the name as written, or the path
  std::vector<int> fields;         // indices into table->schema()
  std::vector<ColumnId> ids;       // per field: its column
  SourceSpan span;                 // the FROM reference
  bool registered_source = false;  // A named catalog binding, never a path or synthetic scan.
};

// Keeps the rows for which every predicate is true (a NULL comparison rejects the row). Output:
// the input columns.
struct FilterNode {
  LogicalNodePtr input;
  std::vector<Predicate> predicates;
  // The ids of this Filter's own output that a node ABOVE it reads: what its input must carry past
  // it, and nothing more. A column the predicates read and this list does not is read to be
  // compared and for nothing else, which is what lets a scan decline to copy it into every batch
  // (ADR 0020). Set by Prune and intersected with the node's own output there, so an id of some
  // other branch of a join above cannot appear.
  //
  // **std::nullopt where no pass recorded it, which an empty list does not mean.** An empty list
  // is the common and most valuable case -- `COUNT(*)` with a `WHERE` reads nothing above the
  // Filter, so every column of the scan is read to be compared and for nothing else -- and
  // JoinNode::needed_above, which conflates the two in a plain vector, gives that case up.
  //
  // **A consumer must verify that this set describes the node it is holding**, exactly as
  // JoinNode::needed_above must be: a column missing from the list reads as unneeded, so dropping
  // on that basis drops a live column, and a dropped column is a NULL in an answer that no later
  // check can notice. `CloneWithFreshIds` mints ids this list cannot know.
  std::optional<std::vector<ColumnId>> needed_above;
  SourceSpan span;  // the WHERE conjunction
};

// Output: the input columns, then one column per expression (over the input columns), in order.
struct ComputeNode {
  LogicalNodePtr input;
  std::vector<ExprPtr> exprs;  // not empty
  std::vector<ColumnId> ids;   // per expression: its column
  SourceSpan span;             // the first expression in the query
};

// Output: the listed input columns, in this order, and constants. When `constants` is not empty it
// has one entry per output column, and a set entry replaces columns[i] (then with index -1 and id
// kNoColumnId): that output column holds the constant in every row. `ids` names the
// output columns: the binder's are new columns; a column whose id is the id it reads passes it
// through (the optimizer's reordering Project).
struct ProjectNode {
  LogicalNodePtr input;
  std::vector<BoundColumn> columns;
  std::vector<std::optional<Constant>> constants;
  std::vector<ColumnId> ids;  // per output column
  SourceSpan span;            // the select list
};

// Global aggregation (no GROUP BY). Output: one row with one column per call.
struct AggregateNode {
  LogicalNodePtr input;
  std::vector<AggregateCall> aggregates;
  SourceSpan span;  // the select list
};

// Grouped aggregation (GROUP BY): one row per distinct combination of the keys (NULL is a key
// value; a DOUBLE key groups -0.0 with 0.0 and every NaN together, keeping the value first seen).
// Output: the keys, then one column per call; no row over no input rows. Without keys (GROUP BY
// only constants) there is one group when there is any input row. Row order is unspecified
// (deterministic for a given input in the executor). A key's output is a new column (`key_ids`):
// it is not the input column it groups by (one value per group, merged as above).
struct GroupAggregateNode {
  LogicalNodePtr input;
  std::vector<BoundColumn> keys;  // distinct input columns
  std::vector<ColumnId> key_ids;  // per key: its output column
  std::vector<AggregateCall> aggregates;
  SourceSpan span;  // GROUP BY and its list
};

// A GROUPING(a, ...) call of a grouping-sets aggregation (DuckDB's GROUPING and GROUPING_ID): a
// BIGINT per row, bit n-1-i set when argument i is not in the row's set (the first argument the
// most significant bit).
struct GroupingCall {
  std::vector<std::size_t> args;  // indices into the node's keys, 1 to 63 of them
  ColumnId id = kNoColumnId;      // the result column
  SourceSpan span;                // the call in the query
};

// ROLLUP, CUBE and GROUPING SETS (docs/adr/0038-grouping-sets.md): the GROUP BY of each set of
// keys, as GroupAggregateNode groups (NULL a key value, DOUBLE keys normalized), its rows one after
// another in the order of `sets`. A key that a set lacks is NULL in that set's rows; a set listed
// twice emits its groups twice; the empty set gives one row even over no input rows, as a global
// aggregation does, and a set of keys none. Output: the keys, then one column per call, then one
// BIGINT per GROUPING call. Row order within a set is unspecified (deterministic for a given input
// in the executor). A node of its own rather than a field of GroupAggregateNode: the rules that
// match a GroupAggregate by shape must not apply to it unseen.
struct GroupingSetsNode {
  LogicalNodePtr input;
  std::vector<BoundColumn> keys;  // distinct input columns: every key of every set
  std::vector<ColumnId> key_ids;  // per key: its output column
  // Each set as indices into `keys`, ascending and distinct, in DuckDB's order, duplicates kept.
  std::vector<std::vector<std::size_t>> sets;
  std::vector<AggregateCall> aggregates;
  std::vector<GroupingCall> grouping;
  SourceSpan span;  // GROUP BY and its list
};

// One ORDER BY key. Values compare as in DuckDB: VARCHAR by bytes, DOUBLE with -0.0 equal to 0.0
// and NaN above every number; NULLs come first or last whatever the direction.
struct SortKey {
  BoundColumn column;
  bool descending = false;
  bool nulls_first = false;  // DuckDB's default: NULLS LAST for ASC and DESC
};

// Windows preserve the written frame separately from the function's evaluation rules.
// W2 covers whole-partition aggregates, W3 RANK, W4 ROWS prefixes, and W5 ROW_NUMBER.
struct WindowCall {
  enum class Kind : std::uint8_t { kAggregate, kRank, kRowNumber };
  enum class Frame : std::uint8_t { kWholePartition, kRowsPrefix };
  Kind kind = Kind::kAggregate;
  AggKind aggregate = AggKind::kCountStar;
  std::vector<BoundColumn> arguments;
  std::vector<BoundColumn> partition_by;
  std::vector<SortKey> order_by;
  std::optional<Frame> frame;  // Ranking functions have no aggregate frame
  bool frame_omitted = true;
  LogicalType type = LogicalType::kBigInt;
  std::string name;
  ColumnId id = kNoColumnId;
  SourceSpan span;
  SourceSpan over_span;
};

// Preserves input rows and cardinality, appending one result per call. A rewrite barrier.
struct WindowNode {
  LogicalNodePtr input;
  std::vector<WindowCall> calls;
  SourceSpan span;
};

// Output: the input rows ordered by the keys (the first key first). Rows with equal keys keep no
// particular order (the executor keeps their input order).
struct SortNode {
  LogicalNodePtr input;
  std::vector<SortKey> keys;  // not empty
  SourceSpan span;            // ORDER BY and its list
};

// Output: the input rows after skipping `offset`, at most `limit` of them.
struct LimitNode {
  LogicalNodePtr input;
  std::optional<int64_t> limit;  // >= 0; none: every row after the offset
  int64_t offset = 0;            // >= 0
  SourceSpan span;               // LIMIT n and OFFSET m
};

// COUNT(*) without WHERE, answered from table metadata (Table::exact_row_count()). Output: one
// BIGINT row.
struct RowCountNode {
  std::shared_ptr<Table> table;
  std::string table_name;
  ColumnId id = kNoColumnId;       // the COUNT(*) column
  SourceSpan span;                 // the COUNT(*) call
  bool registered_source = false;  // Inherited from the scan.
};

// How much larger a join's build side must be than the side that probes it before the join builds
// on the probe side instead (docs/adr/0026-join-performance.md), in hundredths of a factor.
// The default 100 builds on the smaller estimated side; ties and unknown estimates keep the
// right side. Larger explicit ratios require a more decisive difference. Below 100 is invalid.
inline constexpr int64_t kBuildSideRatio = 100;

// One key of a join: a column of the left input and one of the right input, of one type. A key
// compares `=` (a NULL on either side matches nothing) unless `null_equal`, where it compares IS
// NOT DISTINCT FROM: a NULL matches a NULL (ADR 0037's OJ5). A null-aware anti join takes no
// NULL-equal key.
struct JoinKey {
  BoundColumn left;   // of the left input
  BoundColumn right;  // of the right input
  bool null_equal = false;
};

// A connected component that admits alternative associations records the
// binder's decision on its root. Only a deferred order needs validation.
enum class JoinOrderSource : std::uint8_t { kFixed, kDeferred, kDPccp };

// ADR 0031. Only execution copies carry these handles. A local setting follows one logical
// occurrence through input replacement and build-side changes. A fused owner can only use the
// global policy. The read bit belongs to this run, even in a lazy part factory.
struct ProbeRowFilterBinding {
  bool disabled = false;
  bool local = false;
  std::shared_ptr<std::atomic<bool>> read;
  std::shared_ptr<const ProbeRowFilterBinding> global;
};

// A join of two inputs, its rows and columns as its kind's traits say (join_kind.h): the left
// input's columns, then the right input's where `outputs_right`, or its `mark` where
// `appends_mark`; at least one key unless `one_row`,
// and none then, or `nested_loop`, which may have none (ADR 0040). A plan may build any kind but a
// one-row one on its left input (ADR 0026's C2b and
// C2c); the executor runs that only where `may_build_left`, and the physical planner builds a left
// join without a part pipeline on its right input instead.
struct JoinNode {
  JoinKind kind = JoinKind::kInner;
  LogicalNodePtr left;
  LogicalNodePtr right;
  std::vector<JoinKey> keys;
  // BOOLEAN conjuncts over the left input's columns, then the right input's (their `index`: the
  // position in that concatenation); every one must be true for a match.
  std::vector<ExprPtr> residual;
  // The column this join defines where its kind `appends_mark` (ADR 0041's decision 13): a
  // nullable BOOLEAN after the left input's columns (never NULL for kMark); kNoColumnId for every
  // other kind.
  ColumnId mark = kNoColumnId;
  BuildSide build = BuildSide::kRight;
  JoinOrderSource order_source = JoinOrderSource::kFixed;
  // A bounded key-overlap estimate favors the final lookup over building the intermediate.
  // Keep the original build until the optimizer can check the consumer and save a memory retry.
  bool prefer_lookup_build = false;
  // The rows this join outputs, as the join order estimated them (join_order.h's rule 3, which
  // divides by the largest domain of the keys), or std::nullopt where nothing estimated it. The
  // binder computes it to choose the order and the build side and would otherwise discard it;
  // keeping it is what lets a later pass estimate through a join, since the domains it needs are
  // not reachable from a plan node (docs/adr/0026-join-performance.md). An estimate is never read
  // for an answer, only for a plan, so a stale or absent one costs speed and never correctness.
  std::optional<int64_t> estimate;
  // For a bound outer join, the estimate of the left input after its filters, before padding
  // or multiplying rows. Join reassociation uses this as the original probe count.
  std::optional<int64_t> left_input_estimate;
  // A bound outer join's right input after its filters, on the same basis as estimate.
  std::optional<int64_t> right_input_estimate;
  // The ids of this join's own output that a node ABOVE it reads: what its inputs must carry past
  // it, and nothing more. Set by Prune, which has exactly this set in hand before it adds the
  // join's own keys and residual to it; empty where nothing set it, which every hand-built plan and
  // every plan before Prune is.
  //
  // **A consumer must verify that this set describes the join it is holding.** Like `estimate` it
  // is metadata rather than contract, but unlike `estimate` the unsafe direction is real: a column
  // missing from the list reads as unneeded, so dropping on that basis drops a live column -- and a
  // dropped column is a NULL in an answer, which no gather can notice. `CloneWithFreshIds` mints
  // ids this list cannot know, which is the case that makes the rule necessary rather than
  // theoretical, so `physical_planner.cc`'s `retain_of` checks that every id here is one the join
  // outputs and keeps everything when one is not. There is no runtime net below that check.
  std::vector<ColumnId> needed_above;
  SourceSpan span;  // the join in the query
  // Only on the lookup join in a deferred-dimension alternative. Verify that this column of
  // the right build and its surrogate join key each identify one non-NULL row before probing.
  std::optional<int> verify_dimension_business_field;
  // A reassociated anti join still checks the INNER join's build first. An empty build
  // eliminates the whole probe and must skip reading the anti join's right input.
  bool prepare_probe_build_first = false;
  // A selective lookup that supplies a key filter before the shared producer groups.
  bool shared_group_prefilter = false;
  // Only a semi join inserted by decorrelation may admit extra keys. Unless
  // unnesting proved them safe, an execution guard must retry the exact input.
  // A LEFT join back can share its exact key set, but must never widen it.
  enum class Restriction : std::uint8_t { kNone, kGuarded, kSafe, kExact };
  Restriction outer_key_restriction = Restriction::kNone;
  // The build has exactly two outputs, the lookup key and the period to carry.
  bool routes_periods = false;
  // A speculative reassociation must build fewer rows than the inputs it replaces.
  std::optional<int64_t> build_row_limit;
  std::shared_ptr<const ProbeRowFilterBinding> probe_row_filter = nullptr;
};

// A correlated subquery before unnesting (ADR 0023), the formalization's dependent join: for each
// row of the left input, the right input evaluated with its free variables (the ids its expressions
// read and none of its own nodes outputs) bound to that row's values. Its kind is semi (EXISTS),
// anti (NOT EXISTS), one-row (a scalar subquery, whose single value it appends to each left row) or
// mark (an EXISTS under OR, NOT or CASE, whose two-valued mark it appends: ADR 0041's SQ8); it has
// no correlation keys, because correlation stays in the right input. An IN/NOT IN also carries
// its membership pair, separately from that correlation. Output:
// as a join of the same kind, and then `mark` where that is set.
//
// The first pass of plan::Optimize replaces every dependent join with ordinary joins or rejects the
// query (exit code 4), so no session executes one and no later pass meets one; EXPLAIN renders it
// for the plan tests, and the physical planner rejects it with kUnsupported.
struct DependentJoinNode {
  JoinKind kind = JoinKind::kSemi;
  LogicalNodePtr left;
  LogicalNodePtr right;  // reads columns of the left input as free variables
  // A column this node defines that neither input has, set exactly where its kind `appends_mark`:
  // the Boolean mark of a correlated EXISTS (kMark, SQ8) or the three-valued membership mark
  // (kNullAwareMark, SQ12). Unnesting preserves this output id.
  ColumnId mark = kNoColumnId;
  // Membership operands for IN and NOT IN conjuncts or a three-valued mark. The pair compares
  // the probe with the completed right block's item. The correlation remains in the right input,
  // and unnesting adds the NULL and empty-set rules.
  std::optional<JoinKey> membership;
  // SQ10: substituting a key from two blocks out can expose extra middle rows to this
  // condition and to the binding-dependent work of sibling subqueries in the same WHERE.
  enum class MiddleKey : std::uint8_t { kNone, kSubstituted, kSibling, kUnsafeConsumer };
  MiddleKey middle_key = MiddleKey::kNone;
  // The membership set supplied a key to its nested EXISTS. The set can itself be a sibling.
  bool guard_membership = false;
  SourceSpan span;  // the subquery in the query
};

// UNION ALL of one or more inputs (ADR 0036): every row of inputs[0], in its order, then every row
// of inputs[1], and so on; duplicates are kept. Output: one column per id; in the rows of input k,
// column i holds that input's column columns[k][i]. Column i has one type in every input -- the
// binder casts a branch's column below the union where its type differs -- and the ids are new
// columns, none of them an input's: no one input defines a union's rows, so none passes through.
// The binder makes two or more; one input is a union whose other branches the optimizer ruled out
// (ADR 0036's X7a), and it stays a union all the same, so that nothing below it is shared.
struct UnionAllNode {
  std::vector<LogicalNodePtr> inputs;             // one or more, in the order written
  std::vector<std::vector<BoundColumn>> columns;  // per input: one per output column, of that input
  std::vector<ColumnId> ids;                      // per output column
  SourceSpan span;                                // the first UNION ALL
};

// A term of a set operation's formula (docs/adr/0039-set-operations.md), in postfix: an input,
// or an operator over the `operands` terms before it, n-ary (a left-deep run of one operator).
enum class SetTermKind : std::uint8_t {
  kInput,
  kUnion,         // [X1] OR ... OR [Xn]: 0 or 1
  kIntersect,     // [X1] AND ... AND [Xn]: 0 or 1
  kIntersectAll,  // min(X1, ..., Xn)
  kExcept,        // [X1] AND NOT [X2] ... AND NOT [Xn]: 0 or 1
  kExceptAll,     // max(X1 - X2 - ... - Xn, 0)
};
struct SetTerm {
  SetTermKind kind = SetTermKind::kInput;
  std::size_t input = 0;     // kInput: the input it reads
  std::size_t operands = 2;  // an operator: how many terms before it are its operands
};

// UNION [DISTINCT], INTERSECT [ALL] and EXCEPT [ALL] of one or more inputs, one node per maximal
// tree of them (ADR 0039): each output row is a distinct row of the inputs, compared as GROUP BY
// keys (NULL a value, DOUBLE keys normalized), repeated as many times as `formula` gives it from
// the row's count in each input (X1 to Xn above; [x] is 1 for x > 0). Output: one column per id,
// of each input's columns[k][i], one type in every input as in a UnionAll; the ids are new columns.
// A DISTINCT root shows each row as first seen among the starters (SetStarters), an ALL root its
// normalized keys. Row order is unspecified (deterministic for a given input in the executor).
struct SetOperationNode {
  std::vector<LogicalNodePtr> inputs;  // one or more, in the order written
  std::vector<std::vector<BoundColumn>>
      columns;                   // per input: one per output column, every one a key
  std::vector<ColumnId> ids;     // per output column
  std::vector<SetTerm> formula;  // postfix; the last term is the root
  SourceSpan span;               // the first operator
};

// Why `formula` is not one tree over `inputs` inputs, or std::nullopt: postfix, every input read
// exactly once and in order, an operator of one or more operands, one root that is an operator.
std::optional<std::string> CheckSetFormula(const std::vector<SetTerm>& formula, std::size_t inputs);
// Per input of a formula that checks: whether it is a starter, whose rows can make a result row and
// so insert their groups; the others only look theirs up. An input starts itself, a UNION with all
// its operands' starters, an INTERSECT or EXCEPT (ALL or not) with its first operand's.
std::vector<bool> SetStarters(const std::vector<SetTerm>& formula, std::size_t inputs);
// Per input: whether a term reads its count rather than its presence -- every operand of an EXCEPT
// ALL, and an INTERSECT ALL's operands where its own count is read (at the root, or by an operator
// that reads counts).
std::vector<bool> SetCounted(const std::vector<SetTerm>& formula, std::size_t inputs);
// The formula as EXPLAIN writes it: `0 UNION (1 INTERSECT 2)`.
std::string SetFormulaText(const std::vector<SetTerm>& formula);

// ADR 0031. Materialization is a decision for a whole set of readers. Only the execution
// copy carries this policy, shared by its guarded alternatives within the same drain.
struct SharedSubplansBinding {
  bool disabled = false;
  std::shared_ptr<std::atomic<bool>> read;
};

struct LogicalPlan {
  LogicalNodePtr root;
  // Result columns of root: names (aliases applied), types and ids (OutputIds(*root)).
  std::vector<OutputColumn> output;
  SharedSubplansBinding shared_subplans{};
};

// "Scan", "Filter", "Compute", "Project", "Aggregate", "GroupAggregate", "Sort", "Limit",
// "RowCount", "Join", "DependentJoin", "UnionAll", "GroupingSets" or "SetOperation".
std::string_view NodeName(const LogicalNode& node);

// The span of the query text a node was bound from.
SourceSpan SpanOf(const LogicalNode& node);

// The inputs of a node, in order: none for leaves (Scan, RowCount), left then right for a Join and
// a DependentJoin, the branches in the order written for a UnionAll and a SetOperation, and one for
// the others.
std::vector<LogicalNodePtr> InputsOf(const LogicalNode& node);

// A copy of the node over other inputs, in the order of InputsOf. A count that differs from the
// node's is a programming error (the process aborts).
LogicalNodePtr WithInputs(const LogicalNode& node, std::vector<LogicalNodePtr> inputs);

// Move a complete conjunction comparing finished aggregate results from above an inner join to
// its grouped probe. Logical planning uses column ids; physical planning also checks positions
// and admits the existing integer/DATE equality on grouping keys. Null means no placement.
enum class GroupedProbeFilterMode : std::uint8_t { kLogical, kPhysical };
// An optional diagnostic for a declined move. Empty when the filter moves.
LogicalNodePtr FilterGroupedProbe(const FilterNode& filter, GroupedProbeFilterMode mode,
                                  std::string_view* refusal = nullptr);

// The ids of a node's output columns, in order. A node's output takes one of two shapes, and a node
// with two inputs may take both. It defines new columns where it creates them: Scan (`ids`),
// Compute (its input's ids, then `ids`), Project (`ids`), Aggregate (each call's id),
// GroupAggregate
// (`key_ids`, then each call's id), RowCount (`id`), a DependentJoin (`mark`, where it is set) and
// a UnionAll (`ids`, none of them an input's); and it passes ids through from its inputs: Filter,
// Sort and Limit their input's, a Join its inputs' (see JoinNode) and a DependentJoin its inputs'
// by the same rule.
std::vector<ColumnId> OutputIds(const LogicalNode& node);

// The free variables of a plan (ADR 0023, the formalization's F(R)): the ids its expressions read
// that none of its own nodes defines, sorted and without repeats. A subquery is correlated exactly
// when its plan has free variables, and a dependent join is legal only where its left input defines
// every free variable of its right input. Inside a dependent join of the plan the binding holds, so
// an id its left input defines is no free variable of the whole.
std::vector<ColumnId> FreeVariables(const LogicalNode& node);

// The largest column id the plan mentions, read or defined; kNoColumnId for a plan that mentions
// none. A rewrite that has to create a column mints above it, so the new id is plan-unique as the
// binder's are (ADR 0022). The binder mints in binding order and never needs this; ADR 0023's
// unnesting pass does, since it casts a correlated key's sides to one type.
ColumnId MaxColumnId(const LogicalNode& node);

// `node` again, with a fresh id for every column the subtree defines and every read of one of those
// pointed at its new name: the same shape over the same tables, sharing no column with the
// original.
//
// **A pass that has to read one subtree in two places has to clone it**, which is what this is for:
// a plan is a tree, and `PositionMismatch` refuses a column defined twice, so the same node reached
// twice is not a plan at all but an abort. ADR 0023's semi-join reduction needs the outer side both
// as its join's input and as the domain that restricts the aggregate.
//
// An id the subtree reads but does not define -- a free variable -- is left as it is, so cloning a
// dependent join's left input keeps its right input's references bound, and cloning any subtree
// keeps the columns it reads from above it.
//
// `last_id` is the largest id in use and is advanced for each column this mints; the caller owns
// it, because a plan's ids must stay unique across every pass that adds one (MaxColumnId).
LogicalNodePtr CloneWithFreshIds(const LogicalNodePtr& node, ColumnId& last_id);

// The plan with every reference's index set to the position of its id in the ids it reads (its
// input's output ids); unchanged nodes keep their pointers, so the result of a resolved plan is the
// plan itself. The last step of plan::Bind and plan::Optimize, which refer to columns by id only
// (ADR 0022). A plan that breaks an invariant (see PositionMismatch) is a programming error: the
// process aborts, reported at the caller, with a description that names node kinds, ids and
// positions only.
// Resolve a producer with no top-level SELECT list.
LogicalNodePtr ResolveSubtreePositions(
    const LogicalNodePtr& node, std::source_location location = std::source_location::current());
LogicalPlan ResolvePositions(const LogicalPlan& plan,
                             std::source_location location = std::source_location::current());

// A sorted join whose outer projection is completely ordered, optionally limited after sorting.
// Rewrites that can change the order of tied rows can still use it when their values are equal.
// Callers that can keep intervening filters may also look through them.
const SortNode* FullyOrderedJoin(const LogicalPlan& plan, bool allow_filters = false);

// Why the plan is not resolved, or std::nullopt: the first broken invariant (a reference without an
// id, or whose id is not exactly once among the ids it reads; a column defined twice in the plan,
// or without an id; a list of ids whose length differs from its columns'; output ids that are not
// the root's; a join key of two types, a join without keys or a one-row join with keys, a residual
// that is not BOOLEAN, a build side the join's kind does not allow; a UnionAll or SetOperation
// without inputs, without one column per output in each input, or whose column has two types; a
// SetOperation whose formula does not check), else the
// first index that differs from its resolved position, e.g. "Filter: column #12 is at 3, not 4".
std::optional<std::string> PositionMismatch(const LogicalPlan& plan);

}  // namespace antb1::plan
