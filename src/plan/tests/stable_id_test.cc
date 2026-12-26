#include "antb1/plan/stable_id.h"

#include <algorithm>
#include <array>
#include <bit>
#include <cstddef>
#include <cstdint>
#include <initializer_list>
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
  // Pin v1 bytes independently of NodeName, variant order and traversal order. Also
  // check every node in each fixture against a separately allocated copy.
  std::set<std::size_t> pinned;
  const auto check = [&](const LogicalNodePtr& root,
                         std::initializer_list<std::string_view> expected) {
    ASSERT_NE(root, nullptr);
    auto last = MaxColumnId(*root);
    const auto copy = CloneWithFreshIds(root, last);
    EXPECT_NE(OutputIds(*root), OutputIds(*copy));
    const auto ids = ComputeStableIds(root);
    for (const auto id : expected) {
      const auto match = std::ranges::find(ids, id, &StableIds::value_type::second);
      ASSERT_NE(match, ids.end()) << "Missing v1 reference " << id;
      pinned.insert(match->first->index());
    }
    const auto fresh = ComputeStableIds(copy);
    const auto compare = [&](auto&& self, const LogicalNodePtr& a,
                             const LogicalNodePtr& b) -> void {
      ASSERT_TRUE(ids.contains(a.get())) << NodeName(*a);
      ASSERT_TRUE(fresh.contains(b.get())) << NodeName(*b);
      const auto& id = ids.at(a.get());
      EXPECT_EQ(id, fresh.at(b.get()));
      const auto version = id.find(":v1:");
      ASSERT_NE(version, std::string::npos);
      EXPECT_EQ(id.size(), version + 4 + 32);
      EXPECT_EQ(id.find_first_not_of("0123456789abcdef", version + 4), std::string::npos);
      const auto inputs = InputsOf(*a);
      const auto copies = InputsOf(*b);
      ASSERT_EQ(inputs.size(), copies.size());
      for (std::size_t i = 0; i < inputs.size(); ++i) {
        self(self, inputs[i], copies[i]);
      }
    };
    compare(compare, root, copy);
  };
  check(Bound("SELECT i16 + 1 FROM ok WHERE i16 > 2 ORDER BY i16 DESC LIMIT 3 OFFSET 1"),
        {"Limit:v1:36aeae5d7c1639a65d98fd71f003ea59", "Project:v1:1dcaf38be820c42eff39538533a51f1a",
         "Sort:v1:259a44b7c1b5f48e1783b765eddf83b6", "Compute:v1:e7b3bcad945f959ab8f1691ea7b44d8a",
         "Filter:v1:25e9855a9926b0faeea27b6f999cf9b1", "Scan:v1:1dbcc940edf161aac2f896330ea94f77"});
  check(Bound("SELECT CASE WHEN i16 > 0 OR s IS NULL THEN -i16 ELSE i16 END FROM ok"),
        {"Compute:v1:cbaccebd8e12f44493993410f53020b5"});
  check(Bound("SELECT LOWER(s), CAST(i16 AS INTEGER) FROM ok"),
        {"Compute:v1:fb0c159d005086c09e29f939dfdf4387"});
  check(Bound("SELECT i16, 1 FROM ok"), {"Project:v1:65c0397f7673eb8a6e4ae3cdb0cbcb3f"});
  check(Bound("SELECT MIN(i16), MAX(i16) FROM ok"),
        {"Aggregate:v1:2b08d8d102bfd2d605ca7954abc0df05"});
  check(Bound("SELECT s, COUNT(*) FROM ok GROUP BY s"),
        {"GroupAggregate:v1:3fb04854920149d1cbbfe26676a2ad52"});
  check(Bound("SELECT i16, GROUPING(i16) FROM ok GROUP BY ROLLUP(i16)"),
        {"GroupingSets:v1:bbeac0ce1687a4e2197e3ca48a4dce57"});
  check(Bound("SELECT RANK() OVER (PARTITION BY s ORDER BY i16) FROM ok"),
        {"Window:v1:891362fb6dd3be5e03e27dc29e8b5040"});
  check(Bound("SELECT x.i16 FROM ok x LEFT JOIN dec y ON x.i16 = y.s16"),
        {"Join:v1:7c0903b0a743423f33d6bf364e7d38bc"});
  check(Bound("SELECT x.i16 FROM ok x WHERE EXISTS (SELECT 1 FROM dec y WHERE y.s16 = x.i16)"),
        {"DependentJoin:v1:544d91b7fe5d5e8011e88357af7904dc"});
  check(Bound("SELECT i16 FROM ok UNION ALL SELECT s16 FROM dec"),
        {"UnionAll:v1:c8d882e63476dd6494933c00a95db0e5"});
  check(Bound("SELECT i16 FROM ok EXCEPT ALL SELECT s16 FROM dec"),
        {"SetOperation:v1:7675fe65b4f4fc74330458d3fbf0bc94"});
  const auto count = testing::PlanSql("SELECT COUNT(*) FROM ok", testing::MakeCatalog());
  ASSERT_TRUE(count.ok()) << count.status();
  check(count->root, {"RowCount:v1:0ebfcc05181cb55aaf58461a038206c2"});
  EXPECT_EQ(pinned.size(), std::variant_size_v<LogicalNode>);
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
  join.prefer_lookup_build = true;
  join.estimate = 123;
  join.left_input_estimate = 456;
  join.right_input_estimate = 789;
  join.probe_row_filter =
      std::make_shared<const ProbeRowFilterBinding>(ProbeRowFilterBinding{.disabled = true});
  EXPECT_EQ(IdOf(Node(join)), id);
  join.keys.front().null_equal = true;
  EXPECT_NE(IdOf(Node(join)), id);
  join.keys.front().null_equal = false;
  join.kind = JoinKind::kInner;
  const auto inner = IdOf(Node(join));
  EXPECT_NE(inner, id);
  std::swap(join.left, join.right);
  std::swap(join.keys.front().left, join.keys.front().right);
  EXPECT_NE(IdOf(Node(join)), inner);
}

