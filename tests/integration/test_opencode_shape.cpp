// tests/integration — app-integration §3 test_opencode_shape: replay the
// recorded OpenCode-style request bodies (tests/fixtures/canonical/
// s04..s07 — anonymized REAL captures: 22 KB tool-heavy payloads with a
// long system prompt, tools arrays, tool_call turns) through
// llmp → mockllama, discovering the corpus exactly like
// tests/json/test_canonical_fixtures.cpp ($LLMP_FIXTURE_DIR, else nearest
// ancestor of CWD containing tests/fixtures/canonical).
//
// Per fixture, pinned:
//   1. HTTP 200 + a parseable streamed response (SSE `data:` events, every
//      payload JSON, terminating `data: [DONE]`);
//   2. digest-stable: the same fixture sent twice — sequentially, on two
//      different RawConn connections — gets the SAME X-LLMP-Backend, AND
//      the second delivery reports mockllama timing_ms.prompt_eval_ms ==
//      0.0 (full LCP slot hit). The first delivery reports a strictly
//      larger prompt_eval_ms, so the pair pins that the 22 KB body arrived
//      at the backend BYTE-IDENTICAL through the whole pipeline — the §8
//      verbatim-preservation invariant on production-shaped payloads.
//   3. placement is deterministic across repeats (per-fixture; different
//      fixtures may bind to different backends — only repeatability is
//      asserted).
//
// Plus one hand-built production-shaped body (multi-part content array,
// assistant tool_calls turn, tool result, tools array, reasoning params):
// changing ONLY the volatile llmp-spec §6.1 keys (temperature / stream /
// top_p) on an otherwise-identical body must NOT change the binding — the
// volatile blacklist pinned end-to-end — and the cache still hits
// (prompt_eval_ms == 0.0) because the prompt bytes themselves are unchanged.
#include "proc_env.hpp"

#include <llmp/test/test.hpp>

#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <memory>
#include <sstream>
#include <string>
#include <vector>

#include <algorithm>

