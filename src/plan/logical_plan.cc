#include "antb1/plan/logical_plan.h"

#include <algorithm>
#include <bit>
#include <concepts>
#include <cstddef>
#include <cstdint>
#include <format>
#include <functional>
#include <iterator>
#include <map>
#include <memory>
#include <optional>
#include <set>
#include <source_location>
#include <string>
#include <string_view>
#include <type_traits>
#include <utility>
#include <variant>
#include <vector>

#include <arrow/api.h>

#include "antb1/common/check.h"
#include "antb1/common/int128.h"
#include "antb1/common/narrow.h"
#include "antb1/plan/literal.h"
#include "antb1/plan/types.h"

#include "logical_plan_internal.h"
#include "predicate_domain.h"

namespace antb1::plan {
namespace {

template <class T>
std::optional<T> NarrowInt128(Int128 value) {
  return Int128ToInt64(value).and_then([](int64_t v) { return TryNarrow<T>(v); });
}

template <class ScalarType, class CType>
arrow::Result<std::shared_ptr<arrow::Scalar>> IntegerScalar(Int128 value, LogicalType type) {
  const auto narrow = NarrowInt128<CType>(value);
  if (!narrow.has_value()) {
    return arrow::Status::Invalid("constant ", Int128ToString(value), " is outside the range of ",
                                  ToString(type));
  }
  return std::make_shared<ScalarType>(*narrow);
}

// A HUGEINT, or a DECIMAL(p, s) from its unscaled value: a decimal scalar of the type's own
// precision and scale, and of the scalar class that type's physical width belongs to.
//
// The class has to follow the type (ADR 0021's decimal64 item). Arrow's kernels reach a scalar's
// value through a checked_cast on its type, which is a static_cast in the Release build the
// prebuilt Arrow is, so a Decimal128Scalar carrying a decimal64 type does not fail -- it reads a
// Decimal128's first eight bytes as a Decimal64. Those are its low bits on either target, and a
// constant of at most 18 digits has nothing above them, so today it would answer correctly for
// every value RangeOf admits. That is an accident of the layout and of one endianness, not a
// property worth depending on.
arrow::Result<std::shared_ptr<arrow::Scalar>> DecimalScalar(Int128 value, LogicalType type) {
  const IntegerRange range = RangeOf(type);
  if (value < range.min || value > range.max) {
    return arrow::Status::Invalid("constant ", Int128ToString(value), " is outside the range of ",
                                  ToString(type));
  }
  std::shared_ptr<arrow::DataType> arrow_type = ToArrow(type);
  if (arrow_type->id() == arrow::Type::DECIMAL64) {
    // Every value of a type RangeOf admits at this width fits an int64 by construction: the width
    // is at most 18 digits.
    return std::make_shared<arrow::Decimal64Scalar>(arrow::Decimal64(static_cast<int64_t>(value)),
                                                    std::move(arrow_type));
  }
  const auto bits = static_cast<UInt128>(value);
  const arrow::Decimal128 decimal(static_cast<int64_t>(bits >> 64U), static_cast<uint64_t>(bits));
  return std::make_shared<arrow::Decimal128Scalar>(decimal, std::move(arrow_type));
}

// One overload per node type: a node type without one fails to compile.
struct NodeNameOf {
  std::string_view operator()(const ScanNode& /*node*/) const { return "Scan"; }
  std::string_view operator()(const FilterNode& /*node*/) const { return "Filter"; }
  std::string_view operator()(const WindowNode& /*node*/) const { return "Window"; }
  std::string_view operator()(const ComputeNode& /*node*/) const { return "Compute"; }
  std::string_view operator()(const ProjectNode& /*node*/) const { return "Project"; }
  std::string_view operator()(const AggregateNode& /*node*/) const { return "Aggregate"; }
  std::string_view operator()(const GroupAggregateNode& /*node*/) const { return "GroupAggregate"; }
  std::string_view operator()(const SortNode& /*node*/) const { return "Sort"; }
  std::string_view operator()(const LimitNode& /*node*/) const { return "Limit"; }
  std::string_view operator()(const RowCountNode& /*node*/) const { return "RowCount"; }
  std::string_view operator()(const JoinNode& /*node*/) const { return "Join"; }
  std::string_view operator()(const DependentJoinNode& /*node*/) const { return "DependentJoin"; }
  std::string_view operator()(const UnionAllNode& /*node*/) const { return "UnionAll"; }
  std::string_view operator()(const GroupingSetsNode& /*node*/) const { return "GroupingSets"; }
  std::string_view operator()(const SetOperationNode& /*node*/) const { return "SetOperation"; }
};

struct InputsOfNode {
  std::vector<LogicalNodePtr> operator()(const ScanNode& /*node*/) const { return {}; }
  std::vector<LogicalNodePtr> operator()(const FilterNode& node) const { return {node.input}; }
  std::vector<LogicalNodePtr> operator()(const WindowNode& node) const { return {node.input}; }
  std::vector<LogicalNodePtr> operator()(const ComputeNode& node) const { return {node.input}; }
  std::vector<LogicalNodePtr> operator()(const ProjectNode& node) const { return {node.input}; }
  std::vector<LogicalNodePtr> operator()(const AggregateNode& node) const { return {node.input}; }
  std::vector<LogicalNodePtr> operator()(const GroupAggregateNode& node) const {
    return {node.input};
  }
  std::vector<LogicalNodePtr> operator()(const SortNode& node) const { return {node.input}; }
  std::vector<LogicalNodePtr> operator()(const LimitNode& node) const { return {node.input}; }
  std::vector<LogicalNodePtr> operator()(const RowCountNode& /*node*/) const { return {}; }
  std::vector<LogicalNodePtr> operator()(const JoinNode& node) const {
    return {node.left, node.right};
  }
  std::vector<LogicalNodePtr> operator()(const DependentJoinNode& node) const {
    return {node.left, node.right};
  }
  std::vector<LogicalNodePtr> operator()(const UnionAllNode& node) const { return node.inputs; }
  std::vector<LogicalNodePtr> operator()(const SetOperationNode& node) const { return node.inputs; }
  std::vector<LogicalNodePtr> operator()(const GroupingSetsNode& node) const {
    return {node.input};
  }
};

// A copy of a node over `inputs` (as many as InputsOfNode returns).
struct WithInputsOfNode {
  std::vector<LogicalNodePtr>& inputs;

  template <class Node>
  LogicalNodePtr Single(Node node) const {
    node.input = std::move(inputs[0]);
    return std::make_shared<const LogicalNode>(std::move(node));
  }

  LogicalNodePtr operator()(const ScanNode& node) const {
    return std::make_shared<const LogicalNode>(node);
  }
  LogicalNodePtr operator()(const FilterNode& node) const { return Single(node); }
  LogicalNodePtr operator()(const WindowNode& node) const { return Single(node); }
  LogicalNodePtr operator()(const ComputeNode& node) const { return Single(node); }
  LogicalNodePtr operator()(const ProjectNode& node) const { return Single(node); }
  LogicalNodePtr operator()(const AggregateNode& node) const { return Single(node); }
  LogicalNodePtr operator()(const GroupAggregateNode& node) const { return Single(node); }
  LogicalNodePtr operator()(const GroupingSetsNode& node) const { return Single(node); }
  LogicalNodePtr operator()(const SortNode& node) const { return Single(node); }
  LogicalNodePtr operator()(const LimitNode& node) const { return Single(node); }
  LogicalNodePtr operator()(const RowCountNode& node) const {
    return std::make_shared<const LogicalNode>(node);
  }
  LogicalNodePtr operator()(const JoinNode& node) const {
    JoinNode out = node;
    if (inputs[1] != node.right) {
      out.right_input_estimate.reset();
    }
    out.left = std::move(inputs[0]);
    out.right = std::move(inputs[1]);
    return std::make_shared<const LogicalNode>(std::move(out));
  }
  LogicalNodePtr operator()(const DependentJoinNode& node) const {
    DependentJoinNode out = node;
    out.left = std::move(inputs[0]);
    out.right = std::move(inputs[1]);
    return std::make_shared<const LogicalNode>(std::move(out));
  }
  LogicalNodePtr operator()(const UnionAllNode& node) const {
    UnionAllNode out = node;
    out.inputs = std::move(inputs);
    return std::make_shared<const LogicalNode>(std::move(out));
  }
  LogicalNodePtr operator()(const SetOperationNode& node) const {
    SetOperationNode out = node;
    out.inputs = std::move(inputs);
    return std::make_shared<const LogicalNode>(std::move(out));
  }
};

}  // namespace

bool IsIntegerOrDateEquality(const Predicate& predicate) {
  return predicate.kind == Predicate::Kind::kCompare && predicate.op == CompareOp::kEq &&
         predicate.column.has_value() && !predicate.other.has_value() &&
         (IsInteger(predicate.column->type) || predicate.column->type == LogicalType::kDate) &&
         predicate.constant.type == predicate.column->type &&
         std::holds_alternative<Int128>(predicate.constant.value);
}

std::string EscapeText(std::string_view text, char quote) {
  std::string out;
  for (const char c : text) {
    const auto byte = static_cast<unsigned char>(c);
    if (byte < 0x20 || byte >= 0x7F || c == '\\') {
      out += std::format("\\x{:02X}", byte);
    } else {
      out += c;
      if (c == quote) {
        out += quote;
      }
    }
  }
  return out;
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
  }
  return "?";
}

