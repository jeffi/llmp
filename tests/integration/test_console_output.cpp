// tests/integration — app-integration §3 test_console_output (llmp-spec §9,
// status.md §3): llmp subprocess stderr captured with
// `--status-interval 0.2 --log-level debug` while traffic flows.
//
// Pinned here (end-to-end, against the REAL stderr byte stream — the byte
// shapes themselves are golden-tested in tests/status):
//   * periodic `status` line appears while traffic flows, carrying the
//     backend summary `●active/slots` and the `| q:BIND:CLIENTS` tail;
//   * t/s figure within ±20% of mockllama's configured speed (10 tok/s)
//     once the estimator's 2 s warm window has passed (status.md §4: 2 s
//     sliding window, EWMA α=0.3, 1 s progress cadence, first window rate
//     seeds the estimate — so every status line showing ≥25 streamed tokens
//     must already read 8…12);
//   * dirty-only suppression: fully idle → status lines stop (at most ONE
//     trailing line per §3 across a 1.5 s window = 7+ intervals), and the
//     capture is proven live by traffic resuming the lines afterwards;
//   * `done` line per request and `bind    …→… reason:load` for a fresh
//     conversation;
//   * `--no-request-log`: `done` lines gone, `status`/`bind` lines remain;
//   * `--log-json`: EVERY stderr line parses as a JSON object, event
//     records carry the golden key sets (§3 record contract), and the JSONL
//     stream REPLACES human console lines (no "[HH:MM:SS] …" human lines
//     mixed in — the console view must not be wired in JSONL mode).
#include "proc_env.hpp"

#include <llmp/test/test.hpp>

#include <algorithm>
#include <chrono>
#include <memory>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

namespace {

using namespace itest;

std::string filler(int i) {
  std::string s = "console conversation " + std::to_string(i) + ": ";
  while (s.size() < 1150) s += "one-two-three-four-five-six ";
  return s;
}

std::string chat(int i) {
  return "{\"model\":\"mock-model\",\"messages\":[{\"role\":\"user\",\"content\":\"" +
         filler(i) + "\"}],\"stream\":true}";
}

std::vector<std::string> split_lines(const std::string& text) {
  std::vector<std::string> out;
  size_t start = 0;
  for (;;) {
    const size_t nl = text.find('\n', start);
    out.push_back(text.substr(start, nl == std::string::npos ? std::string::npos
                                                             : nl - start));
    if (nl == std::string::npos) break;
    start = nl + 1;
  }
  return out;
}

size_t count_lines_containing(const std::string& log, std::string_view needle) {
  size_t n = 0;
  for (const auto& line : split_lines(log))
    if (line.find(needle) != std::string::npos) ++n;
  return n;
}

// Parses every "[ts] status  … [p<sess> <EST>t/s·<TK>t] …" live bracket of
// `line`: returns tokens seen (TK) and the per-session estimate (EST).
// ok=false when the line carries no live bracket yet.
struct LiveEst {
  bool ok = false;
  double est = 0.0;
  long long tokens = 0;
};

LiveEst parse_live_est(const std::string& line) {
  LiveEst r;
  const size_t lb = line.find(" [p");  // live bracket: " [psession ESTt/s·TKt]"
  if (lb == std::string::npos) return r;
  const size_t mid = line.find("\xc2\xb7", lb);  // "·" U+00B7 (UTF-8)
  if (mid == std::string::npos) return r;
  const size_t ts_at = line.rfind("t/s", mid);  // "<EST>t/s·"
  if (ts_at == std::string::npos || ts_at <= lb + 2) return r;
  size_t num_start = ts_at;
  while (num_start > lb && (isdigit((unsigned char)line[num_start - 1]) ||
                            line[num_start - 1] == '.'))
    --num_start;
  const std::string est_txt = line.substr(num_start, ts_at - num_start);
  const std::string tok_txt = [&] {
    size_t i = mid + 2;  // skip the 2-byte "·"
    size_t j = i;
    while (j < line.size() && isdigit((unsigned char)line[j])) ++j;
    return line.substr(i, j - i);
  }();
  if (est_txt.empty() || tok_txt.empty()) return r;
  r.est = std::strtod(est_txt.c_str(), nullptr);
  r.tokens = std::strtoll(tok_txt.c_str(), nullptr, 10);
  r.ok = true;
  return r;
}

}  // namespace

