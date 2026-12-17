#!/usr/bin/env python3
"""tune-check.py — does --tune=measured believe what it says about these boxes?

Reads the JSONL stream (llmp --log-json), which IS the durable tuning audit
(llmp-spec §5.4), and answers the question a /stats snapshot cannot: when the
tuner PRICED a placement, what did it actually believe about the box's decode
rate — and was the box that rate?

    llmp --tune=measured --log-json 2>> /tmp/audit.jsonl        # the record
    scripts/tune-check.py /tmp/audit.jsonl                      # the verdict

THE UNITS, BECAUSE THEY ARE THE WHOLE TOOL.  `tune.price` is the winner's SCORE,
and §7.1's score is the rate of the WHOLE TURN:

    price = tokens_est / (tokens_est/tps + t_pre + t_que)      (× exp(C·σ) if
                                                                belief-priced)

— `tps` the box's per-stream DECODE rate, `t_pre` the prefill of the uncached
remainder, `t_que` the bound-FIFO wait. `done.tps` is the box's own decode rate,
prefill excluded. So the raw `price` vs `tps` ratio is a UNITS GAP, not a bias:
on a fleet that prefills, real always beats price, and an analysis that called
that optimism would be reading its own confusion.

`tps` is the term worth testing, and the log CANNOT give it exactly, because the
two overheads sit in the price's denominator and neither is stamped: `t_pre` is
llmp's own estimate — bytes÷4 of the prefix the AFFINITY INDEX matched, over the
box's measured prefill rate — while the log's `prompt_ms` is what the box
actually spent on what IT chose to reuse. Those disagree by as much as 5× on a
box with aggressive prefix caching, which is the normal case. What survives is a
theorem, and the tool is built on it: overhead is positive, so

    price ≤ tps_the_tuner_believed        (equality only on an all-cached, idle box)

and subtracting the box's reported prefill out of the predicted turn recovers a
LOWER BOUND on it:

    tps ≥ tokens_est / (tokens_est/(price/opt) − prompt_ms/1000)

Every "believed" number below is that bound, kept only where the bound is WORTH
printing: it is a difference of two quantities that can nearly cancel, so when the
turn was mostly prefill a 20% error in the reconstructed `tokens_est` moves it by
200%, and those rows are counted and left out rather than averaged in
(`--max-sensitivity` sets the line, and the count of what was left out is printed
with the prefill share that caused it). Consequences worth having stated:
a tuner whose bound already EXCEEDS the box's realized rate is over-confident
for real, at least that much, because the true belief is higher still; a tuner
whose bound sits below its box is NOT necessarily wrong — the gap is the shape
of what the log cannot see. The inversion-free tables (probe vs solo traffic,
and turn-over-turn) are the ones that can say "matches".

The tables:

  OVER TIME        believed÷realized in windows, earliest first. FIRST because a
                   belief LEARNS: a log holding the cold start averages the
                   estimate's own education into its bias, and a converged tuner
                   gets called pessimistic for prices it no longer charges.
  DECODE-LEVEL     the bound vs realized, per backend, per what SOURCED the
                   rate (`via`: hot bin / belief / cold prior), per what the
                   admit WAS (a choice or a kept binding) and per k — at ADMIT
                   and as the tier binned it (see "the bin the tier
                   actually wrote" below). Above 1.00 is the finding that
                   needs no caveat; below it, read the k tables first.
  THE CURVE        realized per-stream rate per k bucket relative to the same
                   box's k=1 bucket — inversion-free, so this is the curve's own
                   verdict — with the priced side beside it as indicative only.
  PRICE vs OBSERVED  the two ways the same quantity gets MEASURED, no inversion:
                   a probe is a solo decode on an idle box, a k_admit==k_end==1
                   completion is a solo decode under load, and the bound is what
                   placement charged. probe/solo near 1 says the box is steady;
                   bound below both says the tuner pays for credit it no longer
                   needs.
  TURN-LEVEL       score vs tokens÷dur_ms: same denominators, no inversion at
                   all, so it cross-checks the arithmetic above. Needs honest
                   wall clock: a mock that answers instantly has dur_ms≈0 and
                   this table says so and skips.
  QUOTED NOT BILLED  what the same requests were worth in the boxes the naive
                   policies would have chosen, priced by the scores that decided
                   — indicative, never an invoice (§5.6). The model-free fact is
                   the count of times it WOULD have differed.

Known constants taken from the source, not guessed: kOptimismC = 0.5 (a BELIEF-
priced score is multiplied by exp(0.5·σ) — pass --sigma with the box's measured
sigma_log from /stats to divide it back out; the raw implied rate is then inflated
by that same factor, i.e. reads HIGH), max_bins = 8, and tokens_est's cold default
128. The optimism applies to NO other row: policy.cpp returns a HOT bin's score
unmultiplied ("hot bin: none") and returns the cold prior unmultiplied too, so
--sigma touches only `via=belief` rows — reading it as a global deflation would
turn a hot bin, which is the box's own number verbatim, into a 1.35× "under-call".
tokens_est itself is the deployment's generated-length EWMA, and it is NOT stamped,
so the reader REPLAYS it: perf.cpp's `ingest()` feeds one fleet-wide Ewma with every
completion's tokens (and every probe's — a probe enters through the same function),
and policy.cpp prices with its slow component once 20 samples have landed, or with
the constant 128 before that. Half-life is 600 s, so the estimate is TIME-weighted
and carries a change in the length mix for minutes. Averaging the last few
completions instead — which is what this reader used to do — diverges from the tier
which is what this reader used to do — diverges from the tier on any fleet whose
traffic is not uniform, and it diverges in the direction that flatters the tier: a
proxy serving both a chatty agent and a poller was replayed at ~250 where the tier
had been pricing with 128 since boot, and the same kept-binding population read 0.55
against 0.89 depending on which of the two was used. The flags `--min-samples` and
`--tokens-halflife` mirror a build compiled with a different Config; `--tokens-est`
pins the number if you would rather assert it than replay it. Either
way the banner says which of the three happened, because a "believed" figure is only
as good as the tokens_est it was inverted with.

THE FACTOR THAT DOMINATES A BUSY FLEET. §7.1 multiplies the whole score by
`--warm-penalty` (0.25) while a backend holds ANOTHER session's cache inside
`--cache-reserve` (600 s), so `tune.price` is that penalty-times-rate product
and the log never stamps the factor. On a box with more slots than one session
needs, that is not a rare case: a busy fleet pays it nearly everywhere, and a
reader that ignores it reports the RESERVATION as a 4× belief bias — including
the trend table, where a shift in how contended the fleet is reads as the
belief "diverging". So the factor is reconstructed from the log's own `start`
and `done` records (warm_holder is the session of the box's most recent admit or
release, which is exactly what those two events are) and divided out before any
inversion; `--warm-penalty 1` turns the reconstruction off. Two honesty limits
come with it: the first placement the log shows on a box cannot be classified
(that session may have arrived before the log opened), and a release path that
emitted no `done` moved warm_holder without saying so. Both are counted, and the
share of each table's rows that were penalty-priced is printed beside it,
because a group where every row is penalty-priced is a group whose `price floor`
says nothing about the rate behind it.

WHAT A ROW IS. A stamped row used to be only a CHOICE: placement scoring the fleet
and picking a box. A session admitted back to the box its binding already pointed
at — a KEEP — priced itself but competed against nothing, wrote no record at all,
and so a prefix-caching fleet's dominant traffic was invisible to the reader while
being billed: on a live 30-minute run, 260 of 266 long-prefix requests left no
decision behind. Where the log carries the flag, the reader splits chosen from kept
and prints both, and a keep's `held` share means something a chosen row's does not
(a binding is a promise that this session's cache is on that box, so a kept row
marked held says another session's admit or release was the most recent thing
that box did). Where it does not, the reader
says so plainly, because an old log's empty table is missing evidence, not evidence
of an idle tuner. Kept rows stamp no runner-up and no baseline, so they cannot
appear in QUOTED and must never be counted as agreement with the naive policies.

THE BIN THE TIER ACTUALLY WROTE. Placement prices a box at the k of its NEXT
request (`tps_at(b, b.active + 1)`), but a completion's rate is credited to
round-half-up MEAN of the occupancy at admit and at release — perf.md §3,
perf.cpp's `b = (k_admit + k_end + 1) / 2`, clamped to `max_bins`. So a turn
admitted at 5 that DRAINED to 3 feeds bin 4 with a rate the box earned at 3
streams, and a turn admitted at 4 in a phase that crowded it to 6 feeds bin 5.
That is sound attribution for the tier's own EWMA and it is NOT the same
population as "rows priced as k=4", which is what `k_admit` groups: a bin
receives evidence from turns that were never priced at its k, and the priced
rows beside it include turns that did not live at that occupancy either. So
the reader prints BOTH — `by concurrency at admit` and `by the bin the tier
wrote` — with a `bin=` column giving the share of each admit-k group whose rate
really landed in that bin. One table alone can flatter or frame the tuner: a
ratio that holds in both is a finding, and one that shows in only one is the
grouping talking.

Read the circularity honestly too: both numbers come from the box's own
`timings`, so a ratio near 1 says the tuner tracks the box's accounting. That
the box is FAST is a different claim, checked by a benchmark run direct against
it while the fleet is quiet.

Exit: 0 analysis produced; 1 log holds no measured audit to analyze; 2 usage.
"""

