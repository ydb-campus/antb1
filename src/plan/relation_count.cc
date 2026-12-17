#include "relation_count.h"

#include <algorithm>
#include <cstddef>
#include <deque>
#include <functional>
#include <optional>
#include <string>
#include <string_view>
#include <unordered_map>
#include <variant>
#include <vector>

#include "antb1/plan/catalog.h"
#include "antb1/plan/planner_trace.h"
#include "antb1/sql/ast.h"

namespace antb1::plan {
namespace {

constexpr std::size_t kSaturated = kMaxRelations + 1;

std::size_t AddSaturating(std::size_t a, std::size_t b) {
  return a > kSaturated - b ? kSaturated : a + b;
}

// The CTEs a block can see: its own list up to the one being counted (a CTE's body sees the CTEs
// before it, never itself and never a later one), over the frames of the blocks around it.
struct CteFrame {
  std::vector<const sql::CommonTableExpr*> visible;
  const CteFrame* outer = nullptr;

  [[nodiscard]] const sql::CommonTableExpr* Find(std::string_view lower_name) const {
    for (const CteFrame* frame = this; frame != nullptr; frame = frame->outer) {
      // The innermost list wins; within a list a repeated name is a syntax error, so the first
      // match is the only one.
      const auto it =
          std::ranges::find_if(frame->visible, [lower_name](const sql::CommonTableExpr* cte) {
            return AsciiLower(cte->name) == lower_name;
          });
      if (it != frame->visible.end()) {
        return *it;
      }
    }
    return nullptr;
  }
};

// Every subquery expression `expr` holds, in the order it is written, passed to `fn`; not those of
// a nested query, which is a block of its own that the caller walks in the frame it binds in. A
// subquery inside another one's IN operand belongs to this expression, so the walk descends there.
template <class Fn>
void EachSubqueryOf(const sql::Expr& expr, Fn& fn);

template <class Fn>
struct SubqueryWalk {
  Fn& fn;  // NOLINT(misc-non-private-member-variables-in-classes): a visitor, not a class

  void Of(const sql::Expr& e) const { EachSubqueryOf(e, fn); }
  void Of(const std::optional<sql::Box<sql::Expr>>& e) const {
    if (e.has_value()) {
      EachSubqueryOf(**e, fn);
    }
  }