TEST(console_status_lines_and_suppression) {
  MockProc solo{{"--port", "0", "--slots", "1", "--speed", "10", "--tokens", "60"}};
  REQUIRE_MSG(solo.started(), "mockllama spawn failed");

  const std::vector<std::string> args{
      "--port", "0",
      "--backend",
      "solo=http://127.0.0.1:" + std::to_string(solo.port()) + ",slots=1,speed=10",
      "--status-interval", "0.2",
      "--log-level", "debug"};
  const std::unique_ptr<LmpProc> llmp = std::make_unique<LmpProc>(args);
  REQUIRE(llmp->started());
  REQUIRE(llmp->port() != 0);
  REQUIRE_MSG(wait_backends_healthy(llmp->port(), latency(15000)),
              "backend never came UP:\n" + llmp->log_contents());

  // One streamed request (60 tok @ 10 t/s ≈ 6 s): plenty of 0.2 s intervals
  // for the estimator's 2 s warm window to fall behind us.
  RawConn c1;
  REQUIRE_MSG(c1.connect(llmp->port()), "client connect failed");
  REQUIRE(c1.post("/v1/chat/completions", chat(1)));
  REQUIRE(c1.await_head(latency(8000)));
  CHECK_EQ(c1.header("X-LLMP-Backend"), std::string("solo"));

  // Status line with the backend summary appears while traffic flows.
  REQUIRE_MSG(wait_until(
                  [&] {
                    return llmp->log_contents().find("●1/1") != std::string::npos;
                  },
                  latency(8000)),
              "no ●active/slots status line during traffic:\n" + llmp->log_contents());

  CHECK_TRUE(c1.await_complete(latency(30000)));
  CHECK_TRUE(c1.body().find("[DONE]") != std::string::npos);

  // The server writes its `done` line AFTER relaying the final byte — the
  // client can observe completion before it hits the log (window widens
  // ~10× under TSan). Poll before snapshotting (await-then-assert doctrine).
  REQUIRE_MSG(wait_until(
                  [&] {
                    return llmp->log_contents().find("] done    ") != std::string::npos;
                  },
                  latency(5000)),
              "no done line after complete:\n" + llmp->log_contents());

  const std::string log = llmp->log_contents();

  // --- t/s within ±20% of the configured 10 tok/s after the warm window:
  // EVERY status line whose live bracket shows ≥ 25 streamed tokens must
  // already read 8…12, and at least one such line must exist.
  size_t warm_lines = 0, warm_in_band = 0;
  for (const auto& line : split_lines(log)) {
    if (line.find("] status  ") == std::string::npos) continue;
    const LiveEst est = parse_live_est(line);
    if (!est.ok || est.tokens < 25) continue;
    ++warm_lines;
    if (est.est >= 8.0 && est.est <= 12.0) ++warm_in_band;
  }
  CHECK_TRUE(warm_lines > 0);
  CHECK_EQ(warm_in_band, warm_lines);

  // The status line tail (queue/bind/clients totals) rendered too.
  CHECK_TRUE(log.find("| q:") != std::string::npos);

  // --- done + bind lines for the fresh conversation.
  CHECK_TRUE(count_lines_containing(log, "] done    ") >= 1);
  CHECK_TRUE(log.find("] done    ") != std::string::npos);
  CHECK_TRUE(log.find("→solo 200 ttft ") != std::string::npos);
  CHECK_TRUE(log.find("] bind    ") != std::string::npos);
  CHECK_TRUE(log.find("reason:load") != std::string::npos);

  // --- dirty-only suppression while fully idle: at most ONE trailing line
  // across 1.5 s (7+ intervals of 0.2 s), then traffic resumes the lines.
  std::this_thread::sleep_for(std::chrono::milliseconds(600));  // let trailing flush
  const size_t idle_before = count_lines_containing(llmp->log_contents(), "] status  ");
  std::this_thread::sleep_for(std::chrono::milliseconds(1500));
  const size_t idle_after = count_lines_containing(llmp->log_contents(), "] status  ");
  CHECK_TRUE(idle_after - idle_before <= 1);

  RawConn c2;
  REQUIRE_MSG(c2.connect(llmp->port()), "client connect failed");
  REQUIRE(c2.post("/v1/chat/completions", chat(2)));
  CHECK_TRUE(c2.await_complete(latency(30000)));
  REQUIRE_MSG(wait_until(
                  [&] {
                    return count_lines_containing(llmp->log_contents(),
                                                  "] done    ") >= 2;
                  },
                  latency(5000)),
              "second done line missing:\n" + llmp->log_contents());
  const std::string log2 = llmp->log_contents();
  CHECK_TRUE(count_lines_containing(log2, "] status  ") > idle_after);   // capture live
  CHECK_EQ(count_lines_containing(log2, "] done    "), std::size_t{2});  // per request

  CHECK_EQ(llmp->terminate(), 0);
  CHECK_EQ(solo.terminate(), 0);
}