TEST(StableIdTest, ChangingOnlyTheBuildSideRatioPreservesTheOptimizedAddress) {
  const auto catalog = testing::MakeCatalog();
  constexpr auto kSql = "SELECT ok.s FROM ok LEFT JOIN t ON ok.i16 = t.i16";
  const auto first = testing::PlanSql(kSql, catalog, {.build_side_ratio = 100});
  const auto second = testing::PlanSql(kSql, catalog, {.build_side_ratio = 2000});
  ASSERT_TRUE(first.ok()) << first.status();
  ASSERT_TRUE(second.ok()) << second.status();
  const auto* a = testing::FirstJoin(*first);
  const auto* b = testing::FirstJoin(*second);
  ASSERT_NE(a, nullptr);
  ASSERT_NE(b, nullptr);
  ASSERT_NE(a->build, b->build);
  EXPECT_EQ(IdOf(first->root), IdOf(second->root));
  const auto match = PlanAddresses(second->root).Resolve(IdOf(Node(*a)));
  ASSERT_EQ(match.status, AddressStatus::kResolved);
  EXPECT_EQ(std::get_if<JoinNode>(match.node), b);
}

void ExpectDifferent(std::string_view a, std::string_view b) {
  EXPECT_NE(IdOf(Bound(a)), IdOf(Bound(b))) << a << " vs " << b;
}

