#pragma once

#include <cstdint>
#include <cstdio>
#include <iosfwd>
#include <memory>
#include <string>

#include "antb1/plan/planner_trace.h"

namespace antb1::cli {

struct TraceSettings {
  std::string level;
  std::string plans;
  std::string path;
  uint64_t query = 0;
  uint64_t attempt = 0;
  plan::PlannerTraceOptions options;
};

// One output for the whole command, one recorder per statement and try.
class TraceOutput final : public plan::PlannerTraceSink {
 public:
  explicit TraceOutput(std::ostream& err) : err_(err) {}
  bool Open(const TraceSettings& settings);
  std::unique_ptr<plan::PlannerTrace> Recorder(uint64_t query, uint64_t attempt);
  void OnEvent(const plan::TraceEvent& event) override;
  bool Close();

 private:
  std::ostream& err_;
  TraceSettings settings_;
  std::unique_ptr<std::FILE, decltype(&std::fclose)> file_{nullptr, &std::fclose};
  bool failed_ = false;
};

}  // namespace antb1::cli