std::string_view ToString(ArithOp op) {
  switch (op) {
    case ArithOp::kAdd:
      return "+";
    case ArithOp::kSubtract:
      return "-";
    case ArithOp::kMultiply:
      return "*";
    case ArithOp::kDivide:
      return "/";
    case ArithOp::kIntegerDivide:
      return "//";
    case ArithOp::kModulo:
      return "%";
  }
  return "?";
}

namespace {

bool SameConstant(const Constant& a, const Constant& b) {
  if (a.type != b.type || a.value.index() != b.value.index()) {
    return false;
  }
  if (const auto* d = std::get_if<double>(&a.value)) {
    // Bitwise, so that NaN matches itself and -0.0 is not 0.0.
    return std::bit_cast<std::uint64_t>(*d) ==
           std::bit_cast<std::uint64_t>(std::get<double>(b.value));
  }
  return a.value == b.value;
}

bool SameExprs(const std::vector<ExprPtr>& a, const std::vector<ExprPtr>& b) {
  return std::ranges::equal(a, b, [](const ExprPtr& x, const ExprPtr& y) {
    return (x == nullptr) == (y == nullptr) && (x == nullptr || SameExpr(*x, *y));
  });
}

bool SamePredicate(const Predicate& a, const Predicate& b) {
  return a.kind == b.kind && a.op == b.op && SameConstant(a.constant, b.constant) &&
         std::ranges::equal(a.values, b.values, SameConstant) &&
         a.column.has_value() == b.column.has_value() && a.other.has_value() == b.other.has_value();
}

struct SameNode {
  const Expr& other;
  bool operator()(const ColumnExpr& a) const {
    const auto& b = std::get<ColumnExpr>(other.node);
    return a.id == b.id && (a.id != kNoColumnId || a.index == b.index);
  }
  bool operator()(const ConstantExpr& a) const {
    return SameConstant(a.value, std::get<ConstantExpr>(other.node).value);
  }
  bool operator()(const ArithExpr& a) const {
    const auto& b = std::get<ArithExpr>(other.node);
    return a.op == b.op && SameExpr(*a.left, *b.left) && SameExpr(*a.right, *b.right);
  }
  bool operator()(const NegateExpr& a) const {
    return SameExpr(*a.operand, *std::get<NegateExpr>(other.node).operand);
  }
  bool operator()(const FunctionExpr& a) const {
    const auto& b = std::get<FunctionExpr>(other.node);
    if (a.function != b.function || a.args.size() != b.args.size()) {
      return false;
    }
    for (std::size_t i = 0; i < a.args.size(); ++i) {
      if (!SameExpr(*a.args[i], *b.args[i])) {
        return false;
      }
    }
    return true;
  }
  bool operator()(const PredicateExpr& a) const {
    const auto& b = std::get<PredicateExpr>(other.node);
    return SamePredicate(a.predicate, b.predicate) && SameExprs(a.operands, b.operands);
  }
  bool operator()(const BoolExpr& a) const {
    const auto& b = std::get<BoolExpr>(other.node);
    return a.op == b.op && SameExprs(a.args, b.args);
  }
  bool operator()(const CaseExpr& a) const {
    const auto& b = std::get<CaseExpr>(other.node);
    return SameExprs(a.whens, b.whens) && SameExprs(a.thens, b.thens) &&
           SameExprs({a.otherwise}, {b.otherwise});
  }
  bool operator()(const CastExpr& a) const {
    return SameExpr(*a.operand, *std::get<CastExpr>(other.node).operand);
  }
};

// The children of an expression node, in order (a null ELSE included). Every node with operands
// must be listed: MapColumns, CollectColumns and CollectColumnIds see only what it returns.
template <class E>
auto Children(E& expr) {
  std::vector<std::conditional_t<std::is_const_v<E>, const ExprPtr*, ExprPtr*>> out;
  const auto all = [&](auto& exprs) {
    for (auto& e : exprs) {
      out.push_back(&e);
    }
  };
  if (auto* arith = std::get_if<ArithExpr>(&expr.node)) {
    out = {&arith->left, &arith->right};
  } else if (auto* negate = std::get_if<NegateExpr>(&expr.node)) {
    out = {&negate->operand};
  } else if (auto* function = std::get_if<FunctionExpr>(&expr.node)) {
    all(function->args);
  } else if (auto* predicate = std::get_if<PredicateExpr>(&expr.node)) {
    all(predicate->operands);
  } else if (auto* boolean = std::get_if<BoolExpr>(&expr.node)) {
    all(boolean->args);
  } else if (auto* c = std::get_if<CaseExpr>(&expr.node)) {
    all(c->whens);
    all(c->thens);
    out.push_back(&c->otherwise);
  } else if (auto* cast = std::get_if<CastExpr>(&expr.node)) {
    out = {&cast->operand};
  }
  return out;
}

bool Within(IntegerRange inner, IntegerRange outer) {
  return inner.min >= outer.min && inner.max <= outer.max;
}

// The digits of an integer type's largest magnitude: 5 (SMALLINT, USMALLINT), 10, 19 or 38.
int IntegerDigits(LogicalType type) {
  const IntegerRange range = RangeOf(type);
  int digits = 0;
  for (Int128 magnitude = std::max(range.max, -range.min); magnitude > 0; magnitude /= 10) {
    ++digits;
  }
  return digits;
}

}  // namespace

bool IsExactWidening(LogicalType from, LogicalType to) {
  if (from == to) {
    return true;
  }
  if (IsInteger(from) && IsInteger(to)) {
    return Within(RangeOf(from), RangeOf(to));
  }
  if (to != LogicalType::kDecimal) {
    return false;
  }
  const int integer_digits = to.width() - to.scale();
  if (IsInteger(from)) {
    return IntegerDigits(from) <= integer_digits;
  }
  return from == LogicalType::kDecimal && from.scale() <= to.scale() &&
         from.width() - from.scale() <= integer_digits;
}

bool IsExecutableCast(LogicalType from, LogicalType to) {
  const bool exact_number = IsInteger(from) || from == LogicalType::kDecimal;
  return IsExactWidening(from, to) || (to == LogicalType::kDecimal && exact_number) ||
         (IsInteger(to) &&
          (exact_number || (from == LogicalType::kDouble && to != LogicalType::kHugeInt)));
}

bool SameExpr(const Expr& a, const Expr& b) {
  return a.type == b.type && a.node.index() == b.node.index() &&
         std::visit(SameNode{.other = b}, a.node);
}

ExprPtr MapColumns(const ExprPtr& expr, const std::function<ColumnExpr(const ColumnExpr&)>& f) {
  Expr out = *expr;
  bool changed = false;
  if (auto* column = std::get_if<ColumnExpr>(&out.node)) {
    const ColumnExpr mapped = f(*column);
    changed = mapped.index != column->index || mapped.id != column->id;
    *column = mapped;
  }
  for (ExprPtr* child : Children(out)) {
    if (*child == nullptr) {
      continue;
    }
    ExprPtr mapped = MapColumns(*child, f);
    if (mapped != *child) {
      *child = std::move(mapped);
      changed = true;
    }
  }
  return changed ? std::make_shared<const Expr>(std::move(out)) : expr;
}

void CollectColumns(const Expr& expr, std::vector<int>& out) {
  if (const auto* column = std::get_if<ColumnExpr>(&expr.node)) {
    out.push_back(column->index);
  }
  for (const ExprPtr* child : Children(expr)) {
    if (*child != nullptr) {
      CollectColumns(**child, out);
    }
  }
}

void CollectColumnIds(const Expr& expr, std::vector<ColumnId>& out) {
  if (const auto* column = std::get_if<ColumnExpr>(&expr.node)) {
    out.push_back(column->id);
  }
  for (const ExprPtr* child : Children(expr)) {
    if (*child != nullptr) {
      CollectColumnIds(**child, out);
    }
  }
}

std::string_view ToString(Function function) {
  switch (function) {
    case Function::kStrlen:
      return "strlen";
    case Function::kRegexpReplace:
      return "regexp_replace";
    case Function::kEpochMs:
      return "epoch_ms";
    case Function::kExtract:
      return "extract";
    case Function::kDateTrunc:
      return "date_trunc";
    case Function::kSubstring:
      return "substring";
    case Function::kRound:
      return "round";
    case Function::kAbs:
      return "abs";
    case Function::kUpper:
      return "upper";
    case Function::kLower:
      return "lower";
    case Function::kConcat:
      return "concat";
  }
  return "?";
}

std::string_view ToString(JoinKind kind) {
  switch (kind) {
    case JoinKind::kInner:
      return "INNER";
    case JoinKind::kLeft:
      return "LEFT";
    case JoinKind::kSemi:
      return "SEMI";
    case JoinKind::kAnti:
      return "ANTI";
    case JoinKind::kNullAwareAnti:
      return "NULL-AWARE ANTI";
    case JoinKind::kSingle:
      return "SINGLE";
    case JoinKind::kOneRow:
      return "ONE-ROW";
    case JoinKind::kFull:
      return "FULL";
    case JoinKind::kNullAwareMark:
      return "NULL-AWARE MARK";
    case JoinKind::kMark:
      return "MARK";
  }
  return "?";
}

std::string_view ToString(BuildSide side) {
  switch (side) {
    case BuildSide::kLeft:
      return "left";
    case BuildSide::kRight:
      return "right";
  }
  return "?";
}

