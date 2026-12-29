#include "antb1/exec/table_scan.h"

#include <algorithm>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <memory>
#include <mutex>
#include <optional>
#include <string_view>
#include <utility>
#include <vector>

#include <arrow/api.h>

#include "antb1/common/narrow.h"
#include "antb1/exec/key_filter.h"
#include "antb1/exec/memory_budget.h"
#include "antb1/exec/profile.h"
#include "antb1/exec/scan_filter.h"
#include "antb1/plan/logical_plan.h"
#include "antb1/plan/sampled_scan_filter.h"
#include "antb1/plan/table.h"

#include "materialized_table.h"

namespace antb1::exec {

namespace {

std::shared_ptr<arrow::Schema> FieldsOf(const plan::Table& table, const std::vector<int>& fields,
                                        const std::optional<LateScan>& late) {
  const arrow::Schema& schema = *table.schema();
  arrow::FieldVector out;
  out.reserve(fields.size());
  for (std::size_t i = 0; i < fields.size(); ++i) {
    const int f = fields[i];
    // An index outside the schema makes Open fail (plan::Table::Scan validates the request).
    std::shared_ptr<arrow::Field> field =
        f >= 0 && f < schema.num_fields() ? schema.field(f) : arrow::field("?", arrow::null());
    if (late.has_value() && i < late->late.size() && late->late[i]) {
      field = std::cmp_equal(late->row_id, i) ? arrow::field("row_id", arrow::int64(), false)
                                              : arrow::field(field->name(), arrow::null());
    }
    out.push_back(std::move(field));
  }
  return arrow::schema(std::move(out));
}

// An exact filter from a later join runs before the ordinary Bloom filter. A direct bitmap
// needs no expansion to a list of constants, even above the key publication limit.
arrow::Result<std::shared_ptr<const plan::ScanFilter>> MakeExactScanFilter(
    const std::shared_ptr<const KeyFilter>& keys, int column, const arrow::Schema& schema,
    arrow::MemoryPool* pool, const std::shared_ptr<std::atomic<int64_t>>& dropped) {
  if (!keys->has_exact_keys()) {
    return MakeKeyScanFilter(keys, column, dropped);
  }
  ARROW_ASSIGN_OR_RAISE(const auto type, plan::FromArrow(*schema.field(column)->type()));
  plan::Predicate membership{.kind = plan::Predicate::Kind::kIn,
                             .column = plan::BoundColumn{.index = column, .type = type}};
  for (const Int128 key : keys->published_keys()) {
    membership.values.push_back(plan::Constant{.type = type, .value = key});
  }
  return MakeScanFilter({std::move(membership)}, schema, pool, nullptr, dropped);
}

// A sparse build can still cover the whole probe. Sample the first keys of each part.
struct KeySample {
  static constexpr int64_t kRows = 128;
  int64_t part;
  int field;
  std::shared_ptr<const KeyFilter> filter;
  ProfileNode* profile;

  bool Decide(bool use, std::string_view reason, int64_t count = 0, int64_t misses = 0) const {
    if (use && profile != nullptr) {
      profile->Max("key_filter", MetricUnit::kCount, 1);
      // Only a filter that actually ran should report a zero drop count.
      profile->Add("key_dropped", MetricUnit::kCount, 0);
    }
    if (profile != nullptr && profile->choices() != nullptr) {
      TraceChoice(profile, "runtime", "scan_sample",
                  use ? plan::TraceOutcome::kApplied : plan::TraceOutcome::kRejected, reason,
                  {{"part", part},
                   {"field", field},
                   {"sampled", count},
                   {"rejected", misses},
                   {"min_rejected", (count / 2) + 1}});
    }
    return use;
  }

