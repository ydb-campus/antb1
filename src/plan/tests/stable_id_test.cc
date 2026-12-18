#include "antb1/plan/stable_id.h"

#include <array>
#include <cstddef>
#include <memory>
#include <set>
#include <string>
#include <string_view>
#include <utility>
#include <variant>
#include <vector>

#include <arrow/type.h>
#include <gtest/gtest.h>

#include "antb1/plan/logical_plan.h"

#include "plan_test_util.h"

namespace antb1::plan {
namespace {

LogicalNodePtr Node(LogicalNode node) {
  return std::make_shared<const LogicalNode>(std::move(node));
}

LogicalNodePtr Bound(std::string_view sql) {
  const auto plan = testing::BindSql(sql, testing::MakeCatalog());
  EXPECT_TRUE(plan.ok()) << sql << ": " << plan.status();
  return plan.ok() ? plan->root : nullptr;
}

std::string IdOf(const LogicalNodePtr& root) {
  const auto ids = ComputeStableIds(root);
  const auto found = ids.find(root.get());
  EXPECT_NE(found, ids.end());
  return found == ids.end() ? std::string{} : found->second;
}

TEST(StableIdTest, VersionOneReferenceEncoding) {
  // Pin a projected field, typed integer predicate and its parent. Field positions in
  // the source schema, table metadata and storage paths must not affect these bytes.
  const auto plan = testing::PlanSql("SELECT i16 FROM ok WHERE i16 > 2", testing::MakeCatalog());
  ASSERT_TRUE(plan.ok()) << plan.status();
  const auto filter = InputsOf(*plan->root).at(0);
  const auto scan = InputsOf(*filter).at(0);
  EXPECT_EQ(IdOf(scan), "Scan:v1:73a6d144991d9eb4782fc5acc7934175");
  EXPECT_EQ(IdOf(filter), "Filter:v1:cafa341853afaa4c1d1728e892571ab9");
  EXPECT_EQ(IdOf(plan->root), "Project:v1:da1ebe74a2e1baa89e69feecac1b04ce");
}

TEST(StableIdTest, EveryOperatorKeepsItsVersionedIdAcrossFreshBindings) {
  std::set<std::size_t> kinds;
  const auto check = [&](const LogicalNodePtr& root) {
    ASSERT_NE(root, nullptr);
    auto last = MaxColumnId(*root);
    const auto copy = CloneWithFreshIds(root, last);
    EXPECT_NE(OutputIds(*root), OutputIds(*copy));
    const auto ids = ComputeStableIds(root);
    const auto fresh = ComputeStableIds(copy);
    const auto compare = [&](auto&& self, const LogicalNodePtr& a,
                             const LogicalNodePtr& b) -> void {
      kinds.insert(a->index());
      ASSERT_TRUE(ids.contains(a.get())) << NodeName(*a);
      ASSERT_TRUE(fresh.contains(b.get())) << NodeName(*b);
      const auto& id = ids.at(a.get());
      EXPECT_EQ(id, fresh.at(b.get()));
      const std::string prefix = std::string(NodeName(*a)) + ":v1:";
      EXPECT_TRUE(id.starts_with(prefix)) << id;
      EXPECT_EQ(id.size(), prefix.size() + 32);
      EXPECT_EQ(id.find_first_not_of("0123456789abcdef", prefix.size()), std::string::npos);
      const auto inputs = InputsOf(*a);
      const auto copies = InputsOf(*b);
      ASSERT_EQ(inputs.size(), copies.size());
      for (std::size_t i = 0; i < inputs.size(); ++i) {
        self(self, inputs[i], copies[i]);
      }
    };
    compare(compare, root, copy);
  };
  for (const auto* sql : {
           "SELECT i16 + 1 FROM ok WHERE i16 > 2 ORDER BY i16 DESC LIMIT 3 OFFSET 1",
           "SELECT CASE WHEN i16 > 0 OR s IS NULL THEN -i16 ELSE i16 END FROM ok",
           "SELECT MIN(i16), MAX(i16) FROM ok",
           "SELECT s, COUNT(*) FROM ok GROUP BY s",
           "SELECT i16, GROUPING(i16) FROM ok GROUP BY ROLLUP(i16)",
           "SELECT RANK() OVER (PARTITION BY s ORDER BY i16) FROM ok",
           "SELECT x.i16 FROM ok x LEFT JOIN dec y ON x.i16 = y.s16",
           "SELECT x.i16 FROM ok x WHERE EXISTS (SELECT 1 FROM dec y WHERE y.s16 = x.i16)",
           "SELECT i16 FROM ok UNION ALL SELECT s16 FROM dec",
           "SELECT i16 FROM ok EXCEPT ALL SELECT s16 FROM dec",
       }) {
    SCOPED_TRACE(sql);
    check(Bound(sql));
  }
  const auto count = testing::PlanSql("SELECT COUNT(*) FROM ok", testing::MakeCatalog());
  ASSERT_TRUE(count.ok()) << count.status();
  check(count->root);
  EXPECT_EQ(kinds.size(), std::variant_size_v<LogicalNode>);
}

TEST(StableIdTest, IgnoresAliasesAndJoinChoicesButPreservesOrderedInputs) {
  EXPECT_EQ(IdOf(Bound("SELECT a.i16 + 1 AS one FROM ok a")),
            IdOf(Bound("SELECT b.i16 + 1 AS two FROM ok AS b")));
  const auto plan = testing::BindSql("SELECT x.i16 FROM ok x LEFT JOIN dec y ON x.i16 = y.s16",
                                     testing::MakeCatalog());
  ASSERT_TRUE(plan.ok()) << plan.status();
  const auto* original = testing::FirstJoin(*plan);
  ASSERT_NE(original, nullptr);
  auto join = *original;
  const auto id = IdOf(Node(join));
  join.build = join.build == BuildSide::kRight ? BuildSide::kLeft : BuildSide::kRight;
  join.estimate = 123;
  join.left_input_estimate = 456;
  join.right_input_estimate = 789;
  EXPECT_EQ(IdOf(Node(join)), id);
  join.kind = JoinKind::kInner;
  const auto inner = IdOf(Node(join));
  EXPECT_NE(inner, id);
  std::swap(join.left, join.right);
  std::swap(join.keys.front().left, join.keys.front().right);
  EXPECT_NE(IdOf(Node(join)), inner);
}

TEST(StableIdTest, HashesTypedLiteralsExpressionsAndOrderedOperations) {
  const auto different = [](std::string_view a, std::string_view b) {
    EXPECT_NE(IdOf(Bound(a)), IdOf(Bound(b))) << a << " vs " << b;
  };
  different("SELECT p FROM dec WHERE p > 1.5", "SELECT p FROM dec WHERE p > 1.5e0");
  different("SELECT p FROM dec WHERE p > 1.5", "SELECT p FROM dec WHERE p > 1.6");
  different("SELECT 1 FROM ok", "SELECT 2 FROM ok");
  different("SELECT p - q FROM dec", "SELECT q - p FROM dec");
  different("SELECT i + 1 FROM dec", "SELECT i - 1 FROM dec");
  different("SELECT UPPER(s) FROM ok", "SELECT LOWER(s) FROM ok");
  different("SELECT CAST(p AS DECIMAL(15,1)) FROM dec", "SELECT CAST(p AS DECIMAL(15,0)) FROM dec");
  different("SELECT CASE WHEN i16 > 0 THEN s ELSE 'neg' END FROM ok",
            "SELECT CASE WHEN i16 < 0 THEN s ELSE 'neg' END FROM ok");
  different("SELECT MIN(i16), MAX(i16) FROM ok", "SELECT MAX(i16), MIN(i16) FROM ok");
  different("SELECT i16 FROM ok UNION ALL SELECT s16 FROM dec",
            "SELECT s16 FROM dec UNION ALL SELECT i16 FROM ok");
  different("SELECT i16 FROM ok EXCEPT SELECT s16 FROM dec",
            "SELECT i16 FROM ok INTERSECT SELECT s16 FROM dec");
  different("SELECT i16 FROM ok ORDER BY i16 LIMIT 1", "SELECT i16 FROM ok ORDER BY i16 LIMIT 2");
}

TEST(StableIdTest, EditingOneBranchLeavesItsSiblingStable) {
  const auto a = Bound("SELECT i16 FROM ok UNION ALL SELECT i16 FROM ok WHERE i16 > 2");
  const auto b = Bound("SELECT s16 FROM dec UNION ALL SELECT i16 FROM ok WHERE i16 > 2");
  ASSERT_NE(a, nullptr);
  ASSERT_NE(b, nullptr);
  const auto before = InputsOf(*a);
  const auto after = InputsOf(*b);
  ASSERT_EQ(before.size(), 2U);
  ASSERT_EQ(after.size(), 2U);
  const auto ids = ComputeStableIds(a);
  const auto changed = ComputeStableIds(b);
  EXPECT_NE(ids.at(a.get()), changed.at(b.get()));
  EXPECT_NE(ids.at(before.front().get()), changed.at(after.front().get()));
  EXPECT_EQ(ids.at(before.back().get()), changed.at(after.back().get()));
}

TEST(StableIdTest, CorrelatedReadsRequireTheEnclosingBinding) {
  const auto root = Bound("SELECT a.p FROM dec a WHERE EXISTS (SELECT 1 FROM dec b WHERE b.p=a.p)");
  ASSERT_NE(root, nullptr);
  const auto ids = ComputeStableIds(root);
  for (const auto& entry : ids) {
    if (const auto* join = std::get_if<DependentJoinNode>(entry.first)) {
      EXPECT_TRUE(ids.contains(join->right.get()));
      EXPECT_FALSE(ComputeStableIds(join->right).contains(join->right.get()));
      EXPECT_EQ(IdOf(root), IdOf(Bound("SELECT x.p FROM dec x WHERE EXISTS "
                                       "(SELECT 1 FROM dec y WHERE y.p=x.p)")));
      EXPECT_NE(IdOf(root), IdOf(Bound("SELECT a.p FROM dec a WHERE EXISTS "
                                       "(SELECT 1 FROM dec b WHERE b.p=a.q)")));
      auto other = *join;
      other.left = Node(LimitNode{.input = join->left, .limit = 2});
      const auto first = Node(*join);
      const auto second = Node(other);
      EXPECT_NE(ids.at(join->right.get()), ComputeStableIds(second).at(join->right.get()));
      const auto pair = Node(JoinNode{.left = first, .right = second});
      const auto ambiguous = ComputeStableIds(pair);
      EXPECT_TRUE(ambiguous.contains(join->left.get()));
      EXPECT_TRUE(ambiguous.contains(other.left.get()));
      for (const auto& unresolved : {join->right, first, second, pair}) {
        EXPECT_FALSE(ambiguous.contains(unresolved.get()));
      }
      return;
    }
  }
  FAIL() << "missing dependent join";
}

TEST(StableIdTest, DistinguishesScanFieldsAndRejectsPathsWithoutLosingIndependentInputs) {
  const auto table = std::make_shared<testing::FakeTable>(testing::AllTypesSchema(), 7);
  ScanNode scan{.table = table, .table_name = "items", .fields = {1}, .ids = {ColumnId{1}}};
  const auto original = Node(scan);
  scan.fields = {9};  // Another INTEGER field of the same table.
  EXPECT_NE(IdOf(original), IdOf(Node(scan)));
  RowCountNode count{.table = table, .table_name = "items", .id = ColumnId{2}};
  EXPECT_FALSE(IdOf(Node(count)).empty());
  auto duplicate = scan;
  const auto field = arrow::field("ambiguous", arrow::int32());
  duplicate.table = std::make_shared<testing::FakeTable>(arrow::schema({field, field}), 7);
  duplicate.fields = {0};
  EXPECT_TRUE(ComputeStableIds(Node(duplicate)).empty());
  scan.path_source = true;
  count.path_source = true;
  EXPECT_TRUE(ComputeStableIds(Node(scan)).empty());
  const auto path = Node(count);
  const auto join = Node(JoinNode{.kind = JoinKind::kOneRow, .left = original, .right = path});
  const auto ids = ComputeStableIds(join);
  EXPECT_FALSE(ids.contains(path.get()));
  EXPECT_FALSE(ids.contains(join.get()));
  EXPECT_EQ(ids.at(original.get()), IdOf(original));
}

TEST(StableIdTest, ResolvesFreshNodesAndRejectsStaleAndMalformedAddresses) {
  const auto left = Bound("SELECT i16 FROM ok");
  const auto right = Bound("SELECT s16 FROM dec");
  const auto root = Node(JoinNode{.left = left, .right = right});
  const PlanAddresses addresses(root);
  const auto id = IdOf(right);
  EXPECT_EQ(addresses.Selector(std::array<std::size_t, 1>{1}), id);
  const auto rebound = Bound("SELECT s16 FROM DEC");
  const auto changed = Node(JoinNode{.left = Bound("SELECT s FROM ok"), .right = rebound});
  const PlanAddresses next(changed);
  const auto resolved = next.Resolve(id);
  EXPECT_EQ(resolved.status, AddressStatus::kResolved);
  EXPECT_EQ(resolved.node, rebound.get());
  EXPECT_EQ(resolved.path, (std::vector<std::size_t>{1}));
  EXPECT_EQ(next.Resolve(IdOf(root)).status, AddressStatus::kUnresolved);
  EXPECT_EQ(next.Resolve("Scan:v2:00000000000000000000000000000000").status,
            AddressStatus::kUnresolved);
  EXPECT_EQ(next.Resolve("").status, AddressStatus::kUnresolved);
  EXPECT_TRUE(next.Selector(std::array<std::size_t, 1>{2}).empty());
  const auto qualified = id + "~" + IdOf(changed);
  for (const auto* suffix :
       {"", "/", "/0", "/2", "/01", "/-1", "/1/", "/1x", "/18446744073709551616"}) {
    EXPECT_EQ(next.Resolve(qualified + suffix).status, AddressStatus::kUnresolved) << suffix;
  }
}

TEST(StableIdTest, DuplicateTargetsRequireUniqueAnchorAndVerifiedInputPath) {
  const auto item = Bound("SELECT i16 FROM ok");
  ASSERT_NE(item, nullptr);
  const auto target = InputsOf(*item).at(0);
  const auto id = IdOf(target);
  for (const auto& other : {item, Bound("SELECT i16 FROM ok")}) {
    const auto pair = Node(JoinNode{.left = item, .right = other});
    const auto top = Node(LimitNode{.input = pair, .limit = 8});
    const PlanAddresses addresses(top);
    EXPECT_EQ(addresses.Resolve(id).status, AddressStatus::kAmbiguous);
    EXPECT_EQ(addresses.Resolve(id + "~" + IdOf(item) + "/0").status, AddressStatus::kAmbiguous);
    EXPECT_EQ(addresses.Resolve(id + "~" + IdOf(item) + "/?").status, AddressStatus::kUnresolved);
    EXPECT_EQ(
        addresses.Resolve("Scan:v2:00000000000000000000000000000000~" + IdOf(item) + "/0").status,
        AddressStatus::kUnresolved);
    const auto selector = addresses.Selector(std::array<std::size_t, 3>{0, 1, 0});
    EXPECT_EQ(selector, id + "~" + IdOf(pair) + "/1/0");
    const auto result = addresses.Resolve(selector);
    EXPECT_EQ(result.node, InputsOf(*other).at(0).get());
    EXPECT_EQ(result.path, (std::vector<std::size_t>{0, 1, 0}));
    // The pair is unchanged when a new ancestor appears.
    EXPECT_EQ(PlanAddresses(pair).Resolve(selector).status, AddressStatus::kResolved);
    EXPECT_EQ(PlanAddresses(other).Resolve(selector).status, AddressStatus::kUnresolved);
    EXPECT_EQ(addresses.Resolve(id + "~" + IdOf(pair) + "/0").status, AddressStatus::kUnresolved);
  }
  EXPECT_TRUE(PlanAddresses(nullptr).Selector({}).empty());
  EXPECT_EQ(PlanAddresses(nullptr).Resolve(id).status, AddressStatus::kUnresolved);
}

TEST(StableIdTest, PathRegistrationSurvivesMetadataCountConversion) {
  const auto table = testing::MakeCatalog().Find("ok");
  const Catalog catalog([&](const std::string&) { return table; });
  const auto plan = testing::PlanSql("SELECT COUNT(*) FROM 'items.parquet'", catalog);
  ASSERT_TRUE(plan.ok()) << plan.status();
  ASSERT_TRUE(std::holds_alternative<RowCountNode>(*plan->root));
  EXPECT_TRUE(ComputeStableIds(plan->root).empty());
}

}  // namespace
}  // namespace antb1::plan
