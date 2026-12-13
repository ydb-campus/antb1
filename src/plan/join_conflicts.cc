#include "join_conflicts.h"

#include <algorithm>
#include <cstddef>
#include <ranges>
#include <vector>

#include "antb1/plan/join_kind.h"

#include "join_graph.h"
#include "join_region.h"

namespace antb1::plan {
namespace {

bool Contains(JoinMask set, JoinMask part) { return (set & part) == part; }

JoinMask Reads(const RegionJoin& op) {
  JoinMask reads = 0;
  for (const auto& key : op.keys) {
    reads |= key.left() | key.right();
  }
  for (const auto& residual : op.residuals) {
    reads |= residual.inputs;
  }
  return reads;
}

// An unreferenced side has no smaller anchor proved by this operator.
JoinMask Need(JoinMask side, JoinMask reads) {
  const JoinMask used = side & reads;
  return used != 0 ? used : side;
}

// (A first B) second C = A first (B second C), with FULL handled separately.
// For two LEFT joins the second condition must reject the first join's NULL
// padding of B. One ordinary equality on B suffices, even with other conjuncts.
// A NULL-safe key or an arbitrary residual alone gives no such proof.
bool Associative(const RegionJoin& first, const RegionJoin& second, JoinMask shared) {
  if (first.node().kind == JoinKind::kInner) {
    return true;
  }
  if (first.node().kind != JoinKind::kLeft || second.node().kind != JoinKind::kLeft) {
    return false;
  }
  for (std::size_t i = 0; i < second.keys.size(); ++i) {
    if ((second.keys[i].left() & shared) != 0 && !second.node().keys[i].null_equal) {
      return true;
    }
  }
  return false;
}

// MARK, NULL-aware and scalar lookups only exchange with an independent INNER
// join on the probe side. The same directional rules as SEMI apply there.
bool OnlyExchangesWithInner(JoinKind kind) {
  const auto traits = Traits(kind);
  return traits.appends_mark || traits.null_aware || traits.single_match || traits.one_row;
}

// A total, independent ONE-ROW can move above an INNER parent and then
// down either branch, including the opposite branch after commutation.
// Stop at the first consumer of its value or a different join kind.
std::vector<JoinMask> OneRowAnchors(const RegionJoin& q, const JoinRegion& region) {
  std::vector<JoinMask> anchors{q.left};
  JoinMask scope = q.left | q.right;
  for (const auto& parent : region.joins) {
    if (parent.left != scope && parent.right != scope) {
      continue;
    }
    if (parent.node().kind != JoinKind::kInner || (Reads(parent) & q.right) != 0) {
      break;
    }
    anchors.push_back(parent.left == scope ? parent.right : parent.left);
    scope = parent.left | parent.right;
  }
  // Split independent INNER trees into minimal anchors. A non-INNER
  // subtree stays intact, even if it contains another INNER join.
  for (const auto& child : region.joins | std::views::reverse) {
    if (child.node().kind == JoinKind::kInner) {
      const auto it = std::ranges::find(anchors, child.left | child.right);
      if (it != anchors.end()) {
        *it = child.left;
        anchors.push_back(child.right);
      }
    }
  }
  return anchors;
}

bool BlocksBothRotations(const JoinNode& first, const JoinNode& second) {
  const auto p = first.kind;
  const auto q = second.kind;
  if (p == JoinKind::kFull || q == JoinKind::kFull) {
    return !IsStrictFullJoin(first) || !IsStrictFullJoin(second);
  }
  return (OnlyExchangesWithInner(p) && q != JoinKind::kInner) ||
         (OnlyExchangesWithInner(q) && p != JoinKind::kInner);
}

JoinEligibility Eligibility(const RegionJoin& q, const JoinRegion& region) {
  JoinEligibility out{};
  // Inspect every descendant in the original tree. An implication on a
  // grandchild can force a vertex which triggers a rule on another join.
  for (const auto& p : region.joins) {
    const JoinMask subtree = p.left | p.right;
    const bool on_left = Contains(q.left, subtree);
    if (!on_left && !Contains(q.right, subtree)) {
      continue;
    }
    if (BlocksBothRotations(p.node(), q.node())) {
      const auto reads = Reads(p);
      out.conflicts.push_back({.trigger = p.right, .required = Need(p.left, reads)});
      out.conflicts.push_back({.trigger = p.left, .required = Need(p.right, reads)});
    } else if (p.node().kind == JoinKind::kFull) {
      // Two strict FULL joins admit all three rotations. Each predicate
      // crosses its split, so each rejects padding of the shared input. That
      // input may itself be a subtree, e.g. BC when rotating AB past CD.
      // The original predicates need not read the same base table.
      continue;
    } else if (on_left) {
      if (!Associative(p, q, p.right)) {
        out.conflicts.push_back({.trigger = p.right, .required = Need(p.left, Reads(p))});
      }
      // The remaining pairs admit left associativity-commutativity. If q
      // depends on p's right input, q's own endpoint already requires it.
    } else {
      const auto reads = Reads(p);
      if (!Associative(q, p, p.left)) {
        out.conflicts.push_back({.trigger = p.left, .required = Need(p.right, reads)});
      }
      // Right associativity-commutativity requires two INNER joins.
      if (q.node().kind != JoinKind::kInner || p.node().kind != JoinKind::kInner) {
        out.conflicts.push_back({.trigger = p.right, .required = Need(p.left, reads)});
      }
    }
  }

  const auto traits = Traits(q.node().kind);
  out.fixed_right = traits.one_row || traits.single_match;
  if (traits.one_row) {
    out.left = q.left;
    out.right = q.right;
    out.anchors = OneRowAnchors(q, region);
    // A requirement met by the original probe may fail on another anchor.
    return out;
  }
  JoinMask eligible = Reads(q);
  JoinMask before = 0;
  do {
    before = eligible;
    for (const auto& rule : out.conflicts) {
      if ((eligible & rule.trigger) != 0) {
        eligible |= rule.required;
      }
    }
  } while (eligible != before);
  out.left = Need(q.left, eligible);
  out.right = out.fixed_right ? q.right : Need(q.right, eligible);
  // Obligations guaranteed by the endpoints no longer need a per-split test.
  std::erase_if(out.conflicts, [&](const JoinConflict& rule) {
    return Contains(out.left | out.right, rule.required);
  });
  return out;
}

}  // namespace

bool JoinEligibility::Applies(JoinMask a, JoinMask b) const {
  if ((a & b) != 0 || (fixed_right ? b != right : !Contains(b, right))) {
    return false;
  }
  if (std::ranges::none_of(LeftEndpoints(), [a](JoinMask mask) { return Contains(a, mask); })) {
    return false;
  }
  const JoinMask joined = a | b;
  return std::ranges::all_of(conflicts, [joined](const JoinConflict& rule) {
    return (joined & rule.trigger) == 0 || Contains(joined, rule.required);
  });
}

std::vector<JoinEligibility> DetectJoinConflicts(const JoinRegion& region) {
  std::vector<JoinEligibility> result;
  result.reserve(region.joins.size());
  for (const auto& op : region.joins) {
    result.push_back(Eligibility(op, region));
  }
  return result;
}

}  // namespace antb1::plan