import argparse
import datetime
import json
import math
import statistics
import sys
from collections import defaultdict

K_DEFAULT_TOKENS_EST = 128.0   # policy.cpp: no generated-length history yet
K_OPTIMISM_C = 0.5             # policy.cpp: belief-priced score ×= exp(C·σ)
K_CACHE_RESERVE_S = 600.0      # --cache-reserve: how long a box stays reserved (§7.1)
K_WARM_PENALTY = 0.25          # --warm-penalty: the factor on the SCORE when another
                               # session holds that box's cache inside the reservation
K_MAX_BINS = 8                 # perf.hpp: tps_by_k is indexed 1..max_bins, and a sample
                               # whose mean-k exceeds it is CLAMPED into the last bin
K_TOKENS_HALFLIFE_S = 600.0    # perf.hpp Config: half_life_s — the decay tokens_est's
                               # EWMA actually runs on (llmp exposes no flag for it)
K_MIN_SAMPLES = 20             # perf.hpp Config: min_samples — the EWMA's hot gate, the
                               # point before which policy.cpp prices with the 128 default


class GenLenEwma:
    """The tier's OWN generated-length EWMA, replayed rather than approximated.

    perf.cpp's `ingest()` feeds ONE fleet-wide Ewma with every completion's tokens —
    and every probe's, since a probe is ingested through the same function — and
    policy.cpp's `tokens_est` is that EWMA's `slow` once hot, `kDefaultTokensEst`
    (128) until then. A "mean of the last N completions" gets three properties of it
    wrong, and a mixed fleet shows all three:

      * It is TIME-weighted (half-life 600 s), not count-weighted: a burst of long
        turns keeps pricing the next many minutes of short ones, so a fleet whose mix
        changed two minutes ago is still being priced by the old mix. A window of the
        last few completions tracks the burst instead of the tier.
      * It is cold until `min_samples` (20) and prices with the constant 128 before
        that, whatever the traffic looked like — so every boot's first decisions were
        made with a number no client ever sent.
      * It is fed by EVERY completion and probe, not the subset a report keeps. A
        fleet of 8-token holds has a `tokens_est` near 8 even though every table shows
        no rows at all (--min-tokens drops them from the TABLES, not from the tier).

    The log stamps seconds where the tier saw nanoseconds, so a burst inside one
    second advances this replay less than it advanced the tier. That is the replay's
    whole error, and at a 600 s half-life it is a fraction of a second of drift
    (α ≈ 0.001155·dt); --tokens-est is the escape hatch when an operator would rather
    assert the number than reconstruct it, and --tokens-halflife mirrors a build
    compiled with a different Config.
    """

    def __init__(self, half_life=K_TOKENS_HALFLIFE_S, min_samples=K_MIN_SAMPLES):
        self.half_life = half_life if half_life > 0 else 0.0
        self.min_samples = max(1, min_samples)
        self.slow = 0.0
        self.samples = 0
        self.last = None
        self.first_hot = None       # the first value placement ever priced from

    def value(self):
        """What `gen_tokens()` would answer right now — 128 until the gate opens."""
        return self.slow if self.samples >= self.min_samples else K_DEFAULT_TOKENS_EST

    def update(self, tokens, at):
        """Ewma::update verbatim: the first sample SEEDS it, then the blend."""
        if not tokens > 0.0:
            return                  # ingest()'s `if (s.tokens > 0)` guard
        if self.samples == 0:
            self.slow, self.last, self.samples = tokens, at, 1
        else:
            dt = 0.0 if self.last is None or at is None else max(0.0, at - self.last)
            if self.half_life > 0.0 and dt > 0.0:
                self.slow += (1.0 - 0.5 ** (dt / self.half_life)) * (tokens - self.slow)
            self.last, self.samples = at, self.samples + 1
        if self.first_hot is None and self.samples >= self.min_samples:
            self.first_hot = self.slow


class Counter(dict):
    def __missing__(self, key):
        return 0


def pctl(values, q):
    """Nearest-rank percentile (n is small; interpolation would be theatre)."""
    if not values:
        return None
    s = sorted(values)
    idx = min(len(s) - 1, max(0, int(round(q * (len(s) - 1)))))
    return s[idx]


def med(values):
    values = list(values)
    return statistics.median(values) if values else None


def fmt(v, nd=1):
    return "—" if v is None else f"{v:.{nd}f}"


def ratio(a, b):
    return a / b if a and b else None


def recent(values, frac=1.0 / 3.0):
    """The last `frac` of a sequence that arrives in time order.

    Used wherever a table claims to describe the PRESENT: an estimate that
    converged yesterday should not be judged against prices from its first hour,
    and a median over both belongs to neither period.
    """
    v = list(values)
    if not v:
        return []
    return v[-max(1, int(round(len(v) * frac))):]


def parse_ts(rec):
    """The envelope's `ts` (ISO-8601 UTC, SECOND resolution — the record matches
    §3's [HH:MM:SS] human prefix) as epoch seconds, or None.

    The resolution matters: traffic inside one second is ONE period, and a trend
    table that split it across four windows would show an ordering and claim a
    change. windows() checks for exactly that.
    """
    raw = rec.get("ts")
    if not isinstance(raw, str):
        return None
    try:
        return datetime.datetime.fromisoformat(raw.replace("Z", "+00:00")).timestamp()
    except ValueError:
        return None


