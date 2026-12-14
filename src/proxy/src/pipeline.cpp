// proxy::Pipeline — thin orchestration per llmp-spec §4.3 + modules/proxy.md §2.
// All routing DECISIONS live in core; this file sequences them, moves bytes,
// and translates errors (OpenAI-shaped). Raw request bytes are forwarded
// verbatim; JSON is parsed for inspection only (§4.3 invariant). No policy
// logic here.
#include "ui_internal.hpp"

#include <llmp/proxy/pipeline.hpp>

#include <algorithm>
#include <cctype>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include <llmp/core/session.hpp>
#include <llmp/http/sse.hpp>
#include <llmp/perf/perf.hpp>
#include <llmp/status/view.hpp>
#include <llmp/util/log.hpp>
#include <llmp/util/str.hpp>

namespace llmp::proxy {
namespace {

namespace http = llmp::http;
namespace json = llmp::json;
namespace core = llmp::core;
namespace status = llmp::status;
namespace util = llmp::util;

constexpr std::string_view kModule = "proxy";
constexpr std::string_view kSessionHeader = "X-LLMP-Session";
constexpr std::string_view kBackendHeader = "X-LLMP-Backend";

// EvRequestProgress throttle floor (llmp-spec §5.4: ≥ 1 s/request).
constexpr util::Duration kProgressInterval{1000};

std::span<const std::byte> span_of(const http::Bytes& b) { return {b.data(), b.size()}; }
std::span<const std::byte> span_of(std::string_view s) {
  return {reinterpret_cast<const std::byte*>(s.data()), s.size()};  // NOLINT
}

// Constant-time byte equality for the Bearer-key gate now lives in
// util::constant_time_equal — the dashboard token gate (proxy/ui.cpp) compares
// a presented secret the same way, and the two must not drift apart.
std::string_view sv_of(const http::Bytes& b) {
  return {reinterpret_cast<const char*>(b.data()), b.size()};  // NOLINT
}

util::Duration ms_between(const util::TimePoint& from, const util::TimePoint& to) {
  if (from.time_since_epoch().count() == 0 || to.time_since_epoch().count() == 0)
    return util::Duration{0};
  return std::chrono::duration_cast<util::Duration>(to - from);
}

bool name_equal_ic(std::string_view a, std::string_view b) {
  if (a.size() != b.size()) return false;
  for (size_t i = 0; i < a.size(); ++i) {
    if (std::tolower(static_cast<unsigned char>(a[i])) !=
        std::tolower(static_cast<unsigned char>(b[i])))
      return false;
  }
  return true;
}

// Hop-by-hop headers stripped from the relayed response head (llmp-spec §8:
// Connection, Transfer-Encoding, Keep-Alive, Upgrade).
bool is_hop_by_hop(std::string_view name) {
  static constexpr std::string_view kHop[] = {"Connection", "Transfer-Encoding",
                                              "Keep-Alive", "Upgrade"};
  for (const auto h : kHop)
    if (name_equal_ic(name, h)) return true;
  return false;
}

std::string normalize_path(std::string_view path) {
  // Trailing-slash canonicalization: "/x/" routes exactly like "/x" (one
  // trailing slash stripped; root exempt). Pinned in test_classify_parse.
  std::string p(path);
  if (p.size() > 1 && p.back() == '/') p.pop_back();
  return p;
}

std::string client_ip(std::string_view addr) {
  // req.client_addr is "ip:port"; IPv6 arrives bracketed "[::1]:port".
  if (!addr.empty() && addr.front() == '[') {
    const size_t close = addr.find(']');
    if (close != std::string_view::npos) return std::string(addr.substr(1, close - 1));
  }
  const size_t colon = addr.rfind(':');
  return colon == std::string_view::npos ? std::string(addr)
                                         : std::string(addr.substr(0, colon));
}

std::string xff_entry(std::string_view ip) {
  // §8: X-Forwarded-For formats IPv6 in brackets.
  if (ip.find(':') != std::string_view::npos) return "[" + std::string(ip) + "]";
  return std::string(ip);
}

// OpenAI-shaped error body: {"error":{"message","type","code"}} (proxy.md §2).
json::Value error_body(std::string_view message, std::string_view type) {
  json::Value err = json::Value::object();
  err["message"] = json::Value(std::string(message));
  err["type"] = json::Value(std::string(type));
  err["code"] = json::Value();  // null: no machine code in v1
  json::Value root = json::Value::object();
  root["error"] = std::move(err);
  return root;
}

void write_json_response(http::Server::Sink& sink, int status_code, const json::Value& v) {
  const std::string text = json::dump(v);
  http::Headers h;
  h.add("Content-Type", "application/json");
  h.add("Content-Length", std::to_string(text.size()));
  sink.write_head(status_code, h);
  sink.write_chunk(span_of(text));
}

// llmp-generated error response; retry_after adds `Retry-After: 1` (429 path,
// llmp-spec §5.2/§7.2). DECLARED in ui_internal.hpp: ui.cpp answers its own
// 404/503 with it, so a dashboard error and a proxy error are the same shape.
// (Defined below the anonymous namespace for that reason.)

// 405 with Allow (llmp-spec §8 methods).
void respond_method_not_allowed(http::Server::Sink& sink, std::string_view allow) {
  http::Headers h;
  h.add("Allow", std::string(allow));
  h.add("Content-Type", "application/json");
  const std::string text = json::dump(
      error_body("method not allowed, expected " + std::string(allow), "invalid_request_error"));
  h.add("Content-Length", std::to_string(text.size()));
  sink.write_head(405, h);
  sink.write_chunk(span_of(text));
}

// C7b/C7c (llmp-spec §5.5 — the proxy OWNS this parse): best-effort read of
// the llama.cpp `timings` object (predicted_per_second + the perf signals).
// Missing keys and parse failure leave the respective optional empty — the
// caller keeps its computed fallback, silently (C7b doctrine).
struct BufferedTimings {
  std::optional<uint64_t> tokens;  // usage.completion_tokens (buffered only)
  std::optional<double> tps;       // timings.predicted_per_second
  std::optional<int64_t> prompt_n;
  std::optional<double> prompt_ms;
  std::optional<int64_t> cache_n;
};

namespace {

void fill_timings(const json::Value& root, BufferedTimings& out) {
  const json::Value& t = root.at("timings");
  if (!t.is_object()) return;
  const json::Value& pps = t.at("predicted_per_second");
  if (pps.is_number()) {
    const double d = pps.as_double(-1.0);
    if (d > 0.0) out.tps = d;
  }
  const json::Value& pn = t.at("prompt_n");
  if (pn.is_number()) {
    const int64_t n = pn.as_int(-1);
    if (n >= 0) out.prompt_n = n;
  }
  const json::Value& pm = t.at("prompt_ms");
  if (pm.is_number()) {
    const double d = pm.as_double(-1.0);
    if (d >= 0.0) out.prompt_ms = d;
  }
  const json::Value& cn = t.at("cache_n");
  if (cn.is_number()) {
    const int64_t n = cn.as_int(-1);
    if (n >= 0) out.cache_n = n;
  }
}

}  // namespace

// Every in-band signal of a buffered (non-stream) completion body.
BufferedTimings extract_buffered_timings(std::string_view json_text) {
  BufferedTimings out;
  if (json_text.empty()) return out;
  auto parsed = json::parse(json_text);
  const auto* v = std::get_if<json::Value>(&parsed);
  if (!v || !v->is_object()) return out;
  const json::Value& u = v->at("usage");
  if (u.is_object()) {
    const json::Value& ct = u.at("completion_tokens");
    if (ct.is_number()) {
      const int64_t n = ct.as_int(-1);
      if (n >= 0) out.tokens = static_cast<uint64_t>(n);
    }
  }
  fill_timings(*v, out);
  return out;
}

// The last SSE payload of a stream may carry the full usage+timings object
// (llama.cpp's final event). `tokens` stays empty here: streamed token count
// remains the SSE-event approximation (§5.3) — only timings are harvested.
BufferedTimings extract_stream_tail_timing(std::string_view json_text) {
  BufferedTimings out;
  if (json_text.empty()) return out;
  auto parsed = json::parse(json_text);
  const auto* v = std::get_if<json::Value>(&parsed);
  if (!v || !v->is_object()) return out;
  fill_timings(*v, out);
  return out;
}

const char* error_name(http::Client::Error e) {
  using E = http::Client::Error;
  switch (e) {
    case E::ConnectRefused: return "ConnectRefused";
    case E::ConnectTimeout: return "ConnectTimeout";
    case E::ConnectDns: return "ConnectDns";
    case E::TlsUnsupported: return "TlsUnsupported";
    case E::SendFailed: return "SendFailed";
    case E::RecvEof: return "RecvEof";
    case E::RecvTimeout: return "RecvTimeout";
    case E::BadResponse: return "BadResponse";
    case E::TooManyConns: return "TooManyConns";
  }
  return "Unknown";
}

}  // namespace

void respond_error(http::Server::Sink& sink, int status_code, std::string_view type,
                   std::string_view message, bool retry_after) {
  http::Headers h;
  if (retry_after) h.add("Retry-After", "1");
  h.add("Content-Type", "application/json");
  const std::string text = json::dump(error_body(message, type));
  h.add("Content-Length", std::to_string(text.size()));
  sink.write_head(status_code, h);
  sink.write_chunk(span_of(text));
}

// ------------------------------------------------------------ construction --
Pipeline::Pipeline(Deps deps)
    : deps_(std::move(deps)),
      bus_([this] {
        std::vector<status::StatusSink*> t{&deps_.status_model};
        if (deps_.event_tap != nullptr) t.push_back(deps_.event_tap);
        return t;
      }()),
      streams_(deps_.opts.ui_max_streams) {}

// ------------------------------------------------------------- classify ----
Classified classify(const http::Request& req) {
  Classified out{Classified::Kind::Unknown, false};
  const std::string path = normalize_path(req.path);
  if (path == "/v1/chat/completions")
    out.kind = Classified::Kind::ChatCompletions;
  else if (path == "/v1/completions")
    out.kind = Classified::Kind::Completions;
  else if (path == "/v1/models")
    out.kind = Classified::Kind::Models;
  else if (path == "/health")
    out.kind = Classified::Kind::Health;
  else if (path == "/stats")
    out.kind = Classified::Kind::Stats;
  // The dashboard routes. classify() reports them whether or not --no-ui
  // disabled SERVING them: classification is a pure path property (it is unit-
  // tested as one), and whether the document exists is a handler decision. The
  // asset list is exact-match for the same reason — no prefix routing, so
  // nothing can be walked off the table.
  else if (path == "/ui" || path == "/ui/index.html" || path == "/ui/app.css" ||
           path == "/ui/app.js")
    out.kind = Classified::Kind::Ui;
  else if (path == "/stats/stream")
    out.kind = Classified::Kind::StatsStream;
  else if (path == "/")
    out.kind = Classified::Kind::Index;
  if (out.kind != Classified::Kind::ChatCompletions &&
      out.kind != Classified::Kind::Completions)
    return out;  // wants_stream stays false for non-proxyable kinds (§1)
  // body.stream == true — honored for BOTH chat and completions. Inspection
  // only: an unparseable body simply means "no stream flag" (parse_body 400s).
  if (!req.body.empty()) {
    auto parsed = json::parse(sv_of(req.body));
    if (auto* v = std::get_if<json::Value>(&parsed); v && v->is_object())
      out.wants_stream = v->at("stream").as_bool(false);
  }
  return out;
}

// ------------------------------------------------------------ parse_body ----
std::variant<json::Value, std::string /*400 msg*/> parse_body(const http::Request& req,
                                                              size_t max_json_bytes) {
  if (req.body.size() > max_json_bytes)
    return std::string("request body exceeds the maximum accepted size");
  if (req.body.empty()) return std::string("request body is empty");
  // Content-type is NOT a gate: valid JSON under any (or no) content-type
  // parses (test_classify_parse pins this).
  auto parsed = json::parse(sv_of(req.body));
  if (auto* v = std::get_if<json::Value>(&parsed)) return std::move(*v);
  const auto& pe = std::get<json::ParseError>(parsed);
  return std::string("request body is not valid JSON: ") + pe.message;
}

// ---------------------------------------------------- parse_stats_query ----
// GET /stats?...  (llmp-spec §5.3, v0.3):
//   since=<seq>   include events[] with delivery seq > since. Absent = NO
//                 events section: a plain `curl /stats` stays the lean
//                 debugging surface it always was, and the dashboard asks for
//                 its own catch-up explicitly (?since=0).
//   view=core     the volatile subset only (envelope + backends + totals +
//                 live): what an SSE tick frame re-sends. Default view=full.
// Anything else — unknown keys, a cache-busting &_=, a malformed value — is
// ignored rather than 400'd: a monitoring endpoint that breaks on a stray
// query parameter is worse than one that answers.
StatsQuery parse_stats_query(std::string_view query) {
  StatsQuery q;
  for (const std::string_view kv : util::split(query, '&')) {
    const size_t eq = kv.find('=');
    if (eq == std::string_view::npos) continue;
    const std::string_view key = kv.substr(0, eq);
    const std::string_view val = kv.substr(eq + 1);
    if (key == "since") {
      uint64_t n = 0;
      bool digits = !val.empty();
      for (const char c : val) {
        if (c < '0' || c > '9' || n > (0xFFFFFFFFFFFFFFFFull - 9) / 10) {
          digits = false;
          break;
        }
        n = n * 10 + static_cast<uint64_t>(c - '0');
      }
      if (digits) {
        q.since = n;
        q.want_events = true;
      }
    } else if (key == "view") {
      if (util::iequals(val, "core")) q.full = false;
      else if (util::iequals(val, "full")) q.full = true;
    }
  }
  return q;
}

// ------------------------------------------------------- translate_reject ---
void translate_reject(core::Reject reject, std::string_view detail, int& status_code,
                      json::Value& body) {
  // llmp-spec §5.2 + proxy.md §2: QueueTimeout/BoundFull → 429 (the caller
  // adds Retry-After: 1 from the mapped status); NoHealthyBackend → 503;
  // Shutdown → 503. BoundFull has no type of its own in the §2 type list
  // ("maps to 429 like QueueTimeout", §5.2) → llmp_queue_timeout. Shutdown
  // has no listed type either → server_error (the OpenAI-standard 5xx type).
  // Both spellings are REPORTED ambiguity resolutions (M4 brief).
  std::string_view type = "server_error";
  switch (reject) {
    case core::Reject::QueueTimeout:
    case core::Reject::BoundFull:
      status_code = 429;
      type = "llmp_queue_timeout";
      break;
    case core::Reject::NoHealthyBackend:
      status_code = 503;
      type = "llmp_no_backends";
      break;
    case core::Reject::Shutdown:
      status_code = 503;
      type = "server_error";
      break;
  }
  body = error_body(detail, type);
}

// ---------------------------------------------------------------- handle ----
void Pipeline::handle(http::Request&& req, http::Server::Sink& sink) {
  const util::Options& opts = deps_.opts;
  const Classified cls = classify(req);
  const bool proxyable = cls.kind == Classified::Kind::ChatCompletions ||
                         cls.kind == Classified::Kind::Completions;

  // ---- routing + method gate (proxy.md §2; llmp-spec §8 methods) ----
  if (proxyable) {
    if (req.method != http::Method::Post) {
      respond_method_not_allowed(sink, "POST");
      return;
    }
  } else {
    switch (cls.kind) {
      case Classified::Kind::Unknown:
        respond_error(sink, 404, "invalid_request_error",
                      "unknown path " + req.path +
                          " (llmp serves /v1/chat/completions, /v1/completions, "
                          "/v1/models, /health, /stats, /stats/stream, /ui)",
                      false);
        return;
      case Classified::Kind::Models:
      case Classified::Kind::Health:
      case Classified::Kind::Stats:
      case Classified::Kind::Ui:
      case Classified::Kind::Index: {
        const bool get_or_head =
            req.method == http::Method::Get || req.method == http::Method::Head;
        if (!get_or_head) {
          respond_method_not_allowed(sink, "GET, HEAD");
          return;
        }
        break;
      }
      case Classified::Kind::StatsStream:
        // GET only, deliberately: a HEAD stream would discard every frame the
        // loop produces (Sink's HEAD rule), so the worker would spin producing a
        // response nobody reads, with no socket backpressure to stop it.
        if (req.method != http::Method::Get) {
          respond_method_not_allowed(sink, "GET");
          return;
        }
        break;
      case Classified::Kind::ChatCompletions:
      case Classified::Kind::Completions:
        break;  // unreachable: proxyable handled above
    }
  }

  // ---- public lanes: the page and the redirect, no credential ----
  if (cls.kind == Classified::Kind::StatsStream && !opts.ui) {
    // --no-ui takes the push channel away but never the document: /stats is the
    // debugging surface it has been since v0.1, and a monitor that disappears
    // with the pretty picture would be a regression, not a config option.
    respond_error(sink, 404, "invalid_request_error",
                  "the status stream is disabled (started with --no-ui; "
                  "GET /stats still answers)",
                  false);
    return;
  }
  // The document has to be fetchable by a browser that has never seen a token
  // (that is what puts it in the URL bar), and it carries no secret of its own
  // except the read token the handler injects into it. Every DATA route —
  // /stats, /stats/stream, /v1/* — stays behind a credential.
  if (cls.kind == Classified::Kind::Index || cls.kind == Classified::Kind::Ui) {
    if (!opts.ui) {
      respond_error(sink, 404, "invalid_request_error",
                    "the dashboard is disabled (started with --no-ui)", false);
      return;
    }
    if (cls.kind == Classified::Kind::Index) {
      // A redirect, not the document at "/": the asset paths are absolute
      // (/ui/app.css), so serving the page at both paths would break them.
      http::Headers h;
      h.add("Location", "/ui");
      h.add("Content-Length", "0");
      sink.write_head(302, h);
      sink.finish();
      return;
    }
    ui::serve_document(opts, sink, normalize_path(req.path));
    return;
  }

  // ---- step 1: auth, by lane (llmp-spec §5.3) ----
  // The read lane accepts the API key OR the dashboard token: both are
  // read-only, and a browser must be able to poll /stats without ever having
  // seen the key that can spend inference. Mutations (today none, tomorrow
  // possibly some, per the capabilities[] list) stay API-key-only.
  if (cls.kind == Classified::Kind::Stats ||
      cls.kind == Classified::Kind::StatsStream) {
    if (!ui::read_authorized(req, opts)) {
      respond_error(sink, 401, "authentication_error",
                    "missing or invalid credential: /stats accepts the API key "
                    "or the dashboard token (see the 'dashboard token' line at "
                    "startup)",
                    false);
      return;
    }
  } else if (cls.kind != Classified::Kind::Health && !opts.api_keys.empty()) {
    bool ok = false;
    if (auto hdr = req.headers.get("Authorization")) {
      constexpr std::string_view kBearer = "Bearer ";
      if (hdr->size() > kBearer.size() && hdr->compare(0, kBearer.size(), kBearer) == 0) {
        const std::string key(hdr->substr(kBearer.size()));
        // Compare against EVERY configured key without short-circuiting, so the
        // matching index is not observable by timing either (see the helper).
        for (const auto& configured : opts.api_keys)
          ok |= util::constant_time_equal(key, configured);
      }
    }
    if (!ok) {
      respond_error(sink, 401, "authentication_error", "missing or invalid API key", false);
      return;
    }
  }

  // ---- non-proxy endpoints served locally ----
  switch (cls.kind) {
    case Classified::Kind::Health: {
      json::Value v = json::Value::object();
      v["status"] = json::Value(std::string("ok"));
      write_json_response(sink, 200, v);  // ALWAYS 200: llmp itself is up (§2)
      return;
    }
    case Classified::Kind::Models:
      write_json_response(sink, 200, deps_.models.oai_models_document());  // C16, L7 only
      return;
    case Classified::Kind::Stats: {
      const StatsQuery q = parse_stats_query(req.query);
      write_json_response(sink, 200, stats_document(deps_, q, util::now()));
      return;
    }
    case Classified::Kind::StatsStream:
      // Blocks this worker until the peer or the server ends it (that is what
      // a push stream is; --ui-max-streams bounds how many may, and
      // --ui-stream-max-age bounds how long one may).
      serve_stats_stream(deps_, req, sink, streams_);
      return;
    case Classified::Kind::Ui:
    case Classified::Kind::Index:
      return;  // unreachable: the public lanes answered above
    default:
      break;  // proxyable kinds continue the lifecycle
  }

  // ---- step 2: parse body (inspection only; raw bytes forwarded later) ----
  auto parsed = parse_body(req, opts.max_body_bytes);
  if (const auto* msg = std::get_if<std::string>(&parsed)) {
    respond_error(sink, 400, "invalid_request_error", *msg, false);
    return;
  }
  const json::Value& body = std::get<json::Value>(parsed);

  // ---- step 3: digest + identity (digest failure → 400, NOTHING routed) ----
  if (!json::canonical_prompt(body)) {
    respond_error(sink, 400, "invalid_request_error",
                  "request body is not a usable chat/completions request "
                  "(requires a JSON object with a messages array or a prompt)",
                  false);
    return;
  }
  const core::PromptDigest digest = core::make_digest(body, opts.prefix_block);
  const std::string model(body.at("model").is_string()
                              ? std::string(body.at("model").as_string())
                              : std::string());
  // Identity is digest-derived ONLY (§6.4): a client-sent X-LLMP-Session
  // REQUEST header is ignored for routing; the deepest checkpoint hit wins,
  // else the request starts a new session at its own full depth.
  std::string session_id;
  if (auto hit = deps_.affinity.resolve(digest, util::now()))
    session_id = hit->session_id;
  else
    session_id = core::session_id_for_digest(digest);

  // ---- steps 4–9: acquire (retry §7.3), index, forward, relay, complete ----
  const int max_attempts = std::max(1, opts.retries);
  std::vector<core::BackendId> exclude;
  std::optional<core::Lease> lease;  // current attempt's admit; dtor releases
  bool retried = false;
  bool admitted_any = false;  // Start fired at least once → Done owed (§7.3)
  const uint64_t req_bytes = req.body.size();
  const bool stream = cls.wants_stream;
  const std::string kind = cls.kind == Classified::Kind::ChatCompletions ? "chat"
                                                                         : "completion";
  status::StatusSink& bus = bus_;  // StatusModel + optional perf tap (§ perf.md §5)

  const util::TimePoint t_start = util::now();
  int out_status = 0;  // relayed backend status, or llmp-generated outcome
  uint64_t out_tokens = 0;
  bool client_aborted = false;
  bool upstream_failed = false;
  bool responded = false;  // llmp already wrote an error head (pool-assert path)
  util::TimePoint t_head{};
  util::TimePoint t_first{};
  std::optional<double> backend_tps;  // timings.predicted_per_second (C7b)
  // C7c perf sampling (modules/perf.md §5): in-band timings + llmp's own
  // concurrency accounting. -1 = upstream did not report the key.
  int64_t perf_prompt_n = -1;
  double perf_prompt_ms = -1.0;
  int64_t perf_cache_n = -1;
  int perf_k_admit = 0;  // active slots on the backend right after admit
  int perf_k_end = 0;    // active slots at completion (self still held)
  std::string done_backend;

  // Active-slot count for one backend (k sampling source, perf.md §3):
  // Router::stats() is the lock-protected snapshot; cheap at admit/done only.
  auto active_on = [this](const std::string& name) {
    int total = 0;
    for (const auto& bs : deps_.router.snapshot(util::now()))
      if (bs.cfg.name == name) total += bs.active;
    return total;
  };

  for (int attempt = 1;; ++attempt) {
    // Cancel composes stop ∨ client hangup (§7.2: a queued-client hangup
    // releases the ticket promptly; core itself performs no I/O).
    const core::CancelFn cancel = [&sink, &deps = deps_] {
      return deps.stop_requested.load(std::memory_order_relaxed) || sink.probe_hangup();
    };
    core::RouteRequest rr;
    rr.session = core::SessionKey{session_id};
    rr.digest = &digest;
    rr.model = model;
    rr.now = util::now();
    rr.exclude = exclude;
    auto acquired = deps_.router.acquire(rr, opts.queue_timeout, cancel);
    if (auto* rej = std::get_if<core::Reject>(&acquired)) {
      const std::string_view msg =
          *rej == core::Reject::QueueTimeout
              ? "no backend capacity available within the queue timeout"
          : *rej == core::Reject::BoundFull
              ? "bound backend is full and the queue policy rejects waiting"
          : *rej == core::Reject::Shutdown ? "llmp is shutting down"
                                           : "no healthy backends available";
      int status_code = 500;
      json::Value err_body;
      translate_reject(*rej, msg, status_code, err_body);
      respond_error(sink, status_code, err_body.at("error").at("type").as_string(),
                    err_body.at("error").at("message").as_string(),
                    /*retry_after=*/status_code == 429);
      break;  // Done NOT owed: no Start happened on this path
    }
    lease = std::move(std::get<core::Lease>(acquired));
    const core::BackendId bid = lease->backend();
    core::Backend* backend = deps_.registry.by_id(bid);

    // step 6: bind at ADMIT time (§6.3) + refcount + per-attempt Start (§7.3).
    done_backend = backend ? backend->cfg.name : std::string();
    deps_.affinity.index(session_id, digest, bid, util::now());
    deps_.affinity.add_ref(session_id);
    admitted_any = true;
    perf_k_admit = active_on(done_backend);  // C7c: self included, slot held
    // M7.1 placement audit (decision #40): the decision that produced this
    // admit rides the start record. An unstamped Lease (every tier below
    // measured, and affinity keeps) emits the pre-audit record unchanged.
    status::EvRequestStart start_ev;
    start_ev.session = session_id;
    start_ev.backend = done_backend;
    start_ev.kind = kind;
    start_ev.stream = stream;
    start_ev.req_bytes = req_bytes;
    const core::TuneStamp& tst = lease->tune_stamp();
    if (tst.via > 0) {
      start_ev.tune_via = tst.via == 1 ? "hot" : tst.via == 2 ? "belief" : "prior";
      start_ev.tune_keep = tst.keep;  // a priced keep: billed, never competed
      start_ev.tune_price = tst.price;
      start_ev.tune_alt_hint = tst.alt_hint;
      start_ev.tune_alt_rr = tst.alt_rr;
      start_ev.tune_div_hint = tst.div_hint;
      start_ev.tune_div_rr = tst.div_rr;
      if (!tst.runner_name.empty()) {
        start_ev.tune_runner = tst.runner_name;
        start_ev.tune_ratio = tst.ratio;
      }
    }
    bus.emit(std::move(start_ev));

    http::Client* client = nullptr;
    if (backend) {
      if (auto it = deps_.clients_by_backend.find(done_backend);
          it != deps_.clients_by_backend.end())
        client = it->second;
    }
    if (!client) {
      // Wiring bug (app must wire one Client per backend): assertion-level.
      util::log(util::LogLevel::Error, kModule,
                "no http client wired for backend " + done_backend);
      deps_.affinity.drop_ref(session_id);
      out_status = 500;
      upstream_failed = true;
      respond_error(sink, 500, "server_error", "internal proxy error: no client for backend",
                    false);
      responded = true;
      break;
    }

    // ---- step 7: forward (raw request bytes; rebuilt head, §8 grammar) ----
    // BackendOpt carries host+port only (util's URL parser NOTE: the optional
    // path prefix is accepted and ignored in v1), so the §8 prefix-join
    // degenerates to identity: the forwarded target is the original path
    // (+query). The trailing-slash canonicalization applied to ROUTING is
    // carried through, so a backend always sees the canonical form of a route
    // llmp accepted (test_classify_parse pins "/v1/chat/completions/" 200s).
    std::string target = normalize_path(req.path);
    if (!req.query.empty()) target += '?' + req.query;
    http::Headers fwd;
    fwd.add("Host", backend->cfg.host + ":" + std::to_string(backend->cfg.port));
    // Authorization = backend key (v1: none — §2 step 7).
    if (auto ct = req.headers.get("Content-Type")) fwd.add("Content-Type", std::string(*ct));
    if (auto ac = req.headers.get("Accept")) fwd.add("Accept", std::string(*ac));
    {  // X-Forwarded-For APPENDS to any client-sent value (§8).
      const std::string entry = xff_entry(client_ip(req.client_addr));
      if (auto prior = req.headers.get("X-Forwarded-For"))
        fwd.add("X-Forwarded-For", std::string(*prior) + ", " + entry);
      else
        fwd.add("X-Forwarded-For", entry);
    }
    fwd.add(std::string(kSessionHeader), session_id);  // toward backend, debug ONLY (§6.4)

    // ---- step 8: relay ----
    //
    // LIVE relay (amendment #22, http.md §2 + proxy.md §2 step 8): post_stream
    // delivers the backend head via on_head AT RECEIPT — write_head goes to the
    // client immediately (status + backend headers minus hop-by-hop +
    // X-LLMP-Backend), then every upstream socket read is relayed verbatim
    // through Sink::write_chunk while SseObserver counts events. All §8 relay
    // invariants hold: status, body bytes and non-hop-by-hop headers
    // unmodified; "chunk boundaries in a stream are llmp's own"; Sink flushes
    // every write (§3 <25 ms inter-event). §7.3 retry policy is UNCHANGED:
    // retries happen ONLY before the head arrives (transport failures); once
    // on_head fired the relay is COMMITTED — a 4xx/5xx head relays verbatim
    // and a mid-stream upstream failure simply ENDS the client stream (the
    // server's finish() closes it; upstream_failed records it — never a
    // generated error body after a head was sent).
    //
    std::string last_event_payload;  // last `data:` payload — C7b extraction
    uint64_t sse_events = 0;
    util::TimePoint last_progress = util::now();
    std::atomic<bool> cancel_up{false};
    http::SseObserver obs;
    obs.on_event([&](std::string_view payload) {
      if (payload == "[DONE]") return;  // framing marker, not a token event
      ++sse_events;
      last_event_payload = std::string(payload);
    });

    enum class Action { Complete, Retry, MidFail, Gone } action = Action::Complete;
    http::Client::Error fwd_err = http::Client::Error::BadResponse;

    if (stream) {
      bool head_delivered = false;  // on_head fired → relay committed (§7.3)
      auto r = client->post_stream(
          target, fwd, span_of(req.body),
          [&](const http::Client::Head& head) {
            head_delivered = true;
            t_head = util::now();
            out_status = head.status;
            if (sink.client_gone() || sink.probe_hangup()) {
              // Client vanished before the head: relay nothing (§7.3 abort).
              client_aborted = true;
              cancel_up.store(true, std::memory_order_relaxed);
              return;
            }
            http::Headers out_h;
            for (const auto& f : head.headers.vec())
              if (!is_hop_by_hop(f.first)) out_h.add(f.first, f.second);
            if (opts.send_backend_header) out_h.add(std::string(kBackendHeader), done_backend);
            sink.write_head(out_status, out_h);  // Sink applies its own framing (§8)
          },
          [&](std::span<const std::byte> part) -> bool {
            if (sink.client_gone() || sink.probe_hangup()) {
              client_aborted = true;
              cancel_up.store(true, std::memory_order_relaxed);
              return false;  // clean stop → post_stream closes the upstream conn
            }
            if (t_first.time_since_epoch().count() == 0) t_first = util::now();
            obs.feed(part);
            sink.write_chunk(part);  // verbatim, flushed per write (§3)
            if (sink.client_gone()) {  // sticky write failure → peer is gone
              client_aborted = true;
              cancel_up.store(true, std::memory_order_relaxed);
              return false;
            }
            const util::TimePoint now = util::now();
            if (sse_events > 0 && now - last_progress >= kProgressInterval) {
              last_progress = now;
              bus.emit(status::EvRequestProgress{session_id, done_backend, sse_events});
            }
            return true;
          },
          cancel_up);
      out_tokens = sse_events;  // SSE events approximate streamed tokens (§5.3)
      const BufferedTimings tg = extract_stream_tail_timing(last_event_payload);
      backend_tps = tg.tps;  // C7b: upstream-reported decode speed wins
      if (tg.prompt_n) perf_prompt_n = static_cast<int64_t>(*tg.prompt_n);
      if (tg.prompt_ms) perf_prompt_ms = *tg.prompt_ms;
      if (tg.cache_n) perf_cache_n = static_cast<int64_t>(*tg.cache_n);
      if (std::holds_alternative<http::Client::Stream>(r)) {
        action = client_aborted ? Action::Gone : Action::Complete;
      } else {
        fwd_err = std::get<http::Client::Error>(r);
        if (head_delivered)
          action = client_aborted ? Action::Gone : Action::MidFail;
        else if (client_aborted)
          action = Action::Gone;
        else if (fwd_err == http::Client::Error::TooManyConns) {
          // §7.3 invariant, mirroring the non-stream path: local pool
          // exhaustion is NOT a backend transport failure — 500, no retry,
          // and critically no on_health(DOWN) for a local condition.
          util::log(util::LogLevel::Error, kModule,
                    "TooManyConns on backend " + done_backend +
                        " (queueing invariant violated)");
          deps_.affinity.drop_ref(session_id);
          out_status = 500;
          upstream_failed = true;
          respond_error(sink, 500, "server_error", "internal connection-pool limit", false);
          responded = true;
          break;
        } else
          action = Action::Retry;  // transport failure before any head (§7.3)
      }
    } else {
      auto r = client->post(target, fwd, span_of(req.body));
      if (auto* resp = std::get_if<http::Response>(&r)) {
        t_head = util::now();
        t_first = t_head;
        out_status = resp->status;
        if (sink.client_gone() || sink.probe_hangup()) {
          client_aborted = true;
          action = Action::Gone;
        } else {
          http::Headers out_h;
          for (const auto& f : resp->headers.vec())
            if (!is_hop_by_hop(f.first)) out_h.add(f.first, f.second);
          if (opts.send_backend_header) out_h.add(std::string(kBackendHeader), done_backend);
          sink.write_head(out_status, out_h);
          sink.write_chunk(span_of(resp->body));
          const BufferedTimings bt = extract_buffered_timings(sv_of(resp->body));
          backend_tps = bt.tps;
          out_tokens = bt.tokens.value_or(0);
          if (bt.prompt_n) perf_prompt_n = static_cast<int64_t>(*bt.prompt_n);
          if (bt.prompt_ms) perf_prompt_ms = *bt.prompt_ms;
          if (bt.cache_n) perf_cache_n = static_cast<int64_t>(*bt.cache_n);
        }
      } else {
        fwd_err = std::get<http::Client::Error>(r);
        if (fwd_err == http::Client::Error::TooManyConns) {
          // §7.3: queueing makes this assertion-level — log, 500, no retry.
          util::log(util::LogLevel::Error, kModule,
                    "TooManyConns on backend " + done_backend +
                        " (queueing invariant violated)");
          deps_.affinity.drop_ref(session_id);
          out_status = 500;
          upstream_failed = true;
          respond_error(sink, 500, "server_error", "internal connection-pool limit", false);
          responded = true;
          break;
        }
        action = Action::Retry;
      }
    }

    // Attempt teardown per outcome (§7.3). Every path drop_refs exactly once
    // per add_ref at admit.
    switch (action) {
      case Action::Complete:
        deps_.affinity.drop_ref(session_id);
        break;  // → leave the loop (relay finished, any backend status code)
      case Action::Gone:
        deps_.affinity.drop_ref(session_id);
        break;  // → leave the loop (client_aborted recorded)
      case Action::MidFail:
        // §7.3: failure AFTER head → NO retry, stream terminates. The relay
        // is committed: the client keeps the backend head + every byte
        // relayed so far; the stream simply ENDS (the server's finish()
        // closes it after the handler returns) — a truncated partial stream
        // is the honest outcome, NEVER a generated error body after a head
        // was sent (responded blocks step 9's 502).
        deps_.affinity.drop_ref(session_id);
        responded = true;
        upstream_failed = true;
        out_tokens = sse_events;
        break;  // → leave the loop
      case Action::Retry:
        deps_.affinity.drop_ref(session_id);
        // §7.3: connect/refused/reset/etc. BEFORE head → mark unhealthy
        // IMMEDIATELY (failure-driven, no poll wait), release, exclude, and
        // re-acquire (excluded backends are never candidates, incl. in queues).
        deps_.router.on_health(bid, false, error_name(fwd_err), util::now());
        lease.reset();
        exclude.push_back(bid);
        if (attempt >= max_attempts) {
          out_status = 502;  // all-attempts-exhausted → 502 (§3 test_retry)
          upstream_failed = true;
          break;  // → leave the loop
        }
        retried = true;
        continue;  // fresh acquire; fresh Start
    }
    break;  // action ∈ {Complete, Gone, MidFail} or exhausted Retry
  }

  // ---- step 9: complete ----
  const util::TimePoint t_end = util::now();
  if (!responded && out_status == 502 && upstream_failed) {
    // All attempts failed before any relayable head (§3 test_retry: 502
    // OpenAI-shaped). A committed live relay never reaches this: its head
    // already reached the client (responded).
    respond_error(sink, 502, "server_error",
                  "all backend attempts failed before a response could be relayed", false);
  }
  double tps = backend_tps.value_or(0.0);
  if (tps <= 0.0 && out_tokens > 0) {
    // Fallback: tokens/(dur after first token); the buffered path has no
    // first-token notion → full duration. Zero-window guard.
    const util::TimePoint from =
        (stream && t_first.time_since_epoch().count() != 0) ? t_first : t_start;
    const double secs = std::chrono::duration<double>(t_end - from).count();
    if (secs > 1e-9) tps = static_cast<double>(out_tokens) / secs;
  }
  if (admitted_any) {
    // Done ONCE (Start was per-attempt; retried flag per §7.3 event shape).
    // 499 = client hung up before ANYTHING was relayed to it (the backend
    // status may have been received upstream, but the client never saw it).
    const int done_status = client_aborted ? 499 : out_status;
    perf_k_end = active_on(done_backend);  // C7c: BEFORE lease release
    bus.emit(status::EvRequestDone{session_id, done_backend, done_status,
                                   ms_between(t_start, t_head), ms_between(t_start, t_end),
                                   out_tokens, tps, client_aborted, upstream_failed, retried,
                                   perf_prompt_n, perf_prompt_ms, perf_cache_n,
                                   perf_k_admit, perf_k_end});
  }
  lease.reset();  // lease released (dtor) BEFORE touch, per §2 step 9 order
  deps_.affinity.touch(session_id, util::now());  // last_seen refreshed on finish
}

}  // namespace llmp::proxy
