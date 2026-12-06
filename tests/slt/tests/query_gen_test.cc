#include "query_gen.h"

#include <algorithm>
#include <array>
#include <cctype>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <format>
#include <functional>
#include <limits>
#include <map>
#include <memory>
#include <numeric>
#include <optional>
#include <ranges>
#include <regex>
#include <set>
#include <string>
#include <string_view>
#include <type_traits>
#include <utility>
#include <variant>
#include <vector>

#include <arrow/api.h>
#include <arrow/io/file.h>
#include <gtest/gtest.h>
#include <parquet/arrow/writer.h>

#include "antb1/plan/catalog.h"
#include "antb1/sql/ast.h"
#include "antb1/sql/parser.h"
#include "antb1/sql/unparse.h"

#include "canonical.h"
#include "join_tables.h"
#include "sql_parser_property.h"
#include "supported_features.h"
#include "tables.h"

namespace antb1::slt {
namespace {

std::string Lower(std::string s) {
  std::ranges::transform(s, s.begin(),
                         [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
  return s;
}

// A small table (path form allowed) and a large one, with one column of every kind (two DECIMALs:
// one with spare digits, one at the 38-digit cap); EventDate is DATE only through the clickbench
// option.
std::vector<GenTable> Tables() {
  GenTable small{.name = "small", .path = "/data/small.parquet", .rows = 12, .columns = {}};
  small.columns = {
      {.name = "i",
       .kind = ValueKind::kInteger,
       .min = -32768,
       .max = 32767,
       .samples = {"-5", "7"}},
      {.name = "d",
       .kind = ValueKind::kDouble,
       .samples = {"0.5", "0.1000000000000000055511151231257827", "-9007199254740992"}},
      {.name = "s", .kind = ValueKind::kVarchar, .samples = {"it's", "naïve"}},
      {.name = "EventDate",
       .kind = ValueKind::kDate,
       .via_override = true,
       .samples = {"2013-07-02"}},
      {.name = "m",
       .kind = ValueKind::kDecimal,
       .samples = {"17.00", "-0.25", "0.05"},
       .precision = 15,
       .scale = 2},
      {.name = "w",
       .kind = ValueKind::kDecimal,
       .samples = {"-5.0000000005", "0.0000000000"},
       .precision = 38,
       .scale = 10},
  };
  GenTable big = small;
  big.name = "big";
  big.path = "/data/big-*.parquet";
  big.rows = 10'000;
  return {small, big};
}

GenKeyStats Stats(int64_t non_null, int64_t distinct, int64_t max_multiplicity) {
  return GenKeyStats{
      .non_null = non_null, .distinct = distinct, .max_multiplicity = max_multiplicity};
}

std::vector<GenTable> BoundedMembershipTables() {
  auto tables = Tables();
  tables.back().rows = 100;
  tables.front().refs = {GenRef{.columns = {"i"},
                                .table = tables.back().name,
                                .ref_columns = {"i"},
                                .stats = Stats(12, 12, 1),
                                .ref_stats = Stats(100, 100, 1)}};
  tables.back().refs = {GenRef{.columns = {"i"},
                               .table = tables.front().name,
                               .ref_columns = {"i"},
                               .stats = Stats(100, 100, 1),
                               .ref_stats = Stats(12, 12, 1)}};
  return tables;
}

// `tables` without their refs: no query joins.
std::vector<GenTable> WithoutRefs(std::vector<GenTable> tables) {
  for (GenTable& t : tables) {
    t.refs.clear();
  }
  return tables;
}

constexpr FeatureSet kJoinFeatures = {Feature::kCommaJoin, Feature::kJoinOn, Feature::kTableAlias,
                                      Feature::kQualifiedName};

FeatureSet Union(FeatureSet a, FeatureSet b) {
  a.Add(b);
  return a;
}

bool Joins(const GeneratedQuery& q) {
  return q.features.Has(Feature::kCommaJoin) || q.features.Has(Feature::kJoinOn) ||
         q.features.Has(Feature::kLeftJoin) || q.features.Has(Feature::kFullJoin);
}

// Whether a query used the tables' refs at all: it joins along one, or holds a subquery, whose
// candidates the refs also provide -- correlated or not. Not the same as Joins(): a subquery needs
// no second FROM item, so CheckJoin (which requires two) must not see one.
bool HasSubquery(const GeneratedQuery& q) {
  return q.features.Has(Feature::kInSubquery) || q.features.Has(Feature::kScalarSubquery) ||
         q.features.Has(Feature::kCorrelatedExists) || q.features.Has(Feature::kCorrelatedIn) ||
         q.features.Has(Feature::kCorrelatedAggregate) ||
         q.features.Has(Feature::kUncorrelatedValue) || q.features.Has(Feature::kConditionValue) ||
         q.features.Has(Feature::kHavingValue) || q.features.Has(Feature::kItemValue) ||
         q.features.Has(Feature::kGroupValue) || q.features.Has(Feature::kInMark) ||
         q.features.Has(Feature::kInForm) || q.features.Has(Feature::kCorrelatedEmptyValue) ||
         q.features.Has(Feature::kCorrelatedConditionValue) ||
         q.features.Has(Feature::kCorrelatedItemValue) ||
         q.features.Has(Feature::kOrderedScalarSlice) ||
         q.features.Has(Feature::kPerBindingSlice) ||
         q.features.Has(Feature::kCorrelatedAggregateFilter) ||
         q.features.Has(Feature::kCorrelatedWindowInputs) ||
         q.features.Has(Feature::kCorrelatedWindowConsumers) ||
         q.features.Has(Feature::kEnclosingWindowFilter) ||
         q.features.Has(Feature::kCorrelatedScalarWindows) ||
         q.features.Has(Feature::kCorrelatedWindowMembership) ||
         q.features.Has(Feature::kCorrelatedExistsMark);
}

bool UsesRefs(const GeneratedQuery& q) { return Joins(q) || HasSubquery(q); }

QueryGenerator MakeOver(std::vector<GenTable> tables, uint64_t seed, GeneratorOptions options) {
  auto gen = QueryGenerator::Make(std::move(tables), seed, options);
  EXPECT_TRUE(gen.has_value()) << gen.error();
  return *std::move(gen);
}

QueryGenerator Make(uint64_t seed, GeneratorOptions options) {
  return MakeOver(Tables(), seed, options);
}

TEST(QueryGenerator, EachIndexIsAPureFunctionOfTheSeed) {
  const auto a = Make(42, {.supported = kSupportedFeatures, .target_percent = 50});
  const auto b = Make(42, {.supported = kSupportedFeatures, .target_percent = 50});
  const auto c = Make(43, {.supported = kSupportedFeatures, .target_percent = 50});
  int differ = 0;
  for (uint64_t i = 0; i < 200; ++i) {
    const auto q = a.Generate(i);
    EXPECT_EQ(q.index, i);
    EXPECT_EQ(q.sql, b.Generate(i).sql) << i;
    EXPECT_EQ(q.sql, a.Generate(i).sql) << i;
    differ += q.sql != c.Generate(i).sql ? 1 : 0;
  }
  EXPECT_GT(differ, 50) << "another seed must give other queries";
}

// Sample tables without refs, tables with refs, and small tables that can also generate computed
// membership marks. SQ8a's correlated EXISTS marks take about 1 in 500 over JoinTables().
TEST(QueryGenerator, SupportedQueriesUseOnlySupportedFeatures) {
  const FeatureSet richer = {Feature::kCountStar,      Feature::kSum,
                             Feature::kTableName,      Feature::kWhere,
                             Feature::kIntegerColumns, Feature::kIntegerLiteral,
                             Feature::kMultipleItems,  Feature::kKeywordCase};
  for (const FeatureSet& supported :
       {kSupportedFeatures, richer, Union(kSupportedFeatures, kJoinFeatures)}) {
    FeatureSet seen;
    for (const auto& tables : {Tables(), JoinTables(), BoundedMembershipTables()}) {
      const auto gen = MakeOver(tables, 7, {.supported = supported, .target_percent = 0});
      for (uint64_t i = 0; i < 2500; ++i) {
        const auto q = gen.Generate(i);
        EXPECT_FALSE(q.target_sample);
        EXPECT_FALSE(q.sql.empty());
        EXPECT_TRUE(supported.Contains(q.features))
            << q.sql << "\n  uses " << q.features.Minus(supported).Names();
        seen.Add(q.features);
      }
    }
    EXPECT_EQ(seen, supported) << "seen: " << seen.Names();
  }
}

TEST(QueryGenerator, WholePartitionWindowsHaveAnIndependentStream) {
  const auto with = MakeOver(Tables(), 199, {.supported = kSupportedFeatures, .target_percent = 0});
  const auto without =
      MakeOver(Tables(), 199,
               {.supported = kSupportedFeatures.Minus({Feature::kWindowWholePartition}),
                .target_percent = 0});
  int windows = 0;
  int grouped = 0;
  int multiple = 0;
  int computed = 0;
  for (uint64_t i = 0; i < 10000; ++i) {
    const auto q = with.Generate(i);
    const auto plain = without.Generate(i);
    if (!q.features.Has(Feature::kWindowWholePartition)) {
      EXPECT_EQ(q.sql, plain.sql) << i;
      EXPECT_EQ(q.features, plain.features) << i;
      continue;
    }
    ++windows;
    grouped += q.features.Has(Feature::kGroupBy) ? 1 : 0;
    multiple += q.features.Has(Feature::kMultipleItems) ? 1 : 0;
    computed += q.features.Has(Feature::kArithmetic) ? 1 : 0;
    EXPECT_FALSE(plain.features.Has(Feature::kWindowWholePartition));
    EXPECT_TRUE(kSupportedFeatures.Contains(q.features));
    auto parsed = sql::Parse(q.sql);
    ASSERT_TRUE(parsed.has_value()) << q.sql;
    EXPECT_NE(q.sql.find(" OVER ("), std::string::npos);
    EXPECT_EQ(q.sort, SortMode::kRowSort);
  }
  EXPECT_GT(windows, 50);
  EXPECT_GT(grouped, 10);
  EXPECT_GT(multiple, 10);
  EXPECT_GT(computed, 5);
}

TEST(QueryGenerator, AggregateFiltersHaveAnIndependentStream) {
  const auto with = MakeOver(Tables(), 410, {.supported = kSupportedFeatures, .target_percent = 0});
  const auto without = MakeOver(
      Tables(), 410,
      {.supported = kSupportedFeatures.Minus({Feature::kWindowFilter}), .target_percent = 0});
  FeatureSet seen;
  for (uint64_t i = 0; i < 5000; ++i) {
    const auto query = with.Generate(i);
    const auto plain = without.Generate(i);
    if (!query.features.Has(Feature::kWindowFilter)) {
      EXPECT_EQ(query.sql, plain.sql) << i;
      continue;
    }
    EXPECT_FALSE(plain.features.Has(Feature::kWindowFilter));
    EXPECT_TRUE(sql::Parse(query.sql).has_value()) << query.sql;
    EXPECT_TRUE(query.sql.contains(" FILTER (WHERE ")) << query.sql;
    seen.Add(query.features);
  }
  for (const Feature feature :
       {Feature::kGroupBy, Feature::kWindowWholePartition, Feature::kWindowRowsPrefix,
        Feature::kBooleanExpressions, Feature::kSum, Feature::kMin, Feature::kMax,
        Feature::kCountDistinct}) {
    EXPECT_TRUE(seen.Has(feature)) << FeatureName(feature);
  }
}

TEST(QueryGenerator, WindowSubqueriesHaveAnIndependentStream) {
  auto tables = Tables();
  tables.resize(1);
  const auto with = MakeOver(tables, 519, {.supported = kSupportedFeatures, .target_percent = 0});
  const auto without = MakeOver(
      tables, 519,
      {.supported = kSupportedFeatures.Minus({Feature::kWindowSubqueries}), .target_percent = 0});
  FeatureSet seen;
  bool mark = false;
  bool exists = false;
  for (uint64_t i = 0; i < 6000; ++i) {
    const auto query = with.Generate(i);
    const auto plain = without.Generate(i);
    if (!query.features.Has(Feature::kWindowSubqueries)) {
      EXPECT_EQ(query.sql, plain.sql) << i;
      continue;
    }
    EXPECT_LE(query.row_bound, 1024);
    EXPECT_TRUE(sql::Parse(query.sql).has_value()) << query.sql;
    EXPECT_TRUE(query.sql.contains("(SELECT ")) << query.sql;
    mark |= query.sql.contains(" IN (SELECT ");
    exists |= query.sql.contains(" EXISTS (SELECT ");
    seen.Add(query.features);
  }
  EXPECT_TRUE(seen.Has(Feature::kCase));
  EXPECT_TRUE(seen.Has(Feature::kWindowFilter));
  EXPECT_TRUE(seen.Has(Feature::kGroupBy));
  EXPECT_TRUE(seen.Has(Feature::kWindowRank));
  EXPECT_TRUE(mark);
  EXPECT_TRUE(exists);
}

TEST(QueryGenerator, CorrelatedWindowInputsHaveAnIndependentStream) {
  const auto tables = BoundedMembershipTables();
  const auto with = MakeOver(tables, 519, {.supported = kSupportedFeatures, .target_percent = 0});
  const auto without =
      MakeOver(tables, 519,
               {.supported = kSupportedFeatures.Minus({Feature::kCorrelatedWindowInputs}),
                .target_percent = 0});
  FeatureSet seen;
  bool exists = false;
  for (uint64_t i = 0; i < 5000; ++i) {
    const auto query = with.Generate(i);
    if (!query.features.Has(Feature::kCorrelatedWindowInputs)) {
      EXPECT_EQ(query.sql, without.Generate(i).sql) << i;
      continue;
    }
    EXPECT_LE(query.row_bound, 1024);
    EXPECT_TRUE(sql::Parse(query.sql).has_value()) << query.sql;
    exists |= query.sql.contains(" EXISTS (SELECT ");
    seen.Add(query.features);
  }
  EXPECT_TRUE(seen.Has(Feature::kWindowRank));
  EXPECT_TRUE(seen.Has(Feature::kGroupBy));
  EXPECT_TRUE(exists);
}

TEST(QueryGenerator, CorrelatedWindowConsumersHaveAnIndependentStream) {
  const auto tables = BoundedMembershipTables();
  const auto with = MakeOver(tables, 519, {.supported = kSupportedFeatures, .target_percent = 0});
  const auto without =
      MakeOver(tables, 519,
               {.supported = kSupportedFeatures.Minus({Feature::kCorrelatedWindowConsumers}),
                .target_percent = 0});
  bool seen = false;
  for (uint64_t i = 0; i < 5000; ++i) {
    const auto query = with.Generate(i);
    if (!query.features.Has(Feature::kCorrelatedWindowConsumers)) {
      EXPECT_EQ(query.sql, without.Generate(i).sql) << i;
      continue;
    }
    seen = true;
    EXPECT_LE(query.row_bound, 1024);
    EXPECT_TRUE(sql::Parse(query.sql).has_value()) << query.sql;
    EXPECT_TRUE(query.sql.contains("), (SELECT MAX(")) << query.sql;
  }
  EXPECT_TRUE(seen);
}

TEST(QueryGenerator, EnclosingWindowFiltersGeneratePartialAndUnrestrictedMasks) {
  auto tables = BoundedMembershipTables();
  for (auto& table : tables) {
    GenColumn value = table.columns.front();
    value.name = "mask_value";
    table.columns.push_back(std::move(value));
  }
  const auto gen = MakeOver(tables, 519, {.supported = kSupportedFeatures, .target_percent = 0});
  const auto no_integer_literals = MakeOver(
      tables, 519,
      {.supported = kSupportedFeatures.Minus({Feature::kIntegerLiteral}), .target_percent = 0});
  bool partial = false;
  bool outer_only = false;
  bool keyed = false;
  for (uint64_t i = 0; i < 5000; ++i) {
    const auto query = gen.Generate(i);
    if (!query.features.Has(Feature::kEnclosingWindowFilter)) {
      continue;
    }
    EXPECT_TRUE(sql::Parse(query.sql).has_value()) << query.sql;
    if (query.sql.contains(" AS i WHERE ")) {
      EXPECT_TRUE(query.sql.contains("i.\"mask_value\" <= o.\"mask_value\"")) << query.sql;
      EXPECT_TRUE(query.sql.contains(" AS i WHERE i.\"i\" = o.\"i\"")) << query.sql;
      partial = true;
    } else if (query.sql.contains("FILTER (WHERE o.")) {
      EXPECT_TRUE(query.features.Has(Feature::kIntegerLiteral));
      const auto restricted = no_integer_literals.Generate(i);
      EXPECT_FALSE(restricted.features.Has(Feature::kIntegerLiteral));
      EXPECT_FALSE(restricted.sql.contains("FILTER (WHERE o.")) << restricted.sql;
      outer_only = true;
    } else {
      EXPECT_TRUE(query.sql.contains(" = ")) << query.sql;
      keyed = true;
    }
  }
  EXPECT_TRUE(partial);
  EXPECT_TRUE(outer_only);
  EXPECT_TRUE(keyed);
}

TEST(QueryGenerator, CorrelatedScalarWindowsCoverRankingAndAggregates) {
  const auto tables = BoundedMembershipTables();
  const auto with = MakeOver(tables, 519, {.supported = kSupportedFeatures, .target_percent = 0});
  const auto without =
      MakeOver(tables, 519,
               {.supported = kSupportedFeatures.Minus({Feature::kCorrelatedScalarWindows}),
                .target_percent = 0});
  FeatureSet seen;
  for (uint64_t i = 0; i < 5000; ++i) {
    const auto query = with.Generate(i);
    if (!query.features.Has(Feature::kCorrelatedScalarWindows)) {
      EXPECT_EQ(query.sql, without.Generate(i).sql) << i;
      continue;
    }
    EXPECT_TRUE(sql::Parse(query.sql).has_value()) << query.sql;
    EXPECT_TRUE(query.sql.contains("ORDER BY n DESC LIMIT 1") ||
                query.sql.contains("SELECT DISTINCT SUM("))
        << query.sql;
    seen.Add(query.features);
  }
  EXPECT_TRUE(seen.Contains({Feature::kWindowRank, Feature::kWindowRowNumber, Feature::kSum,
                             Feature::kWindowRowsPrefix}));
}

TEST(QueryGenerator, CorrelatedWindowMembershipCoversFiltersAndMarks) {
  const auto tables = BoundedMembershipTables();
  const auto with = MakeOver(tables, 519, {.supported = kSupportedFeatures, .target_percent = 0});
  const auto without =
      MakeOver(tables, 519,
               {.supported = kSupportedFeatures.Minus({Feature::kCorrelatedWindowMembership}),
                .target_percent = 0});
  FeatureSet seen;
  bool anti = false;
  for (uint64_t i = 0; i < 5000; ++i) {
    const auto query = with.Generate(i);
    if (!query.features.Has(Feature::kCorrelatedWindowMembership)) {
      EXPECT_EQ(query.sql, without.Generate(i).sql) << i;
      continue;
    }
    EXPECT_TRUE(sql::Parse(query.sql).has_value()) << query.sql;
    EXPECT_LE(query.row_bound, 1024);
    seen.Add(query.features);
    anti |= query.sql.contains(" NOT IN ");
  }
  EXPECT_TRUE(seen.Contains({Feature::kCorrelatedExists, Feature::kCorrelatedIn, Feature::kInMark,
                             Feature::kPerBindingSlice}));
  EXPECT_TRUE(anti);
}

TEST(QueryGenerator, CorrelatedAggregateFiltersHaveAnIndependentStream) {
  auto tables = BoundedMembershipTables();
  for (auto& table : tables) {
    GenColumn value = table.columns.front();
    value.name = "member";
    table.columns.push_back(std::move(value));
  }
  const auto with = MakeOver(tables, 417, {.supported = kSupportedFeatures, .target_percent = 0});
  const auto without =
      MakeOver(tables, 417,
               {.supported = kSupportedFeatures.Minus({Feature::kCorrelatedAggregateFilter}),
                .target_percent = 0});
  int scalars = 0;
  int nullable_scalars = 0;
  int exists = 0;
  int membership = 0;
  int enclosing_columns = 0;
  for (uint64_t i = 0; i < 5000; ++i) {
    const auto query = with.Generate(i);
    const auto plain = without.Generate(i);
    if (!query.features.Has(Feature::kCorrelatedAggregateFilter)) {
      EXPECT_EQ(query.sql, plain.sql) << i;
      continue;
    }
    EXPECT_LE(query.row_bound, 1024);
    EXPECT_TRUE(sql::Parse(query.sql).has_value()) << query.sql;
    scalars += query.sql.contains("FILTER (WHERE (SELECT") ? 1 : 0;
    nullable_scalars += query.sql.contains("SELECT MAX(") ? 1 : 0;
    exists += query.sql.contains("FILTER (WHERE EXISTS") ? 1 : 0;
    if (query.sql.contains(" NOT IN (SELECT")) {
      EXPECT_TRUE(query.sql.contains("NOT IN (SELECT i.\"member\"")) << query.sql;
      ++membership;
    }
    if (query.sql.starts_with("SELECT (SELECT COUNT(*) FILTER (WHERE i.\"member\" > o.")) {
      EXPECT_TRUE(query.features.Has(Feature::kCorrelatedItemValue)) << query.sql;
      ++enclosing_columns;
    }
  }
  EXPECT_GT(scalars, 0);
  EXPECT_GT(nullable_scalars, 0);
  EXPECT_GT(exists, 0);
  EXPECT_GT(membership, 0);
  EXPECT_GT(enclosing_columns, 0);
}

TEST(QueryGenerator, RankWindowsHaveAnIndependentStream) {
  const auto with = MakeOver(Tables(), 303, {.supported = kSupportedFeatures, .target_percent = 0});
  const auto without = MakeOver(
      Tables(), 303,
      {.supported = kSupportedFeatures.Minus({Feature::kWindowRank}), .target_percent = 0});
  int windows = 0;
  int grouped = 0;
  int multiple = 0;
  int computed = 0;
  for (uint64_t i = 0; i < 10000; ++i) {
    const auto q = with.Generate(i);
    const auto plain = without.Generate(i);
    if (!q.features.Has(Feature::kWindowRank)) {
      EXPECT_EQ(q.sql, plain.sql) << i;
      EXPECT_EQ(q.features, plain.features) << i;
      continue;
    }
    ++windows;
    grouped += q.features.Has(Feature::kGroupBy) ? 1 : 0;
    multiple += q.features.Has(Feature::kMultipleItems) ? 1 : 0;
    computed += q.features.Has(Feature::kArithmetic) ? 1 : 0;
    EXPECT_FALSE(plain.features.Has(Feature::kWindowRank));
    EXPECT_TRUE(kSupportedFeatures.Contains(q.features));
    auto parsed = sql::Parse(q.sql);
    ASSERT_TRUE(parsed.has_value()) << q.sql;
    EXPECT_NE(q.sql.find("RANK() OVER ("), std::string::npos);
    EXPECT_EQ(q.sort, SortMode::kRowSort);
  }
  EXPECT_GT(windows, 50);
  EXPECT_GT(grouped, 10);
  EXPECT_GT(multiple, 10);
  EXPECT_GT(computed, 5);
}

TEST(QueryGenerator, RowNumberWindowsHaveAnIndependentStream) {
  const auto with = MakeOver(Tables(), 303, {.supported = kSupportedFeatures, .target_percent = 0});
  const auto without = MakeOver(
      Tables(), 303,
      {.supported = kSupportedFeatures.Minus({Feature::kWindowRowNumber}), .target_percent = 0});
  int windows = 0;
  int with_keys = 0;
  for (uint64_t i = 0; i < 10000; ++i) {
    const auto q = with.Generate(i);
    const auto plain = without.Generate(i);
    EXPECT_FALSE(plain.features.Has(Feature::kWindowRowNumber));
    if (!q.features.Has(Feature::kWindowRowNumber)) {
      EXPECT_EQ(q.sql, plain.sql) << i;
      EXPECT_EQ(q.features, plain.features) << i;
      EXPECT_EQ(q.sort, plain.sort) << i;
      continue;
    }
    ++windows;
    EXPECT_TRUE(kSupportedFeatures.Contains(q.features));
    EXPECT_EQ(q.sort, SortMode::kRowSort);
    const auto parsed = sql::Parse(q.sql);
    ASSERT_TRUE(parsed.has_value()) << q.sql;
    ASSERT_FALSE(parsed->items.empty());
    const auto* call = std::get_if<sql::WindowCall>(parsed->items.front().expr());
    ASSERT_NE(call, nullptr) << q.sql;
    EXPECT_EQ(call->name, "ROW_NUMBER");
    const auto& spec = call->specification;
    const auto keys = spec.partition_by.size() + spec.order_by.size();
    ASSERT_EQ(parsed->items.size(), 1 + keys) << q.sql;
    EXPECT_EQ(q.features.Has(Feature::kMultipleItems), keys != 0);
    with_keys += keys != 0 ? 1 : 0;
    std::size_t item = 1;
    for (const auto& key : spec.partition_by) {
      const auto* projected = parsed->items[item++].expr();
      ASSERT_NE(projected, nullptr) << q.sql;
      EXPECT_TRUE(sql::EqualIgnoringSpans(*projected, key)) << q.sql;
    }
    for (const auto& key : spec.order_by) {
      const auto* projected = parsed->items[item++].expr();
      ASSERT_NE(projected, nullptr) << q.sql;
      EXPECT_TRUE(sql::EqualIgnoringSpans(*projected, *key.expr)) << q.sql;
    }
  }
  EXPECT_GT(windows, 30);
  EXPECT_GT(with_keys, 25);
}

TEST(QueryGenerator, OrderedScalarSlicesHaveAnIndependentStream) {
  const auto tables = BoundedMembershipTables();
  const auto with = MakeOver(tables, 141, {.supported = kSupportedFeatures, .target_percent = 0});
  const auto without = MakeOver(
      tables, 141,
      {.supported = kSupportedFeatures.Minus({Feature::kOrderedScalarSlice}), .target_percent = 0});
  auto mixed_width_tables = tables;
  auto& wider_key = mixed_width_tables.back().columns.front();
  wider_key.min = std::numeric_limits<int64_t>::min();
  wider_key.max = std::numeric_limits<int64_t>::max();
  const auto mixed_width =
      MakeOver(mixed_width_tables, 141, {.supported = kSupportedFeatures, .target_percent = 0});
  const auto only_offset = MakeOver(
      tables, 141, {.supported = kSupportedFeatures.Minus({Feature::kLimit}), .target_percent = 0});
  int slices = 0;
  int offsets = 0;
  int offset_only = 0;
  int multiple_limit = 0;
  int null_equal = 0;
  int slices_without_limit = 0;
  for (uint64_t i = 0; i < 5000; ++i) {
    const auto q = with.Generate(i);
    const auto plain = without.Generate(i);
    EXPECT_FALSE(plain.features.Has(Feature::kOrderedScalarSlice));
    EXPECT_FALSE(mixed_width.Generate(i).features.Has(Feature::kOrderedScalarSlice));
    const auto offset = only_offset.Generate(i);
    if (offset.features.Has(Feature::kOrderedScalarSlice)) {
      ++slices_without_limit;
      EXPECT_TRUE(offset.features.Has(Feature::kOffset));
      EXPECT_FALSE(offset.features.Has(Feature::kLimit));
    }
    if (!q.features.Has(Feature::kOrderedScalarSlice)) {
      EXPECT_EQ(q.sql, plain.sql) << i;
      EXPECT_EQ(q.features, plain.features) << i;
      continue;
    }
    ++slices;
    offsets += q.features.Has(Feature::kOffset) ? 1 : 0;
    null_equal += q.features.Has(Feature::kNullEqualKeys) ? 1 : 0;
    EXPECT_TRUE(kSupportedFeatures.Contains(q.features));
    const auto parsed = sql::Parse(q.sql);
    ASSERT_TRUE(parsed.has_value()) << q.sql;
    const auto* scalar = std::get_if<sql::SubqueryExpr>(parsed->items.front().expr());
    ASSERT_NE(scalar, nullptr) << q.sql;
    offset_only += !scalar->query->limit && scalar->query->offset ? 1 : 0;
    multiple_limit += scalar->query->limit > 1 ? 1 : 0;
    EXPECT_EQ(q.sort, SortMode::kNoSort);
    EXPECT_LE(q.row_bound, 1024);
  }
  EXPECT_GT(slices, 20);
  EXPECT_GT(offsets, 10);
  EXPECT_GT(offset_only, 0);
  EXPECT_GT(multiple_limit, 0);
  EXPECT_GT(null_equal, 0);
  EXPECT_GT(slices_without_limit, 20);
}

TEST(QueryGenerator, BoundsPerBindingSliceWork) {
  const auto tables = BoundedMembershipTables();
  const auto gen = MakeOver(tables, 141, {.supported = kSupportedFeatures, .target_percent = 0});
  auto large = tables;
  for (auto& table : large) {
    table.rows = 4096;
  }
  const auto large_gen =
      MakeOver(large, 141, {.supported = kSupportedFeatures, .target_percent = 0});
  int scalar = 0;
  int aggregate = 0;
  int nullable_multirow_membership = 0;
  for (uint64_t i = 0; i < 5000; ++i) {
    const auto query = gen.Generate(i);
    EXPECT_FALSE(large_gen.Generate(i).features.Has(Feature::kPerBindingSlice));
    if (query.features.Has(Feature::kPerBindingSlice)) {
      EXPECT_TRUE(query.features.Has(Feature::kLimit)) << query.sql;
      EXPECT_TRUE(sql::Parse(query.sql).has_value()) << query.sql;
      scalar += query.sql.contains("SELECT 7") ? 1 : 0;
      aggregate += query.sql.contains("SELECT COUNT(*)") ? 1 : 0;
      if (query.features.Has(Feature::kInMark)) {
        EXPECT_TRUE(query.sql.contains("IN (SELECT CASE WHEN")) << query.sql;
        EXPECT_TRUE(query.sql.contains("END FROM")) << query.sql;
        EXPECT_TRUE(query.sql.contains(" <= ")) << query.sql;
        nullable_multirow_membership +=
            (query.sql.contains("LIMIT 2") || query.sql.contains("LIMIT 3")) ? 1 : 0;
      }
    }
  }
  EXPECT_GT(scalar, 0);
  EXPECT_GT(aggregate, 0);
  EXPECT_GT(nullable_multirow_membership, 0);
}

TEST(QueryGenerator, RowsPrefixWindowsHaveAnIndependentStream) {
  const auto with = MakeOver(Tables(), 404, {.supported = kSupportedFeatures, .target_percent = 0});
  const auto without = MakeOver(
      Tables(), 404,
      {.supported = kSupportedFeatures.Minus({Feature::kWindowRowsPrefix}), .target_percent = 0});
  int windows = 0;
  int grouped = 0;
  int multiple = 0;
  int computed = 0;
  for (uint64_t i = 0; i < 10000; ++i) {
    const auto q = with.Generate(i);
    const auto plain = without.Generate(i);
    if (!q.features.Has(Feature::kWindowRowsPrefix)) {
      EXPECT_EQ(q.sql, plain.sql) << i;
      EXPECT_EQ(q.features, plain.features) << i;
      continue;
    }
    ++windows;
    grouped += q.features.Has(Feature::kGroupBy) ? 1 : 0;
    multiple += q.features.Has(Feature::kMultipleItems) ? 1 : 0;
    computed += q.features.Has(Feature::kArithmetic) ? 1 : 0;
    EXPECT_FALSE(plain.features.Has(Feature::kWindowRowsPrefix));
    EXPECT_TRUE(kSupportedFeatures.Contains(q.features));
    auto parsed = sql::Parse(q.sql);
    ASSERT_TRUE(parsed.has_value()) << q.sql;
    EXPECT_NE(q.sql.find(" ROWS "), std::string::npos);
    EXPECT_EQ(q.sort, SortMode::kRowSort);
  }
  EXPECT_GT(windows, 50);
  EXPECT_GT(grouped, 10);
  EXPECT_GT(multiple, 10);
  EXPECT_GT(computed, 5);
}

TEST(QueryGenerator, TargetSamplesCoverTheWholeGrammar) {
  // A Feature without generator support fails here (runner/query_gen.cc must learn it), unless it
  // waits in kGeneratorPending. Keyless membership needs refs and bounded candidate pairs.
  const FeatureSet expected = FeatureSet::All().Minus(kNeverGenerated).Minus(kGeneratorPending);
  FeatureSet seen;
  const auto sample = [&](const std::vector<GenTable>& tables, uint64_t limit) {
    const auto gen = MakeOver(tables, 11, {.supported = kSupportedFeatures, .target_percent = 100});
    for (uint64_t i = 0; i < limit && seen != expected; ++i) {
      const auto q = gen.Generate(i);
      EXPECT_TRUE(q.target_sample);
      seen.Add(q.features);
    }
  };
  sample(Tables(), 4000);
  sample(JoinTables(), 4000);
  sample(BoundedMembershipTables(), 32'000);
  EXPECT_EQ(seen, expected) << "never generated: " << expected.Minus(seen).Names();
}

TEST(QueryGenerator, QueriesRespectTheSemanticsBothEnginesShare) {
  const auto gen = Make(3, {.supported = kSupportedFeatures, .target_percent = 100});
  int decimal_cases = 0;
  int decimal_sums = 0;
  int decimal_arithmetics = 0;
  int decimal_divisions = 0;
  int decimal_literal_operands = 0;
  int decimal_constants = 0;
  int decimal_column_comparisons = 0;
  int decimal_double_comparisons = 0;
  int decimal_double_lists = 0;
  for (uint64_t i = 0; i < 3000; ++i) {
    const auto q = gen.Generate(i);
    const std::string sql = Lower(q.sql);
    const bool aggregate = std::ranges::any_of(
        std::to_array({Feature::kCountStar, Feature::kCountColumn, Feature::kSum, Feature::kAvg,
                       Feature::kMin, Feature::kMax, Feature::kCountDistinct, Feature::kVariance}),
        [&](Feature f) { return q.features.Has(f); });
    // A select list of constants, arithmetic, string functions or CASE only is a projection too: a
    // row per table row.
    const bool rows =
        q.features.Has(Feature::kColumns) || q.features.Has(Feature::kStar) ||
        q.features.Has(Feature::kGroupBy) || q.features.Has(Feature::kWindowWholePartition) ||
        q.features.Has(Feature::kWindowRank) || q.features.Has(Feature::kWindowRowsPrefix) ||
        ((q.features.Has(Feature::kConstant) || q.features.Has(Feature::kArithmetic) ||
          q.features.Has(Feature::kStringFunctions) || q.features.Has(Feature::kCase) ||
          q.features.Has(Feature::kTimestamps)) &&
         !aggregate);
    const bool ordered = q.features.Has(Feature::kOrderBy);
    EXPECT_EQ(q.sort, rows && !ordered ? SortMode::kRowSort : SortMode::kNoSort) << q.sql;
    EXPECT_EQ(
        q.unordered_limit,
        rows && !ordered && (q.features.Has(Feature::kLimit) || q.features.Has(Feature::kOffset)))
        << q.sql;
    if (ordered) {
      // Sort keys with I or T values only: no AVG, no SUM or MIN/MAX of a DOUBLE column.
      EXPECT_FALSE(sql.substr(sql.find("order")).contains("avg")) << q.sql;
    }
    if (q.features.Has(Feature::kTablePath)) {
      // DuckDB reads the raw file there: a column typed through the clickbench option differs.
      EXPECT_FALSE(sql.contains("eventdate") || q.features.Has(Feature::kStar)) << q.sql;
    }
    if (q.features.Has(Feature::kStar) && q.table == "big") {
      EXPECT_TRUE(q.features.Has(Feature::kLimit)) << q.sql;
    }
    // DECIMAL columns: CASE values; arithmetic with integer and decimal literals, / // %
    // included; no literal with more than 10 fraction digits (w's scale; m has spare digits),
    // which DuckDB would compare in a DECIMAL capped at 38 digits (divergence D13). Layout
    // comments could hide a match.
    if (!q.features.Has(Feature::kLayout)) {
      static const std::regex decimal_case(R"re(then "?[mw]\b|else "?[mw]\b)re");
      decimal_cases += std::regex_search(sql, decimal_case) ? 1 : 0;
      static const std::regex decimal_sum(R"re((sum|avg)\( ?"?[mw]"?\))re");
      static const std::regex decimal_arithmetic(R"re("?\b[mw]\b"? ?[-+*] ?[0-9]+(?![.0-9]))re");
      static const std::regex decimal_division(R"re("?\b[mw]\b"? ?(/|//|%) ?[0-9])re");
      static const std::regex decimal_literal_operand(R"re("?\b[mw]\b"? ?[-+*%] ?[0-9]+\.[0-9])re");
      // SUM and AVG never add the inexact doubles a division makes (their rounding follows the
      // order of the additions), and a DECIMAL aggregate argument keeps its scale (no decimal
      // literal: HAVING writes literals of the column's scale, D13).
      static const std::regex summed_division(
          R"re((sum|avg)\((distinct )?"?([mw]"? ?//? ?[0-9]|i"? ?(/ ?1\.5|// ?2\.5)))re");
      static const std::regex aggregated_decimal_literal(
          R"re((sum|avg|min|max|count)\((distinct )?"?[mw]"? ?[-+*%] ?[0-9]+\.)re");
      EXPECT_FALSE(std::regex_search(sql, summed_division)) << q.sql;
      EXPECT_FALSE(std::regex_search(sql, aggregated_decimal_literal)) << q.sql;
      static const std::regex decimal_constant(
          R"re((select|,) (-? ?(2\.5|0\.25)|007\.50|\.125)( |,|$))re");
      decimal_sums += std::regex_search(sql, decimal_sum) ? 1 : 0;
      decimal_arithmetics += std::regex_search(sql, decimal_arithmetic) ? 1 : 0;
      decimal_divisions += std::regex_search(sql, decimal_division) ? 1 : 0;
      decimal_literal_operands += std::regex_search(sql, decimal_literal_operand) ? 1 : 0;
      decimal_constants += std::regex_search(sql, decimal_constant) ? 1 : 0;
      // A DECIMAL against another column of numbers, and against numbers with an exponent (alone
      // or in an IN list, compared in DOUBLE); the integer column i never gets an exponent, which
      // it would compare with nearest doubles (divergence D7), and BETWEEN never mixes one with
      // the other numbers.
      static const std::regex column_comparison(
          R"re("?\b[mw]\b"? ?(=|<>|!=|<=|>=|<|>) ?"?\b[idmw]\b"?(?!\.|\())re");
      static const std::regex reversed_comparison(
          R"re("?\b[id]\b"? ?(=|<>|!=|<=|>=|<|>) ?"?\b[mw]\b"?)re");
      static const std::regex double_comparison(
          R"re("?\b[mw]\b"? ?(=|<>|!=|<=|>=|<|>) ?-?[0-9.]+e)re");
      static const std::regex double_list(R"re("?\b[mw]\b"? (not )?in ?\([^)]*[0-9]e)re");
      static const std::regex integer_exponent(
          R"re("?\bi\b"? ?(=|<>|!=|<=|>=|<|>) ?-?[0-9.]+e|"?\bi\b"? (not )?in ?\([^)]*[0-9]e)re");
      static const std::regex mixed_between(
          R"re(between -?[0-9.]+e[-0-9]+ and -?[0-9.]+(?![0-9.]*e)|between -?[0-9.]+(?![0-9.]*e) and -?[0-9.]+e)re");
      EXPECT_FALSE(std::regex_search(sql, integer_exponent)) << q.sql;
      EXPECT_FALSE(std::regex_search(sql, mixed_between)) << q.sql;
      decimal_column_comparisons +=
          std::regex_search(sql, column_comparison) || std::regex_search(sql, reversed_comparison)
              ? 1
              : 0;
      decimal_double_comparisons += std::regex_search(sql, double_comparison) ? 1 : 0;
      decimal_double_lists += std::regex_search(sql, double_list) ? 1 : 0;
    }
    static const std::regex long_fraction(R"re(\.[0-9]{11})re");
    EXPECT_FALSE(std::regex_search(sql, long_fraction)) << q.sql;
    // Doubles only get literals that both engines convert to the same value.
    EXPECT_FALSE(q.sql.contains("0.1000000000000000055511151231257827")) << q.sql;
    EXPECT_FALSE(q.sql.contains("it's")) << "quotes in string literals are doubled: " << q.sql;
  }
  EXPECT_GT(decimal_cases, 10) << "DECIMAL CASE values";
  EXPECT_GT(decimal_sums, 10) << "SUM and AVG of DECIMAL columns";
  EXPECT_GT(decimal_arithmetics, 10) << "DECIMAL arithmetic with integer constants";
  EXPECT_GT(decimal_divisions, 10) << "/ // % of DECIMAL columns";
  EXPECT_GT(decimal_literal_operands, 10) << "decimal literals in arithmetic";
  EXPECT_GT(decimal_constants, 10) << "decimal select constants";
  EXPECT_GT(decimal_column_comparisons, 10) << "a DECIMAL column against another column";
  EXPECT_GT(decimal_double_comparisons, 10) << "a DECIMAL column against a DOUBLE literal";
  EXPECT_GT(decimal_double_lists, 10) << "an IN list with a DOUBLE literal";
}

// A DECIMAL column meets another column of numbers only where DuckDB's common type of the two
// (ADR 0021 rule 10) stays within 38 digits; beyond it DuckDB fails on a value it cannot hold
// (divergence D13): h DECIMAL(38,0) with x DECIMAL(9,2) needs 40 digits, n DECIMAL(38,30) with
// BIGINT 49 and with INTEGER 40, n with h 68. A DOUBLE column compares with any of them.
TEST(QueryGenerator, DecimalColumnComparisonsStayWithinDuckDbsCommonType) {
  GenTable t{.name = "t", .path = {}, .rows = 10, .columns = {}};
  t.columns = {
      {.name = "h", .kind = ValueKind::kDecimal, .samples = {"5"}, .precision = 38, .scale = 0},
      {.name = "x", .kind = ValueKind::kDecimal, .samples = {"1.50"}, .precision = 9, .scale = 2},
      {.name = "n",
       .kind = ValueKind::kDecimal,
       .samples = {"1." + std::string(30, '0')},
       .precision = 38,
       .scale = 30},
      {.name = "b",
       .kind = ValueKind::kInteger,
       .min = std::numeric_limits<int64_t>::min(),
       .max = std::numeric_limits<int64_t>::max(),
       .samples = {"7"}},
      {.name = "k",
       .kind = ValueKind::kInteger,
       .min = std::numeric_limits<int32_t>::min(),
       .max = std::numeric_limits<int32_t>::max(),
       .samples = {"3"}},
      {.name = "f", .kind = ValueKind::kDouble, .samples = {"0.5"}},
  };
  auto gen = QueryGenerator::Make({t}, 13, {.supported = kSupportedFeatures, .target_percent = 0});
  ASSERT_TRUE(gen.has_value()) << gen.error();
  const auto pair = [](std::string_view a, std::string_view b) {
    const std::string ops = "(=|<>|!=|<=|>=|<|>)";
    return std::regex(std::format(
        R"re("?\b{0}\b"? ?{2} ?"?\b{1}\b"?(?!\.|\()|"?\b{1}\b"? ?{2} ?"?\b{0}\b"?(?!\.|\())re", a,
        b, ops));
  };
  const std::vector<std::regex> capped = {pair("h", "x"), pair("n", "b"), pair("n", "k"),
                                          pair("n", "h")};
  const std::vector<std::regex> allowed = {pair("x", "b"), pair("h", "b"), pair("h", "k"),
                                           pair("n", "x"), pair("n", "f")};
  std::vector<int> seen(allowed.size(), 0);
  for (uint64_t i = 0; i < 5000; ++i) {
    const auto q = gen->Generate(i);
    if (q.features.Has(Feature::kLayout)) {
      continue;  // layout comments could split a match
    }
    const std::string sql = Lower(q.sql);
    for (const std::regex& r : capped) {
      EXPECT_FALSE(std::regex_search(sql, r)) << q.sql;
    }
    for (std::size_t k = 0; k < allowed.size(); ++k) {
      seen[k] += std::regex_search(sql, allowed[k]) ? 1 : 0;
    }
  }
  for (std::size_t k = 0; k < allowed.size(); ++k) {
    EXPECT_GT(seen[k], 5) << "allowed pair " << k;
  }
}

// The values of each CASE in a lower-case query without layout comments: the operand after each
// THEN and ELSE (a minus kept with its literal, quotes dropped), the first THEN value first, and
// whether the CASE is an aggregate's argument.
struct CaseValues {
  std::vector<std::string> values;
  bool aggregated = false;
  bool summed = false;
};
std::vector<CaseValues> CasesOf(const std::string& sql) {
  static const std::regex case_expr(R"re(\bcase\b(.*?)\bend\b)re");
  static const std::regex value(R"re(\b(then|else) ?(-? ?"?[a-z0-9_.]+"?))re");
  std::vector<CaseValues> out;
  for (auto it = std::sregex_iterator(sql.begin(), sql.end(), case_expr);
       it != std::sregex_iterator(); ++it) {
    CaseValues c;
    const std::string before = sql.substr(0, static_cast<std::size_t>(it->position()));
    static const std::regex aggregate(R"re((sum|avg|min|max|count)\((distinct )?$)re");
    static const std::regex sum(R"re((sum|avg)\($)re");
    c.aggregated = std::regex_search(before, aggregate);
    c.summed = std::regex_search(before, sum);
    const std::string body = (*it)[1].str();
    for (auto v = std::sregex_iterator(body.begin(), body.end(), value);
         v != std::sregex_iterator(); ++v) {
      std::string text = (*v)[2].str();
      std::erase(text, '"');
      std::erase(text, ' ');
      c.values.push_back(std::move(text));
    }
    out.push_back(std::move(c));
  }
  return out;
}

// DECIMAL CASE values are cast to DuckDB's folded type (ADR 0021 rule 10), and the generator writes
// none that could fail: b (BIGINT values of 13 digits) never next to n (DECIMAL(38,30): 8 integer
// digits), k (INTEGER values of 4 digits) may be. As an aggregate's argument a CASE keeps its first
// value's scale (x next to n or h would change it), and under SUM and AVG no value's sum leaves
// 38 digits (h's would).
TEST(QueryGenerator, DecimalCaseValuesNeverFailToCast) {
  GenTable t{.name = "t", .path = {}, .rows = 10, .columns = {}};
  Int128 h_max = 1;
  for (int i = 0; i < 38; ++i) {
    h_max *= 10;
  }
  h_max -= 1;
  Int128 n_max = 1;
  for (int i = 0; i < 30; ++i) {
    n_max *= 10;
  }
  t.columns = {
      {.name = "h",
       .kind = ValueKind::kDecimal,
       .samples = {"5"},
       .precision = 38,
       .scale = 0,
       .abs_max = h_max},
      {.name = "x",
       .kind = ValueKind::kDecimal,
       .samples = {"1.50"},
       .precision = 9,
       .scale = 2,
       .abs_max = Int128{150}},
      {.name = "n",
       .kind = ValueKind::kDecimal,
       .samples = {"1." + std::string(30, '0')},
       .precision = 38,
       .scale = 30,
       .abs_max = n_max},
      {.name = "b",
       .kind = ValueKind::kInteger,
       .min = std::numeric_limits<int64_t>::min(),
       .max = std::numeric_limits<int64_t>::max(),
       .samples = {"7"},
       .data_min = -1'000'000'000'000,
       .data_max = 1'000'000'000'000},
      {.name = "k",
       .kind = ValueKind::kInteger,
       .min = std::numeric_limits<int32_t>::min(),
       .max = std::numeric_limits<int32_t>::max(),
       .samples = {"3"},
       .data_min = -1000,
       .data_max = 1000},
  };
  auto gen = QueryGenerator::Make({t}, 17, {.supported = kSupportedFeatures, .target_percent = 0});
  ASSERT_TRUE(gen.has_value()) << gen.error();
  int n_with_k = 0;
  int x_with_b = 0;
  int aggregated = 0;
  // 14000 rather than 10000: a quarter of the single-table queries now read their table through a
  // nested block (ADR 0022's J4), which has no DECIMAL CASE of its own, so the shapes counted below
  // are that much rarer per query.
  for (uint64_t i = 0; i < 14000; ++i) {
    const auto q = gen->Generate(i);
    if (q.features.Has(Feature::kLayout)) {
      continue;  // layout comments could split a match
    }
    for (const CaseValues& c : CasesOf(Lower(q.sql))) {
      const auto has = [&](std::string_view name) { return std::ranges::contains(c.values, name); };
      EXPECT_FALSE(has("n") && has("b")) << q.sql;
      if (c.aggregated && !c.values.empty() && c.values.front() == "x") {
        EXPECT_FALSE(has("n") || has("h")) << q.sql;
      }
      if (c.summed) {
        EXPECT_FALSE(has("h")) << q.sql;
      }
      n_with_k += has("n") && has("k") ? 1 : 0;
      x_with_b += has("x") && has("b") ? 1 : 0;
      aggregated += c.aggregated && c.values.size() > 1 ? 1 : 0;
    }
  }
  EXPECT_GT(n_with_k, 5);
  EXPECT_GT(x_with_b, 5);
  EXPECT_GT(aggregated, 5);
}

TEST(QueryGenerator, DecimalLiteralsStayWithinTheColumnsDigits) {
  GenTable t{.name = "t", .path = {}, .rows = 10, .columns = {}};
  t.columns = {{.name = "n",
                .kind = ValueKind::kDecimal,
                .samples = {"99999999." + std::string(30, '0'), "-1.5" + std::string(29, '0')},
                .precision = 38,
                .scale = 30}};
  auto gen = QueryGenerator::Make({t}, 5, {.supported = kSupportedFeatures, .target_percent = 0});
  ASSERT_TRUE(gen.has_value()) << gen.error();
  static const std::regex number_pattern(R"re([0-9]+(\.[0-9]+)?)re");
  int betweens = 0;
  for (uint64_t i = 0; i < 3000; ++i) {
    const std::string sql = Lower(gen->Generate(i).sql);
    betweens += sql.contains("between") ? 1 : 0;
    // Layout comments hold no digits; the table and column names none either.
    for (auto it = std::sregex_iterator(sql.begin(), sql.end(), number_pattern);
         it != std::sregex_iterator(); ++it) {
      const std::string number = it->str();
      const std::size_t integer_digits = number.contains('.') ? number.find('.') : number.size();
      // LIMIT and OFFSET counts and select positions are small, the select constant 3000000000 is
      // no literal of n; every literal of n has at most 8 integer digits.
      if (number != "3000000000") {
        EXPECT_LE(integer_digits, 8U) << sql;
      }
    }
  }
  EXPECT_GT(betweens, 10);
}

// The data range of a DECIMAL column keeps its SUM and arithmetic inside their types (an overflow
// fails both engines, a SUM beyond 38 digits only antb1, D18): h (DECIMAL(38,0) at its largest
// value) gets neither SUM, AVG nor a constant, only unary -, / and // and % by an integer, and
// % 2.5 (39 digits: DOUBLE, -0 for a negative multiple) only as a select item; x (DECIMAL(18,4),
// capped to 18 digits by * k) gets + k and SUM but not * 2 or * 1.5; y (DECIMAL(38,10), 10^38 -
// 10^12 at most, one row) gets + 1 and + 7 but not + 100, which needs one more digit than
// DECIMAL(38,10) holds.
TEST(QueryGenerator, DecimalDataRangesKeepSumsAndArithmeticInTheirTypes) {
  Int128 digits38 = 1;
  for (int i = 0; i < 38; ++i) {
    digits38 *= 10;
  }
  digits38 -= 1;  // 10^38 - 1
  GenTable full{.name = "full", .path = {}, .rows = 10, .columns = {}};
  full.columns = {{.name = "h",
                   .kind = ValueKind::kDecimal,
                   .samples = {"5"},
                   .precision = 38,
                   .scale = 0,
                   .abs_max = digits38},
                  {.name = "x",
                   .kind = ValueKind::kDecimal,
                   .samples = {"1.5000"},
                   .precision = 18,
                   .scale = 4,
                   .abs_max = Int128{600'000'000'000'000'000}}};
  GenTable one{.name = "one", .path = {}, .rows = 1, .columns = {}};
  one.columns = {{.name = "y",
                  .kind = ValueKind::kDecimal,
                  .samples = {"2.0000000000"},
                  .precision = 38,
                  .scale = 10,
                  .abs_max = digits38 + 1 - Int128{1'000'000'000'000}}};
  auto gen = QueryGenerator::Make({full, one}, 11,
                                  {.supported = kSupportedFeatures, .target_percent = 100});
  ASSERT_TRUE(gen.has_value()) << gen.error();
  static const std::regex h_sum(R"re((sum|avg)\((distinct )?"?h\b)re");
  static const std::regex h_constant(R"re("?\bh\b"? ?[-+*] ?[0-9])re");
  static const std::regex h_negated(R"re(- ?"?h\b)re");
  static const std::regex h_division(R"re("?\bh\b"? ?(/|//|%) ?[0-9])re");
  static const std::regex x_times(R"re("?\bx\b"? ?\* ?[0-9])re");
  static const std::regex h_wide_modulo(R"re("?\bh\b"? ?% ?2\.5)re");
  static const std::regex h_wide_item(R"re((select|,) "?h"? ?% ?2\.5)re");
  static const std::regex x_plus(R"re("?\bx\b"? ?[-+] ?[0-9])re");
  static const std::regex x_sum(R"re((sum|avg)\( ?"?x\b)re");
  static const std::regex y_hundred(R"re("?\by\b"? ?[-+] ?100\b)re");
  static const std::regex y_small(R"re("?\by\b"? ?[-+] ?[17]\b)re");
  int h_negations = 0;
  int h_divisions = 0;
  int h_wide_moduli = 0;
  int x_additions = 0;
  int x_sums = 0;
  int y_additions = 0;
  for (uint64_t i = 0; i < 5000; ++i) {
    const auto q = gen->Generate(i);
    if (q.features.Has(Feature::kLayout)) {
      continue;  // layout comments could split a match
    }
    const std::string sql = Lower(q.sql);
    EXPECT_FALSE(std::regex_search(sql, h_sum)) << q.sql;
    EXPECT_FALSE(std::regex_search(sql, h_constant)) << q.sql;
    EXPECT_FALSE(std::regex_search(sql, x_times)) << q.sql;
    const bool wide = std::regex_search(sql, h_wide_modulo);
    EXPECT_EQ(wide, std::regex_search(sql, h_wide_item)) << q.sql;
    h_wide_moduli += wide ? 1 : 0;
    EXPECT_FALSE(std::regex_search(sql, y_hundred)) << q.sql;
    h_negations += std::regex_search(sql, h_negated) ? 1 : 0;
    h_divisions += std::regex_search(sql, h_division) ? 1 : 0;
    x_additions += std::regex_search(sql, x_plus) ? 1 : 0;
    x_sums += std::regex_search(sql, x_sum) ? 1 : 0;
    y_additions += std::regex_search(sql, y_small) ? 1 : 0;
  }
  EXPECT_GT(h_negations, 10);
  EXPECT_GT(h_divisions, 10);
  EXPECT_GT(h_wide_moduli, 2);
  EXPECT_GT(x_additions, 10);
  EXPECT_GT(x_sums, 10);
  EXPECT_GT(y_additions, 10);
}

TEST(QueryGenerator, MakeRejectsWhatCannotBeGenerated) {
  EXPECT_FALSE(QueryGenerator::Make({}, 1, {}).has_value());
  EXPECT_FALSE(QueryGenerator::Make(Tables(), 1, {.supported = {Feature::kCountStar}}).has_value())
      << "no table reference";
  EXPECT_FALSE(QueryGenerator::Make(Tables(), 1, {.supported = {Feature::kTableName}}).has_value())
      << "no select list";
  EXPECT_FALSE(
      QueryGenerator::Make(Tables(), 1, {.supported = kSupportedFeatures, .target_percent = 101})
          .has_value());
  // A path-only table set still works when only names are supported for others.
  auto only_paths = Tables();
  for (auto& t : only_paths) {
    t.path.clear();
  }
  EXPECT_FALSE(
      QueryGenerator::Make(only_paths, 1, {.supported = {Feature::kCountStar, Feature::kTablePath}})
          .has_value());
}

// ---- generated joins (ADR 0022) ----

TEST(QueryGenerator, JoinQueriesAreAPureFunctionOfTheSeed) {
  const GeneratorOptions options{.supported = kSupportedFeatures, .target_percent = 50};
  const auto a = MakeOver(JoinTables(), 42, options);
  const auto b = MakeOver(JoinTables(), 42, options);
  const auto c = MakeOver(JoinTables(), 43, options);
  std::vector<std::string> sql;
  int joins = 0;
  int differ = 0;
  for (uint64_t i = 0; i < 200; ++i) {
    const auto q = a.Generate(i);
    sql.push_back(q.sql);
    joins += Joins(q) ? 1 : 0;
    EXPECT_EQ(q.sql, b.Generate(i).sql) << i;
    differ += q.sql != c.Generate(i).sql ? 1 : 0;
  }
  for (uint64_t i = sql.size(); i-- > 0;) {
    EXPECT_EQ(b.Generate(i).sql, sql[i]) << "in reverse order: " << i;
  }
  EXPECT_GT(joins, 20);
  EXPECT_GT(differ, 50) << "another seed must give other queries";
}

// Every generated query parses, and its canonical form reads back as the same statement: the
// round-trip property of fuzz/sql_parser_property.h (Parse(ToSql), idempotent ToSql, depth).
TEST(QueryGenerator, GeneratedQueriesParseAndRoundTrip) {
  for (const auto& tables : {Tables(), JoinTables()}) {
    for (const unsigned target : {0U, 100U}) {
      const auto gen =
          MakeOver(tables, 19, {.supported = kSupportedFeatures, .target_percent = target});
      for (uint64_t i = 0; i < 2000; ++i) {
        const auto q = gen.Generate(i);
        const auto parsed = sql::Parse(q.sql);
        ASSERT_TRUE(parsed.has_value()) << q.sql << "\n  " << parsed.error().message;
        EXPECT_EQ(fuzz::SqlParserPropertyViolation(q.sql), "") << q.sql;
      }
    }
  }
}

// joinable_refs counts the refs a join can follow, which antb1-slt diff prints next to the declared
// ones: of JoinTables()' 11, those between DOUBLE columns, to a table or from a column that does
// not exist, beyond 38 common decimal digits and between an integer and a VARCHAR are dropped.
TEST(QueryGenerator, CountsTheRefsAJoinCanFollow) {
  EXPECT_EQ(MakeOver(JoinTables(), 1, {.supported = kSupportedFeatures, .target_percent = 0})
                .joinable_refs(),
            6U);
  EXPECT_EQ(
      MakeOver(WithoutRefs(JoinTables()), 1, {.supported = kSupportedFeatures, .target_percent = 0})
          .joinable_refs(),
      0U);
}

// Over tables without refs the join features change nothing: no query joins, and every query is
// the one the other supported features alone give.
TEST(QueryGenerator, TablesWithoutRefsGiveTheSameQueriesWithJoinFeatures) {
  const FeatureSet base = kSupportedFeatures.Minus(kJoinFeatures);
  for (const auto& tables : {Tables(), WithoutRefs(JoinTables())}) {
    const auto plain = MakeOver(tables, 23, {.supported = base, .target_percent = 0});
    const auto joins =
        MakeOver(tables, 23, {.supported = Union(base, kJoinFeatures), .target_percent = 0});
    for (uint64_t i = 0; i < 2000; ++i) {
      const auto p = plain.Generate(i);
      const auto j = joins.Generate(i);
      EXPECT_EQ(p.sql, j.sql) << i;
      EXPECT_EQ(p.features, j.features) << i;
    }
  }
}

// Every draw that only a join needs comes from a second random stream: over tables with refs, a
// query that joins nothing is the query the tables give without refs, whichever table it reads.
// (At target 100 the supported set is ignored: the refs make the only difference.)
TEST(QueryGenerator, JoinFeaturesChangeOnlyJoinQueries) {
  const GeneratorOptions options{.supported = kSupportedFeatures, .target_percent = 100};
  const auto with_refs = MakeOver(JoinTables(), 29, options);
  const auto without = MakeOver(WithoutRefs(JoinTables()), 29, options);
  int joins = 0;
  int same = 0;
  for (uint64_t i = 0; i < 2500; ++i) {
    const auto q = with_refs.Generate(i);
    const auto plain = without.Generate(i);
    EXPECT_FALSE(UsesRefs(plain)) << plain.sql;
    if (UsesRefs(q)) {
      ++joins;
      continue;
    }
    ++same;
    EXPECT_EQ(q.sql, plain.sql) << i;
    EXPECT_EQ(q.features, plain.features) << i;
  }
  EXPECT_GT(joins, 500) << "more than 20% of the queries join";
  EXPECT_GT(same, 400);
}

// The leaves of a compound's tree in written order, appended to `out`.
void CollectLeaves(const sql::SetTree& tree, std::vector<const sql::SelectStatement*>& out) {
  if (tree.leaf != nullptr) {
    out.push_back(tree.leaf);
    return;
  }
  for (const sql::SetTree& operand : tree.operands) {
    CollectLeaves(operand, out);
  }
}

// Whether a compound has a branch whose operator passes `pred`, in parentheses too.
bool AnyOperator(const sql::SelectStatement& query,
                 const std::function<bool(const sql::SetBranch&)>& pred) {
  for (std::size_t k = 0; k < query.set_operation.size(); ++k) {
    const sql::SetBranch& branch = query.set_operation[k];
    if ((k > 0 && pred(branch)) || AnyOperator(*branch.query, pred)) {
      return true;
    }
  }
  return false;
}

// The blocks of a nested query: itself, or the copies of a compound (ADR 0036), which parentheses
// may group (ADR 0039's X4a): the leaves of its tree, where a run of UNION, or of UNION ALL, can be
// the other's operand (X4b).
std::vector<const sql::SelectStatement*> CopiesOf(const sql::SelectStatement& query) {
  if (query.set_operation.empty()) {
    return {&query};
  }
  std::vector<const sql::SelectStatement*> copies;
  CollectLeaves(sql::SetOperationTree(query), copies);
  return copies;
}

bool Nests(const GeneratedQuery& q) {
  return q.features.Has(Feature::kDerivedTable) || q.features.Has(Feature::kCommonTableExpr);
}

// Every draw a nested block needs comes from the third stream (block_rng_), so allowing the two
// nesting features changes the nested queries and no others: a seed's query that reads its table
// directly is the query that seed gave before ADR 0022's T2. Pins the stream, as
// JoinFeaturesChangeOnlyJoinQueries pins the second one.
TEST(QueryGenerator, NestingChangesOnlyNestedQueries) {
  const FeatureSet nesting = kSupportedFeatures;
  // target_percent 0: every query draws from `supported`, not from the whole grammar.
  const auto with = Make(31, {.supported = nesting, .target_percent = 0});
  const auto without =
      Make(31, {.supported = nesting.Minus({Feature::kDerivedTable, Feature::kCommonTableExpr}),
                .target_percent = 0});
  int nested = 0;
  int same = 0;
  int derived = 0;
  int cte = 0;
  for (uint64_t i = 0; i < 2000; ++i) {
    const auto q = with.Generate(i);
    const auto plain = without.Generate(i);
    EXPECT_FALSE(Nests(plain)) << plain.sql;
    if (Nests(q)) {
      ++nested;
      derived += q.features.Has(Feature::kDerivedTable) ? 1 : 0;
      cte += q.features.Has(Feature::kCommonTableExpr) ? 1 : 0;
      // One form or the other, never both: a WITH list is no derived table.
      EXPECT_NE(q.features.Has(Feature::kDerivedTable), q.features.Has(Feature::kCommonTableExpr))
          << q.sql;
      // The block is a projection of the table, so the bound is still the table's -- times the
      // copies of the block when it is written as a UNION ALL of them (ADR 0036).
      const auto ast = sql::Parse(q.sql);
      ASSERT_TRUE(ast.has_value()) << ast.error().message;
      const auto* derived_table = std::get_if<sql::DerivedTable>(&ast->from.at(0).source);
      const sql::SelectStatement& block =
          derived_table != nullptr ? *derived_table->query : *ast->with.at(0).query;
      const auto copies = static_cast<int64_t>(CopiesOf(block).size());
      EXPECT_EQ(q.row_bound, plain.row_bound * copies) << q.sql;
      continue;
    }
    ++same;
    EXPECT_EQ(q.sql, plain.sql) << i;
    EXPECT_EQ(q.features, plain.features) << i;
  }
  EXPECT_GT(nested, 100) << "nested: " << nested;
  EXPECT_GT(same, 1000);
  EXPECT_GT(derived, 20) << "derived tables: " << derived;
  EXPECT_GT(cte, 20) << "WITH lists: " << cte;
}

// Every draw a left join needs comes from the fourth stream (left_rng_), so allowing kLeftJoin
// changes the queries that promote a join and no others: a seed's query that joins inner is the
// query that seed gave before ADR 0022's T2c. Pins the stream, as the two tests above pin the
// second and the third. A promoted query may differ beyond its connector, since its wider row
// bound also decides whether SELECT * needs a LIMIT, but its bound never shrinks: a LEFT JOIN
// yields max(1, its matches) rows per left row, so at least the rows the inner join yields.
TEST(QueryGenerator, LeftJoinsChangeOnlyLeftJoinQueries) {
  // Without kFullJoin, whose draws turn some of the promoted queries into FULL JOIN ones, and
  // without kNullEqualKeys, whose draws turn some of the inner joins a promotion leaves alone into
  // NULL-equal ones (ADR 0037's OJ5b).
  const FeatureSet with_left =
      Union(kSupportedFeatures.Minus({Feature::kFullJoin, Feature::kNullEqualKeys}),
            {Feature::kLeftJoin});
  // target_percent 0: every query draws from `supported`, not from the whole grammar.
  const auto with = MakeOver(JoinTables(), 43, {.supported = with_left, .target_percent = 0});
  const auto without = MakeOver(
      JoinTables(), 43, {.supported = with_left.Minus({Feature::kLeftJoin}), .target_percent = 0});
  int promoted = 0;
  int same = 0;
  int wider = 0;
  for (uint64_t i = 0; i < 2000; ++i) {
    const auto q = with.Generate(i);
    const auto plain = without.Generate(i);
    EXPECT_FALSE(plain.features.Has(Feature::kLeftJoin)) << plain.sql;
    if (q.features.Has(Feature::kLeftJoin)) {
      ++promoted;
      EXPECT_TRUE(plain.features.Has(Feature::kJoinOn)) << "a promotion replaces a JOIN ... ON\n"
                                                        << plain.sql;
      EXPECT_GE(q.row_bound, plain.row_bound) << q.sql;
      wider += q.row_bound > plain.row_bound ? 1 : 0;
      continue;
    }
    ++same;
    EXPECT_EQ(q.sql, plain.sql) << i;
    EXPECT_EQ(q.features, plain.features) << i;
  }
  EXPECT_GT(promoted, 20) << "promoted: " << promoted;
  EXPECT_GT(same, 1000);
  EXPECT_GT(wider, 10) << "bounds that the padding widens: " << wider;
}

// Every draw a FULL JOIN needs comes from a stream of its own (full_rng_), so allowing kFullJoin
// changes the queries whose LEFT JOIN becomes a FULL JOIN and no others (ADR 0037's OJ3). Such a
// query may differ beyond its connector, as a LEFT JOIN query does, since its bound is wider: it
// is the LEFT JOIN's bound plus the right input's rows.
TEST(QueryGenerator, FullJoinsChangeOnlyTheirQueries) {
  const FeatureSet with_full = Union(kSupportedFeatures, {Feature::kFullJoin});
  const auto with = MakeOver(JoinTables(), 43, {.supported = with_full, .target_percent = 0});
  const auto without = MakeOver(
      JoinTables(), 43, {.supported = with_full.Minus({Feature::kFullJoin}), .target_percent = 0});
  int full = 0;
  int same = 0;
  int wider = 0;
  for (uint64_t i = 0; i < 2000; ++i) {
    const auto q = with.Generate(i);
    const auto plain = without.Generate(i);
    EXPECT_FALSE(plain.features.Has(Feature::kFullJoin)) << plain.sql;
    if (q.features.Has(Feature::kFullJoin)) {
      ++full;
      EXPECT_FALSE(q.features.Has(Feature::kLeftJoin)) << q.sql;
      EXPECT_TRUE(plain.features.Has(Feature::kLeftJoin)) << "a FULL JOIN replaces a LEFT JOIN\n"
                                                          << plain.sql;
      EXPECT_GE(q.row_bound, plain.row_bound) << q.sql;
      wider += q.row_bound > plain.row_bound ? 1 : 0;
      continue;
    }
    ++same;
    EXPECT_EQ(q.sql, plain.sql) << i;
    EXPECT_EQ(q.features, plain.features) << i;
  }
  EXPECT_GT(full, 10) << "FULL JOINs: " << full;
  EXPECT_GT(same, 1000);
  EXPECT_GT(wider, 5) << "bounds that the right input's padding widens: " << wider;
}

// Every draw a cross product needs comes from a stream of its own (cross_rng_), and every draw a
// keyless LEFT or FULL JOIN needs from another (keyless_rng_), so allowing kCrossJoin, which both
// record, changes the queries that cross a third item or write an outer join's keys as
// inequalities, and no others (ADR 0040's OJ4b and OJ4c). Such a
// query may differ beyond its FROM list, since its bound is the product (0 over an empty table).
TEST(QueryGenerator, CrossJoinsChangeOnlyTheirQueries) {
  const FeatureSet with_cross = Union(kSupportedFeatures, {Feature::kCrossJoin});
  const auto with = MakeOver(JoinTables(), 43, {.supported = with_cross, .target_percent = 0});
  const auto without =
      MakeOver(JoinTables(), 43,
               {.supported = with_cross.Minus({Feature::kCrossJoin}), .target_percent = 0});
  int crossed = 0;
  int same = 0;
  for (uint64_t i = 0; i < 2000; ++i) {
    const auto q = with.Generate(i);
    const auto plain = without.Generate(i);
    EXPECT_FALSE(plain.features.Has(Feature::kCrossJoin)) << plain.sql;
    if (q.features.Has(Feature::kCrossJoin)) {
      ++crossed;
      continue;
    }
    ++same;
    EXPECT_EQ(q.sql, plain.sql) << i;
    EXPECT_EQ(q.features, plain.features) << i;
  }
  EXPECT_GT(crossed, 20) << "cross products: " << crossed;
  EXPECT_GT(same, 1000);
}

// Every draw a NULL-equal key needs comes from a stream of its own (null_equal_rng_), so allowing
// kNullEqualKeys changes the queries whose join keys or correlation compare IS NOT DISTINCT FROM,
// and no others (ADR 0037's OJ5b). Such a join's bound counts the pairs of NULL keys, so it is
// never below the `=` join's, and a query may differ beyond its keys, as its bound decides whether
// SELECT * needs a LIMIT.
TEST(QueryGenerator, NullEqualKeysChangeOnlyTheirQueries) {
  const FeatureSet with = Union(kSupportedFeatures, {Feature::kNullEqualKeys});
  const auto gen = MakeOver(JoinTables(), 43, {.supported = with, .target_percent = 0});
  const auto plain_gen = MakeOver(
      JoinTables(), 43, {.supported = with.Minus({Feature::kNullEqualKeys}), .target_percent = 0});
  int null_equal = 0;
  int correlated = 0;
  int wider = 0;
  int same = 0;
  for (uint64_t i = 0; i < 2000; ++i) {
    const auto q = gen.Generate(i);
    const auto plain = plain_gen.Generate(i);
    EXPECT_FALSE(plain.features.Has(Feature::kNullEqualKeys)) << plain.sql;
    if (q.features.Has(Feature::kNullEqualKeys)) {
      ++null_equal;
      correlated += q.features.Has(Feature::kCorrelatedExists) ||
                            q.features.Has(Feature::kCorrelatedIn) ||
                            q.features.Has(Feature::kCorrelatedAggregate)
                        ? 1
                        : 0;
      EXPECT_GE(q.row_bound, plain.row_bound) << q.sql;
      wider += q.row_bound > plain.row_bound ? 1 : 0;
      continue;
    }
    ++same;
    EXPECT_EQ(q.sql, plain.sql) << i;
    EXPECT_EQ(q.features, plain.features) << i;
  }
  EXPECT_GT(null_equal, 20) << "NULL-equal keys: " << null_equal;
  EXPECT_GT(correlated, 5) << "NULL-equal correlations: " << correlated;
  EXPECT_GT(wider, 5) << "bounds that NULL pairs widen: " << wider;
  EXPECT_GT(same, 1000);
}

// What a nested query's text holds: the block names the table and projects its columns under their
// own names, which is why the outer block can read them and why the property tests above, whose
// guards are regexes over column names, still see them. With kUnionAll each copy of a compound is
// such a block, and the compound itself holds none of a block's fields (ADR 0036).
TEST(QueryGenerator, NestedBlocksProjectColumnsUnderTheirOwnNames) {
  const FeatureSet with_union = Union(kSupportedFeatures, {Feature::kUnionAll});
  const auto gen = Make(37, {.supported = with_union, .target_percent = 0});
  int checked = 0;
  int compounds = 0;
  for (uint64_t i = 0; i < 2000 && checked < 150; ++i) {
    const auto q = gen.Generate(i);
    if (!Nests(q)) {
      continue;
    }
    ++checked;
    SCOPED_TRACE(q.sql);
    const auto ast = sql::Parse(q.sql);
    ASSERT_TRUE(ast.has_value()) << ast.error().message;
    ASSERT_EQ(ast->from.size(), 1U) << "a nested binding is the only FROM item of its block";
    const bool cte = q.features.Has(Feature::kCommonTableExpr);
    EXPECT_EQ(ast->with.size(), cte ? 1U : 0U);
    // The derived form is a subquery in FROM, the WITH form a table name; the block is the same.
    const sql::FromItem& item = ast->from.front();
    const auto* derived_source = std::get_if<sql::DerivedTable>(&item.source);
    ASSERT_EQ(derived_source == nullptr, cte) << "the FROM item matches the form recorded";
    const sql::SelectStatement& nested = cte ? *ast->with.front().query : *derived_source->query;
    // The block, or each of its copies when it is a compound (ADR 0036).
    const std::vector<const sql::SelectStatement*> blocks = CopiesOf(nested);
    if (!nested.set_operation.empty()) {
      ++compounds;
      EXPECT_TRUE(nested.items.empty()) << "a compound's select lists are its blocks'";
      EXPECT_TRUE(nested.from.empty()) << "a compound's FROM lists are its blocks'";
    }
    for (const sql::SelectStatement* block : blocks) {
      EXPECT_FALSE(block->items.empty());
      for (const sql::SelectItem& select_item : block->items) {
        EXPECT_FALSE(select_item.alias.has_value()) << "the column's own name is its output name";
      }
      ASSERT_EQ(block->from.size(), 1U);
      EXPECT_NE(block->from.front().table(), nullptr) << "the block reads the table, never a path";
    }
  }
  EXPECT_GE(checked, 100) << "checked " << checked << " nested queries";
  EXPECT_GT(compounds, 10) << "compounds: " << compounds;
}

// A join that fails fails before the first draw from the first stream, so its query falls back
// to the query the tables give without refs. At target 100 no join fails; at target 0 partial
// join feature sets make some fail: without kTableAlias, a join from dims read by its glob path
// (only an alias names it, ADR 0022 rule 1), or from slots read by a path that names another
// table. A subquery uses the refs without joining (UsesRefs), and the join features are no part
// of what it needs, so it is skipped here as a join is.
TEST(QueryGenerator, FailedJoinsFallBackToTheQueriesWithoutRefs) {
  const FeatureSet base = kSupportedFeatures.Minus(kJoinFeatures);
  for (const FeatureSet& join : {FeatureSet{Feature::kCommaJoin, Feature::kJoinOn},
                                 FeatureSet{Feature::kCommaJoin, Feature::kQualifiedName}}) {
    SCOPED_TRACE(join.Names());
    const GeneratorOptions options{.supported = Union(base, join), .target_percent = 0};
    const auto with_refs = MakeOver(JoinTables(), 47, options);
    const auto without = MakeOver(WithoutRefs(JoinTables()), 47, options);
    int joins = 0;
    int dims_by_path = 0;  // 60% of them come from a join that failed
    // Standalone window cases share the sample budget; retain the existing coverage floors
    // with more independent samples of the rare failed-join/path combination.
    for (uint64_t i = 0; i < 10000; ++i) {
      const auto q = with_refs.Generate(i);
      if (UsesRefs(q)) {
        joins += Joins(q) ? 1 : 0;
        continue;
      }
      dims_by_path += q.table == "dims" && q.features.Has(Feature::kTablePath) ? 1 : 0;
      const auto plain = without.Generate(i);
      EXPECT_EQ(q.sql, plain.sql) << i;
      EXPECT_EQ(q.features, plain.features) << i;
    }
    EXPECT_GT(joins, 660);
    EXPECT_GT(dims_by_path, 30);
  }
}

bool SameName(std::string_view a, std::string_view b) {
  return plan::AsciiLower(a) == plan::AsciiLower(b);
}

bool HasColumn(const GenTable& t, std::string_view name) {
  return std::ranges::any_of(t.columns, [&](const GenColumn& c) { return SameName(c.name, name); });
}

// The name of a FROM '<path>' item without an alias (ADR 0022 rule 1): its file name up to the
// first dot, leading dots skipped, or the whole path when it has a glob character.
std::string PathBindingName(std::string_view path) {
  if (path.find_first_of("*?[") != std::string_view::npos) {
    return std::string(path);
  }
  std::string_view file = path.substr(path.find_last_of('/') + 1);
  file.remove_prefix(std::min(file.find_first_not_of('.'), file.size()));
  return std::string(file.substr(0, file.find('.')));
}

// Calls `f` on every node of an expression tree, parents first.
template <class F>
void ForEachNode(const sql::Expr& e, const F& f) {
  f(e);
  std::visit(
      [&f](const auto& node) {
        using Node = std::remove_cvref_t<decltype(node)>;
        if constexpr (std::is_same_v<Node, sql::WindowCall>) {
          for (const sql::Expr* child : sql::WindowOperands(node)) {
            ForEachNode(*child, f);
          }
        } else if constexpr (std::is_same_v<Node, sql::AggregateCall>) {
          if (node.arg.has_value()) {
            ForEachNode(**node.arg, f);
          }
        } else if constexpr (std::is_same_v<Node, sql::SubqueryExpr>) {
          // Its operand belongs to this block; the refs inside node.query resolve in the block's
          // own scope, so a walk that enters it would look them up against the wrong FROM list.
          if (node.operand.has_value()) {
            ForEachNode(**node.operand, f);
          }
        } else if constexpr (std::is_same_v<Node, sql::UnaryExpr> ||
                             std::is_same_v<Node, sql::CastExpr> ||
                             std::is_same_v<Node, sql::IsNullExpr>) {
          ForEachNode(*node.operand, f);
        } else if constexpr (std::is_same_v<Node, sql::BinaryExpr> ||
                             std::is_same_v<Node, sql::DistinctFromExpr>) {
          ForEachNode(*node.left, f);
          ForEachNode(*node.right, f);
        } else if constexpr (std::is_same_v<Node, sql::LikeExpr>) {
          ForEachNode(*node.operand, f);
          ForEachNode(*node.pattern, f);
        } else if constexpr (std::is_same_v<Node, sql::InExpr>) {
          ForEachNode(*node.operand, f);
          for (const sql::Expr& value : node.list) {
            ForEachNode(value, f);
          }
        } else if constexpr (std::is_same_v<Node, sql::BetweenExpr>) {
          ForEachNode(*node.operand, f);
          ForEachNode(*node.low, f);
          ForEachNode(*node.high, f);
        } else if constexpr (std::is_same_v<Node, sql::FunctionCall>) {
          for (const sql::Expr& arg : node.args) {
            ForEachNode(arg, f);
          }
        } else if constexpr (std::is_same_v<Node, sql::CaseExpr>) {
          if (node.operand.has_value()) {
            ForEachNode(**node.operand, f);
          }
          for (const sql::CaseBranch& branch : node.branches) {
            ForEachNode(*branch.when, f);
            ForEachNode(*branch.then, f);
          }
          if (node.otherwise.has_value()) {
            ForEachNode(**node.otherwise, f);
          }
        } else if constexpr (std::is_same_v<Node, sql::ExtractExpr>) {
          ForEachNode(*node.source, f);
        }
      },
      static_cast<const sql::ExprNode&>(e));
}

const sql::ColumnRef* AsColumn(const sql::Expr& e) {
  return std::get_if<sql::ColumnRef>(&static_cast<const sql::ExprNode&>(e));
}

// A ref of JoinTables() that joins can follow.
struct JoinRef {
  std::string child;
  std::vector<std::string> columns;
  std::string parent;
  std::vector<std::string> ref_columns;
};

std::vector<JoinRef> UsableJoinRefs() {
  return {
      {.child = "facts", .columns = {"f_dim"}, .parent = "dims", .ref_columns = {"d_id"}},
      {.child = "facts", .columns = {"f_alt"}, .parent = "dims", .ref_columns = {"d_id"}},
      {.child = "facts", .columns = {"f_code"}, .parent = "codes", .ref_columns = {"c_code"}},
      {.child = "facts",
       .columns = {"f_dim", "f_day"},
       .parent = "slots",
       .ref_columns = {"s_dim", "s_day"}},
      {.child = "facts", .columns = {"f_amount"}, .parent = "dims", .ref_columns = {"d_amount"}},
      {.child = "dims", .columns = {"d_parent"}, .parent = "dims", .ref_columns = {"d_id"}},
  };
}

// What the join queries of a run covered (CheckJoin).
struct JoinCoverage {
  int queries = 0;
  int three_tables = 0;
  int comma = 0;
  int cross = 0;
  int join = 0;
  int inner = 0;
  int alias_with_as = 0;
  int alias_without_as = 0;
  int path = 0;
  int path_qualifier = 0;
  int dotted_path_name = 0;
  int repeated_table = 0;
  int facts_twice = 0;
  int two_column_key = 0;
  int decimal_key = 0;
  int empty_table = 0;
  int sibling_on = 0;
  int closing_edge = 0;
  int on_condition = 0;
  int unconnected_start = 0;
  int star_without_limit = 0;
  int decimal_comparison = 0;
  int left = 0;                // a LEFT JOIN item
  int left_outer = 0;          // spelled LEFT OUTER JOIN
  int left_three_item = 0;     // a LEFT JOIN in a FROM list of three items
  int left_extra_on = 0;       // its ON holds a conjunct beyond the keys
  int left_sibling_group = 0;  // a comma sibling before its join group (its ON may not read one)
  int left_cross_group = 0;    // a CROSS JOIN inside its left input
  int full = 0;                // of the LEFT JOIN items, FULL JOIN ones (ADR 0037's OJ3)
  int crossed = 0;             // a third item no key joins (ADR 0040)
  int unkeyed_outer = 0;       // a LEFT or FULL JOIN without an equality key (ADR 0040's OJ4c)
  int full_outer = 0;          // spelled FULL OUTER JOIN
  int full_three_item = 0;     // a FULL JOIN in a FROM list of three items
  int null_equal = 0;          // keys of IS NOT DISTINCT FROM (ADR 0037's OJ5b)
};

// Checks a generated join over JoinTables() against the algorithm, on its AST: 2 or 3 inner FROM
// items of distinct names (ADR 0022 rule 1); every column reference names one item that has the
// column (no ambiguous or hidden names, every reference qualified next to slots, whose skipped
// columns are unknown); an ON reads only its own and earlier items (rule 10); the top-level
// equalities of refs' keys in WHERE and ON connect every item, and never compare columns a join
// cannot (DOUBLE, 48 DECIMAL digits, INTEGER to VARCHAR); SELECT * has a LIMIT unless the bound
// is at most 50; no column typed through clickbench next to a path item (D2); facts stands twice
// only through the empty codes (bound 0); and the features match the AST.
void CheckJoin(const GeneratedQuery& q, const std::vector<GenTable>& tables, JoinCoverage& cov) {
  SCOPED_TRACE(q.sql);
  const auto parsed = sql::Parse(q.sql);
  ASSERT_TRUE(parsed.has_value()) << parsed.error().message;
  const sql::SelectStatement& stmt = *parsed;
  ASSERT_GE(stmt.from.size(), 2U);
  ASSERT_LE(stmt.from.size(), 3U);
  ++cov.queries;
  cov.three_tables += stmt.from.size() == 3 ? 1 : 0;
  struct Item {
    const GenTable* table = nullptr;
    std::string name;
    bool path = false;
    bool aliased = false;
  };
  std::vector<Item> items;
  bool comma = false;
  bool join_on = false;
  bool left = false;  // a LEFT JOIN, or a FULL JOIN, which the walk promotes alike
  bool full = false;
  std::size_t left_item = std::string::npos;  // the FROM position of the LEFT JOIN, if any
  for (const sql::FromItem& item : stmt.from) {
    ASSERT_NE(item.table(), nullptr) << "a derived table";
    const sql::TableRef& ref = *item.table();
    const bool path = ref.kind == sql::TableRef::Kind::kPath;
    const auto table = std::ranges::find_if(tables, [&](const GenTable& t) {
      return path ? t.path == ref.name : SameName(t.name, ref.name);
    });
    ASSERT_NE(table, tables.end()) << ref.name;
    std::string name = item.alias.value_or(path ? PathBindingName(ref.name) : ref.name);
    for (const Item& other : items) {
      EXPECT_FALSE(SameName(other.name, name)) << "two FROM items named " << name;
      cov.repeated_table += other.table == &*table ? 1 : 0;
    }
    comma = comma || item.connector == sql::Connector::kComma ||
            item.connector == sql::Connector::kCross;
    join_on = join_on || item.connector == sql::Connector::kInner;
    if (item.connector == sql::Connector::kLeft || item.connector == sql::Connector::kFull) {
      EXPECT_FALSE(left) << "two outer joins: the walk promotes at most the item it added last";
      left = true;
      full = item.connector == sql::Connector::kFull;
      left_item = items.size();
      const std::string connector = plan::AsciiLower(
          std::string_view(q.sql).substr(item.connector_span.offset, item.connector_span.length));
      if (full) {
        ++cov.full;
        cov.full_three_item += stmt.from.size() == 3 ? 1 : 0;
        cov.full_outer += connector.contains("outer") ? 1 : 0;
      } else {
        ++cov.left;
        cov.left_three_item += stmt.from.size() == 3 ? 1 : 0;
        cov.left_outer += connector.contains("outer") ? 1 : 0;
      }
    }
    cov.comma += item.connector == sql::Connector::kComma ? 1 : 0;
    cov.cross += item.connector == sql::Connector::kCross ? 1 : 0;
    if (item.connector == sql::Connector::kInner) {
      ++cov.join;
      const std::string connector = plan::AsciiLower(
          std::string_view(q.sql).substr(item.connector_span.offset, item.connector_span.length));
      cov.inner += connector.starts_with("inner") ? 1 : 0;
    }
    if (item.alias.has_value()) {
      const std::string alias = plan::AsciiLower(
          std::string_view(q.sql).substr(item.alias_span.offset, item.alias_span.length));
      (alias.starts_with("as") ? cov.alias_with_as : cov.alias_without_as) += 1;
    }
    cov.path += path ? 1 : 0;
    cov.dotted_path_name += path && !item.alias.has_value() && table->name == "codes" ? 1 : 0;
    cov.empty_table += table->rows == 0 ? 1 : 0;
    items.push_back(Item{.table = &*table,
                         .name = std::move(name),
                         .path = path,
                         .aliased = item.alias.has_value()});
  }
  const auto count_of = [&](std::string_view table) {
    return std::ranges::count_if(items, [&](const Item& i) { return i.table->name == table; });
  };
  const bool slots = count_of("slots") > 0;
  const bool any_path = std::ranges::any_of(items, [](const Item& i) { return i.path; });
  if (count_of("facts") > 1) {
    ++cov.facts_twice;
    // A FULL JOIN pads each row of its right input once, though the inner join yields none.
    EXPECT_EQ(q.row_bound, full ? items[left_item].table->rows : 0)
        << "facts twice, not through the empty codes";
  }
  // The item a column reference names, or npos (a select alias, or a broken reference).
  constexpr std::size_t kNone = std::string::npos;
  const auto item_of = [&](const sql::ColumnRef& c) {
    std::vector<std::size_t> found;
    for (std::size_t k = 0; k < items.size(); ++k) {
      if (c.qualifier.empty() ? HasColumn(*items[k].table, c.name)
                              : SameName(items[k].name, c.qualifier)) {
        found.push_back(k);
      }
    }
    return found.size() == 1 ? found.front() : kNone;
  };
  bool qualified = false;
  const auto check_columns = [&](const sql::Expr& e, std::size_t scope) {
    ForEachNode(e, [&](const sql::Expr& node) {
      const sql::ColumnRef* c = AsColumn(node);
      if (c == nullptr) {
        return;
      }
      // The select list's own aliases, and those of SQ5b's correlated value item and of SQ8a's
      // correlated EXISTS mark item.
      static const std::regex select_alias("a[1-3]|cv|cm");
      if (c->qualifier.empty() && std::ranges::none_of(items, [&](const Item& i) {
            return HasColumn(*i.table, c->name);
          })) {
        EXPECT_TRUE(std::regex_match(c->name, select_alias)) << c->name << ": no such column";
        return;
      }
      const std::size_t k = item_of(*c);
      ASSERT_NE(k, kNone) << c->qualifier << "." << c->name << ": ambiguous or no such item";
      EXPECT_TRUE(HasColumn(*items[k].table, c->name))
          << c->qualifier << "." << c->name << ": a name the item does not have";
      EXPECT_LE(k, scope) << c->name << ": an ON reads a later FROM item";
      EXPECT_TRUE(!slots || !c->qualifier.empty()) << c->name << ": unqualified next to slots";
      EXPECT_FALSE(any_path && SameName(c->name, "EventDate")) << "clickbench typing (D2)";
      qualified = qualified || !c->qualifier.empty();
      cov.path_qualifier += !c->qualifier.empty() && items[k].path && !items[k].aliased ? 1 : 0;
    });
  };
  // Equalities of a usable ref's key columns between two items: (child item, parent item, ref,
  // key column).
  const std::vector<JoinRef> refs = UsableJoinRefs();
  std::vector<std::array<std::size_t, 4>> halves;
  // A key's IS NOT DISTINCT FROM (ADR 0037's OJ5b): every key of the join is one, or none is.
  int null_equal_halves = 0;
  int equal_halves = 0;
  const auto key_half = [&](const sql::Expr& e) {
    const auto* eq = std::get_if<sql::BinaryExpr>(&static_cast<const sql::ExprNode&>(e));
    const auto* not_distinct =
        std::get_if<sql::DistinctFromExpr>(&static_cast<const sql::ExprNode&>(e));
    if (not_distinct != nullptr && !not_distinct->negated) {
      not_distinct = nullptr;
    }
    if ((eq == nullptr || eq->op != sql::BinaryOp::kEq) && not_distinct == nullptr) {
      return false;
    }
    const sql::ColumnRef* l = AsColumn(eq != nullptr ? *eq->left : *not_distinct->left);
    const sql::ColumnRef* r = AsColumn(eq != nullptr ? *eq->right : *not_distinct->right);
    if (l == nullptr || r == nullptr) {
      return false;
    }
    const std::size_t li = item_of(*l);
    const std::size_t ri = item_of(*r);
    if (li == kNone || ri == kNone || li == ri) {
      return false;
    }
    bool found = false;
    for (std::size_t n = 0; n < refs.size(); ++n) {
      for (std::size_t k = 0; k < refs[n].columns.size(); ++k) {
        const auto matches = [&](std::size_t ci, const sql::ColumnRef& cc, std::size_t pi,
                                 const sql::ColumnRef& pc) {
          return items[ci].table->name == refs[n].child && SameName(cc.name, refs[n].columns[k]) &&
                 items[pi].table->name == refs[n].parent &&
                 SameName(pc.name, refs[n].ref_columns[k]);
        };
        if (matches(li, *l, ri, *r)) {
          halves.push_back({li, ri, n, k});
          found = true;
        } else if (matches(ri, *r, li, *l)) {
          halves.push_back({ri, li, n, k});
          found = true;
        }
      }
    }
    if (found) {
      (not_distinct != nullptr ? null_equal_halves : equal_halves) += 1;
    }
    return found;
  };
  for (const sql::SelectItem& item : stmt.items) {
    if (const sql::SelectExpr* expr = item.expr()) {
      check_columns(*expr, kNone);
    }
  }
  bool condition = false;  // a WHERE or ON conjunct that is no key
  // A FULL JOIN's left input: the items from its group's start up to it, which nothing that joins
  // them may stand above (ADR 0022's OJ3 update).
  std::size_t full_group = 0;
  for (std::size_t g = 1; full && g < left_item; ++g) {
    full_group = stmt.from[g].connector == sql::Connector::kComma ? g : full_group;
  }
  const auto in_full_left = [&](std::size_t item) {
    return full && item >= full_group && item < left_item;
  };
  for (std::size_t k = 0; k < stmt.from.size(); ++k) {
    // Rule 10: the items up to this one; those before the last comma are earlier comma siblings.
    std::size_t group = 0;
    for (std::size_t g = 1; g <= k; ++g) {
      group = stmt.from[g].connector == sql::Connector::kComma ? g : group;
    }
    bool sibling = false;
    bool extra = false;
    for (const sql::Expr& conjunct : stmt.from[k].on) {
      check_columns(conjunct, k);
      ForEachNode(conjunct, [&](const sql::Expr& node) {
        if (const sql::ColumnRef* c = AsColumn(node)) {
          sibling = sibling || item_of(*c) < group;
        }
      });
      extra = !key_half(conjunct) || extra;
    }
    EXPECT_FALSE(in_full_left(k) && sibling)
        << "an inner ON inside a FULL JOIN's left input reads a FROM item before its group";
    cov.sibling_on += sibling ? 1 : 0;
    cov.on_condition += extra ? 1 : 0;
    condition = condition || extra;
    if (k != left_item) {
      continue;
    }
    // A LEFT JOIN's ON sees its own two inputs only, so never an earlier comma sibling: DuckDB
    // refuses one with "Non-inner join on correlated columns not supported".
    EXPECT_FALSE(sibling) << "a LEFT JOIN's ON reads a FROM item before its join group";
    cov.left_extra_on += extra ? 1 : 0;
    cov.left_sibling_group += group > 0 ? 1 : 0;
    cov.left_cross_group +=
        std::ranges::any_of(
            std::views::iota(group + 1, k),
            [&](std::size_t g) { return stmt.from[g].connector == sql::Connector::kCross; })
            ? 1
            : 0;
  }
  for (const sql::Expr& conjunct : stmt.where) {
    check_columns(conjunct, kNone);
    const bool key = key_half(conjunct);
    condition = !key || condition;
    // A condition there is answered above the FULL JOIN; a key between two of its items would
    // leave them no key below it.
    const auto* eq = std::get_if<sql::BinaryExpr>(&static_cast<const sql::ExprNode&>(conjunct));
    const sql::ColumnRef* l =
        eq != nullptr && eq->op == sql::BinaryOp::kEq ? AsColumn(*eq->left) : nullptr;
    const sql::ColumnRef* r = l != nullptr ? AsColumn(*eq->right) : nullptr;
    EXPECT_FALSE(key && r != nullptr && item_of(*l) != item_of(*r) && in_full_left(item_of(*l)) &&
                 in_full_left(item_of(*r)))
        << "a WHERE key between two items of a FULL JOIN's left input";
  }
  for (const auto& e : stmt.group_by) {
    check_columns(e, kNone);
  }
  for (const sql::Expr* e : sql::GroupingExprs(stmt.grouping)) {
    check_columns(*e, kNone);
  }
  for (const sql::Expr& e : stmt.having) {
    check_columns(e, kNone);
  }
  for (const sql::OrderItem& item : stmt.order_by) {
    check_columns(item.expr, kNone);
  }
  // Edges: every key column of a ref equal between the same two items. They connect every item.
  std::vector<std::size_t> component(items.size());
  std::ranges::iota(component, std::size_t{0});
  const auto root = [&](std::size_t k) {
    while (component[k] != k) {
      k = component[k];
    }
    return k;
  };
  std::size_t edges = 0;
  bool first_two = false;
  std::vector<int64_t> bounds;
  std::vector<int64_t> left_bounds;
  std::vector<int64_t> full_bounds;
  for (std::size_t n = 0; n < refs.size(); ++n) {
    for (std::size_t ci = 0; ci < items.size(); ++ci) {
      for (std::size_t pi = 0; pi < items.size(); ++pi) {
        const bool all = std::ranges::all_of(
            std::views::iota(std::size_t{0}, refs[n].columns.size()), [&](std::size_t k) {
              return std::ranges::contains(halves, std::array<std::size_t, 4>{ci, pi, n, k});
            });
        if (ci == pi || !all) {
          continue;
        }
        ++edges;
        component[root(ci)] = root(pi);
        first_two = first_two || (std::min(ci, pi) == 0 && std::max(ci, pi) == 1);
        cov.two_column_key += refs[n].columns.size() == 2 ? 1 : 0;
        cov.decimal_key += refs[n].columns.front() == "f_amount" ? 1 : 0;
        const GenTable& child = *items[ci].table;
        const auto ref = std::ranges::find_if(child.refs, [&](const GenRef& r) {
          return r.table == refs[n].parent && r.columns == refs[n].columns;
        });
        if (ref != child.refs.end()) {
          // NULL-equal keys also pair the two sides' rows with a NULL in the key.
          const int64_t null_pairs = null_equal_halves > 0
                                         ? (child.rows - ref->stats.non_null) *
                                               (items[pi].table->rows - ref->ref_stats.non_null)
                                         : 0;
          const int64_t matched = JoinRowBound(ref->stats, ref->ref_stats) + null_pairs;
          bounds.push_back(matched);
          // The same edge read as `items[0] LEFT JOIN items[1]`: the walk promotes the item it
          // added last, so the left input is the item at FROM position 0 and the padding is by
          // the other item's own key.
          if (std::min(ci, pi) == 0 && std::max(ci, pi) == 1) {
            const GenKeyStats& right = pi == 1 ? ref->ref_stats : ref->stats;
            left_bounds.push_back(
                LeftJoinRowBound(matched, items[0].table->rows, right.max_multiplicity));
            full_bounds.push_back(FullJoinRowBound(matched, items[0].table->rows,
                                                   right.max_multiplicity, items[1].table->rows));
          }
        }
      }
    }
  }
  // Every item is connected by keys, but for a cross product's (ADR 0040): then the keys connect
  // two items, and the third, anywhere in FROM, is joined by none.
  std::vector<std::size_t> roots;
  for (std::size_t k = 0; k < items.size(); ++k) {
    if (!std::ranges::contains(roots, root(k))) {
      roots.push_back(root(k));
    }
  }
  // A keyless LEFT or FULL JOIN (ADR 0040's OJ4c) writes its keys as inequalities, so its item is
  // one no key joins, the others keyed; a cross product is a keyed pair and one unkeyed item, and
  // takes no outer join.
  const bool unkeyed_outer = left && q.features.Has(Feature::kCrossJoin);
  if (unkeyed_outer) {
    ++cov.unkeyed_outer;
    // The item no key reaches is the outer join's right item, and every other item is keyed to
    // the first: a cross product never takes an outer join, whose bound does not count a product.
    const std::size_t keyed = left_item == 0 ? 1 : 0;
    for (std::size_t k = 0; k < items.size(); ++k) {
      if (k != left_item) {
        EXPECT_EQ(root(k), root(keyed)) << "FROM item " << k << " is not keyed to the others";
      }
    }
    EXPECT_EQ(roots.size(), 2U) << "the outer join's right item is joined by no key";
  } else if (q.features.Has(Feature::kCrossJoin)) {
    ++cov.crossed;
    EXPECT_EQ(items.size(), 3U);
    EXPECT_EQ(roots.size(), 2U) << "a cross product of a keyed pair and one item";
  } else {
    EXPECT_EQ(roots.size(), 1U) << "a FROM item is not connected by keys";
  }
  if (null_equal_halves > 0) {
    ++cov.null_equal;
    EXPECT_EQ(equal_halves, 0) << "every key NULL-equal, or none";
    EXPECT_FALSE(left || q.features.Has(Feature::kCrossJoin))
        << "NULL-equal keys only in an inner join that crosses nothing";
  }
  EXPECT_TRUE(null_equal_halves == 0 || q.features.Has(Feature::kNullEqualKeys));
  cov.closing_edge += edges > items.size() - 1 ? 1 : 0;
  cov.unconnected_start += first_two ? 0 : 1;
  EXPECT_LE(q.row_bound, 10'000);
  if (items.size() == 2 && unkeyed_outer) {
    // Every left row with every right row, or padded once; a FULL JOIN every right row once more.
    const int64_t left_rows = items[0].table->rows;
    const int64_t right_rows = items[1].table->rows;
    EXPECT_EQ(q.row_bound,
              (left_rows * std::max<int64_t>(1, right_rows)) + (full ? right_rows : 0));
  } else if (items.size() == 2) {
    const std::vector<int64_t>* expected = &bounds;
    if (full) {
      expected = &full_bounds;
    } else if (left) {
      expected = &left_bounds;
    }
    EXPECT_TRUE(std::ranges::contains(*expected, q.row_bound)) << "bound " << q.row_bound;
  }
  // Comparisons of two columns never mix what DuckDB compares otherwise: no DOUBLE key, no
  // common DECIMAL type beyond 38 digits (D13: f_wide against d_fine, d_amount, f_amount or
  // s_hours), no INTEGER against VARCHAR.
  const auto comparisons = [&](const sql::Expr& e) {
    ForEachNode(e, [&](const sql::Expr& node) {
      const auto* b = std::get_if<sql::BinaryExpr>(&static_cast<const sql::ExprNode&>(node));
      if (b == nullptr || b->op < sql::BinaryOp::kEq || b->op > sql::BinaryOp::kGe) {
        return;
      }
      const sql::ColumnRef* l = AsColumn(*b->left);
      const sql::ColumnRef* r = AsColumn(*b->right);
      if (l == nullptr || r == nullptr) {
        return;
      }
      const auto pair = [&](std::string_view x, std::string_view y) {
        return (SameName(l->name, x) && SameName(r->name, y)) ||
               (SameName(l->name, y) && SameName(r->name, x));
      };
      EXPECT_FALSE(pair("f_ratio", "d_ratio") && b->op == sql::BinaryOp::kEq);
      EXPECT_FALSE(pair("f_wide", "d_fine") || pair("f_wide", "d_amount") ||
                   pair("f_wide", "f_amount") || pair("f_wide", "s_hours"));
      EXPECT_FALSE(pair("f_id", "c_code"));
      cov.decimal_comparison += pair("d_fine", "f_amount") ? 1 : 0;
    });
  };
  for (const sql::SelectItem& item : stmt.items) {
    if (const sql::SelectExpr* expr = item.expr()) {
      comparisons(*expr);
    }
  }
  for (const sql::FromItem& item : stmt.from) {
    for (const sql::Expr& conjunct : item.on) {
      comparisons(conjunct);
    }
  }
  for (const sql::Expr& conjunct : stmt.where) {
    comparisons(conjunct);
  }
  if (std::ranges::any_of(stmt.items, [](const sql::SelectItem& item) { return item.star(); })) {
    EXPECT_TRUE(stmt.limit.has_value() || q.row_bound <= 50) << "bound " << q.row_bound;
    cov.star_without_limit += stmt.limit.has_value() ? 0 : 1;
    EXPECT_FALSE(any_path && std::ranges::any_of(items,
                                                 [](const Item& i) {
                                                   return std::ranges::any_of(
                                                       i.table->columns, [](const GenColumn& c) {
                                                         return c.via_override;
                                                       });
                                                 }))
        << "SELECT * reads a column typed through clickbench next to a path (D2)";
  }
  EXPECT_EQ(q.features.Has(Feature::kCommaJoin), comma);
  EXPECT_EQ(q.features.Has(Feature::kJoinOn), join_on);
  EXPECT_EQ(q.features.Has(Feature::kTableAlias),
            std::ranges::any_of(items, [](const Item& i) { return i.aliased; }));
  EXPECT_EQ(q.features.Has(Feature::kQualifiedName),
            qualified || q.features.Has(Feature::kCorrelatedExists) ||
                q.features.Has(Feature::kCorrelatedIn) ||
                q.features.Has(Feature::kCorrelatedAggregate) ||
                q.features.Has(Feature::kCorrelatedEmptyValue) ||
                q.features.Has(Feature::kCorrelatedConditionValue) ||
                q.features.Has(Feature::kCorrelatedItemValue) ||
                q.features.Has(Feature::kCorrelatedExistsMark));
  EXPECT_EQ(q.features.Has(Feature::kTablePath), any_path);
  // A subquery's block always names its one table, so it records kTableName even where every FROM
  // item is read by a path; a correlated block also qualifies both ends of its key, so it records
  // kQualifiedName where the FROM list alone would not (ForEachNode does not descend into a
  // block, so `qualified` cannot see it).
  const bool subquery = HasSubquery(q);
  EXPECT_EQ(q.features.Has(Feature::kTableName),
            subquery || std::ranges::any_of(items, [](const Item& i) { return !i.path; }));
  EXPECT_EQ(q.features.Has(Feature::kLeftJoin), left && !full);
  EXPECT_EQ(q.features.Has(Feature::kFullJoin), full);
  EXPECT_TRUE(!condition || q.features.Has(Feature::kWhere)) << "a condition beyond the keys";
  EXPECT_TRUE(std::ranges::any_of(items, [&](const Item& i) { return i.table->name == q.table; }));
}

TEST(QueryGenerator, JoinQueriesFollowTheRefs) {
  const std::vector<GenTable> tables = JoinTables();
  const auto gen = MakeOver(tables, 31, {.supported = kSupportedFeatures, .target_percent = 100});
  JoinCoverage cov;
  for (uint64_t i = 0; cov.queries < 4000 && i < 20'000; ++i) {
    const auto q = gen.Generate(i);
    if (Joins(q)) {
      CheckJoin(q, tables, cov);
    }
  }
  EXPECT_EQ(cov.queries, 4000);
  EXPECT_GT(cov.three_tables, 0);
  EXPECT_GT(cov.comma, 0);
  EXPECT_GT(cov.cross, 0);
  EXPECT_GT(cov.join, 0);
  EXPECT_GT(cov.inner, 0);
  EXPECT_GT(cov.alias_with_as, 0);
  EXPECT_GT(cov.alias_without_as, 0);
  EXPECT_GT(cov.path, 0);
  EXPECT_GT(cov.path_qualifier, 0);
  EXPECT_GT(cov.dotted_path_name, 0) << "codes by its path without an alias (rule 1)";
  EXPECT_GT(cov.repeated_table, 0) << "self-joins and dims in two roles";
  EXPECT_GT(cov.facts_twice, 0) << "through the empty codes";
  EXPECT_GT(cov.two_column_key, 0);
  EXPECT_GT(cov.decimal_key, 0);
  EXPECT_GT(cov.empty_table, 0);
  EXPECT_GT(cov.sibling_on, 0) << "an ON that reads an earlier comma sibling";
  EXPECT_GT(cov.closing_edge, 0);
  EXPECT_GT(cov.on_condition, 0) << "an ON condition beyond the keys";
  EXPECT_GT(cov.unconnected_start, 0) << "the first two FROM items share no key";
  EXPECT_GT(cov.star_without_limit, 0);
  EXPECT_GT(cov.decimal_comparison, 0) << "DECIMAL columns of two items compared";
  EXPECT_GT(cov.left, 0) << "a LEFT JOIN";
  EXPECT_GT(cov.left_outer, 0) << "spelled LEFT OUTER JOIN";
  EXPECT_GT(cov.left_three_item, 0) << "a LEFT JOIN among three FROM items";
  EXPECT_GT(cov.left_extra_on, 0) << "a LEFT JOIN's ON beyond its keys";
  EXPECT_GT(cov.left_sibling_group, 0) << "a comma sibling before a LEFT JOIN's group";
  EXPECT_GT(cov.left_cross_group, 0) << "a CROSS JOIN inside a LEFT JOIN's left input";
  EXPECT_GT(cov.full, 0) << "a FULL JOIN";
  EXPECT_GT(cov.crossed, 0) << "a cross product";
  EXPECT_GT(cov.unkeyed_outer, 0) << "a LEFT or FULL JOIN without an equality key";
  EXPECT_GT(cov.null_equal, 0) << "keys of IS NOT DISTINCT FROM";
  EXPECT_GT(cov.full_outer, 0) << "spelled FULL OUTER JOIN";
  EXPECT_GT(cov.full_three_item, 0) << "a FULL JOIN among three FROM items";
}

// Join features declared one by one: a join uses only the declared ones, so the walk takes no
// step that needs an alias (a table twice, a path that names another table) or a qualifier (a key
// column's name in two items, a table with columns the generator skips), and other columns of a
// name two items have are not referenced; supported queries join.
// The Feature a generated aggregate records, so a block's call and the query's feature set can be
// checked against each other: COUNT(*) and COUNT(column) are different aggregates and different
// features, and recording one for the other is exactly the leak this id must not ship.
Feature AggFeatureOf(sql::AggKind kind) {
  switch (kind) {
    case sql::AggKind::kCountStar:
      return Feature::kCountStar;
    case sql::AggKind::kCount:
      return Feature::kCountColumn;
    case sql::AggKind::kSum:
      return Feature::kSum;
    case sql::AggKind::kAvg:
      return Feature::kAvg;
    case sql::AggKind::kMin:
      return Feature::kMin;
    case sql::AggKind::kMax:
      return Feature::kMax;
    case sql::AggKind::kStddevSamp:
    case sql::AggKind::kStddev:
    case sql::AggKind::kStddevPop:
    case sql::AggKind::kVarSamp:
    case sql::AggKind::kVariance:
    case sql::AggKind::kVarPop:
      return Feature::kVariance;
  }
  return Feature::kCountStar;
}

struct SubqueryCoverage {
  int queries = 0;
  int in_form = 0;
  int not_in = 0;
  int prefix_not = 0;
  int scalar = 0;
  int count_star = 0;
  int min_max = 0;
  int block_first = 0;       // (SELECT ...) <op> probe
  int introduced_where = 0;  // the subquery is the query's only WHERE conjunct
  int joined = 0;            // beside a join
  int qualified_probe = 0;
};

// Every SubqueryExpr of a statement, those inside another block included. ForEachNode stops at a
// block's edge on purpose, since the names inside resolve in that block's own scope -- but
// invisible is exactly what must not happen here: a reference from an inner block to an outer
// table is a correlated subquery, which DuckDB answers and the binder refuses with exit code 4
// even after roadmap PR J5 (ADR 0022 rule 9 defers correlation to ADR 0023). Generating one would
// be green today and a hard failure of diff.star the day J5 declares the features.
void DeepSubqueries(const sql::SelectStatement& stmt, std::vector<const sql::SubqueryExpr*>& out);

void DeepSubqueries(const sql::Expr& e, std::vector<const sql::SubqueryExpr*>& out) {
  ForEachNode(e, [&out](const sql::Expr& node) {
    if (const auto* s = std::get_if<sql::SubqueryExpr>(&node)) {
      out.push_back(s);
      DeepSubqueries(*s->query, out);
    }
  });
}

void DeepSubqueries(const sql::SelectStatement& stmt, std::vector<const sql::SubqueryExpr*>& out) {
  static_assert(sql::kSelectStatementFields == 21, "revisit this walk");
  static_assert(sql::kSelectItemKinds == 2, "revisit this walk");
  for (const auto& window : stmt.windows) {
    for (const sql::Expr* expr : sql::WindowOperands(window.specification)) {
      DeepSubqueries(*expr, out);
    }
  }
  for (const sql::CommonTableExpr& cte : stmt.with) {
    DeepSubqueries(*cte.query, out);
  }
  for (const sql::SelectItem& item : stmt.items) {
    if (const sql::SelectExpr* expr = item.expr()) {
      DeepSubqueries(*expr, out);
    }
  }
  for (const sql::FromItem& item : stmt.from) {
    if (const auto* derived = std::get_if<sql::DerivedTable>(&item.source)) {
      DeepSubqueries(*derived->query, out);
    }
    for (const sql::Expr& conjunct : item.on) {
      DeepSubqueries(conjunct, out);
    }
  }
  for (const sql::Expr& conjunct : stmt.where) {
    DeepSubqueries(conjunct, out);
  }
  for (const sql::Expr& e : stmt.group_by) {
    DeepSubqueries(e, out);
  }
  for (const sql::Expr* e : sql::GroupingExprs(stmt.grouping)) {
    DeepSubqueries(*e, out);
  }
  for (const sql::Expr& conjunct : stmt.having) {
    DeepSubqueries(conjunct, out);
  }
  for (const sql::OrderItem& item : stmt.order_by) {
    DeepSubqueries(item.expr, out);
  }
  // A compound's blocks (ADR 0036): its own block fields above are empty.
  for (const sql::SetBranch& branch : stmt.set_operation) {
    DeepSubqueries(*branch.query, out);
  }
}

// Checks a generated subquery against the algorithm, on its AST (ADR 0022's T2b): exactly one per
// statement, a top-level conjunct of WHERE, over a probe one FROM item has, with a block that
// names one table, selects one column of it or an aggregate, holds no clause of its own, and whose
// every column reference is unqualified -- which together are what keep it uncorrelated.
void CheckSubquery(const GeneratedQuery& q, const std::vector<GenTable>& tables,
                   SubqueryCoverage& cov) {
  SCOPED_TRACE(q.sql);
  const auto parsed = sql::Parse(q.sql);
  ASSERT_TRUE(parsed.has_value()) << parsed.error().message;
  const sql::SelectStatement& stmt = *parsed;

  std::vector<const sql::SubqueryExpr*> all;
  DeepSubqueries(stmt, all);
  ASSERT_EQ(all.size(), 1U) << "one subquery per query, and never one inside another's block";
  const sql::SubqueryExpr& sub = *all.front();
  ++cov.queries;

  // Where it may sit in a top-level conjunct: the conjunct itself (the IN forms), under its own
  // prefix NOT, or as one operand of a comparison (the scalar form). Anywhere deeper -- under an
  // OR, inside arithmetic, inside a CASE -- is no top-level conjunct.
  const auto is_sub = [&sub](const sql::Expr& e) {
    return std::get_if<sql::SubqueryExpr>(&e) == &sub;
  };
  std::size_t at_top = 0;
  for (const sql::Expr& conjunct : stmt.where) {
    const sql::Expr* e = &conjunct;
    bool negated = false;
    if (const auto* unary = std::get_if<sql::UnaryExpr>(e);
        unary != nullptr && unary->op == sql::UnaryOp::kNot) {
      e = &*unary->operand;
      negated = true;
    }
    bool here = is_sub(*e);
    if (const auto* binary = std::get_if<sql::BinaryExpr>(e); !here && binary != nullptr &&
                                                              binary->op >= sql::BinaryOp::kEq &&
                                                              binary->op <= sql::BinaryOp::kGe) {
      here = is_sub(*binary->left) || is_sub(*binary->right);
      cov.block_first += is_sub(*binary->left) ? 1 : 0;
    }
    if (here) {
      ++at_top;
      cov.prefix_not += negated ? 1 : 0;
    }
  }
  EXPECT_EQ(at_top, 1U) << "the subquery is a top-level AND conjunct of WHERE";
  cov.introduced_where += stmt.where.size() == 1 ? 1 : 0;
  cov.joined += stmt.from.size() > 1 ? 1 : 0;

  // The block: one named table, one output column, and nothing else.
  const sql::SelectStatement& block = *sub.query;
  EXPECT_TRUE(block.with.empty());
  EXPECT_EQ(block.items.size(), 1U);
  EXPECT_EQ(block.items.at(0).star(), nullptr);
  EXPECT_TRUE(block.where.empty());
  EXPECT_TRUE(block.group_by.empty());
  EXPECT_TRUE(block.grouping.empty());
  EXPECT_TRUE(block.having.empty());
  EXPECT_TRUE(block.order_by.empty());
  EXPECT_FALSE(block.limit.has_value());
  EXPECT_FALSE(block.offset.has_value());
  ASSERT_EQ(block.from.size(), 1U);
  const sql::TableRef* inner_ref = block.from.front().table();
  ASSERT_NE(inner_ref, nullptr) << "the block names a table, never a path or a derived table";
  EXPECT_EQ(inner_ref->kind, sql::TableRef::Kind::kName);
  EXPECT_FALSE(block.from.front().alias.has_value());
  const auto inner = std::ranges::find_if(
      tables, [&](const GenTable& t) { return SameName(t.name, inner_ref->name); });
  ASSERT_NE(inner, tables.end()) << inner_ref->name;

  // Uncorrelated: every reference inside the block is unqualified and a column of the block's own
  // table. A qualifier, or a name that table does not have, would reach the outer query.
  ForEachNode(*block.items.front().expr(), [&](const sql::Expr& node) {
    if (const sql::ColumnRef* c = AsColumn(node)) {
      EXPECT_TRUE(c->qualifier.empty()) << c->qualifier << "." << c->name << ": correlated";
      EXPECT_TRUE(HasColumn(*inner, c->name)) << c->name << ": not a column of " << inner->name;
    }
  });

  if (sub.kind == sql::SubqueryExpr::Kind::kIn) {
    ++cov.in_form;
    cov.not_in += sub.negated ? 1 : 0;
    const sql::ColumnRef* probe = sub.operand.has_value() ? AsColumn(**sub.operand) : nullptr;
    ASSERT_NE(probe, nullptr) << "the IN probe is a plain column";
    cov.qualified_probe += probe->qualifier.empty() ? 0 : 1;
    EXPECT_TRUE(std::ranges::any_of(
        stmt.from,
        [&](const sql::FromItem& item) {
          const sql::TableRef* ref = item.table();
          if (ref == nullptr) {
            return false;
          }
          const auto t = std::ranges::find_if(tables, [&](const GenTable& g) {
            return ref->kind == sql::TableRef::Kind::kPath ? g.path == ref->name
                                                           : SameName(g.name, ref->name);
          });
          if (t == tables.end() || !HasColumn(*t, probe->name)) {
            return false;
          }
          // Where the probe is qualified, the FROM item that name
          // resolves to is the one that has the column.
          const std::string named = item.alias.value_or(
              ref->kind == sql::TableRef::Kind::kPath ? PathBindingName(ref->name) : ref->name);
          return probe->qualifier.empty() || SameName(named, probe->qualifier);
        }))
        << probe->name << ": no FROM item has the probe";
    // An IN block selects a plain column, so it records no aggregate feature of its own.
    EXPECT_TRUE(std::holds_alternative<sql::ColumnRef>(*block.items.front().expr()));
    EXPECT_TRUE(q.features.Has(Feature::kInSubquery));
    return;
  }

  ++cov.scalar;
  EXPECT_EQ(sub.kind, sql::SubqueryExpr::Kind::kScalar);
  EXPECT_FALSE(sub.operand.has_value());
  EXPECT_TRUE(q.features.Has(Feature::kScalarSubquery));
  // A scalar subquery's block aggregates, so it yields exactly one row whatever the data.
  const auto* call = std::get_if<sql::AggregateCall>(&*block.items.front().expr());
  ASSERT_NE(call, nullptr) << "a scalar subquery's block aggregates";
  EXPECT_FALSE(call->distinct);
  cov.count_star += call->kind == sql::AggKind::kCountStar ? 1 : 0;
  cov.min_max += call->kind == sql::AggKind::kMin || call->kind == sql::AggKind::kMax ? 1 : 0;
  // COUNT(*) counts rows and names no column; MIN/MAX name the block's own.
  EXPECT_EQ(call->arg.has_value(), call->kind != sql::AggKind::kCountStar);
  EXPECT_TRUE(q.features.Has(AggFeatureOf(call->kind)));
}

// Every generated subquery, against the algorithm and against the row shape the feature set
// derives. The second half is the mechanical guard on InnerAggregateFits: an aggregate inside a
// block records its feature on the whole query, so a select list that settles no shape of its own
// -- constants, or arithmetic, alone -- must never carry one, or the query would read as a global
// aggregate when it is still a row per table row.
TEST(QueryGenerator, SubqueryQueriesStayUncorrelated) {
  SubqueryCoverage cov;
  for (const auto& tables : {Tables(), JoinTables()}) {
    const auto gen = MakeOver(tables, 53, {.supported = kSupportedFeatures, .target_percent = 100});
    for (uint64_t i = 0; i < 6000; ++i) {
      const auto q = gen.Generate(i);
      if (!q.features.Has(Feature::kInSubquery) && !q.features.Has(Feature::kScalarSubquery)) {
        continue;
      }
      ASSERT_NO_FATAL_FAILURE(CheckSubquery(q, tables, cov)) << i;
      const bool aggregate = std::ranges::any_of(
          std::to_array({Feature::kCountStar, Feature::kCountColumn, Feature::kSum, Feature::kAvg,
                         Feature::kMin, Feature::kMax, Feature::kCountDistinct,
                         Feature::kVariance}),
          [&](Feature f) { return q.features.Has(f); });
      const bool rows =
          q.features.Has(Feature::kColumns) || q.features.Has(Feature::kStar) ||
          q.features.Has(Feature::kGroupBy) ||
          ((q.features.Has(Feature::kConstant) || q.features.Has(Feature::kArithmetic) ||
            q.features.Has(Feature::kStringFunctions) || q.features.Has(Feature::kCase) ||
            q.features.Has(Feature::kTimestamps)) &&
           !aggregate);
      const bool ordered = q.features.Has(Feature::kOrderBy);
      EXPECT_EQ(q.sort, rows && !ordered ? SortMode::kRowSort : SortMode::kNoSort) << q.sql;
    }
  }
  EXPECT_GT(cov.queries, 400) << "subqueries: " << cov.queries;
  EXPECT_GT(cov.in_form, 200);
  EXPECT_GT(cov.not_in, 50) << "NOT IN";
  EXPECT_GT(cov.prefix_not, 20) << "NOT (x IN (...))";
  EXPECT_GT(cov.scalar, 150);
  EXPECT_GT(cov.count_star, 50) << "COUNT(*) in the block";
  EXPECT_GT(cov.min_max, 50) << "MIN/MAX in the block";
  EXPECT_GT(cov.block_first, 20) << "(SELECT ...) <op> probe";
  EXPECT_GT(cov.introduced_where, 100) << "the subquery is the only WHERE conjunct";
  EXPECT_GT(cov.joined, 200) << "a subquery beside a join";
  EXPECT_GT(cov.qualified_probe, 100) << "a qualified probe";
}

// Every draw a subquery needs comes from the fifth stream (sub_rng_), so allowing the two forms
// changes the queries that take one and no others. Pins the stream, as the three tests above pin
// the second, third and fourth.
// substring's draws come from a stream of their own, so declaring it changes only the queries that
// write it: every other query is the one this seed generated before substring existed.
TEST(QueryGenerator, SubstringChangesOnlySubstringQueries) {
  const FeatureSet with_sub = Union(kSupportedFeatures, {Feature::kSubstring});
  const auto with = MakeOver(Tables(), 71, {.supported = with_sub, .target_percent = 0});
  const auto without = MakeOver(
      Tables(), 71, {.supported = with_sub.Minus({Feature::kSubstring}), .target_percent = 0});
  int took = 0;
  int same = 0;
  for (uint64_t i = 0; i < 8000; ++i) {
    const auto q = with.Generate(i);
    const auto plain = without.Generate(i);
    EXPECT_FALSE(plain.features.Has(Feature::kSubstring)) << plain.sql;
    if (!q.features.Has(Feature::kSubstring)) {
      ++same;
      EXPECT_EQ(q.sql, plain.sql) << i;
      EXPECT_EQ(q.features, plain.features) << i;
      continue;
    }
    ++took;
    EXPECT_EQ(q.row_bound, plain.row_bound) << q.sql;  // a select item removes no row
  }
  EXPECT_GT(took, 40) << "took: " << took;
  EXPECT_GT(same, 7000);
}

// A compound comes from the eighth stream (ADR 0036's X2), so every seed that declines one
// generates the query it did before, SQL and features alike. One that takes one nests a block
// written as two or three copies of itself joined by UNION ALL, and counts their rows.
TEST(QueryGenerator, UnionAllChangesOnlyUnionQueries) {
  const FeatureSet with_union = Union(kSupportedFeatures, {Feature::kUnionAll});
  const auto with = MakeOver(Tables(), 73, {.supported = with_union, .target_percent = 0});
  const auto without = MakeOver(
      Tables(), 73, {.supported = with_union.Minus({Feature::kUnionAll}), .target_percent = 0});
  int took = 0;
  int same = 0;
  for (uint64_t i = 0; i < 8000; ++i) {
    const auto q = with.Generate(i);
    const auto plain = without.Generate(i);
    EXPECT_FALSE(plain.features.Has(Feature::kUnionAll)) << plain.sql;
    if (!q.features.Has(Feature::kUnionAll)) {
      ++same;
      EXPECT_EQ(q.sql, plain.sql) << i;
      EXPECT_EQ(q.features, plain.features) << i;
      continue;
    }
    ++took;
    SCOPED_TRACE(q.sql);
    EXPECT_TRUE(Nests(q)) << "a compound is a nested block's";
    const auto ast = sql::Parse(q.sql);
    ASSERT_TRUE(ast.has_value()) << ast.error().message;
    const sql::FromItem& item = ast->from.at(0);
    const auto* derived = std::get_if<sql::DerivedTable>(&item.source);
    const sql::SelectStatement& nested =
        derived != nullptr ? *derived->query : *ast->with.at(0).query;
    const std::vector<const sql::SelectStatement*> copies = CopiesOf(nested);
    ASSERT_GE(copies.size(), 2U);
    ASSERT_LE(copies.size(), 3U);
    // The first and third streams pick the table and nest it, so the plain query nests the same
    // table in one block, bounded by the table's rows, which the compound reads once per copy.
    EXPECT_EQ(q.row_bound, static_cast<int64_t>(copies.size()) * plain.row_bound);
    // The copies are one block, each spelled as the generator spells any name (case, quotes).
    const auto reads = [](const sql::SelectStatement& block) {
      std::vector<std::string> names;
      for (const sql::SelectItem& select_item : block.items) {
        const auto* column = std::get_if<sql::ColumnRef>(select_item.expr());
        names.push_back(column == nullptr ? "?" : Lower(column->name));
      }
      const sql::TableRef* table = block.from.at(0).table();
      names.push_back(table == nullptr ? "?" : Lower(table->name));
      return names;
    };
    for (const sql::SelectStatement* copy : copies) {
      EXPECT_EQ(reads(*copy), reads(*copies.front()));
    }
  }
  EXPECT_GT(took, 100) << "took: " << took;
  EXPECT_GT(same, 6000);
}

// Parentheses in a compound (ADR 0039's X4a) come from the set operations' own stream, so every
// seed that declines them generates the query it did before; one that takes them writes the same
// copies, a copy or a run of two in parentheses, which read back as the same leaves.
TEST(QueryGenerator, SetOpParenthesesChangeOnlyTheirQueries) {
  const auto with = MakeOver(Tables(), 73, {.supported = kSupportedFeatures, .target_percent = 0});
  const auto without = MakeOver(
      Tables(), 73,
      {.supported = kSupportedFeatures.Minus({Feature::kSetOpParentheses}), .target_percent = 0});
  int took = 0;
  int same = 0;
  for (uint64_t i = 0; i < 8000; ++i) {
    const auto q = with.Generate(i);
    const auto plain = without.Generate(i);
    EXPECT_FALSE(plain.features.Has(Feature::kSetOpParentheses)) << plain.sql;
    if (!q.features.Has(Feature::kSetOpParentheses)) {
      ++same;
      EXPECT_EQ(q.sql, plain.sql) << i;
      EXPECT_EQ(q.features, plain.features) << i;
      continue;
    }
    ++took;
    SCOPED_TRACE(q.sql);
    EXPECT_TRUE(q.features.Has(Feature::kUnionAll));
    EXPECT_EQ(q.row_bound, plain.row_bound);
    const auto ast = sql::Parse(q.sql);
    const auto plain_ast = sql::Parse(plain.sql);
    ASSERT_TRUE(ast.has_value()) << ast.error().message;
    ASSERT_TRUE(plain_ast.has_value()) << plain_ast.error().message;
    const auto nested = [](const sql::SelectStatement& stmt) -> const sql::SelectStatement& {
      const auto* derived = std::get_if<sql::DerivedTable>(&stmt.from.at(0).source);
      return derived != nullptr ? *derived->query : *stmt.with.at(0).query;
    };
    const auto copies = CopiesOf(nested(*ast));
    const auto plain_copies = CopiesOf(nested(*plain_ast));
    ASSERT_EQ(copies.size(), plain_copies.size());
    // The same columns of the same table, spelled as the generator spells any name (the spelling
    // draws shift with the parentheses' tokens).
    const auto reads = [](const sql::SelectStatement& block) {
      std::vector<std::string> names;
      for (const sql::SelectItem& select_item : block.items) {
        const auto* column = std::get_if<sql::ColumnRef>(select_item.expr());
        names.push_back(column == nullptr ? "?" : Lower(column->name));
      }
      const sql::TableRef* table = block.from.at(0).table();
      names.push_back(table == nullptr ? "?" : Lower(table->name));
      return names;
    };
    for (std::size_t k = 0; k < copies.size(); ++k) {
      EXPECT_EQ(reads(*copies[k]), reads(*plain_copies[k])) << k;
    }
  }
  EXPECT_GT(took, 50) << "took: " << took;
  EXPECT_GT(same, 6000);
}

// UNION among a compound's operators (ADR 0039's X4b) comes from the set operators' own stream, so
// every seed that declines it generates the query it did before, parentheses included; one that
// takes it writes the same copies of the same block, some of them with a condition of their own,
// and keeps the copies' row bound.
TEST(QueryGenerator, UnionChangesOnlyTheirQueries) {
  const auto with = MakeOver(Tables(), 73, {.supported = kSupportedFeatures, .target_percent = 0});
  const auto without =
      MakeOver(Tables(), 73,
               {.supported = kSupportedFeatures.Minus({Feature::kUnion}), .target_percent = 0});
  int took = 0;
  int same = 0;
  int conditions = 0;
  for (uint64_t i = 0; i < 8000; ++i) {
    const auto q = with.Generate(i);
    const auto plain = without.Generate(i);
    EXPECT_FALSE(plain.features.Has(Feature::kUnion)) << plain.sql;
    if (!q.features.Has(Feature::kUnion)) {
      ++same;
      EXPECT_EQ(q.sql, plain.sql) << i;
      EXPECT_EQ(q.features, plain.features) << i;
      continue;
    }
    ++took;
    SCOPED_TRACE(q.sql);
    EXPECT_TRUE(q.features.Has(Feature::kUnionAll)) << "every compound records kUnionAll";
    EXPECT_EQ(q.row_bound, plain.row_bound);
    const auto ast = sql::Parse(q.sql);
    const auto plain_ast = sql::Parse(plain.sql);
    ASSERT_TRUE(ast.has_value()) << ast.error().message;
    ASSERT_TRUE(plain_ast.has_value()) << plain_ast.error().message;
    const auto nested = [](const sql::SelectStatement& stmt) -> const sql::SelectStatement& {
      const auto* derived = std::get_if<sql::DerivedTable>(&stmt.from.at(0).source);
      return derived != nullptr ? *derived->query : *stmt.with.at(0).query;
    };
    const sql::SelectStatement& compound = nested(*ast);
    EXPECT_TRUE(AnyOperator(compound, [](const sql::SetBranch& branch) {
      return branch.op == sql::SetOp::kUnion && !branch.all;
    })) << "a UNION among the operators";
    const auto copies = CopiesOf(compound);
    const auto plain_copies = CopiesOf(nested(*plain_ast));
    ASSERT_EQ(copies.size(), plain_copies.size());
    const auto reads = [](const sql::SelectStatement& block) {
      std::vector<std::string> names;
      for (const sql::SelectItem& select_item : block.items) {
        const auto* column = std::get_if<sql::ColumnRef>(select_item.expr());
        names.push_back(column == nullptr ? "?" : Lower(column->name));
      }
      const sql::TableRef* table = block.from.at(0).table();
      names.push_back(table == nullptr ? "?" : Lower(table->name));
      return names;
    };
    for (std::size_t k = 0; k < copies.size(); ++k) {
      EXPECT_EQ(reads(*copies[k]), reads(*plain_copies[k])) << k;
      if (!plain.features.Has(Feature::kIntersect) && !plain.features.Has(Feature::kExcept)) {
        EXPECT_TRUE(plain_copies[k]->where.empty()) << k << ": only another operator draws one";
      }
      conditions += copies[k]->where.empty() ? 0 : 1;
    }
  }
  EXPECT_GT(took, 50) << "took: " << took;
  EXPECT_GT(same, 6000);
  EXPECT_GT(conditions, took) << "most copies of a compound with a UNION read rows of their own";
}

// INTERSECT and INTERSECT ALL (ADR 0039's X4c) come from the same stream and draw as UNION does, so
// every seed that declines them generates the query it did before; one that takes one keeps the
// copies and their row bound, and writes ALL only with kSetOpAll.
TEST(QueryGenerator, IntersectChangesOnlyTheirQueries) {
  const auto with = MakeOver(Tables(), 73, {.supported = kSupportedFeatures, .target_percent = 0});
  const auto without =
      MakeOver(Tables(), 73,
               {.supported = kSupportedFeatures.Minus({Feature::kIntersect, Feature::kSetOpAll}),
                .target_percent = 0});
  int took = 0;
  int same = 0;
  int all = 0;
  for (uint64_t i = 0; i < 8000; ++i) {
    const auto q = with.Generate(i);
    const auto plain = without.Generate(i);
    EXPECT_FALSE(plain.features.Has(Feature::kIntersect)) << plain.sql;
    EXPECT_FALSE(plain.features.Has(Feature::kSetOpAll)) << plain.sql;
    if (!q.features.Has(Feature::kIntersect) && !q.features.Has(Feature::kSetOpAll)) {
      ++same;
      EXPECT_EQ(q.sql, plain.sql) << i;
      EXPECT_EQ(q.features, plain.features) << i;
      continue;
    }
    ++took;
    SCOPED_TRACE(q.sql);
    EXPECT_EQ(q.row_bound, plain.row_bound);
    const auto ast = sql::Parse(q.sql);
    ASSERT_TRUE(ast.has_value()) << ast.error().message;
    const auto* derived = std::get_if<sql::DerivedTable>(&ast->from.at(0).source);
    const sql::SelectStatement& compound =
        derived != nullptr ? *derived->query : *ast->with.at(0).query;
    const bool intersect = AnyOperator(
        compound, [](const sql::SetBranch& branch) { return branch.op == sql::SetOp::kIntersect; });
    const bool intersect_all = AnyOperator(compound, [](const sql::SetBranch& branch) {
      return branch.op == sql::SetOp::kIntersect && branch.all;
    });
    const bool except_all = AnyOperator(compound, [](const sql::SetBranch& branch) {
      return branch.op == sql::SetOp::kExcept && branch.all;
    });
    // kSetOpAll is recorded exactly with an ALL form other than UNION ALL.
    EXPECT_EQ(intersect_all || except_all, q.features.Has(Feature::kSetOpAll));
    if (!q.features.Has(Feature::kIntersect)) {
      continue;  // an EXCEPT ALL, which kSetOpAll's absence turns into UNION ALL
    }
    EXPECT_TRUE(intersect) << "an INTERSECT among the operators";
    all += intersect_all ? 1 : 0;
  }
  EXPECT_GT(took, 50) << "took: " << took;
  EXPECT_GT(all, 10) << "INTERSECT ALL: " << all;
  EXPECT_GT(same, 6000);
}

// EXCEPT and EXCEPT ALL (ADR 0039's X4d) draw as UNION and INTERSECT do, so every seed that
// declines them generates the query it did before; one that takes one keeps the copies and their
// row bound.
TEST(QueryGenerator, ExceptChangesOnlyTheirQueries) {
  const auto with = MakeOver(Tables(), 73, {.supported = kSupportedFeatures, .target_percent = 0});
  const auto without =
      MakeOver(Tables(), 73,
               {.supported = kSupportedFeatures.Minus({Feature::kExcept}), .target_percent = 0});
  int took = 0;
  int same = 0;
  int all = 0;
  for (uint64_t i = 0; i < 8000; ++i) {
    const auto q = with.Generate(i);
    const auto plain = without.Generate(i);
    EXPECT_FALSE(plain.features.Has(Feature::kExcept)) << plain.sql;
    if (!q.features.Has(Feature::kExcept)) {
      ++same;
      EXPECT_EQ(q.sql, plain.sql) << i;
      EXPECT_EQ(q.features, plain.features) << i;
      continue;
    }
    ++took;
    SCOPED_TRACE(q.sql);
    EXPECT_EQ(q.row_bound, plain.row_bound);
    const auto ast = sql::Parse(q.sql);
    ASSERT_TRUE(ast.has_value()) << ast.error().message;
    const auto* derived = std::get_if<sql::DerivedTable>(&ast->from.at(0).source);
    const sql::SelectStatement& compound =
        derived != nullptr ? *derived->query : *ast->with.at(0).query;
    EXPECT_TRUE(AnyOperator(compound, [](const sql::SetBranch& branch) {
      return branch.op == sql::SetOp::kExcept;
    })) << "an EXCEPT among the operators";
    const bool except_all = AnyOperator(compound, [](const sql::SetBranch& branch) {
      return branch.op == sql::SetOp::kExcept && branch.all;
    });
    const bool intersect_all = AnyOperator(compound, [](const sql::SetBranch& branch) {
      return branch.op == sql::SetOp::kIntersect && branch.all;
    });
    EXPECT_EQ(intersect_all || except_all, q.features.Has(Feature::kSetOpAll));
    all += except_all ? 1 : 0;
  }
  EXPECT_GT(took, 50) << "took: " << took;
  EXPECT_GT(all, 10) << "EXCEPT ALL: " << all;
  EXPECT_GT(same, 6000);
}

// The copies multiply the rows that every row guard of the query reads (Nest): over a table of 20
// rows a compound has 40 or 60, so SELECT * over three copies takes the LIMIT that more than
// kStarMaxRows (50) rows require, and over two copies it need not.
TEST(QueryGenerator, UnionAllRowBoundGuardsSelectStar) {
  GenTable table = Tables().front();
  table.rows = 20;
  const FeatureSet with_union = Union(kSupportedFeatures, {Feature::kUnionAll});
  const auto gen = MakeOver({table}, 79, {.supported = with_union, .target_percent = 0});
  int compounds = 0;
  int three_copy_stars = 0;          // SELECT * over three copies: always with a LIMIT
  int unlimited_two_copy_stars = 0;  // SELECT * over two copies without one
  for (uint64_t i = 0; i < 5000; ++i) {
    const auto q = gen.Generate(i);
    if (!q.features.Has(Feature::kUnionAll)) {
      continue;
    }
    ++compounds;
    SCOPED_TRACE(q.sql);
    const auto ast = sql::Parse(q.sql);
    ASSERT_TRUE(ast.has_value()) << ast.error().message;
    const auto* derived = std::get_if<sql::DerivedTable>(&ast->from.at(0).source);
    const sql::SelectStatement& nested =
        derived != nullptr ? *derived->query : *ast->with.at(0).query;
    const auto copies = static_cast<int64_t>(CopiesOf(nested).size());
    EXPECT_EQ(q.row_bound, copies * table.rows);
    if (!q.features.Has(Feature::kStar)) {
      continue;
    }
    if (copies == 3) {
      ++three_copy_stars;
      EXPECT_TRUE(q.features.Has(Feature::kLimit)) << "60 rows are more than kStarMaxRows";
    } else if (!q.features.Has(Feature::kLimit)) {
      ++unlimited_two_copy_stars;
    }
  }
  EXPECT_GT(compounds, 100) << "compounds: " << compounds;
  EXPECT_GT(three_copy_stars, 0);
  EXPECT_GT(unlimited_two_copy_stars, 0) << "40 rows need no LIMIT";
}

bool WritesStars(const GeneratedQuery& q) {
  return q.features.Has(Feature::kStarItems) || q.features.Has(Feature::kQualifiedStar);
}

// A star among a projection's items, a second star after a lone one and a qualifier on a star come
// from the ninth stream, so allowing kStarItems and kQualifiedStar changes the queries that take
// one and no others: a query that writes neither is the one its seed generated before, SQL and
// features alike. One that takes one keeps its FROM list, its table and its row bound.
TEST(QueryGenerator, StarsChangeOnlyStarQueries) {
  const FeatureSet without_stars =
      kSupportedFeatures.Minus({Feature::kStarItems, Feature::kQualifiedStar});
  for (const auto& tables : {Tables(), JoinTables()}) {
    // target_percent 0: every query draws from `supported`, not from the whole grammar.
    const auto with = MakeOver(tables, 83, {.supported = kSupportedFeatures, .target_percent = 0});
    const auto without = MakeOver(tables, 83, {.supported = without_stars, .target_percent = 0});
    int took = 0;
    int same = 0;
    for (uint64_t i = 0; i < 4000; ++i) {
      const auto q = with.Generate(i);
      const auto plain = without.Generate(i);
      EXPECT_FALSE(WritesStars(plain)) << plain.sql;
      if (!WritesStars(q)) {
        ++same;
        EXPECT_EQ(q.sql, plain.sql) << i;
        EXPECT_EQ(q.features, plain.features) << i;
        continue;
      }
      ++took;
      EXPECT_EQ(q.table, plain.table) << q.sql;
      EXPECT_EQ(q.row_bound, plain.row_bound) << q.sql;
    }
    // Measured: 536 of the 4000 take one over Tables(), 333 over JoinTables() (whose slots, of
    // skipped column types, take no star).
    EXPECT_GT(took, 250) << "took: " << took;
    EXPECT_GT(same, 3000) << "same: " << same;
  }
}

Feature ColumnsOf(ValueKind kind) {
  switch (kind) {
    case ValueKind::kInteger:
      return Feature::kIntegerColumns;
    case ValueKind::kDouble:
      return Feature::kDoubleColumns;
    case ValueKind::kVarchar:
      return Feature::kVarcharColumns;
    case ValueKind::kDate:
      return Feature::kDateColumns;
    case ValueKind::kDecimal:
      return Feature::kDecimalColumns;
  }
  return Feature::kIntegerColumns;
}

// What the stars of a run's select lists covered (CheckStars).
struct StarCoverage {
  int queries = 0;           // a star in the select list
  int lone_qualified = 0;    // SELECT t.* alone
  int second = 0;            // two stars
  int with_items = 0;        // a star next to an expression item
  int first = 0;             // a star first of several items
  int last = 0;              // a star last of several items
  int middle = 0;            // a star between two items
  int join_qualified = 0;    // t.* of one item of a join
  int path_qualified = 0;    // t.* of a table read by path, named by its file
  int nested_qualified = 0;  // t.* of a derived table (unnamed_subquery) or a WITH query
  int limited = 0;           // a LIMIT that a bound above 50 rows requires
  int positions = 0;         // an ORDER BY position, which names an item before the stars
};

// Checks the stars of a generated query's select list on its AST: a star stands in a projection
// only (no GROUP BY, which would need every column it reads as a key); every ORDER BY position
// names an item before the first star, since a position counts a star's columns; a bound above
// kStarMaxRows (50) rows takes a LIMIT; a qualifier names exactly one FROM item by rule 1 of ADR
// 0022; no column typed through clickbench next to a path (D2); and the features say what the list
// holds: kStar exactly with a star, kQualifiedStar with a qualifier, kStarItems and kMultipleItems
// with a second item, and the type of every column a star reads of a table.
void CheckStars(const GeneratedQuery& q, const std::vector<GenTable>& tables, StarCoverage& cov) {
  SCOPED_TRACE(q.sql);
  const auto parsed = sql::Parse(q.sql);
  ASSERT_TRUE(parsed.has_value()) << parsed.error().message;
  const sql::SelectStatement& stmt = *parsed;
  std::vector<std::size_t> stars;
  for (std::size_t n = 0; n < stmt.items.size(); ++n) {
    if (stmt.items[n].star() != nullptr) {
      stars.push_back(n);
    }
  }
  EXPECT_EQ(q.features.Has(Feature::kStar), !stars.empty());
  if (stars.empty()) {
    return;
  }
  ++cov.queries;
  EXPECT_TRUE(stmt.group_by.empty()) << "a star stands in a projection only";
  for (const sql::SelectItem& item : stmt.items) {
    if (const sql::SelectExpr* expr = item.expr()) {
      ForEachNode(*expr, [](const sql::Expr& node) {
        EXPECT_EQ(std::get_if<sql::AggregateCall>(&static_cast<const sql::ExprNode&>(node)),
                  nullptr)
            << "an aggregate next to a star";
      });
    }
  }
  for (const sql::OrderItem& item : stmt.order_by) {
    const auto* lit = std::get_if<sql::Literal>(&static_cast<const sql::ExprNode&>(item.expr));
    if (lit != nullptr && lit->kind == sql::Literal::Kind::kInteger) {
      ++cov.positions;
      EXPECT_LE(std::stoull(lit->text), stars.front()) << "a position at or after a star";
    }
  }
  EXPECT_TRUE(q.row_bound <= 50 || stmt.limit.has_value()) << "bound " << q.row_bound;
  cov.limited += q.row_bound > 50 ? 1 : 0;
  // The FROM items by rule 1's names: an alias, a table's or a WITH query's name, a path's file
  // name (a glob's whole text), or unnamed_subquery for a derived table.
  struct Named {
    std::string name;
    const GenTable* table = nullptr;  // nullptr: a derived table or a WITH query
    bool path = false;
  };
  std::vector<Named> from;
  for (const sql::FromItem& item : stmt.from) {
    const sql::TableRef* ref = item.table();
    if (ref == nullptr) {
      from.push_back(Named{.name = item.alias.value_or("unnamed_subquery")});
      continue;
    }
    const bool path = ref->kind == sql::TableRef::Kind::kPath;
    const auto table = std::ranges::find_if(tables, [&](const GenTable& t) {
      return path ? t.path == ref->name : SameName(t.name, ref->name);
    });
    from.push_back(Named{.name = item.alias.value_or(path ? PathBindingName(ref->name) : ref->name),
                         .table = table == tables.end() ? nullptr : &*table,
                         .path = path});
    if (table == tables.end()) {
      EXPECT_TRUE(std::ranges::any_of(
          stmt.with, [&](const sql::CommonTableExpr& c) { return SameName(c.name, ref->name); }))
          << ref->name << ": no table and no WITH query";
    }
  }
  const bool any_path = std::ranges::any_of(from, [](const Named& f) { return f.path; });
  bool qualified = false;
  for (const std::size_t n : stars) {
    const sql::SelectStar& star = *stmt.items[n].star();
    std::vector<const Named*> read;
    if (star.qualifier.empty()) {
      for (const Named& f : from) {
        read.push_back(&f);
      }
    } else {
      qualified = true;
      for (const Named& f : from) {
        if (SameName(f.name, star.qualifier)) {
          read.push_back(&f);
        }
      }
      ASSERT_EQ(read.size(), 1U) << star.qualifier << ".*: not exactly one FROM item of the name";
      cov.join_qualified += from.size() > 1 ? 1 : 0;
      cov.path_qualified += read.front()->path ? 1 : 0;
      cov.nested_qualified += read.front()->table == nullptr ? 1 : 0;
    }
    for (const Named* f : read) {
      if (f->table == nullptr) {
        continue;  // a nested block reads columns of its table that its own items name
      }
      for (const GenColumn& c : f->table->columns) {
        EXPECT_TRUE(q.features.Has(ColumnsOf(c.kind))) << c.name << " read by a star";
        EXPECT_FALSE(any_path && c.via_override) << c.name << ": clickbench typing (D2)";
      }
    }
  }
  EXPECT_EQ(q.features.Has(Feature::kQualifiedStar), qualified);
  const bool several = stmt.items.size() > 1;
  EXPECT_EQ(q.features.Has(Feature::kStarItems), several);
  EXPECT_TRUE(!several || q.features.Has(Feature::kMultipleItems));
  cov.lone_qualified += !several && qualified ? 1 : 0;
  cov.second += stars.size() > 1 ? 1 : 0;
  cov.with_items += stars.size() < stmt.items.size() ? 1 : 0;
  if (several) {
    cov.first += stars.front() == 0 ? 1 : 0;
    cov.last += stars.back() + 1 == stmt.items.size() ? 1 : 0;
    cov.middle += std::ranges::any_of(
                      stars, [&](std::size_t n) { return n > 0 && n + 1 < stmt.items.size(); })
                      ? 1
                      : 0;
  }
}

// Every star the generator writes keeps the rules CheckStars checks, over tables with and without
// refs and in both grammars, and each form of them is written.
TEST(QueryGenerator, StarsFollowTheirRules) {
  StarCoverage cov;
  for (const auto& tables : {Tables(), JoinTables()}) {
    for (const unsigned target : {0U, 100U}) {
      const auto gen =
          MakeOver(tables, 89, {.supported = kSupportedFeatures, .target_percent = target});
      for (uint64_t i = 0; i < 3000; ++i) {
        const auto q = gen.Generate(i);
        ASSERT_NO_FATAL_FAILURE(CheckStars(q, tables, cov)) << i;
      }
    }
  }
  EXPECT_GT(cov.queries, 1000) << "queries: " << cov.queries;
  EXPECT_GT(cov.lone_qualified, 50) << "SELECT t.* alone";
  EXPECT_GT(cov.second, 50) << "two stars";
  EXPECT_GT(cov.with_items, 200) << "a star next to an expression item";
  EXPECT_GT(cov.first, 50) << "a star first";
  EXPECT_GT(cov.last, 50) << "a star last";
  EXPECT_GT(cov.middle, 20) << "a star between two items";
  EXPECT_GT(cov.join_qualified, 50) << "t.* of one item of a join";
  EXPECT_GT(cov.path_qualified, 10) << "t.* of a table read by path";
  EXPECT_GT(cov.nested_qualified, 20) << "t.* of a derived table or a WITH query";
  EXPECT_GT(cov.limited, 50) << "a LIMIT for a bound above 50 rows";
  EXPECT_GT(cov.positions, 20) << "ORDER BY positions before a star";
}

// A correlated conjunct comes from the seventh stream, so every seed that declines one generates
// the query it did before ADR 0023's T3, SQL and features alike.
TEST(QueryGenerator, CorrelatedSubqueriesChangeOnlyCorrelatedQueries) {
  // kCorrelatedExists gates the candidate list, so removing it removes both correlated forms; and
  // SQ6's empty values (kCorrelatedEmptyValue), SQ5a's values in conditions
  // (kCorrelatedConditionValue), SQ5b's values outside them (kCorrelatedItemValue) and SQ8a's
  // EXISTS marks (kCorrelatedExistsMark), which read the same list, go too.
  const FeatureSet with_corr = Union(
      kSupportedFeatures.Minus({Feature::kCorrelatedEmptyValue, Feature::kCorrelatedConditionValue,
                                Feature::kCorrelatedItemValue, Feature::kCorrelatedExistsMark}),
      {Feature::kCorrelatedExists, Feature::kCorrelatedAggregate});
  const auto with = MakeOver(JoinTables(), 71, {.supported = with_corr, .target_percent = 0});
  const auto without = MakeOver(
      JoinTables(), 71,
      {.supported = with_corr.Minus({Feature::kCorrelatedExists, Feature::kCorrelatedAggregate}),
       .target_percent = 0});
  int took = 0;
  int same = 0;
  for (uint64_t i = 0; i < 8000; ++i) {
    const auto q = with.Generate(i);
    const auto plain = without.Generate(i);
    const auto correlated = [](const GeneratedQuery& g) {
      return g.features.Has(Feature::kCorrelatedExists) || g.features.Has(Feature::kCorrelatedIn) ||
             g.features.Has(Feature::kCorrelatedAggregate);
    };
    EXPECT_FALSE(correlated(plain)) << plain.sql;
    if (!correlated(q)) {
      ++same;
      EXPECT_EQ(q.sql, plain.sql) << i;
      EXPECT_EQ(q.features, plain.features) << i;
      continue;
    }
    ++took;
    // It never displaces the uncorrelated form, which keeps T2b's coverage floors whole.
    EXPECT_FALSE(q.features.Has(Feature::kInSubquery)) << q.sql;
    EXPECT_FALSE(q.features.Has(Feature::kScalarSubquery)) << q.sql;
  }
  // Measured over JoinTables(), where every table has a ref, so a candidate is almost always
  // available: 1299 of 8000 take one and the other 6701 are byte-identical.
  EXPECT_GT(took, 1000) << "took: " << took;
  EXPECT_GT(same, 6500) << "same: " << same;
}

// What it writes: both polarities, a qualified key on each side, the inner table named and never
// the outer binding's name, and an optional non-equality over the same pair.
TEST(QueryGenerator, CorrelatedExistsWritesAKeyAndAnOptionalResidual) {
  const FeatureSet plain =
      Union(kSupportedFeatures, {Feature::kCorrelatedExists})
          .Minus({Feature::kLayout, Feature::kKeywordCase, Feature::kCorrelatedIn,
                  Feature::kNestedCorrelation, Feature::kMiddleEqualityExists,
                  Feature::kDerivedCorrelation, Feature::kKeylessExists,
                  Feature::kEnclosingMembershipProbe});
  const auto gen = MakeOver(JoinTables(), 71, {.supported = plain, .target_percent = 0});
  int exists = 0;
  int negated = 0;
  int residual = 0;
  for (uint64_t i = 0; i < 4000; ++i) {
    const auto q = gen.Generate(i);
    if (!q.features.Has(Feature::kCorrelatedExists)) {
      continue;
    }
    ++exists;
    const std::size_t at = q.sql.find("EXISTS(SELECT * FROM ");
    ASSERT_NE(at, std::string::npos) << q.sql;
    if (at >= 4 && q.sql.compare(at - 4, 4, "NOT ") == 0) {
      ++negated;
    }
    // A top-level conjunct of WHERE: what precedes it is AND or WHERE, never an OR and never a
    // NOT of its own, which is the only placement ADR 0023 accepts. The outer query's own
    // conditions may hold an OR; this one may not sit under it.
    const std::size_t begin = (at >= 4 && q.sql.compare(at - 4, 4, "NOT ") == 0) ? at - 4 : at;
    const std::string before = q.sql.substr(0, begin);
    EXPECT_TRUE(before.ends_with("AND ") || before.ends_with("WHERE "))
        << "a top-level conjunct: " << q.sql;
    // Exactly one key equality, an IS NOT DISTINCT FROM now and then (ADR 0037's OJ5b), and a
    // residual is a second comparison over the same pair.
    const std::size_t where = q.sql.find(" WHERE ", at);
    ASSERT_NE(where, std::string::npos) << q.sql;
    const std::string block = q.sql.substr(where, q.sql.find(')', where) - where);
    EXPECT_TRUE(block.contains('=') || block.contains(" IS NOT DISTINCT FROM ")) << q.sql;
    EXPECT_GE(std::ranges::count(block, '.'), 2) << "both ends qualified: " << q.sql;
    if (block.contains(" AND ")) {
      ++residual;
    }
    EXPECT_TRUE(q.features.Has(Feature::kQualifiedName)) << q.sql;
    EXPECT_TRUE(q.features.Has(Feature::kTableName)) << q.sql;
  }
  EXPECT_GT(exists, 150) << "exists: " << exists;
  EXPECT_GT(negated, 30) << "negated: " << negated;
  EXPECT_GT(residual, 30) << "residual: " << residual;
  EXPECT_LT(negated, exists) << "both polarities";
}

// The Path 2 form: an ungrouped SUM, AVG, MIN or MAX over the inner table, correlated through the
// key and compared with a literal in either order. AVG appears only over a DECIMAL or an integer
// argument, where ADR 0021 rule 13 and ADR 0037's AG1 make the two engines agree bit for bit.
TEST(QueryGenerator, CorrelatedAggregateComparesALiteralInEitherOrder) {
  const FeatureSet plain =
      Union(kSupportedFeatures, {Feature::kCorrelatedExists, Feature::kCorrelatedAggregate})
          .Minus({Feature::kLayout, Feature::kKeywordCase});
  const std::vector<GenTable> tables = JoinTables();
  const auto gen = MakeOver(tables, 71, {.supported = plain, .target_percent = 0});
  const auto without_widening = MakeOver(
      tables, 71, {.supported = plain.Minus({Feature::kWidenedScalarKey}), .target_percent = 0});
  const auto without_keyless =
      MakeOver(tables, 71,
               {.supported = plain.Minus({Feature::kKeylessDomainAggregate}), .target_percent = 0});
  // The kind of the column an AVG reads, by its name (qualifier and case aside).
  const auto kind_of = [&tables](std::string name) -> std::optional<ValueKind> {
    name = name.substr(name.rfind('.') + 1);
    std::erase(name, '"');
    std::ranges::transform(name, name.begin(), [](unsigned char c) { return std::tolower(c); });
    for (const GenTable& t : tables) {
      for (const GenColumn& c : t.columns) {
        if (c.name == name) {
          return c.kind;
        }
      }
    }
    return std::nullopt;
  };
  int calls = 0;
  int literal_first = 0;
  int avg = 0;
  int avg_integer = 0;
  int avg_decimal = 0;
  int computed_keys = 0;
  int outer_conditions = 0;
  int grouped_integer_min_max = 0;
  int widened_keys = 0;
  int keyed_domains = 0;
  int keyless_domains = 0;
  int grouped_scalars = 0;
  for (uint64_t i = 0; i < 4000; ++i) {
    const auto q = gen.Generate(i);
    if (!q.features.Has(Feature::kCorrelatedAggregate)) {
      continue;
    }
    if (q.features.Has(Feature::kComputedScalarKey)) {
      ++computed_keys;
      EXPECT_TRUE(q.sql.contains('%')) << q.sql;
      EXPECT_FALSE(q.features.Has(Feature::kCorrelatedSingle)) << q.sql;
    }
    if (q.features.Has(Feature::kScalarOuterCondition)) {
      ++outer_conditions;
      EXPECT_TRUE(q.sql.contains(" AND ")) << q.sql;
      EXPECT_FALSE(q.features.Has(Feature::kKeylessDomainAggregate)) << q.sql;
      EXPECT_FALSE(q.features.Has(Feature::kCorrelatedSingle)) << q.sql;
    }
    const auto ordinary = without_widening.Generate(i);
    if (q.features.Has(Feature::kWidenedScalarKey)) {
      ++widened_keys;
      EXPECT_FALSE(ordinary.features.Has(Feature::kWidenedScalarKey));
      EXPECT_NE(q.sql, ordinary.sql) << i;
      EXPECT_FALSE(q.features.Has(Feature::kCorrelatedSingle)) << q.sql;
    } else {
      EXPECT_EQ(q.sql, ordinary.sql) << i;
    }
    if (!q.features.Has(Feature::kKeylessDomainAggregate)) {
      const auto previous = without_keyless.Generate(i);
      EXPECT_EQ(q.sql, previous.sql) << i;
      EXPECT_EQ(q.features, previous.features) << i;
    }
    ++calls;
    const std::size_t at = q.sql.find("(SELECT ");
    ASSERT_NE(at, std::string::npos) << q.sql;
    // Only the SQ4b draw groups this scalar block.
    const std::string block = q.sql.substr(at, q.sql.find(')', q.sql.find(" WHERE ", at)) - at);
    EXPECT_EQ(block.contains("GROUP BY"), q.features.Has(Feature::kCorrelatedSingle)) << q.sql;
    grouped_scalars += q.features.Has(Feature::kCorrelatedSingle) ? 1 : 0;
    constexpr std::string_view kGroupBy = " GROUP BY ";
    if (const auto group = block.find(kGroupBy);
        group != std::string::npos &&
        (block.starts_with("(SELECT MIN(") || block.starts_with("(SELECT MAX("))) {
      const auto start = group + kGroupBy.size();
      const auto key = block.substr(start, block.find(',', start) - start);
      if (kind_of(key) == ValueKind::kInteger) {
        ++grouped_integer_min_max;
      }
    }
    EXPECT_NE(block.find(" WHERE "), std::string::npos) << q.sql;
    if (q.features.Has(Feature::kKeyedDomainAggregate)) {
      ++keyed_domains;
      EXPECT_NE(block.find(" AND "), std::string::npos) << q.sql;
      EXPECT_TRUE(q.features.Has(Feature::kCompareColumns)) << q.sql;
    }
    if (q.features.Has(Feature::kKeylessDomainAggregate)) {
      ++keyless_domains;
      EXPECT_NE(block.find('<'), std::string::npos) << q.sql;
      EXPECT_FALSE(q.features.Has(Feature::kKeyedDomainAggregate)) << q.sql;
    }
    // Either order. Subquery first when the conjunct opens with it, so what precedes is the AND or
    // the WHERE; literal first when an operator does, which the generator mirrored.
    const std::string before = q.sql.substr(0, at);
    const bool subquery_first = before.ends_with("AND ") || before.ends_with("AND") ||
                                before.ends_with("WHERE ") || before.ends_with("WHERE");
    if (!subquery_first) {
      ++literal_first;
    }
    if (const std::size_t open = block.find("AVG("); open != std::string::npos) {
      ++avg;
      const std::size_t begin = open + 4;
      const auto kind = kind_of(block.substr(begin, block.find(')', begin) - begin));
      ASSERT_TRUE(kind.has_value()) << q.sql;
      EXPECT_TRUE(kind == ValueKind::kInteger || kind == ValueKind::kDecimal) << q.sql;
      avg_integer += kind == ValueKind::kInteger ? 1 : 0;
      avg_decimal += kind == ValueKind::kDecimal ? 1 : 0;
    }
    EXPECT_FALSE(q.features.Has(Feature::kInSubquery)) << q.sql;
    EXPECT_FALSE(q.features.Has(Feature::kScalarSubquery)) << q.sql;
  }
  EXPECT_GT(computed_keys, 0);
  EXPECT_GT(outer_conditions, 0);
  EXPECT_GT(grouped_integer_min_max, 0);
  EXPECT_GT(widened_keys, 0);
  EXPECT_GT(grouped_scalars, 0);
  EXPECT_GT(calls, 150) << "calls: " << calls;
  EXPECT_GT(literal_first, 20) << "literal_first: " << literal_first;
  EXPECT_LT(literal_first, calls) << "both orders";
  // AVG is generated, over both an integer and a DECIMAL argument and over nothing else --
  // CorrelatedAggregateFits is what enforces the type, and the differential runs are what would
  // catch it if the rule were wrong.
  EXPECT_GT(avg, 0) << "avg: " << avg;
  EXPECT_GT(avg_integer, 0) << "avg over an integer: " << avg_integer;
  EXPECT_GT(avg_decimal, 0) << "avg over a DECIMAL: " << avg_decimal;
  EXPECT_GT(keyed_domains, 0);
  EXPECT_GT(keyless_domains, 0);
}

// Both ends have 1,000 rows. Nine distinct values plus NULL fit the 10,000-pair
// budget. One more value on either side rules out that orientation of the correlation.
TEST(QueryGenerator, KeylessAggregateBoundsDistinctBindingsTimesInnerRows) {
  const auto generator = [](int64_t child_distinct, int64_t parent_distinct) {
    auto tables = Tables();
    for (GenTable& table : tables) {
      table.rows = 1000;
    }
    tables.front().refs = {GenRef{.columns = {"i"},
                                  .table = "big",
                                  .ref_columns = {"i"},
                                  .stats = Stats(900, child_distinct, 100),
                                  .ref_stats = Stats(900, parent_distinct, 100)}};
    return MakeOver(std::move(tables), 12,
                    {.supported = kSupportedFeatures.Minus({Feature::kCommaJoin, Feature::kJoinOn}),
                     .target_percent = 0});
  };
  const auto child_only = generator(9, 10);
  const auto parent_only = generator(10, 9);
  int child_cases = 0;
  int parent_cases = 0;
  for (uint64_t i = 0; i < 2000; ++i) {
    const auto child = child_only.Generate(i);
    if (child.features.Has(Feature::kKeylessDomainAggregate)) {
      EXPECT_EQ(child.table, "small") << child.sql;
      ++child_cases;
    }
    const auto parent = parent_only.Generate(i);
    if (parent.features.Has(Feature::kKeylessDomainAggregate)) {
      EXPECT_EQ(parent.table, "big") << parent.sql;
      ++parent_cases;
    }
  }
  EXPECT_GT(child_cases, 0);
  EXPECT_GT(parent_cases, 0);
}

// The variance family (ADR 0037's AG2): written in the select list only, over an integer or a
// DECIMAL column, in each of its six spellings, never after ORDER BY, HAVING or WHERE; and from a
// stream of its own, so a query that writes none is the query the seed wrote without the feature.
TEST(QueryGenerator, VarianceFamilyOnlyAsASelectItem) {
  const FeatureSet plain = kSupportedFeatures.Minus({Feature::kLayout, Feature::kKeywordCase});
  const std::vector<GenTable> tables = Tables();
  const auto gen = MakeOver(tables, 71, {.supported = plain, .target_percent = 0});
  const auto without =
      MakeOver(tables, 71, {.supported = plain.Minus({Feature::kVariance}), .target_percent = 0});
  static const std::regex variance_call(
      R"(\b(STDDEV_SAMP|STDDEV_POP|STDDEV|VAR_SAMP|VARIANCE|VAR_POP)\()", std::regex::icase);
  std::set<std::string> spellings;
  int queries = 0;
  for (uint64_t i = 0; i < 6000; ++i) {
    const auto q = gen.Generate(i);
    if (!q.features.Has(Feature::kVariance)) {
      EXPECT_EQ(q.sql, without.Generate(i).sql) << i;
      continue;
    }
    ++queries;
    std::smatch m;
    ASSERT_TRUE(std::regex_search(q.sql, m, variance_call)) << q.sql;
    spellings.insert(m[1].str());
    // In a select list: nothing but select items between the nearest SELECT before it and it.
    for (auto it = std::sregex_iterator(q.sql.begin(), q.sql.end(), variance_call);
         it != std::sregex_iterator(); ++it) {
      const std::string before = q.sql.substr(0, static_cast<std::size_t>(it->position()));
      const std::size_t select = before.rfind("SELECT");
      ASSERT_NE(select, std::string::npos) << q.sql;
      const std::string items = before.substr(select);
      for (const std::string_view word : {" FROM ", " WHERE ", " HAVING ", " ORDER BY "}) {
        EXPECT_FALSE(items.contains(word)) << word << " in " << q.sql;
      }
    }
  }
  EXPECT_GT(queries, 50) << "queries: " << queries;
  EXPECT_EQ(spellings.size(), 6U);
}

// SELECT DISTINCT (ADR 0037's AG3): written right after the outer SELECT, its ORDER BY items only
// select aliases and positions; and from a stream of its own, so a query that writes none is the
// query the seed wrote without the feature.
TEST(QueryGenerator, SelectDistinctOrdersBySelectItemsOnly) {
  const FeatureSet plain = kSupportedFeatures.Minus({Feature::kLayout, Feature::kKeywordCase});
  const std::vector<GenTable> tables = Tables();
  const auto gen = MakeOver(tables, 73, {.supported = plain, .target_percent = 0});
  const auto without = MakeOver(
      tables, 73, {.supported = plain.Minus({Feature::kSelectDistinct}), .target_percent = 0});
  int queries = 0;
  int ordered = 0;
  for (uint64_t i = 0; i < 4000; ++i) {
    const auto q = gen.Generate(i);
    if (!q.features.Has(Feature::kSelectDistinct)) {
      EXPECT_EQ(q.sql, without.Generate(i).sql) << i;
      continue;
    }
    ++queries;
    auto stmt = sql::Parse(q.sql);
    ASSERT_TRUE(stmt.has_value()) << q.sql;
    EXPECT_TRUE(stmt->distinct) << q.sql;
    for (const sql::OrderItem& item : stmt->order_by) {
      ++ordered;
      const auto* ref = std::get_if<sql::ColumnRef>(&item.expr);
      const bool alias = ref != nullptr && ref->qualifier.empty() &&
                         std::ranges::any_of(stmt->items, [&](const sql::SelectItem& s) {
                           return s.alias.has_value() && *s.alias == ref->name;
                         });
      EXPECT_TRUE(alias || std::holds_alternative<sql::Literal>(item.expr)) << q.sql;
    }
  }
  EXPECT_GT(queries, 200) << "queries: " << queries;
  EXPECT_GT(ordered, 20) << "ordered: " << ordered;
}

// What it writes, with the layout and keyword-case features off so the call is one span of text:
// both spellings, the two- and three-argument forms, and a negative start or length.
TEST(QueryGenerator, SubstringWritesBothSpellingsAndNegativePositions) {
  const FeatureSet plain = Union(kSupportedFeatures, {Feature::kSubstring})
                               .Minus({Feature::kLayout, Feature::kKeywordCase});
  const auto gen = MakeOver(Tables(), 71, {.supported = plain, .target_percent = 0});
  int calls = 0;
  int standard = 0;
  int three = 0;
  int negative = 0;
  for (uint64_t i = 0; i < 8000; ++i) {
    const auto q = gen.Generate(i);
    if (!q.features.Has(Feature::kSubstring)) {
      continue;
    }
    const std::size_t call = q.sql.find("SUBSTRING(");
    ASSERT_NE(call, std::string::npos) << q.sql;
    const std::string args = q.sql.substr(call, q.sql.find(')', call) - call);
    ++calls;
    standard += args.contains(" FROM ") ? 1 : 0;
    three += args.contains(" FOR ") || std::ranges::count(args, ',') == 2 ? 1 : 0;
    negative += args.contains('-') ? 1 : 0;
  }
  EXPECT_GT(calls, 40) << "calls: " << calls;
  EXPECT_GT(standard, 8) << "the SQL-standard spelling: " << standard;
  EXPECT_GT(calls - standard, 15) << "the comma form: " << calls - standard;
  EXPECT_GT(three, 25) << "the three-argument form: " << three;
  EXPECT_GT(calls - three, 4) << "the two-argument form: " << calls - three;
  EXPECT_GT(negative, 4) << "a negative start or length: " << negative;
}

TEST(QueryGenerator, SubqueriesChangeOnlySubqueryQueries) {
  const FeatureSet with_sub =
      Union(kSupportedFeatures, {Feature::kInSubquery, Feature::kScalarSubquery});
  const auto with = MakeOver(JoinTables(), 59, {.supported = with_sub, .target_percent = 0});
  const auto without =
      MakeOver(JoinTables(), 59,
               {.supported = with_sub.Minus({Feature::kInSubquery, Feature::kScalarSubquery}),
                .target_percent = 0});
  int took = 0;
  int same = 0;
  for (uint64_t i = 0; i < 3000; ++i) {
    const auto q = with.Generate(i);
    const auto plain = without.Generate(i);
    EXPECT_FALSE(plain.features.Has(Feature::kInSubquery)) << plain.sql;
    EXPECT_FALSE(plain.features.Has(Feature::kScalarSubquery)) << plain.sql;
    if (q.features.Has(Feature::kInSubquery) || q.features.Has(Feature::kScalarSubquery)) {
      ++took;
      // A conjunct only removes rows, so the bound is the one the query had without it.
      EXPECT_EQ(q.row_bound, plain.row_bound) << q.sql;
      continue;
    }
    ++same;
    EXPECT_EQ(q.sql, plain.sql) << i;
    EXPECT_EQ(q.features, plain.features) << i;
  }
  EXPECT_GT(took, 300) << "took: " << took;
  EXPECT_GT(same, 2000);
}

// An uncorrelated value's draws come from a stream of its own (ADR 0041's SQ4a), and it fires only
// where neither subquery form above it did, so declaring it changes the queries that take one and
// no others.
TEST(QueryGenerator, UncorrelatedValuesChangeOnlyTheirQueries) {
  const auto with =
      MakeOver(JoinTables(), 61, {.supported = kSupportedFeatures, .target_percent = 0});
  const auto without = MakeOver(
      JoinTables(), 61,
      {.supported = kSupportedFeatures.Minus({Feature::kUncorrelatedValue}), .target_percent = 0});
  int took = 0;
  int same = 0;
  for (uint64_t i = 0; i < 4000; ++i) {
    const auto q = with.Generate(i);
    const auto plain = without.Generate(i);
    EXPECT_FALSE(plain.features.Has(Feature::kUncorrelatedValue)) << plain.sql;
    if (q.features.Has(Feature::kUncorrelatedValue)) {
      ++took;
      // It never displaces another subquery conjunct, and it only removes rows.
      for (const Feature other : {Feature::kInSubquery, Feature::kScalarSubquery,
                                  Feature::kCorrelatedExists, Feature::kCorrelatedAggregate}) {
        EXPECT_FALSE(q.features.Has(other)) << q.sql;
      }
      EXPECT_EQ(q.row_bound, plain.row_bound) << q.sql;
      continue;
    }
    ++same;
    EXPECT_EQ(q.sql, plain.sql) << i;
    EXPECT_EQ(q.features, plain.features) << i;
  }
  // Measured: 538 of the 4000 take one, and the other 3462 are byte-identical.
  EXPECT_GT(took, 300) << "took: " << took;
  EXPECT_GT(same, 3000) << "same: " << same;
}

struct ValueCoverage {
  int queries = 0;
  int comparison = 0;
  int block_first = 0;  // (SELECT ...) <op> probe
  int between = 0;
  int exists = 0;
  int not_exists = 0;
  int first_value = 0;  // ORDER BY ... LIMIT 1
  int descending = 0;
  int offset = 0;
  int grouped = 0;  // GROUP BY ... ORDER BY ... LIMIT 1
  int limit_zero = 0;
  int having = 0;
  int intersect = 0;
  int except = 0;
  int set_all = 0;
  int exists_star = 0;
  int exists_rows = 0;  // EXISTS over a block without LIMIT, HAVING or an aggregate
  int exists_union = 0;
  int joined = 0;
};

// Whether a value block returns at most one row whatever the data: LIMIT 0 or 1 at its top, an
// aggregate without GROUP BY (a HAVING may drop its one row), or an INTERSECT or EXCEPT of such
// blocks -- never a UNION, whose rows add up.
bool AtMostOneRow(const sql::SelectStatement& block) {
  static_assert(sql::kSelectStatementFields == 21, "revisit this walk");
  if (!block.set_operation.empty()) {
    for (std::size_t i = 0; i < block.set_operation.size(); ++i) {
      const sql::SetBranch& branch = block.set_operation[i];
      if ((i > 0 && branch.op == sql::SetOp::kUnion) || !AtMostOneRow(*branch.query)) {
        return false;
      }
    }
    return true;
  }
  if (block.limit.has_value()) {
    return *block.limit <= 1;
  }
  return block.group_by.empty() && block.grouping.empty() && !block.distinct &&
         !block.items.empty() && std::ranges::all_of(block.items, [](const sql::SelectItem& item) {
           return item.expr() != nullptr &&
                  std::holds_alternative<sql::AggregateCall>(*item.expr());
         });
}

// Every column a block names, in each of its branches: unqualified, of its one table, which it
// names (never a path), so that the block reads nothing of the enclosing query.
void CheckOwnColumns(const sql::SelectStatement& block, const std::vector<GenTable>& tables) {
  static_assert(sql::kSelectStatementFields == 21, "revisit this walk");
  if (!block.set_operation.empty()) {
    for (const sql::SetBranch& branch : block.set_operation) {
      CheckOwnColumns(*branch.query, tables);
    }
    return;
  }
  EXPECT_TRUE(block.with.empty());
  EXPECT_TRUE(block.windows.empty());
  EXPECT_TRUE(block.where.empty());
  ASSERT_EQ(block.from.size(), 1U);
  const sql::TableRef* ref = block.from.front().table();
  ASSERT_NE(ref, nullptr) << "the block reads a table, never a derived one";
  EXPECT_EQ(ref->kind, sql::TableRef::Kind::kName);
  EXPECT_FALSE(block.from.front().alias.has_value());
  const auto table = std::ranges::find_if(
      tables, [&](const GenTable& t) { return Lower(t.name) == Lower(ref->name); });
  ASSERT_NE(table, tables.end()) << ref->name;
  const auto check = [&](const sql::Expr& e) {
    ForEachNode(e, [&](const sql::Expr& node) {
      if (const auto* column = std::get_if<sql::ColumnRef>(&node)) {
        EXPECT_TRUE(column->qualifier.empty()) << column->name;
        EXPECT_TRUE(std::ranges::any_of(
            table->columns,
            [&](const GenColumn& c) { return Lower(c.name) == Lower(column->name); }))
            << column->name << " is no column of " << table->name;
      }
    });
  };
  for (const sql::SelectItem& item : block.items) {
    if (item.expr() != nullptr) {
      check(*item.expr());
    }
  }
  for (const sql::Expr& e : block.group_by) {
    check(e);
  }
  for (const sql::Expr& e : block.having) {
    check(e);
  }
  for (const sql::OrderItem& item : block.order_by) {
    check(item.expr);
  }
}

// The row-shape rules over the recorded features (as QueriesRespectTheSemanticsBothEnginesShare
// derives them): a value's block records none of its own clauses, and its aggregates only where
// the select list settled the shape already, so the rules read the outer query alone.
void CheckRowShape(const GeneratedQuery& q) {
  const bool aggregate = std::ranges::any_of(
      std::to_array({Feature::kCountStar, Feature::kCountColumn, Feature::kSum, Feature::kAvg,
                     Feature::kMin, Feature::kMax, Feature::kCountDistinct, Feature::kVariance}),
      [&](Feature f) { return q.features.Has(f); });
  const bool rows = q.features.Has(Feature::kColumns) || q.features.Has(Feature::kStar) ||
                    q.features.Has(Feature::kGroupBy) ||
                    ((q.features.Has(Feature::kConstant) || q.features.Has(Feature::kArithmetic) ||
                      q.features.Has(Feature::kStringFunctions) || q.features.Has(Feature::kCase) ||
                      q.features.Has(Feature::kTimestamps)) &&
                     !aggregate);
  const bool ordered = q.features.Has(Feature::kOrderBy);
  EXPECT_EQ(q.sort, rows && !ordered ? SortMode::kRowSort : SortMode::kNoSort) << q.sql;
  EXPECT_EQ(
      q.unordered_limit,
      rows && !ordered && (q.features.Has(Feature::kLimit) || q.features.Has(Feature::kOffset)))
      << q.sql;
}

void CheckValue(const GeneratedQuery& q, const std::vector<GenTable>& tables, ValueCoverage& cov) {
  SCOPED_TRACE(q.sql);
  CheckRowShape(q);
  const auto parsed = sql::Parse(q.sql);
  ASSERT_TRUE(parsed.has_value()) << parsed.error().message;
  const sql::SelectStatement& stmt = *parsed;
  ++cov.queries;
  cov.joined += stmt.from.size() > 1 ? 1 : 0;
  std::vector<const sql::SubqueryExpr*> all;
  DeepSubqueries(stmt, all);
  // Where its subqueries may sit: one top-level conjunct of WHERE holds them all -- EXISTS under
  // its own NOT, the bounds of a BETWEEN, or one operand of a comparison.
  std::vector<const sql::SubqueryExpr*> values;
  const sql::SubqueryExpr* exists = nullptr;
  std::size_t conjuncts = 0;
  for (const sql::Expr& conjunct : stmt.where) {
    const sql::Expr* e = &conjunct;
    bool negated = false;
    if (const auto* unary = std::get_if<sql::UnaryExpr>(e);
        unary != nullptr && unary->op == sql::UnaryOp::kNot) {
      e = &*unary->operand;
      negated = true;
    }
    const auto scalar = [](const sql::Expr& side) -> const sql::SubqueryExpr* {
      const auto* sub = std::get_if<sql::SubqueryExpr>(&side);
      return sub != nullptr && sub->kind == sql::SubqueryExpr::Kind::kScalar ? sub : nullptr;
    };
    if (const auto* sub = std::get_if<sql::SubqueryExpr>(e);
        sub != nullptr && sub->kind == sql::SubqueryExpr::Kind::kExists) {
      ++conjuncts;
      exists = sub;
      ++cov.exists;
      cov.not_exists += negated ? 1 : 0;
    } else if (const auto* between = std::get_if<sql::BetweenExpr>(e);
               between != nullptr && !negated && scalar(*between->low) != nullptr &&
               scalar(*between->high) != nullptr) {
      ++conjuncts;
      ++cov.between;
      values = {scalar(*between->low), scalar(*between->high)};
    } else if (const auto* binary = std::get_if<sql::BinaryExpr>(e);
               binary != nullptr && !negated && binary->op >= sql::BinaryOp::kEq &&
               binary->op <= sql::BinaryOp::kGe &&
               (scalar(*binary->left) != nullptr || scalar(*binary->right) != nullptr)) {
      ++conjuncts;
      ++cov.comparison;
      cov.block_first += scalar(*binary->left) != nullptr ? 1 : 0;
      values = {scalar(*binary->left) != nullptr ? scalar(*binary->left) : scalar(*binary->right)};
    }
  }
  ASSERT_EQ(conjuncts, 1U) << "one top-level conjunct of WHERE holds the value";
  ASSERT_EQ(all.size(), exists != nullptr ? 1U : values.size())
      << "no subquery elsewhere, and none inside a block";
  if (exists != nullptr) {
    CheckOwnColumns(*exists->query, tables);
    const sql::SelectStatement& block = *exists->query;
    if (!block.set_operation.empty()) {
      cov.exists_union +=
          std::ranges::any_of(block.set_operation,
                              [](const sql::SetBranch& b) { return b.op == sql::SetOp::kUnion; })
              ? 1
              : 0;
    } else {
      cov.exists_star += block.items.size() == 1 && block.items[0].star() != nullptr ? 1 : 0;
      cov.exists_rows += AtMostOneRow(block) ? 0 : 1;
    }
    return;
  }
  for (const sql::SubqueryExpr* value : values) {
    const sql::SelectStatement& block = *value->query;
    CheckOwnColumns(block, tables);
    EXPECT_TRUE(AtMostOneRow(block)) << "a value block of at most one row";
    for (const sql::SetBranch& branch : block.set_operation) {
      cov.intersect += branch.op == sql::SetOp::kIntersect ? 1 : 0;
      cov.except += branch.op == sql::SetOp::kExcept ? 1 : 0;
      cov.set_all += branch.all ? 1 : 0;
    }
    if (!block.set_operation.empty()) {
      continue;
    }
    EXPECT_FALSE(block.items.empty());
    EXPECT_EQ(block.items.at(0).star(), nullptr);
    cov.limit_zero += block.limit == 0 ? 1 : 0;
    cov.having += block.having.empty() ? 0 : 1;
    if (block.limit == 1) {
      ++cov.first_value;
      EXPECT_EQ(block.order_by.size(), 1U) << "LIMIT 1 under an ORDER BY, so it reads one value";
      cov.descending += !block.order_by.empty() && block.order_by[0].descending ? 1 : 0;
      cov.offset += block.offset.has_value() ? 1 : 0;
      cov.grouped += block.group_by.empty() ? 0 : 1;
    }
  }
}

// What an uncorrelated value writes (ADR 0041's SQ4a): one top-level conjunct, its blocks over one
// named table each, unqualified, value blocks of at most one row whatever the data, and every form
// and shape.
TEST(QueryGenerator, UncorrelatedValuesAreAtMostOneRowAndReadOnlyTheirTable) {
  ValueCoverage cov;
  const std::vector<GenTable> tables = JoinTables();
  const auto gen = MakeOver(tables, 67, {.supported = kSupportedFeatures, .target_percent = 0});
  for (uint64_t i = 0; i < 12000; ++i) {
    const auto q = gen.Generate(i);
    if (q.features.Has(Feature::kUncorrelatedValue)) {
      ASSERT_NO_FATAL_FAILURE(CheckValue(q, tables, cov)) << i;
    }
  }
  // Measured: 1623 values, 908 comparisons (259 block first), 257 BETWEEN forms and 458 EXISTS
  // (193 NOT); value blocks 787 first values (317 descending, 220 after an OFFSET, 247 grouped),
  // 234 LIMIT 0, 218 HAVING, 78 INTERSECT, 105 EXCEPT, 58 ALL; EXISTS blocks 56 stars, 190 of any
  // row count, 97 with a UNION; 1088 beside a join.
  EXPECT_GT(cov.queries, 1000) << "values: " << cov.queries;
  EXPECT_GT(cov.comparison, 600);
  EXPECT_GT(cov.block_first, 150) << "(SELECT ...) <op> probe";
  EXPECT_GT(cov.between, 150);
  EXPECT_GT(cov.exists, 300);
  EXPECT_GT(cov.not_exists, 100);
  EXPECT_GT(cov.first_value, 500);
  EXPECT_GT(cov.descending, 200);
  EXPECT_GT(cov.offset, 120);
  EXPECT_GT(cov.grouped, 150);
  EXPECT_GT(cov.limit_zero, 150);
  EXPECT_GT(cov.having, 120);
  EXPECT_GT(cov.intersect, 40);
  EXPECT_GT(cov.except, 50);
  EXPECT_GT(cov.set_all, 30);
  EXPECT_GT(cov.exists_star, 30);
  EXPECT_GT(cov.exists_rows, 100);
  EXPECT_GT(cov.exists_union, 50);
  EXPECT_GT(cov.joined, 600) << "a value beside a join";
}

// A value inside a condition draws from a stream of its own (ADR 0041's SQ1) and fires only where
// no subquery conjunct above it did, so declaring it changes the queries that take one and no
// others.
TEST(QueryGenerator, ConditionValuesChangeOnlyTheirQueries) {
  const auto with =
      MakeOver(JoinTables(), 73, {.supported = kSupportedFeatures, .target_percent = 0});
  const auto without = MakeOver(
      JoinTables(), 73,
      {.supported = kSupportedFeatures.Minus({Feature::kConditionValue}), .target_percent = 0});
  int took = 0;
  int same = 0;
  for (uint64_t i = 0; i < 4000; ++i) {
    const auto q = with.Generate(i);
    const auto plain = without.Generate(i);
    EXPECT_FALSE(plain.features.Has(Feature::kConditionValue)) << plain.sql;
    if (q.features.Has(Feature::kConditionValue)) {
      ++took;
      // It never displaces another subquery conjunct, and it only removes rows.
      for (const Feature other :
           {Feature::kInSubquery, Feature::kScalarSubquery, Feature::kCorrelatedExists,
            Feature::kCorrelatedAggregate, Feature::kUncorrelatedValue}) {
        EXPECT_FALSE(q.features.Has(other)) << q.sql;
      }
      EXPECT_EQ(q.row_bound, plain.row_bound) << q.sql;
      continue;
    }
    ++same;
    EXPECT_EQ(q.sql, plain.sql) << i;
    EXPECT_EQ(q.features, plain.features) << i;
  }
  EXPECT_GT(took, 200);
  EXPECT_GT(same, 2000);
}

// What a value inside a condition writes (ADR 0041's SQ1): its blocks over one named table each,
// unqualified, value blocks of at most one row whatever the data, no IN subquery, and every form.
TEST(QueryGenerator, ConditionValuesAreAtMostOneRowAndReadOnlyTheirTable) {
  std::vector<GenTable> tables = JoinTables();
  // Data strictly inside every integer column's type, as the files' statistics give it, so that the
  // value plus 1 form, which needs it, is written too.
  for (GenTable& table : tables) {
    for (GenColumn& column : table.columns) {
      if (column.kind == ValueKind::kInteger) {
        column.data_min = column.min + 1;
        column.data_max = column.max - 1;
      }
    }
  }
  const auto gen = MakeOver(tables, 71, {.supported = kSupportedFeatures, .target_percent = 0});
  int queries = 0;
  int ors = 0;
  int nots = 0;
  int cases = 0;
  int plus = 0;
  int ins = 0;
  int betweens = 0;
  int exists = 0;
  int pairs = 0;
  int compared = 0;     // two values, one on each side of a comparison
  int case_exists = 0;  // a CASE over an EXISTS
  for (uint64_t i = 0; i < 12000; ++i) {
    const auto q = gen.Generate(i);
    if (!q.features.Has(Feature::kConditionValue)) {
      continue;
    }
    SCOPED_TRACE(q.sql);
    ASSERT_NO_FATAL_FAILURE(CheckRowShape(q));
    const auto parsed = sql::Parse(q.sql);
    ASSERT_TRUE(parsed.has_value()) << parsed.error().message;
    ++queries;
    std::vector<const sql::SubqueryExpr*> all;
    DeepSubqueries(*parsed, all);
    ASSERT_FALSE(all.empty());
    int scalars = 0;
    for (const sql::SubqueryExpr* sub : all) {
      ASSERT_NE(sub->kind, sql::SubqueryExpr::Kind::kIn) << "an IN subquery is SQ7's";
      CheckOwnColumns(*sub->query, tables);
      if (sub->kind == sql::SubqueryExpr::Kind::kScalar) {
        ++scalars;
        EXPECT_TRUE(AtMostOneRow(*sub->query)) << "a value block of at most one row";
      } else {
        ++exists;
      }
    }
    pairs += scalars == 2 ? 1 : 0;
    // The form, from the conjunct that holds the subqueries: WHERE's top-level AND flattened.
    std::vector<const sql::Expr*> conjuncts;
    std::vector<const sql::Expr*> pending;
    for (const sql::Expr& e : parsed->where) {
      pending.push_back(&e);
    }
    while (!pending.empty()) {
      const sql::Expr* e = pending.back();
      pending.pop_back();
      if (const auto* both = std::get_if<sql::BinaryExpr>(e);
          both != nullptr && both->op == sql::BinaryOp::kAnd) {
        pending.push_back(&*both->left);
        pending.push_back(&*both->right);
      } else {
        conjuncts.push_back(e);
      }
    }
    for (const sql::Expr* e : conjuncts) {
      if (!sql::ToSql(*e).contains("SELECT")) {
        continue;
      }
      if (const auto* binary = std::get_if<sql::BinaryExpr>(e)) {
        ors += binary->op == sql::BinaryOp::kOr ? 1 : 0;
        cases += std::holds_alternative<sql::CaseExpr>(*binary->left) ? 1 : 0;
        case_exists += std::holds_alternative<sql::CaseExpr>(*binary->left) &&
                               sql::ToSql(*binary->left).contains("EXISTS")
                           ? 1
                           : 0;
        const bool comparison =
            binary->op >= sql::BinaryOp::kEq && binary->op <= sql::BinaryOp::kGe;
        compared += comparison && sql::ToSql(*binary->left).contains("SELECT") &&
                            sql::ToSql(*binary->right).contains("SELECT")
                        ? 1
                        : 0;
        const auto* sum = std::get_if<sql::BinaryExpr>(&*binary->right);
        plus += sum != nullptr && sum->op == sql::BinaryOp::kAdd ? 1 : 0;
      }
      nots += std::holds_alternative<sql::UnaryExpr>(*e) ? 1 : 0;
      ins += std::holds_alternative<sql::InExpr>(*e) ? 1 : 0;
      betweens += std::holds_alternative<sql::BetweenExpr>(*e) ? 1 : 0;
    }
  }
  EXPECT_GT(queries, 1000) << "values in conditions: " << queries;
  EXPECT_GT(ors, 150);
  EXPECT_GT(nots, 80);
  EXPECT_GT(cases, 150);
  EXPECT_GT(plus, 30);
  EXPECT_GT(ins, 60);
  EXPECT_GT(betweens, 60);
  EXPECT_GT(exists, 150);
  EXPECT_GT(pairs, 200) << "IN lists, BETWEEN and two values compared";
  EXPECT_GT(compared, 50) << "two values compared";
  EXPECT_GT(case_exists, 50) << "a CASE over an EXISTS";
}

// A value inside a HAVING condition (ADR 0041's SQ1b) draws from a stream of its own and fires only
// where the query holds no other subquery, so declaring it changes the queries that take one and no
// others; each is one more HAVING conjunct over a GROUP BY key, whose value blocks return at most
// one row and read only their own table.
TEST(QueryGenerator, HavingValuesChangeOnlyTheirQueries) {
  const auto with =
      MakeOver(JoinTables(), 79, {.supported = kSupportedFeatures, .target_percent = 0});
  const auto without = MakeOver(
      JoinTables(), 79,
      {.supported = kSupportedFeatures.Minus({Feature::kHavingValue}), .target_percent = 0});
  const std::vector<GenTable> tables = JoinTables();
  int took = 0;
  int same = 0;
  for (uint64_t i = 0; i < 16000; ++i) {
    const auto q = with.Generate(i);
    const auto plain = without.Generate(i);
    EXPECT_FALSE(plain.features.Has(Feature::kHavingValue)) << plain.sql;
    if (!q.features.Has(Feature::kHavingValue)) {
      ++same;
      EXPECT_EQ(q.sql, plain.sql) << i;
      EXPECT_EQ(q.features, plain.features) << i;
      continue;
    }
    ++took;
    SCOPED_TRACE(q.sql);
    EXPECT_TRUE(q.features.Has(Feature::kHaving));
    for (const Feature other :
         {Feature::kInSubquery, Feature::kScalarSubquery, Feature::kCorrelatedExists,
          Feature::kCorrelatedAggregate, Feature::kUncorrelatedValue, Feature::kConditionValue}) {
      EXPECT_FALSE(q.features.Has(other));
    }
    const auto parsed = sql::Parse(q.sql);
    ASSERT_TRUE(parsed.has_value()) << parsed.error().message;
    ASSERT_FALSE(parsed->having.empty());
    std::vector<const sql::SubqueryExpr*> all;
    DeepSubqueries(*parsed, all);
    ASSERT_FALSE(all.empty());
    for (const sql::SubqueryExpr* sub : all) {
      ASSERT_NE(sub->kind, sql::SubqueryExpr::Kind::kIn) << "an IN subquery is SQ7's";
      CheckOwnColumns(*sub->query, tables);
      if (sub->kind == sql::SubqueryExpr::Kind::kScalar) {
        EXPECT_TRUE(AtMostOneRow(*sub->query)) << "a value block of at most one row";
      }
    }
    // Every subquery is in HAVING: the query's WHERE holds none.
    for (const sql::Expr& e : parsed->where) {
      EXPECT_FALSE(sql::ToSql(e).contains("SELECT")) << "no subquery in WHERE";
    }
  }
  EXPECT_GT(took, 50) << "values in HAVING: " << took;
  EXPECT_GT(same, 6000);
}

// A value in a select item (ADR 0041's SQ2a) draws from a stream of its own and fires only in a
// projection whose query holds no other subquery, so declaring it changes the queries that take
// one and no others; each is one more select item, last, over no GROUP BY, HAVING or aggregate,
// whose value blocks return at most one row and read only their own table.
TEST(QueryGenerator, ItemValuesChangeOnlyTheirQueries) {
  const auto with =
      MakeOver(JoinTables(), 83, {.supported = kSupportedFeatures, .target_percent = 0});
  const auto without =
      MakeOver(JoinTables(), 83,
               {.supported = kSupportedFeatures.Minus({Feature::kItemValue}), .target_percent = 0});
  const std::vector<GenTable> tables = JoinTables();
  int took = 0;
  int same = 0;
  int bare = 0;     // the value alone
  int cases = 0;    // a CASE WHEN over a condition
  int exists = 0;   // an EXISTS among the conditions
  int starred = 0;  // after a star
  for (uint64_t i = 0; i < 12000; ++i) {
    const auto q = with.Generate(i);
    const auto plain = without.Generate(i);
    EXPECT_FALSE(plain.features.Has(Feature::kItemValue)) << plain.sql;
    if (!q.features.Has(Feature::kItemValue)) {
      ++same;
      EXPECT_EQ(q.sql, plain.sql) << i;
      EXPECT_EQ(q.features, plain.features) << i;
      continue;
    }
    ++took;
    SCOPED_TRACE(q.sql);
    ASSERT_NO_FATAL_FAILURE(CheckRowShape(q));
    EXPECT_EQ(q.row_bound, plain.row_bound);
    for (const Feature other :
         {Feature::kInSubquery, Feature::kScalarSubquery, Feature::kCorrelatedExists,
          Feature::kCorrelatedAggregate, Feature::kUncorrelatedValue, Feature::kConditionValue,
          Feature::kHavingValue, Feature::kGroupBy, Feature::kHaving}) {
      EXPECT_FALSE(q.features.Has(other)) << FeatureName(other);
    }
    const auto parsed = sql::Parse(q.sql);
    ASSERT_TRUE(parsed.has_value()) << parsed.error().message;
    ASSERT_GE(parsed->items.size(), 2U);
    // Every subquery is in the last select item: the others and WHERE hold none.
    const sql::SelectExpr* last = parsed->items.back().expr();
    ASSERT_NE(last, nullptr);
    std::vector<const sql::SubqueryExpr*> in_last;
    DeepSubqueries(*last, in_last);
    std::vector<const sql::SubqueryExpr*> all;
    DeepSubqueries(*parsed, all);
    ASSERT_FALSE(in_last.empty());
    EXPECT_EQ(all.size(), in_last.size());
    for (const sql::SubqueryExpr* sub : all) {
      ASSERT_NE(sub->kind, sql::SubqueryExpr::Kind::kIn) << "an IN subquery is SQ7's";
      CheckOwnColumns(*sub->query, tables);
      if (sub->kind == sql::SubqueryExpr::Kind::kScalar) {
        EXPECT_TRUE(AtMostOneRow(*sub->query)) << "a value block of at most one row";
      } else {
        ++exists;
      }
    }
    bare += std::holds_alternative<sql::SubqueryExpr>(*last) ? 1 : 0;
    cases += std::holds_alternative<sql::CaseExpr>(*last) ? 1 : 0;
    starred += parsed->items.front().star() != nullptr ? 1 : 0;
  }
  EXPECT_GT(took, 350) << "values in select items: " << took << ", alone " << bare << ", in a CASE "
                       << cases << ", EXISTS " << exists << ", after a star " << starred;
  EXPECT_GT(same, 6000);
  EXPECT_GT(bare, 150);
  EXPECT_GT(cases, 150);
  EXPECT_GT(exists, 30);
  EXPECT_GT(starred, 80);
}

// A value in a block that aggregates (ADR 0041's SQ2b), on item_value's terms: its own stream, only
// where the query holds no other subquery, one more select item, last, whose value blocks return
// at most one row: the value alone, or a COUNT of a CASE over a condition with values.
TEST(QueryGenerator, GroupValuesChangeOnlyTheirQueries) {
  const auto with =
      MakeOver(JoinTables(), 89, {.supported = kSupportedFeatures, .target_percent = 0});
  const auto without = MakeOver(
      JoinTables(), 89,
      {.supported = kSupportedFeatures.Minus({Feature::kGroupValue}), .target_percent = 0});
  const std::vector<GenTable> tables = JoinTables();
  int took = 0;
  int same = 0;
  int bare = 0;     // the value alone
  int counted = 0;  // a COUNT of a CASE over a condition
  int grouped = 0;
  for (uint64_t i = 0; i < 12000; ++i) {
    const auto q = with.Generate(i);
    const auto plain = without.Generate(i);
    EXPECT_FALSE(plain.features.Has(Feature::kGroupValue)) << plain.sql;
    if (!q.features.Has(Feature::kGroupValue)) {
      ++same;
      EXPECT_EQ(q.sql, plain.sql) << i;
      EXPECT_EQ(q.features, plain.features) << i;
      continue;
    }
    ++took;
    SCOPED_TRACE(q.sql);
    ASSERT_NO_FATAL_FAILURE(CheckRowShape(q));
    EXPECT_EQ(q.row_bound, plain.row_bound);
    for (const Feature other :
         {Feature::kInSubquery, Feature::kScalarSubquery, Feature::kCorrelatedExists,
          Feature::kCorrelatedAggregate, Feature::kUncorrelatedValue, Feature::kConditionValue,
          Feature::kHavingValue, Feature::kItemValue}) {
      EXPECT_FALSE(q.features.Has(other)) << FeatureName(other);
    }
    const auto parsed = sql::Parse(q.sql);
    ASSERT_TRUE(parsed.has_value()) << parsed.error().message;
    ASSERT_GE(parsed->items.size(), 2U);
    const sql::SelectExpr* last = parsed->items.back().expr();
    ASSERT_NE(last, nullptr);
    std::vector<const sql::SubqueryExpr*> in_last;
    DeepSubqueries(*last, in_last);
    std::vector<const sql::SubqueryExpr*> all;
    DeepSubqueries(*parsed, all);
    ASSERT_FALSE(in_last.empty());
    EXPECT_EQ(all.size(), in_last.size());
    for (const sql::SubqueryExpr* sub : all) {
      ASSERT_NE(sub->kind, sql::SubqueryExpr::Kind::kIn) << "an IN subquery is SQ7's";
      CheckOwnColumns(*sub->query, tables);
      if (sub->kind == sql::SubqueryExpr::Kind::kScalar) {
        EXPECT_TRUE(AtMostOneRow(*sub->query)) << "a value block of at most one row";
      }
    }
    bare += std::holds_alternative<sql::SubqueryExpr>(*last) ? 1 : 0;
    counted += std::holds_alternative<sql::AggregateCall>(*last) ? 1 : 0;
    grouped += parsed->group_by.empty() && parsed->grouping.empty() ? 0 : 1;
  }
  EXPECT_GT(took, 250) << "values in blocks that aggregate: " << took << ", alone " << bare
                       << ", in a COUNT " << counted << ", grouped " << grouped;
  EXPECT_GT(same, 6000);
  EXPECT_GT(bare, 120);
  EXPECT_GT(counted, 120);
  EXPECT_GT(grouped, 90);
}

// An IN or NOT IN inside a condition (ADR 0041's SQ7a), a null-aware mark: drawn last, from a
// stream of its own, only where the query holds no other subquery, so declaring it changes the
// queries that take one and no others, and every other subquery feature keeps its queries.
TEST(QueryGenerator, InMarksChangeOnlyTheirQueries) {
  // Without kInForm, kCorrelatedEmptyValue, kCorrelatedConditionValue, kCorrelatedItemValue and
  // kCorrelatedExistsMark, drawn after a mark only where none fired, so that a query a mark leaves
  // out holds no subquery at all.
  const FeatureSet supported = kSupportedFeatures.Minus(
      {Feature::kInForm, Feature::kCorrelatedEmptyValue, Feature::kCorrelatedConditionValue,
       Feature::kCorrelatedItemValue, Feature::kCorrelatedExistsMark});
  const auto with = MakeOver(JoinTables(), 97, {.supported = supported, .target_percent = 0});
  const auto without = MakeOver(
      JoinTables(), 97, {.supported = supported.Minus({Feature::kInMark}), .target_percent = 0});
  int took = 0;
  int same = 0;
  for (uint64_t i = 0; i < 12000; ++i) {
    const auto q = with.Generate(i);
    const auto plain = without.Generate(i);
    EXPECT_FALSE(plain.features.Has(Feature::kInMark)) << plain.sql;
    if (!q.features.Has(Feature::kInMark)) {
      ++same;
      EXPECT_EQ(q.sql, plain.sql) << i;
      EXPECT_EQ(q.features, plain.features) << i;
      continue;
    }
    ++took;
    SCOPED_TRACE(q.sql);
    EXPECT_FALSE(HasSubquery(plain)) << "it displaces no other subquery: " << plain.sql;
    EXPECT_EQ(q.row_bound, plain.row_bound);
    for (const Feature other :
         {Feature::kInSubquery, Feature::kScalarSubquery, Feature::kCorrelatedExists,
          Feature::kCorrelatedAggregate, Feature::kUncorrelatedValue, Feature::kConditionValue,
          Feature::kHavingValue, Feature::kItemValue, Feature::kGroupValue}) {
      EXPECT_FALSE(q.features.Has(other)) << FeatureName(other);
    }
  }
  EXPECT_GT(took, 450) << "IN marks: " << took;
  EXPECT_GT(same, 6000);
}

// Whether `e` is a bare IN subquery or NOTs over one alone: a semi or an anti join as a conjunct
// (kInSubquery's forms, and the NOTs SQ7b folds into one), not a mark.
bool SemiOrAntiJoin(const sql::Expr& e) {
  const sql::Expr* inner = &e;
  while (const auto* unary = std::get_if<sql::UnaryExpr>(inner)) {
    if (unary->op != sql::UnaryOp::kNot) {
      break;
    }
    inner = &*unary->operand;
  }
  const auto* sub = std::get_if<sql::SubqueryExpr>(inner);
  return sub != nullptr && sub->kind == sql::SubqueryExpr::Kind::kIn;
}

// What an IN mark writes: one or two IN subqueries (the three-valued CASE writes its mark twice,
// alike), uncorrelated sets over one named table whose columns are unqualified and of the probe's
// type family, inside a condition and never a bare conjunct; in WHERE, HAVING, a select item and
// ORDER BY, and every set shape.
TEST(QueryGenerator, InMarksAreConditionsOverUncorrelatedSets) {
  const std::vector<GenTable> tables = JoinTables();
  const auto gen = MakeOver(tables, 101, {.supported = kSupportedFeatures, .target_percent = 0});
  int queries = 0;
  int where = 0;
  int having = 0;
  int items = 0;
  int counted = 0;  // inside an aggregate's argument
  int ordered = 0;
  int negated = 0;
  int twice = 0;  // the three-valued CASE
  int ors = 0;
  int nots = 0;
  int cases = 0;
  int null_filters = 0;  // a set's WHERE (IS [NOT] NULL, a comparison)
  int limits = 0;
  int distincts = 0;
  int groups = 0;
  int case_sets = 0;
  for (uint64_t i = 0; i < 20000; ++i) {
    const auto q = gen.Generate(i);
    if (!q.features.Has(Feature::kInMark)) {
      continue;
    }
    SCOPED_TRACE(q.sql);
    ASSERT_NO_FATAL_FAILURE(CheckRowShape(q));
    const auto parsed = sql::Parse(q.sql);
    ASSERT_TRUE(parsed.has_value()) << parsed.error().message;
    ++queries;
    std::vector<const sql::SubqueryExpr*> all;
    DeepSubqueries(*parsed, all);
    ASSERT_GE(all.size(), 1U);
    ASSERT_LE(all.size(), 2U);
    // Alike up to the identifiers' case and quotes, which Render draws per token.
    const auto spelled = [](const sql::SubqueryExpr& sub) {
      std::string text = Lower(sql::ToSql(*sub.query));
      std::erase(text, '"');
      return text;
    };
    EXPECT_TRUE(all.size() == 1 || spelled(*all[0]) == spelled(*all[1]))
        << "a mark written twice is written alike";
    twice += all.size() == 2 ? 1 : 0;
    for (const sql::SubqueryExpr* sub : all) {
      ASSERT_EQ(sub->kind, sql::SubqueryExpr::Kind::kIn);
      negated += sub->negated ? 1 : 0;
      const sql::SelectStatement& set = *sub->query;
      ASSERT_TRUE(set.set_operation.empty()) << "no IN over a set operation";
      ASSERT_EQ(set.items.size(), 1U);
      ASSERT_EQ(set.from.size(), 1U);
      const sql::TableRef* ref = set.from.front().table();
      ASSERT_NE(ref, nullptr);
      EXPECT_EQ(ref->kind, sql::TableRef::Kind::kName);
      const auto table = std::ranges::find_if(
          tables, [&](const GenTable& t) { return Lower(t.name) == Lower(ref->name); });
      ASSERT_NE(table, tables.end()) << ref->name;
      std::vector<const sql::Expr*> parts;
      parts.push_back(set.items.front().expr());
      for (const sql::Expr& e : set.where) {
        parts.push_back(&e);
      }
      for (const sql::Expr& e : set.group_by) {
        parts.push_back(&e);
      }
      for (const sql::OrderItem& item : set.order_by) {
        parts.push_back(&item.expr);
        EXPECT_TRUE(set.limit.has_value());
      }
      EXPECT_TRUE(set.order_by.size() == 1 || !set.limit.has_value())
          << "a LIMIT follows the set's full order";
      for (const sql::Expr* part : parts) {
        ASSERT_NE(part, nullptr);
        ForEachNode(*part, [&](const sql::Expr& node) {
          EXPECT_FALSE(std::holds_alternative<sql::SubqueryExpr>(node));
          if (const auto* column = std::get_if<sql::ColumnRef>(&node)) {
            EXPECT_TRUE(column->qualifier.empty()) << column->name;
            EXPECT_TRUE(std::ranges::any_of(
                table->columns,
                [&](const GenColumn& c) { return Lower(c.name) == Lower(column->name); }))
                << column->name << " is no column of " << table->name;
          }
        });
      }
      null_filters += set.where.empty() ? 0 : 1;
      limits += set.limit.has_value() ? 1 : 0;
      distincts += set.distinct ? 1 : 0;
      groups += set.group_by.empty() ? 0 : 1;
      case_sets += std::holds_alternative<sql::CaseExpr>(*set.items.front().expr()) ? 1 : 0;
      // The probe reads a column, and computes nothing that could overflow.
      if (!sub->operand.has_value()) {
        ADD_FAILURE() << "an IN subquery without a probe";
        continue;
      }
      const sql::Expr& probe = **sub->operand;
      const auto* aggregate = std::get_if<sql::AggregateCall>(&probe);
      EXPECT_TRUE(std::holds_alternative<sql::ColumnRef>(probe) ||
                  (aggregate != nullptr && aggregate->arg.has_value() &&
                   std::holds_alternative<sql::ColumnRef>(**aggregate->arg)))
          << sql::ToSql(probe);
    }
    // Where the marks stand: inside one WHERE or HAVING conjunct (never a bare semi or anti join),
    // one select item or one ORDER BY item.
    const auto holds = [](const sql::Expr& e) { return sql::ToSql(e).contains("SELECT"); };
    const auto conjunct = [&](const std::vector<sql::Expr>& conjuncts) {
      int n = 0;
      for (const sql::Expr& e : conjuncts) {
        if (!holds(e)) {
          continue;
        }
        ++n;
        EXPECT_FALSE(SemiOrAntiJoin(e)) << "a mark, not a semi or an anti join";
        if (const auto* binary = std::get_if<sql::BinaryExpr>(&e)) {
          ors += binary->op == sql::BinaryOp::kOr ? 1 : 0;
          cases += std::holds_alternative<sql::CaseExpr>(*binary->left) ? 1 : 0;
        }
        nots += std::holds_alternative<sql::UnaryExpr>(e) ? 1 : 0;
      }
      return n;
    };
    const int in_where = conjunct(parsed->where);
    const int in_having = conjunct(parsed->having);
    int in_items = 0;
    for (const sql::SelectItem& item : parsed->items) {
      if (item.expr() != nullptr && holds(*item.expr())) {
        ++in_items;
        counted += std::holds_alternative<sql::AggregateCall>(*item.expr()) ? 1 : 0;
      }
    }
    int in_order = 0;
    for (const sql::OrderItem& item : parsed->order_by) {
      in_order += holds(item.expr) ? 1 : 0;
    }
    EXPECT_EQ(in_where + in_having + in_items + in_order, 1) << "one place";
    where += in_where;
    having += in_having;
    items += in_items;
    ordered += in_order;
  }
  EXPECT_GT(queries, 800) << "IN marks: " << queries << ", WHERE " << where << ", HAVING " << having
                          << ", items " << items << " (" << counted << " in a COUNT), ORDER BY "
                          << ordered << "; NOT IN " << negated << ", three-valued " << twice
                          << ", OR " << ors << ", NOT " << nots << ", CASE " << cases
                          << "; sets: WHERE " << null_filters << ", LIMIT " << limits
                          << ", DISTINCT " << distincts << ", GROUP BY " << groups << ", CASE "
                          << case_sets;
  EXPECT_GT(where, 420);
  EXPECT_GT(having, 120);
  EXPECT_GT(items, 190);
  EXPECT_GT(counted, 140);
  EXPECT_GT(ordered, 45);
  EXPECT_GT(negated, 400);
  EXPECT_GT(twice, 170);
  EXPECT_GT(ors, 130);
  EXPECT_GT(nots, 130);
  EXPECT_GT(cases, 280);
  EXPECT_GT(null_filters, 380);
  EXPECT_GT(limits, 120);
  EXPECT_GT(distincts, 115);
  EXPECT_GT(groups, 120);
  EXPECT_GT(case_sets, 110);
}

// SQ7b's IN forms (ADR 0041): drawn right after an IN mark, from a stream of their own, only where
// the query holds no other subquery and no mark, so declaring them changes the queries that take
// one and no others.
TEST(QueryGenerator, InFormsChangeOnlyTheirQueries) {
  // Without kCorrelatedEmptyValue, kCorrelatedConditionValue, kCorrelatedItemValue and
  // kCorrelatedExistsMark, drawn after the forms only where none fired, so that a query a form
  // leaves out holds no subquery at all.
  const FeatureSet supported =
      kSupportedFeatures.Minus({Feature::kCorrelatedEmptyValue, Feature::kCorrelatedConditionValue,
                                Feature::kCorrelatedItemValue, Feature::kCorrelatedExistsMark});
  const auto with = MakeOver(JoinTables(), 103, {.supported = supported, .target_percent = 0});
  const auto without = MakeOver(
      JoinTables(), 103, {.supported = supported.Minus({Feature::kInForm}), .target_percent = 0});
  int took = 0;
  int same = 0;
  for (uint64_t i = 0; i < 12000; ++i) {
    const auto q = with.Generate(i);
    const auto plain = without.Generate(i);
    EXPECT_FALSE(plain.features.Has(Feature::kInForm)) << plain.sql;
    if (!q.features.Has(Feature::kInForm)) {
      ++same;
      EXPECT_EQ(q.sql, plain.sql) << i;
      EXPECT_EQ(q.features, plain.features) << i;
      continue;
    }
    ++took;
    SCOPED_TRACE(q.sql);
    EXPECT_FALSE(HasSubquery(plain)) << "it displaces no other subquery: " << plain.sql;
    EXPECT_EQ(q.row_bound, plain.row_bound);
    for (const Feature other :
         {Feature::kInSubquery, Feature::kScalarSubquery, Feature::kCorrelatedExists,
          Feature::kCorrelatedAggregate, Feature::kUncorrelatedValue, Feature::kConditionValue,
          Feature::kHavingValue, Feature::kItemValue, Feature::kGroupValue, Feature::kInMark}) {
      EXPECT_FALSE(q.features.Has(other)) << FeatureName(other);
    }
  }
  EXPECT_GT(took, 380) << "IN forms: " << took;
  EXPECT_GT(same, 6000);
}

// The operator of an IN subquery as written, lower case and without the layout's spaces and
// comments: "in", "notin", "=any", "=some", "<>all" or "!=all".
std::string InOperator(std::string_view sql, const sql::SubqueryExpr& sub) {
  const std::string written =
      Lower(std::string(sql.substr(sub.op_span.offset, sub.op_span.length)));
  std::string op;
  for (std::size_t k = 0; k < written.size();) {
    if (written.compare(k, 2, "/*") == 0) {
      const std::size_t close = written.find("*/", k + 2);
      k = close == std::string::npos ? written.size() : close + 2;
    } else if (written.compare(k, 2, "--") == 0) {
      const std::size_t newline = written.find('\n', k);
      k = newline == std::string::npos ? written.size() : newline + 1;
    } else {
      if (std::isspace(static_cast<unsigned char>(written[k])) == 0) {
        op += written[k];
      }
      ++k;
    }
  }
  return op;
}

// What an IN form writes: one or two IN subqueries (the three-valued CASE writes its mark twice,
// alike) whose sets read no enclosing block, at least one of them quantified, of a literal probe
// or over a set operation, and never another quantified comparison; a literal probe of the set's
// type family; a set operation of two or three one-column arms of one type, nothing ordering or
// limiting it; in WHERE (bare, under NOTs that fold, or inside a condition), HAVING, a select item
// and ORDER BY. Floors per form.
TEST(QueryGenerator, InFormsAreQuantifiedLiteralOrSetOperationSets) {
  const std::vector<GenTable> tables = JoinTables();
  const auto gen = MakeOver(tables, 107, {.supported = kSupportedFeatures, .target_percent = 0});
  // The kind of a column of `block`'s one named table (std::nullopt: none such).
  const auto kind_of = [&](const sql::SelectStatement& block,
                           const sql::ColumnRef& column) -> std::optional<ValueKind> {
    if (block.from.size() != 1 || block.from.front().table() == nullptr) {
      return std::nullopt;
    }
    const std::string table_name = Lower(block.from.front().table()->name);
    const auto table = std::ranges::find_if(
        tables, [&](const GenTable& t) { return Lower(t.name) == table_name; });
    if (table == tables.end()) {
      return std::nullopt;
    }
    const auto c = std::ranges::find_if(
        table->columns, [&](const GenColumn& g) { return Lower(g.name) == Lower(column.name); });
    return c == table->columns.end() ? std::nullopt : std::optional<ValueKind>(c->kind);
  };
  // Checks a block of the set (the set, or an arm): one item, one named table, unqualified columns
  // of that table, no subquery; returns the kind of the column its item reads.
  const auto check_block = [&](const sql::SelectStatement& block) -> std::optional<ValueKind> {
    EXPECT_TRUE(block.with.empty());
    EXPECT_TRUE(block.set_operation.empty());
    EXPECT_EQ(block.items.size(), 1U);
    EXPECT_EQ(block.from.size(), 1U);
    if (block.items.size() != 1 || block.from.size() != 1 ||
        block.items.front().expr() == nullptr) {
      return std::nullopt;
    }
    const sql::TableRef* ref = block.from.front().table();
    EXPECT_NE(ref, nullptr);
    if (ref == nullptr) {
      return std::nullopt;
    }
    EXPECT_EQ(ref->kind, sql::TableRef::Kind::kName);
    std::vector<const sql::Expr*> parts = {block.items.front().expr()};
    for (const sql::Expr& e : block.where) {
      parts.push_back(&e);
    }
    for (const sql::Expr& e : block.group_by) {
      parts.push_back(&e);
    }
    for (const sql::OrderItem& item : block.order_by) {
      parts.push_back(&item.expr);
    }
    for (const sql::Expr* part : parts) {
      ForEachNode(*part, [&](const sql::Expr& node) {
        EXPECT_FALSE(std::holds_alternative<sql::SubqueryExpr>(node));
        if (const auto* column = std::get_if<sql::ColumnRef>(&node)) {
          EXPECT_TRUE(column->qualifier.empty()) << column->name;
          EXPECT_TRUE(kind_of(block, *column).has_value())
              << column->name << " is no column of " << ref->name;
        }
      });
    }
    std::optional<ValueKind> kind;
    ForEachNode(*block.items.front().expr(), [&](const sql::Expr& node) {
      if (const auto* column = std::get_if<sql::ColumnRef>(&node);
          column != nullptr && !kind.has_value()) {
        kind = kind_of(block, *column);
      }
    });
    EXPECT_TRUE(kind.has_value());
    EXPECT_NE(kind, ValueKind::kDouble) << "never DOUBLE keys";
    return kind;
  };
  int queries = 0;
  int any = 0;
  int some = 0;
  int ne_all = 0;
  int bang_all = 0;
  int literals = 0;
  int integer_literals = 0;
  int string_literals = 0;
  int setops = 0;
  int three_arms = 0;
  int unions = 0;
  int all_unions = 0;
  int intersects = 0;
  int all_intersects = 0;
  int excepts = 0;
  int all_excepts = 0;
  int bare = 0;
  int double_nots = 0;
  int not_not_ins = 0;
  int marks = 0;  // inside an OR, a CASE or a NOT over an OR
  int where = 0;
  int having = 0;
  int items = 0;
  int ordered = 0;
  for (uint64_t i = 0; i < 20000; ++i) {
    const auto q = gen.Generate(i);
    if (!q.features.Has(Feature::kInForm)) {
      continue;
    }
    SCOPED_TRACE(q.sql);
    ASSERT_NO_FATAL_FAILURE(CheckRowShape(q));
    const auto parsed = sql::Parse(q.sql);
    ASSERT_TRUE(parsed.has_value()) << parsed.error().message;
    ++queries;
    std::vector<const sql::SubqueryExpr*> all;
    DeepSubqueries(*parsed, all);
    ASSERT_GE(all.size(), 1U);
    ASSERT_LE(all.size(), 2U);
    const auto spelled = [](const sql::SubqueryExpr& sub) {
      std::string text = Lower(sql::ToSql(*sub.query));
      std::erase(text, '"');
      return text;
    };
    EXPECT_TRUE(all.size() == 1 || spelled(*all[0]) == spelled(*all[1]))
        << "a mark written twice is written alike";
    bool new_form = false;  // quantified, a literal probe or a set operation
    for (const sql::SubqueryExpr* sub : all) {
      ASSERT_EQ(sub->kind, sql::SubqueryExpr::Kind::kIn);
      const std::string op = InOperator(q.sql, *sub);
      if (sub->negated) {
        EXPECT_TRUE(op == "notin" || op == "<>all" || op == "!=all") << op;
      } else {
        EXPECT_TRUE(op == "in" || op == "=any" || op == "=some") << op;
      }
      any += op == "=any" ? 1 : 0;
      some += op == "=some" ? 1 : 0;
      ne_all += op == "<>all" ? 1 : 0;
      bang_all += op == "!=all" ? 1 : 0;
      new_form = new_form || (op != "in" && op != "notin");
      // The set: a block of InMark's shapes, or a set operation of plain arms of one kind.
      const sql::SelectStatement& set = *sub->query;
      std::optional<ValueKind> set_kind;
      if (set.set_operation.empty()) {
        EXPECT_TRUE(set.order_by.size() == 1 || !set.limit.has_value());
        set_kind = check_block(set);
      } else {
        new_form = true;
        ++setops;
        EXPECT_TRUE(set.with.empty());
        EXPECT_TRUE(set.order_by.empty()) << "nothing orders the compound";
        EXPECT_FALSE(set.limit.has_value());
        EXPECT_FALSE(set.offset.has_value());
        EXPECT_GE(set.set_operation.size(), 2U);
        EXPECT_LE(set.set_operation.size(), 3U);
        three_arms += set.set_operation.size() == 3 ? 1 : 0;
        for (std::size_t k = 0; k < set.set_operation.size(); ++k) {
          const sql::SetBranch& arm = set.set_operation[k];
          EXPECT_TRUE(arm.query->order_by.empty());
          EXPECT_FALSE(arm.query->limit.has_value());
          EXPECT_FALSE(arm.query->distinct);
          EXPECT_TRUE(arm.query->group_by.empty());
          const std::optional<ValueKind> kind = check_block(*arm.query);
          if (k == 0) {
            set_kind = kind;
          } else {
            EXPECT_EQ(kind, set_kind) << "arms of one type family";
            unions += arm.op == sql::SetOp::kUnion && !arm.all ? 1 : 0;
            all_unions += arm.op == sql::SetOp::kUnion && arm.all ? 1 : 0;
            intersects += arm.op == sql::SetOp::kIntersect && !arm.all ? 1 : 0;
            all_intersects += arm.op == sql::SetOp::kIntersect && arm.all ? 1 : 0;
            excepts += arm.op == sql::SetOp::kExcept && !arm.all ? 1 : 0;
            all_excepts += arm.op == sql::SetOp::kExcept && arm.all ? 1 : 0;
          }
        }
      }
      // The probe: a column, MIN or MAX of one, or a literal of the set's family.
      if (!sub->operand.has_value()) {
        ADD_FAILURE() << "an IN subquery without a probe";
        continue;
      }
      if (!set_kind.has_value()) {
        ADD_FAILURE() << "a set of no known column";
        continue;
      }
      const sql::Expr& probe = **sub->operand;
      const auto* aggregate = std::get_if<sql::AggregateCall>(&probe);
      const auto* lit = std::get_if<sql::Literal>(&probe);
      const auto* cast = std::get_if<sql::CastExpr>(&probe);
      if (lit != nullptr || cast != nullptr) {
        new_form = true;
        ++literals;
        if (cast != nullptr) {
          EXPECT_EQ(*set_kind, ValueKind::kDate) << "a cast probe is a DATE";
          EXPECT_TRUE(std::holds_alternative<sql::Literal>(*cast->operand));
        } else if (lit->kind == sql::Literal::Kind::kString ||
                   lit->kind == sql::Literal::Kind::kDate) {
          EXPECT_TRUE(*set_kind == ValueKind::kVarchar || *set_kind == ValueKind::kDate)
              << "never a string against a number";
          EXPECT_TRUE(lit->kind == sql::Literal::Kind::kString || *set_kind == ValueKind::kDate);
          string_literals += *set_kind == ValueKind::kVarchar ? 1 : 0;
        } else {
          EXPECT_TRUE(*set_kind == ValueKind::kInteger || *set_kind == ValueKind::kDecimal)
              << "never a number against a VARCHAR or a DATE";
          EXPECT_TRUE(
              lit->kind == sql::Literal::Kind::kInteger ||
              (lit->kind == sql::Literal::Kind::kDecimal && *set_kind == ValueKind::kDecimal))
              << "an integer against integers";
          integer_literals += *set_kind == ValueKind::kInteger ? 1 : 0;
        }
      } else {
        EXPECT_TRUE(std::holds_alternative<sql::ColumnRef>(probe) ||
                    (aggregate != nullptr && aggregate->arg.has_value() &&
                     std::holds_alternative<sql::ColumnRef>(**aggregate->arg)))
            << sql::ToSql(probe);
      }
    }
    EXPECT_TRUE(new_form) << "a quantified IN, a literal probe or a set operation";
    // Where the forms stand: one WHERE or HAVING conjunct (bare, NOTs over the IN, or a condition
    // that holds it), one select item or one ORDER BY item.
    const auto holds = [](const sql::Expr& e) { return sql::ToSql(e).contains("SELECT"); };
    const auto conjunct = [&](const std::vector<sql::Expr>& conjuncts) {
      int n = 0;
      for (const sql::Expr& e : conjuncts) {
        if (!holds(e)) {
          continue;
        }
        ++n;
        const sql::Expr* inner = &e;
        int nots = 0;
        while (const auto* unary = std::get_if<sql::UnaryExpr>(inner)) {
          if (unary->op != sql::UnaryOp::kNot) {
            break;
          }
          ++nots;
          inner = &*unary->operand;
        }
        const auto* sub = std::get_if<sql::SubqueryExpr>(inner);
        if (sub == nullptr) {
          ++marks;
        } else if (nots == 0) {
          ++bare;
        } else {
          EXPECT_LE(nots, 2);
          EXPECT_TRUE(nots == 2 ? !sub->negated : sub->negated) << "NOTs that fold into IN";
          double_nots += nots == 2 ? 1 : 0;
          not_not_ins += nots == 1 ? 1 : 0;
        }
      }
      return n;
    };
    const int in_where = conjunct(parsed->where);
    const int in_having = conjunct(parsed->having);
    int in_items = 0;
    for (const sql::SelectItem& item : parsed->items) {
      in_items += item.expr() != nullptr && holds(*item.expr()) ? 1 : 0;
    }
    int in_order = 0;
    for (const sql::OrderItem& item : parsed->order_by) {
      in_order += holds(item.expr) ? 1 : 0;
    }
    EXPECT_EQ(in_where + in_having + in_items + in_order, 1) << "one place";
    where += in_where;
    having += in_having;
    items += in_items;
    ordered += in_order;
  }
  EXPECT_GT(queries, 600) << "IN forms: " << queries << "; = ANY " << any << ", = SOME " << some
                          << ", <> ALL " << ne_all << ", != ALL " << bang_all << "; literal probes "
                          << literals << " (integer " << integer_literals << ", string "
                          << string_literals << "); set operations " << setops << " (three arms "
                          << three_arms << "; UNION " << unions << ", UNION ALL " << all_unions
                          << ", INTERSECT " << intersects << ", INTERSECT ALL " << all_intersects
                          << ", EXCEPT " << excepts << ", EXCEPT ALL " << all_excepts << "); bare "
                          << bare << ", NOT NOT " << double_nots << ", NOT (NOT IN) " << not_not_ins
                          << ", in a condition " << marks << "; WHERE " << where << ", HAVING "
                          << having << ", items " << items << ", ORDER BY " << ordered;
  EXPECT_GT(any, 130);
  EXPECT_GT(some, 135);
  EXPECT_GT(ne_all, 75);
  EXPECT_GT(bang_all, 95);
  EXPECT_GT(literals, 210);
  EXPECT_GT(integer_literals, 90);
  EXPECT_GT(string_literals, 60);
  EXPECT_GT(setops, 360);
  EXPECT_GT(three_arms, 80);
  EXPECT_GT(unions, 65);
  EXPECT_GT(all_unions, 65);
  EXPECT_GT(intersects, 65);
  EXPECT_GT(all_intersects, 85);
  EXPECT_GT(excepts, 85);
  EXPECT_GT(all_excepts, 65);
  EXPECT_GT(bare, 70);
  EXPECT_GT(double_nots, 25);
  EXPECT_GT(not_not_ins, 65);
  EXPECT_GT(marks, 230);
  EXPECT_GT(where, 300);
  EXPECT_GT(having, 95);
  EXPECT_GT(items, 145);
  EXPECT_GT(ordered, 70);
}

// SQ6's empty values (ADR 0041): drawn last, after the IN forms, from a stream of their own, only
// where the query holds no other subquery, so declaring them changes the queries that take one and
// no others.
TEST(QueryGenerator, CorrelatedEmptyValuesChangeOnlyTheirQueries) {
  // Without kCorrelatedConditionValue, kCorrelatedItemValue and kCorrelatedExistsMark, drawn after
  // the empty values only where none fired, so that a query an empty value leaves out holds no
  // subquery at all.
  const FeatureSet supported =
      kSupportedFeatures.Minus({Feature::kCorrelatedConditionValue, Feature::kCorrelatedItemValue,
                                Feature::kCorrelatedExistsMark});
  const auto with = MakeOver(JoinTables(), 109, {.supported = supported, .target_percent = 0});
  const auto without = MakeOver(
      JoinTables(), 109,
      {.supported = supported.Minus({Feature::kCorrelatedEmptyValue}), .target_percent = 0});
  int took = 0;
  int same = 0;
  for (uint64_t i = 0; i < 12000; ++i) {
    const auto q = with.Generate(i);
    const auto plain = without.Generate(i);
    EXPECT_FALSE(plain.features.Has(Feature::kCorrelatedEmptyValue)) << plain.sql;
    if (!q.features.Has(Feature::kCorrelatedEmptyValue)) {
      ++same;
      EXPECT_EQ(q.sql, plain.sql) << i;
      EXPECT_EQ(q.features, plain.features) << i;
      continue;
    }
    ++took;
    SCOPED_TRACE(q.sql);
    EXPECT_FALSE(HasSubquery(plain)) << "it displaces no other subquery: " << plain.sql;
    EXPECT_EQ(q.row_bound, plain.row_bound);
    EXPECT_EQ(q.sort, plain.sort);
    for (const Feature other :
         {Feature::kInSubquery, Feature::kScalarSubquery, Feature::kCorrelatedExists,
          Feature::kCorrelatedAggregate, Feature::kUncorrelatedValue, Feature::kConditionValue,
          Feature::kHavingValue, Feature::kItemValue, Feature::kGroupValue, Feature::kInMark,
          Feature::kInForm}) {
      EXPECT_FALSE(q.features.Has(other)) << FeatureName(other);
    }
  }
  EXPECT_GT(took, 265) << "empty values: " << took;
  EXPECT_GT(same, 6000);
}

// What an empty value writes (ADR 0041's SQ6): one top-level WHERE conjunct that compares a
// correlated scalar subquery, a direct operand, with a literal or a qualified outer column in
// either order; the block names one table, correlates through one key of one type (= or IS NOT
// DISTINCT FROM, either way round), groups nothing and has no LIMIT. Its item is a call, COALESCE
// over a call that is NULL over no rows, a CASE over a call, a COUNT plus 1 to 9, a constant (over
// ORDER BY COUNT(*) or under a HAVING), or the variance family against the literal 0 alone (> or
// =); a HAVING compares a COUNT kind with an integer. Never (decision 29's family, docs/testing.md)
// a constant item or a HAVING without a COUNT kind in the block, never a division nor other
// arithmetic, never an AVG nor a variance against a column, never AVG of a DOUBLE. Floors per form.
TEST(QueryGenerator, CorrelatedEmptyValuesAreAggregatesOverEveryRow) {
  const std::vector<GenTable> tables = JoinTables();
  const auto gen = MakeOver(tables, 113, {.supported = kSupportedFeatures, .target_percent = 0});
  const auto table_of = [&](std::string_view name) -> const GenTable* {
    const auto t = std::ranges::find_if(
        tables, [&](const GenTable& g) { return Lower(g.name) == Lower(std::string(name)); });
    return t == tables.end() ? nullptr : &*t;
  };
  const auto column_of = [](const GenTable* table, std::string_view name) -> const GenColumn* {
    if (table == nullptr) {
      return nullptr;
    }
    const auto c = std::ranges::find_if(table->columns, [&](const GenColumn& g) {
      return Lower(g.name) == Lower(std::string(name));
    });
    return c == table->columns.end() ? nullptr : &*c;
  };
  const auto counts = [](const sql::AggregateCall& call) {
    return call.kind == sql::AggKind::kCountStar || call.kind == sql::AggKind::kCount;
  };
  const auto variance = [](const sql::AggregateCall& call) {
    return call.kind >= sql::AggKind::kStddevSamp;
  };
  const auto is_comparison = [](sql::BinaryOp op) {
    return op >= sql::BinaryOp::kEq && op <= sql::BinaryOp::kGe;
  };
  int queries = 0;
  int count_stars = 0;
  int count_columns = 0;
  int count_distincts = 0;
  int sums = 0;
  int avgs = 0;
  int extremes = 0;  // MIN and MAX
  int variances = 0;
  int calls = 0;  // the item a call
  int coalesces = 0;
  int cases = 0;
  int pluses = 0;
  int ordered_constants = 0;
  int having_constants = 0;
  int havings = 0;
  int null_equal = 0;
  int outer_first = 0;
  int against_columns = 0;
  int subquery_first = 0;
  for (uint64_t i = 0; i < 20000; ++i) {
    const auto q = gen.Generate(i);
    if (!q.features.Has(Feature::kCorrelatedEmptyValue)) {
      continue;
    }
    SCOPED_TRACE(q.sql);
    ASSERT_NO_FATAL_FAILURE(CheckRowShape(q));
    const auto parsed = sql::Parse(q.sql);
    ASSERT_TRUE(parsed.has_value()) << parsed.error().message;
    ++queries;
    std::vector<const sql::SubqueryExpr*> all;
    DeepSubqueries(*parsed, all);
    ASSERT_EQ(all.size(), 1U);
    // The conjunct: a comparison with the subquery as one operand, directly.
    const sql::BinaryExpr* comparison = nullptr;
    int holding = 0;
    for (const sql::Expr& conjunct : parsed->where) {
      std::vector<const sql::SubqueryExpr*> inside;
      DeepSubqueries(conjunct, inside);
      if (inside.empty()) {
        continue;
      }
      ++holding;
      comparison = std::get_if<sql::BinaryExpr>(&conjunct);
    }
    ASSERT_EQ(holding, 1) << "one top-level WHERE conjunct";
    ASSERT_NE(comparison, nullptr);
    ASSERT_TRUE(is_comparison(comparison->op));
    const auto* left = std::get_if<sql::SubqueryExpr>(&*comparison->left);
    const auto* right = std::get_if<sql::SubqueryExpr>(&*comparison->right);
    ASSERT_TRUE((left == nullptr) != (right == nullptr)) << "a direct operand, once";
    const sql::SubqueryExpr& sub = left != nullptr ? *left : *right;
    const sql::Expr& other = left != nullptr ? *comparison->right : *comparison->left;
    subquery_first += left != nullptr ? 1 : 0;
    ASSERT_EQ(sub.kind, sql::SubqueryExpr::Kind::kScalar);
    const auto* against = std::get_if<sql::ColumnRef>(&other);
    if (against != nullptr) {
      ++against_columns;
      EXPECT_FALSE(against->qualifier.empty());
    } else {
      EXPECT_TRUE(std::holds_alternative<sql::Literal>(other) ||
                  std::holds_alternative<sql::CastExpr>(other))
          << sql::ToSql(other);
    }
    // The block: one item over one named table, one key, no grouping, no LIMIT.
    const sql::SelectStatement& block = *sub.query;
    EXPECT_TRUE(block.with.empty());
    EXPECT_TRUE(block.set_operation.empty());
    EXPECT_FALSE(block.distinct);
    EXPECT_TRUE(block.group_by.empty());
    EXPECT_TRUE(block.grouping.empty());
    EXPECT_FALSE(block.limit.has_value());
    EXPECT_FALSE(block.offset.has_value());
    ASSERT_EQ(block.items.size(), 1U);
    ASSERT_EQ(block.from.size(), 1U);
    ASSERT_NE(block.from.front().table(), nullptr);
    EXPECT_EQ(block.from.front().table()->kind, sql::TableRef::Kind::kName);
    EXPECT_FALSE(block.from.front().alias.has_value());
    const std::string inner_name = block.from.front().table()->name;
    const GenTable* inner = table_of(inner_name);
    ASSERT_NE(inner, nullptr) << inner_name;
    ASSERT_EQ(block.where.size(), 1U) << "the key alone";
    const sql::Expr* key_left = nullptr;
    const sql::Expr* key_right = nullptr;
    if (const auto* eq = std::get_if<sql::BinaryExpr>(&block.where.front())) {
      EXPECT_EQ(eq->op, sql::BinaryOp::kEq);
      key_left = &*eq->left;
      key_right = &*eq->right;
    } else if (const auto* not_distinct =
                   std::get_if<sql::DistinctFromExpr>(&block.where.front())) {
      EXPECT_TRUE(not_distinct->negated) << "IS NOT DISTINCT FROM";
      ++null_equal;
      key_left = &*not_distinct->left;
      key_right = &*not_distinct->right;
    }
    ASSERT_NE(key_left, nullptr) << sql::ToSql(block.where.front());
    const auto* a = std::get_if<sql::ColumnRef>(key_left);
    const auto* b = std::get_if<sql::ColumnRef>(key_right);
    ASSERT_TRUE(a != nullptr && b != nullptr);
    const bool inner_left = Lower(a->qualifier) == Lower(inner_name);
    outer_first += inner_left ? 0 : 1;
    const sql::ColumnRef& inner_key = inner_left ? *a : *b;
    const sql::ColumnRef& outer_key = inner_left ? *b : *a;
    EXPECT_EQ(Lower(inner_key.qualifier), Lower(inner_name));
    EXPECT_NE(Lower(outer_key.qualifier), Lower(inner_name)) << "the outer binding's own name";
    // One type on both ends: the outer binding's table by its alias or its name.
    const GenTable* outer = nullptr;
    for (const sql::FromItem& item : parsed->from) {
      // A binding read by path is never correlated (CorrelatedCandidates).
      const sql::TableRef* ref = item.table();
      if (ref == nullptr || ref->kind != sql::TableRef::Kind::kName) {
        continue;
      }
      const std::string name = item.alias.has_value() ? *item.alias : ref->name;
      if (Lower(name) == Lower(outer_key.qualifier)) {
        outer = table_of(ref->name);
      }
    }
    const GenColumn* ik = column_of(inner, inner_key.name);
    const GenColumn* ok = column_of(outer, outer_key.name);
    ASSERT_NE(ik, nullptr);
    ASSERT_NE(ok, nullptr) << outer_key.qualifier << "." << outer_key.name;
    EXPECT_EQ(ik->kind, ok->kind);
    EXPECT_EQ(ik->min, ok->min);
    EXPECT_EQ(ik->max, ok->max);
    EXPECT_EQ(ik->precision, ok->precision);
    EXPECT_EQ(ik->scale, ok->scale);
    // The HAVING: one comparison of a COUNT kind with an integer.
    bool having_count = false;
    EXPECT_LE(block.having.size(), 1U);
    for (const sql::Expr& h : block.having) {
      ++havings;
      const auto* cmp = std::get_if<sql::BinaryExpr>(&h);
      ASSERT_NE(cmp, nullptr) << sql::ToSql(h);
      EXPECT_TRUE(is_comparison(cmp->op));
      const auto* call = std::get_if<sql::AggregateCall>(&*cmp->left);
      ASSERT_NE(call, nullptr) << sql::ToSql(h);
      EXPECT_TRUE(counts(*call)) << "a HAVING reads a COUNT kind";
      having_count = counts(*call);
      const auto* n = std::get_if<sql::Literal>(&*cmp->right);
      EXPECT_TRUE(n != nullptr && n->kind == sql::Literal::Kind::kInteger);
    }
    // ORDER BY COUNT(*) alone, under a constant.
    bool ordered = false;
    EXPECT_LE(block.order_by.size(), 1U);
    for (const sql::OrderItem& item : block.order_by) {
      const auto* call = std::get_if<sql::AggregateCall>(&item.expr);
      ASSERT_NE(call, nullptr);
      EXPECT_EQ(call->kind, sql::AggKind::kCountStar);
      ordered = true;
    }
    // No arithmetic but `COUNT + k`, and every call over one column of the inner table.
    const sql::Expr& item = *block.items.front().expr();
    ForEachNode(item, [&](const sql::Expr& node) {
      if (const auto* bin = std::get_if<sql::BinaryExpr>(&node)) {
        EXPECT_TRUE(bin->op == sql::BinaryOp::kAdd || is_comparison(bin->op))
            << "no division and no other arithmetic";
      }
      if (const auto* call = std::get_if<sql::AggregateCall>(&node)) {
        EXPECT_TRUE(call->kind == sql::AggKind::kCountStar || call->arg_column() != nullptr);
        if (const sql::ColumnRef* arg = call->arg_column()) {
          EXPECT_EQ(Lower(arg->qualifier), Lower(inner_name));
          const GenColumn* column = column_of(inner, arg->name);
          ASSERT_NE(column, nullptr) << arg->name;
          if (call->kind == sql::AggKind::kAvg || variance(*call)) {
            EXPECT_TRUE(column->kind == ValueKind::kInteger || column->kind == ValueKind::kDecimal)
                << "AVG and the variance family only over integers and DECIMALs";
          }
          if (call->kind == sql::AggKind::kSum) {
            EXPECT_NE(column->kind, ValueKind::kDouble);
          }
          if (call->distinct) {
            EXPECT_NE(column->kind, ValueKind::kDouble);
          }
        }
        count_stars += call->kind == sql::AggKind::kCountStar ? 1 : 0;
        count_columns += call->kind == sql::AggKind::kCount && !call->distinct ? 1 : 0;
        count_distincts += call->kind == sql::AggKind::kCount && call->distinct ? 1 : 0;
        sums += call->kind == sql::AggKind::kSum ? 1 : 0;
        avgs += call->kind == sql::AggKind::kAvg ? 1 : 0;
        extremes += call->kind == sql::AggKind::kMin || call->kind == sql::AggKind::kMax ? 1 : 0;
        variances += variance(*call) ? 1 : 0;
      }
    });
    const auto never_against_a_column = [&] {
      EXPECT_EQ(against, nullptr) << "never against a column";
    };
    if (const auto* call = std::get_if<sql::AggregateCall>(&item)) {
      ++calls;
      EXPECT_FALSE(ordered);
      if (call->kind == sql::AggKind::kAvg) {
        never_against_a_column();
      }
      if (variance(*call)) {
        never_against_a_column();
        const auto* zero = std::get_if<sql::Literal>(&other);
        EXPECT_TRUE(zero != nullptr && zero->text == "0" && !zero->negative) << "against 0 alone";
        const bool mirrored = left == nullptr;
        EXPECT_TRUE(comparison->op == sql::BinaryOp::kEq ||
                    comparison->op == (mirrored ? sql::BinaryOp::kLt : sql::BinaryOp::kGt))
            << "> 0 or = 0";
      }
    } else if (const auto* fn = std::get_if<sql::FunctionCall>(&item)) {
      ++coalesces;
      EXPECT_FALSE(ordered);
      EXPECT_EQ(Lower(fn->name), "coalesce");
      ASSERT_EQ(fn->args.size(), 2U);
      const auto* coalesced = std::get_if<sql::AggregateCall>(&fn->args.front());
      ASSERT_NE(coalesced, nullptr);
      EXPECT_FALSE(counts(*coalesced) || variance(*coalesced)) << "a call NULL over no rows";
      EXPECT_TRUE(std::holds_alternative<sql::Literal>(fn->args[1]));
      if (coalesced->kind == sql::AggKind::kAvg) {
        never_against_a_column();
      }
    } else if (const auto* when = std::get_if<sql::CaseExpr>(&item)) {
      ++cases;
      EXPECT_FALSE(ordered);
      EXPECT_FALSE(when->operand.has_value());
      ASSERT_EQ(when->branches.size(), 1U);
      const auto* test = std::get_if<sql::BinaryExpr>(&*when->branches.front().when);
      ASSERT_NE(test, nullptr);
      EXPECT_TRUE(is_comparison(test->op));
      const auto* tested = std::get_if<sql::AggregateCall>(&*test->left);
      ASSERT_NE(tested, nullptr);
      EXPECT_FALSE(variance(*tested));
      EXPECT_TRUE(std::holds_alternative<sql::Literal>(*when->branches.front().then));
      EXPECT_TRUE(when->otherwise.has_value() &&
                  std::holds_alternative<sql::Literal>(**when->otherwise))
          << "an ELSE constant";
    } else if (const auto* plus = std::get_if<sql::BinaryExpr>(&item)) {
      ++pluses;
      EXPECT_FALSE(ordered);
      EXPECT_EQ(plus->op, sql::BinaryOp::kAdd);
      const auto* counted = std::get_if<sql::AggregateCall>(&*plus->left);
      ASSERT_NE(counted, nullptr);
      EXPECT_TRUE(counts(*counted)) << "only a count takes arithmetic";
      const auto* k = std::get_if<sql::Literal>(&*plus->right);
      ASSERT_NE(k, nullptr);
      EXPECT_EQ(k->kind, sql::Literal::Kind::kInteger);
      EXPECT_FALSE(k->negative);
      EXPECT_EQ(k->text.size(), 1U) << "1 to 9";
    } else if (const auto* constant = std::get_if<sql::Literal>(&item)) {
      EXPECT_EQ(constant->kind, sql::Literal::Kind::kInteger);
      EXPECT_TRUE(ordered || having_count)
          << "a constant only with a COUNT kind in the block (decision 29)";
      ordered_constants += ordered ? 1 : 0;
      having_constants += ordered ? 0 : 1;
    } else {
      ADD_FAILURE() << "an item of no known kind: " << sql::ToSql(item);
    }
  }
  EXPECT_GT(queries, 440) << "empty values: " << queries << "; COUNT(*) " << count_stars
                          << ", COUNT(x) " << count_columns << ", COUNT(DISTINCT x) "
                          << count_distincts << ", SUM " << sums << ", AVG " << avgs
                          << ", MIN or MAX " << extremes << ", variance " << variances
                          << "; items: a call " << calls << ", COALESCE " << coalesces << ", CASE "
                          << cases << ", COUNT + k " << pluses << ", a constant over ORDER BY "
                          << ordered_constants << ", under a HAVING " << having_constants
                          << "; HAVING " << havings << ", NULL-equal keys " << null_equal
                          << ", outer key first " << outer_first << ", against a column "
                          << against_columns << ", subquery first " << subquery_first;
  EXPECT_GT(count_stars, 75);
  EXPECT_GT(count_columns, 55);
  EXPECT_GT(count_distincts, 44);
  EXPECT_GT(sums, 28);
  EXPECT_GT(avgs, 28);
  EXPECT_GT(extremes, 100);
  EXPECT_GT(variances, 48);
  EXPECT_GT(calls, 180);
  EXPECT_GT(coalesces, 66);
  EXPECT_GT(cases, 64);
  EXPECT_GT(pluses, 68);
  EXPECT_GT(ordered_constants, 40);
  EXPECT_GT(having_constants, 16);
  EXPECT_GT(havings, 100);
  EXPECT_GT(null_equal, 95);
  EXPECT_GT(outer_first, 97);
  EXPECT_GT(against_columns, 92);
  EXPECT_GT(subquery_first, 230);
  EXPECT_GT(queries - subquery_first, 200) << "the other operand first too";
}

// SQ5a's correlated values in conditions (ADR 0041): drawn after the empty values, from a stream of
// their own, only where the query holds no other subquery, so declaring them changes the queries
// that take one and no others.
TEST(QueryGenerator, CorrelatedConditionValuesChangeOnlyTheirQueries) {
  // Without kCorrelatedItemValue and kCorrelatedExistsMark, drawn after these values only where
  // none fired, so that a query a value leaves out holds no subquery at all.
  const FeatureSet supported =
      kSupportedFeatures.Minus({Feature::kCorrelatedItemValue, Feature::kCorrelatedExistsMark});
  const auto with = MakeOver(JoinTables(), 127, {.supported = supported, .target_percent = 0});
  const auto without = MakeOver(
      JoinTables(), 127,
      {.supported = supported.Minus({Feature::kCorrelatedConditionValue}), .target_percent = 0});
  int took = 0;
  int same = 0;
  for (uint64_t i = 0; i < 12000; ++i) {
    const auto q = with.Generate(i);
    const auto plain = without.Generate(i);
    EXPECT_FALSE(plain.features.Has(Feature::kCorrelatedConditionValue)) << plain.sql;
    if (!q.features.Has(Feature::kCorrelatedConditionValue)) {
      ++same;
      EXPECT_EQ(q.sql, plain.sql) << i;
      EXPECT_EQ(q.features, plain.features) << i;
      continue;
    }
    ++took;
    SCOPED_TRACE(q.sql);
    EXPECT_FALSE(HasSubquery(plain)) << "it displaces no other subquery: " << plain.sql;
    EXPECT_EQ(q.row_bound, plain.row_bound);
    EXPECT_EQ(q.sort, plain.sort);
    EXPECT_EQ(q.unordered_limit, plain.unordered_limit);
    for (const Feature other :
         {Feature::kInSubquery, Feature::kScalarSubquery, Feature::kCorrelatedExists,
          Feature::kCorrelatedAggregate, Feature::kUncorrelatedValue, Feature::kConditionValue,
          Feature::kHavingValue, Feature::kItemValue, Feature::kGroupValue, Feature::kInMark,
          Feature::kInForm, Feature::kCorrelatedEmptyValue}) {
      EXPECT_FALSE(q.features.Has(other)) << FeatureName(other);
    }
  }
  // Measured: 166 of the 12000 take one.
  EXPECT_GT(took, 132) << "correlated values in conditions: " << took;
  EXPECT_GT(same, 6000);
}

const GenTable* TableNamed(const std::vector<GenTable>& tables, std::string_view name) {
  const auto t = std::ranges::find_if(
      tables, [&](const GenTable& g) { return Lower(g.name) == Lower(std::string(name)); });
  return t == tables.end() ? nullptr : &*t;
}

const GenColumn* ColumnNamed(const GenTable* table, std::string_view name) {
  if (table == nullptr) {
    return nullptr;
  }
  const auto c = std::ranges::find_if(table->columns, [&](const GenColumn& g) {
    return Lower(g.name) == Lower(std::string(name));
  });
  return c == table->columns.end() ? nullptr : &*c;
}

// The integer bounds of a column's values: its data's where measured, else its type's.
std::pair<Int128, Int128> BoundsOf(const GenColumn& column) {
  return {column.data_min.value_or(column.min), column.data_max.value_or(column.max)};
}

// The bounds of an integer's SQL type, and within them those of the values a block can give.
struct IntegerRange {
  std::pair<Int128, Int128> type;
  std::pair<Int128, Int128> values;
};

// What CheckEmptyBlock reads of a correlated block of SQ6's grammar, as SQ5a's forms use it.
struct EmptyBlockInfo {
  std::string item;   // call, coalesce, case, plus, constant or variance
  std::string type;   // the value's SQL type as the generator types it; empty for a COALESCE
  bool real = false;  // DOUBLE: AVG or the variance family, a COALESCE over AVG too
  bool variance = false;
  std::optional<IntegerRange> integer;  // an integer of a known type
  std::string outer_name;               // the FROM binding it reads out to
  const GenTable* outer = nullptr;      // that binding's table
  ValueKind kind = ValueKind::kInteger;
  bool null_equal = false;
  bool having = false;
  bool ordered = false;
};

// Checks a correlated scalar subquery against SQ6's block grammar (DrawEmptyBlock): one item over
// one named table, correlated through one key of one type (= or IS NOT DISTINCT FROM, either way
// round) to a FROM binding of `outer`, with no grouping and no LIMIT; a HAVING compares a COUNT
// kind with an integer; ORDER BY COUNT(*) only under a constant; a constant only with a COUNT kind
// in the block (decision 29's family); no arithmetic but a count plus 1 to 9; AVG and the variance
// family over integers and DECIMALs, and an AVG a CASE item compares against 0 alone (SQ5a).
void CheckEmptyBlock(const sql::SubqueryExpr& sub, const sql::SelectStatement& outer,
                     const std::vector<GenTable>& tables, EmptyBlockInfo& info) {
  SCOPED_TRACE(sql::ToSql(*sub.query));
  ASSERT_EQ(sub.kind, sql::SubqueryExpr::Kind::kScalar);
  const sql::SelectStatement& block = *sub.query;
  EXPECT_TRUE(block.with.empty());
  EXPECT_TRUE(block.set_operation.empty());
  EXPECT_FALSE(block.distinct);
  EXPECT_TRUE(block.group_by.empty());
  EXPECT_TRUE(block.grouping.empty());
  EXPECT_FALSE(block.limit.has_value());
  EXPECT_FALSE(block.offset.has_value());
  ASSERT_EQ(block.items.size(), 1U);
  ASSERT_EQ(block.from.size(), 1U);
  const sql::TableRef* ref = block.from.front().table();
  ASSERT_NE(ref, nullptr);
  EXPECT_EQ(ref->kind, sql::TableRef::Kind::kName);
  EXPECT_FALSE(block.from.front().alias.has_value());
  const GenTable* inner = TableNamed(tables, ref->name);
  ASSERT_NE(inner, nullptr) << ref->name;
  // The key: an inner and an outer column of one type, the outer one's binding's table by its
  // alias or its name.
  ASSERT_EQ(block.where.size(), 1U) << "the key alone";
  const sql::Expr* key_left = nullptr;
  const sql::Expr* key_right = nullptr;
  if (const auto* eq = std::get_if<sql::BinaryExpr>(&block.where.front())) {
    EXPECT_EQ(eq->op, sql::BinaryOp::kEq);
    key_left = &*eq->left;
    key_right = &*eq->right;
  } else if (const auto* distinct = std::get_if<sql::DistinctFromExpr>(&block.where.front())) {
    EXPECT_TRUE(distinct->negated) << "IS NOT DISTINCT FROM";
    info.null_equal = true;
    key_left = &*distinct->left;
    key_right = &*distinct->right;
  }
  ASSERT_NE(key_left, nullptr) << sql::ToSql(block.where.front());
  const auto* a = std::get_if<sql::ColumnRef>(key_left);
  const auto* b = std::get_if<sql::ColumnRef>(key_right);
  ASSERT_TRUE(a != nullptr && b != nullptr);
  const bool inner_left = Lower(a->qualifier) == Lower(ref->name);
  const sql::ColumnRef& inner_key = inner_left ? *a : *b;
  const sql::ColumnRef& outer_key = inner_left ? *b : *a;
  EXPECT_EQ(Lower(inner_key.qualifier), Lower(ref->name));
  EXPECT_NE(Lower(outer_key.qualifier), Lower(ref->name)) << "the outer binding's own name";
  for (const sql::FromItem& item : outer.from) {
    const sql::TableRef* binding = item.table();
    if (binding == nullptr || binding->kind != sql::TableRef::Kind::kName) {
      continue;  // a binding read by path is never correlated (CorrelatedCandidates)
    }
    const std::string name = item.alias.has_value() ? *item.alias : binding->name;
    if (Lower(name) == Lower(outer_key.qualifier)) {
      info.outer = TableNamed(tables, binding->name);
      info.outer_name = name;
    }
  }
  const GenColumn* ik = ColumnNamed(inner, inner_key.name);
  const GenColumn* ok = ColumnNamed(info.outer, outer_key.name);
  ASSERT_NE(ik, nullptr);
  ASSERT_NE(ok, nullptr) << outer_key.qualifier << "." << outer_key.name;
  EXPECT_EQ(ik->kind, ok->kind);
  EXPECT_EQ(ik->min, ok->min);
  EXPECT_EQ(ik->max, ok->max);
  EXPECT_EQ(ik->precision, ok->precision);
  EXPECT_EQ(ik->scale, ok->scale);
  const auto counts = [](const sql::AggregateCall& call) {
    return call.kind == sql::AggKind::kCountStar || call.kind == sql::AggKind::kCount;
  };
  const auto variance = [](const sql::AggregateCall& call) {
    return call.kind >= sql::AggKind::kStddevSamp;
  };
  // The HAVING: one comparison of a COUNT kind with an integer.
  bool having_count = false;
  EXPECT_LE(block.having.size(), 1U);
  for (const sql::Expr& h : block.having) {
    info.having = true;
    const auto* cmp = std::get_if<sql::BinaryExpr>(&h);
    ASSERT_NE(cmp, nullptr) << sql::ToSql(h);
    EXPECT_TRUE(cmp->op >= sql::BinaryOp::kEq && cmp->op <= sql::BinaryOp::kGe);
    const auto* call = std::get_if<sql::AggregateCall>(&*cmp->left);
    ASSERT_NE(call, nullptr) << sql::ToSql(h);
    EXPECT_TRUE(counts(*call)) << "a HAVING reads a COUNT kind";
    having_count = counts(*call);
    const auto* n = std::get_if<sql::Literal>(&*cmp->right);
    EXPECT_TRUE(n != nullptr && n->kind == sql::Literal::Kind::kInteger);
  }
  // ORDER BY COUNT(*) alone, under a constant.
  EXPECT_LE(block.order_by.size(), 1U);
  for (const sql::OrderItem& item : block.order_by) {
    const auto* call = std::get_if<sql::AggregateCall>(&item.expr);
    ASSERT_NE(call, nullptr);
    EXPECT_EQ(call->kind, sql::AggKind::kCountStar);
    info.ordered = true;
  }
  // Every call over one column of the inner table, and no arithmetic but `COUNT + k`.
  const sql::Expr& item = *block.items.front().expr();
  ForEachNode(item, [&](const sql::Expr& node) {
    if (const auto* bin = std::get_if<sql::BinaryExpr>(&node)) {
      EXPECT_TRUE(bin->op == sql::BinaryOp::kAdd ||
                  (bin->op >= sql::BinaryOp::kEq && bin->op <= sql::BinaryOp::kGe))
          << "no division and no other arithmetic";
    }
    if (const auto* call = std::get_if<sql::AggregateCall>(&node)) {
      EXPECT_TRUE(call->kind == sql::AggKind::kCountStar || call->arg_column() != nullptr);
      if (const sql::ColumnRef* arg = call->arg_column()) {
        EXPECT_EQ(Lower(arg->qualifier), Lower(ref->name));
        const GenColumn* column = ColumnNamed(inner, arg->name);
        ASSERT_NE(column, nullptr) << arg->name;
        if (call->kind == sql::AggKind::kAvg || variance(*call)) {
          EXPECT_TRUE(column->kind == ValueKind::kInteger || column->kind == ValueKind::kDecimal);
        }
        EXPECT_FALSE(call->kind == sql::AggKind::kSum && column->kind == ValueKind::kDouble);
        EXPECT_FALSE(call->distinct && column->kind == ValueKind::kDouble);
      }
    }
  });
  const Int128 rows = inner->rows;
  const std::pair<Int128, Int128> bigint = {std::numeric_limits<int64_t>::min(),
                                            std::numeric_limits<int64_t>::max()};
  const std::pair<Int128, Int128> integer = {std::numeric_limits<int32_t>::min(),
                                             std::numeric_limits<int32_t>::max()};
  const auto integer_typed = [&](std::pair<Int128, Int128> type, std::pair<Int128, Int128> values) {
    info.type = "INTEGER[" + Int128ToString(type.first) + "," + Int128ToString(type.second) + "]";
    info.integer = IntegerRange{.type = type, .values = values};
  };
  // A call's value: its type, and the values an integer takes.
  const auto call_value = [&](const sql::AggregateCall& call) {
    if (counts(call)) {
      integer_typed(bigint, {0, rows});
      return;
    }
    const GenColumn* column =
        call.arg_column() != nullptr ? ColumnNamed(inner, call.arg_column()->name) : nullptr;
    if (column == nullptr) {
      ADD_FAILURE() << "a call over no column of the inner table";
      return;
    }
    if (call.kind == sql::AggKind::kAvg || variance(call)) {
      info.kind = ValueKind::kDouble;
      info.real = true;
      info.variance = variance(call);
      info.type = "DOUBLE";
      return;
    }
    info.kind = column->kind;
    if (call.kind == sql::AggKind::kSum) {
      if (column->kind == ValueKind::kInteger) {
        const auto [low, high] = BoundsOf(*column);
        Int128 hugeint = 1;  // HUGEINT's bound in antb1: 10^38 - 1
        for (int digit = 0; digit < 38; ++digit) {
          hugeint *= 10;
        }
        hugeint -= 1;
        integer_typed({-hugeint, hugeint},
                      {std::min<Int128>(0, low * rows), std::max<Int128>(0, high * rows)});
      } else {
        info.type = std::format("DECIMAL(38,{})", column->scale);
      }
      return;
    }
    switch (column->kind) {
      case ValueKind::kInteger:
        integer_typed({column->min, column->max}, BoundsOf(*column));
        break;
      case ValueKind::kDecimal:
        info.type = std::format("DECIMAL({},{})", column->precision, column->scale);
        break;
      case ValueKind::kVarchar:
        info.type = "VARCHAR";
        break;
      case ValueKind::kDate:
        info.type = "DATE";
        break;
      case ValueKind::kDouble:
        ADD_FAILURE() << "MIN or MAX of a DOUBLE";
        break;
    }
  };
  if (const auto* call = std::get_if<sql::AggregateCall>(&item)) {
    info.item = variance(*call) ? "variance" : "call";
    EXPECT_FALSE(info.ordered);
    call_value(*call);
  } else if (const auto* fn = std::get_if<sql::FunctionCall>(&item)) {
    info.item = "coalesce";
    EXPECT_FALSE(info.ordered);
    EXPECT_EQ(Lower(fn->name), "coalesce");
    ASSERT_EQ(fn->args.size(), 2U);
    const auto* coalesced = std::get_if<sql::AggregateCall>(&fn->args.front());
    ASSERT_NE(coalesced, nullptr);
    EXPECT_FALSE(counts(*coalesced) || variance(*coalesced)) << "a call NULL over no rows";
    EXPECT_TRUE(std::holds_alternative<sql::Literal>(fn->args[1]));
    call_value(*coalesced);
    info.type.clear();  // its type is not the call's: no pair, no arithmetic
    info.integer.reset();
  } else if (const auto* when = std::get_if<sql::CaseExpr>(&item)) {
    info.item = "case";
    EXPECT_FALSE(info.ordered);
    EXPECT_FALSE(when->operand.has_value());
    ASSERT_EQ(when->branches.size(), 1U);
    const auto* test = std::get_if<sql::BinaryExpr>(&*when->branches.front().when);
    ASSERT_NE(test, nullptr);
    const auto* tested = std::get_if<sql::AggregateCall>(&*test->left);
    ASSERT_NE(tested, nullptr);
    EXPECT_FALSE(variance(*tested));
    if (tested->kind == sql::AggKind::kAvg) {
      const auto* zero = std::get_if<sql::Literal>(&*test->right);
      EXPECT_TRUE(zero != nullptr && zero->text == "0" && !zero->negative)
          << "an AVG against 0 alone";
    }
    EXPECT_TRUE(std::holds_alternative<sql::Literal>(*when->branches.front().then));
    EXPECT_TRUE(when->otherwise.has_value() &&
                std::holds_alternative<sql::Literal>(**when->otherwise));
    integer_typed(integer, {0, 2});
  } else if (const auto* plus = std::get_if<sql::BinaryExpr>(&item)) {
    info.item = "plus";
    EXPECT_FALSE(info.ordered);
    EXPECT_EQ(plus->op, sql::BinaryOp::kAdd);
    const auto* counted = std::get_if<sql::AggregateCall>(&*plus->left);
    ASSERT_NE(counted, nullptr);
    EXPECT_TRUE(counts(*counted)) << "only a count takes arithmetic";
    const auto* k = std::get_if<sql::Literal>(&*plus->right);
    ASSERT_NE(k, nullptr);
    EXPECT_EQ(k->kind, sql::Literal::Kind::kInteger);
    EXPECT_EQ(k->text.size(), 1U) << "1 to 9";
    const Int128 added = k->text.front() - '0';
    integer_typed(bigint, {added, rows + added});
  } else if (const auto* constant = std::get_if<sql::Literal>(&item)) {
    info.item = "constant";
    EXPECT_EQ(constant->kind, sql::Literal::Kind::kInteger);
    EXPECT_TRUE(info.ordered || having_count)
        << "a constant only with a COUNT kind in the block (decision 29)";
    const Int128 value = std::stoll(constant->text);
    integer_typed(integer, {value, value});
  } else {
    ADD_FAILURE() << "an item of no known kind: " << sql::ToSql(item);
  }
}

// The scalar subquery `e` is, or nullptr.
const sql::SubqueryExpr* AsSubquery(const sql::Expr& e) {
  return std::get_if<sql::SubqueryExpr>(&e);
}

// Whether `e` is a literal, or a typed one: a cast of a literal (`'2026-03-01'::DATE`).
bool IsLiteral(const sql::Expr& e) {
  const auto* cast = std::get_if<sql::CastExpr>(&e);
  return std::holds_alternative<sql::Literal>(e) ||
         (cast != nullptr && std::holds_alternative<sql::Literal>(*cast->operand));
}

// `e` as the generator spells it, up to the case and the quoting Render draws per token.
std::string Unspelled(const sql::Expr& e) {
  std::string text = Lower(sql::ToSql(e));
  std::erase(text, '"');
  return text;
}

// `e` where it compares a scalar subquery (a direct operand, first) with a literal, else nullptr.
const sql::BinaryExpr* ValueComparison(const sql::Expr& e) {
  const auto* cmp = std::get_if<sql::BinaryExpr>(&e);
  return cmp != nullptr && cmp->op >= sql::BinaryOp::kEq && cmp->op <= sql::BinaryOp::kGe &&
                 AsSubquery(*cmp->left) != nullptr && IsLiteral(*cmp->right)
             ? cmp
             : nullptr;
}

// What a correlated value in a condition writes (ADR 0041's SQ5a): SQ6's block (CheckEmptyBlock)
// as a value inside one top-level WHERE conjunct, or two for the same block written twice: `(q)
// <op> k` under OR beside a qualified outer column's comparison, under NOT and in a CASE WHEN; 2 or
// 3 times it or plus an integer outer column, never past its type; COALESCE over a call NULL over
// no rows; IS [NOT] NULL; [NOT] BETWEEN two literals (whole numbers for integers); an element of an
// outer column's [NOT] IN list, of the value's kind; two different blocks of one type compared;
// and `(q) > k AND (q) < k`. A DOUBLE (AVG, the variance family) is compared with 0 alone, the
// variance family by > or = only, and takes no arithmetic, BETWEEN, IN list, pair or second
// comparison; nothing divides. Floors per form at about 80% of the measured counts.
TEST(QueryGenerator, CorrelatedConditionValuesAreBlocksInsideConditions) {
  std::vector<GenTable> tables = JoinTables();
  // Data well inside every integer column's type, as the files' statistics give it, so that the
  // arithmetic over MIN and MAX, which needs it, is written too.
  for (GenTable& table : tables) {
    for (GenColumn& column : table.columns) {
      if (column.kind == ValueKind::kInteger) {
        column.data_min = -1000;
        column.data_max = 1000;
      }
    }
  }
  // The other subquery features off: the value is drawn only where none of them fired, so with
  // them on 1 query in 70 takes it, and 40000 queries outlast the ASan leg's timeout. Correlated
  // EXISTS stays, whose candidates the value reads (CorrelatedCandidates).
  const auto gen =
      MakeOver(tables, 131,
               {.supported = kSupportedFeatures.Minus(
                    {Feature::kInSubquery, Feature::kScalarSubquery, Feature::kCorrelatedAggregate,
                     Feature::kUncorrelatedValue, Feature::kConditionValue, Feature::kHavingValue,
                     Feature::kItemValue, Feature::kGroupValue, Feature::kInMark, Feature::kInForm,
                     Feature::kCorrelatedEmptyValue}),
                .target_percent = 0});
  std::map<std::string, int> forms;
  std::map<std::string, int> items;
  int queries = 0;
  int real = 0;  // a DOUBLE compared with 0
  int variances = 0;
  int null_equal = 0;
  int havings = 0;
  int ordered = 0;
  const auto is_comparison = [](sql::BinaryOp op) {
    return op >= sql::BinaryOp::kEq && op <= sql::BinaryOp::kGe;
  };
  const auto zero = [](const sql::Expr& e) {
    const auto* lit = std::get_if<sql::Literal>(&e);
    return lit != nullptr && lit->text == "0" && !lit->negative;
  };
  for (uint64_t i = 0; i < 3000; ++i) {
    const auto q = gen.Generate(i);
    if (!q.features.Has(Feature::kCorrelatedConditionValue)) {
      continue;
    }
    SCOPED_TRACE(q.sql);
    ASSERT_NO_FATAL_FAILURE(CheckRowShape(q));
    const auto parsed = sql::Parse(q.sql);
    ASSERT_TRUE(parsed.has_value()) << parsed.error().message;
    ++queries;
    // Every subquery is a block of SQ6's grammar, one or two of them.
    std::vector<const sql::SubqueryExpr*> all;
    DeepSubqueries(*parsed, all);
    ASSERT_TRUE(all.size() == 1U || all.size() == 2U);
    std::vector<EmptyBlockInfo> blocks(all.size());
    for (std::size_t k = 0; k < all.size(); ++k) {
      ASSERT_NO_FATAL_FAILURE(CheckEmptyBlock(*all[k], *parsed, tables, blocks[k]));
      null_equal += blocks[k].null_equal ? 1 : 0;
      havings += blocks[k].having ? 1 : 0;
      ordered += blocks[k].ordered ? 1 : 0;
      variances += blocks[k].variance ? 1 : 0;
      ++items[blocks[k].item];
    }
    const EmptyBlockInfo& value = blocks.front();
    // The conjuncts that hold them, and nothing divides there.
    std::vector<const sql::Expr*> holding;
    for (const sql::Expr& conjunct : parsed->where) {
      std::vector<const sql::SubqueryExpr*> inside;
      DeepSubqueries(conjunct, inside);
      if (!inside.empty()) {
        holding.push_back(&conjunct);
      }
      ForEachNode(conjunct, [&](const sql::Expr& node) {
        if (const auto* bin = std::get_if<sql::BinaryExpr>(&node);
            bin != nullptr && !inside.empty()) {
          EXPECT_TRUE(bin->op == sql::BinaryOp::kAdd || bin->op == sql::BinaryOp::kMultiply ||
                      bin->op == sql::BinaryOp::kOr || is_comparison(bin->op))
              << "no division, no subtraction, no AND inside the conjunct";
        }
      });
    }
    // A DOUBLE's literal is 0, and the variance family's operator > or =.
    const auto against_literal = [&](const sql::BinaryExpr& cmp) {
      if (value.real) {
        ++real;
        EXPECT_TRUE(zero(*cmp.right)) << "a DOUBLE against 0 alone";
      }
      if (value.variance) {
        EXPECT_TRUE(cmp.op == sql::BinaryOp::kGt || cmp.op == sql::BinaryOp::kEq);
      }
    };
    const auto no_double = [&] { EXPECT_FALSE(value.real) << "no DOUBLE in this form"; };
    if (holding.size() == 2U) {  // the same block twice
      ++forms["twice"];
      ASSERT_EQ(all.size(), 2U);
      no_double();
      const sql::BinaryExpr* low = ValueComparison(*holding[0]);
      const sql::BinaryExpr* high = ValueComparison(*holding[1]);
      ASSERT_TRUE(low != nullptr && high != nullptr);
      EXPECT_TRUE(low->op == sql::BinaryOp::kGt || low->op == sql::BinaryOp::kGe);
      EXPECT_TRUE(high->op == sql::BinaryOp::kLt || high->op == sql::BinaryOp::kLe);
      EXPECT_EQ(Unspelled(*low->left), Unspelled(*high->left)) << "one text twice";
      EXPECT_TRUE(q.features.Has(Feature::kWhereAnd));
      continue;
    }
    ASSERT_EQ(holding.size(), 1U) << "one top-level WHERE conjunct";
    const sql::Expr& conjunct = *holding.front();
    if (all.size() == 2U) {  // two blocks compared
      ++forms["pair"];
      const auto* cmp = std::get_if<sql::BinaryExpr>(&conjunct);
      ASSERT_NE(cmp, nullptr);
      EXPECT_TRUE(is_comparison(cmp->op));
      ASSERT_TRUE(AsSubquery(*cmp->left) != nullptr && AsSubquery(*cmp->right) != nullptr);
      EXPECT_FALSE(blocks[0].type.empty()) << "a type both share";
      EXPECT_EQ(blocks[0].type, blocks[1].type) << "one SQL type";
      EXPECT_NE(Unspelled(*cmp->left), Unspelled(*cmp->right)) << "two different blocks";
      no_double();
      continue;
    }
    // The form of one block's conjunct.
    if (const auto* either = std::get_if<sql::BinaryExpr>(&conjunct);
        either != nullptr && either->op == sql::BinaryOp::kOr) {
      ++forms["or"];
      const sql::BinaryExpr* cmp = ValueComparison(*either->left);
      const sql::Expr* other = &*either->right;
      if (cmp == nullptr) {
        cmp = ValueComparison(*either->right);
        other = &*either->left;
      }
      ASSERT_NE(cmp, nullptr) << "a comparison of the value with a literal";
      against_literal(*cmp);
      // The other branch: a qualified column of the value's binding, against a literal or NULL.
      const sql::ColumnRef* column = nullptr;
      if (const auto* plain = std::get_if<sql::BinaryExpr>(other)) {
        EXPECT_TRUE(is_comparison(plain->op));
        column = std::get_if<sql::ColumnRef>(&*plain->left);
        EXPECT_TRUE(IsLiteral(*plain->right));
      } else if (const auto* is_null = std::get_if<sql::IsNullExpr>(other)) {
        column = std::get_if<sql::ColumnRef>(&*is_null->operand);
      }
      ASSERT_NE(column, nullptr) << sql::ToSql(*other);
      EXPECT_EQ(Lower(column->qualifier), Lower(value.outer_name));
    } else if (const auto* negated = std::get_if<sql::UnaryExpr>(&conjunct)) {
      ++forms["not"];
      EXPECT_EQ(negated->op, sql::UnaryOp::kNot);
      const sql::BinaryExpr* cmp = ValueComparison(*negated->operand);
      ASSERT_NE(cmp, nullptr);
      against_literal(*cmp);
    } else if (const auto* is_null = std::get_if<sql::IsNullExpr>(&conjunct)) {
      ++forms[is_null->negated ? "is_not_null" : "is_null"];
      EXPECT_NE(AsSubquery(*is_null->operand), nullptr);
    } else if (const auto* between = std::get_if<sql::BetweenExpr>(&conjunct)) {
      ++forms[between->negated ? "not_between" : "between"];
      EXPECT_NE(AsSubquery(*between->operand), nullptr);
      no_double();
      EXPECT_TRUE(value.kind == ValueKind::kInteger || value.kind == ValueKind::kVarchar ||
                  value.kind == ValueKind::kDate);
      for (const sql::Expr* bound : {&*between->low, &*between->high}) {
        if (value.kind == ValueKind::kInteger) {
          const auto* lit = std::get_if<sql::Literal>(bound);
          EXPECT_TRUE(lit != nullptr && lit->kind == sql::Literal::Kind::kInteger)
              << "a whole number: " << sql::ToSql(*bound);
        } else {
          EXPECT_TRUE(IsLiteral(*bound));
        }
      }
    } else if (const auto* in = std::get_if<sql::InExpr>(&conjunct)) {
      ++forms[in->negated ? "not_in" : "in"];
      no_double();
      const auto* probe = std::get_if<sql::ColumnRef>(&*in->operand);
      ASSERT_NE(probe, nullptr);
      EXPECT_EQ(Lower(probe->qualifier), Lower(value.outer_name));
      const GenColumn* column = ColumnNamed(value.outer, probe->name);
      ASSERT_NE(column, nullptr);
      EXPECT_EQ(column->kind, value.kind) << "a probe of the value's kind";
      EXPECT_TRUE(value.kind == ValueKind::kInteger || value.kind == ValueKind::kVarchar ||
                  value.kind == ValueKind::kDate);
      ASSERT_EQ(in->list.size(), 2U);
      const bool block_first = AsSubquery(in->list[0]) != nullptr;
      EXPECT_NE(AsSubquery(in->list[block_first ? 0 : 1]), nullptr);
      const sql::Expr& element = in->list[block_first ? 1 : 0];
      if (value.kind == ValueKind::kInteger) {
        const auto* lit = std::get_if<sql::Literal>(&element);
        EXPECT_TRUE(lit != nullptr && lit->kind == sql::Literal::Kind::kInteger)
            << "a whole number: " << sql::ToSql(element);
      }
    } else if (const auto* cmp = std::get_if<sql::BinaryExpr>(&conjunct);
               cmp != nullptr && is_comparison(cmp->op)) {
      ASSERT_TRUE(IsLiteral(*cmp->right)) << "against a literal: " << sql::ToSql(conjunct);
      if (const auto* when = std::get_if<sql::CaseExpr>(&*cmp->left)) {
        ++forms["case"];
        ASSERT_EQ(when->branches.size(), 1U);
        const sql::BinaryExpr* test = ValueComparison(*when->branches.front().when);
        ASSERT_NE(test, nullptr);
        against_literal(*test);
        EXPECT_EQ(sql::ToSql(*when->branches.front().then), "1");
        EXPECT_TRUE(when->otherwise.has_value() && sql::ToSql(**when->otherwise) == "0");
      } else if (const auto* fn = std::get_if<sql::FunctionCall>(&*cmp->left)) {
        ++forms["coalesce"];
        EXPECT_EQ(Lower(fn->name), "coalesce");
        ASSERT_EQ(fn->args.size(), 2U);
        EXPECT_NE(AsSubquery(fn->args[0]), nullptr);
        EXPECT_TRUE(std::holds_alternative<sql::Literal>(fn->args[1]));
        EXPECT_EQ(value.item, "call") << "COALESCE over a call";
        if (value.real) {
          ++real;
          EXPECT_TRUE(zero(*cmp->right)) << "a DOUBLE against 0 alone";
        }
      } else if (const auto* arithmetic = std::get_if<sql::BinaryExpr>(&*cmp->left)) {
        no_double();
        EXPECT_TRUE(value.integer.has_value()) << "an integer of a known type";
        const IntegerRange range = value.integer.value_or(IntegerRange{});
        const auto [type_low, type_high] = range.type;
        const auto [low, high] = range.values;
        const bool block_first = AsSubquery(*arithmetic->left) != nullptr;
        EXPECT_NE(AsSubquery(block_first ? *arithmetic->left : *arithmetic->right), nullptr);
        const sql::Expr& other = block_first ? *arithmetic->right : *arithmetic->left;
        if (arithmetic->op == sql::BinaryOp::kMultiply) {
          ++forms["scaled"];
          const auto* factor = std::get_if<sql::Literal>(&other);
          ASSERT_TRUE(factor != nullptr && (factor->text == "2" || factor->text == "3"));
          const Int128 m = factor->text.front() - '0';
          EXPECT_TRUE(m * low >= type_low && m * high <= type_high) << "never past its type";
        } else {
          ++forms["added"];
          EXPECT_EQ(arithmetic->op, sql::BinaryOp::kAdd);
          const auto* addend = std::get_if<sql::ColumnRef>(&other);
          ASSERT_NE(addend, nullptr);
          EXPECT_EQ(Lower(addend->qualifier), Lower(value.outer_name));
          const GenColumn* column = ColumnNamed(value.outer, addend->name);
          ASSERT_NE(column, nullptr);
          ASSERT_EQ(column->kind, ValueKind::kInteger);
          const auto [added_low, added_high] = BoundsOf(*column);
          EXPECT_TRUE(low + added_low >= type_low && high + added_high <= type_high)
              << "never past its type";
        }
      } else {
        ADD_FAILURE() << "a comparison of no known form: " << sql::ToSql(conjunct);
      }
    } else {
      ADD_FAILURE() << "a conjunct of no known form: " << sql::ToSql(conjunct);
    }
  }
  std::string counted;
  for (const auto& [name, n] : forms) {
    counted += std::format(" {} {},", name, n);
  }
  for (const auto& [name, n] : items) {
    counted += std::format(" item {} {},", name, n);
  }
  // Measured: 1088 queries of the 3000; or 108, not 97, case 111, scaled 47, added 51, coalesce
  // 81, is_null 70, is_not_null 96, between 74, not_between 36, in 70, not_in 34, pair 96, twice
  // 117; items (both blocks of a pair or of the text twice) call 468, case 199, coalesce 143,
  // constant 201, plus 243, variance 47; a DOUBLE against 0 69, NULL-equal keys 261, HAVING 396,
  // ORDER BY 124.
  EXPECT_GT(queries, 870) << "values in conditions: " << queries << ";" << counted << " DOUBLE "
                          << real << ", variance " << variances << ", NULL-equal keys "
                          << null_equal << ", HAVING " << havings << ", ORDER BY " << ordered;
  EXPECT_GT(forms["or"], 86);
  EXPECT_GT(forms["not"], 77);
  EXPECT_GT(forms["case"], 88);
  EXPECT_GT(forms["scaled"], 37);
  EXPECT_GT(forms["added"], 40);
  EXPECT_GT(forms["coalesce"], 64);
  EXPECT_GT(forms["is_null"], 56);
  EXPECT_GT(forms["is_not_null"], 76);
  EXPECT_GT(forms["between"], 59);
  EXPECT_GT(forms["not_between"], 28);
  EXPECT_GT(forms["in"], 56);
  EXPECT_GT(forms["not_in"], 27);
  EXPECT_GT(forms["pair"], 76);
  EXPECT_GT(forms["twice"], 93);
  EXPECT_GT(items["call"], 374);
  EXPECT_GT(items["case"], 159);
  EXPECT_GT(items["coalesce"], 114);
  EXPECT_GT(items["constant"], 160);
  EXPECT_GT(items["plus"], 194);
  EXPECT_GT(items["variance"], 37);
  EXPECT_GT(real, 55) << "a DOUBLE against 0";
  EXPECT_GT(null_equal, 208);
  EXPECT_GT(havings, 316);
  EXPECT_GT(ordered, 99);
}

// SQ5b's correlated values outside conditions (ADR 0041): drawn after SQ5a's, from a stream of
// their own, only where the query holds no other subquery, so declaring them changes the queries
// that take one and no others. Such a query keeps the other's table, row bound and features (the
// lexical ones aside, which Render draws per token).
TEST(QueryGenerator, CorrelatedItemValuesChangeOnlyTheirQueries) {
  // Without kCorrelatedExistsMark, drawn after these values only where none fired, so that a query
  // a value leaves out holds no subquery at all.
  const FeatureSet supported = kSupportedFeatures.Minus({Feature::kCorrelatedExistsMark});
  const auto with = MakeOver(JoinTables(), 139, {.supported = supported, .target_percent = 0});
  const auto without = MakeOver(
      JoinTables(), 139,
      {.supported = supported.Minus({Feature::kCorrelatedItemValue}), .target_percent = 0});
  const FeatureSet lexical = {Feature::kKeywordCase, Feature::kIdentifierCase,
                              Feature::kQuotedIdentifier, Feature::kLayout};
  int took = 0;
  int same = 0;
  for (uint64_t i = 0; i < 12000; ++i) {
    const auto q = with.Generate(i);
    const auto plain = without.Generate(i);
    EXPECT_FALSE(plain.features.Has(Feature::kCorrelatedItemValue)) << plain.sql;
    if (!q.features.Has(Feature::kCorrelatedItemValue)) {
      ++same;
      EXPECT_EQ(q.sql, plain.sql) << i;
      EXPECT_EQ(q.features, plain.features) << i;
      continue;
    }
    ++took;
    SCOPED_TRACE(q.sql);
    EXPECT_FALSE(HasSubquery(plain)) << "it displaces no other subquery: " << plain.sql;
    EXPECT_EQ(q.table, plain.table);
    EXPECT_EQ(q.row_bound, plain.row_bound);
    EXPECT_TRUE(q.features.Contains(plain.features.Minus(lexical)))
        << "it takes nothing away: " << plain.features.Minus(lexical).Minus(q.features).Names();
    ASSERT_NO_FATAL_FAILURE(CheckRowShape(q));
    for (const Feature other :
         {Feature::kInSubquery, Feature::kScalarSubquery, Feature::kCorrelatedExists,
          Feature::kCorrelatedAggregate, Feature::kUncorrelatedValue, Feature::kConditionValue,
          Feature::kHavingValue, Feature::kItemValue, Feature::kGroupValue, Feature::kInMark,
          Feature::kInForm, Feature::kCorrelatedEmptyValue, Feature::kCorrelatedConditionValue}) {
      EXPECT_FALSE(q.features.Has(other)) << FeatureName(other);
    }
  }
  // Measured: 73 of the 12000 take one.
  EXPECT_GT(took, 58) << "correlated values outside conditions: " << took;
  EXPECT_GT(same, 6000);
}

// Checks a select item, ORDER BY item or GROUP BY key that holds a correlated value outside an
// aggregate (SQ5b's ItemExpression) against the block's value, and sets `form`: "alone"; "added",
// plus a qualified integer column of the value's binding, whose type holds every sum; "case",
// `CASE WHEN (q) <op> k THEN 1 ELSE 0 END`, a DOUBLE against 0 alone and the variance family by >
// or = only; or "coalesce", COALESCE over a call that is NULL over no rows and a literal.
void CheckValueExpression(const sql::Expr& e, const EmptyBlockInfo& value, std::string& form) {
  if (AsSubquery(e) != nullptr) {
    form = "alone";
    return;
  }
  if (const auto* sum = std::get_if<sql::BinaryExpr>(&e)) {
    form = "added";
    ASSERT_EQ(sum->op, sql::BinaryOp::kAdd) << sql::ToSql(e);
    const bool block_first = AsSubquery(*sum->left) != nullptr;
    EXPECT_NE(AsSubquery(block_first ? *sum->left : *sum->right), nullptr);
    const auto* addend = std::get_if<sql::ColumnRef>(block_first ? &*sum->right : &*sum->left);
    ASSERT_NE(addend, nullptr) << sql::ToSql(e);
    EXPECT_EQ(Lower(addend->qualifier), Lower(value.outer_name));
    const GenColumn* column = ColumnNamed(value.outer, addend->name);
    ASSERT_NE(column, nullptr) << addend->name;
    ASSERT_EQ(column->kind, ValueKind::kInteger);
    ASSERT_TRUE(value.integer.has_value()) << "an integer of a known type";
    const IntegerRange range = value.integer.value_or(IntegerRange{});
    const auto [type_low, type_high] = range.type;
    const auto [low, high] = range.values;
    const auto [added_low, added_high] = BoundsOf(*column);
    EXPECT_TRUE(low + added_low >= type_low && high + added_high <= type_high)
        << "never past its type";
    return;
  }
  if (const auto* when = std::get_if<sql::CaseExpr>(&e)) {
    form = "case";
    EXPECT_FALSE(when->operand.has_value());
    ASSERT_EQ(when->branches.size(), 1U);
    const sql::BinaryExpr* test = ValueComparison(*when->branches.front().when);
    ASSERT_NE(test, nullptr) << "a comparison of the value with a literal";
    if (value.real) {
      const auto* zero = std::get_if<sql::Literal>(&*test->right);
      EXPECT_TRUE(zero != nullptr && zero->text == "0" && !zero->negative)
          << "a DOUBLE against 0 alone";
    }
    if (value.variance) {
      EXPECT_TRUE(test->op == sql::BinaryOp::kGt || test->op == sql::BinaryOp::kEq);
    }
    EXPECT_EQ(sql::ToSql(*when->branches.front().then), "1");
    EXPECT_TRUE(when->otherwise.has_value() && sql::ToSql(**when->otherwise) == "0");
    return;
  }
  if (const auto* fn = std::get_if<sql::FunctionCall>(&e)) {
    form = "coalesce";
    EXPECT_EQ(Lower(fn->name), "coalesce");
    ASSERT_EQ(fn->args.size(), 2U);
    const sql::SubqueryExpr* sub = AsSubquery(fn->args[0]);
    ASSERT_NE(sub, nullptr);
    EXPECT_TRUE(std::holds_alternative<sql::Literal>(fn->args[1]));
    const auto* call = std::get_if<sql::AggregateCall>(sub->query->items.front().expr());
    ASSERT_NE(call, nullptr) << "COALESCE over a call";
    EXPECT_TRUE(call->kind != sql::AggKind::kCountStar && call->kind != sql::AggKind::kCount &&
                call->kind < sql::AggKind::kStddevSamp)
        << "a call NULL over no rows";
    return;
  }
  ADD_FAILURE() << "an expression of no known form: " << sql::ToSql(e);
}

// What a correlated value outside a condition writes (ADR 0041's SQ5b): SQ6's block
// (CheckEmptyBlock), once, in one of four places, never in WHERE, an ON or GROUP BY. One more
// select item, last, of a block that does not aggregate (CheckValueExpression's forms). An ORDER
// BY item of such a block: one of those expressions, after the keys its ORDER BY had and followed
// by its binding's qualified columns that break ties; or such an item read by its alias or
// position (no star before it), with those columns after it but under SELECT DISTINCT. A GROUP BY
// key: such an item of a block that aggregates without grouping sets, read by its alias or
// position as the last key, and now and then by its position as the last ORDER BY item. An
// aggregate's argument (SUM, MIN, MAX, COUNT [DISTINCT]), `o.x * (q)` or `o.x + (q)` over a
// qualified integer column of the value's binding, never past the value's type (a SUM's total
// within 38 digits), in the select list, HAVING or ORDER BY. Never a DOUBLE sort key, key or SELECT
// DISTINCT item but in a CASE, an ORDER BY expression over the item's alias (D37), the value's text
// in GROUP BY (D38), a value above the aggregation (SQ13), a division, a subtraction or a CAST.
// Floors per place and form at about 80% of the measured counts.
TEST(QueryGenerator, CorrelatedItemValuesAreBlocksInTheirPlaces) {
  std::vector<GenTable> tables = JoinTables();
  // Data well inside every INTEGER column's type, as the files' statistics give it, so that the
  // arithmetic over the value, which needs it, is written too; the BIGINT columns keep their
  // type's range, so that arithmetic over them, which could leave the type, is refused.
  for (GenTable& table : tables) {
    for (GenColumn& column : table.columns) {
      if (column.kind == ValueKind::kInteger && column.min == std::numeric_limits<int32_t>::min()) {
        column.data_min = -1000;
        column.data_max = 1000;
      }
    }
  }
  // The other subquery features off: the value is drawn only where none of them fired. Correlated
  // EXISTS stays, whose candidates the value reads (CorrelatedCandidates).
  const auto gen =
      MakeOver(tables, 137,
               {.supported = kSupportedFeatures.Minus(
                    {Feature::kInSubquery, Feature::kScalarSubquery, Feature::kCorrelatedAggregate,
                     Feature::kUncorrelatedValue, Feature::kConditionValue, Feature::kHavingValue,
                     Feature::kItemValue, Feature::kGroupValue, Feature::kInMark, Feature::kInForm,
                     Feature::kCorrelatedEmptyValue, Feature::kCorrelatedConditionValue,
                     Feature::kOrderedScalarSlice, Feature::kPerBindingSlice}),
                .target_percent = 0});
  std::map<std::string, int> places;
  std::map<std::string, int> forms;  // by place: of an expression outside an aggregate
  std::map<std::string, int> calls;  // of an aggregate over the value
  int queries = 0;
  int real = 0;      // a DOUBLE value
  int distinct = 0;  // a SELECT DISTINCT item
  int starred = 0;   // an item after a star
  int aliases = 0;   // an item read by its alias
  int positions = 0;
  int key_ordered = 0;  // a key ordered by its position too
  int unique_keys = 0;  // ties broken by a key a ref proves unique
  int all_columns = 0;  // by every column of the binding
  int products = 0;
  int sums = 0;
  const auto is_comparison = [](sql::BinaryOp op) {
    return op >= sql::BinaryOp::kEq && op <= sql::BinaryOp::kGe;
  };
  const auto holds = [](const sql::Expr& e) {
    std::vector<const sql::SubqueryExpr*> inside;
    DeepSubqueries(e, inside);
    return !inside.empty();
  };
  const auto aggregates = [](const sql::Expr& e) {
    bool found = false;
    ForEachNode(e, [&](const sql::Expr& node) {
      found = found || std::holds_alternative<sql::AggregateCall>(node);
    });
    return found;
  };
  const sql::Expr no_expr{sql::Literal{}};
  for (uint64_t i = 0; i < 2200; ++i) {
    const auto q = gen.Generate(i);
    if (!q.features.Has(Feature::kCorrelatedItemValue)) {
      continue;
    }
    SCOPED_TRACE(q.sql);
    ASSERT_NO_FATAL_FAILURE(CheckRowShape(q));
    const auto parsed = sql::Parse(q.sql);
    ASSERT_TRUE(parsed.has_value()) << parsed.error().message;
    const sql::SelectStatement& stmt = *parsed;
    ++queries;
    std::vector<const sql::SubqueryExpr*> all;
    DeepSubqueries(stmt, all);
    ASSERT_EQ(all.size(), 1U) << "one block";
    EmptyBlockInfo value;
    ASSERT_NO_FATAL_FAILURE(CheckEmptyBlock(*all.front(), stmt, tables, value));
    real += value.real ? 1 : 0;
    for (const sql::Expr& e : stmt.where) {
      EXPECT_FALSE(holds(e)) << "in WHERE";
    }
    for (const sql::FromItem& item : stmt.from) {
      for (const sql::Expr& e : item.on) {
        EXPECT_FALSE(holds(e)) << "in an ON";
      }
    }
    for (const sql::Expr& e : stmt.group_by) {
      EXPECT_FALSE(holds(e)) << "the value's text as a key (D38)";
    }
    for (const sql::Expr* e : sql::GroupingExprs(stmt.grouping)) {
      EXPECT_FALSE(holds(*e)) << "in a grouping set";
    }
    // No ORDER BY expression reads the value item's alias (D37): only the alias alone.
    for (const sql::OrderItem& item : stmt.order_by) {
      if (AsColumn(item.expr) != nullptr) {
        continue;
      }
      ForEachNode(item.expr, [](const sql::Expr& node) {
        const sql::ColumnRef* c = AsColumn(node);
        EXPECT_FALSE(c != nullptr && c->qualifier.empty() && Lower(c->name) == "cv")
            << "an ORDER BY expression over the value item's alias (D37)";
      });
    }
    // The block groups or aggregates: a key, a HAVING or an aggregate outside a subquery.
    bool grouped = !stmt.group_by.empty() || !stmt.grouping.empty() || !stmt.having.empty();
    for (const sql::SelectItem& item : stmt.items) {
      grouped = grouped || (item.expr() != nullptr && aggregates(*item.expr()));
    }
    for (const sql::OrderItem& item : stmt.order_by) {
      grouped = grouped || aggregates(item.expr);
    }
    // The one place that holds it, among the select items, HAVING and ORDER BY: the clause, the
    // position in it, and the expression there.
    struct Holder {
      std::string clause;
      std::size_t at = 0;
      const sql::Expr* expr = nullptr;
    };
    std::vector<Holder> holders;
    for (std::size_t n = 0; n < stmt.items.size(); ++n) {
      if (stmt.items[n].expr() != nullptr && holds(*stmt.items[n].expr())) {
        holders.push_back({.clause = "item", .at = n, .expr = stmt.items[n].expr()});
      }
    }
    for (std::size_t n = 0; n < stmt.having.size(); ++n) {
      if (holds(stmt.having[n])) {
        holders.push_back({.clause = "having", .at = n, .expr = &stmt.having[n]});
      }
    }
    for (std::size_t n = 0; n < stmt.order_by.size(); ++n) {
      if (holds(stmt.order_by[n].expr)) {
        holders.push_back({.clause = "order_by", .at = n, .expr = &stmt.order_by[n].expr});
      }
    }
    ASSERT_EQ(holders.size(), 1U) << "one place";
    const std::string& clause = holders.front().clause;
    const std::size_t at = holders.front().at;
    const sql::Expr& holder = *holders.front().expr;
    // Nothing that can fail where it stands: no division, subtraction or CAST but a typed literal.
    ForEachNode(holder, [&](const sql::Expr& node) {
      if (const auto* bin = std::get_if<sql::BinaryExpr>(&node)) {
        EXPECT_TRUE(bin->op == sql::BinaryOp::kAdd || bin->op == sql::BinaryOp::kMultiply ||
                    is_comparison(bin->op))
            << "no division and no subtraction: " << sql::ToSql(node);
      }
      if (const auto* cast = std::get_if<sql::CastExpr>(&node)) {
        EXPECT_TRUE(std::holds_alternative<sql::Literal>(*cast->operand)) << "no CAST";
      }
    });
    // An aggregate's argument: the value beside a column, never past its type.
    const sql::AggregateCall* call = nullptr;
    const sql::Expr* argument = nullptr;  // the call's
    ForEachNode(holder, [&](const sql::Expr& node) {
      if (const auto* c = std::get_if<sql::AggregateCall>(&node);
          c != nullptr && c->arg.has_value() && holds(**c->arg)) {
        call = c;
        argument = &**c->arg;
      }
    });
    if (call != nullptr && argument != nullptr) {
      ++places["argument"];
      ++places["argument_" + clause];
      EXPECT_FALSE(clause == "order_by" && stmt.distinct) << "SELECT DISTINCT orders by items";
      EXPECT_TRUE(clause != "having" || std::holds_alternative<sql::BinaryExpr>(holder));
      const bool counts = call->kind == sql::AggKind::kCount;
      EXPECT_TRUE(counts || call->kind == sql::AggKind::kSum || call->kind == sql::AggKind::kMin ||
                  call->kind == sql::AggKind::kMax)
          << sql::ToSql(holder);
      EXPECT_TRUE(!call->distinct || counts);
      std::string call_name = "max";
      if (counts) {
        call_name = call->distinct ? "count distinct" : "count";
      } else if (call->kind == sql::AggKind::kSum) {
        call_name = "sum";
      } else if (call->kind == sql::AggKind::kMin) {
        call_name = "min";
      }
      ++calls[call_name];
      const auto* arg = std::get_if<sql::BinaryExpr>(argument);
      ASSERT_NE(arg, nullptr) << "never the value alone";
      ASSERT_TRUE(arg->op == sql::BinaryOp::kAdd || arg->op == sql::BinaryOp::kMultiply);
      const bool block_first = AsSubquery(*arg->left) != nullptr;
      EXPECT_NE(AsSubquery(block_first ? *arg->left : *arg->right), nullptr);
      const auto* other = std::get_if<sql::ColumnRef>(block_first ? &*arg->right : &*arg->left);
      ASSERT_NE(other, nullptr) << "beside a column, never literals alone";
      EXPECT_EQ(Lower(other->qualifier), Lower(value.outer_name));
      const GenColumn* column = ColumnNamed(value.outer, other->name);
      ASSERT_NE(column, nullptr) << other->name;
      ASSERT_EQ(column->kind, ValueKind::kInteger);
      ASSERT_TRUE(value.integer.has_value()) << "an integer of a known type";
      const IntegerRange range = value.integer.value_or(IntegerRange{});
      const auto [type_low, type_high] = range.type;
      const auto [low, high] = range.values;
      const auto [column_low, column_high] = BoundsOf(*column);
      std::pair<Int128, Int128> result = {low + column_low, high + column_high};
      if (arg->op == sql::BinaryOp::kMultiply) {
        ++products;
        const auto corners = std::to_array<Int128>(
            {low * column_low, low * column_high, high * column_low, high * column_high});
        result = {std::ranges::min(corners), std::ranges::max(corners)};
      } else {
        ++sums;
      }
      EXPECT_TRUE(result.first >= type_low && result.second <= type_high) << "never past its type";
      if (call->kind == sql::AggKind::kSum) {
        const Int128 largest = std::max(result.first < 0 ? -result.first : result.first,
                                        result.second < 0 ? -result.second : result.second);
        Int128 hugeint = 1;  // HUGEINT's bound in antb1: 10^38 - 1
        for (int digit = 0; digit < 38; ++digit) {
          hugeint *= 10;
        }
        EXPECT_TRUE(largest * std::max<int64_t>(q.row_bound, 1) < hugeint)
            << "a SUM within 38 digits";
      }
      continue;
    }
    ASSERT_NE(clause, "having") << "HAVING over the value outside an aggregate (SQ13)";
    std::string form;
    ASSERT_NO_FATAL_FAILURE(CheckValueExpression(holder, value, form));
    const bool exact = !value.real || form == "case";
    // The qualified columns of the value's binding after ORDER BY item `k`, which end the list.
    const auto tie_breakers = [&](std::size_t k) {
      const std::size_t count = stmt.order_by.size() - k - 1;
      for (std::size_t n = k + 1; n < stmt.order_by.size(); ++n) {
        const sql::ColumnRef* c = AsColumn(stmt.order_by[n].expr);
        ASSERT_NE(c, nullptr) << "a column breaks the ties";
        EXPECT_EQ(Lower(c->qualifier), Lower(value.outer_name));
        EXPECT_NE(ColumnNamed(value.outer, c->name), nullptr) << c->name;
      }
      unique_keys += count == 1 ? 1 : 0;
      all_columns += count > 1 ? 1 : 0;
    };
    if (clause == "order_by") {
      ++places["order_by"];
      ++forms["order_by " + form];
      EXPECT_FALSE(grouped) << "an ORDER BY item above an aggregation (SQ13)";
      EXPECT_FALSE(stmt.distinct) << "SELECT DISTINCT orders by items";
      EXPECT_TRUE(exact) << "a DOUBLE sort key";
      EXPECT_GT(stmt.order_by.size(), at + 1) << "the columns that break ties follow";
      ASSERT_NO_FATAL_FAILURE(tie_breakers(at));
      continue;
    }
    // A select item, the last one, and what reads it: its alias, or its position.
    const sql::SelectItem& item = stmt.items[at];
    EXPECT_EQ(at + 1, stmt.items.size()) << "the last select item";
    EXPECT_TRUE(!item.alias.has_value() || *item.alias == "cv");
    const auto reads = [&](const sql::Expr& e) {
      if (const sql::ColumnRef* c = AsColumn(e)) {
        return c->qualifier.empty() && item.alias.has_value() && c->name == *item.alias;
      }
      const auto* lit = std::get_if<sql::Literal>(&e);
      return lit != nullptr && lit->kind == sql::Literal::Kind::kInteger && !lit->negative &&
             lit->text == std::to_string(at + 1);
    };
    std::vector<std::size_t> readers;
    for (std::size_t n = 0; n < stmt.order_by.size(); ++n) {
      if (reads(stmt.order_by[n].expr)) {
        readers.push_back(n);
      }
    }
    ASSERT_LE(readers.size(), 1U);
    const sql::Expr& reader = readers.empty() ? no_expr : stmt.order_by[readers.front()].expr;
    if (grouped) {
      ++places["group_by"];
      ++forms["group_by " + form];
      EXPECT_TRUE(stmt.grouping.empty()) << "a key next to grouping sets";
      ASSERT_FALSE(stmt.group_by.empty()) << "a value item above an aggregation, no key (SQ13)";
      EXPECT_TRUE(reads(stmt.group_by.back())) << "the last key reads the item";
      EXPECT_TRUE(exact) << "a DOUBLE key";
      (AsColumn(stmt.group_by.back()) != nullptr ? aliases : positions) += 1;
      if (!readers.empty()) {
        ++key_ordered;
        EXPECT_TRUE(std::holds_alternative<sql::Literal>(reader)) << "ordered by its position";
        EXPECT_EQ(readers.front() + 1, stmt.order_by.size()) << "after the keys ORDER BY had";
      }
      continue;
    }
    const bool star = std::ranges::any_of(
        stmt.items, [](const sql::SelectItem& s) { return s.star() != nullptr; });
    starred += star ? 1 : 0;
    distinct += stmt.distinct ? 1 : 0;
    EXPECT_TRUE(!stmt.distinct || exact) << "a DOUBLE SELECT DISTINCT item";
    if (readers.empty()) {
      ++places["item"];
      ++forms["item " + form];
      continue;
    }
    ++places["ordered_item"];
    ++forms["ordered_item " + form];
    EXPECT_TRUE(exact) << "a DOUBLE sort key";
    if (AsColumn(reader) != nullptr) {
      ++aliases;
    } else {
      ++positions;
      EXPECT_FALSE(star) << "a position past a star";
    }
    if (stmt.distinct) {
      EXPECT_EQ(readers.front() + 1, stmt.order_by.size()) << "SELECT DISTINCT orders by items";
    } else {
      EXPECT_GT(stmt.order_by.size(), readers.front() + 1) << "the columns that break ties follow";
      ASSERT_NO_FATAL_FAILURE(tie_breakers(readers.front()));
    }
  }
  std::string counted;
  for (const auto& [name, n] : places) {
    counted += std::format(" {} {},", name, n);
  }
  for (const auto& [name, n] : forms) {
    counted += std::format(" {} {},", name, n);
  }
  for (const auto& [name, n] : calls) {
    counted += std::format(" {} {},", name, n);
  }
  // Measured: 961 queries of the 2200; places: an argument 375 (in the select list 132, in HAVING
  // 131, in ORDER BY 112), a GROUP BY key 255, an item 164, an ORDER BY item 66, an item ordered
  // by 101; forms: of a key alone 86, added 78, case 57, coalesce 34; of an item alone 50, added
  // 51, case 32, coalesce 31; of an ORDER BY item alone 22, added 17, case 16, coalesce 11; of an
  // item ordered by alone 21, added 29, case 33, coalesce 18; calls: COUNT 83, COUNT DISTINCT 76,
  // MAX 81, MIN 61, SUM 74; a DOUBLE value 45, a DISTINCT item 58, after a star 103, read by an
  // alias 210 and by a position 146, a key ordered too 77, ties broken by a unique key 48 and by
  // every column 96, products 183 and sums 192.
  const std::string measured = std::format(
      "values outside conditions: {};{} DOUBLE {}, DISTINCT {}, after a star {}, "
      "aliases {}, positions {}, keys ordered {}, unique keys {}, all columns {}, "
      "products {}, sums {}",
      queries, counted, real, distinct, starred, aliases, positions, key_ordered, unique_keys,
      all_columns, products, sums);
  SCOPED_TRACE(measured);
  EXPECT_GT(queries, 767);
  EXPECT_GT(places["argument"], 300);
  EXPECT_GT(places["argument_item"], 105);
  EXPECT_GT(places["argument_having"], 105);
  EXPECT_GT(places["argument_order_by"], 88);
  EXPECT_GT(places["group_by"], 204);
  EXPECT_GT(places["item"], 130);
  EXPECT_GT(places["order_by"], 52);
  EXPECT_GT(places["ordered_item"], 80);
  EXPECT_GT(forms["group_by alone"], 68);
  EXPECT_GT(forms["group_by added"], 62);
  EXPECT_GT(forms["group_by case"], 45);
  EXPECT_GT(forms["group_by coalesce"], 27);
  EXPECT_GT(forms["item alone"], 40);
  EXPECT_GT(forms["item added"], 40);
  EXPECT_GT(forms["item case"], 24);
  EXPECT_GT(forms["item coalesce"], 24);
  EXPECT_GT(forms["order_by alone"], 17);
  EXPECT_GT(forms["order_by added"], 12);
  EXPECT_GT(forms["order_by case"], 12);
  EXPECT_GT(forms["order_by coalesce"], 8);
  EXPECT_GT(forms["ordered_item alone"], 16);
  EXPECT_GT(forms["ordered_item added"], 23);
  EXPECT_GT(forms["ordered_item case"], 26);
  EXPECT_GT(forms["ordered_item coalesce"], 14);
  EXPECT_GT(calls["count"], 66);
  EXPECT_GT(calls["count distinct"], 61);
  EXPECT_GT(calls["max"], 65);
  EXPECT_GT(calls["min"], 48);
  EXPECT_GT(calls["sum"], 58);
  EXPECT_GT(real, 36) << "a DOUBLE value";
  EXPECT_GT(distinct, 46) << "a SELECT DISTINCT item";
  EXPECT_GT(starred, 82) << "an item after a star";
  EXPECT_GT(aliases, 168);
  EXPECT_GT(positions, 116);
  EXPECT_GT(key_ordered, 61);
  EXPECT_GT(unique_keys, 38);
  EXPECT_GT(all_columns, 76);
  EXPECT_GT(products, 149);
  EXPECT_GT(sums, 150);
}

// SQ8a's correlated EXISTS marks (ADR 0041): drawn after SQ5b's values, from a stream of their own,
// only where the query holds no other subquery, so declaring them changes the queries that take
// one and no others. Such a query keeps the other's table, row bound and features (the lexical
// ones aside, which Render draws per token).
TEST(QueryGenerator, CorrelatedExistsMarksChangeOnlyTheirQueries) {
  const auto with =
      MakeOver(JoinTables(), 151, {.supported = kSupportedFeatures, .target_percent = 0});
  const auto without =
      MakeOver(JoinTables(), 151,
               {.supported = kSupportedFeatures.Minus({Feature::kCorrelatedExistsMark}),
                .target_percent = 0});
  const FeatureSet lexical = {Feature::kKeywordCase, Feature::kIdentifierCase,
                              Feature::kQuotedIdentifier, Feature::kLayout};
  int took = 0;
  int same = 0;
  for (uint64_t i = 0; i < 12000; ++i) {
    const auto q = with.Generate(i);
    const auto plain = without.Generate(i);
    EXPECT_FALSE(plain.features.Has(Feature::kCorrelatedExistsMark)) << plain.sql;
    if (!q.features.Has(Feature::kCorrelatedExistsMark)) {
      ++same;
      EXPECT_EQ(q.sql, plain.sql) << i;
      EXPECT_EQ(q.features, plain.features) << i;
      continue;
    }
    ++took;
    SCOPED_TRACE(q.sql);
    EXPECT_FALSE(HasSubquery(plain)) << "it displaces no other subquery: " << plain.sql;
    EXPECT_EQ(q.table, plain.table);
    EXPECT_EQ(q.row_bound, plain.row_bound);
    EXPECT_TRUE(q.features.Contains(plain.features.Minus(lexical)))
        << "it takes nothing away: " << plain.features.Minus(lexical).Minus(q.features).Names();
    ASSERT_NO_FATAL_FAILURE(CheckRowShape(q));
    for (const Feature other :
         {Feature::kInSubquery, Feature::kScalarSubquery, Feature::kCorrelatedExists,
          Feature::kCorrelatedAggregate, Feature::kUncorrelatedValue, Feature::kConditionValue,
          Feature::kHavingValue, Feature::kItemValue, Feature::kGroupValue, Feature::kInMark,
          Feature::kInForm, Feature::kCorrelatedEmptyValue, Feature::kCorrelatedConditionValue,
          Feature::kCorrelatedItemValue}) {
      EXPECT_FALSE(q.features.Has(other)) << FeatureName(other);
    }
  }
  // Measured: 25 of the 12000 take one (drawn last, on the queries every other subquery feature
  // leaves).
  EXPECT_GT(took, 19) << "correlated EXISTS marks: " << took;
  EXPECT_GT(same, 6000);
}

// The table of the FROM item of `stmt` that `qualifier` names, by its alias or its name, read by
// name; nullptr for none.
const GenTable* BindingTable(const sql::SelectStatement& stmt, const std::vector<GenTable>& tables,
                             std::string_view qualifier) {
  for (const sql::FromItem& item : stmt.from) {
    const sql::TableRef* ref = item.table();
    if (ref != nullptr && ref->kind == sql::TableRef::Kind::kName &&
        SameName(item.alias.value_or(ref->name), qualifier)) {
      return TableNamed(tables, ref->name);
    }
  }
  return nullptr;
}

// Whether two columns are of one SQL type, as a key or a residual of SQ8a's block compares them.
bool OneSqlType(const GenColumn& a, const GenColumn& b) {
  return a.kind == b.kind && a.min == b.min && a.max == b.max && a.precision == b.precision &&
         a.scale == b.scale && a.via_override == b.via_override;
}

// What CheckMarkBlock reads of SQ8a's EXISTS block.
struct MarkBlockInfo {
  std::string outer_name;  // the FROM binding it reads out to, as written
  int keys = 0;            // = or IS NOT DISTINCT FROM between an inner and an outer column
  bool null_equal = false;
  bool filter = false;        // an inner column against a literal
  bool filter_first = false;  // ... before the key
  bool residual = false;      // an inner and an outer column compared beyond the first key
};

// Checks an EXISTS over SQ8a's plain block (ExistsMarkBlock): `SELECT *` from one named table
// without an alias, and a WHERE of comparisons alone, each of a column of that table: at least one
// key, `=` or IS NOT DISTINCT FROM with a column of one FROM binding of `outer` (by its alias or
// name) of one SQL type, either way round; a comparison with a literal; and a residual, a
// comparison by =, <, <=, > or >= with a column of that binding of one SQL type -- never <> or !=,
// which DuckDB answers wrongly under a mark. Nothing else: no GROUP BY, HAVING, DISTINCT, ORDER BY,
// LIMIT, OFFSET, WITH or set operation, no arithmetic, no other binding.
void CheckMarkBlock(const sql::SubqueryExpr& sub, const sql::SelectStatement& outer,
                    const std::vector<GenTable>& tables, MarkBlockInfo& info,
                    bool broader_block = false) {
  SCOPED_TRACE(sql::ToSql(*sub.query));
  ASSERT_EQ(sub.kind, sql::SubqueryExpr::Kind::kExists);
  const sql::SelectStatement& block = *sub.query;
  EXPECT_TRUE(block.with.empty());
  EXPECT_TRUE(block.set_operation.empty());
  EXPECT_TRUE(block.grouping.empty());
  EXPECT_TRUE(block.order_by.empty());
  ASSERT_EQ(block.items.size(), 1U);
  if (!broader_block) {
    EXPECT_FALSE(block.distinct);
    EXPECT_TRUE(block.group_by.empty());
    EXPECT_TRUE(block.having.empty());
    EXPECT_FALSE(block.limit.has_value());
    EXPECT_FALSE(block.offset.has_value());
    const sql::SelectStar* star = block.items.front().star();
    ASSERT_NE(star, nullptr) << "SELECT *";
    EXPECT_TRUE(star->qualifier.empty());
  }
  ASSERT_EQ(block.from.size(), 1U);
  const sql::TableRef* ref = block.from.front().table();
  ASSERT_NE(ref, nullptr);
  EXPECT_EQ(ref->kind, sql::TableRef::Kind::kName);
  EXPECT_FALSE(block.from.front().alias.has_value());
  const GenTable* inner = TableNamed(tables, ref->name);
  ASSERT_NE(inner, nullptr) << ref->name;
  ASSERT_FALSE(block.where.empty()) << "a key at least";
  // One side of a comparison: a literal, or a qualified column of the inner table or of an outer
  // binding.
  struct Side {
    bool literal = false;
    bool inner = false;
    const GenColumn* column = nullptr;
    std::string qualifier;
  };
  const auto side = [&](const sql::Expr& e) {
    Side s;
    s.literal = IsLiteral(e);
    if (const sql::ColumnRef* c = AsColumn(e); c != nullptr && !c->qualifier.empty()) {
      s.qualifier = c->qualifier;
      s.inner = SameName(c->qualifier, ref->name);
      s.column = ColumnNamed(s.inner ? inner : BindingTable(outer, tables, c->qualifier), c->name);
    }
    return s;
  };
  for (std::size_t n = 0; n < block.where.size(); ++n) {
    const sql::Expr& conjunct = block.where[n];
    SCOPED_TRACE(sql::ToSql(conjunct));
    const sql::Expr* left = nullptr;
    const sql::Expr* right = nullptr;
    bool equality = false;
    bool unequal = false;
    if (const auto* cmp = std::get_if<sql::BinaryExpr>(&conjunct);
        cmp != nullptr && cmp->op >= sql::BinaryOp::kEq && cmp->op <= sql::BinaryOp::kGe) {
      left = &*cmp->left;
      right = &*cmp->right;
      equality = cmp->op == sql::BinaryOp::kEq;
      unequal = cmp->op == sql::BinaryOp::kNe;
    } else if (const auto* distinct = std::get_if<sql::DistinctFromExpr>(&conjunct);
               distinct != nullptr && distinct->negated) {
      left = &*distinct->left;
      right = &*distinct->right;
      equality = true;
      info.null_equal = true;
    }
    ASSERT_TRUE(left != nullptr && right != nullptr) << "a comparison or IS NOT DISTINCT FROM";
    const Side a = side(*left);
    const Side b = side(*right);
    if (b.literal) {
      EXPECT_TRUE(a.inner && a.column != nullptr) << "a column of the block's table, first";
      info.filter = true;
      info.filter_first = info.filter_first || n == 0;
      continue;
    }
    ASSERT_TRUE(a.column != nullptr && b.column != nullptr)
        << "a column of the block's table and one of an outer binding";
    ASSERT_NE(a.inner, b.inner) << "an inner and an outer column";
    const Side& inner_side = a.inner ? a : b;
    const Side& outer_side = a.inner ? b : a;
    EXPECT_TRUE(OneSqlType(*inner_side.column, *outer_side.column)) << "one SQL type";
    EXPECT_TRUE(info.outer_name.empty() || SameName(info.outer_name, outer_side.qualifier))
        << "one outer binding";
    info.outer_name = outer_side.qualifier;
    EXPECT_FALSE(unequal) << "no <> or != against an outer column (DuckDB's wrong answer)";
    if (equality && info.keys == 0) {
      ++info.keys;
      continue;
    }
    info.keys += equality ? 1 : 0;
    info.residual = true;
  }
  EXPECT_GE(info.keys, 1) << "an equality key";
}

// Whether `e` is a mark of SQ8a, `[NOT] EXISTS (q)`: its subquery, `negated` set for NOT EXISTS, or
// nullptr.
const sql::SubqueryExpr* AsMark(const sql::Expr& e, bool& negated) {
  const sql::Expr* inner = &e;
  negated = false;
  if (const auto* unary = std::get_if<sql::UnaryExpr>(inner);
      unary != nullptr && unary->op == sql::UnaryOp::kNot) {
    inner = &*unary->operand;
    negated = true;
  }
  const auto* sub = std::get_if<sql::SubqueryExpr>(inner);
  return sub != nullptr && sub->kind == sql::SubqueryExpr::Kind::kExists ? sub : nullptr;
}

// Whether `e` is a mark's other branch: a qualified column against a literal, or IS NULL.
bool IsMarkBranch(const sql::Expr& e) {
  if (const auto* cmp = std::get_if<sql::BinaryExpr>(&e);
      cmp != nullptr && cmp->op >= sql::BinaryOp::kEq && cmp->op <= sql::BinaryOp::kGe) {
    const sql::ColumnRef* c = AsColumn(*cmp->left);
    return c != nullptr && !c->qualifier.empty() && IsLiteral(*cmp->right);
  }
  if (const auto* is_null = std::get_if<sql::IsNullExpr>(&e);
      is_null != nullptr && !is_null->negated) {
    const sql::ColumnRef* c = AsColumn(*is_null->operand);
    return c != nullptr && !c->qualifier.empty();
  }
  return false;
}

// What MarkForm counts of the conditions over SQ8a's marks.
struct MarkCounts {
  int marks = 0;
  int not_exists = 0;           // NOT EXISTS marks
  int not_exists_under_or = 0;  // ORs with a NOT EXISTS mark among their branches
};

// The form of a condition over SQ8a's marks (ExistsCondition), or "" for none: "alone" where
// `alone` admits the mark by itself (a CASE WHEN's condition), "or" (a mark OR a branch, either way
// round), "two" (a mark OR a mark), "not_and" or "not_or" (NOT over a mark AND or OR a branch).
std::string_view MarkForm(const sql::Expr& e, bool alone, MarkCounts& counts) {
  bool negated = false;
  if (AsMark(e, negated) != nullptr) {
    ++counts.marks;
    counts.not_exists += negated ? 1 : 0;
    return alone ? "alone" : "";
  }
  const sql::BinaryExpr* junction = std::get_if<sql::BinaryExpr>(&e);
  bool under_not = false;
  if (const auto* unary = std::get_if<sql::UnaryExpr>(&e);
      unary != nullptr && unary->op == sql::UnaryOp::kNot) {
    junction = std::get_if<sql::BinaryExpr>(&*unary->operand);
    under_not = true;
  }
  if (junction == nullptr ||
      (junction->op != sql::BinaryOp::kOr && (!under_not || junction->op != sql::BinaryOp::kAnd))) {
    return "";
  }
  int marks = 0;
  int branches = 0;
  bool not_exists = false;
  for (const sql::Expr* operand : {&*junction->left, &*junction->right}) {
    if (AsMark(*operand, negated) != nullptr) {
      ++marks;
      ++counts.marks;
      counts.not_exists += negated ? 1 : 0;
      not_exists = not_exists || negated;
    } else if (IsMarkBranch(*operand)) {
      ++branches;
    }
  }
  if (marks + branches != 2 || marks == 0 || (under_not && marks != 1)) {
    return "";
  }
  if (under_not) {
    return junction->op == sql::BinaryOp::kAnd ? "not_and" : "not_or";
  }
  counts.not_exists_under_or += not_exists ? 1 : 0;
  return marks == 2 ? "two" : "or";
}

// "integers" for 1 or 0, "strings" for 'y' or 'n', the values of SQ8a's CASE, else "".
std::string_view MarkValueKind(const sql::Expr& e) {
  const auto* lit = std::get_if<sql::Literal>(&e);
  if (lit == nullptr || lit->negative) {
    return "";
  }
  if (lit->kind == sql::Literal::Kind::kInteger && (lit->text == "1" || lit->text == "0")) {
    return "integers";
  }
  if (lit->kind == sql::Literal::Kind::kString && (lit->text == "y" || lit->text == "n")) {
    return "strings";
  }
  return "";
}

// The values of SQ8a's CASE (ExistsCase), `CASE WHEN <condition> THEN v ELSE w END` over a
// condition of MarkForm's, the mark alone too, v and w two different values of MarkValueKind's:
// their kind, and the condition's form in `form`; "" for anything else.
std::string_view MarkCaseKind(const sql::Expr& e, MarkCounts& counts, std::string_view& form) {
  const auto* when = std::get_if<sql::CaseExpr>(&e);
  const sql::Expr* otherwise = nullptr;
  if (when != nullptr && when->otherwise.has_value()) {
    otherwise = &**when->otherwise;
  }
  if (otherwise == nullptr || when->operand.has_value() || when->branches.size() != 1) {
    return "";
  }
  form = MarkForm(*when->branches.front().when, /*alone=*/true, counts);
  const sql::Expr& then = *when->branches.front().then;
  const std::string_view kind = MarkValueKind(then);
  if (form.empty() || kind.empty() || MarkValueKind(*otherwise) != kind ||
      sql::ToSql(then) == sql::ToSql(*otherwise)) {
    return "";
  }
  return kind;
}

// The form of a filter's conjunct over SQ8a's marks (ExistsFilter), or "": MarkForm's but "alone",
// or "case", `CASE WHEN <condition> THEN v ELSE w END = v` (MarkCaseKind).
std::string_view MarkFilterForm(const sql::Expr& e, MarkCounts& counts, int& strings) {
  if (const auto* cmp = std::get_if<sql::BinaryExpr>(&e);
      cmp != nullptr && cmp->op == sql::BinaryOp::kEq &&
      std::holds_alternative<sql::CaseExpr>(*cmp->left)) {
    std::string_view form;
    const std::string_view kind = MarkCaseKind(*cmp->left, counts, form);
    if (kind.empty() || MarkValueKind(*cmp->right) != kind) {
      return "";
    }
    strings += kind == "strings" ? 1 : 0;
    return "case";
  }
  return MarkForm(e, /*alone=*/false, counts);
}

// Checks an aggregate over SQ8a's CASE (MarkCallText) and names it in `name`: COUNT [DISTINCT],
// MIN, MAX or SUM of `CASE WHEN <condition> THEN o.x [ELSE 0] END` over a condition of MarkForm's,
// o.x a qualified column of an outer binding -- an argument that reads a column beside the marks --
// never a DOUBLE but under COUNT, an integer under SUM, and ELSE 0 under SUM alone.
void CheckMarkCall(const sql::AggregateCall& call, const sql::SelectStatement& stmt,
                   const std::vector<GenTable>& tables, MarkCounts& counts, std::string& name) {
  const bool counted = call.kind == sql::AggKind::kCount;
  ASSERT_TRUE(counted || call.kind == sql::AggKind::kSum || call.kind == sql::AggKind::kMin ||
              call.kind == sql::AggKind::kMax)
      << ToString(call.kind);
  EXPECT_TRUE(!call.distinct || counted);
  const sql::CaseExpr* when = nullptr;
  if (call.arg.has_value()) {
    when = std::get_if<sql::CaseExpr>(&**call.arg);
  }
  ASSERT_NE(when, nullptr) << "a CASE";
  EXPECT_FALSE(when->operand.has_value());
  ASSERT_EQ(when->branches.size(), 1U);
  EXPECT_FALSE(MarkForm(*when->branches.front().when, /*alone=*/true, counts).empty())
      << "a condition over marks";
  const sql::ColumnRef* then = AsColumn(*when->branches.front().then);
  ASSERT_NE(then, nullptr) << "THEN reads a column: never an aggregate of marks and literals";
  const GenColumn* column = ColumnNamed(BindingTable(stmt, tables, then->qualifier), then->name);
  ASSERT_NE(column, nullptr) << then->qualifier << "." << then->name;
  const sql::Expr* otherwise = nullptr;
  if (when->otherwise.has_value()) {
    otherwise = &**when->otherwise;
  }
  if (otherwise != nullptr) {
    EXPECT_EQ(call.kind, sql::AggKind::kSum) << "ELSE 0 under SUM alone";
    EXPECT_EQ(sql::ToSql(*otherwise), "0");
  }
  switch (call.kind) {
    case sql::AggKind::kCount:
      EXPECT_TRUE(!call.distinct || column->kind != ValueKind::kDouble);
      name = call.distinct ? "count_distinct" : "count";
      return;
    case sql::AggKind::kSum:
      EXPECT_EQ(column->kind, ValueKind::kInteger);
      name = otherwise != nullptr ? "sum_else" : "sum";
      return;
    default:
      EXPECT_NE(column->kind, ValueKind::kDouble);
      name = call.kind == sql::AggKind::kMin ? "min" : "max";
      return;
  }
}

TEST(QueryGenerator, NestedCorrelationsHaveThreeQueryBlocks) {
  const auto gen =
      MakeOver(JoinTables(), 71, {.supported = kSupportedFeatures, .target_percent = 0});
  int nested = 0;
  for (uint64_t i = 0; i < 4000; ++i) {
    const auto q = gen.Generate(i);
    if (!q.features.Has(Feature::kNestedCorrelation)) {
      continue;
    }
    ++nested;
    SCOPED_TRACE(q.sql);
    EXPECT_TRUE(q.features.Has(Feature::kCorrelatedExists));
    EXPECT_TRUE(q.features.Has(Feature::kBooleanExpressions));
    const auto parsed = sql::Parse(q.sql);
    ASSERT_TRUE(parsed.has_value()) << parsed.error().message;
    std::vector<const sql::SubqueryExpr*> blocks;
    DeepSubqueries(*parsed, blocks);
    ASSERT_EQ(blocks.size(), 2U);
    EXPECT_FALSE(blocks.front()->query->where.empty());
    EXPECT_FALSE(blocks.back()->query->where.empty());
  }
  EXPECT_GT(nested, 10);
}

TEST(QueryGenerator, MiddleEqualityExistsReachesPastTheMiddleTable) {
  const auto features =
      kSupportedFeatures.Minus({Feature::kLayout, Feature::kKeywordCase, Feature::kIdentifierCase,
                                Feature::kQuotedIdentifier, Feature::kEnclosingMembershipProbe});
  const auto gen = MakeOver(JoinTables(), 71, {.supported = features, .target_percent = 0});
  const auto control = MakeOver(
      JoinTables(), 71,
      {.supported = features.Minus({Feature::kMiddleEqualityExists}), .target_percent = 0});
  int positive = 0;
  int negative = 0;
  bool saw_in = false;
  bool saw_not_in = false;
  for (uint64_t i = 0; i < 4000; ++i) {
    const auto q = gen.Generate(i);
    const auto plain = control.Generate(i);
    if (!q.features.Has(Feature::kMiddleEqualityExists)) {
      EXPECT_EQ(q.sql, plain.sql);
      continue;
    }
    SCOPED_TRACE(q.sql);
    EXPECT_FALSE(plain.features.Has(Feature::kMiddleEqualityExists));
    const auto parsed = sql::Parse(q.sql);
    ASSERT_TRUE(parsed.has_value()) << parsed.error().message;
    std::vector<const sql::SubqueryExpr*> blocks;
    DeepSubqueries(*parsed, blocks);
    ASSERT_EQ(blocks.size(), 2U);
    const bool membership = blocks.front()->kind == sql::SubqueryExpr::Kind::kIn;
    EXPECT_EQ(q.features.Has(Feature::kCorrelatedIn), membership);
    EXPECT_EQ(q.features.Has(Feature::kCorrelatedExists), !membership);
    EXPECT_EQ(blocks.back()->kind, sql::SubqueryExpr::Kind::kExists);
    saw_in |= membership && !blocks.front()->negated;
    saw_not_in |= membership && blocks.front()->negated;
    const auto& middle = *blocks.front()->query;
    const auto& inner = *blocks.back()->query;
    ASSERT_FALSE(middle.where.empty());
    ASSERT_FALSE(inner.where.empty());
    // The repeated equality must use the same outer name in both blocks. A comparison to
    // the middle binding instead would exercise the existing one-level rule.
    EXPECT_EQ(sql::ToSql(inner.where.front()), sql::ToSql(middle.where.front()));
    ASSERT_EQ(middle.from.size(), 1U);
    ASSERT_EQ(inner.from.size(), 1U);
    ASSERT_NE(inner.from.front().table(), nullptr);
    ASSERT_NE(middle.from.front().table(), nullptr);
    EXPECT_EQ(inner.from.front().table()->name, middle.from.front().table()->name);
    if (q.sql.contains("AND NOT EXISTS(SELECT * FROM ")) {
      ++negative;
    } else {
      ++positive;
    }
  }
  EXPECT_GT(positive, 0);
  EXPECT_GT(negative, 0);
  EXPECT_TRUE(saw_in);
  EXPECT_TRUE(saw_not_in);
}

TEST(QueryGenerator, EnclosingMembershipProbesUseAnIndependentSet) {
  const auto features =
      kSupportedFeatures.Minus({Feature::kLayout, Feature::kKeywordCase, Feature::kIdentifierCase,
                                Feature::kQuotedIdentifier});
  const auto gen = MakeOver(JoinTables(), 71, {.supported = features, .target_percent = 0});
  bool positive = false;
  bool negative = false;
  bool filtered = false;
  bool alternate_probe = false;
  bool compared = false;
  bool negated_or = false;
  bool conditional_or = false;
  for (uint64_t i = 0; i < 2500; ++i) {
    if (positive && negative && filtered && alternate_probe && compared && negated_or &&
        conditional_or) {
      break;
    }
    const auto q = gen.Generate(i);
    if (!q.features.Has(Feature::kEnclosingMembershipProbe)) {
      continue;
    }
    SCOPED_TRACE(q.sql);
    const auto parsed = sql::Parse(q.sql);
    ASSERT_TRUE(parsed.has_value()) << parsed.error().message;
    std::vector<const sql::SubqueryExpr*> blocks;
    DeepSubqueries(*parsed, blocks);
    ASSERT_EQ(blocks.size(), 2U);
    EXPECT_EQ(blocks.front()->kind, sql::SubqueryExpr::Kind::kExists);
    const auto& mark = *blocks.back();
    EXPECT_EQ(mark.kind, sql::SubqueryExpr::Kind::kIn);
    ASSERT_TRUE(mark.operand.has_value());
    ASSERT_EQ(mark.query->from.size(), 1U);
    ASSERT_NE(mark.query->from.front().table(), nullptr);
    const auto* probe = std::get_if<sql::ColumnRef>(&**mark.operand);
    ASSERT_NE(probe, nullptr);
    const auto& inner = mark.query->from.front().table()->name;
    EXPECT_NE(probe->qualifier, inner);
    ASSERT_FALSE(blocks.front()->query->where.empty());
    const auto key_condition = sql::ToSql(blocks.front()->query->where.front());
    alternate_probe |= !key_condition.contains(sql::ToSql(**mark.operand));
    for (const auto& conjunct : blocks.front()->query->where) {
      ForEachNode(conjunct, [&](const sql::Expr& node) {
        if (const auto* unary = std::get_if<sql::UnaryExpr>(&node);
            unary != nullptr && unary->op == sql::UnaryOp::kNot) {
          const auto* binary = std::get_if<sql::BinaryExpr>(&*unary->operand);
          negated_or |= binary != nullptr && binary->op == sql::BinaryOp::kOr;
        }
        conditional_or |= std::holds_alternative<sql::CaseExpr>(node);
        const auto* either = std::get_if<sql::BinaryExpr>(&node);
        if (either == nullptr || either->op != sql::BinaryOp::kOr) {
          return;
        }
        const auto* comparison = std::get_if<sql::BinaryExpr>(&*either->right);
        if (comparison != nullptr && comparison->op == sql::BinaryOp::kGt) {
          const auto* column = std::get_if<sql::ColumnRef>(&*comparison->left);
          ASSERT_NE(column, nullptr);
          EXPECT_EQ(column->qualifier, inner);
          EXPECT_FALSE(key_condition.contains(sql::ToSql(*comparison->left)));
          compared = true;
        }
      });
    }
    for (const auto& conjunct : mark.query->where) {
      filtered = true;
      ForEachNode(conjunct, [&](const sql::Expr& node) {
        if (const auto* column = std::get_if<sql::ColumnRef>(&node)) {
          EXPECT_EQ(column->qualifier, inner);
        }
      });
    }
    positive |= !mark.negated;
    negative |= mark.negated;
  }
  EXPECT_TRUE(positive);
  EXPECT_TRUE(negative);
  EXPECT_TRUE(filtered);
  EXPECT_TRUE(alternate_probe);
  EXPECT_TRUE(compared);
  EXPECT_TRUE(negated_or);
  EXPECT_TRUE(conditional_or);
}

TEST(QueryGenerator, CorrelatedMembershipBoundsRepeatedKeys) {
  const auto generator = [](int64_t rows) {
    auto tables = Tables();
    for (auto& table : tables) {
      table.rows = rows;
    }
    const auto repeated = Stats(rows, 1, rows);
    tables.front().refs = {GenRef{.columns = {"i"},
                                  .table = "big",
                                  .ref_columns = {"i"},
                                  .stats = repeated,
                                  .ref_stats = repeated}};
    return MakeOver(std::move(tables), 71,
                    {.supported = kSupportedFeatures.Minus({Feature::kCommaJoin, Feature::kJoinOn}),
                     .target_percent = 0});
  };
  const auto within = generator(100);
  const auto above = generator(101);
  const auto nested_membership = [](const GeneratedQuery& query) {
    return query.features.Has(Feature::kCorrelatedIn) &&
           query.features.Has(Feature::kMiddleEqualityExists);
  };
  bool sampled = false;
  bool sampled_mixed = false;
  bool sampled_checked = false;
  for (uint64_t i = 0; i < 2000; ++i) {
    const auto small = within.Generate(i);
    const auto large = above.Generate(i);
    sampled |= nested_membership(small);
    sampled_mixed |= small.features.Has(Feature::kMixedMembershipItem);
    if (small.features.Has(Feature::kKeylessMembership)) {
      const auto parsed = sql::Parse(small.sql);
      ASSERT_TRUE(parsed.has_value()) << parsed.error().message;
      std::vector<const sql::SubqueryExpr*> blocks;
      DeepSubqueries(*parsed, blocks);
      for (const auto* block : blocks) {
        for (const auto& condition : block->query->where) {
          const auto* predicate = std::get_if<sql::BinaryExpr>(&condition);
          sampled_checked |= predicate != nullptr && predicate->op == sql::BinaryOp::kLt &&
                             std::holds_alternative<sql::CastExpr>(*predicate->left);
        }
      }
    }
    EXPECT_FALSE(nested_membership(large)) << i;
    EXPECT_FALSE(large.features.Has(Feature::kMixedMembershipItem)) << i;
    EXPECT_FALSE(large.features.Has(Feature::kKeylessMembership)) << i;
  }
  EXPECT_TRUE(sampled);
  EXPECT_TRUE(sampled_mixed);
  EXPECT_TRUE(sampled_checked);
}

TEST(QueryGenerator, KeylessExistenceBoundsCandidatePairs) {
  const auto generator = [](int64_t rows) {
    auto tables = JoinTables();
    for (auto& table : tables) {
      table.rows = rows;
    }
    return MakeOver(std::move(tables), 71,
                    {.supported = kSupportedFeatures.Minus({Feature::kCommaJoin, Feature::kJoinOn,
                                                            Feature::kLayout, Feature::kKeywordCase,
                                                            Feature::kCorrelatedExistsMark}),
                     .target_percent = 0});
  };
  const auto within = generator(100);
  const auto above = generator(101);
  bool exists = false;
  bool not_exists = false;
  bool outer_only = false;
  bool mixed = false;
  for (uint64_t i = 0; i < 2000; ++i) {
    EXPECT_FALSE(above.Generate(i).features.Has(Feature::kKeylessExists)) << i;
    const auto query = within.Generate(i);
    if (query.features.Has(Feature::kKeylessExists)) {
      EXPECT_TRUE(query.features.Has(Feature::kCorrelatedExists));
      if (query.sql.contains("NOT EXISTS(")) {
        not_exists = true;
      } else {
        exists = true;
      }
      const auto parsed = sql::Parse(query.sql);
      ASSERT_TRUE(parsed.has_value()) << query.sql;
      for (const sql::Expr& conjunct : parsed->where) {
        bool negated = false;
        if (const auto* subquery = AsMark(conjunct, negated)) {
          const auto& where = subquery->query->where;
          ASSERT_EQ(where.size(), 1U) << query.sql;
          const auto* cmp = std::get_if<sql::BinaryExpr>(&where.front());
          ASSERT_NE(cmp, nullptr) << query.sql;
          outer_only |= IsLiteral(*cmp->right);
          mixed |= AsColumn(*cmp->right) != nullptr;
        }
      }
    }
  }
  EXPECT_TRUE(exists);
  EXPECT_TRUE(not_exists);
  EXPECT_TRUE(outer_only);
  EXPECT_TRUE(mixed);
}

TEST(QueryGenerator, ComputedMembershipMarksDrawPlainAndCheckedItems) {
  const auto features = kSupportedFeatures.Minus(
      {Feature::kLayout, Feature::kKeywordCase, Feature::kCorrelatedAggregate,
       Feature::kNestedCorrelation, Feature::kMiddleEqualityExists,
       Feature::kEnclosingMembershipProbe, Feature::kDerivedCorrelation});
  const auto gen =
      MakeOver(BoundedMembershipTables(), 71, {.supported = features, .target_percent = 0});
  bool plain = false;
  bool checked = false;
  for (uint64_t i = 0; i < 2500 && !(plain && checked); ++i) {
    const auto query = gen.Generate(i);
    if (!query.features.Has(Feature::kComputedMembershipMark)) {
      continue;
    }
    SCOPED_TRACE(query.sql);
    const auto parsed = sql::Parse(query.sql);
    ASSERT_TRUE(parsed.has_value()) << parsed.error().message;
    std::vector<const sql::SubqueryExpr*> blocks;
    DeepSubqueries(*parsed, blocks);
    ASSERT_EQ(blocks.size(), 1U);
    const auto& mark = *blocks.front();
    EXPECT_EQ(mark.kind, sql::SubqueryExpr::Kind::kIn);
    ASSERT_EQ(mark.query->where.size(), 1U);
    const std::string key = sql::ToSql(mark.query->where.front());
    EXPECT_EQ(std::ranges::count(key, '%'), 2);
    EXPECT_TRUE(key.contains("+ 1"));
    ASSERT_EQ(mark.query->items.size(), 1U);
    const auto* item = mark.query->items.front().expr();
    ASSERT_NE(item, nullptr);
    const bool cast = std::holds_alternative<sql::CastExpr>(*item);
    checked |= cast;
    plain |= !cast;
  }
  EXPECT_TRUE(plain);
  EXPECT_TRUE(checked);
}

TEST(QueryGenerator, ComputedMembershipMarksBoundDistinctBindingsTimesInnerRows) {
  const auto features = kSupportedFeatures.Minus(
      {Feature::kLayout, Feature::kKeywordCase, Feature::kCommaJoin, Feature::kJoinOn,
       Feature::kCorrelatedAggregate, Feature::kNestedCorrelation, Feature::kMiddleEqualityExists,
       Feature::kEnclosingMembershipProbe, Feature::kDerivedCorrelation});
  const auto generator = [](int64_t distinct, FeatureSet supported) {
    auto tables = BoundedMembershipTables();
    for (auto& table : tables) {
      table.rows = 1000;
      table.refs.front().stats = Stats(1000, distinct, 100);
      table.refs.front().ref_stats = Stats(1000, distinct, 100);
    }
    return MakeOver(std::move(tables), 71, {.supported = supported, .target_percent = 0});
  };
  const auto within = generator(10, features);
  const auto above = generator(11, features);
  const auto without_marks = generator(11, features.Minus({Feature::kComputedMembershipMark}));
  bool drew_mark = false;
  for (uint64_t i = 0; i < 2000; ++i) {
    drew_mark |= within.Generate(i).features.Has(Feature::kComputedMembershipMark);
    const auto query = above.Generate(i);
    ASSERT_FALSE(query.features.Has(Feature::kComputedMembershipMark)) << query.sql;
    ASSERT_EQ(query.sql, without_marks.Generate(i).sql) << i;
  }
  EXPECT_TRUE(drew_mark);
}

TEST(QueryGenerator, CorrelatedMembershipDrawsBothPolarities) {
  const auto supported = kSupportedFeatures.Minus(
      {Feature::kLayout, Feature::kKeywordCase, Feature::kComputedMembershipMark});
  const auto tables = JoinTables();
  const auto gen = MakeOver(tables, 71, {.supported = supported, .target_percent = 0});
  const auto without_marks = MakeOver(
      tables, 71,
      {.supported =
           supported.Minus({Feature::kKeyedMembershipMark, Feature::kResidualMembershipMark,
                            Feature::kGroupedMembershipMark, Feature::kDeferredMembershipMark}),
       .target_percent = 0});
  int positive = 0;
  int negative = 0;
  int mixed_positive = 0;
  int mixed_negative = 0;
  int grouped_positive = 0;
  int grouped_negative = 0;
  int keyless_positive = 0;
  int keyless_negative = 0;
  int keyless_outer_item = 0;
  int keyless_inner_item = 0;
  int derived = 0;
  int joined = 0;
  int marks = 0;
  int residual_marks = 0;
  int deferred_marks = 0;
  int deferred_outer_items = 0;
  int retained_plain = 0;
  int retained_nested = 0;
  for (uint64_t i = 0; i < 4000; ++i) {
    const auto q = gen.Generate(i);
    if (!q.features.Has(Feature::kCorrelatedIn)) {
      continue;
    }
    SCOPED_TRACE(q.sql);
    const auto original = without_marks.Generate(i);
    if (q.features.Has(Feature::kKeyedMembershipMark) ||
        q.features.Has(Feature::kResidualMembershipMark) ||
        q.features.Has(Feature::kGroupedMembershipMark) ||
        q.features.Has(Feature::kDeferredMembershipMark)) {
      EXPECT_NE(q.sql, original.sql);
      EXPECT_FALSE(original.features.Has(Feature::kMiddleEqualityExists));
      ++marks;
      residual_marks += static_cast<int>(q.features.Has(Feature::kResidualMembershipMark));
      deferred_marks += static_cast<int>(q.features.Has(Feature::kDeferredMembershipMark));
    } else {
      EXPECT_EQ(q.sql, original.sql);
    }
    EXPECT_FALSE(q.features.Has(Feature::kCorrelatedExists));
    ASSERT_NO_FATAL_FAILURE(CheckRowShape(q));
    const auto parsed = sql::Parse(q.sql);
    ASSERT_TRUE(parsed.has_value()) << parsed.error().message;
    std::vector<const sql::SubqueryExpr*> blocks;
    DeepSubqueries(*parsed, blocks);
    ASSERT_EQ(blocks.size(), q.features.Has(Feature::kMiddleEqualityExists) ? 2U : 1U);
    EXPECT_EQ(blocks.front()->query->items.size(), 1U);
    const auto& set = *blocks.front()->query;
    if (q.features.Has(Feature::kDerivedCorrelation)) {
      ++derived;
      EXPECT_TRUE(set.where.empty());
      const bool two_inputs = q.features.Has(Feature::kJoinedCorrelation);
      joined += static_cast<int>(two_inputs);
      ASSERT_EQ(set.from.size(), two_inputs ? 2U : 1U);
      for (const auto& binding : set.from) {
        const auto* input = std::get_if<sql::DerivedTable>(&binding.source);
        ASSERT_NE(input, nullptr);
        EXPECT_EQ(input->query->where.size(), 1U);
      }
    } else if (!q.features.Contains(
                   {Feature::kKeylessMembership, Feature::kDeferredMembershipMark})) {
      EXPECT_FALSE(set.where.empty());
    }
    const bool mixed = q.features.Has(Feature::kMixedMembershipItem);
    const bool grouped = q.features.Has(Feature::kGroupedMembershipItem) ||
                         q.features.Has(Feature::kGroupedMembershipMark);
    const bool keyless = q.features.Has(Feature::kKeylessMembership);
    const bool deferred = q.features.Has(Feature::kDeferredMembershipMark);
    if (q.features.Has(Feature::kMiddleEqualityExists)) {
      ++retained_nested;
    } else if (!mixed && !grouped && !keyless && !q.features.Has(Feature::kDerivedCorrelation) &&
               !q.features.Has(Feature::kKeyedMembershipMark) && set.where.size() == 1 &&
               !q.features.Has(Feature::kResidualMembershipMark) && parsed->from.size() == 1) {
      ++retained_plain;
    }
    if (keyless && !set.where.empty()) {
      ASSERT_EQ(set.where.size(), 1U);
      if (const auto* predicate = std::get_if<sql::BinaryExpr>(&set.where.front())) {
        EXPECT_EQ(predicate->op, sql::BinaryOp::kLt);
      } else {
        const auto* gate = std::get_if<sql::IsNullExpr>(&set.where.front());
        ASSERT_NE(gate, nullptr);
        if (q.features.Has(Feature::kResidualMembershipMark)) {
          EXPECT_TRUE(gate->negated);
        } else {
          EXPECT_TRUE(deferred);
          const auto* column = AsColumn(*gate->operand);
          ASSERT_NE(column, nullptr);
          ASSERT_NE(set.from.front().table(), nullptr);
          EXPECT_EQ(column->qualifier, set.from.front().table()->name);
        }
      }
    }
    if (keyless) {
      ASSERT_NE(set.items.front().expr(), nullptr);
      const auto& item = *set.items.front().expr();
      if (const auto* call = std::get_if<sql::FunctionCall>(&item)) {
        EXPECT_TRUE(deferred);
        EXPECT_EQ(Lower(call->name), "coalesce");
      } else {
        const auto* arithmetic = std::get_if<sql::BinaryExpr>(&item);
        if (arithmetic != nullptr) {
          ASSERT_TRUE(deferred);
          EXPECT_EQ(arithmetic->op, sql::BinaryOp::kModulo);
        }
        const auto* selected = AsColumn(arithmetic == nullptr ? item : *arithmetic->left);
        ASSERT_NE(selected, nullptr);
        ASSERT_NE(set.from.front().table(), nullptr);
        if (selected->qualifier == set.from.front().table()->name) {
          EXPECT_FALSE(set.where.empty());
          ++keyless_inner_item;
        } else {
          ++keyless_outer_item;
          deferred_outer_items += static_cast<int>(deferred);
        }
      }
    }
    if (grouped) {
      EXPECT_FALSE(set.group_by.empty());
      EXPECT_FALSE(mixed);
    }
    if (mixed) {
      EXPECT_EQ(parsed->from.size(), 1U);
      EXPECT_EQ(parsed->where.size(), 1U);
      EXPECT_TRUE(q.sql.contains("COALESCE")) << q.sql;
    }
    if (deferred) {
      EXPECT_TRUE(mixed || keyless);
    }
    if (q.sql.contains("NOT IN")) {
      mixed_negative += static_cast<int>(mixed);
      grouped_negative += static_cast<int>(grouped);
      keyless_negative += static_cast<int>(keyless);
      ++negative;
    } else {
      mixed_positive += static_cast<int>(mixed);
      grouped_positive += static_cast<int>(grouped);
      keyless_positive += static_cast<int>(keyless);
      ++positive;
    }
  }
  EXPECT_GT(positive, 10);
  EXPECT_GT(negative, 10);
  EXPECT_GT(deferred_marks, 0);
  EXPECT_GT(deferred_outer_items, 0);
  EXPECT_GT(mixed_negative, 0);
  EXPECT_GT(mixed_positive, 0);
  EXPECT_GT(grouped_negative, 0);
  EXPECT_GT(grouped_positive, 0);
  EXPECT_GT(keyless_positive, 0);
  EXPECT_GT(keyless_negative, 0);
  EXPECT_GT(keyless_outer_item, 0);
  EXPECT_GT(keyless_inner_item, 0);
  EXPECT_GT(derived, 0);
  EXPECT_GT(joined, 0);
  EXPECT_GT(marks, 0);
  EXPECT_GT(residual_marks, 0);
  EXPECT_GT(retained_plain, 0);
  EXPECT_GT(retained_nested, 0);
}

TEST(QueryGenerator, KeylessMembershipMarksDrawGateCaseAndNot) {
  // Give the keyless marks small tables and exclude unrelated subquery families.
  const FeatureSet supported = {
      Feature::kColumns,
      Feature::kIntegerColumns,
      Feature::kIntegerLiteral,
      Feature::kTableName,
      Feature::kQualifiedName,
      Feature::kWhere,
      Feature::kCompareColumns,
      Feature::kCorrelatedExists,
      Feature::kCorrelatedIn,
      Feature::kKeylessMembership,
      Feature::kResidualMembershipMark,
      Feature::kBooleanExpressions,
      Feature::kCase,
  };
  const auto gen =
      MakeOver(BoundedMembershipTables(), 71, {.supported = supported, .target_percent = 0});
  bool saw_gate = false;
  bool saw_case = false;
  bool saw_not = false;
  for (uint64_t i = 0; i < 8000 && !(saw_gate && saw_case && saw_not); ++i) {
    const auto q = gen.Generate(i);
    if (!q.features.Contains({Feature::kKeylessMembership, Feature::kResidualMembershipMark})) {
      continue;
    }
    SCOPED_TRACE(q.sql);
    const auto parsed = sql::Parse(q.sql);
    ASSERT_TRUE(parsed.has_value()) << parsed.error().message;
    std::vector<const sql::SubqueryExpr*> blocks;
    DeepSubqueries(*parsed, blocks);
    ASSERT_EQ(blocks.size(), 1U);
    const auto& set = *blocks.front()->query;
    ASSERT_EQ(set.where.size(), 1U);
    if (const auto* gate = std::get_if<sql::IsNullExpr>(&set.where.front())) {
      EXPECT_TRUE(gate->negated);
      const auto* column = AsColumn(*gate->operand);
      ASSERT_NE(column, nullptr);
      ASSERT_EQ(set.from.size(), 1U);
      ASSERT_NE(set.from.front().table(), nullptr);
      EXPECT_NE(column->qualifier, set.from.front().table()->name);
      saw_gate = true;
    }
    for (const auto& where : parsed->where) {
      ForEachNode(where, [&](const sql::Expr& expr) {
        saw_case |= std::holds_alternative<sql::CaseExpr>(expr);
        const auto* unary = std::get_if<sql::UnaryExpr>(&expr);
        saw_not |= unary != nullptr && unary->op == sql::UnaryOp::kNot;
      });
    }
  }
  EXPECT_TRUE(saw_gate);
  EXPECT_TRUE(saw_case);
  EXPECT_TRUE(saw_not);
}

TEST(QueryGenerator, KeylessDeferredMembershipMarksDrawBothItemShapes) {
  const FeatureSet supported = {Feature::kColumns,
                                Feature::kIntegerColumns,
                                Feature::kIntegerLiteral,
                                Feature::kArithmetic,
                                Feature::kTableName,
                                Feature::kQualifiedName,
                                Feature::kWhere,
                                Feature::kCompareColumns,
                                Feature::kCorrelatedExists,
                                Feature::kCorrelatedIn,
                                Feature::kKeylessMembership,
                                Feature::kDeferredMembershipMark,
                                Feature::kBooleanExpressions};
  const auto gen =
      MakeOver(BoundedMembershipTables(), 71, {.supported = supported, .target_percent = 0});
  bool outer_item = false;
  bool inner_item = false;
  bool projection_only = false;
  bool outer_first = false;
  bool inner_first = false;
  bool local_where = false;
  for (uint64_t i = 0; i < 8000; ++i) {
    const auto q = gen.Generate(i);
    if (!q.features.Has(Feature::kDeferredMembershipMark)) {
      continue;
    }
    SCOPED_TRACE(q.sql);
    const auto parsed = sql::Parse(q.sql);
    ASSERT_TRUE(parsed.has_value()) << parsed.error().message;
    std::vector<const sql::SubqueryExpr*> blocks;
    DeepSubqueries(*parsed, blocks);
    ASSERT_EQ(blocks.size(), 1U);
    const auto& set = *blocks.front()->query;
    const auto* item = set.items.front().expr();
    ASSERT_NE(item, nullptr);
    if (const auto* arith = std::get_if<sql::BinaryExpr>(item)) {
      EXPECT_EQ(arith->op, sql::BinaryOp::kModulo);
      inner_item = true;
    } else if (const auto* call = std::get_if<sql::FunctionCall>(item)) {
      EXPECT_EQ(Lower(call->name), "coalesce");
      ASSERT_EQ(call->args.size(), 2U);
      const auto* first = AsColumn(call->args.front());
      const auto* second = AsColumn(call->args.back());
      ASSERT_NE(first, nullptr);
      ASSERT_NE(second, nullptr);
      ASSERT_NE(set.from.front().table(), nullptr);
      const auto& table = set.from.front().table()->name;
      EXPECT_NE(first->qualifier == table, second->qualifier == table);
      inner_first |= first->qualifier == table;
      outer_first |= second->qualifier == table;
      local_where |= !set.where.empty();
    } else {
      EXPECT_NE(AsColumn(*item), nullptr);
      projection_only |= set.where.empty();
      outer_item |=
          !set.where.empty() && std::holds_alternative<sql::BinaryExpr>(set.where.front());
    }
    if (outer_item && inner_item && projection_only && outer_first && inner_first && local_where) {
      break;
    }
  }
  EXPECT_TRUE(outer_item);
  EXPECT_TRUE(inner_item);
  EXPECT_TRUE(projection_only);
  EXPECT_TRUE(outer_first);
  EXPECT_TRUE(inner_first);
  EXPECT_TRUE(local_where);
}

TEST(QueryGenerator, GroupedMembershipMarksKeepTheGrouping) {
  const FeatureSet supported = {
      Feature::kColumns,
      Feature::kIntegerColumns,
      Feature::kIntegerLiteral,
      Feature::kTableName,
      Feature::kQualifiedName,
      Feature::kWhere,
      Feature::kCompareColumns,
      Feature::kCorrelatedExists,
      Feature::kCorrelatedIn,
      Feature::kGroupBy,
      Feature::kGroupedMembershipItem,
      Feature::kGroupedMembershipMark,
      Feature::kBooleanExpressions,
      Feature::kCountColumn,
      Feature::kCountStar,
      Feature::kMin,
      Feature::kHaving,
  };
  const auto gen =
      MakeOver(BoundedMembershipTables(), 71, {.supported = supported, .target_percent = 0});
  int positives = 0;
  int negatives = 0;
  int counts = 0;
  int minima = 0;
  int guarded = 0;
  for (uint64_t i = 0;
       i < 8000 && (positives == 0 || negatives == 0 || counts == 0 || minima == 0 || guarded == 0);
       ++i) {
    const auto q = gen.Generate(i);
    if (!q.features.Has(Feature::kGroupedMembershipMark)) {
      continue;
    }
    SCOPED_TRACE(q.sql);
    const auto parsed = sql::Parse(q.sql);
    ASSERT_TRUE(parsed.has_value()) << parsed.error().message;
    std::vector<const sql::SubqueryExpr*> blocks;
    DeepSubqueries(*parsed, blocks);
    ASSERT_EQ(blocks.size(), 1U);
    const auto& set = *blocks.front()->query;
    EXPECT_FALSE(set.group_by.empty());
    positives += static_cast<int>(!blocks.front()->negated);
    negatives += static_cast<int>(blocks.front()->negated);
    ASSERT_EQ(set.items.size(), 1U);
    ASSERT_NE(set.items.front().expr(), nullptr);
    const auto* call = std::get_if<sql::AggregateCall>(set.items.front().expr());
    counts += static_cast<int>(call != nullptr && call->kind == sql::AggKind::kCount);
    minima += static_cast<int>(call != nullptr && call->kind == sql::AggKind::kMin);
    guarded += static_cast<int>(!set.having.empty());
  }
  EXPECT_GT(positives, 0);
  EXPECT_GT(negatives, 0);
  EXPECT_GT(counts, 0);
  EXPECT_GT(minima, 0);
  EXPECT_GT(guarded, 0);
}

// SQ8b's seven block shapes retain SQ8a's keyed correlation and expose their feature tag.
TEST(QueryGenerator, CorrelatedExistsBlocksDrawEveryShape) {
  const std::vector<GenTable> tables = JoinTables();
  const auto gen =
      MakeOver(tables, 157,
               {.supported = kSupportedFeatures.Minus(
                    {Feature::kInSubquery, Feature::kScalarSubquery, Feature::kCorrelatedAggregate,
                     Feature::kUncorrelatedValue, Feature::kConditionValue, Feature::kHavingValue,
                     Feature::kItemValue, Feature::kGroupValue, Feature::kInMark, Feature::kInForm,
                     Feature::kCorrelatedEmptyValue, Feature::kCorrelatedConditionValue,
                     Feature::kCorrelatedItemValue}),
                .target_percent = 0});
  std::map<std::string, int> shapes;
  for (uint64_t i = 0; i < 2000; ++i) {
    const auto q = gen.Generate(i);
    if (!q.features.Has(Feature::kCorrelatedExistsMark)) {
      EXPECT_FALSE(q.features.Has(Feature::kCorrelatedExistsBlock));
      continue;
    }
    SCOPED_TRACE(q.sql);
    ASSERT_NO_FATAL_FAILURE(CheckRowShape(q));
    const auto parsed = sql::Parse(q.sql);
    ASSERT_TRUE(parsed.has_value()) << parsed.error().message;
    std::vector<const sql::SubqueryExpr*> all;
    DeepSubqueries(*parsed, all);
    bool broader = false;
    for (const sql::SubqueryExpr* sub : all) {
      const sql::SelectStatement& block = *sub->query;
      std::string shape;
      if (block.distinct) {
        shape = "distinct_offset";
        EXPECT_TRUE(block.offset.has_value());
        EXPECT_TRUE(block.group_by.empty());
        EXPECT_TRUE(block.having.empty());
      } else if (!block.group_by.empty()) {
        shape = block.having.empty() ? "group_offset" : "group_having";
        ASSERT_EQ(block.group_by.size(), 1U);
        EXPECT_NE(AsColumn(block.group_by.front()), nullptr);
        EXPECT_EQ(block.offset.has_value(), block.having.empty());
      } else if (!block.having.empty()) {
        shape = "static_having";
        ASSERT_EQ(block.items.size(), 1U);
        ASSERT_NE(block.items.front().expr(), nullptr);
        const auto* call = std::get_if<sql::AggregateCall>(block.items.front().expr());
        ASSERT_NE(call, nullptr);
        EXPECT_EQ(call->kind, sql::AggKind::kCountStar);
        EXPECT_FALSE(block.offset.has_value());
      } else if (block.limit.has_value()) {
        EXPECT_TRUE(*block.limit == 0 || *block.limit == 1);
        shape = *block.limit == 0 ? "limit_zero" : "limit_one";
        EXPECT_FALSE(block.offset.has_value());
      } else if (block.offset.has_value()) {
        shape = "offset";
      }
      const bool wider = !shape.empty();
      MarkBlockInfo info;
      ASSERT_NO_FATAL_FAILURE(CheckMarkBlock(*sub, *parsed, tables, info, wider));
      if (wider) {
        ++shapes[shape];
        EXPECT_EQ(info.keys, 1);
        EXPECT_FALSE(info.residual) << "every outer reference has an inner representative";
        broader = true;
      }
    }
    EXPECT_EQ(q.features.Has(Feature::kCorrelatedExistsBlock), broader);
  }
  for (const char* shape : {"distinct_offset", "group_offset", "group_having", "static_having",
                            "limit_zero", "limit_one", "offset"}) {
    EXPECT_GT(shapes[shape], 0) << shape;
  }
}

// What a correlated EXISTS mark writes (ADR 0041's SQ8a): every subquery an EXISTS over the plain
// block (CheckMarkBlock), the marks inside one condition of their forms (MarkForm), in one place:
// one more conjunct of WHERE (MarkFilterForm), or of the ON of an inner JOIN with no comma before
// it and outside a FULL JOIN's left input, whose columns and blocks read the FROM items up to that
// JOIN alone; a CASE select item or ORDER BY item of a block that does not aggregate
// (MarkCaseKind), or such an item read by its alias or position; a CASE that is a GROUP BY key,
// read by its alias or position; or an aggregate over a CASE (CheckMarkCall) in the select list,
// HAVING or ORDER BY. Beside it at most one top-level [NOT] EXISTS conjunct of WHERE. Never a mark
// in HAVING outside an aggregate, a mark that is a value (a select item or a comparison's operand
// by itself), a mark in a LEFT or FULL JOIN's ON, a GROUP BY expression that holds one (D38), or an
// ORDER BY expression over its item's alias (D37). Floors per place and form at about 80% of the
// measured counts.
TEST(QueryGenerator, CorrelatedExistsMarksAreBlocksInTheirPlaces) {
  const std::vector<GenTable> tables = JoinTables();
  // The other subquery features off: a mark is drawn only where none of them fired. Correlated
  // EXISTS stays, whose candidates the marks read (CorrelatedCandidates).
  const auto gen =
      MakeOver(tables, 157,
               {.supported = kSupportedFeatures.Minus(
                    {Feature::kInSubquery, Feature::kScalarSubquery, Feature::kCorrelatedAggregate,
                     Feature::kUncorrelatedValue, Feature::kConditionValue, Feature::kHavingValue,
                     Feature::kItemValue, Feature::kGroupValue, Feature::kInMark, Feature::kInForm,
                     Feature::kCorrelatedEmptyValue, Feature::kCorrelatedConditionValue,
                     Feature::kCorrelatedItemValue, Feature::kCorrelatedExistsBlock,
                     Feature::kCorrelatedWindowInputs, Feature::kCorrelatedWindowConsumers,
                     Feature::kEnclosingWindowFilter, Feature::kCorrelatedScalarWindows,
                     Feature::kCorrelatedWindowMembership}),
                .target_percent = 0});
  std::map<std::string, int> places;
  std::map<std::string, int> forms;  // of a filter's conjunct, and of a CASE's condition
  std::map<std::string, int> calls;  // of an aggregate over a mark
  MarkCounts marks;
  int queries = 0;
  int joined = 0;  // beside a join
  int beside = 0;  // a top-level [NOT] EXISTS beside the mark
  int beside_not = 0;
  int null_equal = 0;
  int filters = 0;
  int filters_first = 0;
  int residuals = 0;
  int strings = 0;  // CASE values 'y' and 'n'
  int aliases = 0;  // a mark item read by its alias
  int positions = 0;
  int key_ordered = 0;  // a GROUP BY key ordered by its position too
  int distinct = 0;     // a SELECT DISTINCT item
  int starred = 0;      // an item after a star
  const auto holds = [](const sql::Expr& e) {
    std::vector<const sql::SubqueryExpr*> inside;
    DeepSubqueries(e, inside);
    return !inside.empty();
  };
  const auto aggregates = [](const sql::Expr& e) {
    bool found = false;
    ForEachNode(e, [&](const sql::Expr& node) {
      found = found || std::holds_alternative<sql::AggregateCall>(node);
    });
    return found;
  };
  const sql::Expr no_expr{sql::Literal{}};
  for (uint64_t i = 0; i < 2000; ++i) {
    const auto q = gen.Generate(i);
    if (!q.features.Has(Feature::kCorrelatedExistsMark)) {
      continue;
    }
    SCOPED_TRACE(q.sql);
    ASSERT_NO_FATAL_FAILURE(CheckRowShape(q));
    const auto parsed = sql::Parse(q.sql);
    ASSERT_TRUE(parsed.has_value()) << parsed.error().message;
    const sql::SelectStatement& stmt = *parsed;
    ++queries;
    joined += stmt.from.size() > 1 ? 1 : 0;
    // Every subquery is an EXISTS over the plain block, none inside another's.
    std::vector<const sql::SubqueryExpr*> all;
    DeepSubqueries(stmt, all);
    ASSERT_FALSE(all.empty());
    std::map<const sql::SubqueryExpr*, MarkBlockInfo> blocks;
    for (const sql::SubqueryExpr* sub : all) {
      MarkBlockInfo info;
      ASSERT_NO_FATAL_FAILURE(CheckMarkBlock(*sub, stmt, tables, info));
      null_equal += info.null_equal ? 1 : 0;
      filters += info.filter ? 1 : 0;
      filters_first += info.filter_first ? 1 : 0;
      residuals += info.residual ? 1 : 0;
      blocks.emplace(sub, std::move(info));
    }
    for (const sql::Expr& e : stmt.group_by) {
      EXPECT_FALSE(holds(e)) << "the mark item's text as a key (D38)";
    }
    for (const sql::Expr* e : sql::GroupingExprs(stmt.grouping)) {
      EXPECT_FALSE(holds(*e)) << "in a grouping set";
    }
    // No ORDER BY expression reads the mark item's alias (D37): only the alias alone.
    for (const sql::OrderItem& item : stmt.order_by) {
      if (AsColumn(item.expr) != nullptr) {
        continue;
      }
      ForEachNode(item.expr, [](const sql::Expr& node) {
        const sql::ColumnRef* c = AsColumn(node);
        EXPECT_FALSE(c != nullptr && c->qualifier.empty() && Lower(c->name) == "cm")
            << "an ORDER BY expression over the mark item's alias (D37)";
      });
    }
    // The places that hold marks: a WHERE conjunct that is a bare [NOT] EXISTS is the semi or
    // anti join beside the mark; every other is the mark's one place.
    struct Holder {
      std::string clause;
      std::size_t at = 0;
      const sql::Expr* expr = nullptr;
    };
    std::vector<Holder> holders;
    int besides = 0;
    for (std::size_t n = 0; n < stmt.where.size(); ++n) {
      if (!holds(stmt.where[n])) {
        continue;
      }
      if (bool negated = false; AsMark(stmt.where[n], negated) != nullptr) {
        ++besides;
        beside_not += negated ? 1 : 0;
        continue;
      }
      holders.push_back({.clause = "where", .at = n, .expr = &stmt.where[n]});
    }
    EXPECT_LE(besides, 1) << "one top-level EXISTS beside the mark at most";
    beside += besides;
    for (std::size_t k = 0; k < stmt.from.size(); ++k) {
      for (const sql::Expr& e : stmt.from[k].on) {
        if (holds(e)) {
          holders.push_back({.clause = "on", .at = k, .expr = &e});
        }
      }
    }
    for (std::size_t n = 0; n < stmt.items.size(); ++n) {
      if (stmt.items[n].expr() != nullptr && holds(*stmt.items[n].expr())) {
        holders.push_back({.clause = "item", .at = n, .expr = stmt.items[n].expr()});
      }
    }
    for (std::size_t n = 0; n < stmt.having.size(); ++n) {
      if (holds(stmt.having[n])) {
        holders.push_back({.clause = "having", .at = n, .expr = &stmt.having[n]});
      }
    }
    for (std::size_t n = 0; n < stmt.order_by.size(); ++n) {
      if (holds(stmt.order_by[n].expr)) {
        holders.push_back({.clause = "order_by", .at = n, .expr = &stmt.order_by[n].expr});
      }
    }
    ASSERT_EQ(holders.size(), 1U) << "one place";
    const std::string& clause = holders.front().clause;
    const std::size_t at = holders.front().at;
    const sql::Expr& holder = *holders.front().expr;
    if (clause == "where" || clause == "on") {
      const std::string_view form = MarkFilterForm(holder, marks, strings);
      ASSERT_FALSE(form.empty()) << "a conjunct of no known form: " << sql::ToSql(holder);
      ++places[clause];
      ++forms[std::string(form)];
      if (clause == "where") {
        continue;
      }
      // An inner JOIN's ON with no comma before it, outside a FULL JOIN's left input, whose
      // columns and blocks read the FROM items up to that JOIN alone.
      EXPECT_EQ(stmt.from[at].connector, sql::Connector::kInner) << "an inner JOIN's ON";
      std::vector<std::string> reach;
      for (std::size_t g = 0; g <= at; ++g) {
        EXPECT_NE(stmt.from[g].connector, sql::Connector::kComma) << "a comma before the JOIN";
        const sql::TableRef* ref = stmt.from[g].table();
        ASSERT_NE(ref, nullptr);
        reach.push_back(Lower(stmt.from[g].alias.value_or(
            ref->kind == sql::TableRef::Kind::kPath ? PathBindingName(ref->name) : ref->name)));
      }
      for (std::size_t p = at + 1;
           p < stmt.from.size() && stmt.from[p].connector != sql::Connector::kComma; ++p) {
        EXPECT_NE(stmt.from[p].connector, sql::Connector::kFull) << "in a FULL JOIN's left input";
      }
      ForEachNode(holder, [&](const sql::Expr& node) {
        if (const sql::ColumnRef* c = AsColumn(node)) {
          EXPECT_TRUE(std::ranges::contains(reach, Lower(c->qualifier)))
              << c->qualifier << "." << c->name << ": a FROM item after the JOIN";
        }
      });
      std::vector<const sql::SubqueryExpr*> inside;
      DeepSubqueries(holder, inside);
      for (const sql::SubqueryExpr* sub : inside) {
        EXPECT_TRUE(std::ranges::contains(reach, Lower(blocks.at(sub).outer_name)))
            << blocks.at(sub).outer_name << ": a mark reads a FROM item after the JOIN";
      }
      continue;
    }
    // The block groups or aggregates: a key, a HAVING or an aggregate outside a subquery.
    bool grouped = !stmt.group_by.empty() || !stmt.grouping.empty() || !stmt.having.empty();
    for (const sql::SelectItem& item : stmt.items) {
      grouped = grouped || (item.expr() != nullptr && aggregates(*item.expr()));
    }
    for (const sql::OrderItem& item : stmt.order_by) {
      grouped = grouped || aggregates(item.expr);
    }
    // An aggregate's argument over the marks.
    const sql::AggregateCall* call = nullptr;
    ForEachNode(holder, [&](const sql::Expr& node) {
      if (const auto* c = std::get_if<sql::AggregateCall>(&node);
          c != nullptr && c->arg.has_value() && holds(**c->arg)) {
        call = c;
      }
    });
    if (call != nullptr) {
      std::string name;
      ASSERT_NO_FATAL_FAILURE(CheckMarkCall(*call, stmt, tables, marks, name));
      ++places["argument_" + clause];
      ++calls[name];
      if (clause == "item") {
        EXPECT_EQ(at + 1, stmt.items.size()) << "the last select item";
        EXPECT_EQ(std::get_if<sql::AggregateCall>(&holder), call) << "the call alone";
      } else if (clause == "having") {
        const auto* cmp = std::get_if<sql::BinaryExpr>(&holder);
        const auto* is_null = std::get_if<sql::IsNullExpr>(&holder);
        EXPECT_TRUE((cmp != nullptr && std::get_if<sql::AggregateCall>(&*cmp->left) == call &&
                     IsLiteral(*cmp->right)) ||
                    (is_null != nullptr && is_null->negated &&
                     std::get_if<sql::AggregateCall>(&*is_null->operand) == call))
            << "the call against a literal";
      } else {
        EXPECT_FALSE(stmt.distinct) << "SELECT DISTINCT orders by its items";
        EXPECT_EQ(std::get_if<sql::AggregateCall>(&holder), call) << "the call alone";
      }
      continue;
    }
    ASSERT_NE(clause, "having") << "a mark in HAVING outside an aggregate's argument (SQ13)";
    std::string_view form;
    const std::string_view kind = MarkCaseKind(holder, marks, form);
    ASSERT_FALSE(kind.empty()) << "an expression of no known form: " << sql::ToSql(holder);
    strings += kind == "strings" ? 1 : 0;
    ++forms[std::format("case {}", form)];
    if (clause == "order_by") {
      ++places["order_by"];
      EXPECT_FALSE(grouped) << "an ORDER BY item above an aggregation (SQ13)";
      EXPECT_FALSE(stmt.distinct) << "SELECT DISTINCT orders by its items";
      continue;
    }
    // A select item, the last one, and what reads it: its alias, or its position.
    const sql::SelectItem& item = stmt.items[at];
    EXPECT_EQ(at + 1, stmt.items.size()) << "the last select item";
    EXPECT_TRUE(!item.alias.has_value() || *item.alias == "cm");
    const auto reads = [&](const sql::Expr& e) {
      if (const sql::ColumnRef* c = AsColumn(e)) {
        return c->qualifier.empty() && item.alias.has_value() && c->name == *item.alias;
      }
      const auto* lit = std::get_if<sql::Literal>(&e);
      return lit != nullptr && lit->kind == sql::Literal::Kind::kInteger && !lit->negative &&
             lit->text == std::to_string(at + 1);
    };
    std::vector<std::size_t> readers;
    for (std::size_t n = 0; n < stmt.order_by.size(); ++n) {
      if (reads(stmt.order_by[n].expr)) {
        readers.push_back(n);
      }
    }
    ASSERT_LE(readers.size(), 1U);
    const sql::Expr& reader = readers.empty() ? no_expr : stmt.order_by[readers.front()].expr;
    const bool star = std::ranges::any_of(
        stmt.items, [](const sql::SelectItem& s) { return s.star() != nullptr; });
    if (grouped) {
      ++places["group_by"];
      EXPECT_TRUE(stmt.grouping.empty()) << "a key next to grouping sets";
      ASSERT_FALSE(stmt.group_by.empty()) << "a mark item above an aggregation, no key (SQ13)";
      EXPECT_TRUE(reads(stmt.group_by.back())) << "the last key reads the item";
      (AsColumn(stmt.group_by.back()) != nullptr ? aliases : positions) += 1;
      if (!readers.empty()) {
        ++key_ordered;
        EXPECT_TRUE(std::holds_alternative<sql::Literal>(reader)) << "ordered by its position";
        EXPECT_EQ(readers.front() + 1, stmt.order_by.size()) << "after the keys ORDER BY had";
      }
      continue;
    }
    starred += star ? 1 : 0;
    distinct += stmt.distinct ? 1 : 0;
    if (readers.empty()) {
      ++places["item"];
      continue;
    }
    ++places["ordered_item"];
    EXPECT_EQ(readers.front() + 1, stmt.order_by.size()) << "after the keys ORDER BY had";
    if (AsColumn(reader) != nullptr) {
      ++aliases;
    } else {
      ++positions;
      EXPECT_FALSE(star) << "a position past a star";
    }
  }
  std::string counted;
  for (const auto& [name, n] : places) {
    counted += std::format(" {} {},", name, n);
  }
  for (const auto& [name, n] : forms) {
    counted += std::format(" {} {},", name, n);
  }
  for (const auto& [name, n] : calls) {
    counted += std::format(" {} {},", name, n);
  }
  // Measured: 962 queries of the 2000; places: WHERE 463, an ON 43, an item 94, an ORDER BY item
  // 35, an item ordered by 52, a GROUP BY key 120, an argument in the select list 55, in HAVING 55
  // and in ORDER BY 45; filter forms or 80, two 91, not_and 94, not_or 81, case 160; CASE
  // conditions (items and keys) alone 58, or 64, two 54, not_and 77, not_or 48; calls COUNT 24,
  // COUNT DISTINCT 38, MIN 32, MAX 37, SUM 11 and 13 with ELSE 0; 1169 marks, 496 NOT EXISTS, 230
  // ORs over a NOT EXISTS, 724 beside a join, 235 beside a top-level EXISTS (83 NOT), 296
  // NULL-equal keys, 490 inner comparisons (145 before the key), 423 residuals, 128 string values,
  // 105 aliases, 67 positions, 35 keys ordered too, 29 DISTINCT items, 64 after a star.
  const std::string measured = std::format(
      "marks: {} queries;{} marks {}, NOT EXISTS {}, under OR {}, joined {}, beside {} ({} NOT), "
      "NULL-equal keys {}, inner comparisons {} ({} first), residuals {}, strings {}, aliases {}, "
      "positions {}, keys ordered {}, DISTINCT {}, after a star {}",
      queries, counted, marks.marks, marks.not_exists, marks.not_exists_under_or, joined, beside,
      beside_not, null_equal, filters, filters_first, residuals, strings, aliases, positions,
      key_ordered, distinct, starred);
  SCOPED_TRACE(measured);
  EXPECT_GT(queries, 769);
  EXPECT_GT(places["where"], 370);
  EXPECT_GT(places["on"], 34);
  EXPECT_GT(places["item"], 75);
  EXPECT_GT(places["order_by"], 28);
  EXPECT_GT(places["ordered_item"], 41);
  EXPECT_GT(places["group_by"], 96);
  EXPECT_GT(places["argument_item"], 44);
  EXPECT_GT(places["argument_having"], 44);
  EXPECT_GT(places["argument_order_by"], 36);
  EXPECT_GT(forms["or"], 64);
  EXPECT_GT(forms["two"], 72);
  EXPECT_GT(forms["not_and"], 75);
  EXPECT_GT(forms["not_or"], 64);
  EXPECT_GT(forms["case"], 128);
  EXPECT_GT(forms["case alone"], 46);
  EXPECT_GT(forms["case or"], 51);
  EXPECT_GT(forms["case two"], 43);
  EXPECT_GT(forms["case not_and"], 61);
  EXPECT_GT(forms["case not_or"], 38);
  EXPECT_GT(calls["count"], 19);
  EXPECT_GT(calls["count_distinct"], 30);
  EXPECT_GT(calls["min"], 25);
  EXPECT_GT(calls["max"], 29);
  EXPECT_GT(calls["sum"], 8);
  EXPECT_GT(calls["sum_else"], 10);
  EXPECT_GT(marks.marks, 935);
  EXPECT_GT(marks.not_exists, 396) << "NOT EXISTS";
  EXPECT_GT(marks.not_exists_under_or, 184) << "NOT EXISTS under OR";
  EXPECT_GT(joined, 579) << "a mark beside a join";
  EXPECT_GT(beside, 188) << "a top-level EXISTS beside the mark";
  EXPECT_GT(beside_not, 66) << "a top-level NOT EXISTS beside the mark";
  EXPECT_GT(null_equal, 236) << "IS NOT DISTINCT FROM keys";
  EXPECT_GT(filters, 392) << "an inner column against a literal";
  EXPECT_GT(filters_first, 116) << "... before the key";
  EXPECT_GT(residuals, 338);
  EXPECT_GT(strings, 102) << "CASE values 'y' and 'n'";
  EXPECT_GT(aliases, 84);
  EXPECT_GT(positions, 53);
  EXPECT_GT(key_ordered, 28);
  EXPECT_GT(distinct, 23) << "a SELECT DISTINCT item";
  EXPECT_GT(starred, 51) << "an item after a star";
}

TEST(QueryGenerator, DeclaredJoinFeaturesAppearInSupportedQueries) {
  const std::vector<GenTable> tables = JoinTables();
  for (const FeatureSet& join : {kJoinFeatures, FeatureSet{Feature::kCommaJoin, Feature::kJoinOn},
                                 FeatureSet{Feature::kJoinOn, Feature::kTableAlias},
                                 FeatureSet{Feature::kCommaJoin, Feature::kQualifiedName}}) {
    SCOPED_TRACE(join.Names());
    const FeatureSet base = kSupportedFeatures.Minus(kJoinFeatures);
    const FeatureSet supported = Union(base, join);
    const auto gen = MakeOver(tables, 37, {.supported = supported, .target_percent = 0});
    FeatureSet seen;
    JoinCoverage cov;
    for (uint64_t i = 0; i < 3000; ++i) {
      const auto q = gen.Generate(i);
      EXPECT_TRUE(supported.Contains(q.features))
          << q.sql << "\n  uses " << q.features.Minus(supported).Names();
      seen.Add(q.features);
      if (Joins(q)) {
        CheckJoin(q, tables, cov);
      }
    }
    EXPECT_EQ(seen.Minus(base), join) << "seen: " << seen.Names();
    EXPECT_GT(cov.queries, 300);
  }
}

// An ON condition beyond the keys reads the columns of the items up to its own; with none that a
// literal can meet (no string literals for VARCHAR columns), the ON holds its keys only.
TEST(QueryGenerator, OnConditionsNeedComparableColumnsInScope) {
  GenTable parent{.name = "parent", .path = {}, .rows = 10, .columns = {}};
  parent.columns = {{.name = "p_code", .kind = ValueKind::kVarchar, .samples = {"a"}}};
  GenTable child{.name = "child", .path = {}, .rows = 30, .columns = {}};
  child.columns = {{.name = "c_code", .kind = ValueKind::kVarchar, .samples = {"a"}}};
  child.refs = {GenRef{.columns = {"c_code"},
                       .table = "parent",
                       .ref_columns = {"p_code"},
                       .stats = Stats(30, 10, 3),
                       .ref_stats = Stats(10, 10, 1)}};
  const FeatureSet supported = {Feature::kCountStar, Feature::kCountColumn,
                                Feature::kTableName, Feature::kVarcharColumns,
                                Feature::kJoinOn,    Feature::kWhere};
  const auto gen = MakeOver({parent, child}, 43, {.supported = supported, .target_percent = 0});
  int joins = 0;
  for (uint64_t i = 0; i < 500; ++i) {
    const auto q = gen.Generate(i);
    EXPECT_TRUE(supported.Contains(q.features)) << q.sql;
    EXPECT_FALSE(q.features.Has(Feature::kWhere)) << q.sql;
    joins += Joins(q) ? 1 : 0;
  }
  EXPECT_GT(joins, 100);
}

// An ON condition beyond the keys is one of WHERE's forms (kWhere): joins have them when kWhere is
// supported, and no ON holds more than its keys when it is not.
TEST(QueryGenerator, OnConditionsNeedTheWhereFeature) {
  const std::vector<GenTable> tables = JoinTables();
  for (const bool where : {false, true}) {
    SCOPED_TRACE(where ? "with kWhere" : "without kWhere");
    FeatureSet supported = {Feature::kCountStar, Feature::kTableName, Feature::kIntegerColumns,
                            Feature::kIntegerLiteral, Feature::kJoinOn};
    if (where) {
      supported.Add(Feature::kWhere);
    }
    const auto gen = MakeOver(tables, 41, {.supported = supported, .target_percent = 0});
    JoinCoverage cov;
    for (uint64_t i = 0; i < 1000; ++i) {
      const auto q = gen.Generate(i);
      EXPECT_TRUE(supported.Contains(q.features))
          << q.sql << "\n  uses " << q.features.Minus(supported).Names();
      if (Joins(q)) {
        CheckJoin(q, tables, cov);
      }
    }
    EXPECT_GT(cov.queries, 100);
    EXPECT_EQ(cov.on_condition > 0, where) << cov.on_condition << " ON conditions";
  }
}

// antb1 returns a FLOAT column's values as DOUBLE, DuckDB as FLOAT (divergence D11): a FLOAT
// column is never referenced, and its table gets no SELECT *.
TEST(LoadGenTables, SkipsFloatColumns) {
  const std::filesystem::path dir =
      std::filesystem::path(::testing::TempDir()) / "antb1_query_gen_float";
  std::filesystem::remove_all(dir);
  std::filesystem::create_directories(dir);
  const std::string path = (dir / "t.parquet").string();
  arrow::Int32Builder i;
  arrow::FloatBuilder f;
  arrow::DoubleBuilder d;
  for (int v = 0; v < 3; ++v) {
    ASSERT_TRUE(i.Append(v).ok());
    ASSERT_TRUE(f.Append(0.1F * static_cast<float>(v)).ok());
    ASSERT_TRUE(d.Append(0.5 * v).ok());
  }
  const auto table = arrow::Table::Make(
      arrow::schema({arrow::field("i", arrow::int32()), arrow::field("f", arrow::float32()),
                     arrow::field("d", arrow::float64())}),
      {i.Finish().ValueOrDie(), f.Finish().ValueOrDie(), d.Finish().ValueOrDie()});
  auto out = arrow::io::FileOutputStream::Open(path).ValueOrDie();
  ASSERT_TRUE(parquet::arrow::WriteTable(*table, arrow::default_memory_pool(), out, 3).ok());
  ASSERT_TRUE(out->Close().ok());

  const auto tables = LoadGenTables({TableDef{.name = "t", .files = {path}, .patterns = {path}}});
  ASSERT_TRUE(tables.has_value()) << tables.error();
  ASSERT_EQ(tables->size(), 1U);
  std::vector<std::string> names;
  for (const auto& c : tables->front().columns) {
    names.push_back(c.name);
  }
  EXPECT_EQ(names, (std::vector<std::string>{"i", "d"}));
  EXPECT_TRUE(tables->front().other_columns);
  std::filesystem::remove_all(dir);
}

// A DECIMAL column keeps its precision and scale, and its samples are literals with a digit before
// the point, and its data range the largest magnitude (none when every value is NULL; the largest
// Int128 for the 128-bit minimum, which a file may hold); a DECIMAL beyond 38 digits is skipped
// like a FLOAT.
TEST(LoadGenTables, ReadsDecimalColumns) {
  // 2^127: arrow::Decimal128 keeps its low 128 bits, the 128-bit minimum.
  const std::string int128_min_text = "170141183460469231731687303715884105728";
  const std::filesystem::path dir =
      std::filesystem::path(::testing::TempDir()) / "antb1_query_gen_decimal";
  std::filesystem::remove_all(dir);
  std::filesystem::create_directories(dir);
  const std::string path = (dir / "t.parquet").string();
  arrow::Decimal128Builder small(arrow::decimal128(9, 2));
  arrow::Decimal256Builder wide(arrow::decimal256(40, 0));
  arrow::Decimal128Builder nulls(arrow::decimal128(9, 2));
  arrow::Decimal128Builder minimum(arrow::decimal128(38, 0));
  for (const int64_t v : {5, -1234, 0, 100}) {
    ASSERT_TRUE(small.Append(arrow::Decimal128(v)).ok());
    ASSERT_TRUE(wide.Append(arrow::Decimal256(v)).ok());
    ASSERT_TRUE(nulls.AppendNull().ok());
    ASSERT_TRUE(
        minimum.Append(v == 0 ? arrow::Decimal128(int128_min_text) : arrow::Decimal128(v)).ok());
  }
  const auto table =
      arrow::Table::Make(arrow::schema({arrow::field("p", arrow::decimal128(9, 2)),
                                        arrow::field("w", arrow::decimal256(40, 0)),
                                        arrow::field("n", arrow::decimal128(9, 2)),
                                        arrow::field("m", arrow::decimal128(38, 0))}),
                         {small.Finish().ValueOrDie(), wide.Finish().ValueOrDie(),
                          nulls.Finish().ValueOrDie(), minimum.Finish().ValueOrDie()});
  auto out = arrow::io::FileOutputStream::Open(path).ValueOrDie();
  ASSERT_TRUE(parquet::arrow::WriteTable(*table, arrow::default_memory_pool(), out, 4).ok());
  ASSERT_TRUE(out->Close().ok());

  const auto tables = LoadGenTables({TableDef{.name = "t", .files = {path}, .patterns = {path}}});
  ASSERT_TRUE(tables.has_value()) << tables.error();
  ASSERT_EQ(tables->front().columns.size(), 3U);
  const GenColumn& p = tables->front().columns.front();
  EXPECT_EQ(p.kind, ValueKind::kDecimal);
  EXPECT_EQ(p.precision, 9);
  EXPECT_EQ(p.scale, 2);
  EXPECT_EQ(p.samples, (std::vector<std::string>{"0.05", "-12.34", "0.00", "1.00"}));
  EXPECT_EQ(p.abs_max, std::optional<Int128>(1234));
  EXPECT_EQ(tables->front().columns[1].name, "n");
  EXPECT_FALSE(tables->front().columns[1].abs_max.has_value());
  EXPECT_EQ(tables->front().columns[2].name, "m");
  EXPECT_EQ(tables->front().columns[2].abs_max, std::optional<Int128>(kInt128Max));
  EXPECT_TRUE(tables->front().other_columns);
  std::filesystem::remove_all(dir);
}

// JoinRowBound is a true upper bound: against the rows of inner joins of seeded small multisets of
// keys (NULL keys never match), symmetric, often exact, and saturating instead of wrapping.
TEST(JoinRowBound, BoundsTheJoinsOfSmallKeyMultisets) {
  uint64_t state = 0x5EED;
  const auto next = [&state] {
    state = (state * 6364136223846793005ULL) + 1442695040888963407ULL;
    return state >> 33U;
  };
  int exact = 0;
  for (int trial = 0; trial < 2000; ++trial) {
    const uint64_t domain = 1 + (next() % 8);
    std::array<std::vector<std::optional<uint64_t>>, 2> sides;
    for (auto& side : sides) {
      for (uint64_t n = next() % 25; n > 0; --n) {
        side.push_back(next() % 5 == 0 ? std::nullopt : std::optional(next() % domain));
      }
    }
    std::array<GenKeyStats, 2> stats;
    std::array<std::vector<int64_t>, 2> counts;
    for (std::size_t s = 0; s < 2; ++s) {
      counts[s].assign(domain, 0);
      for (const auto& key : sides[s]) {
        if (key.has_value()) {
          ++counts[s][*key];
          ++stats[s].non_null;
        }
      }
      for (const int64_t n : counts[s]) {
        stats[s].distinct += n > 0 ? 1 : 0;
        stats[s].max_multiplicity = std::max(stats[s].max_multiplicity, n);
      }
    }
    int64_t rows = 0;
    for (uint64_t key = 0; key < domain; ++key) {
      rows += counts[0][key] * counts[1][key];
    }
    const int64_t bound = JoinRowBound(stats[0], stats[1]);
    EXPECT_GE(bound, rows) << trial;
    EXPECT_EQ(bound, JoinRowBound(stats[1], stats[0])) << trial;
    exact += bound == rows ? 1 : 0;
  }
  EXPECT_GT(exact, 200);
  constexpr int64_t kMax = std::numeric_limits<int64_t>::max();
  EXPECT_EQ(JoinRowBound(Stats(kMax, kMax, kMax), Stats(kMax, kMax, kMax)), kMax);
  // The three-way product (2^100) overflows alone: the other two decide, never a wrapped value.
  constexpr int64_t kTwoTo30 = 1'073'741'824;
  const GenKeyStats wide = Stats(10, kTwoTo30 * 1024, kTwoTo30);
  EXPECT_EQ(JoinRowBound(wide, wide), 10 * kTwoTo30);
  EXPECT_EQ(JoinRowBound(Stats(3000, 40, 75), Stats(0, 0, 0)), 0) << "an empty side";
}

// LeftJoinRowBound is a true upper bound of a LEFT JOIN's rows, the padded ones included: against
// the rows of left joins of seeded small multisets of keys (a left row with no match is padded,
// and a NULL key never matches), asymmetric, often exact, and saturating instead of wrapping.
TEST(LeftJoinRowBound, BoundsThePaddedRowsOfSmallKeyMultisets) {
  uint64_t state = 0x1EF7;
  const auto next = [&state] {
    state = (state * 6364136223846793005ULL) + 1442695040888963407ULL;
    return state >> 33U;
  };
  int exact = 0;
  int pads = 0;        // trials whose left join has more rows than its inner join
  int asymmetric = 0;  // trials whose two orientations have different bounds
  int full_exact = 0;  // trials whose FULL JOIN bound is its rows
  for (int trial = 0; trial < 2000; ++trial) {
    const uint64_t domain = 1 + (next() % 8);
    std::array<std::vector<std::optional<uint64_t>>, 2> sides;
    for (auto& side : sides) {
      for (uint64_t n = next() % 25; n > 0; --n) {
        side.push_back(next() % 5 == 0 ? std::nullopt : std::optional(next() % domain));
      }
    }
    std::array<GenKeyStats, 2> stats;
    std::array<std::vector<int64_t>, 2> counts;
    for (std::size_t s = 0; s < 2; ++s) {
      counts[s].assign(domain, 0);
      for (const auto& key : sides[s]) {
        if (key.has_value()) {
          ++counts[s][*key];
          ++stats[s].non_null;
        }
      }
      for (const int64_t n : counts[s]) {
        stats[s].distinct += n > 0 ? 1 : 0;
        stats[s].max_multiplicity = std::max(stats[s].max_multiplicity, n);
      }
    }
    int64_t inner = 0;
    for (uint64_t key = 0; key < domain; ++key) {
      inner += counts[0][key] * counts[1][key];
    }
    // The rows of `sides[0] LEFT JOIN sides[1]`, padding included.
    int64_t rows = 0;
    for (const auto& key : sides[0]) {
      rows += std::max<int64_t>(1, key.has_value() ? counts[1][*key] : 0);
    }
    const int64_t matched = JoinRowBound(stats[0], stats[1]);
    const int64_t bound =
        LeftJoinRowBound(matched, std::ssize(sides[0]), stats[1].max_multiplicity);
    EXPECT_GE(bound, rows) << trial;
    // `sides[0] FULL JOIN sides[1]` adds a padded row per right row that no left row matches.
    int64_t full_rows = rows;
    for (const auto& key : sides[1]) {
      full_rows += key.has_value() && counts[0][*key] > 0 ? 0 : 1;
    }
    const int64_t full_bound = FullJoinRowBound(matched, std::ssize(sides[0]),
                                                stats[1].max_multiplicity, std::ssize(sides[1]));
    EXPECT_GE(full_bound, full_rows) << trial;
    full_exact += full_bound == full_rows ? 1 : 0;
    EXPECT_GE(bound, inner) << trial << ": a left join has at least its inner join's rows";
    exact += bound == rows ? 1 : 0;
    pads += rows > inner ? 1 : 0;
    asymmetric +=
        bound != LeftJoinRowBound(matched, std::ssize(sides[1]), stats[0].max_multiplicity) ? 1 : 0;
  }
  EXPECT_GT(exact, 200);
  EXPECT_GT(pads, 1000) << "the trials would not exercise the padding";
  EXPECT_GT(asymmetric, 1000) << "the left input must decide the bound";
  EXPECT_GT(full_exact, 50) << "a FULL JOIN bound is often exact too";
  // The padding alone, with no matching row at all: every left row still yields one.
  EXPECT_EQ(LeftJoinRowBound(0, 3000, 0), 3000) << "an empty right side pads every left row";
  EXPECT_EQ(LeftJoinRowBound(35, 40, 75), 75) << "40 left rows, each meeting at most 75";
  EXPECT_EQ(LeftJoinRowBound(35, 3000, 1), 3000) << "the same join the other way round";
  constexpr int64_t kMax = std::numeric_limits<int64_t>::max();
  EXPECT_EQ(LeftJoinRowBound(kMax, kMax, kMax), kMax);
  EXPECT_EQ(LeftJoinRowBound(0, kMax, 0), kMax) << "the sum saturates too";
  EXPECT_EQ(FullJoinRowBound(0, 3000, 0, 40), 3040) << "an empty match pads both sides' rows";
  EXPECT_EQ(FullJoinRowBound(kMax, kMax, kMax, kMax), kMax);
}

// Arrays with NULLs for the Parquet files of the key statistics test.
std::shared_ptr<arrow::Array> Int64s(const std::vector<std::optional<int64_t>>& values) {
  arrow::Int64Builder b;
  for (const auto& v : values) {
    EXPECT_TRUE((v.has_value() ? b.Append(*v) : b.AppendNull()).ok());
  }
  return b.Finish().ValueOrDie();
}

std::shared_ptr<arrow::Array> Int32s(const std::vector<std::optional<int32_t>>& values) {
  arrow::Int32Builder b;
  for (const auto& v : values) {
    EXPECT_TRUE((v.has_value() ? b.Append(*v) : b.AppendNull()).ok());
  }
  return b.Finish().ValueOrDie();
}

std::shared_ptr<arrow::Array> UInt16s(const std::vector<uint16_t>& values) {
  arrow::UInt16Builder b;
  for (const uint16_t v : values) {
    EXPECT_TRUE(b.Append(v).ok());
  }
  return b.Finish().ValueOrDie();
}

std::shared_ptr<arrow::Array> Strings(const std::vector<std::optional<std::string>>& values) {
  arrow::StringBuilder b;
  for (const auto& v : values) {
    EXPECT_TRUE((v.has_value() ? b.Append(*v) : b.AppendNull()).ok());
  }
  return b.Finish().ValueOrDie();
}

std::shared_ptr<arrow::Array> Decimals(const std::vector<std::optional<int64_t>>& unscaled) {
  arrow::Decimal128Builder b(arrow::decimal128(9, 2));
  for (const auto& v : unscaled) {
    EXPECT_TRUE((v.has_value() ? b.Append(arrow::Decimal128(*v)) : b.AppendNull()).ok());
  }
  return b.Finish().ValueOrDie();
}

std::shared_ptr<arrow::Array> Dates(const std::vector<std::optional<int32_t>>& days) {
  arrow::Date32Builder b;
  for (const auto& v : days) {
    EXPECT_TRUE((v.has_value() ? b.Append(*v) : b.AppendNull()).ok());
  }
  return b.Finish().ValueOrDie();
}

std::shared_ptr<arrow::Array> Floats(std::size_t n) {
  arrow::FloatBuilder b;
  for (std::size_t i = 0; i < n; ++i) {
    EXPECT_TRUE(b.Append(0.5F).ok());
  }
  return b.Finish().ValueOrDie();
}

std::shared_ptr<arrow::Array> Doubles(std::size_t n) {
  arrow::DoubleBuilder b;
  for (std::size_t i = 0; i < n; ++i) {
    EXPECT_TRUE(b.Append(0.25).ok());
  }
  return b.Finish().ValueOrDie();
}

void WriteParquet(const std::shared_ptr<arrow::Table>& table, const std::string& path,
                  int64_t group_rows) {
  auto out = arrow::io::FileOutputStream::Open(path).ValueOrDie();
  ASSERT_TRUE(
      parquet::arrow::WriteTable(*table, arrow::default_memory_pool(), out, group_rows).ok());
  ASSERT_TRUE(out->Close().ok());
}

// A child table in two files references a parent (two row groups) and an empty table: the key
// statistics count over every file, without NULL keys (a key of two columns with one NULL part
// neither), with the case and trailing spaces of strings and DECIMAL keys by value. Ref columns
// and tables resolve ASCII case-insensitively; refs on a FLOAT, a DOUBLE or a column typed through
// clickbench, and to a table the call does not load, are dropped; an unknown column is an error.
TEST(LoadGenTables, ComputesKeyStatisticsOfRefs) {
  const std::filesystem::path dir =
      std::filesystem::path(::testing::TempDir()) / "antb1_query_gen_refs";
  std::filesystem::remove_all(dir);
  std::filesystem::create_directories(dir);
  const auto file = [&dir](std::string_view name) { return (dir / name).string(); };
  const auto parent_schema = arrow::schema(
      {arrow::field("id", arrow::int64()), arrow::field("Code", arrow::utf8()),
       arrow::field("dec", arrow::decimal128(9, 2)), arrow::field("day", arrow::date32()),
       arrow::field("f", arrow::float32()), arrow::field("d", arrow::float64())});
  WriteParquet(
      arrow::Table::Make(parent_schema, {Int64s({1, 2, 2, 3, std::nullopt, 5}),
                                         Strings({"a", "A", "a ", "a", "b", std::nullopt}),
                                         Decimals({150, 150, 200, std::nullopt, 325, 325}),
                                         Dates({10, 10, 11, 10, 11, 11}), Floats(6), Doubles(6)}),
      file("parent.parquet"), 3);
  const auto child_schema = arrow::schema(
      {arrow::field("k", arrow::int32()), arrow::field("s", arrow::utf8()),
       arrow::field("m", arrow::decimal128(9, 2)), arrow::field("day", arrow::date32()),
       arrow::field("x", arrow::float32()), arrow::field("y", arrow::float64()),
       arrow::field("EventDate", arrow::uint16())});
  WriteParquet(
      arrow::Table::Make(child_schema,
                         {Int32s({1, 1, 2, std::nullopt}), Strings({"a", "A", "a ", std::nullopt}),
                          Decimals({150, 150, std::nullopt, 325}), Dates({10, 11, 10, 10}),
                          Floats(4), Doubles(4), UInt16s({1, 2, 3, 4})}),
      file("child-0.parquet"), 4);
  WriteParquet(
      arrow::Table::Make(child_schema, {Int32s({2, 2, 7}), Strings({"a", "zz", std::nullopt}),
                                        Decimals({200, 325, 999}), Dates({10, std::nullopt, 11}),
                                        Floats(3), Doubles(3), UInt16s({5, 6, 7})}),
      file("child-1.parquet"), 3);
  WriteParquet(arrow::Table::Make(arrow::schema({arrow::field("e", arrow::int64())}), {Int64s({})}),
               file("empty.parquet"), 1);

  const auto ref = [](std::vector<std::string> columns, std::string table,
                      std::vector<std::string> ref_columns) {
    return ForeignKey{.columns = std::move(columns),
                      .table = std::move(table),
                      .ref_columns = std::move(ref_columns)};
  };
  const TableDef parent{
      .name = "parent", .files = {file("parent.parquet")}, .patterns = {file("parent.parquet")}};
  TableDef child{.name = "child",
                 .files = {file("child-0.parquet"), file("child-1.parquet")},
                 .patterns = {file("child-*.parquet")},
                 .clickbench = true};
  child.refs = {
      ref({"k"}, "parent", {"id"}),
      ref({"K", "DAY"}, "PARENT", {"ID", "Day"}),
      ref({"s"}, "parent", {"code"}),
      ref({"m"}, "parent", {"dec"}),
      ref({"x"}, "parent", {"id"}),           // FLOAT: never referenced (D11)
      ref({"y"}, "parent", {"d"}),            // DOUBLE: no DOUBLE keys
      ref({"EventDate"}, "parent", {"day"}),  // DATE only through clickbench (D2)
      ref({"k"}, "ghost", {"id"}),            // not loaded
      ref({"k"}, "empty", {"e"}),
  };
  const TableDef empty{
      .name = "empty", .files = {file("empty.parquet")}, .patterns = {file("empty.parquet")}};
  const auto tables = LoadGenTables({parent, child, empty});
  ASSERT_TRUE(tables.has_value()) << tables.error();
  ASSERT_EQ(tables->size(), 3U);
  EXPECT_TRUE((*tables)[0].refs.empty());
  EXPECT_TRUE((*tables)[2].refs.empty());
  const std::vector<GenRef>& refs = (*tables)[1].refs;
  ASSERT_EQ(refs.size(), 5U);
  const auto expect = [&](std::size_t i, const std::vector<std::string>& columns,
                          std::string_view table, GenKeyStats stats, GenKeyStats ref_stats) {
    SCOPED_TRACE(i);
    EXPECT_EQ(refs[i].columns, columns);
    EXPECT_EQ(refs[i].table, table);
    EXPECT_EQ(refs[i].stats, stats) << refs[i].stats.non_null << " " << refs[i].stats.distinct
                                    << " " << refs[i].stats.max_multiplicity;
    EXPECT_EQ(refs[i].ref_stats, ref_stats)
        << refs[i].ref_stats.non_null << " " << refs[i].ref_stats.distinct << " "
        << refs[i].ref_stats.max_multiplicity;
  };
  expect(0, {"k"}, "parent", Stats(6, 3, 3), Stats(5, 4, 2));
  expect(1, {"K", "DAY"}, "parent", Stats(5, 4, 2), Stats(5, 5, 1));
  expect(2, {"s"}, "parent", Stats(5, 4, 2), Stats(5, 4, 2));
  expect(3, {"m"}, "parent", Stats(6, 4, 2), Stats(5, 3, 2));
  expect(4, {"k"}, "empty", Stats(6, 3, 3), Stats(0, 0, 0));
  EXPECT_EQ(refs[2].ref_columns, std::vector<std::string>{"code"});

  for (const auto& [columns, ref_columns] :
       {std::pair<std::string, std::string>{"nope", "id"}, {"k", "nope"}}) {
    child.refs = {ref({columns}, "parent", {ref_columns})};
    const auto broken = LoadGenTables({parent, child});
    ASSERT_FALSE(broken.has_value());
    EXPECT_NE(broken.error().find("ref column 'nope'"), std::string::npos) << broken.error();
  }
  std::filesystem::remove_all(dir);
}

}  // namespace
}  // namespace antb1::slt
