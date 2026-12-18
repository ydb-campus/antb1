#include "../join_conflicts.h"

#include <algorithm>
#include <array>
#include <compare>
#include <cstddef>
#include <memory>
#include <set>
#include <utility>
#include <vector>

#include <gtest/gtest.h>

#include "antb1/plan/join_kind.h"
#include "antb1/plan/logical_plan.h"
#include "antb1/plan/planner_trace.h"

#include "../join_graph.h"
#include "../join_region.h"
#include "trace_test_util.h"

namespace antb1::plan {
namespace {

constexpr JoinMask kA = JoinVertex(0);
constexpr JoinMask kB = JoinVertex(1);
constexpr JoinMask kC = JoinVertex(2);
constexpr JoinMask kD = JoinVertex(3);
constexpr JoinMask kE = JoinVertex(4);

// Supply just the contract consumed by conflict detection. A missing key
// endpoint denotes a one-sided or constant ON expression, except for ONE-ROW.
void Add(JoinRegion& region, JoinKind kind, JoinMask left, JoinMask right, JoinMask key_left,
         JoinMask key_right, bool null_equal = false, JoinMask residual = 0) {
  JoinNode node{.kind = kind};
  RegionJoin op{.left = left, .right = right};
  const auto id = region.joins.size() * 2;
  if (key_left != 0 && key_right != 0) {
    node.keys.push_back({.null_equal = null_equal});
    op.keys.emplace_back(key_left, key_right, JoinPredicateId{id});
  }
  if ((op.keys.empty() && kind != JoinKind::kOneRow) || residual != 0) {
    op.residuals.push_back({.predicate = JoinPredicateId{id + 1}, .inputs = residual});
  }
  op.original = std::make_shared<const LogicalNode>(std::move(node));
  region.joins.push_back(std::move(op));
}

// A tree is either (a p b) q c or c q (a p b). Operators retain their identity
// even if both have the same kind. The lower operator p has index 'child'.
struct Tree {
  std::size_t child;
  bool on_left;
  JoinMask a;
  JoinMask b;
  JoinMask c;

  auto operator<=>(const Tree&) const = default;
};

struct Operation {
  JoinKind kind;
  JoinMask reads;
  bool null_equal;

