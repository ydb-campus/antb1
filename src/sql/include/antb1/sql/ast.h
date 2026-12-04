#pragma once

#include <cstddef>
#include <cstdint>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <type_traits>
#include <utility>
#include <variant>
#include <vector>

#include "antb1/common/source_span.h"

// AST of the supported SQL subset (docs/sql-subset.md). Every node carries the byte span of the
// source text it was parsed from; EqualIgnoringSpans() compares structure only (used by the
// Parse(ToSql(x)) == x round-trip property). Names keep their spelling (quoted ones unescaped); the
// binder matches them case-insensitively. Expressions are trees (Expr); the parser keeps them as
// written (5 < c stays literal-first), and AsComparison() gives a condition's normalized form.

namespace antb1::sql {

// A value-semantic owning pointer: copies deep-copy the pointee. Lets recursive nodes hold
// children of a type that is incomplete where the node is declared.
template <class T>
class Box {
 public:
  explicit Box(T value) : ptr_(std::make_unique<T>(std::move(value))) {}
  Box(const Box& other) : ptr_(std::make_unique<T>(*other.ptr_)) {}
  Box(Box&& other) noexcept = default;
  Box& operator=(const Box& other) {
    if (this != &other) {
      ptr_ = std::make_unique<T>(*other.ptr_);
    }
    return *this;
  }
  Box& operator=(Box&& other) noexcept = default;
  ~Box() = default;

  const T& operator*() const { return *ptr_; }
  T& operator*() { return *ptr_; }
  const T* operator->() const { return ptr_.get(); }
  T* operator->() { return ptr_.get(); }

 private:
  std::unique_ptr<T> ptr_;
};

struct Expr;
struct SelectStatement;

// A column name, optionally qualified by the name of a FROM item (t.x).
struct ColumnRef {
  std::string name;
  bool quoted = false;
  SourceSpan span;                // the qualifier (when there is one) through the name
  std::string qualifier;          // t.x: "t", as written (a quoted one unescaped); empty: none
  bool qualifier_quoted = false;  // (the lexer makes no empty quoted identifier)
};

struct Literal {
  // TRUE/FALSE are accepted as complete FILTER conditions. NULL can
  // also be a whole CASE value or a NULL item in a set-operation arm.
  enum class Kind : std::uint8_t {
    kInteger,
    kDecimal,
    kString,
    kDate,
    kTimestamp,
    kNull,
    kBoolean
  };
  Kind kind = Kind::kInteger;
  // Integers and decimals: the number is negated, by a '-' before it or by the unary minuses over
  // it, through parentheses, which the parser folds into it as DuckDB's parser does (-(-(1)) is 1).
  bool negative = false;
  std::string
      text;  // number as written without the sign / unescaped string, date or timestamp text
  SourceSpan span;
};

// The variance family (ADR 0037's AG2) has one kind per spelling, aliases included, so that a call
// unparses and is named as written.
enum class AggKind : std::uint8_t {
  kCountStar,
  kCount,
  kSum,
  kAvg,
  kMin,
  kMax,
  kStddevSamp,
  kStddev,  // DuckDB's alias of STDDEV_SAMP
  kStddevPop,
  kVarSamp,
  kVariance,  // DuckDB's alias of VAR_SAMP
  kVarPop,
};

struct AggregateCall {
  AggKind kind = AggKind::kCountStar;
  std::optional<Box<Expr>> arg;  // empty only for kCountStar
  bool distinct = false;         // COUNT(DISTINCT expr); only kCount
  SourceSpan span;
  std::optional<Box<Expr>> filter;
  SourceSpan filter_span;

