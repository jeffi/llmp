#pragma once
#include <cstdint>

#include <llmp/util/time.hpp>

namespace llmp::status {

// ---------------------------------------------------------------------------
// Throughput: load-average style tokens/s (v0.3 dashboard, llmp-spec §5.3).
//
// Token arrivals are folded into exponentially weighted windows and read back as
// a rate — the same construction as top's 1/5/15-minute load averages, i.e. an
// exponential kernel over the arrival process normalised by its own area:
//
//     rate(t) = ∫ tokens(τ) · e^-(t-τ)/T dτ / T
//
// Four properties are why this shape lives here rather than a sampled ring:
//
//   · NO TIMER. The kernel decays as a function of the instant READ, so nothing
//     has to tick for an idle fleet's rate to fall to zero, and a reader at any
//     cadence (SSE stream, 10 s poll, console, one curl) sees the value for its
//     own instant. llmp has no monitoring thread to do the ticking.
//   · EXACT FOR A STEADY FLEET. The integral above is R for any constant arrival
//     rate R, so a fleet doing a flat 10 tok/s reads 10.0 on every window —
//     not 9.4 because the estimator is slow, and not 40 because one SSE chunk
//     arrived early. The per-request estimate (BackendSnap::tps_now) is the one
//     that has to be noisy: it measures a single stream over a 2 s window and
//     dies with the stream, so a fleet's total of them steps on every request
//     that starts and finishes.
//   · LINEAR. The sum of the kernels of the parts is the kernel of the sum, so
//     the fleet figure is the sum of the per-backend figures — the two cannot
//     drift apart (pinned by test_throughput).
//   · READ-ONLY READS. avg() cannot change what the next reader sees.
//
// What it costs is honesty about latency: an average over the last minute
// answers "what is this fleet doing" up to a minute late. That is the trade top
// makes, and the dashboard keeps tps_now beside it for "this instant" and
// peak() for the other end of the same question.
// ---------------------------------------------------------------------------
class Throughput {
 public:
  // The three windows top reports, in seconds.
  static constexpr double kTau1 = 60.0;
  static constexpr double kTau5 = 300.0;
  static constexpr double kTau15 = 900.0;
  // The smoothing window the dashboard plots and puts on its headline: short
  // enough that a burst is on the screen the second it happens, long enough that
  // one 30-token SSE chunk is not a spike. (llmp throttles EvRequestProgress to
  // one event per second per request, so below ~10 s an average is smoothing a
  // handful of lumps rather than a rate.)
  static constexpr double kTauSmooth = 15.0;
  // "Peak tokens/s" is counted in one-second buckets because it is a
  // tokens-per-SECOND figure: a peak of whatever happened to be sampled would
  // report a chunk flush as a rate the backend never held.
  static constexpr double kPeakBucketS = 1.0;
  // The MEASURED window: whole seconds of arrivals, kept so a rate can be
  // counted rather than decayed. Its width is deliberately the same as
  // kTauSmooth: the two figures answer the same question by different means, and
  // two windows would only invite a reader to compare a rate with an estimate.
  static constexpr int kWinSeconds = 15;


  void add(util::TimePoint t, uint64_t tokens);

  // Tokens that arrived in the kWinSeconds COMPLETE seconds before `now`, over
  // kWinSeconds — the second `now` is standing in is left out because it has not
  // finished, which is what makes the divisor a constant instead of a fraction.
  // (Dividing the same buckets by "14 seconds plus how far into this one we are"
  // looks more current and is a trap: llmp's arrivals are one lump per second per
  // stream, so the open bucket is systematically empty and a flat 20 tok/s fleet
  // would sawtooth between 20 and 18.7 once a second — a comb on the graph, from
  // the meter's own bookkeeping.)
  //
  //   · EXACT for a steady rate, more exactly than the kernels: 15 whole seconds
  //     of a flat 10 tok/s reads 10.0000, with no settling time and no lump bias
  //     (the kernels read ~3% under on their shortest window, aggregate.cpp).
  //   · EXACTLY 0 once the fleet has been quiet for a window, where the kernels
  //     asymptote forever — 37% of a stopped fleet at one tau, 5% at three. That
  //     is what a load average is allowed to do and what a PLOT of "what happened"
  //     is not, which is the whole reason this figure exists next to them.
  //   · LINEAR, for a different reason than the kernels are: they are memoryless,
  //     this one keeps buckets. What saves it is that bucket ids are ABSOLUTE
  //     whole seconds, so one arrival lands in the same-numbered bucket of every
  //     meter and the sum of the per-backend windows IS the fleet's window.
  //     test_throughput pins that for the measured figure separately.
  //
  // What it costs is a second and a memory: an arrival becomes visible at the
  // next second boundary and leaves a window later (so a stopped fleet reads 0
  // within 16 s, not 15), and the meter remembers THAT MUCH and no more — 17
  // seconds of buckets, not a history. A kernel answers for any instant ever,
  // because it is memoryless; this one answers for the current window, which is
  // every instant llmp reads it at (a snapshot is taken at `now`, model.cpp).
  // Ask a busy meter for a value 17 seconds back and the buckets are gone, and it
  // reads 0 rather than the truth: the kernels beside it are the figures to read
  // history with. The lag is what a page refreshed once a second pays for
  // exactness; the tail was what it paid for memorylessness, and the tail was a
  // lie the operator had to know about.
  double win(util::TimePoint now) const;