TEST(console_no_request_log) {
  MockProc solo{{"--port", "0", "--slots", "1", "--speed", "10", "--tokens", "30"}};
  REQUIRE_MSG(solo.started(), "mockllama spawn failed");

  const std::vector<std::string> args{
      "--port", "0",
      "--backend",
      "solo=http://127.0.0.1:" + std::to_string(solo.port()) + ",slots=1,speed=10",
      "--status-interval", "0.2",
      "--no-request-log"};
  const std::unique_ptr<LmpProc> llmp = std::make_unique<LmpProc>(args);
  REQUIRE(llmp->started());
  REQUIRE(llmp->port() != 0);
  REQUIRE_MSG(wait_backends_healthy(llmp->port(), latency(15000)),
              "backend never came UP:\n" + llmp->log_contents());

  RawConn c1;
  REQUIRE_MSG(c1.connect(llmp->port()), "client connect failed");
  REQUIRE(c1.post("/v1/chat/completions", chat(3)));
  CHECK_TRUE(c1.await_complete(latency(30000)));

  const std::string log = llmp->log_contents();
  CHECK_EQ(count_lines_containing(log, "] done    "), std::size_t{0});  // suppressed
  CHECK_TRUE(log.find("] status  ") != std::string::npos);              // status stays
  CHECK_TRUE(log.find("] bind    ") != std::string::npos);              // bind stays
  CHECK_TRUE(log.find("●1/1") != std::string::npos);

  CHECK_EQ(llmp->terminate(), 0);
  CHECK_EQ(solo.terminate(), 0);
}