  // The argument when it is a plain column, else nullptr (also for COUNT(*)).
  [[nodiscard]] const ColumnRef* arg_column() const;
};

enum class UnaryOp : std::uint8_t { kNegate, kNot };

// Arithmetic, comparisons and the boolean connectives, by precedence (docs/sql-subset.md).
enum class BinaryOp : std::uint8_t {
  kAdd,
  kSubtract,
  kMultiply,
  kDivide,         // /
  kIntegerDivide,  // //
  kModulo,         // %
  kEq,
  kNe,
  kLt,
  kLe,
  kGt,
  kGe,
  kAnd,
  kOr,
};

struct UnaryExpr {
  UnaryOp op = UnaryOp::kNegate;
  Box<Expr> operand;
  SourceSpan op_span;  // the '-' or NOT
  SourceSpan span;
};

struct BinaryExpr {
  BinaryOp op = BinaryOp::kAdd;
  Box<Expr> left;
  Box<Expr> right;
  SourceSpan op_span;  // the operator token
  SourceSpan span;
};

// operand [NOT] LIKE pattern
struct LikeExpr {
  Box<Expr> operand;
  Box<Expr> pattern;
  bool negated = false;
  SourceSpan op_span;  // [NOT] LIKE
  SourceSpan span;
};

// operand [NOT] IN (value, ...)
struct InExpr {
  Box<Expr> operand;
  std::vector<Expr> list;  // at least one
  bool negated = false;
  SourceSpan op_span;  // [NOT] IN
  SourceSpan span;     // operand .. ')'
};

// operand IS [NOT] NULL (ADR 0037's NL4): true or false, never NULL.
struct IsNullExpr {
  Box<Expr> operand;
  bool negated = false;  // IS NOT NULL
  SourceSpan op_span;    // IS [NOT] NULL
  SourceSpan span;       // operand .. NULL
};

// left IS [NOT] DISTINCT FROM right (ADR 0037's OJ5b): whether the two differ, a NULL equal to a
// NULL and to no value; true or false, never NULL. Either side may be the NULL literal.
struct DistinctFromExpr {
  Box<Expr> left;
  Box<Expr> right;
  bool negated = false;  // IS NOT DISTINCT FROM
  SourceSpan op_span;    // IS [NOT] DISTINCT FROM
  SourceSpan span;       // left .. right
};

// operand [NOT] BETWEEN low AND high
struct BetweenExpr {
  Box<Expr> operand;
  Box<Expr> low;
  Box<Expr> high;
  bool negated = false;
  SourceSpan op_span;  // [NOT] BETWEEN
  SourceSpan span;     // operand .. high
};

// name(arg, ...): any function other than the five aggregates.
struct FunctionCall {
  std::string name;  // as written
  bool quoted = false;
  std::vector<Expr> args;
  SourceSpan name_span;
  SourceSpan span;
};

// Window syntax is preserved independently of the executable subset (ADR 0043).
enum class WindowQuantifier : std::uint8_t { kOmitted, kAll, kDistinct };
enum class WindowNullTreatment : std::uint8_t { kOmitted, kRespect, kIgnore };
enum class WindowDirection : std::uint8_t { kOmitted, kFirst, kLast };
enum class WindowFrameUnit : std::uint8_t { kRows, kRange, kGroups };
enum class WindowBoundKind : std::uint8_t {
  kUnboundedPreceding,
  kPreceding,
  kCurrentRow,
  kFollowing,
  kUnboundedFollowing
};
enum class WindowExclusion : std::uint8_t { kOmitted, kCurrentRow, kGroup, kTies, kNoOthers };

struct WindowBound {
  WindowBoundKind kind = WindowBoundKind::kCurrentRow;
  std::optional<Box<Expr>> offset;
  SourceSpan span;
};

struct WindowFrame {
  WindowFrameUnit unit = WindowFrameUnit::kRows;
  WindowBound start;
  std::optional<WindowBound> end;  // absent: single-bound spelling
  WindowExclusion exclusion = WindowExclusion::kOmitted;
  SourceSpan exclusion_span;
  SourceSpan span;
};

struct WindowOrder {
  Box<Expr> expr;
  enum class Direction : std::uint8_t { kOmitted, kAsc, kDesc };
  Direction direction = Direction::kOmitted;
  enum class Nulls : std::uint8_t { kOmitted, kFirst, kLast };
  Nulls nulls = Nulls::kOmitted;
  SourceSpan span;
};

struct WindowSpec {
  enum class Kind : std::uint8_t { kInline, kNamed, kInherited };
  Kind kind = Kind::kInline;
  std::string name;
  bool quoted = false;
  SourceSpan name_span;
  std::vector<Expr> partition_by;
  std::vector<WindowOrder> order_by;
  std::optional<WindowFrame> frame;  // absence is meaningful, never a ROWS prefix
  SourceSpan span;
};

struct WindowCall {
  std::string name;
  bool quoted = false;
  std::vector<Expr> args;
  bool star = false;
  WindowQuantifier quantifier = WindowQuantifier::kOmitted;
  SourceSpan quantifier_span;
  std::optional<Box<Expr>> filter;
  SourceSpan filter_span;
  WindowNullTreatment null_treatment = WindowNullTreatment::kOmitted;
  SourceSpan null_treatment_span;
  WindowDirection direction = WindowDirection::kOmitted;
  SourceSpan direction_span;
  WindowSpec specification;
  SourceSpan name_span;
  SourceSpan over_span;
  SourceSpan span;
};

struct NamedWindow {
  std::string name;
  bool quoted = false;
  WindowSpec specification;
  SourceSpan name_span;
  SourceSpan span;
};

struct CaseBranch {
  Box<Expr> when;
  Box<Expr> then;
};

// CASE [operand] WHEN .. THEN .. [WHEN .. THEN ..] [ELSE ..] END
struct CaseExpr {
  std::optional<Box<Expr>> operand;  // the simple form CASE x WHEN v THEN ...
  std::vector<CaseBranch> branches;  // at least one
  std::optional<Box<Expr>> otherwise;
  SourceSpan span;
};

// EXTRACT(field FROM source)
struct ExtractExpr {
  std::string field;  // as written
  Box<Expr> source;
  SourceSpan field_span;
  SourceSpan span;
};

// CAST(operand AS type), TRY_CAST(operand AS type) and operand::type: one node for both spellings,
// which ToSql writes as CAST. `type` is the type's name upper-cased, `type_params` its integer
// parameters as written: DECIMAL(15, 2) is "DECIMAL" {"15", "2"}.
struct CastExpr {
  Box<Expr> operand;
  std::string type;
  std::vector<std::string> type_params;
  bool try_cast = false;
  SourceSpan op_span;    // CAST, TRY_CAST or '::'
  SourceSpan type_span;  // the type's name through its ')'
  SourceSpan span;       // CAST .. ')', or the operand's first token .. the type
};

// A nested query inside an expression (ADR 0022): a scalar subquery used as a value,
// `operand [NOT] IN (query)` and `EXISTS (query)`. One node for the three, since every walk over an
// expression treats them alike; the kind matters only where a subquery is planned (roadmap PR J5
// for the first two, ADR 0023's U-series for EXISTS). `NOT EXISTS` is the prefix NOT over kExists.
struct SubqueryExpr {
  enum class Kind : std::uint8_t {
    kScalar,  // (SELECT ...) as a value
    kIn,      // operand [NOT] IN (SELECT ...)
    kExists,  // EXISTS (SELECT ...)
  };
  Kind kind = Kind::kScalar;
  Box<SelectStatement> query;        // may lead with a WITH list of its own
  std::optional<Box<Expr>> operand;  // kIn: its left-hand side; none for the other kinds
  bool negated = false;              // kIn: NOT IN
  SourceSpan op_span;                // kIn: the [NOT] IN; kExists: the EXISTS; kScalar: the '('
  SourceSpan span;                   // kIn: the operand .. ')'; else the keyword or '(' .. ')'
};

using ExprNode = std::variant<ColumnRef, Literal, AggregateCall, UnaryExpr, BinaryExpr, LikeExpr,
                              InExpr, BetweenExpr, FunctionCall, CaseExpr, ExtractExpr, CastExpr,
                              SubqueryExpr, IsNullExpr, DistinctFromExpr, WindowCall>;

template <class T>
concept ExprNodeKind =
    std::is_same_v<T, ColumnRef> || std::is_same_v<T, Literal> ||
    std::is_same_v<T, AggregateCall> || std::is_same_v<T, UnaryExpr> ||
    std::is_same_v<T, BinaryExpr> || std::is_same_v<T, LikeExpr> || std::is_same_v<T, InExpr> ||
    std::is_same_v<T, BetweenExpr> || std::is_same_v<T, FunctionCall> ||
    std::is_same_v<T, CaseExpr> || std::is_same_v<T, ExtractExpr> || std::is_same_v<T, CastExpr> ||
    std::is_same_v<T, SubqueryExpr> || std::is_same_v<T, IsNullExpr> ||
    std::is_same_v<T, DistinctFromExpr> || std::is_same_v<T, WindowCall>;

// An expression: a variant of its node kinds (std::get, std::get_if and std::visit apply). It
// converts only from its node kinds: variant's catch-all converting constructor would make every
// node constructible from anything that converts to one of its first members, which recurses
// through Box<Expr>.
struct Expr : ExprNode {
  template <class Node>
    requires ExprNodeKind<std::remove_cvref_t<Node>>
  explicit Expr(Node&& node) : ExprNode(std::forward<Node>(node)) {}
  [[nodiscard]] SourceSpan span() const;
};

// A select item, an ORDER BY item or a GROUP BY item. In GROUP BY and ORDER BY an unsigned integer
// literal is a position in the select list (1-based); see the binder.
using SelectExpr = Expr;
using GroupExpr = Expr;

// A GROUP BY item in grouping-set syntax (ADR 0038), as DuckDB parses it: an expression, a
// composite `(a, b)`, the empty set `()`, ROLLUP (...) or CUBE (...) over expressions and
// composites, or GROUPING SETS (...) over any of these, nested ones included.
struct GroupingElement {
  enum class Kind : std::uint8_t { kExpr, kRow, kEmpty, kRollup, kCube, kSets };
  Kind kind = Kind::kExpr;
  std::vector<Expr> exprs;  // kExpr: one; kRow: two or more
  std::vector<GroupingElement>
      elements;     // kRollup and kCube: kExpr or kRow; kSets: any, one or more
  SourceSpan span;  // the element, its keyword and parentheses included
};

// kLike and kNotLike: column [NOT] LIKE 'pattern' (the pattern is always the literal, on the
// right). kIn and kNotIn: column [NOT] IN (literal, ...), the values in Comparison::list.
enum class CompareOp : std::uint8_t { kEq, kNe, kLt, kLe, kGt, kGe, kLike, kNotLike, kIn, kNotIn };

// The normalized form of a simple condition: column <op> literal (see AsComparison).
struct Comparison {
  ColumnRef column;
  CompareOp op = CompareOp::kEq;
  Literal literal;            // every op but kIn and kNotIn
  std::vector<Literal> list;  // kIn and kNotIn: the values, in order (at least one)
  SourceSpan span;
};

// The normalized form of a simple HAVING condition: <aggregate or column> <op> literal.
using HavingOperand = std::variant<AggregateCall, ColumnRef>;

struct HavingComparison {
  HavingOperand operand;
  CompareOp op = CompareOp::kEq;
  Literal literal;
  std::vector<Literal> list;
  SourceSpan span;
};

// `expr` as `column <op> literal` (a literal-first comparison mirrored: 5 < c is c > 5; LIKE with
// a literal pattern; IN with a list of literals), or std::nullopt for any other expression.
std::optional<Comparison> AsComparison(const Expr& expr);
// Likewise with an aggregate call or a column on the operand side.
std::optional<HavingComparison> AsHavingComparison(const Expr& expr);
// The expression of a normalized condition (operand first); AsComparison(ToExpr(c)) is c.
Expr ToExpr(const Comparison& cmp);
Expr ToExpr(const HavingComparison& cmp);

// `*` or `t.*` as a select item, never inside an expression: every column of every FROM item, in
// FROM order, or every column of the FROM item named t, expanded where the star stands.
struct SelectStar {
  std::string qualifier;          // t.*: "t", as written (a quoted one unescaped); empty: `*`
  bool qualifier_quoted = false;  // (the lexer makes no empty quoted identifier)
  SourceSpan span;                // the qualifier (when there is one) through the '*'
};

// A select item: an expression with an optional alias, or a star, which has no alias.
struct SelectItem {
  std::variant<SelectExpr, SelectStar> value;
  std::optional<std::string> alias;  // as written (quoted aliases unescaped); never on a star
  SourceSpan span;                   // the expression and its alias, or the star

