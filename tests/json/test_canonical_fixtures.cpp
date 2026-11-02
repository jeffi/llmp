// Fixture corpus loader (tests/fixtures/canonical/, decision #19f).
// Resolution: $LLMP_FIXTURE_DIR, else nearest ancestor of CWD containing
// tests/fixtures/canonical. Empty directory => pass with a note (the corpus
// grows with production capture; the loader itself is exercised by seeds).
#include <llmp/json/json.hpp>
#include <llmp/test/test.hpp>

#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <sstream>
#include <string>
#include <vector>

#include <algorithm>

namespace fs = std::filesystem;
using namespace llmp::json;

namespace {
fs::path find_dir() {
  if (const char* e = std::getenv("LLMP_FIXTURE_DIR")) {
    if (fs::is_directory(e)) return e;
  }
  fs::path p = fs::current_path();
  for (int i = 0; i < 8 && !p.empty(); p = p.parent_path(), ++i) {
    auto cand = p / "tests" / "fixtures" / "canonical";
    if (fs::is_directory(cand)) return cand;
  }
  return {};
}

std::optional<std::string> read_file(const fs::path& p) {
  std::ifstream f(p, std::ios::binary);
  if (!f) return std::nullopt;
  std::ostringstream ss;
  ss << f.rdbuf();
  return ss.str();
}

// Expected-file escapes: \\ and \xHH only (see fixtures README); a single
// trailing newline is stripped.
std::string unescape(std::string_view s) {
  if (!s.empty() && s.back() == '\n') s.remove_suffix(1);
  std::string out;
  for (size_t i = 0; i < s.size(); ++i) {
    if (s[i] != '\\') { out += s[i]; continue; }
    if (i + 1 >= s.size()) { out += '\\'; break; }
    if (s[i + 1] == '\\') { out += '\\'; ++i; continue; }
    if (s[i + 1] == 'x' && i + 3 < s.size()) {
      auto hex = [](char c) -> int {
        if (c >= '0' && c <= '9') return c - '0';
        if (c >= 'a' && c <= 'f') return c - 'a' + 10;
        if (c >= 'A' && c <= 'F') return c - 'A' + 10;
        return -1;
      };
      const int hi = hex(s[i + 2]), lo = hex(s[i + 3]);
      if (hi >= 0 && lo >= 0) {
        out += static_cast<char>(hi * 16 + lo);
        i += 3;
        continue;
      }
    }
    out += s[i];  // not an escape we define: literal backslash
  }
  return out;
}
}  // namespace

TEST(canonical_fixture_corpus) {
  const fs::path dir = find_dir();
  if (dir.empty()) {
    std::cout << "note: fixture dir not found from CWD=" << fs::current_path()
              << " — skipping\n";
    return;
  }
  std::vector<fs::path> docs;
  for (const auto& de : fs::directory_iterator(dir)) {
    if (de.path().extension() == ".json") docs.push_back(de.path());
  }
  std::sort(docs.begin(), docs.end());
  if (docs.empty()) {
    std::cout << "note: no fixtures yet in " << dir << "\n";
    return;
  }
  size_t checked = 0;
  for (const auto& doc : docs) {
    const auto body = read_file(doc);
    REQUIRE(body.has_value());
    const auto exp_raw = read_file(doc.parent_path() /
                                  (doc.stem().string() + ".expected"));
    REQUIRE_MSG(exp_raw.has_value(),
                "missing .expected for " + doc.filename().string());
    auto pr = parse(*body);
    const auto* v = std::get_if<Value>(&pr);
    REQUIRE_MSG(v != nullptr, "fixture does not parse: " + doc.filename().string());
    const auto got = canonical_prompt(*v);
    REQUIRE_MSG(got.has_value(),
                "unexpected digest failure: " + doc.filename().string());
    if (*got != unescape(*exp_raw)) {
      std::cout << "  mismatch in " << doc.filename().string() << "\n";
    }
    CHECK_EQ(*got, unescape(*exp_raw));
    ++checked;
  }
  std::cout << checked << " fixture pair(s) verified\n";
}

TEST_MAIN()
