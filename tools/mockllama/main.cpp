// mockllama — test-double llama.cpp server (app-integration.md §2).
//
// A real HTTP server on llmp_http (dogfooding), loopback only, exposing the
// llama.cpp surface from llamacpp.md §1 with test-controllable behavior via
// CLI. The llmp app/integration tests drive this binary as a subprocess.
//
// Endpoints (main port):
//   GET|HEAD /health                     200 {"status":"ok"} | 503 (--fail-health)
//   GET|HEAD /props                      properties (v0.4: --props-shape
//                                        modern|strata, --no-props-endpoint ⇒ 404)
//   GET|HEAD /metrics                    scoreboard (v0.4: --metrics-shape
//                                        none ⇒ 404 | strata ⇒ ~15 KB vendor
//                                        JSON | prometheus ⇒ text/plain)
//   GET|HEAD /v1/models                  OpenAI model list (--model NAMES)
//   GET|HEAD /slots                      live slot array (501 --no-slots-endpoint)
//   POST     /slots/{id}?action=erase    clear slot cache (+erase_count)
//   POST     /v1/chat/completions        SSE (--speed pacing) or full object
//   POST     /v1/completions             same, text-completion shapes
//   POST     /completion                 legacy shape, NON-streaming only
//      (M7: n_predict overrides --tokens; the measured tier's idle rate
//       probe targets it. All three are closed with ZERO response bytes under --fail-before-head,
//       while every read above keeps answering 200 — the §7.3 pre-head failure
//       on a backend the poller still calls healthy)
//   GET|HEAD /control/release?n=N        complete oldest N held requests
//   GET|HEAD /control/state              live JSON (same fields as --state-file)
// Control endpoints are always mounted on the main port; with --control-port P
// they ALSO get a dedicated listener (stays responsive while the model side is
// saturated or --fail-hang wedges the main port).
//
// Port discovery (not pinned by §2; brief pins "port 0 + print bound port"):
//   stdout line  "mockllama listening on 127.0.0.1:<port>"
//   stdout line  "mockllama control on 127.0.0.1:<port>"   (with --control-port)
// All logs go to stderr so stdout is a clean machine-readable handshake.
//
// Two flags share the word "prefill" and mean unrelated things (usage() and
// the Cfg block carry the full text):
//   --prefill-ms MS     SLOT-SHAPE simulation — synthetic busy-slot
//                       occupancy: how long --slots-shape strata holds
//                       is_processing true on a slot. Touches no timing.
//   --prefill-floor MS  TIMINGS REPORTING ONLY (decision #41) — the per-turn
//                       floor a real box spends inside the prompt_ms it
//                       reports: added to prompt_ms on turns with
//                       prompt_n > 0, leaving pacing, wall clock and
//                       prompt_n/cache_n exactly as --speed made them.
//                       --prefill-floor-after N=MS switches that floor at
//                       generation N+1, as --speed-after switches rate.
#include <cerrno>
#include <csignal>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>

#include <arpa/inet.h>
#include <netinet/in.h>
#include <sys/socket.h>
#include <unistd.h>

#include <algorithm>
#include <atomic>
#include <cmath>
#include <chrono>
#include <condition_variable>
#include <deque>
#include <fstream>
#include <mutex>
#include <optional>
#include <set>
#include <span>
#include <string>
#include <string_view>
#include <thread>
#include <unordered_set>
#include <variant>
#include <vector>

#include <llmp/http/message.hpp>
#include <llmp/http/server.hpp>
#include <llmp/json/json.hpp>
#include <llmp/util/hash.hpp>
#include <llmp/util/log.hpp>
#include <llmp/util/signal.hpp>
#include <llmp/util/str.hpp>
#include <llmp/util/time.hpp>

namespace {

// Short module aliases (mockllama is a single TU; keeps the body readable).
namespace util = llmp::util;
namespace json = llmp::json;
namespace http = llmp::http;
using http::Headers;
using http::Method;
using http::Request;
using Sink = http::Server::Sink;

constexpr std::string_view kModule = "mockllama";
constexpr int64_t kSlotCtx = 4096;  // n_ctx reported by /slots + /props

// ------------------------------------------------------------------ config ---

struct Cfg {
  uint16_t port = 0;              // --port (required; 0 = ephemeral)
  uint16_t control_port = 0;      // --control-port (0 = none; 0-arg also ephemeral)
  bool has_control_port = false;
  int slots = 1;                  // --slots (mirrors llama-server -np)
  std::vector<std::string> models{ "mock-model" };
  double speed = 4.0;             // --speed tok/s (streaming pace + timings)
  // --speed-after N=VAL: generations 1..N report --speed, N+1.. report VAL
  // (TIMINGS REPORTING ONLY — streaming pacing keeps --speed). Models a box
  // that got faster/slower mid-life so the M6c drift witness can be pinned.
  int64_t speed_after = 0;        // 0 = disabled
  double speed_after_val = 0.0;
  // --prefill-floor MS: the per-turn FLOOR a real box spends INSIDE the
  // number it reports as prompt_ms — cache lookup, batch admission, first
  // token — measured near 330 ms on a live box (decision #41, workplan-41
  // §1/§5). Reported on turns with prompt_n > 0; a turn that re-evaluated
  // nothing still reports 0, because that asymmetry IS the defect a fit has
  // to see. TIMINGS REPORTING ONLY, exactly like --speed-after: pacing,
  // wall-clock behavior and prompt_n/cache_n stay what --speed and the slot
  // LCP already produce. NOT --prefill-ms (below), which is slot-shape
  // simulation — synthetic busy-slot OCCUPANCY for --slots-shape strata —
  // and not a queue measure. Default 0 ⇒ prompt_ms is exactly
  // uncached_chars·1000/speed, i.e. every pre-#41 golden stands.
  int64_t prefill_floor_ms = 0;
  // --prefill-floor-after N=MS: generations 1..N report --prefill-floor,
  // N+1.. report MS (TIMINGS REPORTING ONLY, same precedent as --speed-after
  // and the same witness — a box whose floor appears or disappears mid-life).
  int64_t prefill_floor_after = 0;       // 0 = disabled
  int64_t prefill_floor_after_ms = 0;
  // --load-curve (M6d, decision #31; M7 generalized, decision #39): the
  // REPORTED per-stream tps falls with the number of streams sharing the box.
  // "flat" (default) = speed regardless of k (jaguar-class). "reciprocal" =
  // speed ÷ k (taddy-class; the v0.4 identity form, kept bit-exact).
  // "pow:<a1>:<kstar>:<a2>" = the piecewise power law llmp itself fits at
  // --tune=measured — ratio r(k) = k^-a1 up to the knot kstar,
  // kstar^-a1·(k/kstar)^-a2 beyond — so integration tests can PLANT a curve
  // the measured tier must recover. Timings-only like --speed-after:
  // streaming pacing and prompt_ms keep the nominal --speed.
  bool curve_flat = true;
  bool curve_recip = false;
  bool curve_pow = false;
  double pow_a1 = 1.0;      // meaningful only with curve_pow
  int pow_kstar = 1;
  double pow_a2 = 1.0;
  int64_t first_token_delay_ms = 0;
  int64_t tokens = 8;             // --tokens (completion length)
  bool hold = false;
  bool fail_connect = false;
  bool fail_health = false;
  bool no_slots_endpoint = false;
  // The completion SURFACES (v0.5.2). The live fleet's wrapper answers
  // /v1/chat/completions and NOTHING else — /completion and /v1/completions are
  // both 404 — which is exactly the shape llmp's idle rate probe had never met
  // (it assumed stock llama.cpp's legacy /completion). Each flag removes one
  // surface the way the real build does: a 404, not a hang or a 501. All three
  // together are the other honest case: a box that generates nowhere llmp can
  // ask, where the probe latches "no probeable route" and stops.
  bool no_completion_endpoint = false;        // legacy /completion → 404
  bool no_v1_completions_endpoint = false;    // /v1/completions → 404
  bool no_chat_endpoint = false;              // /v1/chat/completions → 404
  std::string slots_shape = "modern";  // --slots-shape: "alt" = is_processing +
                                       // n_prompt_tokens, no cache counters;
                                       // "strata" = alt fields whose flag only
                                       // covers the prefill phase
  int64_t prefill_ms = 400;         // --prefill-ms: how long --slots-shape
                                    // strata keeps is_processing true per slot
  // /props identity document (v0.4). "modern" (default) keeps the fields a
  // stock llama-server answers (n_ctx, model_path_aliases, build_info=
  // mockllama-0.0.0) — every pre-v0.4 expectation holds. "strata" replays the
  // shape captured live 2026-12-08: model_alias, total_slots, a nested
  // default_generation_settings.n_ctx, modalities.vision, is_sleeping, and a
  // chat_template big enough (10 KB) that a reader which copies it is caught
  // putting decoration in its documents. --no-props-endpoint answers 404 (the
  // stock llama.cpp reality the findings measured).
  bool no_props_endpoint = false;
  std::string props_shape = "modern";
  std::string props_build;          // --props-build override (else per shape)
  int64_t props_total_slots = -1;   // -1 = report the --slots count
  bool props_vision = true;         // modalities.vision in the strata shape
  bool props_sleeping = false;      // is_sleeping
  // /metrics scoreboard (v0.4). "none" (default) answers 404 — the stock
  // llama.cpp reality (no --metrics flag). "strata" replays the captured
  // vendor document at its measured cost profile (~15 KB: a 12-row requests
  // ring, 60x10 history samples, hardware sections), so tests prove the
  // parse boundary keeps ~1.8 KB and drops the ~13 KB of decoration (markers
  // in the decoration catch any reader that copies it). "prometheus" answers
  // text/plain like a stock llama.cpp built --metrics — the second
  // Unsupported witness.
  std::string metrics_shape = "none";
  std::string metrics_state = "idle";  // live.state: idle | generating
  int64_t metrics_queued = 0;
  int64_t metrics_running = 0;
  double metrics_tok_s = 42.0;         // live.tok_s while generating
  int64_t metrics_requests = 1091;     // totals.requests
  int64_t metrics_prompt_tokens = 1000000;
  int64_t metrics_reused = 978000;     // 97.8%: the mason-class reuse ratio
  int64_t metrics_output_tokens = 877611;
  // --metrics-count-load (M7, decision #39): totals.output_tokens and
  // totals.decode_ms ACCRUE from the simulated decodes on top of the static
  // replay base — what a REAL llama.cpp --metrics does. Per-slot accounting
  // exactly as the vendor's: each generation contributes its own reported
  // decode window (predicted_ms), so at k streams the delta ratio comes out
  // the curve ratio, no ÷k anywhere. OFF by default: the captured static
  // replay (v0.4 parse tests) is untouched.
  bool metrics_count_load = false;

