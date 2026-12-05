#include "antb1/sql/unparse.h"

#include <cstddef>
#include <string>
#include <variant>
#include <vector>

#include "antb1/common/check.h"
#include "antb1/sql/ast.h"

namespace antb1::sql {
namespace {

// Binding powers, as in the parser: a child that binds more loosely than its place needs gets
// parentheses.
constexpr int kOr = 1;
constexpr int kAnd = 2;
constexpr int kNot = 3;
constexpr int kComparison = 4;
constexpr int kAdditive = 5;
constexpr int kMultiplicative = 6;
constexpr int kUnary = 7;
constexpr int kPrimary = 8;

std::string Quote(const std::string& text, char quote) {
  std::string out(1, quote);
  for (const char c : text) {
    out.push_back(c);
    if (c == quote) {
      out.push_back(quote);
    }
  }
  out.push_back(quote);
  return out;
}

// A name quoted as written.
std::string Name(const std::string& name, bool quoted) { return quoted ? Quote(name, '"') : name; }

std::string Column(const ColumnRef& col) {
  if (col.qualifier.empty()) {
    return Name(col.name, col.quoted);
  }
  return Name(col.qualifier, col.qualifier_quoted) + "." + Name(col.name, col.quoted);
}

std::string LiteralSql(const Literal& lit) {
  switch (lit.kind) {
    case Literal::Kind::kInteger:
    case Literal::Kind::kDecimal:
      return (lit.negative ? "-" : "") + lit.text;
    case Literal::Kind::kString:
      return Quote(lit.text, '\'');
    case Literal::Kind::kDate:
      return "DATE " + Quote(lit.text, '\'');
    case Literal::Kind::kTimestamp:
      return "TIMESTAMP " + Quote(lit.text, '\'');
    case Literal::Kind::kNull:
      return "NULL";
    case Literal::Kind::kBoolean:
      return lit.text == "true" ? "TRUE" : "FALSE";
  }
  return "?";
}

int Precedence(BinaryOp op) {
  switch (op) {
    case BinaryOp::kOr:
      return kOr;
    case BinaryOp::kAnd:
      return kAnd;
    case BinaryOp::kEq:
    case BinaryOp::kNe:
    case BinaryOp::kLt:
    case BinaryOp::kLe:
    case BinaryOp::kGt:
    case BinaryOp::kGe:
      return kComparison;
    case BinaryOp::kAdd:
    case BinaryOp::kSubtract:
      return kAdditive;
    case BinaryOp::kMultiply:
    case BinaryOp::kDivide:
    case BinaryOp::kIntegerDivide:
    case BinaryOp::kModulo:
      return kMultiplicative;
  }
  return kPrimary;
}

int Precedence(const Expr& expr) {
  if (const auto* binary = std::get_if<BinaryExpr>(&expr)) {
    return Precedence(binary->op);
  }
  if (const auto* unary = std::get_if<UnaryExpr>(&expr)) {
    return unary->op == UnaryOp::kNot ? kNot : kUnary;
  }
  if (std::holds_alternative<LikeExpr>(expr) || std::holds_alternative<InExpr>(expr) ||
      std::holds_alternative<BetweenExpr>(expr) || std::holds_alternative<IsNullExpr>(expr) ||
      std::holds_alternative<DistinctFromExpr>(expr)) {
    return kComparison;
  }
  // `operand IN (query)` binds like the IN list it spells, so a comparison around it needs its
  // parentheses back. A scalar subquery and EXISTS are primaries: `(query)` and `EXISTS (query)`
  // need none and must not get them, or the text would read as a parenthesized query.
  if (const auto* sub = std::get_if<SubqueryExpr>(&expr)) {
    return sub->kind == SubqueryExpr::Kind::kIn ? kComparison : kPrimary;
  }
  return kPrimary;
}

std::string Sql(const Expr& expr);
std::string StatementSql(const SelectStatement& stmt);  // a nested query, which a subquery holds

// `expr` in a place that needs at least binding power `min`.
std::string Sql(const Expr& expr, int min) {
  std::string text = Sql(expr);
  return Precedence(expr) < min ? "(" + text + ")" : text;
}

std::string List(const std::vector<Expr>& exprs) {
  std::string out;
  for (std::size_t i = 0; i < exprs.size(); ++i) {
    out += (i == 0 ? "" : ", ") + Sql(exprs[i], kOr);
  }
  return out;
}

// A grouping element in its canonical form (ADR 0038): ROLLUP (a, (b, c)), CUBE (...),
// GROUPING SETS ((a, b), ()), a composite (a, b) and the empty set ().
std::string Element(const GroupingElement& element) {
  std::string inner;
  for (const GroupingElement& child : element.elements) {
    inner += (inner.empty() ? "" : ", ") + Element(child);
  }
  switch (element.kind) {
    case GroupingElement::Kind::kExpr:
      return List(element.exprs);
    case GroupingElement::Kind::kRow:
      return "(" + List(element.exprs) + ")";
    case GroupingElement::Kind::kEmpty:
      return "()";
    case GroupingElement::Kind::kRollup:
      return "ROLLUP (" + inner + ")";
    case GroupingElement::Kind::kCube:
      return "CUBE (" + inner + ")";
    case GroupingElement::Kind::kSets:
      return "GROUPING SETS (" + inner + ")";
  }
  return {};
}

std::string BoundSql(const WindowBound& bound) {
  switch (bound.kind) {
    case WindowBoundKind::kUnboundedPreceding:
      return "UNBOUNDED PRECEDING";
    case WindowBoundKind::kUnboundedFollowing:
      return "UNBOUNDED FOLLOWING";
    case WindowBoundKind::kCurrentRow:
      return "CURRENT ROW";
    case WindowBoundKind::kPreceding:
      ANTB1_CHECK(bound.offset.has_value());
      return Sql(**bound.offset) + " PRECEDING";
    case WindowBoundKind::kFollowing:
      ANTB1_CHECK(bound.offset.has_value());
      return Sql(**bound.offset) + " FOLLOWING";
  }
  return {};
}

std::string WindowSql(const WindowSpec& spec) {
  if (spec.kind == WindowSpec::Kind::kNamed) {
    return Name(spec.name, spec.quoted);
  }
  std::string out;
  const auto append = [&out](const std::string& text) { out += (out.empty() ? "" : " ") + text; };
  if (spec.kind == WindowSpec::Kind::kInherited) {
    append(Name(spec.name, spec.quoted));
  }
  if (!spec.partition_by.empty()) {
    append("PARTITION BY " + List(spec.partition_by));
  }
  for (std::size_t i = 0; i < spec.order_by.size(); ++i) {
    const auto& key = spec.order_by[i];
    std::string text = Sql(*key.expr);
    if (key.direction != WindowOrder::Direction::kOmitted) {
      text += key.direction == WindowOrder::Direction::kAsc ? " ASC" : " DESC";
    }
    if (key.nulls != WindowOrder::Nulls::kOmitted) {
      text += key.nulls == WindowOrder::Nulls::kFirst ? " NULLS FIRST" : " NULLS LAST";
    }
    if (i == 0) {
      append("ORDER BY " + text);
    } else {
      out += ", " + text;
    }
  }
  if (spec.frame) {
    const auto& frame = *spec.frame;
    std::string text = "ROWS ";
    if (frame.unit == WindowFrameUnit::kRange) {
      text = "RANGE ";
    } else if (frame.unit == WindowFrameUnit::kGroups) {
      text = "GROUPS ";
    }
    text += frame.end ? "BETWEEN " + BoundSql(frame.start) + " AND " + BoundSql(*frame.end)
                      : BoundSql(frame.start);
    switch (frame.exclusion) {
      case WindowExclusion::kOmitted:
        break;
      case WindowExclusion::kCurrentRow:
        text += " EXCLUDE CURRENT ROW";
        break;
      case WindowExclusion::kGroup:
        text += " EXCLUDE GROUP";
        break;
      case WindowExclusion::kTies:
        text += " EXCLUDE TIES";
        break;
      case WindowExclusion::kNoOthers:
        text += " EXCLUDE NO OTHERS";
        break;
    }
    append(text);
  }
  return "(" + out + ")";
}

struct SqlOf {
  std::string operator()(const ColumnRef& column) const { return Column(column); }
  std::string operator()(const Literal& lit) const { return LiteralSql(lit); }
  std::string operator()(const AggregateCall& agg) const {
    std::string out = agg.kind == AggKind::kCountStar
                          ? "COUNT(*)"
                          : std::string(ToString(agg.kind)) + "(" +
                                (agg.distinct ? "DISTINCT " : "") +
                                (agg.arg.has_value() ? Sql(**agg.arg, kOr) : "") + ")";
    if (agg.filter) {
      out += " FILTER (WHERE " + Sql(**agg.filter, kOr) + ")";
    }
    return out;
  }