TEST(console_jsonl_replaces_human_lines) {
  MockProc solo{{"--port", "0", "--slots", "1", "--speed", "10", "--tokens", "25"}};
  REQUIRE_MSG(solo.started(), "mockllama spawn failed");

  const std::vector<std::string> args{
      "--port", "0",
      "--backend",
      "solo=http://127.0.0.1:" + std::to_string(solo.port()) + ",slots=1,speed=10",
      "--status-interval", "0.2",
      "--log-level", "debug",
      "--log-json"};
  const std::unique_ptr<LmpProc> llmp = std::make_unique<LmpProc>(args);
  REQUIRE(llmp->started());
  REQUIRE(llmp->port() != 0);
  REQUIRE_MSG(wait_backends_healthy(llmp->port(), latency(15000)),
              "backend never came UP:\n" + llmp->log_contents());

  // r1 in flight; r2 then queues behind it (slots=1) → queue join/leave
  // events land in the stream too.
  RawConn r1, r2;
  REQUIRE(r1.connect(llmp->port()) && r2.connect(llmp->port()));
  REQUIRE(r1.post("/v1/chat/completions", chat(4)));
  REQUIRE_MSG(wait_until(
                  [&] {
                    const Value st = stats(llmp->port());
                    const Value* b = stats_backend(st, "solo");
                    return b && b->at("active").as_int(0) == 1;
                  },
                  latency(8000)),
              "r1 never went active:\n" + llmp->log_contents());
  REQUIRE(r2.post("/v1/chat/completions", chat(5)));
  CHECK_TRUE(r1.await_complete(latency(30000)));
  CHECK_TRUE(r2.await_complete(latency(30000)));
  CHECK_EQ(llmp->terminate(), 0);  // flush the final retirement records

  // ---- every stderr line is a JSON object; golden key sets (§3); NO human
  // lines mixed in (status.md §3: JSONL fully replaces human console lines).
  static const std::vector<std::pair<std::string, std::vector<std::string>>> kGolden = {
      // key sets match status test_jsonl_schema (binding M2 golden): the
      // backend-state record carries `name`, NOT a `backend` key.
      {"backend", {"detail", "ev", "healthy", "name", "ts"}},
      {"start", {"backend", "ev", "kind", "req_bytes", "session", "stream", "ts"}},
      {"progress", {"backend", "ev", "session", "tokens", "ts"}},
      {"done",
       {"backend", "cache_n", "client_aborted", "dur_ms", "ev", "k_admit", "k_end",
        "prompt_ms", "prompt_n", "retried", "session", "status", "tokens", "tps",
        "ttft_ms", "ts", "upstream_failed"}},
      {"queue", {"backend", "depth", "ev", "ts"}},
      {"timeout", {"backend", "ev", "session", "ts", "waited_ms"}},
      {"alert", {"code", "detail", "ev", "severity", "ts"}},
      {"bind", {"backend", "ev", "reason", "session", "ts"}},
      {"evict", {"backend", "ev", "reason", "session", "ts"}},
  };
  static const std::vector<std::string> kLogKeys = {"level", "module", "msg", "ts"};

  const std::string log = llmp->log_contents();
  size_t n_events = 0, n_loglines = 0, n_keyset_bad = 0;
  std::vector<std::string> seen_evs;
  bool done_session_full = false, backend_up = false;
  const auto lines = split_lines(log);
  for (size_t li = 0; li < lines.size(); ++li) {
    const std::string& line = lines[li];
    if (line.empty()) continue;
    CHECK_TRUE(line.front() == '{');  // EVERY line is JSON — human lines are gone
    const auto parsed = llmp::json::parse(line);
    const Value* v = std::get_if<Value>(&parsed);
    if (v == nullptr) {  // diagnostics: raw context around the offender
      std::string ctx = "stderr line is not JSON: " + line + "\n  context:";
      for (size_t c = li > 3 ? li - 3 : 0; c + 1 < li + 8 && c < lines.size(); ++c)
        ctx += "\n  | " + lines[c];
      REQUIRE_MSG(v != nullptr, ctx.c_str());
    }
    CHECK_TRUE(v->is_object());
    std::vector<std::string> keys;
    for (const auto& kv : v->items()) keys.push_back(kv.first);
    std::sort(keys.begin(), keys.end());
    const std::string ev_name(v->at("ev").as_string());
    if (!ev_name.empty()) {
      ++n_events;
      const auto it = std::find_if(
          kGolden.begin(), kGolden.end(),
          [&](const auto& g) { return g.first == ev_name; });
      std::vector<std::string> want =
          it != kGolden.end() ? it->second : std::vector<std::string>{};
      std::sort(want.begin(), want.end());  // table is order-tolerant
      if (it == kGolden.end() || want != keys) {
        ++n_keyset_bad;
        std::cout << "  odd event line: " << line << "\n  got keys:";
        for (const auto& k : keys) std::cout << " " << k;
        std::cout << "\n";
      }
      if (std::find(seen_evs.begin(), seen_evs.end(), ev_name) == seen_evs.end())
        seen_evs.push_back(ev_name);
      if (ev_name == "done") {
        const std::string sid = std::string(v->at("session").as_string());
        if (sid.size() > 8 && sid.front() == 'p') done_session_full = true;
      }
      if (ev_name == "backend" && v->at("healthy").as_bool(false)) backend_up = true;
    } else if (keys == kLogKeys) {
      ++n_loglines;
    } else {
      ++n_keyset_bad;  // neither an event record nor a util::log record
      std::cout << "  odd line: " << line.substr(0, 160) << "\n";
    }
  }
  CHECK_TRUE(n_events > 0);
  CHECK_TRUE(n_loglines > 0);           // banner/Shutdown records present, as JSON
  CHECK_EQ(n_keyset_bad, std::size_t{0});
  for (const char* want : {"backend", "start", "done", "queue", "bind"})
    CHECK_TRUE(std::find(seen_evs.begin(), seen_evs.end(), std::string(want)) !=
               seen_evs.end());
  CHECK_TRUE(done_session_full);  // §3: FULL session id in the done record
  CHECK_TRUE(backend_up);
  // Human line shapes must be absent (no "[HH:MM:SS] status  ", no util
  // human prefix "] INFO [").
  CHECK_TRUE(log.find("] status  ") == std::string::npos);
  CHECK_TRUE(log.find("] INFO [") == std::string::npos);
  CHECK_TRUE(log.find("AddressSanitizer") == std::string::npos);

  CHECK_EQ(solo.terminate(), 0);
}

int main(int argc, char** argv) {
  itest::resolve_bins(argv[0]);
  return llmp::test::run_all(argc > 1 ? argv[1] : nullptr);
}
