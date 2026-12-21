#pragma once

#include <memory>
#include <optional>
#include <vector>

#include <arrow/stl_allocator.h>

#include "antb1/exec/operator.h"

namespace antb1::exec {

struct JoinColumns;
class KeyFilter;

// The operands of a set operation open one at a time. Identical lookup scans share tuple
// IDs by replaying the encoded batches in order. Keep at most one finished index alongside
// them, so a change of join key never pins two indexes. JoinColumns owns the table.
struct EncodedLookupCache {
  std::optional<std::vector<Batch, arrow::stl::allocator<Batch>>> batches;
  bool complete = false;
  bool out_of_memory = false;
  std::shared_ptr<const JoinColumns> columns;
  std::shared_ptr<const KeyFilter> key_filter;

  void ReleaseBuild() {
    columns.reset();
    key_filter.reset();
  }

  void ReleaseBatches() {
    ReleaseBuild();
    batches.reset();
    complete = false;
  }
};

}  // namespace antb1::exec