  std::string operator()(const WindowCall& call) const {
    std::string out = Name(call.name, call.quoted) + "(";
    if (call.quantifier != WindowQuantifier::kOmitted) {
      out += call.quantifier == WindowQuantifier::kAll ? "ALL " : "DISTINCT ";
    }
    out += (call.star ? "*" : List(call.args)) + ")";
    if (call.filter) {
      out += " FILTER (WHERE " + Sql(**call.filter) + ")";
    }
    if (call.direction != WindowDirection::kOmitted) {
      out += call.direction == WindowDirection::kFirst ? " FROM FIRST" : " FROM LAST";
    }
    if (call.null_treatment != WindowNullTreatment::kOmitted) {
      out +=
          call.null_treatment == WindowNullTreatment::kRespect ? " RESPECT NULLS" : " IGNORE NULLS";
    }
    return out + " OVER " + WindowSql(call.specification);
  }
  std::string operator()(const UnaryExpr& unary) const {
    if (unary.op == UnaryOp::kNot) {
      return "NOT " + Sql(*unary.operand, kNot);
    }
    // Always parenthesized, so that "- -a" does not read back as a comment. The parser builds no
    // negation of a number (it folds the minus into the literal), and -(5) would read back as one.
    return "-(" + Sql(*unary.operand, kOr) + ")";
  }
  std::string operator()(const BinaryExpr& binary) const {
    const int p = Precedence(binary.op);
    // Left-associative, except comparisons, which do not chain at all.
    const int left = p == kComparison ? kComparison + 1 : p;
    return Sql(*binary.left, left) + " " + std::string(ToString(binary.op)) + " " +
           Sql(*binary.right, p + 1);
  }
  std::string operator()(const LikeExpr& like) const {
    return Sql(*like.operand, kComparison + 1) + (like.negated ? " NOT LIKE " : " LIKE ") +
           Sql(*like.pattern, kComparison + 1);
  }
  std::string operator()(const InExpr& in) const {
    return Sql(*in.operand, kComparison + 1) + (in.negated ? " NOT IN (" : " IN (") +
           List(in.list) + ")";
  }
  std::string operator()(const IsNullExpr& is_null) const {
    return Sql(*is_null.operand, kComparison + 1) + (is_null.negated ? " IS NOT NULL" : " IS NULL");
  }
  std::string operator()(const DistinctFromExpr& distinct) const {
    return Sql(*distinct.left, kComparison + 1) +
           (distinct.negated ? " IS NOT DISTINCT FROM " : " IS DISTINCT FROM ") +
           Sql(*distinct.right, kComparison + 1);
  }
  std::string operator()(const BetweenExpr& between) const {
    return Sql(*between.operand, kComparison + 1) +
           (between.negated ? " NOT BETWEEN " : " BETWEEN ") + Sql(*between.low, kComparison + 1) +
           " AND " + Sql(*between.high, kComparison + 1);
  }
  std::string operator()(const FunctionCall& call) const {
    return Name(call.name, call.quoted) + "(" + List(call.args) + ")";
  }
  std::string operator()(const CaseExpr& c) const {
    std::string out = "CASE";
    if (c.operand.has_value()) {
      out += " " + Sql(**c.operand, kOr);
    }
    for (const CaseBranch& branch : c.branches) {
      out += " WHEN " + Sql(*branch.when, kOr) + " THEN " + Sql(*branch.then, kOr);
    }
    if (c.otherwise.has_value()) {
      out += " ELSE " + Sql(**c.otherwise, kOr);
    }
    return out + " END";
  }
  std::string operator()(const ExtractExpr& e) const {
    return "EXTRACT(" + e.field + " FROM " + Sql(*e.source, kOr) + ")";
  }
  // Both spellings as CAST: x::T reads back as the same node.
  std::string operator()(const CastExpr& cast) const {
    std::string type = cast.type;
    for (std::size_t i = 0; i < cast.type_params.size(); ++i) {
      type += (i == 0 ? "(" : ", ") + cast.type_params[i];
    }
    if (!cast.type_params.empty()) {
      type += ')';
    }
    return (cast.try_cast ? "TRY_CAST(" : "CAST(") + Sql(*cast.operand, kOr) + " AS " + type + ")";
  }
  // The nested query in parentheses, as a derived table's is, so it reads back as the same node.
  std::string operator()(const SubqueryExpr& s) const {
    std::string query = "(" + StatementSql(*s.query) + ")";
    if (s.kind == SubqueryExpr::Kind::kExists) {
      return "EXISTS " + query;
    }
    if (s.kind == SubqueryExpr::Kind::kIn && s.operand.has_value()) {
      return Sql(**s.operand, kComparison + 1) + (s.negated ? " NOT IN " : " IN ") + query;
    }
    return query;  // kScalar; a kIn without its operand is no node the parser builds
  }
};

std::string Sql(const Expr& expr) {
  return std::visit(SqlOf{}, static_cast<const ExprNode&>(expr));
}

// A predicate split into conjuncts; a conjunct that is itself an AND or OR is parenthesized, so it
// reads back as one conjunct. A sole conjunct other than an AND (the parser's form of a predicate
// with a top-level OR) is written bare: it reads back the way it was parsed, so its canonical form
// is no deeper than the input.
std::string Conjuncts(const std::vector<Expr>& conjuncts) {
  if (conjuncts.size() == 1) {
    const auto* binary = std::get_if<BinaryExpr>(&conjuncts.front());
    if (binary == nullptr || binary->op != BinaryOp::kAnd) {
      return Sql(conjuncts.front(), kOr);
    }
  }
  std::string out;
  for (std::size_t i = 0; i < conjuncts.size(); ++i) {
    out += (i == 0 ? "" : " AND ") + Sql(conjuncts[i], kNot);
  }
  return out;
}

// A column alias list, each name quoted: ("x", "y").
std::string ColumnList(const std::vector<std::string>& columns) {
  std::string out = "(";
  for (std::size_t i = 0; i < columns.size(); ++i) {
    out += (i == 0 ? "" : ", ") + Quote(columns[i], '"');
  }
  return out + ")";
}

// The FROM list, in a loop: each connector as ",", CROSS JOIN, INNER JOIN or LEFT JOIN, a derived
// table in parentheses, each alias quoted after AS and a column alias list right after it, each ON
// condition like a WHERE predicate. No operand is ever followed by a bare name, and a join keyword
// never by its first word only, so the text reads back as the same list.
std::string FromList(const std::vector<FromItem>& from) {
  std::string out;
  for (const FromItem& item : from) {
    if (item.connector == Connector::kComma) {
      out += ", ";
    } else if (item.connector != Connector::kFirst) {
      out += " " + std::string(ToString(item.connector)) + " ";
    }
    if (const TableRef* table = item.table()) {
      out += table->kind == TableRef::Kind::kPath ? Quote(table->name, '\'')
                                                  : Name(table->name, table->quoted);
    } else {
      out += "(" + StatementSql(*std::get<DerivedTable>(item.source).query) + ")";
    }
    if (item.alias.has_value()) {
      out += " AS " + Quote(*item.alias, '"');
      if (!item.columns.empty()) {
        out += ColumnList(item.columns);
      }
    }
    if (!item.on.empty()) {
      out += " ON " + Conjuncts(item.on);
    }
  }
  return out;
}

// A block: SELECT through HAVING.
std::string BlockSql(const SelectStatement& block) {
  static_assert(kSelectStatementFields == 21, "revisit this walk");
  static_assert(kSelectItemKinds == 2, "revisit this walk");
  std::string sql = block.distinct ? "SELECT DISTINCT " : "SELECT ";
  for (std::size_t i = 0; i < block.items.size(); ++i) {
    const SelectItem& item = block.items[i];
    if (i > 0) {
      sql += ", ";
    }
    if (const SelectStar* star = item.star()) {
      // A star takes no alias: DuckDB would give it to every column the star expands to.
      ANTB1_CHECK(!item.alias.has_value());
      sql += star->qualifier.empty() ? "*" : Name(star->qualifier, star->qualifier_quoted) + ".*";
      continue;
    }
    sql += Sql(*item.expr(), kOr);
    if (item.alias.has_value()) {
      sql += " AS " + Quote(*item.alias, '"');
    }
  }
  sql += " FROM " + FromList(block.from);
  if (!block.where.empty()) {
    sql += " WHERE " + Conjuncts(block.where);
  }
  if (!block.grouping.empty()) {
    std::string items;
    for (const GroupingElement& element : block.grouping) {
      items += (items.empty() ? "" : ", ") + Element(element);
    }
    sql += " GROUP BY " + items;
  }
  if (!block.group_by.empty()) {
    sql += " GROUP BY " + List(block.group_by);
  }
  if (!block.having.empty()) {
    sql += " HAVING " + Conjuncts(block.having);
  }
  for (std::size_t i = 0; i < block.windows.size(); ++i) {
    const auto& window = block.windows[i];
    sql += (i == 0 ? " WINDOW " : ", ") + Name(window.name, window.quoted) + " AS " +
           WindowSql(window.specification);
  }
  return sql;
}

// A query: its WITH list, each name quoted (WITH "c"("x") AS (...), "d" AS (...)), then its block,
// or a compound's branches joined by their operators, then ORDER BY, LIMIT and OFFSET, which are
// the compound's.
std::string StatementSql(const SelectStatement& stmt) {
  static_assert(kSelectStatementFields == 21, "revisit this walk");
  std::string sql;
  for (std::size_t i = 0; i < stmt.with.size(); ++i) {
    const CommonTableExpr& cte = stmt.with[i];
    sql += (i == 0 ? "WITH " : ", ") + Quote(cte.name, '"');
    if (!cte.columns.empty()) {
      sql += ColumnList(cte.columns);
    }
    sql += " AS (" + StatementSql(*cte.query) + ")";
  }
  if (!stmt.with.empty()) {
    sql += ' ';
  }
  if (stmt.set_operation.empty()) {
    sql += BlockSql(stmt);
  }
  static_assert(kSetBranchFields == 4, "revisit this walk");
  for (std::size_t i = 0; i < stmt.set_operation.size(); ++i) {
    const SetBranch& branch = stmt.set_operation[i];
    if (i > 0) {
      sql += " " + std::string(ToString(branch.op)) + (branch.all ? " ALL " : " ");
    }
    // A branch with its own WITH list, compound or tail is written in parentheses (ADR 0039).
    sql += IsNestedQuery(*branch.query) ? "(" + StatementSql(*branch.query) + ")"
                                        : BlockSql(*branch.query);
  }
  for (std::size_t i = 0; i < stmt.order_by.size(); ++i) {
    const OrderItem& item = stmt.order_by[i];
    sql += i == 0 ? " ORDER BY " : ", ";
    sql += Sql(item.expr, kOr);
    if (item.descending) {
      sql += " DESC";
    }
    if (item.nulls != NullsOrder::kDefault) {
      sql += " " + std::string(ToString(item.nulls));
    }
  }
  if (stmt.limit) {
    sql += " LIMIT " + std::to_string(*stmt.limit);
  }
  if (stmt.offset) {
    sql += " OFFSET " + std::to_string(*stmt.offset);
  }
  return sql;
}

}  // namespace

std::string ToSql(const Expr& expr) { return Sql(expr); }

std::string ToSql(const SelectStatement& stmt) { return StatementSql(stmt); }

}  // namespace antb1::sql