std::string_view ToString(AggKind kind) {
  switch (kind) {
    case AggKind::kCountStar:
    case AggKind::kCount:
    case AggKind::kCountDistinct:
      return "COUNT";
    case AggKind::kSum:
      return "SUM";
    case AggKind::kAvg:
      return "AVG";
    case AggKind::kMin:
      return "MIN";
    case AggKind::kMax:
      return "MAX";
    case AggKind::kSumCounts:
      return "SUM_COUNTS";
    case AggKind::kStddevSamp:
      return "STDDEV_SAMP";
    case AggKind::kStddevPop:
      return "STDDEV_POP";
    case AggKind::kVarSamp:
      return "VAR_SAMP";
    case AggKind::kVarPop:
      return "VAR_POP";
    case AggKind::kSingleValue:
      return "SINGLE_VALUE";
  }
  return "?";
}

std::string ToString(const Constant& constant) {
  if (const auto* v = std::get_if<Int128>(&constant.value)) {
    if (constant.type == LogicalType::kTimestamp) {
      const auto micros = Int128ToInt64(*v);
      return micros.has_value() ? "TIMESTAMP '" + FormatTimestamp(*micros) + "'"
                                : "TIMESTAMP <" + Int128ToString(*v) + " microseconds>";
    }
    if (constant.type == LogicalType::kDecimal) {
      return FormatDecimal(*v, constant.type.width(), constant.type.scale());
    }
    if (constant.type != LogicalType::kDate) {
      return Int128ToString(*v);
    }
    const auto days = NarrowInt128<int32_t>(*v);
    return days.has_value() ? "DATE '" + FormatDate(*days) + "'"
                            : "DATE <" + Int128ToString(*v) + " days>";
  }
  if (const auto* d = std::get_if<double>(&constant.value)) {
    return std::format("{}", *d);
  }
  if (const auto* text = std::get_if<std::string>(&constant.value)) {
    return "'" + EscapeText(*text, '\'') + "'";
  }
  return "NULL";
}

arrow::Result<std::shared_ptr<arrow::Scalar>> ToArrowScalar(const Constant& constant) {
  const LogicalType type = constant.type;
  if (std::holds_alternative<std::monostate>(constant.value)) {
    return arrow::MakeNullScalar(ToArrow(type));
  }
  if (const auto* v = std::get_if<Int128>(&constant.value)) {
    switch (type.id()) {
      case LogicalType::kSmallInt:
        return IntegerScalar<arrow::Int16Scalar, int16_t>(*v, type);
      case LogicalType::kInteger:
        return IntegerScalar<arrow::Int32Scalar, int32_t>(*v, type);
      case LogicalType::kBigInt:
        return IntegerScalar<arrow::Int64Scalar, int64_t>(*v, type);
      case LogicalType::kUSmallInt:
        return IntegerScalar<arrow::UInt16Scalar, uint16_t>(*v, type);
      case LogicalType::kDate:
        return IntegerScalar<arrow::Date32Scalar, int32_t>(*v, type);
      case LogicalType::kHugeInt:
      case LogicalType::kDecimal:
        return DecimalScalar(*v, type);
      case LogicalType::kTimestamp: {
        const auto micros = Int128ToInt64(*v);
        if (!micros.has_value()) {
          break;
        }
        return std::make_shared<arrow::TimestampScalar>(*micros, arrow::TimeUnit::MICRO);
      }
      case LogicalType::kDouble:
      case LogicalType::kVarchar:
      case LogicalType::kBoolean:
        break;
    }
  } else if (const auto* d = std::get_if<double>(&constant.value)) {
    if (type == LogicalType::kDouble) {
      return std::make_shared<arrow::DoubleScalar>(*d);
    }
  } else if (const auto* text = std::get_if<std::string>(&constant.value);
             text != nullptr && type == LogicalType::kVarchar) {
    return std::make_shared<arrow::BinaryScalar>(arrow::Buffer::FromString(*text));
  }
  return arrow::Status::Invalid("a ", ToString(type), " constant holds a value of another type");
}

namespace {

// A set operation's formula as a tree (CheckSetFormula has passed).
struct SetTreeNode {
  SetTermKind kind = SetTermKind::kInput;
  std::size_t input = 0;
  std::vector<SetTreeNode> operands;
};

SetTreeNode SetTreeOf(const std::vector<SetTerm>& formula) {
  std::vector<SetTreeNode> stack;
  for (const SetTerm& term : formula) {
    if (term.kind == SetTermKind::kInput) {
      stack.push_back(SetTreeNode{.kind = term.kind, .input = term.input, .operands = {}});
      continue;
    }
    ANTB1_CHECK(term.operands <= stack.size());
    SetTreeNode node{.kind = term.kind, .input = 0, .operands = {}};
    const auto first = stack.end() - static_cast<std::ptrdiff_t>(term.operands);
    node.operands.assign(std::make_move_iterator(first), std::make_move_iterator(stack.end()));
    stack.erase(first, stack.end());
    stack.push_back(std::move(node));
  }
  ANTB1_CHECK(stack.size() == 1);
  return std::move(stack.front());
}

void MarkStarters(const SetTreeNode& node, std::vector<bool>& starters) {
  switch (node.kind) {
    case SetTermKind::kInput:
      starters.at(node.input) = true;
      return;
    case SetTermKind::kUnion:
      for (const SetTreeNode& operand : node.operands) {
        MarkStarters(operand, starters);
      }
      return;
    case SetTermKind::kIntersect:
    case SetTermKind::kIntersectAll:
    case SetTermKind::kExcept:
    case SetTermKind::kExceptAll:
      MarkStarters(node.operands.front(), starters);
      return;
  }
}

// `read`: whether the term above reads this term's count rather than its presence.
void MarkCounted(const SetTreeNode& node, bool read, std::vector<bool>& counted) {
  bool operands_read = false;
  switch (node.kind) {
    case SetTermKind::kInput:
      counted.at(node.input) = read;
      return;
    case SetTermKind::kExceptAll:
      operands_read = true;  // even for presence: max(X1 - X2, 0) > 0 needs the counts
      break;
    case SetTermKind::kIntersectAll:
      operands_read = read;  // [min(X1, X2)] is [X1] AND [X2]
      break;
    case SetTermKind::kUnion:
    case SetTermKind::kIntersect:
    case SetTermKind::kExcept:
      break;
  }
  for (const SetTreeNode& operand : node.operands) {
    MarkCounted(operand, operands_read, counted);
  }
}

std::string_view SetTermName(SetTermKind kind) {
  switch (kind) {
    case SetTermKind::kInput:
      return "";
    case SetTermKind::kUnion:
      return "UNION";
    case SetTermKind::kIntersect:
      return "INTERSECT";
    case SetTermKind::kIntersectAll:
      return "INTERSECT ALL";
    case SetTermKind::kExcept:
      return "EXCEPT";
    case SetTermKind::kExceptAll:
      return "EXCEPT ALL";
  }
  return "";
}

std::string SetTreeText(const SetTreeNode& node, bool nested) {
  if (node.kind == SetTermKind::kInput) {
    return std::to_string(node.input);
  }
  std::string text = nested ? "(" : "";
  for (std::size_t i = 0; i < node.operands.size(); ++i) {
    if (i > 0 || node.operands.size() == 1) {
      text += (i > 0 ? " " : "") + std::string(SetTermName(node.kind)) + " ";
    }
    text += SetTreeText(node.operands[i], true);
  }
  return text + (nested ? ")" : "");
}

}  // namespace

std::optional<std::string> CheckSetFormula(const std::vector<SetTerm>& formula,
                                           std::size_t inputs) {
  if (formula.empty()) {
    return "an empty formula";
  }
  std::size_t depth = 0;  // terms on the stack
  std::size_t next = 0;   // the input the next kInput must read
  for (std::size_t t = 0; t < formula.size(); ++t) {
    const SetTerm& term = formula[t];
    if (term.kind == SetTermKind::kInput) {
      if (term.input != next) {
        return std::format("term {} reads input {} where input {} comes next", t, term.input, next);
      }
      ++next;
      ++depth;
      continue;
    }
    if (term.operands == 0 || term.operands > depth) {
      return std::format("term {} has {} operands of the {} terms before it", t, term.operands,
                         depth);
    }
    depth -= term.operands - 1;
  }
  if (next != inputs) {
    return std::format("the formula reads {} of {} inputs", next, inputs);
  }
  if (depth != 1) {
    return std::format("the formula leaves {} terms, not one root", depth);
  }
  if (formula.back().kind == SetTermKind::kInput) {
    return std::string("the root is an input, not an operator");
  }
  return std::nullopt;
}

std::vector<bool> SetStarters(const std::vector<SetTerm>& formula, std::size_t inputs) {
  std::vector<bool> starters(inputs, false);
  MarkStarters(SetTreeOf(formula), starters);
  return starters;
}

std::vector<bool> SetCounted(const std::vector<SetTerm>& formula, std::size_t inputs) {
  std::vector<bool> counted(inputs, false);
  MarkCounted(SetTreeOf(formula), /*read=*/true, counted);
  return counted;
}

std::string SetFormulaText(const std::vector<SetTerm>& formula) {
  return SetTreeText(SetTreeOf(formula), false);
}

std::string_view NodeName(const LogicalNode& node) { return std::visit(NodeNameOf{}, node); }

SourceSpan SpanOf(const LogicalNode& node) {
  return std::visit([](const auto& n) { return n.span; }, node);
}

std::vector<LogicalNodePtr> InputsOf(const LogicalNode& node) {
  return std::visit(InputsOfNode{}, node);
}