  // The expression, or nullptr for a star; the star, or nullptr for an expression.
  [[nodiscard]] const SelectExpr* expr() const;
  [[nodiscard]] SelectExpr* expr();
  [[nodiscard]] const SelectStar* star() const;
};

// The number of kinds of select item (SelectItem::value's alternatives). ast.cc checks it, and
// every walk that tells the kinds apart asserts the number it was written for, as with
// kSelectStatementFields: a new kind fails the build at each of them.
inline constexpr std::size_t kSelectItemKinds = 2;

// NULLS FIRST / NULLS LAST as written; kDefault when omitted.
enum class NullsOrder : std::uint8_t { kDefault, kFirst, kLast };

// One ORDER BY item: an expression (a name may be a select alias, resolved by the binder; an
// integer literal a position in the select list).
struct OrderItem {
  SelectExpr expr;
  bool descending = false;  // DESC; ASC (written or not) is false
  NullsOrder nulls = NullsOrder::kDefault;
  SourceSpan span;  // expression and modifiers
};

struct TableRef {
  enum class Kind : std::uint8_t { kName, kPath };
  Kind kind = Kind::kName;
  std::string name;  // identifier, or the path from a string literal
  bool quoted = false;
  SourceSpan span;
};

// How a FROM item connects to the items before it (ADR 0022): a JOIN binds tighter than a comma
// and associates to the left, so the items from the last comma up to a JOIN are its left input.
enum class Connector : std::uint8_t {
  kFirst,  // the first item
  kComma,  // ,
  kCross,  // CROSS JOIN
  kInner,  // [INNER] JOIN ... ON
  kLeft,   // LEFT [OUTER] JOIN ... ON
  kFull,   // FULL [OUTER] JOIN ... ON (ADR 0037's OJ3)
};

// A query in parentheses as a FROM item: FROM (SELECT ...) [AS] s [(x, ...)].
struct DerivedTable {
  Box<SelectStatement> query;  // may lead with a WITH list of its own
  SourceSpan span;             // '(' .. ')'
};

// What a FROM item reads: a table or a path, or a derived table.
using FromSource = std::variant<TableRef, DerivedTable>;

// One item of a FROM list: a table, a path or a derived table, its alias, and how it joins the
// items before it.
struct FromItem {
  Connector connector = Connector::kFirst;
  FromSource source;
  std::optional<std::string> alias;  // as written (quoted and string aliases unescaped)
  std::vector<std::string> columns;  // a derived table's column alias list, after its alias
  std::vector<Expr> on;              // kInner and kLeft: the ON conjuncts (at least one), as WHERE
  SourceSpan connector_span;  // ",", "CROSS JOIN", "JOIN", "LEFT OUTER JOIN", ... (not kFirst)
  SourceSpan alias_span;      // [AS] alias (when alias)
  SourceSpan columns_span;    // the column alias list's '(' .. ')' (when columns)
  SourceSpan on_span;         // ON and its condition (kInner and kLeft)
  SourceSpan span;            // the source through its alias or its column alias list