  double smooth(util::TimePoint now) const { return avg(now, kTauSmooth); }
  double m1(util::TimePoint now) const { return avg(now, kTau1); }
  double m5(util::TimePoint now) const { return avg(now, kTau5); }
  double m15(util::TimePoint now) const { return avg(now, kTau15); }
  // Tokens/s over the window `tau_s`, at `now`. An instant at or before the
  // last arrival reads the undecayed sum — a reader never sees MORE than
  // arrived, whichever way its clock goes. A tau this meter does not keep reads
  // 0 rather than borrowing the nearest one: a wrong window is not a window.
  double avg(util::TimePoint now, double tau_s) const;

  // Highest one-second bucket since start. A FLOOR while the newest bucket is
  // still open: buckets are closed by the next arrival (nothing ticks here), so
  // the second a stream ends in is counted as tokens-per-bucket rather than
  // tokens-per-elapsed-second. Under-counting a peak needs a stream to stop
  // mid-second; overstating one needs only a flush, which is the common case.
  double peak() const;

 private:
  void advance(util::TimePoint t);
  static int slot_of(long long sec);  // whole_second → index into secs_

  // Σ n_i·e^-(t_last - t_i)/tau, the kernel of every arrival so far.
  struct Window {
    double tau;
    double w = 0.0;
  };
  Window wins_[4] = {{kTauSmooth, 0.0}, {kTau1, 0.0}, {kTau5, 0.0}, {kTau15, 0.0}};
  // Whole-second arrival buckets, indexed by absolute second (mod kWinSlots), for
  // win(). A slot whose stamp is not the second being looked at is empty: no
  // clearing pass and no timer, a stale bucket is simply never selected, and the
  // next arrival to that second reuses the slot. The window reads kWinSeconds
  // seconds and the open second is being written, so the ring holds both plus one
  // spare: writing the open second then cannot evict a second the window reads.
  static constexpr int kWinSlots = kWinSeconds + 2;
  struct WinBucket {
    long long sec = -1;  // floor(seconds since the clock's epoch), -1 = never used
    uint64_t tokens = 0;
  };
  WinBucket secs_[kWinSlots] = {};
  util::TimePoint last_{};
  bool seen_ = false;
  util::TimePoint bucket_{};
  uint64_t bucket_tokens_ = 0;
  bool bucket_open_ = false;
  double peak_ = 0.0;
};

// ---------------------------------------------------------------------------
// Totals: everything counted since llmp started, for one backend or the fleet.
//
// Fed by EvRequestDone — exactly one per request, streamed or not — which is
// what makes these EXACT where every rate on the page is an estimate. The
// counters chosen are the ones the request pipeline already resolves: the
// upstream's own prompt/cache token counts arrive in response timings, so this
// is bookkeeping, not sampling.
// ---------------------------------------------------------------------------
struct Totals {
  uint64_t requests = 0;
  // llama.cpp reports prompt and cache counters in its response `timings`, and
  // only when it sends timings at all. requests_timed is the denominator that
  // keeps tokens_in honest: a fleet that "saved $0" because no backend ever
  // reported a prompt count is a coverage gap, not a cheap fleet.
  uint64_t requests_timed = 0;
  // llama.cpp's `timings` prompt counters are SIBLINGS, not a part and a whole:
  // `prompt_n` is what the backend EVALUATED this turn and `cache_n` what it
  // served from its own KV cache — modules/perf.md §5, live-fleet validated, and
  // a warm turn reports `prompt_n = 0` (test_perf_observations pins that). So the
  // prompt the client SENT is their sum, and that is what `tokens_in` holds.
  // Dividing the cache by the evaluated count instead — the first version here —
  // is how a warm fleet printed a 3243% hit rate.
  uint64_t tokens_in = 0;       // prompt tokens asked for, requests_timed only
  uint64_t tokens_out = 0;      // completion tokens (SSE events while streaming)
  uint64_t tokens_cached = 0;   // subset of tokens_in: asked for, not recomputed
  // Mean time to the upstream response head, over requests whose head was seen.
  // The C8 fact set (llmp-spec §5.6) is {ttft, dur, tokens, tps} plus the upstream
  // timings — there is no separate first-token stamp in it — so this is the same
  // instant the completed table prints as `ttft`, labelled after the field that
  // supplies it rather than after a precision we do not have.
  uint64_t head_n = 0;
  double head_sum_s = 0.0;
  // High-water mark of requests held at once. Counted where concurrency is
  // created (the admit), so a burst between two snapshots cannot hide from it.
  int64_t peak_active = 0;

