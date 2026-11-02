# Module — http (poll variant) — REPLACEMENT SPEC

Depends on: `util`. Consumed by proxy, llamacpp, mockllama. This file
**replaces** [../../llmp/modules/http.md](../../llmp/modules/http.md) for this
variant (`[oh §n]` below = a section of that superseded threaded http spec;
`[orig §n]` = [../../llmp/llmp-spec.md](../../llmp/llmp-spec.md)). Scope: hand-written BSD-sockets wrapper (macOS + Linux), the
**Reactor**, an event-driven HTTP/1.1 **server** and **client** (pooled), the
chunked codec, the SSE observation parser, and the DNS resolver. No TLS
(unchanged). The message/framing/observer sources are the *same files* as the
threaded variant (llmp-spec §17); the transport half is rewritten here.

## 1. Shared pure layer (identical files in both variants)

The byte-shared surface is the **shared-seam manifest** of
[../../llmp/modules/00-infra.md §1.1]; the reactor + server/client SM files
below are the divergence surface.
`<llmp/http/message.hpp>` (`Bytes`, `Method`, `Headers`, `Request`,
`Response`) — **unchanged, verbatim**, including `Headers` case rules.
`<llmp/http/sse.hpp>` `SseObserver` — **unchanged, verbatim** (fed raw
post-chunk-decode bytes; relay copies independently; `done_seen()`). Framing:
the chunked encoder/decoder (extensions `;name=value`, zero terminator,
trailers ignored) and the request/response head parser, lifted from the
threaded variant's internals into `<llmp/http/framing.hpp>` as pure
byte-in/byte-out functions (manifest entry), with unit tests
`test_chunked`/`test_framing` shared byte-for-byte by both variants.
**Every parser/relay state in this file (§3.2 head accumulation, §5.4 head
parse + incremental chunk decode) drives THAT same `framing.hpp` codec —
there is no parallel poll-side implementation of head parsing or the
chunked codec.** All `[orig §8]` limits and the
relay-preservation invariant are enforced **in this layer** where they are
representation rules (hop-by-hop stripping, CL-vs-chunked framing, HEAD body
suppression, HTTP/1.0 CL-or-close) and in the SMs below where they are
protocol behavior.

## 2. Reactor (frozen signatures)

### 2.1 API

```cpp
namespace llmp::http {
using util::TimePoint; using util::Duration;

struct EventHandle { uint32_t slot = 0; uint64_t gen = 0; };    // §3.6
struct TimerHandle { uint32_t slot = 0; uint32_t gen = 0; };    // lazy cancel
enum class Io : uint8_t { None, In, Out, InOut };
enum Ev : unsigned { kIn = 1u, kOut = 2u, kHup = 4u, kErr = 8u };

class Reactor {                       // abstract: FakeReactor shares this API
 public:
  static std::unique_ptr<Reactor> create(util::IoModel,
                                         std::function<void(const std::string&
                                             /*stall detail*/)> stall_alert,
                                         const util::Options&);
  // NOTE: no status::StatusSink here — http must not depend on status
  // ([orig §10] layering); app injects a callback that emits
  // EvAlert{loop_stall} (llmp-spec §16-B2).
  virtual ~Reactor();
  // --- fds: one registration per live fd; EDGE semantics on all backends ---
  virtual EventHandle add(int fd, Io,
      std::function<void(EventHandle, unsigned ev)>) = 0;
  virtual void interest(EventHandle, Io) = 0;   // cheap; see §2.4 toggling
  virtual void drop(EventHandle) = 0;           // unregister only; caller owns
                                                // fd close (after drop)
  // --- timers: monotonic, one-shot, min-heap (§2.5) ---
  virtual TimerHandle add_timer(Duration, std::function<void()>) = 0;
  virtual void cancel_timer(TimerHandle) = 0;
  // --- cross-thread handoff (R1) — NOT async-signal-safe; resolver only ---
  virtual void post(std::function<void()>) = 0;
  // --- lifecycle ---
  virtual void run() = 0;             // returns after stop() + drain
  virtual void stop() = 0;            // thread-safe
  virtual bool on_loop() const = 0;   // LLMP_ON_LOOP substrate
  virtual util::Duration last_iteration() const = 0;  // stall metric
};
}
```

Contract pins: every callback (fd event, timer, posted fn) runs on the loop
thread, must obey the no-block rule (llmp-spec §3.1), and is dispatched
inside the §2.9 exception boundary (no exception escapes `run()`). `drop()`
increments
the slot generation **before** returning; an event/timer/post carrying a stale
handle is silently dropped (counter `stale_dropped++` for debug/tests, §2.7).
`stop()` may be called from any thread; `run()` finishes in-flight ready
callbacks once, fires no new timers except drain-needed ones it is told to
keep (app shutdown machine, app-integration §2), and returns.

