#include "join_conflicts.h"

#include <algorithm>
#include <cstddef>
#include <string_view>
#include <utility>
#include <vector>

#include "antb1/plan/join_kind.h"
#include "antb1/plan/planner_trace.h"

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
bool Associative(const RegionJoin& first, const RegionJoin& second, JoinMask shared,
                 const auto& rotation) {
  if (first.node().kind == JoinKind::kInner) {
    return rotation(true, "inner_associative");
  }
  if (first.node().kind != JoinKind::kLeft || second.node().kind != JoinKind::kLeft) {
    return rotation(false, "not_associative");
  }
  for (std::size_t i = 0; i < second.keys.size(); ++i) {
    if ((second.keys[i].left() & shared) != 0 && !second.node().keys[i].null_equal) {
      return rotation(true, "left_null_rejected", &second.keys[i]);
    }
  }
  return rotation(false, "left_null_rejection_unproved");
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
std::vector<JoinMask> OneRowAnchors(std::size_t index, const JoinRegion& region,
                                    PlannerTrace* trace) {
  const auto& q = region.joins[index];
  const auto record = [&](std::size_t other, JoinMask anchor, TraceOutcome outcome,
                          std::string_view reason) {
    if (trace != nullptr && trace->WantsDecision("one_row_anchor")) {
      const auto& op = region.joins[other];
      trace->Decision("dphyp", "one_row_anchor", outcome, reason,
                      {{"operator", index},
                       {"other", other},
                       {"kind", std::to_underlying(op.node().kind)},
                       {"anchor", anchor},
                       {"left", op.left},
                       {"right", op.right},
                       {"scalar", q.right}});
    }
  };
  std::vector<JoinMask> anchors{q.left};
  record(index, q.left, TraceOutcome::kApplied, "original_probe");
  JoinMask scope = q.left | q.right;
  for (std::size_t i = 0; i < region.joins.size(); ++i) {
    const auto& parent = region.joins[i];
    if (parent.left != scope && parent.right != scope) {
      continue;
    }
    const auto anchor = parent.left == scope ? parent.right : parent.left;
    if (parent.node().kind != JoinKind::kInner) {
      record(i, anchor, TraceOutcome::kRejected, "non_inner_parent");
      break;
    }
    if ((Reads(parent) & q.right) != 0) {
      record(i, anchor, TraceOutcome::kRejected, "scalar_consumer");
      break;
    }
    anchors.push_back(anchor);
    record(i, anchor, TraceOutcome::kApplied, "independent_parent");
    scope = parent.left | parent.right;
  }
  // Split independent INNER trees into minimal anchors. A non-INNER
  // subtree stays intact, even if it contains another INNER join.
  for (std::size_t i = region.joins.size(); i-- > 0;) {
    const auto& child = region.joins[i];
    const auto subtree = child.left | child.right;
    if (child.node().kind == JoinKind::kInner) {
      const auto it = std::ranges::find(anchors, subtree);
      if (it != anchors.end()) {
        *it = child.left;
        anchors.push_back(child.right);
        record(i, subtree, TraceOutcome::kApplied, "split_inner");
      }
    } else if (trace != nullptr && trace->WantsDecision("one_row_anchor") &&
               std::ranges::contains(anchors, subtree)) {
      record(i, subtree, TraceOutcome::kRejected, "cannot_split_subtree");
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

JoinEligibility Eligibility(std::size_t index, const JoinRegion& region, PlannerTrace* trace) {
  const auto& q = region.joins[index];
  JoinEligibility out{};
  // Inspect every descendant in the original tree. An implication on a
  // grandchild can force a vertex which triggers a rule on another join.
  for (std::size_t i = 0; i < region.joins.size(); ++i) {
    const auto& p = region.joins[i];
    const JoinMask subtree = p.left | p.right;
    const bool on_left = Contains(q.left, subtree);
    if (!on_left && !Contains(q.right, subtree)) {
      continue;
    }
    const auto rotation = [&](bool allowed, std::string_view reason,
                              const JoinHyperedge* proof = nullptr) {
      if (trace != nullptr && trace->WantsDecision("rotation")) {
        trace->Decision("dphyp", "rotation",
                        allowed ? TraceOutcome::kApplied : TraceOutcome::kRejected, reason,
                        {{"operator", index},
                         {"kind", std::to_underlying(q.node().kind)},
                         {"descendant", i},
                         {"descendant_kind", std::to_underlying(p.node().kind)},
                         {"on_left", on_left},
                         {"descendant_left", p.left},
                         {"descendant_right", p.right},
                         proof != nullptr ? TraceNumber("predicate", proof->predicate().index)
                                          : TraceNumber("predicate", -1)});
      }
      return allowed;
    };
    const auto require = [&](JoinMask trigger, JoinMask required) {
      out.conflicts.push_back({.trigger = trigger, .required = required});
      if (trace != nullptr) {
        trace->Decision(
            "dphyp", "eligibility", TraceOutcome::kApplied, "implication",
            {{"operator", index}, {"descendant", i}, {"trigger", trigger}, {"required", required}});
      }
    };
    if (BlocksBothRotations(p.node(), q.node())) {
      rotation(false, p.node().kind == JoinKind::kFull || q.node().kind == JoinKind::kFull
                          ? "strict_full_pair_required"
                          : "lookup_requires_inner");
      const auto reads = Reads(p);
      require(p.right, Need(p.left, reads));
      require(p.left, Need(p.right, reads));
    } else if (p.node().kind == JoinKind::kFull) {
      // Two strict FULL joins admit all three rotations. Each predicate
      // crosses its split, so each rejects padding of the shared input. That
      // input may itself be a subtree, e.g. BC when rotating AB past CD.
      // The original predicates need not read the same base table.
      rotation(true, "strict_full_pair");
    } else if (on_left) {
      if (!Associative(p, q, p.right, rotation)) {
        require(p.right, Need(p.left, Reads(p)));
      }
      // The remaining pairs admit left associativity-commutativity. If q
      // depends on p's right input, q's own endpoint already requires it.
      rotation(true, "left_exchange");
    } else {
      const auto reads = Reads(p);
      if (!Associative(q, p, p.left, rotation)) {
        require(p.left, Need(p.right, reads));
      }
      // Right associativity-commutativity requires two INNER joins.
      if (q.node().kind != JoinKind::kInner || p.node().kind != JoinKind::kInner) {
        rotation(false, "right_exchange_requires_inner");
        require(p.right, Need(p.left, reads));
      } else {
        rotation(true, "right_exchange");
      }
    }
  }

  const auto traits = Traits(q.node().kind);
  out.fixed_right = traits.one_row || traits.single_match;
  if (traits.one_row) {
    out.left = q.left;
    out.right = q.right;
    out.anchors = OneRowAnchors(index, region, trace);
    // A requirement met by the original probe may fail on another anchor.
    return out;
  }
  JoinMask eligible = Reads(q);
  JoinMask before = 0;
  do {
    before = eligible;
    for (const auto& rule : out.conflicts) {
      if ((eligible & rule.trigger) != 0) {
        const auto previous = eligible;
        eligible |= rule.required;
        if (trace != nullptr && eligible != previous) {
          trace->Decision("dphyp", "eligibility", TraceOutcome::kApplied, "expand",
                          {{"operator", index},
                           {"trigger", rule.trigger},
                           {"required", rule.required},
                           {"previous", previous},
                           {"eligible", eligible}});
        }
      }
    }
  } while (eligible != before);
  out.left = Need(q.left, eligible);
  out.right = out.fixed_right ? q.right : Need(q.right, eligible);
  // Obligations guaranteed by the endpoints no longer need a per-split test.
  std::erase_if(out.conflicts, [&](const JoinConflict& rule) {
    const bool absorbed = Contains(out.left | out.right, rule.required);
    if (trace != nullptr) {
      trace->Decision("dphyp", "eligibility",
                      absorbed ? TraceOutcome::kApplied : TraceOutcome::kUnchanged,
                      absorbed ? "absorbed" : "conditional",
                      {{"operator", index},
                       {"trigger", rule.trigger},
                       {"required", rule.required},
                       {"left", out.left},
                       {"right", out.right}});
    }
    return absorbed;
  });
  return out;
}

}  // namespace

bool JoinEligibility::Applies(JoinMask a, JoinMask b, std::size_t index,
                              PlannerTrace* trace) const {
  const auto decide = [&](bool allowed, std::string_view reason, JoinMask anchor = 0,
                          JoinConflict failed = {}) {
    if (trace != nullptr && trace->WantsSearch() && trace->WantsDecision("orientation")) {
      trace->Search("dphyp", "orientation",
                    allowed ? TraceOutcome::kApplied : TraceOutcome::kRejected, reason,
                    {{"operator", index},
                     {"left", a},
                     {"right", b},
                     {"left_endpoint", left},
                     {"right_endpoint", right},
                     {"fixed_right", fixed_right},
                     {"anchors", LeftEndpoints().size()},
                     {"anchor", anchor},
                     {"trigger", failed.trigger},
                     {"required", failed.required}});
    }
    return allowed;
  };
  if ((a & b) != 0) {
    return decide(false, "overlap");
  }
  if (fixed_right ? b != right : !Contains(b, right)) {
    return decide(false, fixed_right ? "fixed_right" : "missing_right");
  }
  const auto endpoints = LeftEndpoints();
  const auto anchor =
      std::ranges::find_if(endpoints, [a](JoinMask mask) { return Contains(a, mask); });
  if (anchor == endpoints.end()) {
    return decide(false, "missing_anchor");
  }
  const JoinMask joined = a | b;
  for (const auto& rule : conflicts) {
    if ((joined & rule.trigger) != 0 && !Contains(joined, rule.required)) {
      return decide(false, "unsatisfied_implication", *anchor, rule);
    }
  }
  return decide(true, "eligible", *anchor);
}

std::vector<JoinEligibility> DetectJoinConflicts(const JoinRegion& region, PlannerTrace* trace) {
  std::vector<JoinEligibility> result;
  result.reserve(region.joins.size());
  for (std::size_t i = 0; i < region.joins.size(); ++i) {
    result.push_back(Eligibility(i, region, trace));
    if (trace != nullptr && trace->WantsDecision("eligibility")) {
      const auto& op = region.joins[i];
      const auto& rule = result.back();
      trace->Decision("dphyp", "eligibility", TraceOutcome::kApplied, "endpoints",
                      {{"operator", i},
                       {"node_id", trace->NodeId(op.original)},
                       {"kind", std::to_underlying(op.node().kind)},
                       {"reads", Reads(op)},
                       {"left", rule.left},
                       {"right", rule.right},
                       {"fixed_right", rule.fixed_right},
                       {"anchors", rule.LeftEndpoints().size()},
                       {"conflicts", rule.conflicts.size()}});
    }
  }
  return result;
}

}  // namespace antb1::plan
