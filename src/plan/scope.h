#pragma once

#include <cstddef>
#include <cstdint>
#include <functional>
#include <limits>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <variant>
#include <vector>

#include <arrow/result.h>

#include "antb1/common/source_span.h"
#include "antb1/plan/logical_plan.h"
#include "antb1/plan/table.h"
#include "antb1/plan/types.h"
#include "antb1/sql/ast.h"

// The binder's name scopes (docs/adr/0022-joins-and-query-blocks.md, "Scopes of bindings"). A
// binding is one FROM item: its name, its source and its columns. A scope holds the bindings of one
// query block, in FROM order, and links to the scope of the enclosing block. Private to the plan
// module: the binder and its tests include it.

namespace antb1::plan {

struct CteFrame;

// Mints the ids of a query's columns (plan::ColumnId): from 1, in binding order. One per query,
// shared by its bindings and its binder; not thread-safe.
class ColumnIdSource {
 public:
  ColumnId Next() { return ColumnId{++last_}; }

 private:
  std::uint32_t last_ = 0;
};

// The name of the binding of a path in FROM without an alias, as DuckDB names it (rule 1 of ADR
// 0022): the file name up to its first dot, leading dots skipped (`dir/a.b.parquet` is `a`,
// `..x.parquet` is `x`, `nodot` is itself), and the whole text for a path with a glob character
// (`*`, `?` or `[`). Like DuckDB it skips empty parts: a file name of dots only names itself, and a
// path without a part (only slashes, or empty) is its whole text.
std::string PathBindingName(std::string_view path);

// A table or a path in FROM, as the Scan of its binding shows it.
struct TableSource {
  std::shared_ptr<Table> table;  // not null
  std::string table_name;        // ScanNode::table_name: the FROM reference as written, or the path
  SourceSpan span;               // ScanNode::span: the FROM reference
  // Whether the reference is a table's name or a path. Without an alias a table's binding is named
  // by the name as written, a path's by its PathBindingName (rule 1 of ADR 0022): the name that a
  // bind error says an alias hides.
  sql::TableRef::Kind kind = sql::TableRef::Kind::kName;
};

// A bound sub-plan in FROM (a derived table or a CTE reference, from roadmap PR J4 on): its root
// outputs the binding's columns, in order.
struct PlanSource {
  LogicalNodePtr root;
  // The name the FROM reference gives it without an alias (rule 1): a CTE's name as written, empty
  // for a derived table, which has no name of its own. An alias hides it, as it hides a table's
  // name (rule 2), and the bind error says so.
  std::string unaliased_name;
};

using BindingSource = std::variant<TableSource, PlanSource>;

struct BindingColumn {
  std::string name;  // as declared
  ColumnId id = kNoColumnId;
  // Empty for a column without an engine type, which is kUnsupported where it is referenced and
  // only there; `unsupported_type` is then its Arrow type's text.
  std::optional<LogicalType> type;
  std::string unsupported_type;
  bool stored_as_float = false;  // a DOUBLE stored as FLOAT (Table::StoredAsFloat, divergence D11)
  bool is_struct = false;  // a STRUCT, whose fields DuckDB's `name.*` expands (Scope::StarBinding)
};

// The columns of a binding that a name matches: the first two, in column order.
struct NameMatches {
  std::optional<std::size_t> first;
  std::optional<std::size_t> second;
};

// One FROM item; immutable.
class Binding {
 public:
  // Column i is field i of the table, which must not be null, with an id minted from `ids`, in
  // schema order. A field without an engine type is no error here: it keeps its column and id
  // (BindingColumn::type).
  static Binding OfTable(std::string name, TableSource source, ColumnIdSource& ids);
  // The columns as given. Every column must have an id and a type, and the root must output
  // exactly the columns' ids, in order: anything else is a programming error. `unaliased_name` is
  // the name the reference gives it without an alias (a CTE's name as written; empty for a derived
  // table), which an alias then hides as it hides a table's name (rule 2).
  static Binding OfPlan(std::string name, LogicalNodePtr root, std::vector<BindingColumn> columns,
                        std::string unaliased_name = {});

