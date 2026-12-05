// Seeded property tests for the parser and the unparser (deterministic on every platform: the PRNG
// is splitmix64 and no <random> distribution is used).
//   1. Parse never crashes, hangs or reports a span outside the input, for random token soups,
//      random bytes and random mutations of valid queries; whatever parses round-trips, and every
//      token of an accepted query is accounted for by the AST (no token is silently ignored), also
//      in the queries nested in it.
//   2. Every random valid AST (random expression trees, WITH lists and derived tables included)
//      round-trips: Parse(ToSql(ast)) == ast and ToSql is idempotent; a comparison written
//      literal-first normalizes like the column-first one.
//   3. Every walk of a statement (the checks of 1., Depth, equality and the unparser) reaches a
//      construct that stands only in the last of three blocks of a compound.

#include <algorithm>
#include <array>
#include <cctype>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <optional>
#include <ostream>
#include <string>
#include <string_view>
#include <tuple>
#include <utility>
#include <variant>
#include <vector>

#include <gtest/gtest.h>

#include "antb1/sql/ast.h"
#include "antb1/sql/lexer.h"
#include "antb1/sql/parser.h"
#include "antb1/sql/token.h"
#include "antb1/sql/unparse.h"

namespace antb1::sql {
namespace {

using namespace std::string_view_literals;

class Rng {
 public:
  explicit Rng(std::uint64_t seed) : state_(seed) {}

  std::uint64_t Next() {
    state_ += 0x9E3779B97F4A7C15ULL;
    std::uint64_t z = state_;
    z = (z ^ (z >> 30U)) * 0xBF58476D1CE4E5B9ULL;
    z = (z ^ (z >> 27U)) * 0x94D049BB133111EBULL;
    return z ^ (z >> 31U);
  }
  std::size_t Below(std::size_t n) { return Next() % n; }
  bool Percent(std::size_t p) { return Below(100) < p; }
  template <typename Container>
  const auto& Pick(const Container& items) {
    return items[Below(items.size())];
  }

