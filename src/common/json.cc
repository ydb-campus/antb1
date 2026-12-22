#include "antb1/common/json.h"

#include <cstddef>
#include <cstdint>
#include <format>
#include <string>
#include <string_view>
#include <utility>
#include <variant>

#include "antb1/common/check.h"
#include "antb1/common/utf8.h"

namespace antb1 {
namespace {

// An ill-formed sequence is escaped one byte at a time. The following bytes either
// start a well-formed sequence or are escaped in turn.
void AppendEscaped(std::string& out, std::string_view s) {
  std::size_t i = 0;
  while (i < s.size()) {
    const unsigned c = static_cast<unsigned char>(s[i]);
    if (c == '"' || c == '\\') {
      out += '\\';
      out += static_cast<char>(c);
      ++i;
    } else if (c < 0x20U) {
      out += std::format("\\u{:04x}", c);
      ++i;
    } else if (c < 0x80U) {
      out += static_cast<char>(c);
      ++i;
    } else if (const std::size_t len = Utf8SequenceLength(s, i); len != 0) {
      out.append(s.substr(i, len));
      i += len;
    } else {
      out += std::format("\\\\x{:02x}", c);
      ++i;
    }
  }
}

void AppendQuoted(std::string& out, std::string_view s) {
  out += '"';
  AppendEscaped(out, s);
  out += '"';
}

template <class T>
const T& Checked(const auto& value) {
  const auto* result = std::get_if<T>(&value);
  ANTB1_CHECK(result != nullptr);
  return *result;
}

}  // namespace

std::string JsonEscape(std::string_view s) {
  std::string out;
  AppendEscaped(out, s);
  return out;
}

Json::Json(Object value) : value_(std::move(value)) {}
Json::Json(Array value) : value_(std::move(value)) {}
Json::Json(std::string value) : value_(std::move(value)) {}
Json::Json(std::string_view value) : value_(std::in_place_type<std::string>, value) {}
Json::Json(const char* value) {
  ANTB1_CHECK(value != nullptr);
  value_.emplace<std::string>(value);
}
Json::Json(std::int64_t value) : value_(value) {}
Json::Json(int value) : Json(std::int64_t{value}) {}
Json::Json(bool value) : value_(value) {}

const Json* Json::find(std::string_view key) const {
  for (const auto& [name, value] : items()) {
    if (name == key) {
      return &value;
    }
  }
  return nullptr;
}

const Json& Json::at(std::string_view key) const {
  const auto* result = find(key);
  ANTB1_CHECK(result != nullptr);
  return *result;
}

const Json::Object& Json::items() const { return Checked<Object>(value_); }
const Json::Array& Json::array() const { return Checked<Array>(value_); }
const std::string& Json::text() const { return Checked<std::string>(value_); }
std::int64_t Json::integer() const { return Checked<std::int64_t>(value_); }
bool Json::boolean() const { return Checked<bool>(value_); }
bool Json::is_null() const { return std::holds_alternative<std::monostate>(value_); }

void Json::AppendTo(std::string& out) const {
  if (is_null()) {
    out += "null";
  } else if (const auto* flag = std::get_if<bool>(&value_)) {
    out += *flag ? "true" : "false";
  } else if (const auto* number = std::get_if<std::int64_t>(&value_)) {
    out += std::to_string(*number);
  } else if (const auto* str = std::get_if<std::string>(&value_)) {
    AppendQuoted(out, *str);
  } else if (const auto* elements = std::get_if<Array>(&value_)) {
    out += '[';
    bool first = true;
    for (const auto& value : *elements) {
      if (!first) {
        out += ',';
      }
      first = false;
      value.AppendTo(out);
    }
    out += ']';
  } else {
    out += '{';
    bool first = true;
    for (const auto& [name, value] : items()) {
      if (!first) {
        out += ',';
      }
      first = false;
      AppendQuoted(out, name);
      out += ':';
      value.AppendTo(out);
    }
    out += '}';
  }
}

std::string Json::Dump() const {
  std::string out;
  AppendTo(out);
  return out;
}

}  // namespace antb1