  bool Rejects(const arrow::Array& keys) const {
    const auto rejected = [&]<typename Array>(const Array& values) {
      const int64_t count = std::min(values.length(), kRows);
      int64_t misses = 0;
      for (int64_t i = 0; i < count; ++i) {
        if (values.IsNull(i) || !filter->ContainsExact(values.Value(i))) {
          ++misses;
        }
      }
      const bool use = misses > count / 2;
      return Decide(use, use ? "selective" : "low_rejection", count, misses);
    };
    if (keys.type_id() == arrow::Type::INT32) {
      return rejected(static_cast<const arrow::Int32Array&>(keys));
    }
    if (keys.type_id() == arrow::Type::INT64) {
      return rejected(static_cast<const arrow::Int64Array&>(keys));
    }
    return Decide(false, "unsupported_type");
  }

  // Only open a separate reader when the sample decides whether to use the filtered decoder.
  bool Read(const plan::Table& table, const ExecContext& ctx) const {
    auto sample = table.ScanPart(part, {field}, kRows, ctx.pool, ctx.scans);
    if (!sample.ok()) {
      return Decide(false, "scan_error");
    }
    std::shared_ptr<arrow::RecordBatch> batch;
    if (!(*sample)->ReadNext(&batch).ok() || batch == nullptr || batch->num_rows() == 0) {
      return Decide(false, "no_sample");
    }
    return Rejects(*batch->column(0));
  }
};

// Another predicate already requires filtered decoding. Reuse its reader's first key batch
// instead of opening the part twice. Each part gets its own filter and one decision.
class SampledKeyScanFilter final : public plan::SampledScanFilter {
 public:
  SampledKeyScanFilter(KeySample sample, std::shared_ptr<const plan::ScanFilter> keys,
                       std::shared_ptr<const plan::ScanFilter> predicates)
      : sample_(std::move(sample)), keys_(std::move(keys)), predicates_(std::move(predicates)) {
    if (predicates_) {
      columns_ = predicates_->columns();
    }
    columns_.push_back(keys_->columns().front());
  }

  const std::vector<int>& columns() const override { return columns_; }
  int64_t sample_rows() const override { return KeySample::kRows; }
  bool UseLastColumn(const arrow::Array& sample) const override {
    std::call_once(once_, [&] { use_ = sample_.Rejects(sample); });
    return use_;
  }

  arrow::Status Apply(int column, const plan::ScanValues& values, int64_t offset,
                      std::uint8_t* selected) const override {
    if (column < 0 || std::cmp_greater_equal(column, columns_.size())) {
      return arrow::Status::Invalid("no such sample filter column");
    }
    if (predicates_ && std::cmp_less(column, predicates_->columns().size())) {
      return predicates_->Apply(column, values, offset, selected);
    }
    if (!values.array || values.array->length() != values.rows) {
      return arrow::Status::Invalid(
          "a key sample needs a fixed-width column of the requested length");
    }
    return UseLastColumn(*values.array) ? keys_->Apply(0, values, offset, selected)
                                        : arrow::Status::OK();
  }

 private:
  KeySample sample_;
  std::shared_ptr<const plan::ScanFilter> keys_;
  std::shared_ptr<const plan::ScanFilter> predicates_;
  std::vector<int> columns_;
  mutable std::once_flag once_;
  mutable bool use_ = false;
};

class RoutedPeriodScan final : public Operator {
 public:
  RoutedPeriodScan(const plan::ScanNode& scan, int64_t part, int key, const arrow::Schema& lookup,
                   std::shared_ptr<const PeriodRoutes> routes, bool pruned)
      : table_(scan.table),
        fields_(scan.fields),
        part_(part),
        key_(key),
        pruned_(pruned),
        filter_(MakePeriodScanFilter(std::move(routes), key)) {
    auto fields = FieldsOf(*table_, fields_, std::nullopt)->fields();
    for (const auto& field : lookup.fields()) {
      fields.push_back(field->WithNullable(true));
    }
    schema_ = arrow::schema(std::move(fields));
  }