  bool fail_hang = false;
  // The §7.3 retry window as a mode: /health, /props, /metrics, /slots and
  // /v1/models all answer normally, while every model POST dies with ZERO
  // response bytes. A backend can therefore be HEALTHY at admission and still
  // refuse the proxied request before the head — the restarting/wedging
  // llama-server that §7.3 says produces a retry (and the window #14 needed;
  // --fail-connect cannot stand in, because a backend that never answers
  // /health is never admitted and so never emits a Start at all).
  bool fail_before_head = false;
  int64_t fail_after = 0;         // 0 = disabled
  bool echo_session = false;
  std::string state_file;
  int64_t sse_ping_interval_ms = 30000;  // "-- mockable interval" (§2)
  util::LogLevel log_level = util::LogLevel::Info;
};

Cfg g_cfg;

// ------------------------------------------------------------------ helpers ---

std::span<const std::byte> bs(std::string_view s) {
  return {reinterpret_cast<const std::byte*>(s.data()), s.size()};  // NOLINT
}

std::string sv(const llmp::http::Bytes& b) {
  return std::string(reinterpret_cast<const char*>(b.data()), b.size());  // NOLINT
}

std::string hex16(uint64_t v) {
  static const char* d = "0123456789abcdef";
  std::string out(16, '0');
  for (int i = 15; i >= 0; --i) {
    out[static_cast<size_t>(i)] = d[v & 0xFU];
    v >>= 4U;
  }
  return out;
}

std::string hash_hex(std::string_view s) {
  const util::Hash2 h = util::hash2(bs(s));
  return hex16(h.a) + hex16(h.b);
}

// The frozen json::Value API (json.md §1) exposes NO array-append; elements can
// only come from the parser. Same judgment call as status/view.cpp: compose
// arrays via dump→concat→parse round-trip (lossless: dump emits valid compact
// JSON, the parser preserves key order).
json::Value json_array(const std::vector<json::Value>& elems) {
  std::string text = "[";
  for (size_t i = 0; i < elems.size(); ++i) {
    if (i != 0) text += ',';
    text += json::dump(elems[i]);
  }
  text += ']';
  auto parsed = json::parse(text);
  if (auto* v = std::get_if<json::Value>(&parsed)) return std::move(*v);
  return json::Value::array();  // unreachable: dumps of Values always parse
}

json::Value error_body(int code, std::string_view msg) {
  json::Value err = json::Value::object();
  err["code"] = json::Value(static_cast<int64_t>(code));
  err["message"] = json::Value(std::string(msg));
  json::Value root = json::Value::object();
  root["error"] = std::move(err);
  return root;
}

void send_json(Sink& sink, int status, const json::Value& v, const Headers* extra = nullptr) {
  const std::string body = json::dump(v);
  Headers h;
  h.add("Content-Type", "application/json");
  h.add("Content-Length", std::to_string(body.size()));
  if (extra)
    for (const auto& f : extra->vec()) h.add(f.first, f.second);
  sink.write_head(status, h);
  sink.write_chunk(bs(body));
}

void method_not_allowed(Sink& sink, std::string_view allow) {
  Headers h;
  h.add("Allow", std::string(allow));
  send_json(sink, 405, error_body(405, "method not allowed"), &h);
}

// text/plain sibling of send_json (the --metrics-shape prometheus answer
// rides it: the Content-Type IS the fact a tolerant reader keys on).
void send_text(Sink& sink, int status, std::string_view body) {
  Headers h;
  h.add("Content-Type", "text/plain; version=0.0.4");
  h.add("Content-Length", std::to_string(body.size()));
  sink.write_head(status, h);
  sink.write_chunk(bs(body));
}

// Query-string scalar: "action=erase&n=2" → get("n").
std::optional<std::string> query_get(std::string_view query, std::string_view key) {
  while (!query.empty()) {
    const size_t amp = query.find('&');
    const std::string_view pair = amp == std::string_view::npos ? query : query.substr(0, amp);
    const size_t eq = pair.find('=');
    if (eq != std::string_view::npos && pair.substr(0, eq) == key)
      return std::string(pair.substr(eq + 1));
    if (amp == std::string_view::npos) break;
    query = query.substr(amp + 1);
  }
  return std::nullopt;
}

bool parse_i64(std::string_view s, int64_t& out) {
  if (s.empty()) return false;
  errno = 0;
  std::string z(s);
  char* end = nullptr;
  const long long v = std::strtoll(z.c_str(), &end, 10);
  if (errno != 0 || !end || *end != '\0') return false;
  out = static_cast<int64_t>(v);
  return true;
}

// Sleep in short slices, aborting early on SIGINT/SIGTERM (§ clean shutdown).
void sleep_ms(int64_t ms) {
  while (ms > 0 && !util::stop_requested().load(std::memory_order_relaxed)) {
    const int64_t slice = ms < 25 ? ms : 25;
    std::this_thread::sleep_for(std::chrono::milliseconds(slice));
    ms -= slice;
  }
}

// Drift-free pacing: sleep until start + t_ms (absolute deadline) in slices,
// aborting early on stop. A fixed sleep_for(interval) per token ADDS the
// inter-token work time to every interval (~8.5 tok/s measured at --speed 10
// under ASan), which breaks pace-accurate assertions (app-integration §3
// console t/s ±20%); accumulating an absolute schedule absorbs the work time.
void sleep_until_ms(const std::chrono::steady_clock::time_point& start, double t_ms) {
  const auto target =
      start + std::chrono::microseconds(static_cast<int64_t>(t_ms * 1000.0));
  while (!util::stop_requested().load(std::memory_order_relaxed)) {
    const auto now = std::chrono::steady_clock::now();
    if (now >= target) return;
    const auto left =
        std::chrono::duration_cast<std::chrono::milliseconds>(target - now).count();
    std::this_thread::sleep_for(std::chrono::milliseconds(left < 25 ? left : 25));
  }
}

int64_t epoch_seconds() {
  return std::chrono::duration_cast<std::chrono::seconds>(
             std::chrono::system_clock::now().time_since_epoch())
      .count();
}

size_t common_prefix_chars(std::string_view a, std::string_view b) {
  const size_t n = std::min(a.size(), b.size());
  size_t i = 0;
  while (i < n && a[i] == b[i]) ++i;
  return i;
}

// Coarse prompt text for slot-cache LCP (§2 "chars, coarse"): chat bodies
// concatenate role+content of each message; completion bodies use `prompt`.
// Non-string content parts (multimodal arrays, tool payloads) are dumped.
std::string prompt_text(const json::Value& body, bool chat) {
  if (!chat) {
    const json::Value& p = body.at("prompt");
    if (p.is_string()) return std::string(p.as_string());
    return p.is_null() ? std::string() : json::dump(p);
  }
  std::string out;
  for (const json::Value& m : body.at("messages").elems()) {
    out += m.at("role").as_string();
    out += '\n';
    const json::Value& c = m.at("content");
    if (c.is_string())
      out += c.as_string();
    else if (!c.is_null())
      out += json::dump(c);
    out += '\n';
  }
  return out;
}

// --------------------------------------------------------------- mock state ---

struct Slot {
  int64_t id = 0;
  bool busy = false;
  std::chrono::steady_clock::time_point prefill_start{};  // when busy began;
                                       // --slots-shape strata reports
                                       // is_processing only for --prefill-ms
                                       // from here — its vocabulary's "busy"
                                       // means prefilling, see slots_json()
  std::string prompt;  // last prompt seen by this slot
  int64_t n_prompt = 0;
  int64_t n_cache = 0;
  int64_t n_predict = 0;
};

struct Mock {
  // stats (app-integration §2 --state-file fields)
  std::mutex stats_mtx;
  std::set<std::string> conns_seen;  // distinct "ip:port" peers
  uint64_t requests_total = 0;
  uint64_t health_probe_count = 0;
  uint64_t erase_count = 0;
  // --fail-before-head: model POSTs closed with no head. The witness that a
  // test's retry was caused by the mode and not by something else on the box.
  uint64_t dropped_before_head = 0;
  std::atomic<int> active_requests{0};

  // slot gate: enforces --slots concurrency, excess queued FIFO forever (§2)
  std::mutex gate_mtx;
  std::condition_variable gate_cv;
  std::deque<uint64_t> waiters;
  int free_slots = 0;
  uint64_t next_ticket = 0;
  int inflight = 0;  // slot occupants (== active inference requests)
  int max_concurrent = 0;

  // slots themselves
  std::mutex slots_mtx;
  std::vector<Slot> slots;

  // --hold registry: parked tickets in arrival order + released set
  std::mutex hold_mtx;
  std::condition_variable hold_cv;
  std::deque<uint64_t> held;
  std::unordered_set<uint64_t> released;

  bool gate_acquire(uint64_t& ticket, Sink& sink) {
    std::unique_lock<std::mutex> lk(gate_mtx);
    ticket = next_ticket++;
    if (waiters.empty() && free_slots > 0) {
      --free_slots;
      enter_inflight_locked();
      return true;
    }
    waiters.push_back(ticket);
    for (;;) {
      if (util::stop_requested().load(std::memory_order_relaxed) || sink.probe_hangup()) {
        const auto it = std::find(waiters.begin(), waiters.end(), ticket);
        if (it != waiters.end()) waiters.erase(it);
        return false;
      }
      if (!waiters.empty() && waiters.front() == ticket && free_slots > 0) {
        waiters.pop_front();
        --free_slots;
        enter_inflight_locked();
        return true;
      }
      gate_cv.wait_for(lk, std::chrono::milliseconds(25));
    }
  }

  void gate_release(uint64_t /*ticket*/) {
    std::lock_guard<std::mutex> lk(gate_mtx);
    --inflight;
    ++free_slots;
    gate_cv.notify_all();
  }

  size_t pick_slot(std::string_view prompt, size_t& uncached_out) {
    std::lock_guard<std::mutex> lk(slots_mtx);
    size_t best = slots.size();
    size_t best_lcp = 0;
    for (size_t i = 0; i < slots.size(); ++i) {
      if (slots[i].busy) continue;
      if (best == slots.size()) best = i;  // first free (fallback)
      const size_t l = common_prefix_chars(prompt, slots[i].prompt);
      if (l > best_lcp) { best_lcp = l; best = i; }
    }
    uncached_out = prompt.size() - best_lcp;
    slots[best].busy = true;
    slots[best].prefill_start = std::chrono::steady_clock::now();
    return best;
  }

  void finish_slot(size_t idx, std::string_view prompt, int64_t tokens) {
    {
      std::lock_guard<std::mutex> lk(slots_mtx);
      Slot& s = slots[idx];
      s.prompt = prompt;
      s.n_prompt = static_cast<int64_t>(prompt.size());
      s.n_cache = static_cast<int64_t>(prompt.size());  // whole prompt cached now
      s.n_predict = tokens;
      s.busy = false;
    }
  }

