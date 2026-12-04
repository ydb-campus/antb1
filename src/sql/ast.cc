#include "antb1/sql/ast.h"

#include <algorithm>
#include <cstddef>
#include <optional>
#include <string_view>
#include <utility>
#include <variant>
#include <vector>

#include "antb1/common/source_span.h"

namespace antb1::sql {
namespace {

// kSelectStatementFields is the struct's field count: this binding names every field, so it stops
// compiling when a field is added or removed, and the constant has to follow -- at which point
// every walk that asserts the old count stops compiling too (ast.h).
[[maybe_unused]] void CheckSelectStatementFields(const SelectStatement& stmt) {
  [[maybe_unused]] const auto& [with, with_span, distinct, distinct_span, items, from, where,
                                group_by, grouping, group_by_span, having, having_span, order_by,
                                order_by_span, limit, limit_span, offset, offset_span, span,
                                set_operation, windows] = stmt;
}
static_assert(kSelectStatementFields == 21, "name every field in CheckSelectStatementFields");
// Likewise kSetBranchFields for SetBranch.
[[maybe_unused]] void CheckSetBranchFields(const SetBranch& branch) {
  [[maybe_unused]] const auto& [query, op, all, op_span] = branch;
}
static_assert(kSetBranchFields == 4, "name every field in CheckSetBranchFields");
// Likewise kSelectItemKinds is the number of SelectItem::value's alternatives.
static_assert(std::variant_size_v<decltype(SelectItem::value)> == kSelectItemKinds,
              "a new kind of select item: update kSelectItemKinds, then every walk asserting it");

bool Eq(const Expr& a, const Expr& b);
bool Eq(const SelectStatement& a, const SelectStatement& b);

bool Eq(const ColumnRef& a, const ColumnRef& b) {
  return a.name == b.name && a.quoted == b.quoted && a.qualifier == b.qualifier &&
         a.qualifier_quoted == b.qualifier_quoted;
}

bool Eq(const Literal& a, const Literal& b) {
  return a.kind == b.kind && a.negative == b.negative && a.text == b.text;
}

template <class T>
bool Eq(const std::optional<Box<T>>& a, const std::optional<Box<T>>& b) {
  if (a.has_value() != b.has_value()) {
    return false;
  }
  return !a.has_value() || Eq(**a, **b);
}

bool Eq(const GroupingElement& a, const GroupingElement& b) {
  if (a.kind != b.kind || a.elements.size() != b.elements.size() ||
      a.exprs.size() != b.exprs.size()) {
    return false;
  }
  for (std::size_t i = 0; i < a.exprs.size(); ++i) {
    if (!Eq(a.exprs[i], b.exprs[i])) {
      return false;
    }
  }
  for (std::size_t i = 0; i < a.elements.size(); ++i) {
    if (!Eq(a.elements[i], b.elements[i])) {
      return false;
    }
  }
  return true;
}

void CollectGroupingExprs(const GroupingElement& element, std::vector<const Expr*>& out) {
  for (const Expr& e : element.exprs) {
    out.push_back(&e);
  }
  for (const GroupingElement& child : element.elements) {
    CollectGroupingExprs(child, out);
  }
}

bool Eq(const std::vector<Expr>& a, const std::vector<Expr>& b) {
  if (a.size() != b.size()) {
    return false;
  }
  for (std::size_t i = 0; i < a.size(); ++i) {
    if (!Eq(a[i], b[i])) {
      return false;
    }
  }
  return true;
}

bool Eq(const AggregateCall& a, const AggregateCall& b) {
  return a.kind == b.kind && a.distinct == b.distinct && Eq(a.arg, b.arg) && Eq(a.filter, b.filter);
}

bool Eq(const WindowBound& a, const WindowBound& b) {
  return a.kind == b.kind && Eq(a.offset, b.offset);
}

bool Eq(const WindowSpec& a, const WindowSpec& b) {
  if (a.kind != b.kind || a.name != b.name || a.quoted != b.quoted ||
      !Eq(a.partition_by, b.partition_by) || a.order_by.size() != b.order_by.size() ||
      a.frame.has_value() != b.frame.has_value()) {
    return false;
  }
  for (std::size_t i = 0; i < a.order_by.size(); ++i) {
    const auto& x = a.order_by[i];
    const auto& y = b.order_by[i];
    if (!Eq(*x.expr, *y.expr) || x.direction != y.direction || x.nulls != y.nulls) {
      return false;
    }
  }
  if (a.frame) {
    const auto& x = *a.frame;
    const auto& y = *b.frame;
    if (x.unit != y.unit || x.exclusion != y.exclusion || !Eq(x.start, y.start) ||
        x.end.has_value() != y.end.has_value() || (x.end && !Eq(*x.end, *y.end))) {
      return false;
    }
  }
  return true;
}

bool Eq(const WindowCall& a, const WindowCall& b) {
  return a.name == b.name && a.quoted == b.quoted && a.star == b.star &&
         a.quantifier == b.quantifier && Eq(a.args, b.args) && Eq(a.filter, b.filter) &&
         a.null_treatment == b.null_treatment && a.direction == b.direction &&
         Eq(a.specification, b.specification);
}

bool Eq(const UnaryExpr& a, const UnaryExpr& b) {
  return a.op == b.op && Eq(*a.operand, *b.operand);
}

bool Eq(const BinaryExpr& a, const BinaryExpr& b) {
  return a.op == b.op && Eq(*a.left, *b.left) && Eq(*a.right, *b.right);
}

bool Eq(const LikeExpr& a, const LikeExpr& b) {
  return a.negated == b.negated && Eq(*a.operand, *b.operand) && Eq(*a.pattern, *b.pattern);
}

bool Eq(const InExpr& a, const InExpr& b) {
  return a.negated == b.negated && Eq(*a.operand, *b.operand) && Eq(a.list, b.list);
}

bool Eq(const IsNullExpr& a, const IsNullExpr& b) {
  return a.negated == b.negated && Eq(*a.operand, *b.operand);
}

bool Eq(const DistinctFromExpr& a, const DistinctFromExpr& b) {
  return a.negated == b.negated && Eq(*a.left, *b.left) && Eq(*a.right, *b.right);
}

bool Eq(const BetweenExpr& a, const BetweenExpr& b) {
  return a.negated == b.negated && Eq(*a.operand, *b.operand) && Eq(*a.low, *b.low) &&
         Eq(*a.high, *b.high);
}

bool Eq(const FunctionCall& a, const FunctionCall& b) {
  return a.name == b.name && a.quoted == b.quoted && Eq(a.args, b.args);
}

bool Eq(const CaseExpr& a, const CaseExpr& b) {
  if (!Eq(a.operand, b.operand) || !Eq(a.otherwise, b.otherwise) ||
      a.branches.size() != b.branches.size()) {
    return false;
  }
  for (std::size_t i = 0; i < a.branches.size(); ++i) {
    if (!Eq(*a.branches[i].when, *b.branches[i].when) ||
        !Eq(*a.branches[i].then, *b.branches[i].then)) {
      return false;
    }
  }
  return true;
}

bool Eq(const ExtractExpr& a, const ExtractExpr& b) {
  return a.field == b.field && Eq(*a.source, *b.source);
}

// The spelling (CAST or ::) is no part of the node: both are the same cast.
bool Eq(const CastExpr& a, const CastExpr& b) {
  return a.try_cast == b.try_cast && a.type == b.type && a.type_params == b.type_params &&
         Eq(*a.operand, *b.operand);
}

// The kind and the negation are part of the node; the nested query compares as a statement.
bool Eq(const SubqueryExpr& a, const SubqueryExpr& b) {
  return a.kind == b.kind && a.negated == b.negated && Eq(a.operand, b.operand) &&
         Eq(*a.query, *b.query);
}

bool Eq(const Expr& a, const Expr& b) {
  if (a.index() != b.index()) {
    return false;
  }
  return std::visit(
      [&b](const auto& node) {
        using Node = std::decay_t<decltype(node)>;
        return Eq(node, std::get<Node>(b));
      },
      a);
}

bool Eq(const TableRef& a, const TableRef& b) {
  return a.kind == b.kind && a.name == b.name && a.quoted == b.quoted;
}

bool Eq(const DerivedTable& a, const DerivedTable& b) { return Eq(*a.query, *b.query); }

bool Eq(const FromItem& a, const FromItem& b) {
  if (a.connector != b.connector || a.source.index() != b.source.index() || a.alias != b.alias ||
      a.columns != b.columns || !Eq(a.on, b.on)) {
    return false;
  }
  return std::visit(
      [&b](const auto& source) {
        using Source = std::decay_t<decltype(source)>;
        return Eq(source, std::get<Source>(b.source));
      },
      a.source);
}

bool Eq(const CommonTableExpr& a, const CommonTableExpr& b) {
  return a.name == b.name && a.columns == b.columns && Eq(*a.query, *b.query);
}

// The WITH list, the FROM list, a compound's branches and the nested queries in them are walked in
// loops; only a nested query recurses, and the parser bounds its nesting (kMaxExpressionDepth).
bool Eq(const SelectItem& a, const SelectItem& b) {
  static_assert(kSelectItemKinds == 2, "revisit this walk");
  if (a.value.index() != b.value.index() || a.alias != b.alias) {
    return false;
  }
  if (const SelectStar* star = a.star()) {
    return star->qualifier == b.star()->qualifier &&
           star->qualifier_quoted == b.star()->qualifier_quoted;
  }
  return Eq(*a.expr(), *b.expr());
}

bool Eq(const SelectStatement& a, const SelectStatement& b) {
  static_assert(kSelectStatementFields == 21, "revisit this walk");
  if (a.windows.size() != b.windows.size() || a.distinct != b.distinct ||
      a.with.size() != b.with.size() || a.items.size() != b.items.size() ||
      a.order_by.size() != b.order_by.size() || a.limit != b.limit || a.offset != b.offset ||
      a.from.size() != b.from.size() || !Eq(a.where, b.where) || !Eq(a.group_by, b.group_by) ||
      !Eq(a.having, b.having) || a.grouping.size() != b.grouping.size() ||
      a.set_operation.size() != b.set_operation.size()) {
    return false;
  }
  for (std::size_t i = 0; i < a.windows.size(); ++i) {
    const auto& x = a.windows[i];
    const auto& y = b.windows[i];
    if (x.name != y.name || x.quoted != y.quoted || !Eq(x.specification, y.specification)) {
      return false;
    }
  }
  for (std::size_t i = 0; i < a.grouping.size(); ++i) {
    if (!Eq(a.grouping[i], b.grouping[i])) {
      return false;
    }
  }
  for (std::size_t i = 0; i < a.with.size(); ++i) {
    if (!Eq(a.with[i], b.with[i])) {
      return false;
    }
  }
  static_assert(kSetBranchFields == 4, "revisit this walk");
  for (std::size_t i = 0; i < a.set_operation.size(); ++i) {
    const SetBranch& x = a.set_operation[i];
    const SetBranch& y = b.set_operation[i];
    if (x.op != y.op || x.all != y.all || !Eq(*x.query, *y.query)) {
      return false;
    }
  }
  for (std::size_t i = 0; i < a.from.size(); ++i) {
    if (!Eq(a.from[i], b.from[i])) {
      return false;
    }
  }
  for (std::size_t i = 0; i < a.order_by.size(); ++i) {
    if (!Eq(a.order_by[i].expr, b.order_by[i].expr) ||
        a.order_by[i].descending != b.order_by[i].descending ||
        a.order_by[i].nulls != b.order_by[i].nulls) {
      return false;
    }
  }
  for (std::size_t i = 0; i < a.items.size(); ++i) {
    if (!Eq(a.items[i], b.items[i])) {
      return false;
    }
  }
  return true;
}

std::optional<CompareOp> CompareOpOf(BinaryOp op) {
  switch (op) {
    case BinaryOp::kEq:
      return CompareOp::kEq;
    case BinaryOp::kNe:
      return CompareOp::kNe;
    case BinaryOp::kLt:
      return CompareOp::kLt;
    case BinaryOp::kLe:
      return CompareOp::kLe;
    case BinaryOp::kGt:
      return CompareOp::kGt;
    case BinaryOp::kGe:
      return CompareOp::kGe;
    default:
      return std::nullopt;
  }
}

// The operator with swapped operands: 5 < c  <=>  c > 5.
CompareOp Mirror(CompareOp op) {
  switch (op) {
    case CompareOp::kLt:
      return CompareOp::kGt;
    case CompareOp::kLe:
      return CompareOp::kGe;
    case CompareOp::kGt:
      return CompareOp::kLt;
    case CompareOp::kGe:
      return CompareOp::kLe;
    default:
      return op;
  }
}

// A simple condition over an operand that `operand_of` accepts (it returns std::nullopt for any
// other expression): operand <op> literal, literal <op> operand (mirrored), operand [NOT] LIKE
// literal, operand [NOT] IN (literal, ...).
template <class Operand>
struct Simple {
  Operand operand;
  CompareOp op = CompareOp::kEq;
  Literal literal;
  std::vector<Literal> list;
  SourceSpan span;
};

template <class Operand, class OperandOf>
std::optional<Simple<Operand>> SimpleCondition(const Expr& expr, OperandOf operand_of) {
  using Result = Simple<Operand>;
  if (const auto* binary = std::get_if<BinaryExpr>(&expr)) {
    const std::optional<CompareOp> op = CompareOpOf(binary->op);
    if (!op.has_value()) {
      return std::nullopt;
    }
    if (auto operand = operand_of(*binary->left)) {
      if (const auto* lit = std::get_if<Literal>(&*binary->right)) {
        return Result{.operand = *std::move(operand),
                      .op = *op,
                      .literal = *lit,
                      .list = {},
                      .span = binary->span};
      }
      return std::nullopt;
    }
    if (auto operand = operand_of(*binary->right)) {
      if (const auto* lit = std::get_if<Literal>(&*binary->left)) {
        return Result{.operand = *std::move(operand),
                      .op = Mirror(*op),
                      .literal = *lit,
                      .list = {},
                      .span = binary->span};
      }
    }
    return std::nullopt;
  }
  if (const auto* like = std::get_if<LikeExpr>(&expr)) {
    auto operand = operand_of(*like->operand);
    const auto* pattern = std::get_if<Literal>(&*like->pattern);
    if (!operand.has_value() || pattern == nullptr) {
      return std::nullopt;
    }
    return Result{.operand = *std::move(operand),
                  .op = like->negated ? CompareOp::kNotLike : CompareOp::kLike,
                  .literal = *pattern,
                  .list = {},
                  .span = like->span};
  }
  if (const auto* in = std::get_if<InExpr>(&expr)) {
    auto operand = operand_of(*in->operand);
    if (!operand.has_value()) {
      return std::nullopt;
    }
    Result out{.operand = *std::move(operand),
               .op = in->negated ? CompareOp::kNotIn : CompareOp::kIn,
               .literal = {},
               .list = {},
               .span = in->span};
    for (const Expr& value : in->list) {
      const auto* lit = std::get_if<Literal>(&value);
      if (lit == nullptr) {
        return std::nullopt;
      }
      out.list.push_back(*lit);
    }
    return out;
  }
  return std::nullopt;
}

}  // namespace

const ColumnRef* AggregateCall::arg_column() const {
  return arg.has_value() ? std::get_if<ColumnRef>(&**arg) : nullptr;
}

SourceSpan Expr::span() const {
  return std::visit([](const auto& node) { return node.span; },
                    static_cast<const ExprNode&>(*this));
}

const TableRef* FromItem::table() const { return std::get_if<TableRef>(&source); }

const SelectExpr* SelectItem::expr() const { return std::get_if<SelectExpr>(&value); }
SelectExpr* SelectItem::expr() { return std::get_if<SelectExpr>(&value); }
const SelectStar* SelectItem::star() const { return std::get_if<SelectStar>(&value); }

std::optional<Comparison> AsComparison(const Expr& expr) {
  const auto column_of = [](const Expr& e) -> std::optional<ColumnRef> {
    const auto* column = std::get_if<ColumnRef>(&e);
    return column != nullptr ? std::optional(*column) : std::nullopt;
  };
  auto simple = SimpleCondition<ColumnRef>(expr, column_of);
  if (!simple.has_value()) {
    return std::nullopt;
  }
  return Comparison{.column = std::move(simple->operand),
                    .op = simple->op,
                    .literal = std::move(simple->literal),
                    .list = std::move(simple->list),
                    .span = simple->span};
}

std::optional<HavingComparison> AsHavingComparison(const Expr& expr) {
  const auto operand_of = [](const Expr& e) -> std::optional<HavingOperand> {
    if (const auto* column = std::get_if<ColumnRef>(&e)) {
      return HavingOperand(*column);
    }
    if (const auto* call = std::get_if<AggregateCall>(&e)) {
      return HavingOperand(*call);
    }
    return std::nullopt;
  };
  auto simple = SimpleCondition<HavingOperand>(expr, operand_of);
  if (!simple.has_value()) {
    return std::nullopt;
  }
  return HavingComparison{.operand = std::move(simple->operand),
                          .op = simple->op,
                          .literal = std::move(simple->literal),
                          .list = std::move(simple->list),
                          .span = simple->span};
}

namespace {

BinaryOp BinaryOpOf(CompareOp op) {
  switch (op) {
    case CompareOp::kNe:
      return BinaryOp::kNe;
    case CompareOp::kLt:
      return BinaryOp::kLt;
    case CompareOp::kLe:
      return BinaryOp::kLe;
    case CompareOp::kGt:
      return BinaryOp::kGt;
    case CompareOp::kGe:
      return BinaryOp::kGe;
    default:
      return BinaryOp::kEq;
  }
}

Expr ConditionExpr(Expr operand, CompareOp op, const Literal& literal,
                   const std::vector<Literal>& list, SourceSpan span) {
  switch (op) {
    case CompareOp::kLike:
    case CompareOp::kNotLike:
      return Expr(LikeExpr{.operand = Box<Expr>(std::move(operand)),
                           .pattern = Box<Expr>(Expr(literal)),
                           .negated = op == CompareOp::kNotLike,
                           .op_span = {},
                           .span = span});
    case CompareOp::kIn:
    case CompareOp::kNotIn: {
      InExpr in{.operand = Box<Expr>(std::move(operand)),
                .list = {},
                .negated = op == CompareOp::kNotIn,
                .op_span = {},
                .span = span};
      for (const Literal& value : list) {
        in.list.emplace_back(value);
      }
      return Expr(std::move(in));
    }
    default:
      return Expr(BinaryExpr{.op = BinaryOpOf(op),
                             .left = Box<Expr>(std::move(operand)),
                             .right = Box<Expr>(Expr(literal)),
                             .op_span = {},
                             .span = span});
  }
}

}  // namespace

Expr ToExpr(const Comparison& cmp) {
  return ConditionExpr(Expr(cmp.column), cmp.op, cmp.literal, cmp.list, cmp.span);
}

Expr ToExpr(const HavingComparison& cmp) {
  Expr operand = std::visit([](const auto& node) { return Expr(node); }, cmp.operand);
  return ConditionExpr(std::move(operand), cmp.op, cmp.literal, cmp.list, cmp.span);
}

std::string_view ToString(AggKind kind) {
  switch (kind) {
    case AggKind::kCountStar:
    case AggKind::kCount:
      return "COUNT";
    case AggKind::kSum:
      return "SUM";
    case AggKind::kAvg:
      return "AVG";
    case AggKind::kMin:
      return "MIN";
    case AggKind::kMax:
      return "MAX";
    case AggKind::kStddevSamp:
      return "STDDEV_SAMP";
    case AggKind::kStddev:
      return "STDDEV";
    case AggKind::kStddevPop:
      return "STDDEV_POP";
    case AggKind::kVarSamp:
      return "VAR_SAMP";
    case AggKind::kVariance:
      return "VARIANCE";
    case AggKind::kVarPop:
      return "VAR_POP";
  }
  return "?";
}

std::string_view ToString(NullsOrder nulls) {
  switch (nulls) {
    case NullsOrder::kDefault:
      return "";
    case NullsOrder::kFirst:
      return "NULLS FIRST";
    case NullsOrder::kLast:
      return "NULLS LAST";
  }
  return "?";
}

std::string_view ToString(SetOp op) {
  switch (op) {
    case SetOp::kUnion:
      return "UNION";
    case SetOp::kIntersect:
      return "INTERSECT";
    case SetOp::kExcept:
      return "EXCEPT";
  }
  return "";
}

bool IsNestedQuery(const SelectStatement& query) {
  static_assert(kSelectStatementFields == 21, "revisit this walk");
  return !query.with.empty() || !query.set_operation.empty() || !query.order_by.empty() ||
         query.limit.has_value() || query.offset.has_value();
}

namespace {

// The levels of the tree: INTERSECT binds tighter than UNION and EXCEPT.
int Precedence(SetOp op) { return op == SetOp::kIntersect ? 2 : 1; }

// A branch's query as an operand: a parenthesized compound without a WITH list or tail of its own
// is its tree; anything else is a leaf.
SetTree Operand(const SetBranch& branch) {
  const SelectStatement& query = *branch.query;
  if (!query.set_operation.empty() && query.with.empty() && query.order_by.empty() &&
      !query.limit.has_value() && !query.offset.has_value()) {
    SetTree tree = SetOperationTree(query);
    // Its first leaf follows the operator written before the parentheses.
    SetTree* first = &tree;
    while (first->leaf == nullptr) {
      first = &first->operands.front();
    }
    first->op_span = branch.op_span;
    return tree;
  }
  return SetTree{.leaf = &query, .op_span = branch.op_span};
}

// `left` op `right`: a run of one operator and quantifier. A left operand that is such a run takes
// the right operand (a left fold either way); a right run keeps its independently folded type.
SetTree Combine(SetTree left, SetTree right, const SetBranch& branch) {
  const auto same = [&](const SetTree& t) {
    return t.leaf == nullptr && t.op == branch.op && t.all == branch.all;
  };
  SetTree run;
  if (same(left)) {
    run = std::move(left);
  } else {
    run = SetTree{.op = branch.op, .all = branch.all, .op_span = branch.op_span};
    run.operands.push_back(std::move(left));
  }
  // DuckDB 2.0 binds a parenthesized right operand before folding its type into the parent.
  run.operands.push_back(std::move(right));
  return run;
}

}  // namespace

SetTree SetOperationTree(const SelectStatement& compound) {
  static_assert(kSetBranchFields == 4, "revisit this walk");
  const std::vector<SetBranch>& branches = compound.set_operation;
  // Two levels, each folded to the left: the pending UNION/EXCEPT operand, and the INTERSECT run
  // being built after it.
  std::optional<SetTree> outer;
  const SetBranch* outer_op = nullptr;
  SetTree term = Operand(branches.front());
  for (std::size_t i = 1; i < branches.size(); ++i) {
    const SetBranch& branch = branches[i];
    if (Precedence(branch.op) == 2) {
      term = Combine(std::move(term), Operand(branch), branch);
      continue;
    }
    outer = outer.has_value() ? Combine(std::move(*outer), std::move(term), *outer_op)
                              : std::move(term);
    outer_op = &branch;
    term = Operand(branch);
  }
  return outer.has_value() ? Combine(std::move(*outer), std::move(term), *outer_op) : term;
}

std::string_view ToString(Connector connector) {
  switch (connector) {
    case Connector::kFirst:
      return "";
    case Connector::kComma:
      return ",";
    case Connector::kCross:
      return "CROSS JOIN";
    case Connector::kInner:
      return "INNER JOIN";
    case Connector::kLeft:
      return "LEFT JOIN";
    case Connector::kFull:
      return "FULL JOIN";
  }
  return "?";
}

std::string_view ToString(CompareOp op) {
  switch (op) {
    case CompareOp::kEq:
      return "=";
    case CompareOp::kNe:
      return "<>";
    case CompareOp::kLt:
      return "<";
    case CompareOp::kLe:
      return "<=";
    case CompareOp::kGt:
      return ">";
    case CompareOp::kGe:
      return ">=";
    case CompareOp::kLike:
      return "LIKE";
    case CompareOp::kNotLike:
      return "NOT LIKE";
    case CompareOp::kIn:
      return "IN";
    case CompareOp::kNotIn:
      return "NOT IN";
  }
  return "?";
}

std::string_view ToString(BinaryOp op) {
  switch (op) {
    case BinaryOp::kAdd:
      return "+";
    case BinaryOp::kSubtract:
      return "-";
    case BinaryOp::kMultiply:
      return "*";
    case BinaryOp::kDivide:
      return "/";
    case BinaryOp::kIntegerDivide:
      return "//";
    case BinaryOp::kModulo:
      return "%";
    case BinaryOp::kEq:
      return "=";
    case BinaryOp::kNe:
      return "<>";
    case BinaryOp::kLt:
      return "<";
    case BinaryOp::kLe:
      return "<=";
    case BinaryOp::kGt:
      return ">";
    case BinaryOp::kGe:
      return ">=";
    case BinaryOp::kAnd:
      return "AND";
    case BinaryOp::kOr:
      return "OR";
  }
  return "?";
}

bool EqualIgnoringSpans(const Expr& a, const Expr& b) { return Eq(a, b); }

namespace {

// One level for the node over its deepest child.
struct DepthOf {
  static std::size_t Of(const Expr& e) { return Depth(e); }
  static std::size_t Of(const std::optional<Box<Expr>>& e) { return e ? Depth(**e) : 0; }

