#pragma once

#include <cstdint>

#include "antb1/plan/table.h"

namespace antb1::plan {

// A scan filter whose final column is an optional integer predicate. A reader can
// offer the first sample_rows() values (or the first batch if shorter) before
// filtering. On false, treat this column as payload for the entire part. The
// preceding predicates still apply. Readers that do not sample can call Apply
// normally. Both paths must agree on the decision for the lifetime of the filter.
class SampledScanFilter : public ScanFilter {
 public:
  [[nodiscard]] virtual int64_t sample_rows() const = 0;
  [[nodiscard]] virtual bool UseLastColumn(const arrow::Array& sample) const = 0;
};

}  // namespace antb1::plan
