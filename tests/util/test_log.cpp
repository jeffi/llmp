// Logger acceptance (util.md §1/§2 — format: level+timestamp+[module]; JSON
// mode one object per line; safe-before-init drop-with-one-warning; level
// filtering; module tag). Test-only re-init per case (production calls
// log_init once at startup).
#include <llmp/test/test.hpp>

#include <llmp/util/log.hpp>

#include <filesystem>
#include <fstream>
#include <iterator>
#include <sstream>
#include <string>
#include <vector>

#include <unistd.h>

using namespace llmp;

namespace {

// RAII stderr capture (dup2 → temp file, $TMPDIR-based: CWD-independent).
class StderrCapture {
 public:
  StderrCapture() {
    std::fflush(stderr);
    const std::string base =
        (std::filesystem::temp_directory_path() / "llmp-err-XXXXXX").string();
    std::vector<char> tmpl(base.begin(), base.end());
    tmpl.push_back('\0');
    const int fd = ::mkstemp(tmpl.data());
    if (fd >= 0) {
      path_ = tmpl.data();
      saved_ = ::dup(2);
      ::dup2(fd, 2);
      ::close(fd);
    }
  }
  ~StderrCapture() {
    restore();
    if (!path_.empty()) {
      std::error_code ec;
      std::filesystem::remove(path_, ec);
    }
  }
  void restore() {
    if (saved_ >= 0) {
      std::fflush(stderr);
      ::dup2(saved_, 2);
      ::close(saved_);
      saved_ = -1;
    }
  }
  std::string text() {
    restore();
    std::ifstream f(path_);
    return std::string((std::istreambuf_iterator<char>(f)), std::istreambuf_iterator<char>());
  }

 private:
  int saved_ = -1;
  std::string path_;
};

std::string read_file(const std::filesystem::path& p) {
  std::ifstream f(p);
  return std::string((std::istreambuf_iterator<char>(f)), std::istreambuf_iterator<char>());
}

std::vector<std::string> lines_of(const std::string& s) {
  std::vector<std::string> out;
  std::istringstream is(s);
  for (std::string ln; std::getline(is, ln);) out.push_back(ln);
  return out;
}

int count_occurrences(std::string_view hay, std::string_view needle) {
  int n = 0;
  size_t pos = 0;
  while ((pos = hay.find(needle, pos)) != std::string_view::npos) {
    ++n;
    pos += needle.size();
  }
  return n;
}

// "YYYY-MM-DDTHH:MM:SSZ ..." — the pinned human-line prefix starts with the
// wall-clock ISO8601 timestamp (util::wall_clock_iso8601 shape).
bool starts_with_ts(const std::string& line) {
  if (line.size() < 21 || line[10] != 'T' || line[19] != 'Z' || line[20] != ' ')
    return false;
  for (int i : {0, 1, 2, 3, 5, 6, 8, 9, 11, 12, 14, 15, 17, 18})
    if (line[static_cast<size_t>(i)] < '0' || line[static_cast<size_t>(i)] > '9') return false;
  return true;
}

}  // namespace

// ---- MUST RUN FIRST in this binary (registration order): before log_init ----
TEST(log_before_init_drops_with_single_warning) {
  std::string out;
  {
    StderrCapture cap;
    util::log(util::LogLevel::Error, "early", "first message");
    util::log(util::LogLevel::Warn, "early", "second message");
    util::log(util::LogLevel::Info, "early", "third message");
    out = cap.text();
  }
  CHECK_EQ(count_occurrences(out, "log_init"), 1);  // warns once, not per drop
  CHECK_EQ(count_occurrences(out, "message"), 0);   // buffers NOTHING (util.md §2)
}

TEST(parse_log_level_table) {
  CHECK(util::parse_log_level("error") == util::LogLevel::Error);
  CHECK(util::parse_log_level("warn") == util::LogLevel::Warn);
  CHECK(util::parse_log_level("info") == util::LogLevel::Info);
  CHECK(util::parse_log_level("debug") == util::LogLevel::Debug);
  CHECK(util::parse_log_level("trace") == util::LogLevel::Trace);
  CHECK_FALSE(util::parse_log_level("verbose").has_value());
  CHECK_FALSE(util::parse_log_level("").has_value());
}

