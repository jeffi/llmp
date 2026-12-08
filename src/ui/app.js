// llmp dashboard — plain ES2020, no dependencies, no build step. Embedded into
// the binary at build time and served with CSP script-src 'self', so this file
// is the only script the page runs.
//
// Shape of it:
//   · one document source: GET /stats (full) then GET /stats/stream (SSE) for
//     deltas — snapshot (whole doc), tick (volatile subset), event (one record).
//   · the client owns ALL history: llmp keeps no time series, so the sparklines
//     and graphs are rings built here from successive documents.
//   · ages are computed against the server's clock, not the browser's (see
//     Clock): /stats timestamps are llmp's monotonic uptime seconds.
(function () {
  'use strict';

  // ------------------------------------------------------------ credential --
  // Injected into the page's <meta> by the /ui handler. It is a READ credential:
  // it cannot touch /v1/*, and the server's API key is never sent here, so the
  // page that runs in a browser cannot spend the key that protects inference.
  const tokenMeta = document.querySelector('meta[name="llmp-ui-token"]');
  const TOKEN = tokenMeta ? tokenMeta.content.trim() : '';
  const AUTH = TOKEN ? { Authorization: 'Bearer ' + TOKEN } : {};

  // ------------------------------------------------------------------ dom --
  const $ = (id) => document.getElementById(id);
  const el = (tag, cls, text) => {
    const n = document.createElement(tag);
    if (cls) n.className = cls;
    if (text !== undefined && text !== null) n.textContent = text;
    return n;
  };
  const row = (pairs, tip) => {
    const d = document.createElement('div');
    d.append(el('dt', null, pairs[0]), el('dd', null, pairs[1]));
    if (tip) d.title = tip;
    return d;
  };

  // ------------------------------------------------------------- formatting --
  const NUM = (v, d) => (typeof v === 'number' && isFinite(v) ? v.toFixed(d) : '—');
  function age(s) {
    if (typeof s !== 'number' || !isFinite(s)) return '—';
    if (s < 0) s = 0;
    if (s < 10) return s.toFixed(1) + 's';
    if (s < 100) return Math.round(s) + 's';
    if (s < 5400) return Math.round(s / 60) + 'm';
    if (s < 86400 * 2) return (s / 3600).toFixed(1) + 'h';
    return Math.round(s / 86400) + 'd';
  }
  // A response head arrives in tens of milliseconds, and age() rounds anything
  // under 10 s to one decimal of SECONDS: "0.0s" cannot tell a 40 ms backend from a
  // 400 ms one, which is the entire story a time-to-head figure exists to tell.
  const dur = (v) => (typeof v !== 'number' || !isFinite(v) || v < 0 ? '—'
    : v < 0.001 ? '<1ms' : v < 0.1 ? Math.round(v * 1000) + 'ms' : age(v));
  function bytes(n) {
    if (typeof n !== 'number' || !isFinite(n)) return '—';
    if (n < 1000) return n + 'B';
    if (n < 999950) return (n / 1024).toFixed(n < 10240 ? 1 : 0) + 'k';
    return (n / 1048576).toFixed(1) + 'M';
  }
  const rate = (v) => (typeof v === 'number' && isFinite(v) ? (v >= 100 ? Math.round(v) : v.toFixed(1)) : '—');
  // A COUNT of things (tokens, requests), compact. No unit letter: the label beside
  // it already says what is being counted.
  const kcount = (n) => (typeof n !== 'number' || !isFinite(n) ? '—'
    : n >= 100000000 ? Math.round(n / 1000000) + 'M'
    : n >= 1000000 ? (n / 1000000).toFixed(1) + 'M'
    : n >= 10000 ? (n / 1000).toFixed(1) + 'k' : String(n));
  // Dollars, at the precision the figure deserves: a fleet that has saved 4 cents
  // is not doing "$0.0", and one that has saved $2 300 is not doing "$2341.617".
  const usd = (v) => (typeof v !== 'number' || !isFinite(v) ? '—'
    : v <= 0 ? '$0'
    : v >= 100 ? '$' + Math.round(v).toLocaleString()
    : v >= 1 ? '$' + v.toFixed(2) : v >= 0.001 ? '$' + v.toFixed(3) : '<$0.001');
  const pct = (v) => (typeof v === 'number' && isFinite(v) && v >= 0
    ? Math.round(100 * v) + '%' : '?');
  const status_class = (c) => (c >= 500 ? 'code-5' : c >= 400 ? 'code-4' : 'code-2');

  // ------------------------------------------------------------------ clock --
  // Every timestamp in the document is llmp's steady_clock (seconds since some
  // arbitrary epoch, i.e. uptime). wall_t says what that instant was in Unix
  // time, so the browser can join the two and keep aging rows between frames.
  class Clock {
    constructor() { this.offset = null; }
    sync(doc) {
      if (typeof doc.t === 'number' && typeof doc.wall_t === 'number')
        this.offset = doc.t - doc.wall_t;  // serverClock = wallClock + offset
    }
    now() { return Date.now() / 1000 + (this.offset || 0); }
    ageOf(ts) {
      if (typeof ts !== 'number') return null;
      return Math.max(0, this.now() - ts);
    }
  }
  const clock = new Clock();

  // ------------------------------------------------------------- history --
  // The rings the server deliberately does not keep. `load` samples the fleet
  // totals; each backend keeps its own active-slot history for its sparkline.
  const WINDOW_S = [30, 120, 600, 3600];
  class Ring {
    constructor() { this.pts = []; }
    push(t, v) {
      this.pts.push([t, v]);
      const cutoff = t - WINDOW_S[state.window];
      let drop = 0;
      while (drop < this.pts.length - 1 && this.pts[drop][0] < cutoff) drop++;
      if (drop) this.pts.splice(0, drop);
    }
  }
  const load_ring = new Ring();
  const rate_ring = new Ring();

  const state = {
    doc: null,
    seq: 0,             // last event seq applied → the stream resume cursor
    window: 1,          // index into WINDOW_S
    paused: false,
    events: [],         // rendered event log (client-side cap, newest first)
    backends: new Map(),// name → {ring:[t,active][], lastActive, lastT}
    via: null,          // 'stream' | 'poll'
    lastFrame: 0,       // last byte of stream data seen → the stale watchdog
    stop: null,         // AbortController for the live stream
  };

  // ---------------------------------------------------------------- render --
  function render_header(doc) {
    const b = doc.backends || [];
    const up = b.filter((x) => x.healthy).length;
    const f = doc.fleet || {};
    const totals = $('totals');
    totals.replaceChildren(
      kv_total('in flight', doc.requests_in_flight, doc.requests_in_flight > 0,
        'requests admitted to a backend and still open at this instant — the same ' +
        'count as the in-flight table below\nqueued callers are not in it (they are ' +
        'the next number), and one that has finished is not in it either'),
      kv_total('queued', doc.queue_depth, doc.queue_depth > 0,
        'callers waiting for a slot to free up\nnone are waiting for llmp itself: it ' +
        'is the slot limits and the per-backend queues that build this' +
        (typeof doc.queued_oldest_age_s === 'number' && doc.queued_oldest_age_s > 0
          ? '\nthe oldest has waited ' + age(doc.queued_oldest_age_s)
          : '')),
      kv_total('backends', up + '/' + b.length, up < b.length,
        up + ' of ' + b.length + ' configured backends passing health checks\none ' +
        'that is down still appears below, with how long it has been down'),
      tok_tile(f, b),
      kv_total('load 1 5 15', load_line(f), false,
        'tokens/s averaged over 1, 5 and 15 minutes\n' +
        'a two-second dip never shows up here; a burst that passed stays visible ' +
        'for a while'),
      kv_total('peak tok/s', rate(f.tps_peak), false,
        'the most tokens relayed in any one second since llmp started\n' +
        'counted in whole seconds: a chunk flushed in 10 ms is not 10 000 tok/s'),
      kv_total('clients', doc.clients_active, false,
        'connections open TO llmp right now, kept alive across requests — how many ' +
        'callers are on me\nconnections from llmp out to its backends are not counted ' +
        'here: those are the in-flight slots, already shown per backend'),
      kv_total('bound', doc.bindings, false,
        'session keys currently bound to a backend so their KV cache stays warm\n' +
        'the table below lists them; this count is the whole table, not what is ' +
        'drawn'),
    );
    const m = doc.meta || {};
    const ident = $('identity');
    ident.replaceChildren(
      el('b', null, 'v' + (m.version || '?')),
      el('span', null, (m.build ? ' ' + m.build : '') + (m.tune ? ' tune=' + m.tune : '')),
      el('span', null, ' · ' + (m.listen || '?')),
      el('span', null, ' · up ' + age(m.uptime_s)),
    );
    ident.title = 'this llmp: version, build, the tuning profile in effect, the address ' +
      'it serves (the page, /stats and the OpenAI endpoints share it, separated by path ' +
      'and credential) and how long it has been up\nthe "up" figure is the window every ' +
      'since-start number covers, so a restart is what resets the ledger';
  }
  // The headline tokens/s is the MEASURED window (fleet.tps_15s: the tokens counted
  // over the last 15 complete seconds — src/status/include/llmp/status/aggregate.hpp),
  // because a headline and a graph have to come back to zero when the traffic does.
  // fleet.tps_smooth is the same 15 seconds DECAYED, and it is the figure that kept
  // looking like a stuck meter: an exponential kernel is still at a third of a
  // stopped fleet a tau later and never reaches 0, which is what a load average is
  // for and what this tile is not. Both are on the wire and both are named in the
  // tooltip — the difference between them is "is it busy" versus "has it been busy",
  // and a reader who knows which one they are looking at stops being surprised by a
  // declining tail. tps_now is a SUM OF PER-REQUEST ESTIMATES: 0 for the first
  // seconds of a stream, stepping when a request starts and falling to whatever the
  // survivors say when one finishes, which is the picket fence this tile used to
  // draw; it is demoted to the tooltip rather than hidden, because "what is it doing
  // this instant" is a real and different question, it just makes a bad headline.
  function tok_tile(f, b) {
    const now = typeof f.tps_now === 'number'
      ? f.tps_now : b.reduce((a, x) => a + (x.tps_now || 0), 0);
    const win = typeof f.tps_15s === 'number' ? f.tps_15s
      : (typeof f.tps_smooth === 'number' ? f.tps_smooth : now);
    const d = kv_total('tok/s', rate(win), false);
    d.title = 'tokens/s counted over the last 15 COMPLETE seconds — the figure the ' +
      'rate graph plots\nreaches 0 about 16 s after the fleet goes quiet, and a burst ' +
      'is spread over the window it lands in (300 tokens in one read 20 tok/s)\n' +
      'smoothed over 15 s (the decaying kind): ' +
      rate(typeof f.tps_smooth === 'number' ? f.tps_smooth : win) + ' · ' + rate(now) +
      ' tok/s right now (the sum of per-request estimates)\n1/5/15-minute load ' +
      'averages: ' + load_line(f) + ' · peak second since start ' + rate(f.tps_peak);
    return d;
  }
  // top's load averages, for tokens: the same exponential windows over the same
  // arrivals, so a burst that has already passed stays visible for a while and a
  // dip that lasted two seconds never appears at all. Deliberately the DECAYING
  // kind — that is what a load average is — so they sit beside the measured
  // 15-second figure instead of replacing it: one answers "has this fleet been
  // busy", the other answers "is it busy".
  const load_line = (o) => [o.tps_1m, o.tps_5m, o.tps_15m].map(rate).join(' ');

  // A dollar figure is only as good as the rate behind it, so llmp states the rate in
  // the document (meta.cost) and every figure built from it says which one. Tick
  // frames carry no meta, so the basis from the last full snapshot is kept: the
  // assumption cannot change while the page is open.
  let cost = null;
  // meta.uptime_s from the last full snapshot: tick frames carry no meta, and the
  // ledger's window does not stop existing between snapshots.
  let uptime = null;
  function note_cost(doc) {
    const c = (doc.meta || {}).cost;
    if (c && typeof c.usd_per_m_prompt === 'number') {
      cost = {
        short: '$' + c.usd_per_m_prompt + '/M prompt · $' + c.usd_per_m_completion +
          '/M completion',
        full: c.basis || '',
      };
    }
    return cost || {short: 'a rate this llmp did not state',
                    full: 'a rate this llmp did not state'};
  }
  // The honest asterisk on tokens-in: llama.cpp reports prompt and cache counts in
  // its response timings, and only when it sends timings at all. "$0.04 saved" on a
  // fleet that reported no prompt counts is a coverage gap, not a cheap fleet.
  const coverage = (t) => (t && t.requests > 0 && t.requests_timed < t.requests
    ? '\nprompt tokens reported for ' + t.requests_timed + ' of ' + t.requests +
      ' requests — the rest could not be priced'
    : '');

  function kv_total(label, value, hot, tip) {
    const d = document.createElement('div');
    const dd = el('dd', hot ? 'hot' : null, value === undefined ? '—' : String(value));
    d.append(el('dt', null, label), dd);
    if (tip) d.title = tip;
    return d;
  }

  function render_backends(doc) {
    const host = $('backend-rows');
    const list = doc.backends || [];
    if (!list.length) { host.replaceChildren(el('div', 'empty', 'no backends configured')); return; }
    const now = clock.now();
    const frag = document.createDocumentFragment();
    for (const b of list) {
      let hist = state.backends.get(b.name);
      if (!hist) { hist = { ring: [], lastActive: null, lastT: 0 }; state.backends.set(b.name, hist); }
      if (hist.lastActive !== b.active || now - hist.lastT > 2) {
        hist.ring.push([now, b.active]);
        const cutoff = now - WINDOW_S[state.window];
        while (hist.ring.length > 2 && hist.ring[0][0] < cutoff) hist.ring.shift();
        hist.lastActive = b.active;
        hist.lastT = now;
      }

      const box = el('div', 'backend');
      const head = el('div', 'backend-head');
      head.append(el('span', 'backend-name', b.name),
        el('span', 'backend-state ' + (b.healthy ? 'up' : 'down'), b.healthy ? 'up' : 'DOWN'));
      const metrics = el('span', 'backend-metrics');
      metric(metrics, 'slots', (b.active ?? '—') + '/' + (b.slots ?? '—'),
        (b.active ?? 0) + ' of ' + (b.slots ?? '?') + ' slots busy — one slot is one ' +
        'request this backend runs at once\nmore busy slots than configured means llmp ' +
        'is relaying more than the backend advertised, which the bar draws too');
      if (b.queued) metric(metrics, 'queued', String(b.queued),
        'callers waiting for a slot on THIS backend');
      metric(metrics, 'tok/s', rate(typeof b.tps_15s === 'number'
        ? b.tps_15s : (typeof b.tps_smooth === 'number' ? b.tps_smooth : b.tps_now)),
        'completion tokens/s this backend relayed, counted over the last 15 complete ' +
        'seconds\nzero with a busy slot means a stream that has sent nothing yet, or a ' +
        'one-shot response — those arrive whole at the end');
      // Three windows where there was one number: 1m answers "is it busy", 15m
      // answers "is it busy for a REASON". tok_per_s_ewma stays because it is not a
      // fleet rate at all — it is the speed of ONE request on this backend, and the
      // only figure here that says how fast the hardware decodes.
      metric(metrics, 'load 1 5 15', load_line(b),
        'tokens/s averaged over 1, 5 and 15 minutes, exponential like top\u2019s load ' +
        'averages\na burst that already ended stays visible for a while, and a dip ' +
        'that lasted two seconds never shows up at all');
      metric(metrics, 'peak', rate(b.tps_peak),
        'the most tokens this backend relayed in any one second since llmp started\n' +
        'counted in whole seconds, so a chunk flushed in 10 ms is not 10 000 tok/s');
      metric(metrics, 'per-req', rate(b.tok_per_s_ewma),
        'the decode speed of ONE request at a time here, smoothed over recent ' +
        'completions\nthe only figure on the page that says how fast the hardware ' +
        'generates: a fleet can be low on tok/s and high on per-req when the requests ' +
        'are short');
      if (b.erase_count) metric(metrics, 'erases', String(b.erase_count),
        'KV caches dropped on this backend since start (an explicit erase, or a ' +
        'context filled up)\neach one costs the next request on that slot a full ' +
        're-evaluation of its prompt');
      if (b.oldest_lease_age_s > 1) metric(metrics, 'oldest lease', age(b.oldest_lease_age_s),
        'how long the longest-held slot here has been busy\na queue behind this one is ' +
        'what a stall looks like from outside');
      if (!b.healthy && b.down_since > 1) metric(metrics, 'down', age(b.down_since),
        'unhealthy for this long — nothing is routed here until a health check passes');
      head.append(metrics);
      if (b.warm_holder) {
        const warm = el('span', 'backend-url', 'warm ' + b.warm_holder);
        warm.title = 'the session whose KV is resident on this backend right now — the ' +
          'reason a bind is worth keeping';
        head.append(warm);
      }
      if (b.last_error) {
        const err = el('span', 'backend-err', b.last_error);
        err.title = 'the last failure llmp saw from this backend, verbatim from the ' +
          'health poll or the request that hit it';
        head.append(err);
      }
      box.append(head);

      const body = el('div', 'backend-body');
      const bar = el('div', 'slots');
      const n = Math.max(b.slots || 0, b.active || 0);
      for (let i = 0; i < Math.min(n, 96); i++) {
        const cls = !b.healthy ? 'slot down' : i < (b.active || 0) ? 'slot busy' : 'slot';
        bar.append(el('div', cls));
      }
      const spark = document.createElement('canvas');
      spark.className = 'spark';
      spark.width = 240; spark.height = 26;
      draw_spark(spark, hist.ring, b.slots || 1, b.healthy);
      body.append(bar, spark);
      box.append(body);
      // The KV detail (--ui-slots): what each slot is actually HOLDING, which
      // "3/8 busy" cannot say. A polled value, so it carries its age, and it
      // says why when there is nothing to show instead of leaving a blank the
      // operator has to interpret.
      box.append(ledger_line(b.totals, doc));
      box.append(kv_panel(b, doc));
      frag.append(box);
    }
    host.replaceChildren(frag);
  }
  // One backend's since-start ledger. These are COUNTS over completed requests, not
  // estimates: Done is exactly one event per request (pipeline §7.3) and the prompt
  // and cache numbers are the upstream's own. The rates above answer "now"; this line
  // answers "the run", and it is the line worth quoting.
  function ledger_line(t, doc) {
    const host = el('div', 'ledger');
    if (!t || !t.requests) return host;      // nothing has finished yet: say nothing
    const c = note_cost(doc);
    metric(host, 'req', kcount(t.requests));
    metric(host, 'in', kcount(t.tokens_in));
    metric(host, 'out', kcount(t.tokens_out));
    metric(host, 'cache', pct(t.cache_hit));
    metric(host, 'first tok', t.head_avg_s >= 0 ? dur(t.head_avg_s) : '?');
    metric(host, 'peak concur', String(t.peak_active));
    metric(host, 'saved', usd(t.usd_saved));
    host.title = t.requests + ' completed requests since llmp started\n' +
      kcount(t.tokens_in) + ' prompt tokens in, ' + kcount(t.tokens_out) +
      ' completion tokens out\n' + kcount(t.tokens_cached) +
      ' of those prompt tokens came from this backend\'s cache (' +
      pct(t.cache_hit) + ')\nmean time to the response head ' +
      (t.head_avg_s >= 0 ? dur(t.head_avg_s) :
        'unknown (a head inside the same millisecond is not measurable)') + ' · up to ' +
      t.peak_active + ' requests held at once\n' + usd(t.usd_saved) +
      ' at ' + c.full + coverage(t);
    return host;
  }

  // One `label value` pair in a metric strip. `tip` is the hover help: every figure
  // that can be read two ways says what it is a count OF, in the tooltip where it
  // does not compete with the number for width. `warn` marks the pair that means
  // "this may be stale" (a KV read the poller cannot explain) — colour plus the
  // label's own words, never colour alone.
  function metric(host, label, value, tip, warn) {
    const s = document.createElement('span');
    s.append(el('span', null, label + ' '), el('b', warn ? 'stale' : null, value));
    if (tip) s.title = tip;
    if (warn) s.classList.add('stale');
    host.append(s);
  }

  // ---- KV slot detail (--ui-slots) -----------------------------------------
  // A slot's own words: n_cache/n_ctx is how much of someone's context is
  // resident, which is the thing "3/8 busy" cannot say and the thing that makes
  // a warm session worth keeping bound.
  const KV_STATE = {
    processing: 'busy', idle: 'idle', paused: 'paused', active: 'busy',
  };
  // Which number the backend actually gave us for this slot. llama.cpp reports
  // n_cache (the resident KV) on newer builds and nothing at all — only
  // n_prompt_tokens — on the ones whose /slots predates the cache counters.
  // They are close enough to draw in the same bar and different enough to say
  // so: the fill gets its own colour and the tooltip names its source.
  function kv_used(s) {
    if (s.n_cache >= 0) return { n: s.n_cache, src: 'cache' };
    if (s.n_prompt >= 0) return { n: s.n_prompt, src: 'prompt' };
    return { n: -1, src: null };   // neither counter was reported: unknown, not 0
  }
  // One column per slot: id + state, the bar, then the token count. Columns are
  // equal width on purpose — a capacity-scaled strip would make the bars
  // impossible to compare, and the capacity is printed right there.
  function kv_slot(s) {
    const cls = KV_STATE[s.state] || 'unknown';
    const wrap = el('div', 'kvslot ' + cls);
    const head = el('div', 'kv-head');
    head.append(el('span', 'kv-id', '#' + s.id),
      el('span', 'kv-state ' + cls, s.state || 'unknown'));
    wrap.append(head);
    const used = kv_used(s);
    const bar = el('div', 'kv-bar');
    if (s.n_ctx > 0) {
      // Capacity first, then what is resident on top: a slot can be idle and
      // still hold a full context, and that is exactly the difference the panel
      // exists to show.
      bar.append(el('div', 'kv-ctx'));
      if (used.n > 0) {
        const f = el('div', 'kv-' + used.src);
        f.style.width = Math.min(100, 100 * used.n / s.n_ctx) + '%';
        bar.append(f);
      }
    } else {
      bar.append(el('div', 'kv-unknown'));  // the backend said nothing about size
    }
    wrap.append(bar);
    // Tokens, not percent: "38%" of what is the question an operator actually
    // asks, so the capacity sits beside the amount instead of in a tooltip.
    const num = el('div', 'kv-num');
    num.append(el('span', null, used.n >= 0 ? kfmt(used.n) : '?'),
               el('span', 'kv-of', s.n_ctx ? '/' + kfmt(s.n_ctx) : ''));
    wrap.append(num);
    wrap.title = 'slot #' + s.id + ' ' + (s.state || 'state not reported') +
      (used.src === 'cache' ? ' · n_cache ' + used.n :
       used.src === 'prompt' ? ' · n_prompt ' + used.n + ' (this backend reports no n_cache)' :
       ' · no token counts reported') +
      (s.n_ctx ? ' · n_ctx ' + s.n_ctx : '') +
      (s.n_predict > 0 ? ' · n_predict ' + s.n_predict : '') +
      (s.cache_prompt ? ' · prompt cached' : '');
    return wrap;
  }
  function kfmt(n) { return n >= 1000000 ? (n / 1000000).toFixed(1) + 'M'
    : n >= 1000 ? (n / 1000).toFixed(n >= 10000 ? 0 : 1) + 'k' : String(n); }

  function kv_panel(b, doc) {
    const host = el('div', 'kvbox');
    const st = b.slots_state || 'off';
    if (st !== 'ok') {
      // Every non-ok state explains itself in the operator's terms, because the
      // three reasons for an empty panel are unrelated problems and a blank box
      // cannot tell them apart. A failed read also says how old the last good one
      // was, because that is the difference between "never worked" and "worked
      // until a minute ago" — llmp dates a failed read for exactly this.
      const why = st === 'off' ? 'KV polling off (--no-ui-slots)'
        : st === 'unsupported' ? 'backend has no /slots endpoint'
        : st === 'unavailable' ? 'KV read failed' + (b.slots_note ? ' — ' + b.slots_note : '') +
            (b.slots_age_s >= 0 ? ' (last good read ' + age(b.slots_age_s) + ' ago)' : '')
        : 'waiting for first KV poll';
      const note = el('div', 'kv-none ' + st, why);
      note.title = st === 'off' ? 'this llmp was started with --no-ui-slots, so it ' +
        'never asks a backend what its slots hold\neverything else on the page is ' +
        'unaffected: the busy/idle bar above comes from llmp’s own accounting'
        : st === 'unsupported' ? 'this llama-server answers GET /slots with 501 (or ' +
          'has no such endpoint) — nothing to read, and llmp stops asking'
        : st === 'unavailable' ? 'the read itself failed; the reason is in the line ' +
          'above. A backend that is DOWN usually lands here, because its /slots can ' +
          'only fail too'
        : 'the first poll has not answered yet — this page is not missing anything, ' +
          'it is early';
      host.append(note);
      return host;
    }
    const rows = b.slots_detail || [];
    if (!rows.length) { host.append(el('div', 'kv-none', 'backend reports no slots')); return host; }
    const strip = el('div', 'kv-strip');
    for (const s of rows) strip.append(kv_slot(s));
    host.append(strip);
    const foot = el('div', 'kv-foot');
    host.title = 'what each slot of this backend is HOLDING, read from its own ' +
      'GET /slots — the busy/idle bar above says how many slots are working, this ' +
      'says how much context is resident in them\nan idle slot with a full bar is a ' +
      'warm session worth keeping bound; an empty one has to re-evaluate the prompt';
    // Sum the number each bar actually drew. With no counter reported at all the
    // footer has to say so: "cache 0 tok" above a strip of empty bars reads as
    // "nothing resident", which is a different claim from "not reported". And
    // when the total came from prompt counters rather than cache counters, the
    // label says resident — the word the number supports.
    const useds = rows.map(kv_used);
    const anyKnown = useds.some((u) => u.n > 0);
    const allCache = rows.every((r) => r.n_cache >= 0);
    const held = useds.reduce((a, u) => a + Math.max(u.n, 0), 0);
    const cap = rows.reduce((a, r) => a + (r.n_ctx || 0), 0);
    // Three different claims the total can be, spelled out instead of nested: the
    // reader needs to know whether a small number is "cold fleet" or "this backend
    // does not report the counter".
    let heldTip;
    if (!anyKnown) {
      heldTip = 'this backend reports neither n_cache nor n_prompt per slot, so ' +
        'occupancy is unknown — which is not the same claim as 0 tokens';
    } else if (allCache) {
      heldTip = 'tokens sitting in this backend’s KV cache across all its slots (its ' +
        'own n_cache counters)\nthis is what a request would have to re-evaluate if the ' +
        'cache were dropped — a different figure from the cache_hit in the ledger, which ' +
        'is a ratio over completed requests';
    } else {
      heldTip = 'tokens this backend says are in use across its slots, from its per-slot ' +
        'prompt counters — it reports no n_cache, which is why the label says resident ' +
        'and the bars are hatched instead of coloured';
    }
    metric(foot, anyKnown ? (allCache ? 'cache' : 'resident') : 'cache',
           anyKnown ? kfmt(held) + ' tok' : 'unknown', heldTip);
    if (cap) metric(foot, 'of', kfmt(cap) + ' tok',
      'the sum of every slot’s context window: the most this backend could hold at ' +
      'once');
    // A polled value's age is a fact about llmp's POLLER, not about the fleet. One
    // pass reads every backend, so the ages agree to a tenth while everything is
    // healthy, and the pass happens every --ui-slots-interval — an age the cadence
    // explains is the poller breathing, which the connection pill in the header
    // already says louder. So no label in the steady state, and a dated warning
    // when the cadence cannot explain it: the common reason is that this backend
    // stopped being polled (a DOWN one is skipped, its /slots can only fail) and the
    // strip above is then a memory of the last good read, not the current state.
    const cadence = ((doc || {}).meta || {}).ui_slots_interval_s || 0;
    if (cadence > 0 && b.slots_age_s > 2 * cadence) {
      metric(foot, 'read', age(b.slots_age_s) + ' ago',
        'these rows came from a /slots read ' + age(b.slots_age_s) + ' ago, while llmp ' +
        're-reads every ' + age(cadence) + ' (--ui-slots-interval)\nmore than two ' +
        'passes stale: usually this backend went DOWN or its /slots started failing, ' +
        'so what is drawn is the LAST GOOD READ and not what the slots hold now', true);
    }
    host.append(foot);
    return host;
  }

  function render_live(doc) {
    const body = $('live-table').tBodies[0];
    const list = doc.live || [];
    $('live-count').textContent = list.length ? list.length + ' request' + (list.length === 1 ? '' : 's') : 'idle';
    if (!list.length) { body.replaceChildren(rowline(['—', 'nothing in flight'])); return; }
    const frag = document.createDocumentFragment();
    for (const r of list) {
      const a = clock.ageOf(r.t_start);
      const tr = document.createElement('tr');
      tr.append(
        el('td', 'sess', r.session),
        el('td', null, r.backend),
        el('td', 'kind', (r.kind || '?') + (r.stream ? '⚡' : '')),
        el('td', 'age' + (a > 60 ? ' long' : ''), age(a)),
        eltd_num(r.tokens),
        el('td', 'num', ratetps(r, a)),
        eltd_num(bytes(r.req_bytes)),
      );
      frag.append(tr);
    }
    body.replaceChildren(frag);
  }
  function ratetps(r, a) {
    const t = r.est_tps > 0 ? r.est_tps : (a > 0.5 && r.tokens > 0 ? r.tokens / a : 0);
    return rate(t);
  }
  function eltd_num(v) { return el('td', 'num', v === undefined || v === null ? '—' : String(v)); }
  function rowline(cells) {
    const tr = document.createElement('tr');
    for (const c of cells) tr.append(el('td', 'mono-dim', c));
    return tr;
  }

  function render_recent(doc) {
    const body = $('recent-table').tBodies[0];
    const list = doc.recent || [];
    // Rows DRAWN, not rows held: llmp keeps a ring of 256 completed requests and
    // sends them all, and painting 256 rows once a second is work the page does not
    // need. The panel scrolls, so the cap is a screen and a half rather than a lie.
    $('recent-n').textContent = String(Math.min(list.length, 40));
    if (!list.length) { body.replaceChildren(rowline(['—', 'nothing completed yet'])); return; }
    const frag = document.createDocumentFragment();
    for (const r of list.slice(0, 40)) {
      const ttft = num(r.t_first_token) && num(r.t_start) ? (r.t_first_token - r.t_start) * 1000 : null;
      const dur = num(r.t_end) && num(r.t_start) ? (r.t_end - r.t_start) * 1000 : null;
      const flags = [r.client_aborted && 'aborted', r.upstream_failed && 'upstream', r.retried && 'retried']
        .filter(Boolean).map((f) => el('span', 'flag', f));
      const tr = document.createElement('tr');
      const fcell = el('td', null, '');
      if (flags.length) fcell.append(...flags); else fcell.textContent = '—';
      tr.append(
        el('td', 'sess', r.session),
        el('td', null, r.backend),
        el('td', 'age', age(clock.ageOf(r.t_end))),
        el('td', status_class(r.status || 0), String(r.status || '—')),
        eltd_num(r.sse_events),
        el('td', 'num', rate(r.tps)),
        el('td', 'num', ttft === null ? '—' : Math.round(ttft) + 'ms'),
        el('td', 'num', dur === null ? '—' : age(dur / 1000)),
        fcell,
      );
      frag.append(tr);
    }
    body.replaceChildren(frag);
  }
  const num = (v) => typeof v === 'number' && isFinite(v) && v > 0;

  function render_bindings(doc) {
    const body = $('binding-table').tBodies[0];
    const list = doc.bindings_view || [];
    if (!list.length) { body.replaceChildren(rowline(['—', 'no sessions bound'])); return; }
    const frag = document.createDocumentFragment();
    for (const b of list.slice(0, 40)) {
      const tr = document.createElement('tr');
      tr.append(el('td', 'sess', b.session), el('td', null, b.backend),
        eltd_num(b.depth), el('td', 'age', age(clock.ageOf(b.last_seen))));
      frag.append(tr);
    }
    body.replaceChildren(frag);
  }

  // The fleet's since-start ledger: every backend's summed, plus the load figures
  // that only mean something fleet-wide. Everything here is a count over COMPLETED
  // requests and nothing decays — the tokens and the money survive however long the
  // page has been open, and reset only when llmp does.
  function render_since(doc) {
    const f = doc.fleet || {};
    const t = f.totals;
    const c = note_cost(doc);
    const m = doc.meta || {};
    if (typeof m.uptime_s === 'number') uptime = m.uptime_s;
    $('cost-basis').textContent = c.short;
    const kv = $('fleet-kv');
    if (!t) { kv.replaceChildren(row(['aggregate', 'not in this document'])); return; }
    // Short values: this panel's columns are narrow, and an ellipsis would hide the
    // one number the reader came for. What each figure MEANS — its denominator, its
    // coverage, what it would have cost — goes in the tooltip beside it, where it
    // does not compete with the number for width.
    kv.replaceChildren(
      row(['requests', kcount(t.requests)],
        t.requests + ' completed requests since llmp started\nDone is exactly one event per ' +
        'request, so this is a count and not a rate' + coverage(t)),
      row(['prompt tokens', kcount(t.tokens_in)],
        kcount(t.tokens_in) + ' prompt tokens over ' + kcount(t.requests_timed) + ' of ' +
        kcount(t.requests) + ' requests\nthe rest sent no response timings, so they were never ' +
        'counted and never priced'),
      row(['completion tokens', kcount(t.tokens_out)],
        kcount(t.tokens_out) + ' completion tokens relayed, counted from the stream: known for ' +
        'every request, timings or not'),
      row(['cache hit', t.cache_hit >= 0 ? pct(t.cache_hit) : '—'],
        t.cache_hit >= 0
          ? kcount(t.tokens_cached) + ' of ' + kcount(t.tokens_in) + ' prompt tokens came from a ' +
            'backend cache and were not recomputed'
          : 'no backend reported a prompt count yet — unknown, which is not the same as 0%'),
      row(['money saved', usd(t.usd_saved)],
        'what the tokens above would have cost rented at ' + c.full + coverage(t)),
      row(['peak concurrent', String(t.peak_active)],
        t.peak_active + ' requests held at once, at the busiest instant since start\ncounted ' +
        'where concurrency is created, so a burst between two snapshots cannot hide'),
      row(['first token', t.head_avg_s >= 0 ? dur(t.head_avg_s) : '—'],
        t.head_avg_s >= 0
          ? 'mean time to the upstream response head over ' + kcount(t.requests_timed) +
            ' requests\nllmp sees the head and not the first token: this is the same instant ' +
            'the completed table prints as ttft'
          : 'no measurable head time yet: llmp sees the head to the millisecond, and a ' +
            'backend that answers inside the same millisecond as the request arrives is ' +
            'indistinguishable from one that never sent a head — so an instant backend ' +
            'reads unknown here, not 0ms'),
      row(['llmp running', age(uptime)],
        'the window these counts cover — the ledger resets when llmp restarts'),
    );
  }

  function render_meta(doc) {
    const m = doc.meta || {};
    const kv = $('meta-kv');
    kv.replaceChildren(
      row(['schema', String(doc.schema ?? '—')],
        'the version of THIS document’s shape. A reader that only depends on fields it ' +
        'knows survives an additive change, which is all llmp makes'),
      row(['listen', m.listen || '—'],
        'the address and port this llmp serves — the page, /stats and the OpenAI ' +
        'endpoints are the same listener, separated by path and credential'),
      row(['uptime', age(m.uptime_s)],
        'how long this llmp has been running, which is the window every since-start ' +
        'figure covers'),
      row(['tune', m.tune || '—'],
        'the tuning profile in effect (queue limits, admission, timeouts). The ' +
        'observe-only perf model learns from this fleet’s own traffic to place requests'),
      row(['dashboard', m.ui ? 'on' : 'off'],
        'whether this llmp serves this page and the stream at all — off is ' +
        '--no-ui, and the JSON endpoints keep working either way'),
      row(['kv polling', m.ui_slots ? 'on · every ' + age(m.ui_slots_interval_s) : 'off'],
        'how often llmp asks every backend GET /slots for the KV strips\nso a strip is ' +
        'at most this old when the backend answers, and a strip older than twice this ' +
        'is the panel saying it is on its last good read'),
      row(['events', 'seq ' + state.seq],
        'the event cursor this page has applied — the number a reconnect sends back as ' +
        'Last-Event-ID so the stream resumes instead of replaying'),
      row(['capabilities', (doc.capabilities || []).join(' ') || 'read-only'],
        'the MUTATIONS this build accepts, and the reason the list is published: ' +
        'read-only in v0.3, so there is nothing for an admin UI to be cautious about — ' +
        'a future page reads this list instead of guessing what it may post'),
      row(['perf', doc.perf ? perf_summary(doc.perf) : 'not wired'],
        'the tuning model’s own observations (per-concurrency decode speed, prefill ' +
        'speed, cache ratio) — observe-only: it feeds placement decisions, and nothing ' +
        'here is a control'),
    );
  }
  function perf_summary(p) {
    // The perf section is observe-only tuning state (llmp-spec §5.3, modules/
    // perf.md): show whatever headline numbers it carries without assuming a
    // shape beyond "a bunch of numbers per backend".
    const parts = [];
    for (const [k, v] of Object.entries(p)) {
      if (v === null || typeof v === 'object') continue;
      parts.push(k + '=' + (typeof v === 'number' ? NUM(v, 2) : String(v)));
      if (parts.length >= 4) break;
    }
    return parts.join(' ') || 'on';
  }

  // Newest seq the log has been drawn with. The pop belongs to an ARRIVAL, so
  // the render has to know which rows it has already shown: the list is rebuilt
  // on every 1 s tick (each row carries a relative age that must refresh), and
  // an animation that lives on `.events li` replays on all 200 rows once a
  // second — the whole panel pulses with nothing new in it.
  let drawnSeq = 0;

  // Newest-first log, deduped by seq, capped. All three ways an event reaches
  // the page go through here (a single `event` frame, a `snapshot`'s events[],
  // the poll fallback) so they cannot disagree about whether a row appears twice.
  // `incoming` is oldest-first, exactly as the server sends it, and everything
  // in it is newer than the cursor we asked with — which is why the merge is a
  // prepend and not a replace: a snapshot's events[] is what arrived SINCE the
  // cursor, never the whole log. Replacing with it dropped every row older than
  // the last 10 s refresh, so the panel visibly collapsed while idle.
  function merge_events(incoming) {
    // Compare against the newest row we HOLD, never against a cursor advanced
    // inside the loop: doing that meant the first (newest) event of a batch
    // raised the bar and every older event in the same batch was discarded —
    // a whole-ring snapshot on connect rendered as a single row.
    const held = state.events.length ? state.events[0].seq || 0 : 0;
    let newest = state.seq;
    for (const e of incoming) {              // oldest first, as the server sends
      if (!e || typeof e.seq !== 'number') continue;
      if (e.seq > newest) newest = e.seq;
      if (e.seq <= held) continue;           // already drawn (live frame won first)
      state.events.unshift(e);               // ends up newest-first
    }
    state.seq = newest;
    if (state.events.length > 400) state.events.length = 400;
  }

  function render_events() {
    const list = $('event-list');
    $('event-cursor').textContent = String(state.seq);
    if (!state.events.length) {
      list.replaceChildren(el('li', 'ev-body', 'no events since connect'));
      drawnSeq = 0;   // cleared log: the next arrival is new again
      return;
    }
    const frag = document.createDocumentFragment();
    for (const e of state.events.slice(0, 200)) frag.append(event_line(e, (e.seq || 0) > drawnSeq));
    list.replaceChildren(frag);
    const head = state.events[0].seq || 0;
    if (head > drawnSeq) drawnSeq = head;
  }
  function event_line(e, fresh) {
    const sev = e.severity === 'error' || (e.ev === 'backend' && e.healthy === false) || (e.ev === 'done' && e.status >= 500)
      ? 'ev-error' : e.severity === 'warn' || e.ev === 'timeout' || e.ev === 'alert' || e.client_aborted || e.upstream_failed
        ? 'ev-warn' : 'ev-info';
    const li = el('li', sev + (fresh ? ' ev-new' : ''));
    li.append(el('span', 'ev-seq', String(e.seq)), el('span', 'ev-kind', e.ev),
      el('span', 'ev-body', event_text(e)));
    return li;
  }
  function event_text(e) {
    const a = age(clock.ageOf(e.t));
    switch (e.ev) {
      case 'backend': return e.name + (e.healthy ? ' healthy' : ' DOWN' + (e.detail ? ' — ' + e.detail : '')) + ' · ' + a;
      case 'start': return e.session + ' → ' + e.backend + ' ' + e.kind + (e.stream ? ' stream' : '') + ' · ' + bytes(e.req_bytes) + ' · ' + a;
      case 'progress': return e.session + ' ' + e.tokens + ' tok on ' + e.backend + ' · ' + a;
      case 'done': return e.session + ' ' + e.status + ' ' + e.tokens + 'tok ' + rate(e.tps) + 'tok/s ' +
        Math.round(e.dur_ms) + 'ms ttft ' + Math.round(e.ttft_ms) + 'ms' +
        (e.client_aborted ? ' ABORTED' : '') + (e.upstream_failed ? ' UPSTREAM' : '') +
        (e.retried ? ' RETRIED' : '') + ' · ' + a;
      case 'queue': return (e.backend || 'global') + ' queue ' + e.depth + ' · ' + a;
      case 'timeout': return e.session + ' waited ' + Math.round(e.waited_ms) + 'ms on ' + e.backend + ' · ' + a;
      case 'alert': return e.code + ' [' + e.severity + '] ' + e.detail + ' · ' + a;
      case 'bind': return e.session + ' → ' + e.backend + ' (' + e.reason + ') · ' + a;
      case 'evict': return e.session + ' evicted ' + e.backend + ' (' + e.reason + ') · ' + a;
      default: return JSON.stringify(e) + ' · ' + a;
    }
  }

  // ----------------------------------------------------------------- draw --
  // getComputedStyle hands back a custom property WITH its original leading
  // whitespace (" #4aa3ff"), which canvas treats as an invalid colour and an
  // invalid font shorthand — the picture then silently fails to paint instead of
  // erroring. Everything that touches a 2D context reads the palette through
  // this.
  const cssvar = (name) => getComputedStyle(document.body).getPropertyValue(name).trim();
  function draw_spark(canvas, pts, max, healthy) {
    const g = canvas.getContext('2d');
    if (!g || !canvas.clientWidth) return;  // 0 width: nothing to draw into
    const w = canvas.width, h = canvas.height;
    g.clearRect(0, 0, w, h);
    if (pts.length < 2) return;
    const line = cssvar(healthy ? '--busy' : '--err');
    const t1 = pts[0][0], t2 = Math.max(clock.now(), t1 + 1);
    const sx = (t) => ((t - t1) / (t2 - t1)) * w;
    const sy = (v) => h - 1 - (Math.min(v, max) / Math.max(max, 1)) * (h - 3);
    g.beginPath();
    g.moveTo(sx(pts[0][0]), h);
    for (const [t, v] of pts) g.lineTo(sx(t), sy(v));
    g.lineTo(sx(pts[pts.length - 1][0]), h);
    g.closePath();
    g.fillStyle = line + '44';
    g.fill();
    g.beginPath();
    pts.forEach(([t, v], i) => (i ? g.lineTo(sx(t), sy(v)) : g.moveTo(sx(t), sy(v))));
    g.strokeStyle = line;
    g.lineWidth = 1.5;
    g.stroke();
  }

  function draw_graph(canvas, ring, opts) {
    const g = canvas.getContext('2d');
    if (!g || !canvas.clientWidth) return;  // hidden panel: skip the work
    const w = canvas.width, h = canvas.height;
    const dpr = window.devicePixelRatio || 1;
    if (canvas.width !== Math.round(canvas.clientWidth * dpr)) {
      canvas.width = Math.round(canvas.clientWidth * dpr);
      canvas.height = Math.round(110 * dpr);
    }
    const W = canvas.width, H = canvas.height;
    g.clearRect(0, 0, W, H);
    g.strokeStyle = cssvar('--grid');
    g.lineWidth = 1;
    for (let i = 1; i < 4; i++) {  // the dim four-row grid, btop-style
      const y = Math.round((H / 4) * i) + 0.5;
      g.beginPath(); g.moveTo(0, y); g.lineTo(W, y); g.stroke();
    }
    const pts = ring.pts;
    if (pts.length < 2) {
      g.fillStyle = cssvar('--fg-faint');
      g.font = (11 * dpr) + 'px ' + cssvar('--mono');
      g.fillText(opts.label + ' — collecting', 6 * dpr, 14 * dpr);
      $(opts.maxEl).textContent = '';
      return;
    }
    const peak = pts.reduce((a, p) => Math.max(a, p[1]), 0);
    const max = Math.max(peak, opts.floor || 1) * 1.15;
    const t2 = Math.max(clock.now(), pts[0][0] + 1);
    const t1 = t2 - WINDOW_S[state.window];
    const sx = (t) => ((Math.max(t, t1) - t1) / (t2 - t1)) * W;
    const sy = (v) => H - 2 - (Math.min(v, max) / max) * (H - 6);
    g.beginPath();
    g.moveTo(sx(pts[0][0]), H);
    for (const [t, v] of pts) g.lineTo(sx(t), sy(v));
    g.lineTo(sx(pts[pts.length - 1][0]), H);
    g.closePath();
    g.fillStyle = opts.fill;
    g.fill();
    g.beginPath();
    pts.forEach(([t, v], i) => (i ? g.lineTo(sx(t), sy(v)) : g.moveTo(sx(t), sy(v))));
    g.strokeStyle = opts.stroke;
    g.lineWidth = 1.5 * dpr;
    g.stroke();
    g.fillStyle = cssvar('--fg-dim');
    g.font = (11 * dpr) + 'px ' + cssvar('--mono');
    g.fillText(opts.label + ' ' + rate(pts[pts.length - 1][1]), 6 * dpr, 13 * dpr);
    // Two peaks: the busiest thing inside the window shown, and llmp's own high-water
    // mark since start (counted in whole one-second buckets, so a chunk flush cannot
    // invent a rate the backend never held).
    $(opts.maxEl).textContent = 'peak ' + rate(peak) + ' · window ' +
      age(WINDOW_S[state.window]) +
      (typeof opts.since === 'number' ? ' · since start ' + rate(opts.since) : '');
  }

  function draw_all() {
    const busy = cssvar('--busy');
    const ok = cssvar('--ok');
    draw_graph($('graph-active'), load_ring, {
      label: 'in flight', stroke: busy, fill: busy + '33',
      maxEl: 'graph-active-max', floor: 1,
    });
    const f = (state.doc || {}).fleet || {};
    draw_graph($('graph-rate'), rate_ring, {
      label: 'tok/s (last 15 s)', stroke: ok, fill: ok + '33',
      maxEl: 'graph-rate-max', floor: 10,
      since: typeof f.tps_peak === 'number' ? f.tps_peak : null,
    });
  }

  // ---------------------------------------------------------------- merge --
  // A full snapshot replaces the document; a tick replaces only the volatile
  // sections (backends/totals/live), which is exactly the split the server
  // makes between its snapshot and tick frames.
  function apply(doc, kind) {
    clock.sync(doc);
    if (kind === 'snapshot') {
      state.doc = doc;
    } else if (state.doc) {
      const d = state.doc;
      d.t = doc.t; d.wall_t = doc.wall_t;
      d.backends = doc.backends; d.live = doc.live;
      // 'fleet' is the aggregate load + ledger: it moves every second, and the
      // server puts it on tick frames precisely so this list can stay short.
      for (const k of ['bindings', 'queue_depth', 'requests_in_flight', 'clients_active', 'queued_oldest_age_s', 'fleet'])
        d[k] = doc[k];
    } else {
      state.doc = doc;
    }
    sample(state.doc);
    render_all(state.doc);
  }

  function sample(doc) {
    const t = clock.now();
    load_ring.push(t, doc.requests_in_flight || 0);
    // The smoothed fleet rate. Plotting the sum of tps_now is what made this graph a
    // picket fence: those are per-request estimates that are 0 until a stream's
    // second sample and vanish when a stream ends.
    // The measured 15-second window (fleet.tps_15s): counted, so the line follows
    // the traffic and comes back to 0 about 16 s after it stops. The decaying
    // tps_smooth before it would have drawn a fleet that stopped as a long tail —
    // correct for a load average, and the thing this graph kept being asked about.
    // tps_now stays as the last resort for an old llmp on the other end.
    const f = doc.fleet || {};
    rate_ring.push(t, typeof f.tps_15s === 'number' ? f.tps_15s
      : (typeof f.tps_smooth === 'number' ? f.tps_smooth
        : (doc.backends || []).reduce((a, b) => a + (b.tps_now || 0), 0)));
  }

  function render_all(doc) {
    render_header(doc);
    render_backends(doc);
    render_live(doc);
    if (doc.recent) render_recent(doc);
    if (doc.bindings_view) render_bindings(doc);
    if (doc.meta) render_meta(doc);
    render_since(doc);
    render_events();
    if (!document.body.classList.contains('no-graphs')) draw_all();
    const conn = $('conn');
    conn.className = 'conn ' + (state.via === null ? 'stale' : 'live');
    conn.textContent = state.via === 'stream' ? 'stream' : state.via === 'poll' ? 'polling' : 'connecting';
    conn.title = state.paused ? 'paused: this page has stopped repainting, and p starts it ' +
      'again\nthe numbers below are the last document it painted'
      : state.via === 'stream' ? 'live SSE stream: a new document every --ui-interval, ' +
        'and the seq cursor in the events panel resumes after a drop\namber would mean ' +
        'no bytes for a while — the numbers on screen are then the last ones received'
        : state.via === 'poll' ? 'no stream, so this page asks GET /stats every ' +
          'few seconds instead — the same document, a little less fresh'
          : 'waiting for the first GET /stats';
    $('clock').title = 'this browser’s time when the last document was painted\nevery ' +
      'age on the page is measured against llmp’s own clock instead, so a browser with ' +
      'a wrong clock still ages rows correctly';
    $('clock').textContent = new Date().toLocaleTimeString();
  }

  // ------------------------------------------------------------------ feed --
  // SSE over fetch rather than EventSource: EventSource cannot send a header,
  // and the read token must not appear in a URL where it would end up in a
  // server log line or browser history. The wire format is still plain SSE, so
  // `curl -N localhost:8108/stats/stream` works unchanged.
  async function stream() {
    const ctrl = new AbortController();
    state.stop = ctrl;
    const headers = Object.assign({ Accept: 'text/event-stream' }, AUTH);
    if (state.seq) headers['Last-Event-ID'] = String(state.seq);
    let res;
    try {
      res = await fetch('/stats/stream', { headers: headers, signal: ctrl.signal, cache: 'no-store' });
    } catch (e) {
      if (!ctrl.signal.aborted) fallback('stream connect failed: ' + e.message);
      return;
    }
    if (!res.ok || !res.body) { fallback('stream ' + res.status); return; }
    state.via = 'stream';
    const reader = res.body.getReader();
    const dec = new TextDecoder();
    let buf = '';
    try {
      for (;;) {
        const r = await reader.read();
        if (r.done) break;
        buf += dec.decode(r.value, { stream: true });
        let cut;
        while ((cut = buf.indexOf('\n\n')) >= 0) {   // frames are \n\n separated
          const frame = buf.slice(0, cut);
          buf = buf.slice(cut + 2);
          handle_frame(frame);
        }
        if (buf.length > 1 << 20) buf = '';          // absurd: resync, never grow
      }
    } catch (e) {
      if (!ctrl.signal.aborted) { fallback('stream ended: ' + e.message); return; }
      return;
    }
    if (!ctrl.signal.aborted) { note('stream closed by server'); reconnect(); }
  }

  function handle_frame(frame) {
    state.lastFrame = Date.now();
    let kind = 'message', id = 0, data = '';
    for (let line of frame.split('\n')) {
      if (line.endsWith('\r')) line = line.slice(0, -1);   // CRLF intermediary
      if (line.startsWith('event:')) kind = line.slice(6).trim();
      else if (line.startsWith('id:')) id = Number(line.slice(3).trim()) || 0;
      else if (line.startsWith('data:')) data += line.slice(5).replace(/^ /, '');
      // ':' lines are the keepalive comments — nothing to do.
    }
    if (!data) return;
    let doc;
    try { doc = JSON.parse(data); } catch (e) { return; }
    if (kind === 'event') {
      // The frame id IS the event's seq — trust it if the payload ever loses the
      // field, so the resume cursor cannot stall and re-deliver the same row.
      if (doc && typeof doc.seq !== 'number') doc.seq = id;
      merge_events(doc ? [doc] : []);
      if (id > state.seq) state.seq = id;
      paint(render_events);
      return;
    }
    if (kind === 'snapshot' && doc.events) {
      // Merge, do not replace (see merge_events). If the ring wrapped while this
      // tab was away the surviving tail is all there is: the rows we already hold
      // plus what survived, with the cursor moving to the newest either way.
      merge_events(doc.events);
    }
    paint(() => apply(doc, kind));
  }

  // A broken drawing must not take the data channel with it. Without this the
  // exception propagates out of the read loop, the stream is torn down, and the
  // page quietly downgrades to 2 s polling with a half-painted screen — the same
  // rule llmp's handlers follow (a throwing handler answers 500 and the
  // connection survives). The cursor is updated BEFORE painting, so a frame lost
  // to a render bug is still acknowledged and its successors resume from it. The
  // message stays in the header until the next frame paints, so a persistent bug
  // is loud rather than silent.
  function paint(what) {
    try {
      what();
    } catch (e) {
      note('render failed: ' + (e && e.message ? e.message : String(e)));
    }
  }

  let timer = null;
  function reconnect(delay) {
    // The stream announced `retry: 1000`; matching it (instead of 0) keeps a
    // server that is restarting from being hammered by the tab.
    if (delay === undefined) delay = 1000;
    clearTimeout(timer);
    if (state.stop) { state.stop.abort(); state.stop = null; }
    timer = setTimeout(() => { if (!state.paused) stream(); }, delay);
  }
  function fallback(why) {
    note(why + ' — falling back to polling');
    state.via = 'poll';
    clearTimeout(timer);
    poll();
  }
  function note(msg) {
    const conn = $('conn');
    conn.className = 'conn stale';
    conn.textContent = msg;
  }

  // Polling is the fallback path: an llmp built with --no-ui has no stream (and
  // the same fetch is what a snapshot on a flaky network degrades to).
  async function poll() {
    clearTimeout(timer);
    if (state.paused) return;
    let doc = null;
    try {
      const res = await fetch('/stats?since=' + state.seq, { headers: AUTH, cache: 'no-store' });
      if (res.ok) doc = await res.json();
      else note('poll ' + res.status);
    } catch (e) { note('poll failed'); }
    if (doc) {
      if (doc.events) merge_events(doc.events);   // same delta semantics as the stream
      state.via = 'poll';
      // Guarded the same way as the stream: an exception here would skip the
      // re-arm below and stop polling forever, leaving a frozen page that still
      // claims to be live.
      paint(() => apply(doc, 'snapshot'));
    }
    timer = setTimeout(poll, 2000);
  }

  // ------------------------------------------------------------- keyboard --
  document.addEventListener('keydown', (e) => {
    if (e.metaKey || e.ctrlKey || e.altKey) return;
    const k = e.key.toLowerCase();
    if (k === 'p') {
      state.paused = !state.paused;
      $('paused').hidden = !state.paused;
      if (state.paused) {
        clearTimeout(timer);
        if (state.stop) state.stop.abort();
        state.stop = null;
        const conn = $('conn'); conn.className = 'conn stale'; conn.textContent = 'paused';
      } else reconnect(0);
    } else if (k === 'g') {
      document.body.classList.toggle('no-graphs');
    } else if (k === 'e') {
      state.events = []; render_events();
    } else if (k === '?') {
      $('help').hidden = !$('help').hidden;
    } else if (k >= '1' && k <= '4') {
      state.window = Number(k) - 1;
      load_ring.pts = []; rate_ring.pts = [];
      for (const v of state.backends.values()) v.ring = [];
      if (state.doc) render_all(state.doc);
    }
  });

  // A hidden tab holding a stream pins one llmp worker for nothing; drop it and
  // re-baseline on return (Last-Event-ID keeps the events, the snapshot the
  // state, so a long absence costs nothing but a frame).
  document.addEventListener('visibilitychange', () => {
    if (document.hidden) {
      clearTimeout(timer);
      if (state.stop) { state.stop.abort(); state.stop = null; }
    } else if (!state.paused) reconnect(0);
  });
  window.addEventListener('resize', () => { if (state.doc) draw_all(); });

  // The honest-stale watchdog. A TCP connection can die quietly (laptop slept,
  // NAT dropped), and then nothing arrives and nothing errors: the frames stop,
  // the numbers freeze, and a monitoring page that keeps looking healthy is
  // worse than one that admits it stopped seeing. The server pings every 5 s, so
  // 15 s of silence means the channel is gone — say so, and rebuild it.
  setInterval(() => {
    if (state.paused || state.via !== 'stream') return;
    if (Date.now() - state.lastFrame < 15000) return;
    note('no data for 15s — reconnecting');
    reconnect(0);
  }, 3000);

  stream();
})();