  void operator()(const sql::ColumnRef& /*c*/) const {}
  void operator()(const sql::Literal& /*l*/) const {}
  void operator()(const sql::WindowCall& call) const {
    for (const sql::Expr* child : sql::WindowOperands(call)) {
      Of(*child);
    }
  }
  void operator()(const sql::AggregateCall& a) const {
    Of(a.arg);
    Of(a.filter);
  }
  void operator()(const sql::UnaryExpr& u) const { Of(*u.operand); }
  void operator()(const sql::BinaryExpr& b) const {
    Of(*b.left);
    Of(*b.right);
  }
  void operator()(const sql::LikeExpr& l) const {
    Of(*l.operand);
    Of(*l.pattern);
  }
  void operator()(const sql::InExpr& in) const {
    Of(*in.operand);
    for (const sql::Expr& value : in.list) {
      Of(value);
    }
  }
  void operator()(const sql::BetweenExpr& b) const {
    Of(*b.operand);
    Of(*b.low);
    Of(*b.high);
  }
  void operator()(const sql::FunctionCall& f) const {
    for (const sql::Expr& arg : f.args) {
      Of(arg);
    }
  }
  void operator()(const sql::CaseExpr& c) const {
    Of(c.operand);
    for (const sql::CaseBranch& branch : c.branches) {
      Of(*branch.when);
      Of(*branch.then);
    }
    Of(c.otherwise);
  }
  void operator()(const sql::ExtractExpr& e) const { Of(*e.source); }
  void operator()(const sql::CastExpr& c) const { Of(*c.operand); }
  void operator()(const sql::IsNullExpr& i) const { Of(*i.operand); }
  void operator()(const sql::DistinctFromExpr& d) const {
    Of(*d.left);
    Of(*d.right);
  }
  // The IN operand first: its text precedes the operator this node is reported at.
  void operator()(const sql::SubqueryExpr& s) const {
    Of(s.operand);
    fn(s);
  }
};

template <class Fn>
void EachSubqueryOf(const sql::Expr& expr, Fn& fn) {
  std::visit(SubqueryWalk<Fn>{.fn = fn}, static_cast<const sql::ExprNode&>(expr));
}

}  // namespace

bool HoldsSubquery(const sql::Expr& expr) {
  bool holds = false;
  const auto found = [&holds](const sql::SubqueryExpr& /*s*/) { holds = true; };
  EachSubqueryOf(expr, found);
  return holds;
}

bool HoldsSubqueryWhere(const sql::Expr& expr,
                        const std::function<bool(const sql::SubqueryExpr&)>& matches) {
  bool holds = false;
  const auto found = [&holds, &matches](const sql::SubqueryExpr& s) {
    holds = holds || matches(s);
  };
  EachSubqueryOf(expr, found);
  return holds;
}

std::optional<SourceSpan> FirstSubquerySpan(const sql::Expr& expr) {
  std::optional<SourceSpan> first;
  const auto found = [&first](const sql::SubqueryExpr& s) {
    if (!first.has_value()) {
      first = s.op_span;
    }
  };
  EachSubqueryOf(expr, found);
  return first;
}

namespace {

// Every subquery expression of `block`'s own expressions, in query order: the select items, each
// FROM item's ON, WHERE, GROUP BY, HAVING, ORDER BY -- the order plan::CheckBlock reports in. Not
// the WITH list's bodies: a CTE is reached through the references to it, or not at all. Nor a
// compound's branches, which are blocks of their own: a compound's own expressions are its ORDER
// BY.
template <class Fn>
void EachSubqueryIn(const sql::SelectStatement& block, Fn fn) {
  static_assert(sql::kSelectStatementFields == 21, "revisit this walk");
  static_assert(sql::kSelectItemKinds == 2, "revisit this walk");
  for (const auto& window : block.windows) {
    for (const sql::Expr* expr : sql::WindowOperands(window.specification)) {
      EachSubqueryOf(*expr, fn);
    }
  }
  for (const sql::SelectItem& item : block.items) {
    if (const sql::SelectExpr* expr = item.expr()) {  // a star holds no subquery
      EachSubqueryOf(*expr, fn);
    }
  }
  for (const sql::FromItem& item : block.from) {
    for (const sql::Expr& on : item.on) {
      EachSubqueryOf(on, fn);
    }
  }
  for (const sql::Expr& e : block.where) {
    EachSubqueryOf(e, fn);
  }
  for (const sql::Expr& e : block.group_by) {
    EachSubqueryOf(e, fn);
  }
  for (const sql::Expr* e : sql::GroupingExprs(block.grouping)) {  // the same place in the query
    EachSubqueryOf(*e, fn);
  }
  for (const sql::Expr& e : block.having) {
    EachSubqueryOf(e, fn);
  }
  for (const sql::OrderItem& item : block.order_by) {
    EachSubqueryOf(item.expr, fn);
  }
}

class Counter {
 public:
  // The relations `block` expands to, saturated; `outer` is the frame around it. A compound's are
  // its branches', each a block in the compound's frame (ADR 0036).
  std::size_t Count(const sql::SelectStatement& block, const CteFrame* outer) {
    static_assert(sql::kSelectStatementFields == 21, "revisit this walk");
    const CteFrame& frame = MakeFrame(block, outer);
    std::size_t total = 0;
    for (const sql::SetBranch& branch : block.set_operation) {
      total = AddSaturating(total, Count(*branch.query, &frame));
      if (total >= kSaturated) {
        return kSaturated;
      }
    }
    for (const sql::FromItem& item : block.from) {
      total = AddSaturating(total, Item(item, frame));
      if (total >= kSaturated) {
        return kSaturated;
      }
    }
    EachSubqueryIn(block, [&](const sql::SubqueryExpr& s) {
      total = AddSaturating(total, Subquery(s, frame));
    });
    return total;
  }