  // -1 = never measured: the "the backend did not say" sentinel this document
  // already uses for n_cache, so an absent average is a number and not a lie.
  double head_avg_s() const {
    return head_n > 0 ? head_sum_s / static_cast<double>(head_n) : -1.0;
  }
  // Prompt tokens that did not have to be recomputed, as a fraction of the prompt
  // tokens ASKED FOR (see the note on tokens_in: the upstream's two counters are
  // siblings, so the denominator has to be their sum). Bounded by 1 by
  // construction. -1 when nothing reported timings.
  double cache_hit() const {
    return tokens_in > 0
               ? static_cast<double>(tokens_cached) / static_cast<double>(tokens_in)
               : -1.0;
  }
  Totals& operator+=(const Totals& o) {
    requests += o.requests;
    requests_timed += o.requests_timed;
    tokens_in += o.tokens_in;
    tokens_out += o.tokens_out;
    tokens_cached += o.tokens_cached;
    head_n += o.head_n;
    head_sum_s += o.head_sum_s;
    if (o.peak_active > peak_active) peak_active = o.peak_active;
    return *this;
  }
};

// ---------------------------------------------------------------------------
// The "priced" basis — what this traffic WOULD have cost rented from a caching
// API. One set of numbers, printed beside every figure that uses it, and
// deliberately NOT a command line flag: two operators comparing two dashboards
// have to be comparing the same assumption, and a flag is how two boxes
// silently start printing different dollars. When a --cost override is actually
// wanted, this is the one place that has to learn about it.
//
// $1.50 per million prompt tokens and $5.00 per million completion tokens is the
// middle of the December 2026 band for a generally-available hosted API (the
// tracked medians across the major providers sit near $1.38 in / $5 out) — not
// the cheapest small-model tier and not a flagship.
//
// CACHED prompt tokens are billed at 0.1x — the cache-READ rate — because every
// API that bills cache at all discounts it: OpenAI's automatic prefix cache
// ~0.5x, Anthropic's explicit cache reads 0.1x, and the DeepSeek/Kimi/Qwen-
// style hosts of the open-weight models a llama.cpp fleet runs at ~0.1x or
// less. That last family is both the closest mechanism (transparent prefix
// reuse, no explicit cache-control to bill writes for) and the closest catalog,
// so 0.1x is the honest middle of the band and the number stays a multiple of
// one constant if the assumption ever needs moving. It is a QUOTE and the label
// says so: no real invoice went down, and an earlier name ("saved") promised a
// saving the cache split was not in the number to make.
// ---------------------------------------------------------------------------
struct Cost {
  static constexpr double kUsdPerMPrompt = 1.50;
  static constexpr double kUsdPerMCompletion = 5.00;
  // Stated as a literal, not computed: 1.50 * 0.10 is 0.15000000000000002 in
  // IEEE, and this number ships verbatim in meta.cost where a golden pins every
  // digit. The ratio it embodies is still named, and test_status_load pins the
  // two to 1e-12 so they cannot drift apart silently.
  static constexpr double kCacheReadRatio = 0.10;
  static constexpr double kUsdPerMCacheRead = 0.15;
  static constexpr const char* kBasis =
      "mid-tier hosted API, Dec 2026 ($1.50/M prompt, $0.15/M cache read, "
      "$5.00/M completion)";

  // The whole prompt is still what gets priced — `tokens_in` is the prompt the
  // client SENT (prompt_n + cache_n, Totals above) — but now SPLIT BY RATE:
  // tokens the backend evaluated at the prompt rate, tokens it served from its
  // KV cache at the cache-read rate. Cheaper than full price on a warm fleet,
  // which is the point: a quote that ignored the cache read was not what the
  // same traffic would cost at an API. `cached` is clamped into `tokens_in`
  // because the two counters arrive from upstream timings independently; a
  // quote may not go negative if one of them ever lies.
  static double usd_priced(const Totals& t) {
    const uint64_t cached = t.tokens_cached < t.tokens_in ? t.tokens_cached : t.tokens_in;
    return (static_cast<double>(t.tokens_in - cached) * kUsdPerMPrompt +
            static_cast<double>(cached) * kUsdPerMCacheRead +
            static_cast<double>(t.tokens_out) * kUsdPerMCompletion) /
           1e6;
  }
};

}  // namespace llmp::status