LogicalNodePtr WithInputs(const LogicalNode& node, std::vector<LogicalNodePtr> inputs) {
  ANTB1_CHECK(inputs.size() == InputsOf(node).size());
  return std::visit(WithInputsOfNode{.inputs = inputs}, node);
}

namespace {

std::vector<ColumnId> CallIds(std::vector<ColumnId> ids, const std::vector<AggregateCall>& calls) {
  ids.reserve(ids.size() + calls.size());
  for (const AggregateCall& call : calls) {
    ids.push_back(call.id);
  }
  return ids;
}

// A grouping-sets node's output: its keys, its calls, its GROUPING columns.
std::vector<ColumnId> GroupingSetsIds(const GroupingSetsNode& node) {
  std::vector<ColumnId> ids = CallIds(node.key_ids, node.aggregates);
  ids.reserve(ids.size() + node.grouping.size());
  for (const GroupingCall& call : node.grouping) {
    ids.push_back(call.id);
  }
  return ids;
}

// The output ids of a join of `kind` over inputs with these output ids, and then `own` where the
// node defines a column of its own (a mark join's or a dependent join's `mark`; kNoColumnId for
// every other join, which defines none). One rule for both shapes of OutputIds: ADR 0023's "One
// output-id contract".
std::vector<ColumnId> JoinIds(JoinKind kind, std::vector<ColumnId> left,
                              const std::vector<ColumnId>& right, ColumnId own = kNoColumnId) {
  if (Traits(kind).outputs_right) {
    left.insert(left.end(), right.begin(), right.end());
  }
  if (own != kNoColumnId) {
    left.push_back(own);
  }
  return left;
}

// A positional physical plan may omit every output id. Rebasing onto a right-hand probe
// still has to skip the real columns of the left input, including unnamed ones.
struct PhysicalWidthOf {
  static std::size_t Width(const LogicalNodePtr& node) {
    return node ? std::visit(PhysicalWidthOf{}, *node) : 0;
  }
  std::size_t operator()(const ScanNode& n) const { return n.fields.size(); }
  std::size_t operator()(const RowCountNode& /*node*/) const { return 1; }
  std::size_t operator()(const ProjectNode& n) const { return n.columns.size(); }
  std::size_t operator()(const FilterNode& n) const { return Width(n.input); }
  std::size_t operator()(const SortNode& n) const { return Width(n.input); }
  std::size_t operator()(const LimitNode& n) const { return Width(n.input); }
  std::size_t operator()(const ComputeNode& n) const { return Width(n.input) + n.exprs.size(); }
  std::size_t operator()(const WindowNode& n) const { return Width(n.input) + n.calls.size(); }
  std::size_t operator()(const AggregateNode& n) const { return n.aggregates.size(); }
  std::size_t operator()(const GroupAggregateNode& n) const {
    return n.keys.size() + n.aggregates.size();
  }
  std::size_t operator()(const GroupingSetsNode& n) const {
    return n.keys.size() + n.aggregates.size() + n.grouping.size();
  }
  template <class Set>
    requires(std::same_as<Set, SetOperationNode> || std::same_as<Set, UnionAllNode>)
  std::size_t operator()(const Set& n) const {
    return n.columns.empty() ? 0 : n.columns.front().size();
  }
  template <class Join>
    requires(std::same_as<Join, JoinNode> || std::same_as<Join, DependentJoinNode>)
  std::size_t operator()(const Join& n) const {
    const auto traits = Traits(n.kind);
    return Width(n.left) + (traits.outputs_right ? Width(n.right) : 0) +
           static_cast<std::size_t>(traits.appends_mark);
  }
};

struct OutputIdsOf {
  std::vector<ColumnId> operator()(const ScanNode& node) const { return node.ids; }
  std::vector<ColumnId> operator()(const FilterNode& node) const { return OutputIds(*node.input); }
  std::vector<ColumnId> operator()(const WindowNode& node) const {
    std::vector<ColumnId> ids = OutputIds(*node.input);
    for (const WindowCall& call : node.calls) {
      ids.push_back(call.id);
    }
    return ids;
  }
  std::vector<ColumnId> operator()(const ComputeNode& node) const {
    std::vector<ColumnId> ids = OutputIds(*node.input);
    ids.insert(ids.end(), node.ids.begin(), node.ids.end());
    return ids;
  }
  std::vector<ColumnId> operator()(const ProjectNode& node) const { return node.ids; }
  std::vector<ColumnId> operator()(const AggregateNode& node) const {
    return CallIds({}, node.aggregates);
  }
  std::vector<ColumnId> operator()(const GroupAggregateNode& node) const {
    return CallIds(node.key_ids, node.aggregates);
  }
  std::vector<ColumnId> operator()(const SortNode& node) const { return OutputIds(*node.input); }
  std::vector<ColumnId> operator()(const LimitNode& node) const { return OutputIds(*node.input); }
  std::vector<ColumnId> operator()(const RowCountNode& node) const { return {node.id}; }
  std::vector<ColumnId> operator()(const JoinNode& node) const {
    return JoinIds(node.kind, OutputIds(*node.left), OutputIds(*node.right), node.mark);
  }
  std::vector<ColumnId> operator()(const DependentJoinNode& node) const {
    return JoinIds(node.kind, OutputIds(*node.left), OutputIds(*node.right), node.mark);
  }
  std::vector<ColumnId> operator()(const UnionAllNode& node) const { return node.ids; }
  std::vector<ColumnId> operator()(const SetOperationNode& node) const { return node.ids; }
  std::vector<ColumnId> operator()(const GroupingSetsNode& node) const {
    return GroupingSetsIds(node);
  }
};

// The ids a plan reads and the ids it defines, gathered over the whole tree. One overload per node
// type: a node type without one fails to compile, so a new node cannot silently hide a reference.
struct IdsOfNode {
  std::set<ColumnId>& reads;
  std::set<ColumnId>& defines;
  std::map<ColumnId, BoundColumn>* columns = nullptr;

  void Read(const BoundColumn& column) const {
    if (column.id != kNoColumnId) {
      reads.insert(column.id);
      if (columns != nullptr) {
        columns->try_emplace(column.id, column);
      }
    }
  }
  void Read(const std::optional<BoundColumn>& column) const {
    if (column.has_value()) {
      Read(*column);
    }
  }
  void Read(const ExprPtr& expr) const {
    if (expr == nullptr) {
      return;
    }
    if (columns != nullptr) {
      if (const auto* column = std::get_if<ColumnExpr>(&expr->node)) {
        Read(BoundColumn{.id = column->id, .name = expr->name, .type = expr->type});
      }
      for (const ExprPtr* child : Children(*expr)) {
        Read(*child);
      }
      return;
    }
    std::vector<ColumnId> ids;
    CollectColumnIds(*expr, ids);
    for (const ColumnId id : ids) {
      if (id != kNoColumnId) {
        reads.insert(id);
      }
    }
  }
  void Define(ColumnId id) const {
    if (id != kNoColumnId) {
      defines.insert(id);
    }
  }
  void Calls(const std::vector<AggregateCall>& calls) const {
    for (const AggregateCall& call : calls) {
      Read(call.arg);
      Define(call.id);
    }
  }

  void operator()(const ScanNode& node) const {
    for (const ColumnId id : node.ids) {
      Define(id);
    }
  }
  void operator()(const FilterNode& node) const {
    for (const Predicate& predicate : node.predicates) {
      Read(predicate.column);
      Read(predicate.other);
    }
  }
  void operator()(const WindowNode& node) const {
    for (const WindowCall& call : node.calls) {
      for (const BoundColumn& arg : call.arguments) {
        Read(arg);
      }
      for (const BoundColumn& key : call.partition_by) {
        Read(key);
      }
      for (const SortKey& key : call.order_by) {
        Read(key.column);
      }
      Define(call.id);
    }
  }
  void operator()(const ComputeNode& node) const {
    for (const ExprPtr& expr : node.exprs) {
      Read(expr);
    }
    for (const ColumnId id : node.ids) {
      Define(id);
    }
  }
  void operator()(const ProjectNode& node) const {
    for (std::size_t i = 0; i < node.columns.size(); ++i) {
      const bool constant = i < node.constants.size() && node.constants[i].has_value();
      if (!constant) {
        Read(node.columns[i]);
      }
    }
    for (const ColumnId id : node.ids) {
      Define(id);
    }
  }
  void operator()(const AggregateNode& node) const { Calls(node.aggregates); }
  void operator()(const GroupAggregateNode& node) const {
    for (const BoundColumn& key : node.keys) {
      Read(key);
    }
    for (const ColumnId id : node.key_ids) {
      Define(id);
    }
    Calls(node.aggregates);
  }
  void operator()(const SortNode& node) const {
    for (const SortKey& key : node.keys) {
      Read(key.column);
    }
  }
  void operator()(const LimitNode& /*node*/) const {}
  void operator()(const RowCountNode& node) const { Define(node.id); }
  void operator()(const JoinNode& node) const {
    for (const JoinKey& key : node.keys) {
      Read(key.left);
      Read(key.right);
    }
    for (const ExprPtr& conjunct : node.residual) {
      Read(conjunct);
    }
    Define(node.mark);
  }
  void operator()(const DependentJoinNode& node) const {
    if (node.membership.has_value()) {
      Read(node.membership->left);
      Read(node.membership->right);
    }
    Define(node.mark);
  }
  void operator()(const UnionAllNode& node) const {
    for (const std::vector<BoundColumn>& input : node.columns) {
      for (const BoundColumn& column : input) {
        Read(column);
      }
    }
    for (const ColumnId id : node.ids) {
      Define(id);
    }
  }
  void operator()(const SetOperationNode& node) const {
    for (const std::vector<BoundColumn>& input : node.columns) {
      for (const BoundColumn& column : input) {
        Read(column);
      }
    }
    for (const ColumnId id : node.ids) {
      Define(id);
    }
  }
  void operator()(const GroupingSetsNode& node) const {
    for (const BoundColumn& key : node.keys) {
      Read(key);
    }
    for (const ColumnId id : node.key_ids) {
      Define(id);
    }
    Calls(node.aggregates);
    for (const GroupingCall& call : node.grouping) {
      Define(call.id);
    }
  }
};

void CollectIds(const LogicalNode& node, IdsOfNode visitor) {
  std::visit(visitor, node);
  for (const LogicalNodePtr& input : InputsOf(node)) {
    if (input != nullptr) {
      CollectIds(*input, visitor);
    }
  }
}

std::string IdText(ColumnId id) { return std::format("#{}", std::to_underlying(id)); }

template <class Node>
LogicalNodePtr MakeNode(Node node) {
  return std::make_shared<const LogicalNode>(std::move(node));
}

// The walk of ResolvePositions and PositionMismatch: the plan rebuilt bottom-up with every index
// set from the ids, each node with its output ids. It remembers the first broken invariant and the
// first index that differs from its resolved position; its messages name node kinds, ids and
// positions only (they reach the logs of the data tests, which never show data).
class Resolver {
 public:
  struct Resolved {
    LogicalNodePtr node;        // the same pointer when nothing changed
    std::vector<ColumnId> ids;  // its output columns
  };