  std::size_t operator()(const ColumnRef& /*c*/) const { return 1; }
  std::size_t operator()(const Literal& /*l*/) const { return 1; }
  std::size_t operator()(const AggregateCall& a) const {
    return 1 + std::max(Of(a.arg), Of(a.filter));
  }
  std::size_t operator()(const WindowCall& call) const {
    std::size_t deepest = 0;
    for (const Expr* child : WindowOperands(call)) {
      deepest = std::max(deepest, Of(*child));
    }
    return 1 + deepest;
  }
  std::size_t operator()(const UnaryExpr& u) const { return 1 + Of(*u.operand); }
  std::size_t operator()(const BinaryExpr& b) const {
    return 1 + std::max(Of(*b.left), Of(*b.right));
  }
  std::size_t operator()(const LikeExpr& l) const {
    return 1 + std::max(Of(*l.operand), Of(*l.pattern));
  }
  std::size_t operator()(const InExpr& in) const {
    std::size_t deepest = Of(*in.operand);
    for (const Expr& value : in.list) {
      deepest = std::max(deepest, Of(value));
    }
    return 1 + deepest;
  }
  std::size_t operator()(const IsNullExpr& i) const { return 1 + Of(*i.operand); }
  std::size_t operator()(const DistinctFromExpr& d) const {
    return 1 + std::max(Of(*d.left), Of(*d.right));
  }
  std::size_t operator()(const BetweenExpr& b) const {
    return 1 + std::max({Of(*b.operand), Of(*b.low), Of(*b.high)});
  }
  std::size_t operator()(const FunctionCall& f) const {
    std::size_t deepest = 0;
    for (const Expr& arg : f.args) {
      deepest = std::max(deepest, Of(arg));
    }
    return 1 + deepest;
  }
  std::size_t operator()(const CaseExpr& c) const {
    std::size_t deepest = std::max(Of(c.operand), Of(c.otherwise));
    for (const CaseBranch& branch : c.branches) {
      deepest = std::max({deepest, Of(*branch.when), Of(*branch.then)});
    }
    return 1 + deepest;
  }
  std::size_t operator()(const ExtractExpr& e) const { return 1 + Of(*e.source); }
  std::size_t operator()(const CastExpr& c) const { return 1 + Of(*c.operand); }
  // Its nested query is one level below the node, as a derived table's is below its FROM item, so
  // the depth limit bounds every walk that recurses through both (ADR 0022).
  std::size_t operator()(const SubqueryExpr& s) const {
    return 1 + std::max(Of(s.operand), Depth(*s.query));
  }
};

}  // namespace

std::size_t Depth(const Expr& expr) {
  return std::visit(DepthOf{}, static_cast<const ExprNode&>(expr));
}

// The WITH and FROM lists and a compound's branches are walked in loops, never recursively, so a
// long list costs no stack; a nested query, and each branch of a compound, is one level below the
// statement that holds it.
namespace {

// A grouping element's levels, as the parser counts them: an expression's own, and one more for a
// container or a composite, as for a parenthesis.
std::size_t Depth(const GroupingElement& element) {
  std::size_t deepest = 0;
  for (const Expr& e : element.exprs) {
    deepest = std::max(deepest, Depth(e));
  }
  for (const GroupingElement& child : element.elements) {
    deepest = std::max(deepest, Depth(child));
  }
  return element.kind == GroupingElement::Kind::kExpr ? deepest : deepest + 1;
}

}  // namespace

std::size_t Depth(const SelectStatement& stmt) {
  static_assert(kSelectStatementFields == 21, "revisit this walk");
  static_assert(kSelectItemKinds == 2, "revisit this walk");
  std::size_t deepest = 0;
  for (const NamedWindow& window : stmt.windows) {
    for (const Expr* child : WindowOperands(window.specification)) {
      deepest = std::max(deepest, Depth(*child));
    }
  }
  for (const CommonTableExpr& cte : stmt.with) {
    deepest = std::max(deepest, 1 + Depth(*cte.query));
  }
  for (const SetBranch& branch : stmt.set_operation) {
    deepest = std::max(deepest, 1 + Depth(*branch.query));
  }
  for (const SelectItem& item : stmt.items) {
    if (const SelectExpr* expr = item.expr()) {  // a star is no tree: no level
      deepest = std::max(deepest, Depth(*expr));
    }
  }
  for (const FromItem& item : stmt.from) {
    if (const auto* derived = std::get_if<DerivedTable>(&item.source)) {
      deepest = std::max(deepest, 1 + Depth(*derived->query));
    }
    for (const Expr& e : item.on) {
      deepest = std::max(deepest, Depth(e));
    }
  }
  for (const std::vector<Expr>* list : {&stmt.where, &stmt.group_by, &stmt.having}) {
    for (const Expr& e : *list) {
      deepest = std::max(deepest, Depth(e));
    }
  }
  for (const GroupingElement& element : stmt.grouping) {
    deepest = std::max(deepest, Depth(element));
  }
  for (const OrderItem& item : stmt.order_by) {
    deepest = std::max(deepest, Depth(item.expr));
  }
  return deepest;
}

bool EqualIgnoringSpans(const SelectStatement& a, const SelectStatement& b) { return Eq(a, b); }

std::vector<const Expr*> GroupingExprs(const std::vector<GroupingElement>& elements) {
  std::vector<const Expr*> out;
  for (const GroupingElement& element : elements) {
    CollectGroupingExprs(element, out);
  }
  return out;
}

std::vector<const Expr*> WindowOperands(const WindowSpec& specification) {
  std::vector<const Expr*> out;
  out.reserve(specification.partition_by.size() + specification.order_by.size() + 2);
  for (const Expr& expr : specification.partition_by) {
    out.push_back(&expr);
  }
  for (const WindowOrder& order : specification.order_by) {
    out.push_back(&*order.expr);
  }
  if (specification.frame) {
    const WindowFrame& frame = *specification.frame;
    if (frame.start.offset) {
      out.push_back(&**frame.start.offset);
    }
    if (frame.end && frame.end->offset) {
      out.push_back(&**frame.end->offset);
    }
  }
  return out;
}

std::vector<const Expr*> WindowOperands(const WindowCall& call) {
  std::vector<const Expr*> out;
  const auto keys = WindowOperands(call.specification);
  out.reserve(call.args.size() + keys.size() + 1);
  for (const Expr& arg : call.args) {
    out.push_back(&arg);
  }
  if (call.filter) {
    out.push_back(&**call.filter);
  }
  out.insert(out.end(), keys.begin(), keys.end());
  return out;
}

std::vector<const Expr*> ChildExpressions(const Expr& expression) {
  return std::visit(
      [](const auto& node) {
        using T = std::decay_t<decltype(node)>;
        std::vector<const Expr*> out;
        if constexpr (std::is_same_v<T, WindowCall>) {
          return WindowOperands(node);
        } else if constexpr (std::is_same_v<T, AggregateCall>) {
          if (node.arg) {
            out.push_back(&**node.arg);
          }
          if (node.filter) {
            out.push_back(&**node.filter);
          }
        } else if constexpr (std::is_same_v<T, CaseExpr>) {
          if (node.operand) {
            out.push_back(&**node.operand);
          }
          for (const auto& branch : node.branches) {
            out.push_back(&*branch.when);
            out.push_back(&*branch.then);
          }
          if (node.otherwise) {
            out.push_back(&**node.otherwise);
          }
        } else if constexpr (std::is_same_v<T, SubqueryExpr>) {
          if (node.operand) {
            out.push_back(&**node.operand);
          }
        } else if constexpr (std::is_same_v<T, FunctionCall>) {
          for (const auto& arg : node.args) {
            out.push_back(&arg);
          }
        } else if constexpr (std::is_same_v<T, BinaryExpr> || std::is_same_v<T, DistinctFromExpr>) {
          out.push_back(&*node.left);
          out.push_back(&*node.right);
        } else if constexpr (std::is_same_v<T, ExtractExpr>) {
          out.push_back(&*node.source);
        } else if constexpr (std::is_same_v<T, UnaryExpr> || std::is_same_v<T, CastExpr> ||
                             std::is_same_v<T, IsNullExpr> || std::is_same_v<T, LikeExpr> ||
                             std::is_same_v<T, InExpr> || std::is_same_v<T, BetweenExpr>) {
          out.push_back(&*node.operand);
          if constexpr (std::is_same_v<T, LikeExpr>) {
            out.push_back(&*node.pattern);
          }
          if constexpr (std::is_same_v<T, InExpr>) {
            for (const auto& value : node.list) {
              out.push_back(&value);
            }
          }
          if constexpr (std::is_same_v<T, BetweenExpr>) {
            out.push_back(&*node.low);
            out.push_back(&*node.high);
          }
        } else {
          static_assert(std::is_same_v<T, ColumnRef> || std::is_same_v<T, Literal>);
        }
        return out;
      },
      static_cast<const ExprNode&>(expression));
}

std::vector<const Expr*> BlockExpressions(const SelectStatement& statement) {
  static_assert(kSelectStatementFields == 21, "revisit this walk");
  std::vector<const Expr*> out;
  for (const auto& item : statement.items) {
    if (item.expr() != nullptr) {
      out.push_back(item.expr());
    }
  }
  for (const auto& item : statement.from) {
    for (const auto& expr : item.on) {
      out.push_back(&expr);
    }
  }
  for (const auto* list : {&statement.where, &statement.group_by, &statement.having}) {
    for (const auto& expr : *list) {
      out.push_back(&expr);
    }
  }
  for (const Expr* expr : GroupingExprs(statement.grouping)) {
    out.push_back(expr);
  }
  for (const auto& key : statement.order_by) {
    out.push_back(&key.expr);
  }
  for (const auto& window : statement.windows) {
    for (const Expr* expr : WindowOperands(window.specification)) {
      out.push_back(expr);
    }
  }
  return out;
}

bool ContainsWindow(const Expr& expression) {
  if (std::holds_alternative<WindowCall>(expression)) {
    return true;
  }
  return std::ranges::any_of(ChildExpressions(expression),
                             [](const Expr* child) { return ContainsWindow(*child); });
}

std::optional<SourceSpan> WindowSpan(const SelectStatement& statement) {
  if (!statement.windows.empty()) {
    return statement.windows.front().span;
  }
  for (const auto& cte : statement.with) {
    if (auto span = WindowSpan(*cte.query)) {
      return span;
    }
  }
  for (const auto& branch : statement.set_operation) {
    if (auto span = WindowSpan(*branch.query)) {
      return span;
    }
  }
  for (const auto& item : statement.from) {
    if (const auto* derived = std::get_if<DerivedTable>(&item.source)) {
      if (auto span = WindowSpan(*derived->query)) {
        return span;
      }
    }
  }
  const auto find = [](this const auto& self, const Expr& expr) -> std::optional<SourceSpan> {
    if (const auto* window = std::get_if<WindowCall>(&expr)) {
      return window->over_span;
    }
    if (const auto* subquery = std::get_if<SubqueryExpr>(&expr)) {
      if (auto span = WindowSpan(*subquery->query)) {
        return span;
      }
    }
    for (const Expr* child : ChildExpressions(expr)) {
      if (auto span = self(*child)) {
        return span;
      }
    }
    return std::nullopt;
  };
  for (const Expr* expression : BlockExpressions(statement)) {
    if (auto span = find(*expression)) {
      return span;
    }
  }
  return std::nullopt;
}

}  // namespace antb1::sql
