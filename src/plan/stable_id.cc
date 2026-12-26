#include "antb1/plan/stable_id.h"

#include <algorithm>
#include <array>
#include <bit>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <type_traits>
#include <unordered_map>
#include <variant>
#include <vector>

#include <arrow/type.h>

#include "antb1/common/int128.h"
#include "antb1/common/narrow.h"
#include "antb1/plan/catalog.h"
#include "antb1/plan/join_kind.h"
#include "antb1/plan/logical_plan.h"
#include "antb1/plan/types.h"

#define XXH_INLINE_ALL
#include <arrow/vendored/xxhash.h>
#undef XXH_INLINE_ALL

namespace antb1::plan {
namespace {

using Digest = std::array<char, 16>;

std::string Display(std::string_view kind, const Digest& digest) {
  constexpr std::string_view kHex = "0123456789abcdef";
  std::string out(kind);
  out += ":v1:";
  for (const char c : digest) {
    const std::size_t byte = static_cast<unsigned char>(c);
    out += kHex[byte >> 4U];
    out += kHex[byte & 15U];
  }
  return out;
}

// Freeze v1 spellings separately from EXPLAIN. As in sql/ast.cc, structured bindings make
// adding or removing a field a compile-time request to classify it in the encoder below.
struct V1Kind {
  std::string_view operator()(const ScanNode& node) const {
    [[maybe_unused]] const auto& [table, table_name, fields, ids, span, registered_source] = node;
    return "Scan";
  }
  std::string_view operator()(const RowCountNode& node) const {
    [[maybe_unused]] const auto& [table, table_name, id, span, registered_source] = node;
    return "RowCount";
  }
  std::string_view operator()(const FilterNode& node) const {
    [[maybe_unused]] const auto& [input, predicates, needed_above, span] = node;
    return "Filter";
  }
  std::string_view operator()(const ComputeNode& node) const {
    [[maybe_unused]] const auto& [input, exprs, ids, span] = node;
    return "Compute";
  }
  std::string_view operator()(const ProjectNode& node) const {
    [[maybe_unused]] const auto& [input, columns, constants, ids, span] = node;
    return "Project";
  }
  std::string_view operator()(const AggregateNode& node) const {
    [[maybe_unused]] const auto& [input, aggregates, span] = node;
    return "Aggregate";
  }
  std::string_view operator()(const GroupAggregateNode& node) const {
    [[maybe_unused]] const auto& [input, keys, key_ids, aggregates, span] = node;
    return "GroupAggregate";
  }
  std::string_view operator()(const GroupingSetsNode& node) const {
    [[maybe_unused]] const auto& [input, keys, key_ids, sets, aggregates, grouping, span] = node;
    return "GroupingSets";
  }
  std::string_view operator()(const WindowNode& node) const {
    [[maybe_unused]] const auto& [input, calls, span] = node;
    return "Window";
  }
  std::string_view operator()(const SortNode& node) const {
    [[maybe_unused]] const auto& [input, keys, span] = node;
    return "Sort";
  }
  std::string_view operator()(const LimitNode& node) const {
    [[maybe_unused]] const auto& [input, limit, offset, span] = node;
    return "Limit";
  }
  std::string_view operator()(const JoinNode& node) const {
    [[maybe_unused]] const auto& [kind, left, right, keys, residual, mark, build, order_source,
                                  prefer_lookup_build, estimate, left_input_estimate,
                                  right_input_estimate, needed_above, span,
                                  verify_dimension_business_field, prepare_probe_build_first,
                                  shared_group_prefilter, outer_key_restriction, routes_periods,
                                  build_row_limit, probe_row_filter] = node;
    return "Join";
  }
  std::string_view operator()(const DependentJoinNode& node) const {
    [[maybe_unused]] const auto& [kind, left, right, mark, membership, middle_key, guard_membership,
                                  span] = node;
    return "DependentJoin";
  }
  std::string_view operator()(const UnionAllNode& node) const {
    [[maybe_unused]] const auto& [inputs, columns, ids, span] = node;
    return "UnionAll";
  }
  std::string_view operator()(const SetOperationNode& node) const {
    [[maybe_unused]] const auto& [inputs, columns, ids, formula, span] = node;
    return "SetOperation";
  }
};

// The tags are independent of enum ordinals and display names. An added enumerator must
// trigger a switch diagnostic, and a value outside the enum makes the ID unavailable.
std::optional<std::uint8_t> V1Tag(LogicalType::Id kind) {
  using enum LogicalType::Id;
  switch (kind) {
    case kSmallInt:
      return 0;
    case kInteger:
      return 1;
    case kBigInt:
      return 2;
    case kUSmallInt:
      return 3;
    case kHugeInt:
      return 4;
    case kDecimal:
      return 5;
    case kDouble:
      return 6;
    case kVarchar:
      return 7;
    case kDate:
      return 8;
    case kTimestamp:
      return 9;
    case kBoolean:
      return 10;
  }
  return std::nullopt;
}

std::optional<std::uint8_t> V1Tag(Predicate::Kind kind) {
  using enum Predicate::Kind;
  switch (kind) {
    case kCompare:
      return 0;
    case kCompareColumns:
      return 1;
    case kLike:
      return 2;
    case kNotLike:
      return 3;
    case kIn:
      return 4;
    case kNotIn:
      return 5;
    case kIsNotNull:
      return 6;
    case kIsNull:
      return 7;
    case kFalse:
      return 8;
    case kIsTrue:
      return 9;
    case kIsDistinct:
      return 10;
    case kIsNotDistinct:
      return 11;
  }
  return std::nullopt;
}

std::optional<std::uint8_t> V1Tag(CompareOp kind) {
  using enum CompareOp;
  switch (kind) {
    case kEq:
      return 0;
    case kNe:
      return 1;
    case kLt:
      return 2;
    case kLe:
      return 3;
    case kGt:
      return 4;
    case kGe:
      return 5;
  }
  return std::nullopt;
}

std::optional<std::uint8_t> V1Tag(ArithOp kind) {
  using enum ArithOp;
  switch (kind) {
    case kAdd:
      return 0;
    case kSubtract:
      return 1;
    case kMultiply:
      return 2;
    case kDivide:
      return 3;
    case kIntegerDivide:
      return 4;
    case kModulo:
      return 5;
  }
  return std::nullopt;
}

std::optional<std::uint8_t> V1Tag(Function kind) {
  using enum Function;
  switch (kind) {
    case kStrlen:
      return 0;
    case kRegexpReplace:
      return 1;
    case kEpochMs:
      return 2;
    case kExtract:
      return 3;
    case kDateTrunc:
      return 4;
    case kSubstring:
      return 5;
    case kRound:
      return 6;
    case kAbs:
      return 7;
    case kUpper:
      return 8;
    case kLower:
      return 9;
    case kConcat:
      return 10;
  }
  return std::nullopt;
}

std::optional<std::uint8_t> V1Tag(BoolOp kind) {
  using enum BoolOp;
  switch (kind) {
    case kAnd:
      return 0;
    case kOr:
      return 1;
    case kNot:
      return 2;
  }
  return std::nullopt;
}

std::optional<std::uint8_t> V1Tag(AggKind kind) {
  using enum AggKind;
  switch (kind) {
    case kCountStar:
      return 0;
    case kCount:
      return 1;
    case kSum:
      return 2;
    case kAvg:
      return 3;
    case kMin:
      return 4;
    case kMax:
      return 5;
    case kCountDistinct:
      return 6;
    case kSumCounts:
      return 7;
    case kStddevSamp:
      return 8;
    case kStddevPop:
      return 9;
    case kVarSamp:
      return 10;
    case kVarPop:
      return 11;
    case kSingleValue:
      return 12;
  }
  return std::nullopt;
}

std::optional<std::uint8_t> V1Tag(WindowCall::Kind kind) {
  using enum WindowCall::Kind;
  switch (kind) {
    case kAggregate:
      return 0;
    case kRank:
      return 1;
    case kRowNumber:
      return 2;
  }
  return std::nullopt;
}

std::optional<std::uint8_t> V1Tag(WindowCall::Frame kind) {
  using enum WindowCall::Frame;
  switch (kind) {
    case kWholePartition:
      return 0;
    case kRowsPrefix:
      return 1;
  }
  return std::nullopt;
}

std::optional<std::uint8_t> V1Tag(JoinKind kind) {
  using enum JoinKind;
  switch (kind) {
    case kInner:
      return 0;
    case kLeft:
      return 1;
    case kSemi:
      return 2;
    case kAnti:
      return 3;
    case kNullAwareAnti:
      return 4;
    case kSingle:
      return 5;
    case kOneRow:
      return 6;
    case kFull:
      return 7;
    case kNullAwareMark:
      return 8;
    case kMark:
      return 9;
  }
  return std::nullopt;
}

std::optional<std::uint8_t> V1Tag(SetTermKind kind) {
  using enum SetTermKind;
  switch (kind) {
    case kInput:
      return 0;
    case kUnion:
      return 1;
    case kIntersect:
      return 2;
    case kIntersectAll:
      return 3;
    case kExcept:
      return 4;
    case kExceptAll:
      return 5;
  }
  return std::nullopt;
}

struct Entry;

// For a free reference the depth selects its enclosing dependent join, and the digest and
// ordinal select its source. Pointers distinguish competing bindings but never enter the hash.
struct Binding {
  const Entry* owner;
  const Entry* left;
  std::size_t depth;
  std::size_t ordinal;
  bool operator==(const Binding&) const = default;
};

struct Parent {
  Entry* node;
  const Entry* left;  // set only on the edge into a dependent join's right input
};

struct Entry {
  const LogicalNode* node = nullptr;
  std::vector<Entry*> inputs;
  std::vector<Parent> parents;
  std::unordered_map<ColumnId, std::optional<std::size_t>> slots;
  std::size_t width = 0;
  std::unordered_map<ColumnId, std::optional<Binding>> outer;
  std::optional<Digest> digest;