TEST(StableIdTest, HashesTypedLiteralsAndExpressions) {
  ExpectDifferent("SELECT p FROM dec WHERE p > 1.5", "SELECT p FROM dec WHERE p > 1.5e0");
  ExpectDifferent("SELECT p FROM dec WHERE p > 1.5", "SELECT p FROM dec WHERE p > 1.6");
  ExpectDifferent("SELECT f FROM dec WHERE f > 1.5e0", "SELECT f FROM dec WHERE f > 1.6e0");
  ExpectDifferent("SELECT s FROM ok WHERE s = 'red'", "SELECT s FROM ok WHERE s = 'tan'");
  ExpectDifferent("SELECT 1 FROM ok", "SELECT 2 FROM ok");
  ExpectDifferent("SELECT NULL FROM ok UNION ALL SELECT i FROM dec",
                  "SELECT 0 FROM ok UNION ALL SELECT i FROM dec");
  ExpectDifferent("SELECT p - q FROM dec", "SELECT q - p FROM dec");
  ExpectDifferent("SELECT i + 1 FROM dec", "SELECT i - 1 FROM dec");
  ExpectDifferent("SELECT -p FROM dec", "SELECT -q FROM dec");
  ExpectDifferent("SELECT UPPER(s) FROM ok", "SELECT LOWER(s) FROM ok");
  ExpectDifferent("SELECT ABS(p) FROM dec", "SELECT ABS(q) FROM dec");
  ExpectDifferent("SELECT CAST(p AS DECIMAL(15,1)) FROM dec",
                  "SELECT CAST(p AS DECIMAL(15,0)) FROM dec");
  ExpectDifferent("SELECT CAST(p AS INTEGER) FROM dec", "SELECT CAST(q AS INTEGER) FROM dec");
  ExpectDifferent("SELECT CASE WHEN i16 > 0 THEN s ELSE 'neg' END FROM ok",
                  "SELECT CASE WHEN i16 < 0 THEN s ELSE 'neg' END FROM ok");
  ExpectDifferent("SELECT CASE WHEN i > 0 THEN p ELSE q END FROM dec",
                  "SELECT CASE WHEN i > 0 THEN p ELSE p END FROM dec");
  ExpectDifferent("SELECT CASE WHEN i16 > 0 OR s IS NULL THEN 1 ELSE 0 END FROM ok",
                  "SELECT CASE WHEN i16 > 0 AND s IS NULL THEN 1 ELSE 0 END FROM ok");
}

TEST(StableIdTest, ProjectConstantsPreserveExactDoubleBitsAndTypedNulls) {
  const auto input = Bound("SELECT f FROM dec");
  ASSERT_NE(input, nullptr);
  const ProjectNode project{
      .input = input,
      .columns = {{.id = OutputIds(*input).at(0), .type = LogicalType::kDouble}},
      .ids = {ColumnId{99}}};
  const auto read = IdOf(Node(project));
  const auto constant = [&](Constant value) {
    auto copy = project;
    copy.constants = {std::move(value)};
    return IdOf(Node(std::move(copy)));
  };
  const auto bits = [&](std::uint64_t value) {
    return constant({.type = LogicalType::kDouble, .value = std::bit_cast<double>(value)});
  };
  EXPECT_NE(read, bits(0));
  EXPECT_NE(bits(0), bits(0x8000000000000000ULL));
  EXPECT_NE(bits(0x7ff8000000000001ULL), bits(0x7ff8000000000002ULL));
  const auto null = constant({.type = LogicalType::kDouble, .value = std::monostate{}});
  EXPECT_NE(null, bits(0));
  EXPECT_NE(null, constant({.type = LogicalType::kBigInt, .value = std::monostate{}}));
}

