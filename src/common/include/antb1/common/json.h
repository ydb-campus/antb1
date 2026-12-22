#pragma once

#include <cstddef>
#include <cstdint>
#include <string>
#include <string_view>
#include <utility>
#include <variant>
#include <vector>

namespace antb1 {

// Escape a JSON string without the surrounding quotes. Each invalid UTF-8 byte is
// represented as the literal text \xHH after decoding the JSON.
std::string JsonEscape(std::string_view s);

// Owning values for building plans. Objects retain their field order in the output.
class Json {
 public:
  using Object = std::vector<std::pair<std::string, Json>>;
  using Array = std::vector<Json>;

  Json() = default;  // null
  Json(std::nullptr_t) = delete;
  explicit(false) Json(Object value);
  explicit(false) Json(Array value);
  explicit(false) Json(std::string value);
  explicit(false) Json(std::string_view value);
  explicit(false) Json(const char* value);
  explicit(false) Json(std::int64_t value);
  explicit(false) Json(int value);
  explicit(false) Json(bool value);

  // Accessors require the expected type. For optional object fields, find returns
  // nullptr on a miss, while at requires a present field.
  const Json* find(std::string_view key) const;
  const Json& at(std::string_view key) const;
  const Object& items() const;
  const Array& array() const;
  const std::string& text() const;
  std::int64_t integer() const;
  bool boolean() const;
  bool is_null() const;

  std::string Dump() const;

 private:
  void AppendTo(std::string& out) const;
  std::variant<std::monostate, Object, Array, std::string, std::int64_t, bool> value_;
};

}  // namespace antb1
