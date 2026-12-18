#include "scope.h"

#include <algorithm>
#include <cstddef>
#include <format>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <variant>
#include <vector>

#include <arrow/result.h>
#include <arrow/type.h>

#include "antb1/common/check.h"
#include "antb1/common/narrow.h"
#include "antb1/common/source_span.h"
#include "antb1/plan/catalog.h"
#include "antb1/plan/logical_plan.h"
#include "antb1/plan/sql_status.h"
#include "antb1/plan/types.h"
#include "antb1/sql/ast.h"

namespace antb1::plan {
namespace {

// Whether every column of the bindings has an id of its own (checked in debug builds).
[[maybe_unused]] bool IdsAreUnique(const std::vector<Binding>& bindings) {
  std::vector<ColumnId> ids;
  for (const Binding& binding : bindings) {
    for (const BindingColumn& column : binding.columns()) {
      ids.push_back(column.id);
    }
  }
  std::ranges::sort(ids);
  return std::ranges::adjacent_find(ids) == ids.end();
}

// The parts of `text` between the separators, empty ones skipped (DuckDB's StringUtil::Split).
std::vector<std::string_view> NonEmptyParts(std::string_view text, char separator) {
  std::vector<std::string_view> parts;
  std::size_t begin = 0;
  while (begin <= text.size()) {
    const std::size_t end = std::min(text.find(separator, begin), text.size());
    if (end > begin) {
      parts.push_back(text.substr(begin, end - begin));
    }
    begin = end + 1;
  }
  return parts;
}

// Where `ref` resolves in bindings [begin, end) of `bindings`: the first two matching columns.
Lookup LookUpIn(const std::vector<Binding>& bindings, const sql::ColumnRef& ref, std::size_t begin,
                std::size_t end) {
  std::vector<ColumnLocation> matches;
  for (std::size_t b = begin; b < end && matches.size() < 2; ++b) {
    if (!ref.qualifier.empty() && !bindings[b].Named(ref.qualifier)) {
      continue;
    }
    const NameMatches columns = bindings[b].Match(ref.name);
    for (const std::optional<std::size_t>& column : {columns.first, columns.second}) {
      if (column.has_value()) {
        matches.push_back(ColumnLocation{.binding = b, .column = *column});
      }
    }
  }
  if (matches.empty()) {
    return {};
  }
  if (matches.size() == 1) {
    return {.outcome = Lookup::Outcome::kFound, .where = matches[0], .other = {}};
  }
  return {.outcome = Lookup::Outcome::kAmbiguous, .where = matches[0], .other = matches[1]};
}

// A binding's name and the declared name of one of its columns, for a message: t.x.
std::string QualifiedText(const std::vector<Binding>& bindings, ColumnLocation where) {
  const Binding& binding = bindings[where.binding];
  return binding.name() + "." + binding.columns()[where.column].name;
}

// Whether a binding of a table is named by an alias that hides `qualifier`, the name that its FROM
// reference gives it without one (rule 1): a table's name as written, a path's PathBindingName.
bool AliasHides(const Binding& binding, std::string_view qualifier) {
  std::string unaliased;
  if (const auto* table = std::get_if<TableSource>(&binding.source())) {
    unaliased = table->kind == sql::TableRef::Kind::kPath ? PathBindingName(table->table_name)
                                                          : table->table_name;
  } else {
    // A sub-plan: a CTE's name as written, and nothing for a derived table, which has none.
    unaliased = std::get<PlanSource>(binding.source()).unaliased_name;
  }
  if (unaliased.empty()) {
    return false;
  }
  return !binding.Named(unaliased) && AsciiLower(qualifier) == AsciiLower(unaliased);
}

// The hint that an alias of one of `visible` hides `qualifier` (rule 2), or nothing.
std::string AliasHint(std::span<const Binding> visible, std::string_view qualifier) {
  const auto hiding = std::ranges::find_if(
      visible, [qualifier](const Binding& b) { return AliasHides(b, qualifier); });
  return hiding != visible.end() ? std::format(" (the alias '{}' hides it)", hiding->name())
                                 : std::string();
}

// Why `ref` resolves nowhere in the bindings before `end`, for its bind error: the name it lacks,
// and the hints that a later FROM item, which an ON does not see, has it, or that an alias hides a
// table's name.
std::string MissingMessage(const std::vector<Binding>& bindings, const sql::ColumnRef& ref,
                           std::size_t end) {
  const std::span<const Binding> visible = std::span(bindings).first(end);
  const std::span<const Binding> later = std::span(bindings).subspan(end);
  const auto has_column = [&ref](const Binding& b) { return b.Match(ref.name).first.has_value(); };
  const auto named = [&ref](const Binding& b) { return b.Named(ref.qualifier); };
  constexpr std::string_view kLaterHint = " (an ON sees only the FROM items up to its JOIN)";
  if (ref.qualifier.empty()) {
    std::string message = std::format("column '{}' does not exist", ref.name);
    if (std::ranges::any_of(later, has_column)) {
      message += kLaterHint;
    }
    return message;
  }
  if (std::ranges::any_of(visible, named)) {
    std::string message = std::format("'{}' has no column '{}'", ref.qualifier, ref.name);
    if (std::ranges::any_of(later, [&](const Binding& b) { return named(b) && has_column(b); })) {
      message += kLaterHint;
    }
    return message;
  }
  std::string message = std::format("no FROM item is named '{}'", ref.qualifier);
  // A later item carries the name whether it is named by it or an alias of its hides it: either
  // way the hint an ON needs is that it cannot see that item, not that an alias hides the name.
  if (std::ranges::any_of(
          later, [&](const Binding& b) { return named(b) || AliasHides(b, ref.qualifier); })) {
    message += kLaterHint;
  }
  return message + AliasHint(visible, ref.qualifier);
}

// The bind error of an ambiguous `ref` (Lookup::Outcome::kAmbiguous).
std::string AmbiguityMessage(const std::vector<Binding>& bindings, const sql::ColumnRef& ref,
                             const Lookup& lookup) {
  if (lookup.where.binding == lookup.other.binding) {
    const std::vector<BindingColumn>& columns = bindings[lookup.where.binding].columns();
    return std::format(
        "column name '{}' is ambiguous: it matches the columns '{}' and '{}', which differ only "
        "in case",
        ref.name, columns[lookup.where.column].name, columns[lookup.other.column].name);
  }
  if (!ref.qualifier.empty()) {
    return std::format("'{}.{}' is ambiguous: two FROM items named '{}' have a column '{}'",
                       ref.qualifier, ref.name, ref.qualifier, ref.name);
  }
  return std::format("column name '{}' is ambiguous: it matches {} and {}", ref.name,
                     QualifiedText(bindings, lookup.where), QualifiedText(bindings, lookup.other));
}

}  // namespace

Visibility OnVisibility(std::span<const sql::FromItem> from, std::size_t item) {
  ANTB1_CHECK(item < from.size());
  // The group starts at the last comma up to `item`, or at the first item.
  std::size_t inner_begin = item;
  while (inner_begin > 0 && from[inner_begin].connector != sql::Connector::kFirst &&
         from[inner_begin].connector != sql::Connector::kComma) {
    --inner_begin;
  }
  return Visibility{.inner_begin = inner_begin, .end = item + 1};
}

std::string PathBindingName(std::string_view path) {
  if (path.find_first_of("*?[") != std::string_view::npos) {
    return std::string(path);
  }
  const std::vector<std::string_view> components = NonEmptyParts(path, '/');
  if (components.empty()) {
    return std::string(path);
  }
  const std::string_view file = components.back();
  const std::vector<std::string_view> pieces = NonEmptyParts(file, '.');
  return std::string(pieces.empty() ? file : pieces.front());
}

Binding::Binding(std::string name, BindingSource source, std::vector<BindingColumn> columns)
    : name_(std::move(name)),
      lower_name_(AsciiLower(name_)),
      source_(std::move(source)),
      columns_(std::move(columns)) {
  lower_.reserve(columns_.size());
  for (const BindingColumn& column : columns_) {
    lower_.push_back(AsciiLower(column.name));
  }
}

Binding Binding::OfTable(std::string name, TableSource source, ColumnIdSource& ids) {
  ANTB1_CHECK(source.table != nullptr);
  const arrow::Schema& schema = *source.table->schema();
  std::vector<BindingColumn> columns;
  columns.reserve(Narrow<std::size_t>(schema.num_fields()));
  for (int i = 0; i < schema.num_fields(); ++i) {
    const arrow::Field& field = *schema.field(i);
    BindingColumn column{.name = field.name(),
                         .id = ids.Next(),
                         .type = std::nullopt,
                         .unsupported_type = {},
                         .stored_as_float = source.table->StoredAsFloat(i)};
    // A field without an engine type is an error only where a query refers to it (Reference).
    if (arrow::Result<LogicalType> type = FromArrow(*field.type()); type.ok()) {
      column.type = *type;
    } else {
      column.unsupported_type = field.type()->ToString();
      column.is_struct = field.type()->id() == arrow::Type::STRUCT;
    }
    columns.push_back(std::move(column));
  }
  return {std::move(name), std::move(source), std::move(columns)};
}

Binding Binding::OfPlan(std::string name, LogicalNodePtr root, std::vector<BindingColumn> columns,
                        std::string unaliased_name) {
  ANTB1_CHECK(root != nullptr);
  std::vector<ColumnId> ids;
  ids.reserve(columns.size());
  for (const BindingColumn& column : columns) {
    ANTB1_CHECK(column.id != kNoColumnId);
    ANTB1_CHECK(column.type.has_value());
    ids.push_back(column.id);
  }
  ANTB1_CHECK(OutputIds(*root) == ids);
  return {std::move(name),
          PlanSource{.root = std::move(root), .unaliased_name = std::move(unaliased_name)},
          std::move(columns)};
}

bool Binding::Named(std::string_view qualifier) const {
  return AsciiLower(qualifier) == lower_name_;
}

NameMatches Binding::Match(std::string_view name) const {
  const std::string wanted = AsciiLower(name);
  NameMatches matches;
  for (std::size_t i = 0; i < lower_.size(); ++i) {
    if (lower_[i] != wanted) {
      continue;
    }
    if (matches.first.has_value()) {
      matches.second = i;
      break;
    }
    matches.first = i;
  }
  return matches;
}

LogicalNodePtr Binding::Node() const {
  // One overload per source: a new kind of source fails to compile until it is handled.
  struct NodeOf {
    const std::vector<BindingColumn>& columns;

    LogicalNodePtr operator()(const TableSource& table) const {
      ScanNode scan{.table = table.table,
                    .table_name = table.table_name,
                    .fields = {},
                    .ids = {},
                    .span = table.span,
                    .registered_source = table.kind == sql::TableRef::Kind::kName};
      scan.fields.reserve(columns.size());
      scan.ids.reserve(columns.size());
      for (std::size_t i = 0; i < columns.size(); ++i) {
        scan.fields.push_back(Narrow<int>(i));
        scan.ids.push_back(columns[i].id);
      }
      return std::make_shared<const LogicalNode>(std::move(scan));
    }
    LogicalNodePtr operator()(const PlanSource& plan) const { return plan.root; }
  };
  return std::visit(NodeOf{.columns = columns_}, source_);
}

Scope::Scope(std::vector<Binding> bindings, const Scope* outer, Visibility outer_visible)
    : bindings_(std::move(bindings)),
      checks_aggregate_argument_(outer != nullptr && outer->checks_aggregate_argument()),
      outer_(outer),
      outer_visible_(outer_visible) {
  ANTB1_DCHECK(IdsAreUnique(bindings_));
}

Lookup Scope::LookUp(const sql::ColumnRef& ref, Visibility visible) const {
  const std::size_t end = std::min(visible.end, bindings_.size());
  const std::size_t inner = std::min(visible.inner_begin, end);
  Lookup lookup = LookUpIn(bindings_, ref, inner, end);
  if (lookup.outcome == Lookup::Outcome::kMissing) {
    lookup = LookUpIn(bindings_, ref, 0, inner);
  }
  return lookup;
}

arrow::Result<BoundColumn> Scope::Resolve(const sql::ColumnRef& ref, Visibility visible) const {
  const Lookup lookup = LookUp(ref, visible);
  switch (lookup.outcome) {
    case Lookup::Outcome::kFound:
      return Reference(lookup.where, ref.span);
    case Lookup::Outcome::kAmbiguous:
      return BindError(AmbiguityMessage(bindings_, ref, lookup), ref.span);
    case Lookup::Outcome::kMissing:
      break;
  }
  return BindError(MissingMessage(bindings_, ref, std::min(visible.end, bindings_.size())),
                   ref.span);
}

std::optional<Scope::OuterLookup> Scope::LookUpOuter(const sql::ColumnRef& ref) const {
  // Every enclosing scope, not just the nearest: DuckDB answers a reference several blocks out.
  // An unqualified name counts too, which a check over qualifiers alone would miss. Each in the
  // visibility where the block inside it is written: a subquery in an ON sees the FROM items up to
  // that ON's JOIN, as the ON does (rule 10), so a later item neither answers a name nor makes it
  // ambiguous, and a block further out may then have it.
  std::size_t distance = 0;
  Visibility visible = outer_visible_;
  for (const Scope* outer = outer_; outer != nullptr;
       visible = outer->outer_visible_, outer = outer->outer_) {
    ++distance;
    if (const Lookup lookup = outer->LookUp(ref, visible);
        lookup.outcome != Lookup::Outcome::kMissing) {
      return OuterLookup{
          .distance = distance, .scope = outer, .lookup = lookup, .visible = visible};
    }
  }
  return std::nullopt;
}

bool Scope::Correlates(const sql::ColumnRef& ref) const { return LookUpOuter(ref).has_value(); }

arrow::Status Scope::CorrelationError(const sql::ColumnRef& ref, Refusal why) {
  const std::string_view what = ref.qualifier.empty() ? "column" : "qualified column";
  switch (why) {
    case Refusal::kCorrelated:
      return UnsupportedError(
          std::format("a {} of an enclosing query block is not supported", what), ref.span);
    case Refusal::kClause:
      return UnsupportedError(
          std::format("a {} of an enclosing query block is supported only in WHERE", what),
          ref.span);
    case Refusal::kDistance:
      return UnsupportedError(
          std::format("a {} of a query block further out than the enclosing one is not supported",
                      what),
          ref.span);
    case Refusal::kLateral:
      return UnsupportedError(
          std::format("a lateral {} of an enclosing query block is not supported", what), ref.span);
  }
  return UnsupportedError(std::format("a {} of an enclosing query block is not supported", what),
                          ref.span);
}

arrow::Result<BoundColumn> Scope::Reference(ColumnLocation where, SourceSpan span) const {
  const BindingColumn& c = column(where);
  if (!c.type.has_value()) {
    return UnsupportedError(
        std::format("column '{}' has the unsupported type {}", c.name, c.unsupported_type), span);
  }
  return BoundColumn{
      .id = c.id, .name = c.name, .type = *c.type, .qualifier = Qualifier(where.binding)};
}

std::string Scope::Qualifier(std::size_t binding) const {
  ANTB1_CHECK(binding < bindings_.size());
  return bindings_.size() >= 2 ? bindings_[binding].name() : std::string();
}

std::optional<Scope::StarConflict> Scope::FindStarConflict() const {
  for (std::size_t first = 0; first < bindings_.size(); ++first) {
    const Binding& a = bindings_[first];
    for (std::size_t second = first + 1; second < bindings_.size(); ++second) {
      const Binding& b = bindings_[second];
      if (!b.Named(a.name())) {
        continue;
      }
      for (const BindingColumn& column : a.columns()) {
        if (b.Match(column.name).first.has_value()) {
          return StarConflict{.first = first, .second = second, .column = column.name};
        }
      }
    }
  }
  return std::nullopt;
}

arrow::Result<std::size_t> Scope::StarBinding(std::string_view qualifier, SourceSpan span) const {
  std::optional<std::size_t> named;
  for (std::size_t b = 0; b < bindings_.size(); ++b) {
    if (!bindings_[b].Named(qualifier)) {
      continue;
    }
    if (named.has_value()) {
      return BindError(
          std::format("'{}.*' is ambiguous: two FROM items are named '{}'", qualifier, qualifier),
          span);
    }
    named = b;
  }
  if (named.has_value()) {
    return *named;
  }
  // No FROM item: DuckDB then reads the qualifier as a column, which it expands only as a STRUCT.
  std::size_t columns = 0;
  bool is_struct = false;
  for (const Binding& binding : bindings_) {
    const NameMatches matches = binding.Match(qualifier);
    for (const std::optional<std::size_t> match : {matches.first, matches.second}) {
      if (match.has_value()) {
        ++columns;
        is_struct = binding.columns()[*match].is_struct;
      }
    }
  }
  if (columns == 1 && is_struct) {
    return UnsupportedError(std::format("'{}.*' over a STRUCT column is not supported", qualifier),
                            span);
  }
  return BindError(
      std::format("no FROM item is named '{}'", qualifier) + AliasHint(bindings_, qualifier), span);
}

arrow::Result<std::optional<Scope::OuterStar>> Scope::LookUpOuterStar(std::string_view qualifier,
                                                                      SourceSpan span) const {
  for (const Binding& binding : bindings_) {
    if (binding.Named(qualifier) || binding.Match(qualifier).first.has_value()) {
      return std::nullopt;
    }
  }
  for (const Scope* inner = this; inner->outer_ != nullptr; inner = inner->outer_) {
    const Scope& scope = *inner->outer_;
    const std::size_t end = std::min(inner->outer_visible_.end, scope.bindings_.size());
    const std::size_t middle = std::min(inner->outer_visible_.inner_begin, end);
    for (const auto& [first, last] : {std::pair{middle, end}, std::pair{std::size_t{0}, middle}}) {
      std::optional<OuterStar> found;
      for (std::size_t b = first; b < last; ++b) {
        if (scope.bindings_[b].Named(qualifier)) {
          if (found.has_value()) {
            return BindError(std::format("'{}.*' is ambiguous in the enclosing block", qualifier),
                             span);
          }
          found = OuterStar{.scope = &scope, .binding = b};
        }
      }
      if (found.has_value()) {
        return found;
      }
      // A column at this visibility level shadows tables in more distant scopes, too.
      // A STRUCT would expand its fields, which remains outside the supported subset.
      for (std::size_t b = first; b < last; ++b) {
        const NameMatches matches = scope.bindings_[b].Match(qualifier);
        if (matches.first.has_value()) {
          if (!matches.second.has_value() &&
              scope.bindings_[b].columns()[*matches.first].is_struct) {
            return UnsupportedError(
                std::format("'{}.*' over a STRUCT column is not supported", qualifier), span);
          }
          return BindError(
              std::format("cannot expand '{}.*': the enclosing name is a column", qualifier), span);
        }
      }
    }
  }
  return std::nullopt;
}

std::optional<ColumnLocation> Scope::Find(ColumnId id) const {
  for (std::size_t b = 0; b < bindings_.size(); ++b) {
    const std::vector<BindingColumn>& columns = bindings_[b].columns();
    for (std::size_t c = 0; c < columns.size(); ++c) {
      if (columns[c].id == id) {
        return ColumnLocation{.binding = b, .column = c};
      }
    }
  }
  return std::nullopt;
}

const BindingColumn& Scope::column(ColumnLocation where) const {
  ANTB1_CHECK(where.binding < bindings_.size());
  const std::vector<BindingColumn>& columns = bindings_[where.binding].columns();
  ANTB1_CHECK(where.column < columns.size());
  return columns[where.column];
}

std::optional<ColumnId> Scope::GroupOutput::OutputOf(ColumnId id) const {
  // Distinct spellings can group on the same input. A reference to the
  // expression reads the last matching slot, as in DuckDB.
  for (std::size_t i = input.size(); i > 0; --i) {
    if (input[i - 1].id == id) {
      return output[i - 1];
    }
  }
  return std::nullopt;
}

ColumnId Scope::GroupOutput::InputOf(ColumnId id) const {
  const auto key = std::ranges::find(output, id);
  return key == output.end() ? id : input[Narrow<std::size_t>(key - output.begin())].id;
}

bool Scope::StoredAsFloat(ColumnId id) const {
  for (const Scope* scope = this; scope != nullptr; scope = scope->outer_) {
    const auto& group = scope->group_output_;
    const ColumnId input = group.has_value() ? group->InputOf(id) : id;
    if (const auto where = scope->Find(input)) {
      return scope->column(*where).stored_as_float;
    }
    if (group.has_value() &&
        std::ranges::any_of(group->aliases, [id](const GroupOutput::Alias& alias) {
          return alias.stored_as_float && alias.key.has_value() && alias.key->id == id;
        })) {
      return true;
    }
  }
  return false;
}

}  // namespace antb1::plan