  // One overload of Visit per node type: a node type without one fails to compile.
  Resolved Walk(const LogicalNodePtr& node) {
    if (node == nullptr) {
      Fail("plan node without an input");
      return {};
    }
    return std::visit([&](const auto& n) { return Visit(node, n); }, *node);
  }

  void CheckOutput(const std::vector<OutputColumn>& output, const std::vector<ColumnId>& ids) {
    if (output.size() != ids.size()) {
      Fail(std::format("output: {} columns, but the root outputs {}", output.size(), ids.size()));
      return;
    }
    for (std::size_t i = 0; i < output.size(); ++i) {
      if (output[i].id != ids[i]) {
        Fail(std::format("output: column {} is {}, but the root outputs {}", i,
                         IdText(output[i].id), IdText(ids[i])));
        return;
      }
    }
  }

  [[nodiscard]] const std::optional<std::string>& failure() const { return failure_; }

  // The first broken invariant, else the first index that differs from its resolved position.
  [[nodiscard]] std::optional<std::string> Problem() const {
    return failure_.has_value() ? failure_ : difference_;
  }

 private:
  void Fail(std::string message) {
    if (!failure_.has_value()) {
      failure_ = std::move(message);
    }
  }

  // A column created by `node`: it has an id that no other column of the plan has.
  void Define(std::string_view node, ColumnId id) {
    if (id == kNoColumnId) {
      Fail(std::format("{}: a column without an id", node));
    } else if (!defined_.insert(id).second) {
      Fail(std::format("{}: column {} is defined twice", node, IdText(id)));
    }
  }

  void CheckSize(std::string_view node, std::string_view what, std::size_t ids,
                 std::size_t columns) {
    if (ids != columns) {
      Fail(std::format("{}: {} ids for {} {}", node, ids, columns, what));
    }
  }

  // Sets `index` to the position of `id` among the ids the reference reads; true when it changed.
  bool Resolve(std::string_view node, int& index, ColumnId id, const std::vector<ColumnId>& ids) {
    if (id == kNoColumnId) {
      Fail(std::format("{}: a reference without an id", node));
      return false;
    }
    // Its own input's ids, or, for a free variable anywhere inside a dependent join's right input,
    // the left input's ids that the dependent join bound for that subtree (ADR 0023). Innermost
    // binding first, as the binder resolves an outer reference innermost first.
    const std::vector<ColumnId>* read = &ids;
    auto first = std::ranges::find(ids, id);
    if (first == ids.end()) {
      for (std::size_t depth = bound_.size(); depth > 0; --depth) {
        const std::vector<ColumnId>& frame = bound_[depth - 1];
        if (const auto outer = std::ranges::find(frame, id); outer != frame.end()) {
          read = &frame;
          first = outer;
          break;
        }
      }
    }
    if (first == read->end()) {
      Fail(std::format("{}: column {} is not in its input", node, IdText(id)));
      return false;
    }
    if (std::ranges::find(std::next(first), read->end(), id) != read->end()) {
      Fail(std::format("{}: column {} is in its input twice", node, IdText(id)));
      return false;
    }
    const auto position = Narrow<int>(first - read->begin());
    if (position == index) {
      return false;
    }
    if (!difference_.has_value()) {
      difference_ =
          std::format("{}: column {} is at {}, not {}", node, IdText(id), position, index);
    }
    index = position;
    return true;
  }

  bool Resolve(std::string_view node, BoundColumn& column, const std::vector<ColumnId>& ids) {
    return Resolve(node, column.index, column.id, ids);
  }

  bool Resolve(std::string_view node, std::optional<BoundColumn>& column,
               const std::vector<ColumnId>& ids) {
    return column.has_value() && Resolve(node, *column, ids);
  }

  Resolved Visit(const LogicalNodePtr& self, const ScanNode& scan) {
    CheckSize("Scan", "fields", scan.ids.size(), scan.fields.size());
    for (const ColumnId id : scan.ids) {
      Define("Scan", id);
    }
    return {.node = self, .ids = scan.ids};
  }

  Resolved Visit(const LogicalNodePtr& self, const FilterNode& filter) {
    Resolved input = Walk(filter.input);
    FilterNode out = filter;
    bool changed = input.node != filter.input;
    out.input = input.node;
    for (Predicate& predicate : out.predicates) {
      if (Resolve("Filter", predicate.column, input.ids)) {
        changed = true;
      }
      if (Resolve("Filter", predicate.other, input.ids)) {
        changed = true;
      }
    }
    return {.node = changed ? MakeNode(std::move(out)) : self, .ids = std::move(input.ids)};
  }

  Resolved Visit(const LogicalNodePtr& self, const WindowNode& window) {
    Resolved input = Walk(window.input);
    WindowNode out = window;
    bool changed = input.node != window.input;
    out.input = input.node;
    std::vector<ColumnId> ids = input.ids;
    for (WindowCall& call : out.calls) {
      for (BoundColumn& arg : call.arguments) {
        changed = Resolve("Window", arg, input.ids) || changed;
      }
      for (BoundColumn& key : call.partition_by) {
        changed = Resolve("Window", key, input.ids) || changed;
      }
      for (SortKey& key : call.order_by) {
        changed = Resolve("Window", key.column, input.ids) || changed;
      }
      Define("Window", call.id);
      ids.push_back(call.id);
    }
    return {.node = changed ? MakeNode(std::move(out)) : self, .ids = std::move(ids)};
  }

  Resolved Visit(const LogicalNodePtr& self, const ComputeNode& compute) {
    Resolved input = Walk(compute.input);
    CheckSize("Compute", "expressions", compute.ids.size(), compute.exprs.size());
    ComputeNode out = compute;
    bool changed = input.node != compute.input;
    out.input = input.node;
    for (ExprPtr& expr : out.exprs) {
      if (expr == nullptr) {
        Fail("Compute without an expression");
        continue;
      }
      ExprPtr resolved = MapColumns(expr, [&](const ColumnExpr& column) {
        ColumnExpr leaf = column;
        Resolve("Compute", leaf.index, leaf.id, input.ids);
        return leaf;
      });
      if (resolved != expr) {
        expr = std::move(resolved);
        changed = true;
      }
    }
    for (const ColumnId id : compute.ids) {
      Define("Compute", id);
    }
    std::vector<ColumnId> ids = std::move(input.ids);
    ids.insert(ids.end(), compute.ids.begin(), compute.ids.end());
    return {.node = changed ? MakeNode(std::move(out)) : self, .ids = std::move(ids)};
  }

  Resolved Visit(const LogicalNodePtr& self, const ProjectNode& project) {
    Resolved input = Walk(project.input);
    CheckSize("Project", "columns", project.ids.size(), project.columns.size());
    ProjectNode out = project;
    bool changed = input.node != project.input;
    out.input = input.node;
    for (std::size_t i = 0; i < out.columns.size(); ++i) {
      const bool constant = i < out.constants.size() && out.constants[i].has_value();
      if (!constant && Resolve("Project", out.columns[i], input.ids)) {
        changed = true;
      }
      // A column that keeps the id it reads passes it through; any other is a new column.
      if (i < project.ids.size() &&
          (project.ids[i] != project.columns[i].id || project.ids[i] == kNoColumnId)) {
        Define("Project", project.ids[i]);
      }
    }
    return {.node = changed ? MakeNode(std::move(out)) : self, .ids = project.ids};
  }

  Resolved Visit(const LogicalNodePtr& self, const AggregateNode& aggregate) {
    Resolved input = Walk(aggregate.input);
    AggregateNode out = aggregate;
    bool changed = input.node != aggregate.input;
    out.input = input.node;
    for (AggregateCall& call : out.aggregates) {
      if (Resolve("Aggregate", call.arg, input.ids)) {
        changed = true;
      }
      Define("Aggregate", call.id);
    }
    return {.node = changed ? MakeNode(std::move(out)) : self,
            .ids = CallIds({}, aggregate.aggregates)};
  }