  [[nodiscard]] const std::shared_ptr<arrow::Schema>& output_schema() const override {
    return schema_;
  }
  arrow::Status Open(ExecContext& ctx) override {
    ARROW_RETURN_NOT_OK(Close());
    if (!pruned_) {
      ARROW_ASSIGN_OR_RAISE(reader_, table_->ScanPart(part_, fields_, ctx.batch_size, ctx.pool,
                                                      filter_, false, std::nullopt, ctx.scans));
    }
    return arrow::Status::OK();
  }
  arrow::Result<Batch> Next() override {
    if (pruned_) {
      return Batch{};
    }
    if (!reader_) {
      return arrow::Status::Invalid("period scan: Next() before Open()");
    }
    std::shared_ptr<arrow::RecordBatch> batch;
    ARROW_RETURN_NOT_OK(reader_->ReadNext(&batch));
    if (!batch) {
      return Batch{};
    }
    if (batch->num_columns() != schema_->num_fields() - 1) {
      return arrow::Status::Invalid("a period scan did not emit its mapped column");
    }
    auto columns = batch->columns();
    // The build key equals the retained probe key. Both outputs can share the same array.
    columns.insert(columns.end() - 1, batch->column(key_));
    return Batch{.data = arrow::RecordBatch::Make(schema_, batch->num_rows(), std::move(columns))};
  }
  arrow::Status Close() override {
    if (!reader_) {
      return arrow::Status::OK();
    }
    auto reader = std::move(reader_);
    return reader->Close();
  }