  void Define(ColumnId id) {
    if (id != kNoColumnId) {
      const auto [it, added] = slots.try_emplace(id, width);
      if (!added) {
        it->second.reset();  // multiple output slots, so a later reference is ambiguous
      }
    }
    ++width;
  }
  void Forward(const Entry& input) {
    for (const auto& [id, ordinal] : input.slots) {
      const auto [it, added] = slots.try_emplace(id);
      if (added && ordinal) {
        it->second = width + *ordinal;
      } else {
        it->second.reset();
      }
    }
    width += input.width;
  }

  // OutputIds walks through forwarding inputs. Reuse their already indexed slots instead,
  // otherwise even a small DAG with repeated join inputs could require exponentially many visits.
  void IndexOutputs() {
    if (std::ranges::contains(inputs, nullptr)) {
      return;
    }
    std::visit(
        [&](const auto& op) {
          using T = std::decay_t<decltype(op)>;
          if constexpr (std::is_same_v<T, FilterNode> || std::is_same_v<T, SortNode> ||
                        std::is_same_v<T, LimitNode>) {
            Forward(*inputs.front());
          } else if constexpr (std::is_same_v<T, ComputeNode>) {
            Forward(*inputs.front());
            for (const auto id : op.ids) {
              Define(id);
            }
          } else if constexpr (std::is_same_v<T, WindowNode>) {
            Forward(*inputs.front());
            for (const auto& call : op.calls) {
              Define(call.id);
            }
          } else if constexpr (std::is_same_v<T, JoinNode> ||
                               std::is_same_v<T, DependentJoinNode>) {
            if (!V1Tag(op.kind)) {
              return;  // Traits assumes a known join kind. The encoder rejects this node.
            }
            Forward(*inputs.front());
            if (Traits(op.kind).outputs_right) {
              Forward(*inputs.back());
            }
            if (op.mark != kNoColumnId) {
              Define(op.mark);
            }
          } else {
            for (const auto id : OutputIds(*node)) {
              Define(id);
            }
          }
        },
        *node);
  }
};

// Check every path to the root, including paths not taken by the first visit to a shared node.
// Memoizing per free column avoids enumerating paths through a DAG. An unbound or ambiguous
// reference makes this node unavailable, as well as every parent that needs its digest.
std::optional<Binding> ResolveOuter(Entry& entry, ColumnId id) {
  const auto [it, fresh] = entry.outer.try_emplace(id);
  if (!fresh) {
    return it->second;
  }
  std::optional<Binding> result;
  for (const Parent& parent : entry.parents) {
    std::optional<Binding> candidate;
    if (parent.left != nullptr) {
      const auto slot = parent.left->slots.find(id);
      if (slot != parent.left->slots.end()) {
        if (!slot->second) {
          return std::nullopt;
        }
        candidate = Binding{
            .owner = parent.node, .left = parent.left, .depth = 1, .ordinal = *slot->second};
      }
    }
    if (!candidate) {
      candidate = ResolveOuter(*parent.node, id);
      if (candidate && parent.left != nullptr) {
        ++candidate->depth;
      }
    }
    if (!candidate || (result && result != candidate)) {
      return std::nullopt;
    }
    result = candidate;
  }
  it->second = result;
  return result;
}

// v1 uses fixed-width little-endian scalars, byte tags for alternatives and presence, and
// uint64 lengths for strings and lists.
// Hash child digests in canonical byte order, independently of the host or memory layout.
class Encoder {
 public:
  explicit Encoder(Entry& entry) : entry_(entry) {}

