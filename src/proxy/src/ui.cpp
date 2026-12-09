// The dashboard lane: the /ui document and its two assets, the read credential
// that keeps the API key out of a browser, and the SSE status stream. Separate
// from pipeline.cpp because the proxy lifecycle has no bearing on it and this
// file has no bearing on routing: the only thing they share is Deps.
#include "ui_internal.hpp"

#include <llmp/proxy/ui_assets.hpp>
#include <llmp/perf/perf.hpp>
#include <llmp/status/view.hpp>
#include <llmp/util/log.hpp>
#include <llmp/util/str.hpp>
#include <llmp/util/time.hpp>

#include <chrono>
#include <cstddef>
#include <span>
#include <string>
#include <thread>

namespace llmp::proxy {
namespace {

namespace http = llmp::http;
namespace json = llmp::json;
namespace status = llmp::status;
namespace util = llmp::util;

constexpr std::string_view kModule = "ui";

std::span<const std::byte> span_of(std::string_view s) {
  return {reinterpret_cast<const std::byte*>(s.data()), s.size()};  // NOLINT
}

void write_body(http::Server::Sink& sink, int status_code, std::string_view type,
                std::string_view body, const http::Headers& extra) {
  http::Headers h = extra;
  h.add("Content-Type", std::string(type));
  h.add("Content-Length", std::to_string(body.size()));
  sink.write_head(status_code, h);
  sink.write_chunk(span_of(body));
}

// The document headers that make a same-origin monitoring page safe to serve
// from a port that also runs inference:
//   · default-deny CSP with 'self' only — nothing is fetched cross-origin, and
//     there is no inline script or style anywhere, so an injected string has no
//     way to execute (which is why the token can be injected at all);
//   · no-store on the document, because it carries the token;
//   · no sniffing, no referrer, no framing (a framed page could be dragged
//     into an origin that can reach this port).
http::Headers document_headers() {
  http::Headers h;
  h.add("Content-Security-Policy",
        "default-src 'none'; script-src 'self'; style-src 'self'; "
        "connect-src 'self'; img-src 'self' data:; base-uri 'none'; "
        "form-action 'none'; frame-ancestors 'none'");
  h.add("X-Content-Type-Options", "nosniff");
  h.add("Referrer-Policy", "no-referrer");
  h.add("Cache-Control", "no-store");
  return h;
}

// Bearer credential extraction, shared by both read-lane checks so a key and a
// token cannot be accepted by one path and missed by the other.
std::string_view bearer(const http::Request& req) {
  const auto hdr = req.headers.get("Authorization");
  if (!hdr.has_value()) return {};
  constexpr std::string_view kBearer = "Bearer ";
  if (hdr->size() <= kBearer.size()) return {};
  if (hdr->compare(0, kBearer.size(), kBearer) != 0) return {};
  return std::string_view(*hdr).substr(kBearer.size());
}

std::string_view query_param(std::string_view query, std::string_view name) {
  for (const std::string_view kv : util::split(query, '&')) {
    const size_t eq = kv.find('=');
    if (eq == std::string_view::npos) continue;
    if (kv.substr(0, eq) == name) return kv.substr(eq + 1);
  }
  return {};
}

// ------------------------------------------------------------ SSE framing --
// SSE's grammar is deliberately tiny (RFC-informed, what EventSource parses):
// "field: value" lines, a blank line ends the frame, a ":" line is a comment.
// Our payloads are single-line JSON, so one data: line per frame — no
// multi-line data continuation, and nothing in a JSON string can produce a
// stray blank line (json::dump escapes control characters).
std::string sse_frame(std::string_view event, uint64_t seq, std::string_view data) {
  std::string out;
  out.reserve(data.size() + 48);
  if (seq != 0) {
    out += "id: ";
    out += std::to_string(seq);
    out += '\n';
  }
  if (!event.empty()) {
    out += "event: ";
    out += event;
    out += '\n';
  }
  out += "data: ";
  out += data;
  out += "\n\n";
  return out;
}

std::string sse_comment(std::string_view text) {
  std::string out = ": ";
  out += text;
  out += "\n\n";
  return out;
}

// A stream is long-lived, so "the client is still there" cannot be trusted
// from the last write's success: a closed laptop lid leaves a socket writable
// for minutes. probe_hangup() is a non-blocking poll of the peer fd, cheap
// enough between frames (it is what the queued-wait cancel path already uses,
// llmp-spec §7.2), and the write-abort predicate covers the case where a write
// is in flight when the server decides to stop.
class StreamConnection {
 public:
  StreamConnection(http::Server::Sink& sink, const std::atomic<bool>& stop,
                   util::Duration max_age, util::TimePoint began)
      : sink_(sink), stop_(stop), max_age_(max_age), began_(began) {
    // The predicate is ONLY "something forces this write to stop now". The age
    // limit deliberately is not part of it: write_all consults the predicate
    // before its first poll, so folding max-age in here refused the farewell
    // frame AND the chunked terminator, which left the peer with a truncated
    // transfer (curl exit 18) instead of a clean close it can reconnect from.
    sink_.set_write_abort([this] { return abort_write(); });
  }