  // The name a qualified column reference uses, as the binder gives it: by rule 1 of ADR 0022 the
  // FROM item's alias, else its table name as written, else its path's PathBindingName. Two
  // bindings may share a name (rule 3).
  [[nodiscard]] const std::string& name() const { return name_; }
  [[nodiscard]] const BindingSource& source() const { return source_; }
  [[nodiscard]] const std::vector<BindingColumn>& columns() const { return columns_; }

  // Whether `qualifier` names the binding: ASCII case-insensitively, quoted or not (DuckDB).
  [[nodiscard]] bool Named(std::string_view qualifier) const;

  // The columns `name` names: ASCII case-insensitively, quoted or not (DuckDB).
  [[nodiscard]] NameMatches Match(std::string_view name) const;

  // What reads the binding: a Scan of every field of the table under the columns' ids, or the
  // sub-plan's root.
  [[nodiscard]] LogicalNodePtr Node() const;

 private:
  Binding(std::string name, BindingSource source, std::vector<BindingColumn> columns);

  std::string name_;
  std::string lower_name_;  // name_ in ASCII lower case
  BindingSource source_;
  std::vector<BindingColumn> columns_;
  std::vector<std::string> lower_;  // per column: its name in ASCII lower case
};

// Column `column` of binding `binding` of a scope.
struct ColumnLocation {
  std::size_t binding = 0;
  std::size_t column = 0;

  friend bool operator==(const ColumnLocation&, const ColumnLocation&) = default;
};

// The bindings of a scope that a name may resolve in (rule 10 of ADR 0022, in two levels as in
// DuckDB): those before `end`. A name resolves in the inner level, [inner_begin, end), and only
// when no binding there has it in the outer level, [0, inner_begin). For an ON, `end` follows its
// own JOIN's item and the inner level is its join group, the items from the last comma up to it (a
// CROSS JOIN continues a group): its earlier comma siblings form the outer level, and later items
// are invisible. The default, for every other clause, is every binding in one level.
struct Visibility {
  std::size_t inner_begin = 0;
  std::size_t end = std::numeric_limits<std::size_t>::max();
};

// The visibility of the ON of FROM item `item` of `from` (rule 10 of ADR 0022): the items up to and
// including it, its join group the inner level. A comma starts a group, and so does the first item;
// every JOIN continues the group it joins into, a CROSS JOIN included. A pure function of the FROM
// list: the binder calls it once per ON.
Visibility OnVisibility(std::span<const sql::FromItem> from, std::size_t item);

// Where a name resolves (Scope::LookUp). Matches count in FROM order, and within a binding in
// column order.
struct Lookup {
  enum class Outcome : std::uint8_t { kFound, kMissing, kAmbiguous };
  Outcome outcome = Outcome::kMissing;
  ColumnLocation where;  // kFound: the column; kAmbiguous: the first match
  ColumnLocation other;  // kAmbiguous: the second match
};

// The bindings of one query block, in FROM order; immutable. Neither copied nor moved, since the
// scope of an inner block may point at it: a container of scopes holds them through
// std::unique_ptr.
class Scope {
 public:
  // `outer` is the scope of the enclosing block (nullptr: none), which must outlive this one.
  // `Resolve` consults the whole chain of them for rule 9 of ADR 0022: a name this block lacks that
  // an enclosing one has is a correlation, which exits 4 until ADR 0023's PRs answer it and never
  // reports "does not exist". A Visibility limits this block's bindings only; `outer_visible` is
  // the enclosing block's, where this block is written: an ON's (rule 10) for the block of a
  // subquery in an inner join's ON, which sees the FROM items up to that JOIN as a name in the ON
  // itself does, and never a later one; every binding for any other block.
  explicit Scope(std::vector<Binding> bindings, const Scope* outer = nullptr,
                 Visibility outer_visible = {});
  Scope(const Scope&) = delete;
  Scope& operator=(const Scope&) = delete;
  Scope(Scope&&) = delete;
  Scope& operator=(Scope&&) = delete;

  [[nodiscard]] const std::vector<Binding>& bindings() const { return bindings_; }
  [[nodiscard]] const Scope* outer() const { return outer_; }
  [[nodiscard]] Visibility outer_visibility() const { return outer_visible_; }
  void set_cte_frame(const CteFrame* frame) { cte_frame_ = frame; }
  [[nodiscard]] const CteFrame* cte_frame() const { return cte_frame_; }
  void check_aggregate_argument() { checks_aggregate_argument_ = true; }
  [[nodiscard]] bool checks_aggregate_argument() const { return checks_aggregate_argument_; }