  std::optional<Digest> Encode(std::string_view kind) {
    Text("antb1:plan:v1");
    Text(kind);
    Count(entry_.inputs.size());
    for (const Entry* input : entry_.inputs) {
      if (input == nullptr || !input->digest) {
        return std::nullopt;
      }
      Append(*input->digest);
    }
    std::visit([&](const auto& node) { Write(node); }, *entry_.node);
    if (!valid_) {
      return std::nullopt;
    }
    XXH128_canonical_t canonical{};
    XXH128_canonicalFromHash(&canonical, XXH3_128bits(bytes_.data(), bytes_.size()));
    return std::bit_cast<Digest>(canonical);
  }

 private:
  void Fixed(auto value) {
    auto bytes = std::bit_cast<std::array<char, sizeof(value)>>(value);
    if constexpr (std::endian::native == std::endian::big) {
      std::ranges::reverse(bytes);
    }
    bytes_.append(bytes.data(), bytes.size());
  }
  void Count(std::uint64_t size) { Fixed(size); }
  void Flag(bool present) { Fixed(static_cast<std::uint8_t>(present)); }
  void Tag(auto kind) {
    const auto tag = V1Tag(kind);
    if (!tag) {
      valid_ = false;
      return;
    }
    Fixed(*tag);
  }
  void Text(std::string_view value) {
    Count(value.size());
    bytes_.append(value);
  }
  void Append(const Digest& digest) { bytes_.append(digest.data(), digest.size()); }