  bool CanSwap() const {
    return kind == JoinKind::kInner || (kind == JoinKind::kFull && !null_equal);
  }
};

// Kind pairs for (X p Y) q Z -> (X q Z) p Y. For MARK, NULL-aware and
// proven scalar joins this exchange with INNER and its mirrors are the only moves.
bool CanExchange(JoinKind p, JoinKind q) {
  if (p == JoinKind::kFull || q == JoinKind::kFull) {
    return p == q;  // Also check strictness where keys can be NULL-equal.
  }
  const auto lookup = [](JoinKind kind) {
    return kind == JoinKind::kMark || kind == JoinKind::kNullAwareMark ||
           kind == JoinKind::kNullAwareAnti || kind == JoinKind::kSingle ||
           kind == JoinKind::kOneRow;
  };
  if (lookup(p) || lookup(q)) {
    return p == JoinKind::kInner || q == JoinKind::kInner;
  }
  return true;
}

// Generate the closure by *rewriting* trees using the identities in ADR 0044.
// This side of the comparison knows nothing about eligibility or implications.
std::set<Tree> Closure(const std::array<Operation, 2>& ops, bool on_left) {
  std::set<Tree> seen;
  std::vector<Tree> pending;
  const auto add = [&](std::size_t child, bool left, JoinMask a, JoinMask b, JoinMask c) {
    const Tree tree{.child = child, .on_left = left, .a = a, .b = b, .c = c};
    if (seen.insert(tree).second) {
      pending.push_back(tree);
    }
  };
  add(0, on_left, kA, kB, kC);
  while (!pending.empty()) {
    const auto [child, left, a, b, c] = pending.back();
    pending.pop_back();
    const auto parent = 1 - child;
    const auto& p = ops[child];
    const auto& q = ops[parent];
    if (p.CanSwap()) {
      add(child, left, b, a, c);
    }
    if (q.CanSwap()) {
      add(child, !left, a, b, c);
    }
    if (!CanExchange(p.kind, q.kind)) {
      continue;
    }
    if (p.kind == JoinKind::kFull) {
      // For two ordinary FULL equalities the swaps above can put either
      // shared input at a in (a p b) q c. This single exchange then
      // generates all three identities. Neither key may match padding.
      if (!p.null_equal && !q.null_equal && left && (q.reads & a) != 0) {
        add(parent, true, a, c, b);
      }
      continue;
    }
    const bool both_left = p.kind == JoinKind::kLeft && q.kind == JoinKind::kLeft;
    if (left) {
      if ((q.reads & a) != 0) {
        add(parent, true, a, c, b);  // (a q c) p b
      } else if (p.kind == JoinKind::kInner || (both_left && !q.null_equal)) {
        add(parent, false, b, c, a);  // a p (b q c)
      }
    } else if ((q.reads & a) != 0) {
      if (q.kind == JoinKind::kInner || (both_left && !p.null_equal)) {
        add(parent, true, c, a, b);  // (c q a) p b
      }
    } else if (p.kind == JoinKind::kInner && q.kind == JoinKind::kInner) {
      add(parent, false, c, b, a);  // a p (c q b)
    }
  }
  return seen;
}

void CompareWithClosure(const Operation& lower, const Operation& upper, bool left) {
  const std::array ops{lower, upper};
  JoinRegion region;
  Add(region, lower.kind, kA, kB, lower.reads & kA, lower.reads & kB, lower.null_equal);
  const JoinMask shared = upper.reads & (kA | kB);
  if (left) {
    Add(region, upper.kind, kA | kB, kC, shared, upper.reads & kC, upper.null_equal);
  } else {
    Add(region, upper.kind, kC, kA | kB, upper.reads & kC, shared, upper.null_equal);
  }
  const auto rules = DetectJoinConflicts(region);
  ASSERT_EQ(rules.size(), 2U);
  const auto allowed = [&](std::size_t i, JoinMask a, JoinMask b) {
    return rules[i].Applies(a, b) || (ops[i].CanSwap() && rules[i].Applies(b, a));
  };
  const auto expected = Closure(ops, left);
  // All 24 ordered trees, including trees the original can never reach.
  std::array vertices{kA, kB, kC};
  do {
    const auto [a, b, c] = vertices;
    for (std::size_t i = 0; i < ops.size(); ++i) {
      for (const bool on_left : {false, true}) {
        const bool actual =
            allowed(i, a, b) && (on_left ? allowed(1 - i, a | b, c) : allowed(1 - i, c, a | b));
        const Tree candidate{.child = i, .on_left = on_left, .a = a, .b = b, .c = c};
        EXPECT_EQ(actual, expected.contains(candidate))
            << "lower operator " << i << " on left " << on_left << " leaves " << a << b << c;
      }
    }
  } while (std::ranges::next_permutation(vertices).found);
}

constexpr std::array kKeyedKinds{
    JoinKind::kInner,         JoinKind::kLeft,          JoinKind::kSemi,
    JoinKind::kAnti,          JoinKind::kFull,          JoinKind::kMark,
    JoinKind::kNullAwareMark, JoinKind::kNullAwareAnti, JoinKind::kSingle};

TEST(JoinConflictsTest, AllThreeInputSingleKeyTreesMatchLocalRewriteClosure) {
  for (const auto lower : kKeyedKinds) {
    for (const auto upper : kKeyedKinds) {
      for (const auto shared : {kA, kB}) {
        if (shared == kB && !Traits(lower).outputs_right) {
          continue;  // A predicate above a hidden witness cannot read B.
        }
        for (const bool left : {false, true}) {
          for (const bool lower_nulls : {false, true}) {
            for (const bool upper_nulls : {false, true}) {
              if ((lower_nulls && Traits(lower).null_aware) ||
                  (upper_nulls && Traits(upper).null_aware)) {
                continue;  // NULL-aware joins require an ordinary key.
              }
              SCOPED_TRACE(::testing::Message()
                           << ToString(lower) << " / " << ToString(upper) << " shared=" << shared
                           << " left=" << left << " NULL modes=" << lower_nulls << upper_nulls);
              CompareWithClosure({.kind = lower, .reads = kA | kB, .null_equal = lower_nulls},
                                 {.kind = upper, .reads = shared | kC, .null_equal = upper_nulls},
                                 left);
            }
          }
        }
      }
    }
  }
}

TEST(JoinConflictsTest, OneRowPlacementsMatchLocalRewriteClosure) {
  constexpr Operation kScalar{.kind = JoinKind::kOneRow, .reads = 0, .null_equal = false};
  for (const auto kind : kKeyedKinds) {
    SCOPED_TRACE(ToString(kind));
    // (A p B) ONE-ROW C may attach C to either child only when p is INNER.
    CompareWithClosure({.kind = kind, .reads = kA | kB, .null_equal = false}, kScalar, true);
    for (const bool left : {false, true}) {
      SCOPED_TRACE(left);
      // Starting on A must also reach the mirror on C across an independent
      // INNER. A predicate reading B must wait for the scalar producer.
      CompareWithClosure(kScalar, {.kind = kind, .reads = kA | kC, .null_equal = false}, left);
      CompareWithClosure(kScalar, {.kind = kind, .reads = kB | kC, .null_equal = false}, left);
    }
  }
  CompareWithClosure(kScalar, kScalar, true);
}

TEST(JoinConflictsTest, OneRowMirrorKeepsFullTogetherAndStopsAtResidualConsumer) {
  // ((A ONE-ROW B) INNER (C FULL D)) INNER E. Only the last residual reads B.
  JoinRegion region;
  Add(region, JoinKind::kOneRow, kA, kB, 0, 0);
  Add(region, JoinKind::kFull, kC, kD, kC, kD);
  Add(region, JoinKind::kInner, kA | kB, kC | kD, kA, kC);
  Add(region, JoinKind::kInner, kA | kB | kC | kD, kE, kA, kE, false, kB);
  const auto rules = DetectJoinConflicts(region);
  const auto& scalar = rules.front();
  EXPECT_TRUE(scalar.Applies(kA, kB));
  EXPECT_TRUE(scalar.Applies(kC | kD, kB));
  EXPECT_FALSE(scalar.Applies(kC, kB));
  EXPECT_FALSE(scalar.Applies(kD, kB));
  EXPECT_FALSE(scalar.Applies(kE, kB));
  EXPECT_FALSE(rules.back().Applies(kA, kE));
}

TEST(JoinConflictsTest, ScalarPlacementsRequireNonemptyProbeAndExactBuild) {
  for (const auto kind : {JoinKind::kSingle, JoinKind::kOneRow}) {
    SCOPED_TRACE(ToString(kind));
    JoinRegion region;
    Add(region, JoinKind::kInner, kA, kB, kA, kB);
    Add(region, kind, kA | kB, kC, kind == JoinKind::kSingle ? kA : 0, kC);
    const auto rules = DetectJoinConflicts(region);
    const auto& scalar = rules.back();
    EXPECT_TRUE(scalar.Applies(kA | kB, kC));
    EXPECT_TRUE(scalar.Applies(kA, kC));
    EXPECT_EQ(scalar.Applies(kB, kC), kind == JoinKind::kOneRow);
    EXPECT_FALSE(scalar.Applies(0, kC));
    EXPECT_FALSE(scalar.Applies(kA, kB | kC));
  }
}

// ((A p B) q C) r D. Record each split at its operator's original
// index, so a bushy tree has one identity whichever sibling is visited first.
using Split = std::pair<JoinMask, JoinMask>;
using FourInputs = std::array<Split, 3>;
using JoinKinds = std::array<JoinKind, 3>;

bool CanSwap(JoinKind kind) { return kind == JoinKind::kInner || kind == JoinKind::kFull; }

std::set<FourInputs> FourInputClosure(const JoinKinds& joins, JoinMask probe, JoinMask last) {
  // A right-only ON stays anchored to the original AB pair.
  const std::array reads{kA | kB, (probe == 0 ? kA | kB : probe) | kC, last | kD};
  std::set<FourInputs> seen;
  std::vector<FourInputs> pending;
  const auto add = [&](const FourInputs& tree) {
    if (seen.insert(tree).second) {
      pending.push_back(tree);
    }
  };
  add({{{kA, kB}, {kA | kB, kC}, {kA | kB | kC, kD}}});
  while (!pending.empty()) {
    const auto tree = pending.back();
    pending.pop_back();
    for (std::size_t i = 0; i < tree.size(); ++i) {
      const auto [left, right] = tree[i];
      if (CanSwap(joins[i])) {
        auto swapped = tree;
        swapped[i] = {right, left};
        add(swapped);
      }
      // In these families swaps and this exchange generate the other
      // permitted identities too. All FULL keys here are strict.
      // (X p Y) q Z -> (X q Z) p Y requires q independent of Y.
      for (std::size_t j = 0; j < tree.size(); ++j) {
        const auto [x, y] = tree[j];
        if (left == (x | y) && (reads[i] & y) == 0 && CanExchange(joins[j], joins[i])) {
          auto rotated = tree;
          rotated[i] = {x, right};
          rotated[j] = {x | right, y};
          add(rotated);
        }
      }
    }
  }
  return seen;
}

std::set<FourInputs> AdmittedTrees(const JoinKinds& joins,
                                   const std::vector<JoinEligibility>& rules) {
  // Independently enumerate all five binary shapes, 24 leaf orders and six
  // assignments of the three original operators to the internal nodes.
  std::set<FourInputs> result;
  std::array vertices{kA, kB, kC, kD};
  do {
    const auto [a, b, c, d] = vertices;
    std::array<std::size_t, 3> order{0, 1, 2};
    do {
      const auto try_tree = [&](Split first, Split second, Split root) {
        FourInputs tree;
        tree[order[0]] = first;
        tree[order[1]] = second;
        tree[order[2]] = root;
        for (std::size_t i = 0; i < tree.size(); ++i) {
          const auto [left, right] = tree[i];
          if (!rules[i].Applies(left, right) &&
              (!CanSwap(joins[i]) || !rules[i].Applies(right, left))) {
            return;
          }
        }
        result.insert(tree);
      };
      try_tree({a, b}, {a | b, c}, {a | b | c, d});
      try_tree({b, c}, {a, b | c}, {a | b | c, d});
      try_tree({a, b}, {c, d}, {a | b, c | d});
      try_tree({b, c}, {b | c, d}, {a, b | c | d});
      try_tree({c, d}, {b, c | d}, {a, b | c | d});
    } while (std::ranges::next_permutation(order).found);
  } while (std::ranges::next_permutation(vertices).found);
  return result;
}

TEST(JoinConflictsTest, FourInputTreesMatchClosureForSingleAndCompoundProbeDependencies) {
  for (const auto kind : {JoinKind::kLeft, JoinKind::kSemi, JoinKind::kAnti, JoinKind::kMark,
                          JoinKind::kNullAwareMark, JoinKind::kNullAwareAnti, JoinKind::kSingle}) {
    const JoinKinds joins{JoinKind::kInner, kind, JoinKind::kInner};
    for (const auto probe : {JoinMask{0}, kA, kB, kA | kB}) {
      if (Traits(kind).null_aware && probe != kA && probe != kB) {
        continue;  // No residual or compound condition on IN or NOT IN.
      }
      if (kind == JoinKind::kSingle && probe == 0) {
        continue;  // The grouping-key proof requires an equality key.
      }
      for (const auto last : {kA, kB, kA | kB, kC}) {
        if (!Traits(kind).outputs_right && last == kC) {
          continue;  // C is hidden from the last join.
        }
        SCOPED_TRACE(::testing::Message()
                     << ToString(kind) << " probe=" << probe << " last=" << last);
        JoinRegion region;
        Add(region, JoinKind::kInner, kA, kB, kA, kB);
        const auto attach = [&](JoinKind op, JoinMask left, JoinMask right, JoinMask reads) {
          if (reads == 0) {
            Add(region, op, left, right, 0, 0, false, right);
          } else if (reads == (kA | kB)) {
            Add(region, op, left, right, kA, right, false, kB);
          } else {
            Add(region, op, left, right, reads, right);
          }
        };
        attach(kind, kA | kB, kC, probe);
        attach(JoinKind::kInner, kA | kB | kC, kD, last);
        const auto rules = DetectJoinConflicts(region);
        ASSERT_EQ(rules.size(), 3U);
        EXPECT_EQ(AdmittedTrees(joins, rules), FourInputClosure(joins, probe, last));
        if (last == kC) {
          // A padded read must bring along exactly the original probe's producers.
          EXPECT_EQ(rules.back().left, kC | (probe == 0 ? kA | kB : probe));
        } else if (last == kA || last == kB) {
          // The same constraint is conditional when C was not read.
          EXPECT_EQ(rules.back().Applies(last | kC, kD), probe == last);
        }
      }
    }
  }
}

TEST(JoinConflictsTest, SharedProbeKeepsMarkAndMembershipOrderAcrossAnIndependentInner) {
  // ((A p B) q C) INNER D. The inner join can run before, between or
  // after the two lookups. Neither lookup can cross the other.
  constexpr std::array kLookups{JoinKind::kMark, JoinKind::kNullAwareMark, JoinKind::kNullAwareAnti,
                                JoinKind::kSingle};
  for (const auto p : kLookups) {
    for (const auto q : kLookups) {
      SCOPED_TRACE(::testing::Message() << ToString(p) << " / " << ToString(q));
      const JoinKinds joins{p, q, JoinKind::kInner};
      JoinRegion region;
      Add(region, p, kA, kB, kA, kB);
      Add(region, q, kA | kB, kC, kA, kC);
      Add(region, JoinKind::kInner, kA | kB | kC, kD, kA, kD);
      const auto rules = DetectJoinConflicts(region);
      ASSERT_EQ(rules.size(), 3U);
      EXPECT_EQ(AdmittedTrees(joins, rules), FourInputClosure(joins, kA, kA));
    }
  }
}

constexpr JoinKinds kAllFull{JoinKind::kFull, JoinKind::kFull, JoinKind::kFull};

void CompareFourInputFullClosure(const JoinKinds& joins) {
  SCOPED_TRACE(::testing::Message()
               << ToString(joins[0]) << " / " << ToString(joins[1]) << " / " << ToString(joins[2]));
  for (const auto probe : {kA, kB}) {
    for (const auto last : {kA, kB, kC}) {
      SCOPED_TRACE(::testing::Message() << "probe=" << probe << " last=" << last);
      JoinRegion region;
      Add(region, joins[0], kA, kB, kA, kB);
      Add(region, joins[1], kA | kB, kC, probe, kC);
      Add(region, joins[2], kA | kB | kC, kD, last, kD);
      const auto rules = DetectJoinConflicts(region);
      ASSERT_EQ(rules.size(), 3U);
      EXPECT_EQ(AdmittedTrees(joins, rules), FourInputClosure(joins, probe, last));
      if (joins == kAllFull && last == kC) {
        // After joining C to the probe, A=B and C=D both reject padding
        // of that combined input even though their original keys are disjoint.
        EXPECT_TRUE(rules.back().Applies(probe | kC, kD));
      }
    }
  }
}

TEST(JoinConflictsTest, FourStrictFullInputsMatchRewriteClosureForChainsAndStars) {
  CompareFourInputFullClosure(kAllFull);
}

TEST(JoinConflictsTest, FourInputMixedFullTreesMatchRewriteClosure) {
  // Every placement of FULL among INNER joins and at most one LEFT.
  for (auto joins : {JoinKinds{JoinKind::kFull, JoinKind::kInner, JoinKind::kInner},
                     JoinKinds{JoinKind::kFull, JoinKind::kFull, JoinKind::kInner},
                     JoinKinds{JoinKind::kFull, JoinKind::kFull, JoinKind::kLeft},
                     JoinKinds{JoinKind::kFull, JoinKind::kInner, JoinKind::kLeft}}) {
    std::ranges::sort(joins);
    do {
      CompareFourInputFullClosure(joins);
    } while (std::ranges::next_permutation(joins).found);
  }
}

TEST(JoinConflictsTest, PaddedReadNeedsTransitiveClosureThroughAllDescendants) {
  JoinRegion region;
  Add(region, JoinKind::kLeft, kA, kB, kA, kB);
  Add(region, JoinKind::kLeft, kA | kB, kC, kB, kC);
  Add(region, JoinKind::kInner, kA | kB | kC, kD, kC, kD);
  const auto rules = DetectJoinConflicts(region);
  // The strict LEFT joins may associate. For the INNER, C requires B which
  // then requires A. The B -> A rule is visited before the C -> B rule.
  EXPECT_TRUE(rules[1].Applies(kB, kC));
  EXPECT_EQ(rules[2].left, kA | kB | kC);
  EXPECT_FALSE(rules[2].Applies(kB | kC, kD));
  EXPECT_TRUE(rules[2].Applies(kA | kB | kC, kD));
}

TEST(JoinConflictsTest, AnyTriggerVertexRequiresEveryKeyAndResidualProducer) {
  JoinRegion region;
  Add(region, JoinKind::kInner, kA, kB, kA, kB);
  Add(region, JoinKind::kInner, kC, kD, kC, kD);
  Add(region, JoinKind::kLeft, kA | kB, kC | kD, kA, kC, false, kB);
  Add(region, JoinKind::kInner, kA | kB | kC | kD, kE, kA, kE);
  const auto rules = DetectJoinConflicts(region);
  const auto& edge = rules.back();
  EXPECT_EQ(edge.left, kA);
  EXPECT_TRUE(edge.Applies(kA, kE));
  for (const auto trigger : {kC, kD, kC | kD}) {
    EXPECT_FALSE(edge.Applies(kA | trigger, kE));
    EXPECT_FALSE(edge.Applies(kA, kE | trigger));
    EXPECT_TRUE(edge.Applies(kA | kB | trigger, kE));
  }
  EXPECT_FALSE(edge.Applies(kA | kE, kE));
}

TEST(JoinConflictsTest, RightDescendantsKeepTheCompleteWitnessTogether) {
  for (const auto kind : {JoinKind::kSemi, JoinKind::kAnti, JoinKind::kMark,
                          JoinKind::kNullAwareMark, JoinKind::kNullAwareAnti}) {
    SCOPED_TRACE(ToString(kind));
    JoinRegion region;
    Add(region, JoinKind::kInner, kB, kC, kB, kC);
    Add(region, JoinKind::kInner, kB | kC, kD, kC, kD);
    Add(region, kind, kA, kB | kC | kD, kA, kD);
    const auto rules = DetectJoinConflicts(region);
    const auto& edge = rules.back();
    EXPECT_EQ(edge.right, kB | kC | kD);
    EXPECT_FALSE(edge.Applies(kA, kC | kD));
    EXPECT_TRUE(edge.Applies(kA, kB | kC | kD));
  }
}

TEST(JoinConflictsTest, UnreferencedSideAnchorsBothItsOwnEdgeAndLaterImplications) {
  JoinRegion region;
  Add(region, JoinKind::kInner, kA, kB, kA, kB);
  Add(region, JoinKind::kLeft, kA | kB, kC, 0, 0, false, kC);
  Add(region, JoinKind::kInner, kA | kB | kC, kD, kC, kD);
  const auto rules = DetectJoinConflicts(region);
  EXPECT_EQ(rules[1].left, kA | kB);
  EXPECT_EQ(rules[2].left, kA | kB | kC);
  EXPECT_FALSE(rules[2].Applies(kA | kC, kD));
}

TEST(JoinConflictsTest, TraceExplainsLeftNullRejectionAndTransitiveEndpointClosure) {
  for (const bool null_equal : {false, true}) {
    JoinRegion region;
    Add(region, JoinKind::kLeft, kA, kB, kA, kB);
    Add(region, JoinKind::kLeft, kA | kB, kC, kB, kC, null_equal);
    Add(region, JoinKind::kInner, kA | kB | kC, kD, kC, kD);
    const auto baseline = DetectJoinConflicts(region);
    testing::TraceRecorder events;
    PlannerTrace trace(events);
    trace.Start();
    trace.SetRegion(3);
    const auto rules = DetectJoinConflicts(region, &trace);
    EXPECT_EQ(rules[1].Applies(kB, kC, 1, &trace), !null_equal);
    trace.Finish(true);
    EXPECT_EQ(rules[1].left, baseline[1].left);
    EXPECT_EQ(rules[2].left, baseline[2].left);
    EXPECT_EQ(events.Find("orientation"), nullptr);
    const auto* proof =
        events.Find("rotation", null_equal ? "left_null_rejection_unproved" : "left_null_rejected");
    ASSERT_NE(proof, nullptr);
    EXPECT_EQ(proof->region_id, 3U);
    EXPECT_EQ(proof->outcome, null_equal ? TraceOutcome::kRejected : TraceOutcome::kApplied);
    EXPECT_EQ(testing::Fact(*proof, "operator"), 1);
    EXPECT_EQ(testing::Fact(*proof, "descendant"), 0);
    EXPECT_EQ(testing::Fact(*proof, "predicate"), null_equal ? -1 : 2);
    // C needs B, then B needs A. The second implication fires on the next pass.
    EXPECT_TRUE(std::ranges::any_of(events.events, [](const TraceEvent& event) {
      return event.rule == "eligibility" && event.reason == "expand" &&
             testing::Fact(event, "operator") == 2 &&
             testing::Fact(event, "previous") == (kB | kC | kD) &&
             testing::Fact(event, "eligible") == (kA | kB | kC | kD);
    }));
    EXPECT_NE(events.Find("eligibility", "absorbed"), nullptr);
    EXPECT_TRUE(rules[2].conflicts.empty());
  }
}

TEST(JoinConflictsTest, TraceDistinguishesStrictFullAndLookupRotationRestrictions) {
  for (const auto lower :
       {JoinKind::kFull, JoinKind::kMark, JoinKind::kNullAwareAnti, JoinKind::kSingle}) {
    JoinRegion region;
    Add(region, lower, kA, kB, kA, kB);
    Add(region, lower == JoinKind::kFull ? JoinKind::kFull : JoinKind::kLeft, kA | kB, kC, kA, kC);
    Add(region, JoinKind::kInner, kA | kB | kC, kD, kA, kD);
    testing::TraceRecorder events;
    PlannerTrace trace(events, {.rule = "rotation"});
    trace.Start();
    const auto rules = DetectJoinConflicts(region, &trace);
    trace.Finish(true);
    const bool full = lower == JoinKind::kFull;
    EXPECT_EQ(rules[1].Applies(kA, kC), full);
    const auto* blocked =
        events.Find("rotation", full ? "strict_full_pair_required" : "lookup_requires_inner");
    ASSERT_NE(blocked, nullptr);
    EXPECT_EQ(blocked->outcome, TraceOutcome::kRejected);
    EXPECT_EQ(testing::Fact(*blocked, "descendant_kind"), std::to_underlying(lower));
    EXPECT_NE(events.Find("rotation", full ? "strict_full_pair" : "left_exchange"), nullptr);
    EXPECT_EQ(events.Find("eligibility"), nullptr);
  }
}

TEST(JoinConflictsTest, TraceFollowsScalarAnchorsUntilAConsumerAndKeepsFullIntact) {
  constexpr auto kF = JoinVertex(5);
  JoinRegion region;
  Add(region, JoinKind::kInner, kA, kB, kA, kB);
  Add(region, JoinKind::kOneRow, kA | kB, kC, 0, 0);
  Add(region, JoinKind::kFull, kD, kE, kD, kE);
  Add(region, JoinKind::kInner, kA | kB | kC, kD | kE, kA, kD);
  Add(region, JoinKind::kInner, kA | kB | kC | kD | kE, kF, kA, kF, false, kC);
  testing::TraceRecorder events;
  PlannerTrace trace(events, {.level = TraceLevel::kSearch});
  trace.Start();
  const auto rules = DetectJoinConflicts(region, &trace);
  const auto& scalar = rules[1];
  EXPECT_TRUE(scalar.Applies(kA, kC, 1, &trace));
  EXPECT_TRUE(scalar.Applies(kD | kE, kC, 1, &trace));
  EXPECT_FALSE(scalar.Applies(kD, kC, 1, &trace));
  EXPECT_FALSE(scalar.Applies(kB, kC | kD, 1, &trace));
  trace.Finish(true);
  EXPECT_EQ(scalar.anchors, DetectJoinConflicts(region)[1].anchors);
  EXPECT_NE(events.Find("one_row_anchor", "split_inner"), nullptr);
  EXPECT_NE(events.Find("one_row_anchor", "independent_parent"), nullptr);
  const auto* blocked = events.Find("one_row_anchor", "scalar_consumer");
  ASSERT_NE(blocked, nullptr);
  EXPECT_EQ(testing::Fact(*blocked, "other"), 4);
  EXPECT_EQ(testing::Fact(*blocked, "anchor"), kF);
  const auto* intact = events.Find("one_row_anchor", "cannot_split_subtree");
  ASSERT_NE(intact, nullptr);
  EXPECT_EQ(testing::Fact(*intact, "anchor"), kD | kE);
  EXPECT_NE(events.Find("orientation", "missing_anchor"), nullptr);
  EXPECT_NE(events.Find("orientation", "fixed_right"), nullptr);
}

TEST(JoinConflictsTest, SearchTraceNamesFirstUnmetImplicationForThisOrientation) {
  JoinRegion region;
  Add(region, JoinKind::kInner, kA, kB, kA, kB);
  Add(region, JoinKind::kLeft, kA | kB, kC, kB, kC);
  Add(region, JoinKind::kInner, kA | kB | kC, kD, kA, kD);
  testing::TraceRecorder events;
  PlannerTrace trace(events, {.level = TraceLevel::kSearch, .region_id = 4});
  trace.Start();
  const auto rules = DetectJoinConflicts(region, &trace);
  EXPECT_FALSE(rules.back().Applies(kA | kC, kD, 2, &trace));
  EXPECT_EQ(events.Find("orientation"), nullptr);
  trace.SetRegion(4);
  const auto traced = DetectJoinConflicts(region, &trace);
  const auto& rule = traced.back();
  EXPECT_FALSE(rule.Applies(kA | kC, kD, 2, &trace));
  EXPECT_TRUE(rule.Applies(kA | kB | kC, kD, 2, &trace));
  EXPECT_FALSE(rule.Applies(kD, kA, 2, &trace));
  EXPECT_FALSE(rule.Applies(kD | kA, kD, 2, &trace));
  trace.Finish(true);
  EXPECT_NE(events.Find("eligibility", "conditional"), nullptr);
  EXPECT_NE(events.Find("orientation", "overlap"), nullptr);
  EXPECT_NE(events.Find("orientation", "missing_right"), nullptr);
  const auto* failed = events.Find("orientation", "unsatisfied_implication");
  ASSERT_NE(failed, nullptr);
  EXPECT_EQ(failed->region_id, 4U);
  EXPECT_EQ(failed->outcome, TraceOutcome::kRejected);
  EXPECT_EQ(testing::Fact(*failed, "operator"), 2);
  EXPECT_EQ(testing::Fact(*failed, "trigger"), kC);
  EXPECT_EQ(testing::Fact(*failed, "required"), kB);
  const auto* accepted = events.Find("orientation", "eligible");
  ASSERT_NE(accepted, nullptr);
  EXPECT_EQ(testing::Fact(*accepted, "anchor"), kA);
}

}  // namespace
}  // namespace antb1::plan
