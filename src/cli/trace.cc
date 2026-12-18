#include "trace.h"

#include <cstdint>
#include <cstdio>
#include <format>
#include <memory>
#include <ostream>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "antb1/plan/logical_plan.h"
#include "antb1/plan/planner_trace.h"

#include "cli_internal.h"
#include <fcntl.h>
#include <unistd.h>

namespace antb1::cli {
namespace {

template <typename T>
std::string Numbers(const std::vector<T>& values) {
  std::string result = "[";
  for (auto number : values) {
    if (result.size() > 1) {
      result += ',';
    }
    result += std::to_string(static_cast<uint64_t>(number));
  }
  return result + "]";
}

void AppendColumnMetadata(std::string& out, const plan::TraceNode& node) {
  if (!node.definitions.empty()) {
    out += R"(,"definitions":[)";
    bool first = true;
    for (const auto& column : node.definitions) {
      if (!first) {
        out += ',';
      }
      first = false;
      out += std::format(R"({{"id":{},"type":{},"sources":{})", std::to_underlying(column.id),
                         JsonString(column.type), Numbers(column.sources));
      if (!column.name.empty()) {
        out += R"(,"name":)" + JsonString(column.name);
      }
      out += '}';
    }
    out += ']';
  }
  if (!node.relation.empty()) {
    out += R"(,"relation":)" + JsonString(node.relation);
  }
  // An empty array records a known empty demand. Omission means there is no measurement.
  if (node.needed_above) {
    out += R"(,"needed_above":)" + Numbers(*node.needed_above);
  }
}

std::string JsonLine(const plan::TraceEvent& e) {
  std::string out = std::format(
      R"({{"version":1,"query_id":{},"try_id":{},"event_id":{},"parent_id":{},"attempt_id":{},)"
      R"("block_id":{},"trial_id":{},"region_id":{},"run_id":{},"node_id":{},"step":{},)"
      R"("phase":{},"rule":{},"outcome":{},"reason":{},"before":{},"after":{},"duration_ns":{},"evidence":{{)",
      e.query_id, e.try_id, e.event_id, e.parent_id, e.attempt_id, e.block_id, e.trial_id,
      e.region_id, e.run_id, e.node_id, e.step, JsonString(e.phase), JsonString(e.rule),
      JsonString(plan::ToString(e.outcome)), JsonString(e.reason), e.before, e.after,
      e.duration_ns ? std::to_string(*e.duration_ns) : "null");
  bool first = true;
  for (auto fact : e.evidence) {
    if (!first) {
      out += ',';
    }
    out += JsonString(fact.key) + ":" + std::to_string(fact.value);
    first = false;
  }
  out += '}';
  if (e.node) {
    const auto& n = *e.node;
    out += std::format(
        R"(,"node":{{"kind":{},"inputs":{},"columns":{},"join":{},"build":{},"estimate":{})",
        JsonString(n.kind), Numbers(n.inputs), Numbers(n.columns), JsonString(n.join),
        JsonString(n.build), n.estimate ? std::to_string(*n.estimate) : "null");
    AppendColumnMetadata(out, n);
    if (!n.detail.empty()) {
      out += R"(,"stable_id":)";
      out += n.stable_id.empty() ? "null" : JsonString(n.stable_id);
      out += R"(,"detail":)" + JsonString(n.detail);
    }
    out += '}';
  }
  return out + "}\n";
}

void Timeline(std::ostream& out, const plan::TraceEvent& e) {
  out << std::format("[{}.{} #{}] ", e.query_id, e.try_id, e.event_id);
  if (e.step != 0) {
    out << std::format("{:2}. ", e.step);
  }
  if (e.region_id != 0) {
    out << "region " << e.region_id << ' ';
  }
  if (e.node) {
    const auto& n = *e.node;
    out << '#' << e.node_id << ' ' << (n.detail.empty() ? n.kind : std::string_view(n.detail))
        << " inputs=" << Numbers(n.inputs) << " columns=" << Numbers(n.columns);
    if (!n.join.empty()) {
      out << ' ' << n.join << " build=" << n.build;
    }
    if (n.estimate) {
      out << " estimated_rows=" << *n.estimate;
    }
    if (!n.stable_id.empty()) {
      out << " stable_id=" << n.stable_id;
    }
  } else {
    out << e.phase << '.' << e.rule << ' ' << plan::ToString(e.outcome) << " (" << e.reason << ')';
    for (const auto& fact : e.evidence) {
      out << ' ' << fact.key << '=' << fact.value;
    }
    if (e.after != 0) {
      out << " root #" << e.before << " -> #" << e.after;
    }
    if (e.duration_ns) {
      out << ' ' << *e.duration_ns << " ns";
    }
  }
  out << '\n';
}

}  // namespace

bool TraceOutput::Open(const TraceSettings& settings) {
  settings_ = settings;
  if (settings.path.empty()) {
    return true;
  }
  // Exclusive creation protects SQL, Parquet inputs and existing traces.
  const int fd = ::open(settings.path.c_str(), O_CREAT | O_EXCL | O_WRONLY | O_CLOEXEC, 0600);
  if (fd >= 0) {
    file_.reset(::fdopen(fd, "w"));
    if (!file_) {
      ::close(fd);
    }
  }
  return file_ != nullptr;
}

std::unique_ptr<plan::PlannerTrace> TraceOutput::Recorder(uint64_t query, uint64_t attempt) {
  if (settings_.level.empty() || (settings_.attempt != 0 && attempt != settings_.attempt) ||
      (settings_.query != 0 && query != settings_.query)) {
    return nullptr;
  }
  auto options = settings_.options;
  options.query_id = query;
  options.try_id = attempt;
  if (settings_.level == "summary") {
    options.level = plan::TraceLevel::kSummary;
  } else if (settings_.level == "search") {
    options.level = plan::TraceLevel::kSearch;
  }
  if (settings_.plans == "changed") {
    options.plans = plan::TracePlans::kChanged;
  } else if (settings_.plans == "all") {
    options.plans = plan::TracePlans::kAll;
  }
  return std::make_unique<plan::PlannerTrace>(*this, std::move(options));
}

void TraceOutput::OnEvent(const plan::TraceEvent& event) {
  if (!file_) {
    Timeline(err_, event);
  } else if (!failed_) {
    const auto line = JsonLine(event);
    failed_ = std::fwrite(line.data(), 1, line.size(), file_.get()) != line.size();
  }
}

bool TraceOutput::Close() {
  if (file_) {
    return std::fclose(file_.release()) == 0 && !failed_;
  }
  return settings_.level.empty() || err_.flush().good();
}

}  // namespace antb1::cli