TEST(StableIdTest, HashesJoinConditionsGroupingAndOrdering) {
  ExpectDifferent("SELECT x.i FROM dec x LEFT JOIN dec y ON x.i = y.i AND x.b < y.b",
                  "SELECT x.i FROM dec x LEFT JOIN dec y ON x.i = y.i AND x.b > y.b");
  ExpectDifferent("SELECT MIN(i16), MAX(i16) FROM ok", "SELECT MAX(i16), MIN(i16) FROM ok");
  ExpectDifferent("SELECT COUNT(*) FROM ok GROUP BY GROUPING SETS ((i16), ())",
                  "SELECT COUNT(*) FROM ok GROUP BY GROUPING SETS ((i16), (i16), ())");
  ExpectDifferent("SELECT GROUPING(i16, s) FROM ok GROUP BY ROLLUP(i16, s)",
                  "SELECT GROUPING(s, i16) FROM ok GROUP BY ROLLUP(i16, s)");
  ExpectDifferent("SELECT RANK() OVER (PARTITION BY p ORDER BY i) FROM dec",
                  "SELECT RANK() OVER (PARTITION BY q ORDER BY i) FROM dec");
  ExpectDifferent("SELECT RANK() OVER (ORDER BY p) FROM dec",
                  "SELECT RANK() OVER (ORDER BY q) FROM dec");
  ExpectDifferent("SELECT i16 FROM ok UNION ALL SELECT s16 FROM dec",
                  "SELECT s16 FROM dec UNION ALL SELECT i16 FROM ok");
  ExpectDifferent("SELECT i16 FROM ok EXCEPT SELECT s16 FROM dec",
                  "SELECT i16 FROM ok INTERSECT SELECT s16 FROM dec");
  ExpectDifferent("SELECT i16 FROM ok ORDER BY i16 LIMIT 1",
                  "SELECT i16 FROM ok ORDER BY i16 LIMIT 2");
  ExpectDifferent("SELECT i16 FROM ok LIMIT 1 OFFSET 1", "SELECT i16 FROM ok LIMIT 1 OFFSET 2");
  ExpectDifferent("SELECT i16 FROM ok ORDER BY i16 ASC", "SELECT i16 FROM ok ORDER BY i16 DESC");
  ExpectDifferent("SELECT i16 FROM ok ORDER BY i16 NULLS FIRST",
                  "SELECT i16 FROM ok ORDER BY i16 NULLS LAST");
}

