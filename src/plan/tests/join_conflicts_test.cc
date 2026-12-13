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

#include "../join_graph.h"
#include "../join_region.h"

namespace antb1::plan {
namespace {

constexpr JoinMask kA = JoinVertex(0);
constexpr JoinMask kB = JoinVertex(1);
constexpr JoinMask kC = JoinVertex(2);
constexpr JoinMask kD = JoinVertex(3);
constexpr JoinMask kE = JoinVertex(4);

// Supply just the contract consumed by conflict detection. A missing key
// endpoint denotes an operator with a one-sided or constant ON expression.
void Add(JoinRegion& region, JoinKind kind, JoinMask left, JoinMask right, JoinMask key_left,
         JoinMask key_right, bool null_equal = false, JoinMask residual = 0) {
  JoinNode node{.kind = kind};
  RegionJoin op{.left = left, .right = right};
  const auto id = region.joins.size() * 2;
  if (key_left != 0 && key_right != 0) {
    node.keys.push_back({.null_equal = null_equal});
    op.keys.emplace_back(key_left, key_right, JoinPredicateId{id});
  }
  if (op.keys.empty() || residual != 0) {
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
};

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
    if (p.kind == JoinKind::kInner) {
      add(child, left, b, a, c);
    }
    if (q.kind == JoinKind::kInner) {
      add(child, !left, a, b, c);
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
  Add(region, lower.kind, kA, kB, kA, kB, lower.null_equal);
  const JoinMask shared = upper.reads & (kA | kB);
  if (left) {
    Add(region, upper.kind, kA | kB, kC, shared, kC, upper.null_equal);
  } else {
    Add(region, upper.kind, kC, kA | kB, kC, shared, upper.null_equal);
  }
  const auto rules = DetectJoinConflicts(region);
  ASSERT_EQ(rules.size(), 2U);
  const auto allowed = [&](std::size_t i, JoinMask a, JoinMask b) {
    return rules[i].Applies(a, b) || (ops[i].kind == JoinKind::kInner && rules[i].Applies(b, a));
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

TEST(JoinConflictsTest, AllThreeInputSingleKeyTreesMatchLocalRewriteClosure) {
  constexpr std::array kKinds{JoinKind::kInner, JoinKind::kLeft, JoinKind::kSemi, JoinKind::kAnti};
  for (const auto lower : kKinds) {
    for (const auto upper : kKinds) {
      for (const auto shared : {kA, kB}) {
        if (shared == kB && (lower == JoinKind::kSemi || lower == JoinKind::kAnti)) {
          continue;  // A predicate above either kind cannot read B.
        }
        for (const bool left : {false, true}) {
          for (const bool lower_nulls : {false, true}) {
            for (const bool upper_nulls : {false, true}) {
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
  JoinRegion region;
  Add(region, JoinKind::kInner, kB, kC, kB, kC);
  Add(region, JoinKind::kInner, kB | kC, kD, kC, kD);
  Add(region, JoinKind::kSemi, kA, kB | kC | kD, kA, kD);
  const auto rules = DetectJoinConflicts(region);
  const auto& edge = rules.back();
  EXPECT_EQ(edge.right, kB | kC | kD);
  EXPECT_FALSE(edge.Applies(kA, kC | kD));
  EXPECT_TRUE(edge.Applies(kA, kB | kC | kD));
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

}  // namespace
}  // namespace antb1::plan