### 2.2 Backends and triggering discipline

- **epoll (Linux):** `EPOLLIN|EPOLLET`, `EPOLLOUT|EPOLLET`, `EPOLLRDHUP`;
  **edge-triggered is mandatory** — fewer `epoll_wait` wakeups for chatty
  streams and it eliminates LT re-delivery starvation patterns; the cost is
  the **drain rule (§2.3)** which is enforced by the FakeReactor tests anyway,
  so the ET discipline is exercised on every platform. `EPOLLONESHOT` is NOT
  used (interest toggling is explicit; ONESHOT re-arm races with drop).
- **kqueue (macOS/BSD):** `EVFILT_READ`/`EVFILT_WRITE` with `EV_ADD|EV_CLEAR`
  (edge semantics), `EV_EOF` surfaced as `kHup`. Connect completion uses
  write-readiness + `getsockopt(SO_ERROR)` (portable across macOS/BSD;
  `EVFILT_CONNECT` deliberately not required).
- **poll(2) fallback:** level-triggered, rebuilt fd array each iteration;
  correctness-equivalent because the code is written ET-first (drain rule +
  Out-interest only while a buffer is non-empty, §2.4) — LT then merely
  re-notifies harmlessly. O(nfds) per iteration is fine at our scale
  (default config ≈ ≤ 260 fds; even `--max-clients 2048` ≈ 2.3k fds polls in
  ~µs). Selected by `--io-model poll`; **CI runs every reactor-owning suite
  with it** (00-infra §5) so the fallback never rots.
- **select(): explicitly rejected** — FD_SETSIZE (1024) caps `--max-clients`
  below the original's own fd-budget formula, per-iteration fd_set rebuild is
  strictly worse than poll's, and portability parity means it buys nothing
  (README dec. 2; review gate: do not reopen).

### 2.3 Drain rule (normative for all SMs)

On `kIn`: loop `read()` to `EAGAIN`/`EWOULDBLOCK` or 0 (EOF) or the SM's
quota; on `kOut`: loop `write()`/`writev()` to `EAGAIN` or buffer empty.
Half-packet handling is decoder state, never "wait for another readable"
assumption. `EINTR` retries. `kHup`: attempt one final drain-read (a client
that closes after sending a complete request must still have that request
dispatched), then treat peer as gone.

### 2.4 Interest toggling

`Out` interest is registered **only while a write buffer is non-empty** and
dropped the moment it drains (mandatory: LT would busy-spin otherwise; ET
saves syscalls). In interest on a connection is dropped while its SM has no
capacity to consume (backpressure, §4) and re-added at low water; re-arm
after water-mark resume must re-check for data already buffered in the kernel
(the FakeReactor `edge_miss` check asserts the code does a drain on resume).

### 2.5 Timer facility

Binary **min-heap** of `{deadline, TimerHandle{slot,gen}, fn}`;
`add_timer` O(log n), fire pass pops all `deadline ≤ now` in deadline order
with a single `now` snapshot per iteration; `cancel_timer` marks the slot
dead (generation bump) — heap entries are dropped lazily. **Compaction
bound (P11):** dead entries encountered by a fire pass are swept then;
additionally the tick pass compacts when `heap.size() > 2 × live_count`
(tracked counter), so lazy-cancel accumulation is hard-bounded ≤ 2× live
timers — no unbounded tombstones. Chosen over a
hierarchical timing wheel (README dec. 5): live timers ≈
2×`max_clients` + Σ(slots+2) + backends×3 + misc < 4096 at default scale;
heap wins on memory, code size, and exactness; the wheel is a contained
future swap. The backend wait timeout = `next_deadline − now` (exact),
capped by nothing; with zero timers and zero pending work the loop sleeps
indefinitely in `epoll_wait`/`kevent`/`ppoll` (idle CPU = 0). `Duration`
`-1` (INDEFINITE) is never a timer value — "wait forever" means *no timer
armed*, events alone release the state (matches [orig §7.2] `inf` semantics).

### 2.6 Handoff wake + per-iteration order (normative)