 private:
  std::uint64_t state_;
};

constexpr std::array<std::uint64_t, 4> kSeeds = {1, 42, 20240131, 0xA17B1};

// ---- invariants -------------------------------------------------------------------------------

bool SpanInside(SourceSpan span, std::string_view sql) {
  return span.offset <= sql.size() && span.length <= sql.size() - span.offset;
}

// What an AST explains of its query's tokens.
struct Counts {
  std::size_t commas = 0;
  std::size_t and_count = 0;
  std::size_t or_count = 0;
  std::size_t comparisons = 0;  // comparison operator tokens
  std::size_t parens = 0;  // '(' of a call, an IN list, EXTRACT, a nested query or a column list
  std::size_t stars = 0;
  std::size_t minuses = 0;
  std::size_t pluses = 0;
  std::size_t slashes = 0;
  std::size_t percents = 0;
  std::size_t integer_divides = 0;
  std::size_t strings = 0;
  std::size_t numbers = 0;
  std::size_t casts = 0;  // CAST( / TRY_CAST( or '::'
  std::size_t dots = 0;   // '.' of a qualified name
  // The integer and decimal literals, whose minuses -- one before the number, or any the parser
  // folded into it through parentheses -- are counted from the tokens of their spans.
  std::vector<const Literal*> number_literals;
};

std::size_t Separators(std::size_t n) { return n == 0 ? 0U : n - 1; }

void Count(const Expr& expr, const std::string& sql, Counts& c);
void CountStatement(const SelectStatement& stmt, const std::string& sql, Counts& want);

void CountAll(const std::vector<Expr>& exprs, const std::string& sql, Counts& c) {
  c.commas += Separators(exprs.size());
  for (const Expr& e : exprs) {
    Count(e, sql, c);
  }
}

// A grouping element (ADR 0038): its expressions, and for anything but a plain expression one pair
// of parentheses and the commas between its items.
void CountElement(const GroupingElement& element, const std::string& sql, Counts& c) {
  CountAll(element.exprs, sql, c);
  c.commas += Separators(element.elements.size());
  for (const GroupingElement& child : element.elements) {
    CountElement(child, sql, c);
  }
  c.parens += element.kind == GroupingElement::Kind::kExpr ? 0U : 1U;
}

void CountWindow(const WindowSpec& spec, const std::string& sql, Counts& c) {
  c.parens += spec.kind == WindowSpec::Kind::kNamed ? 0U : 1U;
  c.commas += Separators(spec.partition_by.size()) + Separators(spec.order_by.size());
  c.and_count += spec.frame && spec.frame->end ? 1U : 0U;
  for (const Expr* child : WindowOperands(spec)) {
    Count(*child, sql, c);
  }
}

struct CountOf {
  const std::string& sql;
  Counts& c;
  void operator()(const ColumnRef& column) const { c.dots += column.qualifier.empty() ? 0U : 1U; }
  void operator()(const Literal& lit) const {
    if (lit.kind == Literal::Kind::kNull) {
      return;  // THEN NULL: a keyword, which counts nothing
    }
    const bool numeric = lit.kind == Literal::Kind::kInteger || lit.kind == Literal::Kind::kDecimal;
    if (numeric) {
      c.number_literals.push_back(&lit);
    }
    (numeric ? c.numbers : c.strings) += 1;
  }
  void operator()(const WindowCall& call) const {
    ++c.parens;
    c.stars += call.star ? 1U : 0U;
    c.commas += Separators(call.args.size());
    for (const Expr& arg : call.args) {
      Count(arg, sql, c);
    }
    if (call.filter) {
      ++c.parens;
      Count(**call.filter, sql, c);
    }
    CountWindow(call.specification, sql, c);
  }
  void operator()(const AggregateCall& agg) const {
    ++c.parens;
    c.stars += agg.kind == AggKind::kCountStar ? 1U : 0U;
    if (agg.arg.has_value()) {
      Count(**agg.arg, sql, c);
    }
    if (agg.filter) {
      ++c.parens;
      Count(**agg.filter, sql, c);
    }
  }
  void operator()(const UnaryExpr& unary) const {
    c.minuses += unary.op == UnaryOp::kNegate ? 1U : 0U;
    Count(*unary.operand, sql, c);
  }
  void operator()(const BinaryExpr& binary) const {
    switch (binary.op) {
      case BinaryOp::kAdd:
        ++c.pluses;
        break;
      case BinaryOp::kSubtract:
        ++c.minuses;
        break;
      case BinaryOp::kMultiply:
        ++c.stars;
        break;
      case BinaryOp::kDivide:
        ++c.slashes;
        break;
      case BinaryOp::kIntegerDivide:
        ++c.integer_divides;
        break;
      case BinaryOp::kModulo:
        ++c.percents;
        break;
      case BinaryOp::kAnd:
        ++c.and_count;
        break;
      case BinaryOp::kOr:
        ++c.or_count;
        break;
      default:
        ++c.comparisons;
        break;
    }
    Count(*binary.left, sql, c);
    Count(*binary.right, sql, c);
  }
  void operator()(const LikeExpr& like) const {
    Count(*like.operand, sql, c);
    Count(*like.pattern, sql, c);
  }
  void operator()(const InExpr& in) const {
    ++c.parens;
    Count(*in.operand, sql, c);
    CountAll(in.list, sql, c);
  }
  // BETWEEN's own AND is an AND token.
  void operator()(const IsNullExpr& is_null) const { Count(*is_null.operand, sql, c); }
  void operator()(const DistinctFromExpr& distinct) const {
    Count(*distinct.left, sql, c);
    Count(*distinct.right, sql, c);
  }
  void operator()(const BetweenExpr& between) const {
    ++c.and_count;
    Count(*between.operand, sql, c);
    Count(*between.low, sql, c);
    Count(*between.high, sql, c);
  }
  void operator()(const FunctionCall& call) const {
    ++c.parens;
    CountAll(call.args, sql, c);
  }
  void operator()(const CaseExpr& e) const {
    if (e.operand.has_value()) {
      Count(**e.operand, sql, c);
    }
    for (const CaseBranch& branch : e.branches) {
      Count(*branch.when, sql, c);
      Count(*branch.then, sql, c);
    }
    if (e.otherwise.has_value()) {
      Count(**e.otherwise, sql, c);
    }
  }
  void operator()(const ExtractExpr& e) const {
    ++c.parens;
    Count(*e.source, sql, c);
  }
  // The parentheses of CAST( are not counted: x::T has none. The type's parameters have theirs.
  void operator()(const CastExpr& cast) const {
    ++c.casts;
    c.numbers += cast.type_params.size();
    c.commas += Separators(cast.type_params.size());
    c.parens += cast.type_params.empty() ? 0U : 1U;
    Count(*cast.operand, sql, c);
  }
  // The parentheses of its nested query, its own [NOT] IN or EXISTS, and the query's own tokens.
  void operator()(const SubqueryExpr& s) const {
    ++c.parens;
    if (s.operand.has_value()) {
      Count(**s.operand, sql, c);
    }
    CountStatement(*s.query, sql, c);
  }
};

void Count(const Expr& expr, const std::string& sql, Counts& c) {
  std::visit(CountOf{.sql = sql, .c = c}, static_cast<const ExprNode&>(expr));
}

// What a query explains of its tokens, the queries nested in it included: the parentheses of a
// nested query and of a column alias list, the commas between CTEs and between column aliases, and
// a string alias (its last byte a quote).
void CountStatement(const SelectStatement& stmt, const std::string& sql, Counts& want) {
  static_assert(kSelectStatementFields == 21, "revisit this walk");
  static_assert(kSelectItemKinds == 2, "revisit this walk");
  for (const SetBranch& branch : stmt.set_operation) {
    want.parens += IsNestedQuery(*branch.query) ? 1U : 0U;  // a nested branch's own (ADR 0039)
    CountStatement(*branch.query, sql, want);
  }
  want.commas += Separators(stmt.windows.size());
  for (const auto& window : stmt.windows) {
    CountWindow(window.specification, sql, want);
  }
  want.numbers += (stmt.limit.has_value() ? 1U : 0U) + (stmt.offset.has_value() ? 1U : 0U);
  want.commas += Separators(stmt.items.size()) + Separators(stmt.order_by.size()) +
                 Separators(stmt.with.size());
  want.and_count += Separators(stmt.where.size()) + Separators(stmt.having.size());
  for (const CommonTableExpr& cte : stmt.with) {
    want.parens += cte.columns.empty() ? 1U : 2U;
    want.commas += Separators(cte.columns.size());
    CountStatement(*cte.query, sql, want);
  }
  for (const SelectItem& item : stmt.items) {
    if (const SelectStar* star = item.star()) {  // `*`, or a qualifier, '.' and `*`
      ++want.stars;
      want.dots += star->qualifier.empty() ? 0U : 1U;
      continue;
    }
    Count(*item.expr(), sql, want);
  }
  for (const FromItem& item : stmt.from) {
    if (const TableRef* table = item.table()) {
      want.strings += table->kind == TableRef::Kind::kPath ? 1U : 0U;
    } else {
      ++want.parens;
      CountStatement(*std::get<DerivedTable>(item.source).query, sql, want);
    }
    want.strings += item.alias.has_value() && item.alias_span.length > 0 &&
                            sql[item.alias_span.offset + item.alias_span.length - 1] == '\''
                        ? 1U
                        : 0U;
    want.parens += item.columns.empty() ? 0U : 1U;
    want.commas += Separators(item.columns.size());
    want.commas += item.connector == Connector::kComma ? 1U : 0U;
    want.and_count += Separators(item.on.size());
    for (const Expr& e : item.on) {
      Count(e, sql, want);
    }
  }
  for (const Expr& e : stmt.where) {
    Count(e, sql, want);
  }
  CountAll(stmt.group_by, sql, want);
  want.commas += Separators(stmt.grouping.size());
  for (const GroupingElement& element : stmt.grouping) {
    CountElement(element, sql, want);
  }
  for (const Expr& e : stmt.having) {
    Count(e, sql, want);
  }
  for (const OrderItem& item : stmt.order_by) {
    Count(item.expr, sql, want);
  }
}

// Whether `inner` lies within `outer`.
bool Within(SourceSpan inner, SourceSpan outer) {
  return inner.offset >= outer.offset && inner.offset + inner.length <= outer.offset + outer.length;
}

// Token counts of an accepted query must match what its AST explains; a token the parser skipped
// (a silent misparse such as an operator read as an alias) breaks one of the equalities.
// Parentheses that only group are not in the AST: they come in pairs, on top of the explained ones.
void CheckTokensAccountedFor(const std::string& sql, const SelectStatement& stmt) {
  auto tokens = Tokenize(sql);
  ASSERT_TRUE(tokens.has_value()) << testing::PrintToString(sql);
  Counts seen;
  std::size_t left_parens = 0;
  std::size_t right_parens = 0;
  for (std::size_t i = 0; i < tokens->size(); ++i) {
    const Token& token = (*tokens)[i];
    switch (token.kind) {
      case TokenKind::kIdentifier:
        seen.and_count += token.IsKeyword("AND") ? 1U : 0U;
        seen.or_count += token.IsKeyword("OR") ? 1U : 0U;
        // A name followed by '(' is a call or a cast.
        seen.casts += (token.IsKeyword("CAST") || token.IsKeyword("TRY_CAST")) &&
                              i + 1 < tokens->size() &&
                              (*tokens)[i + 1].kind == TokenKind::kLeftParen
                          ? 1U
                          : 0U;
        break;
      case TokenKind::kDoubleColon:
        ++seen.casts;
        break;
      case TokenKind::kDot:
        ++seen.dots;
        break;
      case TokenKind::kQuotedIdentifier:
      case TokenKind::kSemicolon:
      case TokenKind::kEnd:
        break;
      case TokenKind::kComma:
        // DuckDB 2.0 accepts a trailing comma between the WITH list and SELECT.
        if (i + 1 < tokens->size() && (*tokens)[i + 1].IsKeyword("SELECT")) {
          break;
        }
        ++seen.commas;
        break;
      case TokenKind::kEqual:
      case TokenKind::kNotEqual:
      case TokenKind::kLess:
      case TokenKind::kLessEqual:
      case TokenKind::kGreater:
      case TokenKind::kGreaterEqual:
        ++seen.comparisons;
        break;
      case TokenKind::kLeftParen:
        ++left_parens;
        break;
      case TokenKind::kRightParen:
        ++right_parens;
        break;
      case TokenKind::kStar:
        ++seen.stars;
        break;
      case TokenKind::kMinus:
        ++seen.minuses;
        break;
      case TokenKind::kPlus:
        ++seen.pluses;
        break;
      case TokenKind::kSlash:
        ++seen.slashes;
        break;
      case TokenKind::kPercent:
        ++seen.percents;
        break;
      case TokenKind::kOperator:
        ASSERT_EQ(token.text, "//")
            << "token " << token.text << " in accepted query " << testing::PrintToString(sql);
        ++seen.integer_divides;
        break;
      case TokenKind::kString:
        ++seen.strings;
        break;
      case TokenKind::kInteger:
      case TokenKind::kDecimal:
        ++seen.numbers;
        break;
      default:
        FAIL() << "token " << ToString(token.kind) << " in accepted query "
               << testing::PrintToString(sql);
    }
  }
  Counts want;
  CountStatement(stmt, sql, want);
  const std::string context = testing::PrintToString(sql);
  // A number's minuses are the '-' tokens of its span, before the number, among only '(': as many
  // as flip it to its sign.
  for (const Literal* number : want.number_literals) {
    std::vector<const Token*> inside;
    for (const Token& token : *tokens) {
      if (token.kind != TokenKind::kEnd && Within(token.span, number->span)) {
        inside.push_back(&token);
      }
    }
    ASSERT_FALSE(inside.empty()) << context;
    const Token& digits = *inside.back();
    ASSERT_TRUE(digits.kind == TokenKind::kInteger || digits.kind == TokenKind::kDecimal)
        << context;
    EXPECT_EQ(digits.text, number->text) << context;
    std::size_t minuses = 0;
    for (std::size_t i = 0; i + 1 < inside.size(); ++i) {
      ASSERT_TRUE(inside[i]->kind == TokenKind::kMinus || inside[i]->kind == TokenKind::kLeftParen)
          << context;
      minuses += inside[i]->kind == TokenKind::kMinus ? 1U : 0U;
    }
    EXPECT_EQ(minuses % 2 == 1, number->negative) << context;
    want.minuses += minuses;
  }
  EXPECT_EQ(seen.commas, want.commas) << context;
  EXPECT_EQ(seen.and_count, want.and_count) << context;
  EXPECT_EQ(seen.or_count, want.or_count) << context;
  EXPECT_EQ(seen.comparisons, want.comparisons) << context;
  EXPECT_EQ(left_parens, right_parens) << context;
  EXPECT_GE(left_parens, want.parens) << context;
  EXPECT_EQ(seen.stars, want.stars) << context;
  EXPECT_EQ(seen.minuses, want.minuses) << context;
  EXPECT_EQ(seen.pluses, want.pluses) << context;
  EXPECT_EQ(seen.slashes, want.slashes) << context;
  EXPECT_EQ(seen.percents, want.percents) << context;
  EXPECT_EQ(seen.integer_divides, want.integer_divides) << context;
  EXPECT_EQ(seen.strings, want.strings) << context;
  EXPECT_EQ(seen.numbers, want.numbers) << context;
  EXPECT_EQ(seen.casts, want.casts) << context;
  EXPECT_EQ(seen.dots, want.dots) << context;
}

// Every span of the expression lies inside the query. A column's span runs from its qualifier (when
// it has one) to its name.
void CheckSpans(const Expr& expr, const std::string& sql) {
  ASSERT_TRUE(SpanInside(expr.span(), sql)) << testing::PrintToString(sql);
  if (const auto* column = std::get_if<ColumnRef>(&expr)) {
    const std::string text = sql.substr(column->span.offset, column->span.length);
    if (!column->quoted) {
      ASSERT_TRUE(text.ends_with(column->name)) << text;
    }
    if (column->qualifier.empty() && !column->quoted) {
      ASSERT_EQ(text, column->name);
    }
    if (!column->qualifier.empty() && !column->qualifier_quoted) {
      ASSERT_TRUE(text.starts_with(column->qualifier)) << text;
    }
  }
  if (const auto* call = std::get_if<WindowCall>(&expr)) {
    ASSERT_TRUE(Within(call->over_span, call->span));
    ASSERT_TRUE(Within(call->name_span, call->span));
    ASSERT_TRUE(Within(call->specification.span, call->span));
    for (const Expr* child : WindowOperands(*call)) {
      CheckSpans(*child, sql);
    }
  }
  if (const auto* binary = std::get_if<BinaryExpr>(&expr)) {
    ASSERT_TRUE(SpanInside(binary->op_span, sql));
    CheckSpans(*binary->left, sql);
    CheckSpans(*binary->right, sql);
  } else if (const auto* unary = std::get_if<UnaryExpr>(&expr)) {
    CheckSpans(*unary->operand, sql);
  } else if (const auto* like = std::get_if<LikeExpr>(&expr)) {
    CheckSpans(*like->operand, sql);
    CheckSpans(*like->pattern, sql);
  } else if (const auto* in = std::get_if<InExpr>(&expr)) {
    CheckSpans(*in->operand, sql);
    for (const Expr& value : in->list) {
      CheckSpans(value, sql);
    }
  } else if (const auto* distinct = std::get_if<DistinctFromExpr>(&expr)) {
    ASSERT_TRUE(SpanInside(distinct->op_span, sql));
    CheckSpans(*distinct->left, sql);
    CheckSpans(*distinct->right, sql);
  } else if (const auto* between = std::get_if<BetweenExpr>(&expr)) {
    ASSERT_TRUE(SpanInside(between->op_span, sql));
    CheckSpans(*between->operand, sql);
    CheckSpans(*between->low, sql);
    CheckSpans(*between->high, sql);
  } else if (const auto* c = std::get_if<CaseExpr>(&expr)) {
    if (c->operand.has_value()) {
      CheckSpans(**c->operand, sql);
    }
    for (const CaseBranch& branch : c->branches) {
      CheckSpans(*branch.when, sql);
      CheckSpans(*branch.then, sql);
    }
    if (c->otherwise.has_value()) {
      CheckSpans(**c->otherwise, sql);
    }
  } else if (const auto* extract = std::get_if<ExtractExpr>(&expr)) {
    ASSERT_TRUE(SpanInside(extract->field_span, sql));
    CheckSpans(*extract->source, sql);
  } else if (const auto* call = std::get_if<FunctionCall>(&expr)) {
    for (const Expr& arg : call->args) {
      CheckSpans(arg, sql);
    }
  } else if (const auto* agg = std::get_if<AggregateCall>(&expr); agg != nullptr && agg->arg) {
    CheckSpans(**agg->arg, sql);
  } else if (const auto* cast = std::get_if<CastExpr>(&expr)) {
    ASSERT_TRUE(SpanInside(cast->op_span, sql));
    ASSERT_TRUE(SpanInside(cast->type_span, sql));
    std::string op = sql.substr(cast->op_span.offset, cast->op_span.length);
    std::string type = sql.substr(cast->type_span.offset, cast->type_span.length);
    for (std::string* text : {&op, &type}) {
      std::ranges::transform(*text, text->begin(),
                             [](unsigned char ch) { return static_cast<char>(std::toupper(ch)); });
    }
    if (cast->try_cast) {
      ASSERT_EQ(op, "TRY_CAST");
    } else {
      ASSERT_TRUE(op == "CAST" || op == "::") << op;
    }
    ASSERT_TRUE(type.starts_with(cast->type)) << type;
    CheckSpans(*cast->operand, sql);
  }
}

// The text of `span`, ASCII upper-cased.
std::string UpperText(const std::string& sql, SourceSpan span) {
  std::string text = sql.substr(span.offset, span.length);
  std::ranges::transform(text, text.begin(),
                         [](unsigned char ch) { return static_cast<char>(std::toupper(ch)); });
  return text;
}

// Whether `span` is a non-empty span in parentheses: its first byte '(' and its last ')'.
bool Parenthesized(const std::string& sql, SourceSpan span) {
  return span.length >= 2 && sql[span.offset] == '(' && sql[span.offset + span.length - 1] == ')';
}

// The invariants of one parsed query and of the queries nested in it (fatal gtest failures on a
// violation): its spans lie inside the input and in each other, it starts with WITH or SELECT, a
// nested query and a column alias list are in parentheses, and only a derived table with an alias
// has a column alias list.
void CheckStatement(const SelectStatement& stmt, const std::string& sql) {
  const std::string context = testing::PrintToString(sql);
  ASSERT_TRUE(SpanInside(stmt.span, sql)) << context;
  ASSERT_TRUE(SpanInside(stmt.with_span, sql)) << context;
  ASSERT_EQ(stmt.with.empty(), stmt.with_span.length == 0) << context;
  if (stmt.with.empty()) {
    ASSERT_EQ(UpperText(sql, SourceSpan{.offset = stmt.span.offset,
                                        .length = std::min<std::size_t>(6, stmt.span.length)}),
              "SELECT")
        << context;
  } else {
    ASSERT_EQ(UpperText(sql, stmt.with_span), "WITH") << context;
    ASSERT_EQ(stmt.with_span.offset, stmt.span.offset) << context;
  }
  for (const CommonTableExpr& cte : stmt.with) {
    ASSERT_TRUE(SpanInside(cte.span, sql)) << context;
    ASSERT_TRUE(Within(cte.span, stmt.span)) << context;
    ASSERT_EQ(cte.name_span.offset, cte.span.offset) << context;
    ASSERT_TRUE(Within(cte.name_span, cte.span)) << context;
    ASSERT_EQ(cte.columns.empty(), cte.columns_span.length == 0) << context;
    if (!cte.columns.empty()) {
      ASSERT_TRUE(Within(cte.columns_span, cte.span)) << context;
      ASSERT_TRUE(Parenthesized(sql, cte.columns_span)) << context;
    }
    ASSERT_EQ(sql[cte.span.offset + cte.span.length - 1], ')') << context;
    ASSERT_TRUE(Within(cte.query->span, cte.span)) << context;
    ASSERT_NO_FATAL_FAILURE(CheckStatement(*cte.query, sql));
  }
  // A compound (ADR 0036, ADR 0039) holds its branches, two or more, each in the compound's span
  // after the operator that joins it: a block, or a parenthesized query with its own WITH list,
  // compound or tail. Its own block fields are empty.
  static_assert(kSelectStatementFields == 21, "revisit this walk");
  static_assert(kSelectItemKinds == 2, "revisit this walk");
  for (const auto& window : stmt.windows) {
    ASSERT_TRUE(Within(window.span, stmt.span));
    for (const Expr* child : WindowOperands(window.specification)) {
      CheckSpans(*child, sql);
    }
  }
  ASSERT_TRUE(stmt.windows.empty() || stmt.set_operation.empty());
  ASSERT_NE(stmt.set_operation.size(), 1U) << context;
  ASSERT_EQ(stmt.from.empty(), !stmt.set_operation.empty()) << context;
  // Grouping elements and plain GROUP BY items never mix, and a compound's are its blocks'
  // (ADR 0038).
  ASSERT_TRUE(stmt.grouping.empty() || stmt.group_by.empty()) << context;
  for (const GroupingElement& element : stmt.grouping) {
    ASSERT_TRUE(Within(element.span, stmt.span)) << context;
    for (const Expr* e : GroupingExprs({element})) {
      ASSERT_TRUE(Within(e->span(), element.span)) << context;
    }
  }
  ASSERT_TRUE(stmt.grouping.empty() || stmt.set_operation.empty()) << context;
  // SELECT DISTINCT's keyword lies in its block, and a compound's DISTINCT is its blocks'.
  if (stmt.distinct) {
    ASSERT_TRUE(Within(stmt.distinct_span, stmt.span)) << context;
    ASSERT_TRUE(stmt.set_operation.empty()) << context;
  }
  for (const SetBranch& branch : stmt.set_operation) {
    const bool first = &branch == &stmt.set_operation.front();
    const SelectStatement& block = *branch.query;
    ASSERT_TRUE(Within(block.span, stmt.span)) << context;
    ASSERT_EQ(branch.op_span.length == 0, first) << context;
    if (!first) {
      ASSERT_TRUE(Within(branch.op_span, stmt.span)) << context;
      const std::string_view op = ToString(branch.op);
      ASSERT_EQ(UpperText(sql, SourceSpan{.offset = branch.op_span.offset, .length = op.size()}),
                op)
          << context;
      ASSERT_LT(branch.op_span.offset, block.span.offset) << context;
    }
    if (IsNestedQuery(block)) {
      // In parentheses: a '(' before it, after the operator.
      const std::size_t from =
          first ? stmt.span.offset : branch.op_span.offset + branch.op_span.length;
      ASSERT_GT(block.span.offset, from) << context;
      ASSERT_NE(sql.substr(from, block.span.offset - from).find('('), std::string::npos) << context;
    }
    ASSERT_NO_FATAL_FAILURE(CheckStatement(block, sql));
  }
  if (!stmt.set_operation.empty()) {
    ASSERT_TRUE(stmt.items.empty() && stmt.where.empty() && stmt.group_by.empty() &&
                stmt.having.empty())
        << context;
  }
  for (const FromItem& item : stmt.from) {
    const bool first = &item == &stmt.from.front();
    ASSERT_EQ(item.connector == Connector::kFirst, first) << context;
    ASSERT_TRUE(SpanInside(item.span, sql));
    ASSERT_TRUE(Within(item.span, stmt.span)) << context;
    if (const TableRef* table = item.table()) {
      ASSERT_TRUE(SpanInside(table->span, sql));
      ASSERT_EQ(item.span.offset, table->span.offset);
      ASSERT_TRUE(item.columns.empty()) << context;
    } else {
      const auto& derived = std::get<DerivedTable>(item.source);
      ASSERT_TRUE(SpanInside(derived.span, sql));
      ASSERT_EQ(item.span.offset, derived.span.offset);
      ASSERT_TRUE(Parenthesized(sql, derived.span)) << context;
      ASSERT_TRUE(Within(derived.query->span, derived.span)) << context;
      ASSERT_NO_FATAL_FAILURE(CheckStatement(*derived.query, sql));
    }
    ASSERT_TRUE(SpanInside(item.connector_span, sql));
    ASSERT_EQ(item.connector_span.length > 0, !first);
    ASSERT_TRUE(SpanInside(item.alias_span, sql));
    ASSERT_EQ(item.alias_span.length > 0, item.alias.has_value());
    ASSERT_TRUE(SpanInside(item.columns_span, sql));
    ASSERT_EQ(item.columns.empty(), item.columns_span.length == 0) << context;
    if (!item.columns.empty()) {
      ASSERT_TRUE(item.alias.has_value()) << context;
      ASSERT_TRUE(Parenthesized(sql, item.columns_span)) << context;
      ASSERT_EQ(item.columns_span.offset + item.columns_span.length,
                item.span.offset + item.span.length)
          << context;
    }
    const bool joined = item.connector == Connector::kInner || item.connector == Connector::kLeft ||
                        item.connector == Connector::kFull;
    ASSERT_EQ(!item.on.empty(), joined) << context;
    ASSERT_EQ(item.on_span.length > 0, joined);
    ASSERT_TRUE(SpanInside(item.on_span, sql));
    if (joined) {
      ASSERT_EQ(UpperText(sql, SourceSpan{.offset = item.on_span.offset, .length = 2}), "ON")
          << context;
    }
    for (const Expr& e : item.on) {
      ASSERT_NO_FATAL_FAILURE(CheckSpans(e, sql));
    }
  }
  for (const SelectItem& item : stmt.items) {
    ASSERT_TRUE(SpanInside(item.span, sql));
    if (const SelectStar* star = item.star()) {
      // The item is its star: from the qualifier (when there is one) to the '*', and no alias.
      ASSERT_EQ(item.span, star->span);
      ASSERT_FALSE(item.alias.has_value());
      const std::string text = sql.substr(star->span.offset, star->span.length);
      ASSERT_TRUE(text.ends_with('*')) << text;
      if (star->qualifier.empty()) {
        ASSERT_EQ(text, "*");
      } else if (!star->qualifier_quoted) {
        ASSERT_TRUE(text.starts_with(star->qualifier)) << text;
      }
      continue;
    }
    ASSERT_NO_FATAL_FAILURE(CheckSpans(*item.expr(), sql));
  }
  for (const auto* clause : {&stmt.where, &stmt.group_by, &stmt.having}) {
    for (const Expr& e : *clause) {
      ASSERT_NO_FATAL_FAILURE(CheckSpans(e, sql));
    }
  }
  for (const OrderItem& item : stmt.order_by) {
    ASSERT_TRUE(SpanInside(item.span, sql));
    ASSERT_NO_FATAL_FAILURE(CheckSpans(item.expr, sql));
  }
  ASSERT_TRUE(SpanInside(stmt.group_by_span, sql));
  ASSERT_TRUE(SpanInside(stmt.having_span, sql));
  ASSERT_TRUE(SpanInside(stmt.order_by_span, sql));
  ASSERT_TRUE(SpanInside(stmt.offset_span, sql));
}

// Checks the invariants of one Parse call (fatal gtest failures on a violation).
void CheckParse(const std::string& sql) {
  auto result = Parse(sql);
  if (!result) {
    const ParseError& error = result.error();
    ASSERT_TRUE(SpanInside(error.span, sql))
        << "span outside input for: " << testing::PrintToString(sql);
    ASSERT_FALSE(error.message.empty()) << testing::PrintToString(sql);
    if (error.kind == ParseError::Kind::kUnsupported) {
      ASSERT_TRUE(error.message.ends_with("; see docs/sql-subset.md")) << error.message;
    }
    return;
  }
  const SelectStatement& stmt = *result;
  ASSERT_NO_FATAL_FAILURE(CheckStatement(stmt, sql));
  ASSERT_LE(Depth(stmt), kMaxExpressionDepth) << testing::PrintToString(sql);
  ASSERT_NO_FATAL_FAILURE(CheckTokensAccountedFor(sql, stmt));
  const std::string canonical = ToSql(stmt);
  auto again = Parse(canonical);
  ASSERT_TRUE(again.has_value()) << testing::PrintToString(sql) << " -> "
                                 << testing::PrintToString(canonical) << ": "
                                 << again.error().message;
  ASSERT_TRUE(EqualIgnoringSpans(stmt, *again)) << testing::PrintToString(canonical);
  ASSERT_EQ(ToSql(*again), canonical);
}

// ---- random token soup ------------------------------------------------------------------------

constexpr auto kStructure = std::to_array<std::string_view>({
    "SELECT", "select", "FROM",   "WHERE", "LIMIT", "AND",  "AS",       "*",         ",",
    "(",      ")",      ";",      "COUNT", "SUM",   "AVG",  "MIN",      "MAX",       "=",
    "<>",     "!=",     "<",      "<=",    ">",     ">=",   "GROUP",    "BY",        "ORDER",
    "ASC",    "desc",   "OFFSET", "NULLS", "FIRST", "last", "DISTINCT", "UNION ALL",
});
constexpr auto kOperands = std::to_array<std::string_view>({
    "events",
    "user_id",
    "amount",
    "Region",
    "date",
    "count",
    R"("Quoted Name")",
    R"("a""b")",
    "'data/part-0.parquet'",
    "'it''s'",
    "''",
    "'2024-01-31'",
    "DATE",
    "0",
    "1",
    "42",
    "007",
    "9223372036854775807",
    "9223372036854775808",
    "1.5",
    ".5",
    "5.",
    "1e3",
    "2.5E-3",
    "-",
});
constexpr auto kOther = std::to_array<std::string_view>({
    "OR",        "NOT",         "ISNULL",    "notnull",
    "HAVING",    "JOIN",        "UNION",     "WITH",
    "LIKE",      "IN",          "BETWEEN",   "CASE",
    "WHEN",      "THEN",        "END",       "IS",
    "NULL",      "TRUE",        "FALSE",     "INTERVAL",
    "CAST",      "TIMESTAMPTZ", "EXISTS",    "ALL",
    "OVER",      "FILTER",      "INTO",      "LEFT",
    "COLLATE",   "lower",       ".",         "+",
    "/",         "%",           "::",        "||",
    "'open",     R"("open)",    "/* open",   "-- comment\n",
    "!",         "#",           "~",         "!~",
    "!=-",       "==",          "<<",        "->",
    "?",         "$1",          "{",         "0x1F",
    "1_000",     "E'x'",        "INT",       "EXCLUDE",
    "PERCENT",   "USING",       "-- c\r",    "/* /* */ */",
    "/* /* */",  "\xd0\xb8",    "\x01",      "\xff",
    "\xc3\x28",  "1e",          "12abc",     R"("")",
    ":",         "|",           "[",         "TRY_CAST",
    "PRECISION", "CROSS",       "INNER",     "OUTER",
    "ON",        "semi",        "ANTI",      "asof",
    "NATURAL",   "RIGHT",       "LATERAL",   "only",
    "PIVOT",     "TABLESAMPLE", "at",        "GLOB",
    "FULL",      "POSITIONAL",  "RECURSIVE", "MATERIALIZED",
    "VALUES",    "KEY",         "TABLE",     "INTERSECT",
    "EXCEPT",
});
constexpr auto kSeparators = std::to_array<std::string_view>(
    {" ", " ", " ", "", "\n", "\t", "/**/", "--\n", "\r", "--\r", "/*/**/*/"});

std::string_view RandomToken(Rng& rng) {
  const std::size_t bucket = rng.Below(10);
  if (bucket < 4) {
    return rng.Pick(kStructure);
  }
  if (bucket < 8) {
    return rng.Pick(kOperands);
  }
  return rng.Pick(kOther);
}

// Tokens of a query that follows the grammar (names and literals drawn from small pools).
std::vector<std::string_view> Skeleton(Rng& rng) {
  static constexpr auto kNames = std::to_array<std::string_view>(
      {"events", "user_id", "amount", "Region", "date", "count", R"("Quoted Name")", R"("a""b")"});
  static constexpr auto kAggregates =
      std::to_array<std::string_view>({"COUNT", "count", "SUM", "AVG", "MIN", "MAX"});
  static constexpr auto kOps =
      std::to_array<std::string_view>({"=", "<>", "!=", "<", "<=", ">", ">="});
  static constexpr auto kLiterals = std::to_array<std::string_view>(
      {"0", "42", "007", "1.5", ".5", "5.", "1e3", "'it''s'", "''", "'north'"});
  std::vector<std::string_view> tokens;
  // A WITH list of one or two CTEs (their names drawn so that they differ), each with a column
  // alias list or not.
  if (rng.Percent(10)) {
    static constexpr auto kCteNames =
        std::to_array<std::array<std::string_view, 2>>({{"c", "recursive"}, {"d", R"("C e")"}});
    tokens.emplace_back("WITH");
    for (std::size_t i = 0, ctes = 1 + rng.Below(2); i < ctes; ++i) {
      if (i > 0) {
        tokens.emplace_back(",");
      }
      tokens.push_back(rng.Pick(kCteNames[i]));
      if (rng.Percent(30)) {
        tokens.insert(tokens.end(), {"(", "x", ",", R"("y")", ")"});
      }
      tokens.insert(tokens.end(),
                    {"AS", "(", "SELECT", rng.Pick(kNames), "FROM", rng.Pick(kNames), ")"});
    }
  }
  tokens.emplace_back("SELECT");
  if (rng.Percent(20)) {
    tokens.emplace_back("*");
  } else {
    const std::size_t items = 1 + rng.Below(3);
    for (std::size_t i = 0; i < items; ++i) {
      if (i > 0) {
        tokens.emplace_back(",");
      }
      if (rng.Percent(50)) {
        const std::string_view agg = rng.Pick(kAggregates);
        tokens.insert(tokens.end(),
                      {agg, "(", agg.size() == 5 && rng.Percent(50) ? "*" : rng.Pick(kNames), ")"});
      } else if (rng.Percent(10)) {
        tokens.insert(tokens.end(), {"CAST", "(", rng.Pick(kNames), "AS", "DECIMAL", "(", "15", ",",
                                     "2", ")", ")"});
      } else {
        tokens.push_back(rng.Pick(kNames));
      }
      if (rng.Percent(30)) {
        if (rng.Percent(50)) {
          tokens.emplace_back("AS");
        }
        tokens.push_back(rng.Pick(kNames));
      }
    }
  }
  tokens.emplace_back("FROM");
  // One item, or a list joined by commas, CROSS JOIN, JOIN ... ON and LEFT [OUTER] JOIN ... ON.
  static constexpr auto kAliases =
      std::to_array<std::string_view>({"e", "x_", R"("A b")", "over", "'s'"});
  const std::size_t items = rng.Percent(70) ? 1 : 2 + rng.Below(3);
  for (std::size_t i = 0; i < items; ++i) {
    bool on = false;
    if (i > 0) {
      const std::size_t kind = rng.Below(5);
      if (kind == 0) {
        tokens.emplace_back(",");
      } else if (kind == 1) {
        tokens.insert(tokens.end(), {"CROSS", "JOIN"});
      } else {
        if (kind == 3) {
          tokens.emplace_back("INNER");
        } else if (kind == 4) {
          tokens.emplace_back("LEFT");
          if (rng.Percent(50)) {
            tokens.emplace_back("OUTER");
          }
        }
        tokens.emplace_back("JOIN");
        on = true;
      }
    }
    // A table, a path, or a derived table with a column alias list after its alias or not.
    const bool derived = rng.Percent(15);
    if (derived) {
      tokens.insert(tokens.end(), {"(", "SELECT", rng.Percent(50) ? "*" : rng.Pick(kNames), "FROM",
                                   rng.Pick(kNames), ")"});
    } else {
      tokens.push_back(rng.Percent(70) ? rng.Pick(kNames) : "'data/part-0.parquet'");
    }
    if (rng.Percent(30)) {
      const std::string_view alias = rng.Pick(kAliases);
      if (alias.starts_with('\'') || rng.Percent(50)) {
        tokens.emplace_back("AS");
      }
      tokens.push_back(alias);
      if (derived && rng.Percent(50)) {
        tokens.insert(tokens.end(), {"(", "x", ",", R"("Y z")", ")"});
      }
    }
    if (on) {
      tokens.emplace_back("ON");
      for (std::size_t j = 1 + rng.Below(2); j > 0; --j) {
        tokens.insert(tokens.end(), {"e", ".", rng.Pick(kNames), "=", "x_", ".", "amount"});
        if (j > 1) {
          tokens.emplace_back("AND");
        }
      }
    }
  }
  if (rng.Percent(60)) {
    const std::size_t conjuncts = 1 + rng.Below(3);
    for (std::size_t i = 0; i < conjuncts; ++i) {
      tokens.emplace_back(i == 0 ? "WHERE" : "AND");
      std::vector<std::string_view> literal;
      if (rng.Percent(20)) {
        literal = {"-", rng.Pick(kLiterals).substr(0, 2)};
      } else if (rng.Percent(15)) {
        literal = {"DATE", "'2024-01-31'"};
      } else if (rng.Percent(10)) {
        literal = rng.Percent(50) ? std::vector<std::string_view>{"CAST", "(",    "'2024-01-31'",
                                                                  "AS",   "DATE", ")"}
                                  : std::vector<std::string_view>{"'2024-01-31'", "::", "date"};
      } else if (rng.Percent(10)) {
        literal = {"TIMESTAMP", "'2024-01-31 12:34:56.5'"};
      } else {
        literal = {rng.Pick(kLiterals)};
      }
      std::vector<std::string_view> column = {rng.Pick(kNames)};
      if (rng.Percent(20)) {
        column.insert(column.begin(), {rng.Pick(kNames), "."});
      }
      const std::string_view op = rng.Pick(kOps);
      if (rng.Percent(70)) {
        tokens.insert(tokens.end(), column.begin(), column.end());
        tokens.push_back(op);
        tokens.insert(tokens.end(), literal.begin(), literal.end());
      } else {
        tokens.insert(tokens.end(), literal.begin(), literal.end());
        tokens.push_back(op);
        tokens.insert(tokens.end(), column.begin(), column.end());
      }
    }
  }
  // A compound (ADR 0036, ADR 0039): one or two more blocks after a set operator, some in
  // parentheses, before the compound's LIMIT.
  if (rng.Percent(15)) {
    for (std::size_t i = 1 + rng.Below(2); i > 0; --i) {
      static constexpr auto kSetOps =
          std::to_array<std::string_view>({"UNION", "INTERSECT", "EXCEPT", "union"});
      static constexpr auto kQuantifiers =
          std::to_array<std::string_view>({"ALL", "all", "DISTINCT", ""});
      tokens.push_back(rng.Pick(kSetOps));
      if (const std::string_view q = rng.Pick(kQuantifiers); !q.empty()) {
        tokens.push_back(q);
      }
      const bool parenthesized = rng.Percent(25);
      if (parenthesized) {
        tokens.emplace_back("(");
      }
      tokens.insert(tokens.end(),
                    {"SELECT", rng.Percent(20) ? "*" : rng.Pick(kNames), "FROM", rng.Pick(kNames)});
      if (rng.Percent(30)) {
        tokens.insert(tokens.end(), {"WHERE", rng.Pick(kNames), rng.Pick(kOps), "1"});
      }
      if (parenthesized) {
        if (rng.Percent(40)) {
          tokens.insert(tokens.end(), {"LIMIT", "3"});
        }
        tokens.emplace_back(")");
      }
    }
  }
  if (rng.Percent(40)) {
    tokens.emplace_back("LIMIT");
    tokens.emplace_back(rng.Percent(90) ? "10" : "9223372036854775808");
  }
  if (rng.Percent(30)) {
    tokens.emplace_back(";");
  }
  return tokens;
}

// A grammar-shaped query with token-level noise (70%), or plain token soup (30%).
std::string TokenSoup(Rng& rng) {
  std::vector<std::string_view> tokens;
  if (rng.Percent(70)) {
    for (const std::string_view token : Skeleton(rng)) {
      const std::size_t roll = rng.Below(100);
      if (roll < 4) {
        continue;  // drop
      }
      if (roll < 10) {
        tokens.push_back(RandomToken(rng));  // replace
        continue;
      }
      if (roll < 14) {
        tokens.push_back(RandomToken(rng));  // insert
      }
      tokens.push_back(token);
    }
  } else {
    if (rng.Percent(80)) {
      tokens.emplace_back("SELECT");
    }
    const std::size_t count = rng.Below(24);
    for (std::size_t i = 0; i < count; ++i) {
      tokens.push_back(RandomToken(rng));
    }
  }
  std::string sql;
  for (const std::string_view token : tokens) {
    sql += sql.empty() ? " " : rng.Pick(kSeparators);
    sql += token;
  }
  if (rng.Percent(5)) {
    sql += "\0"sv;
  }
  return sql;
}

TEST(ParserPropertyTest, RandomTokenSoupNeverBreaksTheParser) {
  std::size_t parsed = 0;
  for (const std::uint64_t seed : kSeeds) {
    Rng rng(seed);
    for (int i = 0; i < 2500; ++i) {
      const std::string sql = TokenSoup(rng);
      ASSERT_NO_FATAL_FAILURE(CheckParse(sql)) << "seed " << seed << " iteration " << i;
      if (Parse(sql).has_value()) {
        ++parsed;
      }
    }
  }
  EXPECT_GT(parsed, 500U);  // the generator reaches valid queries too
}

TEST(ParserPropertyTest, RandomBytesNeverBreakTheParser) {
  for (const std::uint64_t seed : kSeeds) {
    Rng rng(seed);
    for (int i = 0; i < 500; ++i) {
      std::string sql = rng.Percent(50) ? "SELECT " : "";
      const std::size_t size = rng.Below(64);
      for (std::size_t j = 0; j < size; ++j) {
        sql.push_back(static_cast<char>(rng.Below(256)));
      }
      ASSERT_NO_FATAL_FAILURE(CheckParse(sql)) << "seed " << seed << " iteration " << i;
    }
  }
}

// ---- mutations of valid queries --------------------------------------------------------------

constexpr auto kCorpus = std::to_array<std::string_view>({
    "SELECT COUNT(*) FROM events",
    "SELECT * FROM 'data/part-0.parquet' LIMIT 10",
    "SELECT user_id, SUM(amount) AS total FROM events WHERE amount > 0 AND region = 'north'",
    R"(SELECT MIN(ts), MAX(ts) FROM "Events" WHERE ts >= DATE '2024-01-01' LIMIT 5;)",
    "SELECT AVG(price) p FROM sales WHERE -1.5 < price AND 'x' <> sku",
    "select count(user_id) from events where user_id != 7 -- trailing\n",
    "SELECT CAST(amount AS DECIMAL(15, 2)) FROM sales WHERE day >= '2024-01-31'::date AND "
    "-1::INTEGER < amount",
    "SELECT -(1), - -2.5, -(-(1e3)) FROM t WHERE a > -(-(-1)) AND b IN (-(1), 2) ORDER BY -(-1)",
    "SELECT s.region, SUM(e.amount) FROM sales AS s JOIN events e ON s.id = e.sale_id AND "
    "e.amount > 0 GROUP BY s.region",
    R"(SELECT COUNT(*) FROM a, "B" b CROSS JOIN 'c.parquet' AS 'c' LEFT OUTER JOIN d ON a.k = )"
    "d.k OR d.k = 1",
    "select x.a from t x inner join u on x.a = u.b, v left join w on v.c = w.c where x.a < 3",
    "SELECT a.k, b.k FROM a FULL OUTER JOIN b ON a.k = b.k AND b.v > 1 full join c ON b.k = c.k",
    "WITH c(x) AS (SELECT a FROM t WHERE a > 1), d AS (SELECT * FROM c) SELECT x FROM d LIMIT 3",
    "SELECT s.a, COUNT(*) FROM (SELECT a, b FROM 'p.parquet' WHERE b <> 'x') AS s(a) JOIN u ON "
    "s.a = u.a GROUP BY s.a",
    // Subqueries in expressions (ADR 0022's S4b): the three forms, the parenthesized operand
    // position a comparison has to put back, and a nested query with a WITH list of its own.
    "SELECT (SELECT MAX(b) FROM u) FROM t WHERE a IN (SELECT b FROM v) AND c < (SELECT MIN(d) "
    "FROM w)",
    "SELECT a FROM t WHERE b NOT IN (WITH w AS (SELECT c FROM u) SELECT c FROM w) AND NOT EXISTS "
    "(SELECT 1 FROM v WHERE v.a = 1)",
    "SELECT 1 FROM t WHERE (a IN (SELECT b FROM u)) = c AND (a NOT IN (SELECT b FROM u)) LIKE 'x'",
    "select * from (with w as (select 1 from t) select * from w) q, (select * from (select b from "
    "u) r) z",
    // Compounds (ADR 0036): at the top with the compound's own tail, in a derived table and a CTE,
    // and with a WITH list the blocks share.
    "SELECT a FROM t UNION ALL SELECT b FROM u WHERE b > 1 UNION ALL SELECT c FROM v ORDER BY 1 "
    "LIMIT 2",
    "WITH c AS (SELECT a FROM t UNION ALL SELECT a FROM u) SELECT x FROM (SELECT a AS x FROM c "
    "UNION ALL SELECT a FROM c GROUP BY a) s WHERE x IN (SELECT b FROM w UNION ALL SELECT b FROM "
    "v)",
});

std::string Mutate(Rng& rng, std::string sql) {
  const std::size_t edits = 1 + rng.Below(4);
  for (std::size_t e = 0; e < edits; ++e) {
    const std::size_t pos = sql.empty() ? 0 : rng.Below(sql.size() + 1);
    switch (rng.Below(6)) {
      case 0:  // insert a random byte
        sql.insert(pos, 1, static_cast<char>(rng.Below(256)));
        break;
      case 1:  // delete a range
        if (!sql.empty() && pos < sql.size()) {
          sql.erase(pos, 1 + rng.Below(8));
        }
        break;
      case 2:  // insert a token
        sql.insert(pos, std::string(" ") + std::string(rng.Pick(kOther)) + " ");
        break;
      case 3:  // insert a structural token
        sql.insert(pos, std::string(" ") + std::string(rng.Pick(kStructure)) + " ");
        break;
      case 4:  // duplicate a range
        if (pos < sql.size()) {
          sql.insert(pos, sql.substr(pos, 1 + rng.Below(12)));
        }
        break;
      default:  // truncate
        sql.resize(pos);
        break;
    }
  }
  return sql;
}

TEST(ParserPropertyTest, MutatedQueriesNeverBreakTheParser) {
  for (const std::string_view sql : kCorpus) {
    ASSERT_TRUE(Parse(sql).has_value()) << sql;
  }
  std::size_t folded = 0;  // accepted queries with a minus folded into a number through '('
  for (const std::uint64_t seed : kSeeds) {
    Rng rng(seed);
    for (int i = 0; i < 2000; ++i) {
      const std::string sql = Mutate(rng, std::string(rng.Pick(kCorpus)));
      ASSERT_NO_FATAL_FAILURE(CheckParse(sql)) << "seed " << seed << " iteration " << i;
      if (const auto stmt = Parse(sql); stmt.has_value()) {
        Counts counts;
        CountStatement(*stmt, sql, counts);
        folded += std::ranges::any_of(
                      counts.number_literals,
                      [&sql](const Literal* number) {
                        return sql.substr(number->span.offset, number->span.length).contains('(');
                      })
                      ? 1U
                      : 0U;
      }
    }
  }
  EXPECT_GT(folded, 10U);  // mutations of the corpus reach minuses folded into numbers too
}

// ---- random valid ASTs -------------------------------------------------------------------------

std::string RandomBytes(Rng& rng, std::size_t max_size, bool non_empty) {
  static constexpr std::string_view kAlphabet = "aZ_09 '\"-/*;.,()\n\t";
  std::string out;
  const std::size_t size = (non_empty ? 1 : 0) + rng.Below(max_size);
  for (std::size_t i = 0; i < size; ++i) {
    out.push_back(rng.Percent(70) ? rng.Pick(kAlphabet) : static_cast<char>(rng.Below(256)));
  }
  return out;
}

// An unquoted identifier the parser accepts as a name (reserved words are rejected by retrying).
std::string RandomName(Rng& rng) {
  static constexpr auto kStems = std::to_array<std::string_view>(
      {"a", "b", "user_id", "amount", "Region", "ts", "count", "sum", "date", "x_", "_t", "e"});
  static constexpr std::string_view kTail = "abcdefghijklmnopqrstuvwxyzABCXYZ_0123456789";
  while (true) {
    std::string name(rng.Pick(kStems));
    const std::size_t tail = rng.Below(4);
    for (std::size_t i = 0; i < tail; ++i) {
      name.push_back(rng.Pick(kTail));
    }
    auto probe = Parse("SELECT x AS " + name + " FROM t");
    if (probe.has_value() && probe->items.size() == 1 &&
        probe->items[0].alias == std::optional<std::string>(name)) {
      return name;
    }
  }
}

// An unquoted name or any non-empty quoted text (the lexer makes no empty quoted identifier).
std::pair<std::string, bool> RandomNameOrQuoted(Rng& rng) {
  if (rng.Percent(30)) {
    return {RandomBytes(rng, 12, true), true};
  }
  return {RandomName(rng), false};
}

// A column, qualified by a name 20% of the time.
ColumnRef RandomColumn(Rng& rng) {
  auto [name, quoted] = RandomNameOrQuoted(rng);
  ColumnRef column{.name = std::move(name), .quoted = quoted};
  if (rng.Percent(20)) {
    std::tie(column.qualifier, column.qualifier_quoted) = RandomNameOrQuoted(rng);
  }
  return column;
}

std::string RandomDigits(Rng& rng, std::size_t max_size) {
  std::string digits;
  const std::size_t size = 1 + rng.Below(max_size);
  for (std::size_t i = 0; i < size; ++i) {
    digits.push_back(static_cast<char>('0' + rng.Below(10)));
  }
  return digits;
}

Literal RandomLiteral(Rng& rng) {
  Literal literal;
  switch (rng.Below(5)) {
    case 0:
      literal.kind = Literal::Kind::kInteger;
      literal.text = RandomDigits(rng, 25);
      literal.negative = rng.Percent(40);
      break;
    case 1: {
      literal.kind = Literal::Kind::kDecimal;
      literal.negative = rng.Percent(40);
      switch (rng.Below(4)) {
        case 0:
          literal.text = RandomDigits(rng, 6) + "." + RandomDigits(rng, 6);
          break;
        case 1:
          literal.text = "." + RandomDigits(rng, 6);
          break;
        case 2:
          literal.text = RandomDigits(rng, 6) + ".";
          break;
        default:
          literal.text = RandomDigits(rng, 3) + (rng.Percent(50) ? "e" : "E") +
                         (rng.Percent(50) ? "-" : "") + RandomDigits(rng, 3);
          break;
      }
      break;
    }
    case 2:
    case 3:
      literal.kind = Literal::Kind::kString;
      literal.text = RandomBytes(rng, 16, false);
      break;
    default:
      literal.kind = rng.Percent(50) ? Literal::Kind::kDate : Literal::Kind::kTimestamp;
      literal.text = RandomBytes(rng, 12, false);
      break;
  }
  return literal;
}

// A random expression of at most `depth` levels; aggregates only where `aggregates` allows them
// (never nested).
Expr RandomExpr(Rng& rng, std::size_t depth, bool aggregates) {
  static constexpr auto kKinds = std::to_array<AggKind>(
      {AggKind::kCountStar, AggKind::kCount, AggKind::kSum, AggKind::kAvg, AggKind::kMin,
       AggKind::kMax, AggKind::kStddevSamp, AggKind::kStddev, AggKind::kStddevPop,
       AggKind::kVarSamp, AggKind::kVariance, AggKind::kVarPop});
  static constexpr auto kBinary = std::to_array<BinaryOp>(
      {BinaryOp::kAdd, BinaryOp::kSubtract, BinaryOp::kMultiply, BinaryOp::kDivide,
       BinaryOp::kIntegerDivide, BinaryOp::kModulo, BinaryOp::kEq, BinaryOp::kNe, BinaryOp::kLt,
       BinaryOp::kLe, BinaryOp::kGt, BinaryOp::kGe, BinaryOp::kAnd, BinaryOp::kOr});
  static constexpr auto kFunctions =
      std::to_array<std::string_view>({"strlen", "regexp_replace", "f", "date_trunc", "abs"});
  const auto sub = [&](bool agg) { return Box<Expr>(RandomExpr(rng, depth - 1, agg)); };
  static constexpr auto kTypes =
      std::to_array<std::string_view>({"DATE", "INTEGER", "BIGINT", "VARCHAR", "DECIMAL", "T_1"});
  const std::size_t roll = depth == 0 ? rng.Below(2) : rng.Below(12);
  switch (roll) {
    case 0:
      return Expr(RandomColumn(rng));
    case 1:
      return Expr(RandomLiteral(rng));
    case 2: {
      if (!aggregates) {
        return Expr(RandomColumn(rng));
      }
      const AggKind kind = rng.Pick(kKinds);
      AggregateCall agg{.kind = kind, .arg = {}, .distinct = false, .span = {}};
      if (kind != AggKind::kCountStar) {
        agg.arg.emplace(rng.Percent(70) ? Expr(RandomColumn(rng))
                                        : RandomExpr(rng, depth - 1, false));
        agg.distinct = kind == AggKind::kCount && rng.Percent(30);
      }
      return Expr(std::move(agg));
    }
    case 3:
    case 4:
    case 5:
      return Expr(BinaryExpr{.op = rng.Pick(kBinary),
                             .left = sub(aggregates),
                             .right = sub(aggregates),
                             .op_span = {},
                             .span = {}});
    case 6: {
      // A minus over a number is part of the number, as the parser folds it (-(1) is the literal
      // -1); the draws keep their order.
      const UnaryOp op = rng.Percent(50) ? UnaryOp::kNegate : UnaryOp::kNot;
      Expr operand = RandomExpr(rng, depth - 1, aggregates);
      if (auto* number = std::get_if<Literal>(&operand);
          op == UnaryOp::kNegate && number != nullptr &&
          (number->kind == Literal::Kind::kInteger || number->kind == Literal::Kind::kDecimal)) {
        number->negative = !number->negative;
        return operand;
      }
      return Expr(
          UnaryExpr{.op = op, .operand = Box<Expr>(std::move(operand)), .op_span = {}, .span = {}});
    }
    case 7:
      if (rng.Percent(20)) {  // ADR 0037's OJ5b
        return Expr(DistinctFromExpr{.left = sub(aggregates),
                                     .right = sub(aggregates),
                                     .negated = rng.Percent(50),
                                     .op_span = {},
                                     .span = {}});
      }
      if (rng.Percent(30)) {
        return Expr(BetweenExpr{.operand = sub(aggregates),
                                .low = sub(aggregates),
                                .high = sub(aggregates),
                                .negated = rng.Percent(40),
                                .op_span = {},
                                .span = {}});
      }
      return Expr(LikeExpr{.operand = sub(aggregates),
                           .pattern = sub(aggregates),
                           .negated = rng.Percent(40),
                           .op_span = {},
                           .span = {}});
    case 8: {
      InExpr in{.operand = sub(aggregates),
                .list = {},
                .negated = rng.Percent(40),
                .op_span = {},
                .span = {}};
      for (std::size_t n = 1 + rng.Below(3); n > 0; --n) {
        in.list.push_back(RandomExpr(rng, depth - 1, aggregates));
      }
      return Expr(std::move(in));
    }
    case 10: {
      CastExpr cast{.operand = sub(aggregates),
                    .type = std::string(rng.Pick(kTypes)),
                    .type_params = {},
                    .try_cast = rng.Percent(20),
                    .op_span = {},
                    .type_span = {},
                    .span = {}};
      for (std::size_t n = rng.Below(3); n > 0; --n) {
        cast.type_params.push_back(RandomDigits(rng, 3));
      }
      return Expr(std::move(cast));
    }
    case 9: {
      FunctionCall call{.name = std::string(rng.Pick(kFunctions)),
                        .quoted = rng.Percent(20),
                        .args = {},
                        .name_span = {},
                        .span = {}};
      for (std::size_t n = rng.Below(4); n > 0; --n) {
        call.args.push_back(RandomExpr(rng, depth - 1, aggregates));
      }
      return Expr(std::move(call));
    }
    default: {
      if (rng.Percent(30)) {
        return Expr(ExtractExpr{.field = rng.Percent(50) ? "minute" : "YEAR",
                                .source = sub(aggregates),
                                .field_span = {},
                                .span = {}});
      }
      CaseExpr c{.operand = {}, .branches = {}, .otherwise = {}, .span = {}};
      if (rng.Percent(30)) {
        c.operand.emplace(RandomExpr(rng, depth - 1, aggregates));
      }
      for (std::size_t n = 1 + rng.Below(2); n > 0; --n) {
        // THEN NULL (ADR 0037's NL2), a whole value, the only place a NULL literal parses.
        c.branches.push_back(CaseBranch{
            .when = sub(aggregates),
            .then = rng.Percent(10) ? Box<Expr>(Expr(Literal{.kind = Literal::Kind::kNull}))
                                    : sub(aggregates)});
      }
      if (rng.Percent(50)) {
        c.otherwise.emplace(RandomExpr(rng, depth - 1, aggregates));
      }
      return Expr(std::move(c));
    }
  }
}

// A predicate: conjuncts, mostly simple comparisons.
std::vector<Expr> RandomPredicate(Rng& rng, bool aggregates) {
  static constexpr auto kOps =
      std::to_array<CompareOp>({CompareOp::kEq, CompareOp::kNe, CompareOp::kLt, CompareOp::kLe,
                                CompareOp::kGt, CompareOp::kGe});
  std::vector<Expr> out;
  for (std::size_t n = 1 + rng.Below(4); n > 0; --n) {
    if (rng.Percent(60)) {
      out.push_back(ToExpr(Comparison{.column = RandomColumn(rng),
                                      .op = rng.Pick(kOps),
                                      .literal = RandomLiteral(rng),
                                      .list = {},
                                      .span = {}}));
    } else {
      out.push_back(RandomExpr(rng, 3, aggregates));
    }
  }
  return out;
}

std::string AsciiUpper(std::string text) {
  for (char& c : text) {
    if (c >= 'a' && c <= 'z') {
      c = static_cast<char>(c - 'a' + 'A');
    }
  }
  return text;
}

// 1 to 3 quoted names of a column alias list.
std::vector<std::string> RandomColumnAliases(Rng& rng) {
  std::vector<std::string> columns;
  for (std::size_t n = 1 + rng.Below(3); n > 0; --n) {
    columns.push_back(RandomBytes(rng, 8, true));
  }
  return columns;
}

// A random statement whose queries nest at most `blocks` levels deep: a WITH list (names that
// differ ASCII case-insensitively, as the parser demands) and derived tables.
// A grouping element (ADR 0038) as the parser builds one: in ROLLUP and CUBE only expressions and
// composites, anywhere else any element, nested GROUPING SETS included, `depth` levels at most.
GroupingElement RandomElement(Rng& rng, std::size_t depth, bool in_rollup) {
  using Kind = GroupingElement::Kind;
  GroupingElement element;
  const std::size_t pick = depth == 0 ? 0 : rng.Below(in_rollup ? 2 : 6);
  const auto exprs = [&](std::size_t n) {
    for (; n > 0; --n) {
      element.exprs.push_back(RandomExpr(rng, 2, false));
    }
  };
  switch (pick) {
    case 0:
      element.kind = Kind::kExpr;
      exprs(1);
      break;
    case 1:
      element.kind = Kind::kRow;
      exprs(2 + rng.Below(2));
      break;
    case 2:
      element.kind = Kind::kEmpty;
      break;
    default:
      element.kind = std::array{Kind::kRollup, Kind::kCube, Kind::kSets}.at(pick - 3);
      for (std::size_t n = 1 + rng.Below(3); n > 0; --n) {
        element.elements.push_back(RandomElement(rng, depth - 1, element.kind != Kind::kSets));
      }
      break;
  }
  return element;
}

SelectStatement RandomStatement(Rng& rng, std::size_t blocks = 2) {
  static constexpr auto kNulls =
      std::to_array<NullsOrder>({NullsOrder::kDefault, NullsOrder::kFirst, NullsOrder::kLast});
  SelectStatement stmt;
  if (blocks > 0 && rng.Percent(15)) {
    std::vector<std::string> names;  // upper-cased
    for (std::size_t n = 1 + rng.Below(3); n > 0; --n) {
      std::string name = RandomBytes(rng, 10, true);
      while (std::ranges::find(names, AsciiUpper(name)) != names.end()) {
        name = RandomBytes(rng, 10, true);
      }
      names.push_back(AsciiUpper(name));
      CommonTableExpr cte{.name = std::move(name),
                          .columns = {},
                          .query = Box<SelectStatement>(RandomStatement(rng, blocks - 1)),
                          .name_span = {},
                          .columns_span = {},
                          .span = {}};
      if (rng.Percent(40)) {
        cte.columns = RandomColumnAliases(rng);
      }
      stmt.with.push_back(std::move(cte));
    }
  }
  if (rng.Percent(15)) {
    stmt.items.push_back(SelectItem{.value = SelectStar{}, .alias = {}, .span = {}});
  } else {
    const std::size_t items = 1 + rng.Below(5);
    for (std::size_t i = 0; i < items; ++i) {
      if (rng.Percent(10)) {  // a star among the items, qualified half the time
        SelectStar star;
        if (rng.Percent(50)) {
          std::tie(star.qualifier, star.qualifier_quoted) = RandomNameOrQuoted(rng);
        }
        stmt.items.push_back(SelectItem{.value = std::move(star), .alias = {}, .span = {}});
        continue;
      }
      SelectItem item{.value = RandomExpr(rng, 3, true), .alias = {}, .span = {}};
      if (rng.Percent(35)) {
        item.alias = RandomBytes(rng, 10, true);
      }
      stmt.items.push_back(std::move(item));
    }
  }
  // 1 to 4 FROM items, each a name, a quoted name, a path or a derived table, joined by random
  // connectors, with random aliases (a derived table's with a column alias list or not) and ON
  // predicates.
  static constexpr auto kConnectors =
      std::to_array<Connector>({Connector::kComma, Connector::kCross, Connector::kInner,
                                Connector::kLeft, Connector::kFull});
  const std::size_t items = 1 + rng.Below(4);
  for (std::size_t i = 0; i < items; ++i) {
    FromItem item;
    item.connector = i == 0 ? Connector::kFirst : rng.Pick(kConnectors);
    switch (blocks > 0 && rng.Percent(15) ? 3 : rng.Below(3)) {
      case 0:
        item.source =
            TableRef{.kind = TableRef::Kind::kName, .name = RandomName(rng), .quoted = false};
        break;
      case 1:
        item.source = TableRef{
            .kind = TableRef::Kind::kName, .name = RandomBytes(rng, 12, true), .quoted = true};
        break;
      case 2:
        item.source = TableRef{.kind = TableRef::Kind::kPath, .name = RandomBytes(rng, 20, false)};
        break;
      default:
        item.source = DerivedTable{.query = Box<SelectStatement>(RandomStatement(rng, blocks - 1)),
                                   .span = {}};
        break;
    }
    if (rng.Percent(30)) {
      item.alias = RandomBytes(rng, 10, true);
      if (item.table() == nullptr && rng.Percent(50)) {
        item.columns = RandomColumnAliases(rng);
      }
    }
    if (item.connector == Connector::kInner || item.connector == Connector::kLeft ||
        item.connector == Connector::kFull) {
      item.on = RandomPredicate(rng, false);
    }
    stmt.from.push_back(std::move(item));
  }
  if (rng.Percent(60)) {
    stmt.where = RandomPredicate(rng, false);
  }
  if (rng.Percent(35)) {
    for (std::size_t n = 1 + rng.Below(3); n > 0; --n) {
      stmt.group_by.push_back(RandomExpr(rng, 2, false));
    }
  }
  // Grouping sets (ADR 0038) instead of a plain list now and then: a list in which some element is
  // grouping-set syntax, as the parser keeps it.
  if (stmt.group_by.empty() && rng.Percent(20)) {
    for (std::size_t n = 1 + rng.Below(3); n > 0; --n) {
      stmt.grouping.push_back(RandomElement(rng, 2, false));
    }
    if (std::ranges::all_of(stmt.grouping, [](const GroupingElement& e) {
          return e.kind == GroupingElement::Kind::kExpr;
        })) {
      stmt.grouping.push_back(GroupingElement{.kind = GroupingElement::Kind::kEmpty});
    }
  }
  if (rng.Percent(25)) {
    stmt.having = RandomPredicate(rng, true);
  }
  if (rng.Percent(35)) {
    for (std::size_t n = 1 + rng.Below(3); n > 0; --n) {
      stmt.order_by.push_back(OrderItem{.expr = RandomExpr(rng, 2, true),
                                        .descending = rng.Percent(50),
                                        .nulls = rng.Pick(kNulls),
                                        .span = {}});
    }
  }
  if (rng.Percent(20)) {
    stmt.offset = static_cast<std::int64_t>(rng.Below(1000));
  }
  if (rng.Percent(50)) {
    switch (rng.Below(4)) {
      case 0:
        stmt.limit = 0;
        break;
      case 1:
        stmt.limit = std::numeric_limits<std::int64_t>::max();
        break;
      case 2:
        stmt.limit = static_cast<std::int64_t>(rng.Below(1000));
        break;
      default:
        stmt.limit = static_cast<std::int64_t>(rng.Next() >> 1U);
        break;
    }
  }
  // SELECT DISTINCT (ADR 0037's AG3), for a block (a compound's DISTINCT is its blocks').
  stmt.distinct = stmt.set_operation.empty() && rng.Percent(20);
  // Now and then a compound (ADR 0036, ADR 0039): the block becomes its first branch, which keeps
  // the WITH list and the tail, and one or two more follow under random operators, each a random
  // query -- in parentheses when it has a WITH list, a compound or a tail of its own.
  if (blocks > 0 && rng.Percent(15)) {
    static_assert(kSelectStatementFields == 21, "revisit this walk");
    static constexpr auto kOps =
        std::to_array<SetOp>({SetOp::kUnion, SetOp::kIntersect, SetOp::kExcept});
    SelectStatement first;
    first.distinct = std::exchange(stmt.distinct, false);
    first.items = std::exchange(stmt.items, {});
    first.from = std::exchange(stmt.from, {});
    first.where = std::exchange(stmt.where, {});
    first.group_by = std::exchange(stmt.group_by, {});
    first.grouping = std::exchange(stmt.grouping, {});
    first.having = std::exchange(stmt.having, {});
    first.windows = std::exchange(stmt.windows, {});
    stmt.set_operation.push_back(SetBranch{.query = Box<SelectStatement>(std::move(first))});
    for (std::size_t n = 1 + rng.Below(2); n > 0; --n) {
      stmt.set_operation.push_back(
          SetBranch{.query = Box<SelectStatement>(RandomStatement(rng, blocks - 1)),
                    .op = rng.Pick(kOps),
                    .all = rng.Percent(50)});
    }
  }
  return stmt;
}

// Each seed is a separate CTest case so the full round-trip corpus fits the per-test timeout
// under sanitizers, including slower runners. Keep the streams and their iteration counts intact.
constexpr int kValidAstIterations = 300;
class SeededParserPropertyTest : public testing::TestWithParam<std::uint64_t> {};

TEST_P(SeededParserPropertyTest, RandomValidAstsRoundTrip) {
  const std::uint64_t seed = GetParam();
  Rng rng(seed);
  for (int i = 0; i < kValidAstIterations; ++i) {
    const SelectStatement stmt = RandomStatement(rng);
    const std::string sql = ToSql(stmt);
    auto parsed = Parse(sql);
    ASSERT_TRUE(parsed.has_value())
        << "seed " << seed << " iteration " << i << ": " << testing::PrintToString(sql) << ": "
        << parsed.error().message;
    ASSERT_TRUE(EqualIgnoringSpans(stmt, *parsed)) << testing::PrintToString(sql);
    ASSERT_EQ(ToSql(*parsed), sql);
    ASSERT_NO_FATAL_FAILURE(CheckParse(sql));
  }
}

INSTANTIATE_TEST_SUITE_P(Seeds, SeededParserPropertyTest, testing::ValuesIn(kSeeds),
                         [](const testing::TestParamInfo<std::uint64_t>& param_info) {
                           return "Seed" + std::to_string(param_info.param);
                         });

// Check the original aggregate coverage floors across all seeds, independently of round trips.
TEST(ParserPropertyTest, RandomValidAstsCoverNestedQueries) {
  std::size_t with_lists = 0;
  std::size_t derived_tables = 0;
  std::size_t column_lists = 0;
  std::size_t compounds = 0;
  std::size_t nested_branches = 0;
  for (const std::uint64_t seed : kSeeds) {
    Rng rng(seed);
    for (int i = 0; i < kValidAstIterations; ++i) {
      const SelectStatement stmt = RandomStatement(rng);
      with_lists += stmt.with.empty() ? 0U : 1U;
      compounds += stmt.set_operation.empty() ? 0U : 1U;
      for (const SetBranch& branch : stmt.set_operation) {
        nested_branches += IsNestedQuery(*branch.query) ? 1U : 0U;
      }
      for (const FromItem& item : stmt.from) {
        derived_tables += item.table() == nullptr ? 1U : 0U;
        column_lists += item.columns.empty() ? 0U : 1U;
      }
    }
  }
  // The generator reaches the nested queries: at the top level about 15% of the statements have
  // a WITH list and of the items are derived tables.
  EXPECT_GT(with_lists, 100U);
  EXPECT_GT(derived_tables, 150U);
  EXPECT_GT(column_lists, 20U);
  // And the compounds (ADR 0039), some of whose branches are parenthesized queries.
  EXPECT_GT(compounds, 100U);
  EXPECT_GT(nested_branches, 30U);
}

// A comparison written literal-first has the normalized form of the column-first one.
TEST(ParserPropertyTest, LiteralFirstComparisonsNormalize) {
  static constexpr auto kOps =
      std::to_array<CompareOp>({CompareOp::kEq, CompareOp::kNe, CompareOp::kLt, CompareOp::kLe,
                                CompareOp::kGt, CompareOp::kGe});
  static constexpr auto kMirror =
      std::to_array<std::string_view>({"=", "<>", ">", ">=", "<", "<="});
  for (const std::uint64_t seed : kSeeds) {
    Rng rng(seed);
    for (int i = 0; i < 300; ++i) {
      const std::size_t op = rng.Below(kOps.size());
      const Comparison cmp{.column = RandomColumn(rng),
                           .op = kOps[op],
                           .literal = RandomLiteral(rng),
                           .list = {},
                           .span = {}};
      const Expr expr = ToExpr(cmp);
      const auto& binary = std::get<BinaryExpr>(expr);
      const std::string flipped = "SELECT * FROM t WHERE " + ToSql(*binary.right) + " " +
                                  std::string(kMirror[op]) + " " + ToSql(*binary.left);
      auto parsed = Parse(flipped);
      ASSERT_TRUE(parsed.has_value()) << testing::PrintToString(flipped);
      ASSERT_EQ(parsed->where.size(), 1U);
      const auto normalized = AsComparison(parsed->where[0]);
      ASSERT_TRUE(normalized.has_value()) << testing::PrintToString(flipped);
      EXPECT_TRUE(EqualIgnoringSpans(ToExpr(normalized.value_or(Comparison{})), ToExpr(cmp)))
          << testing::PrintToString(flipped);
    }
  }
}

// ---- the last block of a compound -------------------------------------------------------------

// One construct that stands only in the last of three blocks of a compound (ADR 0036), where a walk
// that skipped the blocks, or stopped before the last, would miss it. Wherever it can be (not '*'),
// the construct is the deepest part of its block, so the exact depth shows that Depth reached it.
struct LastBlockCase {
  std::string_view name;
  std::string_view block;    // the third block
  std::string_view changed;  // the third block with only the construct changed
  std::size_t depth;         // Depth of the compound