  // Park until released via /control/release, SIGINT/SIGTERM, or hangup.
  // `streaming` → send `: ping` keepalives at the mockable interval (§2).
  // Returns false when aborted (stop / client gone).
  bool park_until_release(uint64_t ticket, Sink& sink, bool streaming) {
    std::unique_lock<std::mutex> lk(hold_mtx);
    held.push_back(ticket);
    bool ok = false;
    util::TimePoint last_ping = util::now();
    for (;;) {
      if (released.erase(ticket) > 0) { ok = true; break; }
      if (util::stop_requested().load(std::memory_order_relaxed) || sink.probe_hangup()) break;
      hold_cv.wait_for(lk, std::chrono::milliseconds(25));
      if (streaming && !sink.client_gone() &&
          util::now() - last_ping >= std::chrono::milliseconds(g_cfg.sse_ping_interval_ms)) {
        lk.unlock();
        sink.write_chunk(bs(": ping\n\n"));
        lk.lock();
        last_ping = util::now();
      }
    }
    if (!ok) {
      const auto it = std::find(held.begin(), held.end(), ticket);
      if (it != held.end()) held.erase(it);
    }
    return ok;
  }

  int release_oldest(int64_t n) {
    std::lock_guard<std::mutex> lk(hold_mtx);
    int64_t cnt = 0;
    while (cnt < n && !held.empty()) {
      released.insert(held.front());
      held.pop_front();
      ++cnt;
    }
    hold_cv.notify_all();
    return static_cast<int>(cnt);
  }