TEST(StableIdTest, SeparatesFrameSpellingAndAggregateResultTypeFromTheirInputs) {
  // The binder currently fixes the result type for each call and the frame for each
  // spelling. Vary just one stored property to isolate what contributes to the ID.
  const auto input = Bound("SELECT i16 FROM ok");
  WindowNode window{.input = input,
                    .calls = {{.frame = WindowCall::Frame::kWholePartition, .id = ColumnId{99}}}};
  const auto implicit = IdOf(Node(window));
  window.calls.front().frame_omitted = false;
  EXPECT_NE(IdOf(Node(window)), implicit);
  AggregateNode aggregate{.input = input, .aggregates = {{.id = ColumnId{99}}}};
  const auto narrow = IdOf(Node(aggregate));
  aggregate.aggregates.front().type = LogicalType::kHugeInt;
  EXPECT_NE(IdOf(Node(aggregate)), narrow);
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

TEST(StableIdTest, DependentJoinsEncodeKindMembershipAndOuterDepth) {
  const auto outer = Bound("SELECT i16 FROM ok");
  ASSERT_NE(outer, nullptr);
  auto last = MaxColumnId(*outer);
  const auto middle = CloneWithFreshIds(outer, last);
  const auto inner = CloneWithFreshIds(outer, last);
  const auto key = [](const LogicalNodePtr& input) {
    return BoundColumn{.id = OutputIds(*input).at(0), .type = LogicalType::kSmallInt};
  };
  DependentJoinNode join{.left = outer, .right = middle};
  const auto exists = IdOf(Node(join));
  join.kind = JoinKind::kAnti;
  EXPECT_NE(IdOf(Node(join)), exists);
  join.kind = JoinKind::kSemi;
  join.membership = JoinKey{.left = key(outer), .right = key(middle)};
  EXPECT_NE(IdOf(Node(join)), exists);

  // Both outer scopes expose the same slot of identical subtrees. Only the depth
  // distinguishes which row the inner predicate reads.
  const auto nested = [&](const LogicalNodePtr& scope) {
    const Predicate match{
        .kind = Predicate::Kind::kCompareColumns, .column = key(inner), .other = key(scope)};
    const auto filter = Node(FilterNode{.input = inner, .predicates = {match}});
    const auto subquery = Node(DependentJoinNode{.left = middle, .right = filter});
    return IdOf(Node(DependentJoinNode{.left = outer, .right = subquery}));
  };
  ASSERT_EQ(IdOf(outer), IdOf(middle));
  EXPECT_NE(nested(outer), nested(middle));
}

TEST(StableIdTest, OnlyRegisteredSourcesWithSupportedAndUnambiguousFieldsHaveIds) {
  const auto table = std::make_shared<testing::FakeTable>(testing::AllTypesSchema(), 7);
  ScanNode scan{.table = table, .table_name = "items", .fields = {1}, .ids = {ColumnId{1}}};
  RowCountNode count{.table = table, .table_name = "items", .id = ColumnId{2}};
  // A synthetic node can have exactly the label and schema of a registered relation.
  EXPECT_TRUE(ComputeStableIds(Node(scan)).empty());
  EXPECT_TRUE(ComputeStableIds(Node(count)).empty());
  scan.registered_source = true;
  count.registered_source = true;
  const auto original = Node(scan);
  scan.fields = {9};  // Another INTEGER field of the same table.
  EXPECT_NE(IdOf(original), IdOf(Node(scan)));
  const auto items = IdOf(Node(count));
  count.table_name = "orders";
  EXPECT_NE(items, IdOf(Node(count)));
  auto duplicate = scan;
  const auto field = arrow::field("ambiguous", arrow::int32());
  duplicate.table = std::make_shared<testing::FakeTable>(arrow::schema({field, field}), 7);
  duplicate.fields = {0};
  EXPECT_TRUE(ComputeStableIds(Node(duplicate)).empty());
  scan.fields = {-1};
  EXPECT_TRUE(ComputeStableIds(Node(scan)).empty());
  scan.fields = {8};  // An unsupported Arrow LIST column.
  const auto unsupported = Node(scan);
  const auto sibling = Node(count);
  const auto join =
      Node(JoinNode{.kind = JoinKind::kOneRow, .left = unsupported, .right = sibling});
  const auto ids = ComputeStableIds(join);
  EXPECT_FALSE(ids.contains(unsupported.get()));
  EXPECT_FALSE(ids.contains(join.get()));
  EXPECT_EQ(ids.at(sibling.get()), IdOf(sibling));
}

TEST(StableIdTest, UnknownJoinKindLeavesOnlyTheInputsAddressable) {
  const auto left = Bound("SELECT i16 FROM ok");
  const auto right = Bound("SELECT s16 FROM dec");
  constexpr auto kUnknownKind = std::bit_cast<JoinKind>(std::uint8_t{0xff});
  const auto invalid = Node(JoinNode{.kind = kUnknownKind, .left = left, .right = right});
  const auto ids = ComputeStableIds(invalid);
  EXPECT_FALSE(ids.contains(invalid.get()));
  EXPECT_EQ(ids.at(left.get()), IdOf(left));
  EXPECT_EQ(ids.at(right.get()), IdOf(right));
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

TEST(StableIdTest, OnlyTheRegisteredNameSurvivesPruningAndMetadataCountConversion) {
  const auto fixtures = testing::MakeCatalog();
  Catalog catalog([&fixtures](const std::string&) { return fixtures.Find("ok"); });
  ASSERT_TRUE(catalog.Register("items.parquet", fixtures.Find("ok")).ok());
  for (const std::string prefix : {"SELECT i16 FROM ", "SELECT COUNT(*) FROM "}) {
    SCOPED_TRACE(prefix);
    const auto path = testing::PlanSql(prefix + "'items.parquet'", catalog);
    const auto named = testing::PlanSql(prefix + R"("items.parquet")", catalog);
    ASSERT_TRUE(path.ok()) << path.status();
    ASSERT_TRUE(named.ok()) << named.status();
    EXPECT_TRUE(ComputeStableIds(path->root).empty());
    EXPECT_FALSE(IdOf(named->root).empty());
    if (prefix.contains("COUNT")) {
      EXPECT_TRUE(std::holds_alternative<RowCountNode>(*path->root));
      EXPECT_TRUE(std::holds_alternative<RowCountNode>(*named->root));
    } else {
      const auto scan = InputsOf(*path->root).at(0);
      ASSERT_TRUE(std::holds_alternative<ScanNode>(*scan));
      EXPECT_EQ(std::get<ScanNode>(*scan).fields.size(), 1U);
    }
  }
}

}  // namespace
}  // namespace antb1::plan