  // The outermost block: the first FROM item whose expansion carries the running total past the
  // limit, so a flat FROM list reports at its 257th item exactly as it did before sub-plans, then
  // its own subqueries, which have no FROM item to report at and carry a span instead.
  //
  // A compound's FROM items are its branches', so a running total runs across them in order and
  // reports at the item (its connector, or the item itself when it is first in its branch) or the
  // subquery that carries it past the limit -- by span, the outermost block having no item of its
  // own to index.
  std::optional<RelationOverflow> Top(const sql::SelectStatement& block) {
    static_assert(sql::kSelectStatementFields == 21, "revisit this walk");
    const CteFrame& frame = MakeFrame(block, nullptr);
    std::size_t total = 0;
    for (const sql::SetBranch& branch : block.set_operation) {
      const sql::SelectStatement& query = *branch.query;
      if (sql::IsNestedQuery(query)) {
        // A parenthesized branch with its own WITH list, compound or tail (ADR 0039): its whole
        // count, reported at the branch, since its items are no block's of this compound.
        total = AddSaturating(total, Count(query, &frame));
        if (total > kMaxRelations) {
          return RelationOverflow{.span = query.span};
        }
        continue;
      }
      const CteFrame& inner = MakeFrame(query, &frame);
      for (const sql::FromItem& item : query.from) {
        total = AddSaturating(total, Item(item, inner));
        if (total > kMaxRelations) {
          return RelationOverflow{
              .span = item.connector == sql::Connector::kFirst ? item.span : item.connector_span};
        }
      }
      std::optional<RelationOverflow> over;
      EachSubqueryIn(query, [&](const sql::SubqueryExpr& s) {
        if (over.has_value()) {
          return;
        }
        total = AddSaturating(total, Subquery(s, inner));
        if (total > kMaxRelations) {
          over = RelationOverflow{.span = s.op_span};
        }
      });
      if (over.has_value()) {
        return over;
      }
    }
    for (std::size_t i = 0; i < block.from.size(); ++i) {
      total = AddSaturating(total, Item(block.from[i], frame));
      if (total > kMaxRelations) {
        return RelationOverflow{.item = i};
      }
    }
    std::optional<RelationOverflow> over;
    EachSubqueryIn(block, [&](const sql::SubqueryExpr& s) {
      if (over.has_value()) {
        return;  // the first one past the limit is the one reported
      }
      total = AddSaturating(total, Subquery(s, frame));
      if (total > kMaxRelations) {
        over = RelationOverflow{.span = s.op_span};
      }
    });
    return over;
  }

 private:
  // The frame `block` counts in, and one frame per CTE of its list holding the CTEs before it.
  // Frames live in a deque, so a reference stays valid as the walk pushes more.
  const CteFrame& MakeFrame(const sql::SelectStatement& block, const CteFrame* outer) {
    std::vector<const sql::CommonTableExpr*> visible;
    visible.reserve(block.with.size());
    for (const sql::CommonTableExpr& cte : block.with) {
      frames_.push_back(CteFrame{.visible = visible, .outer = outer});
      declared_in_.emplace(&cte, &frames_.back());
      visible.push_back(&cte);
    }
    frames_.push_back(CteFrame{.visible = std::move(visible), .outer = outer});
    return frames_.back();
  }

  // The relations one FROM item expands to, in the frame of the block that holds it.
  std::size_t Item(const sql::FromItem& item, const CteFrame& frame) {
    if (const auto* derived = std::get_if<sql::DerivedTable>(&item.source)) {
      return AddSaturating(1, Count(*derived->query, &frame));
    }
    const sql::TableRef* ref = item.table();
    if (ref == nullptr) {
      return 1;
    }
    // A CTE hides a catalog table of the same name (rule 8), and an item written as a string
    // literal names a CTE before it names a path.
    const sql::CommonTableExpr* cte = frame.Find(AsciiLower(ref->name));
    return cte == nullptr ? 1 : AddSaturating(1, Body(*cte));
  }

  // One subquery expression: 1 plus its query, as a derived table counts, since the roadmap binds
  // it as a join input of its own. Its query sees the CTEs of the block that holds it.
  std::size_t Subquery(const sql::SubqueryExpr& s, const CteFrame& frame) {
    return AddSaturating(1, Count(*s.query, &frame));
  }

  // A CTE's body, counted once however often it is referenced.
  std::size_t Body(const sql::CommonTableExpr& cte) {
    const auto memo = memo_.find(&cte);
    if (memo != memo_.end()) {
      return memo->second;
    }
    // A body that reached itself would recurse forever; the parser rejects a repeated name and a
    // body never sees itself, so this is a stop, not a reachable path.
    memo_.emplace(&cte, kSaturated);
    const auto declared = declared_in_.find(&cte);
    const CteFrame* outer = declared == declared_in_.end() ? nullptr : declared->second;
    const std::size_t count = Count(*cte.query, outer);
    memo_[&cte] = count;
    return count;
  }

