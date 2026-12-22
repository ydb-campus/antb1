#include "antb1/common/json.h"

#include <cstddef>
#include <cstdint>
#include <limits>
#include <string>
#include <string_view>
#include <type_traits>

#include <gtest/gtest.h>

namespace antb1 {
namespace {

static_assert(!std::is_constructible_v<Json, std::nullptr_t>);

TEST(JsonTest, OwnsNestedValuesAndKeepsFieldOrder) {
  std::string source = "scan";
  const Json plan = Json::Object{
      {"name", std::string_view(source)},
      {"children", Json::Array{Json::Object{{"name", std::string("input")}}, Json::Object{}}},
      {"columns", Json::Array{}},
      {"rows", Json{}},
  };
  source.front() = 'x';
  EXPECT_EQ(plan.Dump(),
            R"({"name":"scan","children":[{"name":"input"},{}],"columns":[],"rows":null})");
  EXPECT_EQ(plan.items().front().first, "name");
  EXPECT_EQ(plan.at("name").text(), "scan");
  EXPECT_EQ(plan.at("children").array().front().at("name").text(), "input");
  EXPECT_TRUE(plan.at("columns").array().empty());
  EXPECT_EQ(plan.find("rows"), &plan.at("rows"));
  EXPECT_TRUE(plan.at("rows").is_null());
  EXPECT_EQ(plan.find("missing"), nullptr);
}

TEST(JsonTest, KeepsStringsBooleansAndSignedIntegersDistinct) {
  constexpr auto kMin = std::numeric_limits<std::int64_t>::min();
  constexpr auto kMax = std::numeric_limits<std::int64_t>::max();
  const Json values = Json::Array{"false", false, true, 0, kMin, kMax};
  EXPECT_EQ(values.Dump(), R"(["false",false,true,0,-9223372036854775808,9223372036854775807])");
  const auto& array = values.array();
  EXPECT_EQ(array.at(0).text(), "false");
  EXPECT_FALSE(array.at(1).boolean());
  EXPECT_TRUE(array.at(2).boolean());
  EXPECT_EQ(array.at(3).integer(), 0);
  EXPECT_EQ(array.at(4).integer(), kMin);
  EXPECT_EQ(array.at(5).integer(), kMax);
}

TEST(JsonTest, EscapesKeysAndStringValuesWithoutLosingInvalidBytes) {
  using namespace std::string_view_literals;
  const auto bytes = "a\0\n\t\"\\\xed\xa0\x80\xe2€\xf0\x9f"sv;
  EXPECT_EQ(JsonEscape(bytes), R"(a\u0000\u000a\u0009\"\\\\xed\\xa0\\x80\\xe2€\\xf0\\x9f)");
  const Json object = Json::Object{{"\"\xff", bytes}};
  EXPECT_EQ(object.Dump(),
            R"({"\"\\xff":"a\u0000\u000a\u0009\"\\\\xed\\xa0\\x80\\xe2€\\xf0\\x9f"})");
  EXPECT_EQ(object.at("\"\xff").text(), bytes);
}

TEST(JsonDeathTest, MissingRequiredFieldsAndWrongTypesAreProgrammingErrors) {
  const Json object = Json::Object{};
  EXPECT_DEATH(object.at("missing"), "check failed");
  EXPECT_DEATH(object.text(), "check failed");
  EXPECT_DEATH(Json{}.find("missing"), "check failed");
}

}  // namespace
}  // namespace antb1