  // The table or the path, or nullptr for a derived table.
  [[nodiscard]] const TableRef* table() const;
};

// One query of a WITH list: name [(column, ...)] AS (query).
struct CommonTableExpr {
  std::string name;                  // as written (a quoted one unescaped)
  std::vector<std::string> columns;  // the column alias list, of any length
  Box<SelectStatement> query;        // may lead with a WITH list of its own
  SourceSpan name_span;
  SourceSpan columns_span;  // '(' .. ')' (when columns)
  SourceSpan span;          // the name through the query's ')'
};

// A set operator (docs/adr/0039-set-operations.md). UNION ALL is kUnion with SetBranch::all.
enum class SetOp : std::uint8_t { kUnion, kIntersect, kExcept };

// One query of a compound (ADR 0036, ADR 0039) and the operator written before it. The query is a
// block -- SELECT through HAVING, with no WITH list, ORDER BY, LIMIT, OFFSET or compound of its own
// -- or a parenthesized query that has one of those (IsNestedQuery); a parenthesized block without
// them is stored as a plain block. Precedence is not stored: SetOperationTree builds it.
struct SetBranch {
  Box<SelectStatement> query;
  SetOp op = SetOp::kUnion;  // the operator before the query (unused for the first branch)
  bool all = false;          // ALL; DISTINCT, written or not, is false
  SourceSpan op_span;        // the operator and its ALL or DISTINCT (empty for the first branch)
};

// The number of fields of SetBranch: ast.cc checks it, and every walk of a branch asserts it.
inline constexpr std::size_t kSetBranchFields = 4;

// A query: an optional WITH list and a block (SELECT through LIMIT and OFFSET), or a compound of
// branches. A derived table and a common table expression hold a query of their own.
struct SelectStatement {
  std::vector<CommonTableExpr> with;  // the WITH list, in order (empty: none)
  SourceSpan with_span;               // the WITH keyword (when with is not empty)
  bool distinct = false;              // SELECT DISTINCT (ADR 0037's AG3)
  SourceSpan distinct_span;           // the DISTINCT keyword (when distinct)
  std::vector<SelectItem> items;      // in a block, at least one; stars among them
  std::vector<FromItem> from;         // at least one in a block, empty in a compound: a flat
                                      // list, never a tree (ADR 0022)
  std::vector<Expr> where;            // conjuncts: the top-level AND chain, split
  std::vector<GroupExpr> group_by;    // GROUP BY items (aliases and positions: see the binder)
  // The whole GROUP BY list when an item of it is in grouping-set syntax (ADR 0038); group_by is
  // then empty.
  std::vector<GroupingElement> grouping;
  SourceSpan group_by_span;  // GROUP BY and its list (when group_by or grouping is not empty)
  std::vector<Expr> having;  // conjuncts, as in WHERE
  SourceSpan having_span;    // HAVING and its predicate (when having is not empty)
  std::vector<OrderItem> order_by;     // ORDER BY items
  SourceSpan order_by_span;            // ORDER BY and its list (when order_by is not empty)
  std::optional<std::int64_t> limit;   // non-negative
  SourceSpan limit_span;               // LIMIT and its value (when limit)
  std::optional<std::int64_t> offset;  // non-negative
  SourceSpan offset_span;              // OFFSET and its value (when offset)
  SourceSpan span;                     // WITH or SELECT .. last token of the query (without ';')
  // A compound: two or more branches joined by UNION, INTERSECT or EXCEPT (SetBranch), in the
  // order written, or none. When set,
  // the block's own fields (items through having_span) are empty, and the WITH list, ORDER BY,
  // LIMIT and OFFSET belong to the compound. A walk of a statement that reads those fields must
  // also walk the branches (kSelectStatementFields).
  std::vector<SetBranch> set_operation;
  std::vector<NamedWindow> windows;
};

// The number of fields of SelectStatement. ast.cc checks it against the struct, and every walk of a
// statement asserts the number it was written for: a new field fails the build at each of them,
// which is the only way a walk that forgets it can be found, the compiler checking nothing else.
inline constexpr std::size_t kSelectStatementFields = 21;

// Direct expression children, including frame offsets and FILTER, in source order.
std::vector<const Expr*> WindowOperands(const WindowSpec& specification);
std::vector<const Expr*> WindowOperands(const WindowCall& call);
// Direct children only: a subquery's body belongs to another query block.
std::vector<const Expr*> ChildExpressions(const Expr& expression);
std::vector<const Expr*> BlockExpressions(const SelectStatement& statement);
bool ContainsWindow(const Expr& expression);
// Includes derived queries, subqueries, set branches and unused CTE bodies.
std::optional<SourceSpan> WindowSpan(const SelectStatement& statement);

std::string_view ToString(AggKind kind);
std::string_view ToString(CompareOp op);
std::string_view ToString(BinaryOp op);          // "+", "//", "<>", "AND", ...
std::string_view ToString(NullsOrder nulls);     // "", "NULLS FIRST" or "NULLS LAST"
std::string_view ToString(Connector connector);  // "", ",", "CROSS JOIN", "INNER JOIN", "LEFT JOIN"
std::string_view ToString(SetOp op);             // "UNION", "INTERSECT" or "EXCEPT"

// A branch query that is no plain block: a parenthesized query with its own WITH list, compound,
// ORDER BY, LIMIT or OFFSET (SetBranch).
bool IsNestedQuery(const SelectStatement& query);

// DuckDB's tree of a compound (ADR 0039's tree rule). INTERSECT [ALL] binds tighter than UNION and
// EXCEPT, which associate to the left; a chain of one operator and quantifier is one run of two or
// more operands, in written order. A branch that is a parenthesized compound without a WITH list or
// tail of its own is a subtree. DuckDB 2.0 folds a right subtree's types independently before
// combining it with its parent; a left operand that is a run of the same operator and quantifier
// merges, which preserves the same left fold.
struct SetTree {
  // A leaf: a branch's query, a block or a parenthesized query with its own WITH list or tail.
  const SelectStatement* leaf = nullptr;
  SetOp op = SetOp::kUnion;       // a run's operator
  bool all = false;               // a run's quantifier
  std::vector<SetTree> operands;  // a run's operands, two or more; empty for a leaf
  // A leaf: the operator written before it (empty for the compound's first branch). A run: the
  // operator before its second operand.
  SourceSpan op_span;
};
// The tree of `compound`, which has two or more branches.
SetTree SetOperationTree(const SelectStatement& compound);

bool EqualIgnoringSpans(const Expr& a, const Expr& b);
bool EqualIgnoringSpans(const SelectStatement& a, const SelectStatement& b);

// Every expression of `elements`, nested elements' included, in the order written: what a walk of a
// statement's expressions visits in its GROUP BY when the list is in grouping-set syntax.
std::vector<const Expr*> GroupingExprs(const std::vector<GroupingElement>& elements);

// The levels of an expression tree: the nodes on its longest path from the root to a leaf (a leaf
// alone is 1). The parser accepts no tree deeper than kMaxExpressionDepth (parser.h).
std::size_t Depth(const Expr& expr);
// The deepest expression tree of a statement (its select items, ON, WHERE and HAVING conjuncts and
// GROUP BY and ORDER BY items), or of a query nested in it: a derived table's or a common table
// expression's query, and each branch of a compound, is one level deeper than the statement. 0
// when it has none.
std::size_t Depth(const SelectStatement& stmt);

}  // namespace antb1::sql