TEST(file_mode_human_lines_filter_and_tag) {
  test::TempDir td;
  const auto path = td.path() / "llmp.log";
  util::log_init(util::LogLevel::Info, path.string(), false);
  util::log(util::LogLevel::Error, "http", "boom");
  util::log(util::LogLevel::Warn, "core", "backend DOWN");
  util::log(util::LogLevel::Info, "util", "listening");
  util::log(util::LogLevel::Debug, "core", "should not appear");
  util::log(util::LogLevel::Trace, "core", "nor this");

  const std::string content = read_file(path);
  const auto lines = lines_of(content);
  REQUIRE(lines.size() == 3);  // level filtering at Info
  CHECK(starts_with_ts(lines[0]));
  CHECK_CONTAINS(lines[0], "ERROR [http] boom");
  CHECK_CONTAINS(lines[1], "WARN [core] backend DOWN");
  CHECK_CONTAINS(lines[2], "INFO [util] listening");
  CHECK_EQ(content.find("Debug"), std::string::npos);
  CHECK_EQ(content.find("nor this"), std::string::npos);

  // Append mode (no rotation, §2): re-log after a same-config re-init keeps
  // prior content.
  util::log_init(util::LogLevel::Info, path.string(), false);
  util::log(util::LogLevel::Info, "app", "appended");
  CHECK_EQ(lines_of(read_file(path)).size(), 4u);
}

TEST(file_mode_level_filter_warn) {
  test::TempDir td;
  const auto path = td.path() / "warn.log";
  util::log_init(util::LogLevel::Warn, path.string(), false);
  util::log(util::LogLevel::Info, "m", "info dropped");
  util::log(util::LogLevel::Warn, "m", "warn kept");
  util::log(util::LogLevel::Error, "m", "error kept");
  const auto lines = lines_of(read_file(path));
  REQUIRE(lines.size() == 2);
  CHECK_CONTAINS(lines[0], "WARN [m] warn kept");
  CHECK_CONTAINS(lines[1], "ERROR [m] error kept");
}

TEST(json_mode_one_object_per_line) {
  test::TempDir td;
  const auto path = td.path() / "events.jsonl";
  util::log_init(util::LogLevel::Debug, path.string(), true);
  util::log(util::LogLevel::Warn, "core", "he said \"hi\"\nbye\\x");
  util::log(util::LogLevel::Debug, "json", "tab\tsep");
  util::log(util::LogLevel::Info, "utf8", "café € ok");

  const std::string content = read_file(path);
  const auto lines = lines_of(content);
  REQUIRE(lines.size() == 3);  // embedded newline stayed escaped: one object/line
  for (const auto& ln : lines) {
    CHECK_EQ(ln.front(), '{');
    CHECK_EQ(ln.back(), '}');
    CHECK_CONTAINS(ln, "\"ts\":");
    CHECK_CONTAINS(ln, "\"level\":");
    CHECK_CONTAINS(ln, "\"module\":");
    CHECK_CONTAINS(ln, "\"msg\":");
  }
  CHECK_CONTAINS(lines[0], "\"level\":\"warn\"");
  CHECK_CONTAINS(lines[0], "\"module\":\"core\"");
  CHECK_CONTAINS(lines[0], "he said \\\"hi\\\"\\nbye\\\\x");  // JSON-escaped
  CHECK_CONTAINS(lines[1], "tab\\tsep");
  CHECK_CONTAINS(lines[2], "caf\xC3\xA9 \xE2\x82\xAC");  // raw UTF-8 verbatim
}

TEST(stderr_mode_when_no_file) {
  std::string out;
  util::log_init(util::LogLevel::Info, "", false);
  {
    StderrCapture cap;
    util::log(util::LogLevel::Info, "util", "hello stderr");
    out = cap.text();
  }
  CHECK_CONTAINS(out, "INFO [util] hello stderr");
  CHECK(starts_with_ts(out));
}

TEST(bad_log_file_path_falls_back_to_stderr) {
  std::string out;
  {
    StderrCapture cap;
    util::log_init(util::LogLevel::Info, "/llmp-nonexistent-dir/nope.log", false);
    util::log(util::LogLevel::Info, "app", "still logging");
    out = cap.text();
  }
  CHECK_CONTAINS(out, "cannot open log file");
  CHECK_CONTAINS(out, "INFO [app] still logging");  // fallback to stderr works
}

TEST_MAIN()
