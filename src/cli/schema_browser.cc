#include <algorithm>
#include <utility>

#include "antb1/common/narrow.h"

#include "workspace.h"

namespace antb1::cli::tui {
namespace {
std::string Identifier(std::string_view name) {
  // Always quote, including reserved words and dots that belong to a single name.
  std::string sql = "\"";
  for (char c : name) {
    if (c == '"') {
      sql += '"';
    }
    sql += c;
  }
  sql += '"';
  return sql;
}

}  // namespace

void SchemaBrowser::Add(std::string name, std::vector<Column> columns) {
  selected_ = rows_.size();
  tables_.push_back({.name = std::move(name), .columns = std::move(columns), .expanded = true});
  AppendRows(tables_.size() - 1);
}

void SchemaBrowser::AppendRows(std::size_t i) {
  rows_.push_back({.table = i});
  if (tables_[i].expanded) {
    for (std::size_t j = 0; j < tables_[i].columns.size(); ++j) {
      rows_.push_back({.table = i, .column = j});
    }
  }
}

std::optional<std::string> SchemaBrowser::Handle(Key key) {
  if (rows_.empty()) {
    return {};
  }
  const auto row = rows_[selected_];
  auto& table = tables_[row.table];
  switch (key) {
    case Key::kUp:
      if (selected_ > 0) {
        --selected_;
      }
      break;
    case Key::kDown:
      selected_ = std::min(selected_ + 1, rows_.size() - 1);
      break;
    case Key::kHome:
      selected_ = 0;
      break;
    case Key::kEnd:
      selected_ = rows_.size() - 1;
      break;
    case Key::kRight:
    case Key::kLeft:
      if (!row.column) {
        table.expanded = key == Key::kRight;
        rows_.resize(selected_);
        for (auto i = row.table; i < tables_.size(); ++i) {
          AppendRows(i);
        }
      } else if (key == Key::kLeft) {
        selected_ -= *row.column + 1;
      }
      break;
    case Key::kEnter:
      return Identifier(row.column ? table.columns[*row.column].name : table.name);
    default:
      break;
  }
  return {};
}

bool SchemaBrowser::Click(int row) {
  if (row < 2 || top_ + Narrow<std::size_t>(row - 2) >= rows_.size()) {
    return false;
  }
  selected_ = top_ + Narrow<std::size_t>(row - 2);
  const auto selected = rows_[selected_];
  if (selected.column) {
    return true;
  }
  Handle(tables_[selected.table].expanded ? Key::kLeft : Key::kRight);
  return false;
}

void SchemaBrowser::Scroll(Key direction, int height) {
  ScrollList(direction, rows_.size(), Narrow<std::size_t>(height), top_, selected_);
}

void SchemaBrowser::Draw(Frame& frame, Size area, bool focused) {
  if (rows_.empty()) {
    frame.Put({.row = 3, .column = 1}, "No tables", Style::kMuted);
    frame.Put({.row = 4, .column = 1}, "F3 Add table", Style::kAccent);
    return;
  }
  const auto height = Narrow<std::size_t>(area.rows);
  top_ = std::min(top_, selected_);
  if (selected_ - top_ >= height) {
    top_ = selected_ + 1 - height;
  }
  for (auto i = top_; i < rows_.size() && i - top_ < height; ++i) {
    const auto& row = rows_[i];
    const auto& table = tables_[row.table];
    const int y = 2 + Narrow<int>(i - top_);
    const bool active = focused && i == selected_;
    const auto style = active ? Style::kFocus : Style::kPlain;
    if (!row.column) {
      const auto label = (table.expanded ? "- " : "+ ") + table.name;
      frame.Put({.row = y, .column = 0}, Fit(label, area.columns).text,
                active ? Style::kFocus : Style::kAccent);
      continue;
    }
    const auto& field = table.columns[*row.column];
    // Give long types any space left over by short names, and vice versa.
    const int available = area.columns - 3;
    const auto reserved = Clip(field.name, available / 2);
    const auto type = Fit(field.type, available - reserved.columns);
    frame.Put({.row = y, .column = 2}, Fit(field.name, available - type.columns).text, style);
    frame.Put({.row = y, .column = area.columns - type.columns}, type.text, Style::kMuted);
  }
}
}  // namespace antb1::cli::tui