  // Where `ref` resolves among the `visible` bindings, level by level (Visibility): a qualified
  // name among the bindings it names (rules 2 and 3 of ADR 0022), an unqualified one among all of
  // them. A level with two or more matching columns is ambiguous (two bindings that have the name,
  // or two columns of one binding whose names differ only in case); with none, the next level is
  // searched.
  [[nodiscard]] Lookup LookUp(const sql::ColumnRef& ref, Visibility visible = {}) const;

  // Where `ref` resolves in an enclosing block: the nearest one that has it, with `distance` 1 for
  // the block that directly encloses this one -- the only distance ADR 0023 answers -- and that
  // scope's own LookUp, in the visibility where the block inside it is written (`outer_visible`,
  // level by level), so an outer name that is ambiguous there stays ambiguous and a FROM item an ON
  // does not see is no candidate. None when no enclosing block has the name.
  //
  // Asked only once this block's own resolution has failed, its select-list aliases included: an
  // alias of this block that happens to name a column of an enclosing one is this block's alias,
  // not an outer reference, so whether it resolves must not depend on the FROM order of the
  // enclosing block.
  struct OuterLookup {
    std::size_t distance = 0;      // blocks out: 1 is the directly enclosing block
    const Scope* scope = nullptr;  // the scope that has the name; outlives this one
    Lookup lookup;                 // where in that scope
    Visibility visible;            // of that scope, in which `lookup` was made
  };
  [[nodiscard]] std::optional<OuterLookup> LookUpOuter(const sql::ColumnRef& ref) const;

  // Whether an enclosing scope has `ref`, which makes a name this block lacks an outer reference
  // rather than a missing column (ADR 0022 rule 9).
  [[nodiscard]] bool Correlates(const sql::ColumnRef& ref) const;

  // Rule 9's error: an outer reference this PR cannot answer exits 4, and never reports "does not
  // exist". `why` names the reason, which ADR 0023 keeps distinct so that a refusal says which rule
  // it broke.
  enum class Refusal : std::uint8_t {
    kCorrelated,  // the shape itself has no plan yet
    kClause,      // not in a WHERE conjunct of this block (an inner join's ON counts as WHERE)
    kDistance,    // a block further out than the one that directly encloses the subquery
    kLateral,     // a derived table's or a CTE's reference out, which ADR 0022 refuses
  };
  static arrow::Status CorrelationError(const sql::ColumnRef& ref,
                                        Refusal why = Refusal::kCorrelated);

  // The column `ref` refers to (LookUp), by its id (plan::ResolvePositions sets its position at the
  // end), as Reference gives it. A bind error at the name when it is ambiguous (rules 3 and 4: the
  // error names the qualified candidates) or found nowhere; the message then says when a later
  // FROM item, which an ON does not see, has the name, and when an alias hides the name of a
  // binding's table (rule 2).
  [[nodiscard]] arrow::Result<BoundColumn> Resolve(const sql::ColumnRef& ref,
                                                   Visibility visible = {}) const;

  // The column at `where`, referred to at `span`, with its binding's Qualifier: kUnsupported there
  // when it has no engine type.
  [[nodiscard]] arrow::Result<BoundColumn> Reference(ColumnLocation where, SourceSpan span) const;

  // The qualifier of binding `binding`'s columns (BoundColumn::qualifier, which EXPLAIN shows): its
  // name in a scope of two or more bindings, else none, so that a single table's plans do not
  // change.
  [[nodiscard]] std::string Qualifier(std::size_t binding) const;

  // Two bindings of the same name that share a column name, which make SELECT * a bind error (rule
  // 5 of ADR 0022): the first such pair in FROM order, with the first column (in the first
  // binding's column order) that the second binding has too.
  struct StarConflict {
    std::size_t first = 0;
    std::size_t second = 0;
    std::string column;  // as the first binding declares it
  };
  [[nodiscard]] std::optional<StarConflict> FindStarConflict() const;

  // The binding `qualifier.*` expands, as in DuckDB: the one binding of this block that
  // `qualifier` names, never an enclosing one. A bind error at `span` when none is named so (with
  // the hint that an alias hides the name) or when two or more are, whatever their columns; but
  // kUnsupported when none is and exactly one column of this block has the name and is a STRUCT,
  // whose fields DuckDB expands.
  [[nodiscard]] arrow::Result<std::size_t> StarBinding(std::string_view qualifier,
                                                       SourceSpan span) const;