  Resolved Visit(const LogicalNodePtr& self, const GroupAggregateNode& group) {
    Resolved input = Walk(group.input);
    CheckSize("GroupAggregate", "keys", group.key_ids.size(), group.keys.size());
    GroupAggregateNode out = group;
    bool changed = input.node != group.input;
    out.input = input.node;
    for (BoundColumn& key : out.keys) {
      if (Resolve("GroupAggregate", key, input.ids)) {
        changed = true;
      }
    }
    for (const ColumnId id : group.key_ids) {
      Define("GroupAggregate", id);
    }
    for (AggregateCall& call : out.aggregates) {
      if (Resolve("GroupAggregate", call.arg, input.ids)) {
        changed = true;
      }
      Define("GroupAggregate", call.id);
    }
    return {.node = changed ? MakeNode(std::move(out)) : self,
            .ids = CallIds(group.key_ids, group.aggregates)};
  }

  Resolved Visit(const LogicalNodePtr& self, const GroupingSetsNode& node) {
    Resolved input = Walk(node.input);
    CheckSize("GroupingSets", "keys", node.key_ids.size(), node.keys.size());
    if (node.sets.empty()) {
      Fail("GroupingSets: no sets");
    }
    for (const std::vector<std::size_t>& set : node.sets) {
      for (std::size_t i = 0; i < set.size(); ++i) {
        if (set[i] >= node.keys.size()) {
          Fail(std::format("GroupingSets: key {} of a set, of {} keys", set[i], node.keys.size()));
        } else if (i > 0 && set[i] <= set[i - 1]) {
          Fail("GroupingSets: a set's keys are not ascending and distinct");
        }
      }
    }
    GroupingSetsNode out = node;
    bool changed = input.node != node.input;
    out.input = input.node;
    for (BoundColumn& key : out.keys) {
      if (Resolve("GroupingSets", key, input.ids)) {
        changed = true;
      }
    }
    for (const ColumnId id : node.key_ids) {
      Define("GroupingSets", id);
    }
    for (AggregateCall& call : out.aggregates) {
      if (Resolve("GroupingSets", call.arg, input.ids)) {
        changed = true;
      }
      Define("GroupingSets", call.id);
    }
    for (const GroupingCall& call : node.grouping) {
      if (call.args.empty() || call.args.size() >= 64) {
        Fail(std::format("GroupingSets: GROUPING of {} arguments", call.args.size()));
      }
      for (const std::size_t arg : call.args) {
        if (arg >= node.keys.size()) {
          Fail(std::format("GroupingSets: GROUPING of key {}, of {} keys", arg, node.keys.size()));
        }
      }
      Define("GroupingSets", call.id);
    }
    return {.node = changed ? MakeNode(std::move(out)) : self, .ids = GroupingSetsIds(node)};
  }

  Resolved Visit(const LogicalNodePtr& self, const SortNode& sort) {
    Resolved input = Walk(sort.input);
    SortNode out = sort;
    bool changed = input.node != sort.input;
    out.input = input.node;
    for (SortKey& key : out.keys) {
      if (Resolve("Sort", key.column, input.ids)) {
        changed = true;
      }
    }
    return {.node = changed ? MakeNode(std::move(out)) : self, .ids = std::move(input.ids)};
  }

  Resolved Visit(const LogicalNodePtr& self, const LimitNode& limit) {
    Resolved input = Walk(limit.input);
    if (input.node == limit.input) {
      return {.node = self, .ids = std::move(input.ids)};
    }
    LimitNode out = limit;
    out.input = input.node;
    return {.node = MakeNode(std::move(out)), .ids = std::move(input.ids)};
  }

  Resolved Visit(const LogicalNodePtr& self, const RowCountNode& count) {
    Define("RowCount", count.id);
    return {.node = self, .ids = {count.id}};
  }

  // Keys resolve against their own input, residual columns against the left input's ids, then
  // the right input's.
  Resolved Visit(const LogicalNodePtr& self, const JoinNode& join) {
    Resolved left = Walk(join.left);
    Resolved right = Walk(join.right);
    const JoinKindTraits traits = Traits(join.kind);
    if (traits.one_row && !join.keys.empty()) {
      Fail(std::format("Join: {} join with {} keys", ToString(join.kind), join.keys.size()));
    } else if (!traits.one_row && !traits.nested_loop && join.keys.empty()) {
      Fail(std::format("Join: {} join without keys", ToString(join.kind)));
    }
    if ((join.mark != kNoColumnId) != traits.appends_mark) {
      Fail(std::format("Join: {} join {} a mark", ToString(join.kind),
                       traits.appends_mark ? "without" : "with"));
    }
    if (!traits.residuals && !join.residual.empty()) {
      Fail(std::format("Join: {} join with a residual", ToString(join.kind)));
    }
    if (join.build == BuildSide::kLeft &&
        (traits.one_row || traits.pads_left || traits.appends_mark || traits.single_match)) {
      // Every other kind may build on either input in a plan since ADR 0026's C2b (the executor
      // runs those whose traits say `may_build_left`); a one-row join may not, because its right
      // input is the single-row side by definition, and nor may one that pads its left input's
      // columns (FULL, ADR 0037's OJ2), whose build-emitting sink runs on a right build only, or a
      // mark join, which marks each left row as it probes (ADR 0041's decision 13).
      Fail(std::format("Join: {} join builds on its left input", ToString(join.kind)));
    }
    if (traits.null_aware && std::ranges::any_of(join.keys, &JoinKey::null_equal)) {
      Fail(std::format("Join: {} join with a NULL-equal key", ToString(join.kind)));
    }
    JoinNode out = join;
    bool changed = left.node != join.left || right.node != join.right;
    out.left = left.node;
    out.right = right.node;
    for (JoinKey& key : out.keys) {
      if (key.left.type != key.right.type) {
        Fail(std::format("Join: key {} = {} has two types, {} and {}", IdText(key.left.id),
                         IdText(key.right.id), ToString(key.left.type), ToString(key.right.type)));
      }
      if (Resolve("Join", key.left, left.ids)) {
        changed = true;
      }
      if (Resolve("Join", key.right, right.ids)) {
        changed = true;
      }
    }
    std::vector<ColumnId> both = left.ids;
    both.insert(both.end(), right.ids.begin(), right.ids.end());
    for (ExprPtr& conjunct : out.residual) {
      if (conjunct == nullptr) {
        Fail("Join without its residual expression");
        continue;
      }
      if (conjunct->type != LogicalType::kBoolean) {
        Fail(std::format("Join: a residual of type {}", ToString(conjunct->type)));
      }
      ExprPtr resolved = MapColumns(conjunct, [&](const ColumnExpr& column) {
        ColumnExpr leaf = column;
        Resolve("Join", leaf.index, leaf.id, both);
        return leaf;
      });
      if (resolved != conjunct) {
        conjunct = std::move(resolved);
        changed = true;
      }
    }
    if (join.mark != kNoColumnId) {
      Define("Join", join.mark);
    }
    return {.node = changed ? MakeNode(std::move(out)) : self,
            .ids = JoinIds(join.kind, std::move(left.ids), right.ids, join.mark)};
  }

  Resolved Visit(const LogicalNodePtr& self, const DependentJoinNode& join) {
    switch (join.kind) {
      case JoinKind::kSemi:
      case JoinKind::kAnti:
      case JoinKind::kSingle:
      case JoinKind::kOneRow:
      case JoinKind::kMark:
        break;
      case JoinKind::kNullAwareMark:
        if (!join.membership.has_value()) {
          Fail("DependentJoin: a membership mark has no membership operands");
        }
        break;
      case JoinKind::kInner:
      case JoinKind::kLeft:
      case JoinKind::kNullAwareAnti:
      case JoinKind::kFull:
        // A correlation is a predicate of the right input. These kinds cannot consume it.
        Fail(std::format("DependentJoin: a {} dependent join", ToString(join.kind)));
        break;
    }
    if ((join.mark != kNoColumnId) != Traits(join.kind).appends_mark) {
      Fail(std::format("DependentJoin: {} dependent join {} a mark", ToString(join.kind),
                       Traits(join.kind).appends_mark ? "without" : "with"));
    }
    Resolved left = Walk(join.left);
    // The left input's columns are the right input's free variables, bound for that subtree only:
    // every node of the right input may read them, and no node outside it may.
    bound_.push_back(left.ids);
    Resolved right = Walk(join.right);
    bound_.pop_back();
    if (join.mark != kNoColumnId) {
      Define("DependentJoin", join.mark);
    }
    DependentJoinNode out = join;
    bool changed = left.node != join.left || right.node != join.right;
    if (out.membership.has_value()) {
      if (join.kind != JoinKind::kSemi && join.kind != JoinKind::kAnti &&
          join.kind != JoinKind::kNullAwareMark) {
        Fail("DependentJoin: membership requires a semi, anti or null-aware mark join");
      }
      changed |= Resolve("DependentJoin membership probe", out.membership->left, left.ids);
      changed |= Resolve("DependentJoin membership item", out.membership->right, right.ids);
    }
    out.left = left.node;
    out.right = right.node;
    return {.node = changed ? MakeNode(std::move(out)) : self,
            .ids = JoinIds(join.kind, std::move(left.ids), right.ids, join.mark)};
  }