def bin_of(k_admit, k_end, max_bins=K_MAX_BINS):
    """The bin a completion's rate is credited to — perf.cpp's ingest() attribution
    rule, mirrored (`b = (k_admit + k_end + 1) / 2`, unknown side wins alone, then
    clamped to 1..max_bins). Not a reader's opinion: this is the bin whose EWMA
    priced the NEXT request at that k, so judging a priced k against any other
    population compares a belief to evidence it was never given. `None` when
    neither side was reported (a sample that never binned)."""
    if k_admit > 0 and k_end > 0:
        b = (k_admit + k_end + 1) // 2
    elif k_admit > 0:
        b = k_admit
    elif k_end > 0:
        b = k_end
    else:
        return None
    return max(1, min(b, max_bins))


class Pair:
    """One completed request whose placement was stamped, reduced to what the
    audit can actually support: what the tuner believed, and what the box did."""

    __slots__ = ("t", "t_end", "session", "backend", "via", "price", "penalty",
                 "score", "warm_state", "warm_age", "alt_hint", "alt_rr", "div_hint",
                 "div_rr", "stream", "tps", "keep", "tune_has_keep", "k_admit", "k_end",
                 "lived_k", "tokens",
                 "prompt_ms", "prompt_n", "cache_n", "dur_ms", "ttft_ms", "believed",
                 "why_no_belief", "sensitivity")

    def __init__(self, start, done, tokens_est, sigma=None, max_sens=0.5,
                 warm_penalty=K_WARM_PENALTY):
        tune = start.get("tune") or {}
        self.t = parse_ts(start)
        self.t_end = parse_ts(done)
        self.session = done.get("session", "")
        self.backend = done.get("backend", "")
        self.via = tune.get("via", "?")
        # A KEEP is an admit to the box a binding already pointed at: the score
        # billed it, but nothing was chosen (no runner-up, no baseline). Builds
        # before keeps were priced omit the key entirely, which is NOT the same
        # as "there were no keeps" — the field's absence is what that log says.
        self.keep = bool(tune.get("keep"))
        self.tune_has_keep = "keep" in tune
        self.price = float(tune.get("price") or 0.0)
        # §7.1's warm-slot reservation multiplies the WHOLE score, so the stamped
        # price is penalty × rate. `pair()` reconstructed which factor was in force
        # from the log's own placement stream ("held" = another session held it).
        self.warm_state = start.get("_warm", "unknown")
        self.warm_age = start.get("_warm_age")
        self.penalty = warm_penalty if (self.warm_state == "held"
                                        and warm_penalty > 0.0) else 1.0
        self.score = self.price / self.penalty if self.price > 0 else self.price
        self.alt_hint = tune.get("alt_hint")
        self.alt_rr = tune.get("alt_rr")
        self.div_hint = bool(tune.get("div_hint"))
        self.div_rr = bool(tune.get("div_rr"))
        self.stream = bool(start.get("stream"))
        self.tps = float(done.get("tps") or 0.0)
        self.k_admit = int(done.get("k_admit", -1))
        self.k_end = int(done.get("k_end", -1))
        self.tokens = int(done.get("tokens") or 0)
        # The bin this turn's rate was credited to, which is NOT k_admit whenever the
        # turn changed occupancy: placement priced it as k_admit, the tier recorded it
        # at the mean. Both views are tables, because only their overlap is comparable.
        self.lived_k = bin_of(self.k_admit, self.k_end)
        self.prompt_ms = float(done.get("prompt_ms") or 0.0)
        self.prompt_n = int(done.get("prompt_n") or 0)
        self.cache_n = int(done.get("cache_n") or 0)
        self.dur_ms = float(done.get("dur_ms") or 0.0)
        self.ttft_ms = float(done.get("ttft_ms") or 0.0)
        self.believed, self.why_no_belief, self.sensitivity = self.bound_decode(
            tokens_est, sigma, max_sens)

    def bound_decode(self, tokens_est, sigma, max_sens):
        """A LOWER BOUND on the `tps` term of §7.1's score: the decode rate the
        tuner believed, in the realized number's units — or no bound at all, when
        the subtraction that produces it would be telling a story.

        Overhead is positive, so score ≤ tps. Subtracting the prefill the box
        REPORTED (prompt_ms) recovers the belief exactly only when the box reused
        what llmp's affinity index predicted; it subtracts too LITTLE when the box
        reused MORE than the bytes÷4 estimate of the uncached remainder — the
        ordinary case on a prefix-caching box — leaving the bound loose BELOW the
        truth rather than above it. `t_que` sits inside the score too and pushes the
        same way. The warm-slot penalty does NOT: it multiplies the finished score,
        so it is divided out first (`self.score`) instead of being mistaken for a
        4× error in the rate.

        The bound is a difference of two quantities that can nearly cancel, so its
        RELIABILITY is what must be gated, not its size: with T = tokens_est/price
        the predicted turn and t the reported prefill, a relative error in
        tokens_est moves the bound by t/(T−t). Requiring that amplification to stay
        under `max_sens` keeps every published row one where a 20% error in the
        reconstructed length moves the bound by under 10%, and drops rows whose
        "belief" would be a division by almost nothing — those arrive counted, with
        the prefill share that caused it, never quietly. The optimism multiplier is
        applied only when --sigma supplies a σ.
        """
        if self.price <= 0 or tokens_est <= 0:
            return None, "no tokens_est", None
        opt = math.exp(K_OPTIMISM_C * sigma) if (sigma and self.via == "belief") else 1.0
        turn = tokens_est / (self.score / opt)
        prefill = self.prompt_ms / 1000.0
        rem = turn - prefill
        if rem <= 0:
            return None, "predicted turn was all prefill", None
        sens = prefill / rem
        if sens > max_sens:
            share = 100.0 * prefill / turn
            band = ("50-70" if share < 70 else "70-90" if share < 90 else "90+")
            return None, f"turn was {band}% prefill", sens
        return tokens_est / rem, "", sens


def load(path):
    """Parse the stream. --log-json carries TWO record kinds — event records
    (with `ev`) and the JSON log lines (ts/level/module/msg) — and a crash
    mid-write leaves one torn line, so an audit tool that dies on a torn byte is
    useless at exactly the moment it is wanted."""
    events, logs, torn = [], 0, 0
    with open(path, "r", errors="replace") as fh:
        for line in fh:
            line = line.strip()
            if not line:
                continue
            try:
                rec = json.loads(line)
            except ValueError:
                torn += 1
                continue
            if isinstance(rec, dict) and "ev" in rec:
                events.append(rec)
            elif isinstance(rec, dict):
                logs += 1
            else:
                torn += 1
    return events, logs, torn