  bool abort_write() const {
    // probe_hangup() belongs in the WRITE predicate, not just between frames:
    // a peer that stops reading (a frozen tab, a laptop that slept) leaves the
    // socket writable until the kernel says otherwise, and without this the
    // worker would sit out the pinned 30 s write budget holding a stream slot.
    // It is a non-blocking poll of the same fd, safe to call between slices.
    return stop_.load(std::memory_order_relaxed) || sink_.client_gone() ||
           sink_.probe_hangup();
  }
  bool over() const { return abort_write() || expired(); }
  bool peer_gone() const { return sink_.client_gone() || sink_.probe_hangup(); }
  bool stopping() const { return stop_.load(std::memory_order_relaxed); }
  bool expired() const {
    return !util::is_indefinite(max_age_) && util::now() - began_ >= max_age_;
  }

  bool write(std::string_view frame) {
    sink_.write_chunk(span_of(frame));
    return !sink_.client_gone();
  }

 private:
  http::Server::Sink& sink_;
  const std::atomic<bool>& stop_;
  util::Duration max_age_;
  util::TimePoint began_;
};

}  // namespace

// ----------------------------------------------------------- StreamSlots ---
namespace ui {

bool StreamSlots::acquire() {
  int live = live_.load(std::memory_order_relaxed);
  while (live < cap_) {
    // CAS rather than fetch_add: the cap is a hard promise about held worker
    // threads, and fetch_add-then-rollback lets a burst briefly exceed it (and
    // each over-shoot is a thread the proxy did not budget for).
    if (live_.compare_exchange_weak(live, live + 1, std::memory_order_acq_rel,
                                    std::memory_order_relaxed))
      return true;
  }
  return false;
}

void StreamSlots::release() { live_.fetch_sub(1, std::memory_order_release); }

// -------------------------------------------------------------- read lane ---
bool read_authorized(const http::Request& req, const util::Options& opts) {
  // An open proxy is an open /stats: with no credential configured there is
  // nothing to compare against, and /stats has been llmp's unauthenticated
  // debugging surface since v0.1 — locking it silently would break the
  // documented `curl localhost:8108/stats` for everyone.
  if (opts.api_keys.empty() && opts.ui_token.empty()) return true;

  const std::string_view presented = bearer(req);
  if (presented.empty()) return false;

  bool ok = false;
  // Both lists compared without short-circuiting: neither a key index nor a
  // token hit should be observable through the response timing.
  for (const auto& key : opts.api_keys)
    ok |= util::constant_time_equal(presented, key);
  if (!opts.ui_token.empty())
    ok |= util::constant_time_equal(presented, opts.ui_token);
  return ok;
}

// ------------------------------------------------------------------ assets --
std::string_view asset_type(std::string_view path) {
  // Exact-match table (see ui_assets.hpp): nothing is resolved against a
  // filesystem, so there is no "../" to argue about.
  if (path == "/ui" || path == "/ui/" || path == "/ui/index.html")
    return "text/html; charset=utf-8";
  if (path == "/ui/app.css") return "text/css; charset=utf-8";
  if (path == "/ui/app.js") return "text/javascript; charset=utf-8";
  return {};
}

void serve_document(const util::Options& opts, http::Server::Sink& sink,
                    std::string_view path) {
  const std::string_view type = asset_type(path);
  if (type.empty()) {
    respond_error(sink, 404, "invalid_request_error",
                  "the dashboard serves /ui, /ui/app.css and /ui/app.js", false);
    return;
  }
  if (type == "text/css; charset=utf-8") {
    write_body(sink, 200, type, app_css(), document_headers());
    return;
  }
  if (type == "text/javascript; charset=utf-8") {
    write_body(sink, 200, type, app_js(), document_headers());
    return;
  }

  // The document: the one asset with a secret in it. Substituting at serve time
  // (rather than embedding a token in the file) is what keeps the token out of
  // anything a proxy, cache or the source tree can see — and with CSP
  // script-src 'self' plus no inline handlers, a token that needs no escaping
  // (argparse pins [A-Za-z0-9_-]) is the only kind that can appear here.
  std::string html = std::string(dashboard_html());
  size_t pos = 0;
  while ((pos = html.find(std::string(token_placeholder), pos)) != std::string::npos) {
    html.replace(pos, token_placeholder.size(), opts.ui_token);
    pos += opts.ui_token.size();
  }
  write_body(sink, 200, type, html, document_headers());
}

}  // namespace ui

// ------------------------------------------------------- stats_document ----
json::Value stats_document(const Pipeline::Deps& deps, const StatsQuery& q,
                           util::TimePoint now, uint64_t* newest_seq) {
  status::StatsRequest sq;
  sq.now = now;
  sq.wall_now = util::wall_clock_epoch_seconds();  // output-side only (§5)
  sq.meta = deps.meta;
  sq.full = q.full;
  // C17 read path unchanged: converged state from snapshot(), the event ring
  // from its own cursor read (status.md §4 keeps the two paths separate).
  if (q.want_events) {
    sq.events = deps.status_model.events_since(q.since);
    if (newest_seq != nullptr)
      for (const auto& ie : sq.events)
        if (ie.seq > *newest_seq) *newest_seq = ie.seq;
  }
  json::Value stats = status::render_stats(deps.status_model.snapshot(now), sq);
  // C7c (modules/perf.md §5): observe-only perf section. The Deps pointer is
  // null unless the app wired a PerfModel ⇒ /stats stays byte-identical to
  // v0.1.1 without it. The stream sends it on snapshots only, like ?view=full.
  if (deps.perf != nullptr && q.full)
    stats["perf"] = deps.perf->snapshot_json(now);
  return stats;
}

// ------------------------------------------------------- serve_stats_stream -
namespace {

// The cadences. Pinned here rather than in Options because they are frame-kind
// properties, not operator knobs: --ui-interval sets the tick, everything else
// follows from what the frame is for.
constexpr util::Duration kSnapshotInterval{10000};  // full document re-baseline
constexpr util::Duration kPingInterval{5000};       // comment: proxy/idle tolerance
constexpr util::Duration kResumeHint{1000};         // retry: the client waits this
constexpr util::Duration kSlice{100};               // stop-latency granularity

void sleep_slice() {
  // Sliced sleep, not one long wait: a stream must notice Ctrl-C in about one
  // slice (the drain window then sees this worker exit instead of force-
  // shutting its socket). Deliberately NOT the self-pipe the ticker uses — a
  // second reader would steal that wakeup.
  std::this_thread::sleep_for(std::chrono::milliseconds(kSlice.count()));
}

}  // namespace

void serve_stats_stream(const Pipeline::Deps& deps, const http::Request& req,
                        http::Server::Sink& sink, ui::StreamSlots& slots) {
  if (!slots.acquire()) {
    // Over cap: 503 + Retry-After, so a browser tab that opens while four
    // others are streaming tries again instead of rendering a dead panel.
    respond_error(sink, 503, "invalid_request_error",
                  "dashboard stream limit reached (--ui-max-streams = " +
                      std::to_string(deps.opts.ui_max_streams) + ")",
                  true);
    return;
  }
  struct Release {
    ui::StreamSlots& s;
    ~Release() { s.release(); }
  } release{slots};

  // Resume cursor: EventSource sends Last-Event-ID on its own; a hand-rolled
  // reader may also say ?since= (and ?since=0 asks for the whole ring).
  uint64_t cursor = 0;
  if (const auto id = req.headers.get("Last-Event-ID")) {
    uint64_t n = 0;
    bool digits = !id->empty();
    for (const char c : *id) {
      if (c < '0' || c > '9') { digits = false; break; }
      n = n * 10 + static_cast<uint64_t>(c - '0');
    }
    if (digits) cursor = n;
  }
  if (cursor == 0) {
    const std::string_view since = query_param(req.query, "since");
    uint64_t n = 0;
    bool digits = !since.empty();
    for (const char c : since) {
      if (c < '0' || c > '9') { digits = false; break; }
      n = n * 10 + static_cast<uint64_t>(c - '0');
    }
    if (digits) cursor = n;
  }

  // A cursor ahead of everything this process has issued cannot be a resume
  // point: seq restarts at 1 when llmp restarts, so this is a browser holding a
  // number from the previous run. Treat it as no cursor at all — otherwise the
  // gap check can never fire and the reader's event log silently freezes.
  if (cursor > deps.status_model.events_newest()) cursor = 0;

  const util::TimePoint began = util::now();
  StreamConnection conn(sink, deps.stop_requested, deps.opts.ui_stream_max_age, began);
  // Debug-level, because the answer to "why is a worker held?" and "why did my
  // tab go stale?" is exactly this pair of lines — and a stream that opens and
  // closes in a loop (a proxy in the middle killing it) is only visible here.
  util::log(util::LogLevel::Debug, kModule,
            "stream open from " + req.client_addr + " (resume seq " +
                std::to_string(cursor) + ", " + std::to_string(slots.active()) +
                " live)");

  http::Headers h;
  h.add("Content-Type", "text/event-stream");
  h.add("Cache-Control", "no-store");
  h.add("X-Accel-Buffering", "no");  // a reverse proxy must not buffer this
  sink.write_head(200, h);           // no Content-Length → chunked (§8 framing)
  if (!conn.write(sse_comment("llmp status stream")) || !conn.write("retry: " +
                  std::to_string(kResumeHint.count()) + "\n\n"))
    return;

  // The ring's own cursor drives every frame below. A first event whose seq
  // skips past cursor+1 means entries were dropped while this reader was away
  // (kEventRingCap, status.md §4): a diff is then untrustworthy, and what the
  // reader needs is a whole-document snapshot, not the surviving tail.
  auto send_snapshot = [&](uint64_t& io_cursor) -> bool {
    StatsQuery q;
    q.full = true;
    q.want_events = true;
    q.since = io_cursor;
    uint64_t newest = io_cursor;  // advanced by the SAME read that built events[]
    const std::string body = json::dump(stats_document(deps, q, util::now(), &newest));
    io_cursor = newest;
    return conn.write(sse_frame("snapshot", newest, body));
  };

  auto send_tick = [&]() -> bool {
    StatsQuery q;
    q.full = false;  // the volatile subset only: envelope, backends, totals, live
    const std::string body = json::dump(stats_document(deps, q, util::now()));
    // No id: a tick carries no event, so it must not move the reader's resume
    // cursor — reconnect after a tick must still re-fetch what it missed.
    return conn.write(sse_frame("tick", 0, body));
  };

  if (!send_snapshot(cursor)) return;
  util::TimePoint last_snapshot = util::now();
  util::TimePoint last_tick = last_snapshot;
  util::TimePoint last_ping = last_snapshot;

  while (!conn.over()) {
    sleep_slice();
    if (conn.over()) break;  // includes "peer is gone" (see abort_write)
    const util::TimePoint now = util::now();

    // 1. events the reader has not seen, oldest first, one frame each: this is
    //    the part that must be immediate (a bind, a queue depth, an alert).
    const auto pending = deps.status_model.events_since(cursor);
    const bool gap = !pending.empty() && cursor != 0 && pending.front().seq > cursor + 1;
    if (gap) {
      if (!send_snapshot(cursor)) return;
      last_tick = now;  // the snapshot already carried the volatile subset
    } else {
      for (const auto& ie : pending) {
        const std::string body =
            json::dump(status::render_event(ie.seq, ie.t, ie.ev));
        if (!conn.write(sse_frame("event", ie.seq, body))) return;
        cursor = ie.seq;
      }

      // 2. the volatile subset on the operator's cadence.
      if (now - last_tick >= deps.opts.ui_interval) {
        last_tick = now;
        if (!send_tick()) return;
      }
    }

    // 3. periodic full re-baseline: bounds how wrong anything a dropped frame
    //    could leave the page, and refreshes the wall-clock pairing the page
    //    uses to age rows between frames.
    if (now - last_snapshot >= kSnapshotInterval) {
      last_snapshot = now;
      if (!send_snapshot(cursor)) return;
      last_tick = now;  // the snapshot already carried the volatile subset
    }

    // 4. keepalive comment, so an idle stream is not reaped by something in
    //    between that only counts bytes.
    if (now - last_ping >= kPingInterval) {
      last_ping = now;
      if (!conn.write(sse_comment("ping"))) return;
    }
  }
  const bool expired = conn.expired();
  const bool gone = conn.peer_gone();
  if (expired && !gone) conn.write(sse_comment("max age — reconnect"));
  sink.finish();
  // The reason matters to whoever is asking "why did my dashboard go stale?":
  // peer gone, the age limit, and a stopping server look identical from the
  // browser and mean three different things here.
  util::log(util::LogLevel::Debug, kModule,
            "stream closed after " +
                std::to_string(std::chrono::duration_cast<std::chrono::milliseconds>(
                                   util::now() - began)
                                   .count()) +
                "ms (" + (gone ? "peer gone" : expired ? "max age" :
                             conn.stopping() ? "stopping" : "ended") + ")");
}

}  // namespace llmp::proxy
