# Module — http

Depends on: `util`. The largest single module; start early. Consumed by proxy,
llamacpp, mockllama.

## 1. Scope

Hand-written: BSD sockets wrapper (macOS + Linux), HTTP/1.1 message types,
a thread-per-connection **server**, a keep-alive pooled **client**, chunked
transfer codec, and an SSE *observation* parser. No TLS anywhere (reject https
URLs at config level in util).

## 2. Public API (frozen signatures)

### `<llmp/http/message.hpp>`
```cpp
namespace llmp::http {
using Bytes = std::vector<std::byte>;
enum class Method { Get, Post, Head, Options, Delete };
std::string_view to_string(Method);

class Headers {                 // preserves insertion + original case; lookup
 public:                          // is case-insensitive
  void add(std::string name, std::string value);
  bool set(std::string_view name, std::string value);   // replaces all
  std::optional<std::string_view> get(std::string_view name) const;
  std::vector<std::pair<std::string,std::string>> all(std::string_view) const;
  bool contains(std::string_view) const;
  void erase(std::string_view);
  const std::vector<std::pair<std::string,std::string>>& vec() const;
};

struct Request  { Method method = Method::Get;
                  std::string path, query;      // split at '?', no decoding applied
                  Headers headers; Bytes body;  // body fully read (capped by server)
                  std::string client_addr; };   // "ip:port" of peer
struct Response { int status = 0; Headers headers; Bytes body; };
}
```

### `<llmp/http/server.hpp>`
```cpp
class Server {
 public:
  // Sink streams a response incrementally on the worker thread.
  // Framing rule (llmp-spec §8 invariant): if the handler's head carries
  // Content-Length, write_chunk writes raw body bytes with NO chunked framing
  // (and finish() validates bytes-sent == CL). If it does not, Sink applies
  // Transfer-Encoding: chunked itself. HTTP/1.0 request peers always get
  // CL-or-close (no chunked). For HEAD requests, write_chunk body bytes are
  // discarded (head only, per RFC).
  class Sink {
   public:
    void write_head(int status, const Headers&);
    void write_chunk(std::span<const std::byte>);  // flushes; false → client gone
    void finish();                                  // end chunked stream / close
    bool client_gone() const;                       // sticky after first write failure
    bool probe_hangup() const;                      // non-blocking poll() of the
  };                                                // client fd (POLLHUP|POLLERR);
                                                    // safe from the worker between
                                                    // writes — feeds queued-wait
                                                    // CancelFn (llmp-spec §7.2)
  // Long-lived responses (the v0.3 status stream) additionally get:
  //   void set_write_abort(std::function<bool()>);  // consulted before every
  // socket write, not merely between poll slices, so a held worker observes
  // server stop or a stalled peer within one slice instead of sitting out the
  // pinned 30 s write budget. An abort marks the client gone (no partial
  // framing is emitted). Unset is the default and changes nothing else.
  using Handler = std::function<void(Request&&, Sink&)>;

  bool listen(std::string_view host, uint16_t port, std::string& err);
  uint16_t port() const;                    // resolved (supports port 0 for tests)
  void serve(const Handler&);               // accept loop on calling thread
  void stop();                              // safe from any thread; wakes accept
  void set_limits(size_t max_header_bytes, size_t max_body_bytes, int max_conns,
                  Duration idle_timeout);   // per llmp-spec §8
  int active_conns() const;                 // worker threads serving requests
                                            // (pulled by StatusModel gauges)
};
```
Behavior: one thread per accepted connection (spawned/joined via a bounded internal
pool, cap `max_conns`; over cap → immediate `503` minimal body). Parses requests
(strict request-line/headers; supports `Content-Length` and `Transfer-Encoding:
chunked` request bodies; pipelining NOT supported — parse one request per
keep-alive iteration, if unread bytes remain after a request close the connection).
`Expect: 100-continue` → send `100` when request-line/headers validate and a body
is expected; validation failures answer 4xx directly (drain-or-close per
llmp-spec §8). Limit responses: header block → 431, URL+query → 414, body → 413.
`Method::Head` is parsed and surfaced; body suppression is the Sink's rule (§2).
HTTP/1.0 peers (no chunked) get CL-or-close responses. Handler throwing → `500` +
log (never crash the process; connection threads wrap handler in try/catch).