  friend void PrintTo(const LastBlockCase& c, std::ostream* os) { *os << c.block; }
};

// The compound of two plain blocks and `last`.
std::string ThreeBlocks(std::string_view last) {
  return "SELECT a FROM t UNION ALL SELECT a FROM t UNION ALL " + std::string(last);
}

class CompoundWalkTest : public ::testing::TestWithParam<LastBlockCase> {};

// A last branch in parentheses (ADR 0039), with a WITH list and a tail of its own: a walk reaches
// its constructs through the branch, and the parentheses come back in the canonical form.
TEST(ParserPropertyTest, WalksReachANestedLastBranch) {
  const std::string sql =
      ThreeBlocks("(WITH c AS (SELECT f(f(f(a))) AS a FROM t) SELECT a FROM c ORDER BY a LIMIT 2)");
  auto stmt = Parse(sql);
  ASSERT_TRUE(stmt.has_value()) << sql << ": " << stmt.error().message;
  ASSERT_EQ(stmt->set_operation.size(), 3U) << sql;
  EXPECT_TRUE(IsNestedQuery(*stmt->set_operation[2].query));
  ASSERT_NO_FATAL_FAILURE(CheckParse(sql));
  EXPECT_EQ(Depth(*stmt), 6U) << "f(f(f(a))) in the CTE of the last branch";
  auto changed = Parse(ThreeBlocks(
      "(WITH c AS (SELECT f(f(f(b))) AS a FROM t) SELECT a FROM c ORDER BY a LIMIT 2)"));
  ASSERT_TRUE(changed.has_value());
  EXPECT_FALSE(EqualIgnoringSpans(*stmt, *changed));
  auto again = Parse(ToSql(*stmt));
  ASSERT_TRUE(again.has_value()) << ToSql(*stmt);
  EXPECT_TRUE(EqualIgnoringSpans(*stmt, *again)) << ToSql(*stmt);
}

TEST_P(CompoundWalkTest, WalksReachTheLastOfThreeBlocks) {
  const LastBlockCase& c = GetParam();
  const std::string sql = ThreeBlocks(c.block);
  auto stmt = Parse(sql);
  ASSERT_TRUE(stmt.has_value()) << sql << ": " << stmt.error().message;
  ASSERT_EQ(stmt->set_operation.size(), 3U) << sql;
  const SourceSpan last = stmt->set_operation[2].query->span;
  EXPECT_EQ(sql.substr(last.offset, last.length), c.block);
  // The invariants and the token count of the compound and of every block, the depth limit, and
  // the round trip: Parse(ToSql) is the same statement, and ToSql is idempotent.
  ASSERT_NO_FATAL_FAILURE(CheckParse(sql));
  EXPECT_EQ(Depth(*stmt), c.depth) << sql;
  // Equality reads the last block: the construct changed there makes another statement, and a
  // respelling (keywords in lower case, a newline for each space) is the same one, with the same
  // canonical form.
  auto changed = Parse(ThreeBlocks(c.changed));
  ASSERT_TRUE(changed.has_value()) << c.changed << ": " << changed.error().message;
  EXPECT_FALSE(EqualIgnoringSpans(*stmt, *changed)) << c.changed;
  std::string respelled = sql;
  std::ranges::transform(respelled, respelled.begin(), [](unsigned char ch) {
    return ch == ' ' ? '\n' : static_cast<char>(std::tolower(ch));
  });
  auto again = Parse(respelled);
  ASSERT_TRUE(again.has_value()) << testing::PrintToString(respelled) << ": "
                                 << again.error().message;
  EXPECT_TRUE(EqualIgnoringSpans(*stmt, *again)) << testing::PrintToString(respelled);
  EXPECT_EQ(ToSql(*again), ToSql(*stmt));
}

// A compound is one level over its deepest block (SELECT a: 1, so 2 at least), and a nested query
// one level below the FROM item or the subquery that holds it: a < (SELECT MAX(b) FROM u) is 4.
INSTANTIATE_TEST_SUITE_P(
    UnionAllLastBlock, CompoundWalkTest,
    ::testing::Values(
        LastBlockCase{"DeepSelectExpression", "SELECT f(f(f(f(f(a))))) FROM t",
                      "SELECT f(f(f(f(f(b))))) FROM t", 7},
        LastBlockCase{"Star", "SELECT * FROM t", "SELECT a FROM t", 2},
        LastBlockCase{"DerivedTableWithColumnAliases", "SELECT x FROM (SELECT a FROM t) AS s(x)",
                      "SELECT x FROM (SELECT a FROM t) AS s(y)", 3},
        LastBlockCase{"JoinOn", "SELECT a FROM t JOIN u ON t.k = u.k",
                      "SELECT a FROM t JOIN u ON t.k = u.j", 3},
        LastBlockCase{"Where", "SELECT a FROM t WHERE a > 1", "SELECT a FROM t WHERE a > 2", 3},
        LastBlockCase{"GroupBy", "SELECT a FROM t GROUP BY a, b + 1",
                      "SELECT a FROM t GROUP BY a, b + 2", 3},
        LastBlockCase{"Having", "SELECT a FROM t GROUP BY a HAVING SUM(b) > 1",
                      "SELECT a FROM t GROUP BY a HAVING SUM(b) > 2", 4},
        LastBlockCase{"InSubquery", "SELECT a FROM t WHERE a IN (SELECT b FROM u WHERE b > 1)",
                      "SELECT a FROM t WHERE a IN (SELECT b FROM u WHERE b > 2)", 4},
        LastBlockCase{"ExistsSubquery",
                      "SELECT a FROM t WHERE EXISTS (SELECT b FROM u WHERE b > 1)",
                      "SELECT a FROM t WHERE EXISTS (SELECT b FROM u WHERE b > 2)", 4},
        LastBlockCase{"ScalarSubquery", "SELECT a FROM t WHERE a < (SELECT MAX(b) FROM u)",
                      "SELECT a FROM t WHERE a < (SELECT MIN(b) FROM u)", 5},
        // The inner compound is 3 (its second block's b > 1 is 2), and its FROM item 4.
        LastBlockCase{"CompoundInADerivedTable",
                      "SELECT x FROM (SELECT a AS x FROM t UNION ALL SELECT b FROM u WHERE b > 1) "
                      "AS s",
                      "SELECT x FROM (SELECT a AS x FROM t UNION ALL SELECT b FROM u WHERE b > 2) "
                      "AS s",
                      5}),
    [](const ::testing::TestParamInfo<LastBlockCase>& param_info) {
      return std::string(param_info.param.name);
    });

TEST(ParserProperty, IndependentWindowGrammar) {
  constexpr auto kFunctions = std::to_array<std::string_view>(
      {"SUM(a)", "COUNT(*)", "RANK()", "LEAD(a, 2, b)", "NTH_VALUE(a, 2) FROM LAST",
       "SUM(DISTINCT a) FILTER (WHERE b > 0)"});
  constexpr auto kPartitions = std::to_array<std::string_view>(
      {"", "PARTITION BY a", "PARTITION BY a + 1, CASE WHEN b > 0 THEN a ELSE b END"});
  constexpr auto kOrders = std::to_array<std::string_view>(
      {"", "ORDER BY b", "ORDER BY b DESC NULLS FIRST, a ASC NULLS LAST"});
  constexpr auto kFrames = std::to_array<std::string_view>(
      {"", "ROWS UNBOUNDED PRECEDING", "ROWS BETWEEN 2 PRECEDING AND CURRENT ROW",
       "RANGE BETWEEN CURRENT ROW AND UNBOUNDED FOLLOWING",
       "GROUPS BETWEEN 1 PRECEDING AND 2 FOLLOWING EXCLUDE TIES",
       "ROWS CURRENT ROW EXCLUDE NO OTHERS"});
  for (const auto seed : kSeeds) {
    Rng rng(seed);
    for (int i = 0; i < 150; ++i) {
      const std::string spec =
          std::format("({} {} {})", rng.Pick(kPartitions), rng.Pick(kOrders), rng.Pick(kFrames));
      const std::string call = std::string(rng.Pick(kFunctions));
      const std::string text =
          rng.Percent(50) ? std::format("SELECT {} OVER {} FROM t", call, spec)
                          : std::format("SELECT {} OVER w FROM t WINDOW w AS {}", call, spec);
      ASSERT_NO_FATAL_FAILURE(CheckParse(text)) << seed << ": " << i;
    }
  }
}

}  // namespace
}  // namespace antb1::sql