  template <class T>
  void Write(const std::vector<T>& list) {
    Count(list.size());
    for (const auto& item : list) {
      Write(item);
    }
  }
  template <class T>
  void Write(const std::optional<T>& item) {
    Flag(item.has_value());
    if (item) {
      Write(*item);
    }
  }

  void Write(LogicalType type) {
    Tag(type.id());
    Fixed(type.width());
    Fixed(type.scale());
  }
  void Write(const Constant& constant) {
    Write(constant.type);
    std::visit([&](const auto& value) { Literal(value); }, constant.value);
  }
  void Literal(Int128 value) {
    Text("integer");
    Fixed(value);
  }
  void Literal(double value) {
    Text("double");
    Fixed(value);
  }
  void Literal(const std::string& value) {
    Text("string");
    Text(value);
  }
  void Literal(std::monostate /*value*/) { Text("null"); }

  // A column id only finds a slot. The owning input and its output ordinal are stable across
  // rebinding. Key sides and set branches identify their own inputs even on repeated edges.
  void Reference(ColumnId id, std::optional<std::size_t> side = std::nullopt) {
    if (id == kNoColumnId || (side && *side >= entry_.inputs.size())) {
      valid_ = false;
      return;
    }
    bool found = false;
    const std::size_t end = side ? *side + 1 : entry_.inputs.size();
    for (std::size_t i = side.value_or(0); i < end; ++i) {
      const auto& slots = entry_.inputs[i]->slots;
      const auto slot = slots.find(id);
      if (slot != slots.end()) {
        if (found || !slot->second) {
          valid_ = false;
          return;
        }
        found = true;
        Text("input");
        Count(i);
        Count(*slot->second);
      }
    }
    if (!found) {
      const auto binding = ResolveOuter(entry_, id);
      if (!binding || !binding->left->digest) {
        valid_ = false;
        return;
      }
      Text("outer");
      Count(binding->depth);
      Append(*binding->left->digest);
      Count(binding->ordinal);
    }
  }
  void Write(const BoundColumn& column, std::optional<std::size_t> side = std::nullopt) {
    Write(column.type);
    Reference(column.id, side);
  }
  void Write(const Predicate& predicate, std::optional<std::size_t> operands = std::nullopt) {
    Tag(predicate.kind);
    Tag(predicate.op);
    const auto column = [&](const std::optional<BoundColumn>& value) {
      if (!operands) {
        Write(value);
        return;
      }
      // PredicateExpr references operand-local slots, not the evaluating node's inputs.
      Flag(value.has_value());
      if (value) {
        Write(value->type);
        const auto index = TryNarrow<std::size_t>(value->index);
        if (!index || *index >= *operands) {
          valid_ = false;
          return;
        }
        Count(*index);
      }
    };
    column(predicate.column);
    column(predicate.other);
    Write(predicate.constant);
    Write(predicate.values);
  }

