#pragma once

#include <array>
#include <bitset>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <optional>

#include "antb1/common/check.h"
#include "antb1/plan/logical_plan.h"

#include "column_classes.h"

namespace antb1::plan {

// The most relations a query may join (ADR 0022): the binder rejects more FROM items, which keeps
// every walk of a plan, recursive per node, bounded.
inline constexpr std::size_t kMaxRelations = 256;

// A relation of an inner block, in FROM order.
struct JoinRelation {
  std::optional<int64_t> rows;  // estimated; unknown counts as the largest
};

// An equality between a column of relation `a` and one of relation `b` that can be a join key.
struct JoinEdge {
  std::size_t a = 0;
  std::size_t b = 0;  // not a
  // The distinct values of each side's column (KeyDomain); an unknown one contributes nothing to
  // what the edge divides by (join_cost.cc's DivisorOf).
  std::optional<int64_t> a_domain;
  std::optional<int64_t> b_domain;
  ColumnId a_key = kNoColumnId;
  ColumnId b_key = kNoColumnId;
  bool null_equal = false;
};

// A set of a block's relations, by index. The order works in sets because every question it asks is
// a set question: which relations are below a step, which an edge connects, and -- for the search
// of ADR 0026's C5 -- whether one set contains another. kMaxRelations bits is 32 bytes, cheap to
// copy and to union.
using RelationSet = std::bitset<kMaxRelations>;

// The most relations a block may have before `kCost` gives way to `kGreedy`: beyond it the search's
// own work is no longer bounded for every shape a query may have.
inline constexpr std::size_t kSearchRelations = 12;

// The bounded searches number input occurrences locally, even for two scans of one table.
// Bit i denotes the ith occurrence. A component of a disconnected block gets its own numbering.
using JoinMask = std::uint32_t;
static_assert(kSearchRelations < std::numeric_limits<JoinMask>::digits);

constexpr JoinMask JoinVertex(std::size_t index) {
  ANTB1_CHECK(index < kSearchRelations);
  return JoinMask{1} << index;
}

// Both a discovery edge and a candidate split need two nonempty, disjoint sets of inputs.
inline void CheckJoinInputs(JoinMask left, JoinMask right) {
  ANTB1_CHECK(left != 0);
  ANTB1_CHECK(right != 0);
  ANTB1_CHECK((left & right) == 0);
}

// An index independent of the position or orientation of a discovery edge. Region extraction
// numbers individual predicates. Directed discovery numbers whole operators, so alternative
// placements of a predicate-free ONE-ROW share one identity. In a connected block DPccp
// uses the block's JoinEdge indices directly. Only for disconnected blocks does OrderJoins
// translate each component's local indices back to the block's indices.
struct JoinPredicateId {
  std::size_t index;
  bool operator==(const JoinPredicateId&) const = default;
};

// Connectivity only (ADR 0044). Check endpoints once at construction since an empty endpoint
// would fit every subset. A crossing alone does not establish a legal join orientation.
class JoinHyperedge {
 public:
  JoinHyperedge(JoinMask left, JoinMask right, JoinPredicateId predicate)
      : left_(left), right_(right), predicate_(predicate) {
    CheckJoinInputs(left, right);
  }

  [[nodiscard]] JoinMask left() const { return left_; }
  [[nodiscard]] JoinMask right() const { return right_; }
  [[nodiscard]] JoinPredicateId predicate() const { return predicate_; }

  [[nodiscard]] bool Crosses(JoinMask a, JoinMask b) const {
    return ((left_ & a) == left_ && (right_ & b) == right_) ||
           ((right_ & a) == right_ && (left_ & b) == left_);
  }

 private:
  JoinMask left_;
  JoinMask right_;
  JoinPredicateId predicate_;
};

// A later edge of a cycle contributes no new equality. Keep NULL-safe paths separate:
// ordinary equality additionally requires the key to be non-NULL.
class IndependentKeys {
 public:
  bool Add(const JoinEdge& edge) {
    return edge.a_key == kNoColumnId ||
           classes_[edge.null_equal ? 1U : 0U].Merge(edge.a_key, edge.b_key);
  }

 private:
  std::array<ColumnClasses, 2> classes_;
};

}  // namespace antb1::plan