  // Each input's columns resolve against that input's ids alone, and column i has one type in every
  // input. The union's ids are defined after its inputs are walked, so an input's id reused as one
  // is defined twice: a union passes no column through (ADR 0036). One input is a union whose other
  // branches the optimizer ruled out (ADR 0036's X7a): it stays a union, so nothing under it is
  // shared.
  Resolved Visit(const LogicalNodePtr& self, const UnionAllNode& node) {
    if (node.inputs.empty()) {
      Fail(std::format("UnionAll: {} inputs", node.inputs.size()));
    }
    if (node.columns.size() != node.inputs.size()) {
      Fail(std::format("UnionAll: {} column lists for {} inputs", node.columns.size(),
                       node.inputs.size()));
    }
    UnionAllNode out = node;
    bool changed = false;
    for (std::size_t k = 0; k < node.inputs.size(); ++k) {
      Resolved input = Walk(node.inputs[k]);
      changed = changed || input.node != node.inputs[k];
      out.inputs[k] = input.node;
      if (k >= out.columns.size()) {
        continue;
      }
      CheckSize("UnionAll", "columns", node.ids.size(), out.columns[k].size());
      for (std::size_t i = 0; i < out.columns[k].size(); ++i) {
        BoundColumn& column = out.columns[k][i];
        if (Resolve("UnionAll", column, input.ids)) {
          changed = true;
        }
        if (i < out.columns[0].size() && column.type != out.columns[0][i].type) {
          Fail(std::format("UnionAll: column {} is {} in input 0 and {} in input {}", i,
                           ToString(out.columns[0][i].type), ToString(column.type), k));
        }
      }
    }
    for (const ColumnId id : node.ids) {
      Define("UnionAll", id);
    }
    return {.node = changed ? MakeNode(std::move(out)) : self, .ids = node.ids};
  }

  // As a union's (above), and its formula must be one tree over its inputs (CheckSetFormula).
  Resolved Visit(const LogicalNodePtr& self, const SetOperationNode& node) {
    if (node.inputs.empty()) {
      Fail(std::format("SetOperation: {} inputs", node.inputs.size()));
    }
    if (node.columns.size() != node.inputs.size()) {
      Fail(std::format("SetOperation: {} column lists for {} inputs", node.columns.size(),
                       node.inputs.size()));
    }
    if (const std::optional<std::string> formula =
            CheckSetFormula(node.formula, node.inputs.size())) {
      Fail("SetOperation: " + *formula);
    }
    SetOperationNode out = node;
    bool changed = false;
    for (std::size_t k = 0; k < node.inputs.size(); ++k) {
      Resolved input = Walk(node.inputs[k]);
      changed = changed || input.node != node.inputs[k];
      out.inputs[k] = input.node;
      if (k >= out.columns.size()) {
        continue;
      }
      CheckSize("SetOperation", "columns", node.ids.size(), out.columns[k].size());
      for (std::size_t i = 0; i < out.columns[k].size(); ++i) {
        BoundColumn& column = out.columns[k][i];
        if (Resolve("SetOperation", column, input.ids)) {
          changed = true;
        }
        if (i < out.columns[0].size() && column.type != out.columns[0][i].type) {
          Fail(std::format("SetOperation: column {} is {} in input 0 and {} in input {}", i,
                           ToString(out.columns[0][i].type), ToString(column.type), k));
        }
      }
    }
    for (const ColumnId id : node.ids) {
      Define("SetOperation", id);
    }
    return {.node = changed ? MakeNode(std::move(out)) : self, .ids = node.ids};
  }

  std::set<ColumnId> defined_;
  // One frame per dependent join on the path to the node being walked: the ids its left input
  // outputs, which its right input may read as free variables. Empty outside a right input, so a
  // plan without a dependent join resolves exactly as it did before (ADR 0023).
  std::vector<std::vector<ColumnId>> bound_;
  std::optional<std::string> failure_;
  std::optional<std::string> difference_;
};

}  // namespace

std::vector<ColumnId> OutputIds(const LogicalNode& node) { return std::visit(OutputIdsOf{}, node); }

const ProjectNode* DirectProject(const LogicalNodePtr& node) {
  const auto* project = std::get_if<ProjectNode>(node.get());
  if (project == nullptr || project->columns.size() != project->ids.size() ||
      std::ranges::any_of(project->constants,
                          [](const auto& constant) { return constant.has_value(); })) {
    return nullptr;
  }
  return project;
}

LogicalNodePtr FilterGroupedProbe(const FilterNode& filter, GroupedProbeFilterMode mode,
                                  std::string_view* refusal) {
  if (refusal != nullptr) {
    *refusal = {};
  }
  const auto reject = [refusal](std::string_view reason) -> LogicalNodePtr {
    if (refusal != nullptr) {
      *refusal = reason;
    }
    return {};
  };
  const auto* join = std::get_if<JoinNode>(filter.input.get());
  if (join == nullptr || join->kind != JoinKind::kInner || !join->residual.empty() || !join->left ||
      !join->right || filter.predicates.empty()) {
    return reject("join_shape");
  }
  // Preserve the build and the complete aggregation. An empty build still skips this probe.
  const bool build_left = join->build == BuildSide::kLeft;
  const auto& probe = build_left ? join->right : join->left;
  const auto* group = std::get_if<GroupAggregateNode>(probe.get());
  if (group == nullptr || group->key_ids.size() != group->keys.size()) {
    return reject("grouped_input");
  }
  const bool physical = mode == GroupedProbeFilterMode::kPhysical;
  const auto ids = OutputIds(*probe);
  const std::size_t offset = physical && build_left ? PhysicalWidthOf::Width(join->left) : 0;
  std::vector<Predicate> predicates = filter.predicates;
  for (auto& p : predicates) {
    if (p.kind != Predicate::Kind::kCompare || !p.column || p.other ||
        p.column->id == kNoColumnId) {
      return reject("comparison_shape");
    }
    const auto at = std::ranges::find(ids, p.column->id);
    if (at == ids.end()) {
      return reject("outside_group");
    }
    const auto slot = Narrow<std::size_t>(at - ids.begin());
    if (physical && !std::cmp_equal(p.column->index, offset + slot)) {
      return reject("stale_position");
    }
    if (slot < group->keys.size()) {
      if (!physical || !IsIntegerOrDateEquality(p) || p.column->type != group->keys[slot].type) {
        return reject("group_key_comparison");
      }
    } else {
      const auto type = group->aggregates[slot - group->keys.size()].type;
      // Bound constant comparisons are total, including a DECIMAL compared in DOUBLE. Check
      // hand-built predicates too: a malformed constant could otherwise escape an Open error
      // when an empty join build skips the probe.
      if (p.column->type != type ||
          (p.constant.type != type && !ComparesDecimalInDouble(*p.column, p.constant))) {
        return reject("aggregate_type");
      }
    }
    if (!ToArrowScalar(p.constant).ok()) {
      return reject("invalid_constant");
    }
    p.column->index = Narrow<int>(slot);
  }
  JoinNode out = *join;
  (build_left ? out.right : out.left) = std::make_shared<const LogicalNode>(
      FilterNode{.input = probe, .predicates = std::move(predicates), .span = filter.span});
  return std::make_shared<const LogicalNode>(std::move(out));
}

ColumnId MaxColumnId(const LogicalNode& node) {
  std::set<ColumnId> reads;
  std::set<ColumnId> defines;
  CollectIds(node, IdsOfNode{.reads = reads, .defines = defines});
  const ColumnId read = reads.empty() ? kNoColumnId : *reads.rbegin();
  const ColumnId defined = defines.empty() ? kNoColumnId : *defines.rbegin();
  return std::max(read, defined);
}

std::vector<ColumnId> FreeVariables(const LogicalNode& node) {
  std::set<ColumnId> reads;
  std::set<ColumnId> defines;
  CollectIds(node, IdsOfNode{.reads = reads, .defines = defines});
  std::vector<ColumnId> free;
  std::ranges::set_difference(reads, defines, std::back_inserter(free));
  return free;
}

std::vector<BoundColumn> DescribeFreeVariables(const LogicalNode& node) {
  std::set<ColumnId> reads;
  std::set<ColumnId> defines;
  std::map<ColumnId, BoundColumn> columns;
  CollectIds(node, IdsOfNode{.reads = reads, .defines = defines, .columns = &columns});
  std::vector<BoundColumn> free;
  for (auto& [id, column] : columns) {
    if (!defines.contains(id)) {
      free.push_back(std::move(column));
    }
  }
  return free;
}

namespace {

// CloneWithFreshIds, one overload per node type so that a node type without one fails to compile,
// as every walk of a plan does. The map carries each id the subtree defines to the id that stands
// for it in the clone; inputs are cloned first, so a node's reads find whatever its inputs minted,
// and an id the map does not hold is read from outside the subtree and left alone.
//
// It mirrors IdsOfNode above: a site that Defines there Mints here, and a site that Reads there
// Renames. The two have to agree, and they are a screen apart for that reason.
struct FreshIds {
  std::map<ColumnId, ColumnId>* renamed;
  ColumnId* last_id;