  void Write(const ExprPtr& expr) {
    Flag(expr != nullptr);  // CASE and COALESCE have nullable arms
    if (expr) {
      Write(expr->type);
      std::visit([&](const auto& part) { Write(part); }, expr->node);
    }
  }
  void Write(const ColumnExpr& expr) {
    Text("column");
    Reference(expr.id);
  }
  void Write(const ConstantExpr& expr) {
    Text("constant");
    Write(expr.value);
  }
  void Write(const ArithExpr& expr) {
    Text("arithmetic");
    Tag(expr.op);
    Write(expr.left);
    Write(expr.right);
  }
  void Write(const NegateExpr& expr) {
    Text("negate");
    Write(expr.operand);
  }
  void Write(const FunctionExpr& expr) {
    Text("function");
    Tag(expr.function);
    Write(expr.args);
  }
  void Write(const PredicateExpr& expr) {
    Text("predicate");
    Write(expr.predicate, expr.operands.size());
    Write(expr.operands);
  }
  void Write(const BoolExpr& expr) {
    Text("boolean");
    Tag(expr.op);
    Write(expr.args);
  }
  void Write(const CaseExpr& expr) {
    Text("case");
    Write(expr.whens);
    Write(expr.thens);
    Write(expr.otherwise);
  }
  void Write(const CastExpr& expr) {
    Text("cast");
    Write(expr.operand);
  }