def pair(events, min_tokens, tokens_halflife, min_samples, tokens_est_fixed, sigma,
         max_sens, cache_reserve=K_CACHE_RESERVE_S, warm_penalty=K_WARM_PENALTY):
    """Match starts to dones, replay tokens_est as the tier ran it, and collect the
    audit's one-way facts (probes, trust flips, fits, migrations)."""
    pending = defaultdict(list)          # session -> [(seq, start)] unmatched
    pairs, attempts_unseen, unstamped, done_no_start = [], 0, 0, 0
    not_invertible = Counter()
    probes = defaultdict(lambda: {"ok": 0, "fail": 0, "tps": [], "err": Counter()})
    trust, fits, migrations = [], [], []
    gen_len = GenLenEwma(tokens_halflife, min_samples)  # the tier's own EWMA, replayed
    holder = {}                          # backend -> (t, session): §7.1 warm_holder

    for rec in events:
        ev = rec["ev"]
        # The warm-slot reservation (§7.1) is per BACKEND, and its holder is whichever
        # session most recently ADMITTED or RELEASED there — which is exactly what a
        # `start` and a `done` record ARE. The score is stamped with the penalty
        # already multiplied in and never with the factor, so this reconstruction is
        # the only way a reader can tell a rate belief from a cache reservation.
        if ev in ("start", "done") and rec.get("backend") is not None:
            at, be = parse_ts(rec), rec["backend"]
            if at is not None:
                if ev == "start":
                    prior = holder.get(be)
                    if prior is None:
                        # A box may have held a session before the log opened.
                        rec["_warm"], rec["_warm_age"] = "unknown", None
                    elif prior[1] == rec.get("session"):
                        rec["_warm"], rec["_warm_age"] = "own", at - prior[0]
                    else:
                        age = at - prior[0]
                        # --cache-reserve 0 on the proxy means NO reservation at all
                        # (the factor is 1.0 regardless of age), so "held" must never
                        # fire there — not even for a placement in the same second.
                        in_window = cache_reserve > 0.0 and age <= cache_reserve
                        rec["_warm"] = "held" if in_window else "expired"
                        rec["_warm_age"] = age
                holder[be] = (at, rec.get("session"))
        if ev == "start":
            pending[rec.get("session", "")].append((rec.get("seq", 0), rec))
        elif ev == "done":
            # tokens_est is the tier's generated-length EWMA AT DECISION time, so it is
            # read here BEFORE this completion enters it, never from the future. The
            # completion's timestamp stands in for the admit's: against a 600 s
            # half-life the two are the same number, and a whole second of skew moves
            # the blend by ~0.1%.
            est = tokens_est_fixed
            if est is None:
                est = gen_len.value()
            # Ingested whether or not this report keeps the row: the tier prices from
            # EVERY completion, including the short ones --min-tokens drops out of the
            # tables, so a fleet of 8-token holds really does run on tokens_est ≈ 8.
            gen_len.update(float(rec.get("tokens") or 0.0), parse_ts(rec))
            sess = rec.get("session", "")
            queue = pending.get(sess, [])
            # A retried request stamps one start per ATTEMPT and completes once
            # (§7.3): the attempt that completed is the one whose backend matches
            # the done. The others are real work that produced no measurement —
            # counted, then dropped, never silently.
            chosen = None
            for i in range(len(queue) - 1, -1, -1):
                if queue[i][1].get("backend") == rec.get("backend"):
                    chosen = i
                    break
            if chosen is None:
                # No start on this backend: a tier that stamps nothing, or a path
                # that emitted no start. No prediction exists to check.
                for _, st in queue:
                    if not st.get("tune"):
                        unstamped += 1
                queue.clear()
                done_no_start += 1
                continue
            _, start = queue.pop(chosen)
            for _, dropped in queue:
                attempts_unseen += 1
                if not dropped.get("tune"):
                    unstamped += 1
            queue.clear()
            if not start.get("tune"):
                continue
            # No honest realized rate on an aborted or failed request, and none on
            # a completion too short to measure — the gate perf applies to samples
            # (§7.1): a 3-token answer measures nothing.
            if rec.get("client_aborted") or rec.get("upstream_failed"):
                continue
            if int(rec.get("status") or 0) // 100 != 2:
                continue
            tokens = int(rec.get("tokens") or 0)
            if tokens < min_tokens or float(rec.get("tps") or 0.0) <= 0:
                continue
            p = Pair(start, rec, est, sigma, max_sens, warm_penalty)
            if p.believed is None:
                not_invertible[p.why_no_belief] += 1
            else:
                pairs.append(p)
        elif ev == "probe":
            be = rec.get("backend", "?")
            if rec.get("ok"):
                probes[be]["ok"] += 1
                probes[be]["tps"].append(float(rec.get("tps") or 0.0))
                # A probe is ingested through the SAME PerfModel::ingest as a client
                # completion (main.cpp), so its 32 tokens are in tokens_est too. Omit
                # them and a probe-heavy idle fleet reads as pricing longer turns than
                # the tier thought it was pricing.
                gen_len.update(float(rec.get("tokens") or 0.0), parse_ts(rec))
            else:
                probes[be]["fail"] += 1
                probes[be]["err"][str(rec.get("err", ""))[:72]] += 1
        elif ev == "trust":
            trust.append(rec)
        elif ev == "fit":
            fits.append(rec)
        elif ev == "migrate":
            migrations.append(rec)

    for queue in pending.values():        # in flight at EOF, or hung up
        for _, st in queue:
            attempts_unseen += 1
            if not st.get("tune"):
                unstamped += 1
    return (pairs, probes, trust, fits, migrations, attempts_unseen, unstamped,
            done_no_start, not_invertible, gen_len)


def group_stats(pairs, key, admit_key=False):
    """Believed-bound vs realized, per group. `floor` is the raw price as stamped;
    `believed` is what it becomes once the warm-reservation factor is divided out and
    the box's own reported prefill subtracted. It stays a LOWER bound on the rate, so
    believed ≥ floor holds once the rows are penalty-free, and a ratio above 1.00
    needs no caveat. `held` is the share of rows that were penalty-priced: a group at
    100% is one whose floor says nothing about the rate under it. `bin_match`, when
    the grouping IS admit-k, is the share of the group's rows whose rate the tier
    binned at that same k — the only rows that are this bin's evidence (perf.md §3)."""
    groups = defaultdict(list)
    for p in pairs:
        groups[key(p)].append(p)
    rows = []
    for name in sorted(groups, key=lambda x: (isinstance(x, str), x)):
        g = groups[name]
        ratios = [p.believed / p.tps for p in g]
        rows.append({"group": name, "n": len(g),
                     "floor": med(p.price for p in g),
                     "believed": med(p.believed for p in g),
                     "real": med(p.tps for p in g),
                     "ratio": med(ratios),
                     "held": 100.0 * sum(1 for p in g if p.penalty != 1.0) / len(g),
                     "bin_match": (100.0 * sum(1 for p in g if p.lived_k == name) / len(g)
                                   if admit_key else None),
                     "p10": pctl(ratios, 0.10), "p90": pctl(ratios, 0.90)})
    return rows


