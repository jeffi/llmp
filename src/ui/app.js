// llmp dashboard — plain ES2020, no dependencies, no build step. Embedded into
// the binary at build time and served with CSP script-src 'self', so this file
// is the only script the page runs.
//
// Shape of it:
//   · one document source: GET /stats (full) then GET /stats/stream (SSE) for
//     deltas — snapshot (whole doc), tick (volatile subset), event (one record).
//   · the client owns ALL history: llmp keeps no time series, so the load
//     graphs are rings built here from successive documents.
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
  const row = (pairs) => {
    const d = document.createElement('div');
    d.append(el('dt', null, pairs[0]), el('dd', null, pairs[1]));
    return d;
  };

  // ------------------------------------------------------------- help docs ---
  // One dialog, opened by each panel's ? icon, holding one of the <template>
  // blocks the page ships with (dashboard.html). Nothing is built per tick and
  // nothing is built on hover: the prose is parsed once with the document,
  // cloned into the dialog when a ? is clicked, and dropped again on close.
  // This replaced native title attributes, which could neither hold a paragraph
  // nor answer faster than the browser's tooltip delay — and whose visible
  // affordance, cursor:help, turned the page into a field of question marks.
  const modal = $('help-modal');
  const modalBody = $('help-body');
  let helpOpener = null;               // the icon that opened it, for focus to return to
  function openHelp(key) {
    const tpl = $('help-' + key);
    if (!tpl) return;
    // cloneNode of inert template content: the only DOM this costs is the one
    // the reader asked for, and closing gives it back.
    modalBody.replaceChildren(tpl.content.cloneNode(true));
    modal.hidden = false;
    helpOpener = document.activeElement;
    $('help-close').focus();
  }
  function closeHelp() {
    modal.hidden = true;
    modalBody.replaceChildren();       // help text exists only while it is shown
    if (helpOpener && helpOpener.isConnected) helpOpener.focus();
    helpOpener = null;
  }
  const helpOpen = () => !modal.hidden;
  // Delegated: one listener covers every icon, because the icons live in the
  // static panel headings and a tick repaint never replaces them.
  document.addEventListener('click', (e) => {
    const btn = e.target.closest ? e.target.closest('.help-btn') : null;
    if (btn && btn.dataset.help) openHelp(btn.dataset.help);
  });
  $('help-close').addEventListener('click', closeHelp);
  // "click anywhere outside": the modal element IS the backdrop, so a mousedown
  // that reaches it without hitting the dialog came from outside it. (Mousedown,
  // not click: a drag that starts on a number and ends on the backdrop should
  // not close what the reader was reaching past.)
  modal.addEventListener('mousedown', (e) => { if (e.target === modal) closeHelp(); });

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
  // The rings the server deliberately does not keep: the two load graphs,
  // both sampling FLEET totals. Nothing keeps a per-backend series — the
  // per-backend curves that used to sit under the slot bars plotted the same
  // instantaneous number against time, and on an idle fleet that is a line
  // that never stops scrolling; see kv_line and the slot bar for what stayed.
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
      kv_total('in flight', doc.requests_in_flight, doc.requests_in_flight > 0),
      kv_total('queued', doc.queue_depth, doc.queue_depth > 0),
      kv_total('backends', up + '/' + b.length, up < b.length),
      tok_tile(f, b),
      kv_total('load 1 5 15', load_line(f), false),
      kv_total('peak tok/s', rate(f.tps_peak), false),
      kv_total('clients', doc.clients_active, false),
      kv_total('bound', doc.bindings, false),
    );
    const m = doc.meta || {};
    const ident = $('identity');
    ident.replaceChildren(
      el('b', null, 'v' + (m.version || '?')),
      el('span', null, (m.build ? ' ' + m.build : '') + (m.tune ? ' tune=' + m.tune : '')),
      el('span', null, ' · ' + (m.listen || '?')),
      el('span', null, ' · up ' + age(m.uptime_s)),
    );
  }
  // The headline tokens/s is the MEASURED window (fleet.tps_15s: the tokens counted
  // over the last 15 complete seconds — src/status/include/llmp/status/aggregate.hpp),
  // because a headline and a graph have to come back to zero when the traffic does.
  // fleet.tps_smooth is the same 15 seconds DECAYED, and it is the figure that kept
  // looking like a stuck meter: an exponential kernel is still at a third of a
  // stopped fleet a tau later and never reaches 0, which is what a load average is
  // for and what this tile is not. Both are on the wire and both are described in
  // the header's ? — the difference between them is "is it busy" versus "has it
  // been busy", and a reader who knows which one they are looking at stops being
  // surprised by a declining tail. tps_now is a SUM OF PER-REQUEST ESTIMATES: 0
  // for the first seconds of a stream, stepping when a request starts and falling
  // to whatever the survivors say when one finishes, which is the picket fence
  // this tile used to draw; the page shows it nowhere, because "what is it doing
  // this instant" is a real question that just makes a bad headline.
  function tok_tile(f, b) {
    const now = typeof f.tps_now === 'number'
      ? f.tps_now : b.reduce((a, x) => a + (x.tps_now || 0), 0);
    const win = typeof f.tps_15s === 'number' ? f.tps_15s
      : (typeof f.tps_smooth === 'number' ? f.tps_smooth : now);
    return kv_total('tok/s', rate(win), false);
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
      // The cache-read rate beside the others: a quote that splits prompts by
      // rate has to SHOW the split, or the hint line undercounts what makes the
      // number. Absent on an older llmp whose quote did not split.
      const cache = typeof c.usd_per_m_cache_read === 'number'
        ? '$' + c.usd_per_m_cache_read + '/M cache read · ' : '';
      cost = {
        short: '$' + c.usd_per_m_prompt + '/M prompt · ' + cache +
          '$' + c.usd_per_m_completion + '/M completion',
        full: c.basis || '',
      };
    }
    return cost || {short: 'a rate this llmp did not state',
                    full: 'a rate this llmp did not state'};
  }
  function kv_total(label, value, hot) {
    const d = document.createElement('div');
    const dd = el('dd', hot ? 'hot' : null, value === undefined ? '—' : String(value));
    d.append(el('dt', null, label), dd);
    return d;
  }

  function render_backends(doc) {
    const host = $('backend-rows');
    const list = doc.backends || [];
    if (!list.length) { host.replaceChildren(el('div', 'empty', 'no backends configured')); return; }
    const frag = document.createDocumentFragment();
    for (const b of list) {
      const box = el('div', 'backend');
      const head = el('div', 'backend-head');
      head.append(el('span', 'backend-name', b.name),
        el('span', 'backend-state ' + (b.healthy ? 'up' : 'down'), b.healthy ? 'up' : 'DOWN'));
      const metrics = el('span', 'backend-metrics');
      metric(metrics, 'slots', (b.active ?? '—') + '/' + (b.slots ?? '—'));
      if (b.queued) metric(metrics, 'queued', String(b.queued));
      metric(metrics, 'tok/s', rate(typeof b.tps_15s === 'number'
        ? b.tps_15s : (typeof b.tps_smooth === 'number' ? b.tps_smooth : b.tps_now)));
      // Three windows where there was one number: 1m answers "is it busy", 15m
      // answers "is it busy for a REASON". tok_per_s_ewma stays because it is not a
      // fleet rate at all — it is the speed of ONE request on this backend, and the
      // only figure here that says how fast the hardware decodes.
      metric(metrics, 'load 1 5 15', load_line(b));
      metric(metrics, 'peak', rate(b.tps_peak));
      metric(metrics, 'per-req', rate(b.tok_per_s_ewma));
      if (b.erase_count) metric(metrics, 'erases', String(b.erase_count));
      if (b.oldest_lease_age_s > 1) metric(metrics, 'oldest lease', age(b.oldest_lease_age_s));
      if (!b.healthy && b.down_since > 1) metric(metrics, 'down', age(b.down_since));
      head.append(metrics);
      if (b.warm_holder) head.append(el('span', 'backend-url', 'warm ' + b.warm_holder));
      if (b.last_error) head.append(el('span', 'backend-err', b.last_error));
      box.append(head);
      // The backend's own identity card (v0.4, GET /props): what it says it IS,
      // in its own words. One quiet line under the head, absent until it has
      // an answer — the steady state is facts, the transitions explain.
      const ident = props_line(b);
      if (ident) box.append(ident);
      // What the backend says it is DOING (v0.4, GET /metrics, opt-in): the
      // identity line's quieter sibling. It is absent in a default build, which
      // is the honest rendering of a poll nobody asked for.
      const says = says_line(b, doc);
      if (says) box.append(says);
      // What the slot poll says about the BACKEND (v0.4): resident KV, warm
      // count, capacity fill, and the event counts two consecutive reads
      // establish. The per-slot columns were retired — on these backends
      // /slots is an event view and solo requests never appear in it
      // (kv_line's comment carries the story).
      const kvl = kv_line(b, doc);
      if (kvl) box.append(kvl);
      // What the TUNER believes about this box (--tune=measured): the fourth
      // quiet line, in llmp's own voice about its own beliefs. Absent below
      // the measured tier — the audit exists only where the tuner does
      // (decision #40's freeze), so a lower tier's card is v0.5.0's exactly.
      const tl = tuner_line(b, doc);
      if (tl) box.append(tl);
      // The slot bar on its own: it counts llmp's leases, one cell per slot,
      // which is the card's whole claim about NOW. A curve under it would plot
      // the same sample against time — and a curve that is flat because
      // nothing is happening is still a line that MOVES leftward, so the eye
      // reads traffic where there is none. History that earns its space is in
      // the load panel, where the y-axis has units.
      const body = el('div', 'backend-body');
      const bar = el('div', 'slots');
      const n = Math.max(b.slots || 0, b.active || 0);
      for (let i = 0; i < Math.min(n, 96); i++) {
        const cls = !b.healthy ? 'slot down' : i < (b.active || 0) ? 'slot busy' : 'slot';
        bar.append(el('div', cls));
      }
      body.append(bar);
      box.append(body);
      box.append(ledger_line(b.totals));
      frag.append(box);
    }
    host.replaceChildren(frag);
  }
  // One backend's since-start ledger. These are COUNTS over completed requests, not
  // estimates: Done is exactly one event per request (pipeline §7.3) and the prompt
  // and cache numbers are the upstream's own. The rates above answer "now"; this line
  // answers "the run", and it is the line worth quoting.
  function ledger_line(t) {
    const host = el('div', 'ledger');
    if (!t || !t.requests) return host;      // nothing has finished yet: say nothing
    metric(host, 'req', kcount(t.requests));
    metric(host, 'in', kcount(t.tokens_in));
    metric(host, 'out', kcount(t.tokens_out));
    metric(host, 'cache', pct(t.cache_hit));
    metric(host, 'first tok', t.head_avg_s >= 0 ? dur(t.head_avg_s) : '?');
    metric(host, 'peak concur', String(t.peak_active));
    metric(host, 'priced', usd(t.usd_priced));
    return host;
  }

  // ---- backend identity (/props, v0.4) ---------------------------------------
  // What the backend says it IS: build, served model, and the slots the PROCESS
  // started with. Everything else on this page counts against the CONFIG
  // (`slots=N` is the busy-bar denominator, the router's capacity, the bar
  // count); this line is the only place the process's own number appears, so
  // it is where a config that drifted from the running fleet surfaces —
  // printed with BOTH numbers and deliberately unhighlighted: the drift is
  // information, not an alarm, because capping concurrency below the
  // process's slots is a legitimate choice. Only the backend knows how many
  // slots it made and only the config knows what llmp assumed.
  function props_line(b) {
    const st = b.props_state || 'pending';
    const p = b.props;
    const hasFacts = p && (p.build_info || p.model_alias || p.total_slots >= 0 ||
                           p.n_ctx >= 0 || p.vision || p.sleeping);
    const host = el('div', 'props');
    if (st === 'unsupported') {
      // Not a failure: stock llama.cpp has no /props, so identity is simply
      // unknown here, forever. Faint, because it explains an absence.
      host.append('no /props endpoint — identity unknown');
      return host;
    }
    if (!hasFacts) {
      // pending (before the first fetch completes, or while DOWN — the fetch
      // is deferred to the next healthy epoch) or an honest {} answer: nothing
      // has been said yet. An absent fingerprint is temporary, so say nothing.
      if (st === 'unavailable') {
        host.append(el('span', 'props-warn', 'identity read failed' +
          (b.props_note ? ' — ' + b.props_note : '')));
        return host;
      }
      return null;
    }
    const parts = [];
    if (p.build_info) parts.push(p.build_info);
    if (p.model_alias) parts.push(p.model_alias);
    if (p.total_slots >= 0) parts.push(p.total_slots + (p.total_slots === 1 ? ' slot' : ' slots'));
    if (p.n_ctx > 0) parts.push(kfmt(p.n_ctx) + ' ctx');
    if (p.vision) parts.push('vision');
    if (p.sleeping) parts.push('sleeping');
    host.append(parts.join(' · '));
    // The disagreement, in both sources' words, printed and QUIET: capping
    // the concurrency below the process's slot count is often DELIBERATE —
    // compute scales badly under concurrency, while the backend's extra slots
    // keep earning their keep as cache for interleaved requests (measured on
    // the live fleet, 2026-12-09). So the drift is information, not an alarm:
    // same faint tone as the identity itself, and the console keeps the
    // once-per-disagreement event for anyone who wants the machine record.
    const cfg = b.slots || 0;
    if (p.total_slots >= 0 && cfg > 0 && p.total_slots !== cfg) {
      host.append(' · config slots=' + cfg + ' · backend ' + p.total_slots);
    }
    // A failed read does not delete the identity — the last good answer stays
    // on screen, dated, which is the difference between "this box lies quietly"
    // and "this box says how much it is a memory".
    if (st === 'unavailable') {
      host.append(' ', el('span', 'props-warn', 'read failed' +
        (b.props_note ? ' — ' + b.props_note : '') +
        (b.props_age_s >= 0 ? ' · last good ' + age(b.props_age_s) + ' ago' : '')));
    }
    return host;
  }

  // ---- backend scoreboard (/metrics, v0.4, --ui-backend-metrics) ----------
  // What the backend says it is DOING, beside the identity line's what it IS —
  // and this one moves, so it is polled (opt-in) rather than fetched once. The
  // line exists for one fact above the others: `live.state` is the backend's
  // word about ITSELF at backend granularity, measured 2026-12-08 answering
  // "generating" on boxes whose entire /slots vocabulary says "idle". A
  // default build has no line here at all — `off` is a decision nobody made,
  // not an absence to explain — which is what the help panel's entry is for.
  function says_line(b, doc) {
    const st = b.metrics_state || 'off';
    if (st === 'off' || st === 'pending') return null;  // not asked / not yet
    const m = b.metrics;
    const hasFacts = !!m && (m.live_state || m.live_queued >= 0 || m.live_running >= 0 ||
      m.live_waiting >= 0 || m.live_admitting >= 0 || m.live_outside_slots >= 0 ||
      m.live_tok_s >= 0 || m.requests >= 0 || m.reused >= 0 || m.conv_parks >= 0);
    const host = el('div', 'props says');
    if (st === 'unsupported') {
      // Two realities say this: no /metrics route at all (stock llama.cpp), and
      // a stock llama.cpp built --metrics answering PROMETHEUS TEXT. The note
      // tells them apart, and neither is a failure — the box simply will never
      // answer in JSON, so llmp stopped asking.
      host.append('no JSON scoreboard' + (b.metrics_note ? ' — ' + b.metrics_note : ''));
      return host;
    }
    if (!hasFacts) {
      if (st === 'unavailable') {
        host.append(el('span', 'props-warn', 'scoreboard read failed' +
          (b.metrics_note ? ' — ' + b.metrics_note : '')));
        return host;
      }
      return null;
    }
    const parts = [];
    if (m.live_state) parts.push('backend ' + m.live_state);
    if (m.live_running > 0) parts.push(m.live_running + ' running');
    if (m.live_queued > 0) parts.push(m.live_queued + ' queued');
    if (m.live_waiting > 0) parts.push(m.live_waiting + ' waiting');
    if (m.live_admitting > 0) parts.push(m.live_admitting + ' admitting');
    if (m.live_outside_slots > 0) parts.push(m.live_outside_slots + ' outside slots');
    if (m.live_tok_s >= 0) parts.push(rate(m.live_tok_s) + ' tok/s (backend)');
    // The box's OWN KV reuse — a different quantity from the `cache` on the
    // ledger line, which is llmp's per-request view of what the upstream said it
    // reused. Both are printed, both keep their source's word, and nothing
    // averages them (the help panel says so in as many words).
    if (m.reused >= 0 && m.prompt_tokens > 0) {
      parts.push('backend reuses ' + (100 * m.reused / m.prompt_tokens).toFixed(1) +
        '% of prompt');
    }
    // The park/restore KV store under the slots: how full the parking lot is
    // against the budget the backend was given, and how often it evicted.
    // GiB, not kfmt's k/M: these are bytes against a MiB budget, and "7199.7M
    // of 8192M" makes the reader do arithmetic.
    const gib = (n) => (n / 1073741824).toFixed(1) + ' GiB';
    if (m.conv_bytes >= 0) {
      parts.push('KV parked ' + gib(m.conv_bytes) +
        (m.conv_budget_mib > 0 ? ' of ' + gib(m.conv_budget_mib * 1048576) : '') +
        (m.conv_evictions > 0 ? ' · ' + m.conv_evictions +
          (m.conv_evictions === 1 ? ' eviction' : ' evictions') : ''));
    }
    host.append(parts.join(' · '));
    // Movement in the conversation cache SINCE THE PREVIOUS READ, riding the
    // level it moves: `KV parked 0.3 GiB of 8 GiB · 4 evictions` is where the
    // parking lot stands, `+2 parks +1 evicts since last read` is what just
    // happened in it. It belongs on THIS line and not the KV line because it
    // is a /metrics quantity: `--no-ui-slots` stops the slot poll, not this
    // one, and the box-level KV-swap news should survive that flag.
    const cd = conv_delta(b, doc);
    if (cd) {
      const bits = [];
      if (cd.dp) bits.push('+' + cd.dp + (cd.dp === 1 ? ' park' : ' parks'));
      if (cd.dr) bits.push('+' + cd.dr + (cd.dr === 1 ? ' restore' : ' restores'));
      if (cd.de) bits.push('+' + cd.de + (cd.de === 1 ? ' evict' : ' evicts'));
      // The interval gets named only when the polling cadence cannot explain
      // it — the same rule as every age on this page. A delta over four
      // minutes of unread scoreboard printed as `+3 evicts` would blame 10
      // seconds for it.
      const cadence = ((doc || {}).meta || {}).ui_backend_metrics_interval_s || 0;
      const words = cd.span > 2 * cadence && cadence > 0
        ? bits.join(' ') + ' in ' + age(cd.span) : bits.join(' ') + ' since last read';
      host.append(' · ', cd.de > 0 ? el('span', 'props-warn', words) : el('span', null, words));
    }
    // The age, but only when the cadence cannot explain it — the KV line's
    // rule, same reason: one poll pass stamps every backend, and an age the
    // interval accounts for describes the poller, not this box.
    const cadence = ((doc || {}).meta || {}).ui_backend_metrics_interval_s || 0;
    if (st === 'unavailable') {
      host.append(' · ', el('span', 'props-warn', 'read failed' +
        (b.metrics_note ? ' — ' + b.metrics_note : '') +
        (b.metrics_age_s >= 0 ? ' · last good ' + age(b.metrics_age_s) + ' ago' : '')));
    } else if (cadence > 0 && b.metrics_age_s > 2 * cadence) {
      host.append(' · ', el('span', 'props-warn',
        'stale read ' + age(b.metrics_age_s) + ' ago'));
    }
    return host;
  }

  // One `label value` pair in a metric strip. `warn` marks the pair that means
  // "this may be stale" — colour plus the label's own words, never colour alone.
  // What a figure counts is the PANEL's ? to say, not this element's: an inline
  // explanation would need a hover target on every number, and the hover layer
  // is the thing this page just retired.
  function metric(host, label, value, warn) {
    const s = document.createElement('span');
    s.append(el('span', null, label + ' '), el('b', warn ? 'stale' : null, value));
    if (warn) s.classList.add('stale');
    host.append(s);
  }

  // ---- KV aggregate line (--ui-slots) ---------------------------------------
  // What the slot poll says about the BACKEND, in one quiet line beside the
  // other two. The per-slot strip that used to live here was retired the same
  // day its endpoint got source-read: on the Strata builds /slots is a
  // wrapper-side EVENT view (the counts move at admission/park/erase, never
  // mid-decode) and a request running alone never occupies a batch slot at
  // all — so the columns spent their height printing "idle" over a zero the
  // engine had never touched (the vendor source read is dated 2026-12-10;
  // its findings note names fleet hosts, so it lives outside this repo).
  // What survives is what the
  // data can actually carry: how much context is resident (the warmth worth
  // not-restarting-for), how many slots hold it, and the two event counts two
  // consecutive reads honestly establish. A curve over the resident total
  // lived at the head of this line for exactly one release: even drawn as a
  // hairline, a flat series still scrolls leftward, so it read as activity in
  // a box doing nothing — and the level it plotted is the first two words of
  // this line. The per-backend activity sparkline next to the slot bar went
  // the same way for the same reason.
  const KV_STATE = {
    processing: 'busy', idle: 'idle', paused: 'paused', active: 'busy',
  };
  // Which number the backend actually gave us for this slot. llama.cpp reports
  // n_cache (the resident KV) on newer builds and nothing at all — only
  // n_prompt_tokens — on the ones whose /slots predates the cache counters.
  // They are different quantities summed the same way, and the line's first
  // word names which one this box reported.
  function kv_used(s) {
    if (s.n_cache >= 0) return { n: s.n_cache, src: 'cache' };
    if (s.n_prompt >= 0) return { n: s.n_prompt, src: 'prompt' };
    return { n: -1, src: null };   // neither counter was reported: unknown, not 0
  }

  // ---- per-slot EVENT counts from consecutive looks (v0.4) ------------------
  // Two consecutive FRESH /slots reads by slot id establish exactly two
  // claims, once the findings doc killed the third ("grew = working" — on this
  // vendor growth means landed-or-retained, never decoding):
  //   parked   — an idle slot's count CHANGED and LANDED warm: the box
  //              retained or refreshed a conversation here (including on a
  //              slot that held nothing, the ordinary park).
  //   released — an idle slot's count fell to ZERO unexplained: someone's KV
  //              died and their next request re-prefills. llmp's own erases
  //              are absorbed 1:1 against the backend's erase counter, and
  //              erasure BY ADMISSION (is_processing true) is a placement,
  //              not a loss — both stay silent.
  // The per-column chips these counts replace retired with the columns: one
  // read announces them, the next read is a different interval. Wrongness
  // costs a glance, never a route. And a count under 64 tokens is nobody's
  // conversation: a change LANDING there is not a retention, a fall FROM
  // there is not a lost context.
  const KV_MIN_TOK = 64;
  const slotMem = new Map();   // backend name -> {stamp, erase, slots: Map(id -> {res, src})}
  function kv_tie(b, doc, rows) {
    const out = { releasedN: 0, releasedTok: 0, parkedN: 0, setChanged: false };
    const wall = typeof doc.wall_t === 'number' ? doc.wall_t : 0;
    let mem = slotMem.get(b.name);
    if (!mem) { mem = { stamp: 0, erase: undefined, slots: new Map() }; slotMem.set(b.name, mem); }
    // WHEN the read happened, not when the document arrived: docs come every
    // second, slot polls every two, and diffing a poll against itself would
    // announce the same event twice. Same stamp (within a tenth) = same read.
    const stamp = wall > 0 && b.slots_age_s >= 0 ? wall - b.slots_age_s : 0;
    const gap = stamp > 0 && mem.stamp > 0 ? stamp - mem.stamp : 0;
    // (mem.stamp > 0 keeps the FIRST read out of this test: before any
    // baseline, gap is 0 too, and answering "same poll" there would refuse
    // to ever remember a baseline.)
    if (stamp > 0 && mem.stamp > 0 && Math.abs(gap) <= 0.05) return out;   // same poll
    const er = ((b.totals || {}).erase_count);
    if (stamp > 0) mem.stamp = stamp;
    if (!(stamp > 0 && gap > 0.05 && gap <= 60)) {
      // First read of this backend, or a resume after a gap too long to diff
      // (pause, lost stream, restart): rebuild the baseline, claim nothing.
      mem.slots = new Map();
      if (typeof er === 'number') mem.erase = er;
      for (const s of rows) {
        const u = kv_used(s);
        if (u.n >= 0) mem.slots.set(s.id, { res: u.n, src: u.src });
      }
      return out;
    }
    const prevIds = new Set(mem.slots.keys());
    const seen = new Set();
    // llmp-ordered drops (erase-on-completion, explicit erases) matched 1:1
    // against the counter the backend keeps of them: intentional, silent.
    const erDelta = typeof er === 'number' && typeof mem.erase === 'number' && er >= mem.erase
      ? er - mem.erase : 0;
    if (typeof er === 'number') mem.erase = er;
    let budget = erDelta;
    for (const s of rows) {
      const u = kv_used(s);                // cache count if the box has one,
      if (u.n < 0) continue;               // else the resident prompt count
      seen.add(s.id);
      const prev = mem.slots.get(s.id);
      // Only the SAME counter over two looks is the same quantity: a box that
      // starts or stops reporting n_cache changes what the number MEANS, and
      // re-baselines rather than calling the switch a jump or a loss.
      const sameKind = !!prev && prev.src === u.src;
      const proc = KV_STATE[s.state] === 'busy';   // backend's word: placed or working NOW
      const toZero = sameKind && u.n === 0 && prev.res >= KV_MIN_TOK;
      const absorbed = toZero && budget-- > 0;
      if (sameKind && u.n !== prev.res) {
        if (toZero) { if (!proc && !absorbed) { out.releasedN++; out.releasedTok += prev.res; } }
        // PARKED needs substance at the end it ARRIVES at: a count that lands
        // warm (including on a slot that held nothing, the ordinary park) is a
        // conversation the box chose to keep; a change that settles at a dust
        // count says nothing about anybody's context.
        else if (!proc && u.n >= KV_MIN_TOK) out.parkedN++;
      }
      mem.slots.set(s.id, { res: u.n, src: u.src });
    }
    let changed = 0;
    for (const id of seen) if (!prevIds.has(id)) changed++;
    for (const id of prevIds) if (!seen.has(id)) { changed++; mem.slots.delete(id); }
    out.setChanged = changed > 0;
    return out;
  }

  // Conversation-cache deltas (v0.4): the box-level truth about KV being
  // swapped, the reliable sibling of the per-slot events — which on the vendor
  // boxes cannot see solo requests AT ALL (findings doc: alone = engine's solo
  // path, no batch slot ever assigned). parks/restores/evictions are the
  // vendor's own monotonic counters, already shipped on /metrics; their
  // MOVEMENT between fresh reads is the news. Amber only when the cache
  // evicted — a park is the cache doing its job, an eviction is someone's
  // next request re-prefilling a whole conversation.
  const convMem = new Map();
  function conv_delta(b, doc) {
    if ((b.metrics_state || 'off') !== 'ok' || !b.metrics) { convMem.delete(b.name); return null; }
    const cadence = ((doc || {}).meta || {}).ui_backend_metrics_interval_s || 0;
    if (!(b.metrics_age_s >= 0) || (cadence > 0 && b.metrics_age_s > 2 * cadence)) return null;
    const m = b.metrics;
    if (m.conv_parks < 0 && m.conv_restores < 0 && m.conv_evictions < 0) return null; // not said
    const wall = typeof doc.wall_t === 'number' ? doc.wall_t : 0;
    const cur = { p: m.conv_parks, r: m.conv_restores, e: m.conv_evictions,
      age: b.metrics_age_s, at: wall - b.metrics_age_s };   // WHEN it was read
    const prev = convMem.get(b.name);
    convMem.set(b.name, cur);
    // A NEWER read only: renders of the same 10 s poll carry no news, and a
    // counter going backwards means the backend restarted — a reset is not a
    // delta. (The age guard above already stays quiet on a stale scoreboard,
    // and leaves `prev` alone, so the next fresh read diffs against the last
    // fresh one and `span` says how long that was.)
    if (!prev || !(cur.age < prev.age - 0.05)) return null;
    if (cur.p < prev.p || cur.r < prev.r || cur.e < prev.e) return null;
    const dp = cur.p - prev.p, dr = cur.r - prev.r, de = cur.e - prev.e;
    if (!dp && !dr && !de) return null;
    return { dp, dr, de, span: prev.at > 0 && cur.at > prev.at ? cur.at - prev.at : 0 };
  }

  function kfmt(n) { return n >= 1000000 ? (n / 1000000).toFixed(1) + 'M'
    : n >= 1000 ? (n / 1000).toFixed(n >= 10000 ? 0 : 1) + 'k' : String(n); }

  function kv_line(b, doc) {
    const st = b.slots_state || 'off';
    if (st !== 'ok') {
      // off is a decision the operator made with a flag, not an absence worth
      // a line (the scoreboard's rule). The other three are unrelated
      // problems, and each still gets its sentence, dated where dateable.
      slotMem.delete(b.name); convMem.delete(b.name);
      const host = el('div', 'props');
      if (st === 'unsupported') host.append('no /slots endpoint — no KV report');
      else if (st === 'unavailable') host.append(el('span', 'props-warn', 'KV read failed' +
        (b.slots_note ? ' — ' + b.slots_note : '') +
        (b.slots_age_s >= 0 ? ' · last good ' + age(b.slots_age_s) + ' ago' : '')));
      else if (st === 'pending') host.append('waiting for first KV poll');
      else return null;   // off
      return host;
    }
    const rows = b.slots_detail || [];
    if (!rows.length) { slotMem.delete(b.name); convMem.delete(b.name); return null; }
    const useds = rows.map(kv_used);
    // "Known" means the backend REPORTED a count, not that the count is big:
    // a cold box whose every slot says 0 is a fact (cache 0 tok), while a box
    // that reports neither counter has said nothing (cache unknown) and must
    // not borrow the first claim.
    const anyKnown = useds.some((u) => u.n >= 0);
    const allCache = rows.every((r) => r.n_cache >= 0);
    const held = useds.reduce((a, u) => a + Math.max(u.n, 0), 0);
    const cap = rows.reduce((a, r) => a + (r.n_ctx || 0), 0);
    const warm = useds.filter((u) => u.n >= KV_MIN_TOK).length;
    const ev = kv_tie(b, doc, rows);
    const host = el('div', 'props kvline');
    // The first word names the source the number supports — cache where the
    // box counts cache, resident where it only counts prompts — and unknown
    // keeps its own word: "cache 0" above an unreported box is a claim the
    // backend never made.
    host.append(anyKnown ? (allCache ? 'cache ' : 'resident ') : 'cache ',
      el('b', null, anyKnown ? kfmt(held) + ' tok' : 'unknown'));
    // Warmth and fill are claims ABOUT the counts, so an unreported box gets
    // the word "unknown" alone: "0 of 4 slots warm" would be arithmetic on
    // numbers the backend never sent.
    if (anyKnown) {
      host.append(' · ' + warm + ' of ' + rows.length +
        (rows.length === 1 ? ' slot warm' : ' slots warm'));
      // A box filling is the whole point of the percentage, and 606 tokens on
      // a 262k slot is 0.1% of it: "0%" would read as cold, so the sub-one
      // case says so instead of rounding away the only interesting values.
      if (cap > 0) {
        const pct = 100 * held / cap;
        const word = held === 0 ? '0' : pct < 1 ? '<1' : String(Math.round(pct));
        host.append(' · ' + word + '% of ' + kfmt(cap));
      }
    }
    if (ev.parkedN) host.append(' · ' + ev.parkedN + ' parked');
    if (ev.releasedN) host.append(' ', el('span', 'props-warn', '· released ' + ev.releasedN +
      (ev.releasedN === 1 ? ' slot' : ' slots') + ' · ' + kfmt(ev.releasedTok) + ' tok'));
    if (ev.setChanged) host.append(' ', el('span', 'props-warn', '· slot set changed'));
    // A polled value's age is a fact about the poller, not the fleet — one
    // pass stamps every backend every --ui-slots-interval — so the words
    // appear only when the cadence cannot explain the age.
    const cadence = ((doc || {}).meta || {}).ui_slots_interval_s || 0;
    if (cadence > 0 && b.slots_age_s > 2 * cadence)
      host.append(' ', el('span', 'props-warn', '· stale read ' + age(b.slots_age_s) + ' ago'));
    return host;
  }

  // ---- the tuner's line (--tune=measured) ------------------------------------
  // What llmp's own measurements say about this box, in the operator's words:
  // a RANGE with a standing, the concurrency curve it fitted, and the evidence
  // ledger behind both. Every figure here is the SAME arithmetic placement
  // used (perf.md §3) — the line never re-derives a belief from a different
  // formula, so the dashboard and the router cannot disagree about trust.
  // The whole line is absent below --tune=measured: the audit exists only
  // where the tuner does (decision #40).
  function tuner_line(b, doc) {
    const p = ((doc || {}).perf || {}).backends || {};
    const row = p[b.name];
    if (!row) return null;
    const m = row.measured, a = row.audit;
    if (!m && !a) return null;  // no belief, no evidence: nothing to confess
    const host = el('div', 'props tuner');
    const parts = [];
    if (m) {
      // "believes 46–54 tok/s (reliable)": exp(μ±σ) is a statement about the
      // box, not about ln-units; the word carries the trust gate placement
      // itself uses — "reliable" now means a cold k would price from it.
      parts.push('believes ' + NUM(m.band_lo_tps, 1) + '–' + NUM(m.band_hi_tps, 1) +
        ' tok/s (' + (m.confidence || 'learning') + ')');
      if (m.curve && m.curve.fitted)
        parts.push('curve ' + NUM(m.curve.alpha1, 2) + '/k' + NUM(m.curve.alpha2, 2));
      else
        parts.push('curve 1/k (unfitted)');
    }
    if (a) {
      // WHO told the tuner: live requests, idle probes, the vendor's own
      // scoreboard. A belief a box TOLD llmp on a real request and one llmp
      // MEASURED by asking are different witnesses; the split says which mix
      // this box's line rests on.
      const s = a.samples || {};
      const tot = (s.client || 0) + (s.probe || 0) + (s.scoreboard || 0);
      if (tot > 0)
        parts.push(tot + ' samples (' + (s.client || 0) + ' live · ' +
          (s.probe || 0) + ' probe · ' + (s.scoreboard || 0) + ' scoreboard)');
      const r = a.rejected || {};
      const rej = (r.noise_gate || 0) + (r.unattributed || 0) + (r.counter_resets || 0);
      // Rejections in warn colour: they are the reason a box is NOT believed.
      // "knows nothing because the traffic is too short to measure" is a
      // different statement from "knows nothing".
      if (rej > 0) {
        const bits = [];
        if (r.noise_gate) bits.push(r.noise_gate + ' too short');
        if (r.unattributed) bits.push(r.unattributed + ' unattributed');
        if (r.counter_resets) bits.push(r.counter_resets + ' reset');
        parts.push('rejected ' + bits.join(', '));
      }
    }
    // The bins' shape, bars and all: solid = a hot bin (measured enough that
    // placement uses it verbatim), faded = still priced from the belief.
    // Height is tok/s against this box's own max — the line is about the
    // SHAPE across k, and every box gets to fill its own row.
    const bars = bin_bars(row);
    if (parts.length === 0 && bars.length === 0) return null;
    host.append(parts.join(' · '));
    if (bars.length) {
      if (parts.length) host.append(' ');
      host.append(...bars);
    }
    return host;
  }
  function bin_bars(row) {
    const bins = (row || {}).tps_by_k || [];
    if (!bins.length) return [];
    const max = Math.max(...bins.map((x) => x.tps || 0));
    if (!(max > 0)) return [];
    const out = [];
    for (const x of bins) {
      const bar = el('span', 'tbin' + (x.hot ? ' hot' : ''), '');
      bar.style.height = Math.max(2, Math.round(11 * (x.tps || 0) / max)) + 'px';
      // The bar's full sentence lives in its title (hover): the row stays a
      // SHAPE, the numbers stay one hover away — the doctrine the hover
      // layer was cut back to.
      bar.title = 'k=' + x.k + ': ' + NUM(x.tps, 1) + ' tok/s · ' + x.samples +
        ' samples' + (x.hot ? '' : ' (not hot yet)') +
        (typeof x.avg_out === 'number' ? ' · avg ' + NUM(x.avg_out, 0) + ' tok/request' : '');
      out.push(bar);
    }
    return out;
  }

  // ---- the fleet tuning strip (--tune=measured) ------------------------------
  // The tuner's scoreboard over ITSSELF, one line under the backend cards:
  // where placement's rates came from, how often the measurements overrule
  // the naive policies, how honest the beliefs' error bars look, and what the
  // same traffic WOULD have cost a hint-driven or round-robin policy — the
  // last a QUOTE (priced by the same scores that decided, so it inherits
  // their beliefs: the honest, model-free signals are the disagreement and
  // calibration numbers beside it). Absent below the measured tier.
  function render_tuner(doc) {
    const host = $('tuner-strip');
    const t = ((doc || {}).perf || {}).tuning;
    if (!t) { host.hidden = true; host.replaceChildren(); return; }
    host.hidden = false;
    const f = (n) => (typeof n === 'number' ? n : 0);
    const kv = el('span', 'backend-metrics');
    const pl = t.placements || {};
    metric(kv, 'placements', f(pl.total) +
      (f(pl.total) ? ' · ' + f(pl.hot) + ' measured · ' + f(pl.belief) +
        ' belief · ' + f(pl.prior) + ' prior' : ''));
    metric(kv, 'migrations', String(f(t.migrations)));
    const dg = t.disagreement || {};
    // "disagrees" counts stamped placements whose WORTH differed from the
    // baseline's pick — a tuner that quietly agrees with round-robin is
    // worth knowing about, and one that never agrees is worth watching.
    metric(kv, 'disagrees', f(dg.hint) + ' vs hint · ' + f(dg.roundrobin) + ' vs round-robin');
    const tr = t.trust || {};
    if (f(tr.believed)) metric(kv, 'beliefs', f(tr.trusted) + ' reliable of ' + f(tr.believed));
    const cal = t.calibration;
    if (cal && f(cal.n)) {
      // The beliefs' own error bars, checked against what arrived: bias is
      // how much they systematically under-predict the next observation;
      // consistency ≈ 1 says the spread they report is the spread reality
      // delivers. >1.5 or a >±20% bias means the σ on every band above
      // should be read wider than it looks.
      const w = Math.abs(f(cal.bias_pct)) > 20 || f(cal.consistency) > 1.5;
      metric(kv, 'calibration', NUM(cal.bias_pct, 0) + '% bias · ' +
        NUM(cal.consistency, 2) + ' σ²', w);
    }
    const q = t.quote;
    if (q && q.tok_s) {
      // Quoted, not billed: what the SAME completed requests would have
      // paid the naive policies, at the prices the decision itself used.
      // Each alternative covers only the requests it could price (its own
      // token count rides beside its rate).
      const bits = ['tuned ' + NUM(q.tok_s.tuned, 1)];
      if (q.tok_s.hint) bits.push('hint ' + NUM(q.tok_s.hint.tok_s, 1));
      if (q.tok_s.roundrobin) bits.push('round-robin ' + NUM(q.tok_s.roundrobin.tok_s, 1));
      metric(kv, 'tok/s quoted', bits.join(' · '));
    }
    host.replaceChildren(kv);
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
    // Short values: this panel's columns are narrow, and an ellipsis would hide
    // the one number the reader came for. What each figure MEANS — denominator,
    // coverage, what it would have cost — is one click on the panel's ? away.
    kv.replaceChildren(
      row(['requests', kcount(t.requests)]),
      row(['prompt tokens', kcount(t.tokens_in)]),
      row(['completion tokens', kcount(t.tokens_out)]),
      row(['cache hit', t.cache_hit >= 0 ? pct(t.cache_hit) : '—']),
      row(['priced', usd(t.usd_priced)]),
      row(['peak concurrent', String(t.peak_active)]),
      row(['first token', t.head_avg_s >= 0 ? dur(t.head_avg_s) : '—']),
      row(['llmp running', age(uptime)]),
    );
  }

  function render_meta(doc) {
    const m = doc.meta || {};
    const kv = $('meta-kv');
    kv.replaceChildren(
      row(['schema', String(doc.schema ?? '—')]),
      row(['listen', m.listen || '—']),
      row(['uptime', age(m.uptime_s)]),
      row(['tune', m.tune || '—']),
      row(['dashboard', m.ui ? 'on' : 'off']),
      row(['kv polling', m.ui_slots ? 'on · every ' + age(m.ui_slots_interval_s) : 'off']),
      row(['events', 'seq ' + state.seq]),
      row(['capabilities', (doc.capabilities || []).join(' ') || 'read-only']),
      row(['perf', doc.perf ? perf_summary(doc.perf) : 'not wired']),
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
    render_tuner(doc);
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
    if (helpOpen()) {
      // While a help doc is up it owns the keyboard: Esc closes it, and the
      // single-letter shortcuts would otherwise fire blind (p unpausing behind
      // a dialog is the sort of surprise a reader never sees happen).
      if (e.key === 'Escape') closeHelp();
      return;
    }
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
      openHelp('about');
    } else if (k >= '1' && k <= '4') {
      state.window = Number(k) - 1;
      load_ring.pts = []; rate_ring.pts = [];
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
