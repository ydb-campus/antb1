#include "antb1/cli/cli.h"

#include <algorithm>
#include <cstdint>
#include <filesystem>
#include <format>
#include <fstream>
#include <iterator>
#include <memory>
#include <optional>
#include <regex>
#include <sstream>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include <arrow/api.h>
#include <arrow/io/file.h>
#include <arrow/util/config.h>
#include <gtest/gtest.h>
#include <parquet/arrow/writer.h>

#include "antb1/common/version.h"
#include "antb1/plan/sql_status.h"

#include "../allocator.h"
#include "../memory_size.h"
#include "../workspace.h"

namespace antb1::cli {
namespace {

namespace fs = std::filesystem;

// `antb1 bench --drop-caches` drops the Linux page cache (sudo); elsewhere it is a usage error.
#ifdef __linux__
constexpr bool kCanDropCaches = true;
#else
constexpr bool kCanDropCaches = false;
#endif

struct Run {
  int code = -1;
  std::string out;
  std::string err;
};

Run Invoke(std::vector<std::string> args, const std::string& stdin_text = "",
           const CliHooks& hooks = {}) {
  args.insert(args.begin(), "antb1");
  std::istringstream in(stdin_text);
  std::ostringstream out;
  std::ostringstream err;
  Run r;
  r.code = RunCli(args, in, out, err, hooks);
  r.out = out.str();
  r.err = err.str();
  return r;
}

class CliTest : public ::testing::Test {
 protected:
  void SetUp() override {
    dir_ = fs::path(::testing::TempDir()) / "antb1_cli" /
           ::testing::UnitTest::GetInstance()->current_test_info()->name();
    fs::remove_all(dir_);
    fs::create_directories(dir_);
    path_ = (dir_ / "t.parquet").string();
    arrow::UInt16Builder d;
    for (int i = 0; i < 3; ++i) {
      ASSERT_TRUE(d.Append(19000).ok());
    }
    auto table = arrow::Table::Make(arrow::schema({arrow::field("EventDate", arrow::uint16())}),
                                    {d.Finish().ValueOrDie()});
    auto out = arrow::io::FileOutputStream::Open(path_).ValueOrDie();
    ASSERT_TRUE(parquet::arrow::WriteTable(*table, arrow::default_memory_pool(), out, 2).ok());
    ASSERT_TRUE(out->Close().ok());
  }
  void TearDown() override { fs::remove_all(dir_); }

  std::string WriteFile(const std::string& name, const std::string& text) const {
    const auto path = (dir_ / name).string();
    std::ofstream(path, std::ios::binary) << text;
    return path;
  }