### `<llmp/http/client.hpp>`
```cpp
class Client {                  // one instance per backend (owns its pool)
 public:
  struct Config { std::string host; uint16_t port;
                  size_t max_conns; Duration connect_timeout,
                  nonstream_read_timeout, /* REQUEST path only (§8) */
                  probe_timeout,        // ← --probe-timeout, for probe()
                  idle_reap; };
  explicit Client(Config);
  struct Head { int status; Headers headers; };
  // Non-streaming POST: full response buffered.
  std::variant<Response, Error> post(std::string_view path, const Headers&, std::span<const std::byte> body);
  // Control-plane GET (llamacpp health/models/slots/erase, llamacpp §2):
  // DEDICATED connection — bypasses the pool (no L2) — bounds the ENTIRE
  // transaction (connect + head + body) by Config::probe_timeout. Never
  // blocks longer than probe_timeout + one poll slice. Mid-probe failure
  // closes the fd; nothing is pooled. (GET-only surface: all llamacpp
  // control-plane traffic; `action=erase` POSTs ride `probe_post` — same
  // dedicated-connection + probe_timeout rules.)
  std::variant<Response, Error> probe(std::string_view path, const Headers&);
  std::variant<Response, Error> probe_post(std::string_view path,
                                           const Headers&);
    // Streaming POST (amendment #22): the head is delivered via `on_head` AT
  // RECEIPT — before any chunk_cb call — so the caller can write_head before
  // streaming bytes. Then chunk_cb per socket read (raw bytes, unframed
  // chunk-decoded). cancel_flag checked between reads. The return value is
  // the TERMINAL state: Stream{head} on clean end; Error on mid-stream
  // failure — if `on_head` already fired, the caller has the head (relay
  // already started; recovery is by closing the stream, not by return).
  // Rationale: the original frozen signature returned the head only with
  // the call's completion value, contradicting this comment's binding
  // contract ("head delivered when received") and making live relay
  // (proxy.md §2 step 8, §3 <25 ms inter-event) unimplementable.
  using HeadCb = std::function<void(const Head&)>;
  struct Stream { Head head; };
  std::variant<Stream, Error> post_stream(std::string_view path, const Headers&,
      std::span<const std::byte> body, HeadCb on_head,
      std::function<bool(std::span<const std::byte>)> chunk_cb,
      const std::atomic<bool>& cancel_flag);
  void reap_idle(TimePoint now);
  size_t busy_conns() const;
  enum class Error { ConnectRefused, ConnectTimeout, ConnectDns, TlsUnsupported,
                     SendFailed, RecvEof, RecvTimeout, BadResponse, TooManyConns };
};
```
Pool: keep-alive conns per (host,port) up to `max_conns`; checked-out conn marked
busy; response fully consumed (or conn closed). Mid-stream failure always closes
that connection (never returned to pool). Server `Connection: close` → no reuse.
DNS per llmp-spec §8: `getaddrinfo` at connect time (never main thread), 60 s
address cache per backend, IPv4 preferred on multi-A, resolver failure →
`ConnectDns` with the gai message in the error detail.

### `<llmp/http/framing.hpp>` (pure codec — **shared seam**, no sockets)
```cpp
// Byte-span codec shared by Server and Client (and the relay): feed bytes,
// get framing events — NO fd, NO timers, NO allocation policy. Standalone-
// compilable pure header (00-infra shared-seam manifest): the future poll
// variant reuses this file verbatim; the blocking transports around it are
// what diverge.
struct RequestLine { Method method; std::string target; /* path+query split
                      stays in Server */ std::string version; };
std::optional<RequestLine> parse_request_line(std::string_view);
std::optional<std::vector<std::pair<std::string,std::string>>>
                         parse_header_block(std::string_view);   // CRLF-pairs,
                                                      // obs-fold rejected
std::string serialize_request_line(Method, std::string_view target);
std::string serialize_status_line(int status, std::string_view reason);
std::optional<std::pair<int, std::string>>
                         parse_status_line(std::string_view); // response side
                         // (client parses backend heads); shared-seam file —
                         // the poll variant reuses THIS, no parallel parser
std::string serialize_headers(const Headers&);       // canonical CRLF block
class ChunkDecoder {                 // incremental chunked-decode:
  enum class Result { NeedMore, ChunkComplete, Malformed, Terminal };
  Result feed(std::span<const std::byte>, std::span<const std::byte>& out);
  };                                 // extensions parsed+ignored; trailers
                                     // ignored; pinned byte-exact (1 MiB test)
std::string encode_chunk(std::span<const std::byte>);  // single-chunk framing
std::string encode_last_chunk();                       // 0-size terminator
```