`post()` enqueues under **R1** and wakes the loop: `eventfd` (Linux) or a
self-pipe (macOS/BSD) registered as an internal In fd. Wake fd is never
`close()`d during runtime. **One iteration runs strictly: ① timers — pop all
`deadline ≤ now` in deadline order, FIFO among equal deadlines (§2.5, single
`now` snapshot); ② fd events — in backend return order, after the timer
batch; ③ posted fns — drain exactly the posts enqueued at phase entry
(the count snapshot is the bound; posts made *during* ③ run next iteration).
This order decides the queue-timeout-vs-release tie-break (§16-B4: expire
wins iff its timer fires in ① before the releasing event in ②/③; spec-defined,
pinned by `core.md §6 test_ticket_deadline_order` and `test_timer_heap`).
FakeReactor implements the identical order (§3, 00-infra).

### 2.7 Generation counters — mandatory stale-event defense (§3.6 ref)

Every registration slot has a 64-bit generation. **Rule:** an fd must be
`drop()`ped **before** `close()`, and any code that captures an
`EventHandle`/`TimerHandle`/`OpId` re-validates generation before touching the
object it points at. Loop-owned object tables (connections, ops, timers) are
indexed by slot with generation-checked lookup; slot freelist reuse is
permitted precisely because of the counter. Debug builds additionally assert
that a delivered event's handle equals the slot's current handle (violations
= bug, abort with fd/slot/gen diagnostic). Test:
`test_fd_reuse_stale_event` (§8) forces fd-number reuse with a queued stale
timer and asserts the stale fire is a silent no-op.

### 2.8 Loop-stall detector

The loop times each iteration's callback phase; if the max single-callback
time > `--loop-stall-warn` (default 0.25 s; 0 disables), invoke the
injected `stall_alert` cb (app maps it to `EvAlert{loop_stall, Warn,
"iter 310ms cb=parse_body"}`) rate-limited to one per `--status-interval`
(the emit itself is the throttle, no extra state).
`last_iteration()` exposes the metric. This is the observable companion of
behavioral delta §16-B1 (llmp-spec). **Honest scope (P7):** the detector
times callbacks *after they return* — a single accidentally-blocking
callback freezes the whole loop and its `EvAlert{loop_stall}` is emitted
only **when the freeze thaws**, not during it. Release builds therefore
have no live watchdog for a wedged callback; the only live bound is the
debug-only 5 s in-loop abort (§4.4-C.6). A release-side watchdog thread is
a rejected v1 addition (§14); the limitation is stated, not papered over.

### 2.9 Dispatch exception boundary (normative)

No exception may escape `Reactor::run()`. Every callback dispatch site (fd
event, timer, posted fn) wraps the invocation in `try/catch(...)`:

```cpp
try { cb(...); }
catch (const std::exception& e) { alert("loop_exception", e.what()); }
catch (...)                     { alert("loop_exception", "unknown"); }
// → EvAlert{loop_exception, detail, severity: warn}   (shared enum code,
//   ../../llmp/llmp-spec.md §5.4; poll-only producer — llmp-spec §16-B2)
// → abort the AFFECTED request only: RSM closed through the ticket-cancel
//   path (proxy.md §3.5 + §5.1), sink finished-or-dropped, lease released;
// → the loop CONTINUES (next fd event / timer / post proceeds normally).
```

The alert itself must not throw (fixed-string construction). Threaded
parity: throwing handler → per-connection 500 [../../llmp/modules/http.md §2];
poll achieves the same one-request blast radius at the dispatch site
instead of a thread boundary. Mandatory test `test_loop_exception_boundary`
(§7): throwing fd-event double, throwing timer double, throwing posted-fn
double → one `loop_exception` each, loop survives all three, no fd leak.

## 3. Server connection state machine

### 3.1 API (frozen sketch; replaces threaded `Server`)