namespace {

using namespace itest;
namespace fs = std::filesystem;

// Same resolution mechanism as tests/json/test_canonical_fixtures.cpp.
fs::path find_fixture_dir() {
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

std::string read_file(const fs::path& p) {
  std::ifstream f(p, std::ios::binary);
  return std::string((std::istreambuf_iterator<char>(f)),
                     std::istreambuf_iterator<char>());
}

// Raw SSE `data:` payloads in arrival order (RawConn already decoded the
// chunked framing — body bytes are llmp's verbatim relay of mockllama's).
std::vector<std::string> sse_payloads(const std::string& body) {
  std::vector<std::string> out;
  const std::string marker = "data: ";
  size_t at = 0;
  while ((at = body.find(marker, at)) != std::string::npos) {
    const size_t end = body.find("\n\n", at + marker.size());
    if (end == std::string::npos) break;
    out.push_back(body.substr(at + marker.size(), end - at - marker.size()));
    at = end;
  }
  return out;
}

// prompt_eval_ms from a streamed body: the payload carrying timing_ms.
// Returns <0 when absent/unparsable.
double stream_prompt_eval_ms(const std::string& body) {
  for (const auto& payload : sse_payloads(body)) {
    if (payload.find("timing_ms") == std::string::npos) continue;
    const auto parsed = llmp::json::parse(payload);
    const Value* v = std::get_if<Value>(&parsed);
    if (!v) return -2.0;
    return v->at("timing_ms").at("prompt_eval_ms").as_double(-3.0);
  }
  return -1.0;
}

// One full streamed exchange on a FRESH connection; returns the backend
// header and stashes the decoded body + timing.
struct Sent {
  bool ok = false;
  int status = 0;
  std::string backend;
  std::string body;
  double pe_ms = -9.0;
};

Sent send_stream(uint16_t port, const std::string& body_bytes) {
  Sent s;
  RawConn c;
  if (!c.connect(port)) return s;
  if (!c.post("/v1/chat/completions", body_bytes)) return s;
  if (!c.await_complete(std::chrono::milliseconds(llmp::test::latency(20000).count())))
    return s;
  s.ok = true;
  s.status = c.status();
  s.backend = c.header("X-LLMP-Backend");
  s.body = c.body();
  s.pe_ms = stream_prompt_eval_ms(s.body);
  return s;
}

// Hand-built production-shaped body: multi-part content, tool_calls turn,
// tool result, tools array, reasoning params. Only the volatile §6.1 keys
// (stream/temperature/top_p) vary between variants.
std::string handbuilt(bool stream, double temperature, double top_p) {
  std::ostringstream b;
  b << "{\"model\":\"mock-model\",\"messages\":["
    << "{\"role\":\"system\",\"content\":[{\"type\":\"text\",\"text\":\"You are a "
       "test harness agent.\\nBe terse.\"},"
       "{\"type\":\"text\",\"text\":\"Extra harness notes keep this canonical "
       "prefix unique among fixtures.\"}]},"
    << "{\"role\":\"user\",\"content\":\"handbuilt multipart probe "
       "aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa"
       "aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa\"},"
    << "{\"role\":\"assistant\",\"content\":\"I will call a tool.\",\"tool_calls\":"
       "[{\"id\":\"call_1\",\"type\":\"function\",\"function\":{\"name\":\"read_file\","
       "\"arguments\":\"{\\\"path\\\":\\\"/tmp/handmade\\\"}\"}}]},"
    << "{\"role\":\"tool\",\"tool_call_id\":\"call_1\",\"content\":\"file contents: "
       "hello from the handmade probe\"},"
    << "{\"role\":\"assistant\",\"content\":\"The file says hello.\"},"
    << "{\"role\":\"user\",\"content\":\"now answer with a short greeting\"}],"
    << "\"tools\":[{\"type\":\"function\",\"function\":{\"name\":\"read_file\","
       "\"description\":\"Read a file\",\"parameters\":{\"type\":\"object\",\"properties\":"
       "{\"path\":{\"type\":\"string\"}},\"required\":[\"path\"]}}}],";
  b << "\"stream\":" << (stream ? "true" : "false");
  b << ",\"temperature\":" << temperature;
  b << ",\"top_p\":" << top_p;
  b << ",\"reasoning_effort\":\"low\"}";
  return b.str();
}

}  // namespace

TEST(opencode_shape_fixture_replay) {
  const fs::path dir = find_fixture_dir();
  REQUIRE_MSG(!dir.empty(), "fixture corpus not found (LLMP_FIXTURE_DIR unset, no "
                            "tests/fixtures/canonical ancestor)");
  std::vector<std::string> names;
  for (const auto& de : fs::directory_iterator(dir)) {
    const std::string fn = de.path().filename().string();
    // Zero-padded corpus names (sNN_*): the shape digit is at index 2.
    if (fn.size() < 6 || fn.compare(0, 2, "s0") != 0 || fn[2] < '4' || fn[2] > '7' ||
        fn.compare(fn.size() - 5, 5, ".json") != 0)
      continue;
    names.push_back(fn);
  }
  std::sort(names.begin(), names.end());
  REQUIRE_MSG(names.size() >= 4, "expected s04..s07 fixtures, found " +
                                     std::to_string(names.size()));

  MockProc b1{{"--port", "0", "--slots", "1", "--speed", "500", "--tokens", "8"}};
  MockProc b2{{"--port", "0", "--slots", "1", "--speed", "500", "--tokens", "8"}};
  REQUIRE(b1.started() && b2.started());

  const std::vector<std::string> args{
      "--port", "0",
      "--backend", "b1=http://127.0.0.1:" + std::to_string(b1.port()) + ",slots=1,speed=2",
      "--backend", "b2=http://127.0.0.1:" + std::to_string(b2.port()) + ",slots=1,speed=2",
      "--health-interval", "0.2",
      "--queue-timeout", "30",
      "--status-interval", "0"};
  const std::unique_ptr<LmpProc> llmp = std::make_unique<LmpProc>(args);
  REQUIRE(llmp->started());
  REQUIRE(llmp->port() != 0);
  REQUIRE_MSG(wait_backends_healthy(llmp->port(), latency(15000)),
              "backends never came UP:\n" + llmp->log_contents());

  for (const auto& name : names) {
    const std::string body_bytes = read_file(dir / name);
    REQUIRE_MSG(body_bytes.size() > 1000, name + ": fixture body missing");

    const Sent first = send_stream(llmp->port(), body_bytes);
    REQUIRE_MSG(first.ok, name + ": first send did not complete");
    CHECK_EQ(first.status, 200);
    CHECK_TRUE(!first.backend.empty());
    // parseable streamed response: real payloads + clean [DONE]
    const std::vector<std::string> payloads = sse_payloads(first.body);
    CHECK_TRUE(payloads.size() >= 3);
    CHECK_EQ(payloads.empty() ? std::string() : payloads.back(), std::string("[DONE]"));
    CHECK_TRUE(first.body.find("tok7") != std::string::npos);
    // full uncached prefill reported on the first delivery
    CHECK_TRUE(first.pe_ms > 0.0);

    const Sent second = send_stream(llmp->port(), body_bytes);
    REQUIRE_MSG(second.ok, name + ": second send did not complete");
    CHECK_EQ(second.status, 200);
    // digest-stable: identical binding on the repeat (§6.1/§6.2 through the
    // full pipeline)…
    CHECK_EQ(second.backend, first.backend);
    // …AND byte-identical arrival: full LCP slot hit ⇒ zero uncached cost,
    // strictly below the first delivery's prefill cost (§8 invariant).
    CHECK_TRUE(second.pe_ms >= 0.0);
    CHECK_TRUE(second.pe_ms < first.pe_ms);
    CHECK_TRUE(second.pe_ms == 0.0);
  }

  // Hand-built shape + §6.1 volatile-blacklist end-to-end.
  {
    const Sent a = send_stream(llmp->port(), handbuilt(true, 0.2, 0.9));
    REQUIRE_MSG(a.ok, "handbuilt stream send failed");
    CHECK_EQ(a.status, 200);
    const std::string done_marker =
        sse_payloads(a.body).empty() ? std::string() : sse_payloads(a.body).back();
    CHECK_EQ(done_marker, std::string("[DONE]"));
    CHECK_TRUE(a.pe_ms > 0.0);  // cold slot: full prefill reported

    // Same body, volatile keys changed (stream=false ⇒ buffered shape,
    // temperature/top_p nudged): SAME binding, cache still warm.
    RawConn c;
    REQUIRE(c.connect(llmp->port()));
    const std::string vb = handbuilt(false, 0.7, 0.3);
    REQUIRE(c.post("/v1/chat/completions", vb));
    CHECK_TRUE(c.await_complete(latency(20000)));
    CHECK_EQ(c.status(), 200);
    CHECK_EQ(c.header("X-LLMP-Backend"), a.backend);  // §6.1: volatile keys
                                                       // must not move the
                                                       // binding
    const auto parsed = llmp::json::parse(c.body());   // buffered: JSON body
    const Value* v = std::get_if<Value>(&parsed);
    REQUIRE_MSG(v != nullptr, "handbuilt non-stream body is not JSON");
    CHECK_TRUE(v->at("choices").size() >= 1);
    const double pe = v->at("timing_ms").at("prompt_eval_ms").as_double(-1.0);
    CHECK_TRUE(pe == 0.0);  // prompt bytes unchanged ⇒ cache survives params
  }

  CHECK_EQ(llmp->terminate(), 0);
  CHECK_EQ(b1.terminate(), 0);
  CHECK_EQ(b2.terminate(), 0);
}

int main(int argc, char** argv) {
  itest::resolve_bins(argv[0]);
  return llmp::test::run_all(argc > 1 ? argv[1] : nullptr);
}