def windows(pairs, count):
    """Split into up to `count` buckets, by time when time can tell them apart
    and by COUNT when it cannot. The mode is printed, because a window is a claim
    about a period and the reader is owed to know which kind they got."""
    if len(pairs) < 2:
        return []
    times = [p.t_end for p in pairs if p.t_end is not None]
    span = (max(times) - min(times)) if len(times) == len(pairs) else 0.0
    out = []
    if len(pairs) >= 2 * count and span >= count:
        lo, step = min(times), span / count
        buckets = defaultdict(list)
        for p in pairs:
            buckets[min(count - 1, int((p.t_end - lo) / step))].append(p)
        for i in sorted(buckets):
            g = buckets[i]
            r = [p.believed / p.tps for p in g]
            out.append({"label": f"+{i * step:.0f}s", "mode": "time", "n": len(g),
                        "floor": med(p.price for p in g),
                        "believed": med(p.believed for p in g),
                        "real": med(p.tps for p in g), "ratio": med(r),
                        "held": 100.0 * sum(1 for p in g if p.penalty != 1.0) / len(g),
                        "lo": pctl(r, 0.10), "hi": pctl(r, 0.90)})
    else:
        step = max(1, len(pairs) // count)
        for i in range(0, len(pairs), step):
            g = pairs[i:i + step]
            r = [p.believed / p.tps for p in g]
            out.append({"label": f"#{i + 1}-{i + len(g)}", "mode": "count",
                        "n": len(g), "believed": med(p.believed for p in g),
                        "real": med(p.tps for p in g), "ratio": med(r),
                        "held": 100.0 * sum(1 for p in g if p.penalty != 1.0) / len(g),
                        "lo": pctl(r, 0.10), "hi": pctl(r, 0.90)})
    return out if len(out) >= 2 else []


def verdict(ratio_, n, thin):
    """Direction named from the TUNER's side — its belief was wrong, and which
    way decides whether placement over- or under-committed to the box — with the
    sample size in the sentence, because a bias read off 4 requests is a story.

    `ratio_` is a LOWER bound on believed÷real, so the two directions are not
    symmetric: above 1 is a finding, below it is an observation with an alibi.
    """
    if ratio_ is None:
        return "no pairs"
    if n < thin:
        return f"only {n} pair(s): too few to read a bias"
    if ratio_ > 1.10:
        return "OVER-confident AT LEAST this much (the true belief is higher)"
    if ratio_ > 0.95:
        return "consistent with the box"
    if ratio_ < 0.90:
        return "bound below the box — invisible prefill/queue or a true under-call"
    return f"mildly under the box ({(ratio_ - 1) * 100:+.0f}%)"


def trend_words(suggest, first, last, n=0, thin=8):
    """Converging, diverging or settled: the sentence that decides whether a
    pooled bias is a fact about the estimator or a record of it learning.

    A trend needs enough SAMPLES PER WINDOW to survive one slow request, so a thin
    box is told to stay quiet: three windows over six completions is three medians of
    two requests each, and calling that "losing touch" is the tool inventing a story.
    """
    if first is None or last is None or first is last:
        return "too few pairs to see a trend"
    if n < 3 * thin:
        return (f"unreadable on {n} pair(s): ~{max(1, n // 3)} per window. "
                f"Judge the pooled\n  numbers, or drive more traffic "
                f"(scripts/load-gen.py) to fill the windows")
    if abs(last - 1.0) <= 0.05 and abs(first - 1.0) > 0.10:
        return ("CONVERGING: the ratio reached 1.00, so the pooled numbers below are\n"
                f"  the estimate's own education, not its bias. Judge the tail: {suggest}")
    if abs(last - 1.0) > abs(first - 1.0) + 0.10:
        return "DIVERGING: the ratio moved AWAY from 1.00 — the belief is losing touch"
    if abs(last - first) <= 0.10:
        return "settled: read the pooled numbers below as a standing bias"
    return "still moving — the pooled numbers mix two regimes; judge the last window"


def table(headers, rows, aligns):
    widths = [len(h) for h in headers]
    for r in rows:
        for i, c in enumerate(r):
            widths[i] = max(widths[i], len(str(c)))
    def line(cells):
        return "  ".join(str(c).rjust(w) if a == "r" else str(c).ljust(w)
                         for c, w, a in zip(cells, widths, aligns)).rstrip()
    out = [line(headers), line(["-" * w for w in widths])]
    out += [line(r) for r in rows]
    return "\n".join("  " + l for l in out)


def main():
    ap = argparse.ArgumentParser(
        description="Check --tune=measured's beliefs against realized rates from the "
                    "JSONL audit stream. §7.1's score prices the whole TURN, so the "
                    "tool bounds the decode rate it implies rather than comparing a "
                    "turn rate to a decode rate.",
        formatter_class=argparse.RawDescriptionHelpFormatter,
        epilog="Both numbers come from the backend's own timings, so a ratio near 1 "
               "validates the tuner against the box's accounting — not that the box is "
               "fast. The absolute check is a benchmark run direct against the backend "
               "while the fleet is quiet.")
    ap.add_argument("log", help="JSONL stream (llmp --log-json output)")
    ap.add_argument("--backend", help="restrict the analysis to one backend")
    ap.add_argument("--last", type=float, default=0.0, metavar="SEC",
                    help="only requests finishing in the last SEC of the log")
    ap.add_argument("--min-tokens", type=int, default=20, metavar="N",
                    help="drop completions shorter than this (default 20: the gate "
                         "perf applies — a 3-token answer measures nothing)")
    ap.add_argument("--thin", type=int, default=8, metavar="N",
                    help="sample size below which a bias is reported but not judged")
    ap.add_argument("--windows", type=int, default=5, metavar="N",
                    help="buckets for the trend table (default 5)")
    ap.add_argument("--tokens-halflife", type=float, default=K_TOKENS_HALFLIFE_S,
                    metavar="S",
                    help="the generated-length EWMA's half-life in seconds, mirrored\n"
                         f"  from perf's Config (default {K_TOKENS_HALFLIFE_S:.0f}; 0 makes\n"
                         "  every sample the whole estimate)")
    ap.add_argument("--min-samples", type=int, default=K_MIN_SAMPLES, metavar="N",
                    help="samples before tokens_est stops being the cold default of\n"
                         f"  {K_DEFAULT_TOKENS_EST:.0f}, mirrored from perf's Config "
                         f"(default {K_MIN_SAMPLES})")
    ap.add_argument("--tokens-est", type=float, default=None, metavar="N",
                    help=f"assert tokens_est instead of replaying the EWMA (llmp's own "
                         f"cold default is {K_DEFAULT_TOKENS_EST:.0f})")
    ap.add_argument("--max-sensitivity", type=float, default=0.5, metavar="S",
                    help="keep a believed-rate row only while an error in tokens_est "
                         "moves it by at most this\n  multiple: 0.5 means a 20%% length "
                         "error shifts the bound under 10%%. Raise it to keep rows\n  "
                         "whose turns were mostly prefill (their bounds are then near "
                         "the division-by-nothing);\n  0 keeps only rows that prefilled "
                         "nothing (the bound is then just the price)")
    ap.add_argument("--sigma", type=float, default=None, metavar="S",
                    help="divide the tier's exp(C·σ) optimism out of belief-priced "
                         "scores, using σ from /stats measured.sigma_log; without it "
                         "those rows read HIGH by exp(%s·σ)" % K_OPTIMISM_C)
    ap.add_argument("--cache-reserve", type=float, default=K_CACHE_RESERVE_S,
                    metavar="SEC", help=f"the proxy's --cache-reserve (default "
                    f"{K_CACHE_RESERVE_S:.0f}): a box stays reserved to the session that\n"
                    "  last used it for this long, and everyone else's score is penalized")
    ap.add_argument("--warm-penalty", type=float, default=K_WARM_PENALTY, metavar="F",
                    help=f"the proxy's --warm-penalty (default {K_WARM_PENALTY}): the "
                         "factor on the\n  score while another session holds that box. "
                         "1.0 turns the correction\n  off and prints the stamped price as "
                         "the belief, which is what a\n  busy fleet will read as a "
                         f"≈{1.0 / K_WARM_PENALTY:.0f}× under-call")
    ap.add_argument("--json", action="store_true", help="machine-readable output")
    args = ap.parse_args()
    if args.warm_penalty <= 0.0:
        # Dividing by a zero penalty is not "no penalty", it is a crash or a NaN
        # table, and an operator reaching for 0 means "turn this off".
        ap.error("--warm-penalty must be > 0 (use 1.0 to disable the correction)")

    try:
        events, log_lines, torn = load(args.log)
    except OSError as exc:
        print(f"tune-check: cannot read {args.log}: {exc}", file=sys.stderr)
        return 2

    (pairs, probes, trust, fits, migrations, attempts_unseen, unstamped,
     done_no_start, not_invertible, gen_len) = pair(
        events, args.min_tokens, args.tokens_halflife, max(1, args.min_samples),
        args.tokens_est, args.sigma, max(0.0, args.max_sensitivity),
        max(0.0, args.cache_reserve), args.warm_penalty)

    if args.backend:
        pairs = [p for p in pairs if p.backend == args.backend]
        probes = {k: v for k, v in probes.items() if k == args.backend}
    if args.last > 0 and pairs:
        hi = max((p.t_end or 0.0) for p in pairs)
        pairs = [p for p in pairs if (p.t_end or 0.0) >= hi - args.last]

    stamped = sum(1 for r in events if r.get("ev") == "start" and r.get("tune"))

    if not pairs:
        if not stamped:
            print(f"tune-check: {args.log} holds no measured-tier audit records.",
                  file=sys.stderr)
            print("  A `start` record carries a `tune` object ONLY at --tune=measured AND\n"
                  "  --log-json. Lower tiers emit none by design (the tier freeze): below\n"
                  "  the tuner there is nothing to audit.", file=sys.stderr)
        else:
            print(f"tune-check: {args.log} yields no usable placement↔completion pair.",
                  file=sys.stderr)
            print(f"  {stamped} stamped placement(s); {attempts_unseen} never completed "
                  "(retry/abort/in flight);\n  "
                  f"{sum(not_invertible.values())} with no recoverable belief "
                  f"({', '.join(f'{k}: {v}' for k, v in not_invertible.items()) or '—'}).\n"
                  "  A pair needs a 2xx done with tps>0 and tokens>="
                  f"{args.min_tokens} on the same backend.", file=sys.stderr)
        return 1

    # The trend, computed once per box and rendered two ways. Per box, because a
    # fleet-level ratio is a MIX: it moves when the busy hour moves to different
    # hardware, with no belief moving anywhere.
    lo_all = min((p.t_end for p in pairs if p.t_end is not None), default=None)
    hi_all = max((p.t_end for p in pairs if p.t_end is not None), default=None)
    suggest = (f"--last {max(1, int((hi_all - lo_all) / 2))}"
               if lo_all is not None and hi_all is not None and hi_all > lo_all
               else "the box's last window")
    trends = []
    for be in sorted({p.backend for p in pairs}):
        g = sorted((p for p in pairs if p.backend == be), key=lambda p: p.t_end or 0.0)
        w = windows(g, max(2, min(args.windows, len(g) // 2))) if len(g) >= 4 else []
        trends.append({"backend": be, "n": len(g), "windows": w,
                       "held": 100.0 * sum(1 for x in g if x.penalty != 1.0) / len(g),
                       "trend": trend_words(suggest, w[0]["ratio"], w[-1]["ratio"],
                                            len(g), args.thin)
                       if len(w) >= 2 else "too few pairs for a trend"})

    held = sum(1 for p in pairs if p.penalty != 1.0)
    unk = sum(1 for p in pairs if p.warm_state == "unknown")

    if args.json:
        print(json.dumps({
            "log": args.log, "events": len(events), "log_records": log_lines,
            "torn_records": torn, "stamped_starts": stamped, "pairs": len(pairs),
            "attempts_without_completion": attempts_unseen,
            "not_invertible": dict(not_invertible),
            "sigma": args.sigma, "tokens_est": args.tokens_est,
            # What the tier actually priced with, when the reader replayed it instead
            # of being told: a machine re-deriving `believed` needs the same number,
            # including the stretch where it was still the 128 cold default.
            "tokens_est_replayed": None if args.tokens_est else {
                "samples_absorbed": gen_len.samples,
                "half_life_s": args.tokens_halflife, "min_samples": args.min_samples,
                "gate_opened_at": gen_len.first_hot, "final": gen_len.slow,
                "cold_default": K_DEFAULT_TOKENS_EST},
            "warm_penalty": args.warm_penalty, "cache_reserve_s": args.cache_reserve,
            "pairs_penalty_priced": held, "pairs_holder_unknown": unk,
            "decode_by_backend": group_stats(pairs, lambda p: p.backend),
            "pairs_kept": sum(1 for p in pairs if p.keep),
            "log_prices_keeps": any(p.tune_has_keep for p in pairs),
            "decode_by_kind": group_stats(pairs, lambda p: "kept" if p.keep
                                          else "chosen"),
            "decode_by_via": group_stats(pairs, lambda p: p.via),
            "decode_by_k": group_stats(pairs, lambda p: p.k_admit, True),
            "decode_by_lived_k": group_stats(pairs, lambda p: p.lived_k),
            "trend": trends,
            "probes": {k: {"ok": v["ok"], "fail": v["fail"],
                           "tps_median": med(v["tps"]),
                           "tps_recent": med(recent(v["tps"]))}
                       for k, v in probes.items()},
        }, indent=2))
        return 0

    ts = [p.t for p in pairs if p.t is not None]
    te = [p.t_end for p in pairs if p.t_end is not None]
    span = f" · span {max(te) - min(ts):.0f} s" if ts and te else ""
    print(f"tune-check {args.log}")
    print(f"  {len(events)} events (+{log_lines} log records, {torn} torn) · {stamped} "
          f"stamped placement(s) · {len(pairs)} paired{span}")
    if args.tokens_est:
        print(f"  tokens_est asserted: {args.tokens_est:.0f} (the tier's own cold default "
              f"is {K_DEFAULT_TOKENS_EST:.0f}); median paired completion "
              f"{fmt(med(p.tokens for p in pairs), 0)}")
    else:
        gate = (f"the gate opened at {gen_len.first_hot:.0f} tokens"
                if gen_len.first_hot is not None
                else f"never hot: the tier priced EVERY decision here with the "
                     f"{K_DEFAULT_TOKENS_EST:.0f} default")
        print(f"  tokens_est replayed from the tier's own EWMA (half-life "
              f"{args.tokens_halflife:.0f} s, {K_DEFAULT_TOKENS_EST:.0f} until "
              f"{args.min_samples} samples, fed by every completion AND every probe): "
              f"{gen_len.samples} absorbed, {gate}, now {fmt(gen_len.slow, 0)}"
              f"; median paired completion {fmt(med(p.tokens for p in pairs), 0)}")
    if args.sigma:
        print(f"  optimism divided out of belief-priced rows: exp({K_OPTIMISM_C}·"
              f"{args.sigma}) = {math.exp(K_OPTIMISM_C * args.sigma):.3f}")
    else:
        print(f"  belief-priced rows still carry the tier's optimism multiplier "
              f"exp({K_OPTIMISM_C}·σ): they read HIGH by that factor")
    if args.warm_penalty == 1.0:
        print("  warm-reservation correction OFF (--warm-penalty 1): every number below is\n"
              "  the STAMPED score against a decode rate, so on a fleet where sessions\n"
              "  share boxes the reservation factor is inside the ratio, not the belief")
    else:
        print(f"  warm reservation reconstructed from the log's own placements: "
              f"{held}/{len(pairs)}\n  pair(s) were scored ×{args.warm_penalty:g} "
              f"(another session held that box within "
              f"{args.cache_reserve:.0f} s) and that factor\n  is divided out before any "
              f"belief is inferred"
              + (f"; {unk} placement(s) sit on a box whose holder\n"
                 f"  predates the log, so they stay uncorrected." if unk else "."))
    if any(p.tune_has_keep for p in pairs):
        kept = sum(1 for p in pairs if p.keep)
        print(f"  {kept}/{len(pairs)} pair(s) were a KEPT binding: priced by the score,"
              f" never chosen" + (", so every row below was a competition" if not kept
                                  else "\n  (those rows carry no runner-up and no baseline,"
                                       " so they cannot appear in QUOTED)"))
    else:
        print("  this log's build priced only CHOSEN placements: a kept binding emitted\n"
              "  no tune record at all, so a prefix-caching fleet's heavy traffic is\n"
              "  missing below — never written, not measured and found unremarkable")
    if not_invertible:
        print("  no belief recoverable for "
              + ", ".join(f"{v} row(s) whose {k}" for k, v in sorted(not_invertible.items()))
              + " — the bound would be a division by almost nothing there, so those "
                "rows are\n  counted and left out (see --max-sensitivity)")
    if attempts_unseen or done_no_start or unstamped:
        print(f"  not paired: {attempts_unseen} stamped attempt(s) without a completion "
              f"(retry/abort/in flight) · {done_no_start} done(s) with no stamped start · "
              f"{unstamped} unstamped start(s)")

    hdr = ["group", "n", "price floor", "believed tok/s", "real tok/s",
           "believed/real", "p10", "p90", "held", "bin=", "reading"]
    al = ["l", "r", "r", "r", "r", "r", "r", "r", "r", "r", "l"]

    print("\nOVER TIME — believed÷realized in windows across each box's OWN pairs,\n"
          "earliest first. Read this BEFORE the pooled tables, for two reasons. A\n"
          "belief LEARNS, so a log holding a cold start averages the estimate's own\n"
          "education into its bias. And a fleet-level ratio is a MIX: it moves when\n"
          "the busy hour moves to different hardware, with no belief moving at all.")
    print(table(["backend", "n", "believed/real across the log", "held", "trend"],
                [[t["backend"], t["n"],
                  " ".join(fmt(x["ratio"], 2) + ("" if x["mode"] == "time" else "*")
                           for x in t["windows"]) or "—",
                  f"{t['held']:.0f}%", t["trend"]] for t in trends],
                ["l", "r", "l", "r", "l"]))
    if any(x["mode"] == "count" for t in trends for x in t["windows"]):
        print("  (* = that box's pairs share fewer distinct seconds than there are\n"
              "  windows, so its row is ordered by arrival, not by time)")

    for title, key, note, admit in (
            ("DECODE-LEVEL — by backend", lambda p: p.backend,
             "  `price floor` is the score as STAMPED, reservation factor still inside\n"
             "  it; `believed` is what it becomes once that factor is divided out and\n"
             "  the box's own reported prefill is taken back out. Both are LOWER\n"
             "  bounds, so over 1.00 is a finding and under it is not yet one. `held` is\n"
             "  the share of rows the reservation was applied to: a group at 100% is one\n"
             "  whose floor says nothing about the rate under it. `bin=` is only\n"
             "  meaningful per-k (— here). Every k and moment pooled — read OVER TIME\n"
             "  and the k tables before this one.", False),
             ("DECODE-LEVEL — by what the admit was (choice vs kept binding)",
              lambda p: "kept" if p.keep else "chosen",
              "  A CHOSEN row is placement picking a box. A KEPT row is a session\n"
              "  admitted back to the box its binding already pointed at, billed at that\n"
              "  box's current score with nothing competed against. Most of a\n"
              "  prefix-caching fleet's requests are kept, so this row is the one that\n"
              "  describes what the fleet is actually charged — and it is the row an older\n"
              "  build's log cannot show at all, because a keep wrote nothing. Kept rows\n"
              "  stamp no runner-up, so they never appear in QUOTED; and a binding is a\n"
              "  promise that this session's cache is on that box, so a KEPT row marked\n"
              "  held says something specific rather than statistical: another session's\n"
              "  admit or release was the most recent thing that box did.", False),
            ("DECODE-LEVEL — by what sourced the rate (tune.via)", lambda p: p.via,
             "  hot = a k-bin with enough samples (so the row measures the EWMA's\n"
             "  RECENCY, both sides being the same field); belief = the posterior, the\n"
             "  fusion under test; prior = the operator's speed= hint at 1/k, so that\n"
             "  row is the HINT under test, not the tuner. Only belief rows carry the\n"
             "  exp(C·σ) optimism, which is why --sigma moves this table's belief row\n"
             "  and must leave a hot row alone: that row IS the box's own number.", False),
            ("DECODE-LEVEL — by concurrency at admit (k_admit)", lambda p: p.k_admit,
             "  k=1 is the LEVEL test; k>1 is the CURVE test. A k=1 match with a k>1\n"
             "  miss means a fitted α is wrong, not the solo rate. `bin=` = the share of\n"
             "  this group the tier binned at THIS k, i.e. how much of it really is bin k.\n"
             "  Placement prices at admit-k but credits a completion to mean(admit,\n"
             "  release), so a row mixes turns the next request was priced as k with turns\n"
             "  that moved and earned their rate at another occupancy: read a low-`bin=`\n"
             "  row WITH the table below and let the two agree before blaming α. A\n"
             "  finding that survives both is not the grouping talking.", True),
            ("DECODE-LEVEL — by the bin the tier wrote (mean of k_admit, k_end)",
             lambda p: p.lived_k,
             "  The turns whose rates BECAME each bin: grouped the way perf.cpp bins a\n"
             "  sample, so this is the population a bin's EWMA is made of. Its rows were\n"
             "  priced at their own admit-k, so this is not the bin's price against its\n"
             "  samples — it is the bin's samples against whatever they were charged. Two\n"
             "  tables on purpose: where they agree the k verdict is real, and where they\n"
             "  disagree the gap is how much of a crowded box's belief came from turns\n"
             "  that drained into the bin (reading fast) or crowded out of it (reading\n"
             "  slow).",
             False)):
        print(f"\n{title}")
        print(note)
        print(table(hdr, [[r["group"], r["n"], fmt(r["floor"]), fmt(r["believed"]),
                           fmt(r["real"]), fmt(r["ratio"], 2), fmt(r["p10"], 2),
                           fmt(r["p90"], 2), f"{r['held']:.0f}%",
                           "—" if r["bin_match"] is None else f"{r['bin_match']:.0f}%",
                           verdict(r["ratio"], r["n"], args.thin)]
                          for r in group_stats(pairs, key, admit)], al))

    solo = [p for p in pairs if p.k_admit == 1 and p.k_end == 1]
    if probes or solo:
        print("\nPRICE vs OBSERVED — three instruments on the same quantity, the box's")
        print("solo decode rate: a probe measures it on an IDLE box, a k_admit==k_end==1")
        print("completion measures it under real load, and `believed` is what placement")
        print("was charged (a lower bound, as above). The probe/solo column needs no")
        print("inference at all: it is the quiet box against the busy one, and it is the")
        print("column to trust first. believed/obs under 1 says placement pays for a box")
        print("on credit it no longer needs — the speed= prior, a thin history, the")
        print("half-life, or invisible prefill. Recent = each box's last third.")
        rows = []
        for be in sorted({p.backend for p in pairs} | set(probes)):
            g = [p for p in pairs if p.backend == be and p.k_admit == 1]
            g.sort(key=lambda p: p.t_end or 0.0)
            pt = probes.get(be, {}).get("tps", [])
            pm, sm = med(recent(pt)), med(recent(p.tps for p in solo if p.backend == be))
            obs = [v for v in (pm, sm) if v]
            om = med(obs) if obs else None
            bel = med(recent(p.believed for p in g))
            rows.append([be, len(pt), fmt(pm), len([p for p in solo if p.backend == be]),
                         fmt(sm), fmt(ratio(sm, pm), 2), fmt(bel),
                         fmt(ratio(bel, om), 2)])
        print(table(["backend", "probes", "probe tok/s", "solo reqs", "solo tok/s",
                     "solo/probe", "believed tok/s", "believed/obs"], rows,
                    ["l", "r", "r", "r", "r", "r", "r", "r"]))
        for be, err, n in sorted(((b, e, c) for b, v in probes.items()
                                  for e, c in v["err"].items() if c), key=lambda x: -x[2]):
            print(f"    {be}: {n} probe failure(s): {err}")

    by_bk = defaultdict(list)
    for p in pairs:
        by_bk[(p.backend, p.k_admit)].append(p)
    if any(k[1] >= 2 for k in by_bk):
        print("\nTHE CURVE — measured from REALIZED rates only, so nothing here is\n"
              "inferred: per backend, the per-stream rate at k relative to that box's\n"
              "own k=1 rate is r(k), and α̂ = −ln r(k) ÷ ln k is the exponent the box\n"
              "actually runs at. The tier's last published fit for the same box is\n"
              "beside it (from the log's own `fit` records), which makes this the one\n"
              "table that can say the CURVE is wrong rather than the level. Three\n"
              "honest limits: the knot (the k where the fit switches from α¹ to α²) is\n"
              "not in the log, so a row past it is comparing α̂ to the wrong exponent;\n"
              "this table groups by k_admit while the tier's fit describes bins\n"
              "binned at mean(admit, release), so part of any disagreement belongs to\n"
              "that gap and not to the exponent — the lived-k table above\n"
              "is the like-for-like one;\n"
              "and r(k) averages over requests that did not overlap perfectly, so k=2\n"
              "measured on a box that was briefly at k=3 reads low.")
        rows = []
        for be in sorted({b for b, _ in by_bk}):
            base = med(p.tps for p in by_bk.get((be, 1), []))
            ff = [f for f in fits if f.get("backend") == be]
            a1 = ff[-1].get("a1") if (ff and ff[-1].get("fitted")) else None
            shown = fmt(a1, 2) if a1 is not None else ("1/k" if ff else "—")

            def read(ah):
                if ah is None:
                    return "no k=1 baseline for this box"
                if a1 is None:
                    return "unfitted (tier prices 1/k): α̂ is the number to look at"
                if ah - a1 > 0.2:
                    return "curve too FLAT: the box loses more to k than fitted"
                if a1 - ah > 0.2:
                    return "curve too STEEP: the box loses less to k than fitted"
                return "α matches the fit"

            for (b, k), g in sorted(by_bk.items()):
                if b != be or k < 2:
                    continue
                rr_ = ratio(med(p.tps for p in g), base)
                ah = -math.log(rr_) / math.log(k) if rr_ and rr_ > 0 else None
                rows.append([be, k, len(g), fmt(rr_, 2), fmt(ah, 2), shown, read(ah)])
        if rows:
            print(table(["backend", "k", "n", "real r(k)", "α̂ from traffic",
                         "fitted α¹", "reading"], rows,
                        ["l", "r", "r", "r", "r", "r", "l"]))
        else:
            print("  no box ran at two different k values in this log, so the curve is\n"
                  "  unobservable here — it is not wrong, it is unseen.")

    honest = [p for p in pairs if p.dur_ms > 0]
    print("\nTURN-LEVEL — the cross-check that needs no inversion: the score (reservation")
    print("factor divided out, same as DECODE-LEVEL) against tokens÷dur_ms, both the whole")
    print("turn. If DECODE-LEVEL and this disagree, what remains invisible to the inversion")
    print("is queue wait and the prefill charge — and since decision #41 the measured tier")
    print("holds a FITTED floor and rate there, not a constant to doubt: /stats perf.prefill")
    print("(floor_ms/n/fitted) is what the tier charged, and scripts/prefill-fit.py run on")
    print("this same JSONL is what the box spent. Neither is stamped per turn, so no table")
    print("here quotes either — and a constant the tier did not hold is not evidence.")
    if len(honest) >= 2:
        rows = []
        for be in sorted({p.backend for p in honest}):
            g = [p for p in honest if p.backend == be]
            turn = med(p.tokens / (p.dur_ms / 1000.0) for p in g)
            rows.append([be, len(g), fmt(med(p.score for p in g)), fmt(turn),
                         fmt(ratio(med(p.score for p in g), turn), 2)])
        print(table(["backend", "n", "score tok/s", "turn tok/s", "score/turn"], rows,
                    ["l", "r", "r", "r", "r"]))
    else:
        print(f"  skipped: {len(honest)} of {len(pairs)} pairs carry a nonzero dur_ms. A")
        print("  mock that answers without pacing reports dur_ms≈0, so wall clock is not")
        print("  a measurement here — this table needs a real backend.")

    hint = [p for p in pairs if p.alt_hint]
    rr = [p for p in pairs if p.alt_rr]
    if hint or rr:
        print("\nQUOTED, NOT BILLED — what the same requests were worth in the boxes the")
        print("naive policies would have chosen, priced by the scores that decided. The")
        print("tier's own beliefs price those worlds, so read it as indicative; both")
        print("sides are QUOTED AS BILLED, reservation factor still inside (which box")
        print("held whose cache offline is unknowable for a candidate that never ran).")
        print("The model-free fact is the last column: how often it WOULD have differed.")
        rows = []
        if hint:
            rows.append(["hint argmax", len(hint), fmt(med(p.price for p in hint)),
                         fmt(med(p.alt_hint for p in hint)),
                         sum(1 for p in hint if p.div_hint)])
        if rr:
            rows.append(["round-robin", len(rr), fmt(med(p.price for p in rr)),
                         fmt(med(p.alt_rr for p in rr)), sum(1 for p in rr if p.div_rr)])
        print(table(["alternative", "requests", "chosen tok/s", "alt tok/s",
                     "would have differed"], rows, ["l", "r", "r", "r", "r"]))

    if trust or fits or migrations:
        print("\nThe tier's own actions on this log:")
        for be in sorted({t.get("backend", "?") for t in trust}):
            ups = sum(1 for t in trust if t.get("backend") == be and t.get("trusted"))
            lost = sum(1 for t in trust if t.get("backend") == be and not t.get("trusted"))
            print(f"    trust   {be}: {ups} up, {lost} lost")
        for be in sorted({f.get("backend", "?") for f in fits}):
            ff = [f for f in fits if f.get("backend") == be]
            last = ff[-1]
            shape = (f"a1={fmt(last.get('a1'), 2)} a2={fmt(last.get('a2'), 2)}"
                     if last.get("fitted") else "unfitted (1/k)")
            print(f"    fit     {be}: {len(ff)} change(s), now {shape}")
        if migrations:
            print(f"    migrate {len(migrations)} move(s): "
                  + ", ".join(sorted({f"{m.get('from')}→{m.get('to')}"
                                      for m in migrations})))

    print("\nBoth sides come from the backend's own timings, so a ratio near 1.00 says")
    print("the tuner tracks the box's accounting — not that the box is fast. For the")
    print("absolute check, benchmark one backend directly (sequential decodes while the")
    print("fleet is quiet) against /stats perf.backends[].measured.level_tps, and use")
    print("that same number as the σ for --sigma.")
    return 0


if __name__ == "__main__":
    sys.exit(main())