  void enter_inflight_locked() {
    ++inflight;
    if (inflight > max_concurrent) max_concurrent = inflight;
  }
};

Mock g_mock;

// --metrics-count-load scoreboard accrual (see Cfg): per-slot decode windows
// and output tokens summed since start; the /metrics render adds them on top
// of the static replay base (deltas are what the measured tier reads — the
// base is irrelevant to them, which is why the replay fiction may stand).
std::atomic<int64_t> g_count_out{0};
std::atomic<int64_t> g_count_dec_us{0};

// ------------------------------------------------------------- json shapes ---

json::Value usage_object(int64_t prompt_chars, int64_t tokens) {
  json::Value u = json::Value::object();
  u["prompt_tokens"] = json::Value(prompt_chars);
  u["completion_tokens"] = json::Value(tokens);
  u["total_tokens"] = json::Value(prompt_chars + tokens);
  return u;
}

// §2: timing_ms carries prompt_eval_ms = f(uncached_chars / speed) so
// integration tests can assert cache affinity through reported timings.
// Also carries the REAL llama.cpp `timings` key names additively
// (modules/perf.md §5, decision #33): prompt_n/prompt_ms/cache_n/predicted_n/
// predicted_per_second — mock doctrine: 1 char = 1 token, speed is nominal.
// --prefill-floor adds the box's per-turn floor to that prompt term, which is
// what a real box's prompt_ms already contains (decision #41): the reported
// number is `uncached/speed + floor`, so the ratio prompt_n ÷ prompt_ms goes
// back to being a MIX of a floor and a rate rather than a rate.
json::Value timing_object(int64_t uncached_chars, int64_t prompt_chars,
                          int64_t tokens) {
  // --speed-after: one call == one reported generation (both completion
  // paths call exactly once), so the switch point counts itself.
  static std::atomic<uint64_t> reported{0};
  double es = g_cfg.speed;
  if (g_cfg.speed_after > 0 &&
      reported.fetch_add(1, std::memory_order_relaxed) >=
          static_cast<uint64_t>(g_cfg.speed_after))
    es = g_cfg.speed_after_val;
  // --prefill-floor-after: the SAME switch-point counting, with its own
  // counter — a box may be drifting in rate and in floor at once, and the
  // two witnesses must not consume each other's generations. Off ⇒ no
  // counter traffic at all, so the default path is byte-identical.
  static std::atomic<uint64_t> floored{0};
  double floor_ms = static_cast<double>(g_cfg.prefill_floor_ms);
  if (g_cfg.prefill_floor_after > 0 &&
      floored.fetch_add(1, std::memory_order_relaxed) >=
          static_cast<uint64_t>(g_cfg.prefill_floor_after))
    floor_ms = static_cast<double>(g_cfg.prefill_floor_after_ms);
  double prompt_ms = static_cast<double>(uncached_chars) * 1000.0 / es;
  // The floor is per TURN that prefills something. A full cache hit reports
  // prompt_n = 0 and prompt_ms = 0 with the flag armed — the mock must not
  // invent a prefill for a turn that did none (workplan-41 §1 names that
  // asymmetry as half of the bias, and perf.md §3's fit reads it).
  if (uncached_chars > 0 && floor_ms > 0.0) prompt_ms += floor_ms;
  // --load-curve (M6d decision #31; M7 pow-form generalization, decision
  // #39): the reported DECODE rate falls with the number of streams sharing
  // the box (self included — the slot gate has not released yet at timing
  // time). "reciprocal" keeps the v0.4 identity form (es ÷ k) bit-exact;
  // "pow:" traces the piecewise law llmp fits at --tune=measured. Prefill
  // timings stay nominal: prefill bandwidth is not what the curve models.
  double decode = es;
  if (g_cfg.curve_recip || g_cfg.curve_pow) {
    int k = 1;
    {
      std::lock_guard<std::mutex> lk(g_mock.gate_mtx);
      k = g_mock.inflight > 0 ? g_mock.inflight : 1;
    }
    if (k > 1) {
      if (g_cfg.curve_recip) {
        decode = es / static_cast<double>(k);
      } else {
        const double kk = static_cast<double>(k);
        const double s = static_cast<double>(g_cfg.pow_kstar);
        const double r =
            kk <= s
                ? std::pow(kk, -g_cfg.pow_a1)
                : std::pow(s, -g_cfg.pow_a1) * std::pow(kk / s, -g_cfg.pow_a2);
        decode = es * r;
      }
    }
  }
  json::Value t = json::Value::object();
  const double predicted_ms = static_cast<double>(tokens) * 1000.0 / decode;
  // --metrics-count-load: ONE call == one reported generation == one slot
  // decode window added to the scoreboard (microseconds as an integer so a
  // relaxed atomic suffices; the /metrics render divides back out).
  if (g_cfg.metrics_count_load) {
    g_count_out.fetch_add(tokens, std::memory_order_relaxed);
    g_count_dec_us.fetch_add(static_cast<int64_t>(predicted_ms * 1000.0),
                             std::memory_order_relaxed);
  }
  t["prompt_eval_ms"] = json::Value(prompt_ms);
  t["predicted_ms"] = json::Value(predicted_ms);
  t["prompt_n"] = json::Value(uncached_chars);
  t["prompt_ms"] = json::Value(prompt_ms);
  t["cache_n"] = json::Value(prompt_chars > uncached_chars
                                 ? prompt_chars - uncached_chars
                                 : int64_t{0});
  t["predicted_n"] = json::Value(tokens);
  t["predicted_per_second"] = json::Value(decode);
  return t;
}

// One deterministic token: "tok0 tok1 ..." (§2) — each chunk is "tokN ".
std::string token_text(int64_t i) { return "tok" + std::to_string(i) + " "; }

std::string sse_chunk(std::string_view model, int64_t created, bool chat,
                      const std::optional<std::string>& content, bool last,
                      const json::Value* usage, const json::Value* timing,
                      bool first) {
  json::Value choice = json::Value::object();
  choice["index"] = json::Value(static_cast<int64_t>(0));
  choice["logprobs"] = json::Value();
  json::Value delta = json::Value::object();
  if (chat) {
    if (first) delta["role"] = json::Value(std::string("assistant"));
    if (content) delta["content"] = json::Value(*content);
    choice["delta"] = std::move(delta);
  } else {
    choice["text"] = json::Value(content.value_or(std::string()));
  }
  choice["finish_reason"] = last ? json::Value(std::string("stop")) : json::Value();
  json::Value root = json::Value::object();
  root["id"] = json::Value(std::string(chat ? "chatcmpl-mockllama" : "cmpl-mockllama"));
  root["object"] = json::Value(std::string(chat ? "chat.completion.chunk" : "text_completion"));
  root["created"] = json::Value(created);
  root["model"] = json::Value(std::string(model));
  root["choices"] = json_array({std::move(choice)});
  if (last) {
    if (usage) root["usage"] = *usage;
    // `timing_ms` is mockllama's legacy key (§2); `timings` mirrors the REAL
    // llama.cpp key name (modules/perf.md §5) so the proxy's C7c extraction
    // exercises production key paths. Same object under both names.
    if (timing) {
      root["timing_ms"] = *timing;
      root["timings"] = *timing;
    }
  }
  return "data: " + json::dump(root) + "\n\n";
}

// ---------------------------------------------------------------- endpoints ---

bool is_get_or_head(Method m) { return m == Method::Get || m == Method::Head; }

void handle_health(Sink& sink) {
  if (g_cfg.fail_health) {
    send_json(sink, 503, error_body(503, "Loading model"));  // llamacpp.md §1
    return;
  }
  json::Value v = json::Value::object();
  v["status"] = json::Value(std::string("ok"));
  send_json(sink, 200, v);
}

void handle_props(Sink& sink) {
  if (g_cfg.no_props_endpoint) {
    // The stock-llama.cpp reality (llamacpp §1): there is no /props route.
    send_json(sink, 404, error_body(404, "not found (mock: --no-props-endpoint)"));
    return;
  }
  json::Value v = json::Value::object();
  if (g_cfg.props_shape == "strata") {
    // Shape captured verbatim from the live fleet 2026-12-08: the operational
    // core (~600 B) wrapped in a ~10 KB chat_template (94% of the real body),
    // so a reader that copies the whole document into its own pays — and a
    // reader that copies it into a test-visible field is caught by the marker.
    v["build_info"] = json::Value(
        std::string(g_cfg.props_build.empty() ? "Strata-mock 0.1.69"
                                              : g_cfg.props_build));
    v["model_alias"] = json::Value(g_cfg.models.empty() ? std::string("mock-model")
                                                        : g_cfg.models.front());
    v["model_path"] = json::Value(std::string("/var/lib/llama/models/mock.gguf"));
    v["total_slots"] = json::Value(g_cfg.props_total_slots >= 0
                                       ? g_cfg.props_total_slots
                                       : static_cast<int64_t>(g_cfg.slots));
    v["chat_template"] = json::Value(std::string("__CHAT_TEMPLATE_MARKER__") +
                                     std::string(10000, 'x'));
    json::Value caps = json::Value::object();
    caps["supports_tools"] = json::Value(true);
    v["chat_template_caps"] = std::move(caps);
    json::Value gen = json::Value::object();
    gen["n_ctx"] = json::Value(kSlotCtx);
    gen["temperature"] = json::Value(1.0);
    v["default_generation_settings"] = std::move(gen);
    json::Value mods = json::Value::object();
    mods["vision"] = json::Value(g_cfg.props_vision);
    v["modalities"] = std::move(mods);
    v["models_autoload"] = json::Value(true);
    v["is_sleeping"] = json::Value(g_cfg.props_sleeping);
    send_json(sink, 200, v);
    return;
  }
  v["build_info"] = json::Value(std::string(
      g_cfg.props_build.empty() ? "mockllama-0.0.0" : g_cfg.props_build));
  v["model_path"] = json::Value(std::string("mock.gguf"));
  v["model_path_aliases"] = json_array([] {
    std::vector<json::Value> out;
    for (const auto& m : g_cfg.models) out.push_back(json::Value(m));
    return out;
  }());
  v["n_ctx"] = json::Value(kSlotCtx);
  v["n_ctx_train"] = json::Value(kSlotCtx);
  v["webui"] = json::Value(false);
  v["vertexai"] = json::Value(false);
  send_json(sink, 200, v);
}

void handle_metrics(Sink& sink) {
  if (g_cfg.metrics_shape == "prometheus") {
    // The stock llama.cpp --metrics reality: Prometheus TEXT, not the JSON
    // document llmp reads. The '#' first line and the declared text/* are
    // the two witnesses Adapter::read_metrics latches on.
    std::string b = "# HELP llmp_mock_seconds_total __DECORATION_MARKER__\n";
    b += "# TYPE llmp_mock_seconds_total counter\n";
    b += "llmp_mock_seconds_total{model=\"mock\"} 12.5\n";
    send_text(sink, 200, b);
    return;
  }
  if (g_cfg.metrics_shape != "strata") {
    // Stock llama.cpp without --metrics: no route.
    send_json(sink, 404,
              error_body(404, "not found (mock: --metrics-shape none)"));
    return;
  }
  // Shape and SIZE captured from the live fleet 2026-12-08 (~15 KB): the
  // ~1.8 KB operational core (live/totals/conversation_cache) wrapped in a
  // 12-row requests ring, 60x10 history samples and hardware sections —
  // 73% of the body churns per poll, which is why llmp parses and discards.
  // The markers in the decoration are the trap for a reader that copies it.
  const bool gen = g_cfg.metrics_state == "generating";
  json::Value v = json::Value::object();
  v["engine"] = json::Value(std::string("llama.cpp/mock"));
  json::Value live = json::Value::object();
  live["state"] = json::Value(g_cfg.metrics_state);
  live["queued"] = json::Value(g_cfg.metrics_queued);
  // The per-request live fields are NULL while idle — exactly as the real
  // boxes answer: a tolerant reader must treat null as "not said".
  const auto maybe = [gen](json::Value w) {
    return gen ? std::move(w) : json::Value();  // Null
  };
  live["phase"] = maybe(json::Value(std::string("thinking")));
  live["prompt_tokens"] = maybe(json::Value(int64_t{73371}));
  live["generated"] = maybe(json::Value(int64_t{366}));
  live["max_tokens"] = maybe(json::Value(int64_t{16384}));
  live["elapsed_s"] = maybe(json::Value(9.0));
  live["tok_s"] = maybe(json::Value(g_cfg.metrics_tok_s));
  live["tok_s_mean"] = maybe(json::Value(43.9));
  live["parallel"] = json::Value(static_cast<int64_t>(g_cfg.slots));
  live["running"] = json::Value(g_cfg.metrics_running);
  live["outside_slots"] = json::Value(int64_t{0});
  live["waiting"] = json::Value(int64_t{0});
  live["admitting"] = json::Value(int64_t{0});
  std::vector<json::Value> slot_rows;
  for (int i = 0; i < g_cfg.slots; ++i) {
    // NOTE the blind "idle" the fleet was measured answering even while
    // generating — the reason llmp never reads live.slots[].state.
    json::Value s = json::Value::object();
    s["slot"] = json::Value(static_cast<int64_t>(i));
    s["state"] = json::Value(std::string("idle"));
    s["held_tokens"] = json::Value(int64_t{512 + 64 * i});
    slot_rows.push_back(std::move(s));
  }
  live["slots"] = json_array(slot_rows);
  v["live"] = std::move(live);
  std::vector<json::Value> req_rows;
  for (int i = 0; i < 12; ++i) {
    json::Value r = json::Value::object();
    r["id"] = json::Value(std::string("__DECORATION_MARKER__req") +
                          std::to_string(i));
    r["model"] = json::Value(std::string("mock-model"));
    r["tokens"] = json::Value(int64_t{8 + i});
    r["prompt_tokens"] = json::Value(int64_t{1024 + i});
    r["reused"] = json::Value(int64_t{998 + i});
    r["state"] = json::Value(std::string("done"));
    r["elapsed_s"] = json::Value(1.5 + 0.1 * i);
    r["tok_s"] = json::Value(41.0 + i);
    req_rows.push_back(std::move(r));
  }
  v["requests"] = json_array(req_rows);
  v["requests_kept"] = json::Value(int64_t{12});
  json::Value hist = json::Value::object();
  const char* series[] = {"gpu_util",  "gpu_mem_used", "gpu_temp",
                          "gpu_power", "gpu_pcie_rx_mb", "cpu",
                          "ram_used",  "disk_read_mb", "tok_s",
                          "prefill_tok_s_mean"};
  for (const char* name : series) {
    std::vector<json::Value> samples;
    for (int k = 0; k < 60; ++k) samples.push_back(json::Value(k * 1.001));
    hist[name] = json_array(samples);
  }
  v["history"] = std::move(hist);
  json::Value totals = json::Value::object();
  totals["since"] = json::Value(1796415104.27);
  totals["requests"] = json::Value(g_cfg.metrics_requests);
  totals["prompt_tokens"] = json::Value(g_cfg.metrics_prompt_tokens);
  totals["reused"] = json::Value(g_cfg.metrics_reused);
  // --metrics-count-load (M7): static replay base + the live accrual of the
  // simulated decodes. decode_ms stays PER-SLOT seconds (each generation
  // added its own decode window in timing_object) — the vendor semantics
  // llmp's O2 path reads. Without the flag: byte-identical v0.4 replay.
  int64_t out_tokens = g_cfg.metrics_output_tokens;
  double dec_ms = 28535712.3;
  if (g_cfg.metrics_count_load) {
    out_tokens += g_count_out.load(std::memory_order_relaxed);
    dec_ms +=
        static_cast<double>(g_count_dec_us.load(std::memory_order_relaxed)) /
        1000.0;
  }
  totals["output_tokens"] = json::Value(out_tokens);
  totals["prompt_ms"] = json::Value(3341037.8);
  totals["decode_ms"] = json::Value(dec_ms);
  totals["drafts_offered"] = json::Value(int64_t{737462});
  totals["drafts_accepted"] = json::Value(int64_t{480083});
  v["totals"] = std::move(totals);
  json::Value conv = json::Value::object();
  conv["enabled"] = json::Value(true);
  conv["budget_mib"] = json::Value(int64_t{8192});
  conv["slots"] = json::Value(int64_t{6});
  conv["parked"] = json::Value(int64_t{6});
  conv["bytes"] = json::Value(int64_t{7199686104});
  conv["evictions"] = json::Value(int64_t{35});
  conv["parks"] = json::Value(int64_t{90});
  conv["restores"] = json::Value(int64_t{9});
  conv["last_event"] = json::Value(std::string("parked"));
  conv["last_tokens"] = json::Value(int64_t{31303});
  conv["requests"] = json::Value(int64_t{500});
  conv["requests_reused"] = json::Value(int64_t{488});
  conv["reused_tokens"] = json::Value(g_cfg.metrics_reused);
  conv["prompt_tokens"] = json::Value(g_cfg.metrics_prompt_tokens);
  v["conversation_cache"] = std::move(conv);
  json::Value hw = json::Value::object();
  hw["gpu_util"] = json::Value(gen ? 91.0 : 3.0);
  hw["gpu_temp"] = json::Value(64.0);
  hw["gpu_power"] = json::Value(285.5);
  v["hardware"] = std::move(hw);
  json::Value hws = json::Value::object();
  hws["host"] = json::Value(std::string("__DECORATION_MARKER__-host"));
  hws["gpu_name"] = json::Value(std::string("Mock RTX"));
  v["hardware_static"] = std::move(hws);
  v["time"] = json::Value(1796788595.7);
  send_json(sink, 200, v);
}

void handle_models(Sink& sink) {
  std::vector<json::Value> data;
  for (const auto& m : g_cfg.models) {
    json::Value e = json::Value::object();
    e["id"] = json::Value(m);
    e["object"] = json::Value(std::string("model"));
    e["created"] = json::Value(static_cast<int64_t>(1700000000));
    e["owned_by"] = json::Value(std::string("mockllama"));
    data.push_back(std::move(e));
  }
  json::Value root = json::Value::object();
  root["object"] = json::Value(std::string("list"));
  root["data"] = json_array(data);
  send_json(sink, 200, root);
}

json::Value slots_json() {
  std::lock_guard<std::mutex> lk(g_mock.slots_mtx);
  const bool alt = g_cfg.slots_shape != "modern";
  // "strata": the alt fields with a flag that only covers PART of a request.
  // Measured on a live Strata fleet: a 90k-token prompt held is_processing
  // true on its slot for the whole 16 s prefill (106 samples at 10 Hz), and a
  // 500-token decode left it false for all 6 s — the flag answers "is this
  // slot PROMPT-PROCESSING", not "is this slot busy". So a decoding slot
  // reads idle, and a dashboard that renders that word as occupancy prints
  // "idle" for every slot of a busy box; the honest response is on the
  // dashboard's side (see app.js). --prefill-ms sets how long the flag holds,
  // so tests can place the phase inside a poll interval instead of racing it.
  const bool prefill_shape = g_cfg.slots_shape == "strata";
  const auto strata_now = std::chrono::steady_clock::now();
  std::vector<json::Value> out;
  for (const Slot& s : g_mock.slots) {
    json::Value e = json::Value::object();
    e["id"] = json::Value(s.id);
    e["n_ctx"] = json::Value(kSlotCtx);
    if (alt) {
      // --slots-shape alt: the FIELD SET llama.cpp answered before it had cache
      // counters, and the one a wrapper in front of it still answers — a flag
      // instead of a state string, prompt tokens under another name, and no
      // cache counter at all. Captured from a live fleet, so that shape is
      // testable end to end instead of only in a parse fixture. alt relays the
      // flag for the WHOLE request (the optimistic reading a wrapper might
      // take); the measured native semantics — flag only during prompt
      // processing — is --slots-shape strata.
      e["is_processing"] =
          json::Value(prefill_shape
              ? s.busy && strata_now - s.prefill_start <
                    std::chrono::milliseconds(g_cfg.prefill_ms)
              : s.busy);
      e["n_prompt_tokens"] = json::Value(s.n_prompt);
    } else {
      e["state"] = json::Value(std::string(s.busy ? "processing" : "idle"));
      e["n_prompt"] = json::Value(s.n_prompt);
      e["n_cache"] = json::Value(s.n_cache);
      e["n_predict"] = json::Value(s.n_predict);
      e["cache_prompt"] = json::Value(true);
    }
    out.push_back(std::move(e));
  }
  return json_array(out);
}

// §2: --state-file / GET /control/state — same fields.
json::Value state_json() {
  std::unique_lock<std::mutex> lk(g_mock.stats_mtx);
  json::Value v = json::Value::object();
  v["conns_seen"] = json::Value(static_cast<int64_t>(g_mock.conns_seen.size()));
  v["requests_total"] = json::Value(static_cast<int64_t>(g_mock.requests_total));
  v["health_probe_count"] = json::Value(static_cast<int64_t>(g_mock.health_probe_count));
  v["erase_count"] = json::Value(static_cast<int64_t>(g_mock.erase_count));
  v["dropped_before_head"] = json::Value(static_cast<int64_t>(g_mock.dropped_before_head));
  lk.unlock();
  {
    std::lock_guard<std::mutex> gl(g_mock.gate_mtx);
    v["max_concurrent_requests"] = json::Value(static_cast<int64_t>(g_mock.max_concurrent));
    v["active_requests"] = json::Value(static_cast<int64_t>(g_mock.inflight));
    v["queued_requests"] = json::Value(static_cast<int64_t>(g_mock.waiters.size()));
  }
  {
    std::lock_guard<std::mutex> hl(g_mock.hold_mtx);
    v["held_requests"] = json::Value(static_cast<int64_t>(g_mock.held.size()));
  }
  std::vector<json::Value> slots;
  {
    std::lock_guard<std::mutex> sl(g_mock.slots_mtx);
    for (const Slot& s : g_mock.slots) {
      json::Value e = json::Value::object();
      e["id"] = json::Value(s.id);
      e["state"] = json::Value(std::string(s.busy ? "processing" : "idle"));
      e["prompt_hash"] = json::Value(hash_hex(s.prompt));
      e["n_prompt"] = json::Value(s.n_prompt);
      e["n_cache"] = json::Value(s.n_cache);
      e["n_predict"] = json::Value(s.n_predict);
      slots.push_back(std::move(e));
    }
  }
  v["slots"] = json_array(slots);
  return v;
}

void handle_slots_erase(Sink& sink, std::string_view id_text, std::string_view query) {
  if (g_cfg.no_slots_endpoint) {
    send_json(sink, 501, error_body(501, "slot management is disabled (mock)"));
    return;
  }
  int64_t id = -1;
  if (!parse_i64(id_text, id)) {
    send_json(sink, 400, error_body(400, "bad slot id"));
    return;
  }
  const auto action = query_get(query, "action");
  if (!action || *action != "erase") {
    // llamacpp.md §1: save/restore need --slot-save-path (mock never has it).
    send_json(sink, 501, error_body(501, "action requires --slot-save-path (mock)"));
    return;
  }
  bool erased = false;
  {
    std::lock_guard<std::mutex> lk(g_mock.slots_mtx);
    for (Slot& s : g_mock.slots) {
      if (s.id != id) continue;
      s.prompt.clear();
      s.n_prompt = 0;
      s.n_cache = 0;
      s.n_predict = 0;
      erased = true;
      break;
    }
  }
  if (!erased) {
    send_json(sink, 404, error_body(404, "no such slot"));
    return;
  }
  {
    std::lock_guard<std::mutex> lk(g_mock.stats_mtx);
    ++g_mock.erase_count;
  }
  json::Value v = json::Value::object();
  v["status"] = json::Value(std::string("ok"));
  send_json(sink, 200, v);
}

// ---------------------------------------------------------------- generate ---

// Streams `tokens` deterministic tokens at --speed. Returns false if the
// stream was aborted (client gone / stop). With --fail-after N the connection
// is dropped mid-stream after N data events (§2): the head carries an
// inflated Content-Length, and returning short makes Sink close the
// connection without completing the body — the peer sees a real EOF drop.
bool stream_completed_precheck(Sink& sink) {
  return !sink.client_gone() && !util::stop_requested().load(std::memory_order_relaxed);
}

bool stream_completion(Sink& sink, std::string_view model, bool chat, int64_t uncached,
                       int64_t prompt_chars, const std::string& session, uint64_t ticket) {
  Headers h;
  h.add("Content-Type", "text/event-stream");
  h.add("Cache-Control", "no-cache");
  if (g_cfg.echo_session && !session.empty()) h.add("X-LLMP-Session", session);
  if (g_cfg.fail_after > 0) h.add("Content-Length", "1073741824");  // drop trick (§2)
  sink.write_head(200, h);

  sleep_ms(g_cfg.first_token_delay_ms);
  if (!stream_completed_precheck(sink)) return false;

  // --hold: park after the head (in-flight is explicit to the peer, §2 choreo)
  // with `: ping` keepalives; once released, stream the remainder immediately.
  if (g_cfg.hold) {
    if (!g_mock.park_until_release(ticket, sink, true)) return false;
  }

  const int64_t created = epoch_seconds();
  int64_t events = 0;
  const double interval_ms = 1000.0 / g_cfg.speed;
  const auto pace_start = std::chrono::steady_clock::now();
  double pace_ms = 0.0;
  for (int64_t i = 0; i < g_cfg.tokens; ++i) {
    if (i > 0 && !g_cfg.hold) {  // pacing at --speed (§2), drift-free
      pace_ms += interval_ms;
      sleep_until_ms(pace_start, pace_ms);
    }
    if (!stream_completed_precheck(sink)) return false;
    sink.write_chunk(bs(sse_chunk(model, created, chat, token_text(i), false,
                                  nullptr, nullptr, i == 0)));
    ++events;
    if (g_cfg.fail_after > 0 && events >= g_cfg.fail_after) return false;  // mid-stream drop
  }
  const json::Value usage = usage_object(prompt_chars, g_cfg.tokens);
  const json::Value timing = timing_object(uncached, prompt_chars, g_cfg.tokens);
  sink.write_chunk(bs(sse_chunk(model, created, chat, std::nullopt, true, &usage, &timing,
                                g_cfg.tokens == 0)));
  ++events;
  if (g_cfg.fail_after > 0 && events >= g_cfg.fail_after) return false;
  sink.write_chunk(bs("data: [DONE]\n\n"));
  return !sink.client_gone();
}

// Assemble the non-stream completion object. Must be assembled while the
// request is still IN-FLIGHT: the reported timings read the box's own
// concurrency with self included (the reciprocal/pow collapse, decision
// #31 — "the slot gate has not released yet at timing time"), so reading
// them after the release would price a crowded request as solo.
json::Value completion_body(std::string_view model, bool chat, int64_t uncached,
                            int64_t prompt_chars) {
  std::string content;
  for (int64_t i = 0; i < g_cfg.tokens; ++i) content += token_text(i);
  json::Value choice = json::Value::object();
  choice["index"] = json::Value(static_cast<int64_t>(0));
  choice["logprobs"] = json::Value();
  choice["finish_reason"] = json::Value(std::string("stop"));
  if (chat) {
    json::Value msg = json::Value::object();
    msg["role"] = json::Value(std::string("assistant"));
    msg["content"] = json::Value(content);
    choice["message"] = std::move(msg);
  } else {
    choice["text"] = json::Value(content);
  }
  json::Value root = json::Value::object();
  root["id"] = json::Value(std::string(chat ? "chatcmpl-mockllama" : "cmpl-mockllama"));
  root["object"] = json::Value(std::string(chat ? "chat.completion" : "text_completion"));
  root["created"] = json::Value(epoch_seconds());
  root["model"] = json::Value(std::string(model));
  root["choices"] = json_array({std::move(choice)});
  root["usage"] = usage_object(prompt_chars, g_cfg.tokens);
  root["timing_ms"] = timing_object(uncached, prompt_chars, g_cfg.tokens);
  root["timings"] = root["timing_ms"];  // real llama.cpp key name (perf.md §5)
  return root;
}

// Write an assembled completion. The box's own slot+gate effects have
// already landed by then (handle_generate's note): a client that reads
// /slots the instant the completion arrives (real llama.cpp clients do —
// test_llamacpp_slots proves it) must find the finished prompt there, not
// a window where the answer is on the wire and the slot still says "never
// used" — a race a loaded runner happily wins (the ubuntu flake).
void send_completion(Sink& sink, const json::Value& root, const std::string& session) {
  Headers extra;
  if (g_cfg.echo_session && !session.empty()) extra.add("X-LLMP-Session", session);
  send_json(sink, 200, root, &extra);
}

void handle_generate(Request& req, Sink& sink, bool chat) {
  if (req.method != Method::Post) { method_not_allowed(sink, "POST"); return; }
  const auto parsed = json::parse(sv(req.body));
  const json::Value* body = std::get_if<json::Value>(&parsed);
  if (!body || !body->is_object()) {
    send_json(sink, 400, error_body(400, "request body is not a JSON object"));
    return;
  }
  const bool stream = body->at("stream").as_bool(false);
  const std::string model(body->at("model").as_string(g_cfg.models[0]));
  const std::string prompt = prompt_text(*body, chat);
  std::string session;
  if (g_cfg.echo_session) {
    if (const auto s = req.headers.get("X-LLMP-Session")) session = std::string(*s);
  }

  // §2: enforce --slots; excess queued forever (llama.cpp behavior).
  uint64_t ticket = 0;
  if (!g_mock.gate_acquire(ticket, sink)) {
    if (!sink.client_gone()) send_json(sink, 503, error_body(503, "server busy (mock queue)"));
    return;
  }
  size_t uncached = 0;
  const size_t slot = g_mock.pick_slot(prompt, uncached);
  const int64_t prompt_chars = static_cast<int64_t>(prompt.size());

  // A completed NON-STREAM request's /slots effect and gate release land
  // BEFORE the response bytes (see send_completion's note), but the body
  // is assembled while still IN-FLIGHT so its timings stay honest.
  const auto land = [&] {
    g_mock.finish_slot(slot, prompt, g_cfg.tokens);
    g_mock.gate_release(ticket);
  };
  if (g_cfg.hold && !stream) {
    // non-stream + --hold: nothing goes on the wire until released (§2)
    if (g_mock.park_until_release(ticket, sink, false)) {
      auto root = completion_body(model, chat, static_cast<int64_t>(uncached), prompt_chars);
      land();
      send_completion(sink, root, session);
    } else {
      land();  // abandoned mid-park: the slot still finishes
    }
  } else if (stream) {
    // The slot stays BUSY for the whole paced stream; /slots trailing the
    // last byte is llama.cpp's honest shape for streaming.
    stream_completion(sink, model, chat, static_cast<int64_t>(uncached), prompt_chars, session,
                      ticket);
    land();
  } else {
    auto root = completion_body(model, chat, static_cast<int64_t>(uncached), prompt_chars);
    land();
    send_completion(sink, root, session);
  }
}

// POST /completion — llama.cpp's LEGACY completion endpoint, the shape real
// llama-server still answers and the target of llmp's measured-tier idle
// rate probe (llmp-spec §7.1, decision #39). NON-STREAMING by design here:
// the probe asks for a bounded decode and reads the box's own timing
// accounting ("timings", modern key) back in one object. n_predict (or
// max_tokens) overrides --tokens for this request; slot gate, cache slots
// and --hold behave as on the /v1 surface.
void handle_completion_legacy(Request& req, Sink& sink) {
  if (req.method != Method::Post) { method_not_allowed(sink, "POST"); return; }
  const auto parsed = json::parse(sv(req.body));
  const json::Value* body = std::get_if<json::Value>(&parsed);
  if (!body || !body->is_object()) {
    send_json(sink, 400, error_body(400, "request body is not a JSON object"));
    return;
  }
  if (body->at("stream").as_bool(false)) {
    send_json(sink, 400, error_body(400, "mock: /completion is non-streaming"));
    return;
  }
  int64_t n = g_cfg.tokens;  // legacy key is n_predict; max_tokens accepted
  if (body->at("n_predict").is_number()) n = body->at("n_predict").as_int(n);
  else if (body->at("max_tokens").is_number()) n = body->at("max_tokens").as_int(n);
  if (n < 0) n = 0;
  const std::string model(body->at("model").as_string(g_cfg.models[0]));
  const std::string prompt = prompt_text(*body, /*chat=*/false);

  uint64_t ticket = 0;
  if (!g_mock.gate_acquire(ticket, sink)) {
    if (!sink.client_gone()) send_json(sink, 503, error_body(503, "server busy (mock queue)"));
    return;
  }
  size_t uncached = 0;
  const size_t slot = g_mock.pick_slot(prompt, uncached);
  if (g_cfg.hold && !g_mock.park_until_release(ticket, sink, false)) {
    g_mock.finish_slot(slot, prompt, n);
    g_mock.gate_release(ticket);
    return;  // client left during the park; sink already dead
  }
  std::string content;
  for (int64_t i = 0; i < n; ++i) content += token_text(i);
  json::Value root = json::Value::object();
  root["content"] = json::Value(content);
  root["stopped"] = json::Value(true);
  root["model"] = json::Value(model);
  root["timings"] = timing_object(static_cast<int64_t>(uncached),
                                  static_cast<int64_t>(prompt.size()), n);
  g_mock.finish_slot(slot, prompt, n);
  g_mock.gate_release(ticket);
  send_json(sink, 200, root);
}

// ------------------------------------------------------------------ router ---

// Stats entry: conns seen (§2), request count, health probe count.
void note_request(const Request& req) {
  std::lock_guard<std::mutex> lk(g_mock.stats_mtx);
  g_mock.conns_seen.insert(req.client_addr);
  ++g_mock.requests_total;
  if (req.path == "/health") ++g_mock.health_probe_count;
}

// Control endpoints (/control/release, /control/state) — shared by the main
// and dedicated control listeners. Returns false when the path is not one.
bool handle_control(Request& req, Sink& sink) {
  const std::string& path = req.path;
  if (path == "/control/release") {
    if (!is_get_or_head(req.method)) { method_not_allowed(sink, "GET, HEAD"); return true; }
    int64_t n = 1;
    if (const auto qn = query_get(req.query, "n")) {
      if (!parse_i64(*qn, n)) n = INT64_MAX;  // "n=all" and friends: release all
    }
    if (n <= 0) {
      send_json(sink, 400, error_body(400, "n must be > 0"));
      return true;
    }
    const int released = g_mock.release_oldest(n);
    json::Value v = json::Value::object();
    v["released"] = json::Value(static_cast<int64_t>(released));
    std::lock_guard<std::mutex> hl(g_mock.hold_mtx);
    v["still_held"] = json::Value(static_cast<int64_t>(g_mock.held.size()));
    send_json(sink, 200, v);
    return true;
  }
  if (path == "/control/state") {
    if (!is_get_or_head(req.method)) { method_not_allowed(sink, "GET, HEAD"); return true; }
    send_json(sink, 200, state_json());
    return true;
  }
  return false;
}

// --fail-before-head's answer to a model POST: NOTHING on the wire, then the
// connection closes. The public Sink surface has no "refuse" verb — finish()
// writes a defensive 200 when no head was written — so the write-abort
// predicate does it instead: net::write_all() consults the predicate BEFORE its
// first write (src/http/src/net.cpp), so the defensive head inside write_chunk
// never gets serialized, gone_ latches, finish() sees gone_ and writes nothing
// either, and the worker closes the fd (src/http/src/server.cpp admit()). The
// peer gets EOF on a socket it has just written its body into: exactly what
// http::Client reports as RecvEof, the §7.3 "transport failure before the head"
// that makes the proxy retry on another backend.
void close_without_head(Sink& sink) {
  {
    std::lock_guard<std::mutex> lk(g_mock.stats_mtx);
    ++g_mock.dropped_before_head;
  }
  util::log(util::LogLevel::Info, kModule,
            "closing a model request before the head (--fail-before-head)");
  sink.set_write_abort([] { return true; });
  sink.write_chunk(bs("x"));  // → write_head(200) → aborted → gone_, no bytes
}

// A model request is the inference surface only: /v1/models, /health, /props,
// /metrics, /slots and /control/* keep answering under --fail-before-head,
// because the whole point of the mode is a backend the health poller still
// believes in. The legacy /completion (M7 probe target) is inference too.
bool is_generate_path(std::string_view path) {
  return path == "/v1/chat/completions" || path == "/v1/completions" ||
         path == "/completion";
}

void handle_main(Request&& req, Sink& sink) {
  note_request(req);
  const std::string& path = req.path;

  // Control endpoints stay responsive even when --fail-hang wedges the model
  // side (that is the point of --control-port).
  if (handle_control(req, sink)) return;

  if (g_cfg.fail_hang) {
    // §2: accept the TCP conn, then NEVER respond (wedged-backend sim).
    while (!util::stop_requested().load(std::memory_order_relaxed) && !sink.probe_hangup())
      sleep_ms(25);
    return;  // no head written; the connection just dies
  }

  // --fail-before-head: die on the MODEL surface only, before any byte of a
  // head, while /health and the other reads above keep answering. That gap is
  // what §7.3 arms the retry for — a backend that is healthy at admission and
  // refuses the proxied POST a moment later.
  if (g_cfg.fail_before_head && is_generate_path(path)) {
    close_without_head(sink);
    return;
  }

  if (path == "/health") {
    if (!is_get_or_head(req.method)) { method_not_allowed(sink, "GET, HEAD"); return; }
    handle_health(sink);
  } else if (path == "/props") {
    if (!is_get_or_head(req.method)) { method_not_allowed(sink, "GET, HEAD"); return; }
    handle_props(sink);
  } else if (path == "/metrics") {
    if (!is_get_or_head(req.method)) { method_not_allowed(sink, "GET, HEAD"); return; }
    handle_metrics(sink);
  } else if (path == "/v1/models") {
    if (!is_get_or_head(req.method)) { method_not_allowed(sink, "GET, HEAD"); return; }
    handle_models(sink);
  } else if (path == "/slots") {
    if (!is_get_or_head(req.method)) { method_not_allowed(sink, "GET, HEAD"); return; }
    if (g_cfg.no_slots_endpoint) {
      send_json(sink, 501, error_body(501, "slot management is disabled (mock)"));
      return;
    }
    send_json(sink, 200, slots_json());
  } else if (util::starts_with_ic(path, "/slots/")) {
    if (req.method != Method::Post) { method_not_allowed(sink, "POST"); return; }
    handle_slots_erase(sink, path.substr(7), req.query);
  } else if (path == "/v1/chat/completions") {
    if (g_cfg.no_chat_endpoint) {
      send_json(sink, 404, error_body(404, "not found"));
      return;
    }
    handle_generate(req, sink, true);
  } else if (path == "/v1/completions") {
    if (g_cfg.no_v1_completions_endpoint) {
      send_json(sink, 404, error_body(404, "not found"));
      return;
    }
    handle_generate(req, sink, false);
  } else if (path == "/completion") {
    if (g_cfg.no_completion_endpoint) {
      send_json(sink, 404, error_body(404, "not found"));
      return;
    }
    handle_completion_legacy(req, sink);
  } else {
    send_json(sink, 404, error_body(404, "unknown path"));
  }
}

void handle_control_only(Request&& req, Sink& sink) {
  note_request(req);
  if (handle_control(req, sink)) return;
  send_json(sink, 404, error_body(404, "control port serves /control/* only"));
}

// ------------------------------------------------------------------- setup ---

void usage() {
  std::printf(
      "usage: mockllama --port P [--slots N] [--model NAME[,NAME2]]\n"
      "                 [--speed TOKS] [--speed-after N=VAL] [--first-token-delay MS] [--tokens N]\n"
      "                 [--hold] [--control-port P]\n"
      "                 [--fail-connect] [--fail-health] [--no-slots-endpoint]\n"
      "                 [--no-completion-endpoint]  legacy /completion answers 404\n"
      "                  (a rewritten wrapper's route table — the shape a rate\n"
      "                  probe has to discover rather than assume)\n"
      "                 [--no-v1-completions-endpoint]  /v1/completions answers 404\n"
      "                  (with the flag above: only /v1/chat/completions generates)\n"
      "                 [--no-chat-endpoint]  /v1/chat/completions answers 404\n"
      "                  (with the two above: /health & friends answer, the box\n"
      "                  generates nowhere — a rate probe has nothing to ask)\n"
      "                 [--slots-shape modern|alt|strata]  (alt: is_processing +\n"
      "                  n_prompt_tokens; strata: same fields, is_processing only\n"
      "                  true for --prefill-ms per request = prompt-processing)\n"
      "                 [--prefill-ms MS]  prefill window for --slots-shape strata\n"
      "                  (SLOT-SHAPE simulation: synthetic busy-slot\n"
      "                  OCCUPANCY — how long is_processing stays true. Says\n"
      "                  nothing about any reported timing)\n"
      "                 [--prefill-floor MS]  a per-turn TIMING FLOOR the box\n"
      "                  reports INSIDE prompt_ms: prompt_ms =\n"
      "                  uncached·1000/speed + MS on turns with prompt_n > 0\n"
      "                  (the #41 defect — cache lookup + batch admission +\n"
      "                  first token, ~330 ms measured on a live box). A turn\n"
      "                  that reused its whole prompt still reports 0. Like\n"
      "                  --speed-after, TIMINGS REPORTING ONLY: stream pacing,\n"
      "                  wall-clock behavior and prompt_n/cache_n untouched.\n"
      "                  Default 0 = today's exact uncached·1000/speed.\n"
      "                  A DIFFERENT thing from --prefill-ms above\n"
      "                 [--prefill-floor-after N=MS]  generations 1..N report\n"
      "                  --prefill-floor, N+1.. report MS (the --speed-after\n"
      "                  precedent on the floor axis: a box whose floor changes\n"
      "                  mid-life; MS may be 0)\n"
      "                 [--no-props-endpoint]  /props answers 404 (stock llama.cpp)\n"
      "                 [--props-shape modern|strata]  identity document shape\n"
      "                  (strata: model_alias, total_slots, nested n_ctx, vision,\n"
      "                  is_sleeping, a 10 KB chat_template)\n"
      "                 [--props-build STR] [--props-total-slots N]\n"
      "                 [--props-no-vision] [--props-sleeping]\n"
      "                 [--metrics-shape none|strata|prometheus]  /metrics:\n"
      "                  none = 404 (stock llama.cpp, the default); strata = the\n"
      "                  captured ~15 KB vendor document (12-row requests ring,\n"
      "                  60x10 history, hardware); prometheus = text/plain\n"
      "                  (stock llama.cpp built --metrics)\n"
      "                 [--metrics-state idle|generating]\n"
      "                 [--metrics-queued N] [--metrics-running N]\n"
      "                 [--metrics-tok-s F] [--metrics-requests N]\n"
      "                 [--metrics-prompt-tokens N] [--metrics-reused N]\n"
      "                 [--metrics-output-tokens N]\n"
      "                 [--fail-hang] [--fail-after N] [--fail-before-head]\n"
      "                  (--fail-before-head: /health, /props, /metrics, /slots and\n"
      "                  /v1/models answer, every model POST is closed with ZERO\n"
      "                  response bytes = the §7.3 pre-head transport failure)\n"
      "                 [--echo-session]\n"
      "                 [--state-file PATH] [--sse-ping-interval MS]\n"
      "                 [--log-level L] [--help]\n");
}

// value form: --key VALUE or --key=VALUE (i advanced past the value).
bool take_value(int argc, char** argv, int& i, const std::string& arg, std::string& out) {
  const size_t eq = arg.find('=');
  if (eq != std::string::npos) { out = arg.substr(eq + 1); return true; }
  if (i + 1 < argc) { out = argv[++i]; return true; }
  std::fprintf(stderr, "mockllama: %s requires a value\n", arg.c_str());
  return false;
}

bool parse_args(int argc, char** argv) {
  bool have_port = false;
  for (int i = 1; i < argc; ++i) {
    const std::string arg = argv[i];
    const std::string key = arg.substr(0, arg.find('='));
    std::string val;
    if (arg == "--help") { usage(); std::exit(0); } else if (key == "--port") {
      if (!take_value(argc, argv, i, arg, val)) return false;
      int64_t p = 0;
      if (!parse_i64(val, p) || p < 0 || p > 65535) {
        std::fprintf(stderr, "mockllama: bad --port\n");
        return false;
      }
      g_cfg.port = static_cast<uint16_t>(p);
      have_port = true;
    } else if (key == "--control-port") {
      if (!take_value(argc, argv, i, arg, val)) return false;
      int64_t p = 0;
      if (!parse_i64(val, p) || p < 0 || p > 65535) {
        std::fprintf(stderr, "mockllama: bad --control-port\n");
        return false;
      }
      g_cfg.control_port = static_cast<uint16_t>(p);
      g_cfg.has_control_port = true;
    } else if (key == "--slots") {
      if (!take_value(argc, argv, i, arg, val)) return false;
      int64_t n = 0;
      if (!parse_i64(val, n) || n < 1) { std::fprintf(stderr, "mockllama: bad --slots\n"); return false; }
      g_cfg.slots = static_cast<int>(n);
    } else if (key == "--model") {
      if (!take_value(argc, argv, i, arg, val)) return false;
      g_cfg.models.clear();
      for (auto part : util::split(val, ','))
        if (!part.empty()) g_cfg.models.emplace_back(part);
      if (g_cfg.models.empty()) { std::fprintf(stderr, "mockllama: bad --model\n"); return false; }
    } else if (key == "--speed") {
      if (!take_value(argc, argv, i, arg, val)) return false;
      errno = 0;
      char* end = nullptr;
      const double s = std::strtod(val.c_str(), &end);
      if (errno != 0 || !end || *end != '\0' || !(s > 0.0)) {
        std::fprintf(stderr, "mockllama: bad --speed\n");
        return false;
      }
      g_cfg.speed = s;
    } else if (key == "--speed-after") {
      // N=VAL — report VAL in timings from generation N+1 on (drift tests).
      if (!take_value(argc, argv, i, arg, val)) return false;
      const size_t eqp = val.find('=');
      if (eqp == std::string::npos) {
        std::fprintf(stderr, "mockllama: --speed-after wants N=VAL\n");
        return false;
      }
      if (!parse_i64(val.substr(0, eqp), g_cfg.speed_after) ||
          g_cfg.speed_after <= 0) {
        std::fprintf(stderr, "mockllama: bad --speed-after N\n");
        return false;
      }
      errno = 0;
      const std::string vstr(val.substr(eqp + 1));  // must OUTLIVE end2
      char* end2 = nullptr;
      g_cfg.speed_after_val = std::strtod(vstr.c_str(), &end2);
      if (errno != 0 || !end2 || *end2 != '\0' || !(g_cfg.speed_after_val > 0.0)) {
        std::fprintf(stderr, "mockllama: bad --speed-after VAL\n");
        return false;
      }
    } else if (key == "--prefill-floor") {
      // A per-turn floor INSIDE reported prompt_ms (decision #41, timings
      // only). 0 is the default and means today: uncached/speed exactly.
      if (!take_value(argc, argv, i, arg, val)) return false;
      if (!parse_i64(val, g_cfg.prefill_floor_ms) || g_cfg.prefill_floor_ms < 0) {
        std::fprintf(stderr,
                     "mockllama: --prefill-floor needs a non-negative integer\n");
        return false;
      }
    } else if (key == "--prefill-floor-after") {
      // N=MS — report --prefill-floor for generations 1..N, MS for N+1..
      // (the --speed-after precedent, on the floor axis; MS may be 0 to
      // model a floor that goes away).
      if (!take_value(argc, argv, i, arg, val)) return false;
      const size_t eqp = val.find('=');
      if (eqp == std::string::npos) {
        std::fprintf(stderr, "mockllama: --prefill-floor-after wants N=MS\n");
        return false;
      }
      if (!parse_i64(val.substr(0, eqp), g_cfg.prefill_floor_after) ||
          g_cfg.prefill_floor_after <= 0) {
        std::fprintf(stderr, "mockllama: bad --prefill-floor-after N\n");
        return false;
      }
      if (!parse_i64(val.substr(eqp + 1), g_cfg.prefill_floor_after_ms) ||
          g_cfg.prefill_floor_after_ms < 0) {
        std::fprintf(stderr,
                     "mockllama: bad --prefill-floor-after MS (want a "
                     "non-negative integer)\n");
        return false;
      }
    } else if (key == "--load-curve") {
      // Reported per-stream tps vs concurrency (timings only, see Cfg):
      // flat | reciprocal | pow:<a1>:<kstar>:<a2> (M7, decision #39 — the
      // same piecewise law llmp fits at --tune=measured).
      if (!take_value(argc, argv, i, arg, val)) return false;
      g_cfg.curve_flat = g_cfg.curve_recip = g_cfg.curve_pow = false;
      if (val == "flat") {
        g_cfg.curve_flat = true;
      } else if (val == "reciprocal") {
        g_cfg.curve_recip = true;
      } else if (val.rfind("pow:", 0) == 0) {
        const std::string s = val.substr(4);
        const size_t c1 = s.find(':'), c2 = c1 == std::string::npos
                                              ? std::string::npos
                                              : s.find(':', c1 + 1);
        if (c1 == std::string::npos || c2 == std::string::npos ||
            s.find(':', c2 + 1) != std::string::npos) {
          std::fprintf(stderr,
                       "mockllama: --load-curve pow wants <a1>:<kstar>:<a2>\n");
          return false;
        }
        // NAMED locals: strtod's endptr must outlive the parse — pointing e1
        // into a dead substr() temporary is a use-after-scope (ASan caught
        // exactly that here). EMPTY fields are rejected outright: strtod("")
        // succeeds with endptr at the NUL, so "pow::1:1" would otherwise
        // parse as a1=0 and BOOT instead of failing.
        const std::string a1s = s.substr(0, c1);
        const std::string kss = s.substr(c1 + 1, c2 - c1 - 1);
        const std::string a2s = s.substr(c2 + 1);
        if (a1s.empty() || kss.empty() || a2s.empty()) {
          std::fprintf(stderr, "mockllama: empty --load-curve pow field\n");
          return false;
        }
        char* e1 = nullptr;
        char* e2 = nullptr;
        char* e3 = nullptr;
        const double a1 = std::strtod(a1s.c_str(), &e1);
        const long long ks = std::strtoll(kss.c_str(), &e2, 10);
        const double a2 = std::strtod(a2s.c_str(), &e3);
        const bool tail_ok = e1 && *e1 == '\0' && e2 && *e2 == '\0' && e3 &&
                             *e3 == '\0';
        if (!tail_ok || !std::isfinite(a1) || !std::isfinite(a2) || a1 < 0.0 ||
            a1 > 4.0 || a2 < 0.0 || a2 > 4.0 || ks < 1 || ks > 1024) {
          std::fprintf(stderr, "mockllama: bad --load-curve pow values\n");
          return false;
        }
        g_cfg.pow_a1 = a1;
        g_cfg.pow_kstar = static_cast<int>(ks);
        g_cfg.pow_a2 = a2;
        g_cfg.curve_pow = true;
      } else {
        std::fprintf(stderr,
                     "mockllama: --load-curve wants flat|reciprocal|"
                     "pow:<a1>:<kstar>:<a2>\n");
        return false;
      }
    } else if (key == "--metrics-count-load") {
      g_cfg.metrics_count_load = true;
      if (arg.find('=') != std::string::npos) { std::fprintf(stderr, "mockllama: --metrics-count-load takes no value\n"); return false; }
    } else if (key == "--first-token-delay") {
      if (!take_value(argc, argv, i, arg, val)) return false;
      if (!parse_i64(val, g_cfg.first_token_delay_ms) || g_cfg.first_token_delay_ms < 0) {
        std::fprintf(stderr, "mockllama: bad --first-token-delay\n");
        return false;
      }
    } else if (key == "--tokens") {
      if (!take_value(argc, argv, i, arg, val)) return false;
      if (!parse_i64(val, g_cfg.tokens) || g_cfg.tokens < 0) {
        std::fprintf(stderr, "mockllama: bad --tokens\n");
        return false;
      }
    } else if (key == "--sse-ping-interval") {
      if (!take_value(argc, argv, i, arg, val)) return false;
      if (!parse_i64(val, g_cfg.sse_ping_interval_ms) || g_cfg.sse_ping_interval_ms < 1) {
        std::fprintf(stderr, "mockllama: bad --sse-ping-interval\n");
        return false;
      }
    } else if (key == "--fail-after") {
      if (!take_value(argc, argv, i, arg, val)) return false;
      if (!parse_i64(val, g_cfg.fail_after) || g_cfg.fail_after < 1) {
        std::fprintf(stderr, "mockllama: bad --fail-after\n");
        return false;
      }
    } else if (key == "--state-file") {
      if (!take_value(argc, argv, i, arg, val)) return false;
      g_cfg.state_file = val;
    } else if (key == "--log-level") {
      if (!take_value(argc, argv, i, arg, val)) return false;
      const auto lvl = util::parse_log_level(val);
      if (!lvl) { std::fprintf(stderr, "mockllama: bad --log-level\n"); return false; }
      g_cfg.log_level = *lvl;
    } else if (key == "--hold") {
      g_cfg.hold = true;
      if (arg.find('=') != std::string::npos) { std::fprintf(stderr, "mockllama: --hold takes no value\n"); return false; }
    } else if (key == "--fail-connect") {
      g_cfg.fail_connect = true;
    } else if (key == "--fail-health") {
      g_cfg.fail_health = true;
    } else if (key == "--no-slots-endpoint") {
      g_cfg.no_slots_endpoint = true;
    } else if (key == "--no-completion-endpoint") {
      g_cfg.no_completion_endpoint = true;
    } else if (key == "--no-v1-completions-endpoint") {
      g_cfg.no_v1_completions_endpoint = true;
    } else if (key == "--no-chat-endpoint") {
      g_cfg.no_chat_endpoint = true;
    } else if (key == "--slots-shape") {
      if (!take_value(argc, argv, i, arg, val)) return false;
      if (val != "modern" && val != "alt" && val != "strata") {
        std::fprintf(stderr, "mockllama: --slots-shape must be modern, alt or strata\n");
        return false;
      }
      g_cfg.slots_shape = val;
    } else if (key == "--prefill-ms") {
      if (!take_value(argc, argv, i, arg, val)) return false;
      char* end = nullptr;
      const long v = std::strtol(val.c_str(), &end, 10);
      if (!end || *end != '\0' || v < 0) {
        std::fprintf(stderr, "mockllama: --prefill-ms needs a non-negative integer\n");
        return false;
      }
      g_cfg.prefill_ms = v;
    } else if (key == "--no-props-endpoint") {
      g_cfg.no_props_endpoint = true;
    } else if (key == "--props-shape") {
      if (!take_value(argc, argv, i, arg, val)) return false;
      if (val != "modern" && val != "strata") {
        std::fprintf(stderr, "mockllama: --props-shape must be modern or strata\n");
        return false;
      }
      g_cfg.props_shape = val;
    } else if (key == "--props-build") {
      if (!take_value(argc, argv, i, arg, val)) return false;
      g_cfg.props_build = val;
    } else if (key == "--props-total-slots") {
      if (!take_value(argc, argv, i, arg, val)) return false;
      char* end = nullptr;
      const long v = std::strtol(val.c_str(), &end, 10);
      if (!end || *end != '\0' || v < 0) {
        std::fprintf(stderr, "mockllama: --props-total-slots needs a non-negative integer\n");
        return false;
      }
      g_cfg.props_total_slots = v;
    } else if (key == "--props-no-vision") {
      g_cfg.props_vision = false;
    } else if (key == "--props-sleeping") {
      g_cfg.props_sleeping = true;
    } else if (key == "--metrics-shape") {
      if (!take_value(argc, argv, i, arg, val)) return false;
      if (val != "none" && val != "strata" && val != "prometheus") {
        std::fprintf(stderr,
                     "mockllama: --metrics-shape must be none, strata or prometheus\n");
        return false;
      }
      g_cfg.metrics_shape = val;
    } else if (key == "--metrics-state") {
      if (!take_value(argc, argv, i, arg, val)) return false;
      if (val != "idle" && val != "generating") {
        std::fprintf(stderr, "mockllama: --metrics-state must be idle or generating\n");
        return false;
      }
      g_cfg.metrics_state = val;
    } else if (key == "--metrics-queued" || key == "--metrics-running" ||
               key == "--metrics-requests" || key == "--metrics-prompt-tokens" ||
               key == "--metrics-reused" || key == "--metrics-output-tokens") {
      if (!take_value(argc, argv, i, arg, val)) return false;
      char* end = nullptr;
      const long v = std::strtol(val.c_str(), &end, 10);
      if (!end || *end != '\0' || v < 0) {
        std::fprintf(stderr, "mockllama: %s needs a non-negative integer\n",
                     key.c_str());
        return false;
      }
      if (key == "--metrics-queued") g_cfg.metrics_queued = v;
      else if (key == "--metrics-running") g_cfg.metrics_running = v;
      else if (key == "--metrics-requests") g_cfg.metrics_requests = v;
      else if (key == "--metrics-prompt-tokens") g_cfg.metrics_prompt_tokens = v;
      else if (key == "--metrics-reused") g_cfg.metrics_reused = v;
      else g_cfg.metrics_output_tokens = v;
    } else if (key == "--metrics-tok-s") {
      if (!take_value(argc, argv, i, arg, val)) return false;
      char* end = nullptr;
      const double v = std::strtod(val.c_str(), &end);
      if (!end || *end != '\0' || v < 0) {
        std::fprintf(stderr, "mockllama: --metrics-tok-s needs a non-negative number\n");
        return false;
      }
      g_cfg.metrics_tok_s = v;
    } else if (key == "--fail-hang") {
      g_cfg.fail_hang = true;
    } else if (key == "--fail-before-head") {
      g_cfg.fail_before_head = true;
    } else if (key == "--echo-session") {
      g_cfg.echo_session = true;
    } else {
      std::fprintf(stderr, "mockllama: unknown argument %s\n", arg.c_str());
      return false;
    }
  }
  if (!have_port) { std::fprintf(stderr, "mockllama: --port is required\n"); return false; }
  return true;
}

// --fail-connect: bind just long enough to learn a port, then refuse.
uint16_t refuse_port() {
  const int fd = ::socket(AF_INET, SOCK_STREAM, 0);
  if (fd < 0) return 0;
  sockaddr_in a{};
  a.sin_family = AF_INET;
  a.sin_port = htons(g_cfg.port);
  a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
  if (::bind(fd, reinterpret_cast<sockaddr*>(&a), sizeof a) != 0) {
    ::close(fd);
    return 0;
  }
  socklen_t len = sizeof a;
  if (::getsockname(fd, reinterpret_cast<sockaddr*>(&a), &len) != 0) {
    ::close(fd);
    return 0;
  }
  const uint16_t port = ntohs(a.sin_port);
  ::close(fd);  // never listen: peers get ECONNREFUSED
  return port;
}

void write_state_file() {
  if (g_cfg.state_file.empty()) return;
  std::ofstream out(g_cfg.state_file, std::ios::trunc);
  if (!out) {
    util::log(util::LogLevel::Error, kModule, "cannot write --state-file");
    return;
  }
  out << json::dump(state_json(), true) << "\n";
  out.close();
}

}  // namespace