  fs::path dir_;
  std::string path_;
};

std::string ReadFile(const std::string& path) {
  std::ifstream file(path, std::ios::binary);
  return {std::istreambuf_iterator<char>(file), std::istreambuf_iterator<char>()};
}

// A clock that advances 0.25 s per reading, a fixed date, and a page-cache drop that is counted.
CliHooks FakeHooks(const std::shared_ptr<int>& drops,
                   const arrow::Status& drop_result = arrow::Status::OK()) {
  auto now = std::make_shared<double>(0);
  return CliHooks{.seconds =
                      [now] {
                        *now += 0.25;
                        return *now;
                      },
                  .today = [] { return std::string("2026-01-02"); },
                  .drop_caches =
                      [drops, drop_result] {
                        ++*drops;
                        return drop_result;
                      }};
}

TEST(ExitCodeTest, Mapping) {
  EXPECT_EQ(ExitCodeFor(arrow::Status::OK()), kExitOk);
  EXPECT_EQ(ExitCodeFor(plan::UnsupportedError("x", {})), kExitUnsupported);
  EXPECT_EQ(ExitCodeFor(plan::BindError("x", {})), kExitQueryError);
  EXPECT_EQ(ExitCodeFor(arrow::Status::IOError("x")), kExitIo);
  EXPECT_EQ(ExitCodeFor(arrow::Status::ExecutionError("overflow")), kExitQueryError);
  EXPECT_EQ(ExitCodeFor(arrow::Status::OutOfMemory("limit")), kExitQueryError);
  // A bare NotImplemented (e.g. a missing kernel) is a bug, not an "unsupported query".
  EXPECT_EQ(ExitCodeFor(arrow::Status::NotImplemented("kernel")), kExitInternal);
  EXPECT_EQ(ExitCodeFor(arrow::Status::TypeError("x")), kExitInternal);
}

TEST(MemorySizeTest, Parses) {
  const std::optional<int64_t> physical = int64_t{16} * 1000 * 1000 * 1000;
  EXPECT_EQ(ParseMemorySize("123", physical), 123);
  EXPECT_EQ(ParseMemorySize(" 500KB ", physical), 500'000);
  EXPECT_EQ(ParseMemorySize("1.5gb", physical), 1'500'000'000);
  EXPECT_EQ(ParseMemorySize("2GiB", physical), int64_t{2} * 1024 * 1024 * 1024);
  EXPECT_EQ(ParseMemorySize("1 TiB", physical), int64_t{1024} * 1024 * 1024 * 1024);
  EXPECT_EQ(ParseMemorySize("10mb", physical), 10'000'000);
  EXPECT_EQ(ParseMemorySize("64B", physical), 64);
  EXPECT_EQ(ParseMemorySize("80%", physical), int64_t{12'800'000'000});
  EXPECT_EQ(ParseMemorySize("50%", std::nullopt), std::nullopt);
  for (const char* bad : {"", "GB", "-1GB", "0", "0.5", "12XB", "101%", "1e30", "nan", "4 G B"}) {
    EXPECT_EQ(ParseMemorySize(bad, physical), std::nullopt) << bad;
  }
  EXPECT_GT(PhysicalMemory().value_or(0), 0);
}

TEST_F(CliTest, QueryCountStarJson) {
  auto r = Invoke(
      {"query", "-c", "SELECT COUNT(*) FROM t", "--table", "t=" + path_, "--format", "json"});
  EXPECT_EQ(r.code, kExitOk) << r.err;
  EXPECT_EQ(r.out, "[\n {\"count_star()\": 3}\n]\n");
}

TEST_F(CliTest, DryExplainFormatsAgreeWithoutExecutingTheQuery) {
  // Planning this scan fits a one-byte budget. Reading the column cannot.
  const std::vector<std::string> scan{"explain", "--threads",  "1",  "--memory-limit",         "1",
                                      "--table", "t=" + path_, "-c", "SELECT EventDate FROM t"};
  for (const bool physical : {false, true}) {
    SCOPED_TRACE(physical);
    auto args = scan;
    if (physical) {
      args.emplace_back("--physical");
    }
    const auto plain = Invoke(args);
    ASSERT_EQ(plain.code, kExitOk) << plain.err;
    EXPECT_TRUE(plain.out.starts_with("Output: EventDate:"));
    EXPECT_TRUE(plain.err.empty());
    args.insert(args.end(), {"--format", "text"});
    const auto text = Invoke(args);
    ASSERT_EQ(text.code, kExitOk) << text.err;
    EXPECT_EQ(text.out, plain.out);
    args.back() = "json";
    const auto json = Invoke(args);
    ASSERT_EQ(json.code, kExitOk) << json.err;
    EXPECT_TRUE(json.err.empty());
    EXPECT_TRUE(json.out.starts_with(R"({"output":"Output: EventDate:)"));
    EXPECT_TRUE(json.out.ends_with("}\n"));
    EXPECT_EQ(std::ranges::count(json.out, '\n'), 1);
    EXPECT_TRUE(json.out.contains(R"("detail":"Scan table=t )"));
    EXPECT_EQ(json.out.contains(R"("per_part":)"), physical);
    for (const auto* key :
         {"address", "runs", "rows", "time_ns", "cpu_time_ns", "self_cpu_time_ns", "metrics"}) {
      EXPECT_FALSE(json.out.contains(std::format(R"("{}":)", key))) << key;
    }
  }
  auto args = scan;
  args.insert(args.end(), {"--analyze", "--format", "json"});
  const auto executed = Invoke(args);
  EXPECT_EQ(executed.code, kExitQueryError);
  EXPECT_TRUE(executed.out.empty());
  EXPECT_TRUE(executed.err.starts_with(R"({"error":{"kind":"memory")")) << executed.err;
}

TEST_F(CliTest, TraceSeparatesSnapshotsFromResultsAndRedactsPrivateDetails) {
  const std::string sql = "SELECT EventDate, 'private_sentinel' FROM secret_table";
  const auto table = "secret_table=" + path_;
  const auto plain = Invoke({"explain", "--table", table, "-c", sql});
  ASSERT_EQ(plain.code, kExitOk) << plain.err;
  const auto file = (dir_ / "trace.jsonl").string();
  const auto traced = Invoke({"explain", "--table", table, "-c", sql, "--trace", "decisions",
                              "--trace-plans", "all", "--trace-out", file});
  ASSERT_EQ(traced.code, kExitOk) << traced.err;
  EXPECT_EQ(traced.out, plain.out);
  EXPECT_EQ(traced.err, plain.err);
  const auto data = ReadFile(file);
  for (const auto& sensitive :
       {"secret_table", "EventDate", "private_sentinel", "parquet", "SELECT"}) {
    EXPECT_EQ(data.find(sensitive), std::string::npos) << sensitive;
  }
  EXPECT_NE(data.find(R"("kind":"Scan")"), std::string::npos);
  EXPECT_NE(data.find(R"("rule":"scan_columns")"), std::string::npos);
  EXPECT_NE(data.find(R"("rule":"finish","outcome":"applied")"), std::string::npos);
  for (int step = 1; step <= 29; ++step) {
    EXPECT_NE(data.find(std::format(R"("step":{},"phase":"logical")", step)), std::string::npos)
        << step;
  }
  const auto full = Invoke({"explain", "--table", table, "-c", sql, "--trace", "summary",
                            "--trace-plans", "changed", "--trace-full"});
  ASSERT_EQ(full.code, kExitOk) << full.err;
  EXPECT_EQ(full.out, plain.out);
  EXPECT_NE(full.err.find("table=secret_table"), std::string::npos);
  EXPECT_EQ(full.err.find("scan_columns"), std::string::npos);
  const auto existing =
      Invoke({"explain", "--table", table, "-c", sql, "--trace", "summary", "--trace-out", file});
  EXPECT_NE(existing.code, kExitOk);
  EXPECT_EQ(ReadFile(file), data);
}

TEST_F(CliTest, TraceLinksColumnDefinitionsAndDemandWithoutPublicNames) {
  const auto table = "private\"relation=" + path_;
  const std::string sql = R"(SELECT EventDate FROM "private""relation" WHERE EventDate > 1)";
  const auto file = (dir_ / "columns.jsonl").string();
  const auto run = Invoke({"explain", "--table", table, "-c", sql, "--trace", "summary",
                           "--trace-plans", "all", "--trace-out", file});
  ASSERT_EQ(run.code, kExitOk) << run.err;
  const auto data = ReadFile(file);
  EXPECT_TRUE(data.starts_with(R"({"version":1,)"));
  for (const auto* key : {R"("relation":)", R"("name":)", R"("detail":)", "private", "EventDate",
                          R"("definitions":[])"}) {
    EXPECT_FALSE(data.contains(key)) << key;
  }
  // The projection reads the scan column and the filter passes it up. Recover its ID from
  // the existing ordered output list rather than assuming any particular binding order.
  std::smatch scan;
  ASSERT_TRUE(std::regex_search(
      data, scan, std::regex(R"("kind":"Scan","inputs":\[\],"columns":\[([1-9][0-9]*)\])")));
  const auto id = scan[1].str();
  EXPECT_TRUE(
      data.contains(R"("definitions":[{"id":)" + id + R"(,"type":"USMALLINT","sources":[]}])"));
  EXPECT_TRUE(data.contains(R"("sources":[)" + id + "]"));
  EXPECT_TRUE(data.contains(R"("needed_above":[)" + id + "]"));

  const auto full_path = (dir_ / "full.jsonl").string();
  const auto full = Invoke({"explain", "--table", table, "-c", sql, "--trace", "summary",
                            "--trace-plans", "all", "--trace-full", "--trace-out", full_path});
  ASSERT_EQ(full.code, kExitOk) << full.err;
  EXPECT_EQ(full.out, run.out);
  const auto labels = ReadFile(full_path);
  EXPECT_TRUE(labels.contains(R"("relation":"private\"relation")"));
  EXPECT_TRUE(labels.contains(R"("name":"EventDate")"));
  EXPECT_TRUE(labels.contains(R"("detail":"Scan )"));

  const auto counted_path = (dir_ / "counted.jsonl").string();
  const auto counted =
      Invoke({"explain", "--table", table, "-c",
              R"(SELECT COUNT(*) FROM "private""relation" WHERE EventDate > 1)", "--trace",
              "summary", "--trace-plans", "all", "--trace-out", counted_path});
  ASSERT_EQ(counted.code, kExitOk) << counted.err;
  EXPECT_TRUE(ReadFile(counted_path).contains(R"("needed_above":[])"));
}

TEST_F(CliTest, ExplainAddressesMatchPrivateSnapshotsAndStayOutOfAnonymousTraces) {
  const std::string sql = "SELECT EventDate FROM t";
  const auto table = "t=" + path_;
  const auto plain = Invoke({"explain", "--table", table, "-c", sql});
  ASSERT_EQ(plain.code, kExitOk) << plain.err;
  EXPECT_FALSE(plain.out.contains("[address="));

  const auto file = (dir_ / "anonymous.jsonl").string();
  const auto addressed = Invoke({"explain", "--addresses", "--table", table, "-c", sql, "--trace",
                                 "summary", "--trace-plans", "all", "--trace-out", file});
  ASSERT_EQ(addressed.code, kExitOk) << addressed.err;
  const std::regex address(R"( \[address=([A-Za-z]+:v1:[0-9a-f]{32})\])");
  EXPECT_EQ(std::regex_replace(addressed.out, address, ""), plain.out);
  const auto anonymous = ReadFile(file);
  EXPECT_TRUE(anonymous.contains(R"("kind":"Scan")"));
  EXPECT_FALSE(anonymous.contains("stable_id"));
  EXPECT_FALSE(anonymous.contains(":v1:"));

  const auto json_path = (dir_ / "anonymous_json.jsonl").string();
  const auto json =
      Invoke({"explain", "--threads", "1", "--addresses", "--format", "json", "--table", table,
              "-c", sql, "--trace", "summary", "--trace-plans", "all", "--trace-out", json_path});
  ASSERT_EQ(json.code, kExitOk) << json.err;
  EXPECT_TRUE(json.err.empty());
  EXPECT_FALSE(json.out.contains("[address="));
  const auto trace = ReadFile(json_path);
  EXPECT_TRUE(trace.contains(R"("kind":"Scan")"));
  EXPECT_FALSE(trace.contains(":v1:"));

  const auto full_path = (dir_ / "private.jsonl").string();
  const auto full = Invoke({"explain", "--table", table, "-c", sql, "--trace", "summary",
                            "--trace-plans", "all", "--trace-full", "--trace-out", full_path});
  ASSERT_EQ(full.code, kExitOk) << full.err;
  EXPECT_EQ(full.out, plain.out);
  const auto labels = ReadFile(full_path);
  const auto text = Invoke({"explain", "--table", table, "-c", sql, "--trace", "summary",
                            "--trace-plans", "changed", "--trace-full"});
  ASSERT_EQ(text.code, kExitOk) << text.err;
  EXPECT_EQ(text.out, plain.out);
  bool saw_scan = false;
  for (std::sregex_iterator it(addressed.out.begin(), addressed.out.end(), address), end; it != end;
       ++it) {
    const auto id = (*it)[1].str();
    saw_scan = saw_scan || id.starts_with("Scan:");
    EXPECT_TRUE(json.out.contains(R"("address":")" + id + '"')) << id;
    EXPECT_TRUE(labels.contains(R"("stable_id":")" + id + '"')) << id;
    EXPECT_TRUE(text.err.contains(" stable_id=" + id)) << id;
  }
  EXPECT_TRUE(saw_scan);
}

TEST_F(CliTest, ExplainAddressesQualifyDuplicateScansAndExcludePathSources) {
  const auto repeated = Invoke({"explain", "--addresses", "--table", "t=" + path_, "-c",
                                "SELECT EventDate FROM t UNION ALL SELECT EventDate FROM t"});
  ASSERT_EQ(repeated.code, kExitOk) << repeated.err;
  const std::regex qualified(R"(\[address=(Scan:v1:[0-9a-f]{32}~UnionAll:v1:[0-9a-f]{32})/0)");
  std::smatch first;
  ASSERT_TRUE(std::regex_search(repeated.out, first, qualified)) << repeated.out;
  EXPECT_TRUE(repeated.out.contains("[address=" + first[1].str() + "/1"));

  const auto path = Invoke({"explain", "--addresses", "-c", "-", "--trace", "summary",
                            "--trace-plans", "all", "--trace-full"},
                           "SELECT COUNT(*) FROM '" + path_ + "'");
  ASSERT_EQ(path.code, kExitOk) << path.err;
  EXPECT_TRUE(path.out.contains("[address=unavailable]"));
  EXPECT_FALSE(path.err.contains(" stable_id="));
  const auto file = (dir_ / "direct.jsonl").string();
  const auto full = Invoke({"explain", "-c", "-", "--trace", "summary", "--trace-plans", "all",
                            "--trace-full", "--trace-out", file},
                           "SELECT COUNT(*) FROM '" + path_ + "'");
  ASSERT_EQ(full.code, kExitOk) << full.err;
  EXPECT_TRUE(ReadFile(file).contains(R"("stable_id":null)"));
}

TEST_F(CliTest, ExplainAddressesAreLogicalOnly) {
  for (const auto* option : {"--physical", "--analyze"}) {
    const auto run = Invoke({"explain", "--addresses", option, "--table", "t=" + path_, "-c",
                             "SELECT COUNT(*) FROM t"});
    EXPECT_EQ(run.code, kExitUsage) << option;
    EXPECT_TRUE(run.out.empty());
    EXPECT_TRUE(run.err.contains("--addresses"));
  }
}

TEST_F(CliTest, KnobsKeepResultsAndCombineRedactedJsonDiagnosticsWithTiming) {
  const auto table = "t=" + path_;
  const std::string sql = "SELECT COUNT(*) FROM t";
  const auto hooks = FakeHooks(std::make_shared<int>(0));
  const auto plain =
      Invoke({"query", "--table", table, "-c", sql, "--format", "json", "--timing"}, "", hooks);
  ASSERT_EQ(plain.code, kExitOk) << plain.err;
  EXPECT_EQ(plain.err, "0.250000\n");
  const auto file = (dir_ / "knobs.jsonl").string();
  const std::string stale = "Join:v2:00000000000000000000000000000000";
  const auto run =
      Invoke({"query", "--table", table, "-c", sql, "--format", "json", "--timing", "--set",
              "probe_row_filter=off", "--set", "probe_row_filter@" + stale + "=auto", "--trace",
              "decisions", "--trace-out", file},
             "", hooks);
  ASSERT_EQ(run.code, kExitOk) << run.err;
  EXPECT_EQ(run.out, plain.out);
  EXPECT_EQ(
      run.err,
      R"({"knobs":[{"setting":1,"knob":"probe_row_filter","scope":"global","outcome":"unread",)"
      R"("disposition":"retained","site":"KeyScanOf","attempt":1,"trial":0,)"
      R"("run":1,"warning":true},)"
      R"({"setting":2,"knob":"probe_row_filter","scope":"local","outcome":"unresolved",)"
      R"("disposition":"retained","site":"KeyScanOf","attempt":1,"trial":0,)"
      R"("run":1,"warning":true}],"timing_seconds":0.250000})"
      "\n");
  const auto trace = ReadFile(file);
  EXPECT_TRUE(trace.contains(R"("rule":"finish")"));
  EXPECT_FALSE(trace.contains(stale));
  EXPECT_FALSE(trace.contains(R"("off")"));
  EXPECT_FALSE(trace.contains(R"("auto")"));

  const auto analyze = Invoke({"explain", "--analyze", "--table", table, "-c", sql, "--format",
                               "json", "--set", "probe_row_filter=off"});
  ASSERT_EQ(analyze.code, kExitOk) << analyze.err;
  EXPECT_FALSE(analyze.out.empty());
  EXPECT_FALSE(analyze.out.contains("probe_row_filter"));
  EXPECT_EQ(
      analyze.err,
      R"({"knobs":[{"setting":1,"knob":"probe_row_filter","scope":"global","outcome":"unread",)"
      R"("disposition":"retained","site":"KeyScanOf","attempt":1,"trial":0,)"
      R"("run":1,"warning":true}]})"
      "\n");
}

TEST_F(CliTest, KnobsStrictWithholdsOutputAndPreservesOriginalSqlErrors) {
  const auto table = "t=" + path_;
  const std::string sql = "SELECT COUNT(*) FROM t";
  for (const bool analyze : {false, true}) {
    std::vector<std::string> args{analyze ? "explain" : "query",
                                  "--table",
                                  table,
                                  "-c",
                                  sql,
                                  "--format",
                                  "json",
                                  "--knobs-strict",
                                  "--set",
                                  "probe_row_filter=off"};
    if (analyze) {
      args.emplace_back("--analyze");
    }
    const auto run = Invoke(args);
    EXPECT_EQ(run.code, kExitQueryError);
    EXPECT_TRUE(run.out.empty());
    EXPECT_TRUE(run.err.starts_with(R"({"error":{"kind":"execution")")) << run.err;
    EXPECT_TRUE(run.err.contains(R"(},"knobs":[{"setting":1,)"));
    EXPECT_TRUE(run.err.contains(R"("outcome":"unread")"));
    EXPECT_TRUE(run.err.ends_with("\"warning\":false}]}\n"));
    EXPECT_EQ(std::ranges::count(run.err, '\n'), 1);
  }
  const auto no_settings = Invoke({"query", "--table", table, "-c", sql, "--knobs-strict"});
  EXPECT_EQ(no_settings.code, kExitOk);
  EXPECT_TRUE(no_settings.err.empty());
  const std::string unsupported = "SELECT MIN(EventDate - EventDate) FROM t";
  const auto original =
      Invoke({"query", "--clickbench", "--table", table, "-c", unsupported, "--format", "json"});
  ASSERT_EQ(original.code, kExitUnsupported) << original.err;
  const auto strict =
      Invoke({"query", "--clickbench", "--table", table, "-c", unsupported, "--format", "json",
              "--knobs-strict", "--set", "probe_row_filter=off"});
  EXPECT_EQ(strict.code, original.code);
  EXPECT_EQ(strict.err, original.err);
  EXPECT_TRUE(strict.out.empty());
}

TEST_F(CliTest, KnobsRejectInvalidSettingsAndNonExecutingExplain) {
  for (const auto* setting :
       {"secret_knob=off", "probe_row_filter=secret_value", "probe_row_filter@secret_selector=auto",
        "probe_row_filter=auto", "[probe_row_filter@Join:v2:00000000000000000000000000000000=off]",
        "shared_subplans@Join:v1:0123456789abcdef0123456789abcdef=off"}) {
    const auto run =
        Invoke({"query", "-c", "SELECT COUNT(*) FROM t", "--table", "t=" + path_, "--format",
                "json", "--set", "probe_row_filter=off", "--set", setting});
    EXPECT_EQ(run.code, kExitUsage);
    EXPECT_TRUE(run.out.empty());
    EXPECT_TRUE(run.err.starts_with(R"({"error":{"kind":"usage")")) << run.err;
    EXPECT_FALSE(run.err.contains("secret"));
    EXPECT_FALSE(run.err.contains(":v1:"));
    EXPECT_EQ(std::ranges::count(run.err, '\n'), 1);
  }
  // An extra argument is a CLI syntax error. Its diagnostic must not echo the raw selector.
  const std::string extra = "probe_row_filter@Join:v1:0123456789abcdef0123456789abcdef=auto";
  const auto repeated = Invoke({"query", "-c", "SELECT COUNT(*) FROM t", "--table", "t=" + path_,
                                "--set", "probe_row_filter=off", extra});
  EXPECT_EQ(repeated.code, kExitUsage);
  EXPECT_TRUE(repeated.err.contains("usage"));
  EXPECT_FALSE(repeated.err.contains("0123456789abcdef"));
  EXPECT_FALSE(repeated.err.contains("=off"));
  const auto missing = Invoke({"query", "-c", "SELECT COUNT(*) FROM t", "--table", "t=" + path_,
                               "--set", "--format", "json"});
  EXPECT_EQ(missing.code, kExitUsage);
  EXPECT_TRUE(missing.err.starts_with(R"({"error":{"kind":"usage")")) << missing.err;
  for (const auto* option : {"--physical", "--addresses", "--analyze=false", "--knobs-strict"}) {
    for (const auto* setting : {"probe_row_filter=off", "shared_subplans=off"}) {
      const auto run = Invoke({"explain", "-c", "SELECT COUNT(*) FROM t", "--table", "t=" + path_,
                               option, "--set", setting});
      EXPECT_EQ(run.code, kExitUsage);
      EXPECT_TRUE(run.out.empty());
      EXPECT_TRUE(run.err.contains("--analyze"));
    }
  }
  EXPECT_EQ(
      Invoke({"explain", "--knobs-strict", "-c", "SELECT COUNT(*) FROM t", "--table", "t=" + path_})
          .code,
      kExitUsage);
}

TEST_F(CliTest, PlannerKnobsChangeLogicalAndPhysicalExplainWithoutExecutionSettings) {
  const std::string sql = "SELECT COUNT(*) FROM t";
  const auto table = "t=" + path_;
  for (const bool physical : {false, true}) {
    std::vector<std::string> args{"explain", "--table", table, "-c", sql};
    if (physical) {
      args.emplace_back("--physical");
    }
    const auto normal = Invoke(args);
    ASSERT_EQ(normal.code, kExitOk) << normal.err;
    EXPECT_TRUE(normal.out.contains("RowCount")) << normal.out;
    EXPECT_TRUE(normal.err.empty());
    args.insert(args.end(), {"--set", "metadata_count=off", "--knobs-strict"});
    const auto scan = Invoke(args);
    ASSERT_EQ(scan.code, kExitOk) << scan.err;
    EXPECT_TRUE(scan.out.contains("Aggregate")) << scan.out;
    EXPECT_FALSE(scan.out.contains("RowCount"));
    EXPECT_EQ(scan.err,
              "antb1: setting=1 knob=metadata_count scope=global outcome=applied "
              "disposition=retained site=CountStarToRowCount attempt=1 trial=0 run=0\n");
    args.insert(args.end(), {"--set", "probe_row_filter=auto"});
    const auto mixed = Invoke(args);
    EXPECT_EQ(mixed.code, kExitUsage);
    EXPECT_TRUE(mixed.out.empty());
    EXPECT_TRUE(mixed.err.contains("--analyze"));
  }
  const auto malformed = Invoke(
      {"explain", "--table", table, "-c", sql, "--set", "metadata_count@private_selector=off"});
  EXPECT_EQ(malformed.code, kExitUsage);
  EXPECT_TRUE(malformed.out.empty());
  EXPECT_FALSE(malformed.err.contains("private_selector"));
}

TEST_F(CliTest, DryExplainJsonSeparatesPlanSettingsAndTrace) {
  for (const bool physical : {false, true}) {
    SCOPED_TRACE(physical);
    std::vector<std::string> args{"explain",
                                  "--threads",
                                  "1",
                                  "--table",
                                  "t=" + path_,
                                  "-c",
                                  "SELECT COUNT(*) FROM t",
                                  "--format",
                                  "json",
                                  "--set",
                                  "metadata_count=off",
                                  "--trace",
                                  "summary"};
    if (physical) {
      args.emplace_back("--physical");
    }
    const auto missing_path = Invoke(args);
    EXPECT_EQ(missing_path.code, kExitUsage);
    EXPECT_TRUE(missing_path.out.empty());
    EXPECT_TRUE(missing_path.err.starts_with(R"({"error":{"kind":"usage")"));
    EXPECT_TRUE(missing_path.err.contains("requires --trace-out"));

    const auto path = (dir_ / (physical ? "physical.jsonl" : "logical.jsonl")).string();
    args.insert(args.end(), {"--trace-out", path});
    auto invalid = args;
    invalid.insert(invalid.end(), {"--set", "probe_row_filter=off"});
    const auto rejected = Invoke(std::move(invalid));
    EXPECT_EQ(rejected.code, kExitUsage);
    EXPECT_TRUE(rejected.out.empty());
    EXPECT_TRUE(rejected.err.starts_with(R"({"error":{"kind":"usage")"));
    EXPECT_TRUE(rejected.err.contains("require explain --analyze"));
    EXPECT_FALSE(fs::exists(path));

    const auto run = Invoke(args);
    ASSERT_EQ(run.code, kExitOk) << run.err;
    EXPECT_TRUE(run.out.contains(R"sql("detail":"Aggregate COUNT(*)")sql"));
    EXPECT_FALSE(run.out.contains("RowCount"));
    EXPECT_FALSE(run.out.contains("metadata_count"));
    EXPECT_EQ(std::ranges::count(run.out, '\n'), 1);
    EXPECT_EQ(run.err,
              R"({"knobs":[{"setting":1,"knob":"metadata_count","scope":"global",)"
              R"("outcome":"applied","disposition":"retained","site":"CountStarToRowCount",)"
              R"("attempt":1,"trial":0,"run":0,"warning":false}]})"
              "\n");
    EXPECT_TRUE(ReadFile(path).contains(R"("rule":"finish")"));
  }
}

TEST_F(CliTest, PlannerKnobsUseTheRuleInputAndRejectStaleAndDuplicateSelectors) {
  const std::string sql = "SELECT COUNT(*) FROM t LIMIT 1";
  const auto table = "t=" + path_;
  const auto file = (dir_ / "private.jsonl").string();
  const auto normal = Invoke({"explain", "--table", table, "-c", sql, "--trace", "decisions",
                              "--trace-plans", "all", "--trace-full", "--trace-out", file});
  ASSERT_EQ(normal.code, kExitOk) << normal.err;
  ASSERT_TRUE(normal.out.contains("RowCount"));
  // This query has one Limit over one Aggregate before step 5. The rewrite replaces the
  // Aggregate, so neither the resulting plan nor its Limit is the decision input.
  const auto data = ReadFile(file);
  const auto step = data.find(R"("step":5,"phase":"logical","rule":"metadata_count")");
  ASSERT_NE(step, std::string::npos);
  const auto before = data.substr(0, step);
  std::smatch aggregate;
  std::smatch limit;
  ASSERT_TRUE(std::regex_search(before, aggregate,
                                std::regex(R"("stable_id":"(Aggregate:v1:[0-9a-f]{32}))")));
  ASSERT_TRUE(
      std::regex_search(before, limit, std::regex(R"("stable_id":"(Limit:v1:[0-9a-f]{32}))")));
  const auto local = "metadata_count@" + aggregate[1].str();
  const auto anonymous = (dir_ / "anonymous.jsonl").string();
  const auto selected = Invoke({"explain", "--addresses", "--table", table, "-c", sql, "--set",
                                local + "=off", "--knobs-strict", "--trace", "decisions",
                                "--trace-plans", "all", "--trace-out", anonymous});
  ASSERT_EQ(selected.code, kExitOk) << selected.err;
  EXPECT_TRUE(selected.out.contains("Aggregate COUNT(*)"));
  EXPECT_FALSE(selected.out.contains("RowCount"));
  EXPECT_EQ(selected.err,
            "antb1: setting=1 knob=metadata_count scope=local outcome=applied "
            "disposition=retained site=CountStarToRowCount attempt=1 trial=0 run=0\n");
  const auto trace = ReadFile(anonymous);
  EXPECT_TRUE(trace.contains(R"("rule":"finish")"));
  EXPECT_FALSE(trace.contains(":v1:"));
  EXPECT_FALSE(trace.contains(R"("off")"));

  // With the rewrite disabled, later scan pruning changes the subtree's address.
  std::smatch final_id;
  ASSERT_TRUE(std::regex_search(selected.out, final_id,
                                std::regex(R"(\[address=(Aggregate:v1:[0-9a-f]{32})\])")));
  ASSERT_NE(final_id[1].str(), aggregate[1].str());
  const auto stale = "metadata_count@" + final_id[1].str() + "=off";
  const auto warning = Invoke({"explain", "--table", table, "-c", sql, "--set", stale});
  ASSERT_EQ(warning.code, kExitOk) << warning.err;
  EXPECT_EQ(warning.out, normal.out);
  EXPECT_TRUE(warning.err.contains(
      "warning: setting=1 knob=metadata_count scope=local outcome=unresolved"));
  EXPECT_FALSE(warning.err.contains(":v1:"));
  const auto strict = Invoke(
      {"explain", "--physical", "--table", table, "-c", sql, "--set", stale, "--knobs-strict"});
  EXPECT_EQ(strict.code, kExitQueryError);
  EXPECT_TRUE(strict.out.empty());
  EXPECT_TRUE(strict.err.contains("outcome=unresolved"));
  EXPECT_FALSE(strict.err.contains("warning"));
  EXPECT_FALSE(strict.err.contains(":v1:"));

  const auto alias = local + "~" + limit[1].str() + "/0=auto";
  const auto restored = Invoke(
      {"explain", "--table", table, "-c", sql, "--set", "metadata_count=off", "--set", alias});
  ASSERT_EQ(restored.code, kExitOk) << restored.err;
  EXPECT_EQ(restored.out, normal.out);
  EXPECT_TRUE(restored.err.contains("setting=2 knob=metadata_count scope=local outcome=applied"));
  EXPECT_FALSE(restored.err.contains(":v1:"));
  const auto duplicate = Invoke({"explain", "--addresses", "--table", table, "-c", sql, "--set",
                                 local + "=off", "--set", alias, "--knobs-strict"});
  EXPECT_EQ(duplicate.code, kExitUsage);
  EXPECT_TRUE(duplicate.out.empty());
  EXPECT_TRUE(duplicate.err.contains("usage error"));
  EXPECT_FALSE(duplicate.err.contains(":v1:"));
}

TEST_F(CliTest, PlannerAndExecutionKnobsReportOriginalOrdinalsAndSeparateRuns) {
  const std::string sql = "SELECT COUNT(*) FROM t";
  const auto table = "t=" + path_;
  const auto plain = Invoke({"query", "--table", table, "-c", sql, "--format", "json"});
  ASSERT_EQ(plain.code, kExitOk) << plain.err;
  const std::string execution =
      R"({"setting":1,"knob":"probe_row_filter","scope":"global","outcome":"unread",)"
      R"("disposition":"retained","site":"KeyScanOf","attempt":1,"trial":0,"run":1,"warning":true})";
  const std::string planner =
      R"({"setting":2,"knob":"metadata_count","scope":"global","outcome":"applied",)"
      R"("disposition":"retained","site":"CountStarToRowCount","attempt":1,"trial":0,)"
      R"("run":0,"warning":false})";
  const std::string sharing =
      R"({"setting":3,"knob":"shared_subplans","scope":"global","outcome":"unread",)"
      R"("disposition":"retained","site":"MaterializableSubPlans","attempt":1,"trial":0,)"
      R"("run":1,"warning":true})";
  for (const bool analyze : {false, true}) {
    std::vector<std::string> args{analyze ? "explain" : "query",
                                  "--table",
                                  table,
                                  "-c",
                                  sql,
                                  "--format",
                                  "json",
                                  "--set",
                                  "probe_row_filter=off",
                                  "--set",
                                  "metadata_count=off",
                                  "--set",
                                  "shared_subplans=off"};
    if (analyze) {
      args.emplace_back("--analyze");
    }
    const auto result = Invoke(args);
    ASSERT_EQ(result.code, kExitOk) << result.err;
    if (analyze) {
      EXPECT_TRUE(result.out.contains("Aggregate")) << result.out;
    } else {
      EXPECT_EQ(result.out, plain.out);
    }
    EXPECT_TRUE(result.err.starts_with(R"({"knobs":[)"));
    EXPECT_TRUE(result.err.contains(execution)) << result.err;
    EXPECT_TRUE(result.err.contains(planner)) << result.err;
    EXPECT_TRUE(result.err.contains(sharing)) << result.err;
    EXPECT_EQ(std::ranges::count(result.err, '\n'), 1);
    args.emplace_back("--knobs-strict");
    const auto strict = Invoke(args);
    EXPECT_EQ(strict.code, kExitQueryError);
    EXPECT_TRUE(strict.out.empty());
    EXPECT_TRUE(strict.err.starts_with(R"({"error":{"kind":"execution")"));
    EXPECT_TRUE(strict.err.contains(planner)) << strict.err;
    EXPECT_FALSE(strict.err.contains(R"("warning":true)"));
    EXPECT_EQ(std::ranges::count(strict.err, '\n'), 1);
  }
}

TEST_F(CliTest, KnobsRoundTripJoinSelectorAndRejectDuplicateTargetsAtResolution) {
  const std::string sql = "SELECT a.EventDate FROM t a JOIN t b ON a.EventDate=b.EventDate";
  const auto table = "t=" + path_;
  const auto logical = Invoke({"explain", "--addresses", "--table", table, "-c", sql});
  ASSERT_EQ(logical.code, kExitOk) << logical.err;
  std::smatch join;
  std::smatch project;
  ASSERT_TRUE(
      std::regex_search(logical.out, join, std::regex(R"(\[address=(Join:v1:[0-9a-f]{32})\])")))
      << logical.out;
  ASSERT_TRUE(std::regex_search(logical.out, project,
                                std::regex(R"(\[address=(Project:v1:[0-9a-f]{32})\])")))
      << logical.out;
  const auto local = "probe_row_filter@" + join[1].str();
  const auto run = Invoke({"query", "--table", table, "-c", sql, "--set", local + "=off"});
  ASSERT_EQ(run.code, kExitOk) << run.err;
  EXPECT_EQ(run.out, Invoke({"query", "--table", table, "-c", sql}).out);
  EXPECT_EQ(run.err,
            "antb1: warning: setting=1 knob=probe_row_filter scope=local outcome=unread "
            "disposition=retained site=KeyScanOf attempt=1 trial=0 run=1\n");
  const auto repeated = Invoke(
      {"query", "--table", table, "-c", sql + " UNION ALL " + sql, "--set", local + "=auto"});
  ASSERT_EQ(repeated.code, kExitOk) << repeated.err;
  EXPECT_TRUE(repeated.err.contains("outcome=ambiguous")) << repeated.err;
  EXPECT_FALSE(repeated.err.contains(":v1:"));

  const auto alias = local + "~" + project[1].str() + "/0=auto";
  const auto conflict = Invoke({"query", "--table", table, "-c", sql, "--format", "json", "--set",
                                local + "=off", "--set", alias, "--knobs-strict"});
  EXPECT_EQ(conflict.code, kExitUsage);
  EXPECT_TRUE(conflict.out.empty());
  EXPECT_TRUE(conflict.err.starts_with(R"({"error":{"kind":"usage")")) << conflict.err;
  EXPECT_FALSE(conflict.err.contains(":v1:"));
  EXPECT_EQ(std::ranges::count(conflict.err, '\n'), 1);

  const auto file = WriteFile("join.sql", sql + "\n");
  const auto bench = Invoke({"bench", "--queries", file, "--table", table, "--out", "-", "--set",
                             local + "=off", "--set", alias});
  EXPECT_EQ(bench.code, kExitUsage);
  EXPECT_TRUE(bench.out.empty());
  EXPECT_TRUE(bench.err.contains("usage error"));
  EXPECT_FALSE(bench.err.contains(":v1:"));
}

TEST_F(CliTest, TraceExplainsTheSharedProducerRefusalWithoutExportingKeys) {
  const std::string sql =
      "WITH private_group AS (SELECT EventDate AS private_key, COUNT(*) AS n FROM private_table "
      "WHERE EventDate > 12345 GROUP BY EventDate) "
      "SELECT COUNT(*) FROM private_group a JOIN private_group b ON a.private_key=b.private_key";
  const auto table = "private_table=" + path_;
  const auto run = Invoke({"query", "--format", "json", "-c", sql, "--table", table});
  ASSERT_EQ(run.code, kExitOk) << run.err;
  const auto file = (dir_ / "reuse.jsonl").string();
  const auto traced = Invoke({"query", "--format", "json", "-c", sql, "--table", table, "--trace",
                              "decisions", "--trace-out", file});
  ASSERT_EQ(traced.code, run.code) << traced.err;
  EXPECT_EQ(traced.out, run.out);
  EXPECT_EQ(traced.err, run.err);
  const auto data = ReadFile(file);
  EXPECT_NE(
      data.find(R"("phase":"sharing","rule":"collect","outcome":"applied","reason":"equivalent")"),
      std::string::npos);
  EXPECT_NE(data.find(R"("rule":"group_mapping","outcome":"applied","reason":"widest")"),
            std::string::npos);
  EXPECT_NE(data.find(R"("rule":"result","outcome":"rejected","reason":"small_input")"),
            std::string::npos);
  EXPECT_NE(data.find(R"("rule":"select_producer","outcome":"rejected","reason":"no_strategy")"),
            std::string::npos);
  for (const auto* secret :
       {"private_group", "private_key", "private_table", "EventDate", "parquet"}) {
    EXPECT_EQ(data.find(secret), std::string::npos);
  }
  // Restrict the literal check to decision evidence. A duration can contain any digits.
  EXPECT_FALSE(std::regex_search(data, std::regex(R"("evidence":\{[^}]*:12345[,}])")));
}

TEST_F(CliTest, TraceJoinTimelineOmitsPrivateLabelsUnlessExplicitlyRequested) {
  const std::string sql =
      "SELECT a.EventDate FROM t a JOIN t b ON a.EventDate=b.EventDate "
      "WHERE EXISTS (SELECT 1 FROM t c WHERE c.EventDate=a.EventDate)";
  const auto table = "t=" + path_;
  const auto timeline = Invoke(
      {"explain", "--table", table, "-c", sql, "--trace", "search", "--trace-plans", "changed"});
  ASSERT_EQ(timeline.code, kExitOk) << timeline.err;
  EXPECT_NE(timeline.err.find("region 1 "), std::string::npos);
  EXPECT_NE(timeline.err.find(" build="), std::string::npos);
  EXPECT_NE(timeline.err.find(" estimated_rows="), std::string::npos);
  EXPECT_EQ(timeline.err.find("EventDate"), std::string::npos);
  EXPECT_FALSE(timeline.err.contains(" stable_id="));

  const auto file = (dir_ / "private.jsonl").string();
  const auto full = Invoke({"explain", "--table", table, "-c", sql, "--trace", "search",
                            "--trace-plans", "changed", "--trace-full", "--trace-out", file});
  ASSERT_EQ(full.code, kExitOk) << full.err;
  EXPECT_EQ(full.out, timeline.out);
  EXPECT_TRUE(full.err.empty());
  const auto data = ReadFile(file);
  EXPECT_NE(data.find(R"("detail":)"), std::string::npos);
  EXPECT_NE(data.find("EventDate"), std::string::npos);
  EXPECT_NE(data.find(R"("rule":"hyperedge")"), std::string::npos);
}

TEST_F(CliTest, TraceLimitsDetailButAlwaysReportsCompletion) {
  const auto table = "t=" + path_;
  const auto plain = Invoke({"query", "--table", table, "-c", "SELECT COUNT(*) FROM t"});
  const auto limited = Invoke({"query", "--table", table, "-c", "SELECT COUNT(*) FROM t", "--trace",
                               "search", "--trace-limit", "2", "--trace-plans", "all"});
  ASSERT_EQ(limited.code, kExitOk) << limited.err;
  EXPECT_EQ(limited.out, plain.out);
  EXPECT_NE(limited.err.find("finish applied (truncated)"), std::string::npos);
  EXPECT_EQ(limited.err.find("dropped=0"), std::string::npos);
  const auto failure = Invoke(
      {"explain", "--table", table, "-c", "SELECT nothing_here FROM t", "--trace", "decisions"});
  EXPECT_EQ(failure.code, kExitQueryError);
  EXPECT_NE(failure.err.find("finish failed"), std::string::npos);
}

TEST_F(CliTest, TraceIncludesRejectedAlternativesAndUnionPruning) {
  const auto table = "t=" + path_;
  const std::string sql =
      "SELECT tag FROM (SELECT 1 AS tag FROM t UNION ALL SELECT 2 AS tag FROM t) u WHERE tag = 1";
  const auto run = Invoke({"explain", "--table", table, "--trace", "decisions", "--trace-rule",
                           "union_branch", "-c", sql});
  ASSERT_EQ(run.code, kExitOk) << run.err;
  EXPECT_NE(run.err.find("union_branch applied (never_true)"), std::string::npos);
  EXPECT_NE(run.err.find("union_branch applied (always_true)"), std::string::npos);
  EXPECT_EQ(run.err.find("scan_columns"), std::string::npos);
}

TEST_F(CliTest, TraceRejectsEmptyOutputAndReportsTimelineFailure) {
  const auto table = "t=" + path_;
  const auto empty =
      Invoke({"explain", "--table", table, "-c", "SELECT 'private_sentinel' FROM t", "--trace",
              "summary", "--trace-plans", "all", "--trace-full", "--trace-out", ""});
  EXPECT_EQ(empty.code, kExitUsage);
  EXPECT_EQ(empty.err.find("private_sentinel"), std::string::npos);
  const auto queries = WriteFile("cases.sql", "SELECT EventDate FROM t");
  EXPECT_EQ(Invoke({"bench", "--queries", queries, "--table", table, "--out", "-", "--trace",
                    "summary", "--trace-out", ""})
                .code,
            kExitUsage);

  for (const std::string command : {"query", "explain", "analyze"}) {
    SCOPED_TRACE(command);
    std::vector<std::string> args{
        "antb1", command == "query" ? "query" : "explain", "--table", table, "--trace", "summary"};
    if (command == "analyze") {
      args.emplace_back("--analyze");
    }
    args.emplace_back("-c");
    args.emplace_back("SELECT EventDate FROM t");
    std::istringstream input;
    std::ostringstream result;
    std::ostream broken(nullptr);
    EXPECT_EQ(RunCli(args, input, result, broken), kExitIo);
    // When both fail the query error takes precedence.
    args.back() = "SELECT missing_column FROM t";
    EXPECT_EQ(RunCli(args, input, result, broken), kExitQueryError);
  }
}

TEST_F(CliTest, TraceProtectsJsonErrorsAndMissingInputFiles) {
  const auto json = Invoke({"query", "--format", "json", "--trace", "decisions", "--table",
                            "t=" + path_, "-c", "SELECT missing FROM t"});
  EXPECT_EQ(json.code, kExitUsage);
  EXPECT_TRUE(json.err.starts_with(R"({"error":)"));
  const auto invalid = Invoke({"query", "--table", "t=" + path_, "-c", "SELECT EventDate FROM t",
                               "--format", "json", "--trace", "summary", "--trace-out",
                               (dir_ / "invalid.jsonl").string(), "--trace-full"});
  EXPECT_EQ(invalid.code, kExitUsage);
  EXPECT_TRUE(invalid.err.starts_with(R"({"error":)"));
  const auto file = (dir_ / "missing").string();
  const auto bad_path = Invoke({"query", "--format", "json", "--trace", "summary", "--trace-out",
                                (dir_ / "missing" / "trace.jsonl").string(), "--table",
                                "t=" + path_, "-c", "SELECT EventDate FROM t"});
  EXPECT_EQ(bad_path.code, kExitIo);
  EXPECT_TRUE(bad_path.err.starts_with(R"({"error":)"));
  const auto missing = Invoke({"bench", "--queries", file, "--table", "t=" + path_, "--out", "-",
                               "--trace", "decisions", "--trace-out", file});
  EXPECT_EQ(missing.code, kExitIo);
  EXPECT_FALSE(fs::exists(file));
  const auto report = (dir_ / "report").string();
  fs::create_symlink(file, report);
  const auto alias =
      Invoke({"bench", "--queries", WriteFile("test.sql", "SELECT EventDate FROM t"), "--table",
              "t=" + path_, "--out", report, "--trace", "decisions", "--trace-out", file});
  EXPECT_EQ(alias.code, kExitUsage);
}

TEST_F(CliTest, TraceWorkloadKeepsFailedTriesSeparateAndAnonymous) {
  const auto queries =
      WriteFile("cases.sql", "SELECT EventDate FROM t\nSELECT private_column FROM t\n");
  const auto file = (dir_ / "trace.jsonl").string();
  const auto table = "t=" + path_;
  const auto hooks = FakeHooks(std::make_shared<int>(0));
  const auto run = Invoke({"bench", "--queries", queries, "--table", table, "--tries", "2", "--out",
                           "-", "--trace", "decisions", "--trace-out", file},
                          "", hooks);
  ASSERT_EQ(run.code, kExitOk) << run.err;
  const auto data = ReadFile(file);
  EXPECT_NE(data.find(R"("query_id":1,"try_id":2)"), std::string::npos);
  EXPECT_NE(data.find(R"("query_id":2,"try_id":1)"), std::string::npos);
  EXPECT_NE(data.find(R"("rule":"finish","outcome":"failed")"), std::string::npos);
  EXPECT_EQ(data.find("private_column"), std::string::npos);
  EXPECT_EQ(data.find("EventDate"), std::string::npos);
  EXPECT_EQ(run.out.find("event_id"), std::string::npos);
  for (const auto* key :
       {R"("node":)", R"("kind":)", R"("actual_rows":)", R"("rows":)", R"("columns":)",
        R"("cost":)", R"("operator_id":)", R"("definitions":)", R"("needed_above":)"}) {
    EXPECT_EQ(data.find(key), std::string::npos) << key;
  }
  EXPECT_EQ(Invoke({"bench", "--queries", queries, "--table", table, "--out", "-", "--trace",
                    "decisions", "--trace-plans", "changed", "--trace-out", file + "3"})
                .code,
            kExitUsage);
  EXPECT_EQ(Invoke({"bench", "--queries", queries, "--table", table, "--out", "-", "--trace",
                    "search", "--trace-out", file + "4"})
                .code,
            kExitUsage);
  EXPECT_EQ(Invoke({"bench", "--queries", queries, "--table", table, "--out", "-", "--trace",
                    "decisions", "--trace-full", "--trace-out", file + "2"})
                .code,
            kExitUsage);
}

TEST_F(CliTest, TraceRegionAgreesWithDiagnosticsForTheSelectedTry) {
  const auto queries =
      WriteFile("checks.sql",
                "SELECT a.EventDate FROM t a JOIN t b ON a.EventDate=b.EventDate "
                "WHERE EXISTS (SELECT 1 FROM t c WHERE c.EventDate=a.EventDate)\n");
  const auto file = (dir_ / "workload.jsonl").string();
  const auto run = Invoke({"bench",
                           "--queries",
                           queries,
                           "--table",
                           "t=" + path_,
                           "--tries",
                           "2",
                           "--threads",
                           "1",
                           "--plan-stats",
                           "--join-search-details",
                           "--out",
                           "-",
                           "--trace",
                           "decisions",
                           "--trace-query",
                           "1",
                           "--trace-try",
                           "2",
                           "--trace-region",
                           "1",
                           "--trace-out",
                           file});
  ASSERT_EQ(run.code, kExitOk) << run.err;
  const auto data = ReadFile(file);
  EXPECT_FALSE(data.contains(R"("try_id":1)"));
  EXPECT_TRUE(data.contains(R"("try_id":2)"));
  constexpr std::string_view kReason = "cheaper_plan_found";
  EXPECT_TRUE(run.out.contains(std::format(R"("reason": "{}")", kReason)));
  const auto label = std::format(R"("rule":"region","outcome":"applied","reason":"{}")", kReason);
  const auto first = data.find(label);
  ASSERT_NE(first, std::string::npos) << data;
  EXPECT_EQ(data.find(label, first + 1), std::string::npos);
  EXPECT_FALSE(data.contains("best_cost"));
  EXPECT_FALSE(data.contains("hyperedges"));
}

TEST_F(CliTest, DPhypCanMoveAnUnnestedSemiBeforeFanout) {
  // Every row has the same date. Probing the existence test three times
  // costs less than probing it after the inner join makes nine copies.
  const std::string sql =
      "SELECT a.EventDate FROM t a JOIN t b ON a.EventDate = b.EventDate "
      "WHERE EXISTS (SELECT 1 FROM t c WHERE c.EventDate = a.EventDate)";
  const auto run = [&](const std::string& command, const std::string& mode) {
    std::vector<std::string> args{command, "--threads", "1", "-c", sql, "--table", "t=" + path_};
    if (!mode.empty()) {
      args.insert(args.end(), {"--join-order", mode});
    }
    return Invoke(args);
  };
  const auto original = run("explain", "");
  ASSERT_EQ(original.code, kExitOk) << original.err;
  const auto rows = run("query", "");
  ASSERT_EQ(rows.code, kExitOk) << rows.err;
  for (const auto* mode : {"cost", "dpccp", "dphyp"}) {
    SCOPED_TRACE(mode);
    const auto plan = run("explain", mode);
    ASSERT_EQ(plan.code, kExitOk) << plan.err;
    if (std::string_view(mode) != "dpccp") {
      EXPECT_EQ(plan.out, original.out);
      ASSERT_TRUE(plan.out.contains("Join SEMI")) << plan.out;
      EXPECT_LT(plan.out.find("Join INNER"), plan.out.find("Join SEMI")) << plan.out;
    } else {
      ASSERT_TRUE(plan.out.contains("Join INNER")) << plan.out;
      EXPECT_LT(plan.out.find("Join SEMI"), plan.out.find("Join INNER")) << plan.out;
    }
    const auto result = run("query", mode);
    ASSERT_EQ(result.code, kExitOk) << result.err;
    EXPECT_EQ(result.out, rows.out);
  }
  EXPECT_EQ(run("explain", "0").code, kExitUsage);
  EXPECT_EQ(run("query", "unknown").code, kExitUsage);
}

TEST_F(CliTest, DPhypPreservesTheNestedUnnestingRefusalAndItsSpan) {
  const std::string sql =
      "SELECT a.EventDate FROM t a WHERE EXISTS (SELECT 1 FROM t b WHERE b.EventDate = a.EventDate "
      "AND EXISTS (SELECT 1 FROM t c WHERE c.EventDate < b.EventDate GROUP BY c.EventDate))";
  const auto run = [&](const std::string& mode) {
    return Invoke(
        {"query", "--threads", "1", "--join-order", mode, "--table", "t=" + path_, "-c", sql});
  };
  const auto control = run("dpccp");
  ASSERT_EQ(control.code, kExitUnsupported) << control.err;
  EXPECT_TRUE(control.err.contains("unsupported error: a correlated EXISTS")) << control.err;
  EXPECT_TRUE(control.err.contains("^^^^^^")) << control.err;
  const auto searched = run("dphyp");
  EXPECT_EQ(searched.code, control.code);
  EXPECT_EQ(searched.err, control.err);
}

void WriteDistinctKeys(const std::string& join_path) {
  arrow::Int64Builder keys;
  ASSERT_TRUE(keys.AppendValues({0, 1, 2}).ok());
  const auto table = arrow::Table::Make(arrow::schema({arrow::field("k", arrow::int64())}),
                                        {keys.Finish().ValueOrDie()});
  const auto output = arrow::io::FileOutputStream::Open(join_path).ValueOrDie();
  ASSERT_TRUE(parquet::arrow::WriteTable(*table, arrow::default_memory_pool(), output, 3).ok());
  ASSERT_TRUE(output->Close().ok());
}

TEST_F(CliTest, DefaultBuildSideRatioMatchesOneAndAllowsThePreviousThreshold) {
  const auto join_path = (dir_ / "join-ratio.parquet").string();
  ASSERT_NO_FATAL_FAILURE(WriteDistinctKeys(join_path));
  const std::string sql =
      "SELECT COUNT(*) FROM t a, t b, t c "
      "WHERE a.k = b.k AND b.k = c.k AND a.k = 1";
  for (const bool physical : {false, true}) {
    std::vector<std::string> args = {"explain", "--threads", "1",       "--join-order",  "greedy",
                                     "-c",      sql,         "--table", "t=" + join_path};
    if (physical) {
      args.emplace_back("--physical");
    }
    const auto implicit = Invoke(args);
    ASSERT_EQ(implicit.code, kExitOk) << implicit.err;
    args.insert(args.end(), {"--build-side-ratio", "1"});
    const auto one = Invoke(args);
    ASSERT_EQ(one.code, kExitOk) << one.err;
    EXPECT_EQ(implicit.out, one.out);
    args.back() = "4";
    const auto previous = Invoke(args);
    ASSERT_EQ(previous.code, kExitOk) << previous.err;
    EXPECT_NE(implicit.out, previous.out);
    EXPECT_NE(implicit.out.find("build=left"), std::string::npos);
    EXPECT_EQ(previous.out.find("build=left"), std::string::npos);
  }
}

TEST_F(CliTest, JsonPlacesTheBuildOnTheCorrespondingSideOfItsHashJoin) {
  // DPccp keeps x on the left. With three rows in x and six in y, the ratio
  // changes the build side while the aggregate still prepares the build.
  const auto x = (dir_ / "x.parquet").string();
  const auto y1 = (dir_ / "y1.parquet").string();
  const auto y2 = (dir_ / "y2.parquet").string();
  ASSERT_NO_FATAL_FAILURE(WriteDistinctKeys(x));
  fs::copy_file(x, y1);
  fs::copy_file(x, y2);
  const auto table_y = std::format("y={},{}", y1, y2);
  for (const auto* mode : {"--physical", "--analyze"}) {
    for (const bool left : {true, false}) {
      SCOPED_TRACE(mode);
      SCOPED_TRACE(left);
      const auto run =
          Invoke({"explain", mode, "--threads", "1", "--format", "json", "--join-order", "dpccp",
                  "--build-side-ratio", left ? "1" : "4", "--table", "x=" + x, "--table", table_y,
                  "-c", "SELECT COUNT(*) FROM x JOIN y ON x.k = y.k"});
      ASSERT_EQ(run.code, kExitOk) << run.err;
      const auto join =
          run.out.find(left ? R"("name":"HashJoin","detail":"Join INNER build=left )"
                            : R"("name":"HashJoin","detail":"Join INNER build=right )");
      ASSERT_NE(join, std::string::npos) << run.out;
      const auto inputs = run.out.find(R"("inputs":[)", join);
      ASSERT_NE(inputs, std::string::npos);
      const auto children = std::string_view(run.out).substr(inputs);
      // Check the sibling boundary too. A build on the aggregate would have
      // another closing array and object between the probe and the build.
      if (left) {
        EXPECT_TRUE(children.starts_with(
            R"("inputs":[{"name":"HashBuild","detail":"Join INNER build=left )"));
        EXPECT_TRUE(children.contains(R"("inputs":[]}]},{"name":"Scan","detail":"Scan table=y )"));
      } else {
        EXPECT_TRUE(children.starts_with(R"("inputs":[{"name":"Scan","detail":"Scan table=x )"));
        EXPECT_TRUE(children.contains(
            R"("inputs":[]},{"name":"HashBuild","detail":"Join INNER build=right )"));
      }
    }
  }
}

TEST_F(CliTest, SqlFromStdinAndFile) {
  auto r = Invoke({"query", "-c", "-", "--table", "t=" + path_, "--format", "csv"},
                  "SELECT COUNT(*) FROM t");
  EXPECT_EQ(r.code, kExitOk) << r.err;
  EXPECT_EQ(r.out, "count_star()\n3\n");
  const auto sql_file = (dir_ / "q.sql").string();
  std::ofstream(sql_file) << "SELECT COUNT(*) FROM '" << path_ << "';\n";
  r = Invoke({"query", "-f", sql_file, "--format", "csv"});
  EXPECT_EQ(r.code, kExitOk) << r.err;
  EXPECT_EQ(r.out, "count_star()\n3\n");
}

TEST_F(CliTest, UnsupportedQueryExits4WithCaret) {
  constexpr auto kRecursive =
      "WITH RECURSIVE countdown(n) AS (SELECT COUNT(*) FROM (SELECT * FROM u LIMIT 3) AS seed "
      "UNION ALL SELECT n - 1 FROM countdown WHERE n > 0) SELECT COUNT(*) FROM countdown";
  // Exit code 4, not 1: unsupported SQL is rejected before any name is resolved, and table u
  // is not registered.
  auto r = Invoke({"query", "-c", kRecursive, "--table", "t=" + path_});
  EXPECT_EQ(r.code, kExitUnsupported);
  EXPECT_NE(r.err.find("unsupported error"), std::string::npos) << r.err;
  EXPECT_NE(r.err.find("^^^^"), std::string::npos) << r.err;
  // DISTINCT in an aggregate other than COUNT: exit code 4 too, pointing at DISTINCT and its
  // column.
  r = Invoke({"query", "-c", "SELECT SUM(DISTINCT x) FROM t", "--table", "t=" + path_});
  EXPECT_EQ(r.code, kExitUnsupported);
  EXPECT_NE(r.err.find("SUM(DISTINCT ...) is not supported"), std::string::npos) << r.err;
  EXPECT_NE(r.err.find("^^^^^^^^"), std::string::npos) << r.err;
  // A LEFT JOIN is answered, with a key or without (ADR 0040), but a RIGHT JOIN exits 4 at its
  // connector: the whole rendering, caret included.
  r = Invoke({"query", "-c",
              "SELECT COUNT(*) FROM t RIGHT JOIN t AS u ON t.EventDate = u.EventDate", "--table",
              "t=" + path_});
  EXPECT_EQ(r.code, kExitUnsupported);
  EXPECT_EQ(r.err,
            "antb1: unsupported error: RIGHT JOIN is not supported; see docs/sql-subset.md\n"
            "  at line 1, column 24\n"
            "  SELECT COUNT(*) FROM t RIGHT JOIN t AS u ON t.EventDate = u.EventDate\n"
            "                         ^^^^^\n");
  // An inner join binds, so its tables are resolved: a missing one is a bind error, exit code 1.
  r = Invoke({"query", "-c", "SELECT COUNT(*) FROM a JOIN b ON a.k = b.k"});
  EXPECT_EQ(r.code, kExitQueryError);
  EXPECT_EQ(r.err,
            "antb1: bind error: table 'a' does not exist\n"
            "  at line 1, column 22\n"
            "  SELECT COUNT(*) FROM a JOIN b ON a.k = b.k\n"
            "                       ^\n");
  // A derived table and a WITH list bind from J4 on, so their tables are resolved: a missing one
  // is a bind error inside the sub-plan, at its own name and not at the '(' or the WITH.
  r = Invoke({"query", "-c", "SELECT COUNT(*) FROM (SELECT a FROM u) AS s(x)"});
  EXPECT_EQ(r.code, kExitQueryError);
  EXPECT_EQ(r.err,
            "antb1: bind error: table 'u' does not exist\n"
            "  at line 1, column 37\n"
            "  SELECT COUNT(*) FROM (SELECT a FROM u) AS s(x)\n"
            "                                      ^\n");
  r = Invoke({"query", "-c", "WITH c AS (SELECT a FROM u)\nSELECT COUNT(*) FROM c"});
  EXPECT_EQ(r.code, kExitQueryError);
  EXPECT_EQ(r.err,
            "antb1: bind error: table 'u' does not exist\n"
            "  at line 1, column 26\n"
            "  WITH c AS (SELECT a FROM u)\n"
            "                           ^\n");
  // A duplicate CTE name is a syntax error (exit code 1), as in DuckDB.
  r = Invoke(
      {"query", "-c", "WITH c AS (SELECT a FROM u), C AS (SELECT a FROM u) SELECT a FROM c"});
  EXPECT_EQ(r.code, kExitQueryError);
  EXPECT_NE(r.err.find("duplicate CTE name in the WITH list"), std::string::npos) << r.err;
  // A word that DuckDB reads as a join is never an alias: exit code 4 at the word.
  r = Invoke(
      {"query", "-c", "SELECT COUNT(*) FROM t semi JOIN u ON t.k = u.k", "--table", "t=" + path_});
  EXPECT_EQ(r.code, kExitUnsupported);
  EXPECT_NE(r.err.find("SEMI JOIN is not supported"), std::string::npos) << r.err;
}

TEST_F(CliTest, JsonErrorObject) {
  for (auto args : std::vector<std::vector<std::string>>{
           {"query"}, {"explain"}, {"explain", "--physical"}, {"explain", "--analyze"}}) {
    SCOPED_TRACE(::testing::PrintToString(args));
    args.insert(args.end(),
                {"--threads", "1", "-c", "SELECT COUNT(*) FROM nope", "--format", "json"});
    const auto r = Invoke(std::move(args));
    EXPECT_EQ(r.code, kExitQueryError);
    EXPECT_TRUE(r.out.empty());
    EXPECT_EQ(r.err,
              "{\"error\":{\"kind\":\"bind\",\"message\":\"table 'nope' does not exist\","
              "\"offset\":21,\"length\":4,\"line\":1,\"column\":22}}\n");
  }
}

// The error object stays valid UTF-8 JSON when the SQL holds ill-formed UTF-8 (here an overlong
// NUL in a quoted identifier), escaped like --format json values.
TEST_F(CliTest, JsonErrorObjectEscapesIllFormedUtf8) {
  const std::string sql =
      "SELECT \"a\xC0\x80"
      "b\" FROM t";
  auto r = Invoke({"query", "-c", sql, "--table", "t=" + path_, "--format", "json"});
  EXPECT_EQ(r.code, kExitQueryError);
  EXPECT_NE(r.err.find(R"("message":"column 'a\\xc0\\x80b' does not exist")"), std::string::npos)
      << r.err;
  EXPECT_EQ(r.err.find('\xC0'), std::string::npos) << r.err;
}

TEST_F(CliTest, WorkspaceRegistersGlobsAndRetriesInTheSameSession) {
  using tui::Key;
  constexpr tui::Size kWide{.rows = 24, .columns = 120};
  const auto second = (dir_ / "second.parquet").string();
  fs::copy_file(path_, second);
  const auto bytes = fs::file_size(path_) + fs::file_size(second);
  const auto size = bytes < 1000 ? std::format("{}B", bytes)
                                 : std::format("{:.2g}kB", static_cast<double>(bytes) / 1000);
  const auto totals = "6 rows " + size;
  CliHooks hooks;
  hooks.workspace = [&](const WorkspaceFactory& start) -> arrow::Status {
    ARROW_ASSIGN_OR_RAISE(auto ui, start());
    const auto draw = [&] { return ui->Draw(kWide, true).frame.Render(); };
    const auto key = [&](Key code) { EXPECT_TRUE(ui->Handle({.key = code}, kWide)); };
    EXPECT_TRUE(draw().contains("- First"));
    EXPECT_TRUE(draw().contains(totals));
    EXPECT_TRUE(draw().contains("EventDate"));
    EXPECT_TRUE(draw().contains("DATE"));
    key(Key::kF3);
    EXPECT_TRUE(ui->Handle({.key = Key::kPaste, .text = "first=" + path_}, kWide));
    key(Key::kEnter);
    EXPECT_TRUE(ui->registering());
    EXPECT_TRUE(draw().contains("already registered"));
    key(Key::kHome);  // Long temporary paths scroll the name out of view.
    EXPECT_TRUE(draw().contains("first="));
    EXPECT_TRUE(ui->Handle({.key = Key::kControl, .text = "a", .control = true}, kWide));
    EXPECT_TRUE(
        ui->Handle({.key = Key::kPaste, .text = "order details=" + path_ + "," + second}, kWide));
    key(Key::kEnter);
    EXPECT_FALSE(ui->registering());
    EXPECT_TRUE(draw().contains("- First"));
    EXPECT_TRUE(draw().contains("- order details"));
    const auto both = draw();
    EXPECT_NE(both.find(totals), both.rfind(totals));
    key(Key::kHome);
    key(Key::kLeft);
    EXPECT_TRUE(draw().contains("+ First"));
    EXPECT_TRUE(draw().contains("DATE"));
    key(Key::kDown);
    key(Key::kDown);
    key(Key::kEnter);
    EXPECT_EQ(ui->editor().text(), "\"EventDate\"SELECT");
    EXPECT_TRUE(ui->Handle({.key = Key::kControl, .text = "z", .control = true}, kWide));
    EXPECT_EQ(ui->editor().text(), "SELECT");
    EXPECT_TRUE(ui->Handle({.key = Key::kRight, .shift = true}, kWide));
    EXPECT_EQ(ui->editor().selected(), "S");
    key(Key::kBackTab);
    key(Key::kEnter);
    EXPECT_EQ(ui->editor().text(), "\"EventDate\"ELECT");
    EXPECT_TRUE(ui->editor().selected().empty());
    EXPECT_TRUE(ui->Handle({.key = Key::kControl, .text = "z", .control = true}, kWide));
    EXPECT_EQ(ui->editor().text(), "SELECT");
    EXPECT_EQ(ui->editor().selected(), "S");
    return arrow::Status::OK();
  };
  const auto result =
      Invoke({"tui", "-c", "SELECT", "--threads", "1", "--column-type", "EventDate=DATE", "--table",
              "First=" + (dir_ / "*.parquet").string()},
             "", hooks);
  EXPECT_EQ(result.code, kExitOk) << result.err;
}

TEST_F(CliTest, WorkspaceRunsOnlyTheSelectionAndRecallsWithoutExecution) {
  using tui::Key;
  constexpr tui::Size kWide{.rows = 24, .columns = 120};
  const std::string sql = "SELECT COUNT(*) AS n FROM t";
  const auto draft = sql + "\nSELECT * FROM t";
  int calls = 0;
  CliHooks hooks;
  hooks.seconds = [&] { return 0.125 * calls++; };
  hooks.workspace = [&](const WorkspaceFactory& start) -> arrow::Status {
    ARROW_ASSIGN_OR_RAISE(auto ui, start());
    const auto draw = [&] { return ui->Draw(kWide, false).frame.Render(); };
    const auto key = [&](Key code) { EXPECT_TRUE(ui->Handle({.key = code}, kWide)); };
    EXPECT_TRUE(ui->Handle({.key = Key::kEnd, .shift = true}, kWide));
    EXPECT_EQ(ui->editor().selected(), sql);
    key(Key::kF5);
    EXPECT_TRUE(draw().contains("1 row  1 col  125.00 ms"));
    EXPECT_EQ(ui->editor().selected(), sql);
    key(Key::kEscape);
    key(Key::kF5);
    EXPECT_TRUE(draw().contains("parse error")) << draw();
    EXPECT_FALSE(draw().contains("125.00 ms"));
    key(Key::kF9);
    key(Key::kDown);
    key(Key::kEnter);
    EXPECT_EQ(calls, 4);
    EXPECT_EQ(ui->editor().text(), sql);
    EXPECT_TRUE(draw().contains("parse error"));
    EXPECT_TRUE(draw().contains("[stale]"));
    EXPECT_TRUE(ui->Handle({.key = Key::kControl, .text = "z", .control = true}, kWide));
    EXPECT_EQ(ui->editor().text(), draft);
    return arrow::Status::OK();
  };
  const auto result =
      Invoke({"tui", "--threads", "1", "--table", "t=" + path_, "-c", draft}, "", hooks);
  EXPECT_EQ(result.code, kExitOk) << result.err;
  EXPECT_TRUE(result.out.empty());
  EXPECT_TRUE(result.err.empty());
}

TEST_F(CliTest, WorkspacePaletteTargetsGridSchemaAndEditorFromOtherPanes) {
  using tui::Key;
  constexpr tui::Size kSmall{.rows = 10, .columns = 36};
  tui::Workspace ui("SELECT EventDate FROM t");
  ASSERT_TRUE(ui.Register("t=" + path_).ok());
  const auto run = [&](const std::string& name) {
    EXPECT_TRUE(ui.Handle({.key = Key::kControl, .text = "p", .control = true}, kSmall));
    EXPECT_TRUE(ui.Handle({.key = Key::kPaste, .text = name}, kSmall));
    EXPECT_TRUE(ui.Handle({.key = Key::kEnter}, kSmall));
  };
  run("f5");
  run("last cell");
  run("inspect");
  EXPECT_TRUE(ui.Draw(kSmall, false).frame.Render().contains("Row 3  Col 1"));
  ASSERT_TRUE(ui.Handle({.key = Key::kEscape}, kSmall));
  run("insert identifier");
  EXPECT_TRUE(ui.editor().text().starts_with("\"t\""));
  run("undo");
  EXPECT_EQ(ui.editor().text(), "SELECT EventDate FROM t");
  run("select all");
  EXPECT_EQ(ui.editor().selected(), ui.editor().text());
  ASSERT_TRUE(ui.Handle({.key = Key::kPaste, .text = "SELECT EventDate FROM t LIMIT 0"}, kSmall));
  run("f5");
  EXPECT_TRUE(ui.Draw(kSmall, false).frame.Render().contains("0 rows"));
  run("inspect");
  EXPECT_TRUE(ui.Draw(kSmall, false).frame.Render().contains("No matching commands"));
}

TEST_F(CliTest, WorkspaceScrollsGridAndResetsOnNewSubmission) {
  using tui::Key;
  constexpr tui::Size kSmall{.rows = 10, .columns = 36};
  const std::string name = std::string(42, 'w') + "tail";
  tui::Workspace ui("SELECT EventDate AS " + name + " FROM t");
  ASSERT_TRUE(ui.Register("t=" + path_).ok());
  const auto draw = [&] { return ui.Draw(kSmall, false).frame.Render(); };
  const auto key = [&](Key code) { EXPECT_TRUE(ui.Handle({.key = code}, kSmall)); };
  key(Key::kF5);
  key(Key::kTab);
  EXPECT_TRUE(draw().contains("> Results"));
  EXPECT_TRUE(draw().contains("19000"));
  EXPECT_FALSE(draw().contains("tail"));
  EXPECT_TRUE(draw().contains(std::string(27, 'w') + "..."));
  key(Key::kPageDown);
  EXPECT_TRUE(draw().contains("Row 3/3"));
  key(Key::kEnter);
  EXPECT_TRUE(ui.BusyMessage(Key::kF5, kSmall).empty());
  key(Key::kF5);
  EXPECT_TRUE(draw().contains("Row 3  Col 1  USMALLINT"));
  constexpr tui::Size kWide{.rows = 24, .columns = 96};
  EXPECT_TRUE(ui.Draw(kWide, false).frame.Render().contains(name));
  key(Key::kEscape);
  EXPECT_TRUE(draw().contains("Row 3/3"));
  key(Key::kUp);
  EXPECT_TRUE(draw().contains("Row 2/3"));
  key(Key::kEnd);
  EXPECT_TRUE(draw().contains("Row 3/3"));
  key(Key::kPageUp);
  EXPECT_TRUE(draw().contains("Row 1/3"));
  key(Key::kDown);
  key(Key::kF5);
  EXPECT_TRUE(draw().contains("Row 1/3  Col 1/1"));
  key(Key::kEscape);
  EXPECT_TRUE(ui.Handle({.key = Key::kControl, .text = "a", .control = true}, kSmall));
  EXPECT_TRUE(
      ui.Handle({.key = Key::kPaste, .text = "SELECT '\033[5m' AS x FROM t LIMIT 1"}, kSmall));
  key(Key::kF5);
  EXPECT_TRUE(draw().contains("\\x1B[5m"));
  EXPECT_FALSE(draw().contains("\033[5m"));
}

TEST_F(CliTest, WorkspaceDryPlansKeepTheSqlSelectionAndGridCell) {
  using tui::Key;
  constexpr tui::Size kWide{.rows = 30, .columns = 140};
  const std::string sql = "SELECT EventDate, EventDate AS second_value FROM t";
  CliHooks hooks;
  hooks.workspace = [&](const WorkspaceFactory& start) -> arrow::Status {
    ARROW_ASSIGN_OR_RAISE(auto ui, start());
    const auto press = [&](Key key, bool control = false) {
      EXPECT_TRUE(ui->Handle({.key = key, .control = control}, kWide));
      return ui->Draw(kWide, false).frame.Render();
    };
    EXPECT_TRUE(ui->Handle({.key = Key::kEnd, .shift = true}, kWide));
    press(Key::kF5);
    press(Key::kTab);
    press(Key::kDown);
    EXPECT_TRUE(press(Key::kRight).contains("Row 2/3  Col 2/2"));
    press(Key::kEscape);
    for (const auto key : {Key::kF6, Key::kF8}) {
      EXPECT_TRUE(press(key).contains("Output:"));
      EXPECT_EQ(ui->editor().selected(), sql);
    }
    press(Key::kLeft, true);
    EXPECT_TRUE(press(Key::kLeft, true).contains("19000"));
    EXPECT_TRUE(press(Key::kTab).contains("Row 2/3  Col 2/2"));
    EXPECT_TRUE(press(Key::kEnter).contains("Row 2  Col 2  USMALLINT  second_value"));
    return arrow::Status::OK();
  };
  const auto result =
      Invoke({"tui", "--threads", "1", "--table", "t=" + path_, "-c", sql + "\nunfinished draft"},
             "", hooks);
  EXPECT_EQ(result.code, kExitOk) << result.err;
}

TEST_F(CliTest, WorkspaceSwitchesCachedPlansAfterEditsAndRegistrations) {
  using tui::Key;
  constexpr tui::Size kWide{.rows = 30, .columns = 140};
  const std::string sql = "SELECT COUNT(*) FROM t";
  int calls = 0;
  CliHooks hooks;
  hooks.seconds = [&] { return 0.125 * calls++; };
  hooks.workspace = [&](const WorkspaceFactory& start) -> arrow::Status {
    ARROW_ASSIGN_OR_RAISE(auto ui, start());
    const auto press = [&](Key key, bool control = false) {
      EXPECT_TRUE(ui->Handle({.key = key, .control = control}, kWide));
      return ui->Draw(kWide, false).frame.Render();
    };
    for (const bool edit : {true, false}) {
      for (const auto key : {Key::kF6, Key::kF8, Key::kF7}) {
        const auto plan = press(key);
        EXPECT_TRUE(plan.contains("Output:"));
        EXPECT_FALSE(plan.contains("[stale]"));
      }
      press(Key::kF5);
      if (edit) {
        // A submission while switching tabs would now replace the cached plan with an error.
        EXPECT_TRUE(ui->Handle({.key = Key::kText, .text = "!"}, kWide));
      } else {
        ARROW_RETURN_NOT_OK(ui->Register("other=" + path_));
      }
      const auto before = calls;
      for (const auto* title : {"Explain [stale]", "Physical [stale]", "Analyze [stale]"}) {
        const auto cached = press(Key::kRight, true);
        EXPECT_TRUE(cached.contains(title)) << cached;
        EXPECT_TRUE(cached.contains("Output:"));
      }
      EXPECT_TRUE(press(Key::kRight, true).contains("F10 Debug optimizations"));
      EXPECT_TRUE(press(Key::kRight, true).contains("Results [stale]"));
      EXPECT_EQ(calls, before);
      EXPECT_TRUE(press(Key::kF9).contains("1 / 1"));
      press(Key::kEnter);
      EXPECT_EQ(ui->editor().text(), sql);
    }
    return arrow::Status::OK();
  };
  const auto result =
      Invoke({"tui", "--threads", "1", "--table", "t=" + path_, "-c", sql}, "", hooks);
  EXPECT_EQ(result.code, kExitOk) << result.err;
}

TEST_F(CliTest, WorkspaceReleasesResultsBeforeRunningAndRecoversFromMemoryErrors) {
  // A single-thread metadata count has the same peak in Execute and ExplainAnalyze. Use
  // exactly that budget so retaining the previous result's buffers breaks the second run.
  const std::string sql = "SELECT COUNT(*) FROM t";
  const auto profile = Invoke({"explain", "--analyze", "--format", "json", "--threads", "1",
                               "--table", "t=" + path_, "-c", sql});
  ASSERT_EQ(profile.code, kExitOk) << profile.err;
  std::smatch peak;
  ASSERT_TRUE(
      std::regex_search(profile.out, peak, std::regex(R"("peak_memory_bytes":([1-9][0-9]*))")));

  using tui::Key;
  constexpr tui::Size kWide{.rows = 24, .columns = 120};
  CliHooks hooks;
  hooks.workspace = [&](const WorkspaceFactory& start) -> arrow::Status {
    ARROW_ASSIGN_OR_RAISE(auto ui, start());
    const auto draw = [&] { return ui->Draw(kWide, false).frame.Render(); };
    const auto run = [&] {
      EXPECT_TRUE(ui->Handle({.key = Key::kF5}, kWide));
      return draw();
    };
    const auto replace = [&](const std::string& text) {
      EXPECT_TRUE(ui->Handle({.key = Key::kControl, .text = "a", .control = true}, kWide));
      EXPECT_TRUE(ui->Handle({.key = Key::kPaste, .text = text}, kWide));
    };
    EXPECT_FALSE(draw().contains("count_star()"));
    for (int i = 0; i < 2; ++i) {
      const auto output = run();
      EXPECT_TRUE(output.contains("count_star()")) << output;
      EXPECT_TRUE(output.contains("1 row"));
      EXPECT_TRUE(output.contains("peak"));
    }

    replace("SELECT EventDate FROM t ORDER BY EventDate");
    const auto error = run();
    EXPECT_TRUE(error.contains("memory error")) << error;
    EXPECT_FALSE(error.contains("count_star()"));
    EXPECT_FALSE(error.contains("1 row"));
    replace(sql);
    const auto recovered = run();
    EXPECT_TRUE(recovered.contains("count_star()"));
    EXPECT_FALSE(recovered.contains("memory error"));

    // Analyze needs the same budget as Run, and discards the old grid even on failure.
    const auto back_to_results = [&] {
      EXPECT_TRUE(ui->Handle({.key = Key::kRight, .control = true}, kWide));
      EXPECT_TRUE(draw().contains("F10 Debug optimizations"));
      EXPECT_TRUE(ui->Handle({.key = Key::kRight, .control = true}, kWide));
      EXPECT_TRUE(draw().contains("F5 Run SQL or selection"));
    };
    EXPECT_TRUE(ui->Handle({.key = Key::kF7}, kWide));
    EXPECT_TRUE(draw().contains("Output:"));
    back_to_results();
    EXPECT_TRUE(run().contains("count_star()"));
    replace("SELECT EventDate FROM t ORDER BY EventDate");
    EXPECT_TRUE(ui->Handle({.key = Key::kF7}, kWide));
    EXPECT_TRUE(draw().contains("memory error"));
    EXPECT_FALSE(draw().contains("Output:"));
    back_to_results();
    return arrow::Status::OK();
  };
  const auto result = Invoke({"tui", "--threads", "1", "--memory-limit", peak[1].str(), "--table",
                              "t=" + path_, "-c", sql},
                             "", hooks);
  EXPECT_EQ(result.code, kExitOk) << result.err;
}

TEST_F(CliTest, WorkspaceGridKeepsSettingDiagnosticsAndSelection) {
  constexpr tui::Size kWide{.rows = 24, .columns = 160};
  CliHooks hooks;
  hooks.workspace = [&](const WorkspaceFactory& start) -> arrow::Status {
    ARROW_ASSIGN_OR_RAISE(auto ui, start());
    const auto draw = [&] { return ui->Draw(kWide, false).frame.Render(); };
    EXPECT_TRUE(ui->Handle({.key = tui::Key::kF5}, kWide));
    EXPECT_TRUE(ui->Handle({.key = tui::Key::kTab}, kWide));
    EXPECT_TRUE(ui->Handle({.key = tui::Key::kDown}, kWide));
    const auto grid = draw();
    EXPECT_TRUE(grid.contains("D Settings"));
    EXPECT_TRUE(grid.contains("Row 2/3"));
    EXPECT_TRUE(ui->Handle({.key = tui::Key::kText, .text = "d"}, kWide));
    EXPECT_TRUE(draw().contains("D Grid"));
    EXPECT_TRUE(draw().contains("warning: setting=1 knob=probe_row_filter"));
    EXPECT_TRUE(ui->Handle({.key = tui::Key::kText, .text = "D"}, kWide));
    EXPECT_EQ(draw(), grid);
    return arrow::Status::OK();
  };
  const auto result = Invoke({"tui", "--threads", "1", "--table", "t=" + path_, "-c",
                              "SELECT EventDate FROM t", "--set", "probe_row_filter=off"},
                             "", hooks);
  EXPECT_EQ(result.code, kExitOk) << result.err;
}

TEST_F(CliTest, WorkspaceShowsStrictKnobFailureWithoutReusingItOnParseError) {
  constexpr tui::Size kWide{.rows = 24, .columns = 200};
  CliHooks hooks;
  hooks.workspace = [&](const WorkspaceFactory& start) -> arrow::Status {
    ARROW_ASSIGN_OR_RAISE(auto ui, start());
    const auto run = [&] {
      EXPECT_TRUE(ui->Handle({.key = tui::Key::kF5}, kWide));
      return ui->Draw(kWide, false).frame.Render();
    };
    const auto failure = run();
    EXPECT_TRUE(failure.contains("execution error"));
    EXPECT_TRUE(failure.contains(
        "setting=1 knob=probe_row_filter scope=global outcome=unread disposition=retained"));
    EXPECT_FALSE(failure.contains("warning:"));
    EXPECT_FALSE(failure.contains("count_star()"));
    EXPECT_TRUE(ui->Handle({.key = tui::Key::kControl, .text = "a", .control = true}, kWide));
    EXPECT_TRUE(ui->Handle({.key = tui::Key::kPaste, .text = "SELECT * FROM"}, kWide));
    const auto next = run();
    EXPECT_TRUE(next.contains("parse error"));
    EXPECT_FALSE(next.contains("setting=1"));
    return arrow::Status::OK();
  };
  const auto result =
      Invoke({"tui", "--threads", "1", "--table", "t=" + path_, "-c", "SELECT COUNT(*) FROM t",
              "--knobs-strict", "--set", "probe_row_filter=off"},
             "", hooks);
  EXPECT_EQ(result.code, kExitOk) << result.err;
}

TEST_F(CliTest, WorkspaceIdenticalRecallAndFailedRegistrationKeepResultsFresh) {
  constexpr tui::Size kWide{.rows = 24, .columns = 120};
  CliHooks hooks;
  hooks.workspace = [&](const WorkspaceFactory& start) -> arrow::Status {
    ARROW_ASSIGN_OR_RAISE(auto ui, start());
    const auto draw = [&] { return ui->Draw(kWide, false).frame.Render(); };
    EXPECT_TRUE(ui->Handle({.key = tui::Key::kF5}, kWide));
    EXPECT_TRUE(draw().contains("19000"));
    EXPECT_TRUE(ui->Handle({.key = tui::Key::kF9}, kWide));
    EXPECT_TRUE(ui->Handle({.key = tui::Key::kEnter}, kWide));
    EXPECT_FALSE(draw().contains("stale"));
    EXPECT_TRUE(ui->Register("T=" + path_).IsAlreadyExists());
    EXPECT_FALSE(draw().contains("stale"));
    ARROW_RETURN_NOT_OK(ui->Register("other=" + path_));
    EXPECT_TRUE(draw().contains("stale"));
    EXPECT_TRUE(draw().contains("19000"));
    EXPECT_TRUE(ui->Handle({.key = tui::Key::kF5}, kWide));
    EXPECT_FALSE(draw().contains("stale"));
    EXPECT_TRUE(draw().contains("3 rows  1 col"));
    return arrow::Status::OK();
  };
  const auto result =
      Invoke({"tui", "--threads", "1", "--table", "t=" + path_, "-c", "SELECT EventDate FROM t"},
             "", hooks);
  EXPECT_EQ(result.code, kExitOk) << result.err;
}

TEST_F(CliTest, WorkspaceRejectsInvalidStartupTablesAndOptions) {
  CliHooks hooks;
  int opened = 0;
  hooks.workspace = [&](const WorkspaceFactory& start) {
    ++opened;
    return start().status();
  };
  for (const auto* spec : {"broken", "a=", "a=,", "a=,,"}) {
    EXPECT_EQ(Invoke({"tui", "--table", spec}, "", hooks).code, kExitUsage);
  }
  EXPECT_EQ(opened, 0);
  EXPECT_EQ(Invoke({"tui", "--table", "a=" + path_, "--table", "A=" + path_}, "", hooks).code,
            kExitUsage);
  EXPECT_EQ(Invoke({"tui", "--table", "a=" + path_ + ".missing"}, "", hooks).code, kExitIo);
  EXPECT_EQ(Invoke({"tui", "--threads", "0"}, "", hooks).code, kExitUsage);
  EXPECT_EQ(Invoke({"tui", "--column-type", "bad"}, "", hooks).code, kExitUsage);
  EXPECT_EQ(Invoke({"tui", "--set", "bad"}, "", hooks).code, kExitUsage);
  EXPECT_EQ(opened, 2);  // Only duplicate and missing files require opening the session.
}

TEST_F(CliTest, WorkspaceStartsOnTheRequestedTabWithoutSubmittingSql) {
  constexpr tui::Size kWide{.rows = 24, .columns = 120};
  std::string screen;
  std::string loaded;
  CliHooks hooks;
  hooks.seconds = [] {
    ADD_FAILURE() << "opening the workspace must not submit SQL";
    return 0.0;
  };
  hooks.workspace = [&](const WorkspaceFactory& start) -> arrow::Status {
    ARROW_ASSIGN_OR_RAISE(auto ui, start());
    loaded = ui->editor().text();
    screen = ui->Draw(kWide, false).frame.Render();
    if (ui->registering()) {
      EXPECT_TRUE(ui->Handle({.key = tui::Key::kEscape}, kWide));
      EXPECT_TRUE(ui->Draw(kWide, false).frame.Render().contains("> Schema"));
    }
    return arrow::Status::OK();
  };
  const auto launch = [&](std::vector<std::string> args, std::string_view hint,
                          std::string_view sql = "") {
    screen.clear();
    const auto run = Invoke(std::move(args), "reserved for keys", hooks);
    EXPECT_EQ(run.code, kExitOk) << run.err;
    EXPECT_TRUE(run.out.empty());
    EXPECT_TRUE(run.err.empty());
    EXPECT_EQ(loaded, sql);
    EXPECT_TRUE(screen.contains(hint)) << screen;
  };
  launch({}, "F5 Run SQL or selection");
  launch({"tui"}, "F5 Run SQL or selection");
  launch({"query"}, "F5 Run SQL or selection");
  launch({"explain"}, "F6 Show logical plan");
  launch({"explain", "--physical"}, "F8 Show physical plan");
  launch({"explain", "--analyze"}, "F7 Run SQL and show profile");
  launch({"schema"}, "Add Parquet table");

  const std::string sql = "SELECT EventDate\nFROM t\n";
  const auto file = WriteFile("query.sql", sql);
  launch({"query", "-i"}, "F5 Run SQL or selection");
  launch({"query", "--interactive", "--table", "t=" + path_, "-c", sql}, "F5 Run SQL or selection",
         sql);
  launch({"query", "-i", "-f", file}, "F5 Run SQL or selection", sql);
  launch({"explain", "-i", "-c", "unfinished SQL"}, "F6 Show logical plan", "unfinished SQL");
  launch({"explain", "--physical", "-i", "-f", file}, "F8 Show physical plan", sql);
  launch({"explain", "--analyze", "--interactive", "--file", file}, "F7 Run SQL and show profile",
         sql);
}

TEST_F(CliTest, WorkspaceNoMouseAppliesToAllInteractiveEntriesOnly) {
  CliHooks hooks;
  int opened = 0;
  hooks.workspace = [&](const WorkspaceFactory& start) -> arrow::Status {
    ARROW_ASSIGN_OR_RAISE(auto ui, start());
    ++opened;
    EXPECT_FALSE(ui->mouse_enabled());
    constexpr tui::Size kSize{.rows = 10, .columns = 36};
    ui->Draw(kSize, false);
    const tui::Event button{.key = tui::Key::kMouse, .position = {.row = 9, .column = 20}};
    EXPECT_TRUE(ui->BusyMessage(button, kSize).empty());
    EXPECT_TRUE(ui->Handle(button, kSize));
    EXPECT_TRUE(ui->Handle({.key = tui::Key::kMouse, .position = {.row = 9, .column = 30}}, kSize));
    return arrow::Status::OK();
  };
  EXPECT_EQ(Invoke({"--no-mouse"}, "", hooks).code, kExitOk);
  EXPECT_EQ(Invoke({"--no-mouse=true"}, "", hooks).code, kExitOk);
  for (const auto* command : {"tui", "query", "explain", "schema"}) {
    EXPECT_EQ(Invoke({command, "--no-mouse"}, "", hooks).code, kExitOk) << command;
  }
  EXPECT_EQ(Invoke({"query", "--no-mouse", "-c", "SELECT * FROM t"}, "", hooks).code, kExitUsage);
  EXPECT_EQ(Invoke({"query", "--no-mouse=false", "-c", "SELECT * FROM t"}, "", hooks).code,
            kExitUsage);
  EXPECT_EQ(Invoke({"schema", "--no-mouse", "--table", "t=" + path_}, "", hooks).code, kExitUsage);
  EXPECT_EQ(Invoke({"--no-mouse"}).code, kExitUsage);
  EXPECT_EQ(opened, 6);
}

TEST_F(CliTest, WorkspaceAutomaticEntryKeepsTablesAndSessionOptions) {
  using tui::Key;
  constexpr tui::Size kWide{.rows = 30, .columns = 200};
  CliHooks hooks;
  hooks.workspace = [&](const WorkspaceFactory& start) -> arrow::Status {
    ARROW_ASSIGN_OR_RAISE(auto ui, start());
    const auto draw = [&] { return ui->Draw(kWide, false).frame.Render(); };
    EXPECT_TRUE(draw().contains("F6 Show logical plan"));
    EXPECT_TRUE(draw().contains("DATE"));
    EXPECT_TRUE(ui->Handle({.key = Key::kPaste, .text = "SELECT COUNT(*) FROM t"}, kWide));
    EXPECT_TRUE(ui->Handle({.key = Key::kF6}, kWide));
    const auto logical = draw();
    EXPECT_TRUE(logical.contains("[address="));
    EXPECT_TRUE(logical.contains("Aggregate"));
    EXPECT_FALSE(logical.contains("RowCount table="));
    EXPECT_TRUE(ui->Handle({.key = Key::kF8}, kWide));
    EXPECT_FALSE(draw().contains("[address="));
    return arrow::Status::OK();
  };
  auto run = Invoke({"explain", "--addresses", "--threads", "1", "--table", "t=" + path_,
                     "--column-type", "EventDate=DATE", "--set", "metadata_count=off",
                     "--join-order", "greedy", "--batch-size", "2"},
                    "", hooks);
  EXPECT_EQ(run.code, kExitOk) << run.err;
  hooks.workspace = [&](const WorkspaceFactory& start) -> arrow::Status {
    ARROW_ASSIGN_OR_RAISE(auto ui, start());
    EXPECT_TRUE(ui->Handle({.key = Key::kPaste, .text = "SELECT COUNT(*) FROM t"}, kWide));
    EXPECT_TRUE(ui->Handle({.key = Key::kF5}, kWide));
    EXPECT_TRUE(ui->Draw(kWide, false).frame.Render().contains("memory error"));
    return arrow::Status::OK();
  };
  run = Invoke({"query", "--threads", "1", "--memory-limit", "1", "--table", "t=" + path_}, "",
               hooks);
  EXPECT_EQ(run.code, kExitOk) << run.err;
}

TEST_F(CliTest, WorkspaceHookDoesNotInterceptOneShotCommands) {
  auto hooks = FakeHooks(std::make_shared<int>(0));
  hooks.workspace = [](const WorkspaceFactory&) {
    ADD_FAILURE() << "unexpected interactive launch";
    return arrow::Status::Invalid("unexpected launch");
  };
  const auto sql = "SELECT COUNT(*) FROM '" + path_ + "'";
  const auto file = WriteFile("query.sql", sql);
  const auto empty = WriteFile("empty.sql", "");
  for (const auto* command : {"query", "explain"}) {
    const auto run = [&](const std::string& option, const std::string& value) {
      return Invoke({command, "--threads", "1", option, value}, sql, hooks);
    };
    const auto direct = run("-c", sql);
    EXPECT_EQ(direct.code, kExitOk) << direct.err;
    EXPECT_FALSE(direct.out.empty());
    EXPECT_EQ(run("--command", "-").out, direct.out);
    EXPECT_EQ(run("--file", file).out, direct.out);
    EXPECT_EQ(run("-c", "").code, kExitUsage);
    EXPECT_EQ(run("-f", "").code, kExitUsage);
    EXPECT_EQ(run("-f", empty).code, kExitQueryError);
    EXPECT_EQ(run("-f", file + ".missing").code, kExitIo);
  }
  const auto trace = (dir_ / "query.jsonl").string();
  const auto query = Invoke({"query", "--threads", "1", "-c", sql, "--format", "csv", "--timing",
                             "--trace", "summary", "--trace-out", trace},
                            "", hooks);
  EXPECT_EQ(query.out, "count_star()\n3\n");
  EXPECT_EQ(query.err, "0.250000\n");
  EXPECT_TRUE(fs::exists(trace));
  EXPECT_EQ(Invoke({"schema", "--table", "t=" + path_}, "", hooks).out,
            "t\n  EventDate\tUSMALLINT\n");
  EXPECT_EQ(Invoke({"bench", "--queries", file, "--threads", "1", "--tries", "1", "--out", "-"}, "",
                   hooks)
                .code,
            kExitOk);
  EXPECT_EQ(Invoke({"version"}, "", hooks).code, kExitOk);
  EXPECT_EQ(Invoke({"--help"}, "", hooks).code, kExitOk);
  EXPECT_EQ(Invoke({"query", "--help"}, "", hooks).code, kExitOk);
}

TEST_F(CliTest, WorkspaceRejectsInvalidAndOneShotOptionsBeforeTerminalSetup) {
  const auto trace = (dir_ / "trace.jsonl").string();
  const auto file = WriteFile("conflict.sql", "SELECT COUNT(*) FROM t");
  CliHooks hooks;
  hooks.workspace = [](const WorkspaceFactory&) {
    ADD_FAILURE() << "invalid options must be rejected before opening the terminal";
    return arrow::Status::Invalid("unexpected launch");
  };
  const std::vector<std::vector<std::string>> invalid{
      {"--"},
      {"bogus"},
      {"query", "--unknown"},
      {"query", "version"},
      {"query", "-c"},
      {"explain", "-f"},
      {"query", "-c", "", "-f", file},
      {"explain", "-c", "x", "-f", file},
      {"query", "-i", "-c", "x", "-f", file},
      {"query", "-i", "-c", ""},
      {"explain", "-i", "-f", ""},
      {"query", "-i", "-c", "-"},
      {"explain", "--interactive", "-c", "x", "--format", "json"},
      {"query", "-i", "-f", file, "--timing"},
      {"query", "-i", "-f", file, "--trace", "summary", "--trace-out", trace},
      {"query", "--threads", "0"},
      {"query", "--table", "bad"},
      {"explain", "--set", "bad"},
      {"schema", "--column-type", "bad"},
      {"explain", "--physical", "--analyze"},
      {"explain", "--knobs-strict"},
      {"explain", "--addresses", "--physical"},
      {"query", "--format", "table"},
      {"query", "--timing"},
      {"query", "--timing=false"},
      {"explain", "--format", "text"},
      {"explain", "--physical", "--format", "json"},
      {"explain", "--analyze", "--format", "text"},
      {"explain", "--trace", "summary"},
      {"query", "--trace", "decisions", "--trace-out", trace}};
  for (const auto& args : invalid) {
    SCOPED_TRACE(::testing::PrintToString(args));
    EXPECT_EQ(Invoke(args, "", hooks).code, kExitUsage);
  }
  EXPECT_FALSE(fs::exists(trace));
  EXPECT_EQ(Invoke({"query", "-i", "-f", file + ".missing"}, "", hooks).code, kExitIo);
}

TEST_F(CliTest, WorkspaceRejectsOneShotExplainOptionsBeforeCheckingSettings) {
  CliHooks hooks;
  hooks.workspace = [](const WorkspaceFactory&) {
    ADD_FAILURE() << "unexpected interactive launch";
    return arrow::Status::Invalid("unexpected launch");
  };
  const std::vector<std::string> args{"explain", "--format", "json", "--set",
                                      "probe_row_filter=off"};
  const auto interactive = Invoke(args, "", hooks);
  EXPECT_EQ(interactive.code, kExitUsage);
  EXPECT_TRUE(interactive.out.empty());
  EXPECT_EQ(interactive.err,
            "antb1: usage error: format, timing and trace options require -c or -f\n");

  const auto physical =
      Invoke({"explain", "--physical", "--set", "probe_row_filter=off"}, "", hooks);
  EXPECT_EQ(physical.code, kExitUsage);
  EXPECT_EQ(physical.err, "antb1: usage error: execution settings require explain --analyze\n");

  const auto piped = Invoke(args);
  EXPECT_EQ(piped.code, kExitUsage);
  EXPECT_EQ(piped.err,
            R"({"error":{"kind":"usage","message":"execution settings require explain --analyze"}})"
            "\n");
}

TEST_F(CliTest, WorkspaceWithoutTerminalPreservesMissingArgumentBehavior) {
  const auto bare = Invoke({});
  EXPECT_EQ(bare.code, kExitUsage);
  EXPECT_TRUE(bare.err.contains("subcommand"));
  for (const auto* command : {"query", "explain"}) {
    const auto missing = Invoke({command});
    EXPECT_EQ(missing.code, kExitUsage);
    EXPECT_TRUE(missing.err.contains("pass exactly one"));
  }
  const auto schema = Invoke({"schema"});
  EXPECT_EQ(schema.code, kExitOk);
  EXPECT_TRUE(schema.out.empty());
  EXPECT_TRUE(schema.err.empty());
}

TEST_F(CliTest, WorkspaceLoadsOneOptionalSourceWithoutExecutingIt) {
  std::vector<std::string> loaded;
  CliHooks hooks;
  hooks.workspace = [&](const WorkspaceFactory& start) -> arrow::Status {
    ARROW_ASSIGN_OR_RAISE(auto workspace, start());
    loaded.emplace_back(workspace->editor().text());
    return arrow::Status::OK();
  };
  const auto file = WriteFile("query.sql", "unfinished SQL\n");
  EXPECT_EQ(Invoke({"tui"}, "", hooks).code, kExitOk);
  EXPECT_EQ(Invoke({"tui", "-c", ""}, "", hooks).code, kExitOk);
  EXPECT_EQ(Invoke({"tui", "-f", WriteFile("empty.sql", "")}, "", hooks).code, kExitOk);
  const auto empty_path = Invoke({"tui", "-f", ""}, "", hooks);
  EXPECT_EQ(empty_path.code, kExitIo);
  EXPECT_FALSE(empty_path.err.contains("-c -"));
  const auto command = Invoke({"tui", "-c", "SELECT"}, "", hooks);
  EXPECT_EQ(command.code, kExitOk);
  EXPECT_TRUE(command.out.empty());
  EXPECT_TRUE(command.err.empty());
  EXPECT_EQ(Invoke({"tui", "--file", file}, "", hooks).code, kExitOk);
  EXPECT_EQ(ReadFile(file), "unfinished SQL\n");
  EXPECT_EQ(Invoke({"tui", "-f", file + ".missing"}, "", hooks).code, kExitIo);
  EXPECT_EQ(Invoke({"tui", "-f", dir_.string()}, "", hooks).code, kExitIo);
  EXPECT_EQ(Invoke({"tui", "-c", "-"}, "ignore", hooks).code, kExitUsage);
  EXPECT_EQ(Invoke({"tui", "-c", "x", "-f", file}, "", hooks).code, kExitUsage);
  EXPECT_EQ(Invoke({"tui", "--format", "csv"}, "", hooks).code, kExitUsage);
  EXPECT_EQ(Invoke({"tui", "version"}, "", hooks).code, kExitUsage);
  EXPECT_EQ(Invoke({"tui", "-c"}, "", hooks).code, kExitUsage);
  EXPECT_EQ(Invoke({"tui", "--help"}, "", hooks).code, kExitOk);
  EXPECT_EQ(loaded, (std::vector<std::string>{"", "", "", "SELECT", "unfinished SQL\n"}));
  hooks.workspace = [](const WorkspaceFactory&) {
    return arrow::Status::IOError("terminal failure");
  };
  EXPECT_EQ(Invoke({"tui"}, "", hooks).code, kExitIo);
  const auto redirected = Invoke({"tui"});
  EXPECT_EQ(redirected.code, kExitUsage);
  EXPECT_TRUE(redirected.err.contains("interactive terminal"));
}

TEST_F(CliTest, UsageAndIoErrors) {
  auto missing_sql = Invoke({"query", "--format", "json"});
  EXPECT_EQ(missing_sql.code, kExitUsage);
  EXPECT_NE(missing_sql.err.find(R"("kind":"usage")"), std::string::npos) << missing_sql.err;
  EXPECT_NE(Invoke({"query", "-c", "SELECT 1", "--table", "broken"}).err.find("usage error"),
            std::string::npos);
  EXPECT_EQ(Invoke({"bogus"}).code, kExitUsage);
  EXPECT_EQ(Invoke({"query", "-c", "SELECT 1", "--table", "broken"}).code, kExitUsage);
  EXPECT_EQ(Invoke({"query", "-c", "SELECT COUNT(*) FROM t", "--table", "t=/nope.parquet"}).code,
            kExitIo);
  EXPECT_EQ(Invoke({"query", "-f", "/nope.sql"}).code, kExitIo);
}

TEST_F(CliTest, TimingIsLastStderrLineInFixedPoint) {
  auto r = Invoke({"query", "-c", "SELECT COUNT(*) FROM t", "--table", "t=" + path_, "--timing"});
  ASSERT_EQ(r.code, kExitOk);
  EXPECT_TRUE(std::regex_match(r.err, std::regex("^[0-9]+\\.[0-9]{6}\n$"))) << r.err;
}

TEST_F(CliTest, SchemaWithClickBenchOverride) {
  auto r = Invoke({"schema", "--table", "events=" + path_, "--clickbench"});
  EXPECT_EQ(r.code, kExitOk) << r.err;
  EXPECT_EQ(r.out, "events\n  EventDate\tDATE\n");
}

TEST_F(CliTest, ExplainAndVersion) {
  auto r = Invoke({"explain", "-c", "SELECT COUNT(*) FROM t", "--table", "t=" + path_});
  EXPECT_EQ(r.code, kExitOk) << r.err;
  EXPECT_NE(r.out.find("RowCount table=t"), std::string::npos);
  r = Invoke({"version"});
  EXPECT_EQ(r.code, kExitOk);
  EXPECT_NE(r.out.find("Apache Arrow 26."), std::string::npos) << r.out;
}

TEST_F(CliTest, VersionVerboseNamesTheBuild) {
  const auto plain = Invoke({"version"});
  const auto r = Invoke({"version", "--verbose"});
  ASSERT_EQ(r.code, kExitOk) << r.err;
  ASSERT_TRUE(r.out.starts_with(plain.out)) << "the first line is plain `version`'s: " << r.out;
  std::vector<std::string> keys;
  std::istringstream lines(r.out.substr(plain.out.size()));
  for (std::string line; std::getline(lines, line);) {
    const auto colon = line.find(": ");
    ASSERT_NE(colon, std::string::npos) << line;
    keys.push_back(line.substr(0, colon));
    const std::string value = line.substr(colon + 2);
    if (keys.back() == "commit") {
      EXPECT_EQ(value, GitSha().empty() ? "unknown" : GitSha());
    } else if (keys.back() == "flavor") {
      EXPECT_EQ(value, BuildFlavor());
    } else if (keys.back() == "cpu baseline") {
      EXPECT_EQ(value, CpuBaseline().empty() ? "compiler default" : CpuBaseline());
    } else if (keys.back() == "codecs") {
      EXPECT_EQ(value, "snappy yes, gzip yes, brotli yes, zstd yes, lz4 yes");
    } else if (keys.back() == "arrow") {
      EXPECT_TRUE(value.starts_with(
          std::format("{} (headers {}, ", ARROW_VERSION_STRING, ARROW_VERSION_STRING)))
          << value;
    }
  }
  EXPECT_EQ(keys, (std::vector<std::string>{"commit", "build type", "compiler", "flavor",
                                            "cpu baseline", "target", "arrow", "arrow simd",
                                            "codecs", "memory pool", "mimalloc purge delay"}));
}

TEST_F(CliTest, QueriesRunEveryShape) {
  auto r = Invoke({"query", "--clickbench", "-c",
                   "SELECT COUNT(*), MIN(EventDate), MIN(EventDate - EventDate) FROM t", "--table",
                   "t=" + path_});
  EXPECT_EQ(r.code, kExitUnsupported) << "DATE arithmetic is outside the subset: " << r.err;
  r = Invoke({"query", "--clickbench", "-c",
              "SELECT COUNT(*) AS n, MIN(EventDate) FROM t WHERE EventDate >= '2022-01-08'",
              "--table", "t=" + path_, "--format", "csv"});
  EXPECT_EQ(r.code, kExitOk) << r.err;
  EXPECT_EQ(r.out, "n,min(EventDate)\n3,2022-01-08\n");
  r = Invoke({"query", "-c", "SELECT EventDate FROM t LIMIT 2", "--table", "t=" + path_, "--format",
              "csv"});
  EXPECT_EQ(r.code, kExitOk) << r.err;
  EXPECT_EQ(r.out, "EventDate\n19000\n19000\n");
}

TEST_F(CliTest, BenchWritesClickBenchJson) {
  const auto queries =
      WriteFile("q.sql",
                "SELECT COUNT(*) FROM t;\n\n  SELECT MIN(EventDate) FROM t WHERE EventDate > DATE "
                "'2000-01-01'\r\nWITH RECURSIVE countdown(n) AS (SELECT COUNT(*) FROM (SELECT * "
                "FROM u LIMIT 3) AS seed UNION ALL SELECT n - 1 FROM countdown WHERE n > 0) SELECT "
                "COUNT(*) FROM countdown;\n");
  const auto out = (dir_ / "result.json").string();
  const auto drops = std::make_shared<int>(0);
  std::vector<std::string> args{"bench",      "--clickbench",   "--queries", queries,  "--table",
                                "t=" + path_, "--tries",        "2",         "--out",  out,
                                "--machine",  "test machine",   "--git-sha", "abc123", "--threads",
                                "1",          "--memory-limit", "4GB"};
  if (kCanDropCaches) {
    args.emplace_back("--drop-caches");
  }
  const auto r = Invoke(args, "", FakeHooks(drops));
  ASSERT_EQ(r.code, kExitOk) << r.err;
  EXPECT_EQ(*drops, kCanDropCaches ? 3 : 0) << "once before the first try of every query";
  EXPECT_EQ(r.out, "");
  EXPECT_EQ(
      r.err,
      "Q0: 0.250000 0.250000\nQ1: 0.250000 0.250000\nQ2: unsupported error\n"
      "bench: 3 queries, 2 answered, 1 failed; wrote " +
          out +
          (kCanDropCaches ? " (cold: page cache dropped before each query)\n" : " (lukewarm)\n"));
  const auto expected = std::format(
      R"({{
  "system": "antb1",
  "date": "2026-01-02",
  "machine": "test machine",
  "cluster_size": 1,
  "proprietary": "no",
  "hardware": "cpu",
  "tuned": "no",
  "tags": ["C++", "column-oriented", "embedded", "stateless"],
  "load_time": 0.250000,
  "data_size": {},
  "concurrent_qps": null,
  "concurrent_error_ratio": null,
  "result": [
    [0.250000, 0.250000],
    [0.250000, 0.250000],
    [null, null]
  ],
  "antb1": {{
    "version": "{}",
    "git_sha": "abc123",
    "compiler": "{}",
    "arrow": "{}",
    "build_type": "{}",
    "flavor": "{}",
    "cpu_baseline": {},
    "cache": "{}",
    "tries": 2,
    "batch_size": 65536,
    "threads": 1,
    "memory_limit": 4000000000,
    "failed": [{{"query": 2, "kind": "unsupported"}}]
  }}
}}
)",
      fs::file_size(path_), Version(), CompilerVersion(), ARROW_VERSION_STRING, BuildType(),
      BuildFlavor(), CpuBaseline().empty() ? "null" : std::format("\"{}\"", CpuBaseline()),
      kCanDropCaches ? "cold" : "lukewarm");
  EXPECT_EQ(ReadFile(out), expected);
}

TEST_F(CliTest, BenchKnobsPreserveAnEarlierQueryFailure) {
  const auto queries =
      WriteFile("strict.sql", "SELECT COUNT(*) FROM '" + (dir_ / "none.parquet").string() +
                                  "'\nSELECT COUNT(*) FROM t\n");
  const auto run = Invoke({"bench", "--queries", queries, "--table", "t=" + path_, "--out", "-",
                           "--set", "probe_row_filter=off", "--knobs-strict"},
                          "", FakeHooks(std::make_shared<int>(0)));
  EXPECT_EQ(run.code, kExitIo) << run.err;
  EXPECT_TRUE(run.out.empty());
  EXPECT_TRUE(run.err.contains("Q0: io error"));
  EXPECT_TRUE(run.err.contains("Q1 try 1: execution error"));
}

TEST_F(CliTest, BenchKnobsReportEachTryWithoutChangingResultsOrPublishingStrictFailures) {
  const auto queries = WriteFile("queries.sql", "SELECT COUNT(*) FROM t\n");
  const auto hooks = FakeHooks(std::make_shared<int>(0));
  std::vector<std::string> args{"bench", "--queries", queries, "--table", "t=" + path_, "--threads",
                                "1",     "--tries",   "2",     "--out",   "-"};
  const auto plain = Invoke(args, "", hooks);
  ASSERT_EQ(plain.code, kExitOk) << plain.err;
  auto planner_args = args;
  planner_args.insert(planner_args.end(), {"--set", "metadata_count=off", "--knobs-strict"});
  const auto planner = Invoke(planner_args, "", hooks);
  ASSERT_EQ(planner.code, kExitOk) << planner.err;
  EXPECT_EQ(planner.out, plain.out);
  for (int attempt : {1, 2}) {
    EXPECT_TRUE(planner.err.contains(
        std::format("Q0 try {}: setting=1 knob=metadata_count scope=global outcome=applied "
                    "disposition=retained site=CountStarToRowCount attempt=1 trial=0 run=0\n",
                    attempt)));
  }
  const std::string stale = "Join:v2:00000000000000000000000000000000";
  args.insert(args.end(), {"--set", "probe_row_filter@" + stale + "=off"});
  const auto run = Invoke(args, "", hooks);
  ASSERT_EQ(run.code, kExitOk) << run.err;
  EXPECT_EQ(run.out, plain.out);
  EXPECT_EQ(run.err,
            "antb1: Q0 try 1: warning: setting=1 knob=probe_row_filter scope=local "
            "outcome=unresolved disposition=retained site=KeyScanOf attempt=1 trial=0 run=1\n"
            "antb1: Q0 try 2: warning: setting=1 knob=probe_row_filter scope=local "
            "outcome=unresolved disposition=retained site=KeyScanOf attempt=1 trial=0 run=1\n" +
                plain.err);

  args.emplace_back("--knobs-strict");
  const auto strict = Invoke(args, "", hooks);
  EXPECT_EQ(strict.code, kExitQueryError);
  EXPECT_TRUE(strict.out.empty());
  EXPECT_TRUE(strict.err.contains("Q0 try 1: execution error"));
  EXPECT_FALSE(strict.err.contains("try 2"));
  EXPECT_FALSE(strict.err.contains("warning"));
  EXPECT_FALSE(strict.err.contains(stale));
  const auto file = WriteFile("existing.json", "untouched");
  const auto output = std::ranges::find(args, "-");
  ASSERT_NE(output, args.end());
  *output = file;
  EXPECT_EQ(Invoke(args, "", hooks).code, kExitQueryError);
  EXPECT_EQ(ReadFile(file), "untouched");
}

TEST_F(CliTest, BenchReportsRedactedPerTryPlanStatsOnlyWhenRequested) {
  const auto queries =
      WriteFile("plans.sql",
                "SELECT a.EventDate FROM t a JOIN t b ON a.EventDate=b.EventDate "
                "JOIN t c ON b.EventDate=c.EventDate\nSELECT private_name FROM t\n");
  for (const std::string mode : {"", "cost", "dpccp", "dphyp"}) {
    SCOPED_TRACE(mode);
    std::vector<std::string> args{"bench",      "--queries",    queries, "--table",
                                  "t=" + path_, "--tries",      "2",     "--threads",
                                  "1",          "--plan-stats", "--out", "-"};
    if (!mode.empty()) {
      args.insert(args.end(), {"--join-order", mode});
    }
    const auto run = Invoke(args, "", FakeHooks(std::make_shared<int>(0)));
    ASSERT_EQ(run.code, kExitOk) << run.err;
    EXPECT_FALSE(run.out.contains("EventDate"));
    EXPECT_FALSE(run.out.contains("private_name"));
    EXPECT_FALSE(run.err.contains("private_name"));
    EXPECT_TRUE(run.out.contains("\"join_order\": \"" + (mode.empty() ? "cost" : mode) + "\""));
    const auto start = run.out.find(R"("plan_stats": [)");
    ASSERT_NE(start, std::string::npos) << run.out;
    const auto stats = run.out.substr(start);
    EXPECT_FALSE(stats.contains("join_search_details"));
    EXPECT_FALSE(stats.contains("initial_peak_bytes"));
    EXPECT_FALSE(stats.contains("best_peak_bytes"));
    EXPECT_TRUE(stats.contains("[null, null]"));
    EXPECT_TRUE(stats.contains(R"({"query": 1, "kind": "bind"})"));
    EXPECT_TRUE(stats.contains(R"(}, {"parse_ns": )"));
    EXPECT_TRUE(stats.contains(R"("bind_ns": )"));
    EXPECT_TRUE(stats.contains(R"("search_ns": )"));
    EXPECT_TRUE(stats.contains(R"("execute_ns": )"));
    EXPECT_TRUE(stats.contains(R"("peak_memory": )"));
    EXPECT_TRUE(stats.contains(R"("retried": false)"));
    EXPECT_TRUE(stats.contains(R"("legacy_fallback": false)"));
    EXPECT_TRUE(stats.contains(R"("unproved_order": false)"));
    // Both tries start with fresh counters. DPccp does no post-unnesting search.
    const std::string completed = mode == "dpccp" ? R"("completed": 0,)" : R"("completed": 1,)";
    const auto first = stats.find(completed);
    ASSERT_NE(first, std::string::npos) << stats;
    EXPECT_NE(stats.find(completed, first + 1), std::string::npos) << stats;
    EXPECT_EQ(stats.contains(R"("pairs": 0, "work": 0, "entries": 0,)"), mode == "dpccp");
    EXPECT_TRUE(stats.contains(R"("vertex_limit": 0, "work_limit": 0, "memo_limit": 0})"));
  }
}

TEST_F(CliTest, BenchJoinSearchDetailsRequirePlanStatsAndRedactEachTry) {
  const auto queries = WriteFile(
      "details.sql",
      "SELECT a.EventDate FROM private_table a JOIN private_table b ON a.EventDate=b.EventDate "
      "WHERE EXISTS (SELECT 1 FROM private_table c WHERE c.EventDate=a.EventDate)\n"
      "SELECT q.EventDate FROM (SELECT a.EventDate FROM private_table a "
      "JOIN private_table b ON a.EventDate=b.EventDate "
      "JOIN private_table c ON c.EventDate=b.EventDate LIMIT 1) q\n"
      "SELECT a.EventDate FROM private_table a JOIN private_table b ON a.EventDate=b.EventDate\n"
      "SELECT private_column FROM private_table\n");
  std::vector<std::string> args{
      "bench",   "--queries", queries, "--table", "private_table=" + path_, "--threads", "1",
      "--tries", "2",         "--out", "-",       "--join-search-details"};
  const auto usage = Invoke(args);
  EXPECT_EQ(usage.code, kExitUsage);
  EXPECT_TRUE(usage.err.contains("--plan-stats")) << usage.err;
  args.emplace_back("--plan-stats=false");
  EXPECT_EQ(Invoke(args).code, kExitUsage);

  args.back() = "--plan-stats";
  args.insert(args.end(), {"--join-order", "dpccp"});
  const auto control = Invoke(args);
  ASSERT_EQ(control.code, kExitOk) << control.err;
  EXPECT_TRUE(control.out.contains(R"("join_search_details": {"fallback_stage": "none")"));
  EXPECT_TRUE(control.out.contains(R"("direct_reason": "none")"));
  EXPECT_TRUE(control.out.contains(R"("trials": 0, "regions": [], "barriers": [])"));

  args.back() = "dphyp";
  const auto run = Invoke(args);
  ASSERT_EQ(run.code, kExitOk) << run.err;
  for (const auto* secret : {"private_table", "private_column", "EventDate", "SELECT"}) {
    EXPECT_FALSE(run.out.contains(secret));
    EXPECT_FALSE(run.err.contains(secret));
  }
  const auto start = run.out.find(R"("plan_stats": [)");
  ASSERT_NE(start, std::string::npos) << run.out;
  const auto stats = run.out.substr(start);
  EXPECT_TRUE(stats.contains("[null, null]"));
  EXPECT_TRUE(stats.contains(R"("outcome": "reordered")")) << stats;
  EXPECT_TRUE(stats.contains(R"("retained": true, "caused_fallback": false)")) << stats;
  EXPECT_TRUE(stats.contains(R"("inputs": 3, "joins": 2, "hyperedges": )")) << stats;
  for (const std::string_view field : {R"("initial_peak_bytes": )", R"("best_peak_bytes": )"}) {
    const auto at = stats.find(field);
    ASSERT_NE(at, std::string::npos) << stats;
    EXPECT_EQ(stats.find_first_of("123456789", at + field.size()), at + field.size()) << stats;
  }
  // The binary INNER is declined before costing.
  EXPECT_TRUE(stats.contains(R"("initial_peak_bytes": null, "best_peak_bytes": null)")) << stats;
  EXPECT_TRUE(stats.contains(R"("fallback_reason": "limit_barrier", "direct_reason": "none")"))
      << stats;
  EXPECT_TRUE(stats.contains(R"("has_deferred_order": true, "caused_fallback": true)")) << stats;
  // Both attempts of the first query start at the same region and trial.
  constexpr std::string_view kFirst = R"("regions": [{"id": 1, "trial": 1, "path": [)";
  const auto first = stats.find(kFirst);
  ASSERT_NE(first, std::string::npos) << stats;
  EXPECT_LT(stats.find(kFirst, first + 1), stats.find(R"("legacy_fallback": true)")) << stats;
}

TEST_F(CliTest, BenchReportsDirectLimitPlanningWithoutDPhypSearchOrRetry) {
  for (const auto* slice : {"LIMIT 0", "LIMIT 1", "OFFSET 1"}) {
    SCOPED_TRACE(slice);
    const auto queries = WriteFile(
        "slice.sql", std::format("SELECT a.EventDate FROM t a JOIN t b ON a.EventDate=b.EventDate "
                                 "JOIN t c ON c.EventDate=b.EventDate {}\n",
                                 slice));
    std::vector<std::string> args{
        "bench",     "--queries", queries,        "--table", "t=" + path_,   "--tries", "1",
        "--threads", "1",         "--join-order", "dphyp",   "--plan-stats", "--out",   "-"};
    for (const bool details : {false, true}) {
      if (details) {
        args.emplace_back("--join-search-details");
      }
      const auto run = Invoke(args, "", FakeHooks(std::make_shared<int>(0)));
      ASSERT_EQ(run.code, kExitOk) << run.err;
      EXPECT_TRUE(run.out.contains(R"("search_ns": 0,)")) << run.out;
      EXPECT_TRUE(run.out.contains(
          R"("retried": false, "legacy_fallback": false, "unproved_order": false, )"
          R"("pairs": 0, "work": 0, "entries": 0, "completed": 0, "changed": 0, "declined": 0,)"))
          << run.out;
      EXPECT_EQ(run.out.contains("join_search_details"), details);
      EXPECT_EQ(run.out.contains("direct_reason"), details);
      if (details) {
        EXPECT_TRUE(run.out.contains(
            R"("fallback_stage": "none", "fallback_reason": "none", )"
            R"("direct_reason": "limit_barrier", "provisional_ns": 0, "replan_ns": 0, )"
            R"("trials": 0, "regions": [], "barriers": [])"))
            << run.out;
      }
    }
  }
}

TEST_F(CliTest, BenchReportsDPhypPlanningFallbackSeparatelyFromExecutionRetry) {
  // Thirteen aliases exceed the search limit. Unique keys keep every join at three rows.
  const auto path = (dir_ / "keys.parquet").string();
  ASSERT_NO_FATAL_FAILURE(WriteDistinctKeys(path));
  std::string sql = "SELECT a0.k FROM t a0";
  for (int i = 1; i < 13; ++i) {
    sql += std::format(" JOIN t a{0} ON a{1}.k = a{0}.k", i, i - 1);
  }
  const auto queries =
      WriteFile("wide.sql", sql +
                                "\nSELECT q.k FROM (SELECT a.k FROM t a JOIN t b ON a.k = b.k "
                                "JOIN t c ON b.k = c.k LIMIT 1) q\n");
  const auto run = Invoke({"bench", "--queries", queries, "--table", "t=" + path, "--tries", "1",
                           "--threads", "1", "--join-order", "dphyp", "--plan-stats", "--out", "-"},
                          "", FakeHooks(std::make_shared<int>(0)));
  ASSERT_EQ(run.code, kExitOk) << run.err;
  EXPECT_TRUE(run.out.contains(R"("legacy_fallback": true)")) << run.out;
  EXPECT_TRUE(run.out.contains(R"("vertex_limit": 1,)")) << run.out;
  EXPECT_TRUE(run.out.contains(R"("unproved_order": true)")) << run.out;
  EXPECT_TRUE(run.out.contains(R"("changed": 0,)")) << run.out;
  EXPECT_TRUE(run.out.contains(R"("retried": false)")) << run.out;
}

TEST_F(CliTest, BatchSizeOption) {
  for (const std::string command : {"query", "explain"}) {
    std::vector<std::string> args{
        command, "-c", "SELECT COUNT(*) FROM t", "--table", "t=" + path_, "--batch-size", "1"};
    if (command == "explain") {
      args.emplace_back("--analyze");
    }
    const auto run = Invoke(args);
    ASSERT_EQ(run.code, kExitOk) << run.err;
    if (command == "query") {
      const auto expected =
          Invoke({command, "-c", "SELECT COUNT(*) FROM t", "--table", "t=" + path_});
      ASSERT_EQ(expected.code, kExitOk) << expected.err;
      EXPECT_EQ(run.out, expected.out);
    }
    for (const char* invalid : {"0", "-1", "abc", "1048577", "9223372036854775808"}) {
      args[6] = invalid;
      EXPECT_EQ(Invoke(args).code, kExitUsage) << invalid;
    }
  }

  const auto queries = WriteFile("batch.sql", "SELECT COUNT(*) FROM t;\n");
  const auto run = Invoke({"bench", "--queries", queries, "--table", "t=" + path_, "--batch-size",
                           "131072", "--tries", "1", "--out", "-"},
                          "", FakeHooks(std::make_shared<int>(0)));
  ASSERT_EQ(run.code, kExitOk) << run.err;
  EXPECT_NE(run.out.find(R"("batch_size": 131072)"), std::string::npos);
}

TEST_F(CliTest, BenchFailuresAndExitCodes) {
  const auto drops = std::make_shared<int>(0);
  // No queries: an empty result list.
  auto r = Invoke({"bench", "--queries", WriteFile("empty.sql", "\n \n"), "--table", "t=" + path_,
                   "--out", "-"},
                  "", FakeHooks(drops));
  EXPECT_EQ(r.code, kExitOk) << r.err;
  EXPECT_NE(r.out.find("\"result\": [],\n"), std::string::npos) << r.out;
  // Without --git-sha the commit built into the binary, if any (only the standalone build records
  // one).
  const std::string git_sha = GitSha().empty() ? "null" : std::format("\"{}\"", GitSha());
  EXPECT_NE(r.out.find("\"git_sha\": " + git_sha + ","), std::string::npos) << r.out;
  EXPECT_NE(r.out.find("\"cache\": \"lukewarm\""), std::string::npos) << r.out;
  EXPECT_NE(r.out.find("\"failed\": []"), std::string::npos) << r.out;
  EXPECT_EQ(*drops, 0);
  // An I/O error in a query: the JSON is written, the exit code reports it.
  const auto io_queries =
      WriteFile("io.sql", "SELECT COUNT(*) FROM t\nSELECT COUNT(*) FROM '" +
                              (dir_ / "none.parquet").string() + "'\nSELECT nope FROM t\n");
  const auto out = (dir_ / "io.json").string();
  r = Invoke({"bench", "--queries", io_queries, "--table", "t=" + path_, "--out", out}, "",
             FakeHooks(drops));
  EXPECT_EQ(r.code, kExitIo) << r.err;
  EXPECT_NE(r.err.find("Q1: io error\nQ2: bind error\n"), std::string::npos) << r.err;
  EXPECT_NE(ReadFile(out).find("[{\"query\": 1, \"kind\": \"io\"}, {\"query\": 2, "
                               "\"kind\": \"bind\"}]"),
            std::string::npos);
  // A page cache that cannot be dropped stops the run; off Linux the option is a usage error.
  r = Invoke(
      {"bench", "--queries", io_queries, "--table", "t=" + path_, "--out", out, "--drop-caches"},
      "", FakeHooks(drops, arrow::Status::IOError("sudo: a password is required")));
  if (kCanDropCaches) {
    EXPECT_EQ(r.code, kExitIo);
    EXPECT_NE(r.err.find("cannot drop the page cache: sudo: a password is required"),
              std::string::npos)
        << r.err;
  } else {
    EXPECT_EQ(r.code, kExitUsage);
    EXPECT_NE(r.err.find("--drop-caches is only supported on Linux"), std::string::npos) << r.err;
  }
  // Unreadable query files, unwritable results, bad tables and options.
  r = Invoke(
      {"bench", "--queries", (dir_ / "none.sql").string(), "--table", "t=" + path_, "--out", "-"});
  EXPECT_EQ(r.code, kExitIo);
  r = Invoke({"bench", "--queries", io_queries, "--table", "t=" + path_, "--out",
              (dir_ / "no" / "such" / "dir.json").string()},
             "", FakeHooks(drops));
  EXPECT_EQ(r.code, kExitIo);
  EXPECT_NE(r.err.find("cannot write"), std::string::npos) << r.err;
  EXPECT_EQ(
      Invoke({"bench", "--queries", io_queries, "--table", "t=/none.parquet", "--out", "-"}).code,
      kExitIo);
  EXPECT_EQ(Invoke({"bench", "--queries", io_queries, "--out", "-", "--tries", "0"}).code,
            kExitUsage);
  EXPECT_EQ(Invoke({"bench", "--queries", io_queries}).code, kExitUsage) << "--out is required";
}

// A lookup over the given variables only.
EnvLookup FakeEnv(std::vector<std::pair<std::string, std::string>> env) {
  return [vars = std::move(env)](std::string_view name) -> const char* {
    for (const auto& [key, value] : vars) {
      if (key == name) {
        return value.c_str();
      }
    }
    return nullptr;
  };
}

TEST(AllocatorTest, RestartsOnlyWhenMimallocKeepsItsDefaults) {
#ifdef __linux__
  EXPECT_TRUE(NeedsAllocatorRestart(FakeEnv({})));
  EXPECT_TRUE(NeedsAllocatorRestart(FakeEnv({{"ARROW_DEFAULT_MEMORY_POOL", "mimalloc"}})));
  EXPECT_TRUE(NeedsAllocatorRestart(FakeEnv({{"MIMALLOC_VERBOSE", "1"}})));
#else
  EXPECT_FALSE(NeedsAllocatorRestart(FakeEnv({})));
#endif
  // A value the user set wins, and a restarted process has one: never a second restart.
  EXPECT_FALSE(NeedsAllocatorRestart(FakeEnv({{"MIMALLOC_PURGE_DELAY", "-1"}})));
  EXPECT_FALSE(NeedsAllocatorRestart(FakeEnv({{"MIMALLOC_PURGE_DELAY", "1000"}})));
  EXPECT_FALSE(NeedsAllocatorRestart(FakeEnv({{"MIMALLOC_PURGE_DELAY", ""}})));
  // Another pool than mimalloc: the setting would change nothing.
  EXPECT_FALSE(NeedsAllocatorRestart(FakeEnv({{"ARROW_DEFAULT_MEMORY_POOL", "jemalloc"}})));
  EXPECT_FALSE(NeedsAllocatorRestart(FakeEnv({{"ARROW_DEFAULT_MEMORY_POOL", "system"}})));
}

TEST(AllocatorTest, RestartsOnlyTheProgramItself) {
  EXPECT_TRUE(IsSameProgram("/opt/antb1/bin/antb1", "antb1"));  // found on PATH
  EXPECT_TRUE(IsSameProgram("/opt/antb1/bin/antb1", "./bin/antb1"));
  EXPECT_TRUE(IsSameProgram("/opt/antb1/bin/antb1", "/opt/antb1/bin/antb1"));
  // Through the dynamic loader or an emulator /proc/self/exe is that program.
  EXPECT_FALSE(IsSameProgram("/usr/lib64/ld-linux-x86-64.so.2", "./antb1"));
  EXPECT_FALSE(IsSameProgram("/usr/bin/qemu-x86_64", "antb1"));
  // A link of another name: no restart (the process runs as it is).
  EXPECT_FALSE(IsSameProgram("/opt/antb1/bin/antb1", "/usr/local/bin/antb1-dev"));
  EXPECT_FALSE(IsSameProgram("/opt/antb1/bin/antb1", ""));
  EXPECT_FALSE(IsSameProgram("/opt/antb1/bin/antb1", "dir/"));
}

TEST(RunCommandTest, ExitStatusAndErrors) {
  EXPECT_TRUE(RunCommand({"true"}).ok());
  const auto failed = RunCommand({"false"});
  EXPECT_TRUE(failed.IsIOError());
  EXPECT_NE(failed.message().find("exit code 1"), std::string::npos) << failed.message();
  EXPECT_TRUE(RunCommand({"sh", "-c", "exit 3"}).IsIOError());
  const auto killed = RunCommand({"sh", "-c", "kill -9 $$"});
  EXPECT_NE(killed.message().find("was killed"), std::string::npos) << killed.ToString();
  EXPECT_TRUE(RunCommand({"antb1-no-such-program-anywhere"}).IsIOError());
  EXPECT_TRUE(RunCommand({}).IsInvalid());
}

TEST_F(CliTest, WindowDiagnosticsKeepExitCodes) {
  for (const auto& [text, code] : std::vector<std::pair<std::string, int>>{
           {"SELECT COUNT(*) OVER () FROM t", kExitOk},
           {"SELECT COUNT(*) FROM t ORDER BY RANK() OVER ()", kExitOk},
           {"SELECT RANK() OVER (ORDER BY EventDate) FROM t LIMIT 0", kExitOk},
           {"SELECT COUNT(*) OVER (ROWS BETWEEN UNBOUNDED PRECEDING AND CURRENT ROW) FROM t",
            kExitOk},
           {"SELECT COUNT(*) OVER (ORDER BY EventDate) FROM t", kExitUnsupported},
           {"SELECT RANK(EventDate) OVER () FROM t", kExitQueryError},
           {"SELECT COUNT(*) OVER (PARTITION EventDate) FROM t", kExitQueryError}}) {
    const auto result = Invoke({"query", "-c", text, "--table", "t=" + path_});
    EXPECT_EQ(result.code, code) << text << ": " << result.err;
  }
}

}  // namespace
}  // namespace antb1::cli