### `<llmp/http/sse.hpp>` (observation only)
```cpp
class SseObserver {             // fed raw (post-chunk-decode) bytes
 public:
  void feed(std::span<const std::byte>);   // scans event boundaries; calls callbacks
  using EventCb = std::function<void(std::string_view event_data)>;
  void on_event(EventCb);                   // per completed "data:" event payload
  bool done_seen() const;                   // data: [DONE]
  // NOTE: relay copies raw bytes independently; this never gates forwarding.
};
```

## 3. Behavior Notes

- Server socket: `SO_REUSEADDR`, `TCP_NODELAY`; client socket: same, plus connect
  with timeout (`poll`). Non-blocking-with-timeout loops via `poll()` on both
  platforms (no kqueue/epoll direct — a reactor is out of scope; `poll` per thread
  is fine).
- Chunked decoding (both directions) must handle extensions (`;name=value`),
  zero-length terminators, trailers (ignore).
- Write path: partial writes loop; `SIGPIPE` masked (use `MSG_NOSIGNAL` /
  `SO_NOSIGPIPE`).
- `Sink::write_chunk` on an SSE response must flush every call (no buffering above
  kernel).
- Timeouts (llmp-spec §8): server idle 1 h (between requests only — a worker
  parked in `acquire()` is NOT idle, §7.2/§8 suspension rule); client connect
  5 s; non-stream read 600 s **request path only** — `probe()` transactions
  are bounded end-to-end by `Config::probe_timeout` (default 5 s) instead;
  stream read = none (rely on upstream `--sse-ping-interval`), but honor
  `cancel_flag` ≤ every 100 ms of blocking read (100 ms poll slices).
- Everything must be interruptible by `util::stop_requested()` for shutdown.
- **Locking (llmp-spec §4.4):** `conns_mtx_` (L1) and `pool_mtx_` (L2, per
  backend) are leaves — while held, call nothing outside the module (no core,
  no logging of foreign state, no fd ops). A checked-out fd belongs to exactly
  one thread; connect/read/write/close happen outside L2. `reap_idle()` and
  `busy_conns()` take L2, copy, release. Stop is observed via `poll()` timeouts
  (accept loop ≤ 500 ms slices; stream reads 100 ms slices) plus the stop/cancel
  atomics — no lock is held across any blocking socket call anywhere.

## 4. Acceptance Tests (BEFORE implementation)

`tests/http/` (loopback only, `test::LoopbackPort`):
- `test_server_basic`: GET/POST echo, keep-alive 2 requests 1 conn, `Connection:
  close`, 100-continue, header-too-large → 431, body-too-large → 413, over-cap →
  503, pipelining bytes → conn closed, malformed request line → 400.
- `test_server_stream`: chunked SSE relay — timings (chunk arrives ≤ 20 ms after
  write), `client_gone` after peer close detected mid-stream.
- `test_client_basic`: post echo, pool reuse (conn count), `Connection: close`
  from server, refused conn → ConnectRefused, connect timeout via
  TEST-NET/blackhole addr (skip gracefully in sandboxes).
- `test_client_stream`: streamed body arrives incrementally; cancel_flag stops ≤
  150 ms; mid-stream server close → RecvEof and conn not pooled.
- `test_chunked`: chunked request body in; chunked+trailers response out; chunk
  extensions; 0-size terminator; byte-exactness (1 MiB random).
- `test_framing` (pure, no sockets): `framing.hpp` request-line/header
  parse+serialize goldens (CRLF edge cases, obs-fold rejection, method table)
  and `ChunkDecoder`/`encode_chunk` round-trips incl. byte-span split points;
  header compiles standalone with nothing but `message.hpp` types.
- `test_client_probe`: `probe()` against a server that accepts the conn and
  **never responds** → `RecvTimeout` within `probe_timeout + test::latency`
  slack; against a live echo → 200 body; pool untouched during and after
  (`busy_conns()`/conn count unchanged, no fd leak); repeated probes don't
  accumulate fds.
- `test_sse_observer`: event framing across read-boundary splits, `[DONE]`, CRLF
  variants, comment lines (`: ping` from llama.cpp).
- `test_soak_smoke` (CTEST label `slow`, excluded by default): 100 conns × 1000
  small requests + 50 streaming conns, ASan clean, no fd leaks (check
  `/dev/fd` count or `getrlimit`).

## 5. Agent Brief

You own `src/http/` and `tests/http/`. Sockets discipline: every fd opened is
closed on every path (RAII wrapper `FdGuard`). Both toolchains: Linux needs
`MSG_NOSIGNAL`, macOS `SO_NOSIGPIPE`. Keep platform ifdefs confined to one .cpp.
Performance is secondary to correctness + timeout robustness.