  std::unordered_map<const sql::CommonTableExpr*, std::size_t> memo_;
  std::unordered_map<const sql::CommonTableExpr*, const CteFrame*> declared_in_;
  std::deque<CteFrame> frames_;
};

}  // namespace

std::size_t CountRelations(const sql::SelectStatement& block) {
  Counter counter;
  return counter.Count(block, nullptr);
}

std::optional<RelationOverflow> RelationsExceedLimit(const sql::SelectStatement& block,
                                                     PlannerTrace* trace) {
  Counter counter;
  const auto over = counter.Top(block);
  if (trace != nullptr) {
    trace->Decision(
        "binding", "relation_limit", over ? TraceOutcome::kRejected : TraceOutcome::kApplied,
        over ? "expanded_limit_exceeded" : "within_limit",
        {{"limit", kMaxRelations}, {"from_item", over && !over->span ? over->item + 1 : 0}});
  }
  return over;
}

namespace {

// The same frames as the count, walked for the blocks rather than for their size.
class Reach {
 public:
  std::size_t Walk(const sql::SelectStatement& block, const CteFrame* outer,
                   bool subquery_expression = false) {
    static_assert(sql::kSelectStatementFields == 21, "revisit this walk");
    const CteFrame& frame = MakeFrame(block, outer);
    std::size_t largest = block.from.size();
    // A compound's branches precede its own ORDER BY, LIMIT and OFFSET in query order.
    for (const sql::SetBranch& branch : block.set_operation) {
      largest = std::max(largest, Walk(*branch.query, &frame, subquery_expression));
    }
    const auto index = blocks_.size();
    blocks_.push_back({.query = &block, .subquery_expression = subquery_expression});
    for (const sql::FromItem& item : block.from) {
      if (const auto* derived = std::get_if<sql::DerivedTable>(&item.source)) {
        largest = std::max(largest, Walk(*derived->query, &frame));
        continue;
      }
      const sql::TableRef* ref = item.table();
      if (ref == nullptr) {
        continue;
      }
      const sql::CommonTableExpr* cte = frame.Find(AsciiLower(ref->name));
      if (cte != nullptr) {
        // Check a CTE once but include its subtree at every reference, even
        // when a later one is inside a subquery expression. Walking the body
        // may rehash the map. References to its values survive a rehash.
        const auto [entry, first] = max_from_.try_emplace(cte, 0);
        auto& width = entry->second;
        if (first) {
          const auto declared = declared_in_.find(cte);
          width = Walk(*cte->query, declared == declared_in_.end() ? nullptr : declared->second);
        }
        largest = std::max(largest, width);
      }
    }
    EachSubqueryIn(block, [&](const sql::SubqueryExpr& s) {
      largest = std::max(largest, Walk(*s.query, &frame, /*subquery_expression=*/true));
    });
    blocks_[index].max_from = largest;
    return largest;
  }

  // Report in query order after the last reference. An unused body is never walked.
  void TraceCtes(PlannerTrace* trace) const {
    for (std::size_t i = 0; i < blocks_.size(); ++i) {
      const auto& declarations = blocks_[i].query->with;
      for (std::size_t j = 0; j < declarations.size(); ++j) {
        const auto reached = max_from_.find(&declarations[j]);
        const bool used = reached != max_from_.end();
        trace->Decision(
            "binding", "cte_reachability", used ? TraceOutcome::kApplied : TraceOutcome::kSkipped,
            used ? "referenced" : "unused",
            {{"block_index", i}, {"cte_index", j}, {"max_from", used ? reached->second : 0}});
      }
    }
  }

  std::vector<ReachableBlock> take() { return std::move(blocks_); }

 private:
  const CteFrame& MakeFrame(const sql::SelectStatement& block, const CteFrame* outer) {
    std::vector<const sql::CommonTableExpr*> visible;
    visible.reserve(block.with.size());
    for (const sql::CommonTableExpr& cte : block.with) {
      frames_.push_back(CteFrame{.visible = visible, .outer = outer});
      declared_in_.emplace(&cte, &frames_.back());
      visible.push_back(&cte);
    }
    frames_.push_back(CteFrame{.visible = std::move(visible), .outer = outer});
    return frames_.back();
  }

  std::vector<ReachableBlock> blocks_;
  std::unordered_map<const sql::CommonTableExpr*, std::size_t> max_from_;
  std::unordered_map<const sql::CommonTableExpr*, const CteFrame*> declared_in_;
  std::deque<CteFrame> frames_;
};

}  // namespace

std::vector<ReachableBlock> ReachableBlocks(const sql::SelectStatement& block,
                                            PlannerTrace* trace) {
  Reach reach;
  reach.Walk(block, nullptr);
  if (trace != nullptr && trace->WantsDecisions()) {
    reach.TraceCtes(trace);
  }
  return reach.take();
}

}  // namespace antb1::plan