```cpp
class Server {
 public:
  class Sink {                       // owned by the conn SM; valid until
   public:                           // finish() or client-gone
    void write_head(int status, const Headers&);      // framing rules EXACTLY
    bool write_chunk(std::span<const std::byte>);     // [oh §2]: CL → raw,
    void finish();                                    // no CL → chunked;
    bool client_gone() const;                         // HEAD → discard body
    size_t buffered() const;                          // write-buf occupancy
    // water-mark signals for the relay owner (proxy):
    void set_watermark_cb(std::function<void(bool high)>);
    void set_hangup_cb(std::function<void()>);        // observer; replaces
  };                                                  // probe_hangup
    // NORMATIVE (R5, proxy.md §3.5): hangup_cb fires EXACTLY ONCE on peer
    // EOF/HUP **and on every llmp-initiated close of this conn** (idle
    // close, write error, exception abort, shutdown force, proxy's own
    // close) — BEFORE the fd is closed. A queued proxy RSM therefore always
    // gets its cancel_ticket through the same single path, whatever killed
    // the conn; "valid until finish() or client-gone" includes llmp-gone.
                                                      // (llmp-spec §16-B8)
  using RequestCtx = ...;  // {Method, path, query, Headers, Bytes body,
                           //  client_addr, http10, head_complete} — built by SM
  using Handler = std::function<void(std::shared_ptr<RequestCtx>, Sink&)>;
  // Handler returns IMMEDIATELY (no blocking); it OWNS the request until it
  // calls Sink::finish() (→ keep-alive or close per rules) or drops the ctx.

  Server(Reactor&, const util::Options&);
  bool listen(std::string_view host, uint16_t port, std::string& err);
  uint16_t port() const;
  void set_limits(size_t max_header_bytes, size_t max_body_bytes,
                  int max_conns, Duration idle_timeout);   // [orig §8] values
  void serve();                     // registers listen fd; returns instantly
  void stop();                      // drop listen fd; no new conns (drain SM)
  int active_conns() const;         // loop-pure read (no lock); gauges push
};
```

### 3.2 States and transitions

`Accepted → HeadReading → (400|414|431|503|Expect100) → BodyReading →
Dispatched → ResponseHeadSent → RelayingClient → Flushing → [KeepAliveReset →
HeadReading | Closed]`. Error/exit from any state → `Closed` (fd drop+close,
generation bump). Pins, all matching [orig §8]/threaded behavior:

- **HeadReading:** accumulate to `\r\n\r\n` in a growable buffer capped at
  32 KiB → 431; URL+query > 8 KiB → 414; malformed request line/headers →
  400 + close. Over `max_conns` at accept → accept, send minimal 503, close
  (same as threaded over-cap). `Expect: 100-continue`: send `100` once
  request line + headers validate **and** a body is expected; validation
  failure answers 4xx directly; mid-body 413 closes after responding
  (RFC 9110 §10.1.1 drain-or-close identical).
  **Accept-error rule (P5):** in the ET accept-drain loop, `EMFILE`/
  `ENOBUFS`/`ECONNABORTED` are NOT loop errors: abort the drain pass,
  keep the listen fd registered (ET won't re-notify until new activity),
  and re-arm a one-shot 50 ms retry timer so a sustained fd shortage
  cannot spin the loop at 100% CPU; `EAGAIN` ends the pass normally.
  Over-cap connections (within budget, over `--max-clients`) still take
  the accept-then-minimal-503 path above.
- **BodyReading:** `Content-Length` or `Transfer-Encoding: chunked`
  (shared decoder); total > `--max-body-bytes` → 413 + close. Every received
  byte re-arms the **idle timer** (`--client-idle-timeout`, default 3600 s;
  bounds silence, not request duration).
- **Dispatched:** handler invoked once. The conn is *owned by the proxy* now;
  inbound In-interest stays registered only to detect EOF/HUP for the sink's
  `hangup_cb` (bytes after dispatch, if any, are ignored — pipelining
  unsupported exactly as the threaded variant: leftover unread bytes at
  response end → close). **IDLE-TIMER SUSPENSION (normative, R4 / [orig
  §7.2/§8]):** the moment dispatch begins, the conn's idle timer is
  CANCELLED and is NOT re-armed until the request completes and the
  keep-alive silence window restarts (Flushing row of proxy.md §3.3 table,
  row 36) — so while the request is queue-waiting, **a queued conn has no
  idle timer at all**; with `--queue-timeout inf` the ONLY releases are the
  hangup event (peer EOF/HUP or any llmp-initiated close, per the §3.1
  own-close rule), shutdown, and ticket-cancel paths (proxy.md §3.5). This
  is the deliberate implementation of the shared queued-idle rule, not a
  drift: a silent queued client is never idle-closed.
- **ResponseHeadSent/RelayingClient:** `Sink` applies [oh §2] framing
  (CL → raw bytes with finish()-time bytes-sent==CL validation; no CL →
  chunked; HTTP/1.0 peer → CL-or-close; HEAD → head only). SSE responses
  flush per `write_chunk` (buffer handed to kernel as soon as it accepts;
  no buffering above kernel beyond the partial-write queue).
- **Flushing:** write buffer non-empty after `finish()`/close decision —
  Out-interest until empty, then keep-alive reset (new SM generation on the
  same fd slot — generation bumped per **request**, see §2.7 rationale) or
  close.
- **`Connection: close`** anywhere → flush then close. Handler never invoked
  twice per request; a handler that neither finishes nor drops by the drain
  deadline is force-closed by the shutdown machine (app-integration §2).

## 4. Backpressure policy (normative)

**Model.** Each connection has two directions, each with one bounded write
buffer (`ConnBuf`): client-conn write buffer (llmp→client) and upstream-conn
write buffer (llmp→backend). Sizes: high water `--relay-buf-high` (default
**1 MiB**), low water `--relay-buf-low` (default **256 KiB**, validate
`0 < low < high`). 1 MiB comfortably exceeds typical kernel socket buffers
(so the mark only trips on a genuinely slow peer, not on normal burst
absorption) and bounds llmp's per-connection relay memory to
`2 × high + 2 × max_read_chunk` (≤ ~2.2 MiB worst case per active relay;
≤ `--max-clients ×` that, bounded; default config ≤ ~280 MiB theoretical,
realistically ~2 MiB per *slow* connection because fast peers never
accumulate).

**Mechanics.**
1. Sink enqueue pushes past high → `watermark_cb(true)` → the relay owner
   (proxy) calls `client.pause_read(op)` (In-interest dropped on the upstream
   fd, §2.4). Buffered upstream bytes stop growing at
   `high + one max read (64 KiB read-granularity)`.
2. Kernel keeps accepting into the client socket buffer; when the client
   finally reads, drain to below low → `watermark_cb(false)` →
   `client.resume_read(op)` (re-add In + mandatory drain-check, §2.4).
3. Hysteresis (high/low, not high/high) prevents pause/resume oscillation
   per byte.
4. **Nothing is ever dropped or failed due to water marks.** Backpressure is
   pure pacing; only timeouts and explicit aborts end a stream (identical
   outcomes to the threaded variant).

**The slow-client chain, traced to a llama.cpp slot.** Slow client → client
write buffer hits high → llmp stops reading the upstream socket → upstream
kernel receive buffer fills → TCP flow control closes the window →
llama.cpp's `write()` of SSE events blocks inside its completion callback →
the slot stays `processing` → llmp's lease for that request stays held →
other agents see the backend full and queue (§7.2 of orig). **Comparison to
the threaded variant:** identical chain, identical outcomes — there, the
worker thread simply blocks inside `Sink::write_chunk` and stops calling
`recv`, producing the same TCP backpressure and the same slot hold. Deltas:
cost is 0 threads instead of 1 parked thread per slow client; the pressure
point is *explicit* (water marks), *tunable* (flags), and *observable* —
via `ConnBuf::buffered()`, the `bp_parked` debug counter, and a rate-limited
poll-only `EvAlert{bp_stall}` (llmp-spec §16-B2/R9) — **never a `/stats`
field** (`bp_pauses` was removed: `/stats` is a shared exact-field golden,
status.md §3); and the lease-holding math is unchanged, so queue depths and
429 behavior under slow clients are identical.

**The slow-backend direction** (client uploads, backend slow to accept the
forwarded body): upstream write buffer high → stop nothing (the client body
is already fully buffered before dispatch, [orig §4.3] step 1–3); llmp keeps
accepting client bytes into the body buffer, which is bounded by
`--max-body-bytes` → 413 path. TCP flow control toward the client is the
natural brake. Same as threaded.

## 5. Client (async, pooled; frozen sketch)

### 5.1 API

```cpp
class Client {                       // one instance per backend (owns pool)
 public:
  struct Config { std::string host; uint16_t port;
                  size_t max_conns; Duration connect_timeout,
                  nonstream_read_timeout, idle_reap;
                  Resolver* resolver; };        // shared, loop-owned cache
  explicit Client(Reactor&, Config);
  struct Head { int status; Headers headers; };
  using OpId = uint64_t;             // generation-tagged internally
  // Streaming POST. Callbacks run on the loop, each at most until on_done.
  // on_head fires once; on_chunk per decoded raw chunk (return false =
  // consumer asks to stop ⇒ treated as cancel); on_done fires exactly once:
  // nullopt = clean completion, else Error.
  OpId post_stream(std::string_view path, const Headers&, Bytes body,
                   std::function<bool(Head)>,
                   std::function<bool(std::span<const std::byte>)>,
                   std::function<void(std::optional<Error>)> on_done);
  OpId post(std::string_view path, const Headers&, Bytes body,   // buffered
            std::function<void(std::variant<Response, Error>)>); // sugar
  // Control-plane ops (llamacpp health/models/slots/erase): DEDICATED
  // NON-POOLED connections; the ENTIRE transaction (connect + head + body)
  // bounded by txn_timeout (← --probe-timeout, default 5 s); never checked
  // out of or returned to the pool; the async analog of the threaded
  // Client::probe/probe_post ([../../llmp/modules/http.md §2]) — same budget,
  // never the 600 s non-stream REQUEST timeout (llamacpp.md §1, [orig §8]).
  OpId post_unpooled(std::string_view path, const Headers&, Bytes body,
                     Duration txn_timeout,
                     std::function<void(std::variant<Response, Error>)>);
  OpId get_unpooled(std::string_view path, const Headers&, Duration txn_timeout,
                    std::function<void(std::variant<Response, Error>)>);
                    // GET twin — the llama.cpp control plane (/health,
                    // /v1/models, /slots) is GET; only /slots erase is POST
                    // (llamacpp.md §1). Same dedicated-conn/txn-budget rules.
  void cancel(OpId);                 // idempotent; closes conn (never pools)
  void pause_read(OpId);  void resume_read(OpId);   // water-mark control
  void reap_idle(TimePoint now);     // loop tick C20
  size_t busy_conns() const;         // loop-pure read
  enum class Error { ConnectRefused, ConnectTimeout, ConnectDns,
                     TlsUnsupported, SendFailed, RecvEof, RecvTimeout,
                     BadResponse, TooManyConns, Cancelled };  // [oh §2] set
};
```

`Cancelled` is poll-only (cancellation is now a first-class outcome, not a
callback-return race); everything else maps identically to [orig §7.3]
handling. `TooManyConns` retains the original's assertion-level meaning
(§5.5).

### 5.2 Connect state machine

`Checkout → (reusable conn? fast path to 5.3) → DnsResolving (§5.6) →
Connecting → WritingRequest → HeadParsing → …`

Non-blocking `connect()`: `EINPROGRESS` → register Out-interest +
`connect timer = --connect-timeout` (**started at DNS-phase entry when the
host needs resolving**, so the original "connect timeout, DNS included"
budget is preserved verbatim). On Out: `getsockopt(SO_ERROR)` — 0 →
proceed; `ECONNREFUSED`/`ENETUNREACH`/etc. → mapped `ConnectRefused`; timer
fire → `ConnectTimeout`. Immediate-success `connect()` (loopback) proceeds
without arming extra state. `EINTR` retry; `EALREADY`/`EISCONN` matrix
covered by `test_connect_matrix`. IPv4-first-else-AAAA multi-A selection and
the 60 s cache are unchanged [orig §8]; the next-A fallback on failure is
attempted **within** the same connect budget (same as threaded `poll` loop).

### 5.3 Request write

Headers (rebuilt by proxy, § proxy.md) + raw body go into the upstream
`ConnBuf`; Out-interest while non-empty (partial-write flush state);
non-streaming `post` arms the 600 s read timer at write completion; a write
error → `SendFailed`.

### 5.4 Response head parse + SSE relay

Head: accumulate to `\r\n\r\n` (32 KiB cap → `BadResponse` + close). Status
line/headers strict-parsed (shared framing code, §1). Then framing decided
from the response head (CL / chunked / connection-close-to-EOF) and the
shared chunk decoder runs incrementally across wakeups; every decoded
user-data span → `on_chunk` (also fed to the proxy's `SseObserver` — relay
never gated by observation, [oh §2 sse note]). Timeouts: stream = none
(liveness via llama.cpp `: ping`, [orig §8]); non-stream = 600 s timer. EOF
mid-message → `RecvEof`; clean end → `on_done(nullopt)`.

**Pool return rules (identical to threaded):** full clean message end +
server not `Connection: close` → pool for reuse; *any* mid-stream failure,
cancel, or close → conn closed, never pooled; `finish`-with-unread-pipelined
bytes → close. SIGPIPE masked (`MSG_NOSIGNAL`/`SO_NOSIGPIPE`).

### 5.5 Pool checkout with Pending state

Pool holds ≤ `max_conns` (`slots + 2` per backend [orig §8]). Checkout:
free conn → immediate; none free but under cap → create new (5.2); at cap →
**Pending queue** (FIFO of `OpId`s) armed with a fixed **10 s**
pool-pending timer (justified fixed, llmp-spec §11: the lease math bounds
relay checkout ≤ `slots` — control-plane probes/erases run via
`get_unpooled`/`post_unpooled` on dedicated conns and NEVER checkout the pool (§5.1,
[orig §8]), so reaching cap means a bug — the timer converts a would-be
silent stall into `TooManyConns` + WARN log, matching the original's
"assertion-level → logged, 500" mapping [orig §7.3]). Canceled ops are
removed from Pending; on release, the head pending op advances
synchronously (generation-checked).

### 5.6 Resolver (DNS)

Loop-owned `Resolver`: cache `{host → addrs, t, in-flight?}` (60 s TTL,
[orig §8]); numeric host (`inet_pton` fast path — no libc NSS, provably
non-blocking) resolves inline; stale/missing named host → job posted to the
resolver thread (coalesced: one in-flight job per host, waiters attached),
request parks in `DnsResolving`. Result arrives via `Reactor::post()`
(C22): success → cache + resume `Connecting`; `EAI_*` → `ConnectDns` with
the gai message into `last_error` (identical error path [orig §8]); queue
full (cap 1024, fixed-justified) → immediate `ConnectDns "resolver
overloaded"`. The resolver thread never touches fds or core state.
Negative caching: 5 s (fixed; keeps a flapping-name reconnect from
hammering the resolver while staying event-faithful — the threaded variant
re-resolves per connect attempt; this IS a behavioral delta, declared as
llmp-spec §16-B9 — outcomes converge via the health SM, staleness ≤ 5 s).

### 5.7 Error mapping

Identical to [orig §7.3]: before-head errors (Refused/Timeout/Dns/
SendFailed/BadResponse, and RecvEof/RecvTimeout-before-head) drive the
retry/exclude + immediate-unhealthy path in proxy.md §4; `Cancelled` maps to
the abort path (no health effect); mid-stream errors terminate the relay.
EOF detection on client conns is event-only (`kHup` + read-0), §2.3 + §3.

## 6. Timer ledger (every timeout is one of these sites; exhaustive)

| Site | Timeout | Flag / fixed | Replaces |
|---|---|---|---|
| Server conn idle | `--client-idle-timeout` (3600 s), re-armed every received byte; **CANCELLED at dispatch, not re-armed while the request is in flight or queue-waiting** (R4, §3.2) | flag | per-worker `poll` timeout |
| Connect (+DNS phase) | `--connect-timeout` (5 s) | flag | `poll(connect)` |
| Pool pending | 10 s | fixed §5.5 | n/a (blocking pool had none) |
| Probe transaction (health / models / slots / erase) | `--probe-timeout` (5 s), ENTIRE transaction connect+head+body, dedicated non-pooled conn (`get_unpooled`/`post_unpooled`) | flag, [orig §8/§9] | threaded probe's blocking read |
| Non-stream upstream read (REQUEST path only) | 600 s | fixed, [orig §8] | `recv` timeout |
| Stream upstream read | **none** | [orig §8] parity — liveness via `: ping` | blocking read |
| Queue ticket expiry | `--queue-timeout` (`inf` = no timer) | flag | condvar `wait_for` slices |
| Maintenance tick | `--tick-interval` (1 s) | flag | ticker thread sleep |
| Health cadence | per backend: `--health-interval` (15 s) when Healthy, `--offline-probe-interval` (60 s) when Unhealthy; startup probe immediate; `0` disables | flags | poller thread loop |
| Models refresh | `health_interval × 4` | [orig llamacpp §3] | poller thread |
| Idle pool reap | `--idle-conn-reap` (120 s), run on tick | flag | ticker thread |
| Erase debounce | ≤ once per `tick_interval` per backend, injected clock | [orig llamacpp §3] | ticker thread |
| Shutdown drain | 30 s | [orig §9] | join timeout semantics |
| Keep-alive per-request watchdog | none (idle timer covers silence) | — | — |
| SSE liveness | none (parity; see above) | — | — |

`EvRequestProgress` throttling (≥1 s/request) is a timestamp compare in the
proxy SM, not a heap timer (no per-token churn).

## 7. Acceptance Tests (BEFORE implementation)

`tests/http/` — pure-layer tests are the **shared originals**, run unmodified:
`test_chunked`, `test_sse_observer`, `test_framing`. New (all reactor
suites run twice: native backend + `--io-model poll`; loopback via
`test::LoopbackPort`; FakeReactor where noted):

- `test_reactor_core`: register/drop/interest toggling on pipe fds; drain-to-
  EAGAIN discipline (write 1 MiB, single edge, one callback reads all);
  Out-interest only-while-non-empty (no busy-spin assertion: iteration count
  bound with idle peer); **iteration order (P8): with a due timer AND a
  ready fd, the timer callback runs first (§2.6), posts last** — asserted on
  every backend incl. FakeReactor.
- `test_loop_exception_boundary` (**mandatory, §2.9**): throwing fd-event
  double, throwing timer double, throwing posted-fn double → exactly one
  `EvAlert{loop_exception}` each (JSONL golden), affected request closed
  via the §3.1/§3.5 path, loop continues (subsequent events on other fds
  still dispatched), no fd leak (ASan). No exception escapes `run()`.
- `test_timer_heap`: ordering at equal deadlines (FIFO insert order); cancel
  before/after fire; INDEFINITE never armed; 10 k timers churn, no leak
  (ASan); fires delivered with single `now` snapshot.
- `test_fd_reuse_stale_event` (**mandatory**): close a conn, force same fd
  number + slot reuse via FakeReactor, fire the stale timer / inject the
  stale fd event → silent no-op, `stale_dropped` incremented, debug assert
  mode stays silent (drop path) — and the *violation* path aborts when
  force-fed in a death-test double.
- `test_post_from_thread` (TSan-listed): resolver-shaped thread posts 10 k
  results; loop drains; stop() with pending posts → dropped cleanly.
- `test_server_basic` (mirrors [oh §4]): GET/POST echo, keep-alive 2 req/1
  conn, `Connection: close`, 100-continue validate-then-100, 431, 413
  (mid-body close), over-cap 503, pipelining bytes → close, malformed → 400,
  HEAD head-only — **same assertions as the threaded suite, rewritten as SM
  drives**; plus EOF-mid-head, EOF-mid-body, HUP-after-full-request (§2.3
  final-drain).
- `test_server_idle_suspended_queued` (**R4**): park a request in `Queued`
  (FakeReactor, backend slots full, `--queue-timeout inf`,
  `--client-idle-timeout` 1 s); advance the virtual clock well past the idle
  bound with a silent client → conn still open, NO idle timer armed for it
  (§3.2 suspension), release the slot → admitted normally; then a genuine
  keep-alive idle period DOES close at the bound (suspension is scoped to
  in-flight/queued, silence after completion still bounded).
- `test_server_stream`: chunked SSE out; per-`write_chunk` flush timing
  (≤ `test::latency(20ms)`); `client_gone` sticky; partial-write flush state
  survived by injecting a socket receive-buffer squeeze (tiny `SO_RCVBUF`
  peer).
- `test_backpressure`: scripted slow client (reads 1 byte/100 ms): assert
  client write buffer plateaus at `high + ≤64 KiB`, upstream In-interest
  observed dropped (`bp_parked` flag set; a rate-limited `EvAlert{bp_stall}`
  on sustained parking — NOT a `/stats` field, R9), upstream mock keeps
  producing until its own socket blocks (mockllama write-stall observable
  via state file), client resumes → stream completes byte-exact, buffer
  oscillates within hysteresis band, and **no CONN/relay timer fired during
  the scripted window** (P10 scoping: the tick timer, health-cadence and
  probe-timeout timers legitimately fire in the same build and are excluded
  from the assertion; the assertion covers idle/connect/queue/read timers
  for the tested connections).
- `test_client_basic` / `test_client_stream` (mirrors [oh §4]): async
  post echo, pool reuse counts, refused → `ConnectRefused`, blackhole →
  `ConnectTimeout` (skip gracefully), `cancel(OpId)` ≤ 1 loop iteration,
  mid-stream server close → `RecvEof` + conn not pooled, pending-queue
  overflow → `TooManyConns`.
- `test_connect_matrix`: per-platform `EINPROGRESS`/`SO_ERROR`/`EALREADY`/
  `EISCONN`/IPv4-preference/blackhole via TEST-NET (sandbox-skip).
- `test_resolver`: numeric fast path never posts a job (asserted via
  FakeReactor post-count); named host coalescing (2 waiters, 1 job); TTL
  expiry re-resolve; `EAI_NONAME` → `ConnectDns` with gai text; queue
  overflow message; connect timer spans DNS+connect (fake clock).
- `test_soak_smoke` (label `slow`, native backend): 100 conns × 1000 small
  requests + 50 streaming conns vs in-process echo; ASan; fd count returns
  to baseline; idle CPU after quiesce ≈ 0 (ppoll/kevent/epoll_wait blocks).

## 8. Agent Brief

You own `src/http/` and `tests/http/` plus `testkit` FakeReactor (co-owned
with 00-infra owner, reactor.hpp is yours). Every fd opened is closed on
every path (`FdGuard`); platform ifdefs confined to `reactor_epoll.cpp` /
`reactor_kqueue.cpp` / `reactor_poll.cpp` + `net_wrappers.cpp`. The drain
rule (§2.3) and generation discipline (§2.7) are the two ways this module
bites you in production — every PR touching an SM gets reviewed against
them. Correctness + timeout robustness over speed; ET is mandatory where
the OS offers it.