int main(int argc, char** argv) {
  if (!parse_args(argc, argv)) { usage(); return 2; }
  util::log_init(g_cfg.log_level, "", false);
  util::install_signal_handlers();

  g_mock.free_slots = g_cfg.slots;
  for (int i = 0; i < g_cfg.slots; ++i) {
    Slot s;
    s.id = i;
    g_mock.slots.push_back(std::move(s));
  }

  util::log(util::LogLevel::Info, kModule,
            "model=" + g_cfg.models[0] + " slots=" + std::to_string(g_cfg.slots) +
                " speed=" + std::to_string(g_cfg.speed) + " tok/s tokens=" +
                std::to_string(g_cfg.tokens) + (g_cfg.hold ? " HOLD" : ""));

  if (g_cfg.fail_connect) {
    const uint16_t port = refuse_port();
    if (port == 0) {
      std::fprintf(stderr, "mockllama: cannot reserve a port (--fail-connect)\n");
      return 3;
    }
    std::printf("mockllama refusing on 127.0.0.1:%u\n", port);
    std::fflush(stdout);
    while (!util::stop_requested().load(std::memory_order_relaxed)) sleep_ms(50);
    write_state_file();
    return 0;
  }

  http::Server srv;
  std::string err;
  if (!srv.listen("127.0.0.1", g_cfg.port, err)) {
    std::fprintf(stderr, "mockllama: listen failed: %s\n", err.c_str());
    return 3;
  }
  // Port-discovery handshake (§2 pins no mechanism; stdout lines below,
  // main port first, then the control port when configured).
  std::printf("mockllama listening on 127.0.0.1:%u\n", srv.port());
  std::fflush(stdout);
  http::Server ctrl_srv;
  std::thread ctrl_th;
  if (g_cfg.has_control_port) {
    if (!ctrl_srv.listen("127.0.0.1", g_cfg.control_port, err)) {
      std::fprintf(stderr, "mockllama: control listen failed: %s\n", err.c_str());
      return 3;
    }
    ctrl_th = std::thread([&ctrl_srv] { ctrl_srv.serve(handle_control_only); });
    std::printf("mockllama control on 127.0.0.1:%u\n", ctrl_srv.port());
    std::fflush(stdout);
  }

  srv.serve(handle_main);  // accept loop on main thread; wakes on SIGINT/SIGTERM

  if (g_cfg.has_control_port) {
    ctrl_srv.stop();
    if (ctrl_th.joinable()) ctrl_th.join();
  }
  write_state_file();  // §2: dump JSON state on exit (clean shutdown path)
  return 0;
}