  void Write(const ScanNode& node) {
    if (!node.registered_source || node.table_name.empty() || !node.table ||
        !node.table->schema()) {
      valid_ = false;
      return;
    }
    Text(AsciiLower(node.table_name));
    Count(node.fields.size());
    const auto& schema = *node.table->schema();
    for (const int index : node.fields) {
      if (index < 0 || index >= schema.num_fields()) {
        valid_ = false;
        return;
      }
      const auto& field = schema.field(index);
      // Do not equate distinct columns with the same physical field name.
      if (!field || !field->type() || schema.GetFieldIndex(field->name()) != index) {
        valid_ = false;
        return;
      }
      Text(field->name());
      const auto type = FromArrow(*field->type());
      if (!type.ok()) {
        // A later pruned scan can become addressable once this unsupported field is gone.
        valid_ = false;
        return;
      }
      Flag(true);  // v1's SQL type tag
      Write(*type);
    }
  }
  void Write(const RowCountNode& node) {
    if (!node.registered_source || node.table_name.empty() || !node.table) {
      valid_ = false;
      return;
    }
    Text(AsciiLower(node.table_name));
  }
  void Write(const FilterNode& node) { Write(node.predicates); }
  void Write(const ComputeNode& node) { Write(node.exprs); }
  void Write(const ProjectNode& node) {
    Count(node.columns.size());
    for (std::size_t i = 0; i < node.columns.size(); ++i) {
      if (i < node.constants.size()) {
        const auto& constant = node.constants[i];
        if (constant) {
          Flag(true);
          Write(*constant);
          continue;
        }
      }
      Flag(false);
      Write(node.columns[i]);
    }
  }
  void Write(const AggregateCall& call) {
    Tag(call.kind);
    Write(call.type);
    Write(call.arg);
  }
  void Write(const AggregateNode& node) { Write(node.aggregates); }
  void Write(const GroupAggregateNode& node) {
    Write(node.keys);
    Write(node.aggregates);
  }
  void Write(std::size_t index) { Count(index); }
  void Write(const GroupingCall& call) { Write(call.args); }
  void Write(const GroupingSetsNode& node) {
    Write(node.keys);
    Write(node.sets);
    Write(node.aggregates);
    Write(node.grouping);
  }
  void Write(const SortKey& key) {
    Write(key.column);
    Flag(key.descending);
    Flag(key.nulls_first);
  }
  void Write(const SortNode& node) { Write(node.keys); }
  void Write(const LimitNode& node) {
    Flag(node.limit.has_value());
    if (node.limit) {
      Fixed(*node.limit);
    }
    Fixed(node.offset);
  }
  void Write(const WindowCall& call) {
    Tag(call.kind);
    Tag(call.aggregate);
    Write(call.type);
    Write(call.arguments);
    Write(call.partition_by);
    Write(call.order_by);
    Flag(call.frame.has_value());
    if (call.frame) {
      Tag(*call.frame);
    }
    Flag(call.frame_omitted);
  }
  void Write(const WindowNode& node) { Write(node.calls); }
  void Write(const JoinKey& key) {
    Write(key.left, 0);
    Write(key.right, 1);
    Flag(key.null_equal);
  }
  void Write(const JoinNode& node) {
    Tag(node.kind);
    Write(node.keys);
    Write(node.residual);
  }
  void Write(const DependentJoinNode& node) {
    // middle_key and guard_membership constrain safe unnesting strategies. They do not
    // describe new operands and must still be checked by the unnesting pass on every replay.
    Tag(node.kind);
    Write(node.membership);
  }
  void Branches(const std::vector<std::vector<BoundColumn>>& columns) {
    Count(columns.size());
    for (std::size_t i = 0; i < columns.size(); ++i) {
      Count(columns[i].size());
      for (const auto& column : columns[i]) {
        Write(column, i);
      }
    }
  }
  void Write(const UnionAllNode& node) { Branches(node.columns); }
  void Write(const SetTerm& term) {
    Tag(term.kind);
    Count(term.kind == SetTermKind::kInput ? term.input : term.operands);
  }
  void Write(const SetOperationNode& node) {
    Branches(node.columns);
    Write(node.formula);
  }

  Entry& entry_;
  std::string bytes_;
  bool valid_ = true;
};

}  // namespace

StableIds ComputeStableIds(const LogicalNodePtr& root) {
  std::unordered_map<const LogicalNode*, Entry> entries;
  std::vector<Entry*> order;
  const auto collect = [&](this const auto& self, const LogicalNodePtr& node) -> Entry* {
    if (!node) {
      return nullptr;
    }
    const auto [it, fresh] = entries.try_emplace(node.get());
    Entry& entry = it->second;
    if (fresh) {
      entry.node = node.get();
      for (const auto& input : InputsOf(*node)) {
        Entry* child = self(input);
        if (child != nullptr) {
          const bool right =
              std::holds_alternative<DependentJoinNode>(*node) && entry.inputs.size() == 1;
          child->parents.push_back(
              {.node = &entry, .left = right ? entry.inputs.front() : nullptr});
        }
        entry.inputs.push_back(child);
      }
      entry.IndexOutputs();
      order.push_back(&entry);
    }
    return &entry;
  };
  collect(root);
  // All parent edges are known now. Postorder also visits a dependent join's left input
  // before the right subtree that can refer to it.
  StableIds result;
  for (Entry* entry : order) {
    const auto kind = std::visit(V1Kind{}, *entry->node);
    entry->digest = Encoder(*entry).Encode(kind);
    if (entry->digest) {
      result.emplace(entry->node, Display(kind, *entry->digest));
    }
  }
  return result;
}

}  // namespace antb1::plan