  struct OuterStar {
    const Scope* scope = nullptr;
    std::size_t binding = 0;
  };
  // The nearest enclosing table named by a qualified star, respecting the visibility of
  // each enclosing ON clause. Local table or column names shadow outer stars.
  [[nodiscard]] arrow::Result<std::optional<OuterStar>> LookUpOuterStar(std::string_view qualifier,
                                                                        SourceSpan span) const;

  // Where column `id` is, if it is a binding's column (and not a computed one).
  [[nodiscard]] std::optional<ColumnLocation> Find(ColumnId id) const;

  // The column at `where`, which must be in range.
  [[nodiscard]] const BindingColumn& column(ColumnLocation where) const;

  // Whether the binding defining `id` here or in an enclosing scope stores it as FLOAT.
  [[nodiscard]] bool StoredAsFloat(ColumnId id) const;

  // Where in this block the subquery stands whose block binds now (its binder sets it first). An
  // aggregate of this block's columns written inside that subquery is then in this block's WHERE
  // or ON, GROUP BY or an aggregate's argument, which DuckDB refuses with a bind error of each, or
  // elsewhere (HAVING, the select list, ORDER BY), an outer aggregate it answers (ADR 0041's
  // decision 23).
  enum class SubqueryPlace : std::uint8_t { kCondition, kGroupBy, kAggregateArgument, kOther };
  void set_subquery_place(SubqueryPlace place) { subquery_place_ = place; }
  [[nodiscard]] SubqueryPlace subquery_place() const { return subquery_place_; }

  // An aggregate written in a subquery can belong to this block. Only a query
  // block's binder installs the callback; a lateral scope cannot register one.
  struct AggregateOutput {
    BoundColumn column;
    bool stored_as_float = false;
  };
  using AggregateBinder = std::function<arrow::Result<AggregateOutput>(const sql::AggregateCall&)>;
  void set_aggregate_binder(const AggregateBinder* bind) { aggregate_binder_ = bind; }
  [[nodiscard]] const AggregateBinder* aggregate_binder() const { return aggregate_binder_; }

  // While binding a subquery above grouping, names still resolve against FROM, but a reference
  // to a grouped column reads its output id. The enclosing binder owns both spans.
  struct GroupOutput {
    struct Alias {
      std::string_view name;
      bool visible;
      std::optional<BoundColumn> key;
      bool stored_as_float = false;
      bool in_having = false;
      bool* used = nullptr;  // records validation even when the subquery discards the reference
    };
    std::span<const BoundColumn> input;
    std::span<const ColumnId> output;
    std::span<const Alias> aliases;
    std::function<std::optional<BoundColumn>(ColumnId)> equivalent_key;
    std::vector<ColumnId>* forwarded_aggregates = nullptr;
    // Like Binder::KeyOf, match the input id rather than comparing written names.
    [[nodiscard]] std::optional<ColumnId> OutputOf(ColumnId id) const;
    [[nodiscard]] ColumnId InputOf(ColumnId id) const;
  };
  void set_group_output(std::optional<GroupOutput> group) { group_output_ = std::move(group); }
  [[nodiscard]] const std::optional<GroupOutput>& group_output() const { return group_output_; }

  // SELECT aliases visible to a subquery in an ordinary aggregate FILTER.
  struct FilterAliases {
    std::span<const sql::SelectItem> items;
    std::size_t before = 0;
  };
  void set_filter_aliases(FilterAliases aliases) { filter_aliases_ = aliases; }
  [[nodiscard]] FilterAliases filter_aliases() const { return filter_aliases_; }

 private:
  std::vector<Binding> bindings_;
  SubqueryPlace subquery_place_ = SubqueryPlace::kOther;
  const AggregateBinder* aggregate_binder_ = nullptr;
  std::optional<GroupOutput> group_output_;
  FilterAliases filter_aliases_;
  bool checks_aggregate_argument_ = false;
  const Scope* outer_ = nullptr;
  const CteFrame* cte_frame_ = nullptr;
  Visibility outer_visible_;  // of `outer_`, where this block is written
};

}  // namespace antb1::plan