 private:
  std::shared_ptr<plan::Table> table_;
  std::vector<int> fields_;
  int64_t part_;
  int key_;
  bool pruned_;
  std::shared_ptr<const plan::ScanFilter> filter_;
  std::shared_ptr<arrow::Schema> schema_;
  std::unique_ptr<arrow::RecordBatchReader> reader_;
};

}  // namespace

std::unique_ptr<Operator> MakeRoutedPeriodScan(const plan::ScanNode& scan, int64_t part, int key,
                                               const arrow::Schema& lookup,
                                               std::shared_ptr<const PeriodRoutes> routes,
                                               bool pruned) {
  return std::make_unique<RoutedPeriodScan>(scan, part, key, lookup, std::move(routes), pruned);
}

TableScanOperator::TableScanOperator(std::shared_ptr<plan::Table> table, std::vector<int> fields,
                                     std::optional<int64_t> part, std::optional<LateScan> late,
                                     std::vector<plan::Predicate> pushed,
                                     std::optional<KeyScan> key_scan, std::vector<bool> filter_only)
    : table_(std::move(table)),
      fields_(std::move(fields)),
      part_(part),
      late_(std::move(late)),
      pushed_(std::move(pushed)),
      key_scan_(std::move(key_scan)),
      filter_only_(std::move(filter_only)),
      schema_(FieldsOf(*table_, fields_, late_)) {
  for (std::size_t i = 0; i < fields_.size(); ++i) {
    if (!late_.has_value() || i >= late_->late.size() || !late_->late[i]) {
      read_.push_back(fields_[i]);
    }
  }
  // The request a filtered scan gets: the fields it returns first, in their own order, then the
  // fields it reads only to filter on. Ordered that way because a table is told how many of the
  // fields it returns and not which, and because the returned ones keep the positions every
  // operator above already resolved. The predicates are rebound once here rather than per Open --
  // the inverse of NarrowFilter, which rebinds them to a list narrower than the output.
  const auto marked = [&](std::size_t i) { return i < filter_only_.size() && filter_only_[i]; };
  scan_position_.assign(fields_.size(), -1);
  arrow::FieldVector scan_fields;
  for (const bool pass : {false, true}) {
    for (std::size_t i = 0; i < fields_.size(); ++i) {
      if (marked(i) != pass) {
        continue;
      }
      scan_position_[i] = static_cast<int>(scan_fields_.size());
      scan_fields_.push_back(fields_[i]);
      const arrow::Schema& table_schema = *table_->schema();
      const int f = fields_[i];
      scan_fields.push_back(f >= 0 && f < table_schema.num_fields()
                                ? table_schema.field(f)
                                : arrow::field("?", arrow::null()));
      returned_ += pass ? 0 : 1;
    }
  }
  scan_schema_ = arrow::schema(std::move(scan_fields));
  scan_pushed_ = pushed_;
  for (plan::Predicate& p : scan_pushed_) {
    if (p.column.has_value()) {
      p.column->index = ScanPositionOf(p.column->index);
    }
  }
}

int TableScanOperator::ScanPositionOf(int field) const {
  // A field's place in the list a filtered scan is asked for. **Everything that names a field by
  // position goes through here**, which is the whole of the risk in reordering that list: a key
  // filter's column (ADR 0029) is never dropped -- the join reads it -- but it moves when a field
  // before it is read only to filter on, and a stale index there filters on another column and
  // changes the answer.
  if (field < 0 || std::cmp_greater_equal(field, scan_position_.size())) {
    return field;
  }
  return scan_position_[static_cast<std::size_t>(field)];
}

arrow::Status TableScanOperator::Open(ExecContext& ctx) {
  offset_ = 0;
  pool_ = ctx.pool;
  positioned_ = false;
  if ((!pushed_.empty() || key_scan_.has_value()) && !part_.has_value()) {
    return arrow::Status::Invalid("only the scan of a part applies predicates");
  }
  // A part holding no key the build published matches nothing, so it is not read at all: no reader
  // is opened, nothing is decoded, and Next() ends straight away (ADR 0029's D2). Before the
  // branches below because it makes all of them moot -- including the narrow scan's.
  pruned_ = key_scan_.has_value() && key_scan_->part_has_no_key;
  if (pruned_) {
    return arrow::Status::OK();
  }
  if (ctx.knob_reads != nullptr && key_scan_ && key_scan_->probe_setting_read) {
    ctx.knob_reads->Add(key_scan_->probe_setting_read);
  }
  if (late_.has_value()) {
    const LateScan& late = late_.value();
    if (!part_.has_value() || late.late.size() != fields_.size() || late.row_id < 0 ||
        std::cmp_greater_equal(late.row_id, fields_.size()) ||
        !late.late[static_cast<std::size_t>(late.row_id)] || late.ordinal < 0 ||
        late.ordinal >= kRowIdParts) {
      return arrow::Status::Invalid("a narrow scan of a part needs its late columns and row id");
    }
    if (pushed_.empty()) {
      ARROW_ASSIGN_OR_RAISE(reader_,
                            table_->ScanPart(*part_, read_, ctx.batch_size, ctx.pool, ctx.scans));
    } else {
      // The predicates read output columns; the scan reads only the early ones (read_), and
      // reports the positions of the rows that pass for their row ids.
      ARROW_ASSIGN_OR_RAISE(auto filter, NarrowFilter(late, ctx.pool));
      ARROW_ASSIGN_OR_RAISE(reader_,
                            table_->ScanPart(*part_, read_, ctx.batch_size, ctx.pool, filter,
                                             /*positions=*/true, std::nullopt, ctx.scans));
      positioned_ = true;
    }
  } else if (part_.has_value()) {
    // The predicates pushed into the scan (ADR 0020) and the key filter a join above published
    // (ADR 0029's D1), in whichever combination this scan has: a scan used to take one or the
    // other, because it takes one ScanFilter, and takes their conjunction now.
    std::shared_ptr<const plan::ScanFilter> filter;
    std::shared_ptr<const plan::ScanFilter> keys;
    if (!pushed_.empty()) {
      // Counted, and reported, only where a predicate is on a VARCHAR column: that is the only
      // place a dictionary is read, so elsewhere the number would be a zero on every scan of every
      // plan rather than an answer to a question anyone asked.
      const bool on_strings = std::ranges::any_of(scan_pushed_, [&](const plan::Predicate& p) {
        return p.column.has_value() && p.column->index >= 0 &&
               p.column->index < scan_schema_->num_fields() &&
               scan_schema_->field(p.column->index)->type()->id() == arrow::Type::BINARY;
      });
      if (on_strings) {
        dictionary_pieces_ = std::make_shared<std::atomic<int64_t>>(0);
      }
      ARROW_ASSIGN_OR_RAISE(filter, MakeScanFilter(scan_pushed_, *scan_schema_, ctx.pool,
                                                   dictionary_pieces_, nullptr, profile()));
    }
    if (key_scan_.has_value() && key_scan_->exact.has_value()) {
      const auto& exact = *key_scan_->exact;
      const int column = ScanPositionOf(exact.column);
      if (profile() != nullptr) {
        exact_key_dropped_ = std::make_shared<std::atomic<int64_t>>(0);
      }
      ARROW_ASSIGN_OR_RAISE(
          auto exact_filter,
          MakeExactScanFilter(exact.keys, column, *scan_schema_, ctx.pool, exact_key_dropped_));
      if (filter != nullptr) {
        // A pushed predicate can already name the Bloom column. The conjunction reads
        // each column at its first occurrence, so in that case put the direct bitmap
        // first to keep the Bloom lookup from hashing rows the bitmap will reject.
        if (key_scan_->filter && !exact.keys->has_exact_keys()) {
          const auto& pushed = filter->columns();
          const int bloom = ScanPositionOf(key_scan_->column);
          if (std::ranges::find(pushed, bloom) < std::ranges::find(pushed, column)) {
            std::swap(filter, exact_filter);
          }
        }
        ARROW_ASSIGN_OR_RAISE(filter,
                              MakeBothScanFilters(std::move(filter), std::move(exact_filter)));
      } else {
        filter = std::move(exact_filter);
      }
    }
    bool use_keys = key_scan_.has_value() && key_scan_->filter != nullptr;
    std::optional<KeySample> deferred;
    if (use_keys && key_scan_->sample_exact) {
      KeySample sample{.part = *part_,
                       .field = fields_[antb1::Narrow<std::size_t>(key_scan_->column)],
                       .filter = key_scan_->filter,
                       .profile = profile()};
      if (ctx.budget != nullptr && ctx.budget->under_pressure()) {
        use_keys = sample.Decide(false, "pressure");
      } else if (filter != nullptr) {
        deferred = std::move(sample);
      } else {
        use_keys = sample.Read(*table_, ctx);
      }
    }
    if (use_keys) {
      key_dropped_ = std::make_shared<std::atomic<int64_t>>(0);
      ARROW_ASSIGN_OR_RAISE(keys,
                            MakeKeyScanFilter(key_scan_->filter, ScanPositionOf(key_scan_->column),
                                              key_dropped_, key_scan_->use_dense_range));
      if (deferred) {
        // A shared field must still run its original predicates when the sample declines.
        // Only a separate trailing key can revert to a payload read.
        const bool shared = std::ranges::contains(filter->columns(), keys->columns().front());
        keys = std::make_shared<SampledKeyScanFilter>(std::move(*deferred), std::move(keys),
                                                      shared ? nullptr : std::move(filter));
      }
    }
    if (filter == nullptr) {
      filter = std::move(keys);
    } else if (keys != nullptr) {
      ARROW_ASSIGN_OR_RAISE(filter, MakeBothScanFilters(std::move(filter), std::move(keys)));
    }
    ARROW_ASSIGN_OR_RAISE(reader_,
                          table_->ScanPart(*part_, scan_fields_, ctx.batch_size, ctx.pool, filter,
                                           /*positions=*/false, returned_, ctx.scans));
  } else {
    // Group readers replace a blocking aggregate. Its batch size is set by the group table;
    // splitting that output at the scan batch size could change a parent's evaluation windows.
    const auto batch_size = dynamic_cast<const MaterializedGroupPartition*>(table_.get()) != nullptr
                                ? std::numeric_limits<int64_t>::max()
                                : ctx.batch_size;
    ARROW_ASSIGN_OR_RAISE(reader_, table_->Scan(fields_, batch_size, ctx.pool, ctx.scans));
  }
  return arrow::Status::OK();
}

arrow::Result<Batch> TableScanOperator::Next() {
  if (pruned_) {
    return Batch{};  // the part holds no published key, so it has no rows for the join
  }
  if (reader_ == nullptr) {
    return arrow::Status::Invalid("table scan: Next() before Open()");
  }
  std::shared_ptr<arrow::RecordBatch> batch;
  ARROW_RETURN_NOT_OK(reader_->ReadNext(&batch));
  if (batch == nullptr) {
    return Batch{};
  }
  if (late_.has_value()) {
    return Narrow(*batch, late_.value());
  }
  if (std::cmp_less(returned_, fields_.size())) {
    ARROW_ASSIGN_OR_RAISE(batch, WithPlaceholders(*batch));
  }
  if (!batch->schema()->Equals(*schema_, /*check_metadata=*/false)) {
    // Same types under other names (e.g. an in-memory table); a type mismatch is an error.
    ARROW_ASSIGN_OR_RAISE(batch, batch->ReplaceSchema(schema_));
  }
  return Batch{.data = std::move(batch), .selection = {}};
}

arrow::Result<std::shared_ptr<arrow::RecordBatch>> TableScanOperator::WithPlaceholders(
    const arrow::RecordBatch& read) const {
  // `read` holds the returned fields in their own order; this puts them back at the positions
  // output_schema() gives them, with an all-NULL array of the field's **declared** type where a
  // field was read only to filter on.
  //
  // **Declared, not the `null` type ADR 0016's late split uses.** A late column is re-read by a
  // node that knows it is a placeholder; this one can flow anywhere a real column can -- into a
  // join build, which may carry it past the join and gather it -- and a reader that meets the
  // `null` type there has no way to proceed. An ANTB1_CHECK in the gather said so on the first
  // run, which is the one place this could have been got wrong quietly. The saving is unaffected:
  // what cost the scan was the bytes and a view a row, and neither is here.
  arrow::ArrayVector columns;
  columns.reserve(fields_.size());
  int next = 0;
  for (std::size_t i = 0; i < fields_.size(); ++i) {
    if (i < filter_only_.size() && filter_only_[i]) {
      ARROW_ASSIGN_OR_RAISE(std::shared_ptr<arrow::Array> absent,
                            arrow::MakeArrayOfNull(schema_->field(static_cast<int>(i))->type(),
                                                   read.num_rows(), pool_));
      columns.push_back(std::move(absent));
      continue;
    }
    if (next >= read.num_columns()) {
      return arrow::Status::Invalid("a filtered scan returned ", read.num_columns(),
                                    " columns for ", returned_, " returned fields");
    }
    columns.push_back(read.column(next++));
  }
  return arrow::RecordBatch::Make(schema_, read.num_rows(), std::move(columns));
}

arrow::Result<std::shared_ptr<const plan::ScanFilter>> TableScanOperator::NarrowFilter(
    const LateScan& late, arrow::MemoryPool* pool) const {
  std::vector<int> read_index(fields_.size(), -1);  // per output column: its position in read_
  arrow::FieldVector read_fields;
  for (std::size_t i = 0; i < fields_.size(); ++i) {
    if (!late.late[i]) {
      read_index[i] = static_cast<int>(read_fields.size());
      read_fields.push_back(schema_->field(static_cast<int>(i)));
    }
  }
  std::vector<plan::Predicate> rebound = pushed_;
  for (plan::Predicate& p : rebound) {
    if (!p.column.has_value() || p.column->index < 0 ||
        std::cmp_greater_equal(p.column->index, fields_.size()) ||
        read_index[static_cast<std::size_t>(p.column->index)] < 0) {
      return arrow::Status::Invalid("a narrow scan applies predicates on its early columns only");
    }
    p.column->index = read_index[static_cast<std::size_t>(p.column->index)];
  }
  return MakeScanFilter(rebound, *arrow::schema(std::move(read_fields)), pool);
}

arrow::Result<Batch> TableScanOperator::Narrow(const arrow::RecordBatch& read,
                                               const LateScan& late) {
  const int64_t rows = read.num_rows();
  // A filtered scan reports the rows' positions in the part (increasing); else they follow on.
  const arrow::Int64Array* positions = nullptr;
  bool in_range = offset_ + rows <= kRowIdParts * 2;
  if (positioned_) {
    if (std::cmp_not_equal(read.num_columns(), read_.size() + 1) ||
        read.column(read.num_columns() - 1)->type_id() != arrow::Type::INT64 ||
        read.column(read.num_columns() - 1)->null_count() > 0) {
      return arrow::Status::Invalid("a filtered narrow scan without row positions");
    }
    positions = &static_cast<const arrow::Int64Array&>(*read.column(read.num_columns() - 1));
    in_range =
        rows == 0 || (positions->Value(0) >= 0 && positions->Value(rows - 1) < kRowIdParts * 2);
  }
  if (!in_range) {
    return arrow::Status::Invalid("a part of more than 2^32 rows has no row ids");
  }
  arrow::ArrayVector columns;
  columns.reserve(fields_.size());
  int next = 0;  // the next column read
  for (std::size_t i = 0; i < fields_.size(); ++i) {
    if (!late.late[i]) {
      columns.push_back(read.column(next++));
    } else if (std::cmp_equal(late.row_id, i)) {
      arrow::Int64Builder ids(pool_);
      ARROW_RETURN_NOT_OK(ids.Reserve(rows));
      for (int64_t r = 0; r < rows; ++r) {
        ids.UnsafeAppend(
            RowId(late.ordinal, positions != nullptr ? positions->Value(r) : offset_ + r));
      }
      ARROW_ASSIGN_OR_RAISE(auto array, ids.Finish());
      columns.push_back(std::move(array));
    } else {
      columns.push_back(std::make_shared<arrow::NullArray>(rows));
    }
  }
  offset_ += rows;
  return Batch{.data = arrow::RecordBatch::Make(schema_, rows, std::move(columns)),
               .selection = {}};
}

arrow::Status TableScanOperator::Close() {
  // What the dynamic join filter did to this part, which nothing above the scan can see: the rows
  // the key filter cleared, or that the part was skipped whole (ADR 0029's D3). On Close so that it
  // is reported once a part, after every batch of it.
  if (profile() != nullptr && key_scan_.has_value() && key_dropped_ != nullptr) {
    const auto dropped = key_dropped_->load(std::memory_order_relaxed);
    if (dropped > 0 || !key_scan_->sample_exact) {
      profile()->Add("key_dropped", MetricUnit::kCount, dropped);
    }
  }
  if (profile() != nullptr && exact_key_dropped_ != nullptr) {
    profile()->Add("key_exact_dropped", MetricUnit::kCount,
                   exact_key_dropped_->load(std::memory_order_relaxed));
  }
  // Which question each pushed predicate was asked, and how many columns were read for a predicate
  // and nothing else: neither is visible in a result, and both are the whole of what this part of
  // ADR 0020 does.
  if (profile() != nullptr && dictionary_pieces_ != nullptr) {
    profile()->Add("dict_pieces", MetricUnit::kCount,
                   dictionary_pieces_->load(std::memory_order_relaxed));
  }
  if (profile() != nullptr && std::cmp_less(returned_, scan_fields_.size())) {
    profile()->Max("cols_filter_only", MetricUnit::kCount,
                   static_cast<int64_t>(scan_fields_.size()) - returned_);
  }
  if (reader_ == nullptr) {
    return arrow::Status::OK();
  }
  const arrow::Status status = reader_->Close();
  reader_.reset();
  return status;
}

}  // namespace antb1::exec