  ColumnId Mint(ColumnId id) const {
    if (id == kNoColumnId || last_id == nullptr) {
      return id;
    }
    *last_id = ColumnId{std::to_underlying(*last_id) + 1};
    renamed->insert_or_assign(id, *last_id);  // assign, so the map agrees with what the node holds
    return *last_id;
  }
  void Rename(BoundColumn& column) const {
    if (const auto it = renamed->find(column.id); it != renamed->end()) {
      column.id = it->second;
    }
  }
  void Rename(std::optional<BoundColumn>& column) const {
    if (column.has_value()) {
      Rename(*column);
    }
  }
  [[nodiscard]] ExprPtr Renamed(const ExprPtr& expr) const {
    if (expr == nullptr) {
      return expr;
    }
    return MapColumns(expr, [this](const ColumnExpr& read) {
      ColumnExpr column = read;
      if (const auto it = renamed->find(column.id); it != renamed->end()) {
        column.id = it->second;
      }
      return column;
    });
  }
  void Calls(std::vector<AggregateCall>& calls) const {
    for (AggregateCall& call : calls) {
      Rename(call.arg);
      call.id = Mint(call.id);
    }
  }

  LogicalNode operator()(ScanNode node) const {
    for (ColumnId& id : node.ids) {
      id = Mint(id);
    }
    return node;
  }
  LogicalNode operator()(FilterNode node) const {
    for (Predicate& predicate : node.predicates) {
      Rename(predicate.column);
      Rename(predicate.other);
    }
    // The clone's columns are not the original's, so a set recorded against those ids describes
    // nothing here: dropped rather than renamed, because `needed_above` is what some node ABOVE
    // reads and this clone has no such node yet -- renaming would assert a demand that does not
    // exist. Its consumers treat std::nullopt as "nothing recorded" and keep every column, and
    // Prune records it again for whatever plan the clone ends up in. Nothing clones after Prune
    // today, so this is the hazard the field's own comment names rather than one in flight.
    node.needed_above.reset();
    return node;
  }
  LogicalNode operator()(WindowNode node) const {
    for (WindowCall& call : node.calls) {
      for (BoundColumn& arg : call.arguments) {
        Rename(arg);
      }
      for (BoundColumn& key : call.partition_by) {
        Rename(key);
      }
      for (SortKey& key : call.order_by) {
        Rename(key.column);
      }
      call.id = Mint(call.id);
    }
    return node;
  }
  LogicalNode operator()(ComputeNode node) const {
    for (ExprPtr& expr : node.exprs) {
      expr = Renamed(expr);
    }
    for (ColumnId& id : node.ids) {
      id = Mint(id);
    }
    return node;
  }
  LogicalNode operator()(ProjectNode node) const {
    for (std::size_t i = 0; i < node.columns.size(); ++i) {
      const ColumnId read = node.columns[i].id;
      Rename(node.columns[i]);  // a constant column reads nothing, so renaming it does nothing
      if (i >= node.ids.size()) {
        continue;
      }
      // **A column that keeps the id it reads passes it through**, which is the rule
      // ResolvePositions applies (it Defines only the others), so the clone has to pass the
      // *renamed* id through rather than mint a second definition of it. Minting here instead
      // would leave the clone's Project outputting an id that nothing above it was renamed to.
      node.ids[i] =
          node.ids[i] == read && read != kNoColumnId ? node.columns[i].id : Mint(node.ids[i]);
    }
    return node;
  }
  LogicalNode operator()(AggregateNode node) const {
    Calls(node.aggregates);
    return node;
  }
  LogicalNode operator()(GroupAggregateNode node) const {
    for (BoundColumn& key : node.keys) {
      Rename(key);
    }
    for (ColumnId& id : node.key_ids) {
      id = Mint(id);
    }
    Calls(node.aggregates);
    return node;
  }
  LogicalNode operator()(SortNode node) const {
    for (SortKey& key : node.keys) {
      Rename(key.column);
    }
    return node;
  }
  LogicalNode operator()(LimitNode node) const { return node; }
  LogicalNode operator()(RowCountNode node) const {
    node.id = Mint(node.id);
    return node;
  }
  LogicalNode operator()(JoinNode node) const {
    for (JoinKey& key : node.keys) {
      Rename(key.left);
      Rename(key.right);
    }
    for (ExprPtr& conjunct : node.residual) {
      conjunct = Renamed(conjunct);
    }
    node.mark = Mint(node.mark);
    return node;
  }
  LogicalNode operator()(DependentJoinNode node) const {
    if (node.membership.has_value()) {
      Rename(node.membership->left);
      Rename(node.membership->right);
    }
    node.mark = Mint(node.mark);
    return node;
  }
  LogicalNode operator()(UnionAllNode node) const {
    for (std::vector<BoundColumn>& input : node.columns) {
      for (BoundColumn& column : input) {
        Rename(column);
      }
    }
    for (ColumnId& id : node.ids) {
      id = Mint(id);  // never passed through, as ResolvePositions Defines every one
    }
    return node;
  }
  LogicalNode operator()(SetOperationNode node) const {
    for (std::vector<BoundColumn>& input : node.columns) {
      for (BoundColumn& column : input) {
        Rename(column);
      }
    }
    for (ColumnId& id : node.ids) {
      id = Mint(id);  // new columns, as a union's
    }
    return node;
  }
  LogicalNode operator()(GroupingSetsNode node) const {
    for (BoundColumn& key : node.keys) {
      Rename(key);
    }
    for (ColumnId& id : node.key_ids) {
      id = Mint(id);
    }
    Calls(node.aggregates);
    for (GroupingCall& call : node.grouping) {
      call.id = Mint(call.id);
    }
    return node;
  }
};

LogicalNodePtr Cloned(const LogicalNodePtr& node, std::map<ColumnId, ColumnId>& renamed,
                      ColumnId* last_id) {
  if (node == nullptr) {
    return node;
  }
  // The inputs first: a node reads what they define, so their new ids have to be in the map before
  // this node's reads are renamed. For a dependent join that also binds its right input's free
  // variables to the clone's left input, since the left is cloned first.
  std::vector<LogicalNodePtr> inputs;
  for (const LogicalNodePtr& input : InputsOf(*node)) {
    inputs.push_back(Cloned(input, renamed, last_id));
  }
  const LogicalNode here = std::visit(FreshIds{.renamed = &renamed, .last_id = last_id}, *node);
  return inputs.empty() ? MakeNode(here) : WithInputs(here, std::move(inputs));
}

}  // namespace

LogicalNodePtr CloneWithFreshIds(const LogicalNodePtr& node, ColumnId& last_id) {
  std::map<ColumnId, ColumnId> renamed;
  return Cloned(node, renamed, &last_id);
}

LogicalNodePtr RebindFreeColumns(const LogicalNodePtr& node,
                                 std::map<ColumnId, ColumnId> bindings) {
  return Cloned(node, bindings, nullptr);
}

bool HasResolvableColumns(const LogicalNodePtr& root, const std::vector<OutputColumn>* output) {
  Resolver resolver;
  const auto resolved = resolver.Walk(root);
  if (output != nullptr) {
    resolver.CheckOutput(*output, resolved.ids);
  }
  return !resolver.failure().has_value();
}

bool HasResolvedPositions(const LogicalNodePtr& root) {
  Resolver resolver;
  resolver.Walk(root);
  return !resolver.Problem().has_value();
}

LogicalNodePtr ResolveSubtreePositions(const LogicalNodePtr& node, std::source_location location) {
  if (node == nullptr) {
    return nullptr;
  }
  Resolver resolver;
  Resolver::Resolved root = resolver.Walk(node);
  if (resolver.failure().has_value()) {
    internal::CheckFailed(resolver.failure()->c_str(), location);
  }
  return root.node;
}

LogicalPlan ResolvePositions(const LogicalPlan& plan, std::source_location location) {
  if (plan.root == nullptr) {
    return plan;
  }
  Resolver resolver;
  Resolver::Resolved root = resolver.Walk(plan.root);
  resolver.CheckOutput(plan.output, root.ids);
  if (resolver.failure().has_value()) {
    // A programming error: see PositionMismatch.
    internal::CheckFailed(resolver.failure()->c_str(), location);
  }
  return LogicalPlan{.root = std::move(root.node), .output = plan.output};
}

const SortNode* FullyOrderedJoin(const LogicalPlan& plan, bool allow_filters) {
  const auto* output = std::get_if<ProjectNode>(plan.root.get());
  if (output == nullptr ||
      (!output->constants.empty() && output->constants.size() != output->columns.size())) {
    return nullptr;
  }
  const auto* limit = std::get_if<LimitNode>(output->input.get());
  if (limit != nullptr && limit->limit == 0) {
    return nullptr;
  }
  const auto* sort =
      std::get_if<SortNode>(limit != nullptr ? limit->input.get() : output->input.get());
  if (sort == nullptr) {
    return nullptr;
  }
  const LogicalNode* input = sort->input.get();
  while (const auto* filter = allow_filters ? std::get_if<FilterNode>(input) : nullptr) {
    input = filter->input.get();
  }
  if (std::get_if<JoinNode>(input) == nullptr) {
    return nullptr;
  }
  // Sort consumes the whole candidate before emitting anything. Cover all observable values
  // as well: changing a hash join's keys can change the choice among otherwise tied rows.
  for (const auto& column : output->columns) {
    if (column.id != kNoColumnId && !std::ranges::any_of(sort->keys, [&](const SortKey& key) {
          return key.column.id == column.id;
        })) {
      return nullptr;
    }
  }
  return sort;
}

std::optional<std::string> PositionMismatch(const LogicalPlan& plan) {
  if (plan.root == nullptr) {
    return std::nullopt;
  }
  Resolver resolver;
  const Resolver::Resolved root = resolver.Walk(plan.root);
  resolver.CheckOutput(plan.output, root.ids);
  return resolver.Problem();
}

}  // namespace antb1::plan
