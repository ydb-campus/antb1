#pragma once

#include <functional>
#include <map>
#include <memory>
#include <string>
#include <string_view>

#include <arrow/result.h>
#include <arrow/status.h>

#include "antb1/plan/table.h"

namespace antb1::plan {

// Opens a table for `FROM 'path'` references (installed by the engine; io implements it).
using PathOpener = std::function<arrow::Result<std::shared_ptr<Table>>(const std::string& path)>;
using TableLookup = std::function<std::shared_ptr<Table>(std::string_view name)>;

// Named tables. Names are matched ASCII case-insensitively (DuckDB semantics).
class Catalog {
 public:
  // A statement can supply a fallback lookup for names without a local registration.
  explicit Catalog(PathOpener opener = {}, TableLookup lookup = {})
      : opener_(std::move(opener)), lookup_(std::move(lookup)) {}

  arrow::Status Register(const std::string& name, const std::shared_ptr<Table>& table);
  // nullptr if not found.
  [[nodiscard]] std::shared_ptr<Table> Find(std::string_view name) const;
  arrow::Result<std::shared_ptr<Table>> OpenPath(const std::string& path) const;
  [[nodiscard]] bool has_path_opener() const { return static_cast<bool>(opener_); }

 private:
  std::map<std::string, std::pair<std::string, std::shared_ptr<Table>>>
      tables_;  // lower -> (name, table)
  PathOpener opener_;
  TableLookup lookup_;
};

std::string AsciiLower(std::string_view text);

// Whether `name` can be written unquoted as far as its characters go: [A-Za-z_][A-Za-z0-9_]*.
bool IsPlainIdentifier(std::string_view name);

}  // namespace antb1::plan
